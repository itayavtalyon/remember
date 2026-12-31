#include "diag.h"

#include "appio.h"
#include "exit_codes.h"
#include "normalize.h"
#include "output.h"
#include "store.h"
#include "util.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
static _Thread_local JsonNotices g_json;

/* Survives diag_json_end so --strict can see a warning after the envelope is written.
   Deliberately mutable; one call at a time (reset at remember_run). */
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
static _Thread_local size_t g_warning_count;

/* Paths that already warned unknown_field. stdin is the separate flag.
   Deliberately mutable; one call at a time (reset with the warning count). */
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
static _Thread_local char **g_unknown_paths;

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
static _Thread_local size_t g_unknown_npaths;

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
static _Thread_local bool g_unknown_stdin;

/* E4.3 order. One token per code; diag_code_name / diag_code_from_name share it. */
static const char *const k_error_codes[DIAG_CODE_COUNT] = {
    [DIAG_USAGE] = "usage",
    [DIAG_NOT_FOUND] = "not_found",
    [DIAG_DATABASE] = "database",
    [DIAG_OUT_OF_MEMORY] = "out_of_memory",
    [DIAG_INTERNAL] = "internal",
    [DIAG_INVALID_QUERY] = "invalid_query",
    [DIAG_KEY_CONFLICT] = "key_conflict",
    [DIAG_BODY_CONFLICT] = "body_conflict",
    [DIAG_WRONG_BIN] = "wrong_bin",
    [DIAG_NOT_SINGLE_DEVICE] = "not_single_device",
    [DIAG_SELF_LINK] = "self_link",
    [DIAG_CYCLE] = "cycle",
    [DIAG_SOURCE_TOO_OLD] = "source_too_old",
    [DIAG_UNIQUE_TAKEN] = "unique_taken",
    [DIAG_STALE] = "stale",
    [DIAG_NEWER_DATABASE] = "newer_database",
    [DIAG_UNSUPPORTED_DATABASE] = "unsupported_database",
    [DIAG_IMPORT_PARSE] = "import_parse",
    [DIAG_BUSY] = "busy",
    [DIAG_READ_ONLY] = "read_only",
    [DIAG_DISK_FULL] = "disk_full",
    [DIAG_CANNOT_OPEN] = "cannot_open",
    [DIAG_NOT_A_DATABASE] = "not_a_database",
    [DIAG_CORRUPT] = "corrupt",
    [DIAG_IO_ERROR] = "io_error",
    [DIAG_SCHEMA_TOO_NEW] = "schema_too_new",
    [DIAG_INVALID_ARGUMENT] = "invalid_argument",
    [DIAG_SYNC_CREDENTIAL_UNAVAILABLE] = "sync_credential_unavailable",
    [DIAG_SETTING_UNKNOWN] = "setting_unknown",
    [DIAG_SETTING_INVALID_VALUE] = "setting_invalid_value",
    [DIAG_SETTING_OUT_OF_RANGE] = "setting_out_of_range",
    [DIAG_SETTING_SCOPE_MISMATCH] = "setting_scope_mismatch",
    [DIAG_QUOTA_EXCEEDED] = "quota_exceeded",
    [DIAG_CONFIRMATION_REQUIRED] = "confirmation_required",
    [DIAG_SETTING_FROM_HOOK] = "setting_from_hook",
    [DIAG_UNKNOWN_REQUEST_TYPE] = "unknown_request_type",
    [DIAG_HANDLE_BUSY] = "handle_busy",
    [DIAG_CANCELLED] = "cancelled",
    [DIAG_PLUGIN_APPROVAL_REQUIRED] = "plugin_approval_required",
    [DIAG_HOOK_APPROVAL_REQUIRED] = "hook_approval_required",
    [DIAG_PLUGIN_APPROVAL_DENIED] = "plugin_approval_denied",
    [DIAG_PLUGIN_UNTRUSTED] = "plugin_untrusted",
    [DIAG_PLUGIN_MANIFEST_INVALID] = "plugin_manifest_invalid",
    [DIAG_PLUGIN_UNSUPPORTED] = "plugin_unsupported",
    [DIAG_PLUGIN_RUN_FORBIDDEN] = "plugin_run_forbidden",
    [DIAG_PLUGIN_NOT_RERUNNABLE] = "plugin_not_rerunnable",
};

/* error.fix per code (decision:plan21-error-fix-drafts-c42). The SQLite codes
   take their E4.8 fix in diag_error_sqlite; their rows here serve a non-SQLite
   failure under the same code. schema_too_new and not_found are locked text (C-01,
   JSON-STYLE); the rest are C-42 drafts. usage is built from the command in usage_fix. wrong_bin's
   row is a draft that no command prints (decision:open-2026-11-18-plan32-wrong-bin-fix-copy): each
   caller passes the fix of its own case
   (decision:2026-11-18-plan32-grill-sweep-warning-and-wrong-bin; wrong_bin_fix in
   commands_common.c). */
static const char *const k_fix[DIAG_CODE_COUNT] = {
    [DIAG_NOT_FOUND] = "Run 'remember list' to see keys.",
    [DIAG_WRONG_BIN] = "Check which list the memory is in: live, expired, or the Trash.",
    [DIAG_DATABASE] = "Try again. If it keeps happening, report the details from --json.",
    [DIAG_OUT_OF_MEMORY] = "Close other apps to free memory, then try again.",
    [DIAG_INTERNAL] = "This is a bug in remember. Report it with the command you ran.",
    [DIAG_INVALID_QUERY] = "Check the search words, or put the query in double quotes.",
    [DIAG_KEY_CONFLICT] = "Pick another key, or rekey the other memory first.",
    [DIAG_BODY_CONFLICT] = "Change the text, or update the memory that already has it.",
    [DIAG_NOT_SINGLE_DEVICE] = "Delete it instead; it stays in the Trash and syncs as deleted.",
    [DIAG_SELF_LINK] = "Link two different memories.",
    [DIAG_CYCLE] = "Remove the link that closes the loop, then try again.",
    [DIAG_SOURCE_TOO_OLD] = "Open the source brain once with this remember, then import it.",
    [DIAG_UNIQUE_TAKEN] = "Rekey or delete the memory that holds the key or text, then try again.",
    [DIAG_STALE] = "Read the memory again, then retry the change.",
    [DIAG_NEWER_DATABASE] = "Upgrade remember, then try again.",
    [DIAG_UNSUPPORTED_DATABASE] = "Open the brain with the remember that made it, and export it.",
    [DIAG_IMPORT_PARSE] = "Check the import source, then try again.",
    [DIAG_BUSY] = "Wait a moment and try again.",
    [DIAG_READ_ONLY] = "Give yourself write permission on the brain file and its folder.",
    [DIAG_DISK_FULL] = "Free some space and try again.",
    [DIAG_CANNOT_OPEN] = "Check that the folder exists and that you can read and write it.",
    [DIAG_NOT_A_DATABASE] = "Point --db at a remember brain.",
    [DIAG_CORRUPT] = "Copy the file somewhere safe, then restore a backup.",
    [DIAG_IO_ERROR] = "Check the disk or drive, then try again.",
    [DIAG_SCHEMA_TOO_NEW] = "Upgrade remember to make changes.",
    /* Draft, not approved copy. Plan 21 stage 2b. */
    [DIAG_INVALID_ARGUMENT] = "Run 'remember list' again without --cursor.",
    /* Locked, 007 ST-3.6. One sentence wrapped at the column limit. */
    [DIAG_SYNC_CREDENTIAL_UNAVAILABLE] =
        // NOLINTNEXTLINE(bugprone-suspicious-missing-comma)
    "Check the helper, or set remember.sync.credential_helper to env and export "
    "REMEMBER_SYNC_TOKEN.",
    /* Locked, C-03. */
    [DIAG_SETTING_UNKNOWN] = "Run 'remember settings list' to see all settings.",
    /* Catalog fallbacks. Settings commands pass the C-05..C-11 sentence. */
    [DIAG_SETTING_INVALID_VALUE] =
        "Write it in plain digits, like 200, with no sign, leading zero, \"_\", or exponent.",
    [DIAG_SETTING_OUT_OF_RANGE] = "Set a value from the minimum to the maximum.",
    [DIAG_SETTING_SCOPE_MISMATCH] = "Run the command again with --scope brain, or without --scope.",
    [DIAG_QUOTA_EXCEEDED] = "Reset settings you don't need with 'remember settings reset'.",
    [DIAG_CONFIRMATION_REQUIRED] = "Run the command again with --yes to confirm.",
    [DIAG_SETTING_FROM_HOOK] = "Change them yourself in a terminal or in Settings.",
    /* R29-1, approved 2026-11-12. */
    [DIAG_UNKNOWN_REQUEST_TYPE] =
        "Check the request type, or update remember if the type is newer than this build.",
    [DIAG_HANDLE_BUSY] = "Wait for that call to finish, or open a second handle.",
    [DIAG_CANCELLED] = "Call again if you still want it to run.",
    /* Catalog fallbacks: every caller passes the C-15, C-16 or C-17 fix of its own command or
       plugin (decision:open-2026-11-22-plan33-hook-approval-copy). Drafts, never printed. */
    [DIAG_PLUGIN_APPROVAL_REQUIRED] = "Run the command in your own terminal.",
    [DIAG_HOOK_APPROVAL_REQUIRED] = "Run the command in your own terminal.",
    [DIAG_PLUGIN_APPROVAL_DENIED] = "Run the command again and type the name to allow it.",
    [DIAG_PLUGIN_UNTRUSTED] = "Run 'remember plugin trust' with the plugin's name to review the "
                              "changes and allow it again.",
    /* Callers pass the parser's fix, or C-23. These rows are the fallback. */
    [DIAG_PLUGIN_MANIFEST_INVALID] = "Fix plugin.json and try again.",
    [DIAG_PLUGIN_UNSUPPORTED] = "Use a build of remember that can start programs.",
    [DIAG_PLUGIN_RUN_FORBIDDEN] = "Run it yourself in a terminal.",
    [DIAG_PLUGIN_NOT_RERUNNABLE] = "Run 'remember plugin log' to see its runs.",
};

/* cppcheck-suppress staticFunction ; public API (diag.h); remember_run */
const char *diag_code_fix(DiagCode code)
{
    size_t index = (size_t)code;

    if (index >= (size_t)DIAG_CODE_COUNT) {
        return NULL;
    }
    return k_fix[index];
}

/* decision:plan21-retryable-codes */
static bool code_retryable(DiagCode code)
{
    if (code == DIAG_BUSY || code == DIAG_IO_ERROR || code == DIAG_OUT_OF_MEMORY ||
        code == DIAG_HANDLE_BUSY) {
        return true;
    }
    return false;
}

static const char *const k_warning_codes[DIAG_WARN_COUNT] = {
    [DIAG_WARN_RAW_QUERY_IGNORED] = "raw_query_ignored",
    [DIAG_WARN_DEPRECATED_FLAG] = "deprecated_flag",
    [DIAG_WARN_SYNCED_FOLDER] = "synced_folder",
    [DIAG_WARN_SETTING_INVALID] = "setting_invalid",
    [DIAG_WARN_FLAG_MEANING_CHANGED] = "flag_meaning_changed",
    [DIAG_WARN_UNKNOWN_FIELD] = "unknown_field",
    [DIAG_WARN_SETTING_IMPORT_SKIPPED] = "setting_import_skipped",
    [DIAG_WARN_SCHEMA_TOO_NEW_READ_ONLY] = "schema_too_new_read_only",
    [DIAG_WARN_BRAIN_ID_CLONED] = "brain_id_cloned",
    [DIAG_WARN_BRAIN_MISSING] = "brain_missing",
    [DIAG_WARN_PLUGIN_UNSUPPORTED] = "plugin_unsupported",
    [DIAG_WARN_SWEEP_FAILED] = "sweep_failed",
    [DIAG_WARN_BRAINS_JSON_UNREADABLE] = "brains_json_unreadable",
    [DIAG_WARN_PLUGIN_UNTRUSTED] = "plugin_untrusted",
    [DIAG_WARN_PLUGIN_MISSING] = "plugin_missing",
    [DIAG_WARN_PLUGIN_LOOP_HALTED] = "plugin_loop_halted",
    [DIAG_WARN_PLUGIN_NOT_INSTALLED] = "plugin_not_installed",
    [DIAG_WARN_IMPORT_ENTRY_SKIPPED] = "import_entry_skipped",
    [DIAG_WARN_PLUGIN_PREFLIGHT_FAILED] = "plugin_preflight_failed",
    [DIAG_WARN_PLUGIN_DISPATCH_FAILED] = "plugin_dispatch_failed",
    [DIAG_WARN_PLUGIN_ACTION_TIMEOUT] = "plugin_action_timeout",
    [DIAG_WARN_PLUGIN_ACTION_FAILED] = "plugin_action_failed",
};

/* Plain line lead per warning. E2.3 gives raw_query_ignored its own words; the
   JSON message stays the bare text. */
static const char *const k_warning_plain_prefix[DIAG_WARN_COUNT] = {
    [DIAG_WARN_RAW_QUERY_IGNORED] = "warning: raw query ignored: ",
    [DIAG_WARN_DEPRECATED_FLAG] = "warning: ",
    [DIAG_WARN_SYNCED_FOLDER] = "warning: ",
    [DIAG_WARN_SETTING_INVALID] = "warning: ",
    [DIAG_WARN_FLAG_MEANING_CHANGED] = "warning: ",
    [DIAG_WARN_UNKNOWN_FIELD] = "warning: ",
    [DIAG_WARN_SETTING_IMPORT_SKIPPED] = "warning: ",
    [DIAG_WARN_SCHEMA_TOO_NEW_READ_ONLY] = "warning: ",
    [DIAG_WARN_BRAIN_ID_CLONED] = "warning: ",
    [DIAG_WARN_BRAIN_MISSING] = "warning: ",
    [DIAG_WARN_PLUGIN_UNSUPPORTED] = "warning: ",
    [DIAG_WARN_SWEEP_FAILED] = "warning: ",
    [DIAG_WARN_BRAINS_JSON_UNREADABLE] = "warning: ",
    [DIAG_WARN_PLUGIN_UNTRUSTED] = "warning: ",
    [DIAG_WARN_PLUGIN_MISSING] = "warning: ",
    [DIAG_WARN_PLUGIN_LOOP_HALTED] = "warning: ",
    [DIAG_WARN_PLUGIN_NOT_INSTALLED] = "warning: ",
    [DIAG_WARN_IMPORT_ENTRY_SKIPPED] = "warning: ",
    [DIAG_WARN_PLUGIN_PREFLIGHT_FAILED] = "warning: ",
    [DIAG_WARN_PLUGIN_DISPATCH_FAILED] = "warning: ",
    [DIAG_WARN_PLUGIN_ACTION_TIMEOUT] = "warning: ",
    [DIAG_WARN_PLUGIN_ACTION_FAILED] = "warning: ",
};

static const char *catalog_name(const char *const *names, size_t count, size_t index)
{
    if (index >= count) {
        return NULL;
    }
    return names[index];
}

static bool catalog_from_name(const char *const *names, size_t count, const char *name, size_t *out)
{
    size_t i = 0;

    if (name == NULL || out == NULL) {
        return false;
    }
    for (i = 0; i < count; i++) {
        if (strcmp(names[i], name) == 0) {
            *out = i;
            return true;
        }
    }
    return false;
}

/* cppcheck-suppress staticFunction ; public API (diag.h); used by tests */
const char *diag_code_name(DiagCode code)
{
    return catalog_name(k_error_codes, (size_t)DIAG_CODE_COUNT, (size_t)code);
}

bool diag_code_from_name(const char *name, DiagCode *out)
{
    size_t index = 0;

    if (out == NULL) {
        return false;
    }
    if (!catalog_from_name(k_error_codes, (size_t)DIAG_CODE_COUNT, name, &index)) {
        return false;
    }
    *out = (DiagCode)index;
    return true;
}

/* cppcheck-suppress staticFunction ; public API (diag.h); used by tests */
const char *diag_warning_name(DiagWarning code)
{
    return catalog_name(k_warning_codes, (size_t)DIAG_WARN_COUNT, (size_t)code);
}

bool diag_warning_from_name(const char *name, DiagWarning *out)
{
    size_t index = 0;

    if (out == NULL) {
        return false;
    }
    if (!catalog_from_name(k_warning_codes, (size_t)DIAG_WARN_COUNT, name, &index)) {
        return false;
    }
    *out = (DiagWarning)index;
    return true;
}

static const char *message_or_empty(const char *message)
{
    return message != NULL ? message : "";
}

/* One plain or JSON notice. plain_prefix is "" for errors and starts "warning: " for warnings. */
typedef struct {
    const char *json_kind;
    const char *plain_prefix;
    const char *code;
    const char *message;
    const char *fix;               /* NULL: catalog or usage fix. Else this sentence. */
    const DiagDetailField *fields; /* JSON detail members; NULL when none */
    size_t nfields;
    const char *detail_json; /* instead of fields: the whole detail object, as JSON text */
    DiagCode error_code;     /* errors only: picks fix and retryable */
    bool json_fix_only;      /* the plain line is the message alone; the fix is for JSON */
    bool plain_stop;         /* the plain line ends the message with a full stop when it has none */
    char pad_[2];            /* explicit tail padding (kept -Wpadded-clean) */
} Notice;

/* {"code":C,"message":M; the caller adds the rest and closes the object. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
static int write_json_notice_head(FILE *err, const char *code, const char *message)
{
    if (fputs("{\"code\":", err) < 0) {
        return -1;
    }
    if (output_json_string(err, code) != 0) {
        return -1;
    }
    if (fputs(",\"message\":", err) < 0) {
        return -1;
    }
    if (output_json_string(err, message) != 0) {
        return -1;
    }
    return 0;
}

/* ,"detail":{"<name>":"<value>",...} in the given order; nothing when n is 0.
   A NULL value is null. */
static int write_json_detail_fields(FILE *err, const DiagDetailField *fields, size_t n)
{
    size_t i = 0;

    if (n == 0U) {
        return 0;
    }
    if (fputs(",\"detail\":{", err) < 0) {
        return -1;
    }
    for (i = 0; i < n; i++) {
        if (i > 0U && fputc(',', err) == EOF) {
            return -1;
        }
        if (output_json_string(err, fields[i].name) != 0 || fputc(':', err) == EOF) {
            return -1;
        }
        /* A NULL value is JSON null (007 ST-8.4: a bad_shape row's absent key). */
        if (fields[i].value == NULL ? fputs("null", err) < 0
                                    : output_json_string(err, fields[i].value) != 0) {
            return -1;
        }
    }
    if (fputc('}', err) == EOF) {
        return -1;
    }
    return 0;
}

/* The usage fix names the command's help when a command is known. */
enum { USAGE_FIX_BUF = 96 };
static const char *usage_fix(char *buf, size_t cap)
{
    if (g_json.command == NULL) {
        return "Run 'remember --help' to see the commands.";
    }
    (void)snprintf(buf, cap, "Run 'remember %s --help' to see how to use it.", g_json.command);
    return buf;
}

/* ,"fix":F,"retryable":B */
static int write_fix_retryable(FILE *fp, const char *fix, DiagCode code)
{
    if (fputs(",\"fix\":", fp) < 0 || output_json_string(fp, fix) != 0) {
        return -1;
    }
    if (code_retryable(code)) {
        return fputs(",\"retryable\":true", fp) < 0 ? -1 : 0;
    }
    return fputs(",\"retryable\":false", fp) < 0 ? -1 : 0;
}

/* The stream for this notice: the error slot (NULL once taken: the first
   failure is the cause, later ones are dropped) or the next warnings item. */
static FILE *json_slot(bool is_error, bool *dropped)
{
    *dropped = false;
    if (is_error) {
        if (g_json.has_error) {
            *dropped = true;
            return NULL;
        }
        g_json.has_error = true;
        return g_json.error;
    }
    if (g_json.nwarnings > 0U && fputc(',', g_json.warnings) == EOF) {
        return NULL;
    }
    g_json.nwarnings++;
    return g_json.warnings;
}

static int write_json_notice(Notice notice, const char *message)
{
    char buf[USAGE_FIX_BUF];
    bool is_error = strcmp(notice.json_kind, "error") == 0;
    bool dropped = false;
    FILE *fp = json_slot(is_error, &dropped);

    if (dropped) {
        return 0;
    }
    if (fp == NULL || write_json_notice_head(fp, notice.code, message) != 0) {
        return -1;
    }
    if (is_error) {
        const char *fix = notice.fix;

        if (fix == NULL) {
            fix = notice.error_code == DIAG_USAGE ? usage_fix(buf, sizeof(buf))
                                                  : k_fix[notice.error_code];
        }
        if (write_fix_retryable(fp, fix, notice.error_code) != 0) {
            return -1;
        }
    } else if (notice.fix != NULL &&
               (fputs(",\"fix\":", fp) < 0 || output_json_string(fp, notice.fix) != 0)) {
        /* E3 B: a warning may carry a fix beside its message. */
        return -1;
    }
    if (write_json_detail_fields(fp, notice.fields, notice.nfields) != 0) {
        return -1;
    }
    if (notice.detail_json != NULL &&
        (fputs(",\"detail\":", fp) < 0 || fputs(notice.detail_json, fp) < 0)) {
        return -1;
    }
    return fputc('}', fp) == EOF ? -1 : 0;
}

static int write_notice(Notice notice)
{
    FILE *err = app_err();
    const char *message = message_or_empty(notice.message);
    int rc = 0;

    if (g_json.on) {
        rc = write_json_notice(notice, message);
    } else if (fprintf(err, "remember: %s", notice.plain_prefix) < 0 ||
               output_text_human(err, message, false) != 0 ||
               (notice.plain_stop && message[0] != '\0' && message[strlen(message) - 1U] != '.' &&
                fputc('.', err) == EOF) ||
               (notice.fix != NULL && notice.fix[0] != '\0' && !notice.json_fix_only &&
                (fputc(' ', err) == EOF || output_text_human(err, notice.fix, false) != 0)) ||
               fputc('\n', err) == EOF) {
        /* decision:plan17a-plain-notice-one-line: an echoed token cannot split the
           line or drive the terminal. JSON escapes the same bytes above. */
        rc = -1;
    }
    if (rc == 0 && strcmp(notice.json_kind, "warning") == 0) {
        g_warning_count++;
    }
    return rc;
}

static const char k_unknown_file[] =
    "\"%s\" has a field remember doesn't know, \"%s\". The rest of the file was read.";
static const char k_unknown_stream[] =
    "stdin has a field remember doesn't know, \"%s\". The rest of the input was read.";
static const char k_unknown_file_fix[] =
    "Remove that field, or update remember if the file came from a newer version.";
static const char k_unknown_stream_fix[] =
    "Remove that field, or update remember if the input came from a newer version.";

static void unknown_fields_reset(void)
{
    size_t i = 0U;

    for (i = 0U; i < g_unknown_npaths; i++) {
        free(g_unknown_paths[i]);
    }
    free((void *)g_unknown_paths);
    g_unknown_paths = NULL;
    g_unknown_npaths = 0U;
    g_unknown_stdin = false;
}

void diag_state_save(DiagSaved *saved)
{
    *saved = (DiagSaved){.json = g_json,
                         .unknown_paths = g_unknown_paths,
                         .unknown_npaths = g_unknown_npaths,
                         .warning_count = g_warning_count,
                         .unknown_stdin = g_unknown_stdin,
                         .pad_ = {0}};
    g_json = (JsonNotices){0};
    g_unknown_paths = NULL;
    g_unknown_npaths = 0U;
    g_warning_count = 0U;
    g_unknown_stdin = false;
}

void diag_state_restore(const DiagSaved *saved)
{
    diag_json_end();
    unknown_fields_reset();
    g_json = saved->json;
    g_unknown_paths = saved->unknown_paths;
    g_unknown_npaths = saved->unknown_npaths;
    g_warning_count = saved->warning_count;
    g_unknown_stdin = saved->unknown_stdin;
}

static bool unknown_field_seen(const char *path)
{
    size_t i = 0U;

    if (path == NULL) {
        return g_unknown_stdin;
    }
    for (i = 0U; i < g_unknown_npaths; i++) {
        if (strcmp(g_unknown_paths[i], path) == 0) {
            return true;
        }
    }
    return false;
}

static void unknown_field_mark(const char *path)
{
    size_t n = 0U;
    char *copy = NULL;
    char **grown = NULL;

    if (path == NULL) {
        g_unknown_stdin = true;
        return;
    }
    n = strlen(path);
    copy = (char *)malloc(n + 1U);
    if (copy == NULL) {
        return;
    }
    memcpy(copy, path, n + 1U);
    grown = (char **)realloc((void *)g_unknown_paths, (g_unknown_npaths + 1U) * sizeof(*grown));
    if (grown == NULL) {
        free(copy);
        return;
    }
    grown[g_unknown_npaths] = copy;
    g_unknown_paths = grown;
    g_unknown_npaths++;
}

/* The C-35 sentence, without the warning prefix. path NULL is the stdin line. The field name is
   JSON-escaped in the line, for every caller (decision:2026-11-15-plan25-review-grill, G2 A);
   detail.field stays raw, and the JSON writer escapes it. */
static char *unknown_field_message(DiagUnknownField field)
{
    char *name = text_json_escaped(field.name);
    char *buf = NULL;

    if (name == NULL) {
        return NULL;
    }
    if (field.path != NULL) {
        buf = str_fmt(k_unknown_file, field.path, name);
    } else {
        buf = str_fmt(k_unknown_stream, name);
    }
    free(name);
    return buf;
}

void diag_warnings_reset(void)
{
    g_warning_count = 0U;
    unknown_fields_reset();
}

size_t diag_warning_count(void)
{
    return g_warning_count;
}

int diag_error_split(DiagCode code, DiagSplit split)
{
    const char *name = diag_code_name(code);

    if (name == NULL) {
        return -1;
    }
    return write_notice((Notice){
        .json_kind = "error",
        .plain_prefix = "",
        .code = name,
        .message = split.message,
        .fix = split.fix,
        .error_code = code,
    });
}

int diag_error(DiagCode code, const char *message)
{
    return diag_error_fix(code, message, NULL);
}

/* cppcheck-suppress staticFunction ; public API (diag.h) */
int diag_error_fix(DiagCode code, const char *message, const char *fix)
{
    return diag_error_detail(code, message, fix, NULL, 0U);
}

int diag_error_json_fix(DiagCode code, const char *message, const char *fix)
{
    const char *name = diag_code_name(code);

    if (name == NULL) {
        return -1;
    }
    return write_notice((Notice){.json_kind = "error",
                                 .plain_prefix = "",
                                 .code = name,
                                 .message = message,
                                 .fix = fix,
                                 .error_code = code,
                                 .json_fix_only = true});
}

int diag_error_detail(DiagCode code, const char *message, const char *fix,
                      const DiagDetailField *fields, size_t nfields)
{
    const char *name = diag_code_name(code);

    if (name == NULL || (fields == NULL && nfields > 0U)) {
        return -1;
    }
    return write_notice((Notice){
        .json_kind = "error",
        .plain_prefix = "",
        .code = name,
        .message = message,
        .fix = fix,
        .fields = fields,
        .nfields = nfields,
        .error_code = code,
    });
}

int diag_error_detail_json(DiagCode code, DiagSplit split, const char *detail_json)
{
    const char *name = diag_code_name(code);

    if (name == NULL || detail_json == NULL) {
        return -1;
    }
    return write_notice((Notice){
        .json_kind = "error",
        .plain_prefix = "",
        .code = name,
        .message = split.message,
        .fix = split.fix,
        .detail_json = detail_json,
        .error_code = code,
    });
}

int diag_notice(const char *message)
{
    return fprintf(app_err(), "remember: %s\n", message) < 0 ? -1 : 0;
}

int diag_warning(DiagWarning code, const char *message)
{
    return diag_warning_split_detail(code, (DiagSplit){.message = message, .fix = NULL}, NULL, 0U);
}

/* The one writer of a warning. Plain: "remember: warning: <message> <fix>". JSON:
   {"code","message","fix","detail"}. */
int diag_warning_split_detail(DiagWarning code, DiagSplit split, const DiagDetailField *fields,
                              size_t nfields)
{
    const char *name = diag_warning_name(code);

    if (name == NULL || (fields == NULL && nfields > 0U)) {
        return -1;
    }
    return write_notice((Notice){
        .json_kind = "warning",
        .plain_prefix = k_warning_plain_prefix[code],
        .code = name,
        .message = split.message,
        .fix = split.fix,
        .fields = fields,
        .nfields = nfields,
        /* decision:open-2026-11-16-raw-query-ignored-plain-line-join B: SQLite's own text has no
           full stop, so the plain line adds one before the fix. The JSON message stays bare. */
        .plain_stop = code == DIAG_WARN_RAW_QUERY_IGNORED,
    });
}

/* The message of a warning that holds a caller's path: measured, then printed. */
int diag_brain_id_cloned(const char *path, const char *new_id)
{
    static const char k_message[] =
        "brain \"%s\" looks like a copy of another brain, so it got its own new id, %s. The "
        "original keeps the old id. Both now sync and run hooks as separate brains.";
    char *message = str_fmt(k_message, path, new_id);
    int rc = -1;

    if (message != NULL) {
        rc = diag_warning_split_detail(
            DIAG_WARN_BRAIN_ID_CLONED,
            (DiagSplit){.message = message, .fix = "Run 'remember brain list' to see both."}, NULL,
            0U);
    }
    free(message);
    return rc;
}

int diag_brain_missing(const char *path)
{
    static const char k_message[] = "brain \"%s\" is in the list but isn't on disk.";
    char *message = str_fmt(k_message, path);
    int rc = -1;

    if (message != NULL) {
        rc = diag_warning_split_detail(
            DIAG_WARN_BRAIN_MISSING,
            (DiagSplit){.message = message,
                        .fix = "If you moved it, open it once from its new place. Otherwise run "
                               "'remember brain prune' to remove it from the list."},
            NULL, 0U);
    }
    free(message);
    return rc;
}

int diag_brains_json_unreadable(const char *path)
{
    static const char k_message[] = "can't read brains.json (%s), so remember isn't recording this "
                                    "brain or checking it for copies.";
    char *message = str_fmt(k_message, path);
    int rc = -1;

    if (message != NULL) {
        rc = diag_warning_split_detail(
            DIAG_WARN_BRAINS_JSON_UNREADABLE,
            (DiagSplit){.message = message,
                        .fix = "Fix the file or delete it; remember starts a new one on the next "
                               "command."},
            NULL, 0U);
    }
    free(message);
    return rc;
}

int diag_plugin_approval(PluginTrustStatus status, PluginTrustKind kind, const char *name,
                         const char *command)
{
    char *message = NULL;
    char *fix = NULL;
    DiagCode code = DIAG_PLUGIN_APPROVAL_REQUIRED;
    int rc = -1;

    if (status != PLUGIN_TRUST_NO_CALLBACK && status != PLUGIN_TRUST_DENIED) {
        return -1;
    }
    if (status == PLUGIN_TRUST_NO_CALLBACK) {
        code = kind == PLUGIN_TRUST_KIND_HOOK ? DIAG_HOOK_APPROVAL_REQUIRED
                                              : DIAG_PLUGIN_APPROVAL_REQUIRED;
        message = str_fmt("\"%s\" has to be allowed first, and there's no terminal to ask you in. "
                          "Nothing was installed.",
                          name);
        fix = str_fmt("Run '%s' in your own terminal.", command);
    } else {
        code = DIAG_PLUGIN_APPROVAL_DENIED;
        message = str_fmt("\"%s\" wasn't allowed, so nothing was installed.", name);
        fix = str_fmt("To try again, run '%s' and type \"%s\" to allow it.", command, name);
    }
    if (message != NULL && fix != NULL &&
        diag_error_split(code, (DiagSplit){.message = message, .fix = fix}) == 0) {
        rc = REMEMBER_ERR;
        if (status == PLUGIN_TRUST_NO_CALLBACK) {
            rc = REMEMBER_CONFIRM;
        }
    }
    free(message);
    free(fix);
    return rc;
}

/* C-17, E3B-1 entry 11: the two sentences are the same for the warning and the error. */
static int plugin_untrusted(bool as_error, const char *name)
{
    char *message = str_fmt("\"%s\" changed since you allowed it, so it didn't run.", name);
    char *fix =
        str_fmt("Run 'remember plugin trust %s' to review the changes and allow it again.", name);
    DiagSplit split = {.message = message, .fix = fix};
    int rc = -1;

    if (message != NULL && fix != NULL) {
        if (as_error) {
            rc = diag_error_split(DIAG_PLUGIN_UNTRUSTED, split);
        } else {
            rc = diag_warning_split_detail(DIAG_WARN_PLUGIN_UNTRUSTED, split, NULL, 0U);
        }
    }
    free(message);
    free(fix);
    return rc;
}

int diag_plugin_untrusted_warning(const char *name)
{
    return plugin_untrusted(false, name);
}

int diag_plugin_untrusted_error(const char *name)
{
    return plugin_untrusted(true, name) == 0 ? REMEMBER_ERR : -1;
}

int diag_plugin_missing(const char *name)
{
    char *message = str_fmt("plugin \"%s\" is turned on for this brain but isn't installed. The "
                            "brain's setting \"plugin.%s.enabled\" is still there.",
                            name, name);
    const char *fix = "Install it with 'remember plugin add <folder>'.";
    int rc = -1;

    if (message != NULL) {
        rc = diag_warning_split_detail(DIAG_WARN_PLUGIN_MISSING,
                                       (DiagSplit){.message = message, .fix = fix}, NULL, 0U);
    }
    free(message);
    return rc;
}

int diag_plugin_not_found(const char *name)
{
    char *message = str_fmt("no plugin \"%s\"", name);

    if (message == NULL) {
        return diag_error(DIAG_OUT_OF_MEMORY, "out of memory");
    }
    (void)diag_error_fix(DIAG_NOT_FOUND, message,
                         "Run 'remember plugin list' to see installed plugins.");
    free(message);
    return 0;
}

int diag_plugin_hook_exists(const char *name)
{
    char *message = str_fmt("\"%s\" is already installed, so this hook didn't replace it.", name);
    char *fix = str_fmt("To replace it, run 'remember plugin remove %s' to uninstall it, then "
                        "run this command again.",
                        name);

    if (message == NULL || fix == NULL) {
        free(message);
        free(fix);
        return diag_error(DIAG_OUT_OF_MEMORY, "out of memory");
    }
    (void)diag_error_fix(DIAG_INVALID_ARGUMENT, message, fix);
    free(message);
    free(fix);
    return 0;
}

int diag_plugin_hook_stray(const char *name)
{
    char *message = str_fmt("\"plugins/%s\" is there, but it isn't a plugin folder.", name);
    char *fix = str_fmt("Move or delete \"plugins/%s\", then try again.", name);

    if (message == NULL || fix == NULL) {
        free(message);
        free(fix);
        return diag_error(DIAG_OUT_OF_MEMORY, "out of memory");
    }
    (void)diag_error_fix(DIAG_INVALID_ARGUMENT, message, fix);
    free(message);
    free(fix);
    return 0;
}

int diag_plugin_not_installed(const char *name)
{
    char *message = str_fmt("\"%s\" isn't installed, so there was nothing to remove.", name);
    const char *fix = "Run 'remember plugin list' to see installed plugins.";
    int rc = -1;

    if (message != NULL) {
        rc = diag_warning_split_detail(DIAG_WARN_PLUGIN_NOT_INSTALLED,
                                       (DiagSplit){.message = message, .fix = fix}, NULL, 0U);
    }
    free(message);
    return rc;
}

int diag_plugin_loop_halted(const char *name, const char *event_id)
{
    char *message = str_fmt(
        "\"%s\" was stopped after 100 hook runs in a row set each other off. The write was saved.",
        name);
    char *fix = str_fmt(
        "To run it once more, run 'remember plugin rerun %s %s' within 7 days. To clear this "
        "warning without rerunning, run 'remember plugin status --ack %s'.",
        name, event_id != NULL ? event_id : "", name);
    int rc = -1;

    if (message != NULL && fix != NULL) {
        rc = diag_warning_split_detail(DIAG_WARN_PLUGIN_LOOP_HALTED,
                                       (DiagSplit){.message = message, .fix = fix}, NULL, 0U);
    }
    free(message);
    free(fix);
    return rc;
}


int diag_plugin_run_forbidden(const char *command)
{
    char *message = str_fmt("a hook or plugin can't run \"%s\".", command != NULL ? command : "");
    int rc = -1;

    if (message != NULL &&
        diag_error_split(
            DIAG_PLUGIN_RUN_FORBIDDEN,
            (DiagSplit){.message = message, .fix = "Run it yourself in a terminal."}) == 0) {
        rc = REMEMBER_ERR;
    }
    free(message);
    return rc;
}

int diag_plugin_not_rerunnable(const char *name, const char *event_id)
{
    char *message = str_fmt("\"%s\" has nothing to rerun for event %s.", name != NULL ? name : "",
                            event_id != NULL ? event_id : "");
    char *fix =
        str_fmt("Run 'remember plugin log %s' to see its runs.", name != NULL ? name : "");
    int rc = -1;

    if (message != NULL && fix != NULL &&
        diag_error_split(DIAG_PLUGIN_NOT_RERUNNABLE, (DiagSplit){.message = message, .fix = fix}) ==
            0) {
        rc = REMEMBER_ERR;
    }
    free(message);
    free(fix);
    return rc;
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters,readability-implicit-bool-conversion)
int diag_plugin_preflight_failed(const char *kind_word, const char *name, const char *path,
                                 bool missing)
{
    const char *word = kind_word != NULL ? kind_word : "plugin";
    char *message =
        str_fmt("%s \"%s\" did not start: %s %s.", word, name != NULL ? name : "",
                path != NULL ? path : "", missing ? "doesn't exist" : "isn't executable");
    char *fix = str_fmt("Run 'remember plugin show %s'.", name != NULL ? name : "");
    int rc = -1;

    if (message != NULL && fix != NULL) {
        rc = diag_warning_split_detail(DIAG_WARN_PLUGIN_PREFLIGHT_FAILED,
                                       (DiagSplit){.message = message, .fix = fix}, NULL, 0U);
    }
    free(message);
    free(fix);
    return rc;
}
// NOLINTEND(bugprone-easily-swappable-parameters,readability-implicit-bool-conversion)

int diag_plugin_dispatch_failed(void)
{
    return diag_warning_split_detail(
        DIAG_WARN_PLUGIN_DISPATCH_FAILED,
        (DiagSplit){.message = "the write was saved, but its hooks and plugins didn't run because "
                               "the dispatcher couldn't start.",
                    .fix = "Run 'remember dispatch' to deliver the queued events."},
        NULL, 0U);
}

int diag_plugin_action_timeout(const char *name)
{
    char *message =
        str_fmt("%s didn't answer in time, so it was skipped.", name != NULL ? name : "");
    int rc = -1;

    if (message != NULL) {
        rc = diag_warning_split_detail(DIAG_WARN_PLUGIN_ACTION_TIMEOUT,
                                       (DiagSplit){.message = message,
                                                   .fix = "Raise the action timeout in "
                                                          "plugin.json, then run 'remember plugin "
                                                          "rerun' again."},
                                       NULL, 0U);
    }
    free(message);
    return rc;
}

int diag_plugin_action_failed(const char *name)
{
    char *message = str_fmt("\"%s\" failed.", name != NULL ? name : "");
    char *fix = str_fmt("Run 'remember plugin log %s' to see why.", name != NULL ? name : "");
    int rc = -1;

    if (message != NULL && fix != NULL) {
        rc = diag_warning_split_detail(DIAG_WARN_PLUGIN_ACTION_FAILED,
                                       (DiagSplit){.message = message, .fix = fix}, NULL, 0U);
    }
    free(message);
    free(fix);
    return rc;
}

int diag_plugin_unsupported(void)
{
    return diag_warning_split_detail(
        DIAG_WARN_PLUGIN_UNSUPPORTED,
        (DiagSplit){.message = "the write was saved, but this build of remember can't start "
                               "programs, so its hooks and plugins didn't run.",
                    .fix = "Use a build of remember that can start programs."},
        NULL, 0U);
}

/* The message of a warning that holds a caller's path: measured, then printed. */
int diag_sweep_failed(const char *path)
{
    static const char k_message[] = "the expiry check of brain \"%s\" failed.";
    char *message = str_fmt(k_message, path);
    int rc = -1;

    if (message != NULL) {
        rc = diag_warning_split_detail(
            DIAG_WARN_SWEEP_FAILED,
            (DiagSplit){.message = message, .fix = "It will run again after your next command."},
            NULL, 0U);
    }
    free(message);
    return rc;
}

/* The reason codes and their words (Story Weaver, decision:2026-12-22-pr96-skipped-entry-wording;
   device and not_text settled 2026-12-24, decision:2026-12-24-pr96-not-text-wording).
   A reason that is not listed reads as the device sentence, which also covers sockets and
   vanished entries. */
enum { ENTRY_SKIPPED_DEVICE = 2 }; /* the row for a reason that is not listed */

static const struct {
    const char *reason;
    const char *because;
} k_entry_skipped[] = {
    {"symlink", "a symlink, and remember doesn't follow symlinks"},
    {"directory", "a folder"},
    {"device", "not a file, folder, or symlink that remember can import"},
    {"not_text", "not text that remember can read"},
};

int diag_import_entry_skipped(DiagEntrySkipped entry)
{
    static const char k_message[] = "\"%s\" was skipped because it is %s.";
    const DiagDetailField detail[] = {
        {.name = "entry", .value = entry.name},
        {.name = "reason", .value = entry.reason},
    };
    size_t row = ENTRY_SKIPPED_DEVICE;
    char *message = NULL;
    int rc = -1;
    size_t i = 0;

    for (i = 0; i < sizeof k_entry_skipped / sizeof k_entry_skipped[0]; i++) {
        if (strcmp(entry.reason, k_entry_skipped[i].reason) == 0) {
            row = i;
        }
    }
    message = str_fmt(k_message, entry.name, k_entry_skipped[row].because);
    if (message != NULL) {
        rc = diag_warning_split_detail(DIAG_WARN_IMPORT_ENTRY_SKIPPED,
                                       (DiagSplit){.message = message, .fix = NULL}, detail,
                                       sizeof detail / sizeof detail[0]);
    }
    free(message);
    return rc;
}

/* R27b-1 and R27b-2. The same two sentences open the warning and the error,
   then one of three endings. */
#define NEWER_BRAIN_OPENING                                                                        \
    "this brain was made by a newer version of remember, so it is read-only here. You can still "  \
    "read and export it."
#define NEWER_BRAIN_BY_VERSION " This brain needs remember %s or later; this is remember %s."
enum {
    SCHEMA_MESSAGE_BUF = 384,
    SCHEMA_NUMBER_BUF = 16,
    SCHEMA_FIELDS = 4,
    SCHEMA_FIELDS_BY_SCHEMA = 2
};
/* The longest ending: two versions at their caps. The R27b-1 ending holds two
   ints and is shorter. */
_Static_assert(sizeof(NEWER_BRAIN_OPENING NEWER_BRAIN_BY_VERSION) + STORE_VERSION_TEXT_MAX +
                       DIAG_CLI_VERSION_MAX <=
                   SCHEMA_MESSAGE_BUF,
               "the R27b-2 message does not fit its buffer");

/* The text and the detail members of one notice. fields points into this
   struct and into *gap, so build it in place and do not copy it. */
typedef struct {
    char message[SCHEMA_MESSAGE_BUF];
    char brain[SCHEMA_NUMBER_BUF];
    char cli[SCHEMA_NUMBER_BUF];
    DiagDetailField fields[SCHEMA_FIELDS];
    size_t nfields;
} SchemaTooNewText;

static void schema_too_new_text(const StoreSchemaGap *gap, const char *cli_version,
                                SchemaTooNewText *out)
{
    (void)snprintf(out->brain, sizeof(out->brain), "%d", gap->brain_schema);
    (void)snprintf(out->cli, sizeof(out->cli), "%d", gap->cli_schema);
    out->fields[0] = (DiagDetailField){"brain_schema_version", out->brain};
    out->fields[1] = (DiagDetailField){"cli_schema_version", out->cli};
    out->fields[2] = (DiagDetailField){"min_reader_version", gap->min_reader};
    out->fields[3] = (DiagDetailField){"cli_version", cli_version};
    out->nfields = SCHEMA_FIELDS;
    if (!gap->by_min_reader) {
        out->nfields = SCHEMA_FIELDS_BY_SCHEMA;
        (void)snprintf(out->message, sizeof(out->message),
                       NEWER_BRAIN_OPENING
                       " This brain uses schema %d; this remember reads up to schema %d.",
                       gap->brain_schema, gap->cli_schema);
    } else if (gap->min_reader[0] != '\0') {
        (void)snprintf(out->message, sizeof(out->message),
                       NEWER_BRAIN_OPENING NEWER_BRAIN_BY_VERSION, gap->min_reader, cli_version);
    } else {
        (void)snprintf(out->message, sizeof(out->message), "%s", NEWER_BRAIN_OPENING);
    }
}

int diag_schema_too_new_warning(StoreSchemaGap gap, const char *cli_version)
{
    SchemaTooNewText text;

    schema_too_new_text(&gap, cli_version, &text);
    return write_notice((Notice){
        .json_kind = "warning",
        .plain_prefix = k_warning_plain_prefix[DIAG_WARN_SCHEMA_TOO_NEW_READ_ONLY],
        .code = k_warning_codes[DIAG_WARN_SCHEMA_TOO_NEW_READ_ONLY],
        .message = text.message,
        .fix = k_fix[DIAG_SCHEMA_TOO_NEW],
        .fields = text.fields,
        .nfields = text.nfields,
    });
}

int diag_schema_too_new_error(StoreSchemaGap gap, const char *cli_version)
{
    SchemaTooNewText text;

    schema_too_new_text(&gap, cli_version, &text);
    return diag_error_detail(DIAG_SCHEMA_TOO_NEW, text.message, k_fix[DIAG_SCHEMA_TOO_NEW],
                             text.fields, text.nfields);
}

int diag_db_path_dash(const char *message)
{
    return diag_error_split(
        DIAG_USAGE,
        (DiagSplit){.message = message,
                    .fix = "Give a file path for the brain instead, because remember does not "
                           "read or write a brain through stdin or stdout."});
}

int diag_import_not_regular(void)
{
    return diag_error_fix(DIAG_IMPORT_PARSE, "the import source isn't a file remember can import.",
                          "Pass a file. --from-json can also read a pipe.");
}

/* cppcheck-suppress staticFunction ; public API (diag.h); used by tests and later readers */
int diag_unknown_field(DiagUnknownField field)
{
    const char *where = field.path != NULL ? field.path : "stdin";
    const DiagDetailField detail[] = {
        {.name = "field", .value = field.name},
        {.name = "where", .value = where},
    };
    char *message = NULL;
    int rc = 0;

    if (field.name == NULL) {
        return -1;
    }
    if (unknown_field_seen(field.path)) {
        return 0;
    }
    message = unknown_field_message(field);
    if (message == NULL) {
        return -1;
    }
    rc = diag_warning_split_detail(
        DIAG_WARN_UNKNOWN_FIELD,
        (DiagSplit){.message = message,
                    .fix = field.path != NULL ? k_unknown_file_fix : k_unknown_stream_fix},
        detail, sizeof detail / sizeof detail[0]);
    free(message);
    if (rc != 0) {
        return rc;
    }
    /* A missed mark can warn again. The line was already written, so the read continues. */
    unknown_field_mark(field.path);
    return 0;
}

/* E4.8 cause + fix per SQLite code. corrupt with fts_only uses the repair
   line below instead of the base row. database has no cause (own text). */
typedef struct {
    const char *cause;
    const char *fix;
} SqliteAdvice;

static const SqliteAdvice k_sqlite_advice[DIAG_CODE_COUNT] = {
    [DIAG_BUSY] =
        {"the brain is locked by another process",
         "Wait a moment and try again. Another app or a terminal may be using this brain."},
    [DIAG_READ_ONLY] =
        {"the brain is read-only",
         "Give yourself write permission on the brain file and its folder, or move the brain to "
         "a writable folder."},
    [DIAG_DISK_FULL] = {"disk is full", "Free some space and try again."},
    [DIAG_CANNOT_OPEN] = {"cannot open the brain file",
                          "Check that the folder exists and that you can read and write it."},
    [DIAG_NOT_A_DATABASE] = {"the file is not a remember database",
                             "Point --db at a remember brain, or move this file away."},
    [DIAG_CORRUPT] =
        {"the brain file is damaged",
         "Copy the file somewhere safe before anything else, then restore a backup, "
         "or recover what can be read with `remember --db NEW.db import --from-db COPY`."},
    [DIAG_IO_ERROR] = {"the disk reported a read or write error",
                       "Check the disk or drive, then try again."},
};

/* E4.8 corrupt + fts_only row (stage 6 sets fts_only). */
static const SqliteAdvice k_sqlite_fts_advice = {
    "the search index is damaged",
    "Run `remember repair search-index`. Your memories are not affected.",
};

static bool sqlite_code_valid(DiagCode code)
{
    if (code == DIAG_BUSY || code == DIAG_READ_ONLY || code == DIAG_DISK_FULL ||
        code == DIAG_CANNOT_OPEN || code == DIAG_NOT_A_DATABASE || code == DIAG_CORRUPT ||
        code == DIAG_IO_ERROR || code == DIAG_DATABASE) {
        return true;
    }
    return false;
}

/* E4.9: only these six codes carry the absolute brain path. */
static bool sqlite_code_has_path(DiagCode code)
{
    if (code == DIAG_READ_ONLY || code == DIAG_DISK_FULL || code == DIAG_CANNOT_OPEN ||
        code == DIAG_NOT_A_DATABASE || code == DIAG_CORRUPT || code == DIAG_IO_ERROR) {
        return true;
    }
    return false;
}

/* E4.7 reason names; NONE is the specified catch-all ("else other"). */
static const char *const k_open_reasons[] = {
    [STORE_REASON_NONE] = "other",      [STORE_REASON_PERMISSION] = "permission",
    [STORE_REASON_MISSING] = "missing", [STORE_REASON_IS_DIRECTORY] = "is_directory",
    [STORE_REASON_OTHER] = "other",
};

/* The import --from-db source failed, not the brain (Itay 2026-10-15): the
   causes a read-only source can hit name the source. Others keep the base row. */
static const char k_source_fix[] = "Check the --from-db path.";
static const SqliteAdvice k_source_advice[DIAG_CODE_COUNT] = {
    [DIAG_BUSY] = {"the import source is locked by another process", k_source_fix},
    [DIAG_CANNOT_OPEN] = {"cannot open the import source", k_source_fix},
    [DIAG_NOT_A_DATABASE] = {"the import source is not a remember database", k_source_fix},
    [DIAG_CORRUPT] = {"the import source is damaged", k_source_fix},
};

/* database has no cause; its fix is the E4.8 "Try again" sentence. */
static const char k_database_fix[] =
    "Try again. If it keeps happening, report the details from --json.";

/* E4.8 cause/fix for code, or NULL for database. corrupt + fts_only is the repair row. */
static const SqliteAdvice *sqlite_advice(DiagCode code, const StoreError *detail)
{
    if (code == DIAG_DATABASE) {
        return NULL;
    }
    if (detail->import_source && k_source_advice[code].cause != NULL) {
        return &k_source_advice[code];
    }
    if (code == DIAG_CORRUPT && detail->fts_only) {
        return &k_sqlite_fts_advice;
    }
    return &k_sqlite_advice[code];
}

/* Every part is bounded (cause < 50, sqlite_name < STORE_SQLITE_NAME_LEN, fix
   < 140), so one stack line holds the longest E4.8 text. */
enum { SQLITE_LINE_BUF = 512 };

/* E4.9 detail members in E4.9 order: sqlite_code, sqlite_extended, sqlite_name,
   sqlite_message always; then the code-gated members. The fix is error.fix
   (plan 21), no longer a detail member. abs_path is NULL when omitted. */
static int write_sqlite_required(FILE *err, const StoreError *detail)
{
    if (fprintf(err, ",\"detail\":{\"sqlite_code\":%d,\"sqlite_extended\":%d", detail->sqlite_code,
                detail->sqlite_extended) < 0) {
        return -1;
    }
    if (fputs(",\"sqlite_name\":", err) < 0) {
        return -1;
    }
    if (output_json_string(err, detail->sqlite_name) != 0) {
        return -1;
    }
    if (fputs(",\"sqlite_message\":", err) < 0) {
        return -1;
    }
    return output_json_string(err, detail->sqlite_message);
}

/* E4.7 reason names; an out-of-range reason can never come from the store and
   is the specified catch-all ("else other"). */
static const char *open_reason_name(StoreOpenReason reason)
{
    size_t index = (size_t)reason;

    if (index >= sizeof(k_open_reasons) / sizeof(k_open_reasons[0])) {
        return "other";
    }
    return k_open_reasons[index];
}

static int write_cannot_open_reason(FILE *err, const StoreError *detail)
{
    if (fputs(",\"reason\":", err) < 0) {
        return -1;
    }
    if (output_json_string(err, open_reason_name(detail->reason)) != 0) {
        return -1;
    }
    return 0;
}

static int write_corrupt_fts_only(FILE *err, const StoreError *detail)
{
    if (detail->fts_only) {
        if (fputs(",\"fts_only\":true", err) < 0) {
            return -1;
        }
    } else {
        if (fputs(",\"fts_only\":false", err) < 0) {
            return -1;
        }
    }
    return 0;
}

static int write_sqlite_optional(FILE *err, DiagCode code, const StoreError *detail,
                                 const char *abs_path)
{
    if (detail->sys_errno != 0) {
        if (fprintf(err, ",\"errno\":%d", detail->sys_errno) < 0) {
            return -1;
        }
    }
    if (abs_path != NULL) {
        if (fputs(",\"path\":", err) < 0) {
            return -1;
        }
        if (output_json_string(err, abs_path) != 0) {
            return -1;
        }
    }
    if (code == DIAG_CANNOT_OPEN) {
        if (write_cannot_open_reason(err, detail) != 0) {
            return -1;
        }
    }
    if (code == DIAG_CORRUPT) {
        if (write_corrupt_fts_only(err, detail) != 0) {
            return -1;
        }
    }
    if (fputs("}", err) < 0) {
        return -1;
    }
    return 0;
}

static int write_sqlite_detail(FILE *err, DiagCode code, const StoreError *detail,
                               const char *abs_path)
{
    if (write_sqlite_required(err, detail) != 0) {
        return -1;
    }
    return write_sqlite_optional(err, code, detail, abs_path);
}

/* cppcheck-suppress staticFunction ; public API (diag.h); used by tests */
int diag_error_sqlite(DiagCode code, const StoreError *detail, const char *path)
{
    const char *name = NULL;
    const SqliteAdvice *advice = NULL;
    const char *fix = k_database_fix;
    char line[SQLITE_LINE_BUF];
    char absolute[REMEMBER_PATH_MAX];
    const char *abs_path = NULL;
    FILE *err = NULL;

    if (!sqlite_code_valid(code) || detail == NULL || detail->error_class == STORE_ERROR_NONE) {
        return -1;
    }
    name = diag_code_name(code);
    advice = sqlite_advice(code, detail);
    if (advice != NULL) {
        fix = advice->fix;
    }
    if (!g_json.on) {
        /* E4.8 plain line: cause, extended name, fix. */
        if (advice == NULL) {
            (void)snprintf(line, sizeof(line), "database error (%s). %s", detail->sqlite_name, fix);
        } else {
            (void)snprintf(line, sizeof(line), "database error: %s (%s). %s", advice->cause,
                           detail->sqlite_name, fix);
        }
        return write_notice((Notice){
            .json_kind = "error",
            .plain_prefix = "",
            .code = name,
            .message = line,
            .error_code = code,
        });
    }
    /* JSON (Itay 2026-10-15, amends E4.4 for SQLite codes): a short message;
       the E4.8 fix is error.fix (plan 21). */
    if (advice == NULL) {
        (void)snprintf(line, sizeof(line), "database error");
    } else {
        (void)snprintf(line, sizeof(line), "database error: %s", advice->cause);
    }
    /* D7: only an absolute path is emitted; a path that will not absolutize
       is omitted rather than emitted relative. */
    if (sqlite_code_has_path(code) && path != NULL &&
        util_absolute_path(path, absolute, sizeof(absolute)) == 0) {
        abs_path = absolute;
    }
    if (g_json.has_error) {
        return 0; /* the first failure is the cause */
    }
    g_json.has_error = true;
    err = g_json.error;
    if (write_json_notice_head(err, name, line) != 0 || write_fix_retryable(err, fix, code) != 0 ||
        write_sqlite_detail(err, code, detail, abs_path) != 0) {
        return -1;
    }
    return fputc('}', err) == EOF ? -1 : 0;
}

static int write_file_detail(FILE *err, DiagFileDetail detail)
{
    if (fprintf(err, ",\"detail\":{\"errno\":%d,\"path\":", detail.sys_errno) < 0 ||
        output_json_string(err, detail.path) != 0) {
        return -1;
    }
    if (detail.reason != NULL &&
        (fputs(",\"reason\":", err) < 0 || output_json_string(err, detail.reason) != 0)) {
        return -1;
    }
    return fputc('}', err) == EOF ? -1 : 0;
}

int diag_error_file(DiagCode code, DiagSplit split, DiagFileDetail detail)
{
    const char *name = diag_code_name(code);
    FILE *err = NULL;

    if (name == NULL) {
        return -1;
    }
    if (!g_json.on) {
        return diag_error_split(code, split);
    }
    if (g_json.has_error) {
        return 0; /* the first failure is the cause */
    }
    g_json.has_error = true;
    err = g_json.error;
    if (write_json_notice_head(err, name, split.message) != 0 ||
        write_fix_retryable(err, split.fix, code) != 0 || write_file_detail(err, detail) != 0) {
        return -1;
    }
    return fputc('}', err) == EOF ? -1 : 0;
}

/* cppcheck-suppress staticFunction ; public API (diag.h); remember_run */
int diag_json_begin(const char *command)
{
    diag_json_end();
    g_json.warnings = open_memstream(&g_json.warnings_buf, &g_json.warnings_len);
    g_json.error = open_memstream(&g_json.error_buf, &g_json.error_len);
    if (g_json.warnings == NULL || g_json.error == NULL) {
        /* still plain mode; the caller's diag_json_end frees what opened */
        return -1;
    }
    g_json.command = command;
    g_json.on = true;
    return 0;
}

/* cppcheck-suppress staticFunction ; public API (diag.h); remember_run */
bool diag_json_has_error(void)
{
    return g_json.has_error;
}

/* Flushing a memstream makes its buffer and length current. */
static int flush_notices(FILE *fp)
{
    return fflush(fp) != 0 || ferror(fp) != 0 ? -1 : 0;
}

/* cppcheck-suppress staticFunction ; public API (diag.h); remember_run */
int diag_json_write_error(FILE *out)
{
    if (flush_notices(g_json.error) != 0 || fputs("\"error\":", out) < 0 ||
        fwrite(g_json.error_buf, 1U, g_json.error_len, out) != g_json.error_len) {
        return -1;
    }
    return 0;
}

/* cppcheck-suppress staticFunction ; public API (diag.h); remember_run */
int diag_json_write_warnings(FILE *out)
{
    if (g_json.nwarnings == 0U) {
        return 0;
    }
    if (flush_notices(g_json.warnings) != 0 || fputs(",\"warnings\":[", out) < 0 ||
        fwrite(g_json.warnings_buf, 1U, g_json.warnings_len, out) != g_json.warnings_len ||
        fputc(']', out) == EOF) {
        return -1;
    }
    return 0;
}

/* cppcheck-suppress staticFunction ; public API (diag.h); remember_run */
void diag_json_end(void)
{
    if (g_json.warnings != NULL) {
        (void)fclose(g_json.warnings);
    }
    if (g_json.error != NULL) {
        (void)fclose(g_json.error);
    }
    free(g_json.warnings_buf);
    free(g_json.error_buf);
    g_json = (JsonNotices){0};
}
