#!/usr/bin/env bash
# The handle API's lasting properties (plan 29, review points). Exit 1 and print each violation.
#   1. The engine reads no HOME, XDG_* or home directory: only src/cli_env.c does.
#   2. src/remember_api.c creates no thread and starts no process.
#   3. include/remember.h does not declare remember_run or remember_main.
# usage: check-api-boundaries.sh [ROOT]   (default: the repository this script is in)
set -euo pipefail
root="${1:-$(cd "$(dirname "$0")/.." && pwd)}"
fail=0

home_reads="$(grep -RIn --include='*.c' --include='*.h' -E \
  'getenv\("(HOME|XDG_[A-Z_]*)"\)|env_nonempty\("(HOME|XDG_[A-Z_]*)"\)|secure_getenv|getpwuid|getpwnam' \
  "$root/src" | grep -v '/src/cli_env\.c:' || true)"
if [[ -n "$home_reads" ]]; then
  echo "the engine reads HOME or XDG_* outside src/cli_env.c:"
  echo "$home_reads"
  fail=1
fi

spawns="$(grep -nE '\b(fork|vfork|pthread_create|thrd_create|posix_spawn|execv[pe]?|system|popen)\(' \
  "$root/src/remember_api.c" || true)"
if [[ -n "$spawns" ]]; then
  echo "src/remember_api.c creates a thread or starts a process:"
  echo "$spawns"
  fail=1
fi

public_run="$(grep -nE 'remember_run|remember_main' "$root/include/remember.h" || true)"
if [[ -n "$public_run" ]]; then
  echo "include/remember.h declares the CLI's entry points:"
  echo "$public_run"
  fail=1
fi
exit "$fail"
