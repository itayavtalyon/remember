#include "appio.h"
#include "cmd_plugin.h"
#include "diag.h"
#include "events.h"
#include "failing_stream.h"
#include "fileio.h"
#include "harness.h"
#include "plugin_settings.h"
#include "plugin_trust.h"
#include "register.h"
#include "remember.h"
#include "remember_app.h"
#include "remember_env.h"
#include "settings.h"
#include "test.h"
#include "test_alloc.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* Plan 34 (specs/PLUGIN-CLI.md). */
// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,readability-identifier-length,bugprone-easily-swappable-parameters,concurrency-mt-unsafe,bugprone-multi-level-implicit-pointer-conversion,android-cloexec-open,android-cloexec-dup,android-cloexec-pipe,hicpp-signed-bitwise,bugprone-implicit-widening-of-multiplication-result,readability-implicit-bool-conversion)

static bool yes_confirm(void *ctx, const char *kind, const char *name, const char *body)
{
    (void)ctx;
    (void)kind;
    (void)name;
    (void)body;
    return true;
}

static bool no_confirm(void *ctx, const char *kind, const char *name, const char *body)
{
    (void)ctx;
    (void)kind;
    (void)name;
    (void)body;
    return false;
}

typedef struct {
    char *root;
    char *saved_xdg;
    char *saved_home;
    char *db;
    bool had_xdg;
    bool had_home;
    char pad_[6];
} Home;

static Home home_begin(void)
{
    Home home;
    const char *xdg = getenv("XDG_DATA_HOME");
    const char *old_home = getenv("HOME");
    char pattern[] = "/tmp/plugin-cli-XXXXXX";

    memset(&home, 0, sizeof(home));
    home.root = mkdtemp(pattern);
    if (home.root == NULL) {
        return home;
    }
    home.root = strdup(home.root);
    home.had_xdg = xdg != NULL;
    home.had_home = old_home != NULL;
    home.saved_xdg = xdg != NULL ? strdup(xdg) : NULL;
    home.saved_home = old_home != NULL ? strdup(old_home) : NULL;
    setenv("XDG_DATA_HOME", home.root, 1);
    setenv("HOME", home.root, 1);
    home.db = make_temp_db_path();
    return home;
}

static void home_end(Home *home)
{
    RememberEnv none;

    memset(&none, 0, sizeof(none));
    cmd_plugin_set_host(NULL);
    cmd_plugin_set_terminal(-1);
    plugin_log_set_follow_rounds(-1);
    events_set_processes(true);
    if (home->had_xdg && home->saved_xdg != NULL) {
        setenv("XDG_DATA_HOME", home->saved_xdg, 1);
    } else {
        unsetenv("XDG_DATA_HOME");
    }
    if (home->had_home && home->saved_home != NULL) {
        setenv("HOME", home->saved_home, 1);
    }
    if (home->root != NULL) {
        harness_remove_tree(home->root);
    }
    free(home->root);
    free(home->saved_xdg);
    free(home->saved_home);
    free(home->db);
}

static void allow_yes(void)
{
    static RememberEnv env;
    static bool ready = false;

    if (!ready) {
        memset(&env, 0, sizeof(env));
        env.confirm = yes_confirm;
        ready = true;
    }
    cmd_plugin_set_host(&env);
}

static int run_at(Home *home, bool json, const char **args, int argc, char **out, char **err)
{
    char **argv = NULL;
    int i = 0;
    int n = 0;
    size_t out_len = 0;
    size_t err_len = 0;
    FILE *fout = NULL;
    FILE *ferr = NULL;
    int rc = 0;

    n = argc + (json ? 4 : 3);
    argv = (char **)calloc((size_t)n + 1U, sizeof(*argv));
    if (argv == NULL) {
        return 127;
    }
    argv[0] = (char *)"remember";
    argv[1] = (char *)"--db";
    argv[2] = home->db;
    if (json) {
        argv[3] = (char *)"--json";
    }
    for (i = 0; i < argc; i++) {
        argv[(json ? 4 : 3) + i] = (char *)args[i];
    }
    fout = open_memstream(out, &out_len);
    ferr = open_memstream(err, &err_len);
    rc = remember_run(n, argv, fout, ferr);
    (void)fclose(fout);
    (void)fclose(ferr);
    free(argv);
    return rc;
}

static void drop_run(char **out, char **err)
{
    free(*out);
    free(*err);
    *out = NULL;
    *err = NULL;
}

static void iso_at(time_t instant, char *buf, size_t cap);

static void write_plugin(const char *dir, const char *doc)
{
    char path[512];

    ASSERT_EQ_INT(mkdir(dir, 0700), 0);
    (void)snprintf(path, sizeof(path), "%s/plugin.json", dir);
    harness_write_file(path, doc);
}

#define WAKE_DOC                                                                                   \
    "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"wake\",\"plugin_version\":\"0.1."    \
    "0\",\"protocol\":1,\"actions\":[{\"name\":\"run\",\"events\":[\"memory.created\"],\"run\":{"  \
    "\"command\":[\"/bin/echo\",\"hi\"]}}]}"

TEST(plugin_search_dirs_orders_the_daemon_dir_first)
{
    const char *out[2];
    size_t n = plugin_search_dirs(NULL, "/plugins", out, 2);

    ASSERT_EQ_INT((int)n, 1);
    ASSERT_STREQ(out[0], "/plugins");
    n = plugin_search_dirs("/daemon", "/plugins", out, 2);
    ASSERT_EQ_INT((int)n, 2);
    ASSERT_STREQ(out[0], "/daemon");
    ASSERT_STREQ(out[1], "/plugins");
    ASSERT_EQ_INT((int)plugin_search_dirs("", "", out, 2), 0);
}

TEST(plugin_hook_writes_enabled_user_layer)
{
    Home home = home_begin();
    const char *args[] = {"plugin",    "hook", "wake",    "--command",
                          "/bin/echo", "hi",   "--event", "memory.created"};
    char *out = NULL;
    char *err = NULL;
    const char *get[] = {"settings", "get", "plugin.wake.enabled", "--value"};
    int rc = 0;

    allow_yes();
    rc = run_at(&home, false, args, 8, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    drop_run(&out, &err);
    out = NULL;
    err = NULL;
    rc = run_at(&home, false, get, 4, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STREQ(out, "true\n");
    drop_run(&out, &err);
    home_end(&home);
}

TEST(plugin_hook_disabled_no_row)
{
    Home home = home_begin();
    const char *args[] = {"plugin",    "hook",    "wake",           "--command",
                          "/bin/echo", "--event", "memory.created", "--disabled"};
    const char *get[] = {"settings", "get", "plugin.wake.enabled", "--value"};
    char *out = NULL;
    char *err = NULL;
    int rc = 0;

    allow_yes();
    rc = run_at(&home, false, args, 8, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    drop_run(&out, &err);
    out = NULL;
    err = NULL;
    rc = run_at(&home, false, get, 4, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STREQ(out, "false\n");
    drop_run(&out, &err);
    home_end(&home);
}

TEST(plugin_hook_url_expand_creates_url_expand)
{
    Home home = home_begin();
    const char *args[] = {"plugin",    "hook",    "url-expand",    "--command",
                          "/bin/echo", "--event", "memory.created"};
    const char *get[] = {"settings", "get", "plugin.url_expand.enabled", "--value"};
    char *out = NULL;
    char *err = NULL;
    int rc = 0;

    allow_yes();
    rc = run_at(&home, true, args, 7, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(out, "\"name\":\"url_expand\"");
    drop_run(&out, &err);
    out = NULL;
    err = NULL;
    rc = run_at(&home, false, get, 4, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STREQ(out, "true\n");
    drop_run(&out, &err);
    home_end(&home);
}

TEST(plugin_enable_disable_scope_brain)
{
    Home home = home_begin();
    const char *hook[] = {"plugin",    "hook",    "wake",           "--command",
                          "/bin/echo", "--event", "memory.created", "--disabled"};
    const char *on[] = {"plugin", "enable", "wake", "--scope", "brain"};
    const char *off[] = {"plugin", "disable", "wake", "--scope", "brain"};
    const char *brain[] = {"settings", "get", "plugin.wake.enabled", "--scope", "brain", "--value"};
    const char *user[] = {"settings", "get", "plugin.wake.enabled", "--scope", "user", "--value"};
    char *out = NULL;
    char *err = NULL;
    int rc = 0;

    allow_yes();
    rc = run_at(&home, false, hook, 8, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    drop_run(&out, &err);
    out = NULL;
    err = NULL;
    rc = run_at(&home, false, on, 5, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    drop_run(&out, &err);
    out = NULL;
    err = NULL;
    rc = run_at(&home, false, brain, 6, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STREQ(out, "true\n");
    drop_run(&out, &err);
    out = NULL;
    err = NULL;
    rc = run_at(&home, false, user, 6, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STREQ(out, "(unset)\n");
    drop_run(&out, &err);
    out = NULL;
    err = NULL;
    rc = run_at(&home, false, off, 5, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    drop_run(&out, &err);
    out = NULL;
    err = NULL;
    rc = run_at(&home, false, brain, 6, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STREQ(out, "false\n");
    drop_run(&out, &err);
    home_end(&home);
}

TEST(plugin_add_update_confirms_and_rehashes)
{
    Home home = home_begin();
    char dir[256];
    char path[300];
    const char *args[] = {"plugin", "add", dir};
    char *out = NULL;
    char *err = NULL;
    char *trust_path = NULL;
    int rc = 0;

    (void)snprintf(dir, sizeof(dir), "%s/src", home.root);
    (void)snprintf(path, sizeof(path), "%s/plugin.json", dir);
    write_plugin(dir, WAKE_DOC);
    allow_yes();
    rc = run_at(&home, true, args, 3, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(out, "\"updated\":false");
    drop_run(&out, &err);
    trust_path = harness_side_path(home.root, "/remember/trust.json");
    /* XDG_DATA_HOME/remember/trust.json */
    {
        char built[512];
        char *trust1 = NULL;
        char *trust2 = NULL;
        size_t len = 0;

        (void)snprintf(built, sizeof(built), "%s/remember/trust.json", home.root);
        trust1 = harness_read_file(built, &len);
        ASSERT_TRUE(trust1 != NULL);
        harness_write_file(path, WAKE_DOC "\n");
        /* A changed byte in the folder. The extra newline is outside the JSON the parser read
           the first time; rewriting the file with a description changes the hash. */
        harness_write_file(
            path, "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"wake\","
                  "\"plugin_version\":\"0.1.0\",\"protocol\":1,\"description\":\"edited\","
                  "\"actions\":[{\"name\":\"run\",\"events\":[\"memory.created\"],\"run\":{"
                  "\"command\":[\"/bin/echo\",\"hi\"]}}]}");
        out = NULL;
        err = NULL;
        rc = run_at(&home, true, args, 3, &out, &err);
        ASSERT_EQ_INT(rc, 0);
        ASSERT_STR_CONTAINS(out, "\"updated\":true");
        trust2 = harness_read_file(built, &len);
        ASSERT_TRUE(trust2 != NULL);
        if (trust1 != NULL && trust2 != NULL) {
            ASSERT_TRUE(strcmp(trust1, trust2) != 0);
        }
        drop_run(&out, &err);
        free(trust1);
        free(trust2);
    }
    free(trust_path);
    home_end(&home);
}

TEST(plugin_missing_c19)
{
    Home home = home_begin();
    char dir[256];
    const char *add[] = {"plugin", "add", dir};
    const char *rm[] = {"plugin", "remove", "wake"};
    const char *list[] = {"plugin", "list"};
    char *out = NULL;
    char *err = NULL;
    int rc = 0;

    (void)snprintf(dir, sizeof(dir), "%s/src", home.root);
    write_plugin(dir, WAKE_DOC);
    allow_yes();
    rc = run_at(&home, false, add, 3, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    drop_run(&out, &err);
    out = NULL;
    err = NULL;
    rc = run_at(&home, false, rm, 3, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    drop_run(&out, &err);
    out = NULL;
    err = NULL;
    rc = run_at(&home, false, list, 2, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(err, "plugin \"wake\" is turned on for this brain but isn't installed. "
                             "The brain's setting \"plugin.wake.enabled\" is still there.");
    ASSERT_STR_CONTAINS(err, "Install it with 'remember plugin add <folder>'.");
    ASSERT_STR_CONTAINS(out, "wake");
    ASSERT_STR_CONTAINS(out, "index off");
    ASSERT_STR_CONTAINS(out, "missing");
    drop_run(&out, &err);
    home_end(&home);
}

TEST(plugin_remove_keeps_data_c37)
{
    Home home = home_begin();
    char dir[256];
    char data[512];
    const char *add[] = {"plugin", "add", dir};
    const char *rm[] = {"plugin", "remove", "wake"};
    char *out = NULL;
    char *err = NULL;
    struct stat st;
    int rc = 0;

    (void)snprintf(dir, sizeof(dir), "%s/src", home.root);
    write_plugin(dir, WAKE_DOC);
    allow_yes();
    rc = run_at(&home, false, add, 3, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    drop_run(&out, &err);
    (void)snprintf(data, sizeof(data), "%s.d/plugins", home.db);
    ASSERT_EQ_INT(mkdir(data, 0700) == 0 || errno == EEXIST, 1);
    (void)snprintf(data, sizeof(data), "%s.d/plugins/wake", home.db);
    ASSERT_EQ_INT(mkdir(data, 0700) == 0 || errno == EEXIST, 1);
    {
        char marker[600];

        (void)snprintf(marker, sizeof(marker), "%s/note", data);
        harness_write_file(marker, "keep");
    }
    out = NULL;
    err = NULL;
    rc = run_at(&home, false, rm, 3, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(out, "Removed \"wake\".");
    ASSERT_STR_CONTAINS(out, "Its data in 1 brain was kept.");
    ASSERT_STR_CONTAINS(out, "remember plugin remove wake --delete-data");
    ASSERT_EQ_INT(stat(data, &st), 0);
    drop_run(&out, &err);
    home_end(&home);
}

TEST(plugin_remove_delete_data)
{
    Home home = home_begin();
    char dir[256];
    char data[512];
    const char *add[] = {"plugin", "add", dir};
    const char *rm[] = {"plugin", "remove", "wake", "--delete-data"};
    char *out = NULL;
    char *err = NULL;
    struct stat st;
    int rc = 0;

    (void)snprintf(dir, sizeof(dir), "%s/src", home.root);
    write_plugin(dir, WAKE_DOC);
    allow_yes();
    rc = run_at(&home, false, add, 3, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    drop_run(&out, &err);
    (void)snprintf(data, sizeof(data), "%s.d/plugins", home.db);
    ASSERT_EQ_INT(mkdir(data, 0700) == 0 || errno == EEXIST, 1);
    (void)snprintf(data, sizeof(data), "%s.d/plugins/wake", home.db);
    ASSERT_EQ_INT(mkdir(data, 0700) == 0 || errno == EEXIST, 1);
    out = NULL;
    err = NULL;
    rc = run_at(&home, false, rm, 4, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(out, "Removed \"wake\" and deleted its data in 1 brain.");
    ASSERT_STR_CONTAINS(out, "Your memories are not affected. This can't be undone.");
    ASSERT_TRUE(stat(data, &st) != 0);
    drop_run(&out, &err);
    home_end(&home);
}

/* Review of PR 92: a NAME is one plugin name segment. "..", "" and "../.." used to reach
   fileio_remove_tree as <plugins>/.., <plugins>/ and <brain>.d/plugins/../.. */
static void givenInstalledWakeWithData(Home *home, char *data_file, size_t cap)
{
    char dir[256];
    char path[600];
    const char *add[] = {"plugin", "add", dir};
    char *out = NULL;
    char *err = NULL;

    (void)snprintf(dir, sizeof(dir), "%s/src", home->root);
    write_plugin(dir, WAKE_DOC);
    allow_yes();
    ASSERT_EQ_INT(run_at(home, false, add, 3, &out, &err), 0);
    drop_run(&out, &err);
    (void)snprintf(path, sizeof(path), "%s/remember/keep.txt", home->root);
    harness_write_file(path, "keep");
    (void)snprintf(path, sizeof(path), "%s.d/plugins", home->db);
    ASSERT_EQ_INT(mkdir(path, 0700) == 0 || errno == EEXIST, 1);
    (void)snprintf(path, sizeof(path), "%s.d/plugins/wake", home->db);
    ASSERT_EQ_INT(mkdir(path, 0700) == 0 || errno == EEXIST, 1);
    (void)snprintf(data_file, cap, "%s/note", path);
    harness_write_file(data_file, "keep");
}

static void assert_nothing_deleted(const Home *home, const char *data_file)
{
    char path[600];
    struct stat st;

    (void)snprintf(path, sizeof(path), "%s/remember/keep.txt", home->root);
    ASSERT_EQ_INT(stat(path, &st), 0);
    (void)snprintf(path, sizeof(path), "%s/remember/plugins/wake/plugin.json", home->root);
    ASSERT_EQ_INT(stat(path, &st), 0);
    (void)snprintf(path, sizeof(path), "%s/remember/trust.json", home->root);
    ASSERT_EQ_INT(stat(path, &st), 0);
    ASSERT_EQ_INT(stat(data_file, &st), 0);
}

TEST(plugin_remove_of_a_name_that_is_not_a_segment_deletes_nothing)
{
    Home home = home_begin();
    char data_file[700];
    const char *names[] = {"..", "", "../..", "wake/..", "Wake"};
    size_t i = 0;

    givenInstalledWakeWithData(&home, data_file, sizeof(data_file));
    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        const char *rm[] = {"plugin", "remove", names[i], "--delete-data"};
        char *out = NULL;
        char *err = NULL;

        ASSERT_EQ_INT(run_at(&home, false, rm, 4, &out, &err), 0);
        ASSERT_STR_CONTAINS(err, "isn't installed, so there was nothing to remove.");
        drop_run(&out, &err);
        assert_nothing_deleted(&home, data_file);
    }
    home_end(&home);
}

/* One name rule, ^[a-z][a-z0-9_]{0,39}$ (a typed "-" is read as "_"), is checked before any join:
   no command given such a name deletes, creates or reads outside plugins/<name>. */
TEST(plugin_commands_refuse_names_that_are_not_one_plain_segment)
{
    Home home = home_begin();
    char data_file[700];
    char long_name[48];
    char dir[600];
    const char *cmds[] = {"remove", "trust", "enable", "disable", "log", "hook"};
    const char *names[] = {".",    "..",    "a b",  "caf\xc3\xa9", "a/b",
                           "a\\b", ".wake", "Wake", "9a",          long_name};
    size_t cmd = 0;
    size_t seen = 0;
    const struct dirent *ent = NULL;
    DIR *plugins = NULL;

    memset(long_name, 'a', 41U);
    long_name[41] = '\0';
    givenInstalledWakeWithData(&home, data_file, sizeof(data_file));
    for (cmd = 0; cmd < sizeof(cmds) / sizeof(cmds[0]); cmd++) {
        for (size_t idx = 0; idx < sizeof(names) / sizeof(names[0]); idx++) {
            const char *args[] = {"plugin",    cmds[cmd], names[idx],      "--command",
                                  "/bin/echo", "--event", "memory.created"};
            char *out = NULL;
            char *err = NULL;

            (void)run_at(&home, false, args, cmd == 5U ? 7 : 3, &out, &err);
            drop_run(&out, &err);
            assert_nothing_deleted(&home, data_file);
        }
    }
    (void)snprintf(dir, sizeof(dir), "%s/remember/plugins", home.root);
    plugins = opendir(dir);
    ASSERT_TRUE(plugins != NULL);
    while ((ent = readdir(plugins)) != NULL) {
        seen += ent->d_name[0] != '.' ? 1U : 0U;
    }
    (void)closedir(plugins);
    ASSERT_EQ_INT((int)seen, 1); /* only wake */
    home_end(&home);
}

TEST(plugin_trust_and_enable_of_a_path_name_are_not_found)
{
    Home home = home_begin();
    char data_file[700];
    const char *trust[] = {"plugin", "trust", "../plugins/wake"};
    const char *on[] = {"plugin", "enable", "../plugins/wake"};
    char *out = NULL;
    char *err = NULL;

    givenInstalledWakeWithData(&home, data_file, sizeof(data_file));
    ASSERT_EQ_INT(run_at(&home, false, trust, 3, &out, &err), 2);
    drop_run(&out, &err);
    out = NULL;
    err = NULL;
    ASSERT_EQ_INT(run_at(&home, false, on, 3, &out, &err), 2);
    drop_run(&out, &err);
    assert_nothing_deleted(&home, data_file);
    home_end(&home);
}

/* Review of PR 92: the 30-day purge rewrote hooks.log with fopen("w"), so a symlink at that
   path truncated and chmodded the file it pointed at. */
TEST(hooks_log_purge_replaces_a_symlink_and_leaves_its_target)
{
    Home home = home_begin();
    const char *old_line =
        "{\"version\":1,\"at\":\"2000-01-01T00:00:00.000Z\",\"plugin\":\"wake\"}\n"
        "a line with no date\n";
    char target[600];
    char log[600];
    char *after = NULL;
    size_t len = 0;
    struct stat st;

    (void)snprintf(target, sizeof(target), "%s/outside.txt", home.root);
    harness_write_file(target, old_line);
    ASSERT_EQ_INT(chmod(target, 0644), 0);
    (void)snprintf(log, sizeof(log), "%s.d", home.db);
    ASSERT_EQ_INT(mkdir(log, 0700) == 0 || errno == EEXIST, 1);
    (void)snprintf(log, sizeof(log), "%s.d/hooks.log", home.db);
    ASSERT_EQ_INT(symlink(target, log), 0);
    ASSERT_EQ_INT(plugin_hooks_log_append(home.db, "{\"version\":1,\"at\":\"2026-11-18T10:00:00."
                                                   "000Z\",\"plugin\":\"wake\"}"),
                  0);
    after = harness_read_file(target, &len);
    ASSERT_TRUE(after != NULL);
    ASSERT_STREQ(after, old_line);
    ASSERT_EQ_INT(stat(target, &st), 0);
    ASSERT_EQ_INT((int)(st.st_mode & 0777), 0644);
    ASSERT_EQ_INT(lstat(log, &st), 0);
    ASSERT_TRUE(S_ISREG(st.st_mode));
    free(after);
    home_end(&home);
}

/* Review of PR 92: enable used to exit 0 when it could not clear crash_loop in index.json. */
TEST(plugin_enable_fails_when_index_json_cannot_be_updated)
{
    Home home = home_begin();
    char data_file[700];
    char folder[600];
    char index[700];
    const char *on[] = {"plugin", "enable", "wake"};
    char *out = NULL;
    char *err = NULL;
    char *after = NULL;
    size_t len = 0;

    if (geteuid() == 0) {
        home_end(&home);
        return; /* root writes through 0500 */
    }
    givenInstalledWakeWithData(&home, data_file, sizeof(data_file));
    (void)snprintf(folder, sizeof(folder), "%s.d/plugins/wake", home.db);
    (void)snprintf(index, sizeof(index), "%s/index.json", folder);
    harness_write_file(index, "{\"disabled_reason\":\"crash_loop\"}");
    ASSERT_EQ_INT(chmod(folder, 0500), 0);
    ASSERT_EQ_INT(run_at(&home, false, on, 3, &out, &err), 1);
    ASSERT_STR_CONTAINS(err, "can't update index.json.");
    ASSERT_EQ_INT(chmod(folder, 0700), 0);
    after = harness_read_file(index, &len);
    ASSERT_TRUE(after != NULL);
    ASSERT_STREQ(after, "{\"disabled_reason\":\"crash_loop\"}");
    free(after);
    drop_run(&out, &err);
    home_end(&home);
}

TEST(plugin_remove_json_of_a_name_not_installed_has_data)
{
    Home home = home_begin();
    const char *rm[] = {"plugin", "remove", "nosuch"};
    char *out = NULL;
    char *err = NULL;

    ASSERT_EQ_INT(run_at(&home, true, rm, 3, &out, &err), 0);
    ASSERT_STR_CONTAINS(out, "\"data\":{\"name\":\"nosuch\",\"brains\":0,\"deleted\":false}");
    ASSERT_STR_CONTAINS(out, "\"code\":\"plugin_not_installed\"");
    drop_run(&out, &err);
    home_end(&home);
}

/* Review of PR 92: --ack of one name used to write an empty list over a halt file it could not
   read, so every other halted plugin lost its row. */
static char *givenHaltFile(const Home *home, const char *body)
{
    char path[600];

    (void)snprintf(path, sizeof(path), "%s.d", home->db);
    ASSERT_EQ_INT(mkdir(path, 0700) == 0 || errno == EEXIST, 1);
    (void)snprintf(path, sizeof(path), "%s.d/loop-halted.json", home->db);
    harness_write_file(path, body);
    return strdup(path);
}

static void assert_ack_refused_and_file_kept(Home *home, const char *path, const char *body)
{
    const char *ack[] = {"plugin", "status", "--ack", "p0"};
    char *out = NULL;
    char *err = NULL;
    char *after = NULL;
    size_t len = 0;

    ASSERT_EQ_INT(run_at(home, false, ack, 4, &out, &err), 1);
    ASSERT_STR_CONTAINS(err, "can't update the halt record.");
    after = harness_read_file(path, &len);
    ASSERT_TRUE(after != NULL);
    ASSERT_STREQ(after, body);
    free(after);
    drop_run(&out, &err);
}

TEST(plugin_status_ack_keeps_a_halt_file_it_cannot_read)
{
    Home home = home_begin();
    const char *cut = "{\"format\":\"remember-loop-halted\",\"version\":1,\"entries\":[{\"name\":"
                      "\"p0\",\"event_id\":\"e\"},{\"name\":\"p1\"";
    char *big = (char *)malloc(70000U);
    char *path = NULL;
    size_t at = 0;

    ASSERT_TRUE(big != NULL);
    if (big == NULL) {
        home_end(&home);
        return;
    }
    at = (size_t)snprintf(big, 70000U,
                          "{\"format\":\"remember-loop-halted\",\"version\":1,"
                          "\"entries\":[{\"name\":\"p0\",\"event_id\":\"e\"}");
    while (at + 40U < 69000U) {
        at +=
            (size_t)snprintf(big + at, 70000U - at, ",{\"name\":\"q%zu\",\"event_id\":\"e\"}", at);
    }
    (void)snprintf(big + at, 70000U - at, "]}");
    path = givenHaltFile(&home, cut);
    assert_ack_refused_and_file_kept(&home, path, cut);
    free(path);
    path = givenHaltFile(&home, big);
    assert_ack_refused_and_file_kept(&home, path, big);
    free(path);
    free(big);
    home_end(&home);
}

TEST(unknown_field_c35)
{
    Home home = home_begin();
    char dir[256];
    const char *args[] = {"plugin", "add", dir};
    char *out = NULL;
    char *err = NULL;
    int rc = 0;

    (void)snprintf(dir, sizeof(dir), "%s/src", home.root);
    write_plugin(dir,
                 "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"wake\",\"plugin_"
                 "version\":\"0.1.0\",\"protocol\":1,\"extra\":1,\"actions\":[{\"name\":\"run\","
                 "\"events\":[\"memory.created\"],\"run\":{\"command\":[\"/bin/echo\"]}}]}");
    allow_yes();
    rc = run_at(&home, false, args, 3, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(err, "has a field remember doesn't know, \"extra\".");
    ASSERT_STR_CONTAINS(err, "The rest of the file was read.");
    ASSERT_STR_CONTAINS(err, "Remove that field, or update remember if the file came from a newer "
                             "version.");
    drop_run(&out, &err);
    home_end(&home);
}

TEST(hyphen_name_c36)
{
    Home home = home_begin();
    char dir[256];
    const char *args[] = {"plugin", "add", dir};
    char *out = NULL;
    char *err = NULL;
    int rc = 0;

    (void)snprintf(dir, sizeof(dir), "%s/src", home.root);
    write_plugin(dir,
                 "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"url-expand\",\"plugin_"
                 "version\":\"0.1.0\",\"protocol\":1,\"actions\":[{\"name\":\"run\",\"events\":["
                 "\"memory.created\"],\"run\":{\"command\":[\"/bin/echo\"]}}]}");
    allow_yes();
    rc = run_at(&home, false, args, 3, &out, &err);
    ASSERT_EQ_INT(rc, 1);
    ASSERT_STR_CONTAINS(err, "\"url-expand\" in plugin.json can't contain \"-\".");
    ASSERT_STR_CONTAINS(err, "Use \"url_expand\".");
    drop_run(&out, &err);
    home_end(&home);
}

TEST(plugin_status_json_exit_0)
{
    Home home = home_begin();
    const char *args[] = {"plugin", "status"};
    char *out = NULL;
    char *err = NULL;
    int rc = run_at(&home, true, args, 2, &out, &err);

    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(out, "\"type\":\"plugin.status.result\"");
    ASSERT_STR_CONTAINS(out, "\"plugins\":[]");
    ASSERT_STREQ(err, "");
    drop_run(&out, &err);
    home_end(&home);
}

TEST(hooks_log_rotation_5mb_3_files_30_days)
{
    char pattern[] = "/tmp/plugin-log-XXXXXX";
    char *root = mkdtemp(pattern);
    char *brain = NULL;
    char *live = NULL;
    char *big = NULL;
    char *slot3 = NULL;
    struct stat st;
    const size_t big_n = 5U * 1024U * 1024U;
    int i = 0;

    ASSERT_TRUE(root != NULL);
    if (root == NULL) {
        return;
    }
    root = strdup(root);
    brain = harness_side_path(root, "/brain");
    live = harness_side_path(brain, ".d/hooks.log");
    big = (char *)malloc(big_n + 1U);
    ASSERT_TRUE(big != NULL);
    if (big == NULL) {
        free(root);
        free(brain);
        free(live);
        return;
    }
    memset(big, 'a', big_n);
    big[big_n] = '\0';
    for (i = 0; i < 5; i++) {
        big[0] = (char)('a' + i);
        ASSERT_EQ_INT(plugin_hooks_log_append(brain, big), 0);
    }
    ASSERT_EQ_INT(stat(live, &st), 0);
    ASSERT_EQ_INT((st.st_mode & 0777), 0600);
    slot3 = harness_side_path(live, ".3");
    ASSERT_EQ_INT(stat(slot3, &st), 0);
    {
        char *fourth = harness_side_path(live, ".4");

        ASSERT_TRUE(stat(fourth, &st) != 0);
        free(fourth);
    }
    /* Age is a separate log, so the 5 MB files stay out of it. */
    {
        char *brain2 = harness_side_path(root, "/aged");
        char *aged = harness_side_path(brain2, ".d/hooks.log");
        char *body = NULL;
        size_t len = 0;

        ASSERT_EQ_INT(mkdir(brain2, 0700), 0);
        harness_write_file(
            aged, "{\"plugin\":\"wake\",\"at\":\"2000-01-01T00:00:00.000Z\",\"event\":\"ran\"}\n"
                  "{\"plugin\":\"wake\",\"at\":\"2099-01-01T00:00:00.000Z\",\"event\":\"keep\"}\n");
        ASSERT_EQ_INT(plugin_hooks_log_append(brain2, "after"), 0);
        body = harness_read_file(aged, &len);
        ASSERT_TRUE(body != NULL);
        if (body != NULL) {
            ASSERT_TRUE(strstr(body, "2000-01-01") == NULL);
            ASSERT_TRUE(strstr(body, "2099-01-01") != NULL);
            ASSERT_TRUE(strstr(body, "after") != NULL);
        }
        free(body);
        free(aged);
        free(brain2);
    }
    free(slot3);
    free(big);
    free(live);
    free(brain);
    harness_remove_tree(root);
    free(root);
}

TEST(log_follow_json_skipped_source_is_plugin_run)
{
    Home home = home_begin();
    const char *args[] = {"plugin", "log", "wake", "--follow"};
    char *out = NULL;
    char *err = NULL;
    int rc = 0;

    ASSERT_EQ_INT(
        plugin_hooks_log_append(
            home.db,
            "{\"version\":1,\"at\":\"2026-11-18T10:00:00.000Z\",\"event\":\"skipped_source\","
            "\"event_type\":\"memory.created\",\"command\":\"add\",\"origin\":\"sync\","
            "\"plugin\":\"wake\",\"action\":\"run\",\"count\":2}"),
        0);
    plugin_log_set_follow_rounds(0);
    rc = run_at(&home, true, args, 4, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(out, "\"type\":\"plugin.run\"");
    ASSERT_STR_CONTAINS(out, "\"event\":\"skipped_source\"");
    ASSERT_STR_CONTAINS(out, "\"event_type\":\"memory.created\"");
    ASSERT_STR_CONTAINS(out, "\"command\":\"add\"");
    ASSERT_STR_CONTAINS(out, "\"origin\":\"sync\"");
    ASSERT_STR_CONTAINS(out, "\"plugin\":\"wake\"");
    ASSERT_STR_CONTAINS(out, "\"action\":\"run\"");
    ASSERT_STR_CONTAINS(out, "\"count\":2");
    drop_run(&out, &err);
    home_end(&home);
}

static void sleep_ms(long ms)
{
    struct timespec ts = {.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L};

    (void)nanosleep(&ts, NULL);
}

static size_t count_of(const char *text, const char *needle)
{
    size_t n = 0;
    const char *p = text;

    while (p != NULL && (p = strstr(p, needle)) != NULL) {
        n++;
        p += strlen(needle);
    }
    return n;
}

/* Review of PR 92: follow kept one count for hooks.log and stderr.log, so a run written after
   the first scan was skipped and the old stderr line printed again. A child writes the run
   while follow polls stdin (every 200ms), then closes stdin to stop it. */
TEST(log_follow_prints_a_new_run_once_and_a_stderr_line_once)
{
    Home home = home_begin();
    const char *args[] = {"plugin", "log", "wake", "--follow"};
    char path[600];
    char *out = NULL;
    char *err = NULL;
    int fds[2] = {-1, -1};
    int saved = dup(STDIN_FILENO);
    pid_t child = -1;
    int status = 0;
    char stamp[40];
    char first[220];
    char second[220];

    /* The purge drops a record older than 30 days, so the stamps are of now. */
    iso_at(time(NULL), stamp, sizeof(stamp));
    (void)snprintf(first, sizeof(first),
                   "{\"version\":1,\"at\":\"%s\",\"event\":\"memory.created\","
                   "\"plugin\":\"wake\",\"action\":\"run\"}",
                   stamp);
    (void)snprintf(second, sizeof(second),
                   "{\"version\":1,\"at\":\"%s\",\"event\":\"memory.updated\","
                   "\"plugin\":\"wake\",\"action\":\"run\"}",
                   stamp);
    ASSERT_EQ_INT(plugin_hooks_log_append(home.db, first), 0);
    (void)snprintf(path, sizeof(path), "%s.d/plugins", home.db);
    ASSERT_EQ_INT(mkdir(path, 0700) == 0 || errno == EEXIST, 1);
    (void)snprintf(path, sizeof(path), "%s.d/plugins/wake", home.db);
    ASSERT_EQ_INT(mkdir(path, 0700) == 0 || errno == EEXIST, 1);
    (void)snprintf(path, sizeof(path), "%s.d/plugins/wake/stderr.log", home.db);
    harness_write_file(path, "old stderr line\n");
    ASSERT_TRUE(saved >= 0);
    ASSERT_EQ_INT(pipe(fds), 0);
    child = saved >= 0 && fds[0] >= 0 ? fork() : -1;
    if (child < 0) {
        ASSERT_TRUE(child > 0);
        if (saved >= 0) {
            (void)close(saved);
        }
        home_end(&home);
        return;
    }
    if (child == 0) {
        (void)close(fds[0]);
        sleep_ms(300);
        (void)plugin_hooks_log_append(home.db, second);
        sleep_ms(700);
        (void)close(fds[1]);
        _exit(0);
    }
    ASSERT_EQ_INT(close(fds[1]), 0);
    ASSERT_EQ_INT(dup2(fds[0], STDIN_FILENO), STDIN_FILENO);
    ASSERT_EQ_INT(run_at(&home, true, args, 4, &out, &err), 0);
    ASSERT_EQ_INT(dup2(saved, STDIN_FILENO), STDIN_FILENO);
    ASSERT_EQ_INT(close(saved), 0);
    ASSERT_EQ_INT(close(fds[0]), 0);
    ASSERT_EQ_INT((int)waitpid(child, &status, 0), (int)child);
    ASSERT_EQ_INT((int)count_of(out, "\"event\":\"memory.updated\""), 1);
    ASSERT_EQ_INT((int)count_of(out, "\"line\":\"old stderr line\""), 1);
    drop_run(&out, &err);
    home_end(&home);
}

TEST(processes_off_plugin_hook_unsupported)
{
    Home home = home_begin();
    const char *args[] = {"plugin",    "hook",    "wake",          "--command",
                          "/bin/echo", "--event", "memory.created"};
    char *out = NULL;
    char *err = NULL;
    int rc = 0;

    events_set_processes(false);
    rc = run_at(&home, false, args, 7, &out, &err);
    ASSERT_EQ_INT(rc, 1);
    ASSERT_STR_CONTAINS(err, "this build of remember can't start programs, so it can't run "
                             "\"/bin/echo\".");
    ASSERT_STR_CONTAINS(err, "Use a build of remember that can start programs.");
    drop_run(&out, &err);
    home_end(&home);
}

TEST(plugin_log_stdin_wait_times_out_and_stops_on_eof)
{
    int fds[2] = {-1, -1};
    int saved = dup(STDIN_FILENO);
    int rc = 0;

    ASSERT_TRUE(saved >= 0);
    ASSERT_EQ_INT(pipe(fds), 0);
    if (saved < 0 || fds[0] < 0) {
        if (saved >= 0) {
            ASSERT_EQ_INT(close(saved), 0);
        }
        return;
    }
    ASSERT_EQ_INT(dup2(fds[0], STDIN_FILENO), STDIN_FILENO);
    rc = plugin_log_stdin_wait(0);
    ASSERT_EQ_INT(rc, 1);
    ASSERT_EQ_INT(close(fds[1]), 0);
    rc = plugin_log_stdin_wait(0);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_EQ_INT(dup2(saved, STDIN_FILENO), STDIN_FILENO);
    ASSERT_EQ_INT(close(saved), 0);
    ASSERT_EQ_INT(close(fds[0]), 0);
}

static void allow_no(void)
{
    static RememberEnv env;

    memset(&env, 0, sizeof(env));
    env.confirm = no_confirm;
    cmd_plugin_set_host(&env);
}

static char *data_dir_of(const Home *home)
{
    char buf[512];

    (void)snprintf(buf, sizeof(buf), "%s/remember", home->root);
    return strdup(buf);
}

#define RANKER_DOC                                                                                 \
    "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"ranker\",\"plugin_version\":\"0.2."  \
    "0\",\"protocol\":1,\"actions\":[{\"name\":\"index\",\"events\":[\"memory.created\"],\"run\":" \
    "{\"process\":\"once\",\"command\":[\"/bin/echo\"],\"timeout\":\"30s\"}},{\"name\":\"note\","  \
    "\"events\":[\"memory.updated\"],\"run\":{\"process\":\"once\",\"command\":[\"/bin/echo\"],"   \
    "\"timeout\":\"1500ms\"}}],\"filters\":[{\"name\":\"rerank\",\"point\":\"search.results\","    \
    "\"budget\":\"800ms\",\"run\":{\"process\":\"persistent\",\"command\":[\"/bin/echo\"]}}]}"

TEST(plugin_list_show_status_and_json)
{
    Home home = home_begin();
    char dir[256];
    char *out = NULL;
    char *err = NULL;
    const char *add[] = {"plugin", "add", dir};
    const char *list[] = {"plugin", "list"};
    const char *show[] = {"plugin", "show", "ranker"};
    const char *status[] = {"plugin", "status", "ranker"};
    const char *missing[] = {"plugin", "show", "nosuch"};
    const char *usage[] = {"plugin", "show"};
    int rc = 0;

    (void)snprintf(dir, sizeof(dir), "%s/src", home.root);
    write_plugin(dir, RANKER_DOC);
    {
        char nested[300];
        char note[320];

        (void)snprintf(nested, sizeof(nested), "%s/src/nested", home.root);
        (void)snprintf(note, sizeof(note), "%s/src/nested/note.txt", home.root);
        ASSERT_EQ_INT(mkdir(nested, 0700), 0);
        harness_write_file(note, "n\n");
    }
    allow_yes();
    rc = run_at(&home, true, add, 3, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(out, "\"updated\":false");
    drop_run(&out, &err);
    rc = run_at(&home, true, add, 3, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(out, "\"updated\":true");
    drop_run(&out, &err);
    rc = run_at(&home, false, list, 2, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(out, "ranker");
    ASSERT_STR_CONTAINS(out, "enabled");
    ASSERT_STR_CONTAINS(out, "no index");
    drop_run(&out, &err);
    rc = run_at(&home, true, list, 2, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(out, "\"plugin_version\":\"0.2.0\"");
    ASSERT_STR_CONTAINS(out, "\"timeout\":\"30s\"");
    ASSERT_STR_CONTAINS(out, "\"timeout_ms\":1500");
    ASSERT_TRUE(strstr(out, "builtin") == NULL);
    drop_run(&out, &err);
    rc = run_at(&home, false, show, 3, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(out, "trusted");
    ASSERT_STR_CONTAINS(out, "no index");
    drop_run(&out, &err);
    rc = run_at(&home, true, show, 3, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(out, "\"type\":\"plugin.show.result\"");
    ASSERT_STR_CONTAINS(out, "\"trusted\":true");
    drop_run(&out, &err);
    rc = run_at(&home, true, status, 3, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(out, "\"budget\":\"800ms\"");
    ASSERT_STR_CONTAINS(out, "\"point\":\"search.results\"");
    ASSERT_STR_CONTAINS(out, "\"point\":\"action\"");
    drop_run(&out, &err);
    rc = run_at(&home, false, missing, 3, &out, &err);
    ASSERT_EQ_INT(rc, 2);
    ASSERT_STR_CONTAINS(
        err, "no plugin \"nosuch\" Run 'remember plugin list' to see installed plugins.");
    drop_run(&out, &err);
    rc = run_at(&home, false, usage, 2, &out, &err);
    ASSERT_EQ_INT(rc, 1);
    drop_run(&out, &err);
    home_end(&home);
}

TEST(plugin_hook_flags_cwd_and_errors)
{
    Home home = home_begin();
    char cwd[256];
    const char *args[] = {
        "plugin",    "hook",           "url-expand", "--event",      "memory.created",
        "--event",   "memory.updated", "--tag-any",  "alpha",        "--tag-all",
        "beta",      "--created-by",   "human",      "--updated-by", "agent",
        "--bin",     "live",           "--origin",   "sync",         "--not-caused-by",
        "wake",      "--timeout",      "2s",         "--cwd",        cwd,
        "--command", "/bin/echo",      "--",         "--hi"};
    const char *bad_cwd[] = {"plugin",  "hook",           "wake",  "--command", "/bin/echo",
                             "--event", "memory.created", "--cwd", "relative"};
    const char *bad_time[] = {"plugin",  "hook",           "wake",      "--command", "/bin/echo",
                              "--event", "memory.created", "--timeout", "2h"};
    const char *bad_name[] = {"plugin",    "hook",    "Bad",           "--command",
                              "/bin/echo", "--event", "memory.created"};
    char *out = NULL;
    char *err = NULL;
    int rc = 0;

    (void)snprintf(cwd, sizeof(cwd), "~/work");
    allow_yes();
    rc = run_at(&home, true, args, (int)(sizeof(args) / sizeof(args[0])), &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(out, "\"name\":\"url_expand\"");
    drop_run(&out, &err);
    rc = run_at(&home, false, bad_cwd, 9, &out, &err);
    ASSERT_EQ_INT(rc, 1);
    ASSERT_STR_CONTAINS(err, "invalid --cwd");
    drop_run(&out, &err);
    rc = run_at(&home, false, bad_time, 9, &out, &err);
    ASSERT_EQ_INT(rc, 1);
    ASSERT_STR_CONTAINS(err, "invalid --timeout");
    drop_run(&out, &err);
    rc = run_at(&home, false, bad_name, 7, &out, &err);
    ASSERT_EQ_INT(rc, 1);
    ASSERT_STR_CONTAINS(err, "invalid plugin name");
    drop_run(&out, &err);
    home_end(&home);
}

TEST(plugin_add_dev_denied_unhashable_and_terminal)
{
    Home home = home_begin();
    char dir[256];
    char nested[300];
    char link[300];
    char *out = NULL;
    char *err = NULL;
    const char *dev[] = {"plugin", "add", "--dev", dir};
    const char *list[] = {"plugin", "list"};
    int rc = 0;
    int saved = -1;
    int fds[2] = {-1, -1};

    (void)snprintf(dir, sizeof(dir), "%s/src", home.root);
    write_plugin(dir, WAKE_DOC);
    (void)snprintf(nested, sizeof(nested), "%s/nested", dir);
    ASSERT_EQ_INT(mkdir(nested, 0700), 0);
    (void)snprintf(link, sizeof(link), "%s/nested/note.txt", dir);
    harness_write_file(link, "hello\n");
    /* A host callback is enough for --dev. A terminal is required only when no callback is set. */
    allow_yes();
    cmd_plugin_set_terminal(0);
    rc = run_at(&home, false, dev, 4, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    drop_run(&out, &err);
    cmd_plugin_set_terminal(1);
    rc = run_at(&home, true, dev, 4, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(out, "\"dev\":true");
    drop_run(&out, &err);
    rc = run_at(&home, false, list, 2, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(out, "dev");
    drop_run(&out, &err);

    /* A second dev folder exercises the manifest-list append. */
    {
        char dir2[256];
        const char *dev2[] = {"plugin", "add", "--dev", dir2};

        (void)snprintf(dir2, sizeof(dir2), "%s/src2", home.root);
        write_plugin(
            dir2, "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"side\",\"plugin_"
                  "version\":\"0.1.0\",\"protocol\":1,\"actions\":[{\"name\":\"run\",\"events\":["
                  "\"memory.created\"],\"run\":{\"command\":[\"/bin/echo\"]}}]}");
        rc = run_at(&home, false, dev2, 4, &out, &err);
        ASSERT_EQ_INT(rc, 0);
        drop_run(&out, &err);
        rc = run_at(&home, false, list, 2, &out, &err);
        ASSERT_EQ_INT(rc, 0);
        ASSERT_STR_CONTAINS(out, "side");
        drop_run(&out, &err);
    }

    /* No host and no forced terminal: isatty decides, and this process has no terminal. */
    cmd_plugin_set_host(NULL);
    cmd_plugin_set_terminal(-1);
    {
        char plain[256];
        const char *again[] = {"plugin", "add", plain};

        (void)snprintf(plain, sizeof(plain), "%s/plain", home.root);
        write_plugin(plain, RANKER_DOC);
        rc = run_at(&home, false, again, 3, &out, &err);
        ASSERT_EQ_INT(rc, 5);
        drop_run(&out, &err);
        {
            char devdir[256];
            const char *devnone[] = {"plugin", "add", "--dev", devdir};

            (void)snprintf(devdir, sizeof(devdir), "%s/devnone", home.root);
            write_plugin(devdir,
                         "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"lonely\","
                         "\"plugin_version\":\"0.1.0\",\"protocol\":1,\"actions\":[{\"name\":"
                         "\"run\",\"events\":[\"memory.created\"],\"run\":{\"command\":[\"/bin/"
                         "echo\"]}}]}");
            rc = run_at(&home, false, devnone, 4, &out, &err);
            ASSERT_EQ_INT(rc, 5);
            ASSERT_STR_CONTAINS(err, "no terminal to ask you in");
            drop_run(&out, &err);
        }
    }

    /* A real terminal callback reads the typed name from stdin. */
    cmd_plugin_set_terminal(1);
    saved = dup(STDIN_FILENO);
    ASSERT_TRUE(saved >= 0);
    ASSERT_EQ_INT(pipe(fds), 0);
    if (saved >= 0 && fds[0] >= 0) {
        ASSERT_EQ_INT(dup2(fds[0], STDIN_FILENO), STDIN_FILENO);
        ASSERT_EQ_INT((int)write(fds[1], "ranker\n", 7), 7);
        {
            char plain[256];
            const char *again[] = {"plugin", "add", plain};

            (void)snprintf(plain, sizeof(plain), "%s/plain", home.root);
            rc = run_at(&home, false, again, 3, &out, &err);
            ASSERT_EQ_INT(rc, 0);
            drop_run(&out, &err);
        }
        ASSERT_EQ_INT(dup2(saved, STDIN_FILENO), STDIN_FILENO);
        ASSERT_EQ_INT(close(saved), 0);
        ASSERT_EQ_INT(close(fds[0]), 0);
        ASSERT_EQ_INT(close(fds[1]), 0);
    }

    allow_no();
    cmd_plugin_set_terminal(-1);
    {
        char other[256];
        const char *denied[] = {"plugin", "add", other};

        (void)snprintf(other, sizeof(other), "%s/other", home.root);
        write_plugin(
            other, "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"other\",\"plugin_"
                   "version\":\"0.1.0\",\"protocol\":1,\"actions\":[{\"name\":\"run\",\"events\":["
                   "\"memory.created\"],\"run\":{\"command\":[\"/bin/echo\"]}}]}");
        rc = run_at(&home, false, denied, 3, &out, &err);
        ASSERT_EQ_INT(rc, 1);
        ASSERT_STR_CONTAINS(err, "wasn't allowed");
        drop_run(&out, &err);
    }

    allow_yes();
    {
        char bad[256];
        const char *unhash[] = {"plugin", "add", bad};

        char fifo[256];
        char doc[512];

        (void)snprintf(bad, sizeof(bad), "%s/bad", home.root);
        (void)snprintf(fifo, sizeof(fifo), "%s/cmd.pipe", home.root);
        ASSERT_EQ_INT(mkfifo(fifo, 0600), 0);
        (void)snprintf(doc, sizeof(doc),
                       "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"badbin\","
                       "\"plugin_version\":\"0.1.0\",\"protocol\":1,\"actions\":[{\"name\":\"run\","
                       "\"events\":[\"memory.created\"],\"run\":{\"command\":[\"%s\"]}}]}",
                       fifo);
        write_plugin(bad, doc);
        rc = run_at(&home, false, unhash, 3, &out, &err);
        ASSERT_EQ_INT(rc, 1);
        ASSERT_STR_CONTAINS(err, "can't be checked");
        drop_run(&out, &err);
    }

    {
        char tree[256];
        char dest_link[300];
        const char *sym[] = {"plugin", "add", tree};

        (void)snprintf(tree, sizeof(tree), "%s/linked", home.root);
        write_plugin(tree, WAKE_DOC);
        (void)snprintf(dest_link, sizeof(dest_link), "%s/linked/skip", home.root);
        ASSERT_EQ_INT(symlink("note", dest_link), 0);
        rc = run_at(&home, false, sym, 3, &out, &err);
        ASSERT_EQ_INT(rc, 1);
        ASSERT_STR_CONTAINS(err, "can't copy the plugin folder");
        drop_run(&out, &err);
    }
    {
        char tree[256];
        char fifo[300];
        const char *fifo_add[] = {"plugin", "add", tree};

        (void)snprintf(tree, sizeof(tree), "%s/fifo", home.root);
        write_plugin(
            tree, "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"fifoed\",\"plugin_"
                  "version\":\"0.1.0\",\"protocol\":1,\"actions\":[{\"name\":\"run\",\"events\":["
                  "\"memory.created\"],\"run\":{\"command\":[\"/bin/echo\"]}}]}");
        (void)snprintf(fifo, sizeof(fifo), "%s/fifo/pipe", home.root);
        ASSERT_EQ_INT(mkfifo(fifo, 0600), 0);
        rc = run_at(&home, false, fifo_add, 3, &out, &err);
        ASSERT_EQ_INT(rc, 1);
        ASSERT_STR_CONTAINS(err, "can't copy");
        drop_run(&out, &err);
    }
    home_end(&home);
}

TEST(plugin_trust_file_busy_and_unwritable)
{
    Home home = home_begin();
    char dir[256];
    char *out = NULL;
    char *err = NULL;
    char *data = NULL;
    const char *add[] = {"plugin", "add", dir};
    int rc = 0;

    (void)snprintf(dir, sizeof(dir), "%s/src", home.root);
    write_plugin(dir, WAKE_DOC);
    allow_yes();
    rc = run_at(&home, false, add, 3, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    drop_run(&out, &err);
    data = data_dir_of(&home);
    {
        char path[512];
        struct flock whole;
        char other[256];
        const char *second[] = {"plugin", "add", other};

        pid_t holder = -1;

        (void)snprintf(path, sizeof(path), "%s/trust.json.lock", data);
        holder = fork();
        ASSERT_TRUE(holder >= 0);
        if (holder == 0) {
            int held = open(path, O_RDWR | O_CREAT, 0600);

            memset(&whole, 0, sizeof(whole));
            whole.l_type = F_WRLCK;
            whole.l_whence = SEEK_SET;
            if (held < 0 || fcntl(held, F_SETLK, &whole) != 0) {
                _exit(1);
            }
            for (;;) {
                pause();
            }
        }
        {
            /* Wait until the child really holds the lock. */
            int probe_fd = open(path, O_RDWR | O_CREAT, 0600);
            int tries = 0;

            for (tries = 0; probe_fd >= 0 && tries < 500; tries++) {
                struct flock probe;

                memset(&probe, 0, sizeof(probe));
                probe.l_type = F_WRLCK;
                probe.l_whence = SEEK_SET;
                if (fcntl(probe_fd, F_GETLK, &probe) == 0 && probe.l_type != F_UNLCK) {
                    break;
                }
                (void)nanosleep(&(struct timespec){0, 10000000L}, NULL);
            }
            if (probe_fd >= 0) {
                (void)close(probe_fd);
            }
        }
        (void)snprintf(other, sizeof(other), "%s/other", home.root);
        write_plugin(
            other, "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"other\",\"plugin_"
                   "version\":\"0.1.0\",\"protocol\":1,\"actions\":[{\"name\":\"run\",\"events\":["
                   "\"memory.created\"],\"run\":{\"command\":[\"/bin/echo\"]}}]}");
        rc = run_at(&home, false, second, 3, &out, &err);
        kill(holder, SIGTERM);
        (void)waitpid(holder, NULL, 0);
        ASSERT_EQ_INT(rc, 1);
        ASSERT_STR_CONTAINS(err, "trust.json is locked by another process.");
        ASSERT_STR_CONTAINS(err, "Wait a moment and try again.");
        drop_run(&out, &err);
    }
    {
        char trust[512];
        char other[256];
        const char *second[] = {"plugin", "add", other};

        (void)snprintf(trust, sizeof(trust), "%s/trust.json", data);
        harness_write_file(trust, "{");
        (void)snprintf(other, sizeof(other), "%s/other", home.root);
        rc = run_at(&home, false, second, 3, &out, &err);
        ASSERT_EQ_INT(rc, 1);
        ASSERT_STR_CONTAINS(err, "can't read trust.json.");
        ASSERT_STR_CONTAINS(err, "Fix the file or delete it so remember can start a new one.");
        drop_run(&out, &err);
    }
    {
        char lock_path[512];
        const char *rm[] = {"plugin", "remove", "wake"};

        (void)snprintf(lock_path, sizeof(lock_path), "%s/trust.json.lock", data);
        ASSERT_EQ_INT(unlink(lock_path), 0);
        ASSERT_EQ_INT(mkdir(lock_path, 0700), 0);
        rc = run_at(&home, false, rm, 3, &out, &err);
        ASSERT_EQ_INT(rc, 1);
        ASSERT_STR_CONTAINS(err, "can't write trust.json.");
        ASSERT_STR_CONTAINS(err, "Check the disk or drive, then try again.");
        drop_run(&out, &err);
    }
    free(data);
    home_end(&home);
}

TEST(plugin_enable_trust_ack_and_remove_copy)
{
    Home home = home_begin();
    char dir[256];
    char *out = NULL;
    char *err = NULL;
    char *data = NULL;
    const char *add[] = {"plugin", "add", dir};
    int rc = 0;

    (void)snprintf(dir, sizeof(dir), "%s/src", home.root);
    write_plugin(dir, WAKE_DOC);
    allow_yes();
    ASSERT_EQ_INT(run_at(&home, false, add, 3, &out, &err), 0);
    drop_run(&out, &err);
    {
        const char *on[] = {"plugin", "enable", "wake"};
        const char *bad[] = {"plugin", "enable", "missing"};
        const char *scope[] = {"plugin", "disable", "wake", "--scope", "nope"};
        const char *json[] = {"plugin", "disable", "wake", "--scope", "brain"};

        rc = run_at(&home, true, json, 5, &out, &err);
        ASSERT_EQ_INT(rc, 0);
        ASSERT_STR_CONTAINS(out, "\"enabled\":false");
        ASSERT_STR_CONTAINS(out, "\"scope\":\"brain\"");
        drop_run(&out, &err);
        rc = run_at(&home, false, on, 3, &out, &err);
        ASSERT_EQ_INT(rc, 0);
        drop_run(&out, &err);
        /* User and brain rows for the same key take the update branch of note_enabled. */
        rc = run_at(&home, false, (const char *[]){"plugin", "list"}, 2, &out, &err);
        ASSERT_EQ_INT(rc, 0);
        drop_run(&out, &err);
        rc = run_at(&home, false, bad, 3, &out, &err);
        ASSERT_EQ_INT(rc, 2);
        ASSERT_STR_CONTAINS(err, "isn't installed");
        drop_run(&out, &err);
        rc = run_at(&home, false, scope, 5, &out, &err);
        ASSERT_EQ_INT(rc, 1);
        ASSERT_STR_CONTAINS(err, "invalid --scope");
        drop_run(&out, &err);
    }
    {
        char *index = harness_side_path(home.db, ".d/plugins/wake/index.json");
        char *parent = harness_side_path(home.db, ".d/plugins/wake");
        char *plugins = harness_side_path(home.db, ".d/plugins");
        const char *on[] = {"plugin", "enable", "wake"};

        {
            char *side = harness_side_path(home.db, ".d");

            if (mkdir(side, 0700) != 0) {
                ASSERT_EQ_INT(errno, EEXIST);
            }
            free(side);
        }
        ASSERT_EQ_INT(mkdir(plugins, 0700) == 0 || errno == EEXIST, 1);
        ASSERT_EQ_INT(mkdir(parent, 0700), 0);
        harness_write_file(index, "{\"disabled_reason\":\"crash_loop\"}\n");
        rc = run_at(&home, false, on, 3, &out, &err);
        ASSERT_EQ_INT(rc, 0);
        {
            size_t len = 0;
            char *body = harness_read_file(index, &len);

            ASSERT_TRUE(body != NULL);
            ASSERT_STR_CONTAINS(body, "null");
            free(body);
        }
        harness_write_file(index, "{\"disabled_reason\":\"user\"}\n");
        rc = run_at(&home, true, (const char *[]){"plugin", "trust", "wake"}, 3, &out, &err);
        ASSERT_EQ_INT(rc, 0);
        ASSERT_STR_CONTAINS(out, "\"trusted\":true");
        drop_run(&out, &err);
        {
            size_t len = 0;
            char *body = harness_read_file(index, &len);

            ASSERT_TRUE(body != NULL);
            ASSERT_STR_CONTAINS(body, "null");
            free(body);
        }
        free(index);
        free(parent);
        free(plugins);
    }
    {
        char *installed = NULL;
        const char *on[] = {"plugin", "enable", "wake"};

        data = data_dir_of(&home);
        installed = harness_side_path(data, "/plugins/wake/plugin.json");
        harness_write_file(
            installed, "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"wake\",\"plugin_"
                       "version\":\"0.9.0\",\"protocol\":1,\"actions\":[{\"name\":\"run\","
                       "\"events\":[\"memory.created\"],\"run\":{\"command\":[\"/bin/echo\"]}}]}");
        rc = run_at(&home, false, on, 3, &out, &err);
        ASSERT_EQ_INT(rc, 1);
        ASSERT_STR_CONTAINS(err, "changed since you allowed it");
        drop_run(&out, &err);
        free(installed);
    }
    {
        char *halt = harness_side_path(home.db, ".d/loop-halted.json");
        const char *ack[] = {"plugin", "status", "--ack", "wake"};
        const char *named[] = {"plugin", "status", "wake"};

        harness_write_file(
            halt, "{\"format\":\"remember-loop-halted\",\"version\":1,\"entries\":[{\"name\":"
                  "\"wake\",\"event_id\":\"e1\"},{\"nope\":1},{\"name\":\"other\"},{\"name\":"
                  "\"wake\",\"event_id\":\"e2\"}]}");
        rc = run_at(&home, false, named, 3, &out, &err);
        ASSERT_EQ_INT(rc, 0);
        ASSERT_STR_CONTAINS(err, "was stopped after 100 hook runs");
        ASSERT_STR_CONTAINS(err, "plugin status --ack wake");
        drop_run(&out, &err);
        rc = run_at(&home, false, ack, 4, &out, &err);
        ASSERT_EQ_INT(rc, 0);
        drop_run(&out, &err);
        rc = run_at(&home, false, named, 3, &out, &err);
        ASSERT_EQ_INT(rc, 0);
        ASSERT_TRUE(strstr(err, "\"wake\" was stopped") == NULL);
        drop_run(&out, &err);
        free(halt);
    }
    {
        char brain_a[256];
        char brain_b[256];
        char *list = NULL;
        char *dir_a = NULL;
        char *dir_b = NULL;
        const char *rm[] = {"plugin", "remove", "wake"};

        (void)snprintf(brain_a, sizeof(brain_a), "%s/a.db", home.root);
        (void)snprintf(brain_b, sizeof(brain_b), "%s/b.db", home.root);
        list = harness_side_path(data, "/brains.json");
        dir_a = harness_side_path(brain_a, ".d/plugins/wake");
        dir_b = harness_side_path(brain_b, ".d/plugins/wake");
        ASSERT_EQ_INT(mkdir(harness_side_path(brain_a, ".d"), 0700), 0);
        ASSERT_EQ_INT(mkdir(harness_side_path(brain_a, ".d/plugins"), 0700), 0);
        ASSERT_EQ_INT(mkdir(dir_a, 0700), 0);
        ASSERT_EQ_INT(mkdir(harness_side_path(brain_b, ".d"), 0700), 0);
        ASSERT_EQ_INT(mkdir(harness_side_path(brain_b, ".d/plugins"), 0700), 0);
        ASSERT_EQ_INT(mkdir(dir_b, 0700), 0);
        {
            char body[1024];

            (void)snprintf(body, sizeof(body),
                           "{\"format\":\"remember-brains\",\"version\":1,\"brains\":["
                           "{\"path\":\"%s\",\"brain_id\":\"a\",\"added_at\":\"t\"},"
                           "{\"path\":\"%s\",\"brain_id\":\"b\",\"added_at\":\"t\"}]}",
                           brain_a, brain_b);
            harness_write_file(list, body);
        }
        /* The install was replaced with a broken manifest above, but the folder is still there.
           forget still drops the trust record. Restore a readable trust file first: the IO test
           is a different home. */
        rc = run_at(&home, false, rm, 3, &out, &err);
        ASSERT_EQ_INT(rc, 0);
        ASSERT_STR_CONTAINS(out, "brains was kept");
        drop_run(&out, &err);
        free(list);
        free(dir_a);
        free(dir_b);
    }
    free(data);
    home_end(&home);
}

TEST(plugin_log_human_json_stderr_and_since)
{
    Home home = home_begin();
    char *log = NULL;
    char *errlog = NULL;
    char *slot = NULL;
    char *out = NULL;
    char *err = NULL;
    const char *human[] = {"plugin", "log", "wake"};
    const char *as_json[] = {"plugin", "log", "wake"};
    const char *follow[] = {"plugin", "log", "wake", "--follow"};
    const char *since[] = {"plugin", "log", "wake", "--since", "24h"};
    const char *bad[] = {"plugin", "log", "wake", "--since"};
    int rc = 0;

    log = harness_side_path(home.db, ".d/hooks.log");
    slot = harness_side_path(log, ".1");
    errlog = harness_side_path(home.db, ".d/plugins/wake/stderr.log");
    ASSERT_EQ_INT(mkdir(harness_side_path(home.db, ".d"), 0700), 0);
    ASSERT_EQ_INT(mkdir(harness_side_path(home.db, ".d/plugins"), 0700), 0);
    ASSERT_EQ_INT(mkdir(harness_side_path(home.db, ".d/plugins/wake"), 0700), 0);
    harness_write_file(
        log,
        "{\"plugin\":\"wake\",\"at\":\"2026-11-18T10:00:00.000Z\",\"event\":\"ran\","
        "\"action\":\"run\"}\n"
        "{\"plugin\":\"wake\",\"event\":\"ran\",\"action\":\"run\"}\n"
        "{\"plugin\":\"wake\",\"at\":\"2026-11-18T10:00:00.000Z\",\"event\":\"skipped_source\","
        "\"event_type\":\"memory.created\",\"command\":\"add\",\"origin\":\"local\","
        "\"action\":\"run\",\"count\":1}\n"
        "{\"plugin\":\"wake\",\"at\":\"2026-99-18T10:00:00.000Z\",\"event\":\"ran\","
        "\"action\":\"run\"}\n"
        "{\"plugin\":\"other\",\"at\":\"2026-11-18T10:00:00.000Z\",\"event\":\"ran\"}\n");
    harness_write_file(slot,
                       "{\"plugin\":\"wake\",\"at\":\"2026-11-18T09:00:00.000Z\",\"event\":\"ran\","
                       "\"action\":\"run\"}\n");
    harness_write_file(errlog, "first\nsecond\n");
    rc = run_at(&home, false, human, 3, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(out, "skipped \"run\" for 1 memory.created event");
    ASSERT_STR_CONTAINS(out, "ran");
    drop_run(&out, &err);
    rc = run_at(&home, true, as_json, 3, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(out, "\"entries\":[");
    ASSERT_STR_CONTAINS(out, "skipped_source");
    ASSERT_STR_CONTAINS(out, "\"plugin\":\"wake\"");
    drop_run(&out, &err);
    plugin_log_set_follow_rounds(1);
    rc = run_at(&home, true, follow, 4, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(out, "\"type\":\"plugin.stderr\"");
    ASSERT_STR_CONTAINS(out, "\"line\":\"first\"");
    ASSERT_STR_CONTAINS(out, "\"type\":\"plugin.run\"");
    drop_run(&out, &err);
    rc = run_at(&home, false, since, 5, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    drop_run(&out, &err);
    rc = run_at(&home, false, bad, 4, &out, &err);
    ASSERT_EQ_INT(rc, 1);
    ASSERT_STR_CONTAINS(err, "invalid --since");
    drop_run(&out, &err);
    {
        int saved = dup(STDIN_FILENO);
        int nullfd = open("/dev/null", O_RDONLY);

        ASSERT_TRUE(saved >= 0);
        ASSERT_TRUE(nullfd >= 0);
        if (saved >= 0 && nullfd >= 0) {
            ASSERT_EQ_INT(dup2(nullfd, STDIN_FILENO), STDIN_FILENO);
            plugin_log_set_follow_rounds(-1);
            rc = run_at(&home, false, follow, 4, &out, &err);
            ASSERT_EQ_INT(rc, 0);
            drop_run(&out, &err);
            ASSERT_EQ_INT(dup2(saved, STDIN_FILENO), STDIN_FILENO);
            ASSERT_EQ_INT(close(saved), 0);
            ASSERT_EQ_INT(close(nullfd), 0);
        }
    }
    free(log);
    free(slot);
    free(errlog);
    home_end(&home);
}

TEST(plugin_load_dev_and_trust_edges)
{
    Home home = home_begin();
    char dir[256];
    char *data = NULL;
    char *folder = NULL;
    SettingsRegistry *reg = NULL;
    PluginManifestList list;
    PluginTrustInstalled installed;
    char **devs = NULL;
    size_t n = 0;
    int i = 0;
    PluginTrustStatus status = PLUGIN_TRUST_OOM;

    (void)snprintf(dir, sizeof(dir), "%s/src", home.root);
    write_plugin(dir, WAKE_DOC);
    allow_yes();
    cmd_plugin_set_terminal(1);
    {
        const char *dev[] = {"plugin", "add", "--dev", dir};
        char *out = NULL;
        char *err = NULL;

        ASSERT_EQ_INT(run_at(&home, false, dev, 4, &out, &err), 0);
        drop_run(&out, &err);
    }
    data = data_dir_of(&home);
    folder = strdup(dir);
    reg = settings_registry_new();
    ASSERT_TRUE(reg != NULL);
    memset(&list, 0, sizeof(list));
    ASSERT_EQ_INT(plugin_settings_load_dev(folder, reg, &list), PLUGIN_SETTINGS_OK);
    ASSERT_EQ_INT((int)list.count, 1);
    ASSERT_EQ_INT(plugin_settings_load_dev(folder, reg, &list), PLUGIN_SETTINGS_OK);
    ASSERT_EQ_INT((int)list.count, 1);
    {
        char empty[256];
        char bad[256];

        (void)snprintf(empty, sizeof(empty), "%s/empty", home.root);
        (void)snprintf(bad, sizeof(bad), "%s/bad", home.root);
        ASSERT_EQ_INT(mkdir(empty, 0700), 0);
        write_plugin(bad, "{");
        ASSERT_EQ_INT(plugin_settings_load_dev(empty, reg, &list), PLUGIN_SETTINGS_OK);
        ASSERT_EQ_INT(plugin_settings_load_dev(bad, reg, &list), PLUGIN_SETTINGS_OK);
    }
    plugin_manifest_list_free(&list);
    settings_registry_free(reg);

    memset(&installed, 0, sizeof(installed));
    for (i = 0; i < 200 && status != PLUGIN_TRUST_OK; i++) {
        test_alloc_fail_after(i);
        status = plugin_trust_load_folder(folder, "wake", PLUGIN_TRUST_KIND_PLUGIN, getenv("PATH"),
                                          &installed);
        test_alloc_fail_after(-1);
        plugin_trust_installed_free(&installed);
        memset(&installed, 0, sizeof(installed));
    }
    ASSERT_EQ_INT(status, PLUGIN_TRUST_OK);
    status = PLUGIN_TRUST_OOM;
    for (i = 0; i < 200 && status != PLUGIN_TRUST_OK; i++) {
        test_alloc_fail_after(i);
        status = plugin_trust_check_installed_in(data, NULL, "wake", getenv("PATH"));
        test_alloc_fail_after(-1);
    }
    ASSERT_EQ_INT(status, PLUGIN_TRUST_OK);
    status = PLUGIN_TRUST_OOM;
    for (i = 0; i < 80 && status != PLUGIN_TRUST_OK; i++) {
        test_alloc_fail_after(i);
        status = plugin_trust_forget(data, "wake");
        test_alloc_fail_after(-1);
    }
    ASSERT_EQ_INT(status, PLUGIN_TRUST_OK);
    /* Put a dev record back so dev_folders has a path to copy, then sweep. */
    cmd_plugin_set_terminal(1);
    allow_yes();
    {
        const char *dev[] = {"plugin", "add", "--dev", dir};
        char *out = NULL;
        char *err = NULL;

        (void)run_at(&home, false, dev, 4, &out, &err);
        drop_run(&out, &err);
        {
            char dir2[256];
            const char *dev2[] = {"plugin", "add", "--dev", dir2};

            (void)snprintf(dir2, sizeof(dir2), "%s/src2", home.root);
            write_plugin(
                dir2, "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"side\",\"plugin_"
                      "version\":\"0.1.0\",\"protocol\":1,\"actions\":[{\"name\":\"run\","
                      "\"events\":[\"memory.created\"],\"run\":{\"command\":[\"/bin/echo\"]}}]}");
            (void)run_at(&home, false, dev2, 4, &out, &err);
            drop_run(&out, &err);
        }
    }
    n = (size_t)-1;
    for (i = 0; i < 80; i++) {
        size_t k = 0;

        test_alloc_fail_after(i);
        n = plugin_trust_dev_folders(data, &devs);
        test_alloc_fail_after(-1);
        if (n == (size_t)-1) {
            continue;
        }
        for (k = 0; k < n; k++) {
            free(devs[k]);
        }
        free(devs);
        devs = NULL;
        if (n > 0U) {
            break;
        }
    }
    ASSERT_TRUE(n != (size_t)-1 && n > 0U);
    reg = settings_registry_new();
    memset(&list, 0, sizeof(list));
    for (i = 0; i < 40; i++) {
        PluginSettingsStatus st = PLUGIN_SETTINGS_OOM;

        test_alloc_fail_after(i);
        st = plugin_settings_load_dev(folder, reg, &list);
        test_alloc_fail_after(-1);
        if (st == PLUGIN_SETTINGS_OK) {
            break;
        }
        ASSERT_EQ_INT(st, PLUGIN_SETTINGS_OOM);
    }
    plugin_manifest_list_free(&list);
    settings_registry_free(reg);
    free(folder);
    free(data);
    home_end(&home);
}

TEST(plugin_edges_for_copy_trust_and_remove)
{
    Home home = home_begin();
    char dir[256];
    char *out = NULL;
    char *err = NULL;
    char *data = NULL;
    const char *add[] = {"plugin", "add", dir};
    int rc = 0;

    (void)snprintf(dir, sizeof(dir), "%s/src", home.root);
    write_plugin(dir, WAKE_DOC);
    allow_yes();
    events_set_processes(false);
    rc = run_at(&home, false, add, 3, &out, &err);
    events_set_processes(true);
    ASSERT_EQ_INT(rc, 1);
    ASSERT_STR_CONTAINS(err, "can't start programs");
    drop_run(&out, &err);
    out = NULL;
    err = NULL;
    ASSERT_EQ_INT(run_at(&home, false, add, 3, &out, &err), 0);
    drop_run(&out, &err);
    out = NULL;
    err = NULL;
    allow_no();
    rc = run_at(&home, false, add, 3, &out, &err);
    ASSERT_EQ_INT(rc, 1);
    ASSERT_STR_CONTAINS(err, "wasn't allowed");
    drop_run(&out, &err);
    allow_yes();
    {
        char long_cwd[4200];
        const char *bad_cwd[] = {"plugin",  "hook",           "wide",  "--command", "/bin/echo",
                                 "--event", "memory.created", "--cwd", long_cwd};

        memset(long_cwd, 'a', sizeof(long_cwd) - 1U);
        long_cwd[0] = '/';
        long_cwd[sizeof(long_cwd) - 1U] = '\0';
        rc = run_at(&home, false, bad_cwd, 9, &out, &err);
        ASSERT_EQ_INT(rc, 1);
        drop_run(&out, &err);
        bad_cwd[8] = "/tmp";
        rc = run_at(&home, false, bad_cwd, 9, &out, &err);
        ASSERT_EQ_INT(rc, 0);
        drop_run(&out, &err);
    }
    data = data_dir_of(&home);
    {
        char junk[512];
        char userdb[512];
        const char *on[] = {"plugin", "enable", "wake"};

        (void)snprintf(junk, sizeof(junk), "%s/plugins/junk", data);
        ASSERT_EQ_INT(mkdir(junk, 0700), 0);
        (void)snprintf(junk, sizeof(junk), "%s/plugins/junk/plugin.json", data);
        harness_write_file(junk, "{");
        rc = run_at(&home, false, (const char *[]){"plugin", "list"}, 2, &out, &err);
        ASSERT_EQ_INT(rc, 0);
        drop_run(&out, &err);
        out = NULL;
        err = NULL;
        (void)snprintf(userdb, sizeof(userdb), "%s/user.db", data);
        ASSERT_EQ_INT(chmod(userdb, 0), 0);
        rc = run_at(&home, false, on, 3, &out, &err);
        ASSERT_EQ_INT(chmod(userdb, 0600), 0);
        ASSERT_EQ_INT(rc, 1);
        drop_run(&out, &err);
    }
    {
        char *index = harness_side_path(home.db, ".d/plugins/wake/index.json");
        char *parent = harness_side_path(home.db, ".d/plugins/wake");
        char *plugins = harness_side_path(home.db, ".d/plugins");
        char *side = harness_side_path(home.db, ".d");

        if (mkdir(side, 0700) != 0) {
            ASSERT_EQ_INT(errno, EEXIST);
        }
        if (mkdir(plugins, 0700) != 0) {
            ASSERT_EQ_INT(errno, EEXIST);
        }
        if (mkdir(parent, 0700) != 0) {
            ASSERT_EQ_INT(errno, EEXIST);
        }
        harness_write_file(index, "not-json");
        rc = run_at(&home, false, (const char *[]){"plugin", "enable", "wake"}, 3, &out, &err);
        ASSERT_EQ_INT(rc, 1); /* a corrupt index.json may still hold crash_loop */
        drop_run(&out, &err);
        out = NULL;
        err = NULL;
        harness_write_file(index, "{\"disabled_reason\":\"crash_loop\"}\n");
        rc = run_at(&home, true, (const char *[]){"plugin", "status", "wake"}, 3, &out, &err);
        ASSERT_EQ_INT(rc, 0);
        ASSERT_STR_CONTAINS(out, "crash_loop");
        drop_run(&out, &err);
        out = NULL;
        err = NULL;
        free(index);
        free(parent);
        free(plugins);
        free(side);
    }
    {
        char devdir[256];
        const char *dev[] = {"plugin", "add", "--dev", devdir};
        const char *trust[] = {"plugin", "trust", "side"};
        const char *on[] = {"plugin", "enable", "side"};

        cmd_plugin_set_terminal(1);
        (void)snprintf(devdir, sizeof(devdir), "%s/devside", home.root);
        write_plugin(
            devdir, "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"side\",\"plugin_"
                    "version\":\"0.1.0\",\"protocol\":1,\"actions\":[{\"name\":\"run\",\"events\":["
                    "\"memory.created\"],\"run\":{\"command\":[\"/bin/echo\"]}}]}");
        ASSERT_EQ_INT(run_at(&home, false, dev, 4, &out, &err), 0);
        drop_run(&out, &err);
        out = NULL;
        err = NULL;
        rc = run_at(&home, true, on, 3, &out, &err);
        ASSERT_EQ_INT(rc, 0);
        ASSERT_STR_CONTAINS(out, "\"name\":\"side\"");
        drop_run(&out, &err);
        rc = run_at(&home, false, trust, 3, &out, &err);
        ASSERT_EQ_INT(rc, 0);
        drop_run(&out, &err);
    }
    {
        char brain_a[256];
        char brain_b[256];
        char *d = NULL;
        char *p = NULL;
        char *w = NULL;
        char *list = NULL;
        char body[1024];
        const char *rm[] = {"plugin", "remove", "wake", "--delete-data"};

        (void)snprintf(brain_a, sizeof(brain_a), "%s/a.db", home.root);
        (void)snprintf(brain_b, sizeof(brain_b), "%s/b.db", home.root);
        d = harness_side_path(brain_a, ".d");
        p = harness_side_path(brain_a, ".d/plugins");
        w = harness_side_path(brain_a, ".d/plugins/wake");
        if (mkdir(d, 0700) != 0) {
            ASSERT_EQ_INT(errno, EEXIST);
        }
        ASSERT_EQ_INT(mkdir(p, 0700), 0);
        ASSERT_EQ_INT(mkdir(w, 0700), 0);
        free(d);
        free(p);
        free(w);
        d = harness_side_path(brain_b, ".d");
        p = harness_side_path(brain_b, ".d/plugins");
        w = harness_side_path(brain_b, ".d/plugins/wake");
        ASSERT_EQ_INT(mkdir(d, 0700), 0);
        ASSERT_EQ_INT(mkdir(p, 0700), 0);
        ASSERT_EQ_INT(mkdir(w, 0700), 0);
        free(d);
        free(p);
        free(w);
        list = harness_side_path(data, "/brains.json");
        (void)snprintf(body, sizeof(body),
                       "{\"format\":\"remember-brains\",\"version\":1,\"brains\":["
                       "{\"path\":\"%s\",\"brain_id\":\"a\",\"added_at\":\"t\"},"
                       "{\"path\":\"%s\",\"brain_id\":\"b\",\"added_at\":\"t\"}]}",
                       brain_a, brain_b);
        harness_write_file(list, body);
        free(list);
        rc = run_at(&home, true, rm, 4, &out, &err);
        ASSERT_EQ_INT(rc, 0);
        ASSERT_STR_CONTAINS(out, "\"deleted\":true");
        drop_run(&out, &err);
        /* The folder is gone; say the plural sentence through a fresh name's data by removing
           side with two brain dirs. */
    }
    {
        char brain_a[256];
        char brain_b[256];
        char *w = NULL;
        const char *rm[] = {"plugin", "remove", "side", "--delete-data"};

        (void)snprintf(brain_a, sizeof(brain_a), "%s/a.db", home.root);
        (void)snprintf(brain_b, sizeof(brain_b), "%s/b.db", home.root);
        w = harness_side_path(brain_a, ".d/plugins/side");
        ASSERT_EQ_INT(mkdir(w, 0700), 0);
        free(w);
        w = harness_side_path(brain_b, ".d/plugins/side");
        ASSERT_EQ_INT(mkdir(w, 0700), 0);
        free(w);
        rc = run_at(&home, false, rm, 4, &out, &err);
        ASSERT_EQ_INT(rc, 0);
        ASSERT_STR_CONTAINS(out, "deleted its data in");
        ASSERT_STR_CONTAINS(out, "brains");
        drop_run(&out, &err);
    }
    {
        const char *status[] = {"plugin", "status"};

        rc = run_at(&home, false, status, 2, &out, &err);
        /* wake's enabled row may still be set after remove, so status warns it is missing. */
        (void)rc;
        drop_run(&out, &err);
    }
    free(data);
    home_end(&home);
}

TEST(plugin_plugins_dir_and_missing_remove)
{
    Home home = home_begin();
    RememberEnv env;
    char slot[256];
    char src[256];
    char installed[300];
    char *data = NULL;
    char *stock = NULL;
    char *out = NULL;
    char *err = NULL;
    const char *add[] = {"plugin", "add", src};
    const char *missing[] = {"plugin", "remove", "nosuch"};
    const char *rm[] = {"plugin", "remove", "wake"};
    int rc = 0;

    (void)snprintf(slot, sizeof(slot), "%s/slot", home.root);
    ASSERT_EQ_INT(mkdir(slot, 0700), 0);
    (void)snprintf(src, sizeof(src), "%s/src", home.root);
    write_plugin(src, WAKE_DOC);
    memset(&env, 0, sizeof(env));
    env.confirm = yes_confirm;
    env.plugins_dir = slot;
    cmd_plugin_set_host(&env);
    rc = run_at(&home, false, add, 3, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    drop_run(&out, &err);
    out = NULL;
    err = NULL;
    (void)snprintf(installed, sizeof(installed), "%s/wake/plugin.json", slot);
    ASSERT_EQ_INT(access(installed, F_OK), 0);
    data = data_dir_of(&home);
    stock = harness_side_path(data, "/plugins/wake/plugin.json");
    ASSERT_TRUE(access(stock, F_OK) != 0);
    free(stock);
    {
        PluginTrustStatus trusted =
            plugin_trust_check_installed_in(data, slot, "wake", getenv("PATH"));
        PluginTrustStatus absent =
            plugin_trust_check_installed_in(data, slot, "nosuch", getenv("PATH"));

        ASSERT_EQ_INT((int)trusted, (int)PLUGIN_TRUST_OK);
        ASSERT_EQ_INT((int)absent, (int)PLUGIN_TRUST_UNTRUSTED);
    }
    free(data);

    rc = run_at(&home, false, missing, 3, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(err, "isn't installed, so there was nothing to remove.");
    ASSERT_TRUE(strstr(out, "Removed") == NULL);
    drop_run(&out, &err);
    out = NULL;
    err = NULL;

    rc = run_at(&home, false, rm, 3, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(out, "Removed \"wake\".");
    drop_run(&out, &err);
    ASSERT_TRUE(access(installed, F_OK) != 0);
    home_end(&home);
}

TEST(plugin_resolve_plugins_dir_edges)
{
    Home home = home_begin();
    RememberEnv env;
    char huge[4097];
    char small[8];
    char *out = NULL;
    char *err = NULL;
    const char *list[] = {"plugin", "list"};
    const char *set[] = {"plugin", "disable", "wake"};
    int rc = 0;

    memset(huge, 'p', 4096U);
    huge[0] = '/';
    huge[4096U] = '\0';
    memset(&env, 0, sizeof(env));
    env.plugins_dir = huge;
    cmd_plugin_set_host(&env);
    ASSERT_EQ_INT(plugin_resolve_plugins_dir(small, sizeof(small)), -1);
    {
        EngineEnv engine;
        char data[REMEMBER_PATH_MAX];
        char joined[REMEMBER_PATH_MAX];

        engine_env_init(&engine);
        memset(data, 'd', sizeof(data) - 1U);
        data[0] = '/';
        data[sizeof(data) - 1U] = '\0';
        ASSERT_TRUE(engine_env_put(&engine, ENGINE_ENV_DATA_DIR, data));
        app_set_env(&engine);
        cmd_plugin_set_host(NULL);
        ASSERT_EQ_INT(plugin_resolve_plugins_dir(joined, sizeof(joined)), -1);
        app_set_env(NULL);
        cmd_plugin_set_host(&env);
    }
    rc = run_at(&home, false, list, 2, &out, &err);
    ASSERT_EQ_INT(rc, 1);
    ASSERT_STR_CONTAINS(err, "too long");
    drop_run(&out, &err);
    out = NULL;
    err = NULL;

    /* No data dir: the resolver reports that, and a settings write cannot proceed. */
    cmd_plugin_set_host(NULL);
    unsetenv("XDG_DATA_HOME");
    unsetenv("HOME");
    ASSERT_EQ_INT(plugin_resolve_plugins_dir(small, sizeof(small)), 1);
    rc = run_at(&home, false, set, 3, &out, &err);
    ASSERT_EQ_INT(rc, 1);
    drop_run(&out, &err);
    home_end(&home);
}

/* ---- Review of PR 92: tests that kill the surviving mutants, and the decided fixes ---- */

#define HOOK_ARGS_BASE                                                                             \
    "plugin", "hook", "wake", "--command", "/bin/echo", "--event", "memory.created"

static char *read_rel(const char *root, const char *rel)
{
    char path[700];
    size_t len = 0;

    (void)snprintf(path, sizeof(path), "%s%s", root, rel);
    return harness_read_file(path, &len);
}

static int mode_rel(const char *root, const char *rel)
{
    char path[700];
    struct stat st;

    (void)snprintf(path, sizeof(path), "%s%s", root, rel);
    if (stat(path, &st) != 0) {
        return -1;
    }
    return (int)((unsigned)st.st_mode & 0777U);
}

static void install_wake(Home *home)
{
    char dir[256];
    const char *add[] = {"plugin", "add", dir};
    char *out = NULL;
    char *err = NULL;

    (void)snprintf(dir, sizeof(dir), "%s/src", home->root);
    write_plugin(dir, WAKE_DOC);
    allow_yes();
    ASSERT_EQ_INT(run_at(home, false, add, 3, &out, &err), 0);
    drop_run(&out, &err);
}

static void iso_at(time_t instant, char *buf, size_t cap)
{
    struct tm utc;

    ASSERT_TRUE(gmtime_r(&instant, &utc) != NULL);
    (void)strftime(buf, cap, "%Y-%m-%dT%H:%M:%S.000Z", &utc);
}

TEST(the_runner_pins_the_environment_before_any_suite)
{
    const char *home = getenv("HOME");

    ASSERT_TRUE(getenv("REMEMBER_DB") == NULL);
    ASSERT_TRUE(home != NULL);
    if (home != NULL) {
        ASSERT_EQ_INT(strncmp(home, "/tmp/", 5U), 0);
    }
}

/* M02: the copy keeps the owner's exec bit, and no other mode bit. */
TEST(plugin_add_keeps_the_exec_bit_and_drops_the_other_modes)
{
    Home home = home_begin();
    char dir[256];
    char file[300];
    const char *add[] = {"plugin", "add", dir};
    char *out = NULL;
    char *err = NULL;

    (void)snprintf(dir, sizeof(dir), "%s/src", home.root);
    write_plugin(dir, WAKE_DOC);
    (void)snprintf(file, sizeof(file), "%s/run.sh", dir);
    harness_write_file(file, "#!/bin/sh\n");
    ASSERT_EQ_INT(chmod(file, 0755), 0);
    (void)snprintf(file, sizeof(file), "%s/note.txt", dir);
    harness_write_file(file, "note\n");
    ASSERT_EQ_INT(chmod(file, 0666), 0);
    allow_yes();
    ASSERT_EQ_INT(run_at(&home, false, add, 3, &out, &err), 0);
    ASSERT_EQ_INT(mode_rel(home.root, "/remember/plugins/wake/run.sh"), 0700);
    ASSERT_EQ_INT(mode_rel(home.root, "/remember/plugins/wake/note.txt"), 0600);
    drop_run(&out, &err);
    home_end(&home);
}

/* M01: a symlink in the folder is refused, and nothing is installed. */
TEST(plugin_add_refuses_a_symlink_in_the_folder_and_installs_nothing)
{
    Home home = home_begin();
    char dir[256];
    char link[300];
    const char *add[] = {"plugin", "add", dir};
    char *out = NULL;
    char *err = NULL;

    (void)snprintf(dir, sizeof(dir), "%s/src", home.root);
    write_plugin(dir, WAKE_DOC);
    (void)snprintf(link, sizeof(link), "%s/link", dir);
    ASSERT_EQ_INT(symlink("plugin.json", link), 0);
    allow_yes();
    ASSERT_EQ_INT(run_at(&home, false, add, 3, &out, &err), 1);
    ASSERT_STR_CONTAINS(err, "can't copy the plugin folder.");
    ASSERT_EQ_INT(mode_rel(home.root, "/remember/plugins/wake/plugin.json"), -1);
    drop_run(&out, &err);
    home_end(&home);
}

/* M34: a folder 16 levels deep is copied; one 17 levels deep is refused. */
static void given_nested(const char *dir, int levels)
{
    char path[700];
    int i = 0;

    (void)snprintf(path, sizeof(path), "%s", dir);
    for (i = 0; i < levels; i++) {
        size_t n = strlen(path);

        (void)snprintf(path + n, sizeof(path) - n, "/d");
        ASSERT_EQ_INT(mkdir(path, 0700), 0);
    }
    (void)strncat(path, "/leaf.txt", sizeof(path) - strlen(path) - 1U);
    harness_write_file(path, "leaf\n");
}

TEST(plugin_add_copies_16_levels_and_refuses_17)
{
    Home home = home_begin();
    char dir[256];
    const char *add[] = {"plugin", "add", dir};
    char *out = NULL;
    char *err = NULL;

    (void)snprintf(dir, sizeof(dir), "%s/src", home.root);
    write_plugin(dir, WAKE_DOC);
    given_nested(dir, 16);
    allow_yes();
    ASSERT_EQ_INT(run_at(&home, false, add, 3, &out, &err), 0);
    drop_run(&out, &err);
    harness_remove_tree(dir);
    write_plugin(dir, WAKE_DOC);
    given_nested(dir, 17);
    out = NULL;
    err = NULL;
    ASSERT_EQ_INT(run_at(&home, false, add, 3, &out, &err), 1);
    ASSERT_STR_CONTAINS(err, "can't copy the plugin folder.");
    drop_run(&out, &err);
    home_end(&home);
}

/* M36: a refused update puts the installed code back, and leaves no backup folder. */
TEST(a_refused_update_keeps_the_installed_code)
{
    Home home = home_begin();
    char dir[256];
    char file[300];
    char *before = NULL;
    char *after = NULL;
    char *listing = NULL;
    const char *add[] = {"plugin", "add", dir};
    char *out = NULL;
    char *err = NULL;

    install_wake(&home);
    before = read_rel(home.root, "/remember/plugins/wake/plugin.json");
    (void)snprintf(dir, sizeof(dir), "%s/src", home.root);
    (void)snprintf(file, sizeof(file), "%s/extra.txt", dir);
    harness_write_file(file, "new code\n");
    allow_no();
    ASSERT_TRUE(run_at(&home, false, add, 3, &out, &err) != 0);
    after = read_rel(home.root, "/remember/plugins/wake/plugin.json");
    ASSERT_TRUE(before != NULL && after != NULL);
    if (before != NULL && after != NULL) {
        ASSERT_STREQ(after, before);
    }
    ASSERT_EQ_INT(mode_rel(home.root, "/remember/plugins/wake/extra.txt"), -1);
    (void)snprintf(file, sizeof(file), "%s/remember/plugins", home.root);
    {
        char cmd_dir[300];
        size_t found = 0;
        DIR *plugins = NULL;
        const struct dirent *ent = NULL;

        (void)snprintf(cmd_dir, sizeof(cmd_dir), "%s", file);
        plugins = opendir(cmd_dir);
        ASSERT_TRUE(plugins != NULL);
        while (plugins != NULL && (ent = readdir(plugins)) != NULL) {
            if (ent->d_name[0] != '.') {
                found++;
            }
        }
        if (plugins != NULL) {
            (void)closedir(plugins);
        }
        ASSERT_EQ_INT((int)found, 1);
    }
    free(before);
    free(after);
    free(listing);
    drop_run(&out, &err);
    home_end(&home);
}

/* M30: removing a plugin drops its record from trust.json. */
TEST(plugin_remove_drops_the_trust_record)
{
    Home home = home_begin();
    const char *rm[] = {"plugin", "remove", "wake"};
    char *out = NULL;
    char *err = NULL;
    char *trust = NULL;

    install_wake(&home);
    trust = read_rel(home.root, "/remember/trust.json");
    ASSERT_TRUE(trust != NULL);
    if (trust != NULL) {
        ASSERT_STR_CONTAINS(trust, "\"wake\"");
    }
    free(trust);
    ASSERT_EQ_INT(run_at(&home, false, rm, 3, &out, &err), 0);
    trust = read_rel(home.root, "/remember/trust.json");
    ASSERT_TRUE(trust == NULL || strstr(trust, "\"wake\"") == NULL);
    free(trust);
    drop_run(&out, &err);
    home_end(&home);
}

/* M37: the halt file is rewritten 0600 and keeps the other rows. */
TEST(plugin_status_ack_rewrites_the_halt_file_private_and_keeps_other_rows)
{
    Home home = home_begin();
    const char *ack[] = {"plugin", "status", "--ack", "p0"};
    char *out = NULL;
    char *err = NULL;
    char *path =
        givenHaltFile(&home, "{\"format\":\"remember-loop-halted\",\"version\":1,\"entries\":["
                             "{\"name\":\"p0\",\"event_id\":\"e0\"},"
                             "{\"name\":\"p1\",\"event_id\":\"e1\"}]}");
    char *after = NULL;
    size_t len = 0;
    struct stat st;

    ASSERT_EQ_INT(chmod(path, 0644), 0);
    ASSERT_EQ_INT(run_at(&home, false, ack, 4, &out, &err), 0);
    ASSERT_EQ_INT(stat(path, &st), 0);
    ASSERT_EQ_INT((int)((unsigned)st.st_mode & 0777U), 0600);
    after = harness_read_file(path, &len);
    ASSERT_TRUE(after != NULL);
    if (after != NULL) {
        ASSERT_STREQ(after, "{\"format\":\"remember-loop-halted\",\"version\":1,\"entries\":["
                            "{\"name\":\"p1\",\"event_id\":\"e1\"}]}\n");
    }
    free(after);
    free(path);
    drop_run(&out, &err);
    home_end(&home);
}

/* `plugin hook` never replaces (decision pr92-hook-replaces-plugin, A): remove wake first. */
static void drop_wake(Home *home)
{
    const char *rm[] = {"plugin", "remove", "wake"};
    char *out = NULL;
    char *err = NULL;

    ASSERT_EQ_INT(run_at(home, false, rm, 3, &out, &err), 0);
    drop_run(&out, &err);
}

/* M38, M31: the hook's plugin.json is 0600 and carries the working directory. */
TEST(plugin_hook_writes_a_private_manifest_with_its_working_directory)
{
    Home home = home_begin();
    const char *plain[] = {HOOK_ARGS_BASE};
    const char *under[] = {HOOK_ARGS_BASE, "--cwd", "~/sub"};
    const char *absolute[] = {HOOK_ARGS_BASE, "--cwd", "/tmp"};
    char *out = NULL;
    char *err = NULL;
    char *doc = NULL;
    char want[800];

    allow_yes();
    ASSERT_EQ_INT(run_at(&home, false, plain, 7, &out, &err), 0);
    ASSERT_EQ_INT(mode_rel(home.root, "/remember/plugins/wake/plugin.json"), 0600);
    doc = read_rel(home.root, "/remember/plugins/wake/plugin.json");
    (void)snprintf(want, sizeof(want), "\"working_directory\":\"%s\"", home.root);
    ASSERT_TRUE(doc != NULL);
    if (doc != NULL) {
        ASSERT_STR_CONTAINS(doc, want);
    }
    free(doc);
    drop_run(&out, &err);
    out = NULL;
    err = NULL;
    drop_wake(&home);
    ASSERT_EQ_INT(run_at(&home, false, under, 9, &out, &err), 0);
    doc = read_rel(home.root, "/remember/plugins/wake/plugin.json");
    (void)snprintf(want, sizeof(want), "\"working_directory\":\"%s/sub\"", home.root);
    ASSERT_TRUE(doc != NULL);
    if (doc != NULL) {
        ASSERT_STR_CONTAINS(doc, want);
    }
    free(doc);
    drop_run(&out, &err);
    out = NULL;
    err = NULL;
    drop_wake(&home);
    ASSERT_EQ_INT(run_at(&home, false, absolute, 9, &out, &err), 0);
    doc = read_rel(home.root, "/remember/plugins/wake/plugin.json");
    ASSERT_TRUE(doc != NULL);
    if (doc != NULL) {
        ASSERT_STR_CONTAINS(doc, "\"working_directory\":\"/tmp\"");
    }
    free(doc);
    drop_run(&out, &err);
    home_end(&home);
}

/* M13, M14: --timeout takes 1s and 1h, and refuses 999ms and 3601s. */
TEST(plugin_hook_timeout_bounds)
{
    Home home = home_begin();
    const char *low[] = {HOOK_ARGS_BASE, "--timeout", "1s"};
    const char *high[] = {HOOK_ARGS_BASE, "--timeout", "1h"};
    const char *under[] = {HOOK_ARGS_BASE, "--timeout", "999ms"};
    const char *over[] = {HOOK_ARGS_BASE, "--timeout", "3601s"};
    char *out = NULL;
    char *err = NULL;
    char *doc = NULL;

    allow_yes();
    ASSERT_EQ_INT(run_at(&home, false, low, 9, &out, &err), 0);
    doc = read_rel(home.root, "/remember/plugins/wake/plugin.json");
    ASSERT_TRUE(doc != NULL);
    if (doc != NULL) {
        ASSERT_STR_CONTAINS(doc, "\"timeout\":\"1s\"");
    }
    free(doc);
    drop_run(&out, &err);
    out = NULL;
    err = NULL;
    drop_wake(&home);
    ASSERT_EQ_INT(run_at(&home, false, high, 9, &out, &err), 0);
    doc = read_rel(home.root, "/remember/plugins/wake/plugin.json");
    ASSERT_TRUE(doc != NULL);
    if (doc != NULL) {
        ASSERT_STR_CONTAINS(doc, "\"timeout\":\"1h\"");
    }
    free(doc);
    drop_run(&out, &err);
    out = NULL;
    err = NULL;
    ASSERT_EQ_INT(run_at(&home, false, under, 9, &out, &err), 1);
    ASSERT_STR_CONTAINS(err, "invalid --timeout (must be 1s..1h)");
    drop_run(&out, &err);
    out = NULL;
    err = NULL;
    ASSERT_EQ_INT(run_at(&home, false, over, 9, &out, &err), 1);
    ASSERT_STR_CONTAINS(err, "invalid --timeout (must be 1s..1h)");
    drop_run(&out, &err);
    home_end(&home);
}

/* M17: enable clears crash_loop, and only crash_loop. */
TEST(plugin_enable_clears_only_crash_loop)
{
    Home home = home_begin();
    char data_file[700];
    char index[700];
    const char *on[] = {"plugin", "enable", "wake"};
    char *out = NULL;
    char *err = NULL;
    char *after = NULL;
    size_t len = 0;

    givenInstalledWakeWithData(&home, data_file, sizeof(data_file));
    (void)snprintf(index, sizeof(index), "%s.d/plugins/wake/index.json", home.db);
    harness_write_file(index, "{\"disabled_reason\":\"other\"}");
    ASSERT_EQ_INT(run_at(&home, false, on, 3, &out, &err), 0);
    after = harness_read_file(index, &len);
    ASSERT_TRUE(after != NULL);
    if (after != NULL) {
        ASSERT_STREQ(after, "{\"disabled_reason\":\"other\"}");
    }
    free(after);
    harness_write_file(index, "{\"a\":1,\"disabled_reason\":\"crash_loop\",\"b\":2}");
    ASSERT_EQ_INT(run_at(&home, false, on, 3, &out, &err), 0);
    after = harness_read_file(index, &len);
    ASSERT_TRUE(after != NULL);
    if (after != NULL) {
        ASSERT_STREQ(after, "{\"a\":1,\"disabled_reason\":null,\"b\":2}");
        ASSERT_EQ_INT(mode_rel("", index), 0600);
    }
    free(after);
    drop_run(&out, &err);
    home_end(&home);
}

/* Q9: trust prints P34-15 and exits 1 when index.json cannot be updated. */
TEST(plugin_trust_fails_when_index_json_cannot_be_updated)
{
    Home home = home_begin();
    char data_file[700];
    char folder[600];
    char index[700];
    const char *trust[] = {"plugin", "trust", "wake"};
    char *out = NULL;
    char *err = NULL;
    char *after = NULL;
    size_t len = 0;

    if (geteuid() == 0) {
        home_end(&home);
        return; /* root writes through 0500 */
    }
    givenInstalledWakeWithData(&home, data_file, sizeof(data_file));
    (void)snprintf(folder, sizeof(folder), "%s.d/plugins/wake", home.db);
    (void)snprintf(index, sizeof(index), "%s/index.json", folder);
    harness_write_file(index, "{\"disabled_reason\":\"crash_loop\"}");
    ASSERT_EQ_INT(chmod(folder, 0500), 0);
    ASSERT_EQ_INT(run_at(&home, false, trust, 3, &out, &err), 1);
    ASSERT_STR_CONTAINS(err, "can't update index.json.");
    ASSERT_EQ_INT(chmod(folder, 0700), 0);
    after = harness_read_file(index, &len);
    ASSERT_TRUE(after != NULL);
    if (after != NULL) {
        ASSERT_STREQ(after, "{\"disabled_reason\":\"crash_loop\"}");
    }
    free(after);
    drop_run(&out, &err);
    home_end(&home);
}

/* M21: the JSON index words are missing (enabled, no index) and disabled. */
TEST(plugin_json_index_words_follow_the_enabled_state)
{
    Home home = home_begin();
    const char *list[] = {"plugin", "list"};
    const char *show[] = {"plugin", "show", "wake"};
    const char *status[] = {"plugin", "status", "wake"};
    const char *off[] = {"plugin", "disable", "wake"};
    char *out = NULL;
    char *err = NULL;

    install_wake(&home);
    ASSERT_EQ_INT(run_at(&home, true, list, 2, &out, &err), 0);
    ASSERT_STR_CONTAINS(
        out, "\"enabled\":true,\"dev\":false,\"state\":\"installed\",\"index\":\"missing\"");
    drop_run(&out, &err);
    ASSERT_EQ_INT(run_at(&home, true, show, 3, &out, &err), 0);
    ASSERT_STR_CONTAINS(out, "\"index\":\"missing\"");
    drop_run(&out, &err);
    ASSERT_EQ_INT(run_at(&home, true, status, 3, &out, &err), 0);
    ASSERT_STR_CONTAINS(out, "\"disabled_reason\":null");
    ASSERT_STR_CONTAINS(out, "\"index\":{\"state\":\"missing\"");
    drop_run(&out, &err);
    ASSERT_EQ_INT(run_at(&home, false, off, 3, &out, &err), 0);
    drop_run(&out, &err);
    ASSERT_EQ_INT(run_at(&home, true, list, 2, &out, &err), 0);
    ASSERT_STR_CONTAINS(
        out, "\"enabled\":false,\"dev\":false,\"state\":\"installed\",\"index\":\"disabled\"");
    drop_run(&out, &err);
    ASSERT_EQ_INT(run_at(&home, true, show, 3, &out, &err), 0);
    ASSERT_STR_CONTAINS(out, "\"index\":\"disabled\"");
    drop_run(&out, &err);
    ASSERT_EQ_INT(run_at(&home, true, status, 3, &out, &err), 0);
    ASSERT_STR_CONTAINS(out, "\"disabled_reason\":\"user\"");
    ASSERT_STR_CONTAINS(out, "\"index\":{\"state\":\"disabled\"");
    drop_run(&out, &err);
    home_end(&home);
}

/* M24: a disabled_reason in index.json is reported as written, and turns the index state off. */
TEST(plugin_status_reports_the_disabled_reason_of_index_json)
{
    Home home = home_begin();
    char data_file[700];
    char index[700];
    const char *status[] = {"plugin", "status", "wake"};
    char *out = NULL;
    char *err = NULL;

    givenInstalledWakeWithData(&home, data_file, sizeof(data_file));
    (void)snprintf(index, sizeof(index), "%s.d/plugins/wake/index.json", home.db);
    harness_write_file(index, "{\"disabled_reason\":\"crash_loop\"}");
    ASSERT_EQ_INT(run_at(&home, true, status, 3, &out, &err), 0);
    ASSERT_STR_CONTAINS(out, "\"enabled\":true,\"disabled_reason\":\"crash_loop\"");
    ASSERT_STR_CONTAINS(out, "\"index\":{\"state\":\"disabled\"");
    drop_run(&out, &err);
    home_end(&home);
}

/* M22: a brain row beats the user row of the same plugin, in both directions. */
TEST(plugin_list_brain_row_beats_user_row)
{
    Home home = home_begin();
    const char *brain_off[] = {"plugin", "disable", "wake", "--scope", "brain"};
    const char *brain_on[] = {"plugin", "enable", "wake", "--scope", "brain"};
    const char *user_off[] = {"plugin", "disable", "wake"};
    const char *list[] = {"plugin", "list"};
    char *out = NULL;
    char *err = NULL;

    install_wake(&home);
    ASSERT_EQ_INT(run_at(&home, false, brain_off, 5, &out, &err), 0);
    drop_run(&out, &err);
    ASSERT_EQ_INT(run_at(&home, false, list, 2, &out, &err), 0);
    ASSERT_STR_CONTAINS(out, "wake  0.1.0  disabled");
    drop_run(&out, &err);
    ASSERT_EQ_INT(run_at(&home, false, user_off, 3, &out, &err), 0);
    drop_run(&out, &err);
    ASSERT_EQ_INT(run_at(&home, false, brain_on, 5, &out, &err), 0);
    drop_run(&out, &err);
    ASSERT_EQ_INT(run_at(&home, false, list, 2, &out, &err), 0);
    ASSERT_STR_CONTAINS(out, "wake  0.1.0  enabled");
    drop_run(&out, &err);
    home_end(&home);
}

/* M23: a plugin that is turned off and has no folder is not listed as missing. */
TEST(plugin_list_does_not_list_a_turned_off_plugin_with_no_folder)
{
    Home home = home_begin();
    const char *off[] = {"plugin", "disable", "wake"};
    const char *list[] = {"plugin", "list"};
    char folder[600];
    char *out = NULL;
    char *err = NULL;

    install_wake(&home);
    ASSERT_EQ_INT(run_at(&home, false, off, 3, &out, &err), 0);
    drop_run(&out, &err);
    (void)snprintf(folder, sizeof(folder), "%s/remember/plugins/wake", home.root);
    harness_remove_tree(folder);
    out = NULL;
    err = NULL;
    ASSERT_EQ_INT(run_at(&home, false, list, 2, &out, &err), 0);
    ASSERT_STREQ(out, "");
    ASSERT_STREQ(err, "");
    drop_run(&out, &err);
    home_end(&home);
}

/* M32: the enable guard looks in the plugins folder the host set. */
TEST(plugin_enable_checks_trust_in_the_hosts_plugins_folder)
{
    Home home = home_begin();
    static RememberEnv env;
    static char custom[300];
    const char *off[] = {"plugin", "disable", "wake"};
    const char *on[] = {"plugin", "enable", "wake"};
    char *out = NULL;
    char *err = NULL;

    (void)snprintf(custom, sizeof(custom), "%s/custom-plugins", home.root);
    memset(&env, 0, sizeof(env));
    env.confirm = yes_confirm;
    env.plugins_dir = custom;
    cmd_plugin_set_host(&env);
    {
        char dir[256];
        const char *add[] = {"plugin", "add", dir};

        (void)snprintf(dir, sizeof(dir), "%s/src", home.root);
        write_plugin(dir, WAKE_DOC);
        ASSERT_EQ_INT(run_at(&home, false, add, 3, &out, &err), 0);
        drop_run(&out, &err);
    }
    ASSERT_EQ_INT(mode_rel(home.root, "/custom-plugins/wake/plugin.json"), 0600);
    ASSERT_EQ_INT(run_at(&home, false, off, 3, &out, &err), 0);
    drop_run(&out, &err);
    ASSERT_EQ_INT(run_at(&home, false, on, 3, &out, &err), 0);
    drop_run(&out, &err);
    home_end(&home);
}

/* M04: a hooks.log of exactly 5 MiB rotates on the next append. */
TEST(hooks_log_rotates_at_exactly_5_mib)
{
    Home home = home_begin();
    const size_t exact = 5U * 1024U * 1024U;
    char *body = (char *)malloc(exact + 1U);
    char log[700];
    char slot[720];
    struct stat st;

    ASSERT_TRUE(body != NULL);
    if (body == NULL) {
        home_end(&home);
        return;
    }
    memset(body, 'a', exact - 1U);
    body[exact - 1U] = '\n';
    body[exact] = '\0';
    (void)snprintf(log, sizeof(log), "%s.d", home.db);
    ASSERT_EQ_INT(mkdir(log, 0700) == 0 || errno == EEXIST, 1);
    (void)snprintf(log, sizeof(log), "%s.d/hooks.log", home.db);
    harness_write_file(log, body);
    ASSERT_EQ_INT(plugin_hooks_log_append(home.db, "next"), 0);
    (void)snprintf(slot, sizeof(slot), "%s.1", log);
    ASSERT_EQ_INT(stat(slot, &st), 0);
    ASSERT_EQ_INT((int)st.st_size, (int)exact);
    ASSERT_EQ_INT(stat(log, &st), 0);
    ASSERT_EQ_INT((int)st.st_size, 5);
    free(body);
    home_end(&home);
}

/* M06: three rotated files are kept, read oldest first, and a fourth is never read or purged. */
TEST(plugin_log_reads_three_rotated_files_and_purges_them)
{
    Home home = home_begin();
    const char *as_json[] = {"plugin", "log", "wake"};
    char log[700];
    char slot[720];
    char line[200];
    char *out = NULL;
    char *err = NULL;
    char *after = NULL;
    size_t len = 0;
    const char *at3 = NULL;
    const char *at2 = NULL;
    const char *at1 = NULL;
    const char *live = NULL;
    int i = 0;

    (void)snprintf(log, sizeof(log), "%s.d", home.db);
    ASSERT_EQ_INT(mkdir(log, 0700) == 0 || errno == EEXIST, 1);
    (void)snprintf(log, sizeof(log), "%s.d/hooks.log", home.db);
    for (i = 0; i <= 4; i++) {
        (void)snprintf(slot, sizeof(slot), i == 0 ? "%s" : "%s.%d", log, i);
        if (i == 0) {
            (void)snprintf(slot, sizeof(slot), "%s", log);
        }
        (void)snprintf(line, sizeof(line),
                       "{\"plugin\":\"wake\",\"at\":\"2099-01-01T00:00:00.000Z\",\"event\":"
                       "\"slot%d\",\"action\":\"run\"}\n"
                       "{\"plugin\":\"wake\",\"at\":\"2000-01-01T00:00:00.000Z\",\"event\":"
                       "\"old%d\",\"action\":\"run\"}\n",
                       i, i);
        harness_write_file(slot, line);
    }
    ASSERT_EQ_INT(plugin_hooks_log_append(home.db, "{\"plugin\":\"other\"}"), 0);
    ASSERT_EQ_INT(run_at(&home, true, as_json, 3, &out, &err), 0);
    at3 = out != NULL ? strstr(out, "\"event\":\"slot3\"") : NULL;
    at2 = out != NULL ? strstr(out, "\"event\":\"slot2\"") : NULL;
    at1 = out != NULL ? strstr(out, "\"event\":\"slot1\"") : NULL;
    live = out != NULL ? strstr(out, "\"event\":\"slot0\"") : NULL;
    ASSERT_TRUE(at3 != NULL && at2 != NULL && at1 != NULL && live != NULL);
    ASSERT_TRUE(at3 < at2 && at2 < at1 && at1 < live);
    ASSERT_TRUE(strstr(out, "slot4") == NULL);
    ASSERT_TRUE(strstr(out, "old") == NULL);
    drop_run(&out, &err);
    (void)snprintf(slot, sizeof(slot), "%s.3", log);
    after = harness_read_file(slot, &len);
    ASSERT_TRUE(after != NULL);
    if (after != NULL) {
        ASSERT_TRUE(strstr(after, "old3") == NULL);
    }
    free(after);
    (void)snprintf(slot, sizeof(slot), "%s.4", log);
    after = harness_read_file(slot, &len);
    ASSERT_TRUE(after != NULL);
    if (after != NULL) {
        ASSERT_TRUE(strstr(after, "old4") != NULL);
    }
    free(after);
    home_end(&home);
}

/* M03: the append never writes through a symlink at hooks.log. */
TEST(hooks_log_append_refuses_a_symlink_and_leaves_its_target)
{
    Home home = home_begin();
    char target[600];
    char log[600];
    char *after = NULL;
    size_t len = 0;

    (void)snprintf(target, sizeof(target), "%s/outside.txt", home.root);
    harness_write_file(target, "keep\n");
    (void)snprintf(log, sizeof(log), "%s.d", home.db);
    ASSERT_EQ_INT(mkdir(log, 0700) == 0 || errno == EEXIST, 1);
    (void)snprintf(log, sizeof(log), "%s.d/hooks.log", home.db);
    ASSERT_EQ_INT(symlink(target, log), 0);
    ASSERT_EQ_INT(plugin_hooks_log_append(home.db, "{\"plugin\":\"wake\"}"), -1);
    after = harness_read_file(target, &len);
    ASSERT_TRUE(after != NULL);
    if (after != NULL) {
        ASSERT_STREQ(after, "keep\n");
    }
    free(after);
    home_end(&home);
}

/* A kept line longer than twice the buffer so far used to overrun the purge's buffer. */
TEST(hooks_log_purge_keeps_a_long_line_after_a_short_one)
{
    Home home = home_begin();
    char log[600];
    char *body = (char *)malloc(6000U);
    char *after = NULL;
    size_t len = 0;

    ASSERT_TRUE(body != NULL);
    if (body == NULL) {
        home_end(&home);
        return;
    }
    memset(body, 'b', 5000U);
    body[5000U] = '\0';
    (void)snprintf(log, sizeof(log), "%s.d", home.db);
    ASSERT_EQ_INT(mkdir(log, 0700) == 0 || errno == EEXIST, 1);
    (void)snprintf(log, sizeof(log), "%s.d/hooks.log", home.db);
    {
        char *doc = (char *)malloc(6200U);

        ASSERT_TRUE(doc != NULL);
        if (doc != NULL) {
            (void)snprintf(doc, 6200U,
                           "{\"plugin\":\"w\",\"at\":\"2000-01-01T00:00:00.000Z\"}\nshort\n%s\n",
                           body);
            harness_write_file(log, doc);
            free(doc);
        }
    }
    ASSERT_EQ_INT(plugin_hooks_log_append(home.db, "last"), 0);
    after = harness_read_file(log, &len);
    ASSERT_TRUE(after != NULL);
    if (after != NULL) {
        ASSERT_TRUE(strstr(after, "2000-01-01") == NULL);
        ASSERT_TRUE(strstr(after, "short\n") != NULL);
        ASSERT_TRUE(strstr(after, body) != NULL);
        ASSERT_TRUE(strstr(after, "last\n") != NULL);
    }
    free(after);
    free(body);
    home_end(&home);
}

/* M05: a line exactly 30 days old is kept; one second older goes. The clock is read before and
   after, so the run counts only when no second passed in between. */
TEST(hooks_log_purge_keeps_a_line_exactly_30_days_old)
{
    Home home = home_begin();
    char log[600];
    int tries = 0;
    bool judged = false;

    (void)snprintf(log, sizeof(log), "%s.d", home.db);
    ASSERT_EQ_INT(mkdir(log, 0700) == 0 || errno == EEXIST, 1);
    (void)snprintf(log, sizeof(log), "%s.d/hooks.log", home.db);
    for (tries = 0; tries < 20 && !judged; tries++) {
        time_t now = time(NULL);
        char edge[40];
        char past[40];
        char doc[300];
        char *after = NULL;
        size_t len = 0;

        iso_at(now - ((time_t)30 * 86400), edge, sizeof(edge));
        iso_at(now - ((time_t)30 * 86400) - 1, past, sizeof(past));
        (void)snprintf(doc, sizeof(doc),
                       "{\"plugin\":\"w\",\"at\":\"%s\",\"event\":\"edge\"}\n"
                       "{\"plugin\":\"w\",\"at\":\"%s\",\"event\":\"past\"}\n",
                       edge, past);
        harness_write_file(log, doc);
        ASSERT_EQ_INT(plugin_hooks_log_append(home.db, "{\"plugin\":\"w\"}"), 0);
        after = harness_read_file(log, &len);
        if (time(NULL) == now && after != NULL) {
            ASSERT_TRUE(strstr(after, "\"event\":\"edge\"") != NULL);
            ASSERT_TRUE(strstr(after, "\"event\":\"past\"") == NULL);
            judged = true;
        }
        free(after);
    }
    ASSERT_TRUE(judged);
    home_end(&home);
}

/* M26: --since keeps a record exactly at the cutoff. Same clock rule as the purge test. */
TEST(plugin_log_since_keeps_a_record_exactly_at_the_cutoff)
{
    Home home = home_begin();
    const char *since[] = {"plugin", "log", "wake", "--since", "1m"};
    char log[600];
    int tries = 0;
    bool judged = false;

    (void)snprintf(log, sizeof(log), "%s.d", home.db);
    ASSERT_EQ_INT(mkdir(log, 0700) == 0 || errno == EEXIST, 1);
    (void)snprintf(log, sizeof(log), "%s.d/hooks.log", home.db);
    for (tries = 0; tries < 20 && !judged; tries++) {
        time_t now = time(NULL);
        char edge[40];
        char past[40];
        char doc[300];
        char *out = NULL;
        char *err = NULL;

        iso_at(now - 60, edge, sizeof(edge));
        iso_at(now - 61, past, sizeof(past));
        (void)snprintf(
            doc, sizeof(doc),
            "{\"plugin\":\"wake\",\"at\":\"%s\",\"event\":\"edge\",\"action\":\"run\"}\n"
            "{\"plugin\":\"wake\",\"at\":\"%s\",\"event\":\"past\",\"action\":\"run\"}\n",
            edge, past);
        harness_write_file(log, doc);
        ASSERT_EQ_INT(run_at(&home, true, since, 5, &out, &err), 0);
        if (time(NULL) == now && out != NULL) {
            ASSERT_TRUE(strstr(out, "\"event\":\"edge\"") != NULL);
            ASSERT_TRUE(strstr(out, "\"event\":\"past\"") == NULL);
            judged = true;
        }
        drop_run(&out, &err);
    }
    ASSERT_TRUE(judged);
    home_end(&home);
}

/* M27: the plain skipped line counts 0, 1 and 2 events. */
TEST(plugin_log_plain_skipped_line_counts_zero_one_and_two_events)
{
    Home home = home_begin();
    const char *plain[] = {"plugin", "log", "wake"};
    char log[600];
    char *out = NULL;
    char *err = NULL;

    (void)snprintf(log, sizeof(log), "%s.d", home.db);
    ASSERT_EQ_INT(mkdir(log, 0700) == 0 || errno == EEXIST, 1);
    (void)snprintf(log, sizeof(log), "%s.d/hooks.log", home.db);
    harness_write_file(
        log,
        "{\"plugin\":\"wake\",\"at\":\"2099-01-01T00:00:00.000Z\",\"event\":\"skipped_source\","
        "\"event_type\":\"memory.created\",\"command\":\"add\",\"origin\":\"sync\","
        "\"action\":\"run\",\"count\":0}\n"
        "{\"plugin\":\"wake\",\"at\":\"2099-01-01T00:00:01.000Z\",\"event\":\"skipped_source\","
        "\"event_type\":\"memory.created\",\"command\":\"add\",\"origin\":\"sync\","
        "\"action\":\"run\",\"count\":1}\n"
        "{\"plugin\":\"wake\",\"at\":\"2099-01-01T00:00:02.000Z\",\"event\":\"skipped_source\","
        "\"event_type\":\"memory.created\",\"command\":\"add\",\"origin\":\"sync\","
        "\"action\":\"run\",\"count\":2}\n");
    ASSERT_EQ_INT(run_at(&home, false, plain, 3, &out, &err), 0);
    ASSERT_STR_CONTAINS(out, "for 0 memory.created events from 'remember add', because its origins "
                             "don't include sync.");
    ASSERT_STR_CONTAINS(out, "for 1 memory.created event from 'remember add', because");
    ASSERT_STR_CONTAINS(out, "for 2 memory.created events from 'remember add', because");
    drop_run(&out, &err);
    home_end(&home);
}

/* Q7: plain `plugin log --json` returns, for every record, the data --follow returns. */
TEST(plugin_log_json_entries_have_the_data_shape_of_follow)
{
    Home home = home_begin();
    const char *as_json[] = {"plugin", "log", "wake"};
    const char *follow[] = {"plugin", "log", "wake", "--follow"};
    char log[600];
    char *out = NULL;
    char *err = NULL;

    (void)snprintf(log, sizeof(log), "%s.d", home.db);
    ASSERT_EQ_INT(mkdir(log, 0700) == 0 || errno == EEXIST, 1);
    (void)snprintf(log, sizeof(log), "%s.d/hooks.log", home.db);
    harness_write_file(
        log,
        "{\"plugin\":\"wake\",\"at\":\"2099-01-01T00:00:00.000Z\",\"event\":\"ran\","
        "\"action\":\"run\"}\n"
        "{\"plugin\":\"wake\",\"at\":\"2099-01-01T00:00:01.000Z\",\"event\":\"skipped_source\","
        "\"event_type\":\"memory.created\",\"command\":\"add\",\"origin\":\"sync\","
        "\"action\":\"run\",\"count\":3}\n");
    ASSERT_EQ_INT(run_at(&home, true, as_json, 3, &out, &err), 0);
    ASSERT_STR_CONTAINS(
        out,
        "\"data\":{\"entries\":[{\"version\":1,\"at\":\"2099-01-01T00:00:00.000Z\",\"event\":"
        "\"ran\",\"plugin\":\"wake\",\"action\":\"run\"},{\"version\":1,\"at\":\"2099-01-01T00:"
        "00:01.000Z\",\"event\":\"skipped_source\",\"event_type\":\"memory.created\","
        "\"command\":\"add\",\"origin\":\"sync\",\"plugin\":\"wake\",\"action\":\"run\","
        "\"count\":3}]}}\n");
    drop_run(&out, &err);
    plugin_log_set_follow_rounds(0);
    ASSERT_EQ_INT(run_at(&home, true, follow, 4, &out, &err), 0);
    ASSERT_STR_CONTAINS(
        out, "\"type\":\"plugin.run\",\"data\":{\"version\":1,\"at\":\"2099-01-01T00:00:00.000Z\","
             "\"event\":\"ran\",\"plugin\":\"wake\",\"action\":\"run\"}}");
    drop_run(&out, &err);
    home_end(&home);
}

/* Runs ARGS with the i-th allocation failing, for each i up to cap. A run that succeeds is undone
   by UNDO (run with no failure), so the next round starts from the same state. */
static void sweep_alloc(Home *home, bool json, const char **args, int argc, const char **undo,
                        int undo_argc, int cap)
{
    int i = 0;

    for (i = 0; i < cap; i++) {
        char *out = NULL;
        char *err = NULL;
        int rc = 0;

        allow_yes();
        test_alloc_fail_after(i);
        rc = run_at(home, json, args, argc, &out, &err);
        test_alloc_fail_after(-1);
        drop_run(&out, &err);
        if (rc == 0 && undo != NULL) {
            (void)run_at(home, false, undo, undo_argc, &out, &err);
            drop_run(&out, &err);
        }
    }
}

TEST(plugin_commands_survive_an_allocation_failure_at_every_step)
{
    Home home = home_begin();
    char src[256];
    char dev[256];
    const char *list[] = {"plugin", "list"};
    const char *show[] = {"plugin", "show", "wake"};
    const char *status[] = {"plugin", "status", "wake"};
    const char *trust[] = {"plugin", "trust", "wake"};
    const char *on[] = {"plugin", "enable", "wake"};
    const char *off[] = {"plugin", "disable", "wake"};
    const char *log[] = {"plugin", "log", "wake"};
    const char *add[] = {"plugin", "add", src};
    const char *add_dev[] = {"plugin", "add", "--dev", dev};
    const char *hook[] = {
        "plugin", "hook", "sweepy", "--command", "/bin/echo", "--event", "memory.created",
    };
    const char *rm_wake[] = {"plugin", "remove", "wake", "--delete-data"};
    const char *rm_sweepy[] = {"plugin", "remove", "sweepy"};
    char *out = NULL;
    char *err = NULL;

    cmd_plugin_set_terminal(1);
    (void)snprintf(src, sizeof(src), "%s/src", home.root);
    (void)snprintf(dev, sizeof(dev), "%s/devsrc", home.root);
    write_plugin(src, WAKE_DOC);
    write_plugin(dev, WAKE_DOC);
    sweep_alloc(&home, true, add, 3, rm_wake, 4, 120);
    sweep_alloc(&home, false, add, 3, rm_wake, 4, 120);
    sweep_alloc(&home, false, add_dev, 4, rm_wake, 4, 120);
    sweep_alloc(&home, true, hook, 7, rm_sweepy, 3, 120);
    sweep_alloc(&home, false, hook, 7, rm_sweepy, 3, 120);
    allow_yes();
    ASSERT_EQ_INT(run_at(&home, false, add, 3, &out, &err), 0);
    drop_run(&out, &err);
    sweep_alloc(&home, true, list, 2, NULL, 0, 80);
    sweep_alloc(&home, false, list, 2, NULL, 0, 80);
    sweep_alloc(&home, true, show, 3, NULL, 0, 80);
    sweep_alloc(&home, false, show, 3, NULL, 0, 80);
    sweep_alloc(&home, true, status, 3, NULL, 0, 80);
    sweep_alloc(&home, false, status, 3, NULL, 0, 80);
    sweep_alloc(&home, false, trust, 3, NULL, 0, 80);
    sweep_alloc(&home, false, off, 3, NULL, 0, 80);
    sweep_alloc(&home, false, on, 3, NULL, 0, 80);
    sweep_alloc(&home, true, log, 3, NULL, 0, 80);
    ASSERT_EQ_INT(run_at(&home, false, list, 2, &out, &err), 0);
    ASSERT_STR_CONTAINS(out, "wake");
    drop_run(&out, &err);
    home_end(&home);
}

#define SIDE_DOC                                                                                   \
    "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"side\",\"plugin_version\":\"0.1."    \
    "0\","                                                                                         \
    "\"protocol\":1,\"actions\":[{\"name\":\"run\",\"events\":[\"memory.created\"],\"run\":{"      \
    "\"command\":[\"/bin/echo\"]}}]}"

static void add_ok(Home *home, const char **args, int argc)
{
    char *out = NULL;
    char *err = NULL;

    allow_yes();
    ASSERT_EQ_INT(run_at(home, false, args, argc, &out, &err), 0);
    drop_run(&out, &err);
}

TEST(plugin_commands_survive_an_allocation_failure_with_dev_and_missing_plugins)
{
    Home home = home_begin();
    char src[256];
    char dev[256];
    char ghost[256];
    char folder[600];
    const char *add[] = {"plugin", "add", src};
    const char *add_dev[] = {"plugin", "add", "--dev", dev};
    const char *add_ghost[] = {"plugin", "add", ghost};
    const char *list[] = {"plugin", "list"};
    const char *status[] = {"plugin", "status"};
    const char *show_side[] = {"plugin", "show", "side"};
    const char *trust_side[] = {"plugin", "trust", "side"};
    const char *on_side[] = {"plugin", "enable", "side"};
    const char *on_wake[] = {"plugin", "enable", "wake"};
    const char *off_side[] = {"plugin", "disable", "side"};
    const char *settings_list[] = {"settings", "list"};
    const char *settings_get[] = {"settings", "get", "plugin.wake.enabled"};
    char *out = NULL;
    char *err = NULL;

    cmd_plugin_set_terminal(1);
    (void)snprintf(src, sizeof(src), "%s/src", home.root);
    (void)snprintf(dev, sizeof(dev), "%s/devsrc", home.root);
    (void)snprintf(ghost, sizeof(ghost), "%s/ghostsrc", home.root);
    write_plugin(src, WAKE_DOC);
    write_plugin(dev, SIDE_DOC);
    write_plugin(ghost,
                 "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"ghost\",\"plugin_"
                 "version\":\"0.1.0\",\"protocol\":1,\"actions\":[{\"name\":\"run\",\"events\":["
                 "\"memory.created\"],\"run\":{\"command\":[\"/bin/echo\"]}}]}");
    add_ok(&home, add, 3);
    add_ok(&home, add_dev, 4);
    add_ok(&home, add_ghost, 3);
    (void)snprintf(folder, sizeof(folder), "%s/remember/plugins/ghost", home.root);
    harness_remove_tree(folder);
    sweep_alloc(&home, false, list, 2, NULL, 0, 150);
    sweep_alloc(&home, true, list, 2, NULL, 0, 150);
    sweep_alloc(&home, false, status, 2, NULL, 0, 150);
    sweep_alloc(&home, true, status, 2, NULL, 0, 150);
    sweep_alloc(&home, false, show_side, 3, NULL, 0, 150);
    sweep_alloc(&home, true, show_side, 3, NULL, 0, 150);
    sweep_alloc(&home, false, trust_side, 3, NULL, 0, 150);
    sweep_alloc(&home, false, off_side, 3, NULL, 0, 150);
    sweep_alloc(&home, false, on_side, 3, NULL, 0, 150);
    sweep_alloc(&home, false, on_wake, 3, NULL, 0, 150);
    sweep_alloc(&home, false, settings_list, 2, NULL, 0, 150);
    sweep_alloc(&home, false, settings_get, 3, NULL, 0, 150);
    ASSERT_EQ_INT(run_at(&home, false, list, 2, &out, &err), 0);
    ASSERT_STR_CONTAINS(out, "side");
    drop_run(&out, &err);
    home_end(&home);
}

TEST(plugin_enable_survives_an_allocation_failure_registering_a_renamed_manifest)
{
    Home home = home_begin();
    char data[256];
    char plugins[300];
    char folder[330];
    const char *on[] = {"plugin", "enable", "foo"};

    (void)snprintf(data, sizeof(data), "%s/remember", home.root);
    (void)snprintf(plugins, sizeof(plugins), "%s/plugins", data);
    (void)snprintf(folder, sizeof(folder), "%s/foo", plugins);
    ASSERT_EQ_INT(mkdir(data, 0700), 0);
    ASSERT_EQ_INT(mkdir(plugins, 0700), 0);
    /* The folder is foo and the manifest says bar, so the registry load skips it and enable
       registers its keys itself. */
    write_plugin(folder,
                 "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"bar\",\"plugin_"
                 "version\":\"0.1.0\",\"protocol\":1,\"actions\":[{\"name\":\"run\",\"events\":["
                 "\"memory.created\"],\"run\":{\"command\":[\"/bin/echo\"]}}]}");
    sweep_alloc(&home, false, on, 3, NULL, 0, 150);
    home_end(&home);
}

TEST(plugin_status_ack_survives_an_allocation_failure_at_every_step)
{
    Home home = home_begin();
    const char *ack[] = {"plugin", "status", "--ack", "p0"};
    int i = 0;

    for (i = 0; i < 40; i++) {
        char *out = NULL;
        char *err = NULL;
        char *path = givenHaltFile(&home, "{\"format\":\"remember-loop-halted\",\"version\":1,"
                                          "\"entries\":[{\"name\":\"p0\",\"event_id\":\"e0\"}]}");

        test_alloc_fail_after(i);
        (void)run_at(&home, false, ack, 4, &out, &err);
        test_alloc_fail_after(-1);
        drop_run(&out, &err);
        free(path);
    }
    home_end(&home);
}

TEST(plugin_hook_and_remove_refuse_bad_arguments)
{
    Home home = home_begin();
    const char *no_value[] = {"plugin", "hook", "wake", "--command", "/bin/echo", "--event"};
    const char *unknown[] = {
        "plugin", "hook", "wake", "--command", "/bin/echo", "--event", "memory.created", "--bogus",
    };
    const char *empty_cmd[] = {
        "plugin", "hook", "wake", "--command", "", "--event", "memory.created",
    };
    const char *no_name[] = {"plugin", "remove"};
    const char *status_none[] = {"plugin", "status", "nosuch"};
    char *out = NULL;
    char *err = NULL;

    cmd_plugin_set_terminal(1);
    allow_yes();
    ASSERT_EQ_INT(run_at(&home, false, no_value, 6, &out, &err), 1);
    ASSERT_STR_CONTAINS(err, "--event needs a value");
    drop_run(&out, &err);
    ASSERT_EQ_INT(run_at(&home, false, unknown, 8, &out, &err), 1);
    ASSERT_STR_CONTAINS(err, "unknown option '--bogus'");
    drop_run(&out, &err);
    ASSERT_EQ_INT(run_at(&home, false, empty_cmd, 7, &out, &err), 1);
    ASSERT_STR_CONTAINS(err, "must be a string of 1 to 255 bytes");
    drop_run(&out, &err);
    ASSERT_TRUE(run_at(&home, false, no_name, 2, &out, &err) != 0);
    drop_run(&out, &err);
    ASSERT_EQ_INT(run_at(&home, false, status_none, 3, &out, &err), 2);
    ASSERT_STR_CONTAINS(
        err, "no plugin \"nosuch\" Run 'remember plugin list' to see installed plugins.");
    drop_run(&out, &err);
    home_end(&home);
}

static int show_to_failing_stream(const Home *home, bool json, size_t limit)
{
    char prog[] = "remember";
    char dbflag[] = "--db";
    char jsonflag[] = "--json";
    char plugin[] = "plugin";
    char show[] = "show";
    char name[] = "wake";
    char *plain[] = {prog, dbflag, home->db, plugin, show, name};
    char *with_json[] = {prog, dbflag, home->db, jsonflag, plugin, show, name};
    FailingStream fs;
    FILE *fout = failing_stream_open(&fs, limit);
    char *err = NULL;
    size_t err_len = 0;
    FILE *ferr = open_memstream(&err, &err_len);
    int rc = -1;

    if (fout == NULL || ferr == NULL) {
        return -1;
    }
    rc = json ? remember_run(7, with_json, fout, ferr) : remember_run(6, plain, fout, ferr);
    (void)fclose(fout);
    (void)fclose(ferr);
    free(err);
    return rc;
}

TEST(plugin_show_that_cannot_print_exits_1)
{
    Home home = home_begin();
    size_t limit = 0;

    install_wake(&home);
    for (limit = 0; limit < 160U; limit++) {
        int plain = show_to_failing_stream(&home, false, limit);
        int json = show_to_failing_stream(&home, true, limit);

        ASSERT_TRUE(plain == 0 || plain == 1);
        ASSERT_TRUE(json == 0 || json == 1);
    }
    ASSERT_EQ_INT(show_to_failing_stream(&home, false, 0U), 1);
    ASSERT_EQ_INT(show_to_failing_stream(&home, true, 0U), 1);
    home_end(&home);
}

TEST(plugin_add_that_cannot_read_the_clock_exits_1_and_installs_nothing)
{
    Home home = home_begin();
    char dir[256];
    const char *add[] = {"plugin", "add", dir};
    const char *list[] = {"plugin", "list"};
    char *out = NULL;
    char *err = NULL;

    (void)snprintf(dir, sizeof(dir), "%s/src", home.root);
    write_plugin(dir, WAKE_DOC);
    allow_yes();
    cmd_plugin_test_fail_clock_after(0);
    ASSERT_EQ_INT(run_at(&home, false, add, 3, &out, &err), 1);
    cmd_plugin_test_fail_clock_after(-1);
    ASSERT_STR_CONTAINS(err, "can't read the clock");
    drop_run(&out, &err);
    ASSERT_EQ_INT(run_at(&home, false, list, 2, &out, &err), 0);
    ASSERT_STREQ(out, "");
    drop_run(&out, &err);
    home_end(&home);
}

/* A dev folder whose plugin.json path cannot be built: the test CLI fails the Nth join. */
TEST(a_dev_plugin_folder_that_cannot_be_joined_reports_out_of_memory)
{
    Home home = home_begin();
    char dir[256];
    const char *dev[] = {"plugin", "add", "--dev", dir};
    const char *list[] = {"settings", "list"};
    char *out = NULL;
    char *err = NULL;
    bool found = false;
    int n = 0;

    (void)snprintf(dir, sizeof(dir), "%s/src", home.root);
    write_plugin(dir, WAKE_DOC);
    allow_yes();
    cmd_plugin_set_terminal(0);
    ASSERT_EQ_INT(run_at(&home, false, dev, 4, &out, &err), 0);
    drop_run(&out, &err);
    for (n = 1; n <= 12; n++) {
        char fault[32];
        CmdResult got;

        (void)snprintf(fault, sizeof(fault), "join#%d", n);
        // NOLINTNEXTLINE(concurrency-mt-unsafe) single-threaded test process
        (void)setenv("REMEMBER_TEST_EXPORT_FAIL", fault, 1);
        got = run_remember(home.db, list, 2U, NULL);
        // NOLINTNEXTLINE(concurrency-mt-unsafe) single-threaded test process
        (void)unsetenv("REMEMBER_TEST_EXPORT_FAIL");
        if (got.exit_code == 1 && strstr(got.err, "out of memory") != NULL) {
            found = true;
        }
        cmd_result_free(&got);
    }
    ASSERT_TRUE(found);
    home_end(&home);
}

TEST(hooks_log_purge_removes_a_log_whose_every_line_is_old)
{
    Home home = home_begin();
    char dir[600];
    char log[600];
    char *after = NULL;
    size_t len = 0;

    (void)snprintf(dir, sizeof(dir), "%s.d", home.db);
    ASSERT_EQ_INT(mkdir(dir, 0700) == 0 || errno == EEXIST, 1);
    (void)snprintf(log, sizeof(log), "%s.d/hooks.log", home.db);
    harness_write_file(
        log, "{\"plugin\":\"w\",\"at\":\"2000-01-01T00:00:00.000Z\",\"event\":\"old\"}\n");
    ASSERT_EQ_INT(plugin_hooks_log_append(home.db, "{\"plugin\":\"w\",\"event\":\"new\"}"), 0);
    after = harness_read_file(log, &len);
    ASSERT_TRUE(after != NULL);
    if (after != NULL) {
        ASSERT_TRUE(strstr(after, "\"old\"") == NULL);
        ASSERT_TRUE(strstr(after, "\"new\"") != NULL);
    }
    free(after);
    home_end(&home);
}

/* Review of PR 92: a replace whose first rename fails used to roll back by deleting the install. */
TEST(plugin_add_that_cannot_move_the_old_install_aside_keeps_it)
{
    Home home = home_begin();
    char data_file[700];
    char src[256];
    char plugins[600];
    char manifest[700];
    const char *add[] = {"plugin", "add", src};
    char *out = NULL;
    char *err = NULL;
    struct stat st;

    if (geteuid() == 0) {
        home_end(&home);
        return; /* root renames through 0555 */
    }
    givenInstalledWakeWithData(&home, data_file, sizeof(data_file));
    (void)snprintf(src, sizeof(src), "%s/src", home.root);
    (void)snprintf(plugins, sizeof(plugins), "%s/remember/plugins", home.root);
    (void)snprintf(manifest, sizeof(manifest), "%s/wake/plugin.json", plugins);
    ASSERT_EQ_INT(chmod(plugins, 0555), 0);
    ASSERT_EQ_INT(run_at(&home, false, add, 3, &out, &err), 1);
    ASSERT_EQ_INT(chmod(plugins, 0700), 0);
    ASSERT_EQ_INT(stat(manifest, &st), 0);
    drop_run(&out, &err);
    home_end(&home);
}

/* Review of PR 92: remove followed a symlinked plugin folder and emptied what it pointed at. */
TEST(plugin_remove_unlinks_a_symlinked_folder_and_keeps_its_target)
{
    Home home = home_begin();
    char data_file[700];
    char folder[600];
    char target[600];
    char kept[700];
    char brain_link[700];
    const char *rm[] = {"plugin", "remove", "wake", "--delete-data"};
    char *out = NULL;
    char *err = NULL;
    struct stat st;

    givenInstalledWakeWithData(&home, data_file, sizeof(data_file));
    (void)snprintf(target, sizeof(target), "%s/elsewhere", home.root);
    ASSERT_EQ_INT(mkdir(target, 0700), 0);
    (void)snprintf(kept, sizeof(kept), "%s/keep.txt", target);
    harness_write_file(kept, "keep");
    (void)snprintf(folder, sizeof(folder), "%s/remember/plugins/wake", home.root);
    harness_remove_tree(folder);
    ASSERT_EQ_INT(symlink(target, folder), 0);
    (void)snprintf(brain_link, sizeof(brain_link), "%s.d/plugins/wake", home.db);
    harness_remove_tree(brain_link);
    ASSERT_EQ_INT(symlink(target, brain_link), 0);
    ASSERT_EQ_INT(run_at(&home, false, rm, 4, &out, &err), 0);
    ASSERT_EQ_INT(stat(kept, &st), 0);
    ASSERT_TRUE(lstat(folder, &st) != 0);
    ASSERT_TRUE(lstat(brain_link, &st) != 0);
    drop_run(&out, &err);
    home_end(&home);
}

/* Review of PR 92: plugin log reads <brain>.d/plugins/<name>/stderr.log; NAME is one segment. */
TEST(plugin_log_follow_refuses_a_name_that_leaves_the_plugins_folder)
{
    Home home = home_begin();
    char path[700];
    const char *args[] = {"plugin", "log", "../x", "--follow", "--json"};
    char *out = NULL;
    char *err = NULL;

    (void)snprintf(path, sizeof(path), "%s.d", home.db);
    ASSERT_EQ_INT(mkdir(path, 0700) == 0 || errno == EEXIST, 1);
    (void)snprintf(path, sizeof(path), "%s.d/plugins", home.db);
    ASSERT_EQ_INT(mkdir(path, 0700) == 0 || errno == EEXIST, 1);
    (void)snprintf(path, sizeof(path), "%s.d/x", home.db);
    ASSERT_EQ_INT(mkdir(path, 0700) == 0 || errno == EEXIST, 1);
    (void)snprintf(path, sizeof(path), "%s.d/x/stderr.log", home.db);
    harness_write_file(path, "LEAKED\n");
    plugin_log_set_follow_rounds(0);
    (void)run_at(&home, false, args, 5, &out, &err);
    ASSERT_TRUE(strstr(out, "LEAKED") == NULL);
    drop_run(&out, &err);
    home_end(&home);
}

/* Review of PR 92: an index.json that exists but cannot be read left crash_loop set, exit 0. */
TEST(plugin_enable_fails_when_index_json_cannot_be_read)
{
    Home home = home_begin();
    char data_file[700];
    char index[700];
    const char *on[] = {"plugin", "enable", "wake"};
    const char *trust[] = {"plugin", "trust", "wake"};
    char *out = NULL;
    char *err = NULL;

    if (geteuid() == 0) {
        home_end(&home);
        return; /* root reads through 0000 */
    }
    givenInstalledWakeWithData(&home, data_file, sizeof(data_file));
    (void)snprintf(index, sizeof(index), "%s.d/plugins/wake/index.json", home.db);
    harness_write_file(index, "{\"disabled_reason\":\"crash_loop\"}");
    ASSERT_EQ_INT(chmod(index, 0), 0);
    ASSERT_EQ_INT(run_at(&home, false, on, 3, &out, &err), 1);
    ASSERT_STR_CONTAINS(err, "can't update index.json.");
    drop_run(&out, &err);
    ASSERT_EQ_INT(run_at(&home, false, trust, 3, &out, &err), 1);
    ASSERT_STR_CONTAINS(err, "can't update index.json.");
    ASSERT_EQ_INT(chmod(index, 0600), 0);
    drop_run(&out, &err);
    home_end(&home);
}

/* Review of PR 92 (decision:open-2026-12-20-pr92-hook-replaces-plugin, A): hook never replaces. */
TEST(plugin_hook_refuses_a_name_that_is_already_installed)
{
    Home home = home_begin();
    char data_file[700];
    char manifest[700];
    char *before = NULL;
    char *after = NULL;
    size_t len = 0;
    const char *hook[] = {
        "plugin", "hook", "wake", "--command", "/bin/echo", "--event", "memory.created",
    };
    char *out = NULL;
    char *err = NULL;

    givenInstalledWakeWithData(&home, data_file, sizeof(data_file));
    (void)snprintf(manifest, sizeof(manifest), "%s/remember/plugins/wake/plugin.json", home.root);
    before = harness_read_file(manifest, &len);
    ASSERT_TRUE(before != NULL);
    ASSERT_EQ_INT(run_at(&home, false, hook, 7, &out, &err), 1);
    ASSERT_STR_CONTAINS(err, "\"wake\" is already installed, so this hook didn't replace it. To "
                             "replace it, run 'remember plugin remove wake' to uninstall it, then "
                             "run this command again.");
    drop_run(&out, &err);
    ASSERT_EQ_INT(run_at(&home, true, hook, 7, &out, &err), 1);
    ASSERT_STR_CONTAINS(out, "\"fix\":\"To replace it, run 'remember plugin remove wake'");
    after = harness_read_file(manifest, &len);
    ASSERT_TRUE(after != NULL);
    if (before != NULL && after != NULL) {
        ASSERT_STREQ(before, after);
    }
    free(before);
    free(after);
    drop_run(&out, &err);
    /* A dev plugin has no folder, only a trust record: the hook must not replace that either. */
    {
        char devdir[256];
        char trust[700];
        const char *add_dev[] = {"plugin", "add", "--dev", devdir};
        const char *rm[] = {"plugin", "remove", "wake"};
        const char *wake_hook[] = {"plugin",    "hook",    "wake",          "--command",
                                   "/bin/echo", "--event", "memory.created"};

        ASSERT_EQ_INT(run_at(&home, false, rm, 3, &out, &err), 0);
        drop_run(&out, &err);
        (void)snprintf(devdir, sizeof(devdir), "%s/devsrc", home.root);
        write_plugin(devdir, WAKE_DOC);
        allow_yes();
        ASSERT_EQ_INT(run_at(&home, false, add_dev, 4, &out, &err), 0);
        drop_run(&out, &err);
        (void)snprintf(trust, sizeof(trust), "%s/remember/trust.json", home.root);
        before = harness_read_file(trust, &len);
        ASSERT_TRUE(before != NULL);
        ASSERT_EQ_INT(run_at(&home, false, wake_hook, 7, &out, &err), 1);
        ASSERT_STR_CONTAINS(err, "\"wake\" is already installed");
        after = harness_read_file(trust, &len);
        ASSERT_TRUE(after != NULL);
        if (before != NULL && after != NULL) {
            ASSERT_STREQ(before, after);
        }
        free(before);
        free(after);
        drop_run(&out, &err);
    }
    home_end(&home);
}

/* Review of PR 92: an index.json that is not JSON left crash_loop set and exited 0. */
TEST(plugin_enable_fails_when_index_json_is_not_json)
{
    Home home = home_begin();
    char data_file[700];
    char index[700];
    const char *on[] = {"plugin", "enable", "wake"};
    char *out = NULL;
    char *err = NULL;

    givenInstalledWakeWithData(&home, data_file, sizeof(data_file));
    (void)snprintf(index, sizeof(index), "%s.d/plugins/wake/index.json", home.db);
    harness_write_file(index, "{not json");
    ASSERT_EQ_INT(run_at(&home, false, on, 3, &out, &err), 1);
    ASSERT_STR_CONTAINS(err, "can't update index.json.");
    drop_run(&out, &err);
    harness_write_file(index, "[1]");
    ASSERT_EQ_INT(run_at(&home, false, on, 3, &out, &err), 1);
    ASSERT_STR_CONTAINS(err, "can't update index.json.");
    drop_run(&out, &err);
    harness_write_file(index, "{\"disabled_reason\":\"other\"}");
    ASSERT_EQ_INT(run_at(&home, false, on, 3, &out, &err), 0);
    drop_run(&out, &err);
    home_end(&home);
}

/* Runs one refusal with the allocation number fail_at failing, and returns what it printed. */
static char *refusal_output(int kind, int fail_at)
{
    char *buf = NULL;
    size_t len = 0U;
    FILE *err = open_memstream(&buf, &len);

    if (err == NULL) {
        return NULL;
    }
    diag_json_end();
    app_set_streams((AppStreams){.out = NULL, .err = err});
    test_alloc_fail_after(fail_at);
    if (kind == 0) {
        (void)diag_plugin_not_found("wake");
    } else if (kind == 1) {
        (void)diag_plugin_hook_exists("wake");
    } else {
        (void)diag_plugin_hook_stray("wake");
    }
    test_alloc_fail_after(-1);
    app_set_streams((AppStreams){.out = NULL, .err = NULL});
    (void)fclose(err);
    return buf;
}

/* Both refusals fall back to the out of memory error when a message cannot be built, and that
   error is printed, not dropped. */
TEST(plugin_not_found_and_hook_exists_report_out_of_memory)
{
    Home home = home_begin();
    int i = 0;
    char *text = NULL;

    for (i = 0; i < 2; i++) {
        text = refusal_output(1, i);
        ASSERT_TRUE(text != NULL);
        ASSERT_STR_CONTAINS(text, "remember: out of memory");
        free(text);
    }
    text = refusal_output(0, 0);
    ASSERT_TRUE(text != NULL);
    ASSERT_STR_CONTAINS(text, "remember: out of memory");
    free(text);
    text = refusal_output(1, -1);
    ASSERT_TRUE(text != NULL);
    ASSERT_STR_CONTAINS(text, "\"wake\" is already installed");
    free(text);
    text = refusal_output(2, 0);
    ASSERT_TRUE(text != NULL);
    ASSERT_STR_CONTAINS(text, "remember: out of memory");
    free(text);
    text = refusal_output(2, -1);
    ASSERT_TRUE(text != NULL);
    ASSERT_STR_CONTAINS(text, "\"plugins/wake\" is there, but it isn't a plugin folder.");
    free(text);
    home_end(&home);
}

/* F5 of round 4: every plugin command that reads options prints the same quoted line. */
TEST(plugin_commands_quote_an_unknown_option)
{
    Home home = home_begin();
    const char *add[] = {"plugin", "add", "--bogus"};
    const char *rm[] = {"plugin", "remove", "wake", "--bogus"};
    const char *log[] = {"plugin", "log", "wake", "--bogus"};
    const char *on[] = {"plugin", "enable", "wake", "--bogus"};
    const char *status[] = {"plugin", "status", "wake", "--bogus"};
    const char *show[] = {"plugin", "show", "wake", "--bogus"};
    const char *trust[] = {"plugin", "trust", "wake", "--bogus"};
    const char *show_bare[] = {"plugin", "show", "--bogus"};
    const char **cmds[] = {add, rm, log, on, status, show, trust, show_bare};
    const int sizes[] = {3, 4, 4, 4, 4, 4, 4, 3};
    size_t i = 0;

    for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        char *out = NULL;
        char *err = NULL;

        ASSERT_EQ_INT(run_at(&home, false, cmds[i], sizes[i], &out, &err), 1);
        ASSERT_STR_CONTAINS(err, "unknown option '--bogus'");
        drop_run(&out, &err);
    }
    home_end(&home);
}

/* Round 5: a stray file, a dangling symlink or a symlink to a file at plugins/<name> is not a
   plugin, but hook must not move it aside and delete it. */
TEST(plugin_hook_refuses_a_stray_entry_at_the_plugin_path)
{
    Home home = home_begin();
    char plugins[600];
    char path[700];
    char target[700];
    char *kept = NULL;
    size_t len = 0;
    size_t i = 0;
    const char *names[] = {"qux", "dangle", "tolink"};
    const char *hook[3][7] = {
        {"plugin", "hook", "qux", "--command", "/bin/echo", "--event", "memory.created"},
        {"plugin", "hook", "dangle", "--command", "/bin/echo", "--event", "memory.created"},
        {"plugin", "hook", "tolink", "--command", "/bin/echo", "--event", "memory.created"},
    };
    struct stat st;

    (void)snprintf(plugins, sizeof(plugins), "%s/remember/plugins", home.root);
    (void)snprintf(path, sizeof(path), "%s/remember", home.root);
    ASSERT_EQ_INT(mkdir(path, 0700) == 0 || errno == EEXIST, 1);
    ASSERT_EQ_INT(mkdir(plugins, 0700) == 0 || errno == EEXIST, 1);
    (void)snprintf(path, sizeof(path), "%s/qux", plugins);
    harness_write_file(path, "precious");
    (void)snprintf(path, sizeof(path), "%s/dangle", plugins);
    ASSERT_EQ_INT(symlink("/nonexistent/precious", path), 0);
    (void)snprintf(target, sizeof(target), "%s/elsewhere.txt", home.root);
    harness_write_file(target, "precious");
    (void)snprintf(path, sizeof(path), "%s/tolink", plugins);
    ASSERT_EQ_INT(symlink(target, path), 0);
    allow_yes();
    for (i = 0; i < 3; i++) {
        char *out = NULL;
        char *err = NULL;
        char expect_msg[80];
        char expect_fix[80];

        (void)snprintf(expect_msg, sizeof(expect_msg),
                       "\"plugins/%s\" is there, but it isn't a plugin folder.", names[i]);
        (void)snprintf(expect_fix, sizeof(expect_fix),
                       "Move or delete \"plugins/%s\", then try again.", names[i]);
        ASSERT_EQ_INT(run_at(&home, false, hook[i], 7, &out, &err), 1);
        ASSERT_STR_CONTAINS(err, expect_msg);
        ASSERT_STR_CONTAINS(err, expect_fix);
        ASSERT_TRUE(strstr(err, "already installed") == NULL);
        drop_run(&out, &err);
        (void)snprintf(path, sizeof(path), "%s/%s", plugins, names[i]);
        ASSERT_EQ_INT(lstat(path, &st), 0);
    }
    (void)snprintf(path, sizeof(path), "%s/qux", plugins);
    kept = harness_read_file(path, &len);
    ASSERT_TRUE(kept != NULL);
    if (kept != NULL) {
        ASSERT_STREQ(kept, "precious");
    }
    free(kept);
    (void)snprintf(path, sizeof(path), "%s/dangle", plugins);
    ASSERT_EQ_INT(readlink(path, target, sizeof(target)) > 0, 1);
    home_end(&home);
}

/* Round 5: a trust.json that cannot be read is that error, not "already installed". */
TEST(plugin_hook_reports_an_unreadable_trust_json)
{
    Home home = home_begin();
    char path[700];
    const char *hook[] = {
        "plugin", "hook", "fresh", "--command", "/bin/echo", "--event", "memory.created",
    };
    char *out = NULL;
    char *err = NULL;

    (void)snprintf(path, sizeof(path), "%s/remember", home.root);
    ASSERT_EQ_INT(mkdir(path, 0700) == 0 || errno == EEXIST, 1);
    (void)snprintf(path, sizeof(path), "%s/remember/trust.json", home.root);
    harness_write_file(path, "{not json");
    allow_yes();
    ASSERT_EQ_INT(run_at(&home, false, hook, 7, &out, &err), 1);
    ASSERT_STR_CONTAINS(err, "can't read trust.json.");
    ASSERT_TRUE(strstr(err, "already installed") == NULL);
    drop_run(&out, &err);
    home_end(&home);
}

/* Round 5: the walk keeps one descriptor, so a tree far deeper than the descriptor limit goes. */
TEST(fileio_remove_tree_removes_a_tree_3700_bytes_deep)
{
    Home home = home_begin();
    char root[600];
    int fd = -1;
    int level = 0;
    struct stat st;

    (void)snprintf(root, sizeof(root), "%s/deep", home.root);
    ASSERT_EQ_INT(mkdir(root, 0700), 0);
    fd = open(root, O_RDONLY | O_DIRECTORY);
    ASSERT_TRUE(fd >= 0);
    for (level = 0; level < 925 && fd >= 0; level++) {
        int next = -1;

        ASSERT_EQ_INT(mkdirat(fd, "abc", 0700), 0);
        next = openat(fd, "abc", O_RDONLY | O_DIRECTORY);
        ASSERT_TRUE(next >= 0);
        ASSERT_EQ_INT(close(fd), 0);
        fd = next;
    }
    if (fd >= 0) {
        int file = openat(fd, "leaf.txt", O_WRONLY | O_CREAT, 0600);

        ASSERT_TRUE(file >= 0);
        ASSERT_EQ_INT(close(file), 0);
        ASSERT_EQ_INT(close(fd), 0);
    }
    fileio_remove_tree(root);
    ASSERT_TRUE(lstat(root, &st) != 0);
    home_end(&home);
}

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) test seam state
static char g_swap_outside[700];
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) test seam state
static int g_swap_calls;

static void swap_folder_for_a_link(int dirfd, const char *name)
{
    char moved[64];

    g_swap_calls++;
    if (g_swap_calls != 1) {
        return;
    }
    (void)snprintf(moved, sizeof(moved), "%s.moved", name);
    ASSERT_EQ_INT(renameat(dirfd, name, dirfd, moved), 0);
    ASSERT_EQ_INT(symlinkat(g_swap_outside, dirfd, name), 0);
}

/* Round 5: a folder swapped for a link between the listing and the open is not entered. */
TEST(fileio_remove_tree_does_not_enter_a_folder_swapped_for_a_link)
{
    Home home = home_begin();
    char root[600];
    char path[700];
    struct stat st;

    (void)snprintf(root, sizeof(root), "%s/tree", home.root);
    ASSERT_EQ_INT(mkdir(root, 0700), 0);
    (void)snprintf(path, sizeof(path), "%s/a", root);
    ASSERT_EQ_INT(mkdir(path, 0700), 0);
    (void)snprintf(path, sizeof(path), "%s/a/f", root);
    harness_write_file(path, "x");
    (void)snprintf(g_swap_outside, sizeof(g_swap_outside), "%s/outside", home.root);
    ASSERT_EQ_INT(mkdir(g_swap_outside, 0700), 0);
    (void)snprintf(path, sizeof(path), "%s/keep", g_swap_outside);
    harness_write_file(path, "keep");
    g_swap_calls = 0;
    fileio_test_walk_hook(swap_folder_for_a_link);
    fileio_remove_tree(root);
    fileio_test_walk_hook(NULL);
    ASSERT_EQ_INT(g_swap_calls >= 1, 1);
    ASSERT_EQ_INT(stat(path, &st), 0);
    ASSERT_TRUE(lstat(root, &st) != 0);
    home_end(&home);
}

/* A walk that cannot remove a file stops and leaves the folder and its parents. */
TEST(fileio_remove_tree_leaves_what_it_cannot_remove)
{
    Home home = home_begin();
    char root[600];
    char sub[700];
    char file[800];
    struct stat st;

    if (geteuid() == 0) {
        home_end(&home);
        return;
    }
    (void)snprintf(root, sizeof(root), "%s/stuck", home.root);
    ASSERT_EQ_INT(mkdir(root, 0700), 0);
    (void)snprintf(sub, sizeof(sub), "%s/sub", root);
    ASSERT_EQ_INT(mkdir(sub, 0700), 0);
    (void)snprintf(file, sizeof(file), "%s/f", sub);
    harness_write_file(file, "x");
    ASSERT_EQ_INT(chmod(sub, 0500), 0);
    fileio_remove_tree(root);
    ASSERT_EQ_INT(stat(file, &st), 0);
    ASSERT_EQ_INT(chmod(sub, 0700), 0);
    fileio_remove_tree(root);
    ASSERT_TRUE(lstat(root, &st) != 0);
    fileio_remove_tree(root); /* gone: nothing to do */
    home_end(&home);
}

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) test seam state
static int g_moved_calls;
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) test seam state
static char g_moved_from[700];
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) test seam state
static char g_moved_to[700];
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) test seam state
static char g_moved_name[16];

/* On the first call for g_moved_name, moves g_moved_from to g_moved_to. */
static void move_once(int dirfd, const char *name)
{
    (void)dirfd;
    if (strcmp(name, g_moved_name) == 0 && g_moved_calls++ == 0) {
        ASSERT_EQ_INT(rename(g_moved_from, g_moved_to), 0);
    }
}

static void make_file(const char *dir, const char *rel)
{
    char path[900];

    (void)snprintf(path, sizeof(path), "%s/%s", dir, rel);
    harness_write_file(path, "keep");
}

static void make_dir(const char *dir, const char *rel)
{
    char path[900];

    (void)snprintf(path, sizeof(path), "%s/%s", dir, rel);
    ASSERT_EQ_INT(mkdir(path, 0700), 0);
}

/* Round 6: `plugin hook` reads an option where the name goes as an option, and a stray word as a
   word. */
TEST(plugin_hook_names_the_unknown_option_and_the_stray_word)
{
    Home home = home_begin();
    const char *first[] = {"plugin", "hook", "--bogus", "--command", "/bin/echo"};
    const char *stray[] = {"plugin", "hook", "x", "stray", "--command", "/bin/echo"};
    char *out = NULL;
    char *err = NULL;

    ASSERT_EQ_INT(run_at(&home, false, first, 5, &out, &err), 1);
    ASSERT_STR_CONTAINS(err, "unknown option '--bogus'");
    drop_run(&out, &err);
    ASSERT_EQ_INT(run_at(&home, false, stray, 6, &out, &err), 1);
    ASSERT_STR_CONTAINS(err, "plugin hook takes one name");
    ASSERT_TRUE(strstr(err, "unknown option") == NULL);
    drop_run(&out, &err);
    /* Story Weaver, 2026-12-22: both carry the one usage fix, in --json only. */
    ASSERT_EQ_INT(run_at(&home, true, first, 5, &out, &err), 1);
    ASSERT_STR_CONTAINS(out,
                        "\"message\":\"unknown option '--bogus'\",\"fix\":\"Run 'remember plugin "
                        "--help' to see how to use it.\"");
    drop_run(&out, &err);
    ASSERT_EQ_INT(run_at(&home, true, stray, 6, &out, &err), 1);
    ASSERT_STR_CONTAINS(out, "\"message\":\"plugin hook takes one name\",\"fix\":\"Run 'remember "
                             "plugin --help' to see how to use it.\"");
    drop_run(&out, &err);
    home_end(&home);
}

/* Round 6: the walked folder d moves, under the same name, into a folder that holds other files.
   Climbing out of d must notice the folder above is not the one it came from. Without the check
   the walk climbs into outside/inner and deletes keep_1 and deeper/keep_2. */
TEST(fileio_remove_tree_does_not_climb_into_the_folder_the_walked_folder_moved_to)
{
    Home home = home_begin();
    char root[600];
    char outside[600];
    char path[900];
    struct stat st;

    (void)snprintf(root, sizeof(root), "%s/moving", home.root);
    (void)snprintf(outside, sizeof(outside), "%s/outside", home.root);
    ASSERT_EQ_INT(mkdir(root, 0700), 0);
    ASSERT_EQ_INT(mkdir(outside, 0700), 0);
    make_dir(root, "x");
    make_dir(root, "x/d");
    make_dir(root, "x/d/c");
    make_dir(outside, "inner");
    make_dir(outside, "inner/deeper");
    make_file(outside, "inner/keep_1");
    make_file(outside, "inner/deeper/keep_2");
    (void)snprintf(g_moved_from, sizeof(g_moved_from), "%s/x/d", root);
    (void)snprintf(g_moved_to, sizeof(g_moved_to), "%s/inner/d", outside);
    (void)snprintf(g_moved_name, sizeof(g_moved_name), "c");
    g_moved_calls = 0;
    fileio_test_walk_hook(move_once);
    fileio_remove_tree(root);
    fileio_test_walk_hook(NULL);
    ASSERT_EQ_INT(g_moved_calls, 1);
    (void)snprintf(path, sizeof(path), "%s/inner/keep_1", outside);
    ASSERT_EQ_INT(stat(path, &st), 0);
    (void)snprintf(path, sizeof(path), "%s/inner/deeper/keep_2", outside);
    ASSERT_EQ_INT(stat(path, &st), 0);
    home_end(&home);
}

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) test seam state
static char g_foreign_from[700];

/* On the first call for g_moved_name: the listed folder is set aside and a foreign one takes its
   name. */
static void put_foreign_in_its_place(int dirfd, const char *name)
{
    (void)dirfd;
    if (strcmp(name, g_moved_name) == 0 && g_moved_calls++ == 0) {
        ASSERT_EQ_INT(rename(g_moved_from, g_moved_to), 0);
        ASSERT_EQ_INT(rename(g_foreign_from, g_moved_from), 0);
    }
}

/* Round 6: a real folder of another identity put under the listed name is not entered. Without
   the device and inode check the walk enters it and deletes foreign/keep. */
TEST(fileio_remove_tree_does_not_enter_a_foreign_folder_put_under_the_listed_name)
{
    Home home = home_begin();
    char root[600];
    char path[900];
    struct stat st;

    (void)snprintf(root, sizeof(root), "%s/tree", home.root);
    (void)snprintf(g_foreign_from, sizeof(g_foreign_from), "%s/foreign", home.root);
    ASSERT_EQ_INT(mkdir(root, 0700), 0);
    ASSERT_EQ_INT(mkdir(g_foreign_from, 0700), 0);
    make_dir(root, "a");
    make_file(g_foreign_from, "keep");
    (void)snprintf(g_moved_from, sizeof(g_moved_from), "%s/a", root);
    (void)snprintf(g_moved_to, sizeof(g_moved_to), "%s/a.orig", root);
    (void)snprintf(g_moved_name, sizeof(g_moved_name), "a");
    g_moved_calls = 0;
    fileio_test_walk_hook(put_foreign_in_its_place);
    fileio_remove_tree(root);
    fileio_test_walk_hook(NULL);
    ASSERT_EQ_INT(g_moved_calls, 1);
    (void)snprintf(path, sizeof(path), "%s/a/keep", root);
    ASSERT_EQ_INT(stat(path, &st), 0);
    home_end(&home);
}

/* Round 6: a stuck entry does not stop the walk: only it and its parents stay. */
TEST(fileio_remove_tree_goes_on_past_an_entry_it_cannot_remove)
{
    Home home = home_begin();
    char root[600];
    char path[900];
    struct stat st;

    if (geteuid() == 0) {
        home_end(&home);
        return;
    }
    (void)snprintf(root, sizeof(root), "%s/mixed", home.root);
    ASSERT_EQ_INT(mkdir(root, 0700), 0);
    make_dir(root, "a1");
    make_file(root, "a1/f");
    make_dir(root, "mm");
    make_dir(root, "mm/locked");
    make_file(root, "mm/locked/x");
    make_dir(root, "mm/empty_locked");
    make_dir(root, "zz");
    make_file(root, "top");
    (void)snprintf(path, sizeof(path), "%s/mm/locked", root);
    ASSERT_EQ_INT(chmod(path, 0), 0);
    (void)snprintf(path, sizeof(path), "%s/mm/empty_locked", root);
    ASSERT_EQ_INT(chmod(path, 0), 0);
    fileio_remove_tree(root);
    (void)snprintf(path, sizeof(path), "%s/a1", root);
    ASSERT_TRUE(lstat(path, &st) != 0);
    (void)snprintf(path, sizeof(path), "%s/zz", root);
    ASSERT_TRUE(lstat(path, &st) != 0);
    (void)snprintf(path, sizeof(path), "%s/top", root);
    ASSERT_TRUE(lstat(path, &st) != 0);
    (void)snprintf(path, sizeof(path), "%s/mm/empty_locked", root);
    ASSERT_TRUE(lstat(path, &st) != 0);
    (void)snprintf(path, sizeof(path), "%s/mm/locked", root);
    ASSERT_EQ_INT(lstat(path, &st), 0);
    ASSERT_EQ_INT(chmod(path, 0700), 0);
    fileio_remove_tree(root);
    (void)snprintf(path, sizeof(path), "%s/mm", root);
    ASSERT_TRUE(lstat(path, &st) != 0);
    home_end(&home);
}

/* Round 5: a walk that cannot open a folder for listing leaves it. */
TEST(fileio_remove_tree_leaves_a_folder_it_cannot_list)
{
    Home home = home_begin();
    char root[600];
    char path[700];
    int lim_rc = 0;
    struct rlimit saved;
    struct rlimit low;
    int held[256];
    int n = 0;
    struct stat st;

    (void)snprintf(root, sizeof(root), "%s/nofds", home.root);
    ASSERT_EQ_INT(mkdir(root, 0700), 0);
    (void)snprintf(path, sizeof(path), "%s/f", root);
    harness_write_file(path, "x");
    lim_rc = getrlimit(RLIMIT_NOFILE, &saved);
    ASSERT_EQ_INT(lim_rc, 0);
    low = saved;
    low.rlim_cur = 128;
    lim_rc = setrlimit(RLIMIT_NOFILE, &low);
    ASSERT_EQ_INT(lim_rc, 0);
    while (n < 256 && (held[n] = open("/dev/null", O_RDONLY | O_CLOEXEC)) >= 0) {
        n++;
    }
    ASSERT_TRUE(n > 0 && n < 256);
    if (n > 0 && n < 256) {
        ASSERT_EQ_INT(close(held[--n]), 0); /* exactly one descriptor free: the root takes it */
        fileio_remove_tree(root);
    }
    while (n > 0) {
        (void)close(held[--n]);
    }
    lim_rc = setrlimit(RLIMIT_NOFILE, &saved);
    ASSERT_EQ_INT(lim_rc, 0);
    ASSERT_EQ_INT(stat(path, &st), 0);
    fileio_remove_tree(root);
    ASSERT_TRUE(lstat(root, &st) != 0);
    home_end(&home);
}

/* Round 7: a folder that can be read but not searched (0400, 0600) cannot be listed again: it
   stays, with its parents, and the siblings go. */
TEST(fileio_remove_tree_goes_on_past_a_folder_it_can_read_but_not_search)
{
    Home home = home_begin();
    char root[600];
    char path[900];
    const char *modes[] = {"m/r4", "m/r6"};
    struct stat st;
    size_t i = 0;

    if (geteuid() == 0) {
        home_end(&home);
        return;
    }
    (void)snprintf(root, sizeof(root), "%s/readonly", home.root);
    ASSERT_EQ_INT(mkdir(root, 0700), 0);
    make_dir(root, "a");
    make_file(root, "a/f");
    make_file(root, "top");
    make_dir(root, "z");
    make_file(root, "z/f");
    make_dir(root, "m");
    make_dir(root, "m/e");
    make_dir(root, "m/r4");
    make_file(root, "m/r4/f");
    make_dir(root, "m/r6");
    make_file(root, "m/r6/f");
    (void)snprintf(path, sizeof(path), "%s/m/r4", root);
    ASSERT_EQ_INT(chmod(path, 0400), 0);
    (void)snprintf(path, sizeof(path), "%s/m/r6", root);
    ASSERT_EQ_INT(chmod(path, 0600), 0);
    fileio_remove_tree(root);
    (void)snprintf(path, sizeof(path), "%s/a", root);
    ASSERT_TRUE(lstat(path, &st) != 0);
    (void)snprintf(path, sizeof(path), "%s/z", root);
    ASSERT_TRUE(lstat(path, &st) != 0);
    (void)snprintf(path, sizeof(path), "%s/top", root);
    ASSERT_TRUE(lstat(path, &st) != 0);
    (void)snprintf(path, sizeof(path), "%s/m/e", root);
    ASSERT_TRUE(lstat(path, &st) != 0);
    for (i = 0; i < 2; i++) {
        (void)snprintf(path, sizeof(path), "%s/%s", root, modes[i]);
        ASSERT_EQ_INT(lstat(path, &st), 0);
        ASSERT_EQ_INT(chmod(path, 0700), 0);
    }
    fileio_remove_tree(root);
    ASSERT_TRUE(lstat(root, &st) != 0);
    home_end(&home);
}

/* Round 7: hundreds of folders that stay do not make the walk quadratic in a way that shows. */
TEST(fileio_remove_tree_with_400_stuck_folders_takes_under_a_second)
{
    Home home = home_begin();
    char root[600];
    char rel[64];
    char path[900];
    struct timespec t0;
    struct timespec t1;
    struct stat st;
    int i = 0;

    if (geteuid() == 0) {
        home_end(&home);
        return;
    }
    (void)snprintf(root, sizeof(root), "%s/many", home.root);
    ASSERT_EQ_INT(mkdir(root, 0700), 0);
    for (i = 0; i < 400; i++) {
        (void)snprintf(rel, sizeof(rel), "d%03d", i);
        make_dir(root, rel);
        (void)snprintf(rel, sizeof(rel), "d%03d/f", i);
        make_file(root, rel);
        (void)snprintf(path, sizeof(path), "%s/d%03d", root, i);
        ASSERT_EQ_INT(chmod(path, 0), 0);
    }
    ASSERT_EQ_INT(clock_gettime(CLOCK_MONOTONIC, &t0), 0);
    fileio_remove_tree(root);
    ASSERT_EQ_INT(clock_gettime(CLOCK_MONOTONIC, &t1), 0);
    ASSERT_TRUE(t1.tv_sec - t0.tv_sec < 1 ||
                (t1.tv_sec - t0.tv_sec == 1 && t1.tv_nsec < t0.tv_nsec));
    for (i = 0; i < 400; i++) {
        (void)snprintf(path, sizeof(path), "%s/d%03d", root, i);
        ASSERT_EQ_INT(chmod(path, 0700), 0);
    }
    fileio_remove_tree(root);
    ASSERT_TRUE(lstat(root, &st) != 0);
    home_end(&home);
}

/* Round 7: a hook that is refused after its folder was made removes that folder, so the next
   hook of the name is not "already installed". */
TEST(plugin_hook_that_is_denied_leaves_no_folder_behind)
{
    Home home = home_begin();
    char folder[600];
    const char *hook[] = {
        "plugin", "hook", "again", "--command", "/bin/echo", "--event", "memory.created",
    };
    char *out = NULL;
    char *err = NULL;
    struct stat st;

    allow_no();
    ASSERT_EQ_INT(run_at(&home, false, hook, 7, &out, &err), 1);
    drop_run(&out, &err);
    (void)snprintf(folder, sizeof(folder), "%s/remember/plugins/again", home.root);
    ASSERT_TRUE(lstat(folder, &st) != 0);
    allow_yes();
    ASSERT_EQ_INT(run_at(&home, false, hook, 7, &out, &err), 0);
    ASSERT_TRUE(strstr(err, "already installed") == NULL);
    drop_run(&out, &err);
    ASSERT_EQ_INT(lstat(folder, &st), 0);
    home_end(&home);
}

/* Round 7 (R6-4): a plugins folder the user cannot write to is a permission error, not the disk. */
TEST(plugin_hook_in_a_plugins_folder_it_cannot_write_names_the_permission)
{
    Home home = home_begin();
    char plugins[600];
    const char *hook[] = {
        "plugin", "hook", "denied", "--command", "/bin/echo", "--event", "memory.created",
    };
    char *out = NULL;
    char *err = NULL;

    if (geteuid() == 0) {
        home_end(&home);
        return;
    }
    (void)snprintf(plugins, sizeof(plugins), "%s/remember", home.root);
    ASSERT_EQ_INT(mkdir(plugins, 0700) == 0 || errno == EEXIST, 1);
    (void)snprintf(plugins, sizeof(plugins), "%s/remember/plugins", home.root);
    ASSERT_EQ_INT(mkdir(plugins, 0500), 0);
    allow_yes();
    ASSERT_EQ_INT(run_at(&home, false, hook, 7, &out, &err), 1);
    ASSERT_STR_CONTAINS(err, "can't create the plugin's folder because you don't have permission "
                             "to write in the plugins folder.");
    ASSERT_STR_CONTAINS(err,
                        "Give yourself write permission on the plugins folder, then try again.");
    ASSERT_STR_NOT_CONTAINS(err, "can't write plugin.json.");
    ASSERT_EQ_INT(chmod(plugins, 0700), 0);
    drop_run(&out, &err);
    home_end(&home);
}

void register_plugin_cli_tests(void)
{
    RUN_TEST(fileio_remove_tree_goes_on_past_a_folder_it_can_read_but_not_search);
    RUN_TEST(fileio_remove_tree_with_400_stuck_folders_takes_under_a_second);
    RUN_TEST(plugin_hook_that_is_denied_leaves_no_folder_behind);
    RUN_TEST(plugin_hook_in_a_plugins_folder_it_cannot_write_names_the_permission);
    RUN_TEST(plugin_hook_names_the_unknown_option_and_the_stray_word);
    RUN_TEST(fileio_remove_tree_does_not_climb_into_the_folder_the_walked_folder_moved_to);
    RUN_TEST(fileio_remove_tree_does_not_enter_a_foreign_folder_put_under_the_listed_name);
    RUN_TEST(fileio_remove_tree_goes_on_past_an_entry_it_cannot_remove);
    RUN_TEST(fileio_remove_tree_leaves_a_folder_it_cannot_list);
    RUN_TEST(fileio_remove_tree_removes_a_tree_3700_bytes_deep);
    RUN_TEST(fileio_remove_tree_does_not_enter_a_folder_swapped_for_a_link);
    RUN_TEST(fileio_remove_tree_leaves_what_it_cannot_remove);
    RUN_TEST(plugin_hook_refuses_a_stray_entry_at_the_plugin_path);
    RUN_TEST(plugin_hook_reports_an_unreadable_trust_json);
    RUN_TEST(plugin_commands_quote_an_unknown_option);
    RUN_TEST(plugin_not_found_and_hook_exists_report_out_of_memory);
    RUN_TEST(plugin_hook_refuses_a_name_that_is_already_installed);
    RUN_TEST(plugin_enable_fails_when_index_json_is_not_json);
    RUN_TEST(plugin_add_that_cannot_move_the_old_install_aside_keeps_it);
    RUN_TEST(plugin_remove_unlinks_a_symlinked_folder_and_keeps_its_target);
    RUN_TEST(plugin_log_follow_refuses_a_name_that_leaves_the_plugins_folder);
    RUN_TEST(plugin_enable_fails_when_index_json_cannot_be_read);
    RUN_TEST(plugin_search_dirs_orders_the_daemon_dir_first);
    RUN_TEST(plugin_hook_writes_enabled_user_layer);
    RUN_TEST(plugin_hook_disabled_no_row);
    RUN_TEST(plugin_hook_url_expand_creates_url_expand);
    RUN_TEST(plugin_enable_disable_scope_brain);
    RUN_TEST(plugin_add_update_confirms_and_rehashes);
    RUN_TEST(plugin_missing_c19);
    RUN_TEST(plugin_remove_keeps_data_c37);
    RUN_TEST(plugin_remove_delete_data);
    RUN_TEST(plugin_remove_of_a_name_that_is_not_a_segment_deletes_nothing);
    RUN_TEST(plugin_commands_refuse_names_that_are_not_one_plain_segment);
    RUN_TEST(plugin_trust_and_enable_of_a_path_name_are_not_found);
    RUN_TEST(plugin_remove_json_of_a_name_not_installed_has_data);
    RUN_TEST(plugin_enable_fails_when_index_json_cannot_be_updated);
    RUN_TEST(hooks_log_purge_replaces_a_symlink_and_leaves_its_target);
    RUN_TEST(plugin_status_ack_keeps_a_halt_file_it_cannot_read);
    RUN_TEST(unknown_field_c35);
    RUN_TEST(hyphen_name_c36);
    RUN_TEST(plugin_status_json_exit_0);
    RUN_TEST(hooks_log_rotation_5mb_3_files_30_days);
    RUN_TEST(log_follow_json_skipped_source_is_plugin_run);
    RUN_TEST(log_follow_prints_a_new_run_once_and_a_stderr_line_once);
    RUN_TEST(processes_off_plugin_hook_unsupported);
    RUN_TEST(plugin_log_stdin_wait_times_out_and_stops_on_eof);
    RUN_TEST(plugin_list_show_status_and_json);
    RUN_TEST(plugin_hook_flags_cwd_and_errors);
    RUN_TEST(plugin_add_dev_denied_unhashable_and_terminal);
    RUN_TEST(plugin_trust_file_busy_and_unwritable);
    RUN_TEST(plugin_enable_trust_ack_and_remove_copy);
    RUN_TEST(plugin_log_human_json_stderr_and_since);
    RUN_TEST(plugin_load_dev_and_trust_edges);
    RUN_TEST(plugin_edges_for_copy_trust_and_remove);
    RUN_TEST(plugin_plugins_dir_and_missing_remove);
    RUN_TEST(plugin_resolve_plugins_dir_edges);
    RUN_TEST(the_runner_pins_the_environment_before_any_suite);
    RUN_TEST(plugin_commands_survive_an_allocation_failure_at_every_step);
    RUN_TEST(plugin_commands_survive_an_allocation_failure_with_dev_and_missing_plugins);
    RUN_TEST(plugin_enable_survives_an_allocation_failure_registering_a_renamed_manifest);
    RUN_TEST(plugin_status_ack_survives_an_allocation_failure_at_every_step);
    RUN_TEST(plugin_hook_and_remove_refuse_bad_arguments);
    RUN_TEST(plugin_show_that_cannot_print_exits_1);
    RUN_TEST(plugin_add_that_cannot_read_the_clock_exits_1_and_installs_nothing);
    RUN_TEST(a_dev_plugin_folder_that_cannot_be_joined_reports_out_of_memory);
    RUN_TEST(hooks_log_purge_removes_a_log_whose_every_line_is_old);
    RUN_TEST(plugin_add_keeps_the_exec_bit_and_drops_the_other_modes);
    RUN_TEST(plugin_add_refuses_a_symlink_in_the_folder_and_installs_nothing);
    RUN_TEST(plugin_add_copies_16_levels_and_refuses_17);
    RUN_TEST(a_refused_update_keeps_the_installed_code);
    RUN_TEST(plugin_remove_drops_the_trust_record);
    RUN_TEST(plugin_status_ack_rewrites_the_halt_file_private_and_keeps_other_rows);
    RUN_TEST(plugin_hook_writes_a_private_manifest_with_its_working_directory);
    RUN_TEST(plugin_hook_timeout_bounds);
    RUN_TEST(plugin_enable_clears_only_crash_loop);
    RUN_TEST(plugin_trust_fails_when_index_json_cannot_be_updated);
    RUN_TEST(plugin_json_index_words_follow_the_enabled_state);
    RUN_TEST(plugin_status_reports_the_disabled_reason_of_index_json);
    RUN_TEST(plugin_list_brain_row_beats_user_row);
    RUN_TEST(plugin_list_does_not_list_a_turned_off_plugin_with_no_folder);
    RUN_TEST(plugin_enable_checks_trust_in_the_hosts_plugins_folder);
    RUN_TEST(hooks_log_rotates_at_exactly_5_mib);
    RUN_TEST(plugin_log_reads_three_rotated_files_and_purges_them);
    RUN_TEST(hooks_log_append_refuses_a_symlink_and_leaves_its_target);
    RUN_TEST(hooks_log_purge_keeps_a_long_line_after_a_short_one);
    RUN_TEST(hooks_log_purge_keeps_a_line_exactly_30_days_old);
    RUN_TEST(plugin_log_since_keeps_a_record_exactly_at_the_cutoff);
    RUN_TEST(plugin_log_plain_skipped_line_counts_zero_one_and_two_events);
    RUN_TEST(plugin_log_json_entries_have_the_data_shape_of_follow);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,readability-identifier-length,bugprone-easily-swappable-parameters,concurrency-mt-unsafe,bugprone-multi-level-implicit-pointer-conversion,android-cloexec-open,android-cloexec-dup,android-cloexec-pipe,hicpp-signed-bitwise,bugprone-implicit-widening-of-multiplication-result,readability-implicit-bool-conversion)
