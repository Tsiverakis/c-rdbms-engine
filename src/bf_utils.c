#include <stddef.h>
#include "common.h"

long total_ios = 0;
int debug_pinned_count = 0;

void db_io_reset(void) {
    total_ios = 0;
}

long db_io_get(void) {
    return total_ios;
}

int db_pin_count(void) {
    return debug_pinned_count;
}

BF_ErrorCode db_bf_get_block(int desc, int block_num, BF_Block *block) {
    if (block == NULL || desc < 0 || block_num < 0) {
        return BF_ERROR;
    }
    BF_ErrorCode rc = BF_GetBlock(desc, block_num, block);
    if (rc == BF_OK) {
        total_ios++;
        debug_pinned_count++;
    }
    return rc;
}

BF_ErrorCode db_bf_allocate_block(int desc, BF_Block *block) {
    if (block == NULL || desc < 0) {
        return BF_ERROR;
    }
    BF_ErrorCode rc = BF_AllocateBlock(desc, block);
    if (rc == BF_OK) {
        total_ios++;
        debug_pinned_count++;
    }
    return rc;
}

BF_ErrorCode db_bf_unpin_block(BF_Block *block) {
    if (block == NULL) {
        return BF_ERROR;
    }
    BF_ErrorCode rc = BF_UnpinBlock(block);
    if (rc == BF_OK) {
        debug_pinned_count--;
    }
    return rc;
}