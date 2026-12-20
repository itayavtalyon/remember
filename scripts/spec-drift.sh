#!/usr/bin/env bash
# Reads changed paths on stdin, one per line, the PR body from $PR_BODY, the
# title from $PR_TITLE and the comma-separated label names from $PR_LABELS.
# Exits 1 when a path under src/ changed and none under specs/ did, unless
# the PR is a bug fix (title starts with "fix:" or it has the "bug" label) or
# a body line starts with "No spec change:" and gives a reason. The spec ships
# with the code (specs/README.md). Used by .github/workflows/spec-drift.yml.
paths=$(cat)
grep -q '^src/' <<<"$paths" || exit 0
grep -q '^specs/' <<<"$paths" && exit 0
grep -qiE '^fix:' <<<"${PR_TITLE-}" && exit 0
case ",${PR_LABELS-}," in *,bug,*) exit 0 ;; esac
tr -d '\r' <<<"${PR_BODY-}" | grep -qE '^No spec change: *[^ ]' && exit 0
echo "spec-drift: src/ changed and specs/ did not. Edit the spec this change affects, title a bug fix 'fix: ...' or label it 'bug', or add a PR body line 'No spec change: <reason>'." >&2
exit 1
