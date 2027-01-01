file(REMOVE_RECURSE "${TEST_DIR}")
file(MAKE_DIRECTORY "${TEST_DIR}/directory")

include("${CMAKE_CURRENT_LIST_DIR}/cli_output_probe_common.cmake")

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

# Empty string arguments must not be treated as absence. CMake drops empty elements when
# a variable such as ${ARGN} is expanded into execute_process COMMAND, so run_cli cannot
# forward "" and these invocations are spelled out directly.
execute_process(
  COMMAND "${TEXEL_CLI}" check -o "" entry.pxl --asset-root "${ASSET_ROOT}"
  RESULT_VARIABLE result OUTPUT_VARIABLE stdout ERROR_VARIABLE stderr
  ENCODING UTF8)
if(NOT "${result}" STREQUAL "2" OR NOT stderr MATCHES "CLI004: check 不接受输出路径")
  message(FATAL_ERROR "Unexpected check -o empty result: ${result}; stderr=${stderr}")
endif()
execute_process(
  COMMAND "${TEXEL_CLI}" compile -o "" -o "${TEST_DIR}/duplicate.png"
          entry.pxl --asset-root "${ASSET_ROOT}"
  RESULT_VARIABLE result OUTPUT_VARIABLE stdout ERROR_VARIABLE stderr
  ENCODING UTF8)
if(NOT "${result}" STREQUAL "2" OR NOT stderr MATCHES "只能给出一个输出参数")
  message(FATAL_ERROR "Unexpected duplicate -o result: ${result}; stderr=${stderr}")
endif()
if(EXISTS "${TEST_DIR}/duplicate.png")
  message(FATAL_ERROR "Duplicate -o must not write an output file")
endif()
execute_process(
  COMMAND "${TEXEL_CLI}" check "" entry.pxl --asset-root "${ASSET_ROOT}"
  RESULT_VARIABLE result OUTPUT_VARIABLE stdout ERROR_VARIABLE stderr
  ENCODING UTF8)
if(NOT "${result}" STREQUAL "2" OR NOT stderr MATCHES "只接受一个入口")
  message(FATAL_ERROR "Unexpected two-entry result: ${result}; stderr=${stderr}")
endif()
execute_process(
  COMMAND "${TEXEL_CLI}" check "" --asset-root "${ASSET_ROOT}"
  RESULT_VARIABLE result OUTPUT_VARIABLE stdout ERROR_VARIABLE stderr
  ENCODING UTF8)
if(NOT "${result}" STREQUAL "3" OR NOT stderr MATCHES "PXL008")
  message(FATAL_ERROR "Unexpected empty-entry result: ${result}; stderr=${stderr}")
endif()

# A non-directory parent is a host query error on POSIX.
if(NOT WIN32)
  run_cli(4 "CLI003: I/O 失败: .*无法查询目标" compile -o "${TEST_DIR}/new.png/child")
  run_cli(4 "CLI003: I/O 失败: .*无法查询目标" check --deps "${TEST_DIR}/new.tsv/child")
endif()



# NTFS compares names with the NLS simple-uppercase table, so Σ.png and σ.png (and
# Р.png / р.png) name the same file even before either exists. The two outputs must be
# rejected as CLI002 instead of one silently overwriting the other.
if(WIN32)
    run_cli(2 "CLI002: " compile -o "${TEST_DIR}/Σ.png" --deps "${TEST_DIR}/σ.png")
    run_cli(2 "CLI002: " compile -o "${TEST_DIR}/Р.png" --deps "${TEST_DIR}/р.png")
    # NTFS $UpCase 只覆盖 BMP：增补平面字母 𐐨 (U+10428) 与 𐐀 (U+10400) 是两个不同的文件。
    # LCMapStringEx 把代理对折成同一键会误报 CLI002，所以这里必须成功并产出两个文件。
    run_cli(0 "^$" compile -o "${TEST_DIR}/𐐀.png" --deps "${TEST_DIR}/𐐨.png")
    if(NOT EXISTS "${TEST_DIR}/𐐀.png" OR NOT EXISTS "${TEST_DIR}/𐐨.png")
      message(FATAL_ERROR "Non-BMP target spellings must produce two distinct files")
    endif()
    foreach(name Σ σ Р р)
        if(EXISTS "${TEST_DIR}/${name}.png")
            message(FATAL_ERROR "Conflicting unicode targets wrote a file: ${name}.png")
        endif()
    endforeach()
endif()

file(REMOVE_RECURSE "${TEST_DIR}")
