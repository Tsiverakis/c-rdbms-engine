#ifndef HP_FILE_H
#define HP_FILE_H

#include "common.h"

#define HP_MAGIC             "HEAP_FILE_V2"
#define HP_MAGIC_LEN         16
#define HP_BLOCK_HEADER_SIZE ((int)sizeof(int))
#define HP_MAX_RECORD_SIZE   (BF_BLOCK_SIZE - HP_BLOCK_HEADER_SIZE)

/*
 * NON-NEGOTIABLE ON-DISK BLOCK CONTRACT (shared by hp_file.c, sort.c, operators.c):
 *   Block 0:
 *     HP_info struct at byte offset 0.
 *   Data Blocks (1 .. last_block_id):
 *     [0 .. 3]                  : int num_records (accessed via memcpy)
 *     [4 + slot * record_size]  : raw fixed-size record bytes (slot in 0..num_records-1)
 *
 * INVARIANTS:
 *   1. HP_OpenFile returns the RAW libbf.so file descriptor in *fileDesc so sort.c and
 *      operators.c can pin data blocks directly via db_bf_get_block().
 *   2. HP_OpenFile MUST NOT call BF_Block_SetDirty(block0) or mutate Block 0 on open.
 *   3. User data tables are densely packed (every block 1..last_block_id-1 holds
 *      max_records_per_block records, and last_block_id holds last_block_records).
 *      Any tombstone deletion flag belongs strictly inside catalog.c, NOT in HP blocks.
 */

typedef enum HP_ErrorCode {
    HP_OK    = 0,
    HP_ERROR = -1,
    HP_EOF   = -2
} HP_ErrorCode;

typedef struct HP_info {
    char magic[HP_MAGIC_LEN];
    int  record_size;
    int  max_records_per_block; /* (BF_BLOCK_SIZE - HP_BLOCK_HEADER_SIZE) / record_size */
    int  total_records;
    int  last_block_id;         /* 0 when empty (only Block 0 exists), >= 1 with data */
    int  last_block_records;    /* valid records in last_block_id */
} HP_info;

_Static_assert(sizeof(HP_info) <= BF_BLOCK_SIZE,
               "HP_info must fit inside a single 512-byte BF block");

/* Creates a new heap file for fixed-size records of recordSize bytes (1..508). */
HP_ErrorCode HP_CreateFile(const char *fileName, int recordSize);

/* Opens an existing heap file; *fileDesc receives the raw BF file descriptor. */
HP_ErrorCode HP_OpenFile(const char *fileName, int *fileDesc);

/* Closes an open heap file (flushing Block 0 only if modified) and unpins Block 0. */
HP_ErrorCode HP_CloseFile(int fileDesc);

/* Closes all currently open heap files (called on dbsh exit). */
HP_ErrorCode HP_CloseAll(void);

/* Appends one record of info->record_size bytes at the end of the heap file. */
HP_ErrorCode HP_InsertEntry(int fileDesc, const void *record);

/* Reads the record at (blockid, position) into caller-provided buffer `record`. */
HP_ErrorCode HP_GetEntry(int fileDesc, int blockid, int position, void *record);

/* Overwrites the existing record at (blockid, position) in place (used by catalog). */
HP_ErrorCode HP_UpdateEntry(int fileDesc, int blockid, int position, const void *record);

/* Metadata getters (read from pinned Block 0 in RAM; 0 I/Os). */
HP_ErrorCode HP_GetBlockCount(int fileDesc, int *num_blocks);
HP_ErrorCode HP_GetRecordCount(int fileDesc, int *num_records);
HP_ErrorCode HP_GetRecordSize(int fileDesc, int *record_size);
HP_ErrorCode HP_GetMaxRecordsPerBlock(int fileDesc, int *max_records);

/* Updates pinned Block 0 metadata in RAM and marks it dirty (for bulk block writers like sort.c). */
HP_ErrorCode HP_SyncMetadata(int fileDesc,
                             int total_records,
                             int last_block_id,
                             int last_block_records);

#endif /* HP_FILE_H */