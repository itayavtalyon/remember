#include "dispatch.h"

#include "appio.h"
#include "cmd_plugin.h"
#include "commands_common.h"
#include "diag.h"
#include "events.h"
#include "exit_codes.h"
#include "fileio.h"
#include "jsonread.h"
#include "outbox.h"
#include "output.h"
#include "plugin_manifest.h" // IWYU pragma: keep
#include "plugin_settings.h"
#include "plugin_trust.h"
#include "preflight.h"
#include "remember.h"
#include "remember_env.h"
#include "run_env.h"
#include "settings.h"
#include "store.h"
#include "util.h"

#include <dirent.h>
#include <errno.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#include <fcntl.h> // IWYU pragma: keep
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h> // IWYU pragma: keep
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* glibc hides timegm under _POSIX_C_SOURCE. Apple clang declares it. */
#if !defined(__APPLE__) || !defined(__clang__)
extern time_t timegm(struct tm *utc);
#endif

/* Style nits the rest of src/ suppresses at the line. */
// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,readability-identifier-length,bugprone-easily-swappable-parameters,concurrency-mt-unsafe,bugprone-multi-level-implicit-pointer-conversion,readability-function-cognitive-complexity,android-cloexec-open,android-cloexec-fopen,android-cloexec-dup,android-cloexec-pipe,cert-err34-c,bugprone-narrowing-conversions,cppcoreguidelines-narrowing-conversions,bugprone-sizeof-expression,bugprone-implicit-widening-of-multiplication-result,bugprone-inc-dec-in-conditions,cppcoreguidelines-avoid-non-const-global-variables,readability-implicit-bool-conversion,bugprone-unchecked-string-to-number-conversion,bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,readability-use-concise-preprocessor-directives,readability-math-missing-parentheses,misc-include-cleaner)

/* A forked child that execs or _exit drops its counters. Write them to a
   pid-specific file beside LLVM_PROFILE_FILE so the coverage merge can read
   them. The profile symbols exist only in a coverage build. A normal link,
   including macOS, must not reference them. */
#ifdef REMEMBER_COVERAGE
#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wreserved-identifier"
#endif
extern void __llvm_profile_set_filename(const char *name);
extern int __llvm_profile_write_file(void);
#ifdef __clang__
#pragma clang diagnostic pop
#endif

static void flush_child_profile(void)
{
    const char *tmpl = NULL;
    char name[1024];
    char *mark = NULL;

    tmpl = getenv("LLVM_PROFILE_FILE"); // NOLINT(concurrency-mt-unsafe)
    if (tmpl == NULL || snprintf(name, sizeof(name), "%s", tmpl) >= (int)sizeof(name)) {
        return;
    }
    mark = strstr(name, "%p");
    if (mark != NULL) {
        char rest[1024];
        int nw = snprintf(rest, sizeof(rest), "%d%s", (int)getpid(), mark + 2);

        if (nw < 0 || (size_t)(mark - name) + (size_t)nw >= sizeof(name)) {
            return;
        }
        memcpy(mark, rest, (size_t)nw + 1U);
    }
    __llvm_profile_set_filename(name);
    (void)__llvm_profile_write_file();
}
#else
static void flush_child_profile(void) {}
#endif

#ifdef REMEMBER_TEST_CLI
static void test_host_dispatch(void *ctx, const char *brain_path)
{
    (void)ctx;
    (void)brain_path;
}

static bool env_flag(const char *key)
{
    const char *value = getenv(key); // NOLINT(concurrency-mt-unsafe)

    return value != NULL && strcmp(value, "1") == 0;
}
#endif

enum {
    STDERR_CAP = 1048576,
    KILL_GRACE_S = 5,
    LOG_OLD_S = 7 * 86400,
    DAY_S = 86400,
    LANE_MAX = 4,
    STAMP_CAP = 32,
    ID_CAP = 48,
    KEY_CAP = 256,
    POLL_SLICE_MS = 200,
    SLEEP_SLICE_S = 15,     /* a waiting dispatcher looks for new rows this often */
    ERR_CHUNK = 3000,       /* one read of the child's stderr */
    ERR_TAIL_MAX = 1048576, /* read after the child ended: a grandchild may hold the pipe open */
    CHECKED_MAX = 32,       /* entries whose trust check one pass remembers */
    SAVE_TRIES = 6,         /* a second apart, each with the busy timeout */
    USER_FDS = 3            /* the first descriptor after stderr */
};

typedef struct {
    long long backoff_s;
    OutboxState state;
    bool has_retry;
    char pad_head_[3];
    char entry[EVENT_HOOK_CAP];
    char retry[STAMP_CAP];
    char pad_tail_[7];
} Recip;

typedef struct {
    char *chain_json;
    long long chain_len;
    long long depth;
    char origin[8];
    char event_id[ID_CAP];
    char event_type[32];
    char memory_id[ID_CAP];
    char key[KEY_CAP];
    char hook[EVENT_HOOK_CAP];
    char run_id[ID_CAP];
    bool has_key;
    char pad_[6];
} Payload;

typedef struct {
    long long waited_s;
    long long chain_len;
    long long age_days;
    int handle;
    bool busy;
    bool reset_chain;
    char pad_[2];
    char event_id[ID_CAP];
    char entry[EVENT_HOOK_CAP];
    char tail_[7];
} Lane;

// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables) per-thread dispatch state
static _Thread_local bool g_cli = false;
static _Thread_local const char *g_argv0 = NULL;
static _Thread_local DispatchStartFn g_start = NULL;
static _Thread_local DispatchPollFn g_poll = NULL;
static _Thread_local void *g_spawn_ctx = NULL;
static _Thread_local long long (*g_now)(void *) = NULL;
static _Thread_local void (*g_sleep)(void *, long long) = NULL;
static _Thread_local void *g_clock_ctx = NULL;
static _Thread_local int (*g_kill)(pid_t, int) = NULL;
static _Thread_local int g_abandon_after = 0;
static _Thread_local int g_started = 0;
static _Thread_local bool g_detach_fails = false;
static _Thread_local bool g_exe_lookup_fails = false;
static _Thread_local bool g_brain_gone = false;
static _Thread_local size_t g_forks = 0;
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

static const JsonValue *member(const JsonValue *obj, const char *key)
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

static const char *str_member(const JsonValue *obj, const char *key)
{
    const JsonValue *value = member(obj, key);

    if (value == NULL || value->type != JSON_STRING) {
        return NULL;
    }
    return value->u.string.bytes;
}

static void copy_str(char *out, size_t cap, const char *src)
{
    if (out == NULL || cap == 0U) {
        return;
    }
    if (src == NULL) {
        out[0] = '\0';
        return;
    }
    (void)snprintf(out, cap, "%s", src);
}

static long long now_s(void)
{
    if (g_now != NULL) {
        return g_now(g_clock_ctx);
    }
    return (long long)time(NULL);
}

static void sleep_until(long long when)
{
    long long left = 0;

    if (g_sleep != NULL) {
        g_sleep(g_clock_ctx, when);
        return;
    }
    left = when - now_s();
    if (left > 0) {
        (void)sleep((unsigned)left);
    }
}

static int send_signal(pid_t pid, int sig)
{
    if (g_kill != NULL) {
        return g_kill(pid, sig);
    }
    return kill(pid, sig);
}

static void format_stamp(long long unix_s, char *out, size_t cap)
{
    time_t t = (time_t)unix_s;
    struct tm tm;

    if (out == NULL || cap == 0U) {
        return;
    }
    out[0] = '\0';
    if (gmtime_r(&t, &tm) == NULL) {
        return;
    }
    if (snprintf(out, cap, "%04d-%02d-%02dT%02d:%02d:%02d.000Z", tm.tm_year + 1900, tm.tm_mon + 1,
                 tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec) >= (int)cap) {
        out[0] = '\0';
    }
}

#ifdef REMEMBER_TEST_HOOKS
void dispatch_test_format_stamp(long long unix_s, char *out, size_t cap)
{
    format_stamp(unix_s, out, cap);
}
#endif

static long long stamp_unix(const char *text)
{
    int y = 0;
    int mo = 0;
    int d = 0;
    int h = 0;
    int mi = 0;
    int s = 0;
    struct tm tm;

    if (text == NULL || sscanf(text, "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &s) != 6) {
        return 0;
    }
    memset(&tm, 0, sizeof(tm));
    tm.tm_year = y - 1900;
    tm.tm_mon = mo - 1;
    tm.tm_mday = d;
    tm.tm_hour = h;
    tm.tm_min = mi;
    tm.tm_sec = s;
    return (long long)timegm(&tm);
}

static long long mono_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (long long)ts.tv_sec * 1000 + (long long)ts.tv_nsec / 1000000;
}

void dispatch_set_cli(bool enabled)
{
    g_cli = enabled;
}

void dispatch_set_argv0(const char *argv0)
{
    g_argv0 = argv0;
}

void dispatch_set_spawn(DispatchStartFn start, DispatchPollFn poll, void *ctx)
{
    g_start = start;
    g_poll = poll;
    g_spawn_ctx = ctx;
}

void dispatch_set_clock(long long (*now_fn)(void *ctx),
                        void (*sleep_fn)(void *ctx, long long unix_s), void *ctx)
{
    g_now = now_fn;
    g_sleep = sleep_fn;
    g_clock_ctx = ctx;
}

void dispatch_set_kill(int (*fn)(pid_t pid, int sig))
{
    g_kill = fn;
}

void dispatch_set_abandon_after(int n)
{
    g_abandon_after = n;
    g_started = 0;
}

void dispatch_set_detach_fails(bool fail)
{
    g_detach_fails = fail;
}

void dispatch_set_exe_lookup_fails(bool fail)
{
    g_exe_lookup_fails = fail;
}

size_t dispatch_real_forks(void)
{
    return g_forks;
}

void dispatch_reset_forks(void)
{
    g_forks = 0;
}

static int mkdir_p(const char *path)
{
    char buf[REMEMBER_PATH_MAX];
    size_t i = 0;
    size_t n = 0;

    if (path == NULL || snprintf(buf, sizeof(buf), "%s", path) >= (int)sizeof(buf)) {
        return -1;
    }
    n = strlen(buf);
    for (i = 1; i < n; i++) {
        if (buf[i] != '/') {
            continue;
        }
        buf[i] = '\0';
        if (mkdir(buf, 0700) != 0 && errno != EEXIST) {
            return -1;
        }
        buf[i] = '/';
    }
    if (mkdir(buf, 0700) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}

/* Takes <brain><tail>. 0 and *fd, -1 on I/O, -2 when timeout_ms passes with it held. */
static int side_lock(const char *brain_path, const char *tail, int timeout_ms, int *fd)
{
    char path[REMEMBER_PATH_MAX];
    char parents[REMEMBER_PATH_MAX];
    int got = 0;

    if (fd == NULL || brain_path == NULL) {
        return -1;
    }
    *fd = -1;
    if (snprintf(path, sizeof(path), "%s%s", brain_path, tail) >= (int)sizeof(path)) {
        return -1;
    }
    (void)snprintf(parents, sizeof(parents), "%s", path);
    if (fileio_mkdir_parents(parents, NULL) != 0) {
        return -1;
    }
    got = fileio_lock_open(path, timeout_ms);
    if (got < 0) {
        return got == FILEIO_LOCK_BUSY ? -2 : -1;
    }
    *fd = got;
    return 0;
}

// cppcheck-suppress staticFunction
int dispatch_lock(const char *brain_path, int timeout_ms, int *fd)
{
    return side_lock(brain_path, ".d/outbox.lock", timeout_ms, fd);
}

// cppcheck-suppress staticFunction
void dispatch_unlock(int fd)
{
    if (fd >= 0) {
        (void)close(fd);
    }
}

/* Writes what the child's stdin pipe takes now (the pipe is non-blocking, so a child that does
   not read cannot hold the dispatcher past the run's timeout). Closes the pipe when everything
   is written, or when the write fails for good (EPIPE: the child is gone or closed stdin); the
   run goes on and its exit code decides. */
static void feed_stdin(int *fd, const char **at, size_t *left)
{
    ssize_t n = *left > 0U ? write(*fd, *at, *left) : 0;

    if (n > 0) {
        *at += (size_t)n;
        *left -= (size_t)n;
    }
    if (*left == 0U || (n < 0 && errno != EAGAIN && errno != EINTR)) {
        (void)close(*fd);
        *fd = -1;
    }
}

__attribute__((noinline)) static int capped_write(FILE *out, size_t *wrote, const char *buf,
                                                  size_t n)
{
    size_t take = n;

    if (out == NULL || *wrote >= (size_t)STDERR_CAP) {
        return 0;
    }
    if (*wrote + take > (size_t)STDERR_CAP) {
        take = (size_t)STDERR_CAP - *wrote;
    }
    if (take > 0U && fwrite(buf, 1U, take, out) != take) {
        return -1;
    }
    *wrote += take;
    return 0;
}

/* Every descriptor after stderr closes at the exec, so a file, a socket or a lock that the
   caller holds does not stay open in the dispatcher or in a plugin. Runs in a forked child of the
   single-threaded CLI. A folder that cannot be listed leaves them as they are. */
static void close_user_fds_on_exec(void)
{
    DIR *dp = opendir("/dev/fd");
    const struct dirent *ent = NULL;

    if (dp == NULL) {
        return;
    }
    while ((ent = readdir(dp)) != NULL) {
        char *end = NULL;
        long fd = strtol(ent->d_name, &end, 10);

        if (end != ent->d_name && *end == '\0' && fd >= (long)USER_FDS && fd <= (long)INT_MAX) {
            (void)fcntl((int)fd, F_SETFD, FD_CLOEXEC);
        }
    }
    (void)closedir(dp);
}

static _Noreturn void child_exec(const DispatchJob *job, int in_read, int err_write)
{
    int devnull = open("/dev/null", O_WRONLY | O_CLOEXEC);
    char *empty_env[] = {NULL};

    if (job->cwd != NULL && job->cwd[0] != '\0' && chdir(job->cwd) != 0) {
        _exit(127);
    }
    if (setpgid(0, 0) != 0) {
        _exit(127);
    }
    if (dup2(in_read, STDIN_FILENO) < 0) {
        _exit(127);
    }
    if (devnull >= 0) {
        (void)dup2(devnull, STDOUT_FILENO);
    }
    if (dup2(err_write, STDERR_FILENO) < 0) {
        _exit(127);
    }
    (void)close(in_read);
    (void)close(err_write);
    if (devnull >= 0) {
        (void)close(devnull);
    }
    close_user_fds_on_exec();
    (void)signal(SIGCHLD, SIG_DFL);
    flush_child_profile();
    execve(job->argv[0], job->argv, job->envp != NULL ? job->envp : empty_env);
    flush_child_profile();
    _exit(127);
}

/* One read of the child's stderr into the log. *fd becomes -1 at the end of the stream: a child
   that closed stderr would otherwise wake every poll. Bytes read, or 0. */
static size_t take_stderr(int *fd, FILE *out, size_t *wrote)
{
    char buf[ERR_CHUNK];
    ssize_t n = read(*fd, buf, sizeof(buf));

    if (n > 0) {
        (void)capped_write(out, wrote, buf, (size_t)n);
        return (size_t)n;
    }
    if (n == 0 || (errno != EAGAIN && errno != EINTR)) {
        (void)close(*fd);
        *fd = -1;
    }
    return 0;
}

static void note_status(DispatchJob *job, int status, bool timed_out)
{
    job->timed_out = timed_out;
    job->done = true;
    if (timed_out) {
        job->exit_code = 1;
        job->signal_no = SIGKILL;
        return;
    }
    /* A signalled child is not a normal exit. Both sides of each ternary run
       across the suite; a signalled child takes the other side. */
    job->exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
    job->signal_no = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
}

// cppcheck-suppress staticFunction
int dispatch_execute(DispatchJob *job)
{
    int in_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    pid_t pid = 0;
    FILE *err = NULL;
    size_t wrote = 0;
    long long deadline = 0;
    bool timed_out = false;
    int status = 0;
    bool reaped = false;
    int in_fd = -1;
    const char *in_at = NULL;
    size_t in_left = 0;
    void (*saved_pipe)(int) = NULL;
    void (*saved_child)(int) = NULL;

    if (job == NULL || job->argv == NULL || job->argv[0] == NULL) {
        return -1;
    }
    job->exit_code = 1;
    job->timed_out = false;
    job->done = false;
    job->signal_no = 0;
#ifdef REMEMBER_TEST_CLI
    if (env_flag("REMEMBER_TEST_PIPE_FAIL") || pipe(in_pipe) != 0 || pipe(err_pipe) != 0) {
#else
    if (pipe(in_pipe) != 0 || pipe(err_pipe) != 0) {
#endif
        dispatch_unlock(in_pipe[0]);
        dispatch_unlock(in_pipe[1]);
        dispatch_unlock(err_pipe[0]);
        dispatch_unlock(err_pipe[1]);
        return -1;
    }
    if (job->stderr_path != NULL) {
        int fd = open(job->stderr_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);

        if (fd >= 0) {
            err = fdopen(fd, "w");
            if (err == NULL) {
                (void)close(fd);
            }
        }
    }
    /* A caller that ignores SIGCHLD passes that on: the kernel then reaps the child, waitpid
       never answers, and a run that ended well would count as timed out. */
    saved_child = signal(SIGCHLD, SIG_DFL);
#ifdef REMEMBER_TEST_CLI
    pid = env_flag("REMEMBER_TEST_EXEC_FORK_FAIL") ? (pid_t)-1 : fork();
#else
    pid = fork();
#endif
    g_forks++;
    if (pid < 0) {
        (void)signal(SIGCHLD, saved_child != SIG_ERR ? saved_child : SIG_DFL);
        if (err != NULL) {
            (void)fclose(err);
        }
        dispatch_unlock(in_pipe[0]);
        dispatch_unlock(in_pipe[1]);
        dispatch_unlock(err_pipe[0]);
        dispatch_unlock(err_pipe[1]);
        return -1;
    }
    if (pid == 0) {
        (void)close(in_pipe[1]);
        (void)close(err_pipe[0]);
        child_exec(job, in_pipe[0], err_pipe[1]);
    }
    (void)setpgid(pid, pid);
    (void)close(in_pipe[0]);
    (void)close(err_pipe[1]);
    /* stdin is fed inside the timed loop, never by a blocking write: a child that does not read
       it (and a payload past the pipe buffer) must not hold the dispatcher past the timeout. A
       child that exits without reading ends the write with EPIPE, so SIGPIPE is ignored here
       until the run ends; the child was forked first and keeps its own SIGPIPE. */
    saved_pipe = signal(SIGPIPE, SIG_IGN);
    in_fd = in_pipe[1];
    in_at = job->stdin_text != NULL ? job->stdin_text : "";
    in_left = strlen(in_at);
    /* A fresh pipe has no other status flags to keep. */
    (void)fcntl(in_fd, F_SETFL, O_NONBLOCK);
    (void)fcntl(err_pipe[0], F_SETFL, O_NONBLOCK);
    feed_stdin(&in_fd, &in_at, &in_left);
    deadline = mono_ms() + (job->timeout_ms > 0 ? job->timeout_ms : 60000);
    while (!reaped && !timed_out) {
        struct pollfd pfd[2] = {{.fd = err_pipe[0], .events = POLLIN},
                                {.fd = in_fd, .events = POLLOUT}};
        long long left = deadline - mono_ms();
        int slice = left > (long long)POLL_SLICE_MS ? POLL_SLICE_MS : (int)left;
        int pr = 0;

        if (left <= 0) {
            timed_out = true;
            break;
        }
        pr = poll(pfd, 2U, slice);
        if (in_fd >= 0 && pfd[1].revents != 0) {
            feed_stdin(&in_fd, &in_at, &in_left);
        }
        if (pr > 0 && err_pipe[0] >= 0 && pfd[0].revents != 0) {
            (void)take_stderr(&err_pipe[0], err, &wrote);
        }
        if (waitpid(pid, &status, WNOHANG) == pid) {
            reaped = true;
        }
    }
    if (!reaped) {
        (void)send_signal(-pid, SIGTERM);
        sleep_until(now_s() + (long long)KILL_GRACE_S);
        (void)send_signal(-pid, SIGKILL);
        (void)waitpid(pid, &status, 0);
        timed_out = true;
    }
    /* What the child wrote just before it ended is still in the pipe. */
    {
        size_t tail = 0;
        size_t got = 1U;

        while (err_pipe[0] >= 0 && got > 0U && tail < (size_t)ERR_TAIL_MAX) {
            got = take_stderr(&err_pipe[0], err, &wrote);
            tail += got;
        }
    }
    if (in_fd >= 0) {
        (void)close(in_fd);
    }
    (void)signal(SIGPIPE, saved_pipe != SIG_ERR ? saved_pipe : SIG_DFL);
    (void)signal(SIGCHLD, saved_child != SIG_ERR ? saved_child : SIG_DFL);
    dispatch_unlock(err_pipe[0]);
    if (err != NULL) {
        (void)fclose(err);
    }
    note_status(job, status, timed_out);
    return 0;
}

#ifdef REMEMBER_TEST_CLI
/* The coverage CLI pretends a run is still going, so the lane cap and the
   same-entry hold run in this process. It goes through g_start so that return
   is executed by the remember binary the coverage gate counts. */
static int hold_start(DispatchJob *job, int *handle, void *ctx)
{
    (void)ctx;
    job->done = false;
    job->exit_code = 0;
    job->timed_out = false;
    *handle = 1;
    return 0;
}
#endif

static int start_job(DispatchJob *job, int *handle)
{
#ifdef REMEMBER_TEST_CLI
    if (g_start == NULL && env_flag("REMEMBER_TEST_HOLD_RUN")) {
        g_start = hold_start;
    }
#endif
    if (g_start != NULL) {
        return g_start(job, handle, g_spawn_ctx);
    }
    if (dispatch_execute(job) != 0) {
        return -1;
    }
    job->done = true;
    return 0;
}

static int poll_job(int handle, DispatchJob *job)
{
    if (g_poll != NULL) {
        return g_poll(handle, job, g_spawn_ctx);
    }
    return 1;
}

static bool split_entry(const char *entry, char *plugin, size_t plugin_cap, char *action,
                        size_t action_cap)
{
    const char *name = NULL;
    const char *slash = NULL;

    if (entry == NULL || strncmp(entry, "plugin/", 7) != 0) {
        return false;
    }
    name = entry + 7;
    slash = strchr(name, '/');
    if (slash == NULL || slash == name || slash[1] == '\0') {
        return false;
    }
    if ((size_t)(slash - name) >= plugin_cap || strlen(slash + 1) >= action_cap) {
        return false;
    }
    memcpy(plugin, name, (size_t)(slash - name));
    plugin[slash - name] = '\0';
    (void)snprintf(action, action_cap, "%s", slash + 1);
    return true;
}

static OutboxState state_of(const char *text)
{
    if (text != NULL && strcmp(text, "done") == 0) {
        return OUTBOX_DONE;
    }
    if (text != NULL && strcmp(text, "failed") == 0) {
        return OUTBOX_FAILED;
    }
    if (text != NULL && strcmp(text, "halted") == 0) {
        return OUTBOX_HALTED;
    }
    return OUTBOX_PENDING;
}

static const char *state_name(OutboxState state)
{
    if (state == OUTBOX_DONE) {
        return "done";
    }
    if (state == OUTBOX_FAILED) {
        return "failed";
    }
    if (state == OUTBOX_HALTED) {
        return "halted";
    }
    return "pending";
}

static int parse_recipients(const char *json, Recip **out, size_t *n)
{
    JsonValue *root = NULL;
    Recip *rows = NULL;
    size_t i = 0;

    *out = NULL;
    *n = 0;
    if (json == NULL || jsonread_parse(json, strlen(json), &root) != JSONREAD_OK ||
        root->type != JSON_ARRAY) {
        jsonread_free(root);
        return -1;
    }
    rows = (Recip *)calloc(root->u.array.n > 0U ? root->u.array.n : 1U, sizeof(*rows));
    if (rows == NULL) {
        jsonread_free(root); // coverage: ignore - OOM
        return -1;
    }
    for (i = 0; i < root->u.array.n; i++) {
        const JsonValue *row = root->u.array.items[i];
        const JsonValue *backoff = member(row, "backoff_s");
        const char *retry = str_member(row, "next_retry_at");

        copy_str(rows[i].entry, sizeof(rows[i].entry), str_member(row, "entry"));
        rows[i].state = state_of(str_member(row, "state"));
        if (backoff != NULL && backoff->type == JSON_NUMBER) {
            rows[i].backoff_s = atoll(backoff->u.number.bytes);
        }
        if (retry != NULL && retry[0] != '\0') {
            rows[i].has_retry = true;
            copy_str(rows[i].retry, sizeof(rows[i].retry), retry);
        }
    }
    *n = root->u.array.n;
    *out = rows;
    jsonread_free(root);
    return 0;
}

static char *recipients_json(const Recip *rows, size_t n)
{
    char *buf = NULL;
    size_t len = 0;
    FILE *fp = open_memstream(&buf, &len);
    size_t i = 0;
    int rc = 0;

    if (fp == NULL) {
        return NULL;
    }
    if (fputc('[', fp) == EOF) {
        rc = -1; // coverage: ignore - open_memstream write failure
    }
    for (i = 0; rc == 0 && i < n; i++) {
        if (i > 0U && fputc(',', fp) == EOF) {
            rc = -1; // coverage: ignore - open_memstream write failure
            break;
        }
        if (fputs("{\"entry\":", fp) < 0 || output_json_string(fp, rows[i].entry) != 0 ||
            fprintf(fp, ",\"state\":\"%s\",\"backoff_s\":%lld", state_name(rows[i].state),
                    rows[i].backoff_s) < 0) {
            rc = -1; // coverage: ignore - open_memstream write failure
            break;
        }
        if (rows[i].has_retry &&
            (fputs(",\"next_retry_at\":", fp) < 0 || output_json_string(fp, rows[i].retry) != 0)) {
            rc = -1; // coverage: ignore - open_memstream write failure
            break;
        }
        if (fputc('}', fp) == EOF) {
            rc = -1; // coverage: ignore - open_memstream write failure
        }
    }
    if (rc == 0 && fputc(']', fp) == EOF) {
        rc = -1; // coverage: ignore - open_memstream write failure
    }
    if (fclose(fp) != 0 || rc != 0) {
        free(buf);
        return NULL;
    }
    return buf;
}

static void payload_clear(Payload *facts)
{
    memset(facts, 0, sizeof(*facts));
    facts->chain_json = NULL;
}

static void payload_free(Payload *facts)
{
    char *chain = NULL;

    if (facts == NULL) {
        return;
    }
    // NOLINTNEXTLINE(clang-analyzer-core.uninitialized.Assign,clang-analyzer-core.CallAndMessage)
    chain = facts->chain_json;
    facts->chain_json = NULL;
    free(chain);
}

static int parse_payload(const char *json, Payload *facts)
{
    JsonValue *root = NULL;
    const JsonValue *cause = NULL;
    const JsonValue *memory = NULL;
    const JsonValue *chain = NULL;
    const char *key = NULL;

    payload_clear(facts);
    copy_str(facts->origin, sizeof(facts->origin), "local");
    if (json == NULL || jsonread_parse(json, strlen(json), &root) != JSONREAD_OK ||
        root->type != JSON_OBJECT) {
        jsonread_free(root);
        return -1;
    }
    copy_str(facts->event_id, sizeof(facts->event_id), str_member(root, "event_id"));
    copy_str(facts->event_type, sizeof(facts->event_type), str_member(root, "event_type"));
    cause = member(root, "cause");
    memory = member(root, "memory");
    if (cause != NULL) {
        const char *origin = str_member(cause, "origin");
        const char *hook = str_member(cause, "hook");
        const char *run = str_member(cause, "run_id");
        const JsonValue *depth = member(cause, "depth");

        if (origin != NULL) {
            copy_str(facts->origin, sizeof(facts->origin), origin);
        }
        if (hook != NULL) {
            copy_str(facts->hook, sizeof(facts->hook), hook);
        }
        if (run != NULL) {
            copy_str(facts->run_id, sizeof(facts->run_id), run);
        }
        if (depth != NULL && depth->type == JSON_NUMBER) {
            facts->depth = atoll(depth->u.number.bytes);
        }
        chain = member(cause, "chain");
        if (chain != NULL && chain->type == JSON_ARRAY) {
            facts->chain_len = (long long)chain->u.array.n;
            facts->chain_json = (char *)malloc(chain->src_len + 1U);
            if (facts->chain_json == NULL) {
                jsonread_free(root); // coverage: ignore - OOM
                return -1;
            }
            memcpy(facts->chain_json, json + chain->src_at, chain->src_len);
            facts->chain_json[chain->src_len] = '\0';
        }
    }
    if (memory != NULL) {
        copy_str(facts->memory_id, sizeof(facts->memory_id), str_member(memory, "id"));
        key = str_member(memory, "key");
        if (key != NULL && key[0] != '\0' && strlen(key) < sizeof(facts->key)) {
            facts->has_key = true;
            copy_str(facts->key, sizeof(facts->key), key);
        }
    }
    jsonread_free(root);
    return 0;
}

static int origin_rank(const char *origin)
{
    if (origin != NULL && strcmp(origin, "sync") == 0) {
        return 1;
    }
    if (origin != NULL && strcmp(origin, "import") == 0) {
        return 2;
    }
    return 0;
}

static void log_line(const char *brain, const char *plugin, const char *action, const char *event,
                     const char *result, const char *run_id, const char *hook, const char *event_id,
                     const char *memory_id, int exit_code, long long depth)
{
    char at[STAMP_CAP];
    char *line = NULL;
    size_t len = 0;
    FILE *fp = NULL;

    format_stamp(now_s(), at, sizeof(at));
    fp = open_memstream(&line, &len);
    if (fp == NULL) {
        return;
    }
    if (fputs("{\"version\":1,\"at\":", fp) < 0 || output_json_string(fp, at) != 0 ||
        fputs(",\"event\":", fp) < 0 || output_json_string(fp, event != NULL ? event : "") != 0 ||
        fputs(",\"plugin\":", fp) < 0 ||
        output_json_string(fp, plugin != NULL ? plugin : "") != 0 ||
        fputs(",\"action\":", fp) < 0 ||
        output_json_string(fp, action != NULL ? action : "") != 0 ||
        fputs(",\"result\":", fp) < 0 ||
        output_json_string(fp, result != NULL ? result : "") != 0 ||
        fputs(",\"run_id\":", fp) < 0 ||
        output_json_string(fp, run_id != NULL ? run_id : "") != 0 || fputs(",\"hook\":", fp) < 0 ||
        output_json_string(fp, hook != NULL ? hook : "") != 0 || fputs(",\"event_id\":", fp) < 0 ||
        output_json_string(fp, event_id != NULL ? event_id : "") != 0 ||
        fputs(",\"request_id\":", fp) < 0 ||
        output_json_string(fp, run_id != NULL ? run_id : "") != 0 ||
        fputs(",\"event_type\":", fp) < 0 ||
        output_json_string(fp, event != NULL ? event : "") != 0 ||
        fputs(",\"memory_id\":", fp) < 0 ||
        output_json_string(fp, memory_id != NULL ? memory_id : "") != 0 ||
        fputs(",\"started_at\":", fp) < 0 || output_json_string(fp, at) != 0 ||
        fputs(",\"ended_at\":", fp) < 0 || output_json_string(fp, at) != 0 ||
        fprintf(fp,
                ",\"duration_ms\":0,\"exit_code\":%d,\"signal\":null,\"depth\":%lld,"
                "\"test\":false,\"truncated_payload\":false,\"output\":null,\"message\":null}",
                exit_code, depth) < 0 ||
        fclose(fp) != 0) {
        free(line);
        return;
    }
    (void)plugin_hooks_log_append(brain, line);
    free(line);
}

static void sweep_old_logs(const char *brain)
{
    char dir[REMEMBER_PATH_MAX];
    int dfd = -1;
    DIR *dp = NULL;
    const struct dirent *ent = NULL;
    long long now = now_s();

    if (snprintf(dir, sizeof(dir), "%s.d/out", brain) >= (int)sizeof(dir)) {
        return;
    }
    dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) {
        return;
    }
    dp = fdopendir(dfd);
    if (dp == NULL) {
        (void)close(dfd);
        return;
    }
    while ((ent = readdir(dp)) != NULL) {
        struct stat st;
        size_t n = strlen(ent->d_name);
        int logfd = -1;

        if (n < 4U || strcmp(ent->d_name + n - 4U, ".log") != 0) {
            continue;
        }
        /* Check the open descriptor, then unlink by name in this directory. */
        logfd = openat(dfd, ent->d_name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (logfd < 0) {
            continue;
        }
        if (fstat(logfd, &st) != 0 || !S_ISREG(st.st_mode)) {
            (void)close(logfd);
            continue;
        }
        (void)close(logfd);
        if (now > (long long)st.st_mtime && now - (long long)st.st_mtime > (long long)LOG_OLD_S) {
            (void)unlinkat(dfd, ent->d_name, 0);
        }
    }
    (void)closedir(dp);
}

static bool retry_future(const Recip *recip, long long now, long long *earliest)
{
    long long at = 0;

    if (!recip->has_retry) {
        return false;
    }
    at = stamp_unix(recip->retry);
    if (at <= now) {
        return false;
    }
    if (*earliest == 0 || at < *earliest) {
        *earliest = at;
    }
    return true;
}

static void apply_step(Recip *recip, const OutboxStep *step, long long now)
{
    recip->state = step->state;
    if (step->retry_at == OUTBOX_RETRY_CLEAR) {
        recip->has_retry = false;
        recip->retry[0] = '\0';
        recip->backoff_s = 0;
        return;
    }
    if (step->retry_at == OUTBOX_RETRY_AFTER_BACKOFF) {
        recip->backoff_s = step->backoff_s;
        recip->has_retry = true;
        format_stamp(now + step->backoff_s, recip->retry, sizeof(recip->retry));
    }
    /* OUTBOX_RETRY_KEEP leaves the row's backoff and retry time alone. */
}

static int save_recipients(Store *store, StoreOutboxRow *row, const Recip *rows, size_t n,
                           bool drop, bool stale, const char *brain, const Payload *facts)
{
    char *json = NULL;
    size_t i = 0;
    bool all_done = n > 0U;

    for (i = 0; i < n; i++) {
        if (rows[i].state != OUTBOX_DONE) {
            all_done = false;
        }
    }
    if (drop || all_done) {
        if (stale) {
            log_line(brain, "", "", facts->event_type, "dropped_stale", "", "", facts->event_id,
                     facts->memory_id, 0, facts->depth);
            (void)plugin_loop_halt_clear_event(brain, facts->event_id);
        }
        return store_outbox_delete(store, row->event_id) == STORE_OK ? 0 : -1;
    }
    json = recipients_json(rows, n);
    if (json == NULL) {
        return -1;
    }
    if (store_outbox_set_recipients(store, row->event_id, json) != STORE_OK) {
        free(json);
        return -1;
    }
    free(row->recipients);
    row->recipients = json;
    return 0;
}

/* The result of a run that has ended. Another program may hold the brain for longer than the busy
   timeout, and a result that is lost runs the plugin a second time: try for a while. */
static int save_result(Store *store, StoreOutboxRow *row, const Recip *rows, size_t n, bool drop,
                       const char *brain, const Payload *facts)
{
    int tries = 0;
    int rc = save_recipients(store, row, rows, n, drop, drop, brain, facts);

    for (tries = 1; rc != 0 && tries < SAVE_TRIES; tries++) {
        sleep_until(now_s() + 1);
        rc = save_recipients(store, row, rows, n, drop, false, brain, facts);
    }
    return rc;
}

static void free_argv(char **argv);

/* The pre-flight refused this recipient (H-6.2): C-17 for a trust failure, C-20 for a
   missing or non-executable command, and a failed line in the hooks log. */
static void warn_refused(const PreflightPlugin *loaded, const char *plugin, const char *command,
                         PreflightStatus st)
{
    if (st == PREFLIGHT_UNTRUSTED) {
        (void)diag_plugin_untrusted_warning(plugin);
    } else {
        (void)diag_plugin_preflight_failed(loaded->word, plugin,
                                           command[0] != '\0' ? command : loaded->folder,
                                           st == PREFLIGHT_MISSING);
    }
}

static void preflight_refused(const char *brain, const PreflightPlugin *loaded, const char *plugin,
                              const char *action, const char *command, PreflightStatus st,
                              const Recip *recip, const Payload *facts)
{
    warn_refused(loaded, plugin, command, st);
    if (st == PREFLIGHT_UNTRUSTED) {
        (void)plugin_index_set_untrusted(brain, plugin);
    }
    log_line(brain, plugin, action, facts->event_type, "failed", "", recip->entry, facts->event_id,
             facts->memory_id, 0, facts->depth);
}

enum { BUILD_READY = 0, BUILD_SKIP = 1, BUILD_REFUSED = 2, BUILD_ABSENT = 3 };

/* The brain as an absolute path, as the event names it. The process runs in another folder, where
   a relative path is another file. Symlinks stay: <brain>.d is beside the path that was given. */
static const char *brain_of(const Store *store, char *buf, size_t cap)
{
    return util_absolute_path(store_path(store), buf, cap) == 0 ? buf : store_path(store);
}

/* The plugin registry as it is now. A dispatcher can live for days, and a plugin that was
   installed after it started is an unknown setting to the registry it opened with. *own is the
   registry that the last call loaded, or NULL. A folder that cannot be read leaves the last one. */
static bool load_dev_settings(SettingsRegistry *reg)
{
    char data[REMEMBER_PATH_MAX];
    char err[64];
    char **folders = NULL;
    size_t n = 0;
    size_t i = 0;
    bool ok = true;

    err[0] = '\0';
    if (util_resolve_data_dir(app_env(), data, sizeof(data), err, sizeof(err)) != 0) {
        return false;
    }
    n = plugin_trust_dev_folders(data, &folders);
    if (n == (size_t)-1) {
        return false;
    }
    for (i = 0; i < n; i++) {
        ok = plugin_settings_load_dev(folders[i], reg, NULL) == PLUGIN_SETTINGS_OK && ok;
        free(folders[i]);
    }
    free((void *)folders);
    return ok;
}

static void reload_registry(Store *store, SettingsRegistry **own)
{
    char plugins[REMEMBER_PATH_MAX];
    int sys = 0;
    bool ok = false;
    SettingsRegistry *fresh = NULL;

    if (plugin_resolve_plugins_dir(plugins, sizeof(plugins)) != 0) {
        return;
    }
    fresh = settings_registry_new();
    ok = fresh != NULL && plugin_settings_load(plugins, fresh, &sys) == PLUGIN_SETTINGS_OK &&
         load_dev_settings(fresh);
    if (ok) {
        SettingsRegistry *last = *own;

        store_set_settings_registry(store, fresh);
        *own = fresh;
        fresh = last;
    }
    settings_registry_free(fresh);
}

typedef struct {
    char home[REMEMBER_PATH_MAX];
    char xdg_data_home[REMEMBER_PATH_MAX];
    char user_db[REMEMBER_PATH_MAX];
} RunPaths;

/* The variables that lead a remember command of the plugin to the data dir and the user.db of this
   command, absolute because the process runs in another folder. Without them that command knows no
   plugin, so its write queues no event, and the sweep after it expires memories with no event. */
static int run_paths(RunPaths *paths, RunEnvIn *spec)
{
    static const char k_leaf[] = "/remember"; /* the CLI's data dir is $XDG_DATA_HOME/remember */
    const EngineEnv *env = app_env();
    size_t len = 0;

    if (env == NULL || util_absolute_path(env->pub.data_dir, paths->xdg_data_home,
                                          sizeof(paths->xdg_data_home)) != 0) {
        return -1; // coverage: ignore - the pre-flight has read the data dir already
    }
    len = strlen(paths->xdg_data_home);
    if (len > strlen(k_leaf) && strcmp(paths->xdg_data_home + len - strlen(k_leaf), k_leaf) == 0) {
        paths->xdg_data_home[len - strlen(k_leaf)] = '\0';
        spec->xdg_data_home = paths->xdg_data_home;
    }
    if (env->home_dir != NULL &&
        util_absolute_path(env->home_dir, paths->home, sizeof(paths->home)) == 0) {
        spec->home = paths->home;
    }
    if (util_absolute_path(env->pub.user_db_path, paths->user_db, sizeof(paths->user_db)) == 0) {
        spec->user_db = paths->user_db;
    }
    return 0;
}

/* BUILD_READY and *job is ready (pointers owned by *env and *argv_out). BUILD_SKIP: do not run
   (persistent). BUILD_REFUSED: the pre-flight failed (a missing action, a missing or
   non-executable command, or a trust failure) and was reported; the run must not start.
   -1: could not build it. The pre-flight runs here, right before every start, so a file
   changed after the write's own pre-flight (a retry, a rerun) is never run. argv[0] is the
   checked path: a relative command[0] is relative to the plugin folder (R2.8), never to the
   dispatcher's working directory. */
static int build_job(Store *store, const char *brain, const char *payload, const Payload *facts,
                     const Recip *recip, bool reset_chain, DispatchJob *job, RunEnv *env,
                     char ***argv_out)
{
    char plugin[PLUGIN_NAME_CAP + 1];
    char action[PLUGIN_NAME_CAP + 1];
    PreflightPlugin loaded;
    const PluginEntry *act = NULL;
    RunEnvIn spec;
    RunPaths paths;
    char data_dir[REMEMBER_PATH_MAX];
    char command[REMEMBER_PATH_MAX];
    char run_id[ID_CAP];
    char *stderr_path = NULL;
    char **argv = NULL;
    size_t i = 0;
    PreflightStatus st = PREFLIGHT_OK;

    memset(&loaded, 0, sizeof(loaded));
    memset(env, 0, sizeof(*env));
    memset(job, 0, sizeof(*job));
    *argv_out = NULL;
    command[0] = '\0';
    if (!split_entry(recip->entry, plugin, sizeof(plugin), action, sizeof(action))) {
        return -1;
    }
    if (preflight_open(plugin, &loaded) != 0) {
        return -1;
    }
    act = preflight_action(&loaded, action);
    if (loaded.absent || (act != NULL && act->run.persistent)) {
        const int why = loaded.absent ? BUILD_ABSENT : BUILD_SKIP;

        preflight_close(&loaded);
        return why;
    }
    st =
        act == NULL ? PREFLIGHT_MISSING : preflight_command(&loaded, act, command, sizeof(command));
    if (st == PREFLIGHT_ERROR) {
        preflight_close(&loaded);
        return -1;
    }
    if (st != PREFLIGHT_OK) {
        preflight_refused(brain, &loaded, plugin, action, command, st, recip, facts);
        preflight_close(&loaded);
        return BUILD_REFUSED;
    }
    /* H-11.11: a plugin runs only while it is enabled and index.json has no disabled_reason. */
    {
        char key[PLUGIN_NAME_CAP + 16];
        char userdb[REMEMBER_PATH_MAX];
        char err[64];
        SettingRead read;
        const char *index = NULL;
        char *bytes = NULL;
        size_t len = 0;
        int io = 0;
        JsonValue *root = NULL;
        bool off = false;

        (void)snprintf(key, sizeof(key), "plugin.%s.enabled", plugin);
        memset(&read, 0, sizeof(read));
        err[0] = '\0';
        if (util_resolve_user_db_path(app_env(), userdb, sizeof(userdb), err, sizeof(err)) != 0 ||
            store_setting_read(store, userdb, key, NULL, &read, err, sizeof(err)) != SETTING_OK) {
            /* Not the user's "false": a busy brain, or a key that nothing defines. The event
               waits for the next pass or the next command. */
            preflight_close(&loaded);
            return -1;
        }
        off = strcmp(read.value, "true") != 0;
        if (snprintf(data_dir, sizeof(data_dir), "%s.d/plugins/%s/index.json", brain, plugin) <
            (int)sizeof(data_dir)) {
            index = data_dir;
        }
        /* No index.json: nothing disabled the plugin. One that is there and cannot be read may
           hold a disabled_reason, so the plugin stays off. */
        off = off || index == NULL;
        if (!off && fileio_read_regular(index, (size_t)65536, &bytes, &len, &io) == 0) {
            if (jsonread_parse(bytes, len, &root) != JSONREAD_OK || root->type != JSON_OBJECT) {
                off = true;
            } else {
                const JsonValue *reason = member(root, "disabled_reason");

                off = reason != NULL && reason->type != JSON_NULL;
                /* The check above has just passed, so this reason is out of date: an upgrade that
                   was allowed since, trust given in another brain, or another PATH. */
                if (off && reason->type == JSON_STRING &&
                    strcmp(reason->u.string.bytes, "untrusted") == 0) {
                    off = plugin_index_clear_untrusted(brain, plugin) != 0;
                }
            }
            jsonread_free(root);
            free(bytes);
        } else if (!off && !fileio_errno_means_absent(io)) {
            off = true;
        }
        if (off) {
            log_line(brain, plugin, action, facts->event_type, "failed", "", recip->entry,
                     facts->event_id, facts->memory_id, 0, facts->depth);
            preflight_close(&loaded);
            return BUILD_REFUSED;
        }
    }
    if (store_mint_uuid(run_id, sizeof(run_id)) != 0) {
        preflight_close(&loaded);
        return -1;
    }
    if (snprintf(data_dir, sizeof(data_dir), "%s.d/plugins/%s/data", brain, plugin) >=
        (int)sizeof(data_dir)) {
        preflight_close(&loaded);
        return -1;
    }
    stderr_path = (char *)malloc((size_t)REMEMBER_PATH_MAX);
    if (stderr_path == NULL || snprintf(stderr_path, (size_t)REMEMBER_PATH_MAX, "%s.d/out/%s.log",
                                        brain, run_id) >= REMEMBER_PATH_MAX) {
        free(stderr_path);
        preflight_close(&loaded);
        return -1;
    }
    (void)mkdir_p(data_dir);
    memset(&spec, 0, sizeof(spec));
    spec.hook_name = recip->entry;
    spec.run_id = run_id;
    spec.chain_json = facts->chain_json;
    spec.cause_hook = facts->hook;
    spec.cause_run_id = facts->run_id;
    spec.cause_event_id = facts->event_id;
    spec.event = facts->event_type;
    spec.event_id = facts->event_id;
    spec.memory_id = facts->memory_id;
    spec.key = facts->has_key ? facts->key : NULL;
    spec.db_path = brain;
    spec.plugin = plugin;
    spec.plugin_version = loaded.manifest != NULL ? loaded.manifest->plugin_version : "";
    spec.entry = action;
    spec.data_dir = data_dir;
    spec.payload = payload;
    spec.action = act;
    spec.store = store;
    spec.depth = facts->depth + 1;
    spec.reset_chain = reset_chain;
    if (run_paths(&paths, &spec) != 0 || run_env_make(&spec, env) != 0) {
        free(stderr_path);
        preflight_close(&loaded);
        return -1;
    }
    argv = (char **)calloc(act->run.argc + 1U, sizeof(*argv));
    if (argv == NULL) {
        free(stderr_path);
        run_env_free(env);
        preflight_close(&loaded);
        return -1;
    }
    for (i = 0; i < act->run.argc; i++) {
        argv[i] = strdup(i == 0U ? command : act->run.argv[i]);
        if (argv[i] == NULL) {
            free(stderr_path);
            free_argv(argv);
            run_env_free(env);
            preflight_close(&loaded);
            return -1;
        }
    }
    job->argv = argv;
    job->envp = env->envp;
    job->stdin_text = env->stdin_json;
    /* The folder that the trust hash looks a relative argument up in: working_directory, or the
       plugin folder. Never the folder the user is in, where "main.sh" is another file. */
    job->cwd = strdup(act->working_directory[0] != '\0' ? act->working_directory : loaded.folder);
    if (job->cwd == NULL) {
        free(stderr_path);
        free_argv(argv);
        run_env_free(env);
        preflight_close(&loaded);
        return -1;
    }
    job->stderr_path = stderr_path;
    stderr_path = NULL;
    /* The manifest allows any duration; a cast past INT_MAX would wrap (720h read as 60s). */
    job->timeout_ms = act->run.timeout_ms > (long long)INT_MAX ? INT_MAX : (int)act->run.timeout_ms;
    *argv_out = argv;
    preflight_close(&loaded);
    return BUILD_READY;
}

static void free_argv(char **argv)
{
    size_t i = 0;

    if (argv == NULL) {
        return;
    }
    for (i = 0; argv[i] != NULL; i++) {
        free(argv[i]);
    }
    free(argv);
}

static void release_job(DispatchJob *job, RunEnv *env, char **argv)
{
    free(job->cwd);
    job->cwd = NULL;
    free(job->stderr_path);
    job->stderr_path = NULL;
    run_env_free(env);
    free_argv(argv);
}

/* Apply one finished run. age_days is the row age, passed in via chain_len's neighbor. */
static bool finish_run(Recip *recip, const Payload *facts, long long age_days, bool reset_chain,
                       int exit_code, long long now, OutboxStep *step)
{
    OutboxInput in;

    memset(&in, 0, sizeof(in));
    in.state = recip->state;
    in.chain_len = reset_chain ? 0 : facts->chain_len;
    in.age_days = age_days;
    in.waited_s = recip->backoff_s;
    in.result = OUTBOX_RESULT_ONCE_EXIT;
    in.exit_code = exit_code;
    if (!outbox_step(&in, step)) {
        return false;
    }
    apply_step(recip, step, now);
    return true;
}

/* A start the pre-flight refused: failed at once, no retry (E1 A, the outbox_step pre-flight
   result). */
static bool refuse_run(Recip *recip, const Payload *facts, long long age_days, long long now,
                       OutboxStep *step)
{
    OutboxInput in;

    memset(&in, 0, sizeof(in));
    in.state = recip->state;
    in.chain_len = facts->chain_len;
    in.age_days = age_days;
    in.waited_s = recip->backoff_s;
    in.result = OUTBOX_RESULT_PREFLIGHT;
    if (!outbox_step(&in, step)) {
        return false;
    }
    apply_step(recip, step, now);
    return true;
}

static bool already_checked(char (*checked)[EVENT_HOOK_CAP], size_t n, const char *entry)
{
    size_t i = 0;

    for (i = 0; i < n; i++) {
        if (strcmp(checked[i], entry) == 0) {
            return true;
        }
    }
    return false;
}

static int preflight_listed(Store *store, const char *brain, bool locked)
{
    /* The trust check hashes the plugin and its interpreter: once for an entry in one pass, not
       once for each queued event. The check right before each start is not shared. */
    char checked[CHECKED_MAX][EVENT_HOOK_CAP];
    size_t nchecked = 0;
    StoreOutboxRow *rows = NULL;
    size_t n = 0;
    size_t i = 0;

    if (store_outbox_list(store, &rows, &n) != STORE_OK) {
        return -1;
    }
    for (i = 0; i < n; i++) {
        Recip *recips = NULL;
        size_t nr = 0;
        size_t r = 0;
        Payload facts;
        bool changed = false;

        payload_clear(&facts);
        if (parse_recipients(rows[i].recipients, &recips, &nr) != 0 ||
            parse_payload(rows[i].payload, &facts) != 0) {
            free(recips);
            payload_free(&facts);
            store_outbox_free(rows, n);
            return -1;
        }
        for (r = 0; r < nr; r++) {
            char plugin[PLUGIN_NAME_CAP + 1];
            char action[PLUGIN_NAME_CAP + 1];
            PreflightPlugin loaded;
            const PluginEntry *act = NULL;
            char path[REMEMBER_PATH_MAX];
            PreflightStatus st = PREFLIGHT_OK;

            if (recips[r].state != OUTBOX_PENDING || recips[r].has_retry ||
                already_checked(checked, nchecked, recips[r].entry)) {
                continue;
            }
            if (!split_entry(recips[r].entry, plugin, sizeof(plugin), action, sizeof(action))) {
                continue;
            }
            memset(&loaded, 0, sizeof(loaded));
            if (preflight_open(plugin, &loaded) != 0) {
                continue;
            }
            act = preflight_action(&loaded, action);
            /* A plugin that this data dir does not know, by folder or by trust record: the command
               runs with another data dir than the one that queued the event. It waits. */
            if (loaded.absent || (act != NULL && act->run.persistent)) {
                preflight_close(&loaded);
                continue;
            }
            path[0] = '\0';
            st = act == NULL ? PREFLIGHT_MISSING
                             : preflight_command(&loaded, act, path, sizeof(path));
            if (st == PREFLIGHT_OK) {
                if (nchecked < (size_t)CHECKED_MAX) {
                    copy_str(checked[nchecked++], sizeof(checked[0]), recips[r].entry);
                }
                preflight_close(&loaded);
                continue;
            }
            if (st == PREFLIGHT_ERROR) {
                preflight_close(&loaded);
                continue;
            }
            if (!locked) {
                /* A dispatcher works on these rows: it refuses this one itself, and a write here
                   would put back what it has just saved. The user still hears why. */
                warn_refused(&loaded, plugin, path, st);
                preflight_close(&loaded);
                continue;
            }
            recips[r].state = OUTBOX_FAILED;
            recips[r].backoff_s = 0;
            recips[r].has_retry = false;
            changed = true;
            preflight_refused(brain, &loaded, plugin, action, path, st, &recips[r], &facts);
            preflight_close(&loaded);
        }
        if (changed &&
            save_recipients(store, &rows[i], recips, nr, false, false, brain, &facts) != 0) {
            free(recips);
            payload_free(&facts);
            store_outbox_free(rows, n);
            return -1;
        }
        free(recips);
        payload_free(&facts);
    }
    store_outbox_free(rows, n);
    return 0;
}

/* 0, or -1 when a row cannot be read or saved, or the lock file cannot be opened. */
static int preflight_rows(Store *store, const char *brain)
{
    StoreOutboxRow *rows = NULL;
    size_t n = 0;
    int fd = -1;
    int held = 0;
    int rc = 0;
    struct stat st;

    if (store_outbox_list(store, &rows, &n) != STORE_OK) {
        return -1;
    }
    store_outbox_free(rows, n);
    if (n == 0U) {
        return 0; /* nothing queued: no lock file beside a brain that has no plugins */
    }
    if (stat(brain, &st) != 0) {
        /* deleted since it was opened: do not make <brain>.d again */
        return -1;
    }
    held = dispatch_lock(brain, 0, &fd);
    if (held == -1) {
        return -1;
    }
    rc = preflight_listed(store, brain, held == 0);
    dispatch_unlock(fd);
    return rc;
}

/* The entry's plugin is not one of this data dir: no dispatcher started here can run it. */
static bool entry_absent(const char *entry)
{
    char plugin[PLUGIN_NAME_CAP + 1];
    char action[PLUGIN_NAME_CAP + 1];
    PreflightPlugin loaded;
    bool absent = false;

    if (split_entry(entry, plugin, sizeof(plugin), action, sizeof(action)) &&
        preflight_open(plugin, &loaded) == 0) {
        absent = loaded.absent;
        preflight_close(&loaded);
    }
    return absent;
}

static bool any_pending(Store *store)
{
    StoreOutboxRow *rows = NULL;
    size_t n = 0;
    size_t i = 0;
    bool pending = false;

    if (store_outbox_list(store, &rows, &n) != STORE_OK) {
        return true;
    }
    for (i = 0; i < n && !pending; i++) {
        Recip *recips = NULL;
        size_t nr = 0;
        size_t r = 0;

        if (parse_recipients(rows[i].recipients, &recips, &nr) != 0) {
            pending = true; // coverage: ignore - preflight already refused the unreadable row
            break;
        }
        for (r = 0; r < nr; r++) {
            if (recips[r].state == OUTBOX_PENDING &&
                (!recips[r].has_retry || stamp_unix(recips[r].retry) <= now_s()) &&
                !entry_absent(recips[r].entry)) {
                pending = true;
            }
        }
        free(recips);
    }
    store_outbox_free(rows, n);
    return pending;
}

static long long age_of(const char *created, long long now)
{
    long long then = stamp_unix(created);

    if (then <= 0 || now <= then) {
        return 0;
    }
    return (now - then) / (long long)DAY_S;
}

static void mkdir_p_out(const char *brain)
{
    char dir[REMEMBER_PATH_MAX];

    if (snprintf(dir, sizeof(dir), "%s.d/out", brain) < (int)sizeof(dir)) {
        (void)mkdir_p(dir);
    }
}

static bool step_none(const Recip *recip, const Payload *facts, long long age, OutboxStep *step)
{
    OutboxInput in;

    memset(&in, 0, sizeof(in));
    in.state = recip->state;
    in.chain_len = facts->chain_len;
    in.age_days = age;
    in.waited_s = recip->backoff_s;
    in.result = OUTBOX_RESULT_NONE;
    return outbox_step(&in, step);
}

/* 0, or -1 when the result could not be saved: the row still says pending. */
static int complete_lane(Store *store, const char *brain, const Lane *lane, const DispatchJob *job)
{
    StoreOutboxRow *rows = NULL;
    size_t n = 0;
    size_t i = 0;
    int rc = 0;

    if (store_outbox_list(store, &rows, &n) != STORE_OK) {
        return -1;
    }
    for (i = 0; i < n; i++) {
        Recip *recips = NULL;
        size_t nr = 0;
        size_t r = 0;
        Payload facts;
        OutboxStep step;
        long long now = now_s();

        if (strcmp(rows[i].event_id, lane->event_id) != 0) {
            continue;
        }
        payload_clear(&facts);
        if (parse_recipients(rows[i].recipients, &recips, &nr) != 0 ||
            parse_payload(rows[i].payload, &facts) != 0) {
            free(recips);
            payload_free(&facts);
            rc = -1;
            break;
        }
        for (r = 0; r < nr; r++) {
            char plugin[PLUGIN_NAME_CAP + 1];
            char action[PLUGIN_NAME_CAP + 1];

            if (strcmp(recips[r].entry, lane->entry) != 0 || recips[r].state != OUTBOX_PENDING) {
                continue;
            }
            recips[r].backoff_s = lane->waited_s;
            if (!finish_run(&recips[r], &facts, lane->age_days, lane->reset_chain,
                            job->timed_out ? 1 : job->exit_code, now, &step)) {
                break;
            }
            if (split_entry(recips[r].entry, plugin, sizeof(plugin), action, sizeof(action))) {
                log_line(brain, plugin, action, facts.event_type, state_name(recips[r].state), "",
                         recips[r].entry, facts.event_id, facts.memory_id, job->exit_code,
                         facts.depth + 1);
            }
            rc = save_recipients(store, &rows[i], recips, nr, step.delete_row, step.delete_row,
                                 brain, &facts);
            break;
        }
        free(recips);
        payload_free(&facts);
        break;
    }
    store_outbox_free(rows, n);
    return rc;
}

/* The rows in the order they run: local, then sync, then import, each in rowid order. Heap, or
   NULL when memory runs out. */
static size_t *local_first(const StoreOutboxRow *rows, size_t n)
{
    enum { RANKS = 3 };
    size_t *order = (size_t *)malloc((n + 1U) * sizeof(*order));
    int *ranks = (int *)malloc((n + 1U) * sizeof(*ranks));
    size_t used = 0;
    size_t i = 0;
    int rank = 0;

    if (order == NULL || ranks == NULL) {
        free(order);
        free(ranks);
        return NULL;
    }
    for (i = 0; i < n; i++) {
        Payload facts;

        payload_clear(&facts);
        (void)parse_payload(rows[i].payload, &facts);
        ranks[i] = origin_rank(facts.origin);
        payload_free(&facts);
    }
    for (rank = 0; rank < RANKS; rank++) {
        for (i = 0; i < n; i++) {
            if (ranks[i] == rank) {
                order[used++] = i;
            }
        }
    }
    free(ranks);
    return order;
}

static bool same_file(const char *path, const struct stat *before)
{
    struct stat now;

    return stat(path, &now) == 0 && now.st_dev == before->st_dev && now.st_ino == before->st_ino;
}

/* *own receives the registry that the last pass loaded; the caller frees it. */
static int drain(Store *store, const char *brain, SettingsRegistry **own)
{
    Lane lanes[LANE_MAX];
    size_t busy = 0;
    int lock_fd = -1;
    int sleep_fd = -1;
    int rc = 0;
    bool start_failed = false;
    struct stat opened;

    memset(lanes, 0, sizeof(lanes));
    memset(&opened, 0, sizeof(opened));
    if (stat(brain, &opened) != 0) {
        /* deleted since it was opened */
        return -1;
    }
    {
        int locked = dispatch_lock(brain, 2000, &lock_fd);

        if (locked == -2) {
            /* another dispatcher holds it */
            return 0;
        }
        if (locked != 0) {
            /* the lock file could not be opened */
            return -1;
        }
    }
    mkdir_p_out(brain);
    sweep_old_logs(brain);
    for (;;) {
        StoreOutboxRow *rows = NULL;
        size_t n = 0;
        size_t *order = NULL;
        size_t i = 0;
        long long earliest = 0;
        long long now = now_s();
        bool started = false;
        bool abandon = false;

        start_failed = false;
        reload_registry(store, own);
        if (busy > 0U) {
            size_t lane = 0;

            for (lane = 0; lane < (size_t)LANE_MAX; lane++) {
                DispatchJob job;

                if (!lanes[lane].busy) {
                    continue;
                }
                memset(&job, 0, sizeof(job));
                if (poll_job(lanes[lane].handle, &job) != 1) {
                    continue;
                }
                if (complete_lane(store, brain, &lanes[lane], &job) != 0) {
                    rc = -1;
                }
                lanes[lane].busy = false;
                busy--;
            }
            if (rc != 0 && busy == 0U) {
                break; /* a result that cannot be saved would run again, at once and forever */
            }
            continue;
        }
        if (store_outbox_list(store, &rows, &n) != STORE_OK) {
            rc = -1; // coverage: ignore - list failed after preflight already listed
            break;
        }
        order = local_first(rows, n);
        if (order == NULL) {
            store_outbox_free(rows, n);
            rc = -1; // coverage: ignore - OOM
            break;
        }
        for (i = 0; i < n && !abandon; i++) {
            StoreOutboxRow *row = &rows[order[i]];
            Recip *recips = NULL;
            size_t nr = 0;
            size_t r = 0;
            Payload facts;
            long long age = 0;
            bool changed = false;
            bool drop = false;

            payload_clear(&facts);
            if (parse_recipients(row->recipients, &recips, &nr) != 0 ||
                parse_payload(row->payload, &facts) != 0) {
                free(recips);
                payload_free(&facts);
                rc = -1;        // coverage: ignore - preflight already refused the unreadable row
                abandon = true; // coverage: ignore - preflight already refused the unreadable row
                break;
            }
            age = age_of(row->created_at, now);
            for (r = 0; r < nr; r++) {
                OutboxStep step;
                bool held = false;
                size_t lane = 0;

                for (lane = 0; lane < (size_t)LANE_MAX; lane++) {
                    if (lanes[lane].busy && strcmp(lanes[lane].entry, recips[r].entry) == 0) {
                        held = true;
                    }
                }
                if (held || retry_future(&recips[r], now, &earliest)) {
                    continue;
                }
                memset(&step, 0, sizeof(step));
                if (!step_none(&recips[r], &facts, age, &step)) {
                    continue;
                }
                if (!step.run_now) {
                    if (step.delete_row) {
                        drop = true;
                    }
                    if (step.state == recips[r].state) {
                        /* Ended in an earlier pass. A halt that the user has acknowledged must not
                           be reported again. */
                        continue;
                    }
                    apply_step(&recips[r], &step, now);
                    changed = true;
                    if (step.state == OUTBOX_HALTED) {
                        char plugin[PLUGIN_NAME_CAP + 1];
                        char action[PLUGIN_NAME_CAP + 1];

                        if (split_entry(recips[r].entry, plugin, sizeof(plugin), action,
                                        sizeof(action))) {
                            (void)plugin_loop_halt_add(brain, plugin, facts.event_id);
                            log_line(brain, plugin, action, facts.event_type, "halted", "",
                                     recips[r].entry, facts.event_id, facts.memory_id, 0,
                                     facts.chain_len);
                        }
                    }
                    continue;
                }
                if (busy >= (size_t)LANE_MAX) {
                    break;
                }
                {
                    DispatchJob job;
                    RunEnv env;
                    char **argv = NULL;
                    int handle = 0;
                    int built = build_job(store, brain, row->payload, &facts, &recips[r], false,
                                          &job, &env, &argv);

                    /* An event whose plugin was removed, or is only in another data dir, waits as
                       long as a failed one is kept. */
                    if (built == BUILD_ABSENT && age >= (long long)OUTBOX_DROP_DAYS) {
                        built = BUILD_REFUSED;
                    }
                    if (built == BUILD_REFUSED && refuse_run(&recips[r], &facts, age, now, &step)) {
                        changed = true;
                        if (step.delete_row) {
                            drop = true;
                        }
                    }
                    if (built != BUILD_READY) {
                        start_failed = start_failed || built == -1;
                        release_job(&job, &env, argv);
                        continue;
                    }
                    /* A brain that cannot be written keeps every row pending. Find that out before
                       the run, not after it. */
                    if (save_recipients(store, row, recips, nr, false, false, brain, &facts) != 0) {
                        release_job(&job, &env, argv);
                        rc = -1;
                        abandon = true;
                        break;
                    }
                    g_started++;
                    if (start_job(&job, &handle) != 0) {
                        start_failed = true;
                        release_job(&job, &env, argv);
                        continue;
                    }
                    started = true;
                    if (g_abandon_after > 0 && g_started >= g_abandon_after) {
                        release_job(&job, &env, argv);
                        abandon = true;
                        break;
                    }
                    if (!job.done) {
                        for (lane = 0; lane < (size_t)LANE_MAX; lane++) {
                            if (!lanes[lane].busy) {
                                lanes[lane].busy = true;
                                lanes[lane].handle = handle;
                                copy_str(lanes[lane].event_id, sizeof(lanes[lane].event_id),
                                         row->event_id);
                                copy_str(lanes[lane].entry, sizeof(lanes[lane].entry),
                                         recips[r].entry);
                                lanes[lane].waited_s = recips[r].backoff_s;
                                lanes[lane].chain_len = facts.chain_len;
                                lanes[lane].age_days = age;
                                busy++;
                                break;
                            }
                        }
                        release_job(&job, &env, argv);
                        continue;
                    }
                    /* The wait counts from the end of the run. */
                    if (finish_run(&recips[r], &facts, age, false,
                                   job.timed_out ? 1 : job.exit_code, now_s(), &step)) {
                        changed = true;
                        if (step.delete_row) {
                            drop = true;
                        }
                        {
                            char plugin[PLUGIN_NAME_CAP + 1];
                            char action[PLUGIN_NAME_CAP + 1];

                            if (split_entry(recips[r].entry, plugin, sizeof(plugin), action,
                                            sizeof(action))) {
                                log_line(brain, plugin, action, facts.event_type,
                                         state_name(recips[r].state), "", recips[r].entry,
                                         facts.event_id, facts.memory_id, job.exit_code,
                                         facts.depth + 1);
                            }
                        }
                    }
                    release_job(&job, &env, argv);
                }
            }
            if ((changed || drop) &&
                save_result(store, row, recips, nr, drop, brain, &facts) != 0) {
                rc = -1; /* the row still says pending: another pass would run it again */
                abandon = true;
            }
            free(recips);
            payload_free(&facts);
        }
        free(order);
        store_outbox_free(rows, n);
        if (busy > 0U && !abandon) {
            continue;
        }
        if (abandon || rc != 0) {
            break;
        }
        if (started) {
            continue;
        }
        if (earliest > now) {
            int locked = 0;

            /* One dispatcher waits for a brain. A second one leaves its rows to the one that
               waits, which looks at the outbox every SLEEP_SLICE_S. */
            if (sleep_fd < 0) {
                locked = side_lock(brain, ".d/outbox.sleep.lock", 0, &sleep_fd);
                if (locked != 0) {
                    rc = locked == -2 ? 0 : -1;
                    break;
                }
            }
            dispatch_unlock(lock_fd);
            lock_fd = -1;
            do {
                long long soon = now_s() + (long long)SLEEP_SLICE_S;

                sleep_until(earliest < soon ? earliest : soon);
                if (!same_file(brain, &opened)) {
                    /* The brain was deleted or replaced: its events are gone with it, and the lock
                       would make <brain>.d again. */
                    dispatch_unlock(sleep_fd);
                    g_brain_gone = true;
                    return 0;
                }
                locked = dispatch_lock(brain, 2000, &lock_fd);
            } while (locked == -2); /* the holder may leave a row that waits, so do not give up */
            rc = locked;
            if (rc == 0) {
                continue;
            }
        }
        break;
    }
    /* The sleep lock goes first: whoever gets the outbox lock next must not find a sleeper that
       is about to end, and leave its rows to it. */
    dispatch_unlock(sleep_fd);
    dispatch_unlock(lock_fd);
    /* An event whose run could not start is still pending: say so, with the exit code. */
    return rc == 0 && start_failed ? -1 : rc;
}

bool dispatch_brain_gone(void)
{
    return g_brain_gone;
}

// cppcheck-suppress staticFunction
int dispatch_run(Store *store)
{
    char path[REMEMBER_PATH_MAX];
    const char *brain = NULL;

    g_brain_gone = false;
    if (store == NULL) {
        return -1;
    }
    brain = brain_of(store, path, sizeof(path));
    if (preflight_rows(store, brain) != 0) {
        return -1;
    }
    {
        SettingsRegistry *given = store_settings_registry_mut(store);
        SettingsRegistry *own = NULL;
        int rc = drain(store, brain, &own);

        store_set_settings_registry(store, given);
        settings_registry_free(own);
        return rc;
    }
}

static int detach_dispatcher(const Store *store)
{
    const char *brain = store_path(store);
    pid_t pid = 0;
    char exe[REMEMBER_PATH_MAX] = {0};
    const char *bin = g_argv0 != NULL ? g_argv0 : "remember";

#ifdef REMEMBER_TEST_CLI
    if (g_detach_fails || env_flag("REMEMBER_TEST_DETACH_FAIL")) {
#else
    if (g_detach_fails) {
#endif
        return -1;
    }
    /* The OS's own answer for this binary's path. Without it bin stays argv[0], and execl does
       not search PATH: a bare "remember" would run ./remember from the current folder. So that
       case is a failed start, before any fork, and the caller warns. */
    {
        bool found = false;

        const bool skip_lookup = g_exe_lookup_fails;
#ifdef __linux__
        if (!skip_lookup) {
            ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1U);

            if (n > 0) {
                exe[n] = '\0';
                bin = exe;
                found = true;
            }
        }
#elif defined(__APPLE__)
        if (!skip_lookup) {
            uint32_t n = (uint32_t)sizeof(exe);

            if (_NSGetExecutablePath(exe, &n) == 0) {
                bin = exe;
                found = true;
            }
        }
#else
    (void)exe;
    (void)skip_lookup;
#endif
        // cppcheck-suppress knownConditionTrueFalse
        if (!found && strchr(bin, '/') == NULL) {
            return -1;
        }
    }
    pid = fork();
    g_forks++;
    if (pid < 0) {
        return -1;
    }
    if (pid > 0) {
        int status = 0;

        /* ECHILD: the caller ignores SIGCHLD, so the status is gone and nothing says it failed. */
        const bool known = waitpid(pid, &status, 0) == pid;

        return known && (!WIFEXITED(status) || WEXITSTATUS(status) != 0) ? -1 : 0;
    }
    if (setsid() < 0) {
        _exit(127);
    }
    pid = fork();
    g_forks++;
    if (pid < 0) {
        _exit(127);
    }
    if (pid > 0) {
        flush_child_profile();
        _exit(0);
    }
    {
        int fd = open("/dev/null", O_RDWR | O_CLOEXEC);

        if (fd >= 0) {
            (void)dup2(fd, STDIN_FILENO);
            (void)dup2(fd, STDOUT_FILENO);
            (void)dup2(fd, STDERR_FILENO);
            if (fd > STDERR_FILENO) {
                (void)close(fd);
            }
        }
    }
    (void)unsetenv("REMEMBER_HOOK_DEPTH");
    (void)unsetenv("REMEMBER_HOOK_NAME");
    (void)unsetenv("REMEMBER_HOOK_RUN_ID");
    (void)unsetenv("REMEMBER_HOOK_CHAIN");
    (void)unsetenv("REMEMBER_CAUSE_HOOK");
    (void)unsetenv("REMEMBER_CAUSE_RUN_ID");
    (void)unsetenv("REMEMBER_CAUSE_EVENT_ID");
#ifdef REMEMBER_TEST_CLI
    {
        const char *forced = getenv("REMEMBER_TEST_FORCE_BIN"); // NOLINT(concurrency-mt-unsafe)

        if (forced != NULL && forced[0] != '\0') {
            bin = forced;
        }
    }
#endif
    close_user_fds_on_exec();
    flush_child_profile();
    // NOLINTNEXTLINE(clang-analyzer-optin.taint.GenericTaint) brain is the open store path
    execl(bin, bin, "--db", brain, "dispatch", (char *)NULL);
    flush_child_profile();
    _exit(127);
}

int dispatch_after_write(Store *store)
{
    const RememberEnv *host = NULL;
    const char *brain = NULL;

    if (store == NULL) {
        return 0;
    }
    brain = store_path(store);
    if (preflight_rows(store, brain) != 0) {
        /* A row that cannot be read or saved holds back every delivery of this brain. */
        (void)diag_plugin_dispatch_failed();
        return -1;
    }
    if (!any_pending(store)) {
        return 0;
    }
#ifdef REMEMBER_TEST_CLI
    if (env_flag("REMEMBER_TEST_HOST")) {
        static RememberEnv test_host;

        memset(&test_host, 0, sizeof(test_host));
        test_host.dispatch = test_host_dispatch;
        cmd_plugin_set_host(&test_host);
    }
#endif
    /* remember_call sets the handle env on this thread. A host callback is
       called once; the engine never forks. cmd_plugin_host is the test seam. */
    if (app_env() != NULL && app_env()->pub.dispatch != NULL) {
        app_env()->pub.dispatch(app_env()->pub.callback_ctx, brain);
        return 0;
    }
    host = cmd_plugin_host();
    if (host != NULL && host->dispatch != NULL) {
        host->dispatch(host->callback_ctx, brain);
        return 0;
    }
#ifdef REMEMBER_TEST_CLI
    {
        const char *hold = getenv("REMEMBER_TEST_NO_DISPATCH"); // NOLINT(concurrency-mt-unsafe)

        if (hold != NULL && strcmp(hold, "1") == 0) {
            return 0;
        }
    }
#endif
    if (!g_cli) {
        return 0;
    }
    if (detach_dispatcher(store) != 0) {
        (void)diag_plugin_dispatch_failed();
        return -1;
    }
    return 0;
}

int dispatch_rerun(Store *store, const char *name, const char *event_id)
{
    StoreOutboxRow *rows = NULL;
    size_t n = 0;
    size_t i = 0;
    int rc = REMEMBER_ERR;
    int lock_fd = -1;
    char path[REMEMBER_PATH_MAX];
    const char *brain = NULL;

    if (store == NULL || name == NULL || event_id == NULL) {
        return REMEMBER_ERR;
    }
    brain = brain_of(store, path, sizeof(path));
    if (dispatch_lock(brain, 2000, &lock_fd) != 0) {
        return diag_plugin_not_rerunnable(name, event_id);
    }
    if (store_outbox_list(store, &rows, &n) != STORE_OK) {
        dispatch_unlock(lock_fd);
        return REMEMBER_ERR;
    }
    for (i = 0; i < n; i++) {
        Recip *recips = NULL;
        size_t nr = 0;
        size_t r = 0;
        Payload facts;

        if (strcmp(rows[i].event_id, event_id) != 0) {
            continue;
        }
        payload_clear(&facts);
        if (parse_recipients(rows[i].recipients, &recips, &nr) != 0 ||
            parse_payload(rows[i].payload, &facts) != 0) {
            free(recips);
            payload_free(&facts);
            break;
        }
        for (r = 0; r < nr; r++) {
            char plugin[PLUGIN_NAME_CAP + 1];
            char action[PLUGIN_NAME_CAP + 1];
            DispatchJob job;
            RunEnv env;
            char **argv = NULL;
            OutboxStep step;
            int built = 0;
            long long now = now_s();
            long long age = age_of(rows[i].created_at, now);

            if (age >= 7) {
                continue;
            }
            if (!split_entry(recips[r].entry, plugin, sizeof(plugin), action, sizeof(action)) ||
                strcmp(plugin, name) != 0 ||
                (recips[r].state != OUTBOX_FAILED && recips[r].state != OUTBOX_HALTED)) {
                continue;
            }
            built = build_job(store, brain, rows[i].payload, &facts, &recips[r], true, &job, &env,
                              &argv);
            if (built != BUILD_READY) {
                /* A refused pre-flight has printed C-17 or C-20; the recipient and its halt
                   row stay as they were. */
                release_job(&job, &env, argv);
                rc = REMEMBER_ERR;
                break;
            }
            if (save_recipients(store, &rows[i], recips, nr, false, false, brain, &facts) != 0) {
                release_job(&job, &env, argv);
                rc = -1;
                break;
            }
            {
                int handle = 0;

                if (start_job(&job, &handle) != 0) {
                    release_job(&job, &env, argv);
                    rc = REMEMBER_ERR;
                    break;
                }
            }
            (void)plugin_loop_halt_clear_name(brain, plugin);
            if (job.timed_out) {
                char who[PLUGIN_NAME_CAP + PLUGIN_NAME_CAP + 2];

                (void)snprintf(who, sizeof(who), "%s/%s", plugin, action);
                (void)diag_plugin_action_timeout(who);
            } else if (job.exit_code != 0) {
                (void)diag_plugin_action_failed(plugin);
            }
            recips[r].state = OUTBOX_PENDING;
            recips[r].backoff_s = 0;
            recips[r].has_retry = false;
            rc = 0;
            if (finish_run(&recips[r], &facts, age, true, job.timed_out ? 1 : job.exit_code, now,
                           &step)) {
                /* The user ran it by hand and saw it fail: it stays failed, ready for another
                   rerun, and no dispatcher retries it. */
                if (recips[r].state == OUTBOX_PENDING) {
                    recips[r].state = OUTBOX_FAILED;
                    recips[r].backoff_s = 0;
                    recips[r].has_retry = false;
                }
                rc = save_recipients(store, &rows[i], recips, nr, step.delete_row, step.delete_row,
                                     brain, &facts);
            }
            log_line(brain, plugin, action, facts.event_type, state_name(recips[r].state), "",
                     recips[r].entry, facts.event_id, facts.memory_id, job.exit_code, 1);
            release_job(&job, &env, argv);
            break;
        }
        free(recips);
        payload_free(&facts);
        break;
    }
    store_outbox_free(rows, n);
    dispatch_unlock(lock_fd);
    if (rc < 0) {
        err_msg(DIAG_INTERNAL, "internal error"); /* the brain could not be written */
        return REMEMBER_ERR;
    }
    if (rc != 0) {
        rc = diag_plugin_not_rerunnable(name, event_id);
    }
    return rc;
}

int cmd_dispatch(Store *store, bool json, int argc, const char **argv)
{
    (void)argv;
    if (argc != 0) {
        err_msg(DIAG_USAGE, "dispatch takes no arguments");
        return REMEMBER_ERR;
    }
    if (dispatch_run(store) != 0) {
        err_msg(DIAG_INTERNAL, "internal error");
        return REMEMBER_ERR;
    }
    if (json && fputs("{}", app_out()) == EOF) {
        return REMEMBER_ERR;
    }
    return 0;
}
// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,readability-identifier-length,bugprone-easily-swappable-parameters,concurrency-mt-unsafe,bugprone-multi-level-implicit-pointer-conversion,readability-function-cognitive-complexity,android-cloexec-open,android-cloexec-fopen,android-cloexec-dup,android-cloexec-pipe,cert-err34-c,bugprone-narrowing-conversions,cppcoreguidelines-narrowing-conversions,bugprone-sizeof-expression,bugprone-implicit-widening-of-multiplication-result,bugprone-inc-dec-in-conditions,cppcoreguidelines-avoid-non-const-global-variables,readability-implicit-bool-conversion,bugprone-unchecked-string-to-number-conversion,bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,readability-use-concise-preprocessor-directives,readability-math-missing-parentheses,misc-include-cleaner)
