#include "core/json.h"

#include <cstddef>
#include <set>
#include <cstdint>

#include "core/codes.h"
#include "core/error.h"
#include "core/text.h"
#include "core/utf8.h"

namespace texel {
namespace {

constexpr std::size_t kMaxDepth = 128;

bool is_digit(char ch) { return ch >= '0' && ch <= '9'; }

int hex_value(char ch) {
  if (ch >= '0' && ch <= '9') return ch - '0';
  if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
  if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
  return -1;
}

class Parser {
 public:
  explicit Parser(const std::string& source) : source_(source) {}

  JsonValue parse_document() {
    skip_whitespace();
    JsonValue root = parse_value(0);
    skip_whitespace();
    if (position_ != source_.size()) error("JSON 之后还有多余内容");
    return root;
  }

 private:
  const std::string& source_;
  std::size_t position_ = 0;

  [[noreturn]] void error(const std::string& message) const {
    fail(codes::k001,
         "JSON 语法错(偏移 "
             + std::to_string(utf16_units(source_.data(), position_)) + "): " + message);
  }

  char peek() const {
    if (position_ >= source_.size()) error("JSON 意外结束");
    return source_[position_];
  }

  void expect(char wanted) {
    if (position_ >= source_.size() || source_[position_] != wanted) {
      std::string message = "期望 '";
      message.push_back(wanted);
      message.push_back('\'');
      error(message);
    }
    ++position_;
  }

  void expect_literal(const char* literal, std::size_t length) {
    if (source_.compare(position_, length, literal, length) != 0) error("JSON 字面量非法");
    position_ += length;
  }

  void skip_whitespace() {
    while (position_ < source_.size()) {
      const char ch = source_[position_];
      if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') {
        ++position_;
      } else {
        return;
      }
    }
  }

  JsonValue parse_value(std::size_t depth) {
    if (depth > kMaxDepth) error("JSON 嵌套过深");
    if (position_ >= source_.size()) error("JSON 意外结束");
    const char ch = source_[position_];
    switch (ch) {
      case '{':
        return parse_object(depth);
      case '[':
        return parse_array(depth);
      case '"': {
        JsonValue value;
        value.kind = JsonKind::kString;
        value.text = parse_string();
        return value;
      }
      case 't': {
        expect_literal("true", 4);
        JsonValue value;
        value.kind = JsonKind::kBoolean;
        value.truth = true;
        return value;
      }
      case 'f': {
        expect_literal("false", 5);
        JsonValue value;
        value.kind = JsonKind::kBoolean;
        return value;
      }
      case 'n': {
        expect_literal("null", 4);
        return JsonValue{};
      }
      default:
        break;
    }
    if (ch == '-' || is_digit(ch)) {
      JsonValue value;
      value.kind = JsonKind::kNumber;
      value.text = parse_number();
      return value;
    }
    const unsigned char raw = static_cast<unsigned char>(ch);
    std::uint32_t code_point = raw;
    std::size_t length = 1;
    std::uint32_t mask = 0;
    if (raw >= 0xF0) {
      length = 4;
      mask = 0x07u;
    } else if (raw >= 0xE0) {
      length = 3;
      mask = 0x0Fu;
    } else if (raw >= 0xC0) {
      length = 2;
      mask = 0x1Fu;
    }
    if (length > 1) {
      code_point = raw & mask;
      for (std::size_t step = 1; step < length; ++step) {
        code_point = (code_point << 6)
            | (static_cast<unsigned char>(source_[position_ + step]) & 0x3Fu);
      }
    }
    error("JSON 出现非法字符 '" + describe_code_point(code_point) + "'");
  }

  JsonValue parse_object(std::size_t depth) {
    expect('{');
    JsonValue value;
    value.kind = JsonKind::kObject;
    // 成员名集合只用于查重：members 是 vector 以保持成员顺序（规范形式要求顺序），
    // 拿它线性查重会让含 n 个成员的对象变成 O(n^2)——100000 个参数声明就是 5e9 次
    // 字符串比较，一份合法文档能把解析拖到分钟级。
    std::set<std::string> seen_names;
    skip_whitespace();
    if (peek() == '}') {
      ++position_;
      return value;
    }
    while (true) {
      skip_whitespace();
      if (peek() != '"') error("JSON 对象的成员名必须是字符串");
      const std::string name = parse_string();
      if (!seen_names.insert(name).second) {
        fail(codes::k001, "同一对象内成员名重复: \"" + name + "\"");
      }
      skip_whitespace();
      expect(':');
      skip_whitespace();
      value.members.emplace_back(name, parse_value(depth + 1));
      skip_whitespace();
      const char ch = peek();
      if (ch == ',') {
        ++position_;
        continue;
      }
      if (ch == '}') {
        ++position_;
        return value;
      }
      error("JSON 对象里缺少 ',' 或 '}'");
    }
  }

  JsonValue parse_array(std::size_t depth) {
    expect('[');
    JsonValue value;
    value.kind = JsonKind::kArray;
    skip_whitespace();
    if (peek() == ']') {
      ++position_;
      return value;
    }
    while (true) {
      skip_whitespace();
      value.items.push_back(parse_value(depth + 1));
      skip_whitespace();
      const char ch = peek();
      if (ch == ',') {
        ++position_;
        continue;
      }
      if (ch == ']') {
        ++position_;
        return value;
      }
      error("JSON 数组里缺少 ',' 或 ']'");
    }
  }

  // 从给定字节位置解出一个 UTF-8 码点；序列不完整或后续字节不是续接字节时退回首字节。
  std::uint32_t code_point_after_backslash(std::size_t start) const {
    const unsigned char lead = static_cast<unsigned char>(source_[start]);
    std::size_t length = 1;
    std::uint32_t value = lead;
    if (lead >= 0xF0 && lead <= 0xF7) {
      length = 4;
      value = lead & 0x07u;
    } else if (lead >= 0xE0 && lead <= 0xEF) {
      length = 3;
      value = lead & 0x0Fu;
    } else if (lead >= 0xC0 && lead <= 0xDF) {
      length = 2;
      value = lead & 0x1Fu;
    } else {
      return value;
    }
    if (start + length > source_.size()) return lead;
    for (std::size_t index = 1; index < length; ++index) {
      const unsigned char next = static_cast<unsigned char>(source_[start + index]);
      if ((next & 0xC0u) != 0x80u) return lead;
      value = (value << 6) | (next & 0x3Fu);
    }
    return value;
  }

  std::string parse_string() {
    expect('"');
    std::string out;
    while (true) {
      if (position_ >= source_.size()) error("字符串没有结束引号");
      const char ch = source_[position_++];
      if (ch == '"') return out;
      if (ch == '\\') {
        parse_escape(out);
        continue;
      }
      if (static_cast<unsigned char>(ch) < 0x20) error("字符串里出现未转义的控制字符");
      out.push_back(ch);
    }
  }

  void parse_escape(std::string& out) {
    if (position_ >= source_.size()) error("转义序列不完整");
    const char ch = source_[position_++];
    switch (ch) {
      case '"': out.push_back('"'); return;
      case '\\': out.push_back('\\'); return;
      case '/': out.push_back('/'); return;
      case 'b': out.push_back('\b'); return;
      case 'f': out.push_back('\f'); return;
      case 'n': out.push_back('\n'); return;
      case 'r': out.push_back('\r'); return;
      case 't': out.push_back('\t'); return;
      case 'u': parse_unicode_escape(out); return;
      default:
        // 反斜杠后面可能是一个多字节 UTF-8 码点的首字节。只解码首字节会把 'é'（C3 A9）
        // 显示成 'Ã'，诊断与输入对不上；所以先拼出完整码点再描述。
        error("非法转义 \\" + describe_code_point(code_point_after_backslash(position_ - 1)));
    }
  }

  // 代理对按一个码点处理（规范 §3.4 长度按码点计）；孤立代理项一律在 JSON 阶段拒绝。
  void parse_unicode_escape(std::string& out) {
    const std::uint32_t high = read_hex4();
    if (high >= 0xDC00 && high <= 0xDFFF) error("孤立的低代理项");
    if (high < 0xD800 || high > 0xDBFF) {
      append_code_point(out, high);
      return;
    }
    if (!(position_ + 1 < source_.size() && source_[position_] == '\\'
          && source_[position_ + 1] == 'u')) {
      error("高代理项之后缺少低代理项");
    }
    position_ += 2;
    const std::uint32_t low = read_hex4();
    if (low < 0xDC00 || low > 0xDFFF) error("代理对不完整");
    append_code_point(out, 0x10000 + ((high - 0xD800) << 10) + (low - 0xDC00));
  }

  // 与 Java 的 String.length() 同口径：按 UTF-16 码元计数（增补平面码点算 2 个）。
  // 只数字节会让 `\u中` 在 C++ 报「非十六进制字符」而 Java 报「不足 4 位」。
  // 只向前数到 needed 就停：每次 \u 转义都是 O(1)，不会把整份文档反复扫一遍。
  bool has_utf16_units(std::size_t needed) const {
    std::size_t units = 0;
    std::size_t index = position_;
    while (index < source_.size() && units < needed) {
      const unsigned char lead = static_cast<unsigned char>(source_[index]);
      std::size_t length = 1;
      if (lead >= 0xF0 && lead <= 0xF4) {
        length = 4;
      } else if (lead >= 0xE0 && lead <= 0xEF) {
        length = 3;
      } else if (lead >= 0xC2 && lead <= 0xDF) {
        length = 2;
      }
      units += (length == 4) ? 2 : 1;
      index += length;
    }
    return units >= needed;
  }

  std::uint32_t read_hex4() {
    if (!has_utf16_units(4)) error("\\u 转义不足 4 位十六进制");
    std::uint32_t value = 0;
    for (std::size_t index = 0; index < 4; ++index) {
      const int digit = hex_value(source_[position_ + index]);
      if (digit < 0) error("\\u 转义出现非十六进制字符");
      value = value * 16 + static_cast<std::uint32_t>(digit);
    }
    position_ += 4;
    return value;
  }

  std::string parse_number() {
    const std::size_t start = position_;
    if (peek() == '-') ++position_;
    if (position_ >= source_.size()) error("数字不完整");
    const char first = source_[position_];
    if (first == '0') {
      ++position_;
    } else if (first >= '1' && first <= '9') {
      while (position_ < source_.size() && is_digit(source_[position_])) ++position_;
    } else {
      error("数字缺少整数部分");
    }
    if (position_ < source_.size() && source_[position_] == '.') {
      ++position_;
      if (position_ >= source_.size() || !is_digit(source_[position_])) {
        error("小数点后缺少数字");
      }
      while (position_ < source_.size() && is_digit(source_[position_])) ++position_;
    }
    if (position_ < source_.size() && (source_[position_] == 'e' || source_[position_] == 'E')) {
      ++position_;
      if (position_ < source_.size()
          && (source_[position_] == '+' || source_[position_] == '-')) {
        ++position_;
      }
      if (position_ >= source_.size() || !is_digit(source_[position_])) {
        error("指数部分缺少数字");
      }
      while (position_ < source_.size() && is_digit(source_[position_])) ++position_;
    }
    return source_.substr(start, position_ - start);
  }
};

}  // namespace

const JsonValue* JsonValue::member(const std::string& name) const {
  for (const auto& entry : members) {
    if (entry.first == name) return &entry.second;
  }
  return nullptr;
}

JsonValue parse_json(const std::string& bytes) {
  std::string text = validate_utf8(bytes);
  if (!text.empty() && static_cast<unsigned char>(text[0]) == 0xEF
      && text.size() >= 3 && static_cast<unsigned char>(text[1]) == 0xBB
      && static_cast<unsigned char>(text[2]) == 0xBF) {
    text.erase(0, 3);
  }
  Parser parser(text);
  return parser.parse_document();
}

}  // namespace texel