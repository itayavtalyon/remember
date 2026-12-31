#include "harness.h"
#include "register.h"
#include "store.h"
#include "test.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Fixture sizes and RFC UUID layout; fopen in tests is short-lived. */
// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,readability-identifier-length,android-cloexec-fopen)

static const char k_hash_a[] = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
static const char k_hash_b[] = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
static const char k_now[] = "2026-06-15T12:00:00.000Z";
static const char k_later[] = "2026-06-16T12:00:00.000Z";

enum { LIST_PAGE = 20 };

static void assert_query_is(const char *db, QueryExpect check)
{
    char *row = harness_sqlite_query_line(db, check.sql);

    ASSERT_TRUE(row != NULL);
    ASSERT_STREQ(row != NULL ? row : "", check.want);
    free(row);
}

typedef struct {
    const char *query;
    size_t want;
    StoreBin bin;
    char pad_[4];
} SearchExpect;

/* FTS via the store port — do not inspect entries_fts with the system sqlite3
 * CLI (GHA macOS sqlite is older than the vendored amalgamation). */
static void assert_search_total(Store *s, SearchExpect check)
{
    SearchQuery sq;
    PageResult page;
    size_t i = 0;

    memset(&sq, 0, sizeof(sq));
    sq.query = check.query;
    sq.filters.limit = (size_t)LIST_PAGE;
    sq.filters.bin = check.bin;
    page = store_search(s, &sq, k_now).page;
    ASSERT_EQ_STATUS(page.st, STORE_OK);
    ASSERT_EQ_INT((int)page.total, (int)check.want);
    for (i = 0; i < page.count; i++) {
        store_entry_free(&page.entries[i]);
    }
    free(page.entries);
}

static int is_uuid_v7(const char *s)
{
    static const char *hex = "0123456789abcdef";
    size_t i = 0;

    if (s == NULL || strlen(s) != 36U) {
        return 0;
    }
    /* Length is 36. The analyzer drops that for a malloc'd line. */
    // NOLINTBEGIN(clang-analyzer-security.ArrayBound)
    if (s[8] != '-' || s[13] != '-' || s[18] != '-' || s[23] != '-') {
        return 0;
    }
    if (s[14] != '7') {
        return 0;
    }
    if (strchr("89ab", s[19]) == NULL) {
        return 0;
    }
    for (i = 0; i < 36U; i++) {
        if (s[i] == '-') {
            continue;
        }
        if (strchr(hex, s[i]) == NULL) {
            return 0;
        }
    }
    // NOLINTEND(clang-analyzer-security.ArrayBound)
    return 1;
}

TEST(store_open_creates_v6_sidecar_and_device)
{
    char *db = make_temp_db_path();
    char *side = NULL;
    char *uuid = NULL;
    char err[ERR_BUFSIZE];
    Store *s = NULL;
    struct stat st;

    ASSERT_TRUE(db != NULL);
    err[0] = '\0';
    s = store_open(db, err, sizeof(err));
    ASSERT_TRUE(s != NULL);
    ASSERT_STREQ(err, "");
    store_close(s);

    assert_query_is(db, (QueryExpect){.sql = "PRAGMA user_version;", .want = "6"});
    {
        char *devices = harness_sqlite_query_line(
            db, "SELECT name FROM sqlite_master WHERE type='table' AND name='devices';");
        ASSERT_TRUE(devices == NULL);
        free(devices);
    }
    assert_query_is(db, (QueryExpect){.sql = "SELECT COUNT(*) FROM conflicts;", .want = "0"});
    /* v6: id TEXT NOT NULL UNIQUE (008 §8 step 1) is the one index on the UUID. */
    assert_query_is(
        db, (QueryExpect){.sql = "SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND "
                                 "tbl_name='entries' AND name LIKE 'sqlite_autoindex%';",
                          .want = "1"});
    assert_query_is(
        db, (QueryExpect){.sql = "SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND "
                                 "name='ux_entries_sync_id';",
                          .want = "0"});

    side = harness_sidecar_path(db);
    ASSERT_TRUE(side != NULL);
    ASSERT_EQ_INT(stat(side, &st), 0);
    ASSERT_EQ_STATUS((st.st_mode & (unsigned)PERM_BITS_MASK), DB_FILE_PERMS);
    uuid = harness_read_line(side);
    ASSERT_TRUE(is_uuid_v7(uuid));
    free(uuid);
    free(side);
    free(db);
}

TEST(store_open_two_dbs_in_one_dir_distinct_sidecars)
{
    char tmpl[] = "/tmp/remember-two-db-XXXXXX";
    const char *dir = NULL;
    char path_a[160];
    char path_b[160];
    char err[ERR_BUFSIZE];
    Store *sa = NULL;
    Store *sb = NULL;
    char *ua = NULL;
    char *ub = NULL;

    dir = mkdtemp(tmpl);
    ASSERT_TRUE(dir != NULL);
    if (dir == NULL) {
        return;
    }
    (void)snprintf(path_a, sizeof(path_a), "%s/a.db", dir);
    (void)snprintf(path_b, sizeof(path_b), "%s/b.db", dir);
    sa = store_open(path_a, err, sizeof(err));
    sb = store_open(path_b, err, sizeof(err));
    ASSERT_TRUE(sa != NULL);
    ASSERT_TRUE(sb != NULL);
    store_close(sa);
    store_close(sb);

    {
        char side_a[176];
        char side_b[176];
        (void)snprintf(side_a, sizeof(side_a), "%s.d/device_id", path_a);
        (void)snprintf(side_b, sizeof(side_b), "%s.d/device_id", path_b);
        ua = harness_read_line(side_a);
        ub = harness_read_line(side_b);
    }
    ASSERT_TRUE(is_uuid_v7(ua));
    ASSERT_TRUE(is_uuid_v7(ub));
    ASSERT_TRUE(ua != NULL && ub != NULL && strcmp(ua, ub) != 0);
    free(ua);
    free(ub);
    harness_remove_tree(dir);
}

TEST(store_open_migrates_v3_to_v6_preserves_rows)
{
    char *db = make_temp_db_path();
    char err[ERR_BUFSIZE];
    Store *s = NULL;
    char *side = NULL;
    char *dev = NULL;

    ASSERT_TRUE(db != NULL);
    free(harness_sqlite_query_line(
        db, "CREATE TABLE entries(id INTEGER PRIMARY KEY, key TEXT, body TEXT NOT NULL, "
            "body_hash TEXT NOT NULL, source TEXT NOT NULL, created_at TEXT NOT NULL, "
            "updated_at TEXT NOT NULL, expires_at TEXT);"
            "INSERT INTO entries(id, body, body_hash, source, created_at, updated_at) VALUES"
            "(1,'alpha','h1','human','2026-01-01T00:00:00.000Z','2026-01-01T00:00:00.000Z'),"
            "(2,'beta','h2','human','2026-01-01T00:00:00.000Z','2026-01-01T00:00:00.000Z');"
            "PRAGMA user_version=3;"));
    free(harness_sqlite_query_line(
        db, "CREATE TABLE entry_links ("
            "  from_id INTEGER NOT NULL REFERENCES entries(id) ON DELETE CASCADE,"
            "  to_id INTEGER NOT NULL REFERENCES entries(id) ON DELETE CASCADE,"
            "  kind TEXT NOT NULL, created_at TEXT NOT NULL, updated_at TEXT NOT NULL);"
            "INSERT INTO entry_links(from_id, to_id, kind, created_at, updated_at) VALUES"
            "(1,2,'cites','2026-01-01T00:00:00.000Z','2026-01-01T00:00:00.000Z');"));
    /* tags + entry_tags prove the FK-off rebuild's DROP does not cascade child rows. */
    free(harness_sqlite_query_line(
        db, "CREATE TABLE tags(id INTEGER PRIMARY KEY, name TEXT NOT NULL UNIQUE);"
            "CREATE TABLE entry_tags(entry_id INTEGER NOT NULL REFERENCES entries(id) "
            "ON DELETE CASCADE, tag_id INTEGER NOT NULL REFERENCES tags(id) ON DELETE CASCADE, "
            "PRIMARY KEY(entry_id, tag_id));"
            "INSERT INTO tags(id, name) VALUES(1,'t');"
            "INSERT INTO entry_tags(entry_id, tag_id) VALUES(1,1);"));
    assert_query_is(db, (QueryExpect){.sql = "PRAGMA user_version;", .want = "3"});

    err[0] = '\0';
    s = store_open(db, err, sizeof(err));
    ASSERT_TRUE(s != NULL);
    ASSERT_STREQ(err, "");
    store_close(s);

    assert_query_is(db, (QueryExpect){.sql = "PRAGMA user_version;", .want = "6"});
    assert_query_is(
        db, (QueryExpect){.sql = "SELECT body FROM entries WHERE local_id=1;", .want = "alpha"});
    assert_query_is(db, (QueryExpect){.sql = "SELECT COUNT(*) FROM entry_links;", .want = "1"});
    assert_query_is(db, (QueryExpect){.sql = "SELECT COUNT(*) FROM entry_tags;", .want = "1"});
    assert_query_is(db,
                    (QueryExpect){.sql = "SELECT COUNT(DISTINCT id) FROM entries;", .want = "2"});
    {
        char *devices = harness_sqlite_query_line(
            db, "SELECT name FROM sqlite_master WHERE type='table' AND name='devices';");
        ASSERT_TRUE(devices == NULL);
        free(devices);
    }
    /* Rebuilt columns match a fresh create: NOT NULL, and one index on the UUID. */
    assert_query_is(
        db, (QueryExpect){
                .sql = "SELECT \"notnull\" FROM pragma_table_info('entries') WHERE name='id';",
                .want = "1"});
    assert_query_is(
        db,
        (QueryExpect){
            .sql =
                "SELECT \"notnull\" FROM pragma_table_info('entries') WHERE name='version_vector';",
            .want = "1"});
    assert_query_is(
        db, (QueryExpect){.sql = "SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND "
                                 "tbl_name='entries' AND name LIKE 'sqlite_autoindex%';",
                          .want = "1"});

    side = harness_sidecar_path(db);
    dev = harness_read_line(side);
    ASSERT_TRUE(is_uuid_v7(dev));
    {
        char sql[160];
        (void)snprintf(sql, sizeof(sql),
                       "SELECT COUNT(*) FROM entries WHERE version_vector = '{\"%s\":1}';",
                       dev != NULL ? dev : "");
        assert_query_is(db, (QueryExpect){.sql = sql, .want = "2"});
    }
    free(dev);
    free(side);
    free(db);
}

TEST(store_add_mints_v7_sync_id_and_get_by_sync_id)
{
    char *db = make_temp_db_path();
    char err[ERR_BUFSIZE];
    Store *s = NULL;
    Entry e;
    StoreAddAction act = STORE_ADD_CREATED;
    char sync[64];

    ASSERT_TRUE(db != NULL);
    s = store_open(db, err, sizeof(err));
    ASSERT_TRUE(s != NULL);
    memset(&e, 0, sizeof(e));
    ASSERT_EQ_STATUS(
        store_add(s, "hello", k_hash_a, "pref:editor", NULL, 0U, "human", NULL, k_now, &act, &e),
        STORE_OK);
    ASSERT_TRUE(is_uuid_v7(e.sync_id));
    ASSERT_TRUE(e.deleted_at == NULL);
    ASSERT_TRUE(e.version_vector != NULL && e.version_vector[0] == '{');
    (void)snprintf(sync, sizeof(sync), "%s", e.sync_id);
    store_entry_free(&e);

    memset(&e, 0, sizeof(e));
    ASSERT_EQ_STATUS(store_get_by_sync_id(s, sync, STORE_BIN_LIVE, k_now, &e), STORE_OK);
    ASSERT_STREQ(e.body, "hello");
    ASSERT_STREQ(e.sync_id, sync);
    store_entry_free(&e);
    store_close(s);
    free(db);
}

TEST(store_sync_id_stable_across_update)
{
    char *db = make_temp_db_path();
    char err[ERR_BUFSIZE];
    Store *s = NULL;
    Entry e;
    StoreAddAction act = STORE_ADD_CREATED;
    char sync[64];
    long long conflict = 0;

    ASSERT_TRUE(db != NULL);
    s = store_open(db, err, sizeof(err));
    ASSERT_TRUE(s != NULL);
    memset(&e, 0, sizeof(e));
    ASSERT_EQ_STATUS(store_add(s, "one", k_hash_a, "k", NULL, 0U, "human", NULL, k_now, &act, &e),
                     STORE_OK);
    (void)snprintf(sync, sizeof(sync), "%s", e.sync_id);
    {
        char vv_before[80];
        (void)snprintf(vv_before, sizeof(vv_before), "%s", e.version_vector);
        store_entry_free(&e);

        memset(&e, 0, sizeof(e));
        ASSERT_EQ_STATUS(store_update(s, 1,
                                      &(StoreUpdate){
                                          .set_body = true,
                                          .body = "two",
                                          .body_hash = k_hash_b,
                                      },
                                      k_now, &e, &conflict),
                         STORE_OK);
        ASSERT_STREQ(e.sync_id, sync);
        /* A plain body edit advances the version vector (criteria #12). */
        ASSERT_TRUE(e.version_vector != NULL);
        if (e.version_vector != NULL) {
            ASSERT_TRUE(strcmp(e.version_vector, vv_before) != 0);
        }
    }
    store_entry_free(&e);
    store_close(s);
    free(db);
}

TEST(store_get_does_not_rewrite_sidecar)
{
    char *db = make_temp_db_path();
    char err[ERR_BUFSIZE];
    Store *s = NULL;
    Entry e;
    StoreAddAction act = STORE_ADD_CREATED;
    char *side = NULL;
    char *before = NULL;
    char *after = NULL;

    ASSERT_TRUE(db != NULL);
    s = store_open(db, err, sizeof(err));
    ASSERT_TRUE(s != NULL);
    memset(&e, 0, sizeof(e));
    ASSERT_EQ_STATUS(store_add(s, "x", k_hash_a, NULL, NULL, 0U, "human", NULL, k_now, &act, &e),
                     STORE_OK);
    store_entry_free(&e);
    store_close(s);

    side = harness_sidecar_path(db);
    before = harness_read_line(side);
    ASSERT_TRUE(is_uuid_v7(before));

    s = store_open(db, err, sizeof(err));
    ASSERT_TRUE(s != NULL);
    memset(&e, 0, sizeof(e));
    ASSERT_EQ_STATUS(store_get(s, 1, STORE_BIN_LIVE, k_now, &e), STORE_OK);
    store_entry_free(&e);
    store_close(s);

    after = harness_read_line(side);
    ASSERT_STREQ(before, after);
    free(before);
    free(after);
    free(side);
    free(db);
}

TEST(store_missing_sidecar_mints_a_new_id)
{
    char *db = make_temp_db_path();
    char err[ERR_BUFSIZE];
    Store *s = NULL;
    char *side = NULL;
    char *orig = NULL;
    char *minted = NULL;
    struct stat st;

    ASSERT_TRUE(db != NULL);
    s = store_open(db, err, sizeof(err));
    ASSERT_TRUE(s != NULL);
    store_close(s);

    side = harness_sidecar_path(db);
    orig = harness_read_line(side);
    ASSERT_TRUE(is_uuid_v7(orig));
    ASSERT_EQ_INT(remove(side), 0);

    s = store_open(db, err, sizeof(err));
    ASSERT_TRUE(s != NULL);
    store_close(s);

    ASSERT_EQ_INT(stat(side, &st), 0);
    ASSERT_EQ_STATUS((st.st_mode & (unsigned)PERM_BITS_MASK), DB_FILE_PERMS);
    minted = harness_read_line(side);
    ASSERT_TRUE(is_uuid_v7(minted));
    ASSERT_TRUE(orig != NULL && minted != NULL && strcmp(orig, minted) != 0);
    free(orig);
    free(minted);
    free(side);
    free(db);
}

TEST(store_get_any_excludes_deleted)
{
    char *db = make_temp_db_path();
    char err[ERR_BUFSIZE];
    Store *s = NULL;
    Entry e;
    StoreAddAction act = STORE_ADD_CREATED;
    char sync[64];

    ASSERT_TRUE(db != NULL);
    s = store_open(db, err, sizeof(err));
    ASSERT_TRUE(s != NULL);
    memset(&e, 0, sizeof(e));
    ASSERT_EQ_STATUS(
        store_add(s, "gone", k_hash_a, "delme", NULL, 0U, "human", NULL, k_now, &act, &e),
        STORE_OK);
    (void)snprintf(sync, sizeof(sync), "%s", e.sync_id);
    store_entry_free(&e);
    free(harness_sqlite_query_line(
        db, "UPDATE entries SET deleted_at='2026-06-15T12:00:00.000Z' WHERE local_id=1;"));

    memset(&e, 0, sizeof(e));
    ASSERT_EQ_STATUS(store_get_any(s, 1, &e), STORE_ERR_NOT_FOUND);
    store_entry_free(&e);
    memset(&e, 0, sizeof(e));
    ASSERT_EQ_STATUS(store_get_any_by_key(s, "delme", &e), STORE_ERR_NOT_FOUND);
    store_entry_free(&e);
    memset(&e, 0, sizeof(e));
    ASSERT_EQ_STATUS(store_get_any_by_sync_id(s, sync, &e), STORE_ERR_NOT_FOUND);
    store_entry_free(&e);
    memset(&e, 0, sizeof(e));
    ASSERT_EQ_STATUS(store_get_row(s, 1, &e), STORE_OK);
    ASSERT_TRUE(e.deleted_at != NULL);
    store_entry_free(&e);
    memset(&e, 0, sizeof(e));
    ASSERT_EQ_STATUS(store_get_row_by_key(s, "delme", &e), STORE_OK);
    ASSERT_TRUE(e.deleted_at != NULL);
    store_entry_free(&e);
    memset(&e, 0, sizeof(e));
    ASSERT_EQ_STATUS(store_get_row_by_sync_id(s, sync, &e), STORE_OK);
    ASSERT_TRUE(e.deleted_at != NULL);
    store_entry_free(&e);
    memset(&e, 0, sizeof(e));
    ASSERT_EQ_STATUS(store_get(s, 1, STORE_BIN_LIVE, k_now, &e), STORE_ERR_DELETED);
    store_entry_free(&e);
    memset(&e, 0, sizeof(e));
    ASSERT_EQ_STATUS(store_get(s, 1, STORE_BIN_DELETED, k_now, &e), STORE_OK);
    ASSERT_STREQ(e.body, "gone");
    store_entry_free(&e);
    store_close(s);
    free(db);
}

TEST(store_link_unlink_rekey_bump_vv)
{
    char *db = make_temp_db_path();
    char err[ERR_BUFSIZE];
    Store *s = NULL;
    Entry ea;
    Entry eb;
    StoreAddAction act = STORE_ADD_CREATED;
    StoreLinkAction lact = STORE_LINK_CREATED;
    StoreNeighbor stub;
    StoreNeighbor *gone = NULL;
    size_t n = 0U;
    StoreEdgeKind related = STORE_EDGE_RELATED;
    char vv_a0[80];
    char vv_b0[80];
    char sync[64];
    long long conflict = 0;

    ASSERT_TRUE(db != NULL);
    s = store_open(db, err, sizeof(err));
    ASSERT_TRUE(s != NULL);
    memset(&ea, 0, sizeof(ea));
    memset(&eb, 0, sizeof(eb));
    ASSERT_EQ_STATUS(
        store_add(s, "alpha", k_hash_a, "ka", NULL, 0U, "human", NULL, k_now, &act, &ea), STORE_OK);
    ASSERT_EQ_STATUS(
        store_add(s, "beta", k_hash_b, NULL, NULL, 0U, "human", NULL, k_now, &act, &eb), STORE_OK);
    (void)snprintf(vv_a0, sizeof(vv_a0), "%s", ea.version_vector);
    (void)snprintf(vv_b0, sizeof(vv_b0), "%s", eb.version_vector);
    (void)snprintf(sync, sizeof(sync), "%s", ea.sync_id);
    store_entry_free(&ea);
    store_entry_free(&eb);

    memset(&stub, 0, sizeof(stub));
    ASSERT_EQ_STATUS(
        store_link(s, (StoreEdge){.from_id = 1, .to_id = 2}, related, NULL, k_later, &lact, &stub),
        STORE_OK);
    store_neighbor_free(&stub);

    memset(&ea, 0, sizeof(ea));
    memset(&eb, 0, sizeof(eb));
    ASSERT_EQ_STATUS(store_get_any(s, 1, &ea), STORE_OK);
    ASSERT_EQ_STATUS(store_get_any(s, 2, &eb), STORE_OK);
    ASSERT_STREQ(ea.version_vector, vv_a0);
    ASSERT_STREQ(eb.version_vector, vv_b0);
    ASSERT_STREQ(ea.updated_at, k_later);
    ASSERT_STREQ(eb.updated_by, "{\"kind\":\"human\",\"id\":null}");
    store_entry_free(&ea);
    store_entry_free(&eb);

    ASSERT_EQ_STATUS(store_unlink(s, 1, 2, &related, NULL, k_later, &gone, &n), STORE_OK);
    ASSERT_EQ_INT((int)n, 1);
    store_neighbors_free(gone, n);
    memset(&ea, 0, sizeof(ea));
    memset(&eb, 0, sizeof(eb));
    ASSERT_EQ_STATUS(store_get_any(s, 1, &ea), STORE_OK);
    ASSERT_EQ_STATUS(store_get_any(s, 2, &eb), STORE_OK);
    ASSERT_STREQ(ea.version_vector, vv_a0);
    ASSERT_STREQ(eb.version_vector, vv_b0);
    {
        char *gone_at = harness_sqlite_query_line(db, "SELECT deleted_at FROM entry_links;");

        ASSERT_STREQ(gone_at != NULL ? gone_at : "", k_later);
        free(gone_at);
    }
    store_entry_free(&ea);
    store_entry_free(&eb);

    /* no-op unlink does not bump */
    ASSERT_EQ_STATUS(store_unlink(s, 1, 2, &related, NULL, k_now, &gone, &n), STORE_OK);
    ASSERT_EQ_INT((int)n, 0);
    memset(&ea, 0, sizeof(ea));
    ASSERT_EQ_STATUS(store_get_any(s, 1, &ea), STORE_OK);
    ASSERT_STREQ(ea.version_vector, vv_a0);
    store_entry_free(&ea);

    memset(&ea, 0, sizeof(ea));
    ASSERT_EQ_STATUS(store_rekey(s, 1, (RekeyKeys){.key_or_null = NULL, .new_key_or_null = "kb"},
                                 STORE_BIN_LIVE, NULL, k_later, &ea, &conflict),
                     STORE_OK);
    ASSERT_STREQ(ea.sync_id, sync);
    ASSERT_TRUE(strcmp(ea.version_vector, vv_a0) != 0);
    store_entry_free(&ea);

    /* live row still resolves by sync_id via get_any */
    memset(&ea, 0, sizeof(ea));
    ASSERT_EQ_STATUS(store_get_any_by_sync_id(s, sync, &ea), STORE_OK);
    ASSERT_STREQ(ea.key, "kb");
    store_entry_free(&ea);
    store_close(s);
    free(db);
}

TEST(store_invalid_sidecar_refuses_open)
{
    char *db = make_temp_db_path();
    char err[ERR_BUFSIZE];
    Store *s = NULL;
    char *side = NULL;
    FILE *f = NULL;

    ASSERT_TRUE(db != NULL);
    s = store_open(db, err, sizeof(err));
    ASSERT_TRUE(s != NULL);
    store_close(s);

    side = harness_sidecar_path(db);
    ASSERT_TRUE(side != NULL);
    f = fopen(side, "w");
    ASSERT_TRUE(f != NULL);
    if (f != NULL) {
        (void)fputs("not-a-uuid\n", f);
        (void)fclose(f);
    }
    err[0] = '\0';
    s = store_open(db, err, sizeof(err));
    ASSERT_TRUE(s == NULL);
    ASSERT_STR_CONTAINS(err, "invalid device_id sidecar");
    free(side);
    free(db);
}

TEST(store_reopen_keeps_sidecar)
{
    char *db = make_temp_db_path();
    char err[ERR_BUFSIZE];
    Store *s = NULL;
    char *side = NULL;
    char *orig = NULL;
    char *after = NULL;

    ASSERT_TRUE(db != NULL);
    s = store_open(db, err, sizeof(err));
    ASSERT_TRUE(s != NULL);
    store_close(s);

    side = harness_sidecar_path(db);
    orig = harness_read_line(side);
    ASSERT_TRUE(is_uuid_v7(orig));
    s = store_open(db, err, sizeof(err));
    ASSERT_TRUE(s != NULL);
    store_close(s);
    after = harness_read_line(side);
    ASSERT_STREQ(orig, after);
    free(orig);
    free(after);
    free(side);
    free(db);
}

TEST(store_bin_matrix_deleted_vs_expired)
{
    char *db = make_temp_db_path();
    char err[ERR_BUFSIZE];
    Store *s = NULL;
    Entry e;
    StoreAddAction act = STORE_ADD_CREATED;

    ASSERT_TRUE(db != NULL);
    s = store_open(db, err, sizeof(err));
    ASSERT_TRUE(s != NULL);
    memset(&e, 0, sizeof(e));
    ASSERT_EQ_STATUS(store_add(s, "exp", k_hash_a, NULL, NULL, 0U, "human",
                               "2020-01-01T00:00:00.000Z", k_now, &act, &e),
                     STORE_OK);
    store_entry_free(&e);
    memset(&e, 0, sizeof(e));
    ASSERT_EQ_STATUS(store_get(s, 1, STORE_BIN_DELETED, k_now, &e), STORE_ERR_EXPIRED);
    store_entry_free(&e);

    memset(&e, 0, sizeof(e));
    ASSERT_EQ_STATUS(
        store_add(s, "del", k_hash_b, "dkey", NULL, 0U, "human", NULL, k_now, &act, &e), STORE_OK);
    store_entry_free(&e);
    free(harness_sqlite_query_line(
        db, "UPDATE entries SET deleted_at='2026-06-15T12:00:00.000Z' WHERE local_id=2;"));
    memset(&e, 0, sizeof(e));
    ASSERT_EQ_STATUS(store_get(s, 2, STORE_BIN_EXPIRED, k_now, &e), STORE_ERR_DELETED);
    store_entry_free(&e);
    memset(&e, 0, sizeof(e));
    ASSERT_EQ_STATUS(
        store_get_by_sync_id(s, "00000000-0000-7000-8000-000000000000", STORE_BIN_LIVE, k_now, &e),
        STORE_ERR_NOT_FOUND);
    store_entry_free(&e);
    store_close(s);
    free(db);
}

TEST(store_purge_trash_skips_deleted)
{
    char *db = make_temp_db_path();
    char err[ERR_BUFSIZE];
    Store *s = NULL;
    Entry e;
    Entry *gone = NULL;
    size_t n = 0;
    StoreAddAction act = STORE_ADD_CREATED;

    ASSERT_TRUE(db != NULL);
    s = store_open(db, err, sizeof(err));
    ASSERT_TRUE(s != NULL);
    memset(&e, 0, sizeof(e));
    ASSERT_EQ_STATUS(store_add(s, "keep-deleted", k_hash_a, NULL, NULL, 0U, "human",
                               "2020-01-01T00:00:00.000Z", k_now, &act, &e),
                     STORE_OK);
    store_entry_free(&e);
    free(harness_sqlite_query_line(
        db, "UPDATE entries SET deleted_at='2026-06-15T12:00:00.000Z' WHERE local_id=1;"));
    ASSERT_EQ_STATUS(store_purge_trash(s, k_now, &gone, &n), STORE_OK);
    ASSERT_EQ_INT((int)n, 0);
    free(gone);
    memset(&e, 0, sizeof(e));
    ASSERT_EQ_STATUS(store_get(s, 1, STORE_BIN_DELETED, k_now, &e), STORE_OK);
    store_entry_free(&e);
    store_close(s);
    free(db);
}

TEST(store_empty_sidecar_refuses_open)
{
    char *db = make_temp_db_path();
    char err[ERR_BUFSIZE];
    Store *s = NULL;
    char *side = NULL;
    FILE *f = NULL;

    ASSERT_TRUE(db != NULL);
    s = store_open(db, err, sizeof(err));
    ASSERT_TRUE(s != NULL);
    store_close(s);
    side = harness_sidecar_path(db);
    ASSERT_TRUE(side != NULL);
    f = fopen(side, "w");
    ASSERT_TRUE(f != NULL);
    if (f != NULL) {
        (void)fclose(f);
    }
    err[0] = '\0';
    s = store_open(db, err, sizeof(err));
    ASSERT_TRUE(s == NULL);
    ASSERT_STR_CONTAINS(err, "invalid device_id sidecar");
    free(side);
    free(db);
}

TEST(store_list_tags_deleted_bin)
{
    char *db = make_temp_db_path();
    char err[ERR_BUFSIZE];
    Store *s = NULL;
    Entry e;
    StoreAddAction act = STORE_ADD_CREATED;
    const char *tags_in[] = {"gone"};
    TagCount *tc = NULL;
    size_t ntags = 0;
    ListQuery q;
    PageResult page;
    size_t i = 0;

    ASSERT_TRUE(db != NULL);
    s = store_open(db, err, sizeof(err));
    ASSERT_TRUE(s != NULL);
    memset(&e, 0, sizeof(e));
    ASSERT_EQ_STATUS(
        store_add(s, "deleted-row", k_hash_a, NULL, tags_in, 1U, "human", NULL, k_now, &act, &e),
        STORE_OK);
    store_entry_free(&e);
    free(harness_sqlite_query_line(
        db, "UPDATE entries SET deleted_at='2026-06-15T12:00:00.000Z' WHERE local_id=1;"));

    memset(&q, 0, sizeof(q));
    q.limit = LIST_PAGE;
    q.bin = STORE_BIN_DELETED;
    page = store_list(s, &q, k_now);
    ASSERT_EQ_INT((int)page.st, (int)STORE_OK);
    ASSERT_EQ_INT((int)page.total, 1);
    for (i = 0; i < page.count; i++) {
        store_entry_free(&page.entries[i]);
    }
    free(page.entries);

    ASSERT_EQ_STATUS(store_tags(s, STORE_BIN_DELETED, k_now, &tc, &ntags), STORE_OK);
    ASSERT_EQ_INT((int)ntags, 1);
    store_tags_free(tc, ntags);
    store_close(s);
    free(db);
}

TEST(store_soft_delete_live_keeps_body_fts_edges)
{
    char *db = make_temp_db_path();
    char err[ERR_BUFSIZE];
    Store *s = NULL;
    Entry e;
    Entry peer;
    StoreAddAction act = STORE_ADD_CREATED;
    StoreLinkAction lact = STORE_LINK_CREATED;
    StoreNeighbor stub;
    StoreNeighbor *rows = NULL;
    size_t n = 0;
    char sync[80];
    char vv_before[80];
    const char *tags[] = {"keep"};

    ASSERT_TRUE(db != NULL);
    s = store_open(db, err, sizeof(err));
    ASSERT_TRUE(s != NULL);
    memset(&e, 0, sizeof(e));
    memset(&peer, 0, sizeof(peer));
    memset(&stub, 0, sizeof(stub));
    ASSERT_EQ_STATUS(
        store_add(s, "keep-me", k_hash_a, "ksoft", tags, 1U, "human", NULL, k_now, &act, &e),
        STORE_OK);
    (void)snprintf(sync, sizeof(sync), "%s", e.sync_id);
    (void)snprintf(vv_before, sizeof(vv_before), "%s", e.version_vector);
    store_entry_free(&e);
    ASSERT_EQ_STATUS(
        store_add(s, "peer", k_hash_b, NULL, NULL, 0U, "human", NULL, k_now, &act, &peer),
        STORE_OK);
    ASSERT_EQ_STATUS(store_link(s, (StoreEdge){.from_id = 1, .to_id = peer.id}, STORE_EDGE_RELATED,
                                NULL, k_now, &lact, &stub),
                     STORE_OK);
    store_neighbor_free(&stub);
    store_entry_free(&peer);

    memset(&e, 0, sizeof(e));
    ASSERT_EQ_STATUS(store_soft_delete_by_id(s, 1, NULL, k_now, &e), STORE_OK);
    ASSERT_STREQ(e.body, "keep-me");
    ASSERT_STREQ(e.key, "ksoft");
    ASSERT_STREQ(e.sync_id, sync);
    ASSERT_TRUE(e.deleted_at != NULL);
    ASSERT_STREQ(e.deleted_at, k_now);
    ASSERT_TRUE(e.expires_at == NULL);
    ASSERT_EQ_INT((int)e.ntags, 1);
    ASSERT_TRUE(e.version_vector != NULL);
    if (e.version_vector != NULL) {
        ASSERT_TRUE(strcmp(e.version_vector, vv_before) != 0);
    }
    store_entry_free(&e);

    ASSERT_EQ_STATUS(store_get(s, 1, STORE_BIN_LIVE, k_now, &e), STORE_ERR_DELETED);
    store_entry_free(&e);
    ASSERT_EQ_STATUS(store_get(s, 1, STORE_BIN_DELETED, k_now, &e), STORE_OK);
    ASSERT_STREQ(e.sync_id, sync);
    store_entry_free(&e);
    ASSERT_EQ_STATUS(store_get_any(s, 1, &e), STORE_ERR_NOT_FOUND);
    store_entry_free(&e);

    assert_query_is(
        db, (QueryExpect){.sql = "SELECT count(*) FROM entries WHERE local_id=1;", .want = "1"});
    assert_search_total(s, (SearchExpect){.query = "keep", .bin = STORE_BIN_LIVE, .want = 0});
    assert_search_total(s, (SearchExpect){.query = "keep", .bin = STORE_BIN_DELETED, .want = 1});
    ASSERT_EQ_STATUS(store_list_neighbors(s, 1, NULL, STORE_NEIGHBOR_ALL, k_now, &rows, &n),
                     STORE_OK);
    ASSERT_EQ_INT((int)n, 1);
    store_neighbors_free(rows, n);
    store_close(s);
    free(db);
}

TEST(store_soft_delete_expired_clears_expires)
{
    char *db = make_temp_db_path();
    char err[ERR_BUFSIZE];
    Store *s = NULL;
    Entry e;
    StoreAddAction act = STORE_ADD_CREATED;

    ASSERT_TRUE(db != NULL);
    s = store_open(db, err, sizeof(err));
    ASSERT_TRUE(s != NULL);
    memset(&e, 0, sizeof(e));
    ASSERT_EQ_STATUS(store_add(s, "exp", k_hash_a, "kexp", NULL, 0U, "human",
                               "2020-01-01T00:00:00.000Z", k_now, &act, &e),
                     STORE_OK);
    store_entry_free(&e);
    ASSERT_EQ_STATUS(store_soft_delete_by_key(s, "kexp", NULL, k_now, &e), STORE_OK);
    ASSERT_TRUE(e.deleted_at != NULL);
    ASSERT_TRUE(e.expires_at == NULL);
    store_entry_free(&e);
    ASSERT_EQ_STATUS(store_get(s, 1, STORE_BIN_EXPIRED, k_now, &e), STORE_ERR_DELETED);
    store_entry_free(&e);
    ASSERT_EQ_STATUS(store_soft_delete_by_id(s, 1, NULL, k_now, &e), STORE_ERR_DELETED);
    store_entry_free(&e);
    store_close(s);
    free(db);
}

/* One due row: the ids realloc is the first store allocation, then the result
   array. A failed result array is out of memory, not a database error. */
TEST(store_soft_delete_expired_reports_oom_when_the_result_array_fails)
{
    char *db = make_temp_db_path();
    char err[ERR_BUFSIZE];
    Store *s = NULL;
    Entry e;
    Entry *rows = NULL;
    size_t n = 0U;
    StoreAddAction act = STORE_ADD_CREATED;

    ASSERT_TRUE(db != NULL);
    s = store_open(db, err, sizeof(err));
    ASSERT_TRUE(s != NULL);
    memset(&e, 0, sizeof(e));
    ASSERT_EQ_STATUS(store_add(s, "exp", k_hash_a, "kexp", NULL, 0U, "human",
                               "2020-01-01T00:00:00.000Z", k_now, &act, &e),
                     STORE_OK);
    store_entry_free(&e);
    store_test_fail_alloc_after(1);
    ASSERT_EQ_STATUS(store_soft_delete_expired(s, "human", k_now, &rows, &n), STORE_ERR_OOM);
    store_test_fail_alloc_after(-1);
    ASSERT_TRUE(rows == NULL);
    ASSERT_EQ_INT((int)n, 0);
    store_close(s);
    free(db);
}

/* No expired row is due: succeed with an empty result and allocate nothing. */
TEST(store_soft_delete_expired_with_zero_expired_rows)
{
    char *db = make_temp_db_path();
    char err[ERR_BUFSIZE];
    Store *s = NULL;
    Entry *rows = NULL;
    size_t n = 99U;

    ASSERT_TRUE(db != NULL);
    s = store_open(db, err, sizeof(err));
    ASSERT_TRUE(s != NULL);
    store_test_fail_alloc_after(0);
    ASSERT_EQ_STATUS(store_soft_delete_expired(s, "human", k_now, &rows, &n), STORE_OK);
    store_test_fail_alloc_after(-1);
    ASSERT_TRUE(rows == NULL);
    ASSERT_EQ_INT((int)n, 0);
    store_close(s);
    free(db);
}

TEST(store_hard_delete_expired_cascades_fts)
{
    char *db = make_temp_db_path();
    char err[ERR_BUFSIZE];
    Store *s = NULL;
    Entry e;
    StoreAddAction act = STORE_ADD_CREATED;
    StoreLinkAction lact = STORE_LINK_CREATED;
    StoreNeighbor stub;

    ASSERT_TRUE(db != NULL);
    s = store_open(db, err, sizeof(err));
    ASSERT_TRUE(s != NULL);
    memset(&e, 0, sizeof(e));
    memset(&stub, 0, sizeof(stub));
    ASSERT_EQ_STATUS(store_add(s, "exp", k_hash_a, NULL, NULL, 0U, "human",
                               "2020-01-01T00:00:00.000Z", k_now, &act, &e),
                     STORE_OK);
    store_entry_free(&e);
    ASSERT_EQ_STATUS(store_add(s, "peer", k_hash_b, NULL, NULL, 0U, "human", NULL, k_now, &act, &e),
                     STORE_OK);
    ASSERT_EQ_STATUS(store_link(s, (StoreEdge){.from_id = 1, .to_id = e.id}, STORE_EDGE_RELATED,
                                NULL, k_now, &lact, &stub),
                     STORE_OK);
    store_neighbor_free(&stub);
    store_entry_free(&e);

    ASSERT_EQ_STATUS(store_hard_delete_by_id(s, 1, STORE_BIN_EXPIRED, k_now, &e), STORE_OK);
    ASSERT_STREQ(e.body, "exp");
    store_entry_free(&e);
    ASSERT_EQ_STATUS(store_get(s, 1, STORE_BIN_EXPIRED, k_now, &e), STORE_ERR_NOT_FOUND);
    store_entry_free(&e);
    assert_query_is(
        db, (QueryExpect){.sql = "SELECT count(*) FROM entries WHERE local_id=1;", .want = "0"});
    assert_search_total(s, (SearchExpect){.query = "exp", .bin = STORE_BIN_EXPIRED, .want = 0});
    assert_query_is(db, (QueryExpect){.sql = "SELECT count(*) FROM entry_links;", .want = "0"});
    store_close(s);
    free(db);
}

TEST(store_hard_delete_needs_no_device_hatch)
{
    char *db = make_temp_db_path();
    char err[ERR_BUFSIZE];
    Store *s = NULL;
    Entry e;
    StoreAddAction act = STORE_ADD_CREATED;

    ASSERT_TRUE(db != NULL);
    s = store_open(db, err, sizeof(err));
    ASSERT_TRUE(s != NULL);
    memset(&e, 0, sizeof(e));
    ASSERT_EQ_STATUS(store_add(s, "x", k_hash_a, NULL, NULL, 0U, "human",
                               "2020-01-01T00:00:00.000Z", k_now, &act, &e),
                     STORE_OK);
    store_entry_free(&e);
    ASSERT_STREQ(store_status_message(STORE_ERR_NOT_SINGLE_DEVICE),
                 "hard delete requires exactly one registered device");
    ASSERT_EQ_STATUS(store_hard_delete_by_id(s, 1, STORE_BIN_EXPIRED, k_now, &e), STORE_OK);
    ASSERT_STREQ(e.body, "x");
    store_entry_free(&e);
    ASSERT_EQ_STATUS(store_get(s, 1, STORE_BIN_EXPIRED, k_now, &e), STORE_ERR_NOT_FOUND);
    store_entry_free(&e);
    store_close(s);
    free(db);
}

TEST(store_purge_deleted_and_expired)
{
    char *db = make_temp_db_path();
    char err[ERR_BUFSIZE];
    Store *s = NULL;
    Entry e;
    Entry *gone = NULL;
    size_t n = 0;
    StoreAddAction act = STORE_ADD_CREATED;

    ASSERT_TRUE(db != NULL);
    s = store_open(db, err, sizeof(err));
    ASSERT_TRUE(s != NULL);
    memset(&e, 0, sizeof(e));
    ASSERT_EQ_STATUS(store_add(s, "del", k_hash_a, "kd", NULL, 0U, "human", NULL, k_now, &act, &e),
                     STORE_OK);
    store_entry_free(&e);
    ASSERT_EQ_STATUS(store_soft_delete_by_id(s, 1, NULL, k_now, &e), STORE_OK);
    store_entry_free(&e);
    ASSERT_EQ_STATUS(store_add(s, "live", k_hash_b, NULL, NULL, 0U, "human", NULL, k_now, &act, &e),
                     STORE_OK);
    store_entry_free(&e);

    ASSERT_EQ_STATUS(store_purge(s, STORE_BIN_LIVE, k_now, &gone, &n), STORE_ERR_INTERNAL);
    ASSERT_EQ_STATUS(store_purge(s, STORE_BIN_DELETED, k_now, &gone, &n), STORE_OK);
    ASSERT_EQ_INT((int)n, 1);
    ASSERT_STREQ(gone[0].body, "del");
    store_entry_free(&gone[0]);
    free(gone);
    ASSERT_EQ_STATUS(store_get(s, 1, STORE_BIN_DELETED, k_now, &e), STORE_ERR_NOT_FOUND);
    store_entry_free(&e);
    ASSERT_EQ_STATUS(store_get(s, 2, STORE_BIN_LIVE, k_now, &e), STORE_OK);
    store_entry_free(&e);
    ASSERT_EQ_STATUS(store_add(s, "exp", k_hash_a, NULL, NULL, 0U, "human",
                               "2020-01-01T00:00:00.000Z", k_now, &act, &e),
                     STORE_OK);
    store_entry_free(&e);
    ASSERT_EQ_STATUS(store_purge(s, STORE_BIN_EXPIRED, k_now, &gone, &n), STORE_OK);
    ASSERT_EQ_INT((int)n, 1);
    ASSERT_STREQ(gone[0].body, "exp");
    store_entry_free(&gone[0]);
    free(gone);
    store_close(s);
    free(db);
}

TEST(store_add_revives_deleted_same_sync_id)
{
    char *db = make_temp_db_path();
    char err[ERR_BUFSIZE];
    Store *s = NULL;
    Entry e;
    StoreAddAction act = STORE_ADD_CREATED;
    char sync_k[80];
    char sync_h[80];
    const char *tags[] = {"t"};

    ASSERT_TRUE(db != NULL);
    s = store_open(db, err, sizeof(err));
    ASSERT_TRUE(s != NULL);
    memset(&e, 0, sizeof(e));
    ASSERT_EQ_STATUS(
        store_add(s, "keyed", k_hash_a, "slot", tags, 1U, "human", NULL, k_now, &act, &e),
        STORE_OK);
    (void)snprintf(sync_k, sizeof(sync_k), "%s", e.sync_id);
    store_entry_free(&e);
    ASSERT_EQ_STATUS(store_soft_delete_by_key(s, "slot", NULL, k_now, &e), STORE_OK);
    store_entry_free(&e);
    ASSERT_EQ_STATUS(
        store_add(s, "keyed-new", k_hash_b, "slot", NULL, 0U, "agent", NULL, k_now, &act, &e),
        STORE_OK);
    ASSERT_EQ_INT((int)act, (int)STORE_ADD_UPDATED);
    ASSERT_STREQ(e.sync_id, sync_k);
    ASSERT_TRUE(e.deleted_at == NULL);
    ASSERT_STREQ(e.body, "keyed-new");
    store_entry_free(&e);
    ASSERT_EQ_STATUS(store_get(s, 1, STORE_BIN_LIVE, k_now, &e), STORE_OK);
    store_entry_free(&e);

    ASSERT_EQ_STATUS(
        store_add(s, "hashbody", k_hash_a, NULL, NULL, 0U, "human", NULL, k_now, &act, &e),
        STORE_OK);
    (void)snprintf(sync_h, sizeof(sync_h), "%s", e.sync_id);
    store_entry_free(&e);
    ASSERT_EQ_STATUS(store_soft_delete_by_id(s, 2, NULL, k_now, &e), STORE_OK);
    store_entry_free(&e);
    ASSERT_EQ_STATUS(
        store_add(s, "hashbody", k_hash_a, NULL, tags, 1U, "tool", NULL, k_now, &act, &e),
        STORE_OK);
    ASSERT_EQ_INT((int)act, (int)STORE_ADD_MERGED);
    ASSERT_STREQ(e.sync_id, sync_h);
    ASSERT_TRUE(e.deleted_at == NULL);
    store_entry_free(&e);
    store_close(s);
    free(db);
}

TEST(store_vv_increment_inserts_missing_device_key)
{
    char *db = make_temp_db_path();
    char err[ERR_BUFSIZE];
    Store *s = NULL;
    Entry e;
    StoreAddAction act = STORE_ADD_CREATED;

    ASSERT_TRUE(db != NULL);
    s = store_open(db, err, sizeof(err));
    ASSERT_TRUE(s != NULL);
    memset(&e, 0, sizeof(e));
    ASSERT_EQ_STATUS(
        store_add(s, "empty-vv", k_hash_a, NULL, NULL, 0U, "human", NULL, k_now, &act, &e),
        STORE_OK);
    store_entry_free(&e);
    free(harness_sqlite_query_line(db, "UPDATE entries SET version_vector='{}' WHERE local_id=1;"));
    ASSERT_EQ_STATUS(store_soft_delete_by_id(s, 1, NULL, k_now, &e), STORE_OK);
    ASSERT_TRUE(e.version_vector != NULL);
    if (e.version_vector != NULL) {
        ASSERT_STR_CONTAINS(e.version_vector, "\":1}");
        ASSERT_TRUE(e.version_vector[0] == '{');
    }
    store_entry_free(&e);

    ASSERT_EQ_STATUS(
        store_add(s, "other-vv", k_hash_b, NULL, NULL, 0U, "human", NULL, k_now, &act, &e),
        STORE_OK);
    store_entry_free(&e);
    free(harness_sqlite_query_line(
        db, "UPDATE entries SET version_vector="
            "'{\"00000000-0000-7000-8000-000000000001\":3}' WHERE local_id=2;"));
    ASSERT_EQ_STATUS(store_soft_delete_by_id(s, 2, NULL, k_now, &e), STORE_OK);
    ASSERT_TRUE(e.version_vector != NULL);
    if (e.version_vector != NULL) {
        ASSERT_STR_CONTAINS(e.version_vector, "00000000-0000-7000-8000-000000000001\":3");
        ASSERT_STR_CONTAINS(e.version_vector, "\":1}");
    }
    store_entry_free(&e);

    ASSERT_EQ_STATUS(
        store_add(s, "bad-vv", k_hash_a, "badvv", NULL, 0U, "human", NULL, k_now, &act, &e),
        STORE_OK);
    store_entry_free(&e);
    free(harness_sqlite_query_line(db, "UPDATE entries SET version_vector='{' WHERE local_id=3;"));
    ASSERT_EQ_STATUS(store_soft_delete_by_id(s, 3, NULL, k_now, &e), STORE_ERR_INTERNAL);
    store_entry_free(&e);
    store_close(s);
    free(db);
}

TEST(store_update_undelete_deleted)
{
    char *db = make_temp_db_path();
    char err[ERR_BUFSIZE];
    Store *s = NULL;
    Entry e;
    StoreAddAction act = STORE_ADD_CREATED;
    long long conflict = 0;
    char sync[80];
    char vv_before[80];

    ASSERT_TRUE(db != NULL);
    s = store_open(db, err, sizeof(err));
    ASSERT_TRUE(s != NULL);
    memset(&e, 0, sizeof(e));
    ASSERT_EQ_STATUS(store_add(s, "gone", k_hash_a, "u", NULL, 0U, "human", NULL, k_now, &act, &e),
                     STORE_OK);
    (void)snprintf(sync, sizeof(sync), "%s", e.sync_id);
    store_entry_free(&e);
    ASSERT_EQ_STATUS(store_soft_delete_by_id(s, 1, NULL, k_now, &e), STORE_OK);
    (void)snprintf(vv_before, sizeof(vv_before), "%s", e.version_vector);
    store_entry_free(&e);

    ASSERT_EQ_STATUS(store_update(s, 1, &(StoreUpdate){.undelete = true}, k_now, &e, &conflict),
                     STORE_ERR_DELETED);
    store_entry_free(&e);
    ASSERT_EQ_STATUS(store_update(s, 1, &(StoreUpdate){.undelete = true, .bin = STORE_BIN_DELETED},
                                  k_now, &e, &conflict),
                     STORE_OK);
    ASSERT_TRUE(e.deleted_at == NULL);
    ASSERT_STREQ(e.sync_id, sync);
    ASSERT_TRUE(e.version_vector != NULL);
    if (e.version_vector != NULL) {
        ASSERT_TRUE(strcmp(e.version_vector, vv_before) != 0);
    }
    store_entry_free(&e);
    ASSERT_EQ_STATUS(store_get(s, 1, STORE_BIN_LIVE, k_now, &e), STORE_OK);
    store_entry_free(&e);
    store_close(s);
    free(db);
}

#ifdef REMEMBER_TEST_HOOKS
TEST(store_sidecar_rename_failure_leaves_no_file)
{
    char *db = make_temp_db_path();
    char err[ERR_BUFSIZE];
    Store *s = NULL;
    char *side = NULL;
    char tmp[160];

    ASSERT_TRUE(db != NULL);
    s = store_open(db, err, sizeof(err));
    ASSERT_TRUE(s != NULL);
    store_close(s);
    side = harness_sidecar_path(db);
    ASSERT_TRUE(side != NULL);
    ASSERT_EQ_INT(remove(side), 0);
    (void)snprintf(tmp, sizeof(tmp), "%s.tmp", side);

    store_test_fail_sidecar_rename(1);
    err[0] = '\0';
    s = store_open(db, err, sizeof(err));
    store_test_fail_sidecar_rename(0);
    ASSERT_TRUE(s == NULL);
    ASSERT_STR_CONTAINS(err, "cannot write device_id sidecar");
    ASSERT_TRUE(access(side, F_OK) != 0);
    ASSERT_TRUE(access(tmp, F_OK) != 0);

    s = store_open(db, err, sizeof(err));
    ASSERT_TRUE(s != NULL);
    store_close(s);
    ASSERT_TRUE(access(side, F_OK) == 0);
    ASSERT_TRUE(access(tmp, F_OK) != 0);
    free(side);
    free(db);
}
#endif

TEST(store_sync_id_is_canonical_matches_v7)
{
    ASSERT_EQ_INT(store_sync_id_is_canonical("018f0000-0000-7000-8000-000000000001"), 1);
    ASSERT_EQ_INT(store_sync_id_is_canonical("018F0000-0000-7000-8000-000000000001"), 0);
    ASSERT_EQ_INT(store_sync_id_is_canonical(NULL), 0);
}

/* Plan 29, X1-12 C: a version came from this device when this device's counter in it is higher
   than in at least one other version, so the device wrote something that version lacks. */
TEST(store_versions_from_device_marks_the_ones_this_device_wrote_more_in)
{
    static const unsigned long long k_one_wins[] = {5ULL, 3ULL};
    static const unsigned long long k_other_wins[] = {3ULL, 5ULL};
    static const unsigned long long k_equal[] = {4ULL, 4ULL};
    static const unsigned long long k_none[] = {0ULL, 0ULL};
    static const unsigned long long k_two_of_three[] = {5ULL, 5ULL, 3ULL};
    static const unsigned long long k_one_of_three[] = {5ULL, 3ULL, 3ULL};
    static const unsigned long long k_last_of_three[] = {3ULL, 3ULL, 7ULL};
    static const unsigned long long k_alone[] = {9ULL};
    bool is_local[3];

    store_versions_from_device(k_one_wins, 2U, is_local);
    ASSERT_TRUE(is_local[0] && !is_local[1]);
    store_versions_from_device(k_other_wins, 2U, is_local);
    ASSERT_TRUE(!is_local[0] && is_local[1]);
    store_versions_from_device(k_equal, 2U, is_local);
    ASSERT_TRUE(!is_local[0] && !is_local[1]);
    store_versions_from_device(k_none, 2U, is_local);
    ASSERT_TRUE(!is_local[0] && !is_local[1]);
    store_versions_from_device(k_two_of_three, 3U, is_local);
    ASSERT_TRUE(is_local[0] && is_local[1] && !is_local[2]);
    store_versions_from_device(k_one_of_three, 3U, is_local);
    ASSERT_TRUE(is_local[0] && !is_local[1] && !is_local[2]);
    store_versions_from_device(k_last_of_three, 3U, is_local);
    ASSERT_TRUE(!is_local[0] && !is_local[1] && is_local[2]);
    /* One version has no other to be compared with. */
    store_versions_from_device(k_alone, 1U, is_local);
    ASSERT_TRUE(!is_local[0]);
}

/* The versions of a conflict that is not there are NOT_FOUND, nothing is left to free, and a store
   that is not there is refused. */
TEST(store_conflict_versions_refuses_a_missing_conflict_and_a_null_store)
{
    char *db = make_temp_db_path();
    char err[256];
    Store *s = store_open(db, err, sizeof(err));
    StoreConflictVersions v = {.items = NULL, .count = 7U, .local = 7U};

    ASSERT_TRUE(s != NULL);
    ASSERT_EQ_STATUS(store_conflict_versions(s, 99, &v), STORE_ERR_NOT_FOUND);
    ASSERT_TRUE(v.items == NULL && v.count == 0U && v.local == 0U);
    ASSERT_EQ_STATUS(store_conflict_versions(NULL, 1, &v), STORE_ERR_INTERNAL);
    store_conflict_versions_free(&v);
    store_conflict_versions_free(NULL);
    store_close(s);
    free(db);
}

void register_store_sync_tests(void)
{
    RUN_TEST(store_open_creates_v6_sidecar_and_device);
    RUN_TEST(store_open_two_dbs_in_one_dir_distinct_sidecars);
    RUN_TEST(store_open_migrates_v3_to_v6_preserves_rows);
    RUN_TEST(store_sync_id_is_canonical_matches_v7);
    RUN_TEST(store_add_mints_v7_sync_id_and_get_by_sync_id);
    RUN_TEST(store_sync_id_stable_across_update);
    RUN_TEST(store_get_does_not_rewrite_sidecar);
    RUN_TEST(store_missing_sidecar_mints_a_new_id);
    RUN_TEST(store_get_any_excludes_deleted);
    RUN_TEST(store_link_unlink_rekey_bump_vv);
    RUN_TEST(store_invalid_sidecar_refuses_open);
    RUN_TEST(store_reopen_keeps_sidecar);
    RUN_TEST(store_bin_matrix_deleted_vs_expired);
    RUN_TEST(store_purge_trash_skips_deleted);
    RUN_TEST(store_empty_sidecar_refuses_open);
    RUN_TEST(store_list_tags_deleted_bin);
    RUN_TEST(store_soft_delete_live_keeps_body_fts_edges);
    RUN_TEST(store_soft_delete_expired_clears_expires);
    RUN_TEST(store_soft_delete_expired_reports_oom_when_the_result_array_fails);
    RUN_TEST(store_soft_delete_expired_with_zero_expired_rows);
    RUN_TEST(store_hard_delete_expired_cascades_fts);
    RUN_TEST(store_hard_delete_needs_no_device_hatch);
    RUN_TEST(store_purge_deleted_and_expired);
    RUN_TEST(store_add_revives_deleted_same_sync_id);
    RUN_TEST(store_vv_increment_inserts_missing_device_key);
    RUN_TEST(store_update_undelete_deleted);
#ifdef REMEMBER_TEST_HOOKS
    RUN_TEST(store_sidecar_rename_failure_leaves_no_file);
#endif
    RUN_TEST(store_versions_from_device_marks_the_ones_this_device_wrote_more_in);
    RUN_TEST(store_conflict_versions_refuses_a_missing_conflict_and_a_null_store);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,readability-identifier-length,android-cloexec-fopen)
