#include "harness.h"
#include "register.h"
#include "test.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { SEED_ROWS = 10, BODY_BUFSIZE = 64 }; /* seeded rows; scratch body buffer */

static void seed_search_corpus(const char *db)
{
    CmdResult r;
    const char *a1[] = {"add", "--tag", "pref", "--tag", "editor", "Preferred editor is helix"};
    const char *a2[] = {"add", "--tag", "decision", "--as", "agent", "Use FTS5 not embeddings"};
    const char *a3[] = {"add", "--tag", "pref", "--as", "human", "Font size 14 in terminal"};
    r = run_remember(db, a1, sizeof(a1) / sizeof(a1[0]), NULL);
    cmd_result_free(&r);
    r = run_remember(db, a2, sizeof(a2) / sizeof(a2[0]), NULL);
    cmd_result_free(&r);
    r = run_remember(db, a3, sizeof(a3) / sizeof(a3[0]), NULL);
    cmd_result_free(&r);
}

TEST(search_finds_body_token)
{
    char *db = make_temp_db_path();
    const char *args[] = {"search", "--json", "helix"};
    CmdResult r;
    ASSERT_TRUE(db != NULL);
    seed_search_corpus(db);
    r = run_remember(db, args, sizeof(args) / sizeof(args[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "helix");
    ASSERT_STR_CONTAINS(r.out, "\"version\":1");
    cmd_result_free(&r);
    free(db);
}

TEST(search_finds_tag_token_via_fts)
{
    char *db = make_temp_db_path();
    const char *args[] = {"search", "--json", "decision"};
    CmdResult r;
    ASSERT_TRUE(db != NULL);
    seed_search_corpus(db);
    r = run_remember(db, args, sizeof(args) / sizeof(args[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "FTS5");
    cmd_result_free(&r);
    free(db);
}

TEST(search_tag_filter_ands_with_query)
{
    char *db = make_temp_db_path();
    const char *args[] = {"search", "--json", "--tag", "pref", "editor"};
    CmdResult r;
    ASSERT_TRUE(db != NULL);
    seed_search_corpus(db);
    r = run_remember(db, args, sizeof(args) / sizeof(args[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "helix");
    ASSERT_STR_NOT_CONTAINS(r.out, "Font size");
    cmd_result_free(&r);
    free(db);
}

TEST(search_source_filter)
{
    char *db = make_temp_db_path();
    const char *args[] = {"search", "--json", "--created-by", "agent", "FTS5"};
    CmdResult r;
    ASSERT_TRUE(db != NULL);
    seed_search_corpus(db);
    r = run_remember(db, args, sizeof(args) / sizeof(args[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "embeddings");
    ASSERT_STR_NOT_CONTAINS(r.out, "helix");
    cmd_result_free(&r);
    free(db);
}

enum { BLANK_WANT_CAP = 1024 };

/* E2.1 (4): an empty or whitespace-only QUERY is an empty result, not an error.
   query.original.text is the QUERY as typed; json_text is its JSON form. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
static void assert_blank_query_is_an_empty_result(const char *query, const char *json_text)
{
    char *db = make_temp_db_path();
    const char *args[] = {"--json", "search", query};
    char want[BLANK_WANT_CAP];
    CmdResult r;
    ASSERT_TRUE(db != NULL);
    seed_search_corpus(db);
    ASSERT_TRUE(snprintf(want, sizeof(want),
                         "{\"format\":\"remember-message\",\"version\":1,\"type\":\"memory.search."
                         "result\",\"data\":{\"count\":0,\"total\":0,\"archived_hidden\":0,"
                         "\"keys\":{\"total\":0,\"items\":[]},\"tags\":{\"total\":0,\"items\":[]},"
                         "\"entries\":[],\"query\":{\"original\":{\"text\":\"%s\",\"tags\":[],"
                         "\"bins\":[\"live\"],\"time_range\":{\"field\":\"updated_at\","
                         "\"after\":null,\"before\":null}}},\"ranked_by\":\"bm25\","
                         "\"filters\":[]}}\n",
                         json_text) > 0);
    r = run_remember(db, args, sizeof(args) / sizeof(args[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STREQ(r.err, "");
    ASSERT_STREQ(r.out, want);
    cmd_result_free(&r);
    free(db);
}

TEST(search_empty_query_is_an_empty_result)
{
    assert_blank_query_is_an_empty_result("", "");
}

TEST(search_whitespace_only_query_is_an_empty_result)
{
    assert_blank_query_is_an_empty_result("   \t  ", "   \\t  ");
}

/* The CLI passes QUERY as given; the store trims it (E2.1, D13: one owner). */
TEST(search_query_trims_outer_whitespace)
{
    char *db = make_temp_db_path();
    const char *args[] = {"search", "--json", "  helix  \t"};
    CmdResult r;
    ASSERT_TRUE(db != NULL);
    seed_search_corpus(db);
    r = run_remember(db, args, sizeof(args) / sizeof(args[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "Preferred editor is helix");
    cmd_result_free(&r);
    free(db);
}

TEST(search_missing_query_rejected)
{
    char *db = make_temp_db_path();
    const char *args[] = {"search"};
    CmdResult r;
    ASSERT_TRUE(db != NULL);
    r = run_remember(db, args, sizeof(args) / sizeof(args[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 1);
    cmd_result_free(&r);
    free(db);
}

/* QUERY is exactly one positional: a second one is a usage error. */
TEST(search_second_query_is_unexpected)
{
    char *db = make_temp_db_path();
    const char *args[] = {"search", "a", "b"};
    CmdResult r;
    ASSERT_TRUE(db != NULL);
    r = run_remember(db, args, sizeof(args) / sizeof(args[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STREQ(r.out, "");
    ASSERT_STR_CONTAINS(r.err, "unexpected argument");
    cmd_result_free(&r);
    free(db);
}

/* A filter the list rules reject stops search too, before the store. */
TEST(search_invalid_source_is_usage)
{
    char *db = make_temp_db_path();
    const char *args[] = {"search", "boo", "--created-by", "bogus"};
    CmdResult r;
    ASSERT_TRUE(db != NULL);
    r = run_remember(db, args, sizeof(args) / sizeof(args[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STREQ(r.out, "");
    ASSERT_STR_CONTAINS(r.err, "invalid --created-by (use human, agent, tool, share, or import)");
    cmd_result_free(&r);
    free(db);
}

TEST(search_no_matches_exits_zero)
{
    char *db = make_temp_db_path();
    const char *args[] = {"search", "--json", "zzznomatch999"};
    CmdResult r;
    ASSERT_TRUE(db != NULL);
    seed_search_corpus(db);
    r = run_remember(db, args, sizeof(args) / sizeof(args[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"entries\":[]");
    ASSERT_STR_CONTAINS(r.out, "\"total\":0");
    ASSERT_STR_CONTAINS(r.out, "\"count\":0");
    cmd_result_free(&r);
    free(db);
}

TEST(search_json_paging_fields)
{
    char *db = make_temp_db_path();
    const char *args[] = {"search", "--json", "--limit", "1", "pref OR helix OR FTS5 OR Font"};
    CmdResult r;
    ASSERT_TRUE(db != NULL);
    seed_search_corpus(db);
    r = run_remember(db, args, sizeof(args) / sizeof(args[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_NOT_CONTAINS(r.out, "\"offset\"");
    ASSERT_STR_NOT_CONTAINS(r.out, "next_cursor");
    ASSERT_STR_NOT_CONTAINS(r.out, "has_more");
    ASSERT_STR_CONTAINS(r.out, "\"count\":1");
    ASSERT_STR_CONTAINS(r.out, "\"total\":3"); /* all three corpus rows match */
    cmd_result_free(&r);
    free(db);
}

TEST(search_json_includes_full_body)
{
    char *db = make_temp_db_path();
    const char *args[] = {"search", "--json", "helix"};
    CmdResult r;
    ASSERT_TRUE(db != NULL);
    seed_search_corpus(db);
    r = run_remember(db, args, sizeof(args) / sizeof(args[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "Preferred editor is helix");
    cmd_result_free(&r);
    free(db);
}

TEST(search_human_preview_not_only_id)
{
    char *db = make_temp_db_path();
    const char *args[] = {"search", "helix"};
    CmdResult r;
    ASSERT_TRUE(db != NULL);
    seed_search_corpus(db);
    r = run_remember(db, args, sizeof(args) / sizeof(args[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    /* human mode: id present and some body preview */
    ASSERT_STR_CONTAINS(r.out, "1");
    ASSERT_STR_CONTAINS(r.out, "helix");
    cmd_result_free(&r);
    free(db);
}

TEST(search_limit)
{
    char *db = make_temp_db_path();
    int i = 0;
    CmdResult r;
    int count = 0;
    const char *p = NULL;
    const char *args[] = {"search", "--json", "--limit", "3", "unique"};
    ASSERT_TRUE(db != NULL);
    for (i = 0; i < SEED_ROWS; i++) {
        char body[BODY_BUFSIZE];
        const char *a[2];
        CmdResult ar;
        (void)snprintf(body, sizeof(body), "unique hit number %d", i);
        a[0] = "add";
        a[1] = body;
        ar = run_remember(db, a, sizeof(a) / sizeof(a[0]), NULL);
        cmd_result_free(&ar);
    }
    r = run_remember(db, args, sizeof(args) / sizeof(args[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    p = r.out;
    while ((p = strstr(p, "\"local_id\":")) != NULL) {
        count++;
        p += sizeof("\"id\":") - 1;
    }
    ASSERT_EQ_INT(count, 3);
    cmd_result_free(&r);
    free(db);
}

TEST(search_multi_tag_and_filter)
{
    char *db = make_temp_db_path();
    CmdResult r;
    const char *a1[] = {"add", "--tag", "x", "--tag", "y", "both tags here"};
    const char *a2[] = {"add", "--tag", "x", "only x tag here"};
    const char *s[] = {"search", "--json", "--tag", "x", "--tag", "y", "tags"};
    ASSERT_TRUE(db != NULL);
    r = run_remember(db, a1, sizeof(a1) / sizeof(a1[0]), NULL);
    cmd_result_free(&r);
    r = run_remember(db, a2, sizeof(a2) / sizeof(a2[0]), NULL);
    cmd_result_free(&r);
    r = run_remember(db, s, sizeof(s) / sizeof(s[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "both tags here");
    ASSERT_STR_NOT_CONTAINS(r.out, "only x tag here");
    cmd_result_free(&r);
    free(db);
}

/* 008-20: --created-by is the kind, and --updated-by is the other column. */
TEST(search_updated_by_import_is_that_kind_only)
{
    char *db = make_temp_db_path();
    const char *by_import[] = {"search", "--json", "--updated-by", "import", "helix"};
    const char *by_sync[] = {"search", "--updated-by", "sync", "helix"};
    CmdResult r;

    ASSERT_TRUE(db != NULL);
    seed_search_corpus(db);
    free(harness_sqlite_query_line(
        db, "UPDATE entries SET updated_by='{\"kind\":\"import\",\"id\":null}' "
            "WHERE body LIKE '%helix%';"));
    r = run_remember(db, by_import, sizeof(by_import) / sizeof(by_import[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "helix");
    ASSERT_STR_NOT_CONTAINS(r.out, "embeddings");
    ASSERT_STR_CONTAINS(r.out, "\"updated_by\":{\"kind\":\"import\",\"id\":null}");
    cmd_result_free(&r);
    r = run_remember(db, by_sync, sizeof(by_sync) / sizeof(by_sync[0]), NULL);
    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STR_CONTAINS(r.err, "invalid --updated-by (use human, agent, tool, share, or import)");
    cmd_result_free(&r);
    free(db);
}

void register_search_tests(void)
{
    RUN_TEST(search_finds_body_token);
    RUN_TEST(search_finds_tag_token_via_fts);
    RUN_TEST(search_tag_filter_ands_with_query);
    RUN_TEST(search_source_filter);
    RUN_TEST(search_updated_by_import_is_that_kind_only);
    RUN_TEST(search_empty_query_is_an_empty_result);
    RUN_TEST(search_whitespace_only_query_is_an_empty_result);
    RUN_TEST(search_query_trims_outer_whitespace);
    RUN_TEST(search_missing_query_rejected);
    RUN_TEST(search_second_query_is_unexpected);
    RUN_TEST(search_invalid_source_is_usage);
    RUN_TEST(search_no_matches_exits_zero);
    RUN_TEST(search_json_paging_fields);
    RUN_TEST(search_json_includes_full_body);
    RUN_TEST(search_human_preview_not_only_id);
    RUN_TEST(search_limit);
    RUN_TEST(search_multi_tag_and_filter);
}
