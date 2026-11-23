#include "harness.h"
#include "register.h"
#include "remember.h"
#include "remember_api.h"
#include "test.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Plan 29 (specs/LIBRARY-API.md). Decisions: decision:library-handle-api,
   decision:remember-env, decision:2026-11-11-handle-api-shape,
   decision:2026-11-12-x1-remember-call-requests, decision:2026-11-12-x1-gaps-bin-keep-archived-hidden,
   decision:2026-11-22-plan29-stop-and-ask. */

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

    f->brain = make_temp_db_path();
    ASSERT_TRUE(f->brain != NULL);
    dir = dir_of_path(f->brain);
    ASSERT_TRUE(dir != NULL);
    n = strlen(dir) + sizeof("/xdg/remember");
    f->data_dir = (char *)malloc(n);
    f->xdg = (char *)malloc(n);
    ASSERT_TRUE(f->data_dir != NULL && f->xdg != NULL);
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
    f.env.flags = 0x2u;
    assert_open_fails(&f.env, f.brain, k_message, k_fix);
    f.env.flags = 0U;
    f.env.capabilities = 0x10u;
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

TEST(open_copies_env_strings)
{
    Fixture f;
    RememberHandle *h = NULL;
    char *error_json = NULL;
    char *brain = NULL;
    char *user_db = NULL;
    char *plugins = NULL;
    char *runtime = NULL;
    const EngineEnv *e = NULL;

    given_fixture(&f);
    brain = strdup(f.brain);
    user_db = strdup("/u/user-copy.db");
    plugins = strdup("/p/plugins-copy");
    runtime = strdup("/r/run-copy");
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
    free(brain);
    free(user_db);
    free(plugins);
    free(runtime);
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
    ASSERT_STR_PREFIX(reply, "{\"format\":\"remember-message\",\"version\":1,\"type\":\"setting.set."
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
    reply = call(h, "{\"format\":\"remember-message\",\"version\":1,\"type\":\"setting.get\",\"data\":"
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
    ASSERT_STR_CONTAINS(reply, "\"type\":\"unknown.result\",\"request_id\":\"a\\\"b\\n\",\"error\":");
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
    reply = api_call_rc(h, "{\"format\":\"remember-message\",\"version\":1,\"type\":\"memory.zap\"}", &rc);
    ASSERT_STREQ(reply, "{\"format\":\"remember-message\",\"version\":1,\"type\":\"unknown.result\","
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
    /* One bin is the CLI's own flag. */
    reply = call(h, REQ("memory.list", "{\"bin\":[\"deleted\"]}"));
    ASSERT_STR_CONTAINS(reply, "\"count\":1,\"total\":1,");
    ASSERT_STR_CONTAINS(reply, "\"key\":\"gone\"");
    free(reply);
    remember_close(h);
    fixture_free(&f);
}

void register_library_api_tests(void)
{
    RUN_TEST(open_null_env_fails_invalid_argument);
    RUN_TEST(open_small_struct_size_fails);
    RUN_TEST(open_relative_data_dir_fails);
    RUN_TEST(open_relative_brain_or_optional_path_fails);
    RUN_TEST(open_unknown_flag_capability_or_long_timeout_fails);
    RUN_TEST(open_path_too_long_fails);
    RUN_TEST(open_copies_env_strings);
    RUN_TEST(open_defaults_user_db_and_plugins_dir);
    RUN_TEST(call_setting_set_writes_human_updated_by);
    RUN_TEST(call_setting_get_matches_cli_bytes);
    RUN_TEST(call_copies_request_id);
    RUN_TEST(call_unknown_type_is_unknown_request_type);
    RUN_TEST(call_unknown_member_warns_unknown_field_and_proceeds);
    RUN_TEST(bin_array_spans_live_and_expired_in_one_search);
    RUN_TEST(list_takes_several_bins_and_search_takes_several_bins);
}
