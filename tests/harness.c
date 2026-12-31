#include "harness.h"

#include "plugin_trust.h"
#include "remember.h"
#include "test.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* Buffer sizes and growth caps for the subprocess capture harness. */
enum {
    CAPTURE_INITIAL_CAP = 4096, /* first pipe-read buffer; doubles thereafter */
    READ_CHUNK = 4096,          /* per-read scratch buffer */
    PATH_BUFSIZE = 4096,        /* filesystem path buffer */
    CMD_BUFSIZE = 8192,         /* sqlite3 CLI command buffer (fits the v5 rewrite) */
    LINE_BUFSIZE = 512,         /* single output line buffer */
    HOOKER_DOC_BUFSIZE = 8192,  /* the manifest harness_install_hooker writes */
    REGISTRY_INITIAL_CAP = 16,  /* temp-dir registry initial slots */
    EXIT_SIGNAL_BASE = 128,     /* shell convention: 128 + signal number */
    DECIMAL_BASE = 10           /* strtol radix */
};

/* Write-once path to the CLI binary under test, set from argv at startup. Mutable
   process-global by necessity (no const init available at that point). */
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
const char *g_remember_bin = NULL;

void cmd_result_free(CmdResult *r)
{
    if (r == NULL) {
        return;
    }
    free(r->out);
    free(r->err);
    r->out = NULL;
    r->err = NULL;
    r->exit_code = 0;
}

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} Buf;

static bool buf_append(Buf *b, const char *src, size_t n)
{
    if (b->len + n + 1U > b->cap) {
        size_t ncap = (b->cap != 0U) ? b->cap : CAPTURE_INITIAL_CAP;
        char *nd = NULL;
        while (ncap < b->len + n + 1U) {
            ncap *= 2U;
        }
        nd = (char *)realloc(b->data, ncap);
        if (nd == NULL) {
            return false;
        }
        b->data = nd;
        b->cap = ncap;
    }
    memcpy(b->data + b->len, src, n);
    b->len += n;
    return true;
}

/*
 * Drain both fds to EOF concurrently via poll(). Reading them sequentially would
 * deadlock if the child fills one pipe (e.g. a large stderr) while we block on
 * the other. Each output is heap-allocated and NUL-terminated (never NULL).
 */
static void drain_two(int fd0, int fd1, char **out0, char **out1)
{
    Buf bufs[2] = {{NULL, 0, 0}, {NULL, 0, 0}};
    int fds[2];
    int open_count = 2;

    fds[0] = fd0;
    fds[1] = fd1;

    while (open_count > 0) {
        struct pollfd pfds[2];
        int slot[2];
        int nfds = 0;
        int i = 0;

        for (i = 0; i < 2; i++) {
            if (fds[i] >= 0) {
                pfds[nfds].fd = fds[i];
                pfds[nfds].events = POLLIN;
                pfds[nfds].revents = 0;
                slot[nfds] = i;
                nfds++;
            }
        }
        if (poll(pfds, (nfds_t)nfds, -1) < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        for (i = 0; i < nfds; i++) {
            int idx = slot[i];
            char tmp[READ_CHUNK];
            ssize_t n = 0;

            /* POLLIN/POLLHUP/POLLERR are POSIX-defined signed int macros. */
            // NOLINTNEXTLINE(hicpp-signed-bitwise)
            if ((pfds[i].revents & (POLLIN | POLLHUP | POLLERR)) == 0) {
                continue;
            }
            n = read(fds[idx], tmp, sizeof(tmp));
            if (n > 0) {
                (void)buf_append(&bufs[idx], tmp, (size_t)n);
            } else if (n == 0 || errno != EINTR) {
                fds[idx] = -1;
                open_count--;
            }
        }
    }

    for (int i = 0; i < 2; i++) {
        if (bufs[i].data == NULL) {
            bufs[i].data = (char *)calloc(1U, 1U);
        } else {
            bufs[i].data[bufs[i].len] = '\0';
        }
    }
    *out0 = bufs[0].data;
    *out1 = bufs[1].data;
}

static CmdResult harness_error(const char *msg)
{
    CmdResult r;

    r.exit_code = EXIT_SPAWN_FAIL;
    r.out = strdup("");
    r.err = strdup(msg);
    return r;
}

static void close_pipe(int p[2])
{
    if (p[0] >= 0) {
        close(p[0]);
    }
    if (p[1] >= 0) {
        close(p[1]);
    }
}

/* argv: bin, --db, path, args..., NULL. Elements alias their inputs.
 * execv wants char *const[]; the process does not write through these pointers. */
static char **build_child_argv(const char *db_path, const char *const *args, size_t nargs)
{
    size_t argc = 3U + nargs;
    char **argv = (char **)calloc(argc + 1U, sizeof(*argv));
    size_t i = 0;

    if (argv == NULL) {
        return NULL;
    }
    /* NOLINTBEGIN(clang-diagnostic-cast-qual) */
    argv[0] = (char *)g_remember_bin;
    argv[1] = (char *)"--db";
    argv[2] = (char *)db_path;
    for (i = 0; i < nargs; i++) {
        argv[3U + i] = (char *)args[i];
    }
    /* NOLINTEND(clang-diagnostic-cast-qual) */
    argv[argc] = NULL;
    return argv;
}

/* The three stdio pipe pairs (each a 2-int [read,write]), grouped so the child
   setup cannot transpose them. Pointers to the caller's pipe arrays. */
typedef struct {
    int *out;
    int *err;
    int *in;
} ChildPipes;

/* Child side: redirect stdio to the pipes and exec. Never returns. */
static _Noreturn void child_run(ChildPipes pipes, const char *stdin_data, char *const argv[])
{
    if (dup2(pipes.out[1], STDOUT_FILENO) < 0 || dup2(pipes.err[1], STDERR_FILENO) < 0) {
        _exit(EXIT_SPAWN_FAIL);
    }
    close(pipes.out[0]);
    close(pipes.out[1]);
    close(pipes.err[0]);
    close(pipes.err[1]);

    if (stdin_data != NULL) {
        if (dup2(pipes.in[0], STDIN_FILENO) < 0) {
            _exit(EXIT_SPAWN_FAIL);
        }
        close(pipes.in[0]);
        close(pipes.in[1]);
    } else {
        int devnull = open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (devnull >= 0) {
            (void)dup2(devnull, STDIN_FILENO);
            close(devnull);
        }
    }
    /* Existing tests assert outbox rows are still there when the command
       returns. The product CLI detaches a dispatcher; the test CLI does not
       unless REMEMBER_TEST_DISPATCH=1. Production builds ignore the variable. */
    {
        const char *dispatch = getenv("REMEMBER_TEST_DISPATCH"); // NOLINT(concurrency-mt-unsafe)

        if (dispatch != NULL && strcmp(dispatch, "1") == 0) {
            (void)unsetenv("REMEMBER_TEST_NO_DISPATCH"); // NOLINT(concurrency-mt-unsafe)
        } else {
            (void)setenv("REMEMBER_TEST_NO_DISPATCH", "1", 1); // NOLINT(concurrency-mt-unsafe)
        }
    }
    execv(g_remember_bin, argv);
    _exit(EXIT_SPAWN_FAIL);
}

static void write_all(int fd, const char *data)
{
    size_t left = strlen(data);
    const char *p = data;

    while (left > 0) {
        ssize_t w = write(fd, p, left);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        p += (size_t)w;
        left -= (size_t)w;
    }
}

static int wait_status(pid_t pid)
{
    int status = 0;

    if (waitpid(pid, &status, 0) < 0) {
        return EXIT_SPAWN_FAIL;
    }
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    if (WIFSIGNALED(status)) {
        return EXIT_SIGNAL_BASE + WTERMSIG(status);
    }
    return EXIT_SPAWN_FAIL;
}

CmdResult run_remember(const char *db_path, const char *const *args, size_t nargs,
                       const char *stdin_data)
{
    CmdResult result = {.out = NULL, .err = NULL, .exit_code = 0};
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    int in_pipe[2] = {-1, -1};
    char **argv = NULL;
    pid_t pid = 0;

    if (g_remember_bin == NULL || db_path == NULL) {
        return harness_error("harness: missing binary or db path");
    }
    /* Every failure below goes through cleanup: a half-open pipe pair would
       otherwise leak two fds per call. */
    /* pipe2(O_CLOEXEC) is unavailable on macOS; these ends are explicitly closed in
       both parent and child before execv, so nothing leaks across the exec. */
    // NOLINTNEXTLINE(android-cloexec-pipe)
    if (pipe(out_pipe) != 0 || pipe(err_pipe) != 0) {
        result = harness_error("harness: pipe failed");
        goto cleanup;
    }
    // NOLINTNEXTLINE(android-cloexec-pipe)
    if (stdin_data != NULL && pipe(in_pipe) != 0) {
        result = harness_error("harness: stdin pipe failed");
        goto cleanup;
    }

    argv = build_child_argv(db_path, args, nargs);
    if (argv == NULL) {
        result = harness_error("harness: oom");
        goto cleanup;
    }

    pid = fork();
    if (pid < 0) {
        result = harness_error("harness: fork failed");
        free((void *)argv);
        goto cleanup;
    }
    if (pid == 0) {
        child_run((ChildPipes){.out = out_pipe, .err = err_pipe, .in = in_pipe}, stdin_data, argv);
    }

    /* parent */
    free((void *)argv);
    close(out_pipe[1]);
    out_pipe[1] = -1;
    close(err_pipe[1]);
    err_pipe[1] = -1;
    if (stdin_data != NULL) {
        close(in_pipe[0]);
        in_pipe[0] = -1;
        write_all(in_pipe[1], stdin_data);
        close(in_pipe[1]);
    }

    drain_two(out_pipe[0], err_pipe[0], &result.out, &result.err);
    close(out_pipe[0]);
    close(err_pipe[0]);
    if (result.out == NULL) {
        result.out = strdup("");
    }
    if (result.err == NULL) {
        result.err = strdup("");
    }
    result.exit_code = wait_status(pid);
    return result;

cleanup:
    close_pipe(out_pipe);
    close_pipe(err_pipe);
    close_pipe(in_pipe);
    return result;
}

/* ---- temp-dir registry: clean up every mkdtemp at process exit ----------- */

/* Process-global registry of mkdtemp dirs to remove at exit; mutable by nature
   (grows as tests create temp dirs, swept by an atexit handler). */
// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables)
static char **g_temp_dirs;
static size_t g_temp_count;
static size_t g_temp_cap;
static bool g_atexit_registered;
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

/* Depth-first: tests nest databases under the temp dir (see parent-dir tests), so a
   single-level unlink sweep would leave the whole tree behind in /tmp. Intentional
   recursion; depth is bounded by the test layout. */
// NOLINTNEXTLINE(misc-no-recursion)
void harness_remove_tree(const char *dir)
{
    DIR *d = opendir(dir);

    if (d != NULL) {
        const struct dirent *ent = NULL;
        /* readdir: single-threaded test harness; no portable reentrant variant. */
        // NOLINTNEXTLINE(concurrency-mt-unsafe)
        while ((ent = readdir(d)) != NULL) {
            char path[PATH_BUFSIZE];
            struct stat st;
            int n = 0;
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
                continue;
            }
            n = snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name);
            if (n <= 0 || (size_t)n >= sizeof(path)) {
                continue;
            }
            if (lstat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
                harness_remove_tree(path);
            } else {
                (void)unlink(path);
            }
        }
        (void)closedir(d);
    }
    (void)rmdir(dir);
}

static void cleanup_temp_dirs(void)
{
    size_t i = 0;
    for (i = 0; i < g_temp_count; i++) {
        harness_remove_tree(g_temp_dirs[i]);
        free(g_temp_dirs[i]);
    }
    free((void *)g_temp_dirs);
    g_temp_dirs = NULL;
    g_temp_count = 0;
    g_temp_cap = 0;
}

static void register_temp_dir(const char *dir)
{
    char *copy = NULL;

    if (!g_atexit_registered) {
        (void)atexit(cleanup_temp_dirs);
        g_atexit_registered = true;
    }
    if (g_temp_count == g_temp_cap) {
        size_t ncap = (g_temp_cap != 0U) ? g_temp_cap * 2U : REGISTRY_INITIAL_CAP;
        char **grown = (char **)realloc((void *)g_temp_dirs, ncap * sizeof(*grown));
        if (grown == NULL) {
            return;
        }
        g_temp_dirs = grown;
        g_temp_cap = ncap;
    }
    copy = strdup(dir);
    if (copy == NULL) {
        return;
    }
    g_temp_dirs[g_temp_count] = copy;
    g_temp_count++;
}

char *make_temp_db_path(void)
{
    char tmpl[] = "/tmp/remember-test-XXXXXX";
    const char *dir = NULL;
    char *path = NULL;
    size_t n = 0;

    dir = mkdtemp(tmpl);
    if (dir == NULL) {
        return NULL;
    }
    register_temp_dir(dir);
    n = strlen(dir) + strlen("/test.db") + 1U;
    path = (char *)malloc(n);
    if (path == NULL) {
        return NULL;
    }
    (void)snprintf(path, n, "%s/test.db", dir);
    return path;
}

/* No suite may reach this machine's own brain or home: REMEMBER_DB is cleared, and HOME and
   XDG_DATA_HOME point at a fresh temp folder, before any suite runs (a run on a box that has
   REMEMBER_DB set wrote to the shared brain). A test that needs another value sets it and
   puts this one back. */
void harness_pin_environment(void)
{
    char *db = make_temp_db_path();
    char *dir = db != NULL ? dir_of_path(db) : NULL;
    int bad = dir == NULL;

    if (!bad) {
        // NOLINTBEGIN(concurrency-mt-unsafe) single-threaded test process
        bad = unsetenv("REMEMBER_DB") != 0 || setenv("HOME", dir, 1) != 0 ||
              setenv("XDG_DATA_HOME", dir, 1) != 0;
        // NOLINTEND(concurrency-mt-unsafe)
    }
    if (bad) {
        (void)fprintf(stderr, "cannot pin the test environment\n");
        exit(2); // NOLINT(concurrency-mt-unsafe) single-threaded test process
    }
    free(dir);
    free(db);
}

void trim_trailing_newlines(char *s)
{
    size_t n = 0;
    if (s == NULL) {
        return;
    }
    n = strlen(s);
    while (n > 0 && (s[n - 1U] == '\n' || s[n - 1U] == '\r')) {
        s[n - 1U] = '\0';
        n--;
    }
}

long parse_id_stdout(const char *out)
{
    char *copy = NULL;
    char *end = NULL;
    long id = 0;

    if (out == NULL) {
        return -1;
    }
    copy = strdup(out);
    if (copy == NULL) {
        return -1;
    }
    trim_trailing_newlines(copy);
    if (copy[0] == '\0') {
        free(copy);
        return -1;
    }
    errno = 0;
    id = strtol(copy, &end, DECIMAL_BASE);
    if (errno != 0 || end == copy || (end != NULL && *end != '\0')) {
        free(copy);
        return -1;
    }
    free(copy);
    return id;
}

bool str_is_blank(const char *s)
{
    if (s == NULL) {
        return true;
    }
    while (*s != '\0') {
        if (*s != ' ' && *s != '\t' && *s != '\n' && *s != '\r') {
            return false;
        }
        s++;
    }
    return true;
}

/*
 * Append s to dst as a single-quoted shell word, escaping embedded quotes as
 * '\''. Double-quoting would be shorter but leaves $, ` and \ live, which SQL
 * predicates ('%$%', LIKE patterns) hit sooner or later.
 * Returns false if dst would overflow.
 */
static bool shell_quote_append(char *dst, size_t cap, size_t *len, const char *s)
{
    size_t i = *len;

    if (i + 1U >= cap) {
        return false;
    }
    dst[i++] = '\'';
    for (; *s != '\0'; s++) {
        if (*s == '\'') {
            if (i + 4U >= cap) {
                return false;
            }
            memcpy(dst + i, "'\\''", 4U);
            i += 4U;
            continue;
        }
        if (i + 1U >= cap) {
            return false;
        }
        dst[i++] = *s;
    }
    if (i + 1U >= cap) {
        return false;
    }
    dst[i++] = '\'';
    dst[i] = '\0';
    *len = i;
    return true;
}

/* Fail the calling test at its own line. */
static void harness_fail(HarnessSite site, const char *what)
{
    tst_assert_true(false, what, site.file, (int)site.line);
}

char *harness_sqlite_query_line_at(const char *db_path, const char *sql, HarnessSite site)
{
    char cmd[CMD_BUFSIZE];
    FILE *fp = NULL;
    char first[LINE_BUFSIZE];
    char rest[LINE_BUFSIZE];
    bool have_first = false;
    int status = 0;
    size_t len = 0;

    if (db_path == NULL || sql == NULL) {
        harness_fail(site, "sqlite3 fixture has a db path and SQL");
        return NULL;
    }
    /* Requires sqlite3 CLI on PATH (dev dependency for inspect-only tests). */
    len = (size_t)snprintf(cmd, sizeof(cmd), "sqlite3 ");
    if (!shell_quote_append(cmd, sizeof(cmd), &len, db_path) || len + 1U >= sizeof(cmd)) {
        harness_fail(site, "sqlite3 command fits CMD_BUFSIZE");
        return NULL;
    }
    cmd[len] = ' ';
    len++;
    cmd[len] = '\0';
    if (!shell_quote_append(cmd, sizeof(cmd), &len, sql)) {
        harness_fail(site, "sqlite3 command fits CMD_BUFSIZE");
        return NULL;
    }
    /* Test-only DB inspection; command is built from test-controlled paths/SQL,
       never external input. */
    /* NOLINTNEXTLINE(cert-env33-c,bugprone-command-processor) */
    fp = popen(cmd, "r");
    if (fp == NULL) {
        harness_fail(site, "sqlite3 command starts");
        return NULL;
    }
    have_first = fgets(first, sizeof(first), fp) != NULL;
    /* Read the rest too, so sqlite3 never dies of SIGPIPE on a long result. */
    while (fgets(rest, sizeof(rest), fp) != NULL) {
    }
    status = pclose(fp);
    if (status == -1 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        harness_fail(site, "sqlite3 exits 0 (on PATH, valid SQL)");
        return NULL;
    }
    if (!have_first) {
        return NULL;
    }
    trim_trailing_newlines(first);
    return strdup(first);
}

/* The v5 DDL text a fresh 0.2.0 brain carries (store_sqlite.c K_*_V5). */
static const char k_to_v5_sql[] =
    "PRAGMA foreign_keys=OFF; BEGIN;"
    "CREATE TABLE entries_v5 (\n"
    "  id INTEGER PRIMARY KEY,\n"
    "  key TEXT,\n"
    "  body TEXT NOT NULL,\n"
    "  body_hash TEXT NOT NULL,\n"
    "  source TEXT NOT NULL,\n"
    "  created_at TEXT NOT NULL,\n"
    "  updated_at TEXT NOT NULL,\n"
    "  expires_at TEXT,\n"
    "  sync_id TEXT NOT NULL,\n"
    "  deleted_at TEXT,\n"
    "  version_vector TEXT NOT NULL\n"
    ");"
    "INSERT INTO entries_v5 SELECT local_id, key, body, body_hash, created_by ->> '$.kind', "
    "created_at, updated_at, expires_at, id, deleted_at, version_vector FROM entries;"
    "CREATE TABLE entry_tags_v5 (\n"
    "  entry_id INTEGER NOT NULL REFERENCES entries(id) ON DELETE CASCADE,\n"
    "  tag_id INTEGER NOT NULL REFERENCES tags(id) ON DELETE CASCADE,\n"
    "  PRIMARY KEY (entry_id, tag_id)\n"
    ");"
    "INSERT INTO entry_tags_v5 SELECT entry_id, tag_id FROM entry_tags;"
    "CREATE TABLE entry_links_v5 (\n"
    "  from_id    INTEGER NOT NULL REFERENCES entries(id) ON DELETE CASCADE,\n"
    "  to_id      INTEGER NOT NULL REFERENCES entries(id) ON DELETE CASCADE,\n"
    "  kind       TEXT NOT NULL CHECK (kind IN ('related', 'supersedes', 'cites')),\n"
    "  created_at TEXT NOT NULL,\n"
    "  updated_at TEXT NOT NULL,\n"
    "  CHECK (from_id != to_id)\n"
    ");"
    "INSERT INTO entry_links_v5 SELECT from_id, to_id, kind, created_at, updated_at "
    "FROM entry_links WHERE deleted_at IS NULL;"
    "DROP TABLE entry_links; DROP TABLE entry_tags; DROP TABLE entries;"
    "ALTER TABLE entries_v5 RENAME TO entries;"
    "ALTER TABLE entry_tags_v5 RENAME TO entry_tags;"
    "ALTER TABLE entry_links_v5 RENAME TO entry_links;"
    "CREATE UNIQUE INDEX ux_entries_key ON entries(key) WHERE key IS NOT NULL;"
    "CREATE UNIQUE INDEX ux_entries_bodyhash ON entries(body_hash) WHERE key IS NULL;"
    "CREATE UNIQUE INDEX ux_entries_sync_id ON entries(sync_id);"
    "CREATE UNIQUE INDEX entry_links_edge\n  ON entry_links(from_id, to_id, kind);"
    "CREATE INDEX entry_links_to ON entry_links(to_id);"
    "DROP TABLE brain_meta; DROP TABLE tombstones; DROP TABLE outbox;"
    "DROP TABLE settings; DROP TABLE settings_history;"
    "CREATE TABLE bucket_prefixes (\n"
    "  prefix TEXT PRIMARY KEY,\n"
    "  added_at TEXT NOT NULL,\n"
    "  removed_at TEXT,\n"
    "  device_id TEXT NOT NULL\n"
    ");"
    "CREATE TABLE settings (\n"
    "  name TEXT PRIMARY KEY,\n"
    "  value TEXT NOT NULL,\n"
    "  updated_at TEXT NOT NULL\n"
    ");"
    "PRAGMA user_version=5; COMMIT;";

void harness_make_v5_source_at(const char *db_path, HarnessSite site)
{
    char *version = harness_sqlite_query_line_at(db_path, "PRAGMA user_version;", site);

    if (version != NULL && strcmp(version, "6") == 0) {
        free(harness_sqlite_query_line_at(db_path, k_to_v5_sql, site));
    }
    free(version);
}

char *harness_side_path(const char *db_path, const char *suffix)
{
    size_t n = 0;
    char *out = NULL;

    if (db_path == NULL || suffix == NULL) {
        abort();
    }
    n = strlen(db_path) + strlen(suffix) + 1U;
    out = (char *)malloc(n);
    if (out == NULL) {
        abort();
    }
    (void)snprintf(out, n, "%s%s", db_path, suffix);
    return out;
}

char *harness_sidecar_path(const char *db_path)
{
    return harness_side_path(db_path, ".d/device_id");
}

int harness_copy_file(const char *from, const char *to)
{
    FILE *in = NULL;
    FILE *out = NULL;
    char buf[PATH_BUFSIZE];
    size_t n = 0;
    int rc = -1;

    if (from == NULL || to == NULL) {
        return -1;
    }
    /* NOLINTNEXTLINE(android-cloexec-fopen) */
    in = fopen(from, "rb");
    /* NOLINTNEXTLINE(android-cloexec-fopen) */
    out = (in != NULL) ? fopen(to, "wb") : NULL;
    if (out == NULL) {
        goto cleanup;
    }
    /* A short read means EOF or an error; stop there rather than read again
       from a stream in that state. */
    do {
        n = fread(buf, 1, sizeof(buf), in);
        if (fwrite(buf, 1, n, out) != n) {
            goto cleanup;
        }
    } while (n == sizeof(buf));
    if (ferror(in) == 0) {
        rc = 0;
    }

cleanup:
    if (out != NULL && fclose(out) != 0) {
        rc = -1;
    }
    if (in != NULL) {
        (void)fclose(in);
    }
    return rc;
}

char *harness_hooker_manifest_path(void)
{
    const char *xdg = getenv("XDG_DATA_HOME"); // NOLINT(concurrency-mt-unsafe)
    size_t cap = (xdg != NULL ? strlen(xdg) : 0U) + sizeof("/remember/plugins/hooker/plugin.json");
    char *path = (char *)malloc(cap);

    if (xdg == NULL || path == NULL) {
        (void)fprintf(stderr, "harness: no XDG_DATA_HOME or out of memory\n");
        abort();
    }
    (void)snprintf(path, cap, "%s/remember/plugins/hooker/plugin.json", xdg);
    return path;
}

/* The yes of a host that allows whatever it is asked (plan 33): what `plugin add` records. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) -- the remember_confirm_fn signature
static bool allow_all(void *ctx, const char *kind, const char *name, const char *body)
{
    (void)ctx;
    (void)kind;
    (void)name;
    (void)body;
    return true;
}

/* Record trust for the plugin installed in this run's data dir, as `plugin add` will, so that
   `settings set plugin.<name>.enabled true` passes the guard of plan 33. */
int harness_trust_plugin(const char *name)
{
    const char *xdg = getenv("XDG_DATA_HOME"); // NOLINT(concurrency-mt-unsafe)
    size_t cap = (xdg != NULL ? strlen(xdg) : 0U) + sizeof("/remember");
    char *data = (char *)malloc(cap);
    char plugins[PATH_BUFSIZE];
    PluginTrustInstalled installed;
    RememberEnv env;
    PluginTrustStatus status = PLUGIN_TRUST_OOM;

    if (xdg == NULL || data == NULL) {
        free(data);
        return -1;
    }
    (void)snprintf(data, cap, "%s/remember", xdg);
    (void)snprintf(plugins, sizeof(plugins), "%s/plugins", data);
    memset(&env, 0, sizeof(env));
    env.confirm = allow_all;
    status = plugin_trust_load_installed(plugins, name, PLUGIN_TRUST_KIND_PLUGIN, NULL, &installed);
    if (status == PLUGIN_TRUST_OK) {
        status = plugin_trust_allow(data, &env, &installed.subject, "2026-11-22T10:00:00.000Z");
    }
    plugin_trust_installed_free(&installed);
    free(data);
    return status == PLUGIN_TRUST_OK ? 0 : -1;
}

// cppcheck-suppress staticFunction ; harness API (harness.h); called through the macro
void harness_trust_hooker_at(HarnessSite site)
{
    if (harness_trust_plugin("hooker") != 0) {
        (void)fprintf(stderr, "harness: cannot trust the hooker at %s:%ld\n", site.file, site.line);
        abort();
    }
}

void harness_install_hooker_at(const char *actions, HarnessSite site)
{
    char doc[HOOKER_DOC_BUFSIZE];
    char *path = harness_hooker_manifest_path();

    (void)snprintf(doc, sizeof(doc),
                   "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"hooker\","
                   "\"plugin_version\":\"1.0.0\",\"protocol\":1,\"actions\":[%s]}",
                   actions);
    harness_write_bytes_at(path, doc, strlen(doc), site);
    free(path);
    harness_trust_hooker_at(site);
}

char *harness_read_line(const char *path)
{
    FILE *f = NULL;
    char buf[LINE_BUFSIZE];

    if (path == NULL) {
        return NULL;
    }
    /* NOLINTNEXTLINE(android-cloexec-fopen) */
    f = fopen(path, "r");
    if (f == NULL) {
        return NULL;
    }
    if (fgets(buf, (int)sizeof(buf), f) == NULL) {
        (void)fclose(f);
        return NULL;
    }
    (void)fclose(f);
    trim_trailing_newlines(buf);
    return strdup(buf);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) path, then the bytes
void harness_write_bytes_at(const char *path, const char *bytes, size_t len, HarnessSite site)
{
    char dir[PATH_BUFSIZE];
    size_t i = 0;
    FILE *f = NULL;

    if (strlen(path) >= sizeof(dir)) {
        harness_fail(site, "fixture path too long");
        return;
    }
    (void)snprintf(dir, sizeof(dir), "%s", path);
    for (i = 1; dir[i] != '\0'; i++) {
        if (dir[i] == '/') {
            dir[i] = '\0';
            (void)mkdir(dir, DIR_PERMS);
            dir[i] = '/';
        }
    }
    /* NOLINTNEXTLINE(android-cloexec-fopen) */
    f = fopen(path, "wb");
    if (f == NULL) {
        harness_fail(site, "fixture file cannot be opened");
        return;
    }
    if (fwrite(bytes, 1U, len, f) != len) {
        harness_fail(site, "fixture file cannot be written");
    }
    if (fclose(f) != 0) {
        harness_fail(site, "fixture file cannot be closed");
    }
}

char *harness_read_file(const char *path, size_t *len)
{
    FILE *f = NULL;
    char *buf = NULL;
    size_t cap = 0U;
    size_t n = 0U;

    *len = 0U;
    /* NOLINTNEXTLINE(android-cloexec-fopen) */
    f = fopen(path, "rb");
    if (f == NULL) {
        return NULL;
    }
    for (;;) {
        size_t got = 0U;

        if (n + LINE_BUFSIZE + 1U > cap) {
            char *grown = (char *)realloc(buf, (cap * 2U) + LINE_BUFSIZE + 1U);

            if (grown == NULL) {
                free(buf);
                (void)fclose(f);
                return NULL;
            }
            buf = grown;
            cap = (cap * 2U) + LINE_BUFSIZE + 1U;
        }
        got = fread(buf + n, 1U, LINE_BUFSIZE, f);
        n += got;
        if (got < LINE_BUFSIZE) {
            break;
        }
    }
    (void)fclose(f);
    buf[n] = '\0';
    *len = n;
    return buf;
}

char *dir_of_path(const char *file_path)
{
    char *copy = NULL;
    char *slash = NULL;

    if (file_path == NULL) {
        return NULL;
    }
    copy = strdup(file_path);
    if (copy == NULL) {
        return NULL;
    }
    slash = strrchr(copy, '/');
    if (slash == NULL) {
        free(copy);
        return strdup(".");
    }
    if (slash == copy) {
        slash[1] = '\0';
        return copy;
    }
    *slash = '\0';
    return copy;
}
