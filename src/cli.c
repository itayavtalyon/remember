#include "cli.h"

#include "appio.h"
#include "util.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- argument cursor ----------------------------------------------------- */

typedef struct {
    int i;
    int argc;
    char *const *argv;
} ArgCursor;

static void cursor_init(ArgCursor *c, int argc, char *const *argv)
{
    c->i = 1;
    c->argc = argc;
    c->argv = argv;
}

static bool cursor_done(const ArgCursor *c)
{
    if (c->i >= c->argc) {
        return true;
    }
    return false;
}

static const char *cursor_peek(const ArgCursor *c)
{
    if (cursor_done(c)) {
        return NULL;
    }
    return c->argv[c->i];
}

static const char *cursor_next(ArgCursor *c)
{
    const char *arg = NULL;

    if (cursor_done(c)) {
        return NULL;
    }
    arg = c->argv[c->i];
    c->i++;
    return arg;
}

/* ---- command table ------------------------------------------------------- */

typedef struct {
    const char *name;
    const char *summary;
    CliCommand command;
    char pad_[4]; /* explicit tail padding (kept -Wpadded-clean) */
} CommandEntry;

static const CommandEntry k_commands[] = {
    {.name = "help", .command = CLI_CMD_HELP, .summary = "Show help"},
    {.name = "version", .command = CLI_CMD_VERSION, .summary = "Show version"},
    {.name = "add",
     .command = CLI_CMD_ADD,
     .summary = "Store a memory (optional --key, --tag, --as)"},
    {.name = "search", .command = CLI_CMD_SEARCH, .summary = "Full-text search"},
    {.name = "list", .command = CLI_CMD_LIST, .summary = "List memories with filters"},
    {.name = "get", .command = CLI_CMD_GET, .summary = "Fetch one entry by id or --key"},
    {.name = "update",
     .command = CLI_CMD_UPDATE,
     .summary = "Change body and/or tags by id or --key"},
    {.name = "delete",
     .command = CLI_CMD_DELETE,
     .summary = "Move an entry to the Trash by id or --key, or every expired one with --expired"},
    {.name = "tags", .command = CLI_CMD_TAGS, .summary = "List all tags with entry counts"},
    {.name = "purge",
     .command = CLI_CMD_PURGE,
     .summary = "Permanently delete one expired or deleted memory by id or --key"},
    {.name = "link", .command = CLI_CMD_LINK, .summary = "Create or merge an entry link"},
    {.name = "unlink", .command = CLI_CMD_UNLINK, .summary = "Remove entry links"},
    {.name = "related", .command = CLI_CMD_RELATED, .summary = "List neighbors of an entry"},
    {.name = "rekey",
     .command = CLI_CMD_REKEY,
     .summary = "Rename, set, or clear an entry key in place"},
    {.name = "import", .command = CLI_CMD_IMPORT, .summary = "Merge a remember export or database"},
    {.name = "conflicts",
     .command = CLI_CMD_CONFLICTS,
     .summary = "List unresolved merge conflicts"},
    {.name = "conflict",
     .command = CLI_CMD_CONFLICT,
     .summary = "Resolve a merge conflict (accept --id --keep)"},
    {.name = "device",
     .command = CLI_CMD_DEVICE,
     .summary = "Print the device id, or mint a new one"},
    {.name = "repair", .command = CLI_CMD_REPAIR, .summary = "Rebuild the search index"},
    {.name = "brain",
     .command = CLI_CMD_BRAIN,
     .summary = "List brains, prune missing paths, or replace the brain id"},
    {.name = "export",
     .command = CLI_CMD_EXPORT,
     .summary = "Write the brain to a JSON, Markdown, or CSV file"},
    {.name = "settings", .command = CLI_CMD_SETTINGS, .summary = "Show or change a setting"},
    {.name = "plugin",
     .command = CLI_CMD_PLUGIN,
     .summary = "Install, list, trust, and turn plugins and hooks on or off"},
    {.name = "dispatch",
     .command = CLI_CMD_DISPATCH,
     .summary = "Deliver queued plugin and hook events"},
};

enum { COMMAND_COUNT = (int)(sizeof(k_commands) / sizeof(k_commands[0])) };

/* Linear scan: n is tiny. A hash map would be more code and mutable state. */
static const CommandEntry *cmd_lookup(const char *name)
{
    int i = 0;

    if (name == NULL) {
        return NULL;
    }
    for (i = 0; i < COMMAND_COUNT; i++) {
        if (strcmp(k_commands[i].name, name) == 0) {
            return &k_commands[i];
        }
    }
    return NULL;
}

static CliCommand command_from_name(const char *name)
{
    const CommandEntry *e = cmd_lookup(name);
    return e != NULL ? e->command : CLI_CMD_UNKNOWN;
}

/* H-5.5. New commands stay false because a missing designated entry is zero. */
static const bool k_allowed_in_run[] = {
    [CLI_CMD_HELP] = true,    [CLI_CMD_VERSION] = true,  [CLI_CMD_ADD] = true,
    [CLI_CMD_UPDATE] = true,  [CLI_CMD_DELETE] = true,   [CLI_CMD_GET] = true,
    [CLI_CMD_LIST] = true,    [CLI_CMD_SEARCH] = true,   [CLI_CMD_TAGS] = true,
    [CLI_CMD_RELATED] = true, [CLI_CMD_EXPORT] = true,   [CLI_CMD_CONFLICTS] = true,
    [CLI_CMD_DEVICE] = true,  [CLI_CMD_SETTINGS] = true, [CLI_CMD_BRAIN] = true,
    [CLI_CMD_LINK] = true,    [CLI_CMD_UNLINK] = true,   [CLI_CMD_REKEY] = true,
};

bool cli_allowed_in_run(CliCommand command, int argc, const char *const *argv)
{
    if ((size_t)command >= sizeof(k_allowed_in_run) / sizeof(k_allowed_in_run[0]) ||
        !k_allowed_in_run[command]) {
        return false;
    }
    if (command == CLI_CMD_DELETE) {
        int i = 0;

        for (i = 0; i < argc; i++) {
            if (argv != NULL && argv[i] != NULL && strcmp(argv[i], "--expired") == 0) {
                return false;
            }
        }
    }
    if (command == CLI_CMD_DEVICE && cli_subcommand(command, argc, argv) == CLI_SUB_DEVICE_NEW) {
        return false;
    }
    if (command == CLI_CMD_BRAIN && cli_subcommand(command, argc, argv) != CLI_SUB_BRAIN_LIST) {
        return false;
    }
    return true;
}

char *cli_forbidden_label(CliCommand command, int argc, const char *const *argv)
{
    const char *name = cli_command_name(command);
    const char *sub = cli_subcommand_name(cli_subcommand(command, argc, argv));
    size_t n = 0;
    char *out = NULL;

    if (command == CLI_CMD_DELETE) {
        return strdup("delete --expired");
    }
    name = name != NULL ? name : "command";
    if (sub == NULL) {
        return strdup(name);
    }
    n = strlen(name) + 1U + strlen(sub) + 1U;
    out = (char *)malloc(n);
    if (out == NULL) {
        return NULL;
    }
    (void)snprintf(out, n, "%s %s", name, sub);
    return out;
}

const char *cli_command_name(CliCommand cmd)
{
    int i = 0;

    for (i = 0; i < COMMAND_COUNT; i++) {
        if (k_commands[i].command == cmd) {
            return k_commands[i].name;
        }
    }
    return NULL;
}

const char *cli_command_summary(CliCommand cmd)
{
    int i = 0;
    for (i = 0; i < COMMAND_COUNT; i++) {
        if (k_commands[i].command == cmd) {
            return k_commands[i].summary;
        }
    }
    return NULL;
}

/* ---- subcommand table ---------------------------------------------------- */

typedef struct {
    const char *name;
    CliCommand parent;
    char pad_[4]; /* explicit tail padding (kept -Wpadded-clean) */
} SubcommandEntry;

/* Designated initializers bind each name to its enum value. */
static const SubcommandEntry k_subcommands[CLI_SUB_COUNT] = {
    [CLI_SUB_SETTINGS_GET] = {.name = "get", .parent = CLI_CMD_SETTINGS},
    [CLI_SUB_SETTINGS_SET] = {.name = "set", .parent = CLI_CMD_SETTINGS},
    [CLI_SUB_SETTINGS_RESET] = {.name = "reset", .parent = CLI_CMD_SETTINGS},
    [CLI_SUB_SETTINGS_LIST] = {.name = "list", .parent = CLI_CMD_SETTINGS},
    [CLI_SUB_SETTINGS_HISTORY] = {.name = "history", .parent = CLI_CMD_SETTINGS},
    [CLI_SUB_SETTINGS_EXPLAIN] = {.name = "explain", .parent = CLI_CMD_SETTINGS},
    [CLI_SUB_SETTINGS_EXPORT] = {.name = "export", .parent = CLI_CMD_SETTINGS},
    [CLI_SUB_SETTINGS_IMPORT] = {.name = "import", .parent = CLI_CMD_SETTINGS},
    [CLI_SUB_BRAIN_NEW_ID] = {.name = "new-id", .parent = CLI_CMD_BRAIN},
    [CLI_SUB_BRAIN_LIST] = {.name = "list", .parent = CLI_CMD_BRAIN},
    [CLI_SUB_BRAIN_PRUNE] = {.name = "prune", .parent = CLI_CMD_BRAIN},
    [CLI_SUB_BRAIN_SWEEP] = {.name = "sweep", .parent = CLI_CMD_BRAIN},
    [CLI_SUB_DEVICE_NEW] = {.name = "new", .parent = CLI_CMD_DEVICE},
    [CLI_SUB_CONFLICT_ACCEPT] = {.name = "accept", .parent = CLI_CMD_CONFLICT},
    [CLI_SUB_REPAIR_SEARCH_INDEX] = {.name = "search-index", .parent = CLI_CMD_REPAIR},
    [CLI_SUB_PLUGIN_ADD] = {.name = "add", .parent = CLI_CMD_PLUGIN},
    [CLI_SUB_PLUGIN_HOOK] = {.name = "hook", .parent = CLI_CMD_PLUGIN},
    [CLI_SUB_PLUGIN_LIST] = {.name = "list", .parent = CLI_CMD_PLUGIN},
    [CLI_SUB_PLUGIN_SHOW] = {.name = "show", .parent = CLI_CMD_PLUGIN},
    [CLI_SUB_PLUGIN_STATUS] = {.name = "status", .parent = CLI_CMD_PLUGIN},
    [CLI_SUB_PLUGIN_ENABLE] = {.name = "enable", .parent = CLI_CMD_PLUGIN},
    [CLI_SUB_PLUGIN_DISABLE] = {.name = "disable", .parent = CLI_CMD_PLUGIN},
    [CLI_SUB_PLUGIN_TRUST] = {.name = "trust", .parent = CLI_CMD_PLUGIN},
    [CLI_SUB_PLUGIN_REMOVE] = {.name = "remove", .parent = CLI_CMD_PLUGIN},
    [CLI_SUB_PLUGIN_LOG] = {.name = "log", .parent = CLI_CMD_PLUGIN},
    [CLI_SUB_PLUGIN_RERUN] = {.name = "rerun", .parent = CLI_CMD_PLUGIN},
};

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the noun, then its argv
CliSub cli_subcommand(CliCommand cmd, int argc, const char *const *argv)
{
    int i = 0;

    if (argc < 1 || argv == NULL || argv[0] == NULL) {
        return CLI_SUB_NONE;
    }
    for (i = CLI_SUB_UNKNOWN + 1; i < CLI_SUB_COUNT; i++) {
        if (k_subcommands[i].parent == cmd && strcmp(k_subcommands[i].name, argv[0]) == 0) {
            return (CliSub)i;
        }
    }
    return CLI_SUB_UNKNOWN;
}

// cppcheck-suppress staticFunction
const char *cli_subcommand_name(CliSub sub)
{
    if (sub <= CLI_SUB_UNKNOWN || sub >= CLI_SUB_COUNT) {
        return NULL;
    }
    return k_subcommands[sub].name;
}

CliCommand cli_subcommand_parent(CliSub sub)
{
    if (sub <= CLI_SUB_UNKNOWN || sub >= CLI_SUB_COUNT) {
        return CLI_CMD_UNKNOWN;
    }
    return k_subcommands[sub].parent;
}

const char *cli_error_message(CliError err)
{
    switch (err) {
    case CLI_ERR_OK:
        return "ok";
    case CLI_ERR_MISSING_COMMAND:
        return "missing command (try --help)";
    case CLI_ERR_UNKNOWN_COMMAND:
        return "unknown command";
    case CLI_ERR_UNKNOWN_OPTION:
        return "unknown option";
    case CLI_ERR_MISSING_OPTION_VALUE:
        return "option requires a value";
    case CLI_ERR_INVALID_BUSY_TIMEOUT:
        return "invalid --busy-timeout (must be 0..60000)";
    case CLI_ERR_INVALID_COLOR:
        return "invalid --color (must be auto, always, or never)";
    case CLI_ERR_INTERNAL:
        return "internal argument error";
    default:
        return "unknown error";
    }
}

/* ---- parse --------------------------------------------------------------- */

static void cli_args_clear(CliArgs *out)
{
    out->error = CLI_ERR_OK;
    out->error_arg = NULL;
    out->error_option = NULL;
    out->command = CLI_CMD_NONE;
    out->help_topic = CLI_CMD_NONE;
    out->globals.db_path = NULL;
    out->globals.busy_timeout_ms = 0;
    out->globals.color = CLI_COLOR_AUTO;
    out->globals.json = false;
    out->globals.no_create = false;
    out->globals.busy_timeout_set = false;
    out->globals.strict = false;
    out->globals.quiet = false;
    out->rest_argc = 0;
    out->rest_argv = NULL;
}

static bool is_help_flag(const char *arg)
{
    if (strcmp(arg, "--help") == 0) {
        return true;
    }
    if (strcmp(arg, "-h") == 0) {
        return true;
    }
    return false;
}

static bool is_version_flag(const char *arg)
{
    if (strcmp(arg, "--version") == 0) {
        return true;
    }
    if (strcmp(arg, "-V") == 0) {
        return true;
    }
    return false;
}

static bool looks_like_option(const char *arg)
{
    if (arg == NULL) {
        return false;
    }
    if (arg[0] != '-') {
        return false;
    }
    if (arg[1] == '\0') {
        return false;
    }
    return true;
}

/* E4.13: decimal milliseconds, inclusive. */
enum { BUSY_TIMEOUT_MAX_MS = 60000 };

static int parse_busy_timeout(const char *raw, int *out_ms)
{
    unsigned long long value = 0;

    if (util_parse_nonneg(raw, &value) != 0 || value > (unsigned long long)BUSY_TIMEOUT_MAX_MS) {
        return -1;
    }
    *out_ms = (int)value;
    return 0;
}

static bool color_from_word(const char *value, CliColor *out)
{
    if (strcmp(value, "auto") == 0) {
        *out = CLI_COLOR_AUTO;
        return true;
    }
    if (strcmp(value, "always") == 0) {
        *out = CLI_COLOR_ALWAYS;
        return true;
    }
    if (strcmp(value, "never") == 0) {
        *out = CLI_COLOR_NEVER;
        return true;
    }
    return false;
}

/* House usage shape, same as --busy-timeout. The words are the C-02 set. */
static bool take_color_value(const char *value, CliArgs *out)
{
    CliColor color = CLI_COLOR_AUTO;

    if (value == NULL || value[0] == '\0') {
        out->error = CLI_ERR_MISSING_OPTION_VALUE;
        out->error_option = "--color";
        return true;
    }
    if (!color_from_word(value, &color)) {
        out->error = CLI_ERR_INVALID_COLOR;
        return true;
    }
    out->globals.color = color;
    return true;
}

/* --quiet is a bare flag. --color takes auto, always, or never, as
   --color=VALUE or as the next token. A token that looks like an option is
   not a value. Last assignment wins. */
static bool take_quiet_or_color(ArgCursor *cur, CliArgs *out)
{
    static const char prefix[] = "--color=";
    const size_t prefix_len = sizeof(prefix) - 1U;
    const char *arg = cursor_peek(cur);

    if (arg == NULL) {
        return false;
    }
    if (strcmp(arg, "--quiet") == 0) {
        (void)cursor_next(cur);
        out->globals.quiet = true;
        return true;
    }
    if (strcmp(arg, "--color") == 0) {
        (void)cursor_next(cur);
        if (cursor_done(cur) || looks_like_option(cursor_peek(cur))) {
            out->error = CLI_ERR_MISSING_OPTION_VALUE;
            out->error_option = "--color";
            return true;
        }
        return take_color_value(cursor_next(cur), out);
    }
    if (strncmp(arg, prefix, prefix_len) != 0) {
        return false;
    }
    (void)cursor_next(cur);
    return take_color_value(arg + prefix_len, out);
}

/* Consume a global at cursor if present. true = consumed (or failed in out). */
static bool take_global(ArgCursor *cur, CliArgs *out)
{
    const char *arg = cursor_peek(cur);

    if (arg == NULL) {
        return false;
    }
    if (take_quiet_or_color(cur, out)) {
        return true;
    }
    if (strcmp(arg, "--json") == 0) {
        (void)cursor_next(cur);
        out->globals.json = true;
        return true;
    }
    if (strcmp(arg, "--strict") == 0) {
        (void)cursor_next(cur);
        out->globals.strict = true;
        return true;
    }
    if (strcmp(arg, "--no-create") == 0) {
        (void)cursor_next(cur);
        out->globals.no_create = true;
        return true;
    }
    if (strcmp(arg, "--busy-timeout") == 0) {
        const char *val = NULL;
        int ms = 0;

        (void)cursor_next(cur);
        /* -1 is a specified bad value (E4.13), so a leading dash is still the
           value. Only a missing token is "option requires a value". */
        if (cursor_done(cur)) {
            out->error = CLI_ERR_MISSING_OPTION_VALUE;
            out->error_option = "--busy-timeout";
            return true;
        }
        val = cursor_next(cur);
        if (parse_busy_timeout(val, &ms) != 0) {
            out->error = CLI_ERR_INVALID_BUSY_TIMEOUT;
            return true;
        }
        out->globals.busy_timeout_ms = ms;
        out->globals.busy_timeout_set = true;
        return true;
    }
    if (strcmp(arg, "--db") == 0) {
        (void)cursor_next(cur);
        if (cursor_done(cur) || looks_like_option(cursor_peek(cur))) {
            out->error = CLI_ERR_MISSING_OPTION_VALUE;
            out->error_option = "--db";
            return true;
        }
        out->globals.db_path = cursor_next(cur);
        return true;
    }
    {
        static const char db_eq[] = "--db=";
        const size_t db_eq_len = sizeof(db_eq) - 1U;
        if (strncmp(arg, db_eq, db_eq_len) == 0) {
            (void)cursor_next(cur);
            if (arg[db_eq_len] == '\0') {
                out->error = CLI_ERR_MISSING_OPTION_VALUE;
                out->error_option = "--db";
                return true;
            }
            out->globals.db_path = arg + db_eq_len;
            return true;
        }
    }
    return false;
}

static bool resolve_help_topic_token(CliArgs *out, const char *token)
{
    CliCommand topic = CLI_CMD_NONE;

    if (token == NULL || looks_like_option(token)) {
        return true;
    }
    topic = command_from_name(token);
    if (topic == CLI_CMD_UNKNOWN) {
        out->error = CLI_ERR_UNKNOWN_COMMAND;
        out->error_arg = token;
        return false;
    }
    if (topic != CLI_CMD_HELP && topic != CLI_CMD_VERSION) {
        out->help_topic = topic;
    }
    return true;
}

static void apply_help_request(CliArgs *out, int command_index)
{
    out->help_topic = CLI_CMD_NONE;
    if (command_index >= 0 && out->command != CLI_CMD_HELP && out->command != CLI_CMD_VERSION) {
        out->help_topic = out->command;
    } else if (out->command == CLI_CMD_HELP && out->rest_argc > 0 && out->rest_argv != NULL) {
        if (!resolve_help_topic_token(out, out->rest_argv[0])) {
            return;
        }
    }
    out->command = CLI_CMD_HELP;
    out->error = CLI_ERR_OK;
}

static void apply_bare_help_command(CliArgs *out)
{
    out->help_topic = CLI_CMD_NONE;
    if (out->rest_argc > 0 && out->rest_argv != NULL) {
        if (!resolve_help_topic_token(out, out->rest_argv[0])) {
            return;
        }
    }
    out->error = CLI_ERR_OK;
}

/* Append a subcommand-owned token to rest_argv (capacity is argc, never exceeded). */
static void rest_push(CliArgs *out, const char *tok)
{
    out->rest_argv[out->rest_argc] = tok;
    out->rest_argc++;
}

/* Record arg as the subcommand. arg is already known not to be a global/flag. */
static bool accept_subcommand(CliArgs *out, const char *arg, int at, int *command_index)
{
    out->command = command_from_name(arg);
    if (out->command == CLI_CMD_UNKNOWN) {
        out->error = CLI_ERR_UNKNOWN_COMMAND;
        out->error_arg = arg;
        return false;
    }
    *command_index = at;
    return true;
}

static bool take_subcommand(ArgCursor *cur, CliArgs *out, int at, int *command_index)
{
    const char *arg = cursor_peek(cur);

    if (looks_like_option(arg)) {
        out->error = CLI_ERR_UNKNOWN_OPTION;
        out->error_arg = arg;
        return false;
    }
    (void)cursor_next(cur);
    return accept_subcommand(out, arg, at, command_index);
}

typedef struct {
    int command_index;
    bool want_help;
    bool want_version;
    bool end_of_options;
    char pad_[1]; /* explicit tail padding (kept -Wpadded-clean) */
} ScanState;

/* Handle one token after "--": literal subcommand (if none yet) or rest arg. */
static bool scan_literal(ArgCursor *cur, CliArgs *out, const char *arg, int at, ScanState *st)
{
    (void)cursor_next(cur);
    if (st->command_index < 0) {
        return accept_subcommand(out, arg, at, &st->command_index);
    }
    rest_push(out, arg);
    return true;
}

/* Handle one token during normal option processing. false = stop (error set). */
static bool scan_option(ArgCursor *cur, CliArgs *out, const char *arg, int at, ScanState *st)
{
    if (strcmp(arg, "--") == 0) {
        (void)cursor_next(cur);
        st->end_of_options = true;
        /* After a subcommand is chosen, forward `--` into rest_argv so commands
         * can treat a following "-" as a literal body (not stdin). Before a
         * subcommand, `--` only ends global option scanning. */
        if (st->command_index >= 0) {
            rest_push(out, "--");
        }
        return true;
    }
    if (is_help_flag(arg)) {
        (void)cursor_next(cur);
        st->want_help = true;
        return true;
    }
    if (is_version_flag(arg)) {
        (void)cursor_next(cur);
        st->want_version = true;
        return true;
    }
    if (take_global(cur, out)) {
        return out->error == CLI_ERR_OK;
    }
    if (st->command_index < 0) {
        return take_subcommand(cur, out, at, &st->command_index);
    }
    (void)cursor_next(cur);
    rest_push(out, arg);
    return true;
}

/*
 * Single pass over argv. Globals (--db/--json/--strict/--color/--quiet/
 * --busy-timeout/--no-create) and meta flags (--help/--version) are recognized
 * wherever they appear and
 * stripped out; the first bare token is the subcommand; every other token
 * becomes a subcommand arg in rest_argv. A "--" ends option processing:
 * subsequent tokens are literal, even if they look like flags or globals.
 */
static void scan_argv(ArgCursor *cur, CliArgs *out, ScanState *st)
{
    while (!cursor_done(cur)) {
        const char *arg = cursor_peek(cur);
        int at = cur->i;

        if (arg == NULL) {
            (void)cursor_next(cur);
            continue;
        }
        if (st->end_of_options) {
            if (!scan_literal(cur, out, arg, at, st)) {
                return;
            }
            continue;
        }
        if (!scan_option(cur, out, arg, at, st)) {
            return;
        }
    }
}

/* REMEMBER_STRICT=1 turns warnings into exit 4. Any other value leaves it off. */
static void apply_strict_env(CliArgs *out)
{
    const char *value = NULL;

    // NOLINTNEXTLINE(concurrency-mt-unsafe) -- single-threaded CLI; no C11 thread-safe getenv
    value = getenv("REMEMBER_STRICT");
    if (value != NULL && strcmp(value, "1") == 0) {
        out->globals.strict = true;
    }
}

void cli_parse(int argc, char *const *argv, CliArgs *out)
{
    ArgCursor cur;
    ScanState st = {.command_index = -1};

    if (out == NULL) {
        return;
    }
    cli_args_clear(out);
    apply_strict_env(out);

    if (argc < 1 || argv == NULL) {
        out->error = CLI_ERR_INTERNAL;
        return;
    }

    /* Upper bound on subcommand args is argc; one allocation, no growth. */
    out->rest_argv = (const char **)malloc(sizeof(*out->rest_argv) * (size_t)argc);
    if (out->rest_argv == NULL) {
        out->error = CLI_ERR_INTERNAL;
        return;
    }

    cursor_init(&cur, argc, argv);
    scan_argv(&cur, out, &st);
    if (out->error != CLI_ERR_OK) {
        return;
    }

    if (st.want_help) {
        apply_help_request(out, st.command_index);
        return;
    }
    if (st.want_version) {
        out->command = CLI_CMD_VERSION;
        out->error = CLI_ERR_OK;
        return;
    }
    if (st.command_index < 0) {
        out->command = CLI_CMD_NONE;
        out->error = CLI_ERR_MISSING_COMMAND;
        return;
    }
    if (out->command == CLI_CMD_HELP) {
        apply_bare_help_command(out);
        return;
    }
    out->error = CLI_ERR_OK;
}

void cli_args_free(CliArgs *out)
{
    if (out == NULL) {
        return;
    }
    free((void *)out->rest_argv);
    out->rest_argv = NULL;
    out->rest_argc = 0;
}

/* ---- the CLI's confirm callback (plan 33) -------------------------------------------------- */

enum { TYPED_NAME_CAP = 256 };

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) -- the remember_confirm_fn signature
bool cli_confirm_typed_name(void *ctx, const char *kind, const char *name, const char *body)
{
    static const char k_head[] = "Type \"";
    static const char k_tail[] = "\" to allow it, or press Enter to cancel: ";
    FILE *in = ctx != NULL ? (FILE *)ctx : stdin;
    char typed[TYPED_NAME_CAP];
    size_t len = strlen(name);
    char *prompt = (char *)malloc(sizeof(k_head) + len + sizeof(k_tail));
    bool yes = false;

    (void)kind;
    if (prompt == NULL) {
        return false;
    }
    memcpy(prompt, k_head, sizeof(k_head) - 1U);
    memcpy(prompt + sizeof(k_head) - 1U, name, len);
    memcpy(prompt + sizeof(k_head) - 1U + len, k_tail, sizeof(k_tail));
    if (app_err_block(body) == 0 && app_prompt_line(in, prompt, typed, sizeof(typed)) == 0) {
        yes = strcmp(typed, name) == 0;
    }
    free(prompt);
    return yes;
}
