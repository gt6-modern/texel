#pragma once

#include <cstdint>
#include <string>

namespace texel {

// RGBA8（行主序，4 × width × height 字节）→ PNG。按 Core §10 固定形态：8 bit、色彩类型 6、
// 非交错、每行过滤器恒为 0，chunk 只有 IHDR / IDAT / IEND，同一输入两次输出字节相同。
// 尺寸越界或 rgba 为空按调用方错误处理（抛 std::invalid_argument）——那是内部契约违例，
// 不是输入 PNG 不合法，不该冒充 PXL006。
std::string encode_png(int width, int height, const std::uint8_t* rgba);

}  // namespace texel
