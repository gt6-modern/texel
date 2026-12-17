#pragma once

#include <cstdint>
#include <string>

namespace texel {

// 把文本渲染成单行：控制字符与"会被当成换行"的码点一律 \uXXXX 转义。
std::string escape_line(const std::string& text);

// 单码点的诊断写法：控制字符转义，其余原样。
std::string describe_code_point(std::uint32_t code_point);

}  // namespace texel