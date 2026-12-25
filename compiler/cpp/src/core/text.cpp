#include "core/text.h"

namespace texel {
namespace {

constexpr char kHex[] = "0123456789ABCDEF";

bool needs_escape(std::uint32_t code_point) {
  // C0、DEL 与整段 C1 控制字符（U+0080..U+009F，含 NEL U+0085）都必须转义：
  // texel.h 承诺诊断是单行 UTF-8，只有转义后 C1 才不会原样漏进 C ABI 消息。
  return code_point < 0x20 || code_point == 0x7F
      || (code_point >= 0x80 && code_point <= 0x9F)
      || code_point == 0x2028 || code_point == 0x2029;
}

void append_unicode_escape(std::string& out, std::uint32_t code_point) {
  out += "\\u";
  out.push_back(kHex[(code_point >> 12) & 0xF]);
  out.push_back(kHex[(code_point >> 8) & 0xF]);
  out.push_back(kHex[(code_point >> 4) & 0xF]);
  out.push_back(kHex[code_point & 0xF]);
}

void append_utf8(std::string& out, std::uint32_t code_point) {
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

}  // namespace

std::string describe_code_point(std::uint32_t code_point) {
  if (needs_escape(code_point)) {
    std::string out;
    append_unicode_escape(out, code_point);
    return out;
  }
  std::string out;
  append_utf8(out, code_point);
  return out;
}

std::string escape_line(const std::string& text) {
  std::string out;
  out.reserve(text.size());
  std::size_t index = 0;
  while (index < text.size()) {
    const unsigned char lead = static_cast<unsigned char>(text[index]);
    // 严格按 UTF-8 解：非法字节（孤立延续字节、被截断的序列、过长编码、代理项、超界码点）
    // 不能原样写进诊断——严格按 UTF-8 读 stderr 的调用方会解码失败。改成 ASCII 转义。
    std::size_t length = 0;
    if (lead < 0x80) {
      length = 1;
    } else if (lead >= 0xC2 && lead <= 0xDF) {
      length = 2;
    } else if (lead >= 0xE0 && lead <= 0xEF) {
      length = 3;
    } else if (lead >= 0xF0 && lead <= 0xF4) {
      length = 4;
    }
    std::uint32_t code_point = 0;
    bool valid = length > 0 && index + length <= text.size();
    if (valid) {
      code_point = length == 1 ? lead : (lead & (0x7Fu >> length));
      for (std::size_t step = 1; step < length; ++step) {
        const unsigned char next = static_cast<unsigned char>(text[index + step]);
        if ((next & 0xC0) != 0x80) {
          valid = false;
          break;
        }
        code_point = (code_point << 6) | (next & 0x3Fu);
      }
    }
    if (valid) {
      // 过长编码、代理项、超过 U+10FFFF 的码点都不是合法的 UTF-8。
      if ((length == 2 && code_point < 0x80)
          || (length == 3 && code_point < 0x800)
          || (length == 4 && code_point < 0x10000)
          || (code_point >= 0xD800 && code_point <= 0xDFFF)
          || code_point > 0x10FFFF) {
        valid = false;
      }
    }
    if (!valid) {
      append_unicode_escape(out, lead);
      ++index;
      continue;
    }
    if (needs_escape(code_point)) {
      append_unicode_escape(out, code_point);
    } else {
      out.append(text, index, length);
    }
    index += length;
  }
  return out;
}

}  // namespace texel
