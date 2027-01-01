#include "harness.h"
#include "register.h"
#include "remember_app.h"
#include "test.h"

#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
/* mkdtemp: Darwin in unistd.h; glibc via stdlib + _POSIX_C_SOURCE. */
#ifdef __APPLE__
#include <unistd.h>
#endif

enum {
    FACADE_ARGV_MAX = 32, /* max argv slots built for remember_run */
    FACADE_PATH_BUF = 192,
    FACADE_SQL_BUF = 320,
    FACADE_SIDE_BUF = 208,
    FACADE_LINE_BUF = 80
};

static char *facade_sidecar_id(const char *db)
{
    char side[FACADE_SIDE_BUF];
    FILE *f = NULL;
    char buf[FACADE_LINE_BUF];
    size_t n = 0;
    char *out = NULL;

    (void)snprintf(side, sizeof(side), "%s.d/device_id", db);
    /* NOLINTNEXTLINE(android-cloexec-fopen) */
    f = fopen(side, "r");
    if (f == NULL || fgets(buf, (int)sizeof(buf), f) == NULL) {
        if (f != NULL) {
            (void)fclose(f);
        }
        return NULL;
    }
    (void)fclose(f);
    n = strlen(buf);
    while (n > 0U && (buf[n - 1U] == '\n' || buf[n - 1U] == '\r')) {
        buf[--n] = '\0';
    }
    out = (char *)malloc(n + 1U);
    if (out == NULL) {
        return NULL;
    }
    memcpy(out, buf, n + 1U);
    return out;
}

/*
 * Facade parity: remember_run (in-process, what the GUI links) must produce the
 * same bytes as the CLI subprocess for the same argv against the same DB. Both
 * paths share output.c and the run() pipeline, so this guards the stream
 * injection (appio) and any future drift.
 *
 * Timestamps, the memory id, and version_vector are the fields that legitimately
 * differ between two separate writes, so mutation cases mask those values
 * before comparing; read cases compare exact bytes (stored ids are identical
 * across reads of the same DB).
 */

/* Run remember_run with argv {"remember","--db",db,<cmd...>} into heap buffers. */
typedef struct {
    char **out;
    char **err;
} FacadeCapture;

static int facade_run(const char *db, const char *const *cmd, size_t ncmd, FacadeCapture cap)
{
    char **out = cap.out;
    char **err = cap.err;
    const char *argv[FACADE_ARGV_MAX];
    size_t n = 0U;
    size_t i = 0;
    char *obuf = NULL;
    char *ebuf = NULL;
    size_t olen = 0U;
    size_t elen = 0U;
    FILE *of = NULL;
    FILE *ef = NULL;
    int rc = 0;

    argv[n++] = "remember";
    argv[n++] = "--db";
    argv[n++] = db;
    for (i = 0; i < ncmd; i++) {
        argv[n++] = cmd[i];
    }
    of = open_memstream(&obuf, &olen);
    ef = open_memstream(&ebuf, &elen);
    rc = remember_run((int)n, (char *const *)argv, of, ef);
    (void)fclose(of);
    (void)fclose(ef);
    *out = obuf;
    *err = ebuf;
    return rc;
}

/* Overwrite a "<field>":"VALUE" value with X's so timestamps do not break diff. */
static void mask_field(char *s, const char *field)
{
    char *p = NULL;
    size_t flen = 0;

    if (s == NULL || field == NULL) {
        return;
    }
    p = s;
    flen = strlen(field);

    while ((p = strstr(p, field)) != NULL) {
        p += flen;
        while (*p != '\0' && *p != '"') {
            *p = 'X';
            p++;
        }
    }
}

static void mask_version_vector(char *s)
{
    char *p = s;

    while ((p = strstr(p, "\"version_vector\":")) != NULL) {
        p += strlen("\"version_vector\":");
        if (*p != '{') {
            continue;
        }
        p++;
        while (*p != '\0' && *p != '}') {
            *p = 'X';
            p++;
        }
    }
}

static void mask_timestamps(char *s)
{
    if (s == NULL) {
        return;
    }
    mask_field(s, "\"created_at\":\"");
    mask_field(s, "\"updated_at\":\"");
    mask_field(s, "\"deleted_at\":\"");
    mask_field(s, "\"id\":\"");
    mask_version_vector(s);
}

/* Assert remember_run stdout/stderr/exit byte-match the CLI; return the CLI result. */
static CmdResult read_parity(const char *db, const char *const *cmd, size_t ncmd)
{
    CmdResult sub = run_remember(db, cmd, ncmd, NULL);
    char *fout = NULL;
    char *ferr = NULL;
    int frc = facade_run(db, cmd, ncmd, (FacadeCapture){.out = &fout, .err = &ferr});

    ASSERT_EQ_INT(frc, sub.exit_code);
    ASSERT_STREQ(fout, sub.out);
    ASSERT_STREQ(ferr, sub.err);
    free(fout);
    free(ferr);
    return sub;
}

/* Assert remember_run stdout/stderr/exit byte-match the CLI for a read command. */
static void assert_read_parity(const char *db, const char *const *cmd, size_t ncmd)
{
    CmdResult sub = read_parity(db, cmd, ncmd);

    cmd_result_free(&sub);
}

static void seed_three(const char *db)
{
    const char *a1[] = {"add", "--tag", "a", "--as", "human", "alpha first"};
    const char *a2[] = {"add", "--tag", "b", "--as", "agent", "beta second"};
    const char *a3[] = {"add", "--key", "k", "--tag", "a", "gamma third"};
    CmdResult r;

    r = run_remember(db, a1, sizeof(a1) / sizeof(a1[0]), NULL);
    cmd_result_free(&r);
    r = run_remember(db, a2, sizeof(a2) / sizeof(a2[0]), NULL);
    cmd_result_free(&r);
    r = run_remember(db, a3, sizeof(a3) / sizeof(a3[0]), NULL);
    cmd_result_free(&r);
}

/* Seed three, then link 1->2 (cites) and 1<->3 (related) so read parity
   exercises the links[] stub path in-process. */
static void seed_three_linked(const char *db)
{
    const char *l1[] = {"link", "--from", "1", "--to", "2", "--kind", "cites"};
    const char *l2[] = {"link", "1", "3"};
    CmdResult r;

    seed_three(db);
    r = run_remember(db, l1, sizeof(l1) / sizeof(l1[0]), NULL);
    cmd_result_free(&r);
    r = run_remember(db, l2, sizeof(l2) / sizeof(l2[0]), NULL);
    cmd_result_free(&r);
}

typedef void (*SeedFn)(const char *db);

/* Mutations: seed identical pre-state on two DBs, run cmd on each, compare
   timestamp/id-masked stdout + exit. */
static void assert_mutation_parity(SeedFn seed, const char *const *cmd, size_t ncmd)
{
    char *db1 = make_temp_db_path();
    char *db2 = make_temp_db_path();
    CmdResult sub;
    char *fout = NULL;
    char *ferr = NULL;
    int frc = 0;

    ASSERT_TRUE(db1 != NULL && db2 != NULL);
    if (seed != NULL) {
        seed(db1);
        seed(db2);
    }
    sub = run_remember(db1, cmd, ncmd, NULL);
    frc = facade_run(db2, cmd, ncmd, (FacadeCapture){.out = &fout, .err = &ferr});
    ASSERT_EQ_INT(frc, sub.exit_code);
    mask_timestamps(sub.out);
    mask_timestamps(fout);
    ASSERT_STREQ(fout, sub.out);
    free(fout);
    free(ferr);
    cmd_result_free(&sub);
    free(db1);
    free(db2);
}

TEST(facade_list_matches_cli)
{
    char *db = make_temp_db_path();
    const char *cmd[] = {"--json", "list"};
    ASSERT_TRUE(db != NULL);
    seed_three(db);
    assert_read_parity(db, cmd, sizeof(cmd) / sizeof(cmd[0]));
    free(db);
}

TEST(facade_list_sort_since_matches_cli)
{
    char *db = make_temp_db_path();
    const char *cmd[] = {"--json", "list", "--sort", "created", "--since", "2020-01-01"};
    ASSERT_TRUE(db != NULL);
    if (db == NULL) {
        return;
    }
    seed_three(db);
    assert_read_parity(db, cmd, sizeof(cmd) / sizeof(cmd[0]));
    free(db);
}

TEST(facade_search_matches_cli)
{
    char *db = make_temp_db_path();
    const char *cmd[] = {"--json", "search", "beta"};
    ASSERT_TRUE(db != NULL);
    seed_three(db);
    assert_read_parity(db, cmd, sizeof(cmd) / sizeof(cmd[0]));
    free(db);
}

TEST(facade_search_bad_query_matches_cli)
{
    char *db = make_temp_db_path();
    const char *cmd[] = {"--json", "search", "\"unterminated"};
    ASSERT_TRUE(db != NULL);
    seed_three(db);
    assert_read_parity(db, cmd, sizeof(cmd) / sizeof(cmd[0]));
    free(db);
}

/* EN-03: the raw_query_ignored warning under --json matches the CLI byte for byte. */
TEST(facade_search_json_warning_matches_cli)
{
    char *db = make_temp_db_path();
    const char *cmd[] = {"--json", "search", "\"unterminated"};
    ASSERT_TRUE(db != NULL);
    seed_three(db);
    assert_read_parity(db, cmd, sizeof(cmd) / sizeof(cmd[0]));
    free(db);
}

TEST(facade_get_matches_cli)
{
    char *db = make_temp_db_path();
    const char *cmd[] = {"--json", "get", "1"};
    ASSERT_TRUE(db != NULL);
    seed_three(db);
    assert_read_parity(db, cmd, sizeof(cmd) / sizeof(cmd[0]));
    free(db);
}

TEST(facade_get_missing_matches_cli)
{
    char *db = make_temp_db_path();
    const char *cmd[] = {"--json", "get", "999"};
    ASSERT_TRUE(db != NULL);
    seed_three(db);
    assert_read_parity(db, cmd, sizeof(cmd) / sizeof(cmd[0])); /* exit 2 + "not found" on stderr */
    free(db);
}

TEST(facade_tags_matches_cli)
{
    char *db = make_temp_db_path();
    const char *cmd[] = {"--json", "tags"};
    ASSERT_TRUE(db != NULL);
    seed_three(db);
    assert_read_parity(db, cmd, sizeof(cmd) / sizeof(cmd[0]));
    free(db);
}

TEST(facade_unknown_option_matches_cli)
{
    char *db = make_temp_db_path();
    const char *cmd[] = {"list", "--bogus"};
    ASSERT_TRUE(db != NULL);
    assert_read_parity(db, cmd,
                       sizeof(cmd) / sizeof(cmd[0])); /* exit 1 + unknown option on stderr */
    free(db);
}

TEST(facade_help_matches_cli)
{
    char *db = make_temp_db_path();
    const char *cmd[] = {"help", "tags"};
    ASSERT_TRUE(db != NULL);
    assert_read_parity(db, cmd, sizeof(cmd) / sizeof(cmd[0]));
    free(db);
}

/* Mutations: identical pre-state on two DBs, compare timestamp-masked bytes. */
TEST(facade_add_matches_cli)
{
    char *db1 = make_temp_db_path();
    char *db2 = make_temp_db_path();
    const char *cmd[] = {"--json", "add", "--tag", "x", "hello world"};
    CmdResult sub;
    char *fout = NULL;
    char *ferr = NULL;
    int frc = 0;

    ASSERT_TRUE(db1 != NULL && db2 != NULL);
    sub = run_remember(db1, cmd, sizeof(cmd) / sizeof(cmd[0]), NULL);
    frc = facade_run(db2, cmd, sizeof(cmd) / sizeof(cmd[0]),
                     (FacadeCapture){.out = &fout, .err = &ferr});
    ASSERT_EQ_INT(frc, sub.exit_code);
    mask_timestamps(sub.out);
    mask_timestamps(fout);
    ASSERT_STREQ(fout, sub.out);
    free(fout);
    free(ferr);
    cmd_result_free(&sub);
    free(db1);
    free(db2);
}

TEST(facade_update_matches_cli)
{
    char *db1 = make_temp_db_path();
    char *db2 = make_temp_db_path();
    const char *seed[] = {"add", "original body"};
    const char *cmd[] = {"--json", "update", "1", "--text", "new body", "--tag", "t"};
    CmdResult s1;
    CmdResult s2;
    CmdResult sub;
    char *fout = NULL;
    char *ferr = NULL;
    int frc = 0;

    ASSERT_TRUE(db1 != NULL && db2 != NULL);
    s1 = run_remember(db1, seed, sizeof(seed) / sizeof(seed[0]), NULL);
    cmd_result_free(&s1);
    s2 = run_remember(db2, seed, sizeof(seed) / sizeof(seed[0]), NULL);
    cmd_result_free(&s2);

    sub = run_remember(db1, cmd, sizeof(cmd) / sizeof(cmd[0]), NULL);
    frc = facade_run(db2, cmd, sizeof(cmd) / sizeof(cmd[0]),
                     (FacadeCapture){.out = &fout, .err = &ferr});
    ASSERT_EQ_INT(frc, sub.exit_code);
    mask_timestamps(sub.out);
    mask_timestamps(fout);
    ASSERT_STREQ(fout, sub.out);
    free(fout);
    free(ferr);
    cmd_result_free(&sub);
    free(db1);
    free(db2);
}

TEST(facade_delete_matches_cli)
{
    char *db1 = make_temp_db_path();
    char *db2 = make_temp_db_path();
    const char *seed[] = {"add", "to remove"};
    const char *cmd[] = {"--json", "delete", "1"};
    CmdResult s1;
    CmdResult s2;
    CmdResult sub;
    char *fout = NULL;
    char *ferr = NULL;
    int frc = 0;

    ASSERT_TRUE(db1 != NULL && db2 != NULL);
    s1 = run_remember(db1, seed, sizeof(seed) / sizeof(seed[0]), NULL);
    cmd_result_free(&s1);
    s2 = run_remember(db2, seed, sizeof(seed) / sizeof(seed[0]), NULL);
    cmd_result_free(&s2);

    sub = run_remember(db1, cmd, sizeof(cmd) / sizeof(cmd[0]), NULL);
    frc = facade_run(db2, cmd, 3, (FacadeCapture){.out = &fout, .err = &ferr});
    ASSERT_EQ_INT(frc, sub.exit_code);
    mask_timestamps(sub.out);
    mask_timestamps(fout);
    ASSERT_STREQ(fout, sub.out);
    free(fout);
    free(ferr);
    cmd_result_free(&sub);
    free(db1);
    free(db2);
}

TEST(facade_purge_expired_matches_cli)
{
    char *db1 = make_temp_db_path();
    char *db2 = make_temp_db_path();
    const char *seed[] = {"add", "--expires", "2020-01-01T00:00:00Z", "gone"};
    const char *cmd[] = {"--json", "purge", "--expired"};
    CmdResult s1;
    CmdResult s2;
    CmdResult sub;
    char *fout = NULL;
    char *ferr = NULL;
    int frc = 0;

    ASSERT_TRUE(db1 != NULL && db2 != NULL);
    s1 = run_remember(db1, seed, sizeof(seed) / sizeof(seed[0]), NULL);
    cmd_result_free(&s1);
    s2 = run_remember(db2, seed, sizeof(seed) / sizeof(seed[0]), NULL);
    cmd_result_free(&s2);
    sub = run_remember(db1, cmd, sizeof(cmd) / sizeof(cmd[0]), NULL);
    frc = facade_run(db2, cmd, sizeof(cmd) / sizeof(cmd[0]),
                     (FacadeCapture){.out = &fout, .err = &ferr});
    ASSERT_EQ_INT(frc, sub.exit_code);
    mask_timestamps(sub.out);
    mask_timestamps(fout);
    ASSERT_STREQ(fout, sub.out);
    ASSERT_STREQ(ferr, sub.err);
    free(fout);
    free(ferr);
    cmd_result_free(&sub);
    free(db1);
    free(db2);
}

TEST(facade_list_trash_matches_cli)
{
    char *db = make_temp_db_path();
    const char *seed[] = {"add", "gone"};
    const char *del[] = {"delete", "1"};
    const char *cmd[] = {"--json", "list", "--trash"};
    CmdResult r;

    ASSERT_TRUE(db != NULL);
    r = run_remember(db, seed, sizeof(seed) / sizeof(seed[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    r = run_remember(db, del, sizeof(del) / sizeof(del[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    r = run_remember(db, cmd, sizeof(cmd) / sizeof(cmd[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STREQ(r.err, "");
    ASSERT_STR_CONTAINS(r.out, "gone");
    ASSERT_STR_CONTAINS(r.out, "flag_meaning_changed");
    cmd_result_free(&r);
    assert_read_parity(db, cmd, sizeof(cmd) / sizeof(cmd[0]));
    free(db);
}

/* Read parity for related and for get/list with a non-empty links[] stub. */
TEST(facade_related_matches_cli)
{
    char *db = make_temp_db_path();
    const char *cmd[] = {"--json", "related", "1"};
    ASSERT_TRUE(db != NULL);
    seed_three_linked(db);
    assert_read_parity(db, cmd, sizeof(cmd) / sizeof(cmd[0]));
    free(db);
}

TEST(facade_get_with_links_matches_cli)
{
    char *db = make_temp_db_path();
    const char *cmd[] = {"--json", "get", "1"};
    ASSERT_TRUE(db != NULL);
    seed_three_linked(db);
    assert_read_parity(db, cmd, sizeof(cmd) / sizeof(cmd[0]));
    free(db);
}

/* Mutations: link, unlink, rekey byte-match the CLI. */
TEST(facade_link_matches_cli)
{
    const char *cmd[] = {"--json", "link", "1", "2", "--kind", "cites"};
    assert_mutation_parity(seed_three, cmd, sizeof(cmd) / sizeof(cmd[0]));
}

TEST(facade_unlink_matches_cli)
{
    const char *cmd[] = {"--json", "unlink", "1", "2"};
    assert_mutation_parity(seed_three_linked, cmd, sizeof(cmd) / sizeof(cmd[0]));
}

TEST(facade_rekey_matches_cli)
{
    const char *cmd[] = {"--json", "rekey", "--key", "k", "--to-key", "k2"};
    assert_mutation_parity(seed_three, cmd, sizeof(cmd) / sizeof(cmd[0]));
}

/* Stage 6: import / conflicts / conflict accept byte-match the CLI. */
// NOLINTBEGIN(bugprone-command-processor,cert-env33-c,concurrency-mt-unsafe)
TEST(facade_import_matches_cli)
{
    char *db1 = make_temp_db_path();
    char *db2 = make_temp_db_path();
    char *foreign = make_temp_db_path();
    const char *seed_f[] = {"--json", "add", "--key", "slot", "from foreign"};
    const char *cmd[] = {"--json", "import", "--from-db", NULL};
    CmdResult seed_foreign;
    CmdResult sub;
    char *fout = NULL;
    char *ferr = NULL;
    int frc = 0;

    ASSERT_TRUE(db1 != NULL && db2 != NULL && foreign != NULL);
    seed_foreign = run_remember(foreign, seed_f, sizeof(seed_f) / sizeof(seed_f[0]), NULL);
    ASSERT_EQ_INT(seed_foreign.exit_code, 0);
    cmd_result_free(&seed_foreign);

    cmd[3] = foreign;
    sub = run_remember(db1, cmd, sizeof(cmd) / sizeof(cmd[0]), NULL);
    frc = facade_run(db2, cmd, sizeof(cmd) / sizeof(cmd[0]),
                     (FacadeCapture){.out = &fout, .err = &ferr});
    ASSERT_EQ_INT(frc, sub.exit_code);
    mask_timestamps(sub.out);
    mask_timestamps(fout);
    ASSERT_STREQ(fout, sub.out);
    ASSERT_STREQ(ferr, sub.err);
    free(fout);
    free(ferr);
    cmd_result_free(&sub);
    free(db1);
    free(db2);
    free(foreign);
}

TEST(facade_conflicts_matches_cli)
{
    char tmpl[] = "/tmp/remember-facade-c-XXXXXX";
    const char *dir = NULL;
    char local[FACADE_PATH_BUF];
    char foreign[FACADE_PATH_BUF];
    CmdResult r;
    const char *add[] = {"--json", "add", "--key", "k", "local"};
    const char *imp[] = {"--json", "import", "--from-db", NULL};
    const char *cmd[] = {"--json", "conflicts"};
    char *dev = NULL;

    dir = mkdtemp(tmpl);
    ASSERT_TRUE(dir != NULL);
    if (dir == NULL) {
        return;
    }
    (void)snprintf(local, sizeof(local), "%s/local.db", dir);
    (void)snprintf(foreign, sizeof(foreign), "%s/foreign.db", dir);

    r = run_remember(local, add, sizeof(add) / sizeof(add[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    ASSERT_EQ_INT(harness_copy_file(local, foreign), 0);
    /* The real sha256("incoming"): import rejects a forged hash. */
    free(harness_sqlite_query_line(
        foreign,
        "UPDATE entries SET body='incoming', "
        "body_hash='3a7470e00c076b678c41c8ae4a4945198a9e243cdb42e044612535facb5f225d',"
        "version_vector='{\"bbbbbbbb-bbbb-7bbb-bbbb-bbbbbbbbbbbb\":1}' WHERE local_id=1;"));
    dev = facade_sidecar_id(local);
    ASSERT_TRUE(dev != NULL);
    {
        char sql[FACADE_SQL_BUF];
        (void)snprintf(sql, sizeof(sql),
                       "UPDATE entries SET version_vector='{\"%s\":1}' WHERE local_id=1;", dev);
        free(harness_sqlite_query_line(local, sql));
    }
    free(dev);

    imp[3] = foreign;
    harness_make_v5_source(foreign);
    r = run_remember(local, imp, sizeof(imp) / sizeof(imp[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"conflicts\":{\"count\":1,");
    cmd_result_free(&r);

    assert_read_parity(local, cmd, sizeof(cmd) / sizeof(cmd[0]));

    harness_remove_tree(dir);
}

TEST(facade_conflict_accept_matches_cli)
{
    char tmpl[] = "/tmp/remember-facade-a-XXXXXX";
    const char *dir = NULL;
    char local1[FACADE_PATH_BUF];
    char local2[FACADE_PATH_BUF];
    char foreign[FACADE_PATH_BUF];
    CmdResult r;
    const char *add[] = {"--json", "add", "--key", "k", "local"};
    const char *imp[] = {"--json", "import", "--from-db", NULL};
    const char *accept[] = {"--json", "conflict", "accept", "--id", "1", "--keep", "local"};
    char *fout = NULL;
    char *ferr = NULL;
    int frc = 0;
    char *dev = NULL;

    dir = mkdtemp(tmpl);
    ASSERT_TRUE(dir != NULL);
    if (dir == NULL) {
        return;
    }
    (void)snprintf(local1, sizeof(local1), "%s/a.db", dir);
    (void)snprintf(local2, sizeof(local2), "%s/b.db", dir);
    (void)snprintf(foreign, sizeof(foreign), "%s/f.db", dir);

    r = run_remember(local1, add, sizeof(add) / sizeof(add[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    ASSERT_EQ_INT(harness_copy_file(local1, foreign), 0);
    /* The real sha256("incoming"): import rejects a forged hash. */
    free(harness_sqlite_query_line(
        foreign,
        "UPDATE entries SET body='incoming', "
        "body_hash='3a7470e00c076b678c41c8ae4a4945198a9e243cdb42e044612535facb5f225d',"
        "version_vector='{\"bbbbbbbb-bbbb-7bbb-bbbb-bbbbbbbbbbbb\":1}' WHERE local_id=1;"));
    dev = facade_sidecar_id(local1);
    ASSERT_TRUE(dev != NULL);
    {
        char sql[FACADE_SQL_BUF];
        (void)snprintf(sql, sizeof(sql),
                       "UPDATE entries SET version_vector='{\"%s\":1}' WHERE local_id=1;", dev);
        free(harness_sqlite_query_line(local1, sql));
    }
    free(dev);

    imp[3] = foreign;
    harness_make_v5_source(foreign);
    r = run_remember(local1, imp, sizeof(imp) / sizeof(imp[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    {
        /* Same writer id, or accept bumps a freshly minted id and the vectors differ. */
        char *dir2 = harness_side_path(local2, ".d");
        char *id1 = harness_sidecar_path(local1);
        char *id2 = harness_sidecar_path(local2);

        ASSERT_EQ_INT(harness_copy_file(local1, local2), 0);
        ASSERT_EQ_INT(mkdir(dir2, S_IRWXU), 0);
        ASSERT_EQ_INT(harness_copy_file(id1, id2), 0);
        free(id2);
        free(id1);
        free(dir2);
    }

    r = run_remember(local1, accept, sizeof(accept) / sizeof(accept[0]), NULL);
    {
        /* b.db is a copy of a.db, and a.db is listed in this test's data dir: opened there it
           would take a new id. A data dir of its own keeps the two runs byte-equal. */
        char *twin_dir = harness_side_path(dir, "/twin-data");
        const char *saved = getenv("XDG_DATA_HOME");
        char *keep = saved != NULL ? strdup(saved) : NULL;

        ASSERT_EQ_INT(setenv("XDG_DATA_HOME", twin_dir, 1), 0);
        frc = facade_run(local2, accept, sizeof(accept) / sizeof(accept[0]),
                         (FacadeCapture){.out = &fout, .err = &ferr});
        ASSERT_EQ_INT(keep != NULL ? setenv("XDG_DATA_HOME", keep, 1) : unsetenv("XDG_DATA_HOME"),
                      0);
        free(keep);
        free(twin_dir);
    }
    ASSERT_EQ_INT(frc, r.exit_code);
    mask_timestamps(r.out);
    mask_timestamps(fout);
    ASSERT_STREQ(fout, r.out);
    ASSERT_STREQ(ferr, r.err);
    free(fout);
    free(ferr);
    cmd_result_free(&r);

    harness_remove_tree(dir);
}
// NOLINTEND(bugprone-command-processor,cert-env33-c,concurrency-mt-unsafe)

static void mask_through_newline(char *text)
{
    char *cursor = text;

    if (text == NULL) {
        return;
    }
    while (*cursor != '\0' && *cursor != '\n') {
        *cursor = 'X';
        cursor++;
    }
}

TEST(facade_repair_matches_cli)
{
    char *db = make_temp_db_path();
    const char *human[] = {"repair", "search-index"};
    const char *json[] = {"--json", "repair", "search-index"};
    const char *help[] = {"help", "repair"};

    ASSERT_TRUE(db != NULL);
    seed_three(db);
    assert_read_parity(db, human, sizeof(human) / sizeof(human[0]));
    assert_read_parity(db, json, sizeof(json) / sizeof(json[0]));
    assert_read_parity(db, help, sizeof(help) / sizeof(help[0]));
    free(db);
}

/* Export each file through the CLI, then through remember_run, to the same
   paths: stdout matches exactly, and each file matches with exported_at masked
   (plan 22). files[0] is --out. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) db, then the format
static void assert_export_parity(const char *db, const char *format, const char *const *files,
                                 size_t nfiles)
{
    const char *cmd[] = {"export", "--format", format, "--out", files[0], "--include-trash"};
    char *cli[2] = {NULL, NULL};
    CmdResult sub = run_remember(db, cmd, sizeof(cmd) / sizeof(cmd[0]), NULL);
    char *fout = NULL;
    char *ferr = NULL;
    size_t len = 0U;
    size_t i = 0;
    int frc = 0;

    ASSERT_EQ_INT(sub.exit_code, 0);
    for (i = 0; i < nfiles; i++) {
        cli[i] = harness_read_file(files[i], &len);
        ASSERT_TRUE(cli[i] != NULL);
        (void)remove(files[i]);
    }
    frc = facade_run(db, cmd, sizeof(cmd) / sizeof(cmd[0]),
                     (FacadeCapture){.out = &fout, .err = &ferr});
    ASSERT_EQ_INT(frc, sub.exit_code);
    ASSERT_STREQ(fout, sub.out);
    ASSERT_STREQ(ferr, sub.err);
    for (i = 0; i < nfiles; i++) {
        char *in_process = harness_read_file(files[i], &len);

        mask_field(cli[i], "\"exported_at\":\"");
        mask_field(in_process, "\"exported_at\":\"");
        ASSERT_STREQ(in_process, cli[i]);
        free(in_process);
        free(cli[i]);
        (void)remove(files[i]);
    }
    free(fout);
    free(ferr);
    cmd_result_free(&sub);
}

TEST(facade_export_matches_cli)
{
    char *db = make_temp_db_path();
    char *json = harness_side_path(db, ".export.json");
    char *csv = harness_side_path(db, ".export.csv");
    char *manifest = harness_side_path(db, ".export.csv.manifest.json");
    const char *help[] = {"help", "export"};

    ASSERT_TRUE(db != NULL);
    seed_three_linked(db);
    {
        const char *files[] = {json};
        assert_export_parity(db, "json", files, 1);
    }
    {
        const char *files[] = {csv, manifest};
        assert_export_parity(db, "csv", files, 2);
    }
    assert_read_parity(db, help, sizeof(help) / sizeof(help[0]));
    free(json);
    free(csv);
    free(manifest);
    free(db);
}

TEST(facade_device_matches_cli)
{
    char *db = make_temp_db_path();
    const char *human[] = {"device"};
    const char *json[] = {"--json", "device"};
    const char *help[] = {"help", "device"};

    ASSERT_TRUE(db != NULL);
    assert_read_parity(db, human, sizeof(human) / sizeof(human[0]));
    assert_read_parity(db, json, sizeof(json) / sizeof(json[0]));
    assert_read_parity(db, help, sizeof(help) / sizeof(help[0]));
    free(db);
}

TEST(facade_device_new_matches_cli)
{
    const char *json[] = {"--json", "device", "new"};
    const char *human[] = {"device", "new"};
    char *db1 = make_temp_db_path();
    char *db2 = make_temp_db_path();
    CmdResult sub;
    char *fout = NULL;
    char *ferr = NULL;
    int frc = 0;

    ASSERT_TRUE(db1 != NULL && db2 != NULL);
    sub = run_remember(db1, json, sizeof(json) / sizeof(json[0]), NULL);
    frc = facade_run(db2, json, sizeof(json) / sizeof(json[0]),
                     (FacadeCapture){.out = &fout, .err = &ferr});
    ASSERT_EQ_INT(frc, sub.exit_code);
    mask_field(sub.out, "\"device_id\":\"");
    mask_field(sub.out, "\"previous\":\"");
    mask_field(fout, "\"device_id\":\"");
    mask_field(fout, "\"previous\":\"");
    ASSERT_STREQ(fout, sub.out);
    ASSERT_STREQ(ferr, sub.err);
    free(fout);
    free(ferr);
    cmd_result_free(&sub);

    sub = run_remember(db1, human, sizeof(human) / sizeof(human[0]), NULL);
    frc = facade_run(db2, human, sizeof(human) / sizeof(human[0]),
                     (FacadeCapture){.out = &fout, .err = &ferr});
    ASSERT_EQ_INT(frc, sub.exit_code);
    mask_through_newline(sub.out);
    mask_through_newline(fout);
    ASSERT_STREQ(fout, sub.out);
    ASSERT_STREQ(ferr, sub.err);
    free(fout);
    free(ferr);
    cmd_result_free(&sub);
    free(db1);
    free(db2);
}

TEST(facade_brain_new_id_matches_cli)
{
    const char *json[] = {"--json", "brain", "new-id"};
    const char *human[] = {"brain", "new-id"};
    const char *help[] = {"help", "brain"};
    char *db1 = make_temp_db_path();
    char *db2 = make_temp_db_path();
    CmdResult sub;
    char *fout = NULL;
    char *ferr = NULL;
    int frc = 0;

    ASSERT_TRUE(db1 != NULL && db2 != NULL);
    if (db1 == NULL || db2 == NULL) {
        free(db1);
        free(db2);
        return;
    }
    assert_read_parity(db1, help, sizeof(help) / sizeof(help[0]));

    sub = run_remember(db1, json, sizeof(json) / sizeof(json[0]), NULL);
    frc = facade_run(db2, json, sizeof(json) / sizeof(json[0]),
                     (FacadeCapture){.out = &fout, .err = &ferr});
    ASSERT_EQ_INT(frc, sub.exit_code);
    mask_field(sub.out, "\"brain_id\":\"");
    mask_field(sub.out, "\"previous_brain_id\":\"");
    mask_field(fout, "\"brain_id\":\"");
    mask_field(fout, "\"previous_brain_id\":\"");
    ASSERT_STREQ(fout, sub.out);
    ASSERT_STREQ(ferr, sub.err);
    free(fout);
    free(ferr);
    cmd_result_free(&sub);

    sub = run_remember(db1, human, sizeof(human) / sizeof(human[0]), NULL);
    frc = facade_run(db2, human, sizeof(human) / sizeof(human[0]),
                     (FacadeCapture){.out = &fout, .err = &ferr});
    ASSERT_EQ_INT(frc, sub.exit_code);
    mask_through_newline(sub.out);
    mask_through_newline(fout);
    ASSERT_STREQ(fout, sub.out);
    ASSERT_STREQ(ferr, sub.err);
    free(fout);
    free(ferr);
    cmd_result_free(&sub);
    free(db1);
    free(db2);
}

/* EN-03: --json not_found bytes match the CLI. */
TEST(facade_json_not_found_matches_cli)
{
    char *db = make_temp_db_path();
    const char *cmd[] = {"--json", "get", "--key", "nope"};
    CmdResult sub;

    ASSERT_TRUE(db != NULL);
    if (db == NULL) {
        return;
    }
    seed_three(db);
    sub = read_parity(db, cmd, sizeof(cmd) / sizeof(cmd[0]));
    ASSERT_EQ_INT(sub.exit_code, 2);
    ASSERT_STREQ(sub.err, "");
    ASSERT_STR_CONTAINS(sub.out, "\"code\":\"not_found\"");
    cmd_result_free(&sub);
    free(db);
}

/* EN-03: a held lock plus --busy-timeout 0 is the same busy line in-process. */
TEST(facade_busy_json_matches_cli)
{
    char *db = make_temp_db_path();
    const char *cmd[] = {"--json", "--busy-timeout", "0", "add", "blocked"};
    sqlite3 *lock = NULL;
    CmdResult sub;

    ASSERT_TRUE(db != NULL);
    if (db == NULL) {
        return;
    }
    seed_three(db);
    ASSERT_EQ_INT(sqlite3_open_v2(db, &lock, SQLITE_OPEN_READWRITE, NULL), SQLITE_OK);
    ASSERT_EQ_INT(sqlite3_exec(lock, "BEGIN EXCLUSIVE;", NULL, NULL, NULL), SQLITE_OK);
    sub = read_parity(db, cmd, sizeof(cmd) / sizeof(cmd[0]));
    ASSERT_EQ_INT(sqlite3_exec(lock, "ROLLBACK;", NULL, NULL, NULL), SQLITE_OK);
    (void)sqlite3_close(lock);
    ASSERT_EQ_INT(sub.exit_code, 1);
    ASSERT_STREQ(sub.err, "");
    ASSERT_STR_CONTAINS(sub.out, "\"code\":\"busy\"");
    cmd_result_free(&sub);
    free(db);
}

TEST(facade_update_stale_matches_cli)
{
    char *db = make_temp_db_path();
    const char *cmd[] = {"--json", "update", "1", "--if-version-vector", "{\"other-device\":1}",
                         "--text", "newer"};
    CmdResult sub;

    ASSERT_TRUE(db != NULL);
    if (db == NULL) {
        return;
    }
    seed_three(db);
    sub = read_parity(db, cmd, sizeof(cmd) / sizeof(cmd[0]));
    ASSERT_EQ_INT(sub.exit_code, 1);
    ASSERT_STREQ(sub.err, "");
    ASSERT_STR_CONTAINS(sub.out, "\"code\":\"stale\"");
    cmd_result_free(&sub);
    free(db);
}

void register_facade_tests(void)
{
    RUN_TEST(facade_json_not_found_matches_cli);
    RUN_TEST(facade_busy_json_matches_cli);
    RUN_TEST(facade_list_matches_cli);
    RUN_TEST(facade_list_sort_since_matches_cli);
    RUN_TEST(facade_search_matches_cli);
    RUN_TEST(facade_search_bad_query_matches_cli);
    RUN_TEST(facade_search_json_warning_matches_cli);
    RUN_TEST(facade_get_matches_cli);
    RUN_TEST(facade_get_missing_matches_cli);
    RUN_TEST(facade_tags_matches_cli);
    RUN_TEST(facade_unknown_option_matches_cli);
    RUN_TEST(facade_help_matches_cli);
    RUN_TEST(facade_add_matches_cli);
    RUN_TEST(facade_update_matches_cli);
    RUN_TEST(facade_update_stale_matches_cli);
    RUN_TEST(facade_delete_matches_cli);
    RUN_TEST(facade_purge_expired_matches_cli);
    RUN_TEST(facade_list_trash_matches_cli);
    RUN_TEST(facade_related_matches_cli);
    RUN_TEST(facade_get_with_links_matches_cli);
    RUN_TEST(facade_link_matches_cli);
    RUN_TEST(facade_unlink_matches_cli);
    RUN_TEST(facade_rekey_matches_cli);
    RUN_TEST(facade_import_matches_cli);
    RUN_TEST(facade_conflicts_matches_cli);
    RUN_TEST(facade_conflict_accept_matches_cli);
    RUN_TEST(facade_repair_matches_cli);
    RUN_TEST(facade_export_matches_cli);
    RUN_TEST(facade_device_matches_cli);
    RUN_TEST(facade_device_new_matches_cli);
    RUN_TEST(facade_brain_new_id_matches_cli);
}
