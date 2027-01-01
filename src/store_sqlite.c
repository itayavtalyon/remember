#include "store.h"

#include "events.h"
#include "fileio.h" // IWYU pragma: keep (O_NOFOLLOW on Darwin)
#include "import_read.h"
#include "import_validate.h"
#include "normalize.h"
#include "search_terms.h"
#include "settings.h"
#include "sqlite3.h"

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h> // IWYU pragma: keep (ssize_t; IWYU 0.23 wants it, 0.21 calls it unused)
#include <time.h>
#include <unistd.h>

/* Process-wide SQLite library init. Not _Thread_local: every thread must share one
   sqlite3_initialize. */
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
static pthread_once_t g_sqlite_library_once = PTHREAD_ONCE_INIT;
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
static int g_sqlite_library_init_rc = SQLITE_OK;
#ifdef REMEMBER_TEST_HOOKS
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
static int g_fail_sqlite_library_init = 0;
#endif

static void sqlite_library_init_once(void)
{
    g_sqlite_library_init_rc = sqlite3_initialize();
}

int store_sqlite_library_init(void)
{
#ifdef REMEMBER_TEST_HOOKS
    if (g_fail_sqlite_library_init > 0) {
        return -1;
    }
#endif
    if (pthread_once(&g_sqlite_library_once, sqlite_library_init_once) != 0) {
        return -1;
    }
    if (g_sqlite_library_init_rc != SQLITE_OK) {
        return -1;
    }
    return 0;
}

/* change_seq state of the open write transaction (stamp_change_seq). It sits on
   the connection under k_change_seq_tx (sqlite3_set_clientdata) so helpers that
   take only the sqlite3 handle reach it; begin_write resets it. */
static const char k_change_seq_tx[] = "remember.change_seq_tx";
typedef struct {
    long long base; /* brain_meta.change_seq when this transaction first stamped */
    bool active;
    /* NOLINTNEXTLINE(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers) */
    char pad_[7]; /* explicit tail padding (kept -Wpadded-clean) */
} ChangeSeqTx;

/* A prefix the v5 -> v6 step left out (store_open_warning). */
typedef struct {
    char *value;
    char *kept; /* a duplicate: the folded prefix the brain already keeps; else NULL */
    const char *reason;
} MigrationWarning;

struct Store {
    sqlite3 *db;
    StoreError last; /* last captured SQLite failure (zero when none) */
    char *path;
    char *device_id;
    MigrationWarning *warnings; /* this open's v6 step; nwarnings items */
    SettingsRegistry *registry; /* not owned; NULL is the compiled-in rows */
    size_t nwarnings;
    ChangeSeqTx change_tx;
    StoreEvents ev; /* plan 31: what the write events need; pointers are not owned */
    size_t ev_unsupported;
    char ev_batch_id[STORE_DEVICE_ID_LEN + 1]; /* minted with the first event this command writes */
    bool ev_armed;                             /* the temp tables and triggers exist */
    char ev_pad_[2];
    int brain_schema;    /* the brain's user_version, read at open */
    bool schema_too_new; /* newer schema or min_reader_version: read only */
    /* min_reader_version when it made the brain read only and is printable, else "" */
    char min_reader[STORE_VERSION_TEXT_MAX + 1];
    bool replace_invalid_sidecar; /* device new only: invalid counts as missing */
    /* NOLINTNEXTLINE(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers) */
    char pad_[9];                   /* explicit tail padding (kept -Wpadded-clean) */
    int (*commit_check)(void *ctx); /* StoreOpenOpts.commit_check */
    void *commit_ctx;
};

/* sqlite3_commit_hook: a non-zero return turns the COMMIT into a rollback. */
// cppcheck-suppress constParameterCallback ; sqlite3_commit_hook wants the void * callback
static int commit_hook(void *arg)
{
    const Store *s = (const Store *)arg;

    return s->commit_check(s->commit_ctx);
}

/* Asks commit_check before each commit on db: s->db, or a user.db opened for a write of s. */
static void watch_commits(Store *s, sqlite3 *db)
{
    if (s->commit_check != NULL) {
        (void)sqlite3_commit_hook(db, commit_hook, s);
    }
}

/* Directory mode for the DB parent (rwx for owner only). */
enum { DB_DIR_MODE = 0700 };
/* ISO-8601 UTC timestamp helper: minimum buffer and the ".mmmZ" fraction suffix. */
enum { ISO_TS_MIN_BUFLEN = 25, ISO_FRAC_SUFFIX_LEN = 5 };
enum { NANOS_PER_MS = 1000000 };
/* Initial element capacity for the geometric-growth dynamic arrays below. */
enum { GROW_MIN_CAP = 8 };

/* A (wall-clock now, target expires_at) timestamp pair, named so the two
   const char * arguments cannot be transposed at a call site. */
typedef struct {
    const char *now;
    const char *expires_at;
} EntryTimes;

/* A SQL "col = ?" equality clause: the column name and its bound text value. */
typedef struct {
    const char *col;
    const char *value;
} SqlEq;

/* A neighbor-query spec: the subject row id and which direction(s) to include. */
typedef struct {
    long long subject_id;
    StoreNeighborDir dir;
    char pad_[4]; /* explicit tail padding (kept -Wpadded-clean) */
} NeighborQuery;

/* ---- optional fault injection (coverage / unit tests) --------------------
 * Deliberately mutable process-global counters: the store_test_fail_* setters are
 * the seam that drives OOM/SQLite-error paths from tests. Compiled only under
 * REMEMBER_TEST_HOOKS. */
#ifdef REMEMBER_TEST_HOOKS
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
static int g_fail_alloc_after = -1;
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
static int g_fail_prepare_after = -1;
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
static int g_fail_step_after = -1;
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
static int g_fail_exec_after = -1;

void store_test_fail_alloc_after(int n)
{
    g_fail_alloc_after = n;
}

void store_test_fail_prepare_after(int n)
{
    g_fail_prepare_after = n;
}

void store_test_fail_step_after(int n)
{
    g_fail_step_after = n;
}

void store_test_fail_exec_after(int n)
{
    g_fail_exec_after = n;
}

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
static int g_fail_exec_schema_after = -1;

void store_test_fail_exec_schema_after(int n)
{
    g_fail_exec_schema_after = n;
}

/* Next sidecar rename fails once, after the temp file is written. */
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
static int g_fail_sidecar_rename = 0;

void store_test_fail_sidecar_rename(int n)
{
    g_fail_sidecar_rename = n;
}

void store_test_fail_sqlite_library_init(int n)
{
    g_fail_sqlite_library_init = n;
}

/* Capture libc allocators before macros redirect malloc/calloc/realloc. */
static void *real_malloc(size_t n)
{
    return malloc(n);
}
static void *real_calloc(size_t nm, size_t sz)
{
    return calloc(nm, sz);
}
static void *real_realloc(void *p, size_t n)
{
    return realloc(p, n);
}

static void *hook_malloc(size_t n)
{
    if (g_fail_alloc_after >= 0) {
        if (g_fail_alloc_after == 0) {
            g_fail_alloc_after = -1;
            return NULL;
        }
        g_fail_alloc_after--;
    }
    return real_malloc(n);
}

static void *hook_calloc(size_t nm, size_t sz)
{
    if (g_fail_alloc_after >= 0) {
        if (g_fail_alloc_after == 0) {
            g_fail_alloc_after = -1;
            return NULL;
        }
        g_fail_alloc_after--;
    }
    return real_calloc(nm, sz);
}

static void *hook_realloc(void *p, size_t n)
{
    if (g_fail_alloc_after >= 0) {
        if (g_fail_alloc_after == 0) {
            g_fail_alloc_after = -1;
            return NULL;
        }
        g_fail_alloc_after--;
    }
    return real_realloc(p, n);
}

#define malloc(n) hook_malloc(n)
#define calloc(a, b) hook_calloc((a), (b))
#define realloc(p, n) hook_realloc((p), (n))

static int real_prepare(sqlite3 *db, const char *sql, int nByte, sqlite3_stmt **ppStmt,
                        const char **pzTail)
{
    return sqlite3_prepare_v2(db, sql, nByte, ppStmt, pzTail);
}

static int store_prepare(sqlite3 *db, const char *sql, int nByte, sqlite3_stmt **ppStmt,
                         const char **pzTail)
{
    if (g_fail_prepare_after >= 0) {
        if (g_fail_prepare_after == 0) {
            g_fail_prepare_after = -1;
            return SQLITE_NOMEM;
        }
        g_fail_prepare_after--;
    }
    return real_prepare(db, sql, nByte, ppStmt, pzTail);
}
#define sqlite3_prepare_v2(db, sql, n, pp, pt) store_prepare((db), (sql), (n), (pp), (pt))

static int real_step(sqlite3_stmt *stmt)
{
    return sqlite3_step(stmt);
}

static int store_step(sqlite3_stmt *stmt)
{
    if (g_fail_step_after >= 0) {
        if (g_fail_step_after == 0) {
            g_fail_step_after = -1;
            return SQLITE_ERROR;
        }
        g_fail_step_after--;
    }
    return real_step(stmt);
}
#define sqlite3_step(stmt) store_step(stmt)

static int real_exec(sqlite3 *db, const char *sql, int (*cb)(void *, int, char **, char **),
                     void *arg, char **errmsg)
{
    return sqlite3_exec(db, sql, cb, arg, errmsg);
}

static int store_exec(sqlite3 *db, const char *sql, int (*cb)(void *, int, char **, char **),
                      void *arg, char **errmsg)
{
    if (g_fail_exec_after >= 0) {
        if (g_fail_exec_after == 0) {
            g_fail_exec_after = -1;
            return SQLITE_ERROR;
        }
        g_fail_exec_after--;
    }
    if (g_fail_exec_schema_after >= 0) {
        if (g_fail_exec_schema_after == 0) {
            g_fail_exec_schema_after = -1;
            return SQLITE_SCHEMA;
        }
        g_fail_exec_schema_after--;
    }
    return real_exec(db, sql, cb, arg, errmsg);
}
#define sqlite3_exec(db, sql, cb, arg, errmsg) store_exec((db), (sql), (cb), (arg), (errmsg))
#endif /* REMEMBER_TEST_HOOKS */

/* The reads the open note makes (store_brain_id, store_path_has_brain_id) take the real calls,
   so a fault sweep of a command is not spent on a read of another file. */
#ifdef REMEMBER_TEST_HOOKS
#define note_prepare real_prepare
#define note_step real_step
#else
#define note_prepare sqlite3_prepare_v2
#define note_step sqlite3_step
#endif

/* The v5 shape. Every brain climbs to it and then takes the one v6 step, a
   fresh one included, so a migrated brain is byte-identical to a fresh one.
   The v1/2/3 rebuild (rebuild_entries_notnull) reuses these columns: ALTER ADD
   COLUMN cannot add NOT NULL, hence the rebuild. */
#define K_ENTRIES_V5_COLUMNS                                                                       \
    "  id INTEGER PRIMARY KEY,\n"                                                                  \
    "  key TEXT,\n"                                                                                \
    "  body TEXT NOT NULL,\n"                                                                      \
    "  body_hash TEXT NOT NULL,\n"                                                                 \
    "  source TEXT NOT NULL,\n"                                                                    \
    "  created_at TEXT NOT NULL,\n"                                                                \
    "  updated_at TEXT NOT NULL,\n"                                                                \
    "  expires_at TEXT,\n"                                                                         \
    "  sync_id TEXT NOT NULL,\n"                                                                   \
    "  deleted_at TEXT,\n"                                                                         \
    "  version_vector TEXT NOT NULL\n"
#define K_ENTRIES_V5_INDEXES                                                                       \
    "CREATE UNIQUE INDEX ux_entries_key ON entries(key) WHERE key IS NOT NULL;\n"                  \
    "CREATE UNIQUE INDEX ux_entries_bodyhash ON entries(body_hash) WHERE key IS NULL;\n"           \
    "CREATE UNIQUE INDEX ux_entries_sync_id ON entries(sync_id);\n"

/* FTS column order is key, body, tags (E1.3). Fresh create and v4→v5 share this. */
#define K_FTS_SQL                                                                                  \
    "CREATE VIRTUAL TABLE entries_fts USING fts5(\n"                                               \
    "  key,\n"                                                                                     \
    "  body,\n"                                                                                    \
    "  tags,\n"                                                                                    \
    "  tokenize = 'unicode61 remove_diacritics 2'\n"                                               \
    ");\n"
#define K_TAGS_SQL                                                                                 \
    "CREATE TABLE tags (\n"                                                                        \
    "  id INTEGER PRIMARY KEY,\n"                                                                  \
    "  name TEXT NOT NULL UNIQUE\n"                                                                \
    ");\n"
#define K_ENTRY_TAGS_V5_SQL                                                                        \
    "CREATE TABLE entry_tags (\n"                                                                  \
    "  entry_id INTEGER NOT NULL REFERENCES entries(id) ON DELETE CASCADE,\n"                      \
    "  tag_id INTEGER NOT NULL REFERENCES tags(id) ON DELETE CASCADE,\n"                           \
    "  PRIMARY KEY (entry_id, tag_id)\n"                                                           \
    ");\n"
#define K_CONFLICTS_COLUMNS                                                                        \
    "  id            INTEGER PRIMARY KEY,\n"                                                       \
    "  sync_id       TEXT NOT NULL,\n"                                                             \
    "  reason        TEXT NOT NULL,\n"                                                             \
    "  local_json    TEXT NOT NULL,\n"                                                             \
    "  incoming_json TEXT NOT NULL,\n"                                                             \
    "  created_at    TEXT NOT NULL,\n"                                                             \
    "  origin        TEXT\n"
#define K_CONFLICTS_SQL "CREATE TABLE conflicts (\n" K_CONFLICTS_COLUMNS ");\n"
#define K_BUCKET_PREFIXES_SQL                                                                      \
    "CREATE TABLE bucket_prefixes (\n"                                                             \
    "  prefix TEXT PRIMARY KEY,\n"                                                                 \
    "  added_at TEXT NOT NULL,\n"                                                                  \
    "  removed_at TEXT,\n"                                                                         \
    "  device_id TEXT NOT NULL\n"                                                                  \
    ");\n"
#define K_SETTINGS_SQL                                                                             \
    "CREATE TABLE settings (\n"                                                                    \
    "  name TEXT PRIMARY KEY,\n"                                                                   \
    "  value TEXT NOT NULL,\n"                                                                     \
    "  updated_at TEXT NOT NULL\n"                                                                 \
    ");\n"

/* DDL only; version bump is applied after a successful body (same transaction). */
static const char k_schema_sql[] =
    "CREATE TABLE entries (\n" K_ENTRIES_V5_COLUMNS
    ");\n" K_ENTRIES_V5_INDEXES K_TAGS_SQL K_ENTRY_TAGS_V5_SQL K_FTS_SQL;

/* Applied on v0 create (after k_schema_sql) and on v1/v2 migrate. */
static const char k_links_sql[] =
    "CREATE TABLE entry_links (\n"
    "  from_id    INTEGER NOT NULL REFERENCES entries(id) ON DELETE CASCADE,\n"
    "  to_id      INTEGER NOT NULL REFERENCES entries(id) ON DELETE CASCADE,\n"
    "  kind       TEXT NOT NULL CHECK (kind IN ('related', 'supersedes', 'cites')),\n"
    "  created_at TEXT NOT NULL,\n"
    "  updated_at TEXT NOT NULL,\n"
    "  CHECK (from_id != to_id)\n"
    ");\n"
    "CREATE UNIQUE INDEX entry_links_edge\n"
    "  ON entry_links(from_id, to_id, kind);\n"
    "CREATE INDEX entry_links_to ON entry_links(to_id);\n";

static const char k_sync_sql[] = K_CONFLICTS_SQL K_BUCKET_PREFIXES_SQL K_SETTINGS_SQL;

/* ---- schema v6 (007 §10, 008 §8, 010 §17) ---------------------------------
 * The integer foreign keys (entry_tags, entry_links, entries_fts.rowid) stay on
 * local_id, the old integer id. id is the old sync_id. */
#define K_ENTRIES_V6_SQL                                                                           \
    "CREATE TABLE entries (\n"                                                                     \
    "  local_id INTEGER PRIMARY KEY,\n"                                                            \
    "  id TEXT NOT NULL UNIQUE,\n"                                                                 \
    "  key TEXT,\n"                                                                                \
    "  body TEXT NOT NULL,\n"                                                                      \
    "  body_hash TEXT NOT NULL,\n"                                                                 \
    "  created_by TEXT NOT NULL,\n"                                                                \
    "  updated_by TEXT NOT NULL,\n"                                                                \
    "  created_at TEXT NOT NULL,\n"                                                                \
    "  updated_at TEXT NOT NULL,\n"                                                                \
    "  expires_at TEXT,\n"                                                                         \
    "  deleted_at TEXT,\n"                                                                         \
    "  version_vector TEXT NOT NULL,\n"                                                            \
    "  change_seq INTEGER NOT NULL\n"                                                              \
    ");\n"
#define K_ENTRIES_V6_INDEXES                                                                       \
    "CREATE UNIQUE INDEX ux_entries_key ON entries(key) WHERE key IS NOT NULL;\n"                  \
    "CREATE UNIQUE INDEX ux_entries_bodyhash ON entries(body_hash) WHERE key IS NULL;\n"
#define K_ENTRY_TAGS_V6_SQL                                                                        \
    "CREATE TABLE entry_tags (\n"                                                                  \
    "  entry_id INTEGER NOT NULL REFERENCES entries(local_id) ON DELETE CASCADE,\n"                \
    "  tag_id INTEGER NOT NULL REFERENCES tags(id) ON DELETE CASCADE,\n"                           \
    "  PRIMARY KEY (entry_id, tag_id)\n"                                                           \
    ");\n"
#define K_LINKS_V6_SQL                                                                             \
    "CREATE TABLE entry_links (\n"                                                                 \
    "  id             TEXT NOT NULL UNIQUE,\n"                                                     \
    "  from_id        INTEGER NOT NULL REFERENCES entries(local_id) ON DELETE CASCADE,\n"          \
    "  to_id          INTEGER NOT NULL REFERENCES entries(local_id) ON DELETE CASCADE,\n"          \
    "  kind           TEXT NOT NULL CHECK (kind IN ('related', 'supersedes', 'cites')),\n"         \
    "  created_at     TEXT NOT NULL,\n"                                                            \
    "  updated_at     TEXT NOT NULL,\n"                                                            \
    "  version_vector TEXT NOT NULL,\n"                                                            \
    "  deleted_at     TEXT,\n"                                                                     \
    "  change_seq     INTEGER NOT NULL,\n"                                                         \
    "  CHECK (from_id != to_id)\n"                                                                 \
    ");\n"
#define K_LINKS_V6_INDEXES                                                                         \
    "CREATE UNIQUE INDEX entry_links_edge\n"                                                       \
    "  ON entry_links(from_id, to_id, kind);\n"                                                    \
    "CREATE INDEX entry_links_to ON entry_links(to_id);\n"

/* The source -> actor map (008 §8 step 1): kind copies source, unknown becomes
   human, id is null. The migration maps the old column in SQL. A new write
   binds canonical actor JSON from actor_resolve. */
#define K_ACTOR_OF_SOURCE_COL                                                                      \
    "json_object('kind', CASE source WHEN 'unknown' THEN 'human' ELSE source END, 'id', NULL)"
/* Kind of a stored actor. Migration rows omit a null id; reads canonicalize. */
#define K_CREATED_KIND_COL "created_by ->> '$.kind'"
#define K_UPDATED_KIND_COL "updated_by ->> '$.kind'"
/* The entry SELECT that fill_entry_from_row reads, from entries under alias e. */
#define K_ENTRY_COLS                                                                               \
    "e.local_id, e.key, e.body, e.created_by, e.updated_by, e.created_at, e.updated_at, "          \
    "e.expires_at, e.id, e.deleted_at, e.version_vector"

static StoreStatus actor_resolve(const char *in, char *out, size_t cap);

/* 008 §8 steps 1 to 4, run in this order. Rename the old tables away, then
   CREATE with the v6 DDL, so sqlite_master holds the plain text. A link id is a
   placeholder here; the caller mints one UUID v7 per link before anything
   reads it. */
static const char k_v6_rename_sql[] = "ALTER TABLE entry_links RENAME TO entry_links_v5;\n"
                                      "ALTER TABLE entry_tags RENAME TO entry_tags_v5;\n"
                                      "ALTER TABLE entries RENAME TO entries_v5;\n";
static const char k_v6_create_sql[] = K_ENTRIES_V6_SQL K_ENTRY_TAGS_V6_SQL K_LINKS_V6_SQL;
static const char k_v6_copy_sql[] =
    "INSERT INTO entries(local_id, id, key, body, body_hash, created_by, updated_by, created_at, "
    "updated_at, expires_at, deleted_at, version_vector, change_seq) "
    "SELECT id, sync_id, key, body, body_hash, " K_ACTOR_OF_SOURCE_COL ", " K_ACTOR_OF_SOURCE_COL
    ", created_at, updated_at, expires_at, deleted_at, version_vector, 0 FROM entries_v5;\n"
    "INSERT INTO entry_tags(entry_id, tag_id) SELECT entry_id, tag_id FROM entry_tags_v5;\n"
    "INSERT INTO entry_links(rowid, id, from_id, to_id, kind, created_at, updated_at, "
    "version_vector, deleted_at, change_seq) SELECT rowid, 'v5:' || rowid, from_id, to_id, kind, "
    "created_at, updated_at, '{}', NULL, 0 FROM entry_links_v5;\n"
    "DROP TABLE entry_links_v5;\n"
    "DROP TABLE entry_tags_v5;\n"
    "DROP TABLE entries_v5;\n";
static const char k_v6_index_sql[] = K_ENTRIES_V6_INDEXES K_LINKS_V6_INDEXES;
static const char k_v6_meta_sql[] = "CREATE TABLE brain_meta (\n"
                                    "  brain_id           TEXT NOT NULL,\n"
                                    "  change_seq         INTEGER NOT NULL,\n"
                                    "  min_reader_version TEXT NOT NULL\n"
                                    ");\n"
                                    "CREATE TABLE tombstones (\n"
                                    "  id         TEXT PRIMARY KEY,\n"
                                    "  change_seq INTEGER NOT NULL,\n"
                                    "  purged_at  TEXT NOT NULL\n"
                                    ");\n";
static const char *const k_v6_rebuild_steps[] = {k_v6_rename_sql, k_v6_create_sql, k_v6_copy_sql,
                                                 k_v6_index_sql, k_v6_meta_sql};

/* 007 §10 settings step 1: the ST-4.1 tables under temporary names. */
static const char k_v6_settings_tables_sql[] = "CREATE TABLE settings_v6 (\n"
                                               "  key            TEXT PRIMARY KEY,\n"
                                               "  value          TEXT NOT NULL,\n"
                                               "  updated_by     TEXT NOT NULL,\n"
                                               "  updated_at     TEXT NOT NULL,\n"
                                               "  device_id      TEXT NOT NULL,\n"
                                               "  version_vector TEXT NOT NULL,\n"
                                               "  deleted_at     TEXT,\n"
                                               "  change_seq     INTEGER NOT NULL\n"
                                               ");\n"
                                               "CREATE TABLE settings_history_v6 (\n"
                                               "  key TEXT NOT NULL, old_value TEXT, new_value "
                                               "TEXT, updated_by TEXT NOT NULL, at TEXT NOT NULL\n"
                                               ");\n";

/* 007 §10 settings steps 3 and 4. */
static const char k_v6_settings_swap_sql[] = "DROP TABLE settings;\n"
                                             "DROP TABLE bucket_prefixes;\n"
                                             "ALTER TABLE settings_v6 RENAME TO settings;\n"
                                             "ALTER TABLE settings_history_v6 RENAME TO "
                                             "settings_history;\n";

/* 010 §17 steps 1 and 2. Step 3 binds the migration's now. */
static const char k_v6_outbox_sql[] =
    "CREATE TABLE outbox(event_id TEXT PRIMARY KEY, type TEXT NOT NULL, payload TEXT NOT NULL, "
    "recipients TEXT NOT NULL, created_at TEXT NOT NULL);\n"
    "ALTER TABLE entries ADD COLUMN expired_at TEXT;\n";

/* 006 E12.7 without the 8-item cap (007 §10 step 2, D-01): the live order
   items first, in order, then the other live prefixes by added_at, then
   prefix. An order value that is not a JSON array counts as no order. */
static const char k_e12_effective_sql[] =
    "WITH live AS (SELECT prefix, added_at FROM bucket_prefixes "
    "WHERE removed_at IS NULL OR added_at >= removed_at), "
    "ord AS (SELECT j.value AS prefix, MIN(j.key) AS pos FROM settings s, "
    "json_each(CASE WHEN json_valid(s.value) AND json_type(s.value) = 'array' THEN s.value "
    "ELSE '[]' END) j WHERE s.name = 'bucket_prefix_order' AND j.type = 'text' "
    "GROUP BY j.value) "
    "SELECT l.prefix FROM live l LEFT JOIN ord o ON o.prefix = l.prefix "
    "ORDER BY o.pos IS NULL, o.pos, l.added_at, l.prefix;";

enum { SCHEMA_VERSION = 6, UUID_BYTES = 16, UUID_STR_LEN = STORE_DEVICE_ID_LEN };
/* The v6 step stores this in brain_meta (007 ST-10.2, G-20). */
static const char k_min_reader_version[] = "0.3.0";
/* The newest schema this engine reads and writes, as MAJOR.MINOR.PATCH. It is
   a separate constant from REMEMBER_VERSION: the release number says which
   build this is, this one says which brain format it reads. */
enum { VERSION_PARTS = 3 };
static const long k_reader_version[VERSION_PARTS] = {0, 3, 0};
/* import --from-db accepts 4, 5, and 6 (plan 23). Above that, the open message. */
enum { IMPORT_MIN_USER_VERSION = 4, IMPORT_MAX_USER_VERSION = 6 };
static const char k_newer_database[] = "database is newer than this remember";
static const char k_unsupported_version[] = "unsupported database version";
/* RFC 4122 layout for canonical 8-4-4-4-12 and v7 mint. */
enum {
    UUID_VER_BYTE = 6,
    UUID_VAR_BYTE = 8,
    UUID_HEX_DASH_0 = 4,
    UUID_HEX_DASH_1 = 6,
    UUID_HEX_DASH_2 = 8,
    UUID_HEX_DASH_3 = 10,
    UUID_NIBBLE_SHIFT = 4U,
    UUID_NIBBLE_MASK = 0x0fU,
    UUID_V7_HI = 0x70U,
    UUID_VAR_MASK = 0x3fU,
    UUID_VAR_RFC = 0x80U,
    MS_PER_SEC = 1000ULL,
    UUID_MS_SHIFT_0 = 40U,
    UUID_MS_SHIFT_1 = 32U,
    UUID_MS_SHIFT_2 = 24U,
    UUID_MS_SHIFT_3 = 16U,
    UUID_MS_SHIFT_4 = 8U,
    SIDECAR_LINE_BUF = 64,
    SIDECAR_FILE_MODE = 0600,
    SIDECAR_DIR_MODE = 0700,
    SIDECAR_PATH_PAD = 16,
    SIDECAR_TMP_EXTRA = 7, /* ".XXXXXX" */
    VV_JSON_BUFLEN = 80,
    VV_OUT_MAX = REMEMBER_VV_TEXT_MAX, /* import may merge many foreign device keys */
    VV_JSON_MIN_OUT = 8,               /* shortest compact object we emit: {"d":1} */
    VV_INT_BASE = 10,
    VV_NEEDLE_LEN = UUID_STR_LEN + 4 /* "\"<uuid>\":" */
};

static void set_err(char *err, size_t errlen, const char *msg)
{
    size_t n = 0;

    if (err == NULL || errlen == 0U) {
        return;
    }
    n = strlen(msg);
    if (n >= errlen) {
        n = errlen - 1U;
    }
    memcpy(err, msg, n);
    err[n] = '\0';
}

/* detail is always a library/libc string (never NULL) — see call sites. */
static void set_errf(char *err, size_t errlen, const char *prefix, const char *detail)
{
    if (err == NULL || errlen == 0U) {
        return;
    }
    (void)snprintf(err, errlen, "%s: %s", prefix, detail);
}

/* ---- structured SQLite errors (plan 16 stage 3, E4.7) ----------------------
 * One capture helper reads extended code, message, and errno at the point of
 * failure — before any finalize/rollback can clobber them. The class table is
 * first-match-wins in E4.7 order with D6 (NOMEM, IOERR_NOMEM → database)
 * before the IOERR row. Anything the table misses falls back to its primary
 * code (low byte), so every IOERR_* is io_error; anything else is database. */

/* Primary result code: the low byte of an extended code. */
enum { SQLITE_PRIMARY_CODE_MASK = 0xFF };

/* Only the codes whose class differs from their primary code's row; every
   other code (all BUSY_*, LOCKED_*, READONLY_*, CANTOPEN_*, CORRUPT_*, IOERR_*)
   lands on its primary in classify_extended. */
static const struct {
    int extended;
    StoreErrorClass error_class;
} k_error_classes[] = {
    /* D6: allocation failures are database, never io_error. */
    {SQLITE_NOMEM, STORE_ERROR_DATABASE},
    {SQLITE_IOERR_NOMEM, STORE_ERROR_DATABASE},
    /* A moved read-only database cannot be reopened: cannot_open, not read_only. */
    {SQLITE_READONLY_DBMOVED, STORE_ERROR_CANNOT_OPEN},
    /* A short read means the file ends mid-page: damage, not io_error. */
    {SQLITE_IOERR_SHORT_READ, STORE_ERROR_CORRUPT},
};

static StoreErrorClass classify_extended(int extended)
{
    size_t i = 0U;

    for (i = 0U; i < sizeof(k_error_classes) / sizeof(k_error_classes[0]); i++) {
        if (k_error_classes[i].extended == extended) {
            return k_error_classes[i].error_class;
        }
    }
    /* Primary code: every E4.7 row except the exceptions above. */
    // NOLINTNEXTLINE(hicpp-signed-bitwise)
    switch (extended & SQLITE_PRIMARY_CODE_MASK) {
    case SQLITE_BUSY:
    case SQLITE_LOCKED:
    case SQLITE_PROTOCOL:
        return STORE_ERROR_BUSY;
    case SQLITE_READONLY:
        return STORE_ERROR_READ_ONLY;
    case SQLITE_FULL:
        return STORE_ERROR_DISK_FULL;
    case SQLITE_CANTOPEN:
    case SQLITE_PERM:
        return STORE_ERROR_CANNOT_OPEN;
    case SQLITE_NOTADB:
        return STORE_ERROR_NOT_A_DATABASE;
    case SQLITE_CORRUPT:
        return STORE_ERROR_CORRUPT;
    case SQLITE_IOERR:
    case SQLITE_NOLFS:
        return STORE_ERROR_IO_ERROR;
    default:
        /* SCHEMA on exec is retried (concurrent migration); a prepare/step
           that still sees SCHEMA, NOMEM, MISUSE, and everything the E4.7
           table does not name report database. */
        return STORE_ERROR_DATABASE;
    }
}

/* Extended names E4.8 prints: every code the E4.7 table names, the primaries,
   and the common database fallbacks. Anything else resolves via its primary
   code, then to SQLITE_ERROR. The name sits beside its code, so they cannot
   drift. */
static const struct {
    const char *name;
    int code;
    /* NOLINTNEXTLINE(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers) */
    char pad_[4]; /* explicit tail padding (kept -Wpadded-clean) */
} k_sqlite_names[] = {
    {"SQLITE_OK", SQLITE_OK, {0}},
    {"SQLITE_ERROR", SQLITE_ERROR, {0}},
    {"SQLITE_INTERNAL", SQLITE_INTERNAL, {0}},
    {"SQLITE_PERM", SQLITE_PERM, {0}},
    {"SQLITE_ABORT", SQLITE_ABORT, {0}},
    {"SQLITE_BUSY", SQLITE_BUSY, {0}},
    {"SQLITE_LOCKED", SQLITE_LOCKED, {0}},
    {"SQLITE_NOMEM", SQLITE_NOMEM, {0}},
    {"SQLITE_READONLY", SQLITE_READONLY, {0}},
    {"SQLITE_INTERRUPT", SQLITE_INTERRUPT, {0}},
    {"SQLITE_IOERR", SQLITE_IOERR, {0}},
    {"SQLITE_CORRUPT", SQLITE_CORRUPT, {0}},
    {"SQLITE_NOTFOUND", SQLITE_NOTFOUND, {0}},
    {"SQLITE_FULL", SQLITE_FULL, {0}},
    {"SQLITE_CANTOPEN", SQLITE_CANTOPEN, {0}},
    {"SQLITE_PROTOCOL", SQLITE_PROTOCOL, {0}},
    {"SQLITE_EMPTY", SQLITE_EMPTY, {0}},
    {"SQLITE_SCHEMA", SQLITE_SCHEMA, {0}},
    {"SQLITE_TOOBIG", SQLITE_TOOBIG, {0}},
    {"SQLITE_CONSTRAINT", SQLITE_CONSTRAINT, {0}},
    {"SQLITE_MISMATCH", SQLITE_MISMATCH, {0}},
    {"SQLITE_MISUSE", SQLITE_MISUSE, {0}},
    {"SQLITE_NOLFS", SQLITE_NOLFS, {0}},
    {"SQLITE_AUTH", SQLITE_AUTH, {0}},
    {"SQLITE_FORMAT", SQLITE_FORMAT, {0}},
    {"SQLITE_RANGE", SQLITE_RANGE, {0}},
    {"SQLITE_NOTADB", SQLITE_NOTADB, {0}},
    {"SQLITE_BUSY_RECOVERY", SQLITE_BUSY_RECOVERY, {0}},
    {"SQLITE_BUSY_SNAPSHOT", SQLITE_BUSY_SNAPSHOT, {0}},
    {"SQLITE_BUSY_TIMEOUT", SQLITE_BUSY_TIMEOUT, {0}},
    {"SQLITE_LOCKED_SHAREDCACHE", SQLITE_LOCKED_SHAREDCACHE, {0}},
    {"SQLITE_LOCKED_VTAB", SQLITE_LOCKED_VTAB, {0}},
    {"SQLITE_READONLY_RECOVERY", SQLITE_READONLY_RECOVERY, {0}},
    {"SQLITE_READONLY_CANTLOCK", SQLITE_READONLY_CANTLOCK, {0}},
    {"SQLITE_READONLY_ROLLBACK", SQLITE_READONLY_ROLLBACK, {0}},
    {"SQLITE_READONLY_DBMOVED", SQLITE_READONLY_DBMOVED, {0}},
    {"SQLITE_READONLY_CANTINIT", SQLITE_READONLY_CANTINIT, {0}},
    {"SQLITE_READONLY_DIRECTORY", SQLITE_READONLY_DIRECTORY, {0}},
    {"SQLITE_CANTOPEN_NOTEMPDIR", SQLITE_CANTOPEN_NOTEMPDIR, {0}},
    {"SQLITE_CANTOPEN_ISDIR", SQLITE_CANTOPEN_ISDIR, {0}},
    {"SQLITE_CANTOPEN_FULLPATH", SQLITE_CANTOPEN_FULLPATH, {0}},
    {"SQLITE_CANTOPEN_CONVPATH", SQLITE_CANTOPEN_CONVPATH, {0}},
    {"SQLITE_CANTOPEN_DIRTYWAL", SQLITE_CANTOPEN_DIRTYWAL, {0}},
    {"SQLITE_CANTOPEN_SYMLINK", SQLITE_CANTOPEN_SYMLINK, {0}},
    {"SQLITE_CORRUPT_VTAB", SQLITE_CORRUPT_VTAB, {0}},
    {"SQLITE_CORRUPT_SEQUENCE", SQLITE_CORRUPT_SEQUENCE, {0}},
    {"SQLITE_CORRUPT_INDEX", SQLITE_CORRUPT_INDEX, {0}},
    {"SQLITE_IOERR_READ", SQLITE_IOERR_READ, {0}},
    {"SQLITE_IOERR_SHORT_READ", SQLITE_IOERR_SHORT_READ, {0}},
    {"SQLITE_IOERR_WRITE", SQLITE_IOERR_WRITE, {0}},
    {"SQLITE_IOERR_FSYNC", SQLITE_IOERR_FSYNC, {0}},
    {"SQLITE_IOERR_TRUNCATE", SQLITE_IOERR_TRUNCATE, {0}},
    {"SQLITE_IOERR_FSTAT", SQLITE_IOERR_FSTAT, {0}},
    {"SQLITE_IOERR_UNLOCK", SQLITE_IOERR_UNLOCK, {0}},
    {"SQLITE_IOERR_RDLOCK", SQLITE_IOERR_RDLOCK, {0}},
    {"SQLITE_IOERR_DELETE", SQLITE_IOERR_DELETE, {0}},
    {"SQLITE_IOERR_BLOCKED", SQLITE_IOERR_BLOCKED, {0}},
    {"SQLITE_IOERR_NOMEM", SQLITE_IOERR_NOMEM, {0}},
    {"SQLITE_IOERR_ACCESS", SQLITE_IOERR_ACCESS, {0}},
    {"SQLITE_IOERR_CHECKRESERVEDLOCK", SQLITE_IOERR_CHECKRESERVEDLOCK, {0}},
    {"SQLITE_IOERR_LOCK", SQLITE_IOERR_LOCK, {0}},
    {"SQLITE_IOERR_CLOSE", SQLITE_IOERR_CLOSE, {0}},
    {"SQLITE_IOERR_SHMOPEN", SQLITE_IOERR_SHMOPEN, {0}},
    {"SQLITE_IOERR_SHMSIZE", SQLITE_IOERR_SHMSIZE, {0}},
    {"SQLITE_IOERR_SHMLOCK", SQLITE_IOERR_SHMLOCK, {0}},
    {"SQLITE_IOERR_SHMMAP", SQLITE_IOERR_SHMMAP, {0}},
    {"SQLITE_IOERR_SEEK", SQLITE_IOERR_SEEK, {0}},
    {"SQLITE_IOERR_MMAP", SQLITE_IOERR_MMAP, {0}},
    {"SQLITE_IOERR_GETTEMPPATH", SQLITE_IOERR_GETTEMPPATH, {0}},
    {"SQLITE_IOERR_CONVPATH", SQLITE_IOERR_CONVPATH, {0}},
    {"SQLITE_IOERR_VNODE", SQLITE_IOERR_VNODE, {0}},
    {"SQLITE_IOERR_AUTH", SQLITE_IOERR_AUTH, {0}},
    {"SQLITE_IOERR_DATA", SQLITE_IOERR_DATA, {0}},
    {"SQLITE_IOERR_CORRUPTFS", SQLITE_IOERR_CORRUPTFS, {0}},
};

static const char *extended_name(int extended)
{
    size_t i = 0U;
    size_t count = sizeof(k_sqlite_names) / sizeof(k_sqlite_names[0]);

    for (i = 0U; i < count; i++) {
        if (k_sqlite_names[i].code == extended) {
            return k_sqlite_names[i].name;
        }
    }
    for (i = 0U; i < count; i++) {
        // NOLINTNEXTLINE(hicpp-signed-bitwise)
        if (k_sqlite_names[i].code == (extended & SQLITE_PRIMARY_CODE_MASK)) {
            return k_sqlite_names[i].name;
        }
    }
    return "SQLITE_ERROR";
}

/* EACCES/ENOENT/EISDIR come from sqlite3_system_errno; CANTOPEN_ISDIR (526)
 * names a directory even when the OS gives no errno. Anything else is other. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
static StoreOpenReason derive_reason(int extended, int sys_errno)
{
    if (extended == SQLITE_CANTOPEN_ISDIR) {
        return STORE_REASON_IS_DIRECTORY;
    }
    switch (sys_errno) {
    case EACCES:
        return STORE_REASON_PERMISSION;
    case ENOENT:
        return STORE_REASON_MISSING;
    case EISDIR:
        return STORE_REASON_IS_DIRECTORY;
    default:
        return STORE_REASON_OTHER;
    }
}

/*
 * Snapshot the SQLite failure on db into out. Call immediately after the
 * failing call: any later SQLite call on db (finalize, ROLLBACK, even
 * sqlite3_errmsg for the legacy text) may clobber it. NULL db (open-time OOM)
 * records NOMEM. NULL out captures nothing.
 */
/* Copy an engine message into the fixed field: NULL becomes "", over-long
   messages truncate (unit-tested via store_test_copy_message). */
static void copy_sqlite_message(StoreError *out, const char *msg)
{
    size_t msg_n = 0U;

    if (msg == NULL) {
        msg = "";
    }
    msg_n = strlen(msg);
    if (msg_n >= sizeof(out->sqlite_message)) {
        msg_n = sizeof(out->sqlite_message) - 1U;
    }
    memcpy(out->sqlite_message, msg, msg_n);
    out->sqlite_message[msg_n] = '\0';
}

static void snapshot_sqlite_error(sqlite3 *db, StoreError *out);

/* E4.10: the failing statement touched the search index when its SQL names it. */
static bool sql_names_entries_fts(const char *sql)
{
    if (sql == NULL) {
        return false;
    }
    return strstr(sql, "entries_fts") != NULL;
}

static bool db_stmts_name_entries_fts(sqlite3 *db)
{
    sqlite3_stmt *stmt = NULL;

    if (db == NULL) {
        return false;
    }
    while ((stmt = sqlite3_next_stmt(db, stmt)) != NULL) {
        if (sql_names_entries_fts(sqlite3_sql(stmt))) {
            return true;
        }
    }
    return false;
}

/* E4.10 base tables. The search index is not one of them. Names are fixed, so the
   SQL is fixed too: nothing here is long enough to need a formatted buffer. */
/* tags and entry_tags too (Itay 2026-10-16, amends E4.10): they are memories,
   not index, so damage there must never read as fts_only. */
static const char *const k_base_checks[] = {
    "PRAGMA quick_check(entries);",          "PRAGMA quick_check(tags);",
    "PRAGMA quick_check(entry_tags);",       "PRAGMA quick_check(entry_links);",
    "PRAGMA quick_check(conflicts);",        "PRAGMA quick_check(settings);",
    "PRAGMA quick_check(settings_history);", "PRAGMA quick_check(brain_meta);",
    "PRAGMA quick_check(tombstones);",       "PRAGMA quick_check(outbox);",
};

/* A base-table check that did not return an engine code still reports corrupt. */
static void assign_corrupt(StoreError *out, const char *message)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->error_class = STORE_ERROR_CORRUPT;
    out->sqlite_code = SQLITE_CORRUPT;
    out->sqlite_extended = SQLITE_CORRUPT;
    (void)snprintf(out->sqlite_name, sizeof(out->sqlite_name), "SQLITE_CORRUPT");
    copy_sqlite_message(out, message);
}

/* Keep the engine's code and message. A failed base-table check is corrupt, never fts_only. */
static void record_engine_check_failure(sqlite3 *db, StoreError *fail)
{
    if (fail == NULL) {
        return;
    }
    snapshot_sqlite_error(db, fail);
    fail->error_class = STORE_ERROR_CORRUPT;
    fail->fts_only = false;
}

/* One "ok" row means the table passed. Any other row, or a failed statement, does not.
   fail NULL asks only for the bool; a non-NULL fail receives the corrupt error. */
static int quick_check_table(sqlite3 *db, const char *sql, StoreError *fail)
{
    sqlite3_stmt *stmt = NULL;
    char row_text[STORE_SQLITE_MSG_LEN];
    int rc = 0;

    row_text[0] = '\0';
    rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (rc == SQLITE_OK) {
        rc = sqlite3_step(stmt);
    }
    if (rc == SQLITE_ROW) {
        const char *text = (const char *)sqlite3_column_text(stmt, 0);

        if (text != NULL && strcmp(text, "ok") == 0 && sqlite3_step(stmt) == SQLITE_DONE) {
            (void)sqlite3_finalize(stmt);
            return 0;
        }
        if (text != NULL) {
            (void)snprintf(row_text, sizeof(row_text), "%s", text);
        }
    } else if (rc != SQLITE_DONE) {
        record_engine_check_failure(db, fail);
        (void)sqlite3_finalize(stmt);
        return -1;
    }
    (void)sqlite3_finalize(stmt);
    assign_corrupt(fail, row_text[0] != '\0' ? row_text : "database disk image is malformed");
    return -1;
}

/* 0 when every base table is ok. fail receives the first corrupt error, or NULL to ignore it. */
static int check_base_tables(sqlite3 *db, StoreError *fail)
{
    size_t i = 0;

    for (i = 0; i < sizeof(k_base_checks) / sizeof(k_base_checks[0]); i++) {
        if (quick_check_table(db, k_base_checks[i], fail) != 0) {
            return -1;
        }
    }
    return 0;
}

/* Check passes and the statement touched FTS, or the code is CORRUPT_VTAB. */
static bool fts_only_for(int extended, bool touched, bool base_ok)
{
    if (extended == SQLITE_CORRUPT_VTAB) {
        return true;
    }
    if (!base_ok) {
        touched = false;
    }
    return touched;
}

static void note_corrupt_fts_only(sqlite3 *db, StoreError *out)
{
    bool touched = false;
    bool base_ok = false;

    if (out->error_class != STORE_ERROR_CORRUPT) {
        return;
    }
    touched = db_stmts_name_entries_fts(db);
    base_ok = check_base_tables(db, NULL) == 0;
    out->fts_only = fts_only_for(out->sqlite_extended, touched, base_ok);
}

static void snapshot_sqlite_error(sqlite3 *db, StoreError *out)
{
    const char *name = NULL;

    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (db == NULL) {
        out->error_class = STORE_ERROR_DATABASE;
        out->sqlite_code = SQLITE_NOMEM;
        out->sqlite_extended = SQLITE_NOMEM;
        (void)snprintf(out->sqlite_name, sizeof(out->sqlite_name), "SQLITE_NOMEM");
        (void)snprintf(out->sqlite_message, sizeof(out->sqlite_message), "out of memory");
        return;
    }
    out->sqlite_extended = sqlite3_extended_errcode(db);
    // NOLINTNEXTLINE(hicpp-signed-bitwise)
    out->sqlite_code = out->sqlite_extended & SQLITE_PRIMARY_CODE_MASK;
    out->error_class = classify_extended(out->sqlite_extended);
    name = extended_name(out->sqlite_extended);
    (void)snprintf(out->sqlite_name, sizeof(out->sqlite_name), "%s", name);
    copy_sqlite_message(out, sqlite3_errmsg(db));
    out->sys_errno = sqlite3_system_errno(db);
    if (out->error_class == STORE_ERROR_CANNOT_OPEN) {
        out->reason = derive_reason(out->sqlite_extended, out->sys_errno);
    }
}

static void capture_sqlite_error(sqlite3 *db, StoreError *out)
{
    snapshot_sqlite_error(db, out);
    /* After the snapshot: quick_check is another SQLite call and would clobber it. */
    if (out != NULL && db != NULL) {
        note_corrupt_fts_only(db, out);
    }
}

/* A failure on the import --from-db handle: same capture, flagged so the CLI
   names the source file instead of the brain (Itay 2026-10-15). */
static void capture_source_error(sqlite3 *src, StoreError *out)
{
    capture_sqlite_error(src, out);
    if (out != NULL) {
        out->import_source = true;
    }
}

#ifdef REMEMBER_TEST_HOOKS
/* Read-only probes for the E4.7 mapping table tests (store.h). */
StoreErrorClass store_test_classify_extended(int extended)
{
    return classify_extended(extended);
}

const char *store_test_sqlite_name(int extended)
{
    return extended_name(extended);
}

StoreOpenReason store_test_derive_reason(int extended, int sys_errno)
{
    return derive_reason(extended, sys_errno);
}

void store_test_copy_message(StoreError *out, const char *msg)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    copy_sqlite_message(out, msg);
}

int store_test_defensive(const Store *s)
{
    int enabled = -1;

    if (s == NULL || s->db == NULL) {
        return -1;
    }
    (void)sqlite3_db_config(s->db, SQLITE_DBCONFIG_DEFENSIVE, -1, &enabled);
    return enabled;
}

void store_test_capture_null(StoreError *out)
{
    capture_sqlite_error(NULL, out);
}
#endif /* REMEMBER_TEST_HOOKS */

/* Create every parent of path with mode 0700 (mkdir -p style). */
static int ensure_parent_dirs(const char *path, char *err, size_t errlen)
{
    char buf[REMEMBER_PATH_MAX];
    size_t len = strlen(path);
    size_t i = 0;

    if (len >= sizeof(buf)) {
        set_err(err, errlen, "database path is too long");
        return -1;
    }
    memcpy(buf, path, len + 1U);

    /* Walk components; the final segment is the file itself, so stop before it. */
    for (i = 1; i < len; i++) {
        if (buf[i] != '/') {
            continue;
        }
        buf[i] = '\0';
        if (mkdir(buf, DB_DIR_MODE) != 0) {
            struct stat st;
            if (errno != EEXIST) {
                /* Single-threaded CLI; strerror_r's signature is not portable (XSI vs GNU). */
                // NOLINTNEXTLINE(concurrency-mt-unsafe)
                set_errf(err, errlen, "cannot create database directory", strerror(errno));
                return -1;
            }
            /* EEXIST alone is not enough: the component may be a plain file. */
            if (stat(buf, &st) != 0 || !S_ISDIR(st.st_mode)) {
                set_err(err, errlen, "database path component is not a directory");
                return -1;
            }
        }
        buf[i] = '/';
    }
    return 0;
}

/* E4.15: a concurrent migration can rewrite the schema under us; the failing
   exec reports SQLITE_SCHEMA. Run the same statement once more; a second
   failure surfaces below (classified database by the mapping). Re-running is
   safe: single statements are atomic, and the multi-statement migration
   scripts trip on the first already-applied DDL (loud error, never a
   re-applied data write). */
static int exec_sql(sqlite3 *db, const char *sql, char *err, size_t errlen, StoreError *serr)
{
    int rc = SQLITE_OK;

    rc = sqlite3_exec(db, sql, NULL, NULL, NULL);
    if (rc == SQLITE_SCHEMA) {
        rc = sqlite3_exec(db, sql, NULL, NULL, NULL);
    }
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        return -1;
    }
    return 0;
}

/* Best-effort ROLLBACK; does not overwrite *err (caller's failure message). */
static void rollback_quiet(sqlite3 *db)
{
    (void)sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
}

static int read_user_version(sqlite3 *db, int *out, char *err, size_t errlen, StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    int rc = 0;

    rc = sqlite3_prepare_v2(db, "PRAGMA user_version;", -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        set_errf(err, errlen, "cannot read user_version", sqlite3_errmsg(db));
        return -1;
    }
    rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW) {
        /* Where a non-database file surfaces: "file is not a database". */
        capture_sqlite_error(db, serr);
        set_errf(err, errlen, "cannot read user_version", sqlite3_errmsg(db));
        (void)sqlite3_finalize(stmt);
        return -1;
    }
    *out = sqlite3_column_int(stmt, 0);
    (void)sqlite3_finalize(stmt);
    return 0;
}

static int apply_pragmas(sqlite3 *db, int busy_timeout_ms, char *err, size_t errlen,
                         StoreError *serr);

static const char k_user_db_sql[] = "BEGIN IMMEDIATE;\n"
                                    "CREATE TABLE user_meta (min_reader_version TEXT NOT NULL);\n"
                                    "INSERT INTO user_meta (min_reader_version) VALUES ('0.3.0');\n"
                                    "CREATE TABLE settings (\n"
                                    "  key TEXT PRIMARY KEY,\n"
                                    "  value TEXT NOT NULL,\n"
                                    "  updated_by TEXT NOT NULL,\n"
                                    "  updated_at TEXT NOT NULL\n"
                                    ");\n"
                                    "CREATE TABLE settings_history (\n"
                                    "  key TEXT NOT NULL,\n"
                                    "  old_value TEXT,\n"
                                    "  new_value TEXT,\n"
                                    "  updated_by TEXT NOT NULL,\n"
                                    "  at TEXT NOT NULL\n"
                                    ");\n"
                                    "PRAGMA user_version = 1;\n"
                                    "COMMIT;\n";

/* 16-byte header, including the trailing NUL. */
static const char k_sqlite_header[] = "SQLite format 3";

static bool fd_is_sqlite(int fd)
{
    char hdr[sizeof(k_sqlite_header)];
    ssize_t n = 0;

    n = pread(fd, hdr, sizeof(hdr), 0);
    if (n != (ssize_t)sizeof(hdr)) {
        return false;
    }
    if (memcmp(hdr, k_sqlite_header, sizeof(hdr)) == 0) {
        return true;
    }
    return false;
}

/* Create at 0600. fchmod only an empty file or a SQLite database whose mode
   is not already 0600, so a read-only volume can still open a 0600 file and a
   non-database file is left unchanged. O_NOFOLLOW: a symlink is not followed. */
static int open_user_db_file(const char *path, char *err, size_t errlen)
{
    struct stat st;
    int fd = -1;
    bool adopt = false;

    fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, SIDECAR_FILE_MODE);
    if (fd < 0) {
        set_err(err, errlen, "cannot create user.db");
        return -1;
    }
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        (void)close(fd);
        set_err(err, errlen, "cannot create user.db");
        return -1;
    }
    if (st.st_size == 0 || fd_is_sqlite(fd)) {
        adopt = true;
    }
    if (adopt &&
        (st.st_mode & (unsigned)(S_IRWXU | S_IRWXG | S_IRWXO)) != (unsigned)SIDECAR_FILE_MODE &&
        fchmod(fd, SIDECAR_FILE_MODE) != 0) {
        (void)close(fd);
        set_err(err, errlen, "cannot create user.db");
        return -1;
    }
    if (close(fd) != 0) {
        set_err(err, errlen, "cannot create user.db");
        return -1;
    }
    return 0;
}

/* cppcheck-suppress staticFunction ; public API (store.h); used by tests */
int store_user_db_ensure(const char *path, char *err, size_t errlen)
{
    sqlite3 *db = NULL;
    int version = 0;
    int rc = 0;

    if (path == NULL || path[0] == '\0') {
        set_err(err, errlen, "empty database path");
        return -1;
    }
    if (ensure_parent_dirs(path, err, errlen) != 0) {
        return -1;
    }
    if (open_user_db_file(path, err, errlen) != 0) {
        return -1;
    }
    rc = sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE, NULL);
    if (rc != SQLITE_OK) {
        set_errf(err, errlen, "cannot open database", sqlite3_errmsg(db));
        (void)sqlite3_close(db);
        return -1;
    }
    if (apply_pragmas(db, STORE_DEFAULT_BUSY_TIMEOUT_MS, err, errlen, NULL) != 0 ||
        read_user_version(db, &version, err, errlen, NULL) != 0) {
        (void)sqlite3_close(db);
        return -1;
    }
    if (version < 0) {
        set_err(err, errlen, k_unsupported_version);
        (void)sqlite3_close(db);
        return -1;
    }
    if (version > 1) {
        set_err(err, errlen, k_newer_database);
        (void)sqlite3_close(db);
        return -1;
    }
    if (version == 0 && exec_sql(db, k_user_db_sql, err, errlen, NULL) != 0) {
        (void)sqlite3_close(db);
        return -1;
    }
    (void)sqlite3_close(db);
    return 0;
}

/* Default busy wait when the caller passes no options (plan 16 stage 5 owns
 * the --busy-timeout flag; the store applies the value as given). */

/* "PRAGMA busy_timeout = <int>;" fits with room to spare. */
enum { BUSY_TIMEOUT_SQL_CAP = 64 };

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
/* Defensive mode (Itay 2026-10-16): plain SQL on this connection cannot
   corrupt the file (writable_schema, schema_version writes,
   journal_mode=OFF, writes to virtual-table shadow tables). On for every
   connection; only repair's schema surgery lifts it, briefly. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
static int set_defensive(sqlite3 *db, int enable, char *err, size_t errlen, StoreError *serr)
{
    if (sqlite3_db_config(db, SQLITE_DBCONFIG_DEFENSIVE, enable, (int *)NULL) != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        return -1;
    }
    return 0;
}

static int apply_pragmas(sqlite3 *db, int busy_timeout_ms, char *err, size_t errlen,
                         StoreError *serr)
{
    char timeout_sql[BUSY_TIMEOUT_SQL_CAP];

    if (set_defensive(db, 1, err, errlen, serr) != 0) {
        return -1;
    }
    if (exec_sql(db, "PRAGMA foreign_keys = ON;", err, errlen, serr) != 0) {
        return -1;
    }
    (void)snprintf(timeout_sql, sizeof(timeout_sql), "PRAGMA busy_timeout = %d;", busy_timeout_ms);
    if (exec_sql(db, timeout_sql, err, errlen, serr) != 0) {
        return -1;
    }
    return 0;
}

#ifdef REMEMBER_TEST_CLI
/* decision:json-test-fixed-ids. In the test CLI build only, REMEMBER_TEST_FIXED_IDS=N
   (N >= 1) makes ids count up from N and stops the clock at FIXED_NOW. Release
   builds never define REMEMBER_TEST_CLI, so they ignore the variable. */
static const char FIXED_NOW[] = "2026-01-01T00:00:00.000Z";
#define FIXED_ID_FORMAT "00000000-0000-7000-8000-%012llx"
enum { FIXED_ID_BASE = 10 };
static const unsigned long long FIXED_ID_MAX = 0xffffffffffffULL; /* 12 hex digits */
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) ids minted so far
static unsigned long long g_fixed_minted;

/* The first id of the sequence, or 0 when the variable is unset or not a number
   in [1, FIXED_ID_MAX]. */
static unsigned long long fixed_ids_start(void)
{
    const char *v = NULL;
    char *end = NULL;
    unsigned long long start = 0;

    // NOLINTNEXTLINE(concurrency-mt-unsafe) single-threaded CLI
    v = getenv("REMEMBER_TEST_FIXED_IDS");
    if (v == NULL || v[0] < '1' || v[0] > '9') {
        return 0U;
    }
    /* An overflow returns ULLONG_MAX, which the bound rejects. */
    start = strtoull(v, &end, FIXED_ID_BASE);
    if (*end != '\0' || start > FIXED_ID_MAX) {
        return 0U;
    }
    return start;
}
#endif

/* Canonical lowercase 8-4-4-4-12. Device sidecar and entry sync_id share this. */
/* RFC 4122 v7 packing: shifts and nibble masks are the layout, not business
   constants clang-tidy can usefully name. */
// NOLINTBEGIN(hicpp-signed-bitwise,cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
static int mint_uuid_v7(char out[UUID_STR_LEN + 1])
{
    struct timespec ts;
    unsigned char b[UUID_BYTES];
    static const char hex[] = "0123456789abcdef";
    uint64_t ms = 0;
    int i = 0;
    int o = 0;

    if (out == NULL) {
        return -1;
    }
#ifdef REMEMBER_TEST_CLI
    if (fixed_ids_start() != 0U) {
        (void)snprintf(out, (size_t)UUID_STR_LEN + 1U, FIXED_ID_FORMAT,
                       (fixed_ids_start() + g_fixed_minted++) & FIXED_ID_MAX);
        return 0;
    }
#endif
    if (timespec_get(&ts, TIME_UTC) != TIME_UTC) {
        return -1;
    }
    if (ts.tv_sec < 0) {
        return -1;
    }
    ms = ((uint64_t)ts.tv_sec * MS_PER_SEC) + (uint64_t)(ts.tv_nsec / NANOS_PER_MS);
    sqlite3_randomness((int)sizeof(b), b);
    b[0] = (unsigned char)(ms >> UUID_MS_SHIFT_0);
    b[1] = (unsigned char)(ms >> UUID_MS_SHIFT_1);
    b[2] = (unsigned char)(ms >> UUID_MS_SHIFT_2);
    b[3] = (unsigned char)(ms >> UUID_MS_SHIFT_3);
    b[4] = (unsigned char)(ms >> UUID_MS_SHIFT_4);
    b[5] = (unsigned char)ms;
    b[UUID_VER_BYTE] = (unsigned char)((b[UUID_VER_BYTE] & UUID_NIBBLE_MASK) | UUID_V7_HI);
    b[UUID_VAR_BYTE] = (unsigned char)((b[UUID_VAR_BYTE] & UUID_VAR_MASK) | UUID_VAR_RFC);
    for (i = 0; i < UUID_BYTES; i++) {
        if (i == UUID_HEX_DASH_0 || i == UUID_HEX_DASH_1 || i == UUID_HEX_DASH_2 ||
            i == UUID_HEX_DASH_3) {
            out[o++] = '-';
        }
        out[o++] = hex[b[i] >> UUID_NIBBLE_SHIFT];
        out[o++] = hex[b[i] & UUID_NIBBLE_MASK];
    }
    out[UUID_STR_LEN] = '\0';
    return 0;
}
// NOLINTEND(hicpp-signed-bitwise,cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

/* <brain> + suffix into out. The suffixes are the fixed sidecar names. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
static int brain_side_path(const char *db_path, const char *suffix, char *out, size_t outlen)
{
    int n = 0;

    if (db_path == NULL || out == NULL) {
        return -1;
    }
    n = snprintf(out, outlen, "%s%s", db_path, suffix);
    if (n < 0 || (size_t)n >= outlen) {
        return -1;
    }
    return 0;
}

/* The device id file is <brain>.d/device_id (007 §10 step 1, G-19). */
static const char k_sidecar_suffix[] = ".d/device_id";
/* The v5 location. A v6 open copies it, then deletes it (007 §10). */
static const char k_legacy_sidecar_suffix[] = ".device_id";

static int sidecar_path(const char *db_path, char *out, size_t outlen)
{
    return brain_side_path(db_path, k_sidecar_suffix, out, outlen);
}

/* The v6 device id file and the v5 one it replaces. */
typedef struct {
    char side[REMEMBER_PATH_MAX + SIDECAR_PATH_PAD];
    char legacy[REMEMBER_PATH_MAX + SIDECAR_PATH_PAD];
} SidecarPaths;

static int sidecar_paths(const char *db_path, SidecarPaths *out, char *err, size_t errlen)
{
    if (sidecar_path(db_path, out->side, sizeof(out->side)) != 0 ||
        brain_side_path(db_path, k_legacy_sidecar_suffix, out->legacy, sizeof(out->legacy)) != 0) {
        set_err(err, errlen, "database path is too long");
        return -1;
    }
    return 0;
}

/* 0 = one canonical line, 1 = missing, -1 = invalid or unreadable. */
static int read_sidecar(const char *path, char uuid[UUID_STR_LEN + 1])
{
    FILE *f = NULL;
    char buf[SIDECAR_LINE_BUF];
    size_t n = 0;
    int extra = 0;

    /* macOS fopen has no 'e' (O_CLOEXEC) mode; CLI is short-lived. */
    // NOLINTNEXTLINE(android-cloexec-fopen)
    f = fopen(path, "r");
    if (f == NULL) {
        return (errno == ENOENT) ? 1 : -1;
    }
    if (fgets(buf, (int)sizeof(buf), f) == NULL) {
        (void)fclose(f);
        return -1;
    }
    n = strlen(buf);
    while (n > 0U && (buf[n - 1U] == '\n' || buf[n - 1U] == '\r')) {
        buf[--n] = '\0';
    }
    if (!uuid_v7_is_canonical(buf)) {
        (void)fclose(f);
        return -1;
    }
    /* A second line, even empty, is not the one-line sidecar.
       EOF from a read error is not a proven end of file. */
    extra = fgetc(f);
    if (extra != EOF || ferror(f) != 0) {
        (void)fclose(f);
        return -1;
    }
    (void)fclose(f);
    memcpy(uuid, buf, (size_t)UUID_STR_LEN + 1U);
    return 0;
}

/* Temp name then final path. The test hook fails the rename once. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
static int rename_sidecar_tmp(const char *tmp, const char *path)
{
#ifdef REMEMBER_TEST_HOOKS
    if (g_fail_sidecar_rename > 0) {
        g_fail_sidecar_rename = 0;
        return -1;
    }
#endif
    return rename(tmp, path);
}

/* The folder that holds path, <brain>.d, at mode 0700 (G-19). mkdir follows
   the umask, and a directory that already exists may be looser. Open that
   directory (O_NOFOLLOW | O_DIRECTORY) and fchmod the descriptor: a path
   lstat then chmod is a TOCTOU, and chmod would follow a symlink swapped in
   after the check. Already 0700: skip fchmod so a read-only volume that is
   already right still opens. */
static int ensure_sidecar_dir(const char *path, char *err, size_t errlen)
{
    static const char k_dir_error[] = "cannot create the device id folder";
    char dir[REMEMBER_PATH_MAX + SIDECAR_PATH_PAD];
    char *slash = NULL;
    struct stat st;
    int fd = -1;
    int n = snprintf(dir, sizeof(dir), "%s", path);

    slash = (n > 0 && (size_t)n < sizeof(dir)) ? strrchr(dir, '/') : NULL;
    if (slash == NULL) {
        set_err(err, errlen, k_dir_error);
        return -1;
    }
    *slash = '\0';
    if (mkdir(dir, SIDECAR_DIR_MODE) != 0 && errno != EEXIST) {
        set_err(err, errlen, k_dir_error);
        return -1;
    }
    fd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        set_err(err, errlen, k_dir_error);
        return -1;
    }
    if (fstat(fd, &st) != 0 ||
        ((st.st_mode & (unsigned)(S_IRWXU | S_IRWXG | S_IRWXO)) != (unsigned)SIDECAR_DIR_MODE &&
         fchmod(fd, SIDECAR_DIR_MODE) != 0)) {
        (void)close(fd);
        set_err(err, errlen, k_dir_error);
        return -1;
    }
    (void)close(fd);
    return 0;
}

/* path then uuid: sidecar file vs contents; call sites pass them in that order.
   Writes a temp file and renames it over path so a crash cannot leave a partial
   sidecar. The temp name is unique (mkstemp): the pre-transaction copy of the
   v5 file runs without the write lock, so parallel first opens must not share
   one temp file. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
static int write_sidecar(const char *path, const char *uuid, char *err, size_t errlen)
{
    char tmp[REMEMBER_PATH_MAX + SIDECAR_PATH_PAD + SIDECAR_TMP_EXTRA];
    int fd = -1;
    char line[UUID_STR_LEN + 2];
    ssize_t wrote = 0;
    size_t n = 0;
    int sn = 0;

    if (ensure_sidecar_dir(path, err, errlen) != 0) {
        return -1;
    }
    n = (size_t)snprintf(line, sizeof(line), "%s\n", uuid);
    if (n != (size_t)UUID_STR_LEN + 1U) {
        set_err(err, errlen, "cannot write device_id sidecar");
        return -1;
    }
    sn = snprintf(tmp, sizeof(tmp), "%s.XXXXXX", path);
    if (sn < 0 || (size_t)sn >= sizeof(tmp)) {
        set_err(err, errlen, "cannot write device_id sidecar");
        return -1;
    }
    fd = mkstemp(tmp);
    if (fd < 0) {
        set_err(err, errlen, "cannot write device_id sidecar");
        return -1;
    }
    if (fchmod(fd, SIDECAR_FILE_MODE) != 0) {
        goto cleanup;
    }
    wrote = write(fd, line, n);
    if (wrote < 0 || (size_t)wrote != n) {
        goto cleanup;
    }
    /* Durable before the rename publishes it: an empty sidecar after power loss
       would be "invalid" and never re-minted (E14.4). */
    if (fsync(fd) != 0) {
        goto cleanup;
    }
    {
        int closed = close(fd);

        fd = -1;
        if (closed != 0) {
            goto cleanup;
        }
    }
    if (rename_sidecar_tmp(tmp, path) != 0) {
        goto cleanup;
    }
    return 0;

cleanup:
    if (fd >= 0) {
        (void)close(fd);
    }
    (void)unlink(tmp);
    set_err(err, errlen, "cannot write device_id sidecar");
    return -1;
}

static char *dup_str(const char *s);

static int bind_device_id(Store *s, const char *uuid, char *err, size_t errlen)
{
    s->device_id = dup_str(uuid);
    if (s->device_id == NULL) {
        set_err(err, errlen, "out of memory");
        return -1;
    }
    return 0;
}

/* Sidecar is the only device id. Valid: use it. Missing: mint and write. Invalid:
   fail, unless this handle is a `device new` open (Itay 2026-10-13), which mints over it. */
static int ensure_device_identity(Store *s, char *err, size_t errlen)
{
    char side[REMEMBER_PATH_MAX + SIDECAR_PATH_PAD];
    char file_uuid[UUID_STR_LEN + 1];
    int file_rc = 0;

    if (sidecar_path(s->path, side, sizeof(side)) != 0) {
        set_err(err, errlen, "database path is too long");
        return -1;
    }
    file_rc = read_sidecar(side, file_uuid);
    if (file_rc < 0 && !s->replace_invalid_sidecar) {
        set_err(err, errlen, "invalid device_id sidecar");
        return -1;
    }
    if (file_rc != 0) {
        if (mint_uuid_v7(file_uuid) != 0) {
            set_err(err, errlen, "cannot mint device_id");
            return -1;
        }
        if (write_sidecar(side, file_uuid, err, errlen) != 0) {
            return -1;
        }
    }
    return bind_device_id(s, file_uuid, err, errlen);
}

/* Already-current open. A valid sidecar binds without a lock. Otherwise take the
   write lock migrate also takes, re-read, and mint only if still missing, so
   parallel opens all bind the one id the file keeps (Itay 2026-10-13). */
static int bind_current_identity(Store *s, char *err, size_t errlen)
{
    char side[REMEMBER_PATH_MAX + SIDECAR_PATH_PAD];
    char uuid[UUID_STR_LEN + 1];

    if (sidecar_path(s->path, side, sizeof(side)) == 0 && read_sidecar(side, uuid) == 0) {
        return bind_device_id(s, uuid, err, errlen);
    }
    if (exec_sql(s->db, "BEGIN IMMEDIATE;", err, errlen, &s->last) != 0) {
        return -1;
    }
    if (ensure_device_identity(s, err, errlen) != 0 ||
        exec_sql(s->db, "COMMIT;", err, errlen, &s->last) != 0) {
        rollback_quiet(s->db);
        return -1;
    }
    return 0;
}

const char *store_device_id(const Store *s)
{
    if (s == NULL) {
        return NULL;
    }
    return s->device_id;
}

static void fill_device_previous(char *prev_out, bool *had_prev, int file_rc, const char *previous)
{
    if (file_rc == 0) {
        memcpy(prev_out, previous, (size_t)STORE_DEVICE_ID_LEN + 1U);
        *had_prev = true;
        return;
    }
    prev_out[0] = '\0';
    *had_prev = false;
}

StoreStatus store_device_new(Store *s, char *prev_out, size_t prev_len, bool *had_prev, char *err,
                             size_t errlen)
{
    char side[REMEMBER_PATH_MAX + SIDECAR_PATH_PAD];
    char previous[UUID_STR_LEN + 1];
    char minted[UUID_STR_LEN + 1];
    char *next = NULL;
    int file_rc = 0;

    if (s == NULL || prev_out == NULL || had_prev == NULL ||
        prev_len < (size_t)STORE_DEVICE_ID_LEN + 1U) {
        set_err(err, errlen, "internal error");
        return STORE_ERR_INTERNAL;
    }
    memset(&s->last, 0, sizeof(s->last));
    if (sidecar_path(s->path, side, sizeof(side)) != 0) {
        set_err(err, errlen, "database path is too long");
        return STORE_ERR_INTERNAL;
    }
    if (exec_sql(s->db, "BEGIN IMMEDIATE;", err, errlen, &s->last) != 0) {
        return STORE_ERR_SQLITE;
    }
    /* device new always mints: an invalid file is replaced like a missing one. */
    file_rc = read_sidecar(side, previous);
    if (mint_uuid_v7(minted) != 0) {
        rollback_quiet(s->db);
        set_err(err, errlen, "cannot mint device_id");
        return STORE_ERR_INTERNAL;
    }
    /* Dup before the rename so an allocation failure leaves the old file. */
    next = dup_str(minted);
    if (next == NULL) {
        rollback_quiet(s->db);
        set_err(err, errlen, "out of memory");
        return STORE_ERR_OOM;
    }
    /* The id is a file, which a refused COMMIT can't take back: ask before writing it, and not
       again for the empty transaction. */
    if (s->commit_check != NULL && s->commit_check(s->commit_ctx) != 0) {
        free(next);
        rollback_quiet(s->db);
        set_err(err, errlen, "cancelled");
        return STORE_ERR_SQLITE;
    }
    if (write_sidecar(side, minted, err, errlen) != 0) {
        free(next);
        rollback_quiet(s->db);
        return STORE_ERR_INTERNAL;
    }
    free(s->device_id);
    s->device_id = next;
    (void)sqlite3_commit_hook(s->db, NULL, NULL);
    if (exec_sql(s->db, "COMMIT;", err, errlen, &s->last) != 0) {
        /* The transaction wrote nothing. The sidecar is already the new id. */
        rollback_quiet(s->db);
    }
    watch_commits(s, s->db);
    fill_device_previous(prev_out, had_prev, file_rc, previous);
    return STORE_OK;
}

static int backfill_sync_ids(sqlite3 *db, const char *device_id, char *err, size_t errlen,
                             StoreError *serr)
{
    sqlite3_stmt *sel = NULL;
    sqlite3_stmt *upd = NULL;
    int rc = 0;
    char uuid[UUID_STR_LEN + 1];
    char vv_json[VV_JSON_BUFLEN];

    rc = sqlite3_prepare_v2(db,
                            "SELECT id FROM entries WHERE sync_id IS NULL OR version_vector IS "
                            "NULL;",
                            -1, &sel, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        return -1;
    }
    rc = sqlite3_prepare_v2(
        db, "UPDATE entries SET sync_id = ?1, version_vector = ?2 WHERE id = ?3;", -1, &upd, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(sel);
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        return -1;
    }
    (void)snprintf(vv_json, sizeof(vv_json), "{\"%s\":1}", device_id);
    while ((rc = sqlite3_step(sel)) == SQLITE_ROW) {
        long long id = sqlite3_column_int64(sel, 0);
        if (mint_uuid_v7(uuid) != 0) {
            (void)sqlite3_finalize(sel);
            (void)sqlite3_finalize(upd);
            set_err(err, errlen, "cannot mint sync_id");
            return -1;
        }
        (void)sqlite3_reset(upd);
        (void)sqlite3_bind_text(upd, 1, uuid, -1, SQLITE_TRANSIENT);
        (void)sqlite3_bind_text(upd, 2, vv_json, -1, SQLITE_TRANSIENT);
        (void)sqlite3_bind_int64(upd, 3, id);
        if (sqlite3_step(upd) != SQLITE_DONE) {
            capture_sqlite_error(db, serr);
            (void)sqlite3_finalize(sel);
            (void)sqlite3_finalize(upd);
            set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
            return -1;
        }
    }
    if (rc != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(sel);
        (void)sqlite3_finalize(upd);
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        return -1;
    }
    (void)sqlite3_finalize(sel);
    (void)sqlite3_finalize(upd);
    return 0;
}

static int migrate_v3_to_v4_columns(sqlite3 *db, char *err, size_t errlen, StoreError *serr)
{
    if (exec_sql(db, "ALTER TABLE entries ADD COLUMN sync_id TEXT;", err, errlen, serr) != 0) {
        return -1;
    }
    if (exec_sql(db, "ALTER TABLE entries ADD COLUMN deleted_at TEXT;", err, errlen, serr) != 0) {
        return -1;
    }
    if (exec_sql(db, "ALTER TABLE entries ADD COLUMN version_vector TEXT;", err, errlen, serr) !=
        0) {
        return -1;
    }
    if (exec_sql(db, k_sync_sql, err, errlen, serr) != 0) {
        return -1;
    }
    return 0;
}

static int migrate_body_to_v4(sqlite3 *db, int version, char *err, size_t errlen, StoreError *serr)
{
    if (version == 0) {
        if (exec_sql(db, k_schema_sql, err, errlen, serr) != 0) {
            return -1;
        }
        if (exec_sql(db, k_links_sql, err, errlen, serr) != 0) {
            return -1;
        }
        return exec_sql(db, k_sync_sql, err, errlen, serr);
    }
    if (version == 1) {
        if (exec_sql(db, "ALTER TABLE entries ADD COLUMN expires_at TEXT;", err, errlen, serr) !=
            0) {
            return -1;
        }
        if (exec_sql(db, k_links_sql, err, errlen, serr) != 0) {
            return -1;
        }
        return migrate_v3_to_v4_columns(db, err, errlen, serr);
    }
    if (version == 2) {
        if (exec_sql(db, k_links_sql, err, errlen, serr) != 0) {
            return -1;
        }
        return migrate_v3_to_v4_columns(db, err, errlen, serr);
    }
    if (version == 3) {
        return migrate_v3_to_v4_columns(db, err, errlen, serr);
    }
    return 1;
}

/* Fail fast if the schema left any dangling foreign-key reference (run after a
   rebuild, while foreign_keys is OFF). One returned row = at least one violation. */
static int foreign_keys_ok(sqlite3 *db, char *err, size_t errlen, StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    int rc = 0;

    rc = sqlite3_prepare_v2(db, "PRAGMA foreign_key_check;", -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        return -1;
    }
    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        (void)sqlite3_finalize(stmt);
        set_err(err, errlen, "migration left a dangling reference");
        return -1;
    }
    if (rc != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        (void)sqlite3_finalize(stmt);
        return -1;
    }
    (void)sqlite3_finalize(stmt);
    return 0;
}

/* Rebuild entries so v1/2/3-migrated rows get NOT NULL sync_id/version_vector and
   a single named index per column (parity with a fresh create). Runs with
   foreign_keys OFF so DROP does not cascade entry_links/entry_tags; the caller's
   foreign_keys_ok() verifies afterward. sync_id/version_vector are already
   backfilled, so the NOT NULL copy succeeds. */
static int rebuild_entries_notnull(sqlite3 *db, char *err, size_t errlen, StoreError *serr)
{
    static const char sql[] =
        "CREATE TABLE entries_v4 (\n" K_ENTRIES_V5_COLUMNS ");\n"
        "INSERT INTO entries_v4 SELECT id, key, body, body_hash, source, created_at, updated_at, "
        "expires_at, sync_id, deleted_at, version_vector FROM entries;\n"
        "DROP TABLE entries;\n"
        "ALTER TABLE entries_v4 RENAME TO entries;\n" K_ENTRIES_V5_INDEXES;
    return exec_sql(db, sql, err, errlen, serr);
}

static StoreStatus fts_resync(sqlite3 *db, long long entry_id, StoreError *serr);

/* One integer column as int64. bind NULL means the statement has no parameter.
   sqlite3_column_int wraps past 2^31-1, so a counter uses this. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
static int select_i64(sqlite3 *db, const char *sql, const char *bind, long long *out, char *err,
                      size_t errlen, StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    int rc = 0;

    rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        return -1;
    }
    if (bind != NULL) {
        (void)sqlite3_bind_text(stmt, 1, bind, -1, SQLITE_STATIC);
    }
    rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(stmt);
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        return -1;
    }
    *out = sqlite3_column_int64(stmt, 0);
    (void)sqlite3_finalize(stmt);
    return 0;
}

/* Same column, narrowed to int. Counts fit. A counter calls select_i64. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
static int select_int(sqlite3 *db, const char *sql, const char *bind, int *out, char *err,
                      size_t errlen, StoreError *serr)
{
    long long value = 0;

    if (select_i64(db, sql, bind, &value, err, errlen, serr) != 0) {
        return -1;
    }
    *out = (int)value;
    return 0;
}

/* One text column of the first row into *out (heap), or NULL when there is no
   row or the value is NULL. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
static int select_text(sqlite3 *db, const char *sql, char **out, char *err, size_t errlen,
                       StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    const unsigned char *text = NULL;
    int rc = 0;

    *out = NULL;
    rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        return -1;
    }
    rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        (void)sqlite3_finalize(stmt);
        return -1;
    }
    text = (rc == SQLITE_ROW) ? sqlite3_column_text(stmt, 0) : NULL;
    if (text != NULL) {
        *out = dup_str((const char *)text);
        if (*out == NULL) {
            (void)sqlite3_finalize(stmt);
            set_err(err, errlen, "out of memory");
            return -1;
        }
    }
    (void)sqlite3_finalize(stmt);
    return 0;
}

/* Create with the canonical DDL only when the table is absent, so an existing
   object's sqlite_master text stays identical to a fresh database. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
static int create_table_if_missing(sqlite3 *db, const char *name, const char *sql, char *err,
                                   size_t errlen, StoreError *serr)
{
    int n = 0;

    if (select_int(db, "SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name=?1;", name,
                   &n, err, errlen, serr) != 0) {
        return -1;
    }
    if (n > 0) {
        return 0;
    }
    return exec_sql(db, sql, err, errlen, serr);
}

static int rebuild_conflicts_with_origin(sqlite3 *db, char *err, size_t errlen, StoreError *serr)
{
    /* Rename away, then CREATE with the fresh DDL. Renaming the new table quotes
       its name in sqlite_master and would drift from a fresh database. */
    static const char sql[] =
        "ALTER TABLE conflicts RENAME TO conflicts_v4;\n" K_CONFLICTS_SQL
        "INSERT INTO conflicts(id, sync_id, reason, local_json, incoming_json, created_at, "
        "origin) SELECT id, sync_id, reason, local_json, incoming_json, created_at, NULL FROM "
        "conflicts_v4;\n"
        "DROP TABLE conflicts_v4;\n";
    return exec_sql(db, sql, err, errlen, serr);
}

static int ensure_conflicts_origin(sqlite3 *db, char *err, size_t errlen, StoreError *serr)
{
    int origin = 0;

    if (create_table_if_missing(db, "conflicts", K_CONFLICTS_SQL, err, errlen, serr) != 0) {
        return -1;
    }
    if (select_int(db, "SELECT COUNT(*) FROM pragma_table_info('conflicts') WHERE name='origin';",
                   NULL, &origin, err, errlen, serr) != 0) {
        return -1;
    }
    if (origin > 0) {
        return 0;
    }
    return rebuild_conflicts_with_origin(db, err, errlen, serr);
}

static int repopulate_fts(sqlite3 *db, char *err, size_t errlen, StoreError *serr)
{
    sqlite3_stmt *sel = NULL;
    int rc = 0;

    rc = sqlite3_prepare_v2(db, "SELECT local_id FROM entries;", -1, &sel, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        return -1;
    }
    while ((rc = sqlite3_step(sel)) == SQLITE_ROW) {
        StoreStatus st = fts_resync(db, sqlite3_column_int64(sel, 0), serr);
        if (st != STORE_OK) {
            (void)sqlite3_finalize(sel);
            set_err(err, errlen,
                    (st == STORE_ERR_OOM) ? "out of memory" : "cannot rebuild search index");
            return -1;
        }
    }
    if (rc != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(sel);
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        return -1;
    }
    (void)sqlite3_finalize(sel);
    return 0;
}

/* v5 objects on a database that already has entries, tags, and entry_tags.
   Drop devices last: the row is not copied into the sidecar. */
static int apply_v5_delta(sqlite3 *db, char *err, size_t errlen, StoreError *serr)
{
    /* The search index is rebuilt once, by the v6 step. */
    if (create_table_if_missing(db, "bucket_prefixes", K_BUCKET_PREFIXES_SQL, err, errlen, serr) !=
        0) {
        return -1;
    }
    if (create_table_if_missing(db, "settings", K_SETTINGS_SQL, err, errlen, serr) != 0) {
        return -1;
    }
    if (ensure_conflicts_origin(db, err, errlen, serr) != 0) {
        return -1;
    }
    return exec_sql(db, "DROP TABLE IF EXISTS devices;", err, errlen, serr);
}

/* ---- v5 -> v6 (007 §10) ---------------------------------------------------- */

/* One UUID v7 per link (008 §8 step 2). The rebuild left 'v5:<rowid>'. */
static int mint_link_ids(sqlite3 *db, char *err, size_t errlen, StoreError *serr)
{
    sqlite3_stmt *sel = NULL;
    sqlite3_stmt *upd = NULL;
    char uuid[UUID_STR_LEN + 1];
    int rc = 0;
    int result = -1;

    if (sqlite3_prepare_v2(db, "SELECT rowid FROM entry_links;", -1, &sel, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(db, "UPDATE entry_links SET id = ?1 WHERE rowid = ?2;", -1, &upd,
                           NULL) != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        goto cleanup;
    }
    while ((rc = sqlite3_step(sel)) == SQLITE_ROW) {
        if (mint_uuid_v7(uuid) != 0) {
            set_err(err, errlen, "cannot mint link id");
            goto cleanup;
        }
        (void)sqlite3_reset(upd);
        (void)sqlite3_bind_text(upd, 1, uuid, -1, SQLITE_TRANSIENT);
        (void)sqlite3_bind_int64(upd, 2, sqlite3_column_int64(sel, 0));
        if (sqlite3_step(upd) != SQLITE_DONE) {
            capture_sqlite_error(db, serr);
            set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
            goto cleanup;
        }
    }
    if (rc != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        goto cleanup;
    }
    result = 0;

cleanup:
    (void)sqlite3_finalize(sel);
    (void)sqlite3_finalize(upd);
    return result;
}

/* Run one statement whose ?N are the given texts, in order. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
static int exec_bound(sqlite3 *db, const char *sql, const char *const *binds, int nbinds, char *err,
                      size_t errlen, StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    int i = 0;

    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        return -1;
    }
    for (i = 0; i < nbinds; i++) {
        (void)sqlite3_bind_text(stmt, i + 1, binds[i], -1, SQLITE_STATIC);
    }
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        (void)sqlite3_finalize(stmt);
        return -1;
    }
    (void)sqlite3_finalize(stmt);
    return 0;
}

/* 008 §8 step 3: the one brain_meta row. */
static int insert_brain_meta(sqlite3 *db, char *err, size_t errlen, StoreError *serr)
{
    char brain_id[UUID_STR_LEN + 1];
    const char *binds[2];

    if (mint_uuid_v7(brain_id) != 0) {
        set_err(err, errlen, "cannot mint brain_id");
        return -1;
    }
    binds[0] = brain_id;
    binds[1] = k_min_reader_version;
    return exec_bound(db,
                      "INSERT INTO brain_meta(brain_id, change_seq, min_reader_version) "
                      "VALUES (?1, 0, ?2);",
                      binds, 2, err, errlen, serr);
}

static const char k_prefixes_key[] = "remember.buckets.prefixes";

static void free_open_warnings(Store *s)
{
    size_t i = 0;

    for (i = 0; i < s->nwarnings; i++) {
        free(s->warnings[i].value);
        free(s->warnings[i].kept);
    }
    free(s->warnings);
    s->warnings = NULL;
    s->nwarnings = 0U;
}

/* Keep the prefix that was left out for store_open_warning (007 ST-7.15). kept is the prefix a
   duplicate folds to, or NULL. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
static int add_open_warning(Store *s, const char *prefix, const char *kept, const char *reason)
{
    MigrationWarning *grown = NULL;
    char *value = dup_str(prefix);
    char *kept_copy = kept != NULL ? dup_str(kept) : NULL;

    if (value == NULL || (kept != NULL && kept_copy == NULL)) {
        free(value);
        free(kept_copy);
        return -1;
    }
    grown = (MigrationWarning *)realloc(s->warnings, (s->nwarnings + 1U) * sizeof(*grown));
    if (grown == NULL) {
        free(value);
        free(kept_copy);
        return -1;
    }
    s->warnings = grown;
    s->warnings[s->nwarnings].value = value;
    s->warnings[s->nwarnings].kept = kept_copy;
    s->warnings[s->nwarnings].reason = reason;
    s->nwarnings++;
    return 0;
}

/* A folded prefix in double quotes, as it sits in the JSON array. */
enum { QUOTED_PREFIX_BUF = REMEMBER_BUCKET_PREFIX_BUF + 2 };

/* NULL when prefix is valid and new (quoted then holds "<folded>"), else the
   setting_invalid reason. Valid prefixes hold no '"' or '\\', so the quoted
   form found in the array so far is exactly a folded duplicate. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
static const char *prefix_skip_reason(const char *prefix, const char *json_so_far,
                                      char quoted[QUOTED_PREFIX_BUF])
{
    char folded[REMEMBER_BUCKET_PREFIX_BUF];

    if (bucket_prefix_fold(prefix, folded, sizeof(folded)) != NORM_OK) {
        return "bad_prefix_shape";
    }
    (void)snprintf(quoted, QUOTED_PREFIX_BUF, "\"%s\"", folded);
    if (strstr(json_so_far, quoted) != NULL) {
        return "duplicate_prefix";
    }
    return NULL;
}

/* One effective-list row: append it to the array (*nvalid counts them), or
   keep its warning. */
static int take_prefix(Store *s, FILE *fp, char **json, const char *prefix, size_t *nvalid)
{
    char quoted[QUOTED_PREFIX_BUF];
    const char *reason = NULL;

    if (fflush(fp) != 0) {
        return -1;
    }
    reason = prefix_skip_reason(prefix, *json, quoted);
    if (reason != NULL) {
        /* A duplicate's quoted form is "<folded>": the prefix the brain keeps is inside it. */
        char kept[QUOTED_PREFIX_BUF] = "";

        if (strcmp(reason, "duplicate_prefix") == 0) {
            (void)snprintf(kept, sizeof(kept), "%.*s", (int)strlen(quoted) - 2, quoted + 1);
        }
        return add_open_warning(s, prefix, kept[0] != '\0' ? kept : NULL, reason);
    }
    if (fprintf(fp, "%s%s", *nvalid > 0U ? "," : "", quoted) < 0) {
        return -1;
    }
    (*nvalid)++;
    return 0;
}

/* The E12.7 effective list: valid prefixes become the JSON array in *json;
   each other prefix warns. */
static int collect_prefixes(Store *s, char **json, size_t *nvalid, char *err, size_t errlen)
{
    sqlite3 *db = s->db;
    sqlite3_stmt *sel = NULL;
    FILE *fp = NULL;
    size_t len = 0U;
    int rc = 0;
    int result = -1;

    *json = NULL;
    fp = open_memstream(json, &len);
    if (fp == NULL || fputc('[', fp) == EOF) {
        set_err(err, errlen, "out of memory");
        goto cleanup;
    }
    if (sqlite3_prepare_v2(db, k_e12_effective_sql, -1, &sel, NULL) != SQLITE_OK) {
        capture_sqlite_error(db, &s->last);
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        goto cleanup;
    }
    while ((rc = sqlite3_step(sel)) == SQLITE_ROW) {
        const char *prefix = (const char *)sqlite3_column_text(sel, 0);

        if (take_prefix(s, fp, json, prefix != NULL ? prefix : "", nvalid) != 0) {
            set_err(err, errlen, "out of memory");
            goto cleanup;
        }
    }
    if (rc != SQLITE_DONE) {
        capture_sqlite_error(db, &s->last);
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        goto cleanup;
    }
    if (fputc(']', fp) == EOF) {
        set_err(err, errlen, "out of memory");
        goto cleanup;
    }
    rc = fclose(fp);
    fp = NULL;
    if (rc != 0) {
        set_err(err, errlen, "out of memory");
        goto cleanup;
    }
    result = 0;

cleanup:
    (void)sqlite3_finalize(sel);
    if (fp != NULL) {
        (void)fclose(fp);
    }
    if (result != 0) {
        free(*json);
        *json = NULL;
    }
    return result;
}

/* 007 §10 settings step 2: one remember.buckets.prefixes row, or none. */
static int migrate_prefix_row(Store *s, const char *now, char *err, size_t errlen)
{
    sqlite3 *db = s->db;
    char *json = NULL;
    char *order_at = NULL;
    enum { ROW_BINDS = 5 };
    char vv_json[VV_JSON_BUFLEN];
    const char *binds[ROW_BINDS];
    size_t nvalid = 0U;
    int rows = 0;
    int result = -1;

    if (select_int(db, "SELECT COUNT(*) FROM bucket_prefixes;", NULL, &rows, err, errlen,
                   &s->last) != 0) {
        return -1;
    }
    if (rows == 0) {
        return 0; /* ST-10.1 */
    }
    if (collect_prefixes(s, &json, &nvalid, err, errlen) != 0) {
        return -1;
    }
    /* Every live prefix warned (this open's step owns every warning). */
    if (s->nwarnings > 0U && nvalid == 0U) {
        free(json);
        return 0; /* every prefix failed: no row */
    }
    if (select_text(db, "SELECT updated_at FROM settings WHERE name = 'bucket_prefix_order';",
                    &order_at, err, errlen, &s->last) != 0) {
        goto cleanup;
    }
    (void)snprintf(vv_json, sizeof(vv_json), "{\"%s\":1}", s->device_id);
    binds[0] = k_prefixes_key;
    binds[1] = json;
    binds[2] = order_at != NULL ? order_at : now;
    binds[3] = s->device_id;
    binds[4] = vv_json;
    if (exec_bound(db,
                   "INSERT INTO settings_v6(key, value, updated_by, updated_at, device_id, "
                   "version_vector, deleted_at, change_seq) VALUES (?1, ?2, "
                   "'{\"kind\":\"human\",\"id\":null}', ?3, ?4, ?5, NULL, 1);",
                   binds, ROW_BINDS, err, errlen, &s->last) != 0 ||
        exec_sql(db, "UPDATE brain_meta SET change_seq = 1;", err, errlen, &s->last) != 0) {
        goto cleanup;
    }
    result = 0;

cleanup:
    free(json);
    free(order_at);
    return result;
}

/* PRAGMA integrity_check answers one row, "ok", when the file is sound. */
static int integrity_ok(sqlite3 *db, char *err, size_t errlen, StoreError *serr)
{
    char *answer = NULL;

    if (select_text(db, "PRAGMA integrity_check;", &answer, err, errlen, serr) != 0) {
        return -1;
    }
    if (answer != NULL && strcmp(answer, "ok") == 0) {
        free(answer);
        return 0;
    }
    free(answer);
    set_err(err, errlen, "migration failed the integrity check");
    return -1;
}

/* Inside the caller's transaction, on a v5-shaped brain with a bound device id:
   the 008 rebuild, the settings steps, the 010 steps, then both checks. The
   caller sets user_version only after this returns 0. The search index is
   derived, so it is rebuilt from the rows for every source: an old index (a
   v1..v4 shape, or a damaged v5 one) never fails the integrity check. */
static int migrate_v5_to_v6(Store *s, char *err, size_t errlen)
{
    sqlite3 *db = s->db;
    StoreError *serr = &s->last;
    char now[ISO_TS_MIN_BUFLEN];
    const char *binds[1];
    size_t i = 0;

    if (utc_now(now, sizeof(now)) != 0) {
        set_err(err, errlen, "cannot read the clock");
        return -1;
    }
    for (i = 0; i < sizeof(k_v6_rebuild_steps) / sizeof(k_v6_rebuild_steps[0]); i++) {
        if (exec_sql(db, k_v6_rebuild_steps[i], err, errlen, serr) != 0) {
            return -1;
        }
    }
    if (mint_link_ids(db, err, errlen, serr) != 0 ||
        insert_brain_meta(db, err, errlen, serr) != 0) {
        return -1;
    }
    if (exec_sql(db, "DROP TABLE IF EXISTS entries_fts;", err, errlen, serr) != 0 ||
        exec_sql(db, K_FTS_SQL, err, errlen, serr) != 0 ||
        repopulate_fts(db, err, errlen, serr) != 0) {
        return -1;
    }
    if (exec_sql(db, k_v6_settings_tables_sql, err, errlen, serr) != 0 ||
        migrate_prefix_row(s, now, err, errlen) != 0 ||
        exec_sql(db, k_v6_settings_swap_sql, err, errlen, serr) != 0) {
        return -1;
    }
    binds[0] = now;
    if (exec_sql(db, k_v6_outbox_sql, err, errlen, serr) != 0 ||
        exec_bound(db,
                   "UPDATE entries SET expired_at = expires_at WHERE deleted_at IS NULL AND "
                   "expires_at <= ?1;",
                   binds, 1, err, errlen, serr) != 0) {
        return -1;
    }
    if (foreign_keys_ok(db, err, errlen, serr) != 0) {
        return -1;
    }
    return integrity_ok(db, err, errlen, serr);
}

/* v0 creates the v5 DDL directly. v1/v2/v3 still climb through the v4 column rebuild. */
static int migrate_legacy(Store *s, int version, char *err, size_t errlen)
{
    sqlite3 *db = s->db;
    StoreError *serr = &s->last;

    if (migrate_body_to_v4(db, version, err, errlen, serr) != 0) {
        return -1;
    }
    if (ensure_device_identity(s, err, errlen) != 0) {
        return -1;
    }
    if (backfill_sync_ids(db, s->device_id, err, errlen, serr) != 0) {
        return -1;
    }
    /* v0 is already NOT NULL from k_schema_sql; only migrated rows rebuild. */
    if (version != 0 && rebuild_entries_notnull(db, err, errlen, serr) != 0) {
        return -1;
    }
    return foreign_keys_ok(db, err, errlen, serr);
}

/*
 * Create or migrate to schema 6 in one write transaction: climb to the v5
 * shape, then the one v6 step, then user_version = 6 (007 §10 step 2). Assumes
 * foreign_keys is OFF (ensure_schema toggles it) so the rebuilds' DROPs do not
 * cascade. Returns 0 = created/migrated + committed (identity bound), 1 = a
 * concurrent remember already migrated, to this schema or a newer one (caller
 * binds identity and reads brain_schema), -1 = failure.
 * Device id comes from the sidecar, never from a devices row.
 */
static int migrate_to_current(Store *s, char *err, size_t errlen)
{
    sqlite3 *db = s->db;
    StoreError *serr = &s->last;
    int version = 0;

    if (exec_sql(db, "BEGIN IMMEDIATE;", err, errlen, serr) != 0) {
        return -1;
    }
    if (read_user_version(db, &version, err, errlen, serr) != 0) {
        goto cleanup_fail;
    }
    if (version >= SCHEMA_VERSION) {
        rollback_quiet(db);
        s->brain_schema = version;
        return 1;
    }
    /* Another writer committed an illegal version before BEGIN IMMEDIATE.
       Same refusal as the outer gate. */
    if (version < 0) {
        rollback_quiet(db);
        set_err(err, errlen, k_unsupported_version);
        return -1;
    }
    if (version <= 3) {
        if (migrate_legacy(s, version, err, errlen) != 0) {
            goto cleanup_fail;
        }
    }
    if (version <= 4 && apply_v5_delta(db, err, errlen, serr) != 0) {
        goto cleanup_fail;
    }
    if (s->device_id == NULL && ensure_device_identity(s, err, errlen) != 0) {
        goto cleanup_fail;
    }
    if (migrate_v5_to_v6(s, err, errlen) != 0) {
        goto cleanup_fail;
    }
    if (exec_sql(db, "PRAGMA user_version = 6;", err, errlen, serr) != 0) {
        goto cleanup_fail;
    }
    if (exec_sql(db, "COMMIT;", err, errlen, serr) != 0) {
        goto cleanup_fail;
    }
    return 0;

cleanup_fail:
    rollback_quiet(db);
    return -1;
}

/*
 * 007 §10 step 1 (and step 4 on a v6 open): when <brain>.d/device_id is
 * missing, copy a valid <brain>.device_id into it, through the same temp file
 * and rename. The old file stays. A missing old file copies nothing. An
 * invalid old file is the open's error, like an invalid sidecar, unless this
 * is a `device new` open, which mints over it.
 */
static int copy_legacy_sidecar(const Store *s, char *err, size_t errlen)
{
    SidecarPaths paths;
    char uuid[UUID_STR_LEN + 1];
    int legacy_rc = 0;

    if (sidecar_paths(s->path, &paths, err, errlen) != 0) {
        return -1;
    }
    if (read_sidecar(paths.side, uuid) != 1) {
        return 0; /* already there (valid or not); the read below reports it */
    }
    legacy_rc = read_sidecar(paths.legacy, uuid);
    if (legacy_rc == 1 || (legacy_rc < 0 && s->replace_invalid_sidecar)) {
        return 0;
    }
    if (legacy_rc < 0) {
        set_err(err, errlen, "invalid device_id sidecar");
        return -1;
    }
    return write_sidecar(paths.side, uuid, err, errlen);
}

/* 007 §10 step 3: once <brain>.d/device_id holds a valid id, the old file
   goes. A failed unlink leaves it for the next open to retry. */
static void delete_legacy_sidecar(const Store *s)
{
    SidecarPaths paths;
    char uuid[UUID_STR_LEN + 1];

    if (sidecar_paths(s->path, &paths, NULL, 0U) == 0 && read_sidecar(paths.side, uuid) == 0) {
        (void)unlink(paths.legacy);
    }
}

/* MAJOR.MINOR.PATCH as three non-negative integers. -1 when s is not that. */
static int parse_version(const char *s, long parts[VERSION_PARTS])
{
    enum { VERSION_BASE = 10 };
    const char *p = s;
    int i = 0;

    for (i = 0; i < VERSION_PARTS; i++) {
        char *end = NULL;

        if (*p < '0' || *p > '9') {
            return -1;
        }
        errno = 0;
        parts[i] = strtol(p, &end, VERSION_BASE);
        if (errno != 0 || *end != (i < VERSION_PARTS - 1 ? '.' : '\0')) {
            return -1;
        }
        p = end + 1;
    }
    return 0;
}

/* A min_reader_version that may be printed: MAJOR.MINOR.PATCH of at most
   STORE_VERSION_TEXT_MAX bytes. Anything else is brain bytes of unknown form. */
static bool version_is_printable(const char *v)
{
    long parts[VERSION_PARTS] = {0, 0, 0};

    if (v == NULL || strlen(v) > (size_t)STORE_VERSION_TEXT_MAX) {
        return false;
    }
    return parse_version(v, parts) == 0;
}

/* True when the brain asks for a newer reader than this engine. A value this
   engine cannot parse counts as newer: it cannot promise to understand it. */
static bool reader_too_old(const char *min_reader_version)
{
    long need[VERSION_PARTS] = {0, 0, 0};
    int i = 0;

    if (min_reader_version == NULL || parse_version(min_reader_version, need) != 0) {
        return true;
    }
    for (i = 0; i < VERSION_PARTS; i++) {
        if (need[i] != k_reader_version[i]) {
            return need[i] > k_reader_version[i];
        }
    }
    return false;
}

/* The v6 open's device id: one read when <brain>.d/device_id is valid (then a
   best-effort retry of step 3's delete); otherwise step 4 finishes a copy a
   crash left half done, then binds or mints under the write lock. */
static int bind_v6_identity(Store *s, char *err, size_t errlen)
{
    SidecarPaths paths;
    char uuid[UUID_STR_LEN + 1];

    if (sidecar_paths(s->path, &paths, err, errlen) != 0) {
        return -1;
    }
    /* Every v6 open, not only the open that creates the file. */
    if (ensure_sidecar_dir(paths.side, err, errlen) != 0) {
        return -1;
    }
    if (read_sidecar(paths.side, uuid) == 0) {
        (void)unlink(paths.legacy);
        return bind_device_id(s, uuid, err, errlen);
    }
    if (copy_legacy_sidecar(s, err, errlen) != 0 || bind_current_identity(s, err, errlen) != 0) {
        return -1;
    }
    delete_legacy_sidecar(s);
    return 0;
}

/* An engine older than min_reader_version opens the brain read only: every
   brain write then fails with schema_too_new (begin_write). A newer
   schema_version is the same, set in ensure_schema (plan 27b). */
static int check_reader_version(Store *s, char *err, size_t errlen)
{
    char *need = NULL;

    /* select_text stops at a NUL byte, so a value with one reads as NULL (newer)
       rather than as its prefix: "0.2.0" NUL "x" is not a version. */
    if (select_text(s->db,
                    "SELECT CASE WHEN instr(CAST(min_reader_version AS BLOB), X'00') = 0 "
                    "THEN min_reader_version END FROM brain_meta;",
                    &need, err, errlen, &s->last) != 0) {
        return -1;
    }
    s->schema_too_new = reader_too_old(need);
    if (s->schema_too_new && version_is_printable(need)) {
        (void)snprintf(s->min_reader, sizeof(s->min_reader), "%s", need);
    }
    free(need);
    return 0;
}

/* ---- memory events: the temp tables and triggers (plan 31) ------------------------------
 * A write that changes memories may need an event for each. The first time a write touches a
 * memory (its row, its tags or a link of it), a temp trigger keeps the memory as it was: its row
 * in ev_touch, its tags in ev_btags, its live links in ev_blinks. A row inserted by the write is
 * in ev_touch with had_before 0. events_flush reads them just before COMMIT. They exist only on
 * a connection that has at least one enabled action (store_set_events), and they roll back with
 * the write. begin_write empties them. */
#define EV_TOUCH(X)                                                                                \
    "INSERT INTO temp.ev_btags(local_id, name) SELECT " X ", t.name FROM main.entry_tags et "      \
    "JOIN main.tags t ON t.id = et.tag_id WHERE et.entry_id = " X                                  \
    " AND NOT EXISTS (SELECT 1 FROM temp.ev_touch WHERE local_id = " X ");"                        \
    "INSERT INTO temp.ev_blinks(local_id, kind, dir, other) SELECT " X ", l.kind, "                \
    "CASE WHEN l.kind = 'related' THEN 'both' WHEN l.from_id = " X                                 \
    " THEN 'outgoing' ELSE 'incoming' END, CASE WHEN l.from_id = " X                               \
    " THEN l.to_id ELSE l.from_id END FROM main.entry_links l WHERE (l.from_id = " X               \
    " OR l.to_id = " X ") AND l.deleted_at IS NULL "                                               \
    "AND NOT EXISTS (SELECT 1 FROM temp.ev_touch WHERE local_id = " X ");"                         \
    "INSERT OR IGNORE INTO temp.ev_touch(local_id, had_before, id, key, body, created_by, "        \
    "updated_by, created_at, updated_at, expires_at, deleted_at, version_vector, change_seq) "     \
    "SELECT local_id, 1, id, key, body, created_by, updated_by, created_at, updated_at, "          \
    "expires_at, deleted_at, version_vector, change_seq FROM main.entries WHERE local_id = " X ";"

/* One statement each: a string literal past 4095 bytes is not portable C. temp_store is already
   MEMORY (store_open_opts sets it with the expiry trigger): changing it would delete every temp
   object, that trigger too. */
static const char *const k_ev_arm_sql[] = {
    "CREATE TEMP TABLE IF NOT EXISTS ev_touch(local_id INTEGER PRIMARY KEY, had_before INTEGER "
    "NOT NULL, id TEXT, key TEXT, body TEXT, created_by TEXT, updated_by TEXT, created_at TEXT, "
    "updated_at TEXT, expires_at TEXT, deleted_at TEXT, version_vector TEXT, change_seq INTEGER);",
    "CREATE TEMP TABLE IF NOT EXISTS ev_btags(local_id INTEGER NOT NULL, name TEXT NOT NULL);",
    "CREATE TEMP TABLE IF NOT EXISTS ev_blinks(local_id INTEGER NOT NULL, kind TEXT NOT NULL, "
    "dir TEXT NOT NULL, other INTEGER NOT NULL);",
    /* events_flush reads both by memory: without these a whole-bin purge is quadratic. */
    "CREATE INDEX IF NOT EXISTS temp.ev_btags_by_memory ON ev_btags(local_id);",
    "CREATE INDEX IF NOT EXISTS temp.ev_blinks_by_memory ON ev_blinks(local_id);",
    "CREATE TEMP TRIGGER IF NOT EXISTS ev_e_ins AFTER INSERT ON main.entries BEGIN "
    "INSERT OR IGNORE INTO temp.ev_touch(local_id, had_before) VALUES (NEW.local_id, 0); END;",
    "CREATE TEMP TRIGGER IF NOT EXISTS ev_e_upd BEFORE UPDATE ON main.entries BEGIN " EV_TOUCH(
        "OLD.local_id") "END;",
    "CREATE TEMP TRIGGER IF NOT EXISTS ev_e_del BEFORE DELETE ON main.entries BEGIN " EV_TOUCH(
        "OLD.local_id") "END;",
    "CREATE TEMP TRIGGER IF NOT EXISTS ev_t_ins BEFORE INSERT ON main.entry_tags BEGIN " EV_TOUCH(
        "NEW.entry_id") "END;",
    "CREATE TEMP TRIGGER IF NOT EXISTS ev_t_del BEFORE DELETE ON main.entry_tags BEGIN " EV_TOUCH(
        "OLD.entry_id") "END;",
    "CREATE TEMP TRIGGER IF NOT EXISTS ev_l_ins BEFORE INSERT ON main.entry_links BEGIN " EV_TOUCH(
        "NEW.from_id") EV_TOUCH("NEW.to_id") "END;",
    "CREATE TEMP TRIGGER IF NOT EXISTS ev_l_upd BEFORE UPDATE ON main.entry_links BEGIN " EV_TOUCH(
        "OLD.from_id") EV_TOUCH("OLD.to_id") "END;",
    "CREATE TEMP TRIGGER IF NOT EXISTS ev_l_del BEFORE DELETE ON main.entry_links BEGIN " EV_TOUCH(
        "OLD.from_id") EV_TOUCH("OLD.to_id") "END;",
};

/* expired_at marks a row the sweep has seen due. A write that moves expires_at later, clears it
   or sets one where there was none, or that restores the row from Deleted, starts the row's
   expiry over, so the marker goes in the same write (log 010 H-1.6). One temp trigger, so every
   writer of those columns (update, add that revives, restore, import, a later sync apply) gets
   it and none can forget it. A write that moves expires_at earlier keeps the marker: the row
   was already due. The update below sets only expired_at, so it does not fire the trigger. The
   pragma comes first and only here: SQLite deletes every temp object when temp_store changes. */
static const char k_expiry_clear_sql[] =
    "PRAGMA temp_store = MEMORY;"
    "CREATE TEMP TRIGGER IF NOT EXISTS ex_clear AFTER UPDATE OF expires_at, deleted_at ON "
    "main.entries WHEN OLD.expired_at IS NOT NULL AND ((NEW.expires_at IS NOT OLD.expires_at AND "
    "(NEW.expires_at IS NULL OR OLD.expires_at IS NULL OR NEW.expires_at > OLD.expires_at)) OR "
    "(OLD.deleted_at IS NOT NULL AND NEW.deleted_at IS NULL)) BEGIN UPDATE main.entries SET "
    "expired_at = NULL WHERE local_id = NEW.local_id; END;";

static const char k_ev_reset_sql[] =
    "DELETE FROM temp.ev_touch; DELETE FROM temp.ev_btags; DELETE FROM temp.ev_blinks;";

/* The one COMMIT of a write that changes memories: the events go in first, in the same
   transaction. 0, or -1 with s->last set when SQLite failed. */
static int commit_write(Store *s);

/* Every brain write starts here: refuse on a newer brain (007 ST-10.2), clear
   the last error, take the write lock, and start a fresh change_seq base.
   Repair, which checks the base tables before it locks, reads schema_too_new
   itself. */
static StoreStatus begin_write(Store *s)
{
    char err_unused[1];

    if (s->schema_too_new) {
        return STORE_ERR_SCHEMA_TOO_NEW;
    }
    memset(&s->last, 0, sizeof(s->last));
    if (exec_sql(s->db, "BEGIN IMMEDIATE;", err_unused, 0U, &s->last) != 0) {
        return STORE_ERR_SQLITE;
    }
    s->change_tx.active = false;
    if (s->ev_armed && exec_sql(s->db, k_ev_reset_sql, err_unused, 0U, &s->last) != 0) {
        rollback_quiet(s->db);
        return STORE_ERR_SQLITE;
    }
    return STORE_OK;
}

/* JE-3.9: a new brain_id only. change_seq, version vectors, and memories stay.
   begin_write refuses a newer brain before the UPDATE. id NULL mints one. */
static StoreStatus replace_brain_id(Store *s, const char *id, StoreBrainId *out)
{
    char previous[STORE_DEVICE_ID_LEN + 1];
    char minted[STORE_DEVICE_ID_LEN + 1];
    char *stored = NULL;
    const char *binds[1];
    char err_unused[1];
    StoreStatus st = STORE_OK;

    st = begin_write(s);
    if (st != STORE_OK) {
        return st;
    }
    if (select_text(s->db, "SELECT brain_id FROM brain_meta;", &stored, err_unused, 0U, &s->last) !=
        0) {
        rollback_quiet(s->db);
        return STORE_ERR_SQLITE;
    }
    if (stored == NULL || !uuid_v7_is_canonical(stored)) {
        free(stored);
        rollback_quiet(s->db);
        return STORE_ERR_INTERNAL;
    }
    memcpy(previous, stored, sizeof(previous));
    free(stored);
    if (id != NULL) {
        memcpy(minted, id, sizeof(minted)); /* canonical: 36 bytes and the NUL */
    } else if (mint_uuid_v7(minted) != 0) {
        rollback_quiet(s->db);
        return STORE_ERR_INTERNAL;
    }
    binds[0] = minted;
    if (exec_bound(s->db, "UPDATE brain_meta SET brain_id = ?1;", binds, 1, err_unused, 0U,
                   &s->last) != 0) {
        rollback_quiet(s->db);
        return STORE_ERR_SQLITE;
    }
    if (sqlite3_changes(s->db) != 1) {
        rollback_quiet(s->db);
        return STORE_ERR_INTERNAL;
    }
    if (exec_sql(s->db, "COMMIT;", err_unused, 0U, &s->last) != 0) {
        rollback_quiet(s->db);
        return STORE_ERR_SQLITE;
    }
    memcpy(out->id, minted, sizeof(out->id));
    memcpy(out->previous, previous, sizeof(out->previous));
    return STORE_OK;
}

StoreStatus store_brain_new_id(Store *s, StoreBrainId *out)
{
    if (s == NULL || out == NULL) {
        return STORE_ERR_INTERNAL;
    }
    return replace_brain_id(s, NULL, out);
}

/* The id of a copy that brains.json named (plan 26): the same write as new-id. */
StoreStatus store_brain_set_id(Store *s, const char *brain_id)
{
    StoreBrainId unused;

    if (s == NULL || !uuid_v7_is_canonical(brain_id)) {
        return STORE_ERR_INTERNAL;
    }
    return replace_brain_id(s, brain_id, &unused);
}

StoreStatus store_brain_id(const Store *s, char *out, size_t out_cap)
{
    sqlite3_stmt *stmt = NULL;
    StoreStatus st = STORE_ERR_SQLITE;

    if (s == NULL || out == NULL || out_cap < (size_t)UUID_STR_LEN + 1U) {
        return STORE_ERR_INTERNAL;
    }
    out[0] = '\0';
    if (note_prepare(s->db, "SELECT brain_id FROM brain_meta;", -1, &stmt, NULL) == SQLITE_OK &&
        note_step(stmt) == SQLITE_ROW) {
        const unsigned char *text = sqlite3_column_text(stmt, 0);

        if (text != NULL && strlen((const char *)text) < out_cap) {
            memcpy(out, text, strlen((const char *)text) + 1U);
            st = STORE_OK;
        }
    }
    (void)sqlite3_finalize(stmt);
    return st;
}

int store_mint_uuid(char *out, size_t out_cap)
{
    char minted[UUID_STR_LEN + 1];

    if (out == NULL || out_cap < (size_t)UUID_STR_LEN + 1U || mint_uuid_v7(minted) != 0) {
        return -1;
    }
    memcpy(out, minted, (size_t)UUID_STR_LEN + 1U);
    return 0;
}

/* A prepare or step failure that proves the file is not a brain: not a database, or a database
   with no brain_meta table. Busy, I/O, corruption and the rest cannot tell. */
static bool proves_no_brain(int rc)
{
    // NOLINTNEXTLINE(hicpp-signed-bitwise) sqlite's primary code is the low byte
    int primary = rc & SQLITE_PRIMARY_CODE_MASK;

    return (primary == SQLITE_NOTADB || primary == SQLITE_ERROR) != 0;
}

/* A stat failure that does not prove the path absent, classed for the caller's error. */
static int stat_cannot_tell(int sys_errno, StoreError *why)
{
    if (why != NULL) {
        why->error_class = sys_errno == EIO ? STORE_ERROR_IO_ERROR : STORE_ERROR_CANNOT_OPEN;
    }
    return -1;
}

int store_path_has_brain_id(const char *path, const char *brain_id, int busy_timeout_ms,
                            StoreError *why)
{
    struct stat st;
    sqlite3 *db = NULL;
    sqlite3_stmt *stmt = NULL;
    int has = -1;
    int rc = SQLITE_OK;

    if (path == NULL || brain_id == NULL) {
        return -1;
    }
    /* The path comes from brains.json. A FIFO or a device there would block
       the open of every brain, so only a regular file is a brain. */
    if (stat(path, &st) != 0) {
        if (fileio_errno_means_absent(errno)) {
            return 0;
        }
        return stat_cannot_tell(errno, why);
    }
    if (!S_ISREG(st.st_mode)) {
        return 0;
    }
    if (sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
        snapshot_sqlite_error(db, why);
        (void)sqlite3_close(db);
        return -1;
    }
    (void)sqlite3_busy_timeout(db, busy_timeout_ms);
    rc = note_prepare(db, "SELECT brain_id FROM brain_meta;", -1, &stmt, NULL);
    if (rc == SQLITE_OK) {
        rc = note_step(stmt);
    }
    if (rc == SQLITE_ROW) {
        const unsigned char *found = sqlite3_column_text(stmt, 0);

        has = found != NULL && strcmp((const char *)found, brain_id) == 0 ? 1 : 0;
    } else if (rc == SQLITE_DONE || proves_no_brain(rc)) {
        has = 0;
    } else {
        snapshot_sqlite_error(db, why);
    }
    (void)sqlite3_finalize(stmt);
    (void)sqlite3_close(db);
    return has;
}

int store_busy_timeout_ms(const Store *s)
{
    sqlite3_stmt *stmt = NULL;
    int ms = 0;

    if (s != NULL && note_prepare(s->db, "PRAGMA busy_timeout;", -1, &stmt, NULL) == SQLITE_OK &&
        note_step(stmt) == SQLITE_ROW) {
        ms = sqlite3_column_int(stmt, 0);
    }
    (void)sqlite3_finalize(stmt);
    return ms;
}

/* A brain from a newer remember (plan 27b) is open read-only in effect, so it is
   not recorded and its id is not changed. */
bool store_is_writable(const Store *s)
{
    if (s == NULL || s->db == NULL || s->schema_too_new) {
        return false;
    }
    return sqlite3_db_readonly(s->db, "main") == 0;
}

/*
 * Bring an open database to schema version 6 and bind local device identity.
 *
 * The rebuilds drop and rename tables, so foreign_keys is toggled OFF around
 * the migration (the PRAGMA is a no-op inside a transaction) and restored ON
 * afterward. The already-current and concurrent-adopt paths share
 * bind_identity so the bind is covered by every normal reopen.
 */
static int ensure_schema(Store *s, char *err, size_t errlen)
{
    int version = 0;
    int rc = 0;
    sqlite3 *db = s->db;
    StoreError *serr = &s->last;

    if (read_user_version(db, &version, err, errlen, serr) != 0) {
        return -1;
    }
    s->brain_schema = version;
    if (version >= SCHEMA_VERSION) {
        goto bind_identity; /* current, or newer and read only; foreign_keys stays ON */
    }
    if (version < 0) {
        set_err(err, errlen, k_unsupported_version);
        return -1;
    }
    /* 007 §10 step 1: before BEGIN. */
    if (copy_legacy_sidecar(s, err, errlen) != 0) {
        return -1;
    }
    if (exec_sql(db, "PRAGMA foreign_keys = OFF;", err, errlen, serr) != 0) {
        return -1;
    }
    rc = migrate_to_current(s, err, errlen);
    (void)exec_sql(db, "PRAGMA foreign_keys = ON;", NULL, 0, NULL);
    if (rc < 0) {
        return -1;
    }
    if (rc == 0) {
        delete_legacy_sidecar(s); /* step 3: after COMMIT */
        return 0;                 /* migrated + committed; identity already bound */
    }

bind_identity:
    if (bind_v6_identity(s, err, errlen) != 0) {
        return -1;
    }
    if (s->brain_schema > SCHEMA_VERSION) {
        /* A newer brain, also one a newer remember migrated while this open
           waited for the lock: read only, whatever its min_reader_version says. */
        s->schema_too_new = true;
        return 0;
    }
    /* Only a brain this open did not just migrate can ask for a newer reader:
       the v6 step writes k_min_reader_version, which this engine reads. So
       nothing after a migration's COMMIT can fail the open and lose its
       warnings. */
    return check_reader_version(s, err, errlen);
}

Store *store_open_opts(const char *path, const StoreOpenOpts *opts, char *err, size_t errlen,
                       StoreError *out_error)
{
    Store *s = NULL;
    sqlite3 *db = NULL;
    size_t plen = 0;
    int timeout_ms = STORE_DEFAULT_BUSY_TIMEOUT_MS;
    bool no_create = false;
    bool replace_invalid_sidecar = false;
    /* SQLITE_OPEN_* are sqlite's own signed-int flag macros; the API takes int. */
    // NOLINTNEXTLINE(hicpp-signed-bitwise)
    int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE;

    if (out_error != NULL) {
        memset(out_error, 0, sizeof(*out_error));
    }
    if (path == NULL || path[0] == '\0') {
        set_err(err, errlen, "empty database path");
        return NULL;
    }
    if (opts != NULL) {
        timeout_ms = opts->busy_timeout_ms;
        no_create = opts->no_create;
        replace_invalid_sidecar = opts->replace_invalid_sidecar;
    }
    if (no_create) {
        /* D8: no folder, no file, no sidecar. mkdir is skipped entirely and
           the CREATE-less open below fails naturally with the real CANTOPEN
           codes (a missing path reports reason missing). */
        // NOLINTNEXTLINE(hicpp-signed-bitwise)
        flags = SQLITE_OPEN_READWRITE;
    } else if (ensure_parent_dirs(path, err, errlen) != 0) {
        return NULL;
    }

    s = (Store *)calloc(1, sizeof(*s));
    if (s == NULL) {
        set_err(err, errlen, "out of memory");
        return NULL;
    }
    plen = strlen(path);
    s->path = (char *)malloc(plen + 1U);
    if (s->path == NULL) {
        set_err(err, errlen, "out of memory");
        free(s);
        return NULL;
    }
    memcpy(s->path, path, plen + 1U);
    s->replace_invalid_sidecar = replace_invalid_sidecar;

    if (sqlite3_open_v2(path, &db, flags, NULL) != SQLITE_OK) {
        /* sqlite3_errmsg is NULL-safe: reports OOM when the handle is NULL. */
        capture_sqlite_error(db, &s->last);
        set_errf(err, errlen, "cannot open database", sqlite3_errmsg(db));
        goto cleanup_fail;
    }
    s->db = db;
    if (sqlite3_set_clientdata(db, k_change_seq_tx, &s->change_tx, NULL) != SQLITE_OK) {
        set_err(err, errlen, "out of memory");
        goto cleanup_fail;
    }
    if (apply_pragmas(db, timeout_ms, err, errlen, &s->last) != 0) {
        goto cleanup_fail;
    }
    if (ensure_schema(s, err, errlen) != 0) {
        goto cleanup_fail;
    }
    if (store_is_writable(s) && exec_sql(db, k_expiry_clear_sql, err, errlen, &s->last) != 0) {
        goto cleanup_fail;
    }

    if (opts != NULL && opts->commit_check != NULL) {
        s->commit_check = opts->commit_check;
        s->commit_ctx = opts->commit_ctx;
        watch_commits(s, db);
    }
    if (err != NULL && errlen > 0U) {
        err[0] = '\0';
    }
    return s;

cleanup_fail:
    if (out_error != NULL) {
        *out_error = s->last;
    }
    (void)sqlite3_close_v2(db);
    free(s->path);
    free(s->device_id);
    free_open_warnings(s);
    free(s);
    return NULL;
}

Store *store_open(const char *path, char *err, size_t errlen)
{
    return store_open_opts(path, NULL, err, errlen, NULL);
}

const StoreError *store_last_error(const Store *s)
{
    if (s == NULL) {
        return NULL;
    }
    return &s->last;
}

bool store_newer_brain(const Store *s, StoreSchemaGap *out)
{
    if (s == NULL || !s->schema_too_new) {
        return false;
    }
    if (out != NULL) {
        out->brain_schema = s->brain_schema;
        out->cli_schema = SCHEMA_VERSION;
        out->by_min_reader = s->brain_schema <= SCHEMA_VERSION;
        (void)snprintf(out->min_reader, sizeof(out->min_reader), "%s", s->min_reader);
    }
    return true;
}

const char *store_path(const Store *s)
{
    if (s == NULL) {
        return NULL;
    }
    return s->path;
}

void store_close(Store *s)
{
    if (s == NULL) {
        return;
    }
    /* _v2 so a forgotten prepared statement defers the close instead of
       leaking the connection (sqlite3_close would return SQLITE_BUSY). */
    (void)sqlite3_close_v2(s->db);
    s->db = NULL;
    free(s->path);
    free(s->device_id);
    free_open_warnings(s);
    s->path = NULL;
    s->device_id = NULL;
    free(s);
}

size_t store_open_warning_count(const Store *s)
{
    if (s == NULL) {
        return 0U;
    }
    return s->nwarnings;
}

StoreSettingWarning store_open_warning(const Store *s, size_t i)
{
    if (s == NULL || i >= s->nwarnings) {
        return (StoreSettingWarning){0};
    }
    return (StoreSettingWarning){.key = k_prefixes_key,
                                 .value = s->warnings[i].value,
                                 .kept = s->warnings[i].kept,
                                 .reason = s->warnings[i].reason};
}

void store_set_settings_registry(Store *s, SettingsRegistry *reg)
{
    if (s != NULL) {
        s->registry = reg;
    }
}

SettingsRegistry *store_settings_registry_mut(const Store *s)
{
    if (s == NULL) {
        return NULL;
    }
    return s->registry;
}

const SettingsRegistry *store_settings_registry(const Store *s)
{
    if (s == NULL || s->registry == NULL) {
        return settings_registry_builtin();
    }
    return s->registry;
}

/* ---- status / entry helpers ---------------------------------------------- */

const char *store_status_message(StoreStatus st)
{
    switch (st) {
    case STORE_OK:
        return "ok";
    case STORE_ERR_NOT_FOUND:
        return "not found";
    case STORE_ERR_SQLITE:
        return "database error";
    case STORE_ERR_OOM:
        return "out of memory";
    case STORE_ERR_INTERNAL:
        return "internal error";
    case STORE_ERR_CONFLICT:
        return "body hash conflict";
    case STORE_ERR_EXPIRED:
        return "expired";
    case STORE_ERR_NOT_EXPIRED:
        return "not_expired";
    case STORE_ERR_DELETED:
        return "deleted";
    case STORE_ERR_NOT_DELETED:
        return "not_deleted";
    case STORE_ERR_NOT_SINGLE_DEVICE:
        return "hard delete requires exactly one registered device";
    case STORE_ERR_SELF_LINK:
        return "self-link";
    case STORE_ERR_CYCLE:
        return "supersedes cycle";
    case STORE_ERR_SOURCE_TOO_OLD:
        return "source database is older than this remember";
    case STORE_ERR_SOURCE_TOO_NEW:
        return k_newer_database;
    case STORE_ERR_UNIQUE_TAKEN:
        return "cannot free unique key or body hash without inventing a key";
    case STORE_ERR_AUTHOR_UNCLEAR:
        return "no version of the conflict, or more than one, came from this device";
    case STORE_ERR_STALE:
        return "memory changed since it was read";
    case STORE_ERR_BAD_VV:
        return "invalid version vector";
    case STORE_ERR_SCHEMA_TOO_NEW:
        /* R27b-1 without the schema sentence: the engine knows no CLI numbers. The CLI
           prints the full line with them (diag_schema_too_new_error). */
        return "this brain was made by a newer version of remember, so it is read-only here. You "
               "can still read and export it.";
    default:
        return "store error";
    }
}

void store_entry_free(Entry *e)
{
    if (e == NULL) {
        return;
    }
    free(e->key);
    free(e->body);
    if (e->tags != NULL) {
        size_t i = 0;
        for (i = 0; i < e->ntags; i++) {
            free(e->tags[i]);
        }
        free((void *)e->tags);
    }
    free(e->created_by);
    free(e->updated_by);
    free(e->created_at);
    free(e->updated_at);
    free(e->expires_at);
    free(e->sync_id);
    free(e->deleted_at);
    free(e->version_vector);
    e->key = NULL;
    e->body = NULL;
    e->tags = NULL;
    e->ntags = 0U;
    e->created_by = NULL;
    e->updated_by = NULL;
    e->created_at = NULL;
    e->updated_at = NULL;
    e->expires_at = NULL;
    e->sync_id = NULL;
    e->deleted_at = NULL;
    e->version_vector = NULL;
    e->id = 0;
}

static char *dup_str(const char *s)
{
    size_t n = 0;
    char *p = NULL;

    if (s == NULL) {
        return NULL;
    }
    n = strlen(s);
    p = (char *)malloc(n + 1U);
    if (p == NULL) {
        return NULL;
    }
    memcpy(p, s, n + 1U);
    return p;
}

/* ISO-8601 UTC millisecond precision, e.g. 2026-07-24T12:00:00.123Z (24 chars +
 * NUL). The 3-digit fraction is fixed-width so lexicographic order equals
 * chronological order (list/search sort on these strings), and sub-second
 * resolution keeps updated_at monotonic across writes within one second.
 * timespec_get with TIME_UTC is ISO C11 (no POSIX feature macros); gmtime_r, not gmtime,
 * because two handles run on two threads (plan 29). */
int utc_now(char *buf, size_t buflen)
{
    struct timespec ts;
    struct tm tm;
    size_t n = 0;
    int ms = 0;

    if (buf == NULL || buflen < (size_t)ISO_TS_MIN_BUFLEN) {
        return -1;
    }
#ifdef REMEMBER_TEST_CLI
    if (fixed_ids_start() != 0U) {
        memcpy(buf, FIXED_NOW, sizeof(FIXED_NOW));
        return 0;
    }
#endif
    if (timespec_get(&ts, TIME_UTC) != TIME_UTC) {
        return -1;
    }
    /* gmtime_r: reentrant; gmtime uses a shared static buffer (concurrency-mt-unsafe). */
    if (gmtime_r(&ts.tv_sec, &tm) == NULL) {
        return -1;
    }
    n = strftime(buf, buflen, "%Y-%m-%dT%H:%M:%S", &tm);
    if (n == 0U) {
        return -1;
    }
    /* C11: timespec_get(TIME_UTC) yields tv_nsec in [0, 999999999], so
       nsec/1e6 is always in [0, 999] — no clamp branches (coverage-dead). */
    ms = (int)(ts.tv_nsec / NANOS_PER_MS);
    if (snprintf(buf + n, buflen - n, ".%03dZ", ms) != ISO_FRAC_SUFFIX_LEN) {
        return -1;
    }
    return 0;
}

/*
 * Load tags for entry_id into *out_tags / *out_ntags (heap). Sorted by name.
 * On failure leaves *out_tags NULL / *out_ntags 0.
 */
static StoreStatus load_tags(sqlite3 *db, long long entry_id, char ***out_tags, size_t *out_ntags,
                             StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    char **tags = NULL;
    size_t n = 0U;
    size_t cap = 0U;
    int rc = 0;

    *out_tags = NULL;
    *out_ntags = 0U;

    rc = sqlite3_prepare_v2(db,
                            "SELECT t.name FROM tags t "
                            "JOIN entry_tags et ON et.tag_id = t.id "
                            "WHERE et.entry_id = ?1 "
                            "ORDER BY t.name COLLATE BINARY;",
                            -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_int64(stmt, 1, entry_id);

    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        const char *name = (const char *)sqlite3_column_text(stmt, 0);
        char *copy = NULL;
        char **grown = NULL;

        if (name == NULL) {
            continue;
        }
        copy = dup_str(name);
        if (copy == NULL) {
            size_t i = 0;
            for (i = 0; i < n; i++) {
                free(tags[i]);
            }
            free((void *)tags);
            (void)sqlite3_finalize(stmt);
            return STORE_ERR_OOM;
        }
        if (n == cap) {
            size_t ncap = (cap == 0U) ? 4U : cap * 2U;
            grown = (char **)realloc((void *)tags, ncap * sizeof(*tags));
            if (grown == NULL) {
                free(copy);
                {
                    size_t i = 0;
                    for (i = 0; i < n; i++) {
                        free(tags[i]);
                    }
                }
                free((void *)tags);
                (void)sqlite3_finalize(stmt);
                return STORE_ERR_OOM;
            }
            tags = grown;
            cap = ncap;
        }
        tags[n] = copy;
        n++;
    }
    if (rc != SQLITE_DONE) {
        size_t i = 0;
        capture_sqlite_error(db, serr);
        for (i = 0; i < n; i++) {
            free(tags[i]);
        }
        free((void *)tags);
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_finalize(stmt);
    *out_tags = tags;
    *out_ntags = n;
    return STORE_OK;
}

/* Fill *out from a SELECT of K_ENTRY_COLS: local_id, key, body, created_by,
 * updated_by, created_at, updated_at, expires_at, id (the UUID), deleted_at,
 * version_vector (key/expires_at/deleted_at may be NULL). Actors are stored
 * as canonical JSON. */
static StoreStatus fill_actor_col(const unsigned char *stored, char **out)
{
    char canon[ACTOR_JSON_CAP];

    if (stored == NULL ||
        !actor_json_store_to_canonical((const char *)stored, canon, sizeof canon)) {
        return STORE_ERR_SQLITE;
    }
    *out = dup_str(canon);
    return (*out == NULL) ? STORE_ERR_OOM : STORE_OK;
}

static StoreStatus fill_entry_from_row(sqlite3 *db, sqlite3_stmt *stmt, Entry *out,
                                       StoreError *serr)
{
    /* Column order of the entry SELECT this row comes from. */
    enum {
        COL_ID = 0,
        COL_KEY = 1,
        COL_BODY = 2,
        COL_CREATED_BY = 3,
        COL_UPDATED_BY = 4,
        COL_CREATED_AT = 5,
        COL_UPDATED_AT = 6,
        COL_EXPIRES_AT = 7,
        COL_SYNC_ID = 8,
        COL_DELETED_AT = 9,
        COL_VERSION_VECTOR = 10
    };
    StoreStatus st = STORE_OK;
    const unsigned char *key_u = NULL;
    const unsigned char *body_u = NULL;
    const unsigned char *created_by_u = NULL;
    const unsigned char *updated_by_u = NULL;
    const unsigned char *created_u = NULL;
    const unsigned char *updated_u = NULL;
    const unsigned char *expires_u = NULL;
    const unsigned char *sync_u = NULL;
    const unsigned char *deleted_u = NULL;
    const unsigned char *vv_u = NULL;

    memset(out, 0, sizeof(*out));
    out->id = sqlite3_column_int64(stmt, COL_ID);
    key_u = sqlite3_column_text(stmt, COL_KEY);
    body_u = sqlite3_column_text(stmt, COL_BODY);
    created_by_u = sqlite3_column_text(stmt, COL_CREATED_BY);
    updated_by_u = sqlite3_column_text(stmt, COL_UPDATED_BY);
    created_u = sqlite3_column_text(stmt, COL_CREATED_AT);
    updated_u = sqlite3_column_text(stmt, COL_UPDATED_AT);
    expires_u = sqlite3_column_text(stmt, COL_EXPIRES_AT);
    sync_u = sqlite3_column_text(stmt, COL_SYNC_ID);
    deleted_u = sqlite3_column_text(stmt, COL_DELETED_AT);
    vv_u = sqlite3_column_text(stmt, COL_VERSION_VECTOR);

    if (body_u == NULL || created_by_u == NULL || updated_by_u == NULL || created_u == NULL ||
        updated_u == NULL || sync_u == NULL || vv_u == NULL) {
        return STORE_ERR_SQLITE;
    }
    if (key_u != NULL) {
        out->key = dup_str((const char *)key_u);
        if (out->key == NULL) {
            store_entry_free(out);
            return STORE_ERR_OOM;
        }
    }
    out->body = dup_str((const char *)body_u);
    st = fill_actor_col(created_by_u, &out->created_by);
    if (st == STORE_OK) {
        st = fill_actor_col(updated_by_u, &out->updated_by);
    }
    if (st != STORE_OK) {
        store_entry_free(out);
        return st;
    }
    out->created_at = dup_str((const char *)created_u);
    out->updated_at = dup_str((const char *)updated_u);
    out->sync_id = dup_str((const char *)sync_u);
    out->version_vector = dup_str((const char *)vv_u);
    if (expires_u != NULL) {
        out->expires_at = dup_str((const char *)expires_u);
        if (out->expires_at == NULL) {
            store_entry_free(out);
            return STORE_ERR_OOM;
        }
    }
    if (deleted_u != NULL) {
        out->deleted_at = dup_str((const char *)deleted_u);
        if (out->deleted_at == NULL) {
            store_entry_free(out);
            return STORE_ERR_OOM;
        }
    }
    if (out->body == NULL || out->created_by == NULL || out->updated_by == NULL ||
        out->created_at == NULL || out->updated_at == NULL || out->sync_id == NULL ||
        out->version_vector == NULL) {
        store_entry_free(out);
        return STORE_ERR_OOM;
    }
    st = load_tags(db, out->id, &out->tags, &out->ntags, serr);
    if (st != STORE_OK) {
        store_entry_free(out);
        return st;
    }
    return STORE_OK;
}

static StoreStatus load_entry_by_id(sqlite3 *db, long long id, Entry *out, StoreError *serr);
static StoreStatus load_entry_by_key(sqlite3 *db, const char *key, Entry *out, StoreError *serr);
static StoreStatus load_entry_by_sync_id(sqlite3 *db, const char *sync_id, Entry *out,
                                         StoreError *serr);

/* Three timestamp strings; order is the bin contract (deleted, then expiry). */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
StoreBin store_bin_of(const char *deleted_at, const char *expires_at, const char *now)
{
    if (deleted_at != NULL) {
        return STORE_BIN_DELETED;
    }
    if (expires_at != NULL && now != NULL && strcmp(expires_at, now) <= 0) {
        return STORE_BIN_EXPIRED;
    }
    return STORE_BIN_LIVE;
}

static StoreBin entry_bin(const Entry *e, const char *now)
{
    return store_bin_of(e->deleted_at, e->expires_at, now);
}

/* Round 7 exit-3 matrix. Prefer the row's actual bin when two flags are wrong. */
static StoreStatus bin_status(const Entry *e, StoreBin want, const char *now)
{
    StoreBin have = STORE_BIN_LIVE;

    if (e == NULL || now == NULL) {
        return STORE_ERR_INTERNAL;
    }
    have = entry_bin(e, now);
    if (have == want) {
        return STORE_OK;
    }
    if (want == STORE_BIN_LIVE) {
        return (have == STORE_BIN_EXPIRED) ? STORE_ERR_EXPIRED : STORE_ERR_DELETED;
    }
    if (want == STORE_BIN_EXPIRED) {
        return (have == STORE_BIN_LIVE) ? STORE_ERR_NOT_EXPIRED : STORE_ERR_DELETED;
    }
    return (have == STORE_BIN_LIVE) ? STORE_ERR_NOT_DELETED : STORE_ERR_EXPIRED;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
static StoreStatus load_then_check_bin(sqlite3 *db, long long id, const char *key_or_null,
                                       const char *sync_id_or_null, StoreBin bin, const char *now,
                                       Entry *out, StoreError *serr)
{
    StoreStatus st = STORE_OK;

    if (now == NULL || out == NULL) {
        return STORE_ERR_INTERNAL;
    }
    if (sync_id_or_null != NULL) {
        st = load_entry_by_sync_id(db, sync_id_or_null, out, serr);
    } else if (key_or_null != NULL) {
        st = load_entry_by_key(db, key_or_null, out, serr);
    } else {
        st = load_entry_by_id(db, id, out, serr);
    }
    if (st != STORE_OK) {
        return st;
    }
    st = bin_status(out, bin, now);
    if (st != STORE_OK) {
        store_entry_free(out);
    }
    return st;
}

static StoreStatus write_expires_at(sqlite3 *db, long long id, const char *expires_at,
                                    StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    int rc = 0;

    rc = sqlite3_prepare_v2(db, "UPDATE entries SET expires_at = ?1 WHERE local_id = ?2;", -1,
                            &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    if (expires_at == NULL) {
        (void)sqlite3_bind_null(stmt, 1);
    } else {
        (void)sqlite3_bind_text(stmt, 1, expires_at, -1, SQLITE_STATIC);
    }
    (void)sqlite3_bind_int64(stmt, 2, id);
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_finalize(stmt);
    return STORE_OK;
}

static StoreStatus clear_deleted_at(sqlite3 *db, long long id, StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    int rc = 0;

    rc = sqlite3_prepare_v2(db, "UPDATE entries SET deleted_at = NULL WHERE local_id = ?1;", -1,
                            &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_int64(stmt, 1, id);
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_finalize(stmt);
    return STORE_OK;
}

/* Increment version_vector[device_id] (missing key = 0). Compact JSON, no spaces. */
static int vv_increment(const char *in, const char *device_id, char *out, size_t outlen)
{
    char needle[VV_NEEDLE_LEN];
    const char *hit = NULL;
    int needle_n = 0;
    int written = 0;

    if (in == NULL || device_id == NULL || out == NULL || outlen < (size_t)VV_JSON_MIN_OUT ||
        in[0] != '{') {
        return -1;
    }
    needle_n = snprintf(needle, sizeof(needle), "\"%s\":", device_id);
    if (needle_n < 0 || (size_t)needle_n >= sizeof(needle)) {
        return -1;
    }
    hit = strstr(in, needle);
    if (hit != NULL) {
        const char *digits = hit + (size_t)needle_n;
        char *end = NULL;
        unsigned long long next_clock = 0;
        size_t pre = 0;

        errno = 0;
        next_clock = strtoull(digits, &end, VV_INT_BASE);
        if (end == digits || errno != 0 || next_clock == ULLONG_MAX ||
            next_clock >= ULLONG_MAX - 1ULL) {
            return -1;
        }
        next_clock++;
        pre = (size_t)(digits - in);
        written = snprintf(out, outlen, "%.*s%llu%s", (int)pre, in, next_clock, end);
        if (written < 0 || (size_t)written >= outlen) {
            return -1;
        }
        return 0;
    }
    {
        const char *brace = strrchr(in, '}');
        size_t len = strlen(in);

        if (brace == NULL || brace[1] != '\0') {
            return -1;
        }
        if (len <= 2U) {
            written = snprintf(out, outlen, "{\"%s\":1}", device_id);
        } else {
            written = snprintf(out, outlen, "%.*s,\"%s\":1}", (int)(brace - in), in, device_id);
        }
        if (written < 0 || (size_t)written >= outlen) {
            return -1;
        }
        return 0;
    }
}

/* ---- change_seq (008 JE-5.2) ------------------------------------------------
 * Each row a write changes takes the next brain counter value, once per write
 * transaction. The counter's value when this transaction first stamps a row is
 * the base: a row whose change_seq is above it already holds this write's
 * value, so a helper that touches the same row twice in one write does not
 * take a second value. Every stamping write starts in begin_write. */

/* The row a write changed: an entry (kind NULL; id is its local_id) or the
   link (id = from_id, to_id, kind). */
typedef struct {
    long long id;
    long long to_id;
    const char *kind;
} ChangeSeqRow;

static int bind_edge_ends(sqlite3_stmt *stmt, long long from_id, long long to_id, const char *tok);

/* One row statement: ?1..?3 name the row, ?4 (when the SQL has it) is base. */
static int run_row_stmt(sqlite3 *db, const char *sql, ChangeSeqRow row, long long base,
                        StoreError *serr)
{
    enum { BIND_BASE = 4 };
    sqlite3_stmt *stmt = NULL;
    int step = 0;

    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return -1;
    }
    (void)bind_edge_ends(stmt, row.id, row.to_id, row.kind);
    if (sqlite3_bind_parameter_count(stmt) == BIND_BASE) {
        (void)sqlite3_bind_int64(stmt, BIND_BASE, base);
    }
    step = sqlite3_step(stmt);
    (void)sqlite3_finalize(stmt);
    if (step != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        return -1;
    }
    return 0;
}

static StoreStatus stamp_change_seq(sqlite3 *db, ChangeSeqRow row, StoreError *serr)
{
    static const char *const k_bump[] = {
        "UPDATE brain_meta SET change_seq = change_seq + 1 WHERE "
        "(SELECT change_seq FROM entries WHERE local_id = ?1) <= ?4;",
        "UPDATE brain_meta SET change_seq = change_seq + 1 WHERE (SELECT change_seq FROM "
        "entry_links WHERE from_id = ?1 AND to_id = ?2 AND kind = ?3) <= ?4;",
    };
    static const char *const k_set[] = {
        "UPDATE entries SET change_seq = (SELECT change_seq FROM brain_meta) WHERE local_id = ?1;",
        "UPDATE entry_links SET change_seq = (SELECT change_seq FROM brain_meta) "
        "WHERE from_id = ?1 AND to_id = ?2 AND kind = ?3;",
    };
    ChangeSeqTx *state = (ChangeSeqTx *)sqlite3_get_clientdata(db, k_change_seq_tx);
    size_t which = (row.kind == NULL) ? 0U : 1U;

    if (state == NULL) {
        return STORE_ERR_INTERNAL;
    }
    if (!state->active) {
        long long base = 0;

        if (select_i64(db, "SELECT change_seq FROM brain_meta;", NULL, &base, NULL, 0U, serr) !=
            0) {
            return STORE_ERR_SQLITE;
        }
        state->base = base;
        state->active = true;
    }
    if (run_row_stmt(db, k_bump[which], row, state->base, serr) != 0) {
        return STORE_ERR_SQLITE;
    }
    if (sqlite3_changes(db) == 0) {
        return STORE_OK; /* already stamped by this write */
    }
    return run_row_stmt(db, k_set[which], row, state->base, serr) == 0 ? STORE_OK
                                                                       : STORE_ERR_SQLITE;
}

static StoreStatus stamp_entry(sqlite3 *db, long long local_id, StoreError *serr)
{
    return stamp_change_seq(db, (ChangeSeqRow){.id = local_id}, serr);
}

/* Purge (JE-5.2, G-09): one tombstones row with the next counter value. A
   memory id purged before and imported again keeps one row, the newest. */
static StoreStatus insert_tombstone(sqlite3 *db, const char *id, const char *now, StoreError *serr)
{
    char err_unused[1];
    const char *binds[] = {id, now};

    if (exec_sql(db, "UPDATE brain_meta SET change_seq = change_seq + 1;", err_unused, 0U, serr) !=
            0 ||
        exec_bound(db,
                   "INSERT INTO tombstones(id, change_seq, purged_at) "
                   "VALUES (?1, (SELECT change_seq FROM brain_meta), ?2) "
                   "ON CONFLICT(id) DO UPDATE SET change_seq = excluded.change_seq, "
                   "purged_at = excluded.purged_at;",
                   binds, 2, err_unused, 0U, serr) != 0) {
        return STORE_ERR_SQLITE;
    }
    return STORE_OK;
}

static StoreStatus apply_vv_bump(sqlite3 *db, long long id, const char *device_id,
                                 const char *vv_in, StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    char vv_out[VV_OUT_MAX];
    int rc = 0;

    if (device_id == NULL || vv_in == NULL) {
        return STORE_ERR_INTERNAL;
    }
    if (vv_increment(vv_in, device_id, vv_out, sizeof(vv_out)) != 0) {
        return STORE_ERR_INTERNAL;
    }
    rc = sqlite3_prepare_v2(db, "UPDATE entries SET version_vector = ?1 WHERE local_id = ?2;", -1,
                            &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_text(stmt, 1, vv_out, -1, SQLITE_TRANSIENT);
    (void)sqlite3_bind_int64(stmt, 2, id);
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_finalize(stmt);
    return stamp_entry(db, id, serr);
}

static StoreStatus load_entry_by_id(sqlite3 *db, long long id, Entry *out, StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    int rc = 0;
    StoreStatus st = STORE_OK;

    rc = sqlite3_prepare_v2(db,
                            "SELECT " K_ENTRY_COLS " "
                            "FROM entries e WHERE local_id = ?1;",
                            -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_int64(stmt, 1, id);
    rc = sqlite3_step(stmt);
    if (rc == SQLITE_DONE) {
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_NOT_FOUND;
    }
    if (rc != SQLITE_ROW) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_SQLITE;
    }
    st = fill_entry_from_row(db, stmt, out, serr);
    (void)sqlite3_finalize(stmt);
    return st;
}

static StoreStatus load_entry_by_key(sqlite3 *db, const char *key, Entry *out, StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    int rc = 0;
    StoreStatus st = STORE_OK;

    if (key == NULL) {
        return STORE_ERR_INTERNAL;
    }
    rc = sqlite3_prepare_v2(db,
                            "SELECT " K_ENTRY_COLS " "
                            "FROM entries e WHERE key = ?1;",
                            -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_text(stmt, 1, key, -1, SQLITE_STATIC);
    rc = sqlite3_step(stmt);
    if (rc == SQLITE_DONE) {
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_NOT_FOUND;
    }
    if (rc != SQLITE_ROW) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_SQLITE;
    }
    st = fill_entry_from_row(db, stmt, out, serr);
    (void)sqlite3_finalize(stmt);
    return st;
}

static StoreStatus load_entry_by_sync_id(sqlite3 *db, const char *sync_id, Entry *out,
                                         StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    int rc = 0;
    StoreStatus st = STORE_OK;

    if (sync_id == NULL) {
        return STORE_ERR_INTERNAL;
    }
    rc = sqlite3_prepare_v2(db,
                            "SELECT " K_ENTRY_COLS " "
                            "FROM entries e WHERE id = ?1;",
                            -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_text(stmt, 1, sync_id, -1, SQLITE_STATIC);
    rc = sqlite3_step(stmt);
    if (rc == SQLITE_DONE) {
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_NOT_FOUND;
    }
    if (rc != SQLITE_ROW) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_SQLITE;
    }
    st = fill_entry_from_row(db, stmt, out, serr);
    (void)sqlite3_finalize(stmt);
    return st;
}

/* Space-joined tag names for FTS (heap; caller frees). Empty tags → "". */
static char *join_tags_space(const char *const *tags, size_t ntags)
{
    size_t i = 0;
    size_t total = 0U;
    char *buf = NULL;
    size_t pos = 0U;

    if (ntags == 0U || tags == NULL) {
        buf = (char *)malloc(1U);
        if (buf != NULL) {
            buf[0] = '\0';
        }
        return buf;
    }
    for (i = 0; i < ntags; i++) {
        if (tags[i] == NULL) {
            continue;
        }
        total += strlen(tags[i]) + 1U; /* + space or NUL */
    }
    if (total == 0U) {
        buf = (char *)malloc(1U);
        if (buf != NULL) {
            buf[0] = '\0';
        }
        return buf;
    }
    buf = (char *)malloc(total);
    if (buf == NULL) {
        return NULL;
    }
    for (i = 0; i < ntags; i++) {
        size_t len = 0;
        if (tags[i] == NULL) {
            continue;
        }
        len = strlen(tags[i]);
        if (pos > 0U) {
            buf[pos++] = ' ';
        }
        memcpy(buf + pos, tags[i], len);
        pos += len;
    }
    buf[pos] = '\0';
    return buf;
}

static StoreStatus fold_fts_field(const char *src, char **out)
{
    const char *text = (src != NULL) ? src : "";
    NormStatus ns = fold_hebrew_marks(text, strlen(text), out);

    /* NULL out/src are not passed here, so the only failure is OOM. */
    if (ns == NORM_OK) {
        return STORE_OK;
    }
    return STORE_ERR_OOM;
}

/* Fold key, body, and tags, then replace the FTS row. key may be NULL. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
static StoreStatus write_folded_fts(sqlite3 *db, long long entry_id, const char *key,
                                    const char *body, const char *tags_text, StoreError *serr)
{
    sqlite3_stmt *del = NULL;
    sqlite3_stmt *ins = NULL;
    char *key_fold = NULL;
    char *body_fold = NULL;
    char *tags_fold = NULL;
    StoreStatus st = STORE_ERR_SQLITE;
    int rc = 0;

    st = fold_fts_field(key, &key_fold);
    if (st != STORE_OK) {
        goto cleanup;
    }
    st = fold_fts_field(body, &body_fold);
    if (st != STORE_OK) {
        goto cleanup;
    }
    st = fold_fts_field(tags_text, &tags_fold);
    if (st != STORE_OK) {
        goto cleanup;
    }
    st = STORE_ERR_SQLITE;

    rc = sqlite3_prepare_v2(db, "DELETE FROM entries_fts WHERE rowid = ?1;", -1, &del, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        goto cleanup;
    }
    (void)sqlite3_bind_int64(del, 1, entry_id);
    if (sqlite3_step(del) != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        goto cleanup;
    }

    rc = sqlite3_prepare_v2(
        db, "INSERT INTO entries_fts(rowid, key, body, tags) VALUES (?1, ?2, ?3, ?4);", -1, &ins,
        NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        goto cleanup;
    }
    (void)sqlite3_bind_int64(ins, 1, entry_id);
    /* NOLINTNEXTLINE(performance-no-int-to-ptr) -- SQLITE_TRANSIENT is (destructor)-1 */
    (void)sqlite3_bind_text(ins, 2, key_fold, -1, SQLITE_TRANSIENT);
    /* NOLINTNEXTLINE(performance-no-int-to-ptr) -- SQLITE_TRANSIENT is (destructor)-1 */
    (void)sqlite3_bind_text(ins, 3, body_fold, -1, SQLITE_TRANSIENT);
    /* NOLINTNEXTLINE(performance-no-int-to-ptr) -- SQLITE_TRANSIENT is (destructor)-1 */
    (void)sqlite3_bind_text(ins, 4, tags_fold, -1, SQLITE_TRANSIENT);
    if (sqlite3_step(ins) != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        goto cleanup;
    }
    st = STORE_OK;

cleanup:
    if (ins != NULL) {
        (void)sqlite3_finalize(ins);
    }
    if (del != NULL) {
        (void)sqlite3_finalize(del);
    }
    free(key_fold);
    free(body_fold);
    free(tags_fold);
    return st;
}

/* Rewrite FTS row for entry_id from current entries + entry_tags. */
static StoreStatus fts_resync(sqlite3 *db, long long entry_id, StoreError *serr)
{
    sqlite3_stmt *sel = NULL;
    char **tags = NULL;
    size_t ntags = 0U;
    char *tags_text = NULL;
    const unsigned char *body_u = NULL;
    StoreStatus st = STORE_ERR_SQLITE;
    int rc = 0;

    rc = sqlite3_prepare_v2(db, "SELECT key, body FROM entries WHERE local_id = ?1;", -1, &sel,
                            NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_int64(sel, 1, entry_id);
    rc = sqlite3_step(sel);
    if (rc != SQLITE_ROW) {
        if (rc != SQLITE_DONE) {
            capture_sqlite_error(db, serr);
        }
        (void)sqlite3_finalize(sel);
        return (rc == SQLITE_DONE) ? STORE_ERR_NOT_FOUND : STORE_ERR_SQLITE;
    }
    body_u = sqlite3_column_text(sel, 1);
    if (body_u == NULL) {
        (void)sqlite3_finalize(sel);
        return STORE_ERR_SQLITE;
    }

    st = load_tags(db, entry_id, &tags, &ntags, serr);
    if (st != STORE_OK) {
        (void)sqlite3_finalize(sel);
        return st;
    }
    tags_text = join_tags_space((const char *const *)tags, ntags);
    if (tags_text == NULL) {
        st = STORE_ERR_OOM;
        goto cleanup;
    }
    st = write_folded_fts(db, entry_id, (const char *)sqlite3_column_text(sel, 0),
                          (const char *)body_u, tags_text, serr);

cleanup:
    (void)sqlite3_finalize(sel);
    {
        size_t i = 0;
        for (i = 0; i < ntags; i++) {
            free(tags[i]);
        }
    }
    free((void *)tags);
    free(tags_text);
    return st;
}

/* Ensure tag name exists; return its id in *out_tag_id. */
static StoreStatus ensure_tag(sqlite3 *db, const char *name, long long *out_tag_id,
                              StoreError *serr)
{
    sqlite3_stmt *ins = NULL;
    sqlite3_stmt *sel = NULL;
    int rc = 0;

    rc = sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO tags(name) VALUES (?1);", -1, &ins, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_text(ins, 1, name, -1, SQLITE_STATIC);
    if (sqlite3_step(ins) != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(ins);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_finalize(ins);

    rc = sqlite3_prepare_v2(db, "SELECT id FROM tags WHERE name = ?1;", -1, &sel, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_text(sel, 1, name, -1, SQLITE_STATIC);
    rc = sqlite3_step(sel);
    if (rc != SQLITE_ROW) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(sel);
        return STORE_ERR_SQLITE;
    }
    *out_tag_id = sqlite3_column_int64(sel, 0);
    (void)sqlite3_finalize(sel);
    return STORE_OK;
}

static StoreStatus link_tag(sqlite3 *db, long long entry_id, long long tag_id, StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    int rc = 0;

    rc = sqlite3_prepare_v2(
        db, "INSERT OR IGNORE INTO entry_tags(entry_id, tag_id) VALUES (?1, ?2);", -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_int64(stmt, 1, entry_id);
    (void)sqlite3_bind_int64(stmt, 2, tag_id);
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_finalize(stmt);
    return STORE_OK;
}

static StoreStatus union_tags(sqlite3 *db, long long entry_id, const char *const *tags,
                              size_t ntags, StoreError *serr)
{
    size_t i = 0;

    if (tags == NULL || ntags == 0U) {
        return STORE_OK;
    }
    for (i = 0; i < ntags; i++) {
        long long tag_id = 0;
        StoreStatus st = STORE_OK;

        if (tags[i] == NULL) {
            continue;
        }
        st = ensure_tag(db, tags[i], &tag_id, serr);
        if (st != STORE_OK) {
            return st;
        }
        st = link_tag(db, entry_id, tag_id, serr);
        if (st != STORE_OK) {
            return st;
        }
    }
    return STORE_OK;
}

static StoreStatus find_keyless_by_hash(sqlite3 *db, const char *body_hash, long long *out_id,
                                        StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    int rc = 0;

    rc = sqlite3_prepare_v2(
        db, "SELECT local_id FROM entries WHERE body_hash = ?1 AND key IS NULL;", -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_text(stmt, 1, body_hash, -1, SQLITE_STATIC);
    rc = sqlite3_step(stmt);
    if (rc == SQLITE_DONE) {
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_NOT_FOUND;
    }
    if (rc != SQLITE_ROW) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_SQLITE;
    }
    *out_id = sqlite3_column_int64(stmt, 0);
    (void)sqlite3_finalize(stmt);
    return STORE_OK;
}

static StoreStatus find_id_by_key(sqlite3 *db, const char *key, long long *out_id, StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    int rc = 0;

    rc = sqlite3_prepare_v2(db, "SELECT local_id FROM entries WHERE key = ?1;", -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_text(stmt, 1, key, -1, SQLITE_STATIC);
    rc = sqlite3_step(stmt);
    if (rc == SQLITE_DONE) {
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_NOT_FOUND;
    }
    if (rc != SQLITE_ROW) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_SQLITE;
    }
    *out_id = sqlite3_column_int64(stmt, 0);
    (void)sqlite3_finalize(stmt);
    return STORE_OK;
}

static StoreStatus insert_entry_imported(sqlite3 *db, const char *key_or_null, const char *body,
                                         const char *body_hash, const char *created_actor,
                                         const char *updated_actor, const char *created_at,
                                         const char *updated_at, const char *expires_at,
                                         const char *sync_id, const char *deleted_at,
                                         const char *vv_json, long long *out_id, StoreError *serr);

/* A new local memory: a fresh UUID v7, now for both times, {local:1}. */
// NOLINTBEGIN(bugprone-easily-swappable-parameters)
static StoreStatus insert_entry(sqlite3 *db, const char *body, const char *body_hash,
                                const char *key_or_null, const char *source, const char *now,
                                const char *expires_at, const char *device_id, long long *out_id,
                                StoreError *serr)
// NOLINTEND(bugprone-easily-swappable-parameters)
{
    char uuid[UUID_STR_LEN + 1];
    char vv_json[VV_JSON_BUFLEN];

    if (device_id == NULL || mint_uuid_v7(uuid) != 0) {
        return STORE_ERR_INTERNAL;
    }
    (void)snprintf(vv_json, sizeof(vv_json), "{\"%s\":1}", device_id);
    return insert_entry_imported(db, key_or_null, body, body_hash, source, source, now, now,
                                 expires_at, uuid, NULL, vv_json, out_id, serr);
}

static StoreStatus touch_updated_at(sqlite3 *db, long long id, const char *now, StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    int rc = 0;

    rc = sqlite3_prepare_v2(db, "UPDATE entries SET updated_at = ?1 WHERE local_id = ?2;", -1,
                            &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_text(stmt, 1, now, -1, SQLITE_STATIC);
    (void)sqlite3_bind_int64(stmt, 2, id);
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_finalize(stmt);
    return STORE_OK;
}

static StoreStatus set_updated_by(sqlite3 *db, long long id, const char *actor, StoreError *serr)
{
    char json[ACTOR_JSON_CAP];
    sqlite3_stmt *stmt = NULL;
    StoreStatus st = STORE_OK;
    int rc = 0;

    st = actor_resolve(actor, json, sizeof json);
    if (st != STORE_OK) {
        return st;
    }
    rc = sqlite3_prepare_v2(db, "UPDATE entries SET updated_by = ?1 WHERE local_id = ?2;", -1,
                            &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_text(stmt, 1, json, -1, SQLITE_TRANSIENT);
    (void)sqlite3_bind_int64(stmt, 2, id);
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_finalize(stmt);
    return STORE_OK;
}

static StoreStatus replace_body(sqlite3 *db, long long id, const char *body, const char *body_hash,
                                const char *now, StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    int rc = 0;

    rc = sqlite3_prepare_v2(
        db, "UPDATE entries SET body = ?1, body_hash = ?2, updated_at = ?3 WHERE local_id = ?4;",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_text(stmt, 1, body, -1, SQLITE_STATIC);
    (void)sqlite3_bind_text(stmt, 2, body_hash, -1, SQLITE_STATIC);
    (void)sqlite3_bind_text(stmt, 3, now, -1, SQLITE_STATIC);
    (void)sqlite3_bind_int64(stmt, 4, id);
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_finalize(stmt);
    return STORE_OK;
}

/* If the existing row is expired or deleted, restore to live (incoming expiry or none). */
static StoreStatus maybe_revive(sqlite3 *db, long long id, EntryTimes times, const char *device_id,
                                StoreError *serr)
{
    Entry current;
    StoreStatus st = STORE_OK;
    StoreBin have = STORE_BIN_LIVE;

    memset(&current, 0, sizeof(current));
    st = load_entry_by_id(db, id, &current, serr);
    if (st != STORE_OK) {
        return st;
    }
    have = entry_bin(&current, times.now);
    if (have == STORE_BIN_LIVE) {
        store_entry_free(&current);
        return STORE_OK;
    }
    st = write_expires_at(db, id, times.expires_at, serr);
    if (st != STORE_OK) {
        goto done;
    }
    if (have == STORE_BIN_DELETED) {
        st = clear_deleted_at(db, id, serr);
        if (st != STORE_OK) {
            goto done;
        }
    }
    st = apply_vv_bump(db, id, device_id, current.version_vector, serr);

done:
    store_entry_free(&current);
    return st;
}

/* What an add onto an existing row already wrote, so the stamp does not bump twice. */
typedef struct {
    bool updated_at_written; /* replace_body already set updated_at */
    bool revived;            /* maybe_revive already bumped the version vector */
    bool tags_added;
} ExistingAddChange;

/* Bump updated_at and version_vector[local] together, and only when the row
   changed. A no-op add leaves both where they were. now and device_id are
   different strings; the suppression is the same one insert_entry uses. */
// NOLINTBEGIN(bugprone-easily-swappable-parameters)
static StoreStatus stamp_existing_add(sqlite3 *db, long long id, const char *actor, const char *now,
                                      const char *device_id, const char *vv_before,
                                      ExistingAddChange change, StoreError *serr)
// NOLINTEND(bugprone-easily-swappable-parameters)
{
    StoreStatus st = STORE_OK;

    if (!change.updated_at_written && !change.revived && !change.tags_added) {
        return STORE_OK;
    }
    st = set_updated_by(db, id, actor, serr);
    if (st != STORE_OK) {
        return st;
    }
    if (!change.updated_at_written) {
        st = touch_updated_at(db, id, now, serr);
        if (st != STORE_OK) {
            return st;
        }
    }
    if (change.revived) {
        return STORE_OK;
    }
    return apply_vv_bump(db, id, device_id, vv_before, serr);
}

typedef enum { REUSE_KEEP_BODY = 0, REUSE_REPLACE_CHANGED_BODY } ReuseBody;

/* Keyed passes REUSE_REPLACE_CHANGED_BODY so a different body counts. Keyless
   identity is the hash, so it passes REUSE_KEEP_BODY and does not write the body. */
static const char k_tag_count_sql[] = "SELECT count(*) FROM entry_tags WHERE entry_id = ?1;";

static StoreStatus reuse_existing_row(sqlite3 *db, long long id, const char *body,
                                      const char *body_hash, const char *const *tags, size_t ntags,
                                      const char *actor, const char *now, const char *expires_at,
                                      const char *device_id, ReuseBody body_policy,
                                      StoreError *serr)
{
    Entry current;
    ExistingAddChange change = {false, false, false};
    char vv_before[VV_OUT_MAX];
    StoreStatus st = STORE_OK;
    int vv_n = 0;
    char idtext[ISO_TS_MIN_BUFLEN];
    long long tags_before = 0;
    long long tags_after = 0;

    memset(&current, 0, sizeof(current));
    memset(vv_before, 0, sizeof(vv_before));
    st = load_entry_by_id(db, id, &current, serr);
    if (st != STORE_OK) {
        return st;
    }
    switch (body_policy) {
    case REUSE_REPLACE_CHANGED_BODY:
        if (current.body == NULL || strcmp(current.body, body) != 0) {
            change.updated_at_written = true;
        }
        break;
    case REUSE_KEEP_BODY:
        break;
    default:
        store_entry_free(&current);
        return STORE_ERR_INTERNAL;
    }
    change.revived = (entry_bin(&current, now) != STORE_BIN_LIVE);
    if (current.version_vector != NULL) {
        vv_n = snprintf(vv_before, sizeof(vv_before), "%s", current.version_vector);
    }
    store_entry_free(&current);
    if (vv_n < 0 || (size_t)vv_n >= sizeof(vv_before) || vv_before[0] == '\0') {
        return STORE_ERR_INTERNAL;
    }
    if (change.updated_at_written) {
        st = replace_body(db, id, body, body_hash, now, serr);
        if (st != STORE_OK) {
            return st;
        }
    }
    st = maybe_revive(db, id, (EntryTimes){.now = now, .expires_at = expires_at}, device_id, serr);
    if (st != STORE_OK) {
        return st;
    }
    /* A count of the memory's tags, not sqlite3_total_changes: the event triggers write rows of
       their own (plan 31), and an ignored insert still fires them. */
    (void)snprintf(idtext, sizeof(idtext), "%lld", id);
    if (select_i64(db, k_tag_count_sql, idtext, &tags_before, NULL, 0U, serr) != 0) {
        return STORE_ERR_SQLITE;
    }
    st = union_tags(db, id, tags, ntags, serr);
    if (st != STORE_OK) {
        return st;
    }
    if (select_i64(db, k_tag_count_sql, idtext, &tags_after, NULL, 0U, serr) != 0) {
        return STORE_ERR_SQLITE;
    }
    change.tags_added = tags_after != tags_before;
    return stamp_existing_add(db, id, actor, now, device_id, vv_before, change, serr);
}

/* Keyed upsert: replace body + union tags, or insert. Sets out_id and out_action. */
static StoreStatus add_keyed(sqlite3 *db, const char *body, const char *body_hash, const char *key,
                             const char *const *tags, size_t ntags, const char *source,
                             const char *now, const char *expires_at, const char *device_id,
                             long long *out_id, StoreAddAction *out_action, StoreError *serr)
{
    StoreStatus st = STORE_OK;
    long long id = 0;

    st = find_id_by_key(db, key, &id, serr);
    if (st == STORE_OK) {
        st = reuse_existing_row(db, id, body, body_hash, tags, ntags, source, now, expires_at,
                                device_id, REUSE_REPLACE_CHANGED_BODY, serr);
        if (st != STORE_OK) {
            return st;
        }
        *out_id = id;
        *out_action = STORE_ADD_UPDATED;
        return STORE_OK;
    }
    if (st != STORE_ERR_NOT_FOUND) {
        return st;
    }
    st = insert_entry(db, body, body_hash, key, source, now, expires_at, device_id, &id, serr);
    if (st != STORE_OK) {
        return st;
    }
    st = union_tags(db, id, tags, ntags, serr);
    if (st != STORE_OK) {
        return st;
    }
    *out_id = id;
    *out_action = STORE_ADD_CREATED;
    return STORE_OK;
}

/* Keyless insert or body-hash merge. */
static StoreStatus add_keyless(sqlite3 *db, const char *body, const char *body_hash,
                               const char *const *tags, size_t ntags, const char *source,
                               const char *now, const char *expires_at, const char *device_id,
                               long long *out_id, StoreAddAction *out_action, StoreError *serr)
{
    StoreStatus st = STORE_OK;
    long long id = 0;

    st = find_keyless_by_hash(db, body_hash, &id, serr);
    if (st == STORE_OK) {
        st = reuse_existing_row(db, id, body, body_hash, tags, ntags, source, now, expires_at,
                                device_id, REUSE_KEEP_BODY, serr);
        if (st != STORE_OK) {
            return st;
        }
        *out_id = id;
        *out_action = STORE_ADD_MERGED;
        return STORE_OK;
    }
    if (st != STORE_ERR_NOT_FOUND) {
        return st;
    }
    st = insert_entry(db, body, body_hash, NULL, source, now, expires_at, device_id, &id, serr);
    if (st != STORE_OK) {
        return st;
    }
    st = union_tags(db, id, tags, ntags, serr);
    if (st != STORE_OK) {
        return st;
    }
    *out_id = id;
    *out_action = STORE_ADD_CREATED;
    return STORE_OK;
}

/* ---- memory events: what a write changed, and the outbox rows (plan 31; events.h) --------- */

/* The live links of a memory as the triggers kept them: heap strings, and the view the diff reads.
 */
typedef struct {
    char *kind;
    char *dir;
    char *other_id;
    char *other_key;
} BeforeLink;

/* One touched memory, loaded. */
typedef struct {
    Entry before;
    Entry after;
    BeforeLink *blinks;
    EventLink *lb;
    EventLink *la;
    StoreNeighbor *neighbors;
    size_t nlb;
    size_t nla;
    size_t nneighbors;
    long long change_seq;
    bool has_before;
    bool has_after;
    /* NOLINTNEXTLINE(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers) */
    char pad_[6]; /* explicit tail padding (kept -Wpadded-clean) */
} EvRow;

/* The memory before the write (NULL when new), and after it (the last one, when it is gone). */
static const Entry *ev_before_of(const EvRow *r)
{
    if (r->has_before) {
        return &r->before;
    }
    return NULL;
}

static const Entry *ev_after_of(const EvRow *r)
{
    if (r->has_after) {
        return &r->after;
    }
    return NULL;
}

/* The columns of the ev_touch row ev_before_entry reads. */
enum {
    EVB_ID = 0,
    EVB_KEY,
    EVB_BODY,
    EVB_CREATED_BY,
    EVB_UPDATED_BY,
    EVB_CREATED_AT,
    EVB_UPDATED_AT,
    EVB_EXPIRES_AT,
    EVB_DELETED_AT,
    EVB_VERSION_VECTOR,
    EVB_CHANGE_SEQ
};
enum { EV_OUTBOX_BINDS = 5 };

static void ev_row_free(EvRow *r)
{
    size_t i = 0;

    store_entry_free(&r->before);
    store_entry_free(&r->after);
    for (i = 0; i < r->nlb; i++) {
        free(r->blinks[i].kind);
        free(r->blinks[i].dir);
        free(r->blinks[i].other_id);
        free(r->blinks[i].other_key);
    }
    free(r->blinks);
    free(r->lb);
    free(r->la);
    store_neighbors_free(r->neighbors, r->nneighbors);
    memset(r, 0, sizeof(*r));
}

/* A text column, or NULL for a SQL NULL; *oom when the copy fails. */
static char *ev_col(sqlite3_stmt *stmt, int col, bool *oom)
{
    const char *text = (const char *)sqlite3_column_text(stmt, col);
    char *copy = NULL;

    if (text == NULL) {
        return NULL;
    }
    copy = dup_str(text);
    if (copy == NULL) {
        *oom = true;
    }
    return copy;
}

static int ev_prepare(Store *s, const char *sql, long long id, sqlite3_stmt **out)
{
    if (sqlite3_prepare_v2(s->db, sql, -1, out, NULL) != SQLITE_OK) {
        capture_sqlite_error(s->db, &s->last);
        return -1;
    }
    (void)sqlite3_bind_int64(*out, 1, id);
    return 0;
}

/* The two reads events_flush makes for each touched memory. Each finds its rows by an index
   (k_ev_arm_sql): a scan per memory makes a whole-bin purge quadratic. */
static const char k_ev_btags_select[] =
    "SELECT name FROM temp.ev_btags WHERE local_id = ?1 ORDER BY name COLLATE BINARY;";
/* The other memory as it was: its first image when this write touched it (a purge has already
   removed its row), else its row. */
static const char k_ev_blinks_select[] =
    "SELECT b.kind, b.dir, CASE WHEN t.had_before = 1 THEN t.id ELSE e.id END, "
    "CASE WHEN t.had_before = 1 THEN t.key ELSE e.key END "
    "FROM temp.ev_blinks b LEFT JOIN temp.ev_touch t ON t.local_id = b.other "
    "LEFT JOIN main.entries e ON e.local_id = b.other "
    "WHERE b.local_id = ?1 ORDER BY b.kind, b.dir, 3;";

#ifdef REMEMBER_TEST_HOOKS
int store_test_event_read_scans(const Store *s)
{
    const char *const reads[] = {k_ev_btags_select, k_ev_blinks_select};
    int scans = 0;
    size_t i = 0;

    if (s == NULL || s->db == NULL || !s->ev_armed) {
        return -1;
    }
    for (i = 0; i < sizeof(reads) / sizeof(reads[0]); i++) {
        sqlite3_stmt *plan = NULL;
        char *sql = sqlite3_mprintf("EXPLAIN QUERY PLAN %s", reads[i]);
        int rc = (sql != NULL) ? sqlite3_prepare_v2(s->db, sql, -1, &plan, NULL) : SQLITE_NOMEM;

        sqlite3_free(sql);
        if (rc != SQLITE_OK) {
            return -1;
        }
        while (sqlite3_step(plan) == SQLITE_ROW) {
            static const char k_scan[] = "SCAN ";
            const char *detail = (const char *)sqlite3_column_text(plan, 3);

            scans += (detail != NULL && strncmp(detail, k_scan, sizeof(k_scan) - 1U) == 0) ? 1 : 0;
        }
        (void)sqlite3_finalize(plan);
    }
    return scans;
}
#endif

/* The tags the memory had, in byte order. */
static int ev_before_tags(Store *s, long long id, Entry *out)
{
    sqlite3_stmt *stmt = NULL;
    bool oom = false;
    int step = 0;

    if (ev_prepare(s, k_ev_btags_select, id, &stmt) != 0) {
        return -1;
    }
    while ((step = sqlite3_step(stmt)) == SQLITE_ROW && !oom) {
        char **grown = (char **)realloc((void *)out->tags, (out->ntags + 1U) * sizeof(*grown));

        if (grown == NULL) {
            oom = true;
            break;
        }
        out->tags = grown;
        out->tags[out->ntags] = ev_col(stmt, 0, &oom);
        if (!oom) {
            out->ntags++;
        }
    }
    if (step != SQLITE_DONE && !oom) {
        capture_sqlite_error(s->db, &s->last);
    }
    (void)sqlite3_finalize(stmt);
    return (step == SQLITE_DONE && !oom) ? 0 : -1;
}

/* The memory as ev_touch kept it. */
static int ev_before_entry(Store *s, long long id, EvRow *r)
{
    sqlite3_stmt *stmt = NULL;
    Entry *e = &r->before;
    bool oom = false;
    int step = 0;

    if (ev_prepare(s,
                   "SELECT id, key, body, created_by, updated_by, created_at, updated_at, "
                   "expires_at, deleted_at, version_vector, change_seq FROM temp.ev_touch "
                   "WHERE local_id = ?1;",
                   id, &stmt) != 0) {
        return -1;
    }
    step = sqlite3_step(stmt);
    if (step == SQLITE_ROW) {
        e->id = id;
        e->sync_id = ev_col(stmt, EVB_ID, &oom);
        e->key = ev_col(stmt, EVB_KEY, &oom);
        e->body = ev_col(stmt, EVB_BODY, &oom);
        e->created_by = ev_col(stmt, EVB_CREATED_BY, &oom);
        e->updated_by = ev_col(stmt, EVB_UPDATED_BY, &oom);
        e->created_at = ev_col(stmt, EVB_CREATED_AT, &oom);
        e->updated_at = ev_col(stmt, EVB_UPDATED_AT, &oom);
        e->expires_at = ev_col(stmt, EVB_EXPIRES_AT, &oom);
        e->deleted_at = ev_col(stmt, EVB_DELETED_AT, &oom);
        e->version_vector = ev_col(stmt, EVB_VERSION_VECTOR, &oom);
        r->change_seq = sqlite3_column_int64(stmt, EVB_CHANGE_SEQ);
    } else {
        capture_sqlite_error(s->db, &s->last);
    }
    (void)sqlite3_finalize(stmt);
    /* A row the triggers copied from entries has every column but key and expires_at. */
    if (e->sync_id == NULL || e->body == NULL || e->created_by == NULL || e->updated_by == NULL ||
        e->created_at == NULL || e->updated_at == NULL || e->version_vector == NULL) {
        oom = true;
    }
    return (step == SQLITE_ROW && !oom && ev_before_tags(s, id, e) == 0) ? 0 : -1;
}

static int ev_before_links(Store *s, long long id, EvRow *r)
{
    sqlite3_stmt *stmt = NULL;
    bool oom = false;
    int step = 0;
    size_t i = 0;

    if (ev_prepare(s, k_ev_blinks_select, id, &stmt) != 0) {
        return -1;
    }
    while ((step = sqlite3_step(stmt)) == SQLITE_ROW && !oom) {
        BeforeLink *grown =
            (BeforeLink *)realloc((void *)r->blinks, (r->nlb + 1U) * sizeof(*grown));

        if (grown == NULL) {
            oom = true;
            break;
        }
        r->blinks = grown;
        r->blinks[r->nlb] = (BeforeLink){.kind = ev_col(stmt, 0, &oom),
                                         .dir = ev_col(stmt, 1, &oom),
                                         .other_id = ev_col(stmt, 2, &oom),
                                         .other_key = ev_col(stmt, 3, &oom)};
        r->nlb++;
    }
    if (step != SQLITE_DONE && !oom) {
        capture_sqlite_error(s->db, &s->last);
    }
    (void)sqlite3_finalize(stmt);
    r->lb = (EventLink *)malloc((r->nlb + 1U) * sizeof(*r->lb));
    if (r->lb == NULL) {
        oom = true;
    }
    for (i = 0; !oom && i < r->nlb; i++) {
        const BeforeLink *b = &r->blinks[i];

        /* A NULL from the joins: the other memory is in neither table. */
        if (b->kind == NULL || b->dir == NULL || b->other_id == NULL) {
            return -1;
        }
        r->lb[i] = (EventLink){.kind = b->kind,
                               .direction = b->dir,
                               .other_id = b->other_id,
                               .other_key = b->other_key};
    }
    return (step == SQLITE_DONE && !oom) ? 0 : -1;
}

static const char *edge_kind_token(StoreEdgeKind k);

/* A neighbor as the diff sees the link. */
static EventLink ev_link_of(const StoreNeighbor *n)
{
    const char *dir = "both";

    if (n->kind != STORE_EDGE_RELATED) {
        dir = (n->subject_id == n->from_id) ? "outgoing" : "incoming";
    }
    return (EventLink){.kind = edge_kind_token(n->kind),
                       .direction = dir,
                       .other_id = n->neighbor_sync_id,
                       .other_key = n->neighbor_key};
}

/* The row after the write, and its links (the same stubs get shows). */
static int ev_after(Store *s, long long id, const char *now, EvRow *r)
{
    StoreStatus st = load_entry_by_id(s->db, id, &r->after, &s->last);
    char idtext[ISO_TS_MIN_BUFLEN];
    size_t i = 0;

    if (st == STORE_ERR_NOT_FOUND) {
        return 0;
    }
    if (st != STORE_OK) {
        return -1;
    }
    r->has_after = true;
    (void)snprintf(idtext, sizeof(idtext), "%lld", id);
    if (select_i64(s->db, "SELECT change_seq FROM entries WHERE local_id = ?1;", idtext,
                   &r->change_seq, NULL, 0U, &s->last) != 0) {
        return -1;
    }
    if (store_list_neighbors(s, id, NULL, STORE_NEIGHBOR_ALL, now, &r->neighbors, &r->nneighbors) !=
        STORE_OK) {
        return -1;
    }
    r->la = (EventLink *)malloc((r->nneighbors + 1U) * sizeof(*r->la));
    if (r->la == NULL) {
        return -1;
    }
    for (i = 0; i < r->nneighbors; i++) {
        r->la[i] = ev_link_of(&r->neighbors[i]);
    }
    r->nla = r->nneighbors;
    return 0;
}

/* The outbox row of one event that matched: its frozen payload and its recipients. */
typedef struct {
    const EvRow *row;
    const EventDraft *draft;
    const Entry *memory;
    const char *now;
} EvInsert;

static int ev_insert_row(Store *s, EvInsert in, const char *const *matched, size_t nmatched)
{
    char event_id[STORE_DEVICE_ID_LEN + 1];
    char err_unused[1];
    char *payload = NULL;
    char *recipients = NULL;
    const char *binds[EV_OUTBOX_BINDS];
    EventStamp stamp;
    int rc = -1;

    if (s->ev_batch_id[0] == '\0' && mint_uuid_v7(s->ev_batch_id) != 0) {
        return -1;
    }
    if (mint_uuid_v7(event_id) != 0) {
        return -1;
    }
    stamp = (EventStamp){.event_id = event_id,
                         .batch_id = s->ev_batch_id,
                         .at = in.now,
                         .brain_path = s->ev.brain_path != NULL ? s->ev.brain_path : s->path,
                         .device_id = s->device_id,
                         .command = s->ev.command,
                         .cause = s->ev.cause,
                         .origin = s->ev.origin};
    payload = events_payload(&stamp, in.draft,
                             &(EventRow){.before = ev_before_of(in.row),
                                         .after = ev_after_of(in.row),
                                         .links_before = in.row->lb,
                                         .links_after = in.row->la,
                                         .nlinks_before = in.row->nlb,
                                         .nlinks_after = in.row->nla},
                             &(EventMemory){.entry = in.memory,
                                            .links = in.row->neighbors,
                                            .nlinks = in.row->nneighbors,
                                            .change_seq = in.row->change_seq});
    recipients = events_recipients_json(matched, nmatched);
    binds[0] = event_id;
    binds[1] = event_type_name(in.draft->type);
    binds[2] = payload;
    binds[3] = recipients;
    binds[4] = in.now;
    if (payload != NULL && recipients != NULL &&
        exec_bound(s->db,
                   "INSERT INTO outbox(event_id, type, payload, recipients, created_at) "
                   "VALUES (?1, ?2, ?3, ?4, ?5);",
                   binds, EV_OUTBOX_BINDS, err_unused, 0U, &s->last) == 0) {
        rc = 0;
    }
    free(payload);
    free(recipients);
    return rc;
}

/* One event: match every action, and write one outbox row when any matches. */
static int ev_emit(Store *s, const EvRow *r, const EventDraft *d, const char *now)
{
    enum { KIND_CAP = 24 };
    EventRules *rules = s->ev.rules;
    const Entry *memory = ev_after_of(r);
    const Entry *was = ev_before_of(r);
    char created_kind[KIND_CAP];
    char updated_kind[KIND_CAP];
    EventFacts facts;
    const char **matched = (const char **)malloc((rules->count + 1U) * sizeof(*matched));
    size_t nmatched = 0;
    size_t i = 0;
    int rc = -1;

    if (matched == NULL) {
        return -1;
    }
    if (memory == NULL) {
        memory = was; /* a purge: the memory is the last one there was */
    }
    (void)actor_json_kind(memory->created_by, created_kind, sizeof(created_kind));
    (void)actor_json_kind(memory->updated_by, updated_kind, sizeof(updated_kind));
    memset(&facts, 0, sizeof(facts));
    facts.tags = (const char *const *)memory->tags;
    facts.ntags = memory->ntags;
    facts.tags_before = (const char *const *)r->before.tags;
    facts.ntags_before = r->before.ntags;
    facts.has_before = r->has_before;
    facts.created_by_kind = created_kind;
    facts.updated_by_kind = updated_kind;
    facts.cause = s->ev.cause;
    facts.type = d->type;
    facts.origin = s->ev.origin;
    if (was == NULL) {
        was = memory;
    }
    facts.bin = store_bin_of(was->deleted_at, was->expires_at, now);
    facts.hooks = s->ev.hooks;
    for (i = 0; i < rules->count; i++) {
        EventMatch m = events_match(&rules->actions[i], &facts);

        if (m == EVENT_MATCH) {
            matched[nmatched++] = rules->actions[i].recipient;
        } else {
            events_count_skip(&rules->actions[i], m, d->type);
        }
    }
    if (nmatched == 0U) {
        rc = 0;
    } else if (!events_processes()) {
        s->ev_unsupported++;
        rc = 0;
    } else {
        rc = ev_insert_row(s, (EvInsert){.row = r, .draft = d, .memory = memory, .now = now},
                           matched, nmatched);
    }
    free((void *)matched);
    return rc;
}

/* The local ids a query selects (column 0), in the query's order. now binds ?1 when the query
   has one; NULL binds nothing. *ids is heap (free it); *n may be 0. 0, or -1 with s->last set. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the query, then the time it binds
static int select_local_ids(Store *s, const char *sql, const char *now, long long **ids, size_t *n)
{
    sqlite3_stmt *stmt = NULL;
    size_t cap = 0;
    int step = 0;

    *ids = NULL;
    *n = 0;
    if (sqlite3_prepare_v2(s->db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        capture_sqlite_error(s->db, &s->last);
        return -1;
    }
    if (now != NULL) {
        (void)sqlite3_bind_text(stmt, 1, now, -1, SQLITE_STATIC);
    }
    while ((step = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (*n == cap) {
            size_t ncap = cap == 0U ? (size_t)GROW_MIN_CAP : cap * 2U;
            long long *grown = (long long *)realloc(*ids, ncap * sizeof(**ids));

            if (grown == NULL) {
                step = SQLITE_NOMEM;
                break;
            }
            *ids = grown;
            cap = ncap;
        }
        (*ids)[(*n)++] = sqlite3_column_int64(stmt, 0);
    }
    if (step != SQLITE_DONE) {
        capture_sqlite_error(s->db, &s->last);
    }
    (void)sqlite3_finalize(stmt);
    if (step != SQLITE_DONE) {
        free(*ids);
        *ids = NULL;
        *n = 0;
        return -1;
    }
    return 0;
}

/* Every memory this write touched, in id order. */
static int ev_touched_ids(Store *s, long long **ids, size_t *n)
{
    return select_local_ids(s, "SELECT local_id FROM temp.ev_touch ORDER BY local_id;", NULL, ids,
                            n);
}

/* One touched memory: load it, plan its events, write the rows that match. */
static int ev_flush_one(Store *s, long long id, const char *now)
{
    EvRow row;
    EventDraft *drafts = NULL;
    size_t ndrafts = 0;
    size_t i = 0;
    int rc = -1;
    sqlite3_stmt *probe = NULL;
    bool had = false;
    int step = 0;

    memset(&row, 0, sizeof(row));
    if (ev_prepare(s, "SELECT had_before FROM temp.ev_touch WHERE local_id = ?1;", id, &probe) !=
        0) {
        return -1;
    }
    step = sqlite3_step(probe);
    if (step == SQLITE_ROW && sqlite3_column_int(probe, 0) != 0) {
        had = true;
    }
    if (step != SQLITE_ROW) {
        /* A failed read is no answer: "no image before" would make a delete look like a create. */
        capture_sqlite_error(s->db, &s->last);
    }
    (void)sqlite3_finalize(probe);
    if (step != SQLITE_ROW) {
        return -1;
    }
    row.has_before = had;
    if ((had && (ev_before_entry(s, id, &row) != 0 || ev_before_links(s, id, &row) != 0)) ||
        ev_after(s, id, now, &row) != 0) {
        goto done;
    }
    if (!events_plan(&(EventRow){.before = ev_before_of(&row),
                                 .after = ev_after_of(&row),
                                 .links_before = row.lb,
                                 .links_after = row.la,
                                 .nlinks_before = row.nlb,
                                 .nlinks_after = row.nla},
                     &drafts, &ndrafts)) {
        goto done;
    }
    rc = 0;
    for (i = 0; rc == 0 && i < ndrafts; i++) {
        rc = ev_emit(s, &row, &drafts[i], now);
    }
done:
    free(drafts);
    ev_row_free(&row);
    return rc;
}

/* Before COMMIT: one outbox row per event of this write that an enabled action matches. */
static int events_flush(Store *s)
{
    long long *ids = NULL;
    size_t n = 0;
    size_t i = 0;
    char now[ISO_TS_MIN_BUFLEN + ISO_TS_MIN_BUFLEN];
    int rc = 0;

    if (!s->ev_armed || s->ev.hooks == STORE_HOOKS_OFF) {
        return 0;
    }
    if (ev_touched_ids(s, &ids, &n) != 0 || utc_now(now, sizeof(now)) != 0) {
        free(ids);
        return -1;
    }
    for (i = 0; rc == 0 && i < n; i++) {
        rc = ev_flush_one(s, ids[i], now);
    }
    free(ids);
    return rc;
}

static int commit_write(Store *s)
{
    char err_unused[1];

    if (events_flush(s) != 0) {
        return -1;
    }
    return exec_sql(s->db, "COMMIT;", err_unused, 0U, &s->last);
}

/* ---- outbox rows for the dispatcher (plan 35). No new column. -------------------------------- */

static char *dup_or_empty(const unsigned char *text)
{
    return dup_str(text != NULL ? (const char *)text : "");
}

static void outbox_row_clear(StoreOutboxRow *row)
{
    free(row->event_id);
    free(row->type);
    free(row->payload);
    free(row->recipients);
    free(row->created_at);
    memset(row, 0, sizeof(*row));
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
StoreStatus store_outbox_list(Store *s, StoreOutboxRow **out, size_t *n)
{
    static const char k_sql[] = "SELECT rowid, event_id, type, payload, recipients, created_at "
                                "FROM outbox ORDER BY rowid;";
    sqlite3_stmt *stmt = NULL;
    StoreOutboxRow *rows = NULL;
    size_t count = 0;
    size_t cap = 0;
    int step = 0;

    if (out == NULL || n == NULL) {
        return STORE_ERR_INTERNAL;
    }
    *out = NULL;
    *n = 0;
    if (s == NULL) {
        return STORE_ERR_INTERNAL;
    }
    if (sqlite3_prepare_v2(s->db, k_sql, -1, &stmt, NULL) != SQLITE_OK) {
        capture_sqlite_error(s->db, &s->last);
        return STORE_ERR_SQLITE;
    }
    while ((step = sqlite3_step(stmt)) == SQLITE_ROW) {
        StoreOutboxRow *grown = NULL;

        if (count == cap) {
            size_t ncap = cap == 0U ? (size_t)GROW_MIN_CAP : cap * 2U;

            grown = (StoreOutboxRow *)realloc(rows, ncap * sizeof(*rows));
            if (grown == NULL) {
                step = SQLITE_NOMEM; // coverage: ignore - OOM growing the outbox list
                break;
            }
            rows = grown;
            cap = ncap;
        }
        memset(&rows[count], 0, sizeof(rows[count]));
        rows[count].rowid = sqlite3_column_int64(stmt, 0);
        rows[count].event_id = dup_or_empty(sqlite3_column_text(stmt, 1));
        rows[count].type = dup_or_empty(sqlite3_column_text(stmt, 2));
        rows[count].payload = dup_or_empty(sqlite3_column_text(stmt, 3));
        rows[count].recipients = dup_or_empty(sqlite3_column_text(stmt, 4));
        // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
        rows[count].created_at = dup_or_empty(sqlite3_column_text(stmt, 5));
        if (rows[count].event_id == NULL || rows[count].type == NULL ||
            rows[count].payload == NULL || rows[count].recipients == NULL ||
            rows[count].created_at == NULL) {
            outbox_row_clear(&rows[count]); // coverage: ignore - OOM copying an outbox row
            step = SQLITE_NOMEM;            // coverage: ignore - OOM copying an outbox row
            break;
        }
        count++;
    }
    (void)sqlite3_finalize(stmt);
    if (step != SQLITE_DONE) {
        size_t i = 0;

        if (step != SQLITE_NOMEM) {
            capture_sqlite_error(s->db, &s->last);
        }
        for (i = 0; i < count; i++) {
            outbox_row_clear(&rows[i]);
        }
        free(rows);
        return step == SQLITE_NOMEM ? STORE_ERR_OOM : STORE_ERR_SQLITE;
    }
    *out = rows;
    *n = count;
    return STORE_OK;
}

void store_outbox_free(StoreOutboxRow *rows, size_t n)
{
    size_t i = 0;

    if (rows == NULL) {
        return;
    }
    for (i = 0; i < n; i++) {
        outbox_row_clear(&rows[i]);
    }
    free(rows);
}

/* One outbox write of the dispatcher. It is not a write of the call, and the call's own commit is
   already done, so commit_check isn't asked. */
static StoreStatus outbox_exec(Store *s, const char *sql, const char *const *binds, int nbinds)
{
    char err_unused[1];
    int rc = 0;

    (void)sqlite3_commit_hook(s->db, NULL, NULL);
    rc = exec_bound(s->db, sql, binds, nbinds, err_unused, 0U, &s->last);
    watch_commits(s, s->db);
    return rc == 0 ? STORE_OK : STORE_ERR_SQLITE;
}

StoreStatus store_outbox_set_recipients(Store *s, const char *event_id, const char *recipients)
{
    const char *binds[2];

    if (s == NULL || event_id == NULL || recipients == NULL) {
        return STORE_ERR_INTERNAL;
    }
    binds[0] = recipients;
    binds[1] = event_id;
    return outbox_exec(s, "UPDATE outbox SET recipients = ?1 WHERE event_id = ?2;", binds, 2);
}

StoreStatus store_outbox_delete(Store *s, const char *event_id)
{
    const char *binds[1];

    if (s == NULL || event_id == NULL) {
        return STORE_ERR_INTERNAL;
    }
    binds[0] = event_id;
    return outbox_exec(s, "DELETE FROM outbox WHERE event_id = ?1;", binds, 1);
}

StoreStatus store_set_events(Store *s, const StoreEvents *cfg)
{
    char err_unused[1];
    size_t i = 0;
    int rc = 0;

    s->ev = *cfg;
    s->ev_batch_id[0] = '\0';
    s->ev_unsupported = 0;
    s->ev_armed = false;
    if (cfg->rules == NULL || cfg->rules->count == 0U || !store_is_writable(s)) {
        return STORE_OK;
    }
    /* Temp tables and triggers write nothing to the brain, so commit_check isn't asked. */
    (void)sqlite3_commit_hook(s->db, NULL, NULL);
    for (i = 0; rc == 0 && i < sizeof(k_ev_arm_sql) / sizeof(k_ev_arm_sql[0]); i++) {
        rc = exec_sql(s->db, k_ev_arm_sql[i], err_unused, 0U, &s->last);
    }
    watch_commits(s, s->db);
    if (rc != 0) {
        return STORE_ERR_SQLITE;
    }
    s->ev_armed = true;
    return STORE_OK;
}

void store_set_event_hooks(Store *s, StoreHooks hooks)
{
    s->ev.hooks = hooks;
}

size_t store_events_unsupported(const Store *s)
{
    return s->ev_unsupported;
}

/* ---- the expiry sweep (plan 32; specs/EVENTS.md "Expiry") ------------------------------- */

/* A row the sweep marks (H-1.5): not deleted, due at ?1, and not marked yet. */
#define K_SWEEP_DUE                                                                                \
    "deleted_at IS NULL AND expires_at IS NOT NULL AND expires_at <= ?1 AND expired_at IS NULL"

/* One memory.expired event for each row the sweep marked, in id order. */
static int sweep_emit(Store *s, const long long *ids, size_t n, const char *now)
{
    size_t i = 0;
    int rc = 0;

    for (i = 0; rc == 0 && i < n; i++) {
        EvRow row;

        memset(&row, 0, sizeof(row));
        rc = ev_after(s, ids[i], now, &row);
        if (rc == 0) {
            rc = ev_emit(s, &row, &(EventDraft){.type = EVENT_EXPIRED}, now);
        }
        ev_row_free(&row);
    }
    return rc;
}

/* The marking and its events, inside the write transaction. 0, or -1 with s->last set. */
static int sweep_mark(Store *s, const char *now, long long **ids, size_t *n)
{
    char err_unused[1];
    const char *binds[1] = {now};

    if (select_local_ids(s, "SELECT local_id FROM entries WHERE " K_SWEEP_DUE " ORDER BY local_id;",
                         now, ids, n) != 0 ||
        exec_bound(s->db, "UPDATE entries SET expired_at = ?1 WHERE " K_SWEEP_DUE ";", binds, 1,
                   err_unused, 0U, &s->last) != 0) {
        return -1;
    }
    if (s->ev_armed && s->ev.hooks != STORE_HOOKS_OFF) {
        /* The triggers kept every marked row as a touched memory; none changed a field. */
        if (exec_sql(s->db, k_ev_reset_sql, err_unused, 0U, &s->last) != 0) {
            return -1;
        }
        return sweep_emit(s, *ids, *n, now);
    }
    return 0;
}

StoreStatus store_sweep(Store *s, const char *now, size_t *out_marked)
{
    long long *ids = NULL;
    size_t n = 0;
    StoreStatus st = STORE_OK;

    if (s == NULL || s->db == NULL || now == NULL || out_marked == NULL) {
        return STORE_ERR_INTERNAL;
    }
    *out_marked = 0U;
    if (s->schema_too_new) {
        return STORE_ERR_SCHEMA_TOO_NEW;
    }
    /* A read first: most commands find nothing due, and then take no write lock. */
    if (select_local_ids(s, "SELECT local_id FROM entries WHERE " K_SWEEP_DUE " LIMIT 1;", now,
                         &ids, &n) != 0) {
        return STORE_ERR_SQLITE;
    }
    free(ids);
    if (n == 0U) {
        return STORE_OK;
    }
    st = begin_write(s);
    if (st != STORE_OK) {
        return st;
    }
    ids = NULL;
    /* Another process may have marked them since the read: the ids are the ones marked now. */
    if (sweep_mark(s, now, &ids, &n) != 0 || commit_write(s) != 0) {
        free(ids);
        rollback_quiet(s->db);
        return STORE_ERR_SQLITE;
    }
    free(ids);
    *out_marked = n;
    return STORE_OK;
}

StoreStatus store_add(Store *s, const char *body, const char *body_hash, const char *key_or_null,
                      const char *const *tags, size_t ntags, const char *actor,
                      const char *expires_at, const char *now, StoreAddAction *out_action,
                      Entry *out_entry)
{
    long long id = 0;
    StoreAddAction action = STORE_ADD_CREATED;
    StoreStatus st = STORE_OK;

    if (s == NULL || s->db == NULL || s->device_id == NULL || body == NULL || body_hash == NULL ||
        actor == NULL || now == NULL || out_action == NULL || out_entry == NULL) {
        return STORE_ERR_INTERNAL;
    }
    if (ntags > 0U && tags == NULL) {
        return STORE_ERR_INTERNAL;
    }
    st = begin_write(s);
    if (st != STORE_OK) {
        return st;
    }

    if (key_or_null != NULL) {
        st = add_keyed(s->db, body, body_hash, key_or_null, tags, ntags, actor, now, expires_at,
                       s->device_id, &id, &action, &s->last);
    } else {
        st = add_keyless(s->db, body, body_hash, tags, ntags, actor, now, expires_at, s->device_id,
                         &id, &action, &s->last);
    }
    if (st != STORE_OK) {
        goto fail;
    }

    st = fts_resync(s->db, id, &s->last);
    if (st != STORE_OK) {
        goto fail;
    }
    if (commit_write(s) != 0) {
        st = STORE_ERR_SQLITE;
        goto fail;
    }

    /* The write is already durable past COMMIT; a failure here (e.g. OOM while
       snapshotting the row for output) reports error but does not lose data. */
    st = load_entry_by_id(s->db, id, out_entry, &s->last);
    if (st != STORE_OK) {
        return st;
    }
    *out_action = action;
    return STORE_OK;

fail:
    rollback_quiet(s->db);
    return st;
}

StoreStatus store_get(Store *s, long long id, StoreBin bin, const char *now, Entry *out_entry)
{
    if (s == NULL || s->db == NULL || out_entry == NULL) {
        return STORE_ERR_INTERNAL;
    }
    memset(&s->last, 0, sizeof(s->last));
    return load_then_check_bin(s->db, id, NULL, NULL, bin, now, out_entry, &s->last);
}

StoreStatus store_get_by_key(Store *s, const char *key, StoreBin bin, const char *now,
                             Entry *out_entry)
{
    if (s == NULL || s->db == NULL || key == NULL || out_entry == NULL) {
        return STORE_ERR_INTERNAL;
    }
    memset(&s->last, 0, sizeof(s->last));
    return load_then_check_bin(s->db, 0, key, NULL, bin, now, out_entry, &s->last);
}

StoreStatus store_get_by_sync_id(Store *s, const char *sync_id, StoreBin bin, const char *now,
                                 Entry *out_entry)
{
    if (s == NULL || s->db == NULL || sync_id == NULL || out_entry == NULL) {
        return STORE_ERR_INTERNAL;
    }
    memset(&s->last, 0, sizeof(s->last));
    return load_then_check_bin(s->db, 0, NULL, sync_id, bin, now, out_entry, &s->last);
}

void store_tags_free(TagCount *tags, size_t count)
{
    size_t i = 0;

    if (tags == NULL) {
        return;
    }
    for (i = 0; i < count; i++) {
        free(tags[i].name);
    }
    free(tags);
}

StoreStatus store_tags(Store *s, StoreBin bin, const char *now, TagCount **out_tags,
                       size_t *out_count)
{
    sqlite3_stmt *stmt = NULL;
    TagCount *rows = NULL;
    size_t n = 0U;
    size_t cap = 0U;
    int rc = 0;
    const char *sql = NULL;

    if (s == NULL || s->db == NULL || now == NULL || out_tags == NULL || out_count == NULL) {
        return STORE_ERR_INTERNAL;
    }
    *out_tags = NULL;
    *out_count = 0U;

    /* INNER JOIN: a tag with no links (never expected — orphans are GC'd) is
       simply absent, which is the desired "only tags in use" result. Bin filter
       is on entries so counts match list/search. */
    if (bin == STORE_BIN_EXPIRED) {
        sql = "SELECT t.name, COUNT(et.entry_id) FROM tags t "
              "JOIN entry_tags et ON et.tag_id = t.id "
              "JOIN entries e ON e.local_id = et.entry_id "
              "WHERE e.deleted_at IS NULL AND e.expires_at IS NOT NULL AND e.expires_at <= ?1 "
              "GROUP BY t.id ORDER BY t.name COLLATE BINARY;";
    } else if (bin == STORE_BIN_DELETED) {
        sql = "SELECT t.name, COUNT(et.entry_id) FROM tags t "
              "JOIN entry_tags et ON et.tag_id = t.id "
              "JOIN entries e ON e.local_id = et.entry_id "
              "WHERE e.deleted_at IS NOT NULL "
              "GROUP BY t.id ORDER BY t.name COLLATE BINARY;";
    } else {
        sql = "SELECT t.name, COUNT(et.entry_id) FROM tags t "
              "JOIN entry_tags et ON et.tag_id = t.id "
              "JOIN entries e ON e.local_id = et.entry_id "
              "WHERE e.deleted_at IS NULL AND (e.expires_at IS NULL OR e.expires_at > ?1) "
              "GROUP BY t.id ORDER BY t.name COLLATE BINARY;";
    }
    memset(&s->last, 0, sizeof(s->last));
    rc = sqlite3_prepare_v2(s->db, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(s->db, &s->last);
        return STORE_ERR_SQLITE;
    }
    if (bin != STORE_BIN_DELETED) {
        (void)sqlite3_bind_text(stmt, 1, now, -1, SQLITE_STATIC);
    }

    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        const char *name = (const char *)sqlite3_column_text(stmt, 0);
        char *copy = NULL;

        if (name == NULL) {
            continue;
        }
        copy = dup_str(name);
        if (copy == NULL) {
            store_tags_free(rows, n);
            (void)sqlite3_finalize(stmt);
            return STORE_ERR_OOM;
        }
        if (n == cap) {
            size_t ncap = (cap == 0U) ? (size_t)GROW_MIN_CAP : cap * 2U;
            TagCount *grown = (TagCount *)realloc((void *)rows, ncap * sizeof(*grown));
            if (grown == NULL) {
                free(copy);
                store_tags_free(rows, n);
                (void)sqlite3_finalize(stmt);
                return STORE_ERR_OOM;
            }
            rows = grown;
            cap = ncap;
        }
        rows[n].name = copy;
        rows[n].count = sqlite3_column_int64(stmt, 1);
        n++;
    }
    if (rc != SQLITE_DONE) {
        capture_sqlite_error(s->db, &s->last);
        (void)sqlite3_finalize(stmt);
        store_tags_free(rows, n);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_finalize(stmt);
    *out_tags = rows;
    *out_count = n;
    return STORE_OK;
}

static void free_entry_rows(Entry *rows, size_t n)
{
    size_t i = 0;
    for (i = 0; i < n; i++) {
        store_entry_free(&rows[i]);
    }
    free(rows);
}

static StoreStatus list_append_row(sqlite3 *db, sqlite3_stmt *sel, Entry **rows, size_t *n,
                                   size_t *cap, StoreError *serr)
{
    Entry e;
    StoreStatus st = fill_entry_from_row(db, sel, &e, serr);
    Entry *grown = NULL;

    if (st != STORE_OK) {
        return st;
    }
    if (*n == *cap) {
        size_t ncap = (*cap == 0U) ? (size_t)GROW_MIN_CAP : (*cap * 2U);
        grown = (Entry *)realloc((void *)*rows, ncap * sizeof(*grown));
        if (grown == NULL) {
            store_entry_free(&e);
            return STORE_ERR_OOM;
        }
        *rows = grown;
        *cap = ncap;
    }
    (*rows)[*n] = e;
    (*n)++;
    return STORE_OK;
}

/* Append " AND col = ?N" and push bind; -1 on OOM/truncation/bind cap. */
static int list_append_eq(char *sql, size_t sql_cap, size_t *pos, int *nbinds,
                          const char **bind_text, size_t bind_cap, SqlEq clause)
{
    int n = 0;

    if (clause.value == NULL) {
        return 0;
    }
    if ((size_t)*nbinds >= bind_cap) {
        return -1;
    }
    n = snprintf(sql + *pos, sql_cap - *pos, " AND e.%s = ?%d", clause.col, *nbinds + 1);
    if (n < 0 || (size_t)n >= sql_cap - *pos) {
        return -1;
    }
    *pos += (size_t)n;
    bind_text[(*nbinds)++] = clause.value;
    return 0;
}

static int list_append_tag_exists(char *sql, size_t sql_cap, size_t *pos, int *nbinds,
                                  const char **bind_text, size_t bind_cap, const char *tag)
{
    int n = 0;

    if (tag == NULL) {
        return 0;
    }
    if ((size_t)*nbinds >= bind_cap) {
        return -1;
    }
    n = snprintf(sql + *pos, sql_cap - *pos,
                 " AND EXISTS (SELECT 1 FROM entry_tags et"
                 " JOIN tags tg ON tg.id = et.tag_id"
                 " WHERE et.entry_id = e.local_id AND tg.name = ?%d)",
                 *nbinds + 1);
    if (n < 0 || (size_t)n >= sql_cap - *pos) {
        return -1;
    }
    *pos += (size_t)n;
    bind_text[(*nbinds)++] = tag;
    return 0;
}

/*
 * Append shared list/search filter ANDs (source, key, tag EXISTS) at *pos / *nbinds.
 * Tags are AND'd via EXISTS subqueries (one per tag). Returns -1 if truncated.
 */
/* The clause of one set of bins (ListQuery.bin_mask), with placeholder the number of now's ?N.
   Live and Expired together are every row that is not deleted, and all three are every row:
   neither reads the clock. Returns snprintf's count; *needs_now says the clause reads ?placeholder.
 */
// NOLINTBEGIN(bugprone-easily-swappable-parameters)
static int bin_clause(unsigned mask, int placeholder, char *sql, size_t cap, bool *needs_now)
// NOLINTEND(bugprone-easily-swappable-parameters)
{
    /* What comes before and after the number of now's ?N in a clause that reads the clock. */
    static const char k_expired[] =
        " AND e.deleted_at IS NULL AND e.expires_at IS NOT NULL AND e.expires_at <= ?";
    static const char k_live_deleted[] =
        " AND (e.deleted_at IS NOT NULL OR e.expires_at IS NULL OR e.expires_at > ?";
    static const char k_expired_deleted[] = " AND (e.deleted_at IS NOT NULL OR e.expires_at <= ?";
    static const char k_live[] =
        " AND e.deleted_at IS NULL AND (e.expires_at IS NULL OR e.expires_at > ?";

    *needs_now = true;
    switch (mask) {
    case STORE_BIN_BIT(STORE_BIN_LIVE) | STORE_BIN_BIT(STORE_BIN_EXPIRED) |
        STORE_BIN_BIT(STORE_BIN_DELETED):
        *needs_now = false;
        return snprintf(sql, cap, "%s", "");
    case STORE_BIN_BIT(STORE_BIN_LIVE) | STORE_BIN_BIT(STORE_BIN_EXPIRED):
        *needs_now = false;
        return snprintf(sql, cap, " AND e.deleted_at IS NULL");
    case STORE_BIN_BIT(STORE_BIN_DELETED):
        *needs_now = false;
        return snprintf(sql, cap, " AND e.deleted_at IS NOT NULL");
    case STORE_BIN_BIT(STORE_BIN_EXPIRED):
        return snprintf(sql, cap, "%s%d", k_expired, placeholder);
    case STORE_BIN_BIT(STORE_BIN_LIVE) | STORE_BIN_BIT(STORE_BIN_DELETED):
        return snprintf(sql, cap, "%s%d)", k_live_deleted, placeholder);
    case STORE_BIN_BIT(STORE_BIN_EXPIRED) | STORE_BIN_BIT(STORE_BIN_DELETED):
        return snprintf(sql, cap, "%s%d)", k_expired_deleted, placeholder);
    default:
        return snprintf(sql, cap, "%s%d)", k_live, placeholder);
    }
}

/* Append the bin AND: the bins of q (one, or the several a request named), reading now once.
   Returns -1 if truncated, or when a clause needs now and there is none. */
// NOLINTBEGIN(bugprone-easily-swappable-parameters)
static int list_append_bin(char *sql, size_t sql_cap, size_t *pos, int *nbinds,
                           const char **bind_text, size_t bind_cap, const ListQuery *q,
                           const char *now)
// NOLINTEND(bugprone-easily-swappable-parameters)
{
    unsigned mask = q->bin_mask != 0U ? q->bin_mask : STORE_BIN_BIT(q->bin);
    bool needs_now = false;
    int n = bin_clause(mask, *nbinds + 1, sql + *pos, sql_cap - *pos, &needs_now);

    if (n < 0 || (size_t)n >= sql_cap - *pos ||
        (needs_now && (now == NULL || (size_t)*nbinds >= bind_cap))) {
        return -1;
    }
    *pos += (size_t)n;
    if (needs_now) {
        bind_text[(*nbinds)++] = now;
    }
    return 0;
}

/*
 * The only map from a list sort to a column name. List order and list
 * since/until both use it. Search ignores ListQuery.sort and always uses
 * updated_at (E5.3).
 * NULL is an unknown sort (programmer error).
 */
static const char *list_sort_column(StoreSort sort)
{
    switch (sort) {
    case STORE_SORT_UPDATED:
        return "updated_at";
    case STORE_SORT_CREATED:
        return "created_at";
    default:
        return NULL;
    }
}

/* One bound. inclusive is >= (since); the other side is < (until). NULL skips.
   column is a fixed name (list_sort_column, or updated_at for search). The
   timestamp is bound, never pasted. */
static int list_append_cmp(char *sql, size_t sql_cap, size_t *pos, int *nbinds,
                           const char **bind_text, size_t bind_cap, const char *column,
                           bool inclusive, const char *value)
{
    int n = 0;

    if (value == NULL) {
        return 0;
    }
    if ((size_t)*nbinds >= bind_cap) {
        return -1;
    }
    if (inclusive) {
        n = snprintf(sql + *pos, sql_cap - *pos, " AND e.%s >= ?%d", column, *nbinds + 1);
    } else {
        n = snprintf(sql + *pos, sql_cap - *pos, " AND e.%s < ?%d", column, *nbinds + 1);
    }
    if (n < 0 || (size_t)n >= sql_cap - *pos) {
        return -1;
    }
    *pos += (size_t)n;
    bind_text[(*nbinds)++] = value;
    return 0;
}

/* Kind token (unknown means human) or canonical actor JSON, into out. NULL is human. */
static StoreStatus actor_resolve(const char *in, char *out, size_t cap)
{
    const char *kind = (in == NULL || in[0] == '\0') ? "human" : in;

    if (in != NULL && in[0] == '{') {
        if (actor_json_store_to_canonical(in, out, cap)) {
            return STORE_OK;
        }
        return STORE_ERR_INTERNAL;
    }
    if (strcmp(kind, "unknown") == 0) {
        kind = "human";
    }
    return actor_json((Actor){.kind = kind}, out, cap) == ACTOR_OK ? STORE_OK : STORE_ERR_INTERNAL;
}

static int list_append_filters(const ListQuery *q, char *sql, size_t sql_cap, size_t *pos,
                               int *nbinds, const char **bind_text, size_t bind_cap,
                               const char *time_column)
{
    size_t t = 0;

    if (q == NULL || sql == NULL || pos == NULL || nbinds == NULL || bind_text == NULL) {
        return -1;
    }
    if (list_append_eq(sql, sql_cap, pos, nbinds, bind_text, bind_cap,
                       (SqlEq){.col = K_CREATED_KIND_COL, .value = q->created_by}) != 0 ||
        list_append_eq(sql, sql_cap, pos, nbinds, bind_text, bind_cap,
                       (SqlEq){.col = K_UPDATED_KIND_COL, .value = q->updated_by}) != 0 ||
        list_append_eq(sql, sql_cap, pos, nbinds, bind_text, bind_cap,
                       (SqlEq){.col = "key", .value = q->key}) != 0) {
        return -1;
    }
    for (t = 0; t < q->ntags; t++) {
        const char *tag = (q->tags != NULL) ? q->tags[t] : NULL;
        if (list_append_tag_exists(sql, sql_cap, pos, nbinds, bind_text, bind_cap, tag) != 0) {
            return -1;
        }
    }
    if (list_append_cmp(sql, sql_cap, pos, nbinds, bind_text, bind_cap, time_column, true,
                        q->since) != 0) {
        return -1;
    }
    return list_append_cmp(sql, sql_cap, pos, nbinds, bind_text, bind_cap, time_column, false,
                           q->until);
}

/*
 * Build list WHERE clause fragments and bind params.
 * sql_out must be large enough (caller-sized); returns -1 if truncated.
 */
static int list_build_where(const ListQuery *q, const char *now, const char *time_column, char *sql,
                            size_t sql_cap, int *out_nbinds, const char **bind_text,
                            size_t bind_cap)
{
    size_t pos = 0U;
    int nbinds = 0;
    int n = 0;

    if (q == NULL || now == NULL || time_column == NULL || sql == NULL || sql_cap == 0U ||
        out_nbinds == NULL || bind_text == NULL) {
        return -1;
    }
    n = snprintf(sql, sql_cap, " WHERE 1=1");
    if (n < 0 || (size_t)n >= sql_cap) {
        return -1;
    }
    pos = (size_t)n;

    if (list_append_filters(q, sql, sql_cap, &pos, &nbinds, bind_text, bind_cap, time_column) !=
        0) {
        return -1;
    }
    if (list_append_bin(sql, sql_cap, &pos, &nbinds, bind_text, bind_cap, q, now) != 0) {
        return -1;
    }
    *out_nbinds = nbinds;
    return 0;
}

/*
 * Search WHERE: FTS MATCH on entries_fts (table name required: FTS5 rejects
 * aliases for MATCH/bm25), then the same entry filters as list. Slot 1 is q
 * (the ORDER BY reads it), slot 2 the MATCH text; filters continue from 3.
 * The COUNT statement does not read ?1, but binding it is still in range
 * because ?2 makes the parameter count at least 2.
 */
typedef struct {
    const char *q;     /* ?1 */
    const char *match; /* ?2 */
} SearchBinds;

static int search_build_where(const ListQuery *f, SearchBinds b, const char *now, char *sql,
                              size_t sql_cap, int *out_nbinds, const char **bind_text,
                              size_t bind_cap)
{
    size_t pos = 0U;
    int nbinds = 0;
    int n = 0;

    n = snprintf(sql, sql_cap, " WHERE entries_fts MATCH ?2");
    if (n < 0 || (size_t)n >= sql_cap) {
        return -1;
    }
    pos = (size_t)n;
    bind_text[0] = b.q;
    bind_text[1] = b.match;
    nbinds = 2;

    /* Search ignores ListQuery.sort: since/until are on updated_at (E5.3). */
    if (list_append_filters(f, sql, sql_cap, &pos, &nbinds, bind_text, bind_cap, "updated_at") !=
        0) {
        return -1;
    }
    if (list_append_bin(sql, sql_cap, &pos, &nbinds, bind_text, bind_cap, f, now) != 0) {
        return -1;
    }
    *out_nbinds = nbinds;
    return 0;
}

/* Error map for list and search statements: every failure is a database error. */
static StoreStatus store_status_plain(sqlite3 *db, StoreError *serr)
{
    capture_sqlite_error(db, serr);
    return STORE_ERR_SQLITE;
}

static StoreStatus list_bind_texts(sqlite3_stmt *stmt, const char **bind_text, int nbinds,
                                   StoreError *serr)
{
    int i = 0;
    for (i = 0; i < nbinds; i++) {
        if (sqlite3_bind_text(stmt, i + 1, bind_text[i], -1, SQLITE_STATIC) != SQLITE_OK) {
            capture_sqlite_error(sqlite3_db_handle(stmt), serr);
            return STORE_ERR_SQLITE;
        }
    }
    return STORE_OK;
}

/* Enough for source + key + many tag EXISTS clauses. */
enum { LIST_SQL_CAP = 8192 };
enum { LIST_BIND_CAP = 64 };
_Static_assert(LIST_BIND_CAP >= 2, "search binds q and the MATCH text ahead of the filters");

/* Bind the SELECT window. after_at NULL is the first page: limit sits at
   ?nbinds+1. A keyset binds the timestamp twice and the local id, then limit
   at ?nbinds+4. The COUNT statement does not receive these binds.
   nbinds counts the text binds already placed; fetch is the row window. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
static StoreStatus bind_page_window(sqlite3_stmt *sel, int nbinds, size_t fetch,
                                    const char *after_at, long long after_local_id,
                                    StoreError *serr)
{
    int limit_index = nbinds + 1;

    if (after_at != NULL) {
        if (sqlite3_bind_text(sel, nbinds + 1, after_at, -1, SQLITE_STATIC) != SQLITE_OK ||
            sqlite3_bind_text(sel, nbinds + 2, after_at, -1, SQLITE_STATIC) != SQLITE_OK ||
            sqlite3_bind_int64(sel, nbinds + 3, (sqlite3_int64)after_local_id) != SQLITE_OK) {
            capture_sqlite_error(sqlite3_db_handle(sel), serr);
            return STORE_ERR_SQLITE;
        }
        limit_index = nbinds + 4;
    }
    if (sqlite3_bind_int64(sel, limit_index, (sqlite3_int64)fetch) != SQLITE_OK) {
        capture_sqlite_error(sqlite3_db_handle(sel), serr);
        return STORE_ERR_SQLITE;
    }
    return STORE_OK;
}

/* Drop rows past limit. One extra row means another page exists. */
static bool trim_page(Entry *rows, size_t *n, size_t limit, bool probe)
{
    if (!probe || *n <= limit) {
        return false;
    }
    while (*n > limit) {
        *n -= 1U;
        store_entry_free(&rows[*n]);
    }
    return true;
}

/*
 * Bind filters, run the COUNT statement then the paged SELECT the caller built,
 * and collect rows. Split into two statements rather than one query: a single
 * COUNT(*) OVER() would ride on the result rows, so it reports no total whenever
 * the page is empty, breaking the "total is the unpaged count" contract. Callers
 * run this inside one read transaction so both statements see one snapshot.
 * The keyset, when after_at is set, is on the SELECT only. Fetch limit+1 and
 * drop the extra row so has_more does not need a second count. Any failed
 * prepare/step is a database error.
 * nbinds is the text-bind count; limit is the page size.
 */
static PageResult run_count_and_page(sqlite3 *db, const char *count_sql, const char *select_sql,
                                     // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
                                     const char **bind_text, int nbinds, size_t limit,
                                     const char *after_at, long long after_local_id,
                                     StoreError *serr)
{
    sqlite3_stmt *count_stmt = NULL;
    sqlite3_stmt *sel = NULL;
    Entry *rows = NULL;
    size_t n = 0U;
    size_t cap = 0U;
    size_t total = 0U;
    int rc = 0;
    bool probe = false;
    size_t fetch = limit;
    StoreStatus st = STORE_OK;

    if (limit > 0U && limit < SIZE_MAX) {
        probe = true;
        fetch = limit + 1U;
    }

    rc = sqlite3_prepare_v2(db, count_sql, -1, &count_stmt, NULL);
    if (rc != SQLITE_OK) {
        return (PageResult){.st = store_status_plain(db, serr)};
    }
    st = list_bind_texts(count_stmt, bind_text, nbinds, serr);
    if (st != STORE_OK) {
        (void)sqlite3_finalize(count_stmt);
        return (PageResult){.st = st};
    }
    rc = sqlite3_step(count_stmt);
    if (rc != SQLITE_ROW) {
        st = store_status_plain(db, serr);
        (void)sqlite3_finalize(count_stmt);
        return (PageResult){.st = st};
    }
    total = (size_t)sqlite3_column_int64(count_stmt, 0);
    (void)sqlite3_finalize(count_stmt);

    rc = sqlite3_prepare_v2(db, select_sql, -1, &sel, NULL);
    if (rc != SQLITE_OK) {
        return (PageResult){.st = store_status_plain(db, serr)};
    }
    st = list_bind_texts(sel, bind_text, nbinds, serr);
    if (st != STORE_OK) {
        (void)sqlite3_finalize(sel);
        return (PageResult){.st = st};
    }
    st = bind_page_window(sel, nbinds, fetch, after_at, after_local_id, serr);
    if (st != STORE_OK) {
        (void)sqlite3_finalize(sel);
        return (PageResult){.st = st};
    }

    while ((rc = sqlite3_step(sel)) == SQLITE_ROW) {
        st = list_append_row(db, sel, &rows, &n, &cap, serr);
        if (st != STORE_OK) {
            free_entry_rows(rows, n);
            (void)sqlite3_finalize(sel);
            return (PageResult){.st = st};
        }
    }
    if (rc != SQLITE_DONE) {
        st = store_status_plain(db, serr);
        free_entry_rows(rows, n);
        (void)sqlite3_finalize(sel);
        return (PageResult){.st = st};
    }
    (void)sqlite3_finalize(sel);
    {
        bool has_more = trim_page(rows, &n, limit, probe);

        return (PageResult){
            .st = STORE_OK, .entries = rows, .count = n, .total = total, .has_more = has_more};
    }
}

/*
 * List: page ordered by the sort column DESC, then id DESC. count_sql/select_sql
 * pad LIST_SQL_CAP for the fixed SELECT column list + ORDER BY + keyset + LIMIT
 * that frame where_sql.
 */
static PageResult list_query_exec(sqlite3 *db, const ListQuery *q, const char *now,
                                  StoreError *serr)
{
    /* Headroom beyond where_sql for the COUNT / SELECT framing (columns,
       ORDER BY, the keyset, LIMIT) wrapped around it. */
    enum { COUNT_FRAME_MARGIN = 64, SELECT_FRAME_MARGIN = 256 };
    char where_sql[LIST_SQL_CAP];
    char count_sql[(size_t)LIST_SQL_CAP + (size_t)COUNT_FRAME_MARGIN];
    char select_sql[(size_t)LIST_SQL_CAP + (size_t)SELECT_FRAME_MARGIN];
    const char *bind_text[LIST_BIND_CAP];
    const char *column = list_sort_column(q->sort);
    int nbinds = 0;
    int sn = 0;

    if (column == NULL) {
        return (PageResult){.st = STORE_ERR_INTERNAL};
    }
    if (list_build_where(q, now, column, where_sql, sizeof(where_sql), &nbinds, bind_text,
                         LIST_BIND_CAP) != 0) {
        return (PageResult){.st = STORE_ERR_INTERNAL};
    }
    sn = snprintf(count_sql, sizeof(count_sql), "SELECT COUNT(*) FROM entries e%s;", where_sql);
    if (sn < 0 || (size_t)sn >= sizeof(count_sql)) {
        return (PageResult){.st = STORE_ERR_INTERNAL};
    }
    if (q->after_at != NULL) {
        sn = snprintf(select_sql, sizeof(select_sql),
                      "SELECT " K_ENTRY_COLS " "
                      "FROM entries e%s AND (e.%s < ?%d OR (e.%s = ?%d AND e.local_id < ?%d)) "
                      "ORDER BY e.%s DESC, e.local_id DESC LIMIT ?%d;",
                      where_sql, column, nbinds + 1, column, nbinds + 2, nbinds + 3, column,
                      nbinds + 4);
    } else {
        sn = snprintf(select_sql, sizeof(select_sql),
                      "SELECT " K_ENTRY_COLS " "
                      "FROM entries e%s ORDER BY e.%s DESC, e.local_id DESC LIMIT ?%d;",
                      where_sql, column, nbinds + 1);
    }
    if (sn < 0 || (size_t)sn >= sizeof(select_sql)) {
        return (PageResult){.st = STORE_ERR_INTERNAL};
    }
    return run_count_and_page(db, count_sql, select_sql, bind_text, nbinds, q->limit, q->after_at,
                              q->after_local_id, serr);
}

PageResult store_list(Store *s, const ListQuery *q, const char *now)
{
    char err_unused[1];
    PageResult page = {.st = STORE_OK};

    if (s == NULL || s->db == NULL || q == NULL || now == NULL) {
        return (PageResult){.st = STORE_ERR_INTERNAL};
    }

    /* One read transaction: COUNT and the paged SELECT see the same snapshot, so
       total and the page cannot disagree if a writer commits mid-list. */
    memset(&s->last, 0, sizeof(s->last));
    if (exec_sql(s->db, "BEGIN;", err_unused, 0U, &s->last) != 0) {
        return (PageResult){.st = STORE_ERR_SQLITE};
    }
    /* cppcheck-suppress redundantInitialization */
    page = list_query_exec(s->db, q, now, &s->last);
    if (page.st != STORE_OK) {
        rollback_quiet(s->db);
        return page;
    }
    if (exec_sql(s->db, "COMMIT;", err_unused, 0U, &s->last) != 0) {
        /* Unwind the page we built so the caller sees a clean failure. */
        rollback_quiet(s->db);
        free_entry_rows(page.entries, page.count);
        return (PageResult){.st = STORE_ERR_SQLITE};
    }
    return page;
}

/*
 * COUNT + paged FTS SELECT. Same two-statement total contract as
 * list_query_exec. E2.4 order: exact key, key prefix of q, weighted bm25
 * (key 10, body 1, tags 4; lower is better), then updated_at DESC, id DESC.
 * IS, not =, so a NULL key ranks as a miss instead of below one.
 */
static PageResult search_query_exec(sqlite3 *db, const ListQuery *f, SearchBinds b, const char *now,
                                    StoreError *serr)
{
    /* Headroom beyond where_sql for the COUNT / SELECT framing wrapped around it. */
    enum { COUNT_FRAME_MARGIN = 128, SELECT_FRAME_MARGIN = 512 };
    char where_sql[LIST_SQL_CAP];
    char count_sql[(size_t)LIST_SQL_CAP + (size_t)COUNT_FRAME_MARGIN];
    char select_sql[(size_t)LIST_SQL_CAP + (size_t)SELECT_FRAME_MARGIN];
    const char *bind_text[LIST_BIND_CAP];
    int nbinds = 0;
    int sn = 0;

    if (search_build_where(f, b, now, where_sql, sizeof(where_sql), &nbinds, bind_text,
                           LIST_BIND_CAP) != 0) {
        return (PageResult){.st = STORE_ERR_INTERNAL};
    }
    sn = snprintf(count_sql, sizeof(count_sql),
                  "SELECT COUNT(*) FROM entries e "
                  "JOIN entries_fts ON entries_fts.rowid = e.local_id%s;",
                  where_sql);
    if (sn < 0 || (size_t)sn >= sizeof(count_sql)) {
        return (PageResult){.st = STORE_ERR_INTERNAL};
    }
    sn = snprintf(select_sql, sizeof(select_sql),
                  "SELECT " K_ENTRY_COLS " "
                  "FROM entries e "
                  "JOIN entries_fts ON entries_fts.rowid = e.local_id%s "
                  "ORDER BY e.key IS ?1 DESC, substr(e.key, 1, length(?1)) IS ?1 DESC, "
                  "bm25(entries_fts, 10.0, 1.0, 4.0), e.updated_at DESC, e.local_id DESC "
                  "LIMIT ?%d;",
                  where_sql, nbinds + 1);
    if (sn < 0 || (size_t)sn >= sizeof(select_sql)) {
        return (PageResult){.st = STORE_ERR_INTERNAL};
    }
    return run_count_and_page(db, count_sql, select_sql, bind_text, nbinds, f->limit, NULL, 0LL,
                              serr);
}

/* "t1"* "t2"* ...: each token quoted as a prefix, joined by one space. */
enum { SEARCH_P_CAP = (SEARCH_TOKENS_MAX * (SEARCH_TOKEN_BYTES_MAX + 4)) + 1 };

/* snprintf returns the length it would have written. Adding that after a short
   write makes the next size wrap past the buffer. */
static int search_prefix_part(const SearchTokens *t, char p[SEARCH_P_CAP])
{
    size_t pos = 0U;
    size_t i = 0U;

    if (t->count > (size_t)SEARCH_TOKENS_MAX) {
        return -1;
    }
    p[0] = '\0';
    for (i = 0U; i < t->count; i++) {
        size_t room = (size_t)SEARCH_P_CAP - pos;
        int wrote = snprintf(p + pos, room, "%s\"%s\"*", (i > 0U) ? " " : "", t->tokens[i]);

        if (wrote < 0 || (size_t)wrote >= room) {
            return -1;
        }
        pos += (size_t)wrote;
    }
    return 0;
}

/* E2.1 (3)-(5): (P) OR (R), or whichever is not empty. r is "" when R is
   empty or does not parse. Empty out means no query (an empty result). */
static void search_match(const char *p, const char *r, char *out, size_t cap)
{
    if (p[0] != '\0' && r[0] != '\0') {
        (void)snprintf(out, cap, "(%s) OR (%s)", p, r);
    } else {
        (void)snprintf(out, cap, "%s%s", p, r);
    }
}

/*
 * E2.1a: does r parse alone? Runs on the caller's connection and read
 * transaction. It does not parse only on SQLITE_ERROR with a D1 message:
 * *warning (NULL on entry) is then a heap copy of that message. Any other
 * failure is a real error, captured into serr.
 */
static StoreStatus search_probe_raw(sqlite3 *db, const char *r, char **warning, StoreError *serr)
{
    static const char *const no_parse[] = {"fts5:", "no such column", "unknown special query",
                                           "unterminated string", "fts5 expression tree"};
    sqlite3_stmt *stmt = NULL;
    StoreStatus st = STORE_OK;
    const char *msg = NULL;
    size_t i = 0U;
    int rc = 0;

    rc = sqlite3_prepare_v2(db, "SELECT 1 FROM entries_fts WHERE entries_fts MATCH ?1 LIMIT 1;", -1,
                            &stmt, NULL);
    if (rc != SQLITE_OK) {
        return store_status_plain(db, serr);
    }
    st = list_bind_texts(stmt, &r, 1, serr);
    if (st != STORE_OK) {
        goto cleanup;
    }
    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW || rc == SQLITE_DONE) {
        goto cleanup;
    }
    msg = sqlite3_errmsg(db);
    for (i = 0U; rc == SQLITE_ERROR && i < sizeof(no_parse) / sizeof(no_parse[0]); i++) {
        if (strncmp(msg, no_parse[i], strlen(no_parse[i])) == 0) {
            *warning = dup_str(msg);
            st = (*warning == NULL) ? STORE_ERR_OOM : STORE_OK;
            goto cleanup;
        }
    }
    st = store_status_plain(db, serr);

cleanup:
    (void)sqlite3_finalize(stmt);
    return st;
}

/*
 * E2.1a retry (decision:2026-12-31-remember-search-hyphen-quote-retry): r did not parse. With every
 * hyphenated word quoted it may parse; then *r becomes that text and the warning is dropped. When
 * it does not parse either, or there is no such word, r and the warning stay as they were.
 */
static StoreStatus search_retry_hyphens(Store *s, char **r, SearchResult *res)
{
    char *quoted = NULL;
    char *again = NULL;
    StoreStatus st = STORE_OK;
    SearchStatus sst = search_quote_hyphens(*r, &quoted);

    if (sst != SEARCH_OK) {
        return STORE_ERR_OOM;
    }
    if (quoted == NULL) {
        return STORE_OK;
    }
    st = search_probe_raw(s->db, quoted, &again, &s->last);
    if (st == STORE_OK && again == NULL) {
        /* The search runs "(P) OR (R)", one level deeper than R alone: it must parse that way too
           (the depth limit), or the retry would turn a warning into a database error. */
        size_t wrap_len = strlen(quoted) + sizeof("(a) OR ()");
        char *wrapped = (char *)malloc(wrap_len);

        if (wrapped == NULL) {
            free(quoted);
            return STORE_ERR_OOM;
        }
        (void)snprintf(wrapped, wrap_len, "(a) OR (%s)", quoted);
        st = search_probe_raw(s->db, wrapped, &again, &s->last);
        free(wrapped);
    }
    if (st == STORE_OK && again == NULL) {
        free(*r);
        free(res->warning);
        *r = quoted;
        res->warning = NULL;
        return STORE_OK;
    }
    free(again);
    free(quoted);
    return st;
}

/* E2.1a: probe R, and when it does not parse give the hyphen retry its chance. */
static StoreStatus search_raw_part(Store *s, char **r, SearchResult *res)
{
    StoreStatus st = STORE_OK;

    if ((*r)[0] != '\0') {
        st = search_probe_raw(s->db, *r, &res->warning, &s->last);
    }
    if (st == STORE_OK && res->warning != NULL) {
        st = search_retry_hyphens(s, r, res);
    }
    return st;
}

static StoreStatus dup_col_req(sqlite3_stmt *stmt, int col, char **out);

static void search_key_item_free(SearchKeyItem *item)
{
    free(item->key);
    free(item->sync_id);
    free(item->label);
    free(item->updated_at);
}

/*
 * Facets (E2.5d, D13): one query per kind over the active bin and filters,
 * fetched once per search; search_terms.c classifies and orders the rows.
 * Key rows: key, sync_id, updated_at, body. Tag rows: name, count.
 */
typedef enum { FACET_KEYS = 0, FACET_TAGS } FacetKind;

static const char *const k_facet_head[] = {
    [FACET_KEYS] = "SELECT e.key, e.id, e.updated_at, e.body FROM entries e",
    [FACET_TAGS] =
        "SELECT tg.name, COUNT(*) FROM entries e"
        " JOIN entry_tags et ON et.entry_id = e.local_id JOIN tags tg ON tg.id = et.tag_id",
};
static const char *const k_facet_tail[] = {
    [FACET_KEYS] = " AND e.key IS NOT NULL;",
    [FACET_TAGS] = " GROUP BY tg.name;",
};

/* What every facet query of one search shares. */
typedef struct {
    sqlite3 *db;
    const SearchQuery *sq;
    const char *now;
    const SearchTokens *tokens;
    const char *q;
    StoreError *serr;
} FacetScope;

/* A text-matching key or tag. facet comes first: the search_terms comparators
   read each element as a SearchFacet. facet.text is item.key; a tag fills
   item.key only. */
typedef struct {
    SearchFacet facet;
    SearchKeyItem item;
} FacetCandidate;

typedef struct {
    FacetCandidate *items;
    size_t count;
    size_t cap;
} FacetCandidates;

static void facet_candidates_free(FacetCandidates *c)
{
    size_t i = 0U;

    for (i = 0U; i < c->count; i++) {
        search_key_item_free(&c->items[i].item);
    }
    free(c->items);
}

/* Copy one row into c when its text matches. */
static StoreStatus facet_append_row(const FacetScope *scope, sqlite3_stmt *stmt, FacetKind kind,
                                    FacetCandidates *c)
{
    FacetCandidate k = {0};
    long long count = (kind == FACET_TAGS) ? sqlite3_column_int64(stmt, 1) : 0;
    SearchStatus sst = search_facet_classify(
        scope->tokens, scope->q, (const char *)sqlite3_column_text(stmt, 0), count, &k.facet);

    /* Only a hand-edited store holds text that is not UTF-8: a non-match
       (decision:plan18-facet-invalid-utf8-no-match). */
    if (sst == SEARCH_ERR_INVALID_UTF8 || (sst == SEARCH_OK && k.facet.tier == SEARCH_TIER_NONE)) {
        return STORE_OK;
    }
    if (sst != SEARCH_OK) {
        return (sst == SEARCH_ERR_OOM) ? STORE_ERR_OOM : STORE_ERR_INTERNAL;
    }
    if (dup_col_req(stmt, 0, &k.item.key) != STORE_OK) {
        goto oom;
    }
    /* The columns are NOT NULL, so a NULL copy is out of memory. With a key the
       label never decodes the body: it too fails only when a copy does. */
    if (kind == FACET_KEYS && (dup_col_req(stmt, 1, &k.item.sync_id) != STORE_OK ||
                               dup_col_req(stmt, 2, &k.item.updated_at) != STORE_OK ||
                               search_label((const char *)sqlite3_column_text(stmt, 3), k.item.key,
                                            &k.item.label) != SEARCH_OK)) {
        goto oom;
    }
    if (c->count == c->cap) {
        size_t ncap = (c->cap == 0U) ? (size_t)GROW_MIN_CAP : (c->cap * 2U);
        FacetCandidate *grown = (FacetCandidate *)realloc((void *)c->items, ncap * sizeof(*grown));
        if (grown == NULL) {
            goto oom;
        }
        c->items = grown;
        c->cap = ncap;
    }
    k.facet.text = k.item.key;
    c->items[c->count++] = k;
    return STORE_OK;

oom:
    search_key_item_free(&k.item);
    return STORE_ERR_OOM;
}

/* Run kind's query and keep the rows that text-match, sorted (E2.6, D28). */
static StoreStatus facet_fetch(const FacetScope *scope, FacetKind kind, FacetCandidates *c)
{
    /* Headroom beyond where_sql for the longest head + tail. */
    enum { FRAME_MARGIN = 256 };
    char where_sql[LIST_SQL_CAP];
    char sql[(size_t)LIST_SQL_CAP + (size_t)FRAME_MARGIN];
    const char *bind_text[LIST_BIND_CAP];
    sqlite3_stmt *stmt = NULL;
    StoreStatus st = STORE_OK;
    int nbinds = 0;
    int sn = 0;
    int rc = 0;

    if (list_build_where(&scope->sq->filters, scope->now, "updated_at", where_sql,
                         sizeof(where_sql), &nbinds, bind_text, LIST_BIND_CAP) != 0) {
        return STORE_ERR_INTERNAL;
    }
    sn = snprintf(sql, sizeof(sql), "%s%s%s", k_facet_head[kind], where_sql, k_facet_tail[kind]);
    if (sn < 0 || (size_t)sn >= sizeof(sql)) {
        return STORE_ERR_INTERNAL;
    }
    if (sqlite3_prepare_v2(scope->db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        return store_status_plain(scope->db, scope->serr);
    }
    st = list_bind_texts(stmt, bind_text, nbinds, scope->serr);
    while (st == STORE_OK && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        st = facet_append_row(scope, stmt, kind, c);
    }
    if (st == STORE_OK && rc != SQLITE_DONE) {
        st = store_status_plain(scope->db, scope->serr);
    }
    (void)sqlite3_finalize(stmt);
    /* items is NULL when nothing matched, and qsort needs a valid pointer. */
    if (st == STORE_OK && c->count > 0U) {
        qsort(c->items, c->count, sizeof(*c->items),
              (kind == FACET_KEYS) ? search_key_order : search_tag_order);
    }
    return st;
}

/* Move the first limit keys of c into out; total counts all. A moved item is
   zeroed in c, so freeing c afterwards stays correct. */
static StoreStatus facet_take_keys(FacetCandidates *c, size_t limit, SearchKeyFacet *out)
{
    size_t keep = (c->count < limit) ? c->count : limit;
    size_t i = 0U;

    out->total = c->count;
    if (keep == 0U) {
        return STORE_OK;
    }
    out->items = (SearchKeyItem *)malloc(keep * sizeof(*out->items));
    if (out->items == NULL) {
        return STORE_ERR_OOM;
    }
    for (i = 0U; i < keep; i++) {
        out->items[i] = c->items[i].item;
        memset(&c->items[i].item, 0, sizeof(c->items[i].item));
    }
    out->count = keep;
    return STORE_OK;
}

/* Same for tags: the tag text moves, count comes from the facet. */
static StoreStatus facet_take_tags(FacetCandidates *c, size_t limit, SearchTagFacet *out)
{
    size_t keep = (c->count < limit) ? c->count : limit;
    size_t i = 0U;

    out->total = c->count;
    if (keep == 0U) {
        return STORE_OK;
    }
    out->items = (SearchTagItem *)malloc(keep * sizeof(*out->items));
    if (out->items == NULL) {
        return STORE_ERR_OOM;
    }
    for (i = 0U; i < keep; i++) {
        out->items[i] =
            (SearchTagItem){.tag = c->items[i].item.key, .count = (size_t)c->items[i].facet.count};
        c->items[i].item.key = NULL;
    }
    out->count = keep;
    return STORE_OK;
}

/* Both facets of res, on the search's read transaction. */
static StoreStatus search_facets(const FacetScope *scope, SearchResult *res)
{
    FacetCandidates keys = {0};
    FacetCandidates tags = {0};
    StoreStatus st = facet_fetch(scope, FACET_KEYS, &keys);

    if (st == STORE_OK) {
        st = facet_take_keys(&keys, scope->sq->facet_limit, &res->keys);
    }
    if (st == STORE_OK) {
        st = facet_fetch(scope, FACET_TAGS, &tags);
    }
    if (st == STORE_OK) {
        st = facet_take_tags(&tags, scope->sq->facet_limit, &res->tags);
    }
    facet_candidates_free(&keys);
    facet_candidates_free(&tags);
    return st;
}

void store_search_result_free(SearchResult *res)
{
    size_t i = 0U;

    if (res == NULL) {
        return;
    }
    free_entry_rows(res->page.entries, res->page.count);
    for (i = 0U; i < res->keys.count; i++) {
        search_key_item_free(&res->keys.items[i]);
    }
    free(res->keys.items);
    for (i = 0U; i < res->tags.count; i++) {
        free(res->tags.items[i].tag);
    }
    free(res->tags.items);
    free(res->warning);
    memset(res, 0, sizeof(*res));
}

SearchResult store_search(Store *s, const SearchQuery *q, const char *now)
{
    char err_unused[1];
    SearchResult res = {.page = {.st = STORE_OK}, .warning = NULL};
    SearchTokens tokens;
    SearchStatus sst = SEARCH_OK;
    char p[SEARCH_P_CAP];
    char *r = NULL;
    char *q_low = NULL;
    char *match = NULL;
    size_t start = 0U;
    size_t end = 0U;
    size_t match_cap = 0U;

    if (s == NULL || s->db == NULL || q == NULL || q->query == NULL || now == NULL) {
        return (SearchResult){.page = {.st = STORE_ERR_INTERNAL}};
    }
    end = strlen(q->query);
    ascii_ws_trim(q->query, &start, &end);
    r = (char *)malloc(end - start + 1U);
    q_low = (char *)malloc(end - start + 1U);
    /* The E2.1a retry adds two quote bytes per hyphenated word, so at most len + 1 more. */
    match_cap = sizeof(p) + (2U * (end - start)) + 2U + sizeof("() OR ()");
    match = (char *)malloc(match_cap);
    if (r == NULL || q_low == NULL || match == NULL) {
        res.page.st = STORE_ERR_OOM;
        goto cleanup;
    }
    memcpy(r, q->query + start, end - start);
    r[end - start] = '\0';
    sst = search_tokens_build(q->query, &tokens);
    if (sst == SEARCH_OK) {
        sst = search_q(r, q_low, end - start + 1U);
    }
    /* A failed prefix build is the same internal failure. || skips the build
       when tokens were left untouched. */
    if (sst != SEARCH_OK || search_prefix_part(&tokens, p) != 0) {
        res.page.st = (sst == SEARCH_ERR_OOM) ? STORE_ERR_OOM : STORE_ERR_INTERNAL;
        goto cleanup;
    }

    memset(&s->last, 0, sizeof(s->last));
    if (exec_sql(s->db, "BEGIN;", err_unused, 0U, &s->last) != 0) {
        res.page.st = STORE_ERR_SQLITE;
        goto cleanup;
    }
    res.page.st = search_raw_part(s, &r, &res);
    if (res.page.st == STORE_OK) {
        search_match(p, (res.warning == NULL) ? r : "", match, match_cap);
        if (match[0] != '\0') {
            res.page = search_query_exec(s->db, &q->filters,
                                         (SearchBinds){.q = q_low, .match = match}, now, &s->last);
        }
    }
    if (res.page.st == STORE_OK) {
        FacetScope scope = {
            .db = s->db, .sq = q, .now = now, .tokens = &tokens, .q = q_low, .serr = &s->last};

        res.page.st = search_facets(&scope, &res);
    }
    if (res.page.st != STORE_OK) {
        rollback_quiet(s->db);
        goto cleanup;
    }
    if (exec_sql(s->db, "COMMIT;", err_unused, 0U, &s->last) != 0) {
        rollback_quiet(s->db);
        res.page.st = STORE_ERR_SQLITE;
    }

cleanup:
    free(r);
    free(q_low);
    free(match);
    if (res.page.st != STORE_OK) {
        StoreStatus st = res.page.st;

        store_search_result_free(&res);
        res.page.st = st;
    }
    return res;
}

static const char k_fts_rebuild_sql[] = "INSERT INTO entries_fts(entries_fts) VALUES('rebuild');";
static const char k_fts_integrity_sql[] =
    "INSERT INTO entries_fts(entries_fts) VALUES('integrity-check');";

static StoreStatus count_all_entries(sqlite3 *db, size_t *out, StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    int rc = 0;

    rc = sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM entries;", -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_SQLITE;
    }
    *out = (size_t)sqlite3_column_int64(stmt, 0);
    (void)sqlite3_finalize(stmt);
    return STORE_OK;
}

/* Fast path: FTS5 'rebuild' in one transaction, then integrity-check (E4.14).
   Fixes logical damage; page-level damage makes it fail (it frees those pages). */
static int rebuild_in_place(sqlite3 *db, StoreError *serr)
{
    char err_unused[1];

    if (exec_sql(db, "BEGIN;", err_unused, 0U, serr) != 0) {
        return -1;
    }
    if (exec_sql(db, k_fts_rebuild_sql, err_unused, 0U, serr) != 0 ||
        exec_sql(db, "COMMIT;", err_unused, 0U, serr) != 0) {
        rollback_quiet(db);
        return -1;
    }
    return exec_sql(db, k_fts_integrity_sql, err_unused, 0U, serr);
}

/* Page-level damage in an FTS shadow table defeats 'rebuild' and DROP alike:
   both must free the damaged pages. The base tables already passed
   quick_check, so unlink the index from the schema without touching its
   pages, recreate it from entries (Hebrew fold) in the same transaction, then
   VACUUM away the orphaned pages (Itay 2026-10-16: repair fixes whatever it
   can). */
static int replace_damaged_fts(sqlite3 *db, StoreError *serr)
{
    static const char unlink_sql[] = "PRAGMA writable_schema = ON;"
                                     "DELETE FROM sqlite_schema WHERE tbl_name = 'entries_fts' OR "
                                     "tbl_name LIKE 'entries\\_fts\\_%' ESCAPE '\\';"
                                     "PRAGMA writable_schema = RESET;";
    char err_unused[1];

    /* writable_schema needs defensive mode off; it is back on before VACUUM. */
    if (set_defensive(db, 0, err_unused, 0U, serr) != 0) {
        return -1;
    }
    if (exec_sql(db, "BEGIN IMMEDIATE;", err_unused, 0U, serr) != 0 ||
        exec_sql(db, unlink_sql, err_unused, 0U, serr) != 0 ||
        exec_sql(db, K_FTS_SQL, err_unused, 0U, serr) != 0 ||
        repopulate_fts(db, err_unused, 0U, serr) != 0 ||
        exec_sql(db, "COMMIT;", err_unused, 0U, serr) != 0) {
        rollback_quiet(db);
        /* The schema was reloaded mid-transaction; reload the rolled-back one. */
        (void)sqlite3_exec(db, "PRAGMA writable_schema = RESET;", NULL, NULL, NULL);
        (void)set_defensive(db, 1, err_unused, 0U, NULL);
        return -1;
    }
    if (set_defensive(db, 1, err_unused, 0U, serr) != 0) {
        return -1;
    }
    if (exec_sql(db, "VACUUM;", err_unused, 0U, serr) != 0) {
        return -1;
    }
    return exec_sql(db, k_fts_integrity_sql, err_unused, 0U, serr);
}

/* ---- export (plan 22) ---------------------------------------------------- */

void store_export_snapshot_free(StoreExportSnapshot *snap)
{
    size_t i = 0;

    if (snap == NULL) {
        return;
    }
    free(snap->brain_id);
    free_entry_rows(snap->entries, snap->nentries);
    for (i = 0; i < snap->nlinks; i++) {
        free(snap->links[i].from);
        free(snap->links[i].to);
        free(snap->links[i].kind);
        free(snap->links[i].created_at);
        free(snap->links[i].updated_at);
    }
    free(snap->links);
    store_setting_export_free(snap->settings, snap->nsettings);
    memset(snap, 0, sizeof(*snap));
}

/* The exported bins only. The bin is store_bin_of, the one definition. */
static StoreStatus export_entries(sqlite3 *db, StoreExportBins bins, const char *now,
                                  StoreExportSnapshot *out, StoreError *serr)
{
    sqlite3_stmt *sel = NULL;
    size_t cap = 0U;
    StoreStatus st = STORE_OK;
    int rc = sqlite3_prepare_v2(db,
                                "SELECT " K_ENTRY_COLS " FROM entries e "
                                "ORDER BY e.created_at, e.id;",
                                -1, &sel, NULL);

    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    while ((rc = sqlite3_step(sel)) == SQLITE_ROW) {
        const Entry *e = NULL;
        StoreBin bin = STORE_BIN_LIVE;

        st = list_append_row(db, sel, &out->entries, &out->nentries, &cap, serr);
        if (st != STORE_OK) {
            break;
        }
        e = &out->entries[out->nentries - 1U];
        bin = store_bin_of(e->deleted_at, e->expires_at, now);
        if (!bins.in[bin]) {
            out->nentries--;
            store_entry_free(&out->entries[out->nentries]);
            continue;
        }
        out->counts[bin]++;
    }
    if (st == STORE_OK && rc != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        st = STORE_ERR_SQLITE;
    }
    (void)sqlite3_finalize(sel);
    return st;
}

static SettingStatus export_layer(sqlite3 *db, SettingLayer layer, SettingExportRow **rows,
                                  size_t *n, size_t *cap, char *err, size_t errlen);

/* Brain settings rows, in the same read transaction as the memories. */
static StoreStatus export_brain_settings(sqlite3 *db, StoreExportSnapshot *out, StoreError *serr)
{
    /* "out of memory" plus a short sqlite prefix. The caller only matches the first. */
    enum { EXPORT_ERR_CAP = 32 };
    size_t cap = 0U;
    char err[EXPORT_ERR_CAP];
    SettingStatus st = SETTING_OK;

    err[0] = '\0';
    st = export_layer(db, SETTING_LAYER_BRAIN, &out->settings, &out->nsettings, &cap, err,
                      sizeof err);
    if (st == SETTING_OK) {
        return STORE_OK;
    }
    if (strcmp(err, "out of memory") == 0) {
        return STORE_ERR_OOM;
    }
    capture_sqlite_error(db, serr);
    return STORE_ERR_SQLITE;
}

static StoreStatus export_link_row(sqlite3_stmt *sel, StoreExportLink *l)
{
    enum { COL_FROM = 0, COL_TO, COL_KIND, COL_CREATED, COL_UPDATED };

    l->from = dup_str((const char *)sqlite3_column_text(sel, COL_FROM));
    l->to = dup_str((const char *)sqlite3_column_text(sel, COL_TO));
    l->kind = dup_str((const char *)sqlite3_column_text(sel, COL_KIND));
    l->created_at = dup_str((const char *)sqlite3_column_text(sel, COL_CREATED));
    l->updated_at = dup_str((const char *)sqlite3_column_text(sel, COL_UPDATED));
    if (l->from == NULL || l->to == NULL || l->kind == NULL || l->created_at == NULL ||
        l->updated_at == NULL) {
        return STORE_ERR_OOM;
    }
    return STORE_OK;
}

/* Live links whose two ends are in an exported bin. */
static StoreStatus export_links(sqlite3 *db, StoreExportBins bins, const char *now,
                                StoreExportSnapshot *out, StoreError *serr)
{
    enum { COL_FROM_DELETED = 5, COL_FROM_EXPIRES, COL_TO_DELETED, COL_TO_EXPIRES };
    sqlite3_stmt *sel = NULL;
    size_t cap = 0U;
    StoreStatus st = STORE_OK;
    int rc = sqlite3_prepare_v2(
        db,
        "SELECT f.id, t.id, l.kind, l.created_at, l.updated_at, f.deleted_at, f.expires_at, "
        "t.deleted_at, t.expires_at FROM entry_links l "
        "JOIN entries f ON f.local_id = l.from_id JOIN entries t ON t.local_id = l.to_id "
        "WHERE l.deleted_at IS NULL ORDER BY f.id, t.id, l.kind;",
        -1, &sel, NULL);

    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    while ((rc = sqlite3_step(sel)) == SQLITE_ROW) {
        StoreBin from_bin =
            store_bin_of((const char *)sqlite3_column_text(sel, COL_FROM_DELETED),
                         (const char *)sqlite3_column_text(sel, COL_FROM_EXPIRES), now);
        StoreBin to_bin = store_bin_of((const char *)sqlite3_column_text(sel, COL_TO_DELETED),
                                       (const char *)sqlite3_column_text(sel, COL_TO_EXPIRES), now);

        if (!bins.in[from_bin] || !bins.in[to_bin]) {
            continue;
        }
        if (out->nlinks == cap) {
            size_t ncap = (cap == 0U) ? (size_t)GROW_MIN_CAP : (cap * 2U);
            StoreExportLink *grown =
                (StoreExportLink *)realloc((void *)out->links, ncap * sizeof(*grown));

            if (grown == NULL) {
                st = STORE_ERR_OOM;
                break;
            }
            out->links = grown;
            cap = ncap;
        }
        memset(&out->links[out->nlinks], 0, sizeof(out->links[0]));
        out->nlinks++;
        st = export_link_row(sel, &out->links[out->nlinks - 1U]);
        if (st != STORE_OK) {
            break;
        }
    }
    if (st == STORE_OK && rc != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        st = STORE_ERR_SQLITE;
    }
    (void)sqlite3_finalize(sel);
    return st;
}

StoreStatus store_export_snapshot(Store *s, StoreExportBins bins, const char *now,
                                  StoreExportSnapshot *out)
{
    char err_unused[1];
    StoreStatus st = STORE_ERR_SQLITE;

    if (s == NULL || s->db == NULL || now == NULL || out == NULL) {
        return STORE_ERR_INTERNAL;
    }
    memset(out, 0, sizeof(*out));
    memset(&s->last, 0, sizeof(s->last));
    /* One read transaction: the links match the memories they join. */
    if (exec_sql(s->db, "BEGIN;", err_unused, 0U, &s->last) != 0) {
        return STORE_ERR_SQLITE;
    }
    if (select_text(s->db, "SELECT brain_id FROM brain_meta;", &out->brain_id, err_unused, 0U,
                    &s->last) != 0 ||
        out->brain_id == NULL ||
        select_int(s->db, "PRAGMA user_version;", NULL, &out->schema, err_unused, 0U, &s->last) !=
            0) {
        goto fail;
    }
    st = export_entries(s->db, bins, now, out, &s->last);
    if (st == STORE_OK) {
        st = export_links(s->db, bins, now, out, &s->last);
    }
    if (st == STORE_OK) {
        st = export_brain_settings(s->db, out, &s->last);
    }
    if (st != STORE_OK) {
        goto fail;
    }
    if (exec_sql(s->db, "COMMIT;", err_unused, 0U, &s->last) != 0) {
        st = STORE_ERR_SQLITE;
        goto fail;
    }
    return STORE_OK;

fail:
    rollback_quiet(s->db);
    store_export_snapshot_free(out);
    return st;
}

/* E4.14: base tables first (refuse on base damage), then the 'rebuild' fast
   path, then the schema-surgery rebuild for page-level index damage. */
StoreStatus store_repair_search_index(Store *s, size_t *out_entries)
{
    if (s == NULL || s->db == NULL || out_entries == NULL) {
        return STORE_ERR_INTERNAL;
    }
    if (s->schema_too_new) {
        return STORE_ERR_SCHEMA_TOO_NEW;
    }
    memset(&s->last, 0, sizeof(s->last));
    if (check_base_tables(s->db, &s->last) != 0) {
        return STORE_ERR_SQLITE;
    }
    if (rebuild_in_place(s->db, &s->last) != 0 && replace_damaged_fts(s->db, &s->last) != 0) {
        /* Repair could not fix it: never point the user back at repair. */
        s->last.fts_only = false;
        return STORE_ERR_SQLITE;
    }
    memset(&s->last, 0, sizeof(s->last));
    return count_all_entries(s->db, out_entries, &s->last);
}

/* Remove FTS row for entry_id (no-op if already gone). */
static StoreStatus fts_delete(sqlite3 *db, long long entry_id, StoreError *serr)
{
    sqlite3_stmt *del = NULL;
    int rc = 0;

    rc = sqlite3_prepare_v2(db, "DELETE FROM entries_fts WHERE rowid = ?1;", -1, &del, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_int64(del, 1, entry_id);
    if (sqlite3_step(del) != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(del);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_finalize(del);
    return STORE_OK;
}

/* Drop tags with no remaining entry_tags rows (after CASCADE). */
static StoreStatus gc_orphan_tags(sqlite3 *db, StoreError *serr)
{
    char err_unused[1];

    if (exec_sql(db,
                 "DELETE FROM tags WHERE NOT EXISTS "
                 "(SELECT 1 FROM entry_tags et WHERE et.tag_id = tags.id);",
                 err_unused, 0U, serr) != 0) {
        return STORE_ERR_SQLITE;
    }
    return STORE_OK;
}

static StoreStatus bin_status_soft_delete(const Entry *e, const char *now)
{
    if (e == NULL || now == NULL) {
        return STORE_ERR_INTERNAL;
    }
    if (entry_bin(e, now) == STORE_BIN_DELETED) {
        return STORE_ERR_DELETED;
    }
    return STORE_OK;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
static StoreStatus load_for_soft_delete(sqlite3 *db, long long id, const char *key_or_null,
                                        const char *now, Entry *out, StoreError *serr)
{
    StoreStatus st = STORE_OK;

    if (key_or_null != NULL) {
        st = load_entry_by_key(db, key_or_null, out, serr);
    } else {
        st = load_entry_by_id(db, id, out, serr);
    }
    if (st != STORE_OK) {
        return st;
    }
    st = bin_status_soft_delete(out, now);
    if (st != STORE_OK) {
        store_entry_free(out);
    }
    return st;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
static StoreStatus apply_soft_delete(sqlite3 *db, long long id, const char *actor, const char *now,
                                     const char *device_id, const char *vv_in, StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    char vv_out[VV_OUT_MAX];
    char actor_buf[ACTOR_JSON_CAP];
    StoreStatus st = STORE_OK;
    int rc = 0;

    if (vv_increment(vv_in, device_id, vv_out, sizeof(vv_out)) != 0) {
        return STORE_ERR_INTERNAL;
    }
    st = actor_resolve(actor, actor_buf, sizeof actor_buf);
    if (st != STORE_OK) {
        return st;
    }
    rc = sqlite3_prepare_v2(db,
                            "UPDATE entries SET deleted_at = ?1, expires_at = NULL, "
                            "updated_at = ?1, updated_by = ?2, version_vector = ?3 "
                            "WHERE local_id = ?4;",
                            -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_text(stmt, 1, now, -1, SQLITE_STATIC);
    (void)sqlite3_bind_text(stmt, 2, actor_buf, -1, SQLITE_TRANSIENT);
    (void)sqlite3_bind_text(stmt, 3, vv_out, -1, SQLITE_TRANSIENT);
    (void)sqlite3_bind_int64(stmt, 4, id);
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_finalize(stmt);
    return stamp_entry(db, id, serr);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) — actor, then now, the write-stamp pair
static StoreStatus soft_delete_tx(Store *s, long long id_or_zero, const char *key_or_null,
                                  const char *actor, const char *now, Entry *out)
{
    StoreStatus st = STORE_OK;
    long long id = id_or_zero;
    Entry cur;

    if (s == NULL || s->db == NULL || s->device_id == NULL || now == NULL || out == NULL) {
        return STORE_ERR_INTERNAL;
    }
    memset(out, 0, sizeof(*out));
    memset(&cur, 0, sizeof(cur));
    st = begin_write(s);
    if (st != STORE_OK) {
        return st;
    }
    st = load_for_soft_delete(s->db, id, key_or_null, now, &cur, &s->last);
    if (st != STORE_OK) {
        goto fail;
    }
    id = cur.id;
    st = apply_soft_delete(s->db, id, actor, now, s->device_id, cur.version_vector, &s->last);
    store_entry_free(&cur);
    if (st != STORE_OK) {
        goto fail;
    }
    st = load_entry_by_id(s->db, id, out, &s->last);
    if (st != STORE_OK) {
        goto fail;
    }
    if (commit_write(s) != 0) {
        st = STORE_ERR_SQLITE;
        store_entry_free(out);
        goto fail;
    }
    return STORE_OK;

fail:
    rollback_quiet(s->db);
    return st;
}

/* The rest of a hard delete, inside the write transaction begin_write opened: out_deleted is the
   row, already loaded and checked. Removes its FTS row and the row, writes its tombstone, and
   commits; on failure frees out_deleted and rolls back. */
static StoreStatus hard_delete_loaded(Store *s, const char *now, Entry *out_deleted)
{
    StoreStatus st = STORE_OK;
    sqlite3_stmt *del = NULL;
    long long id = out_deleted->id;
    int rc = 0;

    st = fts_delete(s->db, id, &s->last);
    if (st == STORE_OK) {
        st = insert_tombstone(s->db, out_deleted->sync_id, now, &s->last);
    }
    if (st != STORE_OK) {
        goto fail;
    }

    rc = sqlite3_prepare_v2(s->db, "DELETE FROM entries WHERE local_id = ?1;", -1, &del, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(s->db, &s->last);
        st = STORE_ERR_SQLITE;
        goto fail;
    }
    (void)sqlite3_bind_int64(del, 1, id);
    if (sqlite3_step(del) != SQLITE_DONE) {
        capture_sqlite_error(s->db, &s->last);
        (void)sqlite3_finalize(del);
        st = STORE_ERR_SQLITE;
        goto fail;
    }
    (void)sqlite3_finalize(del);

    if (sqlite3_changes(s->db) == 0) {
        st = STORE_ERR_NOT_FOUND;
        goto fail;
    }

    st = gc_orphan_tags(s->db, &s->last);
    if (st != STORE_OK) {
        goto fail;
    }

    if (commit_write(s) != 0) {
        st = STORE_ERR_SQLITE;
        goto fail;
    }
    return STORE_OK;

fail:
    store_entry_free(out_deleted);
    rollback_quiet(s->db);
    return st;
}

static StoreStatus hard_delete_tx(Store *s, long long id_or_zero, const char *key_or_null,
                                  StoreBin bin, const char *now, Entry *out_deleted)
{
    StoreStatus st = STORE_OK;

    memset(out_deleted, 0, sizeof(*out_deleted));
    if (bin == STORE_BIN_LIVE) {
        return STORE_ERR_INTERNAL;
    }
    st = begin_write(s);
    if (st != STORE_OK) {
        return st;
    }
    st = load_then_check_bin(s->db, id_or_zero, key_or_null, NULL, bin, now, out_deleted, &s->last);
    if (st != STORE_OK) {
        rollback_quiet(s->db);
        return st;
    }
    return hard_delete_loaded(s, now, out_deleted);
}

#ifdef REMEMBER_TEST_CLI
/* Test CLI only: REMEMBER_TEST_PURGE_RACE=<sql> runs that SQL on a second connection before
   purge takes the write lock, so after the command read the row, as another process could. */
static void test_race_before_purge(const Store *s)
{
    sqlite3 *db = NULL;
    // NOLINTNEXTLINE(concurrency-mt-unsafe) single-threaded CLI
    const char *sql = getenv("REMEMBER_TEST_PURGE_RACE");

    if (sql == NULL) {
        return;
    }
    if (sqlite3_open(store_path(s), &db) == SQLITE_OK) {
        (void)sqlite3_exec(db, sql, NULL, NULL, NULL);
    }
    (void)sqlite3_close(db);
}
#else
static void test_race_before_purge(const Store *s)
{
    (void)s;
}
#endif

StoreStatus store_purge_by_sync_id(Store *s, const char *sync_id, const char *now, Entry *out)
{
    StoreStatus st = STORE_OK;

    if (s == NULL || s->db == NULL || sync_id == NULL || now == NULL || out == NULL) {
        return STORE_ERR_INTERNAL;
    }
    memset(out, 0, sizeof(*out));
    test_race_before_purge(s);
    st = begin_write(s);
    if (st != STORE_OK) {
        return st;
    }
    /* The row and its bin are read under the write lock: a local id can name another memory by
       now, and the row may have left Expired or Deleted since the caller looked. */
    st = load_entry_by_sync_id(s->db, sync_id, out, &s->last);
    if (st == STORE_OK && entry_bin(out, now) == STORE_BIN_LIVE) {
        store_entry_free(out);
        st = STORE_ERR_NOT_DELETED;
    }
    if (st != STORE_OK) {
        rollback_quiet(s->db);
        return st;
    }
    return hard_delete_loaded(s, now, out);
}

StoreStatus store_soft_delete_by_id(Store *s, long long id, const char *actor, const char *now,
                                    Entry *out)
{
    if (s == NULL || s->db == NULL || now == NULL || out == NULL) {
        return STORE_ERR_INTERNAL;
    }
    return soft_delete_tx(s, id, NULL, actor, now, out);
}

StoreStatus store_soft_delete_by_key(Store *s, const char *key, const char *actor, const char *now,
                                     Entry *out)
{
    if (s == NULL || s->db == NULL || key == NULL || now == NULL || out == NULL) {
        return STORE_ERR_INTERNAL;
    }
    return soft_delete_tx(s, 0, key, actor, now, out);
}

StoreStatus store_soft_delete_expired(Store *s, const char *actor, const char *now,
                                      Entry **out_entries, size_t *out_count)
{
    long long *ids = NULL;
    size_t n = 0;
    size_t i = 0;
    Entry *rows = NULL;
    StoreStatus st = STORE_OK;

    if (s == NULL || s->db == NULL || s->device_id == NULL || now == NULL || out_entries == NULL ||
        out_count == NULL) {
        return STORE_ERR_INTERNAL;
    }
    *out_entries = NULL;
    *out_count = 0U;
    st = begin_write(s);
    if (st != STORE_OK) {
        return st;
    }
    if (select_local_ids(s,
                         "SELECT local_id FROM entries WHERE deleted_at IS NULL AND expires_at IS "
                         "NOT NULL AND expires_at <= ?1 ORDER BY local_id;",
                         now, &ids, &n) != 0) {
        st = STORE_ERR_SQLITE;
        goto fail;
    }
    rows = (Entry *)calloc(n + 1U, sizeof(*rows));
    if (rows == NULL) {
        st = STORE_ERR_OOM;
        goto fail;
    }
    for (i = 0; i < n; i++) {
        Entry cur;

        memset(&cur, 0, sizeof(cur));
        st = load_entry_by_id(s->db, ids[i], &cur, &s->last);
        if (st == STORE_OK) {
            st = apply_soft_delete(s->db, ids[i], actor, now, s->device_id, cur.version_vector,
                                   &s->last);
        }
        store_entry_free(&cur);
        if (st == STORE_OK) {
            st = load_entry_by_id(s->db, ids[i], &rows[i], &s->last);
        }
        if (st != STORE_OK) {
            goto fail;
        }
    }
    if (commit_write(s) != 0) {
        st = STORE_ERR_SQLITE;
        goto fail;
    }
    free(ids);
    if (n == 0U) {
        free(rows);
        rows = NULL;
    }
    *out_entries = rows;
    *out_count = n;
    return STORE_OK;

fail:
    free(ids);
    free_entry_rows(rows, rows != NULL ? n : 0U);
    rollback_quiet(s->db);
    return st;
}

StoreStatus store_hard_delete_by_id(Store *s, long long id, StoreBin bin, const char *now,
                                    Entry *out)
{
    if (s == NULL || s->db == NULL || now == NULL || out == NULL) {
        return STORE_ERR_INTERNAL;
    }
    return hard_delete_tx(s, id, NULL, bin, now, out);
}

StoreStatus store_hard_delete_by_key(Store *s, const char *key, StoreBin bin, const char *now,
                                     Entry *out)
{
    if (s == NULL || s->db == NULL || key == NULL || now == NULL || out == NULL) {
        return STORE_ERR_INTERNAL;
    }
    return hard_delete_tx(s, 0, key, bin, now, out);
}

/* Drop all entry_tags for entry_id, then link the new set (ntags may be 0). */
static StoreStatus replace_tags(sqlite3 *db, long long entry_id, const char *const *tags,
                                size_t ntags, StoreError *serr)
{
    sqlite3_stmt *del = NULL;
    StoreStatus st = STORE_OK;
    int rc = 0;

    rc = sqlite3_prepare_v2(db, "DELETE FROM entry_tags WHERE entry_id = ?1;", -1, &del, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_int64(del, 1, entry_id);
    if (sqlite3_step(del) != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(del);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_finalize(del);

    st = union_tags(db, entry_id, tags, ntags, serr);
    if (st != STORE_OK) {
        return st;
    }
    return gc_orphan_tags(db, serr);
}

static StoreStatus update_check_args(const Store *s, long long id, const char *key_or_null,
                                     bool set_body, const char *body, const char *body_hash,
                                     bool set_tags, const char *const *tags, size_t ntags,
                                     bool set_expires, bool undelete, const char *now,
                                     const Entry *out_entry)
{
    if (s == NULL || s->db == NULL || now == NULL || out_entry == NULL) {
        return STORE_ERR_INTERNAL;
    }
    if (!set_body && !set_tags && !set_expires && !undelete) {
        return STORE_ERR_INTERNAL;
    }
    if (set_body && (body == NULL || body_hash == NULL)) {
        return STORE_ERR_INTERNAL;
    }
    if (set_tags && ntags > 0U && tags == NULL) {
        return STORE_ERR_INTERNAL;
    }
    if (key_or_null == NULL && id < 1) {
        return STORE_ERR_INTERNAL;
    }
    return STORE_OK;
}

/* Keyless body-hash uniqueness: conflict if another keyless row owns body_hash. */
static StoreStatus update_check_body_conflict(sqlite3 *db, long long entry_id, bool is_keyless,
                                              const char *body_hash, long long *out_conflict_id,
                                              StoreError *serr)
{
    long long other_id = 0;
    StoreStatus st = STORE_OK;

    if (!is_keyless) {
        return STORE_OK;
    }
    st = find_keyless_by_hash(db, body_hash, &other_id, serr);
    if (st == STORE_ERR_NOT_FOUND) {
        return STORE_OK;
    }
    if (st != STORE_OK) {
        return st;
    }
    if (other_id == entry_id) {
        return STORE_OK;
    }
    if (out_conflict_id != NULL) {
        *out_conflict_id = other_id;
    }
    return STORE_ERR_CONFLICT;
}

static StoreStatus version_vector_guard(sqlite3 *db, const char *row_vv, const char *given,
                                        StoreError *serr);

static bool same_text(const char *a, const char *b)
{
    if (a == NULL || b == NULL) {
        return a == b;
    }
    return strcmp(a, b) == 0;
}

/* The stored set, not the request's length. entry_tags collapses duplicates. */
static bool same_tag_set(const Entry *e, const char *const *tags, size_t ntags)
{
    size_t i = 0;

    for (i = 0; i < ntags; i++) {
        bool found = false;
        size_t j = 0;

        if (tags == NULL || tags[i] == NULL) {
            return false;
        }
        for (j = 0; j < e->ntags; j++) {
            if (e->tags != NULL && e->tags[j] != NULL && strcmp(e->tags[j], tags[i]) == 0) {
                found = true;
            }
        }
        if (!found) {
            return false;
        }
    }
    for (i = 0; i < e->ntags; i++) {
        bool found = false;
        size_t j = 0;

        if (e->tags == NULL || e->tags[i] == NULL) {
            return false;
        }
        for (j = 0; j < ntags; j++) {
            if (tags != NULL && tags[j] != NULL && strcmp(tags[j], e->tags[i]) == 0) {
                found = true;
            }
        }
        if (!found) {
            return false;
        }
    }
    return true;
}

/* A requested axis that does not differ is not a change. Undelete always is. */
static bool update_changes(const Entry *cur, bool set_body, const char *body, bool set_tags,
                           const char *const *tags, size_t ntags, bool set_expires,
                           const char *expires_at, bool undelete)
{
    if (undelete) {
        return true;
    }
    if (set_body && !same_text(cur->body, body)) {
        return true;
    }
    if (set_tags && !same_tag_set(cur, tags, ntags)) {
        return true;
    }
    if (set_expires && !same_text(cur->expires_at, expires_at)) {
        return true;
    }
    return false;
}

/* Apply body, tag, expiry, or restore. A no-op leaves the row and its vector. */
// NOLINTBEGIN(bugprone-easily-swappable-parameters)
static StoreStatus update_apply_changes(sqlite3 *db, const Entry *cur, bool is_keyless,
                                        bool set_body, const char *body, const char *body_hash,
                                        bool set_tags, const char *const *tags, size_t ntags,
                                        bool set_expires, EntryTimes times, bool undelete,
                                        const char *actor, const char *device_id,
                                        long long *out_conflict_id, StoreError *serr)
// NOLINTEND(bugprone-easily-swappable-parameters)
{
    bool body_changed = false;
    bool tags_changed = false;
    StoreStatus st = STORE_OK;
    long long entry_id = cur->id;

    if (!update_changes(cur, set_body, body, set_tags, tags, ntags, set_expires, times.expires_at,
                        undelete)) {
        return STORE_OK;
    }
    body_changed = (set_body && !same_text(cur->body, body)) != 0;
    tags_changed = (set_tags && !same_tag_set(cur, tags, ntags)) != 0;
    if (body_changed) {
        st = update_check_body_conflict(db, entry_id, is_keyless, body_hash, out_conflict_id, serr);
        if (st != STORE_OK) {
            return st;
        }
        st = replace_body(db, entry_id, body, body_hash, times.now, serr);
    } else {
        st = touch_updated_at(db, entry_id, times.now, serr);
    }
    if (st != STORE_OK) {
        return st;
    }
    st = set_updated_by(db, entry_id, actor, serr);
    if (st != STORE_OK) {
        return st;
    }
    if (tags_changed) {
        st = replace_tags(db, entry_id, tags, ntags, serr);
        if (st != STORE_OK) {
            return st;
        }
    }
    if (set_expires && !same_text(cur->expires_at, times.expires_at)) {
        st = write_expires_at(db, entry_id, times.expires_at, serr);
        if (st != STORE_OK) {
            return st;
        }
    }
    if (undelete) {
        st = clear_deleted_at(db, entry_id, serr);
        if (st != STORE_OK) {
            return st;
        }
    }
    st = apply_vv_bump(db, entry_id, device_id, cur->version_vector, serr);
    if (st != STORE_OK) {
        return st;
    }
    if (!body_changed && !tags_changed) {
        return STORE_OK;
    }
    return fts_resync(db, entry_id, serr);
}

StoreStatus store_update(Store *s, long long id, const StoreUpdate *u, const char *now,
                         Entry *out_entry, long long *out_conflict_id)
{
    StoreStatus st = STORE_OK;
    Entry current;
    long long entry_id = 0;
    bool is_keyless = false;

    if (out_conflict_id != NULL) {
        *out_conflict_id = 0;
    }
    if (u == NULL) {
        return STORE_ERR_INTERNAL;
    }
    st = update_check_args(s, id, u->key_or_null, u->set_body, u->body, u->body_hash, u->set_tags,
                           u->tags, u->ntags, u->set_expires, u->undelete, now, out_entry);
    if (st != STORE_OK) {
        return st;
    }

    memset(&current, 0, sizeof(current));
    memset(out_entry, 0, sizeof(*out_entry));
    st = begin_write(s);
    if (st != STORE_OK) {
        return st;
    }

    st = load_then_check_bin(s->db, id, u->key_or_null, NULL, u->bin, now, &current, &s->last);
    if (st != STORE_OK) {
        rollback_quiet(s->db);
        return st;
    }
    entry_id = current.id;
    is_keyless = (current.key == NULL);
    /* P4: current.version_vector was read in this write transaction, before any change. */
    if (u->if_version_vector != NULL) {
        st = version_vector_guard(s->db, current.version_vector, u->if_version_vector, &s->last);
        if (st != STORE_OK) {
            store_entry_free(&current);
            rollback_quiet(s->db);
            return st;
        }
    }

    st = update_apply_changes(s->db, &current, is_keyless, u->set_body, u->body, u->body_hash,
                              u->set_tags, u->tags, u->ntags, u->set_expires,
                              (EntryTimes){.now = now, .expires_at = u->expires_at}, u->undelete,
                              u->actor, s->device_id, out_conflict_id, &s->last);
    if (st != STORE_OK) {
        store_entry_free(&current);
        rollback_quiet(s->db);
        return st;
    }

    if (commit_write(s) != 0) {
        store_entry_free(&current);
        rollback_quiet(s->db);
        return STORE_ERR_SQLITE;
    }
    store_entry_free(&current);

    /* Durable past COMMIT; snapshot failure does not lose the write. */
    return load_entry_by_id(s->db, entry_id, out_entry, &s->last);
}

/* cppcheck-suppress staticFunction ; public API (store.h); used by tests, no command since plan 32
 */
StoreStatus store_purge(Store *s, StoreBin bin, const char *now, Entry **out_entries,
                        size_t *out_count)
{
    sqlite3_stmt *sel = NULL;
    sqlite3_stmt *del = NULL;
    StoreStatus st = STORE_OK;
    Entry *rows = NULL;
    size_t n = 0U;
    size_t cap = 0U;
    size_t i = 0;
    int rc = 0;
    const char *sel_sql = NULL;
    const char *del_sql = NULL;
    bool bind_now = false;

    if (s == NULL || s->db == NULL || now == NULL || out_entries == NULL || out_count == NULL) {
        return STORE_ERR_INTERNAL;
    }
    if (bin == STORE_BIN_EXPIRED) {
        sel_sql = "SELECT " K_ENTRY_COLS " "
                  "FROM entries e WHERE deleted_at IS NULL AND expires_at IS NOT NULL "
                  "AND expires_at <= ?1 ORDER BY updated_at DESC, local_id DESC;";
        del_sql = "DELETE FROM entries WHERE deleted_at IS NULL AND expires_at IS NOT NULL AND "
                  "expires_at <= ?1;";
        bind_now = true;
    } else if (bin == STORE_BIN_DELETED) {
        sel_sql = "SELECT " K_ENTRY_COLS " "
                  "FROM entries e WHERE deleted_at IS NOT NULL "
                  "ORDER BY updated_at DESC, local_id DESC;";
        del_sql = "DELETE FROM entries WHERE deleted_at IS NOT NULL;";
    } else {
        return STORE_ERR_INTERNAL;
    }
    *out_entries = NULL;
    *out_count = 0U;
    st = begin_write(s);
    if (st != STORE_OK) {
        return st;
    }

    rc = sqlite3_prepare_v2(s->db, sel_sql, -1, &sel, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(s->db, &s->last);
        rollback_quiet(s->db);
        return STORE_ERR_SQLITE;
    }
    if (bind_now) {
        (void)sqlite3_bind_text(sel, 1, now, -1, SQLITE_STATIC);
    }
    while ((rc = sqlite3_step(sel)) == SQLITE_ROW) {
        st = list_append_row(s->db, sel, &rows, &n, &cap, &s->last);
        if (st != STORE_OK) {
            (void)sqlite3_finalize(sel);
            free_entry_rows(rows, n);
            rollback_quiet(s->db);
            return st;
        }
    }
    if (rc != SQLITE_DONE) {
        capture_sqlite_error(s->db, &s->last);
        (void)sqlite3_finalize(sel);
        sel = NULL;
        free_entry_rows(rows, n);
        rollback_quiet(s->db);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_finalize(sel);
    sel = NULL;

    for (i = 0; i < n; i++) {
        st = fts_delete(s->db, rows[i].id, &s->last);
        if (st == STORE_OK) {
            st = insert_tombstone(s->db, rows[i].sync_id, now, &s->last);
        }
        if (st != STORE_OK) {
            free_entry_rows(rows, n);
            rollback_quiet(s->db);
            return st;
        }
    }

    rc = sqlite3_prepare_v2(s->db, del_sql, -1, &del, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(s->db, &s->last);
        free_entry_rows(rows, n);
        rollback_quiet(s->db);
        return STORE_ERR_SQLITE;
    }
    if (bind_now) {
        (void)sqlite3_bind_text(del, 1, now, -1, SQLITE_STATIC);
    }
    if (sqlite3_step(del) != SQLITE_DONE) {
        capture_sqlite_error(s->db, &s->last);
        (void)sqlite3_finalize(del);
        free_entry_rows(rows, n);
        rollback_quiet(s->db);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_finalize(del);

    st = gc_orphan_tags(s->db, &s->last);
    if (st != STORE_OK) {
        free_entry_rows(rows, n);
        rollback_quiet(s->db);
        return st;
    }

    if (commit_write(s) != 0) {
        free_entry_rows(rows, n);
        rollback_quiet(s->db);
        return STORE_ERR_SQLITE;
    }

    *out_entries = rows;
    *out_count = n;
    return STORE_OK;
}

StoreStatus store_purge_trash(Store *s, const char *now, Entry **out_entries, size_t *out_count)
{
    return store_purge(s, STORE_BIN_EXPIRED, now, out_entries, out_count);
}

/* ---- entry_links / rekey ------------------------------------------------- */

static const char *edge_kind_token(StoreEdgeKind k)
{
    switch (k) {
    case STORE_EDGE_RELATED:
        return "related";
    case STORE_EDGE_SUPERSEDES:
        return "supersedes";
    case STORE_EDGE_CITES:
        return "cites";
    default:
        return NULL;
    }
}

static int parse_edge_kind(const char *s, StoreEdgeKind *out)
{
    if (s == NULL || out == NULL) {
        return -1;
    }
    if (strcmp(s, "related") == 0) {
        *out = STORE_EDGE_RELATED;
        return 0;
    }
    if (strcmp(s, "supersedes") == 0) {
        *out = STORE_EDGE_SUPERSEDES;
        return 0;
    }
    if (strcmp(s, "cites") == 0) {
        *out = STORE_EDGE_CITES;
        return 0;
    }
    return -1;
}

void store_neighbor_free(StoreNeighbor *n)
{
    if (n == NULL) {
        return;
    }
    free(n->edge_updated_at);
    free(n->neighbor_key);
    free(n->neighbor_body);
    free(n->neighbor_expires_at);
    free(n->neighbor_sync_id);
    free(n->neighbor_deleted_at);
    memset(n, 0, sizeof(*n));
}

void store_neighbors_free(StoreNeighbor *rows, size_t count)
{
    size_t i = 0;
    if (rows == NULL) {
        return;
    }
    for (i = 0; i < count; i++) {
        store_neighbor_free(&rows[i]);
    }
    free(rows);
}

static StoreStatus require_entry_id(sqlite3 *db, long long id, StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    int rc = 0;

    rc = sqlite3_prepare_v2(db, "SELECT 1 FROM entries WHERE local_id = ?1;", -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_int64(stmt, 1, id);
    rc = sqlite3_step(stmt);
    if (rc == SQLITE_DONE) {
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_NOT_FOUND;
    }
    if (rc != SQLITE_ROW) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_finalize(stmt);
    return STORE_OK;
}

/* a != b always: callers reject self-links before reaching here. Sets updated_at
   and updated_by and stamps change_seq. The memory vector stays. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) — actor, then now, the write-stamp pair
static StoreStatus note_link_end(Store *s, long long id, const char *actor, const char *now)
{
    StoreStatus st = touch_updated_at(s->db, id, now, &s->last);

    if (st == STORE_OK) {
        st = set_updated_by(s->db, id, actor, &s->last);
    }
    if (st == STORE_OK) {
        st = stamp_entry(s->db, id, &s->last);
    }
    return st;
}

static StoreStatus note_link_ends(Store *s, long long a, long long b, const char *actor,
                                  const char *now)
{
    StoreStatus st = note_link_end(s, a, actor, now);

    if (st == STORE_OK) {
        st = note_link_end(s, b, actor, now);
    }
    return st;
}

static StoreStatus fill_stub(sqlite3 *db, long long subject_id, StoreEdge row, StoreEdgeKind kind,
                             const char *edge_updated, StoreNeighbor *out, StoreError *serr)
{
    Entry e;
    long long nid = (row.from_id == subject_id) ? row.to_id : row.from_id;
    StoreStatus st = STORE_OK;

    memset(out, 0, sizeof(*out));
    memset(&e, 0, sizeof(e));
    st = load_entry_by_id(db, nid, &e, serr);
    if (st != STORE_OK) {
        return st;
    }
    out->subject_id = subject_id;
    out->from_id = row.from_id;
    out->to_id = row.to_id;
    out->kind = kind;
    out->edge_updated_at = dup_str(edge_updated);
    out->neighbor_id = e.id;
    out->neighbor_key = e.key;
    e.key = NULL;
    out->neighbor_body = e.body;
    e.body = NULL;
    out->neighbor_expires_at = e.expires_at;
    e.expires_at = NULL;
    out->neighbor_sync_id = e.sync_id;
    e.sync_id = NULL;
    out->neighbor_deleted_at = e.deleted_at;
    e.deleted_at = NULL;
    store_entry_free(&e);
    if (out->edge_updated_at == NULL || out->neighbor_body == NULL ||
        out->neighbor_sync_id == NULL) {
        store_neighbor_free(out);
        return STORE_ERR_OOM;
    }
    return STORE_OK;
}

static StoreStatus supersedes_reaches(sqlite3 *db, long long start, long long target, bool *out,
                                      StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    int rc = 0;

    *out = false;
    rc = sqlite3_prepare_v2(db,
                            "WITH RECURSIVE chain(id) AS ("
                            "  SELECT to_id FROM entry_links"
                            "   WHERE from_id = ?1 AND kind = 'supersedes' AND deleted_at IS NULL"
                            "  UNION" /* set UNION, not UNION ALL: a dense DAG must not explode */
                            "  SELECT e.to_id FROM entry_links e"
                            "   JOIN chain c ON e.from_id = c.id"
                            "   WHERE e.kind = 'supersedes' AND e.deleted_at IS NULL"
                            ") SELECT 1 FROM chain WHERE id = ?2 LIMIT 1;",
                            -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_int64(stmt, 1, start);
    (void)sqlite3_bind_int64(stmt, 2, target);
    rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_finalize(stmt);
    if (rc == SQLITE_ROW) {
        *out = true;
    }
    return STORE_OK;
}

typedef enum { EDGE_ABSENT = 0, EDGE_LIVE, EDGE_DELETED } EdgePresence;

static StoreStatus find_edge(sqlite3 *db, StoreEdge edge, StoreEdgeKind kind,
                             EdgePresence *presence, StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    int rc = 0;
    const char *tok = edge_kind_token(kind);

    *presence = EDGE_ABSENT;
    if (tok == NULL) {
        return STORE_ERR_INTERNAL;
    }
    rc = sqlite3_prepare_v2(db,
                            "SELECT deleted_at FROM entry_links WHERE from_id = ?1 AND to_id = ?2 "
                            "AND kind = ?3;",
                            -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_int64(stmt, 1, edge.from_id);
    (void)sqlite3_bind_int64(stmt, 2, edge.to_id);
    (void)sqlite3_bind_text(stmt, 3, tok, -1, SQLITE_STATIC);
    rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_SQLITE;
    }
    if (rc == SQLITE_ROW) {
        *presence = (sqlite3_column_type(stmt, 0) == SQLITE_NULL) ? EDGE_LIVE : EDGE_DELETED;
    }
    (void)sqlite3_finalize(stmt);
    return STORE_OK;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) — now, then device id
static StoreStatus insert_edge(sqlite3 *db, StoreEdge edge, StoreEdgeKind kind, const char *now,
                               const char *device_id, StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    int rc = 0;
    const char *tok = edge_kind_token(kind);
    char link_id[UUID_STR_LEN + 1];
    char link_vv[VV_JSON_BUFLEN];
    enum { BIND_LINK_ID = 5, BIND_VV = 6 };

    if (tok == NULL || device_id == NULL || mint_uuid_v7(link_id) != 0) {
        return STORE_ERR_INTERNAL;
    }
    (void)snprintf(link_vv, sizeof link_vv, "{\"%s\":1}", device_id);
    rc = sqlite3_prepare_v2(db,
                            "INSERT INTO entry_links(id, from_id, to_id, kind, created_at, "
                            "updated_at, version_vector, change_seq)"
                            " VALUES (?5, ?1, ?2, ?3, ?4, ?4, ?6, 0);",
                            -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_int64(stmt, 1, edge.from_id);
    (void)sqlite3_bind_int64(stmt, 2, edge.to_id);
    (void)sqlite3_bind_text(stmt, 3, tok, -1, SQLITE_STATIC);
    (void)sqlite3_bind_text(stmt, 4, now, -1, SQLITE_STATIC);
    (void)sqlite3_bind_text(stmt, BIND_LINK_ID, link_id, -1, SQLITE_TRANSIENT);
    (void)sqlite3_bind_text(stmt, BIND_VV, link_vv, -1, SQLITE_TRANSIENT);
    rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_finalize(stmt);
    return stamp_change_seq(
        db, (ChangeSeqRow){.id = edge.from_id, .to_id = edge.to_id, .kind = tok}, serr);
}

/* +1 the link vector. deleted_at NULL keeps or revives the row; non-NULL retires it. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) — now, device id, then deleted_at
static StoreStatus touch_edge(sqlite3 *db, StoreEdge edge, StoreEdgeKind kind, const char *now,
                              const char *device_id, const char *deleted_at, StoreError *serr)
{
    sqlite3_stmt *sel = NULL;
    sqlite3_stmt *upd = NULL;
    char vv_out[VV_OUT_MAX];
    const char *tok = edge_kind_token(kind);
    const char *vv_in = NULL;
    int rc = 0;
    enum { BIND_TO = 5, BIND_KIND = 6 };

    if (tok == NULL || device_id == NULL) {
        return STORE_ERR_INTERNAL;
    }
    rc = sqlite3_prepare_v2(db,
                            "SELECT version_vector FROM entry_links WHERE from_id = ?1 AND "
                            "to_id = ?2 AND kind = ?3;",
                            -1, &sel, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_int64(sel, 1, edge.from_id);
    (void)sqlite3_bind_int64(sel, 2, edge.to_id);
    (void)sqlite3_bind_text(sel, 3, tok, -1, SQLITE_STATIC);
    rc = sqlite3_step(sel);
    if (rc != SQLITE_ROW) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(sel);
        return STORE_ERR_SQLITE;
    }
    vv_in = (const char *)sqlite3_column_text(sel, 0);
    if (vv_in == NULL || vv_increment(vv_in, device_id, vv_out, sizeof vv_out) != 0) {
        (void)sqlite3_finalize(sel);
        return STORE_ERR_INTERNAL;
    }
    (void)sqlite3_finalize(sel);
    rc = sqlite3_prepare_v2(db,
                            "UPDATE entry_links SET updated_at = ?1, version_vector = ?2, "
                            "deleted_at = ?3 WHERE from_id = ?4 AND to_id = ?5 AND kind = ?6;",
                            -1, &upd, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_text(upd, 1, now, -1, SQLITE_STATIC);
    (void)sqlite3_bind_text(upd, 2, vv_out, -1, SQLITE_TRANSIENT);
    if (deleted_at == NULL) {
        (void)sqlite3_bind_null(upd, 3);
    } else {
        (void)sqlite3_bind_text(upd, 3, deleted_at, -1, SQLITE_STATIC);
    }
    (void)sqlite3_bind_int64(upd, 4, edge.from_id);
    (void)sqlite3_bind_int64(upd, BIND_TO, edge.to_id);
    (void)sqlite3_bind_text(upd, BIND_KIND, tok, -1, SQLITE_STATIC);
    if (sqlite3_step(upd) != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(upd);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_finalize(upd);
    return stamp_change_seq(
        db, (ChangeSeqRow){.id = edge.from_id, .to_id = edge.to_id, .kind = tok}, serr);
}

StoreStatus store_get_any(Store *s, long long id, Entry *out_entry)
{
    StoreStatus st = STORE_OK;

    if (s == NULL || s->db == NULL || out_entry == NULL) {
        return STORE_ERR_INTERNAL;
    }
    memset(out_entry, 0, sizeof(*out_entry));
    memset(&s->last, 0, sizeof(s->last));
    st = load_entry_by_id(s->db, id, out_entry, &s->last);
    if (st != STORE_OK) {
        return st;
    }
    if (out_entry->deleted_at != NULL) {
        store_entry_free(out_entry);
        return STORE_ERR_NOT_FOUND;
    }
    return STORE_OK;
}

StoreStatus store_get_any_by_key(Store *s, const char *key, Entry *out_entry)
{
    StoreStatus st = STORE_OK;

    if (s == NULL || s->db == NULL || key == NULL || out_entry == NULL) {
        return STORE_ERR_INTERNAL;
    }
    memset(out_entry, 0, sizeof(*out_entry));
    memset(&s->last, 0, sizeof(s->last));
    st = load_entry_by_key(s->db, key, out_entry, &s->last);
    if (st != STORE_OK) {
        return st;
    }
    if (out_entry->deleted_at != NULL) {
        store_entry_free(out_entry);
        return STORE_ERR_NOT_FOUND;
    }
    return STORE_OK;
}

StoreStatus store_get_any_by_sync_id(Store *s, const char *sync_id, Entry *out_entry)
{
    StoreStatus st = STORE_OK;

    if (s == NULL || s->db == NULL || sync_id == NULL || out_entry == NULL) {
        return STORE_ERR_INTERNAL;
    }
    memset(out_entry, 0, sizeof(*out_entry));
    memset(&s->last, 0, sizeof(s->last));
    st = load_entry_by_sync_id(s->db, sync_id, out_entry, &s->last);
    if (st != STORE_OK) {
        return st;
    }
    if (out_entry->deleted_at != NULL) {
        store_entry_free(out_entry);
        return STORE_ERR_NOT_FOUND;
    }
    return STORE_OK;
}

StoreStatus store_get_row(Store *s, long long id, Entry *out_entry)
{
    if (s == NULL || s->db == NULL || out_entry == NULL) {
        return STORE_ERR_INTERNAL;
    }
    memset(out_entry, 0, sizeof(*out_entry));
    memset(&s->last, 0, sizeof(s->last));
    return load_entry_by_id(s->db, id, out_entry, &s->last);
}

StoreStatus store_get_row_by_key(Store *s, const char *key, Entry *out_entry)
{
    if (s == NULL || s->db == NULL || key == NULL || out_entry == NULL) {
        return STORE_ERR_INTERNAL;
    }
    memset(out_entry, 0, sizeof(*out_entry));
    memset(&s->last, 0, sizeof(s->last));
    return load_entry_by_key(s->db, key, out_entry, &s->last);
}

StoreStatus store_get_row_by_sync_id(Store *s, const char *sync_id, Entry *out_entry)
{
    if (s == NULL || s->db == NULL || sync_id == NULL || out_entry == NULL) {
        return STORE_ERR_INTERNAL;
    }
    memset(out_entry, 0, sizeof(*out_entry));
    memset(&s->last, 0, sizeof(s->last));
    return load_entry_by_sync_id(s->db, sync_id, out_entry, &s->last);
}

int store_sync_id_is_canonical(const char *s)
{
    if (uuid_v7_is_canonical(s)) {
        return 1;
    }
    return 0;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) — ends, cycle, then the edge write
StoreStatus store_link(Store *s, StoreEdge edge, StoreEdgeKind kind, const char *actor,
                       const char *now, StoreLinkAction *out_action, StoreNeighbor *out_stub)
{
    long long from_id = edge.from_id;
    long long to_id = edge.to_id;
    long long stored_from = from_id;
    long long stored_to = to_id;
    EdgePresence presence = EDGE_ABSENT;
    bool cycle = false;
    StoreStatus st = STORE_OK;

    if (s == NULL || s->db == NULL || now == NULL || out_action == NULL || out_stub == NULL) {
        return STORE_ERR_INTERNAL;
    }
    memset(out_stub, 0, sizeof(*out_stub));
    if (from_id == to_id) {
        return STORE_ERR_SELF_LINK;
    }
    if (edge_kind_token(kind) == NULL) {
        return STORE_ERR_INTERNAL;
    }
    if (kind == STORE_EDGE_RELATED) {
        stored_from = (from_id < to_id) ? from_id : to_id;
        stored_to = (from_id < to_id) ? to_id : from_id;
    }

    st = begin_write(s);
    if (st != STORE_OK) {
        return st;
    }
    st = require_entry_id(s->db, from_id, &s->last);
    if (st == STORE_OK) {
        st = require_entry_id(s->db, to_id, &s->last);
    }
    if (st != STORE_OK) {
        rollback_quiet(s->db);
        return st;
    }
    st = find_edge(s->db, (StoreEdge){.from_id = stored_from, .to_id = stored_to}, kind, &presence,
                   &s->last);
    if (st != STORE_OK) {
        rollback_quiet(s->db);
        return st;
    }
    if (kind == STORE_EDGE_SUPERSEDES && presence != EDGE_LIVE) {
        st = supersedes_reaches(s->db, to_id, from_id, &cycle, &s->last);
        if (st != STORE_OK) {
            rollback_quiet(s->db);
            return st;
        }
        if (cycle) {
            rollback_quiet(s->db);
            return STORE_ERR_CYCLE;
        }
    }
    if (presence == EDGE_LIVE || presence == EDGE_DELETED) {
        st = touch_edge(s->db, (StoreEdge){.from_id = stored_from, .to_id = stored_to}, kind, now,
                        s->device_id, NULL, &s->last);
        *out_action = (presence == EDGE_LIVE) ? STORE_LINK_MERGED : STORE_LINK_CREATED;
    } else {
        st = insert_edge(s->db, (StoreEdge){.from_id = stored_from, .to_id = stored_to}, kind, now,
                         s->device_id, &s->last);
        *out_action = STORE_LINK_CREATED;
    }
    if (st == STORE_OK) {
        st = note_link_ends(s, from_id, to_id, actor, now);
    }
    if (st != STORE_OK) {
        rollback_quiet(s->db);
        return st;
    }
    /* Read the stub inside the transaction (as store_unlink does) so a
       neighbor purged between COMMIT and the read cannot turn a committed
       link into a spurious not-found. */
    st = fill_stub(s->db, from_id, (StoreEdge){.from_id = stored_from, .to_id = stored_to}, kind,
                   now, out_stub, &s->last);
    if (st != STORE_OK) {
        rollback_quiet(s->db);
        return st;
    }
    if (commit_write(s) != 0) {
        store_neighbor_free(out_stub);
        rollback_quiet(s->db);
        return STORE_ERR_SQLITE;
    }
    return STORE_OK;
}

static StoreStatus collect_unlink_matches(sqlite3 *db, sqlite3_stmt *sel, long long subject,
                                          StoreNeighbor **out, size_t *out_n, StoreError *serr)
{
    StoreNeighbor *rows = NULL;
    size_t n = 0U;
    size_t cap = 0U;
    int rc = 0;

    *out = NULL;
    *out_n = 0U;
    while ((rc = sqlite3_step(sel)) == SQLITE_ROW) {
        StoreNeighbor stub;
        StoreEdgeKind kind = STORE_EDGE_RELATED;
        long long from_id = sqlite3_column_int64(sel, 0);
        long long to_id = sqlite3_column_int64(sel, 1);
        const char *ktok = (const char *)sqlite3_column_text(sel, 2);
        const char *upd = (const char *)sqlite3_column_text(sel, 3);
        StoreNeighbor *grown = NULL;

        if (parse_edge_kind(ktok, &kind) != 0) {
            store_neighbors_free(rows, n);
            return STORE_ERR_SQLITE;
        }
        memset(&stub, 0, sizeof(stub));
        {
            StoreStatus st = fill_stub(db, subject, (StoreEdge){.from_id = from_id, .to_id = to_id},
                                       kind, upd, &stub, serr);
            if (st != STORE_OK) {
                store_neighbors_free(rows, n);
                return st;
            }
        }
        if (n == cap) {
            size_t ncap = (cap == 0U) ? 4U : (cap * 2U);
            grown = (StoreNeighbor *)realloc(rows, ncap * sizeof(*grown));
            if (grown == NULL) {
                store_neighbor_free(&stub);
                store_neighbors_free(rows, n);
                return STORE_ERR_OOM;
            }
            rows = grown;
            cap = ncap;
        }
        rows[n] = stub;
        n++;
    }
    if (rc != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        store_neighbors_free(rows, n);
        return STORE_ERR_SQLITE;
    }
    *out = rows;
    *out_n = n;
    return STORE_OK;
}

static int bind_edge_ends(sqlite3_stmt *stmt, long long from_id, long long to_id, const char *tok)
{
    (void)sqlite3_bind_int64(stmt, 1, from_id);
    (void)sqlite3_bind_int64(stmt, 2, to_id);
    if (tok != NULL) {
        (void)sqlite3_bind_text(stmt, 3, tok, -1, SQLITE_STATIC);
    }
    return 0;
}

StoreStatus store_unlink(Store *s, long long from_id, long long to_id, const StoreEdgeKind *kind,
                         const char *actor, const char *now, StoreNeighbor **out_stubs,
                         size_t *out_count)
{
    sqlite3_stmt *sel = NULL;
    StoreStatus st = STORE_OK;
    int rc = 0;
    const char *tok = NULL;
    long long stored_from = from_id;
    long long stored_to = to_id;
    size_t i = 0;

    if (s == NULL || s->db == NULL || now == NULL || out_stubs == NULL || out_count == NULL) {
        return STORE_ERR_INTERNAL;
    }
    *out_stubs = NULL;
    *out_count = 0U;
    if (from_id == to_id) {
        return STORE_ERR_SELF_LINK;
    }
    if (kind != NULL) {
        tok = edge_kind_token(*kind);
        if (tok == NULL) {
            return STORE_ERR_INTERNAL;
        }
        if (*kind == STORE_EDGE_RELATED) {
            stored_from = (from_id < to_id) ? from_id : to_id;
            stored_to = (from_id < to_id) ? to_id : from_id;
        }
    }

    st = begin_write(s);
    if (st != STORE_OK) {
        return st;
    }

    rc = sqlite3_prepare_v2(
        s->db,
        kind == NULL ? "SELECT from_id, to_id, kind, updated_at FROM entry_links"
                       " WHERE deleted_at IS NULL AND ((from_id = ?1 AND to_id = ?2)"
                       " OR (from_id = ?2 AND to_id = ?1));"
                     : "SELECT from_id, to_id, kind, updated_at FROM entry_links"
                       " WHERE deleted_at IS NULL AND from_id = ?1 AND to_id = ?2 AND kind = ?3;",
        -1, &sel, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(s->db, &s->last);
        rollback_quiet(s->db);
        return STORE_ERR_SQLITE;
    }
    (void)bind_edge_ends(sel, stored_from, stored_to, tok);
    st = collect_unlink_matches(s->db, sel, from_id, out_stubs, out_count, &s->last);
    (void)sqlite3_finalize(sel);
    if (st != STORE_OK) {
        rollback_quiet(s->db);
        return st;
    }

    for (i = 0; i < *out_count; i++) {
        st = touch_edge(
            s->db, (StoreEdge){.from_id = (*out_stubs)[i].from_id, .to_id = (*out_stubs)[i].to_id},
            (*out_stubs)[i].kind, now, s->device_id, now, &s->last);
        if (st != STORE_OK) {
            store_neighbors_free(*out_stubs, *out_count);
            *out_stubs = NULL;
            *out_count = 0U;
            rollback_quiet(s->db);
            return st;
        }
    }
    if (*out_count > 0U) {
        st = note_link_ends(s, from_id, to_id, actor, now);
        if (st != STORE_OK) {
            store_neighbors_free(*out_stubs, *out_count);
            *out_stubs = NULL;
            *out_count = 0U;
            rollback_quiet(s->db);
            return st;
        }
    }

    if (commit_write(s) != 0) {
        store_neighbors_free(*out_stubs, *out_count);
        *out_stubs = NULL;
        *out_count = 0U;
        rollback_quiet(s->db);
        return STORE_ERR_SQLITE;
    }
    return STORE_OK;
}

static StoreStatus dup_col_opt(sqlite3_stmt *stmt, int col, char **out)
{
    *out = NULL;
    if (sqlite3_column_type(stmt, col) == SQLITE_NULL) {
        return STORE_OK;
    }
    *out = dup_str((const char *)sqlite3_column_text(stmt, col));
    return (*out == NULL) ? STORE_ERR_OOM : STORE_OK;
}

static StoreStatus dup_col_req(sqlite3_stmt *stmt, int col, char **out)
{
    *out = dup_str((const char *)sqlite3_column_text(stmt, col));
    return (*out == NULL) ? STORE_ERR_OOM : STORE_OK;
}

/* Column order of the neighbor SELECT feeding neighbors_from_stmt. */
enum {
    NCOL_SUBJECT_ID = 0,
    NCOL_FROM_ID = 1,
    NCOL_TO_ID = 2,
    NCOL_KIND = 3,
    NCOL_EDGE_UPDATED_AT = 4,
    NCOL_NEIGHBOR_ID = 5,
    NCOL_NEIGHBOR_KEY = 6,
    NCOL_NEIGHBOR_BODY = 7,
    NCOL_NEIGHBOR_EXPIRES_AT = 8,
    NCOL_NEIGHBOR_SYNC_ID = 9,
    NCOL_NEIGHBOR_DELETED_AT = 10
};

static StoreStatus neighbor_row_from_stmt(sqlite3_stmt *stmt, StoreNeighbor *row)
{
    StoreEdgeKind kind = STORE_EDGE_RELATED;
    const char *ktok = (const char *)sqlite3_column_text(stmt, NCOL_KIND);

    memset(row, 0, sizeof(*row));
    if (parse_edge_kind(ktok, &kind) != 0) {
        return STORE_ERR_SQLITE;
    }
    row->subject_id = sqlite3_column_int64(stmt, NCOL_SUBJECT_ID);
    row->from_id = sqlite3_column_int64(stmt, NCOL_FROM_ID);
    row->to_id = sqlite3_column_int64(stmt, NCOL_TO_ID);
    row->kind = kind;
    row->neighbor_id = sqlite3_column_int64(stmt, NCOL_NEIGHBOR_ID);
    if (dup_col_req(stmt, NCOL_EDGE_UPDATED_AT, &row->edge_updated_at) != STORE_OK ||
        dup_col_opt(stmt, NCOL_NEIGHBOR_KEY, &row->neighbor_key) != STORE_OK ||
        dup_col_req(stmt, NCOL_NEIGHBOR_BODY, &row->neighbor_body) != STORE_OK ||
        dup_col_opt(stmt, NCOL_NEIGHBOR_EXPIRES_AT, &row->neighbor_expires_at) != STORE_OK ||
        dup_col_req(stmt, NCOL_NEIGHBOR_SYNC_ID, &row->neighbor_sync_id) != STORE_OK ||
        dup_col_opt(stmt, NCOL_NEIGHBOR_DELETED_AT, &row->neighbor_deleted_at) != STORE_OK) {
        store_neighbor_free(row);
        return STORE_ERR_OOM;
    }
    return STORE_OK;
}

static StoreStatus neighbor_append(StoreNeighbor **rows, size_t *n, size_t *cap, StoreNeighbor *row)
{
    if (*n == *cap) {
        size_t ncap = (*cap == 0U) ? (size_t)GROW_MIN_CAP : (*cap * 2U);
        StoreNeighbor *grown = (StoreNeighbor *)realloc(*rows, ncap * sizeof(*grown));
        if (grown == NULL) {
            store_neighbor_free(row);
            store_neighbors_free(*rows, *n);
            *rows = NULL;
            *n = 0U;
            *cap = 0U;
            return STORE_ERR_OOM;
        }
        *rows = grown;
        *cap = ncap;
    }
    (*rows)[*n] = *row;
    memset(row, 0, sizeof(*row));
    (*n)++;
    return STORE_OK;
}

static StoreStatus neighbors_from_stmt(sqlite3 *db, sqlite3_stmt *stmt, StoreNeighbor **out,
                                       size_t *out_n, StoreError *serr)
{
    StoreNeighbor *rows = NULL;
    size_t n = 0U;
    size_t cap = 0U;
    int rc = 0;

    *out = NULL;
    *out_n = 0U;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        StoreNeighbor row;
        StoreStatus st = neighbor_row_from_stmt(stmt, &row);
        if (st != STORE_OK) {
            store_neighbors_free(rows, n);
            return st;
        }
        st = neighbor_append(&rows, &n, &cap, &row);
        if (st != STORE_OK) {
            return st;
        }
    }
    if (rc != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        store_neighbors_free(rows, n);
        return STORE_ERR_SQLITE;
    }
    *out = rows;
    *out_n = n;
    return STORE_OK;
}

static int build_neighbors_sql(char *sql, size_t cap, NeighborQuery query, const char *tok)
{
    size_t pos = 0U;
    int n = 0;

    n = snprintf(
        sql, cap,
        "SELECT %lld, l.from_id, l.to_id, l.kind, l.updated_at,"
        " n.local_id, n.key, n.body, n.expires_at, n.id, n.deleted_at"
        " FROM entry_links l"
        " JOIN entries n ON n.local_id = CASE WHEN l.from_id = ?1 THEN l.to_id ELSE l.from_id END"
        " WHERE l.deleted_at IS NULL AND (l.from_id = ?1 OR l.to_id = ?1)",
        query.subject_id);
    if (n < 0 || (size_t)n >= cap) {
        return -1;
    }
    pos = (size_t)n;
    if (query.dir == STORE_NEIGHBOR_OUTGOING || query.dir == STORE_NEIGHBOR_INCOMING) {
        n = snprintf(sql + pos, cap - pos,
                     query.dir == STORE_NEIGHBOR_OUTGOING
                         ? " AND (l.kind = 'related' OR l.from_id = ?1)"
                         : " AND (l.kind = 'related' OR l.to_id = ?1)");
        if (n < 0 || (size_t)n >= cap - pos) {
            return -1;
        }
        pos += (size_t)n;
    }
    if (tok != NULL) {
        n = snprintf(sql + pos, cap - pos, " AND l.kind = ?2");
        if (n < 0 || (size_t)n >= cap - pos) {
            return -1;
        }
        pos += (size_t)n;
    }
    n = snprintf(sql + pos, cap - pos, " ORDER BY l.updated_at DESC, n.local_id DESC;");
    if (n < 0 || (size_t)n >= cap - pos) {
        return -1;
    }
    return 0;
}

StoreStatus store_list_neighbors(Store *s, long long subject_id, const StoreEdgeKind *kind,
                                 StoreNeighborDir dir, const char *now, StoreNeighbor **out,
                                 size_t *out_count)
{
    enum { NEIGHBORS_SQL_CAP = 768 };
    sqlite3_stmt *stmt = NULL;
    char sql[NEIGHBORS_SQL_CAP];
    int rc = 0;
    const char *tok = NULL;
    StoreStatus st = STORE_OK;

    if (s == NULL || s->db == NULL || now == NULL || out == NULL || out_count == NULL) {
        return STORE_ERR_INTERNAL;
    }
    *out = NULL;
    *out_count = 0U;
    if (kind != NULL) {
        tok = edge_kind_token(*kind);
        if (tok == NULL) {
            return STORE_ERR_INTERNAL;
        }
    }
    if (build_neighbors_sql(sql, sizeof(sql), (NeighborQuery){.subject_id = subject_id, .dir = dir},
                            tok) != 0) {
        return STORE_ERR_INTERNAL;
    }

    memset(&s->last, 0, sizeof(s->last));
    rc = sqlite3_prepare_v2(s->db, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(s->db, &s->last);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_int64(stmt, 1, subject_id);
    if (tok != NULL) {
        (void)sqlite3_bind_text(stmt, 2, tok, -1, SQLITE_STATIC);
    }
    st = neighbors_from_stmt(s->db, stmt, out, out_count, &s->last);
    (void)sqlite3_finalize(stmt);
    return st;
}

StoreStatus store_list_neighbors_for(Store *s, const long long *ids, size_t nids, const char *now,
                                     StoreNeighbor **out, size_t *out_count)
{
    enum { NEIGHBORS_FOR_SQL_CAP = 8192 };
    sqlite3_stmt *stmt = NULL;
    char sql[NEIGHBORS_FOR_SQL_CAP];
    size_t pos = 0U;
    size_t i = 0;
    int n = 0;
    int rc = 0;
    StoreStatus st = STORE_OK;

    if (s == NULL || s->db == NULL || now == NULL || out == NULL || out_count == NULL ||
        (nids > 0U && ids == NULL)) {
        return STORE_ERR_INTERNAL;
    }
    *out = NULL;
    *out_count = 0U;
    if (nids == 0U) {
        return STORE_OK;
    }

    n = snprintf(sql, sizeof(sql),
                 "SELECT s.local_id, l.from_id, l.to_id, l.kind, l.updated_at,"
                 " n.local_id, n.key, n.body, n.expires_at, n.id, n.deleted_at"
                 " FROM entries s"
                 " JOIN entry_links l ON (l.from_id = s.local_id OR l.to_id = s.local_id)"
                 " AND l.deleted_at IS NULL"
                 " JOIN entries n ON n.local_id = CASE WHEN l.from_id = s.local_id THEN l.to_id "
                 "ELSE l.from_id END"
                 " WHERE s.local_id IN (");
    if (n < 0 || (size_t)n >= sizeof(sql)) {
        return STORE_ERR_INTERNAL;
    }
    pos = (size_t)n;
    for (i = 0; i < nids; i++) {
        n = snprintf(sql + pos, sizeof(sql) - pos, "%s?%d", (i == 0U) ? "" : ",", (int)i + 1);
        if (n < 0 || (size_t)n >= sizeof(sql) - pos) {
            return STORE_ERR_INTERNAL;
        }
        pos += (size_t)n;
    }
    n = snprintf(sql + pos, sizeof(sql) - pos, ") ORDER BY l.updated_at DESC, n.local_id DESC;");
    if (n < 0 || (size_t)n >= sizeof(sql) - pos) {
        return STORE_ERR_INTERNAL;
    }

    memset(&s->last, 0, sizeof(s->last));
    rc = sqlite3_prepare_v2(s->db, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(s->db, &s->last);
        return STORE_ERR_SQLITE;
    }
    for (i = 0; i < nids; i++) {
        (void)sqlite3_bind_int64(stmt, (int)i + 1, ids[i]);
    }
    st = neighbors_from_stmt(s->db, stmt, out, out_count, &s->last);
    (void)sqlite3_finalize(stmt);
    return st;
}

static StoreStatus load_body_hash(sqlite3 *db, long long id, char **out_hash, StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    int rc = 0;

    *out_hash = NULL;
    rc = sqlite3_prepare_v2(db, "SELECT body_hash FROM entries WHERE local_id = ?1;", -1, &stmt,
                            NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_int64(stmt, 1, id);
    rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW) {
        if (rc != SQLITE_DONE) {
            capture_sqlite_error(db, serr);
        }
        (void)sqlite3_finalize(stmt);
        return (rc == SQLITE_DONE) ? STORE_ERR_NOT_FOUND : STORE_ERR_SQLITE;
    }
    *out_hash = dup_str((const char *)sqlite3_column_text(stmt, 0));
    (void)sqlite3_finalize(stmt);
    return (*out_hash == NULL) ? STORE_ERR_OOM : STORE_OK;
}

static StoreStatus write_key(sqlite3 *db, long long id, const char *key_or_null, StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    int rc = 0;

    rc =
        sqlite3_prepare_v2(db, "UPDATE entries SET key = ?1 WHERE local_id = ?2;", -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    if (key_or_null == NULL) {
        (void)sqlite3_bind_null(stmt, 1);
    } else {
        (void)sqlite3_bind_text(stmt, 1, key_or_null, -1, SQLITE_STATIC);
    }
    (void)sqlite3_bind_int64(stmt, 2, id);
    rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_finalize(stmt);
    return STORE_OK;
}

static StoreStatus rekey_set(sqlite3 *db, long long entry_id, const char *current_key,
                             const char *new_key, long long *out_conflict_id, StoreError *serr)
{
    long long other = 0;
    StoreStatus st = STORE_OK;

    if (current_key != NULL && strcmp(current_key, new_key) == 0) {
        return STORE_OK;
    }
    st = find_id_by_key(db, new_key, &other, serr);
    if (st == STORE_OK && other != entry_id) {
        if (out_conflict_id != NULL) {
            *out_conflict_id = other;
        }
        return STORE_ERR_CONFLICT;
    }
    if (st != STORE_OK && st != STORE_ERR_NOT_FOUND) {
        return st;
    }
    return write_key(db, entry_id, new_key, serr);
}

static StoreStatus rekey_clear(sqlite3 *db, long long entry_id, const char *current_key,
                               long long *out_conflict_id, StoreError *serr)
{
    char *hash = NULL;
    long long other = 0;
    StoreStatus st = STORE_OK;

    if (current_key == NULL) {
        return STORE_OK;
    }
    st = load_body_hash(db, entry_id, &hash, serr);
    if (st != STORE_OK) {
        return st;
    }
    st = find_keyless_by_hash(db, hash, &other, serr);
    free(hash);
    if (st == STORE_OK && other != entry_id) {
        if (out_conflict_id != NULL) {
            *out_conflict_id = other;
        }
        return STORE_ERR_CONFLICT;
    }
    if (st != STORE_OK && st != STORE_ERR_NOT_FOUND) {
        return st;
    }
    return write_key(db, entry_id, NULL, serr);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) — actor, then now, the write-stamp pair
StoreStatus store_rekey(Store *s, long long id, RekeyKeys keys, StoreBin bin, const char *actor,
                        const char *now, Entry *out_entry, long long *out_conflict_id)
{
    const char *key_or_null = keys.key_or_null;
    const char *new_key_or_null = keys.new_key_or_null;
    Entry current;
    StoreStatus st = STORE_OK;
    long long entry_id = 0;
    bool unchanged = false;

    if (out_conflict_id != NULL) {
        *out_conflict_id = 0;
    }
    if (s == NULL || s->db == NULL || now == NULL || out_entry == NULL) {
        return STORE_ERR_INTERNAL;
    }
    if (key_or_null == NULL && id < 1) {
        return STORE_ERR_INTERNAL;
    }
    if (new_key_or_null != NULL && new_key_or_null[0] == '\0') {
        return STORE_ERR_INTERNAL;
    }
    memset(&current, 0, sizeof(current));
    memset(out_entry, 0, sizeof(*out_entry));
    st = begin_write(s);
    if (st != STORE_OK) {
        return st;
    }
    st = load_then_check_bin(s->db, id, key_or_null, NULL, bin, now, &current, &s->last);
    if (st != STORE_OK) {
        rollback_quiet(s->db);
        return st;
    }
    entry_id = current.id;
    if (new_key_or_null != NULL) {
        unchanged = (current.key != NULL && strcmp(current.key, new_key_or_null) == 0) != 0;
    } else {
        unchanged = current.key == NULL;
    }

    if (new_key_or_null != NULL) {
        st = rekey_set(s->db, entry_id, current.key, new_key_or_null, out_conflict_id, &s->last);
    } else {
        st = rekey_clear(s->db, entry_id, current.key, out_conflict_id, &s->last);
    }
    if (st == STORE_OK && !unchanged) {
        st = touch_updated_at(s->db, entry_id, now, &s->last);
    }
    if (st == STORE_OK && !unchanged) {
        st = set_updated_by(s->db, entry_id, actor, &s->last);
    }
    if (st == STORE_OK && !unchanged) {
        st = apply_vv_bump(s->db, entry_id, s->device_id, current.version_vector, &s->last);
    }
    if (st == STORE_OK && !unchanged) {
        st = fts_resync(s->db, entry_id, &s->last);
    }
    store_entry_free(&current);
    if (st != STORE_OK) {
        rollback_quiet(s->db);
        return st;
    }
    if (commit_write(s) != 0) {
        rollback_quiet(s->db);
        return STORE_ERR_SQLITE;
    }
    return load_entry_by_id(s->db, entry_id, out_entry, &s->last);
}

/* ---- sync import / conflicts (plan 14 stage 5, 005 Round 7) ------------- */

typedef struct {
    char *device_id;
    unsigned long long clock;
} VvPair;

static void free_tag_list(char **tags, size_t n)
{
    size_t i = 0;

    if (tags == NULL) {
        return;
    }
    for (i = 0; i < n; i++) {
        free(tags[i]);
    }
    free((void *)tags);
}

static void vv_pairs_free(VvPair *pairs, size_t n)
{
    size_t i = 0;

    if (pairs == NULL) {
        return;
    }
    for (i = 0; i < n; i++) {
        free(pairs[i].device_id);
    }
    free(pairs);
}

/* Parse compact VV object via JSON1 into heap pairs. Empty {} → n=0. */
static StoreStatus vv_parse_pairs(sqlite3 *db, const char *vv_json, VvPair **out, size_t *out_n,
                                  StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    VvPair *pairs = NULL;
    size_t n = 0U;
    size_t cap = 0U;
    int rc = 0;

    *out = NULL;
    *out_n = 0U;
    if (vv_json == NULL || vv_json[0] != '{') {
        return STORE_ERR_INTERNAL;
    }
    rc = sqlite3_prepare_v2(db, "SELECT key, CAST(value AS INTEGER) FROM json_each(?1);", -1, &stmt,
                            NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_text(stmt, 1, vv_json, -1, SQLITE_STATIC);
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        const char *key = (const char *)sqlite3_column_text(stmt, 0);
        char *copy = NULL;
        VvPair *grown = NULL;

        if (key == NULL || key[0] == '\0') {
            continue;
        }
        copy = dup_str(key);
        if (copy == NULL) {
            vv_pairs_free(pairs, n);
            (void)sqlite3_finalize(stmt);
            return STORE_ERR_OOM;
        }
        if (n == cap) {
            size_t ncap = (cap == 0U) ? (size_t)GROW_MIN_CAP : cap * 2U;
            grown = (VvPair *)realloc(pairs, ncap * sizeof(*pairs));
            if (grown == NULL) {
                free(copy);
                vv_pairs_free(pairs, n);
                (void)sqlite3_finalize(stmt);
                return STORE_ERR_OOM;
            }
            pairs = grown;
            cap = ncap;
        }
        pairs[n].device_id = copy;
        pairs[n].clock = (unsigned long long)sqlite3_column_int64(stmt, 1);
        n++;
    }
    if (rc != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(stmt);
        vv_pairs_free(pairs, n);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_finalize(stmt);
    *out = pairs;
    *out_n = n;
    return STORE_OK;
}

static unsigned long long vv_clock_of(const VvPair *pairs, size_t n, const char *device_id)
{
    size_t i = 0;

    for (i = 0; i < n; i++) {
        if (strcmp(pairs[i].device_id, device_id) == 0) {
            return pairs[i].clock;
        }
    }
    return 0ULL;
}

/*
 * -1 local dominates, 1 incoming dominates, 0 concurrent or equal.
 * Missing device key = 0. Dominates iff every counter >= and at least one >.
 */
static StoreStatus vv_compare(sqlite3 *db, const char *local_vv, const char *incoming_vv, int *out,
                              StoreError *serr)
{
    VvPair *loc = NULL;
    VvPair *inc = NULL;
    size_t nloc = 0U;
    size_t ninc = 0U;
    size_t i = 0;
    int any_loc_gt = 0;
    int any_inc_gt = 0;
    StoreStatus st = STORE_OK;

    if (out == NULL) {
        return STORE_ERR_INTERNAL;
    }
    *out = 0;
    st = vv_parse_pairs(db, local_vv, &loc, &nloc, serr);
    if (st != STORE_OK) {
        return st;
    }
    st = vv_parse_pairs(db, incoming_vv, &inc, &ninc, serr);
    if (st != STORE_OK) {
        vv_pairs_free(loc, nloc);
        return st;
    }
    for (i = 0; i < nloc; i++) {
        unsigned long long a = loc[i].clock;
        unsigned long long b = vv_clock_of(inc, ninc, loc[i].device_id);

        if (a > b) {
            any_loc_gt = 1;
        } else if (a < b) {
            any_inc_gt = 1;
        }
    }
    for (i = 0; i < ninc; i++) {
        unsigned long long b = inc[i].clock;
        unsigned long long a = vv_clock_of(loc, nloc, inc[i].device_id);

        if (b > a) {
            any_inc_gt = 1;
        } else if (b < a) {
            any_loc_gt = 1;
        }
    }
    vv_pairs_free(loc, nloc);
    vv_pairs_free(inc, ninc);
    if (any_inc_gt && !any_loc_gt) {
        *out = 1;
    } else if (any_loc_gt && !any_inc_gt) {
        *out = -1;
    } else {
        *out = 0;
    }
    return STORE_OK;
}

/* A guard token is one JSON object of device id to non-negative integer.
   json_type and json_each error on malformed JSON; CASE evaluates only the
   branch it needs, so json_valid guards them. An integer that does not fit in
   int64 fails `value != CAST(value AS INTEGER)`: SQLite reports it as integer
   and saturates the cast, so 2^63 would compare equal to 2^63-1. A repeated
   key is malformed too: vv_clock_of reads the first copy, so agreeing copies
   pass as one clock and disagreeing ones do not match themselves. */
static StoreStatus vv_reject_malformed(sqlite3 *db, const char *given, StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    int rc = 0;
    int bad = 1;

    rc = sqlite3_prepare_v2(db,
                            "SELECT CASE WHEN json_valid(?1) = 0 THEN 1 "
                            "WHEN json_type(?1) != 'object' THEN 1 "
                            "ELSE EXISTS (SELECT 1 FROM json_each(?1) "
                            "WHERE type != 'integer' OR atom < 0 OR ifnull(key, '') = '' "
                            "OR value != CAST(value AS INTEGER)) "
                            "OR EXISTS (SELECT key FROM json_each(?1) "
                            "GROUP BY key HAVING COUNT(*) > 1) END;",
                            -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_text(stmt, 1, given, -1, SQLITE_STATIC);
    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        bad = sqlite3_column_int(stmt, 0);
    }
    (void)sqlite3_finalize(stmt);
    if (rc != SQLITE_ROW) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    return bad != 0 ? STORE_ERR_BAD_VV : STORE_OK;
}

/* Equal when every device counter matches. A missing device counts as 0.
   vv_compare returns 0 for both equal and concurrent, so it cannot guard. */
static StoreStatus version_vector_guard(sqlite3 *db, const char *row_vv, const char *given,
                                        StoreError *serr)
{
    VvPair *row = NULL;
    VvPair *got = NULL;
    size_t nrow = 0U;
    size_t ngot = 0U;
    size_t i = 0U;
    StoreStatus st = STORE_OK;

    st = vv_reject_malformed(db, given, serr);
    if (st != STORE_OK) {
        return st;
    }
    /* A stored counter that does not fit int64 must not saturate into a match. */
    st = vv_reject_malformed(db, row_vv, serr);
    if (st == STORE_ERR_BAD_VV) {
        return STORE_ERR_STALE;
    }
    if (st != STORE_OK) {
        return st;
    }
    st = vv_parse_pairs(db, row_vv, &row, &nrow, serr);
    if (st != STORE_OK) {
        return st;
    }
    st = vv_parse_pairs(db, given, &got, &ngot, serr);
    if (st != STORE_OK) {
        vv_pairs_free(row, nrow);
        return st;
    }
    for (i = 0; i < nrow; i++) {
        if (row[i].clock != vv_clock_of(got, ngot, row[i].device_id)) {
            vv_pairs_free(row, nrow);
            vv_pairs_free(got, ngot);
            return STORE_ERR_STALE;
        }
    }
    for (i = 0; i < ngot; i++) {
        if (got[i].clock != vv_clock_of(row, nrow, got[i].device_id)) {
            vv_pairs_free(row, nrow);
            vv_pairs_free(got, ngot);
            return STORE_ERR_STALE;
        }
    }
    vv_pairs_free(row, nrow);
    vv_pairs_free(got, ngot);
    return STORE_OK;
}

static int vv_device_in_pairs(const VvPair *pairs, size_t count, const char *device_id)
{
    size_t i = 0;

    for (i = 0; i < count; i++) {
        if (strcmp(pairs[i].device_id, device_id) == 0) {
            return 1;
        }
    }
    return 0;
}

static int vv_append_field(char *out, size_t outlen, size_t *pos, int *first, const char *device_id,
                           unsigned long long clock)
{
    int written = 0;

    written =
        snprintf(out + *pos, outlen - *pos, "%s\"%s\":%llu", *first ? "" : ",", device_id, clock);
    if (written < 0 || (size_t)written >= outlen - *pos) {
        return -1;
    }
    *pos += (size_t)written;
    *first = 0;
    return 0;
}

/* Pairwise max of two VVs into out[outlen]. Compact JSON, no spaces. */
static StoreStatus vv_pairwise_max(sqlite3 *db, const char *a_vv, const char *b_vv, char *out,
                                   size_t outlen, StoreError *serr)
{
    VvPair *pairs_a = NULL;
    VvPair *pairs_b = NULL;
    size_t count_a = 0U;
    size_t count_b = 0U;
    size_t i = 0;
    size_t pos = 0U;
    int first = 1;
    StoreStatus st = STORE_OK;

    if (out == NULL || outlen < (size_t)VV_JSON_MIN_OUT) {
        return STORE_ERR_INTERNAL;
    }
    st = vv_parse_pairs(db, a_vv, &pairs_a, &count_a, serr);
    if (st != STORE_OK) {
        return st;
    }
    st = vv_parse_pairs(db, b_vv, &pairs_b, &count_b, serr);
    if (st != STORE_OK) {
        vv_pairs_free(pairs_a, count_a);
        return st;
    }
    out[0] = '{';
    pos = 1U;
    for (i = 0; i < count_a; i++) {
        unsigned long long clock_a = pairs_a[i].clock;
        unsigned long long clock_b = vv_clock_of(pairs_b, count_b, pairs_a[i].device_id);
        unsigned long long merged = (clock_a > clock_b) ? clock_a : clock_b;

        if (vv_append_field(out, outlen, &pos, &first, pairs_a[i].device_id, merged) != 0) {
            vv_pairs_free(pairs_a, count_a);
            vv_pairs_free(pairs_b, count_b);
            return STORE_ERR_INTERNAL;
        }
    }
    for (i = 0; i < count_b; i++) {
        /* Skip if already emitted from a's loop, including a-device with clock 0. */
        if (vv_device_in_pairs(pairs_a, count_a, pairs_b[i].device_id)) {
            continue;
        }
        if (vv_append_field(out, outlen, &pos, &first, pairs_b[i].device_id, pairs_b[i].clock) !=
            0) {
            vv_pairs_free(pairs_a, count_a);
            vv_pairs_free(pairs_b, count_b);
            return STORE_ERR_INTERNAL;
        }
    }
    vv_pairs_free(pairs_a, count_a);
    vv_pairs_free(pairs_b, count_b);
    if (pos + 1U >= outlen) {
        return STORE_ERR_INTERNAL;
    }
    out[pos] = '}';
    out[pos + 1U] = '\0';
    return STORE_OK;
}

/* Writes vv_json when it differs; only a real change takes a counter value. */
static StoreStatus write_version_vector(sqlite3 *db, long long id, const char *vv_json,
                                        StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    int rc = 0;

    rc = sqlite3_prepare_v2(db,
                            "UPDATE entries SET version_vector = ?1 WHERE local_id = ?2 AND "
                            "version_vector IS NOT ?1;",
                            -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_text(stmt, 1, vv_json, -1, SQLITE_TRANSIENT);
    (void)sqlite3_bind_int64(stmt, 2, id);
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_finalize(stmt);
    if (sqlite3_changes(db) == 0) {
        return STORE_OK;
    }
    return stamp_entry(db, id, serr);
}

/* Union a and b then bump local device; write VV (+ optional updated_at). */
// NOLINTBEGIN(bugprone-easily-swappable-parameters)
static StoreStatus vv_union_bump(sqlite3 *db, long long id, const char *a_vv, const char *b_vv,
                                 const char *device_id, const char *now_or_null, StoreError *serr)
// NOLINTEND(bugprone-easily-swappable-parameters)
{
    char maxed[VV_OUT_MAX];
    char bumped[VV_OUT_MAX];
    StoreStatus st = STORE_OK;

    st = vv_pairwise_max(db, a_vv, b_vv, maxed, sizeof(maxed), serr);
    if (st != STORE_OK) {
        return st;
    }
    if (vv_increment(maxed, device_id, bumped, sizeof(bumped)) != 0) {
        return STORE_ERR_INTERNAL;
    }
    st = write_version_vector(db, id, bumped, serr);
    if (st != STORE_OK) {
        return st;
    }
    if (now_or_null != NULL) {
        return touch_updated_at(db, id, now_or_null, serr);
    }
    return STORE_OK;
}

enum { ASCII_C0_MAX = 0x20 }; /* first printable ASCII */

static int json_putc_escape(FILE *fp, unsigned char c)
{
    switch (c) {
    case '"':
        return fputs("\\\"", fp);
    case '\\':
        return fputs("\\\\", fp);
    case '\b':
        return fputs("\\b", fp);
    case '\f':
        return fputs("\\f", fp);
    case '\n':
        return fputs("\\n", fp);
    case '\r':
        return fputs("\\r", fp);
    case '\t':
        return fputs("\\t", fp);
    default:
        if (c < (unsigned char)ASCII_C0_MAX) {
            return fprintf(fp, "\\u%04x", (unsigned)c);
        }
        return fputc((int)c, fp);
    }
}

static int json_write_string(FILE *fp, const char *s)
{
    static const char k_empty[] = "";
    const unsigned char *p = NULL;
    const char *text = (s != NULL) ? s : k_empty;

    if (fputc('"', fp) == EOF) {
        return -1;
    }
    for (p = (const unsigned char *)text; *p != '\0'; p++) {
        if (json_putc_escape(fp, *p) < 0) {
            return -1;
        }
    }
    return (fputc('"', fp) == EOF) ? -1 : 0;
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters)
static int json_write_nullable(FILE *fp, const char *name, const char *value)
// NOLINTEND(bugprone-easily-swappable-parameters)
{
    if (fprintf(fp, ",\"%s\":", name) < 0) {
        return -1;
    }
    if (value == NULL) {
        return fputs("null", fp) < 0 ? -1 : 0;
    }
    return json_write_string(fp, value);
}

static const char *bin_token_store(StoreBin bin)
{
    switch (bin) {
    case STORE_BIN_LIVE:
        return "live";
    case STORE_BIN_EXPIRED:
        return "expired";
    case STORE_BIN_DELETED:
        return "deleted";
    default:
        return NULL;
    }
}

/* Entry-like JSON without links. id is the memory UUID; local_id is the integer.
 * Caller frees *out.
 * ponytail: RFC 8259 escape is duplicated with output.c; extract if snapshots drift. */
static StoreStatus entry_snapshot_json(const Entry *e, const char *now, char **out)
{
    FILE *fp = NULL;
    char *buf = NULL;
    size_t buflen = 0U;
    const char *bin = NULL;
    size_t i = 0;

    *out = NULL;
    if (e == NULL || now == NULL || e->sync_id == NULL || e->created_by == NULL ||
        e->updated_by == NULL || !actor_json_is_canonical(e->created_by) ||
        !actor_json_is_canonical(e->updated_by) || !vv_json_is_canonical(e->version_vector)) {
        return STORE_ERR_INTERNAL;
    }
    bin = bin_token_store(store_bin_of(e->deleted_at, e->expires_at, now));
    if (bin == NULL) {
        return STORE_ERR_INTERNAL;
    }
    fp = open_memstream(&buf, &buflen);
    if (fp == NULL) {
        return STORE_ERR_OOM;
    }
    if (fputs("{\"id\":", fp) < 0 || json_write_string(fp, e->sync_id) != 0 ||
        fprintf(fp, ",\"local_id\":%lld", e->id) < 0 ||
        json_write_nullable(fp, "key", e->key) != 0 || fprintf(fp, ",\"body\":") < 0 ||
        json_write_string(fp, e->body) != 0 || fputs(",\"tags\":[", fp) < 0) {
        (void)fclose(fp);
        free(buf);
        return STORE_ERR_OOM;
    }
    for (i = 0; i < e->ntags; i++) {
        if (i > 0U && fputc(',', fp) == EOF) {
            (void)fclose(fp);
            free(buf);
            return STORE_ERR_OOM;
        }
        if (json_write_string(fp, e->tags[i]) != 0) {
            (void)fclose(fp);
            free(buf);
            return STORE_ERR_OOM;
        }
    }
    if (fputs("]", fp) < 0 ||
        fprintf(fp, ",\"created_by\":%s,\"updated_by\":%s", e->created_by, e->updated_by) < 0 ||
        fprintf(fp, ",\"created_at\":") < 0 || json_write_string(fp, e->created_at) != 0 ||
        fprintf(fp, ",\"updated_at\":") < 0 || json_write_string(fp, e->updated_at) != 0 ||
        json_write_nullable(fp, "expires_at", e->expires_at) != 0 ||
        json_write_nullable(fp, "deleted_at", e->deleted_at) != 0 || fprintf(fp, ",\"bin\":") < 0 ||
        json_write_string(fp, bin) != 0 ||
        fprintf(fp, ",\"version_vector\":%s}", e->version_vector) < 0) {
        (void)fclose(fp);
        free(buf);
        return STORE_ERR_OOM;
    }
    if (fclose(fp) != 0) {
        free(buf);
        return STORE_ERR_OOM;
    }
    *out = buf;
    return STORE_OK;
}

const char *store_conflict_reason_str(StoreConflictReason reason)
{
    switch (reason) {
    case STORE_CONFLICT_CONCURRENT_VV:
        return "concurrent_vv";
    case STORE_CONFLICT_KEY_CLASH:
        return "key_clash";
    case STORE_CONFLICT_HASH_CLASH:
        return "hash_clash";
    default:
        return NULL;
    }
}

static StoreStatus conflict_reason_parse(const char *s, StoreConflictReason *out)
{
    if (s == NULL || out == NULL) {
        return STORE_ERR_INTERNAL;
    }
    if (strcmp(s, "concurrent_vv") == 0) {
        *out = STORE_CONFLICT_CONCURRENT_VV;
        return STORE_OK;
    }
    if (strcmp(s, "key_clash") == 0) {
        *out = STORE_CONFLICT_KEY_CLASH;
        return STORE_OK;
    }
    if (strcmp(s, "hash_clash") == 0) {
        *out = STORE_CONFLICT_HASH_CLASH;
        return STORE_OK;
    }
    return STORE_ERR_INTERNAL;
}

static StoreStatus insert_conflict(sqlite3 *db, const char *sync_id, StoreConflictReason reason,
                                   const char *local_json, const char *incoming_json,
                                   const char *now, const char *origin, long long *out_id,
                                   StoreError *serr)
{
    enum {
        BIND_SYNC = 1,
        BIND_REASON = 2,
        BIND_LOCAL = 3,
        BIND_INCOMING = 4,
        BIND_CREATED = 5,
        BIND_ORIGIN = 6
    };
    sqlite3_stmt *stmt = NULL;
    const char *r = store_conflict_reason_str(reason);
    int rc = 0;

    if (r == NULL || sync_id == NULL || local_json == NULL || incoming_json == NULL ||
        now == NULL) {
        return STORE_ERR_INTERNAL;
    }
    rc = sqlite3_prepare_v2(db,
                            "INSERT INTO conflicts(sync_id, reason, local_json, incoming_json, "
                            "created_at, origin) VALUES (?1, ?2, ?3, ?4, ?5, ?6);",
                            -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_text(stmt, BIND_SYNC, sync_id, -1, SQLITE_STATIC);
    (void)sqlite3_bind_text(stmt, BIND_REASON, r, -1, SQLITE_STATIC);
    (void)sqlite3_bind_text(stmt, BIND_LOCAL, local_json, -1, SQLITE_STATIC);
    (void)sqlite3_bind_text(stmt, BIND_INCOMING, incoming_json, -1, SQLITE_STATIC);
    (void)sqlite3_bind_text(stmt, BIND_CREATED, now, -1, SQLITE_STATIC);
    if (origin != NULL) {
        (void)sqlite3_bind_text(stmt, BIND_ORIGIN, origin, -1, SQLITE_STATIC);
    } else {
        (void)sqlite3_bind_null(stmt, BIND_ORIGIN);
    }
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_finalize(stmt);
    *out_id = sqlite3_last_insert_rowid(db);
    return STORE_OK;
}

/* Refresh snapshots on an existing open conflict (same sync_id + reason). */
static StoreStatus update_conflict_snapshots(sqlite3 *db, long long id, const char *local_json,
                                             const char *incoming_json, const char *origin,
                                             StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    int rc = 0;

    rc = sqlite3_prepare_v2(db,
                            "UPDATE conflicts SET local_json = ?1, incoming_json = ?2, origin = ?3 "
                            "WHERE id = ?4;",
                            -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_text(stmt, 1, local_json, -1, SQLITE_STATIC);
    (void)sqlite3_bind_text(stmt, 2, incoming_json, -1, SQLITE_STATIC);
    if (origin != NULL) {
        (void)sqlite3_bind_text(stmt, 3, origin, -1, SQLITE_STATIC);
    } else {
        (void)sqlite3_bind_null(stmt, 3);
    }
    (void)sqlite3_bind_int64(stmt, 4, id);
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_finalize(stmt);
    return STORE_OK;
}

/* Find open conflict by sync_id + reason. NOT_FOUND if none. */
static StoreStatus find_open_conflict(sqlite3 *db, const char *sync_id, StoreConflictReason reason,
                                      long long *out_id, StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    const char *r = store_conflict_reason_str(reason);
    int rc = 0;

    if (r == NULL || sync_id == NULL || out_id == NULL) {
        return STORE_ERR_INTERNAL;
    }
    *out_id = 0;
    rc = sqlite3_prepare_v2(db,
                            "SELECT id FROM conflicts WHERE sync_id = ?1 AND reason = ?2 "
                            "ORDER BY id ASC LIMIT 1;",
                            -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_text(stmt, 1, sync_id, -1, SQLITE_STATIC);
    (void)sqlite3_bind_text(stmt, 2, r, -1, SQLITE_STATIC);
    rc = sqlite3_step(stmt);
    if (rc == SQLITE_DONE) {
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_NOT_FOUND;
    }
    if (rc != SQLITE_ROW) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_SQLITE;
    }
    *out_id = sqlite3_column_int64(stmt, 0);
    (void)sqlite3_finalize(stmt);
    return STORE_OK;
}

/* Insert or refresh an open conflict by (sync_id, reason). *out_id is that row. */
static StoreStatus upsert_conflict(sqlite3 *db, const char *sync_id, StoreConflictReason reason,
                                   const char *local_json, const char *incoming_json,
                                   const char *now, const char *origin, long long *out_id,
                                   StoreError *serr)
{
    StoreStatus st = find_open_conflict(db, sync_id, reason, out_id, serr);

    if (st == STORE_OK) {
        return update_conflict_snapshots(db, *out_id, local_json, incoming_json, origin, serr);
    }
    if (st != STORE_ERR_NOT_FOUND) {
        return st;
    }
    return insert_conflict(db, sync_id, reason, local_json, incoming_json, now, origin, out_id,
                           serr);
}

/*
 * Record or refresh a concurrent_vv conflict after pairwise-maxing local VV
 * (decision:sync-import-reimport-idempotent — re-import must not add another row).
 * *out_conflict_id is the row opened or refreshed.
 */
// NOLINTBEGIN(bugprone-easily-swappable-parameters)
static StoreStatus record_concurrent_vv(sqlite3 *db, const Entry *local, const Entry *incoming_view,
                                        const char *incoming_vv, const char *now,
                                        const char *origin, long long *out_conflict_id,
                                        StoreError *serr)
// NOLINTEND(bugprone-easily-swappable-parameters)
{
    char maxed[VV_OUT_MAX];
    char *local_json = NULL;
    char *incoming_json = NULL;
    StoreStatus st = STORE_OK;
    Entry refreshed;

    st = vv_pairwise_max(db, local->version_vector, incoming_vv, maxed, sizeof(maxed), serr);
    if (st != STORE_OK) {
        return st;
    }
    st = write_version_vector(db, local->id, maxed, serr);
    if (st != STORE_OK) {
        return st;
    }

    memset(&refreshed, 0, sizeof(refreshed));
    st = load_entry_by_id(db, local->id, &refreshed, serr);
    if (st != STORE_OK) {
        return st;
    }
    st = entry_snapshot_json(&refreshed, now, &local_json);
    store_entry_free(&refreshed);
    if (st != STORE_OK) {
        return st;
    }
    st = entry_snapshot_json(incoming_view, now, &incoming_json);
    if (st != STORE_OK) {
        free(local_json);
        return st;
    }

    st = upsert_conflict(db, local->sync_id, STORE_CONFLICT_CONCURRENT_VV, local_json,
                         incoming_json, now, origin, out_conflict_id, serr);
    free(local_json);
    free(incoming_json);
    return st;
}

static StoreStatus delete_conflict_row(sqlite3 *db, long long id, StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    int rc = 0;

    rc = sqlite3_prepare_v2(db, "DELETE FROM conflicts WHERE id = ?1;", -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_int64(stmt, 1, id);
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_finalize(stmt);
    return STORE_OK;
}

/* Insert preserving sync_id / VV / timestamps / deleted_at (no mint, no bump).
   created_actor and updated_actor are kind tokens or canonical actor JSON. */
static StoreStatus insert_entry_imported(sqlite3 *db, const char *key_or_null, const char *body,
                                         const char *body_hash, const char *created_actor,
                                         const char *updated_actor, const char *created_at,
                                         const char *updated_at, const char *expires_at,
                                         const char *sync_id, const char *deleted_at,
                                         const char *vv_json, long long *out_id, StoreError *serr)
{
    enum {
        BIND_KEY = 1,
        BIND_BODY = 2,
        BIND_BODY_HASH = 3,
        BIND_CREATED_BY = 4,
        BIND_CREATED_AT = 5,
        BIND_UPDATED_AT = 6,
        BIND_EXPIRES_AT = 7,
        BIND_SYNC_ID = 8,
        BIND_DELETED_AT = 9,
        BIND_VV = 10,
        BIND_UPDATED_BY = 11
    };
    char created_json[ACTOR_JSON_CAP];
    char updated_json[ACTOR_JSON_CAP];
    sqlite3_stmt *stmt = NULL;
    StoreStatus st = STORE_OK;
    int rc = 0;

    if (body == NULL || body_hash == NULL || created_actor == NULL || updated_actor == NULL ||
        created_at == NULL || updated_at == NULL || sync_id == NULL || vv_json == NULL ||
        out_id == NULL) {
        return STORE_ERR_INTERNAL;
    }
    st = actor_resolve(created_actor, created_json, sizeof created_json);
    if (st == STORE_OK) {
        st = actor_resolve(updated_actor, updated_json, sizeof updated_json);
    }
    if (st != STORE_OK) {
        return st;
    }
    rc = sqlite3_prepare_v2(db,
                            "INSERT INTO entries(key, body, body_hash, created_by, updated_by, "
                            "created_at, updated_at, expires_at, id, deleted_at, version_vector, "
                            "change_seq) VALUES (?1, ?2, ?3, ?4, ?11, ?5, ?6, ?7, ?8, ?9, ?10, 0);",
                            -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    if (key_or_null == NULL) {
        (void)sqlite3_bind_null(stmt, BIND_KEY);
    } else {
        (void)sqlite3_bind_text(stmt, BIND_KEY, key_or_null, -1, SQLITE_STATIC);
    }
    (void)sqlite3_bind_text(stmt, BIND_BODY, body, -1, SQLITE_STATIC);
    (void)sqlite3_bind_text(stmt, BIND_BODY_HASH, body_hash, -1, SQLITE_STATIC);
    (void)sqlite3_bind_text(stmt, BIND_CREATED_BY, created_json, -1, SQLITE_TRANSIENT);
    (void)sqlite3_bind_text(stmt, BIND_UPDATED_BY, updated_json, -1, SQLITE_TRANSIENT);
    (void)sqlite3_bind_text(stmt, BIND_CREATED_AT, created_at, -1, SQLITE_STATIC);
    (void)sqlite3_bind_text(stmt, BIND_UPDATED_AT, updated_at, -1, SQLITE_STATIC);
    if (expires_at == NULL) {
        (void)sqlite3_bind_null(stmt, BIND_EXPIRES_AT);
    } else {
        (void)sqlite3_bind_text(stmt, BIND_EXPIRES_AT, expires_at, -1, SQLITE_STATIC);
    }
    (void)sqlite3_bind_text(stmt, BIND_SYNC_ID, sync_id, -1, SQLITE_STATIC);
    if (deleted_at == NULL) {
        (void)sqlite3_bind_null(stmt, BIND_DELETED_AT);
    } else {
        (void)sqlite3_bind_text(stmt, BIND_DELETED_AT, deleted_at, -1, SQLITE_STATIC);
    }
    (void)sqlite3_bind_text(stmt, BIND_VV, vv_json, -1, SQLITE_STATIC);
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_SQLITE;
    }
    *out_id = sqlite3_last_insert_rowid(db);
    (void)sqlite3_finalize(stmt);
    return stamp_entry(db, *out_id, serr);
}

static int keys_equal(const char *a, const char *b)
{
    if (a == NULL && b == NULL) {
        return 1;
    }
    if (a == NULL || b == NULL) {
        return 0;
    }
    return strcmp(a, b) == 0;
}

static int delete_state_equal(const char *a, const char *b)
{
    return (a == NULL) == (b == NULL);
}

static int tags_equal(char *const *a, size_t count_a, char *const *b, size_t count_b)
{
    size_t i = 0;

    if (count_a != count_b) {
        return 0;
    }
    for (i = 0; i < count_a; i++) {
        if (a[i] == NULL || b[i] == NULL || strcmp(a[i], b[i]) != 0) {
            return 0;
        }
    }
    return 1;
}

/* True if key is taken by a row whose sync_id != except_sync_id (NULL = any). */
// NOLINTBEGIN(bugprone-easily-swappable-parameters)
static StoreStatus key_taken_by_other(sqlite3 *db, const char *key, const char *except_sync_id,
                                      long long *out_id, int *taken, StoreError *serr)
// NOLINTEND(bugprone-easily-swappable-parameters)
{
    long long id = 0;
    StoreStatus st = STORE_OK;
    Entry e;

    *taken = 0;
    if (out_id != NULL) {
        *out_id = 0;
    }
    if (key == NULL) {
        return STORE_OK;
    }
    st = find_id_by_key(db, key, &id, serr);
    if (st == STORE_ERR_NOT_FOUND) {
        return STORE_OK;
    }
    if (st != STORE_OK) {
        return st;
    }
    memset(&e, 0, sizeof(e));
    st = load_entry_by_id(db, id, &e, serr);
    if (st != STORE_OK) {
        return st;
    }
    if (except_sync_id != NULL && e.sync_id != NULL && strcmp(e.sync_id, except_sync_id) == 0) {
        store_entry_free(&e);
        return STORE_OK;
    }
    store_entry_free(&e);
    *taken = 1;
    if (out_id != NULL) {
        *out_id = id;
    }
    return STORE_OK;
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters)
static StoreStatus hash_taken_by_other(sqlite3 *db, const char *body_hash,
                                       const char *except_sync_id, long long *out_id, int *taken,
                                       StoreError *serr)
// NOLINTEND(bugprone-easily-swappable-parameters)
{
    long long id = 0;
    StoreStatus st = STORE_OK;
    Entry e;

    *taken = 0;
    if (out_id != NULL) {
        *out_id = 0;
    }
    if (body_hash == NULL) {
        return STORE_OK;
    }
    st = find_keyless_by_hash(db, body_hash, &id, serr);
    if (st == STORE_ERR_NOT_FOUND) {
        return STORE_OK;
    }
    if (st != STORE_OK) {
        return st;
    }
    memset(&e, 0, sizeof(e));
    st = load_entry_by_id(db, id, &e, serr);
    if (st != STORE_OK) {
        return st;
    }
    if (except_sync_id != NULL && e.sync_id != NULL && strcmp(e.sync_id, except_sync_id) == 0) {
        store_entry_free(&e);
        return STORE_OK;
    }
    store_entry_free(&e);
    *taken = 1;
    if (out_id != NULL) {
        *out_id = id;
    }
    return STORE_OK;
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters)
static StoreStatus apply_incoming_fields(sqlite3 *db, long long id, const char *key_or_null,
                                         const char *body, const char *body_hash,
                                         const char *created_actor, const char *updated_actor,
                                         const char *expires_at, const char *deleted_at,
                                         const char *updated_at, char *const *tags, size_t ntags,
                                         StoreError *serr)
// NOLINTEND(bugprone-easily-swappable-parameters)
{
    enum {
        BIND_KEY = 1,
        BIND_BODY = 2,
        BIND_BODY_HASH = 3,
        BIND_EXPIRES_AT = 4,
        BIND_DELETED_AT = 5,
        BIND_UPDATED_AT = 6,
        BIND_ID = 7,
        BIND_CREATED_BY = 8,
        BIND_UPDATED_BY = 9
    };
    char created_json[ACTOR_JSON_CAP];
    char updated_json[ACTOR_JSON_CAP];
    sqlite3_stmt *stmt = NULL;
    StoreStatus st = STORE_OK;
    int rc = 0;

    /* Sync keeps the author's actors and updated_at (008-18). */
    if (created_actor == NULL || updated_actor == NULL || updated_at == NULL) {
        return STORE_ERR_INTERNAL;
    }
    st = actor_resolve(created_actor, created_json, sizeof created_json);
    if (st == STORE_OK) {
        st = actor_resolve(updated_actor, updated_json, sizeof updated_json);
    }
    if (st != STORE_OK) {
        return st;
    }
    rc = sqlite3_prepare_v2(db,
                            "UPDATE entries SET key = ?1, body = ?2, body_hash = ?3, "
                            "expires_at = ?4, deleted_at = ?5, updated_at = ?6, "
                            "created_by = ?8, updated_by = ?9 WHERE local_id = ?7;",
                            -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    if (key_or_null == NULL) {
        (void)sqlite3_bind_null(stmt, BIND_KEY);
    } else {
        (void)sqlite3_bind_text(stmt, BIND_KEY, key_or_null, -1, SQLITE_STATIC);
    }
    (void)sqlite3_bind_text(stmt, BIND_BODY, body, -1, SQLITE_STATIC);
    (void)sqlite3_bind_text(stmt, BIND_BODY_HASH, body_hash, -1, SQLITE_STATIC);
    if (expires_at == NULL) {
        (void)sqlite3_bind_null(stmt, BIND_EXPIRES_AT);
    } else {
        (void)sqlite3_bind_text(stmt, BIND_EXPIRES_AT, expires_at, -1, SQLITE_STATIC);
    }
    if (deleted_at == NULL) {
        (void)sqlite3_bind_null(stmt, BIND_DELETED_AT);
    } else {
        (void)sqlite3_bind_text(stmt, BIND_DELETED_AT, deleted_at, -1, SQLITE_STATIC);
    }
    (void)sqlite3_bind_text(stmt, BIND_UPDATED_AT, updated_at, -1, SQLITE_STATIC);
    (void)sqlite3_bind_int64(stmt, BIND_ID, id);
    (void)sqlite3_bind_text(stmt, BIND_CREATED_BY, created_json, -1, SQLITE_TRANSIENT);
    (void)sqlite3_bind_text(stmt, BIND_UPDATED_BY, updated_json, -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_finalize(stmt);
    st = replace_tags(db, id, (const char *const *)tags, ntags, serr);
    if (st != STORE_OK) {
        return st;
    }
    return fts_resync(db, id, serr);
}

static StoreStatus record_clash(sqlite3 *db, long long local_id, const Entry *incoming_view,
                                const char *now, StoreConflictReason reason, const char *sync_id,
                                const char *origin, long long *out_conflict_id, StoreError *serr)
{
    Entry local;
    char *local_json = NULL;
    char *incoming_json = NULL;
    StoreStatus st = STORE_OK;

    memset(&local, 0, sizeof(local));
    st = load_entry_by_id(db, local_id, &local, serr);
    if (st != STORE_OK) {
        return st;
    }
    st = entry_snapshot_json(&local, now, &local_json);
    if (st != STORE_OK) {
        store_entry_free(&local);
        return st;
    }
    st = entry_snapshot_json(incoming_view, now, &incoming_json);
    store_entry_free(&local);
    if (st != STORE_OK) {
        free(local_json);
        return st;
    }
    st = upsert_conflict(db, sync_id, reason, local_json, incoming_json, now, origin,
                         out_conflict_id, serr);
    free(local_json);
    free(incoming_json);
    return st;
}

/* Plan 23: every memory write stamps updated_by as import. */
static const char k_import_actor[] = "{\"kind\":\"import\",\"id\":null}";
static const char k_human_actor[] = "{\"kind\":\"human\",\"id\":null}";
static const char k_empty_vv[] = "{}";

static char *import_alias(const char *s);

typedef struct {
    long long foreign_id;
    char *key;
    char *body;
    char *body_hash;
    char *source;                    /* v4/v5 token. Not stored. */
    char actor_json[ACTOR_JSON_CAP]; /* canonical created_by; empty when invalid */
    char *created_at;
    char *updated_at;
    char *expires_at;
    char *sync_id;
    char *deleted_at;
    char *version_vector;
    char **tags;
    size_t ntags;
} ImportRow;

static void import_row_free(ImportRow *r)
{
    if (r == NULL) {
        return;
    }
    free(r->key);
    free(r->body);
    free(r->body_hash);
    free(r->source);
    free(r->created_at);
    free(r->updated_at);
    free(r->expires_at);
    free(r->sync_id);
    free(r->deleted_at);
    free(r->version_vector);
    free_tag_list(r->tags, r->ntags);
    memset(r, 0, sizeof(*r));
}

static StoreStatus import_row_from_stmt(sqlite3 *src, sqlite3_stmt *stmt, ImportRow *out,
                                        StoreError *serr)
{
    enum {
        COL_ID = 0,
        COL_KEY = 1,
        COL_BODY = 2,
        COL_BODY_HASH = 3,
        COL_SOURCE = 4,
        COL_CREATED_AT = 5,
        COL_UPDATED_AT = 6,
        COL_EXPIRES_AT = 7,
        COL_SYNC_ID = 8,
        COL_DELETED_AT = 9,
        COL_VV = 10
    };
    StoreStatus st = STORE_OK;
    const unsigned char *u = NULL;

    memset(out, 0, sizeof(*out));
    out->foreign_id = sqlite3_column_int64(stmt, COL_ID);
    if (sqlite3_column_type(stmt, COL_KEY) != SQLITE_NULL) {
        out->key = dup_str((const char *)sqlite3_column_text(stmt, COL_KEY));
        if (out->key == NULL) {
            return STORE_ERR_OOM;
        }
    }
    u = sqlite3_column_text(stmt, COL_BODY);
    out->body = dup_str(u != NULL ? (const char *)u : "");
    u = sqlite3_column_text(stmt, COL_BODY_HASH);
    out->body_hash = dup_str(u != NULL ? (const char *)u : "");
    u = sqlite3_column_text(stmt, COL_SOURCE);
    out->source = dup_str(u != NULL ? (const char *)u : "unknown");
    /* A valid v4/v5 token always resolves. Invalid tokens stay for the row check. unknown is human.
     */
    if (out->source != NULL && source_is_valid(out->source)) {
        const char *kind = (strcmp(out->source, "unknown") == 0) ? "human" : out->source;

        (void)actor_json((Actor){.kind = kind}, out->actor_json, sizeof out->actor_json);
    }
    u = sqlite3_column_text(stmt, COL_CREATED_AT);
    out->created_at = dup_str(u != NULL ? (const char *)u : "");
    u = sqlite3_column_text(stmt, COL_UPDATED_AT);
    out->updated_at = dup_str(u != NULL ? (const char *)u : "");
    if (sqlite3_column_type(stmt, COL_EXPIRES_AT) != SQLITE_NULL) {
        out->expires_at = dup_str((const char *)sqlite3_column_text(stmt, COL_EXPIRES_AT));
        if (out->expires_at == NULL) {
            import_row_free(out);
            return STORE_ERR_OOM;
        }
    }
    u = sqlite3_column_text(stmt, COL_SYNC_ID);
    out->sync_id = dup_str(u != NULL ? (const char *)u : "");
    if (sqlite3_column_type(stmt, COL_DELETED_AT) != SQLITE_NULL) {
        out->deleted_at = dup_str((const char *)sqlite3_column_text(stmt, COL_DELETED_AT));
        if (out->deleted_at == NULL) {
            import_row_free(out);
            return STORE_ERR_OOM;
        }
    }
    u = sqlite3_column_text(stmt, COL_VV);
    out->version_vector = dup_str(u != NULL ? (const char *)u : "{}");
    if (out->body == NULL || out->body_hash == NULL || out->source == NULL ||
        out->created_at == NULL || out->updated_at == NULL || out->sync_id == NULL ||
        out->version_vector == NULL) {
        import_row_free(out);
        return STORE_ERR_OOM;
    }
    st = load_tags(src, out->foreign_id, &out->tags, &out->ntags, serr);
    if (st != STORE_OK) {
        import_row_free(out);
        return st;
    }
    return STORE_OK;
}

/* v6 source: id is the UUID, local_id is the integer, actors are JSON. */
static StoreStatus import_row_from_stmt_v6(sqlite3 *src, sqlite3_stmt *stmt, ImportRow *out,
                                           StoreError *serr)
{
    enum {
        COL_LOCAL = 0,
        COL_KEY = 1,
        COL_BODY = 2,
        COL_BODY_HASH = 3,
        COL_CREATED_BY = 4,
        COL_UPDATED_BY = 5,
        COL_CREATED_AT = 6,
        COL_UPDATED_AT = 7,
        COL_EXPIRES_AT = 8,
        COL_ID = 9,
        COL_DELETED_AT = 10,
        COL_VV = 11
    };
    StoreStatus st = STORE_OK;
    const unsigned char *u = NULL;

    memset(out, 0, sizeof(*out));
    out->foreign_id = sqlite3_column_int64(stmt, COL_LOCAL);
    if (sqlite3_column_type(stmt, COL_KEY) != SQLITE_NULL) {
        out->key = dup_str((const char *)sqlite3_column_text(stmt, COL_KEY));
        if (out->key == NULL) {
            return STORE_ERR_OOM;
        }
    }
    u = sqlite3_column_text(stmt, COL_BODY);
    out->body = dup_str(u != NULL ? (const char *)u : "");
    u = sqlite3_column_text(stmt, COL_BODY_HASH);
    out->body_hash = dup_str(u != NULL ? (const char *)u : "");
    out->source = dup_str("human"); /* unused; actors come from JSON */
    u = sqlite3_column_text(stmt, COL_CREATED_BY);
    if (u == NULL ||
        !actor_json_store_to_canonical((const char *)u, out->actor_json, sizeof out->actor_json)) {
        /* Empty: import_row_bad_field rejects the row as created_by
           (decision:plan23-review-g2-from-db-actors), never a human row. */
        out->actor_json[0] = '\0';
    }
    /* ImportRow carries one actor, created_by. updated_by is always import (G-33). */
    u = sqlite3_column_text(stmt, COL_CREATED_AT);
    out->created_at = dup_str(u != NULL ? (const char *)u : "");
    u = sqlite3_column_text(stmt, COL_UPDATED_AT);
    out->updated_at = dup_str(u != NULL ? (const char *)u : "");
    if (sqlite3_column_type(stmt, COL_EXPIRES_AT) != SQLITE_NULL) {
        out->expires_at = dup_str((const char *)sqlite3_column_text(stmt, COL_EXPIRES_AT));
        if (out->expires_at == NULL) {
            import_row_free(out);
            return STORE_ERR_OOM;
        }
    }
    u = sqlite3_column_text(stmt, COL_ID);
    out->sync_id = dup_str(u != NULL ? (const char *)u : "");
    if (sqlite3_column_type(stmt, COL_DELETED_AT) != SQLITE_NULL) {
        out->deleted_at = dup_str((const char *)sqlite3_column_text(stmt, COL_DELETED_AT));
        if (out->deleted_at == NULL) {
            import_row_free(out);
            return STORE_ERR_OOM;
        }
    }
    u = sqlite3_column_text(stmt, COL_VV);
    out->version_vector = dup_str(u != NULL ? (const char *)u : "{}");
    if (out->body == NULL || out->body_hash == NULL || out->source == NULL ||
        out->created_at == NULL || out->updated_at == NULL || out->sync_id == NULL ||
        out->version_vector == NULL) {
        import_row_free(out);
        return STORE_ERR_OOM;
    }
    st = load_tags(src, out->foreign_id, &out->tags, &out->ntags, serr);
    if (st != STORE_OK) {
        import_row_free(out);
        return st;
    }
    return STORE_OK;
}

/* Doubling growth for the two result lists. */
static StoreStatus import_grow(void **items, size_t n, size_t *cap, size_t size)
{
    size_t ncap = 0U;
    void *grown = NULL;

    if (n < *cap) {
        return STORE_OK;
    }
    ncap = (*cap == 0U) ? (size_t)GROW_MIN_CAP : *cap * 2U;
    grown = realloc(*items, ncap * size);
    if (grown == NULL) {
        return STORE_ERR_OOM;
    }
    *items = grown;
    *cap = ncap;
    return STORE_OK;
}

/* A conflict row this import opened or refreshed. st is the status of the call
   that recorded it; the id is kept only when that call succeeded. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) a status and a row id
static StoreStatus import_note_conflict(StoreImportResult *r, StoreStatus st, long long id)
{
    if (st != STORE_OK) {
        return st;
    }
    st = import_grow((void **)&r->conflict_ids, r->nconflict_ids, &r->conflict_cap,
                     sizeof(*r->conflict_ids));
    if (st != STORE_OK) {
        return st;
    }
    r->conflict_ids[r->nconflict_ids++] = id;
    return STORE_OK;
}

static StoreStatus conflicts_select(sqlite3 *db, const char *ids_json, StoreConflict **out_rows,
                                    size_t *out_count, StoreError *serr);

/* Borrowed for the duration of store_import / store_import_doc (conflicts.origin). */
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) one per thread
static _Thread_local const char *g_import_origin;

enum { IMPORT_SOURCE_V6 = 6 }; /* the first source schema with entries.id and actors */

/* Apply a remember-settings-export document inside the caller's open write
   transaction (plan 23 ST-8.3a). only should be SETTING_LAYER_BRAIN. Does not
   commit or roll back. */
static SettingStatus store_setting_import_apply(Store *brain, const char *doc, size_t len,
                                                SettingLayer only, SettingImportReport *out,
                                                char *err, size_t errlen);

/* Load the conflict rows the import touched, then drop the working id list. */
static StoreStatus import_load_conflicts(sqlite3 *db, StoreImportResult *r, StoreError *serr)
{
    char *ids_json = NULL;
    size_t len = 0U;
    FILE *fp = NULL;
    size_t i = 0U;
    StoreStatus st = STORE_OK;

    if (r->nconflict_ids == 0U) {
        return STORE_OK;
    }
    fp = open_memstream(&ids_json, &len);
    if (fp == NULL) {
        return STORE_ERR_OOM;
    }
    for (i = 0U; i < r->nconflict_ids; i++) {
        if (fprintf(fp, "%c%lld", (i == 0U) ? '[' : ',', r->conflict_ids[i]) < 0) {
            (void)fclose(fp);
            free(ids_json);
            return STORE_ERR_OOM;
        }
    }
    if (fputc(']', fp) == EOF || fclose(fp) != 0) {
        free(ids_json);
        return STORE_ERR_OOM;
    }
    st = conflicts_select(db, ids_json, &r->conflicts, &r->nconflicts, serr);
    free(ids_json);
    free(r->conflict_ids);
    r->conflict_ids = NULL;
    r->nconflict_ids = 0U;
    r->conflict_cap = 0U;
    return st;
}

static StoreStatus import_note_reject(StoreImportResult *r, long long source_local_id,
                                      const char *field)
{
    StoreStatus st =
        import_grow((void **)&r->rejected, r->nrejected, &r->rejected_cap, sizeof(*r->rejected));

    if (st != STORE_OK) {
        return st;
    }
    r->rejected[r->nrejected++] =
        (StoreImportReject){.source_local_id = source_local_id, .field = field};
    return STORE_OK;
}

static StoreStatus import_note_error(StoreImportResult *r, const char *file, long long line,
                                     const char *message)
{
    StoreStatus st =
        import_grow((void **)&r->errors, r->nerrors, &r->errors_cap, sizeof(*r->errors));
    char *file_copy = NULL;

    if (st != STORE_OK) {
        return st;
    }
    file_copy = dup_str(file != NULL ? file : "");
    if (file_copy == NULL) {
        return STORE_ERR_OOM;
    }
    r->errors[r->nerrors++] =
        (StoreImportError){.file = file_copy, .message = message, .line = line};
    r->skipped++;
    return STORE_OK;
}

void store_import_result_free(StoreImportResult *r)
{
    size_t i = 0;

    if (r == NULL) {
        return;
    }
    store_conflicts_free(r->conflicts, r->nconflicts);
    free(r->conflict_ids);
    free(r->rejected);
    for (i = 0; i < r->nerrors; i++) {
        free(r->errors[i].file);
    }
    free(r->errors);
    store_setting_import_free(&r->settings);
    memset(r, 0, sizeof(*r));
}

/* A peer token is kept only as a local write would store it
   (decision:import-control-bytes-followup). */
static bool import_token_canonical(const char *token)
{
    char buf[REMEMBER_TOKEN_MAX + 1];

    if (normalize_token(token, buf, sizeof(buf)) != NORM_OK || strcmp(buf, token) != 0) {
        return false;
    }
    return true;
}

static bool import_stamp_or_null(const char *stamp)
{
    if (stamp != NULL && !utc_stamp_is_canonical(stamp)) {
        return false;
    }
    return true;
}

/* Every peer field import stores has the shape a local write produces
   (decision:plan18c-validate-peer-fields); anything else skips the row.
   Returns the first field that fails, in decision:plan21-import-problem-rows
   order, or NULL. */
static const char *import_row_bad_field(const ImportRow *row)
{
    char hash[REMEMBER_SHA256_HEX_LEN + 1];
    size_t i = 0;

    if (row->key != NULL && !import_token_canonical(row->key)) {
        return "key";
    }
    for (i = 0; i < row->ntags; i++) {
        if (!import_token_canonical(row->tags[i])) {
            return "tags";
        }
    }
    if (!uuid_v7_is_canonical(row->sync_id)) {
        return "id";
    }
    if (!utc_stamp_is_canonical(row->created_at)) {
        return "created_at";
    }
    if (!utc_stamp_is_canonical(row->updated_at)) {
        return "updated_at";
    }
    if (!import_stamp_or_null(row->expires_at)) {
        return "expires_at";
    }
    if (!import_stamp_or_null(row->deleted_at)) {
        return "deleted_at";
    }
    if (!vv_json_is_canonical(row->version_vector)) {
        return "version_vector";
    }
    if (!source_is_valid(row->source)) {
        return "source";
    }
    if (row->actor_json[0] == '\0') {
        return "created_by";
    }
    body_hash_hex(row->body, strlen(row->body), hash);
    if (strcmp(hash, row->body_hash) != 0) {
        return "body_hash";
    }
    return NULL;
}

static StoreStatus import_doc_one(Store *dst, const ImportMemory *m, const char *now,
                                  StoreImportResult *counts);

/* One --from-db row through the file merge (plan 23a): a row whose fields a local write could
   not have produced is rejected and counted; any other is an ImportMemory over the row's own
   strings, merged by import_doc_one like a record of any file format. */
static StoreStatus import_one_entry(Store *dst, ImportRow *row, const char *now,
                                    StoreImportResult *counts)
{
    const char *bad = import_row_bad_field(row);
    ImportMemory m;

    if (bad != NULL) {
        return import_note_reject(counts, row->foreign_id, bad);
    }
    memset(&m, 0, sizeof(m));
    m.id = row->sync_id;
    m.key = row->key;
    m.body = row->body;
    m.tags = row->tags;
    m.ntags = row->ntags;
    m.created_by = row->actor_json;
    m.created_at = row->created_at;
    m.updated_at = row->updated_at;
    m.expires_at = row->expires_at;
    m.deleted_at = row->deleted_at;
    m.version_vector = row->version_vector;
    return import_doc_one(dst, &m, now, counts);
}

static StoreStatus import_doc_one_link(Store *dst, const ImportLink *link, const char *now,
                                       StoreImportResult *counts);

static char *column_dup(sqlite3_stmt *stmt, int col)
{
    const unsigned char *text = sqlite3_column_text(stmt, col);

    return text != NULL ? dup_str((const char *)text) : NULL;
}

/* Every source link goes through the file-import link path: one write path for
   JE-5.1, the kind, timestamp, endpoint and cycle checks. A skipped link's
   error names the source file and its entry_links rowid (plan 23). A missing
   endpoint joins to NULL, which validate reports as an invalid link. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the source file name, then now
static StoreStatus import_remap_links(Store *dst, sqlite3 *src, int version, const char *file,
                                      const char *now, StoreImportResult *counts)
{
    static const char v6_sql[] =
        "SELECT l.rowid, f.id, t.id, l.kind, l.created_at, l.updated_at, l.deleted_at "
        "FROM entry_links AS l LEFT JOIN entries AS f ON f.local_id = l.from_id "
        "LEFT JOIN entries AS t ON t.local_id = l.to_id ORDER BY l.rowid;";
    static const char v5_sql[] =
        "SELECT l.rowid, f.sync_id, t.sync_id, l.kind, l.created_at, l.updated_at, NULL "
        "FROM entry_links AS l LEFT JOIN entries AS f ON f.id = l.from_id "
        "LEFT JOIN entries AS t ON t.id = l.to_id ORDER BY l.rowid;";
    sqlite3_stmt *sel = NULL;
    StoreStatus st = STORE_OK;
    int rc = SQLITE_DONE;

    if (sqlite3_prepare_v2(src, version >= IMPORT_SOURCE_V6 ? v6_sql : v5_sql, -1, &sel, NULL) !=
        SQLITE_OK) {
        capture_source_error(src, &dst->last);
        return STORE_ERR_SQLITE;
    }
    while (st == STORE_OK && (rc = sqlite3_step(sel)) == SQLITE_ROW) {
        ImportLink link;
        char **owned[] = {&link.from,       &link.to,         &link.kind,
                          &link.created_at, &link.updated_at, &link.deleted_at};
        size_t i = 0;

        memset(&link, 0, sizeof(link));
        link.line = sqlite3_column_int64(sel, 0);
        link.file = import_alias(file);
        for (i = 0; i < sizeof(owned) / sizeof(owned[0]); i++) {
            *owned[i] = column_dup(sel, (int)i + 1);
            if (*owned[i] == NULL && sqlite3_column_type(sel, (int)i + 1) != SQLITE_NULL) {
                st = STORE_ERR_OOM;
            }
        }
        if (st == STORE_OK) {
            import_validate_links(&link, 1U);
            st = import_doc_one_link(dst, &link, now, counts);
        }
        for (i = 0; i < sizeof(owned) / sizeof(owned[0]); i++) {
            /* cppcheck-suppress shadowVariable ; cppcheck 2.13 false positive: one owned */
            free(*owned[i]);
        }
    }
    if (st == STORE_OK && rc != SQLITE_DONE) {
        capture_source_error(src, &dst->last);
        st = STORE_ERR_SQLITE;
    }
    (void)sqlite3_finalize(sel);
    return st;
}

/* One existence count. 0 is absent. A sqlite error is -1. devices is never queried. */
static int probe_count(sqlite3 *src, const char *sql, StoreError *serr)
{
    int n = 0;

    if (select_int(src, sql, NULL, &n, NULL, 0U, serr) != 0) {
        return -1;
    }
    (void)n; /* 0 is absent and 1 is present. This stage does not copy the rows. */
    return 0;
}

/* Read-only probe. Missing objects are absent, not an error. conflicts.origin
   stays in the source; prefixes are copied later. outbox is never opened. */
static int probe_import_source(sqlite3 *src, StoreError *serr)
{
    if (probe_count(src,
                    "SELECT COUNT(*) FROM pragma_table_info('conflicts') WHERE "
                    "name='origin';",
                    serr) != 0) {
        return -1;
    }
    if (probe_count(src,
                    "SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND "
                    "name='bucket_prefixes';",
                    serr) != 0) {
        return -1;
    }
    if (probe_count(src,
                    "SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND "
                    "name='settings';",
                    serr) != 0) {
        return -1;
    }
    return 0;
}

/* Prefixes from E12 (v4/v5) or the v6 settings row; defined after settings helpers. */
static StoreStatus import_db_prefixes(Store *dst, sqlite3 *src, int version, const char *now,
                                      StoreImportResult *out);
static StoreStatus import_settings_doc(Store *dst, const char *doc, size_t len,
                                       StoreImportResult *out);

/* Accept 4, 5, and 6. Older keeps the source-too-old text. Newer uses the open
   text. Probe only after the version is one this build understands. */
static StoreStatus import_source_gate(sqlite3 *src, int version, StoreError *serr)
{
    if (version < IMPORT_MIN_USER_VERSION) {
        return STORE_ERR_SOURCE_TOO_OLD;
    }
    if (version > IMPORT_MAX_USER_VERSION) {
        return STORE_ERR_SOURCE_TOO_NEW;
    }
    if (probe_import_source(src, serr) != 0) {
        return STORE_ERR_SQLITE;
    }
    return STORE_OK;
}

/* Merge every row sel yields from src into dst. */
static StoreStatus import_all_rows(Store *dst, sqlite3 *src, sqlite3_stmt *sel, int version,
                                   const char *now, StoreImportResult *out)
{
    int rc = 0;

    while ((rc = sqlite3_step(sel)) == SQLITE_ROW) {
        ImportRow row;
        StoreStatus st = (version >= IMPORT_SOURCE_V6)
                             ? import_row_from_stmt_v6(src, sel, &row, &dst->last)
                             : import_row_from_stmt(src, sel, &row, &dst->last);

        if (st != STORE_OK) {
            return st;
        }
        st = import_one_entry(dst, &row, now, out);
        import_row_free(&row);
        if (st != STORE_OK) {
            return st;
        }
    }
    if (rc != SQLITE_DONE) {
        capture_source_error(src, &dst->last);
        return STORE_ERR_SQLITE;
    }
    return STORE_OK;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) path, now, origin: the store.h order
StoreStatus store_import(Store *dst, const char *src_path, const char *now, const char *origin,
                         StoreImportResult *out_counts)
{
    sqlite3 *src = NULL;
    sqlite3_stmt *sel = NULL;
    char err_unused[1];
    int rc = 0;
    int version = 0;
    StoreStatus st = STORE_OK;

    if (out_counts != NULL) {
        memset(out_counts, 0, sizeof(*out_counts));
    }
    if (dst == NULL || dst->db == NULL || dst->device_id == NULL || src_path == NULL ||
        now == NULL || out_counts == NULL) {
        return STORE_ERR_INTERNAL;
    }
    memset(&dst->last, 0, sizeof(dst->last));
    g_import_origin = origin;
    rc = sqlite3_open_v2(src_path, &src, SQLITE_OPEN_READONLY, NULL);
    if (rc != SQLITE_OK) {
        capture_source_error(src, &dst->last);
        if (src != NULL) {
            (void)sqlite3_close(src);
        }
        g_import_origin = NULL;
        return STORE_ERR_SQLITE;
    }
    if (read_user_version(src, &version, err_unused, 0U, &dst->last) != 0) {
        dst->last.import_source = true;
        (void)sqlite3_close(src);
        g_import_origin = NULL;
        return STORE_ERR_SQLITE;
    }
    st = import_source_gate(src, version, &dst->last);
    if (st != STORE_OK) {
        /* The gate reads only the source. */
        dst->last.import_source = true;
        (void)sqlite3_close(src);
        g_import_origin = NULL;
        return st;
    }

    /* The source is read before the lock, so the refusal comes with it. */
    st = begin_write(dst);
    if (st != STORE_OK) {
        (void)sqlite3_close(src);
        g_import_origin = NULL;
        return st;
    }

    if (version >= IMPORT_SOURCE_V6) {
        rc = sqlite3_prepare_v2(
            src,
            "SELECT local_id, key, body, body_hash, created_by, updated_by, created_at, "
            "updated_at, expires_at, id, deleted_at, version_vector FROM entries;",
            -1, &sel, NULL);
    } else {
        rc = sqlite3_prepare_v2(src,
                                "SELECT id, key, body, body_hash, source, created_at, updated_at, "
                                "expires_at, sync_id, deleted_at, version_vector FROM entries;",
                                -1, &sel, NULL);
    }
    if (rc != SQLITE_OK) {
        capture_source_error(src, &dst->last);
        st = STORE_ERR_SQLITE;
        goto fail;
    }
    st = import_all_rows(dst, src, sel, version, now, out_counts);
    if (st != STORE_OK) {
        goto fail;
    }
    (void)sqlite3_finalize(sel);
    sel = NULL;

    {
        const char *slash = strrchr(src_path, '/');

        st = import_remap_links(dst, src, version, slash != NULL ? slash + 1 : src_path, now,
                                out_counts);
    }
    if (st != STORE_OK) {
        goto fail;
    }
    st = import_db_prefixes(dst, src, version, now, out_counts);
    if (st != STORE_OK) {
        goto fail;
    }
    st = import_load_conflicts(dst->db, out_counts, &dst->last);
    if (st != STORE_OK) {
        goto fail;
    }

    if (commit_write(dst) != 0) {
        st = STORE_ERR_SQLITE;
        goto fail;
    }
    (void)sqlite3_close(src);
    g_import_origin = NULL;
    return STORE_OK;

fail:
    if (sel != NULL) {
        (void)sqlite3_finalize(sel);
    }
    rollback_quiet(dst->db);
    (void)sqlite3_close(src);
    store_import_result_free(out_counts);
    g_import_origin = NULL;
    return st;
}

static StoreStatus brain_entry_count(sqlite3 *db, long long *out, StoreError *serr)
{
    if (select_i64(db, "SELECT COUNT(*) FROM entries;", NULL, out, NULL, 0U, serr) != 0) {
        return STORE_ERR_SQLITE;
    }
    return STORE_OK;
}

/* Alias a const string into an Entry view for conflict snapshots (not freed). */
static char *import_alias(const char *s)
{
    char *out = NULL;

    /* The view only reads through the alias and never frees it. Copying the pointer bytes
       drops the const without a cast, so no compiler needs a warning switched off. */
    memcpy((void *)&out, (const void *)&s, sizeof out);
    return out;
}

static StoreStatus set_brain_id(sqlite3 *db, const char *brain_id, StoreError *serr)
{
    const char *binds[1];

    binds[0] = brain_id;
    if (exec_bound(db, "UPDATE brain_meta SET brain_id = ?1;", binds, 1, NULL, 0U, serr) != 0) {
        return STORE_ERR_SQLITE;
    }
    return STORE_OK;
}

static bool expires_equal(const char *a, const char *b)
{
    if (a == NULL && b == NULL) {
        return true;
    }
    if (a == NULL || b == NULL) {
        return false;
    }
    return strcmp(a, b) == 0;
}

/* E7.2 fields: key, body, tags as a set, expires_at, deleted_at. */
static bool e72_identical(const Entry *local, const ImportMemory *m)
{
    if (local == NULL || m == NULL || local->body == NULL || m->body == NULL) {
        return false;
    }
    if (strcmp(local->body, m->body) != 0) {
        return false;
    }
    if (!keys_equal(local->key, m->key)) {
        return false;
    }
    if (!delete_state_equal(local->deleted_at, m->deleted_at)) {
        return false;
    }
    if (!expires_equal(local->expires_at, m->expires_at)) {
        return false;
    }
    return tags_equal(local->tags, local->ntags, m->tags, m->ntags) != 0;
}

/* The incoming record as an Entry view for a conflict snapshot. Borrows m's
   strings; nothing in the view is freed. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) id, actor, now: each named at the call
static void import_doc_view(const ImportMemory *m, const char *id, const char *created_by,
                            const char *now, Entry *view)
{
    memset(view, 0, sizeof(*view));
    view->sync_id = import_alias(id);
    view->key = m->key;
    view->body = m->body;
    view->tags = m->tags;
    view->ntags = m->ntags;
    view->created_by = import_alias(created_by);
    view->updated_by = import_alias(k_import_actor);
    view->created_at = import_alias(m->created_at != NULL ? m->created_at : now);
    view->updated_at = import_alias(m->updated_at != NULL ? m->updated_at : now);
    view->expires_at = m->expires_at;
    view->deleted_at = m->deleted_at;
    view->version_vector = import_alias(m->version_vector != NULL ? m->version_vector : k_empty_vv);
}

static StoreStatus import_doc_insert(sqlite3 *db, const ImportMemory *m, const char *created_by,
                                     const char *now, StoreImportResult *counts, StoreError *serr)
{
    char hash[REMEMBER_SHA256_HEX_LEN + 1];
    const char *created_at = (m->created_at != NULL) ? m->created_at : now;
    const char *updated_at = (m->updated_at != NULL) ? m->updated_at : now;
    const char *incoming_vv = (m->version_vector != NULL) ? m->version_vector : k_empty_vv;
    const char *id = m->id;
    char minted[UUID_STR_LEN + 1];
    long long new_id = 0;
    StoreStatus st = STORE_OK;
    int taken = 0;
    long long occ = 0;
    Entry view;

    body_hash_hex(m->body, strlen(m->body), hash);
    if (id == NULL) {
        if (mint_uuid_v7(minted) != 0) {
            return STORE_ERR_INTERNAL;
        }
        id = minted;
    }
    /* Same clash rules as --from-db (import_insert_new): key, else keyless body. */
    if (m->key != NULL) {
        st = key_taken_by_other(db, m->key, NULL, &occ, &taken, serr);
    } else {
        st = hash_taken_by_other(db, hash, NULL, &occ, &taken, serr);
    }
    if (st != STORE_OK) {
        return st;
    }
    if (taken) {
        long long conflict_id = 0;

        import_doc_view(m, id, created_by, now, &view);
        st = record_clash(db, occ, &view, now,
                          m->key != NULL ? STORE_CONFLICT_KEY_CLASH : STORE_CONFLICT_HASH_CLASH, id,
                          g_import_origin, &conflict_id, serr);
        return import_note_conflict(counts, st, conflict_id);
    }
    st = insert_entry_imported(db, m->key, m->body, hash, created_by, k_import_actor, created_at,
                               updated_at, m->expires_at, id, m->deleted_at, incoming_vv, &new_id,
                               serr);
    if (st != STORE_OK) {
        return st;
    }
    st = union_tags(db, new_id, (const char *const *)m->tags, m->ntags, serr);
    if (st != STORE_OK) {
        return st;
    }
    st = fts_resync(db, new_id, serr);
    if (st != STORE_OK) {
        return st;
    }
    counts->inserted++;
    return STORE_OK;
}

static StoreStatus stamp_import_actor(sqlite3 *db, long long local_id, const char *now,
                                      StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(
        db, "UPDATE entries SET updated_by = ?1, updated_at = ?2 WHERE local_id = ?3;", -1, &stmt,
        NULL);

    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_text(stmt, 1, k_import_actor, -1, SQLITE_STATIC);
    (void)sqlite3_bind_text(stmt, 2, now, -1, SQLITE_STATIC);
    (void)sqlite3_bind_int64(stmt, 3, local_id);
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_finalize(stmt);
    return STORE_OK;
}

static StoreStatus import_doc_keyless_union(sqlite3 *db, const ImportMemory *m, const char *now,
                                            StoreImportResult *counts, StoreError *serr)
{
    char hash[REMEMBER_SHA256_HEX_LEN + 1];
    int taken = 0;
    long long occ = 0;
    Entry local;
    StoreStatus st = STORE_OK;
    size_t before = 0;
    size_t after = 0;
    const char *created_by = (m->created_by != NULL) ? m->created_by : k_human_actor;

    body_hash_hex(m->body, strlen(m->body), hash);
    st = hash_taken_by_other(db, hash, NULL, &occ, &taken, serr);
    if (st != STORE_OK) {
        return st;
    }
    if (!taken) {
        return import_doc_insert(db, m, created_by, now, counts, serr);
    }
    memset(&local, 0, sizeof(local));
    st = load_entry_by_id(db, occ, &local, serr);
    if (st != STORE_OK) {
        return st;
    }
    before = local.ntags;
    st = union_tags(db, local.id, (const char *const *)m->tags, m->ntags, serr);
    if (st != STORE_OK) {
        store_entry_free(&local);
        return st;
    }
    store_entry_free(&local);
    memset(&local, 0, sizeof(local));
    st = load_entry_by_id(db, occ, &local, serr);
    if (st != STORE_OK) {
        return st;
    }
    after = local.ntags;
    if (after != before) {
        st = stamp_import_actor(db, local.id, now, serr);
        if (st == STORE_OK) {
            st = fts_resync(db, local.id, serr);
        }
        if (st == STORE_OK) {
            counts->updated++;
        }
    } else {
        counts->unchanged++;
    }
    store_entry_free(&local);
    return st;
}

/* The local row stays as it is and takes the pairwise max of the two vectors, so a later local
   edit is not concurrent with what the file already knew (R3 B, all formats). */
static StoreStatus import_doc_keep_local(sqlite3 *dst, const Entry *local, const char *incoming_vv,
                                         StoreError *serr)
{
    char maxed[VV_OUT_MAX];
    StoreStatus st =
        vv_pairwise_max(dst, local->version_vector, incoming_vv, maxed, sizeof(maxed), serr);

    if (st != STORE_OK) {
        return st;
    }
    return write_version_vector(dst, local->id, maxed, serr);
}

/* File-import present merge: keep file created_by, stamp updated_by import. */
static StoreStatus import_doc_merge_present(sqlite3 *dst, const char *device_id,
                                            const ImportMemory *m, const char *created_by,
                                            const char *hash, const Entry *local, const char *now,
                                            StoreImportResult *counts, StoreError *serr)
{
    int cmp = 0;
    StoreStatus st = STORE_OK;
    int taken = 0;
    long long occ = 0;
    Entry view;
    const char *updated_at = (m->updated_at != NULL) ? m->updated_at : now;
    const char *incoming_vv = (m->version_vector != NULL) ? m->version_vector : k_empty_vv;

    st = vv_compare(dst, local->version_vector, incoming_vv, &cmp, serr);
    if (st != STORE_OK) {
        return st;
    }
    if (cmp > 0) {
        if (m->key != NULL) {
            st = key_taken_by_other(dst, m->key, m->id, &occ, &taken, serr);
        } else {
            st = hash_taken_by_other(dst, hash, m->id, &occ, &taken, serr);
        }
        if (st != STORE_OK) {
            return st;
        }
        if (taken) {
            long long conflict_id = 0;

            import_doc_view(m, m->id, created_by, now, &view);
            st = record_clash(dst, occ, &view, now,
                              m->key != NULL ? STORE_CONFLICT_KEY_CLASH : STORE_CONFLICT_HASH_CLASH,
                              m->id, g_import_origin, &conflict_id, serr);
            return import_note_conflict(counts, st, conflict_id);
        }
        st = apply_incoming_fields(dst, local->id, m->key, m->body, hash, created_by,
                                   k_import_actor, m->expires_at, m->deleted_at, updated_at,
                                   m->tags, m->ntags, serr);
        if (st != STORE_OK) {
            return st;
        }
        st = vv_union_bump(dst, local->id, local->version_vector, incoming_vv, device_id, NULL,
                           serr);
        if (st != STORE_OK) {
            return st;
        }
        counts->updated++;
        return STORE_OK;
    }
    /* Local dominates. (Identical E7.2 fields never get here: import_doc_one counts them
       unchanged first, with the same vector merge.) */
    if (cmp < 0) {
        st = import_doc_keep_local(dst, local, incoming_vv, serr);
        if (st != STORE_OK) {
            return st;
        }
        counts->unchanged++;
        return STORE_OK;
    }
    {
        long long conflict_id = 0;

        import_doc_view(m, m->id, created_by, now, &view);
        st = record_concurrent_vv(dst, local, &view, incoming_vv, now, g_import_origin,
                                  &conflict_id, serr);
        return import_note_conflict(counts, st, conflict_id);
    }
}

static StoreStatus import_doc_one(Store *dst, const ImportMemory *m, const char *now,
                                  StoreImportResult *counts)
{
    Entry local;
    StoreStatus st = STORE_OK;
    const char *created_by = (m->created_by != NULL) ? m->created_by : k_human_actor;
    char hash[REMEMBER_SHA256_HEX_LEN + 1];

    if (m->bad) {
        return import_note_error(counts, m->file, m->line,
                                 m->bad_message != NULL ? m->bad_message : "invalid record");
    }
    /* Amended D22: body-hash tag union is only for id-less keyless records. */
    if (m->id == NULL && m->key == NULL) {
        return import_doc_keyless_union(dst->db, m, now, counts, &dst->last);
    }
    if (m->id == NULL) {
        /* Keyed without id: mint on insert, or key_clash if the key is taken. */
        return import_doc_insert(dst->db, m, created_by, now, counts, &dst->last);
    }
    memset(&local, 0, sizeof(local));
    st = load_entry_by_sync_id(dst->db, m->id, &local, &dst->last);
    if (st == STORE_ERR_NOT_FOUND) {
        return import_doc_insert(dst->db, m, created_by, now, counts, &dst->last);
    }
    if (st != STORE_OK) {
        return st;
    }
    if (e72_identical(&local, m)) {
        st = import_doc_keep_local(dst->db, &local,
                                   (m->version_vector != NULL) ? m->version_vector : k_empty_vv,
                                   &dst->last);
        store_entry_free(&local);
        if (st != STORE_OK) {
            return st;
        }
        counts->unchanged++;
        return STORE_OK;
    }
    body_hash_hex(m->body, strlen(m->body), hash);
    st = import_doc_merge_present(dst->db, dst->device_id, m, created_by, hash, &local, now, counts,
                                  &dst->last);
    store_entry_free(&local);
    return st;
}

/* Insert a link with file timestamps (JE-5.1). Ends get import actor + change_seq. */
static StoreStatus import_doc_insert_link(Store *dst, StoreEdge edge, StoreEdgeKind kind,
                                          const char *created_at, const char *updated_at,
                                          const char *deleted_at, StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    int rc = 0;
    const char *tok = edge_kind_token(kind);
    char link_id[UUID_STR_LEN + 1];
    char link_vv[VV_JSON_BUFLEN];
    StoreStatus st = STORE_OK;

    if (tok == NULL || dst->device_id == NULL || mint_uuid_v7(link_id) != 0) {
        return STORE_ERR_INTERNAL;
    }
    (void)snprintf(link_vv, sizeof link_vv, "{\"%s\":1}", dst->device_id);
    rc = sqlite3_prepare_v2(dst->db,
                            "INSERT INTO entry_links(id, from_id, to_id, kind, created_at, "
                            "updated_at, version_vector, deleted_at, change_seq) "
                            "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, 0);",
                            -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(dst->db, serr);
        return STORE_ERR_SQLITE;
    }
    /* The numbers are the ?1..?8 parameters of the INSERT above. */
    // NOLINTBEGIN(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers)
    (void)sqlite3_bind_text(stmt, 1, link_id, -1, SQLITE_TRANSIENT);
    (void)sqlite3_bind_int64(stmt, 2, edge.from_id);
    (void)sqlite3_bind_int64(stmt, 3, edge.to_id);
    (void)sqlite3_bind_text(stmt, 4, tok, -1, SQLITE_STATIC);
    (void)sqlite3_bind_text(stmt, 5, created_at, -1, SQLITE_STATIC);
    (void)sqlite3_bind_text(stmt, 6, updated_at, -1, SQLITE_STATIC);
    (void)sqlite3_bind_text(stmt, 7, link_vv, -1, SQLITE_TRANSIENT);
    if (deleted_at == NULL) {
        (void)sqlite3_bind_null(stmt, 8);
    } else {
        (void)sqlite3_bind_text(stmt, 8, deleted_at, -1, SQLITE_STATIC);
    }
    // NOLINTEND(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers)
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        capture_sqlite_error(dst->db, serr);
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_finalize(stmt);
    st = stamp_change_seq(
        dst->db, (ChangeSeqRow){.id = edge.from_id, .to_id = edge.to_id, .kind = tok}, serr);
    if (st != STORE_OK) {
        return st;
    }
    return note_link_ends(dst, edge.from_id, edge.to_id, k_import_actor, updated_at);
}

static StoreStatus import_doc_one_link(Store *dst, const ImportLink *link, const char *now,
                                       StoreImportResult *counts)
{
    Entry from_e;
    Entry to_e;
    StoreStatus st = STORE_OK;
    StoreEdgeKind kind = STORE_EDGE_RELATED;
    long long stored_from = 0;
    long long stored_to = 0;
    EdgePresence presence = EDGE_ABSENT;
    bool cycle = false;
    const char *created_at = NULL;
    const char *updated_at = NULL;

    /* validate checked the kind; parse_edge_kind failing here is a defensive bad link */
    if (link->bad || parse_edge_kind(link->kind, &kind) != 0) {
        return import_note_error(counts, link->file, link->line,
                                 link->bad_message != NULL ? link->bad_message : "invalid link");
    }
    memset(&from_e, 0, sizeof(from_e));
    memset(&to_e, 0, sizeof(to_e));
    st = load_entry_by_sync_id(dst->db, link->from, &from_e, &dst->last);
    if (st == STORE_OK) {
        st = load_entry_by_sync_id(dst->db, link->to, &to_e, &dst->last);
    }
    if (st == STORE_ERR_NOT_FOUND) {
        store_entry_free(&from_e);
        store_entry_free(&to_e);
        return import_note_error(counts, link->file, link->line, "invalid link");
    }
    if (st != STORE_OK) {
        store_entry_free(&from_e);
        store_entry_free(&to_e);
        return st;
    }
    if (from_e.id == to_e.id) {
        store_entry_free(&from_e);
        store_entry_free(&to_e);
        return import_note_error(counts, link->file, link->line, "invalid link");
    }
    stored_from = from_e.id;
    stored_to = to_e.id;
    if (kind == STORE_EDGE_RELATED) {
        if (stored_from > stored_to) {
            long long tmp = stored_from;

            stored_from = stored_to;
            stored_to = tmp;
        }
    }
    created_at = (link->created_at != NULL) ? link->created_at : now;
    updated_at = (link->updated_at != NULL) ? link->updated_at : now;
    st = find_edge(dst->db, (StoreEdge){.from_id = stored_from, .to_id = stored_to}, kind,
                   &presence, &dst->last);
    if (st != STORE_OK) {
        store_entry_free(&from_e);
        store_entry_free(&to_e);
        return st;
    }
    if (kind == STORE_EDGE_SUPERSEDES && presence != EDGE_LIVE && link->deleted_at == NULL) {
        st = supersedes_reaches(dst->db, to_e.id, from_e.id, &cycle, &dst->last);
        if (st != STORE_OK) {
            store_entry_free(&from_e);
            store_entry_free(&to_e);
            return st;
        }
        if (cycle) {
            store_entry_free(&from_e);
            store_entry_free(&to_e);
            return import_note_error(counts, link->file, link->line, "invalid link");
        }
    }
    if (presence == EDGE_LIVE || (presence == EDGE_DELETED && link->deleted_at != NULL)) {
        /* INSERT OR IGNORE. Unlink is not an import operation, and an add wins
           over a remove (SY-M3): a file tombstone never kills a live link. */
        store_entry_free(&from_e);
        store_entry_free(&to_e);
        return STORE_OK;
    }
    if (presence == EDGE_ABSENT) {
        st = import_doc_insert_link(dst, (StoreEdge){.from_id = stored_from, .to_id = stored_to},
                                    kind, created_at, updated_at, link->deleted_at, &dst->last);
        store_entry_free(&from_e);
        store_entry_free(&to_e);
        return st;
    }
    /* A live file link over a local tombstone: revive it (add wins). */
    st = touch_edge(dst->db, (StoreEdge){.from_id = stored_from, .to_id = stored_to}, kind,
                    updated_at, dst->device_id, NULL, &dst->last);
    if (st == STORE_OK) {
        st = note_link_ends(dst, from_e.id, to_e.id, k_import_actor, updated_at);
    }
    store_entry_free(&from_e);
    store_entry_free(&to_e);
    return st;
}

/* Apply a remember-settings-export document inside the open import transaction
   (ST-8.3a, ST-8.4 to ST-8.7). The report stays in out for the CLI warnings. */
static StoreStatus import_settings_doc(Store *dst, const char *doc, size_t len,
                                       StoreImportResult *out)
{
    char serr[STORE_SQLITE_MSG_LEN];
    SettingStatus sst = SETTING_OK;
    StoreStatus st = STORE_OK;

    serr[0] = '\0';
    sst = store_setting_import_apply(dst, doc, len, SETTING_LAYER_BRAIN, &out->settings, serr,
                                     sizeof(serr));
    /* The dry run in cmd_import already validated the document, so a failure here is
       out of memory or internal. serr is empty on success. */
    st = (strcmp(serr, "out of memory") == 0) ? STORE_ERR_OOM : STORE_ERR_INTERNAL;
    (void)snprintf(dst->last.sqlite_message, sizeof(dst->last.sqlite_message), "%s", serr);
    if (sst != SETTING_OK) {
        return st;
    }
    return STORE_OK;
}

/* The writes of one document import, inside the caller's transaction. */
static StoreStatus import_doc_writes(Store *dst, const ImportDoc *doc, const char *now,
                                     StoreImportResult *out)
{
    StoreStatus st = STORE_OK;
    long long nentries = 0;
    size_t i = 0;

    st = brain_entry_count(dst->db, &nentries, &dst->last);
    if (st == STORE_OK && nentries == 0 && doc->brain_id != NULL) {
        st = set_brain_id(dst->db, doc->brain_id, &dst->last);
    }
    for (i = 0; st == STORE_OK && i < doc->nentries; i++) {
        st = import_doc_one(dst, &doc->entries[i], now, out);
    }
    for (i = 0; st == STORE_OK && i < doc->nlinks; i++) {
        st = import_doc_one_link(dst, &doc->links[i], now, out);
    }
    if (st == STORE_OK && doc->settings_doc != NULL) {
        st = import_settings_doc(dst, doc->settings_doc, doc->settings_len, out);
    }
    if (st == STORE_OK) {
        st = import_load_conflicts(dst->db, out, &dst->last);
    }
    return st;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) now, origin: the store.h order
StoreStatus store_import_doc(Store *dst, const ImportDoc *doc, const char *now, const char *origin,
                             StoreImportResult *out)
{
    StoreStatus st = STORE_OK;

    if (out != NULL) {
        memset(out, 0, sizeof(*out));
    }
    if (dst == NULL || dst->db == NULL || doc == NULL || now == NULL || out == NULL) {
        return STORE_ERR_INTERNAL;
    }
    memset(&dst->last, 0, sizeof(dst->last));
    g_import_origin = origin;
    st = begin_write(dst);
    if (st == STORE_OK) {

        st = import_doc_writes(dst, doc, now, out);
        if (st == STORE_OK && commit_write(dst) != 0) {
            st = STORE_ERR_SQLITE;
        }
        if (st != STORE_OK) {
            rollback_quiet(dst->db);
            store_import_result_free(out);
        }
    }
    g_import_origin = NULL;
    return st;
}

static void conflict_row_free(StoreConflict *row)
{
    free(row->sync_id);
    free(row->local_json);
    free(row->incoming_json);
    free(row->created_at);
    free(row->origin);
}

void store_conflicts_free(StoreConflict *rows, size_t count)
{
    size_t i = 0;

    if (rows == NULL) {
        return;
    }
    for (i = 0; i < count; i++) {
        conflict_row_free(&rows[i]);
    }
    free(rows);
}

/* One conflicts row from the conflicts_select statement. On failure frees
   what it read. */
static StoreStatus conflict_row_read(sqlite3_stmt *stmt, StoreConflict *row)
{
    enum {
        COL_ID = 0,
        COL_SYNC_ID = 1,
        COL_REASON = 2,
        COL_LOCAL = 3,
        COL_INCOMING = 4,
        COL_CREATED_AT = 5,
        COL_ORIGIN = 6,
        COL_SNAPSHOTS_ARE_OBJECTS = 7
    };
    StoreStatus st = STORE_OK;
    bool has_origin = false;

    memset(row, 0, sizeof(*row));
    if (sqlite3_column_type(stmt, COL_ORIGIN) != SQLITE_NULL) {
        has_origin = true;
    }
    row->id = sqlite3_column_int64(stmt, COL_ID);
    row->sync_id = dup_str((const char *)sqlite3_column_text(stmt, COL_SYNC_ID));
    row->local_json = dup_str((const char *)sqlite3_column_text(stmt, COL_LOCAL));
    row->incoming_json = dup_str((const char *)sqlite3_column_text(stmt, COL_INCOMING));
    row->created_at = dup_str((const char *)sqlite3_column_text(stmt, COL_CREATED_AT));
    if (has_origin) {
        row->origin = dup_str((const char *)sqlite3_column_text(stmt, COL_ORIGIN));
    }
    if (row->sync_id == NULL || row->local_json == NULL || row->incoming_json == NULL ||
        row->created_at == NULL || (has_origin && row->origin == NULL)) {
        st = STORE_ERR_OOM;
    } else {
        st = conflict_reason_parse((const char *)sqlite3_column_text(stmt, COL_REASON),
                                   &row->reason);
    }
    /* output prints the snapshots raw: refuse one that is not a JSON object
       (decision:plan18c-validate-peer-fields). */
    if (st == STORE_OK && sqlite3_column_int(stmt, COL_SNAPSHOTS_ARE_OBJECTS) == 0) {
        st = STORE_ERR_INTERNAL;
    }
    if (st != STORE_OK) {
        conflict_row_free(row);
    }
    return st;
}

/* Open conflicts, id ASC. ids_json NULL selects all; otherwise a JSON array of row ids. */
static StoreStatus conflicts_select(sqlite3 *db, const char *ids_json, StoreConflict **out_rows,
                                    size_t *out_count, StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    StoreConflict *rows = NULL;
    size_t n = 0U;
    size_t cap = 0U;
    int rc = 0;

    *out_rows = NULL;
    *out_count = 0U;
    rc = sqlite3_prepare_v2(db,
                            "SELECT id, sync_id, reason, local_json, incoming_json, created_at, "
                            "origin, "
                            "CASE WHEN json_valid(local_json) AND json_valid(incoming_json) "
                            "THEN json_type(local_json) = 'object' AND "
                            "json_type(incoming_json) = 'object' ELSE 0 END "
                            "FROM conflicts WHERE ?1 IS NULL OR id IN "
                            "(SELECT value FROM json_each(?1)) ORDER BY id ASC;",
                            -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    if (ids_json != NULL) {
        (void)sqlite3_bind_text(stmt, 1, ids_json, -1, SQLITE_STATIC);
    }
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        StoreConflict *grown = NULL;
        StoreConflict row;
        StoreStatus st = conflict_row_read(stmt, &row);

        if (st != STORE_OK) {
            store_conflicts_free(rows, n);
            (void)sqlite3_finalize(stmt);
            return st;
        }
        if (n == cap) {
            size_t ncap = (cap == 0U) ? (size_t)GROW_MIN_CAP : cap * 2U;
            grown = (StoreConflict *)realloc(rows, ncap * sizeof(*rows));
            if (grown == NULL) {
                conflict_row_free(&row);
                store_conflicts_free(rows, n);
                (void)sqlite3_finalize(stmt);
                return STORE_ERR_OOM;
            }
            rows = grown;
            cap = ncap;
        }
        rows[n] = row;
        n++;
    }
    if (rc != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(stmt);
        store_conflicts_free(rows, n);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_finalize(stmt);
    *out_rows = rows;
    *out_count = n;
    return STORE_OK;
}

StoreStatus store_conflicts_list(Store *s, StoreConflict **out_rows, size_t *out_count)
{
    if (s == NULL || s->db == NULL || out_rows == NULL || out_count == NULL) {
        return STORE_ERR_INTERNAL;
    }
    memset(&s->last, 0, sizeof(s->last));
    return conflicts_select(s->db, NULL, out_rows, out_count, &s->last);
}

/* ---- conflict accept helpers ------------------------------------------- */

enum { SNAPSHOT_FIELDS_PAD = 7 };

typedef struct {
    char *sync_id;
    char *key;
    char *body;
    char *created_by; /* canonical actor JSON */
    char *updated_by;
    char *created_at;
    char *updated_at;
    char *expires_at;
    char *deleted_at;
    char *version_vector;
    char **tags;
    size_t ntags;
    char body_hash[REMEMBER_SHA256_HEX_LEN + 1];
    char pad_[SNAPSHOT_FIELDS_PAD];
} SnapshotFields;

static void snapshot_fields_free(SnapshotFields *f)
{
    if (f == NULL) {
        return;
    }
    free(f->sync_id);
    free(f->key);
    free(f->body);
    free(f->created_by);
    free(f->updated_by);
    free(f->created_at);
    free(f->updated_at);
    free(f->expires_at);
    free(f->deleted_at);
    free(f->version_vector);
    free_tag_list(f->tags, f->ntags);
    memset(f, 0, sizeof(*f));
}

enum { JSON_EXTRACT_SQL_BUFLEN = 128 };

// NOLINTBEGIN(bugprone-easily-swappable-parameters)
static char *json_extract_text(sqlite3 *db, const char *json, const char *path, int *is_null,
                               StoreError *serr)
// NOLINTEND(bugprone-easily-swappable-parameters)
{
    sqlite3_stmt *stmt = NULL;
    char *out = NULL;
    char sql[JSON_EXTRACT_SQL_BUFLEN];
    int rc = 0;

    *is_null = 0;
    if (snprintf(sql, sizeof(sql), "SELECT json_extract(?1, '%s');", path) < 0) {
        return NULL;
    }
    rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return NULL;
    }
    (void)sqlite3_bind_text(stmt, 1, json, -1, SQLITE_STATIC);
    rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW) {
        if (rc != SQLITE_DONE) {
            capture_sqlite_error(db, serr);
        }
        (void)sqlite3_finalize(stmt);
        return NULL;
    }
    if (sqlite3_column_type(stmt, 0) == SQLITE_NULL) {
        *is_null = 1;
        (void)sqlite3_finalize(stmt);
        return NULL;
    }
    out = dup_str((const char *)sqlite3_column_text(stmt, 0));
    (void)sqlite3_finalize(stmt);
    return out;
}

static StoreStatus snapshot_parse_tags(sqlite3 *db, const char *json, char ***out_tags,
                                       size_t *out_n, StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    char **tags = NULL;
    size_t n = 0U;
    size_t cap = 0U;
    int rc = 0;

    *out_tags = NULL;
    *out_n = 0U;
    rc = sqlite3_prepare_v2(db,
                            "SELECT value FROM json_each(?1, '$.tags') "
                            "ORDER BY CAST(key AS INTEGER);",
                            -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_text(stmt, 1, json, -1, SQLITE_STATIC);
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        char *copy = dup_str((const char *)sqlite3_column_text(stmt, 0));
        char **grown = NULL;

        if (copy == NULL) {
            free_tag_list(tags, n);
            (void)sqlite3_finalize(stmt);
            return STORE_ERR_OOM;
        }
        if (n == cap) {
            size_t ncap = (cap == 0U) ? (size_t)GROW_MIN_CAP : cap * 2U;
            grown = (char **)realloc((void *)tags, ncap * sizeof(*tags));
            if (grown == NULL) {
                free(copy);
                free_tag_list(tags, n);
                (void)sqlite3_finalize(stmt);
                return STORE_ERR_OOM;
            }
            tags = grown;
            cap = ncap;
        }
        tags[n++] = copy;
    }
    if (rc != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(stmt);
        free_tag_list(tags, n);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_finalize(stmt);
    *out_tags = tags;
    *out_n = n;
    return STORE_OK;
}

static StoreStatus snapshot_parse(sqlite3 *db, const char *json, SnapshotFields *out,
                                  StoreError *serr)
{
    int is_null = 0;
    StoreStatus st = STORE_OK;

    memset(out, 0, sizeof(*out));
    out->sync_id = json_extract_text(db, json, "$.id", &is_null, serr);
    if (out->sync_id == NULL) {
        return STORE_ERR_INTERNAL;
    }
    out->key = json_extract_text(db, json, "$.key", &is_null, serr);
    if (is_null) {
        free(out->key);
        out->key = NULL;
    } else if (out->key == NULL) {
        snapshot_fields_free(out);
        return STORE_ERR_OOM;
    }
    out->body = json_extract_text(db, json, "$.body", &is_null, serr);
    out->created_by = json_extract_text(db, json, "$.created_by", &is_null, serr);
    out->updated_by = json_extract_text(db, json, "$.updated_by", &is_null, serr);
    out->created_at = json_extract_text(db, json, "$.created_at", &is_null, serr);
    out->updated_at = json_extract_text(db, json, "$.updated_at", &is_null, serr);
    out->expires_at = json_extract_text(db, json, "$.expires_at", &is_null, serr);
    if (is_null) {
        free(out->expires_at);
        out->expires_at = NULL;
    }
    out->deleted_at = json_extract_text(db, json, "$.deleted_at", &is_null, serr);
    if (is_null) {
        free(out->deleted_at);
        out->deleted_at = NULL;
    }
    /* version_vector is an object — extract as JSON text */
    {
        sqlite3_stmt *stmt = NULL;
        int rc =
            sqlite3_prepare_v2(db, "SELECT json_extract(?1, '$.version_vector');", -1, &stmt, NULL);
        if (rc != SQLITE_OK) {
            capture_sqlite_error(db, serr);
            snapshot_fields_free(out);
            return STORE_ERR_SQLITE;
        }
        (void)sqlite3_bind_text(stmt, 1, json, -1, SQLITE_STATIC);
        rc = sqlite3_step(stmt);
        if (rc != SQLITE_ROW) {
            if (rc != SQLITE_DONE) {
                capture_sqlite_error(db, serr);
            }
            (void)sqlite3_finalize(stmt);
            snapshot_fields_free(out);
            return STORE_ERR_INTERNAL;
        }
        if (sqlite3_column_type(stmt, 0) == SQLITE_NULL) {
            (void)sqlite3_finalize(stmt);
            snapshot_fields_free(out);
            return STORE_ERR_INTERNAL;
        }
        out->version_vector = dup_str((const char *)sqlite3_column_text(stmt, 0));
        (void)sqlite3_finalize(stmt);
        if (out->version_vector == NULL) {
            snapshot_fields_free(out);
            return STORE_ERR_OOM;
        }
    }
    if (out->body == NULL || out->created_by == NULL || out->updated_by == NULL ||
        out->created_at == NULL || out->updated_at == NULL) {
        snapshot_fields_free(out);
        return STORE_ERR_OOM;
    }
    body_hash_hex(out->body, strlen(out->body), out->body_hash);
    /* Ownership of out fields transfers to caller on STORE_OK. */
    // NOLINTNEXTLINE(clang-analyzer-unix.Malloc)
    st = snapshot_parse_tags(db, json, &out->tags, &out->ntags, serr);
    if (st != STORE_OK) {
        snapshot_fields_free(out);
        return st;
    }
    return STORE_OK;
}

static StoreStatus accept_load_conflict(sqlite3 *db, long long id, char **sync_id,
                                        char **local_json, char **incoming_json,
                                        StoreConflictReason *reason, StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    StoreStatus st = STORE_OK;
    int rc = 0;

    *sync_id = NULL;
    *local_json = NULL;
    *incoming_json = NULL;
    rc = sqlite3_prepare_v2(db,
                            "SELECT sync_id, reason, local_json, incoming_json FROM conflicts "
                            "WHERE id = ?1;",
                            -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        return STORE_ERR_SQLITE;
    }
    (void)sqlite3_bind_int64(stmt, 1, id);
    rc = sqlite3_step(stmt);
    if (rc == SQLITE_DONE) {
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_NOT_FOUND;
    }
    if (rc != SQLITE_ROW) {
        capture_sqlite_error(db, serr);
        (void)sqlite3_finalize(stmt);
        return STORE_ERR_SQLITE;
    }
    *sync_id = dup_str((const char *)sqlite3_column_text(stmt, 0));
    st = conflict_reason_parse((const char *)sqlite3_column_text(stmt, 1), reason);
    *local_json = dup_str((const char *)sqlite3_column_text(stmt, 2));
    *incoming_json = dup_str((const char *)sqlite3_column_text(stmt, 3));
    (void)sqlite3_finalize(stmt);
    if (st != STORE_OK) {
        free(*sync_id);
        free(*local_json);
        free(*incoming_json);
        *sync_id = NULL;
        *local_json = NULL;
        *incoming_json = NULL;
        return st;
    }
    if (*sync_id == NULL || *local_json == NULL || *incoming_json == NULL) {
        free(*sync_id);
        free(*local_json);
        free(*incoming_json);
        *sync_id = NULL;
        *local_json = NULL;
        *incoming_json = NULL;
        return STORE_ERR_OOM;
    }
    return STORE_OK;
}

/* Insert snapshot; if key taken and make_keyless_ok, strip key. Hash collision → UNIQUE_TAKEN. */
// NOLINTBEGIN(bugprone-easily-swappable-parameters)
static StoreStatus insert_snapshot_row(sqlite3 *db, const SnapshotFields *snap,
                                       int preserve_sync_id, const char *device_id,
                                       int make_keyless_ok, long long *out_id, StoreError *serr)
// NOLINTEND(bugprone-easily-swappable-parameters)
{
    const char *key = snap->key;
    char minted[UUID_STR_LEN + 1];
    char vv_new[VV_JSON_BUFLEN];
    const char *sync_id = snap->sync_id;
    const char *vv_json = snap->version_vector;
    int taken = 0;
    StoreStatus st = STORE_OK;

    if (!preserve_sync_id) {
        if (mint_uuid_v7(minted) != 0) {
            return STORE_ERR_INTERNAL;
        }
        sync_id = minted;
        (void)snprintf(vv_new, sizeof(vv_new), "{\"%s\":1}", device_id);
        vv_json = vv_new;
    }
    if (key != NULL) {
        st = key_taken_by_other(db, key, sync_id, NULL, &taken, serr);
        if (st != STORE_OK) {
            return st;
        }
        if (taken) {
            if (!make_keyless_ok) {
                return STORE_ERR_INTERNAL;
            }
            key = NULL;
        }
    }
    if (key == NULL) {
        st = hash_taken_by_other(db, snap->body_hash, sync_id, NULL, &taken, serr);
        if (st != STORE_OK) {
            return st;
        }
        if (taken) {
            /* decision:sync-import-hash-demote — never invent key=sync_id. */
            return STORE_ERR_UNIQUE_TAKEN;
        }
    }
    st = insert_entry_imported(db, key, snap->body, snap->body_hash, snap->created_by,
                               snap->updated_by, snap->created_at, snap->updated_at,
                               snap->expires_at, sync_id, snap->deleted_at, vv_json, out_id, serr);
    if (st != STORE_OK) {
        return st;
    }
    st = union_tags(db, *out_id, (const char *const *)snap->tags, snap->ntags, serr);
    if (st != STORE_OK) {
        return st;
    }
    return fts_resync(db, *out_id, serr);
}

static StoreStatus accept_out_one(sqlite3 *db, long long id, Entry **out_entries, size_t *out_count,
                                  StoreError *serr)
{
    Entry *arr = NULL;
    StoreStatus st = STORE_OK;

    arr = (Entry *)calloc(1U, sizeof(Entry));
    if (arr == NULL) {
        return STORE_ERR_OOM;
    }
    st = load_entry_by_id(db, id, &arr[0], serr);
    if (st != STORE_OK) {
        free(arr);
        return st;
    }
    *out_entries = arr;
    *out_count = 1U;
    return STORE_OK;
}

static StoreStatus accept_out_two(sqlite3 *db, long long a, long long b, Entry **out_entries,
                                  size_t *out_count, StoreError *serr)
{
    Entry *arr = NULL;
    StoreStatus st = STORE_OK;

    arr = (Entry *)calloc(2U, sizeof(Entry));
    if (arr == NULL) {
        return STORE_ERR_OOM;
    }
    st = load_entry_by_id(db, a, &arr[0], serr);
    if (st != STORE_OK) {
        free(arr);
        return st;
    }
    st = load_entry_by_id(db, b, &arr[1], serr);
    if (st != STORE_OK) {
        store_entry_free(&arr[0]);
        free(arr);
        return st;
    }
    *out_entries = arr;
    *out_count = 2U;
    return STORE_OK;
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters)
static StoreStatus accept_keep_local(sqlite3 *db, const char *device_id, const char *now,
                                     const SnapshotFields *local, const SnapshotFields *incoming,
                                     Entry **out_entries, size_t *out_count, StoreError *serr)
// NOLINTEND(bugprone-easily-swappable-parameters)
{
    Entry e;
    StoreStatus st = STORE_OK;

    memset(&e, 0, sizeof(e));
    st = load_entry_by_sync_id(db, local->sync_id, &e, serr);
    if (st != STORE_OK) {
        return st;
    }
    st = vv_union_bump(db, e.id, e.version_vector, incoming->version_vector, device_id, now, serr);
    if (st != STORE_OK) {
        store_entry_free(&e);
        return st;
    }
    {
        long long id = e.id;
        store_entry_free(&e);
        return accept_out_one(db, id, out_entries, out_count, serr);
    }
}

/* Clear key so another row can claim it. If that would collide on body_hash,
 * fail (decision:sync-import-hash-demote — never invent key=sync_id). */
static StoreStatus demote_occupant_key(sqlite3 *db, long long occupant_id, StoreError *serr)
{
    char *hash = NULL;
    Entry e;
    int taken = 0;
    StoreStatus st = STORE_OK;

    memset(&e, 0, sizeof(e));
    st = load_entry_by_id(db, occupant_id, &e, serr);
    if (st != STORE_OK) {
        return st;
    }
    st = load_body_hash(db, occupant_id, &hash, serr);
    if (st != STORE_OK) {
        store_entry_free(&e);
        return st;
    }
    st = hash_taken_by_other(db, hash, e.sync_id, NULL, &taken, serr);
    if (st != STORE_OK) {
        free(hash);
        store_entry_free(&e);
        return st;
    }
    if (taken) {
        free(hash);
        store_entry_free(&e);
        return STORE_ERR_UNIQUE_TAKEN;
    }
    st = write_key(db, occupant_id, NULL, serr);
    if (st == STORE_OK) {
        st = stamp_entry(db, occupant_id, serr);
    }
    if (st == STORE_OK) {
        st = fts_resync(db, occupant_id, serr);
    }
    free(hash);
    store_entry_free(&e);
    return st;
}

/* Free a key/hash slot held by a different sync_id (Round 7: never SQLITE unique). */
static StoreStatus demote_other_if_unique_taken(sqlite3 *db, const SnapshotFields *incoming,
                                                StoreError *serr)
{
    int taken = 0;
    long long occ = 0;
    StoreStatus st = STORE_OK;

    if (incoming == NULL || incoming->sync_id == NULL) {
        return STORE_ERR_INTERNAL;
    }
    if (incoming->key != NULL) {
        st = key_taken_by_other(db, incoming->key, incoming->sync_id, &occ, &taken, serr);
        if (st != STORE_OK) {
            return st;
        }
        if (taken) {
            return demote_occupant_key(db, occ, serr);
        }
        return STORE_OK;
    }
    st = hash_taken_by_other(db, incoming->body_hash, incoming->sync_id, &occ, &taken, serr);
    if (st != STORE_OK) {
        return st;
    }
    if (taken) {
        /* Occupant is keyless with this hash — cannot invent a key for them. */
        return STORE_ERR_UNIQUE_TAKEN;
    }
    return STORE_OK;
}

static StoreStatus accept_keep_incoming(sqlite3 *db, const char *device_id, const char *now,
                                        StoreConflictReason reason, const SnapshotFields *local,
                                        const SnapshotFields *incoming, Entry **out_entries,
                                        size_t *out_count, StoreError *serr)
{
    StoreStatus st = STORE_OK;
    Entry e;
    long long id = 0;

    memset(&e, 0, sizeof(e));
    if (reason == STORE_CONFLICT_CONCURRENT_VV) {
        st = load_entry_by_sync_id(db, incoming->sync_id, &e, serr);
        if (st != STORE_OK) {
            return st;
        }
        id = e.id;
        /* Incoming may rekey onto a slot another local row holds. */
        st = demote_other_if_unique_taken(db, incoming, serr);
        if (st != STORE_OK) {
            store_entry_free(&e);
            return st;
        }
        st = apply_incoming_fields(db, id, incoming->key, incoming->body, incoming->body_hash,
                                   incoming->created_by, incoming->updated_by, incoming->expires_at,
                                   incoming->deleted_at, incoming->updated_at, incoming->tags,
                                   incoming->ntags, serr);
        if (st != STORE_OK) {
            store_entry_free(&e);
            return st;
        }
        st = vv_union_bump(db, id, e.version_vector, incoming->version_vector, device_id, NULL,
                           serr);
        store_entry_free(&e);
        if (st != STORE_OK) {
            return st;
        }
        return accept_out_one(db, id, out_entries, out_count, serr);
    }

    /* Clash: incoming takes the contested slot; demote local occupant. */
    st = load_entry_by_sync_id(db, local->sync_id, &e, serr);
    if (st != STORE_OK) {
        return st;
    }
    if (reason == STORE_CONFLICT_KEY_CLASH) {
        st = demote_occupant_key(db, e.id, serr);
    } else if (reason == STORE_CONFLICT_HASH_CLASH) {
        /* Local is keyless owning the hash — cannot invent a key; refuse. */
        st = STORE_ERR_UNIQUE_TAKEN;
    }
    store_entry_free(&e);
    if (st != STORE_OK) {
        return st;
    }

    st = insert_snapshot_row(db, incoming, 1, device_id, 0, &id, serr);
    if (st != STORE_OK) {
        return st;
    }
    st = apply_vv_bump(db, id, device_id, incoming->version_vector, serr);
    if (st != STORE_OK) {
        return st;
    }
    memset(&e, 0, sizeof(e));
    st = load_entry_by_sync_id(db, local->sync_id, &e, serr);
    if (st != STORE_OK) {
        return st;
    }
    st = vv_union_bump(db, e.id, e.version_vector, incoming->version_vector, device_id, now, serr);
    store_entry_free(&e);
    if (st != STORE_OK) {
        return st;
    }
    return accept_out_one(db, id, out_entries, out_count, serr);
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters)
static StoreStatus accept_keep_both(sqlite3 *db, const char *device_id, const char *now,
                                    StoreConflictReason reason, const SnapshotFields *local,
                                    const SnapshotFields *incoming, Entry **out_entries,
                                    size_t *out_count, StoreError *serr)
// NOLINTEND(bugprone-easily-swappable-parameters)
{
    Entry e;
    long long local_id = 0;
    long long new_id = 0;
    StoreStatus st = STORE_OK;
    int remint = (reason == STORE_CONFLICT_CONCURRENT_VV);

    memset(&e, 0, sizeof(e));
    st = load_entry_by_sync_id(db, local->sync_id, &e, serr);
    if (st != STORE_OK) {
        return st;
    }
    local_id = e.id;
    st = vv_union_bump(db, local_id, e.version_vector, incoming->version_vector, device_id, now,
                       serr);
    store_entry_free(&e);
    if (st != STORE_OK) {
        return st;
    }

    st = insert_snapshot_row(db, incoming, remint ? 0 : 1, device_id, 1, &new_id, serr);
    if (st != STORE_OK) {
        return st;
    }
    if (!remint) {
        /* Preserve incoming VV then bump. */
        memset(&e, 0, sizeof(e));
        st = load_entry_by_id(db, new_id, &e, serr);
        if (st != STORE_OK) {
            return st;
        }
        st = apply_vv_bump(db, new_id, device_id, e.version_vector, serr);
        store_entry_free(&e);
        if (st != STORE_OK) {
            return st;
        }
    }
    return accept_out_two(db, local_id, new_id, out_entries, out_count, serr);
}

/* Whether counters[of] is higher than another version's counter. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the count, then the version
static bool higher_than_another(const unsigned long long *counters, size_t n, size_t of)
{
    size_t other = 0;

    for (; other < n; other++) {
        if (other != of && counters[of] > counters[other]) {
            return true;
        }
    }
    return false;
}

// cppcheck-suppress staticFunction ; public API (store.h); used by the tests
void store_versions_from_device(const unsigned long long *counters, size_t n, bool *out_local)
{
    size_t i = 0;

    for (i = 0; i < n; i++) {
        out_local[i] = higher_than_another(counters, n, i);
    }
}

/* This device's counter in a snapshot's version vector. */
static StoreStatus snapshot_counter(Store *s, const SnapshotFields *snap, unsigned long long *out)
{
    VvPair *pairs = NULL;
    size_t n = 0U;
    StoreStatus st = vv_parse_pairs(s->db, snap->version_vector, &pairs, &n, &s->last);

    if (st == STORE_OK) {
        *out = vv_clock_of(pairs, n, s->device_id);
        vv_pairs_free(pairs, n);
    }
    return st;
}

/* Which of the two snapshots came from this device. 0 and 1 are the stored local and incoming
   snapshots; flags[i] is its answer. */
static StoreStatus snapshot_authors(Store *s, const SnapshotFields *local,
                                    const SnapshotFields *incoming, bool flags[2])
{
    unsigned long long counters[2] = {0ULL, 0ULL};
    StoreStatus st = snapshot_counter(s, local, &counters[0]);

    if (st == STORE_OK) {
        st = snapshot_counter(s, incoming, &counters[1]);
    }
    if (st == STORE_OK) {
        store_versions_from_device(counters, 2U, flags);
    }
    return st;
}

/* Turn a keep by authorship into the keep of the stored labels: the version this device wrote
   is the one with the higher counter, whichever snapshot holds it. */
static StoreStatus accept_resolve_authored(Store *s, const SnapshotFields *local,
                                           const SnapshotFields *incoming, StoreConflictKeep *keep)
{
    bool flags[2] = {false, false};
    StoreStatus st = snapshot_authors(s, local, incoming, flags);
    bool one = flags[0] != flags[1];

    if (st != STORE_OK) {
        return st;
    }
    if (*keep == STORE_KEEP_AUTHORED && !one) {
        return STORE_ERR_AUTHOR_UNCLEAR;
    }
    if (*keep == STORE_KEEP_NOT_AUTHORED && !one) {
        *keep = STORE_KEEP_INCOMING;
    } else if (*keep == STORE_KEEP_AUTHORED) {
        /* the stored local snapshot is the one this device wrote when flags[0], else the incoming
         */
        *keep = STORE_KEEP_INCOMING;
        if (flags[0]) {
            *keep = STORE_KEEP_LOCAL;
        }
    } else {
        *keep = STORE_KEEP_LOCAL;
        if (flags[0]) {
            *keep = STORE_KEEP_INCOMING;
        }
    }
    return STORE_OK;
}

/* The two snapshots of a conflict, and where the survivors of an accept go. */
typedef struct {
    const SnapshotFields *local;
    const SnapshotFields *incoming;
} SnapshotPair;

typedef struct {
    const char *now;
    Entry **entries;
    size_t *count;
} AcceptOut;

/* One keep: by authorship it is first turned into the stored labels' keep. */
static StoreStatus accept_apply_keep(Store *s, StoreConflictKeep keep, StoreConflictReason reason,
                                     SnapshotPair snaps, AcceptOut out)
{
    StoreStatus st = STORE_OK;

    if (keep == STORE_KEEP_AUTHORED || keep == STORE_KEEP_NOT_AUTHORED) {
        st = accept_resolve_authored(s, snaps.local, snaps.incoming, &keep);
    }
    if (st != STORE_OK) {
        return st;
    }
    if (keep == STORE_KEEP_LOCAL) {
        return accept_keep_local(s->db, s->device_id, out.now, snaps.local, snaps.incoming,
                                 out.entries, out.count, &s->last);
    }
    if (keep == STORE_KEEP_INCOMING) {
        return accept_keep_incoming(s->db, s->device_id, out.now, reason, snaps.local,
                                    snaps.incoming, out.entries, out.count, &s->last);
    }
    if (keep == STORE_KEEP_BOTH) {
        return accept_keep_both(s->db, s->device_id, out.now, reason, snaps.local, snaps.incoming,
                                out.entries, out.count, &s->last);
    }
    return STORE_ERR_INTERNAL;
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters)
StoreStatus store_conflict_accept(Store *s, long long conflict_id, StoreConflictKeep keep,
                                  const char *now, Entry **out_entries, size_t *out_count)
// NOLINTEND(bugprone-easily-swappable-parameters)
{
    char *sync_id = NULL;
    char *local_json = NULL;
    char *incoming_json = NULL;
    StoreConflictReason reason = STORE_CONFLICT_CONCURRENT_VV;
    SnapshotFields local;
    SnapshotFields incoming;
    StoreStatus st = STORE_OK;

    if (s == NULL || s->db == NULL || s->device_id == NULL || now == NULL || out_entries == NULL ||
        out_count == NULL) {
        return STORE_ERR_INTERNAL;
    }
    *out_entries = NULL;
    *out_count = 0U;
    memset(&local, 0, sizeof(local));
    memset(&incoming, 0, sizeof(incoming));
    st = begin_write(s);
    if (st != STORE_OK) {
        return st;
    }
    st = accept_load_conflict(s->db, conflict_id, &sync_id, &local_json, &incoming_json, &reason,
                              &s->last);
    if (st != STORE_OK) {
        goto fail;
    }
    (void)sync_id;
    st = snapshot_parse(s->db, local_json, &local, &s->last);
    if (st != STORE_OK) {
        goto fail;
    }
    st = snapshot_parse(s->db, incoming_json, &incoming, &s->last);
    if (st != STORE_OK) {
        goto fail;
    }

    st = accept_apply_keep(s, keep, reason, (SnapshotPair){.local = &local, .incoming = &incoming},
                           (AcceptOut){.now = now, .entries = out_entries, .count = out_count});
    if (st != STORE_OK) {
        goto fail;
    }
    st = delete_conflict_row(s->db, conflict_id, &s->last);
    if (st != STORE_OK) {
        goto fail;
    }
    if (commit_write(s) != 0) {
        st = STORE_ERR_SQLITE;
        goto fail;
    }
    free(sync_id);
    free(local_json);
    free(incoming_json);
    snapshot_fields_free(&local);
    snapshot_fields_free(&incoming);
    return STORE_OK;

fail:
    if (*out_entries != NULL) {
        size_t i = 0;
        for (i = 0; i < *out_count; i++) {
            store_entry_free(&(*out_entries)[i]);
        }
        free(*out_entries);
        *out_entries = NULL;
        *out_count = 0U;
    }
    free(sync_id);
    free(local_json);
    free(incoming_json);
    snapshot_fields_free(&local);
    snapshot_fields_free(&incoming);
    rollback_quiet(s->db);
    return st;
}

void store_conflict_versions_free(StoreConflictVersions *v)
{
    size_t i = 0;

    for (i = 0; v != NULL && i < v->count; i++) {
        free(v->items[i].id);
        free(v->items[i].key);
        free(v->items[i].updated_at);
        free(v->items[i].updated_by);
        free(v->items[i].version_vector);
    }
    if (v != NULL) {
        free(v->items);
        memset(v, 0, sizeof(*v));
    }
}

/* One version from a snapshot: copies of what the failure lists. false when out of memory. */
static bool conflict_version_fill(StoreConflictVersion *v, const SnapshotFields *snap, bool local)
{
    v->id = dup_str(snap->sync_id);
    v->key = snap->key != NULL ? dup_str(snap->key) : NULL;
    v->updated_at = dup_str(snap->updated_at);
    v->updated_by = dup_str(snap->updated_by);
    v->version_vector = dup_str(snap->version_vector);
    v->local = local;
    if (snap->key != NULL && v->key == NULL) {
        return false;
    }
    return (v->id != NULL && v->updated_at != NULL && v->updated_by != NULL &&
            v->version_vector != NULL) != 0;
}

StoreStatus store_conflict_versions(Store *s, long long conflict_id, StoreConflictVersions *out)
{
    char *sync_id = NULL;
    char *local_json = NULL;
    char *incoming_json = NULL;
    StoreConflictReason reason = STORE_CONFLICT_CONCURRENT_VV;
    SnapshotFields snaps[2];
    bool flags[2] = {false, false};
    StoreStatus st = STORE_OK;

    if (s == NULL || s->db == NULL || s->device_id == NULL || out == NULL) {
        return STORE_ERR_INTERNAL;
    }
    memset(out, 0, sizeof(*out));
    memset(snaps, 0, sizeof(snaps));
    st = accept_load_conflict(s->db, conflict_id, &sync_id, &local_json, &incoming_json, &reason,
                              &s->last);
    if (st == STORE_OK) {
        st = snapshot_parse(s->db, local_json, &snaps[0], &s->last);
    }
    if (st == STORE_OK) {
        st = snapshot_parse(s->db, incoming_json, &snaps[1], &s->last);
    }
    if (st == STORE_OK) {
        st = snapshot_authors(s, &snaps[0], &snaps[1], flags);
    }
    if (st == STORE_OK) {
        out->items = (StoreConflictVersion *)calloc(2U, sizeof(*out->items));
        /* The count follows the array: the free walks count items. */
        out->count = out->items != NULL ? 2U : 0U;
        st = out->items != NULL && conflict_version_fill(&out->items[0], &snaps[0], flags[0]) &&
                     conflict_version_fill(&out->items[1], &snaps[1], flags[1])
                 ? STORE_OK
                 : STORE_ERR_OOM;
        out->local = (size_t)flags[0] + (size_t)flags[1];
    }
    if (st != STORE_OK) {
        store_conflict_versions_free(out);
    }
    free(sync_id);
    free(local_json);
    free(incoming_json);
    snapshot_fields_free(&snaps[0]);
    snapshot_fields_free(&snaps[1]);
    return st;
}

/* ---- settings writes (007 ST-4.3 through ST-4.6) --------------------------- */

enum {
    HISTORY_AT_PARAM = 5,
    HISTORY_TRIM_SQL = 192,
    BRAIN_RESET_BINDS = 5,
    BRAIN_WRITE_BINDS = 6,
    BIND_VECTOR = 5,
    OPEN_ERR_CAP = 256
};

/* Column order and the public (user_db, key, flag) order are fixed. */
// NOLINTBEGIN(bugprone-easily-swappable-parameters)

static const char k_setting_actor[] = "{\"kind\":\"human\",\"id\":null}";
static const char k_brain_quota[] =
    "this brain has 256 settings, the most it can hold. Reset settings you don't need with "
    "'remember settings reset'.";

static const char *setting_actor(const char *updated_by)
{
    if (updated_by != NULL && updated_by[0] != '\0') {
        return updated_by;
    }
    return k_setting_actor;
}

static void setting_fail(SettingWriteResult *out, SettingStatus st)
{
    if (out == NULL) {
        return;
    }
    out->status = st;
    out->changed = false;
}

static int bind_text_or_null(sqlite3_stmt *stmt, int index, const char *text)
{
    if (text == NULL) {
        return sqlite3_bind_null(stmt, index);
    }
    return sqlite3_bind_text(stmt, index, text, -1, SQLITE_TRANSIENT);
}

static int load_user_row(sqlite3 *db, const char *key, bool *found, char **value, char *err,
                         size_t errlen)
{
    sqlite3_stmt *stmt = NULL;
    int rc = 0;

    *found = false;
    *value = NULL;
    if (sqlite3_prepare_v2(db, "SELECT value FROM settings WHERE key = ?1;", -1, &stmt, NULL) !=
        SQLITE_OK) {
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        return -1;
    }
    (void)sqlite3_bind_text(stmt, 1, key, -1, SQLITE_TRANSIENT);
    rc = sqlite3_step(stmt);
    if (rc == SQLITE_DONE) {
        (void)sqlite3_finalize(stmt);
        return 0;
    }
    if (rc != SQLITE_ROW) {
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        (void)sqlite3_finalize(stmt);
        return -1;
    }
    *found = true;
    if (sqlite3_column_text(stmt, 0) != NULL) {
        *value = dup_str((const char *)sqlite3_column_text(stmt, 0));
    }
    (void)sqlite3_finalize(stmt);
    if (*value == NULL) {
        set_err(err, errlen, "out of memory");
        return -1;
    }
    return 0;
}

static int load_brain_row(sqlite3 *db, const char *key, bool *found, bool *live, char **value,
                          char **vector, char *err, size_t errlen, StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;
    int rc = 0;

    *found = false;
    *live = false;
    *value = NULL;
    *vector = NULL;
    if (sqlite3_prepare_v2(db,
                           "SELECT value, version_vector, deleted_at FROM settings WHERE key = ?1;",
                           -1, &stmt, NULL) != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        return -1;
    }
    (void)sqlite3_bind_text(stmt, 1, key, -1, SQLITE_TRANSIENT);
    rc = sqlite3_step(stmt);
    if (rc == SQLITE_DONE) {
        (void)sqlite3_finalize(stmt);
        return 0;
    }
    if (rc != SQLITE_ROW) {
        capture_sqlite_error(db, serr);
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        (void)sqlite3_finalize(stmt);
        return -1;
    }
    *found = true;
    if (sqlite3_column_type(stmt, 2) == SQLITE_NULL) {
        *live = true;
    }
    if (sqlite3_column_text(stmt, 0) != NULL) {
        *value = dup_str((const char *)sqlite3_column_text(stmt, 0));
    }
    if (sqlite3_column_text(stmt, 1) != NULL) {
        *vector = dup_str((const char *)sqlite3_column_text(stmt, 1));
    }
    (void)sqlite3_finalize(stmt);
    if (*value == NULL || *vector == NULL) {
        free(*value);
        free(*vector);
        *value = NULL;
        *vector = NULL;
        set_err(err, errlen, "out of memory");
        return -1;
    }
    return 0;
}

static int row_quota_hit(sqlite3 *db, bool found, bool *hit, char *err, size_t errlen,
                         StoreError *serr)
{
    long long count = 0;

    *hit = false;
    if (found) {
        return 0;
    }
    if (select_i64(db, "SELECT COUNT(*) FROM settings;", NULL, &count, err, errlen, serr) != 0) {
        return -1;
    }
    if (count >= (long long)SETTING_ROW_QUOTA) {
        *hit = true;
    }
    return 0;
}

static int insert_setting_history(sqlite3 *db, const char *key, const char *old_value,
                                  const char *new_value, const char *actor, const char *now,
                                  char *err, size_t errlen, StoreError *serr)
{
    sqlite3_stmt *stmt = NULL;

    if (sqlite3_prepare_v2(db,
                           "INSERT INTO settings_history (key, old_value, new_value, updated_by, "
                           "at) VALUES (?1, ?2, ?3, ?4, ?5);",
                           -1, &stmt, NULL) != SQLITE_OK) {
        capture_sqlite_error(db, serr);
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        return -1;
    }
    (void)sqlite3_bind_text(stmt, 1, key, -1, SQLITE_TRANSIENT);
    (void)bind_text_or_null(stmt, 2, old_value);
    (void)bind_text_or_null(stmt, 3, new_value);
    (void)sqlite3_bind_text(stmt, 4, actor, -1, SQLITE_TRANSIENT);
    (void)sqlite3_bind_text(stmt, HISTORY_AT_PARAM, now, -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        capture_sqlite_error(db, serr);
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        (void)sqlite3_finalize(stmt);
        return -1;
    }
    (void)sqlite3_finalize(stmt);
    return 0;
}

static int trim_setting_history(sqlite3 *db, const char *key, char *err, size_t errlen,
                                StoreError *serr)
{
    char sql[HISTORY_TRIM_SQL];
    const char *binds[1];
    int n = 0;

    n = snprintf(sql, sizeof(sql),
                 "DELETE FROM settings_history WHERE key = ?1 AND rowid NOT IN "
                 "(SELECT rowid FROM settings_history WHERE key = ?1 "
                 "ORDER BY rowid DESC LIMIT %d);",
                 SETTING_HISTORY_KEEP);
    if (n < 0 || (size_t)n >= sizeof(sql)) {
        set_err(err, errlen, "internal error");
        return -1;
    }
    binds[0] = key;
    return exec_bound(db, sql, binds, 1, err, errlen, serr);
}

static int bump_setting_seq(sqlite3 *db, const char *device_id, const char *vv_in, char *vv_out,
                            size_t vv_cap, char *err, size_t errlen, StoreError *serr)
{
    if (vv_increment(vv_in != NULL ? vv_in : "{}", device_id, vv_out, vv_cap) != 0) {
        set_err(err, errlen, "internal error");
        return -1;
    }
    return exec_sql(db, "UPDATE brain_meta SET change_seq = change_seq + 1;", err, errlen, serr);
}

static int write_user_row(sqlite3 *db, bool found, const char *key, const char *json,
                          const char *actor, const char *now, bool reset, char *err, size_t errlen)
{
    const char *sql = NULL;
    const char *binds[4];

    if (reset) {
        binds[0] = key;
        return exec_bound(db, "DELETE FROM settings WHERE key = ?1;", binds, 1, err, errlen, NULL);
    }
    if (found) {
        sql = "UPDATE settings SET value = ?2, updated_by = ?3, updated_at = ?4 WHERE key = ?1;";
    } else {
        sql = "INSERT INTO settings (key, value, updated_by, updated_at) VALUES (?1, ?2, ?3, ?4);";
    }
    binds[0] = key;
    binds[1] = json;
    binds[2] = actor;
    binds[3] = now;
    return exec_bound(db, sql, binds, 4, err, errlen, NULL);
}

static int write_brain_row(sqlite3 *db, bool found, bool reset, const char *key, const char *json,
                           const char *actor, const char *now, const char *device_id,
                           const char *vector, char *err, size_t errlen, StoreError *serr)
{
    const char *sql = NULL;
    const char *binds[BRAIN_WRITE_BINDS];

    if (reset) {
        sql = "UPDATE settings SET updated_by = ?2, updated_at = ?3, device_id = ?4, "
              "version_vector = ?5, deleted_at = ?3, change_seq = (SELECT change_seq FROM "
              "brain_meta) WHERE key = ?1;";
        binds[0] = key;
        binds[1] = actor;
        binds[2] = now;
        binds[3] = device_id;
        binds[4] = vector;
        return exec_bound(db, sql, binds, BRAIN_RESET_BINDS, err, errlen, serr);
    }
    if (found) {
        sql = "UPDATE settings SET value = ?2, updated_by = ?3, updated_at = ?4, device_id = ?5, "
              "version_vector = ?6, deleted_at = NULL, change_seq = (SELECT change_seq FROM "
              "brain_meta) WHERE key = ?1;";
    } else {
        sql = "INSERT INTO settings (key, value, updated_by, updated_at, device_id, "
              "version_vector, deleted_at, change_seq) VALUES (?1, ?2, ?3, ?4, ?5, ?6, NULL, "
              "(SELECT change_seq FROM brain_meta));";
    }
    binds[0] = key;
    binds[1] = json;
    binds[2] = actor;
    binds[3] = now;
    binds[4] = device_id;
    binds[BIND_VECTOR] = vector;
    return exec_bound(db, sql, binds, BRAIN_WRITE_BINDS, err, errlen, serr);
}

static int load_mutate_row(Store *s, sqlite3 *db, bool brain, const char *key, bool *found,
                           bool *live, char **value, char **vector, char *err, size_t errlen,
                           StoreError **serr_out)
{
    *found = false;
    *live = false;
    *value = NULL;
    *vector = NULL;
    *serr_out = NULL;
    if (brain) {
        *serr_out = &s->last;
        return load_brain_row(db, key, found, live, value, vector, err, errlen, *serr_out);
    }
    if (load_user_row(db, key, found, value, err, errlen) != 0) {
        return -1;
    }
    if (*found) {
        *live = true;
    }
    return 0;
}

static bool setting_write_noop(bool reset, bool live, const char *value, const char *json)
{
    if (reset) {
        if (live) {
            return false;
        }
        return true;
    }
    if (live && value != NULL && json != NULL && strcmp(value, json) == 0) {
        return true;
    }
    return false;
}

/* 1 when a new key is over quota (sentence already stored), -1 on a store
   failure, 0 to continue. An existing row, including a tombstone, is 0. */
static int refuse_new_key(sqlite3 *db, bool brain, bool found, char *err, size_t errlen,
                          StoreError *serr)
{
    bool hit = false;

    if (row_quota_hit(db, found, &hit, err, errlen, serr) != 0) {
        return -1;
    }
    if (!hit) {
        return 0;
    }
    if (brain) {
        set_err(err, errlen, k_brain_quota);
    } else if (err != NULL && errlen > 0U) {
        err[0] = '\0';
    }
    return 1;
}

static int write_changed_row(const Store *s, sqlite3 *db, bool brain, bool found, bool reset,
                             const char *key, const char *json, const char *actor, const char *now,
                             const char *vector, char *err, size_t errlen, StoreError *serr)
{
    char vector_out[VV_OUT_MAX];
    const char *vector_in = "{}";

    if (!brain) {
        return write_user_row(db, found, key, json, actor, now, reset, err, errlen);
    }
    if (found) {
        vector_in = vector;
    }
    if (bump_setting_seq(db, s->device_id, vector_in, vector_out, sizeof(vector_out), err, errlen,
                         serr) != 0) {
        return -1;
    }
    return write_brain_row(db, found, reset, key, json, actor, now, s->device_id, vector_out, err,
                           errlen, serr);
}

/* Transaction is already open. Commits a real write and rolls a no-op or a
   refusal back. */
static SettingStatus mutate_setting(Store *s, sqlite3 *db, bool brain, bool reset, const char *key,
                                    const char *json, const char *actor, SettingWriteResult *out,
                                    char *err, size_t errlen)
{
    StoreError *serr = NULL;
    bool found = false;
    bool live = false;
    char *value = NULL;
    char *vector = NULL;
    char now[ISO_TS_MIN_BUFLEN];
    const char *old_value = NULL;
    const char *new_value = NULL;
    int over = 0;

    if (load_mutate_row(s, db, brain, key, &found, &live, &value, &vector, err, errlen, &serr) !=
        0) {
        goto store_fail;
    }
    if (setting_write_noop(reset, live, value, json)) {
        goto noop;
    }
    if (!reset && !found) {
        SettingStatus st = SETTING_ERR_QUOTA;

        over = refuse_new_key(db, brain, found, err, errlen, serr);
        if (over != 0) {
            if (over < 0) {
                st = SETTING_ERR_STORE;
            }
            rollback_quiet(db);
            free(value);
            free(vector);
            setting_fail(out, st);
            return st;
        }
    }
    if (utc_now(now, sizeof(now)) != 0) {
        set_err(err, errlen, "internal error");
        goto store_fail;
    }
    if (write_changed_row(s, db, brain, found, reset, key, json, actor, now, vector, err, errlen,
                          serr) != 0) {
        goto store_fail;
    }
    if (live) {
        old_value = value;
    }
    if (!reset) {
        new_value = json;
    }
    if (insert_setting_history(db, key, old_value, new_value, actor, now, err, errlen, serr) != 0 ||
        trim_setting_history(db, key, err, errlen, serr) != 0 ||
        exec_sql(db, "COMMIT;", err, errlen, serr) != 0) {
        goto store_fail;
    }
    free(value);
    free(vector);
    out->status = SETTING_OK;
    out->changed = true;
    return SETTING_OK;

noop:
    rollback_quiet(db);
    free(value);
    free(vector);
    out->status = SETTING_OK;
    out->changed = false;
    return SETTING_OK;

store_fail:
    rollback_quiet(db);
    free(value);
    free(vector);
    setting_fail(out, SETTING_ERR_STORE);
    return SETTING_ERR_STORE;
}

static int open_user_write(Store *brain, const char *path, sqlite3 **out, char *err, size_t errlen)
{
    int rc = 0;

    *out = NULL;
    if (path == NULL || path[0] == '\0') {
        set_err(err, errlen, "empty database path");
        return -1;
    }
    if (store_user_db_ensure(path, err, errlen) != 0) {
        return -1;
    }
    rc = sqlite3_open_v2(path, out, SQLITE_OPEN_READWRITE, NULL);
    if (rc != SQLITE_OK) {
        /* sqlite3_errmsg(NULL) is "out of memory". sqlite3_close(NULL) is a no-op. */
        set_errf(err, errlen, "cannot open database", sqlite3_errmsg(*out));
        (void)sqlite3_close(*out);
        *out = NULL;
        return -1;
    }
    if (apply_pragmas(*out, STORE_DEFAULT_BUSY_TIMEOUT_MS, err, errlen, NULL) != 0) {
        (void)sqlite3_close(*out);
        *out = NULL;
        return -1;
    }
    watch_commits(brain, *out);
    return 0;
}

/* Read-write open that does not create the file. A missing file is absent. */
static int open_user_existing(const char *path, sqlite3 **out, bool *absent, char *err,
                              size_t errlen)
{
    int rc = 0;
    int fd = -1;

    *out = NULL;
    *absent = false;
    if (path == NULL || path[0] == '\0') {
        *absent = true;
        return 0;
    }
    /* The same rule as store_user_db_ensure: a symlink is not followed. A read
       or reset opens by path, so without this check it wrote through one.
       O_NONBLOCK: a FIFO at the path does not hang the open. */
    fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        if (errno == ENOENT) {
            *absent = true;
            return 0;
        }
        /* Single-threaded CLI; strerror_r's signature is not portable (XSI vs GNU). */
        // NOLINTNEXTLINE(concurrency-mt-unsafe)
        set_errf(err, errlen, "cannot open database", strerror(errno));
        return -1;
    }
    (void)close(fd);
    rc = sqlite3_open_v2(path, out, SQLITE_OPEN_READWRITE, NULL);
    if (rc != SQLITE_OK) {
        /* The file was there a moment ago; a race that removes it is an error. */
        char message[OPEN_ERR_CAP];

        message[0] = '\0';
        if (*out != NULL) {
            (void)snprintf(message, sizeof(message), "%s", sqlite3_errmsg(*out));
            (void)sqlite3_close(*out);
            *out = NULL;
        }
        set_errf(err, errlen, "cannot open database", message[0] != '\0' ? message : "missing");
        return -1;
    }
    if (apply_pragmas(*out, STORE_DEFAULT_BUSY_TIMEOUT_MS, err, errlen, NULL) != 0) {
        (void)sqlite3_close(*out);
        *out = NULL;
        return -1;
    }
    return 0;
}

static SettingStatus begin_user_tx(sqlite3 *db, char *err, size_t errlen)
{
    if (exec_sql(db, "BEGIN IMMEDIATE;", err, errlen, NULL) != 0) {
        return SETTING_ERR_STORE;
    }
    return SETTING_OK;
}

static SettingStatus begin_brain_tx(Store *s, char *err, size_t errlen)
{
    StoreStatus st = STORE_OK;

    st = begin_write(s);
    if (st != STORE_OK) {
        set_err(err, errlen, store_status_message(st));
        return SETTING_ERR_STORE;
    }
    return SETTING_OK;
}

/* updated_by / updated_at for one live row. A value that does not fit, or that
   contains a NUL, fails the read. Truncating it would hide a hand edit. */
static int load_stamp(sqlite3 *db, const char *key, char *actor, size_t actor_cap, char *at,
                      size_t at_cap, char *err, size_t errlen)
{
    sqlite3_stmt *stmt = NULL;
    int rc = 0;
    const unsigned char *by_text = NULL;
    const unsigned char *at_text = NULL;
    int by_n = 0;
    int at_n = 0;

    actor[0] = '\0';
    at[0] = '\0';
    if (sqlite3_prepare_v2(db, "SELECT updated_by, updated_at FROM settings WHERE key = ?1;", -1,
                           &stmt, NULL) != SQLITE_OK) {
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        return -1;
    }
    (void)sqlite3_bind_text(stmt, 1, key, -1, SQLITE_TRANSIENT);
    rc = sqlite3_step(stmt);
    if (rc == SQLITE_DONE) {
        (void)sqlite3_finalize(stmt);
        return 0;
    }
    if (rc != SQLITE_ROW) {
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        (void)sqlite3_finalize(stmt);
        return -1;
    }
    by_text = sqlite3_column_text(stmt, 0);
    at_text = sqlite3_column_text(stmt, 1);
    by_n = sqlite3_column_bytes(stmt, 0);
    at_n = sqlite3_column_bytes(stmt, 1);
    if (by_text == NULL || at_text == NULL || by_n < 0 || at_n < 0 || (size_t)by_n >= actor_cap ||
        (size_t)at_n >= at_cap || (size_t)by_n != strlen((const char *)by_text) ||
        (size_t)at_n != strlen((const char *)at_text)) {
        (void)sqlite3_finalize(stmt);
        set_err(err, errlen, "internal error");
        return SETTING_ERR_STORE;
    }
    memcpy(actor, by_text, (size_t)by_n);
    actor[(size_t)by_n] = '\0';
    memcpy(at, at_text, (size_t)at_n);
    at[(size_t)at_n] = '\0';
    (void)sqlite3_finalize(stmt);
    return 0;
}

static void fill_layer_json(const char *src, char *dest, size_t cap, bool *live)
{
    size_t n = 0;

    *live = false;
    dest[0] = '\0';
    if (src == NULL) {
        return;
    }
    n = strlen(src);
    if (n >= cap) {
        return;
    }
    memcpy(dest, src, n + 1U);
    *live = true;
}

SettingStatus store_setting_set(Store *brain, const char *user_db, const SettingWrite *w,
                                SettingWriteResult *out, char *err, size_t errlen)
{
    const SettingSpec *spec = NULL;
    SettingLayer layer = SETTING_LAYER_AUTO;
    SettingStatus st = SETTING_OK;
    char json[SETTING_VALUE_CAP];
    sqlite3 *udb = NULL;

    if (out != NULL) {
        memset(out, 0, sizeof(*out));
    }
    if (brain == NULL || brain->db == NULL || w == NULL || out == NULL) {
        set_err(err, errlen, "internal error");
        setting_fail(out, SETTING_ERR_STORE);
        return SETTING_ERR_STORE;
    }
    st = setting_prepare(store_settings_registry(brain), w->key, w->items, w->nitems, w->layer,
                         json, sizeof(json), &spec, &layer, err, errlen);
    if (st != SETTING_OK) {
        setting_fail(out, st);
        return st;
    }
    out->layer = layer;
    if (layer == SETTING_LAYER_USER) {
        if (open_user_write(brain, user_db, &udb, err, errlen) != 0 ||
            begin_user_tx(udb, err, errlen) != SETTING_OK) {
            if (udb != NULL) {
                (void)sqlite3_close(udb);
            }
            setting_fail(out, SETTING_ERR_STORE);
            return SETTING_ERR_STORE;
        }
        st = mutate_setting(brain, udb, false, false, spec->key, json, setting_actor(w->updated_by),
                            out, err, errlen);
        (void)sqlite3_close(udb);
        return st;
    }
    st = begin_brain_tx(brain, err, errlen);
    if (st != SETTING_OK) {
        setting_fail(out, st);
        return st;
    }
    return mutate_setting(brain, brain->db, true, false, spec->key, json,
                          setting_actor(w->updated_by), out, err, errlen);
}

static SettingStatus reset_on_layer(Store *brain, const char *user_db, const char *key,
                                    SettingLayer chosen, const char *updated_by,
                                    SettingWriteResult *out, char *err, size_t errlen)
{
    SettingStatus st = SETTING_OK;
    sqlite3 *udb = NULL;
    bool absent = false;

    out->layer = chosen;
    if (chosen == SETTING_LAYER_USER) {
        if (open_user_existing(user_db, &udb, &absent, err, errlen) != 0) {
            setting_fail(out, SETTING_ERR_STORE);
            return SETTING_ERR_STORE;
        }
        if (absent) {
            out->status = SETTING_OK;
            out->changed = false;
            return SETTING_OK;
        }
        watch_commits(brain, udb);
        if (begin_user_tx(udb, err, errlen) != SETTING_OK) {
            (void)sqlite3_close(udb);
            setting_fail(out, SETTING_ERR_STORE);
            return SETTING_ERR_STORE;
        }
        st = mutate_setting(brain, udb, false, true, key, NULL, setting_actor(updated_by), out, err,
                            errlen);
        (void)sqlite3_close(udb);
        return st;
    }
    st = begin_brain_tx(brain, err, errlen);
    if (st != SETTING_OK) {
        setting_fail(out, st);
        return st;
    }
    return mutate_setting(brain, brain->db, true, true, key, NULL, setting_actor(updated_by), out,
                          err, errlen);
}

SettingStatus store_setting_reset(Store *brain, const char *user_db, const char *key,
                                  SettingLayer layer, const char *updated_by,
                                  SettingWriteResult *out, char *err, size_t errlen)
{
    const SettingSpec *spec = NULL;
    SettingLayer chosen = SETTING_LAYER_AUTO;
    SettingStatus st = SETTING_OK;

    if (out != NULL) {
        memset(out, 0, sizeof(*out));
    }
    if (brain == NULL || brain->db == NULL || out == NULL) {
        set_err(err, errlen, "internal error");
        setting_fail(out, SETTING_ERR_STORE);
        return SETTING_ERR_STORE;
    }
    st = setting_choose_layer(store_settings_registry(brain), key, layer, &spec, &chosen, err,
                              errlen);
    if (st != SETTING_OK) {
        setting_fail(out, st);
        return st;
    }
    return reset_on_layer(brain, user_db, spec->key, chosen, updated_by, out, err, errlen);
}

SettingStatus store_setting_reset_stored(Store *brain, const char *user_db, const char *key,
                                         SettingLayer layer, const char *updated_by,
                                         SettingWriteResult *out, char *err, size_t errlen)
{
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
    }
    if (brain == NULL || brain->db == NULL || out == NULL || key == NULL || key[0] == '\0' ||
        (layer != SETTING_LAYER_USER && layer != SETTING_LAYER_BRAIN)) {
        set_err(err, errlen, "internal error");
        setting_fail(out, SETTING_ERR_STORE);
        return SETTING_ERR_STORE;
    }
    return reset_on_layer(brain, user_db, key, layer, updated_by, out, err, errlen);
}

void store_setting_rows_free(SettingStoredRow *rows, size_t n)
{
    size_t i = 0;

    if (rows == NULL) {
        return;
    }
    for (i = 0; i < n; i++) {
        free(rows[i].key);
        free(rows[i].value);
    }
    free(rows);
}

static int append_stored_row(SettingStoredRow **rows, size_t *n, size_t *cap, const char *key,
                             const char *value, char *err, size_t errlen)
{
    SettingStoredRow *grown = NULL;

    if (*n == *cap) {
        size_t next = (*cap == 0U) ? (size_t)GROW_MIN_CAP : (*cap * 2U);
        grown = (SettingStoredRow *)realloc(*rows, next * sizeof(*grown));
        if (grown == NULL) {
            set_err(err, errlen, "out of memory");
            return -1;
        }
        *rows = grown;
        *cap = next;
    }
    (*rows)[*n].key = dup_str(key);
    (*rows)[*n].value = dup_str(value);
    if ((*rows)[*n].key == NULL || (*rows)[*n].value == NULL) {
        free((*rows)[*n].key);
        free((*rows)[*n].value);
        set_err(err, errlen, "out of memory");
        return -1;
    }
    *n += 1U;
    return 0;
}

static SettingStatus list_live_db(sqlite3 *db, bool brain, SettingStoredRow **out_rows,
                                  size_t *out_n, char *err, size_t errlen)
{
    const char *sql = "SELECT key, value FROM settings ORDER BY key COLLATE BINARY;";
    sqlite3_stmt *stmt = NULL;
    SettingStoredRow *rows = NULL;
    size_t n = 0;
    size_t cap = 0;

    if (brain) {
        sql = "SELECT key, value FROM settings WHERE deleted_at IS NULL ORDER BY key COLLATE "
              "BINARY;";
    }
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        return SETTING_ERR_STORE;
    }
    for (;;) {
        const char *key = NULL;
        const char *value = NULL;
        int rc = sqlite3_step(stmt);
        if (rc == SQLITE_DONE) {
            break;
        }
        if (rc != SQLITE_ROW) {
            set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
            (void)sqlite3_finalize(stmt);
            store_setting_rows_free(rows, n);
            return SETTING_ERR_STORE;
        }
        key = (const char *)sqlite3_column_text(stmt, 0);
        value = (const char *)sqlite3_column_text(stmt, 1);
        if (key == NULL || value == NULL) {
            set_err(err, errlen, "out of memory");
            (void)sqlite3_finalize(stmt);
            store_setting_rows_free(rows, n);
            return SETTING_ERR_STORE;
        }
        if (append_stored_row(&rows, &n, &cap, key, value, err, errlen) != 0) {
            (void)sqlite3_finalize(stmt);
            store_setting_rows_free(rows, n);
            return SETTING_ERR_STORE;
        }
    }
    (void)sqlite3_finalize(stmt);
    *out_rows = rows;
    *out_n = n;
    return SETTING_OK;
}

SettingStatus store_setting_list_live(Store *brain, const char *user_db, SettingLayer layer,
                                      SettingStoredRow **out_rows, size_t *out_n, char *err,
                                      size_t errlen)
{
    sqlite3 *udb = NULL;
    bool absent = false;
    SettingStatus st = SETTING_OK;

    if (out_rows != NULL) {
        *out_rows = NULL;
    }
    if (out_n != NULL) {
        *out_n = 0U;
    }
    if (brain == NULL || brain->db == NULL || out_rows == NULL || out_n == NULL ||
        (layer != SETTING_LAYER_USER && layer != SETTING_LAYER_BRAIN)) {
        set_err(err, errlen, "internal error");
        return SETTING_ERR_STORE;
    }
    if (layer == SETTING_LAYER_BRAIN) {
        return list_live_db(brain->db, true, out_rows, out_n, err, errlen);
    }
    if (open_user_existing(user_db, &udb, &absent, err, errlen) != 0) {
        return SETTING_ERR_STORE;
    }
    if (absent) {
        return SETTING_OK;
    }
    st = list_live_db(udb, false, out_rows, out_n, err, errlen);
    (void)sqlite3_close(udb);
    return st;
}

void store_setting_export_free(SettingExportRow *rows, size_t n)
{
    size_t i = 0;

    if (rows == NULL) {
        return;
    }
    for (i = 0; i < n; i++) {
        free(rows[i].key);
        free(rows[i].value);
        free(rows[i].updated_by);
        free(rows[i].updated_at);
        free(rows[i].device_id);
        free(rows[i].version_vector);
        free(rows[i].deleted_at);
    }
    free(rows);
}

/* Column 6 (deleted_at) may be NULL. Every other column is NOT NULL, so a NULL
   there is SQLite out of memory. */
static int export_row_fill(sqlite3_stmt *stmt, SettingLayer layer, SettingExportRow *row)
{
    char **slots[] = {&row->key,       &row->value,          &row->updated_by, &row->updated_at,
                      &row->device_id, &row->version_vector, &row->deleted_at};
    size_t i = 0;

    memset(row, 0, sizeof(*row));
    row->layer = layer;
    for (i = 0; i < sizeof(slots) / sizeof(slots[0]); i++) {
        const char *text = (const char *)sqlite3_column_text(stmt, (int)i);

        if (text == NULL && i + 1U == sizeof(slots) / sizeof(slots[0])) {
            continue;
        }
        *slots[i] = dup_str(text);
        if (*slots[i] == NULL) {
            return -1;
        }
    }
    return 0;
}

static SettingStatus export_layer(sqlite3 *db, SettingLayer layer, SettingExportRow **rows,
                                  size_t *n, size_t *cap, char *err, size_t errlen)
{
    /* json() checks and compacts a value; the subquery sorts the vector's keys. */
    static const char brain_sql[] =
        "SELECT key, json(value), json(updated_by), updated_at, device_id, "
        "(SELECT json_group_object(v.key, v.value) FROM (SELECT key, value FROM "
        "json_each(settings.version_vector) ORDER BY key COLLATE BINARY) AS v), deleted_at "
        "FROM settings ORDER BY key COLLATE BINARY;";
    static const char user_sql[] = "SELECT key, json(value), json(updated_by), updated_at, '', "
                                   "'{}', NULL FROM settings ORDER BY key COLLATE BINARY;";
    sqlite3_stmt *stmt = NULL;
    int rc = SQLITE_OK;

    if (sqlite3_prepare_v2(db, layer == SETTING_LAYER_BRAIN ? brain_sql : user_sql, -1, &stmt,
                           NULL) != SQLITE_OK) {
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        return SETTING_ERR_STORE;
    }
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (*n == *cap) {
            size_t next = (*cap == 0U) ? (size_t)GROW_MIN_CAP : (*cap * 2U);
            SettingExportRow *grown = (SettingExportRow *)realloc(*rows, next * sizeof(*grown));

            if (grown == NULL) {
                break;
            }
            *rows = grown;
            *cap = next;
        }
        if (export_row_fill(stmt, layer, &(*rows)[*n]) != 0) {
            *n += 1U; /* the caller frees the partial row */
            break;
        }
        *n += 1U;
    }
    if (rc == SQLITE_ROW) {
        set_err(err, errlen, "out of memory");
        (void)sqlite3_finalize(stmt);
        return SETTING_ERR_STORE;
    }
    if (rc != SQLITE_DONE) {
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        (void)sqlite3_finalize(stmt);
        return SETTING_ERR_STORE;
    }
    (void)sqlite3_finalize(stmt);
    return SETTING_OK;
}

/* Key, then brain before user (ST-8.2 sorts by key, then scope). */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) -- qsort passes the two slots
static int cmp_export_row(const void *left, const void *right)
{
    const SettingExportRow *a = (const SettingExportRow *)left;
    const SettingExportRow *b = (const SettingExportRow *)right;
    int cmp = strcmp(a->key, b->key);

    if (cmp != 0) {
        return cmp;
    }
    return (int)b->layer - (int)a->layer;
}

SettingStatus store_setting_export(Store *brain, const char *user_db, SettingLayer layer,
                                   SettingExportRow **out_rows, size_t *out_n, char *err,
                                   size_t errlen)
{
    SettingExportRow *rows = NULL;
    size_t n = 0;
    size_t cap = 0;
    SettingStatus st = SETTING_OK;

    if (out_rows != NULL) {
        *out_rows = NULL;
    }
    if (out_n != NULL) {
        *out_n = 0U;
    }
    if (brain == NULL || brain->db == NULL || out_rows == NULL || out_n == NULL) {
        set_err(err, errlen, "internal error");
        return SETTING_ERR_STORE;
    }
    if (layer != SETTING_LAYER_USER) {
        st = export_layer(brain->db, SETTING_LAYER_BRAIN, &rows, &n, &cap, err, errlen);
    }
    if (st == SETTING_OK && layer != SETTING_LAYER_BRAIN) {
        sqlite3 *udb = NULL;
        bool absent = false;

        if (open_user_existing(user_db, &udb, &absent, err, errlen) != 0) {
            st = SETTING_ERR_STORE;
        } else if (!absent) {
            st = export_layer(udb, SETTING_LAYER_USER, &rows, &n, &cap, err, errlen);
            (void)sqlite3_close(udb);
        }
    }
    if (st != SETTING_OK) {
        store_setting_export_free(rows, n);
        return st;
    }
    if (n > 1U) {
        qsort(rows, n, sizeof(*rows), cmp_export_row);
    }
    *out_rows = rows;
    *out_n = n;
    return SETTING_OK;
}

/* E12.7 effective list as a JSON array, or *out NULL when there is nothing to
   import (no table, no live rows, or every prefix failed fold). */
/* *has: the source has a bucket_prefixes table with at least one row. */
static StoreStatus e12_source_has_rows(sqlite3 *src, bool *has, StoreError *serr)
{
    int tables = 0;
    int rows = 0;

    *has = false;
    if (select_int(src,
                   "SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND "
                   "name='bucket_prefixes';",
                   NULL, &tables, NULL, 0U, serr) != 0) {
        return STORE_ERR_SQLITE;
    }
    if (tables == 0) {
        return STORE_OK;
    }
    if (select_int(src, "SELECT COUNT(*) FROM bucket_prefixes;", NULL, &rows, NULL, 0U, serr) !=
        0) {
        return STORE_ERR_SQLITE;
    }
    if (rows > 0) {
        *has = true;
    }
    return STORE_OK;
}

/* Append one source prefix to the memstream list unless it fails fold or is
   already there. -1 out of memory. */
static int e12_append_prefix(FILE *fp, char **json, const char *prefix, size_t *nvalid)
{
    char folded[REMEMBER_BUCKET_PREFIX_BUF];
    char quoted[QUOTED_PREFIX_BUF];

    if (prefix == NULL || bucket_prefix_fold(prefix, folded, sizeof(folded)) != NORM_OK) {
        return 0; /* invalid shapes stay out of the imported list */
    }
    (void)snprintf(quoted, sizeof(quoted), "\"%s\"", folded);
    if (fflush(fp) != 0) {
        return -1;
    }
    if (*json != NULL && strstr(*json, quoted) != NULL) {
        return 0;
    }
    if (fprintf(fp, "%s%s", *nvalid > 0U ? "," : "", quoted) < 0) {
        return -1;
    }
    (*nvalid)++;
    return 0;
}

static StoreStatus e12_effective_json(sqlite3 *src, char **out, StoreError *serr)
{
    sqlite3_stmt *sel = NULL;
    FILE *fp = NULL;
    char *json = NULL;
    size_t len = 0U;
    size_t nvalid = 0U;
    bool has = false;
    int rc = 0;
    StoreStatus st = e12_source_has_rows(src, &has, serr);

    *out = NULL;
    if (st != STORE_OK || !has) {
        return st;
    }
    fp = open_memstream(&json, &len);
    if (fp == NULL) {
        return STORE_ERR_OOM;
    }
    if (fputc('[', fp) == EOF) {
        (void)fclose(fp);
        free(json);
        return STORE_ERR_OOM;
    }
    if (sqlite3_prepare_v2(src, k_e12_effective_sql, -1, &sel, NULL) != SQLITE_OK) {
        capture_source_error(src, serr);
        (void)fclose(fp);
        free(json);
        return STORE_ERR_SQLITE;
    }
    while ((rc = sqlite3_step(sel)) == SQLITE_ROW) {
        if (e12_append_prefix(fp, &json, (const char *)sqlite3_column_text(sel, 0), &nvalid) != 0) {
            (void)sqlite3_finalize(sel);
            (void)fclose(fp);
            free(json);
            return STORE_ERR_OOM;
        }
    }
    (void)sqlite3_finalize(sel);
    if (rc != SQLITE_DONE) {
        capture_source_error(src, serr);
        (void)fclose(fp);
        free(json);
        return STORE_ERR_SQLITE;
    }
    if (fputc(']', fp) == EOF || fclose(fp) != 0) {
        free(json);
        return STORE_ERR_OOM;
    }
    fp = NULL;
    if (nvalid == 0U) {
        free(json);
        return STORE_OK;
    }
    *out = json;
    return STORE_OK;
}

static StoreStatus import_e12_prefixes(Store *dst, sqlite3 *src, const char *now)
{
    char *json = NULL;
    char device_vv[VV_JSON_BUFLEN];
    int existing = 0;
    StoreStatus st = STORE_OK;

    st = e12_effective_json(src, &json, &dst->last);
    if (st != STORE_OK || json == NULL) {
        free(json);
        return st;
    }
    /* No add-wins: an existing destination row (live or tombstone) keeps itself. */
    if (select_int(dst->db, "SELECT COUNT(*) FROM settings WHERE key = ?1;", k_prefixes_key,
                   &existing, NULL, 0U, &dst->last) != 0) {
        free(json);
        return STORE_ERR_SQLITE;
    }
    if (existing > 0) {
        free(json);
        return STORE_OK;
    }
    /* The plan 19 migration actor; the row is new, so its history has no old value. */
    (void)snprintf(device_vv, sizeof(device_vv), "{\"%s\":1}", dst->device_id);
    {
        const char *binds[] = {k_prefixes_key, json, k_human_actor, now, dst->device_id, device_vv};
        char err_unused[1];

        if (exec_sql(dst->db, "UPDATE brain_meta SET change_seq = change_seq + 1;", err_unused, 0U,
                     &dst->last) != 0 ||
            exec_bound(dst->db,
                       "INSERT INTO settings (key, value, updated_by, updated_at, device_id, "
                       "version_vector, deleted_at, change_seq) VALUES (?1, ?2, ?3, ?4, ?5, ?6, "
                       "NULL, (SELECT change_seq FROM brain_meta));",
                       binds, sizeof binds / sizeof binds[0], err_unused, 0U, &dst->last) != 0 ||
            insert_setting_history(dst->db, k_prefixes_key, NULL, json, k_human_actor, now,
                                   err_unused, 0U, &dst->last) != 0 ||
            trim_setting_history(dst->db, k_prefixes_key, err_unused, 0U, &dst->last) != 0) {
            st = STORE_ERR_SQLITE;
        }
    }
    free(json);
    return st;
}

/* The v6 remember.buckets.prefixes row as a one-row settings document, so it
   takes the settings import path: ST-8.4 checks every field of a hostile source
   row, ST-8.6 merges, ST-8.7 keeps the source actor. A member that is not JSON
   stays a JSON string, which that check refuses. */
static StoreStatus import_v6_prefixes(Store *dst, sqlite3 *src, StoreImportResult *out)
{
    static const char sql[] =
        "SELECT json_object('format', 'remember-settings-export', 'version', 1, 'settings', "
        "json_array(json_object('key', key, 'scope', 'brain', "
        "'value', CASE WHEN json_valid(value) THEN json(value) ELSE value END, "
        "'updated_by', CASE WHEN json_valid(updated_by) THEN json(updated_by) ELSE updated_by END, "
        "'updated_at', updated_at, 'device_id', device_id, "
        "'version_vector', CASE WHEN json_valid(version_vector) THEN json(version_vector) "
        "ELSE version_vector END, 'deleted_at', deleted_at))) "
        "FROM settings WHERE key = ?1;";
    sqlite3_stmt *sel = NULL;
    StoreStatus st = STORE_OK;
    int rc = 0;

    if (sqlite3_prepare_v2(src, sql, -1, &sel, NULL) != SQLITE_OK) {
        /* a v6 file without a settings table is absent, not an error */
        return STORE_OK;
    }
    (void)sqlite3_bind_text(sel, 1, k_prefixes_key, -1, SQLITE_STATIC);
    rc = sqlite3_step(sel);
    if (rc == SQLITE_ROW) {
        char *doc = column_dup(sel, 0);

        st = (doc != NULL) ? import_settings_doc(dst, doc, strlen(doc), out) : STORE_ERR_OOM;
        free(doc);
    } else if (rc != SQLITE_DONE) {
        capture_source_error(src, &dst->last);
        st = STORE_ERR_SQLITE;
    }
    (void)sqlite3_finalize(sel);
    return st;
}

static StoreStatus import_db_prefixes(Store *dst, sqlite3 *src, int version, const char *now,
                                      StoreImportResult *out)
{
    if (version >= IMPORT_SOURCE_V6) {
        return import_v6_prefixes(dst, src, out);
    }
    return import_e12_prefixes(dst, src, now);
}

/* ---- settings import (007 ST-8.4 through ST-8.7) ---------------------------- */

enum { IMPORT_MEMBERS = 8, IMPORT_BRAIN_BINDS = 7, IMPORT_PREPARE_ERR = 512 };

/* ST-8.2 member order. bad_field reports the first bad one in this order. */
typedef enum {
    IM_KEY = 0,
    IM_SCOPE,
    IM_VALUE,
    IM_BY,
    IM_AT,
    IM_DEVICE,
    IM_VECTOR,
    IM_DELETED
} ImportMember;

/* One settings element as the file has it. Per member: json_type (NULL when
   absent), the SQL value (a string unescaped), and the JSON text. */
typedef struct {
    char *type[IMPORT_MEMBERS];
    char *text[IMPORT_MEMBERS];
    char *json[IMPORT_MEMBERS];
    bool nul[IMPORT_MEMBERS]; /* the text holds a NUL, so it is not that string */
    bool object;
    /* NOLINTNEXTLINE(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers) */
    char pad_[7]; /* explicit tail padding (kept -Wpadded-clean) */
} ImportIn;

/* The target row, when there is one. A user row has device "", vector "{}". */
typedef struct {
    char *value;
    char *by;
    char *at;
    char *device;
    char *vector;
    char *deleted;
    bool found;
    /* NOLINTNEXTLINE(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers) */
    char pad_[7]; /* explicit tail padding (kept -Wpadded-clean) */
} ImportLocal;

typedef struct {
    Store *brain;
    const char *user_db;
    sqlite3 *udb;
    char *err;
    size_t errlen;
    SettingLayer only;
    bool dry_run;
    bool udb_tried;
    char pad_[2];
} ImportCtx;

#define IMPORT_MEMBER_SQL(name)                                                                    \
    ", CASE WHEN e.type = 'object' THEN json_type(e.value, '$." name "') END"                      \
    ", CASE WHEN e.type = 'object' THEN json_extract(e.value, '$." name "') END"                   \
    ", CASE WHEN e.type = 'object' THEN json_quote(json_extract(e.value, '$." name "')) END"

static const char k_import_rows_sql[] =
    "SELECT e.type" IMPORT_MEMBER_SQL("key") IMPORT_MEMBER_SQL("scope") IMPORT_MEMBER_SQL("value")
        IMPORT_MEMBER_SQL("updated_by") IMPORT_MEMBER_SQL("updated_at")
            IMPORT_MEMBER_SQL("device_id") IMPORT_MEMBER_SQL("version_vector")
                IMPORT_MEMBER_SQL("deleted_at") " FROM json_each(?1, '$.settings') AS e "
                                                "ORDER BY e.key;";

#undef IMPORT_MEMBER_SQL

/* 1 a settings document, 2 a later version, 0 anything else (ST-8.4). CASE
   evaluates one branch, so json_valid guards every json_type. */
static const char k_import_doc_sql[] =
    "SELECT CASE WHEN json_valid(?1) IS NOT 1 THEN 0 WHEN json_type(?1) != 'object' THEN 0 "
    "WHEN json_type(?1, '$.format') IS NOT 'text' THEN 0 "
    "WHEN json_extract(?1, '$.format') != 'remember-settings-export' THEN 0 "
    "WHEN json_type(?1, '$.version') IS NOT 'integer' THEN 0 "
    "WHEN json_extract(?1, '$.version') < 1 THEN 0 "
    "WHEN json_extract(?1, '$.version') > 1 THEN 2 "
    "WHEN json_type(?1, '$.settings') IS NOT 'array' THEN 0 ELSE 1 END, "
    "CASE WHEN json_valid(?1) IS NOT 1 THEN 0 WHEN json_type(?1) != 'object' THEN 0 "
    "WHEN json_type(?1, '$.version') IS NOT 'integer' THEN 0 "
    "ELSE json_extract(?1, '$.version') END;";

static void import_in_free(ImportIn *rows, size_t n)
{
    size_t i = 0;

    if (rows == NULL) {
        return;
    }
    while (i < n) {
        size_t m = 0;

        while (m < (size_t)IMPORT_MEMBERS) {
            free(rows[i].type[m]);
            free(rows[i].text[m]);
            free(rows[i].json[m]);
            m++;
        }
        i++;
    }
    free(rows);
}

static void import_local_free(ImportLocal *loc)
{
    free(loc->value);
    free(loc->by);
    free(loc->at);
    free(loc->device);
    free(loc->vector);
    free(loc->deleted);
    memset(loc, 0, sizeof(*loc));
}

void store_setting_import_free(SettingImportReport *r)
{
    size_t i = 0;

    if (r == NULL) {
        return;
    }
    for (i = 0; i < r->nrows; i++) {
        /* NOLINTNEXTLINE(clang-analyzer-security.ArrayBound): nrows <= the calloc count */
        free(r->rows[i].key);
        free(r->rows[i].value);
    }
    free(r->rows);
    r->rows = NULL;
    r->nrows = 0U;
}

/* SQL NULL stays NULL. -1 is out of memory. */
static int import_col(sqlite3_stmt *stmt, int col, char **out, bool *nul)
{
    const char *text = NULL;

    *out = NULL;
    if (sqlite3_column_type(stmt, col) == SQLITE_NULL) {
        return 0;
    }
    text = (const char *)sqlite3_column_text(stmt, col);
    if (text == NULL) {
        return -1;
    }
    if ((size_t)sqlite3_column_bytes(stmt, col) != strlen(text)) {
        *nul = true;
    }
    *out = dup_str(text);
    return *out == NULL ? -1 : 0;
}

static int import_in_fill(sqlite3_stmt *stmt, ImportIn *in)
{
    const char *type = (const char *)sqlite3_column_text(stmt, 0);
    int m = 0;

    memset(in, 0, sizeof(*in));
    if (type == NULL) {
        return -1;
    }
    in->object = strcmp(type, "object") == 0;
    for (m = 0; m < IMPORT_MEMBERS; m++) {
        int col = 1 + (m * 3);

        if (import_col(stmt, col, &in->type[m], &in->nul[m]) != 0 ||
            import_col(stmt, col + 1, &in->text[m], &in->nul[m]) != 0 ||
            import_col(stmt, col + 2, &in->json[m], &in->nul[m]) != 0) {
            return -1;
        }
    }
    return 0;
}

static bool import_bind_doc(sqlite3_stmt *stmt, const char *doc, size_t len)
{
    if (len > (size_t)INT_MAX) {
        return false;
    }
    return sqlite3_bind_text(stmt, 1, doc, (int)len, SQLITE_STATIC) == SQLITE_OK;
}

static SettingStatus import_check_doc(sqlite3 *db, const char *doc, size_t len,
                                      SettingImportReport *out, char *err, size_t errlen)
{
    sqlite3_stmt *stmt = NULL;
    int kind = 0;

    if (sqlite3_prepare_v2(db, k_import_doc_sql, -1, &stmt, NULL) != SQLITE_OK) {
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        return SETTING_ERR_STORE;
    }
    if (import_bind_doc(stmt, doc, len)) {
        if (sqlite3_step(stmt) != SQLITE_ROW) {
            set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
            (void)sqlite3_finalize(stmt);
            return SETTING_ERR_STORE;
        }
        kind = sqlite3_column_int(stmt, 0);
        out->version = sqlite3_column_int64(stmt, 1);
    }
    (void)sqlite3_finalize(stmt);
    if (kind == 1) {
        return SETTING_OK;
    }
    out->doc_error = (kind == 2) ? SETTING_DOC_VERSION : SETTING_DOC_NOT_SETTINGS;
    return SETTING_ERR_DOCUMENT;
}

static SettingStatus import_read_rows(sqlite3 *db, const char *doc, size_t len, ImportIn **out,
                                      size_t *out_n, char *err, size_t errlen)
{
    sqlite3_stmt *stmt = NULL;
    ImportIn *rows = NULL;
    size_t n = 0;
    size_t cap = 0;
    int rc = SQLITE_OK;

    *out = NULL;
    *out_n = 0U;
    if (sqlite3_prepare_v2(db, k_import_rows_sql, -1, &stmt, NULL) != SQLITE_OK) {
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        return SETTING_ERR_STORE;
    }
    (void)import_bind_doc(stmt, doc, len); /* import_check_doc already bound it */
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (n == cap) {
            size_t next = (cap == 0U) ? (size_t)GROW_MIN_CAP : (cap * 2U);
            ImportIn *grown = (ImportIn *)realloc(rows, next * sizeof(*grown));

            if (grown == NULL) {
                break;
            }
            rows = grown;
            cap = next;
        }
        n += 1U; /* a partly filled row is freed with the rest */
        if (import_in_fill(stmt, &rows[n - 1U]) != 0) {
            break;
        }
    }
    if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
    } else if (rc == SQLITE_ROW) {
        set_err(err, errlen, "out of memory");
    }
    (void)sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        import_in_free(rows, n);
        return SETTING_ERR_STORE;
    }
    *out = rows;
    *out_n = n;
    return SETTING_OK;
}

static bool member_is(const ImportIn *in, ImportMember m, const char *type)
{
    if (in->type[m] == NULL || in->nul[m]) {
        return false;
    }
    return strcmp(in->type[m], type) == 0;
}

static bool member_null(const ImportIn *in, ImportMember m)
{
    if (in->type[m] == NULL) {
        return true;
    }
    return strcmp(in->type[m], "null") == 0;
}

static SettingLayer import_scope(const ImportIn *in)
{
    if (!member_is(in, IM_SCOPE, "text")) {
        return SETTING_LAYER_AUTO;
    }
    if (strcmp(in->text[IM_SCOPE], "brain") == 0) {
        return SETTING_LAYER_BRAIN;
    }
    if (strcmp(in->text[IM_SCOPE], "user") == 0) {
        return SETTING_LAYER_USER;
    }
    return SETTING_LAYER_AUTO;
}

/* One run writes one database, so no import leaves one side written
   (decision:plan20-import-one-file-per-run). */
static bool import_mixes_scopes(const ImportIn *ins, size_t n)
{
    bool user = false;
    bool brain = false;
    size_t i = 0;

    for (i = 0; i < n; i++) {
        SettingLayer scope = import_scope(&ins[i]);

        if (scope == SETTING_LAYER_USER) {
            user = true;
        }
        if (scope == SETTING_LAYER_BRAIN) {
            brain = true;
        }
    }
    if (user && brain) {
        return true;
    }
    return false;
}

static void free_items(char **items, size_t n)
{
    size_t i = 0;

    for (i = 0; i < n; i++) {
        free(items[i]);
    }
    free((void *)items);
}

/* 0 every element is a string, 1 one is not, -1 a store failure. */
static int import_list_items(sqlite3 *db, const char *array, char ***out, size_t *out_n, char *err,
                             size_t errlen)
{
    sqlite3_stmt *stmt = NULL;
    char **items = NULL;
    size_t n = 0;
    size_t cap = 0;
    int rc = SQLITE_OK;
    int verdict = 0;

    *out = NULL;
    *out_n = 0U;
    if (sqlite3_prepare_v2(db, "SELECT type, value FROM json_each(?1) ORDER BY key;", -1, &stmt,
                           NULL) != SQLITE_OK) {
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        return -1;
    }
    (void)sqlite3_bind_text(stmt, 1, array, -1, SQLITE_STATIC);
    while (verdict == 0 && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        const char *type = (const char *)sqlite3_column_text(stmt, 0);
        char *item = NULL;
        bool nul = false;

        if (type == NULL || strcmp(type, "text") != 0) {
            verdict = 1;
            break;
        }
        if (import_col(stmt, 1, &item, &nul) != 0 || item == NULL) {
            verdict = -1;
            break;
        }
        if (nul) {
            free(item);
            verdict = 1;
            break;
        }
        if (n == cap) {
            size_t next = (cap == 0U) ? (size_t)GROW_MIN_CAP : (cap * 2U);
            char **grown = (char **)realloc((void *)items, next * sizeof(*grown));

            if (grown == NULL) {
                free(item);
                verdict = -1;
                break;
            }
            items = grown;
            cap = next;
        }
        items[n++] = item;
    }
    if (verdict == 0 && rc != SQLITE_DONE) {
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        verdict = -1;
    } else if (verdict < 0 && rc == SQLITE_ROW) {
        set_err(err, errlen, "out of memory");
    }
    (void)sqlite3_finalize(stmt);
    if (verdict != 0) {
        free_items(items, n);
        return verdict;
    }
    *out = items;
    *out_n = n;
    return 0;
}

/* The canonical stored value, as settings set would write it. 0 valid, 1 not
   (invalid_value, including over 16 KiB), -1 a store failure. */
static int import_value(const Store *brain, const SettingSpec *spec, SettingLayer layer,
                        const ImportIn *in, char *json, size_t cap, char *err, size_t errlen)
{
    const SettingsRegistry *reg = store_settings_registry(brain);
    char perr[IMPORT_PREPARE_ERR];
    SettingLayer chosen = SETTING_LAYER_AUTO;
    SettingStatus st = SETTING_OK;

    if (spec->type == SETTING_STRING_LIST || spec->type == SETTING_TEXT_LIST) {
        char **items = NULL;
        size_t n = 0;
        int rc = 0;

        if (!member_is(in, IM_VALUE, "array")) {
            return 1;
        }
        rc = import_list_items(brain->db, in->json[IM_VALUE], &items, &n, err, errlen);
        if (rc != 0) {
            return rc;
        }
        st = setting_prepare(reg, spec->key, (const char *const *)items, n, layer, json, cap, NULL,
                             &chosen, perr, sizeof(perr));
        free_items(items, n);
    } else {
        const char *one[1];

        if (spec->type == SETTING_BOOLEAN) {
            /* SQLite reads a JSON true as the number 1, so the member's JSON type is the value. */
            if (!member_is(in, IM_VALUE, "true") && !member_is(in, IM_VALUE, "false")) {
                return 1;
            }
            one[0] = in->type[IM_VALUE];
        } else {
            if (!member_is(in, IM_VALUE, spec->type == SETTING_INTEGER ? "integer" : "text")) {
                return 1;
            }
            one[0] = in->text[IM_VALUE];
        }
        st = setting_prepare(reg, spec->key, one, 1U, layer, json, cap, NULL, &chosen, perr,
                             sizeof(perr));
    }
    return st == SETTING_OK ? 0 : 1;
}

/* decision:plan20-import-bad-field. A user row stores no device or vector. */
static const char *import_bad_field(const ImportIn *in, SettingLayer layer)
{
    if (!member_is(in, IM_BY, "object") || !actor_json_is_canonical(in->json[IM_BY])) {
        return "updated_by";
    }
    if (!member_is(in, IM_AT, "text") || !utc_stamp_is_canonical(in->text[IM_AT])) {
        return "updated_at";
    }
    if (layer == SETTING_LAYER_USER) {
        if (member_null(in, IM_DELETED)) {
            return NULL;
        }
        return "deleted_at";
    }
    if (!member_is(in, IM_DEVICE, "text") || !uuid_v7_is_canonical(in->text[IM_DEVICE])) {
        return "device_id";
    }
    /* A vector the merge buffer can't hold is a bad row, not a failed import (A4). */
    if (!member_is(in, IM_VECTOR, "object") || !vv_json_is_canonical(in->json[IM_VECTOR]) ||
        strlen(in->json[IM_VECTOR]) >= (size_t)VV_OUT_MAX) {
        return "version_vector";
    }
    if (!member_null(in, IM_DELETED) &&
        (!member_is(in, IM_DELETED, "text") || !utc_stamp_is_canonical(in->text[IM_DELETED]))) {
        return "deleted_at";
    }
    return NULL;
}

/* ST-8.4 and ST-8.5, in ST-8.2 member order. -1 is a store failure. */
static int import_validate(const ImportCtx *ctx, const ImportIn *in, const SettingSpec **spec,
                           char *json, SettingImportRow *row)
{
    int rc = 0;

    if (!in->object || !member_is(in, IM_KEY, "text")) {
        row->reason = SETTING_SKIP_BAD_SHAPE;
        return 0;
    }
    *spec = setting_by_key(store_settings_registry(ctx->brain), in->text[IM_KEY]);
    if (*spec == NULL) {
        char plugin[SETTING_KEY_MAX + 1];

        row->reason = SETTING_SKIP_UNKNOWN_KEY;
        if (setting_plugin_missing(store_settings_registry(ctx->brain), in->text[IM_KEY], plugin,
                                   sizeof(plugin))) {
            row->reason = SETTING_SKIP_PLUGIN_NOT_INSTALLED;
        }
        return 0;
    }
    if (row->scope == SETTING_LAYER_AUTO) {
        row->reason = SETTING_SKIP_BAD_FIELD;
        row->field = "scope";
        return 0;
    }
    if (ctx->only != SETTING_LAYER_AUTO && row->scope != ctx->only) {
        row->reason = SETTING_SKIP_OTHER_SCOPE;
        return 0;
    }
    if ((row->scope == SETTING_LAYER_USER && !(*spec)->allow_user) ||
        (row->scope == SETTING_LAYER_BRAIN && !(*spec)->allow_brain)) {
        row->reason = SETTING_SKIP_LAYER_NOT_ALLOWED;
        return 0;
    }
    rc = import_value(ctx->brain, *spec, row->scope, in, json, SETTING_VALUE_CAP, ctx->err,
                      ctx->errlen);
    if (rc != 0) {
        row->reason = SETTING_SKIP_INVALID_VALUE;
        return rc < 0 ? -1 : 0;
    }
    row->field = import_bad_field(in, row->scope);
    if (row->field != NULL) {
        row->reason = SETTING_SKIP_BAD_FIELD;
    }
    return 0;
}

/* user.db opens on the first user row. A dry run does not create it: a missing
   file has no rows. */
static int import_user_db(ImportCtx *ctx)
{
    bool absent = false;

    if (ctx->udb_tried) {
        return 0;
    }
    ctx->udb_tried = true;
    if (ctx->dry_run) {
        if (open_user_existing(ctx->user_db, &ctx->udb, &absent, ctx->err, ctx->errlen) != 0) {
            return -1;
        }
        if (absent) {
            return 0;
        }
    } else if (open_user_write(ctx->brain, ctx->user_db, &ctx->udb, ctx->err, ctx->errlen) != 0) {
        return -1;
    }
    if (begin_user_tx(ctx->udb, ctx->err, ctx->errlen) != SETTING_OK) {
        (void)sqlite3_close(ctx->udb);
        ctx->udb = NULL;
        return -1;
    }
    return 0;
}

static int import_load_local(sqlite3 *db, bool brain, const char *key, ImportLocal *loc, char *err,
                             size_t errlen)
{
    static const char brain_sql[] = "SELECT value, updated_by, updated_at, device_id, "
                                    "version_vector, deleted_at FROM settings WHERE key = ?1;";
    static const char user_sql[] =
        "SELECT value, updated_by, updated_at, '', '{}', NULL FROM settings WHERE key = ?1;";
    char **slots[] = {&loc->value, &loc->by, &loc->at, &loc->device, &loc->vector, &loc->deleted};
    const size_t nslots = sizeof(slots) / sizeof(slots[0]);
    const char *sql = user_sql;
    sqlite3_stmt *stmt = NULL;
    bool nul = false;
    int rc = 0;

    memset(loc, 0, sizeof(*loc));
    if (db == NULL) {
        return 0;
    }
    if (brain) {
        sql = brain_sql;
    }
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        return -1;
    }
    (void)sqlite3_bind_text(stmt, 1, key, -1, SQLITE_STATIC);
    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        size_t i = 0;

        loc->found = true;
        for (; i < nslots; i++) {
            /* Only deleted_at, the last slot, may be NULL. Any other NULL is out of memory. */
            if (import_col(stmt, (int)i, slots[i], &nul) != 0 ||
                (*slots[i] == NULL && i + 1U < nslots)) {
                set_err(err, errlen, "out of memory");
                rc = SQLITE_NOMEM;
                break;
            }
        }
    }
    if (rc != SQLITE_ROW && rc != SQLITE_DONE && rc != SQLITE_NOMEM) {
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
    }
    (void)sqlite3_finalize(stmt);
    if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
        import_local_free(loc);
        return -1;
    }
    return 0;
}

static bool same_or_both_null(const char *a, const char *b)
{
    if (a == NULL || b == NULL) {
        return a == b;
    }
    return strcmp(a, b) == 0;
}

static const char *import_deleted(const ImportIn *in)
{
    if (member_null(in, IM_DELETED)) {
        return NULL;
    }
    return in->text[IM_DELETED];
}

/* The file row is the local row: unchanged, nothing to write. */
static int import_same(sqlite3 *db, bool brain, const ImportLocal *loc, const char *json,
                       const ImportIn *in, bool *same, StoreError *serr)
{
    StoreStatus st = STORE_OK;

    *same = false;
    if (strcmp(loc->value, json) != 0 || strcmp(loc->by, in->json[IM_BY]) != 0 ||
        strcmp(loc->at, in->text[IM_AT]) != 0) {
        return 0;
    }
    if (!brain) {
        *same = true;
        return 0;
    }
    if (strcmp(loc->device, in->text[IM_DEVICE]) != 0 ||
        !same_or_both_null(loc->deleted, import_deleted(in))) {
        return 0;
    }
    st = version_vector_guard(db, loc->vector, in->json[IM_VECTOR], serr);
    if (st == STORE_OK) {
        *same = true;
    } else if (st != STORE_ERR_STALE) {
        return -1;
    }
    return 0;
}

/* ST-8.6 with ST-2.7: version vector (brain only), then the later updated_at,
   then the larger device_id (brain only). A tie keeps the local row. */
static int import_file_wins(sqlite3 *db, bool brain, const ImportLocal *loc, const ImportIn *in,
                            bool *wins, StoreError *serr)
{
    int order = 0;
    int cmp = 0;

    if (brain && vv_compare(db, loc->vector, in->json[IM_VECTOR], &order, serr) != STORE_OK) {
        return -1;
    }
    if (order != 0) {
        *wins = order > 0;
        return 0;
    }
    cmp = strcmp(in->text[IM_AT], loc->at);
    if (cmp == 0 && brain) {
        cmp = strcmp(in->text[IM_DEVICE], loc->device);
    }
    *wins = cmp > 0;
    return 0;
}

/* decision:plan20-import-brain-merge: the file row, the pointwise-max vector,
   no local counter bump, and a change_seq bump. */
static int import_write_brain(sqlite3 *db, const char *key, const char *json, const ImportIn *in,
                              const ImportLocal *loc, char *err, size_t errlen, StoreError *serr)
{
    static const char sql[] =
        "INSERT INTO settings (key, value, updated_by, updated_at, device_id, version_vector, "
        "deleted_at, change_seq) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, (SELECT change_seq FROM "
        "brain_meta)) ON CONFLICT(key) DO UPDATE SET value = excluded.value, updated_by = "
        "excluded.updated_by, updated_at = excluded.updated_at, device_id = excluded.device_id, "
        "version_vector = excluded.version_vector, deleted_at = excluded.deleted_at, change_seq = "
        "excluded.change_seq;";
    char vector[VV_OUT_MAX];
    const char *binds[IMPORT_BRAIN_BINDS];
    const char *local_vector = "{}";

    if (loc->found) {
        local_vector = loc->vector;
    }
    if (vv_pairwise_max(db, local_vector, in->json[IM_VECTOR], vector, sizeof(vector), serr) !=
        STORE_OK) {
        set_err(err, errlen, "internal error");
        return -1;
    }
    if (exec_sql(db, "UPDATE brain_meta SET change_seq = change_seq + 1;", err, errlen, serr) !=
        0) {
        return -1;
    }
    binds[0] = key;
    binds[1] = json;
    binds[2] = in->json[IM_BY];
    binds[3] = in->text[IM_AT];
    binds[4] = in->text[IM_DEVICE];
    binds[BIND_VECTOR] = vector;
    binds[IMPORT_BRAIN_BINDS - 1] = import_deleted(in);
    return exec_bound(db, sql, binds, IMPORT_BRAIN_BINDS, err, errlen, serr);
}

/* The row, then one history row with the file actor and stamp (ST-8.7,
   decision:plan20-import-history-at). */
static int import_write(sqlite3 *db, bool brain, const char *key, const char *json,
                        const ImportIn *in, const ImportLocal *loc, char *err, size_t errlen,
                        StoreError *serr)
{
    const char *old_value = NULL;
    const char *new_value = json;

    if (brain) {
        if (import_write_brain(db, key, json, in, loc, err, errlen, serr) != 0) {
            return -1;
        }
        if (import_deleted(in) != NULL) {
            new_value = NULL;
        }
    } else if (write_user_row(db, loc->found, key, json, in->json[IM_BY], in->text[IM_AT], false,
                              err, errlen) != 0) {
        return -1;
    }
    if (loc->found && loc->deleted == NULL) {
        old_value = loc->value;
    }
    if (insert_setting_history(db, key, old_value, new_value, in->json[IM_BY], in->text[IM_AT], err,
                               errlen, serr) != 0) {
        return -1;
    }
    return trim_setting_history(db, key, err, errlen, serr);
}

static SettingStatus import_merge(ImportCtx *ctx, const SettingSpec *spec, const ImportIn *in,
                                  const char *json, SettingImportRow *row)
{
    bool brain = row->scope == SETTING_LAYER_BRAIN;
    StoreError *serr = &ctx->brain->last;
    sqlite3 *db = ctx->brain->db;
    ImportLocal loc;
    bool same = false;
    bool wins = true;
    bool hit = false;

    if (!brain) {
        if (import_user_db(ctx) != 0) {
            return SETTING_ERR_STORE;
        }
        db = ctx->udb;
    }
    if (import_load_local(db, brain, spec->key, &loc, ctx->err, ctx->errlen) != 0) {
        return SETTING_ERR_STORE;
    }
    if (loc.found && (import_same(db, brain, &loc, json, in, &same, serr) != 0 ||
                      (!same && import_file_wins(db, brain, &loc, in, &wins, serr) != 0))) {
        set_err(ctx->err, ctx->errlen, "internal error");
        import_local_free(&loc);
        return SETTING_ERR_STORE;
    }
    if (same || !wins) {
        row->result = SETTING_IMPORT_KEPT_LOCAL;
        if (same) {
            row->result = SETTING_IMPORT_UNCHANGED;
        }
        import_local_free(&loc);
        return SETTING_OK;
    }
    if (db != NULL && row_quota_hit(db, loc.found, &hit, ctx->err, ctx->errlen, serr) != 0) {
        import_local_free(&loc);
        return SETTING_ERR_STORE;
    }
    if (hit) {
        import_local_free(&loc);
        return SETTING_ERR_QUOTA; /* decision:plan20-import-quota: nothing is written */
    }
    if (db != NULL &&
        import_write(db, brain, spec->key, json, in, &loc, ctx->err, ctx->errlen, serr) != 0) {
        import_local_free(&loc);
        return SETTING_ERR_STORE;
    }
    import_local_free(&loc);
    row->result = SETTING_IMPORT_WRITTEN;
    if (brain && import_deleted(in) != NULL) {
        row->tombstone = true;
    }
    return SETTING_OK;
}

static char *dup_or_null(const char *text, bool nul, bool *oom)
{
    char *copy = NULL;

    if (text == NULL || nul) {
        return NULL;
    }
    copy = dup_str(text);
    if (copy == NULL) {
        *oom = true;
    }
    return copy;
}

static SettingStatus import_one(ImportCtx *ctx, const ImportIn *in, size_t position,
                                SettingImportRow *row)
{
    const SettingSpec *spec = NULL;
    char json[SETTING_VALUE_CAP];
    bool oom = false;

    memset(row, 0, sizeof(*row));
    row->position = position;
    row->scope = import_scope(in);
    row->result = SETTING_IMPORT_SKIPPED;
    if (member_is(in, IM_KEY, "text")) {
        row->key = dup_or_null(in->text[IM_KEY], false, &oom);
    }
    row->value = dup_or_null(in->text[IM_VALUE], in->nul[IM_VALUE], &oom);
    if (oom) {
        set_err(ctx->err, ctx->errlen, "out of memory");
        return SETTING_ERR_STORE;
    }
    if (import_validate(ctx, in, &spec, json, row) != 0) {
        return SETTING_ERR_STORE;
    }
    if (row->reason != SETTING_SKIP_NONE) {
        return SETTING_OK;
    }
    return import_merge(ctx, spec, in, json, row);
}

/* Commit both databases, or roll both back (a dry run, a refusal, a failure). */
static SettingStatus import_finish(ImportCtx *ctx, SettingStatus st)
{
    StoreError *serr = &ctx->brain->last;

    if (st == SETTING_OK && !ctx->dry_run) {
        if (exec_sql(ctx->brain->db, "COMMIT;", ctx->err, ctx->errlen, serr) != 0 ||
            (ctx->udb != NULL && exec_sql(ctx->udb, "COMMIT;", ctx->err, ctx->errlen, NULL) != 0)) {
            st = SETTING_ERR_STORE;
        }
    }
    rollback_quiet(ctx->brain->db);
    if (ctx->udb != NULL) {
        rollback_quiet(ctx->udb);
        (void)sqlite3_close(ctx->udb);
        ctx->udb = NULL;
    }
    return st;
}

static void import_count(SettingImportReport *out)
{
    size_t i = 0;

    for (i = 0; i < out->nrows; i++) {
        /* NOLINTNEXTLINE(clang-analyzer-security.ArrayBound): nrows <= the calloc count */
        if (out->rows[i].result == SETTING_IMPORT_WRITTEN) {
            out->written++;
        } else if (out->rows[i].result == SETTING_IMPORT_SKIPPED) {
            out->skipped++;
        } else {
            out->unchanged++; /* kept_local counts as unchanged (ST-7.11b) */
        }
    }
}

static SettingStatus setting_import_run(Store *brain, const char *user_db, const char *doc,
                                        size_t len, SettingLayer only, bool dry_run, bool own_txn,
                                        SettingImportReport *out, char *err, size_t errlen)
{
    ImportCtx ctx;
    ImportIn *ins = NULL;
    size_t n = 0;
    size_t i = 0;
    SettingStatus st = SETTING_OK;

    if (out != NULL) {
        memset(out, 0, sizeof(*out));
    }
    if (brain == NULL || brain->db == NULL || doc == NULL || out == NULL) {
        set_err(err, errlen, "internal error");
        return SETTING_ERR_STORE;
    }
    st = import_check_doc(brain->db, doc, len, out, err, errlen);
    if (st != SETTING_OK) {
        return st;
    }
    st = import_read_rows(brain->db, doc, len, &ins, &n, err, errlen);
    if (st != SETTING_OK) {
        return st;
    }
    if (only == SETTING_LAYER_AUTO && import_mixes_scopes(ins, n)) {
        import_in_free(ins, n);
        out->doc_error = SETTING_DOC_MIXED_SCOPES;
        return SETTING_ERR_DOCUMENT;
    }
    out->rows = (SettingImportRow *)calloc(n > 0U ? n : 1U, sizeof(*out->rows));
    if (out->rows == NULL) {
        import_in_free(ins, n);
        set_err(err, errlen, "out of memory");
        return SETTING_ERR_STORE;
    }
    if (own_txn) {
        st = begin_brain_tx(brain, err, errlen);
        if (st != SETTING_OK) {
            import_in_free(ins, n);
            store_setting_import_free(out);
            return st;
        }
    }
    memset(&ctx, 0, sizeof(ctx));
    ctx.brain = brain;
    ctx.user_db = user_db;
    ctx.err = err;
    ctx.errlen = errlen;
    ctx.only = only;
    ctx.dry_run = dry_run;
    for (i = 0; i < n && st == SETTING_OK; i++) {
        out->nrows = i + 1U;
        st = import_one(&ctx, &ins[i], i + 1U, &out->rows[i]);
        if (st == SETTING_ERR_QUOTA) {
            out->quota_layer = out->rows[i].scope;
        }
    }
    if (own_txn) {
        st = import_finish(&ctx, st);
    } else if (ctx.udb != NULL) {
        rollback_quiet(ctx.udb);
        (void)sqlite3_close(ctx.udb);
    }
    import_in_free(ins, n);
    if (st != SETTING_OK) {
        store_setting_import_free(out);
        return st;
    }
    import_count(out);
    return SETTING_OK;
}

SettingStatus store_setting_import(Store *brain, const char *user_db, const char *doc, size_t len,
                                   SettingLayer only, bool dry_run, SettingImportReport *out,
                                   char *err, size_t errlen)
{
    return setting_import_run(brain, user_db, doc, len, only, dry_run, true, out, err, errlen);
}

static SettingStatus store_setting_import_apply(Store *brain, const char *doc, size_t len,
                                                SettingLayer only, SettingImportReport *out,
                                                char *err, size_t errlen)
{
    return setting_import_run(brain, NULL, doc, len, only, false, false, out, err, errlen);
}

/* ---- settings history (stage 9, ST-7.6, ST-7.14) -------------------------- */

static void history_row_free(SettingHistoryRow *row)
{
    free(row->key);
    free(row->old_value);
    free(row->new_value);
    free(row->updated_by);
    free(row->at);
}

void store_setting_history_free(SettingHistoryRow *rows, size_t n)
{
    size_t i = 0;

    if (rows == NULL) {
        return;
    }
    while (i < n) {
        history_row_free(&rows[i]);
        i++;
    }
    free(rows);
}

/* ST-7.6: brain sorts before user on the same changed_at. */
static int history_rank(SettingLayer scope)
{
    if (scope == SETTING_LAYER_BRAIN) {
        return 0;
    }
    return 1;
}

/* Newest at first, then brain before user, then key in byte order, then the
   newer row of one key and stamp. */
static int cmp_history_row(const void *left, const void *right)
{
    const SettingHistoryRow *a = (const SettingHistoryRow *)left;
    const SettingHistoryRow *b = (const SettingHistoryRow *)right;
    int cmp = strcmp(b->at, a->at);

    if (cmp != 0) {
        return cmp;
    }
    cmp = history_rank(a->scope) - history_rank(b->scope);
    if (cmp != 0) {
        return cmp;
    }
    cmp = strcmp(a->key, b->key);
    if (cmp != 0) {
        return cmp;
    }
    if (a->id == b->id) {
        return 0;
    }
    if (a->id > b->id) {
        return -1;
    }
    return 1;
}

/* ?5 is how a row on the cursor's stamp compares: 0 every such row came before
   the cursor (this database sorts first), 1 every one comes after, 2 compare
   key and row id. */
static const char k_history_sql[] =
    "SELECT rowid, key, old_value, new_value, updated_by, at FROM settings_history "
    "WHERE (?1 IS NULL OR key = ?1) AND (?2 IS NULL OR at < ?2 OR (at = ?2 AND (?5 = 1 OR "
    "(?5 = 2 AND (key > ?3 OR (key = ?3 AND rowid < ?4)))))) "
    "ORDER BY at DESC, key COLLATE BINARY, rowid DESC LIMIT ?6;";

static int history_tie_mode(const SettingHistoryQuery *q, SettingLayer scope)
{
    int mine = history_rank(scope);
    int theirs = history_rank(q->after_scope);

    if (mine < theirs) {
        return 0;
    }
    if (mine > theirs) {
        return 1;
    }
    return 2;
}

static int history_bind(sqlite3_stmt *stmt, const SettingHistoryQuery *q, SettingLayer scope)
{
    if (q->want > (size_t)INT_MAX) {
        return -1;
    }
    /* NOLINTBEGIN(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers) */
    if (sqlite3_bind_text(stmt, 1, q->key, -1, SQLITE_STATIC) != SQLITE_OK ||
        sqlite3_bind_text(stmt, 2, q->after_at, -1, SQLITE_STATIC) != SQLITE_OK ||
        sqlite3_bind_text(stmt, 3, q->after_key, -1, SQLITE_STATIC) != SQLITE_OK ||
        sqlite3_bind_int64(stmt, 4, q->after_id) != SQLITE_OK ||
        sqlite3_bind_int(stmt, 5, history_tie_mode(q, scope)) != SQLITE_OK ||
        sqlite3_bind_int(stmt, 6, (int)q->want) != SQLITE_OK) {
        return -1;
    }
    /* NOLINTEND(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers) */
    return 0;
}

/* One row into the next slot. key, updated_by and at are NOT NULL columns. */
static int history_fill(sqlite3_stmt *stmt, SettingLayer scope, SettingHistoryRow *row)
{
    bool nul = false;

    memset(row, 0, sizeof(*row));
    row->scope = scope;
    row->id = sqlite3_column_int64(stmt, 0);
    /* NOLINTBEGIN(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers) */
    if (import_col(stmt, 1, &row->key, &nul) != 0 || row->key == NULL ||
        import_col(stmt, 2, &row->old_value, &nul) != 0 ||
        import_col(stmt, 3, &row->new_value, &nul) != 0 ||
        import_col(stmt, 4, &row->updated_by, &nul) != 0 || row->updated_by == NULL ||
        import_col(stmt, 5, &row->at, &nul) != 0 || row->at == NULL) {
        return -1;
    }
    /* NOLINTEND(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers) */
    return 0;
}

typedef struct {
    SettingHistoryRow *rows;
    size_t n;
    size_t cap;
} HistoryBuf;

static int history_grow(HistoryBuf *buf)
{
    size_t next = 0;
    SettingHistoryRow *grown = NULL;

    if (buf->n < buf->cap) {
        return 0;
    }
    next = (buf->cap == 0U) ? (size_t)GROW_MIN_CAP : (buf->cap * 2U);
    grown = (SettingHistoryRow *)realloc(buf->rows, next * sizeof(*grown));
    if (grown == NULL) {
        return -1;
    }
    buf->rows = grown;
    buf->cap = next;
    return 0;
}

static int history_read_db(sqlite3 *db, SettingLayer scope, const SettingHistoryQuery *q,
                           HistoryBuf *buf, char *err, size_t errlen)
{
    sqlite3_stmt *stmt = NULL;
    int rc = SQLITE_OK;

    if (sqlite3_prepare_v2(db, k_history_sql, -1, &stmt, NULL) != SQLITE_OK) {
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
        return -1;
    }
    if (history_bind(stmt, q, scope) != 0) {
        (void)sqlite3_finalize(stmt);
        set_err(err, errlen, "internal error");
        return -1;
    }
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (history_grow(buf) != 0) {
            break;
        }
        buf->n += 1U; /* a partly filled row is freed with the rest */
        if (history_fill(stmt, scope, &buf->rows[buf->n - 1U]) != 0) {
            break;
        }
    }
    if (rc == SQLITE_ROW) {
        set_err(err, errlen, "out of memory");
    } else if (rc != SQLITE_DONE) {
        set_errf(err, errlen, "sqlite", sqlite3_errmsg(db));
    }
    (void)sqlite3_finalize(stmt);
    return rc == SQLITE_DONE ? 0 : -1;
}

SettingStatus store_setting_history(Store *brain, const char *user_db, const SettingHistoryQuery *q,
                                    SettingHistoryRow **out, size_t *out_n, char *err,
                                    size_t errlen)
{
    HistoryBuf buf;
    sqlite3 *udb = NULL;
    bool absent = false;
    int rc = 0;

    *out = NULL;
    *out_n = 0U;
    memset(&buf, 0, sizeof(buf));
    if (brain == NULL || brain->db == NULL || q == NULL) {
        set_err(err, errlen, "internal error");
        return SETTING_ERR_STORE;
    }
    if (q->only != SETTING_LAYER_USER) {
        rc = history_read_db(brain->db, SETTING_LAYER_BRAIN, q, &buf, err, errlen);
    }
    if (rc == 0 && q->only != SETTING_LAYER_BRAIN) {
        rc = open_user_existing(user_db, &udb, &absent, err, errlen);
        if (rc == 0 && !absent) {
            rc = history_read_db(udb, SETTING_LAYER_USER, q, &buf, err, errlen);
        }
        if (udb != NULL) {
            (void)sqlite3_close(udb);
        }
    }
    if (rc != 0) {
        store_setting_history_free(buf.rows, buf.n);
        return SETTING_ERR_STORE;
    }
    if (buf.n > 1U) {
        qsort(buf.rows, buf.n, sizeof(*buf.rows), cmp_history_row);
    }
    /* Each database gave up to want rows. Keep the first want of the merge. */
    while (buf.n > q->want) {
        buf.n -= 1U;
        history_row_free(&buf.rows[buf.n]);
    }
    *out = buf.rows;
    *out_n = buf.n;
    return SETTING_OK;
}

/* decision:2026-11-17-plan30-review-grill G1 A: a plugin value the row refuses is not set. A
   compiled key keeps failing on a bad row: a helper id outside the grammar must stop the token
   lookup, not fall back to env. */
static void drop_refused_plugin_layers(const SettingSpec *spec, SettingRead *out)
{
    char plugin[SETTING_KEY_MAX + 1];

    if (!setting_plugin_name(spec->key, plugin, sizeof(plugin))) {
        return;
    }
    if (spec->allow_user && out->user_live && !setting_stored_ok(spec, out->user_value)) {
        out->user_refused = true;
        out->user_live = false;
    }
    if (spec->allow_brain && out->brain_live && !setting_stored_ok(spec, out->brain_value)) {
        out->brain_refused = true;
        out->brain_live = false;
    }
}

SettingStatus store_setting_read(Store *brain, const char *user_db, const char *key,
                                 const char *flag_text, SettingRead *out, char *err, size_t errlen)
{
    const SettingSpec *spec = NULL;
    SettingLayer ignored = SETTING_LAYER_AUTO;
    char flag_json[SETTING_VALUE_CAP];
    const char *flag = NULL;
    const char *one = NULL;
    sqlite3 *udb = NULL;
    bool absent = false;
    bool found = false;
    bool live = false;
    char *user_value = NULL;
    char *brain_value = NULL;
    char *vector = NULL;

    if (out != NULL) {
        memset(out, 0, sizeof(*out));
    }
    if (err != NULL && errlen > 0U) {
        err[0] = '\0';
    }
    if (brain == NULL || brain->db == NULL || out == NULL) {
        set_err(err, errlen, "internal error");
        return SETTING_ERR_STORE;
    }
    spec = setting_by_key(store_settings_registry(brain), key);
    if (spec == NULL) {
        out->status = SETTING_ERR_UNKNOWN;
        return SETTING_ERR_UNKNOWN;
    }
    if (flag_text != NULL) {
        SettingStatus st = SETTING_OK;

        one = flag_text;
        st = setting_prepare(store_settings_registry(brain), key, &one, 1, SETTING_LAYER_AUTO,
                             flag_json, sizeof(flag_json), &spec, &ignored, err, errlen);
        if (st != SETTING_OK) {
            out->status = st;
            return st;
        }
        flag = flag_json;
    }
    (void)ignored;
    if (open_user_existing(user_db, &udb, &absent, err, errlen) != 0) {
        out->status = SETTING_ERR_STORE;
        return SETTING_ERR_STORE;
    }
    if (!absent) {
        if (load_user_row(udb, spec->key, &found, &user_value, err, errlen) != 0) {
            free(user_value);
            (void)sqlite3_close(udb);
            out->status = SETTING_ERR_STORE;
            return SETTING_ERR_STORE;
        }
        if (user_value != NULL &&
            load_stamp(udb, spec->key, out->user_by, sizeof(out->user_by), out->user_at,
                       sizeof(out->user_at), err, errlen) != 0) {
            free(user_value);
            (void)sqlite3_close(udb);
            out->status = SETTING_ERR_STORE;
            return SETTING_ERR_STORE;
        }
        (void)sqlite3_close(udb);
    }
    if (load_brain_row(brain->db, spec->key, &found, &live, &brain_value, &vector, err, errlen,
                       &brain->last) != 0) {
        free(user_value);
        free(brain_value);
        free(vector);
        out->status = SETTING_ERR_STORE;
        return SETTING_ERR_STORE;
    }
    free(vector);
    if (!live) {
        free(brain_value);
        brain_value = NULL;
    } else if (load_stamp(brain->db, spec->key, out->brain_by, sizeof(out->brain_by), out->brain_at,
                          sizeof(out->brain_at), err, errlen) != 0) {
        free(user_value);
        free(brain_value);
        out->status = SETTING_ERR_STORE;
        return SETTING_ERR_STORE;
    }
    fill_layer_json(user_value, out->user_value, sizeof(out->user_value), &out->user_live);
    fill_layer_json(brain_value, out->brain_value, sizeof(out->brain_value), &out->brain_live);
    drop_refused_plugin_layers(spec, out);
    {
        const char *user_json = NULL;
        const char *brain_json = NULL;

        if (out->user_live) {
            user_json = out->user_value;
        }
        if (out->brain_live) {
            brain_json = out->brain_value;
        }
        out->from = setting_pick(spec, user_json, brain_json, flag, out->value, sizeof(out->value));
    }
    free(user_value);
    free(brain_value);
    out->status = SETTING_OK;
    return SETTING_OK;
}

// NOLINTEND(bugprone-easily-swappable-parameters)
