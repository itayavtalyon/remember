#!/usr/bin/env bash
# The handle API's lasting properties (plan 29, review points). Exit 1 and print each violation.
#   1. The engine reads no HOME, XDG_* or home directory: only src/cli_env.c does.
#   2. src/remember_api.c creates no thread and starts no process.
#   3. include/remember.h does not declare remember_run or remember_main.
#   4. Every mutable static in src/ (file or function scope) is _Thread_local: two handles run on two
#      threads. Test-only state is exempt: src/test_*.c and #if/#ifdef blocks on REMEMBER_TEST_*.
#      The process-wide SQLite init (g_sqlite_library_once, g_sqlite_library_init_rc) is exempt:
#      pthread_once must run once for the process, not once per thread.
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
# A declaration is a static whose text before its initializer, array bound or ';' has no '(' (a
# function); it is const when, after its last '*' (or with no '*' anywhere), it says const.
mutables="$(awk '
  FNR == 1 { depth = 0 }
  /^[ \t]*#[ \t]*if/ {
    depth++
    test_block[depth] = ($0 ~ /REMEMBER_TEST/ && $0 !~ /#[ \t]*ifndef/ && $0 !~ /!/)
    next
  }
  /^[ \t]*#[ \t]*(else|elif)/ { test_block[depth] = 0; next }
  /^[ \t]*#[ \t]*endif/ { depth--; next }
  {
    for (i = 1; i <= depth; i++) if (test_block[i]) next
    if ($0 !~ /^[ \t]*static[ \t]/ || $0 ~ /_Thread_local/) next
    if ($0 ~ /g_sqlite_library_once/ || $0 ~ /g_sqlite_library_init_rc/) next
    decl = $0
    sub(/[=;\[].*/, "", decl)
    if (decl ~ /\(/) next
    if (index(decl, "*") > 0) {
      tail = decl
      sub(/.*\*/, "", tail)
      if (tail ~ /^[ \t]*const[ \t]/) next
    } else if (decl ~ /(^|[ \t])const[ \t]/) next
    print FILENAME ":" FNR ": " $0
  }
' $(find "$root/src" -name '*.c' ! -name 'test_*.c' | sort))"
if [[ -n "$mutables" ]]; then
  echo "a mutable static in src/ is not _Thread_local:"
  echo "$mutables"
  fail=1
fi
exit "$fail"
