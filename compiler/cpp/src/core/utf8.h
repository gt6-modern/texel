#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace texel {

// 严格 UTF-8 校验（REPORT 策略）：非法字节序列以 PXL001 显式失败，绝不替换成 U+FFFD。
std::string validate_utf8(const std::string& bytes);

void append_code_point(std::string& out, std::uint32_t code_point);

// 前缀的 UTF-16 码元数：JSON 语法错的偏移量按 Java 的 char 下标计，不是字节数。
std::size_t utf16_units(const char* data, std::size_t bytes);

}  // namespace texel