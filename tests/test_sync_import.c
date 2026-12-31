#include "harness.h"
#include "normalize.h"
#include "register.h"
#include "store.h"
#include "test.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Stage 5: import --from-db + conflicts + conflict accept (005 Round 7). */
// NOLINTBEGIN(readability-identifier-length,cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,android-cloexec-fopen,bugprone-unchecked-string-to-number-conversion,cert-err34-c)

enum { SYNC_BUF = 40, PATH_BUF = 192, SQL_BUF = 512, VV_BUF = 160 };

/* sha256("body"): import rejects a forged hash (decision:plan18c-validate-peer-fields). */
static const char k_hash_body[] =
    "230d8358dc8e8890b4c58deeb62912ee2f20357ae92a5cc861b98e68fe31acb5";
static const char k_now[] = "2026-06-15T12:00:00.000Z";

static int json_copy_quoted(const char *json, const char *key, char *out, size_t outlen)
{
    char needle[64];
    const char *p = NULL;
    size_t i = 0;

    if (json == NULL || key == NULL || out == NULL || outlen == 0U) {
        return -1;
    }
    (void)snprintf(needle, sizeof(needle), "\"%s\":\"", key);
    p = strstr(json, needle);
    if (p == NULL) {
        return -1;
    }
    p += strlen(needle);
    while (p[i] != '\0' && p[i] != '"' && i + 1U < outlen) {
        out[i] = p[i];
        i++;
    }
    if (p[i] != '"') {
        return -1;
    }
    out[i] = '\0';
    return 0;
}

static char *read_sidecar_id(const char *db)
{
    char *side = NULL;
    FILE *f = NULL;
    char buf[80];
    size_t n = 0;
    char *out = NULL;

    side = harness_sidecar_path(db);
    if (side == NULL) {
        return NULL;
    }
    f = fopen(side, "r");
    free(side);
    if (f == NULL) {
        return NULL;
    }
    if (fgets(buf, (int)sizeof(buf), f) == NULL) {
        (void)fclose(f);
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

static void force_vv(const char *db, long long id, const char *vv_json)
{
    char sql[SQL_BUF];

    (void)snprintf(sql, sizeof(sql), "UPDATE entries SET version_vector='%s' WHERE rowid=%lld;",
                   vv_json, id);
    free(harness_sqlite_query_line(db, sql));
}

/* The hash is the body's real one: import rejects a forged hash
   (decision:plan18c-validate-peer-fields). */
static void force_body(const char *db, long long id, const char *body)
{
    char sql[SQL_BUF];
    char hash[REMEMBER_SHA256_HEX_LEN + 1];

    body_hash_hex(body, strlen(body), hash);
    (void)snprintf(sql, sizeof(sql),
                   "UPDATE entries SET body='%s', body_hash='%s' WHERE rowid=%lld;", body, hash,
                   id);
    free(harness_sqlite_query_line(db, sql));
}

/* import --from-db reads v4 and v5 sources until plan 23: rewrite the brain
   this build wrote to the v5 shape, then run the import argv. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
static CmdResult run_import(const char *local, const char *foreign, const char *const *args,
                            size_t nargs)
{
    harness_make_v5_source(foreign);
    return run_remember(local, args, nargs, NULL);
}

TEST(cli_import_inserts_preserves_sync_id_remaps_links_no_device_register)
{
    char *local = make_temp_db_path();
    char *foreign = make_temp_db_path();
    CmdResult r;
    char sync_a[SYNC_BUF];
    char sync_b[SYNC_BUF];
    const char *add_a[] = {"--json", "add", "--key", "ka", "alpha"};
    const char *add_b[] = {"--json", "add", "--key", "kb", "beta"};
    const char *link[] = {"--json",   "link", "--from-key", "ka",
                          "--to-key", "kb",   "--kind",     "cites"};
    const char *imp[] = {"--json", "import", "--from-db", NULL};
    const char *get_a[] = {"--json", "get", "--key", "ka"};
    const char *rel[] = {"--json", "related", "--key", "ka"};
    char *devices = NULL;

    ASSERT_TRUE(local != NULL && foreign != NULL);
    r = run_remember(foreign, add_a, sizeof(add_a) / sizeof(add_a[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_EQ_INT(json_copy_quoted(r.out, "id", sync_a, sizeof(sync_a)), 0);
    cmd_result_free(&r);
    r = run_remember(foreign, add_b, sizeof(add_b) / sizeof(add_b[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_EQ_INT(json_copy_quoted(r.out, "id", sync_b, sizeof(sync_b)), 0);
    cmd_result_free(&r);
    r = run_remember(foreign, link, sizeof(link) / sizeof(link[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);

    /* Destination starts empty (open via list). */
    {
        const char *list[] = {"--json", "list"};
        r = run_remember(local, list, sizeof(list) / sizeof(list[0]), NULL);
        ASSERT_EQ_INT(r.exit_code, 0);
        cmd_result_free(&r);
    }

    imp[3] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"action\":\"imported\"");
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":2");
    ASSERT_STR_CONTAINS(r.out, "\"updated\":0");
    ASSERT_STR_CONTAINS(r.out, "\"unchanged\":0");
    ASSERT_STR_CONTAINS(r.out, "\"conflicts\":{\"count\":0,\"items\":[]}");
    /* The data object is only the counts. The envelope writer adds the one newline. */
    {
        const char *nl = strchr(r.out, '\n');

        ASSERT_TRUE(nl != NULL && nl[1] == '\0');
    }
    cmd_result_free(&r);

    r = run_remember(local, get_a, sizeof(get_a) / sizeof(get_a[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, sync_a);
    ASSERT_STR_CONTAINS(r.out, "alpha");
    cmd_result_free(&r);

    r = run_remember(local, rel, sizeof(rel) / sizeof(rel[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, sync_b);
    ASSERT_STR_CONTAINS(r.out, "\"type\":\"cites\"");
    cmd_result_free(&r);

    devices = harness_sqlite_query_line(
        local, "SELECT name FROM sqlite_master WHERE type='table' AND name='devices';");
    ASSERT_TRUE(devices == NULL);
    free(devices);

    free(local);
    free(foreign);
}

TEST(cli_import_refuses_v3_source)
{
    char *local = make_temp_db_path();
    char *foreign = make_temp_db_path();
    CmdResult r;
    const char *list[] = {"--json", "list"};
    const char *imp[] = {"--json", "import", "--from-db", NULL};

    ASSERT_TRUE(local != NULL && foreign != NULL);
    r = run_remember(local, list, sizeof(list) / sizeof(list[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);

    free(harness_sqlite_query_line(
        foreign, "CREATE TABLE entries(id INTEGER PRIMARY KEY, key TEXT, body TEXT NOT NULL, "
                 "body_hash TEXT NOT NULL, source TEXT NOT NULL, created_at TEXT NOT NULL, "
                 "updated_at TEXT NOT NULL, expires_at TEXT);"
                 "INSERT INTO entries(id, body, body_hash, source, created_at, updated_at) VALUES"
                 "(1,'x','h','human','2026-01-01T00:00:00.000Z','2026-01-01T00:00:00.000Z');"
                 "PRAGMA user_version=3;"));

    imp[3] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STR_CONTAINS(r.out, "source database is older than this remember");
    cmd_result_free(&r);
    free(local);
    free(foreign);
}

static void sqlite_exec(const char *db, const char *sql)
{
    free(harness_sqlite_query_line(db, sql));
}

static unsigned char *read_file(const char *path, size_t *out_n)
{
    FILE *f = NULL;
    long len = 0;
    unsigned char *buf = NULL;

    if (path == NULL || out_n == NULL) {
        return NULL;
    }
    f = fopen(path, "rb");
    if (f == NULL) {
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        (void)fclose(f);
        return NULL;
    }
    len = ftell(f);
    if (len <= 0 || fseek(f, 0, SEEK_SET) != 0) {
        (void)fclose(f);
        return NULL;
    }
    buf = (unsigned char *)malloc((size_t)len);
    if (buf == NULL || fread(buf, 1U, (size_t)len, f) != (size_t)len) {
        free(buf);
        (void)fclose(f);
        return NULL;
    }
    (void)fclose(f);
    *out_n = (size_t)len;
    return buf;
}

static int file_matches(const char *path, const unsigned char *before, size_t n)
{
    size_t now_n = 0U;
    unsigned char *now = NULL;
    int same = 0;

    now = read_file(path, &now_n);
    if (now == NULL || before == NULL) {
        free(now);
        return 0;
    }
    same = (now_n == n && memcmp(now, before, n) == 0) ? 1 : 0;
    free(now);
    return same;
}

/* v4 shape: no origin column, no bucket_prefixes, no settings, one devices row. */
static void given_v4_import_source(const char *db)
{
    sqlite_exec(db, "CREATE TABLE entries ("
                    "id INTEGER PRIMARY KEY, key TEXT, body TEXT NOT NULL, "
                    "body_hash TEXT NOT NULL, source TEXT NOT NULL, created_at TEXT NOT NULL, "
                    "updated_at TEXT NOT NULL, expires_at TEXT, sync_id TEXT NOT NULL, "
                    "deleted_at TEXT, version_vector TEXT NOT NULL);");
    sqlite_exec(db, "CREATE TABLE tags (id INTEGER PRIMARY KEY, name TEXT NOT NULL UNIQUE);"
                    "CREATE TABLE entry_tags ("
                    "entry_id INTEGER NOT NULL, tag_id INTEGER NOT NULL, "
                    "PRIMARY KEY (entry_id, tag_id));"
                    "CREATE TABLE entry_links ("
                    "from_id INTEGER NOT NULL, to_id INTEGER NOT NULL, kind TEXT NOT NULL, "
                    "created_at TEXT NOT NULL, updated_at TEXT NOT NULL);");
    sqlite_exec(db,
                "CREATE TABLE devices ("
                "device_id TEXT PRIMARY KEY, first_seen TEXT NOT NULL, last_seen TEXT NOT NULL);"
                "CREATE TABLE conflicts ("
                "id INTEGER PRIMARY KEY, sync_id TEXT NOT NULL, reason TEXT NOT NULL, "
                "local_json TEXT NOT NULL, incoming_json TEXT NOT NULL, "
                "created_at TEXT NOT NULL);");
    sqlite_exec(
        db,
        "INSERT INTO entries(id, key, body, body_hash, source, created_at, updated_at, "
        "sync_id, version_vector) VALUES (1, 'pref:editor', 'notes', "
        "'ab5aa97074c454a0632057e704220d9a6678fbf773a0a5806fc09b8173b07309', " /* sha256("notes") */
        "'human', '2026-01-01T00:00:00.000Z', '2026-01-01T00:00:00.000Z', "
        "'018f6b2e-7c3a-7c00-8000-000000000001', "
        "'{\"018f6b2e-7c3a-7b2e-8f3a-7c3a7b2e8f3a\":1}');");
    sqlite_exec(db, "INSERT INTO devices(device_id, first_seen, last_seen) VALUES "
                    "('018f6b2e-7c3a-7b2e-8f3a-7c3a7b2e8f3a', '2026-01-01T00:00:00.000Z', "
                    "'2026-01-01T00:00:00.000Z');"
                    "PRAGMA user_version=4;");
}

TEST(cli_import_refuses_source_newer_than_v6)
{
    char *local = make_temp_db_path();
    char *foreign = make_temp_db_path();
    CmdResult r;
    const char *add[] = {"--json", "add", "--key", "ka", "alpha"};
    const char *list[] = {"--json", "list"};
    const char *imp[] = {"--json", "import", "--from-db", NULL};
    char *ver = NULL;

    ASSERT_TRUE(local != NULL && foreign != NULL);
    r = run_remember(local, list, sizeof(list) / sizeof(list[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    r = run_remember(foreign, add, sizeof(add) / sizeof(add[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    free(harness_sqlite_query_line(foreign, "PRAGMA user_version=7;"));
    ver = harness_sqlite_query_line(foreign, "PRAGMA user_version;");
    ASSERT_STREQ(ver, "7");
    free(ver);

    imp[3] = foreign;
    r = run_remember(local, imp, sizeof(imp) / sizeof(imp[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STR_CONTAINS(r.out, "database is newer than this remember");
    cmd_result_free(&r);

    ver = harness_sqlite_query_line(foreign, "PRAGMA user_version;");
    ASSERT_STREQ(ver, "7");
    free(ver);
    r = run_remember(local, list, sizeof(list) / sizeof(list[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"total\":0");
    cmd_result_free(&r);
    free(local);
    free(foreign);
}

TEST(cli_import_v4_source_is_read_only_and_optional_objects_are_absent)
{
    char *local = make_temp_db_path();
    char *foreign = make_temp_db_path();
    char *side = NULL;
    unsigned char *before = NULL;
    size_t before_n = 0U;
    CmdResult r;
    const char *list[] = {"--json", "list"};
    const char *imp[] = {"--json", "import", "--from-db", NULL};
    const char *get[] = {"--json", "get", "--key", "pref:editor"};
    char *line = NULL;

    ASSERT_TRUE(local != NULL && foreign != NULL);
    given_v4_import_source(foreign);
    line = harness_sqlite_query_line(foreign, "PRAGMA user_version;");
    ASSERT_STREQ(line, "4");
    free(line);
    line = harness_sqlite_query_line(
        foreign, "SELECT COUNT(*) FROM pragma_table_info('conflicts') WHERE name='origin';");
    ASSERT_STREQ(line, "0");
    free(line);
    line = harness_sqlite_query_line(
        foreign, "SELECT name FROM sqlite_master WHERE type='table' AND name='bucket_prefixes';");
    ASSERT_TRUE(line == NULL);
    free(line);
    line = harness_sqlite_query_line(
        foreign, "SELECT name FROM sqlite_master WHERE type='table' AND name='settings';");
    ASSERT_TRUE(line == NULL);
    free(line);
    before = read_file(foreign, &before_n);
    ASSERT_TRUE(before != NULL);

    r = run_remember(local, list, sizeof(list) / sizeof(list[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    imp[3] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":1");
    cmd_result_free(&r);

    ASSERT_TRUE(file_matches(foreign, before, before_n));
    line = harness_sqlite_query_line(foreign, "PRAGMA user_version;");
    ASSERT_STREQ(line, "4");
    free(line);
    line = harness_sqlite_query_line(foreign, "SELECT device_id FROM devices;");
    ASSERT_STREQ(line, "018f6b2e-7c3a-7b2e-8f3a-7c3a7b2e8f3a");
    free(line);
    side = harness_sidecar_path(foreign);
    ASSERT_TRUE(side != NULL);
    ASSERT_TRUE(access(side, F_OK) != 0);
    free(side);
    line = harness_sqlite_query_line(
        local, "SELECT name FROM sqlite_master WHERE type='table' AND name='devices';");
    ASSERT_TRUE(line == NULL);
    free(line);
    line = harness_sqlite_query_line(local, "SELECT COUNT(*) FROM settings;");
    ASSERT_STREQ(line, "0");
    free(line);
    line = harness_sqlite_query_line(
        local, "SELECT COUNT(*) FROM settings WHERE key='remember.buckets.prefixes';");
    ASSERT_STREQ(line, "0");
    free(line);
    r = run_remember(local, get, sizeof(get) / sizeof(get[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "notes");
    cmd_result_free(&r);
    free(before);
    free(local);
    free(foreign);
}

TEST(cli_import_v5_source_is_read_only_and_optional_rows_stay_there)
{
    char *local = make_temp_db_path();
    char *foreign = make_temp_db_path();
    char *side = NULL;
    unsigned char *before = NULL;
    unsigned char *side_before = NULL;
    size_t before_n = 0U;
    size_t side_n = 0U;
    CmdResult r;
    const char *add[] = {"--json", "add", "--key", "ka", "alpha"};
    const char *list[] = {"--json", "list"};
    const char *imp[] = {"--json", "import", "--from-db", NULL};
    char *line = NULL;

    ASSERT_TRUE(local != NULL && foreign != NULL);
    r = run_remember(foreign, add, sizeof(add) / sizeof(add[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    harness_make_v5_source(foreign); /* the E12 rows below are v5 tables */
    sqlite_exec(foreign, "INSERT INTO settings(name, value, updated_at) VALUES "
                         "('ui.theme', 'dark', '2026-01-01T00:00:00.000Z');"
                         "INSERT INTO bucket_prefixes(prefix, added_at, device_id) VALUES "
                         "('work:', '2026-01-01T00:00:00.000Z', "
                         "'018f6b2e-7c3a-7b2e-8f3a-7c3a7b2e8f3a');"
                         "INSERT INTO conflicts(sync_id, reason, local_json, incoming_json, "
                         "created_at, origin) VALUES "
                         "('018f6b2e-7c3a-7c00-8000-000000000009', 'concurrent_vv', "
                         "'{\"l\":1}', '{\"i\":1}', '2026-01-01T00:00:00.000Z', 'other.db');");
    line = harness_sqlite_query_line(
        foreign, "SELECT COUNT(*) FROM pragma_table_info('conflicts') WHERE name='origin';");
    ASSERT_STREQ(line, "1");
    free(line);
    line = harness_sqlite_query_line(
        foreign, "SELECT name FROM sqlite_master WHERE type='table' AND name='devices';");
    ASSERT_TRUE(line == NULL);
    free(line);
    before = read_file(foreign, &before_n);
    side = harness_sidecar_path(foreign);
    ASSERT_TRUE(before != NULL && side != NULL);
    side_before = read_file(side, &side_n);
    ASSERT_TRUE(side_before != NULL);

    r = run_remember(local, list, sizeof(list) / sizeof(list[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    imp[3] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":1");
    cmd_result_free(&r);

    ASSERT_TRUE(file_matches(foreign, before, before_n));
    ASSERT_TRUE(file_matches(side, side_before, side_n));
    line = harness_sqlite_query_line(foreign, "PRAGMA user_version;");
    ASSERT_STREQ(line, "5");
    free(line);
    line = harness_sqlite_query_line(foreign, "SELECT value FROM settings WHERE name='ui.theme';");
    ASSERT_STREQ(line, "dark");
    free(line);
    line = harness_sqlite_query_line(local, "SELECT COUNT(*) FROM settings WHERE key='ui.theme';");
    ASSERT_STREQ(line, "0");
    free(line);
    line = harness_sqlite_query_line(
        local, "SELECT COUNT(*) FROM settings WHERE key='remember.buckets.prefixes';");
    ASSERT_STREQ(line, "1");
    free(line);
    line = harness_sqlite_query_line(
        local, "SELECT value FROM settings WHERE key='remember.buckets.prefixes';");
    ASSERT_STREQ(line, "[\"work:\"]");
    free(line);
    line = harness_sqlite_query_line(
        local, "SELECT updated_by FROM settings WHERE key='remember.buckets.prefixes';");
    ASSERT_STREQ(line, "{\"kind\":\"human\",\"id\":null}");
    free(line);
    line = harness_sqlite_query_line(local, "SELECT COUNT(*) FROM conflicts;");
    ASSERT_STREQ(line, "0");
    free(line);
    free(side_before);
    free(side);
    free(before);
    free(local);
    free(foreign);
}

/* settings commands also open the user layer: keep it beside the brain, never under
   HOME (the Linux CI container's HOME is not writable by the test user). */
static CmdResult run_settings(const char *db, const char *const *args, size_t nargs)
{
    char *user = harness_side_path(db, "-user.db");
    // NOLINTNEXTLINE(concurrency-mt-unsafe) the child inherits this process-global
    const char *was = getenv("REMEMBER_USER_DB");
    char *saved = (was != NULL) ? strdup(was) : NULL;
    CmdResult r;

    // NOLINTNEXTLINE(concurrency-mt-unsafe) the child inherits this process-global
    ASSERT_EQ_INT(setenv("REMEMBER_USER_DB", user, 1), 0);
    r = run_remember(db, args, nargs, NULL);
    if (saved != NULL) {
        // NOLINTNEXTLINE(concurrency-mt-unsafe) the child inherits this process-global
        ASSERT_EQ_INT(setenv("REMEMBER_USER_DB", saved, 1), 0);
    } else {
        // NOLINTNEXTLINE(concurrency-mt-unsafe) the child inherits this process-global
        ASSERT_EQ_INT(unsetenv("REMEMBER_USER_DB"), 0);
    }
    free(saved);
    free(user);
    return r;
}

TEST(cli_import_v6_source_copies_id_and_prefix_ignores_outbox)
{
    char *local = make_temp_db_path();
    char *foreign = make_temp_db_path();
    char *side = NULL;
    char *local_dev = NULL;
    char *local_dev_after = NULL;
    unsigned char *before = NULL;
    size_t before_n = 0U;
    CmdResult r;
    const char *add[] = {"--json", "add", "--key", "ka", "alpha"};
    const char *list[] = {"--json", "list"};
    const char *set_pref[] = {
        "--json", "settings", "set", "--scope", "brain", "remember.buckets.prefixes", "lab:"};
    const char *imp[] = {"--json", "import", "--from-db", NULL};
    char *line = NULL;
    char *outbox_before = NULL;

    ASSERT_TRUE(local != NULL && foreign != NULL);
    r = run_remember(local, list, sizeof(list) / sizeof(list[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    side = harness_sidecar_path(local);
    local_dev = harness_read_line(side);
    ASSERT_TRUE(local_dev != NULL && local_dev[0] != '\0');
    free(side);

    r = run_remember(foreign, add, sizeof(add) / sizeof(add[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    r = run_settings(foreign, set_pref, sizeof(set_pref) / sizeof(set_pref[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    sqlite_exec(foreign,
                "INSERT INTO outbox(event_id, type, payload, recipients, created_at) VALUES "
                "('018f6b2e-7c3a-7c00-8000-0000000000ff', 'memory.upsert', '{\"skip\":true}', "
                "'[]', '2026-01-01T00:00:00.000Z');");
    outbox_before = harness_sqlite_query_line(foreign, "SELECT COUNT(*) FROM outbox;");
    ASSERT_STREQ(outbox_before, "1");
    free(outbox_before);
    before = read_file(foreign, &before_n);
    ASSERT_TRUE(before != NULL);

    imp[3] = foreign;
    /* Keep the source at v6: run_import() downgrades via harness_make_v5_source. */
    r = run_remember(local, imp, sizeof(imp) / sizeof(imp[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":1");
    cmd_result_free(&r);

    ASSERT_TRUE(file_matches(foreign, before, before_n));
    line = harness_sqlite_query_line(foreign, "PRAGMA user_version;");
    ASSERT_STREQ(line, "6");
    free(line);
    line = harness_sqlite_query_line(foreign, "SELECT COUNT(*) FROM outbox;");
    ASSERT_STREQ(line, "1");
    free(line);
    line = harness_sqlite_query_line(local, "SELECT COUNT(*) FROM outbox;");
    ASSERT_STREQ(line, "0");
    free(line);
    line = harness_sqlite_query_line(
        local, "SELECT value FROM settings WHERE key='remember.buckets.prefixes';");
    ASSERT_STREQ(line, "[\"lab:\"]");
    free(line);
    line = harness_sqlite_query_line(local, "SELECT key FROM entries WHERE deleted_at IS NULL;");
    ASSERT_STREQ(line, "ka");
    free(line);
    side = harness_sidecar_path(local);
    local_dev_after = harness_read_line(side);
    ASSERT_STREQ(local_dev_after, local_dev);
    free(side);
    free(local_dev_after);
    free(local_dev);
    free(before);
    free(local);
    free(foreign);
}

TEST(cli_import_identical_automerge_concurrent_conflict)
{
    char tmpl[] = "/tmp/remember-imp-XXXXXX";
    const char *dir = NULL;
    char local[PATH_BUF];
    char foreign[PATH_BUF];
    CmdResult r;
    char sync_id[SYNC_BUF];
    char *dev = NULL;
    const char *add[] = {"--json", "add", "--key", "same", "--tag", "t", "same body"};
    const char *imp[] = {"--json", "import", "--from-db", NULL};
    const char *conflicts[] = {"--json", "conflicts"};

    dir = mkdtemp(tmpl);
    ASSERT_TRUE(dir != NULL);
    if (dir == NULL) {
        return;
    }
    (void)snprintf(local, sizeof(local), "%s/local.db", dir);
    (void)snprintf(foreign, sizeof(foreign), "%s/foreign.db", dir);

    r = run_remember(local, add, sizeof(add) / sizeof(add[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_EQ_INT(json_copy_quoted(r.out, "id", sync_id, sizeof(sync_id)), 0);
    cmd_result_free(&r);

    /* Copy DB only (no sidecar) so foreign is a distinct replica file. */
    ASSERT_EQ_INT(harness_copy_file(local, foreign), 0);

    /* Identical content + concurrent VV → auto-merge (no conflict). */
    dev = read_sidecar_id(local);
    ASSERT_TRUE(dev != NULL);
    {
        char vv_local[VV_BUF];
        char vv_foreign[VV_BUF];
        (void)snprintf(vv_local, sizeof(vv_local), "{\"%s\":1}", dev);
        (void)snprintf(vv_foreign, sizeof(vv_foreign),
                       "{\"ffffffff-ffff-7fff-bfff-ffffffffffff\":1}");
        force_vv(local, 1, vv_local);
        force_vv(foreign, 1, vv_foreign);
    }

    imp[3] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"unchanged\":1");
    ASSERT_STR_CONTAINS(r.out, "\"conflicts\":{\"count\":0,\"items\":[]}");
    cmd_result_free(&r);

    /* Concurrent + different body → conflict. */
    force_body(foreign, 1, "other body");
    {
        char vv_foreign[VV_BUF];
        (void)snprintf(vv_foreign, sizeof(vv_foreign),
                       "{\"%s\":1,\"ffffffff-ffff-7fff-bfff-ffffffffffff\":2}", dev);
        force_vv(foreign, 1, vv_foreign);
    }
    /* Local still has only local:1 after prior merge may have maxed — reset concurrent. */
    {
        char vv_local[VV_BUF];
        (void)snprintf(vv_local, sizeof(vv_local), "{\"%s\":3}", dev);
        force_vv(local, 1, vv_local);
    }

    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"conflicts\":{\"count\":1,");
    cmd_result_free(&r);

    r = run_remember(local, conflicts, sizeof(conflicts) / sizeof(conflicts[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"reason\":\"concurrent_vv\"");
    ASSERT_STR_CONTAINS(r.out, sync_id);
    cmd_result_free(&r);

    free(dev);
    harness_remove_tree(dir);
}

TEST(cli_import_key_clash_and_hash_clash_exit_0)
{
    char *local = make_temp_db_path();
    char *foreign = make_temp_db_path();
    CmdResult r;
    const char *add_local[] = {"--json", "add", "--key", "slot", "local body"};
    const char *add_foreign[] = {"--json", "add", "--key", "slot", "foreign body"};
    const char *add_kl_local[] = {"--json", "add", "shared hash body"};
    const char *add_kl_foreign[] = {"--json", "add", "shared hash body"};
    const char *imp[] = {"--json", "import", "--from-db", NULL};
    const char *conflicts[] = {"--json", "conflicts"};

    ASSERT_TRUE(local != NULL && foreign != NULL);
    r = run_remember(local, add_local, sizeof(add_local) / sizeof(add_local[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    r = run_remember(foreign, add_foreign, sizeof(add_foreign) / sizeof(add_foreign[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);

    imp[3] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"conflicts\":{\"count\":1,");
    cmd_result_free(&r);

    r = run_remember(local, conflicts, sizeof(conflicts) / sizeof(conflicts[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"reason\":\"key_clash\"");
    cmd_result_free(&r);

    /* Fresh DBs for hash_clash (keyless same body → different sync_ids). */
    free(local);
    free(foreign);
    local = make_temp_db_path();
    foreign = make_temp_db_path();
    ASSERT_TRUE(local != NULL && foreign != NULL);
    r = run_remember(local, add_kl_local, sizeof(add_kl_local) / sizeof(add_kl_local[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    r = run_remember(foreign, add_kl_foreign, sizeof(add_kl_foreign) / sizeof(add_kl_foreign[0]),
                     NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    /* Same body_hash merge on add within one DB — foreign add creates its own sync_id.
       Import of that sync_id against local's keyless hash → hash_clash. */
    imp[3] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"conflicts\":{\"count\":1,");
    cmd_result_free(&r);
    r = run_remember(local, conflicts, sizeof(conflicts) / sizeof(conflicts[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"reason\":\"hash_clash\"");
    cmd_result_free(&r);

    free(local);
    free(foreign);
}

TEST(cli_import_key_clash_reimport_idempotent)
{
    char *local = make_temp_db_path();
    char *foreign = make_temp_db_path();
    CmdResult r;
    char *nconf = NULL;
    const char *add_local[] = {"--json", "add", "--key", "slot", "local body"};
    const char *add_foreign[] = {"--json", "add", "--key", "slot", "foreign body"};
    const char *imp[] = {"--json", "import", "--from-db", NULL};
    const char *conflicts[] = {"--json", "conflicts"};

    ASSERT_TRUE(local != NULL && foreign != NULL);
    r = run_remember(local, add_local, sizeof(add_local) / sizeof(add_local[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    r = run_remember(foreign, add_foreign, sizeof(add_foreign) / sizeof(add_foreign[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);

    imp[3] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"conflicts\":{\"count\":1,");
    cmd_result_free(&r);

    r = run_remember(local, conflicts, sizeof(conflicts) / sizeof(conflicts[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"count\":1");
    cmd_result_free(&r);

    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"conflicts\":{\"count\":1,\"items\":[{\"id\":1,");
    cmd_result_free(&r);

    nconf = harness_sqlite_query_line(local, "SELECT COUNT(*) FROM conflicts;");
    ASSERT_STREQ(nconf != NULL ? nconf : "", "1");
    free(nconf);

    force_body(foreign, 1, "foreign body v2");
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"conflicts\":{\"count\":1,\"items\":[{\"id\":1,");
    cmd_result_free(&r);

    nconf = harness_sqlite_query_line(local, "SELECT COUNT(*) FROM conflicts;");
    ASSERT_STREQ(nconf != NULL ? nconf : "", "1");
    free(nconf);

    r = run_remember(local, conflicts, sizeof(conflicts) / sizeof(conflicts[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"count\":1");
    ASSERT_STR_CONTAINS(r.out, "foreign body v2");
    cmd_result_free(&r);

    free(local);
    free(foreign);
}

TEST(cli_conflict_accept_keep_both_concurrent_remints)
{
    char tmpl[] = "/tmp/remember-both-XXXXXX";
    const char *dir = NULL;
    char local[PATH_BUF];
    char foreign[PATH_BUF];
    CmdResult r;
    char sync_orig[SYNC_BUF];
    char *dev = NULL;
    const char *add[] = {"--json", "add", "--key", "k", "local-body"};
    const char *imp[] = {"--json", "import", "--from-db", NULL};
    const char *accept[] = {"--json", "conflict", "accept", "--id", "1", "--keep", "both"};
    const char *list[] = {"--json", "list", "--limit", "10"};

    dir = mkdtemp(tmpl);
    ASSERT_TRUE(dir != NULL);
    if (dir == NULL) {
        return;
    }
    (void)snprintf(local, sizeof(local), "%s/local.db", dir);
    (void)snprintf(foreign, sizeof(foreign), "%s/foreign.db", dir);

    r = run_remember(local, add, sizeof(add) / sizeof(add[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_EQ_INT(json_copy_quoted(r.out, "id", sync_orig, sizeof(sync_orig)), 0);
    cmd_result_free(&r);
    ASSERT_EQ_INT(harness_copy_file(local, foreign), 0);
    dev = read_sidecar_id(local);
    ASSERT_TRUE(dev != NULL);
    force_body(foreign, 1, "incoming-body");
    {
        char vv_l[VV_BUF];
        char vv_f[VV_BUF];
        (void)snprintf(vv_l, sizeof(vv_l), "{\"%s\":1}", dev);
        (void)snprintf(vv_f, sizeof(vv_f), "{\"aaaaaaaa-aaaa-7aaa-baaa-aaaaaaaaaaaa\":1}");
        force_vv(local, 1, vv_l);
        force_vv(foreign, 1, vv_f);
    }

    imp[3] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"conflicts\":{\"count\":1,");
    cmd_result_free(&r);

    r = run_remember(local, accept, sizeof(accept) / sizeof(accept[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"action\":\"accepted\"");
    ASSERT_STR_CONTAINS(r.out, "\"count\":2");
    ASSERT_STR_CONTAINS(r.out, sync_orig); /* local keeps S */
    cmd_result_free(&r);

    r = run_remember(local, list, sizeof(list) / sizeof(list[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "local-body");
    ASSERT_STR_CONTAINS(r.out, "incoming-body");
    /* Incoming reminted: original sync_id appears once (local); second has different id. */
    {
        const char *p1 = strstr(r.out, sync_orig);
        const char *p2 = NULL;
        ASSERT_TRUE(p1 != NULL);
        if (p1 == NULL) {
            cmd_result_free(&r);
            return;
        }
        p2 = strstr(p1 + strlen(sync_orig), sync_orig);
        ASSERT_TRUE(p2 == NULL);
    }
    cmd_result_free(&r);

    free(dev);
    harness_remove_tree(dir);
}

TEST(cli_conflict_accept_keep_both_key_clash_keeps_incoming_sync_id)
{
    char *local = make_temp_db_path();
    char *foreign = make_temp_db_path();
    CmdResult r;
    char sync_in[SYNC_BUF];
    const char *add_l[] = {"--json", "add", "--key", "slot", "L"};
    const char *add_f[] = {"--json", "add", "--key", "slot", "F"};
    const char *imp[] = {"--json", "import", "--from-db", NULL};
    const char *accept[] = {"--json", "conflict", "accept", "--id", "1", "--keep", "both"};
    const char *list_del[] = {"--json", "list"};

    ASSERT_TRUE(local != NULL && foreign != NULL);
    r = run_remember(local, add_l, sizeof(add_l) / sizeof(add_l[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    r = run_remember(foreign, add_f, sizeof(add_f) / sizeof(add_f[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_EQ_INT(json_copy_quoted(r.out, "id", sync_in, sizeof(sync_in)), 0);
    cmd_result_free(&r);

    imp[3] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"conflicts\":{\"count\":1,");
    cmd_result_free(&r);

    r = run_remember(local, accept, sizeof(accept) / sizeof(accept[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"count\":2");
    cmd_result_free(&r);

    r = run_remember(local, list_del, sizeof(list_del) / sizeof(list_del[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"body\":\"F\"");
    ASSERT_STR_CONTAINS(r.out, "\"key\":null"); /* keyless — slot taken */
    ASSERT_STR_CONTAINS(r.out, sync_in);
    ASSERT_STR_CONTAINS(r.out, "\"body\":\"L\"");
    ASSERT_STR_CONTAINS(r.out, "\"key\":\"slot\"");
    cmd_result_free(&r);

    free(local);
    free(foreign);
}

TEST(cli_import_incoming_dominates_updates)
{
    char tmpl[] = "/tmp/remember-dom-XXXXXX";
    const char *dir = NULL;
    char local[PATH_BUF];
    char foreign[PATH_BUF];
    CmdResult r;
    char *dev = NULL;
    const char *add[] = {"--json", "add", "--key", "k", "old"};
    const char *imp[] = {"--json", "import", "--from-db", NULL};
    const char *get[] = {"--json", "get", "--key", "k"};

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
    force_body(foreign, 1, "new");
    dev = read_sidecar_id(local);
    ASSERT_TRUE(dev != NULL);
    {
        char vv_l[VV_BUF];
        char vv_f[VV_BUF];
        (void)snprintf(vv_l, sizeof(vv_l), "{\"%s\":1}", dev);
        (void)snprintf(vv_f, sizeof(vv_f), "{\"%s\":2}", dev);
        force_vv(local, 1, vv_l);
        force_vv(foreign, 1, vv_f);
    }
    free(harness_sqlite_query_line(
        foreign, "UPDATE entries SET created_by='{\"kind\":\"agent\",\"id\":null}', "
                 "updated_at='2020-01-02T00:00:00.000Z' WHERE rowid=1;"));

    imp[3] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"updated\":1");
    ASSERT_STR_CONTAINS(r.out, "\"conflicts\":{\"count\":0,\"items\":[]}");
    cmd_result_free(&r);

    r = run_remember(local, get, sizeof(get) / sizeof(get[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"body\":\"new\"");
    ASSERT_STR_CONTAINS(r.out, "\"created_by\":{\"kind\":\"agent\",\"id\":null}");
    ASSERT_STR_CONTAINS(r.out, "\"updated_by\":{\"kind\":\"import\",\"id\":null}"); /* G-33 */
    ASSERT_STR_CONTAINS(r.out, "\"updated_at\":\"2020-01-02T00:00:00.000Z\"");
    cmd_result_free(&r);

    free(dev);
    harness_remove_tree(dir);
}

/* Plan 23a: --from-db goes through the file merge, so a row whose key, body, tags, expiry and
   delete state are the local row's is unchanged even when its vector is ahead (E7.2). */
TEST(cli_import_identical_content_with_a_newer_vector_is_unchanged)
{
    char tmpl[] = "/tmp/remember-same-XXXXXX";
    const char *dir = mkdtemp(tmpl);
    char local[PATH_BUF];
    char foreign[PATH_BUF];
    char *dev = NULL;
    CmdResult r;
    const char *add[] = {"--json", "add", "--key", "k", "same"};
    const char *imp[] = {"--json", "import", "--from-db", NULL};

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
    dev = read_sidecar_id(local);
    ASSERT_TRUE(dev != NULL);
    {
        char vv_l[VV_BUF];
        char vv_f[VV_BUF];
        (void)snprintf(vv_l, sizeof(vv_l), "{\"%s\":1}", dev);
        (void)snprintf(vv_f, sizeof(vv_f), "{\"%s\":2}", dev);
        force_vv(local, 1, vv_l);
        force_vv(foreign, 1, vv_f);
    }
    imp[3] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":0,\"updated\":0,\"unchanged\":1,");
    cmd_result_free(&r);
    {
        char want[VV_BUF];
        char *got = harness_sqlite_query_line(local, "SELECT version_vector FROM entries;");

        /* R3 B: the row keeps its content and takes the pairwise max of the vectors. */
        (void)snprintf(want, sizeof(want), "{\"%s\":2}", dev);
        ASSERT_STREQ(got, want);
        free(got);
    }
    free(dev);
    harness_remove_tree(dir);
}

TEST(store_import_no_sidecar_copy_devices_stay_one)
{
    char *local = make_temp_db_path();
    char *foreign = make_temp_db_path();
    char err[ERR_BUFSIZE];
    Store *dst = NULL;
    Store *src = NULL;
    StoreImportResult counts;
    StoreAddAction act = STORE_ADD_CREATED;
    Entry e;
    char *devices = NULL;
    char *side_f = NULL;

    ASSERT_TRUE(local != NULL && foreign != NULL);
    memset(&e, 0, sizeof(e));
    memset(&counts, 0, sizeof(counts));
    src = store_open(foreign, err, sizeof(err));
    ASSERT_TRUE(src != NULL);
    ASSERT_EQ_STATUS(
        store_add(src, "body", k_hash_body, "k", NULL, 0U, "agent", NULL, k_now, &act, &e),
        STORE_OK);
    store_entry_free(&e);
    store_close(src);

    side_f = harness_sidecar_path(foreign);
    ASSERT_TRUE(side_f != NULL);
    ASSERT_EQ_INT(unlink(side_f), 0); /* remove so import must not recreate it */

    harness_make_v5_source(foreign);
    dst = store_open(local, err, sizeof(err));
    ASSERT_TRUE(dst != NULL);
    ASSERT_EQ_STATUS(store_import(dst, foreign, k_now, NULL, &counts), STORE_OK);
    ASSERT_TRUE(counts.inserted == 1U);
    ASSERT_TRUE(counts.nconflicts == 0U);
    store_import_result_free(&counts);
    {
        Entry got;

        memset(&got, 0, sizeof(got));
        ASSERT_EQ_STATUS(store_get_any(dst, 1, &got), STORE_OK);
        ASSERT_STREQ(got.created_by, "{\"kind\":\"agent\",\"id\":null}");
        ASSERT_STREQ(got.updated_by, "{\"kind\":\"import\",\"id\":null}"); /* G-33 */
        store_entry_free(&got);
    }
    store_close(dst);

    devices = harness_sqlite_query_line(
        local, "SELECT name FROM sqlite_master WHERE type='table' AND name='devices';");
    ASSERT_TRUE(devices == NULL);
    free(devices);
    ASSERT_EQ_INT(access(side_f, F_OK), -1); /* still absent */
    free(side_f);
    free(local);
    free(foreign);
}

TEST(cli_conflict_accept_keep_local_and_incoming)
{
    char tmpl[] = "/tmp/remember-keep-XXXXXX";
    const char *dir = NULL;
    char local[PATH_BUF];
    char foreign[PATH_BUF];
    CmdResult r;
    char *dev = NULL;
    const char *add[] = {"--json", "add", "--key", "k", "local-body"};
    const char *imp[] = {"--json", "import", "--from-db", NULL};
    const char *accept_local[] = {"--json", "conflict", "accept", "--id", "1", "--keep", "local"};
    const char *get[] = {"--json", "get", "--key", "k"};
    const char *conflicts_human[] = {"conflicts"};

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
    force_body(foreign, 1, "incoming-body");
    dev = read_sidecar_id(local);
    ASSERT_TRUE(dev != NULL);
    {
        char vv_l[VV_BUF];
        char vv_f[VV_BUF];
        (void)snprintf(vv_l, sizeof(vv_l), "{\"%s\":1}", dev);
        (void)snprintf(vv_f, sizeof(vv_f), "{\"bbbbbbbb-bbbb-7bbb-bbbb-bbbbbbbbbbbb\":1}");
        force_vv(local, 1, vv_l);
        force_vv(foreign, 1, vv_f);
    }

    imp[3] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"conflicts\":{\"count\":1,");
    cmd_result_free(&r);

    r = run_remember(local, conflicts_human, sizeof(conflicts_human) / sizeof(conflicts_human[0]),
                     NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STREQ(r.err, "");
    ASSERT_STR_CONTAINS(r.out, "concurrent_vv");
    cmd_result_free(&r);

    r = run_remember(local, accept_local, sizeof(accept_local) / sizeof(accept_local[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"action\":\"accepted\"");
    ASSERT_STR_CONTAINS(r.out, "\"count\":1");
    ASSERT_STR_CONTAINS(r.out, "local-body");
    cmd_result_free(&r);

    r = run_remember(local, get, sizeof(get) / sizeof(get[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "local-body");
    cmd_result_free(&r);

    /* Fresh conflict for keep incoming. */
    force_body(foreign, 1, "win-body");
    {
        char vv_l[VV_BUF];
        char vv_f[VV_BUF];
        (void)snprintf(vv_l, sizeof(vv_l), "{\"%s\":5}", dev);
        (void)snprintf(vv_f, sizeof(vv_f), "{\"cccccccc-cccc-7ccc-bccc-cccccccccccc\":1}");
        force_vv(local, 1, vv_l);
        force_vv(foreign, 1, vv_f);
    }
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"conflicts\":{\"count\":1,");
    cmd_result_free(&r);

    {
        const char *clist[] = {"--json", "conflicts"};
        char idbuf[16];
        const char *p = NULL;
        r = run_remember(local, clist, sizeof(clist) / sizeof(clist[0]), NULL);
        ASSERT_EQ_INT(r.exit_code, 0);
        p = strstr(r.out, "\"id\":");
        ASSERT_TRUE(p != NULL);
        {
            long id = 0;
            ASSERT_TRUE(sscanf(p, "\"id\":%ld", &id) == 1);
            (void)snprintf(idbuf, sizeof(idbuf), "%ld", id);
        }
        cmd_result_free(&r);
        {
            const char *accept_in[] = {"--json", "conflict", "accept",  "--id",
                                       idbuf,    "--keep",   "incoming"};
            r = run_remember(local, accept_in, sizeof(accept_in) / sizeof(accept_in[0]), NULL);
            ASSERT_EQ_INT(r.exit_code, 0);
            ASSERT_STR_CONTAINS(r.out, "\"action\":\"accepted\"");
            ASSERT_STR_CONTAINS(r.out, "win-body");
            cmd_result_free(&r);
        }
    }

    r = run_remember(local, get, sizeof(get) / sizeof(get[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "win-body");
    cmd_result_free(&r);

    free(dev);
    harness_remove_tree(dir);
}

TEST(cli_conflict_accept_keep_incoming_key_clash_demotes)
{
    char *local = make_temp_db_path();
    char *foreign = make_temp_db_path();
    CmdResult r;
    const char *add_l[] = {"--json", "add", "--key", "slot", "L"};
    const char *add_f[] = {"--json", "add", "--key", "slot", "F"};
    const char *imp[] = {"--json", "import", "--from-db", NULL};
    const char *accept[] = {"--json", "conflict", "accept", "--id", "1", "--keep", "incoming"};
    const char *get_slot[] = {"--json", "get", "--key", "slot"};
    const char *search_slot[] = {"--json", "search", "slot"};

    ASSERT_TRUE(local != NULL && foreign != NULL);
    r = run_remember(local, add_l, sizeof(add_l) / sizeof(add_l[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    r = run_remember(foreign, add_f, sizeof(add_f) / sizeof(add_f[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);

    imp[3] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"conflicts\":{\"count\":1,");
    cmd_result_free(&r);

    r = run_remember(local, accept, sizeof(accept) / sizeof(accept[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"body\":\"F\"");
    cmd_result_free(&r);

    r = run_remember(local, get_slot, sizeof(get_slot) / sizeof(get_slot[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"body\":\"F\"");
    ASSERT_STR_CONTAINS(r.out, "\"key\":\"slot\"");
    cmd_result_free(&r);

    /* The demoted row is keyless. Search must not still hit it by the old key. */
    r = run_remember(local, search_slot, sizeof(search_slot) / sizeof(search_slot[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"total\":1");
    ASSERT_STR_CONTAINS(r.out, "\"body\":\"F\"");
    ASSERT_TRUE(strstr(r.out, "\"body\":\"L\"") == NULL);
    cmd_result_free(&r);

    free(local);
    free(foreign);
}

/* Local VV strictly greater → unchanged (vv_compare *out = -1). */
/* Search total for one word, from the JSON envelope. db, word, then the
   expected "total" fragment. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
static void assert_search_total(const char *db, const char *word, const char *want_total)
{
    const char *args[] = {"--json", "search", word};
    CmdResult r = run_remember(db, args, sizeof(args) / sizeof(args[0]), NULL);

    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, want_total);
    cmd_result_free(&r);
}

/* E1.2 on the import paths: an inserted row and an accepted incoming key both
   land in the FTS key column; the replaced key word stops matching. */
TEST(cli_import_insert_and_accept_incoming_resync_the_fts_key)
{
    char tmpl[] = "/tmp/remember-ftskey-XXXXXX";
    const char *dir = NULL;
    char local[PATH_BUF];
    char foreign[PATH_BUF];
    CmdResult r;
    const char *add[] = {"add", "--key", "note:lemur", "shared body"};
    const char *add_new[] = {"add", "--key", "imp:zebra", "foreign only"};
    const char *rekey_local[] = {"rekey", "--key", "note:lemur", "--to-key", "note:aardvark"};
    const char *rekey_foreign[] = {"rekey", "--key", "note:lemur", "--to-key", "note:bison"};
    const char *imp[] = {"--json", "import", "--from-db", NULL};
    const char *accept[] = {"conflict", "accept", "--id", "1", "--keep", "incoming"};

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
    /* The copy has no sidecar, so its writes count under a new device id. */
    ASSERT_EQ_INT(harness_copy_file(local, foreign), 0);
    r = run_remember(foreign, add_new, sizeof(add_new) / sizeof(add_new[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    r = run_remember(local, rekey_local, sizeof(rekey_local) / sizeof(rekey_local[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    r = run_remember(foreign, rekey_foreign, sizeof(rekey_foreign) / sizeof(rekey_foreign[0]),
                     NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);

    imp[3] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":1");
    ASSERT_STR_CONTAINS(r.out, "\"conflicts\":{\"count\":1,");
    cmd_result_free(&r);
    assert_search_total(local, "zebra", "\"total\":1");

    r = run_remember(local, accept, sizeof(accept) / sizeof(accept[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    assert_search_total(local, "bison", "\"total\":1");
    assert_search_total(local, "aardvark", "\"total\":0");
}

TEST(cli_import_local_dominates_unchanged)
{
    char tmpl[] = "/tmp/remember-locdom-XXXXXX";
    const char *dir = NULL;
    char local[PATH_BUF];
    char foreign[PATH_BUF];
    CmdResult r;
    char *dev = NULL;
    const char *add[] = {"--json", "add", "--key", "k", "local-wins"};
    const char *imp[] = {"--json", "import", "--from-db", NULL};
    const char *get[] = {"--json", "get", "--key", "k"};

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
    force_body(foreign, 1, "stale-foreign");
    dev = read_sidecar_id(local);
    ASSERT_TRUE(dev != NULL);
    {
        char vv_l[VV_BUF];
        char vv_f[VV_BUF];
        (void)snprintf(vv_l, sizeof(vv_l), "{\"%s\":3}", dev);
        (void)snprintf(vv_f, sizeof(vv_f), "{\"%s\":1}", dev);
        force_vv(local, 1, vv_l);
        force_vv(foreign, 1, vv_f);
    }

    imp[3] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"unchanged\":1");
    ASSERT_STR_CONTAINS(r.out, "\"updated\":0");
    ASSERT_STR_CONTAINS(r.out, "\"conflicts\":{\"count\":0,\"items\":[]}");
    cmd_result_free(&r);

    r = run_remember(local, get, sizeof(get) / sizeof(get[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "local-wins");
    cmd_result_free(&r);

    free(dev);
    harness_remove_tree(dir);
}

/* Insert soft-deleted and expired foreign rows (bind + load expires/deleted). */
TEST(cli_import_soft_deleted_and_expired_rows)
{
    char *local = make_temp_db_path();
    char *foreign = make_temp_db_path();
    CmdResult r;
    const char *list[] = {"--json", "list"};
    const char *add_del[] = {"--json", "add", "--key", "del", "gone"};
    const char *add_exp[] = {
        "--json", "add", "--key", "exp", "--expires", "2020-01-01T00:00:00.000Z", "old"};
    const char *del[] = {"--json", "delete", "--key", "del"};
    const char *imp[] = {"--json", "import", "--from-db", NULL};
    const char *list_del[] = {"--json", "list", "--deleted"};
    const char *list_exp[] = {"--json", "list", "--expired"};

    ASSERT_TRUE(local != NULL && foreign != NULL);
    r = run_remember(local, list, sizeof(list) / sizeof(list[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);

    r = run_remember(foreign, add_del, sizeof(add_del) / sizeof(add_del[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    r = run_remember(foreign, del, sizeof(del) / sizeof(del[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    r = run_remember(foreign, add_exp, sizeof(add_exp) / sizeof(add_exp[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);

    imp[3] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":2");
    cmd_result_free(&r);

    r = run_remember(local, list_del, sizeof(list_del) / sizeof(list_del[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "gone");
    cmd_result_free(&r);
    r = run_remember(local, list_exp, sizeof(list_exp) / sizeof(list_exp[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "old");
    cmd_result_free(&r);

    free(local);
    free(foreign);
}

/* Conflict snapshot escapes ", \\, \\n, \\t, C0, and other JSON controls. */
TEST(cli_import_conflict_snapshot_json_escapes)
{
    char tmpl[] = "/tmp/remember-esc-XXXXXX";
    const char *dir = NULL;
    char local[PATH_BUF];
    char foreign[PATH_BUF];
    CmdResult r;
    char *dev = NULL;
    char body[] = {'a', '"', '\\', '\b', '\f', '\n', '\r', '\t', (char)0x01, 'z', '\0'};
    const char *add[] = {"--json", "add", "--key", "k", body};
    const char *imp[] = {"--json", "import", "--from-db", NULL};
    const char *conflicts[] = {"--json", "conflicts"};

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
    force_body(foreign, 1, "other");
    dev = read_sidecar_id(local);
    ASSERT_TRUE(dev != NULL);
    {
        char vv_l[VV_BUF];
        char vv_f[VV_BUF];
        (void)snprintf(vv_l, sizeof(vv_l), "{\"%s\":1}", dev);
        (void)snprintf(vv_f, sizeof(vv_f), "{\"dddddddd-dddd-7ddd-bddd-dddddddddddd\":1}");
        force_vv(local, 1, vv_l);
        force_vv(foreign, 1, vv_f);
    }

    imp[3] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"conflicts\":{\"count\":1,");
    cmd_result_free(&r);

    r = run_remember(local, conflicts, sizeof(conflicts) / sizeof(conflicts[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\\\"");
    ASSERT_STR_CONTAINS(r.out, "\\\\");
    ASSERT_STR_CONTAINS(r.out, "\\b");
    ASSERT_STR_CONTAINS(r.out, "\\f");
    ASSERT_STR_CONTAINS(r.out, "\\n");
    ASSERT_STR_CONTAINS(r.out, "\\r");
    ASSERT_STR_CONTAINS(r.out, "\\t");
    ASSERT_STR_CONTAINS(r.out, "\\u0001");
    cmd_result_free(&r);

    free(dev);
    harness_remove_tree(dir);
}

TEST(cli_import_and_conflict_human_and_help)
{
    char *local = make_temp_db_path();
    char *foreign = make_temp_db_path();
    CmdResult r;
    const char *add_f[] = {"add", "human-import-body"};
    const char *list[] = {"list"};
    const char *imp[] = {"import", "--from-db", NULL};
    const char *help_import[] = {"help", "import"};
    const char *help_conflicts[] = {"help", "conflicts"};
    const char *help_conflict[] = {"help", "conflict"};

    ASSERT_TRUE(local != NULL && foreign != NULL);
    r = run_remember(local, list, sizeof(list) / sizeof(list[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    r = run_remember(foreign, add_f, sizeof(add_f) / sizeof(add_f[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);

    imp[2] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "inserted 1");
    ASSERT_STR_CONTAINS(r.out, "unchanged 0");
    cmd_result_free(&r);

    r = run_remember(local, help_import, sizeof(help_import) / sizeof(help_import[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "schema v4");
    ASSERT_STR_CONTAINS(r.out, "--from-json");
    ASSERT_STR_CONTAINS(r.out, "Does not copy the foreign device_id sidecar");
    ASSERT_TRUE(strstr(r.out, "register devices") == NULL);
    cmd_result_free(&r);

    r = run_remember(local, help_conflicts, sizeof(help_conflicts) / sizeof(help_conflicts[0]),
                     NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "unresolved import conflicts");
    cmd_result_free(&r);
    r = run_remember(local, help_conflict, sizeof(help_conflict) / sizeof(help_conflict[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "conflict accept");
    cmd_result_free(&r);

    free(local);
    free(foreign);
}

TEST(cli_import_conflict_error_paths)
{
    char *local = make_temp_db_path();
    char *foreign = make_temp_db_path();
    CmdResult r;
    const char *list[] = {"--json", "list"};
    const char *imp_unknown[] = {"import", "--from-db", NULL, "--bogus"};
    const char *imp_missing[] = {"import"};
    const char *conflicts_args[] = {"conflicts", "x"};
    const char *accept_unknown[] = {"conflict", "accept", "--id", "1", "--keep", "local", "--nope"};
    const char *accept_missing[] = {"conflict", "accept", "--keep", "local"};
    const char *accept_nf[] = {"conflict", "accept", "--id", "99", "--keep", "local"};

    ASSERT_TRUE(local != NULL && foreign != NULL);
    r = run_remember(local, list, sizeof(list) / sizeof(list[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    r = run_remember(foreign, list, sizeof(list) / sizeof(list[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);

    imp_unknown[2] = foreign;
    r = run_import(local, foreign, imp_unknown, sizeof(imp_unknown) / sizeof(imp_unknown[0]));
    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STR_CONTAINS(r.err, "unknown option");
    cmd_result_free(&r);

    r = run_remember(local, imp_missing, sizeof(imp_missing) / sizeof(imp_missing[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STR_CONTAINS(r.err, "--from-db");
    cmd_result_free(&r);

    r = run_remember(local, conflicts_args, sizeof(conflicts_args) / sizeof(conflicts_args[0]),
                     NULL);
    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STR_CONTAINS(r.err, "no arguments");
    cmd_result_free(&r);

    r = run_remember(local, accept_unknown, sizeof(accept_unknown) / sizeof(accept_unknown[0]),
                     NULL);
    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STR_CONTAINS(r.err, "unknown option");
    cmd_result_free(&r);

    r = run_remember(local, accept_missing, sizeof(accept_missing) / sizeof(accept_missing[0]),
                     NULL);
    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STR_CONTAINS(r.err, "--id");
    cmd_result_free(&r);

    r = run_remember(local, accept_nf, sizeof(accept_nf) / sizeof(accept_nf[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 2);
    cmd_result_free(&r);

    free(local);
    free(foreign);
}

TEST(cli_conflict_accept_human)
{
    char *local = make_temp_db_path();
    char *foreign = make_temp_db_path();
    CmdResult r;
    const char *add_l[] = {"--json", "add", "--key", "slot", "L"};
    const char *add_f[] = {"--json", "add", "--key", "slot", "F"};
    const char *imp[] = {"--json", "import", "--from-db", NULL};
    const char *accept[] = {"conflict", "accept", "--id", "1", "--keep", "local"};

    ASSERT_TRUE(local != NULL && foreign != NULL);
    r = run_remember(local, add_l, sizeof(add_l) / sizeof(add_l[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    r = run_remember(foreign, add_f, sizeof(add_f) / sizeof(add_f[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);

    imp[3] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);

    r = run_remember(local, accept, sizeof(accept) / sizeof(accept[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_TRUE(r.out != NULL && r.out[0] != '\0');
    ASSERT_STR_CONTAINS(r.out, "1");
    cmd_result_free(&r);

    free(local);
    free(foreign);
}

/*
 * Incoming dominates a keyless row whose body_hash is already owned by a
 * different local sync_id → hash_clash inside import_merge_present.
 */
TEST(cli_import_incoming_dominates_keyless_hash_clash)
{
    char tmpl[] = "/tmp/remember-hashdom-XXXXXX";
    const char *dir = NULL;
    char local[PATH_BUF];
    char foreign[PATH_BUF];
    CmdResult r;
    char *dev = NULL;
    char sync_s[SYNC_BUF];
    const char *add_s[] = {"--json", "add", "--key", "s", "seed"};
    const char *add_occ[] = {"--json", "add", "shared-hash-body"};
    const char *imp[] = {"--json", "import", "--from-db", NULL};
    const char *conflicts[] = {"--json", "conflicts"};

    dir = mkdtemp(tmpl);
    ASSERT_TRUE(dir != NULL);
    if (dir == NULL) {
        return;
    }
    (void)snprintf(local, sizeof(local), "%s/local.db", dir);
    (void)snprintf(foreign, sizeof(foreign), "%s/foreign.db", dir);

    r = run_remember(local, add_s, sizeof(add_s) / sizeof(add_s[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_EQ_INT(json_copy_quoted(r.out, "id", sync_s, sizeof(sync_s)), 0);
    cmd_result_free(&r);
    r = run_remember(local, add_occ, sizeof(add_occ) / sizeof(add_occ[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);

    /* Foreign has only the sync_s row (no occupant) so keyless+hash is legal there. */
    ASSERT_EQ_INT(harness_copy_file(local, foreign), 0);
    free(harness_sqlite_query_line(foreign, "DELETE FROM entries WHERE key IS NULL;"));
    {
        /* A real hash clash: the same body, so the same hash. */
        char *body =
            harness_sqlite_query_line(local, "SELECT body FROM entries WHERE key IS NULL LIMIT 1;");
        char *hash = harness_sqlite_query_line(
            local, "SELECT body_hash FROM entries WHERE key IS NULL LIMIT 1;");
        char sql[SQL_BUF];
        ASSERT_TRUE(body != NULL && hash != NULL);
        (void)snprintf(sql, sizeof(sql),
                       "UPDATE entries SET key=NULL, body='%s', body_hash='%s' "
                       "WHERE id='%s';",
                       body != NULL ? body : "", hash != NULL ? hash : "", sync_s);
        free(harness_sqlite_query_line(foreign, sql));
        free(body);
        free(hash);
    }
    dev = read_sidecar_id(local);
    ASSERT_TRUE(dev != NULL);
    {
        char vv_l[VV_BUF];
        char vv_f[VV_BUF];
        char sql[SQL_BUF];
        (void)snprintf(vv_l, sizeof(vv_l), "{\"%s\":1}", dev);
        (void)snprintf(vv_f, sizeof(vv_f), "{\"%s\":5}", dev);
        (void)snprintf(sql, sizeof(sql), "UPDATE entries SET version_vector='%s' WHERE id='%s';",
                       vv_l, sync_s);
        free(harness_sqlite_query_line(local, sql));
        (void)snprintf(sql, sizeof(sql), "UPDATE entries SET version_vector='%s' WHERE id='%s';",
                       vv_f, sync_s);
        free(harness_sqlite_query_line(foreign, sql));
    }

    imp[3] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"conflicts\":{\"count\":1,");
    cmd_result_free(&r);

    r = run_remember(local, conflicts, sizeof(conflicts) / sizeof(conflicts[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"reason\":\"hash_clash\"");
    cmd_result_free(&r);

    free(dev);
    harness_remove_tree(dir);
}

/* Accept keep incoming with 10+ tags exercises json_each tag growth. */
TEST(cli_conflict_accept_incoming_many_tags)
{
    char tmpl[] = "/tmp/remember-tags-XXXXXX";
    const char *dir = NULL;
    char local[PATH_BUF];
    char foreign[PATH_BUF];
    CmdResult r;
    char *dev = NULL;
    const char *add[] = {"--json", "add",   "--key", "k",         "--tag", "t0",    "--tag",
                         "t1",     "--tag", "t2",    "--tag",     "t3",    "--tag", "t4",
                         "--tag",  "t5",    "--tag", "t6",        "--tag", "t7",    "--tag",
                         "t8",     "--tag", "t9",    "body-local"};
    const char *imp[] = {"--json", "import", "--from-db", NULL};
    const char *accept[] = {"--json", "conflict", "accept", "--id", "1", "--keep", "incoming"};
    const char *get[] = {"--json", "get", "--key", "k"};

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
    force_body(foreign, 1, "body-in");
    /* Keep the 10 tags on foreign; only body differs for concurrent_vv. */
    dev = read_sidecar_id(local);
    ASSERT_TRUE(dev != NULL);
    {
        char vv_l[VV_BUF];
        char vv_f[VV_BUF];
        (void)snprintf(vv_l, sizeof(vv_l), "{\"%s\":1}", dev);
        (void)snprintf(vv_f, sizeof(vv_f), "{\"eeeeeeee-eeee-7eee-beee-eeeeeeeeeeee\":1}");
        force_vv(local, 1, vv_l);
        force_vv(foreign, 1, vv_f);
    }

    imp[3] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"conflicts\":{\"count\":1,");
    cmd_result_free(&r);

    r = run_remember(local, accept, sizeof(accept) / sizeof(accept[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "body-in");
    cmd_result_free(&r);

    r = run_remember(local, get, sizeof(get) / sizeof(get[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"t9\"");
    ASSERT_STR_CONTAINS(r.out, "body-in");
    cmd_result_free(&r);

    free(dev);
    harness_remove_tree(dir);
}

TEST(cli_conflict_accept_hash_clash_keep_incoming_and_both_refuse_fake_key)
{
    char *local = make_temp_db_path();
    char *foreign = make_temp_db_path();
    CmdResult r;
    const char *add_l[] = {"--json", "add", "shared hash body"};
    const char *add_f[] = {"--json", "add", "shared hash body"};
    const char *imp[] = {"--json", "import", "--from-db", NULL};
    const char *accept_in[] = {"--json", "conflict", "accept", "--id", "1", "--keep", "incoming"};
    const char *accept_both[] = {"--json", "conflict", "accept", "--id", "1", "--keep", "both"};
    const char *accept_local[] = {"--json", "conflict", "accept", "--id", "1", "--keep", "local"};

    ASSERT_TRUE(local != NULL && foreign != NULL);
    r = run_remember(local, add_l, sizeof(add_l) / sizeof(add_l[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    r = run_remember(foreign, add_f, sizeof(add_f) / sizeof(add_f[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);

    imp[3] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"conflicts\":{\"count\":1,");
    cmd_result_free(&r);

    /* decision:sync-import-hash-demote — no key=sync_id; refuse until keep local. */
    r = run_remember(local, accept_in, sizeof(accept_in) / sizeof(accept_in[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STR_CONTAINS(r.out, "cannot free unique key or body hash");
    cmd_result_free(&r);

    r = run_remember(local, accept_both, sizeof(accept_both) / sizeof(accept_both[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STR_CONTAINS(r.out, "cannot free unique key or body hash");
    cmd_result_free(&r);

    r = run_remember(local, accept_local, sizeof(accept_local) / sizeof(accept_local[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"action\":\"accepted\"");
    cmd_result_free(&r);

    free(local);
    free(foreign);
}

/* Incoming dominates applying expires_at + deleted_at + clearing key. */
TEST(cli_import_incoming_dominates_expires_deleted_keyless)
{
    char tmpl[] = "/tmp/remember-dom2-XXXXXX";
    const char *dir = NULL;
    char local[PATH_BUF];
    char foreign[PATH_BUF];
    CmdResult r;
    char *dev = NULL;
    const char *add[] = {"--json", "add", "--key", "k", "live"};
    const char *imp[] = {"--json", "import", "--from-db", NULL};
    const char *get_del[] = {"--json", "get", "--deleted", "1"};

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
    /* Soft-deleted occupies deleted bin; expires cleared on soft-delete in product,
       but import apply still binds whatever foreign sends. */
    free(harness_sqlite_query_line(
        foreign, "UPDATE entries SET key=NULL, expires_at='2020-06-01T00:00:00.000Z',"
                 "deleted_at='2026-01-01T00:00:00.000Z' WHERE rowid=1;"));
    force_body(foreign, 1, "gone");
    dev = read_sidecar_id(local);
    ASSERT_TRUE(dev != NULL);
    {
        char vv_l[VV_BUF];
        char vv_f[VV_BUF];
        (void)snprintf(vv_l, sizeof(vv_l), "{\"%s\":1}", dev);
        (void)snprintf(vv_f, sizeof(vv_f), "{\"%s\":9}", dev);
        force_vv(local, 1, vv_l);
        force_vv(foreign, 1, vv_f);
    }

    imp[3] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"updated\":1");
    cmd_result_free(&r);

    r = run_remember(local, get_del, sizeof(get_del) / sizeof(get_del[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "gone");
    ASSERT_STR_CONTAINS(r.out, "\"key\":null");
    ASSERT_STR_CONTAINS(r.out, "\"bin\":\"deleted\"");
    cmd_result_free(&r);

    free(dev);
    harness_remove_tree(dir);
}

/* A malformed VV on a foreign row skips that row and counts it; the local row
   stays (decision:plan18c-validate-peer-fields). */
TEST(cli_import_bad_vv_row_is_rejected)
{
    char tmpl[] = "/tmp/remember-badvv-XXXXXX";
    const char *dir = NULL;
    char local[PATH_BUF];
    char foreign[PATH_BUF];
    CmdResult r;
    const char *add[] = {"--json", "add", "--key", "k", "x"};
    const char *imp[] = {"--json", "import", "--from-db", NULL};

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
    force_vv(foreign, 1, "not-a-vv");

    imp[3] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out,
                        "\"inserted\":0,\"updated\":0,\"unchanged\":0,\"conflicts\":{\"count\":0,"
                        "\"items\":[]},\"rejected\":{\"count\":1,\"items\":[{\"source_local_id\":1,"
                        "\"field\":\"version_vector\"}]},\"skipped\":0,\"errors\":[],\"settings\":{"
                        "\"written\":0,\"unchanged\":0,\"skipped\":0}}");
    cmd_result_free(&r);

    harness_remove_tree(dir);
}

/* Corrupt conflicts.reason → conflicts list / accept return store error. */
TEST(cli_conflicts_bad_reason_errors)
{
    char *local = make_temp_db_path();
    CmdResult r;
    const char *list[] = {"--json", "list"};
    const char *conflicts[] = {"--json", "conflicts"};
    const char *accept[] = {"--json", "conflict", "accept", "--id", "1", "--keep", "local"};

    ASSERT_TRUE(local != NULL);
    r = run_remember(local, list, sizeof(list) / sizeof(list[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);

    free(harness_sqlite_query_line(
        local, "INSERT INTO conflicts(sync_id, reason, local_json, incoming_json, created_at) "
               "VALUES('aaaaaaaa-aaaa-7aaa-baaa-aaaaaaaaaaaa','bogus','{}','{}',"
               "'2026-01-01T00:00:00.000Z');"));

    r = run_remember(local, conflicts, sizeof(conflicts) / sizeof(conflicts[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 1);
    cmd_result_free(&r);

    r = run_remember(local, accept, sizeof(accept) / sizeof(accept[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 1);
    cmd_result_free(&r);

    free(local);
}

/*
 * concurrent_vv + --keep incoming where incoming rekeys onto another local
 * row's key: demote that occupant (never raw SQLITE unique / database error).
 */
TEST(cli_conflict_accept_concurrent_keep_incoming_demotes_other_key)
{
    char tmpl[] = "/tmp/remember-cvi-XXXXXX";
    const char *dir = NULL;
    char local[PATH_BUF];
    char foreign[PATH_BUF];
    CmdResult r;
    char sync_shared[SYNC_BUF];
    char *dev = NULL;
    const char *add_shared[] = {"--json", "add", "--key", "shared", "local-body"};
    const char *add_other[] = {"--json", "add", "--key", "other", "other-body"};
    const char *imp[] = {"--json", "import", "--from-db", NULL};
    const char *accept[] = {"--json", "conflict", "accept", "--id", "1", "--keep", "incoming"};
    const char *get_other[] = {"--json", "get", "--key", "other"};

    dir = mkdtemp(tmpl);
    ASSERT_TRUE(dir != NULL);
    if (dir == NULL) {
        return;
    }
    (void)snprintf(local, sizeof(local), "%s/local.db", dir);
    (void)snprintf(foreign, sizeof(foreign), "%s/foreign.db", dir);

    r = run_remember(local, add_shared, sizeof(add_shared) / sizeof(add_shared[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_EQ_INT(json_copy_quoted(r.out, "id", sync_shared, sizeof(sync_shared)), 0);
    cmd_result_free(&r);
    r = run_remember(local, add_other, sizeof(add_other) / sizeof(add_other[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    ASSERT_EQ_INT(harness_copy_file(local, foreign), 0);
    free(harness_sqlite_query_line(foreign, "DELETE FROM entries WHERE key='other';"));
    {
        char sql[SQL_BUF];
        (void)snprintf(sql, sizeof(sql),
                       "UPDATE entries SET key='other', version_vector="
                       "'{\"bbbbbbbb-bbbb-7bbb-bbbb-bbbbbbbbbbbb\":1}' WHERE id='%s';",
                       sync_shared);
        free(harness_sqlite_query_line(foreign, sql));
    }
    {
        char sql[SQL_BUF];
        char hash[REMEMBER_SHA256_HEX_LEN + 1];
        body_hash_hex("incoming-body", strlen("incoming-body"), hash);
        (void)snprintf(sql, sizeof(sql),
                       "UPDATE entries SET body='incoming-body', body_hash='%s' WHERE id='%s';",
                       hash, sync_shared);
        free(harness_sqlite_query_line(foreign, sql));
    }
    dev = read_sidecar_id(local);
    ASSERT_TRUE(dev != NULL);
    {
        char vv_l[VV_BUF];
        (void)snprintf(vv_l, sizeof(vv_l), "{\"%s\":1}", dev);
        force_vv(local, 1, vv_l);
    }

    imp[3] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"conflicts\":{\"count\":1,");
    cmd_result_free(&r);

    r = run_remember(local, accept, sizeof(accept) / sizeof(accept[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"action\":\"accepted\"");
    ASSERT_STR_CONTAINS(r.out, "incoming-body");
    ASSERT_STREQ(r.err, "");
    cmd_result_free(&r);

    r = run_remember(local, get_other, sizeof(get_other) / sizeof(get_other[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "incoming-body");
    cmd_result_free(&r);

    free(dev);
    harness_remove_tree(dir);
}

/*
 * concurrent_vv + --keep incoming keyless, but another local keyless row
 * already owns that body_hash → UNIQUE_TAKEN (decision:sync-import-hash-demote).
 */
TEST(cli_conflict_accept_concurrent_keep_incoming_hash_taken_refuses)
{
    char tmpl[] = "/tmp/remember-cvh-XXXXXX";
    const char *dir = NULL;
    char local[PATH_BUF];
    char foreign[PATH_BUF];
    CmdResult r;
    char sync_shared[SYNC_BUF];
    char *dev = NULL;
    char *hash = NULL;
    const char *add_occ[] = {"--json", "add", "contested-hash-body"};
    const char *add_shared[] = {"--json", "add", "--key", "shared", "local-body"};
    const char *imp[] = {"--json", "import", "--from-db", NULL};
    const char *accept[] = {"--json", "conflict", "accept", "--id", "1", "--keep", "incoming"};

    dir = mkdtemp(tmpl);
    ASSERT_TRUE(dir != NULL);
    if (dir == NULL) {
        return;
    }
    (void)snprintf(local, sizeof(local), "%s/local.db", dir);
    (void)snprintf(foreign, sizeof(foreign), "%s/foreign.db", dir);

    r = run_remember(local, add_occ, sizeof(add_occ) / sizeof(add_occ[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    r = run_remember(local, add_shared, sizeof(add_shared) / sizeof(add_shared[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_EQ_INT(json_copy_quoted(r.out, "id", sync_shared, sizeof(sync_shared)), 0);
    cmd_result_free(&r);

    hash = harness_sqlite_query_line(local,
                                     "SELECT body_hash FROM entries WHERE key IS NULL LIMIT 1;");
    ASSERT_TRUE(hash != NULL && hash[0] != '\0');
    ASSERT_EQ_INT(harness_copy_file(local, foreign), 0);
    free(harness_sqlite_query_line(foreign, "DELETE FROM entries WHERE key IS NULL;"));
    {
        /* A real hash clash: the local keyless row's own body. */
        char *body =
            harness_sqlite_query_line(local, "SELECT body FROM entries WHERE key IS NULL LIMIT 1;");
        char sql[SQL_BUF];
        ASSERT_TRUE(body != NULL);
        (void)snprintf(sql, sizeof(sql),
                       "UPDATE entries SET key=NULL, body='%s', body_hash='%s', version_vector="
                       "'{\"bbbbbbbb-bbbb-7bbb-bbbb-bbbbbbbbbbbb\":1}' WHERE id='%s';",
                       body != NULL ? body : "", hash, sync_shared);
        free(harness_sqlite_query_line(foreign, sql));
        free(body);
    }
    dev = read_sidecar_id(local);
    ASSERT_TRUE(dev != NULL);
    {
        char *sid = NULL;
        char vv_l[VV_BUF];
        char sql[SQL_BUF];

        sid = harness_sqlite_query_line(local, "SELECT local_id FROM entries WHERE key='shared';");
        ASSERT_TRUE(sid != NULL);
        (void)snprintf(vv_l, sizeof(vv_l), "{\"%s\":1}", dev);
        (void)snprintf(sql, sizeof(sql), "UPDATE entries SET version_vector='%s' WHERE rowid=%s;",
                       vv_l, sid);
        free(harness_sqlite_query_line(local, sql));
        free(sid);
    }

    imp[3] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"conflicts\":{\"count\":1,");
    cmd_result_free(&r);

    r = run_remember(local, accept, sizeof(accept) / sizeof(accept[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STR_CONTAINS(r.out, "cannot free unique key or body hash");
    cmd_result_free(&r);

    free(hash);
    free(dev);
    harness_remove_tree(dir);
}

TEST(cli_import_missing_source_errors)
{
    char *local = make_temp_db_path();
    CmdResult r;
    const char *list[] = {"--json", "list"};
    const char *imp[] = {"--json", "import", "--from-db", "/tmp/remember-no-such-db-xyz.db"};

    ASSERT_TRUE(local != NULL);
    r = run_remember(local, list, sizeof(list) / sizeof(list[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);

    r = run_remember(local, imp, sizeof(imp) / sizeof(imp[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 1);
    cmd_result_free(&r);

    free(local);
}

/*
 * decision:sync-import-hash-demote — demoting a keyed row onto a contested
 * keyless body_hash fails with clear ASCII (no key=sync_id hatch).
 */
TEST(cli_conflict_accept_demote_hash_escape_refuses)
{
    char *local = make_temp_db_path();
    char *foreign = make_temp_db_path();
    CmdResult r;
    const char *add_kl[] = {"--json", "add", "shared body"};
    const char *add_keyed[] = {"--json", "add", "--key", "slot", "shared body"};
    const char *add_f[] = {"--json", "add", "--key", "slot", "foreign"};
    const char *imp[] = {"--json", "import", "--from-db", NULL};
    const char *accept[] = {"--json", "conflict", "accept", "--id", "1", "--keep", "incoming"};

    ASSERT_TRUE(local != NULL && foreign != NULL);
    r = run_remember(local, add_kl, sizeof(add_kl) / sizeof(add_kl[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    r = run_remember(local, add_keyed, sizeof(add_keyed) / sizeof(add_keyed[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    r = run_remember(foreign, add_f, sizeof(add_f) / sizeof(add_f[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);

    imp[3] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"conflicts\":{\"count\":1,");
    cmd_result_free(&r);

    r = run_remember(local, accept, sizeof(accept) / sizeof(accept[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STR_CONTAINS(r.out, "cannot free unique key or body hash");
    cmd_result_free(&r);

    free(local);
    free(foreign);
}

TEST(cli_import_concurrent_reimport_idempotent)
{
    char tmpl[] = "/tmp/remember-reimp-XXXXXX";
    const char *dir = NULL;
    char local[PATH_BUF];
    char foreign[PATH_BUF];
    CmdResult r;
    char *dev = NULL;
    char *nconf = NULL;
    const char *add[] = {"--json", "add", "--key", "k", "local-body"};
    const char *imp[] = {"--json", "import", "--from-db", NULL};
    const char *clist[] = {"--json", "conflicts"};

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
    force_body(foreign, 1, "incoming-body");
    dev = read_sidecar_id(local);
    ASSERT_TRUE(dev != NULL);
    {
        char vv_l[VV_BUF];
        char vv_f[VV_BUF];
        (void)snprintf(vv_l, sizeof(vv_l), "{\"%s\":1}", dev);
        (void)snprintf(vv_f, sizeof(vv_f), "{\"dddddddd-dddd-7ddd-bddd-dddddddddddd\":1}");
        force_vv(local, 1, vv_l);
        force_vv(foreign, 1, vv_f);
    }

    imp[3] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"conflicts\":{\"count\":1,");
    cmd_result_free(&r);

    r = run_remember(local, clist, sizeof(clist) / sizeof(clist[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"count\":1");
    cmd_result_free(&r);

    /* Re-import identical foreign: local now dominates → unchanged, still 1 row. */
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"conflicts\":{\"count\":0,\"items\":[]}");
    cmd_result_free(&r);

    nconf = harness_sqlite_query_line(local, "SELECT COUNT(*) FROM conflicts;");
    ASSERT_STREQ(nconf != NULL ? nconf : "", "1");
    free(nconf);

    /* Advance foreign VV while still concurrent → refresh same row (no insert). */
    force_body(foreign, 1, "incoming-body-v2");
    force_vv(foreign, 1, "{\"dddddddd-dddd-7ddd-bddd-dddddddddddd\":2}");
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"conflicts\":{\"count\":1,\"items\":[{\"id\":1,");
    cmd_result_free(&r);

    nconf = harness_sqlite_query_line(local, "SELECT COUNT(*) FROM conflicts;");
    ASSERT_STREQ(nconf != NULL ? nconf : "", "1");
    free(nconf);

    r = run_remember(local, clist, sizeof(clist) / sizeof(clist[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"count\":1");
    ASSERT_STR_CONTAINS(r.out, "incoming-body-v2");
    cmd_result_free(&r);

    free(dev);
    harness_remove_tree(dir);
}

/* Pairwise-max path where a device is present in local VV with clock 0. */
TEST(cli_import_vv_zero_clock_in_a_membership)
{
    char tmpl[] = "/tmp/remember-vv0-XXXXXX";
    const char *dir = NULL;
    char local[PATH_BUF];
    char foreign[PATH_BUF];
    CmdResult r;
    char *dev = NULL;
    const char *add[] = {"--json", "add", "--key", "k", "same body"};
    const char *imp[] = {"--json", "import", "--from-db", NULL};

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
    dev = read_sidecar_id(local);
    ASSERT_TRUE(dev != NULL);
    {
        char vv_l[VV_BUF];
        char vv_f[VV_BUF];
        (void)snprintf(vv_l, sizeof(vv_l), "{\"%s\":3,\"aaaaaaaa-aaaa-7aaa-baaa-aaaaaaaaaaaa\":0}",
                       dev);
        (void)snprintf(vv_f, sizeof(vv_f), "{\"aaaaaaaa-aaaa-7aaa-baaa-aaaaaaaaaaaa\":2}");
        force_vv(local, 1, vv_l);
        force_vv(foreign, 1, vv_f);
    }

    imp[3] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"unchanged\":1");
    cmd_result_free(&r);

    free(dev);
    harness_remove_tree(dir);
}

static void given_added(const char *db, const char *const *args, size_t nargs)
{
    CmdResult r = run_remember(db, args, nargs, NULL);

    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
}

/* decision:import-control-bytes-followup: a row whose key or a tag is not what
   normalize_token would store is skipped and counted, never written. */
TEST(cli_import_skips_noncanonical_key_and_tag_rows)
{
    char *local = make_temp_db_path();
    char *foreign = make_temp_db_path();
    CmdResult r;
    char *keys = NULL;
    char *tags = NULL;
    const char *good[] = {"add", "--key", "good", "--tag", "ok", "good body"};
    const char *esc_key[] = {"add", "--key", "esckey", "b1"};
    const char *esc_tag[] = {"add", "--tag", "esctag", "b2"};
    const char *upper_key[] = {"add", "--key", "upperkey", "b3"};
    const char *upper_tag[] = {"add", "--tag", "uppertag", "b4"};
    const char *long_key[] = {"add", "--key", "longkey", "b5"};
    const char *empty_key[] = {"add", "--key", "emptykey", "b6"};
    const char *keyless[] = {"add", "keyless body"};
    const char *imp[] = {"--json", "import", "--from-db", NULL};

    ASSERT_TRUE(local != NULL && foreign != NULL);
    given_added(foreign, good, sizeof(good) / sizeof(good[0]));
    given_added(foreign, esc_key, sizeof(esc_key) / sizeof(esc_key[0]));
    given_added(foreign, esc_tag, sizeof(esc_tag) / sizeof(esc_tag[0]));
    given_added(foreign, upper_key, sizeof(upper_key) / sizeof(upper_key[0]));
    given_added(foreign, upper_tag, sizeof(upper_tag) / sizeof(upper_tag[0]));
    given_added(foreign, long_key, sizeof(long_key) / sizeof(long_key[0]));
    given_added(foreign, empty_key, sizeof(empty_key) / sizeof(empty_key[0]));
    given_added(foreign, keyless, sizeof(keyless) / sizeof(keyless[0]));
    sqlite_exec(foreign, "UPDATE entries SET key='evil'||char(27)||'[2J' WHERE key='esckey';"
                         "UPDATE tags SET name='t'||char(27)||'[1m' WHERE name='esctag';"
                         "UPDATE entries SET key='Upper' WHERE key='upperkey';"
                         "UPDATE tags SET name='Upper' WHERE name='uppertag';"
                         "UPDATE entries SET key=printf('%.300c','k') WHERE key='longkey';"
                         "UPDATE entries SET key='' WHERE key='emptykey';");
    /* A bad key and a bad tag on one row: the reply names the key first. */
    sqlite_exec(foreign, "UPDATE entries SET key='Bad' WHERE body='b4';");

    imp[3] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out,
                        "\"inserted\":2,\"updated\":0,\"unchanged\":0,\"conflicts\":{\"count\":0,"
                        "\"items\":[]},\"rejected\":{\"count\":6,\"items\":["
                        "{\"source_local_id\":2,\"field\":\"key\"},"
                        "{\"source_local_id\":3,\"field\":\"tags\"},"
                        "{\"source_local_id\":4,\"field\":\"key\"},"
                        "{\"source_local_id\":5,\"field\":\"key\"},"
                        "{\"source_local_id\":6,\"field\":\"key\"},"
                        "{\"source_local_id\":7,\"field\":\"key\"}]},\"skipped\":0,\"errors\":[],"
                        "\"settings\":{\"written\":0,\"unchanged\":0,\"skipped\":0}}");
    cmd_result_free(&r);
    keys = harness_sqlite_query_line(local, "SELECT group_concat(key) FROM entries;");
    tags = harness_sqlite_query_line(local, "SELECT group_concat(name) FROM tags;");
    ASSERT_TRUE(keys != NULL && tags != NULL);
    if (keys != NULL && tags != NULL) {
        ASSERT_STREQ(keys, "good");
        ASSERT_STREQ(tags, "ok");
    }
    free(keys);
    free(tags);
    free(local);
    free(foreign);
}

/* The check runs before the merge too: a present row stays as it is. */
TEST(cli_import_skips_noncanonical_row_already_present)
{
    char *local = make_temp_db_path();
    char *foreign = make_temp_db_path();
    CmdResult r;
    char *key = NULL;
    const char *add[] = {"add", "--key", "k", "x"};
    const char *imp[] = {"import", "--from-db", NULL};

    ASSERT_TRUE(local != NULL && foreign != NULL);
    given_added(local, add, sizeof(add) / sizeof(add[0]));
    ASSERT_EQ_INT(harness_copy_file(local, foreign), 0);
    /* A foreign clock no local device has: without the check this row dominates. */
    sqlite_exec(foreign, "UPDATE entries SET key='k'||char(27), "
                         "version_vector=json_set(version_vector,'$.peer',9) WHERE rowid=1;");

    imp[2] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STREQ(r.out, "inserted 0 updated 0 unchanged 0 conflicts 0 rejected 1 skipped 0\n");
    cmd_result_free(&r);
    key = harness_sqlite_query_line(local, "SELECT key FROM entries WHERE local_id=1;");
    ASSERT_TRUE(key != NULL);
    if (key != NULL) {
        ASSERT_STREQ(key, "k");
    }
    free(key);
    free(local);
    free(foreign);
}

/* Import now rejects such a sync_id, but a conflict stored by an older build
   may still carry one, and plain conflicts prints it. */
TEST(cli_conflicts_human_masks_a_control_byte_in_the_sync_id)
{
    char *local = make_temp_db_path();
    char *foreign = make_temp_db_path();
    CmdResult r;
    const char *add_local[] = {"add", "--key", "slot", "local body"};
    const char *add_foreign[] = {"add", "--key", "slot", "foreign body"};
    const char *imp[] = {"import", "--from-db", NULL};
    const char *conflicts[] = {"conflicts"};

    ASSERT_TRUE(local != NULL && foreign != NULL);
    given_added(local, add_local, sizeof(add_local) / sizeof(add_local[0]));
    given_added(foreign, add_foreign, sizeof(add_foreign) / sizeof(add_foreign[0]));
    imp[2] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    sqlite_exec(local, "UPDATE conflicts SET sync_id='s'||char(27)||'[2J'||char(10);");

    r = run_remember(local, conflicts, sizeof(conflicts) / sizeof(conflicts[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STREQ(r.out, "1\ts?[2J?\tkey_clash\n");
    cmd_result_free(&r);
    free(local);
    free(foreign);
}

/* decision:plan18c-validate-peer-fields: one bad field skips the whole row. Each
   foreign row below breaks exactly one rule; only "good" imports. */
TEST(cli_import_skips_rows_with_a_non_canonical_peer_field)
{
    char *local = make_temp_db_path();
    char *foreign = make_temp_db_path();
    CmdResult r;
    char *keys = NULL;
    const char *names[] = {"good",  "tabsync", "created", "updated", "expires", "deleted",
                           "vvpwn", "vvpeer",  "vvneg",   "vvtwice", "source",  "hash"};
    const char *imp[] = {"--json", "import", "--from-db", NULL};
    size_t i = 0;

    ASSERT_TRUE(local != NULL && foreign != NULL);
    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        const char *add[] = {"add", "--key", names[i], names[i]};
        given_added(foreign, add, sizeof(add) / sizeof(add[0]));
    }
    harness_make_v5_source(foreign); /* the peer fields below are v5 columns */
    sqlite_exec(foreign, "UPDATE entries SET sync_id=sync_id||char(9)||'x' WHERE key='tabsync';");
    sqlite_exec(foreign,
                "UPDATE entries SET created_at='2026-10-22T09:45:16Z' WHERE key='created';");
    sqlite_exec(foreign, "UPDATE entries SET updated_at=updated_at||char(27) WHERE key='updated';");
    sqlite_exec(foreign, "UPDATE entries SET expires_at='tomorrow' WHERE key='expires';");
    sqlite_exec(foreign, "UPDATE entries SET deleted_at='2026-01-01' WHERE key='deleted';");
    sqlite_exec(foreign, "UPDATE entries SET version_vector='{\"01a16342-0f26-7dc1-8a46-"
                         "88703a48341b\":1},\"pwn\":true' WHERE key='vvpwn';");
    sqlite_exec(foreign, "UPDATE entries SET version_vector='{\"peer\":1}' WHERE key='vvpeer';");
    sqlite_exec(foreign, "UPDATE entries SET version_vector='{\"01a16342-0f26-7dc1-8a46-"
                         "88703a48341b\":-1}' WHERE key='vvneg';");
    sqlite_exec(foreign, "UPDATE entries SET version_vector='{\"01a16342-0f26-7dc1-8a46-"
                         "88703a48341b\":1,\"01a16342-0f26-7dc1-8a46-88703a48341b\":1}' "
                         "WHERE key='vvtwice';");
    sqlite_exec(foreign, "UPDATE entries SET source='robot' WHERE key='source';");
    sqlite_exec(foreign, "UPDATE entries SET body_hash=printf('%.64c','0') WHERE key='hash';");
    /* Two bad fields: the reply names the first in the documented order. */
    sqlite_exec(foreign, "UPDATE entries SET created_at='x' WHERE key='tabsync';");
    sqlite_exec(foreign, "UPDATE entries SET body_hash=printf('%.64c','0') WHERE key='source';");

    imp[3] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(
        r.out,
        "\"inserted\":1,\"updated\":0,\"unchanged\":0,\"conflicts\":{\"count\":0,"
        "\"items\":[]},\"rejected\":{\"count\":11,\"items\":["
        "{\"source_local_id\":2,\"field\":\"id\"},"
        "{\"source_local_id\":3,\"field\":\"created_at\"},"
        "{\"source_local_id\":4,\"field\":\"updated_at\"},"
        "{\"source_local_id\":5,\"field\":\"expires_at\"},"
        "{\"source_local_id\":6,\"field\":\"deleted_at\"},"
        "{\"source_local_id\":7,\"field\":\"version_vector\"},"
        "{\"source_local_id\":8,\"field\":\"version_vector\"},"
        "{\"source_local_id\":9,\"field\":\"version_vector\"},"
        "{\"source_local_id\":10,\"field\":\"version_vector\"},"
        "{\"source_local_id\":11,\"field\":\"source\"},"
        "{\"source_local_id\":12,\"field\":\"body_hash\"}]},"
        "\"skipped\":0,\"errors\":[],\"settings\":{\"written\":0,\"unchanged\":0,\"skipped\":0}}");
    cmd_result_free(&r);
    keys = harness_sqlite_query_line(local, "SELECT group_concat(key) FROM entries;");
    ASSERT_TRUE(keys != NULL);
    if (keys != NULL) {
        ASSERT_STREQ(keys, "good");
    }
    free(keys);
    free(local);
    free(foreign);
}

/* A conflict stored by an older build may hold a snapshot that is not a JSON
   object; conflicts refuses to print it raw. */
TEST(cli_conflicts_refuses_a_snapshot_that_is_not_an_object)
{
    char *local = make_temp_db_path();
    char *foreign = make_temp_db_path();
    CmdResult r;
    const char *add_local[] = {"add", "--key", "slot", "local body"};
    const char *add_foreign[] = {"add", "--key", "slot", "foreign body"};
    const char *imp[] = {"import", "--from-db", NULL};
    const char *conflicts[] = {"--json", "conflicts"};

    ASSERT_TRUE(local != NULL && foreign != NULL);
    given_added(local, add_local, sizeof(add_local) / sizeof(add_local[0]));
    given_added(foreign, add_foreign, sizeof(add_foreign) / sizeof(add_foreign[0]));
    imp[2] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);

    sqlite_exec(local, "UPDATE conflicts SET local_json='[]';");
    r = run_remember(local, conflicts, sizeof(conflicts) / sizeof(conflicts[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STR_PREFIX(r.out, "{\"format\":\"remember-message\",\"version\":1,"
                             "\"type\":\"conflict.list.result\",\"error\":{\"code\":\"internal\"");
    ASSERT_STREQ(r.err, "");
    cmd_result_free(&r);

    sqlite_exec(local, "UPDATE conflicts SET local_json='{}', incoming_json='[]';");
    r = run_remember(local, conflicts, sizeof(conflicts) / sizeof(conflicts[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STR_PREFIX(r.out, "{\"format\":\"remember-message\",\"version\":1,"
                             "\"type\":\"conflict.list.result\",\"error\":{\"code\":\"internal\"");
    ASSERT_STREQ(r.err, "");
    cmd_result_free(&r);

    sqlite_exec(local, "UPDATE conflicts SET incoming_json='{\"a\":1},\"pwn\":{';");
    r = run_remember(local, conflicts, sizeof(conflicts) / sizeof(conflicts[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STR_PREFIX(r.out, "{\"format\":\"remember-message\",\"version\":1,"
                             "\"type\":\"conflict.list.result\",\"error\":{\"code\":\"internal\"");
    ASSERT_STREQ(r.err, "");
    cmd_result_free(&r);
    free(local);
    free(foreign);
}

/* The store's snapshot of the local row writes the vector raw too: a local
   vector that is not canonical stops the import before a conflict is stored. */
TEST(cli_import_refuses_to_snapshot_a_non_canonical_local_vector)
{
    char *local = make_temp_db_path();
    char *foreign = make_temp_db_path();
    CmdResult r;
    char *n = NULL;
    const char *add_local[] = {"add", "--key", "slot", "local body"};
    const char *add_foreign[] = {"add", "--key", "slot", "foreign body"};
    const char *imp[] = {"import", "--from-db", NULL};

    ASSERT_TRUE(local != NULL && foreign != NULL);
    given_added(local, add_local, sizeof(add_local) / sizeof(add_local[0]));
    given_added(foreign, add_foreign, sizeof(add_foreign) / sizeof(add_foreign[0]));
    sqlite_exec(local, "UPDATE entries SET version_vector='{\"a\":1}';");
    imp[2] = foreign;
    r = run_import(local, foreign, imp, sizeof(imp) / sizeof(imp[0]));
    ASSERT_EQ_INT(r.exit_code, 1);
    cmd_result_free(&r);
    n = harness_sqlite_query_line(local, "SELECT COUNT(*) FROM conflicts;");
    ASSERT_STREQ(n != NULL ? n : "", "0");
    free(n);
    free(local);
    free(foreign);
}

/* ---- Whole-plan review exploits (2026-11-12): hostile v6 sources. ---- */

/* A v6 source brain holding memories a and b (local ids 1 and 2). */
static char *given_v6_source_a_b(void)
{
    char *foreign = make_temp_db_path();
    const char *add_a[] = {"add", "--key", "a", "alpha"};
    const char *add_b[] = {"add", "--key", "b", "beta"};

    ASSERT_TRUE(foreign != NULL);
    given_added(foreign, add_a, 4);
    given_added(foreign, add_b, 4);
    return foreign;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the local brain, then the source
static CmdResult import_from_db(const char *local, const char *foreign)
{
    const char *imp[] = {"--json", "import", "--from-db", foreign};

    return run_remember(local, imp, 4, NULL);
}

static char *basename_dup(const char *path)
{
    const char *slash = strrchr(path, '/');

    return strdup(slash != NULL ? slash + 1 : path);
}

/* A supersedes cycle in the source is one invalid link, named by its rowid. */
TEST(cli_import_v6_source_cycle_lists_an_invalid_link_by_rowid)
{
    char *local = make_temp_db_path();
    char *foreign = given_v6_source_a_b();
    char *base = basename_dup(foreign);
    char want[512];
    CmdResult r;

    sqlite_exec(foreign,
                "INSERT INTO entry_links(rowid, id, from_id, to_id, kind, created_at, updated_at, "
                "version_vector, change_seq) VALUES "
                "(7, '018f6b2e-7c3a-7c00-8000-000000000001', 1, 2, 'supersedes', "
                "'2026-01-01T00:00:00.000Z', '2026-01-01T00:00:00.000Z', '{}', 0),"
                "(9, '018f6b2e-7c3a-7c00-8000-000000000002', 2, 1, 'supersedes', "
                "'2026-01-01T00:00:00.000Z', '2026-01-01T00:00:00.000Z', '{}', 0);");
    r = import_from_db(local, foreign);
    ASSERT_EQ_INT(r.exit_code, 0);
    (void)snprintf(want, sizeof want,
                   "\"skipped\":1,\"errors\":[{\"file\":\"%s\",\"line\":9,\"message\":\"invalid "
                   "link\"}]",
                   base);
    ASSERT_STR_CONTAINS(r.out, want);
    cmd_result_free(&r);
    free(base);
    free(local);
    free(foreign);
}

/* A source link whose kind the schema forbids is an invalid link, not an aborted import. */
TEST(cli_import_v6_source_unknown_link_kind_is_an_invalid_link)
{
    char *local = make_temp_db_path();
    char *foreign = given_v6_source_a_b();
    char *line = NULL;
    CmdResult r;

    sqlite_exec(foreign,
                "PRAGMA ignore_check_constraints = ON;"
                "INSERT INTO entry_links(rowid, id, from_id, to_id, kind, created_at, updated_at, "
                "version_vector, change_seq) VALUES "
                "(3, '018f6b2e-7c3a-7c00-8000-000000000001', 1, 2, 'owns', "
                "'2026-01-01T00:00:00.000Z', '2026-01-01T00:00:00.000Z', '{}', 0);");
    r = import_from_db(local, foreign);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":2");
    ASSERT_STR_CONTAINS(r.out, "\"line\":3,\"message\":\"invalid link\"");
    cmd_result_free(&r);
    line = harness_sqlite_query_line(local, "SELECT COUNT(*) FROM entry_links;");
    ASSERT_STREQ(line, "0");
    free(line);
    free(local);
    free(foreign);
}

/* A v6 prefixes row is a settings row: a value the registry refuses is skipped, never stored. */
TEST(cli_import_v6_source_invalid_prefixes_value_is_skipped)
{
    char *local = make_temp_db_path();
    char *foreign = given_v6_source_a_b();
    char *line = NULL;
    const char *get[] = {"--json", "settings", "get", "remember.buckets.prefixes"};
    CmdResult r;

    sqlite_exec(foreign,
                "INSERT INTO settings(key, value, updated_by, updated_at, device_id, "
                "version_vector, deleted_at, change_seq) VALUES "
                "('remember.buckets.prefixes', 'not json', '{\"kind\":\"human\",\"id\":null}', "
                "'2026-01-01T00:00:00.000Z', '018f6b2e-7c3a-7c00-8000-0000000000aa', "
                "'{\"018f6b2e-7c3a-7c00-8000-0000000000aa\":9}', NULL, 1);");
    r = import_from_db(local, foreign);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"settings\":{\"written\":0,\"unchanged\":0,\"skipped\":1}");
    ASSERT_STR_CONTAINS(r.out, "\"code\":\"setting_invalid\"");
    cmd_result_free(&r);
    line = harness_sqlite_query_line(local, "SELECT COUNT(*) FROM settings;");
    ASSERT_STREQ(line, "0");
    free(line);
    r = run_settings(local, get, 4);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    free(local);
    free(foreign);
}

/* A v6 prefixes row with a forged actor is skipped (ST-8.4 bad field), never stored. */
TEST(cli_import_v6_source_prefixes_row_with_a_bad_actor_is_skipped)
{
    char *local = make_temp_db_path();
    char *foreign = given_v6_source_a_b();
    char *line = NULL;
    CmdResult r;

    sqlite_exec(foreign, "INSERT INTO settings(key, value, updated_by, updated_at, device_id, "
                         "version_vector, deleted_at, change_seq) VALUES "
                         "('remember.buckets.prefixes', '[\"ok:\"]', 'evil', "
                         "'2026-01-01T00:00:00.000Z', '018f6b2e-7c3a-7c00-8000-0000000000aa', "
                         "'{\"018f6b2e-7c3a-7c00-8000-0000000000aa\":9}', NULL, 1);");
    r = import_from_db(local, foreign);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"settings\":{\"written\":0,\"unchanged\":0,\"skipped\":1}");
    cmd_result_free(&r);
    line = harness_sqlite_query_line(local, "SELECT COUNT(*) FROM settings;");
    ASSERT_STREQ(line, "0");
    free(line);
    free(local);
    free(foreign);
}

/* G2 (decision:plan23-review-g2-from-db-actors): --from-db memories are updated by import. */
TEST(cli_import_v6_source_memories_are_updated_by_import)
{
    char *local = make_temp_db_path();
    char *foreign = given_v6_source_a_b();
    char *got = NULL;
    CmdResult r;

    sqlite_exec(foreign, "UPDATE entries SET updated_by = '{\"kind\":\"agent\",\"id\":\"bot\"}';");
    r = import_from_db(local, foreign);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    got = harness_sqlite_query_line(
        local, "SELECT COUNT(*) || ' ' || group_concat(DISTINCT updated_by) FROM entries;");
    ASSERT_STREQ(got, "2 {\"kind\":\"import\",\"id\":null}");
    free(got);
    free(local);
    free(foreign);
}

/* G2: a v6 created_by that is not an actor is a rejected row, never a human one. */
TEST(cli_import_v6_source_bad_created_by_is_rejected)
{
    char *local = make_temp_db_path();
    char *foreign = given_v6_source_a_b();
    char *got = NULL;
    CmdResult r;

    sqlite_exec(foreign, "PRAGMA ignore_check_constraints = ON;"
                         "UPDATE entries SET created_by = 'garbage' WHERE key = 'a';");
    r = import_from_db(local, foreign);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out,
                        "\"rejected\":{\"count\":1,\"items\":[{\"source_local_id\":1,\"field\":"
                        "\"created_by\"}]}");
    cmd_result_free(&r);
    got = harness_sqlite_query_line(local, "SELECT group_concat(key) FROM entries;");
    ASSERT_STREQ(got, "b");
    free(got);
    free(local);
    free(foreign);
}

/* A v6 source keeps its tombstones and expiry times. */
TEST(cli_import_v6_source_keeps_deleted_at_and_expires_at)
{
    char *local = make_temp_db_path();
    char *foreign = make_temp_db_path();
    const char *add_del[] = {"add", "--key", "del", "gone"};
    const char *del[] = {"delete", "--key", "del"};
    const char *add_exp[] = {"add", "--key", "exp", "--expires", "2020-01-01T00:00:00.000Z", "old"};
    char *got = NULL;
    CmdResult r;

    ASSERT_TRUE(local != NULL && foreign != NULL);
    given_added(foreign, add_del, sizeof add_del / sizeof add_del[0]);
    given_added(foreign, del, sizeof del / sizeof del[0]);
    given_added(foreign, add_exp, sizeof add_exp / sizeof add_exp[0]);
    r = import_from_db(local, foreign);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":2");
    cmd_result_free(&r);
    got = harness_sqlite_query_line(local, "SELECT group_concat(key || ':' || "
                                           "(deleted_at IS NOT NULL) || ':' || "
                                           "coalesce(expires_at, '-'), ';') FROM "
                                           "(SELECT * FROM entries ORDER BY key);");
    ASSERT_STREQ(got, "del:1:-;exp:0:2020-01-01T00:00:00.000Z");
    free(got);
    free(local);
    free(foreign);
}

void register_sync_import_tests(void)
{
    RUN_TEST(cli_import_v6_source_cycle_lists_an_invalid_link_by_rowid);
    RUN_TEST(cli_import_v6_source_unknown_link_kind_is_an_invalid_link);
    RUN_TEST(cli_import_v6_source_invalid_prefixes_value_is_skipped);
    RUN_TEST(cli_import_v6_source_prefixes_row_with_a_bad_actor_is_skipped);
    RUN_TEST(cli_import_inserts_preserves_sync_id_remaps_links_no_device_register);
    RUN_TEST(cli_import_refuses_v3_source);
    RUN_TEST(cli_import_refuses_source_newer_than_v6);
    RUN_TEST(cli_import_v4_source_is_read_only_and_optional_objects_are_absent);
    RUN_TEST(cli_import_v5_source_is_read_only_and_optional_rows_stay_there);
    RUN_TEST(cli_import_v6_source_copies_id_and_prefix_ignores_outbox);
    RUN_TEST(cli_import_identical_automerge_concurrent_conflict);
    RUN_TEST(cli_import_key_clash_and_hash_clash_exit_0);
    RUN_TEST(cli_import_key_clash_reimport_idempotent);
    RUN_TEST(cli_conflict_accept_keep_both_concurrent_remints);
    RUN_TEST(cli_conflict_accept_keep_both_key_clash_keeps_incoming_sync_id);
    RUN_TEST(cli_import_incoming_dominates_updates);
    RUN_TEST(cli_import_identical_content_with_a_newer_vector_is_unchanged);
    RUN_TEST(store_import_no_sidecar_copy_devices_stay_one);
    RUN_TEST(cli_conflict_accept_keep_local_and_incoming);
    RUN_TEST(cli_import_insert_and_accept_incoming_resync_the_fts_key);
    RUN_TEST(cli_conflict_accept_keep_incoming_key_clash_demotes);
    RUN_TEST(cli_import_local_dominates_unchanged);
    RUN_TEST(cli_import_soft_deleted_and_expired_rows);
    RUN_TEST(cli_import_conflict_snapshot_json_escapes);
    RUN_TEST(cli_import_and_conflict_human_and_help);
    RUN_TEST(cli_import_conflict_error_paths);
    RUN_TEST(cli_conflict_accept_human);
    RUN_TEST(cli_import_incoming_dominates_keyless_hash_clash);
    RUN_TEST(cli_conflict_accept_incoming_many_tags);
    RUN_TEST(cli_conflict_accept_hash_clash_keep_incoming_and_both_refuse_fake_key);
    RUN_TEST(cli_import_incoming_dominates_expires_deleted_keyless);
    RUN_TEST(cli_import_bad_vv_row_is_rejected);
    RUN_TEST(cli_conflicts_bad_reason_errors);
    RUN_TEST(cli_conflict_accept_concurrent_keep_incoming_demotes_other_key);
    RUN_TEST(cli_conflict_accept_concurrent_keep_incoming_hash_taken_refuses);
    RUN_TEST(cli_import_missing_source_errors);
    RUN_TEST(cli_conflict_accept_demote_hash_escape_refuses);
    RUN_TEST(cli_import_vv_zero_clock_in_a_membership);
    RUN_TEST(cli_import_concurrent_reimport_idempotent);
    RUN_TEST(cli_import_skips_noncanonical_key_and_tag_rows);
    RUN_TEST(cli_import_skips_noncanonical_row_already_present);
    RUN_TEST(cli_conflicts_human_masks_a_control_byte_in_the_sync_id);
    RUN_TEST(cli_import_skips_rows_with_a_non_canonical_peer_field);
    RUN_TEST(cli_conflicts_refuses_a_snapshot_that_is_not_an_object);
    RUN_TEST(cli_import_refuses_to_snapshot_a_non_canonical_local_vector);
    RUN_TEST(cli_import_v6_source_memories_are_updated_by_import);
    RUN_TEST(cli_import_v6_source_bad_created_by_is_rejected);
    RUN_TEST(cli_import_v6_source_keeps_deleted_at_and_expires_at);
}

// NOLINTEND(readability-identifier-length,cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,android-cloexec-fopen,bugprone-unchecked-string-to-number-conversion,cert-err34-c)
