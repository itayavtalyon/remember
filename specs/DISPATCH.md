# Dispatcher

Status: what happens after a write commits when an enabled once-action matched. The code is `src/dispatch.c`, `src/preflight.c`, `src/run_env.c`, and the outbox reads in `src/store_sqlite.c`. The recipient state machine is [OUTBOX-DELIVERY.md](OUTBOX-DELIVERY.md). The event stored on the row is [EVENTS.md](EVENTS.md). Trust is [PLUGIN-TRUST.md](PLUGIN-TRUST.md). `plugin rerun` is also a row of [PLUGIN-CLI.md](PLUGIN-CLI.md).

Decisions are `decision:…` entries. `decision:2026-11-18-dispatch-user-facing` makes `remember dispatch` a top-level verb with no REST route, no MCP tool and no remember_call request. `decision:2026-11-18-plugin-rerun-stays` keeps `plugin rerun` a subcommand. `decision:g-22` is why the engine never forks inside a host. `decision:g-27` is the four lanes and the local-before-sync order. `decision:g2-06` is the 100-hop halt. `decision:g2-07` is the one allow-list table. `decision:2026-11-12-hook-delivery-retry` is the backoff and the 7-day drop. `decision:2026-11-12-e1-preflight-hook-failures-fail-at-once` is the pre-flight failure. `decision:hooks-never-wait` is why a run does not change the write's exit code.

## After the commit

`decision:g-22`, `decision:hooks-never-wait`, H-4.4, H-6.

After a command that opened the brain has committed, including after the sweep that follows it, each pending once-action is pre-flighted. A command that failed does the same when an event waits, because the sweep after it may have queued one. A missing `command[0]` or a `command[0]` that is not executable warns `plugin_preflight_failed` (C-20) and sets that recipient `failed` with no `next_retry_at`. A trust check that is not OK warns `plugin_untrusted` (C-17) and sets `disabled_reason` `untrusted` in `<brain>.d/plugins/<name>/index.json`. The word in C-20 is `hook` when the trust record's kind is `hook`, and `plugin` otherwise. A persistent action is left pending (plan 36). The write's exit code does not change, except that any warning exits 4 under `--strict`.

The pre-flight changes recipients only under `<brain>.d/outbox.lock`. When a dispatcher holds it, the command prints the warning and leaves the row to that dispatcher.

Then:

- A host `RememberEnv.dispatch` is called once with the brain path. The process does not fork.
- A NULL callback in a host leaves the rows for the next CLI command or `remember brain sweep`.
- The CLI double-forks `remember dispatch` (`setsid`, stdio to `/dev/null`) when a recipient is still `pending`. If that start fails, the command warns `plugin_dispatch_failed` (C-21). It starts this same binary, found by the OS's own answer (`/proc/self/exe`, `_NSGetExecutablePath`); when the OS gives none, `argv[0]` is used only if it holds a `/`, so a bare `remember` never runs `./remember` from the current folder, and that case is a failed start. The `fix` is `Run 'remember dispatch' to deliver the queued events.` (P35-02, Itay 2026-11-30).

`remember dispatch` itself drains in the foreground. It does not start a second dispatcher for the rows it already drained.

The dispatcher and `plugin rerun` run the same pre-flight again right before each start, so a file changed after the write (a retry, a rerun) never runs (H-11.11: a plugin runs only while its trust record matches, `plugin.<name>.enabled` is true, and `index.json` has no `disabled_reason`). An `index.json` that is there and cannot be read counts as off. A `disabled_reason` of `untrusted` does not count when the trust check has just passed: it is set to null and the plugin runs, because the user allowed an upgrade since, gave the trust in another brain, or ran a command with another `PATH`. The trust record is that of the installed name: a `plugin.json` that names another plugin is `plugin_untrusted`. The hash covers the `plugin.json` bytes that the argv was parsed from. A plugin that this data dir does not know (no `plugin.json` and no trust record) is not a refusal: the command runs with another data dir than the one that queued the event, so the recipient stays `pending` and no dispatcher is started for it. The row is dropped when it is 7 days old, as for a plugin that was removed. An `enabled` setting that cannot be read leaves the recipient `pending` too. A refused start is `failed` at once, with the same C-17 or C-20 warning and a `failed` line in the hooks log. A plugin that is off is `failed` with a hooks-log line and no warning, because the detached dispatcher has no terminal. A refused `plugin rerun` then exits 1 with C-22, and its halt row stays. The process runs the checked path: a relative `command[0]` is relative to the plugin folder (R2.8), never to the dispatcher's working directory. An action without `working_directory` runs in the plugin folder, where the trust check looks up its other relative arguments (specs/PLUGIN-TRUST.md). `plugin rerun` takes `<brain>.d/outbox.lock` for the whole run.

## The drain

`decision:g-27`, `decision:2026-11-12-hook-delivery-retry`, H-4.5 to H-4.10.

`remember dispatch` takes the advisory lock `<brain>.d/outbox.lock`. A second dispatcher that finds the lock held leaves the rows to the holder. A lock file that cannot be opened fails the drain. An outbox row whose recipients or payload cannot be read fails the drain. The dispatcher loads the plugins folder again for each pass over the outbox, so a plugin that was installed after it started runs. Rows are read in `rowid` order and run local, then sync, then import. One entry runs its events one at a time. `outbox_lane_allows` lets at most 4 entries run at once. For now the dispatcher starts one process and waits for it, so runs go one at a time; four at once is a follow-up. Each result goes through `outbox_step`. A `pending` recipient whose `next_retry_at` is in the future is not started. `backoff_s` and `next_retry_at` are stored on the recipient object. The outbox table gains no column. A recipient is saved before its run starts and after it ends. The result of a run that ended is saved again each second, 6 times in all, while another program holds the brain. When a save fails, the drain ends with an error and starts nothing more, because a row that still says `pending` would run again at once. The wait before a retry counts from the end of the run.

When runnable recipients are finished and one is still waiting for `next_retry_at`, the dispatcher takes `<brain>.d/outbox.sleep.lock`, drops the outbox lock and sleeps until that instant, then takes the outbox lock and continues. It looks at the outbox at least every 15 seconds of that sleep, so a newer row with an earlier retry does not wait for an older one. One dispatcher sleeps for a brain: a second one that finds the sleep lock held leaves its rows to it and ends. A brain that was deleted or replaced during the sleep ends the dispatcher, and the command sweeps nothing after it. It exits when nothing is `pending`. A recipient whose run could not start stays `pending`, and `remember dispatch` then exits 1 `internal_error`. A new write's own dispatcher can take the lock during that sleep and drain the new rows. A row is deleted when every recipient is `done`. A `failed` or `halted` recipient stays until the row is 7 days old, then the row is deleted and the log result is `dropped_stale`.

At the start of a drain, `<brain>.d/out/*.log` files older than 7 days are deleted.

## The once-run

H-4.9, H-4.10, H-5.2, R3.6, R3.9, R3.10.

The process is the action's `command`, with one message on stdin: the envelope of type `event` with a new `request_id`, then a newline (PLUGIN-PROTOCOL R1.3, R1.4, R3.1). Its `data` is the stored payload plus `plugin`, `entry`, `data_dir` and `settings`. `data_dir` is `<brain>.d/plugins/<name>/data/`, created if needed. `settings` is the effective `plugin.<name>.*` keys and any `permissions.needs` entry that is a setting, sorted by key, with `value_ms` or `value_bytes` when the type is a duration or a size. stdout is discarded. stderr goes to `<brain>.d/out/<run_id>.log`, and the file stops growing at 1 MiB while the process continues. `run.timeout` starts when the process starts. At the timeout SIGTERM goes to the process group, and SIGKILL 5 seconds later. The process gets stdin, stdout and stderr, and no other descriptor of the dispatcher.

`REMEMBER_DB` and `data_dir` are absolute paths, whatever the command was given, because the process runs in another folder.

The environment is `REMEMBER_HOOK_NAME` (`plugin/<name>/<entry>`), `REMEMBER_HOOK_RUN_ID`, `REMEMBER_HOOK_DEPTH`, `REMEMBER_HOOK_CHAIN`, `REMEMBER_CAUSE_HOOK`, `REMEMBER_CAUSE_RUN_ID`, `REMEMBER_CAUSE_EVENT_ID`, `REMEMBER_EVENT`, `REMEMBER_EVENT_ID`, `REMEMBER_ID`, `REMEMBER_KEY` and `REMEMBER_DB`, plus `PATH` when the process has one. `HOME`, `XDG_DATA_HOME` and `REMEMBER_USER_DB` lead a `remember` command of the process to the data dir and the `user.db` of the command that started the run, as absolute paths: that command then finds the same plugins and settings, so its write emits events to every match, the writer included. `HOME` is left out when the command has none, and `XDG_DATA_HOME` when the data dir is `$HOME/.remember`. No other variable of the command is passed. argv and those variables carry ids, names, numbers and paths only. Body and tag text stay in the event on stdin.

A write made by that process is a normal write. Its actor is `{kind: tool, id: REMEMBER_HOOK_NAME}` when the name is a valid actor id, and `{kind: tool, id: null}` when it is missing or not. `--as` and `--actor` are rejected (`invalid_argument`), which plan 21 already prints.

## The allow list

`decision:g-23`, `decision:g2-07`, H-5.5. One table, `k_allowed_in_run` in `src/cli.c`. A command with no `true` entry is not allowed. When `REMEMBER_HOOK_DEPTH` is 1 or more:

- Allowed: `help`, `version`, `add`, `update` (including restore, `--undelete`), `delete` of one locator, `link`, `unlink`, `rekey`, and the reads `get`, `list`, `search`, `tags`, `related`, `export`, `conflicts`, `device` (not `device new`), `settings`, and `brain list`. `help` and `version` were added 2026-11-30 (Itay, PR #93).
- `delete --expired` is not allowed. `settings set`, `reset` and `import` still fail with `setting_from_hook` inside the command.
- Everything else, including every `plugin` subcommand, `purge`, `import`, `brain sweep`, `repair` and `conflict accept`, fails with exit 1 `plugin_run_forbidden` and the C-01 sentence.

## The halt and rerun

`decision:g2-06`, `decision:s-15`, H-5.6, H-5.7, C-22, C-30, C-31.

When `cause.chain` has 100 entries the recipient is `halted`, the plugin stays enabled, and `<brain>.d/loop-halted.json` gains `{name, event_id}`. Later commands that open that brain print the locked `plugin_loop_halted` line. `plugin list` and `plugin status` already printed it; they still do, once. `plugin status --ack` removes the row. So does a rerun of that name, and deleting the outbox row as `dropped_stale`.

`remember plugin rerun NAME EVENT_ID` runs the first `failed` or `halted` recipient of that event in the foreground, with depth 1 and an empty chain, and waits (Itay, 2026-11-30: the first match, when several exist). A timeout warns `plugin_action_timeout`. The `fix` is `Raise the action timeout in plugin.json, then run 'remember plugin rerun' again.` (P35-03). A non-zero exit warns `plugin_action_failed` (C-31). No other command prints those two. Nothing to rerun exits 1 `plugin_not_rerunnable` (C-22). A rerun that fails or times out leaves the recipient `failed`, ready for another rerun; the dispatcher does not retry it. A result that cannot be saved exits 1 `internal_error`. The command exits 0 when it ran the recipient and saved the result. `--strict` makes a warning exit 4.

## Not here

Persistent processes (plan 36). Search filters (plan 37). `plugin test` (plan 38). The daemon (plans 39 to 42). A signal that wakes a sleeping dispatcher before `next_retry_at` (the next command's dispatcher takes the lock instead). Stripping a plugin action's memory down to `permissions.needs` (R3.7); stdin carries the stored payload.
