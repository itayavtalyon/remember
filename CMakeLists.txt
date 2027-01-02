cmake_minimum_required(VERSION 3.20)
project(remember VERSION 0.3.0 LANGUAGES C)

# ON when Remember is the project being built; OFF when another project pulls it in with
# add_subdirectory (specs/LIBRARY-API.md, "Embedding with CMake"). Every option below that builds
# more than the library defaults to this. (PROJECT_IS_TOP_LEVEL needs CMake 3.21.)
if(CMAKE_PROJECT_NAME STREQUAL PROJECT_NAME)
    set(REMEMBER_TOP_LEVEL ON)
else()
    set(REMEMBER_TOP_LEVEL OFF)
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
# Keep language dialect ISO C11 (no gnu11), but still request POSIX APIs via
# feature-test macros on *project* targets only (not the amalgamation).
# CMAKE_C_EXTENSIONS OFF alone hides strdup/mkdtemp etc. on glibc with -std=c11.
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# --- options -----------------------------------------------------------------
# Sanitizers on instrumented targets (CLI + store unit tests). OFF in Release.
option(REMEMBER_ENABLE_SANITIZERS "Enable ASan/UBSan (and LSan on Linux)" ${REMEMBER_TOP_LEVEL})
# When ON, also request leak detection (no-op / noisy on macOS; real on Linux).
option(REMEMBER_ENABLE_LSAN "Request leak detection with ASan (Linux CI)" OFF)
# Clang source-based coverage for scripts/check-coverage.sh (mutually exclusive
# with sanitizers in practice — that script configures a separate build-cov tree).
option(REMEMBER_ENABLE_COVERAGE "Clang -fprofile-instr-generate/-fcoverage-mapping" OFF)
# A build that cannot start programs sets this OFF (log 010 H-0.7): writes then insert no
# outbox row and warn plugin_unsupported. events_set_processes overrides it at run time.
option(REMEMBER_PROCESSES "Build can start plugin programs" ON)
# Fault-injection hooks in store_sqlite (malloc/prepare). On for coverage builds
# and Debug unit tests so OOM/SQLite-error lines are reachable.
option(REMEMBER_TEST_HOOKS "Compile the test-only seams (store_test_fail_*, test_alloc, and the fault hooks in settings, plugin, events, fileio and the other src files) into the build" OFF)
# X-E02 / P3. Default OFF. Release forces it off even if the cache asks.
# remember_plain and remember_core never compile the shim.
option(REMEMBER_TEST_VFS "Compile the test-only failing SQLite VFS into the remember CLI" OFF)
# What Remember builds beyond the library. A host that embeds Remember gets the library only.
option(REMEMBER_BUILD_CLI "Build the remember and remember_plain executables" ${REMEMBER_TOP_LEVEL})
option(REMEMBER_BUILD_TESTS "Build and register the tests (needs REMEMBER_BUILD_CLI)" ${REMEMBER_TOP_LEVEL})
option(REMEMBER_DEV_TARGETS "Define the format, lint, analyze and leaks-macos targets" ${REMEMBER_TOP_LEVEL})
option(REMEMBER_INSTALL "Define the install() rules" ${REMEMBER_TOP_LEVEL})
option(REMEMBER_WERROR "Compile Remember's code with -Werror" ${REMEMBER_TOP_LEVEL})
if(REMEMBER_BUILD_TESTS AND NOT REMEMBER_BUILD_CLI)
    message(FATAL_ERROR "REMEMBER_BUILD_TESTS needs REMEMBER_BUILD_CLI (the tests run the remember binary)")
endif()
if(REMEMBER_ENABLE_COVERAGE)
    set(REMEMBER_TEST_HOOKS ON)
endif()

if(CMAKE_BUILD_TYPE STREQUAL "Release")
    set(REMEMBER_ENABLE_SANITIZERS OFF)
    set(REMEMBER_TEST_VFS OFF)
endif()
if(REMEMBER_ENABLE_COVERAGE AND REMEMBER_ENABLE_SANITIZERS)
    message(WARNING "REMEMBER_ENABLE_COVERAGE with sanitizers: prefer a separate "
                    "build dir with -DREMEMBER_ENABLE_SANITIZERS=OFF (see scripts/check-coverage.sh)")
endif()

# --- Layer A: hard compile flags (project code only; amalgamation uses -w) --
add_compile_options(
    -Wall
    -Wextra
    -Wshadow
    -Wconversion
    -Wsign-conversion
    -Wformat=2
    -Wformat-security
    -Wmissing-prototypes
    -Wstrict-prototypes
    -Wmissing-declarations
    -Wnull-dereference
    -Wdouble-promotion
    -Wwrite-strings
    -Wpointer-arith
    -Wundef
    -Wempty-body
    -Wredundant-decls
    -Wstrict-overflow=2
    -pedantic
    -fno-omit-frame-pointer
)

# --- Layer A+: clang -Weverything (exhaustive second warning pass) ----------
# Enable every clang warning, then subtract only the families that are
# structurally inapplicable to a portable C11 CLI (no meaningful code fix); every
# other -Weverything finding was fixed in the sources. gcc is covered separately
# by the -fanalyzer lint gate. Guarded to Clang: gcc rejects -Weverything.
if(REMEMBER_WERROR)
    add_compile_options(-Werror)
endif()

if(CMAKE_C_COMPILER_ID MATCHES "Clang")
    add_compile_options(
        -Weverything
        # The -Wno- list below is version-sensitive: some warnings it names only
        # exist in newer clang (e.g. -Wnrvo, -Wpre-c11-compat land ~clang 21),
        # and -Weverything itself keeps growing. Recent clang silently tolerates an
        # unknown -Wno-<name>, but clang <=18 promotes it to a hard error under
        # -Werror. Tolerate unknown warning options so one suppression list works
        # across every clang version (macOS clang 22, Linux CI clang 18, ...):
        -Wno-unknown-warning-option
        # C++/std::span-oriented; C has no bounds-checked pointer form (and the
        # Annex K _s functions are unavailable on macOS/glibc/musl):
        -Wno-unsafe-buffer-usage
        # We keep a defensive `default:` on exhaustive switches (fail-fast) and it
        # preserves the same-line-return trick under the 100% line-coverage gate:
        -Wno-covered-switch-default
        # An optimization hint ("named return value not elided"), not a defect,
        # and not reliably satisfiable in C for structs built across error paths:
        -Wno-nrvo
        # We target C11; _Noreturn and other C11 features are intentional:
        -Wno-pre-c11-compat
        # Cross-compilation hygiene check; fires on -isysroot for a native build:
        -Wno-poison-system-directories
    )
endif()

# -Wcast-qual on production TUs only. Tests build execv argv from const string
# tables (POSIX API is char *const[]); keeping -Wcast-qual there is pure noise.
set_property(SOURCE
    src/main.c
    src/remember_app.c
    src/remember_env.c
    src/remember_api.c
    src/api_table.c
    src/cli_env.c
    src/appio.c
    src/cli.c
    src/store_sqlite.c
    src/normalize.c
    src/settings.c
    src/brain_list.c
    src/brain_note.c
    src/sync_credential.c
    src/unicode.c
    src/search_terms.c
    src/commands_common.c
    src/cmd_add.c
    src/cmd_locator.c
    src/cmd_query.c
    src/cmd_tags.c
    src/sweep.c
    src/cmd_graph.c
    src/cmd_import.c
    src/cmd_device.c
    src/cmd_repair.c
    src/cmd_brain.c
    src/cmd_export.c
    src/export_format.c
    src/fileio.c
    src/jsonread.c
    src/outbox.c
    src/events.c
    src/plugin_manifest.c
    src/plugin_settings.c
    src/plugin_trust.c
    src/cmd_plugin.c
    src/dispatch.c
    src/preflight.c
    src/run_env.c
    src/import_read.c
    src/import_csv.c
    src/import_md.c
    src/import_validate.c
    src/cmd_settings.c
    src/output.c
    src/util.c
    src/diag.c
    src/test_vfs.c
    src/test_alloc.c
    APPEND PROPERTY COMPILE_OPTIONS -Wcast-qual
)

if(CMAKE_BUILD_TYPE STREQUAL "Release")
    add_compile_options(-O2 -DNDEBUG)
else()
    add_compile_options(-g -O1)
endif()

# Sanitizer flags shared by instrumented targets.
# Leak detection is ASan's LSan (Linux): enable via ASAN_OPTIONS=detect_leaks=1
# (REMEMBER_ENABLE_LSAN / CI). Do not add -fsanitize=leak separately — it conflicts
# with -fsanitize=address on several toolchains.
set(REMEMBER_SANITIZER_FLAGS "")
if(REMEMBER_ENABLE_SANITIZERS)
    # -fno-sanitize-recover: UB aborts the process on any run, not just when the
    # test env sets halt_on_error. Without it UBSan prints and continues, so a
    # direct `./remember_store_tests` would exit 0 despite real UB.
    list(APPEND REMEMBER_SANITIZER_FLAGS -fsanitize=address,undefined -fno-sanitize-recover=all)
endif()

if(REMEMBER_ENABLE_LSAN)
    set(REMEMBER_ASAN_DETECT_LEAKS "1")
else()
    set(REMEMBER_ASAN_DETECT_LEAKS "0")
endif()

function(remember_apply_sanitizers target)
    if(REMEMBER_SANITIZER_FLAGS)
        target_compile_options(${target} PRIVATE ${REMEMBER_SANITIZER_FLAGS})
        target_link_options(${target} PRIVATE ${REMEMBER_SANITIZER_FLAGS})
    endif()
endfunction()

function(remember_apply_coverage target)
    if(REMEMBER_ENABLE_COVERAGE)
        # atomic counters: threaded tests (plan 29) lose plain increments, and llvm-cov then reads a
        # branch side that did run as missed
        target_compile_options(${target} PRIVATE -fprofile-instr-generate -fcoverage-mapping
                                                 -fprofile-update=atomic)
        target_link_options(${target} PRIVATE -fprofile-instr-generate -fcoverage-mapping
                                              -fprofile-update=atomic)
        target_compile_definitions(${target} PRIVATE REMEMBER_COVERAGE)
    endif()
endfunction()

function(remember_apply_test_hooks target)
    if(REMEMBER_TEST_HOOKS)
        target_compile_definitions(${target} PRIVATE REMEMBER_TEST_HOOKS)
        target_sources(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/test_alloc.c)
    endif()
endfunction()

# glibc + pure -std=c11 hides POSIX prototypes unless we request them.
# Apply only on Linux project targets (not amalgamation, not macOS — Darwin
# already exposes these APIs, and _XOPEN_SOURCE can hide mkdtemp / break SDKs).
function(remember_apply_posix_feature_macros target)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_compile_definitions(${target} PRIVATE
            _POSIX_C_SOURCE=200809L
            _XOPEN_SOURCE=700
        )
    endif()
endfunction()

if(REMEMBER_PROCESSES)
    set(REMEMBER_PROCESSES_DEFAULT 1)
else()
    set(REMEMBER_PROCESSES_DEFAULT 0)
endif()
set_source_files_properties(src/events.c PROPERTIES
    COMPILE_DEFINITIONS "REMEMBER_PROCESSES=${REMEMBER_PROCESSES_DEFAULT}")

# --- SQLite amalgamation (sole SQLite TU; relaxed warnings) ------------------
add_library(remember_sqlite3 STATIC third_party/sqlite/sqlite3.c)
target_include_directories(remember_sqlite3 SYSTEM PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/third_party/sqlite)
# Compile options: SQLite recommended set. A handle runs on one thread at a time and two handles
# never share a connection, so SQLITE_THREADSAFE=2 (multi-thread) is enough (plan 29).
# See https://www.sqlite.org/compile.html — and docs/engineering-notes.md.
target_compile_definitions(remember_sqlite3 PUBLIC
    SQLITE_ENABLE_FTS5
    SQLITE_OMIT_LOAD_EXTENSION
    SQLITE_DQS=0
    SQLITE_THREADSAFE=2 # multi-thread: a connection is never used by two threads (plan 29)
    SQLITE_DEFAULT_MEMSTATUS=0
    SQLITE_LIKE_DOESNT_MATCH_BLOBS
    SQLITE_OMIT_DEPRECATED
    SQLITE_OMIT_DECLTYPE
    SQLITE_OMIT_PROGRESS_CALLBACK
    SQLITE_OMIT_SHARED_CACHE
    SQLITE_DEFAULT_FOREIGN_KEYS=1
    SQLITE_DEFAULT_FILE_PERMISSIONS=0600
    SQLITE_SECURE_DELETE
)
if(NOT CMAKE_BUILD_TYPE STREQUAL "Release")
    target_compile_definitions(remember_sqlite3 PUBLIC SQLITE_ENABLE_API_ARMOR)
endif()
target_compile_options(remember_sqlite3 PRIVATE -w)
find_package(Threads REQUIRED)
target_link_libraries(remember_sqlite3 PUBLIC Threads::Threads)
# FTS5 BM25 calls log(3); on Linux that lives in libm (not linked by default).
# PUBLIC so every executable that links sqlite3 also gets -lm.
if(UNIX)
    target_link_libraries(remember_sqlite3 PUBLIC m)
endif()

# The one SQLite a host that links remember::core may use for its own database.
add_library(remember::sqlite3 ALIAS remember_sqlite3)

# --- SHA-256 (public-domain; sole digest TU; relaxed warnings) --------------
add_library(remember_sha256 STATIC third_party/sha256/sha256.c)
target_include_directories(remember_sha256 SYSTEM PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/third_party/sha256)
target_compile_options(remember_sha256 PRIVATE -w)

# --- utf8proc (MIT; Unicode 18; sole consumer is unicode.c) ------------------
# utf8proc.c includes utf8proc_data.c. Do not also compile the data file.
add_library(remember_utf8proc STATIC third_party/utf8proc/utf8proc.c)
target_include_directories(remember_utf8proc SYSTEM PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/third_party/utf8proc)
target_compile_options(remember_utf8proc PRIVATE -w)

# Shared app sources (compiled per-target so the fork/exec harness parent can
# stay uninstrumented while the CLI and store unit binary take sanitizers).
set(REMEMBER_LIB_SOURCES
    src/remember_app.c
    src/remember_env.c
    src/remember_api.c
    src/api_table.c
    src/cli_env.c
    src/appio.c
    src/cli.c
    src/store_sqlite.c
    src/normalize.c
    src/settings.c
    src/brain_list.c
    src/brain_note.c
    src/sync_credential.c
    src/unicode.c
    src/search_terms.c
    src/commands_common.c
    src/cmd_add.c
    src/cmd_locator.c
    src/cmd_query.c
    src/cmd_tags.c
    src/sweep.c
    src/cmd_graph.c
    src/cmd_import.c
    src/cmd_device.c
    src/cmd_repair.c
    src/cmd_brain.c
    src/cmd_export.c
    src/export_format.c
    src/fileio.c
    src/jsonread.c
    src/outbox.c
    src/events.c
    src/plugin_manifest.c
    src/plugin_settings.c
    src/plugin_trust.c
    src/cmd_plugin.c
    src/dispatch.c
    src/preflight.c
    src/run_env.c
    src/import_read.c
    src/import_csv.c
    src/import_md.c
    src/import_validate.c
    src/cmd_settings.c
    src/output.c
    src/util.c
    src/diag.c
)

# --- remember CLI (instrumented) ---------------------------------------------
if(REMEMBER_BUILD_CLI)
add_executable(remember
    src/main.c
    ${REMEMBER_LIB_SOURCES}
)
target_include_directories(remember PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(remember PRIVATE remember_sqlite3 remember_sha256 remember_utf8proc)
target_compile_definitions(remember PRIVATE
    REMEMBER_VERSION="${PROJECT_VERSION}"
)
remember_apply_posix_feature_macros(remember)
remember_apply_sanitizers(remember)
remember_apply_coverage(remember)
remember_apply_test_hooks(remember)
if(REMEMBER_TEST_VFS)
    target_sources(remember PRIVATE src/test_vfs.c)
    # REMEMBER_TEST_CLI: the test CLI honours REMEMBER_TEST_FIXED_IDS (008-10).
    target_compile_definitions(remember PRIVATE REMEMBER_TEST_VFS REMEMBER_TEST_CLI)
endif()

# Non-sanitized CLI for macOS leaks(1) (leaks cannot inspect ASan heaps).
add_executable(remember_plain
    src/main.c
    ${REMEMBER_LIB_SOURCES}
)
target_include_directories(remember_plain PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(remember_plain PRIVATE remember_sqlite3 remember_sha256 remember_utf8proc)
target_compile_definitions(remember_plain PRIVATE
    REMEMBER_VERSION="${PROJECT_VERSION}"
)
remember_apply_posix_feature_macros(remember_plain)
remember_apply_test_hooks(remember_plain)
endif()

# --- libremember: the core without main() (linked by a host that embeds it) --
# Same sources as the CLI minus src/main.c. A host calls remember_open, remember_call and
# remember_close from include/remember.h (remember_run is not public, specs/LIBRARY-API.md). A host
# that links remember::core sees remember.h and nothing from src/ or the vendored libraries.
add_library(remember_core STATIC ${REMEMBER_LIB_SOURCES})
add_library(remember::core ALIAS remember_core)
target_include_directories(remember_core
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(remember_core PRIVATE remember_sqlite3 remember_sha256 remember_utf8proc)
target_compile_definitions(remember_core PRIVATE
    REMEMBER_VERSION="${PROJECT_VERSION}"
)
remember_apply_posix_feature_macros(remember_core)

if(REMEMBER_BUILD_TESTS)
# --- full black-box harness (NOT instrumented — forks ASan child) ------------
set(REMEMBER_TEST_SOURCES
    tests/test_main.c
    tests/test.c
    tests/harness.c
    tests/test_cli_global.c
    tests/test_cli.c
    tests/test_store.c
    tests/test_store_links.c
    tests/test_store_sync.c
    tests/test_store_search.c
    tests/test_normalize.c
    tests/test_add.c
    tests/test_get_list_delete.c
    tests/test_search.c
    tests/test_union_search.c
    tests/test_update.c
    tests/test_json_db_config.c
    tests/test_key.c
    tests/test_schema_config.c
    tests/test_verification_edges.c
    tests/test_coverage_edges.c
    tests/test_facade.c
    tests/test_tags.c
    tests/test_ttl.c
    tests/test_link.c
    tests/test_sync_output.c
    tests/test_sync_delete.c
    tests/test_sync_locators.c
    tests/test_sync_import.c
    tests/test_schema_v5.c
    tests/test_schema_v6.c
    tests/test_device.c
    tests/test_errors.c
    tests/test_list_dates.c
    tests/test_settings.c
    tests/test_envelope.c
    tests/test_export.c
    tests/test_import_formats.c
    tests/test_import_md_csv.c
    tests/test_outbox.c
    tests/test_old_cli.c
    tests/test_plugins.c
    tests/test_plugin_settings.c
    tests/test_plugin_trust.c
    tests/test_plugin_cli.c
    tests/test_dispatch.c
    tests/test_events.c
    tests/test_sweep.c
    tests/test_brain_list.c
    tests/test_library_api.c
    tests/fixture_roundtrip.c
)
add_executable(remember_tests
    ${REMEMBER_TEST_SOURCES}
    ${REMEMBER_LIB_SOURCES}
    src/test_alloc.c
    tests/failing_stream.c
)
target_include_directories(remember_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/tests
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(remember_tests PRIVATE remember_sqlite3 remember_sha256 remember_utf8proc)
target_compile_definitions(remember_tests PRIVATE
    REMEMBER_VERSION="${PROJECT_VERSION}"
    REMEMBER_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}" # specs/API-SURFACE.md for the cli suite
    REMEMBER_TEST_HOOKS
    REMEMBER_PLUGINS_DIAG_TEST # the C-35 line test needs diag.c, which the store binary lacks
)
remember_apply_posix_feature_macros(remember_tests)
remember_apply_coverage(remember_tests)
remember_apply_test_hooks(remember_tests)
# The shim tests run only when the CLI under test carries the shim.
if(REMEMBER_TEST_VFS)
    target_compile_definitions(remember_tests PRIVATE REMEMBER_TEST_VFS)
endif()
# Tests build execv/remember_run argv from const string tables (POSIX API is
# char *const[]); -Weverything's -Wcast-qual there is pure noise (see the src-only
# -Wcast-qual property above). Keep it off for the test targets only.
target_compile_options(remember_tests PRIVATE -Wno-cast-qual)
add_dependencies(remember_tests remember)

# User-helper stand-in. Not a project library: no sanitizers, so it is what a
# real remember-credential-<id> binary looks like on PATH.
add_executable(remember_credential_helper tests/credential_helper.c)
set_target_properties(remember_credential_helper PROPERTIES OUTPUT_NAME remember-credential-pass)
remember_apply_posix_feature_macros(remember_credential_helper)
add_dependencies(remember_tests remember_credential_helper)

# --- in-process unit tests under ASan/UBSan (no fork/exec) — leak/corruption
# AND undefined-behavior gate. The digest is compiled *into* this target (not the
# -w static lib) so UBSan instruments it; test_normalize.c's NIST vectors then
# guard against UB regressions in the vendored TU. sqlite3 stays the trusted -w
# lib (upstream has intentional, suppressed UB — blanket UBSan there is noise).
add_executable(remember_store_tests
    tests/test_store_main.c
    tests/test.c
    tests/harness.c
    tests/test_store.c
    tests/test_store_links.c
    tests/test_store_sync.c
    tests/test_store_search.c
    tests/test_normalize.c
    tests/test_schema_v5.c
    tests/test_schema_v6.c
    src/store_sqlite.c
    src/normalize.c
    src/settings.c
    src/unicode.c
    src/search_terms.c
    src/output.c
    src/fileio.c
    src/jsonread.c
    src/outbox.c
    src/events.c
    src/plugin_manifest.c
    src/plugin_settings.c
    src/plugin_trust.c
    src/import_validate.c
    src/util.c
    src/test_alloc.c
    tests/test_unicode.c
    tests/test_search_terms.c
    tests/test_output.c
    tests/test_jsonread.c
    tests/test_import_validate.c
    tests/test_outbox.c
    tests/test_plugins.c
    tests/test_plugin_settings.c
    tests/test_plugin_trust.c
    tests/test_events.c
    tests/test_sweep.c
    tests/failing_stream.c
    third_party/sha256/sha256.c
    third_party/utf8proc/utf8proc.c
)
target_include_directories(remember_store_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/tests
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/sha256
)
# Warnings off for the vendored digest only; sanitizer flags still apply to it.
set_property(SOURCE third_party/sha256/sha256.c third_party/utf8proc/utf8proc.c
    TARGET_DIRECTORY remember_store_tests
    APPEND PROPERTY COMPILE_OPTIONS -w
)
target_link_libraries(remember_store_tests PRIVATE remember_sqlite3)
# Vendored headers included directly here: treat as system so -Weverything
# does not flag upstream header style. And exempt the argv const-casts as above.
target_include_directories(remember_store_tests SYSTEM PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/sha256
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/utf8proc)
target_compile_options(remember_store_tests PRIVATE -Wno-cast-qual)
remember_apply_posix_feature_macros(remember_store_tests)
remember_apply_sanitizers(remember_store_tests)
remember_apply_coverage(remember_store_tests)
# Always enable hooks on the store unit binary so OOM paths are testable under ASan too.
target_compile_definitions(remember_store_tests PRIVATE REMEMBER_TEST_HOOKS)

enable_testing()
# Green gate: suite list is tests/gate-suites (single source of truth; CI grows
# when that file is updated). Stable ctest name: step_gate.
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/tests/gate-suites" REMEMBER_GATE_SUITE_LINES)
set(REMEMBER_GATE_SUITES "")
foreach(_line IN LISTS REMEMBER_GATE_SUITE_LINES)
    # Strip # comments (CMake MATCHES with '#' is easy to get wrong).
    string(REGEX REPLACE "#.*$" "" _line "${_line}")
    string(STRIP "${_line}" _line)
    if(_line STREQUAL "")
        continue()
    endif()
    if(REMEMBER_GATE_SUITES STREQUAL "")
        set(REMEMBER_GATE_SUITES "${_line}")
    else()
        set(REMEMBER_GATE_SUITES "${REMEMBER_GATE_SUITES},${_line}")
    endif()
endforeach()
if(REMEMBER_GATE_SUITES STREQUAL "")
    message(FATAL_ERROR "tests/gate-suites has no suite list")
endif()
message(STATUS "step_gate suites: ${REMEMBER_GATE_SUITES}")

add_test(NAME step_gate
    COMMAND remember_tests $<TARGET_FILE:remember>
        --only "${REMEMBER_GATE_SUITES}"
)
set_tests_properties(step_gate PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)
add_test(NAME store_asan_gate
    COMMAND remember_store_tests
)
add_test(NAME install_skill
    COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_install_skill.sh"
)
add_test(NAME spec_drift
    COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_spec_drift.sh"
)
add_test(NAME gate_stamp
    COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_gate_stamp.sh"
)
set_tests_properties(gate_stamp PROPERTIES SKIP_RETURN_CODE 77)
add_test(NAME header_compiles_cxx
    COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_header_cxx.sh" "${CMAKE_CURRENT_SOURCE_DIR}"
)
set_tests_properties(header_compiles_cxx PROPERTIES SKIP_RETURN_CODE 77)
add_test(NAME api_boundaries
    COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_api_boundaries.sh" "${CMAKE_CURRENT_SOURCE_DIR}"
)
add_test(NAME release_text
    COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_release.sh" $<TARGET_FILE:remember>
)
if(REMEMBER_TEST_VFS)
    add_test(NAME no_shim_symbols
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_no_shim.sh"
            $<TARGET_FILE:remember>
            $<TARGET_FILE:remember_plain>
            $<TARGET_FILE:remember_core>
            "${CMAKE_CURRENT_SOURCE_DIR}"
    )
    set_tests_properties(no_shim_symbols PROPERTIES
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    )
endif()
set_tests_properties(install_skill PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
)
set_tests_properties(store_asan_gate PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
    ENVIRONMENT
        "ASAN_OPTIONS=detect_leaks=${REMEMBER_ASAN_DETECT_LEAKS}:halt_on_error=1:abort_on_error=1:allocator_may_return_null=1;UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1"
)
# A tiny host embeds Remember with add_subdirectory (tests/subproject/, specs/LIBRARY-API.md).
add_test(NAME subproject_host
    COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_subproject.sh" "${CMAKE_CURRENT_SOURCE_DIR}"
        "${CMAKE_CURRENT_BINARY_DIR}/subproject-host" "${CMAKE_COMMAND}" "${CMAKE_C_COMPILER}"
)
set_tests_properties(subproject_host PROPERTIES SKIP_RETURN_CODE 77)
endif() # REMEMBER_BUILD_TESTS

# Binary + skill file + helper. Writing ~/.claude is still a user step
# (remember-install-skill / scripts/install.sh) — Homebrew cannot do it.
if(REMEMBER_INSTALL)
    if(REMEMBER_BUILD_CLI)
        install(TARGETS remember RUNTIME DESTINATION bin)
        install(PROGRAMS scripts/remember-install-skill DESTINATION bin)
        install(FILES skills/remember/SKILL.md DESTINATION share/remember)
    endif()
    install(FILES include/remember.h DESTINATION include)
endif()

if(REMEMBER_DEV_TARGETS)

# Homebrew LLVM is often off default PATH; needed for clang-format / scan-build.
if(APPLE)
    execute_process(
        COMMAND brew --prefix llvm
        OUTPUT_VARIABLE REMEMBER_BREW_LLVM
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )
    if(REMEMBER_BREW_LLVM AND EXISTS "${REMEMBER_BREW_LLVM}/bin")
        list(PREPEND CMAKE_PROGRAM_PATH "${REMEMBER_BREW_LLVM}/bin")
    endif()
endif()

# Always define format so the target is stable; fail loudly if the tool is missing.
file(GLOB_RECURSE REMEMBER_FORMAT_FILES CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/src/*.c ${CMAKE_CURRENT_SOURCE_DIR}/src/*.h
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/*.c ${CMAKE_CURRENT_SOURCE_DIR}/tests/*.h
)
find_program(CLANG_FORMAT NAMES clang-format clang-format-20 clang-format-19
    clang-format-18 clang-format-17)
if(CLANG_FORMAT)
    add_custom_target(format
        COMMAND ${CLANG_FORMAT} -i --style=file ${REMEMBER_FORMAT_FILES}
        COMMENT "Running clang-format (${CLANG_FORMAT})"
        VERBATIM
    )
else()
    add_custom_target(format
        COMMAND ${CMAKE_COMMAND} -E echo
            "error: clang-format not found (brew install llvm; reconfigure with PATH=\$(brew --prefix llvm)/bin:\$PATH)"
        COMMAND ${CMAKE_COMMAND} -E false
        COMMENT "clang-format missing"
        VERBATIM
    )
endif()

add_custom_target(lint
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/lint-all.sh
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    COMMENT "Running lint suite"
    VERBATIM
    USES_TERMINAL
)

find_program(SCAN_BUILD scan-build)
if(SCAN_BUILD)
    add_custom_target(analyze
        COMMAND ${CMAKE_COMMAND} -E rm -rf ${CMAKE_CURRENT_SOURCE_DIR}/build-analyze
        COMMAND ${SCAN_BUILD} --status-bugs
            cmake -S ${CMAKE_CURRENT_SOURCE_DIR} -B ${CMAKE_CURRENT_SOURCE_DIR}/build-analyze
            -DCMAKE_C_COMPILER=clang
            -DREMEMBER_ENABLE_SANITIZERS=OFF
        COMMAND ${SCAN_BUILD} --status-bugs
            cmake --build ${CMAKE_CURRENT_SOURCE_DIR}/build-analyze
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        COMMENT "scan-build static analysis (fails on reported bugs)"
        VERBATIM
        USES_TERMINAL
    )
endif()

# leaks(1) cannot see ASan heaps -- use remember_plain.
if(APPLE AND REMEMBER_BUILD_CLI)
    add_custom_target(leaks-macos
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/run-leaks-macos.sh $<TARGET_FILE:remember_plain>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        COMMENT "macOS leaks(1) on remember_plain CLI smoke paths"
        VERBATIM
        USES_TERMINAL
        DEPENDS remember_plain
    )
endif()
endif() # REMEMBER_DEV_TARGETS
