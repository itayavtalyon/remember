# A tiny host that embeds Remember with add_subdirectory (tests/test_subproject.sh drives it).
# It defines the names a real host would: a target called sqlite3 that is not SQLite, and its own
# format and lint targets. A duplicate target is a configure error, so configuring proves no clash.
cmake_minimum_required(VERSION 3.20)
project(subproject_host LANGUAGES C)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_subdirectory(../.. remember)

add_library(sqlite3 STATIC stub.c)
add_custom_target(format COMMAND ${CMAKE_COMMAND} -E true)
add_custom_target(lint COMMAND ${CMAKE_COMMAND} -E true)

add_executable(host_smoke smoke.c)
target_include_directories(host_smoke PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(host_smoke PRIVATE remember::core remember::sqlite3 sqlite3)

# Headers the engine keeps private. Written to the binary dir, so the source tree (and lint) never
# sees them; each must fail to compile for a host that links only remember::core.
foreach(_private store sha256)
    file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/bad_${_private}.c "#include \"${_private}.h\"\n")
    add_library(bad_${_private} OBJECT EXCLUDE_FROM_ALL
        ${CMAKE_CURRENT_BINARY_DIR}/bad_${_private}.c)
    target_link_libraries(bad_${_private} PRIVATE remember::core)
endforeach()

enable_testing()
add_test(NAME host_smoke COMMAND host_smoke ${CMAKE_CURRENT_BINARY_DIR})
