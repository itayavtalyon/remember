#include "api_table.h"
#include "cli.h"
#include "harness.h"
#include "register.h"
#include "remember_app.h"
#include "test.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The engine verb table (decision:2026-11-18-verb-ladder). Every top-level verb
   (k_commands) and every subcommand (k_subcommands) in src/cli.c has a row with
   plan `main` in specs/API-SURFACE.md; every such row names a verb or a
   subcommand that src/cli.c has; and its Rights equal app_command_class. */

enum {
    VT_CELLS = 9,         /* columns of the Verbs table */
    VT_CELL_MAX = 512,    /* one cell, unescaped */
    VT_MAX_WORDS = 4,     /* `remember a b c d` */
    VT_REPORT_MAX = 8192, /* every mismatch line of one check */
    VT_COL_COMMAND = 0,
    VT_COL_RIGHTS = 2,
    VT_COL_REST = 3,
    VT_COL_MCP = 4,
    VT_COL_PLAN = 5,
    VT_COL_REQUEST = 7,
    VT_COL_MEMBERS = 8,
    VT_REQ_CELLS = 4, /* columns of the requests that have no CLI verb */
    VT_ROWS_MAX = 128
};

static const char k_header[] = "| CLI command |";
static const char k_rule[] = "|---";

typedef struct {
    char *buf;
    size_t cap;
    size_t len;
    int count;
    char pad_[4]; /* explicit tail padding (kept -Wpadded-clean) */
} Report;

static void report_add(Report *r, const char *what, const char *subject)
{
    int n = snprintf(r->buf + r->len, r->cap - r->len, "%s: %s\n", what,
                     subject != NULL ? subject : "(unnamed)");

    r->count++;
    if (n > 0 && (size_t)n < r->cap - r->len) {
        r->len += (size_t)n;
    }
}

/* Splits one table line into cells. A `\|` inside a cell is a literal bar.
   Returns the cell count, or -1 when the line is not `| a | b | ... |`. */
static int split_cells(const char *line, size_t len, char cells[][VT_CELL_MAX], int max)
{
    size_t i = 1;
    int n = 0;
    size_t w = 0;

    if (len < 2 || line[0] != '|' || line[len - 1] != '|') {
        return -1;
    }
    while (i < len) {
        char c = line[i];
        if (c == '\\' && i + 1 < len && line[i + 1] == '|') {
            c = '|';
            i++;
        } else if (c == '|') {
            if (n >= max) {
                return -1;
            }
            while (w > 0 && cells[n][w - 1] == ' ') {
                w--;
            }
            cells[n][w] = '\0';
            n++;
            w = 0;
            i++;
            continue;
        }
        if (n < max && (w > 0 || c != ' ') && w + 1 < VT_CELL_MAX) {
            cells[n][w++] = c;
        }
        i++;
    }
    return n;
}

/* "`remember brain list`" -> words {"brain", "list"} in buf. Returns the word
   count, or 0 when the cell is not one code span that starts `remember `, has
   one space between words and at most VT_MAX_WORDS words. */
static int command_words(const char *cell, char buf[VT_CELL_MAX], const char *words[VT_MAX_WORDS])
{
    static const char k_prefix[] = "`remember ";
    size_t len = strlen(cell);
    int n = 0;
    char *p = buf;

    if (len < sizeof(k_prefix) || strncmp(cell, k_prefix, sizeof(k_prefix) - 1) != 0 ||
        cell[len - 1] != '`') {
        return 0;
    }
    (void)snprintf(buf, VT_CELL_MAX, "%.*s", (int)(len - sizeof(k_prefix)),
                   cell + sizeof(k_prefix) - 1);
    if (strchr(buf, '`') != NULL) {
        return 0;
    }
    while (*p != '\0') {
        if (*p == ' ' || n == VT_MAX_WORDS) {
            return 0;
        }
        words[n++] = p;
        p = strchr(p, ' ');
        if (p == NULL) {
            break;
        }
        *p++ = '\0';
    }
    return n;
}

static CliCommand dispatch_lookup(const char *name)
{
    int cmd = 0;

    for (cmd = CLI_CMD_NONE + 1; cmd < CLI_CMD_UNKNOWN; cmd++) {
        const char *have = cli_command_name((CliCommand)cmd);
        if (have != NULL && strcmp(have, name) == 0) {
            return (CliCommand)cmd;
        }
    }
    return CLI_CMD_UNKNOWN;
}

/* What the engine does to the brain for this verb, in the spec's words. */
static const char *engine_rights(CliCommand cmd, int argc, const char *const *argv)
{
    switch (app_command_class(cmd, argc, argv)) {
    case APP_CMD_NO_STORE:
        return "none";
    case APP_CMD_READ:
        return "read";
    case APP_CMD_WRITE:
        return "read-write";
    case APP_CMD_UNLISTED:
    default:
        return "unlisted";
    }
}

typedef struct {
    bool cmd[CLI_CMD_UNKNOWN + 1];
    bool sub[CLI_SUB_COUNT];
    bool table[VT_ROWS_MAX]; /* the rows of api_rows() that the spec has */
} Seen;

/* The members of a table row as the spec's cell writes them: `a`, `b[]` (an array), or none. */
static void format_members(const ApiRow *row, char out[VT_CELL_MAX])
{
    const ApiMember *m = row->members;
    size_t len = 0;

    out[0] = '\0';
    for (; m != NULL && m->name != NULL; m++) {
        const char *suffix = "";
        const char *sep = ", ";

        if (m->kind == API_ARR || m->kind == API_BIN1 || m->kind == API_BINN) {
            suffix = "[]";
        }
        if (len == 0) {
            sep = "";
        }
        len += (size_t)snprintf(out + len, VT_CELL_MAX - len, "%s`%s%s`", sep, m->name, suffix);
    }
    if (len == 0) {
        (void)snprintf(out, VT_CELL_MAX, "none");
    }
}

/* The table row of the command words, or NULL. */
static const ApiRow *table_row_of(const char *joined, size_t *index)
{
    size_t n = 0;
    const ApiRow *rows = api_rows(&n);
    size_t i = 0;

    for (i = 0; i < n; i++) {
        if (rows[i].cli != NULL && strcmp(rows[i].cli, joined) == 0) {
            *index = i;
            return &rows[i];
        }
    }
    return NULL;
}

/* A cell that must equal the table's text. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the cell, then the table's text
static void check_cell(Report *r, const char *what, const char *cell, const char *want,
                       const char *name)
{
    if (strcmp(cell, want) != 0) {
        report_add(r, what, name);
    }
}

/* A row on main names the CLI verb the table row dispatches to (the command, then the subcommand,
   as src/cli.c has them); a planned row dispatches to none. */
static void check_table_verb(const ApiRow *row, const char *joined, Report *r)
{
    char want[VT_CELL_MAX];
    bool main = strcmp(row->plan, "main") == 0;
    bool built = row->command != CLI_CMD_NONE;
    bool wrong = main != built;

    if (row->command == CLI_CMD_NONE) {
        want[0] = '\0';
    } else if (row->sub == CLI_SUB_NONE) {
        (void)snprintf(want, sizeof(want), "%s", cli_command_name(row->command));
    } else {
        (void)snprintf(want, sizeof(want), "%s %s", cli_command_name(row->command),
                       cli_subcommand_name(row->sub));
    }
    if (main && built && strcmp(want, joined) != 0) {
        wrong = true;
    }
    if (wrong) {
        report_add(r, "table row dispatches to another verb than its plan says", joined);
    }
}

/* The request, surface, plan and member cells of one spec row against the table (X1-2 A). */
// cppcheck-suppress constParameter ; C11 will not pass char[][N] as const char[][N]
static void check_table_row(char cells[][VT_CELL_MAX], const char *joined, Seen *seen, Report *r)
{
    size_t index = 0;
    const ApiRow *row = table_row_of(joined, &index);
    char members[VT_CELL_MAX];
    char request[VT_CELL_MAX];

    if (row == NULL) {
        report_add(r, "spec row has no table row", joined);
        return;
    }
    seen->table[index] = true;
    check_table_verb(row, joined, r);
    format_members(row, members);
    (void)snprintf(request, sizeof(request), "%s%s%s", row->request != NULL ? "`" : "",
                   row->request != NULL ? row->request : "-", row->request != NULL ? "`" : "");
    check_cell(r, "rights differ from the table", cells[VT_COL_RIGHTS], row->rights, joined);
    check_cell(r, "REST route differs from the table", cells[VT_COL_REST], row->rest, joined);
    check_cell(r, "MCP tool differs from the table", cells[VT_COL_MCP], row->mcp, joined);
    check_cell(r, "plan differs from the table", cells[VT_COL_PLAN], row->plan, joined);
    check_cell(r, "request type differs from the table", cells[VT_COL_REQUEST], request, joined);
    check_cell(r, "members differ from the table", cells[VT_COL_MEMBERS],
               row->request != NULL ? members : "-", joined);
}

// cppcheck-suppress constParameter ; C11 will not pass char[][N] as const char[][N]
static void check_row(char cells[][VT_CELL_MAX], const char *line, Seen *seen, Report *r)
{
    const char *words[VT_MAX_WORDS] = {NULL};
    const char *name = cells[VT_COL_COMMAND];
    const char *rights = cells[VT_COL_RIGHTS];
    char buf[VT_CELL_MAX];
    int n = command_words(name, buf, words);
    CliCommand cmd = CLI_CMD_UNKNOWN;

    if (n == 0) {
        report_add(r, "row has no `remember ...` command", line);
        return;
    }
    {
        char joined[VT_CELL_MAX];
        int w = 0;

        joined[0] = '\0';
        for (w = 0; w < n; w++) {
            (void)snprintf(joined + strlen(joined), sizeof(joined) - strlen(joined), "%s%s",
                           w > 0 ? " " : "", words[w]);
        }
        check_table_row(cells, joined, seen, r);
    }
    if (strcmp(rights, "none") != 0 && strcmp(rights, "read") != 0 &&
        strcmp(rights, "read-write") != 0) {
        report_add(r, "rights is not none, read or read-write", name);
        return;
    }
    if (strcmp(cells[VT_COL_PLAN], "main") != 0) {
        return;
    }
    cmd = dispatch_lookup(words[0]);
    if (cmd == CLI_CMD_UNKNOWN) {
        report_add(r, "plan main row names a verb the dispatch table lacks", words[0]);
        return;
    }
    seen->cmd[cmd] = true;
    if (n > 2) {
        report_add(r, "plan main row has more than one subcommand", name);
        return;
    }
    if (n == 2) {
        CliSub sub = cli_subcommand(cmd, 1, words + 1);

        if (sub == CLI_SUB_UNKNOWN) {
            report_add(r, "plan main row names a subcommand the CLI lacks", name);
            return;
        }
        seen->sub[sub] = true;
    }
    if (strcmp(engine_rights(cmd, n - 1, words + 1), rights) != 0) {
        report_add(r, "rights differ from the engine", name);
    }
}

/* The verb that a subcommand belongs to, then the subcommand, for a report. */
static void report_sub(Report *r, CliSub sub)
{
    char both[VT_CELL_MAX];

    (void)snprintf(both, sizeof(both), "%s %s", cli_command_name(cli_subcommand_parent(sub)),
                   cli_subcommand_name(sub));
    report_add(r, "subcommand has no plan main row", both);
}

/* One row of the requests section against the table row of that request. */
static void check_request_row(char cells[][VT_CELL_MAX], Seen *seen, Report *r)
{
    size_t n = 0;
    const ApiRow *rows = api_rows(&n);
    char members[VT_CELL_MAX];
    char request[VT_CELL_MAX];
    size_t i = 0;

    for (i = 0; i < n; i++) {
        (void)snprintf(request, sizeof(request), "`%s`",
                       rows[i].request != NULL ? rows[i].request : "");
        if (rows[i].cli == NULL && strcmp(request, cells[0]) == 0) {
            seen->table[i] = true;
            format_members(&rows[i], members);
            check_cell(r, "members differ from the table", cells[1], members, cells[0]);
            check_cell(r, "plan differs from the table", cells[2], rows[i].plan, cells[0]);
            return;
        }
    }
    report_add(r, "request row has no table row", cells[0]);
}

/* The requests that have no CLI verb: the section's rows, `| `type` | members | plan | why |`,
   against the table rows that have no cli (X1-10 B, plugin.warm). */
static void check_requests_section(const char *spec, Seen *seen, Report *r)
{
    static const char k_title[] = "\n## Requests without a CLI verb\n";
    static const char k_req_header[] = "| Request type |";
    char cells[VT_REQ_CELLS + 1][VT_CELL_MAX];
    const char *p = strstr(spec, k_title);
    const char *end = NULL;

    if (p == NULL) {
        report_add(r, "spec has no section", "## Requests without a CLI verb");
        return;
    }
    p += strlen(k_title);
    end = strstr(p, "\n## ");
    end = end != NULL ? end : p + strlen(p);
    while (p < end) {
        const char *newline = (const char *)memchr(p, '\n', (size_t)(end - p));
        size_t len = newline != NULL ? (size_t)(newline - p) : (size_t)(end - p);
        bool is_row = false;

        if (len > 0 && p[0] == '|' && strncmp(p, k_req_header, strlen(k_req_header)) != 0 &&
            strncmp(p, k_rule, sizeof(k_rule) - 1) != 0) {
            is_row = true;
        }

        if (is_row && split_cells(p, len, cells, VT_REQ_CELLS + 1) != VT_REQ_CELLS) {
            report_add(r, "request row does not have 4 cells", cells[0]);
        } else if (is_row) {
            check_request_row(cells, seen, r);
        }
        p += len + 1;
    }
}

/* A table row with a CLI verb that the spec's Verbs table lacks, or a request with no CLI verb
   that its section lacks. */
static void check_unseen_table_rows(const Seen *seen, Report *r)
{
    size_t n = 0;
    const ApiRow *rows = api_rows(&n);
    size_t i = 0;

    for (i = 0; i < n; i++) {
        if (!seen->table[i]) {
            report_add(r, "table row has no spec row",
                       rows[i].cli != NULL ? rows[i].cli : rows[i].request);
        }
    }
}

/* Every mismatch between src/cli.c and the `## Verbs` table of spec, one line
   each in out; returns their count. */
static int verb_table_mismatches(const char *spec, char *out, size_t outlen)
{
    char cells[VT_CELLS + 1][VT_CELL_MAX];
    Seen seen;
    Report r = {.buf = out, .cap = outlen, .len = 0, .count = 0, .pad_ = {0}};
    const char *p = spec != NULL ? strstr(spec, "\n## Verbs\n") : NULL;
    const char *end = NULL;
    int i = 0;

    memset(&seen, 0, sizeof(seen));
    out[0] = '\0';
    if (p == NULL) {
        report_add(&r, "spec has no section", "## Verbs");
        return r.count;
    }
    p += strlen("\n## Verbs\n");
    end = strstr(p, "\n## ");
    if (end == NULL) {
        end = p + strlen(p);
    }
    while (p < end) {
        const char *newline = (const char *)memchr(p, '\n', (size_t)(end - p));
        size_t len = (newline != NULL ? (size_t)(newline - p) : (size_t)(end - p));
        char line[VT_CELL_MAX * 2];

        (void)snprintf(line, sizeof(line), "%.*s", (int)len, p);
        if (len > 0 && p[0] == '|' && strncmp(p, k_header, sizeof(k_header) - 1) != 0 &&
            strncmp(p, k_rule, sizeof(k_rule) - 1) != 0) {
            if (split_cells(p, len, cells, VT_CELLS + 1) != VT_CELLS) {
                report_add(&r, "row does not have 9 cells", line);
            } else {
                check_row(cells, line, &seen, &r);
            }
        } else if (len > 0 && strchr(line, '|') != NULL && strstr(line, "remember ") != NULL) {
            report_add(&r, "line names a verb but is not a table row", line);
        }
        p += len + 1;
    }
    for (i = CLI_CMD_NONE + 1; i < CLI_CMD_UNKNOWN; i++) {
        if (!seen.cmd[i]) {
            report_add(&r, "dispatch verb has no plan main row", cli_command_name((CliCommand)i));
        }
    }
    for (i = CLI_SUB_UNKNOWN + 1; i < CLI_SUB_COUNT; i++) {
        if (!seen.sub[i]) {
            report_sub(&r, (CliSub)i);
        }
    }
    check_requests_section(spec, &seen, &r);
    check_unseen_table_rows(&seen, &r);
    return r.count;
}

/* The real spec (heap), or NULL after a failed assert. */
static char *given_spec(void)
{
    size_t len = 0;
    char *spec = harness_read_file(REMEMBER_SOURCE_DIR "/specs/API-SURFACE.md", &len);

    ASSERT_TRUE(spec != NULL);
    return spec;
}

/* spec with the cut bytes at `at` replaced by `to` (heap). Takes spec. */
static char *splice(char *spec, const char *at, size_t cut, const char *to)
{
    size_t len = strlen(spec) - cut + strlen(to) + 1;
    char *out = (char *)malloc(len);

    ASSERT_TRUE(out != NULL);
    if (out != NULL) {
        (void)snprintf(out, len, "%.*s%s%s", (int)(at - spec), spec, to, at + cut);
    }
    free(spec);
    return out;
}

/* spec with its first `from` replaced by `to`. Takes spec; NULL after a
   failed assert. */
static char *spec_edit(char *spec, const char *from, const char *to)
{
    const char *at = spec != NULL ? strstr(spec, from) : NULL;

    ASSERT_TRUE(at != NULL);
    if (at == NULL) {
        free(spec);
        return NULL;
    }
    return splice(spec, at, strlen(from), to);
}

/* spec with `from` replaced by `to` inside the row whose command cell is
   `remember <command>`. Takes spec; NULL after a failed assert. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the row, then from -> to
static char *row_edit(char *spec, const char *command, const char *from, const char *to)
{
    char anchor[VT_CELL_MAX];
    const char *row = NULL;
    const char *row_end = NULL;
    const char *at = NULL;

    (void)snprintf(anchor, sizeof(anchor), "\n| `remember %s` |", command);
    row = spec != NULL ? strstr(spec, anchor) : NULL;
    row_end = row != NULL ? strchr(row + 1, '\n') : NULL;
    at = row != NULL ? strstr(row + 1, from) : NULL;
    ASSERT_TRUE(at != NULL && row_end != NULL && at < row_end);
    if (at == NULL || row_end == NULL || at >= row_end) {
        free(spec);
        return NULL;
    }
    return splice(spec, at, strlen(from), to);
}

static char *given_row_edit(const char *command, const char *from, const char *to)
{
    return row_edit(given_spec(), command, from, to);
}

/* The count of mismatches is exact, and the report names the expected one. */
static void assert_mismatch(const char *spec, int want, const char *needle)
{
    char out[VT_REPORT_MAX];

    ASSERT_TRUE(spec != NULL);
    ASSERT_EQ_INT(verb_table_mismatches(spec, out, sizeof(out)), want);
    ASSERT_STR_CONTAINS(out, needle);
}

/* With REMEMBER_PRINT_API_ROWS set, print each table row as `cli|request|members` (the cells the
   spec's last two columns hold), to write them into specs/API-SURFACE.md. Otherwise a no-op. */
TEST(api_table_rows_print_when_asked)
{
    size_t n = 0;
    const ApiRow *rows = api_rows(&n);
    size_t i = 0;

    // NOLINTNEXTLINE(concurrency-mt-unsafe) single-threaded test process
    if (getenv("REMEMBER_PRINT_API_ROWS") == NULL) {
        return;
    }
    for (i = 0; i < n; i++) {
        char members[VT_CELL_MAX];

        format_members(&rows[i], members);
        (void)printf("%s|%s|%s\n", rows[i].cli != NULL ? rows[i].cli : "",
                     rows[i].request != NULL ? rows[i].request : "-",
                     rows[i].request != NULL ? members : "-");
    }
}

TEST(cli_verbs_match_api_surface)
{
    char out[VT_REPORT_MAX];
    char *spec = given_spec();

    ASSERT_EQ_INT(verb_table_mismatches(spec, out, sizeof(out)), 0);
    ASSERT_STREQ(out, "");
    free(spec);
}

/* Each entry of the subcommand table is found under its own parent and no
   other; no argument is NONE, a stranger is UNKNOWN. */
TEST(cli_subcommand_table_lookup)
{
    const char *list[] = {"list"};
    const char *null_arg[] = {NULL};
    int i = 0;

    for (i = CLI_SUB_UNKNOWN + 1; i < CLI_SUB_COUNT; i++) {
        const char *name = cli_subcommand_name((CliSub)i);

        ASSERT_TRUE(name != NULL);
        ASSERT_EQ_INT(cli_subcommand(cli_subcommand_parent((CliSub)i), 1, &name), i);
    }
    ASSERT_EQ_INT(cli_subcommand(CLI_CMD_BRAIN, 1, list), CLI_SUB_BRAIN_LIST);
    ASSERT_EQ_INT(cli_subcommand(CLI_CMD_SETTINGS, 1, list), CLI_SUB_SETTINGS_LIST);
    ASSERT_EQ_INT(cli_subcommand(CLI_CMD_DEVICE, 1, list), CLI_SUB_UNKNOWN);
    ASSERT_EQ_INT(cli_subcommand(CLI_CMD_BRAIN, 0, list), CLI_SUB_NONE);
    ASSERT_EQ_INT(cli_subcommand(CLI_CMD_BRAIN, 1, NULL), CLI_SUB_NONE);
    ASSERT_EQ_INT(cli_subcommand(CLI_CMD_BRAIN, 1, null_arg), CLI_SUB_NONE);
    ASSERT_TRUE(cli_subcommand_name(CLI_SUB_NONE) == NULL);
    ASSERT_TRUE(cli_subcommand_name(CLI_SUB_UNKNOWN) == NULL);
    ASSERT_TRUE(cli_subcommand_name(CLI_SUB_COUNT) == NULL);
    ASSERT_EQ_INT(cli_subcommand_parent(CLI_SUB_UNKNOWN), CLI_CMD_UNKNOWN);
    ASSERT_EQ_INT(cli_subcommand_parent(CLI_SUB_COUNT), CLI_CMD_UNKNOWN);
}

/* `brain list` and `brain prune` open no brain; `brain new-id` writes it. */
TEST(cli_brain_class_follows_the_subcommand)
{
    const char *list[] = {"list"};
    const char *prune[] = {"prune"};
    const char *new_id[] = {"new-id"};
    const char *sweep[] = {"sweep", "--all"};

    ASSERT_EQ_INT(app_command_class(CLI_CMD_BRAIN, 1, list), APP_CMD_NO_STORE);
    ASSERT_EQ_INT(app_command_class(CLI_CMD_BRAIN, 1, prune), APP_CMD_NO_STORE);
    ASSERT_EQ_INT(app_command_class(CLI_CMD_BRAIN, 1, new_id), APP_CMD_WRITE);
    ASSERT_EQ_INT(app_command_class(CLI_CMD_BRAIN, 2, sweep), APP_CMD_WRITE);
}

/* A top-level verb with no row: `tags` renamed to `tagz`. */
TEST(cli_verbs_dispatch_verb_without_row_fails)
{
    char *spec = given_row_edit("tags", "`remember tags`", "`remember tagz`");

    assert_mismatch(spec, 4, "dispatch verb has no plan main row: tags\n");
    free(spec);
}

/* A shipped row that src/cli.c lacks: a top-level verb, then a subcommand. */
TEST(cli_verbs_main_row_without_dispatch_verb_fails)
{
    char *verb = given_row_edit("sync peers", "| 44 |", "| main |");
    char *sub = given_row_edit("settings history", "`remember settings history`",
                               "`remember settings histories`");

    assert_mismatch(verb, 2, "plan main row names a verb the dispatch table lacks: sync\n");
    assert_mismatch(sub, 4,
                    "plan main row names a subcommand the CLI lacks: `remember settings "
                    "histories`\n");
    assert_mismatch(sub, 4, "subcommand has no plan main row: settings history\n");
    free(verb);
    free(sub);
}

/* A subcommand with no row: `device new` and `conflict accept` planned. */
TEST(cli_verbs_subcommand_without_row_fails)
{
    char *device = given_row_edit("device new", "| main |", "| 99 |");
    char *conflict = given_row_edit("conflict accept", "`remember conflict accept`",
                                    "`remember conflict resolve`");

    assert_mismatch(device, 2, "subcommand has no plan main row: device new\n");
    assert_mismatch(conflict, 4, "subcommand has no plan main row: conflict accept\n");
    free(device);
    free(conflict);
}

/* Rights: a read marked read-write, a write marked read, a no-brain verb
   marked read, a settings write marked read; a word outside the vocabulary
   fails on a planned row too. */
TEST(cli_verbs_rights_must_match_the_engine)
{
    char *get = given_row_edit("get", "| read |", "| read-write |");
    char *purge = given_row_edit("purge", "| read-write |", "| read |");
    char *brain = given_row_edit("brain list", "| none | none |", "| none | read |");
    char *set = given_row_edit("settings set", "| read-write |", "| read |");
    char *bad = given_row_edit("version", "| none | none |", "| none | write |");
    char *planned = given_row_edit("dispatch", "| read-write |", "| write |");

    assert_mismatch(get, 2, "rights differ from the engine: `remember get`\n");
    assert_mismatch(purge, 2, "rights differ from the engine: `remember purge`\n");
    assert_mismatch(brain, 2, "rights differ from the engine: `remember brain list`\n");
    assert_mismatch(set, 2, "rights differ from the engine: `remember settings set`\n");
    assert_mismatch(bad, 3, "rights is not none, read or read-write: `remember version`\n");
    assert_mismatch(planned, 2, "rights is not none, read or read-write: `remember dispatch`\n");
    free(get);
    free(purge);
    free(brain);
    free(set);
    free(bad);
    free(planned);
}

/* A row the parser cannot read fails loudly instead of being skipped: a
   missing cell, a missing trailing bar, a command without its code span, not
   after (or not spelled) `remember `, two spaces between words, an open or an
   inner backtick, five words, three words on a main row, a line outside the table form, no Verbs
   section, and no spec at all. */
TEST(cli_verbs_malformed_rows_fail)
{
    char out[VT_REPORT_MAX];
    char *cells = given_row_edit("tags", "| BIN |", "|");
    char *pipe = given_row_edit("tags", "the ladder. |", "the ladder.");
    char *span = given_row_edit("tags", "`remember tags`", "remember tags");
    char *word = given_row_edit("tags", "`remember tags`", "`tags`");
    char *cap = given_row_edit("tags", "`remember tags`", "`Remember tags`");
    char *spaces = given_row_edit("tags", "`remember tags`", "`remember  tags`");
    char *open = given_row_edit("tags", "`remember tags`", "`remember tags");
    char *inner = given_row_edit("tags", "`remember tags`", "`remember ta`gs`");
    char *five = given_row_edit("tags", "`remember tags`", "`remember tags a b c d`");
    char *loose = given_row_edit("tags", "| `remember tags` |", " x | `remember tags` |");
    char *three = given_row_edit("brain list", "`remember brain list`", "`remember brain list x`");
    char *nosection = spec_edit(given_spec(), "\n## Verbs\n", "\n## Verbz\n");

    assert_mismatch(cells, 3, "row does not have 9 cells");
    assert_mismatch(pipe, 3, "row does not have 9 cells");
    assert_mismatch(span, 3, "row has no `remember ...` command");
    assert_mismatch(word, 3, "row has no `remember ...` command");
    assert_mismatch(cap, 3, "row has no `remember ...` command");
    assert_mismatch(spaces, 3, "row has no `remember ...` command");
    assert_mismatch(open, 3, "row has no `remember ...` command");
    assert_mismatch(inner, 3, "row has no `remember ...` command");
    assert_mismatch(five, 3, "row has no `remember ...` command");
    assert_mismatch(loose, 3, "line names a verb but is not a table row");
    assert_mismatch(three, 4, "plan main row has more than one subcommand");
    assert_mismatch(nosection, 1, "spec has no section: ## Verbs");
    ASSERT_EQ_INT(verb_table_mismatches(NULL, out, sizeof(out)), 1);
    free(cells);
    free(pipe);
    free(span);
    free(word);
    free(cap);
    free(spaces);
    free(open);
    free(inner);
    free(five);
    free(loose);
    free(three);
    free(nosection);
}

/* Only the Verbs section counts: a row in a later section is not read. */
TEST(cli_verbs_rows_outside_the_verbs_section_are_ignored)
{
    char out[VT_REPORT_MAX];
    char *spec =
        spec_edit(given_spec(), "\n## Not in this table\n",
                  "\n## Not in this table\n\n| `remember zzz` | none | read | - | - | main "
                  "| x |\n");

    ASSERT_TRUE(spec != NULL);
    ASSERT_EQ_INT(verb_table_mismatches(spec, out, sizeof(out)), 0);
    free(spec);
}

/* A planned subcommand under an existing noun does not count as the noun's main
   row: with every brain row planned, `brain` has no main row. */
TEST(cli_verbs_planned_subcommand_does_not_cover_its_noun)
{
    enum { BRAIN_ROWS = 4 }; /* new-id, list, prune, sweep: each a subcommand with no row */
    char *spec = given_row_edit("brain new-id", "| main |", "| 26 |");

    spec = row_edit(spec, "brain list", "| main |", "| 26 |");
    spec = row_edit(spec, "brain prune", "| main |", "| 26 |");
    spec = row_edit(spec, "brain sweep", "| main |", "| 32 |");
    assert_mismatch(spec, (2 * BRAIN_ROWS) + 1, "dispatch verb has no plan main row: brain\n");
    free(spec);
}

/* A spec cell that no longer says what the table says: the request type, the members, the REST
   route, the MCP tool and the plan each fail on their own (X1-2 A). */
TEST(cli_verbs_columns_must_match_the_table)
{
    char *request = given_row_edit("get", "| `memory.get` |", "| `memory.gett` |");
    char *members = given_row_edit("get", "`id`, `key`, `bin[]` |", "`id`, `key` |");
    char *rest = given_row_edit("list", "`GET /v1/memories` |", "`GET /v1/memorys` |");
    char *mcp = given_row_edit("list", "`remember_list` |", "`remember_lst` |");
    char *plan = given_row_edit("dispatch", "| 35 |", "| 36 |");
    char *dash = given_row_edit("dispatch",
                                "read-write | - | - | 35 | New top-level verb, approved in "
                                "`decision:2026-11-18-dispatch-user-facing`. It drains the outbox "
                                "of one brain, which no noun owns. | - | - |",
                                "read-write | - | - | 35 | New top-level verb, approved in "
                                "`decision:2026-11-18-dispatch-user-facing`. It drains the outbox "
                                "of one brain, which no noun owns. | `dispatch` | `a` |");

    assert_mismatch(request, 1, "request type differs from the table: get\n");
    assert_mismatch(members, 1, "members differ from the table: get\n");
    assert_mismatch(rest, 1, "REST route differs from the table: list\n");
    assert_mismatch(mcp, 1, "MCP tool differs from the table: list\n");
    assert_mismatch(plan, 1, "plan differs from the table: dispatch\n");
    /* A verb the table gives no request must not have one in the spec, nor members. */
    assert_mismatch(dash, 2, "request type differs from the table: dispatch\n");
    assert_mismatch(dash, 2, "members differ from the table: dispatch\n");
    free(request);
    free(members);
    free(rest);
    free(mcp);
    free(plan);
    free(dash);
}

/* A spec row for a verb the table lacks. */
TEST(cli_verbs_spec_row_without_a_table_row_fails)
{
    char *spec = given_row_edit("related", "`remember related`", "`remember relatedd`");

    assert_mismatch(spec, 4, "spec row has no table row: relatedd\n");
    assert_mismatch(spec, 4, "table row has no spec row: related\n");
    free(spec);
}

/* The requests that have no CLI verb live in their own section. */
TEST(cli_verbs_request_section_must_match_the_table)
{
    char *members = spec_edit(given_spec(), "| `plugin.warm` | `plugin`, `wait_ms` | 36 |",
                              "| `plugin.warm` | `plugin` | 36 |");
    char *plan = spec_edit(given_spec(), "| `plugin.warm` | `plugin`, `wait_ms` | 36 |",
                           "| `plugin.warm` | `plugin`, `wait_ms` | 37 |");
    char *name = spec_edit(given_spec(), "| `plugin.warm` | `plugin`, `wait_ms` | 36 |",
                           "| `plugin.warmup` | `plugin`, `wait_ms` | 36 |");
    char *cells = spec_edit(given_spec(), "| `plugin.warm` | `plugin`, `wait_ms` | 36 |",
                            "| `plugin.warm` | 36 |");
    char *section =
        spec_edit(given_spec(), "\n## Requests without a CLI verb\n", "\n## Requests\n");

    assert_mismatch(members, 1, "members differ from the table: `plugin.warm`\n");
    assert_mismatch(plan, 1, "plan differs from the table: `plugin.warm`\n");
    assert_mismatch(name, 2, "request row has no table row: `plugin.warmup`\n");
    assert_mismatch(name, 2, "table row has no spec row: plugin.warm\n");
    assert_mismatch(cells, 2, "request row does not have 4 cells: `plugin.warm`\n");
    assert_mismatch(section, 2, "spec has no section: ## Requests without a CLI verb\n");
    free(members);
    free(plan);
    free(name);
    free(cells);
    free(section);
}

/* A row that is on main dispatches to the verb its words name; a planned row dispatches to none. */
TEST(cli_verbs_table_row_must_dispatch_to_its_own_verb)
{
    ApiRow good = {.cli = "conflict accept",
                   .request = "conflict.accept",
                   .members = NULL,
                   .rights = "read-write",
                   .rest = "-",
                   .mcp = "-",
                   .plan = "main",
                   .command = CLI_CMD_CONFLICT,
                   .sub = CLI_SUB_CONFLICT_ACCEPT};
    ApiRow planned = {.cli = "dispatch",
                      .request = NULL,
                      .members = NULL,
                      .rights = "read-write",
                      .rest = "-",
                      .mcp = "-",
                      .plan = "35",
                      .command = CLI_CMD_NONE,
                      .sub = CLI_SUB_NONE};
    ApiRow built_but_planned = planned;
    ApiRow main_but_unbuilt = good;
    ApiRow wrong_verb = good;
    ApiRow wrong_sub = good;
    ApiRow no_sub = good;
    char out[VT_REPORT_MAX];
    Report r = {.buf = out, .cap = sizeof(out), .len = 0, .count = 0, .pad_ = {0}};

    out[0] = '\0';
    built_but_planned.command = CLI_CMD_TAGS;
    main_but_unbuilt.command = CLI_CMD_NONE;
    wrong_verb.command = CLI_CMD_TAGS;
    wrong_verb.sub = CLI_SUB_NONE;
    wrong_sub.sub = CLI_SUB_SETTINGS_GET;
    no_sub.sub = CLI_SUB_NONE;
    check_table_verb(&good, "conflict accept", &r);
    check_table_verb(&planned, "dispatch", &r);
    ASSERT_EQ_INT(r.count, 0);
    check_table_verb(&built_but_planned, "dispatch", &r);
    ASSERT_EQ_INT(r.count, 1);
    check_table_verb(&main_but_unbuilt, "conflict accept", &r);
    ASSERT_EQ_INT(r.count, 2);
    check_table_verb(&wrong_verb, "conflict accept", &r);
    ASSERT_EQ_INT(r.count, 3);
    check_table_verb(&wrong_sub, "conflict accept", &r);
    ASSERT_EQ_INT(r.count, 4);
    check_table_verb(&no_sub, "conflict accept", &r);
    ASSERT_EQ_INT(r.count, 5);
    ASSERT_STR_CONTAINS(out, "table row dispatches to another verb than its plan says: dispatch\n");
}

TEST(api_table_matches_cli_verbs_and_specs_api_surface)
{
    char out[VT_REPORT_MAX];
    char *spec = given_spec();
    size_t n = 0;
    const ApiRow *rows = api_rows(&n);
    size_t i = 0;

    ASSERT_EQ_INT(verb_table_mismatches(spec, out, sizeof(out)), 0);
    ASSERT_STREQ(out, "");
    /* One row per request type, and a request finds its own row. */
    for (i = 0; i < n; i++) {
        if (rows[i].request != NULL) {
            ASSERT_TRUE(api_row_for_request(rows[i].request) == &rows[i]);
        }
        ASSERT_EQ_INT(api_row_is_built(&rows[i]), strcmp(rows[i].plan, "main") == 0);
    }
    ASSERT_TRUE(api_row_for_request("memory.zap") == NULL);
    free(spec);
}

/* Whether text is one of the n strings of list. */
static bool listed_in(const char *const *list, size_t n, const char *text)
{
    size_t i = 0;

    for (i = 0; text != NULL && i < n; i++) {
        if (strcmp(list[i], text) == 0) {
            return true;
        }
    }
    return false;
}

/* The verbs and requests of a write that has no REST route and no MCP tool: purge, a settings
   write, and every plugin verb. */
static bool is_write_without_surface(const ApiRow *row)
{
    static const char *const k_writes[] = {"purge", "settings set", "settings reset",
                                           "settings import"};
    static const char k_plugin_verb[] = "plugin ";
    static const char k_plugin_request[] = "plugin.";

    if (listed_in(k_writes, sizeof(k_writes) / sizeof(k_writes[0]), row->cli)) {
        return true;
    }
    if (row->cli != NULL && strncmp(row->cli, k_plugin_verb, strlen(k_plugin_verb)) == 0) {
        return true;
    }
    if (row->request == NULL) {
        return false;
    }
    return strncmp(row->request, k_plugin_request, strlen(k_plugin_request)) == 0;
}

/* X1-4 A as amended by decision:2026-11-18-surfaces-catalog-plus-rekey: REST and MCP carry only
   the catalog verbs. Purge, a settings write and every plugin verb have neither. */
TEST(purge_setting_write_and_plugin_write_rows_have_no_rest_or_mcp_surface)
{
    static const char *const k_surfaced[] = {"add",          "get",           "list",
                                             "search",       "update",        "delete",
                                             "link",         "unlink",        "related",
                                             "tags",         "conflicts",     "conflict accept",
                                             "settings get", "settings list", "settings explain",
                                             "archive",      "unarchive",     "rekey"};
    size_t n = 0;
    const ApiRow *rows = api_rows(&n);
    size_t i = 0;
    size_t surfaced = 0;

    for (i = 0; i < n; i++) {
        bool has_rest = strcmp(rows[i].rest, "-") != 0;
        bool has_mcp = strcmp(rows[i].mcp, "-") != 0;
        bool catalog =
            listed_in(k_surfaced, sizeof(k_surfaced) / sizeof(k_surfaced[0]), rows[i].cli);

        /* A route and a tool come together, and only the catalog verbs have them. */
        ASSERT_EQ_INT(has_rest, has_mcp);
        ASSERT_EQ_INT(has_rest, catalog);
        if (has_rest) {
            surfaced++;
        }
        if (is_write_without_surface(&rows[i])) {
            ASSERT_STREQ(rows[i].rest, "-");
            ASSERT_STREQ(rows[i].mcp, "-");
        }
    }
    ASSERT_EQ_INT(surfaced, sizeof(k_surfaced) / sizeof(k_surfaced[0]));
}

void register_cli_tests(void)
{
    RUN_TEST(api_table_rows_print_when_asked);
    RUN_TEST(cli_verbs_match_api_surface);
    RUN_TEST(cli_subcommand_table_lookup);
    RUN_TEST(cli_brain_class_follows_the_subcommand);
    RUN_TEST(cli_verbs_dispatch_verb_without_row_fails);
    RUN_TEST(cli_verbs_main_row_without_dispatch_verb_fails);
    RUN_TEST(cli_verbs_subcommand_without_row_fails);
    RUN_TEST(cli_verbs_rights_must_match_the_engine);
    RUN_TEST(cli_verbs_malformed_rows_fail);
    RUN_TEST(cli_verbs_rows_outside_the_verbs_section_are_ignored);
    RUN_TEST(cli_verbs_planned_subcommand_does_not_cover_its_noun);
    RUN_TEST(cli_verbs_columns_must_match_the_table);
    RUN_TEST(cli_verbs_spec_row_without_a_table_row_fails);
    RUN_TEST(cli_verbs_request_section_must_match_the_table);
    RUN_TEST(cli_verbs_table_row_must_dispatch_to_its_own_verb);
    RUN_TEST(api_table_matches_cli_verbs_and_specs_api_surface);
    RUN_TEST(purge_setting_write_and_plugin_write_rows_have_no_rest_or_mcp_surface);
}
