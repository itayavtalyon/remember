#include "remember_api.h"

#include "api_table.h"
#include "appio.h"
#include "commands_common.h"
#include "diag.h"
#include "exit_codes.h"
#include "jsonread.h"
#include "output.h"
#include "remember.h"
#include "remember_app.h"
#include "remember_env.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct RememberHandle {
    EngineEnv env;
    char brain_path[REMEMBER_PATH_MAX];
    atomic_int busy; /* 1 while a call runs */
    char pad_[4];   /* explicit tail padding (kept -Wpadded-clean) */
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

/* Draft wording, not approved copy: decision:open-2026-11-22-plan29-call-copy lists every line
   below for Story Weaver. A host reads these, not the user. */
static const char k_open_fix_env[] = "Pass a RememberEnv with struct_size and data_dir set.";
static const char k_open_fix_size[] = "Set struct_size to sizeof(RememberEnv).";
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
    KNOWN_CAPS = REMEMBER_CAP_PROCESSES | REMEMBER_CAP_SOCKETS | REMEMBER_CAP_HOOKS |
                 REMEMBER_CAP_DAEMON
};

static bool is_absolute(const char *path)
{
    return path != NULL && path[0] == '/';
}

/* NULL when env is fit to open; else the message, and *fix is its next step. */
static const char *check_env(const RememberEnv *env, const char *brain_path, const char **fix)
{
    const char *const optional[] = {env != NULL ? env->user_db_path : NULL,
                                    env != NULL ? env->runtime_dir : NULL,
                                    env != NULL ? env->plugins_dir : NULL};
    size_t i = 0U;

    *fix = k_open_fix_path;
    if (env == NULL) {
        *fix = k_open_fix_env;
        return "remember_open got no env.";
    }
    if (env->struct_size < ENV_MIN_SIZE) {
        *fix = k_open_fix_size;
        return "the env's struct_size is too small.";
    }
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
    bool ok = false;

    engine_env_init(e);
    ok = n < sizeof(h->brain_path) && engine_env_put(e, ENGINE_ENV_DATA_DIR, env->data_dir);
    if (env->user_db_path != NULL) {
        ok = ok && engine_env_put(e, ENGINE_ENV_USER_DB, env->user_db_path);
    }
    if (env->runtime_dir != NULL) {
        ok = ok && engine_env_put(e, ENGINE_ENV_RUNTIME_DIR, env->runtime_dir);
    }
    if (env->plugins_dir != NULL) {
        ok = ok && engine_env_put(e, ENGINE_ENV_PLUGINS_DIR, env->plugins_dir);
    }
    ok = ok && engine_env_fill_defaults(e);
    if (ok) {
        memcpy(h->brain_path, brain_path, n + 1U);
        e->pub.struct_size = (uint32_t)sizeof(RememberEnv);
        e->pub.capabilities = env->capabilities;
        e->pub.flags = env->flags;
        e->pub.busy_timeout_ms =
            env->busy_timeout_ms != 0U ? env->busy_timeout_ms : (uint32_t)DEFAULT_BUSY_TIMEOUT_MS;
        e->pub.confirm = env->confirm;
        e->pub.dispatch = env->dispatch;
        e->pub.token = env->token;
        e->pub.progress = env->progress;
        e->pub.callback_ctx = env->callback_ctx;
    }
    return ok;
}

static int fail_open(char **error_json, const char *message, const char *fix)
{
    *error_json = app_failure_reply("brain.open", DIAG_INVALID_ARGUMENT, message, fix);
    return 1;
}

int remember_open(const RememberEnv *env, const char *brain_path, RememberHandle **out,
                  char **error_json)
{
    const char *fix = NULL;
    const char *why = check_env(env, brain_path, &fix);
    RememberHandle *h = NULL;

    *out = NULL;
    *error_json = NULL;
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

/* ---- remember_call ----------------------------------------------------------------------- */

/* The wording of the failures below is draft, not approved copy (R29-1 is approved):
   decision:open-2026-11-22-plan29-call-copy lists each for Story Weaver. */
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
    return v != NULL && v->type == JSON_STRING && strcmp(v->u.string.bytes, want) == 0;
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
    if (req->root->type != JSON_OBJECT || !member_is(jsonread_member(req->root, "format"),
                                                     "remember-message") ||
        version == NULL || version->type != JSON_NUMBER || strcmp(version->u.number.bytes, "1") != 0) {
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
    bool ok = true;

    if (end == NULL) {
        return reply;
    }
    fp = open_memstream(&buf, &len);
    ok = fp != NULL && fwrite(reply, 1U, (size_t)(end + 1 - reply), fp) == (size_t)(end + 1 - reply) &&
         fputs(",\"request_id\":", fp) >= 0 && output_json_string(fp, request_id) == 0 &&
         fputs(end + 1, fp) >= 0;
    if (fp != NULL) {
        ok = fclose(fp) == 0 && ok;
    }
    free(reply);
    if (!ok) {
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
    call.unknown = build->unknown;
    call.nunknown = build->nunknown;
    call.bin_mask = build->bin_mask;
    if (out == NULL || err == NULL) {
        *r.rc = REMEMBER_ERR;
    } else {
        app_set_env(&h->env);
        app_set_call(&call);
        *r.rc = app_run_parsed(&args, out, err);
        app_set_call(NULL);
        app_set_env(NULL);
    }
    if (out != NULL) {
        (void)fclose(out);
    }
    if (err != NULL) {
        (void)fclose(err);
    }
    free(err_buf);
    reply = out_len > 0U ? out_buf : NULL;
    if (reply == NULL) {
        free(out_buf);
        return NULL;
    }
    return with_request_id(reply, r.req->request_id);
}

/* Run the request of a built row. */
static char *call_row(RememberHandle *h, Replier r, const ApiRow *row)
{
    static const char k_fix[] = "Check the member against the request type's member list.";
    ApiBuild build;
    char *reply = NULL;

    if (api_build(row, r.req->data, &build) != 0) {
        reply = build.error != NULL
                    ? reject(r, row->request, DIAG_INVALID_ARGUMENT, build.error, build.fix)
                    : NULL;
        free(build.error);
        (void)k_fix;
        return reply;
    }
    reply = run_row(h, r, row, &build);
    api_build_free(&build);
    return reply;
}

static char *dispatch_request(RememberHandle *h, Replier r)
{
    const ApiRow *row = api_row_for_request(r.req->type);
    char *message = NULL;
    char *reply = NULL;

    if (row == NULL || !api_row_is_built(row)) {
        message = fmt_alloc("remember doesn't know the request type \"%s\".", r.req->type);
        reply = message != NULL
                    ? reject(r, "unknown", DIAG_UNKNOWN_REQUEST_TYPE, message,
                             diag_code_fix(DIAG_UNKNOWN_REQUEST_TYPE))
                    : NULL;
        free(message);
        return reply;
    }
    return call_row(h, r, row);
}

char *api_call_rc(RememberHandle *h, const char *request_json, int *rc_out)
{
    Request req;
    int rc = REMEMBER_ERR;
    char *reply = NULL;
    Replier r = {.req = &req, .rc = &rc};

    parse_request(&req, request_json);
    if (req.message != NULL) {
        reply = reject(r, "unknown", DIAG_INVALID_ARGUMENT, req.message, k_fix_request);
    } else if (atomic_exchange(&h->busy, 1) != 0) {
        reply = reject(r, "unknown", DIAG_HANDLE_BUSY, "this handle is already running another call.",
                       diag_code_fix(DIAG_HANDLE_BUSY));
    } else {
        reply = dispatch_request(h, r);
        atomic_store(&h->busy, 0);
    }
    jsonread_free(req.root);
    if (rc_out != NULL) {
        *rc_out = rc;
    }
    return reply;
}

char *remember_call(RememberHandle *h, const char *request_json)
{
    return api_call_rc(h, request_json, NULL);
}
