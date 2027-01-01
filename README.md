<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/assets/readme-header.png">
    <source media="(prefers-color-scheme: light)" srcset="docs/assets/readme-header-light.png">
    <img alt="remember: One memory for you and your agents" src="docs/assets/readme-header.png" width="100%">
  </picture>
</p>

<p align="center">
  <a href="https://github.com/itayavtalyon/remember/actions/workflows/ci.yml?query=branch%3Amain"><img alt="CI status" src="https://img.shields.io/github/actions/workflow/status/itayavtalyon/remember/ci.yml?branch=main&amp;style=flat-square&amp;label=ci&amp;labelColor=8B5CF6"></a>
  <a href="https://github.com/itayavtalyon/remember/releases/latest"><img alt="Latest release" src="https://img.shields.io/github/v/release/itayavtalyon/remember?style=flat-square&amp;labelColor=8B5CF6&amp;color=F59E0B"></a>
  <a href="LICENSE"><img alt="License: MIT" src="https://img.shields.io/github/license/itayavtalyon/remember?style=flat-square&amp;labelColor=8B5CF6&amp;color=F59E0B"></a>
  <a href="#homebrew-recommended"><img alt="Install with Homebrew" src="https://img.shields.io/badge/homebrew-install-F59E0B?style=flat-square&amp;logo=homebrew&amp;logoColor=white&amp;labelColor=8B5CF6"></a>
</p>

<p align="center">
  <img alt="Remember demo" src="docs/assets/demo.gif">
</p>

# remember

**Local-first personal second brain, on the command line.** Capture notes,
facts, and decisions as durable *memories* — each with an optional named key,
tags, an optional expiry, and typed links to related memories — then find them
again with full-text search. One SQLite file: no server, no account, no network.
Every command also speaks JSON, so agents and scripts share the surface you use.

```mermaid
flowchart LR
    You([You]) <--> R[(Remember<br/>one local SQLite file)]
    A1([Claude Code]) <-->|--json| R
    A2([Cursor]) <-->|--json| R
    A3([Any agent<br/>with the skill]) <-->|--json| R
```

- **Store** — `remember add "…"` with optional `--key`, `--tags`, `--expires`.
- **Find** — `remember search "…"` (SQLite FTS5 over the body) or `remember list`.
- **Organize** — tags as facets; **keys** as stable named slots (upsert by key).
- **Connect** — link memories as `related`, `cites`, or `supersedes`.
- **Expire and delete** — optional expiry (the `--expired` bin) and soft delete (the Trash, `--trash`); `purge <locator>` deletes one memory for good. Nothing vanishes silently.
- **Automate** — `--json` on every command; ships an agent skill for Claude / Cursor / others.
- **Merge** — `import --from-db` merges another brain by `id`; run `conflicts` after.

Specs: [`specs/README.md`](specs/README.md) ·
Plans: [`implementation-plans/INDEX.md`](implementation-plans/INDEX.md).

## Install

**[Getting started](docs/getting-started.md)** — install, a first minute on the CLI, and handing the same file to agents.

### Homebrew (recommended)

```bash
brew install itayavtalyon/remember/remember
remember-install-skill   # required: agent skill (Homebrew cannot write ~/.claude)
```

You also need to run `remember-install-skill` after `brew install`. The formula
ships the binary and the skill file; Homebrew cannot write into `~/.claude` /
`~/.grok` / `~/.cursor` / `~/.codex`, so that second command symlinks the skill into agent
trees that already exist. Re-run after installing a new agent. Upgrade or
uninstall the usual way (`brew upgrade remember` / `brew uninstall remember`).

## What's New

### v0.3.0 — searchable keys and a sidecar device id

Opening an existing database migrates it to `user_version` **6**.

- `--json` now puts success and failure in one `remember-message` version 1 envelope on stdout, and stderr stays empty. `--json-errors` is gone.
- Lists page with a cursor. Search doesn't page. `--offset` is gone.
- A memory's id in output is `id`, a lowercase hyphenated UUID. `--sync-id` is gone. The integer `local_id` appears only in CLI output.
- Actors replace `source`. `--source` is gone completely.
- `--trash` now means the Trash: memories you deleted. For expired memories, use `--expired`. For this release, `--trash` prints: `remember: warning: --trash now means the Trash (deleted memories). For expired memories, use --expired.`
- `purge-trash` is gone. To delete memories in the Trash for good, run `remember purge <locator>` for each one.
- A key is searchable: `search editor` finds `pref:editor`.
- Hebrew marks are folded out of the search index. The stored body keeps them.
- `remember device` prints the device id. `remember device new` mints a new one after a restore or a copied brain, and it repairs an invalid sidecar.
- The device id is only the sidecar `<db-path>.d/device_id`. The database holds no copy.
- `remember brain new-id` replaces `brain_meta.brain_id` with a new lowercase UUID v7 and prints that id. It does not change `change_seq`, a version vector, or a memory. `--json` type is `brain.new_id.result`. `data` is `{brain_id, previous_brain_id}`.
- Every read-write open records the brain in `<data dir>/brains.json` (`$XDG_DATA_HOME/remember`, else `~/.remember`). A copied brain file takes a new `brain_id` and warns `brain_id_cloned`; a moved one keeps its id. `remember brain list` prints the listed paths (`--json` type `brain.list.result`), and warns `brain_missing` for a path with no brain. `remember brain prune` removes those paths. See `specs/BRAIN-LIST.md`.
- `purge <locator>` is the only permanent delete, for one memory that is expired or in the Trash; `purge --expired` and `purge --deleted` are gone. `delete --expired` moves every expired memory to the Trash. `delete --deleted` does not exist. `--trash` selects the Deleted bin. Neither `delete --expired` nor `purge` needs a registered device. After every command, and with `remember brain sweep [--all]`, memories past their expiry are marked expired. Every wrong-bin refusal is the error code `wrong_bin`, exit 3, in place of `expired`, `not_expired`, `deleted` and `not_deleted`.
- The envelope is `{"format":"remember-message","version":1,"type":"memory.get.result","data":{...}}`. A failure keeps its type and has `error{code,message,fix,retryable,detail?}` instead of `data`. Warnings are a `warnings` array at the end.
- A database error names one of seven causes: `busy`, `read_only`, `disk_full`, `cannot_open`, `not_a_database`, `corrupt`, `io_error`. Anything else is `database`.
- `--busy-timeout MS` sets the lock wait (0..60000, default 5000).
- `--no-create` fails when the brain file is missing and creates nothing.
- `~/.remember/default-db` names the default brain: one line with an absolute path. `--db` and `REMEMBER_DB` still come first. With no file, or a line that is not an absolute path, the brain is `~/.remember/remember.db`. remember reads this file and never writes it.
- A brain made by a newer remember opens read-only. Reads work and print a warning (`schema_too_new_read_only`). A write fails with `schema_too_new`, exit 75, and leaves the brain unchanged. `remember --help` lists exit 75.
- `--color` and `--quiet` are global options, like `--db`, `--json`, `--strict`, `--busy-timeout`, and `--no-create`.
- `--color=auto|always|never` is accepted, but 0.3.0 prints no color.
- Status is a word. Do not print checkmarks. Do not encode meaning by color alone.
- `--quiet` is accepted, but 0.3.0 prints no progress lines.
- `remember repair search-index` rebuilds a damaged search index. `corrupt` with `fts_only` true means that command. It never creates a missing brain.
- `remember export --format json|md|csv --out PATH` writes the brain to a file (a folder for `md`). Live memories by default; add `--include-expired` or `--include-trash`. `--force` replaces an existing export. It never creates a missing brain.
- `remember settings` shows and changes settings: `get`, `set`, `reset`, `list`, `history`, `explain`, `export`, and `import`. A setting is stored for your user or for one brain (`--scope user|brain`). `remember settings explain --all` describes every setting.
- `remember import --from-json PATH` merges a file from `remember export --format json`, by id. `--from-json` PATH may be a regular file or a pipe (`<(cmd)`); `--from-db` PATH must be a regular file. A device or folder is refused. `--from-md PATH` merges a folder from `remember export --format md`, and reads `settings.json` in that folder. `--from-csv PATH` merges a file from `remember export --format csv`, and reads the matching `<CSV file name>.settings.json` beside it (`brain.csv` reads `brain.csv.settings.json`). `--from-db PATH` now reads brains of schema 4 to 6. After any of these, run `remember conflicts`.
- `list --sort updated|created` (default `updated`) orders by that time, newest first, then id.
- `list` and `search` take `--since` / `--until`. `since` is inclusive and `until` is exclusive. Search filters `updated_at` and ignores `--sort`.
- `update --if-version-vector` writes only when that memory's `version_vector` still matches. A mismatch is code `stale` and writes nothing.
- `remember search` now also matches word prefixes and returns matching keys and tags. FTS5 queries work as before; a query that FTS5 cannot parse no longer fails: it returns prefix matches and prints a note on stderr.
- That note is one line: `remember: warning: raw query ignored: <message>. Check the quotes and operators in your query, or search with plain words.` With `--json` it is `{"code":"raw_query_ignored","message":"<message>","fix":"Check the quotes and operators in your query, or search with plain words."}` in the envelope's `warnings`.
- Search order: exact key, then key prefix, then relevance (bm25), then `updated_at`.
- JSON `keys` and `tags` now sit between `total` and `entries` in `search --json`. `--facet-limit N` (default 50, 1..200) caps their `items`; `total` counts every match. Human `search` prints `keys:` and `tags:` lines before the rows.
- An empty or blank `search` query is an empty result on exit 0. It was a usage error (`empty search query`).
- `--id` and `--local-id` are gone. There is no alias. Pass a UUID, a number from `remember list`, or `--key` to fetch a memory.
- `--limit`, `--busy-timeout` and `--facet-limit` take ASCII digits only. A leading space or `+` is now a usage error.
- When remember can't write its output, it exits 1 with `failed to write output` (it used to exit 0). A closed pipe usually stops it first with SIGPIPE, as it stops other commands (exit 141 in the shell).

### v0.2.0 — local sync foundations

Existing databases migrate in place on first open (`user_version` 1/2/3 → **4**).
Every memory gets an immutable `sync_id` (UUID v7). Local numeric `id` is still
the short handle on one machine; after a merge, cite `--sync-id` or `--key`.

**New**

- Locators: positional `id` | `--key` | `--sync-id` (graph:
  `--from-sync-id` / `--to-sync-id`).
- Three bins: **live** (default), **expired** (`--expired`), **deleted**
  (`--deleted`). Unflagged `delete` is reversible; `update --deleted --undelete`
  restores.
- `import --from-db PATH` merges another remember DB by `sync_id`. Then run
  `conflicts` and `conflict accept --id N --keep local|incoming|both`.
- Device identity is a sidecar file `<db-path>.device_id` (not copied on
  import). Hard wipe is allowed only when this DB has exactly one registered
  device.

```bash
remember --json delete --key pref:editor          # soft-delete
remember --json update --deleted --key pref:editor --undelete
remember --json import --from-db /path/other.db
remember --json conflicts
remember --json conflict accept --id 1 --keep both
remember --json purge --deleted                   # whole deleted bin; 1 device
```

**Breaking** (scripts, agents, RememberKit)

| 0.1.x | 0.2.0 |
|-------|--------|
| JSON `"trash": true/false` on entries and stubs | `"bin": "live"\|"expired"\|"deleted"` (always present, never null). Stubs also carry `sync_id`. |
| Exit 3 token `not_in_trash` | `not_expired`. Soft-delete adds `deleted` / `not_deleted`. |
| Unflagged `delete` permanently CASCADE-wiped the row | Soft-delete (`deleted_at` set, body and edges kept). |
| `delete --trash` / `purge-trash` were the only hard paths | Hard wipe is `delete --expired` or `purge --expired` / `purge --deleted`. `delete --deleted` does not exist. `--trash` selects the Deleted bin. |
| JSON fields ended at `expires_at` then optional `links` | Order is `id, sync_id, key, body, tags, source, created_at, updated_at, expires_at, deleted_at, bin, version_vector` then `links` on list/search/get. |

`--trash` selects the Deleted bin. `--expired` selects expired memories. `--trash` is not an alias of `--expired`. `purge-trash` does not exist. For one release, a command that uses `--trash` prints `remember: warning: --trash now means the Trash (deleted memories). For expired memories, use --expired.` With `--json`, that item is in `warnings` and stderr is empty. Code `flag_meaning_changed`. Detail `{"flag":"--trash","use":"--expired"}`.

**Upgrade notes**

- Opening an old DB is enough; do not copy `<db>.device_id` along with a file
  copy that is meant to be a different replica.
- JSON parsers must stop reading `"trash"` and must accept `"bin"` +
  `"sync_id"` (kits should hard-require `sync_id`).
- Scripts that used `delete` as "forget forever" should use `purge --deleted` for the whole Deleted bin. `delete --expired` hard-wipes one expired row. `delete --deleted` does not exist. Restore from the Trash with `update --trash --undelete`.
- After `import --from-db`, always run `conflicts` (import exits 0 even when
  conflicts were recorded).

### v0.1.1 — Homebrew agent skill

`remember-install-skill` plus `share/remember/SKILL.md` in the prefix, so
`brew install` can ship the skill without writing into `~/.claude`. Symlink into
existing Grok / Claude / Cursor skill trees; `brew upgrade` stays current.

### v0.1.0 — first tagged release

The initial public release bundles the full command surface built so far:

- **Related memories** — connect entries with `related`, `cites`, or
  `supersedes`; list a memory's neighbours and `rekey` in place.
- **TTL** — optional `--expires`; expired rows live in a `--trash` /
  `--expired` bin until `purge-trash`. (Soft-delete is **v0.2.0**.)
- **Full-text search** — SQLite **FTS5** over memory bodies (`remember search`).
- **Keys & tags** — named-slot **keys** (upsert by key) and multi-tag faceting;
  internal spaces allowed in both.
- **JSON everywhere** — every command emits a stable JSON envelope, so agents
  and scripts drive the same surface as the CLI.
- **Agent skill** — installs into Claude / Cursor / Grok skill trees.

## Build from source

Prefer Homebrew (above) for a plain install. Build from source for development
or on a platform without the tap.

### Requirements

- **CMake** ≥ 3.20
- A **C11** compiler — clang is the primary target; gcc also works
- **git** (to clone)
- **No external libraries** — SQLite is vendored in `third_party/sqlite/`, so there is nothing else to install to build the binary
- Platforms: **macOS** and **Linux**

Pinned SQLite amalgamation: **3.53.3** in `third_party/sqlite/` (see that README).

### Binary + agent skill (install script)

Builds a **Release** binary (no sanitizers) into a dedicated `build-release/` tree
(never reuses developer `build/`, which is often ASan; the build is incremental,
so an up-to-date tree is a no-op), refuses a binary whose `--version` does not
match `CMakeLists.txt`, installs it, and copies
the agent skill into product skill roots that already exist:

```bash
./scripts/install.sh                 # Release -> ~/.local/bin/remember + skills
./scripts/install.sh --prefix /usr/local
./scripts/install.sh --skill-only    # refresh agent skill only
./scripts/install.sh --bin-only      # binary only
./scripts/install.sh --force-build   # clean rebuild of build-release/
./scripts/install.sh --no-build      # install the existing build-release/ binary as-is
```

| What | Where |
|------|--------|
| Binary | `$PREFIX/bin/remember` (default `~/.local/bin`) |
| Release build tree | `build-release/` (override with `REMEMBER_RELEASE_DIR`) |
| Skill (source) | [`skills/remember/SKILL.md`](skills/remember/SKILL.md) |
| Skill (prefix) | `$PREFIX/share/remember/SKILL.md` (cmake / Homebrew) |
| Skill (installed) | `remember/SKILL.md` under whichever of `~/.grok/skills`, `~/.claude/skills`, `~/.cursor/skills`, `~/.codex/skills` already exist (`remember-install-skill`) |

Override skill destinations: `REMEMBER_SKILL_DIRS=/path/a:/path/b ./scripts/install.sh --skill-only`.

Ensure the install prefix is on your `PATH`. Agents load the skill automatically when installed into their skill tree.

### Compile and install manually

To build and install the binary without the script (skips the agent skill):

```bash
git clone git@github.com:itayavtalyon/remember.git && cd remember
cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release -DREMEMBER_ENABLE_SANITIZERS=OFF
cmake --build build-release --target remember
cmake --install build-release --prefix ~/.local   # -> ~/.local/bin/remember
remember --version                                 # if ~/.local/bin is on PATH
```

`cmake --install` installs the binary, `remember-install-skill`, and
`share/remember/SKILL.md`. Then run `remember-install-skill` (or
`./scripts/install.sh --skill-only`) to symlink/copy into agent trees.

## Architecture (pragmatic)

Only **`store_sqlite.c`** may include SQLite. All other code uses **`store.h`** (port). CLI → commands → store → SQLite adapter.

Engineering rules and post-step review: [`docs/engineering-notes.md`](docs/engineering-notes.md), [`docs/STEP_REVIEW_CHECKLIST.md`](docs/STEP_REVIEW_CHECKLIST.md).

## Build & test (developers)

```bash
cmake -S . -B build -DCMAKE_C_COMPILER=clang \
  -DREMEMBER_ENABLE_SANITIZERS=ON
cmake --build build
ctest --test-dir build --output-on-failure   # step_gate + store_asan_gate

GATE=$(./scripts/read-gate-suites.sh)        # grows via tests/gate-suites
./build/remember_tests ./build/remember --only "$GATE"
./build/remember_store_tests   # store port under ASan

# Full Linux CI locally (Docker one-liner — same as GHA linux job)
./scripts/ci-linux.sh

# Auto-run that check on git push (once per clone)
./scripts/install-hooks.sh
# Skip: SKIP_LINUX_CI=1 git push  |  git push --no-verify

# Production line coverage (src/*.c; target 100%)
PATH="$(brew --prefix llvm)/bin:$PATH" ./scripts/check-coverage.sh
```

Quality matrix (sanitizers, LSan on Linux CI, scan-build, IWYU, macOS `leaks`, coverage):  
[`docs/QUALITY.md`](docs/QUALITY.md). CI: [`.github/workflows/ci.yml`](.github/workflows/ci.yml).

## Format & lint

```bash
export PATH="$(brew --prefix llvm)/bin:$PATH"   # clang-tidy, clang-format, scan-build
brew install cppcheck llvm                      # once
cmake -S . -B build -DCMAKE_C_COMPILER=clang    # reconfigure so format finds brew llvm
cmake --build build --target format
cmake --build build --target lint
# Optional heavy gates:
REMEMBER_SCAN_BUILD=1 ./scripts/lint-all.sh
cmake --build build --target leaks-macos        # macOS only; uses remember_plain
```

Coverage: [`tests/COVERAGE.md`](tests/COVERAGE.md).

## Releasing

Cutting a new version and publishing it to Homebrew (tag → GitHub release →
formula bump): [`docs/RELEASING.md`](docs/RELEASING.md).

## License

[MIT](LICENSE) © Itay Avtalyon. Vendored dependencies in `third_party/` keep
their own licenses (SQLite is public domain; see each subdirectory's notice).
