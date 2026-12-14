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
#include "settings.h"
#include "store.h"
#include "util.h"

#include <dirent.h>
#include <errno.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

/* Style nits the rest of src/ suppresses at the line. This file is the plugin
   command surface; the checks that name real bugs (leaks, clones) stay on. */
// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,readability-identifier-length,bugprone-easily-swappable-parameters,concurrency-mt-unsafe,bugprone-multi-level-implicit-pointer-conversion,readability-function-cognitive-complexity,android-cloexec-open,android-cloexec-fopen,android-cloexec-dup,android-cloexec-pipe,cert-err34-c,hicpp-signed-bitwise,misc-no-recursion,bugprone-narrowing-conversions,cppcoreguidelines-narrowing-conversions,bugprone-sizeof-expression,bugprone-implicit-widening-of-multiplication-result,bugprone-inc-dec-in-conditions,cppcoreguidelines-avoid-non-const-global-variables,readability-implicit-bool-conversion,bugprone-unchecked-string-to-number-conversion)

/* glibc hides timegm under _POSIX_C_SOURCE. Apple clang declares it; Apple gcc does not. */
#if !defined(__APPLE__) || !defined(__clang__)
extern time_t timegm(struct tm *utc);
#endif

/* Plan 34. specs/PLUGIN-CLI.md. */
enum {
    LOG_MAX_BYTES = 5 * 1024 * 1024,
    LOG_KEEP = 3,
    LOG_DAYS = 30,
    DAY_SECONDS = 86400,
    HOOK_TIMEOUT_MIN_MS = 1000,
    HOOK_TIMEOUT_MAX_MS = 60 * 60 * 1000,
    FOLLOW_WAIT_MS = 200,
    COPY_DEPTH_MAX = 16,
    ERR_CAP = 256,
    STAMP_CAP = 32,
    LINE_CAP = 1024,
    NAME_CAP = PLUGIN_NAME_CAP + 1
};

static const RememberEnv *g_host = NULL;
static int g_terminal = -1;
static int g_rounds = -1;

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
    if (terminal_now()) {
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
    }
    if (override != NULL) {
        if (strlen(override) >= cap) {
            return -1;
        }
        memcpy(out, override, strlen(override) + 1U);
        return 0;
    }
    err[0] = '\0';
    if (util_resolve_data_dir(data, sizeof(data), err, sizeof(err)) != 0) {
        return 1;
    }
    if (snprintf(out, cap, "%s/plugins", data) >= (int)cap) {
        return -1;
    }
    return 0;
}

static int data_paths(char *data, size_t data_cap, char *plugins, size_t plugins_cap)
{
    char err[ERR_CAP];
    int resolved = 0;

    err[0] = '\0';
    if (util_resolve_data_dir(data, data_cap, err, sizeof(err)) != 0) {
        err_msg(DIAG_CANNOT_OPEN, err[0] != '\0' ? err : "can't find the data directory");
        return -1;
    }
    resolved = plugin_resolve_plugins_dir(plugins, plugins_cap);
    if (resolved != 0) {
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
    int in = open(src, O_RDONLY | O_NOFOLLOW);
    int out = -1;
    char buf[8192];
    mode_t use = ((mode & 0100) != 0) ? 0700 : 0600;

    if (in < 0) {
        return -1;
    }
    out = open(dst, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, use);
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

static int stamp_now(char *buf, size_t cap)
{
    struct timespec ts;
    struct tm tm;
    size_t n = 0;
    int ms = 0;

    if (timespec_get(&ts, TIME_UTC) != TIME_UTC || gmtime_r(&ts.tv_sec, &tm) == NULL) {
        return -1;
    }
    n = strftime(buf, cap, "%Y-%m-%dT%H:%M:%S", &tm);
    if (n == 0U) {
        return -1;
    }
    ms = (int)(ts.tv_nsec / 1000000L);
    if (snprintf(buf + n, cap - n, ".%03dZ", ms) < 0) {
        return -1;
    }
    return 0;
}

static int allow_installed(const char *data, const char *folder, const char *name,
                           PluginTrustKind kind, bool dev, const char *command)
{
    PluginTrustInstalled installed;
    PluginTrustStatus st = PLUGIN_TRUST_OK;
    RememberEnv env = host_now();
    char now[STAMP_CAP];
    int rc = 0;

    memset(&installed, 0, sizeof(installed));
    st = plugin_trust_load_folder(folder, name, kind, getenv("PATH"), &installed);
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

/* only NULL clears any string disabled_reason. Otherwise only that value (crash_loop). */
static int clear_reason(const char *brain, const char *name, const char *only)
{
    char *dir = sided(brain, ".d/plugins/");
    char *folder = dir != NULL ? sided(dir, name) : NULL;
    char *path = folder != NULL ? sided(folder, "/index.json") : NULL;
    char *bytes = NULL;
    size_t len = 0;
    int err = 0;
    JsonValue *root = NULL;
    size_t i = 0;
    int rc = 0;

    free(dir);
    free(folder);
    if (path == NULL) {
        return -1;
    }
    if (fileio_read_regular(path, (size_t)PLUGIN_JSON_MAX, &bytes, &len, &err) != 0) {
        free(path);
        return 0; /* nothing to clear */
    }
    if (jsonread_parse(bytes, len, &root) != JSONREAD_OK || root->type != JSON_OBJECT) {
        jsonread_free(root);
        free(bytes);
        free(path);
        return 0;
    }
    for (i = 0; i < root->u.object.n; i++) {
        const JsonValue *value = root->u.object.members[i].value;

        if (strcmp(root->u.object.members[i].key, "disabled_reason") != 0 ||
            value->type != JSON_STRING ||
            (only != NULL && strcmp(value->u.string.bytes, only) != 0)) {
            continue;
        }
        if (value->src_at + value->src_len <= len) {
            char *rewritten = (char *)malloc(len - value->src_len + 4U + 1U);
            size_t n = 0;
            char *tmp = NULL;

            if (rewritten == NULL) {
                jsonread_free(root);
                free(bytes);
                free(path);
                return -1;
            }
            memcpy(rewritten, bytes, value->src_at);
            memcpy(rewritten + value->src_at, "null", 4U);
            n = value->src_at + 4U;
            memcpy(rewritten + n, bytes + value->src_at + value->src_len,
                   len - (value->src_at + value->src_len));
            n += len - (value->src_at + value->src_len);
            rewritten[n] = '\0';
            /* A write that does not land is an error (P34-15), not a silent success. */
            rc = -1;
            tmp = sided(path, ".tmp");
            if (tmp != NULL) {
                FILE *fp = fopen(tmp, "w");

                if (fp != NULL && fwrite(rewritten, 1U, n, fp) == n && fflush(fp) == 0 &&
                    fchmod(fileno(fp), 0600) == 0) {
                    rc = fclose(fp) == 0 && rename(tmp, path) == 0 ? 0 : -1;
                } else if (fp != NULL) {
                    (void)fclose(fp);
                }
                if (rc != 0) {
                    (void)unlink(tmp);
                }
                free(tmp);
            }
            free(rewritten);
        }
        break;
    }
    jsonread_free(root);
    free(bytes);
    free(path);
    return rc;
}

static char *halt_file(const char *brain)
{
    return sided(brain, ".d/loop-halted.json");
}

static void free_halts(char **names, char **events, size_t n)
{
    size_t i = 0;

    for (i = 0; i < n; i++) {
        free(names[i]);
        free(events[i]);
    }
    free(names);
    free(events);
}

static int read_halts(const char *path, char ***names, char ***events, size_t *n)
{
    char *bytes = NULL;
    size_t len = 0;
    int err = 0;
    JsonValue *root = NULL;
    const JsonValue *list = NULL;
    size_t i = 0;

    *names = NULL;
    *events = NULL;
    *n = 0U;
    /* No file is no halts. A file that cannot be read or parsed (too big, cut off) is an
       error, so --ack never writes an empty list over rows it could not see. */
    if (fileio_read_regular(path, (size_t)PLUGIN_JSON_MAX, &bytes, &len, &err) != 0) {
        return fileio_errno_means_absent(err) ? 0 : -1;
    }
    if (jsonread_parse(bytes, len, &root) != JSONREAD_OK || root->type != JSON_OBJECT) {
        jsonread_free(root);
        free(bytes);
        return -1;
    }
    free(bytes);
    for (i = 0; i < root->u.object.n; i++) {
        if (strcmp(root->u.object.members[i].key, "entries") == 0) {
            list = root->u.object.members[i].value;
        }
    }
    if (list == NULL || list->type != JSON_ARRAY) {
        jsonread_free(root);
        return -1;
    }
    *names = (char **)calloc(list->u.array.n > 0U ? list->u.array.n : 1U, sizeof(char *));
    *events = (char **)calloc(list->u.array.n > 0U ? list->u.array.n : 1U, sizeof(char *));
    if (*names == NULL || *events == NULL) {
        free(*names);
        free(*events);
        *names = NULL;
        *events = NULL;
        jsonread_free(root);
        return -1;
    }
    for (i = 0; i < list->u.array.n; i++) {
        const JsonValue *row = list->u.array.items[i];
        size_t k = 0;

        if (row->type != JSON_OBJECT) {
            continue;
        }
        for (k = 0; k < row->u.object.n; k++) {
            const JsonValue *value = row->u.object.members[k].value;

            if (value->type != JSON_STRING) {
                continue;
            }
            if (strcmp(row->u.object.members[k].key, "name") == 0) {
                (*names)[*n] = strdup(value->u.string.bytes);
            } else if (strcmp(row->u.object.members[k].key, "event_id") == 0) {
                (*events)[*n] = strdup(value->u.string.bytes);
            }
        }
        if ((*names)[*n] != NULL) {
            if ((*events)[*n] == NULL) {
                (*events)[*n] = strdup("");
            }
            if ((*events)[*n] != NULL) {
                (*n)++;
            }
        }
    }
    jsonread_free(root);
    return 0;
}

static int write_halts(const char *path, char **names, char **events, size_t n)
{
    char *tmp = sided(path, ".tmp");
    FILE *fp = NULL;
    size_t i = 0;
    int rc = -1;

    if (tmp == NULL) {
        return -1;
    }
    fp = fopen(tmp, "w");
    if (fp == NULL) {
        free(tmp);
        return -1;
    }
    if (fputs("{\"format\":\"remember-loop-halted\",\"version\":1,\"entries\":[", fp) < 0) {
        (void)fclose(fp);
        free(tmp);
        return -1;
    }
    for (i = 0; i < n; i++) {
        if (i > 0U && fputc(',', fp) == EOF) {
            (void)fclose(fp);
            free(tmp);
            return -1;
        }
        if (fputs("{\"name\":", fp) < 0 || output_json_string(fp, names[i]) != 0 ||
            fputs(",\"event_id\":", fp) < 0 || output_json_string(fp, events[i]) != 0 ||
            fputc('}', fp) == EOF) {
            (void)fclose(fp);
            free(tmp);
            return -1;
        }
    }
    if (fputs("]}\n", fp) < 0) {
        (void)fclose(fp);
        free(tmp);
        return -1;
    }
    if (fflush(fp) != 0 || fchmod(fileno(fp), 0600) != 0) {
        (void)fclose(fp);
    } else if (fclose(fp) == 0 && rename(tmp, path) == 0) {
        rc = 0;
    }
    (void)unlink(tmp);
    free(tmp);
    return rc;
}

static int ack_halt(const char *brain, const char *name)
{
    char *path = halt_file(brain);
    char *parent = NULL;
    char **names = NULL;
    char **events = NULL;
    size_t n = 0;
    size_t i = 0;
    size_t kept = 0;
    int rc = 0;

    if (path == NULL) {
        return -1;
    }
    parent = sided(brain, ".d");
    if (parent == NULL || mkdir_ok(parent) != 0) {
        free(parent);
        free(path);
        return -1;
    }
    free(parent);
    if (read_halts(path, &names, &events, &n) != 0) {
        free(path);
        return -1;
    }
    for (i = 0; i < n; i++) {
        if (strcmp(names[i], name) == 0) {
            free(names[i]);
            free(events[i]);
            continue;
        }
        names[kept] = names[i];
        events[kept] = events[i];
        kept++;
    }
    rc = write_halts(path, names, events, kept);
    free_halts(names, events, kept);
    free(path);
    return rc;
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

int plugin_loop_halt_add(const char *brain, const char *name, const char *event_id)
{
    char *path = NULL;
    char **names = NULL;
    char **events = NULL;
    size_t n = 0;
    size_t i = 0;
    int rc = 0;
    bool found = false;

    if (brain == NULL || name == NULL || halt_ready(brain, &path) != 0) {
        return -1;
    }
    if (read_halts(path, &names, &events, &n) != 0) {
        free(path);
        return -1;
    }
    for (i = 0; i < n; i++) {
        if (strcmp(names[i], name) == 0) {
            free(events[i]);
            events[i] = strdup(event_id != NULL ? event_id : "");
            found = events[i] != NULL;
            break;
        }
    }
    if (!found) {
        char **nn = (char **)realloc(names, (n + 1U) * sizeof(*nn));
        char **ne = (char **)realloc(events, (n + 1U) * sizeof(*ne));

        if (nn == NULL || ne == NULL) {
            free_halts(nn != NULL ? nn : names, ne != NULL ? ne : events, n);
            free(path);
            return -1;
        }
        names = nn;
        events = ne;
        names[n] = strdup(name);
        events[n] = strdup(event_id != NULL ? event_id : "");
        if (names[n] == NULL || events[n] == NULL) {
            free(names[n]);
            free(events[n]);
            free_halts(names, events, n);
            free(path);
            return -1;
        }
        n++;
    }
    rc = write_halts(path, names, events, n);
    free_halts(names, events, n);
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
    char **names = NULL;
    char **events = NULL;
    size_t n = 0;
    size_t i = 0;
    size_t kept = 0;
    int rc = 0;

    if (brain == NULL || event_id == NULL || halt_ready(brain, &path) != 0) {
        return -1;
    }
    if (read_halts(path, &names, &events, &n) != 0) {
        free(path);
        return -1;
    }
    for (i = 0; i < n; i++) {
        if (strcmp(events[i], event_id) == 0) {
            free(names[i]);
            free(events[i]);
            continue;
        }
        names[kept] = names[i];
        events[kept] = events[i];
        kept++;
    }
    rc = write_halts(path, names, events, kept);
    free_halts(names, events, kept);
    free(path);
    return rc;
}

static void warn_halts(const char *brain, const char *only);

void plugin_loop_halt_warn(const char *brain)
{
    if (brain != NULL) {
        warn_halts(brain, NULL);
    }
}

int plugin_index_set_untrusted(const char *brain, const char *name)
{
    char *dir = NULL;
    char *folder = NULL;
    char *path = NULL;
    char *tmp = NULL;
    FILE *fp = NULL;
    int rc = -1;

    if (brain == NULL || name == NULL) {
        return -1;
    }
    dir = sided(brain, ".d/plugins");
    folder = dir != NULL ? sided(dir, "/") : NULL;
    if (folder != NULL) {
        char *full = sided(folder, name);

        free(folder);
        folder = full;
    }
    path = folder != NULL ? sided(folder, "/index.json") : NULL;
    if (dir == NULL || folder == NULL || path == NULL || mkdir_ok(dir) != 0 ||
        mkdir_ok(folder) != 0) {
        free(dir);
        free(folder);
        free(path);
        return -1;
    }
    free(dir);
    free(folder);
    tmp = sided(path, ".tmp");
    fp = tmp != NULL ? fopen(tmp, "w") : NULL;
    if (fp != NULL && fputs("{\"disabled_reason\":\"untrusted\"}\n", fp) >= 0 && fflush(fp) == 0 &&
        fchmod(fileno(fp), 0600) == 0) {
        if (fclose(fp) == 0 && rename(tmp, path) == 0) {
            rc = 0;
        }
        fp = NULL;
    }
    if (fp != NULL) {
        (void)fclose(fp);
    }
    if (tmp != NULL) {
        (void)unlink(tmp);
    }
    free(tmp);
    free(path);
    return rc;
}

static void warn_halts(const char *brain, const char *only)
{
    char *path = halt_file(brain);
    char **names = NULL;
    char **events = NULL;
    size_t n = 0;
    size_t i = 0;

    if (path == NULL || read_halts(path, &names, &events, &n) != 0) {
        free(path);
        return;
    }
    free(path);
    for (i = 0; i < n; i++) {
        if (only == NULL || strcmp(only, names[i]) == 0) {
            (void)diag_plugin_loop_halted(names[i], events[i]);
        }
    }
    free_halts(names, events, n);
}

/* ---- hooks.log ------------------------------------------------------------------------------ */

static bool stamp_old(const char *line, time_t now)
{
    const char *p = strstr(line, "\"at\":\"");
    int y = 0;
    int mo = 0;
    int d = 0;
    int h = 0;
    int mi = 0;
    int s = 0;
    struct tm tm;
    time_t at = 0;

    if (p == NULL || sscanf(p + 6, "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &s) != 6) {
        return false;
    }
    memset(&tm, 0, sizeof(tm));
    tm.tm_year = y - 1900;
    tm.tm_mon = mo - 1;
    tm.tm_mday = d;
    tm.tm_hour = h;
    tm.tm_min = mi;
    tm.tm_sec = s;
    at = timegm(&tm);
    if (at == (time_t)-1) {
        return false;
    }
    return now > at && (now - at) > (time_t)LOG_DAYS * DAY_SECONDS;
}

static int purge_old(const char *path, time_t now)
{
    char *bytes = NULL;
    size_t len = 0;
    int err = 0;
    char *out = NULL;
    size_t used = 0;
    size_t cap = 0;
    const char *p = NULL;
    bool dropped = false;

    if (fileio_read_regular(path, (size_t)LOG_MAX_BYTES + 65536U, &bytes, &len, &err) != 0) {
        return 0;
    }
    p = bytes;
    while (p < bytes + len) {
        const char *nl = (const char *)memchr(p, '\n', (size_t)(bytes + len - p));
        size_t n = nl != NULL ? (size_t)(nl - p) : (size_t)(bytes + len - p);
        char *line = (char *)malloc(n + 1U);

        if (line == NULL) {
            free(bytes);
            free(out);
            return -1;
        }
        memcpy(line, p, n);
        line[n] = '\0';
        if (line[0] != '\0' && !stamp_old(line, now)) {
            if (used + n + 1U > cap) {
                size_t next = cap == 0U ? n + 1U : cap * 2U;
                char *grown = (char *)realloc(out, next);

                if (grown == NULL) {
                    free(line);
                    free(bytes);
                    free(out);
                    return -1;
                }
                out = grown;
                cap = next;
            }
            memcpy(out + used, line, n);
            used += n;
            out[used++] = '\n';
        } else if (line[0] != '\0') {
            dropped = true;
        }
        free(line);
        if (nl == NULL) {
            break;
        }
        p = nl + 1;
    }
    free(bytes);
    if (!dropped) {
        free(out);
        return 0;
    }
    if (used == 0U) {
        (void)unlink(path);
        free(out);
        return 0;
    }
    {
        /* A new 0600 file renamed over the log, so a symlink at the log's path is replaced,
           never written through (the append already opens with O_NOFOLLOW). */
        char *tmp = fileio_sibling_name(path, "tmp", &err);
        int fd = tmp != NULL ? open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600) : -1;
        int rc = -1;

        if (fd >= 0) {
            rc = write(fd, out, used) == (ssize_t)used ? 0 : -1;
            rc = close(fd) == 0 && rc == 0 && rename(tmp, path) == 0 ? 0 : -1;
            if (rc != 0) {
                (void)unlink(tmp);
            }
        }
        free(tmp);
        free(out);
        return rc;
    }
}

static char *log_slot(const char *path, int n)
{
    char rest[16];

    (void)snprintf(rest, sizeof(rest), ".%d", n);
    return sided(path, rest);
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
    fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW, 0600);
    free(path);
    if (fd < 0) {
        return -1;
    }
    (void)fchmod(fd, 0600);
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
    if (rc < 0 || (rc > 0 && (pfd.revents & POLLIN) == 0)) {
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

static int set_enabled(Store *store, const char *data, const char *name, bool on,
                       SettingLayer layer)
{
    char key[SETTING_KEY_MAX + 1];
    const char *items[1];
    SettingWrite write;
    SettingWriteResult result;
    char userdb[REMEMBER_PATH_MAX];
    char err[ERR_CAP];
    SettingStatus st = SETTING_OK;

    items[0] = on ? "true" : "false";
    (void)snprintf(key, sizeof(key), "plugin.%s.enabled", name);
    if (on && strcmp(name, PLUGIN_HYBRID_NAME) != 0) {
        char plugins[REMEMBER_PATH_MAX];
        int resolved = plugin_resolve_plugins_dir(plugins, sizeof(plugins));
        PluginTrustStatus ts = PLUGIN_TRUST_UNTRUSTED;

        /* A path that does not resolve was already reported while loading the registry.
           With no folder, the plugin is not trusted. */
        if (resolved == 0) {
            ts = plugin_trust_check_installed_in(data, plugins, name, getenv("PATH"));
        }

        if (ts == PLUGIN_TRUST_OOM) {
            err_msg(DIAG_OUT_OF_MEMORY, "out of memory");
            return REMEMBER_ERR;
        }
        if (ts != PLUGIN_TRUST_OK) {
            (void)diag_plugin_untrusted_error(name);
            return REMEMBER_ERR;
        }
    }
    memset(&write, 0, sizeof(write));
    memset(&result, 0, sizeof(result));
    err[0] = '\0';
    if (util_resolve_user_db_path(userdb, sizeof(userdb), err, sizeof(err)) != 0) {
        err_msg(DIAG_CANNOT_OPEN, err[0] != '\0' ? err : "can't find user.db");
        return REMEMBER_ERR;
    }
    write.key = key;
    write.items = items;
    write.nitems = 1U;
    write.layer = layer;
    st = store_setting_set(store, userdb, &write, &result, err, sizeof(err));
    if (st != SETTING_OK) {
        char *msg = fmt_alloc("unknown setting \"%s\": plugin %s isn't installed.", key, name);

        if (msg == NULL) {
            err_msg(DIAG_OUT_OF_MEMORY, "out of memory");
            return REMEMBER_ERR;
        }
        (void)diag_error_fix(DIAG_SETTING_UNKNOWN, msg,
                             "Run 'remember settings list' to see all settings.");
        free(msg);
        return st == SETTING_ERR_UNKNOWN ? REMEMBER_NOT_FOUND : REMEMBER_ERR;
    }
    if (on && clear_reason(store_path(store), name, "crash_loop") != 0) {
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

static int plugin_exists(const char *name)
{
    char *message =
        fmt_alloc("\"%s\" is built in, so you can't add a plugin with that name.", name);

    if (message == NULL) {
        err_msg(DIAG_OUT_OF_MEMORY, "out of memory");
        return REMEMBER_ERR;
    }
    (void)diag_error_fix(DIAG_PLUGIN_EXISTS, message,
                         "Give your plugin another name in its plugin.json.");
    free(message);
    return REMEMBER_ERR;
}

static int processes_off(const char *command)
{
    char *message =
        fmt_alloc("this build of remember can't start programs, so it can't run \"%s\".", command);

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
} Slot;

static void slot_clear(Slot *slot)
{
    free(slot->dest);
    free(slot->backup);
    memset(slot, 0, sizeof(*slot));
}

static int slot_take(Slot *slot, const char *dest)
{
    int err = 0;

    memset(slot, 0, sizeof(*slot));
    slot->dest = strdup(dest);
    if (slot->dest == NULL) {
        return -1;
    }
    if (!fileio_exists(dest)) {
        return 0;
    }
    slot->backup = fileio_sibling_name(dest, "old", &err);
    if (slot->backup == NULL || fileio_rename(dest, slot->backup, &err) != 0) {
        return -1;
    }
    return 0;
}

static void slot_rollback(Slot *slot)
{
    int err = 0;

    if (slot->dest != NULL && fileio_exists(slot->dest)) {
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
        fprintf(app_out(), ",\"dev\":%s,\"updated\":%s}", dev ? "true" : "false",
                updated ? "true" : "false") < 0) {
        return REMEMBER_ERR;
    }
    return 0;
}

static int add_plugin(Store *store, bool json, int argc, const char **argv)
{
    const char *dir = NULL;
    bool dev = false;
    int i = 0;
    char data[REMEMBER_PATH_MAX];
    char plugins[REMEMBER_PATH_MAX];
    char *json_path = NULL;
    char *bytes = NULL;
    PluginManifest *man = NULL;
    char *dest = NULL;
    Slot slot;
    int rc = 0;
    const char *ran = NULL;

    memset(&slot, 0, sizeof(slot));
    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--dev") == 0) {
            dev = true;
        } else if (argv[i][0] == '-') {
            err_fmt(DIAG_USAGE, "unknown option %s", argv[i]);
            return REMEMBER_ERR;
        } else if (dir != NULL) {
            err_msg(DIAG_USAGE, "plugin add takes one directory");
            return REMEMBER_ERR;
        } else {
            dir = argv[i];
        }
    }
    if (dir == NULL) {
        err_msg(DIAG_USAGE, "plugin add needs a directory");
        return REMEMBER_ERR;
    }
    if (data_paths(data, sizeof(data), plugins, sizeof(plugins)) != 0) {
        return REMEMBER_ERR;
    }
    json_path = sided(dir, "/plugin.json");
    if (json_path == NULL) {
        err_msg(DIAG_OUT_OF_MEMORY, "out of memory");
        return REMEMBER_ERR;
    }
    rc = read_manifest_file(json_path, &man, &bytes);
    if (rc != 0) {
        free(json_path);
        return rc;
    }
    warn_unknown(man, json_path);
    free(json_path);
    free(bytes);
    if (report_manifest(man) != 0) {
        plugin_manifest_free(man);
        return REMEMBER_ERR;
    }
    if (strcmp(man->name, PLUGIN_HYBRID_NAME) == 0) {
        rc = plugin_exists(man->name);
        plugin_manifest_free(man);
        return rc;
    }
    ran = man->nentries > 0U ? man->entries[0].run.argv[0] : man->name;
    if (!events_processes()) {
        rc = processes_off(ran);
        plugin_manifest_free(man);
        return rc;
    }
    /* A host confirm callback is enough. A terminal is required only when none is set. */
    if (dev && host_now().confirm == NULL && !terminal_now()) {
        rc = diag_plugin_approval(PLUGIN_TRUST_NO_CALLBACK, PLUGIN_TRUST_KIND_PLUGIN, man->name,
                                  "remember plugin add --dev");
        plugin_manifest_free(man);
        return rc;
    }
    if (mkdir_ok(plugins) != 0) {
        plugin_manifest_free(man);
        err_msg(DIAG_IO_ERROR, "can't create the plugins folder.");
        return REMEMBER_ERR;
    }
    if (dev) {
        char *real = realpath(dir, NULL);

        if (real == NULL) {
            plugin_manifest_free(man);
            err_msg(DIAG_CANNOT_OPEN, "can't read the plugin folder.");
            return REMEMBER_ERR;
        }
        rc = finish_install(store, data, real, man, PLUGIN_TRUST_KIND_PLUGIN, true, true,
                            "remember plugin add --dev");
        if (rc == 0 && json) {
            rc = print_added(man->name, real, true, false);
        }
        free(real);
        plugin_manifest_free(man);
        return rc;
    }
    dest = sided(plugins, "/");
    if (dest == NULL) {
        plugin_manifest_free(man);
        return REMEMBER_ERR;
    }
    {
        char *full = sided(dest, man->name);

        free(dest);
        dest = full;
    }
    if (dest == NULL || slot_take(&slot, dest) != 0 || copy_tree(dir, dest, 0) != 0) {
        slot_rollback(&slot);
        free(dest);
        plugin_manifest_free(man);
        err_msg(DIAG_IO_ERROR, "can't copy the plugin folder.");
        return REMEMBER_ERR;
    }
    rc = finish_install(store, data, dest, man, PLUGIN_TRUST_KIND_PLUGIN, false, true,
                        "remember plugin add");
    if (rc != 0) {
        slot_rollback(&slot);
    } else {
        bool updated = slot.backup != NULL;

        slot_keep(&slot);
        if (json) {
            rc = print_added(man->name, dest, false, updated);
        }
    }
    free(dest);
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
    char pad_[6];
    char name[NAME_CAP];
    char timeout[NORM_MEASURE_CANON_CAP];
    char cwd[REMEMBER_PATH_MAX];
    char tail_[7];
} HookSpec;

static bool is_hook_flag(const char *arg)
{
    static const char *const flags[] = {
        "--command", "--event",  "--tag-any",       "--tag-all", "--created-by", "--updated-by",
        "--bin",     "--origin", "--not-caused-by", "--timeout", "--cwd",        "--disabled"};
    size_t i = 0;

    for (i = 0; i < sizeof(flags) / sizeof(flags[0]); i++) {
        if (strcmp(arg, flags[i]) == 0) {
            return true;
        }
    }
    return false;
}

static int take_list(const char **dst, size_t *n, size_t max, const char *value, const char *flag)
{
    if (*n >= max) {
        err_fmt(DIAG_USAGE, "too many %s", flag);
        return -1;
    }
    dst[(*n)++] = value;
    return 0;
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
        char ch = typed[i] == '-' ? '_' : typed[i];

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

    return name != NULL && strchr(name, '-') == NULL && fold_name(name, folded, sizeof(folded));
}

static int expand_cwd(const char *cwd, char *out, size_t cap)
{
    const char *home = getenv("HOME");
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

static int parse_hook(int argc, const char **argv, HookSpec *spec)
{
    int i = 1;
    bool in_command = false;

    memset(spec, 0, sizeof(*spec));
    if (argc < 1 || !fold_name(argv[0], spec->name, sizeof(spec->name))) {
        err_msg(DIAG_USAGE, "invalid plugin name");
        return -1;
    }
    while (i < argc) {
        const char *arg = argv[i];

        if (in_command) {
            if (strcmp(arg, "--") == 0) {
                i++;
                while (i < argc) {
                    if (take_list(spec->args, &spec->nargs, PLUGIN_ARGS_MAX, argv[i],
                                  "--command") != 0) {
                        return -1;
                    }
                    i++;
                }
                break;
            }
            if (is_hook_flag(arg)) {
                in_command = false;
                continue;
            }
            if (take_list(spec->args, &spec->nargs, PLUGIN_ARGS_MAX, arg, "--command") != 0) {
                return -1;
            }
            i++;
            continue;
        }
        if (strcmp(arg, "--command") == 0) {
            in_command = true;
            i++;
        } else if (strcmp(arg, "--disabled") == 0) {
            spec->disabled = true;
            i++;
        } else if (strcmp(arg, "--event") == 0 || strcmp(arg, "--tag-any") == 0 ||
                   strcmp(arg, "--tag-all") == 0 || strcmp(arg, "--created-by") == 0 ||
                   strcmp(arg, "--updated-by") == 0 || strcmp(arg, "--bin") == 0 ||
                   strcmp(arg, "--origin") == 0 || strcmp(arg, "--not-caused-by") == 0 ||
                   strcmp(arg, "--timeout") == 0 || strcmp(arg, "--cwd") == 0) {
            const char **dst = NULL;
            size_t *count = NULL;
            size_t max = 0;

            if (i + 1 >= argc) {
                err_fmt(DIAG_USAGE, "%s needs a value", arg);
                return -1;
            }
            if (strcmp(arg, "--timeout") == 0) {
                long long ms = 0;

                if (!norm_duration_canonical(argv[i + 1], &ms, spec->timeout,
                                             sizeof(spec->timeout)) ||
                    ms < HOOK_TIMEOUT_MIN_MS || ms > HOOK_TIMEOUT_MAX_MS) {
                    err_msg(DIAG_USAGE, "invalid --timeout (must be 1s..1h)");
                    return -1;
                }
                spec->has_timeout = true;
                i += 2;
                continue;
            }
            if (strcmp(arg, "--cwd") == 0) {
                if (expand_cwd(argv[i + 1], spec->cwd, sizeof(spec->cwd)) != 0) {
                    err_msg(DIAG_USAGE, "invalid --cwd (must be absolute, or ~)");
                    return -1;
                }
                i += 2;
                continue;
            }
            if (strcmp(arg, "--event") == 0) {
                dst = spec->events;
                count = &spec->nevents;
                max = PLUGIN_EVENTS_MAX;
            } else if (strcmp(arg, "--tag-any") == 0) {
                dst = spec->tags_any;
                count = &spec->nany;
                max = PLUGIN_TAGS_MAX;
            } else if (strcmp(arg, "--tag-all") == 0) {
                dst = spec->tags_all;
                count = &spec->nall;
                max = PLUGIN_TAGS_MAX;
            } else if (strcmp(arg, "--created-by") == 0) {
                dst = spec->created;
                count = &spec->ncreated;
                max = PLUGIN_ACTORS_MAX;
            } else if (strcmp(arg, "--updated-by") == 0) {
                dst = spec->updated;
                count = &spec->nupdated;
                max = PLUGIN_ACTORS_MAX;
            } else if (strcmp(arg, "--bin") == 0) {
                dst = spec->bins;
                count = &spec->nbins;
                max = PLUGIN_BINS_MAX;
            } else if (strcmp(arg, "--origin") == 0) {
                dst = spec->origins;
                count = &spec->norigins;
                max = PLUGIN_ORIGINS_MAX;
            } else {
                dst = spec->caused;
                count = &spec->ncaused;
                max = PLUGIN_CAUSE_MAX;
            }
            if (take_list(dst, count, max, argv[i + 1], arg) != 0) {
                return -1;
            }
            i += 2;
        } else {
            err_fmt(DIAG_USAGE, "unknown option %s", arg);
            return -1;
        }
    }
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

static char *hook_text(const HookSpec *spec)
{
    char *text = NULL;
    size_t len = 0;
    FILE *fp = open_memstream(&text, &len);
    bool first = true;
    size_t i = 0;

    if (fp == NULL) {
        return NULL;
    }
    if (fputs("{\"format\":\"remember-plugin\",\"version\":1,\"name\":", fp) < 0 ||
        output_json_string(fp, spec->name) != 0 ||
        fputs(",\"plugin_version\":\"0.1.0\",\"protocol\":1,\"actions\":[{\"name\":\"run\","
              "\"events\":[",
              fp) < 0) {
        (void)fclose(fp);
        free(text);
        return NULL;
    }
    for (i = 0; i < spec->nevents; i++) {
        if ((i > 0U && fputc(',', fp) == EOF) || output_json_string(fp, spec->events[i]) != 0) {
            (void)fclose(fp);
            free(text);
            return NULL;
        }
    }
    if (fputs("],\"run\":{\"command\":[", fp) < 0) {
        (void)fclose(fp);
        free(text);
        return NULL;
    }
    for (i = 0; i < spec->nargs; i++) {
        if ((i > 0U && fputc(',', fp) == EOF) || output_json_string(fp, spec->args[i]) != 0) {
            (void)fclose(fp);
            free(text);
            return NULL;
        }
    }
    if (fputs("]", fp) < 0 ||
        (spec->has_timeout && fprintf(fp, ",\"timeout\":\"%s\"", spec->timeout) < 0) ||
        fputs("},\"filter\":{", fp) < 0) {
        (void)fclose(fp);
        free(text);
        return NULL;
    }
    /* origins is never empty (parse_hook defaults it to local), so tags always follows a comma. */
    if (write_string_list(fp, "origins", spec->origins, spec->norigins, &first) != 0 ||
        (spec->nany + spec->nall > 0U && fputs(",\"tags\":{", fp) < 0)) {
        (void)fclose(fp);
        free(text);
        return NULL;
    }
    if (spec->nany + spec->nall > 0U) {
        bool tag_first = true;

        if (write_string_list(fp, "any", spec->tags_any, spec->nany, &tag_first) != 0 ||
            write_string_list(fp, "all", spec->tags_all, spec->nall, &tag_first) != 0 ||
            fputc('}', fp) == EOF) {
            (void)fclose(fp);
            free(text);
            return NULL;
        }
        first = false;
    }
    if (write_string_list(fp, "created_by", spec->created, spec->ncreated, &first) != 0 ||
        write_string_list(fp, "updated_by", spec->updated, spec->nupdated, &first) != 0 ||
        write_string_list(fp, "bins", spec->bins, spec->nbins, &first) != 0 ||
        write_string_list(fp, "not_caused_by", spec->caused, spec->ncaused, &first) != 0 ||
        fputs("},\"working_directory\":", fp) < 0 || output_json_string(fp, spec->cwd) != 0 ||
        fputs("}]}", fp) < 0 || fclose(fp) != 0) {
        free(text);
        return NULL;
    }
    return text;
}

static int write_bytes(const char *path, const char *text)
{
    FILE *fp = fopen(path, "w");
    size_t n = strlen(text);

    if (fp == NULL) {
        return -1;
    }
    if (fwrite(text, 1U, n, fp) != n || fflush(fp) != 0 || fchmod(fileno(fp), 0600) != 0) {
        (void)fclose(fp);
        return -1;
    }
    (void)fclose(fp);
    return 0;
}

static int cmd_hook(Store *store, bool json, int argc, const char **argv)
{
    HookSpec spec;
    char data[REMEMBER_PATH_MAX];
    char plugins[REMEMBER_PATH_MAX];
    char *text = NULL;
    char *dest = NULL;
    char *file = NULL;
    PluginManifest *man = NULL;
    Slot slot;
    int rc = 0;

    memset(&slot, 0, sizeof(slot));
    if (parse_hook(argc, argv, &spec) != 0) {
        return REMEMBER_ERR;
    }
    if (!events_processes()) {
        return processes_off(spec.args[0]);
    }
    if (strcmp(spec.name, PLUGIN_HYBRID_NAME) == 0) {
        return plugin_exists(spec.name);
    }
    if (data_paths(data, sizeof(data), plugins, sizeof(plugins)) != 0) {
        return REMEMBER_ERR;
    }
    text = hook_text(&spec);
    if (text == NULL) {
        err_msg(DIAG_OUT_OF_MEMORY, "out of memory");
        return REMEMBER_ERR;
    }
    if (mkdir_ok(plugins) != 0) {
        free(text);
        err_msg(DIAG_IO_ERROR, "can't create the plugins folder.");
        return REMEMBER_ERR;
    }
    dest = sided(plugins, "/");
    if (dest != NULL) {
        char *full = sided(dest, spec.name);

        free(dest);
        dest = full;
    }
    file = dest != NULL ? sided(dest, "/plugin.json") : NULL;
    if (dest == NULL || file == NULL || slot_take(&slot, dest) != 0 || mkdir_ok(dest) != 0 ||
        write_bytes(file, text) != 0) {
        slot_rollback(&slot);
        free(text);
        free(dest);
        free(file);
        err_msg(DIAG_IO_ERROR, "can't write plugin.json.");
        return REMEMBER_ERR;
    }
    free(text);
    text = NULL;
    rc = read_manifest_file(file, &man, &text);
    free(file);
    if (rc != 0) {
        slot_rollback(&slot);
        free(dest);
        return rc;
    }
    if (report_manifest(man) != 0) {
        plugin_manifest_free(man);
        slot_rollback(&slot);
        free(dest);
        free(text);
        return REMEMBER_ERR;
    }
    free(text);
    rc = finish_install(store, data, dest, man, PLUGIN_TRUST_KIND_HOOK, false, !spec.disabled,
                        "remember plugin hook");
    if (rc != 0) {
        slot_rollback(&slot);
    } else {
        slot_keep(&slot);
        if (json && (fprintf(app_out(), "{\"name\":") < 0 ||
                     output_json_string(app_out(), spec.name) != 0 ||
                     fprintf(app_out(), ",\"path\":") < 0 ||
                     output_json_string(app_out(), dest) != 0 || fputc('}', app_out()) == EOF)) {
            free(dest);
            plugin_manifest_free(man);
            return REMEMBER_ERR;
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
    bool builtin;
    bool enabled;
    bool missing;
    char pad_[4];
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
    Plug *grown = (Plug *)realloc(*items, (*n + 1U) * sizeof(*grown));

    if (grown == NULL) {
        return -1;
    }
    grown[*n] = plug;
    *items = grown;
    (*n)++;
    return 0;
}

static int cmp_plug(const void *a, const void *b)
{
    const char *left = ((const Plug *)a)->name;
    const char *right = ((const Plug *)b)->name;

    if (left == NULL || right == NULL) {
        return -1;
    }
    return strcmp(left, right);
}

static bool enabled_key(const char *key, char *name, size_t cap)
{
    size_t n = 0;
    const char *body = NULL;

    if (key == NULL || strncmp(key, "plugin.", 7) != 0) {
        return false;
    }
    n = strlen(key);
    if (n < 15U || strcmp(key + (n - 8U), ".enabled") != 0) {
        return false;
    }
    body = key + 7;
    n = n - 15U;
    if (n == 0U || n >= cap || memchr(body, '.', n) != NULL) {
        return false;
    }
    memcpy(name, body, n);
    name[n] = '\0';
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
    plug.name = strdup(man->name);
    plug.version = strdup(man->plugin_version);
    plug.folder = strdup(folder);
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
    return value != NULL && strcmp(value, "true") == 0;
}

static int note_enabled(char names[][NAME_CAP], bool *on, bool *brain, size_t *n, size_t cap,
                        const char *key, const char *value, bool from_brain)
{
    char name[NAME_CAP];
    size_t i = 0;

    if (!enabled_key(key, name, sizeof(name))) {
        return 0;
    }
    for (i = 0; i < *n; i++) {
        if (strcmp(names[i], name) == 0) {
            if (from_brain || !brain[i]) {
                on[i] = row_on(value);
                brain[i] = from_brain || brain[i];
            }
            return 0;
        }
    }
    if (*n >= cap) {
        return -1;
    }
    memcpy(names[*n], name, NAME_CAP);
    on[*n] = row_on(value);
    brain[*n] = from_brain;
    (*n)++;
    return 0;
}

static int collect(Store *store, const char *plugins, Plug **out, size_t *n)
{
    Plug *items = NULL;
    size_t count = 0;
    DIR *dir = NULL;
    const struct dirent *ent = NULL;
    char data[REMEMBER_PATH_MAX];
    char **devs = NULL;
    size_t ndev = 0;
    size_t i = 0;
    char names[64][NAME_CAP];
    bool on[64];
    bool from_brain[64];
    size_t nflags = 0;
    SettingStoredRow *rows = NULL;
    size_t nrows = 0;
    char userdb[REMEMBER_PATH_MAX];
    char err[ERR_CAP];
    Plug hybrid;

    *out = NULL;
    *n = 0U;
    memset(&hybrid, 0, sizeof(hybrid));
    memset(on, 0, sizeof(on));
    memset(from_brain, 0, sizeof(from_brain));
    hybrid.name = strdup(PLUGIN_HYBRID_NAME);
    hybrid.version = strdup("1.0.0");
    hybrid.builtin = true;
    if (hybrid.name == NULL || hybrid.version == NULL || plug_add(&items, &count, hybrid) != 0) {
        free(hybrid.name);
        free(hybrid.version);
        plugs_free(items, count);
        err_msg(DIAG_OUT_OF_MEMORY, "out of memory");
        return REMEMBER_ERR;
    }
    dir = opendir(plugins);
    if (dir != NULL) {
        while ((ent = readdir(dir)) != NULL) {
            char *folder = NULL;

            if (ent->d_name[0] == '.') {
                continue;
            }
            folder = sided(plugins, "/");
            if (folder != NULL) {
                char *full = sided(folder, ent->d_name);

                free(folder);
                folder = full;
            }
            if (folder != NULL && add_folder_plug(&items, &count, folder, false) != 0) {
                free(folder);
                (void)closedir(dir);
                plugs_free(items, count);
                err_msg(DIAG_OUT_OF_MEMORY, "out of memory");
                return REMEMBER_ERR;
            }
            free(folder);
        }
        (void)closedir(dir);
    }
    if (util_resolve_data_dir(data, sizeof(data), err, sizeof(err)) == 0) {
        ndev = plugin_trust_dev_folders(data, &devs);
    }
    if (ndev == (size_t)-1) {
        plugs_free(items, count);
        err_msg(DIAG_OUT_OF_MEMORY, "out of memory");
        return REMEMBER_ERR;
    }
    for (i = 0; i < ndev; i++) {
        if (add_folder_plug(&items, &count, devs[i], true) != 0) {
            plugs_free(items, count);
            err_msg(DIAG_OUT_OF_MEMORY, "out of memory");
            return REMEMBER_ERR;
        }
        free(devs[i]);
    }
    free(devs);
    err[0] = '\0';
    if (util_resolve_user_db_path(userdb, sizeof(userdb), err, sizeof(err)) == 0 &&
        store_setting_list_live(store, userdb, SETTING_LAYER_USER, &rows, &nrows, err,
                                sizeof(err)) == SETTING_OK) {
        for (i = 0; i < nrows; i++) {
            (void)note_enabled(names, on, from_brain, &nflags, 64, rows[i].key, rows[i].value,
                               false);
        }
        store_setting_rows_free(rows, nrows);
        rows = NULL;
        nrows = 0U;
    }
    if (util_resolve_user_db_path(userdb, sizeof(userdb), err, sizeof(err)) == 0 &&
        store_setting_list_live(store, userdb, SETTING_LAYER_BRAIN, &rows, &nrows, err,
                                sizeof(err)) == SETTING_OK) {
        for (i = 0; i < nrows; i++) {
            (void)note_enabled(names, on, from_brain, &nflags, 64, rows[i].key, rows[i].value,
                               true);
        }
        store_setting_rows_free(rows, nrows);
    }
    for (i = 0; i < nflags; i++) {
        size_t p = 0;
        bool found = false;

        for (p = 0; p < count; p++) {
            if (strcmp(items[p].name, names[i]) == 0) {
                items[p].enabled = on[i];
                found = true;
                break;
            }
        }
        if (!found && on[i]) {
            Plug missing;

            memset(&missing, 0, sizeof(missing));
            missing.name = strdup(names[i]);
            missing.enabled = true;
            missing.missing = true;
            if (missing.name == NULL || plug_add(&items, &count, missing) != 0) {
                free(missing.name);
                plugs_free(items, count);
                err_msg(DIAG_OUT_OF_MEMORY, "out of memory");
                return REMEMBER_ERR;
            }
        }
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
    if (ms % 1000 == 0) {
        (void)snprintf(buf, cap, "%llds", ms / 1000);
    } else {
        (void)snprintf(buf, cap, "%lldms", ms);
    }
}

static int write_actions(FILE *fp, const PluginManifest *man)
{
    size_t i = 0;

    if (fputs(",\"actions\":[", fp) < 0) {
        return -1;
    }
    if (man == NULL) {
        return fputc(']', fp) == EOF ? -1 : 0;
    }
    for (i = 0; i < man->nentries; i++) {
        const PluginEntry *entry = &man->entries[i];

        if (i > 0U && fputc(',', fp) == EOF) {
            return -1;
        }
        if (fputs("{\"name\":", fp) < 0 || output_json_string(fp, entry->name) != 0) {
            return -1;
        }
        if (!entry->is_filter) {
            char timeout[32];

            format_timeout(entry->run.timeout_ms, timeout, sizeof(timeout));
            if (fprintf(fp, ",\"timeout\":\"%s\",\"timeout_ms\":%lld", timeout,
                        entry->run.timeout_ms) < 0) {
                return -1;
            }
        }
        if (fputc('}', fp) == EOF) {
            return -1;
        }
    }
    return fputc(']', fp) == EOF ? -1 : 0;
}

static int write_plug_json(FILE *fp, const Plug *plug)
{
    if (fputs("{\"name\":", fp) < 0 || output_json_string(fp, plug->name) != 0 ||
        fprintf(fp, ",\"enabled\":%s,\"dev\":%s,\"state\":\"%s\",\"index\":\"%s\"",
                plug->enabled ? "true" : "false", plug->dev ? "true" : "false",
                plug->missing ? "missing" : "installed", index_word(plug)) < 0) {
        return -1;
    }
    if (plug->version != NULL &&
        (fputs(",\"plugin_version\":", fp) < 0 || output_json_string(fp, plug->version) != 0)) {
        return -1;
    }
    if (plug->builtin && fputs(",\"builtin\":true", fp) < 0) {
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

static int list_plugins(Store *store, bool json)
{
    char data[REMEMBER_PATH_MAX];
    char plugins[REMEMBER_PATH_MAX];
    Plug *items = NULL;
    size_t n = 0;
    size_t i = 0;
    int rc = 0;

    if (data_paths(data, sizeof(data), plugins, sizeof(plugins)) != 0 ||
        collect(store, plugins, &items, &n) != 0) {
        return REMEMBER_ERR;
    }
    warn_listed(items, n, store_path(store));
    if (json) {
        if (fputs("{\"plugins\":[", app_out()) < 0) {
            plugs_free(items, n);
            return REMEMBER_ERR;
        }
        for (i = 0; i < n; i++) {
            if (i > 0U && fputc(',', app_out()) == EOF) {
                plugs_free(items, n);
                return REMEMBER_ERR;
            }
            if (write_plug_json(app_out(), &items[i]) != 0) {
                plugs_free(items, n);
                return REMEMBER_ERR;
            }
        }
        if (fputs("]}", app_out()) < 0) {
            plugs_free(items, n);
            return REMEMBER_ERR;
        }
    } else {
        for (i = 0; i < n; i++) {
            const Plug *plug = &items[i];

            if (fprintf(app_out(), "%s  %s  %s  %s%s%s\n", plug->name,
                        plug->version != NULL ? plug->version : "-",
                        plug->enabled ? "enabled" : "disabled", index_plain(plug),
                        plug->dev ? "  dev" : "", plug->missing ? "  missing" : "") < 0) {
                plugs_free(items, n);
                return REMEMBER_ERR;
            }
        }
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
    if (argc != 1 || argv[0][0] == '-') {
        err_msg(DIAG_USAGE, "the command needs a plugin name");
        return -1;
    }
    *name = argv[0];
    return 0;
}

static int write_status(FILE *fp, const Plug *plug, const char *brain)
{
    char reason[32];
    char *index_path = NULL;
    char *bytes = NULL;
    size_t len = 0;
    int err = 0;
    JsonValue *root = NULL;
    const char *disabled = NULL;
    const char *state = index_word(plug);

    reason[0] = '\0';
    if (!plug->builtin && !plug->missing && brain != NULL && plug->name != NULL) {
        char *dir = sided(brain, ".d/plugins/");

        index_path = dir != NULL ? sided(dir, plug->name) : NULL;
        free(dir);
        if (index_path != NULL) {
            char *file = sided(index_path, "/index.json");

            free(index_path);
            index_path = file;
        }
    }
    if (index_path != NULL &&
        fileio_read_regular(index_path, (size_t)PLUGIN_JSON_MAX, &bytes, &len, &err) == 0 &&
        jsonread_parse(bytes, len, &root) == JSONREAD_OK && root->type == JSON_OBJECT) {
        for (size_t i = 0; i < root->u.object.n; i++) {
            const JsonValue *value = root->u.object.members[i].value;

            if (strcmp(root->u.object.members[i].key, "disabled_reason") == 0 &&
                value->type == JSON_STRING && value->u.string.len < sizeof(reason)) {
                memcpy(reason, value->u.string.bytes, value->u.string.len + 1U);
                disabled = reason;
                state = "disabled";
            }
        }
    }
    jsonread_free(root);
    free(bytes);
    free(index_path);
    if (disabled == NULL && !plug->enabled) {
        disabled = "user";
    }
    if (fputs("{\"name\":", fp) < 0 || output_json_string(fp, plug->name) != 0 ||
        fputs(",\"plugin_version\":", fp) < 0 ||
        output_json_string(fp, plug->version != NULL ? plug->version : "") != 0 ||
        fprintf(fp, ",\"protocol\":1,\"enabled\":%s,\"disabled_reason\":",
                plug->enabled ? "true" : "false") < 0) {
        return -1;
    }
    if (disabled == NULL) {
        if (fputs("null", fp) < 0) {
            return -1;
        }
    } else if (output_json_string(fp, disabled) != 0) {
        return -1;
    }
    if (fprintf(fp,
                ",\"dev\":%s,\"process\":{\"state\":\"stopped\",\"pid\":null,\"started_at\":null,"
                "\"cold_start_ms\":null,\"strikes\":0,\"crashes_10m\":0},\"index\":{\"state\":\"%"
                "s\",\"coverage\":null,\"index_version\":null,\"backfill\":{\"pending\":false,"
                "\"mode\":null,\"seq\":null,\"total\":null}},\"entries\":[",
                plug->dev ? "true" : "false", state) < 0) {
        return -1;
    }
    if (plug->man != NULL) {
        for (size_t i = 0; i < plug->man->nentries; i++) {
            const PluginEntry *entry = &plug->man->entries[i];
            char budget[32];

            if (i > 0U && fputc(',', fp) == EOF) {
                return -1;
            }
            format_timeout(entry->is_filter ? entry->budget_ms : 0, budget, sizeof(budget));
            if (fputs("{\"name\":", fp) < 0 || output_json_string(fp, entry->name) != 0 ||
                fprintf(fp, ",\"point\":\"%s\",\"budget\":",
                        entry->is_filter ? entry->point : "action") < 0) {
                return -1;
            }
            if (entry->is_filter) {
                if (output_json_string(fp, budget) != 0) {
                    return -1;
                }
            } else if (fputs("null", fp) < 0) {
                return -1;
            }
            if (fputs(",\"last_status\":null,\"last_duration_ms\":null}", fp) < 0) {
                return -1;
            }
        }
    }
    return fputs("],\"last_problems\":[]}", fp) < 0 ? -1 : 0;
}

static int cmd_status(Store *store, bool json, int argc, const char **argv)
{
    const char *name = NULL;
    const char *ack = NULL;
    int i = 0;
    char data[REMEMBER_PATH_MAX];
    char plugins[REMEMBER_PATH_MAX];
    Plug *items = NULL;
    size_t n = 0;
    size_t p = 0;
    int rc = 0;

    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--ack") == 0) {
            if (i + 1 >= argc) {
                err_msg(DIAG_USAGE, "--ack needs a name");
                return REMEMBER_ERR;
            }
            ack = argv[++i];
        } else if (argv[i][0] == '-') {
            err_fmt(DIAG_USAGE, "unknown option %s", argv[i]);
            return REMEMBER_ERR;
        } else if (name != NULL) {
            err_msg(DIAG_USAGE, "plugin status takes one name");
            return REMEMBER_ERR;
        } else {
            name = argv[i];
        }
    }
    if (ack != NULL && ack_halt(store_path(store), ack) != 0) {
        err_msg(DIAG_IO_ERROR, "can't update the halt record.");
        return REMEMBER_ERR;
    }
    if (data_paths(data, sizeof(data), plugins, sizeof(plugins)) != 0 ||
        collect(store, plugins, &items, &n) != 0) {
        return REMEMBER_ERR;
    }
    if (name != NULL && find_plug(items, n, name) == NULL) {
        plugs_free(items, n);
        err_fmt(DIAG_NOT_FOUND, "no plugin \"%s\"", name);
        return REMEMBER_NOT_FOUND;
    }
    warn_halts(store_path(store), name);
    for (p = 0; p < n; p++) {
        if (items[p].missing && (name == NULL || strcmp(name, items[p].name) == 0)) {
            (void)diag_plugin_missing(items[p].name);
        }
    }
    if (json) {
        bool any = false;

        if (fputs("{\"plugins\":[", app_out()) < 0) {
            plugs_free(items, n);
            return REMEMBER_ERR;
        }
        for (p = 0; p < n; p++) {
            if (name != NULL && strcmp(items[p].name, name) != 0) {
                continue;
            }
            if (any && fputc(',', app_out()) == EOF) {
                plugs_free(items, n);
                return REMEMBER_ERR;
            }
            any = true;
            if (write_status(app_out(), &items[p], store_path(store)) != 0) {
                plugs_free(items, n);
                return REMEMBER_ERR;
            }
        }
        if (fputs("]}", app_out()) < 0) {
            plugs_free(items, n);
            return REMEMBER_ERR;
        }
    }
    plugs_free(items, n);
    return rc;
}

static int cmd_show(Store *store, bool json, int argc, const char **argv)
{
    const char *name = NULL;
    char data[REMEMBER_PATH_MAX];
    char plugins[REMEMBER_PATH_MAX];
    Plug *items = NULL;
    size_t n = 0;
    const Plug *plug = NULL;
    PluginTrustStatus trusted = PLUGIN_TRUST_UNTRUSTED;

    if (require_name(argc, argv, &name) != 0) {
        return REMEMBER_ERR;
    }
    if (data_paths(data, sizeof(data), plugins, sizeof(plugins)) != 0 ||
        collect(store, plugins, &items, &n) != 0) {
        return REMEMBER_ERR;
    }
    plug = find_plug(items, n, name);
    if (plug == NULL) {
        plugs_free(items, n);
        err_fmt(DIAG_NOT_FOUND, "no plugin \"%s\"", name);
        return REMEMBER_NOT_FOUND;
    }
    trusted = strcmp(name, PLUGIN_HYBRID_NAME) == 0
                  ? PLUGIN_TRUST_OK
                  : plugin_trust_check_installed_in(data, plugins, name, getenv("PATH"));
    if (json) {
        if (fputs("{\"name\":", app_out()) < 0 || output_json_string(app_out(), plug->name) != 0 ||
            fprintf(app_out(), ",\"enabled\":%s,\"dev\":%s,\"trusted\":%s,\"index\":\"%s\"}",
                    plug->enabled ? "true" : "false", plug->dev ? "true" : "false",
                    trusted == PLUGIN_TRUST_OK ? "true" : "false", index_word(plug)) < 0) {
            plugs_free(items, n);
            return REMEMBER_ERR;
        }
    } else if (fprintf(app_out(), "%s  %s  %s  %s\n", plug->name,
                       plug->version != NULL ? plug->version : "-",
                       trusted == PLUGIN_TRUST_OK ? "trusted" : "untrusted",
                       index_plain(plug)) < 0) {
        plugs_free(items, n);
        return REMEMBER_ERR;
    }
    plugs_free(items, n);
    return 0;
}

static int ensure_plugin(const Store *store, const char *data, const char *name)
{
    char plugins[REMEMBER_PATH_MAX];
    char *folder = NULL;
    PluginManifest *man = NULL;

    if (strcmp(name, PLUGIN_HYBRID_NAME) == 0) {
        return 0;
    }
    if (!name_ok(name)) {
        return 1;
    }
    if (plugin_resolve_plugins_dir(plugins, sizeof(plugins)) != 0) {
        return -1;
    }
    folder = sided(plugins, "/");
    if (folder != NULL) {
        char *full = sided(folder, name);

        free(folder);
        folder = full;
    }
    if (folder != NULL) {
        char *file = sided(folder, "/plugin.json");

        man = file != NULL ? quiet_manifest(file) : NULL;
        free(file);
    }
    free(folder);
    if (man == NULL) {
        char **devs = NULL;
        size_t ndev = plugin_trust_dev_folders(data, &devs);
        size_t i = 0;

        if (ndev == (size_t)-1) {
            return -1;
        }
        for (i = 0; i < ndev && man == NULL; i++) {
            char *file = sided(devs[i], "/plugin.json");
            PluginManifest *one = file != NULL ? quiet_manifest(file) : NULL;

            free(file);
            if (one != NULL && strcmp(one->name, name) == 0) {
                man = one;
            } else {
                plugin_manifest_free(one);
            }
            free(devs[i]);
        }
        free(devs);
    }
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

static int cmd_switch(Store *store, bool json, int argc, const char **argv, bool on)
{
    const char *name = NULL;
    SettingLayer layer = SETTING_LAYER_USER;
    char data[REMEMBER_PATH_MAX];
    char err[ERR_CAP];
    int i = 0;
    int have = 0;

    err[0] = '\0';
    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--scope") == 0) {
            if (i + 1 >= argc ||
                (strcmp(argv[i + 1], "brain") != 0 && strcmp(argv[i + 1], "user") != 0)) {
                err_msg(DIAG_USAGE, "invalid --scope (must be brain or user)");
                return REMEMBER_ERR;
            }
            layer = strcmp(argv[++i], "brain") == 0 ? SETTING_LAYER_BRAIN : SETTING_LAYER_USER;
        } else if (argv[i][0] == '-') {
            err_fmt(DIAG_USAGE, "unknown option %s", argv[i]);
            return REMEMBER_ERR;
        } else if (name != NULL) {
            err_msg(DIAG_USAGE, "the command takes one name");
            return REMEMBER_ERR;
        } else {
            name = argv[i];
        }
    }
    if (name == NULL) {
        err_msg(DIAG_USAGE, "the command needs a plugin name");
        return REMEMBER_ERR;
    }
    if (util_resolve_data_dir(data, sizeof(data), err, sizeof(err)) != 0) {
        err_msg(DIAG_CANNOT_OPEN, err[0] != '\0' ? err : "can't find the data directory");
        return REMEMBER_ERR;
    }
    have = ensure_plugin(store, data, name);
    if (have < 0) {
        err_msg(DIAG_OUT_OF_MEMORY, "out of memory");
        return REMEMBER_ERR;
    }
    if (have > 0) {
        char key[SETTING_KEY_MAX + 1];
        char *msg = NULL;

        (void)snprintf(key, sizeof(key), "plugin.%s.enabled", name);
        msg = fmt_alloc("unknown setting \"%s\": plugin %s isn't installed.", key, name);
        if (msg == NULL) {
            err_msg(DIAG_OUT_OF_MEMORY, "out of memory");
            return REMEMBER_ERR;
        }
        (void)diag_error_fix(DIAG_SETTING_UNKNOWN, msg,
                             "Run 'remember settings list' to see all settings.");
        free(msg);
        return REMEMBER_NOT_FOUND;
    }
    if (set_enabled(store, data, name, on, layer) != 0) {
        return REMEMBER_ERR;
    }
    if (json &&
        fprintf(app_out(), "{\"name\":\"%s\",\"enabled\":%s,\"scope\":\"%s\"}", name,
                on ? "true" : "false", layer == SETTING_LAYER_BRAIN ? "brain" : "user") < 0) {
        return REMEMBER_ERR;
    }
    return 0;
}

static int cmd_trust(const Store *store, bool json, int argc, const char **argv)
{
    const char *name = NULL;
    char data[REMEMBER_PATH_MAX];
    char err[ERR_CAP];
    char *folder = NULL;
    bool dev = false;
    int rc = 0;

    if (require_name(argc, argv, &name) != 0) {
        return REMEMBER_ERR;
    }
    if (strcmp(name, PLUGIN_HYBRID_NAME) == 0) {
        if (json && fputs("{\"name\":\"hybrid\",\"trusted\":true}", app_out()) < 0) {
            return REMEMBER_ERR;
        }
        return 0;
    }
    if (!name_ok(name)) {
        err_fmt(DIAG_NOT_FOUND, "no plugin \"%s\"", name);
        return REMEMBER_NOT_FOUND;
    }
    err[0] = '\0';
    if (util_resolve_data_dir(data, sizeof(data), err, sizeof(err)) != 0) {
        err_msg(DIAG_CANNOT_OPEN, err[0] != '\0' ? err : "can't find the data directory");
        return REMEMBER_ERR;
    }
    {
        char plugins[REMEMBER_PATH_MAX];

        if (plugin_resolve_plugins_dir(plugins, sizeof(plugins)) != 0) {
            err_msg(DIAG_INVALID_ARGUMENT, "the plugins folder path is too long");
            return REMEMBER_ERR;
        }
        folder = sided(plugins, "/");
    }
    if (folder != NULL) {
        char *full = sided(folder, name);

        free(folder);
        folder = full;
    }
    if (folder == NULL || !fileio_is_dir(folder)) {
        char **devs = NULL;
        size_t ndev = plugin_trust_dev_folders(data, &devs);
        size_t i = 0;

        free(folder);
        folder = NULL;
        dev = true;
        for (i = 0; i < ndev; i++) {
            char *file = sided(devs[i], "/plugin.json");
            PluginManifest *man = file != NULL ? quiet_manifest(file) : NULL;

            free(file);
            if (folder == NULL && man != NULL && strcmp(man->name, name) == 0) {
                folder = strdup(devs[i]);
            }
            plugin_manifest_free(man);
            free(devs[i]);
        }
        free(devs);
    }
    if (folder == NULL) {
        err_fmt(DIAG_NOT_FOUND, "no plugin \"%s\"", name);
        return REMEMBER_NOT_FOUND;
    }
    rc =
        allow_installed(data, folder, name, PLUGIN_TRUST_KIND_PLUGIN, dev, "remember plugin trust");
    if (rc == 0) {
        (void)clear_reason(store_path(store), name, NULL);
        if (json &&
            (fputs("{\"name\":", app_out()) < 0 || output_json_string(app_out(), name) != 0 ||
             fputs(",\"trusted\":true}", app_out()) < 0)) {
            free(folder);
            return REMEMBER_ERR;
        }
    }
    free(folder);
    return rc;
}

static size_t data_dirs(const char *name, const char *skip_note)
{
    char data[REMEMBER_PATH_MAX];
    char err[ERR_CAP];
    char *file = NULL;
    BrainList list;
    size_t i = 0;
    size_t count = 0;

    (void)skip_note;
    memset(&list, 0, sizeof(list));
    err[0] = '\0';
    if (util_resolve_data_dir(data, sizeof(data), err, sizeof(err)) != 0) {
        return 0U;
    }
    file = sided(data, "/brains.json");
    if (file != NULL) {
        (void)brain_list_read(file, &list);
        free(file);
    }
    for (i = 0; i < list.count; i++) {
        char *dir = sided(list.rows[i].path, ".d/plugins/");
        char *full = dir != NULL ? sided(dir, name) : NULL;

        free(dir);
        if (full != NULL && fileio_is_dir(full)) {
            count++;
        }
        free(full);
    }
    brain_list_free(&list);
    return count;
}

static size_t delete_data_dirs(const char *name)
{
    char data[REMEMBER_PATH_MAX];
    char err[ERR_CAP];
    char *file = NULL;
    BrainList list;
    size_t i = 0;
    size_t count = 0;

    memset(&list, 0, sizeof(list));
    err[0] = '\0';
    if (util_resolve_data_dir(data, sizeof(data), err, sizeof(err)) != 0) {
        return 0U;
    }
    file = sided(data, "/brains.json");
    if (file == NULL) {
        return 0U;
    }
    (void)brain_list_read(file, &list);
    free(file);
    for (i = 0; i < list.count; i++) {
        char *dir = sided(list.rows[i].path, ".d/plugins/");
        char *full = dir != NULL ? sided(dir, name) : NULL;

        free(dir);
        if (full != NULL && fileio_is_dir(full)) {
            fileio_remove_tree(full);
            count++;
        }
        free(full);
    }
    brain_list_free(&list);
    return count;
}

static int print_removed(bool json, const char *name, size_t count, bool deleted)
{
    char line[512];

    if (json) {
        if (fputs("{\"name\":", app_out()) < 0 || output_json_string(app_out(), name) != 0 ||
            fprintf(app_out(), ",\"brains\":%zu,\"deleted\":%s}", count,
                    deleted ? "true" : "false") < 0) {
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
    return json ? print_removed(true, name, 0U, false) : 0;
}

static int cmd_remove(Store *store, bool json, int argc, const char **argv)
{
    const char *name = NULL;
    bool wipe = false;
    int i = 0;
    char data[REMEMBER_PATH_MAX];
    char err[ERR_CAP];
    char *folder = NULL;
    size_t count = 0;
    PluginTrustStatus st = PLUGIN_TRUST_OK;
    bool found = false;

    (void)store;
    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--delete-data") == 0) {
            wipe = true;
        } else if (argv[i][0] == '-') {
            err_fmt(DIAG_USAGE, "unknown option %s", argv[i]);
            return REMEMBER_ERR;
        } else if (name != NULL) {
            err_msg(DIAG_USAGE, "plugin remove takes one name");
            return REMEMBER_ERR;
        } else {
            name = argv[i];
        }
    }
    if (name == NULL) {
        err_msg(DIAG_USAGE, "plugin remove needs a name");
        return REMEMBER_ERR;
    }
    if (strcmp(name, PLUGIN_HYBRID_NAME) == 0) {
        err_fmt(DIAG_NOT_FOUND, "no plugin \"%s\"", name);
        return REMEMBER_NOT_FOUND;
    }
    if (!name_ok(name)) {
        return remove_nothing(json, name);
    }
    err[0] = '\0';
    if (util_resolve_data_dir(data, sizeof(data), err, sizeof(err)) != 0) {
        err_msg(DIAG_CANNOT_OPEN, err[0] != '\0' ? err : "can't find the data directory");
        return REMEMBER_ERR;
    }
    {
        char plugins[REMEMBER_PATH_MAX];

        if (plugin_resolve_plugins_dir(plugins, sizeof(plugins)) != 0) {
            err_msg(DIAG_INVALID_ARGUMENT, "the plugins folder path is too long");
            return REMEMBER_ERR;
        }
        folder = sided(plugins, "/");
        if (folder != NULL) {
            char *full = sided(folder, name);

            free(folder);
            folder = full;
        }
        found = folder != NULL && fileio_is_dir(folder);
        if (!found) {
            /* No copied folder. A trust record (including a dev install) still counts as
               installed. No record is the warning, and the command exits 0. */
            PluginTrustStatus have =
                plugin_trust_check_installed_in(data, plugins, name, getenv("PATH"));

            if (have == PLUGIN_TRUST_OOM) {
                free(folder);
                err_msg(DIAG_OUT_OF_MEMORY, "out of memory");
                return REMEMBER_ERR;
            }
            if (have == PLUGIN_TRUST_UNTRUSTED) {
                free(folder);
                return remove_nothing(json, name);
            }
        }
    }
    st = plugin_trust_forget(data, name);
    if (st != PLUGIN_TRUST_OK) {
        free(folder);
        return trust_failed(st, PLUGIN_TRUST_KIND_PLUGIN, name, "remember plugin remove");
    }
    if (found) {
        fileio_remove_tree(folder);
    }
    free(folder);
    count = wipe ? delete_data_dirs(name) : data_dirs(name, NULL);
    return print_removed(json, name, count, wipe);
}

/* ---- log ------------------------------------------------------------------------------------- */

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

static time_t obj_time(const JsonValue *obj)
{
    const char *at = obj_str(obj, "at");
    int y = 0;
    int mo = 0;
    int d = 0;
    int h = 0;
    int mi = 0;
    int s = 0;
    struct tm tm;

    if (at == NULL || sscanf(at, "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &s) != 6) {
        return (time_t)-1;
    }
    memset(&tm, 0, sizeof(tm));
    tm.tm_year = y - 1900;
    tm.tm_mon = mo - 1;
    tm.tm_mday = d;
    tm.tm_hour = h;
    tm.tm_min = mi;
    tm.tm_sec = s;
    return timegm(&tm);
}

static void human_at(const char *stamp, char *buf, size_t cap)
{
    time_t instant = 0;
    time_t now = time(NULL);
    struct tm utc;
    struct tm local;
    struct tm nowtm;
    SettingWhen when;
    int y = 0;
    int mo = 0;
    int d = 0;
    int h = 0;
    int mi = 0;
    int s = 0;

    (void)snprintf(buf, cap, "%s", stamp != NULL ? stamp : "");
    if (stamp == NULL || sscanf(stamp, "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &s) != 6) {
        return;
    }
    memset(&utc, 0, sizeof(utc));
    utc.tm_year = y - 1900;
    utc.tm_mon = mo - 1;
    utc.tm_mday = d;
    utc.tm_hour = h;
    utc.tm_min = mi;
    utc.tm_sec = s;
    instant = timegm(&utc);
    memset(&when, 0, sizeof(when));
    when.year = y;
    when.month = mo;
    when.day = d;
    when.hour = h;
    when.minute = mi;
    when.utc_suffix = true;
    if (localtime_r(&now, &nowtm) != NULL) {
        when.year_now = nowtm.tm_year + 1900;
    }
    if (instant != (time_t)-1 && localtime_r(&instant, &local) != NULL) {
        when.year = local.tm_year + 1900;
        when.month = local.tm_mon + 1;
        when.day = local.tm_mday;
        when.hour = local.tm_hour;
        when.minute = local.tm_min;
        when.utc_suffix = false;
    }
    {
        char formatted[64];

        if (setting_format_when(when, formatted, sizeof(formatted))) {
            (void)snprintf(buf, cap, "%s", formatted);
        }
    }
}

static int emit_run(bool json, bool follow, const JsonValue *obj)
{
    const char *event = obj_str(obj, "event");
    const char *at = obj_str(obj, "at");
    const char *plugin = obj_str(obj, "plugin");
    const char *action = obj_str(obj, "action");

    if (json && follow) {
        if (fputs(
                "{\"format\":\"remember-message\",\"version\":1,\"type\":\"plugin.run\",\"data\":",
                app_out()) < 0) {
            return -1;
        }
        if (event != NULL && strcmp(event, "skipped_source") == 0) {
            const JsonValue *count = obj_get(obj, "count");
            const char *text =
                count != NULL && count->type == JSON_NUMBER ? count->u.number.bytes : "0";

            if (fputs("{\"version\":1,\"at\":", app_out()) < 0 ||
                output_json_string(app_out(), at != NULL ? at : "") != 0 ||
                fputs(",\"event\":\"skipped_source\",\"event_type\":", app_out()) < 0 ||
                output_json_string(app_out(), obj_str(obj, "event_type") != NULL
                                                  ? obj_str(obj, "event_type")
                                                  : "") != 0 ||
                fputs(",\"command\":", app_out()) < 0 ||
                output_json_string(app_out(), obj_str(obj, "command") != NULL
                                                  ? obj_str(obj, "command")
                                                  : "") != 0 ||
                fputs(",\"origin\":", app_out()) < 0 ||
                output_json_string(
                    app_out(), obj_str(obj, "origin") != NULL ? obj_str(obj, "origin") : "") != 0 ||
                fputs(",\"plugin\":", app_out()) < 0 ||
                output_json_string(app_out(), plugin != NULL ? plugin : "") != 0 ||
                fputs(",\"action\":", app_out()) < 0 ||
                output_json_string(app_out(), action != NULL ? action : "") != 0 ||
                fprintf(app_out(), ",\"count\":%s}}\n", text) < 0) {
                return -1;
            }
            return 0;
        }
        if (fputs("{\"version\":1,\"at\":", app_out()) < 0 ||
            output_json_string(app_out(), at != NULL ? at : "") != 0 ||
            fputs(",\"event\":", app_out()) < 0 ||
            output_json_string(app_out(), event != NULL ? event : "") != 0 ||
            fputs(",\"plugin\":", app_out()) < 0 ||
            output_json_string(app_out(), plugin != NULL ? plugin : "") != 0 ||
            fputs(",\"action\":", app_out()) < 0 ||
            output_json_string(app_out(), action != NULL ? action : "") != 0 ||
            fputs("}}\n", app_out()) < 0) {
            return -1;
        }
        return 0;
    }
    if (!json) {
        char when[64];
        char line[LINE_CAP];

        human_at(at, when, sizeof(when));
        if (event != NULL && strcmp(event, "skipped_source") == 0) {
            const JsonValue *count = obj_get(obj, "count");
            long long n = 0;

            if (count != NULL && count->type == JSON_NUMBER) {
                n = atoll(count->u.number.bytes);
            }
            (void)snprintf(line, sizeof(line),
                           "%s  skipped \"%s\" for %lld %s %s from 'remember %s', because its "
                           "origins don't include %s.",
                           when, action != NULL ? action : "", n,
                           obj_str(obj, "event_type") != NULL ? obj_str(obj, "event_type") : "",
                           n == 1 ? "event" : "events",
                           obj_str(obj, "command") != NULL ? obj_str(obj, "command") : "",
                           obj_str(obj, "origin") != NULL ? obj_str(obj, "origin") : "");
        } else {
            (void)snprintf(line, sizeof(line), "%s  %s %s/%s", when, event != NULL ? event : "",
                           plugin != NULL ? plugin : "", action != NULL ? action : "");
        }
        if (output_text_human(app_out(), line, false) != 0 || fputc('\n', app_out()) == EOF) {
            return -1;
        }
    }
    return 0;
}

static int scan_file(const char *path, const char *plugin, time_t cutoff, bool use_cutoff,
                     bool json, bool follow, size_t *seen, size_t *shown)
{
    char *bytes = NULL;
    size_t len = 0;
    int err = 0;
    const char *p = NULL;

    if (fileio_read_regular(path, (size_t)LOG_MAX_BYTES + 65536U, &bytes, &len, &err) != 0) {
        return 0;
    }
    p = bytes;
    while (p < bytes + len) {
        const char *nl = (const char *)memchr(p, '\n', (size_t)(bytes + len - p));
        size_t n = nl != NULL ? (size_t)(nl - p) : (size_t)(bytes + len - p);
        JsonValue *obj = NULL;

        if (n > 0U && jsonread_parse(p, n, &obj) == JSONREAD_OK && obj->type == JSON_OBJECT) {
            const char *who = obj_str(obj, "plugin");
            time_t at = obj_time(obj);
            if (who != NULL && strcmp(who, plugin) == 0 &&
                (!use_cutoff || (at != (time_t)-1 && at >= cutoff))) {
                if (*seen >= *shown) {
                    if (!json || follow) {
                        if (emit_run(json, follow, obj) != 0) {
                            jsonread_free(obj);
                            free(bytes);
                            return -1;
                        }
                    }
                    if (json && !follow) {
                        if (*shown > 0U && fputc(',', app_out()) == EOF) {
                            jsonread_free(obj);
                            free(bytes);
                            return -1;
                        }
                        if (fputc('{', app_out()) == EOF) {
                            jsonread_free(obj);
                            free(bytes);
                            return -1;
                        }
                        /* Re-print the data fields without the envelope emit_run would add.
                           Use the skipped_source order when that is the event. */
                        {
                            bool skipped = obj_str(obj, "event") != NULL &&
                                           strcmp(obj_str(obj, "event"), "skipped_source") == 0;

                            if (skipped) {
                                const JsonValue *count = obj_get(obj, "count");
                                const char *text = count != NULL && count->type == JSON_NUMBER
                                                       ? count->u.number.bytes
                                                       : "0";

                                if (fputs("\"version\":1,\"at\":", app_out()) < 0 ||
                                    output_json_string(app_out(), obj_str(obj, "at") != NULL
                                                                      ? obj_str(obj, "at")
                                                                      : "") != 0 ||
                                    fputs(",\"event\":\"skipped_source\",\"event_type\":",
                                          app_out()) < 0 ||
                                    output_json_string(app_out(), obj_str(obj, "event_type") != NULL
                                                                      ? obj_str(obj, "event_type")
                                                                      : "") != 0 ||
                                    fputs(",\"command\":", app_out()) < 0 ||
                                    output_json_string(app_out(), obj_str(obj, "command") != NULL
                                                                      ? obj_str(obj, "command")
                                                                      : "") != 0 ||
                                    fputs(",\"origin\":", app_out()) < 0 ||
                                    output_json_string(app_out(), obj_str(obj, "origin") != NULL
                                                                      ? obj_str(obj, "origin")
                                                                      : "") != 0 ||
                                    fputs(",\"plugin\":", app_out()) < 0 ||
                                    output_json_string(app_out(), who) != 0 ||
                                    fputs(",\"action\":", app_out()) < 0 ||
                                    output_json_string(app_out(), obj_str(obj, "action") != NULL
                                                                      ? obj_str(obj, "action")
                                                                      : "") != 0 ||
                                    fprintf(app_out(), ",\"count\":%s}", text) < 0) {
                                    jsonread_free(obj);
                                    free(bytes);
                                    return -1;
                                }
                            } else if (fputs("\"version\":1,\"plugin\":", app_out()) < 0 ||
                                       output_json_string(app_out(), who) != 0 ||
                                       fputc('}', app_out()) == EOF) {
                                jsonread_free(obj);
                                free(bytes);
                                return -1;
                            }
                        }
                    }
                    (*shown)++;
                }
                (*seen)++;
            }
        }
        jsonread_free(obj);
        if (nl == NULL) {
            break;
        }
        p = nl + 1;
    }
    free(bytes);
    return 0;
}

static int scan_logs(const char *brain, const char *plugin, time_t cutoff, bool use_cutoff,
                     bool json, bool follow, size_t *seen, size_t *shown)
{
    /* seen and shown hold two counts: [0] the run records, [1] the stderr.log lines. One
       shared count lost a run written after a stderr line and printed that line again. */
    char *live = sided(brain, ".d/hooks.log");
    int slot = 0;
    int rc = 0;

    if (live == NULL) {
        return -1;
    }
    for (slot = LOG_KEEP; rc == 0 && slot >= 1; slot--) {
        char *turned = log_slot(live, slot);

        if (turned != NULL) {
            rc = scan_file(turned, plugin, cutoff, use_cutoff, json, follow, seen, shown);
            free(turned);
        }
    }
    if (rc == 0) {
        rc = scan_file(live, plugin, cutoff, use_cutoff, json, follow, seen, shown);
    }
    free(live);
    if (rc != 0) {
        return rc;
    }
    {
        char *dir = sided(brain, ".d/plugins/");
        char *folder = dir != NULL && name_ok(plugin) ? sided(dir, plugin) : NULL;
        char *errlog = folder != NULL ? sided(folder, "/stderr.log") : NULL;
        char *bytes = NULL;
        size_t len = 0;
        int err = 0;

        free(dir);
        free(folder);
        if (errlog != NULL &&
            fileio_read_regular(errlog, (size_t)LOG_MAX_BYTES, &bytes, &len, &err) == 0) {
            const char *p = bytes;

            while (p < bytes + len) {
                const char *nl = (const char *)memchr(p, '\n', (size_t)(bytes + len - p));
                size_t n = nl != NULL ? (size_t)(nl - p) : (size_t)(bytes + len - p);

                if (seen[1] >= shown[1] && json && follow) {
                    char *line = (char *)malloc(n + 1U);
                    char now[STAMP_CAP];

                    if (line == NULL) {
                        free(bytes);
                        free(errlog);
                        return -1;
                    }
                    memcpy(line, p, n);
                    line[n] = '\0';
                    now[0] = '\0';
                    (void)stamp_now(now, sizeof(now));
                    if (fputs("{\"format\":\"remember-message\",\"version\":1,\"type\":\"plugin."
                              "stderr\","
                              "\"data\":{\"plugin\":",
                              app_out()) < 0 ||
                        output_json_string(app_out(), plugin) != 0 ||
                        fputs(",\"line\":", app_out()) < 0 ||
                        output_json_string(app_out(), line) != 0 ||
                        fputs(",\"at\":", app_out()) < 0 ||
                        output_json_string(app_out(), now) != 0 || fputs("}}\n", app_out()) < 0) {
                        free(line);
                        free(bytes);
                        free(errlog);
                        return -1;
                    }
                    free(line);
                    shown[1]++;
                } else if (seen[1] >= shown[1]) {
                    shown[1]++;
                }
                seen[1]++;
                if (nl == NULL) {
                    break;
                }
                p = nl + 1;
            }
            free(bytes);
        }
        free(errlog);
    }
    return 0;
}

static int cmd_log(const Store *store, bool json, int argc, const char **argv)
{
    const char *name = NULL;
    bool follow = false;
    bool use_since = false;
    long long since_ms = 0;
    int i = 0;
    time_t cutoff = 0;
    size_t seen[2] = {0U, 0U};
    size_t shown[2] = {0U, 0U};
    int rc = 0;

    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--follow") == 0) {
            follow = true;
        } else if (strcmp(argv[i], "--since") == 0) {
            char canon[NORM_MEASURE_CANON_CAP];

            if (i + 1 >= argc ||
                !norm_duration_canonical(argv[++i], &since_ms, canon, sizeof(canon))) {
                err_msg(DIAG_USAGE, "invalid --since");
                return REMEMBER_ERR;
            }
            use_since = true;
        } else if (argv[i][0] == '-') {
            err_fmt(DIAG_USAGE, "unknown option %s", argv[i]);
            return REMEMBER_ERR;
        } else if (name != NULL) {
            err_msg(DIAG_USAGE, "plugin log takes one name");
            return REMEMBER_ERR;
        } else {
            name = argv[i];
        }
    }
    if (name == NULL) {
        err_msg(DIAG_USAGE, "plugin log needs a name");
        return REMEMBER_ERR;
    }
    if (use_since) {
        cutoff = time(NULL) - (time_t)(since_ms / 1000);
    }
    if (json && !follow && fputs("{\"entries\":[", app_out()) < 0) {
        return REMEMBER_ERR;
    }
    rc = scan_logs(store_path(store), name, cutoff, use_since, json, follow, seen, shown);
    while (rc == 0 && follow && follow_more() == 1) {
        seen[0] = 0U;
        seen[1] = 0U;
        rc = scan_logs(store_path(store), name, cutoff, use_since, json, follow, seen, shown);
    }
    if (rc == 0 && json && !follow && fputc(']', app_out()) == EOF) {
        return REMEMBER_ERR;
    }
    if (rc == 0 && json && follow) {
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
// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,readability-identifier-length,bugprone-easily-swappable-parameters,concurrency-mt-unsafe,bugprone-multi-level-implicit-pointer-conversion,readability-function-cognitive-complexity,android-cloexec-open,android-cloexec-fopen,android-cloexec-dup,android-cloexec-pipe,cert-err34-c,hicpp-signed-bitwise,misc-no-recursion,bugprone-narrowing-conversions,cppcoreguidelines-narrowing-conversions,bugprone-sizeof-expression,bugprone-implicit-widening-of-multiplication-result,bugprone-inc-dec-in-conditions,cppcoreguidelines-avoid-non-const-global-variables,readability-implicit-bool-conversion,bugprone-unchecked-string-to-number-conversion)
