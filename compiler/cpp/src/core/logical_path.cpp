#include "core/logical_path.h"

#include <cstdint>
#include <string>
#include <vector>

#include "core/error.h"

namespace texel {
namespace {

constexpr std::size_t kMaxSegment = 255;
constexpr std::size_t kMaxTotal = 4096;

// 规范按 Java 的 char（UTF-16 码元）逐位判定，非法字符的诊断文本也按码元打印。
// 因此这里先把 UTF-8 解成码元序列，而不是直接遍历字节，否则星平面字符的消息会分叉。
std::vector<std::uint32_t> utf16_units(const std::string& text) {
  std::vector<std::uint32_t> units;
  std::size_t index = 0;
  while (index < text.size()) {
    unsigned char lead = static_cast<unsigned char>(text[index]);
    std::uint32_t code = 0;
    int extra = 0;
    if (lead < 0x80) {
      code = lead;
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
      // 输入的 UTF-8 合法性已由 JSON 层保证；这里按替换字符兜底，不让诊断路径崩。
      units.push_back('?');
      ++index;
      continue;
    }
    if (extra > 0 && index + static_cast<std::size_t>(extra) >= text.size()) {
      units.push_back('?');
      ++index;
      continue;
    }
    for (int step = 1; step <= extra; ++step) {
      code = (code << 6) | (static_cast<unsigned char>(text[index + static_cast<std::size_t>(step)]) & 0x3F);
    }
    index += static_cast<std::size_t>(extra) + 1;
    if (code >= 0x10000) {
      code -= 0x10000;
      units.push_back(0xD800 + (code >> 10));
      units.push_back(0xDC00 + (code & 0x3FF));
    } else {
      units.push_back(code);
    }
  }
  return units;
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

std::vector<std::string> check_shape(const std::string& text) {
  if (text.empty()) {
    escape("逻辑路径为空");
  }
  for (std::uint32_t unit : utf16_units(text)) {
    if (!is_allowed(unit)) {
      escape("逻辑路径出现非法字符 " + describe(unit) + "（只允许 a-z 0-9 - _ . /）");
    }
  }
  if (text.front() == '/') {
    escape("逻辑路径不得以 / 开头: " + text);
  }
  if (text.back() == '/') {
    escape("逻辑路径不得以 / 结尾: " + text);
  }
  std::vector<std::string> segments;
  std::string current;
  for (char ch : text) {
    if (ch == '/') {
      segments.push_back(current);
      current.clear();
      continue;
    }
    current.push_back(ch);
  }
  segments.push_back(current);
  for (const std::string& segment : segments) {
    if (segment.empty()) {
      escape("逻辑路径含空段: " + text);
    }
    if (segment.size() > kMaxSegment) {
      escape("路径段超过 " + std::to_string(kMaxSegment) + " 字节: " + segment);
    }
    if (segment == ".") {
      escape("逻辑路径不得出现 . 段: " + text);
    }
  }
  return segments;
}

}  // namespace

std::string logical_path_normalize(const std::string& text) {
  std::vector<std::string> segments = check_shape(text);
  std::vector<std::string> stack;
  for (const std::string& segment : segments) {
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
  std::string normalized;
  for (std::size_t index = 0; index < stack.size(); ++index) {
    if (index > 0) {
      normalized.push_back('/');
    }
    normalized += stack[index];
  }
  if (normalized.size() > kMaxTotal) {
    escape("逻辑路径超过 " + std::to_string(kMaxTotal) + " 字节: " + std::to_string(normalized.size()));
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
