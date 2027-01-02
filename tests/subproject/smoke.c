/* The host's smoke test: the supported embed path works with one SQLite. It includes remember.h for
   the engine and sqlite3.h for the host's own database (remember::sqlite3). usage: host_smoke DIR
 */
#include <stdio.h>

#include "remember.h"
#include "sqlite3.h"
#include "stub.h"

static int engine_opens_and_closes(const char *dir)
{
    char brain[4096];
    RememberEnv env = {0};
    RememberHandle *handle = NULL;
    char *error = NULL;
    if (snprintf(brain, sizeof brain, "%s/brain.db", dir) >= (int)sizeof brain) {
        return 1;
    }
    env.struct_size = (uint32_t)sizeof env;
    env.data_dir = dir;
    if (remember_open(&env, brain, &handle, &error) != 0) {
        fprintf(stderr, "remember_open failed: %s\n", error != NULL ? error : "(no message)");
        remember_free(error);
        return 1;
    }
    remember_close(handle);
    return 0;
}

static int host_uses_its_own_database(const char *dir)
{
    char path[4096];
    sqlite3 *db = NULL;
    if (snprintf(path, sizeof path, "%s/host.db", dir) >= (int)sizeof path) {
        return 1;
    }
    if (sqlite3_open(path, &db) != SQLITE_OK) {
        sqlite3_close(db);
        return 1;
    }
    int rc =
        sqlite3_exec(db, "CREATE TABLE t(x INTEGER); INSERT INTO t VALUES (1);", NULL, NULL, NULL);
    sqlite3_close(db);
    return rc == SQLITE_OK ? 0 : 1;
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: host_smoke DIR\n");
        return 2;
    }
    if (host_not_sqlite() != 42) {
        return 1;
    }
    return engine_opens_and_closes(argv[1]) | host_uses_its_own_database(argv[1]);
}
