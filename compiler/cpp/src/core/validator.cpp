#include "core/validator.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "core/codes.h"
#include "core/doc.h"
#include "core/error.h"
#include "core/logical_path.h"
#include "core/num.h"
#include "core/syntax.h"

namespace texel {

std::shared_ptr<const std::map<std::string, std::shared_ptr<const std::vector<std::string>>>>
sprites_of(std::map<std::string, std::vector<std::string>> rows) {
  auto out = std::make_shared<
      std::map<std::string, std::shared_ptr<const std::vector<std::string>>>>();
  for (auto& entry : rows) {
    out->emplace(entry.first,
                 std::make_shared<const std::vector<std::string>>(std::move(entry.second)));
  }
  return out;
}
namespace {

using syntax::number_text;

// §4.2 的 61 字符表：'.' 是透明，'z' 保留未用。
constexpr char kCharTokens[] =
    "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxy";

const char* const kOpNames[] = {"fill", "rect", "pixel", "line",
                                "grid", "mirror", "erase", "stamp"};

bool is_digit(char ch) { return ch >= '0' && ch <= '9'; }

bool is_upper_hex_digit(char ch) { return is_digit(ch) || (ch >= 'A' && ch <= 'F'); }

int hex_digit(char ch) { return ch <= '9' ? ch - '0' : ch - 'A' + 10; }

int char_token_index(char ch) {
  for (int index = 0; kCharTokens[index] != '\0'; ++index) {
    if (kCharTokens[index] == ch) return index;
  }
  return -1;
}

bool is_known_op(const std::string& kind) {
  for (const char* name : kOpNames) {
    if (kind == name) return true;
  }
  return false;
}

int token_width(const std::string& encoding) {
  if (encoding == "char") return 1;
  if (encoding == "index") return 2;
  return 4;
}

// 档位容量只在这里定义一次，派生档位与 slot 上限都读它：
// 两处各写一遍字面量，改一处就会出现"阶段 8 判 PXL003、阶段 10 却放行"的自相矛盾。
int tier_capacity(const std::string& encoding) {
  if (encoding == "char") return kTierChar;
  if (encoding == "index") return kTierIndex;
  return kTierIndex4;
}

const char* derive_encoding(std::int64_t palette_size) {
  if (palette_size <= kTierChar) return "char";
  if (palette_size <= kTierIndex) return "index";
  return "index4";
}

// 码点以大写十六进制打印，至少 4 位；增补平面码点保留全部有效位（U+10030 不是 U+0030）。
std::string to_hex4(std::uint32_t code_point) {
  static const char kHex[] = "0123456789ABCDEF";
  int digits = 4;
  for (std::uint32_t probe = code_point >> 16; probe != 0; probe >>= 4) ++digits;
  std::string out;
  out.reserve(static_cast<std::size_t>(digits));
  for (int shift = (digits - 1) * 4; shift >= 0; shift -= 4) {
    out.push_back(kHex[(code_point >> shift) & 0xFu]);
  }
  return out;
}

// 长度一律按 Unicode 码点计（规范 §3.4）：不按字节，也不按 UTF-16 代码单元。
std::size_t code_point_count(const std::string& text) {
  std::size_t count = 0;
  for (const char ch : text) {
    if ((static_cast<unsigned char>(ch) & 0xC0u) != 0x80u) ++count;
  }
  return count;
}

struct CodePoint {
  std::uint32_t value;
  std::size_t next;
};

// 文本已在 JSON 层通过严格 UTF-8 校验，这里只需按字节推导码点。
CodePoint code_point_at(const std::string& text, std::size_t index) {
  const unsigned char lead = static_cast<unsigned char>(text[index]);
  std::size_t length = 1;
  std::uint32_t mask = 0x7Fu;
  if (lead >= 0xF0u) {
    length = 4;
    mask = 0x07u;
  } else if (lead >= 0xE0u) {
    length = 3;
    mask = 0x0Fu;
  } else if (lead >= 0xC0u) {
    length = 2;
    mask = 0x1Fu;
  }
  if (length > 1 && index + length <= text.size()) {
    std::uint32_t value = lead & mask;
    for (std::size_t step = 1; step < length; ++step) {
      value = (value << 6) | (static_cast<unsigned char>(text[index + step]) & 0x3Fu);
    }
    return CodePoint{value, index + length};
  }
  return CodePoint{lead, index + 1};
}

const JsonValue* member_of(const JsonValue& object, const char* name) {
  return object.member(name);
}

const std::string& member_text(const JsonValue& object, const char* name) {
  return object.member(name)->text;
}

// Extension §4.2 的参数名：与 asset 名同一条语法。
bool is_declared_name(const std::string& name) {
  if (name.empty() || name.size() > 64) return false;
  if (name[0] < 'a' || name[0] > 'z') return false;
  for (std::size_t index = 1; index < name.size(); ++index) {
    const char ch = name[index];
    const bool ok = (ch >= 'a' && ch <= 'z') || is_digit(ch) || ch == '_';
    if (!ok) return false;
  }
  return true;
}

// 参引：'$' + 合法名字。以 '$' 开头但名字不合法的是"参引语法错"，不是普通字符串。
bool is_reference_text(const std::string& text) {
  return text.size() > 1 && text[0] == '$' && is_declared_name(text.substr(1));
}

bool is_reference_candidate(const std::string& text) {
  return !text.empty() && text[0] == '$';
}

// 白名单位置上的参引要等 bindings 才能定型：本阶段保留它，后续插值后再按目标字段原码判定。
bool deferred_value(const JsonValue& value) {
  return value.is_string() && is_reference_text(value.text);
}

bool deferred_member(const JsonValue& object, const char* name) {
  const JsonValue* value = member_of(object, name);
  return value != nullptr && deferred_value(*value);
}

void require_name(const std::string& name, const std::string& what) {
  if (name.empty()) fail(codes::k001, what + "不能为空");
  const char first = name[0];
  if (first < 'a' || first > 'z') {
    fail(codes::k001, what + " 必须匹配 [a-z][a-z0-9_-]*: \"" + name + "\"");
  }
  for (std::size_t index = 1; index < name.size(); ++index) {
    const char ch = name[index];
    const bool ok = (ch >= 'a' && ch <= 'z') || is_digit(ch) || ch == '_' || ch == '-';
    if (!ok) fail(codes::k001, what + " 必须匹配 [a-z][a-z0-9_-]*: \"" + name + "\"");
  }
}

bool is_upper_hex(const std::string& text) {
  for (const char ch : text) {
    if (!is_upper_hex_digit(ch)) return false;
  }
  return true;
}

bool one_of(const std::string& value, std::initializer_list<const char*> names) {
  for (const char* name : names) {
    if (value == name) return true;
  }
  return false;
}

// ---------------------------------------------------------------- 阶段 P：参引白名单

// 位置路径里的键必须转义 '/'、'['、']'，否则一个键能拼出"假段"冒充数组下标。
std::string escape_path_key(const std::string& key) {
  std::string out;
  out.reserve(key.size());
  for (const char ch : key) {
    if (ch == '/') {
      out += "%2F";
    } else if (ch == '[') {
      out += "%5B";
    } else if (ch == ']') {
      out += "%5D";
    } else {
      out.push_back(ch);
    }
  }
  return out;
}

// 只有 [数字] 才是数组下标：对象键 "[0]" 之类的字符串不能冒充（W13/W14）。
bool is_array_index(const std::string& part) {
  if (part.size() < 3 || part[0] != '[' || part.back() != ']') return false;
  for (std::size_t index = 1; index + 1 < part.size(); ++index) {
    if (!is_digit(part[index])) return false;
  }
  return true;
}

// 只有真正的 layers[i].ops[j] 对象才提供 op selector（别处的 "op" 键不能覆盖它）。
// 参数是**递归时维护下来的段表**（不含根的空段），不是从字符串里现切的：每个对象都
// split_path 一次的话，一个 1 MiB 的键配十万个后代就是近 98 GiB 的扫描量。
bool is_op_object(const std::vector<std::string>& parts) {
  return parts.size() == 4 && parts[0] == "layers" && parts[2] == "ops"
      && is_array_index(parts[1]) && is_array_index(parts[3]);
}

// **扫描表**，逐条对齐 Java Params.allowedIntegerMembers（Params.java:253-279）：
// 它决定"这个位置的参引算不算语法上可放行"，因此与替换表（Params.integerMembers，
// 即 bind.cpp 的 integer_members）**不是同一张表**——参考实现有两张，这里也保留两张。
// 例：mirror 的 flipX 在扫描表里合法、在替换表里没有，于是它通过阶段 P 的语法检查，
// 到替换阶段才以"白名单之外的字段"报 PXL012（Params.java:683-687）。
bool allowed_integer_member(const std::string& op_kind, const std::string& member) {
  if (op_kind == "fill") return one_of(member, {"slot"});
  if (op_kind == "rect") return one_of(member, {"x", "y", "w", "h", "slot"});
  if (op_kind == "pixel") return one_of(member, {"x", "y", "slot"});
  if (op_kind == "line") return one_of(member, {"x0", "y0", "x1", "y1", "slot"});
  if (op_kind == "grid") return one_of(member, {"x", "y"});
  if (op_kind == "mirror") return one_of(member, {"flipX", "flipY"});
  if (op_kind == "erase") return one_of(member, {"x", "y", "w", "h"});
  if (op_kind == "stamp") return one_of(member, {"x", "y", "flipX", "flipY"});
  return false;
}

bool nested_member(const std::string& container, const std::string& member) {
  if (container == "from") return one_of(member, {"x", "y", "w", "h"});
  return one_of(member, {"x", "y"});
}

// Extension §6.2 的白名单：参引只允许出现在这些位置上，其它位置一律 PXL012。
bool reference_allowed(const std::vector<std::string>& parts, const std::string& op_kind) {
  if (parts.size() < 2) return false;
  const std::string& member = parts.back();
  const std::string& container = parts[parts.size() - 2];
  if (parts[0] == "palette" && parts.size() == 2 && is_array_index(parts[1])) return true;
  if (parts.size() == 4 && parts[0] == "assets" && parts[2] == "params"
      && !is_array_index(parts[1]) && !is_array_index(parts[3])) {
    return true;
  }
  if (parts.size() >= 4 && parts[0] == "layers" && parts[2] == "ops"
      && is_array_index(parts[1]) && is_array_index(parts[3])) {
    if (!is_known_op(op_kind)) return false;
    if (parts.size() == 5 && allowed_integer_member(op_kind, member)) return true;
    // mirror 的 from / to 里的嵌套坐标与直接成员同权；其它 op 没有这两个对象。
    if (op_kind == "mirror" && parts.size() == 6 && (container == "from" || container == "to")
        && nested_member(container, member)) {
      return true;
    }
    if (op_kind == "stamp" && parts.size() == 5
        && one_of(member, {"flipX", "flipY", "asset", "sprite"})) {
      return true;
    }
  }
  return false;
}

// where 用**可复用的缓冲**而不是逐层拼接：递归时 push 当前段、返回时 resize 回原位。
// 原来每下降一层都构造一个新字符串（"祖先路径 + 段"），一棵 10 万成员的文档就是 10 万次
// 分配加拷贝，而绝大多数字符串根本不是参引候选。字符串内容与逐层拼接完全一致。
void scan_references(const JsonValue& node, std::string& where, std::vector<std::string>& parts,
                     const std::string& op_kind) {
  if (node.is_string()) {
    if (!is_reference_candidate(node.text)) return;
    // 以 '$' 开头的候选即使名字不合法也算参引：白名单位置上必须报 PXL012，不能落到阶段 3。
    if (!is_reference_text(node.text)) fail(codes::k012, "参引不合法: " + node.text);
    if (!reference_allowed(parts, op_kind)) {
      fail(codes::k012, "参引 " + node.text + " 出现在不允许的位置: " + where);
    }
    return;
  }
  if (node.is_object()) {
    // 指针而不是值：每进入一个后代对象都复制一次 op 名，遇到 1 MiB 的 op 字符串 + 10 万个
    // 后代对象时这一句就是近百 GiB 的内存拷贝（远在"未知 op"报错之前）。
    // 共享块本身是 const，指针直接指向它，不改写也不复制。
    const std::string* kind = &op_kind;
    if (is_op_object(parts)) {
      const JsonValue* op = member_of(node, "op");
      if (op != nullptr && op->is_string()) kind = &op->text.get();
    }
    for (const auto& entry : node.members) {
      // 一律以 '/' 开头拼：根自己也是空段，空键才能保留成独立一层。
      const std::size_t mark = where.size();
      where += '/';
      where += escape_path_key(entry.first);
      parts.push_back(escape_path_key(entry.first));
      scan_references(entry.second, where, parts, *kind);
      parts.pop_back();
      where.resize(mark);
    }
    return;
  }
  if (node.is_array()) {
    for (std::size_t index = 0; index < node.items.size(); ++index) {
      // 数组下标用 [i] 编码：对象键与下标不能混为一谈（W11）。
      const std::size_t mark = where.size();
      const std::string segment = "[" + number_text(static_cast<std::int64_t>(index)) + "]";
      where += '/';
      where += segment;
      parts.push_back(segment);
      scan_references(node.items[index], where, parts, op_kind);
      parts.pop_back();
      where.resize(mark);
    }
  }
}

// ---------------------------------------------------------------- 阶段 P：参数声明

bool parse_param_type(const std::string& text, ParamType& out) {
  if (text == "color") {
    out = ParamType::kColor;
  } else if (text == "integer") {
    out = ParamType::kInteger;
  } else if (text == "boolean") {
    out = ParamType::kBoolean;
  } else if (text == "sprite") {
    out = ParamType::kSprite;
  } else if (text == "asset") {
    out = ParamType::kAsset;
  } else {
    return false;
  }
  return true;
}

bool is_canonical_integer(const std::string& text) {
  std::size_t index = 0;
  if (index < text.size() && text[index] == '-') ++index;
  if (index >= text.size()) return false;
  if (text[index] == '0') return index + 1 == text.size();
  if (text[index] < '1' || text[index] > '9') return false;
  for (++index; index < text.size(); ++index) {
    if (!is_digit(text[index])) return false;
  }
  return true;
}

// Extension §6.4 的规范形式：default 与 type 不符即 PXL012（诊断文本逐字对齐参考实现）。
void check_param_default(const std::string& name, ParamType type, const JsonValue& fallback,
                         ParamDecl& decl) {
  if (type == ParamType::kColor) {
    if (!fallback.is_string() || code_point_count(fallback.text) != 8
        || !is_upper_hex(fallback.text)) {
      fail(codes::k012, "参数 \"" + name + "\" 的默认值必须是八位大写十六进制");
    }
    decl.text_default = fallback.text;
    return;
  }
  if (type == ParamType::kInteger) {
    if (!fallback.is_number()) fail(codes::k012, "参数 \"" + name + "\" 的默认值必须是整数");
    if (!is_canonical_integer(fallback.text)) {
      fail(codes::k012, "参数 \"" + name + "\" 的整数形式非法: " + fallback.text);
    }
    const NumInfo info = analyze_number(fallback.text);
    // 超出 int64 的规范整数字面量仍是合法声明（域由使用位置判），但 ParamDecl 只能存范围内值。
    decl.integer_default = info.in_range ? info.value : 0;
    return;
  }
  if (type == ParamType::kBoolean) {
    if (!fallback.is_boolean()) fail(codes::k012, "参数 \"" + name + "\" 的默认值必须是布尔");
    decl.boolean_default = fallback.truth;
    return;
  }
  // asset / sprite：值的合法性由"是否已声明"判定，这里只查类型。
  if (!fallback.is_string()) {
    fail(codes::k012, "参数 \"" + name + "\" 的默认值必须是已声明的名字");
  }
  decl.text_default = fallback.text;
}

// JsonValue::member 是线性扫描：每个默认值都扫一遍全部声明就是 N×M 次键比较，
// 30 万个声明各引用最后一个名字时需要 9e10 次比较，而这份文档本该直接报 PXL002。
// 所以先把声明名收进集合，再逐条查集合。
std::set<std::string> declared_names(const JsonValue* group) {
  std::set<std::string> out;
  if (group != nullptr && group->is_object()) {
    for (const auto& entry : group->members) out.insert(entry.first);
  }
  return out;
}

// 阶段 P 的宽声明视图：只要条目是对象、type 是五个合法值之一就收进来。
// 参数名非法、成员集合多出字段都留到阶段 4 才报 PXL001——阶段 P 的默认值类型、
// 符号默认值、参引与绑定检查必须先跑完，而且顺序不能受声明顺序影响。
struct LenientParam {
  std::string name;
  ParamDecl decl;
  const JsonValue* fallback = nullptr;
  bool strict_shape = false;
};

const char* param_type_name(ParamType type) {
  switch (type) {
    case ParamType::kColor:
      return "color";
    case ParamType::kInteger:
      return "integer";
    case ParamType::kBoolean:
      return "boolean";
    case ParamType::kSprite:
      return "sprite";
    case ParamType::kAsset:
      return "asset";
  }
  return "asset";
}

void collect_lenient_params(const JsonValue& root, std::vector<LenientParam>& out) {
  const JsonValue* params = member_of(root, "params");
  if (params == nullptr) return;
  if (!params->is_object()) fail(codes::k001, "\"params\" 必须是对象");
  for (const auto& entry : params->members) {
    const std::string& name = entry.first;
    const JsonValue& value = entry.second;
    if (!value.is_object()) continue;
    const JsonValue* type = member_of(value, "type");
    if (type == nullptr || !type->is_string()) continue;
    ParamDecl decl;
    if (!parse_param_type(type->text, decl.type)) continue;
    bool exact_members = true;
    for (const auto& member : value.members) {
      if (member.first != "type" && member.first != "default") exact_members = false;
    }
    const JsonValue* fallback = member_of(value, "default");
    if (fallback != nullptr) {
      decl.has_default = true;
      check_param_default(name, decl.type, *fallback, decl);
    }
    // "必需"就是"没有 default"；只有完整合法的声明才在阶段 P 按必需参数要求绑定，
    // 形状有问题的条目留给阶段 4 的 PXL001（保持既有声明语法诊断）。
    const bool strict_shape = is_declared_name(name) && exact_members;
    decl.required = strict_shape && !decl.has_default;
    LenientParam param;
    param.name = name;
    param.decl = decl;
    param.fallback = fallback;
    param.strict_shape = strict_shape;
    out.push_back(std::move(param));
  }
}

// 默认值是声明的一部分：引用未声明的 asset / sprite 必须在阶段 P 就报 PXL012，
// 不能等到用它的时候才发现（那时已经是 PXL005，码不同）。
void check_symbol_defaults(const JsonValue& root, const std::vector<LenientParam>& params) {
  const std::set<std::string> assets = declared_names(member_of(root, "assets"));
  const std::set<std::string> sprites = declared_names(member_of(root, "sprites"));
  for (const LenientParam& param : params) {
    if (!param.decl.has_default) continue;
    if (param.decl.type == ParamType::kAsset && assets.count(param.decl.text_default) == 0) {
      fail(codes::k012, "参数 \"" + param.name + "\" 的 default 引用了未声明的 asset: "
           + param.decl.text_default);
    }
    if (param.decl.type == ParamType::kSprite && sprites.count(param.decl.text_default) == 0) {
      fail(codes::k012, "参数 \"" + param.name + "\" 的 default 引用了未声明的 sprite: "
           + param.decl.text_default);
    }
  }
}

// 白名单位置期望的参数类型（Extension §6.2）。返回 false 表示该位置不在替换白名单内。
bool reference_expected_type(const std::vector<std::string>& parts, const std::string& op_kind,
                             ParamType* expected, bool* any_type) {
  *any_type = false;
  if (parts.size() == 2 && parts[0] == "palette" && is_array_index(parts[1])) {
    *expected = ParamType::kColor;
    return true;
  }
  if (parts.size() == 4 && parts[0] == "assets" && parts[2] == "params"
      && !is_array_index(parts[1]) && !is_array_index(parts[3])) {
    *any_type = true;
    return true;
  }
  if (parts.size() >= 4 && parts[0] == "layers" && parts[2] == "ops"
      && is_array_index(parts[1]) && is_array_index(parts[3])) {
    if (!is_known_op(op_kind)) return false;
    if (parts.size() == 5) {
      const std::string& member = parts[4];
      if (op_kind == "stamp" && (member == "flipX" || member == "flipY")) {
        *expected = ParamType::kBoolean;
        return true;
      }
      if (op_kind == "stamp" && (member == "asset" || member == "sprite")) {
        *expected = member == "asset" ? ParamType::kAsset : ParamType::kSprite;
        return true;
      }
      if (allowed_integer_member(op_kind, member)) {
        *expected = ParamType::kInteger;
        return true;
      }
      return false;
    }
    if (op_kind == "mirror" && parts.size() == 6 && (parts[4] == "from" || parts[4] == "to")
        && nested_member(parts[4], parts[5])) {
      *expected = ParamType::kInteger;
      return true;
    }
  }
  return false;
}

// 阶段 P 的参引落地检查（无 bindings 路径）：每个白名单参引都必须命名一个宽声明，
// 并且满足使用位置的类型。mirror.flipX/flipY 通过扫描表但不在替换表里，这里同样拒绝。
void check_reference_bindings(const JsonValue& node, std::string& where,
                              std::vector<std::string>& parts, const std::string& op_kind,
                              const std::map<std::string, ParamType>& declared) {
  if (node.is_string()) {
    if (!is_reference_candidate(node.text)) return;
    if (!is_reference_text(node.text)) fail(codes::k012, "参引不合法: " + node.text);
    const std::string name = node.text.substr(1);
    const auto found = declared.find(name);
    if (found == declared.end()) {
      fail(codes::k012, "引用了未声明的参数: \"" + name + "\"");
    }
    if (parts.size() == 5 && parts[0] == "layers" && parts[2] == "ops"
        && is_array_index(parts[1]) && is_array_index(parts[3]) && op_kind == "mirror"
        && (parts[4] == "flipX" || parts[4] == "flipY")) {
      fail(codes::k012, "参引出现在白名单之外的字段: \"" + parts[4] + "\"");
    }
    ParamType expected = ParamType::kInteger;
    bool any_type = false;
    if (!reference_expected_type(parts, op_kind, &expected, &any_type)) {
      fail(codes::k012, "参引 " + node.text + " 出现在不允许的位置: " + where);
    }
    if (any_type) return;
    if (found->second != expected) {
      fail(codes::k012, "参数 \"" + name + "\" 声明为 " + param_type_name(found->second)
           + "，不能出现在需要 " + param_type_name(expected) + " 的位置");
    }
    return;
  }
  if (node.is_object()) {
    const std::string* kind = &op_kind;
    if (is_op_object(parts)) {
      const JsonValue* op = member_of(node, "op");
      if (op != nullptr && op->is_string()) kind = &op->text.get();
    }
    for (const auto& entry : node.members) {
      const std::size_t mark = where.size();
      where += '/';
      where += escape_path_key(entry.first);
      parts.push_back(escape_path_key(entry.first));
      check_reference_bindings(entry.second, where, parts, *kind, declared);
      parts.pop_back();
      where.resize(mark);
    }
    return;
  }
  if (node.is_array()) {
    for (std::size_t index = 0; index < node.items.size(); ++index) {
      const std::size_t mark = where.size();
      const std::string segment = "[" + number_text(static_cast<std::int64_t>(index)) + "]";
      where += '/';
      where += segment;
      parts.push_back(segment);
      check_reference_bindings(node.items[index], where, parts, op_kind, declared);
      parts.pop_back();
      where.resize(mark);
    }
  }
}

// 阶段 4 的严格 params 声明检查：只有阶段 P（P1..P4）全部通过之后才允许执行。
void validate_params_strict(const JsonValue& root) {
  const JsonValue* params = member_of(root, "params");
  if (params == nullptr) return;
  if (!params->is_object()) fail(codes::k001, "\"params\" 必须是对象");
  for (const auto& entry : params->members) {
    const std::string& name = entry.first;
    const JsonValue& value = entry.second;
    if (!is_declared_name(name)) {
      fail(codes::k001, "参数名不匹配 [a-z][a-z0-9_]{0,63}: \"" + name + "\"");
    }
    if (!value.is_object()) fail(codes::k001, "参数 \"" + name + "\" 的声明必须是对象");
    for (const auto& member : value.members) {
      if (member.first != "type" && member.first != "default") {
        fail(codes::k001, "参数 \"" + name + "\" 出现未定义字段: \"" + member.first + "\"");
      }
    }
    const JsonValue* type = member_of(value, "type");
    if (type == nullptr) fail(codes::k001, "参数 \"" + name + "\" 缺少 \"type\"");
    if (!type->is_string()) {
      fail(codes::k001, "参数 \"" + name + "\" 的 \"type\" 必须是字符串");
    }
    ParamDecl decl;
    if (!parse_param_type(type->text, decl.type)) {
      fail(codes::k001, "参数 \"" + name + "\" 的 type 取值非法: " + type->text);
    }
    const JsonValue* fallback = member_of(value, "default");
    if (fallback != nullptr) {
      decl.has_default = true;
      check_param_default(name, decl.type, *fallback, decl);
    }
  }
}

// 无 bindings 的完整阶段 P：P1 默认值 -> P2 参引语法/白名单 -> P3 符号默认值 ->
// P4 必需参数与参引类型。结构阶段（phase 4 PXL001）必须在它之后。
void phase_params(const JsonValue& root, syntax::Skeleton& doc) {
  std::vector<LenientParam> lenient;
  collect_lenient_params(root, lenient);
  {
    std::string where;
    std::vector<std::string> parts;
    scan_references(root, where, parts, "");
  }
  check_symbol_defaults(root, lenient);
  std::map<std::string, ParamType> declared;
  for (const LenientParam& param : lenient) {
    declared.emplace(param.name, param.decl.type);
  }
  for (const LenientParam& param : lenient) {
    if (param.decl.required) fail(codes::k012, "缺少必需参数: \"" + param.name + "\"");
  }
  {
    std::string where;
    std::vector<std::string> parts;
    check_reference_bindings(root, where, parts, "", declared);
  }
  for (const LenientParam& param : lenient) {
    syntax::RawParam raw;
    raw.name = param.name;
    raw.decl = param.decl;
    doc.params.push_back(std::move(raw));
  }
}

// Extension §10.1 的每文档声明数上限。doc.h 只公开了它们未覆盖的那批硬上限，
// 这两条属于 Extension 的文档级数值域，故在这里各定义一次。
constexpr std::int64_t kMaxParamDeclarations = 256;
constexpr std::int64_t kMaxAssetDeclarations = 4096;

void phase_declaration_counts(const JsonValue& root) {
  const JsonValue* params = member_of(root, "params");
  if (params != nullptr && params->is_object()) {
    const std::int64_t count = static_cast<std::int64_t>(params->members.size());
    if (count > kMaxParamDeclarations) {
      fail(codes::k002, "params 声明数 " + number_text(count) + " 超过上限 "
           + number_text(kMaxParamDeclarations));
    }
  }
  const JsonValue* assets = member_of(root, "assets");
  if (assets != nullptr && assets->is_object()) {
    const std::int64_t count = static_cast<std::int64_t>(assets->members.size());
    if (count > kMaxAssetDeclarations) {
      fail(codes::k002, "assets 声明数 " + number_text(count) + " 超过上限 "
           + number_text(kMaxAssetDeclarations));
    }
  }
}

void expect_members(const JsonValue& object, const std::string& where,
                    std::initializer_list<const char*> required,
                    std::initializer_list<const char*> optional) {
  for (const auto& entry : object.members) {
    const std::string& name = entry.first;
    // "op" 只对已知 op 合法：未知 op 的成员集合无从判定，留给阶段 9 报 PXL004。
    if (name == "op" && is_known_op(where)) continue;
    if (one_of(name, required) || one_of(name, optional)) continue;
    fail(codes::k001, where + " 出现未定义字段: \"" + name + "\"");
  }
  for (const char* name : required) {
    if (object.member(name) == nullptr) {
      fail(codes::k001, where + " 缺少必需字段: \"" + name + "\"");
    }
  }
}

void require_number_member(const JsonValue& object, const char* name,
                           const std::string& where) {
  const JsonValue* value = member_of(object, name);
  if (value == nullptr) fail(codes::k001, where + " 缺少字段 \"" + name + "\"");
  if (!value->is_number() && !deferred_value(*value)) {
    fail(codes::k001, where + " 的 \"" + name + "\" 必须是数字");
  }
}

const JsonValue& require_object_member(const JsonValue& object, const char* name,
                                      const std::string& where) {
  const JsonValue* value = member_of(object, name);
  if (value == nullptr) fail(codes::k001, where + " 缺少字段 \"" + name + "\"");
  if (!value->is_object()) {
    fail(codes::k001, where + " 的 \"" + name + "\" 必须是对象");
  }
  return *value;
}

void optional_boolean_member(const JsonValue& object, const char* name,
                            const std::string& where) {
  const JsonValue* value = member_of(object, name);
  if (value != nullptr && !value->is_boolean() && !deferred_value(*value)) {
    fail(codes::k001, where + " 的 \"" + name + "\" 必须是布尔值");
  }
}

// 一个 token 行数组的形状：至少 1 行、每行非空、各行等长（按码点）。
// 三条都不依赖 token 宽度，所以在 encoding 定值之前就能判定（阶段 3）。
std::vector<std::string> check_rows(const JsonValue& rows, const std::string& where) {
  if (rows.items.empty()) fail(codes::k001, where + " 的行数组不能为空");
  std::vector<std::string> out;
  out.reserve(rows.items.size());
  std::int64_t expected_length = -1;
  for (std::size_t index = 0; index < rows.items.size(); ++index) {
    const JsonValue& row = rows.items[index];
    const std::string at = number_text(static_cast<std::int64_t>(index));
    if (!row.is_string()) fail(codes::k001, where + " 的第 " + at + " 行不是字符串");
    const std::int64_t code_points = static_cast<std::int64_t>(code_point_count(row.text));
    if (code_points == 0) fail(codes::k001, where + " 的第 " + at + " 行是空串");
    if (expected_length < 0) {
      expected_length = code_points;
    } else if (code_points != expected_length) {
      fail(codes::k001, where + " 的各行长度必须相等");
    }
    out.push_back(row.text);
  }
  return out;
}

std::shared_ptr<const Rows> checked_rows(const JsonValue& rows, const std::string& where,
                                         RowCache* cache, const JsonValue* source) {
  if (cache == nullptr || source == nullptr) {
    return std::make_shared<const Rows>(check_rows(rows, where));
  }
  const auto found = cache->rows.find(source);
  if (found != cache->rows.end()) return found->second;
  return cache->rows.emplace(source, std::make_shared<const Rows>(check_rows(rows, where)))
      .first->second;
}

syntax::RawOp check_op(const JsonValue& op_value, RowCache* cache, const JsonValue* source) {
  if (!op_value.is_object()) fail(codes::k001, "ops 的每个元素都必须是对象");
  const JsonValue* kind_value = member_of(op_value, "op");
  if (kind_value == nullptr) fail(codes::k001, "op 对象缺少 \"op\" 字段");
  if (!kind_value->is_string()) fail(codes::k001, "op 字段必须是字符串");
  syntax::RawOp op(kind_value->text, &op_value);
  const std::string& kind = op.kind;
  // 未知 op 只跳过"专属"检查：成员集合、数值域、token 都依赖知道这个 op 有哪些成员。
  if (!is_known_op(kind)) return op;

  if (kind == "fill") {
    expect_members(op_value, kind, {"slot"}, {});
    require_number_member(op_value, "slot", kind);
  } else if (kind == "rect") {
    expect_members(op_value, kind, {"x", "y", "w", "h", "slot"}, {});
    for (const char* name : {"x", "y", "w", "h", "slot"}) {
      require_number_member(op_value, name, kind);
    }
  } else if (kind == "pixel") {
    expect_members(op_value, kind, {"x", "y", "slot"}, {});
    for (const char* name : {"x", "y", "slot"}) require_number_member(op_value, name, kind);
  } else if (kind == "line") {
    expect_members(op_value, kind, {"x0", "y0", "x1", "y1", "slot"}, {});
    for (const char* name : {"x0", "y0", "x1", "y1", "slot"}) {
      require_number_member(op_value, name, kind);
    }
  } else if (kind == "grid") {
    expect_members(op_value, kind, {"x", "y", "grid"}, {});
    require_number_member(op_value, "x", kind);
    require_number_member(op_value, "y", kind);
    const JsonValue* rows = member_of(op_value, "grid");
    if (rows == nullptr || !rows->is_array()) {
      fail(codes::k001, "grid op 的 \"grid\" 必须是数组");
    }
    op.rows = checked_rows(*rows, "grid op", cache,
                           source != nullptr ? source->member("grid") : nullptr);
  } else if (kind == "mirror") {
    expect_members(op_value, kind, {"from", "to"}, {"flipX", "flipY"});
    const JsonValue& from = require_object_member(op_value, "from", kind);
    expect_members(from, "from", {"x", "y", "w", "h"}, {});
    for (const char* name : {"x", "y", "w", "h"}) require_number_member(from, name, "from");
    const JsonValue& to = require_object_member(op_value, "to", kind);
    expect_members(to, "to", {"x", "y"}, {});
    for (const char* name : {"x", "y"}) require_number_member(to, name, "to");
    optional_boolean_member(op_value, "flipX", kind);
    optional_boolean_member(op_value, "flipY", kind);
  } else if (kind == "erase") {
    expect_members(op_value, kind, {"x", "y", "w", "h"}, {});
    for (const char* name : {"x", "y", "w", "h"}) require_number_member(op_value, name, kind);
  } else if (kind == "stamp") {
    // §5.3：来源恰好一个，v1 起 sprite 与 asset 都合法。
    const bool has_sprite = member_of(op_value, "sprite") != nullptr;
    const bool has_asset = member_of(op_value, "asset") != nullptr;
    if (has_sprite && has_asset) {
      fail(codes::k001, "stamp 的 \"sprite\" 与 \"asset\" 不得同时出现");
    }
    if (!has_sprite && !has_asset) {
      fail(codes::k001, "stamp 必须恰好给出 \"sprite\" 或 \"asset\" 之一");
    }
    const char* source_name = has_asset ? "asset" : "sprite";
    if (has_asset) {
      expect_members(op_value, kind, {"asset", "x", "y"}, {"flipX", "flipY"});
    } else {
      expect_members(op_value, kind, {"sprite", "x", "y"}, {"flipX", "flipY"});
    }
    // 局部名不得与函数参数 `source` 同名：/W4 的 C4457 会把它报成隐藏参数的警告。
    const JsonValue& source_value = *member_of(op_value, source_name);
    if (!source_value.is_string()) {
      fail(codes::k001, std::string("stamp 的 \"") + source_name + "\" 必须是字符串");
    }
    if (has_asset) {
      op.asset.share(source_value.text);
    } else {
      op.sprite.share(source_value.text);
    }
    require_number_member(op_value, "x", kind);
    require_number_member(op_value, "y", kind);
    optional_boolean_member(op_value, "flipX", kind);
    optional_boolean_member(op_value, "flipY", kind);
  }
  return op;
}

void phase_structure(const JsonValue& root, syntax::Skeleton& doc, const ValidateOptions& options) {
  RowCache* cache = options.row_cache;
  const JsonValue* source = cache != nullptr ? options.declaration_source : nullptr;
  for (const auto& entry : root.members) {
    const std::string& name = entry.first;
    if (one_of(name, {"format", "version", "encoding", "width", "height", "palette",
                      "sprites", "layers", "assets", "params"})) {
      continue;
    }
    fail(codes::k001, "顶层出现未定义字段: \"" + name + "\"");
  }

  const JsonValue* format = member_of(root, "format");
  if (format == nullptr) fail(codes::k001, "缺少必需字段: \"format\"");
  if (!format->is_string() || format->text != "PXL") {
    fail(codes::k001, "format 必须恒为 \"PXL\"");
  }

  const JsonValue* version = member_of(root, "version");
  if (version == nullptr) fail(codes::k001, "缺少必需字段: \"version\"");
  if (!version->is_number()) fail(codes::k001, "version 必须是数字");
  const NumInfo version_info = analyze_number(version->text);
  // in_range 必须一起查：超出 64 位的词法在 Num 里是"是整数但不可表示"，其 value 无意义。
  if (!version_info.integral || !version_info.in_range || version_info.value != 1) {
    fail(codes::k001, "version 必须恒为 1，收到 " + version->text);
  }

  const JsonValue* encoding = member_of(root, "encoding");
  if (encoding == nullptr) fail(codes::k001, "缺少必需字段: \"encoding\"");
  if (!encoding->is_string()) fail(codes::k001, "encoding 必须是字符串");
  doc.encoding = encoding->text;

  const JsonValue* width = member_of(root, "width");
  if (width == nullptr) fail(codes::k001, "缺少必需字段: \"width\"");
  if (!width->is_number()) fail(codes::k001, "width 必须是数字");
  doc.width_lexeme = width->text;

  const JsonValue* height = member_of(root, "height");
  if (height == nullptr) fail(codes::k001, "缺少必需字段: \"height\"");
  if (!height->is_number()) fail(codes::k001, "height 必须是数字");
  doc.height_lexeme = height->text;

  // v1 允许省略 palette（透明填充、纯 asset 文档用不到颜色）。
  const JsonValue* palette = member_of(root, "palette");
  if (palette != nullptr) {
    if (!palette->is_array()) fail(codes::k001, "palette 必须是数组");
    for (const JsonValue& item : palette->items) {
      if (!item.is_string()) fail(codes::k001, "palette 的每一项都必须是字符串");
      doc.palette.push_back(item.text);
    }
  }

  const JsonValue* sprites = member_of(root, "sprites");
  if (sprites != nullptr) {
    if (!sprites->is_object()) fail(codes::k001, "sprites 必须是对象");
    const JsonValue* original = source != nullptr ? source->member("sprites") : nullptr;
    for (std::size_t index = 0; index < sprites->members.size(); ++index) {
      const auto& entry = sprites->members[index];
      const std::string& name = entry.first;
      require_name(name, "sprite 名");
      if (!entry.second.is_array()) {
        fail(codes::k001, "sprite \"" + name + "\" 的值必须是数组");
      }
      doc.sprite_names.push_back(name);
      doc.sprite_rows.emplace(name, checked_rows(entry.second, "sprite \"" + name + "\"", cache,
                              original != nullptr ? &original->members[index].second : nullptr));
    }
  }

  const JsonValue* layers = member_of(root, "layers");
  if (layers == nullptr) fail(codes::k001, "缺少必需字段: \"layers\"");
  if (!layers->is_array()) fail(codes::k001, "layers 必须是数组");
  if (layers->items.empty()) fail(codes::k001, "layers 至少要有 1 个图层");
  std::set<std::string> layer_names;
  const JsonValue* original_layers = source != nullptr ? source->member("layers") : nullptr;
  for (std::size_t index = 0; index < layers->items.size(); ++index) {
    const JsonValue& layer_value = layers->items[index];
    if (!layer_value.is_object()) fail(codes::k001, "layers 的每个元素都必须是对象");
    for (const auto& entry : layer_value.members) {
      const std::string& name = entry.first;
      if (name != "name" && name != "blend" && name != "ops") {
        fail(codes::k001, "图层对象出现未定义字段: \"" + name + "\"");
      }
    }

    const JsonValue* name_value = member_of(layer_value, "name");
    if (name_value == nullptr) fail(codes::k001, "缺少必需字段: \"name\"");
    if (!name_value->is_string()) fail(codes::k001, "图层 name 必须是字符串");
    require_name(name_value->text, "图层名");
    if (!layer_names.insert(name_value->text).second) {
      fail(codes::k001, "图层名在文档内重复: \"" + name_value->text + "\"");
    }

    const JsonValue* blend_value = member_of(layer_value, "blend");
    if (blend_value == nullptr) fail(codes::k001, "缺少必需字段: \"blend\"");
    if (!blend_value->is_string()) fail(codes::k001, "图层 blend 必须是字符串");
    if (blend_value->text != "normal" && blend_value->text != "multiply"
        && blend_value->text != "mask") {
      fail(codes::k001, "图层 blend 取值非法: " + blend_value->text);
    }

    const JsonValue* ops_value = member_of(layer_value, "ops");
    if (ops_value == nullptr) fail(codes::k001, "缺少必需字段: \"ops\"");
    if (!ops_value->is_array()) fail(codes::k001, "图层 ops 必须是数组");

    syntax::RawLayer layer;
    layer.name = name_value->text;
    layer.blend = blend_value->text;
    layer.ops.reserve(ops_value->items.size());
    const JsonValue* original_ops = original_layers != nullptr
        ? original_layers->items[index].member("ops") : nullptr;
    for (std::size_t op = 0; op < ops_value->items.size(); ++op) {
      layer.ops.push_back(check_op(ops_value->items[op], cache,
                                   original_ops != nullptr ? &original_ops->items[op] : nullptr));
    }
    doc.layers.push_back(std::move(layer));
  }
}

// asset 声明的结构检查：逻辑路径留到阶段 R1，声明数上限属编译期的文档级数值域。
void phase_assets(const JsonValue& root, syntax::Skeleton& doc) {
  const JsonValue* assets = member_of(root, "assets");
  if (assets == nullptr) return;
  if (!assets->is_object()) fail(codes::k001, "\"assets\" 必须是对象");
  for (const auto& entry : assets->members) {
    const std::string& name = entry.first;
    const JsonValue& value = entry.second;
    if (!is_declared_name(name)) {
      fail(codes::k001, "asset 名不匹配 [a-z][a-z0-9_]{0,63}: \"" + name + "\"");
    }
    if (!value.is_object()) fail(codes::k001, "asset \"" + name + "\" 必须是对象");
    for (const auto& member : value.members) {
      const std::string& field = member.first;
      if (field != "kind" && field != "path" && field != "params") {
        fail(codes::k001,
             "asset \"" + name + "\" 出现未定义字段: \"" + field + "\"");
      }
    }
    const JsonValue* kind = member_of(value, "kind");
    if (kind == nullptr) fail(codes::k001, "asset \"" + name + "\" 缺少 \"kind\"");
    if (!kind->is_string()) {
      fail(codes::k001, "asset \"" + name + "\" 的 \"kind\" 必须是字符串");
    }
    if (kind->text != "pxl" && kind->text != "png") {
      fail(codes::k001, "asset \"" + name + "\" 的 kind 只能是 \"pxl\" 或 \"png\"");
    }
    const JsonValue* path = member_of(value, "path");
    if (path == nullptr) fail(codes::k001, "asset \"" + name + "\" 缺少 \"path\"");
    if (!path->is_string()) {
      fail(codes::k001, "asset \"" + name + "\" 的 \"path\" 必须是字符串");
    }
    const JsonValue* params = member_of(value, "params");
    if (params != nullptr) {
      if (!params->is_object()) {
        fail(codes::k001, "asset \"" + name + "\" 的 \"params\" 必须是对象");
      }
      if (kind->text == "png") {
        fail(codes::k001, "kind=png 的 asset 不得有 \"params\"");
      }
      for (const auto& member : params->members) {
        const JsonValue& param_value = member.second;
        if (param_value.kind == JsonKind::kNull || param_value.is_array()
            || param_value.is_object()) {
          fail(codes::k001, "asset \"" + name + "\" 的 params 值 \"" + member.first
                               + "\" 必须是常量或参引");
        }
      }
    }
    syntax::RawAsset asset;
    asset.name = name;
    asset.kind = kind->text;
    asset.path = path->text;
    asset.params = params;
    doc.assets.push_back(std::move(asset));
  }
}

void check_token_chars(const std::string& row, int token_width_value, const std::string& where,
                       std::int64_t row_index) {
  std::size_t offset = 0;
  while (offset < row.size()) {
    const CodePoint point = code_point_at(row, offset);
    offset = point.next;
    bool legal;
    if (token_width_value == 1) {
      legal = point.value == '.'
          || (point.value < 0x80u && char_token_index(static_cast<char>(point.value)) >= 0);
    } else {
      legal = point.value < 0x80u && is_upper_hex_digit(static_cast<char>(point.value));
    }
    if (!legal) {
      fail(codes::k001, where + " 第 " + number_text(row_index) + " 行含非法 token 字符 U+"
           + to_hex4(point.value));
    }
  }
}

// 逐码点检查字符集：不用宿主的"是否为空白"分类（规范 §3.4 只认枚举出的字符集），
// 否则 U+00A0 这类码点在不同语言里分类不同，同一份文件会得到两个答案。
void check_token_rows(const std::vector<std::string>& rows, int token_width_value,
                      const std::string& where) {
  for (std::size_t index = 0; index < rows.size(); ++index) {
    const std::string& row = rows[index];
    const std::int64_t code_points = static_cast<std::int64_t>(code_point_count(row));
    if (code_points % token_width_value != 0) {
      fail(codes::k001, where + " 第 " + number_text(static_cast<std::int64_t>(index))
           + " 行字符数 " + number_text(code_points) + " 不是 token 宽度 "
           + number_text(token_width_value) + " 的正整数倍");
    }
    check_token_chars(row, token_width_value, where, static_cast<std::int64_t>(index));
  }
}

void phase_tokens(syntax::Skeleton& doc, int token_width_value, RowCache* cache) {
  if (cache == nullptr || cache->sprite_tokens_checked.count(token_width_value) == 0) {
    for (const std::string& name : doc.sprite_names) {
      check_token_rows(*doc.sprite_rows.at(name), token_width_value, "sprite \"" + name + "\"");
    }
    if (cache != nullptr) cache->sprite_tokens_checked.insert(token_width_value);
  }
  for (const syntax::RawLayer& layer : doc.layers) {
    for (const syntax::RawOp& op : layer.ops) {
      if (op.kind == "grid") {
        const auto key = std::make_pair(op.rows, token_width_value);
        if (cache == nullptr || cache->grid_tokens_checked.count(key) == 0) {
          check_token_rows(*op.rows, token_width_value, "grid op");
          if (cache != nullptr) cache->grid_tokens_checked.insert(key);
        }
      }
    }
  }
}

int require_integer(const std::string& lexeme, std::int64_t min, std::int64_t max,
                    const std::string& where) {
  const NumInfo info = analyze_number(lexeme);
  if (!info.integral) fail(codes::k002, where + " 必须是整数值，收到 " + lexeme);
  if (!info.in_range || info.value < min || info.value > max) {
    fail(codes::k002, where + " = " + lexeme + " 越出允许区间 " + number_text(min) + ".."
         + number_text(max));
  }
  return static_cast<int>(info.value);
}

// 尚未插值的参引不能进数值域判定：值域要在替换后的具体文档上按目标字段原码判。
int require_coord(const syntax::RawOp& op, const char* member) {
  if (deferred_member(*op.value, member)) return 0;
  return require_integer(member_text(*op.value, member), -kMaxCoord, kMaxCoord,
                         op.kind + "." + member);
}

int require_coord(const syntax::RawOp& op, const char* group, const char* member) {
  const JsonValue& holder = *member_of(*op.value, group);
  if (deferred_member(holder, member)) return 0;
  return require_integer(member_text(holder, member), -kMaxCoord, kMaxCoord,
                         op.kind + "." + group + "." + member);
}

int require_span(const syntax::RawOp& op, const char* member) {
  if (deferred_member(*op.value, member)) return 0;
  return require_integer(member_text(*op.value, member), 0, kMaxDimension,
                         op.kind + "." + member);
}

int require_span(const syntax::RawOp& op, const char* group, const char* member) {
  const JsonValue& holder = *member_of(*op.value, group);
  if (deferred_member(holder, member)) return 0;
  return require_integer(member_text(holder, member), 0, kMaxDimension,
                         op.kind + "." + group + "." + member);
}

int require_slot(const syntax::RawOp& op, const char* member) {
  if (deferred_member(*op.value, member)) return 0;
  return require_integer(member_text(*op.value, member), 0, kMaxSlot, op.kind + "." + member);
}

bool read_boolean(const syntax::RawOp& op, const char* member) {
  const JsonValue* value = member_of(*op.value, member);
  return value != nullptr && value->is_boolean() && value->truth;
}

void phase_op_numbers(syntax::RawOp& op) {
  const std::string& kind = op.kind;
  if (kind == "fill") {
    op.slot = require_slot(op, "slot");
  } else if (kind == "rect") {
    op.x = require_coord(op, "x");
    op.y = require_coord(op, "y");
    op.w = require_span(op, "w");
    op.h = require_span(op, "h");
    op.slot = require_slot(op, "slot");
  } else if (kind == "pixel") {
    op.x = require_coord(op, "x");
    op.y = require_coord(op, "y");
    op.slot = require_slot(op, "slot");
  } else if (kind == "line") {
    op.x0 = require_coord(op, "x0");
    op.y0 = require_coord(op, "y0");
    op.x1 = require_coord(op, "x1");
    op.y1 = require_coord(op, "y1");
    op.slot = require_slot(op, "slot");
  } else if (kind == "grid") {
    op.x = require_coord(op, "x");
    op.y = require_coord(op, "y");
  } else if (kind == "mirror") {
    op.from_x = require_coord(op, "from", "x");
    op.from_y = require_coord(op, "from", "y");
    op.from_w = require_span(op, "from", "w");
    op.from_h = require_span(op, "from", "h");
    op.x = require_coord(op, "to", "x");
    op.y = require_coord(op, "to", "y");
    op.flip_x = read_boolean(op, "flipX");
    op.flip_y = read_boolean(op, "flipY");
  } else if (kind == "erase") {
    op.x = require_coord(op, "x");
    op.y = require_coord(op, "y");
    op.w = require_span(op, "w");
    op.h = require_span(op, "h");
  } else if (kind == "stamp") {
    // asset 的实际尺寸要等解析期才知道：这里只登记名字，像素写入量由编译器按实际面积计。
    if (member_of(*op.value, "asset") != nullptr) {
      op.asset.share(member_of(*op.value, "asset")->text);
    } else {
      op.sprite.share(member_of(*op.value, "sprite")->text);
    }
    op.x = require_coord(op, "x");
    op.y = require_coord(op, "y");
    op.flip_x = read_boolean(op, "flipX");
    op.flip_y = read_boolean(op, "flipY");
  }
}

std::int64_t clipped_area(std::int64_t width, std::int64_t height, std::int64_t x,
                          std::int64_t y, std::int64_t w, std::int64_t h) {
  if (w <= 0 || h <= 0) return 0;
  const std::int64_t left = std::max<std::int64_t>(0, x);
  const std::int64_t top = std::max<std::int64_t>(0, y);
  const std::int64_t right = std::min<std::int64_t>(width, x + w);
  const std::int64_t bottom = std::min<std::int64_t>(height, y + h);
  if (left >= right || top >= bottom) return 0;
  return (right - left) * (bottom - top);
}

bool inside(std::int64_t width, std::int64_t height, std::int64_t x, std::int64_t y) {
  return x >= 0 && x < width && y >= 0 && y < height;
}

bool op_has_reference(const syntax::RawOp& op) {
  if (op.kind == "mirror") {
    const JsonValue* to = member_of(*op.value, "to");
    if (to != nullptr && (deferred_member(*to, "x") || deferred_member(*to, "y"))) {
      return true;
    }
  }
  return deferred_member(*op.value, "x") || deferred_member(*op.value, "y")
      || deferred_member(*op.value, "w") || deferred_member(*op.value, "h")
      || deferred_member(*op.value, "x0") || deferred_member(*op.value, "y0")
      || deferred_member(*op.value, "x1") || deferred_member(*op.value, "y1")
      || deferred_member(*op.value, "rows");
}

// 一条 op 裁剪后的像素写入数（§5.0.2 的计数口径）：line 按步数计（越界点也走一步），
// grid / stamp 按与画布求交后的行列计，mirror 按目标侧面积计。
std::int64_t op_work(const syntax::RawOp& op, int width, int height, int token_width_value) {
  const std::int64_t w = width;
  const std::int64_t h = height;
  if (op.kind == "fill") return w * h;
  if (op.kind == "rect" || op.kind == "erase") {
    return clipped_area(w, h, op.x, op.y, op.w, op.h);
  }
  if (op.kind == "pixel") return inside(w, h, op.x, op.y) ? 1 : 0;
  if (op.kind == "line") {
    const std::int64_t dx = op.x1 > op.x0 ? op.x1 - op.x0 : op.x0 - op.x1;
    const std::int64_t dy = op.y1 > op.y0 ? op.y1 - op.y0 : op.y0 - op.y1;
    return std::max<std::int64_t>(dx, dy) + 1;
  }
  if (op.kind == "mirror") return clipped_area(w, h, op.x, op.y, op.from_w, op.from_h);
  const auto& rows = op.kind == "grid" ? op.rows : op.sprite_data;
  if (rows != nullptr) {
    // The token phase has already validated ASCII and rectangular rows.
    const std::int64_t columns = rows->front().size() / token_width_value;
    return clipped_area(w, h, op.x, op.y, std::min<std::int64_t>(columns, kMaxTokensPerRow),
                        static_cast<std::int64_t>(rows->size()));
  }
  return 0;
}

// 行 token 数上界限制的是 token 数而不是字符数：index4 档一行可以合法地有 262144 个
// 字符，却只能有 65536 个 token。按字符数判会把一份合法文档误拒。
void check_token_count(const std::vector<std::string>& rows, int token_width_value,
                       const std::string& where) {
  for (std::size_t index = 0; index < rows.size(); ++index) {
    const std::int64_t tokens =
        static_cast<std::int64_t>(code_point_count(rows[index])) / token_width_value;
    if (tokens > kMaxTokensPerRow) {
      fail(codes::k002, where + " 第 " + number_text(static_cast<std::int64_t>(index))
           + " 行有 " + number_text(tokens) + " 个 token，超过 65536");
    }
  }
}

void phase_numbers(syntax::Skeleton& doc, int token_width_value, RowCache* cache) {
  doc.width = require_integer(doc.width_lexeme, 1, kMaxDimension, "width");
  doc.height = require_integer(doc.height_lexeme, 1, kMaxDimension, "height");

  // 资源乘积必须用 64 位：65536 × 65536 用 32 位算会回绕成 0，超限文档因此"通过"。
  const std::int64_t area = static_cast<std::int64_t>(doc.width) * doc.height;
  if (area > kMaxArea) {
    fail(codes::k002, "width × height = " + number_text(area) + " 超过 2^22");
  }
  const std::int64_t layer_count = static_cast<std::int64_t>(doc.layers.size());
  if (layer_count > kMaxLayers) {
    fail(codes::k002, "图层数 " + number_text(layer_count) + " 超过 256");
  }
  if (layer_count * area > kMaxLayersTimesArea) {
    fail(codes::k002, "图层数 × 面积 = " + number_text(layer_count * area) + " 超过 2^24");
  }
  const std::int64_t sprite_count = static_cast<std::int64_t>(doc.sprite_names.size());
  if (sprite_count > kMaxSprites) {
    fail(codes::k002, "sprites 项数 " + number_text(sprite_count) + " 超过 4096");
  }
  if (cache == nullptr || cache->sprite_counts_checked.count(token_width_value) == 0) {
    for (const std::string& name : doc.sprite_names) {
      const Rows& rows = *doc.sprite_rows.at(name);
      if (static_cast<std::int64_t>(rows.size()) > kMaxSpriteRows) {
        fail(codes::k002, "sprite \"" + name + "\" 有 "
             + number_text(static_cast<std::int64_t>(rows.size())) + " 行，超过 65536");
      }
      check_token_count(rows, token_width_value, "sprite \"" + name + "\"");
    }
    if (cache != nullptr) cache->sprite_counts_checked.insert(token_width_value);
  }
  if (static_cast<std::int64_t>(doc.doc_bytes) > kMaxDocBytes) {
    fail(codes::k002,
         "文档 UTF-8 字节数 " + number_text(static_cast<std::int64_t>(doc.doc_bytes))
             + " 超过 " + max_doc_bytes_text());
  }

  // Forwarded stamps share a text block. Cache both found and missing names by block
  // identity; missing names still fail in the reference phase, even off canvas.
  std::map<const std::string*, std::shared_ptr<const Rows>> sprite_lookup;
  std::int64_t raster_work = 0;
  for (syntax::RawLayer& layer : doc.layers) {
    const std::int64_t op_count = static_cast<std::int64_t>(layer.ops.size());
    if (op_count > kMaxOpsPerLayer) {
      fail(codes::k002, "图层 \"" + layer.name + "\" 有 " + number_text(op_count)
           + " 条 op，超过 32768");
    }
    for (syntax::RawOp& op : layer.ops) {
      if (!is_known_op(op.kind)) continue;
      phase_op_numbers(op);
      if (op.kind == "grid") {
        const auto key = std::make_pair(op.rows, token_width_value);
        if (cache == nullptr || cache->grid_counts_checked.count(key) == 0) {
          check_token_count(*op.rows, token_width_value, "grid op");
          if (cache != nullptr) cache->grid_counts_checked.insert(key);
        }
      }
      if (op.kind == "stamp" && op.value->member("sprite") != nullptr) {
        const auto lookup = sprite_lookup.try_emplace(&op.sprite.get());
        if (lookup.second) {
          const auto found = doc.sprite_rows.find(op.sprite);
          if (found != doc.sprite_rows.end()) lookup.first->second = found->second;
        }
        op.sprite_data = lookup.first->second;
      }
      // 坐标还是参引时（尚未插值）**不计工作量**：占位值 0 可能算出错误的交集面积，
      // 而替换后的具体文档会带着真实数值重新走一遍本阶段，那时才该判预算。
      if (op_has_reference(op)) continue;
      raster_work += op_work(op, doc.width, doc.height, token_width_value);
      if (raster_work > kMaxRasterWork) {
        fail(codes::k002, "光栅工作 " + number_text(raster_work)
             + " 超过 2^22 的预算（裁剪后的像素写入总数）");
      }
    }
  }
}

void phase_op_names(const syntax::Skeleton& doc) {
  for (const syntax::RawLayer& layer : doc.layers) {
    for (const syntax::RawOp& op : layer.ops) {
      if (!is_known_op(op.kind)) fail(codes::k004, "未知 op: \"" + op.kind + "\"");
    }
  }
}

int decode_slot(const std::string& row, std::size_t offset, int token_width_value) {
  if (token_width_value == 1) {
    const char ch = row[offset];
    if (ch == '.') return 0;
    return char_token_index(ch) + 1;
  }
  int value = 0;
  for (int index = 0; index < token_width_value; ++index) {
    value = value * 16 + hex_digit(row[offset + static_cast<std::size_t>(index)]);
  }
  return value;
}

// 行在阶段 5 已通过字符集检查，因此这里全是 ASCII：按字节切 token 与按码点切等价。
void check_row_slots(const std::vector<std::string>& rows, int token_width_value,
                     std::int64_t palette_size, const std::string& where) {
  for (std::size_t row_index = 0; row_index < rows.size(); ++row_index) {
    const std::string& row = rows[row_index];
    for (std::size_t offset = 0;
         offset + static_cast<std::size_t>(token_width_value) <= row.size();
         offset += static_cast<std::size_t>(token_width_value)) {
      const int slot = decode_slot(row, offset, token_width_value);
      if (slot > palette_size) {
        fail(codes::k005, where + " 第 " + number_text(static_cast<std::int64_t>(row_index))
             + " 行的 token 指向 slot " + number_text(slot) + "，超过 palette 长度 "
             + number_text(palette_size));
      }
    }
  }
}

// 每次 stamp 都线性扫一遍全部 asset 声明：4096 个 asset × 8 层 × 32768 条 stamp 全指向
// 最后一个声明时是约 1e9 次比较（文档才 27 MB，声明数/层数/op 数都在上限内）。
// 所以在遍历 op 之前先把名字收进集合，查一次 O(log n)。
std::set<std::string> asset_names(const syntax::Skeleton& doc) {
  std::set<std::string> out;
  for (const syntax::RawAsset& asset : doc.assets) out.insert(asset.name);
  return out;
}

void phase_references(syntax::Skeleton& doc, int token_width_value, RowCache* cache) {
  const std::int64_t palette_size = static_cast<std::int64_t>(doc.palette.size());
  if (palette_size > kMaxPalette) {
    fail(codes::k005, "palette 长度 " + number_text(palette_size) + " 无档位可派生");
  }
  for (std::size_t index = 0; index < doc.palette.size(); ++index) {
    const std::string& item = doc.palette[index];
    const std::string at = number_text(static_cast<std::int64_t>(index) + 1);
    // 参引的调色板项要等插值才能定型："替换后不是八位大写十六进制"由再次校验判 PXL005。
    if (is_reference_text(item)) continue;
    if (code_point_count(item) != 8 || !is_upper_hex(item)) {
      fail(codes::k005, "palette 第 " + at + " 项不是 8 位大写十六进制");
    }
    if (item == "00000000") {
      fail(codes::k005, "palette 第 " + at + " 项是 00000000，与透明 slot 冲突");
    }
  }

  const std::int64_t max_slot = std::min<std::int64_t>(tier_capacity(doc.encoding), palette_size);
  const std::set<std::string> assets = asset_names(doc);
  for (syntax::RawLayer& layer : doc.layers) {
    for (syntax::RawOp& op : layer.ops) {
      if (op.kind == "grid") {
        // grid 的 slot 全来自 token 解码，没有数值 slot 参数。
        const auto key = std::make_tuple(op.rows, token_width_value, palette_size);
        if (cache == nullptr || cache->grid_slots_checked.count(key) == 0) {
          check_row_slots(*op.rows, token_width_value, palette_size, "grid op");
          if (cache != nullptr) cache->grid_slots_checked.insert(key);
        }
      } else if (op.kind == "erase") {
        // erase 没有 slot 参数，隐含写 slot 0（§5.7）。
      } else if (op.kind == "stamp") {
        // 按**来源成员是否存在**分流，不看它是否为空串：`{"op":"stamp","asset":"",...}`
        // 显式声明了 asset，就该按「未声明的 asset」报 PXL005，而不是掉进 sprite 分支去
        // 报一个用户根本没写过的 sprite 名字。Java 的 Validator.java:786 同样判 null。
        const bool has_asset_member = op.value != nullptr && op.value->member("asset") != nullptr;
        if (has_asset_member) {
          if (!is_reference_text(op.asset) && assets.count(op.asset) == 0) {
            fail(codes::k005, "stamp 引用了未声明的 asset: \"" + op.asset + "\"");
          }
        } else if (!is_reference_text(op.sprite)
                   && op.sprite_data == nullptr) {
          fail(codes::k005, "stamp 引用了不存在的 sprite: \"" + op.sprite + "\"");
        }
      } else if (op.slot > max_slot) {
        fail(codes::k005, op.kind + ".slot = " + number_text(op.slot) + " 超过上限 "
             + number_text(max_slot));
      }
    }
  }

  // 未被任何 stamp 引用的 sprite 同样要校验（阶段 10 明写"未引用不等于不校验"）。
  const auto key = std::make_pair(token_width_value, palette_size);
  if (cache == nullptr || cache->sprite_slots_checked.count(key) == 0) {
    for (const std::string& name : doc.sprite_names) {
      check_row_slots(*doc.sprite_rows.at(name), token_width_value, palette_size,
                      "sprite \"" + name + "\"");
    }
    if (cache != nullptr) cache->sprite_slots_checked.insert(key);
  }
}

// 阶段 R1：把每个声明的 path 规范化成相对 asset root 的唯一名称（原地替换）。
// 先单独查语法，让"大写 / 反斜杠 / . 段"报在"规范化"之前，诊断更准。
void normalize_asset_paths(syntax::Skeleton& doc, const std::string& document_path) {
  for (syntax::RawAsset& asset : doc.assets) {
    logical_path_syntax_only(asset.path);
    asset.path = logical_path_resolve(document_path, asset.path);
  }
}

Rgba hex_to_rgba(const std::string& hex) {
  Rgba out{};
  for (std::size_t index = 0; index < 4; ++index) {
    const int high = hex_digit(hex[index * 2]);
    const int low = hex_digit(hex[index * 2 + 1]);
    out[index] = static_cast<std::uint8_t>((high << 4) | low);
  }
  return out;
}

Doc build(const syntax::Skeleton& doc) {
  Doc out;
  out.width = doc.width;
  out.height = doc.height;
  out.encoding = doc.encoding;
  out.palette.reserve(doc.palette.size());
  for (const std::string& hex : doc.palette) {
    // 尚未插值的参引没有颜色可物化：占位成透明，插值后重跑本函数才得到真实颜色。
    out.palette.push_back(is_reference_text(hex) ? Rgba{0, 0, 0, 0} : hex_to_rgba(hex));
  }
  out.sprites = std::make_shared<const decltype(doc.sprite_rows)>(doc.sprite_rows);
  for (const syntax::RawAsset& raw : doc.assets) {
    Asset asset;
    asset.kind = raw.kind;
    asset.path = raw.path;
    asset.params = raw.params;
    out.assets.emplace(raw.name, std::move(asset));
  }
  for (const syntax::RawParam& raw : doc.params) out.params.emplace(raw.name, raw.decl);
  out.layers.reserve(doc.layers.size());
  for (const syntax::RawLayer& raw_layer : doc.layers) {
    Layer layer;
    layer.name = raw_layer.name;
    layer.blend = raw_layer.blend;
    layer.ops.reserve(raw_layer.ops.size());
    for (const syntax::RawOp& raw_op : raw_layer.ops) layer.ops.push_back(raw_op);
    out.layers.push_back(std::move(layer));
  }
  return out;
}

}  // namespace

ParamPhase validate_param_phase(const JsonValue& root) {
  if (!root.is_object()) fail(codes::k001, "顶层必须是 JSON 对象");
  std::vector<LenientParam> lenient;
  collect_lenient_params(root, lenient);
  {
    std::string where;
    std::vector<std::string> parts;
    scan_references(root, where, parts, "");
  }
  check_symbol_defaults(root, lenient);
  ParamPhase phase;
  // 宽声明保留源顺序；映射按 ASCII 序做绑定检查。
  for (const LenientParam& param : lenient) {
    phase.declarations.emplace(param.name, ParamPhase::Decl{param.decl, param.fallback});
  }
  return phase;
}

Doc validate_document(std::size_t doc_bytes, const JsonValue& root,
                      const std::string& document_path,
                      const ValidateOptions& options) {
  if (!root.is_object()) fail(codes::k001, "顶层必须是 JSON 对象");
  syntax::Skeleton doc;
  doc.doc_bytes = doc_bytes;

  // ---------- 阶段 P：参数声明、参引语法、白名单位置（Extension §11.2 第 3 行） ----------
  // 替换本身要 bindings，留给调用方；白名单位置上的参引原样留在模型里。
  // 绑定后的具体文档不再重跑阶段 P：绑定值可以是任意字面量（例如 sprite 名 "$!"），
  // 在这里重扫会被误判成非法参引而报 PXL012；参考实现此时直接进结构阶段、按非法 sprite
  // 名报 PXL001。声明数统计仍走 declaration_source（替换前的原树）。
  if (options.declaration_source == nullptr) {
    phase_params(root, doc);
    validate_params_strict(root);
  } else {
    // 绑定路径（bind.cpp）已经完成 P1..P4 与替换；这里补阶段 4 的严格声明检查，
    // 仍然先于 assets/其他结构检查。
    validate_params_strict(*options.declaration_source);
  }

  // ---------- 阶段 3：结构、成员集合、类型类别、字面量合法性 ----------
  phase_structure(root, doc, options);
  phase_assets(root, doc);

  // ---------- 阶段 4：encoding 取值 ----------
  if (doc.encoding != "char" && doc.encoding != "index" && doc.encoding != "index4") {
    fail(codes::k003, "encoding 取值非法: " + doc.encoding);
  }
  const int token_width_value = token_width(doc.encoding);

  // ---------- 阶段 5：依赖 token 宽度的检查 ----------
  phase_tokens(doc, token_width_value, options.row_cache);

  // ---------- 阶段 6 的一部分：文档级声明数上限（Extension §10.1） ----------
  // 三条约束同时成立：①不早于阶段 3（否则结构错 PXL001 会被 PXL002 抢掉）；②不早于
  // 阶段 5（声明数是数值域 PXL002，token 检查是 PXL001，规范阶段序优先）；
  // ③不早于阶段 4（encoding 非法时先报 PXL003）。
  // 声明要在**替换前**的树上数：替换后的具体文档已经没有 params 成员，数出来永远是 0。
  // Java 的 Validator 也在阶段 5 之后判（它此前排在阶段 4 与 5 之间，属于偏离阶段表的位置，
  // 已按 §11.2 第 7 行一并修正）。
  phase_declaration_counts(options.declaration_source != nullptr ? *options.declaration_source
                                                                 : root);

  // ---------- 阶段 6：数值域与资源上界 ----------
  phase_numbers(doc, token_width_value, options.row_cache);

  // ---------- 阶段 7：档位是否等于由 palette 长度派生出的值 ----------
  // palette 长度 >= 65536 时不存在可派生的档位，本阶段跳过（留给阶段 9）。
  if (static_cast<std::int64_t>(doc.palette.size()) <= kMaxPalette) {
    const char* derived = derive_encoding(static_cast<std::int64_t>(doc.palette.size()));
    if (doc.encoding != derived) {
      fail(codes::k003, "palette 长度 "
           + number_text(static_cast<std::int64_t>(doc.palette.size())) + " 应派生 " + derived
           + "，文档声明 " + doc.encoding);
    }
  }

  // ---------- 阶段 8：op 名是否在八条之内 ----------
  phase_op_names(doc);

  // ---------- 阶段 9：调色板、slot 引用、sprite / asset 引用 ----------
  phase_references(doc, token_width_value, options.row_cache);

  // ---------- 阶段 R1：逻辑路径语法与规范化（阶段 10 之后，core 的错误码优先级不变） ----------
  normalize_asset_paths(doc, document_path);

  return build(doc);
}

}  // namespace texel
