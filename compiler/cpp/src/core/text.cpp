#include "core/text.h"

namespace texel {
namespace {

constexpr char kHex[] = "0123456789ABCDEF";

bool needs_escape(std::uint32_t code_point) {
  return code_point < 0x20 || code_point == 0x7F || code_point == 0x85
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
    std::size_t length = 1;
    if (lead >= 0xF0) {
      length = 4;
    } else if (lead >= 0xE0) {
      length = 3;
    } else if (lead >= 0xC0) {
      length = 2;
    }
    if (length > 1 && index + length <= text.size()) {
      std::uint32_t code_point = lead & (0x7Fu >> length);
      bool valid = true;
      for (std::size_t step = 1; step < length; ++step) {
        const unsigned char next = static_cast<unsigned char>(text[index + step]);
        if ((next & 0xC0) != 0x80) {
          valid = false;
          break;
        }
        code_point = (code_point << 6) | (next & 0x3Fu);
      }
      if (valid) {
        if (needs_escape(code_point)) {
          append_unicode_escape(out, code_point);
        } else {
          out.append(text, index, length);
        }
        index += length;
        continue;
      }
    }
    if (needs_escape(lead)) {
      append_unicode_escape(out, lead);
    } else {
      out.push_back(static_cast<char>(lead));
    }
    ++index;
  }
  return out;
}

}  // namespace texel