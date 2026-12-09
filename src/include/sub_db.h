/* ============================================================================
 * SUB Language - Runtime Database Engine (SQLite3 + PostgreSQL Wire v3.0)
 * File: src/include/sub_db.h
 *
 * Zero compile-time external database library dependencies:
 *   - SQLite3: dynamically loads libsqlite3 at runtime via dlopen/LoadLibrary.
 *   - PostgreSQL: pure-C Wire Protocol v3.0 client over TCP + sub_tls (TLS
 *     1.2/1.3 via SSLRequest), with Cleartext, MD5, and SCRAM-SHA-256 auth
 *     and Extended Query Protocol parameterized statements.
 * ============================================================================ */

#ifndef SUB_DB_H
#define SUB_DB_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    SUB_DB_NULL   = 0,
    SUB_DB_INT    = 1,
    SUB_DB_FLOAT  = 2,
    SUB_DB_BOOL   = 3,
    SUB_DB_STRING = 4
} SubDbValKind;

typedef struct {
    SubDbValKind kind;
    long long    iv;
    double       fv;
    int          bv;
    char        *sv; /* owned when inside SubDbResult; borrowed when passed as param */
} SubDbVal;

typedef struct {
    int        col_count;
    char     **col_names;
    int        row_count;
    int        row_cap;
    SubDbVal **rows; /* rows[r][c] */
} SubDbResult;

typedef struct {
    int       ok;
    long long rows_affected;
    long long last_insert_id;
    char      error[512];
} SubDbExecInfo;

/* Availability & diagnostics */
int         sub_db_sqlite_available(void);
const char *sub_db_sqlite_version(void);
const char *sub_db_last_error(void);

/* Connection lifecycle */
int         sub_db_open(const char *url_or_path);
int         sub_db_sqlite_open(const char *path);
int         sub_db_pg_connect(const char *conn_str);
int         sub_db_close(int handle);
const char *sub_db_driver(int handle);

/* Parameterized execution & queries */
int         sub_db_exec(int handle, const char *sql,
                        const SubDbVal *params, int param_count,
                        SubDbExecInfo *out_info);

SubDbResult *sub_db_query(int handle, const char *sql,
                          const SubDbVal *params, int param_count);

void        sub_db_result_free(SubDbResult *res);

/* Transaction helpers */
int         sub_db_begin(int handle);
int         sub_db_commit(int handle);
int         sub_db_rollback(int handle);

#ifdef __cplusplus
}
#endif

#endif /* SUB_DB_H */
