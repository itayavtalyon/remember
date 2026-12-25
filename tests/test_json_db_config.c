#include "harness.h"
#include "register.h"
#include "test.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

enum { READ_BUFSIZE = 4096, URI_BUFSIZE = 512 }; /* scratch read / URI buffers */

/*
 * DB path resolution and JSON field presence.
 * REMEMBER_DB is tested by invoking the binary without --db via a local helper.
 */

static CmdResult run_remember_raw(const char *const *argv, size_t argc, const char *stdin_data)
{
    /* Like run_remember but does not inject --db (for env tests). */
    CmdResult result = {.out = NULL, .err = NULL, .exit_code = 0};
    int out_pipe[2];
    int err_pipe[2];
    pid_t pid = 0;
    char **av = NULL;
    size_t i = 0;

    if (g_remember_bin == NULL) {
        result.exit_code = EXIT_SPAWN_FAIL;
        result.out = strdup("");
        result.err = strdup("no bin");
        return result;
    }
    /* pipe2(O_CLOEXEC) unavailable on macOS; ends closed before exec */
    // NOLINTNEXTLINE(android-cloexec-pipe)
    if (pipe(out_pipe) != 0 || pipe(err_pipe) != 0) {
        result.exit_code = EXIT_SPAWN_FAIL;
        result.out = strdup("");
        result.err = strdup("pipe");
        return result;
    }
    av = (char **)calloc(argc + 2U, sizeof(*av));
    if (av == NULL) {
        result.exit_code = EXIT_SPAWN_FAIL;
        result.out = strdup("");
        result.err = strdup("oom");
        return result;
    }
    av[0] = (char *)g_remember_bin;
    for (i = 0; i < argc; i++) {
        av[i + 1U] = (char *)argv[i];
    }
    av[argc + 1U] = NULL;

    pid = fork();
    if (pid == 0) {
        (void)dup2(out_pipe[1], STDOUT_FILENO);
        (void)dup2(err_pipe[1], STDERR_FILENO);
        close(out_pipe[0]);
        close(out_pipe[1]);
        close(err_pipe[0]);
        close(err_pipe[1]);
        if (stdin_data == NULL) {
            int dn = open("/dev/null", O_RDONLY | O_CLOEXEC);
            if (dn >= 0) {
                (void)dup2(dn, STDIN_FILENO);
                close(dn);
            }
        }
        execv(g_remember_bin, av);
        _exit(EXIT_SPAWN_FAIL);
    }
    free((void *)av);
    close(out_pipe[1]);
    close(err_pipe[1]);
    /* simplified: ignore stdin_data for raw helper */
    (void)stdin_data;
    {
        char buf[READ_BUFSIZE];
        ssize_t n = 0;
        size_t olen = 0;
        size_t elen = 0;
        char *ob = (char *)malloc(1);
        char *eb = (char *)malloc(1);
        if (ob) {
            ob[0] = '\0';
        }
        if (eb) {
            eb[0] = '\0';
        }
        while ((n = read(out_pipe[0], buf, sizeof(buf))) > 0) {
            char *nb = (char *)realloc(ob, olen + (size_t)n + 1U);
            if (!nb) {
                break;
            }
            ob = nb;
            memcpy(ob + olen, buf, (size_t)n);
            olen += (size_t)n;
            ob[olen] = '\0';
        }
        while ((n = read(err_pipe[0], buf, sizeof(buf))) > 0) {
            char *nb = (char *)realloc(eb, elen + (size_t)n + 1U);
            if (!nb) {
                break;
            }
            eb = nb;
            memcpy(eb + elen, buf, (size_t)n);
            elen += (size_t)n;
            eb[elen] = '\0';
        }
        close(out_pipe[0]);
        close(err_pipe[0]);
        result.out = ob ? ob : strdup("");
        result.err = eb ? eb : strdup("");
    }
    {
        int st = 0;
        (void)waitpid(pid, &st, 0);
        result.exit_code = WIFEXITED(st) ? WEXITSTATUS(st) : EXIT_SPAWN_FAIL;
    }
    return result;
}

TEST(db_flag_isolates_stores)
{
    char *db1 = make_temp_db_path();
    char *db2 = make_temp_db_path();
    CmdResult r;
    CmdResult g;
    const char *a[] = {"add", "only in db1"};
    const char *gargs[] = {"get", "--json", "1"};
    ASSERT_TRUE(db1 != NULL && db2 != NULL);
    r = run_remember(db1, a, sizeof(a) / sizeof(a[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    g = run_remember(db2, gargs, sizeof(gargs) / sizeof(gargs[0]), NULL);
    ASSERT_EQ_INT(g.exit_code, 2);
    cmd_result_free(&g);
    g = run_remember(db1, gargs, sizeof(gargs) / sizeof(gargs[0]), NULL);
    ASSERT_EQ_INT(g.exit_code, 0);
    ASSERT_STR_CONTAINS(g.out, "only in db1");
    cmd_result_free(&g);
    free(db1);
    free(db2);
}

TEST(remember_db_env_used_when_no_flag)
{
    char *db = make_temp_db_path();
    CmdResult r;
    CmdResult g;
    const char *a[] = {"add", "via env db"};
    const char *gargs[] = {"get", "--json", "1"};
    char *old = NULL;
    ASSERT_TRUE(db != NULL);
    if (db == NULL) {
        return;
    }
    /* single-threaded test; env funcs have no portable reentrant variant */
    // NOLINTNEXTLINE(concurrency-mt-unsafe)
    old = getenv("REMEMBER_DB");
    /* Copy now: a later setenv may invalidate the getenv-returned string (CERT ENV31-C). */
    old = (old != NULL) ? strdup(old) : NULL;
    /* single-threaded test; env funcs have no portable reentrant variant */
    // NOLINTNEXTLINE(concurrency-mt-unsafe)
    ASSERT_EQ_INT(setenv("REMEMBER_DB", db, 1), 0);
    r = run_remember_raw(a, 2, NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    g = run_remember_raw(gargs, 3, NULL);
    ASSERT_EQ_INT(g.exit_code, 0);
    ASSERT_STR_CONTAINS(g.out, "via env db");
    cmd_result_free(&g);
    if (old != NULL) {
        /* single-threaded test; env funcs have no portable reentrant variant */
        // NOLINTNEXTLINE(concurrency-mt-unsafe)
        (void)setenv("REMEMBER_DB", old, 1);
        free(old);
    } else {
        /* single-threaded test; env funcs have no portable reentrant variant */
        // NOLINTNEXTLINE(concurrency-mt-unsafe)
        (void)unsetenv("REMEMBER_DB");
    }
    free(db);
}

TEST(db_flag_wins_over_env)
{
    char *db_flag = make_temp_db_path();
    char *db_env = make_temp_db_path();
    CmdResult r;
    CmdResult g;
    const char *a[] = {"add", "flag wins"};
    const char *gargs[] = {"get", "--json", "1"};
    ASSERT_TRUE(db_flag != NULL && db_env != NULL);
    if (db_flag == NULL || db_env == NULL) {
        free(db_flag);
        free(db_env);
        return;
    }
    /* single-threaded test; env funcs have no portable reentrant variant */
    // NOLINTNEXTLINE(concurrency-mt-unsafe)
    ASSERT_EQ_INT(setenv("REMEMBER_DB", db_env, 1), 0);
    r = run_remember(db_flag, a, sizeof(a) / sizeof(a[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    g = run_remember(db_env, gargs, sizeof(gargs) / sizeof(gargs[0]), NULL);
    ASSERT_EQ_INT(g.exit_code, 2);
    cmd_result_free(&g);
    g = run_remember(db_flag, gargs, sizeof(gargs) / sizeof(gargs[0]), NULL);
    ASSERT_EQ_INT(g.exit_code, 0);
    cmd_result_free(&g);
    /* single-threaded test; env funcs have no portable reentrant variant */
    // NOLINTNEXTLINE(concurrency-mt-unsafe)
    (void)unsetenv("REMEMBER_DB");
    free(db_flag);
    free(db_env);
}

TEST(json_entry_has_required_fields)
{
    char *db = make_temp_db_path();
    CmdResult r;
    CmdResult g;
    const char *a[] = {"add", "--tag", "t", "--as", "tool", "fields check"};
    const char *gargs[] = {"get", "--json", "1"};
    ASSERT_TRUE(db != NULL);
    r = run_remember(db, a, sizeof(a) / sizeof(a[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    g = run_remember(db, gargs, sizeof(gargs) / sizeof(gargs[0]), NULL);
    ASSERT_EQ_INT(g.exit_code, 0);
    ASSERT_STR_CONTAINS(g.out, "\"version\":1");
    ASSERT_STR_CONTAINS(g.out, "\"id\":");
    ASSERT_STR_CONTAINS(g.out, "\"body\":");
    ASSERT_STR_CONTAINS(g.out, "\"tags\":");
    ASSERT_STR_CONTAINS(g.out, "\"created_by\":");
    ASSERT_STR_CONTAINS(g.out, "\"created_at\":");
    ASSERT_STR_CONTAINS(g.out, "\"updated_at\":");
    /* ISO-8601 UTC ends with Z */
    ASSERT_STR_CONTAINS(g.out, "Z");
    cmd_result_free(&g);
    free(db);
}

TEST(second_add_gets_id_two)
{
    char *db = make_temp_db_path();
    CmdResult r1;
    CmdResult r2;
    const char *a1[] = {"add", "first"};
    const char *a2[] = {"add", "second"};
    ASSERT_TRUE(db != NULL);
    r1 = run_remember(db, a1, sizeof(a1) / sizeof(a1[0]), NULL);
    r2 = run_remember(db, a2, sizeof(a2) / sizeof(a2[0]), NULL);
    ASSERT_EQ_INT(r1.exit_code, 0);
    ASSERT_EQ_INT(r2.exit_code, 0);
    ASSERT_EQ_INT(parse_id_stdout(r1.out), 1);
    ASSERT_EQ_INT(parse_id_stdout(r2.out), 2);
    cmd_result_free(&r1);
    cmd_result_free(&r2);
    free(db);
}

/* Path policy: :memory: and file: URIs are silent data-loss footguns — reject. */
TEST(db_rejects_memory_uri)
{
    char *db = make_temp_db_path();
    CmdResult r;
    const char *args[] = {"add", "should not store"};
    ASSERT_TRUE(db != NULL);
    /* Override harness --db by putting :memory: after inject... run_remember always
       injects --db first. Pass path as the harness db so the resolved CLI path is
       :memory:. */
    r = run_remember(":memory:", args, sizeof(args) / sizeof(args[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STR_CONTAINS(r.err, "regular file");
    ASSERT_TRUE(str_is_blank(r.out));
    cmd_result_free(&r);
    free(db);
}

TEST(db_rejects_file_uri)
{
    char *db = make_temp_db_path();
    char uri[URI_BUFSIZE];
    CmdResult r;
    const char *args[] = {"add", "should not store"};
    ASSERT_TRUE(db != NULL);
    (void)snprintf(uri, sizeof(uri), "file:%s", db);
    r = run_remember(uri, args, sizeof(args) / sizeof(args[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STR_CONTAINS(r.err, "regular file");
    ASSERT_TRUE(str_is_blank(r.out));
    cmd_result_free(&r);
    free(db);
}

TEST(db_rejects_dash)
{
    CmdResult r;
    const char *args[] = {"add", "should not store"};
    r = run_remember("-", args, sizeof(args) / sizeof(args[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STREQ(r.err, "remember: database path cannot be \"-\". Give a file path for the brain "
                        "instead, because remember does not read or write a brain through stdin "
                        "or stdout.\n");
    ASSERT_TRUE(str_is_blank(r.out));
    cmd_result_free(&r);
}

void register_json_db_config_tests(void)
{
    RUN_TEST(db_flag_isolates_stores);
    RUN_TEST(remember_db_env_used_when_no_flag);
    RUN_TEST(db_flag_wins_over_env);
    RUN_TEST(json_entry_has_required_fields);
    RUN_TEST(second_add_gets_id_two);
    RUN_TEST(db_rejects_memory_uri);
    RUN_TEST(db_rejects_file_uri);
    RUN_TEST(db_rejects_dash);
}
