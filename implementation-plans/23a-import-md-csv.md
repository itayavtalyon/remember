# 23a — Import Markdown and CSV, and one `--from-db` merge

## Goal

Build the two file readers plan 23 left out, and route `--from-db` memories through the file merge.

```
remember import --from-md PATH | --from-csv PATH [--origin LABEL]
```

## Status

Split from plan 23 by Itay on 2026-11-12 (`decision:plan23-review-g1-md-csv-to-23a`). Until this plan lands, `--from-md` and `--from-csv` exit 1 `usage` with `--from-md is not implemented yet` (or `--from-csv is not implemented yet`), the same as at plan 23's merge.

When this plan's review passes, set `decision:g2-16`, `decision:r3-00b`, `decision:plan23-import-csv-formula-unescape` and `decision:plan23-review-g1-md-csv-to-23a` to `state:implemented`.

## Source of truth

[Plan 23](23-import-formats.md) holds the rules. This plan only builds them. Read these parts of plan 23 first:

- Context: settings beside each format (`settings.json` in the Markdown folder, `<CSV file name>.settings.json` beside the CSV; `brain.csv` reads `brain.csv.settings.json`), the `errors[]` file and line rules for CSV and Markdown, the bad-record messages `column count does not match the header`, `invalid front matter`, `duplicate field`, D31 (an empty cell means absent), D32 (front matter), P8, P10 (BOM and CRLF).
- Whole-file failures: a CSV header that is not the JE-8.3 header is `import_parse`.
- Must-pass tests: `sidecar` and `settings` for Markdown and CSV, and plan 23 verification 3 (a CSV with `sync_id` in the header is `import_parse`).

Also in force:

- `decision:plan23-import-csv-formula-unescape`: strip exactly one leading `'` from a CSV cell before any other parsing of it.
- `decision:plan23-review-g3-nul-is-import-parse`, `decision:plan23-review-g4-shape-is-import-parse` and `decision:plan23-review-g6-normalize-keys-tags` apply to the JSON format: a NUL in any JSON value is `import_parse` (for Markdown and CSV a NUL makes that record bad, `decision:2026-12-30-pr96-nul-makes-the-record-bad`), and keys and tags are stored normalized.
- `decision:plan23-review-g2-from-db-actors`: move `--from-db` memories onto the `ImportMemory` merge (`import_doc_*` in `src/store_sqlite.c`). Then one merge function serves every format. Keep the `rejected` list and its field order for `--from-db`.

## Stages

1. CSV reader into `ImportDoc`: header check, BOM, CRLF and LF, quoted cells, the formula unescape, the column count message, and the settings file beside the CSV.
2. Markdown folder reader into `ImportDoc`: front matter (D32), `invalid front matter`, `duplicate field`, links with `from` equal to the file's id, `settings.json`.
3. `--from-db` memories through the file merge. Delete `import_one_entry` and its helpers once nothing calls them.

Each stage ends with an exploit pass (hostile files) and a mutation pass, the same as plan 23's whole-plan review.

## Decisions after the first draft

Itay answered the plan's open questions (the plan 23a question record, 2026-12-17, 2026-12-20, 2026-12-22). Each is built and tested:

- Item 1 B: a settings file beside a Markdown or CSV import that is no settings document is `import_parse` with `"<path>" isn't a remember settings file.` and the fix `Fix the settings file, then try again.` (Story Weaver, 2026-12-20). The JSON `settings` member keeps its own sentence.
- Item 5 A, changed on 2026-12-30 (`decision:2026-12-30-pr96-nul-makes-the-record-bad`): a NUL in a Markdown file or a CSV row makes that record bad and the rest import; in a settings file or the CSV header it is still `import_parse`.
- Itay, 2026-12-27 (`decision:2026-12-28-pr96-import-spec-holes`): 1A, an unreadable entry or bin folder fails the whole import (`import_parse`, as written in the spec). 2A, one leading UTF-8 BOM is dropped from a Markdown file before its front matter is looked for.
- Items 14 and R3 B: an identical `--from-db` or file row is `unchanged` and the local row takes the pairwise maximum of the two version vectors, for every format.
- R1 B: invalid UTF-8 in a body is the bad record `invalid UTF-8 in body` (CSV and JSON). A Markdown file with invalid UTF-8 is skipped with a warning instead (`decision:2026-12-23-pr96-non-utf8-skip-with-warning`).
- R2 A: the JSON writer writes a byte that is not UTF-8 as U+FFFD, so `--json` stays valid.
- R5 B: a bin folder that is a symlink counts as missing.
- R6 A: the export crash with no links was fixed with PR #95 (`write_own_links` guards `NULL + 0`); no separate PR.
- Item 9, changed on 2026-12-22 (`decision:2026-12-22-markdown-import-any-readable-entry`): any entry that can be read as text is a memory. Symlinks (never followed), folders, devices and sockets are skipped with the warning `import_entry_skipped`, `detail` `{entry, reason}`. A FIFO is read as a stream. A file that is not valid UTF-8 and has no NUL byte is skipped the same way, reason `not_text`, and is not a bad record (`decision:2026-12-23-pr96-non-utf8-skip-with-warning`); a socket has reason `device`, and there is no `other` reason (`decision:2026-12-23-pr96-socket-reason-device`). Dot files are left out (`decision:2026-12-22-unified-read-rules`). The warning's wording is approved (Story Weaver, `decision:2026-12-22-pr96-skipped-entry-wording`).
- Item 17: README line 96 has Story Weaver's copy.
- Items 2-4, 6-13 and 15 stay as built. Item 11 (a repeated member inside `created_by` or `version_vector`) is not built.

Left for `plan:remember:unified-read`, which unifies every reader: a single Markdown file as the source, `-` for stdin, and refusing symlinks in the typed path and the sidecar files.

Item 16 (set the four decisions to `state:implemented`) waits for the review to pass.

CSV sidecar names (`decision:2026-12-24-export-sidecar-names-keep-extension`): `--from-csv` reads `<CSV file name>.settings.json`. An old-style name (last extension stripped) is never read, and it is refused loudly unless the CSV has its current manifest beside it.
