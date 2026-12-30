#!/usr/bin/env bash
# include/remember.h compiles as C++17 (a host written in C++ or Swift's C++ interop includes it).
# usage: test_header_cxx.sh <source root>. Exit 77 (skip) when there is no C++ compiler.
set -euo pipefail
root="${1:?usage: $0 SOURCE_ROOT}"
cxx="${CXX:-c++}"
if ! command -v "$cxx" >/dev/null 2>&1; then
  echo "skip: no C++ compiler ($cxx)"
  exit 77
fi
"$cxx" -std=c++17 -Wall -Wextra -Wpedantic -Werror -fsyntax-only -I "$root/include" \
  "$root/tests/test_header_cxx.cpp"
# The header alone, as C11 with the project's strictest flags that a host would also use.
"${CC:-cc}" -std=c11 -Wall -Wextra -Wpedantic -Werror -fsyntax-only -x c -I "$root/include" \
  "$root/include/remember.h"
echo "ok: remember.h compiles as C11 and C++17"
