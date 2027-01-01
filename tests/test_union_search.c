#include "harness.h"
#include "register.h"
#include "test.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * remember search, union of the prefix part and the raw part (plan 18,
 * 006 E2). Fixture = the 006 Examples.
 */

#define COUNT_OF(a) (sizeof(a) / sizeof((a)[0]))

enum { LONG_QUERY = 10000, NESTED_PARENS = 2000, MANY_TAGS = 60, TAG_LEN = 4 };

static void given_add(const char *db, const char *const *args, size_t nargs)
{
    CmdResult r = run_remember(db, args, nargs, NULL);

    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
}

static char *given_examples(void)
{
    static const char *const books[] = {"add",        "--key", "recs:books",
                                        "--tag",      "recs",  "--tag",
                                        "type:books", "--",    "# Book recommendations"};
    static const char *const dentist[] = {"add", "--tag", "family", "Book the dentist"};
    static const char *const zed[] = {"add", "--key", "pref:editor", "Use Zed"};
    char *db = make_temp_db_path();

    ASSERT_TRUE(db != NULL);
    if (db != NULL) {
        given_add(db, books, COUNT_OF(books));
        given_add(db, dentist, COUNT_OF(dentist));
        given_add(db, zed, COUNT_OF(zed));
    }
    return db;
}

/* Example 5: an unparseable raw part is a JSON warning on exit 0. */
TEST(union_search_unparseable_raw_part_is_a_json_warning)
{
    char *db = given_examples();
    const char *const args[] = {"--json", "search", "foo AND"};
    CmdResult r = run_remember(db, args, COUNT_OF(args), NULL);

    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STREQ(r.err, "");
    ASSERT_STR_CONTAINS(r.out, "]},\"warnings\":[{\"code\":\"raw_query_ignored\",\"message\":"
                               "\"fts5: syntax error near \\\"\\\"\","
                               "\"fix\":\"Check the quotes and operators in your query, or "
                               "search with plain words.\"}]}\n");
    cmd_result_free(&r);
    free(db);
}

/* decision:2026-12-31-remember-search-hyphen-quote-retry: when the raw part does not parse, it is
   tried once more with every hyphenated word quoted ("CA-Q05" reads as a column filter, which
   fails). When the retry parses, the word is found and there is no warning. Otherwise the
   warning stays as before. */
typedef struct {
    const char *db;
    const char *query;
} SearchCall;

static char *search_json(SearchCall call)
{
    const char *db = call.db;
    const char *query = call.query;
    const char *const args[] = {"--json", "search", query};
    CmdResult r = run_remember(db, args, COUNT_OF(args), NULL);
    char *out = NULL;

    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STREQ(r.err, "");
    out = strdup(r.out);
    cmd_result_free(&r);
    return out;
}

TEST(union_search_hyphenated_word_is_found_without_a_warning)
{
    char *db = given_examples();
    static const char *const note[] = {"add", "CA-Q05 is the open question"};
    static const char *const other[] = {"add", "CA-Q06 is another question"};
    char *out = NULL;

    given_add(db, other, COUNT_OF(other));
    given_add(db, note, COUNT_OF(note));
    out = search_json((SearchCall){db, "CA-Q05"});
    ASSERT_STR_CONTAINS(out, "\"count\":1,");
    ASSERT_STR_CONTAINS(out, "\"body\":\"CA-Q05 is the open question\"");
    ASSERT_TRUE(strstr(out, "\"warnings\"") == NULL);
    free(out);
    free(db);
}

/* "sync-key" fails with a syntax error, not "no such column": the retry covers both. */
TEST(union_search_hyphen_before_a_column_name_is_found_without_a_warning)
{
    char *db = given_examples();
    static const char *const note[] = {"add", "sync-key is stored here"};
    char *out = NULL;

    given_add(db, note, COUNT_OF(note));
    out = search_json((SearchCall){db, "sync-key"});
    ASSERT_STR_CONTAINS(out, "\"body\":\"sync-key is stored here\"");
    ASSERT_TRUE(strstr(out, "\"warnings\"") == NULL);
    free(out);
    free(db);
}

/* Explicit syntax is unchanged: the AND stays an AND, the retry quotes only the hyphenated word. */
TEST(union_search_hyphen_retry_keeps_the_and_operator)
{
    char *db = given_examples();
    static const char *const both[] = {"add", "CA-Q05 and cards together"};
    static const char *const one[] = {"add", "CA-Q05 alone"};
    char *out = NULL;

    given_add(db, one, COUNT_OF(one));
    given_add(db, both, COUNT_OF(both));
    out = search_json((SearchCall){db, "CA-Q05 AND together"});
    ASSERT_STR_CONTAINS(out, "\"count\":1,");
    ASSERT_STR_CONTAINS(out, "\"body\":\"CA-Q05 and cards together\"");
    ASSERT_TRUE(strstr(out, "\"warnings\"") == NULL);
    free(out);
    free(db);
}

/* The retried text is longer than the query (two quote bytes per hyphenated word): a long query
   of many hyphenated words must not be cut short, so the word at its end is still found. */
TEST(union_search_hyphen_retry_of_a_long_query_is_not_cut_short)
{
    char *db = given_examples();
    static const char *const note[] = {"add", "zz-last is the word at the end"};
    enum { WORDS = 3000, QUERY_BYTES = (WORDS * 4) + 16 };
    char query[QUERY_BYTES] = "";
    char *out = NULL;

    given_add(db, note, COUNT_OF(note));
    for (int i = 0; i < WORDS; i++) {
        memcpy(query + ((size_t)i * 4U), "a-b ", sizeof("a-b "));
    }
    memcpy(query + ((size_t)WORDS * 4U), "OR zz-last", sizeof("OR zz-last"));
    out = search_json((SearchCall){db, query});
    ASSERT_STR_CONTAINS(out, "\"body\":\"zz-last is the word at the end\"");
    ASSERT_TRUE(strstr(out, "\"warnings\"") == NULL);
    free(out);
    free(db);
}

/* A retry that parses further and then hits the expression-depth limit is still only a warning. */
TEST(union_search_hyphen_retry_that_is_too_deep_is_a_warning)
{
    char *db = given_examples();
    enum { TERMS = 300, QUERY_BYTES = (TERMS * 8) + 8 };
    static const int counts[] = {257, 258, TERMS};
    char query[QUERY_BYTES];

    for (size_t ci = 0U; ci < COUNT_OF(counts); ci++) {
        size_t at = 3U;
        char *out = NULL;

        memcpy(query, "a-b", 4U);
        for (int i = 1; i < counts[ci]; i++) {
            memcpy(query + at, " NOT a-b", sizeof(" NOT a-b"));
            at += sizeof(" NOT a-b") - 1U;
        }
        out = search_json((SearchCall){db, query});
        ASSERT_STR_CONTAINS(out, "raw_query_ignored");
        free(out);
    }
    free(db);
}

/* A failing search with no hyphen warns as before, and so does one whose retry fails too. */
TEST(union_search_warning_stays_when_there_is_no_hyphen_or_the_retry_fails)
{
    char *db = given_examples();
    char *out = search_json((SearchCall){db, "foo AND"});

    ASSERT_STR_CONTAINS(out, "\"code\":\"raw_query_ignored\",\"message\":"
                             "\"fts5: syntax error near \\\"\\\"\"");
    free(out);
    out = search_json((SearchCall){db, "CA-Q05 AND"});
    ASSERT_STR_CONTAINS(out, "\"code\":\"raw_query_ignored\",\"message\":"
                             "\"no such column: Q05\"");
    free(out);
    free(db);
}

/* A NOT sign before a column filter must not be turned into a phrase, which would invert the
   filter: the row whose key is excluded stays excluded. */
TEST(union_search_negated_column_filter_stays_negated)
{
    char *db = given_examples();
    static const char *const note[] = {"add", "--key", "a-b", "text"};
    char *out = NULL;

    given_add(db, note, COUNT_OF(note));
    out = search_json((SearchCall){db, "text - key : a-b"});
    ASSERT_STR_CONTAINS(out, "\"count\":0,");
    free(out);
    free(db);
}

/* A backslash before the hyphen is not an escape in FTS5 (a syntax error): it is kept as it is,
   inside the quotes. */
TEST(union_search_backslash_before_a_hyphen_is_not_an_escape)
{
    char *db = given_examples();
    static const char *const note[] = {"add", "CA-Q05 is the open question"};
    char *out = NULL;

    given_add(db, note, COUNT_OF(note));
    out = search_json((SearchCall){db, "CA\\-Q05"});
    ASSERT_STR_CONTAINS(out, "\"body\":\"CA-Q05 is the open question\"");
    ASSERT_TRUE(strstr(out, "\"warnings\"") == NULL);
    free(out);
    free(db);
}

/* E2 verification / E3.1 / E3.3: no search input fails, and none prints
   the retired "invalid search query". "--" passes -x as text
   (decision:plan18-dash-query-needs-double-dash). */
TEST(union_search_no_input_fails)
{
    static const char *const inputs[] = {
        "C++",
        "\"",
        "recs:books",
        "key:recs",
        "foo AND",
        "a AND",
        "NEAR(",
        "*",
        "-x",
        "(",
        "\xd7\xa1\xd7\xa4\xd7\xa8", /* Hebrew sefer */
        "\xf0\x9f\x93\x9a",         /* U+1F4DA books emoji */
    };
    char *db = given_examples();
    size_t i = 0;

    for (i = 0; i < COUNT_OF(inputs); i++) {
        const char *const args[] = {"search", "--", inputs[i]};
        CmdResult r = run_remember(db, args, COUNT_OF(args), NULL);

        ASSERT_EQ_INT(r.exit_code, 0);
        ASSERT_STR_NOT_CONTAINS(r.err, "invalid search query");
        cmd_result_free(&r);
    }
    free(db);
}

/* E2 verification: a 10,000-character query exits 0. */
TEST(union_search_long_query_succeeds)
{
    char *db = given_examples();
    char *query = (char *)malloc(LONG_QUERY + 1);
    CmdResult r;

    ASSERT_TRUE(query != NULL);
    if (query == NULL) {
        free(db);
        return;
    }
    memset(query, 'a', LONG_QUERY);
    query[LONG_QUERY] = '\0';
    {
        const char *const args[] = {"search", query};
        r = run_remember(db, args, COUNT_OF(args), NULL);
    }
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    free(query);
    free(db);
}

/* D1: FTS5's parser stack overflow is "does not parse", so a warning on exit 0. */
TEST(union_search_deep_nesting_is_a_warning)
{
    char *db = given_examples();
    char query[NESTED_PARENS + 1];
    CmdResult r;

    memset(query, '(', NESTED_PARENS);
    query[NESTED_PARENS] = '\0';
    {
        const char *const args[] = {"--json", "search", query};
        r = run_remember(db, args, COUNT_OF(args), NULL);
    }
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STREQ(r.err, "");
    ASSERT_STR_CONTAINS(r.out, "]},\"warnings\":[{\"code\":\"raw_query_ignored\",\"message\":"
                               "\"fts5: parser stack overflow\",\"fix\":\"Check the quotes and "
                               "operators in your query, or search with plain words.\"}]}\n");
    cmd_result_free(&r);
    free(db);
}

/* D27: invalid UTF-8 in the query is a usage error. */
TEST(union_search_invalid_utf8_is_usage)
{
    char *db = given_examples();
    const char *const args[] = {"--json", "search", "boo\xff"};
    CmdResult r = run_remember(db, args, COUNT_OF(args), NULL);

    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STREQ(r.err, "");
    ASSERT_STREQ(
        r.out,
        "{\"format\":\"remember-message\",\"version\":1,\"type\":\"memory.search.result\",\"e"
        "rror\":{\"code\":\"usage\",\"message\":\"invalid UTF-8 in search query\",\"fix\":\"R"
        "un 'remember search --help' to see how to use it.\",\"retryable\":false}}\n");
    cmd_result_free(&r);
    free(db);
}

/* Example 3: a raw part that parses gives no warning. */
TEST(union_search_parsed_raw_part_has_no_warning)
{
    char *db = given_examples();
    const char *const args[] = {"--json", "search", "book OR zed"};
    CmdResult r = run_remember(db, args, COUNT_OF(args), NULL);

    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STREQ(r.err, "");
    ASSERT_STR_CONTAINS(r.out, "\"total\":3");
    cmd_result_free(&r);
    free(db);
}

/* E2.1: a --facet-limit outside 1..200 is a usage error. */
TEST(union_search_facet_limit_out_of_range_is_usage)
{
    static const char *const values[] = {"0",  "201", "x", "-1", "", "18446744073709551616",
                                         " 5", "+5"};
    char *db = given_examples();
    size_t i = 0;

    for (i = 0; i < COUNT_OF(values); i++) {
        const char *const args[] = {"--json", "search", "--facet-limit", values[i], "boo"};
        CmdResult r = run_remember(db, args, COUNT_OF(args), NULL);

        ASSERT_EQ_INT(r.exit_code, 1);
        ASSERT_STREQ(r.err, "");
        ASSERT_STREQ(
            r.out,
            "{\"format\":\"remember-message\",\"version\":1,\"type\":\"memory.search.result\",\"e"
            "rror\":{\"code\":\"usage\",\"message\":\"invalid --facet-limit (must be 1..200)\",\""
            "fix\":\"Run 'remember search --help' to see how to use it.\",\"retryable\":false}}\n");
        cmd_result_free(&r);
    }
    free(db);
}

/* Example 1 / E2.6: search --json writes keys and tags between total and entries. */
TEST(union_search_json_carries_the_facets_before_entries)
{
    char *db = given_examples();
    const char *const args[] = {"--json", "search", "boo"};
    CmdResult r = run_remember(db, args, COUNT_OF(args), NULL);

    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(
        r.out, "\"count\":2,\"total\":2,\"archived_hidden\":0,\"keys\":{\"total\":1,\"items\":[{"
               "\"key\":\"recs:books\",\"id\":\"");
    ASSERT_STR_CONTAINS(r.out, "\"label\":\"Book recommendations\"");
    ASSERT_STR_CONTAINS(r.out, "\"tags\":{\"total\":1,\"items\":[{\"tag\":\"type:books\","
                               "\"count\":1}]},\"entries\":[{");
    cmd_result_free(&r);
    free(db);
}

/* E2.7: the facet lines come before the entry lines. */
TEST(union_search_human_prints_the_facets_before_entries)
{
    char *db = given_examples();
    const char *const args[] = {"search", "boo"};
    CmdResult r = run_remember(db, args, COUNT_OF(args), NULL);

    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "keys: recs:books\ntags: type:books (1)\n1 | recs:books | ");
    cmd_result_free(&r);
    free(db);
}

/* One memory "tagged" with tags t00..t59, each a tier 1 match for "t". */
static char *given_many_tags(void)
{
    char names[MANY_TAGS][TAG_LEN];
    const char *args[2 + (2 * MANY_TAGS) + 1];
    size_t n = 0;
    size_t i = 0;
    char *db = make_temp_db_path();

    ASSERT_TRUE(db != NULL);
    if (db == NULL) {
        return NULL;
    }
    args[n++] = "add";
    for (i = 0; i < MANY_TAGS; i++) {
        (void)snprintf(names[i], sizeof names[i], "t%02zu", i);
        args[n++] = "--tag";
        args[n++] = names[i];
    }
    args[n++] = "tagged";
    given_add(db, args, n);
    return db;
}

/* Tag items in a --json search, counted by their "tag" member. */
static size_t tag_items_in(const char *out)
{
    size_t n = 0;
    const char *p = out;

    while ((p = strstr(p, "{\"tag\":\"")) != NULL) {
        n++;
        p++;
    }
    return n;
}

/* E2.1: without --facet-limit the store returns 50 of the 60 tag items. */
TEST(union_search_facet_limit_defaults_to_50)
{
    char *db = given_many_tags();
    const char *const args[] = {"--json", "search", "t"};
    CmdResult r = run_remember(db, args, COUNT_OF(args), NULL);

    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"tags\":{\"total\":60,");
    ASSERT_EQ_INT((int)tag_items_in(r.out), 50);
    cmd_result_free(&r);
    free(db);
}

/* E2.1: both ends of 1..200 reach the store as given. */
TEST(union_search_facet_limit_accepts_both_bounds)
{
    static const struct {
        const char *limit;
        size_t items;
    } cases[] = {{"1", 1}, {"200", MANY_TAGS}};
    char *db = given_many_tags();
    size_t i = 0;

    for (i = 0; i < COUNT_OF(cases); i++) {
        const char *const args[] = {"--json", "search", "--facet-limit", cases[i].limit, "t"};
        CmdResult r = run_remember(db, args, COUNT_OF(args), NULL);

        ASSERT_EQ_INT(r.exit_code, 0);
        ASSERT_EQ_INT((int)tag_items_in(r.out), (int)cases[i].items);
        cmd_result_free(&r);
    }
    free(db);
}

/* Example 2 / E2.3: the facets print and the warning names what was ignored. */
TEST(union_search_example_2_has_facets_and_the_warning)
{
    char *db = given_examples();
    const char *const args[] = {"--json", "search", "recs:bo"};
    CmdResult r = run_remember(db, args, COUNT_OF(args), NULL);

    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(
        r.out, "\"count\":1,\"total\":1,\"archived_hidden\":0,\"keys\":{\"total\":1,\"items\":[{"
               "\"key\":\"recs:books\",");
    ASSERT_STR_CONTAINS(r.out, "\"tags\":{\"total\":0,\"items\":[]},\"entries\":[{");
    ASSERT_STREQ(r.err, "");
    ASSERT_STR_CONTAINS(r.out,
                        "]},\"warnings\":[{\"code\":\"raw_query_ignored\","
                        "\"message\":\"no such column: recs\",\"fix\":\"Check the quotes and "
                        "operators in your query, or search with plain words.\"}]}\n");
    cmd_result_free(&r);
    free(db);
}

/* Example 4 / E2.5d: a filter scopes the facets, not only the entries. */
TEST(union_search_example_4_filter_scopes_the_facets)
{
    char *db = given_examples();
    const char *const args[] = {"--json", "search", "boo", "--tag", "family"};
    CmdResult r = run_remember(db, args, COUNT_OF(args), NULL);

    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(
        r.out, "\"count\":1,\"total\":1,\"archived_hidden\":0,\"keys\":{\"total\":0,\"items\":[]},"
               "\"tags\":{\"total\":0,\"items\":[]},\"entries\":[{");
    ASSERT_STR_CONTAINS(r.out, "Book the dentist");
    cmd_result_free(&r);
    free(db);
}

TEST(union_search_facet_limit_without_a_value_is_usage)
{
    char *db = given_examples();
    const char *const args[] = {"search", "boo", "--facet-limit"};
    CmdResult r = run_remember(db, args, COUNT_OF(args), NULL);

    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STREQ(r.err, "remember: missing value for --facet-limit\n");
    cmd_result_free(&r);
    free(db);
}

/* Stage 6: search help names the union, --facet-limit, the facets, the blank
   query and the warning line, in the binary's own words. */
TEST(union_search_help_describes_prefixes_facets_and_the_warning)
{
    char *db = make_temp_db_path();
    const char *const args[] = {"help", "search"};
    CmdResult r;

    ASSERT_TRUE(db != NULL);
    r = run_remember(db, args, COUNT_OF(args), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(
        r.out, "  QUERY           Words or word prefixes; FTS5 syntax also works (required)\n");
    ASSERT_STR_CONTAINS(r.out, "  --facet-limit N Keys and tags to return (default 50, max 200)\n");
    ASSERT_STR_CONTAINS(r.out,
                        "Matches word prefixes (boo finds Book) in keys, bodies and tags,\n"
                        "and the query as FTS5 syntax. A query FTS5 cannot parse still\n"
                        "returns the prefix matches, exits 0 and writes\n"
                        "\"remember: warning: raw query ignored: <message>. <fix>\" on stderr.\n"
                        "An empty or blank query is an empty result.\n"
                        "Put -- before a query that starts with '-'.\n"
                        "Order: exact key, key prefix, relevance (bm25), then updated_at.\n"
                        "JSON adds keys and tags (matches in scope) between total and entries.\n"
                        "Human output prints keys: and tags: lines (at most 10 each) first.\n");
    ASSERT_STR_NOT_CONTAINS(r.out, "Ranked by FTS relevance");
    ASSERT_STREQ(r.err, "");
    cmd_result_free(&r);
    free(db);
}

/* decision:plan18-dash-query-needs-double-dash: without --, a leading '-' is
   an option, as on every command; the help tells users to put -- first. */
TEST(union_search_dash_query_without_double_dash_is_an_unknown_option)
{
    char *db = given_examples();
    const char *const args[] = {"search", "-x"};
    CmdResult r = run_remember(db, args, COUNT_OF(args), NULL);

    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STREQ(r.out, "");
    ASSERT_STREQ(r.err, "remember: unknown option '-x'\n");
    cmd_result_free(&r);
    free(db);
}

void register_union_search_tests(void)
{
    RUN_TEST(union_search_unparseable_raw_part_is_a_json_warning);
    RUN_TEST(union_search_hyphenated_word_is_found_without_a_warning);
    RUN_TEST(union_search_hyphen_before_a_column_name_is_found_without_a_warning);
    RUN_TEST(union_search_hyphen_retry_keeps_the_and_operator);
    RUN_TEST(union_search_hyphen_retry_of_a_long_query_is_not_cut_short);
    RUN_TEST(union_search_hyphen_retry_that_is_too_deep_is_a_warning);
    RUN_TEST(union_search_warning_stays_when_there_is_no_hyphen_or_the_retry_fails);
    RUN_TEST(union_search_negated_column_filter_stays_negated);
    RUN_TEST(union_search_backslash_before_a_hyphen_is_not_an_escape);
    RUN_TEST(union_search_no_input_fails);
    RUN_TEST(union_search_long_query_succeeds);
    RUN_TEST(union_search_deep_nesting_is_a_warning);
    RUN_TEST(union_search_invalid_utf8_is_usage);
    RUN_TEST(union_search_parsed_raw_part_has_no_warning);
    RUN_TEST(union_search_facet_limit_out_of_range_is_usage);
    RUN_TEST(union_search_json_carries_the_facets_before_entries);
    RUN_TEST(union_search_human_prints_the_facets_before_entries);
    RUN_TEST(union_search_facet_limit_defaults_to_50);
    RUN_TEST(union_search_facet_limit_accepts_both_bounds);
    RUN_TEST(union_search_example_2_has_facets_and_the_warning);
    RUN_TEST(union_search_example_4_filter_scopes_the_facets);
    RUN_TEST(union_search_facet_limit_without_a_value_is_usage);
    RUN_TEST(union_search_help_describes_prefixes_facets_and_the_warning);
    RUN_TEST(union_search_dash_query_without_double_dash_is_an_unknown_option);
}
