#pragma once

#include <string>

namespace texel {

// 输入 → 恰好一个完整的 zlib 流。全部参数写死在实现里（一个固定哈夫曼块 + 有界贪心 LZ77），
// 同一输入必然给出同一串字节（Core §9 / §10）。
std::string zlib_deflate(const std::string& input);

}  // namespace texel
