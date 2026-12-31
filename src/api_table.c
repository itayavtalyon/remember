#include "api_table.h"

#include "cli.h"
#include "jsonread.h"
#include "store.h"
#include "util.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

/* The braces of these macros format differently in clang-format 18 and 22, so neither formats them.
 */
// clang-format off
/* The members every write takes (X1-6 A): the author and the hooks switch. */
#define AUTHOR_MEMBERS                                                                             \
    {.name = "as", .flag = "--as", .kind = API_STR},                                               \
        {.name = "actor", .flag = "--actor", .kind = API_STR},                                     \
    {                                                                                              \
        .name = "hooks", .flag = NULL, .kind = API_HOOKS                                           \
    }

#define END_MEMBERS {.name = NULL}

#define LOCATOR_MEMBERS                                                                            \
    {.name = "id", .flag = NULL, .kind = API_ID},                                                  \
    {                                                                                              \
        .name = "key", .flag = "--key", .kind = API_STR                                            \
    }

#define FILTER_MEMBERS                                                                             \
    {.name = "tags", .flag = "--tag", .kind = API_ARR},                                            \
        {.name = "created_by", .flag = "--created-by", .kind = API_STR},                           \
        {.name = "updated_by", .flag = "--updated-by", .kind = API_STR},                           \
        {.name = "key", .flag = "--key", .kind = API_STR},                                         \
        {.name = "sort", .flag = "--sort", .kind = API_STR},                                       \
        {.name = "since", .flag = "--since", .kind = API_STR},                                     \
        {.name = "until", .flag = "--until", .kind = API_STR},                                     \
    {                                                                                              \
        .name = "limit", .flag = "--limit", .kind = API_SCALAR                                     \
    }
// clang-format on

static const ApiMember k_add[] = {{.name = "body", .flag = NULL, .kind = API_POS},
                                  {.name = "key", .flag = "--key", .kind = API_STR},
                                  {.name = "tags", .flag = "--tag", .kind = API_ARR},
                                  {.name = "ttl", .flag = "--ttl", .kind = API_STR},
                                  {.name = "expires", .flag = "--expires", .kind = API_STR},
                                  AUTHOR_MEMBERS,
                                  END_MEMBERS};

static const ApiMember k_get[] = {
    LOCATOR_MEMBERS, {.name = "bin", .flag = NULL, .kind = API_BIN1}, END_MEMBERS};

static const ApiMember k_list[] = {FILTER_MEMBERS,
                                   {.name = "cursor", .flag = "--cursor", .kind = API_STR},
                                   {.name = "bin", .flag = NULL, .kind = API_BINN},
                                   END_MEMBERS};

static const ApiMember k_search[] = {
    {.name = "query", .flag = NULL, .kind = API_POS},
    FILTER_MEMBERS,
    {.name = "facet_limit", .flag = "--facet-limit", .kind = API_SCALAR},
    {.name = "bin", .flag = NULL, .kind = API_BINN},
    END_MEMBERS};

static const ApiMember k_update[] = {
    LOCATOR_MEMBERS,
    {.name = "bin", .flag = NULL, .kind = API_BIN1},
    {.name = "text", .flag = NULL, .kind = API_TEXT},
    {.name = "tags", .flag = "--tag", .kind = API_ARR},
    {.name = "clear_tags", .flag = "--clear-tags", .kind = API_BOOL},
    {.name = "ttl", .flag = "--ttl", .kind = API_STR},
    {.name = "expires", .flag = "--expires", .kind = API_STR},
    {.name = "clear_expires", .flag = "--clear-expires", .kind = API_BOOL},
    {.name = "undelete", .flag = "--undelete", .kind = API_BOOL},
    {.name = "if_version_vector", .flag = "--if-version-vector", .kind = API_STR},
    AUTHOR_MEMBERS,
    END_MEMBERS};

static const ApiMember k_delete[] = {
    LOCATOR_MEMBERS, {.name = "bin", .flag = NULL, .kind = API_BIN1}, AUTHOR_MEMBERS, END_MEMBERS};

static const ApiMember k_purge[] = {
    LOCATOR_MEMBERS, {.name = "hooks", .flag = NULL, .kind = API_HOOKS}, END_MEMBERS};

static const ApiMember k_rekey[] = {LOCATOR_MEMBERS,
                                    {.name = "bin", .flag = NULL, .kind = API_BIN1},
                                    {.name = "to_key", .flag = "--to-key", .kind = API_STR},
                                    {.name = "clear_key", .flag = "--clear-key", .kind = API_BOOL},
                                    AUTHOR_MEMBERS,
                                    END_MEMBERS};

#define LINK_MEMBERS                                                                               \
    {.name = "from", .flag = "--from", .kind = API_SCALAR},                                        \
        {.name = "from_key", .flag = "--from-key", .kind = API_STR},                               \
        {.name = "to", .flag = "--to", .kind = API_SCALAR},                                        \
        {.name = "to_key", .flag = "--to-key", .kind = API_STR},                                   \
        {.name = "kind", .flag = "--kind", .kind = API_STR},                                       \
        {.name = "deleted", .flag = "--deleted", .kind = API_BOOL}, AUTHOR_MEMBERS, END_MEMBERS

static const ApiMember k_link[] = {LINK_MEMBERS};

static const ApiMember k_related[] = {LOCATOR_MEMBERS,
                                      {.name = "kind", .flag = "--kind", .kind = API_STR},
                                      {.name = "outgoing", .flag = "--outgoing", .kind = API_BOOL},
                                      {.name = "incoming", .flag = "--incoming", .kind = API_BOOL},
                                      {.name = "deleted", .flag = "--deleted", .kind = API_BOOL},
                                      END_MEMBERS};

static const ApiMember k_tags[] = {{.name = "bin", .flag = NULL, .kind = API_BIN1}, END_MEMBERS};

static const ApiMember k_import[] = {{.name = "from_json", .flag = "--from-json", .kind = API_STR},
                                     {.name = "from_md", .flag = "--from-md", .kind = API_STR},
                                     {.name = "from_csv", .flag = "--from-csv", .kind = API_STR},
                                     {.name = "from_db", .flag = "--from-db", .kind = API_STR},
                                     {.name = "hooks", .flag = NULL, .kind = API_HOOKS},
                                     END_MEMBERS};

static const ApiMember k_export[] = {
    {.name = "format", .flag = "--format", .kind = API_STR},
    {.name = "out", .flag = "--out", .kind = API_STR},
    {.name = "include_expired", .flag = "--include-expired", .kind = API_BOOL},
    {.name = "include_trash", .flag = "--include-trash", .kind = API_BOOL},
    {.name = "exclude_archived", .flag = "--exclude-archived", .kind = API_BOOL},
    {.name = "force", .flag = "--force", .kind = API_BOOL},
    END_MEMBERS};

static const ApiMember k_conflict_accept[] = {{.name = "id", .flag = "--id", .kind = API_SCALAR},
                                              {.name = "keep", .flag = "--keep", .kind = API_STR},
                                              {.name = "hooks", .flag = NULL, .kind = API_HOOKS},
                                              END_MEMBERS};

static const ApiMember k_setting_get[] = {{.name = "key", .flag = NULL, .kind = API_POS},
                                          {.name = "scope", .flag = "--scope", .kind = API_STR},
                                          {.name = "value", .flag = "--value", .kind = API_BOOL},
                                          END_MEMBERS};

static const ApiMember k_setting_list[] = {
    {.name = "prefix", .flag = NULL, .kind = API_POS},
    {.name = "scope", .flag = "--scope", .kind = API_STR},
    {.name = "namespace", .flag = "--namespace", .kind = API_STR},
    {.name = "changed", .flag = "--changed", .kind = API_BOOL},
    {.name = "limit", .flag = "--limit", .kind = API_SCALAR},
    {.name = "cursor", .flag = "--cursor", .kind = API_STR},
    END_MEMBERS};

static const ApiMember k_setting_explain[] = {{.name = "key", .flag = NULL, .kind = API_POS},
                                              {.name = "all", .flag = "--all", .kind = API_BOOL},
                                              END_MEMBERS};

static const ApiMember k_setting_history[] = {
    {.name = "key", .flag = NULL, .kind = API_POS},
    {.name = "scope", .flag = "--scope", .kind = API_STR},
    {.name = "limit", .flag = "--limit", .kind = API_SCALAR},
    {.name = "cursor", .flag = "--cursor", .kind = API_STR},
    END_MEMBERS};

static const ApiMember k_setting_set[] = {{.name = "key", .flag = NULL, .kind = API_POS},
                                          {.name = "value", .flag = NULL, .kind = API_VALUES},
                                          {.name = "clear", .flag = "--clear", .kind = API_BOOL},
                                          {.name = "scope", .flag = "--scope", .kind = API_STR},
                                          AUTHOR_MEMBERS,
                                          END_MEMBERS};

static const ApiMember k_setting_reset[] = {
    {.name = "key", .flag = NULL, .kind = API_POS},
    {.name = "namespace", .flag = "--namespace", .kind = API_STR},
    {.name = "all", .flag = "--all", .kind = API_BOOL},
    {.name = "scope", .flag = "--scope", .kind = API_STR},
    {.name = "yes", .flag = "--yes", .kind = API_BOOL},
    AUTHOR_MEMBERS,
    END_MEMBERS};

static const ApiMember k_setting_import[] = {
    {.name = "file", .flag = NULL, .kind = API_POS},
    {.name = "dry_run", .flag = "--dry-run", .kind = API_BOOL},
    {.name = "scope", .flag = "--scope", .kind = API_STR},
    {.name = "hooks", .flag = NULL, .kind = API_HOOKS},
    END_MEMBERS};

static const ApiMember k_brain_sweep[] = {{.name = "all", .flag = "--all", .kind = API_BOOL},
                                          END_MEMBERS};

static const ApiMember k_plugin_add[] = {{.name = "dir", .flag = NULL, .kind = API_POS},
                                         {.name = "dev", .flag = "--dev", .kind = API_BOOL},
                                         END_MEMBERS};

static const ApiMember k_plugin_named[] = {{.name = "name", .flag = NULL, .kind = API_POS},
                                           END_MEMBERS};

static const ApiMember k_plugin_hook[] = {
    {.name = "name", .flag = NULL, .kind = API_POS},
    {.name = "command", .flag = "--command", .kind = API_ARR},
    {.name = "event", .flag = "--event", .kind = API_ARR},
    {.name = "tag_any", .flag = "--tag-any", .kind = API_ARR},
    {.name = "tag_all", .flag = "--tag-all", .kind = API_ARR},
    {.name = "created_by", .flag = "--created-by", .kind = API_STR},
    {.name = "updated_by", .flag = "--updated-by", .kind = API_STR},
    {.name = "bin", .flag = "--bin", .kind = API_STR},
    {.name = "origin", .flag = "--origin", .kind = API_ARR},
    {.name = "not_caused_by", .flag = "--not-caused-by", .kind = API_ARR},
    {.name = "timeout", .flag = "--timeout", .kind = API_STR},
    {.name = "cwd", .flag = "--cwd", .kind = API_STR},
    {.name = "disabled", .flag = "--disabled", .kind = API_BOOL},
    END_MEMBERS};

static const ApiMember k_enable[] = {{.name = "name", .flag = NULL, .kind = API_POS},
                                     {.name = "scope", .flag = "--scope", .kind = API_STR},
                                     END_MEMBERS};

static const ApiMember k_plugin_status[] = {{.name = "name", .flag = NULL, .kind = API_POS},
                                            {.name = "ack", .flag = "--ack", .kind = API_STR},
                                            END_MEMBERS};

static const ApiMember k_plugin_remove[] = {
    {.name = "name", .flag = NULL, .kind = API_POS},
    {.name = "delete_data", .flag = "--delete-data", .kind = API_BOOL},
    END_MEMBERS};

static const ApiMember k_plugin_log[] = {{.name = "name", .flag = NULL, .kind = API_POS},
                                         {.name = "follow", .flag = "--follow", .kind = API_NEVER},
                                         {.name = "since", .flag = "--since", .kind = API_STR},
                                         END_MEMBERS};

static const ApiMember k_warm[] = {{.name = "plugin", .flag = NULL, .kind = API_POS},
                                   {.name = "wait_ms", .flag = "--wait-ms", .kind = API_SCALAR},
                                   END_MEMBERS};

/* One row per line of the spec's Verbs table, in its order; then the requests that have no CLI
   verb. */
// clang-format off
#define ROW(cli_, request_, members_, rights_, rest_, mcp_, plan_, command_, sub_)                 \
    {.cli = (cli_),                                                                                \
     .request = (request_),                                                                        \
     .members = (members_),                                                                        \
     .rights = (rights_),                                                                          \
     .rest = (rest_),                                                                              \
     .mcp = (mcp_),                                                                                \
     .plan = (plan_),                                                                              \
     .command = (command_),                                                                        \
     .sub = (sub_)}
// clang-format on

static const ApiRow k_rows[] = {
    ROW("help", NULL, NULL, "none", "-", "-", "main", CLI_CMD_HELP, CLI_SUB_NONE),
    ROW("version", NULL, NULL, "none", "-", "-", "main", CLI_CMD_VERSION, CLI_SUB_NONE),
    ROW("add", "memory.add", k_add, "read-write", "`POST /v1/memories`", "`remember_add`", "main",
        CLI_CMD_ADD, CLI_SUB_NONE),
    ROW("get", "memory.get", k_get, "read", "`GET /v1/memories/{id}`", "`remember_get`", "main",
        CLI_CMD_GET, CLI_SUB_NONE),
    ROW("list", "memory.list", k_list, "read", "`GET /v1/memories`", "`remember_list`", "main",
        CLI_CMD_LIST, CLI_SUB_NONE),
    ROW("search", "memory.search", k_search, "read", "`GET /v1/memories/search`",
        "`remember_search`", "main", CLI_CMD_SEARCH, CLI_SUB_NONE),
    ROW("update", "memory.update", k_update, "read-write", "`PATCH /v1/memories/{id}`",
        "`remember_update`", "main", CLI_CMD_UPDATE, CLI_SUB_NONE),
    ROW("delete", "memory.delete", k_delete, "read-write", "`DELETE /v1/memories/{id}`",
        "`remember_delete`", "main", CLI_CMD_DELETE, CLI_SUB_NONE),
    ROW("purge", "memory.purge", k_purge, "read-write", "-", "-", "main", CLI_CMD_PURGE,
        CLI_SUB_NONE),
    ROW("rekey", "memory.rekey", k_rekey, "read-write", "`POST /v1/memories/{id}/rekey`",
        "`remember_rekey`", "main", CLI_CMD_REKEY, CLI_SUB_NONE),
    ROW("link", "memory.link", k_link, "read-write", "`POST /v1/memories/{id}/links`",
        "`remember_link`", "main", CLI_CMD_LINK, CLI_SUB_NONE),
    ROW("unlink", "memory.unlink", k_link, "read-write",
        "`DELETE /v1/memories/{id}/links/{to}` (`?kind=`)", "`remember_unlink`", "main",
        CLI_CMD_UNLINK, CLI_SUB_NONE),
    ROW("related", "memory.related", k_related, "read", "`GET /v1/memories/{id}/related`",
        "`remember_related`", "main", CLI_CMD_RELATED, CLI_SUB_NONE),
    ROW("tags", "tag.list", k_tags, "read", "`GET /v1/tags`", "`remember_tags`", "main",
        CLI_CMD_TAGS, CLI_SUB_NONE),
    ROW("import", "memory.import", k_import, "read-write", "-", "-", "main", CLI_CMD_IMPORT,
        CLI_SUB_NONE),
    ROW("export", "memory.export", k_export, "read", "-", "-", "main", CLI_CMD_EXPORT,
        CLI_SUB_NONE),
    ROW("conflicts", "conflict.list", NULL, "read", "`GET /v1/conflicts`",
        "`remember_conflicts` (`action` `list`)", "main", CLI_CMD_CONFLICTS, CLI_SUB_NONE),
    ROW("conflict accept", "conflict.accept", k_conflict_accept, "read-write",
        "`POST /v1/conflicts/{id}/accept`", "`remember_conflicts` (`action` `accept`)", "main",
        CLI_CMD_CONFLICT, CLI_SUB_CONFLICT_ACCEPT),
    ROW("device", "device.get", NULL, "read", "-", "-", "main", CLI_CMD_DEVICE, CLI_SUB_NONE),
    ROW("device new", "device.new", NULL, "read", "-", "-", "main", CLI_CMD_DEVICE,
        CLI_SUB_DEVICE_NEW),
    ROW("repair search-index", "repair.search_index", NULL, "read-write", "-", "-", "main",
        CLI_CMD_REPAIR, CLI_SUB_REPAIR_SEARCH_INDEX),
    ROW("brain new-id", "brain.new_id", NULL, "read-write", "-", "-", "main", CLI_CMD_BRAIN,
        CLI_SUB_BRAIN_NEW_ID),
    ROW("brain list", "brain.list", NULL, "none", "-", "-", "main", CLI_CMD_BRAIN,
        CLI_SUB_BRAIN_LIST),
    ROW("brain prune", "brain.prune", NULL, "none", "-", "-", "main", CLI_CMD_BRAIN,
        CLI_SUB_BRAIN_PRUNE),
    ROW("settings get", "setting.get", k_setting_get, "read", "`GET /v1/settings/{key}`",
        "`remember_settings` (`action` `get`)", "main", CLI_CMD_SETTINGS, CLI_SUB_SETTINGS_GET),
    ROW("settings list", "setting.list", k_setting_list, "read", "`GET /v1/settings`",
        "`remember_settings` (`action` `list`)", "main", CLI_CMD_SETTINGS, CLI_SUB_SETTINGS_LIST),
    ROW("settings explain", "setting.explain", k_setting_explain, "read",
        "`GET /v1/settings/{key}/explain`", "`remember_settings` (`action` `explain`)", "main",
        CLI_CMD_SETTINGS, CLI_SUB_SETTINGS_EXPLAIN),
    ROW("settings history", "setting.history", k_setting_history, "read", "-", "-", "main",
        CLI_CMD_SETTINGS, CLI_SUB_SETTINGS_HISTORY),
    ROW("settings export", NULL, NULL, "read", "-", "-", "main", CLI_CMD_SETTINGS,
        CLI_SUB_SETTINGS_EXPORT),
    ROW("settings set", "setting.set", k_setting_set, "read-write", "-", "-", "main",
        CLI_CMD_SETTINGS, CLI_SUB_SETTINGS_SET),
    ROW("settings reset", "setting.reset", k_setting_reset, "read-write", "-", "-", "main",
        CLI_CMD_SETTINGS, CLI_SUB_SETTINGS_RESET),
    ROW("settings import", "setting.import", k_setting_import, "read-write", "-", "-", "main",
        CLI_CMD_SETTINGS, CLI_SUB_SETTINGS_IMPORT),
    ROW("brain sweep", "brain.sweep", k_brain_sweep, "read-write", "-", "-", "main", CLI_CMD_BRAIN,
        CLI_SUB_BRAIN_SWEEP),
    ROW("dispatch", NULL, NULL, "read-write", "-", "-", "main", CLI_CMD_DISPATCH, CLI_SUB_NONE),
    ROW("plugin add", "plugin.add", k_plugin_add, "read-write", "-", "-", "main", CLI_CMD_PLUGIN,
        CLI_SUB_PLUGIN_ADD),
    ROW("plugin hook", "plugin.hook", k_plugin_hook, "read-write", "-", "-", "main", CLI_CMD_PLUGIN,
        CLI_SUB_PLUGIN_HOOK),
    ROW("plugin list", "plugin.list", NULL, "read", "-", "-", "main", CLI_CMD_PLUGIN,
        CLI_SUB_PLUGIN_LIST),
    ROW("plugin show", "plugin.show", k_plugin_named, "read", "-", "-", "main", CLI_CMD_PLUGIN,
        CLI_SUB_PLUGIN_SHOW),
    ROW("plugin status", "plugin.status", k_plugin_status, "read-write", "-", "-", "main",
        CLI_CMD_PLUGIN, CLI_SUB_PLUGIN_STATUS),
    ROW("plugin enable", "plugin.enable", k_enable, "read-write", "-", "-", "main", CLI_CMD_PLUGIN,
        CLI_SUB_PLUGIN_ENABLE),
    ROW("plugin disable", "plugin.disable", k_enable, "read-write", "-", "-", "main",
        CLI_CMD_PLUGIN, CLI_SUB_PLUGIN_DISABLE),
    ROW("plugin trust", "plugin.trust", k_plugin_named, "read-write", "-", "-", "main",
        CLI_CMD_PLUGIN, CLI_SUB_PLUGIN_TRUST),
    ROW("plugin remove", "plugin.remove", k_plugin_remove, "read-write", "-", "-", "main",
        CLI_CMD_PLUGIN, CLI_SUB_PLUGIN_REMOVE),
    ROW("plugin log", "plugin.log", k_plugin_log, "read", "-", "-", "main", CLI_CMD_PLUGIN,
        CLI_SUB_PLUGIN_LOG),
    ROW("plugin rerun", NULL, NULL, "read-write", "-", "-", "main", CLI_CMD_PLUGIN,
        CLI_SUB_PLUGIN_RERUN),
    ROW("plugin reindex", "plugin.reindex", NULL, "read-write", "-", "-", "36", CLI_CMD_NONE,
        CLI_SUB_NONE),
    ROW("plugin test", "plugin.test", NULL, "read-write", "-", "-", "38", CLI_CMD_NONE,
        CLI_SUB_NONE),
    ROW("daemon", NULL, NULL, "read-write", "-", "-", "39", CLI_CMD_NONE, CLI_SUB_NONE),
    ROW("daemon install", "daemon.install", NULL, "none", "-", "-", "40, 41", CLI_CMD_NONE,
        CLI_SUB_NONE),
    ROW("sync peers", "sync.peers", NULL, "read", "-", "-", "44", CLI_CMD_NONE, CLI_SUB_NONE),
    ROW("sync pull", "sync.pull", NULL, "read-write", "-", "-", "-", CLI_CMD_NONE, CLI_SUB_NONE),
    ROW("archive", "memory.archive", NULL, "read-write", "`POST /v1/memories/{id}/archive`",
        "`remember_archive`", "-", CLI_CMD_NONE, CLI_SUB_NONE),
    ROW("unarchive", "memory.unarchive", NULL, "read-write", "`POST /v1/memories/{id}/unarchive`",
        "`remember_unarchive`", "-", CLI_CMD_NONE, CLI_SUB_NONE),
    /* Requests with no CLI verb (X1-10 B). */
    ROW(NULL, "plugin.warm", k_warm, "read", "-", "-", "36", CLI_CMD_NONE, CLI_SUB_NONE),
};

const ApiRow *api_rows(size_t *n)
{
    *n = sizeof(k_rows) / sizeof(k_rows[0]);
    return k_rows;
}

const ApiRow *api_row_for_request(const char *request)
{
    size_t i = 0;

    for (i = 0; i < sizeof(k_rows) / sizeof(k_rows[0]); i++) {
        if (k_rows[i].request != NULL && strcmp(k_rows[i].request, request) == 0) {
            return &k_rows[i];
        }
    }
    return NULL;
}

bool api_row_is_built(const ApiRow *row)
{
    return row->command != CLI_CMD_NONE;
}

/* Handle-API file and directory path members: a relative path is refused
   (decision:2026-12-25-plan29-relative-path-members). */
static bool is_handle_path_member(const char *request, const char *name)
{
    if (request == NULL || name == NULL) {
        return false;
    }
    if (strcmp(request, "memory.export") == 0) {
        return strcmp(name, "out") == 0;
    }
    if (strcmp(request, "memory.import") == 0) {
        bool from_json = strcmp(name, "from_json") == 0;
        bool from_md = strcmp(name, "from_md") == 0;
        bool from_csv = strcmp(name, "from_csv") == 0;
        bool from_db = strcmp(name, "from_db") == 0;

        return (from_json || from_md || from_csv || from_db) != 0;
    }
    if (strcmp(request, "setting.import") == 0) {
        return strcmp(name, "file") == 0;
    }
    if (strcmp(request, "plugin.add") == 0) {
        return strcmp(name, "dir") == 0;
    }
    return false;
}

const char *api_relative_path_member(const ApiRow *row, const JsonValue *data)
{
    size_t i = 0;

    if (row == NULL || row->request == NULL || data == NULL || data->type != JSON_OBJECT) {
        return NULL;
    }
    for (i = 0; i < data->u.object.n; i++) {
        const char *name = data->u.object.members[i].key;
        const JsonValue *v = data->u.object.members[i].value;
        const char *path = v != NULL && v->type == JSON_STRING ? v->u.string.bytes : NULL;

        if (is_handle_path_member(row->request, name) && path != NULL && path[0] != '/') {
            return name;
        }
    }
    return NULL;
}

/* ---- request data to CLI arguments ------------------------------------------------------- */

/* Failures of a bad request member. */
static const char k_fix_member[] = "Check the member against the request type's member list.";
static const char k_fix_bin[] = "Use live, expired or deleted, once each.";

typedef struct {
    const char **items;
    size_t n;
    size_t cap;
} StrList;

enum { LIST_FIRST_CAP = 8 };

static int list_push(StrList *l, const char *s)
{
    if (l->n == l->cap) {
        size_t cap = l->cap != 0U ? l->cap * 2U : (size_t)LIST_FIRST_CAP;
        const char **grown = (const char **)realloc((void *)l->items, cap * sizeof(*grown));

        if (grown == NULL) {
            return -1;
        }
        l->items = grown;
        l->cap = cap;
    }
    l->items[l->n++] = s;
    return 0;
}

/* Everything one build holds while it runs. */
typedef struct {
    ApiBuild *out;
    StrList argv;
    StrList positionals;
    StrList unknown;
} Builder;

static int fail(Builder *b, const char *fix, char *message)
{
    b->out->error = message;
    b->out->fix = fix;
    return -1;
}

static int fail_type(Builder *b, const char *name, const char *want)
{
    return fail(b, k_fix_member, str_fmt("the member \"%s\" must be %s.", name, want));
}

/* A member a call takes only as false (or not at all). */
static int refuse_true(Builder *b, const char *name, const JsonValue *v)
{
    return v->type == JSON_BOOL && !v->u.boolean ? 0 : fail_type(b, name, "false");
}

static const char *string_of(const JsonValue *v)
{
    return v->type == JSON_STRING ? v->u.string.bytes : NULL;
}

/* The text of a string or a number; NULL for any other type. */
static const char *text_of(const JsonValue *v)
{
    return v->type == JSON_NUMBER ? v->u.number.bytes : string_of(v);
}

/* A string the build made: api_build_free frees it. */
static int push_owned(Builder *b, char *s)
{
    ApiBuild *out = b->out;
    char **grown = NULL;

    if (s == NULL) {
        return -1;
    }
    grown = (char **)realloc((void *)out->owned, (out->nowned + 1U) * sizeof(*grown));
    if (grown == NULL) {
        free(s);
        return -1;
    }
    out->owned = grown;
    out->owned[out->nowned++] = s;
    return list_push(&b->argv, s);
}

static unsigned bin_bit(const char *name)
{
    static const char *const k_names[] = {"live", "expired", "deleted"};
    unsigned i = 0;

    for (i = 0; name != NULL && i < sizeof(k_names) / sizeof(k_names[0]); i++) {
        if (strcmp(k_names[i], name) == 0) {
            return 1U << i;
        }
    }
    return 0U;
}

/* bin: an array of live, expired or deleted. One bin is the CLI's own flag (live is none). A
   list or a search takes several, as a mask (G1 A, X1-5 C); every other request takes one. */
static int take_bins(Builder *b, const JsonValue *v, bool multi)
{
    unsigned mask = 0U;
    size_t i = 0;

    if (v->type != JSON_ARRAY) {
        return fail_type(b, "bin", "an array of bins");
    }
    if (v->u.array.n == 0U || (!multi && v->u.array.n != 1U)) {
        if (multi) {
            return fail(b, k_fix_bin, str_fmt("the member \"bin\" must hold one or more bins."));
        }
        return fail(b, k_fix_bin, str_fmt("the member \"bin\" must hold exactly one bin."));
    }
    for (i = 0; i < v->u.array.n; i++) {
        unsigned bit = bin_bit(string_of(v->u.array.items[i]));

        if (bit == 0U) {
            return fail(b, k_fix_bin,
                        str_fmt("the member \"bin\" holds a value that is not a bin."));
        }
        mask |= bit;
    }
    if ((mask & (mask - 1U)) != 0U) {
        b->out->bin_mask = mask;
        return 0;
    }
    if (mask == STORE_BIN_BIT(STORE_BIN_EXPIRED)) {
        return list_push(&b->argv, "--expired");
    }
    if (mask == STORE_BIN_BIT(STORE_BIN_DELETED)) {
        return list_push(&b->argv, "--deleted");
    }
    return 0;
}

/* A string, a number or a boolean as the text the CLI takes (a setting's value). NULL for any
   other type. */
static const char *scalar_text(const JsonValue *v)
{
    if (v->type == JSON_BOOL && v->u.boolean) {
        return "true";
    }
    if (v->type == JSON_BOOL) {
        return "false";
    }
    return text_of(v);
}

/* One string, or each string of an array, as flag value pairs or as positionals. A setting's
   values may also be numbers and booleans. */
static int take_strings(Builder *b, const ApiMember *m, const JsonValue *v)
{
    size_t n = v->type == JSON_ARRAY ? v->u.array.n : 1U;
    size_t i = 0;

    for (i = 0; i < n; i++) {
        const JsonValue *item = v->type == JSON_ARRAY ? v->u.array.items[i] : v;
        const char *text = m->kind == API_VALUES ? scalar_text(item) : string_of(item);

        if (text == NULL || (v->type == JSON_ARRAY ? false : m->kind == API_ARR)) {
            return fail_type(b, m->name,
                             m->kind == API_VALUES ? "a value or an array of values"
                                                   : "an array of strings");
        }
        if ((m->flag != NULL && list_push(&b->argv, m->flag) != 0) ||
            list_push(m->flag != NULL ? &b->argv : &b->positionals, text) != 0) {
            return -1;
        }
    }
    return 0;
}

/* One member. The kinds that only differ in how the value is written share a branch. */
static int take_member(Builder *b, const ApiMember *m, const JsonValue *v)
{
    const char *text = NULL;

    switch (m->kind) {
    case API_BIN1:
    case API_BINN:
        return take_bins(b, v, m->kind == API_BINN);
    case API_NEVER:
        return refuse_true(b, m->name, v);
    case API_BOOL:
    case API_HOOKS:
        if (v->type != JSON_BOOL) {
            return fail_type(b, m->name, "true or false");
        }
        if (m->kind == API_HOOKS && v->u.boolean) {
            return list_push(&b->argv, "--hooks");
        }
        if (m->kind == API_HOOKS) {
            return list_push(&b->argv, "--no-hooks");
        }
        if (v->u.boolean) {
            return list_push(&b->argv, m->flag);
        }
        return 0;
    case API_ARR:
    case API_VALUES:
        return take_strings(b, m, v);
    case API_TEXT:
        text = string_of(v);
        if (text == NULL) {
            return fail_type(b, m->name, "a string");
        }
        return push_owned(b, str_fmt("--text=%s", text));
    case API_ID:
    case API_SCALAR:
    case API_POS:
    case API_STR:
    default:
        text = m->kind == API_STR || m->kind == API_POS ? string_of(v) : text_of(v);
        if (text == NULL) {
            return fail_type(b, m->name,
                             m->kind == API_SCALAR ? "a string or a number" : "a string");
        }
        if (m->flag == NULL) {
            return list_push(&b->positionals, text);
        }
        return list_push(&b->argv, m->flag) != 0 ? -1 : list_push(&b->argv, text);
    }
}

static const ApiMember *find_row_member(const ApiRow *row, const char *name)
{
    const ApiMember *m = row->members;

    for (; m != NULL && m->name != NULL; m++) {
        if (strcmp(m->name, name) == 0) {
            return m;
        }
    }
    return NULL;
}

/* qsort over member names. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) qsort passes the two slots
static int cmp_name(const void *left, const void *right)
{
    return strcmp(*(const char *const *)left, *(const char *const *)right);
}

/* Sets *twice to a name that two members of data share, or NULL. -1 when out of memory. Sorted, so
   a request of N members costs N log N compares, not N^2 (plan 29 review: 100000 members took most
   of a minute). */
static int name_twice(const JsonValue *data, const char **twice)
{
    size_t n = data != NULL ? data->u.object.n : 0U;
    const char **names = NULL;
    size_t i = 0;

    *twice = NULL;
    if (n < 2U) {
        return 0;
    }
    names = (const char **)malloc(n * sizeof(*names));
    if (names == NULL) {
        return -1;
    }
    for (i = 0; i < n; i++) {
        names[i] = data->u.object.members[i].key;
    }
    qsort((void *)names, n, sizeof(*names), cmp_name);
    for (i = 1; i < n && *twice == NULL; i++) {
        if (strcmp(names[i - 1U], names[i]) == 0) {
            *twice = names[i];
        }
    }
    free((void *)names);
    return 0;
}

/* Each member of data, in the request's order. A member twice, or one no option has. */
static int take_members(Builder *b, const ApiRow *row, const JsonValue *data)
{
    const char *twice = NULL;
    size_t i = 0;

    if (name_twice(data, &twice) != 0) {
        return -1;
    }
    if (twice != NULL) {
        return fail(b, k_fix_member, str_fmt("the member \"%s\" is there twice.", twice));
    }
    for (i = 0; data != NULL && i < data->u.object.n; i++) {
        const char *name = data->u.object.members[i].key;
        const JsonValue *v = data->u.object.members[i].value;
        const ApiMember *m = find_row_member(row, name);

        if (m == NULL) {
            if (list_push(&b->unknown, name) != 0) {
                return -1;
            }
        } else if (v->type != JSON_NULL && take_member(b, m, v) != 0) {
            return -1;
        }
    }
    return 0;
}

/* The positionals go last, after "--" when one starts with "-" (a body "-" is text, not stdin). */
static int finish_argv(Builder *b)
{
    size_t i = 0;
    bool dashes = false;

    for (i = 0; i < b->positionals.n; i++) {
        if (b->positionals.items[i][0] == '-') {
            dashes = true;
        }
    }
    if (dashes && list_push(&b->argv, "--") != 0) {
        return -1;
    }
    for (i = 0; i < b->positionals.n; i++) {
        if (list_push(&b->argv, b->positionals.items[i]) != 0) {
            return -1;
        }
    }
    return 0;
}

int api_build(const ApiRow *row, const JsonValue *data, ApiBuild *out)
{
    Builder b;
    int rc = 0;

    memset(&b, 0, sizeof(b));
    memset(out, 0, sizeof(*out));
    b.out = out;
    if (row->sub != CLI_SUB_NONE) {
        rc = list_push(&b.argv, cli_subcommand_name(row->sub));
    }
    rc = rc != 0 || take_members(&b, row, data) != 0 || finish_argv(&b) != 0 ? -1 : 0;
    out->argv = b.argv.items;
    out->argc = b.argv.n;
    out->unknown = b.unknown.items;
    out->nunknown = b.unknown.n;
    free((void *)b.positionals.items);
    if (rc != 0) {
        api_build_free(out);
    }
    return rc;
}

void api_build_free(ApiBuild *b)
{
    size_t i = 0;

    for (i = 0; i < b->nowned; i++) {
        free(b->owned[i]);
    }
    free((void *)b->owned);
    free((void *)b->argv);
    free((void *)b->unknown);
    b->owned = NULL;
    b->argv = NULL;
    b->unknown = NULL;
    b->argc = 0;
    b->nowned = 0;
    b->nunknown = 0;
}
