#include "cmd_plugin.h"

#include "appio.h"
#include "brain_list.h"
#include "cli.h"
#include "commands.h"
#include "commands_common.h"
#include "diag.h"
#include "dispatch.h"
#include "events.h"
#include "exit_codes.h"
#include "fileio.h"
#include "jsonread.h"
#include "normalize.h"
#include "output.h"
#include "plugin_manifest.h"
#include "plugin_settings.h"
#include "plugin_trust.h"
#include "remember.h"
#include "remember_env.h"
#include "settings.h"
#include "store.h"
#include "util.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "test_alloc.h" // IWYU pragma: keep

/* glibc hides timegm under _POSIX_C_SOURCE. Apple clang declares it; Apple gcc does not. */
#if !defined(__APPLE__) || !defined(__clang__)
extern time_t timegm(struct tm *utc);
#endif

/* Copies and zeroed blocks through malloc, so the test allocation hook reaches them. */
static char *dup_text(const char *text)
{
    size_t len = strlen(text) + 1U;
    char *copy = (char *)malloc(len);

    if (copy != NULL) {
        memcpy(copy, text, len);
    }
    return copy;
}

static void *zero_block(size_t count, size_t size)
{
    void *block = malloc(count * size);

    if (block != NULL) {
        memset(block, 0, count * size);
    }
    return block;
}

/* Plan 34. specs/PLUGIN-CLI.md. */
enum {
    DECIMAL = 10,
    LOG_MAX_BYTES = 5 * 1024 * 1024,
    LOG_SCAN_MAX = LOG_MAX_BYTES + 65536,
    LOG_KEEP = 3,
    LOG_DAYS = 30,
    DAY_SECONDS = 86400,
    HOOK_TIMEOUT_MIN_MS = 1000,
    HOOK_TIMEOUT_MAX_MS = 60 * 60 * 1000,
    MS_PER_SEC = 1000,
    NS_PER_MS = 1000000,
    FOLLOW_WAIT_MS = 200,
    COPY_DEPTH_MAX = 16,
    COPY_BUF_CAP = 8192,
    MODE_FILE = 0600,
    MODE_EXEC = 0700,
    ERR_CAP = 256,
    STAMP_CAP = 32,
    LINE_CAP = 1024,
    REMOVED_CAP = 512,
    WHEN_CAP = 64,
    DURATION_CAP = 32,
    REASON_CAP = 32,
    FLAG_MAX = 64,
    YEAR_BASE = 1900,
    STAMP_FIELDS = 6,
    AT_KEY_LEN = 6,
    LIST_SLOTS = 9,
    NAME_CAP = PLUGIN_NAME_CAP + 1
};

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) set by the test host
static _Thread_local const RememberEnv *g_host = NULL;
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) forced by tests
static _Thread_local int g_terminal = -1;
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) set by tests
static _Thread_local int g_rounds = -1;

/* The PATH the plugin's command is looked up in. */
static const char *path_env(void)
{
    // NOLINTNEXTLINE(concurrency-mt-unsafe) single-threaded CLI
    return getenv("PATH");
}

/* "true" or "false": the JSON word for a bool, and the word for a flag. */
static const char *tf(bool value)
{
    if (value) {
        return "true";
    }
    return "false";
}

static const char *pick(bool cond, const char *yes, const char *otherwise)
{
    if (cond) {
        return yes;
    }
    return otherwise;
}

/* cppcheck-suppress staticFunction ; public API (cmd_plugin.h) */
void cmd_plugin_set_host(const RememberEnv *env)
{
    g_host = env;
}

const RememberEnv *cmd_plugin_host(void)
{
    return g_host;
}

/* cppcheck-suppress staticFunction ; public API (cmd_plugin.h) */
int cmd_plugin_terminal(void)
{
    return g_terminal;
}

/* cppcheck-suppress staticFunction ; public API (cmd_plugin.h) */
void cmd_plugin_set_terminal(int force)
{
    g_terminal = force;
}

/* cppcheck-suppress staticFunction ; public API (cmd_plugin.h) */
void plugin_log_set_follow_rounds(int rounds)
{
    g_rounds = rounds;
}

/* cppcheck-suppress staticFunction ; public API (cmd_plugin.h) */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the daemon dir, then the plugins dir: the
size_t plugin_search_dirs(const char *daemon_dir, const char *plugins_dir, const char **out,
                          size_t cap)
{
    size_t n = 0;

    if (out == NULL || cap == 0U) {
        return 0U;
    }
    if (daemon_dir != NULL && daemon_dir[0] != '\0') {
        out[n++] = daemon_dir;
    }
    if (n < cap && plugins_dir != NULL && plugins_dir[0] != '\0') {
        out[n++] = plugins_dir;
    }
    return n;
}

static bool terminal_now(void)
{
    if (g_terminal >= 0) {
        return g_terminal != 0;
    }
    return isatty(fileno(stdin)) != 0;
}

static RememberEnv host_now(void)
{
    RememberEnv env;

    memset(&env, 0, sizeof(env));
    if (g_host != NULL) {
        return *g_host;
    }
    if (app_env() != NULL) {
        env = app_env()->pub;
    }
    if (env.confirm == NULL && terminal_now()) {
        env.confirm = cli_confirm_typed_name;
        env.callback_ctx = stdin;
    }
    return env;
}

int plugin_resolve_plugins_dir(char *out, size_t cap)
{
    const char *override = NULL;
    char data[REMEMBER_PATH_MAX];
    char err[ERR_CAP];

    if (g_host != NULL && g_host->plugins_dir != NULL && g_host->plugins_dir[0] != '\0') {
        override = g_host->plugins_dir;
    } else if (app_env() != NULL && app_env()->pub.plugins_dir != NULL &&
               app_env()->pub.plugins_dir[0] != '\0') {
        override = app_env()->pub.plugins_dir;
    }
    if (override != NULL) {
        if (strlen(override) >= cap) {
            return -1;
        }
        memcpy(out, override, strlen(override) + 1U);
        return 0;
    }
    err[0] = '\0';
    if (util_resolve_data_dir(app_env(), data, sizeof(data), err, sizeof(err)) != 0) {
        return 1;
    }
    if (snprintf(out, cap, "%s/plugins", data) >= (int)cap) {
        return -1;
    }
    return 0;
}

typedef struct {
    char data[REMEMBER_PATH_MAX];
    char plugins[REMEMBER_PATH_MAX];
} Paths;

static int data_paths(Paths *paths)
{
    char err[ERR_CAP];

    err[0] = '\0';
    if (util_resolve_data_dir(app_env(), paths->data, sizeof(paths->data), err, sizeof(err)) != 0) {
        err_msg(DIAG_CANNOT_OPEN, err[0] != '\0' ? err : "can't find the data directory");
        return -1;
    }
    if (plugin_resolve_plugins_dir(paths->plugins, sizeof(paths->plugins)) != 0) {
        err_msg(DIAG_INVALID_ARGUMENT, "the plugins folder path is too long");
        return -1;
    }
    return 0;
}

static char *sided(const char *brain, const char *rest)
{
    size_t n = strlen(brain) + strlen(rest) + 1U;
    char *path = (char *)malloc(n);

    if (path != NULL) {
        (void)snprintf(path, n, "%s%s", brain, rest);
    }
    return path;
}

static int mkdir_ok(const char *path)
{
    int err = 0;

    if (fileio_is_dir(path)) {
        return 0;
    }
    if (fileio_mkdir(path, &err) != 0 && err != EEXIST) {
        return -1;
    }
    return 0;
}

/* ---- copy ------------------------------------------------------------------------------------ */

static int copy_file(const char *src, const char *dst, mode_t mode)
{
    int in = open(src, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    int out = -1;
    char buf[COPY_BUF_CAP];
    mode_t use = MODE_FILE;

    if (in < 0) {
        return -1;
    }
    if (((unsigned int)mode & (unsigned int)S_IXUSR) != 0U) {
        use = MODE_EXEC;
    }
    out = open(dst, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, use);
    if (out < 0) {
        (void)close(in);
        return -1;
    }
    for (;;) {
        ssize_t n = read(in, buf, sizeof(buf));
        ssize_t off = 0;

        if (n == 0) {
            break;
        }
        if (n < 0) {
            (void)close(in);
            (void)close(out);
            return -1;
        }
        while (off < n) {
            ssize_t w = write(out, buf + off, (size_t)(n - off));

            if (w < 0) {
                (void)close(in);
                (void)close(out);
                return -1;
            }
            off += w;
        }
    }
    (void)close(in);
    (void)close(out);
    return 0;
}

// NOLINTNEXTLINE(misc-no-recursion) -- depth is capped at COPY_DEPTH_MAX
static int copy_tree(const char *src, const char *dst, int depth)
{
    DIR *dir = NULL;
    const struct dirent *ent = NULL;
    int rc = 0;

    if (depth > COPY_DEPTH_MAX || mkdir_ok(dst) != 0) {
        return -1;
    }
    dir = opendir(src);
    if (dir == NULL) {
        return -1;
    }
    // NOLINTNEXTLINE(concurrency-mt-unsafe) single-threaded CLI
    while (rc == 0 && (ent = readdir(dir)) != NULL) {
        char from[REMEMBER_PATH_MAX];
        char to[REMEMBER_PATH_MAX];
        struct stat st;

        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        /* One failure line: a too-long path, a vanished entry, a symlink, or anything
           that is not a directory or a regular file. A symlink test takes the line. */
        if (snprintf(from, sizeof(from), "%s/%s", src, ent->d_name) >= (int)sizeof(from) ||
            snprintf(to, sizeof(to), "%s/%s", dst, ent->d_name) >= (int)sizeof(to) ||
            lstat(from, &st) != 0 || S_ISLNK(st.st_mode) ||
            (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode))) {
            rc = -1;
            break;
        }
        if (S_ISDIR(st.st_mode)) {
            rc = copy_tree(from, to, depth + 1);
        } else {
            rc = copy_file(from, to, st.st_mode);
        }
    }
    (void)closedir(dir);
    return rc;
}

/* ---- trust outcome --------------------------------------------------------------------------- */

static int trust_failed(PluginTrustStatus st, PluginTrustKind kind, const char *name,
                        const char *command)
{
    if (st == PLUGIN_TRUST_NO_CALLBACK || st == PLUGIN_TRUST_DENIED) {
        return diag_plugin_approval(st, kind, name, command);
    }
    if (st == PLUGIN_TRUST_OOM) {
        err_msg(DIAG_OUT_OF_MEMORY, "out of memory");
        return REMEMBER_ERR;
    }
    if (st == PLUGIN_TRUST_BUSY) {
        (void)diag_error_fix(DIAG_BUSY, "trust.json is locked by another process.",
                             "Wait a moment and try again.");
        return REMEMBER_ERR;
    }
    if (st == PLUGIN_TRUST_UNREADABLE) {
        (void)diag_error_fix(DIAG_CANNOT_OPEN, "can't read trust.json.",
                             "Fix the file or delete it so remember can start a new one.");
        return REMEMBER_ERR;
    }
    if (st == PLUGIN_TRUST_IO) {
        (void)diag_error_fix(DIAG_IO_ERROR, "can't write trust.json.",
                             "Check the disk or drive, then try again.");
        return REMEMBER_ERR;
    }
    (void)diag_error_fix(DIAG_INVALID_ARGUMENT, "the plugin's code can't be checked.",
                         "Check that the plugin folder and its command can be read.");
    return REMEMBER_ERR;
}

#ifdef REMEMBER_TEST_HOOKS
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) the test seam's counter
static int g_fail_clock_after = -1;

void cmd_plugin_test_fail_clock_after(int n)
{
    g_fail_clock_after = n;
}

static bool clock_fails(void)
{
    return test_countdown_fires(&g_fail_clock_after);
}
#else
static bool clock_fails(void)
{
    return false;
}
#endif

static int stamp_now(char *buf, size_t cap)
{
    struct timespec ts;
    struct tm tm;
    size_t n = 0;
    int ms = 0;

    // cppcheck-suppress knownConditionTrueFalse ; true only under REMEMBER_TEST_HOOKS
    if (clock_fails() || timespec_get(&ts, TIME_UTC) != TIME_UTC ||
        gmtime_r(&ts.tv_sec, &tm) == NULL) {
        return -1;
    }
    n = strftime(buf, cap, "%Y-%m-%dT%H:%M:%S", &tm);
    if (n == 0U) {
        return -1;
    }
    ms = (int)(ts.tv_nsec / NS_PER_MS);
    if (snprintf(buf + n, cap - n, ".%03dZ", ms) < 0) {
        return -1;
    }
    return 0;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the data dir, the folder, the name: all
static int allow_installed(const char *data, const char *folder, const char *name,
                           PluginTrustKind kind, bool dev, const char *command)
{
    PluginTrustInstalled installed;
    PluginTrustStatus st = PLUGIN_TRUST_OK;
    RememberEnv env = host_now();
    char now[STAMP_CAP];
    int rc = 0;

    memset(&installed, 0, sizeof(installed));
    st = plugin_trust_load_folder(folder, name, kind, path_env(), &installed);
    if (st != PLUGIN_TRUST_OK) {
        plugin_trust_installed_free(&installed);
        return trust_failed(st, kind, name, command);
    }
    installed.subject.dev = dev;
    if (stamp_now(now, sizeof(now)) != 0) {
        plugin_trust_installed_free(&installed);
        err_msg(DIAG_INTERNAL, "can't read the clock");
        return REMEMBER_ERR;
    }
    st = plugin_trust_allow(data, &env, &installed.subject, now);
    plugin_trust_installed_free(&installed);
    if (st != PLUGIN_TRUST_OK) {
        rc = trust_failed(st, kind, name, command);
    }
    return rc;
}

/* ---- index.json crash_loop and the loop-halted marker --------------------------------------- */

static const JsonValue *obj_get(const JsonValue *obj, const char *key)
{
    size_t i = 0;

    if (obj == NULL || obj->type != JSON_OBJECT) {
        return NULL;
    }
    for (i = 0; i < obj->u.object.n; i++) {
        if (strcmp(obj->u.object.members[i].key, key) == 0) {
            return obj->u.object.members[i].value;
        }
    }
    return NULL;
}

static const char *obj_str(const JsonValue *obj, const char *key)
{
    const JsonValue *value = obj_get(obj, key);

    if (value == NULL || value->type != JSON_STRING) {
        return NULL;
    }
    return value->u.string.bytes;
}

/* "<brain>.d/plugins/<name>", heap; NULL when memory runs out. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the brain path, then the plugin name
static char *plugin_data_dir(const char *brain, const char *name)
{
    char *dir = sided(brain, ".d/plugins");
    char *full = NULL;
    int err = 0;

    if (dir != NULL) {
        full = fileio_join(dir, name, &err);
    }
    free(dir);
    return full;
}

static char *index_file(const char *brain, const char *name)
{
    char *folder = plugin_data_dir(brain, name);
    char *path = folder != NULL ? sided(folder, "/index.json") : NULL;

    free(folder);
    return path;
}

typedef struct {
    const char *bytes;
    size_t len;
} Blob;

static int write_blob(FILE *out, const void *ctx)
{
    const Blob *blob = (const Blob *)ctx;

    return fwrite(blob->bytes, 1U, blob->len, out) == blob->len ? 0 : -1;
}

/* Writes a new 0600 file beside path and renames it over path, so a symlink at path is replaced,
   never written through. 0, or -1 with nothing left behind. */
static int replace_file(const char *path, FileWriteFn write_fn, const void *ctx)
{
    int err = 0;
    char *tmp = fileio_sibling_name(path, "tmp", &err);
    int rc = -1;

    if (tmp == NULL) {
        return -1;
    }
    if (fileio_write_new(tmp, write_fn, ctx, &err) == 0 && fileio_rename(tmp, path, &err) == 0) {
        rc = 0;
    } else {
        (void)unlink(tmp);
    }
    free(tmp);
    return rc;
}

/* only NULL clears any string disabled_reason. Otherwise only that value (crash_loop). */
/* The disabled_reason string that clear_reason may clear: any string for only NULL, else only. */
static const JsonValue *reason_member(const JsonValue *root, const char *only)
{
    size_t i = 0;

    for (i = 0; i < root->u.object.n; i++) {
        const JsonValue *value = root->u.object.members[i].value;

        if (strcmp(root->u.object.members[i].key, "disabled_reason") == 0 &&
            value->type == JSON_STRING &&
            (only == NULL || strcmp(value->u.string.bytes, only) == 0)) {
            return value;
        }
    }
    return NULL;
}

/* path's bytes with the source text of value replaced by null. A write that does not land is an
   error (P34-15), not a silent success. */
static int rewrite_null(const char *path, const Blob *src, const JsonValue *value)
{
    const char *bytes = src->bytes;
    size_t len = src->len;
    size_t after = value->src_at + value->src_len;
    size_t total = value->src_at + sizeof("null") - 1U + (len - after);
    char *rewritten = (char *)malloc(total + 1U);
    Blob blob;
    int rc = -1;

    if (rewritten == NULL) {
        return -1;
    }
    memcpy(rewritten, bytes, value->src_at);
    memcpy(rewritten + value->src_at, "null", sizeof("null") - 1U);
    memcpy(rewritten + value->src_at + sizeof("null") - 1U, bytes + after, len - after);
    blob.bytes = rewritten;
    blob.len = total;
    rc = replace_file(path, write_blob, &blob);
    free(rewritten);
    return rc;
}

/* only NULL clears any string disabled_reason. Otherwise only that value (crash_loop). */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the brain path, the name, the one reason
static int clear_reason(const char *brain, const char *name, const char *only)
{
    char *path = index_file(brain, name);
    char *bytes = NULL;
    size_t len = 0;
    int err = 0;
    JsonValue *root = NULL;
    int rc = 0;

    if (path == NULL) {
        return -1;
    }
    if (fileio_read_regular(path, (size_t)PLUGIN_JSON_MAX, &bytes, &len, &err) != 0) {
        rc = err == ENOENT ? 0 : -1; /* no index.json: nothing to clear; unreadable: an error */
    } else {
        const JsonValue *value = NULL;

        if (jsonread_parse(bytes, len, &root) != JSONREAD_OK || root->type != JSON_OBJECT) {
            rc = -1; /* corrupt: crash_loop may still be set, so say so */
        } else {
            value = reason_member(root, only);
        }
        if (value != NULL && value->src_at + value->src_len <= len) {
            Blob src = {bytes, len};

            rc = rewrite_null(path, &src, value);
        }
        jsonread_free(root);
        free(bytes);
    }
    free(path);
    return rc;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the brain path, then the name
int plugin_index_clear_untrusted(const char *brain, const char *name)
{
    return clear_reason(brain, name, "untrusted");
}

static char *halt_file(const char *brain)
{
    return sided(brain, ".d/loop-halted.json");
}

typedef struct {
    char **names;
    char **events;
    size_t n;
} Halts;

static void halts_free(Halts *halts)
{
    size_t i = 0;

    for (i = 0; i < halts->n; i++) {
        free(halts->names[i]);
        free(halts->events[i]);
    }
    free((void *)halts->names);
    free((void *)halts->events);
    memset(halts, 0, sizeof(*halts));
}

/* Adds one halt row; a row with no name string, or no memory for it, is skipped. */
static void halts_add(Halts *halts, const JsonValue *row)
{
    const char *name = obj_str(row, "name");
    const char *event = obj_str(row, "event_id");
    char *dup_name = name != NULL ? dup_text(name) : NULL;
    char *dup_event = dup_name != NULL ? dup_text(event != NULL ? event : "") : NULL;

    if (dup_event == NULL) {
        free(dup_name);
        return;
    }
    halts->names[halts->n] = dup_name;
    halts->events[halts->n] = dup_event;
    halts->n++;
}

static int halts_from(const JsonValue *list, Halts *halts)
{
    size_t cap = list->u.array.n > 0U ? list->u.array.n : 1U;
    size_t i = 0;

    halts->names = (char **)zero_block(cap, sizeof(char *));
    halts->events = (char **)zero_block(cap, sizeof(char *));
    if (halts->names == NULL || halts->events == NULL) {
        free((void *)halts->names);
        free((void *)halts->events);
        memset(halts, 0, sizeof(*halts));
        return -1;
    }
    for (i = 0; i < list->u.array.n; i++) {
        halts_add(halts, list->u.array.items[i]);
    }
    return 0;
}

static int read_halts(const char *path, Halts *halts)
{
    char *bytes = NULL;
    size_t len = 0;
    int err = 0;
    JsonValue *root = NULL;
    const JsonValue *list = NULL;
    int rc = -1;

    memset(halts, 0, sizeof(*halts));
    /* No file is no halts. A file that cannot be read or parsed (too big, cut off) is an
       error, so --ack never writes an empty list over rows it could not see. */
    if (fileio_read_regular(path, (size_t)PLUGIN_JSON_MAX, &bytes, &len, &err) != 0) {
        if (fileio_errno_means_absent(err)) {
            return 0;
        }
        return -1;
    }
    if (jsonread_parse(bytes, len, &root) == JSONREAD_OK && root->type == JSON_OBJECT) {
        list = obj_get(root, "entries");
    }
    if (list != NULL && list->type == JSON_ARRAY) {
        rc = halts_from(list, halts);
    }
    jsonread_free(root);
    free(bytes);
    return rc;
}

static int write_halts_doc(FILE *fp, const void *ctx)
{
    const Halts *halts = (const Halts *)ctx;
    size_t i = 0;

    if (fputs("{\"format\":\"remember-loop-halted\",\"version\":1,\"entries\":[", fp) < 0) {
        return -1;
    }
    for (i = 0; i < halts->n; i++) {
        if ((i > 0U && fputc(',', fp) == EOF) || fputs("{\"name\":", fp) < 0 ||
            output_json_string(fp, halts->names[i]) != 0 || fputs(",\"event_id\":", fp) < 0 ||
            output_json_string(fp, halts->events[i]) != 0 || fputc('}', fp) == EOF) {
            return -1;
        }
    }
    return fputs("]}\n", fp) < 0 ? -1 : 0;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the brain path, then the plugin name
static int ack_halt(const char *brain, const char *name)
{
    char *path = halt_file(brain);
    char *parent = sided(brain, ".d");
    Halts halts;
    int rc = -1;

    if (path != NULL && parent != NULL && mkdir_ok(parent) == 0 && read_halts(path, &halts) == 0) {
        size_t i = 0;
        size_t kept = 0;

        for (i = 0; i < halts.n; i++) {
            if (strcmp(halts.names[i], name) == 0) {
                free(halts.names[i]);
                free(halts.events[i]);
                continue;
            }
            halts.names[kept] = halts.names[i];
            halts.events[kept] = halts.events[i];
            kept++;
        }
        halts.n = kept;
        rc = replace_file(path, write_halts_doc, &halts);
        halts_free(&halts);
    }
    free(parent);
    free(path);
    return rc;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the brain path, then the one plugin or NULL
static void warn_halts(const char *brain, const char *only)
{
    char *path = halt_file(brain);
    Halts halts;
    size_t i = 0;

    if (path == NULL || read_halts(path, &halts) != 0) {
        free(path);
        return;
    }
    free(path);
    for (i = 0; i < halts.n; i++) {
        if (only == NULL || strcmp(only, halts.names[i]) == 0) {
            (void)diag_plugin_loop_halted(halts.names[i], halts.events[i]);
        }
    }
    halts_free(&halts);
}

static int halt_ready(const char *brain, char **path)
{
    char *parent = sided(brain, ".d");

    *path = halt_file(brain);
    if (*path == NULL || parent == NULL || mkdir_ok(parent) != 0) {
        free(parent);
        free(*path);
        *path = NULL;
        return -1;
    }
    free(parent);
    return 0;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the brain path, the plugin name, the event
static int halt_replace_event(Halts *halts, size_t slot, const char *event_id)
{
    char *dup = dup_text(event_id != NULL ? event_id : "");

    if (dup == NULL) {
        return -1;
    }
    free(halts->events[slot]);
    halts->events[slot] = dup;
    return 0;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the plugin name, then the event id
static int halt_append(Halts *halts, const char *name, const char *event_id)
{
    char **new_names = (char **)realloc((void *)halts->names, (halts->n + 1U) * sizeof(*new_names));
    char **new_events =
        (char **)realloc((void *)halts->events, (halts->n + 1U) * sizeof(*new_events));

    if (new_names == NULL || new_events == NULL) {
        // coverage: ignore - realloc OOM keeps whichever array grew
        if (new_names != NULL) {
            halts->names = new_names; // coverage: ignore - realloc OOM
        }
        // coverage: ignore - realloc OOM
        if (new_events != NULL) {
            halts->events = new_events; // coverage: ignore - realloc OOM
        }
        return -1;
    }
    halts->names = new_names;
    halts->events = new_events;
    halts->names[halts->n] = dup_text(name);
    halts->events[halts->n] = dup_text(event_id != NULL ? event_id : "");
    if (halts->names[halts->n] == NULL || halts->events[halts->n] == NULL) {
        free(halts->names[halts->n]);
        free(halts->events[halts->n]);
        return -1;
    }
    halts->n++;
    return 0;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the brain path, the plugin name, the event
int plugin_loop_halt_add(const char *brain, const char *name, const char *event_id)
{
    char *path = NULL;
    Halts halts;
    size_t i = 0;
    int rc = -1;
    bool found = false;

    if (brain == NULL || name == NULL || halt_ready(brain, &path) != 0) {
        return -1;
    }
    if (read_halts(path, &halts) != 0) {
        free(path);
        return -1;
    }
    for (i = 0; i < halts.n; i++) {
        if (strcmp(halts.names[i], name) == 0) {
            if (halt_replace_event(&halts, i, event_id) != 0) {
                halts_free(&halts); // coverage: ignore - OOM replacing the halt event
                free(path);
                return -1;
            }
            found = true;
            break;
        }
    }
    if (!found && halt_append(&halts, name, event_id) != 0) {
        halts_free(&halts); // coverage: ignore - OOM appending a halt
        free(path);
        return -1;
    }
    rc = replace_file(path, write_halts_doc, &halts);
    halts_free(&halts);
    free(path);
    return rc;
}

int plugin_loop_halt_clear_name(const char *brain, const char *name)
{
    if (brain == NULL || name == NULL) {
        return -1;
    }
    return ack_halt(brain, name);
}

int plugin_loop_halt_clear_event(const char *brain, const char *event_id)
{
    char *path = NULL;
    Halts halts;
    size_t i = 0;
    size_t kept = 0;
    int rc = -1;

    if (brain == NULL || event_id == NULL || halt_ready(brain, &path) != 0) {
        return -1;
    }
    if (read_halts(path, &halts) != 0) {
        free(path);
        return -1;
    }
    for (i = 0; i < halts.n; i++) {
        if (strcmp(halts.events[i], event_id) == 0) {
            free(halts.names[i]);
            free(halts.events[i]);
            continue;
        }
        halts.names[kept] = halts.names[i];
        halts.events[kept] = halts.events[i];
        kept++;
    }
    halts.n = kept;
    rc = replace_file(path, write_halts_doc, &halts);
    halts_free(&halts);
    free(path);
    return rc;
}

void plugin_loop_halt_warn(const char *brain)
{
    if (brain != NULL) {
        warn_halts(brain, NULL);
    }
}

static int index_write_bytes(const char *path, char *rewritten, size_t total)
{
    Blob blob;
    int rc = -1;

    rewritten[total] = '\0';
    blob.bytes = rewritten;
    blob.len = total;
    rc = replace_file(path, write_blob, &blob);
    free(rewritten);
    return rc;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the index path, then the file bytes
static int index_splice_reason(const char *path, const char *bytes, size_t len,
                               const JsonValue *value)
{
    size_t after = 0;
    const char *quoted = "\"untrusted\"";
    size_t qlen = 0;
    size_t total = 0;
    char *rewritten = NULL;

    if (value->src_at + value->src_len > len) {
        return -1;
    }
    after = value->src_at + value->src_len;
    qlen = strlen(quoted);
    total = value->src_at + qlen + (len - after);
    rewritten = (char *)malloc(total + 1U);
    if (rewritten == NULL) {
        return -1;
    }
    memcpy(rewritten, bytes, value->src_at);
    memcpy(rewritten + value->src_at, quoted, qlen);
    memcpy(rewritten + value->src_at + qlen, bytes + after, len - after);
    return index_write_bytes(path, rewritten, total);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the index path, then the file bytes
static int index_insert_reason(const char *path, const char *bytes, size_t len)
{
    size_t i = len;
    const char *ins = NULL;
    size_t ilen = 0;
    size_t total = 0;
    char *rewritten = NULL;

    while (i > 0U && (bytes[i - 1U] == '\n' || bytes[i - 1U] == ' ' || bytes[i - 1U] == '\t' ||
                      bytes[i - 1U] == '\r')) {
        i--;
    }
    if (i == 0U || bytes[i - 1U] != '}') {
        return -1;
    }
    ins = len > 2U && bytes[1] != '}' ? ",\"disabled_reason\":\"untrusted\""
                                      : "\"disabled_reason\":\"untrusted\"";
    ilen = strlen(ins);
    total = (i - 1U) + ilen + (len - (i - 1U));
    rewritten = (char *)malloc(total + 1U);
    if (rewritten == NULL) {
        return -1;
    }
    memcpy(rewritten, bytes, i - 1U);
    memcpy(rewritten + i - 1U, ins, ilen);
    memcpy(rewritten + i - 1U + ilen, bytes + i - 1U, len - (i - 1U));
    return index_write_bytes(path, rewritten, total);
}

/* Set disabled_reason to untrusted without dropping the other index.json fields (H-13.2). */
int plugin_index_set_untrusted(const char *brain, const char *name)
{
    char *path = NULL;
    char *bytes = NULL;
    size_t len = 0;
    int err = 0;
    JsonValue *root = NULL;
    const JsonValue *value = NULL;
    int rc = -1;

    if (brain == NULL || name == NULL) {
        return -1;
    }
    path = index_file(brain, name);
    if (path == NULL) {
        return -1;
    }
    {
        char *folder = plugin_data_dir(brain, name);
        char *plugins = sided(brain, ".d/plugins");

        if (folder == NULL || plugins == NULL || mkdir_ok(plugins) != 0 || mkdir_ok(folder) != 0) {
            free(folder);
            free(plugins);
            free(path);
            return -1;
        }
        free(folder);
        free(plugins);
    }
    if (fileio_read_regular(path, (size_t)PLUGIN_JSON_MAX, &bytes, &len, &err) != 0) {
        static const char k_new[] = "{\"disabled_reason\":\"untrusted\"}\n";
        Blob blob = {k_new, sizeof(k_new) - 1U};

        rc = err == ENOENT ? replace_file(path, write_blob, &blob) : -1;
        free(path);
        return rc;
    }
    if (jsonread_parse(bytes, len, &root) != JSONREAD_OK || root->type != JSON_OBJECT) {
        jsonread_free(root);
        free(bytes);
        free(path);
        return -1;
    }
    value = obj_get(root, "disabled_reason");
    if (value != NULL && value->type == JSON_STRING &&
        strcmp(value->u.string.bytes, "untrusted") == 0) {
        rc = 0;
    } else if (value != NULL) {
        rc = index_splice_reason(path, bytes, len, value);
    } else {
        rc = index_insert_reason(path, bytes, len);
    }
    jsonread_free(root);
    free(bytes);
    free(path);
    return rc;
}

/* ---- hooks.log ------------------------------------------------------------------------------ */

/* One field of "YYYY-MM-DDTHH:MM:SS": digits, then sep when sep is not NUL. */
static bool stamp_field(const char **cursor, char sep, int *out)
{
    char *end = NULL;
    long value = 0;

    errno = 0;
    value = strtol(*cursor, &end, DECIMAL);
    if (end == *cursor || errno != 0 || value < 0 || value > INT_MAX ||
        (sep != '\0' && *end != sep)) {
        return false;
    }
    *out = (int)value;
    *cursor = sep != '\0' ? end + 1 : end;
    return true;
}

/* Reads "YYYY-MM-DDTHH:MM:SS" (anything may follow) into the UTC fields of tm. */
static bool parse_stamp(const char *text, struct tm *out)
{
    int field[STAMP_FIELDS] = {0, 0, 0, 0, 0, 0};
    static const char seps[STAMP_FIELDS] = {'-', '-', 'T', ':', ':', '\0'};
    const char *cursor = text;
    size_t i = 0;

    if (text == NULL) {
        return false;
    }
    for (i = 0; i < (size_t)STAMP_FIELDS; i++) {
        if (!stamp_field(&cursor, seps[i], &field[i])) {
            return false;
        }
    }
    memset(out, 0, sizeof(*out));
    out->tm_year = field[0] - YEAR_BASE;
    out->tm_mon = field[1] - 1;
    out->tm_mday = field[2];
    out->tm_hour = field[3];
    out->tm_min = field[4];
    out->tm_sec = field[STAMP_FIELDS - 1];
    return true;
}

/* The instant of an "at" stamp, or -1. */
static time_t stamp_time(const char *text)
{
    struct tm utc;

    if (!parse_stamp(text, &utc)) {
        return (time_t)-1;
    }
    return timegm(&utc);
}

static bool stamp_old(const char *line, time_t now)
{
    const char *at = strstr(line, "\"at\":\"");
    time_t then = at != NULL ? stamp_time(at + AT_KEY_LEN) : (time_t)-1;

    if (then == (time_t)-1) {
        return false;
    }
    if (now > then && (now - then) > (time_t)LOG_DAYS * DAY_SECONDS) {
        return true;
    }
    return false;
}

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} Buf;

/* Appends text (n bytes) and a newline. 0, or -1 when memory runs out. */
static int buf_line(Buf *buf, const char *text, size_t n)
{
    if (buf->data == NULL || buf->len + n + 1U > buf->cap) {
        size_t next = buf->cap == 0U ? n + 1U : buf->cap * 2U;
        char *grown = NULL;

        if (next < buf->len + n + 1U) {
            next = buf->len + n + 1U;
        }
        grown = (char *)realloc(buf->data, next);
        if (grown == NULL) {
            return -1;
        }
        buf->data = grown;
        buf->cap = next;
    }
    memcpy(buf->data + buf->len, text, n);
    buf->len += n;
    buf->data[buf->len++] = '\n';
    return 0;
}

/* What a purge keeps (the lines to write back), whether it dropped any, and the clock it used. */
typedef struct {
    Buf kept;
    time_t now;
    bool dropped;
    // NOLINTNEXTLINE(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers) explicit tail
    char pad_[7];
} Purge;

/* Keeps one log line unless it is empty or older than LOG_DAYS. */
static int keep_line(const char *text, size_t n, Purge *purge)
{
    char *line = (char *)malloc(n + 1U);
    int rc = 0;

    if (line == NULL) {
        return -1;
    }
    memcpy(line, text, n);
    line[n] = '\0';
    if (line[0] != '\0' && stamp_old(line, purge->now)) {
        purge->dropped = true;
    } else if (line[0] != '\0') {
        rc = buf_line(&purge->kept, line, n);
    }
    free(line);
    return rc;
}

static int keep_recent(const char *bytes, size_t len, Purge *purge)
{
    const char *p = bytes;
    const char *end = bytes + len;
    int rc = 0;

    while (rc == 0 && p < end) {
        const char *newline = (const char *)memchr(p, '\n', (size_t)(end - p));
        size_t n = newline != NULL ? (size_t)(newline - p) : (size_t)(end - p);

        rc = keep_line(p, n, purge);
        if (newline == NULL) {
            break;
        }
        p = newline + 1;
    }
    return rc;
}

static int purge_old(const char *path, time_t now)
{
    char *bytes = NULL;
    size_t len = 0;
    int err = 0;
    Purge purge = {{NULL, 0U, 0U}, now, false, {0}};
    int rc = 0;

    if (fileio_read_regular(path, (size_t)LOG_SCAN_MAX, &bytes, &len, &err) != 0) {
        return 0;
    }
    rc = keep_recent(bytes, len, &purge);
    free(bytes);
    if (rc == 0 && purge.dropped && purge.kept.len == 0U) {
        (void)unlink(path);
    } else if (rc == 0 && purge.dropped) {
        /* A new 0600 file renamed over the log, so a symlink at the log's path is replaced,
           never written through (the append already opens with O_NOFOLLOW). */
        Blob blob = {purge.kept.data, purge.kept.len};

        rc = replace_file(path, write_blob, &blob);
    }
    free(purge.kept.data);
    return rc;
}

static char *log_slot(const char *path, int n)
{
    return str_fmt("%s.%d", path, n);
}

static void rotate_log(const char *path)
{
    char *third = log_slot(path, 3);
    char *second = log_slot(path, 2);
    char *first = log_slot(path, 1);

    if (third != NULL) {
        (void)unlink(third);
    }
    if (second != NULL && first != NULL) {
        (void)rename(second, third);
        (void)rename(first, second);
    }
    if (first != NULL) {
        (void)rename(path, first);
    }
    free(third);
    free(second);
    free(first);
}

static long file_size(const char *path)
{
    struct stat st;

    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        return 0;
    }
    return (long)st.st_size;
}

/* cppcheck-suppress staticFunction ; public API (cmd_plugin.h) */
int plugin_hooks_log_append(const char *brain_path, const char *line)
{
    char *path = NULL;
    char *parent = NULL;
    time_t now = time(NULL);
    int slot = 0;
    int fd = -1;
    size_t n = 0;
    ssize_t w = 0;

    if (brain_path == NULL || line == NULL || line[0] == '\0') {
        return -1;
    }
    path = sided(brain_path, ".d/hooks.log");
    parent = sided(brain_path, ".d");
    if (path == NULL || parent == NULL || mkdir_ok(parent) != 0) {
        free(path);
        free(parent);
        return -1;
    }
    free(parent);
    if (purge_old(path, now) != 0) {
        free(path);
        return -1;
    }
    for (slot = 1; slot <= LOG_KEEP; slot++) {
        char *turned = log_slot(path, slot);

        if (turned != NULL) {
            (void)purge_old(turned, now);
            free(turned);
        }
    }
    if (file_size(path) >= LOG_MAX_BYTES) {
        rotate_log(path);
    }
    fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, MODE_FILE);
    free(path);
    if (fd < 0) {
        return -1;
    }
    (void)fchmod(fd, MODE_FILE);
    n = strlen(line);
    w = write(fd, line, n);
    if (w == (ssize_t)n) {
        w = write(fd, "\n", 1U);
    }
    (void)close(fd);
    return w == 1 ? 0 : -1;
}

/* cppcheck-suppress staticFunction ; public API (cmd_plugin.h) */
int plugin_log_stdin_wait(int ms)
{
    struct pollfd pfd;
    char byte = 0;
    int rc = 0;

    pfd.fd = fileno(stdin);
    pfd.events = POLLIN;
    if (pfd.fd < 0) {
        return 0;
    }
    rc = poll(&pfd, 1, ms);
    if (rc < 0 || (rc > 0 && ((unsigned int)pfd.revents & (unsigned int)POLLIN) == 0U)) {
        return 0;
    }
    if (rc == 0) {
        return 1;
    }
    if (read(pfd.fd, &byte, 1) <= 0) {
        return 0;
    }
    return 0;
}

static int follow_more(void)
{
    if (g_rounds >= 0) {
        if (g_rounds == 0) {
            g_rounds = -1;
            return 0;
        }
        g_rounds--;
        return 1;
    }
    return plugin_log_stdin_wait(FOLLOW_WAIT_MS);
}

/* ---- settings -------------------------------------------------------------------------------- */

static int register_manifest(const Store *store, const PluginManifest *man)
{
    SettingsRegistry *reg = store_settings_registry_mut(store);
    PluginSettingsStatus st = PLUGIN_SETTINGS_OOM;

    if (reg == NULL) {
        err_msg(DIAG_INTERNAL, "internal error");
        return -1;
    }
    st = plugin_settings_register(man, reg);
    if (st == PLUGIN_SETTINGS_OOM) {
        err_msg(DIAG_OUT_OF_MEMORY, "out of memory");
        return -1;
    }
    return 0;
}

/* "unknown setting <key>: plugin <name> isn't installed." with its fix, then rc. */
static int unknown_setting(const char *key, const char *name, int rc)
{
    char *msg = str_fmt("unknown setting \"%s\": plugin %s isn't installed.", key, name);

    if (msg == NULL) {
        err_msg(DIAG_OUT_OF_MEMORY, "out of memory");
        return REMEMBER_ERR;
    }
    (void)diag_error_fix(DIAG_SETTING_UNKNOWN, msg,
                         "Run 'remember settings list' to see all settings.");
    free(msg);
    return rc;
}

/* 0 when the plugin is installed and trusted, so it may be enabled; else a message was printed. */
static int trust_gate(const char *data, const char *name)
{
    char plugins[REMEMBER_PATH_MAX];
    int resolved = plugin_resolve_plugins_dir(plugins, sizeof(plugins));
    PluginTrustStatus ts = PLUGIN_TRUST_UNTRUSTED;

    /* A path that does not resolve was already reported while loading the registry.
       With no folder, the plugin is not trusted. */
    if (resolved == 0) {
        ts = plugin_trust_check_installed_in(data, plugins, name, path_env());
    }
    if (ts == PLUGIN_TRUST_OOM) {
        err_msg(DIAG_OUT_OF_MEMORY, "out of memory");
        return -1;
    }
    if (ts != PLUGIN_TRUST_OK) {
        (void)diag_plugin_untrusted_error(name);
        return -1;
    }
    return 0;
}

static int set_enabled(Store *store, const char *data, const char *name, bool enable,
                       SettingLayer layer)
{
    char key[SETTING_KEY_MAX + 1];
    const char *items[1];
    SettingWrite write;
    SettingWriteResult result;
    char userdb[REMEMBER_PATH_MAX];
    char err[ERR_CAP];
    SettingStatus st = SETTING_OK;

    items[0] = tf(enable);
    (void)snprintf(key, sizeof(key), "plugin.%s.enabled", name);
    if (enable && trust_gate(data, name) != 0) {
        return REMEMBER_ERR;
    }
    memset(&write, 0, sizeof(write));
    memset(&result, 0, sizeof(result));
    err[0] = '\0';
    if (util_resolve_user_db_path(app_env(), userdb, sizeof(userdb), err, sizeof(err)) != 0) {
        err_msg(DIAG_CANNOT_OPEN, err[0] != '\0' ? err : "can't find user.db");
        return REMEMBER_ERR;
    }
    write.key = key;
    write.items = items;
    write.nitems = 1U;
    write.layer = layer;
    st = store_setting_set(store, userdb, &write, &result, err, sizeof(err));
    if (st != SETTING_OK) {
        return unknown_setting(key, name,
                               st == SETTING_ERR_UNKNOWN ? REMEMBER_NOT_FOUND : REMEMBER_ERR);
    }
    if (enable && clear_reason(store_path(store), name, "crash_loop") != 0) {
        err_msg(DIAG_IO_ERROR, "can't update index.json.");
        return REMEMBER_ERR;
    }
    return 0;
}

static void warn_unknown(const PluginManifest *man, const char *path)
{
    size_t i = 0;

    for (i = 0; i < man->nwarnings; i++) {
        (void)diag_unknown_field((DiagUnknownField){.path = path, .name = man->warnings[i].field});
    }
}

static int report_manifest(const PluginManifest *man)
{
    size_t i = 0;

    if (man->nerrors == 0U) {
        return 0;
    }
    for (i = 0; i < man->nerrors; i++) {
        (void)diag_error_fix(DIAG_PLUGIN_MANIFEST_INVALID, man->errors[i].message,
                             man->errors[i].fix);
    }
    return REMEMBER_ERR;
}

static int processes_off(const char *command)
{
    char *message =
        str_fmt("this build of remember can't start programs, so it can't run \"%s\".", command);

    if (message == NULL) {
        err_msg(DIAG_OUT_OF_MEMORY, "out of memory");
        return REMEMBER_ERR;
    }
    (void)diag_error_fix(DIAG_PLUGIN_UNSUPPORTED, message,
                         "Use a build of remember that can start programs.");
    free(message);
    return REMEMBER_ERR;
}

/* ---- install slot ---------------------------------------------------------------------------- */

typedef struct {
    char *dest;
    char *backup;
    bool ours; /* dest is free for this install: it was absent or its old folder was moved aside */
    // NOLINTNEXTLINE(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers) explicit tail
    char pad_[7];
} Slot;

static void slot_clear(Slot *slot)
{
    free(slot->dest);
    free(slot->backup);
    memset(slot, 0, sizeof(*slot));
}

static int slot_take(Slot *slot, const char *dest)
{
    char *aside = NULL;
    int err = 0;

    memset(slot, 0, sizeof(*slot));
    slot->dest = dup_text(dest);
    if (slot->dest == NULL) {
        return -1;
    }
    if (!fileio_exists(dest)) {
        slot->ours = true;
        return 0;
    }
    aside = fileio_sibling_name(dest, "old", &err);
    if (aside == NULL) {
        return -1;
    }
    /* backup is set only once the rename landed: rollback must not delete an install it never
       moved aside. */
    if (fileio_rename(dest, aside, &err) != 0) {
        free(aside);
        return -1;
    }
    slot->backup = aside;
    slot->ours = true;
    return 0;
}

/* Takes a path that must not exist, with one exclusive mkdir: 0 made (rollback deletes it), 1
   something is there already (a folder, a file, a link; nothing is touched), 2 the folder above
   does not let this user create it, -1 failed. */
static int slot_create(Slot *slot, const char *dest)
{
    int err = 0;

    memset(slot, 0, sizeof(*slot));
    slot->dest = dup_text(dest);
    if (slot->dest == NULL) {
        return -1;
    }
    if (fileio_mkdir(dest, &err) != 0) {
        if (err == EEXIST) {
            return 1;
        }
        return err == EACCES || err == EPERM ? 2 : -1;
    }
    slot->ours = true;
    return 0;
}

static void slot_rollback(Slot *slot)
{
    int err = 0;

    if (slot->ours && slot->dest != NULL && fileio_exists(slot->dest)) {
        fileio_remove_tree(slot->dest);
    }
    if (slot->backup != NULL) {
        (void)fileio_rename(slot->backup, slot->dest, &err);
    }
    slot_clear(slot);
}

static void slot_keep(Slot *slot)
{
    if (slot->backup != NULL) {
        fileio_remove_tree(slot->backup);
    }
    slot_clear(slot);
}

static int read_manifest_file(const char *path, PluginManifest **man, char **bytes)
{
    size_t len = 0;
    int err = 0;
    PluginParseStatus parsed = PLUGIN_PARSE_SYNTAX;

    *man = NULL;
    *bytes = NULL;
    if (fileio_read_regular(path, (size_t)PLUGIN_JSON_MAX, bytes, &len, &err) != 0) {
        err_msg(DIAG_CANNOT_OPEN, "can't read plugin.json.");
        return REMEMBER_ERR;
    }
    parsed = plugin_manifest_parse(*bytes, len, man);
    if (parsed == PLUGIN_PARSE_OOM || *man == NULL) {
        free(*bytes);
        *bytes = NULL;
        err_msg(DIAG_OUT_OF_MEMORY, "out of memory");
        return REMEMBER_ERR;
    }
    return 0;
}

static int finish_install(Store *store, const char *data, const char *folder,
                          const PluginManifest *man, PluginTrustKind kind, bool dev,
                          bool write_enabled, const char *command)
{
    int rc = allow_installed(data, folder, man->name, kind, dev, command);

    if (rc != 0) {
        return rc;
    }
    if (!write_enabled) {
        return 0;
    }
    if (register_manifest(store, man) != 0) {
        return REMEMBER_ERR;
    }
    return set_enabled(store, data, man->name, true, SETTING_LAYER_USER);
}

/* plugin.add.result data. */
static int print_added(const char *name, const char *path, bool dev, bool updated)
{
    if (fputs("{\"name\":", app_out()) < 0 || output_json_string(app_out(), name) != 0 ||
        fputs(",\"path\":", app_out()) < 0 || output_json_string(app_out(), path) != 0 ||
        fprintf(app_out(), ",\"dev\":%s,\"updated\":%s}", tf(dev), tf(updated)) < 0) {
        return REMEMBER_ERR;
    }
    return 0;
}

typedef struct {
    const char *dir;
    bool dev;
    // NOLINTNEXTLINE(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers) explicit tail
    char pad_[7];
} AddArgs;

/* The one usage line every plugin option parser prints for an option it does not know. */
static void unknown_option(const char *arg)
{
    err_fmt(DIAG_USAGE, "unknown option '%s'", arg);
}

static int parse_add(int argc, const char **argv, AddArgs *args)
{
    int i = 0;

    memset(args, 0, sizeof(*args));
    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--dev") == 0) {
            args->dev = true;
        } else if (argv[i][0] == '-') {
            unknown_option(argv[i]);
            return REMEMBER_ERR;
        } else if (args->dir != NULL) {
            err_msg(DIAG_USAGE, "plugin add takes one directory");
            return REMEMBER_ERR;
        } else {
            args->dir = argv[i];
        }
    }
    if (args->dir == NULL) {
        err_msg(DIAG_USAGE, "plugin add needs a directory");
        return REMEMBER_ERR;
    }
    return 0;
}

/* The manifest in dir, with its unknown-field warnings printed and its errors reported. */
static int load_new_manifest(const char *dir, PluginManifest **man)
{
    char *json_path = sided(dir, "/plugin.json");
    char *bytes = NULL;
    int rc = REMEMBER_ERR;

    if (json_path == NULL) {
        err_msg(DIAG_OUT_OF_MEMORY, "out of memory");
        return REMEMBER_ERR;
    }
    rc = read_manifest_file(json_path, man, &bytes);
    if (rc == 0) {
        warn_unknown(*man, json_path);
        free(bytes);
        if (report_manifest(*man) != 0) {
            plugin_manifest_free(*man);
            *man = NULL;
            rc = REMEMBER_ERR;
        }
    }
    free(json_path);
    return rc;
}

/* The refusals that come before anything is copied. 0 to go on, else the exit code. */
static int add_preflight(const AddArgs *args, const PluginManifest *man, const char *plugins)
{
    const char *ran = man->nentries > 0U ? man->entries[0].run.argv[0] : man->name;

    if (!events_processes()) {
        return processes_off(ran);
    }
    /* A host confirm callback is enough. A terminal is required only when none is set. */
    if (args->dev && host_now().confirm == NULL && !terminal_now()) {
        return diag_plugin_approval(PLUGIN_TRUST_NO_CALLBACK, PLUGIN_TRUST_KIND_PLUGIN, man->name,
                                    "remember plugin add --dev");
    }
    if (mkdir_ok(plugins) != 0) {
        err_msg(DIAG_IO_ERROR, "can't create the plugins folder.");
        return REMEMBER_ERR;
    }
    return 0;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the data dir, then the plugin folder
static int install_dev(Store *store, bool json, const char *data, const char *dir,
                       const PluginManifest *man)
{
    char *real = realpath(dir, NULL);
    int rc = REMEMBER_ERR;

    if (real == NULL) {
        err_msg(DIAG_CANNOT_OPEN, "can't read the plugin folder.");
        return REMEMBER_ERR;
    }
    rc = finish_install(store, data, real, man, PLUGIN_TRUST_KIND_PLUGIN, true, true,
                        "remember plugin add --dev");
    if (rc == 0 && json) {
        rc = print_added(man->name, real, true, false);
    }
    free(real);
    return rc;
}

static int install_copy(Store *store, bool json, const Paths *paths, const char *dir,
                        const PluginManifest *man)
{
    int err = 0;
    char *dest = fileio_join(paths->plugins, man->name, &err);
    Slot slot;
    int rc = 0;

    memset(&slot, 0, sizeof(slot));
    if (dest == NULL || slot_take(&slot, dest) != 0 || copy_tree(dir, dest, 0) != 0) {
        slot_rollback(&slot);
        free(dest);
        err_msg(DIAG_IO_ERROR, "can't copy the plugin folder.");
        return REMEMBER_ERR;
    }
    rc = finish_install(store, paths->data, dest, man, PLUGIN_TRUST_KIND_PLUGIN, false, true,
                        "remember plugin add");
    if (rc != 0) {
        slot_rollback(&slot);
    } else {
        bool updated = false;

        if (slot.backup != NULL) {
            updated = true;
        }

        slot_keep(&slot);
        if (json) {
            rc = print_added(man->name, dest, false, updated);
        }
    }
    free(dest);
    return rc;
}

static int add_plugin(Store *store, bool json, int argc, const char **argv)
{
    AddArgs args;
    Paths paths;
    PluginManifest *man = NULL;
    int rc = parse_add(argc, argv, &args);

    if (rc != 0 || data_paths(&paths) != 0) {
        return REMEMBER_ERR;
    }
    rc = load_new_manifest(args.dir, &man);
    if (rc != 0) {
        return rc;
    }
    rc = add_preflight(&args, man, paths.plugins);
    if (rc == 0 && args.dev) {
        rc = install_dev(store, json, paths.data, args.dir, man);
    } else if (rc == 0) {
        rc = install_copy(store, json, &paths, args.dir, man);
    }
    plugin_manifest_free(man);
    return rc;
}

/* ---- hook ------------------------------------------------------------------------------------ */

typedef struct {
    const char *args[PLUGIN_ARGS_MAX];
    const char *events[PLUGIN_EVENTS_MAX];
    const char *tags_any[PLUGIN_TAGS_MAX];
    const char *tags_all[PLUGIN_TAGS_MAX];
    const char *created[PLUGIN_ACTORS_MAX];
    const char *updated[PLUGIN_ACTORS_MAX];
    const char *bins[PLUGIN_BINS_MAX];
    const char *origins[PLUGIN_ORIGINS_MAX];
    const char *caused[PLUGIN_CAUSE_MAX];
    size_t nargs;
    size_t nevents;
    size_t nany;
    size_t nall;
    size_t ncreated;
    size_t nupdated;
    size_t nbins;
    size_t norigins;
    size_t ncaused;
    bool disabled;
    bool has_timeout;
    // NOLINTNEXTLINE(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers) explicit tail
    char pad_[6];
    char name[NAME_CAP];
    char timeout[NORM_MEASURE_CANON_CAP];
    char cwd[REMEMBER_PATH_MAX];
    // NOLINTNEXTLINE(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers) explicit tail
    char tail_[7];
} HookSpec;

/* The --flags that take one value after them. */
static const char *const k_value_flags[] = {
    "--event", "--tag-any", "--tag-all",       "--created-by", "--updated-by",
    "--bin",   "--origin",  "--not-caused-by", "--timeout",    "--cwd",
};

static bool is_value_flag(const char *arg)
{
    size_t i = 0;

    for (i = 0; i < sizeof(k_value_flags) / sizeof(k_value_flags[0]); i++) {
        if (strcmp(arg, k_value_flags[i]) == 0) {
            return true;
        }
    }
    return false;
}

static bool is_hook_flag(const char *arg)
{
    if (is_value_flag(arg) || strcmp(arg, "--command") == 0 || strcmp(arg, "--disabled") == 0) {
        return true;
    }
    return false;
}

/* One list a hook flag fills: its flag, the items, how many, and the most it holds. */
typedef struct {
    const char *flag;
    const char **dst;
    size_t *count;
    size_t max;
} ListSlot;

static int take_list(const ListSlot *slot, const char *value)
{
    if (*slot->count >= slot->max) {
        err_fmt(DIAG_USAGE, "too many %s", slot->flag);
        return -1;
    }
    slot->dst[(*slot->count)++] = value;
    return 0;
}

static void hook_slots(HookSpec *spec, ListSlot *slots)
{
    const ListSlot made[LIST_SLOTS] = {
        {"--command", spec->args, &spec->nargs, PLUGIN_ARGS_MAX},
        {"--event", spec->events, &spec->nevents, PLUGIN_EVENTS_MAX},
        {"--tag-any", spec->tags_any, &spec->nany, PLUGIN_TAGS_MAX},
        {"--tag-all", spec->tags_all, &spec->nall, PLUGIN_TAGS_MAX},
        {"--created-by", spec->created, &spec->ncreated, PLUGIN_ACTORS_MAX},
        {"--updated-by", spec->updated, &spec->nupdated, PLUGIN_ACTORS_MAX},
        {"--bin", spec->bins, &spec->nbins, PLUGIN_BINS_MAX},
        {"--origin", spec->origins, &spec->norigins, PLUGIN_ORIGINS_MAX},
        {"--not-caused-by", spec->caused, &spec->ncaused, PLUGIN_CAUSE_MAX},
    };

    memcpy(slots, made, sizeof(made));
}

static bool fold_name(const char *typed, char *out, size_t cap)
{
    size_t n = 0;
    size_t i = 0;

    if (typed == NULL) {
        return false;
    }
    n = strlen(typed);
    if (n == 0U || n > (size_t)PLUGIN_NAME_CAP || n >= cap) {
        return false;
    }
    for (i = 0; i < n; i++) {
        char ch = typed[i];

        if (ch == '-') {
            ch = '_';
        }
        if (i == 0U && (ch < 'a' || ch > 'z')) {
            return false;
        }
        if (i > 0U && !((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_')) {
            return false;
        }
        out[i] = ch;
    }
    out[n] = '\0';
    return true;
}

/* A typed NAME is one plugin name segment, ^[a-z][a-z0-9_]{0,39}$, before it is joined into a
   path. Only such a name can be installed, so any other one is not installed. */
static bool name_ok(const char *name)
{
    char folded[NAME_CAP];

    if (name != NULL && strchr(name, '-') == NULL && fold_name(name, folded, sizeof(folded))) {
        return true;
    }
    return false;
}

static int expand_cwd(const char *cwd, char *out, size_t cap)
{
    const EngineEnv *env = app_env();
    const char *home = env != NULL ? env->home_dir : NULL;
    const char *use = cwd != NULL ? cwd : "~";

    if (strcmp(use, "~") == 0) {
        if (home == NULL || strlen(home) >= cap) {
            return -1;
        }
        memcpy(out, home, strlen(home) + 1U);
        return 0;
    }
    if (strncmp(use, "~/", 2) == 0) {
        if (home == NULL || snprintf(out, cap, "%s%s", home, use + 1) >= (int)cap) {
            return -1;
        }
        return 0;
    }
    if (use[0] != '/') {
        return -1;
    }
    if (strlen(use) >= cap) {
        return -1;
    }
    memcpy(out, use, strlen(use) + 1U);
    return 0;
}

static int hook_timeout(HookSpec *spec, const char *value)
{
    long long ms = 0;

    if (!norm_duration_canonical(value, &ms, spec->timeout, sizeof(spec->timeout)) ||
        ms < HOOK_TIMEOUT_MIN_MS || ms > HOOK_TIMEOUT_MAX_MS) {
        err_msg(DIAG_USAGE, "invalid --timeout (must be 1s..1h)");
        return -1;
    }
    spec->has_timeout = true;
    return 0;
}

/* One flag and its value. Every value flag that is not --timeout or --cwd is a list flag, and
   --not-caused-by is the last slot. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the flag, then its value
static int hook_option(HookSpec *spec, const ListSlot *slots, const char *flag, const char *value)
{
    size_t i = 0;

    if (strcmp(flag, "--timeout") == 0) {
        return hook_timeout(spec, value);
    }
    if (strcmp(flag, "--cwd") == 0) {
        if (expand_cwd(value, spec->cwd, sizeof(spec->cwd)) != 0) {
            err_msg(DIAG_USAGE, "invalid --cwd (must be absolute, or ~)");
            return -1;
        }
        return 0;
    }
    while (i + 1U < (size_t)LIST_SLOTS && strcmp(flag, slots[i].flag) != 0) {
        i++;
    }
    return take_list(&slots[i], value);
}

/* The values after --command, up to the next hook flag. After "--", every value is taken. */
static int hook_command(const ListSlot *slot, int argc, const char **argv, int *pos)
{
    int i = *pos;
    bool literal = false;

    while (i < argc && (literal || !is_hook_flag(argv[i]))) {
        if (!literal && strcmp(argv[i], "--") == 0) {
            literal = true;
        } else if (take_list(slot, argv[i]) != 0) {
            return -1;
        }
        i++;
    }
    *pos = i;
    return 0;
}

/* The checks and defaults once every flag is read. */
static int hook_finish(HookSpec *spec)
{
    if (spec->nargs == 0U || spec->nevents == 0U) {
        err_msg(DIAG_USAGE, "plugin hook needs --command and --event");
        return -1;
    }
    if (spec->cwd[0] == '\0' && expand_cwd(NULL, spec->cwd, sizeof(spec->cwd)) != 0) {
        err_msg(DIAG_USAGE, "invalid --cwd (must be absolute, or ~)");
        return -1;
    }
    if (spec->norigins == 0U) {
        spec->origins[0] = "local";
        spec->norigins = 1U;
    }
    return 0;
}

static int parse_hook(int argc, const char **argv, HookSpec *spec)
{
    ListSlot slots[LIST_SLOTS];
    int i = 1;
    int rc = 0;

    memset(spec, 0, sizeof(*spec));
    hook_slots(spec, slots);
    /* The name may come before or after the flags: remember_call puts flags first. */
    i = 0;
    while (rc == 0 && i < argc) {
        const char *arg = argv[i];

        if (strcmp(arg, "--command") == 0) {
            i++;
            rc = hook_command(&slots[0], argc, argv, &i);
        } else if (strcmp(arg, "--disabled") == 0) {
            spec->disabled = true;
            i++;
        } else if (is_value_flag(arg) && i + 1 < argc) {
            rc = hook_option(spec, slots, arg, argv[i + 1]);
            i += 2;
        } else if (is_value_flag(arg)) {
            err_fmt(DIAG_USAGE, "%s needs a value", arg);
            rc = -1;
        } else if (arg[0] == '-') {
            unknown_option(arg);
            rc = -1;
        } else if (spec->name[0] != '\0') {
            err_msg(DIAG_USAGE, "plugin hook takes one name");
            rc = -1;
        } else if (!fold_name(arg, spec->name, sizeof(spec->name))) {
            err_msg(DIAG_USAGE, "invalid plugin name");
            rc = -1;
        } else {
            i++;
        }
    }
    if (rc == 0 && spec->name[0] == '\0') {
        err_msg(DIAG_USAGE, "invalid plugin name");
        return -1;
    }
    return rc == 0 ? hook_finish(spec) : -1;
}

static int write_string_list(FILE *fp, const char *key, const char *const *items, size_t n,
                             bool *first)
{
    size_t i = 0;

    if (n == 0U) {
        return 0;
    }
    if (!*first && fputc(',', fp) == EOF) {
        return -1;
    }
    *first = false;
    if (fprintf(fp, "\"%s\":[", key) < 0) {
        return -1;
    }
    for (i = 0; i < n; i++) {
        if (i > 0U && fputc(',', fp) == EOF) {
            return -1;
        }
        if (output_json_string(fp, items[i]) != 0) {
            return -1;
        }
    }
    return fputc(']', fp) == EOF ? -1 : 0;
}

static int write_str_array(FILE *fp, const char *const *items, size_t n)
{
    size_t i = 0;

    if (fputc('[', fp) == EOF) {
        return -1;
    }
    for (i = 0; i < n; i++) {
        if ((i > 0U && fputc(',', fp) == EOF) || output_json_string(fp, items[i]) != 0) {
            return -1;
        }
    }
    return fputc(']', fp) == EOF ? -1 : 0;
}

static int write_hook_filter(FILE *fp, const HookSpec *spec)
{
    bool first = true;
    bool tag_first = true;

    /* origins is never empty (hook_finish defaults it to local), so tags always follows a comma. */
    if (write_string_list(fp, "origins", spec->origins, spec->norigins, &first) != 0) {
        return -1;
    }
    if (spec->nany + spec->nall > 0U) {
        if (fputs(",\"tags\":{", fp) < 0 ||
            write_string_list(fp, "any", spec->tags_any, spec->nany, &tag_first) != 0 ||
            write_string_list(fp, "all", spec->tags_all, spec->nall, &tag_first) != 0 ||
            fputc('}', fp) == EOF) {
            return -1;
        }
        first = false;
    }
    return write_string_list(fp, "created_by", spec->created, spec->ncreated, &first) != 0 ||
                   write_string_list(fp, "updated_by", spec->updated, spec->nupdated, &first) !=
                       0 ||
                   write_string_list(fp, "bins", spec->bins, spec->nbins, &first) != 0 ||
                   write_string_list(fp, "not_caused_by", spec->caused, spec->ncaused, &first) != 0
               ? -1
               : 0;
}

static int write_hook_action(FILE *fp, const HookSpec *spec)
{
    if (fputs("{\"name\":\"run\",\"events\":", fp) < 0 ||
        write_str_array(fp, spec->events, spec->nevents) != 0 ||
        fputs(",\"run\":{\"command\":", fp) < 0 ||
        write_str_array(fp, spec->args, spec->nargs) != 0) {
        return -1;
    }
    if (spec->has_timeout && fprintf(fp, ",\"timeout\":\"%s\"", spec->timeout) < 0) {
        return -1;
    }
    if (fputs("},\"filter\":{", fp) < 0 || write_hook_filter(fp, spec) != 0 ||
        fputs("},\"working_directory\":", fp) < 0 || output_json_string(fp, spec->cwd) != 0 ||
        fputc('}', fp) == EOF) {
        return -1;
    }
    return 0;
}

static char *hook_text(const HookSpec *spec)
{
    char *text = NULL;
    size_t len = 0;
    FILE *fp = open_memstream(&text, &len);
    int bad = 1;

    if (fp == NULL) {
        return NULL;
    }
    bad = fputs("{\"format\":\"remember-plugin\",\"version\":1,\"name\":", fp) < 0 ||
          output_json_string(fp, spec->name) != 0 ||
          fputs(",\"plugin_version\":\"0.1.0\",\"protocol\":1,\"actions\":[", fp) < 0 ||
          write_hook_action(fp, spec) != 0 || fputs("]}", fp) < 0;
    if (fclose(fp) != 0 || bad != 0) {
        free(text);
        return NULL;
    }
    return text;
}

/* Writes text as a new 0600 file at path (renamed into place). */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the file, then its text
static int write_text(const char *path, const char *text)
{
    Blob blob = {text, strlen(text)};

    return replace_file(path, write_blob, &blob);
}

/* Whether the name is installed. 0: installed (a copied folder in *folder, or a trust record
   only, as a dev install has). 1: neither. -1: out of memory or an unusable trust.json (a message
   was printed). */
static int installed_how(const Paths *paths, const char *name, char **folder)
{
    int err = 0;
    PluginTrustStatus have = PLUGIN_TRUST_OK;

    *folder = fileio_join(paths->plugins, name, &err);
    if (*folder != NULL && fileio_is_dir(*folder)) {
        return 0;
    }
    free(*folder);
    *folder = NULL;
    /* No copied folder. A trust record (including a dev install) still counts as installed. */
    have = plugin_trust_check_installed_in(paths->data, paths->plugins, name, path_env());
    if (have == PLUGIN_TRUST_UNREADABLE || have == PLUGIN_TRUST_IO || have == PLUGIN_TRUST_BUSY ||
        have == PLUGIN_TRUST_OOM) {
        (void)trust_failed(have, PLUGIN_TRUST_KIND_PLUGIN, name, "remember plugin");
        return -1; /* trust.json could not be read: not "installed", and not "not installed" */
    }
    return have == PLUGIN_TRUST_UNTRUSTED ? 1 : 0;
}

/* Writes the hook's plugin.json into its slot and reads it back as a checked manifest. 0, or the
   exit code; the caller rolls the slot back. */
static int hook_stage(const HookSpec *spec, const char *plugins, Slot *slot, char **dest,
                      PluginManifest **man)
{
    char *text = hook_text(spec);
    char *file = NULL;
    char *bytes = NULL;
    int made = 0;
    int err = 0;
    int rc = 0;

    if (text == NULL) {
        err_msg(DIAG_OUT_OF_MEMORY, "out of memory");
        return REMEMBER_ERR;
    }
    if (mkdir_ok(plugins) != 0) {
        free(text);
        err_msg(DIAG_IO_ERROR, "can't create the plugins folder.");
        return REMEMBER_ERR;
    }
    *dest = fileio_join(plugins, spec->name, &err);
    file = *dest != NULL ? fileio_join(*dest, "plugin.json", &err) : NULL;
    made = file != NULL ? slot_create(slot, *dest) : -1;
    if (made == 1) { /* no plugin folder (installed_how): a stray entry, not ours to touch */
        free(text);
        free(file);
        (void)diag_plugin_hook_stray(spec->name);
        return REMEMBER_ERR;
    }
    if (made == 2) {
        free(text);
        free(file);
        (void)diag_error_fix(
            DIAG_CANNOT_OPEN,
            "can't create the plugin's folder because you don't have permission to write in the "
            "plugins folder.",
            "Give yourself write permission on the plugins folder, then try again.");
        return REMEMBER_ERR;
    }
    if (made != 0 || write_text(file, text) != 0) {
        free(text);
        free(file);
        err_msg(DIAG_IO_ERROR, "can't write plugin.json.");
        return REMEMBER_ERR;
    }
    free(text);
    rc = read_manifest_file(file, man, &bytes);
    free(file);
    if (rc == 0) {
        free(bytes);
        if (report_manifest(*man) != 0) {
            plugin_manifest_free(*man);
            *man = NULL;
            rc = REMEMBER_ERR;
        }
    }
    return rc;
}

static int print_hooked(const char *name, const char *path)
{
    if (fprintf(app_out(), "{\"name\":") < 0 || output_json_string(app_out(), name) != 0 ||
        fprintf(app_out(), ",\"path\":") < 0 || output_json_string(app_out(), path) != 0 ||
        fputc('}', app_out()) == EOF) {
        return REMEMBER_ERR;
    }
    return 0;
}

static int cmd_hook(Store *store, bool json, int argc, const char **argv)
{
    HookSpec spec;
    Paths paths;
    char *dest = NULL;
    PluginManifest *man = NULL;
    Slot slot;
    bool write_enabled = true;
    int how = 0;
    int rc = 0;

    memset(&slot, 0, sizeof(slot));
    if (parse_hook(argc, argv, &spec) != 0) {
        return REMEMBER_ERR;
    }
    if (spec.disabled) {
        write_enabled = false;
    }
    if (!events_processes()) {
        return processes_off(spec.args[0]);
    }
    if (data_paths(&paths) != 0) {
        return REMEMBER_ERR;
    }
    how = installed_how(&paths, spec.name, &dest);
    free(dest);
    dest = NULL;
    if (how < 0) {
        return REMEMBER_ERR;
    }
    if (how == 0) {
        (void)diag_plugin_hook_exists(spec.name);
        return REMEMBER_ERR;
    }
    rc = hook_stage(&spec, paths.plugins, &slot, &dest, &man);
    if (rc == 0) {
        rc = finish_install(store, paths.data, dest, man, PLUGIN_TRUST_KIND_HOOK, false,
                            write_enabled, "remember plugin hook");
    }
    if (rc != 0) {
        slot_rollback(&slot);
    } else {
        slot_keep(&slot);
        if (json) {
            rc = print_hooked(spec.name, dest);
        }
    }
    free(dest);
    plugin_manifest_free(man);
    return rc;
}

/* ---- catalogue ------------------------------------------------------------------------------- */

typedef struct {
    char *name;
    char *version;
    char *folder;
    PluginManifest *man;
    bool dev;
    bool enabled;
    bool missing;
    // NOLINTNEXTLINE(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers) explicit tail
    char pad_[5];
} Plug;

static void plugs_free(Plug *items, size_t n)
{
    size_t i = 0;

    for (i = 0; i < n; i++) {
        free(items[i].name);
        free(items[i].version);
        free(items[i].folder);
        plugin_manifest_free(items[i].man);
    }
    free(items);
}

static bool plug_named(const Plug *items, size_t n, const char *name)
{
    size_t i = 0;

    for (i = 0; i < n; i++) {
        if (items[i].name != NULL && strcmp(items[i].name, name) == 0) {
            return true;
        }
    }
    return false;
}

static int plug_add(Plug **items, size_t *n, Plug plug)
{
    Plug *grown = (Plug *)malloc((*n + 1U) * sizeof(*grown));

    if (grown == NULL) {
        return -1;
    }
    if (*n > 0U) {
        memcpy(grown, *items, *n * sizeof(*grown));
    }
    free(*items);
    grown[*n] = plug;
    *items = grown;
    (*n)++;
    return 0;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) qsort's signature
static int cmp_plug(const void *a, const void *b)
{
    return strcmp(((const Plug *)a)->name, ((const Plug *)b)->name);
}

static bool enabled_key(const char *key, char *name, size_t cap)
{
    static const char prefix[] = "plugin.";
    static const char suffix[] = ".enabled";
    size_t n = 0;
    size_t body = 0;

    if (key == NULL || strncmp(key, prefix, sizeof(prefix) - 1U) != 0) {
        return false;
    }
    n = strlen(key);
    if (n < sizeof(prefix) + sizeof(suffix) - 1U ||
        strcmp(key + (n - (sizeof(suffix) - 1U)), suffix) != 0) {
        return false;
    }
    body = n - (sizeof(prefix) - 1U) - (sizeof(suffix) - 1U);
    if (body >= cap || memchr(key + sizeof(prefix) - 1U, '.', body) != NULL) {
        return false;
    }
    memcpy(name, key + sizeof(prefix) - 1U, body);
    name[body] = '\0';
    return true;
}

static PluginManifest *quiet_manifest(const char *file)
{
    char *bytes = NULL;
    size_t len = 0;
    int err = 0;
    PluginManifest *man = NULL;
    PluginParseStatus parsed = PLUGIN_PARSE_SYNTAX;

    if (fileio_read_regular(file, (size_t)PLUGIN_JSON_MAX, &bytes, &len, &err) != 0) {
        return NULL;
    }
    parsed = plugin_manifest_parse(bytes, len, &man);
    free(bytes);
    if (parsed == PLUGIN_PARSE_OOM || man == NULL || man->nerrors > 0U) {
        plugin_manifest_free(man);
        return NULL;
    }
    return man;
}

static int add_folder_plug(Plug **items, size_t *n, const char *folder, bool dev)
{
    char *file = sided(folder, "/plugin.json");
    PluginManifest *man = file != NULL ? quiet_manifest(file) : NULL;
    Plug plug;

    free(file);
    if (man == NULL || plug_named(*items, *n, man->name)) {
        plugin_manifest_free(man);
        return 0;
    }
    memset(&plug, 0, sizeof(plug));
    plug.name = dup_text(man->name);
    plug.version = dup_text(man->plugin_version);
    plug.folder = dup_text(folder);
    plug.man = man;
    plug.dev = dev;
    if (plug.name == NULL || plug.version == NULL || plug.folder == NULL ||
        plug_add(items, n, plug) != 0) {
        free(plug.name);
        free(plug.version);
        free(plug.folder);
        plugin_manifest_free(man);
        return -1;
    }
    return 0;
}

static bool row_on(const char *value)
{
    if (value != NULL && strcmp(value, "true") == 0) {
        return true;
    }
    return false;
}

/* The plugin.<name>.enabled rows of the layers, one slot per name. */
typedef struct {
    char names[FLAG_MAX][NAME_CAP];
    bool on[FLAG_MAX];
    bool from_brain[FLAG_MAX];
    size_t n;
} Flags;

/* Notes one row. A brain row beats a user row of the same name; a 65th name is dropped. */
static void note_row(Flags *flags, const SettingStoredRow *row, bool from_brain)
{
    char name[NAME_CAP];
    size_t i = 0;

    if (!enabled_key(row->key, name, sizeof(name))) {
        return;
    }
    for (i = 0; i < flags->n; i++) {
        if (strcmp(flags->names[i], name) == 0) {
            if (from_brain || !flags->from_brain[i]) {
                flags->on[i] = row_on(row->value);
                if (from_brain) {
                    flags->from_brain[i] = true;
                }
            }
            return;
        }
    }
    if (flags->n < (size_t)FLAG_MAX) {
        memcpy(flags->names[flags->n], name, NAME_CAP);
        flags->on[flags->n] = row_on(row->value);
        flags->from_brain[flags->n] = from_brain;
        flags->n++;
    }
}

/* One folder under plugins, or one dev folder, as a catalogue row. */
static int scan_plugins_dir(Plug **items, size_t *count, const char *plugins)
{
    DIR *dir = opendir(plugins);
    const struct dirent *ent = NULL;
    int rc = 0;

    if (dir == NULL) {
        return 0;
    }
    // NOLINTNEXTLINE(concurrency-mt-unsafe) single-threaded CLI
    while (rc == 0 && (ent = readdir(dir)) != NULL) {
        int err = 0;
        char *folder = ent->d_name[0] != '.' ? fileio_join(plugins, ent->d_name, &err) : NULL;

        if (folder != NULL) {
            rc = add_folder_plug(items, count, folder, false);
        }
        free(folder);
    }
    (void)closedir(dir);
    return rc;
}

static int scan_dev_folders(Plug **items, size_t *count)
{
    char data[REMEMBER_PATH_MAX];
    char err[ERR_CAP];
    char **devs = NULL;
    size_t ndev = 0;
    size_t i = 0;
    int rc = 0;

    err[0] = '\0';
    if (util_resolve_data_dir(app_env(), data, sizeof(data), err, sizeof(err)) != 0) {
        return 0;
    }
    ndev = plugin_trust_dev_folders(data, &devs);
    if (ndev == (size_t)-1) {
        return -1;
    }
    for (i = 0; i < ndev; i++) {
        if (rc == 0) {
            rc = add_folder_plug(items, count, devs[i], true);
        }
        free(devs[i]);
    }
    free((void *)devs);
    return rc;
}

static void note_layer(Store *store, const char *userdb, SettingLayer layer, Flags *flags)
{
    SettingStoredRow *rows = NULL;
    size_t nrows = 0;
    size_t i = 0;
    char err[ERR_CAP];

    if (store_setting_list_live(store, userdb, layer, &rows, &nrows, err, sizeof(err)) !=
        SETTING_OK) {
        return;
    }
    for (i = 0; i < nrows; i++) {
        note_row(flags, &rows[i], layer == SETTING_LAYER_BRAIN);
    }
    store_setting_rows_free(rows, nrows);
}

/* Sets enabled on each listed plugin, and adds a missing row for an enabled name with no folder. */
static int apply_flags(Plug **items, size_t *count, const Flags *flags)
{
    size_t i = 0;

    for (i = 0; i < flags->n; i++) {
        size_t p = 0;
        Plug missing;

        while (p < *count && strcmp((*items)[p].name, flags->names[i]) != 0) {
            p++;
        }
        if (p < *count) {
            (*items)[p].enabled = flags->on[i];
        } else if (flags->on[i]) {
            memset(&missing, 0, sizeof(missing));
            missing.name = dup_text(flags->names[i]);
            missing.enabled = true;
            missing.missing = true;
            if (missing.name == NULL || plug_add(items, count, missing) != 0) {
                free(missing.name);
                return -1;
            }
        }
    }
    return 0;
}

static int collect(Store *store, const char *plugins, Plug **out, size_t *n)
{
    Plug *items = NULL;
    size_t count = 0;
    Flags flags;
    char userdb[REMEMBER_PATH_MAX];
    char err[ERR_CAP];

    *out = NULL;
    *n = 0U;
    memset(&flags, 0, sizeof(flags));
    err[0] = '\0';
    if (scan_plugins_dir(&items, &count, plugins) != 0 || scan_dev_folders(&items, &count) != 0) {
        plugs_free(items, count);
        err_msg(DIAG_OUT_OF_MEMORY, "out of memory");
        return REMEMBER_ERR;
    }
    if (util_resolve_user_db_path(app_env(), userdb, sizeof(userdb), err, sizeof(err)) == 0) {
        note_layer(store, userdb, SETTING_LAYER_USER, &flags);
        note_layer(store, userdb, SETTING_LAYER_BRAIN, &flags);
    }
    if (apply_flags(&items, &count, &flags) != 0) {
        plugs_free(items, count);
        err_msg(DIAG_OUT_OF_MEMORY, "out of memory");
        return REMEMBER_ERR;
    }
    if (count > 1U) {
        qsort(items, count, sizeof(*items), cmp_plug);
    }
    *out = items;
    *n = count;
    return 0;
}

/* JSON index.state stays missing|disabled (P34-02). The plain line uses index_plain. */
static const char *index_word(const Plug *plug)
{
    return plug->enabled && !plug->missing ? "missing" : "disabled";
}

static const char *index_plain(const Plug *plug)
{
    return plug->enabled && !plug->missing ? "no index" : "index off";
}

static void format_timeout(long long ms, char *buf, size_t cap)
{
    if (ms % MS_PER_SEC == 0) {
        (void)snprintf(buf, cap, "%llds", ms / MS_PER_SEC);
    } else {
        (void)snprintf(buf, cap, "%lldms", ms);
    }
}

static int write_action(FILE *fp, const PluginEntry *entry)
{
    if (fputs("{\"name\":", fp) < 0 || output_json_string(fp, entry->name) != 0) {
        return -1;
    }
    if (!entry->is_filter) {
        char timeout[DURATION_CAP];

        format_timeout(entry->run.timeout_ms, timeout, sizeof(timeout));
        if (fprintf(fp, ",\"timeout\":\"%s\",\"timeout_ms\":%lld", timeout, entry->run.timeout_ms) <
            0) {
            return -1;
        }
    }
    return fputc('}', fp) == EOF ? -1 : 0;
}

static int write_actions(FILE *fp, const PluginManifest *man)
{
    size_t i = 0;

    if (fputs(",\"actions\":[", fp) < 0) {
        return -1;
    }
    for (i = 0; man != NULL && i < man->nentries; i++) {
        if ((i > 0U && fputc(',', fp) == EOF) || write_action(fp, &man->entries[i]) != 0) {
            return -1;
        }
    }
    return fputc(']', fp) == EOF ? -1 : 0;
}

static int write_plug_json(FILE *fp, const Plug *plug)
{
    if (fputs("{\"name\":", fp) < 0 || output_json_string(fp, plug->name) != 0 ||
        fprintf(fp, ",\"enabled\":%s,\"dev\":%s,\"state\":\"%s\",\"index\":\"%s\"",
                tf(plug->enabled), tf(plug->dev), pick(plug->missing, "missing", "installed"),
                index_word(plug)) < 0) {
        return -1;
    }
    if (plug->version != NULL &&
        (fputs(",\"plugin_version\":", fp) < 0 || output_json_string(fp, plug->version) != 0)) {
        return -1;
    }
    if (write_actions(fp, plug->man) != 0 || fputc('}', fp) == EOF) {
        return -1;
    }
    return 0;
}

static void warn_listed(const Plug *items, size_t n, const char *brain)
{
    size_t i = 0;

    warn_halts(brain, NULL);
    for (i = 0; i < n; i++) {
        if (items[i].missing) {
            (void)diag_plugin_missing(items[i].name);
        }
    }
}

static int write_list_json(const Plug *items, size_t n)
{
    size_t i = 0;

    if (fputs("{\"plugins\":[", app_out()) < 0) {
        return REMEMBER_ERR;
    }
    for (i = 0; i < n; i++) {
        if ((i > 0U && fputc(',', app_out()) == EOF) ||
            write_plug_json(app_out(), &items[i]) != 0) {
            return REMEMBER_ERR;
        }
    }
    return fputs("]}", app_out()) < 0 ? REMEMBER_ERR : 0;
}

static int write_list_plain(const Plug *items, size_t n)
{
    size_t i = 0;

    for (i = 0; i < n; i++) {
        const Plug *plug = &items[i];

        if (fprintf(app_out(), "%s  %s  %s  %s%s%s\n", plug->name,
                    plug->version != NULL ? plug->version : "-",
                    pick(plug->enabled, "enabled", "disabled"), index_plain(plug),
                    pick(plug->dev, "  dev", ""), pick(plug->missing, "  missing", "")) < 0) {
            return REMEMBER_ERR;
        }
    }
    return 0;
}

static int list_plugins(Store *store, bool json)
{
    Paths paths;
    Plug *items = NULL;
    size_t n = 0;
    int rc = 0;

    if (data_paths(&paths) != 0 || collect(store, paths.plugins, &items, &n) != 0) {
        return REMEMBER_ERR;
    }
    warn_listed(items, n, store_path(store));
    if (json) {
        rc = write_list_json(items, n);
    } else {
        rc = write_list_plain(items, n);
    }
    plugs_free(items, n);
    return rc;
}

static const Plug *find_plug(const Plug *items, size_t n, const char *name)
{
    size_t i = 0;

    for (i = 0; i < n; i++) {
        if (strcmp(items[i].name, name) == 0) {
            return &items[i];
        }
    }
    return NULL;
}

static int require_name(int argc, const char **argv, const char **name)
{
    int i = 0;

    for (i = 0; i < argc; i++) {
        if (argv[i][0] == '-') {
            unknown_option(argv[i]);
            return -1;
        }
    }
    if (argc != 1) {
        err_msg(DIAG_USAGE, "the command needs a plugin name");
        return -1;
    }
    *name = argv[0];
    return 0;
}

/* The disabled_reason string of the plugin's index.json (kept in reason), when it has one. */
static bool read_reason(const char *brain, const Plug *plug, char *reason, size_t cap)
{
    char *path = plug->missing || brain == NULL ? NULL : index_file(brain, plug->name);
    char *bytes = NULL;
    size_t len = 0;
    int err = 0;
    JsonValue *root = NULL;
    bool found = false;

    if (path != NULL &&
        fileio_read_regular(path, (size_t)PLUGIN_JSON_MAX, &bytes, &len, &err) == 0) {
        const JsonValue *value = NULL;

        if (jsonread_parse(bytes, len, &root) == JSONREAD_OK && root->type == JSON_OBJECT) {
            value = obj_get(root, "disabled_reason");
        }
        if (value != NULL && value->type == JSON_STRING && value->u.string.len < cap) {
            memcpy(reason, value->u.string.bytes, value->u.string.len + 1U);
            found = true;
        }
        jsonread_free(root);
        free(bytes);
    }
    free(path);
    return found;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the disabled reason, then the index state
static int write_status_head(FILE *fp, const Plug *plug, const char *disabled, const char *state)
{
    if (fputs("{\"name\":", fp) < 0 || output_json_string(fp, plug->name) != 0 ||
        fputs(",\"plugin_version\":", fp) < 0 ||
        output_json_string(fp, plug->version != NULL ? plug->version : "") != 0 ||
        fprintf(fp, ",\"protocol\":1,\"enabled\":%s,\"disabled_reason\":", tf(plug->enabled)) < 0) {
        return -1;
    }
    if (disabled == NULL ? fputs("null", fp) < 0 : output_json_string(fp, disabled) != 0) {
        return -1;
    }
    if (fprintf(fp,
                ",\"dev\":%s,\"process\":{\"state\":\"stopped\",\"pid\":null,\"started_at\":null,"
                "\"cold_start_ms\":null,\"strikes\":0,\"crashes_10m\":0},\"index\":{\"state\":\"%"
                "s\",\"coverage\":null,\"index_version\":null,\"backfill\":{\"pending\":false,"
                "\"mode\":null,\"seq\":null,\"total\":null}},\"entries\":[",
                tf(plug->dev), state) < 0) {
        return -1;
    }
    return 0;
}

static int write_status_entry(FILE *fp, const PluginEntry *entry)
{
    char budget[DURATION_CAP];

    format_timeout(entry->budget_ms, budget, sizeof(budget));
    if (fputs("{\"name\":", fp) < 0 || output_json_string(fp, entry->name) != 0 ||
        fprintf(fp, ",\"point\":\"%s\",\"budget\":",
                pick(entry->is_filter, entry->point, "action")) < 0) {
        return -1;
    }
    if (entry->is_filter && output_json_string(fp, budget) != 0) {
        return -1;
    }
    if (!entry->is_filter && fputs("null", fp) < 0) {
        return -1;
    }
    return fputs(",\"last_status\":null,\"last_duration_ms\":null}", fp) < 0 ? -1 : 0;
}

static int write_status(FILE *fp, const Plug *plug, const char *brain)
{
    char reason[REASON_CAP];
    const char *disabled = NULL;
    const char *state = index_word(plug);
    size_t i = 0;

    if (read_reason(brain, plug, reason, sizeof(reason))) {
        disabled = reason;
        state = "disabled";
    } else if (!plug->enabled) {
        disabled = "user";
    }
    if (write_status_head(fp, plug, disabled, state) != 0) {
        return -1;
    }
    for (i = 0; plug->man != NULL && i < plug->man->nentries; i++) {
        if ((i > 0U && fputc(',', fp) == EOF) ||
            write_status_entry(fp, &plug->man->entries[i]) != 0) {
            return -1;
        }
    }
    return fputs("],\"last_problems\":[]}", fp) < 0 ? -1 : 0;
}

typedef struct {
    const char *name;
    const char *ack;
} StatusArgs;

static int parse_status(int argc, const char **argv, StatusArgs *args)
{
    int i = 0;

    memset(args, 0, sizeof(*args));
    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--ack") == 0) {
            if (i + 1 >= argc) {
                err_msg(DIAG_USAGE, "--ack needs a name");
                return REMEMBER_ERR;
            }
            args->ack = argv[++i];
        } else if (argv[i][0] == '-') {
            unknown_option(argv[i]);
            return REMEMBER_ERR;
        } else if (args->name != NULL) {
            err_msg(DIAG_USAGE, "plugin status takes one name");
            return REMEMBER_ERR;
        } else {
            args->name = argv[i];
        }
    }
    return 0;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the one name, then the brain path
static int write_status_json(const Plug *items, size_t n, const char *name, const char *brain)
{
    bool any = false;
    size_t p = 0;

    if (fputs("{\"plugins\":[", app_out()) < 0) {
        return REMEMBER_ERR;
    }
    for (p = 0; p < n; p++) {
        if (name != NULL && strcmp(items[p].name, name) != 0) {
            continue;
        }
        if (any && fputc(',', app_out()) == EOF) {
            return REMEMBER_ERR;
        }
        any = true;
        if (write_status(app_out(), &items[p], brain) != 0) {
            return REMEMBER_ERR;
        }
    }
    return fputs("]}", app_out()) < 0 ? REMEMBER_ERR : 0;
}

static int cmd_status(Store *store, bool json, int argc, const char **argv)
{
    StatusArgs args;
    Paths paths;
    Plug *items = NULL;
    size_t n = 0;
    size_t p = 0;
    int rc = parse_status(argc, argv, &args);

    if (rc != 0) {
        return rc;
    }
    if (args.ack != NULL && ack_halt(store_path(store), args.ack) != 0) {
        err_msg(DIAG_IO_ERROR, "can't update the halt record.");
        return REMEMBER_ERR;
    }
    if (data_paths(&paths) != 0 || collect(store, paths.plugins, &items, &n) != 0) {
        return REMEMBER_ERR;
    }
    if (args.name != NULL && find_plug(items, n, args.name) == NULL) {
        plugs_free(items, n);
        (void)diag_plugin_not_found(args.name);
        return REMEMBER_NOT_FOUND;
    }
    warn_halts(store_path(store), args.name);
    for (p = 0; p < n; p++) {
        if (items[p].missing && (args.name == NULL || strcmp(args.name, items[p].name) == 0)) {
            (void)diag_plugin_missing(items[p].name);
        }
    }
    if (json) {
        rc = write_status_json(items, n, args.name, store_path(store));
    }
    plugs_free(items, n);
    return rc;
}

static int cmd_show(Store *store, bool json, int argc, const char **argv)
{
    const char *name = NULL;
    Paths paths;
    Plug *items = NULL;
    size_t n = 0;
    const Plug *plug = NULL;
    PluginTrustStatus trusted = PLUGIN_TRUST_UNTRUSTED;
    int rc = 0;

    if (require_name(argc, argv, &name) != 0) {
        return REMEMBER_ERR;
    }
    if (data_paths(&paths) != 0 || collect(store, paths.plugins, &items, &n) != 0) {
        return REMEMBER_ERR;
    }
    plug = find_plug(items, n, name);
    if (plug == NULL) {
        plugs_free(items, n);
        (void)diag_plugin_not_found(name);
        return REMEMBER_NOT_FOUND;
    }
    trusted = plugin_trust_check_installed_in(paths.data, paths.plugins, name, path_env());
    if (json) {
        /* --json writes into run_json's buffer, which reports a buffer that failed. */
        (void)fputs("{\"name\":", app_out());
        (void)output_json_string(app_out(), plug->name);
        (void)fprintf(app_out(), ",\"enabled\":%s,\"dev\":%s,\"trusted\":%s,\"index\":\"%s\"}",
                      tf(plug->enabled), tf(plug->dev), tf(trusted == PLUGIN_TRUST_OK),
                      index_word(plug));
    } else if (fprintf(app_out(), "%s  %s  %s  %s\n", plug->name,
                       plug->version != NULL ? plug->version : "-",
                       pick(trusted == PLUGIN_TRUST_OK, "trusted", "untrusted"),
                       index_plain(plug)) < 0) {
        rc = REMEMBER_ERR;
    }
    plugs_free(items, n);
    return rc;
}

/* The manifest of the dev plugin called name (its folder in *folder when not NULL), or NULL. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the data dir, then the plugin name
static PluginManifest *dev_manifest(const char *data, const char *name, char **folder)
{
    char **devs = NULL;
    size_t ndev = plugin_trust_dev_folders(data, &devs);
    PluginManifest *found = NULL;
    size_t i = 0;

    if (folder != NULL) {
        *folder = NULL;
    }
    if (ndev == (size_t)-1) {
        return NULL;
    }
    for (i = 0; i < ndev; i++) {
        char *file = sided(devs[i], "/plugin.json");
        PluginManifest *one = file != NULL ? quiet_manifest(file) : NULL;

        free(file);
        if (found == NULL && one != NULL && strcmp(one->name, name) == 0) {
            found = one;
            if (folder != NULL) {
                *folder = dup_text(devs[i]);
            }
        } else {
            plugin_manifest_free(one);
        }
        free(devs[i]);
    }
    free((void *)devs);
    return found;
}

/* The manifest of the plugin called name: its installed folder, else a dev folder. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the data dir, the plugins dir, the name
static PluginManifest *named_manifest(const char *data, const char *plugins, const char *name)
{
    int err = 0;
    char *folder = fileio_join(plugins, name, &err);
    char *file = folder != NULL ? fileio_join(folder, "plugin.json", &err) : NULL;
    PluginManifest *man = file != NULL ? quiet_manifest(file) : NULL;

    free(folder);
    free(file);
    return man != NULL ? man : dev_manifest(data, name, NULL);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the data dir, then the plugin name
static int ensure_plugin(const Store *store, const char *data, const char *name)
{
    char plugins[REMEMBER_PATH_MAX];
    PluginManifest *man = NULL;

    if (!name_ok(name)) {
        return 1;
    }
    if (plugin_resolve_plugins_dir(plugins, sizeof(plugins)) != 0) {
        return -1;
    }
    man = named_manifest(data, plugins, name);
    if (man == NULL) {
        return 1;
    }
    if (register_manifest(store, man) != 0) {
        plugin_manifest_free(man);
        return -1;
    }
    plugin_manifest_free(man);
    return 0;
}

typedef struct {
    const char *name;
    SettingLayer layer;
    char pad_[4];
} SwitchArgs;

static int parse_switch(int argc, const char **argv, SwitchArgs *args)
{
    int i = 0;

    memset(args, 0, sizeof(*args));
    args->layer = SETTING_LAYER_USER;
    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--scope") == 0) {
            if (i + 1 >= argc ||
                (strcmp(argv[i + 1], "brain") != 0 && strcmp(argv[i + 1], "user") != 0)) {
                err_msg(DIAG_USAGE, "invalid --scope (must be brain or user)");
                return REMEMBER_ERR;
            }
            args->layer =
                strcmp(argv[++i], "brain") == 0 ? SETTING_LAYER_BRAIN : SETTING_LAYER_USER;
        } else if (argv[i][0] == '-') {
            unknown_option(argv[i]);
            return REMEMBER_ERR;
        } else if (args->name != NULL) {
            err_msg(DIAG_USAGE, "the command takes one name");
            return REMEMBER_ERR;
        } else {
            args->name = argv[i];
        }
    }
    if (args->name == NULL) {
        err_msg(DIAG_USAGE, "the command needs a plugin name");
        return REMEMBER_ERR;
    }
    return 0;
}

static int cmd_switch(Store *store, bool json, int argc, const char **argv, bool enable)
{
    SwitchArgs args;
    char data[REMEMBER_PATH_MAX];
    char err[ERR_CAP];
    int have = parse_switch(argc, argv, &args);

    if (have != 0) {
        return have;
    }
    err[0] = '\0';
    if (util_resolve_data_dir(app_env(), data, sizeof(data), err, sizeof(err)) != 0) {
        err_msg(DIAG_CANNOT_OPEN, err[0] != '\0' ? err : "can't find the data directory");
        return REMEMBER_ERR;
    }
    have = ensure_plugin(store, data, args.name);
    if (have < 0) {
        err_msg(DIAG_OUT_OF_MEMORY, "out of memory");
        return REMEMBER_ERR;
    }
    if (have > 0) {
        char key[SETTING_KEY_MAX + 1];

        (void)snprintf(key, sizeof(key), "plugin.%s.enabled", args.name);
        return unknown_setting(key, args.name, REMEMBER_NOT_FOUND);
    }
    if (set_enabled(store, data, args.name, enable, args.layer) != 0) {
        return REMEMBER_ERR;
    }
    if (json && fprintf(app_out(), "{\"name\":\"%s\",\"enabled\":%s,\"scope\":\"%s\"}", args.name,
                        tf(enable), pick(args.layer == SETTING_LAYER_BRAIN, "brain", "user")) < 0) {
        return REMEMBER_ERR;
    }
    return 0;
}

/* The folder the typed name stands for: a copied install, else a dev folder (*dev is set). */
static char *trust_folder(const Paths *paths, const char *name, bool *dev)
{
    int err = 0;
    char *folder = fileio_join(paths->plugins, name, &err);
    PluginManifest *man = NULL;

    if (folder != NULL && fileio_is_dir(folder)) {
        return folder;
    }
    free(folder);
    folder = NULL;
    *dev = true;
    man = dev_manifest(paths->data, name, &folder);
    plugin_manifest_free(man);
    return folder;
}

static int cmd_trust(const Store *store, bool json, int argc, const char **argv)
{
    const char *name = NULL;
    Paths paths;
    char *folder = NULL;
    bool dev = false;
    int rc = 0;

    if (require_name(argc, argv, &name) != 0) {
        return REMEMBER_ERR;
    }
    if (!name_ok(name)) {
        (void)diag_plugin_not_found(name);
        return REMEMBER_NOT_FOUND;
    }
    if (data_paths(&paths) != 0) {
        return REMEMBER_ERR;
    }
    folder = trust_folder(&paths, name, &dev);
    if (folder == NULL) {
        (void)diag_plugin_not_found(name);
        return REMEMBER_NOT_FOUND;
    }
    rc = allow_installed(paths.data, folder, name, PLUGIN_TRUST_KIND_PLUGIN, dev,
                         "remember plugin trust");
    free(folder);
    if (rc != 0) {
        return rc;
    }
    /* P34-15: the trust record is written, but the halt reason it clears must be too. */
    if (clear_reason(store_path(store), name, NULL) != 0) {
        err_msg(DIAG_IO_ERROR, "can't update index.json.");
        return REMEMBER_ERR;
    }
    if (json && (fputs("{\"name\":", app_out()) < 0 || output_json_string(app_out(), name) != 0 ||
                 fputs(",\"trusted\":true}", app_out()) < 0)) {
        return REMEMBER_ERR;
    }
    return 0;
}

/* How many brains have <brain>.d/plugins/<name>; with remove, those folders are deleted too. */
static size_t brain_dirs(const char *name, bool remove)
{
    char data[REMEMBER_PATH_MAX];
    char err[ERR_CAP];
    char *file = NULL;
    BrainList list;
    size_t i = 0;
    size_t count = 0;
    int sys_err = 0;

    memset(&list, 0, sizeof(list));
    err[0] = '\0';
    if (util_resolve_data_dir(app_env(), data, sizeof(data), err, sizeof(err)) != 0) {
        return 0U;
    }
    file = fileio_join(data, "brains.json", &sys_err);
    if (file == NULL) {
        return 0U;
    }
    (void)brain_list_read(file, &list);
    free(file);
    for (i = 0; i < list.count; i++) {
        char *full = plugin_data_dir(list.rows[i].path, name);

        if (full != NULL && fileio_is_dir(full)) {
            if (remove) {
                fileio_remove_tree(full);
            }
            count++;
        }
        free(full);
    }
    brain_list_free(&list);
    return count;
}

static int print_removed(bool json, const char *name, size_t count, bool deleted)
{
    char line[REMOVED_CAP];

    if (json) {
        if (fputs("{\"name\":", app_out()) < 0 || output_json_string(app_out(), name) != 0 ||
            fprintf(app_out(), ",\"brains\":%zu,\"deleted\":%s}", count, tf(deleted)) < 0) {
            return REMEMBER_ERR;
        }
        return 0;
    }
    if (count == 0U) {
        (void)snprintf(line, sizeof(line), "Removed \"%s\".", name);
    } else if (!deleted && count == 1U) {
        (void)snprintf(line, sizeof(line),
                       "Removed \"%s\". Its data in 1 brain was kept. To delete that data too, "
                       "run 'remember plugin remove %s --delete-data'.",
                       name, name);
    } else if (!deleted) {
        (void)snprintf(line, sizeof(line),
                       "Removed \"%s\". Its data in %zu brains was kept. To delete that data too, "
                       "run 'remember plugin remove %s --delete-data'.",
                       name, count, name);
    } else if (count == 1U) {
        (void)snprintf(line, sizeof(line),
                       "Removed \"%s\" and deleted its data in 1 brain. Your memories are not "
                       "affected. This can't be undone.",
                       name);
    } else {
        (void)snprintf(line, sizeof(line),
                       "Removed \"%s\" and deleted its data in %zu brains. Your memories are not "
                       "affected. This can't be undone.",
                       name, count);
    }
    if (output_text_human(app_out(), line, false) != 0 || fputc('\n', app_out()) == EOF) {
        return REMEMBER_ERR;
    }
    return 0;
}

/* P34-01: nothing was removed. --json still has data (a success object has data). */
static int remove_nothing(bool json, const char *name)
{
    if (diag_plugin_not_installed(name) != 0) {
        return REMEMBER_ERR;
    }
    if (json) {
        return print_removed(true, name, 0U, false);
    }
    return 0;
}

typedef struct {
    const char *name;
    bool wipe;
    // NOLINTNEXTLINE(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers) explicit tail
    char pad_[7];
} RemoveArgs;

static int parse_remove(int argc, const char **argv, RemoveArgs *args)
{
    int i = 0;

    memset(args, 0, sizeof(*args));
    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--delete-data") == 0) {
            args->wipe = true;
        } else if (argv[i][0] == '-') {
            unknown_option(argv[i]);
            return REMEMBER_ERR;
        } else if (args->name != NULL) {
            err_msg(DIAG_USAGE, "plugin remove takes one name");
            return REMEMBER_ERR;
        } else {
            args->name = argv[i];
        }
    }
    if (args->name == NULL) {
        err_msg(DIAG_USAGE, "plugin remove needs a name");
        return REMEMBER_ERR;
    }
    return 0;
}

static int cmd_remove(Store *store, bool json, int argc, const char **argv)
{
    RemoveArgs args;
    Paths paths;
    char *folder = NULL;
    PluginTrustStatus st = PLUGIN_TRUST_OK;
    int how = parse_remove(argc, argv, &args);

    (void)store;
    if (how != 0) {
        return how;
    }
    if (!name_ok(args.name)) {
        return remove_nothing(json, args.name);
    }
    if (data_paths(&paths) != 0) {
        return REMEMBER_ERR;
    }
    how = installed_how(&paths, args.name, &folder);
    if (how < 0) {
        return REMEMBER_ERR;
    }
    if (how > 0) {
        return remove_nothing(json, args.name);
    }
    st = plugin_trust_forget(paths.data, args.name);
    if (st != PLUGIN_TRUST_OK) {
        free(folder);
        return trust_failed(st, PLUGIN_TRUST_KIND_PLUGIN, args.name, "remember plugin remove");
    }
    if (folder != NULL) {
        fileio_remove_tree(folder);
    }
    free(folder);
    return print_removed(json, args.name, brain_dirs(args.name, args.wipe), args.wipe);
}

/* ---- log ------------------------------------------------------------------------------------- */

static time_t obj_time(const JsonValue *obj)
{
    return stamp_time(obj_str(obj, "at"));
}

/* The local calendar fields of instant, when it has them (utc_suffix is then off). */
static void local_when(time_t instant, SettingWhen *when)
{
    struct tm local;

    if (instant != (time_t)-1 && localtime_r(&instant, &local) != NULL) {
        when->year = local.tm_year + YEAR_BASE;
        when->month = local.tm_mon + 1;
        when->day = local.tm_mday;
        when->hour = local.tm_hour;
        when->minute = local.tm_min;
        when->utc_suffix = false;
    }
}

static void human_at(const char *stamp, char *buf, size_t cap)
{
    time_t now = time(NULL);
    struct tm utc;
    struct tm copy;
    struct tm nowtm;
    SettingWhen when;
    char formatted[WHEN_CAP];

    (void)snprintf(buf, cap, "%s", stamp != NULL ? stamp : "");
    if (!parse_stamp(stamp, &utc)) {
        return;
    }
    copy = utc;
    memset(&when, 0, sizeof(when));
    when.year = utc.tm_year + YEAR_BASE;
    when.month = utc.tm_mon + 1;
    when.day = utc.tm_mday;
    when.hour = utc.tm_hour;
    when.minute = utc.tm_min;
    when.utc_suffix = true;
    if (localtime_r(&now, &nowtm) != NULL) {
        when.year_now = nowtm.tm_year + YEAR_BASE;
    }
    local_when(timegm(&copy), &when);
    if (setting_format_when(when, formatted, sizeof(formatted))) {
        (void)snprintf(buf, cap, "%s", formatted);
    }
}

/* What `plugin log` reads and how it prints. */
typedef struct {
    const char *plugin;
    time_t cutoff;
    bool use_cutoff;
    bool json;
    bool follow;
    // NOLINTNEXTLINE(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers) explicit tail
    char pad_[5];
} LogOpts;

/* How many records one log source has been read to (seen) and has printed (shown). */
typedef struct {
    size_t seen;
    size_t shown;
} LogCount;

static const char *str_or(const JsonValue *obj, const char *key)
{
    const char *value = obj_str(obj, key);

    return value != NULL ? value : "";
}

static bool is_skipped(const JsonValue *obj)
{
    const char *event = obj_str(obj, "event");

    if (event != NULL && strcmp(event, "skipped_source") == 0) {
        return true;
    }
    return false;
}

/* The count of a skipped_source record, as the number text the log holds. */
static const char *count_text(const JsonValue *obj)
{
    const JsonValue *count = obj_get(obj, "count");

    return count != NULL && count->type == JSON_NUMBER ? count->u.number.bytes : "0";
}

/* The data of one plugin.run record: the one shape --follow and the plain list use. */
static int write_run_data(FILE *fp, const JsonValue *obj)
{
    const char *const keys[] = {"event_type", "command", "origin", "plugin", "action"};
    size_t i = 0;

    if (fputs("{\"version\":1,\"at\":", fp) < 0 || output_json_string(fp, str_or(obj, "at")) != 0) {
        return -1;
    }
    if (!is_skipped(obj)) {
        return fputs(",\"event\":", fp) < 0 || output_json_string(fp, str_or(obj, "event")) != 0 ||
                       fputs(",\"plugin\":", fp) < 0 ||
                       output_json_string(fp, str_or(obj, "plugin")) != 0 ||
                       fputs(",\"action\":", fp) < 0 ||
                       output_json_string(fp, str_or(obj, "action")) != 0 || fputc('}', fp) == EOF
                   ? -1
                   : 0;
    }
    if (fputs(",\"event\":\"skipped_source\"", fp) < 0) {
        return -1;
    }
    for (i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        if (fprintf(fp, ",\"%s\":", keys[i]) < 0 ||
            output_json_string(fp, str_or(obj, keys[i])) != 0) {
            return -1;
        }
    }
    return fprintf(fp, ",\"count\":%s}", count_text(obj)) < 0 ? -1 : 0;
}

/* One plain line: "<when>  skipped ..." for a skipped_source record, else the run. */
static int emit_text(const JsonValue *obj)
{
    char when[WHEN_CAP];
    char line[LINE_CAP];
    long long n = strtoll(count_text(obj), NULL, DECIMAL);

    human_at(obj_str(obj, "at"), when, sizeof(when));
    if (is_skipped(obj)) {
        (void)snprintf(line, sizeof(line),
                       "%s  skipped \"%s\" for %lld %s %s from 'remember %s', because its "
                       "origins don't include %s.",
                       when, str_or(obj, "action"), n, str_or(obj, "event_type"),
                       n == 1 ? "event" : "events", str_or(obj, "command"), str_or(obj, "origin"));
    } else {
        (void)snprintf(line, sizeof(line), "%s  %s %s/%s", when, str_or(obj, "event"),
                       str_or(obj, "plugin"), str_or(obj, "action"));
    }
    if (output_text_human(app_out(), line, false) != 0 || fputc('\n', app_out()) == EOF) {
        return -1;
    }
    return 0;
}

/* Prints one record. index is how many were printed before it. */
static int emit_run(const LogOpts *opts, const JsonValue *obj, size_t index)
{
    if (!opts->json) {
        return emit_text(obj);
    }
    if (!opts->follow) {
        return (index > 0U && fputc(',', app_out()) == EOF) || write_run_data(app_out(), obj) != 0
                   ? -1
                   : 0;
    }
    return fputs("{\"format\":\"remember-message\",\"version\":1,\"type\":\"plugin.run\",\"data\":",
                 app_out()) < 0 ||
                   write_run_data(app_out(), obj) != 0 || fputs("}\n", app_out()) < 0
               ? -1
               : 0;
}

/* True when the record is this plugin's and (with --since) not older than the cutoff. */
static bool wanted(const LogOpts *opts, const JsonValue *obj)
{
    const char *who = obj_str(obj, "plugin");
    time_t at = obj_time(obj);

    if (who != NULL && strcmp(who, opts->plugin) == 0 &&
        (!opts->use_cutoff || (at != (time_t)-1 && at >= opts->cutoff))) {
        return true;
    }
    return false;
}

static int scan_line(const char *text, size_t n, const LogOpts *opts, LogCount *count)
{
    JsonValue *obj = NULL;
    int rc = 0;

    if (n > 0U && jsonread_parse(text, n, &obj) == JSONREAD_OK && obj->type == JSON_OBJECT &&
        wanted(opts, obj)) {
        if (count->seen >= count->shown) {
            rc = emit_run(opts, obj, count->shown);
            count->shown++;
        }
        count->seen++;
    }
    jsonread_free(obj);
    return rc;
}

static int scan_file(const char *path, const LogOpts *opts, LogCount *count)
{
    char *bytes = NULL;
    size_t len = 0;
    int err = 0;
    const char *p = NULL;
    const char *end = NULL;
    int rc = 0;

    if (fileio_read_regular(path, (size_t)LOG_SCAN_MAX, &bytes, &len, &err) != 0) {
        return 0;
    }
    p = bytes;
    end = bytes + len;
    while (rc == 0 && p < end) {
        const char *newline = (const char *)memchr(p, '\n', (size_t)(end - p));
        size_t n = newline != NULL ? (size_t)(newline - p) : (size_t)(end - p);

        rc = scan_line(p, n, opts, count);
        if (newline == NULL) {
            break;
        }
        p = newline + 1;
    }
    free(bytes);
    return rc;
}

/* One stderr.log line as a plugin.stderr record. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the plugin name, then the line
static int emit_stderr(const char *plugin, const char *text, size_t n)
{
    char *line = (char *)malloc(n + 1U);
    char now[STAMP_CAP];
    int rc = -1;

    if (line == NULL) {
        return -1;
    }
    memcpy(line, text, n);
    line[n] = '\0';
    now[0] = '\0';
    (void)stamp_now(now, sizeof(now));
    if (fputs("{\"format\":\"remember-message\",\"version\":1,\"type\":\"plugin.stderr\","
              "\"data\":{\"plugin\":",
              app_out()) >= 0 &&
        output_json_string(app_out(), plugin) == 0 && fputs(",\"line\":", app_out()) >= 0 &&
        output_json_string(app_out(), line) == 0 && fputs(",\"at\":", app_out()) >= 0 &&
        output_json_string(app_out(), now) == 0 && fputs("}}\n", app_out()) >= 0) {
        rc = 0;
    }
    free(line);
    return rc;
}

static int scan_stderr(const char *brain, const LogOpts *opts, LogCount *count)
{
    char *folder = NULL;
    char *errlog = NULL;
    char *bytes = NULL;
    size_t len = 0;
    int err = 0;
    const char *p = NULL;
    int rc = 0;

    if (name_ok(opts->plugin)) {
        folder = plugin_data_dir(brain, opts->plugin);
    }
    if (folder != NULL) {
        errlog = sided(folder, "/stderr.log");
    }
    free(folder);
    if (errlog != NULL &&
        fileio_read_regular(errlog, (size_t)LOG_MAX_BYTES, &bytes, &len, &err) == 0) {
        const char *end = bytes + len;

        p = bytes;
        while (rc == 0 && p < end) {
            const char *newline = (const char *)memchr(p, '\n', (size_t)(end - p));
            size_t n = newline != NULL ? (size_t)(newline - p) : (size_t)(end - p);

            if (count->seen >= count->shown) {
                rc = opts->json && opts->follow ? emit_stderr(opts->plugin, p, n) : 0;
                count->shown++;
            }
            count->seen++;
            if (newline == NULL) {
                break;
            }
            p = newline + 1;
        }
        free(bytes);
    }
    free(errlog);
    return rc;
}

/* counts[0] holds the run records, counts[1] the stderr.log lines. One shared count lost a run
   written after a stderr line and printed that line again. */
static int scan_logs(const char *brain, const LogOpts *opts, LogCount *counts)
{
    char *live = sided(brain, ".d/hooks.log");
    int slot = 0;
    int rc = 0;

    if (live == NULL) {
        return -1;
    }
    for (slot = LOG_KEEP; rc == 0 && slot >= 1; slot--) {
        char *turned = log_slot(live, slot);

        if (turned != NULL) {
            rc = scan_file(turned, opts, &counts[0]);
            free(turned);
        }
    }
    if (rc == 0) {
        rc = scan_file(live, opts, &counts[0]);
    }
    free(live);
    return rc == 0 ? scan_stderr(brain, opts, &counts[1]) : rc;
}

/* The options of `plugin log`; since_ms is read into opts->cutoff by the caller. */
static int parse_log(int argc, const char **argv, LogOpts *opts)
{
    long long since_ms = 0;
    int i = 0;

    memset(opts, 0, sizeof(*opts));
    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--follow") == 0) {
            opts->follow = true;
        } else if (strcmp(argv[i], "--since") == 0) {
            char canon[NORM_MEASURE_CANON_CAP];

            if (i + 1 >= argc ||
                !norm_duration_canonical(argv[i + 1], &since_ms, canon, sizeof(canon))) {
                err_msg(DIAG_USAGE, "invalid --since");
                return REMEMBER_ERR;
            }
            i++;
            opts->use_cutoff = true;
            opts->cutoff = time(NULL) - (time_t)(since_ms / MS_PER_SEC);
        } else if (argv[i][0] == '-') {
            unknown_option(argv[i]);
            return REMEMBER_ERR;
        } else if (opts->plugin != NULL) {
            err_msg(DIAG_USAGE, "plugin log takes one name");
            return REMEMBER_ERR;
        } else {
            opts->plugin = argv[i];
        }
    }
    if (opts->plugin == NULL) {
        err_msg(DIAG_USAGE, "plugin log needs a name");
        return REMEMBER_ERR;
    }
    return 0;
}

static int cmd_log(const Store *store, bool json, int argc, const char **argv)
{
    LogOpts opts;
    LogCount counts[2] = {{0U, 0U}, {0U, 0U}};
    int rc = parse_log(argc, argv, &opts);

    if (rc != 0) {
        return rc;
    }
    opts.json = json;
    if (json && !opts.follow && fputs("{\"entries\":[", app_out()) < 0) {
        return REMEMBER_ERR;
    }
    rc = scan_logs(store_path(store), &opts, counts);
    while (rc == 0 && opts.follow && follow_more() == 1) {
        counts[0].seen = 0U;
        counts[1].seen = 0U;
        rc = scan_logs(store_path(store), &opts, counts);
    }
    if (rc == 0 && json && !opts.follow && fputs("]}", app_out()) < 0) {
        return REMEMBER_ERR;
    }
    if (rc == 0 && json && opts.follow) {
        app_mark_document();
    }
    return rc == 0 ? 0 : REMEMBER_ERR;
}

static const char *reply_of(CliSub sub)
{
    switch (sub) {
    case CLI_SUB_PLUGIN_ADD:
        return "plugin.add";
    case CLI_SUB_PLUGIN_HOOK:
        return "plugin.hook";
    case CLI_SUB_PLUGIN_LIST:
        return "plugin.list";
    case CLI_SUB_PLUGIN_SHOW:
        return "plugin.show";
    case CLI_SUB_PLUGIN_STATUS:
        return "plugin.status";
    case CLI_SUB_PLUGIN_ENABLE:
        return "plugin.enable";
    case CLI_SUB_PLUGIN_DISABLE:
        return "plugin.disable";
    case CLI_SUB_PLUGIN_TRUST:
        return "plugin.trust";
    case CLI_SUB_PLUGIN_REMOVE:
        return "plugin.remove";
    case CLI_SUB_PLUGIN_LOG:
        return "plugin.log";
    case CLI_SUB_PLUGIN_RERUN:
        return "plugin.rerun";
    case CLI_SUB_NONE:
    case CLI_SUB_UNKNOWN:
    case CLI_SUB_SETTINGS_GET:
    case CLI_SUB_SETTINGS_SET:
    case CLI_SUB_SETTINGS_RESET:
    case CLI_SUB_SETTINGS_LIST:
    case CLI_SUB_SETTINGS_HISTORY:
    case CLI_SUB_SETTINGS_EXPLAIN:
    case CLI_SUB_SETTINGS_EXPORT:
    case CLI_SUB_SETTINGS_IMPORT:
    case CLI_SUB_BRAIN_NEW_ID:
    case CLI_SUB_BRAIN_LIST:
    case CLI_SUB_BRAIN_PRUNE:
    case CLI_SUB_BRAIN_SWEEP:
    case CLI_SUB_DEVICE_NEW:
    case CLI_SUB_CONFLICT_ACCEPT:
    case CLI_SUB_REPAIR_SEARCH_INDEX:
    case CLI_SUB_COUNT:
    default:
        return "plugin.list";
    }
}

int cmd_plugin_reject_args(int rest_argc, const char **rest_argv)
{
    CliSub sub = cli_subcommand(CLI_CMD_PLUGIN, rest_argc, rest_argv);

    if (sub == CLI_SUB_NONE) {
        err_msg(DIAG_USAGE, "missing plugin command");
        return -1;
    }
    if (sub == CLI_SUB_UNKNOWN) {
        err_msg(DIAG_USAGE, "unknown plugin command");
        return -1;
    }
    return 0;
}

const char *cmd_plugin_reply(int rest_argc, const char **rest_argv)
{
    return reply_of(cli_subcommand(CLI_CMD_PLUGIN, rest_argc, rest_argv));
}

int cmd_plugin(Store *store, bool json, int rest_argc, const char **rest_argv)
{
    CliSub sub = cli_subcommand(CLI_CMD_PLUGIN, rest_argc, rest_argv);
    const char **args = rest_argc > 0 ? rest_argv + 1 : rest_argv;
    int argc = rest_argc > 0 ? rest_argc - 1 : 0;

    switch (sub) {
    case CLI_SUB_PLUGIN_ADD:
        return add_plugin(store, json, argc, args);
    case CLI_SUB_PLUGIN_HOOK:
        return cmd_hook(store, json, argc, args);
    case CLI_SUB_PLUGIN_LIST:
        if (argc != 0) {
            err_msg(DIAG_USAGE, "plugin list takes no arguments");
            return REMEMBER_ERR;
        }
        return list_plugins(store, json);
    case CLI_SUB_PLUGIN_SHOW:
        return cmd_show(store, json, argc, args);
    case CLI_SUB_PLUGIN_STATUS:
        return cmd_status(store, json, argc, args);
    case CLI_SUB_PLUGIN_ENABLE:
        return cmd_switch(store, json, argc, args, true);
    case CLI_SUB_PLUGIN_DISABLE:
        return cmd_switch(store, json, argc, args, false);
    case CLI_SUB_PLUGIN_TRUST:
        return cmd_trust(store, json, argc, args);
    case CLI_SUB_PLUGIN_REMOVE:
        return cmd_remove(store, json, argc, args);
    case CLI_SUB_PLUGIN_LOG:
        return cmd_log(store, json, argc, args);
    case CLI_SUB_PLUGIN_RERUN:
        if (argc != 2) {
            err_msg(DIAG_USAGE, "plugin rerun needs a name and an event id");
            return REMEMBER_ERR;
        }
        {
            int rc = dispatch_rerun(store, args[0], args[1]);

            if (rc == 0 && json && fputs("{}", app_out()) == EOF) {
                return REMEMBER_ERR;
            }
            return rc;
        }
    case CLI_SUB_NONE:
    case CLI_SUB_UNKNOWN:
    case CLI_SUB_SETTINGS_GET:
    case CLI_SUB_SETTINGS_SET:
    case CLI_SUB_SETTINGS_RESET:
    case CLI_SUB_SETTINGS_LIST:
    case CLI_SUB_SETTINGS_HISTORY:
    case CLI_SUB_SETTINGS_EXPLAIN:
    case CLI_SUB_SETTINGS_EXPORT:
    case CLI_SUB_SETTINGS_IMPORT:
    case CLI_SUB_BRAIN_NEW_ID:
    case CLI_SUB_BRAIN_LIST:
    case CLI_SUB_BRAIN_PRUNE:
    case CLI_SUB_BRAIN_SWEEP:
    case CLI_SUB_DEVICE_NEW:
    case CLI_SUB_CONFLICT_ACCEPT:
    case CLI_SUB_REPAIR_SEARCH_INDEX:
    case CLI_SUB_COUNT:
    default:
        err_msg(DIAG_USAGE, "unknown plugin command");
        return REMEMBER_ERR;
    }
}
