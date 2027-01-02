# Library API: `remember_open`, `remember_call`, `remember_close`

A host links the Remember library and calls it through a handle, not through argv. `remember_open` returns a handle on one brain, `remember_call` takes one request and returns one `remember-message` reply, and `remember_close` frees the handle. The public header is `include/remember.h` (installed to `include/`); it compiles as C11 and as C++17. `remember_run` is the engine's own entry point for the CLI and its tests, and is not in that header (`decision:library-handle-api`, `decision:2026-11-07-bg-cl-03-engine-binding`, log 018).

The engine reads no `HOME`, `XDG_DATA_HOME`, `XDG_RUNTIME_DIR` or `XDG_CONFIG_HOME`. The CLI reads them once, in `src/cli_env.c`, and the library gets every path from the `RememberEnv` the host gives (`decision:remember-env`, `decision:g-01`).

## The header

`include/remember.h` declares `RememberHandle` (opaque), the four callback types, `RememberEnv`, the flag and capability bits, and four functions. Nothing else is public.

| Callback | Type | Called |
|---|---|---|
| `remember_confirm_fn` | `bool (void *ctx, const char *kind, const char *name, const char *body)` | by plugin trust, when `plugin.add`, `plugin.trust` or `plugin.hook` needs a yes (§ Plugin requests). A NULL callback never counts as a yes (`decision:g2-13`). |
| `remember_dispatch_fn` | `void (void *ctx, const char *brain_path)` | once after a call that opened the brain, a read or a failed call included, when an event waits to be delivered; with the brain path (`decision:2026-11-11-handle-api-scope`). A NULL callback leaves the rows for the next CLI command or `remember brain sweep`. The engine never forks. |
| `remember_token_fn` | `int (void *ctx, const char *helper_id, char *buf, size_t buflen)` | by the sync credential lookup (ST-3.2), when the credential helper setting is a quoted helper id other than `env` (a lowercase letter, then lowercase letters, digits, `_` or `-`, at most 40 bytes in all; any other stored value, `env` unquoted included, is read as `env` or answers `sync_credential_unavailable` without asking the host; an unset setting reads `REMEMBER_SYNC_TOKEN`; `env` reads `REMEMBER_SYNC_TOKEN` and never calls the host). No `remember_call` request runs that lookup yet, so nothing calls it today. `buf` is never NULL and holds `buflen` zero bytes. Return 0 after writing the token to `buf` as a NUL-terminated string (inside `buflen`, not empty, no control byte, no DEL). Any other return is "no token", and so is a 0 with an empty, unterminated or control-byte buffer: not found, the helper failed, or the token did not fit are deliberately not told apart, and the lookup answers `sync_credential_unavailable`. A NULL `token` callback is the same as "no token" (a call never reads a token from the host then). |
| `remember_progress_fn` | `int (void *ctx, const char *phase, uint64_t done, uint64_t total)` | before a write commits (§ Progress and cancel). |

All four are called on the thread that made the call, with the one `callback_ctx` (`decision:g2-13`).

`RememberEnv` (`decision:2026-11-11-handle-api-shape`, Itay 2026-11-21: option A):

| Field | Meaning |
|---|---|
| `struct_size` | `sizeof(RememberEnv)` of the header the host built against. |
| `data_dir` | Required, absolute. `brains.json` lives here. |
| `user_db_path` | Absolute, or NULL: `<data_dir>/user.db`. |
| `runtime_dir` | Absolute, or NULL: the default (plan 36 reads it). |
| `plugins_dir` | Absolute, or NULL: `<data_dir>/plugins`. |
| `capabilities` | `REMEMBER_CAP_PROCESSES` 0x1, `_SOCKETS` 0x2, `_HOOKS` 0x4, `_DAEMON` 0x8. Only `PROCESSES` is read today (§ Capabilities). |
| `flags` | `REMEMBER_FLAG_NO_CREATE` 0x1. |
| `busy_timeout_ms` | SQLite's busy timeout for the brain, 0 to 60000. 0 means 2000 (X1-14 A). |
| `confirm`, `dispatch`, `token`, `progress`, `callback_ctx` | the callbacks above and their one context. |

## Open

`int remember_open(const RememberEnv *env, const char *brain_path, RememberHandle **out, char **error_json)` returns 0 and sets `*out`. On a failure it returns 1, sets `*out` to NULL and sets `*error_json` to a `remember-message` failure of type `brain.open.result` (free it with `remember_free`; it is NULL when memory ran out). On success `*error_json` is set to NULL. `out == NULL` is `invalid_argument` (return 1, nothing is opened). `error_json` may be NULL: the failure is then freed and only the return code says what happened. Nothing past `struct_size` bytes of `env` is read, so a host built against an older, shorter header never has its stack read past its struct. A `struct_size` larger than `sizeof(RememberEnv)` (a newer header than this build) is `invalid_argument` whatever the extra bytes hold: this build cannot know what they mean, and it never reads them (`decision:2026-12-28-remember-pr94-library-api-spec-holes`, S3 B, S4 A).

- `invalid_argument` when: `out` or `env` is NULL; `struct_size` is smaller than `offsetof(RememberEnv, callback_ctx) + sizeof(void *)` or larger than `sizeof(RememberEnv)`; `data_dir`, `user_db_path`, `runtime_dir`, `plugins_dir` or `brain_path` is relative (or `data_dir` or `brain_path` is NULL, or an optional path is `""`: only NULL means "use the default"); `flags` or `capabilities` has a bit this build does not know; `busy_timeout_ms` is above 60000; a path is longer than 4095 bytes. A host built against a newer header that sets a new bit fails loudly instead of being ignored.
- `remember_open` calls `sqlite3_initialize` once for the process, under `pthread_once`, and checks the return. Two threads opening handles at the same time therefore share one SQLite init.
- `remember_open` takes a path as it is: `..` and `.` segments and a trailing `/` are neither resolved nor refused, and the OS sees what the host gave (S7 A). What a path then does is the opener's rule, as for the CLI (for example `user.db` is never opened through a symlink: `specs/SETTINGS.md`).
- The handle copies every string. The caller may free its env after the call.
- A brain is not created by `remember_open`. With `REMEMBER_FLAG_NO_CREATE` the open looks for the brain and fails with the error `--no-create` gives the CLI (`cannot_open`, reason `missing`), under type `brain.open.result` (X1-13 A). Without the flag, the first write creates the brain, like the CLI.

## Call

`char *remember_call(RememberHandle *h, const char *request_json)` takes one request and returns the reply (free it with `remember_free`). The reply is NULL only when `h` is NULL or memory ran out. A NULL `request_json` is a request that is not valid JSON: the reply is an `invalid_argument` failure of type `unknown.result` (S5 A).

A request is one `remember-message` of version 1:

```json
{"format":"remember-message","version":1,"type":"memory.add","request_id":"01a14526-…","data":{"body":"hello","tags":["a"]}}
```

`format` must be `remember-message` and `version` must be 1. `type` is a request type, `<noun>.<verb>`. `request_id` (optional, a string) and `data` (optional, an object) follow. Other members of the message are ignored. A request that is not valid JSON, is not such an object, has no `type`, or has a `request_id` or `data` of the wrong type fails with `invalid_argument` and type `unknown.result`.

The reply is the envelope the CLI prints with `--json` for the same command, byte for byte (`specs/JSON-ENVELOPE.md`), with a trailing newline, and with `request_id` copied in after `type` when the request had one (JE-2.9). `type` is `<request type>.result`, or `unknown.result` when the request had none that is known. The reply to a failed request is a failure envelope in the same shape.

- **Which requests.** The rows of `specs/API-SURFACE.md` with a request type. Each one builds the arguments its CLI verb takes from `data` and runs the CLI's own pipeline (`decision:2026-11-07-bg-x-11-api`, `decision:2026-11-12-x1-remember-call-requests` X1-1 A to X1-3 A). A type that is not in the table, or is in it and not on `main`, answers `unknown_request_type` (type `unknown.result`), except the stub below.
- **Members.** A member of `data` is the CLI's long option name with `-` as `_`, or a named positional (`body`, `query`, `id`, `key`, `value`, `file`). A repeatable option is an array of strings (`tags`), a switch is a boolean (`true` adds the flag, `false` adds nothing), and `hooks` is `true` for `--hooks` and `false` for `--no-hooks`. `id`, `from`, `to`, `limit` and the like take a string or a number. A setting's `value` is a string, a number, a boolean, or an array of them. A member set to `null` counts as absent. A member of the wrong type, or one named twice, is `invalid_argument` and nothing runs. The list of members of each request is the Members column of `specs/API-SURFACE.md`.
- **File and directory paths** (`decision:2026-12-25-plan29-relative-path-members`, copy `decision:2026-12-24-plan29-relative-path-member-copy`). `memory.export` `out`, `memory.import` `from_json`, `from_md`, `from_csv` and `from_db`, `setting.import` `file`, and `plugin.add` `dir` must be absolute: a path that does not start with `/` fails with `invalid_argument` and nothing runs. The message is `"<member>" must be an absolute path.` (the request member name, for example `"out" must be an absolute path.`). The fix is `Send the full path, starting with /.`.
- **A member that is not listed** (X1-7 B) adds one `unknown_field` warning, and the call runs without it. That covers the members a later plan gives a request, such as the filter members of search: until the CLI has the option, the request has no member. Nothing is rejected for it.
- **`yes`** exists only where the CLI has `--yes`: `setting.reset`, and later `daemon.install`. `plugin.add`, `plugin.trust` and `plugin.hook` never take it and need the confirm callback (X1-8 A).
- **Authors** (X1-6 A, ST-11.2). A write takes optional `as` and `actor`, like `--as` and `--actor`. Without them the author is human with no id.
- **Bins** (X1-5 C, G1 A). `bin` is an array of `live`, `expired` or `deleted`. `memory.list` and `memory.search` take one or more, and cover the memories of any of them: the search reply's `query.original.bins` lists them in that order, a list's `next_cursor` carries them (a `bin` beside a `cursor` is refused, as a bin flag is), and `total` counts them. `memory.get`, `memory.update`, `memory.delete`, `memory.rekey` and `tag.list` take exactly one (`tag.list`: `decision:2026-11-22-plan29-stop-and-ask` SA-1). Zero, several, or a value that is not a bin fail with `invalid_argument`. The default is `["live"]`. `archived` is not a bin value yet (SA-3), so it fails as any other unknown value. `memory.purge` has no `bin`: the memory is where it is, and a live one is `wrong_bin` (Itay, 2026-11-23).
- **Search** replies carry `archived_hidden`, a number, always: 0 while no archive exists (G3 A). Human `remember search` prints no line for it (SA-4).
- **Conflicts.** `conflict.accept` takes `keep` as `local`, `incoming` or `both` (X1-12 C). Here `local` is the version this device wrote: the one whose counter for this device is higher than another version's, so this device wrote something that version lacks (`store_versions_from_device`). `incoming` is the other one. `keep: local` fails with `invalid_argument` and writes nothing when no version, or more than one, came from this device, and the failure's `detail.versions` lists every version: `id`, `key`, `updated_at`, `updated_by`, `version_vector` and `local`. A conflict of today's schema holds two versions, so more than one cannot happen yet; `keep: incoming` with no single local version keeps the stored incoming snapshot, as the CLI does.
- **Export.** `memory.export` writes the file at `out` and never returns the document. Its reply is the CLI's `{action, format, path, count, links}` (X1-9 A: `format`, `path` and `count` are in it).
- **No strict mode** (X1-14 A). A call never turns a warning into a failure, whatever `REMEMBER_STRICT` says. The reply's `warnings` carry what `--strict` would have turned into exit 4; the host reads them.
- **Transactions.** Each call opens and ends its own read or write transaction. No handle keeps a read snapshot between calls.
- **`brain.list` and `brain.prune`** are requests too (they have reply types, X1-3 A). They read and write `brains.json` in the env's data dir.

### Plugin requests

Plan 34's plugin commands are on `main`, so `remember_call` runs the same CLI pipeline as `remember plugin …`. With no confirm callback, `plugin.add`, `plugin.trust` and `plugin.hook` fail with `plugin_approval_required` (`hook_approval_required` for `plugin.hook`) and exit code 5, and record nothing. With a callback they ask the host.

`plugin.log` takes no `follow`: following never ends, and a call has one reply. `follow: true` fails with `invalid_argument` (`the member "follow" must be false.`); `false` is the same as leaving it out.

`plugin.warm` (`plugin`, `wait_ms`) is still a stub: it replies `{"started":[],"running":[],"skipped":[]}`. Plan 36 starts the plugins; `wait_ms` is a whole number of milliseconds and waits for nothing yet.

Every other request of `specs/API-SURFACE.md` that is not on `main` is reserved (`memory.archive`, `memory.unarchive`, `sync.pull`, `sync.peers`, `daemon.install`, `plugin.reindex`, `plugin.test`) and answers `unknown_request_type`. `dispatch`, `plugin rerun`, `help`, `version`, `daemon` and `settings export` have no request: the first two start plugin processes, and the engine never forks inside a host.

## Errors

Three codes are the handle API's own (R29-1, `decision:2026-11-12-copy-batch-final`, exit 1):

| Code | `retryable` | message | fix |
|---|---|---|---|
| `unknown_request_type` | false | `remember doesn't know the request type "<type>".` | `Check the request type, or update remember if the type is newer than this build.` |
| `handle_busy` | true | `this handle is already running another call.` | `Wait for that call to finish, or open a second handle.` |
| `cancelled` | false | `the call was cancelled before it finished.` | `Call again if you still want it to run.` |

`cancelled` is not retryable: the approved copy says so (R29-1), and plan 29's own sentence that it is retryable was wrong. The `invalid_argument` lines of a bad open, a bad request, a bad member and an unclear `keep: local`, and the `unknown_field` warning, are the accepted handle-API copy, except two open failures of 2026-12-30 (a `struct_size` larger than `sizeof(RememberEnv)`, and a NULL `out`), whose wording is still a placeholder until Story Weaver approves it. A handle call returns the envelope, so these are what a host prints.

## Progress and cancel

When the env has a `progress` callback, the engine calls it just before each write transaction of the call commits, as `progress(callback_ctx, "commit", n, 0)` with `n` counting the commits of this call from 1 (`total` is 0: unknown). A non-zero answer rolls that transaction back whole, refuses every later commit of the call, and makes the reply a `cancelled` failure (`retryable` false). This covers writes to the brain and the writes to `user.db` that go through the checked open (`setting.set`, `setting.reset`, `setting.import` of user settings, user-scope `plugin.enable` and `plugin.disable`), and the commit of each brain that `brain.sweep` with `all` sweeps: a cancel there also leaves the brains after it unopened. Each commit is its own transaction and the engine wraps a call in none, so commits that already happened before the refused one stay durable: a cancel rolls back only the transaction it refused, and a call that commits more than once can be left half done (S6 A). Writes to `brains.json` (`brain.prune`, and the note about its brain that any call on a writable brain may write, reads included) and to `trust.json` (plugin trust) are file writes, not commits: `progress` is not asked for them and cannot cancel them. The one exception on the way in: a brain that is a copy of another listed brain gets a new brain id when it is opened, and that is a commit, so `progress` is asked and can cancel the call that opened it. The open itself (creating the brain or `user.db`, migrating the brain, writing a missing or invalid device id file) is not asked otherwise. A call that changes nothing may still be asked (`setting.import` of a file that changes nothing still commits an empty transaction); there is no other phase. The temporary tables that a write needs when a plugin is enabled are not commits of the brain, so `progress` is not asked for them. Nor is it asked for the dispatcher's own rows: after a call, the engine may save that a waiting event failed its pre-flight, and that is not a write of the call. `device.new` asks before it writes the new id (a file beside the brain), so a cancel at that ask keeps the old id.

## Threads

One handle is used by one thread at a time. A call that arrives while another is running on the same handle answers `handle_busy` at once and runs nothing. Two handles on one brain, from two threads, run side by side: SQLite is built `SQLITE_THREADSAFE=2`, the busy timeout settles two writers as it does two CLI processes, and every piece of per-call state in the engine (the output streams, the diagnostics buffers, the env, the call) is `_Thread_local` (`decision:2026-11-22-plan29-stop-and-ask`, THREADS). `src/remember_api.c` creates no thread and forks no process. `scripts/check-api-boundaries.sh` fails the gate on a mutable `static` in `src/` that is not `_Thread_local` (test-only blocks aside, and the process-wide SQLite `pthread_once` aside).

A callback (`progress`, `confirm`, `dispatch`, `token`) may call `remember_call` on another handle from the same thread: the engine saves the outer call's state before the inner call and puts it back after, so both replies come out whole. A callback that calls `remember_call` on its own handle gets `handle_busy`, and the outer call goes on. A handle must not be closed while a call on it runs, from another thread or from its own callback.

## Capabilities

`REMEMBER_CAP_PROCESSES` says the host can start programs (log 010 H-0.7). Without it, a write that a plugin action matches inserts no outbox row and warns `plugin_unsupported`, as a build with `REMEMBER_PROCESSES` off does. The other bits are stored for plans 35 to 41 and read by nothing yet. The CLI passes `PROCESSES` when its build can start programs.

## The CLI's environment

`cli_env_from_process` (`src/cli_env.c`) is the only file that reads `HOME`, `XDG_DATA_HOME`, `XDG_RUNTIME_DIR` and `REMEMBER_DB` and `REMEMBER_USER_DB`: `data_dir` is `$XDG_DATA_HOME/remember` when that is set and not empty, else `$HOME/.remember` (`decision:g-01`); `user_db_path` is `REMEMBER_USER_DB` when set, else `<data_dir>/user.db`; `plugins_dir` is `<data_dir>/plugins`. `default-db` and `remember.db` are read from `$HOME/.remember` (`decision:2026-11-11-default-db-home`, `specs/DEFAULT-DB.md`), so the CLI's env also carries `HOME` and `REMEMBER_DB`; a handle has neither. `REMEMBER_STRICT` and `NO_COLOR` stay CLI reads. The hook-loop guard reads the process environment on handle writes too: `REMEMBER_HOOK_DEPTH` (`src/normalize.c`, `src/events.c`) and `REMEMBER_HOOK_CHAIN`, `REMEMBER_HOOK_NAME`, `REMEMBER_HOOK_RUN_ID`, `REMEMBER_CAUSE_EVENT_ID` and `REMEMBER_ID` (`src/events.c`), so a host started by a hook keeps the loop guard the CLI has. With neither `HOME` nor `XDG_DATA_HOME` the CLI has no data dir, and the resolvers say `HOME is not set`.

## Embedding with CMake

A host that builds Remember from source (a git submodule, say) uses `add_subdirectory(external/remember)` and links `remember::core`. `tests/subproject/` is a tiny host that does this, and the ctest `subproject_host` (`tests/test_subproject.sh`) builds and runs it, so the rules below are checked.

When Remember is not the top-level project it builds the library only. These options each default to ON for a top-level build and OFF for a host; a host sets one before `add_subdirectory` (CMake policy CMP0077 is NEW, so the `set` is honoured):

| Option | What it builds |
| --- | --- |
| `REMEMBER_BUILD_CLI` | the `remember` and `remember_plain` executables |
| `REMEMBER_BUILD_TESTS` | `enable_testing`, every test target and `add_test`, and `remember_credential_helper`. It needs `REMEMBER_BUILD_CLI`: ON without it is a configure error |
| `REMEMBER_DEV_TARGETS` | the `format`, `lint`, `analyze` and `leaks-macos` targets and the macOS Homebrew LLVM probe. `leaks-macos` also needs `REMEMBER_BUILD_CLI` |
| `REMEMBER_INSTALL` | the `install()` rules. `include/remember.h` always; the `remember` binary, `scripts/remember-install-skill` and `skills/remember/SKILL.md` only with the CLI |
| `REMEMBER_WERROR` | `-Werror` on Remember's own code. A host with a newer compiler does not break on a new warning in Remember |
| `REMEMBER_ENABLE_SANITIZERS` | ON only for a top-level build |

- **Targets.** `remember::core` is the library. A host that links only it sees `include/remember.h` and nothing from `src/`, SQLite, sha256 or utf8proc (`store.h` and `sha256.h` do not compile in the host). `remember::sqlite3` is the SQLite for the host's own database. The vendored targets are named `remember_sqlite3`, `remember_sha256` and `remember_utf8proc`, so they do not clash with a host target named `sqlite3`. The build-tree archives are `libremember_sqlite3.a`, `libremember_sha256.a` and `libremember_utf8proc.a`; nothing installs them, so a consumer that links `libsqlite3.a`, `libsha256.a` or `libutf8proc.a` by hand updates the names. Every path in the build file is relative to Remember's own directory, not the host's.
- **One SQLite per binary.** A host that links `remember::core` uses `remember::sqlite3` for its own database and no other SQLite: two copies in one binary fail to link, or quietly resolve to one copy that may lack FTS5. `remember::sqlite3` carries PUBLIC definitions, and they become the host's SQLite options: `SQLITE_ENABLE_FTS5`, `SQLITE_OMIT_LOAD_EXTENSION`, `SQLITE_DQS=0`, `SQLITE_THREADSAFE=2` (one connection per thread), `SQLITE_DEFAULT_MEMSTATUS=0`, `SQLITE_LIKE_DOESNT_MATCH_BLOBS`, `SQLITE_OMIT_DEPRECATED`, `SQLITE_OMIT_DECLTYPE`, `SQLITE_OMIT_PROGRESS_CALLBACK`, `SQLITE_OMIT_SHARED_CACHE`, `SQLITE_DEFAULT_FOREIGN_KEYS=1`, `SQLITE_DEFAULT_FILE_PERMISSIONS=0600`, `SQLITE_SECURE_DELETE`, and `SQLITE_ENABLE_API_ARMOR` outside a Release build.
- **What that removes.** There is no `sqlite3_progress_handler` (a common query-timeout tool), no `sqlite3_column_decltype`, no extension loading, no deprecated calls and no shared cache. `"..."` string literals are errors, and new files are created 0600. A host that needs one of these cannot have it without changing Remember's SQLite.
- **Symbols.** The library's internal functions are global symbols, and many are unprefixed (`base64url_encode`, `err_msg`, `days_in_month`, `sha256_init`, `utf8proc_*`). A host must not define any name that `nm -g --defined-only libremember_core.a` lists: a clash is a duplicate-symbol link error, or Remember silently calls the host's copy. Hiding them is a follow-up.
- **Parent flags.** Directory properties inherit downward, so a parent's `add_compile_options(-Werror ...)` or sanitizer flags set before `add_subdirectory` reach Remember's targets, and `REMEMBER_WERROR` cannot stop that. Call `add_subdirectory(external/remember)` before the parent's own `add_compile_options`, or accept them.
- **`REMEMBER_PROCESSES`** defaults ON for a host too: it compiles the fork/exec plugin code into `remember_core` (`src/events.c`). Whether a handle starts programs is still `RememberEnv.capabilities` (`REMEMBER_CAP_PROCESSES`). A server host may set the option OFF.
- **PIC.** `remember_core` and the vendored libraries are static and not position-independent. A host that builds a shared object sets `CMAKE_POSITION_INDEPENDENT_CODE ON` before `add_subdirectory` (it is inherited).
- **Multi-config generators.** Xcode and the other multi-config generators leave `CMAKE_BUILD_TYPE` empty, so Remember builds with `-g -O1` and `SQLITE_ENABLE_API_ARMOR`, as a top-level build with no build type does.
- **Top level.** A project is top level when `CMAKE_PROJECT_NAME` equals Remember's `PROJECT_NAME`, so a host project that is itself named `remember` is not supported. The minimum CMake stays 3.20; the host check ran only on the CMake that CI and the Mac gate use.
