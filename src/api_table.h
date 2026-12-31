#ifndef REMEMBER_API_TABLE_H
#define REMEMBER_API_TABLE_H

/*
 * The engine verb table (decision:2026-11-07-bg-x-11-api, decision:2026-11-12-x1-remember-call-
 * requests X1-2 A). One row per verb of specs/API-SURFACE.md, and one per request that has no
 * CLI verb. A row names the CLI command, the remember_call request type, the members of its data,
 * the rights and the surfaces. remember_call builds the CLI's argv from a request through the
 * members; the test case cli_verbs_match_api_surface checks the table against src/cli.c and the
 * spec.
 */

#include "cli.h"
#include "jsonread.h"

#include <stdbool.h>
#include <stddef.h>

/* How one member of a request's data becomes CLI arguments. */
typedef enum {
    API_STR,    /* "flag", value */
    API_POS,    /* a positional (a string) */
    API_ID,     /* a positional that is a string or a number (a memory id) */
    API_SCALAR, /* "flag", a string or a number (an id, a limit, a count) */
    API_BOOL,   /* "flag" when true */
    API_NEVER,  /* a bool a call refuses when true: the CLI option streams and never ends */
    API_ARR,    /* "flag", item for each string of an array */
    API_VALUES, /* positionals: a string, or an array of strings */
    API_HOOKS,  /* true is --hooks, false is --no-hooks */
    API_TEXT,   /* "--text=VALUE": the literal form that never reads stdin */
    API_BIN1,   /* an array of exactly one bin */
    API_BINN    /* an array of one or more bins */
} ApiKind;

typedef struct {
    const char *name; /* the data member: the CLI's long option name with - as _ */
    const char *flag; /* "--key"; NULL for a positional */
    ApiKind kind;
    char pad_[4]; /* explicit tail padding (kept -Wpadded-clean) */
} ApiMember;

typedef struct {
    const char *cli;          /* the words after `remember`, or NULL: a request with no CLI verb */
    const char *request;      /* "memory.add", or NULL: CLI-only (help, version, dispatch ...) */
    const ApiMember *members; /* ends with a NULL name; NULL: none */
    const char *rights;       /* none, read or read-write, as the spec's Rights column */
    const char *rest;         /* the spec's REST route cell, verbatim */
    const char *mcp;          /* the spec's MCP tool cell, verbatim */
    const char *plan;         /* "main", a plan number, or "-" */
    CliCommand command;       /* CLI_CMD_NONE when the verb is not built */
    CliSub sub;
} ApiRow;

/* What a request's data becomes (api_build): the CLI argv, the members no option has, and the
   bins a list or a search covers. */
typedef struct {
    const char **argv; /* the CLI's rest_argv: the subcommand word, options, positionals */
    size_t argc;
    const char **unknown; /* names of data members the row does not have; they alias data */
    size_t nunknown;
    char **owned; /* the strings argv holds that api_build made */
    size_t nowned;
    char *error;       /* the message of a failure (heap); NULL for out of memory; free it */
    const char *fix;   /* its next step (static) */
    unsigned bin_mask; /* bit i is StoreBin i; 0 when the request named no more than one bin */
    char pad_[4];      /* explicit tail padding (kept -Wpadded-clean) */
} ApiBuild;

/* Build the argv of row from data (an object, or NULL for none). 0 on success. -1 when a member
   has the wrong type or value (error is the message) or memory ran out (error is NULL). */
int api_build(const ApiRow *row, const JsonValue *data, ApiBuild *out);

void api_build_free(ApiBuild *b);

/* The rows, in the order of the spec; *n is their count. */
const ApiRow *api_rows(size_t *n);

/* The row whose request type is request, or NULL. */
const ApiRow *api_row_for_request(const char *request);

/* True when the verb of row is on main: a request of its type runs. */
bool api_row_is_built(const ApiRow *row);

/* The name of a file or directory path member of row whose string value does not start with
   '/', or NULL when every such member is absent or absolute
   (decision:2026-12-25-plan29-relative-path-members). */
const char *api_relative_path_member(const ApiRow *row, const JsonValue *data);

#endif /* REMEMBER_API_TABLE_H */
