#!/usr/bin/env bash
# scripts/spec-drift.sh: src/ without specs/ fails unless the PR is a bug fix
# ("fix:" title or "bug" label) or the PR body says why.
set -uo pipefail
check="$(dirname "$0")/../scripts/spec-drift.sh"
fails=0

expect() { # expect <exit> <paths> <body> [title] [labels]
  local got
  printf '%s\n' "$2" | PR_BODY="$3" PR_TITLE="${4-}" PR_LABELS="${5-}" \
    bash "$check" 2>/dev/null
  got=$?
  if [ "$got" != "$1" ]; then
    echo "spec_drift: paths [$2] body [$3] title [${4-}] labels [${5-}]: exit $got, want $1" >&2
    fails=$((fails + 1))
  fi
}

expect 0 'docs/a.md' ''
expect 0 'tests/test_add.c' ''
expect 1 'src/a.c' ''
expect 1 $'src/a.c\ntests/b.c' 'Refactor.'
expect 0 $'src/a.c\nspecs/JSON-STYLE.md' ''
expect 0 'src/a.c' $'Summary\r\nNo spec change: rename only\r\n'
expect 1 'src/a.c' 'No spec change:'
expect 1 'src/a.c' $'No spec change:\r\n'
expect 1 'src/a.c' 'No spec change:   '
expect 1 'src/a.c' '  No spec change: indented'
expect 0 'lib/src/a.c' ''  # a nested src/ is not src/
expect 0 'src/a.c' '' 'fix: crash on empty links'
expect 0 'src/a.c' '' 'Fix: crash'
expect 1 'src/a.c' '' 'feat: new flag'
expect 1 'src/a.c' '' 'Prefix: not a fix'
expect 0 'src/a.c' '' '' 'bug'
expect 0 'src/a.c' '' '' 'enhancement,bug'
expect 1 'src/a.c' '' '' 'bugfix'
expect 1 'src/a.c' '' '' 'enhancement'
exit "$fails"
