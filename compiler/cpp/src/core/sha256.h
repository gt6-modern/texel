#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace texel {

// 清单与像素摘要都是小写 hex 的 SHA-256（规范 Extension §9）；自己实现以维持零依赖。
std::string sha256_hex(const std::uint8_t* data, std::size_t length);
std::string sha256_hex(const std::string& bytes);

}  // namespace texel