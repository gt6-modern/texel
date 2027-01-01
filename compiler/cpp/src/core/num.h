#pragma once

#include <cstdint>
#include <string>

namespace texel {

struct NumInfo {
  bool integral = false;
  bool in_range = false;
  std::int64_t value = 0;
};

// 精确十进制分析：绝不先转成二进制浮点，否则 1.0000000000000001 会被当成 1。
NumInfo analyze_number(const std::string& lexeme);

}  // namespace texel