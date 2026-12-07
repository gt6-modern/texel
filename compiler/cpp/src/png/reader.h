#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace texel {

// 解码结果：行主序 RGBA8，rgba.size() 恒为 4 × width × height。
struct PngImage {
  int width = 0;
  int height = 0;
  std::vector<std::uint8_t> rgba;
};

// 只读 IHDR 得到的宽高：供"解码预算"先判后解（Core §10.2 的像素预算按解码工作量计）。
struct PngHeader {
  int width = 0;
  int height = 0;
};

// 只看前 8 字节是不是 PNG 签名，不做任何结构判断：asset 层用它区分"声明 png 却不是 PNG"
// 与"PNG 不合法"（两个码的边界）。
bool has_png_signature(const std::string& bytes);

PngHeader read_png_header(const std::string& bytes);

// 严格按 Core §8.5 的封闭规则解码；任何违规都抛 PXL006，不做静默降位深或静默转换。
PngImage decode_png(const std::string& bytes);

// chunk CRC-32（IEEE 802.3）。编解码两侧共用同一份实现：CRC 是 PNG 容器层的原语，
// 两处各抄一遍等于给"同一个 chunk 两个实现判出两种结果"留口子。
std::uint32_t png_crc32(const std::string& bytes, std::size_t offset, std::size_t length);

}  // namespace texel
