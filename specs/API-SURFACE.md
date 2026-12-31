# API surface: the engine verb table

This file is the one engine verb table (`decision:2026-11-07-bg-x-11-api`, R 012). One row per verb: each CLI command and each subcommand, with its arguments, rights, REST route, MCP tool, the plan that adds it, why it is not a flag or a subcommand of another verb, the `remember_call` request type and the members of that request's `data`. The same table is `src/api_table.c`, which `remember_call` builds its CLI arguments from (`specs/LIBRARY-API.md`); the daemon and Cloud serve REST and `/mcp` from it too, so the surfaces cannot drift (log 019 V1-14). The file name is the one `decision:2026-11-12-x1-remember-call-requests` (X1-2 A) fixed (`decision:2026-11-18-verb-table-is-api-surface`).

## The rule (`decision:2026-11-18-verb-ladder`)

- A new top-level verb or a new subcommand enters this table in the same pull request that adds it. A new subcommand also enters `k_subcommands` in `src/cli.c` (`decision:2026-11-20-subcommand-table`).
- A new top-level verb needs Itay's approval in a decision entry. Its row names that decision.
- Prefer, in this order: a flag on an existing verb; a subcommand under an existing noun; only then a new top-level verb. The last column says why a row could not take a higher rung.

The test case `cli_verbs_match_api_surface` (suite `cli`, `tests/test_cli.c`, run by the ctest `step_gate`) keeps the table true. It fails when:

- a top-level verb in the CLI dispatch table (`k_commands` in `src/cli.c`) has no row with plan `main`;
- a subcommand in the CLI subcommand table (`k_subcommands` in `src/cli.c`) has no row with plan `main`;
- a row with plan `main` names a top-level verb or a subcommand that those tables do not have;
- the Rights of a row with plan `main` differs from `app_command_class` (plan 27b), which classes every verb, including the ones that open no brain;
- a row in the Verbs section cannot be read: not 9 cells, or a command that is not one code span `remember WORD...`;
- a spec row and the table row of `src/api_table.c` (the row with the same CLI words) differ in Rights, REST route, MCP tool, Plan, Request type or Members, or either has no counterpart in the other, or a table row on `main` dispatches to another verb than its words, or a planned row dispatches to one;
- a request that has no CLI verb has no row in the section below, or its row differs from the table.

The Arguments and Why columns are prose that people write. The other columns are the table's: change `src/api_table.c` and this file together, or that test fails. `REMEMBER_PRINT_API_ROWS=1 remember_tests remember --only cli` prints each table row's request type and members, to paste here.

When a plan ships a planned row, it changes that row's plan to `main` in the same pull request.

## Columns

- **CLI command**: the words after `remember`.
- **Arguments**: the command's own arguments. Global options (`--db`, `--json`, `--strict`, `--color`, `--quiet`, `--busy-timeout`, `--no-create`) are on every command and are not listed. `LOC` is a locator: `ID` or `--key KEY`. `BIN` is `--trash`, `--expired` or `--deleted`. `AUTHOR` is `--as KIND` and `--actor ID`. `HOOKS` is `--hooks` or `--no-hooks`.
- **Rights**: what the verb does to the brain. `read-write`: a brain from a newer remember refuses it (plan 27b). `read`: it runs on such a brain and warns. `none`: it opens no brain.
- **REST route** and **MCP tool**: `-` when the verb has no REST route and no MCP tool. `dispatch`, `plugin rerun`, `help` and `version` are CLI-only and have no remember_call request either. Only the rows in `decision:2026-11-18-surfaces-catalog-plus-rekey` have them, and each route has one tool or tool action (REST mirrors MCP). Routes: `decision:2026-11-18-rest-routes` and JSON-STYLE 1.7a. Tools: log 018 V1-13 (`decision:mcp-tool-catalog`), V1-07, `decision:2026-11-18-mcp-conflicts-accept`.
- **Plan**: `main` when the verb is on main, else the plan that adds it, or `-` when no plan builds it yet.
- **Request type**: the `<noun>.<verb>` of the `remember_call` request (`decision:2026-11-12-x1-remember-call-requests`), or `-` for a verb that has none: `help`, `version`, `dispatch`, `plugin rerun`, `daemon` and `settings export` (its reply is a document, not a message). A row that is not on main is a reserved request: it answers `unknown_request_type` until its plan builds it, except the stubs `decision:2026-11-22-plan29-stop-and-ask` names (`plugin.add`, `plugin.trust` and `plugin.hook` without a confirm callback, `plugin.enable`, `plugin.warm`).
- **Members**: the names in the request's `data`: the CLI's long option names with `-` as `_`, and the named positionals (`body`, `query`, `id`, `key`). `name[]` is an array (a repeatable option, or `bin`); every other member is a string, a number or a boolean. A member not listed adds an `unknown_field` warning and is ignored (X1-7 B). A planned row lists none until the plan that builds it gives it options; the plugin rows list what plan 29's approval stubs read.

## Verbs

| CLI command | Arguments | Rights | REST route | MCP tool | Plan | Why not a flag or subcommand | Request type | Members |
|---|---|---|---|---|---|---|---|---|
| `remember help` | `[COMMAND]` | none | - | - | main | On main before the ladder (`decision:2026-11-18-top-level-approvals`). | - | - |
| `remember version` | none | none | - | - | main | On main before the ladder. | - | - |
| `remember add` | `BODY\|-`, `--key`, `--tag`..., `--ttl` or `--expires`, AUTHOR, HOOKS | read-write | `POST /v1/memories` | `remember_add` | main | On main before the ladder. | `memory.add` | `body`, `key`, `tags[]`, `ttl`, `expires`, `as`, `actor`, `hooks` |
| `remember get` | LOC, BIN | read | `GET /v1/memories/{id}` | `remember_get` | main | On main before the ladder. | `memory.get` | `id`, `key`, `bin[]` |
| `remember list` | `--tag`..., `--created-by`, `--updated-by`, `--key`, `--sort`, `--since`, `--until`, `--limit`, `--cursor`, BIN | read | `GET /v1/memories` | `remember_list` | main | On main before the ladder. | `memory.list` | `tags[]`, `created_by`, `updated_by`, `key`, `sort`, `since`, `until`, `limit`, `cursor`, `bin[]` |
| `remember search` | `QUERY`, `--tag`..., `--created-by`, `--updated-by`, `--key`, `--sort`, `--since`, `--until`, `--limit`, `--facet-limit`, BIN | read | `GET /v1/memories/search` | `remember_search` | main | On main before the ladder. | `memory.search` | `query`, `tags[]`, `created_by`, `updated_by`, `key`, `sort`, `since`, `until`, `limit`, `facet_limit`, `bin[]` |
| `remember update` | LOC, BIN, `--text`, `--tag`... or `--clear-tags`, `--ttl`, `--expires` or `--clear-expires`, `--undelete`, `--if-version-vector`, AUTHOR, HOOKS | read-write | `PATCH /v1/memories/{id}` | `remember_update` | main | On main before the ladder. | `memory.update` | `id`, `key`, `bin[]`, `text`, `tags[]`, `clear_tags`, `ttl`, `expires`, `clear_expires`, `undelete`, `if_version_vector`, `as`, `actor`, `hooks` |
| `remember delete` | LOC, BIN, or `--expired` alone; AUTHOR, HOOKS | read-write | `DELETE /v1/memories/{id}` | `remember_delete` | main | On main before the ladder. | `memory.delete` | `id`, `key`, `bin[]`, `as`, `actor`, `hooks` |
| `remember purge` | LOC, HOOKS | read-write | - | - | main | On main before the ladder. Plan 32 made it one row, already expired or deleted, by `LOC`; the whole-bin forms are gone (`decision:2026-11-18-plan32-grill-purge-delete-forms`). | `memory.purge` | `id`, `key`, `hooks` |
| `remember rekey` | LOC, BIN, `--to-key` or `--clear-key`, AUTHOR, HOOKS | read-write | `POST /v1/memories/{id}/rekey` | `remember_rekey` | main | On main before the ladder. | `memory.rekey` | `id`, `key`, `bin[]`, `to_key`, `clear_key`, `as`, `actor`, `hooks` |
| `remember link` | `ID ID`, or `--from` or `--from-key` and `--to` or `--to-key`; `--kind`, `--deleted`, AUTHOR, HOOKS | read-write | `POST /v1/memories/{id}/links` | `remember_link` | main | On main before the ladder. | `memory.link` | `from`, `from_key`, `to`, `to_key`, `kind`, `deleted`, `as`, `actor`, `hooks` |
| `remember unlink` | `ID ID`, or `--from` or `--from-key` and `--to` or `--to-key`; `--kind`, `--deleted`, AUTHOR, HOOKS | read-write | `DELETE /v1/memories/{id}/links/{to}` (`?kind=`) | `remember_unlink` | main | On main before the ladder. | `memory.unlink` | `from`, `from_key`, `to`, `to_key`, `kind`, `deleted`, `as`, `actor`, `hooks` |
| `remember related` | LOC, `--kind`, `--outgoing`, `--incoming`, `--deleted` | read | `GET /v1/memories/{id}/related` | `remember_related` | main | On main before the ladder. | `memory.related` | `id`, `key`, `kind`, `outgoing`, `incoming`, `deleted` |
| `remember tags` | BIN | read | `GET /v1/tags` | `remember_tags` | main | On main before the ladder. | `tag.list` | `bin[]` |
| `remember import` | `--from-db`, `--from-json`, `--from-md` or `--from-csv` `PATH`, HOOKS | read-write | - | - | main | On main before the ladder. | `memory.import` | `from_json`, `from_md`, `from_csv`, `from_db`, `hooks` |
| `remember export` | `--format json\|md\|csv`, `--out PATH`, `--include-expired`, `--include-trash`, `--exclude-archived`, `--force` | read | - | - | main | On main before the ladder. | `memory.export` | `format`, `out`, `include_expired`, `include_trash`, `exclude_archived`, `force` |
| `remember conflicts` | none | read | `GET /v1/conflicts` | `remember_conflicts` (`action` `list`) | main | On main before the ladder. | `conflict.list` | none |
| `remember conflict accept` | `--id N`, `--keep local\|incoming\|both`, HOOKS | read-write | `POST /v1/conflicts/{id}/accept` | `remember_conflicts` (`action` `accept`) | main | On main before the ladder. | `conflict.accept` | `id`, `keep`, `hooks` |
| `remember device` | none | read | - | - | main | On main before the ladder. | `device.get` | none |
| `remember device new` | none | read | - | - | main | Subcommand of `device`. It mints the sidecar file and writes nothing to the brain (007 ST-10.2). | `device.new` | none |
| `remember repair search-index` | none | read-write | - | - | main | Subcommand of `repair`. | `repair.search_index` | none |
| `remember brain new-id` | none | read-write | - | - | main | Subcommand of `brain`. | `brain.new_id` | none |
| `remember brain list` | none | none | - | - | main | Subcommand of `brain`. It reads `brains.json` only. | `brain.list` | none |
| `remember brain prune` | none | none | - | - | main | Subcommand of `brain`. It writes `brains.json` only. | `brain.prune` | none |
| `remember settings get` | `KEY`, `--scope`, `--value` | read | `GET /v1/settings/{key}` | `remember_settings` (`action` `get`) | main | Subcommand of `settings`. | `setting.get` | `key`, `scope`, `value` |
| `remember settings list` | `[PREFIX]`, `--scope`, `--namespace`, `--changed`, `--limit`, `--cursor` | read | `GET /v1/settings` | `remember_settings` (`action` `list`) | main | Subcommand of `settings`. | `setting.list` | `prefix`, `scope`, `namespace`, `changed`, `limit`, `cursor` |
| `remember settings explain` | `KEY` or `--all` | read | `GET /v1/settings/{key}/explain` | `remember_settings` (`action` `explain`) | main | Subcommand of `settings` (route: `decision:2026-11-18-rest-settings-explain`). | `setting.explain` | `key`, `all` |
| `remember settings history` | `[KEY]`, `--scope`, `--limit`, `--cursor` | read | - | - | main | Subcommand of `settings`. | `setting.history` | `key`, `scope`, `limit`, `cursor` |
| `remember settings export` | `--scope brain\|user\|all` | read | - | - | main | Subcommand of `settings`. | - | - |
| `remember settings set` | `KEY VALUE...` or `KEY --clear`, `--scope`, AUTHOR, HOOKS | read-write | - | - | main | Subcommand of `settings`. No settings write on REST or MCP (`decision:mcp-tool-catalog`). | `setting.set` | `key`, `value`, `clear`, `scope`, `as`, `actor`, `hooks` |
| `remember settings reset` | `KEY` or `--namespace NS --yes`, with `--scope`; or `--all --scope S --yes`; AUTHOR, HOOKS | read-write | - | - | main | Subcommand of `settings`. | `setting.reset` | `key`, `namespace`, `all`, `scope`, `yes`, `as`, `actor`, `hooks` |
| `remember settings import` | `FILE`, `--dry-run`, `--scope`, HOOKS | read-write | - | - | main | Subcommand of `settings`. | `setting.import` | `file`, `dry_run`, `scope`, `hooks` |
| `remember brain sweep` | `--all` | read-write | - | - | main | Subcommand of `brain`, which owns `brains.json` (`decision:2026-11-18-sweep-under-brain`). Not a flag: no existing verb sweeps on request. | `brain.sweep` | `all` |
| `remember dispatch` | none | read-write | - | - | main | New top-level verb, approved in `decision:2026-11-18-dispatch-user-facing`. It drains the outbox of one brain, which no noun owns. | - | - |
| `remember plugin add` | `DIR`, `--dev` | read-write | - | - | main | New noun `plugin`, approved in `decision:2026-11-18-top-level-approvals`. | `plugin.add` | `dir`, `dev` |
| `remember plugin hook` | `NAME --command PATH [ARG...] --event EVENT`..., the filter options, `--timeout`, `--cwd`, `--disabled` | read-write | - | - | main | Subcommand of `plugin`: a hook is a one-action plugin (`decision:2026-11-18-hook-under-plugin`). | `plugin.hook` | `name`, `command[]`, `event[]`, `tag_any[]`, `tag_all[]`, `created_by`, `updated_by`, `bin`, `origin[]`, `not_caused_by[]`, `timeout`, `cwd`, `disabled` |
| `remember plugin list` | none | read | - | - | main | Subcommand of `plugin` (`decision:2026-11-18-plugin-reads-stay`). | `plugin.list` | none |
| `remember plugin show` | `NAME` | read | - | - | main | Subcommand of `plugin`. Manifest and settings, not runtime state. | `plugin.show` | `name` |
| `remember plugin status` | `[NAME]`, `--ack NAME` | read-write | - | - | main | Subcommand of `plugin`. Runtime state; `--ack` clears a halt, so the row is read-write. | `plugin.status` | `name`, `ack` |
| `remember plugin enable` | `NAME`, `--scope brain` | read-write | - | - | main | Subcommand of `plugin`. Not `settings set`: it also clears a crash loop and starts a backfill (`decision:2026-11-18-plugin-enable-stays`). It asks nothing (`decision:2026-11-20-plugin-enable-asks-nothing`). | `plugin.enable` | `name`, `scope` |
| `remember plugin disable` | `NAME`, `--scope brain` | read-write | - | - | main | Subcommand of `plugin`, the pair of `enable`. | `plugin.disable` | `name`, `scope` |
| `remember plugin trust` | `NAME` | read-write | - | - | main | Subcommand of `plugin`. Not a flag of `enable`: enable asks nothing (`decision:2026-11-20-plugin-enable-asks-nothing`), so the trust confirmation needs its own command. | `plugin.trust` | `name` |
| `remember plugin remove` | `NAME`, `--delete-data` | read-write | - | - | main | Subcommand of `plugin`. Not `disable`: it deletes the install and the trust record; `--delete-data` also deletes the plugin's data. | `plugin.remove` | `name`, `delete_data` |
| `remember plugin log` | `NAME`, `--follow`, `--since DURATION` | read | - | - | main | Subcommand of `plugin`. Not `status`: it reads the run log, not the current state. A request refuses `follow: true` ([LIBRARY-API.md](LIBRARY-API.md) § Plugin requests). | `plugin.log` | `name`, `follow`, `since` |
| `remember plugin rerun` | `NAME EVENT_ID` | read-write | - | - | main | Subcommand of `plugin`. Not a flag of `status` (a read) or `test` (runs outside the outbox) (`decision:2026-11-18-plugin-rerun-stays`). It starts the plugin's process, and the engine never forks inside a host (`decision:g-22`), so it has no request. | - | - |
| `remember plugin reindex` | `NAME`, `--full` | read-write | - | - | 36 | Subcommand of `plugin`. Not a flag of `enable`: it rebuilds an enabled plugin's index on request. | `plugin.reindex` | none |
| `remember plugin test` | `NAME\|DIR`, `--entry`, `--event`, `--query`, `--dry-run` | read-write | - | - | 38 | Subcommand of `plugin`. Not `rerun`: it runs an entry, or a folder's fixtures, in the foreground and outside the outbox. | `plugin.test` | none |
| `remember daemon` | `--plugin-dir PATH` | read-write | - | - | 39 | New noun `daemon`, approved in `decision:2026-11-18-top-level-approvals`. It runs the daemon in the foreground. | - | - |
| `remember daemon install` | `--yes` | none | - | - | 40, 41 | Subcommand of `daemon`. It also does the takeover from Fortkeeps (`decision:2026-11-18-daemon-install-absorbs-takeover`). It replies `daemon.install.result` `{changed, path, previous_owner}` (`decision:2026-11-20-daemon-install-reply`). | `daemon.install` | none |
| `remember sync peers` | none | read | - | - | 44 | New noun `sync`, approved in `decision:2026-11-18-top-level-approvals`. Not a flag of `device`: it lists the peers this brain syncs with and their sync state. | `sync.peers` | none |
| `remember sync pull` | not grilled | read-write | - | - | - | Subcommand of `sync`. Needs a transport; no plan builds it yet (plan 44, Out of scope). | `sync.pull` | none |
| `remember archive` | LOC | read-write | `POST /v1/memories/{id}/archive` | `remember_archive` | - | Top-level verb approved by Itay and confirmed by Interface (log 019 V1-06). Reserved row (X1-11 A); no plan builds it yet. | `memory.archive` | none |
| `remember unarchive` | LOC | read-write | `POST /v1/memories/{id}/unarchive` | `remember_unarchive` | - | The pair of `archive`. | `memory.unarchive` | none |

## Requests without a CLI verb

| Request type | Members | Plan | Why |
|---|---|---|---|
| `plugin.warm` | `plugin`, `wait_ms` | 36 | A host asks the daemon's plugins to start (X1-10 B); the CLI has no such command. It replies `{started[], running[], skipped[]}`. Plan 29 builds the row and answers with all three empty; plan 36 starts the plugins and gives `wait_ms` something to wait for. |

## Not in this table

- `remember daemon takeover` and `remember hook add`: replaced (`decision:2026-11-18-daemon-install-absorbs-takeover`, `decision:2026-11-18-hook-under-plugin`).
- `remember sweep`: it is `remember brain sweep` (`decision:2026-11-18-sweep-under-brain`).
- `remember bot connect` (`decision:mcp-bot-connect`): no plan names it yet. It enters this table, with an approval decision, in the plan that builds it.
- Flags that plans add to existing verbs are not rows: plan 32 added `purge LOC` and changed the forms of `delete --expired`, in those rows' Arguments.
