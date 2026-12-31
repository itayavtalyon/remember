#ifndef REMEMBER_DIAG_H
#define REMEMBER_DIAG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

#include "plugin_trust.h"
#include "store.h"

/*
 * Closed error-code catalog (design log 006, E4.3). One string per code.
 * Warning codes are a separate catalog (E4.6, amended by D5).
 */

typedef enum {
    DIAG_USAGE = 0,
    DIAG_NOT_FOUND,
    DIAG_DATABASE,
    DIAG_OUT_OF_MEMORY,
    DIAG_INTERNAL,
    DIAG_INVALID_QUERY,
    DIAG_KEY_CONFLICT,
    DIAG_BODY_CONFLICT,
    DIAG_WRONG_BIN, /* exit 3: the row is in another bin than the command asked for */
    DIAG_NOT_SINGLE_DEVICE,
    DIAG_SELF_LINK,
    DIAG_CYCLE,
    DIAG_SOURCE_TOO_OLD,
    DIAG_UNIQUE_TAKEN,
    DIAG_STALE,
    DIAG_NEWER_DATABASE,
    DIAG_UNSUPPORTED_DATABASE,
    DIAG_IMPORT_PARSE,
    DIAG_BUSY,
    DIAG_READ_ONLY,
    DIAG_DISK_FULL,
    DIAG_CANNOT_OPEN,
    DIAG_NOT_A_DATABASE,
    DIAG_CORRUPT,
    DIAG_IO_ERROR,
    DIAG_SCHEMA_TOO_NEW,
    DIAG_INVALID_ARGUMENT,
    /* ST-3.6. Appended so the E4.3 order stays put. */
    DIAG_SYNC_CREDENTIAL_UNAVAILABLE,
    /* C-03. Appended so the E4.3 order stays put. */
    DIAG_SETTING_UNKNOWN,
    /* Plan 20 stage 6. Appended so the E4.3 order stays put. */
    DIAG_SETTING_INVALID_VALUE,
    DIAG_SETTING_OUT_OF_RANGE,
    DIAG_SETTING_SCOPE_MISMATCH,
    DIAG_QUOTA_EXCEEDED,
    DIAG_CONFIRMATION_REQUIRED,
    DIAG_SETTING_FROM_HOOK,
    /* Plan 29, R29-1 (decision:2026-11-12-copy-batch-final): the handle API's own failures. */
    DIAG_UNKNOWN_REQUEST_TYPE,
    DIAG_HANDLE_BUSY,
    DIAG_CANCELLED,
    /* Plan 33. Appended so the E4.3 order stays put. */
    DIAG_PLUGIN_APPROVAL_REQUIRED, /* C-15, exit 5 */
    DIAG_HOOK_APPROVAL_REQUIRED,   /* exit 5; no approved wording yet, C-15's words are printed */
    DIAG_PLUGIN_APPROVAL_DENIED,   /* C-16, exit 1 */
    DIAG_PLUGIN_UNTRUSTED,         /* C-17 as an error: settings set enabled true, exit 1 */
    /* Plan 34. */
    DIAG_PLUGIN_MANIFEST_INVALID, /* the parser's sentence */
    DIAG_PLUGIN_UNSUPPORTED,      /* C-23 as an error: plugin hook and folder plugin add */
    /* Plan 35. */
    DIAG_PLUGIN_RUN_FORBIDDEN,  /* C-01: a hook may not run this command */
    DIAG_PLUGIN_NOT_RERUNNABLE, /* C-22 */
    DIAG_CODE_COUNT
} DiagCode;

/* Code token ("usage"), or NULL when code is outside the catalog. */
const char *diag_code_name(DiagCode code);

/* True and writes *out when name is exactly one catalog token. */
bool diag_code_from_name(const char *name, DiagCode *out);

/* The code's error.fix sentence; NULL for usage (built from the command) and
   for a code outside the catalog. */
const char *diag_code_fix(DiagCode code);

/* Warning codes (E4.6 + D5). Not members of the error catalog. */
typedef enum {
    DIAG_WARN_RAW_QUERY_IGNORED = 0,
    DIAG_WARN_DEPRECATED_FLAG,
    DIAG_WARN_SYNCED_FOLDER,
    DIAG_WARN_SETTING_INVALID,
    DIAG_WARN_FLAG_MEANING_CHANGED,     /* --trash, one release (M-23) */
    DIAG_WARN_UNKNOWN_FIELD,            /* C-35, once per file or stdin */
    DIAG_WARN_SETTING_IMPORT_SKIPPED,   /* C-12 */
    DIAG_WARN_SCHEMA_TOO_NEW_READ_ONLY, /* R27b-1: a newer brain opened read only */
    DIAG_WARN_BRAIN_ID_CLONED,          /* C-38: a copy of a listed brain got its own id */
    DIAG_WARN_BRAIN_MISSING,            /* C-01: a listed path has no brain */
    DIAG_WARN_PLUGIN_UNSUPPORTED,       /* C-23: a write needed a program this build cannot start */
    DIAG_WARN_SWEEP_FAILED,             /* plan 32: the expiry sweep after a command failed */
    DIAG_WARN_BRAINS_JSON_UNREADABLE,   /* plan 26: an open could not read brains.json */
    DIAG_WARN_PLUGIN_UNTRUSTED,         /* C-17, plan 33: the code changed, so it did not run */
    DIAG_WARN_PLUGIN_MISSING,           /* C-19, plan 34 */
    DIAG_WARN_PLUGIN_LOOP_HALTED,       /* H-5.6, plan 34 clears it; plan 35 raises it */
    DIAG_WARN_PLUGIN_NOT_INSTALLED,     /* plan 34: plugin remove of a name that is not installed */
    DIAG_WARN_IMPORT_ENTRY_SKIPPED,     /* plan 23a: a folder entry that is not read as text */
    DIAG_WARN_PLUGIN_PREFLIGHT_FAILED,  /* C-20 */
    DIAG_WARN_PLUGIN_DISPATCH_FAILED,   /* C-21 */
    DIAG_WARN_PLUGIN_ACTION_TIMEOUT,    /* C-30, plugin rerun only */
    DIAG_WARN_PLUGIN_ACTION_FAILED,     /* C-31, plugin rerun only */
    DIAG_WARN_COUNT
} DiagWarning;

const char *diag_warning_name(DiagWarning code);
bool diag_warning_from_name(const char *name, DiagWarning *out);

/*
 * Report one error.
 * Plain: "remember: <message>\n" on the error stream.
 * JSON (between diag_json_begin and diag_json_end): buffers
 * {"code","message","fix","retryable"} for the envelope and writes nothing.
 * message is the plain text without the "remember: " prefix (E4.4); fix is
 * the code's (usage: the command's help); retryable is true for busy,
 * io_error and out_of_memory. Only the first error of a run is kept. NULL
 * message is empty. Returns 0, or -1 when code is outside the catalog or the
 * write fails.
 */
int diag_error(DiagCode code, const char *message);

/* message and fix are named so the two sentences cannot be swapped.
   Plain prints message, a space, and fix. JSON keeps them split and uses
   fix instead of the catalog sentence. */
typedef struct {
    const char *message;
    const char *fix;
} DiagSplit;

int diag_error_split(DiagCode code, DiagSplit split);

/* diag_error with an explicit fix. NULL fix uses the catalog sentence.
   Plain joins message and fix. JSON uses this fix and still writes retryable. */
int diag_error_fix(DiagCode code, const char *message, const char *fix);

/* diag_error_fix, but the plain line stays the message alone and the fix is only in the JSON
   envelope: a command whose plain line is a legacy token (wrong_bin from the store statuses). */
int diag_error_json_fix(DiagCode code, const char *message, const char *fix);

/* One string member of a JSON "detail" object. */
typedef struct {
    const char *name;
    const char *value;
} DiagDetailField;

/* diag_error_fix plus a JSON "detail" object. Plain joins message and fix.
   An empty fix is not a second sentence. nfields 0 writes no detail. */
int diag_error_detail(DiagCode code, const char *message, const char *fix,
                      const DiagDetailField *fields, size_t nfields);

/* diag_error_split with a JSON "detail" that is the given text, one object the caller wrote
   (a member that is an array, which DiagDetailField cannot hold). Plain: message, a space, fix,
   and no detail. -1 when code is outside the catalog, detail_json is NULL or the write fails. */
int diag_error_detail_json(DiagCode code, DiagSplit split, const char *detail_json);

/*
 * Write one SQLite failure (E4.8 text, E4.9 detail). code is one of the eight
 * SQLite codes (busy, read_only, disk_full, cannot_open, not_a_database,
 * corrupt, io_error, database); detail carries the captured failure (never
 * NULL, class never NONE); path is the brain path or NULL (emitted absolute
 * per D7, only for the six codes E4.9 names; a path that will not absolutize
 * is omitted). Plain: "remember: database error: <cause> (<SQLITE_NAME>).
 * <fix>" (database: "remember: database error (<SQLITE_NAME>). Try again. If
 * it keeps happening, report the details from --json."). JSON: the E4.4
 * message, the E4.8 fix as "fix", plus "detail" (sqlite_code, sqlite_extended, sqlite_name,
 * sqlite_message always; errno only non-zero; path only for the six codes;
 * reason cannot_open only; fts_only corrupt only). Returns 0, or -1 when the
 * code is not a SQLite code, detail is unusable, or the write fails.
 */
int diag_error_sqlite(DiagCode code, const StoreError *detail, const char *path);

/* A failed write of an export file (plan 22). reason is NULL except for
   cannot_open. */
typedef struct {
    const char *path; /* absolute (D7) */
    const char *reason;
    int sys_errno;
    char pad_[4]; /* explicit tail padding (kept -Wpadded-clean) */
} DiagFileDetail;

/*
 * Write one file error (decision:plan22-export-file-error-copy). Plain:
 * "remember: <message> <fix>". JSON: message, fix, retryable, and detail
 * {errno, path, reason} in the E4.9 order, reason only when not NULL.
 * Returns 0, or -1 when code is outside the catalog or the write fails.
 */
int diag_error_file(DiagCode code, DiagSplit split, DiagFileDetail detail);

/*
 * Write one warning. Plain: "remember: warning: <message>\n" (Itay
 * 2026-10-15; amends E4.6 "note:" and D5), except raw_query_ignored, which is
 * "remember: warning: raw query ignored: <message>\n" (E2.3). JSON: buffers
 * {"code","message"} as one item of the envelope's warnings; message is the
 * <text> without "warning: ". NULL message is empty. deprecated_flag and
 * synced_folder print even when the command then fails (Itay 2026-10-15);
 * raw_query_ignored is called only by a search that succeeds (E4.6).
 * Returns -1 when code is outside the warning catalog or the write fails.
 */
int diag_warning(DiagWarning code, const char *message);

/*
 * A warning with its next step (E3 B, decision:2026-11-12-e3-warnings-have-fix-field).
 * Plain: "remember: warning: <message> <fix>\n". JSON: {"code","message","fix"}, then
 * "detail", string members in the given order, when nfields is not 0. A NULL or empty fix
 * prints no second sentence. Returns -1 like diag_warning, or when fields is NULL and
 * nfields is not 0.
 */
int diag_warning_split_detail(DiagWarning code, DiagSplit split, const DiagDetailField *fields,
                              size_t nfields);

/* The longest cli_version the newer-brain notice holds (remember_app.c checks
   REMEMBER_VERSION against it). */
enum { DIAG_CLI_VERSION_MAX = 64 };

/*
 * R27b-1 (decision:2026-11-12-copy-batch-final) and R27b-2
 * (decision:2026-11-14-copy-r27b-2-r27b-3-approved): a brain from a newer remember.
 * Neither line has a command. brain_schema_version and cli_schema_version are
 * schema numbers. min_reader_version and cli_version are app versions, and only
 * a brain newer by min_reader_version (gap.by_min_reader) carries them: its line
 * names the two versions, or none when gap.min_reader is "" (masked).
 * The warning is schema_too_new_read_only (message, fix, detail) for a read
 * command. The error is schema_too_new with the same message, fix and detail,
 * for a write. cli_version is the string `remember --version` prints, at most
 * DIAG_CLI_VERSION_MAX bytes (the message buffer is sized for it). Each returns
 * -1 when the notice cannot be written.
 */
int diag_schema_too_new_warning(StoreSchemaGap gap, const char *cli_version);
int diag_schema_too_new_error(StoreSchemaGap gap, const char *cli_version);

/*
 * C-38 and C-01 (decision:2026-11-12-copy-batch-e3b-warning-splits, entries 27 and
 * 4): brain_id_cloned names the copy's real path and its new id; brain_missing
 * names a listed path that has no brain. Each has a message and a fix. The path
 * is any length and may hold control bytes: the plain line masks them, JSON
 * escapes them. Each returns -1 when the warning cannot be written.
 */
int diag_brain_id_cloned(const char *path, const char *new_id);
int diag_brain_missing(const char *path);

/* decision:open-2026-11-15-brains-json-unreadable-copy: a read-write open found brains.json
   unreadable, so it records nothing and checks no copies. path is the file; control bytes in it
   are masked in the plain line and escaped in JSON. -1 when the warning cannot be written. */
int diag_brains_json_unreadable(const char *path);

/*
 * C-23 and E3B-1 entry 15 (decision:2026-11-12-copy-batch-e3b-warning-splits): a write was saved,
 * and a hook or plugin that matched it did not run, because this build cannot start programs
 * (REMEMBER_PROCESSES off, H-0.7). message and fix are the approved words. -1 when the warning
 * cannot be written.
 */
int diag_plugin_unsupported(void);

/*
 * C-15 and C-16 (plan 33): the outcome of plugin_trust_confirm or plugin_trust_allow as an error.
 * NO_CALLBACK is plugin_approval_required (hook_approval_required for a hook; no approved wording
 * exists for it, so it prints C-15's: decision:open-2026-11-22-plan33-hook-approval-copy) and
 * exits 5; DENIED is plugin_approval_denied for either kind and exits 1. command is what the
 * person runs in a terminal. name and command are echoed whole: the plain line masks control
 * bytes and JSON escapes them. Returns the exit code (REMEMBER_CONFIRM or REMEMBER_ERR); any
 * other status prints nothing and returns -1, so the caller reports it.
 */
int diag_plugin_approval(PluginTrustStatus status, PluginTrustKind kind, const char *name,
                         const char *command);

/*
 * C-17 (plan 33, decision:2026-11-12-copy-batch-e3b-warning-splits entry 11): the code of
 * plugin "name" changed since it was allowed, so it did not run. The plugin_untrusted warning
 * (plan 35 and 36 print it) and the plugin_untrusted error (settings set enabled true,
 * decision:2026-11-22-plan33-enable-guard-error) say the same two sentences. Each returns -1
 * when the notice cannot be written; the error returns REMEMBER_ERR's 1 on success so the
 * command can return it.
 */
int diag_plugin_untrusted_warning(const char *name);
int diag_plugin_untrusted_error(const char *name);

/* C-19 (plan 34). message: plugin "<name>" is turned on for this brain but isn't installed.
   The brain's setting "plugin.<name>.enabled" is still there.
   fix: Install it with 'remember plugin add <folder>'. */
int diag_plugin_missing(const char *name);

/* no plugin "<name>", fix: Run 'remember plugin list' to see installed plugins. (Story Weaver,
   2026-12-20, item 11). Exit code is the caller's. */
int diag_plugin_not_found(const char *name);

/* `plugin hook` of a name that is installed, as a plugin or a hook
   (decision:open-2026-12-20-pr92-hook-replaces-plugin, A; settled copy).
   message: "<name>" is already installed, so this hook didn't replace it.
   fix: To replace it, run 'remember plugin remove <name>' to uninstall it, then run this command
   again. */
int diag_plugin_hook_exists(const char *name);

/* plugin hook NAME when plugins/NAME exists but is not a plugin folder (P34-21;
   decision:2026-12-24-pr92-stray-entry-wording).
   message: "plugins/<name>" is there, but it isn't a plugin folder.
   fix: Move or delete "plugins/<name>", then try again.
   Code invalid_argument. */
int diag_plugin_hook_stray(const char *name);

/* H-5.6, the locked line. event_id is the rerun id in the fix. -1 when it cannot be written. */
int diag_plugin_loop_halted(const char *name, const char *event_id);

/* P34-01. Exit 0; --strict makes it 4. */
int diag_plugin_not_installed(const char *name);

/* C-01. command is the refused command words. Returns REMEMBER_ERR, or -1. */
int diag_plugin_run_forbidden(const char *command);

/* C-22. Returns REMEMBER_ERR, or -1. */
int diag_plugin_not_rerunnable(const char *name, const char *event_id);

/* C-20. kind_word is hook or plugin. missing: the path doesn't exist. Otherwise it isn't
   executable. */
int diag_plugin_preflight_failed(const char *kind_word, const char *name, const char *path,
                                 bool missing);

/* C-21. The fix is the approved P35-02 sentence. */
int diag_plugin_dispatch_failed(void);

/* C-30. name is plugin/action. The fix is the approved P35-03 sentence. */
int diag_plugin_action_timeout(const char *name);

/* C-31. name is the plugin. */
int diag_plugin_action_failed(const char *name);

/* The sweep of this brain failed (plan 32). The wording is a draft until Story Weaver words it
   (decision:open-2026-11-18-plan32-sweep-failed-copy). path is the brain's path. */
int diag_sweep_failed(const char *path);

/* An import folder entry that was not read (plan 23a, decision:2026-12-22-markdown-import-any-
   readable-entry). name is the entry's path inside the folder; reason is symlink, device,
   directory or other. The wording is approved (COPY-PENDING.md). */
typedef struct {
    const char *name;
    const char *reason;
} DiagEntrySkipped;

int diag_import_entry_skipped(DiagEntrySkipped entry);

/* path NULL is stdin. name is the unknown field. */
typedef struct {
    const char *path;
    const char *name;
} DiagUnknownField;

/*
 * A database path of "-" (--db, REMEMBER_DB or default-db): usage error with message as given
 * (REMEMBER_DB_DASH_ERR) and the settled fix. Returns 0, or -1 when the error cannot be written.
 */
int diag_db_path_dash(const char *message);

/*
 * An import source remember cannot import: a device such as /dev/zero, a folder or a socket for
 * --from-json; anything but a regular file for --from-db. Error code import_parse; wording C-45
 * (COPY-PENDING.md). Returns 0, or -1 when the error cannot be written.
 */
int diag_import_not_regular(void);

/*
 * C-35. Warn once for this path, or once for stdin. The caller keeps reading.
 * Plain is the file line or the stdin line. JSON code is unknown_field.
 * detail is field, then where (the path, or stdin). Returns -1 when name is
 * NULL or the warning cannot be written. A later field in the same file or
 * stream returns 0 and prints nothing.
 */
int diag_unknown_field(DiagUnknownField field);

/*
 * Plain stderr line "remember: <message>\n" that is neither an error nor a
 * warning (the settings more-pages line). No code, no JSON, not counted as a
 * warning. Returns -1 when the write fails.
 */
int diag_notice(const char *message);

/* Zero the warning count and the once-per-file set at the start of remember_run. */
void diag_warnings_reset(void);

/* Warnings written since the reset, plain and JSON. */
size_t diag_warning_count(void);

/* --json state for one remember_run, between diag_json_begin and diag_json_end.
   Deliberately mutable; one call at a time (see diag_json_begin). */
typedef struct {
    FILE *warnings; /* comma-joined warning objects */
    char *warnings_buf;
    size_t warnings_len;
    size_t nwarnings;
    FILE *error; /* the first error object */
    char *error_buf;
    size_t error_len;
    const char *command; /* names the usage fix; NULL before a command is known */
    bool on;
    bool has_error;
    /* NOLINTNEXTLINE(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers) */
    char pad_[6]; /* explicit tail padding (kept -Wpadded-clean) */
} JsonNotices;

/* All of this thread's diagnostics: the JSON buffers, the warning count and the unknown-field set.
   diag_state_save moves them here and leaves the thread clean; diag_state_restore ends whatever
   ran since and puts them back. A call a host callback makes on the thread of a running call runs
   between the two (remember_api.c), so the running call keeps its own. */
typedef struct {
    JsonNotices json;
    char **unknown_paths;
    size_t unknown_npaths;
    size_t warning_count;
    bool unknown_stdin;
    /* NOLINTNEXTLINE(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers) */
    char pad_[7]; /* explicit tail padding (kept -Wpadded-clean) */
} DiagSaved;

void diag_state_save(DiagSaved *saved);
void diag_state_restore(const DiagSaved *saved);

/*
 * --json for one remember_run: from diag_json_begin to diag_json_end, errors
 * and warnings are buffered for the stdout envelope, and nothing goes to the
 * error stream (JE-2.8). command names the usage fix ("get" gives "Run
 * 'remember get --help' ..."); NULL when no command is known. Returns -1 when
 * the buffers cannot be made (out of memory); diag stays in plain mode, and
 * the caller still calls diag_json_end.
 * The buffers are per thread, like the appio streams, so two handles can run at once.
 */
int diag_json_begin(const char *command);

/* True when this run buffered an error. */
bool diag_json_has_error(void);

/* "error":{...}, the run's first error. -1 when a write fails. */
int diag_json_write_error(FILE *out);

/* ,"warnings":[...] when any warning was buffered; nothing otherwise. -1 when a write fails. */
int diag_json_write_warnings(FILE *out);

/* Frees the buffers and returns to plain mode. Safe when not begun. */
void diag_json_end(void);

#endif /* REMEMBER_DIAG_H */
