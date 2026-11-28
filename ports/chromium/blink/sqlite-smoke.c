#include <stdio.h>
#include <stdlib.h>

#include "third_party/sqlite/sqlite3.h"

static void check(sqlite3* db, int actual, int expected, const char* operation) {
    if (actual == expected) return;
    fprintf(stderr, "sqlite-smoke: %s: %d (%s), expected %d\n",
            operation, actual, db ? sqlite3_errmsg(db) : sqlite3_errstr(actual),
            expected);
    exit(1);
}

int main(void) {
    sqlite3* db = NULL;
    sqlite3_stmt* statement = NULL;
    check(NULL, sqlite3_initialize(), SQLITE_OK, "initialize");
    int result = sqlite3_open(":memory:", &db);
    check(db, result, SQLITE_OK, "open");
    check(db, sqlite3_exec(db,
                          "CREATE TABLE test (value INTEGER);"
                          "BEGIN; INSERT INTO test VALUES (42); COMMIT;"
                          "BEGIN; INSERT INTO test VALUES (99); ROLLBACK;",
                          NULL, NULL, NULL),
          SQLITE_OK, "transactions");
    check(db, sqlite3_prepare_v2(db, "SELECT value FROM test", -1,
                                 &statement, NULL),
          SQLITE_OK, "prepare");
    check(db, sqlite3_step(statement), SQLITE_ROW, "read row");
    if (sqlite3_column_int(statement, 0) != 42) {
        fputs("sqlite-smoke: committed value differs\n", stderr);
        return 1;
    }
    check(db, sqlite3_step(statement), SQLITE_DONE, "row count");
    check(db, sqlite3_finalize(statement), SQLITE_OK, "finalize");
    result = sqlite3_close(db);
    check(NULL, result, SQLITE_OK, "close");
    puts("sqlite-smoke: PASS");
    return 0;
}
