# 29 — Handle API: remember_open, remember_call, remember_close

**Area:** the public C library API (`include/remember.h`, `src/remember_api.c`, `src/api_table.c` new) and the CLI's RememberEnv (`src/main.c`, `src/util.c`).
**Needs:** plans 20 and 21 (both merged). No other plan (G3 A).
**Blocked on:** nothing. `decision:2026-11-11-handle-api-shape` is approved (Itay, 2026-11-21, option A as written, with `flags` and `busy_timeout_ms`, 0 meaning 2000). It holds the shape choices this plan adds: the `struct_size` field, the `busy_timeout_ms` and `flags` fields, the `remember_open` out-parameter form, `remember_free`, the codes `unknown_request_type`, `handle_busy`, `cancelled`, and one thread per handle. X1 and its gaps are answered (`decision:2026-11-12-x1-gaps-bin-keep-archived-hidden`). The Stop-and-ask items are answered in `decision:2026-11-22-plan29-stop-and-ask`.

## Goal

A host links the Remember library and calls it through a handle, not through argv. `remember_open(env, path)` returns a handle, `remember_call(handle, request_json)` returns a `remember-message` reply, and `remember_close` frees it. The engine stops reading `HOME` and `XDG_*`; the CLI fills a RememberEnv in `main` and passes it down.

## Source

- `decision:library-handle-api`: "remember_open(env, path) returns a handle, remember_call(handle, request_json) returns response_json, remember_close closes it, with an optional progress/cancel callback. … remember_run stays for CLI byte-parity tests."
- `decision:remember-env`: "data_dir, user_db_path, runtime_dir, plugins_dir, and capability flags (processes, sockets, hooks, daemon). The CLI fills it from HOME/XDG; phones fill it from the app container. No HOME lookup inside the engine."
- `decision:g2-13`: three nullable callbacks, one `callback_ctx`, called on the caller's thread; "a NULL confirm callback never counts as a confirmation."
- `decision:2026-11-12-x1-remember-call-requests` (X1-1 to X1-14, Itay 2026-11-12): the request list, the member rule, the surfaces, `bin` as an array, authors, unknown members, `yes`, export, `plugin.warm`, the reserved archive rows, conflict `keep`, the no-create flag and the busy timeout. `decision:2026-11-12-x1-gaps-bin-keep-archived-hidden` (G1 A to G3 A, Itay 2026-11-12) settles the arity of `bin`, `keep: local` and the `archived_hidden` member of the search reply. X1 amends Q9 (`decision:2026-11-11-log005-merge-rules`) for the request surface only. `decision:2026-11-07-bg-x-11-api`: one engine verb table.
- `decision:g-21`, ST-9.3: `remember_call` accepts `setting.set`, `setting.reset` and `setting.import`.
- `decision:plan20-remember-call-deferred`: those setting actions are built here.
- `decision:2026-11-07-bg-cl-03-engine-binding`: production callers use `remember_open`/`remember_call`; `remember_run` is for internal tests.
- Log 018 (stable ABI answer): "`remember_run` is internal and not in the public header."
- Log 008 JE-1.2, JE-2.1 to JE-2.9 (envelope, `request_id` copied into the reply).
- `decision:2026-11-11-handle-api-scope` (G3 A): the dispatch callback field exists and is never called here; plan 35 calls it.
- Spec: `specs/LIBRARY-API.md` (new) and `specs/API-SURFACE.md` (exists since the verb table PR; this plan adds the request columns, X1-2 A).

## Out of scope

- Calling the dispatch callback and the hook pre-flight (plan 35).
- The confirm callback's first caller (plan 33). This plan stores it.
- HTTP and MCP (no plan). The table records which surface each request is open on, but this plan builds only remember_call and the CLI.
- The engine verbs `archive` and `unarchive`. Only their request rows are reserved (X1-11 A); no plan builds them yet.
- The sync requests `sync.pull` and `sync.peers` (reserved rows only; plan 44 builds them) and `device.set` (plan 43).
- Swift wrappers (Mac plan M26).

## Standards

The standards for plans 25 and later in [INDEX](INDEX.md). Tests live in `tests/test_library_api.c`, suite `library_api`, added to `tests/gate-suites`. The public header compiles as C11 and C++17 (a test translation unit `tests/test_header_cxx.cpp` includes it).

## What must be true

Header. `include/remember.h` (new, installed by `install(FILES include/remember.h DESTINATION include)`) declares exactly:

- `typedef struct RememberHandle RememberHandle;` (opaque).
- The three callback typedefs, moved unchanged from `src/remember_env.h`: `remember_confirm_fn`, `remember_dispatch_fn`, `remember_token_fn`.
- `typedef int (*remember_progress_fn)(void *ctx, const char *phase, uint64_t done, uint64_t total);` Called just before a write transaction commits. A non-zero return cancels that write.
- `typedef struct RememberEnv { uint32_t struct_size; const char *data_dir; const char *user_db_path; const char *runtime_dir; const char *plugins_dir; uint32_t capabilities; uint32_t flags; uint32_t busy_timeout_ms; remember_confirm_fn confirm; remember_dispatch_fn dispatch; remember_token_fn token; remember_progress_fn progress; void *callback_ctx; } RememberEnv;`
- Flag bits for `flags`: `REMEMBER_FLAG_NO_CREATE 0x1u`.
- Capability bits: `REMEMBER_CAP_PROCESSES 0x1u`, `REMEMBER_CAP_SOCKETS 0x2u`, `REMEMBER_CAP_HOOKS 0x4u`, `REMEMBER_CAP_DAEMON 0x8u`.
- `int remember_open(const RememberEnv *env, const char *brain_path, RememberHandle **out, char **error_json);`
- `char *remember_call(RememberHandle *h, const char *request_json);`
- `void remember_close(RememberHandle *h);`
- `void remember_free(char *s);`

`src/remember_env.h` becomes `#include "remember.h"` plus the engine-private helpers. `remember_run` and `remember_main` stay in `src/remember_app.h` and are not in `include/remember.h`.

Open. `remember_open` returns 0 and sets `*out` on success. On failure it returns 1, sets `*out` to NULL, and sets `*error_json` to a `remember-message` failure with `type` `brain.open.result` (free with `remember_free`). `env` NULL, `struct_size` smaller than `offsetof(RememberEnv, callback_ctx) + sizeof(void *)`, `data_dir` NULL or relative, or `brain_path` NULL or relative fail with `invalid_argument`. `user_db_path` NULL means `<data_dir>/user.db`. `runtime_dir` NULL means the plan 36 default. `plugins_dir` NULL means `<data_dir>/plugins`. The handle copies every string; the caller may free its env after the call. `flags` with `REMEMBER_FLAG_NO_CREATE` makes a missing brain file fail with the error the CLI's `--no-create` gives; with the bit clear, a first write creates the brain, like the CLI (X1-13 A). `busy_timeout_ms` is the SQLite busy timeout; 0 means 2000 (X1-14 A). A call has no strict mode: the reply's `warnings` carry what `--strict` would turn into exit 4, and the host reads them.

Call. `request_json` is one `remember-message` version 1 object with `type` (a request type, `<noun>.<verb>`), optional `request_id`, and `data`. The reply is the same envelope the CLI prints with `--json` for the same command, with `type` `<request type>.result`, and `request_id` copied when the request had one (JE-2.9). The supported requests and their `data` members are the X1 list below, built from one engine table in `src/api_table.c` (new), which also feeds the CLI verb table. Every verb that has a reply type in JSON-STYLE 1.7a is in it (X1-3 A), plus `plugin.warm`.

Members (X1-1 A). A request's `data` members are the CLI's long option names with `-` turned into `_`; positionals are named (`body`, `query`); a repeatable option is an array (`tags`); a switch is a boolean. `bin` is an array of `live`, `expired` or `deleted`, with default `["live"]` (X1-5 C). `memory.list` and `memory.search` take one or more values. `memory.get`, `memory.update`, `memory.delete` and `memory.rekey` act on exactly one memory in one bin, so they take exactly one value (`tag.list` too, SA-1); an empty array or two or more values fail with `invalid_argument` (G1 A). Writes take optional `as` and `actor`; the default is human with no id (X1-6 A). `yes` exists only where the CLI has `--yes` (bulk `setting.reset` and `daemon install`, which absorbed daemon takeover in `decision:2026-11-18-daemon-install-absorbs-takeover`); `plugin.add`, `plugin.trust`, `plugin.enable` and `plugin.hook` never take it and need the confirm callback (X1-8 A). A member the engine does not know is ignored and adds a warning with code `unknown_field`; nothing is rejected for it (X1-7 B).

The list (`?` means optional):
- `memory.add`: `body`, `key?`, `tags[]?`, `ttl?`, `expires?`, `as?`, `actor?`, `hooks?`. Reply `{action, memory}`.
- `memory.get`: `id` or `key`, `bin?`. Reply `{memory}` with link stubs.
- `memory.list`: `tags[]?`, `created_by?`, `updated_by?`, `key?`, `sort?`, `since?`, `until?`, `limit?`, `cursor?`, `bin?`. Reply `{count, total, entries[]}`, with `next_cursor` and `has_more` in the envelope.
- `memory.search`: `query`, `tags[]?`, `created_by?`, `updated_by?`, `key?`, `since?`, `until?`, `limit?`, `facet_limit?`, `bin?`, `no_filters?`, `explain?`. Reply `{count, total, archived_hidden, keys, tags, entries, query, ranked_by, filters}`; search never pages. `archived_hidden` is a number and is always present. It is 0 when `bin` includes `archived`, and 0 while no archive exists (G3 A). `specs/JSON-ENVELOPE.md` gets the member in its search row.
- `memory.update`: `id` or `key`, `bin?`, `text?`, `tags[]?`, `clear_tags?`, `ttl?`, `expires?`, `clear_expires?`, `undelete?`, `if_version_vector?`, `as?`, `actor?`, `hooks?`. Reply `{memory}`. There is no restore request: restoring is this request with `undelete` or `clear_expires`.
- `memory.delete`: `id` or `key`, `bin?`, `as?`, `actor?`, `hooks?`. Reply `{action}`.
- `memory.purge`: `id` or `key`, `hooks?`. It takes no `bin` (Itay, 2026-11-23: a purge acts on a memory that is in the Trash, and any other bin is `wrong_bin`; `decision:2026-11-22-plan29-stop-and-ask`). Reply the CLI's `{action, count, entries}`.
- `memory.rekey`: `id` or `key`, `bin?`, `to_key` or `clear_key`, `as?`, `actor?`, `hooks?`. Reply `{memory}`.
- `memory.link`, `memory.unlink`: `from` or `from_key`, `to` or `to_key`, `kind?`, `deleted?`, `as?`, `actor?`, `hooks?`. Reply `{link}` or `{removed}`.
- `memory.related`: `id` or `key`, `kind?`, `outgoing?`, `incoming?`, `deleted?`. Reply `{memory, links}`.
- `memory.import`: `from_db` (and `from_json`, `from_md`, `from_csv` when the CLI has them), `origin?`, `hooks?`. Reply the import counts.
- `memory.export`: `format`, `out`, `force?`. It writes the file at `out`, never returns the document, and replies `{format, path, count}` (X1-9 A).
- `tag.list`: `bin?`. Reply `{tags[{tag, count}]}`.
- `conflict.list`, `conflict.accept`: `id`, `keep` (`local`, `incoming` or `both`; local is the version this device authored, X1-12 C). `keep: local` fails with `invalid_argument` when no version, or more than one version, came from this device. The failure lists the versions in its detail, so the caller can retry with `incoming` or `both` or pick one (G2 A). The member is `detail.versions` (SA-2). A version came from this device when this device's counter in it is higher than in at least one other version (Itay, 2026-11-23). Reply the conflict.
- `setting.list`, `setting.get`, `setting.set`, `setting.reset`, `setting.explain`, `setting.history`, `setting.import`: the long option names of `remember settings`.
- `plugin.list`, `plugin.show`, `plugin.add`, `plugin.trust`, `plugin.enable`, `plugin.disable`, `plugin.remove`, `plugin.reindex`, `plugin.rerun`, `plugin.status`, `plugin.log`, `plugin.test`, `plugin.hook`: the options of plan 34 (`plugin.hook` was `hook.add`, `decision:2026-11-18-hook-under-plugin`). `plugin.add`, `plugin.trust` and `plugin.hook` fail with exit 5 `plugin_approval_required` or `hook_approval_required` when the confirm callback is NULL (plan 33). `plugin.enable` asks nothing and takes no confirm callback; an untrusted hash fails with `plugin_untrusted` (`decision:2026-11-20-plugin-enable-asks-nothing`, S-05).
- `plugin.warm`: `plugin?`, `wait_ms?`. Reply `{started[], running[], skipped[]}`. With `wait_ms` the call returns when the plugins are ready or the time ends. Plan 36 builds the behavior; this plan builds the row.
- `device.get`, `device.new`, `brain.new_id`, `brain.list`, `brain.prune`, `repair.search_index`, `brain.sweep`: the CLI options only (`brain.list` and `brain.prune` have reply types, so X1-3 A puts them in) (`brain.sweep` was `sweep`, `decision:2026-11-18-sweep-under-brain`). `dispatch` stays a host callback, not a request; `remember dispatch` is a CLI verb only (`decision:2026-11-18-dispatch-user-facing`).
- Reserved: `memory.archive`, `memory.unarchive`, `sync.pull`, `sync.peers`. They answer `unknown_request_type` until an engine plan builds them (X1-11 A). `device.set` joins the table with the v7 schema plan, plan 43 (Q10-2 A). Plan 44 builds `sync.pull` and `sync.peers`.

Surfaces (X1-4 A, amended by `decision:2026-11-18-surfaces-catalog-plus-rekey`). The table has one column per surface. REST and MCP carry only the rows that `specs/API-SURFACE.md` gives a route and a tool: add, get, list, search, update, delete, link, unlink, related, tags, conflicts (list and accept), settings list, get and explain, archive, unarchive and rekey. Every other verb has no REST route and no MCP tool. `dispatch`, `help` and `version` are CLI-only and have no request either. `specs/API-SURFACE.md` exists before this plan (the verb table of `decision:2026-11-18-verb-table-is-api-surface`, checked by the test case `cli_verbs_match_api_surface` in suite `cli`, which ctest runs in `step_gate`; it reads the CLI's `k_commands` and `k_subcommands` tables, `decision:2026-11-20-subcommand-table`). This plan adds its request-type and member columns, and from then on keeps them equal to the table: the Arguments and Why columns stay prose that people write, and a test fails when any other column differs from `src/api_table.c`. A test fails when a CLI verb or a table row has no counterpart in the other; it extends `cli_verbs_match_api_surface`, it does not add a second list.
- Unknown `type` → `error.code` `unknown_request_type`, `type` `unknown.result`. Malformed JSON → `invalid_argument`, `type` `unknown.result`.
- `updated_by` for a write through `remember_call` is `{kind: human, id: null}` (ST-11.2) unless the request carries `as` and `actor`.
- A reply to a write that has `as` or `actor` records that author on the memory, the link and the event.
- A `progress` callback that returns non-zero makes the call return `error.code` `cancelled`, `retryable` false (R29-1; this line said true, and the approved copy wins), and roll back the write.
- Each `remember_call` opens and ends its own read or write transaction. No handle keeps a read snapshot between calls.
- One handle is used by one thread at a time. A second thread calling the same handle while a call runs gets `error.code` `handle_busy`. Two handles on one brain from two threads work (SQLite WAL, busy timeout as the CLI).

HOME. The engine reads no `HOME`, `XDG_DATA_HOME`, `XDG_RUNTIME_DIR` or `XDG_CONFIG_HOME`. `src/main.c` builds a RememberEnv through `cli_env_from_process(RememberEnv *out, char *err, size_t errlen)` in `src/cli_env.c` (new): `data_dir` is `$XDG_DATA_HOME/remember` when set and non-empty, else `$HOME/.remember` (`decision:g-01`). `default-db` and `remember.db` are read from `$HOME/.remember` (`decision:2026-11-11-default-db-home`), passed as `RememberEnv`-private CLI fields in `CliContext`. `util_resolve_db_path` and `util_resolve_user_db_path` take the env instead of calling `env_nonempty("HOME")`. `REMEMBER_DB`, `REMEMBER_STRICT`, `NO_COLOR` and `REMEMBER_HOOK_DEPTH` stay CLI reads.

The error codes `unknown_request_type`, `handle_busy` and `cancelled` are new. Their `message`, `fix` and `retryable` are copy item R29-1 in `decision:2026-11-12-copy-batch-final` (approved 2026-11-12), all exit 1. `unknown_request_type`, `retryable` false: `remember doesn't know the request type "<type>".` / `Check the request type, or update remember if the type is newer than this build.` `handle_busy`, `retryable` true: `this handle is already running another call.` / `Wait for that call to finish, or open a second handle.` `cancelled`, `retryable` false: `the call was cancelled before it finished.` / `Call again if you still want it to run.` A handle call returns the envelope, so the plain line is what a host prints. R29-1's [ASSUMPTION] is that a cancelled write commits whole or not at all.

## Stop and ask

The coder stopped and asked Itay at each of these. His answers are `decision:2026-11-22-plan29-stop-and-ask` (2026-11-22 and 2026-11-23):

1. `tag.list` takes exactly one `bin` value, like the CLI (SA-1).
2. The member is `detail.versions`; a version came from this device when its counter for this device is higher than in at least one other version (SA-2).
3. `archived` is not a `bin` value yet: it fails `invalid_argument` like any unknown value (SA-3).
4. Human `remember search` prints no line for `archived_hidden`; the line is `decision:open-2026-11-22-archived-hidden-search-line` (SA-4).
5. `daemon.install` is a request, with `yes`, a reserved row until plans 40 and 41. CLI-only verbs (`dispatch`, `help`, `version`, `daemon`, `settings export`) show `-` in the request column (SA-5).

Also answered: the plugin rows are stubs that do what their plans already say (plan 29 builds the row, plans 33 to 36 the behavior); the engine is made thread-safe, not serialized behind one lock; `memory.purge` has no `bin`.

## Review points

- A request member that is not on the list does not fail the call; it adds `unknown_field` and the call proceeds.
- `memory.get`, `memory.update`, `memory.delete`, `memory.rekey` and `tag.list` fail with `invalid_argument` for a `bin` of zero or several values (G1 A). `memory.purge` has no `bin`.
- `keep: local` never picks a version by guessing; it fails unless exactly one version is local (G2 A).
- `archived_hidden` is in every search reply, as a number (G3 A).
- `git grep -n 'getenv("HOME")\|XDG_' src/` lists only `src/cli_env.c`.
- `remember_run` is absent from `include/remember.h`.
- The reply of `remember_call` for `setting.get` is byte-identical to `remember --json settings get` for the same key (a parity test).
- No fork, no thread creation in `src/remember_api.c`.

## Definition of Done

Each box names its test. Suite `library_api` is `tests/test_library_api.c`; the table and spec checks are in suite `cli` (`tests/test_cli.c`); the classifier tests are in suite `store` (`tests/test_store_sync.c`).

- [x] `open_null_env_fails_invalid_argument`.
- [x] `open_relative_data_dir_fails`.
- [x] `open_copies_env_strings` (the test overwrites its env strings before the first call).
- [x] `open_defaults_user_db_and_plugins_dir`.
- [x] `call_setting_set_writes_human_updated_by`.
- [x] `call_setting_get_matches_cli_bytes`.
- [x] `call_copies_request_id`.
- [x] `call_unknown_type_is_unknown_request_type`.
- [x] `call_unknown_member_warns_unknown_field_and_proceeds`.
- [x] `members_are_cli_long_names_with_underscores` (48 requests, one or more per verb: the reply is the CLI's `--json` bytes, ids, times and cursors masked).
- [x] `bin_array_spans_live_and_expired_in_one_search`.
- [x] `list_takes_several_bins_and_search_takes_several_bins` (and `list_over_several_bins_pages_with_a_cursor`).
- [x] `get_update_delete_rekey_with_zero_or_two_bins_fail_invalid_argument`, which also covers `tag.list` (SA-1). `memory.purge` has no `bin` (Itay, 2026-11-23): `purge_has_no_bin_member`.
- [x] `search_reply_has_archived_hidden_zero_when_there_is_no_archive`.
- [x] `write_with_as_and_actor_records_author` and `write_without_them_is_human_no_id`.
- [x] `yes_member_only_on_requests_whose_cli_has_yes`.
- [x] `plugin_add_trust_plugin_hook_null_confirm_exit_5` (a stub: the rows exist, plans 33 and 34 give them their behavior).
- [x] `plugin_enable_null_confirm_does_not_ask`. The trust check is plan 33's, so "a trusted plugin" is an installed one here.
- [x] `memory_export_writes_file_and_replies_format_path_count`.
- [x] `plugin_warm_takes_plugin_and_wait_ms_replies_three_lists` (a stub: plan 36 starts the plugins).
- [x] `archive_unarchive_sync_rows_answer_unknown_request_type`.
- [x] `conflict_accept_keep_local_incoming_both` (and the authorship pair `conflict_accept_local_is_the_version_this_device_wrote_not_the_stored_label`, `conflict_accept_incoming_is_the_version_this_device_did_not_write`).
- [x] `keep_local_with_no_local_version_fails_invalid_argument_and_lists_versions`.
- [x] `keep_local_with_two_local_versions_fails_invalid_argument_and_lists_versions`: a conflict of today's schema holds two versions and at most one is local, so the test builds three versions by hand (the failure's detail, `cmd_conflict_report_unclear`) and `store_versions_from_device_marks_the_ones_this_device_wrote_more_in` proves the classifier on three.
- [x] `open_no_create_flag_missing_brain_fails_like_cli_and_default_creates`.
- [x] `busy_timeout_ms_zero_means_2000`.
- [x] `call_has_no_strict_mode_warnings_stay_in_reply`.
- [x] `api_table_matches_cli_verbs_and_specs_api_surface`, which extends `cli_verbs_match_api_surface` (suite `cli`).
- [x] Every purge, setting-write and plugin-write row has no REST or MCP surface in the table: `purge_setting_write_and_plugin_write_rows_have_no_rest_or_mcp_surface`.
- [x] `call_malformed_json_is_invalid_argument`.
- [x] `call_progress_cancel_rolls_back` (and `call_progress_cancel_rolls_back_a_settings_write_in_user_db`).
- [x] `call_same_handle_two_threads_handle_busy`.
- [x] `two_handles_two_threads_both_succeed` (and `two_handles_keep_their_own_state_across_interleaved_calls`).
- [x] `null_confirm_is_never_yes`.
- [x] `dispatch_never_called`.
- [x] `engine_reads_no_home`.
- [x] `cli_env_xdg_data_home` and `cli_env_home_default`.
- [x] `header_compiles_cxx` (ctest `header_compiles_cxx`, `tests/test_header_cxx.sh`).
- [x] `specs/LIBRARY-API.md` is written and `specs/API-SURFACE.md` has the request-type and member columns; `decision:library-handle-api`, `decision:remember-env`, `decision:g2-13` (storage half), `decision:g-21`, `decision:plan20-remember-call-deferred` are `state:implemented`, and so are `decision:2026-11-11-handle-api-shape`, `decision:2026-11-12-x1-gaps-bin-keep-archived-hidden` and `decision:2026-11-22-plan29-stop-and-ask`. `decision:2026-11-12-x1-remember-call-requests` stays accepted: its plugin, archive, sync and daemon rows are reserved.
- [x] The gate passes on the committed tree (see the notes below for the runs).

## Implementation Notes

**Built.** `include/remember.h` (public); `src/remember_api.c`, `src/api_table.c`, `src/cli_env.c`, `src/remember_env.c` (new); `remember_run` split so `app_run_parsed` runs a hand-built `CliArgs`; `AppCall` and `EngineEnv` thread-local in `appio.c`; per-thread diag buffers; `SQLITE_THREADSAFE=2`; `ListQuery.bin_mask`; `StoreOpenOpts.commit_check`; `STORE_KEEP_AUTHORED`; `search` replies `archived_hidden`; `util_resolve_*` take the env. `docs/engineering-notes.md` has a section "Handle API (plan 29)".

**Plan corrections** (a decision won, or the code showed the plan wrong; each is in `decision:2026-11-22-plan29-stop-and-ask` or the spec):
1. `cancelled` is `retryable` false: R29-1, the approved copy, says so; the plan's Call section said true.
2. `memory.purge` takes `id` or `key` and `hooks`, not `bin` (Itay, 2026-11-23). The CLI's purge dropped its bin flags in plan 32, and the reply is the CLI's `{action, count, entries}`, not `{count}`. Itay's note says only the Trash can be purged; today's CLI also purges an expired memory (`decision:purge-command`). That is not changed here: it is one line for Itay (final report).
3. `brain.list` and `brain.prune` are requests: they have reply types, so X1-3 A puts them in the table. `settings export` has none (its reply is a document).
4. Two decisions about the same line were grilled: the plugin rows are stubs (not "the options of plan 34"), and the request list's `origin`, `no_filters` and `explain` members do not exist, because the CLI has no such options: they are `unknown_field` until a plan adds them (the rule is "the CLI's long option names").
5. "Generates it from the table": the Arguments and Why columns are prose, so the spec is kept equal to the table by a test (columns, rows, verbs on main), not generated.
6. "WAL" in the thread rule: the store uses the default journal, not WAL (engineering notes); the busy timeout settles two writers.
7. `busy_timeout_ms` bounds the brain open and its brains.json lock, like `--busy-timeout`. A settings write to `user.db` keeps its own 5000 ms, as in the CLI.

**Choices the plan left open, and where Itay answered** (`decision:2026-11-22-plan29-stop-and-ask`): SA-1 to SA-5, the stubs, the thread rule (thread-safe engine, not one lock), purge without a bin, and the local version (higher counter). Mine, flagged in the final report: an env path that is relative, and a `flags`, `capabilities` or `busy_timeout_ms` this build does not know, fail `invalid_argument` at open; `memory.import`'s `origin` and the like are unknown members; the keep-by-authorship mapping runs inside the write transaction.

**What is draft copy.** Every `invalid_argument` line of open, call, member and `keep: local`, the `unknown_field` request warning, and the stubs' C-15 reuse are `decision:open-2026-11-22-plan29-call-copy` (owner Story Weaver). The `archived_hidden` search line is `decision:open-2026-11-22-archived-hidden-search-line`. R29-1 is approved and printed word for word.

**Claims, run.** Each command below was run on the committed tree it names; the gate lines are in `.claude/REVIEW_REQUEST`.
- `git grep -n 'getenv("HOME")\|XDG_' src/` lists only `src/cli_env.c` (plus comments): `scripts/check-api-boundaries.sh`, ctest `api_boundaries`, which also fails on 13 injected violations (`tests/test_api_boundaries.sh`).
- `remember_run` is not in the header, `remember_api.c` creates no thread and forks nothing: the same script.
- TSan: `remember_tests --only library_api` built with `-fsanitize=thread`: 56 tests, 0 warnings, including the three two-thread tests.
- A mutation run of 28 one-clause changes (copy of the tree, rebuild after each, `--only library_api` or `store`): 25 killed, each by the tests named below, 3 equivalent. Killed: `struct_size` not checked (`open_small_struct_size_fails`), relative `data_dir` allowed (`open_relative_data_dir_fails`), unknown flag bits allowed (`open_unknown_flag_capability_or_long_timeout_fails`), timeout 0 as 5000 (`busy_timeout_ms_zero_means_2000`), `request_id` not copied (`call_copies_request_id`), single-bin arity dropped (`get_update_delete_rekey_with_zero_or_two_bins_fail_invalid_argument`), a wrong live-or-deleted clause (`list_takes_several_bins_and_search_takes_several_bins`), the busy flag unchecked (`call_same_handle_two_threads_handle_busy`), the commit hook never vetoing and `cancelled` made retryable (`call_progress_cancel_rolls_back`), `>=` for `>` in the classifier (`store_versions_from_device_marks_the_ones_this_device_wrote_more_in`), NULL confirm as yes (`null_confirm_is_never_yes`), exit 1 for exit 5 (`plugin_add_trust_plugin_hook_null_confirm_exit_5`), unknown members not warned (four tests), `archived_hidden` dropped (`search_reply_has_archived_hidden_zero_when_there_is_no_archive`), `no_create` not passed (`open_no_create_flag_missing_brain_fails_like_cli_and_default_creates`), the processes capability inverted (`capability_processes_decides_whether_a_matching_write_makes_an_outbox_row`), `version` not checked (`call_malformed_json_is_invalid_argument`), the diag buffers shared across threads (`two_handles_keep_their_own_state_across_interleaved_calls`), HOME read for the event's brain path (`handle_events_show_the_absolute_brain_path_and_never_a_home_tilde`), keep by authorship ignoring the counters (two tests), strict from the env (`call_has_no_strict_mode_warnings_stay_in_reply`), the env strings not copied (many tests), the list cursor losing its mask (three tests), the stream pair shared across threads (a crash). Equivalent, kept: `g_env` shared across threads (after the commit gate nothing reads the env but the `user.db` rules read, which answers the same), `g_call` shared (the reply type is read before the run; the progress callback reaches the commit hook through its own context), `g_warning_count` shared (only `--strict`, which a call never sets, reads it). Their `_Thread_local` is still right and TSan is clean; a test that proves them needs a hook at the start of a call, which the API does not have. A first run of the mutants was thrown away: a restored file kept an old mtime, so the next build kept a mutant's object.
- The table and spec checks have their own mutation cases in suite `cli` (`cli_verbs_columns_must_match_the_table`, `cli_verbs_request_section_must_match_the_table`, `cli_verbs_table_row_must_dispatch_to_its_own_verb`): each cell of a row, a missing row either way, a malformed request row, a missing section.
- `remember_tests` calls the CLI and the library on twin brains for 48 requests; `members_are_cli_long_names_with_underscores` is the proof of "the same result as the CLI with `--json`".

**Surfaced, not fixed.**
- Plan 33 (a parallel worktree) adds `plugin_approval_required` and `hook_approval_required` to `diag.h` and `diag.c` too: expect a textual merge conflict in those two catalogs; keep one copy of each name. The stubs print C-15 for all three requests, and "Nothing was installed." is false for `plugin.trust` and `plugin.hook` (copy item F of `decision:open-2026-11-22-plan29-call-copy`).
- An import joins the version vectors of the two snapshots it stores, so the stored incoming snapshot never has a higher counter for this device than the local one. The keep-by-authorship mapping for "the incoming snapshot is the local one" is therefore reachable only from a hand-edited conflict row; `conflict_accept_local_is_the_version_this_device_wrote_not_the_stored_label` forges one.
- `capabilities` other than `PROCESSES` and the `dispatch`, `token` callbacks are stored and read by nothing yet (plans 35 to 41).
- `util_read_stdin` still reads the process's stdin: a request can never reach it (a body of `-` goes after `--`, `text` goes as `--text=VALUE`), and `tests/test_library_api.c` has the request with body `-` in the parity table.
- A cancel asks about the commit of the call's own write. The open's writes (the brain file and its sidecar, the `brains.json` row, the expiry clear) are not asked, so a cancelled first write still leaves an empty brain behind.

**Gate runs.** `scripts/lint-all.sh` (llvm@22): LINT OK on 3fd7310. `./scripts/ci-linux.sh --ubuntu=24.04`: OK on 3fd7310 (clang-tidy 18, IWYU, scan-build, cppcheck 2.13, gcc -fanalyzer, ctest 9 of 9, LeakSanitizer). The Linux runs before it found real things macOS cannot: format 18 and cppcheck 2.13 findings, IWYU include moves (`remember.h` in `appio.h`, `sync_credential.h`, `cli_env.c`), and clang-tidy 18 analyzer paths in the test fixture (asserts do not stop a test, so the fixture now zero-initialises and returns early). Mac ctest and coverage on the head are in `.claude/REVIEW_REQUEST`.

## Review Notes

Second opinion (Opus, 2026-11-23), on the coder's 03712fd. Every finding below has a test in `tests/test_library_api.c` (or the `api_boundaries` fixture) that was red before its fix.

Auto-fixes:
1. Critical, re-entrancy. A host callback (`progress`, `confirm`, `dispatch`, `token`) runs on the calling thread. A `remember_call` from it, on another handle, reset the thread-local streams, JSON buffers, call and env under the outer call: the outer reply came back `"data":}` and its data went to the host's stdout. `remember_open` and `remember_call` now save the engine's per-call state (`engine_save`: `app_state_save`, `diag_state_save`, the processes flag) and put it back after (`engine_restore`). `run_row` no longer saves the processes flag itself. Tests: `a_call_from_a_progress_callback_on_another_handle_leaves_both_replies_whole`, `a_call_from_a_progress_callback_on_its_own_handle_is_handle_busy_and_the_outer_call_ends` (the outer call keeps its `unknown_field` warning), `an_open_from_a_progress_callback_leaves_the_outer_reply_whole`.
2. Critical, a process global. `g_import_origin` (`src/store_sqlite.c`) was a plain `static`: two handles importing on two threads could tag each other's conflicts. Now `_Thread_local`. `scripts/check-api-boundaries.sh` rule 4 fails on any mutable `static` (file or function scope) in `src/` that is not `_Thread_local`, test-only `REMEMBER_TEST_*` blocks and `src/test_*.c` aside; it flagged only this line on 03712fd. The fixture injects eight violations (an int, a pointer to const, a `char **` set to NULL, a function-scope static, one under `#ifdef REMEMBER_PROCESSES`, one in the `#else` of a test block, two whose names start with `const`) and four that must pass (`_Thread_local`, a `const char *const` table, a test block, a static function).
3. `check_env` read `user_db_path`, `runtime_dir` and `plugins_dir` before it checked `struct_size`, so an older host's short struct was read past its end: `open_reads_nothing_past_a_short_struct_size` puts an 8-byte env against a `PROT_NONE` page (it crashed).
4. `remember_open(..., NULL)` crashed on a failure: `open_takes_a_null_error_json`. NULL is now allowed (header and spec).
5. Keep-local on an unclear conflict wrote a hand-edited `updated_by` or `version_vector` raw into the failure detail (member injection). The versions are checked canonical first and fail `internal`, as the entry writer does (`decision:plan18c-validate-peer-fields`): `keep_local_unclear_failure_never_writes_a_hand_edited_updated_by_raw`, `..._version_vector_raw`. The unit fixture's vector key `d` became a real device id.
6. The duplicate-member check was O(n²) (50000 members, 11.6 s). `name_twice` sorts a copy and compares neighbours: `a_request_with_many_members_is_checked_in_n_log_n` (100000 members under 10 s).
7. Docs: the header and `specs/LIBRARY-API.md` say `out` is required, `error_json` may be NULL, nothing past `struct_size` is read, nested calls (another handle works, the same one is `handle_busy`), and never close a handle mid-call. The spec's "`REMEMBER_HOOK_DEPTH` stays a CLI read" was false: the hook-loop guard reads six `REMEMBER_*` variables on handle writes too, now listed. Engineering notes: the new gate rule, and new per-call state joins `AppSaved` or `DiagSaved`.

Dropped after a run: a settings import with two scopes cannot cancel half-way (the CLI refuses two scopes; `memory.import` writes brain settings only; every swept call commits once).

Mutants (one clause each, build checked, `--only library_api`):
- `remember_call` restore dropped: killed by `a_call_from_a_progress_callback_on_another_handle_leaves_both_replies_whole` and `capability_processes_decides_whether_a_matching_write_makes_an_outbox_row`.
- `remember_open` restore dropped: killed by `an_open_from_a_progress_callback_leaves_the_outer_reply_whole`.
- the processes flag not restored: killed by `capability_processes_decides_whether_a_matching_write_makes_an_outbox_row`.
- `diag_state_restore` dropped: killed by `..._on_its_own_handle_is_handle_busy_and_the_outer_call_ends` (the outer warning is lost).
- `app_state_restore` dropped: killed by `..._on_another_handle_leaves_both_replies_whole`.
- the actor check dropped: killed by `keep_local_unclear_failure_never_writes_a_hand_edited_updated_by_raw`.
- the vector check dropped: survived a first test whose vector did not parse (it failed earlier, for another reason); the test now edits a vector that parses (a space after each colon) and kills it.
- `name_twice` from index 2, never set, and `n < 3`: each killed by `call_member_types_are_checked_and_null_is_absent`.
- Rule 4 of the boundary check (`tests/test_api_boundaries.sh`): no `_Thread_local` skip, no const-tail skip, no function skip and no test-block skip each fail on this tree; `#else` kept as a test block and "file scope only" each let a fixture case through. "`const` anywhere in the text" survived the first fixture; two cases with a name that starts with `const` (`constant_n`, `*constp`) now kill it and its pointer twin.

Grills (sent to Itay through the orchestrator, `plan-29-review-grills.md`): G1 relative file paths in request members are refused (`decision:2026-12-25-plan29-relative-path-members`; copy `decision:2026-12-24-plan29-relative-path-member-copy`: `"<member>" must be an absolute path.` / `Send the full path, starting with /.`). Members: `memory.export` `out`, `memory.import` `from_json`/`from_md`/`from_csv`/`from_db`, `setting.import` `file`, `plugin.add` `dir`. G2 carried from the coder, expired memories are purgeable though the answer says only the Trash.

(S) Simplicity:
1. Done: `run_row`'s own save and restore of the processes flag went (about 5 lines); `api_call_rc` restores it with the rest.
2. Done: `named_before` (a nested loop per member) became `name_twice`, one sort per request.
3. Declined: `call_stub`'s `strcmp` chain as a table saves about 3 lines, and plans 33 to 36 replace the stubs.
4. Declined: one `EngineSaved` struct instead of `AppSaved` and `DiagSaved` would export appio's and diag's statics to `remember_api.c`.

(A) Adversarial: struct_size order (fixed), NULL out-params (fixed for `error_json`; `out` documented required), nested and same-handle calls from each callback (fixed), close during a call (documented: undefined, like `fclose` on a stream in use), HOME and process globals (rule 4; the hook-loop variables documented), cwd (G1), 100000 members (fixed), hand-edited conflict rows (fixed), cancel at commit (each swept request commits once). TSan as the coder ran it was not rerun; the new tests are single-threaded.

Grades:
- Coder (Sonnet): 7/10. Strengths: a large, clean surface built to the decisions; byte parity with the CLI over 48 requests; a real boundary gate with its own fixture; 28 mutants with named kills; honest "surfaced, not fixed" list. Misses: the callback re-entrancy hole (two Criticals came from "per-call state is thread-local" being proved for threads only, not for one thread re-entered); one process global left after claiming all were thread-local; the struct_size read order; a pairwise check on hostile input.
- Previous reviewer (coder's in-session deep review): 6/10. It ran TSan and the parity table but never called the API from its own callbacks, never put the env at a page edge, and took "every piece of per-call state is `_Thread_local`" from the notes without a grep for `static`.

Pointers (folded into `standard:coding`, old body at `history:standard:coding:2026-11-23-29review`):
- PROBES 4: a callback handed to a host can call back in; call each entry point from each callback, on the same object and another.
- PROBES 1: NULL for every pointer the header lets be NULL.
- TRUST BOUNDARIES 4: a size field that bounds a struct is checked before any field past the smallest size; guard-page test. Thousands of distinct elements, not only one repeated.
- Covered, dropped: the raw-writer injection (TRUST BOUNDARIES 2), the global (now a gate rule).
