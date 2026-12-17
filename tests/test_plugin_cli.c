#include "cmd_plugin.h"
#include "events.h"
#include "harness.h"
#include "plugin_settings.h"
#include "plugin_trust.h"
#include "register.h"
#include "remember_app.h"
#include "remember_env.h"
#include "settings.h"
#include "test.h"
#include "test_alloc.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
    free(out);
    free(err);
    out = NULL;
    err = NULL;
    rc = run_at(&home, false, get, 4, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STREQ(out, "true\n");
    free(out);
    free(err);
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
    free(out);
    free(err);
    out = NULL;
    err = NULL;
    rc = run_at(&home, false, get, 4, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STREQ(out, "false\n");
    free(out);
    free(err);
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
    free(out);
    free(err);
    out = NULL;
    err = NULL;
    rc = run_at(&home, false, get, 4, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STREQ(out, "true\n");
    free(out);
    free(err);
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
    free(out);
    free(err);
    out = NULL;
    err = NULL;
    rc = run_at(&home, false, on, 5, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    free(out);
    free(err);
    out = NULL;
    err = NULL;
    rc = run_at(&home, false, brain, 6, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STREQ(out, "true\n");
    free(out);
    free(err);
    out = NULL;
    err = NULL;
    rc = run_at(&home, false, user, 6, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STREQ(out, "(unset)\n");
    free(out);
    free(err);
    out = NULL;
    err = NULL;
    rc = run_at(&home, false, off, 5, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    free(out);
    free(err);
    out = NULL;
    err = NULL;
    rc = run_at(&home, false, brain, 6, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STREQ(out, "false\n");
    free(out);
    free(err);
    home_end(&home);
}

TEST(plugin_add_builtin_name_c18)
{
    Home home = home_begin();
    char dir[256];
    const char *args[] = {"plugin", "add", dir};
    char *out = NULL;
    char *err = NULL;
    int rc = 0;

    (void)snprintf(dir, sizeof(dir), "%s/src", home.root);
    write_plugin(dir,
                 "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"hybrid\",\"plugin_"
                 "version\":\"0.1.0\",\"protocol\":1,\"actions\":[{\"name\":\"run\",\"events\":["
                 "\"memory.created\"],\"run\":{\"command\":[\"/bin/echo\"]}}]}");
    allow_yes();
    rc = run_at(&home, false, args, 3, &out, &err);
    ASSERT_EQ_INT(rc, 1);
    ASSERT_STR_CONTAINS(err, "\"hybrid\" is built in, so you can't add a plugin with that name.");
    ASSERT_STR_CONTAINS(err, "Give your plugin another name in its plugin.json.");
    free(out);
    free(err);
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
    free(out);
    free(err);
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
        free(out);
        free(err);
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
    free(out);
    free(err);
    out = NULL;
    err = NULL;
    rc = run_at(&home, false, rm, 3, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    free(out);
    free(err);
    out = NULL;
    err = NULL;
    rc = run_at(&home, false, list, 2, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(err, "plugin \"wake\" is turned on for this brain but isn't installed.");
    ASSERT_STR_CONTAINS(err, "The brain's setting \"plugin.wake.enabled\" is still there.");
    ASSERT_STR_CONTAINS(out, "wake");
    ASSERT_STR_CONTAINS(out, "index off");
    ASSERT_STR_CONTAINS(out, "missing");
    free(out);
    free(err);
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
    free(out);
    free(err);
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
    free(out);
    free(err);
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
    free(out);
    free(err);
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
    free(out);
    free(err);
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
    free(out);
    free(err);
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
        free(out);
        free(err);
        assert_nothing_deleted(&home, data_file);
    }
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
    free(out);
    free(err);
    out = NULL;
    err = NULL;
    ASSERT_EQ_INT(run_at(&home, false, on, 3, &out, &err), 2);
    free(out);
    free(err);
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
    free(out);
    free(err);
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
    free(out);
    free(err);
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
    free(out);
    free(err);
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
    free(out);
    free(err);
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
    free(out);
    free(err);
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
    ASSERT_STR_CONTAINS(out, "\"last_problems\":[]");
    ASSERT_STR_CONTAINS(out, "\"name\":\"hybrid\"");
    ASSERT_STREQ(err, "");
    free(out);
    free(err);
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
    free(out);
    free(err);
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

    ASSERT_EQ_INT(plugin_hooks_log_append(home.db, "{\"version\":1,\"at\":\"2026-11-18T10:00:00."
                                                   "000Z\",\"event\":\"memory.created\","
                                                   "\"plugin\":\"wake\",\"action\":\"run\"}"),
                  0);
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
        (void)plugin_hooks_log_append(home.db, "{\"version\":1,\"at\":\"2026-11-18T10:05:00.000Z\","
                                               "\"event\":\"memory.updated\",\"plugin\":\"wake\","
                                               "\"action\":\"run\"}");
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
    free(out);
    free(err);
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
    free(out);
    free(err);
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
    const char *show_h[] = {"plugin", "show", "hybrid"};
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
    free(out);
    free(err);
    rc = run_at(&home, true, add, 3, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(out, "\"updated\":true");
    free(out);
    free(err);
    rc = run_at(&home, false, list, 2, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(out, "ranker");
    ASSERT_STR_CONTAINS(out, "enabled");
    ASSERT_STR_CONTAINS(out, "no index");
    free(out);
    free(err);
    rc = run_at(&home, true, list, 2, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(out, "\"plugin_version\":\"0.2.0\"");
    ASSERT_STR_CONTAINS(out, "\"timeout\":\"30s\"");
    ASSERT_STR_CONTAINS(out, "\"timeout_ms\":1500");
    ASSERT_STR_CONTAINS(out, "\"builtin\":true");
    free(out);
    free(err);
    rc = run_at(&home, false, show, 3, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(out, "trusted");
    ASSERT_STR_CONTAINS(out, "no index");
    free(out);
    free(err);
    rc = run_at(&home, true, show, 3, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(out, "\"type\":\"plugin.show.result\"");
    ASSERT_STR_CONTAINS(out, "\"trusted\":true");
    free(out);
    free(err);
    rc = run_at(&home, true, show_h, 3, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(out, "\"name\":\"hybrid\"");
    free(out);
    free(err);
    rc = run_at(&home, true, status, 3, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(out, "\"budget\":\"800ms\"");
    ASSERT_STR_CONTAINS(out, "\"point\":\"search.results\"");
    ASSERT_STR_CONTAINS(out, "\"point\":\"action\"");
    free(out);
    free(err);
    rc = run_at(&home, false, missing, 3, &out, &err);
    ASSERT_EQ_INT(rc, 2);
    ASSERT_STR_CONTAINS(err, "no plugin \"nosuch\"");
    free(out);
    free(err);
    rc = run_at(&home, false, usage, 2, &out, &err);
    ASSERT_EQ_INT(rc, 1);
    free(out);
    free(err);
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
    const char *hybrid[] = {"plugin",    "hook",    "hybrid",        "--command",
                            "/bin/echo", "--event", "memory.created"};
    char *out = NULL;
    char *err = NULL;
    int rc = 0;

    (void)snprintf(cwd, sizeof(cwd), "~/work");
    allow_yes();
    rc = run_at(&home, true, args, (int)(sizeof(args) / sizeof(args[0])), &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(out, "\"name\":\"url_expand\"");
    free(out);
    free(err);
    rc = run_at(&home, false, bad_cwd, 9, &out, &err);
    ASSERT_EQ_INT(rc, 1);
    ASSERT_STR_CONTAINS(err, "invalid --cwd");
    free(out);
    free(err);
    rc = run_at(&home, false, bad_time, 9, &out, &err);
    ASSERT_EQ_INT(rc, 1);
    ASSERT_STR_CONTAINS(err, "invalid --timeout");
    free(out);
    free(err);
    rc = run_at(&home, false, bad_name, 7, &out, &err);
    ASSERT_EQ_INT(rc, 1);
    ASSERT_STR_CONTAINS(err, "invalid plugin name");
    free(out);
    free(err);
    rc = run_at(&home, false, hybrid, 7, &out, &err);
    ASSERT_EQ_INT(rc, 1);
    ASSERT_STR_CONTAINS(err, "is built in");
    free(out);
    free(err);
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
    free(out);
    free(err);
    cmd_plugin_set_terminal(1);
    rc = run_at(&home, true, dev, 4, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(out, "\"dev\":true");
    free(out);
    free(err);
    rc = run_at(&home, false, list, 2, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(out, "dev");
    free(out);
    free(err);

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
        free(out);
        free(err);
        rc = run_at(&home, false, list, 2, &out, &err);
        ASSERT_EQ_INT(rc, 0);
        ASSERT_STR_CONTAINS(out, "side");
        free(out);
        free(err);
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
        free(out);
        free(err);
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
            free(out);
            free(err);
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
            free(out);
            free(err);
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
        free(out);
        free(err);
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
        free(out);
        free(err);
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
        free(out);
        free(err);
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
        free(out);
        free(err);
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
    free(out);
    free(err);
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
        free(out);
        free(err);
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
        free(out);
        free(err);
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
        free(out);
        free(err);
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
    free(out);
    free(err);
    {
        const char *on[] = {"plugin", "enable", "wake"};
        const char *bad[] = {"plugin", "enable", "missing"};
        const char *scope[] = {"plugin", "disable", "wake", "--scope", "nope"};
        const char *json[] = {"plugin", "disable", "wake", "--scope", "brain"};

        rc = run_at(&home, true, json, 5, &out, &err);
        ASSERT_EQ_INT(rc, 0);
        ASSERT_STR_CONTAINS(out, "\"enabled\":false");
        ASSERT_STR_CONTAINS(out, "\"scope\":\"brain\"");
        free(out);
        free(err);
        rc = run_at(&home, false, on, 3, &out, &err);
        ASSERT_EQ_INT(rc, 0);
        free(out);
        free(err);
        /* User and brain rows for the same key take the update branch of note_enabled. */
        rc = run_at(&home, false, (const char *[]){"plugin", "list"}, 2, &out, &err);
        ASSERT_EQ_INT(rc, 0);
        free(out);
        free(err);
        rc = run_at(&home, false, bad, 3, &out, &err);
        ASSERT_EQ_INT(rc, 2);
        ASSERT_STR_CONTAINS(err, "isn't installed");
        free(out);
        free(err);
        rc = run_at(&home, false, scope, 5, &out, &err);
        ASSERT_EQ_INT(rc, 1);
        ASSERT_STR_CONTAINS(err, "invalid --scope");
        free(out);
        free(err);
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
        free(out);
        free(err);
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
        free(out);
        free(err);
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
        free(out);
        free(err);
        rc = run_at(&home, false, ack, 4, &out, &err);
        ASSERT_EQ_INT(rc, 0);
        free(out);
        free(err);
        rc = run_at(&home, false, named, 3, &out, &err);
        ASSERT_EQ_INT(rc, 0);
        ASSERT_TRUE(strstr(err, "\"wake\" was stopped") == NULL);
        free(out);
        free(err);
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
        free(out);
        free(err);
        free(list);
        free(dir_a);
        free(dir_b);
    }
    {
        const char *hybrid[] = {"plugin", "remove", "hybrid"};

        rc = run_at(&home, false, hybrid, 3, &out, &err);
        ASSERT_EQ_INT(rc, 2);
        free(out);
        free(err);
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
    free(out);
    free(err);
    rc = run_at(&home, true, as_json, 3, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(out, "\"entries\":[");
    ASSERT_STR_CONTAINS(out, "skipped_source");
    ASSERT_STR_CONTAINS(out, "\"plugin\":\"wake\"");
    free(out);
    free(err);
    plugin_log_set_follow_rounds(1);
    rc = run_at(&home, true, follow, 4, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(out, "\"type\":\"plugin.stderr\"");
    ASSERT_STR_CONTAINS(out, "\"line\":\"first\"");
    ASSERT_STR_CONTAINS(out, "\"type\":\"plugin.run\"");
    free(out);
    free(err);
    rc = run_at(&home, false, since, 5, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    free(out);
    free(err);
    rc = run_at(&home, false, bad, 4, &out, &err);
    ASSERT_EQ_INT(rc, 1);
    ASSERT_STR_CONTAINS(err, "invalid --since");
    free(out);
    free(err);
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
            free(out);
            free(err);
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
        free(out);
        free(err);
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
        char hybrid_dir[256];

        (void)snprintf(empty, sizeof(empty), "%s/empty", home.root);
        (void)snprintf(bad, sizeof(bad), "%s/bad", home.root);
        (void)snprintf(hybrid_dir, sizeof(hybrid_dir), "%s/hy", home.root);
        ASSERT_EQ_INT(mkdir(empty, 0700), 0);
        write_plugin(bad, "{");
        write_plugin(
            hybrid_dir,
            "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"hybrid\",\"plugin_"
            "version\":\"1.0.0\",\"protocol\":1,\"actions\":[{\"name\":\"run\",\"events\":["
            "\"memory.created\"],\"run\":{\"command\":[\"/bin/echo\"]}}]}");
        ASSERT_EQ_INT(plugin_settings_load_dev(empty, reg, &list), PLUGIN_SETTINGS_OK);
        ASSERT_EQ_INT(plugin_settings_load_dev(bad, reg, &list), PLUGIN_SETTINGS_OK);
        ASSERT_EQ_INT(plugin_settings_load_dev(hybrid_dir, reg, &list), PLUGIN_SETTINGS_OK);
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
        status = plugin_trust_check_installed(data, "wake", getenv("PATH"));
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
        free(out);
        free(err);
        {
            char dir2[256];
            const char *dev2[] = {"plugin", "add", "--dev", dir2};

            (void)snprintf(dir2, sizeof(dir2), "%s/src2", home.root);
            write_plugin(
                dir2, "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"side\",\"plugin_"
                      "version\":\"0.1.0\",\"protocol\":1,\"actions\":[{\"name\":\"run\","
                      "\"events\":[\"memory.created\"],\"run\":{\"command\":[\"/bin/echo\"]}}]}");
            (void)run_at(&home, false, dev2, 4, &out, &err);
            free(out);
            free(err);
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
    free(out);
    free(err);
    out = NULL;
    err = NULL;
    ASSERT_EQ_INT(run_at(&home, false, add, 3, &out, &err), 0);
    free(out);
    free(err);
    out = NULL;
    err = NULL;
    allow_no();
    rc = run_at(&home, false, add, 3, &out, &err);
    ASSERT_EQ_INT(rc, 1);
    ASSERT_STR_CONTAINS(err, "wasn't allowed");
    free(out);
    free(err);
    allow_yes();
    {
        const char *trust_h[] = {"plugin", "trust", "hybrid"};
        char long_cwd[4200];
        const char *bad_cwd[] = {"plugin",  "hook",           "wide",  "--command", "/bin/echo",
                                 "--event", "memory.created", "--cwd", long_cwd};

        rc = run_at(&home, true, trust_h, 3, &out, &err);
        ASSERT_EQ_INT(rc, 0);
        ASSERT_STR_CONTAINS(out, "\"trusted\":true");
        free(out);
        free(err);
        memset(long_cwd, 'a', sizeof(long_cwd) - 1U);
        long_cwd[0] = '/';
        long_cwd[sizeof(long_cwd) - 1U] = '\0';
        rc = run_at(&home, false, bad_cwd, 9, &out, &err);
        ASSERT_EQ_INT(rc, 1);
        free(out);
        free(err);
        bad_cwd[8] = "/tmp";
        rc = run_at(&home, false, bad_cwd, 9, &out, &err);
        ASSERT_EQ_INT(rc, 0);
        free(out);
        free(err);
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
        free(out);
        free(err);
        out = NULL;
        err = NULL;
        (void)snprintf(userdb, sizeof(userdb), "%s/user.db", data);
        ASSERT_EQ_INT(chmod(userdb, 0), 0);
        rc = run_at(&home, false, on, 3, &out, &err);
        ASSERT_EQ_INT(chmod(userdb, 0600), 0);
        ASSERT_EQ_INT(rc, 1);
        free(out);
        free(err);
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
        ASSERT_EQ_INT(rc, 0);
        free(out);
        free(err);
        out = NULL;
        err = NULL;
        harness_write_file(index, "{\"disabled_reason\":\"crash_loop\"}\n");
        rc = run_at(&home, true, (const char *[]){"plugin", "status", "wake"}, 3, &out, &err);
        ASSERT_EQ_INT(rc, 0);
        ASSERT_STR_CONTAINS(out, "crash_loop");
        free(out);
        free(err);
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
        free(out);
        free(err);
        out = NULL;
        err = NULL;
        rc = run_at(&home, true, on, 3, &out, &err);
        ASSERT_EQ_INT(rc, 0);
        ASSERT_STR_CONTAINS(out, "\"name\":\"side\"");
        free(out);
        free(err);
        rc = run_at(&home, false, trust, 3, &out, &err);
        ASSERT_EQ_INT(rc, 0);
        free(out);
        free(err);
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
        free(out);
        free(err);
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
        free(out);
        free(err);
    }
    {
        const char *status[] = {"plugin", "status"};

        rc = run_at(&home, false, status, 2, &out, &err);
        /* wake's enabled row may still be set after remove, so status warns it is missing. */
        (void)rc;
        free(out);
        free(err);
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
    free(out);
    free(err);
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
    free(out);
    free(err);
    out = NULL;
    err = NULL;

    rc = run_at(&home, false, rm, 3, &out, &err);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(out, "Removed \"wake\".");
    free(out);
    free(err);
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
    const char *set[] = {"settings", "set", "plugin.hybrid.enabled", "true"};
    int rc = 0;

    memset(huge, 'p', 4096U);
    huge[0] = '/';
    huge[4096U] = '\0';
    memset(&env, 0, sizeof(env));
    env.plugins_dir = huge;
    cmd_plugin_set_host(&env);
    ASSERT_EQ_INT(plugin_resolve_plugins_dir(small, sizeof(small)), -1);
    rc = run_at(&home, false, list, 2, &out, &err);
    ASSERT_EQ_INT(rc, 1);
    ASSERT_STR_CONTAINS(err, "too long");
    free(out);
    free(err);
    out = NULL;
    err = NULL;

    /* No data dir: the resolver reports that, and a settings write cannot proceed. */
    cmd_plugin_set_host(NULL);
    unsetenv("XDG_DATA_HOME");
    unsetenv("HOME");
    ASSERT_EQ_INT(plugin_resolve_plugins_dir(small, sizeof(small)), 1);
    rc = run_at(&home, false, set, 4, &out, &err);
    ASSERT_EQ_INT(rc, 1);
    free(out);
    free(err);
    home_end(&home);
}

void register_plugin_cli_tests(void)
{
    RUN_TEST(plugin_search_dirs_orders_the_daemon_dir_first);
    RUN_TEST(plugin_hook_writes_enabled_user_layer);
    RUN_TEST(plugin_hook_disabled_no_row);
    RUN_TEST(plugin_hook_url_expand_creates_url_expand);
    RUN_TEST(plugin_enable_disable_scope_brain);
    RUN_TEST(plugin_add_builtin_name_c18);
    RUN_TEST(plugin_add_update_confirms_and_rehashes);
    RUN_TEST(plugin_missing_c19);
    RUN_TEST(plugin_remove_keeps_data_c37);
    RUN_TEST(plugin_remove_delete_data);
    RUN_TEST(plugin_remove_of_a_name_that_is_not_a_segment_deletes_nothing);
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
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,readability-identifier-length,bugprone-easily-swappable-parameters,concurrency-mt-unsafe,bugprone-multi-level-implicit-pointer-conversion,android-cloexec-open,android-cloexec-dup,android-cloexec-pipe,hicpp-signed-bitwise,bugprone-implicit-widening-of-multiplication-result,readability-implicit-bool-conversion)
