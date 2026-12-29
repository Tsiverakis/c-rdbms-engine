#ifndef OPERATORS_H
#define OPERATORS_H

#include "common.h"

typedef enum OP_ErrorCode {
    OP_OK    = 0,
    OP_ERROR = -1
} OP_ErrorCode;

/*
 * All operators print formatted tuples to stdout when outTable == NULL,
 * or create + populate + register data/<outTable>.tabl when outTable != NULL.
 *
 * I/O printing convention: dbsh.c calls db_io_reset() before dispatching any
 * operator / SORT_Table call, and prints ">> Total I/Os: %ld\n" afterward.
 */

/* SELECT FROM <tableName> WHERE <attrName> <op> <rawValue> [INTO <outTable>] */
OP_ErrorCode OP_Select(const char *tableName,
                       const char *attrName,
                       OpType op,
                       const char *rawValue,
                       const char *outTable);

/* PROJECT (<attrNames[0..attrCount-1]>) FROM <tableName> [INTO <outTable>] */
OP_ErrorCode OP_Project(const char *tableName,
                        const char *const *attrNames,
                        int attrCount,
                        const char *outTable);

/* JOIN <table1> AND <table2> ON <table1.attr1> = <table2.attr2> [INTO <outTable>] */
OP_ErrorCode OP_Join(const char *table1,
                     const char *attr1,
                     const char *table2,
                     const char *attr2,
                     const char *outTable);

/* GROUP BY <groupAttr> ON <tableName> AGGREGATE <aggFunc>(<aggAttr>) [INTO <outTable>]
 * For COUNT(*), pass aggAttr = "*" (or NULL). */
OP_ErrorCode OP_GroupBy(const char *tableName,
                        const char *groupAttr,
                        AggType aggFunc,
                        const char *aggAttr,
                        const char *outTable);

#endif /* OPERATORS_H */