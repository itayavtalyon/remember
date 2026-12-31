#include "remember_api.h"

#include "api_table.h"
#include "appio.h"
#include "cli.h"
#include "cmd_plugin.h"
#include "diag.h"
#include "events.h"
#include "exit_codes.h"
#include "jsonread.h"
#include "output.h"
#include "remember.h"
#include "remember_app.h"
#include "remember_env.h"
#include "store.h"
#include "util.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct RememberHandle {
    EngineEnv env;
    char brain_path[REMEMBER_PATH_MAX];
    atomic_int busy; /* 1 while a call runs */
    char pad_[4];    /* explicit tail padding (kept -Wpadded-clean) */
};

const EngineEnv *api_handle_env(const RememberHandle *h)
{
    return &h->env;
}

void remember_free(char *s)
{
    free(s);
}

void remember_close(RememberHandle *h)
{
    free(h);
}

/* Handle-API open failures. A host reads these, not the user. */
static const char k_open_fix_env[] = "Pass a RememberEnv with struct_size and data_dir set.";
static const char k_open_fix_size[] = "Set struct_size to sizeof(RememberEnv).";
static const char k_open_fix_out[] = "Pass the address of a RememberHandle pointer.";
static const char k_open_fix_path[] = "Give an absolute path.";
static const char k_open_fix_value[] = "Use only the REMEMBER_FLAG_ and REMEMBER_CAP_ bits and a "
                                       "busy_timeout_ms of 0 to 60000.";
static const char k_open_fix_long[] = "Use a shorter path.";

/* The env's struct up to and including callback_ctx: the fields this build reads. */
#define ENV_MIN_SIZE (offsetof(RememberEnv, callback_ctx) + sizeof(void *))

enum {
    DEFAULT_BUSY_TIMEOUT_MS = 2000, /* X1-14 A */
    MAX_BUSY_TIMEOUT_MS = 60000,    /* the CLI's --busy-timeout range */
    KNOWN_FLAGS = REMEMBER_FLAG_NO_CREATE,
    KNOWN_CAPS =
        REMEMBER_CAP_PROCESSES | REMEMBER_CAP_SOCKETS | REMEMBER_CAP_HOOKS | REMEMBER_CAP_DAEMON
};

static bool is_absolute(const char *path)
{
    if (path == NULL) {
        return false;
    }
    return path[0] == '/';
}

/* NULL when env is fit to open; else the message, and *fix is its next step. */
static const char *check_env(const RememberEnv *env, const char *brain_path, const char **fix)
{
    const char *optional[3] = {NULL, NULL, NULL};
    size_t i = 0U;

    *fix = k_open_fix_path;
    if (env == NULL) {
        *fix = k_open_fix_env;
        return "remember_open got no env.";
    }
    /* Nothing past struct_size is read before this: a host's shorter env ends there. */
    if (env->struct_size < ENV_MIN_SIZE) {
        *fix = k_open_fix_size;
        return "the env's struct_size is too small.";
    }
    /* decision:2026-12-28-remember-pr94-library-api-spec-holes, S3 B: a newer, larger header is
       refused, whatever its trailing bytes hold. Wording awaits approval. */
    if (env->struct_size > sizeof(RememberEnv)) {
        *fix = k_open_fix_size;
        return "the env's struct_size is larger than this build's RememberEnv.";
    }
    optional[0] = env->user_db_path;
    optional[1] = env->runtime_dir;
    optional[2] = env->plugins_dir;
    if (!is_absolute(env->data_dir)) {
        return "the env's data_dir is missing or is not an absolute path.";
    }
    for (i = 0U; i < sizeof(optional) / sizeof(optional[0]); i++) {
        if (optional[i] != NULL && !is_absolute(optional[i])) {
            return "a path in the env is not an absolute path.";
        }
    }
    if (!is_absolute(brain_path)) {
        return "the brain path is missing or is not an absolute path.";
    }
    *fix = k_open_fix_value;
    if ((env->flags & ~(uint32_t)KNOWN_FLAGS) != 0U ||
        (env->capabilities & ~(uint32_t)KNOWN_CAPS) != 0U ||
        env->busy_timeout_ms > (uint32_t)MAX_BUSY_TIMEOUT_MS) {
        return "the env has a flag, a capability or a busy_timeout_ms that remember does not "
               "accept.";
    }
    return NULL;
}

/* Copy the caller's env into the handle. false when a path does not fit. */
static bool copy_env(RememberHandle *h, const RememberEnv *env, const char *brain_path)
{
    EngineEnv *e = &h->env;
    size_t n = strlen(brain_path);

    engine_env_init(e);
    if (n >= sizeof(h->brain_path) || !engine_env_put(e, ENGINE_ENV_DATA_DIR, env->data_dir)) {
        return false;
    }
    if (env->user_db_path != NULL && !engine_env_put(e, ENGINE_ENV_USER_DB, env->user_db_path)) {
        return false;
    }
    if (env->runtime_dir != NULL && !engine_env_put(e, ENGINE_ENV_RUNTIME_DIR, env->runtime_dir)) {
        return false;
    }
    if (env->plugins_dir != NULL && !engine_env_put(e, ENGINE_ENV_PLUGINS_DIR, env->plugins_dir)) {
        return false;
    }
    if (!engine_env_fill_defaults(e)) {
        return false;
    }
    memcpy(h->brain_path, brain_path, n + 1U);
    e->pub.struct_size = (uint32_t)sizeof(RememberEnv);
    e->pub.capabilities = env->capabilities;
    e->pub.flags = env->flags;
    e->pub.busy_timeout_ms = env->busy_timeout_ms;
    if (env->busy_timeout_ms == 0U) {
        e->pub.busy_timeout_ms = (uint32_t)DEFAULT_BUSY_TIMEOUT_MS;
    }
    e->pub.confirm = env->confirm;
    e->pub.dispatch = env->dispatch;
    e->pub.token = env->token;
    e->pub.progress = env->progress;
    e->pub.callback_ctx = env->callback_ctx;
    return true;
}

static int fail_open(char **error_json, const char *message, const char *fix)
{
    *error_json = app_failure_reply("brain.open", DIAG_INVALID_ARGUMENT, message, fix);
    return 1;
}

/* A host callback may call remember_call or remember_open on the thread of a call that is
   running (a progress callback that reads another brain). Each entry point moves the thread's
   engine state aside and puts it back, so the running call finds what it left (plan 29 review). */
typedef struct {
    AppSaved app;
    DiagSaved diag;
    int terminal; /* cmd_plugin's forced terminal answer */
    bool processes;
    /* NOLINTNEXTLINE(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers) */
    char pad_[3]; /* explicit tail padding (kept -Wpadded-clean) */
} EngineSaved;

static void engine_save(EngineSaved *saved)
{
    app_state_save(&saved->app);
    diag_state_save(&saved->diag);
    saved->processes = events_processes();
    saved->terminal = cmd_plugin_terminal();
}

static void engine_restore(const EngineSaved *saved)
{
    events_set_processes(saved->processes);
    cmd_plugin_set_terminal(saved->terminal);
    diag_state_restore(&saved->diag);
    app_state_restore(&saved->app);
}

static int open_handle(const RememberEnv *env, const char *brain_path, RememberHandle **out,
                       char **error_json)
{
    const char *fix = NULL;
    const char *why = check_env(env, brain_path, &fix);
    RememberHandle *h = NULL;

    if (why != NULL) {
        return fail_open(error_json, why, fix);
    }
    h = (RememberHandle *)calloc(1U, sizeof(*h));
    if (h == NULL) {
        return 1;
    }
    if (!copy_env(h, env, brain_path)) {
        free(h);
        return fail_open(error_json, "a path in the env is too long.", k_open_fix_long);
    }
    if ((env->flags & REMEMBER_FLAG_NO_CREATE) != 0U &&
        app_probe_brain(h->brain_path, (int)h->env.pub.busy_timeout_ms, error_json) != 0) {
        free(h);
        return 1;
    }
    *out = h;
    return 0;
}

int remember_open(const RememberEnv *env, const char *brain_path, RememberHandle **out,
                  char **error_json)
{
    EngineSaved saved;
    char *failure = NULL;
    int rc = 0;

    if (out != NULL) {
        *out = NULL;
    }
    engine_save(&saved);
    if (out == NULL) {
        /* decision:2026-12-28-remember-pr94-library-api-spec-holes, S4 A. Wording awaits approval.
         */
        failure = app_failure_reply("brain.open", DIAG_INVALID_ARGUMENT,
                                    "remember_open got no out.", k_open_fix_out);
        rc = 1;
    } else if (store_sqlite_library_init() != 0) {
        /* Initialize SQLite once, before any handle can open it on another thread. */
        failure = app_failure_reply("brain.open", DIAG_INTERNAL, "SQLite could not start.",
                                    diag_code_fix(DIAG_INTERNAL));
        rc = 1;
    } else {
        rc = open_handle(env, brain_path, out, &failure);
    }
    engine_restore(&saved);
    if (error_json != NULL) {
        *error_json = failure;
    } else {
        free(failure);
    }
    return rc;
}

/* ---- remember_call ----------------------------------------------------------------------- */

/* Failures of a bad request. R29-1 is the approved cancel line. */
static const char k_fix_request[] = "Send one remember-message of version 1 with a type and a data "
                                    "object.";

/* One parsed request. root owns every string below. */
typedef struct {
    JsonValue *root;
    const char *type;       /* NULL when the request names none */
    const char *request_id; /* NULL when it has none */
    const JsonValue *data;  /* NULL when the request has none */
    const char *message;    /* why the request is not one, or NULL; static */
} Request;

static bool member_is(const JsonValue *v, const char *want)
{
    if (v == NULL || v->type != JSON_STRING) {
        return false;
    }
    return strcmp(v->u.string.bytes, want) == 0;
}

/* A request is one remember-message object (JSON-STYLE 1.7a): format, version 1, a type, an
   optional request_id string and an optional data object. Members beside those are ignored. */
static void parse_request(Request *req, const char *json)
{
    const JsonValue *version = NULL;
    const JsonValue *type = NULL;
    const JsonValue *id = NULL;
    const JsonValue *data = NULL;

    memset(req, 0, sizeof(*req));
    if (json == NULL || jsonread_parse(json, strlen(json), &req->root) != JSONREAD_OK) {
        req->message = "the request is not valid JSON.";
        return;
    }
    version = jsonread_member(req->root, "version");
    type = jsonread_member(req->root, "type");
    id = jsonread_member(req->root, "request_id");
    data = jsonread_member(req->root, "data");
    if (req->root->type != JSON_OBJECT ||
        !member_is(jsonread_member(req->root, "format"), "remember-message") || version == NULL ||
        version->type != JSON_NUMBER || strcmp(version->u.number.bytes, "1") != 0) {
        req->message = "the request is not a remember-message of version 1.";
        return;
    }
    if (type == NULL || type->type != JSON_STRING) {
        req->message = "the request has no type.";
        return;
    }
    req->type = type->u.string.bytes;
    if ((id != NULL && id->type != JSON_STRING) ||
        (data != NULL && data->type != JSON_OBJECT && data->type != JSON_NULL)) {
        req->message = "the request's request_id must be a string and its data an object.";
        return;
    }
    req->request_id = id != NULL ? id->u.string.bytes : NULL;
    req->data = data != NULL && data->type == JSON_OBJECT ? data : NULL;
}

/* reply spliced: its first end - reply + 1 bytes, the request_id member, then the rest. */
static bool write_spliced(FILE *fp, const char *reply, const char *end, const char *request_id)
{
    size_t head = (size_t)(end + 1 - reply);

    if (fwrite(reply, 1U, head, fp) != head || fputs(",\"request_id\":", fp) < 0) {
        return false;
    }
    if (output_json_string(fp, request_id) != 0) {
        return false;
    }
    return fputs(end + 1, fp) >= 0;
}

/* reply with the request's request_id after its type (JE-2.1: format, version, type,
   request_id, data or error). Takes reply. NULL when out of memory. */
static char *with_request_id(char *reply, const char *request_id)
{
    static const char k_type[] = "\"type\":\"";
    const char *at = reply != NULL && request_id != NULL ? strstr(reply, k_type) : NULL;
    const char *end = at != NULL ? strchr(at + sizeof(k_type) - 1U, '"') : NULL;
    char *buf = NULL;
    size_t len = 0U;
    FILE *fp = NULL;
    bool written = false;
    bool closed = false;

    if (end == NULL) {
        return reply;
    }
    fp = open_memstream(&buf, &len);
    if (fp != NULL) {
        written = write_spliced(fp, reply, end, request_id);
        closed = fclose(fp) == 0;
    }
    free(reply);
    if (!written || !closed) {
        free(buf);
        return NULL;
    }
    return buf;
}

/* The envelope of a request that failed before it ran. rc is its exit code. */
typedef struct {
    const Request *req;
    int *rc;
} Replier;

static char *reject(Replier r, const char *noun_verb, DiagCode code, const char *message,
                    const char *fix)
{
    *r.rc = REMEMBER_ERR;
    return with_request_id(app_failure_reply(noun_verb, code, message, fix), r.req->request_id);
}

/* The call the engine runs for row: the CLI's own pipeline over a hand-built CliArgs. */
static char *run_row(RememberHandle *h, Replier r, const ApiRow *row, const ApiBuild *build)
{
    CliArgs args;
    AppCall call;
    char *out_buf = NULL;
    char *err_buf = NULL;
    size_t out_len = 0U;
    size_t err_len = 0U;
    FILE *out = open_memstream(&out_buf, &out_len);
    FILE *err = open_memstream(&err_buf, &err_len);
    char *reply = NULL;

    memset(&args, 0, sizeof(args));
    memset(&call, 0, sizeof(call));
    args.command = row->command;
    args.rest_argv = build->argv;
    args.rest_argc = (int)build->argc;
    args.globals.db_path = h->brain_path;
    args.globals.json = true;
    args.globals.quiet = true;
    args.globals.busy_timeout_ms = (int)h->env.pub.busy_timeout_ms;
    args.globals.busy_timeout_set = true;
    args.globals.no_create = (h->env.pub.flags & REMEMBER_FLAG_NO_CREATE) != 0U;
    call.progress = h->env.pub.progress;
    call.progress_ctx = h->env.pub.callback_ctx;
    call.keep_by_authorship = row->command == CLI_CMD_CONFLICT;
    call.unknown = build->unknown;
    call.nunknown = build->nunknown;
    call.bin_mask = build->bin_mask;
    if (out != NULL && err != NULL) {
        /* api_call_rc puts the thread's env, call and processes flag back. */
        app_set_env(&h->env);
        app_set_call(&call);
        events_set_processes((h->env.pub.capabilities & REMEMBER_CAP_PROCESSES) != 0U);
        *r.rc = app_run_parsed(&args, out, err);
    }
    if (out != NULL) {
        (void)fclose(out);
    }
    if (err != NULL) {
        (void)fclose(err);
    }
    free(err_buf);
    if (call.cancelled) {
        /* R29-1: the host cancelled, and the write it cancelled was rolled back whole. */
        free(out_buf);
        return reject(r, row->request, DIAG_CANCELLED, "the call was cancelled before it finished.",
                      diag_code_fix(DIAG_CANCELLED));
    }
    reply = out_len > 0U ? out_buf : NULL;
    if (reply == NULL) {
        free(out_buf);
        return NULL;
    }
    return with_request_id(reply, r.req->request_id);
}

/* A failure of the request's own members: the build's message, or out of memory. */
static char *reject_build(Replier r, const char *noun_verb, ApiBuild *build)
{
    char *reply = build->error != NULL
                      ? reject(r, noun_verb, DIAG_INVALID_ARGUMENT, build->error, build->fix)
                      : NULL;

    free(build->error);
    return reply;
}

/* Run the request of a built row. */
static char *call_row(RememberHandle *h, Replier r, const ApiRow *row)
{
    ApiBuild build;
    char *reply = NULL;

    if (api_build(row, r.req->data, &build) != 0) {
        return reject_build(r, row->request, &build);
    }
    reply = run_row(h, r, row, &build);
    api_build_free(&build);
    return reply;
}

/* ---- the plugin.warm stub plan 36 builds ---------------------------------------------------
   decision:2026-11-22-plan29-stop-and-ask: the row exists now, and it does only what plan 36's
   text already says. */

/* The unknown_request_type failure of a row nobody has built. */
static char *reject_unbuilt(Replier r)
{
    char *message = str_fmt("remember doesn't know the request type \"%s\".", r.req->type);
    char *reply = message != NULL ? reject(r, "unknown", DIAG_UNKNOWN_REQUEST_TYPE, message,
                                           diag_code_fix(DIAG_UNKNOWN_REQUEST_TYPE))
                                  : NULL;

    free(message);
    return reply;
}

/* plugin.warm (X1-10 B): the row exists and answers with nothing running. Plan 36 starts the
   plugin processes, and then wait_ms has something to wait for. */
static char *call_plugin_warm(Replier r, const ApiRow *row)
{
    ApiBuild build;
    const JsonValue *wait = jsonread_member(r.req->data, "wait_ms");
    unsigned long long ms = 0ULL;
    AppCall call;
    char *reply = NULL;

    if (api_build(row, r.req->data, &build) != 0) {
        return reject_build(r, row->request, &build);
    }
    if (wait != NULL && wait->type != JSON_NULL &&
        (wait->type != JSON_NUMBER || util_parse_nonneg(wait->u.number.bytes, &ms) != 0)) {
        build.error = str_fmt("the member \"wait_ms\" must be a whole number of milliseconds.");
        build.fix = "Check the member against the request type's member list.";
        api_build_free(&build);
        return reject_build(r, row->request, &build);
    }
    memset(&call, 0, sizeof(call));
    call.unknown = build.unknown;
    call.nunknown = build.nunknown;
    reply = app_data_reply("plugin.warm", "{\"started\":[],\"running\":[],\"skipped\":[]}", &call);
    api_build_free(&build);
    *r.rc = REMEMBER_OK;
    return with_request_id(reply, r.req->request_id);
}

static char *call_stub(Replier r, const ApiRow *row)
{
    if (strcmp(row->request, "plugin.warm") == 0) {
        return call_plugin_warm(r, row);
    }
    return reject_unbuilt(r);
}

/* One call: the request's type is a row of the table, or it is unknown. The handle runs one call at
   a time; a second thread's call gets handle_busy at once (X1-14, decision:2026-11-11-handle-api-
   shape). */
static char *dispatch_request(RememberHandle *h, Replier r)
{
    const ApiRow *row = api_row_for_request(r.req->type);
    char *reply = NULL;

    if (row == NULL) {
        return reject_unbuilt(r);
    }
    if (atomic_exchange(&h->busy, 1) != 0) {
        return reject(r, row->request, DIAG_HANDLE_BUSY,
                      "this handle is already running another call.",
                      diag_code_fix(DIAG_HANDLE_BUSY));
    }
    {
        const char *rel = api_relative_path_member(row, r.req->data);

        if (rel != NULL) {
            /* decision:2026-12-24-plan29-relative-path-member-copy */
            char *message = str_fmt("\"%s\" must be an absolute path.", rel);

            reply = message != NULL ? reject(r, row->request, DIAG_INVALID_ARGUMENT, message,
                                             "Send the full path, starting with /.")
                                    : NULL;
            free(message);
        } else if (api_row_is_built(row)) {
            reply = call_row(h, r, row);
        } else {
            reply = call_stub(r, row);
        }
    }
    atomic_store(&h->busy, 0);
    return reply;
}

// cppcheck-suppress staticFunction ; engine-private API (remember_api.h); used by the tests
char *api_call_rc(RememberHandle *h, const char *request_json, int *rc_out)
{
    Request req;
    int rc = REMEMBER_ERR;
    char *reply = NULL;
    Replier r = {.req = &req, .rc = &rc};
    EngineSaved saved;

    engine_save(&saved);
    /* A library call has no terminal: a NULL confirm is a refusal, never a typed-name prompt
       on the host's stdin. */
    cmd_plugin_set_terminal(0);
    parse_request(&req, request_json);
    reply = req.message != NULL
                ? reject(r, "unknown", DIAG_INVALID_ARGUMENT, req.message, k_fix_request)
                : dispatch_request(h, r);
    jsonread_free(req.root);
    engine_restore(&saved);
    if (rc_out != NULL) {
        *rc_out = rc;
    }
    return reply;
}

char *remember_call(RememberHandle *h, const char *request_json)
{
    if (h == NULL) {
        return NULL;
    }
    return api_call_rc(h, request_json, NULL);
}
