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
