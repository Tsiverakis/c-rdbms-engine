#ifndef CATALOG_H
#define CATALOG_H

#include "common.h"

/*
 * PATH CONVENTION:
 *   RelCatEntry.fileName      stores full relative path, e.g. "data/employees.tabl"
 *   IdxCatEntry.indexFileName stores full relative path, e.g. "data/employees-id.isam"
 *
 * NOTE ON DELETION:
 *   If catalog.c uses tombstone deletion inside relations.tabl / rel-attribs.tabl /
 *   indx.tabl, wrap these structs in a private struct inside catalog.c (e.g.
 *   { int isDeleted; RelCatEntry entry; }) so the public struct ABI stays clean.
 */

typedef enum CAT_ErrorCode {
    CAT_OK       = 0,
    CAT_ERROR    = -1,
    CAT_NOTFOUND = -2,
    CAT_EXISTS   = -3
} CAT_ErrorCode;

typedef struct RelCatEntry {
    char relName[DBSH_REL_NAME_LEN];      /* unique table name */
    char fileName[DBSH_FILE_NAME_LEN];    /* e.g. "data/employees.tabl" */
    int  recordSize;                      /* total packed record size in bytes */
    int  attrCount;                       /* number of columns */
    int  recordCount;                     /* current tuple count */
    int  blockCount;                      /* current data block count (excl. Block 0) */
    int  isOrdered;                       /* 0: unordered, 1: ordered ascending */
    char orderedAttr[DBSH_ATTR_NAME_LEN]; /* valid when isOrdered == 1 */
    int  indexCount;                      /* active ISAM indexes on this table */
} RelCatEntry;

typedef struct AttrCatEntry {
    char     relName[DBSH_REL_NAME_LEN];
    char     attrName[DBSH_ATTR_NAME_LEN];
    AttrType attrType;
    int      attrLen;   /* 4 for INT/FLOAT, N for CHAR(N) */
    int      offset;    /* byte offset from start of record */
    int      attrPos;   /* 0-based column position */
    int      hasIndex;  /* 0: no ISAM index, 1: ISAM index exists */
} AttrCatEntry;

typedef struct IdxCatEntry {
    char     indexFileName[DBSH_FILE_NAME_LEN]; /* e.g. "data/employees-id.isam" */
    char     relName[DBSH_REL_NAME_LEN];
    char     attrName[DBSH_ATTR_NAME_LEN];
    AttrType attrType;
    int      attrLen;
    int      isSorted;   /* 1: sorted 2-level ISAM */
    int      blockCount; /* total BF blocks in .isam file */
} IdxCatEntry;

_Static_assert(sizeof(RelCatEntry)  <= BF_BLOCK_SIZE - (int)sizeof(int), "RelCatEntry too large");
_Static_assert(sizeof(AttrCatEntry) <= BF_BLOCK_SIZE - (int)sizeof(int), "AttrCatEntry too large");
_Static_assert(sizeof(IdxCatEntry)  <= BF_BLOCK_SIZE - (int)sizeof(int), "IdxCatEntry too large");

/* Core Project 3 Catalog API */
CAT_ErrorCode CAT_Init(const char *dbDir);
CAT_ErrorCode CAT_Close(void);

CAT_ErrorCode CAT_RegisterTable(const RelCatEntry *rel,
                                const AttrCatEntry *attrs,
                                int attrCount);

/* Must return CAT_ERROR for "relations", "rel-attribs", and "indx". */
CAT_ErrorCode CAT_DropTable(const char *relName);

CAT_ErrorCode CAT_GetTableInfo(const char *relName, RelCatEntry *outRel);

/* Populates outAttrs[0..*outCount-1] sorted ascending by attrPos.
 * Caller passes an array of size at least DBSH_MAX_ATTRS. */
CAT_ErrorCode CAT_GetTableSchema(const char *relName,
                                 AttrCatEntry *outAttrs,
                                 int *outCount);

CAT_ErrorCode CAT_GetAttrInfo(const char *relName,
                              const char *attrName,
                              AttrCatEntry *outAttr);

CAT_ErrorCode CAT_UpdateTableStats(const char *relName,
                                   int recordCount,
                                   int blockCount,
                                   int isOrdered,
                                   const char *orderedAttr);

CAT_ErrorCode CAT_RegisterIndex(const IdxCatEntry *idx);
CAT_ErrorCode CAT_DropIndex(const char *relName, const char *attrName);
CAT_ErrorCode CAT_GetIndexInfo(const char *relName,
                               const char *attrName,
                               IdxCatEntry *outIdx);

/* Listing helpers (used by showtables, ishow, and in-place order index rebuild) */
CAT_ErrorCode CAT_GetAllTables(RelCatEntry *outRels, int maxRels, int *outCount);

/* If relName == NULL, returns all indexes across the DB; otherwise only relName's indexes. */
CAT_ErrorCode CAT_GetTableIndexes(const char *relName,
                                  IdxCatEntry *outIdxs,
                                  int maxIdxs,
                                  int *outCount);

#endif /* CATALOG_H */