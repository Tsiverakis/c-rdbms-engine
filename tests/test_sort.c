#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "catalog.h"
#include "common.h"
#include "hp_file.h"
#include "isam.h"
#include "sort.h"

/* =========================================================================
 * Minimal Embedded HP_* Mock (Real libbf.so + db_bf_* wrappers)
 * Matches include/hp_file.h contract byte-for-byte.
 * ========================================================================= */

typedef struct MockHPOpenFile {
    int in_use;
    int fd;
    char filename[DBSH_FILE_NAME_LEN];
    BF_Block *block0;
    HP_info *info;
    int meta_dirty;
} MockHPOpenFile;

static MockHPOpenFile mock_hp_files[BF_MAX_OPEN_FILES];

static MockHPOpenFile *mock_hp_find(int fileDesc) {
    if (fileDesc < 0) {
        return NULL;
    }
    for (int i = 0; i < BF_MAX_OPEN_FILES; i++) {
        if (mock_hp_files[i].in_use && mock_hp_files[i].fd == fileDesc) {
            return &mock_hp_files[i];
        }
    }
    return NULL;
}

HP_ErrorCode HP_CreateFile(const char *fileName, int recordSize) {
    if (fileName == NULL || fileName[0] == '\0' ||
        recordSize <= 0 || recordSize > HP_MAX_RECORD_SIZE) {
        return HP_ERROR;
    }
    if (BF_CreateFile(fileName) != BF_OK) {
        return HP_ERROR;
    }

    int fd = -1;
    if (BF_OpenFile(fileName, &fd) != BF_OK) {
        remove(fileName);
        return HP_ERROR;
    }

    BF_Block *blk = NULL;
    BF_Block_Init(&blk);
    if (blk == NULL || db_bf_allocate_block(fd, blk) != BF_OK) {
        if (blk != NULL) {
            BF_Block_Destroy(&blk);
        }
        BF_CloseFile(fd);
        remove(fileName);
        return HP_ERROR;
    }

    char *data = BF_Block_GetData(blk);
    memset(data, 0, BF_BLOCK_SIZE);

    HP_info info;
    memset(&info, 0, sizeof(info));
    strncpy(info.magic, HP_MAGIC, HP_MAGIC_LEN - 1);
    info.record_size = recordSize;
    info.max_records_per_block = (BF_BLOCK_SIZE - HP_BLOCK_HEADER_SIZE) / recordSize;
    info.total_records = 0;
    info.last_block_id = 0;
    info.last_block_records = 0;
    memcpy(data, &info, sizeof(info));

    BF_Block_SetDirty(blk);
    if (db_bf_unpin_block(blk) != BF_OK) {
        BF_Block_Destroy(&blk);
        BF_CloseFile(fd);
        remove(fileName);
        return HP_ERROR;
    }
    BF_Block_Destroy(&blk);

    if (BF_CloseFile(fd) != BF_OK) {
        remove(fileName);
        return HP_ERROR;
    }
    return HP_OK;
}

HP_ErrorCode HP_OpenFile(const char *fileName, int *fileDesc) {
    if (fileName == NULL || fileDesc == NULL) {
        return HP_ERROR;
    }

    int free_slot = -1;
    for (int i = 0; i < BF_MAX_OPEN_FILES; i++) {
        if (mock_hp_files[i].in_use) {
            if (strcmp(mock_hp_files[i].filename, fileName) == 0) {
                return HP_ERROR; /* reject double-open */
            }
        } else if (free_slot == -1) {
            free_slot = i;
        }
    }
    if (free_slot == -1) {
        return HP_ERROR;
    }

    int fd = -1;
    if (BF_OpenFile(fileName, &fd) != BF_OK) {
        return HP_ERROR;
    }

    BF_Block *blk0 = NULL;
    BF_Block_Init(&blk0);
    if (blk0 == NULL || db_bf_get_block(fd, 0, blk0) != BF_OK) {
        if (blk0 != NULL) {
            BF_Block_Destroy(&blk0);
        }
        BF_CloseFile(fd);
        return HP_ERROR;
    }

    HP_info *info = (HP_info *)BF_Block_GetData(blk0);
    if (info == NULL ||
        strncmp(info->magic, HP_MAGIC, HP_MAGIC_LEN) != 0 ||
        info->record_size <= 0 ||
        info->record_size > HP_MAX_RECORD_SIZE ||
        info->max_records_per_block != (BF_BLOCK_SIZE - HP_BLOCK_HEADER_SIZE) / info->record_size) {
        db_bf_unpin_block(blk0);
        BF_Block_Destroy(&blk0);
        BF_CloseFile(fd);
        return HP_ERROR;
    }

    mock_hp_files[free_slot].in_use = 1;
    mock_hp_files[free_slot].fd = fd;
    memset(mock_hp_files[free_slot].filename, 0, sizeof(mock_hp_files[free_slot].filename));
    strncpy(mock_hp_files[free_slot].filename, fileName, DBSH_FILE_NAME_LEN - 1);
    mock_hp_files[free_slot].block0 = blk0;
    mock_hp_files[free_slot].info = info;
    mock_hp_files[free_slot].meta_dirty = 0; /* NEVER dirty Block 0 on open */

    *fileDesc = fd;
    return HP_OK;
}

HP_ErrorCode HP_CloseFile(int fileDesc) {
    MockHPOpenFile *slot = mock_hp_find(fileDesc);
    if (slot == NULL) {
        return HP_ERROR;
    }

    if (slot->meta_dirty) {
        BF_Block_SetDirty(slot->block0);
    }
    BF_ErrorCode unpin_rc = db_bf_unpin_block(slot->block0);
    BF_Block_Destroy(&slot->block0);
    BF_ErrorCode close_rc = BF_CloseFile(slot->fd);

    memset(slot, 0, sizeof(*slot));
    return (unpin_rc == BF_OK && close_rc == BF_OK) ? HP_OK : HP_ERROR;
}

HP_ErrorCode HP_CloseAll(void) {
    HP_ErrorCode res = HP_OK;
    for (int i = 0; i < BF_MAX_OPEN_FILES; i++) {
        if (mock_hp_files[i].in_use) {
            if (HP_CloseFile(mock_hp_files[i].fd) != HP_OK) {
                res = HP_ERROR;
            }
        }
    }
    return res;
}

HP_ErrorCode HP_InsertEntry(int fileDesc, const void *record) {
    MockHPOpenFile *slot = mock_hp_find(fileDesc);
    if (slot == NULL || record == NULL) {
        return HP_ERROR;
    }

    HP_info *info = slot->info;
    BF_Block *blk = NULL;
    BF_Block_Init(&blk);
    if (blk == NULL) {
        return HP_ERROR;
    }

    int need_new = (info->last_block_id == 0 ||
                    info->last_block_records >= info->max_records_per_block);

    if (need_new) {
        if (db_bf_allocate_block(slot->fd, blk) != BF_OK) {
            BF_Block_Destroy(&blk);
            return HP_ERROR;
        }
        char *data = BF_Block_GetData(blk);
        memset(data, 0, BF_BLOCK_SIZE);
        int count = 1;
        memcpy(data, &count, sizeof(int));
        memcpy(data + HP_BLOCK_HEADER_SIZE, record, (size_t)info->record_size);
        BF_Block_SetDirty(blk);
        if (db_bf_unpin_block(blk) != BF_OK) {
            BF_Block_Destroy(&blk);
            return HP_ERROR;
        }
        info->last_block_id++;
        info->last_block_records = 1;
        info->total_records++;
        slot->meta_dirty = 1;
    } else {
        if (db_bf_get_block(slot->fd, info->last_block_id, blk) != BF_OK) {
            BF_Block_Destroy(&blk);
            return HP_ERROR;
        }
        char *data = BF_Block_GetData(blk);
        int pos = info->last_block_records;
        memcpy(data + HP_BLOCK_HEADER_SIZE + pos * info->record_size,
               record,
               (size_t)info->record_size);
        int count = pos + 1;
        memcpy(data, &count, sizeof(int));
        BF_Block_SetDirty(blk);
        if (db_bf_unpin_block(blk) != BF_OK) {
            BF_Block_Destroy(&blk);
            return HP_ERROR;
        }
        info->last_block_records = count;
        info->total_records++;
        slot->meta_dirty = 1;
    }

    BF_Block_Destroy(&blk);
    return HP_OK;
}

HP_ErrorCode HP_GetEntry(int fileDesc, int blockid, int position, void *record) {
    MockHPOpenFile *slot = mock_hp_find(fileDesc);
    if (slot == NULL || record == NULL ||
        blockid < 1 || blockid > slot->info->last_block_id || position < 0) {
        return HP_ERROR;
    }

    BF_Block *blk = NULL;
    BF_Block_Init(&blk);
    if (blk == NULL || db_bf_get_block(slot->fd, blockid, blk) != BF_OK) {
        if (blk != NULL) {
            BF_Block_Destroy(&blk);
        }
        return HP_ERROR;
    }

    char *data = BF_Block_GetData(blk);
    int count = 0;
    memcpy(&count, data, sizeof(int));
    if (position >= count) {
        db_bf_unpin_block(blk);
        BF_Block_Destroy(&blk);
        return HP_EOF;
    }

    memcpy(record,
           data + HP_BLOCK_HEADER_SIZE + position * slot->info->record_size,
           (size_t)slot->info->record_size);
    db_bf_unpin_block(blk);
    BF_Block_Destroy(&blk);
    return HP_OK;
}

HP_ErrorCode HP_UpdateEntry(int fileDesc, int blockid, int position, const void *record) {
    MockHPOpenFile *slot = mock_hp_find(fileDesc);
    if (slot == NULL || record == NULL ||
        blockid < 1 || blockid > slot->info->last_block_id || position < 0) {
        return HP_ERROR;
    }

    BF_Block *blk = NULL;
    BF_Block_Init(&blk);
    if (blk == NULL || db_bf_get_block(slot->fd, blockid, blk) != BF_OK) {
        if (blk != NULL) {
            BF_Block_Destroy(&blk);
        }
        return HP_ERROR;
    }

    char *data = BF_Block_GetData(blk);
    int count = 0;
    memcpy(&count, data, sizeof(int));
    if (position >= count) {
        db_bf_unpin_block(blk);
        BF_Block_Destroy(&blk);
        return HP_EOF;
    }

    memcpy(data + HP_BLOCK_HEADER_SIZE + position * slot->info->record_size,
           record,
           (size_t)slot->info->record_size);
    BF_Block_SetDirty(blk);
    db_bf_unpin_block(blk);
    BF_Block_Destroy(&blk);
    return HP_OK;
}

HP_ErrorCode HP_GetBlockCount(int fileDesc, int *num_blocks) {
    MockHPOpenFile *slot = mock_hp_find(fileDesc);
    if (slot == NULL || num_blocks == NULL) {
        return HP_ERROR;
    }
    *num_blocks = slot->info->last_block_id;
    return HP_OK;
}

HP_ErrorCode HP_GetRecordCount(int fileDesc, int *num_records) {
    MockHPOpenFile *slot = mock_hp_find(fileDesc);
    if (slot == NULL || num_records == NULL) {
        return HP_ERROR;
    }
    *num_records = slot->info->total_records;
    return HP_OK;
}

HP_ErrorCode HP_GetRecordSize(int fileDesc, int *record_size) {
    MockHPOpenFile *slot = mock_hp_find(fileDesc);
    if (slot == NULL || record_size == NULL) {
        return HP_ERROR;
    }
    *record_size = slot->info->record_size;
    return HP_OK;
}

HP_ErrorCode HP_GetMaxRecordsPerBlock(int fileDesc, int *max_records) {
    MockHPOpenFile *slot = mock_hp_find(fileDesc);
    if (slot == NULL || max_records == NULL) {
        return HP_ERROR;
    }
    *max_records = slot->info->max_records_per_block;
    return HP_OK;
}

HP_ErrorCode HP_SyncMetadata(int fileDesc,
                             int total_records,
                             int last_block_id,
                             int last_block_records) {
    MockHPOpenFile *slot = mock_hp_find(fileDesc);
    if (slot == NULL || total_records < 0 || last_block_id < 0 || last_block_records < 0) {
        return HP_ERROR;
    }
    slot->info->total_records = total_records;
    slot->info->last_block_id = last_block_id;
    slot->info->last_block_records = last_block_records;
    slot->meta_dirty = 1;
    return HP_OK;
}

/* =========================================================================
 * Minimal Embedded In-Memory CAT_* Mock
 * Matches include/catalog.h contract.
 * ========================================================================= */

#define MOCK_MAX_ATTR_ROWS (DBSH_MAX_TABLES * 16)

typedef struct { int used; RelCatEntry e; } MockRelRow;
typedef struct { int used; AttrCatEntry e; } MockAttrRow;
typedef struct { int used; IdxCatEntry e; } MockIdxRow;

static MockRelRow mock_rels[DBSH_MAX_TABLES];
static MockAttrRow mock_attrs[MOCK_MAX_ATTR_ROWS];
static MockIdxRow mock_idxs[DBSH_MAX_INDEXES];

CAT_ErrorCode CAT_Init(const char *dbDir) {
    memset(mock_rels, 0, sizeof(mock_rels));
    memset(mock_attrs, 0, sizeof(mock_attrs));
    memset(mock_idxs, 0, sizeof(mock_idxs));
    if (dbDir != NULL && dbDir[0] != '\0') {
        if (mkdir(dbDir, 0755) != 0 && errno != EEXIST) {
            return CAT_ERROR;
        }
    }
    return CAT_OK;
}

CAT_ErrorCode CAT_Close(void) {
    return CAT_OK;
}

CAT_ErrorCode CAT_RegisterTable(const RelCatEntry *rel,
                                const AttrCatEntry *attrs,
                                int attrCount) {
    if (rel == NULL || attrs == NULL || attrCount <= 0 || attrCount > DBSH_MAX_ATTRS) {
        return CAT_ERROR;
    }
    for (int i = 0; i < DBSH_MAX_TABLES; i++) {
        if (mock_rels[i].used && strcmp(mock_rels[i].e.relName, rel->relName) == 0) {
            return CAT_EXISTS;
        }
    }

    int rel_slot = -1;
    for (int i = 0; i < DBSH_MAX_TABLES; i++) {
        if (!mock_rels[i].used) {
            rel_slot = i;
            break;
        }
    }
    if (rel_slot == -1) {
        return CAT_ERROR;
    }

    int attr_slots[DBSH_MAX_ATTRS];
    int found = 0;
    for (int i = 0; i < MOCK_MAX_ATTR_ROWS && found < attrCount; i++) {
        if (!mock_attrs[i].used) {
            attr_slots[found++] = i;
        }
    }
    if (found < attrCount) {
        return CAT_ERROR;
    }

    mock_rels[rel_slot].used = 1;
    mock_rels[rel_slot].e = *rel;
    for (int i = 0; i < attrCount; i++) {
        mock_attrs[attr_slots[i]].used = 1;
        mock_attrs[attr_slots[i]].e = attrs[i];
    }
    return CAT_OK;
}

CAT_ErrorCode CAT_DropTable(const char *relName) {
    if (relName == NULL ||
        strcmp(relName, "relations") == 0 ||
        strcmp(relName, "rel-attribs") == 0 ||
        strcmp(relName, "indx") == 0) {
        return CAT_ERROR;
    }

    int found = 0;
    for (int i = 0; i < DBSH_MAX_TABLES; i++) {
        if (mock_rels[i].used && strcmp(mock_rels[i].e.relName, relName) == 0) {
            mock_rels[i].used = 0;
            found = 1;
            break;
        }
    }
    if (!found) {
        return CAT_NOTFOUND;
    }

    for (int i = 0; i < MOCK_MAX_ATTR_ROWS; i++) {
        if (mock_attrs[i].used && strcmp(mock_attrs[i].e.relName, relName) == 0) {
            mock_attrs[i].used = 0;
        }
    }
    for (int i = 0; i < DBSH_MAX_INDEXES; i++) {
        if (mock_idxs[i].used && strcmp(mock_idxs[i].e.relName, relName) == 0) {
            mock_idxs[i].used = 0;
        }
    }
    return CAT_OK;
}

CAT_ErrorCode CAT_GetTableInfo(const char *relName, RelCatEntry *outRel) {
    if (relName == NULL || outRel == NULL) {
        return CAT_ERROR;
    }
    for (int i = 0; i < DBSH_MAX_TABLES; i++) {
        if (mock_rels[i].used && strcmp(mock_rels[i].e.relName, relName) == 0) {
            *outRel = mock_rels[i].e;
            return CAT_OK;
        }
    }
    return CAT_NOTFOUND;
}

CAT_ErrorCode CAT_GetTableSchema(const char *relName,
                                 AttrCatEntry *outAttrs,
                                 int *outCount) {
    if (relName == NULL || outAttrs == NULL || outCount == NULL) {
        return CAT_ERROR;
    }
    int count = 0;
    for (int i = 0; i < MOCK_MAX_ATTR_ROWS; i++) {
        if (mock_attrs[i].used && strcmp(mock_attrs[i].e.relName, relName) == 0) {
            if (count >= DBSH_MAX_ATTRS) {
                return CAT_ERROR;
            }
            outAttrs[count++] = mock_attrs[i].e;
        }
    }
    if (count == 0) {
        return CAT_NOTFOUND;
    }
    for (int i = 1; i < count; i++) {
        AttrCatEntry key = outAttrs[i];
        int j = i - 1;
        while (j >= 0 && outAttrs[j].attrPos > key.attrPos) {
            outAttrs[j + 1] = outAttrs[j];
            j--;
        }
        outAttrs[j + 1] = key;
    }
    *outCount = count;
    return CAT_OK;
}

CAT_ErrorCode CAT_GetAttrInfo(const char *relName,
                              const char *attrName,
                              AttrCatEntry *outAttr) {
    if (relName == NULL || attrName == NULL || outAttr == NULL) {
        return CAT_ERROR;
    }
    for (int i = 0; i < MOCK_MAX_ATTR_ROWS; i++) {
        if (mock_attrs[i].used &&
            strcmp(mock_attrs[i].e.relName, relName) == 0 &&
            strcmp(mock_attrs[i].e.attrName, attrName) == 0) {
            *outAttr = mock_attrs[i].e;
            return CAT_OK;
        }
    }
    return CAT_NOTFOUND;
}

CAT_ErrorCode CAT_UpdateTableStats(const char *relName,
                                   int recordCount,
                                   int blockCount,
                                   int isOrdered,
                                   const char *orderedAttr) {
    if (relName == NULL) {
        return CAT_ERROR;
    }
    for (int i = 0; i < DBSH_MAX_TABLES; i++) {
        if (mock_rels[i].used && strcmp(mock_rels[i].e.relName, relName) == 0) {
            mock_rels[i].e.recordCount = recordCount;
            mock_rels[i].e.blockCount = blockCount;
            mock_rels[i].e.isOrdered = isOrdered;
            memset(mock_rels[i].e.orderedAttr, 0, sizeof(mock_rels[i].e.orderedAttr));
            if (isOrdered && orderedAttr != NULL) {
                strncpy(mock_rels[i].e.orderedAttr,
                        orderedAttr,
                        sizeof(mock_rels[i].e.orderedAttr) - 1);
            }
            return CAT_OK;
        }
    }
    return CAT_NOTFOUND;
}

CAT_ErrorCode CAT_RegisterIndex(const IdxCatEntry *idx) {
    if (idx == NULL) {
        return CAT_ERROR;
    }
    int slot = -1;
    for (int i = 0; i < DBSH_MAX_INDEXES; i++) {
        if (mock_idxs[i].used) {
            if (strcmp(mock_idxs[i].e.relName, idx->relName) == 0 &&
                strcmp(mock_idxs[i].e.attrName, idx->attrName) == 0) {
                return CAT_EXISTS;
            }
        } else if (slot == -1) {
            slot = i;
        }
    }
    if (slot == -1) {
        return CAT_ERROR;
    }

    mock_idxs[slot].used = 1;
    mock_idxs[slot].e = *idx;

    for (int i = 0; i < MOCK_MAX_ATTR_ROWS; i++) {
        if (mock_attrs[i].used &&
            strcmp(mock_attrs[i].e.relName, idx->relName) == 0 &&
            strcmp(mock_attrs[i].e.attrName, idx->attrName) == 0) {
            mock_attrs[i].e.hasIndex = 1;
        }
    }
    for (int i = 0; i < DBSH_MAX_TABLES; i++) {
        if (mock_rels[i].used && strcmp(mock_rels[i].e.relName, idx->relName) == 0) {
            mock_rels[i].e.indexCount++;
        }
    }
    return CAT_OK;
}

CAT_ErrorCode CAT_DropIndex(const char *relName, const char *attrName) {
    if (relName == NULL || attrName == NULL) {
        return CAT_ERROR;
    }
    int found = 0;
    for (int i = 0; i < DBSH_MAX_INDEXES; i++) {
        if (mock_idxs[i].used &&
            strcmp(mock_idxs[i].e.relName, relName) == 0 &&
            strcmp(mock_idxs[i].e.attrName, attrName) == 0) {
            mock_idxs[i].used = 0;
            found = 1;
            break;
        }
    }
    if (!found) {
        return CAT_NOTFOUND;
    }

    for (int i = 0; i < MOCK_MAX_ATTR_ROWS; i++) {
        if (mock_attrs[i].used &&
            strcmp(mock_attrs[i].e.relName, relName) == 0 &&
            strcmp(mock_attrs[i].e.attrName, attrName) == 0) {
            mock_attrs[i].e.hasIndex = 0;
        }
    }
    for (int i = 0; i < DBSH_MAX_TABLES; i++) {
        if (mock_rels[i].used && strcmp(mock_rels[i].e.relName, relName) == 0) {
            if (mock_rels[i].e.indexCount > 0) {
                mock_rels[i].e.indexCount--;
            }
        }
    }
    return CAT_OK;
}

CAT_ErrorCode CAT_GetIndexInfo(const char *relName,
                               const char *attrName,
                               IdxCatEntry *outIdx) {
    if (relName == NULL || attrName == NULL || outIdx == NULL) {
        return CAT_ERROR;
    }
    for (int i = 0; i < DBSH_MAX_INDEXES; i++) {
        if (mock_idxs[i].used &&
            strcmp(mock_idxs[i].e.relName, relName) == 0 &&
            strcmp(mock_idxs[i].e.attrName, attrName) == 0) {
            *outIdx = mock_idxs[i].e;
            return CAT_OK;
        }
    }
    return CAT_NOTFOUND;
}

CAT_ErrorCode CAT_GetAllTables(RelCatEntry *outRels, int maxRels, int *outCount) {
    if (outRels == NULL || outCount == NULL || maxRels <= 0) {
        return CAT_ERROR;
    }
    int c = 0;
    for (int i = 0; i < DBSH_MAX_TABLES && c < maxRels; i++) {
        if (mock_rels[i].used) {
            outRels[c++] = mock_rels[i].e;
        }
    }
    *outCount = c;
    return CAT_OK;
}

CAT_ErrorCode CAT_GetTableIndexes(const char *relName,
                                  IdxCatEntry *outIdxs,
                                  int maxIdxs,
                                  int *outCount) {
    if (outIdxs == NULL || outCount == NULL || maxIdxs <= 0) {
        return CAT_ERROR;
    }
    int c = 0;
    for (int i = 0; i < DBSH_MAX_INDEXES && c < maxIdxs; i++) {
        if (mock_idxs[i].used &&
            (relName == NULL || strcmp(mock_idxs[i].e.relName, relName) == 0)) {
            outIdxs[c++] = mock_idxs[i].e;
        }
    }
    *outCount = c;
    return CAT_OK;
}

/* =========================================================================
 * Test Schema, Generators & Verification Helpers
 * Packed 52-byte tuple:
 *   [0..3]   id    : TYPE_INT   (4 bytes)
 *   [4..7]   score : TYPE_FLOAT (4 bytes)
 *   [8..11]  code  : TYPE_CHAR  (4 bytes — 4-byte non-int test!)
 *   [12..51] label : TYPE_CHAR  (40 bytes — >32-byte swap test!)
 * ========================================================================= */

#define TEST_REC_SIZE 52
#define OFF_ID        0
#define OFF_SCORE     4
#define OFF_CODE      8
#define LEN_CODE      4
#define OFF_LABEL     12
#define LEN_LABEL     40

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (!(cond)) {                                                        \
            fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, (msg)); \
            exit(EXIT_FAILURE);                                               \
        }                                                                     \
    } while (0)

typedef struct MultisetDigest {
    int count;
    uint64_t sum_hash;
    uint64_t xor_hash;
} MultisetDigest;

static uint32_t rng_state = 0x12345678u;

static uint32_t next_rand(void) {
    rng_state = rng_state * 1664525u + 1013904223u;
    return rng_state;
}

static uint64_t fnv1a_64(const void *buf, size_t len) {
    const unsigned char *p = (const unsigned char *)buf;
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static void digest_add(MultisetDigest *d, const char *rec, int rec_size) {
    uint64_t h = fnv1a_64(rec, (size_t)rec_size);
    d->count++;
    d->sum_hash += h;
    d->xor_hash ^= h;
}

static uint64_t hash_file_bytes(const char *path, long *out_size) {
    FILE *fp = fopen(path, "rb");
    CHECK(fp != NULL, "fopen failed for file byte hash");

    unsigned char buf[4096];
    uint64_t h = 14695981039346656037ULL;
    long total = 0;
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) {
        total += (long)n;
        for (size_t i = 0; i < n; i++) {
            h ^= (uint64_t)buf[i];
            h *= 1099511628211ULL;
        }
    }
    fclose(fp);
    if (out_size != NULL) {
        *out_size = total;
    }
    return h;
}

static void build_test_record(char rec[TEST_REC_SIZE], int row_idx, int include_extremes) {
    memset(rec, 0, TEST_REC_SIZE);

    int id = (int)(next_rand() % 100000u) - 50000;
    float score = ((float)((int)(next_rand() % 20000u) - 10000)) / 37.5f;

    if (include_extremes) {
        if (row_idx == 0) {
            id = INT_MAX;
            score = (float)NAN;
        } else if (row_idx == 1) {
            id = INT_MIN;
            score = -0.0f;
        } else if (row_idx == 2) {
            id = 0;
            score = 0.0f;
        } else if (row_idx % 1000 == 0) {
            score = (float)NAN;
        }
    }

    char code[LEN_CODE];
    for (int i = 0; i < LEN_CODE; i++) {
        code[i] = (char)('A' + (next_rand() % 26u)); /* full-width, not null-terminated */
    }

    char label[LEN_LABEL];
    memset(label, 0, sizeof(label));
    snprintf(label,
             sizeof(label),
             "lbl_%04u_long_payload_%06d_%c%c%c%c",
             next_rand() % 10000u,
             row_idx,
             code[0],
             code[1],
             code[2],
             code[3]);

    memcpy(rec + OFF_ID, &id, sizeof(int));
    memcpy(rec + OFF_SCORE, &score, sizeof(float));
    memcpy(rec + OFF_CODE, code, LEN_CODE);
    memcpy(rec + OFF_LABEL, label, LEN_LABEL);
}

static void create_and_populate_table(const char *tableName,
                                      int num_rows,
                                      int include_extremes,
                                      MultisetDigest *out_digest) {
    char path[DBSH_FILE_NAME_LEN];
    snprintf(path, sizeof(path), "%s/%s.tabl", DBSH_DATA_DIR, tableName);
    remove(path);

    CHECK(HP_CreateFile(path, TEST_REC_SIZE) == HP_OK, "HP_CreateFile failed");

    int fd = -1;
    CHECK(HP_OpenFile(path, &fd) == HP_OK, "HP_OpenFile failed");

    MultisetDigest d = { 0, 0, 0 };
    for (int i = 0; i < num_rows; i++) {
        char rec[TEST_REC_SIZE];
        build_test_record(rec, i, include_extremes);
        CHECK(HP_InsertEntry(fd, rec) == HP_OK, "HP_InsertEntry failed");
        digest_add(&d, rec, TEST_REC_SIZE);
    }

    int blocks = 0;
    CHECK(HP_GetBlockCount(fd, &blocks) == HP_OK, "HP_GetBlockCount failed");
    CHECK(HP_CloseFile(fd) == HP_OK, "HP_CloseFile failed");

    AttrCatEntry attrs[4];
    memset(attrs, 0, sizeof(attrs));

    strncpy(attrs[0].relName, tableName, DBSH_REL_NAME_LEN - 1);
    strncpy(attrs[0].attrName, "id", DBSH_ATTR_NAME_LEN - 1);
    attrs[0].attrType = TYPE_INT;
    attrs[0].attrLen = 4;
    attrs[0].offset = OFF_ID;
    attrs[0].attrPos = 0;

    strncpy(attrs[1].relName, tableName, DBSH_REL_NAME_LEN - 1);
    strncpy(attrs[1].attrName, "score", DBSH_ATTR_NAME_LEN - 1);
    attrs[1].attrType = TYPE_FLOAT;
    attrs[1].attrLen = 4;
    attrs[1].offset = OFF_SCORE;
    attrs[1].attrPos = 1;

    strncpy(attrs[2].relName, tableName, DBSH_REL_NAME_LEN - 1);
    strncpy(attrs[2].attrName, "code", DBSH_ATTR_NAME_LEN - 1);
    attrs[2].attrType = TYPE_CHAR;
    attrs[2].attrLen = LEN_CODE;
    attrs[2].offset = OFF_CODE;
    attrs[2].attrPos = 2;

    strncpy(attrs[3].relName, tableName, DBSH_REL_NAME_LEN - 1);
    strncpy(attrs[3].attrName, "label", DBSH_ATTR_NAME_LEN - 1);
    attrs[3].attrType = TYPE_CHAR;
    attrs[3].attrLen = LEN_LABEL;
    attrs[3].offset = OFF_LABEL;
    attrs[3].attrPos = 3;

    RelCatEntry rel;
    memset(&rel, 0, sizeof(rel));
    strncpy(rel.relName, tableName, DBSH_REL_NAME_LEN - 1);
    strncpy(rel.fileName, path, DBSH_FILE_NAME_LEN - 1);
    rel.recordSize = TEST_REC_SIZE;
    rel.attrCount = 4;
    rel.recordCount = num_rows;
    rel.blockCount = blocks;
    rel.isOrdered = 0;
    rel.indexCount = 0;

    CHECK(CAT_RegisterTable(&rel, attrs, 4) == CAT_OK, "CAT_RegisterTable failed");
    if (out_digest != NULL) {
        *out_digest = d;
    }
}

static int compare_rec_by_attr(const char *a, const char *b, const AttrCatEntry *attr) {
    const char *ka = a + attr->offset;
    const char *kb = b + attr->offset;
    if (attr->attrType == TYPE_INT) {
        int va = 0, vb = 0;
        memcpy(&va, ka, sizeof(int));
        memcpy(&vb, kb, sizeof(int));
        return (va < vb) ? -1 : (va > vb ? 1 : 0);
    }
    if (attr->attrType == TYPE_FLOAT) {
        float va = 0.0f, vb = 0.0f;
        memcpy(&va, ka, sizeof(float));
        memcpy(&vb, kb, sizeof(float));
        int an = (va != va), bn = (vb != vb);
        if (an || bn) {
            return (an && bn) ? 0 : (an ? 1 : -1);
        }
        return (va < vb) ? -1 : (va > vb ? 1 : 0);
    }
    return strncmp(ka, kb, (size_t)attr->attrLen);
}

static void verify_heap_sorted(const char *filePath,
                               const AttrCatEntry *attr,
                               const MultisetDigest *expected) {
    int fd = -1;
    CHECK(HP_OpenFile(filePath, &fd) == HP_OK, "HP_OpenFile failed in verify");

    int total_recs = 0, total_blocks = 0, rec_size = 0, max_recs = 0;
    CHECK(HP_GetRecordCount(fd, &total_recs) == HP_OK, "HP_GetRecordCount failed");
    CHECK(HP_GetBlockCount(fd, &total_blocks) == HP_OK, "HP_GetBlockCount failed");
    CHECK(HP_GetRecordSize(fd, &rec_size) == HP_OK, "HP_GetRecordSize failed");
    CHECK(HP_GetMaxRecordsPerBlock(fd, &max_recs) == HP_OK, "HP_GetMaxRecordsPerBlock failed");
    CHECK(total_recs == expected->count, "Record count mismatch after sort");

    BF_Block *blk = NULL;
    BF_Block_Init(&blk);
    CHECK(blk != NULL, "BF_Block_Init failed");

    char prev[TEST_REC_SIZE];
    int has_prev = 0;
    MultisetDigest actual = { 0, 0, 0 };

    for (int b = 1; b <= total_blocks; b++) {
        CHECK(db_bf_get_block(fd, b, blk) == BF_OK, "db_bf_get_block failed in verify");
        char *data = BF_Block_GetData(blk);
        int cnt = 0;
        memcpy(&cnt, data, sizeof(int));
        if (b < total_blocks) {
            CHECK(cnt == max_recs, "Non-final block is not densely packed");
        }
        for (int s = 0; s < cnt; s++) {
            char *rec = data + HP_BLOCK_HEADER_SIZE + s * rec_size;
            if (has_prev) {
                CHECK(compare_rec_by_attr(prev, rec, attr) <= 0,
                      "Sort order violation (not globally ascending)");
            }
            memcpy(prev, rec, (size_t)rec_size);
            has_prev = 1;
            digest_add(&actual, rec, rec_size);
        }
        CHECK(db_bf_unpin_block(blk) == BF_OK, "db_bf_unpin_block failed");
    }

    BF_Block_Destroy(&blk);
    CHECK(HP_CloseFile(fd) == HP_OK, "HP_CloseFile failed in verify");

    CHECK(actual.count == expected->count, "Scanned tuple count mismatch");
    CHECK(actual.sum_hash == expected->sum_hash, "Multiset sum_hash mismatch (data altered/lost)");
    CHECK(actual.xor_hash == expected->xor_hash, "Multiset xor_hash mismatch (data altered/lost)");
}

static void build_isam_on_table(const char *tableName, const char *attrName) {
    RelCatEntry rel;
    AttrCatEntry attr;
    CHECK(CAT_GetTableInfo(tableName, &rel) == CAT_OK, "CAT_GetTableInfo failed");
    CHECK(CAT_GetAttrInfo(tableName, attrName, &attr) == CAT_OK, "CAT_GetAttrInfo failed");

    char prefix[DBSH_FILE_NAME_LEN];
    char idxPath[DBSH_FILE_NAME_LEN];
    snprintf(prefix, sizeof(prefix), "%s/%s", DBSH_DATA_DIR, tableName);
    snprintf(idxPath, sizeof(idxPath), "%s/%s-%s.isam", DBSH_DATA_DIR, tableName, attrName);
    remove(idxPath);

    CHECK(ISAM_CreateIndex(prefix, attrName, attr.attrType, attr.attrLen) == ISAM_OK,
          "ISAM_CreateIndex failed");

    int idx_fd = -1, hp_fd = -1;
    CHECK(ISAM_OpenIndexFile(idxPath, &idx_fd) == ISAM_OK, "ISAM_OpenIndexFile failed");
    CHECK(HP_OpenFile(rel.fileName, &hp_fd) == HP_OK, "HP_OpenFile failed");

    BF_Block *blk = NULL;
    BF_Block_Init(&blk);
    for (int b = 1; b <= rel.blockCount; b++) {
        CHECK(db_bf_get_block(hp_fd, b, blk) == BF_OK, "db_bf_get_block failed");
        char *data = BF_Block_GetData(blk);
        int cnt = 0;
        memcpy(&cnt, data, sizeof(int));
        for (int s = 0; s < cnt; s++) {
            char *rec = data + HP_BLOCK_HEADER_SIZE + s * rel.recordSize;
            CHECK(ISAM_InsertEntry(idx_fd, rec + attr.offset, &b) == ISAM_OK,
                  "ISAM_InsertEntry failed");
        }
        CHECK(db_bf_unpin_block(blk) == BF_OK, "db_bf_unpin_block failed");
    }
    BF_Block_Destroy(&blk);
    CHECK(HP_CloseFile(hp_fd) == HP_OK, "HP_CloseFile failed");

    CHECK(ISAM_SortAscending(idx_fd) == ISAM_OK, "ISAM_SortAscending failed");
    int idx_blocks = 0;
    CHECK(ISAM_GetBlockCount(idx_fd, &idx_blocks) == ISAM_OK, "ISAM_GetBlockCount failed");
    CHECK(ISAM_CloseIndexFile(idx_fd) == ISAM_OK, "ISAM_CloseIndexFile failed");

    IdxCatEntry entry;
    memset(&entry, 0, sizeof(entry));
    strncpy(entry.indexFileName, idxPath, DBSH_FILE_NAME_LEN - 1);
    strncpy(entry.relName, tableName, DBSH_REL_NAME_LEN - 1);
    strncpy(entry.attrName, attrName, DBSH_ATTR_NAME_LEN - 1);
    entry.attrType = attr.attrType;
    entry.attrLen = attr.attrLen;
    entry.isSorted = 1;
    entry.blockCount = idx_blocks;
    CHECK(CAT_RegisterIndex(&entry) == CAT_OK, "CAT_RegisterIndex failed");
}

static void assert_no_leftover_temps(void) {
    DIR *dir = opendir(DBSH_DATA_DIR);
    CHECK(dir != NULL, "opendir(data) failed");
    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        if (strncmp(de->d_name, ".sort", 5) == 0 ||
            strncmp(de->d_name, ".gb_sort", 8) == 0 ||
            strncmp(de->d_name, ".isam_sort", 10) == 0) {
            fprintf(stderr, "[FAIL] Leftover temp file found: %s/%s\n", DBSH_DATA_DIR, de->d_name);
            closedir(dir);
            exit(EXIT_FAILURE);
        }
    }
    closedir(dir);
}

static void cleanup_table_files(const char *tableName) {
    IdxCatEntry idxs[DBSH_MAX_INDEXES];
    int idxCount = 0;
    if (CAT_GetTableIndexes(tableName, idxs, DBSH_MAX_INDEXES, &idxCount) == CAT_OK) {
        for (int i = 0; i < idxCount; i++) {
            remove(idxs[i].indexFileName);
        }
    }
    RelCatEntry rel;
    if (CAT_GetTableInfo(tableName, &rel) == CAT_OK) {
        remove(rel.fileName);
        CAT_DropTable(tableName);
    }
}

/* =========================================================================
 * Test Cases
 * ========================================================================= */

static void test_guards_and_edge_cases(void) {
    printf("[TEST 1] Guards, empty, 1-row, exact block multiple...\n");

    CHECK(SORT_Table(NULL, "id", NULL) == SORT_ERROR, "NULL table should fail");
    CHECK(SORT_Table("relations", "relName", NULL) == SORT_ERROR, "Catalog table should fail");
    CHECK(SORT_Table("rel-attribs", "attrName", NULL) == SORT_ERROR, "Catalog table should fail");
    CHECK(SORT_Table("indx", "relName", NULL) == SORT_ERROR, "Catalog table should fail");
    CHECK(SORT_Table("missing", "id", NULL) == SORT_ERROR, "Missing table should fail");

    /* Empty table */
    MultisetDigest d_empty;
    create_and_populate_table("t_empty", 0, 0, &d_empty);
    CHECK(SORT_Table("t_empty", "id", "t_empty") == SORT_ERROR, "INTO same table should fail");
    CHECK(SORT_Table("t_empty", "no_col", NULL) == SORT_ERROR, "Missing attr should fail");
    CHECK(SORT_Table("t_empty", "id", "t_empty_out") == SORT_OK, "Empty INTO failed");
    CHECK(SORT_Table("t_empty", "id", "t_empty_out") == SORT_ERROR, "Existing INTO should fail");
    CHECK(SORT_Table("t_empty", "id", NULL) == SORT_OK, "Empty in-place failed");

    RelCatEntry rel;
    CHECK(CAT_GetTableInfo("t_empty", &rel) == CAT_OK &&
          rel.isOrdered == 1 && strcmp(rel.orderedAttr, "id") == 0,
          "Empty in-place catalog mismatch");
    CHECK(CAT_GetTableInfo("t_empty_out", &rel) == CAT_OK &&
          rel.isOrdered == 1 && rel.recordCount == 0 && rel.blockCount == 0 && rel.indexCount == 0,
          "Empty INTO catalog mismatch");
    CHECK(db_pin_count() == 0, "Pin leak after empty table test");

    /* 1-row table */
    MultisetDigest d_one;
    AttrCatEntry idAttr;
    create_and_populate_table("t_one", 1, 0, &d_one);
    CHECK(CAT_GetAttrInfo("t_one", "id", &idAttr) == CAT_OK, "GetAttrInfo failed");
    CHECK(SORT_Table("t_one", "id", "t_one_out") == SORT_OK, "1-row INTO failed");
    verify_heap_sorted("data/t_one_out.tabl", &idAttr, &d_one);
    CHECK(SORT_Table("t_one", "id", NULL) == SORT_OK, "1-row in-place failed");
    verify_heap_sorted("data/t_one.tabl", &idAttr, &d_one);
    CHECK(db_pin_count() == 0, "Pin leak after 1-row test");

    /* Exact multiple of max_records_per_block (9 * 60 = 540 rows -> 60 full blocks -> forces Phase 2) */
    MultisetDigest d_exact;
    create_and_populate_table("t_exact", 540, 1, &d_exact);
    CHECK(SORT_Table("t_exact", "id", "t_exact_out") == SORT_OK, "Exact-multiple INTO failed");
    verify_heap_sorted("data/t_exact_out.tabl", &idAttr, &d_exact);
    CHECK(SORT_Table("t_exact", "id", NULL) == SORT_OK, "Exact-multiple in-place failed");
    verify_heap_sorted("data/t_exact.tabl", &idAttr, &d_exact);
    CHECK(db_pin_count() == 0, "Pin leak after exact-multiple test");

    /* Already-ordered fast paths */
    db_io_reset();
    CHECK(SORT_Table("t_exact", "id", NULL) == SORT_OK, "Already-ordered in-place failed");
    CHECK(db_io_get() <= 2, "Already-ordered in-place did unnecessary sort I/Os");

    long orig_sz = 0, copy_sz = 0;
    uint64_t orig_h = hash_file_bytes("data/t_exact.tabl", &orig_sz);
    CHECK(SORT_Table("t_exact", "id", "t_exact_copy") == SORT_OK, "Already-ordered INTO failed");
    verify_heap_sorted("data/t_exact_copy.tabl", &idAttr, &d_exact);
    uint64_t copy_h = hash_file_bytes("data/t_exact_copy.tabl", &copy_sz);
    CHECK(orig_sz == copy_sz && orig_h == copy_h, "Already-ordered INTO copy mismatch");
    CHECK(db_pin_count() == 0, "Pin leak after already-ordered test");

    cleanup_table_files("t_empty");
    cleanup_table_files("t_empty_out");
    cleanup_table_files("t_one");
    cleanup_table_files("t_one_out");
    cleanup_table_files("t_exact");
    cleanup_table_files("t_exact_out");
    cleanup_table_files("t_exact_copy");
    assert_no_leftover_temps();
    printf("  -> PASS\n");
}

static void test_50k_all_types_non_destructive(void) {
    printf("[TEST 2] 50,000-row stress test (INT, FLOAT+NaN, CHAR(4), CHAR(40)) + non-destructive INTO...\n");

    MultisetDigest d50k;
    create_and_populate_table("big50k", 50000, 1, &d50k);

    long src_size_before = 0;
    uint64_t src_hash_before = hash_file_bytes("data/big50k.tabl", &src_size_before);

    const char *cols[4] = { "id", "score", "code", "label" };
    const char *outs[4] = { "big50k_id", "big50k_score", "big50k_code", "big50k_label" };

    for (int i = 0; i < 4; i++) {
        AttrCatEntry attr;
        CHECK(CAT_GetAttrInfo("big50k", cols[i], &attr) == CAT_OK, "GetAttrInfo failed");

        db_io_reset();
        CHECK(SORT_Table("big50k", cols[i], outs[i]) == SORT_OK, "50k INTO sort failed");
        printf("  -> sorted 50,000 rows by %-5s into %-12s (Total I/Os: %ld)\n",
               cols[i], outs[i], db_io_get());

        /* Source file MUST remain byte-for-byte identical */
        long src_size_after = 0;
        uint64_t src_hash_after = hash_file_bytes("data/big50k.tabl", &src_size_after);
        CHECK(src_size_before == src_size_after && src_hash_before == src_hash_after,
              "Source table was mutated during ORDER ... INTO!");

        RelCatEntry outRel;
        AttrCatEntry outAttrs[DBSH_MAX_ATTRS];
        int attrCount = 0;
        CHECK(CAT_GetTableInfo(outs[i], &outRel) == CAT_OK, "outTable not registered");
        CHECK(outRel.isOrdered == 1 &&
              strcmp(outRel.orderedAttr, cols[i]) == 0 &&
              outRel.indexCount == 0 &&
              outRel.recordCount == 50000,
              "outTable catalog metadata mismatch");
        CHECK(CAT_GetTableSchema(outs[i], outAttrs, &attrCount) == CAT_OK && attrCount == 4,
              "outTable schema mismatch");
        for (int a = 0; a < attrCount; a++) {
            CHECK(outAttrs[a].hasIndex == 0, "outTable attr should have hasIndex == 0");
        }

        verify_heap_sorted(outRel.fileName, &attr, &d50k);
        CHECK(db_pin_count() == 0, "Pin leak after 50k INTO sort");
        cleanup_table_files(outs[i]);
    }

    /* Also test SORT_ToTempFile on the 50,000-row table (for Day 3 GROUP BY) */
    RelCatEntry rel;
    AttrCatEntry codeAttr;
    CHECK(CAT_GetTableInfo("big50k", &rel) == CAT_OK, "GetTableInfo failed");
    CHECK(CAT_GetAttrInfo("big50k", "code", &codeAttr) == CAT_OK, "GetAttrInfo failed");

    int src_fd = -1;
    CHECK(HP_OpenFile(rel.fileName, &src_fd) == HP_OK, "HP_OpenFile failed");
    int pins_before = db_pin_count();
    char tmp_path[DBSH_FILE_NAME_LEN];
    CHECK(SORT_ToTempFile(src_fd, &rel, &codeAttr, tmp_path, sizeof(tmp_path)) == SORT_OK,
          "SORT_ToTempFile failed");
    CHECK(db_pin_count() == pins_before,
          "SORT_ToTempFile leaked pins or closed srcHpFd!");
    CHECK(HP_CloseFile(src_fd) == HP_OK, "HP_CloseFile(src_fd) failed");
    CHECK(db_pin_count() == 0, "Pin leak after closing src_fd");

    verify_heap_sorted(tmp_path, &codeAttr, &d50k);
    CHECK(remove(tmp_path) == 0, "Failed to remove SORT_ToTempFile output");

    cleanup_table_files("big50k");
    assert_no_leftover_temps();
    printf("  -> PASS\n");
}

static void test_inplace_and_isam_rebuild(void) {
    printf("[TEST 3] In-place ORDER + multi-index ISAM rebuild verification...\n");

    MultisetDigest d_idx;
    create_and_populate_table("idx_tbl", 5000, 0, &d_idx);

    /* Build two ISAM indexes: INT (id) and CHAR(40) (label) */
    build_isam_on_table("idx_tbl", "id");
    build_isam_on_table("idx_tbl", "label");
    CHECK(db_pin_count() == 0, "Pin leak after ISAM build");

    /* Sort in-place on a DIFFERENT column (score) -> every record moves blocks */
    db_io_reset();
    CHECK(SORT_Table("idx_tbl", "score", NULL) == SORT_OK, "In-place sort with indexes failed");
    printf("  -> in-place sort + 2 ISAM rebuilds on 5,000 rows (Total I/Os: %ld)\n", db_io_get());
    CHECK(db_pin_count() == 0, "Pin leak after in-place sort + index rebuild");

    AttrCatEntry scoreAttr, idAttr, labelAttr;
    CHECK(CAT_GetAttrInfo("idx_tbl", "score", &scoreAttr) == CAT_OK, "GetAttrInfo score");
    CHECK(CAT_GetAttrInfo("idx_tbl", "id", &idAttr) == CAT_OK, "GetAttrInfo id");
    CHECK(CAT_GetAttrInfo("idx_tbl", "label", &labelAttr) == CAT_OK, "GetAttrInfo label");
    verify_heap_sorted("data/idx_tbl.tabl", &scoreAttr, &d_idx);

    RelCatEntry rel;
    CHECK(CAT_GetTableInfo("idx_tbl", &rel) == CAT_OK, "GetTableInfo idx_tbl");
    CHECK(rel.isOrdered == 1 &&
          strcmp(rel.orderedAttr, "score") == 0 &&
          rel.indexCount == 2,
          "Catalog metadata wrong after in-place sort + rebuild");
    CHECK(idAttr.hasIndex == 1 && labelAttr.hasIndex == 1, "hasIndex flags lost");

    /* Probe rebuilt indexes for 25 sampled tuples from the newly sorted heap file */
    IdxCatEntry idIdx, labelIdx;
    CHECK(CAT_GetIndexInfo("idx_tbl", "id", &idIdx) == CAT_OK && idIdx.blockCount > 1,
          "id index info invalid");
    CHECK(CAT_GetIndexInfo("idx_tbl", "label", &labelIdx) == CAT_OK && labelIdx.blockCount > 1,
          "label index info invalid");

    int hp_fd = -1, id_fd = -1, lbl_fd = -1;
    CHECK(HP_OpenFile(rel.fileName, &hp_fd) == HP_OK, "HP_OpenFile failed");
    CHECK(ISAM_OpenIndexFile(idIdx.indexFileName, &id_fd) == ISAM_OK, "Open id index failed");
    CHECK(ISAM_OpenIndexFile(labelIdx.indexFileName, &lbl_fd) == ISAM_OK, "Open label index failed");

    for (int sample_b = 1; sample_b <= rel.blockCount; sample_b += 20) {
        char sample_rec[TEST_REC_SIZE];
        CHECK(HP_GetEntry(hp_fd, sample_b, 0, sample_rec) == HP_OK, "HP_GetEntry sample failed");

        int key_id = 0;
        memcpy(&key_id, sample_rec + OFF_ID, sizeof(int));

        int found_block = 0;
        int ret_bid = -1;
        ISAM_ErrorCode rc;
        while ((rc = ISAM_GetNextEntry(id_fd, &key_id, EQUAL, &ret_bid)) == ISAM_OK) {
            if (ret_bid == sample_b) {
                found_block = 1;
            }
            /* Confirm every returned block actually contains at least one tuple with key_id */
            int match_in_blk = 0;
            for (int s = 0; s < 9; s++) {
                char probe[TEST_REC_SIZE];
                if (HP_GetEntry(hp_fd, ret_bid, s, probe) != HP_OK) {
                    break;
                }
                int probe_id = 0;
                memcpy(&probe_id, probe + OFF_ID, sizeof(int));
                if (probe_id == key_id) {
                    match_in_blk = 1;
                    break;
                }
            }
            CHECK(match_in_blk == 1, "Rebuilt INT ISAM returned stale block_id!");
        }
        CHECK(rc == ISAM_EOVAL && found_block == 1, "Rebuilt INT ISAM missed actual block_id!");

        /* Probe rebuilt CHAR(40) index */
        found_block = 0;
        while ((rc = ISAM_GetNextEntry(lbl_fd, sample_rec + OFF_LABEL, EQUAL, &ret_bid)) == ISAM_OK) {
            if (ret_bid == sample_b) {
                found_block = 1;
            }
        }
        CHECK(rc == ISAM_EOVAL && found_block == 1, "Rebuilt CHAR(40) ISAM missed actual block_id!");
    }

    CHECK(ISAM_CloseIndexFile(lbl_fd) == ISAM_OK, "Close label index failed");
    CHECK(ISAM_CloseIndexFile(id_fd) == ISAM_OK, "Close id index failed");
    CHECK(HP_CloseFile(hp_fd) == HP_OK, "Close heap file failed");
    CHECK(db_pin_count() == 0, "Pin leak after ISAM probe test");

    cleanup_table_files("idx_tbl");
    assert_no_leftover_temps();
    printf("  -> PASS\n");
}

int main(void) {
    printf("=== Running Day-2 External Sort Test Suite (DBSH_SORT_BUFFERS=%d) ===\n",
           DBSH_SORT_BUFFERS);

    BF_Init(LRU);
    CHECK(CAT_Init(DBSH_DATA_DIR) == CAT_OK, "CAT_Init failed");

    test_guards_and_edge_cases();
    test_50k_all_types_non_destructive();
    test_inplace_and_isam_rebuild();

    CHECK(HP_CloseAll() == HP_OK, "HP_CloseAll failed");
    ISAM_Close();
    CHECK(CAT_Close() == CAT_OK, "CAT_Close failed");
    CHECK(db_pin_count() == 0, "Final pin count non-zero before BF_Close!");
    BF_Close();
    assert_no_leftover_temps();

    printf("=== ALL SORT TESTS PASSED (0 pin leaks, 0 leftover temp files) ===\n");
    return 0;
}