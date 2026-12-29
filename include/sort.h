#ifndef SORT_H
#define SORT_H

#include "catalog.h"

typedef enum SORT_ErrorCode {
    SORT_OK    = 0,
    SORT_ERROR = -1
} SORT_ErrorCode;

/*
 * Executes: order <tableName> by <attrName> [into <outTable>]
 *   - outTable == NULL: in-place sort, updates relations.tabl, rebuilds existing ISAM indexes.
 *   - outTable != NULL: non-destructive sort into data/<outTable>.tabl, registers new table
 *                       (isOrdered = 1, indexCount = 0), leaves source & its indexes untouched.
 */
SORT_ErrorCode SORT_Table(const char *tableName,
                          const char *attrName,
                          const char *outTable);

/*
 * Internal helper for unsorted GROUP BY:
 *   Non-destructively sorts srcHpFd by keyAttr into a newly created temporary heap file
 *   whose path is written to outTempPath. Caller is responsible for closing and remove()ing it.
 */
SORT_ErrorCode SORT_ToTempFile(int srcHpFd,
                               const RelCatEntry *rel,
                               const AttrCatEntry *keyAttr,
                               char *outTempPath,
                               size_t outTempPathLen);

#endif /* SORT_H */