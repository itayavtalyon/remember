# Plan 25 base review (2026-11-12)

Deep review of commit d8a63f9 on `review/plan-25-base`: the uncommitted plugin work from `.claude/worktrees/plan-25-plugins` (branch `plan/25-plugins`), judged as the base for plans 25, 26 and 30 (`decision:2026-11-11-plan25-branch`, G1 A). Workflow: `workflow:deep-review` and the PLAN scope of `workflow:whole-plan-deep-review`, `standard:coding`, `standard:c`, `pref:review-lenses`. The plans were read from `origin/main` (1fc69b1). The plan files themselves are not on this branch. It was cut before plans 25, 26 and 30 were extracted, and it still carries the deleted `25-plugins-and-hooks.md`.

## Verdict

**Plan 25 is incomplete.** No PR was opened and nothing was merged. The review fixes and this report are committed to `review/plan-25-base`, and nothing was pushed.

The WIP was written against the deleted plan `25-plugins-and-hooks.md`, not the current one-module plan 25. That explains most of the gaps: the wrong R2.4 sentence, the hook and plugin error codes in `diag.c`, and the settings registry inside the manifest module.

| Plan | Sound base? | What must change first |
|---|---|---|
| 25 manifest | Yes, after the cut below. The parser shape is reasonable, and after this review it is hardened against hostile input. | (1) Drop the registry code (`g_slots`, `plugin_registry_*`, about 190 lines) and the `settings.h` type dependency from `plugin_manifest.*`, because they belong to plan 30. (2) Land plan 23 first, because `plugin_manifest.c` needs `jsonread.c`, which is not on main. The plan's Needs line must say plan 23. (3) R25-1 copy, `detail.supported`, `budget_range`, did-you-mean fix, the C-35 line, and the spec. See the walk below. |
| 26 brain list | Not yet. | `brains.json` lives next to `REMEMBER_USER_DB`, against `decision:g-01` and `decision:2026-11-11-brains-json-data-dir`. A UUID is minted on every open. Together these turn **10 gate tests red** (listed under Gate). The `brain_missing` line, the E3B `fix` fields and `specs/BRAIN-LIST.md` are missing. |
| 30 plugin settings | Partly. The types and canonicalizers are usable. | Move generation into `src/plugin_settings.c` with an injected registry, and remove the include cycle `settings.c` → `plugin_manifest.h` → `settings.h`. Replace the silent 64-key global table. Registration on brain open from `<plugins_dir>/*/plugin.json` is not written. |

## Plan 25: What must be true and Definition of Done, item by item

Present (P), Missing (M), Wrong (W). State after this review's fixes; items this review fixed are marked *fixed*.

| Item | State | Evidence |
|---|---|---|
| Schema-valid manifest parses | P, *fixed* | hello, log_ids and spec example 02 parse (probe). Before the fix, the schema-open `filter.tags` object refused an unknown field, and a filter `run.timeout`, which the schema refuses, was accepted. Both are fixed, with tests. Still open: a `version` of `1.0`, which JSON Schema treats as integer 1, is refused. |
| Name rule `^[a-z][a-z0-9_]{0,39}$` | P | `plugin_name_ok`, `parse_name`. |
| Hyphen: C-36 message and fix | P | `hyphen_in_the_manifest_name_prints_c36`. The fix now folds a name of any length. It used to be cut at 40 bytes. |
| Setting key `enabled`: C-36 lines | P | `setting_key_enabled_prints_the_reserved_c36_lines`. The code still substitutes the literal `plugin` when the name is invalid, which is invented copy. |
| Unknown field on a closed object: error with pointer, rule, decision message, and a did-you-mean fix | W | The pointer is now RFC 6901 escaped (*fixed*). The message names the field's own path, but the decision example names the object (`plugin.json /filters/0/run: unknown field "proces".`). The fix is `Remove "<field>".`, not `Did you mean "process"?` when one known name is one edit away. |
| Unknown field on an open object: C-35 file line, and the rest parses | M | The parser records `{path, field}`. Nothing builds the C-35 line or its E3B `fix` (`Remove that field, or update remember if the file came from a newer version.`). The DoD test `an unknown root field prints the C-35 file line` does not exist. In plans 21 and 23, `<path>` is the file path, so the line needs the plugin.json path from the caller. |
| Every manifest error in one result | P, *fixed* | Errors were capped silently at 16. Now the list is unbounded: `every_error_comes_back_past_sixteen` (40 errors). Some early `return`s still skip later checks. A missing `name` skips `plugin_version`, `description`, `data_version` and `idle_timeout`. |
| `protocol` ≠ 1 is `plugin_protocol_unsupported` with R25-1 `message` and `fix`, and `detail.supported` `[1]` | W | The code prints the old R2.4 example (`protocol 2 isn't supported by remember 0.2.0 (supports 1).`, `Upgrade remember, or use a plugin build for protocol 1.`). R25-1 is `plugin.json /protocol: "<name>" was written for plugin protocol <n>, and this remember reads protocol <range>.` / `Update remember, or install an older version of "<name>".` `PluginError` has no `detail.supported`. |
| Defaults: budget 800ms, grace 10s, priority 500, process once, origins `["local"]` | P | The code is right. The hello test asserts budget, grace and priority, but not process or origins. |
| Grace: `0ms` invalid, `1ms` and `30s` parse, `31s` invalid | P (code), M (tests) | Only `0ms` is tested. |
| Budget: 1ms..30s; `detail.path` and `detail.rule` `budget_range` | W | The range logic is right. The rule is `R2.13`, not `budget_range`, and the message is unquoted copy. The plan's `/entries/<i>/budget` is a plan defect: no `entries` member exists, and `decision:plugin-manifest-errors` requires a pointer into plugin.json. The code's `/filters/<i>/budget` follows the decision, and the plan text should change. |
| priority, budget and grace come from the manifest only | P | No settings read. |
| `specs/PLUGIN-MANIFEST.md` | M | Not written. |
| Decisions `state:implemented` | M | Correctly not set. |
| Gate passes, and the notes record mutants | M | The WIP gate is red (10 tests, plan 26 code). The plan has no notes. |
| `tests/gate-suites` has `plugins` | P | |
| Branch rule: diff vs `origin/main` lists only the five allowed paths | W | The WIP touches 27 files on top of the unmerged plans 22 and 23. These are in nobody's PR: 8 error codes and 19 warning codes added to `diag.c`/`diag.h`/`tests/test_errors.c` (`wrong_bin`, `plugin_run_forbidden`, ... from the deleted plan), `output_string_list_data`, `output_removed_count_data`, and the help lines in `remember_app.c`. |
| Review point: prints no unquoted sentence | W | About 40 messages and fixes are the coder's own wording ("is required.", "has the wrong type.", "isn't a valid name.", "must be a duration.", "has more entries than remember can hold.", ...). See grill G1. |
| Review point: no process, trust or outbox | P | |
| Copy quoted by the plan: C-35, C-36, R25-1 | C-36 P, C-35 M, R25-1 W | Covered above. |

Test names: none of the DoD test names exist. The coder's names differ, and `structural_refusals_are_manifest_invalid` is one loop over 11 documents that asserts only `nerrors > 0`. That breaks the "one behavior per test" and "no loops" rules of `quality:test-the-contract`.

## Security audit (lens A) and the exploit finder

Each hole below has a test in this commit that exploited it before the fix (red, or a hang), and a mutant of the fix that turns it red again.

| # | Attack | Impact before | Fix | Test | Mutant |
|---|---|---|---|---|---|
| X1 | `"name":"wake\u0000-evil"`, `"command":["/bin/echo\u0000; rm -rf ~"]` | Silent truncation. The manifest parses as `wake` and `/bin/echo`, so what a reviewer reads in the file is not what runs or what gets hashed | `json_string` refuses an embedded NUL | `manifest_refuses_a_nul_inside_the_plugin_name`, `..._a_command_argument` | M1 |
| X2 | `{"protocol\u0000x":2,"protocol":1}` | `strcmp` matched the NUL key as `protocol` (field aliasing) | `key_is` compares the exact bytes | `a_key_with_a_nul_is_not_the_field_it_starts_with` | M2 |
| X3 | Repeated keys: `"protocol":1,"protocol":2`, or two `permissions` objects | First-wins here, last-wins in Python and most validators. A reviewed manifest and the run manifest differ (parser differential) | Every object goes through `check_members`, which refuses a repeated key. A sort keeps a hostile object with many keys at O(n log n) | `manifest_refuses_a_repeated_protocol`, `manifest_refuses_repeated_permissions` | M3 |
| X4 | `"working_directory":"../../.."` on an action | A path field that is in no schema or spec was stored silently. It is not even the C-35 warning | Removed. It is now an unknown field on an open object | `working_directory_is_an_unknown_action_field` | M8 |
| X5 | A filter `run.timeout` | Accepted. The schema's `filter_run` is closed without `timeout` | A separate closed field list for filter run | `filter_run_timeout_is_an_unknown_closed_field` | M5 |
| X6 | Unknown key `a/b~c` | `detail.path` `/actions/0/run/a/b~c` points at the wrong member | RFC 6901 escaping (`~0`, `~1`) | `unknown_field_pointer_escapes_slash_and_tilde` | M6 |
| X7 | A 300-byte unknown key | The pointer was cut to 79 bytes, the warning field to 40, and the message to 239, all silently (`standard:c`: a sentence that holds a caller value does not fit a fixed buffer) | `PluginError` and `PluginUnknown` hold heap strings sized by `vsnprintf` | `a_long_unknown_field_keeps_its_whole_name_and_pointer` | — |
| X8 | 40 errors in one file | Only 16 came back, with no sign of the rest | Unbounded error and warning lists | `every_error_comes_back_past_sixteen` | M14 |
| X9 | A brains.json row whose `path` holds `\u0000` | Truncated path | `take_string` refuses an embedded NUL | `brain_list_refuses_a_nul_inside_a_path` | M10 |
| X10 | A symlink planted at `brains.json.lock` | `open(O_CREAT)` followed it and created the target | `O_NOFOLLOW` (the Darwin shim moved to `fileio.h`, one copy) | `brain_list_lock_does_not_follow_a_symlink` | M11 |
| X11 | A FIFO at a listed brain path, same `brain_id` | `sqlite3_open_v2` blocked forever, so every `remember` open of that brain hung (the test suite hung, rc 124) | `store_path_has_brain_id` accepts only a regular file | `a_listed_fifo_is_not_a_brain_and_does_not_block` | M12 |
| X12 | `"path":"/tmp/x\u001b[2J\ny"` in brains.json | `remember brain list` printed raw ESC and newline (terminal injection, a fake row) | `output_text_human` masks C0, DEL and C1 | `brain_list_masks_control_bytes_in_a_listed_path` | M13 |
| X13 | A schema-open `range` with an unknown field | No warning; `range` was never checked | `range` goes through `check_members` (open) | `unknown_field_in_a_setting_range_is_a_warning` | M7 |
| X14 | Schema-open `tags` with an unknown field | Refused a schema-valid manifest | `tags` is open | `unknown_field_in_open_tags_is_a_warning` | M4 |
| X15 | Two persistent entries with different commands | `detail.path` `/run/command` does not exist in the document | The pointer names the second entry: `/filters/0/run/command` | `a_second_persistent_command_points_at_its_own_entry` | M9 |

OOM: `plugin_manifest_survives_each_allocation_failure` (store binary, shared malloc hook) fails each allocation of a six-error manifest in turn. Each failure returns `PLUGIN_PARSE_OOM` with `*out == NULL`, and the last run returns the full result.

Mutation pass on this review's own guards: M1–M14 all red. Mutants were built fresh each time; an earlier run reused stale objects because the restored file kept its old mtime, and was redone with `touch`. M14 (capacity check) crashes under ASan rather than changing a value. It is a capacity guard, so a crash is its only failure mode.

Probed and not a hole: nesting past 64 (`jsonread` refuses it), a 23-digit `data_version` (refused), `1e0` and `-0` for `protocol` (refused as unsupported), invalid UTF-8 (refused by `jsonread`), and `command` is an argv run without a shell (R2.8), so shell metacharacters are inert.

Left open as threat-model calls (grill): a relative `command[0]` with `..` leaves the hashed plugin folder (G4). A corrupt or over-cap brains.json silently turns off recording and copy detection on every open (G5). Neither plugin.json (the plan 33 reader) nor brains.json (`fileio_read_all`, "no size cap") has a size cap, so the whole file is read into memory. Residual: `stat` then `sqlite3_open_v2` on a listed path is check-then-use. An attacker who can swap that file can already replace the brain itself, so this review does not treat it as a new hole.

Every raw writer of a crossing field (standard:coding 4): a manifest key, name and value are echoed into `PluginError` and `PluginUnknown` strings raw, and the future printer (plan 33 `plugin add`) must mask C0, DEL and C1 the way `output_text_human` does. In brains.json, `path` is now masked in `brain list` and goes through `output_json_string` in JSON. `brain_id` and `added_at` are never printed in plain output, and the C-38 line prints `real_path` (from `realpath`, not from the file) and the minted id.

## Simplification (lens S)

| # | Candidate | Lines saved | Status |
|---|---|---|---|
| S1 | The `bool *repeated` out-param on `member_value`, threaded through 20 call sites and three per-field "is repeated" branches, which caught only `name` and `command`. One duplicate pass in `check_members` covers every object | about 35 | Done (it is also the X3 fix) |
| S2 | `setting_type_of`: a 20-line `strcmp` chain beside a parallel name list becomes one `{name, type}` table | about 14 | Done |
| S3 | Three identical "default outside the range" branches in `parse_setting_range` become one `measure_text` plus one comparison | about 18 | Done |
| S4 | `CHECK_MEMBERS` replaces 11 two-line `sizeof(x)/sizeof(x[0])` calls | about 11 | Done |
| S5 | `text_has_hyphen` and `underscore_copy`: a one-caller wrapper of `strchr` and a fixed-cap copy | about 20 | Done |
| S6 | The registry (`GenSlot`, `g_slots`, `rebind_slot`, `ensure_builtin`, `plugin_registry_*`, `plugin_generated_*`) is about 190 lines of plan 30 code in the plan 25 module, plus the include cycle with `settings.c` | about 190 out of plan 25 | Must-change for the cut (plan 30 already names `src/plugin_settings.c`) |
| S7 | Tests: `parse_text` plus manual `plugin_manifest_parse` blocks in 8 tests become `given_parsed` (added here), and the 11-document loop splits into named tests | about 30 | For the plan 25 coder |
| S8 | `brain_missing_message` has no caller | — | Plan 26 needs it for `brain list` C-01; wire it, don't delete it |
| S9 | `vfmt_alloc`/`fmt_alloc` in `plugin_manifest.c` repeat `fmt_valloc`/`fmt_alloc` in `commands_common.c`. That one sits in the CLI layer (only `cmd_*` include it), so the parser keeps its own copy for now | about 25 | Move both to one text module when a third caller appears (`ponytail:` note in the code) |

Net: `plugin_manifest.c` grew from 1599 to about 1770 lines. The heap formatter, the pointer escaping, the sorted duplicate check and the free cost about 230 lines, and S1–S5 removed about 100. S6 alone takes the module below its original size.

## Each module against its plan's decisions

- `decision:2026-10-22-m-17`: names follow the rule, and a hyphen is refused, not rewritten. Held.
- `decision:plugin-manifest-errors`: pointer and rule held. The message shape of the example and the did-you-mean fix were missed. All errors at once was broken (cap 16) and is fixed.
- `decision:2026-10-22-m-24` / `plugins-budget-defaults` / `2026-11-11-manifest-budget-range`: ranges and defaults held. The rule id `budget_range` and the quoted copy were missed.
- `decision:s-06`: no settings read. Held.
- `decision:g-11`: origins default `["local"]`. Held.
- `decision:plugins-process-kinds`: filters must be persistent and actions default to once. Held. The filter run schema was not closed (X5), now fixed.
- `decision:2026-11-12-copy-batch-final` (R25-1): **contradicted** (old sentence).
- `decision:2026-11-12-e3-warnings-have-fix-field`: **contradicted** for `unknown_field` (C-35), `brain_id_cloned` and `brain_missing`. No `fix` field anywhere.
- `decision:2026-11-11-plan25-branch`: the WIP cannot be cut as written (S6, the jsonread dependency, the diag codes).
- Plan 26: `decision:g-01` and `decision:2026-11-11-brains-json-data-dir` **contradicted** (brains.json follows `REMEMBER_USER_DB`). `decision:2026-11-11-brains-json-format`: format, realpath and mode held. The temp name is `brains.json.brains-<hex>`, not `brains.json.tmp`. Under the lock, unlinking a stale `.tmp` and then `O_EXCL` makes the decision's name safe. `decision:g2-05` copy-vs-move held. `decision:2026-11-11-brain-command-names` held.
- Plan 30: `decision:2026-11-11-plugin-enabled-bool`: JSON `true`/`false` held, and `yes` is refused. The type is named `SETTING_BOOLEAN`, not the plan's `SETTING_TYPE_BOOL`. The global table holds 64 generated keys. A fourth plugin with 16 settings registers nothing and `plugin_registry_add` returns false, which callers ignore (probed: count stays 54). A re-add of an existing plugin drops its keys before the capacity check, so a failure loses them. `canon_integer` treats `min == max == 0` as "no range", so a manifest range `0..0` may be unbounded. The probe was inconclusive: `setting_prepare` returned `SETTING_ERR_STORE` with no store. The plan 30 coder must test it.

HEALTH: `subject:plugins` and `subject:plugins-and-hooks` have no decision without a state.

## Gate (local, CI flags: Debug, ASan+UBSan, `REMEMBER_TEST_VFS=ON`)

- Parent f72a8ce (plan 23 tip): 1110 run, 0 failed.
- WIP d8a63f9: 1124 run, **10 failed**: `envelope_brain_new_id_replaces_only_the_brain_id`, `envelope_fixed_ids_make_replies_predictable`, `export_csv_every_bin`, `export_json_default_is_live_only`, `export_json_every_bin_empty_settings`, `export_md_folder_every_bin`, `export_md_force_survives_a_crash`, `export_md_live_only_keeps_three_folders`, `export_settings_tombstone_matches_example`, `views_survive_memory_store_and_write_faults`. Cause: `open_store` runs `brain_note_open` on every open. It mints a UUID each time, which shifts the fixed-id sequence, writes `brains.json` and `brains.json.lock` beside the test's `user.db` (the export folder listings), and adds writes under fault injection. This is plan 26 code.
- This commit: 1141 run, the same 10 failures and no new ones. `remember_store_tests`: 522 run, 0 failed.
- `lint-all.sh` (CI=true, scan-build, IWYU off), stage by stage:

  | Stage | Parent f72a8ce | This commit | Whose |
  |---|---|---|---|
  | format | FAIL | FAIL | Pre-existing files only. Every file this review touched passes `clang-format --dry-run` |
  | boundaries (sqlite, diag, sha256, utf8proc, shell, mkdtemp) | PASS | PASS | |
  | cppcheck src / tests | FAIL / FAIL | FAIL / FAIL | Plan 23 (`jsonread.c`, `fileio.c`, `import_read.c`) and the WIP (`settings.c`, `cmd_settings.c`, `brain_note.c`, a `plugin_manifest.c` scope nit at the text buffer, `test_plugins.c` `still_there`). This review's own hits are fixed |
  | gcc -fanalyzer | PASS | PASS | The WIP failed it on `flock` (BSD, hidden under `_POSIX_C_SOURCE`). It now uses a POSIX `fcntl` record lock |
  | clang-tidy | FAIL | FAIL | Plan 23 (`import_read`, `fileio.c`, `cmd_import`) and the WIP (`brain_note.c`, `settings.h` include-cleaner, `brains.c`, `plugin_manifest.c` magic numbers, globals, cognitive complexity, `cert-err33-c` on `snprintf`). The lines this review added are clean: it fixed the short `ap` names, the uninitialised `va_list`s (with the same NOLINT as `commands_common.c`), the grow constant, the `memcpy` without a terminator, and the bool ternaries. `plugin_manifest.c` has 7 implicit-bool hits left, against 8 in the WIP |
  | scan-build | PASS | PASS | |

  A green lint needs plan 23's own fixes first. The WIP's leftovers belong to whoever cuts plans 25, 26 and 30 from it.
- Not run: `check-coverage.sh`, `ci-linux.sh` in Docker, `leaks-macos`, `validate_plugin_spec.py` and `spec-drift.sh`. They gate a PR, and none is opened.

## Grill (Itay answered on 2026-11-12; filed as `state:accepted`)

- G1 A, `decision:2026-11-12-plugin-manifest-copy-r25-2`: Story Weaver drafts copy item R25-2 for every unquoted schema-violation message and fix before plan 25 resumes.
- G2 A, `decision:2026-11-12-manifest-version-unsupported`: a `version` other than 1 is `plugin_protocol_unsupported` with a new line in the R25-1 shape.
- G4 A, `decision:2026-11-12-plugin-command-no-dotdot`: a relative `command[0]` with a `..` segment is `plugin_manifest_invalid`, and absolute paths stay allowed. Not built here, because its sentence comes from R25-2.
- G5 A, `decision:2026-11-12-brains-json-unreadable-warns`: an unreadable brains.json warns on each read-write open (new copy, with a fix), keeps the exit code, and leaves the file alone. The 128-row cap goes, and a size cap bounds the read. This is plan 26 work.

Plan 25 cannot resume until R25-2 and the G2 line exist (Story Weaver). Add both decision keys to the plan's Source list, and change its Needs line to name plan 23.

## Grade: the WIP coder (implemented the deleted plan 25-plugins-and-hooks)

**4/10.** Strengths: a hand-written parser with no new library, as the plan asks. Defaults and ranges are right. The C-36 lines are word for word. Copy-vs-move logic is correct. The temp file plus rename is under a lock with 0600 mode, and the store open is read-only.

Misses: R25-1, E3B `fix` and `budget_range` not applied. About 40 sentences no plan quotes. Silent caps (16 errors, 64 keys, 128 brains, 79-byte pointers). NUL truncation and duplicate keys at a trust boundary. A path field (`working_directory`) the spec does not have. Schema drift (filter `timeout`, closed `tags`). A fake pointer `/run/command`. A blocking FIFO open. Raw control bytes on a terminal. A red gate left on the branch. No spec, no notes, no mutants. Loop tests that assert only `nerrors > 0`. Tests that leave `/tmp` folders behind.

Paste-ready pointers (gaps `standard:coding` does not already state):
1. Before you code against a plan file, check that it is still on `origin/main`. A deleted plan is not a spec.
2. A parser at a trust boundary refuses duplicate keys and embedded NUL in every string and key. First-wins lookups make a parser differential.
3. Diff your known-field lists against the schema's `additionalProperties` and `required`, object by object. A field the schema lacks is not "known".
4. A silent cap on reported errors breaks "report every error". Size lists to the input or name the overflow.
5. A path read from a user-editable file is opened only after it is proven a regular file. A FIFO hangs every caller.

Previous reviewer: none (no in-session review was run).
