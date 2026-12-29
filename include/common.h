#ifndef COMMON_H
#define COMMON_H

#include <stddef.h>
#include "bf.h"

/* Mandatory external-sort buffer limit */
#define DBSH_SORT_BUFFERS 50

/* Shared directory and naming limits (sized to avoid truncation on joins/.isam) */
#define DBSH_DATA_DIR       "data"
#define DBSH_REL_NAME_LEN   32
#define DBSH_ATTR_NAME_LEN  64   /* fits "<tableName>.<attrName>" */
#define DBSH_FILE_NAME_LEN  128  /* fits "data/<tableName>-<attrName>.isam" */
#define DBSH_MAX_ATTRS      64
#define DBSH_MAX_INDEXES    64
#define DBSH_MAX_TABLES     128

/* Unified attribute types across HP, Catalog, ISAM, Sort, and Operators */
typedef enum AttrType {
    TYPE_INT   = 0,
    TYPE_CHAR  = 1,
    TYPE_FLOAT = 2
} AttrType;

/* Unified comparison operators */
typedef enum OpType {
    OP_EQ = 1,
    OP_LT = 2,
    OP_GT = 3,
    OP_NE = 4,
    OP_LE = 5,
    OP_GE = 6
} OpType;

#ifndef EQUAL
#define EQUAL         OP_EQ
#endif
#ifndef LESS_THAN
#define LESS_THAN     OP_LT
#endif
#ifndef GREATER_THAN
#define GREATER_THAN  OP_GT
#endif
#ifndef NOT_EQUAL
#define NOT_EQUAL     OP_NE
#endif
#ifndef LESS_EQUAL
#define LESS_EQUAL    OP_LE
#endif
#ifndef GREATER_EQUAL
#define GREATER_EQUAL OP_GE
#endif

/* GROUP BY aggregate functions */
typedef enum AggType {
    AGG_COUNT = 0,
    AGG_SUM   = 1,
    AGG_MIN   = 2,
    AGG_MAX   = 3,
    AGG_AVG   = 4
} AggType;

/* Unified I/O & pin accounting */
extern long total_ios;
extern int debug_pinned_count;

void db_io_reset(void);
long db_io_get(void);
int  db_pin_count(void);

/*
 * Every module MUST call these wrappers instead of raw BF_GetBlock /
 * BF_AllocateBlock / BF_UnpinBlock so total_ios and pin counts are exact.
 */
BF_ErrorCode db_bf_get_block(int desc, int block_num, BF_Block *block);
BF_ErrorCode db_bf_allocate_block(int desc, BF_Block *block);
BF_ErrorCode db_bf_unpin_block(BF_Block *block);

#endif /* COMMON_H */