#!/usr/bin/env bash
# Remember embeds with add_subdirectory (plan R0): tests/subproject/ is a tiny host that configures,
# builds and runs beside Remember's vendored libraries, registers only its own test, installs nothing
# and gives Remember's code no -Werror; two headers stay private. The negative control turns the
# Remember tests on and expects them to show up.
# usage: test_subproject.sh SOURCE_ROOT WORK_DIR [CMAKE [C_COMPILER]]. Exit 77 (skip) without Ninja.
set -euo pipefail
root="${1:?usage: $0 SOURCE_ROOT WORK_DIR [CMAKE [C_COMPILER]]}"
work="${2:?usage: $0 SOURCE_ROOT WORK_DIR [CMAKE [C_COMPILER]]}"
cmake_bin="${3:-cmake}"
cc="${4:-}"
if ! command -v ninja >/dev/null 2>&1; then
  echo "skip: no ninja"
  exit 77
fi
host="$root/tests/subproject"
rm -rf "$work"
mkdir -p "$work"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
fail() {
  echo "FAIL: $*"
  exit 1
}
cc_args=()
[[ -n "$cc" ]] && cc_args=(-DCMAKE_C_COMPILER="$cc")

# No CMAKE_SOURCE_DIR left in the build file: it would be the host's root.
if grep -q CMAKE_SOURCE_DIR "$root/CMakeLists.txt"; then
  fail "CMakeLists.txt still reads the host's source dir"
fi

# Configure with the parent's defaults.
"$cmake_bin" -S "$host" -B "$work/build" -G Ninja ${cc_args[@]+"${cc_args[@]}"} >"$work/configure.log" 2>&1 ||
  { cat "$work/configure.log"; fail "the host does not configure"; }
"$cmake_bin" --build "$work/build" >"$work/build.log" 2>&1 || { tail -30 "$work/build.log"; fail "the host does not build"; }

# The host's ctest lists its own smoke and nothing of Remember's.
listed="$(cd "$work/build" && ctest -N)"
grep -q 'Test *#1: host_smoke' <<<"$listed" || fail "ctest does not list host_smoke: $listed"
grep -q 'Total Tests: 1$' <<<"$listed" || fail "ctest lists more than host_smoke: $listed"
(cd "$work/build" && ctest --output-on-failure >"$work/ctest.log" 2>&1) || { cat "$work/ctest.log"; fail "host_smoke fails"; }

# Remember adds no executable or dev target to the host's build.
targets="$(ninja -C "$work/build" -t targets all)"
if grep -E '(^|/)(remember|remember_plain|remember_tests|remember_store_tests|analyze|leaks-macos)(:|$)' <<<"$targets" >/dev/null; then
  fail "Remember's CLI, tests or dev targets are in the host's build"
fi

# Remember's code is built without -Werror (the host's flags are its own).
ccdb="$work/build/compile_commands.json"
grep -q 'store_sqlite\.c' "$ccdb" || fail "no Remember TU in compile_commands.json"
if grep -q -- '-Werror' "$ccdb"; then
  fail "-Werror reaches a Remember TU"
fi

# Nothing is installed.
mkdir "$tmp/prefix"
"$cmake_bin" --install "$work/build" --prefix "$tmp/prefix" >/dev/null
if [[ -n "$(find "$tmp/prefix" -mindepth 1 -print -quit)" ]]; then
  fail "cmake --install put files in the host's prefix"
fi

# The engine's private headers stay private.
for pair in "store:store.h" "sha256:sha256.h"; do
  target="bad_${pair%%:*}"
  header="${pair##*:}"
  if "$cmake_bin" --build "$work/build" --target "$target" >"$work/$target.log" 2>&1; then
    fail "$header is visible to a host that links remember::core"
  fi
  grep -E "$header.*(No such file|file not found)" "$work/$target.log" >/dev/null ||
    { cat "$work/$target.log"; fail "$target failed for another reason than a missing $header"; }
done

# Negative control: with Remember's tests on, ctest -N lists them.
"$cmake_bin" -S "$host" -B "$work/build-tests" -G Ninja ${cc_args[@]+"${cc_args[@]}"} \
  -DREMEMBER_BUILD_TESTS=ON -DREMEMBER_BUILD_CLI=ON >"$work/configure-tests.log" 2>&1 ||
  { cat "$work/configure-tests.log"; fail "the host does not configure with the tests on"; }
listed="$(cd "$work/build-tests" && ctest -N)"
grep -q 'step_gate' <<<"$listed" || fail "the negative control does not list step_gate"

echo "ok: Remember embeds with add_subdirectory"
