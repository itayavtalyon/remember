#include "fixture_roundtrip.h"
#include "harness.h"
#include "register.h"
#include "test.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/*
 * Plan 23a: the CSV and Markdown readers and --from-db through the file merge
 * (suite import_formats, registered from test_import_formats.c).
 */

#define CSV_HEAD                                                                                   \
    "id,key,body,tags,created_by,updated_by,created_at,updated_at,expires_at,deleted_at,bin,"      \
    "version_vector,links"
#define HUMAN_Q "\"{\"\"kind\"\":\"\"human\"\",\"\"id\"\":null}\""
#define ID_A FIXTURE_ID("0000000000a1")
#define ID_B FIXTURE_ID("0000000000b2")

static CmdResult fixed_run(const char *db, const char *const *args, size_t nargs)
{
    CmdResult r;

    // NOLINTBEGIN(concurrency-mt-unsafe) the child inherits this process-global
    (void)setenv("REMEMBER_TEST_FIXED_IDS", "7000", 1);
    r = run_remember(db, args, nargs, NULL);
    (void)unsetenv("REMEMBER_TEST_FIXED_IDS");
    // NOLINTEND(concurrency-mt-unsafe)
    return r;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the path, then the text
static void write_bytes(const char *path, const char *text, size_t n)
{
    /* NOLINTNEXTLINE(android-cloexec-fopen) */
    FILE *f = fopen(path, "wb");

    ASSERT_TRUE(f != NULL);
    ASSERT_EQ_INT(fwrite(text, 1, n, f), n);
    ASSERT_EQ_INT(fclose(f), 0);
}

static char *given_brain(void)
{
    char *dst = make_temp_db_path();
    const char *args[] = {"device"};
    CmdResult r = run_remember(dst, args, 1, NULL);

    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    return dst;
}

/* Write text to <dst><suffix> and run `--json import --from-csv` on it. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) brain, file suffix, file text
static CmdResult import_csv(const char *dst, const char *suffix, const char *text)
{
    char *src = harness_side_path(dst, suffix);
    const char *args[] = {"--json", "import", "--from-csv", src};
    CmdResult r;

    write_bytes(src, text, strlen(text));
    r = fixed_run(dst, args, sizeof args / sizeof args[0]);
    free(src);
    return r;
}

/* Every memory row that must survive export then import, as one line. */
#define RT_MEMORIES                                                                                \
    "SELECT group_concat(id || '|' || coalesce(key, '') || '|' || body || '|' || "                 \
    "created_by || '|' || coalesce(expires_at, '') || '|' || coalesce(deleted_at, ''), ';') "      \
    "FROM (SELECT * FROM entries ORDER BY id);"
#define RT_TAGS                                                                                    \
    "SELECT group_concat(x, ';') FROM (SELECT e.id || ':' || t.name AS x FROM entry_tags AS j "    \
    "JOIN entries AS e ON e.local_id = j.entry_id JOIN tags AS t ON t.id = j.tag_id ORDER BY x);"
#define RT_LINKS                                                                                   \
    "SELECT group_concat(x, ';') FROM (SELECT f.id || '>' || t.id || ':' || l.kind AS x FROM "     \
    "entry_links AS l JOIN entries AS f ON f.local_id = l.from_id JOIN entries AS t ON "           \
    "t.local_id = l.to_id WHERE l.deleted_at IS NULL ORDER BY x);"

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) brain, SQL, expected line
static void then_query(const char *db, const char *sql, const char *want)
{
    char *got = harness_sqlite_query_line(db, sql);

    ASSERT_STREQ(got, want);
    free(got);
}

/* The same query on two brains gives one answer. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the two brains, then the query
static void then_same(const char *src, const char *dst, const char *query)
{
    char *want = harness_sqlite_query_line(src, query);

    ASSERT_TRUE(want != NULL);
    then_query(dst, query, want);
    free(want);
}

TEST(import_csv_inserts_a_row)
{
    char *dst = given_brain();
    CmdResult r = import_csv(dst, "-one.csv",
                             CSV_HEAD "\r\n"
                                      "\"" ID_A "\",\"project:alpha\",\"Alpha body\",\"[\"\"b\"\",\"\"a\"\"]\"," HUMAN_Q
                                      ",,\"2026-01-01T00:00:00.000Z\",\"2026-01-01T00:00:00.000Z\",,,\"live\",,\r\n");

    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":1");
    then_query(dst, "SELECT id || '|' || key || '|' || body || '|' || updated_by FROM entries;",
               ID_A "|project:alpha|Alpha body|{\"kind\":\"import\",\"id\":null}");
    then_query(dst,
               "SELECT group_concat(t.name) FROM entry_tags j JOIN tags t ON t.id = j.tag_id;",
               "a,b");
    cmd_result_free(&r);
    free(dst);
}


#define T0 "2026-01-01T00:00:00.000Z"
/* One CSV row of the JE-8.3 columns, every cell quoted; "" is an empty (absent) cell. */
#define ROW(id, key, body, tags, vv, links)                                                        \
    id "," key "," body "," tags "," HUMAN_Q ",,\"" T0 "\",\"" T0 "\",,,\"live\"," vv "," links "\r\n"
#define Q(x) "\"" x "\""

static void then_error(const CmdResult *r, const char *want_tail)
{
    ASSERT_STR_CONTAINS(r->out, want_tail);
}

static void then_empty_brain(const char *dst)
{
    then_query(dst, "SELECT COUNT(*) FROM entries;", "0");
}

TEST(import_csv_accepts_bom_with_crlf_and_plain_lf)
{
    char *a = given_brain();
    char *b = given_brain();
    CmdResult r = import_csv(a, "-bom.csv",
                             "\xef\xbb\xbf" CSV_HEAD "\r\n" ROW(Q(ID_A), "", Q("Alpha"), "", "", ""));
    CmdResult r2 = import_csv(b, "-lf.csv", CSV_HEAD "\n" Q(ID_A) ",,\"Alpha\",,,,,,,,,,\n");

    ASSERT_STR_CONTAINS(r.out, "\"inserted\":1");
    ASSERT_STR_CONTAINS(r2.out, "\"inserted\":1");
    then_query(a, "SELECT body FROM entries;", "Alpha");
    then_query(b, "SELECT body FROM entries;", "Alpha");
    cmd_result_free(&r);
    cmd_result_free(&r2);
    free(a);
    free(b);
}

TEST(import_csv_header_with_sync_id_is_import_parse)
{
    char *dst = given_brain();
    CmdResult r = import_csv(dst, "-old.csv",
                             "sync_id,key,body,tags,source,created_at,updated_at,expires_at,"
                             "deleted_at,bin,version_vector,links,x\r\n");

    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STR_CONTAINS(r.out, "\"import_parse\"");
    cmd_result_free(&r);
    then_empty_brain(dst);
    free(dst);
}

TEST(import_csv_header_must_be_exact)
{
    static const char *const heads[] = {
        "",
        "id,key,body\r\n",
        CSV_HEAD ",extra\r\n",
        ("id,body,key,tags,created_by,updated_by,created_at,updated_at,expires_at,deleted_at,bin,"
         "version_vector,links\r\n"),
    };
    size_t i = 0;

    for (i = 0; i < sizeof heads / sizeof heads[0]; i++) {
        char *dst = given_brain();
        CmdResult r = import_csv(dst, "-head.csv", heads[i]);

        ASSERT_EQ_INT(r.exit_code, 1);
        ASSERT_STR_CONTAINS(r.out, "\"import_parse\"");
        cmd_result_free(&r);
        free(dst);
    }
}

TEST(import_csv_header_only_imports_nothing)
{
    char *dst = given_brain();
    CmdResult r = import_csv(dst, "-h.csv", CSV_HEAD "\r\n");

    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":0");
    cmd_result_free(&r);
    free(dst);
}

TEST(import_csv_quoted_cells_keep_commas_quotes_and_newlines)
{
    char *dst = given_brain();
    CmdResult r = import_csv(dst, "-q.csv",
                             CSV_HEAD "\r\n" ROW(Q(ID_A), "", Q("a,b \"\"q\"\"\nline2"), "", "", ""));

    ASSERT_STR_CONTAINS(r.out, "\"inserted\":1");
    then_query(dst, "SELECT replace(body, char(10), '|') FROM entries;", "a,b \"q\"|line2");
    cmd_result_free(&r);
    free(dst);
}

TEST(import_csv_strips_exactly_one_leading_apostrophe)
{
    char *dst = given_brain();
    CmdResult r = import_csv(dst, "-f.csv",
                             CSV_HEAD "\r\n" ROW(Q(ID_A), "", Q("'=1+1"), Q("'[\"\"x\"\"]"), "", "")
                                 ROW(Q(ID_B), "", Q("''quoted"), "", "", ""));

    ASSERT_STR_CONTAINS(r.out, "\"inserted\":2");
    then_query(dst, "SELECT group_concat(body, '~') FROM (SELECT body FROM entries ORDER BY id);",
               "=1+1~'quoted");
    then_query(dst, "SELECT group_concat(name) FROM tags;", "x");
    cmd_result_free(&r);
    free(dst);
}

TEST(import_csv_empty_cells_mean_absent)
{
    char *dst = given_brain();
    CmdResult r = import_csv(dst, "-e.csv", CSV_HEAD "\r\n,,\"No id, no key\",,,,,,,,,,\r\n");

    ASSERT_STR_CONTAINS(r.out, "\"inserted\":1");
    then_query(dst, "SELECT (key IS NULL) || length(id) || created_by FROM entries;",
               "136{\"kind\":\"human\",\"id\":null}");
    cmd_result_free(&r);
    free(dst);
}

TEST(import_csv_column_count_is_a_bad_record_with_its_line)
{
    char *dst = given_brain();
    CmdResult r = import_csv(dst, "-c.csv",
                             CSV_HEAD "\r\n" ROW(Q(ID_A), "", Q("two\nlines"), "", "", "")
                                 "a,b\r\n" ROW(Q(ID_B), "", Q("ok"), "", "", ""));

    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":2,");
    then_error(&r, "\"skipped\":1,\"errors\":[{\"file\":\"");
    then_error(&r, "-c.csv\",\"line\":4,\"message\":\"column count does not match the header\"}]");
    cmd_result_free(&r);
    free(dst);
}

TEST(import_csv_unterminated_quote_swallows_the_rest_as_one_bad_record)
{
    char *dst = given_brain();
    CmdResult r = import_csv(dst, "-u.csv",
                             CSV_HEAD "\r\n" ROW(Q(ID_A), "", Q("ok"), "", "", "") Q(ID_B) ",,\"open\r\nx\r\n");

    ASSERT_STR_CONTAINS(r.out, "\"inserted\":1,");
    then_error(&r, "\"line\":3,\"message\":\"column count does not match the header\"");
    cmd_result_free(&r);
    free(dst);
}

TEST(import_csv_nul_byte_is_import_parse)
{
    char *dst = given_brain();
    char *src = harness_side_path(dst, "-nul.csv");
    static const char text[] = CSV_HEAD "\r\n,,\"a\0b\",,,,,,,,,,\r\n";
    const char *args[] = {"--json", "import", "--from-csv", src};
    CmdResult r;

    write_bytes(src, text, sizeof text - 1U);
    r = fixed_run(dst, args, sizeof args / sizeof args[0]);
    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STR_CONTAINS(r.out, "\"import_parse\"");
    cmd_result_free(&r);
    then_empty_brain(dst);
    free(src);
    free(dst);
}

/* One bad cell: the row is the one error and the other row commits. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the row, then the message
static void then_csv_row_bad(const char *row, const char *message)
{
    char *dst = given_brain();
    char text[2048];
    char want[256];
    CmdResult r;

    (void)snprintf(text, sizeof text, CSV_HEAD "\r\n" ROW(Q(ID_B), "", Q("good"), "", "", "") "%s",
                   row);
    r = import_csv(dst, "-bad.csv", text);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":1,");
    (void)snprintf(want, sizeof want, "\"line\":3,\"message\":\"%s\"}]", message);
    then_error(&r, want);
    cmd_result_free(&r);
    free(dst);
}

TEST(import_csv_bad_cells_are_bad_records)
{
    then_csv_row_bad(ROW(Q("nope"), "", Q("b"), "", "", ""), "id is not a UUID");
    then_csv_row_bad(ROW(Q(ID_A), "", "", "", "", ""), "body is missing");
    then_csv_row_bad(ROW(Q(ID_A), "", Q("   "), "", "", ""), "body is empty");
    then_csv_row_bad(ROW(Q(ID_A), Q("a\001b"), Q("b"), "", "", ""), "invalid key or tag");
    then_csv_row_bad(ROW(Q(ID_A), "", Q("b"), Q("[\"   \"]"), "", ""), "invalid key or tag");
    then_csv_row_bad(ROW(Q(ID_A), "", Q("b"), Q("not json"), "", ""), "invalid key or tag");
    then_csv_row_bad(ROW(Q(ID_A), "", Q("b"), Q("{}"), "", ""), "invalid key or tag");
    then_csv_row_bad(ROW(Q(ID_A), "", Q("b"), "", Q("{\"\"x\"\":1}"), ""), "invalid version_vector");
    then_csv_row_bad(ROW(Q(ID_A), "", Q("b"), "", Q("nope"), ""), "invalid version_vector");
    then_csv_row_bad(ROW(Q(ID_A), "", Q("b"), "", "", Q("{}")), "invalid link");
    then_csv_row_bad(ROW(Q(ID_A), "", Q("b"), "", "", Q("nope")), "invalid link");
    then_csv_row_bad(ROW(Q(ID_B), "", Q("dup"), "", "", ""), "duplicate id");
    then_csv_row_bad(Q(ID_A) ",,\"b\",,\"{}\",,,,,,,,\r\n", "invalid actor");
    then_csv_row_bad(Q(ID_A) ",,\"b\",,\"nope\",,,,,,,,\r\n", "invalid actor");
    then_csv_row_bad(Q(ID_A) ",,\"b\",,,,\"yesterday\",,,,,,\r\n", "invalid timestamp");
    then_csv_row_bad(Q(ID_A) ",,\"b\",,,,,\"yesterday\",,,,,\r\n", "invalid timestamp");
    then_csv_row_bad(Q(ID_A) ",,\"b\",,,,,,\"yesterday\",,,,\r\n", "invalid timestamp");
    then_csv_row_bad(Q(ID_A) ",,\"b\",,,,,,,\"yesterday\",,,\r\n", "invalid timestamp");
}

TEST(import_csv_links_come_from_the_row_id)
{
    char *dst = given_brain();
    CmdResult r = import_csv(
        dst, "-l.csv",
        CSV_HEAD "\r\n" ROW(Q(ID_A), "", Q("a"), "", "",
                            Q("[{\"\"to\"\":\"\"" ID_B "\"\",\"\"kind\"\":\"\"cites\"\"}]"))
            ROW(Q(ID_B), "", Q("b"), "", "", ""));

    ASSERT_STR_CONTAINS(r.out, "\"inserted\":2,");
    then_query(dst,
               "SELECT f.id || '>' || t.id || ':' || l.kind FROM entry_links l JOIN entries f ON "
               "f.local_id = l.from_id JOIN entries t ON t.local_id = l.to_id;",
               ID_A ">" ID_B ":cites");
    cmd_result_free(&r);
    free(dst);
}

TEST(import_csv_a_links_from_is_always_the_row_id)
{
    char *dst = given_brain();
    CmdResult r = import_csv(
        dst, "-l2.csv",
        CSV_HEAD "\r\n" ROW(Q(ID_A), "", Q("a"), "", "",
                            Q("[{\"\"from\"\":\"\"" ID_B "\"\",\"\"to\"\":\"\"" ID_B
                              "\"\",\"\"kind\"\":\"\"cites\"\"}]"))
            ROW(Q(ID_B), "", Q("b"), "", "", ""));

    ASSERT_STR_CONTAINS(r.out, "\"inserted\":2,");
    then_query(dst,
               "SELECT f.id || '>' || t.id FROM entry_links l JOIN entries f ON "
               "f.local_id = l.from_id JOIN entries t ON t.local_id = l.to_id;",
               ID_A ">" ID_B);
    cmd_result_free(&r);
    free(dst);
}

TEST(import_csv_a_row_without_id_cannot_source_a_link)
{
    char *dst = given_brain();
    CmdResult r = import_csv(
        dst, "-l3.csv",
        CSV_HEAD "\r\n" ROW("", "", Q("a"), "", "",
                            Q("[{\"\"to\"\":\"\"" ID_B "\"\",\"\"kind\"\":\"\"cites\"\"}]"))
            ROW(Q(ID_B), "", Q("b"), "", "", ""));

    ASSERT_STR_CONTAINS(r.out, "\"inserted\":2,");
    then_error(&r, "\"line\":2,\"message\":\"invalid link\"");
    cmd_result_free(&r);
    free(dst);
}

TEST(import_csv_a_link_with_a_repeated_member_is_a_duplicate_field)
{
    char *dst = given_brain();
    CmdResult r = import_csv(
        dst, "-l4.csv",
        CSV_HEAD "\r\n" ROW(Q(ID_A), "", Q("a"), "", "",
                            Q("[{\"\"to\"\":\"\"" ID_B "\"\",\"\"to\"\":\"\"" ID_B
                              "\"\",\"\"kind\"\":\"\"cites\"\"}]"))
            ROW(Q(ID_B), "", Q("b"), "", "", ""));

    then_error(&r, "\"line\":2,\"message\":\"duplicate field\"");
    cmd_result_free(&r);
    free(dst);
}

TEST(import_csv_missing_file_names_the_path)
{
    char *dst = given_brain();
    char *src = harness_side_path(dst, "-missing.csv");
    const char *args[] = {"import", "--from-csv", src};
    CmdResult r = run_remember(dst, args, 3, NULL);

    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STR_CONTAINS(r.err, "remember: can't read \"");
    ASSERT_STR_CONTAINS(r.err, "-missing.csv\": No such file or directory.");
    cmd_result_free(&r);
    free(src);
    free(dst);
}

TEST(import_csv_leaves_the_destination_device_id_unchanged)
{
    char *dst = given_brain();
    char *side = harness_sidecar_path(dst);
    size_t blen = 0;
    size_t alen = 0;
    char *before = harness_read_file(side, &blen);
    char *after = NULL;
    CmdResult r = import_csv(dst, "-d.csv", CSV_HEAD "\r\n" ROW(Q(ID_A), "", Q("a"), "", "", ""));

    ASSERT_TRUE(before != NULL && blen > 0U);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":1");
    after = harness_read_file(side, &alen);
    ASSERT_TRUE(after != NULL && alen == blen && memcmp(after, before, blen) == 0);
    cmd_result_free(&r);
    free(before);
    free(after);
    free(side);
    free(dst);
}


/* A remember-settings-export document of the given rows. */
#define SETTINGS_DOC(rows)                                                                         \
    "{\"format\":\"remember-settings-export\",\"version\":1,\"exported_at\":\"" T0                 \
    "\",\"settings\":[" rows "]}"
#define SETTING_ROW(key, value, deleted)                                                           \
    "{\"key\":\"" key "\",\"scope\":\"brain\",\"value\":" value                                    \
    ",\"updated_by\":{\"kind\":\"agent\",\"id\":\"bot\"},\"updated_at\":\"" T0                     \
    "\",\"device_id\":\"" FIXTURE_ID("000000000001") "\",\"version_vector\":{\"" FIXTURE_ID(       \
        "000000000001") "\":3},\"deleted_at\":" deleted "}"
#define POOL_ROW(value, deleted) SETTING_ROW("remember.search.candidate_pool", value, deleted)

static void write_beside(const char *dst, const char *suffix, const char *text)
{
    char *path = harness_side_path(dst, suffix);

    write_bytes(path, text, strlen(text));
    free(path);
}

static CmdResult import_one_csv(const char *dst)
{
    return import_csv(dst, "-s.csv", CSV_HEAD "\r\n" ROW(Q(ID_A), "", Q("a"), "", "", ""));
}

TEST(import_csv_reads_the_settings_file_beside_it)
{
    char *dst = given_brain();
    CmdResult r;

    write_beside(dst, "-s.settings.json", SETTINGS_DOC(POOL_ROW("400", Q(T0))));
    r = import_one_csv(dst);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"settings\":{\"written\":1,\"unchanged\":0,\"skipped\":0}");
    then_query(dst, "SELECT value || '|' || deleted_at || '|' || updated_by FROM settings;",
               "400|" T0 "|{\"kind\":\"agent\",\"id\":\"bot\"}");
    cmd_result_free(&r);
    free(dst);
}

TEST(import_csv_without_a_settings_file_writes_no_settings_row)
{
    char *dst = given_brain();
    CmdResult r = import_one_csv(dst);

    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"settings\":{\"written\":0,\"unchanged\":0,\"skipped\":0}");
    then_query(dst, "SELECT COUNT(*) FROM settings;", "0");
    cmd_result_free(&r);
    free(dst);
}

TEST(import_csv_reads_no_other_settings_file_name)
{
    char *dst = given_brain();
    CmdResult r;

    write_beside(dst, "-settings.json", SETTINGS_DOC(POOL_ROW("400", "null")));
    write_beside(dst, "-s.csv.settings.json", SETTINGS_DOC(POOL_ROW("400", "null")));
    write_beside(dst, "-S.settings.json", SETTINGS_DOC(POOL_ROW("400", "null")));
    r = import_one_csv(dst);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"settings\":{\"written\":0,\"unchanged\":0,\"skipped\":0}");
    then_query(dst, "SELECT COUNT(*) FROM settings;", "0");
    cmd_result_free(&r);
    free(dst);
}

TEST(import_csv_settings_file_that_is_no_settings_document_fails_the_import)
{
    char *dst = given_brain();
    CmdResult r;

    write_beside(dst, "-s.settings.json", "{}");
    r = import_one_csv(dst);
    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STR_CONTAINS(r.out, "\"code\":\"import_parse\"");
    cmd_result_free(&r);
    then_empty_brain(dst);
    then_query(dst, "SELECT COUNT(*) FROM settings;", "0");
    free(dst);
}

TEST(import_csv_bad_setting_value_is_skipped_and_the_rest_writes)
{
    char *dst = given_brain();
    CmdResult r;

    write_beside(dst, "-s.settings.json",
                 SETTINGS_DOC(POOL_ROW("\"nope\"", "null") "," SETTING_ROW(
                     "remember.search.max_results", "9", "null")));
    r = import_one_csv(dst);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"settings\":{\"written\":1,\"unchanged\":0,\"skipped\":1}");
    ASSERT_STR_CONTAINS(r.out, "\"code\":\"setting_invalid\"");
    then_query(dst, "SELECT key FROM settings;", "remember.search.max_results");
    cmd_result_free(&r);
    free(dst);
}

TEST(import_csv_settings_file_that_cannot_be_read_names_the_path)
{
    char *dst = given_brain();
    char *settings = harness_side_path(dst, "-s.settings.json");
    char want[1100];
    CmdResult r;

    ASSERT_EQ_INT(mkdir(settings, 0700), 0); /* a folder where the file should be */
    r = import_one_csv(dst);
    (void)snprintf(want, sizeof want, "can't read \\\"%s\\\": Invalid argument.", settings);
    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STR_CONTAINS(r.out, want);
    cmd_result_free(&r);
    then_empty_brain(dst);
    ASSERT_EQ_INT(rmdir(settings), 0);
    free(settings);
    free(dst);
}

TEST(import_csv_round_trip_keeps_memories_links_and_the_settings_tombstone)
{
    char *src = make_temp_db_path();
    char *dst = given_brain();
    char *out = NULL;
    CmdResult r;

    ASSERT_TRUE(src != NULL);
    fixture_roundtrip_build(src);
    fixture_roundtrip_add_tombstone(src);
    out = harness_side_path(src, "-rt.csv");
    {
        const char *args[] = {"export", "--format",          "csv",           "--out",
                              out,      "--include-expired", "--include-trash"};
        r = run_remember(src, args, sizeof args / sizeof args[0], NULL);
    }
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    {
        const char *args[] = {"import", "--from-csv", out};
        r = run_remember(dst, args, sizeof args / sizeof args[0], NULL);
    }
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STREQ(r.out, "inserted 5 updated 0 unchanged 0 conflicts 0 rejected 0 skipped 0\n");
    cmd_result_free(&r);
    then_same(src, dst, RT_MEMORIES);
    then_same(src, dst, RT_TAGS);
    then_same(src, dst, RT_LINKS);
    then_same(src, dst, "SELECT key || '|' || value || '|' || deleted_at FROM settings;");
    then_query(dst, "SELECT group_concat(DISTINCT updated_by) FROM entries;",
               "{\"kind\":\"import\",\"id\":null}");
    free(out);
    free(src);
    free(dst);
}

void register_import_md_csv_tests(void)
{
    RUN_TEST(import_csv_inserts_a_row);
    RUN_TEST(import_csv_accepts_bom_with_crlf_and_plain_lf);
    RUN_TEST(import_csv_header_with_sync_id_is_import_parse);
    RUN_TEST(import_csv_header_must_be_exact);
    RUN_TEST(import_csv_header_only_imports_nothing);
    RUN_TEST(import_csv_quoted_cells_keep_commas_quotes_and_newlines);
    RUN_TEST(import_csv_strips_exactly_one_leading_apostrophe);
    RUN_TEST(import_csv_empty_cells_mean_absent);
    RUN_TEST(import_csv_column_count_is_a_bad_record_with_its_line);
    RUN_TEST(import_csv_unterminated_quote_swallows_the_rest_as_one_bad_record);
    RUN_TEST(import_csv_nul_byte_is_import_parse);
    RUN_TEST(import_csv_bad_cells_are_bad_records);
    RUN_TEST(import_csv_links_come_from_the_row_id);
    RUN_TEST(import_csv_a_links_from_is_always_the_row_id);
    RUN_TEST(import_csv_a_row_without_id_cannot_source_a_link);
    RUN_TEST(import_csv_a_link_with_a_repeated_member_is_a_duplicate_field);
    RUN_TEST(import_csv_missing_file_names_the_path);
    RUN_TEST(import_csv_leaves_the_destination_device_id_unchanged);
    RUN_TEST(import_csv_reads_the_settings_file_beside_it);
    RUN_TEST(import_csv_without_a_settings_file_writes_no_settings_row);
    RUN_TEST(import_csv_reads_no_other_settings_file_name);
    RUN_TEST(import_csv_settings_file_that_is_no_settings_document_fails_the_import);
    RUN_TEST(import_csv_bad_setting_value_is_skipped_and_the_rest_writes);
    RUN_TEST(import_csv_settings_file_that_cannot_be_read_names_the_path);
    RUN_TEST(import_csv_round_trip_keeps_memories_links_and_the_settings_tombstone);
}
