# Specs

A spec describes what `remember` does today. It is normative.

- The plan that ships a behavior edits its spec in the same PR. A spec never describes planned behavior. CI fails a PR that changes `src/` and not `specs/`, unless it is a bug fix (its title starts with `fix:` or it has the `bug` label) or a line of the PR body starts with `No spec change:` and gives the reason ([`spec-drift.yml`](../.github/workflows/spec-drift.yml)).
- Each section names the decision keys behind it (`decision:…`). The rationale and its later changes live as linked entries in the maintainer's Remember brain, tagged `subject:<name>`.
- When a spec and a design log disagree, the spec wins. Design logs in [`design-logs/`](../design-logs/index.md) are frozen history (2026-10-31).
- The roadmap is the Remember entry `roadmap:remember`.

## Specs

| Spec | Subject | Covers |
|---|---|---|
| [PLUGIN-PROTOCOL.md](PLUGIN-PROTOCOL.md) | `subject:plugin-protocol` | Plugin protocol 1 (revision 6): manifest, messages, schemas |
| [PLUGIN-PROTOCOL-CHANGES.md](PLUGIN-PROTOCOL-CHANGES.md) | `subject:plugin-protocol` | Changelog of the plugin protocol |
| [PLUGIN-MANIFEST.md](PLUGIN-MANIFEST.md) | `subject:plugins` | The `plugin.json` parser: accepted fields, defaults, limits, errors and warnings |
| [LIBRARY-API.md](LIBRARY-API.md) | `subject:library`, `subject:engine` | The handle API: `remember_open`, `remember_call`, `remember_close`, the env, the requests, the errors, threads |
| [API-SURFACE.md](API-SURFACE.md) | `subject:engine` | The engine verb table: every CLI verb and `remember_call` request, with rights, surfaces, plan and members |
| [PLUGIN-TRUST.md](PLUGIN-TRUST.md) | `subject:plugins` | `trust.json`: what a record holds, the code hash, the confirm callback and the typed-name prompt, the check, and the `settings set` enable guard |
| [PLUGIN-CLI.md](PLUGIN-CLI.md) | `subject:plugins` | `plugin` commands: add, hook, list, show, status, enable, disable, trust, remove, log, rerun |
| [DISPATCH.md](DISPATCH.md) | `subject:plugins-and-hooks` | `remember dispatch`, pre-flight, once-runs, the chain allow list, the 100-hop halt, `plugin rerun` |
| [JSON-STYLE.md](JSON-STYLE.md) | `subject:json-envelope` | JSON value rules for every surface |
| [JSON-ENVELOPE.md](JSON-ENVELOPE.md) | `subject:json-envelope` | Message envelope for CLI `--json` |
| [OUTBOX-DELIVERY.md](OUTBOX-DELIVERY.md) | `subject:plugins-and-hooks` | Recipient state machine: backoff retry, pre-flight failure, 100-hop halt, 7-day drop, lanes |
| [EVENTS.md](EVENTS.md) | `subject:plugins-and-hooks` | What a write that changes a memory makes: the five event types, the write-time filter, the origins, the outbox row, the event message and its 256 KiB cut |
| [OLDER-CLI.md](OLDER-CLI.md) | `subject:daemon` | An older CLI on a newer brain: read-only open, the read warning, `schema_too_new` and exit 75 |
| [DEFAULT-DB.md](DEFAULT-DB.md) | `subject:data`, `subject:ui-overhaul` | Brain path order and the `~/.remember/default-db` file |
| [BRAIN-LIST.md](BRAIN-LIST.md) | `subject:library`, `subject:data` | `brains.json`: what a read-write open records, copy and move, `brain list`, `brain prune` |
| [RELEASE-0.3.0.md](RELEASE-0.3.0.md) | `subject:release` | What 0.3.0 contains: one line per plan, its spec, and what ships later |
| [IMPORT-MD-CSV.md](IMPORT-MD-CSV.md) | `subject:import`, `subject:export` | `import --from-md` and `--from-csv`: the CSV and Markdown readers, the settings file beside each, bad-record lines, and `--from-db` through the file merge |
| [SETTINGS.md](SETTINGS.md) | `subject:settings` | Settings registry, layers, user.db, history, sync token, `remember settings` commands, export and import |

## Not written yet

These subjects have no spec yet. Until the plan that next changes a subject writes its spec, the legacy log is the reference, read with every later log and decision that amends it.

| Subject | Legacy source |
|---|---|
| CLI surface, SQLite and FTS schema, agent contract | 001, amended by 003 to 008 |
| In-process core façade (`remember_run`) | 002 |
| Expiry and bins (`subject:archive` changes them) | 003, 005 |
| Entry links (`subject:wiki-links` extends them) | 004 |
| Sync, import merge, conflicts (`subject:sync`) | 005 |
| Union search, errors, export and import (`subject:search`, `subject:export`) | 006 |
| Plugins and hooks in the engine (`subject:plugins-and-hooks`) | Log 010, removed from the repo and archived in Remember: `archive:design-log-010-plugins-and-hooks` (`:part-2` to `:part-7`), with [PLUGIN-PROTOCOL.md](PLUGIN-PROTOCOL.md) |
