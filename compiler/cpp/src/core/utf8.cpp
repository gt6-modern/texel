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

#ifdef _WIN32
// 是否为合法 UTF-8（与 validate_utf8 同一判据，但不抛异常，供诊断文本过滤用）。
// 只有 Windows 的 error_message_utf8 需要它：POSIX 上不存在系统消息按 ACP 转窄串的问题，
// 留着会在 -Wall -Wextra 下触发 -Wunused-function。
bool is_valid_utf8(const std::string& bytes) {
  const unsigned char* data = reinterpret_cast<const unsigned char*>(bytes.data());
  std::size_t index = 0;
  while (index < bytes.size()) {
    std::uint32_t code_point = 0;
    const std::size_t length = decode_one(data + index, bytes.size() - index, &code_point);
    if (length == 0) return false;
    index += length;
  }
  return true;
}
#endif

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

std::filesystem::path path_from_utf8(const std::string& text) {
#ifdef _WIN32
  return std::filesystem::u8path(text);
#else
  return std::filesystem::path(text);
#endif
}

#ifdef _WIN32
std::string utf16_to_utf8(const wchar_t* text, std::size_t units) {
  std::string out;
  for (std::size_t i = 0; i < units; ++i) {
    std::uint32_t unit = static_cast<std::uint16_t>(text[i]);
    if (unit >= 0xD800 && unit <= 0xDBFF) {
      if (i + 1 < units) {
        const std::uint32_t low = static_cast<std::uint16_t>(text[i + 1]);
        if (low >= 0xDC00 && low <= 0xDFFF) {
          append_code_point(out, 0x10000 + ((unit - 0xD800) << 10) + (low - 0xDC00));
          ++i;
          continue;
        }
      }
      // 未配对的高代理项：不是合法码点，写成 U+FFFD（绝不产生 ED A0 80 这种非法 UTF-8）。
      append_code_point(out, 0xFFFD);
      continue;
    }
    if (unit >= 0xDC00 && unit <= 0xDFFF) {
      append_code_point(out, 0xFFFD);
      continue;
    }
    append_code_point(out, unit);
  }
  return out;
}

bool utf16_to_utf8_strict(const wchar_t* text, std::size_t units, std::string* out) {
  std::string result;
  for (std::size_t i = 0; i < units; ++i) {
    const std::uint32_t unit = static_cast<std::uint16_t>(text[i]);
    if (unit >= 0xD800 && unit <= 0xDBFF) {
      if (i + 1 >= units) return false;
      const std::uint32_t low = static_cast<std::uint16_t>(text[i + 1]);
      if (low < 0xDC00 || low > 0xDFFF) return false;
      append_code_point(result, 0x10000 + ((unit - 0xD800) << 10) + (low - 0xDC00));
      ++i;
      continue;
    }
    if (unit >= 0xDC00 && unit <= 0xDFFF) return false;
    append_code_point(result, unit);
  }
  out->swap(result);
  return true;
}
#endif

// 目录项名 -> UTF-8 字节串，不抛异常：.string() 在 Windows 上会按当前代码页转换，遇到
// 不可表示的字符直接抛；u8string() 遇到孤立代理项同样抛。这里先取 native()，宽字符平台
// 按 UTF-16 码元手工编码成 UTF-8（不经过任何代码页），窄字符平台本就是字节串。
std::string path_to_utf8(const std::filesystem::path& path) {
  const std::filesystem::path::string_type& native = path.native();
#ifdef _WIN32
  return utf16_to_utf8(native.c_str(), native.size());
#else
  return std::string(native.begin(), native.end());
#endif
}

std::string error_message_utf8(const std::error_code& code) {
#ifndef _WIN32
  (void)code;
  return code.message();
#else
  const std::string message = code.message();
  if (is_valid_utf8(message)) return message;
  // MSVC 把系统消息按 ACP 译成窄串：只保留 ASCII 片段，丢弃无法解释的字节。
  std::string ascii;
  for (const char ch : message) {
    const unsigned char byte = static_cast<unsigned char>(ch);
    if (byte >= 0x20 && byte < 0x7F) ascii.push_back(ch);
  }
  while (!ascii.empty() && ascii.back() == ' ') ascii.pop_back();
  return ascii;
#endif
}

}  // namespace texel
