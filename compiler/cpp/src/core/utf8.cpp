#include "core/utf8.h"

#include "core/codes.h"
#include "core/error.h"

namespace texel {
namespace {

struct Decoded {
  std::uint32_t code_point;
  std::size_t length;
};

// 返回序列长度；0 表示非法（过长编码、代理项、超出 U+10FFFF、截断）。
std::size_t decode_one(const unsigned char* data, std::size_t size, std::uint32_t* out) {
  const unsigned char lead = data[0];
  if (lead < 0x80) {
    *out = lead;
    return 1;
  }
  std::size_t length = 0;
  std::uint32_t value = 0;
  std::uint32_t minimum = 0;
  if ((lead & 0xE0) == 0xC0) {
    length = 2;
    value = lead & 0x1Fu;
    minimum = 0x80;
  } else if ((lead & 0xF0) == 0xE0) {
    length = 3;
    value = lead & 0x0Fu;
    minimum = 0x800;
  } else if ((lead & 0xF8) == 0xF0) {
    length = 4;
    value = lead & 0x07u;
    minimum = 0x10000;
  } else {
    return 0;
  }
  if (size < length) return 0;
  for (std::size_t index = 1; index < length; ++index) {
    const unsigned char next = data[index];
    if ((next & 0xC0) != 0x80) return 0;
    value = (value << 6) | (next & 0x3Fu);
  }
  if (value < minimum || value > 0x10FFFF) return 0;
  if (value >= 0xD800 && value <= 0xDFFF) return 0;
  *out = value;
  return length;
}

}  // namespace

std::string validate_utf8(const std::string& bytes) {
  const unsigned char* data = reinterpret_cast<const unsigned char*>(bytes.data());
  std::size_t index = 0;
  while (index < bytes.size()) {
    std::uint32_t code_point = 0;
    const std::size_t length = decode_one(data + index, bytes.size() - index, &code_point);
    if (length == 0) throw PxlException{PxlError{codes::k001, "文本不是合法 UTF-8"}};
    index += length;
  }
  return bytes;
}

void append_code_point(std::string& out, std::uint32_t code_point) {
  if (code_point < 0x80) {
    out.push_back(static_cast<char>(code_point));
  } else if (code_point < 0x800) {
    out.push_back(static_cast<char>(0xC0 | (code_point >> 6)));
    out.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
  } else if (code_point < 0x10000) {
    out.push_back(static_cast<char>(0xE0 | (code_point >> 12)));
    out.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
  } else {
    out.push_back(static_cast<char>(0xF0 | (code_point >> 18)));
    out.push_back(static_cast<char>(0x80 | ((code_point >> 12) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
  }
}

std::size_t utf16_units(const char* data, std::size_t bytes) {
  const unsigned char* raw = reinterpret_cast<const unsigned char*>(data);
  std::size_t index = 0;
  std::size_t units = 0;
  while (index < bytes) {
    std::uint32_t code_point = 0;
    const std::size_t length = decode_one(raw + index, bytes - index, &code_point);
    if (length == 0) {
      ++units;
      ++index;
      continue;
    }
    units += code_point >= 0x10000 ? 2 : 1;
    index += length;
  }
  return units;
}

}  // namespace texel