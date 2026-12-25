#include "png/writer.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>

#include "core/doc.h"
#include "png/deflate.h"
#include "png/reader.h"

namespace texel {
namespace {

constexpr char kSignature[8] = {static_cast<char>(0x89), 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};

void append_uint32(std::string& out, std::uint32_t value) {
  out.push_back(static_cast<char>((value >> 24) & 0xFFu));
  out.push_back(static_cast<char>((value >> 16) & 0xFFu));
  out.push_back(static_cast<char>((value >> 8) & 0xFFu));
  out.push_back(static_cast<char>(value & 0xFFu));
}

void append_chunk(std::string& out, const char* type, const std::string& data) {
  append_uint32(out, static_cast<std::uint32_t>(data.size()));
  const std::size_t crc_start = out.size();
  out.append(type, 4);
  out.append(data);
  append_uint32(out, png_crc32(out, crc_start, 4 + data.size()));
}

}  // namespace

std::string encode_png(int width, int height, const std::uint8_t* rgba) {
  if (width < 1 || width > kMaxDimension) {
    throw std::invalid_argument("width 越界: " + std::to_string(width));
  }
  if (height < 1 || height > kMaxDimension) {
    throw std::invalid_argument("height 越界: " + std::to_string(height));
  }
  const std::int64_t area = static_cast<std::int64_t>(width) * static_cast<std::int64_t>(height);
  if (area > kMaxArea) {
    // 与解码侧用同一个面积上界：只校验单边就会写出自己 reader 以 PXL006 拒绝的 PNG。
    throw std::invalid_argument("像素面积越界: " + std::to_string(width) + "x" +
                                std::to_string(height) + " = " + std::to_string(area) +
                                " 超过 2^22");
  }
  if (rgba == nullptr) throw std::invalid_argument("rgba 为空");

  const std::size_t stride = static_cast<std::size_t>(width) * 4;
  std::string scanlines(static_cast<std::size_t>(height) * (1 + stride), '\0');
  std::size_t source = 0;
  std::size_t destination = 0;
  for (int row = 0; row < height; ++row) {
    scanlines[destination++] = '\0';  // 行过滤器恒为 None：输出流因此不依赖压缩启发式
    std::copy(rgba + source, rgba + source + stride,
              scanlines.begin() + static_cast<std::ptrdiff_t>(destination));
    source += stride;
    destination += stride;
  }

  const std::string compressed = zlib_deflate(scanlines);

  std::string ihdr;
  ihdr.reserve(13);
  append_uint32(ihdr, static_cast<std::uint32_t>(width));
  append_uint32(ihdr, static_cast<std::uint32_t>(height));
  ihdr.push_back(8);  // 位深
  ihdr.push_back(6);  // 色彩类型：RGBA
  ihdr.push_back(0);  // 压缩方法
  ihdr.push_back(0);  // 过滤方法
  ihdr.push_back(0);  // 交错：无

  std::string out;
  out.reserve(compressed.size() + 64);
  out.append(kSignature, 8);
  append_chunk(out, "IHDR", ihdr);
  append_chunk(out, "IDAT", compressed);
  append_chunk(out, "IEND", std::string());
  return out;
}

}  // namespace texel
