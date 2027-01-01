#ifndef REMEMBER_STORE_H
#define REMEMBER_STORE_H

#include "import_read.h"
#include "settings.h"

#include <stdbool.h>
#include <stddef.h>

/*
 * Persistence port. Callers never include SQLite.
 * The only implementation is store_sqlite.c.
 */

/* Stack path bound for open/mkdir helpers (not PATH_MAX — that is POSIX-only). */
#ifndef REMEMBER_PATH_MAX
#define REMEMBER_PATH_MAX 4096
#endif

typedef struct Store Store;

/* Initialize the SQLite library once for the process. remember_open calls this so two threads
   opening handles at the same time do not race SQLite's first init. 0 on success, -1 on failure. */
int store_sqlite_library_init(void);

typedef enum {
    STORE_OK = 0,
    STORE_ERR_NOT_FOUND,
    STORE_ERR_SQLITE,
    STORE_ERR_OOM,
    STORE_ERR_INTERNAL,
    STORE_ERR_CONFLICT,          /* keyless body-hash collision on update */
    STORE_ERR_EXPIRED,           /* locator hit expired without STORE_BIN_EXPIRED */
    STORE_ERR_NOT_EXPIRED,       /* locator used STORE_BIN_EXPIRED but row is live */
    STORE_ERR_DELETED,           /* locator hit deleted without STORE_BIN_DELETED */
    STORE_ERR_NOT_DELETED,       /* locator used STORE_BIN_DELETED but row is live */
    STORE_ERR_NOT_SINGLE_DEVICE, /* catalog only; no v5 command returns it */
    STORE_ERR_SELF_LINK,         /* from_id == to_id */
    STORE_ERR_CYCLE,             /* supersedes would cycle */
    STORE_ERR_SOURCE_TOO_OLD,    /* import --from-db: source user_version < 4 */
    STORE_ERR_SOURCE_TOO_NEW,    /* import --from-db: source user_version > 6 */
    STORE_ERR_UNIQUE_TAKEN,      /* accept cannot free key/hash without inventing a key */
    STORE_ERR_STALE,  /* if_version_vector is not the row's version vector; nothing was written */
    STORE_ERR_BAD_VV, /* if_version_vector is not an object of non-negative integers */
    STORE_ERR_SCHEMA_TOO_NEW, /* the brain is newer than this engine: a higher schema_version or
                                 min_reader_version (plan 27b): the store reads, every write
                                 refuses */
    STORE_ERR_AUTHOR_UNCLEAR  /* a conflict kept by authorship (STORE_KEEP_AUTHORED): no version, or
                                 more than one, came from this device; nothing was written */
} StoreStatus;

/* Locator / list / search / tags bin. LIVE is the zero value (zero-init queries). */
typedef enum { STORE_BIN_LIVE = 0, STORE_BIN_EXPIRED, STORE_BIN_DELETED } StoreBin;

/* The bit of one bin in a ListQuery.bin_mask. */
#define STORE_BIN_BIT(bin) (1U << (unsigned)(bin))

/* List time column. UPDATED is the zero value (zero-init queries keep today's order). */
typedef enum { STORE_SORT_UPDATED = 0, STORE_SORT_CREATED } StoreSort;
/* live: no deleted_at and (no expiry or expires_at > now);
 * expired: no deleted_at and expires_at <= now;
 * deleted: deleted_at set. now may be NULL (then expiry cannot match). */
StoreBin store_bin_of(const char *deleted_at, const char *expires_at, const char *now);

/* Short ASCII label for st (no trailing newline). Never NULL. */
const char *store_status_message(StoreStatus st);

typedef enum { STORE_ADD_CREATED = 0, STORE_ADD_MERGED, STORE_ADD_UPDATED } StoreAddAction;

/* Heap-owned entry snapshot. Release with store_entry_free(). */
typedef struct {
    long long id;
    char *sync_id; /* UUID v7 canonical string; immutable after create */
    char *key;     /* NULL if keyless */
    char *body;
    char **tags; /* ntags heap strings; may be NULL when ntags == 0 */
    size_t ntags;
    char *created_by; /* canonical actor JSON; never NULL after a successful load */
    char *updated_by; /* canonical actor JSON; never NULL after a successful load */
    char *created_at;
    char *updated_at;
    char *expires_at;     /* NULL if none (durable) */
    char *deleted_at;     /* NULL if not soft-deleted */
    char *version_vector; /* JSON object; never NULL after a successful load */
} Entry;

/* Structured SQLite failure (plan 16 stage 3). The zero value means no SQLite
 * failure was captured. store.h exposes plain C only: ints, fixed strings,
 * and enums — never engine header types or macros. The mapping from extended
 * code to class and the extended-name table live in the adapter. */
typedef enum {
    STORE_ERROR_NONE = 0,
    STORE_ERROR_BUSY,
    STORE_ERROR_READ_ONLY,
    STORE_ERROR_DISK_FULL,
    STORE_ERROR_CANNOT_OPEN,
    STORE_ERROR_NOT_A_DATABASE,
    STORE_ERROR_CORRUPT,
    STORE_ERROR_IO_ERROR,
    STORE_ERROR_DATABASE
} StoreErrorClass;

/* cannot_open detail (E4.7): EACCES, ENOENT, EISDIR/CANTOPEN_ISDIR, else other. */
typedef enum {
    STORE_REASON_NONE = 0,
    STORE_REASON_PERMISSION,
    STORE_REASON_MISSING,
    STORE_REASON_IS_DIRECTORY,
    STORE_REASON_OTHER
} StoreOpenReason;

enum {
    STORE_SQLITE_NAME_LEN = 32,
    STORE_SQLITE_MSG_LEN = 256,
};

typedef struct {
    StoreErrorClass error_class;
    int sqlite_code;     /* primary result code (low byte of the extended code) */
    int sqlite_extended; /* full extended result code */
    char sqlite_name[STORE_SQLITE_NAME_LEN];
    char sqlite_message[STORE_SQLITE_MSG_LEN];
    int sys_errno;          /* OS errno captured at the failure; 0 when none */
    StoreOpenReason reason; /* cannot_open only; NONE otherwise */
    bool fts_only;          /* corrupt is FTS-only (set by the stage 6 check) */
    bool import_source;     /* the failing call ran on the import --from-db source */
    char pad_[2];           /* explicit tail padding (kept -Wpadded-clean) */
} StoreError;

/* Open options (plan 16 stage 3). NULL opts means defaults (5000 ms, create).
 * The CLI sets busy_timeout_ms from --busy-timeout and no_create from --no-create. */
enum { STORE_DEFAULT_BUSY_TIMEOUT_MS = 5000 };

typedef struct {
    /* Asked just before a write transaction of this store commits, and just before a settings
       write to user.db commits through it: a non-zero answer rolls that transaction back (plan 29,
       a host cancelling a call). NULL: no question. Not asked during the open itself. */
    int (*commit_check)(void *ctx);
    void *commit_ctx;
    int busy_timeout_ms;          /* PRAGMA busy_timeout; used as given when opts != NULL */
    bool no_create;               /* missing file fails instead of creating (E4.11) */
    bool replace_invalid_sidecar; /* `device new` only: an invalid sidecar counts as
                                     missing and is minted over (Itay 2026-10-13) */
    char pad_[2];                 /* explicit tail padding (kept -Wpadded-clean) */
} StoreOpenOpts;

/* Open or create a store at path. Creates parent directories (mode 0700).
 * On success returns a non-NULL Store*. On failure returns NULL and, if
 * err/errlen are usable, writes a short message into err (NUL-terminated).
 * Schema: user_version 0 creates 6; 1..5 climb to the v5 shape and take the
 * one v6 step (007 §10) in the same transaction; 6 is current; >6 refuses
 * with "database is newer than this remember".
 * Sidecar <path>.d/device_id (mode 0600, folder 0700) is the only device id.
 * A missing file is minted. An invalid file is an error and is left
 * unchanged. A v5 brain's <path>.device_id is copied there before the v6
 * transaction and deleted after COMMIT; a later open that still finds only
 * the old file finishes that copy and delete first (007 §10).
 */
Store *store_open(const char *path, char *err, size_t errlen);

/* Create user.db at path on the first user-layer write (007 ST-10.3, ST-2.8).
   Mode 0600. user_version 1, one user_meta row 0.3.0, empty settings and
   settings_history. A second call leaves existing rows in place and restores
   mode 0600. A non-empty file that is not a SQLite database is left unchanged.
   Does not run from store_open. 0 on success, -1 and err on failure.
   A user_version above 1 fails with "database is newer than this remember".
   A user_version below 0 fails with "unsupported database version". */
int store_user_db_ensure(const char *path, char *err, size_t errlen);

/* The registry the settings calls below look keys up in: the compiled-in rows plus the keys of
   the installed plugins (plugin_settings_load). The Store does not own it. The opener frees it
   after store_close. Without one, or with NULL, only the compiled-in rows are keys. */
void store_set_settings_registry(Store *s, SettingsRegistry *reg);
/* The registry remember_app installed, mutable so a command can register a plugin it just
   installed (plan 34). NULL when the store has none. */
SettingsRegistry *store_settings_registry_mut(const Store *s);
const SettingsRegistry *store_settings_registry(const Store *s);

/* Memory events (plan 31; events.h, specs/EVENTS.md). The types are events.h's; the store only
   holds pointers to them. */
typedef struct EventRules EventRules;
typedef struct EventCause EventCause;
/* How a change arrived (cause.origin). */
typedef enum { STORE_ORIGIN_LOCAL = 0, STORE_ORIGIN_SYNC, STORE_ORIGIN_IMPORT } StoreOrigin;
/* --hooks and --no-hooks of one write (H-4.3). */
typedef enum { STORE_HOOKS_DEFAULT = 0, STORE_HOOKS_ON, STORE_HOOKS_OFF } StoreHooks;

/* The events of this store's writes. The Store keeps the pointers; the opener owns what they point
   at and frees it after store_close. rules NULL, or with no action, leaves the store with no event
   work at all. brain_path is the path data.brain.path shows (shortened with ~). */
typedef struct {
    EventRules *rules;
    const EventCause *cause;
    const char *command; /* cause.command */
    const char *brain_path;
    StoreOrigin origin;
    StoreHooks hooks;
} StoreEvents;

/* Replace the events config. With at least one action and a brain this open can write, it makes
   the temp tables and triggers that find what a write changed; with none no write looks for
   events. STORE_OK, or STORE_ERR_SQLITE when the triggers cannot be made (no write then makes an
   event, so the opener fails the command). */
StoreStatus store_set_events(Store *s, const StoreEvents *cfg);

/* --hooks or --no-hooks, once the command has parsed its arguments. */
void store_set_event_hooks(Store *s, StoreHooks hooks);

/* Events that matched an action but were not inserted because this build cannot start programs
   (events_processes() false), since store_set_events. */
size_t store_events_unsupported(const Store *s);

/* Resolution and writes (007 ST-2.2, ST-4.3 through ST-4.6). Test through
   these, not through a settings command. user_db NULL is no user layer.
   A brain write bumps change_seq. A user write does not, and does not create
   user.db until the value is stored. 0 is not the return: the status is. */
SettingStatus store_setting_set(Store *brain, const char *user_db, const SettingWrite *w,
                                SettingWriteResult *out, char *err, size_t errlen);
SettingStatus store_setting_reset(Store *brain, const char *user_db, const char *key,
                                  SettingLayer layer, const char *updated_by,
                                  SettingWriteResult *out, char *err, size_t errlen);
/* flag_text NULL is no flag. A flag outside the key's range is
   setting_out_of_range and writes nothing. A live layer also fills that
   layer's updated_by and updated_at. A stamp that does not fit fails the read. */
SettingStatus store_setting_read(Store *brain, const char *user_db, const char *key,
                                 const char *flag_text, SettingRead *out, char *err, size_t errlen);

/* One live stored row. key and value are malloc'd. The caller frees the array
   with store_setting_rows_free. */
typedef struct {
    char *key;
    char *value;
} SettingStoredRow;

void store_setting_rows_free(SettingStoredRow *rows, size_t n);

/* Live keys in one layer, ordered by key COLLATE BINARY. Brain rows are live
   when deleted_at is null. User rows are live until reset deletes them.
   SETTING_LAYER_AUTO is a programmer error. A missing user.db yields zero rows. */
SettingStatus store_setting_list_live(Store *brain, const char *user_db, SettingLayer layer,
                                      SettingStoredRow **out_rows, size_t *out_n, char *err,
                                      size_t errlen);

/* Reset one stored key with no registry check (ST-5.11). Brain: tombstone.
   User: delete. A missing live row is changed false and writes nothing.
   SETTING_LAYER_AUTO is a programmer error. */
SettingStatus store_setting_reset_stored(Store *brain, const char *user_db, const char *key,
                                         SettingLayer layer, const char *updated_by,
                                         SettingWriteResult *out, char *err, size_t errlen);

/* One stored row for settings export (007 ST-8.2). Every text is malloc'd.
   value, updated_by and version_vector are compact JSON (SQLite json()), and
   version_vector keys are sorted. A user row has device_id "", version_vector
   "{}" and deleted_at NULL. deleted_at is NULL for a live brain row. */
typedef struct {
    char *key;
    char *value;
    char *updated_by;
    char *updated_at;
    char *device_id;
    char *version_vector;
    char *deleted_at;
    SettingLayer layer;
    char pad_[4];
} SettingExportRow;

void store_setting_export_free(SettingExportRow *rows, size_t n);

/* Every stored row of the chosen layer, tombstones included, sorted by key and
   then brain before user. SETTING_LAYER_AUTO is both layers. A missing user.db
   has no rows and is not created. A value that is not JSON fails the read. */
SettingStatus store_setting_export(Store *brain, const char *user_db, SettingLayer layer,
                                   SettingExportRow **out_rows, size_t *out_n, char *err,
                                   size_t errlen);

/* settings import (007 ST-8.4 to ST-8.7). */
typedef enum {
    SETTING_IMPORT_WRITTEN = 0,
    SETTING_IMPORT_UNCHANGED,
    SETTING_IMPORT_SKIPPED,
    SETTING_IMPORT_KEPT_LOCAL
} SettingImportResult;

typedef enum {
    SETTING_SKIP_NONE = 0,
    SETTING_SKIP_BAD_SHAPE,           /* setting_invalid, C-14a */
    SETTING_SKIP_UNKNOWN_KEY,         /* setting_import_skipped */
    SETTING_SKIP_BAD_FIELD,           /* setting_invalid, decision:plan20-import-bad-field */
    SETTING_SKIP_OTHER_SCOPE,         /* setting_import_skipped */
    SETTING_SKIP_LAYER_NOT_ALLOWED,   /* setting_import_skipped */
    SETTING_SKIP_INVALID_VALUE,       /* setting_invalid, C-14 */
    SETTING_SKIP_PLUGIN_NOT_INSTALLED /* setting_import_skipped, C-12, ST-5.10 */
} SettingSkipReason;

typedef enum {
    SETTING_DOC_OK = 0,
    SETTING_DOC_NOT_SETTINGS, /* not JSON, not an object, wrong format, no settings list */
    SETTING_DOC_VERSION,      /* version above 1 */
    SETTING_DOC_MIXED_SCOPES  /* user and brain rows with no --scope
                                 (decision:plan20-import-one-file-per-run) */
} SettingDocError;

/* One settings element. key is the file's key string and value its value as
   text (a string unescaped, anything else JSON); either is NULL when the file
   has none. scope is AUTO when the file's scope is not brain or user. field
   names the bad member of a bad_field row. position is 1-based. */
typedef struct {
    char *key;
    char *value;
    const char *field;
    size_t position;
    SettingLayer scope;
    SettingImportResult result;
    SettingSkipReason reason;
    bool tombstone; /* a written brain row that is a tombstone */
    char pad_[3];
} SettingImportRow;

/* SETTING_ERR_DOCUMENT sets doc_error (and version for a later version).
   SETTING_ERR_QUOTA sets quota_layer, the layer that is full; err holds the
   brain sentence. Any failure writes nothing and leaves no rows. */
typedef struct {
    SettingImportRow *rows;
    size_t nrows;
    size_t written;
    size_t unchanged; /* kept_local included */
    size_t skipped;
    long long version;
    SettingDocError doc_error;
    SettingLayer quota_layer;
} SettingImportReport;

void store_setting_import_free(SettingImportReport *r);

/* Read doc (len bytes) as a remember-settings-export document and merge each
   row. only is AUTO for both layers. A dry run writes nothing and does not
   create user.db. */
SettingStatus store_setting_import(Store *brain, const char *user_db, const char *doc, size_t len,
                                   SettingLayer only, bool dry_run, SettingImportReport *out,
                                   char *err, size_t errlen);

/* One settings_history row (ST-4.1). old_value and new_value are NULL when the
   row has none. id is the rowid in its own database. */
typedef struct {
    char *key;
    char *old_value;
    char *new_value;
    char *updated_by;
    char *at;
    long long id;
    SettingLayer scope;
    char pad_[4]; /* explicit tail padding (kept -Wpadded-clean) */
} SettingHistoryRow;

/* key NULL is every key. only AUTO reads both databases. after_at NULL is the
   first page; otherwise after_scope, after_key and after_id are the last row
   shown, in the ST-7.6 order. want is the most rows returned. */
typedef struct {
    const char *key;
    const char *after_at;
    const char *after_key;
    long long after_id;
    size_t want;
    SettingLayer only;
    SettingLayer after_scope;
} SettingHistoryQuery;

void store_setting_history_free(SettingHistoryRow *rows, size_t n);

/* Rows of both databases in the ST-7.6 order: newest at first, brain before
   user, then key in byte order, then the newer row. A missing user.db has no
   rows. */
SettingStatus store_setting_history(Store *brain, const char *user_db, const SettingHistoryQuery *q,
                                    SettingHistoryRow **out, size_t *out_n, char *err,
                                    size_t errlen);

/*
 * store_open with options and a structured SQLite failure. opts NULL means
 * defaults (STORE_DEFAULT_BUSY_TIMEOUT_MS, create, keep an invalid sidecar an
 * error). out_error NULL means no detail. On failure with an SQLite cause,
 * *out_error carries code/extended/name/message/errno (E4.7); otherwise it is
 * zeroed (the err text still names the failure). With no_create, a missing
 * file fails before any mkdir and creates nothing (D8).
 */
Store *store_open_opts(const char *path, const StoreOpenOpts *opts, char *err, size_t errlen,
                       StoreError *out_error);

/*
 * Last captured SQLite failure on s. Meaningful only when the most recent op
 * returned STORE_ERR_SQLITE; otherwise the zero value. Valid until the next
 * op on s or store_close. Never NULL when s is non-NULL.
 */
const StoreError *store_last_error(const Store *s);

/*
 * One setting_invalid warning (007 ST-7.15) that this open's v5 -> v6 step
 * produced: a bucket prefix it left out of remember.buckets.prefixes (007 §10
 * step 2). key is that setting, value is the prefix as stored, reason is
 * bad_prefix_shape or duplicate_prefix. kept is the folded prefix the brain already keeps for a
 * duplicate_prefix, NULL for a bad_prefix_shape. Strings are borrowed from s.
 */
typedef struct {
    const char *key;
    const char *value;
    const char *kept;
    const char *reason;
} StoreSettingWarning;

/* Number of warnings the open produced (0 when s is NULL or none). */
size_t store_open_warning_count(const Store *s);

/* Warning i in the order the step found them; zeroed when i is out of range. */
StoreSettingWarning store_open_warning(const Store *s, size_t i);

/* Path s was opened with (borrowed; valid until store_close). NULL if s NULL. */
const char *store_path(const Store *s);

/* Close and free. Safe with NULL. */
void store_close(Store *s);

/* UUID text length of a device id, not counting the NUL. */
enum { STORE_DEVICE_ID_LEN = 36 };

/* Writer id bound at open. NULL if s is NULL. Valid until store_close or a
 * successful store_device_new on the same handle. */
const char *store_device_id(const Store *s);

/*
 * Mint a new sidecar id and bind it. Does not change any version_vector.
 * Takes the same write lock as a missing-sidecar open, and writes through a
 * unique temp file and a rename, so parallel writers never share a temp file.
 * On STORE_OK, the sidecar and this handle both hold the new id. *had_prev is
 * true and prev_out (STORE_DEVICE_ID_LEN + 1) holds the id the file had. A
 * missing or invalid file sets *had_prev false and prev_out empty (JSON null)
 * and is replaced. Open mints a missing file first, so a CLI call reports that
 * id (D4). Allocation fails before the rename, so the file stays.
 * err receives the open-path message. prev_out / had_prev are meaningful only
 * on STORE_OK.
 */
StoreStatus store_device_new(Store *s, char *prev_out, size_t prev_len, bool *had_prev, char *err,
                             size_t errlen);

/* The id `brain new-id` wrote, and the id it replaced. Both are canonical. */
typedef struct {
    char id[STORE_DEVICE_ID_LEN + 1];
    char previous[STORE_DEVICE_ID_LEN + 1];
} StoreBrainId;

/*
 * Replace brain_meta.brain_id with a new lowercase UUID v7 (JE-3.9).
 * Does not change change_seq, a version vector, or a memory.
 * On STORE_OK, out->id is the new id and out->previous is the one it replaced.
 * A newer brain (store_newer_brain) is STORE_ERR_SCHEMA_TOO_NEW and writes nothing.
 */
StoreStatus store_brain_new_id(Store *s, StoreBrainId *out);

/* Copy brain_meta.brain_id into out. out_cap includes the NUL. */
StoreStatus store_brain_id(const Store *s, char *out, size_t out_cap);

/* Replace brain_meta.brain_id with brain_id, a canonical UUID v7, the way new-id
   does. A newer brain is STORE_ERR_SCHEMA_TOO_NEW and nothing changes. */
StoreStatus store_brain_set_id(Store *s, const char *brain_id);

/* Write a new UUID v7 into out (out_cap includes the NUL). Does not touch the
   database. 0, or -1. */
int store_mint_uuid(char *out, size_t out_cap);

/* Whether path holds the brain brain_id (decision:g2-05). 1: a regular file whose
   brain_meta.brain_id is brain_id. 0: proven not: nothing there (fileio_errno_means_absent), not
   a regular file (never opened, so a FIFO cannot block), not a database, no brain_meta, or
   another id. -1: cannot tell: stat or the open failed otherwise (EACCES, EIO), or the read
   stayed busy past busy_timeout_ms (decision:2026-11-16-plan26-review-grill G2). On -1 for a
   path, why (may be NULL) gets the cause classed as for any SQLite failure: busy, cannot_open,
   io_error, corrupt. A stat failure sets only error_class: io_error for EIO, else cannot_open. */
int store_path_has_brain_id(const char *path, const char *brain_id, int busy_timeout_ms,
                            StoreError *why);

/* The open's busy timeout (PRAGMA busy_timeout), or 0. */
int store_busy_timeout_ms(const Store *s);

/* True when this open can write the brain: not a read-only file, and not a
   brain from a newer remember (plan 27b). */
bool store_is_writable(const Store *s);

/* The longest min_reader_version that is ever printed: three parts of ten digits
   and two dots (R27b-2). A longer value is hostile and is masked. */
enum { STORE_VERSION_TEXT_MAX = 32 };

/* What is behind a read-only open (decision:2026-11-03-schema-read-only). */
typedef struct {
    int brain_schema;   /* the brain's schema_version (PRAGMA user_version) */
    int cli_schema;     /* the highest schema this build knows */
    bool by_min_reader; /* newer only by min_reader_version: brain_schema is not above cli_schema */
    /* The stored min_reader_version when by_min_reader and it is MAJOR.MINOR.PATCH of at most
       STORE_VERSION_TEXT_MAX bytes. "" for any other value: it is masked, never copied. */
    char min_reader[STORE_VERSION_TEXT_MAX + 1];
    /* NOLINTNEXTLINE(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers) */
    char pad_[2]; /* explicit tail padding (kept -Wpadded-clean) */
} StoreSchemaGap;

/*
 * True when the brain is newer than this build: its schema_version is higher,
 * or its brain_meta.min_reader_version is (007 ST-10.2). Then every read works,
 * every write is STORE_ERR_SCHEMA_TOO_NEW, and *out holds the two schemas and,
 * for a brain newer only by min_reader_version, its printable value. A NULL s
 * is false. out may be NULL.
 */
bool store_newer_brain(const Store *s, StoreSchemaGap *out);

/* Release heap fields of *e and zero it. Safe with NULL e or zeroed Entry. */
void store_entry_free(Entry *e);

/* Canonical ISO-8601 UTC .mmmZ (25-byte buffer). 0 on success, -1 on failure. */
int utc_now(char *buf, size_t buflen);

/*
 * Insert or merge/upsert one memory.
 *
 * body / body_hash / actor are required (already normalized by the command).
 * actor is a kind token (human, agent, tool, share, import; unknown means human)
 * or canonical actor JSON. id is null when actor is a kind token.
 * key_or_null is NULL for keyless, or a normalized key.
 * tags are normalized names (ntags may be 0; tags may be NULL then).
 * expires_at is NULL (durable) or a canonical .mmmZ string.
 * now is the command's utc_now snapshot (required; used for revive + timestamps).
 *
 * An add that hits an expired row revives: keep id; union tags; incoming
 * expiry or NULL; replace body on keyed upsert; bump updated_at.
 *
 * On STORE_OK, *out_action and *out_entry are filled (entry heap-owned).
 * On failure, *out_entry is left untouched / zeroed by the caller first.
 */
StoreStatus store_add(Store *s, const char *body, const char *body_hash, const char *key_or_null,
                      const char *const *tags, size_t ntags, const char *actor,
                      const char *expires_at, const char *now, StoreAddAction *out_action,
                      Entry *out_entry);

/* Load one entry by id. Missing in all bins → NOT_FOUND; wrong bin → EXPIRED /
 * NOT_EXPIRED / DELETED / NOT_DELETED (Round 7 matrix). */
StoreStatus store_get(Store *s, long long id, StoreBin bin, const char *now, Entry *out_entry);

/* Load one entry by normalized key. Same bin contract as store_get. */
StoreStatus store_get_by_key(Store *s, const char *key, StoreBin bin, const char *now,
                             Entry *out_entry);

/* Load one entry by canonical sync_id. Same bin contract as store_get. */
StoreStatus store_get_by_sync_id(Store *s, const char *sync_id, StoreBin bin, const char *now,
                                 Entry *out_entry);

/*
 * List filters (AND across tags). All string fields are normalized by the
 * command layer; NULL / ntags==0 means "no filter on that axis".
 * limit is required as given (CLI enforces default/max).
 * after_at NULL is the first page. Otherwise the page starts after that
 * sort-column value and after_local_id (column DESC, local_id DESC).
 * sort is the list time column (order and since/until). Zero is updated.
 * since is inclusive and until is exclusive; both are canonical .mmmZ or NULL.
 * Search reuses the struct: it ignores sort and after_at, and applies
 * since/until to updated_at.
 */
typedef struct {
    const char *const *tags; /* may be NULL when ntags == 0 */
    const char *created_by;  /* kind, or NULL = any */
    const char *updated_by;  /* kind, or NULL = any */
    const char *key;         /* NULL = any; exact match */
    const char *after_at;    /* NULL = first page; not freed by the store */
    size_t ntags;
    size_t limit;
    long long after_local_id; /* read only when after_at != NULL */
    StoreBin bin;             /* LIVE (default) / EXPIRED / DELETED */
    StoreSort sort;           /* UPDATED (zero) / CREATED */
    const char *since;
    const char *until;
    /* A list or a search over several bins (plan 29, X1-5 C): bit i is StoreBin i, and the
       memories of any of those bins match. 0 means the one bin above. */
    unsigned bin_mask;
    char pad_[4]; /* explicit tail padding (kept -Wpadded-clean) */
} ListQuery;

/*
 * Result of a counted, paged query (store_list / store_search). On st == STORE_OK,
 * entries is a heap array of count Entries (free each with store_entry_free, then
 * free the array) and total is the unpaged count; on error entries is NULL and
 * count/total are 0. count and total travel together so they cannot be transposed.
 * has_more is true when another row matched past this page. total stays the
 * unpaged filter count. Search leaves has_more unused.
 */
typedef struct {
    Entry *entries;
    size_t count;
    size_t total;
    StoreStatus st;
    bool has_more;
    char pad_[3]; /* explicit tail padding (kept -Wpadded-clean) */
} PageResult;

/*
 * List entries by the sort column DESC, then id DESC, with optional filters.
 * Zero sort is updated_at. since/until bound that same column.
 * now is required (canonical .mmmZ). Bin filter: live / expired / deleted.
 * See PageResult for ownership. An unknown sort is STORE_ERR_INTERNAL.
 */
PageResult store_list(Store *s, const ListQuery *q, const char *now);

/*
 * Union search (006 E2.1). query is the user's QUERY, valid UTF-8 (the CLI
 * checks, D27; invalid is STORE_ERR_INTERNAL). filters reuse ListQuery: tag
 * AND, optional created_by/updated_by kind, key, limit, since/until on updated_at; sort and
 * after_at are ignored. facet_limit caps keys.items and tags.items as given, like limit
 * (the CLI enforces 1..200); zero returns totals and no items.
 */
typedef struct {
    const char *query;
    ListQuery filters;
    size_t facet_limit;
} SearchQuery;

/* One keys facet item (E2.6). */
typedef struct {
    char *key;
    char *sync_id;
    char *label;
    char *updated_at;
} SearchKeyItem;

/* One tags facet item (E2.6): count = memories in scope that carry tag. */
typedef struct {
    char *tag;
    size_t count;
} SearchTagItem;

/* items: at most facet_limit, in E2.6 order; total: every scoped match. */
typedef struct {
    SearchKeyItem *items;
    size_t count;
    size_t total;
} SearchKeyFacet;

/* items: at most facet_limit, in D28 order; total: every scoped match. */
typedef struct {
    SearchTagItem *items;
    size_t count;
    size_t total;
} SearchTagFacet;

/*
 * page as for store_list (see PageResult). keys and tags are the facets
 * (E2.5, E2.6): scoped by bin + filters, not by the query match (E2.5d).
 * warning is the FTS5 message when the raw part does not parse (E2.1 (5),
 * E2.3), else NULL. Everything is heap: release with
 * store_search_result_free. On error only page.st is set.
 */
typedef struct {
    PageResult page;
    SearchKeyFacet keys;
    SearchTagFacet tags;
    char *warning;
} SearchResult;

SearchResult store_search(Store *s, const SearchQuery *q, const char *now);

/* Free everything store_search returned and zero *res. NULL-safe. */
void store_search_result_free(SearchResult *res);

/*
 * Soft-delete one entry (locator: live or expired). Sets deleted_at=now, clears
 * expires_at, keeps body/tags/key/sync_id/edges/FTS, bumps VV + updated_at
 * and sets updated_by from actor (NULL actor is human, id null).
 * Already deleted → STORE_ERR_DELETED. *out is the post-mutation snapshot.
 */
StoreStatus store_soft_delete_by_id(Store *s, long long id, const char *actor, const char *now,
                                    Entry *out);
StoreStatus store_soft_delete_by_key(Store *s, const char *key, const char *actor, const char *now,
                                     Entry *out);

/*
 * Hard CASCADE one row. bin must be EXPIRED or DELETED (LIVE → INTERNAL; hard
 * cannot default). Open already required a valid sidecar. Removes FTS.
 * *out is a snapshot of the removed row.
 */
StoreStatus store_hard_delete_by_id(Store *s, long long id, StoreBin bin, const char *now,
                                    Entry *out);
StoreStatus store_hard_delete_by_key(Store *s, const char *key, StoreBin bin, const char *now,
                                     Entry *out);

/*
 * purge LOCATOR (decision:purge-command): hard delete the row with this sync id when it is in
 * Expired or Deleted, judged in the write transaction itself. A live row is
 * STORE_ERR_NOT_DELETED; no row is STORE_ERR_NOT_FOUND. *out is a snapshot of the removed row.
 */
StoreStatus store_purge_by_sync_id(Store *s, const char *sync_id, const char *now, Entry *out);

/*
 * Change fields for store_update. Zero / NULL means that axis is left alone,
 * except set_tags with ntags 0, which clears tags. if_version_vector NULL skips
 * the version-vector guard. Named fields so call sites cannot transpose the old
 * positional list (decision:plan17-store-update-options-struct).
 */
typedef struct {
    const char *key_or_null; /* NULL => locate by id */
    const char *body;
    const char *body_hash;
    const char *const *tags; /* may be NULL when ntags == 0 */
    const char *expires_at;  /* with set_expires: NULL clears, ISO writes */
    const char *if_version_vector;
    const char *actor; /* kind token, canonical JSON, or NULL (human, id null) */
    size_t ntags;
    StoreBin bin;
    bool set_body;
    bool set_tags;
    bool set_expires;
    bool undelete;
} StoreUpdate;

/*
 * Update one entry by id (id > 0, u->key_or_null NULL) or normalized key
 * (u->key_or_null set; id ignored). set_body / set_tags / set_expires / undelete
 * are independent opt-ins; at least one must be true at the command layer.
 * set_expires + expires_at NULL clears expiry; set_expires + ISO writes it.
 * undelete clears deleted_at (locator is normally STORE_BIN_DELETED).
 * bin + now apply the locator bin (same as get/delete).
 * A change refreshes updated_at, updated_by, the memory vector, and FTS in the
 * same write transaction. created_by stays. A write that changes nothing does
 * not. Never changes the key.
 *
 * Keyless body-hash conflict: if set_body and the entry has no key and another
 * keyless row already owns body_hash → STORE_ERR_CONFLICT and, when
 * out_conflict_id is non-NULL, the other entry's id. Keyed entries skip the
 * hash uniqueness check.
 *
 * When set_tags is true, ntags==0 clears tags; otherwise tags replace the set.
 * body / body_hash required when set_body; tags may be NULL when ntags==0.
 * if_version_vector NULL skips the guard. Any other string is parsed as a
 * version vector inside this write transaction, after the bin check. A missing
 * device counts as 0. Not equal is STORE_ERR_STALE and the transaction rolls
 * back. Malformed is STORE_ERR_BAD_VV.
 * u NULL is STORE_ERR_INTERNAL.
 */
StoreStatus store_update(Store *s, long long id, const StoreUpdate *u, const char *now,
                         Entry *out_entry, long long *out_conflict_id);

/* One tag with the number of entries carrying it. name is heap-owned. */
typedef struct {
    char *name;
    long long count;
} TagCount;

/*
 * All distinct tags with their entry counts, sorted by name (COLLATE BINARY).
 * Tags with zero entries never appear (orphans are GC'd on delete). On STORE_OK,
 * *out_tags is a heap array of *out_count TagCount (release with store_tags_free);
 * an empty database yields *out_tags == NULL and *out_count == 0.
 */
StoreStatus store_tags(Store *s, StoreBin bin, const char *now, TagCount **out_tags,
                       size_t *out_count);

/* Release a store_tags result. Safe with NULL. */
void store_tags_free(TagCount *tags, size_t count);

/*
 * Hard-wipe every row in bin (EXPIRED or DELETED; LIVE → INTERNAL). Open
 * already required a valid sidecar. On STORE_OK: *out_entries is all snapshots
 * (*out_count; 0/NULL if empty). Caller frees each entry then the array.
 */
StoreStatus store_purge(Store *s, StoreBin bin, const char *now, Entry **out_entries,
                        size_t *out_count);

/* store_purge(EXPIRED). Kept so existing expired-bin call sites stay short. */
StoreStatus store_purge_trash(Store *s, const char *now, Entry **out_entries, size_t *out_count);

/*
 * The expiry sweep (plan 32, log 010 H-1.5). One write transaction: sets expired_at = now on each
 * row with deleted_at NULL, expires_at <= now and expired_at NULL, and writes one memory.expired
 * event per row (events.h; occurred_at is the row's expires_at) when events are armed. It changes
 * no updated_at, version vector or change_seq: expired_at is a device-local marker. With nothing
 * due it takes no write lock. *out_marked is the rows marked. A newer brain is
 * STORE_ERR_SCHEMA_TOO_NEW and writes nothing.
 */
StoreStatus store_sweep(Store *s, const char *now, size_t *out_marked);

/*
 * delete --expired: move every row that is not deleted and has expires_at <= now to Deleted, in
 * one transaction, as store_soft_delete_by_id does for one (so one memory.deleted event each,
 * with one batch id). No cap. On STORE_OK: *out_entries is the snapshots after the write, by
 * local id (*out_count; NULL/0 when none was due). Caller frees each entry, then the array.
 */
StoreStatus store_soft_delete_expired(Store *s, const char *actor, const char *now,
                                      Entry **out_entries, size_t *out_count);

/* Stored kind only. cited_by / superseded_by are output-only (CLI). */
typedef enum { STORE_EDGE_RELATED = 0, STORE_EDGE_SUPERSEDES, STORE_EDGE_CITES } StoreEdgeKind;

/* A directed (from_id -> to_id) endpoint pair. Passed by value so call sites
   name each end (designated initializer) and cannot silently transpose them. */
typedef struct {
    long long from_id;
    long long to_id;
} StoreEdge;

/* Rekey selector + target: current key to match (NULL => locate by id / keyless)
   and the new key (NULL => clear to keyless). Named so the two cannot transpose. */
typedef struct {
    const char *key_or_null;
    const char *new_key_or_null;
} RekeyKeys;

typedef enum { STORE_LINK_CREATED = 0, STORE_LINK_MERGED, STORE_LINK_DELETED } StoreLinkAction;

typedef enum {
    STORE_NEIGHBOR_ALL = 0,
    STORE_NEIGHBOR_OUTGOING,
    STORE_NEIGHBOR_INCOMING
} StoreNeighborDir;

/* One edge as seen from subject_id. Neighbor fields are the other end. */
typedef struct {
    long long subject_id;
    long long from_id;
    long long to_id;
    char *edge_updated_at;
    long long neighbor_id;
    char *neighbor_key; /* NULL if keyless */
    char *neighbor_body;
    char *neighbor_expires_at; /* NULL if durable */
    char *neighbor_sync_id;    /* UUID v7; required on a successful load */
    char *neighbor_deleted_at; /* NULL if not soft-deleted */
    StoreEdgeKind kind;
    char pad_[4]; /* explicit tail padding (kept -Wpadded-clean) */
} StoreNeighbor;

void store_neighbor_free(StoreNeighbor *n);
void store_neighbors_free(StoreNeighbor *rows, size_t count);

/* Load by id/key across live+expired (graph locators). Deleted is excluded.
 * Missing (or deleted) → NOT_FOUND. */
StoreStatus store_get_any(Store *s, long long id, Entry *out_entry);
StoreStatus store_get_any_by_key(Store *s, const char *key, Entry *out_entry);
StoreStatus store_get_any_by_sync_id(Store *s, const char *sync_id, Entry *out_entry);

/* Load by id/key/sync_id in any bin (including deleted). For graph --deleted. */
StoreStatus store_get_row(Store *s, long long id, Entry *out_entry);
StoreStatus store_get_row_by_key(Store *s, const char *key, Entry *out_entry);
StoreStatus store_get_row_by_sync_id(Store *s, const char *sync_id, Entry *out_entry);

/* True if s is canonical lowercase UUID v7 (8-4-4-4-12). */
int store_sync_id_is_canonical(const char *s);

/*
 * Upsert one edge. related is stored as (min,max,related). Directed is
 * (from,to,kind). Self-link → SELF_LINK; missing id → NOT_FOUND; supersedes
 * cycle → CYCLE. A real write sets updated_at and updated_by on both
 * endpoints and does not change either memory vector. The link row's vector
 * goes up by one. actor NULL is human, id null.
 * *out_stub is subject-relative to from_id (caller frees).
 */
StoreStatus store_link(Store *s, StoreEdge edge, StoreEdgeKind kind, const char *actor,
                       const char *now, StoreLinkAction *out_action, StoreNeighbor *out_stub);

/*
 * Delete edges. kind NULL = all kinds between the unordered pair. related
 * canonicalizes. Directed deletes the given (from,to,kind) only. Missing is
 * OK (count 0, no bump). A real unlink keeps the row and sets deleted_at.
 * Endpoints get updated_at and updated_by and no memory-vector change.
 */
StoreStatus store_unlink(Store *s, long long from_id, long long to_id, const StoreEdgeKind *kind,
                         const char *actor, const char *now, StoreNeighbor **out_stubs,
                         size_t *out_count);

/*
 * Neighbors of one subject. kind NULL = all stored kinds. related edges appear
 * under OUTGOING and INCOMING. Order: edge updated_at DESC, neighbor id DESC.
 */
StoreStatus store_list_neighbors(Store *s, long long subject_id, const StoreEdgeKind *kind,
                                 StoreNeighborDir dir, const char *now, StoreNeighbor **out,
                                 size_t *out_count);

/* All neighbors of a page of ids (one query). subject_id set per row. */
StoreStatus store_list_neighbors_for(Store *s, const long long *ids, size_t nids, const char *now,
                                     StoreNeighbor **out, size_t *out_count);

/*
 * Change key in place. Locator like update (id or key_or_null, bin+now).
 * new_key_or_null NULL = clear (demote); non-NULL = set/rename (must be
 * non-empty). Id and edges preserved. NEWKEY taken or demote body-hash
 * collision → CONFLICT + *out_conflict_id. A real change bumps updated_at,
 * updated_by, and the memory vector. The same key does not.
 */
StoreStatus store_rekey(Store *s, long long id, RekeyKeys keys, StoreBin bin, const char *actor,
                        const char *now, Entry *out_entry, long long *out_conflict_id);

/* Closed conflict reason enum (Round 7). Unknown on disk → store error. */
typedef enum {
    STORE_CONFLICT_CONCURRENT_VV = 0,
    STORE_CONFLICT_KEY_CLASH,
    STORE_CONFLICT_HASH_CLASH
} StoreConflictReason;

/* Canonical reason tokens (concurrent_vv|key_clash|hash_clash). NULL if invalid. */
const char *store_conflict_reason_str(StoreConflictReason reason);

typedef struct {
    long long id;
    char *sync_id;
    char *local_json;
    char *incoming_json;
    char *created_at;
    char *origin; /* basename / --origin; NULL when unset */
    StoreConflictReason reason;
    char pad_[4];
} StoreConflict;

/* List open conflicts (id ASC). Caller frees with store_conflicts_free. */
StoreStatus store_conflicts_list(Store *s, StoreConflict **out_rows, size_t *out_count);
void store_conflicts_free(StoreConflict *rows, size_t count);

/* A source row import skipped (decision:plan21-import-problem-rows). */
typedef struct {
    long long source_local_id; /* the row's integer id in the source brain */
    const char *field;         /* static: the first field that failed, in the order
                                  key, tags, id, created_at, updated_at, expires_at,
                                  deleted_at, version_vector, source, body_hash */
} StoreImportReject;

/* One bad record in the import envelope (006 E7.6 / plan 23). */
typedef struct {
    char *file;          /* heap basename or relative path */
    const char *message; /* static bad-record line */
    long long line;      /* 1-based; source entry_links rowid for --from-db links */
} StoreImportError;

/* What store_import / store_import_doc did. Release with store_import_result_free. */
typedef struct {
    size_t inserted;
    size_t updated;
    size_t unchanged;
    size_t skipped;           /* bad records (plan 23); equals nerrors */
    StoreConflict *conflicts; /* rows this import opened or refreshed, id ASC */
    size_t nconflicts;
    long long *conflict_ids; /* working list while importing; empty on return */
    size_t nconflict_ids;
    size_t conflict_cap;
    StoreImportReject *rejected;
    size_t nrejected;
    size_t rejected_cap;
    StoreImportError *errors;
    size_t nerrors;
    size_t errors_cap;
    SettingImportReport settings; /* the export's or v6 source's settings rows (ST-8.3a) */
} StoreImportResult;

void store_import_result_free(StoreImportResult *r);

/*
 * Merge another remember DB by sync_id / id (Round 7 VV / unique rules). Opens
 * src_path read-only inside the adapter (never store_open; never touches the
 * foreign sidecar; never reads devices or outbox). user_version < 4 →
 * STORE_ERR_SOURCE_TOO_OLD. user_version > 6 → STORE_ERR_SOURCE_TOO_NEW
 * ("database is newer than this remember"). A missing conflicts.origin column
 * is absent, not an error (origin rows are not copied). An E12
 * bucket_prefixes list becomes one remember.buckets.prefixes row; a v6
 * prefixes settings row follows ST-8.6. A row whose key or a tag is not what
 * normalize_token would store, or any other peer field that is not the shape a
 * local write stores, is skipped and listed in rejected. STORE_OK even when
 * conflicts or rejected are not empty. On any other status the result is empty.
 */
StoreStatus store_import(Store *dst, const char *src_path, const char *now, const char *origin,
                         StoreImportResult *out);

/*
 * Merge an ImportDoc's memories (plan 23). One write transaction. Bad entries
 * are skipped and listed in errors. An empty brain takes doc->brain_id when set.
 * Every written row keeps the file created_by and sets updated_by to
 * {import,null}. origin is stored on any conflict this import opens.
 */
StoreStatus store_import_doc(Store *dst, const ImportDoc *doc, const char *now, const char *origin,
                             StoreImportResult *out);

typedef enum {
    STORE_KEEP_LOCAL = 0,
    STORE_KEEP_INCOMING,
    STORE_KEEP_BOTH,
    /* A request's local and incoming (X1-12 C): the version this device authored, and the other
       one. They need exactly one version from this device (store_versions_from_device);
       STORE_KEEP_AUTHORED without it is STORE_ERR_AUTHOR_UNCLEAR, and STORE_KEEP_NOT_AUTHORED
       without it is STORE_KEEP_INCOMING. */
    STORE_KEEP_AUTHORED,
    STORE_KEEP_NOT_AUTHORED
} StoreConflictKeep;

/* Which of n versions came from this device: counters[i] is this device's counter in version i,
   and version i came from here when that counter is higher than in at least one other version,
   so this device wrote something that version lacks (decision:2026-11-22-plan29-stop-and-ask).
   out_local gets n flags. */
void store_versions_from_device(const unsigned long long *counters, size_t n, bool *out_local);

/* One version of a conflict, as the failure of a keep-by-authorship lists it. */
typedef struct {
    char *id;
    char *key; /* NULL: keyless */
    char *updated_at;
    char *updated_by;     /* actor JSON */
    char *version_vector; /* JSON object */
    bool local;
    /* NOLINTNEXTLINE(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers) */
    char pad_[7]; /* explicit tail padding (kept -Wpadded-clean) */
} StoreConflictVersion;

typedef struct {
    StoreConflictVersion *items;
    size_t count;
    size_t local; /* how many came from this device */
} StoreConflictVersions;

/* The versions of one conflict, the stored local snapshot first. Missing id is NOT_FOUND. */
StoreStatus store_conflict_versions(Store *s, long long conflict_id, StoreConflictVersions *out);
void store_conflict_versions_free(StoreConflictVersions *v);

/*
 * Resolve one conflict. --keep both: remint sync_id on concurrent_vv; on
 * key/hash clash keep incoming sync_id (keyless if slot taken). Unions
 * incoming VV into survivor(s). *out_entries / *out_count are post-accept
 * snapshots (1 or 2); caller frees each then the array. Missing id → NOT_FOUND.
 */
StoreStatus store_conflict_accept(Store *s, long long conflict_id, StoreConflictKeep keep,
                                  const char *now, Entry **out_entries, size_t *out_count);

/*
 * Rebuild the search index (E4.14). quick_check runs on the base tables first.
 * A failure is STORE_ERR_SQLITE, class corrupt, fts_only false. Rebuild runs in
 * one transaction, then integrity-check. *out_entries is COUNT(*) of entries,
 * every bin. Never repairs on its own (E4.10).
 */
StoreStatus store_repair_search_index(Store *s, size_t *out_entries);

/* The bins one export writes, indexed by StoreBin (decision:plan22-export-bin-flags). */
typedef struct {
    bool in[STORE_BIN_DELETED + 1];
} StoreExportBins;

/* One live link of an export (006 E6.3): the stored ends, as memory ids. */
typedef struct {
    char *from;
    char *to;
    char *kind; /* related | supersedes | cites (the schema CHECK) */
    char *created_at;
    char *updated_at;
} StoreExportLink;

typedef struct {
    char *brain_id;
    int schema; /* PRAGMA user_version */
    char pad_[4];
    Entry *entries; /* the exported bins, by created_at then id */
    size_t nentries;
    size_t counts[STORE_BIN_DELETED + 1]; /* exported memories per bin */
    StoreExportLink *links; /* live links with both ends exported, by from, to, kind */
    size_t nlinks;
    SettingExportRow *settings; /* brain rows, tombstones included, by key */
    size_t nsettings;
} StoreExportSnapshot;

/*
 * Everything one export writes, read in one transaction (plan 22). A memory's
 * bin is store_bin_of at now. A link is exported when it is not tombstoned and
 * both ends are exported. Release with store_export_snapshot_free.
 */
StoreStatus store_export_snapshot(Store *s, StoreExportBins bins, const char *now,
                                  StoreExportSnapshot *out);
void store_export_snapshot_free(StoreExportSnapshot *snap);

/* One outbox row, in rowid order (plan 35). The strings are heap copies.
   recipients is the H-4.2 array; the dispatcher stores backoff on each item.
   The table gains no column. */
typedef struct {
    long long rowid;
    char *event_id;
    char *type;
    char *payload;
    char *recipients;
    char *created_at;
} StoreOutboxRow;

/* Every row, oldest rowid first. *out is heap (store_outbox_free). */
StoreStatus store_outbox_list(Store *s, StoreOutboxRow **out, size_t *n);
void store_outbox_free(StoreOutboxRow *rows, size_t n);
StoreStatus store_outbox_set_recipients(Store *s, const char *event_id, const char *recipients);
StoreStatus store_outbox_delete(Store *s, const char *event_id);

/*
 * Test-only fault injection (compiled when REMEMBER_TEST_HOOKS is defined).
 * fail_after: number of successful allocs/prepares before the next fails;
 * use 0 to fail the immediate next call. Pass -1 to disable.
 */
#ifdef REMEMBER_TEST_HOOKS
void store_test_fail_alloc_after(int n);
void store_test_fail_prepare_after(int n);
void store_test_fail_step_after(int n);
void store_test_fail_exec_after(int n);
/* Report SQLITE_SCHEMA from exec (concurrent-DDL simulation for the SCHEMA
   retry); same countdown convention as the other hooks. Pass -1 to disable. */
void store_test_fail_exec_schema_after(int n);
/* Fail the next sidecar rename when n > 0. Pass 0 to clear. */
void store_test_fail_sidecar_rename(int n);
/* Fail store_sqlite_library_init while n > 0. Pass 0 to clear. */
void store_test_fail_sqlite_library_init(int n);
/*
 * Read-only probes for the E4.7 mapping (stage 3 coverage: the class table,
 * the extended-name table, the cannot_open reason, and the message clamp).
 * Pure functions of their inputs; they touch no database.
 */
StoreErrorClass store_test_classify_extended(int extended);
const char *store_test_sqlite_name(int extended);
StoreOpenReason store_test_derive_reason(int extended, int sys_errno);
void store_test_copy_message(StoreError *out, const char *msg);
void store_test_capture_null(StoreError *out);
/* SQLITE_DBCONFIG_DEFENSIVE on s's connection: 1 on, 0 off, -1 for NULL. */
int store_test_defensive(const Store *s);
/* How many full table scans the per-memory reads of the event flush plan (EXPLAIN QUERY PLAN):
   0 when both find their rows by an index. -1 when s has no event tables or the plan fails. */
int store_test_event_read_scans(const Store *s);
#endif

#endif /* REMEMBER_STORE_H */
