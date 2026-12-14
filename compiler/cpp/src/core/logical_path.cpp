#include "core/logical_path.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "core/error.h"

namespace texel {
namespace {

constexpr std::size_t kMaxSegment = 255;
constexpr std::size_t kMaxTotal = 4096;

// 诊断按 Java 的首个 UTF-16 码元打印。合法路径全是 ASCII，只对非 ASCII 字节解码。
std::uint32_t next_utf16_unit(std::string_view text, std::size_t index) {
  const auto lead = static_cast<unsigned char>(text[index++]);
  std::uint32_t code = 0;
  std::size_t extra = 0;
  if (lead < 0x80) {
    return lead;
  } else if ((lead & 0xE0) == 0xC0) {
    code = lead & 0x1F;
    extra = 1;
  } else if ((lead & 0xF0) == 0xE0) {
    code = lead & 0x0F;
    extra = 2;
  } else if ((lead & 0xF8) == 0xF0) {
    code = lead & 0x07;
    extra = 3;
  } else {
    return '?';
  }
  if (extra > text.size() - index) return '?';
  for (std::size_t step = 0; step < extra; ++step) {
    code = (code << 6) | (static_cast<unsigned char>(text[index++]) & 0x3F);
  }
  return code >= 0x10000 ? 0xD800 + ((code - 0x10000) >> 10) : code;
}

bool is_allowed(std::uint32_t unit) {
  return (unit >= 'a' && unit <= 'z') || (unit >= '0' && unit <= '9') || unit == '-' ||
         unit == '_' || unit == '.' || unit == '/';
}

std::string hex4(std::uint32_t value) {
  static const char kDigits[] = "0123456789ABCDEF";
  std::string out;
  for (int shift = 12; shift >= 0; shift -= 4) {
    out.push_back(kDigits[(value >> shift) & 0xF]);
  }
  return out;
}

std::string describe(std::uint32_t unit) {
  if (unit == '\\') {
    return "反斜杠";
  }
  if (unit >= 'A' && unit <= 'Z') {
    return std::string("大写字母 '") + static_cast<char>(unit) + "'";
  }
  if (unit < 0x20 || unit == 0x7F) {
    return "控制字符 U+" + hex4(unit);
  }
  std::string text = "'";
  if (unit < 0x80) {
    text.push_back(static_cast<char>(unit));
  } else {
    // 非 ASCII 码元本身无法用单字节表示；诊断只需要定位，按 UTF-8 重新编码更便于人读。
    std::uint32_t code = unit;
    if (code >= 0xD800 && code <= 0xDFFF) {
      // 孤立代理项**没有**合法的 UTF-8 编码：按 3 字节分支写出去就是非法序列（CESU-8），
      // 调用方按 UTF-8 解码时会拿到替换字符或直接拒绝。诊断只需要定位，改成 ASCII 转义。
      text += "\\u" + hex4(unit);
      text += "' (U+" + hex4(unit) + ")";
      return text;
    }
    if (code >= 0x80 && code < 0x800) {
      text.push_back(static_cast<char>(0xC0 | (code >> 6)));
      text.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    } else if (code >= 0x800 && code < 0x10000) {
      text.push_back(static_cast<char>(0xE0 | (code >> 12)));
      text.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
      text.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    } else {
      text.push_back('?');
    }
  }
  text += "' (U+" + hex4(unit) + ")";
  return text;
}

[[noreturn]] void escape(const std::string& message) { fail("PXL008", message); }

std::string_view next_segment(std::string_view& remaining) {
  const std::size_t slash = remaining.find('/');
  const std::string_view segment = remaining.substr(0, slash);
  remaining.remove_prefix(slash == std::string_view::npos ? remaining.size() : slash + 1);
  return segment;
}

void check_shape(const std::string& text) {
  if (text.empty()) {
    escape("逻辑路径为空");
  }
  for (std::size_t index = 0; index < text.size(); ++index) {
    const auto byte = static_cast<unsigned char>(text[index]);
    if (byte >= 0x80) {
      const auto unit = next_utf16_unit(text, index);
      escape("逻辑路径出现非法字节 0x" + hex4(byte).substr(2) + "（解码为 " + describe(unit)
             + "；只允许 a-z 0-9 - _ . /）");
    }
    if (!is_allowed(byte)) {
      escape("逻辑路径出现非法字符 " + describe(byte) + "（只允许 a-z 0-9 - _ . /）");
    }
  }
  if (text.front() == '/') {
    escape("逻辑路径不得以 / 开头: " + text);
  }
  if (text.back() == '/') {
    escape("逻辑路径不得以 / 结尾: " + text);
  }
  for (std::string_view remaining = text; !remaining.empty();) {
    const std::string_view segment = next_segment(remaining);
    if (segment.empty()) {
      escape("逻辑路径含空段: " + text);
    }
    if (segment.size() > kMaxSegment) {
      escape("路径段超过 " + std::to_string(kMaxSegment) + " 字节: " + std::string(segment));
    }
    if (segment == ".") {
      escape("逻辑路径不得出现 . 段: " + text);
    }
  }
}

}  // namespace

std::string logical_path_normalize(const std::string& text) {
  check_shape(text);
  std::vector<std::string_view> stack;
  for (std::string_view remaining = text; !remaining.empty();) {
    const std::string_view segment = next_segment(remaining);
    if (segment == "..") {
      if (stack.empty()) {
        escape("逻辑路径规范化时弹出根（字符串层逃逸）: " + text);
      }
      stack.pop_back();
      continue;
    }
    stack.push_back(segment);
  }
  if (stack.empty()) {
    escape("逻辑路径规范化后为空: " + text);
  }
  std::size_t size = stack.size() - 1;
  for (const auto segment : stack) size += segment.size();
  if (size > kMaxTotal) {
    escape("逻辑路径超过 " + std::to_string(kMaxTotal) + " 字节: " + std::to_string(size));
  }
  std::string normalized;
  normalized.reserve(size);
  for (std::size_t index = 0; index < stack.size(); ++index) {
    if (index > 0) {
      normalized.push_back('/');
    }
    normalized += stack[index];
  }
  return normalized;
}

std::string logical_path_syntax_only(const std::string& text) {
  check_shape(text);
  return text;
}

std::string logical_path_resolve(const std::string& base_document, const std::string& reference) {
  std::string directory;
  std::size_t slash = base_document.rfind('/');
  if (slash != std::string::npos) {
    directory = base_document.substr(0, slash + 1);
  }
  return logical_path_normalize(directory + reference);
}

std::string logical_path_describe(std::uint32_t unit) { return describe(unit); }

}  // namespace texel
