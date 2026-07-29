#!/usr/bin/env bash
# Run Linux CI *before* opening a connection to the remote, then push.
#
# Prefer this over bare `git push` when Docker CI takes several minutes:
# git's pre-push hook runs after the remote session is already open, so a long
# idle SSH can be closed by GitHub even when CI succeeded.
#
# Usage:
#   ./scripts/push-with-ci.sh
#   ./scripts/push-with-ci.sh origin step/07-update
#   ./scripts/push-with-ci.sh -- --force-with-lease   # extra git push args after --
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

if [[ ! -x ./scripts/ci-linux.sh ]]; then
  echo "error: missing executable ./scripts/ci-linux.sh" >&2
  exit 1
fi

if ! command -v docker >/dev/null 2>&1; then
  echo "error: docker not found on PATH" >&2
  exit 1
fi

if ! docker info >/dev/null 2>&1; then
  echo "error: Docker daemon is not running" >&2
  exit 1
fi

# Split optional remote/ref from extra git-push flags after --.
REMOTE=""
REF=""
PUSH_ARGS=()
while [[ $# -gt 0 ]]; do
  case "$1" in
    --)
      shift
      PUSH_ARGS+=("$@")
      break
      ;;
    -*)
      PUSH_ARGS+=("$1")
      shift
      ;;
    *)
      if [[ -z "$REMOTE" ]]; then
        REMOTE="$1"
      elif [[ -z "$REF" ]]; then
        REF="$1"
      else
        PUSH_ARGS+=("$1")
      fi
      shift
      ;;
  esac
done

HEAD="$(git rev-parse HEAD)"
GIT_DIR="$(git rev-parse --git-dir)"
STAMP="${GIT_DIR}/remember-ci-linux.ok"

echo "== push-with-ci: Linux CI for $HEAD (no remote connection yet) =="
./scripts/ci-linux.sh
printf '%s\n' "$HEAD" >"$STAMP"
echo "== push-with-ci: CI OK; pushing (pre-push will see stamp and skip) =="

# SKIP so pre-push does not re-run Docker even if stamp write races.
export SKIP_LINUX_CI=1
if [[ -n "$REMOTE" && -n "$REF" ]]; then
  git push "$REMOTE" "$REF" "${PUSH_ARGS[@]+"${PUSH_ARGS[@]}"}"
elif [[ -n "$REMOTE" ]]; then
  git push "$REMOTE" "${PUSH_ARGS[@]+"${PUSH_ARGS[@]}"}"
else
  git push "${PUSH_ARGS[@]+"${PUSH_ARGS[@]}"}"
fi
