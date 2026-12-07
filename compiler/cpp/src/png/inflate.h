#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace texel {

// 把恰好一个 zlib 流充气到恰好 expected 字节。长度、Adler-32、流尾剩余字节任何一项不符都 PXL006。
// 为什么把 expected 交给解压而不是解完再比：解压器必须在产出第一个超额字节时停下，否则一个压缩
// 炸弹会先吃光内存再轮到判长度（与 Java Inflater 的定长写入是同一条边界）。
std::vector<std::uint8_t> inflate_zlib_exact(const std::string& compressed, std::size_t expected);

}  // namespace texel
