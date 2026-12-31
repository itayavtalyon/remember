# Plugin commands

Status: the `plugin` commands that install, list, trust, enable and remove plugins and hooks, and `plugin rerun`. The code is `src/cmd_plugin.c` and, for rerun, `src/dispatch.c`. Dispatch itself is [DISPATCH.md](DISPATCH.md). Persistent processes, `plugin reindex` and `plugin test` are later plans.

Decisions are `decision:…` entries. Sentences are the approved copy in `implementation-plans/COPY-PENDING.md` (C-19, C-23, C-35, C-36, C-37) and the locked `plugin_loop_halted` line (log 010 (archived in Remember: `archive:design-log-010-plugins-and-hooks`) H-5.6). `decision:2026-11-18-top-level-approvals` approves the noun. `decision:2026-11-18-hook-under-plugin` makes `plugin hook` the hook command. `decision:2026-11-18-plugin-reads-stay` and `decision:2026-11-18-plugin-enable-stays` keep list, show, status, enable and disable. `decision:2026-11-20-plugin-enable-asks-nothing` is why trust is its own command. None of these commands has a REST route or an MCP tool (`decision:2026-11-18-surfaces-catalog-plus-rekey`).

Items marked **OPEN** have no approved sentence, or the remember decision that would word them was not available. They are listed in [Open](#open).

## Search path

`decision:s-14`, log 010 H-10.1. `plugin_search_dirs` returns the daemon plugin directory when it is set (plan 40; empty here), then the plugins directory. The plugins directory is `RememberEnv.plugins_dir` when that is set, and `<data dir>/plugins` when it is NULL or empty (`plugin_resolve_plugins_dir`). Trust stays in `<data dir>/trust.json`. A brain's `<brain>.d/plugins/<name>/` does not move.

## Install and hook

`decision:s-01`, `decision:s-05`, `decision:g2-11`, log 010 H-10, H-9.4, H-16.2. R2.15 and R2.19.

- `plugin add DIR` reads `DIR/plugin.json`, warns `unknown_field` with the C-35 file line (the fix is E3B-1 entry 26), and refuses a manifest that does not parse (`plugin_manifest_invalid`, including a hyphen name, C-36). A true confirm (plan 33) then copies the folder to `<plugins dir>/<name>/`, records the new hash, and writes `plugin.<name>.enabled` true on the user layer. An installed name is the update: confirm (only the needs the old record lacks), copy, new hash. `shutdown` reason `upgrade` is plan 36; nothing is signaled here. A denied confirm leaves the previous folder in place.
- `plugin add --dev DIR` does not copy. The trust record's `path` is that folder and `dev` is true. The host confirm callback is used when `RememberEnv.confirm` is set. A terminal is required only when that callback is NULL: then, with no terminal, the command exits 5 with C-15 and records nothing. Searches that a dev plugin shapes are plan 37; list and status show `dev`.
- `plugin hook NAME` writes one once-action named `run`. `NAME` is stored with each `-` replaced by `_`, and that result must be one settings segment (`^[a-z][a-z0-9_]{0,39}$`). The action holds the command, the events, the filter, `timeout` (default `60s`, range `1s`–`1h`) and `working_directory` (default `~`, expanded to `$HOME` before the file is written; a relative `--cwd` is a usage error). `--command` takes the following arguments until the next `plugin hook` flag. `--` passes arguments that start with `-`. `--origin` defaults to `local`. `--not-caused-by` is a plugin name or `plugin/<name>/<entry>`. After a true confirm the command writes `plugin.<name>.enabled` true on the user layer. `--disabled` writes no enabled row. The reply type is `plugin.hook.result` (`decision:2026-11-18-hook-under-plugin`). A `NAME` that is already installed, as a plugin or a hook, is refused with exit 1 and nothing is touched; the user runs `plugin remove NAME` first (P34-17; `decision:open-2026-12-20-pr92-hook-replaces-plugin`, A). When `plugins/NAME` exists but is not a plugin folder (a stray file, a dangling symlink), the refusal names that entry instead: `"plugins/<name>" is there, but it isn't a plugin folder.` with the fix `Move or delete "plugins/<name>", then try again.` (P34-21; `decision:2026-12-24-pr92-stray-entry-wording`).
- `REMEMBER_PROCESSES=0` (`events_processes` false): `plugin hook` and `plugin add` of a folder, `--dev` included, return the error `plugin_unsupported` (C-23). Message: `this build of remember can't start programs, so it can't run "<command>".` Fix: `Use a build of remember that can start programs.` `<command>` is the hook's `command[0]`, or the plugin's first command.

## Enable, disable, trust, remove

`decision:2026-11-18-plugin-enable-stays`, `decision:2026-11-20-plugin-enable-asks-nothing`, log 010 H-10.4 to H-10.8, R2.3a, R2.15.

- `plugin enable` and `plugin disable` are `settings set plugin.<name>.enabled true|false`. They ask nothing. `--scope brain` writes the brain layer; the default is the user layer. `enable` of an untrusted plugin fails with `plugin_untrusted` (C-17), the same guard as `settings set`. `enable` also sets `disabled_reason` to null in `<brain>.d/plugins/<name>/index.json` when that field is the string `crash_loop`. The rest of `index.json` is plan 36's. The backfill and the warm-up are plans 35 and 36.
- `plugin trust NAME` re-hashes, asks again, and on a yes stores the new hash. It then sets `disabled_reason` to null in that brain's `index.json` when the field is a string. `enabled` stays. When `index.json` cannot be updated (a write that fails, a file that cannot be read, or one that is not a JSON object) the command prints P34-15 and exits 1, as `plugin enable` does. A missing `index.json` is not an error.
- `plugin remove NAME` deletes `<plugins dir>/<name>/` and the trust record. It keeps every `<brain>.d/plugins/<name>/` and says so (C-37). `--delete-data` also deletes those folders for the brains in `brains.json`. There is no prompt. A dev plugin's own folder is not deleted: it was never copied; the trust record is dropped and C-37 is printed. A name with no install folder and no trust record is not installed: the command prints `plugin_not_installed` on stderr (P34-01, approved wording in COPY-PENDING) and exits 0. It does not print C-37. `--strict` turns that warning into exit 4, the same rule as every other warning. The setting `plugin.<name>.enabled` stays, so a later list warns `plugin_missing` (C-19).
- C-37. No data: `Removed "<name>".` Kept, one brain: `Removed "<name>". Its data in 1 brain was kept. To delete that data too, run 'remember plugin remove <name> --delete-data'.` Use `<count> brains` when the count is not 1. Deleted, one brain: `Removed "<name>" and deleted its data in 1 brain. Your memories are not affected. This can't be undone.` Use `<count> brains` when the count is not 1.
- C-19, split into message and fix (E3B-1; the two sentences joined by a space are the approved line). Message: `plugin "<name>" is turned on for this brain but isn't installed. The brain's setting "plugin.<name>.enabled" is still there.` Fix: `Install it with 'remember plugin add <folder>'.` (Itay, 2026-12-16, A)

## List, show, status

`decision:g-05`, `decision:g-35`, log 010 H-10.6, H-10.7, H-16.5, H-16.6. PLUGIN-PROTOCOL §10.

- `plugin list` is one row per installed plugin, and a plugin whose `plugin.<name>.enabled` resolves true but that is not installed (`state` `missing`, and the C-19 warning). A hook is a plugin. Each action carries `timeout` (a duration string) and `timeout_ms`. Order is the byte order of the name. The plain line is P34-02: `<name>  <version or ->  <enabled or disabled>  <index><  dev><  missing>`. The plain index word is `no index` when the plugin is enabled and installed, and `index off` otherwise. JSON `index` stays `missing` or `disabled`.
- `plugin show NAME` reports the name, version, whether it is trusted, and the index word (P34-03, the same plain index words as P34-02). Exit 2 when the name is not installed and not an enabled missing plugin. JSON `index` stays `missing` or `disabled`.
- `plugin status` exits 0 whenever it can report. `--json` is `plugin.status.result` with `data.plugins[]` in the §10 shape. With no process (plan 36), `process.state` is `stopped` and the counts are 0. With no `index.json`, `index.state` is `missing` when the plugin is enabled and `disabled` otherwise. `disabled_reason` is the string in `index.json` when there is one, `user` when the plugin is off and the field is null, and null when it is on and the field is null. `last_problems` is empty until plan 35 records a missed ack. `--ack NAME` removes NAME from `<brain>.d/loop-halted.json`.
- `plugin_loop_halted` (H-5.6). Message: `"<name>" was stopped after 100 hook runs in a row set each other off. The write was saved.` Fix: `To run it once more, run 'remember plugin rerun <name> <event-id>' within 7 days. To clear this warning without rerunning, run 'remember plugin status --ack <name>'.` List and status print it for each remaining row. Every other command that opens the brain prints it too. The dispatcher writes the rows. The file is `{"format":"remember-loop-halted","version":1,"entries":[{"name","event_id"}]}`, mode 0600.

## Log

`decision:hooks-log-rotation`, log 010 H-15, H-7.2, PLUGIN-PROTOCOL R9.28.

- The run log is `<brain>.d/hooks.log`, JSON Lines, mode 0600. Append rotates at 5 MB, keeps `hooks.log.1`, `.2` and `.3`, and drops a line whose `at` is more than 30 days before now.
- `plugin log NAME` prints that plugin's lines. A `skipped_source` line in human output is `<at>  skipped "<action>" for <count> <event_type> events from 'remember <command>', because its origins don't include <origin>.` When the count is 1 the noun is `event`. `<at>` is the human date of log 007 ST-7.16.
- `--follow --json` writes one `remember-message` per line and is not wrapped again. A run record, including `skipped_source`, is `type` `plugin.run` with `data` `{"version":1,"at","event","event_type","command","origin","plugin","action","count"}` for a skip and `{"version":1,"at","event","plugin","action"}` otherwise. A line of `<brain>.d/plugins/<name>/stderr.log` is `type` `plugin.stderr` with `data` `{"plugin","line","at"}`. `--since DURATION` keeps lines at or after now minus that duration.
- Follow stops when stdin reaches EOF or delivers a byte, or after the test hook `plugin_log_set_follow_rounds` is exhausted. A person at a terminal stops it with Enter or by closing stdin.

## Exit codes

Log 010 H-16.5, `decision:s-09`, `decision:g2-03`.

0 ok, including a warning. 1 usage or error (an unknown option prints P34-19, with no fix in the plain line). 2 not found (`plugin show`, `status` and `trust` of a name that is not installed print P34-18; `plugin enable` and `disable` print `setting_unknown` with exit 2). 3 wrong bin (no command here returns it). 4 a warning under `--strict`. 5 no terminal for a confirm (`plugin_approval_required` or `hook_approval_required`).

## Open

- Story Weaver settled E3B-1 entries 2, 12, 16, 21 and 22 and the C-19 split on 2026-12-20 (`decision:open-2026-12-18-pr92-story-weaver-copy`); the printed ones are in COPY-PENDING (C-19, P34-17 to P34-21). Entry 15 (C-23) and entry 26 (C-35) are the sentences already in the tree. `plugin_dev_mode` (C-25), `plugin_action_timeout` (C-30) and `plugin_action_failed` (C-31) are not printed here: C-25 is a search warning (plan 37), and C-30 and C-31 print only from `plugin rerun` and `plugin test` (`decision:2026-11-11-d17-sync-commands`).
- The plain lines of list, show, status and log, and the error sentences P34-06 through P34-16, are the approved rows in `implementation-plans/COPY-PENDING.md`. `plugin status` prints no plain summary (P34-04). A log record that is not `skipped_source` is P34-05.
- `plugin enable` does not start a backfill or a warm-up (plans 35 and 36). `shutdown` on update and remove is a no-op until plan 36.
