#include "cli.h"
#include "commands.h"
#include "commands_common.h"
#include "diag.h"

#include "appio.h"
#include "brain_note.h"
#include "exit_codes.h"
#include "fileio.h"
#include "import_read.h"
#include "normalize.h"
#include "output.h"
#include "settings.h"
#include "store.h"
#include "util.h"

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { ORIGIN_MAX = 64 };

/* A heap copy of text[0..n) with a NUL, NULL out of memory. */
static char *label_copy(const char *text, size_t n)
{
    char *out = (char *)malloc(n + 1U);

    if (out == NULL) {
        return NULL;
    }
    memcpy(out, text, n);
    out[n] = '\0';
    return out;
}

/* The import reply: the settings skip warnings (ST-8.3a, the same lines as
   settings import), then the JSON data object or one plain line of counts. */
static int import_write(const Store *s, bool json, const StoreImportResult *r)
{
    if (settings_import_warn_skips(store_settings_registry(s), &r->settings, false) != 0) {
        return -1;
    }
    if (json) {
        return output_import_data(app_out(), r);
    }
    if (fprintf(app_out(),
                "inserted %zu updated %zu unchanged %zu conflicts %zu rejected %zu skipped %zu\n",
                r->inserted, r->updated, r->unchanged, r->nconflicts, r->nrejected,
                r->skipped) < 0) {
        return -1;
    }
    return 0;
}

typedef struct {
    const char *flag;
    const char **slot;
} ImportSource;

/* When arg is one of the --from-* flags, take its path into that slot and
   return true; *rc is REMEMBER_ERR after a usage error (P7: a repeat is one). */
static bool import_take_source(const char *arg, int *i, int argc, const char **argv,
                               const ImportSource *sources, size_t n, int *rc)
{
    size_t k = 0;

    for (k = 0; k < n; k++) {
        if (strcmp(arg, sources[k].flag) == 0) {
            TakeValue taken = take_value(i, argc, argv, NULL);

            *rc = REMEMBER_ERR;
            if (taken.rc != 0) {
                err_fmt(DIAG_USAGE, "%s requires a path", arg);
            } else if (*sources[k].slot != NULL) {
                err_fmt(DIAG_USAGE, "duplicate %s", arg);
            } else {
                *sources[k].slot = taken.value;
                *rc = 0;
            }
            return true;
        }
    }
    return false;
}

/* The settings skip warnings, then the reply; frees the result. */
static int import_reply(const Store *s, bool json, StoreImportResult *result)
{
    int rc = import_write(s, json, result);

    store_import_result_free(result);
    if (rc != 0) {
        err_msg(DIAG_INTERNAL, "failed to write output");
        return REMEMBER_ERR;
    }
    return REMEMBER_OK;
}

static int import_report_parse(const ImportDoc *doc)
{
    const char *msg =
        (doc->parse_message != NULL) ? doc->parse_message : "isn't a remember export.";
    const char *fix = (doc->parse_fix != NULL) ? doc->parse_fix : diag_code_fix(DIAG_IMPORT_PARSE);

    (void)diag_error_fix(DIAG_IMPORT_PARSE, msg, fix);
    return REMEMBER_ERR;
}

/* source_einval: map EINVAL from the --from-json / --from-csv source itself to the C-45
   sentence. Settings-file and folder-entry reads keep "can't read \"<path>\": Invalid argument." */
static int import_report_io(const char *path, int sys_errno, bool source_einval)
{
    char *msg = NULL;

    if (sys_errno == ENOMEM) {
        err_msg(DIAG_OUT_OF_MEMORY, "out of memory");
        return REMEMBER_ERR;
    }
    if (source_einval &&
        sys_errno == EINVAL) { /* fileio_read_source: not a file remember can import */
        (void)diag_import_not_regular();
        return REMEMBER_ERR;
    }
    errno = sys_errno;
    // NOLINTNEXTLINE(concurrency-mt-unsafe)
    msg = str_fmt("can't read \"%s\": %s.", path, strerror(sys_errno));
    if (msg == NULL) {
        err_msg(DIAG_OUT_OF_MEMORY, "out of memory");
        return REMEMBER_ERR;
    }
    (void)diag_error_fix(DIAG_IMPORT_PARSE, msg, diag_code_fix(DIAG_IMPORT_PARSE));
    free(msg);
    return REMEMBER_ERR;
}

/* The settings are not a settings document. A Markdown or CSV import names the settings file
   it read (Story Weaver, 2026-12-20, item 1); a JSON file names its "settings" member. */
static int import_report_settings_document(const ImportDoc *doc)
{
    char *msg = NULL;

    if (doc->settings_path == NULL) {
        (void)diag_error_fix(DIAG_IMPORT_PARSE, "\"settings\" isn't a settings document.",
                             "Fix the settings object, then try again.");
        return REMEMBER_ERR;
    }
    msg = str_fmt("\"%s\" isn't a remember settings file.", doc->settings_path);
    if (msg == NULL) {
        err_msg(DIAG_OUT_OF_MEMORY, "out of memory");
        return REMEMBER_ERR;
    }
    (void)diag_error_fix(DIAG_IMPORT_PARSE, msg, "Fix the settings file, then try again.");
    free(msg);
    return REMEMBER_ERR;
}

/* The parsed import flags: one --from-* path, and the --origin label or NULL. */
typedef struct {
    const char *from_db;
    const char *from_json;
    const char *from_md;
    const char *from_csv;
    const char *origin;
    CmdHooks hooks;
} ImportArgs;

/* --origin LABEL, else the source's basename (conflicts.origin). */
static char *import_origin(const ImportArgs *a, const char *path)
{
    return (a->origin != NULL) ? label_copy(a->origin, strlen(a->origin))
                               : import_source_name(path);
}

/* The store's status as the exit code, else the reply; frees the result. */
static int import_finish(const Store *s, bool json, StoreStatus st, StoreImportResult *result)
{
    if (st != STORE_OK) {
        return store_status_to_exit(s, st);
    }
    return import_reply(s, json, result);
}

/* An empty brain takes the file's brain_id, unless a listed brain still has it (plan 23):
   then the file came from that brain, and taking its id would make this one a copy. 0, or -1
   with the error written. */
static int import_drop_taken_brain_id(const Store *s, ImportDoc *doc)
{
    int taken = 0;

    if (doc->brain_id == NULL) {
        return 0;
    }
    taken = brain_note_id_is_taken(s, doc->brain_id);
    if (taken > 0) {
        free(doc->brain_id);
        doc->brain_id = NULL;
    }
    return taken < 0 ? -1 : 0;
}

/* One file reader: fills doc from path. 0, or -1 with *sys_errno set. */
typedef int (*ImportReader)(const char *path, ImportDoc *doc, int *sys_errno);

static int import_from_file(Store *s, bool json, const ImportArgs *a, const char *path,
                            ImportReader read, const char *now)
{
    ImportDoc doc;
    StoreImportResult result;
    char *label = NULL;
    char before[STORE_DEVICE_ID_LEN + 1] = {0};
    char after[STORE_DEVICE_ID_LEN + 1] = {0};
    int sys_errno = 0;
    StoreStatus st = STORE_OK;

    memset(&doc, 0, sizeof(doc));
    memset(&result, 0, sizeof(result));
    if (read(path, &doc, &sys_errno) != 0) {
        /* EINVAL on the JSON or CSV source is C-45. A settings file or a folder entry names the
         * path. */
        bool source_einval =
            (doc.io_path == NULL && (a->from_json != NULL || a->from_csv != NULL)) != 0;
        int rc =
            import_report_io(doc.io_path != NULL ? doc.io_path : path, sys_errno, source_einval);

        import_doc_free(&doc);
        return rc;
    }
    if (doc.parse_message != NULL) {
        int rc = import_report_parse(&doc);

        import_doc_free(&doc);
        return rc;
    }
    if (doc.unknown_field != NULL) {
        (void)diag_unknown_field((DiagUnknownField){.path = path, .name = doc.unknown_field});
    }
    for (size_t i = 0; i < doc.nskipped; i++) {
        (void)diag_import_entry_skipped(
            (DiagEntrySkipped){.name = doc.skipped[i].name, .reason = doc.skipped[i].reason});
    }
    if (doc.settings_doc != NULL) {
        SettingImportReport rep;
        char err[STORE_SQLITE_MSG_LEN];
        SettingStatus sst = SETTING_OK;

        memset(&rep, 0, sizeof(rep));
        err[0] = '\0';
        /* Dry-run validates the nested document before any memory write (ST-8.3a). */
        sst = store_setting_import(s, NULL, doc.settings_doc, doc.settings_len, SETTING_LAYER_BRAIN,
                                   true, &rep, err, sizeof(err));
        if (sst == SETTING_ERR_DOCUMENT) {
            store_setting_import_free(&rep);
            (void)import_report_settings_document(&doc);
            import_doc_free(&doc);
            return REMEMBER_ERR;
        }
        if (sst != SETTING_OK) {
            store_setting_import_free(&rep);
            import_doc_free(&doc);
            err_msg(DIAG_INTERNAL, err[0] != '\0' ? err : "internal error");
            return REMEMBER_ERR;
        }
        store_setting_import_free(&rep);
    }
    if (import_drop_taken_brain_id(s, &doc) != 0) {
        import_doc_free(&doc);
        return REMEMBER_ERR;
    }
    /* A failed read leaves "", which can only cost one more record below. */
    (void)store_brain_id(s, before, sizeof(before));
    label = import_origin(a, path);
    if (label == NULL) {
        import_doc_free(&doc);
        err_msg(DIAG_OUT_OF_MEMORY, "out of memory");
        return REMEMBER_ERR;
    }
    st = store_import_doc(s, &doc, now, label, &result);
    free(label);
    import_doc_free(&doc);
    if (st == STORE_OK) {
        (void)store_brain_id(s, after, sizeof(after));
    }
    /* An empty brain took the file's id: record it, as new-id does, so a copy made before the
       next open is the one flagged. */
    if (st == STORE_OK && strcmp(before, after) != 0 && brain_note_open(s, false) != 0) {
        store_import_result_free(&result);
        return REMEMBER_ERR;
    }
    return import_finish(s, json, st, &result);
}

/* One --origin LABEL at argv[*i]. 0, or REMEMBER_ERR after a usage error. */
static int import_take_origin(int *i, int argc, const char **argv, ImportArgs *a)
{
    TakeValue taken = take_value(i, argc, argv, "--origin requires a label");

    if (taken.rc != 0) {
        err_msg(DIAG_USAGE, taken.err);
        return REMEMBER_ERR;
    }
    if (a->origin != NULL) {
        err_msg(DIAG_USAGE, "duplicate --origin");
        return REMEMBER_ERR;
    }
    if (strlen(taken.value) > (size_t)ORIGIN_MAX) {
        err_msg(DIAG_USAGE, "origin is too long (max 64 bytes)");
        return REMEMBER_ERR;
    }
    a->origin = taken.value;
    return 0;
}

/* The import flags into a. 0, or REMEMBER_ERR after a usage error. */
static int import_parse_args(int argc, const char **argv, ImportArgs *a)
{
    ImportSource sources[] = {{"--from-db", &a->from_db},
                              {"--from-json", &a->from_json},
                              {"--from-md", &a->from_md},
                              {"--from-csv", &a->from_csv}};
    size_t nsources = sizeof sources / sizeof sources[0];
    size_t given = 0;
    size_t k = 0;
    int i = 0;

    for (i = 0; i < argc; i++) {
        const char *arg = (argv[i] != NULL) ? argv[i] : "";
        int taken_rc = 0;

        if (strcmp(arg, "--origin") == 0) {
            taken_rc = import_take_origin(&i, argc, argv, a);
        } else if (import_take_source(arg, &i, argc, argv, sources, nsources, &taken_rc) ||
                   cmd_take_hooks_flag(arg, &a->hooks)) {
            /* taken (taken_rc says how) or a hooks flag */
        } else if (arg[0] == '-' && arg[1] != '\0') {
            err_fmt(DIAG_USAGE, "unknown option '%s'", arg);
            return REMEMBER_ERR;
        } else {
            err_msg(DIAG_USAGE, "import takes no positional arguments");
            return REMEMBER_ERR;
        }
        if (taken_rc != 0) {
            return REMEMBER_ERR;
        }
    }
    for (k = 0; k < nsources; k++) {
        if (*sources[k].slot != NULL) {
            given++;
        }
    }
    if (given != 1U) {
        err_msg(DIAG_USAGE,
                "import requires exactly one of --from-json, --from-md, --from-csv, --from-db");
        return REMEMBER_ERR;
    }
    return 0;
}

int cmd_import(Store *s, bool json, int rest_argc, const char **rest_argv)
{
    ImportArgs a = {NULL, NULL, NULL, NULL, NULL, {false, false, {0}}};
    char *label = NULL;
    char now[ISO_TS_BUFSIZE];
    StoreImportResult result;
    StoreStatus st = STORE_OK;

    if (import_parse_args(rest_argc, rest_argv, &a) != 0 || cmd_apply_hooks(s, &a.hooks) != 0) {
        return REMEMBER_ERR;
    }
    if (utc_now(now, sizeof(now)) != 0) {
        err_msg(DIAG_INTERNAL, "internal error");
        return REMEMBER_ERR;
    }
    if (a.from_json != NULL) {
        return import_from_file(s, json, &a, a.from_json, import_read_json, now);
    }
    if (a.from_md != NULL) {
        return import_from_file(s, json, &a, a.from_md, import_read_md, now);
    }
    if (a.from_csv != NULL) {
        return import_from_file(s, json, &a, a.from_csv, import_read_csv, now);
    }
    if (fileio_is_not_regular(a.from_db)) { /* SQLite needs a seekable file: not even a FIFO */
        (void)diag_import_not_regular();
        return REMEMBER_ERR;
    }
    memset(&result, 0, sizeof(result));
    label = import_origin(&a, a.from_db);
    if (label == NULL) {
        err_msg(DIAG_OUT_OF_MEMORY, "out of memory");
        return REMEMBER_ERR;
    }
    st = store_import(s, a.from_db, now, label, &result);
    free(label);
    if (st == STORE_ERR_SQLITE && store_last_error(s)->import_source) {
        /* The source failed, not the brain: name the --from-db file. */
        err_store_sqlite(store_last_error(s), a.from_db);
        return REMEMBER_ERR;
    }
    return import_finish(s, json, st, &result);
}

int cmd_conflicts(Store *s, bool json, int rest_argc, const char **rest_argv)
{
    StoreConflict *rows = NULL;
    size_t count = 0U;
    StoreStatus st = STORE_OK;
    size_t i = 0;
    int rc = REMEMBER_ERR;

    if (rest_argc > 0) {
        err_msg(DIAG_USAGE, "conflicts takes no arguments");
        return REMEMBER_ERR;
    }
    (void)rest_argv;
    st = store_conflicts_list(s, &rows, &count);
    if (st != STORE_OK) {
        return store_status_to_exit(s, st);
    }
    if (json) {
        if (output_conflicts_data(app_out(), rows, count) != 0) {
            err_msg(DIAG_INTERNAL, "failed to write output");
            goto cleanup;
        }
    } else {
        for (i = 0; i < count; i++) {
            const char *reason = store_conflict_reason_str(rows[i].reason);
            /* The sync_id came from a peer: masked (decision:import-control-bytes-followup). */
            if (fprintf(app_out(), "%lld\t", rows[i].id) < 0 ||
                output_text_human(app_out(), rows[i].sync_id, false) != 0 ||
                fprintf(app_out(), "\t%s\n", reason != NULL ? reason : "?") < 0) {
                err_msg(DIAG_INTERNAL, "failed to write output");
                goto cleanup;
            }
        }
    }
    rc = REMEMBER_OK;

cleanup:
    store_conflicts_free(rows, count);
    return rc;
}

static int parse_keep(const char *raw, StoreConflictKeep *out)
{
    if (raw == NULL || out == NULL) {
        return -1;
    }
    if (strcmp(raw, "local") == 0) {
        *out = STORE_KEEP_LOCAL;
        return 0;
    }
    if (strcmp(raw, "incoming") == 0) {
        *out = STORE_KEEP_INCOMING;
        return 0;
    }
    if (strcmp(raw, "both") == 0) {
        *out = STORE_KEEP_BOTH;
        return 0;
    }
    return -1;
}

static int conflict_accept_take_id(int *arg_i, int rest_argc, const char **rest_argv,
                                   long long *conflict_id, bool *have_id)
{
    TakeValue taken = take_value(arg_i, rest_argc, rest_argv, "--id requires a value");

    if (taken.rc != 0) {
        err_msg(DIAG_USAGE, taken.err);
        return REMEMBER_ERR;
    }
    if (*have_id) {
        err_msg(DIAG_USAGE, "duplicate --id");
        return REMEMBER_ERR;
    }
    if (parse_entry_id(taken.value, conflict_id) != 0) {
        err_msg(DIAG_USAGE, "invalid conflict id");
        return REMEMBER_ERR;
    }
    *have_id = true;
    return 0;
}

static int conflict_accept_take_keep(int *arg_i, int rest_argc, const char **rest_argv,
                                     StoreConflictKeep *keep, bool *have_keep)
{
    TakeValue taken =
        take_value(arg_i, rest_argc, rest_argv, "--keep requires local|incoming|both");

    if (taken.rc != 0) {
        err_msg(DIAG_USAGE, taken.err);
        return REMEMBER_ERR;
    }
    if (*have_keep) {
        err_msg(DIAG_USAGE, "duplicate --keep");
        return REMEMBER_ERR;
    }
    if (parse_keep(taken.value, keep) != 0) {
        err_msg(DIAG_USAGE, "--keep must be local, incoming, or both");
        return REMEMBER_ERR;
    }
    *have_keep = true;
    return 0;
}

/* Parse conflict accept --id / --keep. Returns 0 on success, REMEMBER_ERR on usage. */
static int conflict_accept_parse(int rest_argc, const char **rest_argv, long long *conflict_id,
                                 StoreConflictKeep *keep, CmdHooks *hooks)
{
    bool have_id = false;
    bool have_keep = false;
    int arg_i = 0;

    *conflict_id = 0;
    *keep = STORE_KEEP_LOCAL;
    for (arg_i = 1; arg_i < rest_argc; arg_i++) {
        const char *arg = rest_argv[arg_i];

        if (arg != NULL && strcmp(arg, "--id") == 0) {
            if (conflict_accept_take_id(&arg_i, rest_argc, rest_argv, conflict_id, &have_id) != 0) {
                return REMEMBER_ERR;
            }
            continue;
        }
        if (arg != NULL && strcmp(arg, "--keep") == 0) {
            if (conflict_accept_take_keep(&arg_i, rest_argc, rest_argv, keep, &have_keep) != 0) {
                return REMEMBER_ERR;
            }
            continue;
        }
        if (arg != NULL && cmd_take_hooks_flag(arg, hooks)) {
            continue;
        }
        if (arg != NULL && arg[0] == '-' && arg[1] != '\0') {
            err_fmt(DIAG_USAGE, "unknown option '%s'", arg);
            return REMEMBER_ERR;
        }
        err_msg(DIAG_USAGE, "conflict accept takes no positional arguments");
        return REMEMBER_ERR;
    }
    if (!have_id || !have_keep) {
        err_msg(DIAG_USAGE, "conflict accept requires --id and --keep");
        return REMEMBER_ERR;
    }
    return 0;
}

static int conflict_accept_emit(bool json, const Entry *entries, size_t count, const char *now)
{
    size_t i = 0;

    if (json) {
        if (output_entries_data(app_out(), "accepted", entries, count, now) != 0) {
            err_msg(DIAG_INTERNAL, "failed to write output");
            return REMEMBER_ERR;
        }
        return REMEMBER_OK;
    }
    for (i = 0; i < count; i++) {
        if (output_id_human(app_out(), entries[i].id) != 0) {
            err_msg(DIAG_INTERNAL, "failed to write output");
            return REMEMBER_ERR;
        }
    }
    return REMEMBER_OK;
}

/* One version of the failure's detail: {id, key, updated_at, updated_by, version_vector, local}. */
static bool write_version(FILE *fp, const StoreConflictVersion *item)
{
    const char *local = "false";

    if (item->local) {
        local = "true";
    }
    if (fputs("{\"id\":", fp) < 0 || output_json_string(fp, item->id) != 0 ||
        fputs(",\"key\":", fp) < 0) {
        return false;
    }
    if (item->key == NULL ? fputs("null", fp) < 0 : output_json_string(fp, item->key) != 0) {
        return false;
    }
    if (fputs(",\"updated_at\":", fp) < 0 || output_json_string(fp, item->updated_at) != 0) {
        return false;
    }
    return fprintf(fp, ",\"updated_by\":%s,\"version_vector\":%s,\"local\":%s}", item->updated_by,
                   item->version_vector, local) >= 0;
}

/* The detail of the failure: {"versions":[<version>, ...]}, the stored local snapshot first. Heap,
   or NULL when out of memory. */
static char *versions_detail_json(const StoreConflictVersions *v)
{
    char *buf = NULL;
    size_t len = 0U;
    FILE *fp = open_memstream(&buf, &len);
    size_t i = 0;
    bool closed = false;

    if (fp == NULL) {
        return NULL;
    }
    if (fputs("{\"versions\":[", fp) < 0) {
        goto fail;
    }
    for (i = 0; i < v->count; i++) {
        if ((i > 0U && fputc(',', fp) == EOF) || !write_version(fp, &v->items[i])) {
            goto fail;
        }
    }
    if (fputs("]}", fp) < 0) {
        goto fail;
    }
    closed = fclose(fp) == 0;
    if (!closed) {
        free(buf);
        return NULL;
    }
    return buf;

fail:
    (void)fclose(fp);
    free(buf);
    return NULL;
}

/* cppcheck-suppress staticFunction ; public API (commands.h); used by tests */
int cmd_conflict_report_unclear(long long conflict_id, const StoreConflictVersions *versions)
{
    /* keep: local with no version this device wrote. */
    static const char k_fix[] =
        "Keep \"incoming\" or \"both\" instead, or look at the versions in detail and decide.";
    char *detail = NULL;
    char *message = NULL;
    size_t i = 0;

    /* updated_by and version_vector are written raw, so only the canonical compact forms pass,
       as for an entry (decision:plan18c-validate-peer-fields): a hand-edited conflict row could
       hold any JSON there. */
    for (i = 0; i < versions->count; i++) {
        if (!actor_json_is_canonical(versions->items[i].updated_by) ||
            !vv_json_is_canonical(versions->items[i].version_vector)) {
            err_msg(DIAG_INTERNAL, "failed to write output");
            return REMEMBER_ERR;
        }
    }
    detail = versions_detail_json(versions);
    message = str_fmt("remember can't tell which version of conflict %lld came from this "
                      "device.",
                      conflict_id);
    if (detail == NULL || message == NULL) {
        err_msg(DIAG_OUT_OF_MEMORY, "out of memory");
    } else {
        (void)diag_error_detail_json(DIAG_INVALID_ARGUMENT,
                                     (DiagSplit){.message = message, .fix = k_fix}, detail);
    }
    free(detail);
    free(message);
    return REMEMBER_ERR;
}

/* keep local by authorship found no one version from this device: say which versions there are. */
static int report_author_unclear(Store *s, long long conflict_id)
{
    StoreConflictVersions versions;
    int rc = REMEMBER_ERR;

    if (store_conflict_versions(s, conflict_id, &versions) == STORE_OK) {
        rc = cmd_conflict_report_unclear(conflict_id, &versions);
        store_conflict_versions_free(&versions);
    } else {
        err_msg(DIAG_INTERNAL, "internal error");
    }
    return rc;
}

int cmd_conflict(Store *s, bool json, int rest_argc, const char **rest_argv)
{
    long long conflict_id = 0;
    StoreConflictKeep keep = STORE_KEEP_LOCAL;
    CmdHooks hooks = {false, false, {0}};
    char now[ISO_TS_BUFSIZE];
    Entry *entries = NULL;
    size_t count = 0U;
    StoreStatus st = STORE_OK;
    size_t i = 0;
    int rc = REMEMBER_ERR;

    if (cli_subcommand(CLI_CMD_CONFLICT, rest_argc, rest_argv) != CLI_SUB_CONFLICT_ACCEPT) {
        err_msg(DIAG_USAGE, "usage: conflict accept --id N --keep local|incoming|both");
        return REMEMBER_ERR;
    }
    if (conflict_accept_parse(rest_argc, rest_argv, &conflict_id, &keep, &hooks) != 0 ||
        cmd_apply_hooks(s, &hooks) != 0) {
        return REMEMBER_ERR;
    }
    if (utc_now(now, sizeof(now)) != 0) {
        err_msg(DIAG_INTERNAL, "internal error");
        return REMEMBER_ERR;
    }
    if (app_call() != NULL && app_call()->keep_by_authorship) {
        if (keep == STORE_KEEP_LOCAL) {
            keep = STORE_KEEP_AUTHORED;
        } else if (keep == STORE_KEEP_INCOMING) {
            keep = STORE_KEEP_NOT_AUTHORED;
        }
    }
    st = store_conflict_accept(s, conflict_id, keep, now, &entries, &count);
    if (st == STORE_ERR_AUTHOR_UNCLEAR) {
        return report_author_unclear(s, conflict_id);
    }
    if (st != STORE_OK) {
        return store_status_to_exit(s, st);
    }
    rc = conflict_accept_emit(json, entries, count, now);

    for (i = 0; i < count; i++) {
        store_entry_free(&entries[i]);
    }
    free(entries);
    return rc;
}
