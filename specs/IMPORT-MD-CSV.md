# Import: Markdown, CSV and `--from-db`

`remember import --from-md PATH | --from-csv PATH [--origin LABEL]`, and how `--from-db` memories merge. The rules for JSON, settings and the merge itself are in [plan 23](../implementation-plans/23-import-formats.md) and [SETTINGS.md](SETTINGS.md); this spec is what plan 23a built. Keys: `decision:g2-16`, `decision:r3-00b`, `decision:plan23-import-csv-formula-unescape`, `decision:plan23-review-g1-md-csv-to-23a`, `decision:plan23-review-g2-from-db-actors`, `decision:plan23-review-g3-nul-is-import-parse`, `decision:plan23-review-g4-shape-is-import-parse`, `decision:plan23-review-g6-normalize-keys-tags`.

A pick that no decision makes is marked **no decision** below. Itay answered the plan's open questions on 2026-12-17, 2026-12-20, 2026-12-22 and 2026-12-27; every answer is built.

## One reader family, one merge

Each reader fills one `ImportDoc` (memories, links, the settings document). `store_import_doc` writes it: the same merge as `--from-json` (E7.2 equality, `key_clash`, keyless tag union, JE-5.1 link bumps, `updated_by` `{import, null}`, the file's `created_by`). Import never reads or writes the sidecar and never changes the device id. A bad record is listed in `errors[]` and the good records commit. A whole-file failure is exit 1 `import_parse` and the brain is unchanged.

Keys and tags are stored normalized, a NUL is refused, and the `id` is lowercased, as for JSON (`decision:plan23-review-g6-normalize-keys-tags`, `decision:plan23-review-g3-nul-is-import-parse`).

## `--from-csv`

(`decision:g2-16`, `decision:r3-00b`, `decision:plan23-import-csv-formula-unescape`)

- The header must be exactly the JE-8.3 header: `id,key,body,tags,created_by,updated_by,created_at,updated_at,expires_at,deleted_at,bin,version_vector,links`. A file with `sync_id` in the header, any other header, or no header is `import_parse`. No old-name reader.
- A BOM is accepted and not required. CRLF and LF both end a row (P10). Cells are RFC 4180: a `"` quotes, `""` is a quote, a quoted cell may hold commas and line breaks.
- From every cell that starts with `'`, exactly one leading `'` is removed before anything else reads the cell. An empty cell means absent (D31). `updated_by` and `bin` are read and ignored.
- `tags`, `created_by`, `version_vector` and `links` are JSON text. `links` is the memory's own links; each link's `from` is the row's `id` whatever the object says. A row with links and no `id` gets `invalid link` for each link.
- A row with another number of cells than the header is a bad record `column count does not match the header`; `errors[].line` is the physical line where the row starts (the header is line 1); `file` is the CSV's basename.
- A NUL anywhere in the file, or a `\u0000` escape in a JSON cell, is `import_parse`.
- Settings: `<CSV name without .csv>.settings.json` in the same folder, and no other name (`brain.csv` reads `brain.settings.json`; a `settings.json` beside it is not read). Absent: no settings row. Present and not a `remember-settings-export` document: exit 1 `import_parse`, message `"<path>" isn't a remember settings file.`, fix `Fix the settings file, then try again.` (`<path>` is the settings file's path, as in the next sentence; Story Weaver, item 1). Present and unreadable, or not checkable (the folder can be listed but not searched): exit 1 `import_parse`, `can't read "<path>": <reason>.`, naming that file.

**No decision:** quoting that RFC 4180 refuses (a quote in an unquoted cell, text after a closing quote, an unterminated quote, a blank line) is read leniently, and ends as the column-count error when it swallows rows. A JSON cell that is not JSON gives the field's own message. A CSV name without `.csv` reads `<name>.settings.json`. Invalid UTF-8 in a body makes the record bad with `invalid UTF-8 in body`, add's sentence (R1 B); invalid UTF-8 in the `key` or `tags` cell makes it bad with `invalid key or tag`.

## `--from-md`

(`decision:g2-16`, `decision:r3-00b`, `decision:plan23-review-g1-md-csv-to-23a`)

- The folder holds `memories/`, `expired/` and `deleted/`: when any exists as a real folder, only the entries directly inside the ones that exist are read, in that order, each in name order. A bin folder that is a symlink counts as missing and is never followed (R5 B). Otherwise the entries directly in the folder are read. No recursion. `README.txt`, `manifest.json` and every other file beside the bin folders are ignored. `settings.json` in the folder itself is the settings document, never a memory.
- Any entry that can be opened and read as text is a memory: no check of the name or the extension (`decision:2026-12-22-markdown-import-any-readable-entry`). Dot files are left out without a word (`decision:2026-12-22-unified-read-rules`, item 4). A symlink (never followed), a folder, a device file or a socket is not read, and neither is a file that is not valid UTF-8 and has no NUL byte (a binary file, a Latin-1 file): one warning `import_entry_skipped` for each, with `detail` `{entry, reason}`, `entry` the path inside the folder and `reason` `symlink`, `directory`, `device` (a device file, a socket, or an entry that vanished before its type was checked, which has no file type left to name; `decision:2026-12-23-pr96-socket-reason-device`) or `not_text` (`decision:2026-12-23-pr96-non-utf8-skip-with-warning`). A skipped file is not a bad record and is not counted in `skipped` or `errors`; the other files import. A file with a NUL byte is still `import_parse` for the whole import. This applies to folder entries only: a CSV row with invalid UTF-8 is still the bad record `invalid UTF-8 in body`. The import still succeeds and the exit code stays 0, or 4 under `--strict`, like any warning. An entry or a bin folder that exists but cannot be read or checked (no permission, a folder that can be listed but not searched, an I/O error) fails the whole import: exit 1 `import_parse`, the message `can't read "<path>": <reason>.` as for an unreadable settings file, and the brain is unchanged. It is never skipped, so a permission problem is not hidden (`decision:2026-12-28-pr96-import-spec-holes`, 1A). A FIFO is read as a stream: the reader waits for a writer that is slow, with no timeout and no size cap (a writer that holds the pipe open and sends nothing keeps the import waiting, as other command-line tools do; `decision:2026-12-23-pr96-fifo-keep-waiting`), and a FIFO nobody writes to reads as an empty file (`body is empty`).
- One leading UTF-8 BOM (`EF BB BF`) is dropped before anything else reads the file, so it is neither a reason for front matter to be missed nor part of the body (a memory file only: a `settings.json` that starts with a BOM is not a settings file); a second one is body text. A file of only a BOM is an empty file (`body is empty`). (`decision:2026-12-28-pr96-import-spec-holes`, 2A; CSV accepts a BOM as above.)
- Front matter exists only when line 1 is exactly `---` and a later line is exactly `---` (D32). Otherwise the whole file, trimmed, is the body. A body line that is `---` after the closing fence stays in the body.
- Each front-matter line is `<field>: <JSON>`. Fields: `id`, `key`, `tags`, `created_by`, `created_at`, `updated_at`, `expires_at`, `deleted_at`, `version_vector`, `links`; `updated_by` and `remember_export` are known and ignored. A repeated known field, a line of another shape, or a value that is not JSON is the bad record `invalid front matter`, at that line.
- A bad record's `errors[].line` is the front-matter line of the field at fault (`id is not a UUID` at the `id` line, `invalid timestamp` at the timestamp's line, `duplicate id` at the repeat's `id` line; `invalid front matter` at its own line, above). A bad record with no single field at fault (`body is empty`) is line 1. A whole-file failure (a NUL, an unreadable entry) is not an `errors[]` item: it is the exit 1 `import_parse` above. `file` is the path relative to the folder (`memories/x--abc.md`). A link's line is the `links:` line.
- `links` objects get `from` equal to the file's `id`, whatever the object says. A file with links and no `id` gets `invalid link` for each. A link object with a repeated member is `duplicate field`.
- A NUL in any file, or a `\u0000` escape in a front-matter value, is `import_parse` for the whole import.
- `conflicts.origin` is the folder's name (trailing slashes ignored), or `--origin`.

**No decision:** an unknown front-matter field gives the `unknown_field` warning (once) and the file still imports. CRLF files have no front matter (D32 read literally). The version in `remember_export:` is not checked. A settings file that is no settings document reads as for CSV.

The wording of `import_entry_skipped` is approved (COPY-PENDING.md). Still to come with the unified reader (`plan:remember:unified-read`): a single Markdown file as the source and `-` for stdin. The wording of `device` (`not a file, folder, or symlink that remember can import`, also for a socket or a vanished entry) and of `not_text` (`not text that remember can read`) is approved (`decision:2026-12-24-pr96-not-text-wording`).

## `--from-db`

(`decision:plan23-review-g2-from-db-actors`)

A source row that passes the field checks (the `rejected` list and its field order are unchanged) becomes one `ImportMemory` and goes through the same merge as a file record. A row whose E7.2 fields equal the local row's is `unchanged`, also when its version vector is ahead; `expires_at` counts in that equality. The local row then takes the pairwise maximum of the two version vectors, for every format (plan 23a question items 14 and R3, answered 2026-12-17), so a later local edit is not concurrent with what the other brain already knew. Links, prefixes and settings are as before.
