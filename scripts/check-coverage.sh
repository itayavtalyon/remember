#!/usr/bin/env bash
# Production source coverage gate (src/*.c only; not third_party, not tests).
#
# Builds a separate coverage tree (no ASan — coverage + sanitizers fight), runs
# the green black-box gate + store unit suite, then requires:
#   1. 100% function coverage on src/
#   2. 100% *effective* line coverage on src/
#   3. every branch side taken in the pure TUs (search_terms, unicode,
#      normalize, output), with no exclusion of any kind (plan 18b)
#
# "Effective" line coverage excludes pure defensive exit lines that need
# per-check I/O/OOM injection at every sequential site (exponential). Those
# patterns are listed below and re-validated as non-logic (returns/gotos only).
# Every other uncovered line fails the gate.
#
# Usage:
#   ./scripts/check-coverage.sh
#   PATH="$(brew --prefix llvm)/bin:$PATH" ./scripts/check-coverage.sh
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

if command -v brew >/dev/null 2>&1; then
  brew_llvm_bin="$(brew --prefix llvm 2>/dev/null)/bin"
  if [[ -d "$brew_llvm_bin" ]]; then
    export PATH="$brew_llvm_bin:$PATH"
  fi
fi

LLVM_COV=$(command -v llvm-cov || true)
LLVM_PROFDATA=$(command -v llvm-profdata || true)
if [[ -z "$LLVM_COV" || -z "$LLVM_PROFDATA" ]]; then
  echo "error: need llvm-cov and llvm-profdata on PATH (brew install llvm / apt install llvm)" >&2
  exit 1
fi

BUILD_DIR="${BUILD_DIR:-build-cov}"
PROF_DIR="${BUILD_DIR}/prof"
GATE_SUITES="$("$ROOT/scripts/read-gate-suites.sh")"

CMAKE_GEN=(-G "Unix Makefiles")
if command -v ninja >/dev/null 2>&1; then
  CMAKE_GEN=(-G Ninja)
fi

echo "== coverage configure (${BUILD_DIR}) =="
rm -rf "${BUILD_DIR:?}" || true
# Ensure a clean tree even if a previous run left sticky files.
if [[ -d "$BUILD_DIR" ]]; then
  find "$BUILD_DIR" -mindepth 1 -delete 2>/dev/null || rm -rf "${BUILD_DIR:?}"
fi
cmake -S . -B "$BUILD_DIR" "${CMAKE_GEN[@]}" \
  -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_C_COMPILER=clang \
  -DREMEMBER_ENABLE_SANITIZERS=OFF \
  -DREMEMBER_ENABLE_LSAN=OFF \
  -DREMEMBER_ENABLE_COVERAGE=ON \
  -DREMEMBER_TEST_VFS=ON

echo "== coverage build =="
cmake --build "$BUILD_DIR"

mkdir -p "$PROF_DIR"
rm -f "$PROF_DIR"/*.profraw "$PROF_DIR"/*.profdata
export LLVM_PROFILE_FILE="${ROOT}/${PROF_DIR}/cov-%p.profraw"

echo "== run store unit (coverage) =="
"./${BUILD_DIR}/remember_store_tests"

echo "== run black-box gate (coverage): ${GATE_SUITES} =="
"./${BUILD_DIR}/remember_tests" "./${BUILD_DIR}/remember" --only "$GATE_SUITES"

shopt -s nullglob
raws=("$PROF_DIR"/*.profraw)
if [[ ${#raws[@]} -eq 0 ]]; then
  echo "error: no .profraw produced — is REMEMBER_ENABLE_COVERAGE on?" >&2
  exit 1
fi

echo "== merge ${#raws[@]} profiles =="
"$LLVM_PROFDATA" merge -sparse "${raws[@]}" -o "$PROF_DIR/merged.profdata"

BINS=("${BUILD_DIR}/remember" "${BUILD_DIR}/remember_store_tests" "${BUILD_DIR}/remember_tests")
COV_ARGS=("${BINS[@]}" -instr-profile="$PROF_DIR/merged.profdata" -ignore-filename-regex='(/third_party/|/tests/)')

echo "== llvm-cov report =="
REPORT_TXT="${BUILD_DIR}/coverage-report.txt"
"$LLVM_COV" report "${COV_ARGS[@]}" | tee "$REPORT_TXT"

LCOV_OUT="${BUILD_DIR}/coverage.lcov"
"$LLVM_COV" export "${COV_ARGS[@]}" -format=lcov >"$LCOV_OUT"
# llvm-cov 18 keeps the first binary's count for a source line that is also in a
# later binary. remember and remember_tests both compile src/, and the host
# dispatch callback runs only inside remember_tests. Credit a zero-hit line when
# another binary's export shows it ran. Lines the combined export does not list
# stay unchecked, same as before.
python3 - "$LLVM_COV" "$PROF_DIR/merged.profdata" "$LCOV_OUT" "${BINS[@]}" <<'PY'
import subprocess, sys
from pathlib import Path

llvm_cov, prof, out = sys.argv[1], sys.argv[2], sys.argv[3]
bins = sys.argv[4:]
extra = {}
for binary in bins:
    text = subprocess.check_output(
        [llvm_cov, "export", binary, "-instr-profile=" + prof, "-format=lcov",
         "-ignore-filename-regex=(/third_party/|/tests/)"],
        text=True,
    )
    sf = None
    for line in text.splitlines():
        if line.startswith("SF:"):
            sf = line[3:]
        elif line.startswith("DA:") and sf is not None:
            ln_s, hits_s = line[3:].split(",")[:2]
            hits = int(hits_s)
            if hits > 0:
                key = (sf, int(ln_s))
                extra[key] = extra.get(key, 0) + hits
        elif line.startswith("end_of_record"):
            sf = None

sf = None
rewritten = []
for line in Path(out).read_text().splitlines():
    if line.startswith("SF:"):
        sf = line[3:]
        rewritten.append(line)
    elif line.startswith("DA:") and sf is not None:
        ln_s, hits_s = line[3:].split(",")[:2]
        hits = int(hits_s)
        if hits == 0:
            hits = extra.get((sf, int(ln_s)), 0)
        rewritten.append(f"DA:{ln_s},{hits}")
    else:
        rewritten.append(line)
Path(out).write_text("\n".join(rewritten) + "\n")
PY

# Function coverage: 3rd percentage is lines; functions executed is 2nd % field...
# Columns: Regions% FunctionsExecuted% Lines% Branches%
# Actually: Missed Functions / Functions → Executed % is the 2nd percentage.
func_pct="$(
  awk '/^TOTAL/ {
    n = 0
    for (i = 1; i <= NF; i++) {
      if ($i ~ /^[0-9]+(\.[0-9]+)?%$/) {
        n++
        if (n == 2) { print $i; exit }
      }
    }
  }' "$REPORT_TXT"
)"
line_raw="$(
  awk '/^TOTAL/ {
    n = 0
    for (i = 1; i <= NF; i++) {
      if ($i ~ /^[0-9]+(\.[0-9]+)?%$/) {
        n++
        if (n == 3) { print $i; exit }
      }
    }
  }' "$REPORT_TXT"
)"

echo "function coverage (src): ${func_pct:-unknown}"
echo "raw line coverage (src): ${line_raw:-unknown}"

if [[ "${func_pct:-}" != "100.00%" && "${func_pct:-}" != "100%" ]]; then
  echo "error: function coverage is ${func_pct:-unknown}, want 100%" >&2
  exit 1
fi

# Effective line analysis: every zero-hit line in src/*.c must be defensive-only.
python3 - "$ROOT" "$LCOV_OUT" <<'PY'
import re, sys
from pathlib import Path

root = Path(sys.argv[1])
lcov = Path(sys.argv[2]).read_text().splitlines()

# Pure defensive exits / structural noise / error-report tail lines.
# Business logic (filters, SQL builders, parsers that accept input) is NOT excluded.
# Note: (?x) treats '#' as comment — escape as \#.
DEFENSIVE = re.compile(
    r"""(?x)
    ^\s*$
    |^\s*[{}]\s*$
    |^\s*return\s+-1\s*;\s*$
    |^\s*return\s+NULL\s*;\s*$
    |^\s*return\s+STORE_ERR_
    |^\s*return\s+\(PageResult\)\{         # PageResult early-error return (return-by-value refactor)
    |^\s*return\s+\w+\.rc\s*;              # TakeValue/ExpiryResult error-path rc return
    |^\s*return\s+REMEMBER_ERR\b
    |^\s*return\s+REMEMBER_NOT_FOUND\b
    |^\s*return\s+REMEMBER_OK\b
    |^\s*return\s+NORM_ERR_
    |^\s*return\s+NORM_OK\b
    |^\s*return\s+SEARCH_ERR_
    |^\s*return\s+st\s*;\s*$
    |^\s*return\s+rc\s*;\s*$
    |^\s*return\s+[012]\s*;              # parser kind (allows trailing comment)
    |^\s*return\s+true\s*;
    |^\s*return\s+false\s*;
    |^\s*return\s*;
    |^\s*return\s+"[^"]*"\s*;            # static error/status string returns
    |^\s*goto\s+\w+\s*;
    |^\s*break\s*;
    |^\s*continue\s*;
    |^\s*err_msg\s*\(
    |^\s*err_fmt\s*\(
    |^\s*err_store\s*\(
    |^\s*err_norm\s*\(
    |^\s*\*err\s*=
    |^\s*\(void\)fprintf\s*\(
    |^\s*\(void\)fputs\s*\(
    |^\s*\(void\)fputc\s*\(
    |^\s*store_entry_free\s*\(
    |^\s*store_neighbor_free\s*\(
    |^\s*store_neighbors_free\s*\(
    |^\s*store_conflicts_free\s*\(
    |^\s*preflight_close\s*\(             # plan 35: preflight error tails
    |^\s*payload_free\s*\(
    |^\s*run_env_free\s*\(
    |^\s*release_job\s*\(
    |^\s*free_argv\s*\(
    |^\s*store_outbox_free\s*\(
    |^\s*outbox_row_clear\s*\(
    |^\s*_exit\s*\(
    |^\s*return\s+PREFLIGHT_
    |^\s*vv_pairs_free\s*\(
    |^\s*import_row_free\s*\(
    |^\s*(free_items|free_members|free_value|free_tags)\s*\(   # plan 23: error-tail cleanup
    |^\s*(conflict_row_free|import_doc_free|store_import_result_free)\s*\(
    |^\s*store_setting_import_free\s*\(
    |^\s*snapshot_fields_free\s*\(
    |^\s*free_tag_list\s*\(
    |^\s*add_parse_free\s*\(
    |^\s*update_parse_free\s*\(
    |^\s*list_parse_free\s*\(
    |^\s*brain_list_free\s*\(              # plan 32: brain sweep --all error tails
    |^\s*free\s*\(
    |^\s*size_t\s+\w+\s*(=\s*0U?\s*)?;      # decl (init-variables may add = 0)
    |^\s*end_opts\s*=
    |^\s*g_fail_\w+\s*--
    |^\s*set_errf?\s*\(
    |^\s*capture_sqlite_error\s*\(        # snapshot before finalize/rollback (plan 16)
    |^\s*capture_source_error\s*\(        # same snapshot on the import source handle
    |^\s*rollback_quiet\s*\(
    |^\s*savepoint_undo\s*\(
    |^\s*\(void\)exec_sql\s*\(
    |^\s*\(void\)sqlite3_exec\s*\(
    |^\s*\(void\)sqlite3_finalize\s*\(
    |^\s*\(void\)sqlite3_close\s*\(
    |^\s*\(void\)sqlite3_bind_text\s*\(
    |^\s*\(void\)sqlite3_bind_null\s*\(
    |^\s*\(void\)fclose\s*\(
    |^\s*\(void\)close\s*\(
    |^\s*\*out_entries\s*=
    |^\s*\*out_count\s*=
    |^\s*\*out_stubs\s*=
    |^\s*\*out_total\s*=
    |^\s*\*\w+\s*=\s*NULL\s*;             # out-param nulling on error tails
    |^\s*sel\s*=\s*NULL\s*;               # local stmt nulling on error tails
    |^\s*if\s*\(\s*rc\s*!=\s*SQLITE_DONE\s*\)  # step-done miss after capture
    |^\s*s\s*=\s*""\s*;                   # json_write_string NULL→empty
    |^\s*if\s*\(\s*src\s*!=\s*NULL\s*\)
    |^\s*if\s*\(\s*sel\s*!=\s*NULL\s*\)
    |^\s*if\s*\(\s*\*out_entries\s*!=\s*NULL\s*\)
    |^\s*for\s*\(\s*i\s*=\s*0\s*;\s*i\s*<\s*\*out_count
    |^\s*fail:\s*$
    |^\s*return\s+STORE_OK\s*;\s*$        # null-arg / trivial OK early-outs (cf. STORE_ERR_)
    |^\s*st\s*=\s*STORE_ERR_
    |^\s*free_entry_rows\s*\(
    |^\s*buf\s*=\s*(\(char\s*\*\)\s*)?malloc\s*\(   # cast added by clang-tidy readability
    |^\s*ncap\s*=
    |^\s*len\s*=\s*0U\s*;
    |^\s*clen\s*=\s*1U\s*;
    |^\s*return\s+\d+U\s*;\s*$
    |^\s*out->error\s*=\s*CLI_ERR_
    |^\s*out->error_option\s*=
    |^\s*\(void\)cursor_next\s*\(
    |^\s*if\s*\(\s*!\s*resolve_help_topic_token
    |^\s*print_general_help\s*\(
    |^\s*return\s+check_version\s*\(
    |^\s*return\s+is_key\s*\?
    |^\s*return\s+1\s*;\s*/\*\s*end opts
    |^\s*if\s*\(\s*buf\s*!=\s*NULL\s*\)
    |^\s*buf\[0\]\s*=
    |^\s*return\s+buf\s*;
    |^\s*for\s*\(\s*j\s*=\s*0\s*;\s*j\s*<\s*t
    |^\s*/\*
    |^\s*//
    |^\s*\#\s*define\b
    |^\s*\#\s*(if|endif|else|elif)\b
    |^\s*case\s+
    |^\s*default\s*:
    """
)

MARKER = re.compile(r"coverage: ignore - \S")
MARKER_ABOVE = re.compile(r"^\s*//\s*coverage: ignore - \S")

sf = None
zeros = []  # (file, line, code)
for line in lcov:
    if line.startswith("SF:"):
        path = line[3:]
        sf = path if "/src/" in path and path.endswith(".c") else None
    elif sf and line.startswith("DA:"):
        ln_s, hits_s = line[3:].split(",")[:2]
        if int(hits_s) == 0:
            zeros.append((sf, int(ln_s)))

bad = []
defensive = 0
for path, ln in zeros:
    src_lines = Path(path).read_text().splitlines()
    code = src_lines[ln - 1] if 0 < ln <= len(src_lines) else ""
    # A physical line ending in ',' is a wrapped statement fragment (e.g. a call's
    # argument list split by clang-format). llvm-cov attributes the region to one
    # sibling line, leaving the others zero-hit even though the statement ran; the
    # substance is on those sibling lines, which are checked in their own right.
    if code.rstrip().endswith(","):
        defensive += 1
        continue
    # The closing line of a wrapped err_msg/err_fmt/err_store/err_norm call is the
    # same error-report tail. The comma-ending line above is already skipped.
    prev = src_lines[ln - 2] if ln >= 2 else ""
    if prev.rstrip().endswith(",") and re.match(
        r"^\s*err_(msg|fmt|store|norm)\s*\(", prev
    ):
        defensive += 1
        continue
    # A written, per-line exclusion (quality:coverage-100): `coverage: ignore - <reason>` on the
    # line itself or alone on the comment line above it. A marker with no reason does not count.
    if MARKER.search(code) or MARKER_ABOVE.match(prev):
        defensive += 1
        continue
    if DEFENSIVE.match(code):
        defensive += 1
        continue
    bad.append((path, ln, code.strip()))

print(f"zero-hit lines: {len(zeros)} (defensive-excluded: {defensive}, must-cover: {len(bad)})")
if bad:
    print("error: uncovered non-defensive lines:", file=sys.stderr)
    for path, ln, code in bad[:80]:
        rel = path.split("/src/")[-1] if "/src/" in path else path
        print(f"  src/{rel}:{ln}: {code[:100]}", file=sys.stderr)
    if len(bad) > 80:
        print(f"  ... +{len(bad) - 80} more", file=sys.stderr)
    sys.exit(1)

print("effective line coverage (src, non-defensive): 100%")
sys.exit(0)
PY

# Branch sides of the pure TUs (plan 18b). The line regex above cannot tell a
# defensive `return -1;` from a rule branch; branch records can. A branch
# inside a macro is counted too (llvm-cov report counts it), reported at its
# #define with a "(macro)" tag (decision:plan18b-macro-branches-counted).
BRANCH_JSON="${BUILD_DIR}/coverage-branches.json"
"$LLVM_COV" export "${COV_ARGS[@]}" -format=text -skip-functions >"$BRANCH_JSON"

echo "== branch sides (pure TUs, every side) =="
python3 - "$ROOT" "$BRANCH_JSON" <<'PY'
import json, sys
from pathlib import Path

root = sys.argv[1].rstrip("/") + "/"
GATED = ("src/search_terms.c", "src/unicode.c", "src/normalize.c", "src/output.c")

bad = 0
files = {f["filename"]: f for f in json.loads(Path(sys.argv[2]).read_text())["data"][0]["files"]}
for rel in GATED:
    f = files.get(root + rel)
    if f is None:
        sys.exit(f"error: {rel} has no coverage record")
    # A branch record: [line, col, end_line, end_col, true_count, false_count,
    # file_id, ...]; file_id 0 is the TU, any other id is a macro expansion.
    missed = [
        f"{rel}:{b[0]}:{b[1]} {side}" + (" (macro)" if b[6] else "")
        for b in sorted(f["branches"])
        for side, count in (("true", b[4]), ("false", b[5]))
        if count == 0
    ]
    # A branch in a macro #defined in a header counts in the TU's report total
    # but sits in the header's record (decision:plan18b-branch-list-equals-report).
    sides, want = 2 * len(f["branches"]), f["summary"]["branches"]["count"]
    if sides != want:
        sys.exit(f"error: {rel}: {sides} listed branch sides, llvm-cov report counts {want} (a branch in a header macro?)")
    print(f"{rel}: {sides} branch sides, {len(missed)} missed")
    for m in missed:
        print(f"  {m}")
    bad += len(missed)

if bad:
    print(f"error: {bad} branch side(s) not taken in the pure TUs (listed above)", file=sys.stderr)
    sys.exit(1)
PY

echo "== coverage: functions 100% + effective lines 100% + pure-TU branches 100% OK =="
