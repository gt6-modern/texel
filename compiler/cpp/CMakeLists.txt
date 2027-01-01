cmake_minimum_required(VERSION 3.20)
project(texel_cpp VERSION 0.1.0 LANGUAGES CXX C)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# MSVC 把 -Wall 当 /Wall、把 -Wextra 当 /Wextra 并**直接报错** D8021（不是警告），
# 所以告警档必须按编译器分派；否则 Windows 上连构建都过不去。
if(MSVC)
  # /utf-8 是必需的：源码是 UTF-8 无 BOM，而 zh-CN 的 MSVC 默认按代码页 936 读源码，
  # 中文注释会被解成乱码并吃掉行结构（C4819 之后紧跟 C2059 一类语法错误）。
  # 它同时把执行字符集钉成 UTF-8，诊断文本的字节才与 Linux 侧一致。
  set(TEXEL_WARNINGS /W4 /permissive- /utf-8)
  # MSVC 对 fopen/strncpy 一族默认报 C4996（“unsafe”），而项目要的是**零警告**构建。
  # fopen_s 会把代码钉死在 MSVC 上，所以按官方建议关掉这组弃用告警。
  add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
  # 规范允许的引用深度上限是 64 层，会话编译按层递归。MSVC Debug 的每层栈帧约 16 KB
  # （Debug 迭代器与 /GS 保护填空），默认 1 MiB 栈在深度 64 处直接 STACK_OVERFLOW；
  # Release 约 1 KB/层不触发。把栈提到 8 MiB，让 Debug 与 Release 的可达深度一致——
  # 否则「Debug 构建跑不过自己的语料」会被误读成语法缺陷。
  add_link_options(/STACK:8388608)
else()
  set(TEXEL_WARNINGS -Wall -Wextra)
endif()

# 非 MSVC 构建默认隐藏符号：C ABI 的导出必须由 TEXEL_API（visibility("default")）显式给出，
# 否则动态库的导出表为空，只有 dllexport 的 Windows 侧才能被发现。
if(NOT MSVC)
  set(CMAKE_CXX_VISIBILITY_PRESET hidden)
  set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)
endif()

# 源码清单只写一份：静态库（UE 直接链）与动态库（Unity P/Invoke）是同一批对象。
set(TEXEL_CORE_SOURCES
  src/core/error.cpp
  src/core/utf8.cpp
  src/core/json.cpp
  src/core/num.cpp
  src/core/text.cpp
  src/core/logical_path.cpp
  src/core/sha256.cpp
  src/core/resolver.cpp
  src/core/manifest.cpp
  src/core/bind.cpp
  src/core/graph.cpp
  src/core/session.cpp
  src/core/parser.cpp
  src/core/validator.cpp
  src/raster/raster.cpp
  src/raster/renderer.cpp
  src/png/inflate.cpp
  src/png/reader.cpp
  src/png/deflate.cpp
  src/png/writer.cpp
  src/cli/capabilities.cpp)

add_library(texel_core_objects OBJECT ${TEXEL_CORE_SOURCES})
set_target_properties(texel_core_objects PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(texel_core_objects PUBLIC src include)
target_compile_options(texel_core_objects PRIVATE ${TEXEL_WARNINGS})

# C ABI 的实现（capi.cpp）单独成两个对象库：静态库与动态库各收一份，导出标记必须不同。
# 静态库那一份不能带 dllexport，否则链它的可执行文件也会导出一套 texel_* 并生成 .exp/.lib；
# 动态库那一份才定义 TEXEL_BUILDING，让 TEXEL_API 展开成平台对应的导出标记。
add_library(texel_capi_static_objects OBJECT src/capi.cpp)
set_target_properties(texel_capi_static_objects PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(texel_capi_static_objects PUBLIC src include)
target_compile_options(texel_capi_static_objects PRIVATE ${TEXEL_WARNINGS})

add_library(texel_capi_shared_objects OBJECT src/capi.cpp)
set_target_properties(texel_capi_shared_objects PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(texel_capi_shared_objects PUBLIC src include)
target_compile_options(texel_capi_shared_objects PRIVATE ${TEXEL_WARNINGS})
target_compile_definitions(texel_capi_shared_objects PRIVATE TEXEL_BUILDING)

# 静态库：UE 的 Build.cs 可以直接链它。
add_library(texel_core_cpp STATIC $<TARGET_OBJECTS:texel_core_objects> $<TARGET_OBJECTS:texel_capi_static_objects>)
target_include_directories(texel_core_cpp PUBLIC src include)

# 动态库：Unity 的 P/Invoke 只能加载动态库，静态库对它没有意义。
add_library(texel_c SHARED $<TARGET_OBJECTS:texel_core_objects> $<TARGET_OBJECTS:texel_capi_shared_objects>)
target_include_directories(texel_c PUBLIC include)
set_target_properties(texel_c PROPERTIES OUTPUT_NAME texel_c)

add_executable(texel-compiler-cpp src/cli/main.cpp)
target_link_libraries(texel-compiler-cpp PRIVATE texel_core_cpp)
target_compile_options(texel-compiler-cpp PRIVATE ${TEXEL_WARNINGS})

enable_testing()
add_executable(core_tests tests/core_tests.cpp)
target_link_libraries(core_tests PRIVATE texel_core_cpp)
target_compile_options(core_tests PRIVATE ${TEXEL_WARNINGS})
add_test(NAME core_tests COMMAND core_tests)

add_executable(logical_path_tests tests/logical_path_tests.cpp)
target_link_libraries(logical_path_tests PRIVATE texel_core_cpp)
target_compile_options(logical_path_tests PRIVATE ${TEXEL_WARNINGS})
add_test(NAME logical_path_tests COMMAND logical_path_tests)

add_executable(sha256_tests tests/sha256_tests.cpp)
target_link_libraries(sha256_tests PRIVATE texel_core_cpp)
target_compile_options(sha256_tests PRIVATE ${TEXEL_WARNINGS})
add_test(NAME sha256_tests COMMAND sha256_tests)

add_executable(resolver_tests tests/resolver_tests.cpp)
target_link_libraries(resolver_tests PRIVATE texel_core_cpp)
target_compile_options(resolver_tests PRIVATE ${TEXEL_WARNINGS})
add_test(NAME resolver_tests COMMAND resolver_tests)
# 没有符号链接权限时该测试返回 77：报 Skipped，而不是以 0xC0000409 崩掉。
set_tests_properties(resolver_tests PROPERTIES SKIP_RETURN_CODE 77)

# Windows 专属门禁：junction / 硬链接 / 大小写折叠只有在这个平台上才有意义
# （AGENTS.md：平台相关的门禁必须在它所声称的平台上跑）。
if(WIN32)
  add_executable(windows_resolver_tests tests/windows_resolver_tests.cpp)
  target_link_libraries(windows_resolver_tests PRIVATE texel_core_cpp)
  target_compile_options(windows_resolver_tests PRIVATE ${TEXEL_WARNINGS})
  add_test(NAME windows_resolver_tests COMMAND windows_resolver_tests)
endif()

add_executable(raster_probe tests/raster_probe.cpp)
target_link_libraries(raster_probe PRIVATE texel_core_cpp)
target_compile_options(raster_probe PRIVATE ${TEXEL_WARNINGS})
add_test(NAME raster_probe COMMAND raster_probe)

target_compile_definitions(
  texel_core_cpp PUBLIC TEXEL_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}/../..")
add_executable(manifest_tests tests/manifest_tests.cpp)
target_link_libraries(manifest_tests PRIVATE texel_core_cpp)
target_compile_options(manifest_tests PRIVATE ${TEXEL_WARNINGS})
add_test(NAME manifest_tests COMMAND manifest_tests)

add_executable(validator_probe tests/validator_probe.cpp)
target_link_libraries(validator_probe PRIVATE texel_core_cpp)
target_compile_options(validator_probe PRIVATE ${TEXEL_WARNINGS})
add_test(NAME validator_probe COMMAND validator_probe "${CMAKE_CURRENT_SOURCE_DIR}/../../spec/conformance/v1/cases/single-fill-4x4/entry.pxl")

add_executable(bind_tests tests/bind_tests.cpp)
target_link_libraries(bind_tests PRIVATE texel_core_cpp)
target_compile_options(bind_tests PRIVATE ${TEXEL_WARNINGS})
add_test(NAME bind_tests COMMAND bind_tests)

# png_probe 是手工探针（decode/header/roundtrip），不自己判期望值：真实的像素校验在语料门禁里
# （对每个正例的 input.png 比较解码尺寸和 RGBA8 摘要）。这里另登记一条 smoke。
add_executable(png_probe tests/png_probe.cpp)
target_link_libraries(png_probe PRIVATE texel_core_cpp)
target_compile_options(png_probe PRIVATE ${TEXEL_WARNINGS})
add_test(NAME png_probe_smoke COMMAND png_probe decode
         "${CMAKE_CURRENT_SOURCE_DIR}/../../spec/conformance/cases/negative/neg-palette-overflow/input.png")

# C ABI 的宿主侧证据：这一项用 C11 编译，专门证明 texel.h 没有 C++ 依赖。
add_executable(abi_smoke tests/abi_smoke.c)
target_include_directories(abi_smoke PRIVATE include)
target_link_libraries(abi_smoke PRIVATE texel_core_cpp)
set_target_properties(abi_smoke PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(abi_smoke PRIVATE ${TEXEL_WARNINGS})
add_test(NAME abi_smoke COMMAND abi_smoke)

# 动态库侧的同一份 C11 宿主证据：走 texel_c.dll 导入库，证明导出的 C ABI 真能被宿主解析。
add_executable(abi_shared_smoke tests/abi_smoke.c)
target_include_directories(abi_shared_smoke PRIVATE include)
target_link_libraries(abi_shared_smoke PRIVATE texel_c)
set_target_properties(abi_shared_smoke PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(abi_shared_smoke PRIVATE ${TEXEL_WARNINGS})
add_test(NAME abi_shared_smoke COMMAND abi_shared_smoke)

add_executable(graph_tests tests/graph_tests.cpp)
target_link_libraries(graph_tests PRIVATE texel_core_cpp)
target_compile_options(graph_tests PRIVATE ${TEXEL_WARNINGS})
add_test(NAME graph_tests COMMAND graph_tests)

add_test(NAME cli_output_probe_tests COMMAND ${CMAKE_COMMAND}
  "-DTEXEL_CLI=$<TARGET_FILE:texel-compiler-cpp>"
  "-DASSET_ROOT=${CMAKE_CURRENT_SOURCE_DIR}/../../spec/conformance/v1/cases/single-fill-4x4"
  "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/cli-output-probe-tests"
  -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/cli_output_probe_tests.cmake")

add_executable(cli_output_symlink_fixture tests/cli_output_symlink_fixture.cpp)
target_compile_options(cli_output_symlink_fixture PRIVATE ${TEXEL_WARNINGS})
add_test(NAME cli_output_symlink_tests COMMAND ${CMAKE_COMMAND}
  "-DTEXEL_CLI=$<TARGET_FILE:texel-compiler-cpp>"
  "-DSYMLINK_FIXTURE=$<TARGET_FILE:cli_output_symlink_fixture>"
  "-DASSET_ROOT=${CMAKE_CURRENT_SOURCE_DIR}/../../spec/conformance/v1/cases/single-fill-4x4"
  "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/cli-output-symlink-tests"
  -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/cli_output_symlink_tests.cmake")
set_tests_properties(cli_output_symlink_tests PROPERTIES
  SKIP_REGULAR_EXPRESSION "TEXEL_SYMLINK_PRIVILEGE_UNAVAILABLE")
