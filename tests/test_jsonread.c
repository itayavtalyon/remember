#include "jsonread.h"
#include "plugin_manifest.h"
#include "register.h"
#include "test.h"
#include "test_alloc.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/*
 * Pure unit tests for jsonread (plan 23 stage 1, D3, P11). No CLI, no store.
 */

enum { NEST_BUF = (JSONREAD_NESTING_MAX * 2) + 16, UTF8_INVALID = 0xFF };

/* Build "[" * depth + "0" + "]" * depth into buf. Returns byte length. */
static size_t nest_array(char *buf, size_t cap, int depth)
{
    size_t at = 0;
    int i = 0;

    for (i = 0; i < depth; i++) {
        if (at + 1U >= cap) {
            return 0;
        }
        buf[at++] = '[';
    }
    if (at + 1U >= cap) {
        return 0;
    }
    buf[at++] = '0';
    for (i = 0; i < depth; i++) {
        if (at + 1U >= cap) {
            return 0;
        }
        buf[at++] = ']';
    }
    buf[at] = '\0';
    return at;
}

static JsonValue *parse_ok(const char *src)
{
    JsonValue *root = NULL;
    JsonReadStatus st = jsonread_parse(src, strlen(src), &root);

    ASSERT_EQ_INT(st, JSONREAD_OK);
    ASSERT_TRUE(root != NULL);
    return root;
}

static void parse_fails(JsonReadStatus want, const char *src, size_t len)
{
    JsonValue *root = (JsonValue *)(uintptr_t)1;
    JsonReadStatus st = jsonread_parse(src, len, &root);

    ASSERT_EQ_INT(st, want);
    ASSERT_TRUE(root == NULL);
}

TEST(jsonread_accepts_nesting_at_the_named_limit)
{
    char buf[NEST_BUF];
    size_t n = nest_array(buf, sizeof(buf), JSONREAD_NESTING_MAX);
    JsonValue *root = NULL;
    JsonReadStatus st = JSONREAD_ERR_INTERNAL;
    int depth = 0;
    JsonValue *cur = NULL;

    ASSERT_TRUE(n > 0U);
    st = jsonread_parse(buf, n, &root);
    ASSERT_EQ_INT(st, JSONREAD_OK);
    if (root == NULL) {
        return;
    }
    ASSERT_EQ_INT(root->type, JSON_ARRAY);
    ASSERT_EQ_INT(root->line, 1);
    cur = root;
    for (depth = 0; depth < JSONREAD_NESTING_MAX; depth++) {
        ASSERT_EQ_INT(cur->type, JSON_ARRAY);
        ASSERT_EQ_INT((int)cur->u.array.n, 1);
        cur = cur->u.array.items[0];
    }
    ASSERT_EQ_INT(cur->type, JSON_NUMBER);
    ASSERT_STREQ(cur->u.number.bytes, "0");
    jsonread_free(root);
}

TEST(jsonread_rejects_nesting_past_the_named_limit)
{
    char buf[NEST_BUF + 4];
    size_t n = nest_array(buf, sizeof(buf), JSONREAD_NESTING_MAX + 1);

    ASSERT_TRUE(n > 0U);
    parse_fails(JSONREAD_ERR_NESTING, buf, n);
}

TEST(jsonread_rejects_trailing_garbage)
{
    parse_fails(JSONREAD_ERR_SYNTAX, "0 1", 3);
    parse_fails(JSONREAD_ERR_SYNTAX, "truefalse", 9);
    parse_fails(JSONREAD_ERR_SYNTAX, "[]{}", 4);
    parse_fails(JSONREAD_ERR_SYNTAX, "\"a\"x", 4);
}

TEST(jsonread_rejects_nan_and_infinity)
{
    parse_fails(JSONREAD_ERR_SYNTAX, "NaN", 3);
    parse_fails(JSONREAD_ERR_SYNTAX, "Infinity", 8);
    parse_fails(JSONREAD_ERR_SYNTAX, "-Infinity", 9);
    parse_fails(JSONREAD_ERR_SYNTAX, "+1", 2);
}

TEST(jsonread_rejects_invalid_utf8_and_lone_surrogates)
{
    char bad1[] = {'"', (char)UTF8_INVALID, '"'};
    char bad2[] = {'"', (char)0xE0, (char)0x80, (char)0x80, '"'}; /* overlong */
    const char *lone_high = "\"\\uD800\"";
    const char *lone_low = "\"\\uDC00\"";
    const char *bad_pair = "\"\\uD800\\uD800\"";
    const char *ok_pair = "\"\\uD83D\\uDE00\""; /* U+1F600 */
    JsonValue *root = NULL;

    parse_fails(JSONREAD_ERR_UTF8, bad1, sizeof(bad1));
    parse_fails(JSONREAD_ERR_UTF8, bad2, sizeof(bad2));
    parse_fails(JSONREAD_ERR_UTF8, lone_high, strlen(lone_high));
    parse_fails(JSONREAD_ERR_UTF8, lone_low, strlen(lone_low));
    parse_fails(JSONREAD_ERR_UTF8, bad_pair, strlen(bad_pair));
    root = parse_ok(ok_pair);
    if (root == NULL) {
        return;
    }
    ASSERT_EQ_INT(root->type, JSON_STRING);
    ASSERT_EQ_INT((int)root->u.string.len, 4); /* F0 9F 98 80 */
    jsonread_free(root);
}

TEST(jsonread_tracks_the_one_based_line_of_each_value)
{
    JsonValue *root = parse_ok("{\n  \"a\": [\n    true,\n    null\n  ]\n}");
    JsonValue *arr = NULL;

    if (root == NULL) {
        return;
    }
    ASSERT_EQ_INT(root->type, JSON_OBJECT);
    ASSERT_EQ_INT(root->line, 1);
    ASSERT_EQ_INT((int)root->u.object.n, 1);
    ASSERT_STREQ(root->u.object.members[0].key, "a");
    arr = root->u.object.members[0].value;
    ASSERT_EQ_INT(arr->type, JSON_ARRAY);
    ASSERT_EQ_INT(arr->line, 2);
    ASSERT_EQ_INT(arr->u.array.items[0]->line, 3);
    ASSERT_EQ_INT(arr->u.array.items[0]->type, JSON_BOOL);
    ASSERT_TRUE(arr->u.array.items[0]->u.boolean);
    ASSERT_EQ_INT(arr->u.array.items[1]->line, 4);
    ASSERT_EQ_INT(arr->u.array.items[1]->type, JSON_NULL);
    jsonread_free(root);
}

TEST(jsonread_keeps_duplicate_object_members)
{
    JsonValue *root = parse_ok("{\"a\":1,\"a\":2}");

    if (root == NULL) {
        return;
    }
    ASSERT_EQ_INT((int)root->u.object.n, 2);
    ASSERT_STREQ(root->u.object.members[0].value->u.number.bytes, "1");
    ASSERT_STREQ(root->u.object.members[1].value->u.number.bytes, "2");
    jsonread_free(root);
}

TEST(jsonread_parses_numbers_as_raw_text)
{
    JsonValue *root = parse_ok("-12.50e+3");

    if (root == NULL) {
        return;
    }
    ASSERT_EQ_INT(root->type, JSON_NUMBER);
    ASSERT_STREQ(root->u.number.bytes, "-12.50e+3");
    jsonread_free(root);
}

TEST(jsonread_null_out_is_internal)
{
    ASSERT_EQ_INT(jsonread_parse("0", 1, NULL), JSONREAD_ERR_INTERNAL);
}

TEST(jsonread_reports_oom_on_the_first_allocation)
{
    JsonValue *root = (JsonValue *)(uintptr_t)1;
    JsonReadStatus st = JSONREAD_OK;

    test_alloc_fail_after(0);
    st = jsonread_parse("0", 1, &root);
    test_alloc_fail_after(-1);
    ASSERT_EQ_INT(st, JSONREAD_ERR_OOM);
    ASSERT_TRUE(root == NULL);
}

TEST(jsonread_status_string_is_stable)
{
    ASSERT_STREQ(jsonread_status_string(JSONREAD_OK), "ok");
    ASSERT_STREQ(jsonread_status_string(JSONREAD_ERR_SYNTAX), "syntax");
    ASSERT_STREQ(jsonread_status_string(JSONREAD_ERR_UTF8), "utf8");
    ASSERT_STREQ(jsonread_status_string(JSONREAD_ERR_NESTING), "nesting");
    ASSERT_STREQ(jsonread_status_string(JSONREAD_ERR_OOM), "oom");
    ASSERT_STREQ(jsonread_status_string(JSONREAD_ERR_INTERNAL), "internal");
}

/* Plan 25 base review: every heap step of the manifest parser (error and
   warning lists, echoed sentences, pointers, the repeated-key sort) fails
   cleanly. Lives here because this binary has the shared malloc fault hook. */
TEST(plugin_manifest_survives_each_allocation_failure)
{
    static const char doc[] =
        "{\"format\":\"remember-plugin\",\"version\":1,\"plugin_version\":\"1.0.0\","
        "\"protocol\":2,\"name\":\"url-x\",\"x/y\":1,\"x/y\":2,\"actions\":[{\"name\":\"Bad\","
        "\"events\":[\"no\"],\"run\":{\"command\":[\"a\"],\"proces\":1}}]}";
    int n = 0;
    PluginParseStatus st = PLUGIN_PARSE_OOM;
    PluginManifest *man = NULL;

    for (n = 0; n < 400 && st == PLUGIN_PARSE_OOM; n++) {
        man = (PluginManifest *)(uintptr_t)1;
        test_alloc_fail_after(n);
        st = plugin_manifest_parse(doc, sizeof(doc) - 1U, &man);
        test_alloc_fail_after(-1);
        if (st == PLUGIN_PARSE_OOM) {
            ASSERT_TRUE(man == NULL);
        }
    }
    ASSERT_EQ_INT(st, PLUGIN_PARSE_UNSUPPORTED);
    ASSERT_TRUE(man != NULL && man->nerrors == 6U && man->nwarnings == 1U);
    plugin_manifest_free(man);
}

void register_jsonread_tests(void)
{
    RUN_TEST(jsonread_accepts_nesting_at_the_named_limit);
    RUN_TEST(jsonread_rejects_nesting_past_the_named_limit);
    RUN_TEST(jsonread_rejects_trailing_garbage);
    RUN_TEST(jsonread_rejects_nan_and_infinity);
    RUN_TEST(jsonread_rejects_invalid_utf8_and_lone_surrogates);
    RUN_TEST(jsonread_tracks_the_one_based_line_of_each_value);
    RUN_TEST(jsonread_keeps_duplicate_object_members);
    RUN_TEST(jsonread_parses_numbers_as_raw_text);
    RUN_TEST(jsonread_null_out_is_internal);
    RUN_TEST(jsonread_reports_oom_on_the_first_allocation);
    RUN_TEST(jsonread_status_string_is_stable);
    RUN_TEST(plugin_manifest_survives_each_allocation_failure);
}
