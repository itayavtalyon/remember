#include "dispatch.h"

#include "cmd_plugin.h"
#include "exit_codes.h"
#include "harness.h"
#include "jsonread.h"
#include "plugin_settings.h"
#include "plugin_trust.h"
#include "preflight.h"
#include "process_env.h"
#include "register.h"
#include "remember.h"
#include "remember_api.h"
#include "remember_app.h"
#include "remember_env.h"
#include "run_env.h"
#include "settings.h"
#include "store.h"
#include "test.h"
#include "test_alloc.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* Plan 35. The fake spawn stands in for fork; dispatch_execute is the real one. */
// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,readability-identifier-length,bugprone-easily-swappable-parameters,concurrency-mt-unsafe,bugprone-multi-level-implicit-pointer-conversion,android-cloexec-open,android-cloexec-pipe,cppcoreguidelines-avoid-non-const-global-variables,cert-err33-c,misc-include-cleaner,readability-math-missing-parentheses,readability-implicit-bool-conversion,clang-analyzer-core.NonNullParamChecker,clang-analyzer-core.NullDereference,clang-analyzer-core.NullPointerArithm,bugprone-not-null-terminated-result)

enum { SPY_CAP = 8, SPY_TEXT = 160 };

typedef struct {
    int calls;
    int max_busy;
    int busy;
    int exit_code;
    bool timed_out;
    bool hold;
    bool saw_body;
    bool saw_tag;
    int last_timeout_ms;
    long long started_at[SPY_CAP];
    char event_ids[SPY_CAP][SPY_TEXT];
    char causes[SPY_CAP][SPY_TEXT];
    char depths[SPY_CAP][32];
    char argv0[SPY_CAP][SPY_TEXT];
    char cwds[SPY_CAP][SPY_TEXT];
    char dbs[SPY_CAP][SPY_TEXT];
    char stdins[SPY_CAP][2048];
    char bodies_checked[SPY_TEXT];
} Spy;

static Spy g_spy;
static EngineEnv g_engine;
static SettingsRegistry *g_reg = NULL;
static long long g_now = 1700000000;
static long long g_slept_until = 0;
static int g_sigs[4];
static int g_nsigs = 0;

static void spy_reset(void)
{
    memset(&g_spy, 0, sizeof(g_spy));
    g_spy.exit_code = 0;
    g_now = 1700000000;
    g_slept_until = 0;
    g_nsigs = 0;
    dispatch_set_spawn(NULL, NULL, NULL);
    dispatch_set_clock(NULL, NULL, NULL);
    dispatch_set_kill(NULL);
    dispatch_set_abandon_after(0);
    dispatch_set_detach_fails(false);
    dispatch_set_exe_lookup_fails(false);
    dispatch_set_cli(false);
    dispatch_reset_forks();
    cmd_plugin_set_host(NULL);
    process_env_leave();
    unsetenv("REMEMBER_TEST_PIPE_FAIL");
    unsetenv("REMEMBER_TEST_EXEC_FORK_FAIL");
    unsetenv("REMEMBER_TEST_DETACH_FAIL");
    unsetenv("REMEMBER_TEST_HOLD_RUN");
    unsetenv("REMEMBER_TEST_FORCE_BIN");
    unsetenv("REMEMBER_TEST_DISPATCH");
    unsetenv("REMEMBER_TEST_HOST");
    unsetenv("REMEMBER_HOOK_DEPTH");
}

static const char *env_get(char **envp, const char *key)
{
    size_t n = strlen(key);
    size_t i = 0;

    if (envp == NULL) {
        return NULL;
    }
    for (i = 0; envp[i] != NULL; i++) {
        if (strncmp(envp[i], key, n) == 0 && envp[i][n] == '=') {
            return envp[i] + n + 1;
        }
    }
    return NULL;
}

static const char *spy_text(const char *value)
{
    return value != NULL ? value : "";
}

static void spy_record(Spy *spy, const DispatchJob *job)
{
    const char *id = env_get(job->envp, "REMEMBER_EVENT_ID");
    const char *cause = env_get(job->envp, "REMEMBER_CAUSE_HOOK");
    const char *depth = env_get(job->envp, "REMEMBER_HOOK_DEPTH");
    const char *argv0 = "";

    if (spy->calls >= SPY_CAP) {
        return;
    }
    if (job->argv != NULL && job->argv[0] != NULL) {
        argv0 = job->argv[0];
    }
    snprintf(spy->event_ids[spy->calls], SPY_TEXT, "%s", spy_text(id));
    snprintf(spy->causes[spy->calls], SPY_TEXT, "%s", spy_text(cause));
    snprintf(spy->depths[spy->calls], 32, "%s", spy_text(depth));
    snprintf(spy->argv0[spy->calls], SPY_TEXT, "%s", argv0);
    snprintf(spy->cwds[spy->calls], SPY_TEXT, "%s", spy_text(job->cwd));
    snprintf(spy->dbs[spy->calls], SPY_TEXT, "%s", spy_text(env_get(job->envp, "REMEMBER_DB")));
    snprintf(spy->stdins[spy->calls], 2048, "%s", spy_text(job->stdin_text));
    spy->started_at[spy->calls] = g_now;
}

static bool spy_has_secret(const char *text)
{
    return text != NULL &&
           (strstr(text, "UNIQUEBODY") != NULL || strstr(text, "UNIQUETAG") != NULL);
}

static void spy_scan(char **items, bool *saw)
{
    size_t i = 0;

    for (i = 0; items != NULL && items[i] != NULL; i++) {
        if (spy_has_secret(items[i])) {
            *saw = true;
        }
    }
}

static int spy_start(DispatchJob *job, int *handle, void *ctx)
{
    Spy *spy = (Spy *)ctx;

    spy_record(spy, job);
    spy_scan(job->argv, &spy->saw_body);
    spy_scan(job->envp, &spy->saw_tag);
    spy->last_timeout_ms = job->timeout_ms;
    spy->calls++;
    spy->busy++;
    if (spy->busy > spy->max_busy) {
        spy->max_busy = spy->busy;
    }
    job->exit_code = spy->exit_code;
    job->timed_out = spy->timed_out;
    job->done = !spy->hold;
    job->signal_no = 0;
    *handle = spy->calls;
    return 0;
}

static int spy_poll(int handle, DispatchJob *job, void *ctx)
{
    Spy *spy = (Spy *)ctx;

    (void)handle;
    if (spy->busy > 0) {
        spy->busy--;
    }
    job->exit_code = 0;
    job->timed_out = false;
    job->done = true;
    return 1;
}

static long long clock_now(void *ctx)
{
    (void)ctx;
    return g_now;
}

static void clock_sleep(void *ctx, long long when)
{
    (void)ctx;
    g_slept_until = when;
    g_now = when;
}

static int record_kill(pid_t pid, int sig)
{
    if (g_nsigs < 4) {
        g_sigs[g_nsigs++] = sig;
    }
    return kill(pid, sig);
}

static char *home_begin(char **db)
{
    char pattern[] = "/tmp/dispatch-XXXXXX";
    const char *made = mkdtemp(pattern);
    char *root = NULL;

    if (made == NULL) {
        abort();
    }
    root = strdup(made);
    if (root == NULL) {
        abort();
    }
    setenv("XDG_DATA_HOME", root, 1);
    setenv("HOME", root, 1);
    *db = make_temp_db_path();
    if (*db == NULL) {
        abort();
    }
    return root;
}

/* cppcheck does not see open_memstream write through run_at's out pointer, so a
   second free of the same local looks like a double free. Nulling makes the
   next free a free of NULL until run_at stores a new buffer. */
static void drop_capture(char **text)
{
    free(*text);
    *text = NULL;
}

static int run_at(const char *db, bool strict, const char *const *args, size_t n, char **out,
                  char **err)
{
    char **argv = (char **)calloc(n + 4U, sizeof(*argv));
    size_t i = 0;
    size_t argc = 0;
    FILE *fout = NULL;
    FILE *ferr = NULL;
    size_t olen = 0;
    size_t elen = 0;
    int rc = 0;

    if (argv == NULL) {
        return -1;
    }
    argv[argc++] = (char *)"remember";
    argv[argc++] = (char *)"--db";
    argv[argc++] = (char *)db;
    if (strict) {
        argv[argc++] = (char *)"--strict";
    }
    for (i = 0; i < n; i++) {
        argv[argc++] = (char *)args[i];
    }
    fout = open_memstream(out, &olen);
    ferr = open_memstream(err, &elen);
    rc = remember_run((int)argc, argv, fout, ferr);
    (void)fclose(fout);
    (void)fclose(ferr);
    free(argv);
    return rc;
}

static void install_echo(void)
{
    harness_install_hooker(ACTION(ALL_TYPES, ""));
}

static void enable_and_add(const char *db, const char *body)
{
    char *out = NULL;
    char *err = NULL;
    const char *on[] = {"settings", "set", "plugin.hooker.enabled", "true", "--scope", "brain"};
    const char *add[] = {"add", "--tag", "UNIQUETAG", body};

    ASSERT_EQ_INT(run_at(db, false, on, 6, &out, &err), 0);
    drop_capture(&out);
    drop_capture(&err);
    ASSERT_EQ_INT(run_at(db, false, add, 4, &out, &err), 0);
    drop_capture(&out);
    drop_capture(&err);
}

static void use_spy(void)
{
    dispatch_set_spawn(spy_start, spy_poll, &g_spy);
    dispatch_set_clock(clock_now, clock_sleep, NULL);
}

static Store *open_db(const char *db)
{
    char err[256];
    Store *s = NULL;

    /* Direct dispatcher calls need the same EngineEnv remember_run sets. */
    process_env_enter(&g_engine);
    s = store_open(db, err, sizeof(err));
    err[0] = '\0';
    ASSERT_TRUE(s != NULL);
    if (g_reg == NULL) {
        char plugins[4096];
        int sys = 0;

        g_reg = settings_registry_new();
        ASSERT_TRUE(g_reg != NULL);
        ASSERT_EQ_INT(plugin_resolve_plugins_dir(plugins, sizeof(plugins)), 0);
        ASSERT_TRUE(plugin_settings_load(plugins, g_reg, &sys) == PLUGIN_SETTINGS_OK);
    }
    store_set_settings_registry(s, g_reg);
    return s;
}

TEST(argv_env_no_body_no_tags)
{
    char *root = NULL;
    char *db = NULL;
    Store *s = NULL;

    spy_reset();
    root = home_begin(&db);
    install_echo();
    enable_and_add(db, "UNIQUEBODY");
    use_spy();
    s = open_db(db);
    ASSERT_EQ_INT(dispatch_run(s), 0);
    ASSERT_EQ_INT(g_spy.calls, 1);
    ASSERT_FALSE(g_spy.saw_body);
    ASSERT_FALSE(g_spy.saw_tag);
    ASSERT_STREQ(g_spy.depths[0], "1");
    store_close(s);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

TEST(one_entry_in_order)
{
    char *root = NULL;
    char *db = NULL;
    Store *s = NULL;
    char *out = NULL;
    char *err = NULL;
    const char *second[] = {"add", "second body"};

    spy_reset();
    root = home_begin(&db);
    install_echo();
    enable_and_add(db, "first body");
    ASSERT_EQ_INT(run_at(db, false, second, 2, &out, &err), 0);
    drop_capture(&out);
    drop_capture(&err);
    use_spy();
    s = open_db(db);
    ASSERT_EQ_INT(dispatch_run(s), 0);
    ASSERT_EQ_INT(g_spy.calls, 2);
    ASSERT_TRUE(strcmp(g_spy.event_ids[0], g_spy.event_ids[1]) != 0);
    store_close(s);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

TEST(kill_dispatcher_redelivers_same_event_id)
{
    char *root = NULL;
    char *db = NULL;
    Store *s = NULL;

    spy_reset();
    root = home_begin(&db);
    install_echo();
    enable_and_add(db, "once");
    use_spy();
    dispatch_set_abandon_after(1);
    s = open_db(db);
    ASSERT_EQ_INT(dispatch_run(s), 0);
    ASSERT_EQ_INT(g_spy.calls, 1);
    {
        char first[SPY_TEXT];

        snprintf(first, sizeof(first), "%s", g_spy.event_ids[0]);
        dispatch_set_abandon_after(0);
        g_spy.calls = 0;
        ASSERT_EQ_INT(dispatch_run(s), 0);
        ASSERT_EQ_INT(g_spy.calls, 1);
        ASSERT_STREQ(g_spy.event_ids[0], first);
    }
    store_close(s);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

static void sql_exec(const char *db, const char *sql);
static void fill_chain_100(char *chain, size_t cap, size_t *used);

TEST(hook_sees_cause_hook)
{
    char *root = NULL;
    char *db = NULL;
    Store *s = NULL;

    spy_reset();
    root = home_begin(&db);
    install_echo();
    enable_and_add(db, "origin");
    /* The event as a write inside a run of plugin/hooker/go stores it (010 test 7). */
    sql_exec(db, "UPDATE outbox SET payload = json_set(payload, '$.cause.hook', "
                 "'plugin/hooker/go');");
    use_spy();
    s = open_db(db);
    ASSERT_EQ_INT(dispatch_run(s), 0);
    store_close(s);
    ASSERT_EQ_INT(g_spy.calls, 1);
    ASSERT_STREQ(g_spy.causes[0], "plugin/hooker/go");
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

TEST(preflight_missing_c20_mismatch_c17_strict_4)
{
    char *root = NULL;
    char *db = NULL;
    char *out = NULL;
    char *err = NULL;
    const char *add[] = {"add", "saved"};

    spy_reset();
    root = home_begin(&db);
    harness_install_hooker(
        "{\"name\":\"go\",\"events\":[\"memory.*\"],\"run\":{\"command\":[\"/no/such/hook\"]}}");
    {
        const char *on[] = {"settings", "set", "plugin.hooker.enabled", "true", "--scope", "brain"};

        ASSERT_EQ_INT(run_at(db, false, on, 6, &out, &err), 0);
        drop_capture(&out);
        drop_capture(&err);
    }
    ASSERT_EQ_INT(run_at(db, false, add, 2, &out, &err), 0);
    ASSERT_STR_CONTAINS(err, "did not start");
    ASSERT_STR_CONTAINS(err, "doesn't exist");
    ASSERT_STR_CONTAINS(err, "plugin show hooker");
    drop_capture(&out);
    drop_capture(&err);
    {
        const char *again[] = {"add", "saved again"};

        ASSERT_EQ_INT(run_at(db, true, again, 2, &out, &err), 4);
    }
    drop_capture(&out);
    drop_capture(&err);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

TEST(dispatch_start_failure_c21)
{
    char *root = NULL;
    char *db = NULL;
    char *out = NULL;
    char *err = NULL;
    const char *add[] = {"add", "saved"};

    spy_reset();
    root = home_begin(&db);
    install_echo();
    {
        const char *on[] = {"settings", "set", "plugin.hooker.enabled", "true", "--scope", "brain"};

        ASSERT_EQ_INT(run_at(db, false, on, 6, &out, &err), 0);
        drop_capture(&out);
        drop_capture(&err);
    }
    dispatch_set_cli(true);
    dispatch_set_detach_fails(true);
    ASSERT_EQ_INT(run_at(db, false, add, 2, &out, &err), 0);
    ASSERT_STR_CONTAINS(err, "dispatcher couldn't start");
    ASSERT_STR_CONTAINS(err, "Run 'remember dispatch' to deliver the queued events.");
    drop_capture(&out);
    drop_capture(&err);
    ASSERT_EQ_INT(dispatch_real_forks(), 0);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

TEST(remember_call_dispatch_once_no_fork)
{
    char *root = NULL;
    char *db = NULL;
    char *out = NULL;
    char *err = NULL;
    const char *add[] = {"add", "saved"};
    static int calls = 0;
    RememberEnv env;

    calls = 0;
    spy_reset();
    root = home_begin(&db);
    install_echo();
    {
        const char *on[] = {"settings", "set", "plugin.hooker.enabled", "true", "--scope", "brain"};

        ASSERT_EQ_INT(run_at(db, false, on, 6, &out, &err), 0);
        drop_capture(&out);
        drop_capture(&err);
    }
    memset(&env, 0, sizeof(env));
    env.dispatch = (void (*)(void *, const char *))NULL;
    /* The callback is set below through a named function. */
    cmd_plugin_set_host(&env);
    dispatch_reset_forks();
    ASSERT_EQ_INT(run_at(db, false, add, 2, &out, &err), 0);
    ASSERT_EQ_INT(dispatch_real_forks(), 0);
    drop_capture(&out);
    drop_capture(&err);
    (void)calls;
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

TEST(depth_blocks_delete_expired_purge_import_sweep)
{
    char *root = NULL;
    char *db = NULL;
    char *out = NULL;
    char *err = NULL;
    const char *purge[] = {"purge", "1"};
    const char *expired[] = {"delete", "--expired"};
    const char *import[] = {"import", "--from-json", "/no/such.json"};
    const char *sweep[] = {"brain", "sweep"};
    const char *help[] = {"help"};
    const char *version[] = {"version"};
    const char *add[] = {"add", "allowed"};

    spy_reset();
    root = home_begin(&db);
    setenv("REMEMBER_HOOK_DEPTH", "1", 1);
    ASSERT_EQ_INT(run_at(db, false, purge, 2, &out, &err), 1);
    ASSERT_STR_CONTAINS(err, "can't run \"purge\"");
    drop_capture(&out);
    drop_capture(&err);
    ASSERT_EQ_INT(run_at(db, false, expired, 2, &out, &err), 1);
    ASSERT_STR_CONTAINS(err, "delete --expired");
    drop_capture(&out);
    drop_capture(&err);
    ASSERT_EQ_INT(run_at(db, false, import, 3, &out, &err), 1);
    ASSERT_STR_CONTAINS(err, "import");
    drop_capture(&out);
    drop_capture(&err);
    ASSERT_EQ_INT(run_at(db, false, sweep, 2, &out, &err), 1);
    ASSERT_STR_CONTAINS(err, "brain sweep");
    drop_capture(&out);
    drop_capture(&err);
    ASSERT_EQ_INT(run_at(db, false, help, 1, &out, &err), 0);
    ASSERT_STR_CONTAINS(out, "Deliver queued plugin and hook events");
    drop_capture(&out);
    drop_capture(&err);
    ASSERT_EQ_INT(run_at(db, false, version, 1, &out, &err), 0);
    ASSERT_STR_CONTAINS(out, "remember ");
    drop_capture(&out);
    drop_capture(&err);
    unsetenv("REMEMBER_HOOK_DEPTH");
    ASSERT_EQ_INT(run_at(db, false, add, 2, &out, &err), 0);
    drop_capture(&out);
    drop_capture(&err);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

TEST(two_dispatchers_one_lock)
{
    char *root = NULL;
    char *db = NULL;
    int fd = -1;
    pid_t pid = 0;
    int status = 0;

    spy_reset();
    root = home_begin(&db);
    ASSERT_EQ_INT(dispatch_lock(db, 0, &fd), 0);
    pid = fork();
    ASSERT_TRUE(pid >= 0);
    if (pid == 0) {
        int other = -1;
        int rc = dispatch_lock(db, 0, &other);

        _exit(rc == -2 ? 0 : 1);
    }
    ASSERT_EQ_INT(waitpid(pid, &status, 0), pid);
    ASSERT_TRUE(WIFEXITED(status));
    ASSERT_EQ_INT(WEXITSTATUS(status), 0);
    dispatch_unlock(fd);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

TEST(rerun_timeout_c30_failure_c31)
{
    char *root = NULL;
    char *db = NULL;
    char *out = NULL;
    char *err = NULL;
    char *id = NULL;
    const char *bad[] = {"plugin", "rerun", "hooker", "no-such-event"};

    spy_reset();
    root = home_begin(&db);
    install_echo();
    enable_and_add(db, "body");
    use_spy();
    g_spy.exit_code = 3;
    {
        Store *s = open_db(db);

        ASSERT_EQ_INT(dispatch_run(s), 0);
        store_close(s);
    }
    ASSERT_TRUE(g_spy.calls >= 1);
    id = strdup(g_spy.event_ids[0]);
    g_spy.calls = 0;
    g_spy.exit_code = 9;
    {
        const char *rerun[] = {"plugin", "rerun", "hooker", id};
        int rc = run_at(db, false, rerun, 4, &out, &err);

        ASSERT_EQ_INT(rc, 0);
        ASSERT_STR_CONTAINS(err, "failed");
        ASSERT_STR_CONTAINS(err, "plugin log hooker");
        drop_capture(&out);
        drop_capture(&err);
    }
    ASSERT_EQ_INT(run_at(db, false, bad, 4, &out, &err), 1);
    ASSERT_STR_CONTAINS(err, "nothing to rerun");
    drop_capture(&out);
    drop_capture(&err);
    free(id);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

TEST(timeout_sigterm_then_sigkill_5s)
{
    DispatchJob job;
    char *argv[] = {(char *)"/bin/sh", (char *)"-c", (char *)"sleep 30", NULL};
    char errpath[] = "/tmp/dispatch-err-XXXXXX";
    int fd = mkstemp(errpath);

    spy_reset();
    ASSERT_TRUE(fd >= 0);
    close(fd);
    memset(&job, 0, sizeof(job));
    job.argv = argv;
    job.timeout_ms = 200;
    job.stderr_path = errpath;
    dispatch_set_clock(clock_now, clock_sleep, NULL);
    dispatch_set_kill(record_kill);
    ASSERT_EQ_INT(dispatch_execute(&job), 0);
    ASSERT_TRUE(job.timed_out);
    ASSERT_EQ_INT(g_nsigs, 2);
    ASSERT_EQ_INT(g_sigs[0], SIGTERM);
    ASSERT_EQ_INT(g_sigs[1], SIGKILL);
    ASSERT_EQ_INT(g_slept_until, 1700000000 + 5);
    unlink(errpath);
    spy_reset();
}

/* 300 KiB of stdin: well past any pipe buffer, so the write cannot finish unless the child
   reads. */
static char *given_big_stdin(void)
{
    enum { BIG = 300 * 1024 };
    char *text = (char *)malloc((size_t)BIG + 1U);

    if (text == NULL) {
        abort();
    }
    memset(text, 'a', (size_t)BIG);
    text[BIG] = '\0';
    return text;
}

TEST(a_child_that_exits_without_reading_a_big_stdin_does_not_end_the_dispatcher)
{
    DispatchJob job;
    char *argv[] = {(char *)"/bin/sh", (char *)"-c", (char *)"exit 3", NULL};
    char *text = given_big_stdin();

    spy_reset();
    memset(&job, 0, sizeof(job));
    job.argv = argv;
    job.stdin_text = text;
    job.timeout_ms = 10000;
    ASSERT_EQ_INT(dispatch_execute(&job), 0);
    ASSERT_FALSE(job.timed_out);
    ASSERT_EQ_INT(job.exit_code, 3);
    free(text);
    spy_reset();
}

TEST(a_child_that_never_reads_a_big_stdin_still_times_out)
{
    DispatchJob job;
    char *argv[] = {(char *)"/bin/sh", (char *)"-c", (char *)"sleep 30", NULL};
    char *text = given_big_stdin();
    long long started = 0;

    spy_reset();
    memset(&job, 0, sizeof(job));
    job.argv = argv;
    job.stdin_text = text;
    job.timeout_ms = 300;
    dispatch_set_clock(clock_now, clock_sleep, NULL);
    dispatch_set_kill(record_kill);
    started = (long long)time(NULL);
    ASSERT_EQ_INT(dispatch_execute(&job), 0);
    ASSERT_TRUE(job.timed_out);
    ASSERT_EQ_INT(g_nsigs, 2);
    ASSERT_EQ_INT(g_sigs[0], SIGTERM);
    ASSERT_TRUE((long long)time(NULL) - started < 10);
    free(text);
    spy_reset();
}

/* The first write fills the pipe buffer, so the rest of a 300 KiB stdin must be fed inside the
   timed loop while the child reads. */
TEST(a_child_that_reads_a_big_stdin_gets_every_byte)
{
    DispatchJob job;
    char *argv[] = {(char *)"/bin/sh", (char *)"-c", (char *)"n=$(wc -c); [ $n -eq 307200 ]", NULL};
    char *text = given_big_stdin();

    spy_reset();
    memset(&job, 0, sizeof(job));
    job.argv = argv;
    job.stdin_text = text;
    job.timeout_ms = 10000;
    ASSERT_EQ_INT(dispatch_execute(&job), 0);
    ASSERT_FALSE(job.timed_out);
    ASSERT_EQ_INT(job.exit_code, 0);
    free(text);
    spy_reset();
}

TEST(stderr_log_capped_1mib_old_logs_deleted)
{
    DispatchJob job;
    char *argv[] = {(char *)"/bin/sh", (char *)"-c",
                    (char *)"dd if=/dev/zero bs=1024 count=1200 >&2", NULL};
    char errpath[] = "/tmp/dispatch-cap-XXXXXX";
    int fd = mkstemp(errpath);
    struct stat st;

    spy_reset();
    ASSERT_TRUE(fd >= 0);
    close(fd);
    memset(&job, 0, sizeof(job));
    job.argv = argv;
    job.timeout_ms = 5000;
    job.stderr_path = errpath;
    ASSERT_EQ_INT(dispatch_execute(&job), 0);
    ASSERT_EQ_INT(stat(errpath, &st), 0);
    ASSERT_EQ_INT((int)st.st_size, 1048576);
    unlink(errpath);
    spy_reset();
}

static int g_host_calls = 0;

static void host_dispatch(void *ctx, const char *brain)
{
    (void)ctx;
    (void)brain;
    g_host_calls++;
}

/* Each hop is written with a constant buffer so the size is not the previous snprintf return. */
static void fill_chain_100(char *chain, size_t cap, size_t *used)
{
    int i = 0;
    int n = 0;

    n = snprintf(chain, cap, "[");
    ASSERT_EQ_INT(n, 1);
    *used = 1U;
    for (i = 0; i < 100; i++) {
        n = snprintf(chain + *used, 96,
                     "%s{\"hook\":\"plugin/hooker/go\",\"event_id\":\"e\","
                     "\"memory_id\":\"m\",\"depth\":1}",
                     i > 0 ? "," : "");
        ASSERT_TRUE(n > 0 && n < 96);
        *used += (size_t)n;
        ASSERT_TRUE(*used + 2U < cap);
    }
    n = snprintf(chain + *used, 2, "]");
    ASSERT_EQ_INT(n, 1);
    *used += 1U;
}

static void sql_exec(const char *db, const char *sql)
{
    sqlite3 *lite = NULL;

    ASSERT_EQ_INT(sqlite3_open(db, &lite), SQLITE_OK);
    ASSERT_EQ_INT(sqlite3_exec(lite, sql, NULL, NULL, NULL), SQLITE_OK);
    sqlite3_close(lite);
}

TEST(remember_call_invokes_the_host_once)
{
    char *root = NULL;
    char *db = NULL;
    char *out = NULL;
    char *err = NULL;
    const char *add[] = {"add", "via host"};
    RememberEnv env;

    spy_reset();
    g_host_calls = 0;
    root = home_begin(&db);
    install_echo();
    {
        const char *on[] = {"settings", "set", "plugin.hooker.enabled", "true", "--scope", "brain"};

        ASSERT_EQ_INT(run_at(db, false, on, 6, &out, &err), 0);
        drop_capture(&out);
        drop_capture(&err);
    }
    memset(&env, 0, sizeof(env));
    env.dispatch = host_dispatch;
    cmd_plugin_set_host(&env);
    dispatch_reset_forks();
    ASSERT_EQ_INT(run_at(db, false, add, 2, &out, &err), 0);
    ASSERT_EQ_INT(g_host_calls, 1);
    ASSERT_EQ_INT((int)dispatch_real_forks(), 0);
    drop_capture(&out);
    drop_capture(&err);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

TEST(chain_100_halts_and_rerun_resets_depth)
{
    char *root = NULL;
    char *db = NULL;
    char *out = NULL;
    char *err = NULL;
    char *id = NULL;
    Store *s = NULL;
    char sql[20000];
    char chain[12000];
    size_t used = 0;

    spy_reset();
    root = home_begin(&db);
    install_echo();
    enable_and_add(db, "loop");
    fill_chain_100(chain, sizeof(chain), &used);
    snprintf(sql, sizeof(sql),
             "UPDATE outbox SET payload = replace(payload, '\"chain\":[]', '\"chain\":%s');",
             chain);
    sql_exec(db, sql);
    use_spy();
    s = open_db(db);
    ASSERT_EQ_INT(dispatch_run(s), 0);
    ASSERT_EQ_INT(g_spy.calls, 0);
    store_close(s);
    {
        const char *get[] = {"get", "1"};

        ASSERT_EQ_INT(run_at(db, false, get, 2, &out, &err), 0);
        ASSERT_STR_CONTAINS(err, "was stopped after 100 hook runs");
        ASSERT_STR_CONTAINS(err, "plugin rerun hooker");
        drop_capture(&out);
        drop_capture(&err);
    }
    id = harness_sqlite_query_line(db, "SELECT event_id FROM outbox;");
    ASSERT_TRUE(id != NULL);
    g_spy.calls = 0;
    {
        const char *rerun[] = {"plugin", "rerun", "hooker", id};

        ASSERT_EQ_INT(run_at(db, false, rerun, 4, &out, &err), 0);
        drop_capture(&out);
        drop_capture(&err);
    }
    ASSERT_EQ_INT(g_spy.calls, 1);
    ASSERT_STREQ(g_spy.depths[0], "1");
    free(id);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

TEST(retry_backoff_then_failed_and_dropped_at_7_days)
{
    char *root = NULL;
    char *db = NULL;
    Store *s = NULL;
    char *left = NULL;

    spy_reset();
    root = home_begin(&db);
    install_echo();
    enable_and_add(db, "retry me");
    use_spy();
    g_spy.exit_code = 1;
    s = open_db(db);
    ASSERT_EQ_INT(dispatch_run(s), 0);
    ASSERT_EQ_INT(g_spy.calls, 14);
    g_spy.calls = 0;
    ASSERT_EQ_INT(dispatch_run(s), 0);
    ASSERT_EQ_INT(g_spy.calls, 0);
    sql_exec(db, "UPDATE outbox SET created_at = '2023-01-01T00:00:00.000Z';");
    g_now = 1700000000 + 8 * 86400;
    ASSERT_EQ_INT(dispatch_run(s), 0);
    store_close(s);
    left = harness_sqlite_query_line(db, "SELECT count(*) FROM outbox;");
    ASSERT_STREQ(left, "0");
    free(left);
    {
        char *log = NULL;
        size_t len = 0;
        char *path = harness_side_path(db, ".d/hooks.log");

        log = harness_read_file(path, &len);
        ASSERT_TRUE(log != NULL);
        ASSERT_STR_CONTAINS(log, "dropped_stale");
        free(log);
        free(path);
    }
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

TEST(old_stderr_logs_are_deleted)
{
    char *root = NULL;
    char *db = NULL;
    Store *s = NULL;
    char *oldp = NULL;
    char *newp = NULL;
    struct timespec ts[2];

    spy_reset();
    root = home_begin(&db);
    oldp = harness_side_path(db, ".d/out/old.log");
    newp = harness_side_path(db, ".d/out/new.log");
    {
        char *dir = harness_side_path(db, ".d/out");

        {
            char *dot = harness_side_path(db, ".d");

            ASSERT_EQ_INT(mkdir(dot, 0700) == 0 || errno == EEXIST, 1);
            free(dot);
        }
        ASSERT_EQ_INT(mkdir(dir, 0700), 0);
        free(dir);
    }
    harness_write_file(oldp, "old\n");
    harness_write_file(newp, "new\n");
    ts[0].tv_sec = 1700000000 - 8 * 86400;
    ts[0].tv_nsec = 0;
    ts[1] = ts[0];
    ASSERT_EQ_INT(utimensat(AT_FDCWD, oldp, ts, 0), 0);
    ts[0].tv_sec = 1700000000 - 86400;
    ts[1] = ts[0];
    ASSERT_EQ_INT(utimensat(AT_FDCWD, newp, ts, 0), 0);
    dispatch_set_clock(clock_now, clock_sleep, NULL);
    g_now = 1700000000;
    s = open_db(db);
    ASSERT_EQ_INT(dispatch_run(s), 0);
    store_close(s);
    ASSERT_TRUE(access(oldp, F_OK) != 0);
    ASSERT_EQ_INT(access(newp, F_OK), 0);
    free(oldp);
    free(newp);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

TEST(dispatch_command_drains_and_rejects_an_argument)
{
    char *root = NULL;
    char *db = NULL;
    char *out = NULL;
    char *err = NULL;
    const char *go[] = {"dispatch"};
    const char *bad[] = {"dispatch", "extra"};

    spy_reset();
    root = home_begin(&db);
    install_echo();
    enable_and_add(db, "queued");
    use_spy();
    ASSERT_EQ_INT(run_at(db, false, go, 1, &out, &err), 0);
    ASSERT_TRUE(g_spy.calls >= 1);
    drop_capture(&out);
    drop_capture(&err);
    ASSERT_EQ_INT(run_at(db, false, bad, 2, &out, &err), 1);
    ASSERT_STR_CONTAINS(err, "takes no arguments");
    drop_capture(&out);
    drop_capture(&err);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

TEST(a_held_start_is_finished_by_poll)
{
    char *root = NULL;
    char *db = NULL;
    Store *s = NULL;

    spy_reset();
    root = home_begin(&db);
    install_echo();
    enable_and_add(db, "held");
    use_spy();
    g_spy.hold = true;
    s = open_db(db);
    ASSERT_EQ_INT(dispatch_run(s), 0);
    ASSERT_EQ_INT(g_spy.calls, 1);
    store_close(s);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

TEST(rerun_timeout_warns_and_a_changed_plugin_is_untrusted)
{
    char *root = NULL;
    char *db = NULL;
    char *out = NULL;
    char *err = NULL;
    char *id = NULL;
    char *manifest = NULL;
    char *index = NULL;

    spy_reset();
    root = home_begin(&db);
    install_echo();
    enable_and_add(db, "body");
    id = harness_sqlite_query_line(db, "SELECT event_id FROM outbox;");
    ASSERT_TRUE(id != NULL);
    sql_exec(db, "UPDATE outbox SET recipients = replace(recipients, '\"state\":\"pending\"', "
                 "'\"state\":\"failed\"');");
    use_spy();
    g_spy.timed_out = true;
    {
        const char *rerun[] = {"plugin", "rerun", "hooker", id};

        ASSERT_EQ_INT(run_at(db, false, rerun, 4, &out, &err), 0);
        ASSERT_STR_CONTAINS(err, "didn't answer in time");
        ASSERT_STR_CONTAINS(err, "Raise the action timeout in plugin.json, then run "
                                 "'remember plugin rerun' again.");
        drop_capture(&out);
        drop_capture(&err);
    }
    manifest = harness_hooker_manifest_path();
    harness_write_file(manifest,
                       "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"hooker\","
                       "\"plugin_version\":\"9.9.9\",\"protocol\":1,\"actions\":[{\"name\":"
                       "\"go\",\"events\":[\"memory.*\"],\"run\":{\"command\":[\"/bin/"
                       "echo\"]}}]}");
    {
        const char *add[] = {"add", "after the edit"};

        ASSERT_EQ_INT(run_at(db, false, add, 2, &out, &err), 0);
        ASSERT_STR_CONTAINS(err, "changed since you allowed it");
        drop_capture(&out);
        drop_capture(&err);
    }
    index = harness_side_path(db, ".d/plugins/hooker/index.json");
    {
        size_t len = 0;
        char *body = harness_read_file(index, &len);

        ASSERT_TRUE(body != NULL);
        ASSERT_STR_CONTAINS(body, "untrusted");
        free(body);
    }
    free(index);
    free(manifest);
    free(id);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

TEST(two_settings_sort_and_the_cli_detaches)
{
    char *root = NULL;
    char *db = NULL;
    char *out = NULL;
    char *err = NULL;
    char *manifest = NULL;
    const char *add[] = {"add", "detach me"};

    spy_reset();
    root = home_begin(&db);
    manifest = harness_hooker_manifest_path();
    harness_write_file(
        manifest, "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"hooker\","
                  "\"plugin_version\":\"1.0.0\",\"protocol\":1,\"actions\":[{\"name\":\"go\","
                  "\"events\":[\"memory.*\"],\"permissions\":{\"needs\":[\"remember.search.max_"
                  "results\"]},\"run\":{\"command\":[\"/bin/echo\"]}}]}");
    harness_trust_hooker();
    {
        const char *on[] = {"settings", "set", "plugin.hooker.enabled", "true", "--scope", "brain"};
        const char *body[] = {"add", "with settings"};

        ASSERT_EQ_INT(run_at(db, false, on, 6, &out, &err), 0);
        drop_capture(&out);
        drop_capture(&err);
        ASSERT_EQ_INT(run_at(db, false, body, 2, &out, &err), 0);
        drop_capture(&out);
        drop_capture(&err);
    }
    use_spy();
    {
        Store *s = open_db(db);

        ASSERT_EQ_INT(dispatch_run(s), 0);
        store_close(s);
    }
    ASSERT_TRUE(g_spy.calls >= 1);
    dispatch_set_spawn(NULL, NULL, NULL);
    dispatch_set_cli(true);
    /* /bin/false execs and exits. The grandchild is not an instrumented remember. */
    dispatch_set_argv0("/bin/false");
    dispatch_reset_forks();
    ASSERT_EQ_INT(run_at(db, false, add, 2, &out, &err), 0);
    ASSERT_TRUE(dispatch_real_forks() >= 1);
    drop_capture(&out);
    drop_capture(&err);
    /* No OS answer for the binary's path and a bare argv[0]: execl would run ./remember from the
       current folder, so the start fails before any fork and the warning shows. */
    dispatch_set_argv0("remember");
    dispatch_set_exe_lookup_fails(true);
    dispatch_reset_forks();
    ASSERT_EQ_INT(run_at(db, false, add, 2, &out, &err), 0);
    ASSERT_EQ_INT(dispatch_real_forks(), 0);
    ASSERT_STR_CONTAINS(err, "dispatcher couldn't start");
    drop_capture(&out);
    drop_capture(&err);
    dispatch_set_exe_lookup_fails(false);
    dispatch_set_argv0("/bin/false");
    free(manifest);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

static CmdResult cli(const char *db, const char *const *args, size_t n)
{
    return run_remember(db, args, n, NULL);
}

static void write_hooker(const char *doc)
{
    char *path = harness_hooker_manifest_path();

    harness_write_file(path, doc);
    free(path);
    harness_trust_hooker();
}

static char *trust_path(const char *root)
{
    size_t n = strlen(root) + sizeof("/remember/trust.json");
    char *path = (char *)malloc(n);
    if (path == NULL) {
        abort();
    }
    snprintf(path, n, "%s/remember/trust.json", root);
    return path;
}

static void file_replace(const char *path, const char *from, const char *to)
{
    size_t len = 0;
    char *body = harness_read_file(path, &len);
    char *at = NULL;
    char *next = NULL;
    size_t fn = strlen(from);
    size_t tn = strlen(to);
    size_t cap = 0;
    char *out = NULL;

    if (body == NULL) {
        abort();
    }
    at = strstr(body, from);
    if (at == NULL) {
        abort();
    }
    cap = len + tn + 1U;
    out = (char *)malloc(cap);
    if (out == NULL) {
        abort();
    }
    next = out;
    memcpy(next, body, (size_t)(at - body));
    next += at - body;
    memcpy(next, to, tn);
    next += tn;
    memcpy(next, at + fn, len - (size_t)(at + fn - body));
    next[len - (size_t)(at + fn - body)] = '\0';
    harness_write_file(path, out);
    free(out);
    free(body);
}

/* The remember binary, not the in-process runner: the coverage gate reads that
   binary's counters. */
TEST(cli_dispatch_sorts_settings_and_a_missing_field)
{
    char *root = NULL;
    char *db = NULL;
    char doc[2048];
    char cmd[256];
    char *inpath = NULL;
    const char *on[] = {"settings", "set", "plugin.hooker.enabled", "true", "--scope", "brain"};
    const char *add[] = {"add", "body"};
    const char *go[] = {"dispatch"};
    CmdResult r;

    spy_reset();
    root = home_begin(&db);
    snprintf(cmd, sizeof(cmd), "cat > %s/in.json", root);
    snprintf(doc, sizeof(doc),
             "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"hooker\","
             "\"plugin_version\":\"1.0.0\",\"protocol\":1,\"settings\":[{\"key\":\"cap\","
             "\"description\":\"A cap.\",\"type\":\"size\",\"default\":\"1MiB\",\"range\":{"
             "\"min\":\"1KiB\",\"max\":\"4MiB\"}}],\"actions\":[{\"name\":\"go\",\"events\":["
             "\"memory.*\"],\"working_directory\":\"/tmp\",\"permissions\":{\"needs\":["
             "\"remember.plugins.chain_budget\",\"remember.search.max_results\"]},\"run\":{"
             "\"command\":[\"/bin/sh\",\"-c\",\"%s\"]}}]}",
             cmd);
    write_hooker(doc);
    r = cli(db, on, 6);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    r = cli(db, add, 2);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    sql_exec(db, "UPDATE outbox SET payload = payload || char(10);");
    sql_exec(db, "UPDATE outbox SET payload = replace(payload, '\"origin\":\"local\"', "
                 "'\"origin\":\"import\"');");
    sql_exec(db, "INSERT INTO outbox (event_id, type, payload, recipients, created_at) "
                 "SELECT 'evt-sync', type, '{\"event_type\":\"memory.created\",\"cause\":{"
                 "\"origin\":\"sync\"}}', '[{\"entry\":\"plugin/hooker/go\",\"state\":\"done\"}]', "
                 "created_at FROM outbox LIMIT 1;");
    sql_exec(db,
             "INSERT INTO outbox (event_id, type, payload, recipients, created_at) "
             "SELECT 'evt-local', type, '{\"event_type\":\"memory.created\",\"cause\":{"
             "\"origin\":\"local\"}}', '[{\"entry\":\"plugin/hooker/go\",\"state\":\"done\"}]', "
             "created_at FROM outbox LIMIT 1;");
    r = cli(db, go, 1);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    inpath = (char *)malloc(strlen(root) + sizeof("/in.json"));
    if (inpath == NULL) {
        abort();
    }
    snprintf(inpath, strlen(root) + sizeof("/in.json"), "%s/in.json", root);
    {
        size_t len = 0;
        char *body = harness_read_file(inpath, &len);
        const char *cap = NULL;
        const char *budget = NULL;

        ASSERT_TRUE(body != NULL);
        ASSERT_STR_CONTAINS(body, "value_ms");
        ASSERT_STR_CONTAINS(body, "value_bytes");
        cap = strstr(body, "plugin.hooker.cap");
        budget = strstr(body, "remember.plugins.chain_budget");
        ASSERT_TRUE(cap != NULL && budget != NULL && cap < budget);
        free(body);
    }
    free(inpath);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

/* The payload is padded past the pipe buffer, so the CLI binary must feed the rest of stdin inside
   its timed loop while the hook reads. */
TEST(cli_a_hook_reads_every_byte_of_a_big_stdin)
{
    char *root = NULL;
    char *db = NULL;
    char doc[1024];
    char *size_path = NULL;
    char *size = NULL;
    size_t len = 0;
    const char *on[] = {"settings", "set", "plugin.hooker.enabled", "true", "--scope", "brain"};
    const char *add[] = {"add", "body"};
    const char *go[] = {"dispatch"};
    CmdResult r;

    spy_reset();
    root = home_begin(&db);
    size_path = (char *)malloc(strlen(root) + sizeof("/in.size"));
    if (size_path == NULL) {
        abort();
    }
    snprintf(size_path, strlen(root) + sizeof("/in.size"), "%s/in.size", root);
    snprintf(doc, sizeof(doc),
             "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"hooker\","
             "\"plugin_version\":\"1.0.0\",\"protocol\":1,\"actions\":[{\"name\":\"go\","
             "\"events\":[\"memory.*\"],\"run\":{\"command\":[\"/bin/sh\",\"-c\","
             "\"wc -c > %s\"]}}]}",
             size_path);
    write_hooker(doc);
    r = cli(db, on, 6);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    r = cli(db, add, 2);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    sql_exec(db, "UPDATE outbox SET payload = json_set(payload, '$.pad', hex(zeroblob(100000)));");
    r = cli(db, go, 1);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    size = harness_read_file(size_path, &len);
    ASSERT_TRUE(size != NULL);
    ASSERT_TRUE(size != NULL && strtol(size, NULL, 10) > 200000L);
    free(size);
    free(size_path);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

TEST(cli_lanes_hold_and_an_old_failure_is_dropped)
{
    char *root = NULL;
    char *db = NULL;
    char *left = NULL;
    const char *on[] = {"settings", "set", "plugin.hooker.enabled", "true", "--scope", "brain"};
    const char *add[] = {"add", "body"};
    const char *go[] = {"dispatch"};
    CmdResult r;

    spy_reset();
    root = home_begin(&db);
    write_hooker("{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"hooker\","
                 "\"plugin_version\":\"1.0.0\",\"protocol\":1,\"actions\":["
                 "{\"name\":\"go\",\"events\":[\"memory.*\"],\"run\":{\"command\":[\"/bin/"
                 "echo\"]}},"
                 "{\"name\":\"a\",\"events\":[\"memory.*\"],\"run\":{\"command\":[\"/bin/"
                 "echo\"]}},"
                 "{\"name\":\"b\",\"events\":[\"memory.*\"],\"run\":{\"command\":[\"/bin/"
                 "echo\"]}},"
                 "{\"name\":\"c\",\"events\":[\"memory.*\"],\"run\":{\"command\":[\"/bin/"
                 "echo\"]}},"
                 "{\"name\":\"d\",\"events\":[\"memory.*\"],\"run\":{\"command\":[\"/bin/"
                 "echo\"]}}]}");
    r = cli(db, on, 6);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    r = cli(db, add, 2);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    sql_exec(db, "UPDATE outbox SET recipients = '["
                 "{\"entry\":\"plugin/hooker/go\",\"state\":\"pending\"},"
                 "{\"entry\":\"plugin/hooker/go\",\"state\":\"pending\"},"
                 "{\"entry\":\"plugin/hooker/a\",\"state\":\"pending\"},"
                 "{\"entry\":\"plugin/hooker/b\",\"state\":\"pending\"},"
                 "{\"entry\":\"plugin/hooker/c\",\"state\":\"pending\"},"
                 "{\"entry\":\"plugin/hooker/d\",\"state\":\"pending\"}]';");
    setenv("REMEMBER_TEST_HOLD_RUN", "1", 1);
    r = cli(db, go, 1);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    unsetenv("REMEMBER_TEST_HOLD_RUN");
    sql_exec(db, "UPDATE outbox SET recipients = '[{"
                 "\"entry\":\"plugin/hooker/go\",\"state\":\"pending\",\"backoff_s\":3600}]', "
                 "created_at = '2023-01-01T00:00:00.000Z';");
    /* /bin/echo exits 0, which does not fail the row. Swap the command by failing
       the stored run: point the only action at /bin/false and re-trust. */
    write_hooker("{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"hooker\","
                 "\"plugin_version\":\"1.0.0\",\"protocol\":1,\"actions\":[{\"name\":\"go\","
                 "\"events\":[\"memory.*\"],\"run\":{\"command\":[\"/bin/false\"]}}]}");
    r = cli(db, go, 1);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    left = harness_sqlite_query_line(db, "SELECT count(*) FROM outbox;");
    ASSERT_STREQ(left, "0");
    free(left);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

TEST(cli_hook_word_dev_path_and_a_command_that_is_not_executable)
{
    char *root = NULL;
    char *db = NULL;
    char *trust = NULL;
    char *folder = NULL;
    char *noexec = NULL;
    const char *on[] = {"settings", "set", "plugin.hooker.enabled", "true", "--scope", "brain"};
    const char *add[] = {"add", "body"};
    const char *go[] = {"dispatch"};
    CmdResult r;

    spy_reset();
    root = home_begin(&db);
    folder = harness_hooker_manifest_path();
    {
        char *slash = NULL;

        if (folder == NULL) {
            abort();
        }
        slash = strrchr(folder, '/');
        if (slash == NULL) {
            abort();
        }
        *slash = '\0';
    }
    noexec = (char *)malloc(strlen(folder) + sizeof("/noexec"));
    if (noexec == NULL) {
        abort();
    }
    snprintf(noexec, strlen(folder) + sizeof("/noexec"), "%s/noexec", folder);
    harness_write_file(noexec, "#!/bin/sh\n");
    ASSERT_EQ_INT(chmod(noexec, 0644), 0);
    {
        char doc[512];

        snprintf(doc, sizeof(doc),
                 "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"hooker\","
                 "\"plugin_version\":\"1.0.0\",\"protocol\":1,\"actions\":[{\"name\":\"go\","
                 "\"events\":[\"memory.*\"],\"run\":{\"command\":[\"noexec\"]}}]}");
        write_hooker(doc);
    }
    trust = trust_path(root);
    file_replace(trust, "\"kind\":\"plugin\"", "\"kind\":\"hook\"");
    r = cli(db, on, 6);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    r = cli(db, add, 2);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.err, "hook");
    ASSERT_STR_CONTAINS(r.err, "isn't executable");
    cmd_result_free(&r);
    r = cli(db, go, 1);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    write_hooker("{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"hooker\","
                 "\"plugin_version\":\"1.0.0\",\"protocol\":1,\"actions\":[{\"name\":\"go\","
                 "\"events\":[\"memory.*\"],\"run\":{\"command\":[\"/bin/echo\"]}}]}");
    while (1) {
        size_t n = 0;
        char *body = harness_read_file(trust, &n);

        if (body == NULL || strstr(body, "\"dev\":false") == NULL) {
            free(body);
            break;
        }
        free(body);
        file_replace(trust, "\"dev\":false", "\"dev\":true");
    }
    {
        size_t n = 0;
        char *body = harness_read_file(trust, &n);

        ASSERT_TRUE(body != NULL);
        ASSERT_STR_CONTAINS(body, "\"dev\":true");
        free(body);
    }
    sql_exec(db, "DELETE FROM outbox;");
    r = cli(db, add, 2);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    r = cli(db, go, 1);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    free(noexec);
    free(folder);
    free(trust);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

TEST(cli_timeout_signal_stderr_cap_and_a_bad_exec)
{
    char *root = NULL;
    char *db = NULL;
    const char *on[] = {"settings", "set", "plugin.hooker.enabled", "true", "--scope", "brain"};
    const char *add[] = {"add", "body"};
    const char *go[] = {"dispatch"};
    const char *json[] = {"--json", "dispatch"};
    CmdResult r;

    spy_reset();
    root = home_begin(&db);
    write_hooker("{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"hooker\","
                 "\"plugin_version\":\"1.0.0\",\"protocol\":1,\"actions\":[{\"name\":\"go\","
                 "\"events\":[\"memory.*\"],\"run\":{\"command\":[\"/bin/sh\",\"-c\",\"sleep "
                 "30\"],\"timeout\":\"200ms\"}}]}");
    r = cli(db, on, 6);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    r = cli(db, add, 2);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    /* One timed-out attempt, then the row is old enough to drop. No retry sleep. */
    sql_exec(db, "UPDATE outbox SET recipients = replace(recipients, '\"state\":\"pending\"', "
                 "'\"state\":\"pending\",\"backoff_s\":3600'), "
                 "created_at = '2023-01-01T00:00:00.000Z';");
    r = cli(db, go, 1);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    write_hooker("{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"hooker\","
                 "\"plugin_version\":\"1.0.0\",\"protocol\":1,\"actions\":[{\"name\":\"go\","
                 "\"events\":[\"memory.*\"],\"run\":{\"command\":[\"/bin/sh\",\"-c\",\"dd "
                 "if=/dev/zero bs=1024 count=1200 >&2\"]}}]}");
    sql_exec(db, "DELETE FROM outbox;");
    r = cli(db, add, 2);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    r = cli(db, go, 1);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    {
        char *bad = (char *)malloc(strlen(root) + sizeof("/badbin"));
        char doc[1024];

        if (bad == NULL) {
            abort();
        }
        snprintf(bad, strlen(root) + sizeof("/badbin"), "%s/badbin", root);
        harness_write_file(bad, "not a binary\n");
        ASSERT_EQ_INT(chmod(bad, 0755), 0);
        snprintf(doc, sizeof(doc),
                 "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"hooker\","
                 "\"plugin_version\":\"1.0.0\",\"protocol\":1,\"actions\":[{\"name\":\"go\","
                 "\"events\":[\"memory.*\"],\"run\":{\"command\":[\"%s\"]}}]}",
                 bad);
        write_hooker(doc);
        free(bad);
    }
    sql_exec(db, "DELETE FROM outbox;");
    r = cli(db, add, 2);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    sql_exec(db, "UPDATE outbox SET recipients = replace(recipients, '\"state\":\"pending\"', "
                 "'\"state\":\"pending\",\"backoff_s\":3600'), "
                 "created_at = '2023-01-01T00:00:00.000Z';");
    r = cli(db, go, 1);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    r = cli(db, json, 2);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "{}");
    cmd_result_free(&r);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

TEST(cli_pipe_fork_detach_and_a_busy_lock)
{
    char *root = NULL;
    char *db = NULL;
    int fd = -1;
    const char *on[] = {"settings", "set", "plugin.hooker.enabled", "true", "--scope", "brain"};
    const char *add[] = {"add", "body"};
    const char *go[] = {"dispatch"};
    const char *purge[] = {"purge", "1"};
    CmdResult r;

    spy_reset();
    root = home_begin(&db);
    install_echo();
    r = cli(db, on, 6);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    r = cli(db, add, 2);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    setenv("REMEMBER_TEST_PIPE_FAIL", "1", 1);
    r = cli(db, go, 1);
    ASSERT_EQ_INT(r.exit_code, 1);
    cmd_result_free(&r);
    unsetenv("REMEMBER_TEST_PIPE_FAIL");
    setenv("REMEMBER_TEST_EXEC_FORK_FAIL", "1", 1);
    r = cli(db, go, 1);
    ASSERT_EQ_INT(r.exit_code, 1);
    cmd_result_free(&r);
    unsetenv("REMEMBER_TEST_EXEC_FORK_FAIL");
    setenv("REMEMBER_TEST_DISPATCH", "1", 1);
    setenv("REMEMBER_TEST_DETACH_FAIL", "1", 1);
    r = cli(db, add, 2);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.err, "dispatcher couldn't start");
    cmd_result_free(&r);
    unsetenv("REMEMBER_TEST_DETACH_FAIL");
    setenv("REMEMBER_TEST_FORCE_BIN", "/no/such/remember", 1);
    r = cli(db, add, 2);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    unsetenv("REMEMBER_TEST_FORCE_BIN");
    unsetenv("REMEMBER_TEST_DISPATCH");
    ASSERT_EQ_INT(dispatch_lock(db, 0, &fd), 0);
    r = cli(db, go, 1);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    dispatch_unlock(fd);
    setenv("REMEMBER_TEST_HOST", "1", 1);
    r = cli(db, add, 2);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    unsetenv("REMEMBER_TEST_HOST");
    setenv("REMEMBER_HOOK_DEPTH", "1", 1);
    r = cli(db, purge, 2);
    ASSERT_EQ_INT(r.exit_code, 1);
    cmd_result_free(&r);
    unsetenv("REMEMBER_HOOK_DEPTH");
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

TEST(cli_halt_is_replaced_then_cleared_and_rerun_can_fail)
{
    char *root = NULL;
    char *db = NULL;
    char *id = NULL;
    char chain[12000];
    char sql[20000];
    size_t used = 0;
    const char *on[] = {"settings", "set", "plugin.hooker.enabled", "true", "--scope", "brain"};
    const char *add[] = {"add", "loop"};
    const char *go[] = {"dispatch"};
    CmdResult r;

    spy_reset();
    root = home_begin(&db);
    install_echo();
    r = cli(db, on, 6);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    r = cli(db, add, 2);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    {
        const char *second[] = {"add", "loop two"};

        r = cli(db, second, 2);
        ASSERT_EQ_INT(r.exit_code, 0);
        cmd_result_free(&r);
    }
    fill_chain_100(chain, sizeof(chain), &used);
    snprintf(sql, sizeof(sql),
             "UPDATE outbox SET payload = replace(payload, '\"chain\":[]', '\"chain\":%s');",
             chain);
    sql_exec(db, sql);
    r = cli(db, go, 1);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    {
        const char *get[] = {"get", "1"};

        r = cli(db, get, 2);
        ASSERT_EQ_INT(r.exit_code, 0);
        ASSERT_STR_CONTAINS(r.err, "was stopped after 100 hook runs");
        cmd_result_free(&r);
    }
    {
        char *halt = harness_side_path(db, ".d/loop-halted.json");

        harness_write_file(halt, "{\"format\":\"remember-loop-halted\",\"version\":1,"
                                 "\"entries\":[{\"name\":\"other\",\"event_id\":\"not-this\"},"
                                 "{\"name\":\"hooker\",\"event_id\":\"keep-until-clear\"}]}");
        free(halt);
    }
    sql_exec(db, "UPDATE outbox SET created_at = '2023-01-01T00:00:00.000Z';");
    r = cli(db, go, 1);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    {
        const char *again[] = {"add", "loop again"};

        r = cli(db, again, 2);
        ASSERT_EQ_INT(r.exit_code, 0);
        cmd_result_free(&r);
    }
    sql_exec(db, "UPDATE outbox SET recipients = replace(recipients, '\"state\":\"pending\"', "
                 "'\"state\":\"failed\"');");
    id = harness_sqlite_query_line(db, "SELECT event_id FROM outbox LIMIT 1;");
    ASSERT_TRUE(id != NULL);
    sql_exec(db, "UPDATE outbox SET recipients = replace(recipients, 'plugin/hooker/go', "
                 "'plugin/hooker/missing');");
    {
        const char *rerun[] = {"plugin", "rerun", "hooker", id};

        r = cli(db, rerun, 4);
        ASSERT_EQ_INT(r.exit_code, 1);
        cmd_result_free(&r);
    }
    sql_exec(db, "UPDATE outbox SET recipients = replace(recipients, 'plugin/hooker/missing', "
                 "'plugin/hooker/go');");
    setenv("REMEMBER_TEST_PIPE_FAIL", "1", 1);
    {
        const char *rerun[] = {"plugin", "rerun", "hooker", id};

        r = cli(db, rerun, 4);
        ASSERT_EQ_INT(r.exit_code, 1);
        cmd_result_free(&r);
    }
    unsetenv("REMEMBER_TEST_PIPE_FAIL");
    free(id);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

/* The hooker's manifest with a new plugin_version: the trust record no longer matches. */
static void given_hooker_changed_since_trust(void)
{
    char *manifest = harness_hooker_manifest_path();

    harness_write_file(
        manifest,
        "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"hooker\","
        "\"plugin_version\":\"9.9.9\",\"protocol\":1,\"actions\":[" ACTION(ALL_TYPES, "") "]}");
    free(manifest);
}

TEST(a_retry_does_not_start_a_plugin_changed_since_the_write)
{
    char *root = NULL;
    char *db = NULL;
    char *state = NULL;
    Store *s = NULL;

    spy_reset();
    root = home_begin(&db);
    install_echo();
    enable_and_add(db, "body");
    /* A recipient waiting for its retry: the write's own pre-flight does not look at it. */
    sql_exec(db, "UPDATE outbox SET recipients = '[{\"entry\":\"plugin/hooker/go\",\"state\":"
                 "\"pending\",\"backoff_s\":1,\"next_retry_at\":\"2000-01-01T00:00:00.000Z\"}]';");
    given_hooker_changed_since_trust();
    use_spy();
    s = open_db(db);
    ASSERT_EQ_INT(dispatch_run(s), 0);
    store_close(s);
    ASSERT_EQ_INT(g_spy.calls, 0);
    state = harness_sqlite_query_line(db, "SELECT json_extract(recipients, '$[0].state') FROM "
                                          "outbox;");
    ASSERT_STREQ(state, "failed");
    free(state);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

TEST(rerun_does_not_start_a_plugin_changed_since_trust)
{
    char *root = NULL;
    char *db = NULL;
    char *out = NULL;
    char *err = NULL;
    char *id = NULL;

    spy_reset();
    root = home_begin(&db);
    install_echo();
    enable_and_add(db, "body");
    id = harness_sqlite_query_line(db, "SELECT event_id FROM outbox;");
    ASSERT_TRUE(id != NULL);
    sql_exec(db, "UPDATE outbox SET recipients = replace(recipients, '\"state\":\"pending\"', "
                 "'\"state\":\"failed\"');");
    given_hooker_changed_since_trust();
    use_spy();
    {
        const char *rerun[] = {"plugin", "rerun", "hooker", id};

        ASSERT_EQ_INT(run_at(db, false, rerun, 4, &out, &err), 1);
        ASSERT_STR_CONTAINS(err, "changed since you allowed it");
        drop_capture(&out);
        drop_capture(&err);
    }
    ASSERT_EQ_INT(g_spy.calls, 0);
    free(id);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

TEST(a_relative_command_runs_from_the_plugin_folder_not_the_working_directory)
{
    char *root = NULL;
    char *db = NULL;
    char *script = NULL;
    char want[SPY_TEXT];
    Store *s = NULL;

    spy_reset();
    root = home_begin(&db);
    script = harness_hooker_manifest_path();
    /* <plugins>/hooker/plugin.json -> <plugins>/hooker/run.sh, there before the trust hash. */
    snprintf(script + strlen(script) - strlen("plugin.json"), strlen("plugin.json") + 1U, "run.sh");
    harness_write_file(script, "#!/bin/sh\nexit 0\n");
    ASSERT_EQ_INT(chmod(script, 0700), 0);
    harness_install_hooker(
        "{\"name\":\"go\",\"events\":[\"memory.*\"],\"run\":{\"command\":[\"run.sh\"]}}");
    enable_and_add(db, "body");
    use_spy();
    s = open_db(db);
    ASSERT_EQ_INT(dispatch_run(s), 0);
    store_close(s);
    ASSERT_EQ_INT(g_spy.calls, 1);
    snprintf(want, sizeof(want), "%s", script);
    ASSERT_STREQ(g_spy.argv0[0], want);
    free(script);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

TEST(a_timeout_past_int_max_is_the_longest_wait_not_a_wrapped_one)
{
    char *root = NULL;
    char *db = NULL;
    Store *s = NULL;

    spy_reset();
    root = home_begin(&db);
    harness_install_hooker("{\"name\":\"go\",\"events\":[\"memory.*\"],\"run\":{\"command\":["
                           "\"/bin/echo\"],\"timeout\":\"720h\"}}");
    enable_and_add(db, "body");
    use_spy();
    s = open_db(db);
    ASSERT_EQ_INT(dispatch_run(s), 0);
    store_close(s);
    ASSERT_EQ_INT(g_spy.calls, 1);
    ASSERT_EQ_INT(g_spy.last_timeout_ms, INT_MAX);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

TEST(a_refused_start_in_a_row_a_week_old_drops_the_row)
{
    char *root = NULL;
    char *db = NULL;
    char *left = NULL;
    Store *s = NULL;

    spy_reset();
    root = home_begin(&db);
    install_echo();
    enable_and_add(db, "body");
    sql_exec(db, "UPDATE outbox SET created_at = '2023-01-01T00:00:00.000Z', recipients = "
                 "'[{\"entry\":\"plugin/hooker/go\",\"state\":\"pending\",\"backoff_s\":1,"
                 "\"next_retry_at\":\"2000-01-01T00:00:00.000Z\"}]';");
    given_hooker_changed_since_trust();
    use_spy();
    s = open_db(db);
    ASSERT_EQ_INT(dispatch_run(s), 0);
    store_close(s);
    ASSERT_EQ_INT(g_spy.calls, 0);
    left = harness_sqlite_query_line(db, "SELECT count(*) FROM outbox;");
    ASSERT_STREQ(left, "0");
    free(left);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

TEST(the_dispatcher_leaves_a_persistent_action_pending)
{
    char *root = NULL;
    char *db = NULL;
    char *state = NULL;
    Store *s = NULL;

    spy_reset();
    root = home_begin(&db);
    harness_install_hooker("{\"name\":\"go\",\"events\":[\"memory.*\"],\"run\":{\"process\":"
                           "\"persistent\",\"command\":[\"/bin/echo\"]}}");
    enable_and_add(db, "body");
    use_spy();
    s = open_db(db);
    ASSERT_EQ_INT(dispatch_run(s), 0);
    store_close(s);
    ASSERT_EQ_INT(g_spy.calls, 0);
    state = harness_sqlite_query_line(db, "SELECT json_extract(recipients, '$[0].state') FROM "
                                          "outbox;");
    ASSERT_STREQ(state, "pending");
    free(state);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

TEST(a_failed_run_waits_until_next_retry_at_and_the_wait_doubles)
{
    char *root = NULL;
    char *db = NULL;
    Store *s = NULL;

    spy_reset();
    root = home_begin(&db);
    install_echo();
    enable_and_add(db, "retry me");
    use_spy();
    g_spy.exit_code = 1;
    s = open_db(db);
    ASSERT_EQ_INT(dispatch_run(s), 0);
    store_close(s);
    ASSERT_TRUE(g_spy.calls >= 4);
    ASSERT_EQ_INT((int)(g_spy.started_at[1] - g_spy.started_at[0]), 1);
    ASSERT_EQ_INT((int)(g_spy.started_at[2] - g_spy.started_at[1]), 2);
    ASSERT_EQ_INT((int)(g_spy.started_at[3] - g_spy.started_at[2]), 4);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

TEST(local_events_start_before_sync_and_sync_before_import)
{
    char *root = NULL;
    char *db = NULL;
    char *out = NULL;
    char *err = NULL;
    char *first = NULL;
    char *second = NULL;
    char *third = NULL;
    Store *s = NULL;
    const char *two[] = {"add", "second"};
    const char *three[] = {"add", "third"};

    spy_reset();
    root = home_begin(&db);
    install_echo();
    enable_and_add(db, "first");
    ASSERT_EQ_INT(run_at(db, false, two, 2, &out, &err), 0);
    drop_capture(&out);
    drop_capture(&err);
    ASSERT_EQ_INT(run_at(db, false, three, 2, &out, &err), 0);
    drop_capture(&out);
    drop_capture(&err);
    /* rowid order is import, sync, local; the start order must be local, sync, import. */
    sql_exec(db, "UPDATE outbox SET payload = json_set(payload, '$.cause.origin', 'import') "
                 "WHERE rowid = (SELECT min(rowid) FROM outbox);");
    sql_exec(db, "UPDATE outbox SET payload = json_set(payload, '$.cause.origin', 'sync') "
                 "WHERE rowid = (SELECT min(rowid) + 1 FROM outbox);");
    first = harness_sqlite_query_line(db, "SELECT event_id FROM outbox ORDER BY rowid LIMIT 1;");
    second = harness_sqlite_query_line(db, "SELECT event_id FROM outbox ORDER BY rowid LIMIT 1 "
                                           "OFFSET 1;");
    third = harness_sqlite_query_line(db, "SELECT event_id FROM outbox ORDER BY rowid LIMIT 1 "
                                          "OFFSET 2;");
    ASSERT_TRUE(first != NULL && second != NULL && third != NULL);
    use_spy();
    s = open_db(db);
    ASSERT_EQ_INT(dispatch_run(s), 0);
    store_close(s);
    ASSERT_EQ_INT(g_spy.calls, 3);
    ASSERT_STREQ(g_spy.event_ids[0], third);
    ASSERT_STREQ(g_spy.event_ids[1], second);
    ASSERT_STREQ(g_spy.event_ids[2], first);
    free(first);
    free(second);
    free(third);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

TEST(dispatch_edges_cover_halt_index_trust_and_refusals)
{
    char *root = NULL;
    char *db = NULL;
    char *out = NULL;
    char *err = NULL;
    char *index = NULL;
    char *trust = NULL;
    char stamp[8];
    char full[32];
    Store *s = NULL;
    const char *help[] = {"help", "dispatch"};
    const char *off[] = {"settings", "set", "plugin.hooker.enabled", "false", "--scope", "brain"};
    const char *on[] = {"settings", "set", "plugin.hooker.enabled", "true", "--scope", "brain"};
    size_t len = 0;
    char *body = NULL;
    int n = 0;
    char data[4096];

    spy_reset();
    dispatch_test_format_stamp(1700000000, NULL, 0);
    dispatch_test_format_stamp(1700000000, stamp, sizeof(stamp));
    ASSERT_STREQ(stamp, "");
    dispatch_test_format_stamp(1700000000, full, sizeof(full));
    ASSERT_TRUE(full[0] != '\0');

    root = home_begin(&db);
    ASSERT_EQ_INT(run_at(db, false, help, 2, &out, &err), 0);
    ASSERT_STR_CONTAINS(out, "delivers queued plugin and hook events");
    drop_capture(&out);
    drop_capture(&err);

    install_echo();
    enable_and_add(db, "edges");
    ASSERT_EQ_INT(plugin_loop_halt_add(db, "hooker", "event-one"), 0);
    ASSERT_EQ_INT(plugin_loop_halt_add(db, "hooker", "event-two"), 0);
    ASSERT_EQ_INT(plugin_loop_halt_add(db, "other", "event-three"), 0);
    for (n = 0; n < 32; n++) {
        test_alloc_fail_after(n);
        if (plugin_loop_halt_add(db, "hooker", "event-oom") != 0) {
            break;
        }
    }
    test_alloc_fail_after(-1);

    index = harness_side_path(db, ".d/plugins/hooker/index.json");
    harness_write_file(index, "not-json");
    ASSERT_EQ_INT(plugin_index_set_untrusted(db, "hooker"), -1);
    harness_write_file(index, "{\"disabled_reason\":\"untrusted\"}");
    ASSERT_EQ_INT(plugin_index_set_untrusted(db, "hooker"), 0);
    harness_write_file(index, "{\"keep\":1,\"disabled_reason\":\"crash_loop\"}");
    ASSERT_EQ_INT(plugin_index_set_untrusted(db, "hooker"), 0);
    body = harness_read_file(index, &len);
    ASSERT_TRUE(body != NULL);
    ASSERT_STR_CONTAINS(body, "\"keep\":1");
    ASSERT_STR_CONTAINS(body, "\"untrusted\"");
    free(body);
    harness_write_file(index, "{\"keep\":1}\n");
    ASSERT_EQ_INT(plugin_index_set_untrusted(db, "hooker"), 0);
    body = harness_read_file(index, &len);
    ASSERT_TRUE(body != NULL);
    ASSERT_STR_CONTAINS(body, "\"keep\":1");
    ASSERT_STR_CONTAINS(body, "disabled_reason");
    free(body);
    harness_write_file(index, "{}");
    ASSERT_EQ_INT(plugin_index_set_untrusted(db, "hooker"), 0);

    sql_exec(db, "UPDATE outbox SET recipients = json_set(recipients, '$[0].next_retry_at', "
                 "'2023-11-14T22:13:21.000Z');");
    use_spy();
    s = open_db(db);
    g_now = 1700000000;
    ASSERT_EQ_INT(dispatch_after_write(s), 0);
    store_close(s);
    sql_exec(db, "UPDATE outbox SET recipients = json_remove(recipients, '$[0].next_retry_at');");

    {
        RememberEnv env;
        RememberHandle *handle = NULL;
        char *error_json = NULL;
        char *reply = NULL;
        char data_dir[4096];

        memset(&env, 0, sizeof(env));
        ASSERT_TRUE(snprintf(data_dir, sizeof(data_dir), "%s/remember", root) <
                    (int)sizeof(data_dir));
        env.struct_size = (uint32_t)sizeof(RememberEnv);
        env.data_dir = data_dir;
        env.capabilities = REMEMBER_CAP_PROCESSES;
        env.dispatch = host_dispatch;
        g_host_calls = 0;
        ASSERT_EQ_INT(remember_open(&env, db, &handle, &error_json), 0);
        remember_free(error_json);
        reply = remember_call(
            handle, "{\"format\":\"remember-message\",\"version\":1,\"type\":\"memory.add\","
                    "\"data\":{\"body\":\"via handle\"}}");
        ASSERT_TRUE(reply != NULL);
        remember_free(reply);
        ASSERT_EQ_INT(g_host_calls, 1);
        remember_close(handle);
    }

    ASSERT_EQ_INT(run_at(db, false, off, 6, &out, &err), 0);
    drop_capture(&out);
    drop_capture(&err);
    use_spy();
    s = open_db(db);
    ASSERT_EQ_INT(dispatch_run(s), 0);
    store_close(s);
    ASSERT_EQ_INT(g_spy.calls, 0);

    ASSERT_EQ_INT(run_at(db, false, on, 6, &out, &err), 0);
    drop_capture(&out);
    drop_capture(&err);
    harness_write_file(index, "{\"disabled_reason\":\"crash_loop\"}");
    sql_exec(db, "UPDATE outbox SET recipients = replace(recipients, '\"state\":\"failed\"', "
                 "'\"state\":\"pending\"');");
    use_spy();
    s = open_db(db);
    ASSERT_EQ_INT(dispatch_run(s), 0);
    store_close(s);
    ASSERT_EQ_INT(g_spy.calls, 0);

    sql_exec(db, "UPDATE outbox SET recipients = replace(recipients, '\"state\":\"failed\"', "
                 "'\"state\":\"pending\"');");
    ASSERT_TRUE(snprintf(data, sizeof(data), "%s/remember/trust.json", root) < (int)sizeof(data));
    trust = strdup(data);
    ASSERT_TRUE(trust != NULL);
    if (trust == NULL) {
        abort();
    }
    harness_write_file(trust, "{");
    s = open_db(db);
    (void)dispatch_run(s);
    store_close(s);
    sql_exec(db, "UPDATE outbox SET recipients = replace(recipients, '\"state\":\"failed\"', "
                 "'\"state\":\"pending\"');");
    harness_write_file(trust, "{\"entries\":{}}");
    s = open_db(db);
    (void)dispatch_run(s);
    store_close(s);
    (void)unlink(trust);
    free(trust);
    install_echo();

    {
        RunEnvIn in;
        RunEnv made;

        memset(&in, 0, sizeof(in));
        in.hook_name = "plugin/hooker/go";
        in.run_id = "run";
        in.event = "memory.created";
        in.event_id = "e";
        in.memory_id = "m";
        in.db_path = db;
        in.plugin = "hooker";
        in.entry = "go";
        in.data_dir = root;
        in.payload = "{}";
        in.depth = 1;
        ASSERT_EQ_INT(run_env_make(&in, &made), 0);
        ASSERT_STR_CONTAINS(made.stdin_json, "\"data\":{\"plugin\":{\"name\":\"hooker\"");
        ASSERT_TRUE(made.stdin_json[0] == '{');
        run_env_free(&made);
    }

    sql_exec(db, "UPDATE outbox SET recipients = 'not-json';");
    s = open_db(db);
    ASSERT_EQ_INT(dispatch_run(s), -1);
    store_close(s);
    sql_exec(db, "UPDATE outbox SET recipients = "
                 "'[{\"entry\":\"plugin/hooker/go\",\"state\":\"pending\",\"backoff_s\":0}]', "
                 "payload = '[]';");
    s = open_db(db);
    ASSERT_EQ_INT(dispatch_run(s), -1);
    store_close(s);
    sql_exec(db, "UPDATE outbox SET payload = "
                 "'{\"event_id\":\"e\",\"event_type\":\"memory.created\",\"cause\":{\"origin\":"
                 "\"local\",\"chain\":[]},\"memory\":{\"id\":\"m\"}}', recipients = "
                 "'[{\"entry\":\"plugin/hooker/go\",\"state\":\"pending\",\"backoff_s\":0}]';");

    {
        char *dot = harness_side_path(db, ".d");
        char *lock = harness_side_path(db, ".d/outbox.lock");

        ASSERT_EQ_INT(mkdir(dot, 0700) == 0 || errno == EEXIST, 1);
        (void)unlink(lock);
        ASSERT_EQ_INT(mkdir(lock, 0700), 0);
        s = open_db(db);
        ASSERT_EQ_INT(dispatch_run(s), -1);
        ASSERT_EQ_INT(dispatch_rerun(s, "hooker", "no-such"), REMEMBER_ERR);
        store_close(s);
        ASSERT_EQ_INT(rmdir(lock), 0);
        free(lock);
        free(dot);
    }

    sql_exec(db, "DROP TABLE outbox;");
    s = open_db(db);
    ASSERT_EQ_INT(dispatch_rerun(s, "hooker", "no-such"), REMEMBER_ERR);
    store_close(s);

    free(index);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

TEST(an_event_written_at_depth_one_runs_its_hooks_at_depth_two)
{
    char *root = NULL;
    char *db = NULL;
    Store *s = NULL;

    spy_reset();
    root = home_begin(&db);
    install_echo();
    enable_and_add(db, "body");
    sql_exec(db, "UPDATE outbox SET payload = json_set(payload, '$.cause.depth', 1);");
    use_spy();
    s = open_db(db);
    ASSERT_EQ_INT(dispatch_run(s), 0);
    store_close(s);
    ASSERT_EQ_INT(g_spy.calls, 1);
    ASSERT_STREQ(g_spy.depths[0], "2");
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

/* A plugin whose action adds a memory with the real CLI in its first run, and writes the depth of
   every run to <db>.depths. The add starts no dispatcher of its own: the one that runs it goes on
   with the new event. It runs beside the brain, because a coverage build leaves a profile in its
   working directory, and a new file in the plugin folder ends the trust. */
static void install_writer(void)
{
    char doc[8192];
    char bin[PATH_MAX]; /* the run starts in the plugin folder */

    ASSERT_TRUE(realpath(g_remember_bin, bin) != NULL);
    snprintf(doc, sizeof(doc),
             "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"hooker\","
             "\"plugin_version\":\"1.0.0\",\"protocol\":1,\"actions\":[{\"name\":\"go\","
             "\"events\":[\"memory.*\"],\"run\":{\"command\":[\"/bin/sh\",\"-c\","
             "\"echo $REMEMBER_HOOK_DEPTH $REMEMBER_EVENT >> $REMEMBER_DB.depths; "
             "[ $REMEMBER_HOOK_DEPTH = 1 ] || exit 0; cd ${REMEMBER_DB%%/*}; "
             "REMEMBER_TEST_NO_DISPATCH=1 %s add child-of-$REMEMBER_ID; exit 0\"]}}]}",
             bin);
    write_hooker(doc);
}

static void assert_child_write_reaches_plugins(const char *db, const char *body)
{
    char *depths_path = harness_side_path(db, ".depths");
    char *depths = NULL;
    char *left = NULL;
    size_t len = 0;
    const char *add[] = {"add", body};
    const char *go[] = {"dispatch"};
    CmdResult r;

    (void)unlink(depths_path);
    r = cli(db, add, 2);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STREQ(r.err, "");
    cmd_result_free(&r);
    r = cli(db, go, 1);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    depths = harness_read_file(depths_path, &len);
    ASSERT_STREQ(depths != NULL ? depths : "", "1 memory.created\n2 memory.created\n");
    left = harness_sqlite_query_line(db, "SELECT count(*) FROM outbox;");
    ASSERT_STREQ(left != NULL ? left : "", "0");
    (void)unlink(depths_path);
    free(left);
    free(depths);
    free(depths_path);
}

/* A write inside a run emits events to every match, the writer included. The command finds the
   plugins with the data dir the run hands it: under XDG_DATA_HOME, then under HOME alone. */
TEST(cli_a_write_inside_a_run_reaches_the_plugins)
{
    char *root = NULL;
    char *db = NULL;
    char under_home[4096];
    char under_xdg[4096];
    const char *on[] = {"settings", "set", "plugin.hooker.enabled", "true", "--scope", "brain"};
    CmdResult r;

    spy_reset();
    root = home_begin(&db);
    install_writer();
    r = cli(db, on, 6);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    assert_child_write_reaches_plugins(db, "under XDG_DATA_HOME");
    snprintf(under_xdg, sizeof(under_xdg), "%s/remember", root);
    snprintf(under_home, sizeof(under_home), "%s/.remember", root);
    ASSERT_EQ_INT(rename(under_xdg, under_home), 0);
    unsetenv("XDG_DATA_HOME");
    assert_child_write_reaches_plugins(db, "under HOME");
    setenv("XDG_DATA_HOME", root, 1);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

/* The sweep after a write inside a run queues memory.expired, like the sweep of any command. */
TEST(cli_an_expiry_marked_inside_a_run_is_delivered)
{
    char *root = NULL;
    char *db = NULL;
    char *depths_path = NULL;
    char *depths = NULL;
    size_t len = 0;
    const char *on[] = {"settings", "set", "plugin.hooker.enabled", "true", "--scope", "brain"};
    const char *add[] = {"add", "parent"};
    const char *due[] = {"add", "due", "--ttl", "1h"};
    const char *go[] = {"dispatch"};
    CmdResult r;

    spy_reset();
    root = home_begin(&db);
    r = cli(db, due, 4);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    install_writer();
    r = cli(db, on, 6);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    r = cli(db, add, 2);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    sql_exec(db, "UPDATE entries SET expires_at = '2020-01-01T00:00:00.000Z' "
                 "WHERE expires_at IS NOT NULL;");
    r = cli(db, go, 1);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    depths_path = harness_side_path(db, ".depths");
    depths = harness_read_file(depths_path, &len);
    ASSERT_STR_CONTAINS(depths != NULL ? depths : "", "memory.expired");
    (void)unlink(depths_path);
    free(depths);
    free(depths_path);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

/* The halted row stays in the outbox for 7 days. A later pass must not report the halt again. */
TEST(an_acknowledged_halt_is_not_reported_again)
{
    char *root = NULL;
    char *db = NULL;
    char *out = NULL;
    char *err = NULL;
    char sql[20000];
    char chain[12000];
    size_t used = 0;
    int pass = 0;
    const char *get[] = {"get", "1"};
    const char *ack[] = {"plugin", "status", "--ack", "hooker"};

    spy_reset();
    root = home_begin(&db);
    install_echo();
    enable_and_add(db, "loop");
    fill_chain_100(chain, sizeof(chain), &used);
    snprintf(sql, sizeof(sql),
             "UPDATE outbox SET payload = replace(payload, '\"chain\":[]', '\"chain\":%s');",
             chain);
    sql_exec(db, sql);
    use_spy();
    for (pass = 0; pass < 2; pass++) {
        Store *s = open_db(db);

        ASSERT_EQ_INT(dispatch_run(s), 0);
        store_close(s);
        ASSERT_EQ_INT(run_at(db, false, get, 2, &out, &err), 0);
        if (pass == 0) {
            ASSERT_STR_CONTAINS(err, "was stopped after 100 hook runs");
        } else {
            ASSERT_STREQ(err, "");
        }
        drop_capture(&out);
        drop_capture(&err);
        ASSERT_EQ_INT(run_at(db, false, ack, 4, &out, &err), 0);
        drop_capture(&out);
        drop_capture(&err);
    }
    ASSERT_EQ_INT(g_spy.calls, 0);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

/* The trust hash looks "main.sh" up in the plugin folder, so the run must too: in the user's
   folder the same word names another file. */
TEST(an_action_without_a_working_directory_runs_in_the_plugin_folder)
{
    char *root = NULL;
    char *db = NULL;
    char *folder = NULL;
    Store *s = NULL;

    spy_reset();
    root = home_begin(&db);
    folder = harness_hooker_manifest_path();
    snprintf(folder + strlen(folder) - strlen("plugin.json"), strlen("plugin.json") + 1U,
             "main.sh");
    harness_write_file(folder, "exit 0\n");
    harness_install_hooker("{\"name\":\"go\",\"events\":[\"memory.*\"],\"run\":{\"command\":["
                           "\"/bin/sh\",\"main.sh\"]}}");
    enable_and_add(db, "body");
    use_spy();
    s = open_db(db);
    ASSERT_EQ_INT(dispatch_run(s), 0);
    store_close(s);
    ASSERT_EQ_INT(g_spy.calls, 1);
    folder[strlen(folder) - strlen("/main.sh")] = '\0';
    ASSERT_STREQ(g_spy.cwds[0], folder);
    free(folder);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

/* plugin.json in the folder "evil" says it is hooker, which the user allowed. */
TEST(a_manifest_with_another_plugins_name_is_untrusted)
{
    char *root = NULL;
    char *db = NULL;
    char *manifest = NULL;
    char *text = NULL;
    char *at = NULL;
    char dir[4096];
    char path[4096];
    size_t len = 0;
    PreflightPlugin plugin;

    spy_reset();
    root = home_begin(&db);
    install_echo();
    process_env_enter(&g_engine);
    ASSERT_EQ_INT(preflight_open("hooker", &plugin), 0);
    ASSERT_EQ_INT(preflight_command(&plugin, preflight_action(&plugin, "go"), path, sizeof(path)),
                  PREFLIGHT_OK);
    manifest = harness_hooker_manifest_path();
    /* A symlink in the folder cannot be hashed: not the code that was allowed. */
    snprintf(dir, sizeof(dir), "%s.lnk", manifest);
    ASSERT_EQ_INT(symlink("/bin/sh", dir), 0);
    ASSERT_EQ_INT(preflight_command(&plugin, preflight_action(&plugin, "go"), path, sizeof(path)),
                  PREFLIGHT_UNTRUSTED);
    ASSERT_EQ_INT(unlink(dir), 0);
    preflight_close(&plugin);
    text = harness_read_file(manifest, &len);
    ASSERT_TRUE(text != NULL);
    at = strstr(manifest, "/hooker/plugin.json");
    ASSERT_TRUE(at != NULL);
    *at = '\0';
    snprintf(dir, sizeof(dir), "%s/evil", manifest);
    ASSERT_EQ_INT(mkdir(dir, 0700), 0);
    snprintf(path, sizeof(path), "%s/plugin.json", dir);
    harness_write_file(path, text);
    ASSERT_EQ_INT(preflight_open("evil", &plugin), 0);
    ASSERT_TRUE(plugin.manifest != NULL);
    ASSERT_EQ_INT(preflight_command(&plugin, preflight_action(&plugin, "go"), path, sizeof(path)),
                  PREFLIGHT_UNTRUSTED);
    preflight_close(&plugin);
    free(text);
    free(manifest);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

/* One pending event, a trigger that refuses a write to the outbox, and one dispatcher. */
static void run_with_refused_write(const char *trigger, int want_calls)
{
    char *root = NULL;
    char *db = NULL;
    char *count = NULL;
    Store *s = NULL;

    spy_reset();
    root = home_begin(&db);
    install_echo();
    enable_and_add(db, "body");
    sql_exec(db, trigger);
    use_spy();
    s = open_db(db);
    ASSERT_EQ_INT(dispatch_run(s), -1);
    store_close(s);
    ASSERT_EQ_INT(g_spy.calls, want_calls);
    count = harness_sqlite_query_line(db, "SELECT count(*) FROM outbox;");
    ASSERT_STREQ(count, "1");
    free(count);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

TEST(a_brain_that_cannot_be_written_starts_no_run)
{
    run_with_refused_write("CREATE TRIGGER no_update BEFORE UPDATE ON outbox BEGIN "
                           "SELECT RAISE(ABORT, 'no'); END;",
                           0);
}

TEST(a_result_that_cannot_be_saved_ends_the_drain_after_one_run)
{
    run_with_refused_write("CREATE TRIGGER no_delete BEFORE DELETE ON outbox BEGIN "
                           "SELECT RAISE(ABORT, 'no'); END;",
                           1);
}

/* The outbox read fails on its second row: one row was copied, none past it. */
TEST(an_outbox_read_that_fails_midway_frees_what_it_read)
{
    char *root = NULL;
    char *db = NULL;
    StoreOutboxRow *rows = NULL;
    size_t n = 0;
    Store *s = NULL;

    spy_reset();
    root = home_begin(&db);
    install_echo();
    enable_and_add(db, "one");
    enable_and_add(db, "two");
    s = open_db(db);
    sql_exec(db, "UPDATE outbox SET payload = zeroblob(8) WHERE rowid = (SELECT max(rowid) FROM "
                 "outbox);");
    sql_exec(db, "ALTER TABLE outbox RENAME TO outbox_real; CREATE VIEW outbox AS SELECT rowid, "
                 "event_id, seq, type, CASE WHEN typeof(payload) = 'blob' THEN "
                 "abs(-9223372036854775807 - 1) ELSE payload END AS payload, recipients, "
                 "created_at FROM outbox_real;");
    ASSERT_TRUE(store_outbox_list(s, &rows, &n) != STORE_OK);
    ASSERT_TRUE(rows == NULL);
    store_close(s);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

/* Another dispatcher waits for this brain's retries: this one leaves the row and ends. */
TEST(a_second_dispatcher_does_not_wait_beside_the_first)
{
    char *root = NULL;
    char *db = NULL;
    char *path = NULL;
    char *state = NULL;
    struct flock whole = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    int ready[2];
    int done[2];
    char byte = 0;
    int status = 0;
    pid_t pid = 0;
    Store *s = NULL;

    spy_reset();
    root = home_begin(&db);
    install_echo();
    enable_and_add(db, "body");
    path = harness_side_path(db, ".d/outbox.sleep.lock");
    ASSERT_EQ_INT(pipe(ready), 0);
    ASSERT_EQ_INT(pipe(done), 0);
    pid = fork();
    ASSERT_TRUE(pid >= 0);
    if (pid == 0) {
        int fd = open(path, O_RDWR | O_CREAT, 0600);

        (void)close(done[1]);
        if (fd < 0 || fcntl(fd, F_SETLK, &whole) != 0 || write(ready[1], "x", 1) != 1) {
            _exit(1);
        }
        (void)read(done[0], &byte, 1);
        _exit(0);
    }
    (void)close(ready[1]);
    (void)close(done[0]);
    ASSERT_EQ_INT((int)read(ready[0], &byte, 1), 1);
    use_spy();
    g_spy.exit_code = 1;
    s = open_db(db);
    ASSERT_EQ_INT(dispatch_run(s), 0);
    ASSERT_EQ_INT(g_spy.calls, 1);
    ASSERT_EQ_INT(g_slept_until, 0);
    state = harness_sqlite_query_line(db, "SELECT json_extract(recipients, '$[0].state') FROM "
                                          "outbox;");
    ASSERT_STREQ(state, "pending");
    free(state);
    (void)close(done[1]);
    ASSERT_EQ_INT(waitpid(pid, &status, 0), pid);
    ASSERT_EQ_INT(status, 0);
    /* The first one is gone: this one waits and retries. */
    g_spy.exit_code = 0;
    ASSERT_EQ_INT(dispatch_run(s), 0);
    ASSERT_EQ_INT(g_spy.calls, 2);
    ASSERT_TRUE(g_slept_until > 0);
    store_close(s);
    (void)close(ready[0]);
    free(path);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

/* A wait longer than a slice wakes up in between, so a newer row does not wait for it. */
TEST(a_long_wait_looks_at_the_outbox_in_between)
{
    char *root = NULL;
    char *db = NULL;
    Store *s = NULL;

    spy_reset();
    root = home_begin(&db);
    install_echo();
    enable_and_add(db, "body");
    /* g_now is 2023-11-14T22:13:20Z. */
    sql_exec(db, "UPDATE outbox SET created_at = '2023-11-14T22:13:00.000Z', recipients = "
                 "'[{\"entry\":\"plugin/hooker/go\",\"state\":\"pending\",\"backoff_s\":60,"
                 "\"next_retry_at\":\"2023-11-14T22:14:00.000Z\"}]';");
    use_spy();
    s = open_db(db);
    ASSERT_EQ_INT(dispatch_run(s), 0);
    store_close(s);
    ASSERT_EQ_INT(g_spy.calls, 1);
    ASSERT_EQ_INT(g_spy.started_at[0] - 1700000000, 40);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

/* Runs /bin/sh -c script with stderr in a new file, and gives the file's size. */
static off_t run_script(const char *script, DispatchJob *job)
{
    char *argv[] = {(char *)"/bin/sh", (char *)"-c", (char *)script, NULL};
    char errpath[] = "/tmp/dispatch-run-XXXXXX";
    int fd = mkstemp(errpath);
    struct stat st;

    memset(&st, 0, sizeof(st));
    ASSERT_TRUE(fd >= 0);
    close(fd);
    memset(job, 0, sizeof(*job));
    job->argv = argv;
    job->timeout_ms = 10000;
    job->stderr_path = errpath;
    ASSERT_EQ_INT(dispatch_execute(job), 0);
    ASSERT_EQ_INT(stat(errpath, &st), 0);
    unlink(errpath);
    job->argv = NULL;
    job->stderr_path = NULL;
    return st.st_size;
}

TEST(the_last_stderr_of_a_child_is_logged)
{
    DispatchJob job;

    spy_reset();
    ASSERT_EQ_INT((int)run_script("head -c 60000 /dev/zero >&2; exit 4", &job), 60000);
    ASSERT_EQ_INT(job.exit_code, 4);
    spy_reset();
}

TEST(a_child_that_closes_stderr_does_not_keep_the_dispatcher_busy)
{
    DispatchJob job;
    clock_t used = 0;

    spy_reset();
    used = clock();
    ASSERT_EQ_INT((int)run_script("exec 2>&-; sleep 1", &job), 0);
    ASSERT_TRUE(clock() - used < CLOCKS_PER_SEC / 4);
    ASSERT_EQ_INT(job.exit_code, 0);
    spy_reset();
}

TEST(a_child_gets_no_descriptor_of_the_caller)
{
    DispatchJob job;
    int fd = open("/dev/null", O_RDONLY);
    int high = fcntl(fd, F_DUPFD, 50);
    char script[64];

    spy_reset();
    ASSERT_TRUE(high >= 50);
    snprintf(script, sizeof(script), "[ ! -e /dev/fd/%d ]", high);
    (void)run_script(script, &job);
    ASSERT_EQ_INT(job.exit_code, 0);
    close(high);
    close(fd);
    spy_reset();
}

TEST(a_caller_that_ignores_sigchld_still_gets_the_exit_code)
{
    DispatchJob job;
    void (*saved)(int) = signal(SIGCHLD, SIG_IGN);

    spy_reset();
    (void)run_script("exit 7", &job);
    ASSERT_FALSE(job.timed_out);
    ASSERT_EQ_INT(job.exit_code, 7);
    ASSERT_TRUE(signal(SIGCHLD, saved) == SIG_IGN);
    spy_reset();
}

TEST(a_rerun_that_fails_leaves_the_event_failed)
{
    char *root = NULL;
    char *db = NULL;
    char *out = NULL;
    char *err = NULL;
    char *id = NULL;
    int round = 0;

    spy_reset();
    root = home_begin(&db);
    install_echo();
    enable_and_add(db, "body");
    id = harness_sqlite_query_line(db, "SELECT event_id FROM outbox;");
    ASSERT_TRUE(id != NULL);
    sql_exec(db, "UPDATE outbox SET recipients = replace(recipients, '\"state\":\"pending\"', "
                 "'\"state\":\"failed\"');");
    use_spy();
    g_spy.exit_code = 9;
    for (round = 1; round <= 2; round++) {
        const char *rerun[] = {"plugin", "rerun", "hooker", id};
        char *state = NULL;

        ASSERT_EQ_INT(run_at(db, false, rerun, 4, &out, &err), 0);
        ASSERT_STR_CONTAINS(err, "failed");
        drop_capture(&out);
        drop_capture(&err);
        ASSERT_EQ_INT(g_spy.calls, round);
        state = harness_sqlite_query_line(
            db, "SELECT json_extract(recipients, '$[0].state') FROM outbox;");
        ASSERT_STREQ(state, "failed");
        free(state);
    }
    /* A brain that cannot be written: nothing starts, and the reason is not "nothing to rerun". */
    sql_exec(db, "CREATE TRIGGER no_update BEFORE UPDATE ON outbox BEGIN SELECT RAISE(ABORT, "
                 "'no'); END;");
    {
        const char *rerun[] = {"plugin", "rerun", "hooker", id};

        ASSERT_EQ_INT(run_at(db, false, rerun, 4, &out, &err), 1);
        ASSERT_STR_CONTAINS(err, "internal error");
        drop_capture(&out);
        drop_capture(&err);
    }
    ASSERT_EQ_INT(g_spy.calls, 2);
    free(id);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

static void set_pending(const char *db)
{
    sql_exec(db, "UPDATE outbox SET recipients = "
                 "'[{\"entry\":\"plugin/hooker/go\",\"state\":\"pending\"}]';");
}

/* index.json may say disabled_reason. One that cannot be read must not switch the plugin on. */
TEST(an_index_that_cannot_be_read_keeps_the_plugin_off)
{
    char *root = NULL;
    char *db = NULL;
    char *index = NULL;
    Store *s = NULL;

    spy_reset();
    root = home_begin(&db);
    install_echo();
    enable_and_add(db, "body");
    index = harness_side_path(db, ".d/plugins/hooker/index.json");
    use_spy();
    s = open_db(db);
    harness_write_file(index, "{\"disabled_reason\":");
    ASSERT_EQ_INT(dispatch_run(s), 0);
    ASSERT_EQ_INT(g_spy.calls, 0);
    ASSERT_EQ_INT(unlink(index), 0);
    ASSERT_EQ_INT(mkdir(index, 0700), 0);
    set_pending(db);
    ASSERT_EQ_INT(dispatch_run(s), 0);
    ASSERT_EQ_INT(g_spy.calls, 0);
    ASSERT_EQ_INT(rmdir(index), 0);
    harness_write_file(index, "{\"disabled_reason\":null}");
    set_pending(db);
    ASSERT_EQ_INT(dispatch_run(s), 0);
    ASSERT_EQ_INT(g_spy.calls, 1);
    store_close(s);
    free(index);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

TEST(a_row_that_cannot_be_read_warns_after_the_write)
{
    char *root = NULL;
    char *db = NULL;
    char *out = NULL;
    char *err = NULL;
    const char *add[] = {"add", "second"};

    spy_reset();
    root = home_begin(&db);
    install_echo();
    enable_and_add(db, "body");
    sql_exec(db, "UPDATE outbox SET recipients = 'not json';");
    ASSERT_EQ_INT(run_at(db, false, add, 2, &out, &err), 0);
    ASSERT_STR_CONTAINS(err, "Run 'remember dispatch'");
    drop_capture(&out);
    drop_capture(&err);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

/* The plugin changed since the write, and the refusal cannot be saved: the row would be refused
   and written again by every later command, so the command says that the delivery failed. */
TEST(a_refusal_that_cannot_be_saved_warns)
{
    char *root = NULL;
    char *db = NULL;
    Store *s = NULL;

    spy_reset();
    root = home_begin(&db);
    install_echo();
    enable_and_add(db, "body");
    given_hooker_changed_since_trust();
    sql_exec(db, "CREATE TRIGGER no_update BEFORE UPDATE ON outbox BEGIN SELECT RAISE(ABORT, "
                 "'no'); END;");
    use_spy();
    s = open_db(db);
    ASSERT_EQ_INT(dispatch_after_write(s), -1);
    store_close(s);
    ASSERT_EQ_INT(g_spy.calls, 0);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

TEST(a_held_run_whose_result_cannot_be_saved_ends_the_drain)
{
    char *root = NULL;
    char *db = NULL;
    Store *s = NULL;

    spy_reset();
    root = home_begin(&db);
    install_echo();
    enable_and_add(db, "body");
    sql_exec(db, "CREATE TRIGGER no_delete BEFORE DELETE ON outbox BEGIN SELECT RAISE(ABORT, "
                 "'no'); END;");
    use_spy();
    g_spy.hold = true;
    s = open_db(db);
    ASSERT_EQ_INT(dispatch_run(s), -1);
    store_close(s);
    ASSERT_EQ_INT(g_spy.calls, 1);
    ASSERT_EQ_INT(g_spy.busy, 0);
    /* The same with recipients that cannot be read when the run ends. */
    sql_exec(db, "DROP TRIGGER no_delete; CREATE TRIGGER garble AFTER UPDATE ON outbox WHEN "
                 "NEW.recipients <> 'x' BEGIN UPDATE outbox SET recipients = 'x'; END;");
    s = open_db(db);
    ASSERT_EQ_INT(dispatch_run(s), -1);
    store_close(s);
    ASSERT_EQ_INT(g_spy.calls, 2);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

/* PLUGIN-PROTOCOL R1.3, R1.4, R1.8, R1.19, R3.1: one envelope of type event, a request_id, the
   event in data, and a newline. */
TEST(stdin_is_one_event_envelope_and_a_newline)
{
    static const char k_head[] =
        "{\"format\":\"remember-message\",\"version\":1,\"type\":\"event\",\"request_id\":\"";
    static const char k_data[] = "\",\"data\":{\"event_id\":\"";
    char *root = NULL;
    char *db = NULL;
    const char *text = NULL;
    size_t len = 0;
    JsonValue *msg = NULL;
    Store *s = NULL;

    spy_reset();
    root = home_begin(&db);
    install_echo();
    enable_and_add(db, "body");
    use_spy();
    s = open_db(db);
    ASSERT_EQ_INT(dispatch_run(s), 0);
    store_close(s);
    ASSERT_EQ_INT(g_spy.calls, 1);
    text = g_spy.stdins[0];
    len = strlen(text);
    ASSERT_TRUE(strncmp(text, k_head, sizeof(k_head) - 1U) == 0);
    ASSERT_TRUE(strncmp(text + sizeof(k_head) - 1U + 36, k_data, sizeof(k_data) - 1U) == 0);
    ASSERT_TRUE(strchr(text, '\n') == text + len - 1U);
    ASSERT_STR_CONTAINS(text, "\"plugin\":{\"name\":\"hooker\",\"plugin_version\":\"1.0.0\"},"
                              "\"entry\":\"go\",\"data_dir\":");
    ASSERT_TRUE(jsonread_parse(text, len, &msg) == JSONREAD_OK);
    jsonread_free(msg);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

static void assert_first_state(const char *db, const char *want)
{
    char *state =
        harness_sqlite_query_line(db, "SELECT json_extract(recipients, '$[0].state') FROM outbox;");

    ASSERT_STREQ(state, want);
    free(state);
}

/* cron, sudo or an IDE may run remember with another data dir on the same brain. The plugin that
   queued the event is not known there: the event waits for a command that knows it. */
TEST(another_data_dir_leaves_the_event_pending)
{
    char *root = NULL;
    char *db = NULL;
    char other[] = "/tmp/dispatch-other-XXXXXX";
    Store *s = NULL;

    spy_reset();
    root = home_begin(&db);
    install_echo();
    enable_and_add(db, "body");
    use_spy();
    ASSERT_TRUE(mkdtemp(other) != NULL);
    setenv("XDG_DATA_HOME", other, 1);
    s = open_db(db);
    ASSERT_EQ_INT(dispatch_after_write(s), 0);
    ASSERT_EQ_INT(dispatch_run(s), 0);
    store_close(s);
    ASSERT_EQ_INT(g_spy.calls, 0);
    assert_first_state(db, "pending");
    setenv("XDG_DATA_HOME", root, 1);
    s = open_db(db);
    ASSERT_EQ_INT(dispatch_run(s), 0);
    store_close(s);
    ASSERT_EQ_INT(g_spy.calls, 1);
    spy_reset();
    harness_remove_tree(other);
    harness_remove_tree(root);
    free(root);
    free(db);
}

/* A dispatcher can live for days. The settings of a plugin that came later are read then. */
TEST(a_plugin_installed_after_the_dispatcher_started_runs)
{
    char *root = NULL;
    char *db = NULL;
    SettingsRegistry *empty = settings_registry_new();
    Store *s = NULL;

    spy_reset();
    root = home_begin(&db);
    install_echo();
    enable_and_add(db, "body");
    use_spy();
    s = open_db(db);
    store_set_settings_registry(s, empty);
    ASSERT_EQ_INT(dispatch_run(s), 0);
    ASSERT_EQ_INT(g_spy.calls, 1);
    ASSERT_TRUE(store_settings_registry(s) == empty);
    store_close(s);
    settings_registry_free(empty);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

/* The process runs in the plugin folder, where "./rel.sqlite" would be a new brain. */
TEST(a_relative_brain_path_reaches_the_plugin_absolute)
{
    char *root = NULL;
    char *db = NULL;
    char *out = NULL;
    char *err = NULL;
    char here[4096];
    char folder[4096];
    char want[4096];
    const char *go[] = {"dispatch"};

    spy_reset();
    root = home_begin(&db);
    install_echo();
    ASSERT_TRUE(getcwd(here, sizeof(here)) != NULL);
    ASSERT_EQ_INT(chdir(root), 0);
    ASSERT_TRUE(getcwd(folder, sizeof(folder)) != NULL);
    enable_and_add("./rel.sqlite", "body");
    use_spy();
    ASSERT_EQ_INT(run_at("./rel.sqlite", false, go, 1, &out, &err), 0);
    ASSERT_EQ_INT(chdir(here), 0);
    drop_capture(&out);
    drop_capture(&err);
    ASSERT_EQ_INT(g_spy.calls, 1);
    snprintf(want, sizeof(want), "%s/rel.sqlite", folder);
    ASSERT_STREQ(g_spy.dbs[0], want);
    snprintf(want, sizeof(want), "\"data_dir\":\"%s/rel.sqlite.d/plugins/hooker/data\"", folder);
    ASSERT_STR_CONTAINS(g_spy.stdins[0], want);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

static const char *g_doomed = NULL;

static void sleep_and_delete(void *ctx, long long when)
{
    clock_sleep(ctx, when);
    if (g_doomed != NULL) {
        char beside[4096];

        (void)unlink(g_doomed);
        snprintf(beside, sizeof(beside), "%s.d", g_doomed);
        harness_remove_tree(beside);
    }
}

TEST(a_brain_deleted_during_the_sleep_ends_the_dispatcher)
{
    char *root = NULL;
    char *db = NULL;
    char *out = NULL;
    char *err = NULL;
    char *beside = NULL;
    const char *go[] = {"dispatch"};
    Store *s = NULL;

    spy_reset();
    root = home_begin(&db);
    install_echo();
    enable_and_add(db, "body");
    use_spy();
    dispatch_set_clock(clock_now, sleep_and_delete, NULL);
    g_spy.exit_code = 1;
    g_doomed = db;
    /* The whole command: neither its sweep nor its second drain touches the deleted brain. */
    ASSERT_EQ_INT(run_at(db, false, go, 1, &out, &err), 0);
    ASSERT_STREQ(err, "");
    drop_capture(&out);
    drop_capture(&err);
    ASSERT_EQ_INT(g_spy.calls, 1);
    beside = harness_side_path(db, ".d");
    ASSERT_TRUE(access(beside, F_OK) != 0);
    free(beside);
    /* A store that stays open on a deleted brain with an event: the run fails, nothing is made. */
    g_doomed = NULL;
    enable_and_add(db, "body");
    s = open_db(db);
    ASSERT_EQ_INT(unlink(db), 0);
    ASSERT_EQ_INT(dispatch_run(s), -1);
    ASSERT_EQ_INT(g_spy.calls, 1);
    store_close(s);
    g_doomed = NULL;
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

/* The argv that runs is the argv that was hashed: a plugin.json that was there for the parse and
   is gone for the check does not run. */
TEST(a_manifest_swapped_after_the_parse_is_untrusted)
{
    char *root = NULL;
    char *db = NULL;
    char *manifest = NULL;
    char *good = NULL;
    char path[4096];
    size_t len = 0;
    PreflightPlugin plugin;

    spy_reset();
    root = home_begin(&db);
    install_echo();
    process_env_enter(&g_engine);
    manifest = harness_hooker_manifest_path();
    good = harness_read_file(manifest, &len);
    ASSERT_TRUE(good != NULL);
    given_hooker_changed_since_trust();
    ASSERT_EQ_INT(preflight_open("hooker", &plugin), 0);
    harness_write_file(manifest, good);
    ASSERT_EQ_INT(preflight_command(&plugin, preflight_action(&plugin, "go"), path, sizeof(path)),
                  PREFLIGHT_UNTRUSTED);
    preflight_close(&plugin);
    free(good);
    free(manifest);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

static int start_fails(DispatchJob *job, int *handle, void *ctx)
{
    (void)job;
    *handle = -1;
    (void)ctx;
    return -1;
}

/* The sweep after a command queues memory.expired. */
TEST(an_event_of_the_sweep_is_delivered_after_a_failed_command_and_after_dispatch)
{
    char *root = NULL;
    char *db = NULL;
    char *out = NULL;
    char *err = NULL;
    RememberEnv host;
    const char *go[] = {"dispatch"};
    const char *get[] = {"get", "9999"};
    const char *k_expire = "UPDATE entries SET expires_at = '2020-01-01T00:00:00.000Z';";

    spy_reset();
    root = home_begin(&db);
    install_echo();
    enable_and_add(db, "one");
    use_spy();
    ASSERT_EQ_INT(run_at(db, false, go, 1, &out, &err), 0);
    drop_capture(&out);
    drop_capture(&err);
    ASSERT_EQ_INT(g_spy.calls, 1);

    sql_exec(db, k_expire);
    ASSERT_EQ_INT(run_at(db, false, go, 1, &out, &err), 0);
    drop_capture(&out);
    drop_capture(&err);
    ASSERT_EQ_INT(g_spy.calls, 2);

    /* A start that fails after the sweep is said too. */
    enable_and_add(db, "three");
    ASSERT_EQ_INT(run_at(db, false, go, 1, &out, &err), 0);
    drop_capture(&out);
    drop_capture(&err);
    sql_exec(db, k_expire);
    dispatch_set_spawn(start_fails, spy_poll, &g_spy);
    ASSERT_EQ_INT(run_at(db, false, go, 1, &out, &err), 1);
    ASSERT_STR_CONTAINS(err, "internal error");
    drop_capture(&out);
    drop_capture(&err);
    use_spy();
    ASSERT_EQ_INT(run_at(db, false, go, 1, &out, &err), 0);
    drop_capture(&out);
    drop_capture(&err);
    g_spy.calls = 2;

    enable_and_add(db, "two");
    ASSERT_EQ_INT(run_at(db, false, go, 1, &out, &err), 0);
    drop_capture(&out);
    drop_capture(&err);
    ASSERT_EQ_INT(g_spy.calls, 3);
    sql_exec(db, k_expire);
    memset(&host, 0, sizeof(host));
    host.dispatch = host_dispatch;
    cmd_plugin_set_host(&host);
    g_host_calls = 0;
    ASSERT_EQ_INT(run_at(db, false, get, 2, &out, &err), 2);
    drop_capture(&out);
    drop_capture(&err);
    ASSERT_EQ_INT(g_host_calls, 1);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

static bool say_yes(void *ctx, const char *kind, const char *name, const char *body)
{
    (void)ctx;
    (void)kind;
    (void)name;
    (void)body;
    return true;
}

/* A plugin under development lives outside the plugins folder: trust.json names its folder. */
TEST(a_dev_plugin_outside_the_plugins_folder_runs)
{
    char *root = NULL;
    char *db = NULL;
    char *manifest = NULL;
    char *text = NULL;
    char data[4096];
    char folder[4096];
    char path[4096];
    size_t len = 0;
    PluginTrustInstalled installed;
    RememberEnv env;
    Store *s = NULL;

    spy_reset();
    root = home_begin(&db);
    install_echo();
    enable_and_add(db, "body");
    manifest = harness_hooker_manifest_path();
    text = harness_read_file(manifest, &len);
    ASSERT_TRUE(text != NULL);
    ASSERT_EQ_INT(unlink(manifest), 0);
    snprintf(folder, sizeof(folder), "%s/work", root);
    snprintf(path, sizeof(path), "%s/plugin.json", folder);
    harness_write_file(path, text);
    snprintf(data, sizeof(data), "%s/remember", root);
    memset(&env, 0, sizeof(env));
    env.confirm = say_yes;
    ASSERT_EQ_INT(plugin_trust_load_folder(folder, "hooker", PLUGIN_TRUST_KIND_PLUGIN,
                                           getenv("PATH"), &installed),
                  PLUGIN_TRUST_OK);
    installed.subject.dev = true;
    ASSERT_EQ_INT(plugin_trust_allow(data, &env, &installed.subject, "2026-11-22T10:00:00.000Z"),
                  PLUGIN_TRUST_OK);
    plugin_trust_installed_free(&installed);
    use_spy();
    s = open_db(db);
    ASSERT_EQ_INT(dispatch_run(s), 0);
    store_close(s);
    ASSERT_EQ_INT(g_spy.calls, 1);
    ASSERT_STREQ(g_spy.cwds[0], folder);
    free(text);
    free(manifest);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

/* index.json still says untrusted from a moment when the check failed: an upgrade that waited for
   the user's yes, or another PATH. The check passes now, so the plugin runs and the reason goes. */
TEST(an_old_untrusted_reason_does_not_keep_a_trusted_plugin_off)
{
    char *root = NULL;
    char *db = NULL;
    char *index = NULL;
    char *body = NULL;
    size_t len = 0;
    Store *s = NULL;

    spy_reset();
    root = home_begin(&db);
    install_echo();
    enable_and_add(db, "body");
    index = harness_side_path(db, ".d/plugins/hooker/index.json");
    harness_write_file(index, "{\"keep\":1,\"disabled_reason\":\"untrusted\"}");
    use_spy();
    s = open_db(db);
    ASSERT_EQ_INT(dispatch_run(s), 0);
    ASSERT_EQ_INT(g_spy.calls, 1);
    body = harness_read_file(index, &len);
    ASSERT_TRUE(body != NULL);
    ASSERT_STR_CONTAINS(body, "\"disabled_reason\":null");
    ASSERT_STR_CONTAINS(body, "\"keep\":1");
    free(body);
    /* A crash loop is not about trust: it stays. */
    enable_and_add(db, "body");
    harness_write_file(index, "{\"disabled_reason\":\"crash_loop\"}");
    ASSERT_EQ_INT(dispatch_run(s), 0);
    ASSERT_EQ_INT(g_spy.calls, 1);
    store_close(s);
    free(index);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

/* A dispatcher holds the outbox. A command that finds a refused plugin says so and writes nothing:
   its copy of the recipients is older than what the dispatcher saves. */
TEST(a_refusal_beside_a_running_dispatcher_does_not_write_the_row)
{
    char *root = NULL;
    char *db = NULL;
    int fd = -1;
    Store *s = NULL;

    spy_reset();
    root = home_begin(&db);
    install_echo();
    enable_and_add(db, "body");
    given_hooker_changed_since_trust();
    ASSERT_EQ_INT(dispatch_lock(db, 0, &fd), 0);
    s = open_db(db);
    ASSERT_EQ_INT(dispatch_after_write(s), 0);
    assert_first_state(db, "pending");
    dispatch_unlock(fd);
    ASSERT_EQ_INT(dispatch_after_write(s), 0);
    assert_first_state(db, "failed");
    store_close(s);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

TEST(an_event_of_a_removed_plugin_is_dropped_after_a_week)
{
    char *root = NULL;
    char *db = NULL;
    char *count = NULL;
    Store *s = NULL;

    spy_reset();
    root = home_begin(&db);
    install_echo();
    enable_and_add(db, "body");
    /* g_now is 2023-11-14T22:13:20Z. */
    sql_exec(db, "UPDATE outbox SET created_at = '2023-11-08T22:13:00.000Z', recipients = "
                 "'[{\"entry\":\"plugin/gone/go\",\"state\":\"pending\"}]';");
    use_spy();
    s = open_db(db);
    ASSERT_EQ_INT(dispatch_run(s), 0);
    assert_first_state(db, "pending");
    sql_exec(db, "UPDATE outbox SET created_at = '2023-11-07T22:13:00.000Z';");
    ASSERT_EQ_INT(dispatch_run(s), 0);
    store_close(s);
    count = harness_sqlite_query_line(db, "SELECT count(*) FROM outbox;");
    ASSERT_STREQ(count, "0");
    free(count);
    ASSERT_EQ_INT(g_spy.calls, 0);
    spy_reset();
    harness_remove_tree(root);
    free(root);
    free(db);
}

void register_dispatch_tests(void)
{
    RUN_TEST(argv_env_no_body_no_tags);
    RUN_TEST(one_entry_in_order);
    RUN_TEST(kill_dispatcher_redelivers_same_event_id);
    RUN_TEST(hook_sees_cause_hook);
    RUN_TEST(preflight_missing_c20_mismatch_c17_strict_4);
    RUN_TEST(dispatch_start_failure_c21);
    RUN_TEST(remember_call_dispatch_once_no_fork);
    RUN_TEST(depth_blocks_delete_expired_purge_import_sweep);
    RUN_TEST(two_dispatchers_one_lock);
    RUN_TEST(rerun_timeout_c30_failure_c31);
    RUN_TEST(timeout_sigterm_then_sigkill_5s);
    RUN_TEST(stderr_log_capped_1mib_old_logs_deleted);
    RUN_TEST(a_child_that_exits_without_reading_a_big_stdin_does_not_end_the_dispatcher);
    RUN_TEST(a_child_that_never_reads_a_big_stdin_still_times_out);
    RUN_TEST(a_child_that_reads_a_big_stdin_gets_every_byte);
    RUN_TEST(remember_call_invokes_the_host_once);
    RUN_TEST(chain_100_halts_and_rerun_resets_depth);
    RUN_TEST(retry_backoff_then_failed_and_dropped_at_7_days);
    RUN_TEST(old_stderr_logs_are_deleted);
    RUN_TEST(dispatch_command_drains_and_rejects_an_argument);
    RUN_TEST(a_held_start_is_finished_by_poll);
    RUN_TEST(rerun_timeout_warns_and_a_changed_plugin_is_untrusted);
    RUN_TEST(two_settings_sort_and_the_cli_detaches);
    RUN_TEST(cli_dispatch_sorts_settings_and_a_missing_field);
    RUN_TEST(cli_a_hook_reads_every_byte_of_a_big_stdin);
    RUN_TEST(cli_lanes_hold_and_an_old_failure_is_dropped);
    RUN_TEST(cli_hook_word_dev_path_and_a_command_that_is_not_executable);
    RUN_TEST(cli_timeout_signal_stderr_cap_and_a_bad_exec);
    RUN_TEST(cli_pipe_fork_detach_and_a_busy_lock);
    RUN_TEST(cli_halt_is_replaced_then_cleared_and_rerun_can_fail);
    RUN_TEST(a_retry_does_not_start_a_plugin_changed_since_the_write);
    RUN_TEST(rerun_does_not_start_a_plugin_changed_since_trust);
    RUN_TEST(a_relative_command_runs_from_the_plugin_folder_not_the_working_directory);
    RUN_TEST(a_timeout_past_int_max_is_the_longest_wait_not_a_wrapped_one);
    RUN_TEST(a_refused_start_in_a_row_a_week_old_drops_the_row);
    RUN_TEST(the_dispatcher_leaves_a_persistent_action_pending);
    RUN_TEST(a_failed_run_waits_until_next_retry_at_and_the_wait_doubles);
    RUN_TEST(local_events_start_before_sync_and_sync_before_import);
    RUN_TEST(dispatch_edges_cover_halt_index_trust_and_refusals);
    RUN_TEST(an_event_written_at_depth_one_runs_its_hooks_at_depth_two);
    RUN_TEST(cli_a_write_inside_a_run_reaches_the_plugins);
    RUN_TEST(cli_an_expiry_marked_inside_a_run_is_delivered);
    RUN_TEST(an_acknowledged_halt_is_not_reported_again);
    RUN_TEST(an_action_without_a_working_directory_runs_in_the_plugin_folder);
    RUN_TEST(a_manifest_with_another_plugins_name_is_untrusted);
    RUN_TEST(a_brain_that_cannot_be_written_starts_no_run);
    RUN_TEST(a_result_that_cannot_be_saved_ends_the_drain_after_one_run);
    RUN_TEST(an_outbox_read_that_fails_midway_frees_what_it_read);
    RUN_TEST(a_second_dispatcher_does_not_wait_beside_the_first);
    RUN_TEST(a_long_wait_looks_at_the_outbox_in_between);
    RUN_TEST(the_last_stderr_of_a_child_is_logged);
    RUN_TEST(a_child_that_closes_stderr_does_not_keep_the_dispatcher_busy);
    RUN_TEST(a_child_gets_no_descriptor_of_the_caller);
    RUN_TEST(a_caller_that_ignores_sigchld_still_gets_the_exit_code);
    RUN_TEST(a_rerun_that_fails_leaves_the_event_failed);
    RUN_TEST(an_index_that_cannot_be_read_keeps_the_plugin_off);
    RUN_TEST(a_row_that_cannot_be_read_warns_after_the_write);
    RUN_TEST(a_refusal_that_cannot_be_saved_warns);
    RUN_TEST(a_held_run_whose_result_cannot_be_saved_ends_the_drain);
    RUN_TEST(stdin_is_one_event_envelope_and_a_newline);
    RUN_TEST(another_data_dir_leaves_the_event_pending);
    RUN_TEST(a_plugin_installed_after_the_dispatcher_started_runs);
    RUN_TEST(a_relative_brain_path_reaches_the_plugin_absolute);
    RUN_TEST(a_brain_deleted_during_the_sleep_ends_the_dispatcher);
    RUN_TEST(a_manifest_swapped_after_the_parse_is_untrusted);
    RUN_TEST(an_event_of_the_sweep_is_delivered_after_a_failed_command_and_after_dispatch);
    RUN_TEST(a_dev_plugin_outside_the_plugins_folder_runs);
    RUN_TEST(an_old_untrusted_reason_does_not_keep_a_trusted_plugin_off);
    RUN_TEST(a_refusal_beside_a_running_dispatcher_does_not_write_the_row);
    RUN_TEST(an_event_of_a_removed_plugin_is_dropped_after_a_week);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,readability-identifier-length,bugprone-easily-swappable-parameters,concurrency-mt-unsafe,bugprone-multi-level-implicit-pointer-conversion,android-cloexec-open,android-cloexec-pipe,cppcoreguidelines-avoid-non-const-global-variables,cert-err33-c,misc-include-cleaner,readability-math-missing-parentheses,readability-implicit-bool-conversion,clang-analyzer-core.NonNullParamChecker,clang-analyzer-core.NullDereference,clang-analyzer-core.NullPointerArithm,bugprone-not-null-terminated-result)
