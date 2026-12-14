file(REMOVE_RECURSE "${TEST_DIR}")
file(MAKE_DIRECTORY "${TEST_DIR}/directory")

function(run_cli expected_code expected_error)
  # ENCODING UTF8 是必需的：execute_process 默认按**本地代码页**解码子进程输出
  # （zh-CN 的 Windows 是 CP936），而 CLI 的诊断行是 UTF-8，不钉编码时中文全成乱码，
  # 下面那些中文正则一个都匹配不上——测试会在正确的实现上报假失败。
  execute_process(
    COMMAND "${TEXEL_CLI}" ${ARGN} entry.pxl --asset-root "${ASSET_ROOT}"
    RESULT_VARIABLE result OUTPUT_VARIABLE stdout ERROR_VARIABLE stderr
    ENCODING UTF8)
  if(NOT "${result}" STREQUAL "${expected_code}" OR NOT stderr MATCHES "${expected_error}")
    message(FATAL_ERROR "Unexpected CLI result: ${result}; stdout=${stdout}; stderr=${stderr}")
  endif()
endfunction()

# New paths must still work, and existing directories keep the usage error.
run_cli(0 "^$" compile -o "${TEST_DIR}/new.png" --deps "${TEST_DIR}/new.tsv")
if(NOT EXISTS "${TEST_DIR}/new.png" OR NOT EXISTS "${TEST_DIR}/new.tsv")
  message(FATAL_ERROR "New output and manifest were not created")
endif()
run_cli(0 "^$" compile -o "${TEST_DIR}/build/images/out.png"
        --deps "${TEST_DIR}/build/deps/compile.tsv")
run_cli(0 "^$" check --deps "${TEST_DIR}/check/deps/check.tsv")
execute_process(
  COMMAND "${TEXEL_CLI}" check --deps - entry.pxl --asset-root "${ASSET_ROOT}"
  RESULT_VARIABLE result OUTPUT_FILE "${TEST_DIR}/stdout.tsv" ERROR_VARIABLE stderr
  ENCODING UTF8)
if(NOT "${result}" STREQUAL "0" OR NOT "${stderr}" STREQUAL "")
  message(FATAL_ERROR "Unexpected check --deps - result: ${result}; stderr=${stderr}")
endif()
file(READ "${TEST_DIR}/stdout.tsv" stdout HEX)
file(READ "${TEST_DIR}/check/deps/check.tsv" manifest HEX)
if(stdout STREQUAL "" OR NOT stdout STREQUAL manifest)
  message(FATAL_ERROR "check --deps - must emit the same nonempty bytes as check --deps FILE")
endif()
run_cli(2 "CLI004: --deps 路径占用了内部文件的命名空间" check
        --deps "${TEST_DIR}/.texel-lock.reserved")
run_cli(2 "CLI004: 输出路径占用了内部文件的命名空间" compile
        -o "${TEST_DIR}/before-lock-dir/.texel-lock.reserved/out.png")
run_cli(2 "CLI004: --deps 路径占用了内部文件的命名空间" compile
        -o "${TEST_DIR}/before-png-dir/out.png"
        --deps "${TEST_DIR}/before-deps-dir/.texel-lock.reserved/report.tsv")
run_cli(2 "CLI004: --deps 路径占用了内部文件的命名空间" check
        --deps "${TEST_DIR}/before-check-dir/old.texel-lock/report.tsv")
foreach(parent before-lock-dir before-png-dir before-deps-dir before-check-dir)
  if(EXISTS "${TEST_DIR}/${parent}")
    message(FATAL_ERROR "Reserved path caused an output parent to be created: ${parent}")
  endif()
endforeach()
run_cli(0 "^$" check --deps "${TEST_DIR}/report.texel-lock-notes.tsv")
run_cli(0 "^$" compile -o "${TEST_DIR}/image.texel-lock-notes.png"
        --deps "${TEST_DIR}/accepted/accepted/report.texel-tmp.12-3.notes.tsv")
run_cli(2 "CLI004: 输出路径占用了内部文件的命名空间" compile
        -o "${TEST_DIR}/image.png.texel-lock")
run_cli(2 "CLI004: --deps 路径占用了内部文件的命名空间" check
        --deps "${TEST_DIR}/report.tsv.texel-bak.12-3")
run_cli(4 "CLI003" compile -o "${TEST_DIR}/nested-a/out.png"
        --deps "${TEST_DIR}/nested-a/out.png/child.tsv")
run_cli(4 "CLI003" compile -o "${TEST_DIR}/nested-b/deps.tsv/child.png"
        --deps "${TEST_DIR}/nested-b/deps.tsv")
if(EXISTS "${TEST_DIR}/nested-a" OR EXISTS "${TEST_DIR}/nested-b")
  message(FATAL_ERROR "Nested output targets caused directories to be created")
endif()
if(NOT EXISTS "${TEST_DIR}/build/images/out.png"
   OR NOT EXISTS "${TEST_DIR}/build/deps/compile.tsv"
   OR NOT EXISTS "${TEST_DIR}/check/deps/check.tsv")
  message(FATAL_ERROR "Missing output parents were not created")
endif()
run_cli(2 "CLI004: --deps 路径是一个目录" compile -o "${TEST_DIR}/untouched/out.png"
        --deps "${TEST_DIR}/directory")
if(EXISTS "${TEST_DIR}/untouched")
  message(FATAL_ERROR "An invalid manifest target caused a parent to be created")
endif()
if(NOT WIN32)
  string(REPEAT "x" 251 long_name)
  set(long_png "${TEST_DIR}/${long_name}.png")
  set(long_deps "${TEST_DIR}/${long_name}.tsv")
  run_cli(0 "^$" compile -o "${long_png}" --deps "${long_deps}")
  file(GLOB before "${TEST_DIR}/.texel-lock.*")
  run_cli(0 "^$" compile -o "${TEST_DIR}/./${long_name}.png" --deps "${long_deps}")
  file(GLOB after "${TEST_DIR}/.texel-lock.*")
  if(NOT before STREQUAL after OR NOT EXISTS "${long_png}" OR NOT EXISTS "${long_deps}")
    message(FATAL_ERROR "Long targets did not publish with stable lock names")
  endif()
endif()
run_cli(2 "CLI004: 输出路径是一个目录" compile -o "${TEST_DIR}/directory")
run_cli(2 "CLI004: --deps 路径是一个目录" check --deps "${TEST_DIR}/directory")

# A self-referential link fails the target query even though its sibling temp path is writable.
# Symlink creation may be unavailable on Windows without the required privileges.
file(CREATE_LINK "loop" "${TEST_DIR}/loop" SYMBOLIC RESULT link_result)
if(link_result STREQUAL "0")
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
else()
  message(STATUS "Symlink assertions skipped: ${link_result}")
endif()

# A non-directory parent is a host query error on POSIX.
if(NOT WIN32)
  run_cli(4 "CLI003: I/O 失败: .*无法查询目标" compile -o "${TEST_DIR}/new.png/child")
  run_cli(4 "CLI003: I/O 失败: .*无法查询目标" check --deps "${TEST_DIR}/new.tsv/child")
endif()

# A logical entry alias still protects the physical source from either output.
file(MAKE_DIRECTORY "${TEST_DIR}/assets")
configure_file("${ASSET_ROOT}/entry.pxl" "${TEST_DIR}/assets/source.pxl" COPYONLY)
set(ASSET_ROOT "${TEST_DIR}/assets")
file(CREATE_LINK "source.pxl" "${ASSET_ROOT}/entry.pxl" SYMBOLIC RESULT alias_result)
if(alias_result STREQUAL "0")
  file(SHA256 "${ASSET_ROOT}/source.pxl" original)
  run_cli(2 "CLI002: 输出路径与源文件相同" compile -o "${ASSET_ROOT}/source.pxl")
  run_cli(2 "CLI002: --deps 路径与源文件相同" check --deps "${ASSET_ROOT}/source.pxl")
  file(SHA256 "${ASSET_ROOT}/source.pxl" current)
  if(NOT current STREQUAL original)
    message(FATAL_ERROR "Publication changed the physical source")
  endif()
else()
  message(STATUS "Entry alias assertions skipped: ${alias_result}")
endif()

file(REMOVE_RECURSE "${TEST_DIR}")
