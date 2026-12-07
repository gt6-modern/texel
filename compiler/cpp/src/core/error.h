#pragma once

#include <string>
#include <utility>

namespace texel {

struct PxlError {
  std::string code;
  std::string detail;
};

// core 的唯一下抛类型：所有输入不合法都从这里出去，调用方靠 code 分辨类别。
struct PxlException {
  PxlError error;
};

[[noreturn]] void fail(const char* code, std::string detail);

// 规范错误行："<CODE>: <detail>"，与 Java PxlFormatException#getMessage 同形。
std::string format_error(const PxlError& error);

}  // namespace texel