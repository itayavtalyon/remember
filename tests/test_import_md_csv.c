#include "fileio.h"
#include "fixture_roundtrip.h"
#include "harness.h"
#include "import_read.h"
#include "import_reader.h"
#include "register.h"
#include "test.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h> /* IWYU pragma: keep (FIONREAD) */
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef SOCK_CLOEXEC
#define SOCK_CLOEXEC 0 /* macOS: no such flag */
#endif

#include "test_alloc.h" /* last: it wraps malloc for the sweeps below */

enum { PATH_BUF = 1100, WANT_BUF = 1200, ROWS_BUF = 2048, MSG_BUF = 256, DIR_MODE = 0700 };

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

    size_t wrote = 0;
    int closed = -1;

    if (f == NULL) {
        ASSERT_TRUE(f != NULL);
        return;
    }
    wrote = fwrite(text, 1, n, f);
    closed = fclose(f);
    ASSERT_EQ_INT(wrote, n);
    ASSERT_EQ_INT(closed, 0);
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
    CmdResult r = import_csv(
        dst, "-one.csv",
        CSV_HEAD "\r\n"
                 "\"" ID_A "\",\"project:alpha\",\"Alpha body\",\"[\"\"b\"\",\"\"a\"\"]\"," HUMAN_Q
                 ",,\"2026-01-01T00:00:00.000Z\",\"2026-01-01T00:00:00.000Z\",,,\"live\",,\r\n");

    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":1");
    then_query(dst, "SELECT id || '|' || key || '|' || body || '|' || updated_by FROM entries;",
               ID_A "|project:alpha|Alpha body|{\"kind\":\"import\",\"id\":null}");
    then_query(dst, "SELECT group_concat(t.name) FROM entry_tags j JOIN tags t ON t.id = j.tag_id;",
               "a,b");
    cmd_result_free(&r);
    free(dst);
}

#define T0 "2026-01-01T00:00:00.000Z"
/* One CSV row of the JE-8.3 columns, every cell quoted; "" is an empty (absent) cell. */
#define ROW(id, key, body, tags, vv, links)                                                        \
    id "," key "," body "," tags "," HUMAN_Q ",,\"" T0 "\",\"" T0 "\",,,\"live\"," vv "," links    \
       "\r\n"
#define Q(x) "\"" x "\""

static void then_error(const CmdResult *r, const char *want_tail)
{
    ASSERT_STR_CONTAINS(r->out, want_tail);
}

static void then_empty_brain(const char *dst)
{
    then_query(dst, "SELECT COUNT(*) FROM entries;", "0");
}

#define DEV_X FIXTURE_ID("0000000000d1")

/* R3 B: a row equal on the E7.2 fields is unchanged, and its vector is the pairwise max. */
TEST(import_csv_an_identical_row_takes_the_pairwise_max_of_the_vectors)
{
    char *dst = given_brain();
    static const char csv[] =
        CSV_HEAD "\r\n" ROW(Q(ID_A), "", Q("same"), "", Q("{\"\"" DEV_X "\"\":1}"), "");
    CmdResult r = import_csv(dst, "-vv1.csv", csv);

    ASSERT_STR_CONTAINS(r.out, "\"inserted\":1,");
    cmd_result_free(&r);
    r = import_csv(dst, "-vv2.csv",
                   CSV_HEAD "\r\n" ROW(Q(ID_A), "", Q("same"), "", Q("{\"\"" DEV_X "\"\":2}"), ""));
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":0,\"updated\":0,\"unchanged\":1,");
    then_query(dst, "SELECT version_vector FROM entries;", "{\"" DEV_X "\":2}");
    cmd_result_free(&r);
    free(dst);
}

TEST(import_csv_accepts_bom_with_crlf_and_plain_lf)
{
    char *a = given_brain();
    char *b = given_brain();
    CmdResult r = import_csv(
        a, "-bom.csv", "\xef\xbb\xbf" CSV_HEAD "\r\n" ROW(Q(ID_A), "", Q("Alpha"), "", "", ""));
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

#define HEAD_BIN_FIRST                                                                             \
    "id,body,key,tags,created_by,updated_by,created_at,updated_at,expires_at,deleted_at,bin,"      \
    "version_vector,links\r\n"

TEST(import_csv_header_must_be_exact)
{
    static const char *const heads[] = {
        "",
        "id,key,body\r\n",
        CSV_HEAD ",extra\r\n",
        HEAD_BIN_FIRST,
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
    CmdResult r = import_csv(
        dst, "-q.csv", CSV_HEAD "\r\n" ROW(Q(ID_A), "", Q("a,b \"\"q\"\"\nline2"), "", "", ""));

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
    CmdResult r =
        import_csv(dst, "-c.csv",
                   CSV_HEAD "\r\n" ROW(Q(ID_A), "", Q("two\nlines"), "", "",
                                       "") "a,b\r\n" ROW(Q(ID_B), "", Q("ok"), "", "", ""));

    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":2,");
    then_error(&r, "\"skipped\":1,\"errors\":[{\"file\":\"");
    then_error(&r, "-c.csv\",\"line\":4,\"message\":\"column count does not match the header\"}]");
    cmd_result_free(&r);
    free(dst);
}

TEST(import_csv_a_row_with_too_many_cells_is_a_column_count_error)
{
    char *dst = given_brain();
    CmdResult r = import_csv(
        dst, "-many.csv",
        CSV_HEAD "\r\n" ROW(Q(ID_A), "", Q("ok"), "", "", "") "x,,\"b\",,,,,,,,,,,extra\r\n");

    ASSERT_STR_CONTAINS(r.out, "\"inserted\":1,");
    then_error(&r, "\"line\":3,\"message\":\"column count does not match the header\"");
    cmd_result_free(&r);
    free(dst);
}

TEST(import_csv_unterminated_quote_swallows_the_rest_as_one_bad_record)
{
    char *dst = given_brain();
    CmdResult r = import_csv(dst, "-u.csv",
                             CSV_HEAD "\r\n" ROW(Q(ID_A), "", Q("ok"), "", "", "")
                                 Q(ID_B) ",,\"open\r\nx\r\n");

    ASSERT_STR_CONTAINS(r.out, "\"inserted\":1,");
    then_error(&r, "\"line\":3,\"message\":\"column count does not match the header\"");
    cmd_result_free(&r);
    free(dst);
}

/* One bad cell: the row is the one error and the other row commits. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the row, then the message
static void then_csv_row_bad(const char *row, const char *message)
{
    char *dst = given_brain();
    char text[ROWS_BUF];
    char want[MSG_BUF];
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
    then_csv_row_bad(ROW(Q(ID_A), "", Q("a\377b"), "", "", ""), "invalid UTF-8 in body");
    then_csv_row_bad(ROW(Q(ID_A), Q("a\001b"), Q("b"), "", "", ""), "invalid key or tag");
    then_csv_row_bad(ROW(Q(ID_A), "", Q("b"), Q("[\"   \"]"), "", ""), "invalid key or tag");
    then_csv_row_bad(ROW(Q(ID_A), "", Q("b"), Q("not json"), "", ""), "invalid key or tag");
    then_csv_row_bad(ROW(Q(ID_A), "", Q("b"), Q("{}"), "", ""), "invalid key or tag");
    then_csv_row_bad(ROW(Q(ID_A), "", Q("b"), "", Q("{\"\"x\"\":1}"), ""),
                     "invalid version_vector");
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

/* decision:2026-12-30-pr96-nul-makes-the-record-bad: a row with a NUL byte is a bad record, the
   other rows import. */
TEST(import_csv_a_row_with_a_nul_byte_is_a_bad_record)
{
    char *dst = given_brain();
    char *src = harness_side_path(dst, "-nul.csv");
    static const char text[] =
        CSV_HEAD "\r\n" ROW(Q(ID_B), "", Q("good"), "", "", "") ",,\"a\0b\",,,,,,,,,,\r\n";
    const char *args[] = {"--json", "import", "--from-csv", src};
    CmdResult r;

    write_bytes(src, text, sizeof text - 1U);
    r = fixed_run(dst, args, sizeof args / sizeof args[0]);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":1,");
    ASSERT_STR_CONTAINS(r.out, "\"line\":3,\"message\":\"contains a NUL byte\"}]");
    cmd_result_free(&r);
    free(src);
    free(dst);
}

/* A NUL past the 13th cell, and one on a later line of a quoted cell, make their rows bad too. */
TEST(import_csv_a_nul_byte_in_an_extra_cell_or_a_later_line_is_a_bad_record)
{
    char *dst = given_brain();
    char *src = harness_side_path(dst, "-nulodd.csv");
    static const char text[] = CSV_HEAD
        "\r\n" ROW(Q(ID_B), "", Q("good"), "", "", "") ",,,,,,,,,,,,,\"x\0y\"\r\n"
                                                       ",,\"line one\nline \0two\",,,,,,,,,,\r\n";
    const char *args[] = {"--json", "import", "--from-csv", src};
    CmdResult r;

    write_bytes(src, text, sizeof text - 1U);
    r = fixed_run(dst, args, sizeof args / sizeof args[0]);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":1,\"updated\":0,\"unchanged\":0,");
    ASSERT_STR_CONTAINS(r.out, "\"skipped\":2,");
    cmd_result_free(&r);
    free(src);
    free(dst);
}

/* A NUL in the header has no record to skip: the whole file is import_parse. */
TEST(import_csv_a_nul_byte_in_the_header_is_import_parse)
{
    char *dst = given_brain();
    char *src = harness_side_path(dst, "-nulhead.csv");
    static const char text[] = CSV_HEAD "\0x\r\n"; /* a full header whose last name is cut short */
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

/* A \u0000 escape in a JSON cell makes the row bad with the cell's own message, also in a row with
   the wrong number of cells (bad anyway: its own message). */
TEST(import_csv_a_nul_escape_in_a_json_cell_is_a_bad_record)
{
    then_csv_row_bad(ROW(Q(ID_A), "", Q("b"), Q("[\"\"a\\u0000b\"\"]"), "", ""),
                     "invalid key or tag");
    then_csv_row_bad(Q(ID_A) ",," Q("b") ",,\"{\"\"kind\"\":\"\"h\\u0000\"\"}\""
                                         ",,,,,,,,\r\n",
                     "invalid actor");
    then_csv_row_bad(ROW(Q(ID_A), "", Q("b"), "", Q("{\"\"x\\u0000\"\":1}"), ""),
                     "invalid version_vector");
    then_csv_row_bad(ROW(Q(ID_A), "", Q("b"), "", "", Q("[{\"\"to\"\":\"\"\\u0000\"\"}]")),
                     "invalid link");
    then_csv_row_bad(Q(ID_A) ",," Q("b") ",,," Q(
                         "{\"\"kind\"\":\"\"agent\"\",\"\"id\"\":\"\"\\u0000\"\"}") ",,,,,,,\r\n",
                     "invalid actor");
    then_csv_row_bad(Q(ID_A) ",," Q("b") ",,," Q("nope \"\"\\u0000\"\"") ",,,,,,,\r\n",
                     "invalid actor"); /* an escape after text that is no JSON */
    then_csv_row_bad(Q(ID_A) ",," Q("b") ",,," Q("[\"\"\\ud800\\u0000\"\"]") ",,,,,,,\r\n",
                     "invalid actor"); /* a lone surrogate before it: the reader stops earlier */
    then_csv_row_bad(Q(ID_A) ",," Q("b") "," Q("[\"\"a\\u0000b\"\"]") "\r\n",
                     "column count does not match the header");
    then_csv_row_bad(Q(ID_A) ",,,,,,,,,,,," Q("[{\"\"to\"\":\"\"\\u0000\"\"}]") ",x\r\n",
                     "column count does not match the header");
}

/* The ignored updated_by cell is looked at only for a \u0000 escape: text that is no JSON, and an
   escaped backslash before u0000, still import. */
TEST(import_csv_an_ignored_updated_by_without_an_escape_imports)
{
    char *dst = given_brain();
    CmdResult r = import_csv(dst, "-u.csv",
                             CSV_HEAD "\r\n" Q(ID_A) ",," Q("a") ",,," Q("nope") ",,,,,,,\r\n" Q(
                                 ID_B) ",," Q("b") ",,," Q("nope \"\"\\\\u0000\"\"") ",,,,,,,\r\n");

    ASSERT_STR_CONTAINS(r.out, "\"inserted\":2,");
    cmd_result_free(&r);
    free(dst);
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
    CmdResult r =
        import_csv(dst, "-l2.csv",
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

/* decision:2026-12-30-pr96-null-link-from-is-invalid: a link's from that is null is invalid link;
   a missing one is filled with the row's id. */
TEST(import_csv_a_link_whose_from_is_null_is_invalid)
{
    char *dst = given_brain();
    CmdResult r =
        import_csv(dst, "-l4.csv",
                   CSV_HEAD "\r\n" ROW(Q(ID_A), "", Q("a"), "", "",
                                       Q("[{\"\"to\"\":\"\"" ID_B
                                         "\"\",\"\"kind\"\":\"\"cites\"\",\"\"from\"\":null}]"))
                       ROW(Q(ID_B), "", Q("b"), "", "", ""));

    ASSERT_STR_CONTAINS(r.out, "\"inserted\":2,");
    then_error(&r, "\"line\":2,\"message\":\"invalid link\"");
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
    CmdResult r =
        import_csv(dst, "-l4.csv",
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
    ASSERT_TRUE(before != NULL && after != NULL && alen == blen &&
                memcmp(after, before, blen) == 0);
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

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the brain, the suffix, the text
static void write_beside(const char *dst, const char *suffix, const char *text)
{
    char *path = harness_side_path(dst, suffix);

    write_bytes(path, text, strlen(text));
    free(path);
}

/* True when "-p.probe" and "-P.probe" beside dst are different files (macOS is not). */
static bool fs_is_case_sensitive(const char *dst)
{
    char *lower = harness_side_path(dst, "-p.probe");
    char *upper = harness_side_path(dst, "-P.probe");
    struct stat info;
    bool sensitive = false;

    write_bytes(lower, "x", 1);
    sensitive = stat(upper, &info) != 0;
    free(lower);
    free(upper);
    return sensitive;
}

static CmdResult import_one_csv(const char *dst)
{
    return import_csv(dst, "-s.csv", CSV_HEAD "\r\n" ROW(Q(ID_A), "", Q("a"), "", "", ""));
}

TEST(import_csv_reads_the_settings_file_beside_it)
{
    char *dst = given_brain();
    CmdResult r;

    write_beside(dst, "-s.csv.settings.json", SETTINGS_DOC(POOL_ROW("400", Q(T0))));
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
    write_beside(dst, "-s.csv.settings.json.bak", SETTINGS_DOC(POOL_ROW("400", "null")));
    if (fs_is_case_sensitive(dst)) {
        write_beside(dst, "-S.csv.settings.json", SETTINGS_DOC(POOL_ROW("400", "null")));
    }
    r = import_one_csv(dst);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"settings\":{\"written\":0,\"unchanged\":0,\"skipped\":0}");
    then_query(dst, "SELECT COUNT(*) FROM settings;", "0");
    cmd_result_free(&r);
    free(dst);
}

/* An old-style sidecar (extension stripped) is refused, never read. */
TEST(import_csv_old_style_settings_file_is_refused)
{
    char *dst = given_brain();
    char *old = harness_side_path(dst, "-s.settings.json");
    char *want_path = harness_side_path(dst, "-s.csv.settings.json");
    char want[PATH_BUF];
    CmdResult r;

    write_beside(dst, "-s.settings.json", SETTINGS_DOC(POOL_ROW("400", Q(T0))));
    r = import_one_csv(dst);
    (void)snprintf(want, sizeof want,
                   "\"message\":\"\\\"%s\\\" may be an old settings file for this CSV.\"", old);
    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STR_CONTAINS(r.out, "\"code\":\"import_parse\"");
    ASSERT_STR_CONTAINS(r.out, want);
    (void)snprintf(want, sizeof want,
                   "\"fix\":\"If it is, rename it to \\\"%s\\\". If it isn't, move it to another "
                   "folder. Then try again.\"",
                   want_path);
    ASSERT_STR_CONTAINS(r.out, want);
    then_empty_brain(dst);
    then_query(dst, "SELECT COUNT(*) FROM settings;", "0");
    cmd_result_free(&r);
    free(want_path);
    free(old);
    free(dst);
}

/* A CSV with its own <CSV file name>.manifest.json was written with the current names, so the
   old-style name beside it belongs to another export ("work" beside "work.csv"). */
TEST(import_csv_with_a_current_manifest_ignores_the_settings_file_of_another_export)
{
    char *dst = given_brain();
    CmdResult r;

    write_beside(dst, "-s.settings.json", SETTINGS_DOC(POOL_ROW("400", Q(T0))));
    write_beside(dst, "-s.csv.manifest.json", "{}");
    r = import_one_csv(dst);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":1");
    ASSERT_STR_CONTAINS(r.out, "\"settings\":{\"written\":0,\"unchanged\":0,\"skipped\":0}");
    then_query(dst, "SELECT COUNT(*) FROM settings;", "0");
    cmd_result_free(&r);
    free(dst);
}

/* Only the file name has an extension: a dot in the folder's name makes no old-style name, and
   a leading dot is not an extension. */
TEST(import_csv_a_dot_in_the_folder_or_at_the_start_makes_no_old_style_name)
{
    static const char k_csv[] = CSV_HEAD "\r\n" ROW(Q(ID_A), "", Q("a"), "", "", "");
    static const char *const k_names[] = {"bare", ".csv"};
    static const char *const k_other[] = {"/../dot.settings.json", "/.settings.json"};
    char *dst = given_brain();
    char *top = harness_side_path(dst, "-dots");
    char dir[PATH_BUF];
    char other[PATH_BUF];
    char path[PATH_BUF];
    const char *args[] = {"--json", "import", "--from-csv", path};
    size_t i = 0;

    (void)snprintf(dir, sizeof dir, "%s/dot.d", top);
    ASSERT_EQ_INT(mkdir(top, DIR_MODE), 0);
    ASSERT_EQ_INT(mkdir(dir, DIR_MODE), 0);
    for (i = 0; i < sizeof k_names / sizeof k_names[0]; i++) {
        CmdResult r;

        (void)snprintf(other, sizeof other, "%s%s", dir, k_other[i]);
        write_bytes(other, SETTINGS_DOC(POOL_ROW("400", Q(T0))),
                    strlen(SETTINGS_DOC(POOL_ROW("400", Q(T0)))));
        (void)snprintf(path, sizeof path, "%s/%s", dir, k_names[i]);
        write_bytes(path, k_csv, strlen(k_csv));
        r = fixed_run(dst, args, sizeof args / sizeof args[0]);
        ASSERT_EQ_INT(r.exit_code, 0);
        cmd_result_free(&r);
        (void)remove(path);
        (void)remove(other);
    }
    then_query(dst, "SELECT COUNT(*) FROM settings;", "0");
    ASSERT_EQ_INT(rmdir(dir), 0);
    ASSERT_EQ_INT(rmdir(top), 0);
    free(top);
    free(dst);
}

/* A CSV with no extension reads <name>.settings.json; old and new names match. */
TEST(import_csv_without_an_extension_reads_the_settings_file_beside_it)
{
    char *dst = given_brain();
    char *dir = harness_side_path(dst, "-plain");
    char path[PATH_BUF];
    const char *args[] = {"--json", "import", "--from-csv", path};
    CmdResult r;

    ASSERT_EQ_INT(mkdir(dir, DIR_MODE), 0);
    (void)snprintf(path, sizeof path, "%s/plain", dir);
    write_bytes(path, CSV_HEAD "\r\n" ROW(Q(ID_A), "", Q("a"), "", "", ""),
                strlen(CSV_HEAD "\r\n" ROW(Q(ID_A), "", Q("a"), "", "", "")));
    (void)snprintf(path, sizeof path, "%s/plain.settings.json", dir);
    write_bytes(path, SETTINGS_DOC(POOL_ROW("400", Q(T0))),
                strlen(SETTINGS_DOC(POOL_ROW("400", Q(T0)))));
    (void)snprintf(path, sizeof path, "%s/plain", dir);
    r = fixed_run(dst, args, sizeof args / sizeof args[0]);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"settings\":{\"written\":1,\"unchanged\":0,\"skipped\":0}");
    then_query(dst, "SELECT value FROM settings;", "400");
    cmd_result_free(&r);
    (void)snprintf(path, sizeof path, "%s/plain.settings.json", dir);
    (void)remove(path);
    (void)snprintf(path, sizeof path, "%s/plain", dir);
    (void)remove(path);
    ASSERT_EQ_INT(rmdir(dir), 0);
    free(dir);
    free(dst);
}

/* No current settings file and no extension: the old-style check sees matching names. */
TEST(import_csv_without_an_extension_and_without_settings_imports)
{
    char *dst = given_brain();
    char *dir = harness_side_path(dst, "-bare");
    char path[PATH_BUF];
    const char *args[] = {"--json", "import", "--from-csv", path};
    CmdResult r;

    ASSERT_EQ_INT(mkdir(dir, DIR_MODE), 0);
    (void)snprintf(path, sizeof path, "%s/bare", dir);
    write_bytes(path, CSV_HEAD "\r\n" ROW(Q(ID_A), "", Q("a"), "", "", ""),
                strlen(CSV_HEAD "\r\n" ROW(Q(ID_A), "", Q("a"), "", "", "")));
    r = fixed_run(dst, args, sizeof args / sizeof args[0]);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"settings\":{\"written\":0,\"unchanged\":0,\"skipped\":0}");
    then_query(dst, "SELECT COUNT(*) FROM settings;", "0");
    cmd_result_free(&r);
    (void)remove(path);
    ASSERT_EQ_INT(rmdir(dir), 0);
    free(dir);
    free(dst);
}

/* A leading-dot CSV name keeps that whole name; old and new sidecar names match. */
TEST(import_csv_leading_dot_name_reads_the_settings_file_beside_it)
{
    char *dst = given_brain();
    char *dir = harness_side_path(dst, "-dotcsv");
    char path[PATH_BUF];
    const char *args[] = {"--json", "import", "--from-csv", path};
    CmdResult r;

    ASSERT_EQ_INT(mkdir(dir, DIR_MODE), 0);
    (void)snprintf(path, sizeof path, "%s/.csv", dir);
    write_bytes(path, CSV_HEAD "\r\n" ROW(Q(ID_A), "", Q("a"), "", "", ""),
                strlen(CSV_HEAD "\r\n" ROW(Q(ID_A), "", Q("a"), "", "", "")));
    (void)snprintf(path, sizeof path, "%s/.csv.settings.json", dir);
    write_bytes(path, SETTINGS_DOC(POOL_ROW("400", Q(T0))),
                strlen(SETTINGS_DOC(POOL_ROW("400", Q(T0)))));
    (void)snprintf(path, sizeof path, "%s/.csv", dir);
    r = fixed_run(dst, args, sizeof args / sizeof args[0]);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"settings\":{\"written\":1,\"unchanged\":0,\"skipped\":0}");
    then_query(dst, "SELECT value FROM settings;", "400");
    cmd_result_free(&r);
    (void)snprintf(path, sizeof path, "%s/.csv.settings.json", dir);
    (void)remove(path);
    (void)snprintf(path, sizeof path, "%s/.csv", dir);
    (void)remove(path);
    ASSERT_EQ_INT(rmdir(dir), 0);
    free(dir);
    free(dst);
}

/* When the current sidecar is present, a leftover old-style name is not read. */
TEST(import_csv_current_settings_file_wins_over_an_old_style_name)
{
    char *dst = given_brain();
    CmdResult r;

    write_beside(dst, "-s.settings.json", SETTINGS_DOC(POOL_ROW("1", "null")));
    write_beside(dst, "-s.csv.settings.json", SETTINGS_DOC(POOL_ROW("400", Q(T0))));
    r = import_one_csv(dst);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"settings\":{\"written\":1,\"unchanged\":0,\"skipped\":0}");
    then_query(dst, "SELECT value FROM settings;", "400");
    cmd_result_free(&r);
    free(dst);
}

TEST(import_csv_settings_file_that_is_no_settings_document_fails_the_import)
{
    char *dst = given_brain();
    char *settings = harness_side_path(dst, "-s.csv.settings.json");
    char want[PATH_BUF];
    CmdResult r;

    write_beside(dst, "-s.csv.settings.json", "{}");
    r = import_one_csv(dst);
    (void)snprintf(want, sizeof want, "\"message\":\"\\\"%s\\\" isn't a remember settings file.\"",
                   settings);
    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STR_CONTAINS(r.out, "\"code\":\"import_parse\"");
    ASSERT_STR_CONTAINS(r.out, want);
    ASSERT_STR_CONTAINS(r.out, "\"fix\":\"Fix the settings file, then try again.\"");
    cmd_result_free(&r);
    then_empty_brain(dst);
    then_query(dst, "SELECT COUNT(*) FROM settings;", "0");
    free(settings);
    free(dst);
}

TEST(import_csv_bad_setting_value_is_skipped_and_the_rest_writes)
{
    char *dst = given_brain();
    CmdResult r;

    write_beside(dst, "-s.csv.settings.json",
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
    char *settings = harness_side_path(dst, "-s.csv.settings.json");
    char want[PATH_BUF];
    CmdResult r;

    ASSERT_EQ_INT(mkdir(settings, DIR_MODE), 0); /* a folder where the file should be */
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
        const char *args[] = {
            "export", "--format", "csv", "--out", out, "--include-expired", "--include-trash"};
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

/* ---- Markdown folders (stage 2) ---- */

/* The front matter of a memory the way export writes it, then the body. */
#define FM(id, extra)                                                                              \
    "---\nremember_export: 1\nid: \"" id "\"\nkey: null\ntags: []\ncreated_by: "                   \
    "{\"kind\":\"human\",\"id\":null}\nupdated_by: {\"kind\":\"human\",\"id\":null}\ncreated_at: " \
    "\"" T0 "\"\nupdated_at: \"" T0 "\"\nexpires_at: null\ndeleted_at: null\nversion_vector: "     \
    "{}\nlinks: " extra "\n---\n"
#define MD_A FM(ID_A, "[]") "Alpha\n"

/* A new empty folder beside dst; the caller removes it with remove_tree. */
static char *given_dir(const char *dst, const char *suffix)
{
    char *dir = harness_side_path(dst, suffix);

    ASSERT_EQ_INT(mkdir(dir, DIR_MODE), 0);
    return dir;
}

/* Write text to <dir>/<rel>, making the folder above it. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the folder, the name, the text
static void put(const char *dir, const char *rel, const char *text)
{
    char path[PATH_BUF];
    char *slash = NULL;

    (void)snprintf(path, sizeof path, "%s/%s", dir, rel);
    slash = strrchr(path, '/');
    *slash = '\0';
    (void)mkdir(path, DIR_MODE);
    *slash = '/';
    write_bytes(path, text, strlen(text));
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the brain, then the folder
static CmdResult import_md(const char *dst, const char *dir)
{
    const char *args[] = {"--json", "import", "--from-md", dir};

    return fixed_run(dst, args, sizeof args / sizeof args[0]);
}

static void drop_dir(char *dir)
{
    fileio_remove_tree(dir);
    free(dir);
}

TEST(import_md_reads_the_three_bin_folders_and_nothing_beside_them)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-md");
    CmdResult r;

    put(dir, "memories/a.md", MD_A);
    put(dir, "expired/b.md", FM(ID_B, "[]") "Beta\n");
    put(dir, "deleted/c.md", FM(FIXTURE_ID("0000000000c3"), "[]") "Gamma\n");
    put(dir, "e.md", FM(FIXTURE_ID("0000000000e5"), "[]") "Root file beside bin folders\n");
    put(dir, "README.txt", "not a memory");
    put(dir, "manifest.json", "{}");
    r = import_md(dst, dir);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":3,");
    ASSERT_STR_CONTAINS(r.out, "\"skipped\":0,");
    ASSERT_TRUE(strstr(r.out, "import_entry_skipped") == NULL);
    then_query(dst, "SELECT group_concat(body, '~') FROM (SELECT body FROM entries ORDER BY id);",
               "Alpha~Beta~Gamma");
    cmd_result_free(&r);
    drop_dir(dir);
    free(dst);
}

/* decision:2026-12-22-markdown-import-any-readable-entry: no check of the name or extension. */
TEST(import_md_reads_any_entry_that_can_be_read_as_text)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-any");
    CmdResult r;

    put(dir, "memories/notes.txt", "A note\n");
    put(dir, "memories/noext", FM(ID_B, "[]") "No extension\n");
    put(dir, "memories/README.txt", "A readme in a bin folder is a memory");
    r = import_md(dst, dir);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":3,");
    then_query(dst, "SELECT COUNT(*) FROM entries;", "3");
    cmd_result_free(&r);
    drop_dir(dir);
    free(dst);
}

TEST(import_md_without_bin_folders_reads_every_entry_in_the_folder_but_settings_json)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-flat");
    CmdResult r;

    put(dir, "a.md", MD_A);
    put(dir, "b.txt", FM(ID_B, "[]") "Not markdown\n");
    put(dir, "settings.json",
        SETTINGS_DOC(SETTING_ROW("remember.search.max_results", "9", "null")));
    r = import_md(dst, dir);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":2,");
    ASSERT_STR_CONTAINS(r.out, "\"settings\":{\"written\":1,");
    then_query(dst, "SELECT group_concat(body, '~') FROM (SELECT body FROM entries ORDER BY id);",
               "Alpha~Not markdown");
    cmd_result_free(&r);
    drop_dir(dir);
    free(dst);
}

/* Dot files (.DS_Store) are left out without a word. */
TEST(import_md_skips_dot_files_silently)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-dot");
    CmdResult r;

    put(dir, "a.md", MD_A);
    put(dir, ".md", "---\nid: \"" ID_B "\"\n---\nshort name\n");
    put(dir, ".DS_Store", "bud1");
    r = import_md(dst, dir);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":1,");
    ASSERT_STR_CONTAINS(r.out, "\"errors\":[],\"settings\"");
    ASSERT_TRUE(strstr(r.out, "import_entry_skipped") == NULL);
    cmd_result_free(&r);
    drop_dir(dir);
    free(dst);
}

TEST(import_md_reads_front_matter_fields)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-fm");
    CmdResult r;

    put(dir, "a.md",
        "---\nremember_export: 1\nid: \"" ID_A "\"\nkey: \"Project:Alpha\"\ntags: [\"b\", \"a\"]\n"
        "created_by: {\"kind\":\"agent\",\"id\":\"bot\"}\ncreated_at: "
        "\"2025-05-05T05:05:05.005Z\"\n"
        "expires_at: \"2099-01-01T00:00:00.000Z\"\nversion_vector: {\"" FIXTURE_ID(
            "000000000001") "\":2}\n---\n\n  Body line\n---\nstill body\n\n");
    r = import_md(dst, dir);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":1,");
    then_query(dst,
               "SELECT id || '|' || key || '|' || replace(body, char(10), '/') || '|' || "
               "created_by || '|' || created_at || '|' || expires_at || '|' || version_vector "
               "|| '|' || updated_by FROM entries;",
               ID_A "|project:alpha|Body line/---/still body|{\"kind\":\"agent\",\"id\":\"bot\"}|"
                    "2025-05-05T05:05:05.005Z|2099-01-01T00:00:00.000Z|{\"" FIXTURE_ID(
                        "000000000001") "\":2}|{\"kind\":\"import\",\"id\":null}");
    then_query(dst, "SELECT group_concat(name) FROM (SELECT t.name FROM tags t ORDER BY 1);",
               "a,b");
    cmd_result_free(&r);
    drop_dir(dir);
    free(dst);
}

/* decision:2026-12-28-pr96-import-spec-holes, 2A: a leading UTF-8 BOM is dropped before the front
   matter is looked for, and it is never part of the body. */
TEST(import_md_a_leading_bom_is_dropped_before_the_front_matter)
{
    static const char *const cases[][2] = {
        {"\xEF\xBB\xBF---\nid: \"" ID_A "\"\nkey: \"k:bom\"\n---\nAlpha\n", "k:bom|Alpha"},
        {"\xEF\xBB\xBFJust text\n", "|Just text"},
        {"\xEF\xBB\xBF\xEF\xBB\xBFtwice\n", "|\xEF\xBB\xBFtwice"},
    };
    size_t i = 0;

    for (i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char *dst = given_brain();
        char *dir = given_dir(dst, "-bom");
        CmdResult r;

        put(dir, "a.md", cases[i][0]);
        r = import_md(dst, dir);
        ASSERT_STR_CONTAINS(r.out, "\"inserted\":1,");
        then_query(dst, "SELECT ifnull(key, '') || '|' || body FROM entries;", cases[i][1]);
        cmd_result_free(&r);
        drop_dir(dir);
        free(dst);
    }
}

TEST(import_md_without_front_matter_the_whole_trimmed_file_is_the_body)
{
    /* file text, then the stored body with CR and LF spelled out */
    static const char *const cases[][2] = {
        {"  \nJust text\n--- not a fence\n\n", "Just text\\n--- not a fence"},
        {"---\nid: \"x\"\nno closing fence\n", "---\\nid: \"x\"\\nno closing fence"},
        {" ---\nid: \"x\"\n---\n", "---\\nid: \"x\"\\n---"},
        {"---\r\nid: \"x\"\r\n---\r\n", "---\\r\\nid: \"x\"\\r\\n---"},
    };
    size_t i = 0;

    for (i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char *dst = given_brain();
        char *dir = given_dir(dst, "-nofm");
        CmdResult r;

        put(dir, "a.md", cases[i][0]);
        r = import_md(dst, dir);
        ASSERT_STR_CONTAINS(r.out, "\"inserted\":1,");
        then_query(dst,
                   "SELECT replace(replace(body, char(13), '\\r'), char(10), '\\n') FROM entries;",
                   cases[i][1]);
        cmd_result_free(&r);
        drop_dir(dir);
        free(dst);
    }
}

/* One file; the folder holds it and a good memory. The result has one error, which names the
   file, its line and the message. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the file text, its length, the line
static void then_md_bad_bytes(const char *text, size_t n, int line, const char *message)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-bad");
    char want[MSG_BUF];
    CmdResult r;

    put(dir, "memories/good.md", MD_A);
    {
        char path[PATH_BUF];

        (void)snprintf(path, sizeof path, "%s/memories/x--bad.md", dir);
        write_bytes(path, text, n);
    }
    r = import_md(dst, dir);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":1,");
    (void)snprintf(want, sizeof want,
                   "\"skipped\":1,\"errors\":[{\"file\":\"memories/x--bad.md\",\"line\":%d,"
                   "\"message\":\"%s\"}]",
                   line, message);
    then_error(&r, want);
    cmd_result_free(&r);
    drop_dir(dir);
    free(dst);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the file text, the line, the message
static void then_md_bad(const char *text, int line, const char *message)
{
    then_md_bad_bytes(text, strlen(text), line, message);
}

#define FM_TOP "---\nid: \"" ID_B "\"\n"

TEST(import_md_bad_front_matter_names_its_line)
{
    then_md_bad(FM_TOP "key: null\nkey: null\n---\nb\n", 4, "invalid front matter");
    then_md_bad(FM_TOP "tags: []\nid: \"" ID_B "\"\n---\nb\n", 4, "invalid front matter");
    then_md_bad(FM_TOP "just words\n---\nb\n", 3, "invalid front matter");
    then_md_bad(FM_TOP "key:null\n---\nb\n", 3, "invalid front matter");
    then_md_bad(FM_TOP ": null\n---\nb\n", 3, "invalid front matter");
    then_md_bad(FM_TOP "key:12\n---\nb\n", 3, "invalid front matter");
    then_md_bad(FM_TOP "\n---\nb\n", 3, "invalid front matter");
    then_md_bad(FM_TOP "key: nope\n---\nb\n", 3, "invalid front matter");
    then_md_bad(FM_TOP "key: \"a\" \"b\"\n---\nb\n", 3, "invalid front matter");
    then_md_bad(FM_TOP "updated_by: nope\nupdated_by: null\n---\nb\n", 3, "invalid front matter");
    then_md_bad(FM_TOP "remember_export: 1\nremember_export: 1\n---\nb\n", 4,
                "invalid front matter");
    then_md_bad(FM_TOP "links: []\nlinks: []\n---\nb\n", 4, "invalid front matter");
}

TEST(import_md_bad_fields_name_their_front_matter_line)
{
    then_md_bad("---\nid: \"nope\"\n---\nb\n", 2, "id is not a UUID");
    then_md_bad("---\nid: 5\n---\nb\n", 2, "id is not a UUID");
    then_md_bad(FM_TOP "key: 5\n---\nb\n", 3, "invalid key or tag");
    then_md_bad(FM_TOP "key: \"a\\u0001b\"\n---\nb\n", 3, "invalid key or tag");
    then_md_bad(FM_TOP "tags: [\"  \"]\n---\nb\n", 3, "invalid key or tag");
    then_md_bad(FM_TOP "tags: {}\n---\nb\n", 3, "invalid key or tag");
    then_md_bad(FM_TOP "created_by: {}\n---\nb\n", 3, "invalid actor");
    then_md_bad(FM_TOP "created_by: \"human\"\n---\nb\n", 3, "invalid actor");
    then_md_bad(FM_TOP "created_at: \"x\"\n---\nb\n", 3, "invalid timestamp");
    then_md_bad(FM_TOP "updated_at: \"x\"\n---\nb\n", 3, "invalid timestamp");
    then_md_bad(FM_TOP "updated_at: 5\n---\nb\n", 3, "invalid timestamp");
    then_md_bad(FM_TOP "deleted_at: 5\n---\nb\n", 3, "invalid timestamp");
    then_md_bad(FM_TOP "expires_at: 7\n---\nb\n", 3, "invalid timestamp");
    then_md_bad(FM_TOP "deleted_at: \"x\"\n---\nb\n", 3, "invalid timestamp");
    then_md_bad(FM_TOP "version_vector: {\"x\":1}\n---\nb\n", 3, "invalid version_vector");
    then_md_bad(FM_TOP "links: {}\n---\nb\n", 3, "invalid link");
}

TEST(import_md_a_link_with_a_repeated_member_is_a_duplicate_field)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-dupf");
    CmdResult r;

    put(dir, "a.md",
        FM(ID_A, "[{\"to\":\"" ID_B "\",\"to\":\"" ID_B "\",\"kind\":\"cites\"}]") "A\n");
    put(dir, "b.md", FM(ID_B, "[]") "B\n");
    r = import_md(dst, dir);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":2,");
    then_error(&r, "\"errors\":[{\"file\":\"a.md\",\"line\":13,\"message\":\"duplicate field\"}]");
    then_query(dst, "SELECT COUNT(*) FROM entry_links;", "0");
    cmd_result_free(&r);
    drop_dir(dir);
    free(dst);
}

TEST(import_md_a_whole_file_problem_is_line_1)
{
    then_md_bad(FM_TOP "---\n   \n", 1, "body is empty");
    then_md_bad("   \n\n", 1, "body is empty");
}

/* A file of only a BOM has no text: the same bad record as an empty file. */
TEST(import_md_a_file_of_only_a_bom_is_an_empty_body)
{
    then_md_bad("\xEF\xBB\xBF", 1, "body is empty");
}

TEST(import_md_a_repeated_id_in_a_later_file_names_the_id_line)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-dup");
    CmdResult r;

    put(dir, "a.md", MD_A);
    put(dir, "b.md", FM(ID_A, "[]") "Other body\n");
    r = import_md(dst, dir);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":1,");
    then_error(&r, "\"errors\":[{\"file\":\"b.md\",\"line\":3,\"message\":\"duplicate id\"}]");
    cmd_result_free(&r);
    drop_dir(dir);
    free(dst);
}

TEST(import_md_links_come_from_the_file_id_and_name_the_links_line)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-links");
    CmdResult r;

    put(dir, "a.md",
        FM(ID_A, "[{\"to\":\"" ID_B "\",\"kind\":\"cites\",\"from\":\"" ID_B "\"},"
                 "{\"to\":\"" FIXTURE_ID("0000000000c3") "\",\"kind\":\"related\"}]") "Alpha\n");
    put(dir, "b.md", FM(ID_B, "[]") "Beta\n");
    put(dir, "c.md",
        "---\nid: null\nlinks: [{\"to\":\"" ID_B "\",\"kind\":\"cites\"}]\n---\nGamma\n");
    r = import_md(dst, dir);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":3,");
    then_query(dst,
               "SELECT f.id || '>' || t.id || ':' || l.kind FROM entry_links l JOIN entries f ON "
               "f.local_id = l.from_id JOIN entries t ON t.local_id = l.to_id;",
               ID_A ">" ID_B ":cites");
    then_error(&r, "\"skipped\":2,\"errors\":[{\"file\":\"a.md\",\"line\":13,\"message\":\"invalid "
                   "link\"},{\"file\":\"c.md\",\"line\":3,\"message\":\"invalid link\"}]");
    cmd_result_free(&r);
    drop_dir(dir);
    free(dst);
}

TEST(import_md_unknown_front_matter_field_warns_once_and_still_imports)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-unk");
    char want[WANT_BUF];
    CmdResult r;

    put(dir, "a.md",
        "---\nid: \"" ID_A "\"\nsource: \"x\"\nother: 1\n"
        "a_custom_field_name_longer_than_thirty_two_bytes: 1\n---\nAlpha\n");
    put(dir, "b.md", "---\nsync_id: \"" ID_B "\"\n---\nBeta\n");
    r = import_md(dst, dir);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":2,");
    ASSERT_STR_CONTAINS(r.out, "\"code\":\"unknown_field\"");
    (void)snprintf(want, sizeof want, "\"%s\"", "source");
    ASSERT_STR_CONTAINS(r.out, want);
    then_query(dst, "SELECT COUNT(*) FROM entries WHERE id = '" ID_B "';", "0");
    cmd_result_free(&r);
    drop_dir(dir);
    free(dst);
}

TEST(import_md_reads_settings_json_in_the_folder)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-set");
    CmdResult r;

    put(dir, "memories/a.md", MD_A);
    put(dir, "settings.json", SETTINGS_DOC(POOL_ROW("400", Q(T0))));
    r = import_md(dst, dir);
    ASSERT_STR_CONTAINS(r.out, "\"settings\":{\"written\":1,\"unchanged\":0,\"skipped\":0}");
    then_query(dst, "SELECT value || '|' || deleted_at FROM settings;", "400|" T0);
    cmd_result_free(&r);
    drop_dir(dir);
    free(dst);
}

TEST(import_md_without_settings_json_writes_no_settings_row)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-noset");
    CmdResult r;

    put(dir, "memories/a.md", MD_A);
    put(dir, "memories/settings.json", SETTINGS_DOC(POOL_ROW("400", "null")));
    r = import_md(dst, dir);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"settings\":{\"written\":0,\"unchanged\":0,\"skipped\":0}");
    then_query(dst, "SELECT COUNT(*) FROM settings;", "0");
    cmd_result_free(&r);
    drop_dir(dir);
    free(dst);
}

TEST(import_md_settings_json_that_is_no_settings_document_fails_the_import)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-badset");
    char want[PATH_BUF];
    CmdResult r;

    put(dir, "memories/a.md", MD_A);
    put(dir, "settings.json", "[]");
    r = import_md(dst, dir);
    (void)snprintf(want, sizeof want,
                   "\"message\":\"\\\"%s/settings.json\\\" isn't a remember settings file.\"", dir);
    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STR_CONTAINS(r.out, "\"code\":\"import_parse\"");
    ASSERT_STR_CONTAINS(r.out, want);
    ASSERT_STR_CONTAINS(r.out, "\"fix\":\"Fix the settings file, then try again.\"");
    cmd_result_free(&r);
    then_empty_brain(dst);
    drop_dir(dir);
    free(dst);
}

TEST(import_md_bad_setting_value_is_skipped_and_the_rest_writes)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-skipset");
    CmdResult r;

    put(dir, "memories/a.md", MD_A);
    put(dir, "settings.json",
        SETTINGS_DOC(POOL_ROW("\"nope\"", "null") "," SETTING_ROW("remember.search.max_results",
                                                                  "9", "null")));
    r = import_md(dst, dir);
    ASSERT_STR_CONTAINS(r.out, "\"settings\":{\"written\":1,\"unchanged\":0,\"skipped\":1}");
    ASSERT_STR_CONTAINS(r.out, "\"code\":\"setting_invalid\"");
    then_query(dst, "SELECT key FROM settings;", "remember.search.max_results");
    cmd_result_free(&r);
    drop_dir(dir);
    free(dst);
}

TEST(import_md_settings_json_that_cannot_be_read_names_the_path)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-setdir");
    char want[PATH_BUF];
    CmdResult r;

    put(dir, "settings.json/x", "a folder where the file should be");
    put(dir, "memories/a.md", MD_A);
    r = import_md(dst, dir);
    (void)snprintf(want, sizeof want, "can't read \\\"%s/settings.json\\\": Invalid argument.",
                   dir);
    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STR_CONTAINS(r.out, want);
    cmd_result_free(&r);
    then_empty_brain(dst);
    drop_dir(dir);
    free(dst);
}

TEST(import_md_a_source_that_is_not_a_folder_names_the_path)
{
    char *dst = given_brain();
    char *file = harness_side_path(dst, "-file");
    char *gone = harness_side_path(dst, "-gone");
    char want[PATH_BUF];
    CmdResult r;

    write_bytes(file, "x", 1);
    r = import_md(dst, file);
    (void)snprintf(want, sizeof want, "can't read \\\"%s\\\": Not a directory.", file);
    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STR_CONTAINS(r.out, want);
    cmd_result_free(&r);
    r = import_md(dst, gone);
    (void)snprintf(want, sizeof want, "can't read \\\"%s\\\": No such file or directory.", gone);
    ASSERT_STR_CONTAINS(r.out, want);
    cmd_result_free(&r);
    free(file);
    free(gone);
    free(dst);
}

/* A warning import_entry_skipped for one entry, in the JSON envelope. */
static void then_skipped(const CmdResult *r, const char *entry, const char *reason)
{
    char want[WANT_BUF];
    const char *because = "not a file, folder, or symlink that remember can import";

    if (strcmp(reason, "symlink") == 0) {
        because = "a symlink, and remember doesn't follow symlinks";
    } else if (strcmp(reason, "directory") == 0) {
        because = "a folder";
    } else if (strcmp(reason, "not_text") == 0) {
        because = "not text that remember can read";
    }

    (void)snprintf(want, sizeof want,
                   "{\"code\":\"import_entry_skipped\",\"message\":\"\\\"%s\\\" was skipped "
                   "because it is %s.\","
                   "\"detail\":{\"entry\":\"%s\",\"reason\":\"%s\"}}",
                   entry, because, entry, reason);
    ASSERT_STR_CONTAINS(r->out, want);
}

/* decision:2026-12-22-markdown-import-any-readable-entry: a symlink (never followed) and a
   folder are skipped, one warning each, and the import still succeeds. */
TEST(import_md_skips_symlinks_and_folders_with_one_warning_each)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-plain");
    char path[PATH_BUF];
    CmdResult r;

    put(dir, "a.md", MD_A);
    (void)snprintf(path, sizeof path, "%s/folder.md", dir);
    ASSERT_EQ_INT(mkdir(path, DIR_MODE), 0);
    (void)snprintf(path, sizeof path, "%s/link.md", dir);
    ASSERT_EQ_INT(symlink("a.md", path), 0);
    (void)snprintf(path, sizeof path, "%s/dangling", dir);
    ASSERT_EQ_INT(symlink("nowhere", path), 0);
    r = import_md(dst, dir);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":1,");
    ASSERT_STR_CONTAINS(r.out, "\"skipped\":0,");
    then_skipped(&r, "dangling", "symlink");
    then_skipped(&r, "folder.md", "directory");
    then_skipped(&r, "link.md", "symlink");
    cmd_result_free(&r);
    drop_dir(dir);
    free(dst);
}

TEST(import_md_a_skipped_entry_is_a_warning_in_the_plain_output_too)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-plainwarn");
    char path[PATH_BUF];
    const char *args[] = {"import", "--from-md", dir};
    CmdResult r;

    put(dir, "a.md", MD_A);
    (void)snprintf(path, sizeof path, "%s/link", dir);
    ASSERT_EQ_INT(symlink("a.md", path), 0);
    r = fixed_run(dst, args, sizeof args / sizeof args[0]);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(
        r.err, "remember: warning: \"link\" was skipped because it is a symlink, and remember "
               "doesn't follow symlinks.");
    cmd_result_free(&r);
    drop_dir(dir);
    free(dst);
}

/* A socket is skipped with reason device (decision:2026-12-23-pr96-socket-reason-device). */
TEST(import_md_skips_a_socket_as_other)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-sock");
    char path[PATH_BUF];
    struct sockaddr_un addr;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CmdResult r;

    if (fd < 0) {
        ASSERT_TRUE(fd >= 0);
        return;
    }
    put(dir, "a.md", MD_A);
    (void)snprintf(path, sizeof path, "%s/s", dir);
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof addr.sun_path) {
        (void)close(fd); /* a long TMPDIR (macOS sun_path is 104 bytes): no socket to make */
        drop_dir(dir);
        free(dst);
        return;
    }
    (void)snprintf(addr.sun_path, sizeof addr.sun_path, "%s", path);
    ASSERT_EQ_INT(bind(fd, (const struct sockaddr *)&addr, sizeof addr), 0);
    r = import_md(dst, dir);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":1,");
    then_skipped(&r, "s", "device");
    cmd_result_free(&r);
    (void)close(fd);
    drop_dir(dir);
    free(dst);
}

/* decision:2026-12-23-pr96-non-utf8-skip-with-warning: a binary file and a Latin-1 file are not
   text. Each is skipped with one warning, is not a bad record, and the other files import. */
TEST(import_md_skips_a_file_that_is_not_utf8_text_and_imports_the_rest)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-nottext");
    CmdResult r;

    put(dir, "a.md", MD_A);
    put(dir, "latin1.md", "caf\xe9\n");
    put(dir, "binary.bin", "\x89PNG\r\n\x1a\n\xff\xfe");
    r = import_md(dst, dir);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":1,");
    ASSERT_STR_CONTAINS(r.out, "\"skipped\":0,");
    then_skipped(&r, "latin1.md", "not_text");
    then_skipped(&r, "binary.bin", "not_text");
    cmd_result_free(&r);
    drop_dir(dir);
    free(dst);
}

/* A device file cannot be made without root, so the classifier is checked on its own. */
TEST(import_entry_skip_reason_names_each_kind_of_entry)
{
    ASSERT_TRUE(import_entry_skip_reason(S_IFREG) == NULL);
    ASSERT_TRUE(import_entry_skip_reason(S_IFIFO) == NULL);
    ASSERT_STREQ(import_entry_skip_reason(S_IFLNK), "symlink");
    ASSERT_STREQ(import_entry_skip_reason(S_IFDIR), "directory");
    ASSERT_STREQ(import_entry_skip_reason(S_IFCHR), "device");
    ASSERT_STREQ(import_entry_skip_reason(S_IFBLK), "device");
    ASSERT_STREQ(import_entry_skip_reason(S_IFSOCK), "device");
}

/* R2 A: an entry name that is not UTF-8 is printed as U+FFFD, so --json stays valid. */
TEST(import_md_a_skipped_entry_with_a_bad_name_keeps_the_json_valid)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-badname");
    char path[PATH_BUF];
    CmdResult r;

    put(dir, "a.md", MD_A);
    (void)snprintf(path, sizeof path, "%s/x\xff", dir);
    if (mkdir(path, DIR_MODE) != 0) {
        ASSERT_EQ_INT(errno, EILSEQ); /* macOS refuses a name that is not UTF-8 */
        drop_dir(dir);
        free(dst);
        return;
    }
    r = import_md(dst, dir);
    ASSERT_EQ_INT(r.exit_code, 0);
    then_skipped(&r, "x\xef\xbf\xbd", "directory");
    cmd_result_free(&r);
    drop_dir(dir);
    free(dst);
}

/* A symlinked bin folder counts as missing (R5 B): nothing outside the export folder is read. */
TEST(import_md_a_symlinked_bin_folder_is_treated_as_missing)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-linkbin");
    char *outside = given_dir(dst, "-outside");
    char path[PATH_BUF];
    CmdResult r;

    put(outside, "secret.md", FM(ID_B, "[]") "Outside the export folder\n");
    put(dir, "expired/a.md", MD_A);
    (void)snprintf(path, sizeof path, "%s/memories", dir);
    ASSERT_EQ_INT(symlink(outside, path), 0);
    r = import_md(dst, dir);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":1,");
    ASSERT_TRUE(strstr(r.out, "import_entry_skipped") == NULL);
    then_query(dst, "SELECT body FROM entries;", "Alpha");
    cmd_result_free(&r);
    drop_dir(dir);
    drop_dir(outside);
    free(dst);
}

/* With no real bin folder, the symlink is an entry of the folder like any other. */
TEST(import_md_a_symlinked_bin_folder_alone_is_a_skipped_symlink_entry)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-linkonly");
    char *outside = given_dir(dst, "-outside2");
    char path[PATH_BUF];
    CmdResult r;

    put(outside, "secret.md", FM(ID_B, "[]") "Outside the export folder\n");
    put(dir, "a.md", MD_A);
    (void)snprintf(path, sizeof path, "%s/deleted", dir);
    ASSERT_EQ_INT(symlink(outside, path), 0);
    r = import_md(dst, dir);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":1,");
    then_skipped(&r, "deleted", "symlink");
    cmd_result_free(&r);
    drop_dir(dir);
    drop_dir(outside);
    free(dst);
}

enum {
    FAULT_BUF = 32,
    JOIN_SITES = 8,
    WRITER_POLL_NS = 5000000L,
    WRITER_PAUSE_NS = 100000000L,
    WRITER_ALARM_S = 20
};

static void nap(long ns)
{
    const struct timespec pause = {.tv_sec = 0, .tv_nsec = ns};

    (void)nanosleep(&pause, NULL);
}

/* Returns once the reader has taken every byte written to fd (the FIFO is empty). */
static void wait_until_read(int fd)
{
    int unread = 1;

    // NOLINTNEXTLINE(misc-include-cleaner) FIONREAD comes from <sys/ioctl.h> on macOS and Linux
    while (ioctl(fd, FIONREAD, &unread) == 0 && unread > 0) {
        nap(WRITER_POLL_NS);
    }
}

/* A writer that holds the FIFO open from the start (a reader that opens a FIFO nobody has open
   for writing sees the end of the file at once). The child sends the first part, waits until
   the reader has taken it, pauses so the reader must wait for more, sends the second part,
   waits until that is taken too, then closes. No data is dropped, however late the reader
   opens. The parent lets go of its own copy at once, so the child's is the only one left. */
static pid_t fifo_writer(const char *path, const char *const parts[2])
{
    int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC); /* never blocks: its own reader */
    pid_t pid = -1;

    ASSERT_TRUE(fd >= 0);
    pid = fork();
    if (pid == 0) {
        (void)alarm(WRITER_ALARM_S);
        (void)write(fd, parts[0], strlen(parts[0]));
        wait_until_read(fd);
        nap(WRITER_PAUSE_NS);
        (void)write(fd, parts[1], strlen(parts[1]));
        wait_until_read(fd);
        (void)close(fd);
        _exit(0);
    }
    (void)close(fd);
    return pid;
}

/* FIFOs are read as a stream (Itay's 2026-11-25 unix-pipes decision): the reader waits
   for a writer that is slow, and takes everything until it closes. */
TEST(import_md_reads_a_fifo_entry_as_a_stream)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-fifo");
    char path[PATH_BUF];
    const char *const parts[2] = {FM(ID_B, "[]") "From ", "a pipe\n"};
    pid_t writer = 0;
    CmdResult r;

    put(dir, "a.md", MD_A);
    (void)snprintf(path, sizeof path, "%s/piped", dir);
    ASSERT_EQ_INT(mkfifo(path, 0600), 0);
    writer = fifo_writer(path, parts);
    r = import_md(dst, dir);
    (void)waitpid(writer, NULL, 0);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":2,");
    ASSERT_TRUE(strstr(r.out, "import_entry_skipped") == NULL);
    then_query(dst, "SELECT body FROM entries WHERE id = '" ID_B "';", "From a pipe");
    cmd_result_free(&r);
    drop_dir(dir);
    free(dst);
}

/* A FIFO nobody writes to reads as empty: a bad record, not a hang. */
TEST(import_md_a_fifo_with_no_writer_is_an_empty_file)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-fifo0");
    char path[PATH_BUF];
    CmdResult r;

    put(dir, "a.md", MD_A);
    (void)snprintf(path, sizeof path, "%s/quiet", dir);
    ASSERT_EQ_INT(mkfifo(path, 0600), 0);
    r = import_md(dst, dir);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":1,\"updated\":0,\"unchanged\":0,");
    ASSERT_STR_CONTAINS(
        r.out, "\"errors\":[{\"file\":\"quiet\",\"line\":1,\"message\":\"body is empty\"}]");
    cmd_result_free(&r);
    drop_dir(dir);
    free(dst);
}

/* decision:2026-12-30-pr96-nul-makes-the-record-bad: a file with a NUL byte is a bad record and the
   other files import; so is one whose front matter holds a \u0000 escape, wherever it sits. */
TEST(import_md_a_file_with_a_nul_byte_is_a_bad_record)
{
    static const char nul_file[] = "---\nid: null\n---\nx\0y\n";

    then_md_bad_bytes(nul_file, sizeof nul_file - 1U, 1, "contains a NUL byte");
}

TEST(import_md_a_nul_escape_in_front_matter_is_a_bad_record)
{
    then_md_bad(FM_TOP "key: \"a\\u0000b\"\n---\nb\n", 3, "invalid front matter");
    then_md_bad(FM_TOP "source: \"a\\u0000b\"\n---\nb\n", 3, "invalid front matter");
    then_md_bad(FM_TOP "source: [oops, \"\\u0000\"]\n---\nb\n", 3, "invalid front matter");
    then_md_bad(FM_TOP "source:\"a\\u0000b\"\n---\nb\n", 3, "invalid front matter");
    then_md_bad(FM_TOP "foo: 1\nbar: \"\\u0000\"\n---\nb\n", 4, "invalid front matter");
    then_md_bad(FM_TOP "foo: \\u0000\n---\nb\n", 3, "invalid front matter");
}

/* A file with a NUL byte is a bad record before it is looked at as text: not a not_text skip. */
TEST(import_md_a_file_with_a_nul_byte_and_invalid_utf8_is_a_bad_record)
{
    static const char file[] = "\377\0\n";

    then_md_bad_bytes(file, sizeof file - 1U, 1, "contains a NUL byte");
}

/* A settings file has no record to skip: a NUL in it is import_parse for the whole import. */
TEST(import_md_a_settings_json_with_a_nul_byte_is_import_parse)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-nulset");
    char path[PATH_BUF];
    static const char text[] = "{\"format\":\"remember-settings-export\"\0}";
    CmdResult r;

    put(dir, "a.md", MD_A);
    (void)snprintf(path, sizeof path, "%s/settings.json", dir);
    write_bytes(path, text, sizeof text - 1U);
    r = import_md(dst, dir);
    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STR_CONTAINS(r.out, "\"import_parse\"");
    cmd_result_free(&r);
    then_empty_brain(dst);
    drop_dir(dir);
    free(dst);
}

/* decision:2026-12-29-pr96-frontmatter-and-links: the value of an unknown field is not checked
   for JSON, only for a \u0000 escape. */
TEST(import_md_an_unknown_field_with_a_value_that_is_not_json_is_imported)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-unkjson");
    CmdResult r;

    put(dir, "a.md", "---\nid: null\nunknown: definitely not json\n---\nbody\n");
    put(dir, "b.md", "---\nid: null\nother: \"a\\\\u0000b\"\n---\nbody two\n"); /* \\u0000 */
    r = import_md(dst, dir);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":2,");
    cmd_result_free(&r);
    drop_dir(dir);
    free(dst);
}

TEST(import_md_a_link_whose_from_is_null_is_invalid)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-fromnull");
    CmdResult r;

    put(dir, "a.md",
        FM(ID_A, "[{\"to\":\"" ID_B "\",\"kind\":\"cites\",\"from\":null}]") "Alpha\n");
    put(dir, "b.md", FM(ID_B, "[]") "Beta\n");
    r = import_md(dst, dir);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":2,");
    then_error(&r, "\"file\":\"a.md\",\"line\":13,\"message\":\"invalid link\"");
    cmd_result_free(&r);
    drop_dir(dir);
    free(dst);
}

TEST(import_md_origin_is_the_folder_name)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-origin");
    char slashed[PATH_BUF];
    CmdResult r;

    put(dir, "memories/a.md", MD_A);
    (void)snprintf(slashed, sizeof slashed, "%s/", dir);
    r = import_md(dst, slashed);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":1,");
    cmd_result_free(&r);
    {
        const char *args[] = {"--json", "import", "--from-md", slashed, "--origin", "mine"};
        char *dst2 = given_brain();

        put(dir, "memories/b.md", FM(ID_B, "[]") "Alpha\n");
        put(dir, "memories/c.md", FM(FIXTURE_ID("0000000000c3"), "[]") "Alpha\n");
        r = fixed_run(dst2, args, sizeof args / sizeof args[0]);
        ASSERT_STR_CONTAINS(r.out, "\"conflicts\":{\"count\":2,");
        ASSERT_STR_CONTAINS(r.out, "\"origin\":\"mine\"");
        cmd_result_free(&r);
        free(dst2);
    }
    {
        const char *args[] = {"--json", "import", "--from-md", slashed};
        char *dst2 = given_brain();

        r = fixed_run(dst2, args, sizeof args / sizeof args[0]);
        ASSERT_STR_CONTAINS(r.out, "\"origin\":\"test.db-origin\"");
        cmd_result_free(&r);
        free(dst2);
    }
    drop_dir(dir);
    free(dst);
}

TEST(import_md_round_trip_keeps_memories_links_and_the_settings_tombstone)
{
    char *src = make_temp_db_path();
    char *dst = given_brain();
    char *out = NULL;
    CmdResult r;

    ASSERT_TRUE(src != NULL);
    fixture_roundtrip_build(src);
    fixture_roundtrip_add_tombstone(src);
    out = harness_side_path(src, "-rt-md");
    {
        const char *args[] = {"export",         "--format", "md", "--out", out, "--include-expired",
                              "--include-trash"};
        r = run_remember(src, args, sizeof args / sizeof args[0], NULL);
    }
    ASSERT_EQ_INT(r.exit_code, 0);
    cmd_result_free(&r);
    {
        const char *args[] = {"import", "--from-md", out};
        r = run_remember(dst, args, sizeof args / sizeof args[0], NULL);
    }
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STREQ(r.out, "inserted 5 updated 0 unchanged 0 conflicts 0 rejected 0 skipped 0\n");
    cmd_result_free(&r);
    then_same(src, dst, RT_MEMORIES);
    then_same(src, dst, RT_TAGS);
    /* Folders read in name order, so local ids differ: a related link is told by its sorted ends.
     */
    then_same(src, dst,
              "SELECT group_concat(x, ';') FROM (SELECT CASE WHEN l.kind = 'related' AND f.id > "
              "t.id THEN t.id || '>' || f.id ELSE f.id || '>' || t.id END || ':' || l.kind AS x "
              "FROM entry_links AS l JOIN entries AS f ON f.local_id = l.from_id JOIN entries AS "
              "t ON t.local_id = l.to_id WHERE l.deleted_at IS NULL ORDER BY x);");
    then_same(src, dst, "SELECT key || '|' || value || '|' || deleted_at FROM settings;");
    drop_dir(out);
    free(src);
    free(dst);
}

TEST(import_md_leaves_the_destination_device_id_unchanged)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-dev");
    char *side = harness_sidecar_path(dst);
    size_t blen = 0;
    size_t alen = 0;
    char *before = harness_read_file(side, &blen);
    char *after = NULL;
    CmdResult r;

    put(dir, "a.md", MD_A);
    r = import_md(dst, dir);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":1");
    after = harness_read_file(side, &alen);
    ASSERT_TRUE(before != NULL && after != NULL && alen == blen &&
                memcmp(after, before, blen) == 0);
    cmd_result_free(&r);
    free(before);
    free(after);
    free(side);
    drop_dir(dir);
    free(dst);
}

/* ---- Unreadable input and allocation failures ---- */

TEST(import_md_a_bin_folder_that_cannot_be_opened_names_the_path)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-noopen");
    char sub[PATH_BUF];
    char want[WANT_BUF];
    CmdResult r;

    if (geteuid() == 0U) {
        free(dir);
        free(dst);
        return; /* root opens any folder */
    }
    put(dir, "memories/a.md", MD_A);
    (void)snprintf(sub, sizeof sub, "%s/memories", dir);
    ASSERT_EQ_INT(chmod(sub, 0), 0);
    r = import_md(dst, dir);
    (void)snprintf(want, sizeof want, "can't read \\\"%s\\\": Permission denied.", dir);
    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STR_CONTAINS(r.out, "Permission denied.");
    cmd_result_free(&r);
    then_empty_brain(dst);
    ASSERT_EQ_INT(chmod(sub, DIR_MODE), 0);
    drop_dir(dir);
    free(dst);
}

/* readdir ends a listing with NULL both at the end and on a failure: the failure is the error. */
TEST(import_md_a_folder_listing_that_fails_names_the_folder)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-readdir");
    char want[WANT_BUF];
    const char *args[] = {"--json", "import", "--from-md", dir};
    CmdResult r;

    put(dir, "a.md", MD_A);
    // NOLINTBEGIN(concurrency-mt-unsafe) the child inherits this process-global
    (void)setenv("REMEMBER_TEST_EXPORT_FAIL", "readdir:5", 1);
    r = fixed_run(dst, args, sizeof args / sizeof args[0]);
    (void)unsetenv("REMEMBER_TEST_EXPORT_FAIL");
    // NOLINTEND(concurrency-mt-unsafe)
    (void)snprintf(want, sizeof want, "can't read \\\"%s\\\": Input/output error.", dir);
    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STR_CONTAINS(r.out, want);
    cmd_result_free(&r);
    then_empty_brain(dst);
    drop_dir(dir);
    free(dst);
}

TEST(import_md_a_file_that_cannot_be_read_fails_the_import)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-noread");
    char file[PATH_BUF];
    char want[WANT_BUF];
    CmdResult r;

    if (geteuid() == 0U) {
        free(dir);
        free(dst);
        return;
    }
    put(dir, "a.md", MD_A);
    put(dir, "b.md", FM(ID_B, "[]") "Beta\n");
    (void)snprintf(file, sizeof file, "%s/b.md", dir);
    ASSERT_EQ_INT(chmod(file, 0), 0);
    r = import_md(dst, dir);
    (void)snprintf(want, sizeof want, "can't read \\\"%s\\\": Permission denied.", file);
    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STR_CONTAINS(r.out, want);
    cmd_result_free(&r);
    then_empty_brain(dst);
    drop_dir(dir);
    free(dst);
}

/* decision:2026-12-28-pr96-import-spec-holes, 1A: a folder that can be listed but not searched
   (mode 444) makes every entry's type unreadable. That is an unreadable entry, not a device. */
TEST(import_md_a_folder_that_cannot_be_searched_fails_the_import)
{
    static const char *const subs[] = {"", "memories"};
    size_t i = 0;

    if (geteuid() == 0U) {
        return;
    }
    for (i = 0; i < sizeof subs / sizeof subs[0]; i++) {
        char *dst = given_brain();
        char *dir = given_dir(dst, "-nosearch");
        char folder[PATH_BUF];
        char want[WANT_BUF];
        CmdResult r;

        put(dir, subs[i][0] == '\0' ? "a.md" : "memories/a.md", MD_A);
        (void)snprintf(folder, sizeof folder, "%s%s%s", dir, subs[i][0] == '\0' ? "" : "/",
                       subs[i]);
        ASSERT_EQ_INT(chmod(folder, 0444), 0);
        r = import_md(dst, dir);
        /* the source folder fails at its settings.json; a bin folder fails at its entry */
        (void)snprintf(want, sizeof want, "can't read \\\"%s/%s\\\": Permission denied.", dir,
                       subs[i][0] == '\0' ? "settings.json" : "memories/a.md");
        ASSERT_EQ_INT(r.exit_code, 1);
        ASSERT_STR_CONTAINS(r.out, want);
        cmd_result_free(&r);
        (void)chmod(folder, DIR_MODE);
        then_empty_brain(dst);
        drop_dir(dir);
        free(dst);
    }
}

/* decision:2026-12-28-pr96-import-spec-holes, 1A: a settings.json whose existence cannot be checked
   (the folder can be listed, not searched) is unreadable, not absent. */
TEST(import_md_a_settings_json_that_cannot_be_checked_fails_the_import)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-setnosearch");
    char want[WANT_BUF];
    CmdResult r;

    if (geteuid() == 0U) {
        free(dir);
        free(dst);
        return;
    }
    put(dir, "settings.json", "{}");
    ASSERT_EQ_INT(chmod(dir, 0444), 0);
    r = import_md(dst, dir);
    (void)snprintf(want, sizeof want, "can't read \\\"%s/settings.json\\\": Permission denied.",
                   dir);
    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STR_CONTAINS(r.out, want);
    cmd_result_free(&r);
    (void)chmod(dir, DIR_MODE);
    then_empty_brain(dst);
    drop_dir(dir);
    free(dst);
}

typedef int (*Reader)(const char *path, ImportDoc *doc, int *sys_errno);

/* How many records of a read are bad. */
static size_t bad_in(const ImportDoc *doc)
{
    size_t bad = 0;
    size_t i = 0;

    for (i = 0; i < doc->nentries; i++) {
        if (doc->entries[i].bad) {
            bad++;
        }
    }
    return bad;
}

/* The bad records of a read with no allocation failing. */
static size_t bad_count(Reader read, const char *path)
{
    ImportDoc doc;
    int err = 0;
    size_t bad = 0;

    if (read(path, &doc, &err) == 0) {
        bad = bad_in(&doc);
        import_doc_free(&doc);
    }
    return bad;
}

/* Fail the nth allocation, for each n until the read succeeds: every earlier run is the
   out-of-memory failure, leaves nothing behind (the sanitizers watch), and the run that
   succeeds holds want_entries memories. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the reader, the path, the count
static void sweep_reader(Reader read, const char *path, size_t want_entries)
{
    enum { SWEEP_MAX = 4000 };
    size_t clean_bad = bad_count(read, path);
    int n = 0;

    for (n = 0; n < SWEEP_MAX; n++) {
        ImportDoc doc;
        int err = 0;
        int rc = 0;

        test_alloc_fail_after(n);
        rc = read(path, &doc, &err);
        test_alloc_fail_after(-1);
        if (rc == 0) {
            bool same = (bad_in(&doc) == clean_bad);

            /* An allocation failure that only turns a record bad is not the end of the sweep. */
            ASSERT_EQ_INT(doc.nentries, want_entries);
            import_doc_free(&doc);
            if (same) {
                ASSERT_TRUE(n > 0);
                return;
            }
            continue;
        }
        ASSERT_EQ_INT(rc, -1);
        ASSERT_EQ_INT(err, ENOMEM);
        import_doc_free(&doc);
    }
    ASSERT_TRUE(n < SWEEP_MAX);
}

/* A read that fails for its own reason (want) whatever else fails first: every earlier allocation
   failure is out of memory, and the first read that gets past them ends with want. */
static void sweep_failure(Reader read, const char *path, int want)
{
    enum { SWEEP_MAX = 4000 };
    int n = 0;

    for (n = 0; n < SWEEP_MAX; n++) {
        ImportDoc doc;
        int err = 0;
        int rc = 0;

        test_alloc_fail_after(n);
        rc = read(path, &doc, &err);
        test_alloc_fail_after(-1);
        ASSERT_EQ_INT(rc, -1);
        if (err == want) {
            import_doc_free(&doc);
            return;
        }
        ASSERT_EQ_INT(err, ENOMEM);
        import_doc_free(&doc);
    }
    ASSERT_TRUE(n < SWEEP_MAX);
}

TEST(import_csv_a_settings_file_that_cannot_be_read_survives_every_allocation_failure)
{
    char *dst = given_brain();
    char *src = harness_side_path(dst, "-sweepbad.csv");
    char *set = harness_side_path(dst, "-sweepbad.csv.settings.json");
    const char *text = CSV_HEAD "\r\n" ROW(Q(ID_A), "", Q("a"), "", "", "");

    write_bytes(src, text, strlen(text));
    ASSERT_EQ_INT(mkdir(set, DIR_MODE), 0); /* a folder where the settings file should be */
    sweep_failure(import_read_csv, src, EINVAL);
    ASSERT_EQ_INT(rmdir(set), 0);
    free(set);
    free(src);
    free(dst);
}

/* No current settings file: the old-style name check runs, including its allocations. */
TEST(import_csv_old_style_check_survives_every_allocation_failure)
{
    char *dst = given_brain();
    char *src = harness_side_path(dst, "-oldcheck.csv");
    const char *text = CSV_HEAD "\r\n" ROW(Q(ID_A), "", Q("a"), "", "", "");

    write_bytes(src, text, strlen(text));
    sweep_reader(import_read_csv, src, 1U);
    free(src);
    free(dst);
}

/* An old-style sidecar refuses the import; every allocation on that path is out of memory. */
TEST(import_csv_old_style_refusal_survives_every_allocation_failure)
{
    char *dst = given_brain();
    char *src = harness_side_path(dst, "-oldrefuse.csv");
    char *old = harness_side_path(dst, "-oldrefuse.settings.json");
    const char *text = CSV_HEAD "\r\n" ROW(Q(ID_A), "", Q("a"), "", "", "");

    write_bytes(src, text, strlen(text));
    write_bytes(old, SETTINGS_DOC(POOL_ROW("400", "null")),
                strlen(SETTINGS_DOC(POOL_ROW("400", "null"))));
    sweep_reader(import_read_csv, src, 0U);
    free(old);
    free(src);
    free(dst);
}

TEST(import_csv_reader_survives_every_allocation_failure)
{
    char *dst = given_brain();
    char *src = harness_side_path(dst, "-sweep.csv");
    char *set = harness_side_path(dst, "-sweep.csv.settings.json");
    const char *text =
        CSV_HEAD "\r\n" ROW(Q(ID_A), Q("k"), Q("a,\"\"q\"\""), Q("[\"\"t\"\"]"), "",
                            Q("[{\"\"to\"\":\"\"" ID_B "\"\",\"\"kind\"\":\"\"cites\"\"}]"))
            ROW(Q(ID_B), "", Q("b"), "", Q("{}"),
                "") ",,\"x\",\"[]\"\r\n"
                    ",,\"y\",,,\"{\"\"kind\"\":\"\"agent\"\",\"\"id\"\":\"\"u\"\"}\",,,,,,,\r\n";

    write_bytes(src, text, strlen(text));
    write_bytes(set, SETTINGS_DOC(POOL_ROW("400", "null")),
                strlen(SETTINGS_DOC(POOL_ROW("400", "null"))));
    sweep_reader(import_read_csv, src, 4U);
    free(set);
    free(src);
    free(dst);
}

TEST(import_md_reader_survives_every_allocation_failure)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-sweepmd");

    put(dir, "memories/a.md", FM(ID_A, "[{\"to\":\"" ID_B "\",\"kind\":\"cites\"}]") "Alpha\n");
    put(dir, "expired/b.md", "---\nid: \"" ID_B "\"\nsource: 1\n---\nBeta\n");
    put(dir, "deleted/c.md", "---\nkey: nope\n---\nbad\n");
    put(dir, "settings.json", SETTINGS_DOC(POOL_ROW("400", "null")));
    {
        static const char nul_file[] = "---\nid: null\n---\nx\0y\n"; /* a bad record */
        char path[PATH_BUF];

        (void)snprintf(path, sizeof path, "%s/memories/n.md", dir);
        write_bytes(path, nul_file, sizeof nul_file - 1U);
    }
    sweep_reader(import_read_md, dir, 4U);
    drop_dir(dir);
    free(dst);
}

TEST(import_md_a_file_that_cannot_be_read_survives_every_allocation_failure)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-sweepnoread");
    char file[PATH_BUF];

    if (geteuid() == 0U) {
        free(dir);
        free(dst);
        return; /* root reads any file */
    }
    put(dir, "a.md", MD_A);
    (void)snprintf(file, sizeof file, "%s/a.md", dir);
    ASSERT_EQ_INT(chmod(file, 0), 0);
    sweep_failure(import_read_md, dir, EACCES);
    drop_dir(dir);
    free(dst);
}

/* The settings file check that cannot run (no search permission) fails the import, and does so
   whatever allocation fails. */
TEST(import_md_a_settings_json_that_cannot_be_checked_survives_every_allocation_failure)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-sweepsetnosearch");

    if (geteuid() == 0U) {
        free(dir);
        free(dst);
        return;
    }
    put(dir, "settings.json", "{}");
    ASSERT_EQ_INT(chmod(dir, 0444), 0);
    sweep_failure(import_read_md, dir, EACCES);
    (void)chmod(dir, DIR_MODE);
    drop_dir(dir);
    free(dst);
}

/* A CSV whose name is so long that "<CSV file name>.settings.json" cannot exist is a CSV with no
   settings file (ENAMETOOLONG proves nothing is there), not a failure. */
TEST(import_csv_with_a_very_long_name_has_no_settings_file)
{
    enum { STEM = 251 };
    char *dst = given_brain();
    char *dir = given_dir(dst, "-longcsv");
    char path[PATH_BUF];
    const char *args[] = {"--json", "import", "--from-csv", path};
    char stem[STEM + 1];
    CmdResult r;

    (void)memset(stem, 'x', STEM);
    stem[STEM] = '\0';
    (void)snprintf(path, sizeof path, "%s/%s.csv", dir, stem);
    write_bytes(path, CSV_HEAD "\n", sizeof CSV_HEAD);
    r = fixed_run(dst, args, sizeof args / sizeof args[0]);
    ASSERT_EQ_INT(r.exit_code, 0);
    ASSERT_STR_CONTAINS(r.out, "\"inserted\":0,");
    cmd_result_free(&r);
    drop_dir(dir);
    free(dst);
}

/* A path too long to check as a whole (every name part is short) is a failure, not "no settings
   file": the import names the path (decision:2026-12-29-pr96-long-settings-path-error). */
TEST(import_csv_in_a_folder_path_too_long_to_check_is_import_parse)
{
    enum { PART = 100, STEM_MAX = 241, DEPTH = 41, SETTINGS_EXTRA = 14, SLACK = 5 };
    char *dst = given_brain();
    char *dir = given_dir(dst, "-deepcsv");
    char path[PATH_MAX + PATH_BUF];
    char fill[STEM_MAX + 1];
    const char *args[] = {"--json", "import", "--from-csv", path};
    size_t made[DEPTH];
    char real[PATH_MAX];
    size_t len = 0;
    /* the CSV path fits PATH_MAX, its ".settings.json" sibling (14 bytes longer) does not */
    size_t total = (size_t)PATH_MAX - SLACK;
    int depth = 0;
    CmdResult r;

    (void)memset(fill, 'd', STEM_MAX);
    fill[STEM_MAX] = '\0';
    /* the real path: a symlink in the way (macOS /var) would lengthen it past the calculation */
    ASSERT_TRUE(realpath(dir, real) != NULL);
    (void)snprintf(path, sizeof path, "%s", real);
    len = strlen(path);
    while (total - len - sizeof "/.csv" > (size_t)STEM_MAX && depth < DEPTH) {
        (void)snprintf(path + len, sizeof path - len, "/%.*s", PART, fill);
        len += PART + 1U;
        made[depth++] = len;
        ASSERT_EQ_INT(mkdir(path, DIR_MODE), 0);
    }
    (void)snprintf(path + len, sizeof path - len, "/%.*s.csv", (int)(total - len - sizeof "/.csv"),
                   fill);
    ASSERT_TRUE(strlen(path) + SETTINGS_EXTRA >= (size_t)PATH_MAX);
    write_bytes(path, CSV_HEAD "\n", sizeof CSV_HEAD);
    r = fixed_run(dst, args, sizeof args / sizeof args[0]);
    ASSERT_EQ_INT(r.exit_code, 1);
    ASSERT_STR_CONTAINS(r.out, "File name too long");
    cmd_result_free(&r);
    (void)remove(path);
    while (depth > 0) {
        path[made[--depth]] = '\0';
        (void)rmdir(path);
    }
    drop_dir(dir);
    free(dst);
}

/* The folder joins (the settings file, each bin folder, each entry) fail one at a time. The
   import ends in an error or a normal reply, and some join ends as out of memory. */
TEST(import_md_survives_every_failed_path_join)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-joins");
    const char *args[] = {"--json", "import", "--from-md", dir};
    char fail[FAULT_BUF];
    int nomem = 0;
    int site = 0;

    put(dir, "memories/a.md", MD_A);
    for (site = 1; site <= JOIN_SITES; site++) {
        CmdResult r;

        (void)snprintf(fail, sizeof fail, "join#%d:12", site);
        // NOLINTBEGIN(concurrency-mt-unsafe) the child inherits this process-global
        (void)setenv("REMEMBER_TEST_EXPORT_FAIL", fail, 1);
        r = fixed_run(dst, args, sizeof args / sizeof args[0]);
        (void)unsetenv("REMEMBER_TEST_EXPORT_FAIL");
        // NOLINTEND(concurrency-mt-unsafe)
        ASSERT_TRUE(r.exit_code == 0 || r.exit_code == 1);
        nomem += (strstr(r.out, "\"code\":\"out_of_memory\"") != NULL) ? 1 : 0;
        cmd_result_free(&r);
    }
    ASSERT_TRUE(nomem >= 2);
    drop_dir(dir);
    free(dst);
}

TEST(import_md_reader_survives_every_allocation_failure_in_a_flat_folder)
{
    char *dst = given_brain();
    char *dir = given_dir(dst, "-sweepflat");

    put(dir, "a.md", MD_A);
    put(dir, "b.md", "no front matter\n");
    put(dir, "sub/x", "a folder is skipped, and noted");
    put(dir, "latin1.txt", "caf\xe9\n");
    sweep_reader(import_read_md, dir, 2U);
    drop_dir(dir);
    free(dst);
}

TEST(import_json_reader_survives_every_allocation_failure)
{
    enum { JSON_BUF = 2048 };
    char *dst = given_brain();
    char *src = harness_side_path(dst, "-sweep.json");
    const char *entry_tail = "\"tags\":[\"t\"],\"created_by\":{\"kind\":\"human\",\"id\":null},"
                             "\"created_at\":\"2026-01-01T00:00:00.000Z\","
                             "\"updated_at\":\"2026-01-01T00:00:00.000Z\","
                             "\"expires_at\":null,\"deleted_at\":null,\"bin\":\"live\","
                             "\"version_vector\":{}}";
    char text[JSON_BUF];

    (void)snprintf(text, sizeof text,
                   "{\"format\":\"remember-export\",\"version\":1,\"brain_id\":\"" ID_A "\","
                   "\"exported_at\":\"2026-01-01T00:00:00.000Z\",\"engine\":\"0.2.0\",\"schema\":6,"
                   "\"bins\":{\"live\":2},\"entries\":["
                   "{\"id\":\"" ID_A "\",\"key\":\"k:a\",\"body\":\"a\",%s,"
                   "{\"id\":\"" ID_B "\",\"key\":\"k:b\",\"body\":\"b\",%s],"
                   "\"links\":[{\"from\":\"" ID_A "\",\"to\":\"" ID_B "\",\"kind\":\"cites\","
                   "\"created_at\":\"2026-01-01T00:00:00.000Z\","
                   "\"updated_at\":\"2026-01-01T00:00:00.000Z\"}]}\n",
                   entry_tail, entry_tail);
    write_bytes(src, text, strlen(text));
    sweep_reader(import_read_json, src, 2U);
    free(src);
    free(dst);
}

TEST(import_md_many_links_in_one_file_grow_the_list_by_doubling)
{
    enum { LINKS = 70, LINK_BUF = 8192, TEXT_BUF = 9000 };
    char *dst = given_brain();
    char *dir = given_dir(dst, "-manylinks");
    char links[LINK_BUF] = "[";
    char text[TEXT_BUF];
    ImportDoc doc;
    int err = 0;

    for (size_t i = 0; i < (size_t)LINKS; i++) {
        (void)strncat(links,
                      (i == 0U) ? "{\"to\":\"" ID_B "\",\"kind\":\"cites\"}"
                                : ",{\"to\":\"" ID_B "\",\"kind\":\"cites\"}",
                      sizeof links - strlen(links) - 1U);
    }
    (void)strncat(links, "]", sizeof links - strlen(links) - 1U);
    (void)snprintf(text, sizeof text, FM(ID_A, "%s") "Alpha\n", links);
    put(dir, "a.md", text);
    ASSERT_EQ_INT(import_read_md(dir, &doc, &err), 0);
    ASSERT_EQ_INT(doc.nlinks, (size_t)LINKS);
    /* the sanitizer-free test binary cannot see an overflow, so check the room itself */
    ASSERT_TRUE(doc.links_cap >= doc.nlinks);
    ASSERT_TRUE(doc.links_cap < doc.nlinks * 2U);
    import_doc_free(&doc);
    drop_dir(dir);
    free(dst);
}

void register_import_md_csv_tests(void)
{
    RUN_TEST(import_csv_inserts_a_row);
    RUN_TEST(import_csv_an_identical_row_takes_the_pairwise_max_of_the_vectors);
    RUN_TEST(import_csv_accepts_bom_with_crlf_and_plain_lf);
    RUN_TEST(import_csv_header_with_sync_id_is_import_parse);
    RUN_TEST(import_csv_header_must_be_exact);
    RUN_TEST(import_csv_header_only_imports_nothing);
    RUN_TEST(import_csv_quoted_cells_keep_commas_quotes_and_newlines);
    RUN_TEST(import_csv_strips_exactly_one_leading_apostrophe);
    RUN_TEST(import_csv_empty_cells_mean_absent);
    RUN_TEST(import_csv_column_count_is_a_bad_record_with_its_line);
    RUN_TEST(import_csv_a_row_with_too_many_cells_is_a_column_count_error);
    RUN_TEST(import_csv_unterminated_quote_swallows_the_rest_as_one_bad_record);
    RUN_TEST(import_csv_a_row_with_a_nul_byte_is_a_bad_record);
    RUN_TEST(import_csv_a_nul_byte_in_the_header_is_import_parse);
    RUN_TEST(import_csv_a_nul_byte_in_an_extra_cell_or_a_later_line_is_a_bad_record);
    RUN_TEST(import_csv_a_nul_escape_in_a_json_cell_is_a_bad_record);
    RUN_TEST(import_csv_bad_cells_are_bad_records);
    RUN_TEST(import_csv_an_ignored_updated_by_without_an_escape_imports);
    RUN_TEST(import_csv_links_come_from_the_row_id);
    RUN_TEST(import_csv_a_links_from_is_always_the_row_id);
    RUN_TEST(import_csv_a_row_without_id_cannot_source_a_link);
    RUN_TEST(import_csv_a_link_whose_from_is_null_is_invalid);
    RUN_TEST(import_md_a_link_whose_from_is_null_is_invalid);
    RUN_TEST(import_csv_a_link_with_a_repeated_member_is_a_duplicate_field);
    RUN_TEST(import_csv_missing_file_names_the_path);
    RUN_TEST(import_csv_leaves_the_destination_device_id_unchanged);
    RUN_TEST(import_csv_reads_the_settings_file_beside_it);
    RUN_TEST(import_csv_without_a_settings_file_writes_no_settings_row);
    RUN_TEST(import_csv_reads_no_other_settings_file_name);
    RUN_TEST(import_csv_old_style_settings_file_is_refused);
    RUN_TEST(import_csv_with_a_current_manifest_ignores_the_settings_file_of_another_export);
    RUN_TEST(import_csv_a_dot_in_the_folder_or_at_the_start_makes_no_old_style_name);
    RUN_TEST(import_csv_without_an_extension_reads_the_settings_file_beside_it);
    RUN_TEST(import_csv_without_an_extension_and_without_settings_imports);
    RUN_TEST(import_csv_leading_dot_name_reads_the_settings_file_beside_it);
    RUN_TEST(import_csv_current_settings_file_wins_over_an_old_style_name);
    RUN_TEST(import_csv_settings_file_that_is_no_settings_document_fails_the_import);
    RUN_TEST(import_csv_bad_setting_value_is_skipped_and_the_rest_writes);
    RUN_TEST(import_csv_settings_file_that_cannot_be_read_names_the_path);
    RUN_TEST(import_csv_round_trip_keeps_memories_links_and_the_settings_tombstone);
    RUN_TEST(import_md_reads_the_three_bin_folders_and_nothing_beside_them);
    RUN_TEST(import_md_reads_any_entry_that_can_be_read_as_text);
    RUN_TEST(import_md_skips_dot_files_silently);
    RUN_TEST(import_md_without_bin_folders_reads_every_entry_in_the_folder_but_settings_json);
    RUN_TEST(import_md_reads_front_matter_fields);
    RUN_TEST(import_md_a_leading_bom_is_dropped_before_the_front_matter);
    RUN_TEST(import_md_a_file_of_only_a_bom_is_an_empty_body);
    RUN_TEST(import_md_without_front_matter_the_whole_trimmed_file_is_the_body);
    RUN_TEST(import_md_bad_front_matter_names_its_line);
    RUN_TEST(import_md_bad_fields_name_their_front_matter_line);
    RUN_TEST(import_md_a_whole_file_problem_is_line_1);
    RUN_TEST(import_md_a_link_with_a_repeated_member_is_a_duplicate_field);
    RUN_TEST(import_md_a_repeated_id_in_a_later_file_names_the_id_line);
    RUN_TEST(import_md_links_come_from_the_file_id_and_name_the_links_line);
    RUN_TEST(import_md_unknown_front_matter_field_warns_once_and_still_imports);
    RUN_TEST(import_md_reads_settings_json_in_the_folder);
    RUN_TEST(import_md_without_settings_json_writes_no_settings_row);
    RUN_TEST(import_md_settings_json_that_is_no_settings_document_fails_the_import);
    RUN_TEST(import_md_bad_setting_value_is_skipped_and_the_rest_writes);
    RUN_TEST(import_md_settings_json_that_cannot_be_read_names_the_path);
    RUN_TEST(import_md_a_source_that_is_not_a_folder_names_the_path);
    RUN_TEST(import_md_skips_symlinks_and_folders_with_one_warning_each);
    RUN_TEST(import_md_a_skipped_entry_is_a_warning_in_the_plain_output_too);
    RUN_TEST(import_md_skips_a_socket_as_other);
    RUN_TEST(import_entry_skip_reason_names_each_kind_of_entry);
    RUN_TEST(import_md_a_skipped_entry_with_a_bad_name_keeps_the_json_valid);
    RUN_TEST(import_md_a_symlinked_bin_folder_is_treated_as_missing);
    RUN_TEST(import_md_a_symlinked_bin_folder_alone_is_a_skipped_symlink_entry);
    RUN_TEST(import_md_reads_a_fifo_entry_as_a_stream);
    RUN_TEST(import_md_a_fifo_with_no_writer_is_an_empty_file);
    RUN_TEST(import_md_a_file_with_a_nul_byte_is_a_bad_record);
    RUN_TEST(import_md_a_nul_escape_in_front_matter_is_a_bad_record);
    RUN_TEST(import_md_a_file_with_a_nul_byte_and_invalid_utf8_is_a_bad_record);
    RUN_TEST(import_md_a_settings_json_with_a_nul_byte_is_import_parse);
    RUN_TEST(import_md_an_unknown_field_with_a_value_that_is_not_json_is_imported);
    RUN_TEST(import_md_origin_is_the_folder_name);
    RUN_TEST(import_md_round_trip_keeps_memories_links_and_the_settings_tombstone);
    RUN_TEST(import_md_leaves_the_destination_device_id_unchanged);
    RUN_TEST(import_md_a_bin_folder_that_cannot_be_opened_names_the_path);
    RUN_TEST(import_md_a_folder_listing_that_fails_names_the_folder);
    RUN_TEST(import_md_a_file_that_cannot_be_read_fails_the_import);
    RUN_TEST(import_md_a_folder_that_cannot_be_searched_fails_the_import);
    RUN_TEST(import_md_a_settings_json_that_cannot_be_checked_fails_the_import);
    RUN_TEST(import_csv_old_style_check_survives_every_allocation_failure);
    RUN_TEST(import_csv_old_style_refusal_survives_every_allocation_failure);
    RUN_TEST(import_csv_reader_survives_every_allocation_failure);
    RUN_TEST(import_csv_a_settings_file_that_cannot_be_read_survives_every_allocation_failure);
    RUN_TEST(import_md_reader_survives_every_allocation_failure);
    RUN_TEST(import_md_reader_survives_every_allocation_failure_in_a_flat_folder);
    RUN_TEST(import_md_skips_a_file_that_is_not_utf8_text_and_imports_the_rest);
    RUN_TEST(import_md_a_file_that_cannot_be_read_survives_every_allocation_failure);
    RUN_TEST(import_md_a_settings_json_that_cannot_be_checked_survives_every_allocation_failure);
    RUN_TEST(import_csv_with_a_very_long_name_has_no_settings_file);
    RUN_TEST(import_csv_in_a_folder_path_too_long_to_check_is_import_parse);
    RUN_TEST(import_md_survives_every_failed_path_join);
    RUN_TEST(import_json_reader_survives_every_allocation_failure);
    RUN_TEST(import_md_many_links_in_one_file_grow_the_list_by_doubling);
}
