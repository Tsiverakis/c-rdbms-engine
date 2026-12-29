#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bf.h"
#include "isam.h"

/* Βοηθητική συνάρτηση που μετρά πόσα αποτελέσματα επιστρέφει η ISAM_GetNextEntry και επαληθεύει ότι κάθε επιστρεφόμενο blockID είναι έγκυρο. */
static int count_isam_matches(int fd, const void *val, int op, int expected_mod){
    int count=0;
    int block_id=-1;
    ISAM_ErrorCode rc;

    while((rc= ISAM_GetNextEntry(fd, val, op, &block_id)) == ISAM_OK){
        if(expected_mod > 0){
            assert(block_id % 1000 == expected_mod);
        }
        count++;
    }
    assert(rc==ISAM_EOVAL);
    return count;
}

/* Test 1: Ακέραιο πεδίο "id" (500 εγγραφές, διπλότυπα, unsorted -> sorted) */
static void test_int_index(void){
    const char *base_name="data/sort_test";
    const char *idx_file="data/sort_test-id.isam";
    int fd=-1;

    ISAM_DestroyIndex(idx_file);
    assert(ISAM_CreateIndex(base_name, "id", TYPE_INT, sizeof(int))==ISAM_OK);
    assert(ISAM_OpenIndexFile(idx_file, &fd)==ISAM_OK);

    /* Εισάγουμε 500 εγγραφές σε ψευδο-τυχαία σειρά. */
    /* Κάθε κλειδί 1..100 εμφανίζεται ακριβώς 5 φορές, με block_id = k + 1000*rep. */
    const int total=500;
    for(int i=0; i<total; i++){
        int key=((i*37) % 100)+1;
        int block_id=key+(i/100) * 1000;
        assert(ISAM_InsertEntry(fd, &key, &block_id)==ISAM_OK);
    }

    /* 1α. Αναζήτηση ΠΡΙΝ την ταξινόμηση (σειριακή σάρωση Level 1) */
    int q_mid=42;
    assert(count_isam_matches(fd, &q_mid, EQUAL, q_mid)==5);

    /* 1β. Εξωτερική ταξινόμηση και δημιουργία Level 2 */
    assert(ISAM_SortAscending(fd)==ISAM_OK);

    /* 1γ. Αναζήτηση ΜΕΤΑ την ταξινόμηση (EQUAL σε min, mid, max, non-existent) */
    int q_min=1;
    int q_max=100;
    int q_none=999;
    assert(count_isam_matches(fd, &q_min, EQUAL, q_min)==5);
    assert(count_isam_matches(fd, &q_mid, EQUAL, q_mid)==5);
    assert(count_isam_matches(fd, &q_max, EQUAL, q_max)==5);
    assert(count_isam_matches(fd, &q_none, EQUAL, -1)==0);

    /* 1δ. Ερωτήματα εύρους (LESS_THAN, LESS_EQUAL, GREATER_THAN, GREATER_EQUAL) */
    int q_lt=4; /* Κλειδιά 1, 2, 3 -> 3 * 5 = 15 εγγραφές (<= -> 20) */
    int q_gt = 97; /* Κλειδιά 98, 99, 100 -> 3 * 5 = 15 εγγραφές (>= -> 20) */
    assert(count_isam_matches(fd, &q_lt, LESS_THAN, -1)==15);
    assert(count_isam_matches(fd, &q_lt, LESS_EQUAL, -1)==20);
    assert(count_isam_matches(fd, &q_gt, GREATER_THAN, -1)==15);
    assert(count_isam_matches(fd, &q_gt, GREATER_EQUAL, -1)==20);

    /* 1ε. Διακοπή ενεργής σάρωσης στη μέση και επαναφορά του iterator */
    int dummy_block=-1;
    assert(ISAM_GetNextEntry(fd, &q_gt, GREATER_THAN, &dummy_block)==ISAM_OK);
    assert(count_isam_matches(fd, &q_mid, EQUAL, q_mid)==5);

    assert(ISAM_CloseIndexFile(fd)==ISAM_OK);
    assert(ISAM_DestroyIndex(idx_file)==ISAM_OK);
    assert(db_pin_count()==0);
    printf("[PASS] test_int_index (500 entries, duplicates, range queries & iterator reset)\n");
}

/* Test 2: Πεδίο συμβολοσειράς "firstname" (25 bytes -> unaligned 29B slots) */
static void test_string_index(void){
    const char *base_name="data/sort_test";
    const char *idx_file="data/sort_test-firstname.isam";
    int fd=-1;

    ISAM_DestroyIndex(idx_file);
    assert(ISAM_CreateIndex(base_name, "firstname", TYPE_CHAR, 25)==ISAM_OK);
    assert(ISAM_OpenIndexFile(idx_file, &fd)==ISAM_OK);

    /* Εισάγουμε 200 εγγραφές σε φθίνουσα σειρά ("User_099" .. "User_000" x2) */
    char key_buf[25];
    for(int i=199; i>=0; i--){
        memset(key_buf, 0, sizeof(key_buf));
        snprintf(key_buf, sizeof(key_buf), "User_%03d", i%100);

        int block_id=i+1;
        assert(ISAM_InsertEntry(fd, key_buf, &block_id)==ISAM_OK);
    }

    assert(ISAM_SortAscending(fd)==ISAM_OK);

    /* EQUAL για "User_050" -> 2 εγγραφές */
    memset(key_buf, 0, sizeof(key_buf));
    snprintf(key_buf, sizeof(key_buf), "User_050");
    assert(count_isam_matches(fd, key_buf, EQUAL, -1)==2);

    /* LESS_THAN / LESS_EQUAL για "User_005" ("User_000".."User_004") -> 10 / 12 εγγραφές */
    memset(key_buf, 0, sizeof(key_buf));
    snprintf(key_buf, sizeof(key_buf), "User_005");
    assert(count_isam_matches(fd, key_buf, LESS_THAN, -1)==10);
    assert(count_isam_matches(fd, key_buf, LESS_EQUAL, -1)==12);

    /* GREATER_THAN / GREATER_EQUAL για "User_094" ("User_095".."User_099") -> 10 / 12 εγγραφές */
    memset(key_buf, 0, sizeof(key_buf));
    snprintf(key_buf, sizeof(key_buf), "User_094");
    assert(count_isam_matches(fd, key_buf, GREATER_THAN, -1)==10);
    assert(count_isam_matches(fd, key_buf, GREATER_EQUAL, -1)==12);

    assert(ISAM_CloseIndexFile(fd)==ISAM_OK);
    assert(ISAM_DestroyIndex(idx_file)==ISAM_OK);
    assert(db_pin_count()==0);
    printf("[PASS] test_string_index (200 entries, 25-byte unaligned keys)\n");
}

/* Test 3: Πεδίο TYPE_FLOAT (50,000 εγγραφές -> multi-pass merge, αρνητικοί, κλασματικοί, διπλότυπα) */
static void test_float_index(void){
    const char *base_name="data/sort_test";
    const char *idx_file="data/sort_test-salary.isam";
    int fd=-1;

    ISAM_DestroyIndex(idx_file);
    assert(ISAM_CreateIndex(base_name, "salary", TYPE_FLOAT, sizeof(float))==ISAM_OK);
    assert(ISAM_OpenIndexFile(idx_file, &fd)==ISAM_OK);

    /* 50,000 εγγραφές: 1000 κλειδιά [-250.0, +249.5] ανά 0.5f, 50 φορές το καθένα */
    const int total=50000;
    for(int i=0; i<total; i++){
        int bucket=(i*37) % 1000;
        float key=((float)bucket - 500.0f) * 0.5f;
        int block_id=i+1;
        assert(ISAM_InsertEntry(fd, &key, &block_id)==ISAM_OK);
    }

    assert(ISAM_SortAscending(fd)==ISAM_OK);

    int blocks=0;
    assert(ISAM_GetBlockCount(fd, &blocks)==ISAM_OK);
    assert(blocks==808); /* 1 (meta) + 794 (L1) + 13 (L2) */

    float q_neg=-250.0f;
    float q_zero=0.0f;
    float q_frac=12.5f;
    float q_lt=-248.5f;  /* buckets 0,1,2 -> 150 (<), buckets 0..3 -> 200 (<=) */
    float q_gt=248.0f;   /* buckets 997..999 -> 150 (>), buckets 996..999 -> 200 (>=) */

    assert(count_isam_matches(fd, &q_neg, EQUAL, -1)==50);
    assert(count_isam_matches(fd, &q_zero, EQUAL, -1)==50);
    assert(count_isam_matches(fd, &q_frac, EQUAL, -1)==50);
    assert(count_isam_matches(fd, &q_lt, LESS_THAN, -1)==150);
    assert(count_isam_matches(fd, &q_lt, LESS_EQUAL, -1)==200);
    assert(count_isam_matches(fd, &q_gt, GREATER_THAN, -1)==150);
    assert(count_isam_matches(fd, &q_gt, GREATER_EQUAL, -1)==200);

    assert(ISAM_CloseIndexFile(fd)==ISAM_OK);
    assert(ISAM_DestroyIndex(idx_file)==ISAM_OK);
    assert(db_pin_count()==0);
    printf("[PASS] test_float_index (50,000 entries, multi-pass merge & all 5 ops)\n");
}

/* Test 4: CHAR(4) (4B non-int), CHAR(40) (>32B swap fix + multi-pass), CHAR(248) (max key) */
static void test_char4_and_large_keys(void){
    /* 4α. CHAR(4) λεξικογραφική ταξινόμηση (όχι 4-byte int) */
    const char *base_name="data/sort_test";
    const char *idx4="data/sort_test-code4.isam";
    int fd=-1;

    ISAM_DestroyIndex(idx4);
    assert(ISAM_CreateIndex(base_name, "code4", TYPE_CHAR, 4)==ISAM_OK);
    assert(ISAM_OpenIndexFile(idx4, &fd)==ISAM_OK);

    const char *keys4[4]={"ZZZZ", "ABCD", "0010", "0002"};
    for(int i=0; i<4; i++){
        int block_id=100+i;
        assert(ISAM_InsertEntry(fd, keys4[i], &block_id)==ISAM_OK);
    }

    assert(ISAM_SortAscending(fd)==ISAM_OK);

    int bid=-1;
    assert(ISAM_GetNextEntry(fd, "0010", LESS_THAN, &bid)==ISAM_OK);
    assert(bid==103); /* μόνο το "0002" */
    assert(ISAM_GetNextEntry(fd, "0010", LESS_THAN, &bid)==ISAM_EOVAL);
    assert(count_isam_matches(fd, "0010", LESS_EQUAL, -1)==2);
    assert(count_isam_matches(fd, "ABCD", GREATER_EQUAL, -1)==2);

    assert(ISAM_CloseIndexFile(fd)==ISAM_OK);
    assert(ISAM_DestroyIndex(idx4)==ISAM_OK);

    /* 4β. CHAR(40) (44B entries -> ελέγχει το παλιό >32 swap bug + Phase 2 merge) */
    const char *idx40="data/sort_test-desc40.isam";
    ISAM_DestroyIndex(idx40);
    assert(ISAM_CreateIndex(base_name, "desc40", TYPE_CHAR, 40)==ISAM_OK);
    assert(ISAM_OpenIndexFile(idx40, &fd)==ISAM_OK);

    char key40[40];
    for(int i=0; i<1000; i++){
        unsigned k=(unsigned)((i*37) % 100);
        memset(key40, 0, sizeof(key40));
        snprintf(key40, sizeof(key40), "LongPrefix_SwapOver32Bytes_%03u", k);
        int block_id=i+1;
        assert(ISAM_InsertEntry(fd, key40, &block_id)==ISAM_OK);
    }

    assert(ISAM_SortAscending(fd)==ISAM_OK);

    memset(key40, 0, sizeof(key40));
    snprintf(key40, sizeof(key40), "LongPrefix_SwapOver32Bytes_%03u", 42u);
    assert(count_isam_matches(fd, key40, EQUAL, -1)==10);

    memset(key40, 0, sizeof(key40));
    snprintf(key40, sizeof(key40), "LongPrefix_SwapOver32Bytes_%03u", 5u);
    assert(count_isam_matches(fd, key40, LESS_THAN, -1)==50);
    assert(count_isam_matches(fd, key40, LESS_EQUAL, -1)==60);

    memset(key40, 0, sizeof(key40));
    snprintf(key40, sizeof(key40), "LongPrefix_SwapOver32Bytes_%03u", 94u);
    assert(count_isam_matches(fd, key40, GREATER_THAN, -1)==50);
    assert(count_isam_matches(fd, key40, GREATER_EQUAL, -1)==60);

    assert(ISAM_CloseIndexFile(fd)==ISAM_OK);
    assert(ISAM_DestroyIndex(idx40)==ISAM_OK);

    /* 4γ. CHAR(248) (μέγιστο μήκος κλειδιού: 252B entries -> 2 ανά block) */
    const char *idx248="data/sort_test-max248.isam";
    ISAM_DestroyIndex(idx248);
    assert(ISAM_CreateIndex(base_name, "max248", TYPE_CHAR, ISAM_MAX_KEY_LEN)==ISAM_OK);
    assert(ISAM_OpenIndexFile(idx248, &fd)==ISAM_OK);

    char key248[ISAM_MAX_KEY_LEN];
    for(int i=9; i>=0; i--){
        memset(key248, 0, sizeof(key248));
        snprintf(key248, sizeof(key248), "MaxKey_%03d", i);
        int block_id=i+1;
        assert(ISAM_InsertEntry(fd, key248, &block_id)==ISAM_OK);
    }

    assert(ISAM_SortAscending(fd)==ISAM_OK);

    memset(key248, 0, sizeof(key248));
    snprintf(key248, sizeof(key248), "MaxKey_005");
    assert(count_isam_matches(fd, key248, EQUAL, -1)==1);

    memset(key248, 0, sizeof(key248));
    snprintf(key248, sizeof(key248), "MaxKey_002");
    assert(count_isam_matches(fd, key248, LESS_EQUAL, -1)==3);

    memset(key248, 0, sizeof(key248));
    snprintf(key248, sizeof(key248), "MaxKey_007");
    assert(count_isam_matches(fd, key248, GREATER_EQUAL, -1)==3);

    assert(ISAM_CloseIndexFile(fd)==ISAM_OK);
    assert(ISAM_DestroyIndex(idx248)==ISAM_OK);
    assert(db_pin_count()==0);
    printf("[PASS] test_char4_and_large_keys (CHAR(4), CHAR(40) multi-pass, CHAR(248))\n");
}

/* Test 5: Έλεγχοι σφαλμάτων (invalid attrLen, double-open, NOT_EQUAL, NaN) */
static void test_error_cases(void){
    const char *base_name="data/err_test";
    const char *idx_file="data/err_test-val.isam";
    int fd=-1, fd2=-1, bid=-1;

    assert(ISAM_CreateIndex(base_name, "bad_int", TYPE_INT, 8)==ISAM_ERROR);
    assert(ISAM_CreateIndex(base_name, "bad_flt", TYPE_FLOAT, 8)==ISAM_ERROR);
    assert(ISAM_CreateIndex(base_name, "bad_c0", TYPE_CHAR, 0)==ISAM_ERROR);
    assert(ISAM_CreateIndex(base_name, "bad_c249", TYPE_CHAR, ISAM_MAX_KEY_LEN+1)==ISAM_ERROR);

    ISAM_DestroyIndex(idx_file);
    assert(ISAM_CreateIndex(base_name, "val", TYPE_FLOAT, sizeof(float))==ISAM_OK);
    assert(ISAM_OpenIndexFile(idx_file, &fd)==ISAM_OK);
    assert(ISAM_OpenIndexFile(idx_file, &fd2)==ISAM_ERROR);

    float nan_val=strtof("NAN", NULL);
    float ok_val=1.5f;
    int blk=1;
    assert(ISAM_InsertEntry(fd, &nan_val, &blk)==ISAM_ERROR);
    assert(ISAM_InsertEntry(fd, &ok_val, &blk)==ISAM_OK);
    assert(ISAM_GetNextEntry(fd, &ok_val, NOT_EQUAL, &bid)==ISAM_ERROR);
    assert(ISAM_GetNextEntry(fd, &nan_val, EQUAL, &bid)==ISAM_ERROR);

    assert(ISAM_CloseIndexFile(fd)==ISAM_OK);
    assert(ISAM_DestroyIndex(idx_file)==ISAM_OK);
    assert(db_pin_count()==0);
    printf("[PASS] test_error_cases (invalid specs, double-open, NOT_EQUAL & NaN)\n");
}

int main(void){
    BF_Init(LRU);

    test_int_index();
    test_string_index();
    test_float_index();
    test_char4_and_large_keys();
    test_error_cases();

    ISAM_Close();
    assert(db_pin_count()==0);
    assert(BF_Close()==BF_OK);
    printf("All standalone ISAM sort tests passed! (Total I/Os: %ld)\n", total_ios);
    return 0;
}