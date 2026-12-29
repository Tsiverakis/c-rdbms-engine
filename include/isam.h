#ifndef ISAM_H
#define ISAM_H

#include "common.h"

#define ISAM_BUFFERS_FOR_SORTING DBSH_SORT_BUFFERS
#define ISAM_MAGIC               "ISAM2026"
#define ISAM_MAGIC_LEN           16
#define ISAM_ATTR_NAME_LEN       DBSH_ATTR_NAME_LEN
#define ISAM_MAX_KEY_LEN         248 /* entry_size <= 252 -> >= 2 entries per 512B block */
#define ISAM_MAX_FILENAME        256
#define ISAM_BLOCK_HEADER_SIZE   ((int)sizeof(int))

typedef enum ISAM_ErrorCode {
    ISAM_OK    = 0,
    ISAM_ERROR = -1,
    ISAM_EOVAL = -2,
    ISAM_EOF   = -3
} ISAM_ErrorCode;

/* Block 0 On-Disk Metadata */
typedef struct ISAM_info {
    char     magic[ISAM_MAGIC_LEN];
    char     attr_name[ISAM_ATTR_NAME_LEN];
    AttrType attr_type;           /* TYPE_INT, TYPE_CHAR, or TYPE_FLOAT */
    int      attr_len;            /* 4 for INT/FLOAT, 1..248 for CHAR */
    int      entry_size;          /* attr_len + sizeof(int) */
    int      max_entries_per_block;
    int      level1_blocks;       /* blocks 1..level1_blocks */
    int      level2_start_block;  /* level1_blocks + 1 once sorted, else 0 */
    int      level2_blocks;
    int      is_sorted;           /* 0 = unsorted, 1 = sorted + L2 built */
    long     total_entries;
} ISAM_info;

_Static_assert(sizeof(ISAM_info) <= BF_BLOCK_SIZE,
               "ISAM_info must fit inside a single 512-byte BF block");

typedef struct ISAM_Iterator {
    int  active;
    int  last_op;
    char last_value[ISAM_MAX_KEY_LEN];
    int  current_block;
    int  current_slot;
} ISAM_Iterator;

typedef struct ISAM_OpenFile {
    int           in_use;
    int           fileDesc;
    char          filename[ISAM_MAX_FILENAME];
    BF_Block     *block0;
    ISAM_info    *info;
    int           meta_dirty;
    ISAM_Iterator iter;
} ISAM_OpenFile;

/*
 * Creates "<filePrefix>-<attrName>.isam" (pass filePrefix = "data/<tableName>", no ".tabl").
 * Supports TYPE_INT (len 4), TYPE_FLOAT (len 4), and TYPE_CHAR (1..ISAM_MAX_KEY_LEN).
 */
ISAM_ErrorCode ISAM_CreateIndex(const char *filePrefix,
                                const char *attrName,
                                AttrType attrType,
                                int attrLen);

ISAM_ErrorCode ISAM_DestroyIndex(const char *indexFileName);
ISAM_ErrorCode ISAM_OpenIndexFile(const char *indexFileName, int *indexFileDesc);
ISAM_ErrorCode ISAM_CloseIndexFile(int indexFileDesc);

ISAM_ErrorCode ISAM_InsertEntry(int indexFileDesc,
                                const void *entryValue,
                                const void *entryBlockID);

ISAM_ErrorCode ISAM_SortAscending(int indexFileDesc);

/* Supports EQUAL, LESS_THAN, GREATER_THAN, LESS_EQUAL, GREATER_EQUAL. */
ISAM_ErrorCode ISAM_GetNextEntry(int indexFileDesc,
                                 const void *value,
                                 int operation,
                                 int *retBlockID);

/* Returns total BF blocks in the open index file (1 + L1 + L2) for catalog registration. */
ISAM_ErrorCode ISAM_GetBlockCount(int indexFileDesc, int *outBlockCount);

void ISAM_PrintError(const char *errorString);
void ISAM_Close(void);

#endif /* ISAM_H */