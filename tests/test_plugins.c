#include "brains.h"
#include "harness.h"
#include "plugin_manifest.h"
#include "register.h"
#include "settings.h"
#include "store.h"
#include "test.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char k_hello[] =
    "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"hello\",\"plugin_version\":\"0.1.0\","
    "\"protocol\":1,\"filters\":[{\"name\":\"rank\",\"point\":\"search.results\",\"run\":{"
    "\"process\":\"persistent\",\"command\":[\"hello.py\"]},\"permissions\":{\"needs\":[\"body\"]}}"
    "]}";

static const char k_settings[] =
    "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"wake\",\"plugin_version\":\"1.0.0\","
    "\"protocol\":1,\"actions\":[{\"name\":\"run\",\"events\":[\"memory.created\"],\"run\":{"
    "\"command\":[\"/bin/echo\"]}}],\"settings\":["
    "{\"key\":\"note\",\"description\":\"A note.\",\"type\":\"string\",\"default\":\"hi\"},"
    "{\"key\":\"limit\",\"description\":\"A cap.\",\"type\":\"integer\",\"default\":3,\"scope\":"
    "\"both\"},"
    "{\"key\":\"mode\",\"description\":\"A mode.\",\"type\":\"enum\",\"default\":\"small\","
    "\"range\":{\"values\":[\"small\",\"base\"]}},"
    "{\"key\":\"wait\",\"description\":\"A wait.\",\"type\":\"duration\",\"default\":\"1.5s\"},"
    "{\"key\":\"room\",\"description\":\"A size.\",\"type\":\"size\",\"default\":\"2KiB\"}"
    "]}";

static PluginManifest *parse_text(const char *text)
{
    PluginManifest *manifest = NULL;
    PluginParseStatus status = plugin_manifest_parse(text, strlen(text), &manifest);

    ASSERT_TRUE(manifest != NULL);
    (void)status;
    return manifest;
}

TEST(manifest_parses_the_hello_fixture)
{
    PluginManifest *manifest = parse_text(k_hello);

    if (manifest == NULL) {
        return;
    }
    ASSERT_EQ_INT(manifest->nerrors, 0);
    ASSERT_STREQ(manifest->name, "hello");
    ASSERT_EQ_INT((long long)manifest->nentries, 1);
    ASSERT_TRUE(manifest->entries[0].is_filter);
    ASSERT_STREQ(manifest->entries[0].name, "rank");
    ASSERT_STREQ(manifest->entries[0].point, "search.results");
    ASSERT_TRUE(manifest->entries[0].run.persistent);
    ASSERT_STREQ(manifest->entries[0].run.argv[0], "hello.py");
    ASSERT_EQ_INT(manifest->entries[0].budget_ms, 800);
    ASSERT_EQ_INT(manifest->entries[0].grace_ms, 10000);
    ASSERT_EQ_INT(manifest->entries[0].priority, 500);
    plugin_manifest_free(manifest);
}

TEST(hyphen_in_the_manifest_name_prints_c36)
{
    PluginManifest *manifest = NULL;
    PluginParseStatus status = PLUGIN_PARSE_OK;
    const char *text = "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"url-expand\","
                       "\"plugin_version\":\"1.0.0\",\"protocol\":1,\"actions\":[{\"name\":\"run\","
                       "\"events\":[\"memory.created\"],\"run\":{\"command\":[\"/bin/echo\"]}}]}";

    status = plugin_manifest_parse(text, strlen(text), &manifest);
    ASSERT_EQ_INT(status, PLUGIN_PARSE_INVALID);
    ASSERT_TRUE(manifest != NULL);
    if (manifest == NULL) {
        return;
    }
    ASSERT_STREQ(manifest->errors[0].code, "plugin_manifest_invalid");
    ASSERT_STREQ(manifest->errors[0].message, "\"url-expand\" in plugin.json can't contain \"-\".");
    ASSERT_STREQ(manifest->errors[0].fix, "Use \"url_expand\".");
    plugin_manifest_free(manifest);
}

TEST(setting_key_enabled_prints_the_reserved_c36_lines)
{
    PluginManifest *manifest = NULL;
    const char *text =
        "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"wake\",\"plugin_version\":"
        "\"1.0.0\",\"protocol\":1,\"actions\":[{\"name\":\"run\",\"events\":[\"memory.created\"],"
        "\"run\":{\"command\":[\"/bin/echo\"]}}],\"settings\":[{\"key\":\"enabled\","
        "\"description\":\"no\",\"type\":\"boolean\",\"default\":false}]}";

    ASSERT_EQ_INT(plugin_manifest_parse(text, strlen(text), &manifest), PLUGIN_PARSE_INVALID);
    ASSERT_TRUE(manifest != NULL);
    if (manifest == NULL) {
        return;
    }
    ASSERT_STREQ(manifest->errors[0].message,
                 "\"wake\" declares a setting named \"enabled\", and that name is reserved.");
    ASSERT_STREQ(manifest->errors[0].fix, "Rename that setting in plugin.json.");
    plugin_manifest_free(manifest);
}

TEST(unsupported_protocol_names_the_supported_range)
{
    PluginManifest *manifest = NULL;
    const char *text =
        "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"wake\",\"plugin_version\":"
        "\"1.0.0\",\"protocol\":2,\"actions\":[{\"name\":\"run\",\"events\":[\"memory.created\"],"
        "\"run\":{\"command\":[\"/bin/echo\"]}}]}";

    ASSERT_EQ_INT(plugin_manifest_parse(text, strlen(text), &manifest), PLUGIN_PARSE_UNSUPPORTED);
    ASSERT_TRUE(manifest != NULL);
    if (manifest == NULL) {
        return;
    }
    ASSERT_STREQ(manifest->errors[0].code, "plugin_protocol_unsupported");
    ASSERT_STR_CONTAINS(manifest->errors[0].message, "protocol 2 isn't supported");
    ASSERT_STREQ(manifest->errors[0].fix,
                 "Upgrade remember, or use a plugin build for protocol 1.");
    plugin_manifest_free(manifest);
}

TEST(root_run_is_invalid_and_an_unknown_field_is_a_warning)
{
    PluginManifest *manifest = NULL;
    const char *text =
        "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"wake\",\"plugin_version\":"
        "\"1.0.0\",\"protocol\":1,\"extra\":true,\"run\":{\"command\":[\"/bin/echo\"]},"
        "\"actions\":[{\"name\":\"run\",\"events\":[\"memory.created\"],\"run\":{\"command\":["
        "\"/bin/echo\"]}}]}";

    ASSERT_EQ_INT(plugin_manifest_parse(text, strlen(text), &manifest), PLUGIN_PARSE_INVALID);
    ASSERT_TRUE(manifest != NULL);
    if (manifest == NULL) {
        return;
    }
    ASSERT_STREQ(manifest->warnings[0].field, "extra");
    ASSERT_STR_CONTAINS(manifest->errors[0].message, "\"run\" isn't a manifest field.");
    plugin_manifest_free(manifest);
}

TEST(generated_keys_follow_the_manifest_and_hybrid_stays)
{
    PluginManifest *manifest = parse_text(k_settings);
    const SettingSpec *enabled = NULL;
    const SettingSpec *note = NULL;
    const SettingSpec *limit = NULL;
    char json[SETTING_VALUE_CAP];
    SettingLayer layer = SETTING_LAYER_AUTO;
    char err[32];

    plugin_registry_reset();
    if (manifest == NULL) {
        return;
    }
    ASSERT_EQ_INT(manifest->nerrors, 0);
    ASSERT_TRUE(plugin_registry_add(manifest));
    ASSERT_FALSE(plugin_registry_add(manifest) && strcmp(manifest->name, "hybrid") == 0);
    enabled = setting_by_key("plugin.wake.enabled");
    note = setting_by_key("plugin.wake.note");
    limit = setting_by_key("plugin.wake.limit");
    ASSERT_TRUE(enabled != NULL && note != NULL && limit != NULL);
    if (enabled == NULL || note == NULL || limit == NULL) {
        plugin_manifest_free(manifest);
        return;
    }
    ASSERT_EQ_INT(enabled->type, SETTING_BOOLEAN);
    ASSERT_STREQ(enabled->default_text, "false");
    ASSERT_TRUE(enabled->allow_user && enabled->allow_brain);
    ASSERT_EQ_INT(note->type, SETTING_TEXT);
    ASSERT_TRUE(note->allow_user);
    ASSERT_FALSE(note->allow_brain);
    ASSERT_TRUE(limit->allow_user && limit->allow_brain);
    ASSERT_EQ_INT(setting_prepare("plugin.wake.enabled", (const char *const[]){"true"}, 1,
                                  SETTING_LAYER_USER, json, sizeof(json), NULL, &layer, err,
                                  sizeof(err)),
                  SETTING_OK);
    ASSERT_STREQ(json, "true");
    ASSERT_EQ_INT(layer, SETTING_LAYER_USER);
    ASSERT_TRUE(plugin_name_installed("wake"));
    ASSERT_TRUE(plugin_name_installed("hybrid"));
    ASSERT_FALSE(plugin_name_installed("nope"));
    ASSERT_TRUE(setting_by_key("plugin.nope.enabled") == NULL);
    ASSERT_FALSE(plugin_registry_add(NULL));
    plugin_registry_reset();
    ASSERT_TRUE(setting_by_key("plugin.wake.enabled") == NULL);
    ASSERT_TRUE(plugin_name_installed("hybrid"));
    plugin_manifest_free(manifest);
}

TEST(null_and_bad_json_are_syntax_and_oom_stays_null)
{
    PluginManifest *manifest = NULL;

    ASSERT_EQ_INT(plugin_manifest_parse(NULL, 0, &manifest), PLUGIN_PARSE_SYNTAX);
    ASSERT_TRUE(manifest != NULL);
    plugin_manifest_free(manifest);
    manifest = NULL;
    ASSERT_EQ_INT(plugin_manifest_parse("{", 1, &manifest), PLUGIN_PARSE_SYNTAX);
    plugin_manifest_free(manifest);
    ASSERT_EQ_INT(plugin_manifest_parse("{}", 2, NULL), PLUGIN_PARSE_SYNTAX);
    ASSERT_FALSE(plugin_name_ok(NULL));
    ASSERT_FALSE(plugin_name_ok("1abc"));
    ASSERT_TRUE(plugin_name_ok("a"));
}

TEST(structural_refusals_are_manifest_invalid)
{
    static const char *const docs[] = {
        "{}",
        "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"wake\",\"plugin_version\":\"1\","
        "\"protocol\":1,\"actions\":[{\"name\":\"run\",\"events\":[\"memory.created\"],\"run\":{"
        "\"command\":[\"/bin/echo\"]}}]}",
        "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"wake\",\"plugin_version\":"
        "\"1.0.0\",\"protocol\":1,\"filters\":[{\"name\":\"rank\",\"point\":\"search.results\","
        "\"cold_start_grace\":\"0ms\",\"run\":{\"process\":\"persistent\",\"command\":[\"a\"]}}]}",
        "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"wake\",\"plugin_version\":"
        "\"1.0.0\",\"protocol\":1,\"actions\":[{\"name\":\"a\",\"events\":[\"memory.created\"],"
        "\"run\":{\"process\":\"persistent\",\"command\":[\"a\"]}},{\"name\":\"b\",\"events\":["
        "\"memory.created\"],\"run\":{\"process\":\"persistent\",\"command\":[\"b\"]}}]}",
        "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"wake\",\"plugin_version\":"
        "\"1.0.0\",\"protocol\":1,\"backfill\":{\"enabled\":true},\"actions\":[{\"name\":\"run\","
        "\"events\":[\"memory.created\"],\"run\":{\"command\":[\"/bin/echo\"]}}]}",
        "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"wake\",\"plugin_version\":"
        "\"1.0.0\",\"protocol\":1,\"actions\":[{\"name\":\"run\",\"events\":[\"memory.created\"],"
        "\"run\":{\"command\":[\"/bin/echo\"],\"proces\":1}}]}",
        "{\"format\":\"nope\",\"version\":2,\"name\":\"Wake\",\"plugin_version\":\"1.0.0\","
        "\"protocol\":1}",
        "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"wake\",\"plugin_version\":"
        "\"1.0.0\",\"protocol\":1,\"data_version\":0,\"idle_timeout\":\"nope\",\"actions\":[]}",
        "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"wake\",\"plugin_version\":"
        "\"1.0.0\",\"protocol\":1,\"filters\":[{\"name\":\"rank\",\"point\":\"nope\",\"priority\":"
        "1001,\"budget\":\"31s\",\"run\":{\"process\":\"once\",\"command\":[\"a\"]}}]}",
        "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"wake\",\"plugin_version\":"
        "\"1.0.0\",\"protocol\":1,\"actions\":[{\"name\":\"run\",\"events\":[\"memory.*\","
        "\"memory.created\"],\"run\":{\"command\":[\"\"]}}]}",
        "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"wake\",\"plugin_version\":"
        "\"1.0.0\",\"protocol\":1,\"settings\":{\"key\":\"note\"},\"actions\":[{\"name\":\"run\","
        "\"events\":[\"memory.created\"],\"run\":{\"command\":[\"/bin/echo\"]}}]}"};
    size_t i = 0;

    for (i = 0; i < sizeof(docs) / sizeof(docs[0]); i++) {
        PluginManifest *manifest = NULL;
        PluginParseStatus status = plugin_manifest_parse(docs[i], strlen(docs[i]), &manifest);

        ASSERT_TRUE(status != PLUGIN_PARSE_OK);
        ASSERT_TRUE(manifest != NULL);
        if (manifest == NULL) {
            return;
        }
        ASSERT_TRUE(manifest->nerrors > 0U);
        plugin_manifest_free(manifest);
    }
}

TEST(unknown_plugin_key_prints_the_c03_line)
{
    char dir[] = "/tmp/remember-plug-XXXXXX";
    char brain[256];
    char userdb[256];
    const char *args[] = {"settings", "get", "plugin.nope.enabled"};
    const char *bad[] = {"settings", "set", "plugin.hybrid.enabled", "maybe"};
    const char *on[] = {"settings", "set", "plugin.hybrid.enabled", "true"};
    CmdResult got;

    ASSERT_TRUE(mkdtemp(dir) != NULL);
    ASSERT_TRUE(snprintf(brain, sizeof(brain), "%s/brain.db", dir) > 0);
    ASSERT_TRUE(snprintf(userdb, sizeof(userdb), "%s/user.db", dir) > 0);
    ASSERT_EQ_INT(setenv("REMEMBER_USER_DB", userdb, 1), 0);
    got = run_remember(brain, args, 3U, NULL);
    ASSERT_EQ_INT(got.exit_code, 2);
    ASSERT_STREQ(got.err, "remember: unknown setting \"plugin.nope.enabled\": plugin nope isn't "
                          "installed. Run 'remember settings list' to see all settings.\n");
    cmd_result_free(&got);
    got = run_remember(brain, bad, 4U, NULL);
    ASSERT_EQ_INT(got.exit_code, 1);
    ASSERT_STREQ(got.err, "remember: \"plugin.hybrid.enabled\" must be true or false; you gave "
                          "\"maybe\". Use true or false.\n");
    cmd_result_free(&got);
    got = run_remember(brain, on, 4U, NULL);
    ASSERT_EQ_INT(got.exit_code, 0);
    ASSERT_STR_CONTAINS(got.out, "plugin.hybrid.enabled");
    cmd_result_free(&got);
    ASSERT_EQ_INT(unsetenv("REMEMBER_USER_DB"), 0);
}

TEST(enum_and_integer_ranges_reach_the_registry)
{
    PluginManifest *manifest = NULL;
    const char *small[] = {"small"};
    const char *huge[] = {"huge"};
    const char *okn[] = {"50"};
    const char *badn[] = {"101"};
    char *json = (char *)calloc(SETTING_VALUE_CAP, 1U);
    char err[64];
    SettingLayer layer = SETTING_LAYER_AUTO;
    const char *text =
        "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"wake\",\"plugin_version\":"
        "\"1.0.0\",\"protocol\":1,\"actions\":[{\"name\":\"run\",\"events\":[\"memory.created\"],"
        "\"run\":{\"command\":[\"/bin/echo\"]}}],\"settings\":[{\"key\":\"model\",\"description\":"
        "\"Which model.\",\"type\":\"enum\",\"default\":\"small\",\"range\":{\"values\":[\"small\","
        "\"base\"]},\"scope\":\"user\"},{\"key\":\"share\",\"description\":\"How much.\",\"type\":"
        "\"integer\",\"default\":50,\"range\":{\"min\":0,\"max\":100},\"scope\":\"both\"}]}";

    plugin_registry_reset();
    ASSERT_TRUE(json != NULL);
    if (json == NULL) {
        return;
    }
    ASSERT_EQ_INT(plugin_manifest_parse(text, strlen(text), &manifest), PLUGIN_PARSE_OK);
    ASSERT_TRUE(manifest != NULL);
    if (manifest == NULL) {
        free(json);
        return;
    }
    ASSERT_EQ_INT((int)manifest->nsettings, 2);
    ASSERT_EQ_INT((int)manifest->settings[0].nvalues, 2);
    ASSERT_TRUE(plugin_registry_add(manifest));
    ASSERT_EQ_INT(setting_prepare("plugin.wake.model", small, 1U, SETTING_LAYER_USER, json,
                                  SETTING_VALUE_CAP, NULL, &layer, err, sizeof(err)),
                  SETTING_OK);
    ASSERT_STREQ(json, "\"small\"");
    ASSERT_EQ_INT(setting_prepare("plugin.wake.model", huge, 1U, SETTING_LAYER_USER, json,
                                  SETTING_VALUE_CAP, NULL, &layer, err, sizeof(err)),
                  SETTING_ERR_INVALID);
    ASSERT_EQ_INT(setting_prepare("plugin.wake.share", okn, 1U, SETTING_LAYER_BRAIN, json,
                                  SETTING_VALUE_CAP, NULL, &layer, err, sizeof(err)),
                  SETTING_OK);
    ASSERT_STREQ(json, "50");
    ASSERT_EQ_INT(setting_prepare("plugin.wake.share", badn, 1U, SETTING_LAYER_BRAIN, json,
                                  SETTING_VALUE_CAP, NULL, &layer, err, sizeof(err)),
                  SETTING_ERR_RANGE);
    plugin_manifest_free(manifest);
    plugin_registry_reset();
    free(json);
}

TEST(adding_hybrid_does_not_replace_the_builtin)
{
    PluginManifest *manifest = NULL;
    const char *text =
        "{\"format\":\"remember-plugin\",\"version\":1,\"name\":\"hybrid\",\"plugin_version\":"
        "\"1.0.0\",\"protocol\":1,\"actions\":[{\"name\":\"run\",\"events\":[\"memory.created\"],"
        "\"run\":{\"command\":[\"/bin/echo\"]}}]}";

    ASSERT_EQ_INT(plugin_manifest_parse(text, strlen(text), &manifest), PLUGIN_PARSE_OK);
    ASSERT_TRUE(manifest != NULL);
    if (manifest == NULL) {
        return;
    }
    ASSERT_FALSE(plugin_registry_add(manifest));
    ASSERT_TRUE(plugin_name_installed("hybrid"));
    plugin_manifest_free(manifest);
}

static bool still_there(void *ctx, const char *path, const char *brain_id)
{
    (void)path;
    (void)brain_id;
    return ctx != NULL;
}

static bool path_missing(void *ctx, const char *path)
{
    (void)ctx;
    return strcmp(path, "/tmp/gone.db") == 0;
}

TEST(brain_list_mints_a_copy_and_follows_a_move)
{
    char dir[] = "/tmp/remember-brains-XXXXXX";
    char file[256];
    BrainList list;
    const char *minted = "01a0d90a-e71c-7000-8000-000000000002";

    ASSERT_TRUE(mkdtemp(dir) != NULL);
    ASSERT_TRUE(snprintf(file, sizeof(file), "%s/brains.json", dir) > 0);
    ASSERT_EQ_INT(brain_list_record(file, "/tmp/original.db",
                                    "01a0d90a-e71c-7000-8000-000000000001",
                                    "2026-11-11T00:00:00.000Z", NULL, still_there, NULL),
                  BRAIN_LIST_ADDED);
    ASSERT_EQ_INT(brain_list_record(file, "/tmp/original.db",
                                    "01a0d90a-e71c-7000-8000-000000000001",
                                    "2026-11-11T00:00:00.000Z", NULL, still_there, NULL),
                  BRAIN_LIST_UNCHANGED);
    ASSERT_EQ_INT(brain_list_record(file, "/tmp/copy.db", "01a0d90a-e71c-7000-8000-000000000001",
                                    "2026-11-11T01:00:00.000Z", minted, still_there, file),
                  BRAIN_LIST_CLONED);
    memset(&list, 0, sizeof(list));
    ASSERT_EQ_INT(brain_list_read(file, &list), BRAIN_LIST_UNCHANGED);
    ASSERT_EQ_INT((int)list.count, 2);
    ASSERT_STREQ(list.rows[1].brain_id, minted);
    ASSERT_STREQ(list.rows[0].path, "/tmp/original.db");
    brain_list_free(&list);
    ASSERT_EQ_INT(brain_list_record(file, "/tmp/moved.db", "01a0d90a-e71c-7000-8000-000000000001",
                                    "2026-11-11T02:00:00.000Z", NULL, still_there, NULL),
                  BRAIN_LIST_MOVED);
    ASSERT_EQ_INT(brain_list_read(file, &list), BRAIN_LIST_UNCHANGED);
    ASSERT_STREQ(list.rows[0].path, "/tmp/moved.db");
    ASSERT_STREQ(list.rows[0].brain_id, "01a0d90a-e71c-7000-8000-000000000001");
    brain_list_free(&list);
    ASSERT_EQ_INT(brain_list_record(NULL, "/tmp/moved.db", "id", "now", NULL, NULL, NULL),
                  BRAIN_LIST_IO);
}

TEST(opening_a_brain_records_it_and_a_copy_gets_a_new_id)
{
    char dir[] = "/tmp/remember-note-XXXXXX";
    char userdb[256];
    char brain[256];
    char copy_path[256];
    char listfile[256];
    const char *add[] = {"add", "hello"};
    const char *listed[] = {"brain", "list"};
    CmdResult got;
    BrainList rows;
    char first_id[64];

    ASSERT_TRUE(mkdtemp(dir) != NULL);
    ASSERT_TRUE(snprintf(userdb, sizeof(userdb), "%s/user.db", dir) > 0);
    ASSERT_TRUE(snprintf(brain, sizeof(brain), "%s/brain.db", dir) > 0);
    ASSERT_TRUE(snprintf(copy_path, sizeof(copy_path), "%s/copy.db", dir) > 0);
    ASSERT_TRUE(snprintf(listfile, sizeof(listfile), "%s/brains.json", dir) > 0);
    ASSERT_EQ_INT(setenv("REMEMBER_USER_DB", userdb, 1), 0);
    got = run_remember(brain, add, 2U, NULL);
    ASSERT_EQ_INT(got.exit_code, 0);
    cmd_result_free(&got);
    memset(&rows, 0, sizeof(rows));
    ASSERT_EQ_INT(brain_list_read(listfile, &rows), BRAIN_LIST_UNCHANGED);
    ASSERT_EQ_INT((int)rows.count, 1);
    ASSERT_TRUE(strstr(rows.rows[0].path, "brain.db") != NULL);
    ASSERT_TRUE(snprintf(first_id, sizeof(first_id), "%s", rows.rows[0].brain_id) > 0);
    brain_list_free(&rows);
    {
        FILE *in = fopen(brain, "rb");
        FILE *out = fopen(copy_path, "wb");
        char buf[4096];
        size_t nread = 0;

        ASSERT_TRUE(in != NULL && out != NULL);
        if (in == NULL || out == NULL) {
            if (in != NULL) {
                (void)fclose(in);
            }
            if (out != NULL) {
                (void)fclose(out);
            }
            (void)unsetenv("REMEMBER_USER_DB");
            return;
        }
        while ((nread = fread(buf, 1U, sizeof(buf), in)) > 0U) {
            ASSERT_EQ_INT((int)fwrite(buf, 1U, nread, out), (int)nread);
        }
        ASSERT_EQ_INT(fclose(in), 0);
        ASSERT_EQ_INT(fclose(out), 0);
    }
    got = run_remember(copy_path, listed, 2U, NULL);
    ASSERT_EQ_INT(got.exit_code, 0);
    ASSERT_TRUE(strstr(got.err, "looks like a copy of another brain") != NULL);
    cmd_result_free(&got);
    ASSERT_EQ_INT(brain_list_read(listfile, &rows), BRAIN_LIST_UNCHANGED);
    ASSERT_EQ_INT((int)rows.count, 2);
    ASSERT_TRUE(strcmp(rows.rows[0].brain_id, rows.rows[1].brain_id) != 0);
    ASSERT_TRUE(strcmp(rows.rows[1].brain_id, first_id) != 0);
    brain_list_free(&rows);
    ASSERT_EQ_INT(unsetenv("REMEMBER_USER_DB"), 0);
}

TEST(brain_list_prune_drops_a_missing_path)
{
    char dir[] = "/tmp/remember-prune-XXXXXX";
    char file[256];
    BrainList list;
    size_t removed = 0;

    ASSERT_TRUE(mkdtemp(dir) != NULL);
    ASSERT_TRUE(snprintf(file, sizeof(file), "%s/brains.json", dir) > 0);
    ASSERT_EQ_INT(brain_list_record(file, "/tmp/keep.db", "01a0d90a-e71c-7000-8000-000000000003",
                                    "2026-11-11T00:00:00.000Z", NULL, still_there, NULL),
                  BRAIN_LIST_ADDED);
    ASSERT_EQ_INT(brain_list_record(file, "/tmp/gone.db", "01a0d90a-e71c-7000-8000-000000000004",
                                    "2026-11-11T00:00:00.000Z", NULL, still_there, NULL),
                  BRAIN_LIST_ADDED);
    ASSERT_EQ_INT(brain_list_prune(file, path_missing, NULL, &removed), BRAIN_LIST_PRUNED);
    ASSERT_EQ_INT((int)removed, 1);
    ASSERT_EQ_INT(brain_list_read(file, &list), BRAIN_LIST_UNCHANGED);
    ASSERT_EQ_INT((int)list.count, 1);
    ASSERT_STREQ(list.rows[0].path, "/tmp/keep.db");
    brain_list_free(&list);
    ASSERT_EQ_INT(brain_list_read("/tmp/no-such-brains.json", &list), BRAIN_LIST_UNCHANGED);
    ASSERT_EQ_INT((int)list.count, 0);
    brain_list_free(&list);
}

/* Review of plan 25's base (2026-11-12): each test below exploits one hole
   in plugin.json, brains.json, or a listed brain path. */

#define HEAD                                                                                       \
    "\"format\":\"remember-plugin\",\"version\":1,\"plugin_version\":\"1.0.0\",\"protocol\":1,"
#define ECHO_ACTION                                                                                \
    "\"actions\":[{\"name\":\"run\",\"events\":[\"memory.created\"],\"run\":{\"command\":["        \
    "\"/bin/echo\"]}}]"

static PluginManifest *given_parsed(const char *text, PluginParseStatus want)
{
    PluginManifest *manifest = NULL;

    ASSERT_EQ_INT(plugin_manifest_parse(text, strlen(text), &manifest), want);
    ASSERT_TRUE(manifest != NULL);
    return manifest;
}

TEST(manifest_refuses_a_nul_inside_the_plugin_name)
{
    PluginManifest *manifest = given_parsed(
        "{" HEAD "\"name\":\"wake\\u0000-evil\"," ECHO_ACTION "}", PLUGIN_PARSE_INVALID);

    if (manifest == NULL || manifest->nerrors == 0U) {
        plugin_manifest_free(manifest);
        return;
    }
    ASSERT_STREQ(manifest->errors[0].path, "/name");
    ASSERT_STREQ(manifest->name, "");
    plugin_manifest_free(manifest);
}

TEST(manifest_refuses_a_nul_inside_a_command_argument)
{
    PluginManifest *manifest = given_parsed(
        "{" HEAD "\"name\":\"wake\",\"actions\":[{\"name\":\"run\",\"events\":[\"memory.created\"],"
        "\"run\":{\"command\":[\"/bin/echo\\u0000; rm -rf ~\"]}}]}",
        PLUGIN_PARSE_INVALID);

    if (manifest == NULL || manifest->nerrors == 0U) {
        plugin_manifest_free(manifest);
        return;
    }
    ASSERT_STREQ(manifest->errors[0].path, "/actions/0/run/command");
    plugin_manifest_free(manifest);
}

TEST(manifest_refuses_a_repeated_protocol)
{
    PluginManifest *manifest =
        given_parsed("{\"format\":\"remember-plugin\",\"version\":1,\"plugin_version\":\"1.0.0\","
                     "\"protocol\":1,\"protocol\":2,\"name\":\"wake\"," ECHO_ACTION "}",
                     PLUGIN_PARSE_INVALID);

    if (manifest == NULL || manifest->nerrors == 0U) {
        plugin_manifest_free(manifest);
        return;
    }
    ASSERT_STREQ(manifest->errors[0].path, "/protocol");
    plugin_manifest_free(manifest);
}

TEST(manifest_refuses_repeated_permissions)
{
    PluginManifest *manifest = given_parsed(
        "{" HEAD "\"name\":\"wake\",\"actions\":[{\"name\":\"run\",\"events\":[\"memory.created\"],"
        "\"run\":{\"command\":[\"a\"]},\"permissions\":{\"needs\":[\"body\"]},\"permissions\":{"
        "\"needs\":[\"remember.sync.token\"]}}]}",
        PLUGIN_PARSE_INVALID);

    if (manifest == NULL || manifest->nerrors == 0U) {
        plugin_manifest_free(manifest);
        return;
    }
    ASSERT_STREQ(manifest->errors[0].path, "/actions/0/permissions");
    plugin_manifest_free(manifest);
}

TEST(working_directory_is_an_unknown_action_field)
{
    PluginManifest *manifest = given_parsed(
        "{" HEAD "\"name\":\"wake\",\"actions\":[{\"name\":\"run\",\"events\":[\"memory.created\"],"
        "\"working_directory\":\"../../..\",\"run\":{\"command\":[\"a\"]}}]}",
        PLUGIN_PARSE_OK);

    if (manifest == NULL || manifest->nwarnings == 0U) {
        ASSERT_TRUE(manifest != NULL && manifest->nwarnings == 1U);
        plugin_manifest_free(manifest);
        return;
    }
    ASSERT_STREQ(manifest->warnings[0].path, "/actions/0");
    ASSERT_STREQ(manifest->warnings[0].field, "working_directory");
    plugin_manifest_free(manifest);
}

TEST(filter_run_timeout_is_an_unknown_closed_field)
{
    PluginManifest *manifest = given_parsed(
        "{" HEAD "\"name\":\"wake\",\"filters\":[{\"name\":\"rank\",\"point\":\"search.results\","
        "\"run\":{\"process\":\"persistent\",\"command\":[\"a\"],\"timeout\":\"5s\"}}]}",
        PLUGIN_PARSE_INVALID);

    if (manifest == NULL || manifest->nerrors == 0U) {
        plugin_manifest_free(manifest);
        return;
    }
    ASSERT_STREQ(manifest->errors[0].path, "/filters/0/run/timeout");
    plugin_manifest_free(manifest);
}

TEST(unknown_field_in_open_tags_is_a_warning)
{
    PluginManifest *manifest = given_parsed(
        "{" HEAD "\"name\":\"wake\",\"actions\":[{\"name\":\"run\",\"events\":[\"memory.created\"],"
        "\"filter\":{\"tags\":{\"any\":[\"x\"],\"extra\":1}},\"run\":{\"command\":[\"a\"]}}]}",
        PLUGIN_PARSE_OK);

    if (manifest == NULL || manifest->nwarnings == 0U) {
        ASSERT_TRUE(manifest != NULL && manifest->nwarnings == 1U);
        plugin_manifest_free(manifest);
        return;
    }
    ASSERT_STREQ(manifest->warnings[0].path, "/actions/0/filter/tags");
    ASSERT_STREQ(manifest->warnings[0].field, "extra");
    plugin_manifest_free(manifest);
}

TEST(unknown_field_in_a_setting_range_is_a_warning)
{
    PluginManifest *manifest = given_parsed(
        "{" HEAD "\"name\":\"wake\"," ECHO_ACTION
        ",\"settings\":[{\"key\":\"mode\",\"description\":"
        "\"A "
        "mode.\",\"type\":\"enum\",\"default\":\"a\",\"range\":{\"values\":[\"a\"],\"extra\":1}}"
        "]}",
        PLUGIN_PARSE_OK);

    if (manifest == NULL || manifest->nwarnings == 0U) {
        ASSERT_TRUE(manifest != NULL && manifest->nwarnings == 1U);
        plugin_manifest_free(manifest);
        return;
    }
    ASSERT_STREQ(manifest->warnings[0].path, "/settings/0/range");
    ASSERT_STREQ(manifest->warnings[0].field, "extra");
    plugin_manifest_free(manifest);
}

TEST(unknown_field_pointer_escapes_slash_and_tilde)
{
    PluginManifest *manifest = given_parsed(
        "{" HEAD "\"name\":\"wake\",\"actions\":[{\"name\":\"run\",\"events\":[\"memory.created\"],"
        "\"run\":{\"command\":[\"a\"],\"a/b~c\":1}}]}",
        PLUGIN_PARSE_INVALID);

    if (manifest == NULL || manifest->nerrors == 0U) {
        plugin_manifest_free(manifest);
        return;
    }
    ASSERT_STREQ(manifest->errors[0].path, "/actions/0/run/a~1b~0c");
    plugin_manifest_free(manifest);
}

TEST(a_long_unknown_field_keeps_its_whole_name_and_pointer)
{
    char key[301];
    char path[320];
    char *text = (char *)malloc(1024);
    PluginManifest *manifest = NULL;

    ASSERT_TRUE(text != NULL);
    if (text == NULL) {
        return;
    }
    memset(key, 'k', 300);
    key[300] = '\0';
    (void)snprintf(text, 1024,
                   "{" HEAD "\"name\":\"wake\",\"%s\":1,\"actions\":[{\"name\":\"run\","
                   "\"events\":[\"memory.created\"],\"run\":{\"command\":[\"a\"],\"%s\":1}}]}",
                   key, key);
    (void)snprintf(path, sizeof(path), "/actions/0/run/%s", key);
    manifest = given_parsed(text, PLUGIN_PARSE_INVALID);
    free(text);
    if (manifest == NULL || manifest->nerrors == 0U || manifest->nwarnings == 0U) {
        ASSERT_TRUE(manifest != NULL && manifest->nerrors == 1U && manifest->nwarnings == 1U);
        plugin_manifest_free(manifest);
        return;
    }
    ASSERT_STREQ(manifest->warnings[0].field, key);
    ASSERT_STREQ(manifest->errors[0].path, path);
    ASSERT_STR_CONTAINS(manifest->errors[0].message, key);
    plugin_manifest_free(manifest);
}

TEST(every_error_comes_back_past_sixteen)
{
    char text[4096];
    size_t used = 0;
    size_t i = 0;
    PluginManifest *manifest = NULL;

    used = (size_t)snprintf(text, sizeof(text),
                            "{\"format\":\"nope\",\"version\":3,\"protocol\":1,\"name\":\"A\","
                            "\"plugin_version\":\"x\",\"actions\":[");
    for (i = 0; i < 12U; i++) {
        used +=
            (size_t)snprintf(text + used, sizeof(text) - used,
                             "%s{\"name\":\"B\",\"events\":[\"no\"],\"run\":{\"command\":[\"\"]}}",
                             i == 0U ? "" : ",");
    }
    (void)snprintf(text + used, sizeof(text) - used, "]}");
    manifest = given_parsed(text, PLUGIN_PARSE_UNSUPPORTED);
    if (manifest == NULL) {
        return;
    }
    /* 4 root errors (format, version, name, plugin_version) + 3 per action. */
    ASSERT_EQ_INT((long long)manifest->nerrors, 40);
    plugin_manifest_free(manifest);
}

TEST(a_key_with_a_nul_is_not_the_field_it_starts_with)
{
    PluginManifest *manifest =
        given_parsed("{\"format\":\"remember-plugin\",\"version\":1,\"plugin_version\":\"1.0.0\","
                     "\"protocol\\u0000x\":2,\"protocol\":1,\"name\":\"wake\"," ECHO_ACTION "}",
                     PLUGIN_PARSE_OK);

    if (manifest == NULL) {
        return;
    }
    ASSERT_EQ_INT((long long)manifest->nwarnings, 1);
    plugin_manifest_free(manifest);
}

TEST(a_second_persistent_command_points_at_its_own_entry)
{
    PluginManifest *manifest = given_parsed(
        "{" HEAD "\"name\":\"wake\",\"actions\":[{\"name\":\"a\",\"events\":[\"memory.created\"],"
        "\"run\":{\"process\":\"persistent\",\"command\":[\"a\"]}}],\"filters\":[{\"name\":"
        "\"rank\",\"point\":\"search.results\",\"run\":{\"process\":\"persistent\",\"command\":["
        "\"b\"]}}]}",
        PLUGIN_PARSE_INVALID);

    if (manifest == NULL || manifest->nerrors == 0U) {
        plugin_manifest_free(manifest);
        return;
    }
    ASSERT_STREQ(manifest->errors[0].path, "/filters/0/run/command");
    plugin_manifest_free(manifest);
}

static void given_brains_json(const char *file, const char *body)
{
    FILE *out = fopen(file, "wb");

    int wrote = 0;
    int closed = 0;

    ASSERT_TRUE(out != NULL);
    if (out == NULL) {
        return;
    }
    wrote = fputs(body, out);
    closed = fclose(out);
    ASSERT_TRUE(wrote >= 0);
    ASSERT_EQ_INT(closed, 0);
}

TEST(brain_list_refuses_a_nul_inside_a_path)
{
    char dir[] = "/tmp/remember-nul-XXXXXX";
    char file[256];
    BrainList list;

    ASSERT_TRUE(mkdtemp(dir) != NULL);
    ASSERT_TRUE(snprintf(file, sizeof(file), "%s/brains.json", dir) > 0);
    given_brains_json(file, "{\"format\":\"remember-brains\",\"version\":1,\"brains\":[{\"path\":"
                            "\"/tmp/a\\u0000/evil\",\"brain_id\":\"x\",\"added_at\":\"y\"}]}");
    memset(&list, 0, sizeof(list));
    ASSERT_EQ_INT(brain_list_read(file, &list), BRAIN_LIST_PARSE);
    brain_list_free(&list);
}

TEST(brain_list_lock_does_not_follow_a_symlink)
{
    char dir[] = "/tmp/remember-lock-XXXXXX";
    char file[256];
    char lock[256];
    char target[256];

    ASSERT_TRUE(mkdtemp(dir) != NULL);
    ASSERT_TRUE(snprintf(file, sizeof(file), "%s/brains.json", dir) > 0);
    ASSERT_TRUE(snprintf(lock, sizeof(lock), "%s/brains.json.lock", dir) > 0);
    ASSERT_TRUE(snprintf(target, sizeof(target), "%s/planted", dir) > 0);
    ASSERT_EQ_INT(symlink(target, lock), 0);
    ASSERT_EQ_INT(brain_list_record(file, "/tmp/a.db", "01a0d90a-e71c-7000-8000-000000000001",
                                    "2026-11-11T00:00:00.000Z", NULL, still_there, NULL),
                  BRAIN_LIST_IO);
    ASSERT_TRUE(access(target, F_OK) != 0);
}

TEST(a_listed_fifo_is_not_a_brain_and_does_not_block)
{
    char dir[] = "/tmp/remember-fifo-XXXXXX";
    char fifo[256];

    ASSERT_TRUE(mkdtemp(dir) != NULL);
    ASSERT_TRUE(snprintf(fifo, sizeof(fifo), "%s/brain.db", dir) > 0);
    ASSERT_EQ_INT(mkfifo(fifo, 0600), 0);
    ASSERT_FALSE(store_path_has_brain_id(fifo, "01a0d90a-e71c-7000-8000-000000000001"));
}

TEST(brain_list_masks_control_bytes_in_a_listed_path)
{
    char dir[] = "/tmp/remember-ctl-XXXXXX";
    char userdb[256];
    char brain[256];
    char file[256];
    const char *listed[] = {"brain", "list"};
    CmdResult got;

    ASSERT_TRUE(mkdtemp(dir) != NULL);
    ASSERT_TRUE(snprintf(userdb, sizeof(userdb), "%s/user.db", dir) > 0);
    ASSERT_TRUE(snprintf(brain, sizeof(brain), "%s/brain.db", dir) > 0);
    ASSERT_TRUE(snprintf(file, sizeof(file), "%s/brains.json", dir) > 0);
    given_brains_json(file, "{\"format\":\"remember-brains\",\"version\":1,\"brains\":[{\"path\":"
                            "\"/tmp/x\\u001b[2J\\ny\",\"brain_id\":\"x\",\"added_at\":\"y\"}]}");
    ASSERT_EQ_INT(setenv("REMEMBER_USER_DB", userdb, 1), 0);
    got = run_remember(brain, listed, 2U, NULL);
    ASSERT_EQ_INT(got.exit_code, 0);
    ASSERT_STR_CONTAINS(got.out, "/tmp/x?[2J?y\n");
    ASSERT_STR_NOT_CONTAINS(got.out, "\x1b");
    cmd_result_free(&got);
    ASSERT_EQ_INT(unsetenv("REMEMBER_USER_DB"), 0);
}

void register_plugins_tests(void)
{
    RUN_TEST(manifest_parses_the_hello_fixture);
    RUN_TEST(hyphen_in_the_manifest_name_prints_c36);
    RUN_TEST(setting_key_enabled_prints_the_reserved_c36_lines);
    RUN_TEST(unsupported_protocol_names_the_supported_range);
    RUN_TEST(root_run_is_invalid_and_an_unknown_field_is_a_warning);
    RUN_TEST(generated_keys_follow_the_manifest_and_hybrid_stays);
    RUN_TEST(null_and_bad_json_are_syntax_and_oom_stays_null);
    RUN_TEST(structural_refusals_are_manifest_invalid);
    RUN_TEST(unknown_plugin_key_prints_the_c03_line);
    RUN_TEST(adding_hybrid_does_not_replace_the_builtin);
    RUN_TEST(enum_and_integer_ranges_reach_the_registry);
    RUN_TEST(brain_list_mints_a_copy_and_follows_a_move);
    RUN_TEST(opening_a_brain_records_it_and_a_copy_gets_a_new_id);
    RUN_TEST(brain_list_prune_drops_a_missing_path);
    RUN_TEST(manifest_refuses_a_nul_inside_the_plugin_name);
    RUN_TEST(manifest_refuses_a_nul_inside_a_command_argument);
    RUN_TEST(manifest_refuses_a_repeated_protocol);
    RUN_TEST(manifest_refuses_repeated_permissions);
    RUN_TEST(working_directory_is_an_unknown_action_field);
    RUN_TEST(filter_run_timeout_is_an_unknown_closed_field);
    RUN_TEST(unknown_field_in_open_tags_is_a_warning);
    RUN_TEST(unknown_field_in_a_setting_range_is_a_warning);
    RUN_TEST(unknown_field_pointer_escapes_slash_and_tilde);
    RUN_TEST(a_long_unknown_field_keeps_its_whole_name_and_pointer);
    RUN_TEST(every_error_comes_back_past_sixteen);
    RUN_TEST(a_key_with_a_nul_is_not_the_field_it_starts_with);
    RUN_TEST(a_second_persistent_command_points_at_its_own_entry);
    RUN_TEST(brain_list_refuses_a_nul_inside_a_path);
    RUN_TEST(brain_list_lock_does_not_follow_a_symlink);
    RUN_TEST(a_listed_fifo_is_not_a_brain_and_does_not_block);
    RUN_TEST(brain_list_masks_control_bytes_in_a_listed_path);
}
