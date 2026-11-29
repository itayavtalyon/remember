#ifndef REMEMBER_CLI_H
#define REMEMBER_CLI_H

#include <stdbool.h>

typedef enum {
    CLI_CMD_NONE = 0,
    CLI_CMD_HELP,
    CLI_CMD_VERSION,
    CLI_CMD_ADD,
    CLI_CMD_SEARCH,
    CLI_CMD_LIST,
    CLI_CMD_GET,
    CLI_CMD_UPDATE,
    CLI_CMD_DELETE,
    CLI_CMD_TAGS,
    CLI_CMD_PURGE,
    CLI_CMD_LINK,
    CLI_CMD_UNLINK,
    CLI_CMD_RELATED,
    CLI_CMD_REKEY,
    CLI_CMD_IMPORT,
    CLI_CMD_CONFLICTS,
    CLI_CMD_CONFLICT,
    CLI_CMD_DEVICE,
    CLI_CMD_REPAIR,
    CLI_CMD_BRAIN,
    CLI_CMD_EXPORT,
    CLI_CMD_SETTINGS,
    CLI_CMD_PLUGIN,
    CLI_CMD_DISPATCH,
    CLI_CMD_UNKNOWN
} CliCommand;

/* Every subcommand, the one list of their names (k_subcommands in cli.c).
   specs/API-SURFACE.md has a row for each; the cli test suite compares them.
   NONE: no argument. UNKNOWN: an argument that is not a subcommand of that
   command. */
typedef enum {
    CLI_SUB_NONE = 0,
    CLI_SUB_UNKNOWN,
    CLI_SUB_SETTINGS_GET,
    CLI_SUB_SETTINGS_SET,
    CLI_SUB_SETTINGS_RESET,
    CLI_SUB_SETTINGS_LIST,
    CLI_SUB_SETTINGS_HISTORY,
    CLI_SUB_SETTINGS_EXPLAIN,
    CLI_SUB_SETTINGS_EXPORT,
    CLI_SUB_SETTINGS_IMPORT,
    CLI_SUB_BRAIN_NEW_ID,
    CLI_SUB_BRAIN_LIST,
    CLI_SUB_BRAIN_PRUNE,
    CLI_SUB_BRAIN_SWEEP,
    CLI_SUB_DEVICE_NEW,
    CLI_SUB_CONFLICT_ACCEPT,
    CLI_SUB_REPAIR_SEARCH_INDEX,
    CLI_SUB_PLUGIN_ADD,
    CLI_SUB_PLUGIN_HOOK,
    CLI_SUB_PLUGIN_LIST,
    CLI_SUB_PLUGIN_SHOW,
    CLI_SUB_PLUGIN_STATUS,
    CLI_SUB_PLUGIN_ENABLE,
    CLI_SUB_PLUGIN_DISABLE,
    CLI_SUB_PLUGIN_TRUST,
    CLI_SUB_PLUGIN_REMOVE,
    CLI_SUB_PLUGIN_LOG,
    CLI_SUB_PLUGIN_RERUN,
    CLI_SUB_COUNT
} CliSub;

/* The subcommand that argv[0] names under cmd. */
CliSub cli_subcommand(CliCommand cmd, int argc, const char *const *argv);
/* The name and the parent command of sub; NULL and CLI_CMD_UNKNOWN for
   CLI_SUB_NONE, CLI_SUB_UNKNOWN and values outside the enum. */
const char *cli_subcommand_name(CliSub sub);
CliCommand cli_subcommand_parent(CliSub sub);

/* Parse / usage failures. CLI_ERR_OK means a runnable or meta request. */
typedef enum {
    CLI_ERR_OK = 0,
    CLI_ERR_MISSING_COMMAND,
    CLI_ERR_UNKNOWN_COMMAND,
    CLI_ERR_UNKNOWN_OPTION,
    CLI_ERR_MISSING_OPTION_VALUE,
    CLI_ERR_INVALID_BUSY_TIMEOUT,
    CLI_ERR_INVALID_COLOR,
    CLI_ERR_INTERNAL
} CliError;

/* --color. auto defers to the terminal, NO_COLOR, and TERM. */
typedef enum { CLI_COLOR_AUTO = 0, CLI_COLOR_ALWAYS, CLI_COLOR_NEVER } CliColor;

typedef struct {
    const char *db_path; /* NULL if omitted; aliases argv */
    int busy_timeout_ms; /* set when busy_timeout_set; otherwise unused */
    CliColor color;      /* --color; default auto */
    bool json;
    bool no_create;
    bool busy_timeout_set;
    bool strict; /* --strict or REMEMBER_STRICT=1 (G2-03) */
    bool quiet;  /* --quiet: no progress lines */
    /* NOLINTNEXTLINE(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers) */
    char pad_[3]; /* explicit tail padding (kept -Wpadded-clean) */
} CliGlobals;

/*
 * Result of parsing argv.
 * On error != CLI_ERR_OK, only error / error_arg / error_option are meaningful
 * for messaging; command may still be set for context (e.g. help target).
 */
typedef struct {
    const char *error_arg;    /* unknown command/option token, if any */
    const char *error_option; /* option name missing a value, e.g. "--db" */
    /*
     * The subcommand's own arguments: every token after the subcommand name
     * with globals (--db/--json/--strict/--color/--quiet/--busy-timeout/
     * --no-create) and meta flags (--help/--version) already removed, in
     * original order. Tokens
     * after a "--" separator are included
     * verbatim (end-of-options). Subcommand parsers see only what is theirs.
     *
     * The array is heap-owned — release with cli_args_free(). Its elements
     * alias argv and must not be freed individually.
     */
    const char **rest_argv;
    CliGlobals globals;

    /* 4-byte fields grouped last so the struct carries no padding. */
    CliError error;
    CliCommand command;
    CliCommand help_topic; /* when command==HELP: NONE = general, else topic */
    int rest_argc;
} CliArgs;

/* Fills *out (allocates out->rest_argv). Never returns a status — inspect out->error. */
void cli_parse(int argc, char *const *argv, CliArgs *out);

/* Releases resources owned by *out. Safe on a zeroed/failed CliArgs. */
void cli_args_free(CliArgs *out);

/* User-facing base message for err (no trailing newline). Never NULL. */
const char *cli_error_message(CliError err);

/*
 * The CLI's host confirm callback on a terminal (H-9.4, plan 33): a remember_confirm_fn. It
 * shows body (control bytes masked) and asks `Type "<name>" to allow it, or press Enter to
 * cancel:` on the error stream, and returns true only when the line typed is exactly name. Enter,
 * any other text, an over-long line and the end of input are false. ctx is the FILE the person
 * types into; NULL is stdin. With no terminal the CLI passes no callback at all; this function
 * does not look.
 */
bool cli_confirm_typed_name(void *ctx, const char *kind, const char *name, const char *body);

/* One table (H-5.5, decision:g2-07). A command not listed is not allowed.
   delete is allowed except --expired. brain is allowed only for list.
   device new is not allowed. Settings writes still fail inside the command
   with setting_from_hook. */
bool cli_allowed_in_run(CliCommand command, int argc, const char *const *argv);

/* Heap label of a refused command ("purge", "brain sweep", "delete --expired"). */
char *cli_forbidden_label(CliCommand command, int argc, const char *const *argv);

/* Subcommand name for cmd, or NULL if not a real subcommand. */
const char *cli_command_name(CliCommand cmd);

/* One-line description for help, or NULL. */
const char *cli_command_summary(CliCommand cmd);

#endif /* REMEMBER_CLI_H */
