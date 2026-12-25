include("${CMAKE_CURRENT_LIST_DIR}/cli_output_probe_common.cmake")

file(REMOVE_RECURSE "${TEST_DIR}")
file(MAKE_DIRECTORY "${TEST_DIR}/assets")
configure_file("${ASSET_ROOT}/entry.pxl" "${TEST_DIR}/assets/source.pxl" COPYONLY)

execute_process(COMMAND "${SYMLINK_FIXTURE}"
  WORKING_DIRECTORY "${TEST_DIR}" RESULT_VARIABLE link_result)
if("${link_result}" STREQUAL "77" AND NOT "$ENV{TEXEL_REQUIRE_SYMLINKS}" STREQUAL "1")
  file(REMOVE_RECURSE "${TEST_DIR}")
  message(STATUS "TEXEL_SYMLINK_PRIVILEGE_UNAVAILABLE")
  return()
endif()
if(NOT "${link_result}" STREQUAL "0")
  message(FATAL_ERROR "Could not create symlink fixtures: ${link_result}")
endif()

# A self-referential link fails the target query even though its sibling temp path is writable.
file(WRITE "${TEST_DIR}/existing.png" "original output")
file(WRITE "${TEST_DIR}/existing.tsv" "original manifest")
run_cli(2 "CLI002: 输出路径包含符号链接环" compile -o "${TEST_DIR}/loop"
        --deps "${TEST_DIR}/existing.tsv")
run_cli(2 "CLI002: --deps 路径包含符号链接环" compile -o "${TEST_DIR}/existing.png"
        --deps "${TEST_DIR}/loop")
run_cli(2 "CLI002: --deps 路径包含符号链接环" check --deps "${TEST_DIR}/loop")
file(READ "${TEST_DIR}/existing.png" output)
file(READ "${TEST_DIR}/existing.tsv" manifest)
if(NOT output STREQUAL "original output" OR NOT manifest STREQUAL "original manifest"
   OR NOT IS_SYMLINK "${TEST_DIR}/loop")
  message(FATAL_ERROR "Query failure changed an existing target")
endif()
file(GLOB staged "${TEST_DIR}/*.texel-tmp.*" "${TEST_DIR}/*.texel-bak.*")
if(staged)
  message(FATAL_ERROR "Query failure left temporary or backup files: ${staged}")
endif()

# A logical entry alias still protects the physical source from either output.
set(ASSET_ROOT "${TEST_DIR}/assets")
file(SHA256 "${ASSET_ROOT}/source.pxl" original)
run_cli(2 "CLI002: 输出路径与源文件相同" compile -o "${ASSET_ROOT}/source.pxl")
run_cli(2 "CLI002: --deps 路径与源文件相同" check --deps "${ASSET_ROOT}/source.pxl")
file(SHA256 "${ASSET_ROOT}/source.pxl" current)
if(NOT current STREQUAL original)
  message(FATAL_ERROR "Publication changed the physical source")
endif()

file(REMOVE_RECURSE "${TEST_DIR}")
