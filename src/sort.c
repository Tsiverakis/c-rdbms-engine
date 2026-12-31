#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "sort.h"
#include "hp_file.h"
#include "isam.h"

/* Internal Types & State */

typedef struct SortSpec {
    int record_size;
    int max_records_per_block;
    int key_offset;
    AttrType key_type;
    int key_len;
} SortSpec;

typedef struct MergeCursor {
    long cur_block;   /* 0-based logical block index currently pinned */
    long end_block;   /* exclusive logical block end of this run */
    int cur_slot;     /* next unread record slot inside cur_block */
    int num_records;  /* total valid records stored in cur_block */
    int active;       /* 1 = run still has unread records, 0 = finished */
} MergeCursor;

static unsigned long temp_file_seq = 0;

/* Validation, Layout & Path Helpers */

static int is_catalog_table(const char *relName) {
    if (relName == NULL) {
        return 0;
    }
    return strcmp(relName, "relations") == 0 ||
           strcmp(relName, "rel-attribs") == 0 ||
           strcmp(relName, "indx") == 0;
}

static int is_valid_table_name(const char *name) {
    if (name == NULL || name[0] == '\0') {
        return 0;
    }
    size_t len = strlen(name);
    if (len >= DBSH_REL_NAME_LEN) {
        return 0;
    }
    if (strchr(name, '/') != NULL || strchr(name, '\\') != NULL ||
        strstr(name, "..") != NULL) {
        return 0;
    }
    return 1;
}

static int init_sort_spec(SortSpec *spec, int record_size, int max_recs, const AttrCatEntry *keyAttr) {
    if (spec == NULL || keyAttr == NULL) {
        return -1;
    }
    if (record_size <= 0 || record_size > HP_MAX_RECORD_SIZE) {
        return -1;
    }
    int expected_max = (BF_BLOCK_SIZE - HP_BLOCK_HEADER_SIZE) / record_size;
    if (expected_max <= 0 || max_recs != expected_max) {
        return -1;
    }

    switch (keyAttr->attrType) {
        case TYPE_INT:
            if (keyAttr->attrLen != (int)sizeof(int)) {
                return -1;
            }
            break;
        case TYPE_FLOAT:
            if (keyAttr->attrLen != (int)sizeof(float)) {
                return -1;
            }
            break;
        case TYPE_CHAR:
            if (keyAttr->attrLen < 1 || keyAttr->attrLen > record_size) {
                return -1;
            }
            break;
        default:
            return -1;
    }

    if (keyAttr->offset < 0 || keyAttr->offset > record_size - keyAttr->attrLen) {
        return -1;
    }

    spec->record_size = record_size;
    spec->max_records_per_block = max_recs;
    spec->key_offset = keyAttr->offset;
    spec->key_type = keyAttr->attrType;
    spec->key_len = keyAttr->attrLen;
    return 0;
}

static int make_temp_path(char *buf, size_t buf_len, const char *tag, const char *ext) {
    if (buf == NULL || buf_len == 0 || tag == NULL || ext == NULL) {
        return -1;
    }
    temp_file_seq++;
    int written = snprintf(buf,
                           buf_len,
                           "%s/.%s_%ld_%lu.%s",
                           DBSH_DATA_DIR,
                           tag,
                           (long)getpid(),
                           temp_file_seq,
                           ext);
    if (written < 0 || (size_t)written >= buf_len) {
        buf[0] = '\0';
        return -1;
    }
    return 0;
}

/* Reads authoritative layout from an open heap file and cross-checks against BF */
static int read_heap_layout(int hp_fd, int *out_total_records, int *out_total_blocks, int *out_last_block_recs, int *out_record_size, int *out_max_recs) {
    int total_records = 0;
    int hp_blocks = 0;
    int record_size = 0;
    int max_recs = 0;
    int bf_blocks = 0;

    if (HP_GetRecordCount(hp_fd, &total_records) != HP_OK ||
        HP_GetBlockCount(hp_fd, &hp_blocks) != HP_OK ||
        HP_GetRecordSize(hp_fd, &record_size) != HP_OK ||
        HP_GetMaxRecordsPerBlock(hp_fd, &max_recs) != HP_OK) {
        return -1;
    }

    if (total_records < 0 || record_size <= 0 || record_size > HP_MAX_RECORD_SIZE) {
        return -1;
    }
    if (max_recs != (BF_BLOCK_SIZE - HP_BLOCK_HEADER_SIZE) / record_size || max_recs <= 0) {
        return -1;
    }

    int data_blocks = 0;
    int last_block_recs = 0;
    if (total_records > 0) {
        data_blocks = (total_records - 1) / max_recs + 1;
        last_block_recs = total_records - (data_blocks - 1) * max_recs;
    }

    if (hp_blocks != data_blocks) {
        return -1;
    }

    if (BF_GetBlockCounter(hp_fd, &bf_blocks) != BF_OK ||
        bf_blocks < 1 + data_blocks) {
        return -1;
    }

    *out_total_records = total_records;
    *out_total_blocks = data_blocks;
    *out_last_block_recs = last_block_recs;
    *out_record_size = record_size;
    *out_max_recs = max_recs;
    return 0;
}

/* Heap Block Codec & Record Comparison */

static int get_num_records(const char *block_data) {
    if (block_data == NULL) {
        return -1;
    }
    int count = 0;
    memcpy(&count, block_data, sizeof(int));
    return count;
}

static void set_num_records(char *block_data, int count) {
    if (block_data == NULL || count < 0) {
        return;
    }
    memcpy(block_data, &count, sizeof(int));
}

static char *get_slot_ptr(char *block_data, int slot, int record_size) {
    if (block_data == NULL || slot < 0 || record_size <= 0) {
        return NULL;
    }
    int max_slots = (BF_BLOCK_SIZE - HP_BLOCK_HEADER_SIZE) / record_size;
    if (slot >= max_slots) {
        return NULL;
    }
    return block_data + HP_BLOCK_HEADER_SIZE + (slot * record_size);
}

static int compare_records(const char *rec_a, const char *rec_b, const SortSpec *spec) {
    if (rec_a == NULL || rec_b == NULL || spec == NULL) {
        return 0;
    }

    const char *key_a = rec_a + spec->key_offset;
    const char *key_b = rec_b + spec->key_offset;

    if (spec->key_type == TYPE_INT) {
        int a = 0;
        int b = 0;
        memcpy(&a, key_a, sizeof(int));
        memcpy(&b, key_b, sizeof(int));
        if (a < b) {
            return -1;
        }
        if (a > b) {
            return 1;
        }
        return 0;
    }

    if (spec->key_type == TYPE_FLOAT) {
        float a = 0.0f;
        float b = 0.0f;
        memcpy(&a, key_a, sizeof(float));
        memcpy(&b, key_b, sizeof(float));

        /* Deterministic ordering for NaN so heapsort preserves strict weak order */
        int a_nan = (a != a);
        int b_nan = (b != b);
        if (a_nan || b_nan) {
            if (a_nan && b_nan) {
                return 0;
            }
            return a_nan ? 1 : -1;
        }

        if (a < b) {
            return -1;
        }
        if (a > b) {
            return 1;
        }
        return 0;
    }

    return strncmp(key_a, key_b, (size_t)spec->key_len);
}

static void swap_records(char *a, char *b, int record_size) {
    if (a == NULL || b == NULL || a == b ||
        record_size <= 0 || record_size > HP_MAX_RECORD_SIZE) {
        return;
    }
    char tmp[BF_BLOCK_SIZE];
    memcpy(tmp, a, (size_t)record_size);
    memcpy(a, b, (size_t)record_size);
    memcpy(b, tmp, (size_t)record_size);
}

/* Virtual-Array Heapsort */

static char *chunk_record_ptr(char **ptrs, int idx, const SortSpec *spec) {
    if (ptrs == NULL || spec == NULL || idx < 0 || spec->max_records_per_block <= 0) {
        return NULL;
    }
    int block = idx / spec->max_records_per_block;
    int slot = idx % spec->max_records_per_block;
    return get_slot_ptr(ptrs[block], slot, spec->record_size);
}

static void heap_sift_down(char **ptrs, int heap_size, int root, const SortSpec *spec) {
    if (ptrs == NULL || spec == NULL) {
        return;
    }

    while (1) {
        int left = 2 * root + 1;
        int right = left + 1;
        int largest = root;

        if (left < heap_size) {
            char *left_ptr = chunk_record_ptr(ptrs, left, spec);
            char *largest_ptr = chunk_record_ptr(ptrs, largest, spec);
            if (compare_records(left_ptr, largest_ptr, spec) > 0) {
                largest = left;
            }
        }

        if (right < heap_size) {
            char *right_ptr = chunk_record_ptr(ptrs, right, spec);
            char *largest_ptr = chunk_record_ptr(ptrs, largest, spec);
            if (compare_records(right_ptr, largest_ptr, spec) > 0) {
                largest = right;
            }
        }

        if (largest == root) {
            break;
        }

        char *root_ptr = chunk_record_ptr(ptrs, root, spec);
        char *largest_ptr = chunk_record_ptr(ptrs, largest, spec);
        swap_records(root_ptr, largest_ptr, spec->record_size);
        root = largest;
    }
}

static void heapsort_chunk(char **ptrs, int total_records, const SortSpec *spec) {
    if (total_records <= 1 || ptrs == NULL || spec == NULL) {
        return;
    }

    for (int i = (total_records / 2) - 1; i >= 0; i--) {
        heap_sift_down(ptrs, total_records, i, spec);
    }

    for (int i = total_records - 1; i > 0; i--) {
        char *first_ptr = chunk_record_ptr(ptrs, 0, spec);
        char *end_ptr = chunk_record_ptr(ptrs, i, spec);
        swap_records(first_ptr, end_ptr, spec->record_size);
        heap_sift_down(ptrs, i, 0, spec);
    }
}

/* (M - 1)-Way External Merge & Block Copy */

static int merge_run_group(int in_desc, long in_base, int out_desc, long group_start, long run_len, long total_blocks, int W, const SortSpec *spec, BF_Block **in_bufs, BF_Block *out_buf) {
    if (spec == NULL || in_bufs == NULL || out_buf == NULL ||
        W <= 0 || W >= DBSH_SORT_BUFFERS || run_len <= 0 || total_blocks <= 0) {
        return -1;
    }

    MergeCursor cursors[DBSH_SORT_BUFFERS];
    char *in_ptrs[DBSH_SORT_BUFFERS];
    int in_pinned[DBSH_SORT_BUFFERS];
    memset(cursors, 0, sizeof(cursors));
    memset(in_ptrs, 0, sizeof(in_ptrs));
    memset(in_pinned, 0, sizeof(in_pinned));

    int g = 0;
    int active_runs = 0;
    int out_pinned = 0;
    int out_count = 0;
    char *out_ptr = NULL;

    /* Pin first block of up to W adjacent runs */
    for (int i = 0; i < W; i++) {
        long r_start = group_start + (long)i * run_len;
        if (r_start >= total_blocks) {
            break;
        }

        long r_end = r_start + run_len;
        if (r_end > total_blocks) {
            r_end = total_blocks;
        }

        if (db_bf_get_block(in_desc, (int)(in_base + r_start), in_bufs[i]) != BF_OK) {
            goto cleanup_error;
        }
        in_pinned[i] = 1;

        in_ptrs[i] = BF_Block_GetData(in_bufs[i]);
        if (in_ptrs[i] == NULL) {
            goto cleanup_error;
        }

        int count = get_num_records(in_ptrs[i]);
        if (count < 0 || count > spec->max_records_per_block) {
            goto cleanup_error;
        }

        cursors[i].cur_block = r_start;
        cursors[i].end_block = r_end;
        cursors[i].cur_slot = 0;
        cursors[i].num_records = count;

        if (count == 0) {
            if (db_bf_unpin_block(in_bufs[i]) != BF_OK) {
                goto cleanup_error;
            }
            in_pinned[i] = 0;
            in_ptrs[i] = NULL;
            cursors[i].active = 0;
        } else {
            cursors[i].active = 1;
            active_runs++;
        }

        g++;
    }

    /* K-way merge loop */
    while (active_runs > 0) {
        int best = -1;
        char *best_ptr = NULL;

        for (int i = 0; i < g; i++) {
            if (cursors[i].active == 0) {
                continue;
            }

            char *cand_ptr = get_slot_ptr(in_ptrs[i], cursors[i].cur_slot, spec->record_size);
            if (cand_ptr == NULL) {
                goto cleanup_error;
            }

            if (best == -1 || compare_records(cand_ptr, best_ptr, spec) < 0) {
                best = i;
                best_ptr = cand_ptr;
            }
        }

        if (out_pinned == 0) {
            if (db_bf_allocate_block(out_desc, out_buf) != BF_OK) {
                goto cleanup_error;
            }
            out_pinned = 1;

            out_ptr = BF_Block_GetData(out_buf);
            if (out_ptr == NULL) {
                goto cleanup_error;
            }

            memset(out_ptr, 0, BF_BLOCK_SIZE);
            out_count = 0;
        }

        char *dest_ptr = get_slot_ptr(out_ptr, out_count, spec->record_size);
        if (dest_ptr == NULL) {
            goto cleanup_error;
        }
        memcpy(dest_ptr, best_ptr, (size_t)spec->record_size);
        out_count++;

        if (out_count == spec->max_records_per_block) {
            set_num_records(out_ptr, out_count);
            BF_Block_SetDirty(out_buf);
            if (db_bf_unpin_block(out_buf) != BF_OK) {
                goto cleanup_error;
            }
            out_pinned = 0;
            out_ptr = NULL;
            out_count = 0;
        }

        cursors[best].cur_slot++;
        if (cursors[best].cur_slot == cursors[best].num_records) {
            if (db_bf_unpin_block(in_bufs[best]) != BF_OK) {
                goto cleanup_error;
            }
            in_pinned[best] = 0;
            in_ptrs[best] = NULL;

            cursors[best].cur_block++;
            if (cursors[best].cur_block < cursors[best].end_block) {
                if (db_bf_get_block(in_desc,
                                    (int)(in_base + cursors[best].cur_block),
                                    in_bufs[best]) != BF_OK) {
                    goto cleanup_error;
                }
                in_pinned[best] = 1;

                in_ptrs[best] = BF_Block_GetData(in_bufs[best]);
                if (in_ptrs[best] == NULL) {
                    goto cleanup_error;
                }

                int count = get_num_records(in_ptrs[best]);
                if (count < 0 || count > spec->max_records_per_block) {
                    goto cleanup_error;
                }

                cursors[best].num_records = count;
                cursors[best].cur_slot = 0;

                if (count == 0) {
                    if (db_bf_unpin_block(in_bufs[best]) != BF_OK) {
                        goto cleanup_error;
                    }
                    in_pinned[best] = 0;
                    in_ptrs[best] = NULL;
                    cursors[best].active = 0;
                    active_runs--;
                }
            } else {
                cursors[best].active = 0;
                active_runs--;
            }
        }
    }

    if (out_pinned == 1) {
        set_num_records(out_ptr, out_count);
        BF_Block_SetDirty(out_buf);
        if (db_bf_unpin_block(out_buf) != BF_OK) {
            goto cleanup_error;
        }
        out_pinned = 0;
    }

    return 0;

cleanup_error:
    for (int i = 0; i < W; i++) {
        if (in_pinned[i] == 1) {
            db_bf_unpin_block(in_bufs[i]);
        }
    }
    if (out_pinned == 1) {
        db_bf_unpin_block(out_buf);
    }
    return -1;
}

static int copy_heap_blocks(int src_fd, int src_base, int dst_fd, int dst_base, int total_blocks, int allocate_dst) {
    if (total_blocks <= 0) {
        return 0;
    }

    BF_Block *src_buf = NULL;
    BF_Block *dst_buf = NULL;
    int src_pinned = 0;
    int dst_pinned = 0;

    BF_Block_Init(&src_buf);
    BF_Block_Init(&dst_buf);
    if (src_buf == NULL || dst_buf == NULL) {
        goto cleanup_error;
    }

    for (int i = 0; i < total_blocks; i++) {
        if (db_bf_get_block(src_fd, src_base + i, src_buf) != BF_OK) {
            goto cleanup_error;
        }
        src_pinned = 1;

        if (allocate_dst) {
            if (db_bf_allocate_block(dst_fd, dst_buf) != BF_OK) {
                goto cleanup_error;
            }
        } else {
            if (db_bf_get_block(dst_fd, dst_base + i, dst_buf) != BF_OK) {
                goto cleanup_error;
            }
        }
        dst_pinned = 1;

        char *src_data = BF_Block_GetData(src_buf);
        char *dst_data = BF_Block_GetData(dst_buf);
        if (src_data == NULL || dst_data == NULL) {
            goto cleanup_error;
        }

        memcpy(dst_data, src_data, BF_BLOCK_SIZE);
        BF_Block_SetDirty(dst_buf);

        if (db_bf_unpin_block(dst_buf) != BF_OK) {
            goto cleanup_error;
        }
        dst_pinned = 0;

        if (db_bf_unpin_block(src_buf) != BF_OK) {
            goto cleanup_error;
        }
        src_pinned = 0;
    }

    BF_Block_Destroy(&src_buf);
    BF_Block_Destroy(&dst_buf);
    return 0;

cleanup_error:
    if (dst_pinned) {
        db_bf_unpin_block(dst_buf);
    }
    if (src_pinned) {
        db_bf_unpin_block(src_buf);
    }
    if (src_buf != NULL) {
        BF_Block_Destroy(&src_buf);
    }
    if (dst_buf != NULL) {
        BF_Block_Destroy(&dst_buf);
    }
    return -1;
}

/* External Sort Drivers (Mode A: In-Place, Mode B: Non-Destructive) */

static int external_sort_in_place(int hp_fd, int total_blocks, int last_block_recs, const SortSpec *spec) {
    if (total_blocks <= 0) {
        return 0;
    }

    int M = DBSH_SORT_BUFFERS;
    if (M < 3 || spec == NULL ||
        last_block_recs <= 0 || last_block_recs > spec->max_records_per_block) {
        return -1;
    }

    BF_Block *bufs[DBSH_SORT_BUFFERS];
    char *ptrs[DBSH_SORT_BUFFERS];
    int buf_pinned[DBSH_SORT_BUFFERS];
    memset(bufs, 0, sizeof(bufs));
    memset(ptrs, 0, sizeof(ptrs));
    memset(buf_pinned, 0, sizeof(buf_pinned));

    char tmp_name[2][DBSH_FILE_NAME_LEN];
    memset(tmp_name, 0, sizeof(tmp_name));
    int tmp_desc[2] = { -1, -1 };
    int tmp_exists[2] = { 0, 0 };

    for (int i = 0; i < M; i++) {
        BF_Block_Init(&bufs[i]);
        if (bufs[i] == NULL) {
            goto cleanup_error;
        }
    }

    /* Phase 1: In-place virtual-array heapsort on chunks of K <= M blocks */
    for (long i = 1; i <= (long)total_blocks; i += (long)M) {
        long rem = (long)total_blocks - i + 1;
        int K = (rem > (long)M) ? M : (int)rem;

        int chunk_records = 0;
        for (int j = 0; j < K; j++) {
            if (db_bf_get_block(hp_fd, (int)(i + (long)j), bufs[j]) != BF_OK) {
                goto cleanup_error;
            }
            buf_pinned[j] = 1;

            ptrs[j] = BF_Block_GetData(bufs[j]);
            if (ptrs[j] == NULL) {
                goto cleanup_error;
            }

            int count = get_num_records(ptrs[j]);
            int is_last_block = (i + (long)j == (long)total_blocks);
            if ((!is_last_block && count != spec->max_records_per_block) ||
                (is_last_block && count != last_block_recs)) {
                goto cleanup_error;
            }
            chunk_records += count;
        }

        heapsort_chunk(ptrs, chunk_records, spec);

        for (int j = 0; j < K; j++) {
            BF_Block_SetDirty(bufs[j]);
            if (db_bf_unpin_block(bufs[j]) != BF_OK) {
                goto cleanup_error;
            }
            buf_pinned[j] = 0;
            ptrs[j] = NULL;
        }
    }

    /* Phase 2: (M - 1)-way ping-pong merge (skipped if total_blocks <= M) */
    if (total_blocks > M) {
        int W = M - 1;
        long run_len = (long)M;

        if (make_temp_path(tmp_name[0], sizeof(tmp_name[0]), "sortA", "tmp") != 0 ||
            make_temp_path(tmp_name[1], sizeof(tmp_name[1]), "sortB", "tmp") != 0) {
            goto cleanup_error;
        }
        remove(tmp_name[0]);
        remove(tmp_name[1]);

        if (BF_CreateFile(tmp_name[0]) != BF_OK) {
            goto cleanup_error;
        }
        tmp_exists[0] = 1;
        if (BF_OpenFile(tmp_name[0], &tmp_desc[0]) != BF_OK) {
            goto cleanup_error;
        }

        int in_desc = hp_fd;
        long in_base = 1;
        int out_idx = 0;
        int final_desc = -1;

        while (run_len < (long)total_blocks) {
            long group_step = (long)W * run_len;

            for (long i = 0; i < (long)total_blocks; i += group_step) {
                if (merge_run_group(in_desc,
                                    in_base,
                                    tmp_desc[out_idx],
                                    i,
                                    run_len,
                                    (long)total_blocks,
                                    W,
                                    spec,
                                    bufs,
                                    bufs[W]) != 0) {
                    goto cleanup_error;
                }
            }

            run_len = run_len * (long)W;
            if (run_len >= (long)total_blocks) {
                final_desc = tmp_desc[out_idx];
                break;
            }

            int next_in_idx = out_idx;
            int next_out_idx = 1 - out_idx;

            if (tmp_desc[next_out_idx] != -1) {
                int fd_to_close = tmp_desc[next_out_idx];
                tmp_desc[next_out_idx] = -1;
                if (BF_CloseFile(fd_to_close) != BF_OK) {
                    goto cleanup_error;
                }
            }
            if (tmp_exists[next_out_idx] == 1) {
                remove(tmp_name[next_out_idx]);
                tmp_exists[next_out_idx] = 0;
            }
            if (BF_CreateFile(tmp_name[next_out_idx]) != BF_OK) {
                goto cleanup_error;
            }
            tmp_exists[next_out_idx] = 1;
            if (BF_OpenFile(tmp_name[next_out_idx], &tmp_desc[next_out_idx]) != BF_OK) {
                goto cleanup_error;
            }

            in_desc = tmp_desc[next_in_idx];
            in_base = 0;
            out_idx = next_out_idx;
        }

        if (final_desc < 0) {
            goto cleanup_error;
        }

        /* Write final sorted blocks 0..total_blocks-1 back into hp_fd[1..total_blocks] */
        if (copy_heap_blocks(final_desc, 0, hp_fd, 1, total_blocks, 0) != 0) {
            goto cleanup_error;
        }

        int close_err = 0;
        for (int t = 0; t < 2; t++) {
            if (tmp_desc[t] != -1) {
                int fd_to_close = tmp_desc[t];
                tmp_desc[t] = -1;
                if (BF_CloseFile(fd_to_close) != BF_OK) {
                    close_err = 1;
                }
            }
            if (tmp_exists[t] == 1) {
                remove(tmp_name[t]);
                tmp_exists[t] = 0;
            }
        }
        if (close_err) {
            goto cleanup_error;
        }
    }

    for (int i = 0; i < M; i++) {
        BF_Block_Destroy(&bufs[i]);
        bufs[i] = NULL;
    }
    return 0;

cleanup_error:
    for (int i = 0; i < M; i++) {
        if (buf_pinned[i] == 1) {
            db_bf_unpin_block(bufs[i]);
        }
        if (bufs[i] != NULL) {
            BF_Block_Destroy(&bufs[i]);
            bufs[i] = NULL;
        }
    }
    for (int t = 0; t < 2; t++) {
        if (tmp_desc[t] != -1) {
            BF_CloseFile(tmp_desc[t]);
            tmp_desc[t] = -1;
        }
        if (tmp_exists[t] == 1) {
            remove(tmp_name[t]);
            tmp_exists[t] = 0;
        }
    }
    return -1;
}

/*
 * Non-destructive external sort: reads src_fd[1..total_blocks] without ever
 * dirtying src_fd, and appends sorted blocks 1..total_blocks into empty dst_fd.
 * Peak pins: strictly <= M (DBSH_SORT_BUFFERS).
 */
static int external_sort_to_dest(int src_fd, int dst_fd, int total_blocks, int last_block_recs, const SortSpec *spec) {
    if (total_blocks <= 0) {
        return 0;
    }

    int M = DBSH_SORT_BUFFERS;
    if (M < 3 || spec == NULL ||
        last_block_recs <= 0 || last_block_recs > spec->max_records_per_block) {
        return -1;
    }

    int C = M - 1; /* max blocks per Phase 1 chunk (1 buffer slot reserved for src read) */

    BF_Block *bufs[DBSH_SORT_BUFFERS];
    char *ptrs[DBSH_SORT_BUFFERS];
    int buf_pinned[DBSH_SORT_BUFFERS];
    memset(bufs, 0, sizeof(bufs));
    memset(ptrs, 0, sizeof(ptrs));
    memset(buf_pinned, 0, sizeof(buf_pinned));

    char tmp_name[2][DBSH_FILE_NAME_LEN];
    memset(tmp_name, 0, sizeof(tmp_name));
    int tmp_desc[2] = { -1, -1 };
    int tmp_exists[2] = { 0, 0 };

    for (int i = 0; i < M; i++) {
        BF_Block_Init(&bufs[i]);
        if (bufs[i] == NULL) {
            goto cleanup_error;
        }
    }

    /*
     * Fast path (total_blocks <= M - 1): write Phase 1 directly into dst_fd (0 temp files).
     * Multi-pass path (total_blocks > M - 1): write Phase 1 runs into Temp A (blocks 0..total_blocks-1).
     */
    int phase1_target_fd = dst_fd;
    if (total_blocks > C) {
        if (make_temp_path(tmp_name[0], sizeof(tmp_name[0]), "sortOutA", "tmp") != 0 ||
            make_temp_path(tmp_name[1], sizeof(tmp_name[1]), "sortOutB", "tmp") != 0) {
            goto cleanup_error;
        }
        remove(tmp_name[0]);
        remove(tmp_name[1]);

        if (BF_CreateFile(tmp_name[0]) != BF_OK) {
            goto cleanup_error;
        }
        tmp_exists[0] = 1;
        if (BF_OpenFile(tmp_name[0], &tmp_desc[0]) != BF_OK) {
            goto cleanup_error;
        }
        phase1_target_fd = tmp_desc[0];
    }

    /* Phase 1: Copy-and-sort chunks of K <= C = (M - 1) blocks without dirtying src_fd */
    for (long i = 1; i <= (long)total_blocks; i += (long)C) {
        long rem = (long)total_blocks - i + 1;
        int K = (rem > (long)C) ? C : (int)rem;

        int chunk_records = 0;
        for (int j = 0; j < K; j++) {
            /* Pin 1 source block into bufs[C], copy into newly allocated bufs[j], unpin src */
            if (db_bf_get_block(src_fd, (int)(i + (long)j), bufs[C]) != BF_OK) {
                goto cleanup_error;
            }
            buf_pinned[C] = 1;

            if (db_bf_allocate_block(phase1_target_fd, bufs[j]) != BF_OK) {
                goto cleanup_error;
            }
            buf_pinned[j] = 1;

            char *src_data = BF_Block_GetData(bufs[C]);
            ptrs[j] = BF_Block_GetData(bufs[j]);
            if (src_data == NULL || ptrs[j] == NULL) {
                goto cleanup_error;
            }

            memcpy(ptrs[j], src_data, BF_BLOCK_SIZE);

            if (db_bf_unpin_block(bufs[C]) != BF_OK) {
                goto cleanup_error;
            }
            buf_pinned[C] = 0;

            int count = get_num_records(ptrs[j]);
            int is_last_block = (i + (long)j == (long)total_blocks);
            if ((!is_last_block && count != spec->max_records_per_block) ||
                (is_last_block && count != last_block_recs)) {
                goto cleanup_error;
            }
            chunk_records += count;
        }

        heapsort_chunk(ptrs, chunk_records, spec);

        for (int j = 0; j < K; j++) {
            BF_Block_SetDirty(bufs[j]);
            if (db_bf_unpin_block(bufs[j]) != BF_OK) {
                goto cleanup_error;
            }
            buf_pinned[j] = 0;
            ptrs[j] = NULL;
        }
    }

    /* Phase 2: (M - 1)-way ping-pong merge starting with run_len = C = (M - 1) */
    if (total_blocks > C) {
        int W = M - 1;
        long run_len = (long)C;

        if (BF_CreateFile(tmp_name[1]) != BF_OK) {
            goto cleanup_error;
        }
        tmp_exists[1] = 1;
        if (BF_OpenFile(tmp_name[1], &tmp_desc[1]) != BF_OK) {
            goto cleanup_error;
        }

        int in_desc = tmp_desc[0];
        long in_base = 0;
        int out_idx = 1;
        int final_desc = -1;

        while (run_len < (long)total_blocks) {
            long group_step = (long)W * run_len;

            for (long i = 0; i < (long)total_blocks; i += group_step) {
                if (merge_run_group(in_desc,
                                    in_base,
                                    tmp_desc[out_idx],
                                    i,
                                    run_len,
                                    (long)total_blocks,
                                    W,
                                    spec,
                                    bufs,
                                    bufs[W]) != 0) {
                    goto cleanup_error;
                }
            }

            run_len = run_len * (long)W;
            if (run_len >= (long)total_blocks) {
                final_desc = tmp_desc[out_idx];
                break;
            }

            int next_in_idx = out_idx;
            int next_out_idx = 1 - out_idx;

            if (tmp_desc[next_out_idx] != -1) {
                int fd_to_close = tmp_desc[next_out_idx];
                tmp_desc[next_out_idx] = -1;
                if (BF_CloseFile(fd_to_close) != BF_OK) {
                    goto cleanup_error;
                }
            }
            if (tmp_exists[next_out_idx] == 1) {
                remove(tmp_name[next_out_idx]);
                tmp_exists[next_out_idx] = 0;
            }
            if (BF_CreateFile(tmp_name[next_out_idx]) != BF_OK) {
                goto cleanup_error;
            }
            tmp_exists[next_out_idx] = 1;
            if (BF_OpenFile(tmp_name[next_out_idx], &tmp_desc[next_out_idx]) != BF_OK) {
                goto cleanup_error;
            }

            in_desc = tmp_desc[next_in_idx];
            in_base = 0;
            out_idx = next_out_idx;
        }

        if (final_desc < 0) {
            goto cleanup_error;
        }

        /* Append final sorted blocks 0..total_blocks-1 into dst_fd (blocks 1..total_blocks) */
        if (copy_heap_blocks(final_desc, 0, dst_fd, 1, total_blocks, 1) != 0) {
            goto cleanup_error;
        }

        int close_err = 0;
        for (int t = 0; t < 2; t++) {
            if (tmp_desc[t] != -1) {
                int fd_to_close = tmp_desc[t];
                tmp_desc[t] = -1;
                if (BF_CloseFile(fd_to_close) != BF_OK) {
                    close_err = 1;
                }
            }
            if (tmp_exists[t] == 1) {
                remove(tmp_name[t]);
                tmp_exists[t] = 0;
            }
        }
        if (close_err) {
            goto cleanup_error;
        }
    }

    for (int i = 0; i < M; i++) {
        BF_Block_Destroy(&bufs[i]);
        bufs[i] = NULL;
    }
    return 0;

cleanup_error:
    for (int i = 0; i < M; i++) {
        if (buf_pinned[i] == 1) {
            db_bf_unpin_block(bufs[i]);
        }
        if (bufs[i] != NULL) {
            BF_Block_Destroy(&bufs[i]);
            bufs[i] = NULL;
        }
    }
    for (int t = 0; t < 2; t++) {
        if (tmp_desc[t] != -1) {
            BF_CloseFile(tmp_desc[t]);
            tmp_desc[t] = -1;
        }
        if (tmp_exists[t] == 1) {
            remove(tmp_name[t]);
            tmp_exists[t] = 0;
        }
    }
    return -1;
}

/* Post-Sort Index Rebuild & Output Table Registration */

static void drop_all_table_indexes(const char *tableName) {
    IdxCatEntry idxs[DBSH_MAX_INDEXES];
    int idxCount = 0;

    if (CAT_GetTableIndexes(tableName, idxs, DBSH_MAX_INDEXES, &idxCount) != CAT_OK ||
        idxCount <= 0 || idxCount > DBSH_MAX_INDEXES) {
        return;
    }

    for (int k = 0; k < idxCount; k++) {
        ISAM_DestroyIndex(idxs[k].indexFileName);
        CAT_DropIndex(tableName, idxs[k].attrName);
    }
}

static int rebuild_table_indexes(const char *tableName, int sorted_hp_fd, int total_blocks, int record_size, int max_recs) {
    IdxCatEntry idxs[DBSH_MAX_INDEXES];
    int idxCount = 0;

    CAT_ErrorCode cat_rc = CAT_GetTableIndexes(tableName,
                                               idxs,
                                               DBSH_MAX_INDEXES,
                                               &idxCount);
    if (cat_rc == CAT_NOTFOUND || (cat_rc == CAT_OK && idxCount == 0)) {
        return 0;
    }
    if (cat_rc != CAT_OK || idxCount < 0 || idxCount > DBSH_MAX_INDEXES) {
        return -1;
    }

    char filePrefix[DBSH_FILE_NAME_LEN];
    int written = snprintf(filePrefix, sizeof(filePrefix), "%s/%s", DBSH_DATA_DIR, tableName);
    if (written < 0 || (size_t)written >= sizeof(filePrefix)) {
        drop_all_table_indexes(tableName);
        return -1;
    }

    int any_failed = 0;
    for (int k = 0; k < idxCount; k++) {
        AttrCatEntry idxAttr;
        if (CAT_GetAttrInfo(tableName, idxs[k].attrName, &idxAttr) != CAT_OK ||
            idxAttr.offset < 0 || idxAttr.offset > record_size - idxAttr.attrLen) {
            ISAM_DestroyIndex(idxs[k].indexFileName);
            CAT_DropIndex(tableName, idxs[k].attrName);
            any_failed = 1;
            continue;
        }

        /* Destroy old .isam file (ignore error if missing on disk) and recreate */
        ISAM_DestroyIndex(idxs[k].indexFileName);
        if (ISAM_CreateIndex(filePrefix,
                             idxs[k].attrName,
                             idxs[k].attrType,
                             idxs[k].attrLen) != ISAM_OK) {
            CAT_DropIndex(tableName, idxs[k].attrName);
            any_failed = 1;
            continue;
        }

        int idx_fd = -1;
        if (ISAM_OpenIndexFile(idxs[k].indexFileName, &idx_fd) != ISAM_OK) {
            remove(idxs[k].indexFileName);
            CAT_DropIndex(tableName, idxs[k].attrName);
            any_failed = 1;
            continue;
        }

        BF_Block *hp_buf = NULL;
        BF_Block_Init(&hp_buf);
        if (hp_buf == NULL) {
            ISAM_CloseIndexFile(idx_fd);
            remove(idxs[k].indexFileName);
            CAT_DropIndex(tableName, idxs[k].attrName);
            any_failed = 1;
            continue;
        }

        int failed = 0;
        for (int b = 1; b <= total_blocks && !failed; b++) {
            if (db_bf_get_block(sorted_hp_fd, b, hp_buf) != BF_OK) {
                failed = 1;
                break;
            }

            char *data = BF_Block_GetData(hp_buf);
            int count = (data != NULL) ? get_num_records(data) : -1;
            if (count < 0 || count > max_recs) {
                db_bf_unpin_block(hp_buf);
                failed = 1;
                break;
            }

            for (int s = 0; s < count; s++) {
                char *rec = get_slot_ptr(data, s, record_size);
                if (rec == NULL ||
                    ISAM_InsertEntry(idx_fd, rec + idxAttr.offset, &b) != ISAM_OK) {
                    failed = 1;
                    break;
                }
            }

            if (db_bf_unpin_block(hp_buf) != BF_OK) {
                failed = 1;
            }
        }

        BF_Block_Destroy(&hp_buf);

        if (failed || ISAM_SortAscending(idx_fd) != ISAM_OK) {
            ISAM_CloseIndexFile(idx_fd);
            remove(idxs[k].indexFileName);
            CAT_DropIndex(tableName, idxs[k].attrName);
            any_failed = 1;
            continue;
        }

        int new_blocks = 0;
        if (ISAM_GetBlockCount(idx_fd, &new_blocks) != ISAM_OK) {
            ISAM_CloseIndexFile(idx_fd);
            remove(idxs[k].indexFileName);
            CAT_DropIndex(tableName, idxs[k].attrName);
            any_failed = 1;
            continue;
        }

        if (ISAM_CloseIndexFile(idx_fd) != ISAM_OK) {
            remove(idxs[k].indexFileName);
            CAT_DropIndex(tableName, idxs[k].attrName);
            any_failed = 1;
            continue;
        }

        /* Refresh indx.tabl entry with updated blockCount & isSorted = 1 */
        IdxCatEntry updated = idxs[k];
        updated.isSorted = 1;
        updated.blockCount = new_blocks;

        if (CAT_DropIndex(tableName, idxs[k].attrName) != CAT_OK) {
            any_failed = 1;
            continue;
        }
        if (CAT_RegisterIndex(&updated) != CAT_OK) {
            remove(idxs[k].indexFileName);
            any_failed = 1;
            continue;
        }
    }

    return any_failed ? -1 : 0;
}

static int register_output_table(const char *srcTableName, const char *outTable, const char *outFileName, const char *orderedAttr, int record_size, int total_records, int total_blocks) {
    AttrCatEntry outAttrs[DBSH_MAX_ATTRS];
    int attrCount = 0;

    if (CAT_GetTableSchema(srcTableName, outAttrs, &attrCount) != CAT_OK ||
        attrCount <= 0 || attrCount > DBSH_MAX_ATTRS) {
        return -1;
    }

    for (int i = 0; i < attrCount; i++) {
        memset(outAttrs[i].relName, 0, sizeof(outAttrs[i].relName));
        strncpy(outAttrs[i].relName, outTable, sizeof(outAttrs[i].relName) - 1);
        outAttrs[i].hasIndex = 0;
    }

    RelCatEntry outRel;
    memset(&outRel, 0, sizeof(outRel));
    strncpy(outRel.relName, outTable, sizeof(outRel.relName) - 1);
    strncpy(outRel.fileName, outFileName, sizeof(outRel.fileName) - 1);
    outRel.recordSize = record_size;
    outRel.attrCount = attrCount;
    outRel.recordCount = total_records;
    outRel.blockCount = total_blocks;
    outRel.isOrdered = 1;
    strncpy(outRel.orderedAttr, orderedAttr, sizeof(outRel.orderedAttr) - 1);
    outRel.indexCount = 0;

    if (CAT_RegisterTable(&outRel, outAttrs, attrCount) != CAT_OK) {
        return -1;
    }

    if (CAT_UpdateTableStats(outTable,
                             total_records,
                             total_blocks,
                             1,
                             orderedAttr) != CAT_OK) {
        CAT_DropTable(outTable);
        return -1;
    }

    return 0;
}

/* Public API */

SORT_ErrorCode SORT_ToTempFile(int srcHpFd, const RelCatEntry *rel, const AttrCatEntry *keyAttr, char *outTempPath, size_t outTempPathLen) {
    if (srcHpFd < 0 || rel == NULL || keyAttr == NULL ||
        outTempPath == NULL || outTempPathLen == 0) {
        return SORT_ERROR;
    }
    outTempPath[0] = '\0';

    int total_records = 0;
    int total_blocks = 0;
    int last_block_recs = 0;
    int record_size = 0;
    int max_recs = 0;

    if (read_heap_layout(srcHpFd,
                         &total_records,
                         &total_blocks,
                         &last_block_recs,
                         &record_size,
                         &max_recs) != 0) {
        return SORT_ERROR;
    }
    if (record_size != rel->recordSize) {
        return SORT_ERROR;
    }

    SortSpec spec;
    if (init_sort_spec(&spec, record_size, max_recs, keyAttr) != 0) {
        return SORT_ERROR;
    }

    if (make_temp_path(outTempPath, outTempPathLen, "gb_sort", "tabl") != 0) {
        return SORT_ERROR;
    }
    remove(outTempPath);

    if (HP_CreateFile(outTempPath, record_size) != HP_OK) {
        outTempPath[0] = '\0';
        return SORT_ERROR;
    }

    int tmp_fd = -1;
    if (HP_OpenFile(outTempPath, &tmp_fd) != HP_OK) {
        remove(outTempPath);
        outTempPath[0] = '\0';
        return SORT_ERROR;
    }

    if (total_records > 0 && total_blocks > 0) {
        if (external_sort_to_dest(srcHpFd, tmp_fd, total_blocks, last_block_recs, &spec) != 0 ||
            HP_SyncMetadata(tmp_fd, total_records, total_blocks, last_block_recs) != HP_OK) {
            HP_CloseFile(tmp_fd);
            remove(outTempPath);
            outTempPath[0] = '\0';
            return SORT_ERROR;
        }
    }

    if (HP_CloseFile(tmp_fd) != HP_OK) {
        remove(outTempPath);
        outTempPath[0] = '\0';
        return SORT_ERROR;
    }

    return SORT_OK;
}

SORT_ErrorCode SORT_Table(const char *tableName, const char *attrName, const char *outTable) {
    if (tableName == NULL || tableName[0] == '\0' ||
        attrName == NULL || attrName[0] == '\0') {
        return SORT_ERROR;
    }
    if (is_catalog_table(tableName)) {
        return SORT_ERROR;
    }

    RelCatEntry rel;
    AttrCatEntry keyAttr;
    if (CAT_GetTableInfo(tableName, &rel) != CAT_OK ||
        CAT_GetAttrInfo(tableName, attrName, &keyAttr) != CAT_OK) {
        return SORT_ERROR;
    }
    if (strlen(attrName) >= sizeof(rel.orderedAttr)) {
        return SORT_ERROR;
    }

    char outFileName[DBSH_FILE_NAME_LEN];
    outFileName[0] = '\0';

    if (outTable != NULL) {
        if (!is_valid_table_name(outTable) ||
            is_catalog_table(outTable) ||
            strcmp(tableName, outTable) == 0) {
            return SORT_ERROR;
        }

        RelCatEntry dummy;
        if (CAT_GetTableInfo(outTable, &dummy) != CAT_NOTFOUND) {
            return SORT_ERROR;
        }

        int written = snprintf(outFileName,
                               sizeof(outFileName),
                               "%s/%s.tabl",
                               DBSH_DATA_DIR,
                               outTable);
        if (written < 0 || (size_t)written >= sizeof(outFileName)) {
            return SORT_ERROR;
        }
    }

    int src_fd = -1;
    if (HP_OpenFile(rel.fileName, &src_fd) != HP_OK) {
        return SORT_ERROR;
    }

    int total_records = 0;
    int total_blocks = 0;
    int last_block_recs = 0;
    int record_size = 0;
    int max_recs = 0;

    if (read_heap_layout(src_fd,
                         &total_records,
                         &total_blocks,
                         &last_block_recs,
                         &record_size,
                         &max_recs) != 0 ||
        record_size != rel.recordSize) {
        HP_CloseFile(src_fd);
        return SORT_ERROR;
    }

    SortSpec spec;
    if (init_sort_spec(&spec, record_size, max_recs, &keyAttr) != 0) {
        HP_CloseFile(src_fd);
        return SORT_ERROR;
    }

    /* Fast path 1: Empty table */
    if (total_records == 0 || total_blocks == 0) {
        if (HP_CloseFile(src_fd) != HP_OK) {
            return SORT_ERROR;
        }

        if (outTable == NULL) {
            return (CAT_UpdateTableStats(tableName, 0, 0, 1, attrName) == CAT_OK)
                       ? SORT_OK
                       : SORT_ERROR;
        }

        if (HP_CreateFile(outFileName, record_size) != HP_OK) {
            return SORT_ERROR;
        }
        if (register_output_table(tableName,
                                  outTable,
                                  outFileName,
                                  attrName,
                                  record_size,
                                  0,
                                  0) != 0) {
            remove(outFileName);
            return SORT_ERROR;
        }
        return SORT_OK;
    }

    /* Fast path 2: Already ordered on the requested attribute */
    int already_ordered = (rel.isOrdered == 1 && strcmp(rel.orderedAttr, attrName) == 0);
    if (already_ordered && outTable == NULL) {
        return (HP_CloseFile(src_fd) == HP_OK) ? SORT_OK : SORT_ERROR;
    }

    /* INTO <outTable>: non-destructive sort (or direct copy if already ordered) */
    if (outTable != NULL) {
        if (HP_CreateFile(outFileName, record_size) != HP_OK) {
            HP_CloseFile(src_fd);
            return SORT_ERROR;
        }

        int dst_fd = -1;
        if (HP_OpenFile(outFileName, &dst_fd) != HP_OK) {
            HP_CloseFile(src_fd);
            remove(outFileName);
            return SORT_ERROR;
        }

        int op_rc = already_ordered
                        ? copy_heap_blocks(src_fd, 1, dst_fd, 1, total_blocks, 1)
                        : external_sort_to_dest(src_fd, dst_fd, total_blocks, last_block_recs, &spec);

        if (op_rc != 0 ||
            HP_SyncMetadata(dst_fd, total_records, total_blocks, last_block_recs) != HP_OK) {
            HP_CloseFile(dst_fd);
            HP_CloseFile(src_fd);
            remove(outFileName);
            return SORT_ERROR;
        }

        int close_dst = (HP_CloseFile(dst_fd) == HP_OK);
        int close_src = (HP_CloseFile(src_fd) == HP_OK);
        if (!close_dst || !close_src) {
            remove(outFileName);
            return SORT_ERROR;
        }

        if (register_output_table(tableName,
                                  outTable,
                                  outFileName,
                                  attrName,
                                  record_size,
                                  total_records,
                                  total_blocks) != 0) {
            remove(outFileName);
            return SORT_ERROR;
        }
        return SORT_OK;
    }

    /* In-place order: sort blocks, update catalog stats, rebuild any ISAM indexes */
    if (external_sort_in_place(src_fd, total_blocks, last_block_recs, &spec) != 0) {
        CAT_UpdateTableStats(tableName, total_records, total_blocks, 0, "");
        drop_all_table_indexes(tableName);
        HP_CloseFile(src_fd);
        return SORT_ERROR;
    }

    if (CAT_UpdateTableStats(tableName,
                             total_records,
                             total_blocks,
                             1,
                             attrName) != CAT_OK) {
        drop_all_table_indexes(tableName);
        HP_CloseFile(src_fd);
        return SORT_ERROR;
    }

    if (rebuild_table_indexes(tableName,
                              src_fd,
                              total_blocks,
                              record_size,
                              max_recs) != 0) {
        HP_CloseFile(src_fd);
        return SORT_ERROR;
    }

    return (HP_CloseFile(src_fd) == HP_OK) ? SORT_OK : SORT_ERROR;
}