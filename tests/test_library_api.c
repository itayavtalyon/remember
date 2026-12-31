#include "appio.h"
#include "cli_env.h"
#include "cmd_plugin.h"
#include "commands.h"
#include "commands_common.h"
#include "diag.h"
#include "events.h"
#include "harness.h"
#include "normalize.h"
#include "plugin_trust.h"
#include "register.h"
#include "remember.h"
#include "remember_api.h"
#include "store.h"
#include "test.h"
#include "util.h"

#include <pthread.h>
#include <sqlite3.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* Sizes, counts, times and the bytes of the fixtures are the data under test; the helpers take two
   strings that mean different things each. */
// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,bugprone-easily-swappable-parameters)

/* Plan 29 (specs/LIBRARY-API.md). Decisions: decision:library-handle-api,
   decision:remember-env, decision:2026-11-11-handle-api-shape,
   decision:2026-11-12-x1-remember-call-requests,
   decision:2026-11-12-x1-gaps-bin-keep-archived-hidden, decision:2026-11-22-plan29-stop-and-ask. */

/* One brain in its own folder, and an env whose data dir sits beside it as the CLI finds it:
   <dir>/xdg/remember, with XDG_DATA_HOME=<dir>/xdg for the CLI runs of the same test. */
typedef struct {
    char *brain;
    char *data_dir;
    char *xdg;
    RememberEnv env;
} Fixture;

static void given_fixture(Fixture *f)
{
    char *dir = NULL;
    size_t n = 0;

    memset(f, 0, sizeof(*f));
    f->brain = make_temp_db_path();
    ASSERT_TRUE(f->brain != NULL);
    if (f->brain == NULL) { // asserts do not stop the test; the analyzer needs the path cut
        return;
    }
    dir = dir_of_path(f->brain);
    ASSERT_TRUE(dir != NULL);
    if (dir == NULL) {
        return;
    }
    n = strlen(dir) + sizeof("/xdg/remember");
    f->data_dir = (char *)malloc(n);
    f->xdg = (char *)malloc(n);
    ASSERT_TRUE(f->data_dir != NULL);
    ASSERT_TRUE(f->xdg != NULL);
    if (f->data_dir == NULL || f->xdg == NULL) {
        free(dir);
        return;
    }
    (void)snprintf(f->xdg, n, "%s/xdg", dir);
    (void)snprintf(f->data_dir, n, "%s/xdg/remember", dir);
    free(dir);
    // NOLINTNEXTLINE(concurrency-mt-unsafe) single-threaded test process
    ASSERT_EQ_INT(setenv("XDG_DATA_HOME", f->xdg, 1), 0);
    memset(&f->env, 0, sizeof(f->env));
    f->env.struct_size = (uint32_t)sizeof(RememberEnv);
    f->env.data_dir = f->data_dir;
}

static void fixture_free(Fixture *f)
{
    free(f->brain);
    free(f->data_dir);
    free(f->xdg);
}

/* An open handle on the fixture's brain. */
static RememberHandle *given_handle(const Fixture *f)
{
    RememberHandle *h = NULL;
    char *error_json = NULL;

    ASSERT_EQ_INT(remember_open(&f->env, f->brain, &h, &error_json), 0);
    ASSERT_TRUE(h != NULL);
    remember_free(error_json);
    return h;
}

/* The reply to one request (heap). */
static char *call(RememberHandle *h, const char *request)
{
    char *reply = remember_call(h, request);

    ASSERT_TRUE(reply != NULL);
    return reply != NULL ? reply : strdup("");
}

/* The CLI's stdout for these args against the fixture's brain, with --json. */
static char *cli_json(const Fixture *f, const char *const *args, size_t n)
{
    const char *full[16];
    CmdResult r;
    char *out = NULL;
    size_t i = 0;

    ASSERT_TRUE(n + 1U < sizeof(full) / sizeof(full[0]));
    full[0] = "--json";
    for (i = 0; i < n; i++) {
        full[i + 1U] = args[i];
    }
    r = run_remember(f->brain, full, n + 1U, NULL);
    out = strdup(r.out);
    cmd_result_free(&r);
    return out;
}

/* open must fail with this message and fix, as a brain.open.result envelope. */
static void assert_open_fails(const RememberEnv *env, const char *brain, const char *message,
                              const char *fix)
{
    RememberHandle *h = (RememberHandle *)&h;
    char *error_json = NULL;
    char want[512];

    ASSERT_EQ_INT(remember_open(env, brain, &h, &error_json), 1);
    ASSERT_TRUE(h == NULL);
    ASSERT_TRUE(error_json != NULL);
    (void)snprintf(want, sizeof(want),
                   "{\"format\":\"remember-message\",\"version\":1,\"type\":\"brain.open."
                   "result\",\"error\":{\"code\":\"invalid_argument\",\"message\":\"%s\","
                   "\"fix\":\"%s\",\"retryable\":false}}\n",
                   message, fix);
    ASSERT_STREQ(error_json != NULL ? error_json : "", want);
    remember_free(error_json);
}

TEST(open_fails_when_sqlite_cannot_start)
{
    Fixture f;
    RememberHandle *h = (RememberHandle *)&h;
    char *error_json = NULL;

    given_fixture(&f);
    store_test_fail_sqlite_library_init(1);
    ASSERT_EQ_INT(remember_open(&f.env, f.brain, &h, &error_json), 1);
    ASSERT_TRUE(h == NULL);
    ASSERT_TRUE(error_json != NULL);
    ASSERT_STR_CONTAINS(error_json != NULL ? error_json : "", "\"code\":\"internal\"");
    ASSERT_STR_CONTAINS(error_json != NULL ? error_json : "",
                        "\"message\":\"SQLite could not start.\"");
    remember_free(error_json);
    store_test_fail_sqlite_library_init(0);
    fixture_free(&f);
}

TEST(open_null_env_fails_invalid_argument)
{
    Fixture f;

    given_fixture(&f);
    assert_open_fails(NULL, f.brain, "remember_open got no env.",
                      "Pass a RememberEnv with struct_size and data_dir set.");
    fixture_free(&f);
}

TEST(open_small_struct_size_fails)
{
    Fixture f;

    given_fixture(&f);
    f.env.struct_size = (uint32_t)(offsetof(RememberEnv, callback_ctx) + sizeof(void *) - 1U);
    assert_open_fails(&f.env, f.brain, "the env's struct_size is too small.",
                      "Set struct_size to sizeof(RememberEnv).");
    f.env.struct_size = (uint32_t)(offsetof(RememberEnv, callback_ctx) + sizeof(void *));
    {
        RememberHandle *h = NULL;
        char *error_json = NULL;

        ASSERT_EQ_INT(remember_open(&f.env, f.brain, &h, &error_json), 0);
        ASSERT_TRUE(h != NULL);
        remember_close(h);
    }
    fixture_free(&f);
}

/* decision:2026-12-28-remember-pr94-library-api-spec-holes, S3 B: a larger struct_size is refused
   whatever its trailing bytes hold. */
TEST(open_larger_struct_size_fails)
{
    Fixture f;

    given_fixture(&f);
    f.env.struct_size = (uint32_t)sizeof(RememberEnv) + 1U;
    assert_open_fails(&f.env, f.brain,
                      "the env's struct_size is larger than this build's RememberEnv.",
                      "Set struct_size to sizeof(RememberEnv).");
    fixture_free(&f);
}

/* S4 A: out == NULL is invalid_argument, and error_json is NULL after a success. */
TEST(open_null_out_fails_invalid_argument)
{
    Fixture f;
    char *error_json = NULL;

    given_fixture(&f);
    ASSERT_EQ_INT(remember_open(&f.env, f.brain, NULL, &error_json), 1);
    ASSERT_TRUE(error_json != NULL);
    ASSERT_STR_CONTAINS(error_json != NULL ? error_json : "", "\"code\":\"invalid_argument\"");
    ASSERT_STR_CONTAINS(error_json != NULL ? error_json : "",
                        "\"message\":\"remember_open got no out.\"");
    remember_free(error_json);
    ASSERT_EQ_INT(remember_open(&f.env, f.brain, NULL, NULL), 1);
    fixture_free(&f);
}

TEST(open_success_sets_error_json_to_null)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *error_json = (char *)&error_json; /* not NULL: a success must overwrite it */

    given_fixture(&f);
    ASSERT_EQ_INT(remember_open(&f.env, f.brain, &h, &error_json), 0);
    ASSERT_TRUE(h != NULL);
    ASSERT_TRUE(error_json == NULL);
    remember_close(h);
    fixture_free(&f);
}

/* S5 A: a NULL request is an invalid_argument envelope, not a NULL reply. */
TEST(call_null_request_is_invalid_argument)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *reply = NULL;

    given_fixture(&f);
    h = given_handle(&f);
    reply = remember_call(h, NULL);
    ASSERT_TRUE(reply != NULL);
    ASSERT_STR_CONTAINS(reply != NULL ? reply : "", "\"type\":\"unknown.result\"");
    ASSERT_STR_CONTAINS(reply != NULL ? reply : "", "\"code\":\"invalid_argument\"");
    remember_free(reply);
    remember_close(h);
    fixture_free(&f);
}

/* S7 A: an empty optional path is relative (invalid_argument); ".." segments are not looked at. */
TEST(open_empty_optional_path_fails_and_dotdot_segments_pass)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *error_json = NULL;
    char dotted[600];

    given_fixture(&f);
    f.env.runtime_dir = "";
    assert_open_fails(&f.env, f.brain, "a path in the env is not an absolute path.",
                      "Give an absolute path.");
    (void)snprintf(dotted, sizeof(dotted), "%s/../plugins", f.data_dir);
    f.env.runtime_dir = NULL;
    f.env.plugins_dir = dotted;
    ASSERT_EQ_INT(remember_open(&f.env, f.brain, &h, &error_json), 0);
    ASSERT_TRUE(h != NULL);
    remember_close(h);
    fixture_free(&f);
}

TEST(open_relative_data_dir_fails)
{
    Fixture f;
    static const char k_message[] = "the env's data_dir is missing or is not an absolute path.";

    given_fixture(&f);
    f.env.data_dir = "data";
    assert_open_fails(&f.env, f.brain, k_message, "Give an absolute path.");
    f.env.data_dir = NULL;
    assert_open_fails(&f.env, f.brain, k_message, "Give an absolute path.");
    fixture_free(&f);
}

TEST(open_relative_brain_or_optional_path_fails)
{
    Fixture f;
    static const char k_env_path[] = "a path in the env is not an absolute path.";

    given_fixture(&f);
    assert_open_fails(&f.env, "test.db", "the brain path is missing or is not an absolute path.",
                      "Give an absolute path.");
    assert_open_fails(&f.env, NULL, "the brain path is missing or is not an absolute path.",
                      "Give an absolute path.");
    f.env.user_db_path = "user.db";
    assert_open_fails(&f.env, f.brain, k_env_path, "Give an absolute path.");
    f.env.user_db_path = NULL;
    f.env.runtime_dir = "run";
    assert_open_fails(&f.env, f.brain, k_env_path, "Give an absolute path.");
    f.env.runtime_dir = NULL;
    f.env.plugins_dir = "plugins";
    assert_open_fails(&f.env, f.brain, k_env_path, "Give an absolute path.");
    fixture_free(&f);
}

TEST(open_unknown_flag_capability_or_long_timeout_fails)
{
    Fixture f;
    static const char k_message[] = "the env has a flag, a capability or a busy_timeout_ms that "
                                    "remember does not accept.";
    static const char k_fix[] = "Use only the REMEMBER_FLAG_ and REMEMBER_CAP_ bits and a "
                                "busy_timeout_ms of 0 to 60000.";

    given_fixture(&f);
    f.env.flags = 0x2U;
    assert_open_fails(&f.env, f.brain, k_message, k_fix);
    f.env.flags = 0U;
    f.env.capabilities = 0x10U;
    assert_open_fails(&f.env, f.brain, k_message, k_fix);
    f.env.capabilities = 0U;
    f.env.busy_timeout_ms = 60001U;
    assert_open_fails(&f.env, f.brain, k_message, k_fix);
    f.env.busy_timeout_ms = 60000U;
    {
        RememberHandle *h = NULL;
        char *error_json = NULL;

        ASSERT_EQ_INT(remember_open(&f.env, f.brain, &h, &error_json), 0);
        ASSERT_EQ_INT(api_handle_env(h)->pub.busy_timeout_ms, 60000);
        remember_close(h);
    }
    fixture_free(&f);
}

TEST(open_path_too_long_fails)
{
    Fixture f;
    static char big[5000];

    given_fixture(&f);
    memset(big, 'a', sizeof(big) - 1U);
    big[0] = '/';
    big[sizeof(big) - 1U] = '\0';
    f.env.data_dir = big;
    assert_open_fails(&f.env, f.brain, "a path in the env is too long.", "Use a shorter path.");
    f.env.data_dir = f.data_dir;
    assert_open_fails(&f.env, big, "a path in the env is too long.", "Use a shorter path.");
    fixture_free(&f);
}

/* A data dir that fits, whose <data_dir>/user.db or <data_dir>/plugins default does not. */
TEST(open_default_paths_that_do_not_fit_fail)
{
    Fixture f;
    static char big[4091];

    given_fixture(&f);
    memset(big, 'a', sizeof(big) - 1U);
    big[0] = '/';
    big[sizeof(big) - 1U] = '\0';
    f.env.data_dir = big;
    assert_open_fails(&f.env, f.brain, "a path in the env is too long.", "Use a shorter path.");
    f.env.user_db_path = "/u/user.db";
    assert_open_fails(&f.env, f.brain, "a path in the env is too long.", "Use a shorter path.");
    fixture_free(&f);
}

TEST(open_copies_env_strings)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *error_json = NULL;
    char brain[512];
    char user_db[] = "/u/user-copy.db";
    char plugins[] = "/p/plugins-copy";
    char runtime[] = "/r/run-copy";
    const EngineEnv *e = NULL;

    given_fixture(&f);
    (void)snprintf(brain, sizeof(brain), "%s", f.brain);
    f.env.user_db_path = user_db;
    f.env.plugins_dir = plugins;
    f.env.runtime_dir = runtime;
    ASSERT_EQ_INT(remember_open(&f.env, brain, &h, &error_json), 0);
    ASSERT_TRUE(error_json == NULL);
    /* The caller frees its env: every byte of it changes. */
    memset(brain, 'X', strlen(brain));
    memset(f.data_dir, 'X', strlen(f.data_dir));
    memset(user_db, 'X', strlen(user_db));
    memset(plugins, 'X', strlen(plugins));
    memset(runtime, 'X', strlen(runtime));
    e = api_handle_env(h);
    ASSERT_STR_PREFIX(e->pub.data_dir, "/tmp/remember-test-");
    ASSERT_STR_CONTAINS(e->pub.data_dir, "/xdg/remember");
    ASSERT_STREQ(e->pub.user_db_path, "/u/user-copy.db");
    ASSERT_STREQ(e->pub.plugins_dir, "/p/plugins-copy");
    ASSERT_STREQ(e->pub.runtime_dir, "/r/run-copy");
    ASSERT_TRUE(e->pub.data_dir != f.data_dir);
    remember_close(h);
    fixture_free(&f);
}

TEST(open_defaults_user_db_and_plugins_dir)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *error_json = NULL;
    char want[512];
    const EngineEnv *e = NULL;

    given_fixture(&f);
    ASSERT_EQ_INT(remember_open(&f.env, f.brain, &h, &error_json), 0);
    e = api_handle_env(h);
    (void)snprintf(want, sizeof(want), "%s/user.db", f.data_dir);
    ASSERT_STREQ(e->pub.user_db_path, want);
    (void)snprintf(want, sizeof(want), "%s/plugins", f.data_dir);
    ASSERT_STREQ(e->pub.plugins_dir, want);
    ASSERT_TRUE(e->pub.runtime_dir == NULL);
    ASSERT_EQ_INT(e->pub.busy_timeout_ms, 2000);
    remember_close(h);
    fixture_free(&f);
}

TEST(call_setting_set_writes_human_updated_by)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *reply = NULL;
    char userdb[512];
    char *row = NULL;

    given_fixture(&f);
    h = given_handle(&f);
    reply = call(h, "{\"format\":\"remember-message\",\"version\":1,\"type\":\"setting.set\","
                    "\"data\":{\"key\":\"remember.search.max_results\",\"value\":\"9\"}}");
    ASSERT_STR_PREFIX(reply,
                      "{\"format\":\"remember-message\",\"version\":1,\"type\":\"setting.set."
                      "result\",\"data\":{\"setting\":{\"key\":\"remember.search.max_results\"");
    ASSERT_STR_CONTAINS(reply, "\"updated_by\":{\"kind\":\"human\",\"id\":null}");
    (void)snprintf(userdb, sizeof(userdb), "%s/user.db", f.data_dir);
    row = harness_sqlite_query_line(userdb, "SELECT updated_by FROM settings;");
    ASSERT_TRUE(row != NULL);
    ASSERT_STREQ(row != NULL ? row : "", "{\"kind\":\"human\",\"id\":null}");
    free(row);
    free(reply);
    remember_close(h);
    fixture_free(&f);
}

TEST(call_setting_get_matches_cli_bytes)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *reply = NULL;
    char *cli = NULL;
    const char *const get[] = {"settings", "get", "remember.search.max_results"};

    given_fixture(&f);
    h = given_handle(&f);
    free(call(h, "{\"format\":\"remember-message\",\"version\":1,\"type\":\"setting.set\",\"data\":"
                 "{\"key\":\"remember.search.max_results\",\"value\":9}}"));
    reply =
        call(h, "{\"format\":\"remember-message\",\"version\":1,\"type\":\"setting.get\",\"data\":"
                "{\"key\":\"remember.search.max_results\"}}");
    cli = cli_json(&f, get, sizeof(get) / sizeof(get[0]));
    ASSERT_STR_CONTAINS(reply, "\"value\":9");
    ASSERT_STREQ(reply, cli);
    free(reply);
    free(cli);
    remember_close(h);
    fixture_free(&f);
}

TEST(call_copies_request_id)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *reply = NULL;

    given_fixture(&f);
    h = given_handle(&f);
    reply = call(h, "{\"format\":\"remember-message\",\"version\":1,\"type\":\"tag.list\","
                    "\"request_id\":\"01a14526-0000-7000-8000-000000000501\",\"data\":{}}");
    ASSERT_STREQ(reply, "{\"format\":\"remember-message\",\"version\":1,\"type\":\"tag.list."
                        "result\",\"request_id\":\"01a14526-0000-7000-8000-000000000501\","
                        "\"data\":{\"count\":0,\"tags\":[]}}\n");
    free(reply);
    /* The CLI has no request_id, and a request without one gets none (JE-2.9). */
    reply = call(h, "{\"format\":\"remember-message\",\"version\":1,\"type\":\"tag.list\"}");
    ASSERT_STREQ(reply, "{\"format\":\"remember-message\",\"version\":1,\"type\":\"tag.list."
                        "result\",\"data\":{\"count\":0,\"tags\":[]}}\n");
    free(reply);
    /* The id is escaped, and a failure carries it too. */
    reply = call(h, "{\"format\":\"remember-message\",\"version\":1,\"type\":\"nope.nope\","
                    "\"request_id\":\"a\\\"b\\n\"}");
    ASSERT_STR_CONTAINS(reply,
                        "\"type\":\"unknown.result\",\"request_id\":\"a\\\"b\\n\",\"error\":");
    free(reply);
    remember_close(h);
    fixture_free(&f);
}

TEST(call_unknown_type_is_unknown_request_type)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *reply = NULL;
    int rc = 0;

    given_fixture(&f);
    h = given_handle(&f);
    reply = api_call_rc(
        h, "{\"format\":\"remember-message\",\"version\":1,\"type\":\"memory.zap\"}", &rc);
    ASSERT_STREQ(reply,
                 "{\"format\":\"remember-message\",\"version\":1,\"type\":\"unknown.result\","
                 "\"error\":{\"code\":\"unknown_request_type\",\"message\":\"remember doesn't "
                 "know the request type \\\"memory.zap\\\".\",\"fix\":\"Check the request type, or "
                 "update remember if the type is newer than this build.\",\"retryable\":false}}\n");
    ASSERT_EQ_INT(rc, 1);
    free(reply);
    remember_close(h);
    fixture_free(&f);
}

TEST(call_unknown_member_warns_unknown_field_and_proceeds)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *reply = NULL;

    given_fixture(&f);
    h = given_handle(&f);
    reply = call(h, "{\"format\":\"remember-message\",\"version\":1,\"type\":\"tag.list\",\"data\":"
                    "{\"colour\":\"red\",\"bin\":[\"live\"],\"size\":3}}");
    ASSERT_STREQ(reply,
                 "{\"format\":\"remember-message\",\"version\":1,\"type\":\"tag.list.result\","
                 "\"data\":{\"count\":0,\"tags\":[]},\"warnings\":[{\"code\":\"unknown_field\","
                 "\"message\":\"the request has a member remember doesn't know: \\\"colour\\\".\","
                 "\"fix\":\"Check the member name, or update remember if the member is newer than "
                 "this build.\",\"detail\":{\"field\":\"colour\"}},{\"code\":\"unknown_field\","
                 "\"message\":\"the request has a member remember doesn't know: \\\"size\\\".\","
                 "\"fix\":\"Check the member name, or update remember if the member is newer than "
                 "this build.\",\"detail\":{\"field\":\"size\"}}]}\n");
    free(reply);
    remember_close(h);
    fixture_free(&f);
}

#define REQ(type, data)                                                                            \
    "{\"format\":\"remember-message\",\"version\":1,\"type\":\"" type "\",\"data\":" data "}"

/* One live, one expired and one deleted memory, each with the word "alpha" and the key live,
   old or gone. */
static void given_three_bins(RememberHandle *h, const Fixture *f)
{
    char *got = NULL;

    free(call(h, REQ("memory.add", "{\"body\":\"alpha live\",\"key\":\"live\"}")));
    free(call(h, REQ("memory.add", "{\"body\":\"alpha old\",\"key\":\"old\"}")));
    free(call(h, REQ("memory.add", "{\"body\":\"alpha gone\",\"key\":\"gone\"}")));
    free(call(h, REQ("memory.delete", "{\"key\":\"gone\"}")));
    got = harness_sqlite_query_line(f->brain, "UPDATE entries SET expires_at = "
                                              "'2020-01-01T00:00:00.000Z' WHERE key = 'old';");
    free(got);
}

TEST(bin_array_spans_live_and_expired_in_one_search)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *reply = NULL;

    given_fixture(&f);
    h = given_handle(&f);
    given_three_bins(h, &f);
    reply = call(h, REQ("memory.search", "{\"query\":\"alpha\",\"bin\":[\"live\",\"expired\"]}"));
    ASSERT_STR_CONTAINS(reply, "\"count\":2,\"total\":2,");
    ASSERT_STR_CONTAINS(reply, "\"key\":\"live\"");
    ASSERT_STR_CONTAINS(reply, "\"key\":\"old\"");
    ASSERT_STR_NOT_CONTAINS(reply, "\"key\":\"gone\"");
    free(reply);
    reply = call(h, REQ("memory.search", "{\"query\":\"alpha\"}"));
    ASSERT_STR_CONTAINS(reply, "\"count\":1,\"total\":1,");
    free(reply);
    remember_close(h);
    fixture_free(&f);
}

TEST(list_takes_several_bins_and_search_takes_several_bins)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *reply = NULL;

    given_fixture(&f);
    h = given_handle(&f);
    given_three_bins(h, &f);
    reply = call(h, REQ("memory.list", "{\"bin\":[\"expired\",\"deleted\"]}"));
    ASSERT_STR_CONTAINS(reply, "\"count\":2,\"total\":2,");
    ASSERT_STR_NOT_CONTAINS(reply, "\"key\":\"live\"");
    free(reply);
    reply = call(h, REQ("memory.list", "{\"bin\":[\"live\",\"expired\",\"deleted\"]}"));
    ASSERT_STR_CONTAINS(reply, "\"count\":3,\"total\":3,");
    free(reply);
    reply = call(h, REQ("memory.search", "{\"query\":\"alpha\",\"bin\":[\"deleted\",\"live\"]}"));
    ASSERT_STR_CONTAINS(reply, "\"count\":2,\"total\":2,");
    ASSERT_STR_CONTAINS(reply, "\"key\":\"gone\"");
    ASSERT_STR_NOT_CONTAINS(reply, "\"key\":\"old\"");
    free(reply);
    /* One bin of any kind is the CLI's own flag: expired and deleted memories are found. */
    reply = call(h, REQ("memory.get", "{\"key\":\"old\",\"bin\":[\"expired\"]}"));
    ASSERT_STR_CONTAINS(reply, "\"body\":\"alpha old\"");
    free(reply);
    reply = call(h, REQ("memory.get", "{\"key\":\"gone\",\"bin\":[\"deleted\"]}"));
    ASSERT_STR_CONTAINS(reply, "\"body\":\"alpha gone\"");
    free(reply);
    /* One bin is the CLI's own flag. */
    reply = call(h, REQ("memory.list", "{\"bin\":[\"deleted\"]}"));
    ASSERT_STR_CONTAINS(reply, "\"count\":1,\"total\":1,");
    ASSERT_STR_CONTAINS(reply, "\"key\":\"gone\"");
    free(reply);
    remember_close(h);
    fixture_free(&f);
}

/* A request whose reply must be this invalid_argument failure. */
static void assert_invalid(RememberHandle *h, const char *request, const char *type,
                           const char *message, const char *fix)
{
    char *reply = call(h, request);
    char want[640];

    (void)snprintf(
        want, sizeof(want),
        "{\"format\":\"remember-message\",\"version\":1,\"type\":\"%s.result\",\"error\":"
        "{\"code\":\"invalid_argument\",\"message\":\"%s\",\"fix\":\"%s\",\"retryable\":"
        "false}}\n",
        type, message, fix);
    ASSERT_STREQ(reply, want);
    free(reply);
}

TEST(get_update_delete_rekey_with_zero_or_two_bins_fail_invalid_argument)
{
    static const char *const k_types[] = {"memory.get", "memory.update", "memory.delete",
                                          "memory.rekey", "tag.list"};
    static const char k_one[] = "the member \\\"bin\\\" must hold exactly one bin.";
    static const char k_not_bin[] = "the member \\\"bin\\\" holds a value that is not a bin.";
    static const char k_fix[] = "Use live, expired or deleted, once each.";
    Fixture f;
    RememberHandle *h = NULL;
    char request[512];
    char *reply = NULL;
    size_t i = 0;

    given_fixture(&f);
    h = given_handle(&f);
    free(call(h, REQ("memory.add", "{\"body\":\"one\",\"key\":\"k\"}")));
    for (i = 0; i < sizeof(k_types) / sizeof(k_types[0]); i++) {
        const char *type = k_types[i];
        const char *const data[] = {
            "{\"key\":\"k\",\"text\":\"x\",\"to_key\":\"j\",\"bin\":[]}",
            "{\"key\":\"k\",\"text\":\"x\",\"to_key\":\"j\",\"bin\":[\"live\","
            "\"expired\"]}",
            "{\"key\":\"k\",\"text\":\"x\",\"to_key\":\"j\",\"bin\":[\"live\","
            "\"live\"]}"};
        size_t d = 0;

        for (d = 0; d < sizeof(data) / sizeof(data[0]); d++) {
            (void)snprintf(
                request, sizeof(request),
                "{\"format\":\"remember-message\",\"version\":1,\"type\":\"%s\",\"data\":%s}", type,
                data[d]);
            assert_invalid(h, request, type, k_one, k_fix);
        }
        (void)snprintf(
            request, sizeof(request),
            "{\"format\":\"remember-message\",\"version\":1,\"type\":\"%s\",\"data\":{\"key\":"
            "\"k\",\"bin\":[\"archived\"]}}",
            type);
        assert_invalid(h, request, type, k_not_bin, k_fix);
        (void)snprintf(
            request, sizeof(request),
            "{\"format\":\"remember-message\",\"version\":1,\"type\":\"%s\",\"data\":{\"key\":"
            "\"k\",\"bin\":[7]}}",
            type);
        assert_invalid(h, request, type, k_not_bin, k_fix);
        (void)snprintf(
            request, sizeof(request),
            "{\"format\":\"remember-message\",\"version\":1,\"type\":\"%s\",\"data\":{\"key\":"
            "\"k\",\"bin\":\"live\"}}",
            type);
        assert_invalid(h, request, type, "the member \\\"bin\\\" must be an array of bins.",
                       "Check the member against the request type's member list.");
    }
    /* list and search take one or more, never none. */
    assert_invalid(h, REQ("memory.list", "{\"bin\":[]}"), "memory.list",
                   "the member \\\"bin\\\" must hold one or more bins.", k_fix);
    assert_invalid(h, REQ("memory.search", "{\"query\":\"one\",\"bin\":[]}"), "memory.search",
                   "the member \\\"bin\\\" must hold one or more bins.", k_fix);
    /* Nothing above wrote: the memory is where it was. */
    reply = call(h, REQ("memory.get", "{\"key\":\"k\"}"));
    ASSERT_STR_CONTAINS(reply, "\"body\":\"one\"");
    ASSERT_STR_CONTAINS(reply, "\"bin\":\"live\"");
    free(reply);
    remember_close(h);
    fixture_free(&f);
}

TEST(purge_has_no_bin_member)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *reply = NULL;

    given_fixture(&f);
    h = given_handle(&f);
    free(call(h, REQ("memory.add", "{\"body\":\"one\",\"key\":\"k\"}")));
    /* A live memory is the wrong bin (exit 3), and the bin member is one no option has. */
    reply = call(h, REQ("memory.purge", "{\"key\":\"k\",\"bin\":[\"deleted\"]}"));
    ASSERT_STR_CONTAINS(reply, "\"error\":{\"code\":\"wrong_bin\"");
    ASSERT_STR_CONTAINS(reply, "\"warnings\":[{\"code\":\"unknown_field\"");
    ASSERT_STR_CONTAINS(reply, "\"detail\":{\"field\":\"bin\"}");
    free(reply);
    free(call(h, REQ("memory.delete", "{\"key\":\"k\"}")));
    reply = call(h, REQ("memory.purge", "{\"key\":\"k\"}"));
    ASSERT_STR_PREFIX(reply,
                      "{\"format\":\"remember-message\",\"version\":1,\"type\":\"memory.purge."
                      "result\",\"data\":{\"action\":\"purged\"");
    free(reply);
    remember_close(h);
    fixture_free(&f);
}

TEST(search_reply_has_archived_hidden_zero_when_there_is_no_archive)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *reply = NULL;
    static const char *const k_bins[] = {"[\"live\"]", "[\"live\",\"expired\",\"deleted\"]",
                                         "[\"deleted\"]"};
    size_t i = 0;
    char request[256];

    given_fixture(&f);
    h = given_handle(&f);
    given_three_bins(h, &f);
    for (i = 0; i < sizeof(k_bins) / sizeof(k_bins[0]); i++) {
        (void)snprintf(request, sizeof(request),
                       "{\"format\":\"remember-message\",\"version\":1,\"type\":\"memory.search\","
                       "\"data\":{\"query\":\"alpha\",\"bin\":%s}}",
                       k_bins[i]);
        reply = call(h, request);
        ASSERT_STR_CONTAINS(reply, ",\"archived_hidden\":0,\"keys\":");
        free(reply);
    }
    reply = call(h, REQ("memory.search", "{\"query\":\"nothing at all\"}"));
    ASSERT_STR_CONTAINS(reply, "\"count\":0,\"total\":0,\"archived_hidden\":0,");
    free(reply);
    remember_close(h);
    fixture_free(&f);
}

TEST(write_with_as_and_actor_records_author)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *reply = NULL;
    char *row = NULL;

    given_fixture(&f);
    h = given_handle(&f);
    reply =
        call(h, REQ("memory.add", "{\"body\":\"by a bot\",\"key\":\"a\",\"as\":\"agent\",\"actor\":"
                                  "\"bot-1\"}"));
    ASSERT_STR_CONTAINS(reply,
                        "\"created_by\":{\"kind\":\"agent\",\"id\":\"bot-1\"},\"updated_by\":"
                        "{\"kind\":\"agent\",\"id\":\"bot-1\"}");
    free(reply);
    free(call(h, REQ("memory.add", "{\"body\":\"other\",\"key\":\"b\"}")));
    /* update, rekey, link and delete each record the author on the memory they change. */
    free(call(h, REQ("memory.update",
                     "{\"key\":\"b\",\"text\":\"other 2\",\"as\":\"tool\",\"actor\":\"t1\"}")));
    row = harness_sqlite_query_line(f.brain, "SELECT updated_by FROM entries WHERE key = 'b';");
    ASSERT_STREQ(row != NULL ? row : "", "{\"kind\":\"tool\",\"id\":\"t1\"}");
    free(row);
    free(call(h, REQ("memory.rekey",
                     "{\"key\":\"b\",\"to_key\":\"c\",\"as\":\"agent\",\"actor\":\"r1\"}")));
    row = harness_sqlite_query_line(f.brain, "SELECT updated_by FROM entries WHERE key = 'c';");
    ASSERT_STREQ(row != NULL ? row : "", "{\"kind\":\"agent\",\"id\":\"r1\"}");
    free(row);
    free(call(h, REQ("memory.link",
                     "{\"from_key\":\"a\",\"to_key\":\"c\",\"as\":\"agent\",\"actor\":\"l1\"}")));
    row = harness_sqlite_query_line(f.brain, "SELECT updated_by FROM entries WHERE key = 'c';");
    ASSERT_STREQ(row != NULL ? row : "", "{\"kind\":\"agent\",\"id\":\"l1\"}");
    free(row);
    free(call(h, REQ("memory.delete", "{\"key\":\"c\",\"as\":\"share\",\"actor\":\"d1\"}")));
    row = harness_sqlite_query_line(f.brain, "SELECT updated_by FROM entries WHERE key = 'c';");
    ASSERT_STREQ(row != NULL ? row : "", "{\"kind\":\"share\",\"id\":\"d1\"}");
    free(row);
    remember_close(h);
    fixture_free(&f);
}

TEST(write_without_them_is_human_no_id)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *reply = NULL;

    given_fixture(&f);
    h = given_handle(&f);
    reply = call(h, REQ("memory.add", "{\"body\":\"by a person\"}"));
    ASSERT_STR_CONTAINS(reply, "\"created_by\":{\"kind\":\"human\",\"id\":null},\"updated_by\":"
                               "{\"kind\":\"human\",\"id\":null}");
    free(reply);
    remember_close(h);
    fixture_free(&f);
}

/* ---- one request per verb, the CLI's own bytes ---------------------------------------------- */

/* Make the CLI of this test read the fixture's data dir. */
static void use_data_dir(const Fixture *f)
{
    if (f->xdg == NULL) {
        return;
    }
    // NOLINTNEXTLINE(concurrency-mt-unsafe) single-threaded test process
    ASSERT_EQ_INT(setenv("XDG_DATA_HOME", f->xdg, 1), 0);
}

/* The CLI, quiet: the fixture's brain gets this command. */
static void run_cli(const Fixture *f, const char *const *args, size_t n)
{
    CmdResult r;

    use_data_dir(f);
    r = run_remember(f->brain, args, n, NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
}

#define CLI(f, ...)                                                                                \
    run_cli((f), (const char *const[]){__VA_ARGS__},                                               \
            sizeof((const char *const[]){__VA_ARGS__}) / sizeof(const char *))

/* Three memories (alpha, beta, gamma) and one link; the same on both sides of a parity run. */
static void given_seeded_brain(const Fixture *f)
{
    CLI(f, "add", "--key", "alpha", "--tag", "t1", "--tag", "t2", "alpha body");
    CLI(f, "add", "--key", "beta", "beta body");
    CLI(f, "add", "--key", "gamma", "gamma body");
    CLI(f, "link", "--from-key", "alpha", "--to-key", "beta");
}

/* text with every `from` replaced by `to` (heap). */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the text, then from -> to
static char *replace_all(const char *text, const char *from, const char *to)
{
    size_t cap = 0;
    char *out = NULL;
    char *w = NULL;
    const char *at = NULL;

    ASSERT_TRUE(text != NULL);
    if (text == NULL) {
        return NULL;
    }
    cap = (strlen(text) * (strlen(to) + 1U)) + 1U;
    out = (char *)malloc(cap);
    ASSERT_TRUE(out != NULL);
    if (out == NULL) {
        return NULL;
    }
    w = out;
    while ((at = strstr(text, from)) != NULL) {
        /* cap holds every replacement: each match consumes at least one input byte. */
        memcpy(w, text, (size_t)(at - text));
        w += at - text;
        memcpy(w, to, strlen(to) + 1U);
        w += strlen(to);
        text = at + strlen(from);
    }
    memcpy(w, text, strlen(text) + 1U);
    return out;
}

static bool is_hex(char c)
{
    if (c >= '0' && c <= '9') {
        return true;
    }
    if (c >= 'a' && c <= 'f') {
        return true;
    }
    return false;
}

/* A UUID (8-4-4-4-12 hex) starts at p. */
static bool uuid_at(const char *p)
{
    static const char k_shape[] = "xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx";
    size_t i = 0;

    for (i = 0; k_shape[i] != '\0'; i++) {
        if (p[i] == '\0' || (k_shape[i] == '-' ? p[i] != '-' : !is_hex(p[i]))) {
            return false;
        }
    }
    return true;
}

/* A canonical timestamp (YYYY-MM-DDTHH:MM:SS.mmmZ) starts at p. */
static bool time_at(const char *p)
{
    static const char k_shape[] = "dddd-dd-ddTdd:dd:dd.dddZ";
    size_t i = 0;

    for (i = 0; k_shape[i] != '\0'; i++) {
        char want = k_shape[i];

        if (p[i] == '\0' || (want == 'd' ? (p[i] < '0' || p[i] > '9') : p[i] != want)) {
            return false;
        }
    }
    return true;
}

/* A reply with each id, timestamp and paging cursor masked, and the fixture's folder named <DIR>:
   two brains that did the same work differ in nothing else. */
static char *normalized(const char *reply, const Fixture *f)
{
    char *dir = dir_of_path(f->brain);
    char *no_dir = replace_all(reply, dir, "<DIR>");
    char *out = no_dir != NULL ? (char *)malloc(strlen(no_dir) + 1U) : NULL;
    const char *r = no_dir;
    char *w = out;

    ASSERT_TRUE(out != NULL);
    if (out == NULL) {
        free(dir);
        free(no_dir);
        return NULL;
    }
    while (*r != '\0') {
        if (strncmp(r, "\"next_cursor\":\"", 15) == 0) {
            const char *end = strchr(r + 15, '"');

            w += snprintf(w, 32, "\"next_cursor\":\"<CURSOR>");
            r = end;
        } else if (uuid_at(r)) {
            w += snprintf(w, 6, "<ID>");
            r += 36;
        } else if (time_at(r)) {
            w += snprintf(w, 6, "<AT>");
            r += 24;
        } else {
            *w++ = *r++;
        }
    }
    *w = '\0';
    free(dir);
    free(no_dir);
    return out;
}

typedef struct {
    const char *type;
    const char *data;       /* the request's data; %D is the fixture's folder */
    const char *const *cli; /* the same call as CLI args after --json; ends with NULL */
} Parity;

#define ARGS(...) ((const char *const[]){__VA_ARGS__, NULL})

static const Parity k_parity[] = {
    {"memory.add",
     "{\"body\":\"-\",\"key\":\"delta\",\"tags\":[\"x\",\"y\"],\"ttl\":\"7d\",\"as\":\"agent\","
     "\"actor\":\"bot\",\"hooks\":false}",
     ARGS("add", "--key", "delta", "--tag", "x", "--tag", "y", "--ttl", "7d", "--as", "agent",
          "--actor", "bot", "--no-hooks", "--", "-")},
    {"memory.add", "{\"body\":\"until\",\"expires\":\"2999-01-01\",\"hooks\":true}",
     ARGS("add", "--expires", "2999-01-01", "--hooks", "until")},
    {"memory.get", "{\"id\":1}", ARGS("get", "1")},
    {"memory.get", "{\"key\":\"alpha\",\"bin\":[\"live\"]}", ARGS("get", "--key", "alpha")},
    {"memory.get", "{\"id\":\"alpha-is-no-id\"}", ARGS("get", "alpha-is-no-id")},
    {"memory.list",
     "{\"tags\":[\"t1\"],\"created_by\":\"human\",\"updated_by\":\"human\",\"key\":\"alpha\","
     "\"sort\":\"created\",\"since\":\"2020-01-01\",\"until\":\"2999-01-01\",\"limit\":5}",
     ARGS("list", "--tag", "t1", "--created-by", "human", "--updated-by", "human", "--key", "alpha",
          "--sort", "created", "--since", "2020-01-01", "--until", "2999-01-01", "--limit", "5")},
    {"memory.list", "{\"limit\":1}", ARGS("list", "--limit", "1")},
    {"memory.search",
     "{\"query\":\"alpha\",\"tags\":[\"t1\"],\"created_by\":\"human\",\"updated_by\":\"human\","
     "\"key\":\"alpha\",\"sort\":\"updated\",\"since\":\"2020-01-01\",\"until\":\"2999-01-01\","
     "\"limit\":5,\"facet_limit\":3}",
     ARGS("search", "--tag", "t1", "--created-by", "human", "--updated-by", "human", "--key",
          "alpha", "--sort", "updated", "--since", "2020-01-01", "--until", "2999-01-01", "--limit",
          "5", "--facet-limit", "3", "--", "alpha")},
    {"memory.search", "{\"query\":\"-minus\"}", ARGS("search", "--", "-minus")},
    {"memory.update",
     "{\"key\":\"beta\",\"text\":\"-\",\"tags\":[\"z\"],\"ttl\":\"1d\",\"as\":\"agent\","
     "\"actor\":\"a\",\"hooks\":true}",
     ARGS("update", "--key", "beta", "--text=-", "--tag", "z", "--ttl", "1d", "--as", "agent",
          "--actor", "a", "--hooks")},
    {"memory.update",
     "{\"id\":1,\"clear_tags\":true,\"expires\":\"2999-01-01\",\"if_version_vector\":\"nope\"}",
     ARGS("update", "1", "--clear-tags", "--expires", "2999-01-01", "--if-version-vector", "nope")},
    {"memory.update", "{\"id\":2,\"clear_expires\":true,\"undelete\":false}",
     ARGS("update", "2", "--clear-expires")},
    {"memory.delete", "{\"key\":\"beta\",\"bin\":[\"live\"],\"as\":\"tool\",\"actor\":\"t\"}",
     ARGS("delete", "--key", "beta", "--as", "tool", "--actor", "t")},
    {"memory.delete", "{\"id\":3,\"hooks\":false}", ARGS("delete", "3", "--no-hooks")},
    {"memory.purge", "{\"key\":\"gamma\",\"hooks\":false}",
     ARGS("purge", "--key", "gamma", "--no-hooks")},
    {"memory.rekey",
     "{\"key\":\"alpha\",\"to_key\":\"omega\",\"as\":\"agent\",\"actor\":\"r\",\"hooks\":false}",
     ARGS("rekey", "--key", "alpha", "--to-key", "omega", "--as", "agent", "--actor", "r",
          "--no-hooks")},
    {"memory.rekey", "{\"id\":2,\"clear_key\":true}", ARGS("rekey", "2", "--clear-key")},
    {"memory.link",
     "{\"from_key\":\"beta\",\"to\":3,\"kind\":\"cites\",\"deleted\":true,\"as\":\"agent\","
     "\"actor\":\"x\"}",
     ARGS("link", "--from-key", "beta", "--to", "3", "--kind", "cites", "--deleted", "--as",
          "agent", "--actor", "x")},
    {"memory.link", "{\"from\":\"2\",\"to_key\":\"gamma\"}",
     ARGS("link", "--from", "2", "--to-key", "gamma")},
    {"memory.unlink", "{\"from_key\":\"alpha\",\"to_key\":\"beta\",\"kind\":\"related\"}",
     ARGS("unlink", "--from-key", "alpha", "--to-key", "beta", "--kind", "related")},
    {"memory.related",
     "{\"key\":\"alpha\",\"kind\":\"related\",\"outgoing\":true,\"deleted\":true}",
     ARGS("related", "--key", "alpha", "--kind", "related", "--outgoing", "--deleted")},
    {"memory.related", "{\"id\":2,\"incoming\":true}", ARGS("related", "2", "--incoming")},
    {"tag.list", "{\"bin\":[\"live\"]}", ARGS("tags")},
    {"tag.list", "{}", ARGS("tags")},
    {"memory.import", "{\"from_json\":\"%D/in.json\",\"hooks\":false}",
     ARGS("import", "--from-json", "%D/in.json", "--no-hooks")},
    {"memory.import", "{\"from_db\":\"%D/test.db\"}", ARGS("import", "--from-db", "%D/test.db")},
    {"memory.export",
     "{\"format\":\"json\",\"out\":\"%D/out.json\",\"include_expired\":true,\"include_trash\":true,"
     "\"exclude_archived\":true,\"force\":true}",
     ARGS("export", "--format", "json", "--out", "%D/out.json", "--include-expired",
          "--include-trash", "--exclude-archived", "--force")},
    {"conflict.list", "{}", ARGS("conflicts")},
    {"conflict.accept", "{\"id\":1,\"keep\":\"incoming\",\"hooks\":false}",
     ARGS("conflict", "accept", "--id", "1", "--keep", "incoming", "--no-hooks")},
    {"setting.get", "{\"key\":\"remember.search.max_results\",\"scope\":\"user\",\"value\":true}",
     ARGS("settings", "get", "remember.search.max_results", "--scope", "user", "--value")},
    {"setting.list",
     "{\"prefix\":\"remember.search\",\"scope\":\"user\",\"changed\":true,\"limit\":2}",
     ARGS("settings", "list", "remember.search", "--scope", "user", "--changed", "--limit", "2")},
    {"setting.list", "{\"namespace\":\"remember.search\",\"cursor\":\"AAAA\"}",
     ARGS("settings", "list", "--namespace", "remember.search", "--cursor", "AAAA")},
    {"setting.explain", "{\"key\":\"remember.search.max_results\"}",
     ARGS("settings", "explain", "remember.search.max_results")},
    {"setting.explain", "{\"all\":true}", ARGS("settings", "explain", "--all")},
    {"setting.history", "{\"key\":\"remember.search.max_results\",\"scope\":\"brain\",\"limit\":3}",
     ARGS("settings", "history", "remember.search.max_results", "--scope", "brain", "--limit",
          "3")},
    {"setting.set",
     "{\"key\":\"remember.search.max_results\",\"value\":7,\"scope\":\"brain\",\"as\":\"agent\","
     "\"actor\":\"a\",\"hooks\":false}",
     ARGS("settings", "set", "remember.search.max_results", "7", "--scope", "brain", "--as",
          "agent", "--actor", "a", "--no-hooks")},
    {"setting.set", "{\"key\":\"remember.search.max_results\",\"clear\":true}",
     ARGS("settings", "set", "remember.search.max_results", "--clear")},
    {"setting.reset", "{\"key\":\"remember.search.max_results\",\"scope\":\"user\"}",
     ARGS("settings", "reset", "remember.search.max_results", "--scope", "user")},
    {"setting.reset",
     "{\"namespace\":\"remember.search\",\"yes\":true,\"scope\":\"user\",\"as\":\"human\"}",
     ARGS("settings", "reset", "--namespace", "remember.search", "--scope", "user", "--yes", "--as",
          "human")},
    {"setting.import", "{\"file\":\"%D/settings.json\",\"dry_run\":true,\"scope\":\"brain\"}",
     ARGS("settings", "import", "%D/settings.json", "--dry-run", "--scope", "brain")},
    {"device.get", "{}", ARGS("device")},
    {"device.new", "{}", ARGS("device", "new")},
    {"repair.search_index", "{}", ARGS("repair", "search-index")},
    {"brain.new_id", "{}", ARGS("brain", "new-id")},
    {"brain.list", "{}", ARGS("brain", "list")},
    {"brain.prune", "{}", ARGS("brain", "prune")},
    {"brain.sweep", "{}", ARGS("brain", "sweep")},
    {"brain.sweep", "{\"all\":true}", ARGS("brain", "sweep", "--all")},
};

/* The files some cases read: this brain's own export and settings document. */
static void given_input_files(const Fixture *f)
{
    char *dir = dir_of_path(f->brain);
    char path[512];
    CmdResult r;

    (void)snprintf(path, sizeof(path), "%s/in.json", dir);
    CLI(f, "export", "--format", "json", "--out", path);
    use_data_dir(f);
    r = run_remember(f->brain, (const char *const[]){"--json", "settings", "export"}, 3, NULL);
    (void)snprintf(path, sizeof(path), "%s/settings.json", dir);
    harness_write_file(path, r.out);
    cmd_result_free(&r);
    free(dir);
}

/* The same call through remember_call on one brain and through the CLI on its twin. */
static void assert_parity(const Parity *p)
{
    Fixture a;
    Fixture b;
    RememberHandle *h = NULL;
    char request[2048];
    char *dir_a = NULL;
    char *dir_b = NULL;
    char *data = NULL;
    char *reply = NULL;
    char *cli = NULL;
    char *want = NULL;
    char *got = NULL;
    const char *full[24];
    size_t n = 0;
    CmdResult r;

    given_fixture(&a);
    given_fixture(&b);
    given_seeded_brain(&a);
    given_seeded_brain(&b);
    given_input_files(&a);
    given_input_files(&b);
    dir_a = dir_of_path(a.brain);
    dir_b = dir_of_path(b.brain);
    data = replace_all(p->data, "%D", dir_a);
    (void)snprintf(request, sizeof(request),
                   "{\"format\":\"remember-message\",\"version\":1,\"type\":\"%s\",\"data\":%s}",
                   p->type, data);
    h = given_handle(&a);
    reply = call(h, request);
    remember_close(h);
    full[n++] = "--json";
    for (; p->cli[n - 1U] != NULL; n++) {
        full[n] = p->cli[n - 1U];
    }
    {
        char *expanded[24];
        size_t i = 0;

        for (i = 0; i + 1U < n; i++) {
            expanded[i] = replace_all(full[i + 1U], "%D", dir_b);
            full[i + 1U] = expanded[i];
        }
        use_data_dir(&b);
        r = run_remember(b.brain, full, n, NULL);
        for (i = 0; i + 1U < n; i++) {
            free(expanded[i]);
        }
    }
    cli = strdup(r.out);
    want = normalized(cli, &b);
    got = normalized(reply, &a);
    ASSERT_STREQ(got, want);
    ASSERT_TRUE(strlen(want) > 0U);
    cmd_result_free(&r);
    free(want);
    free(got);
    free(cli);
    free(reply);
    free(data);
    free(dir_a);
    free(dir_b);
    fixture_free(&a);
    fixture_free(&b);
}

TEST(members_are_cli_long_names_with_underscores)
{
    size_t i = 0;

    for (i = 0; i < sizeof(k_parity) / sizeof(k_parity[0]); i++) {
        assert_parity(&k_parity[i]);
    }
}

TEST(yes_member_only_on_requests_whose_cli_has_yes)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *reply = NULL;
    int rc = 0;

    given_fixture(&f);
    h = given_handle(&f);
    free(call(h, REQ("setting.set", "{\"key\":\"remember.search.max_results\",\"value\":9}")));
    /* The bulk reset asks first: without yes it is exit 5, and nothing changed. */
    reply = api_call_rc(
        h, REQ("setting.reset", "{\"namespace\":\"remember.search\",\"scope\":\"user\"}"), &rc);
    ASSERT_STR_CONTAINS(reply, "\"error\":{\"code\":\"confirmation_required\"");
    ASSERT_EQ_INT(rc, 5);
    free(reply);
    reply = call(h, REQ("setting.get", "{\"key\":\"remember.search.max_results\",\"value\":true}"));
    ASSERT_STR_CONTAINS(reply, "9");
    free(reply);
    reply = api_call_rc(
        h,
        REQ("setting.reset", "{\"namespace\":\"remember.search\",\"scope\":\"user\",\"yes\":true}"),
        &rc);
    ASSERT_STR_PREFIX(reply, "{\"format\":\"remember-message\",\"version\":1,\"type\":\"setting."
                             "reset.result\",\"data\":");
    ASSERT_EQ_INT(rc, 0);
    free(reply);
    /* A request whose CLI verb has no --yes does not take one: it is a member no option has. */
    reply = call(h, REQ("memory.add", "{\"body\":\"x\",\"yes\":true}"));
    ASSERT_STR_PREFIX(
        reply,
        "{\"format\":\"remember-message\",\"version\":1,\"type\":\"memory.add.result\",\"data\":");
    ASSERT_STR_CONTAINS(reply, "\"detail\":{\"field\":\"yes\"}");
    free(reply);
    reply = call(h, REQ("memory.delete", "{\"key\":\"nope\",\"yes\":true}"));
    ASSERT_STR_CONTAINS(reply, "\"detail\":{\"field\":\"yes\"}");
    free(reply);
    remember_close(h);
    fixture_free(&f);
}

/* A confirm callback that counts its calls and answers yes. */
static bool counting_confirm(void *ctx, const char *kind, const char *name, const char *body)
{
    (void)kind;
    (void)name;
    (void)body;
    (*(int *)ctx)++;
    return true;
}

static void write_demo_plugin(const char *folder)
{
    char manifest[640];

    ASSERT_EQ_INT(mkdir(folder, 0700), 0);
    (void)snprintf(manifest, sizeof(manifest), "%s/plugin.json", folder);
    harness_write_file(manifest, "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"demo\","
                                 "\"plugin_version\":\"1.0.0\",\"protocol\":1,\"actions\":[" ACTION(
                                     ALL_TYPES, "") "]}");
}

TEST(plugin_add_trust_plugin_hook_null_confirm_exit_5)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *reply = NULL;
    int rc = 0;
    char folder[512];
    char request[768];

    given_fixture(&f);
    f.env.capabilities = REMEMBER_CAP_PROCESSES;
    harness_install_hooker(ACTION(ALL_TYPES, ""));
    h = given_handle(&f);
    (void)snprintf(folder, sizeof(folder), "%s/demo-plugin", f.data_dir);
    write_demo_plugin(folder);
    (void)snprintf(request, sizeof(request),
                   "{\"format\":\"remember-message\",\"version\":1,\"type\":\"plugin.add\","
                   "\"data\":{\"dir\":\"%s\"}}",
                   folder);
    reply = api_call_rc(h, request, &rc);
    ASSERT_STR_CONTAINS(reply, "\"code\":\"plugin_approval_required\"");
    ASSERT_STR_CONTAINS(reply, "has to be allowed first");
    ASSERT_EQ_INT(rc, 5);
    free(reply);

    reply = api_call_rc(h, REQ("plugin.trust", "{\"name\":\"hooker\"}"), &rc);
    ASSERT_STR_CONTAINS(reply, "\"code\":\"plugin_approval_required\"");
    ASSERT_STR_CONTAINS(reply, "has to be allowed first");
    ASSERT_EQ_INT(rc, 5);
    free(reply);

    (void)snprintf(request, sizeof(request),
                   "{\"format\":\"remember-message\",\"version\":1,\"type\":\"plugin.hook\","
                   "\"data\":{\"name\":\"ping\",\"command\":[\"/bin/echo\"],\"event\":["
                   "\"memory.created\"],\"cwd\":\"%s\"}}",
                   f.data_dir);
    reply = api_call_rc(h, request, &rc);
    ASSERT_STR_CONTAINS(reply, "\"code\":\"hook_approval_required\"");
    ASSERT_STR_CONTAINS(reply, "has to be allowed first");
    ASSERT_EQ_INT(rc, 5);
    free(reply);
    remember_close(h);
    fixture_free(&f);
}

TEST(plugin_rows_with_a_confirm_callback_ask_and_install)
{
    Fixture f;
    RememberHandle *h = NULL;
    int asked = 0;
    char *reply = NULL;
    int rc = 0;
    char *error_json = NULL;
    char folder[512];
    char request[768];

    given_fixture(&f);
    f.env.capabilities = REMEMBER_CAP_PROCESSES;
    f.env.confirm = counting_confirm;
    f.env.callback_ctx = &asked;
    ASSERT_EQ_INT(remember_open(&f.env, f.brain, &h, &error_json), 0);
    (void)mkdir(f.xdg, 0700);
    (void)mkdir(f.data_dir, 0700);
    (void)snprintf(folder, sizeof(folder), "%s/demo-plugin", f.data_dir);
    write_demo_plugin(folder);
    (void)snprintf(request, sizeof(request),
                   "{\"format\":\"remember-message\",\"version\":1,\"type\":\"plugin.add\","
                   "\"data\":{\"dir\":\"%s\"}}",
                   folder);
    reply = api_call_rc(h, request, &rc);
    ASSERT_EQ_INT(rc, 0);
    ASSERT_STR_CONTAINS(reply, "\"type\":\"plugin.add.result\"");
    free(reply);
    ASSERT_EQ_INT(asked, 1);
    remember_close(h);
    fixture_free(&f);
}

TEST(plugin_enable_null_confirm_does_not_ask)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *reply = NULL;
    int rc = 0;

    given_fixture(&f);
    harness_install_hooker(ACTION(ALL_TYPES, ""));
    h = given_handle(&f);
    ASSERT_TRUE(h != NULL);
    reply = api_call_rc(h, REQ("plugin.enable", "{\"name\":\"hooker\",\"scope\":\"brain\"}"), &rc);
    ASSERT_STR_PREFIX(reply,
                      "{\"format\":\"remember-message\",\"version\":1,\"type\":\"plugin.enable."
                      "result\",\"data\":{\"name\":\"hooker\",\"enabled\":true,\"scope\":"
                      "\"brain\"}}");
    ASSERT_EQ_INT(rc, 0);
    free(reply);
    reply = call(h, REQ("setting.get",
                        "{\"key\":\"plugin.hooker.enabled\",\"scope\":\"brain\",\"value\":true}"));
    ASSERT_STR_CONTAINS(reply, "true");
    free(reply);
    remember_close(h);
    fixture_free(&f);
}

static bool say_yes(void *ctx, const char *kind, const char *name, const char *body)
{
    (void)ctx;
    (void)kind;
    (void)name;
    (void)body;
    return true;
}

#define ALT_HOOKER                                                                                 \
    "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"hooker\","                           \
    "\"plugin_version\":\"9.9.9\",\"protocol\":1,\"actions\":[" ACTION(ALL_TYPES, "") "]}"

/* decision:2026-12-20-itay-answers (1): the env's plugins_dir is the folder that loads, so it is
   the folder whose code trust hashes. A trusted hooker in <data>/plugins must not make an
   untrusted hooker in another plugins_dir pass; trusting the code in that dir does. */
TEST(enabling_a_plugin_checks_trust_of_the_env_plugins_dir_not_the_data_dir_default)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *error_json = NULL;
    char *reply = NULL;
    char alt[1024];
    char manifest[1024];
    PluginTrustInstalled installed;
    RememberEnv host;

    given_fixture(&f);
    harness_install_hooker(ACTION(ALL_TYPES, ""));
    (void)snprintf(alt, sizeof(alt), "%s/alt-plugins", f.data_dir);
    (void)snprintf(manifest, sizeof(manifest), "%s/hooker/plugin.json", alt);
    harness_write_file(manifest, ALT_HOOKER);
    f.env.plugins_dir = alt;
    ASSERT_EQ_INT(remember_open(&f.env, f.brain, &h, &error_json), 0);
    reply = call(h, REQ("setting.set",
                        "{\"key\":\"plugin.hooker.enabled\",\"value\":true,\"scope\":\"brain\"}"));
    ASSERT_STR_CONTAINS(reply, "\"code\":\"plugin_untrusted\"");
    free(reply);
    memset(&host, 0, sizeof(host));
    host.confirm = say_yes;
    ASSERT_EQ_INT(
        plugin_trust_load_installed(alt, "hooker", PLUGIN_TRUST_KIND_PLUGIN, NULL, &installed),
        PLUGIN_TRUST_OK);
    ASSERT_EQ_INT(
        plugin_trust_allow(f.data_dir, &host, &installed.subject, "2026-12-20T10:00:00.000Z"),
        PLUGIN_TRUST_OK);
    plugin_trust_installed_free(&installed);
    reply = call(h, REQ("setting.set",
                        "{\"key\":\"plugin.hooker.enabled\",\"value\":true,\"scope\":\"brain\"}"));
    ASSERT_STR_CONTAINS(reply, "\"value\":true");
    free(reply);
    remember_close(h);
    fixture_free(&f);
}

TEST(plugin_enable_needs_a_name)
{
    Fixture f;
    RememberHandle *h = NULL;

    given_fixture(&f);
    h = given_handle(&f);
    {
        char *reply = NULL;
        int rc = 0;

        reply = api_call_rc(h, REQ("plugin.enable", "{}"), &rc);
        ASSERT_STR_CONTAINS(reply, "\"code\":\"usage\"");
        ASSERT_STR_CONTAINS(reply, "the command needs a plugin name");
        ASSERT_EQ_INT(rc, 1);
        free(reply);
    }
    assert_invalid(h, REQ("plugin.enable", "{\"name\":7}"), "plugin.enable",
                   "the member \\\"name\\\" must be a string.",
                   "Check the member against the request type's member list.");
    remember_close(h);
    fixture_free(&f);
}

TEST(plugin_warm_takes_plugin_and_wait_ms_replies_three_lists)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *reply = NULL;

    given_fixture(&f);
    h = given_handle(&f);
    reply = call(h, REQ("plugin.warm", "{}"));
    ASSERT_STREQ(reply, "{\"format\":\"remember-message\",\"version\":1,\"type\":\"plugin.warm."
                        "result\",\"data\":{\"started\":[],\"running\":[],\"skipped\":[]}}\n");
    free(reply);
    reply = call(h, REQ("plugin.warm", "{\"plugin\":\"hybrid\",\"wait_ms\":250,\"extra\":1}"));
    ASSERT_STR_PREFIX(
        reply,
        "{\"format\":\"remember-message\",\"version\":1,\"type\":\"plugin.warm.result\",\"data\":{"
        "\"started\":[],\"running\":[],\"skipped\":[]},\"warnings\":[{\"code\":\"unknown_field\"");
    free(reply);
    assert_invalid(h, REQ("plugin.warm", "{\"wait_ms\":-1}"), "plugin.warm",
                   "the member \\\"wait_ms\\\" must be a whole number of milliseconds.",
                   "Check the member against the request type's member list.");
    assert_invalid(h, REQ("plugin.warm", "{\"wait_ms\":\"soon\"}"), "plugin.warm",
                   "the member \\\"wait_ms\\\" must be a whole number of milliseconds.",
                   "Check the member against the request type's member list.");
    assert_invalid(h, REQ("plugin.warm", "{\"plugin\":[1]}"), "plugin.warm",
                   "the member \\\"plugin\\\" must be a string.",
                   "Check the member against the request type's member list.");
    remember_close(h);
    fixture_free(&f);
}

TEST(archive_unarchive_sync_rows_answer_unknown_request_type)
{
    static const char *const k_types[] = {
        "memory.archive",  "memory.unarchive", "sync.pull", "sync.peers", "daemon.install",
        "plugin.reindex",  "plugin.test",      "dispatch",  "help",       "version",
        "settings.export", "daemon",           "device.set"};
    Fixture f;
    RememberHandle *h = NULL;
    size_t i = 0;
    char request[256];

    given_fixture(&f);
    h = given_handle(&f);
    for (i = 0; i < sizeof(k_types) / sizeof(k_types[0]); i++) {
        char *reply = NULL;
        int rc = 0;
        char want[512];

        (void)snprintf(
            request, sizeof(request),
            "{\"format\":\"remember-message\",\"version\":1,\"type\":\"%s\",\"data\":{}}",
            k_types[i]);
        reply = api_call_rc(h, request, &rc);
        (void)snprintf(
            want, sizeof(want),
            "{\"format\":\"remember-message\",\"version\":1,\"type\":\"unknown.result\",\"error\":"
            "{\"code\":\"unknown_request_type\",\"message\":\"remember doesn't know the request "
            "type "
            "\\\"%s\\\".\",\"fix\":\"Check the request type, or update remember if the type is "
            "newer than this build.\","
            "\"retryable\":false}}\n",
            k_types[i]);
        ASSERT_STREQ(reply, want);
        ASSERT_EQ_INT(rc, 1);
        free(reply);
    }
    remember_close(h);
    fixture_free(&f);
}

TEST(memory_export_writes_file_and_replies_format_path_count)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *reply = NULL;
    char *dir = NULL;
    char path[512];
    char request[600];
    char *doc = NULL;
    size_t len = 0;
    char want[600];

    given_fixture(&f);
    h = given_handle(&f);
    free(call(h, REQ("memory.add", "{\"body\":\"exported body\",\"key\":\"e\"}")));
    dir = dir_of_path(f.brain);
    (void)snprintf(path, sizeof(path), "%s/out.json", dir);
    (void)snprintf(request, sizeof(request),
                   REQ("memory.export", "{\"format\":\"json\",\"out\":\"%s\"}"), path);
    reply = call(h, request);
    (void)snprintf(
        want, sizeof(want),
        "\"data\":{\"action\":\"exported\",\"format\":\"json\",\"path\":\"%s\",\"count\":1,", path);
    ASSERT_STR_CONTAINS(reply, want);
    ASSERT_STR_NOT_CONTAINS(reply, "exported body");
    free(reply);
    doc = harness_read_file(path, &len);
    ASSERT_TRUE(doc != NULL);
    ASSERT_STR_CONTAINS(doc != NULL ? doc : "", "exported body");
    free(doc);
    /* The file is not replaced without force. */
    reply = call(h, request);
    ASSERT_STR_CONTAINS(reply, "\"error\":");
    free(reply);
    free(dir);
    remember_close(h);
    fixture_free(&f);
}

TEST(relative_file_path_request_members_fail_invalid_argument)
{
    static const struct {
        const char *type;
        const char *data;
        const char *message;
    } k_cases[] = {
        {"memory.export", "{\"format\":\"json\",\"out\":\"out.json\"}",
         "\\\"out\\\" must be an absolute path."},
        {"memory.import", "{\"from_json\":\"in.json\"}",
         "\\\"from_json\\\" must be an absolute path."},
        {"memory.import", "{\"from_md\":\"in.md\"}", "\\\"from_md\\\" must be an absolute path."},
        {"memory.import", "{\"from_csv\":\"in.csv\"}",
         "\\\"from_csv\\\" must be an absolute path."},
        {"memory.import", "{\"from_db\":\"other.db\"}",
         "\\\"from_db\\\" must be an absolute path."},
        {"setting.import", "{\"file\":\"settings.json\"}",
         "\\\"file\\\" must be an absolute path."},
        {"plugin.add", "{\"dir\":\"demo-plugin\"}", "\\\"dir\\\" must be an absolute path."},
        {"memory.export", "{\"format\":\"json\",\"out\":\"./out.json\"}",
         "\\\"out\\\" must be an absolute path."},
        {"memory.export", "{\"format\":\"json\",\"out\":\"\"}",
         "\\\"out\\\" must be an absolute path."},
        {"memory.import", "{\"from_json\":\"../x.json\"}",
         "\\\"from_json\\\" must be an absolute path."},
        {"memory.export", "{\"format\":\"json\",\"out\":\".\"}",
         "\\\"out\\\" must be an absolute path."},
        {"setting.import", "{\"file\":\"-\"}", "\\\"file\\\" must be an absolute path."},
    };
    static const char k_fix[] = "Send the full path, starting with /.";
    Fixture f;
    RememberHandle *h = NULL;
    size_t i = 0;

    given_fixture(&f);
    h = given_handle(&f);
    for (i = 0; i < sizeof(k_cases) / sizeof(k_cases[0]); i++) {
        char request[256];

        (void)snprintf(
            request, sizeof(request),
            "{\"format\":\"remember-message\",\"version\":1,\"type\":\"%s\",\"data\":%s}",
            k_cases[i].type, k_cases[i].data);
        assert_invalid(h, request, k_cases[i].type, k_cases[i].message, k_fix);
    }
    remember_close(h);
    fixture_free(&f);
}

TEST(call_malformed_json_is_invalid_argument)
{
    static const char k_fix[] =
        "Send one remember-message of version 1 with a type and a data object.";
    static const struct {
        const char *request;
        const char *message;
    } k_bad[] = {
        {"", "the request is not valid JSON."},
        {"{\"format\":", "the request is not valid JSON."},
        {"{} {}", "the request is not valid JSON."},
        {"[1]", "the request is not a remember-message of version 1."},
        {"{\"version\":1,\"type\":\"tag.list\"}",
         "the request is not a remember-message of version 1."},
        {"{\"format\":\"remember-message\",\"type\":\"tag.list\"}",
         "the request is not a remember-message of version 1."},
        {"{\"format\":\"remember-message\",\"version\":2,\"type\":\"tag.list\"}",
         "the request is not a remember-message of version 1."},
        {"{\"format\":\"other\",\"version\":1,\"type\":\"tag.list\"}",
         "the request is not a remember-message of version 1."},
        {"{\"format\":\"remember-message\",\"version\":1}", "the request has no type."},
        {"{\"format\":\"remember-message\",\"version\":1,\"type\":7}", "the request has no type."},
        {"{\"format\":\"remember-message\",\"version\":1,\"type\":\"tag.list\",\"request_id\":5}",
         "the request's request_id must be a string and its data an object."},
        {"{\"format\":\"remember-message\",\"version\":1,\"type\":\"tag.list\",\"data\":[]}",
         "the request's request_id must be a string and its data an object."},
    };
    Fixture f;
    RememberHandle *h = NULL;
    char *reply = NULL;
    size_t i = 0;
    char want[512];

    given_fixture(&f);
    h = given_handle(&f);
    for (i = 0; i < sizeof(k_bad) / sizeof(k_bad[0]); i++) {
        (void)snprintf(
            want, sizeof(want),
            "{\"format\":\"remember-message\",\"version\":1,\"type\":\"unknown.result\",\"error\":"
            "{\"code\":\"invalid_argument\",\"message\":\"%s\",\"fix\":\"%s\",\"retryable\":false}}"
            "\n",
            k_bad[i].message, k_fix);
        reply = call(h, k_bad[i].request);
        ASSERT_STREQ(reply, want);
        free(reply);
    }
    reply = remember_call(h, NULL);
    ASSERT_STR_CONTAINS(reply, "\"message\":\"the request is not valid JSON.\"");
    free(reply);
    /* A null data member is no data, and the extra members of the message are ignored. */
    reply = call(h, "{\"format\":\"remember-message\",\"version\":1,\"type\":\"tag.list\",\"data\":"
                    "null,\"x\":1}");
    ASSERT_STR_PREFIX(
        reply,
        "{\"format\":\"remember-message\",\"version\":1,\"type\":\"tag.list.result\",\"data\":");
    free(reply);
    remember_close(h);
    fixture_free(&f);
}

TEST(open_no_create_flag_missing_brain_fails_like_cli_and_default_creates)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *error_json = NULL;
    char *cli = NULL;
    char *want = NULL;
    const char *const list[] = {"--no-create", "list"};

    given_fixture(&f);
    f.env.flags = REMEMBER_FLAG_NO_CREATE;
    ASSERT_EQ_INT(remember_open(&f.env, f.brain, &h, &error_json), 1);
    ASSERT_TRUE(h == NULL);
    cli = cli_json(&f, list, 2);
    want = replace_all(cli, "memory.list.result", "brain.open.result");
    ASSERT_STREQ(error_json != NULL ? error_json : "", want);
    ASSERT_STR_CONTAINS(want, "\"code\":\"cannot_open\"");
    ASSERT_TRUE(access(f.brain, F_OK) != 0);
    remember_free(error_json);
    free(want);
    free(cli);
    /* The default creates the brain on the first write, and not before. */
    f.env.flags = 0U;
    ASSERT_EQ_INT(remember_open(&f.env, f.brain, &h, &error_json), 0);
    ASSERT_TRUE(access(f.brain, F_OK) != 0);
    free(call(h, REQ("memory.add", "{\"body\":\"first\"}")));
    ASSERT_EQ_INT(access(f.brain, F_OK), 0);
    remember_close(h);
    /* With the flag and a brain there, the open succeeds and every call keeps the flag: when the
       brain goes away, a call fails like the CLI's --no-create and makes nothing. */
    f.env.flags = REMEMBER_FLAG_NO_CREATE;
    ASSERT_EQ_INT(remember_open(&f.env, f.brain, &h, &error_json), 0);
    ASSERT_TRUE(error_json == NULL);
    ASSERT_EQ_INT(unlink(f.brain), 0);
    {
        char *reply = call(h, REQ("memory.add", "{\"body\":\"nowhere\"}"));

        ASSERT_STR_CONTAINS(reply, "\"error\":{\"code\":\"cannot_open\"");
        free(reply);
    }
    ASSERT_TRUE(access(f.brain, F_OK) != 0);
    remember_close(h);
    fixture_free(&f);
}

/* Seconds a call took. */
static double seconds_of(RememberHandle *h, const char *request, char **reply)
{
    struct timespec t0;
    struct timespec t1;

    ASSERT_EQ_INT(clock_gettime(CLOCK_MONOTONIC, &t0), 0);
    *reply = call(h, request);
    ASSERT_EQ_INT(clock_gettime(CLOCK_MONOTONIC, &t1), 0);
    return (double)(t1.tv_sec - t0.tv_sec) + ((double)(t1.tv_nsec - t0.tv_nsec) / 1e9);
}

TEST(busy_timeout_ms_zero_means_2000)
{
    Fixture f;
    RememberHandle *wait_default = NULL;
    RememberHandle *wait_short = NULL;
    char *error_json = NULL;
    sqlite3 *lock = NULL;
    char *reply = NULL;
    double slow = 0.0;
    double quick = 0.0;

    given_fixture(&f);
    ASSERT_EQ_INT(remember_open(&f.env, f.brain, &wait_default, &error_json), 0);
    free(call(wait_default, REQ("memory.add", "{\"body\":\"one\"}")));
    f.env.busy_timeout_ms = 100U;
    ASSERT_EQ_INT(remember_open(&f.env, f.brain, &wait_short, &error_json), 0);
    ASSERT_EQ_INT(api_handle_env(wait_default)->pub.busy_timeout_ms, 2000);
    ASSERT_EQ_INT(api_handle_env(wait_short)->pub.busy_timeout_ms, 100);
    ASSERT_EQ_INT(sqlite3_open(f.brain, &lock), SQLITE_OK);
    ASSERT_EQ_INT(sqlite3_exec(lock, "BEGIN EXCLUSIVE;", NULL, NULL, NULL), SQLITE_OK);
    quick = seconds_of(wait_short, REQ("memory.add", "{\"body\":\"two\"}"), &reply);
    ASSERT_STR_CONTAINS(reply, "\"error\":{\"code\":\"busy\"");
    ASSERT_STR_CONTAINS(reply, "\"retryable\":true");
    free(reply);
    slow = seconds_of(wait_default, REQ("memory.add", "{\"body\":\"two\"}"), &reply);
    ASSERT_STR_CONTAINS(reply, "\"error\":{\"code\":\"busy\"");
    free(reply);
    ASSERT_TRUE(quick >= 0.09 && quick < 1.0);
    /* the lower bound proves the 2000 ms default; the upper one only guards against a hang, and a
       loaded CI runner can take several seconds over it */
    ASSERT_TRUE(slow >= 1.9 && slow < 10.0);
    ASSERT_EQ_INT(sqlite3_exec(lock, "ROLLBACK;", NULL, NULL, NULL), SQLITE_OK);
    ASSERT_EQ_INT(sqlite3_close(lock), SQLITE_OK);
    remember_close(wait_default);
    remember_close(wait_short);
    fixture_free(&f);
}

TEST(call_has_no_strict_mode_warnings_stay_in_reply)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *reply = NULL;
    int rc = 99;

    given_fixture(&f);
    h = given_handle(&f);
    // NOLINTNEXTLINE(concurrency-mt-unsafe) single-threaded test process
    ASSERT_EQ_INT(setenv("REMEMBER_STRICT", "1", 1), 0);
    reply = api_call_rc(h, REQ("tag.list", "{\"extra\":true}"), &rc);
    ASSERT_STR_CONTAINS(reply, "\"warnings\":[{\"code\":\"unknown_field\"");
    ASSERT_EQ_INT(rc, 0);
    free(reply);
    // NOLINTNEXTLINE(concurrency-mt-unsafe) single-threaded test process
    ASSERT_EQ_INT(unsetenv("REMEMBER_STRICT"), 0);
    remember_close(h);
    fixture_free(&f);
}

/* ---- conflicts ---------------------------------------------------------------------------- */

/* The sidecar id of the fixture's brain (heap); the brain has been written. */
static char *device_of(const Fixture *f)
{
    char *side = harness_sidecar_path(f->brain);
    char *line = harness_read_line(side);

    free(side);
    ASSERT_TRUE(line != NULL);
    return line != NULL ? line : strdup("");
}

/* One conflict (id 1) on key "k": this brain holds "local-body" with the version vector
   local_vv, and a twin brain "incoming-body" with incoming_vv, imported through the request. %D in
   a vector is this brain's device id. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the fixture, then the two vectors
static void given_conflict(const Fixture *f, RememberHandle *h, const char *local_vv,
                           const char *incoming_vv)
{
    char *dir = dir_of_path(f->brain);
    char *dev = NULL;
    char *local = NULL;
    char *incoming = NULL;
    char foreign[512];
    char sql[512];
    char hash[REMEMBER_SHA256_HEX_LEN + 1];
    char *reply = NULL;
    char request[640];

    free(call(h, REQ("memory.add", "{\"body\":\"local-body\",\"key\":\"k\"}")));
    dev = device_of(f);
    local = replace_all(local_vv, "%D", dev);
    incoming = replace_all(incoming_vv, "%D", dev);
    (void)snprintf(foreign, sizeof(foreign), "%s/foreign.db", dir);
    ASSERT_EQ_INT(harness_copy_file(f->brain, foreign), 0);
    (void)snprintf(sql, sizeof(sql), "UPDATE entries SET version_vector='%s' WHERE rowid=1;",
                   local);
    free(harness_sqlite_query_line(f->brain, sql));
    body_hash_hex("incoming-body", strlen("incoming-body"), hash);
    (void)snprintf(sql, sizeof(sql),
                   "UPDATE entries SET version_vector='%s', body='incoming-body', body_hash='%s' "
                   "WHERE rowid=1;",
                   incoming, hash);
    free(harness_sqlite_query_line(foreign, sql));
    harness_make_v5_source(foreign);
    (void)snprintf(request, sizeof(request), REQ("memory.import", "{\"from_db\":\"%s\"}"), foreign);
    reply = call(h, request);
    ASSERT_STR_CONTAINS(reply, "\"conflicts\":{\"count\":1,");
    free(reply);
    free(local);
    free(incoming);
    free(dev);
    free(dir);
}

/* Hand-edit the open conflict (id 1): this device's counter in each stored snapshot. An import
   joins the vectors, so the stored incoming snapshot never has more of this device than the
   local one; a hand-edited brain can. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the fixture, then the two counters
static void forge_counters(const Fixture *f, int in_local, int in_incoming)
{
    char *dev = device_of(f);
    char sql[640];

    (void)snprintf(
        sql, sizeof(sql),
        "UPDATE conflicts SET local_json = json_set(local_json, '$.version_vector', "
        "json('{\"%s\":%d}')), incoming_json = json_set(incoming_json, '$.version_vector', "
        "json('{\"%s\":%d}')) WHERE id = 1;",
        dev, in_local, dev, in_incoming);
    free(harness_sqlite_query_line(f->brain, sql));
    free(dev);
}

TEST(conflict_accept_keep_local_incoming_both)
{
    static const char *const k_keeps[] = {"local", "incoming", "both"};
    static const char *const k_bodies[] = {"local-body", "incoming-body", "local-body"};
    size_t i = 0;

    for (i = 0; i < 3U; i++) {
        Fixture f;
        RememberHandle *h = NULL;
        char request[256];
        char *reply = NULL;

        given_fixture(&f);
        h = given_handle(&f);
        given_conflict(&f, h, "{\"%D\":1}", "{\"bbbbbbbb-bbbb-7bbb-bbbb-bbbbbbbbbbbb\":1}");
        (void)snprintf(
            request, sizeof(request),
            "{\"format\":\"remember-message\",\"version\":1,\"type\":\"conflict.accept\","
            "\"data\":{\"id\":1,\"keep\":\"%s\"}}",
            k_keeps[i]);
        reply = call(h, request);
        ASSERT_STR_PREFIX(
            reply, "{\"format\":\"remember-message\",\"version\":1,\"type\":\"conflict.accept."
                   "result\",\"data\":{\"action\":\"accepted\"");
        ASSERT_STR_CONTAINS(reply, k_bodies[i]);
        free(reply);
        reply = call(h, REQ("conflict.list", "{}"));
        ASSERT_STR_CONTAINS(reply, "\"data\":{\"count\":0,");
        free(reply);
        remember_close(h);
        fixture_free(&f);
    }
}

/* keep local and keep incoming follow who wrote what, not the stored labels: when the stored
   incoming snapshot is the one this device wrote more in, "local" is that one. */
TEST(conflict_accept_local_is_the_version_this_device_wrote_not_the_stored_label)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *reply = NULL;

    given_fixture(&f);
    h = given_handle(&f);
    given_conflict(&f, h, "{\"aaaaaaaa-aaaa-7aaa-aaaa-aaaaaaaaaaaa\":1,\"%D\":1}",
                   "{\"bbbbbbbb-bbbb-7bbb-bbbb-bbbbbbbbbbbb\":1,\"%D\":1}");
    forge_counters(&f, 1, 4);
    reply = call(h, REQ("conflict.accept", "{\"id\":1,\"keep\":\"local\"}"));
    ASSERT_STR_CONTAINS(reply, "incoming-body");
    ASSERT_STR_NOT_CONTAINS(reply, "local-body");
    free(reply);
    remember_close(h);
    fixture_free(&f);
}

TEST(conflict_accept_incoming_is_the_version_this_device_did_not_write)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *reply = NULL;

    given_fixture(&f);
    h = given_handle(&f);
    given_conflict(&f, h, "{\"aaaaaaaa-aaaa-7aaa-aaaa-aaaaaaaaaaaa\":1,\"%D\":1}",
                   "{\"bbbbbbbb-bbbb-7bbb-bbbb-bbbbbbbbbbbb\":1,\"%D\":1}");
    forge_counters(&f, 1, 4);
    reply = call(h, REQ("conflict.accept", "{\"id\":1,\"keep\":\"incoming\"}"));
    ASSERT_STR_CONTAINS(reply, "local-body");
    ASSERT_STR_NOT_CONTAINS(reply, "incoming-body");
    free(reply);
    remember_close(h);
    fixture_free(&f);
}

TEST(keep_local_with_no_local_version_fails_invalid_argument_and_lists_versions)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *reply = NULL;
    char *norm = NULL;

    given_fixture(&f);
    h = given_handle(&f);
    given_conflict(&f, h, "{\"aaaaaaaa-aaaa-7aaa-aaaa-aaaaaaaaaaaa\":1,\"%D\":2}",
                   "{\"bbbbbbbb-bbbb-7bbb-bbbb-bbbbbbbbbbbb\":1,\"%D\":2}");
    reply = call(h, REQ("conflict.accept", "{\"id\":1,\"keep\":\"local\"}"));
    norm = normalized(reply, &f);
    ASSERT_STREQ(
        norm,
        "{\"format\":\"remember-message\",\"version\":1,\"type\":\"conflict.accept.result\","
        "\"error\":{\"code\":\"invalid_argument\",\"message\":\"remember can't tell which version "
        "of "
        "conflict 1 came from this device.\",\"fix\":\"Keep \\\"incoming\\\" or \\\"both\\\" "
        "instead, or "
        "look at the versions in detail and decide.\",\"retryable\":false,\"detail\":{\"versions\":"
        "[{\"id\":\"<ID>\",\"key\":\"k\",\"updated_at\":\"<AT>\",\"updated_by\":{\"kind\":"
        "\"human\","
        "\"id\":null},\"version_vector\":{\"<ID>\":1,\"<ID>\":2,\"<ID>\":1},\"local\":false},"
        "{\"id\":\"<ID>\",\"key\":\"k\",\"updated_at\":\"<AT>\",\"updated_by\":{\"kind\":"
        "\"import\",\"id\":null},\"version_vector\":{\"<ID>\":1,\"<ID>\":2},\"local\":false}]}}}"
        "\n");
    free(norm);
    free(reply);
    /* keep incoming with no single local version keeps the stored incoming snapshot, as the CLI. */
    reply = call(h, REQ("conflict.accept", "{\"id\":1,\"keep\":\"incoming\"}"));
    ASSERT_STR_CONTAINS(reply, "incoming-body");
    free(reply);
    remember_close(h);
    fixture_free(&f);
}

TEST(keep_both_after_a_failed_keep_local_still_resolves_the_conflict)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *reply = NULL;

    given_fixture(&f);
    h = given_handle(&f);
    given_conflict(&f, h, "{\"aaaaaaaa-aaaa-7aaa-aaaa-aaaaaaaaaaaa\":1,\"%D\":2}",
                   "{\"bbbbbbbb-bbbb-7bbb-bbbb-bbbbbbbbbbbb\":1,\"%D\":2}");
    reply = call(h, REQ("conflict.accept", "{\"id\":1,\"keep\":\"local\"}"));
    ASSERT_STR_CONTAINS(reply, "\"code\":\"invalid_argument\"");
    free(reply);
    /* Nothing changed: the conflict is still open, and both words still work. */
    reply = call(h, REQ("conflict.list", "{}"));
    ASSERT_STR_CONTAINS(reply, "\"data\":{\"count\":1,");
    free(reply);
    reply = call(h, REQ("conflict.accept", "{\"id\":1,\"keep\":\"both\"}"));
    ASSERT_STR_CONTAINS(reply, "\"action\":\"accepted\"");
    free(reply);
    remember_close(h);
    fixture_free(&f);
}

/* Three hand-built versions, two of them from this device: the failure lists all three. A
   conflict of the v6 schema holds two versions, so this is the one place a count above one is
   reachable until plan 45 stores more. */
TEST(keep_local_with_two_local_versions_fails_invalid_argument_and_lists_versions)
{
    static char id_a[] = "id-a";
    static char id_b[] = "id-b";
    static char id_c[] = "id-c";
    static char vv_five[] = "{\"01a209bc-3b12-7ef3-930b-762605d88746\":5}";
    static char vv_three[] = "{\"01a209bc-3b12-7ef3-930b-762605d88746\":3}";
    static char at[] = "2026-11-23T08:00:00.000Z";
    static char by[] = "{\"kind\":\"human\",\"id\":null}";
    StoreConflictVersion items[3] = {
        {.id = id_a,
         .key = id_a,
         .updated_at = at,
         .updated_by = by,
         .version_vector = vv_five,
         .local = true},
        {.id = id_b,
         .key = id_b,
         .updated_at = at,
         .updated_by = by,
         .version_vector = vv_five,
         .local = true},
        {.id = id_c,
         .key = NULL,
         .updated_at = at,
         .updated_by = by,
         .version_vector = vv_three,
         .local = false},
    };
    StoreConflictVersions v = {.items = items, .count = 3U, .local = 2U};
    char plain[512] = "";
    char json[2048] = "";
    FILE *capture = fmemopen(plain, sizeof(plain), "w");

    ASSERT_TRUE(capture != NULL);
    if (capture == NULL) {
        return;
    }
    app_set_streams((AppStreams){.out = NULL, .err = capture});
    ASSERT_EQ_INT(cmd_conflict_report_unclear(7, &v), 1);
    app_set_streams((AppStreams){.out = NULL, .err = NULL});
    ASSERT_EQ_INT(fclose(capture), 0);
    ASSERT_STREQ(plain,
                 "remember: remember can't tell which version of conflict 7 came from this device. "
                 "Keep \"incoming\" or \"both\" instead, or look at the versions in detail and "
                 "decide.\n");
    /* The same failure in a reply: every version is in detail.versions, with its own local flag. */
    ASSERT_EQ_INT(diag_json_begin("conflict"), 0);
    ASSERT_EQ_INT(cmd_conflict_report_unclear(7, &v), 1);
    capture = fmemopen(json, sizeof(json), "w");
    ASSERT_TRUE(capture != NULL);
    if (capture != NULL) {
        ASSERT_EQ_INT(diag_json_write_error(capture), 0);
        ASSERT_EQ_INT(fclose(capture), 0);
    }
    diag_json_end();
    ASSERT_STREQ(
        json,
        "\"error\":{\"code\":\"invalid_argument\",\"message\":\"remember can't tell "
        "which version of conflict 7 came from this device.\",\"fix\":\"Keep "
        "\\\"incoming\\\" or \\\"both\\\" instead, or look at the versions in detail "
        "and decide.\",\"retryable\":false,\"detail\":{\"versions\":[{\"id\":\"id-a\","
        "\"key\":\"id-a\",\"updated_at\":\"2026-11-23T08:00:00.000Z\",\"updated_by\":"
        "{\"kind\":\"human\",\"id\":null},\"version_vector\":{\"01a209bc-3b12-7ef3-930b-"
        "762605d88746\":5},\"local\":true},"
        "{\"id\":\"id-b\",\"key\":\"id-b\",\"updated_at\":\"2026-11-23T08:00:00.000Z\","
        "\"updated_by\":{\"kind\":\"human\",\"id\":null},\"version_vector\":{\"01a209bc-3b12-7ef3-"
        "930b-762605d88746\":5},"
        "\"local\":true},{\"id\":\"id-c\",\"key\":null,\"updated_at\":"
        "\"2026-11-23T08:00:00.000Z\",\"updated_by\":{\"kind\":\"human\",\"id\":null},"
        "\"version_vector\":{\"01a209bc-3b12-7ef3-930b-762605d88746\":3},\"local\":false}]}}");
}

/* ---- progress and cancel -------------------------------------------------------------------- */

typedef struct {
    int calls;
    int cancel_at; /* the call that answers non-zero, from 1; 0: never */
    uint64_t last_done;
    uint64_t last_total;
    char last_phase[16];
} ProgressLog;

static int progress_log(void *ctx, const char *phase, uint64_t done, uint64_t total)
{
    ProgressLog *log = (ProgressLog *)ctx;

    log->calls++;
    log->last_done = done;
    log->last_total = total;
    (void)snprintf(log->last_phase, sizeof(log->last_phase), "%s", phase);
    return log->cancel_at != 0 && log->calls >= log->cancel_at ? 1 : 0;
}

/* Starts the count again; the call cancel_at answers non-zero (0: none). */
static void restart_log(ProgressLog *log, int cancel_at)
{
    log->calls = 0;
    log->cancel_at = cancel_at;
}

TEST(call_progress_cancel_rolls_back)
{
    Fixture f;
    RememberHandle *h = NULL;
    ProgressLog log = {.calls = 0, .cancel_at = 1};
    char *error_json = NULL;
    char *reply = NULL;
    char *count = NULL;
    int rc = 0;

    given_fixture(&f);
    f.env.progress = progress_log;
    f.env.callback_ctx = &log;
    ASSERT_EQ_INT(remember_open(&f.env, f.brain, &h, &error_json), 0);
    /* A write whose commit the host cancels: the reply says so, and the brain holds nothing. */
    reply = api_call_rc(h, REQ("memory.add", "{\"body\":\"never kept\",\"key\":\"k\"}"), &rc);
    ASSERT_STREQ(
        reply,
        "{\"format\":\"remember-message\",\"version\":1,\"type\":\"memory.add.result\",\"error\":"
        "{\"code\":\"cancelled\",\"message\":\"the call was cancelled before it finished.\","
        "\"fix\":\"Call again if you still want it to run.\",\"retryable\":false}}\n");
    ASSERT_EQ_INT(rc, 1);
    free(reply);
    ASSERT_STREQ(log.last_phase, "commit");
    ASSERT_EQ_INT(log.last_done, 1);
    ASSERT_EQ_INT(log.last_total, 0);
    count = harness_sqlite_query_line(f.brain, "SELECT count(*) FROM entries;");
    ASSERT_STREQ(count != NULL ? count : "", "0");
    free(count);
    /* The next call is a new call: the host lets it commit. */
    log.cancel_at = 0;
    reply = call(h, REQ("memory.add", "{\"body\":\"kept\",\"key\":\"k\"}"));
    ASSERT_STR_PREFIX(
        reply,
        "{\"format\":\"remember-message\",\"version\":1,\"type\":\"memory.add.result\",\"data\":");
    free(reply);
    count = harness_sqlite_query_line(f.brain, "SELECT count(*) FROM entries;");
    ASSERT_STREQ(count != NULL ? count : "", "1");
    free(count);
    ASSERT_TRUE(log.calls > 1);
    remember_close(h);
    fixture_free(&f);
}

TEST(call_progress_cancel_rolls_back_a_settings_write_in_user_db)
{
    Fixture f;
    RememberHandle *h = NULL;
    ProgressLog log = {.calls = 0, .cancel_at = 1};
    char *error_json = NULL;
    char *reply = NULL;

    given_fixture(&f);
    f.env.progress = progress_log;
    f.env.callback_ctx = &log;
    ASSERT_EQ_INT(remember_open(&f.env, f.brain, &h, &error_json), 0);
    reply = call(h, REQ("setting.set", "{\"key\":\"remember.search.max_results\",\"value\":9}"));
    ASSERT_STR_CONTAINS(reply, "\"error\":{\"code\":\"cancelled\"");
    free(reply);
    log.cancel_at = 0;
    reply = call(h, REQ("setting.get", "{\"key\":\"remember.search.max_results\",\"value\":true}"));
    ASSERT_STR_CONTAINS(reply, "\"value\":20");
    free(reply);
    remember_close(h);
    fixture_free(&f);
}

/* A user setting's reset opens user.db like its set, so the host can cancel it too (record 4988).
 */
TEST(call_progress_cancel_rolls_back_a_user_setting_reset)
{
    Fixture f;
    RememberHandle *h = NULL;
    ProgressLog log = {.calls = 0, .cancel_at = 0};
    char *error_json = NULL;
    char *reply = NULL;

    given_fixture(&f);
    f.env.progress = progress_log;
    f.env.callback_ctx = &log;
    ASSERT_EQ_INT(remember_open(&f.env, f.brain, &h, &error_json), 0);
    free(call(h, REQ("setting.set", "{\"key\":\"remember.search.max_results\",\"value\":9}")));
    restart_log(&log, 1);
    reply = call(h, REQ("setting.reset", "{\"key\":\"remember.search.max_results\"}"));
    ASSERT_STR_CONTAINS(reply, "\"error\":{\"code\":\"cancelled\"");
    free(reply);
    ASSERT_EQ_INT(log.calls, 1);
    restart_log(&log, 0);
    reply = call(h, REQ("setting.get", "{\"key\":\"remember.search.max_results\",\"value\":true}"));
    ASSERT_STR_CONTAINS(reply, "\"value\":9");
    free(reply);
    restart_log(&log, 0);
    free(call(h, REQ("setting.reset", "{\"key\":\"remember.search.max_results\"}")));
    ASSERT_EQ_INT(log.calls, 1);
    reply = call(h, REQ("setting.get", "{\"key\":\"remember.search.max_results\",\"value\":true}"));
    ASSERT_STR_CONTAINS(reply, "\"value\":20");
    free(reply);
    remember_close(h);
    fixture_free(&f);
}

/* One memory that is due and not marked expired yet. */
static void given_due_memory(const Fixture *f, const char *brain)
{
    RememberHandle *h = NULL;
    char *error_json = NULL;

    ASSERT_EQ_INT(remember_open(&f->env, brain, &h, &error_json), 0);
    free(call(h, REQ("memory.add", "{\"body\":\"due\",\"expires\":\"2999-01-01\"}")));
    remember_close(h);
    free(harness_sqlite_query_line(brain, "UPDATE entries SET expires_at = '2020-01-01T00:00:00Z' "
                                          "RETURNING local_id;"));
}

static void assert_marked(const char *brain, const char *want)
{
    char *n = harness_sqlite_query_line(
        brain, "SELECT count(*) FROM entries WHERE expired_at IS NOT NULL;");

    ASSERT_STREQ(n != NULL ? n : "", want);
    free(n);
}

/* brain.sweep with all asks before each brain's commit; a cancel at the first stops there
   (record 4990). */
TEST(call_progress_cancel_stops_a_sweep_of_all_brains)
{
    Fixture f;
    ProgressLog log = {.calls = 0, .cancel_at = 0};
    RememberHandle *h = NULL;
    char *error_json = NULL;
    char *dir = NULL;
    char *reply = NULL;
    char host[512];
    char second[512];
    char last[512];
    char last_id[600];

    given_fixture(&f);
    dir = dir_of_path(f.brain);
    (void)snprintf(last, sizeof(last), "%s/last.db", dir);
    (void)snprintf(last_id, sizeof(last_id), "%s.d/device_id", last);
    (void)snprintf(host, sizeof(host), "%s/host.db", dir);
    (void)snprintf(second, sizeof(second), "%s/second.db", dir);
    given_due_memory(&f, f.brain);
    given_due_memory(&f, second);
    given_due_memory(&f, last);
    f.env.progress = progress_log;
    f.env.callback_ctx = &log;
    ASSERT_EQ_INT(remember_open(&f.env, host, &h, &error_json), 0);
    restart_log(&log, 1);
    reply = call(h, REQ("brain.sweep", "{\"all\":true}"));
    ASSERT_STR_CONTAINS(reply, "\"error\":{\"code\":\"cancelled\"");
    ASSERT_STR_NOT_CONTAINS(reply, "second.db");
    free(reply);
    ASSERT_EQ_INT(log.calls, 1);
    assert_marked(f.brain, "0");
    assert_marked(second, "0");
    restart_log(&log, 2);
    /* An open writes a missing id file, so this file shows whether the last brain was opened. */
    ASSERT_EQ_INT(unlink(last_id), 0);
    reply = call(h, REQ("brain.sweep", "{\"all\":true}"));
    ASSERT_STR_CONTAINS(reply, "\"error\":{\"code\":\"cancelled\"");
    free(reply);
    ASSERT_TRUE(access(last_id, F_OK) != 0);
    assert_marked(f.brain, "1");
    assert_marked(second, "0");
    restart_log(&log, 0);
    reply = call(h, REQ("brain.sweep", "{\"all\":true}"));
    ASSERT_STR_CONTAINS(reply, "\"expired\":2");
    free(reply);
    assert_marked(second, "1");
    free(dir);
    remember_close(h);
    fixture_free(&f);
}

/* An enabled plugin arms temp triggers on every open: those write nothing to the brain, so the
   host isn't asked for them. */
TEST(call_progress_is_asked_once_for_a_write_with_a_plugin_enabled)
{
    Fixture f;
    ProgressLog log = {.calls = 0, .cancel_at = 0};
    RememberHandle *h = NULL;
    char *error_json = NULL;
    char *count = NULL;

    given_fixture(&f);
    f.env.capabilities = REMEMBER_CAP_PROCESSES;
    f.env.progress = progress_log;
    f.env.callback_ctx = &log;
    harness_install_hooker(ACTION(ALL_TYPES, ""));
    ASSERT_EQ_INT(remember_open(&f.env, f.brain, &h, &error_json), 0);
    free(call(h, REQ("setting.set",
                     "{\"key\":\"plugin.hooker.enabled\",\"value\":true,\"scope\":\"brain\"}")));
    restart_log(&log, 0);
    free(call(h, REQ("memory.add", "{\"body\":\"one\"}")));
    ASSERT_EQ_INT(log.calls, 1);
    count = harness_sqlite_query_line(f.brain, "SELECT count(*) FROM outbox;");
    ASSERT_STREQ(count != NULL ? count : "", "1");
    free(count);
    restart_log(&log, 0);
    free(call(h, REQ("memory.list", "{}")));
    ASSERT_EQ_INT(log.calls, 0);
    remember_close(h);
    fixture_free(&f);
}

/* The dispatcher saves what became of a waiting event after the call's own commit. The host isn't
   asked for that write, so a cancel can't turn a saved memory into a "cancelled" reply. */
TEST(call_progress_is_not_asked_for_the_dispatchers_own_rows)
{
    Fixture f;
    ProgressLog log = {.calls = 0, .cancel_at = 0};
    RememberHandle *h = NULL;
    char *error_json = NULL;
    char *manifest = NULL;
    char *failed = NULL;
    char *reply = NULL;

    given_fixture(&f);
    manifest = harness_hooker_manifest_path();
    f.env.capabilities = REMEMBER_CAP_PROCESSES;
    f.env.progress = progress_log;
    f.env.callback_ctx = &log;
    harness_install_hooker(ACTION(ALL_TYPES, ""));
    ASSERT_EQ_INT(remember_open(&f.env, f.brain, &h, &error_json), 0);
    free(call(h, REQ("setting.set",
                     "{\"key\":\"plugin.hooker.enabled\",\"value\":true,\"scope\":\"brain\"}")));
    free(call(h, REQ("memory.add", "{\"body\":\"one\"}")));
    /* The code changed after it was trusted, so the waiting event fails before its start. */
    harness_write_file(manifest, ALT_HOOKER);
    restart_log(&log, 1);
    reply = call(h, REQ("memory.list", "{}"));
    ASSERT_STR_CONTAINS(reply, "\"body\":\"one\"");
    free(reply);
    ASSERT_EQ_INT(log.calls, 0);
    failed = harness_sqlite_query_line(
        f.brain, "SELECT count(*) FROM outbox WHERE recipients LIKE '%failed%';");
    ASSERT_STREQ(failed != NULL ? failed : "", "1");
    free(failed);
    free(manifest);
    remember_close(h);
    fixture_free(&f);
}

/* The device id is a file: a cancelled device.new leaves the old one. */
TEST(call_progress_cancel_keeps_the_device_id)
{
    Fixture f;
    ProgressLog log = {.calls = 0, .cancel_at = 0};
    RememberHandle *h = NULL;
    char *error_json = NULL;
    char *before = NULL;
    char *after = NULL;
    char *reply = NULL;

    given_fixture(&f);
    f.env.progress = progress_log;
    f.env.callback_ctx = &log;
    ASSERT_EQ_INT(remember_open(&f.env, f.brain, &h, &error_json), 0);
    before = call(h, REQ("device.get", "{}"));
    restart_log(&log, 1);
    reply = call(h, REQ("device.new", "{}"));
    ASSERT_STR_CONTAINS(reply, "\"error\":{\"code\":\"cancelled\"");
    free(reply);
    restart_log(&log, 0);
    after = call(h, REQ("device.get", "{}"));
    ASSERT_STREQ(after, before);
    free(after);
    restart_log(&log, 0);
    reply = call(h, REQ("device.new", "{}"));
    ASSERT_STR_CONTAINS(reply, "\"data\":");
    free(reply);
    ASSERT_EQ_INT(log.calls, 1);
    after = call(h, REQ("device.get", "{}"));
    ASSERT_TRUE(strcmp(after, before) != 0);
    free(after);
    /* Progress is asked again after device.new: here for the sweep that follows a command. */
    free(call(h, REQ("memory.add", "{\"body\":\"due\"}")));
    free(harness_sqlite_query_line(
        f.brain, "UPDATE entries SET expires_at = '2020-01-01T00:00:00.000Z' RETURNING local_id;"));
    restart_log(&log, 2);
    free(call(h, REQ("device.new", "{}")));
    ASSERT_EQ_INT(log.calls, 2);
    assert_marked(f.brain, "0");
    free(before);
    remember_close(h);
    fixture_free(&f);
}

/* plugin.log with follow would never answer, so a call refuses it (record 5016). */
TEST(plugin_log_refuses_follow)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *reply = NULL;

    given_fixture(&f);
    h = given_handle(&f);
    harness_install_hooker(ACTION(ALL_TYPES, ""));
    reply = call(h, REQ("plugin.log", "{\"name\":\"hooker\",\"follow\":true}"));
    ASSERT_STR_CONTAINS(reply, "\"code\":\"invalid_argument\"");
    ASSERT_STR_CONTAINS(reply, "the member \\\"follow\\\" must be false.");
    free(reply);
    reply = call(h, REQ("plugin.log", "{\"name\":\"hooker\",\"follow\":\"no\"}"));
    ASSERT_STR_CONTAINS(reply, "the member \\\"follow\\\" must be false.");
    free(reply);
    reply = call(h, REQ("plugin.log", "{\"name\":\"hooker\",\"follow\":false}"));
    ASSERT_STREQ(reply, "{\"format\":\"remember-message\",\"version\":1,\"type\":"
                        "\"plugin.log.result\",\"data\":{\"entries\":[]}}\n");
    free(reply);
    remember_close(h);
    fixture_free(&f);
}

/* The spec says a call that changes nothing may still be asked: a settings import whose file holds
   what the brain already has commits an empty transaction (review of #105). */
TEST(call_progress_is_asked_for_a_settings_import_that_changes_nothing)
{
    Fixture f;
    ProgressLog log = {.cancel_at = 0};
    RememberHandle *h = NULL;
    char *dir = NULL;
    char *reply = NULL;
    char request[768];

    given_fixture(&f);
    given_seeded_brain(&f);
    CLI(&f, "settings", "set", "remember.search.max_results", "7", "--scope", "brain");
    given_input_files(&f);
    f.env.progress = progress_log;
    f.env.callback_ctx = &log;
    h = given_handle(&f);
    dir = dir_of_path(f.brain);
    (void)snprintf(request, sizeof(request),
                   "{\"format\":\"remember-message\",\"version\":1,\"type\":\"setting.import\","
                   "\"data\":{\"file\":\"%s/settings.json\",\"scope\":\"brain\"}}",
                   dir);
    reply = call(h, request);
    ASSERT_STR_CONTAINS(reply, "\"written\":0");
    ASSERT_STR_CONTAINS(reply, "\"unchanged\":1");
    ASSERT_TRUE(log.calls >= 1);
    free(reply);
    free(dir);
    remember_close(h);
    fixture_free(&f);
}

/* The spec says a copy of another listed brain gets a new brain id when it is opened, and that the
   host's progress is asked for it (review of #105). */
TEST(call_progress_is_asked_for_the_new_id_of_a_copied_brain)
{
    Fixture f;
    ProgressLog log = {.cancel_at = 0};
    RememberHandle *h = NULL;
    char *dir = NULL;
    char *error_json = NULL;
    char *reply = NULL;
    char copy[512];

    given_fixture(&f);
    h = given_handle(&f);
    free(call(h, REQ("memory.add", "{\"body\":\"x\",\"key\":\"k\"}")));
    remember_close(h);
    dir = dir_of_path(f.brain);
    (void)snprintf(copy, sizeof(copy), "%s/copy.db", dir);
    ASSERT_EQ_INT(harness_copy_file(f.brain, copy), 0);
    f.env.progress = progress_log;
    f.env.callback_ctx = &log;
    ASSERT_EQ_INT(remember_open(&f.env, copy, &h, &error_json), 0);
    remember_free(error_json);
    reply = call(h, REQ("memory.list", "{}"));
    ASSERT_TRUE(log.calls >= 1);
    free(reply);
    free(dir);
    remember_close(h);
    fixture_free(&f);
}

/* S6 A: brains.json is a file write, not a commit: progress is not asked for it, so it cannot
   cancel brain.prune, and the brains.json note beside an add asks nothing. */
TEST(call_progress_is_not_asked_for_brains_json_writes)
{
    Fixture f;
    RememberHandle *h = NULL;
    ProgressLog log = {.calls = 0, .cancel_at = 0};
    char *error_json = NULL;
    char *reply = NULL;

    given_fixture(&f);
    f.env.progress = progress_log;
    f.env.callback_ctx = &log;
    ASSERT_EQ_INT(remember_open(&f.env, f.brain, &h, &error_json), 0);
    reply = call(h, REQ("memory.add", "{\"body\":\"one\"}"));
    free(reply);
    ASSERT_EQ_INT(log.calls, 1); /* the brains.json note beside the add asked nothing */
    reply = call(h, REQ("brain.list", "{}"));
    ASSERT_STR_CONTAINS(reply, f.brain);
    free(reply);
    ASSERT_EQ_INT(unlink(f.brain), 0);
    log.cancel_at = 1;
    reply = call(h, REQ("brain.prune", "{}"));
    ASSERT_TRUE(strstr(reply, "cancelled") == NULL);
    free(reply);
    ASSERT_EQ_INT(log.calls, 1);
    reply = call(h, REQ("brain.list", "{}"));
    ASSERT_TRUE(strstr(reply, f.brain) == NULL);
    free(reply);
    remember_close(h);
    fixture_free(&f);
}

/* S6 A: a cancel rolls back only the transaction it refused; commits already made stay. */
TEST(call_progress_cancel_keeps_the_commits_made_before_it)
{
    Fixture f;
    RememberHandle *h = NULL;
    ProgressLog log = {.calls = 0, .cancel_at = 0};
    char *error_json = NULL;
    char *reply = NULL;

    given_fixture(&f);
    f.env.progress = progress_log;
    f.env.callback_ctx = &log;
    ASSERT_EQ_INT(remember_open(&f.env, f.brain, &h, &error_json), 0);
    reply = call(h, REQ("setting.set", "{\"key\":\"remember.search.max_results\",\"value\":7,"
                                       "\"scope\":\"brain\"}"));
    free(reply);
    reply = call(h, REQ("setting.set", "{\"key\":\"remember.search.candidate_pool\",\"value\":500,"
                                       "\"scope\":\"brain\"}"));
    free(reply);
    log.calls = 0;
    log.cancel_at = 2;
    reply = call(h, REQ("setting.reset", "{\"all\":true,\"scope\":\"brain\",\"yes\":true}"));
    ASSERT_STR_CONTAINS(reply, "\"code\":\"cancelled\"");
    free(reply);
    ASSERT_EQ_INT(log.calls, 2);
    reply = call(h, REQ("setting.list", "{\"scope\":\"brain\",\"changed\":true}"));
    ASSERT_STR_CONTAINS(reply, "\"count\":1,");
    ASSERT_STR_CONTAINS(reply, "\"changed\":true");
    free(reply);
    remember_close(h);
    fixture_free(&f);
}

/* ---- threads --------------------------------------------------------------------------------- */

/* A call that waits inside its commit check until the test lets it go, so the test knows the
   call is running. */
typedef struct {
    atomic_int entered;
    atomic_int release;
} Gate;

static int progress_wait_on_gate(void *ctx, const char *phase, uint64_t done, uint64_t total)
{
    Gate *gate = (Gate *)ctx;
    struct timespec nap = {.tv_sec = 0, .tv_nsec = 1000000L};
    int spins = 0;

    (void)phase;
    (void)done;
    (void)total;
    atomic_store(&gate->entered, 1);
    while (atomic_load(&gate->release) == 0 && spins++ < 10000) {
        (void)nanosleep(&nap, NULL);
    }
    return 0;
}

typedef struct {
    RememberHandle *h;
    const char *request;
    char *reply;
} CallJob;

static void *call_in_thread(void *arg)
{
    CallJob *job = (CallJob *)arg;

    job->reply = remember_call(job->h, job->request);
    return NULL;
}

TEST(call_same_handle_two_threads_handle_busy)
{
    Fixture f;
    RememberHandle *h = NULL;
    Gate gate;
    char *error_json = NULL;
    CallJob job;
    pthread_t thread = 0;
    char *reply = NULL;
    int rc = 0;
    struct timespec nap = {.tv_sec = 0, .tv_nsec = 1000000L};
    int spins = 0;

    atomic_init(&gate.entered, 0);
    atomic_init(&gate.release, 0);
    given_fixture(&f);
    f.env.progress = progress_wait_on_gate;
    f.env.callback_ctx = &gate;
    ASSERT_EQ_INT(remember_open(&f.env, f.brain, &h, &error_json), 0);
    job.h = h;
    job.request = REQ("memory.add", "{\"body\":\"slow one\"}");
    job.reply = NULL;
    ASSERT_EQ_INT(pthread_create(&thread, NULL, call_in_thread, &job), 0);
    while (atomic_load(&gate.entered) == 0 && spins++ < 10000) {
        (void)nanosleep(&nap, NULL);
    }
    ASSERT_EQ_INT(atomic_load(&gate.entered), 1);
    /* The handle is in a call: another thread's call is refused, at once, and runs nothing. */
    reply = api_call_rc(h, REQ("memory.add", "{\"body\":\"second\"}"), &rc);
    ASSERT_STREQ(
        reply,
        "{\"format\":\"remember-message\",\"version\":1,\"type\":\"memory.add.result\",\"error\":"
        "{\"code\":\"handle_busy\",\"message\":\"this handle is already running another call.\","
        "\"fix\":\"Wait for that call to finish, or open a second "
        "handle.\",\"retryable\":true}}\n");
    ASSERT_EQ_INT(rc, 1);
    free(reply);
    atomic_store(&gate.release, 1);
    ASSERT_EQ_INT(pthread_join(thread, NULL), 0);
    ASSERT_STR_PREFIX(
        job.reply,
        "{\"format\":\"remember-message\",\"version\":1,\"type\":\"memory.add.result\",\"data\":");
    free(job.reply);
    /* The call that was running ended, so the handle takes the next one. */
    reply = call(h, REQ("memory.list", "{}"));
    ASSERT_STR_CONTAINS(reply, "\"count\":1,\"total\":1,");
    ASSERT_STR_CONTAINS(reply, "slow one");
    ASSERT_STR_NOT_CONTAINS(reply, "second");
    free(reply);
    remember_close(h);
    fixture_free(&f);
}

/* Each thread opens its own handle on its own brain and runs a call, several times over, the
   moment both are released together. The engine keeps no process-wide setup that two opens could
   race on (SQLite initialises itself under its own mutex), so each loop must finish whole. */
enum { OPEN_RACE_ROUNDS = 8, OPEN_RACE_THREADS = 2 };

typedef struct {
    const RememberEnv *env;
    const char *brain;
    atomic_int *release;
    int good;
    char pad_[4]; /* explicit tail padding (kept -Wpadded-clean) */
} OpenRaceJob;

static void *open_race_in_thread(void *arg)
{
    OpenRaceJob *job = (OpenRaceJob *)arg;
    struct timespec nap = {.tv_sec = 0, .tv_nsec = 100000L};
    int spins = 0;

    while (atomic_load(job->release) == 0 && spins++ < 100000) {
        (void)nanosleep(&nap, NULL);
    }
    for (int round = 0; round < OPEN_RACE_ROUNDS; round++) {
        RememberHandle *h = NULL;
        char *error_json = NULL;
        char *reply = NULL;
        char request[160];

        (void)snprintf(request, sizeof(request),
                       "{\"format\":\"remember-message\",\"version\":1,\"type\":\"memory.add\","
                       "\"data\":{\"body\":\"raced %d\"}}",
                       round);
        if (remember_open(job->env, job->brain, &h, &error_json) != 0) {
            remember_free(error_json);
            continue;
        }
        reply = remember_call(h, request);
        if (reply != NULL && strstr(reply, "\"action\":\"created\"") != NULL) {
            job->good++;
        }
        remember_free(reply);
        remember_close(h);
    }
    return NULL;
}

TEST(two_threads_open_handles_at_the_same_time)
{
    Fixture fixes[OPEN_RACE_THREADS];
    OpenRaceJob jobs[OPEN_RACE_THREADS];
    pthread_t threads[OPEN_RACE_THREADS] = {0};
    atomic_int release;

    atomic_init(&release, 0);
    for (int i = 0; i < OPEN_RACE_THREADS; i++) {
        given_fixture(&fixes[i]);
        jobs[i] = (OpenRaceJob){.env = &fixes[i].env,
                                .brain = fixes[i].brain,
                                .release = &release,
                                .good = 0,
                                .pad_ = {0}};
        ASSERT_EQ_INT(pthread_create(&threads[i], NULL, open_race_in_thread, &jobs[i]), 0);
    }
    atomic_store(&release, 1);
    for (int i = 0; i < OPEN_RACE_THREADS; i++) {
        ASSERT_EQ_INT(pthread_join(threads[i], NULL), 0);
        ASSERT_EQ_INT(jobs[i].good, OPEN_RACE_ROUNDS);
        fixture_free(&fixes[i]);
    }
}

/* Two handles, two threads, one call stopped half way: each call keeps its own warnings, its own
   request_id, its own env and its own progress callback. State shared between threads (the
   diagnostics buffers, the env, the call, the streams) fails this. Handle a stops before the
   commit of a setting in user.db, which leaves the brain free for b. */
TEST(two_handles_keep_their_own_state_across_interleaved_calls)
{
    Fixture f;
    RememberHandle *a = NULL;
    RememberHandle *b = NULL;
    RememberEnv env_b;
    Gate gate;
    char *error_json = NULL;
    CallJob job;
    pthread_t thread = 0;
    char *reply = NULL;
    struct timespec nap = {.tv_sec = 0, .tv_nsec = 1000000L};
    int spins = 0;

    atomic_init(&gate.entered, 0);
    atomic_init(&gate.release, 0);
    given_fixture(&f);
    env_b = f.env;
    f.env.progress = progress_wait_on_gate;
    f.env.callback_ctx = &gate;
    ASSERT_EQ_INT(remember_open(&f.env, f.brain, &a, &error_json), 0);
    ASSERT_EQ_INT(remember_open(&env_b, f.brain, &b, &error_json), 0);
    free(call(b, REQ("memory.add", "{\"body\":\"first\",\"key\":\"k\"}")));
    job.h = a;
    job.request = "{\"format\":\"remember-message\",\"version\":1,\"type\":\"setting.set\","
                  "\"request_id\":\"req-a\",\"data\":{\"key\":\"remember.search.max_results\","
                  "\"value\":9,\"aaa\":1}}";
    job.reply = NULL;
    ASSERT_EQ_INT(pthread_create(&thread, NULL, call_in_thread, &job), 0);
    while (atomic_load(&gate.entered) == 0 && spins++ < 10000) {
        (void)nanosleep(&nap, NULL);
    }
    ASSERT_EQ_INT(atomic_load(&gate.entered), 1);
    /* While a is stopped before its commit, b runs whole calls: a failure, and a write with a
       warning of its own. */
    reply =
        remember_call(b, "{\"format\":\"remember-message\",\"version\":1,\"type\":\"memory.get\","
                         "\"request_id\":\"req-b1\",\"data\":{\"key\":\"missing\"}}");
    ASSERT_STR_CONTAINS(reply, "\"type\":\"memory.get.result\",\"request_id\":\"req-b1\",\"error\":"
                               "{\"code\":\"not_found\"");
    remember_free(reply);
    reply =
        remember_call(b, "{\"format\":\"remember-message\",\"version\":1,\"type\":\"memory.add\","
                         "\"request_id\":\"req-b2\",\"data\":{\"body\":\"from b\",\"bbb\":2}}");
    ASSERT_STR_CONTAINS(reply, "\"request_id\":\"req-b2\",\"data\":{\"action\":\"created\"");
    ASSERT_STR_CONTAINS(reply, "\"detail\":{\"field\":\"bbb\"}");
    /* the field name, not bare letters: a random hex id can contain "aaa" */
    ASSERT_STR_NOT_CONTAINS(reply, "\"field\":\"aaa\"");
    remember_free(reply);
    atomic_store(&gate.release, 1);
    ASSERT_EQ_INT(pthread_join(thread, NULL), 0);
    ASSERT_STR_PREFIX(job.reply,
                      "{\"format\":\"remember-message\",\"version\":1,\"type\":\"setting.set."
                      "result\",\"request_id\":\"req-a\",\"data\":{\"setting\":{");
    ASSERT_STR_CONTAINS(job.reply, "\"warnings\":[{\"code\":\"unknown_field\"");
    ASSERT_STR_CONTAINS(job.reply, "\"detail\":{\"field\":\"aaa\"}");
    ASSERT_STR_NOT_CONTAINS(job.reply, "\"field\":\"bbb\"");
    ASSERT_STR_NOT_CONTAINS(job.reply, "not_found");
    free(job.reply);
    remember_close(a);
    remember_close(b);
    fixture_free(&f);
}

/* The reply type a call carries (plugin.enable runs a settings set) is the call's own: another
   thread finishing a whole call while this one waits must not change it. */
TEST(a_call_keeps_its_reply_type_while_another_thread_finishes_a_call)
{
    Fixture f;
    RememberHandle *a = NULL;
    RememberHandle *b = NULL;
    RememberEnv env_b;
    Gate gate;
    char *error_json = NULL;
    CallJob job;
    pthread_t thread = 0;
    char *reply = NULL;
    struct timespec nap = {.tv_sec = 0, .tv_nsec = 1000000L};
    int spins = 0;

    atomic_init(&gate.entered, 0);
    atomic_init(&gate.release, 0);
    given_fixture(&f);
    harness_install_hooker(ACTION(ALL_TYPES, ""));
    env_b = f.env;
    f.env.progress = progress_wait_on_gate;
    f.env.callback_ctx = &gate;
    ASSERT_EQ_INT(remember_open(&f.env, f.brain, &a, &error_json), 0);
    ASSERT_EQ_INT(remember_open(&env_b, f.brain, &b, &error_json), 0);
    job.h = a;
    job.request = REQ("plugin.enable", "{\"name\":\"hooker\",\"scope\":\"brain\"}");
    job.reply = NULL;
    ASSERT_EQ_INT(pthread_create(&thread, NULL, call_in_thread, &job), 0);
    while (atomic_load(&gate.entered) == 0 && spins++ < 10000) {
        (void)nanosleep(&nap, NULL);
    }
    ASSERT_EQ_INT(atomic_load(&gate.entered), 1);
    /* b waits out its busy timeout on the lock a holds, and its call ends. */
    reply = call(b, REQ("tag.list", "{}"));
    free(reply);
    atomic_store(&gate.release, 1);
    ASSERT_EQ_INT(pthread_join(thread, NULL), 0);
    ASSERT_STR_PREFIX(
        job.reply, "{\"format\":\"remember-message\",\"version\":1,\"type\":\"plugin.enable."
                   "result\",\"data\":{\"name\":\"hooker\",\"enabled\":true,\"scope\":\"brain\"}");
    free(job.reply);
    remember_close(a);
    remember_close(b);
    fixture_free(&f);
}

enum { THREAD_WRITES = 25 };

typedef struct {
    RememberHandle *h;
    const char *tag;
    int ok;
    int failed;
} WriteJob;

static void *write_in_thread(void *arg)
{
    WriteJob *job = (WriteJob *)arg;
    int i = 0;

    for (i = 0; i < THREAD_WRITES; i++) {
        char request[256];
        char *reply = NULL;

        (void)snprintf(
            request, sizeof(request),
            "{\"format\":\"remember-message\",\"version\":1,\"type\":\"memory.add\",\"data\":"
            "{\"body\":\"%s write %d\",\"tags\":[\"%s\"]}}",
            job->tag, i, job->tag);
        reply = remember_call(job->h, request);
        if (reply != NULL && strstr(reply, "\"data\":{\"action\":\"created\"") != NULL) {
            job->ok++;
        } else {
            job->failed++;
        }
        remember_free(reply);
    }
    return NULL;
}

TEST(two_handles_two_threads_both_succeed)
{
    Fixture f;
    RememberHandle *a = NULL;
    RememberHandle *b = NULL;
    char *error_json = NULL;
    WriteJob job_a = {.tag = "ta"};
    WriteJob job_b = {.tag = "tb"};
    pthread_t thread_a = 0;
    pthread_t thread_b = 0;
    char *count = NULL;
    char *reply = NULL;

    given_fixture(&f);
    ASSERT_EQ_INT(remember_open(&f.env, f.brain, &a, &error_json), 0);
    ASSERT_EQ_INT(remember_open(&f.env, f.brain, &b, &error_json), 0);
    /* The brain and its data dir exist before the threads race to make them. */
    free(call(a, REQ("memory.add", "{\"body\":\"seed\"}")));
    job_a.h = a;
    job_b.h = b;
    ASSERT_EQ_INT(pthread_create(&thread_a, NULL, write_in_thread, &job_a), 0);
    ASSERT_EQ_INT(pthread_create(&thread_b, NULL, write_in_thread, &job_b), 0);
    ASSERT_EQ_INT(pthread_join(thread_a, NULL), 0);
    ASSERT_EQ_INT(pthread_join(thread_b, NULL), 0);
    ASSERT_EQ_INT(job_a.ok, THREAD_WRITES);
    ASSERT_EQ_INT(job_b.ok, THREAD_WRITES);
    ASSERT_EQ_INT(job_a.failed + job_b.failed, 0);
    count = harness_sqlite_query_line(f.brain, "SELECT count(*) FROM entries;");
    ASSERT_STREQ(count != NULL ? count : "", "51");
    free(count);
    reply = call(a, REQ("tag.list", "{}"));
    ASSERT_STR_CONTAINS(reply, "{\"name\":\"ta\",\"count\":25}");
    ASSERT_STR_CONTAINS(reply, "{\"name\":\"tb\",\"count\":25}");
    free(reply);
    remember_close(a);
    remember_close(b);
    fixture_free(&f);
}

/* ---- callbacks and the process environment -------------------------------------------------- */

static bool answer_yes(void *ctx, const char *kind, const char *name, const char *body)
{
    char *seen = (char *)ctx;

    (void)snprintf(seen, 64, "%s|%s|%s", kind, name, body);
    return true;
}

TEST(null_confirm_is_never_yes)
{
    RememberEnv env;
    char seen[64] = "";

    memset(&env, 0, sizeof(env));
    /* No env, and an env with no callback, are no. */
    ASSERT_FALSE(env_confirm(NULL, "plugin", "demo", "body"));
    ASSERT_FALSE(env_confirm(&env, "plugin", "demo", "body"));
    /* A callback that says yes is yes, and gets the host's context and the three words. */
    env.confirm = answer_yes;
    env.callback_ctx = seen;
    ASSERT_TRUE(env_confirm(&env, "plugin", "demo", "body"));
    ASSERT_STREQ(seen, "plugin|demo|body");
}

static void count_dispatch(void *ctx, const char *brain_path)
{
    (void)brain_path;
    (*(int *)ctx)++;
}

TEST(dispatch_never_called)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *error_json = NULL;
    int dispatched = 0;

    given_fixture(&f);
    f.env.dispatch = count_dispatch;
    f.env.callback_ctx = &dispatched;
    ASSERT_EQ_INT(remember_open(&f.env, f.brain, &h, &error_json), 0);
    free(call(h, REQ("memory.add", "{\"body\":\"a write\"}")));
    free(call(h, REQ("memory.delete", "{\"id\":1}")));
    free(call(h, REQ("brain.sweep", "{}")));
    ASSERT_EQ_INT(dispatched, 0);
    remember_close(h);
    fixture_free(&f);
}

/* Set a variable for the test, or unset it with NULL. */
static void put_env(const char *name, const char *value)
{
    // NOLINTBEGIN(concurrency-mt-unsafe) single-threaded test process
    if (value == NULL) {
        ASSERT_EQ_INT(unsetenv(name), 0);
    } else {
        ASSERT_EQ_INT(setenv(name, value, 1), 0);
    }
    // NOLINTEND(concurrency-mt-unsafe)
}

/* The variables the engine's paths come from, saved and put back around a test that clears them. */
static const char *const k_path_vars[] = {"HOME",        "XDG_DATA_HOME",    "XDG_RUNTIME_DIR",
                                          "REMEMBER_DB", "REMEMBER_USER_DB", "XDG_CONFIG_HOME"};
enum { PATH_VARS = 6 };

typedef struct {
    char *value[PATH_VARS];
} SavedVars;

static SavedVars save_path_vars(void)
{
    SavedVars saved = {.value = {NULL}};
    size_t i = 0;

    for (i = 0; i < PATH_VARS; i++) {
        // NOLINTNEXTLINE(concurrency-mt-unsafe) single-threaded test process
        const char *v = getenv(k_path_vars[i]);

        saved.value[i] = v != NULL ? strdup(v) : NULL;
    }
    return saved;
}

static void restore_path_vars(SavedVars *saved)
{
    size_t i = 0;

    for (i = 0; i < PATH_VARS; i++) {
        put_env(k_path_vars[i], saved->value[i]);
        free(saved->value[i]);
    }
}

static void clear_path_vars(void)
{
    size_t i = 0;

    for (i = 0; i < PATH_VARS; i++) {
        put_env(k_path_vars[i], NULL);
    }
}

TEST(engine_reads_no_home)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *error_json = NULL;
    char *reply = NULL;
    SavedVars saved = save_path_vars();
    char userdb[512];

    given_fixture(&f);
    clear_path_vars();
    ASSERT_EQ_INT(remember_open(&f.env, f.brain, &h, &error_json), 0);
    free(call(h, REQ("memory.add", "{\"body\":\"no home\",\"key\":\"nh\"}")));
    reply = call(h, REQ("memory.get", "{\"key\":\"nh\"}"));
    ASSERT_STR_CONTAINS(reply, "\"body\":\"no home\"");
    free(reply);
    /* Settings reach user.db, brains.json and the plugins dir through the env alone. */
    reply = call(h, REQ("setting.set", "{\"key\":\"remember.search.max_results\",\"value\":9}"));
    ASSERT_STR_CONTAINS(reply, "\"value\":9");
    free(reply);
    (void)snprintf(userdb, sizeof(userdb), "%s/user.db", f.data_dir);
    ASSERT_EQ_INT(access(userdb, F_OK), 0);
    reply = call(h, REQ("brain.list", "{}"));
    ASSERT_STR_CONTAINS(reply, f.brain);
    free(reply);
    remember_close(h);
    restore_path_vars(&saved);
    fixture_free(&f);
}

/* An event shows the brain's path as the host gave it: only the CLI knows a home folder to write
   as ~, and a handle's env has none, whatever HOME says. */
TEST(handle_events_show_the_absolute_brain_path_and_never_a_home_tilde)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *error_json = NULL;
    char *dir = NULL;
    char *path = NULL;
    SavedVars saved = save_path_vars();

    given_fixture(&f);
    dir = dir_of_path(f.brain);
    put_env("HOME", dir);
    harness_install_hooker(ACTION(ALL_TYPES, ""));
    f.env.capabilities = REMEMBER_CAP_PROCESSES;
    ASSERT_EQ_INT(remember_open(&f.env, f.brain, &h, &error_json), 0);
    free(call(h, REQ("setting.set",
                     "{\"key\":\"plugin.hooker.enabled\",\"value\":true,\"scope\":\"brain\"}")));
    free(call(h, REQ("memory.add", "{\"body\":\"an event\"}")));
    path = harness_sqlite_query_line(f.brain,
                                     "SELECT json_extract(payload, '$.brain.path') FROM outbox;");
    ASSERT_TRUE(path != NULL);
    ASSERT_STREQ(path != NULL ? path : "", f.brain);
    free(path);
    remember_close(h);
    restore_path_vars(&saved);
    free(dir);
    fixture_free(&f);
}

/* A variable of the CLI's environment: its name, and its value or NULL. */
typedef struct {
    const char *name;
    const char *value;
} Var;

static void given_process(const Var *vars, size_t n)
{
    size_t i = 0;

    clear_path_vars();
    for (i = 0; i < n; i++) {
        put_env(vars[i].name, vars[i].value);
    }
}

TEST(cli_env_xdg_data_home)
{
    const Var vars[] = {{"HOME", "/home/me"},
                        {"XDG_DATA_HOME", "/data"},
                        {"XDG_RUNTIME_DIR", "/run/me"},
                        {"REMEMBER_DB", "/dbs/x.db"}};
    EngineEnv env;
    char err[64];
    SavedVars saved = save_path_vars();

    given_process(vars, sizeof(vars) / sizeof(vars[0]));
    ASSERT_EQ_INT(cli_env_from_process(&env, err, sizeof(err)), 0);
    ASSERT_STREQ(env.pub.data_dir, "/data/remember");
    ASSERT_STREQ(env.pub.user_db_path, "/data/remember/user.db");
    ASSERT_STREQ(env.pub.plugins_dir, "/data/remember/plugins");
    ASSERT_STREQ(env.pub.runtime_dir, "/run/me");
    ASSERT_STREQ(env.home_dir, "/home/me");
    ASSERT_STREQ(env.remember_db_env, "/dbs/x.db");
    ASSERT_EQ_INT(env.pub.struct_size, sizeof(RememberEnv));
    /* An empty XDG_DATA_HOME counts as unset, and REMEMBER_USER_DB moves user.db only. */
    {
        const Var empty[] = {
            {"HOME", "/home/me"}, {"XDG_DATA_HOME", ""}, {"REMEMBER_USER_DB", "/u/user.db"}};

        given_process(empty, sizeof(empty) / sizeof(empty[0]));
        ASSERT_EQ_INT(cli_env_from_process(&env, err, sizeof(err)), 0);
        ASSERT_STREQ(env.pub.data_dir, "/home/me/.remember");
        ASSERT_STREQ(env.pub.user_db_path, "/u/user.db");
        ASSERT_STREQ(env.pub.plugins_dir, "/home/me/.remember/plugins");
        ASSERT_TRUE(env.pub.runtime_dir == NULL);
        ASSERT_TRUE(env.remember_db_env == NULL);
    }
    restore_path_vars(&saved);
}

TEST(cli_env_home_default)
{
    const Var vars[] = {{"HOME", "/home/me"}};
    const Var none[] = {{"HOME", ""}};
    EngineEnv env;
    char err[64];
    char path[128];
    SavedVars saved = save_path_vars();

    given_process(vars, 1U);
    ASSERT_EQ_INT(cli_env_from_process(&env, err, sizeof(err)), 0);
    ASSERT_STREQ(env.pub.data_dir, "/home/me/.remember");
    ASSERT_STREQ(env.pub.user_db_path, "/home/me/.remember/user.db");
    /* With neither HOME nor XDG_DATA_HOME there is no data dir, and the resolvers say why. */
    given_process(none, 1U);
    ASSERT_EQ_INT(cli_env_from_process(&env, err, sizeof(err)), 0);
    ASSERT_TRUE(env.pub.data_dir == NULL && env.pub.user_db_path == NULL && env.home_dir == NULL);
    ASSERT_EQ_INT(util_resolve_data_dir(&env, path, sizeof(path), err, sizeof(err)), -1);
    ASSERT_STREQ(err, "HOME is not set");
    ASSERT_EQ_INT(util_resolve_user_db_path(&env, path, sizeof(path), err, sizeof(err)), -1);
    ASSERT_STREQ(err, "HOME is not set");
    ASSERT_EQ_INT(util_resolve_db_path(&env, NULL, path, sizeof(path), err, sizeof(err)), -1);
    ASSERT_STREQ(err, "HOME is not set; pass --db PATH");
    restore_path_vars(&saved);
}

TEST(cli_env_too_long_path_is_named_by_the_resolvers)
{
    static char huge[5000];
    const Var vars[] = {{"HOME", huge}};
    EngineEnv env;
    char err[64];
    char path[128];
    SavedVars saved = save_path_vars();

    memset(huge, 'h', sizeof(huge) - 1U);
    huge[0] = '/';
    huge[sizeof(huge) - 1U] = '\0';
    given_process(vars, 1U);
    ASSERT_EQ_INT(cli_env_from_process(&env, err, sizeof(err)), -1);
    ASSERT_STREQ(err, "database path is too long");
    ASSERT_EQ_INT(util_resolve_data_dir(&env, path, sizeof(path), err, sizeof(err)), -1);
    ASSERT_STREQ(err, "database path is too long");
    ASSERT_EQ_INT(util_resolve_db_path(&env, NULL, path, sizeof(path), err, sizeof(err)), -1);
    ASSERT_STREQ(err, "database path is too long");
    /* No env at all: nothing to resolve from. */
    ASSERT_EQ_INT(util_resolve_data_dir(NULL, path, sizeof(path), err, sizeof(err)), -1);
    ASSERT_STREQ(err, "HOME is not set");
    /* A data dir that fits, whose user.db default does not. */
    given_process(NULL, 0U);
    huge[4082] = '\0';
    put_env("XDG_DATA_HOME", huge);
    ASSERT_EQ_INT(cli_env_from_process(&env, err, sizeof(err)), -1);
    ASSERT_STREQ(err, "database path is too long");
    ASSERT_TRUE(env.pub.data_dir != NULL && env.pub.user_db_path == NULL);
    restore_path_vars(&saved);
}

/* REMEMBER_CAP_PROCESSES says whether this host can start programs (log 010 H-0.7): without it a
   write that a plugin action matches inserts no outbox row and warns plugin_unsupported. */
TEST(capability_processes_decides_whether_a_matching_write_makes_an_outbox_row)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *error_json = NULL;
    char *reply = NULL;
    char *rows = NULL;
    bool before = events_processes();

    given_fixture(&f);
    harness_install_hooker(ACTION(ALL_TYPES, ""));
    f.env.capabilities = 0U;
    ASSERT_EQ_INT(remember_open(&f.env, f.brain, &h, &error_json), 0);
    free(call(h, REQ("setting.set",
                     "{\"key\":\"plugin.hooker.enabled\",\"value\":true,\"scope\":\"brain\"}")));
    reply = call(h, REQ("memory.add", "{\"body\":\"no programs\"}"));
    ASSERT_STR_CONTAINS(reply, "\"warnings\":[{\"code\":\"plugin_unsupported\"");
    free(reply);
    rows = harness_sqlite_query_line(f.brain, "SELECT count(*) FROM outbox;");
    ASSERT_STREQ(rows != NULL ? rows : "", "0");
    free(rows);
    remember_close(h);
    f.env.capabilities = REMEMBER_CAP_PROCESSES;
    ASSERT_EQ_INT(remember_open(&f.env, f.brain, &h, &error_json), 0);
    reply = call(h, REQ("memory.add", "{\"body\":\"with programs\"}"));
    ASSERT_STR_NOT_CONTAINS(reply, "plugin_unsupported");
    free(reply);
    rows = harness_sqlite_query_line(f.brain, "SELECT count(*) FROM outbox;");
    ASSERT_STREQ(rows != NULL ? rows : "", "1");
    free(rows);
    /* A call leaves this thread's setting as it found it. */
    ASSERT_EQ_INT(events_processes(), before);
    remember_close(h);
    fixture_free(&f);
}

TEST(call_progress_is_not_asked_of_a_read)
{
    Fixture f;
    RememberHandle *h = NULL;
    ProgressLog log = {.calls = 0, .cancel_at = 0};
    char *error_json = NULL;

    given_fixture(&f);
    f.env.progress = progress_log;
    f.env.callback_ctx = &log;
    ASSERT_EQ_INT(remember_open(&f.env, f.brain, &h, &error_json), 0);
    free(call(h, REQ("memory.add", "{\"body\":\"one\"}")));
    log.calls = 0;
    free(call(h, REQ("memory.list", "{}")));
    free(call(h, REQ("memory.search", "{\"query\":\"one\"}")));
    free(call(h, REQ("tag.list", "{}")));
    ASSERT_EQ_INT(log.calls, 0);
    remember_close(h);
    fixture_free(&f);
}

/* A list that pages over several bins: the cursor carries them, and the next page has the rest. */
TEST(list_over_several_bins_pages_with_a_cursor)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *reply = NULL;
    const char *at = NULL;
    char cursor[512];
    char request[768];
    size_t n = 0;

    given_fixture(&f);
    h = given_handle(&f);
    given_three_bins(h, &f);
    reply = call(h, REQ("memory.list", "{\"bin\":[\"live\",\"expired\"],\"limit\":1}"));
    ASSERT_STR_CONTAINS(reply, "\"count\":1,\"total\":2,");
    ASSERT_STR_CONTAINS(reply, "\"has_more\":true");
    at = strstr(reply, "\"next_cursor\":\"");
    ASSERT_TRUE(at != NULL);
    at = at != NULL ? at + strlen("\"next_cursor\":\"") : "";
    n = strcspn(at, "\"");
    ASSERT_TRUE(n < sizeof(cursor));
    (void)snprintf(cursor, sizeof(cursor), "%.*s", (int)(n < sizeof(cursor) ? n : 0U), at);
    free(reply);
    (void)snprintf(request, sizeof(request), REQ("memory.list", "{\"cursor\":\"%s\"}"), cursor);
    reply = call(h, request);
    ASSERT_STR_CONTAINS(reply, "\"count\":1,\"total\":2,");
    ASSERT_STR_CONTAINS(reply, "\"has_more\":false");
    free(reply);
    /* A cursor carries the query, so a bin beside it is refused, as a bin flag is. */
    (void)snprintf(request, sizeof(request),
                   REQ("memory.list", "{\"cursor\":\"%s\",\"bin\":[\"live\",\"deleted\"]}"),
                   cursor);
    reply = call(h, request);
    ASSERT_STR_CONTAINS(reply, "\"error\":{");
    free(reply);
    remember_close(h);
    fixture_free(&f);
}

TEST(call_member_types_are_checked_and_null_is_absent)
{
    static const struct {
        const char *type;
        const char *data;
        const char *message;
    } k_bad[] = {
        {"memory.add", "{\"body\":5}", "the member \\\"body\\\" must be a string."},
        {"memory.add", "{\"body\":\"x\",\"tags\":\"a\"}",
         "the member \\\"tags\\\" must be an array of strings."},
        {"memory.add", "{\"body\":\"x\",\"tags\":[1]}",
         "the member \\\"tags\\\" must be an array of strings."},
        {"memory.add", "{\"body\":\"x\",\"hooks\":\"yes\"}",
         "the member \\\"hooks\\\" must be true or false."},
        {"memory.add", "{\"body\":\"x\",\"body\":\"y\"}",
         "the member \\\"body\\\" is there twice."},
        {"memory.update", "{\"id\":1,\"text\":3}", "the member \\\"text\\\" must be a string."},
        {"memory.list", "{\"limit\":true}",
         "the member \\\"limit\\\" must be a string or a number."},
        {"setting.set", "{\"key\":\"k\",\"value\":{}}",
         "the member \\\"value\\\" must be a value or an array of values."},
    };
    Fixture f;
    RememberHandle *h = NULL;
    char *reply = NULL;
    char request[256];
    size_t i = 0;

    given_fixture(&f);
    h = given_handle(&f);
    for (i = 0; i < sizeof(k_bad) / sizeof(k_bad[0]); i++) {
        (void)snprintf(
            request, sizeof(request),
            "{\"format\":\"remember-message\",\"version\":1,\"type\":\"%s\",\"data\":%s}",
            k_bad[i].type, k_bad[i].data);
        assert_invalid(h, request, k_bad[i].type, k_bad[i].message,
                       "Check the member against the request type's member list.");
    }
    /* null is no member at all. */
    reply = call(h, REQ("memory.add",
                        "{\"body\":\"with nulls\",\"key\":null,\"tags\":null,\"hooks\":null}"));
    ASSERT_STR_CONTAINS(reply, "\"action\":\"created\"");
    ASSERT_STR_NOT_CONTAINS(reply, "warnings");
    free(reply);
    remember_close(h);
    fixture_free(&f);
}

/* ---- plan 29 second-opinion review: each exploit below failed before its fix -------------------
 */

/* A host callback that makes a call of its own, on the thread of the call that called it. */
typedef struct {
    RememberHandle *other;
    const char *request;
    char *reply;
    RememberEnv env;
} NestedCall;

static int progress_calls_again(void *ctx, const char *phase, uint64_t done, uint64_t total)
{
    NestedCall *nested = (NestedCall *)ctx;

    (void)phase;
    (void)done;
    (void)total;
    if (nested->reply == NULL) {
        nested->reply = remember_call(nested->other, nested->request);
    }
    return 0;
}

/* The outer reply was `"data":}` and its data went to the host's stdout: the inner call reset the
   thread's streams and JSON buffers under the outer one. */
TEST(a_call_from_a_progress_callback_on_another_handle_leaves_both_replies_whole)
{
    Fixture outer;
    Fixture inner;
    NestedCall nested = {.request = REQ("memory.add", "{\"body\":\"inner-body\"}")};
    RememberHandle *h = NULL;
    char *reply = NULL;

    given_fixture(&inner);
    nested.other = given_handle(&inner);
    given_fixture(&outer);
    outer.env.progress = progress_calls_again;
    outer.env.callback_ctx = &nested;
    h = given_handle(&outer);
    reply = call(h, REQ("memory.add", "{\"body\":\"outer-body\"}"));
    ASSERT_STR_PREFIX(reply, "{\"format\":\"remember-message\",\"version\":1,\"type\":\"memory.add."
                             "result\",\"data\":{\"action\":\"created\"");
    ASSERT_STR_CONTAINS(reply, "\"body\":\"outer-body\"");
    ASSERT_STR_PREFIX(nested.reply != NULL ? nested.reply : "",
                      "{\"format\":\"remember-message\",\"version\":1,\"type\":\"memory.add."
                      "result\",\"data\":{\"action\":\"created\"");
    ASSERT_STR_CONTAINS(nested.reply != NULL ? nested.reply : "", "\"body\":\"inner-body\"");
    free(reply);
    remember_free(nested.reply);
    remember_close(h);
    remember_close(nested.other);
    fixture_free(&outer);
    fixture_free(&inner);
}

/* A library call has no terminal: a NULL confirm is a refusal, never a typed-name prompt on the
   host's stdin (review of #105). The override holds in the call, also after a nested call, and the
   value the thread had before is back afterwards. */
typedef struct {
    NestedCall nested;
    int seen_in;
    int seen_after_nested;
} TerminalSeen;

static int progress_sees_terminal(void *ctx, const char *phase, uint64_t done, uint64_t total)
{
    TerminalSeen *t = (TerminalSeen *)ctx;

    (void)phase;
    (void)done;
    (void)total;
    t->seen_in = cmd_plugin_terminal();
    if (t->nested.reply == NULL) {
        t->nested.reply = remember_call(t->nested.other, t->nested.request);
        t->seen_after_nested = cmd_plugin_terminal();
    }
    return 0;
}

TEST(a_library_call_has_no_terminal_also_after_a_nested_call)
{
    Fixture outer;
    Fixture inner;
    TerminalSeen seen = {.nested = {.request = REQ("memory.add", "{\"body\":\"inner\"}")},
                         .seen_in = -2,
                         .seen_after_nested = -2};
    RememberHandle *h = NULL;
    char *reply = NULL;

    given_fixture(&inner);
    seen.nested.other = given_handle(&inner);
    given_fixture(&outer);
    outer.env.progress = progress_sees_terminal;
    outer.env.callback_ctx = &seen;
    h = given_handle(&outer);
    cmd_plugin_set_terminal(1);
    reply = call(h, REQ("memory.add", "{\"body\":\"outer\"}"));
    ASSERT_EQ_INT(seen.seen_in, 0);
    ASSERT_EQ_INT(seen.seen_after_nested, 0);
    ASSERT_EQ_INT(cmd_plugin_terminal(), 1);
    cmd_plugin_set_terminal(-1);
    free(reply);
    remember_free(seen.nested.reply);
    remember_close(h);
    remember_close(seen.nested.other);
    fixture_free(&outer);
    fixture_free(&inner);
}

static int progress_opens_again(void *ctx, const char *phase, uint64_t done, uint64_t total)
{
    NestedCall *nested = (NestedCall *)ctx;
    RememberHandle *other = NULL;

    (void)phase;
    (void)done;
    (void)total;
    if (nested->reply == NULL &&
        remember_open(&nested->env, "relative.db", &other, &nested->reply) == 0) {
        remember_close(other);
    }
    return 0;
}

/* A failed open from a callback built its failure in the thread's buffers under the outer call. */
TEST(an_open_from_a_progress_callback_leaves_the_outer_reply_whole)
{
    Fixture f;
    NestedCall nested = {.request = NULL};
    RememberHandle *h = NULL;
    char *reply = NULL;

    given_fixture(&f);
    nested.env = f.env;
    f.env.progress = progress_opens_again;
    f.env.callback_ctx = &nested;
    h = given_handle(&f);
    reply = call(h, REQ("memory.add", "{\"body\":\"outer-body\",\"zz\":1}"));
    ASSERT_STR_PREFIX(reply, "{\"format\":\"remember-message\",\"version\":1,\"type\":\"memory.add."
                             "result\",\"data\":{\"action\":\"created\"");
    ASSERT_STR_CONTAINS(reply, "\"body\":\"outer-body\"");
    ASSERT_STR_CONTAINS(reply, "\"warnings\":[{\"code\":\"unknown_field\"");
    ASSERT_STR_PREFIX(nested.reply != NULL ? nested.reply : "",
                      "{\"format\":\"remember-message\",\"version\":1,\"type\":\"brain.open."
                      "result\",\"error\":{\"code\":\"invalid_argument\"");
    free(reply);
    remember_free(nested.reply);
    remember_close(h);
    fixture_free(&f);
}

TEST(a_call_from_a_progress_callback_on_its_own_handle_is_handle_busy_and_the_outer_call_ends)
{
    Fixture f;
    NestedCall nested = {.request = REQ("tag.list", "{}")};
    RememberHandle *h = NULL;
    char *reply = NULL;

    given_fixture(&f);
    f.env.progress = progress_calls_again;
    f.env.callback_ctx = &nested;
    h = given_handle(&f);
    nested.other = h;
    /* The outer call's warning is in the thread's JSON buffers when the inner call runs. */
    reply = call(h, REQ("memory.add", "{\"body\":\"outer-body\",\"zz\":1}"));
    ASSERT_STR_PREFIX(reply, "{\"format\":\"remember-message\",\"version\":1,\"type\":\"memory.add."
                             "result\",\"data\":{\"action\":\"created\"");
    ASSERT_STR_CONTAINS(reply, "\"warnings\":[{\"code\":\"unknown_field\"");
    ASSERT_STREQ(nested.reply != NULL ? nested.reply : "",
                 "{\"format\":\"remember-message\",\"version\":1,\"type\":\"tag.list.result\","
                 "\"error\":{\"code\":\"handle_busy\",\"message\":\"this handle is already running "
                 "another call.\",\"fix\":\"Wait for that call to finish, or open a second "
                 "handle.\",\"retryable\":true}}\n");
    free(reply);
    remember_free(nested.reply);
    remember_close(h);
    fixture_free(&f);
}

/* A host built against a header whose env is 8 bytes long: open read data_dir and the other
   pointers before it looked at struct_size. The 8 bytes end at a page nobody may read. */
TEST(open_reads_nothing_past_a_short_struct_size)
{
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    /* Words, so the env's 8-byte alignment holds without a cast through void *. */
    uint64_t *mem =
        (uint64_t *)mmap(NULL, page * 2U, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    size_t words = page / sizeof(uint64_t);
    RememberEnv *env = NULL;

    ASSERT_TRUE(mem != MAP_FAILED);
    if (mem == MAP_FAILED) {
        return;
    }
    ASSERT_EQ_INT(mprotect(&mem[words], page, PROT_NONE), 0);
    env = (RememberEnv *)&mem[words - 1U];
    env->struct_size = 8U;
    assert_open_fails(env, "/tmp/remember-short-env.db", "the env's struct_size is too small.",
                      "Set struct_size to sizeof(RememberEnv).");
    ASSERT_EQ_INT(munmap(mem, page * 2U), 0);
}

TEST(call_on_a_null_handle_is_null)
{
    ASSERT_TRUE(remember_call(NULL, REQ("tag.list", "{}")) == NULL);
}

TEST(open_takes_a_null_error_json)
{
    RememberHandle *h = (RememberHandle *)&h;

    ASSERT_EQ_INT(remember_open(NULL, "/tmp/remember-no-env.db", &h, NULL), 1);
    ASSERT_TRUE(h == NULL);
}

/* A hand-edited conflict whose updated_by is a JSON string, not an actor object: the failure of
   an unclear keep printed it raw, so the string's own quotes added members to the reply. Only the
   canonical forms are written raw, as for an entry; any other is the entry writer's failure. */
TEST(keep_local_unclear_failure_never_writes_a_hand_edited_updated_by_raw)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *reply = NULL;

    given_fixture(&f);
    h = given_handle(&f);
    given_conflict(&f, h, "{\"aaaaaaaa-aaaa-7aaa-aaaa-aaaaaaaaaaaa\":1,\"%D\":2}",
                   "{\"bbbbbbbb-bbbb-7bbb-bbbb-bbbbbbbbbbbb\":1,\"%D\":2}");
    free(harness_sqlite_query_line(
        f.brain, "UPDATE conflicts SET local_json = json_set(local_json, '$.updated_by', "
                 "'x\"},\"injected\":true,\"y\":{\"z\":\"') WHERE id = 1;"));
    reply = call(h, REQ("conflict.accept", "{\"id\":1,\"keep\":\"local\"}"));
    ASSERT_STREQ(reply, "{\"format\":\"remember-message\",\"version\":1,\"type\":\"conflict."
                        "accept.result\",\"error\":{\"code\":\"internal\",\"message\":\"failed "
                        "to write output\",\"fix\":\"This is a bug in remember. Report it with the "
                        "command you ran.\",\"retryable\":false}}\n");
    free(reply);
    remember_close(h);
    fixture_free(&f);
}

/* The same for a hand-edited version_vector: one that still parses, with a space after each
   colon, was written raw as the vector. */
TEST(keep_local_unclear_failure_never_writes_a_hand_edited_version_vector_raw)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *reply = NULL;

    given_fixture(&f);
    h = given_handle(&f);
    given_conflict(&f, h, "{\"aaaaaaaa-aaaa-7aaa-aaaa-aaaaaaaaaaaa\":1,\"%D\":2}",
                   "{\"bbbbbbbb-bbbb-7bbb-bbbb-bbbbbbbbbbbb\":1,\"%D\":2}");
    free(harness_sqlite_query_line(
        f.brain, "UPDATE conflicts SET incoming_json = json_set(incoming_json, '$.version_vector', "
                 "replace(json_extract(incoming_json, '$.version_vector'), ':', ': ')) "
                 "WHERE id = 1;"));
    reply = call(h, REQ("conflict.accept", "{\"id\":1,\"keep\":\"local\"}"));
    ASSERT_STREQ(reply, "{\"format\":\"remember-message\",\"version\":1,\"type\":\"conflict."
                        "accept.result\",\"error\":{\"code\":\"internal\",\"message\":\"failed "
                        "to write output\",\"fix\":\"This is a bug in remember. Report it with the "
                        "command you ran.\",\"retryable\":false}}\n");
    free(reply);
    remember_close(h);
    fixture_free(&f);
}

/* A failed allocation while the versions of a conflict are listed: the count was set before the
   array was known, so the free of the empty array read item 0 of NULL. Every allocation in the
   call is failed in turn; each reply is a document, and the sanitizer finds any NULL read. */
TEST(an_allocation_failure_listing_the_versions_of_a_conflict_is_an_error_not_a_crash)
{
    enum { MAX_FAIL_AFTER = 400 };
    Fixture f;
    RememberHandle *h = NULL;

    given_fixture(&f);
    h = given_handle(&f);
    given_conflict(&f, h, "{\"aaaaaaaa-aaaa-7aaa-aaaa-aaaaaaaaaaaa\":1,\"%D\":2}",
                   "{\"bbbbbbbb-bbbb-7bbb-bbbb-bbbbbbbbbbbb\":1,\"%D\":2}");
    for (int after = 0; after < MAX_FAIL_AFTER; after++) {
        char *reply = NULL;

        store_test_fail_alloc_after(after);
        reply = call(h, REQ("conflict.accept", "{\"id\":1,\"keep\":\"local\"}"));
        store_test_fail_alloc_after(-1);
        ASSERT_TRUE(reply != NULL);
        free(reply);
    }
    remember_close(h);
    fixture_free(&f);
}

/* One request with N members: each member was compared with every earlier one (N^2 / 2 string
   compares), so 100000 members took most of a minute. The budget leaves room for a loaded
   sanitizer build. */
TEST(a_request_with_many_members_is_checked_in_n_log_n)
{
    enum { MEMBERS = 100000 };
    Fixture f;
    RememberHandle *h = NULL;
    size_t cap = ((size_t)MEMBERS * 16U) + 256U;
    char *request = (char *)malloc(cap);
    struct timespec t0;
    struct timespec t1;
    char *reply = NULL;
    double seconds = 0.0;

    ASSERT_TRUE(request != NULL);
    if (request == NULL) {
        return;
    }
    given_fixture(&f);
    h = given_handle(&f);
    {
        static const char head[] =
            "{\"format\":\"remember-message\",\"version\":1,\"type\":\"tag.list\",\"data\":{";
        static const char tail[] = "}}";
        char member[32];
        int i = 0;
        size_t at = 0;

        memcpy(request, head, sizeof(head) - 1U);
        at = sizeof(head) - 1U;
        for (i = 0; i < MEMBERS; i++) {
            /* member is at most 12 bytes ("," + "\"m" + 5 digits + "\":1"); cap leaves 16 per
               member plus 256 slack, so the copy never passes the end. */
            size_t len =
                (size_t)snprintf(member, sizeof(member), "%s\"m%d\":1", i > 0 ? "," : "", i);

            ASSERT_TRUE(at + len + sizeof(tail) <= cap);
            memcpy(request + at, member, len);
            at += len;
        }
        memcpy(request + at, tail, sizeof(tail));
    }
    ASSERT_EQ_INT(clock_gettime(CLOCK_MONOTONIC, &t0), 0);
    reply = call(h, request);
    ASSERT_EQ_INT(clock_gettime(CLOCK_MONOTONIC, &t1), 0);
    seconds = (double)(t1.tv_sec - t0.tv_sec) + ((double)(t1.tv_nsec - t0.tv_nsec) / 1e9);
    ASSERT_STR_CONTAINS(reply, "\"data\":{\"count\":0,\"tags\":[]}");
    ASSERT_TRUE(seconds < 10.0);
    free(reply);
    free(request);
    remember_close(h);
    fixture_free(&f);
}

void register_library_api_tests(void)
{
    RUN_TEST(open_fails_when_sqlite_cannot_start);
    RUN_TEST(open_null_env_fails_invalid_argument);
    RUN_TEST(open_small_struct_size_fails);
    RUN_TEST(open_larger_struct_size_fails);
    RUN_TEST(open_null_out_fails_invalid_argument);
    RUN_TEST(open_empty_optional_path_fails_and_dotdot_segments_pass);
    RUN_TEST(open_success_sets_error_json_to_null);
    RUN_TEST(call_null_request_is_invalid_argument);
    RUN_TEST(open_relative_data_dir_fails);
    RUN_TEST(open_relative_brain_or_optional_path_fails);
    RUN_TEST(open_unknown_flag_capability_or_long_timeout_fails);
    RUN_TEST(open_path_too_long_fails);
    RUN_TEST(open_default_paths_that_do_not_fit_fail);
    RUN_TEST(open_copies_env_strings);
    RUN_TEST(open_defaults_user_db_and_plugins_dir);
    RUN_TEST(call_setting_set_writes_human_updated_by);
    RUN_TEST(call_setting_get_matches_cli_bytes);
    RUN_TEST(call_copies_request_id);
    RUN_TEST(call_unknown_type_is_unknown_request_type);
    RUN_TEST(call_unknown_member_warns_unknown_field_and_proceeds);
    RUN_TEST(bin_array_spans_live_and_expired_in_one_search);
    RUN_TEST(list_takes_several_bins_and_search_takes_several_bins);
    RUN_TEST(get_update_delete_rekey_with_zero_or_two_bins_fail_invalid_argument);
    RUN_TEST(purge_has_no_bin_member);
    RUN_TEST(search_reply_has_archived_hidden_zero_when_there_is_no_archive);
    RUN_TEST(write_with_as_and_actor_records_author);
    RUN_TEST(write_without_them_is_human_no_id);
    RUN_TEST(members_are_cli_long_names_with_underscores);
    RUN_TEST(yes_member_only_on_requests_whose_cli_has_yes);
    RUN_TEST(plugin_add_trust_plugin_hook_null_confirm_exit_5);
    RUN_TEST(a_library_call_has_no_terminal_also_after_a_nested_call);
    RUN_TEST(plugin_rows_with_a_confirm_callback_ask_and_install);
    RUN_TEST(plugin_enable_null_confirm_does_not_ask);
    RUN_TEST(enabling_a_plugin_checks_trust_of_the_env_plugins_dir_not_the_data_dir_default);
    RUN_TEST(plugin_enable_needs_a_name);
    RUN_TEST(plugin_warm_takes_plugin_and_wait_ms_replies_three_lists);
    RUN_TEST(archive_unarchive_sync_rows_answer_unknown_request_type);
    RUN_TEST(memory_export_writes_file_and_replies_format_path_count);
    RUN_TEST(relative_file_path_request_members_fail_invalid_argument);
    RUN_TEST(call_malformed_json_is_invalid_argument);
    RUN_TEST(open_no_create_flag_missing_brain_fails_like_cli_and_default_creates);
    RUN_TEST(busy_timeout_ms_zero_means_2000);
    RUN_TEST(call_has_no_strict_mode_warnings_stay_in_reply);
    RUN_TEST(conflict_accept_keep_local_incoming_both);
    RUN_TEST(conflict_accept_local_is_the_version_this_device_wrote_not_the_stored_label);
    RUN_TEST(conflict_accept_incoming_is_the_version_this_device_did_not_write);
    RUN_TEST(keep_local_with_no_local_version_fails_invalid_argument_and_lists_versions);
    RUN_TEST(keep_both_after_a_failed_keep_local_still_resolves_the_conflict);
    RUN_TEST(keep_local_with_two_local_versions_fails_invalid_argument_and_lists_versions);
    RUN_TEST(call_progress_cancel_rolls_back);
    RUN_TEST(call_progress_cancel_rolls_back_a_settings_write_in_user_db);
    RUN_TEST(call_progress_cancel_rolls_back_a_user_setting_reset);
    RUN_TEST(call_progress_cancel_stops_a_sweep_of_all_brains);
    RUN_TEST(call_progress_is_asked_once_for_a_write_with_a_plugin_enabled);
    RUN_TEST(call_progress_is_not_asked_for_the_dispatchers_own_rows);
    RUN_TEST(call_progress_cancel_keeps_the_device_id);
    RUN_TEST(plugin_log_refuses_follow);
    RUN_TEST(call_progress_is_not_asked_for_brains_json_writes);
    RUN_TEST(call_progress_is_asked_for_the_new_id_of_a_copied_brain);
    RUN_TEST(call_progress_is_asked_for_a_settings_import_that_changes_nothing);
    RUN_TEST(call_progress_cancel_keeps_the_commits_made_before_it);
    RUN_TEST(call_progress_is_not_asked_of_a_read);
    RUN_TEST(list_over_several_bins_pages_with_a_cursor);
    RUN_TEST(call_member_types_are_checked_and_null_is_absent);
    RUN_TEST(call_same_handle_two_threads_handle_busy);
    RUN_TEST(two_handles_two_threads_both_succeed);
    RUN_TEST(two_threads_open_handles_at_the_same_time);
    RUN_TEST(two_handles_keep_their_own_state_across_interleaved_calls);
    RUN_TEST(a_call_keeps_its_reply_type_while_another_thread_finishes_a_call);
    RUN_TEST(handle_events_show_the_absolute_brain_path_and_never_a_home_tilde);
    RUN_TEST(null_confirm_is_never_yes);
    RUN_TEST(dispatch_never_called);
    RUN_TEST(engine_reads_no_home);
    RUN_TEST(cli_env_xdg_data_home);
    RUN_TEST(cli_env_home_default);
    RUN_TEST(cli_env_too_long_path_is_named_by_the_resolvers);
    RUN_TEST(capability_processes_decides_whether_a_matching_write_makes_an_outbox_row);
    RUN_TEST(a_call_from_a_progress_callback_on_another_handle_leaves_both_replies_whole);
    RUN_TEST(
        a_call_from_a_progress_callback_on_its_own_handle_is_handle_busy_and_the_outer_call_ends);
    RUN_TEST(an_open_from_a_progress_callback_leaves_the_outer_reply_whole);
    RUN_TEST(keep_local_unclear_failure_never_writes_a_hand_edited_updated_by_raw);
    RUN_TEST(keep_local_unclear_failure_never_writes_a_hand_edited_version_vector_raw);
    RUN_TEST(an_allocation_failure_listing_the_versions_of_a_conflict_is_an_error_not_a_crash);
    RUN_TEST(a_request_with_many_members_is_checked_in_n_log_n);
    RUN_TEST(open_takes_a_null_error_json);
    RUN_TEST(call_on_a_null_handle_is_null);
    RUN_TEST(open_reads_nothing_past_a_short_struct_size);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,bugprone-easily-swappable-parameters)
