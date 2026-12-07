#include "core/bind.h"

#include <cstddef>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "core/codes.h"
#include "core/error.h"
#include "core/json.h"
#include "core/syntax.h"
#include "core/validator.h"

namespace texel {
namespace {

// ---------------------------------------------------------------- JSON 构造

JsonValue make_string(std::string text) {
  JsonValue out;
  out.kind = JsonKind::kString;
  out.text = std::move(text);
  return out;
}

JsonValue make_number(std::string lexeme) {
  JsonValue out;
  out.kind = JsonKind::kNumber;
  out.text = std::move(lexeme);
  return out;
}

JsonValue make_boolean(bool value) {
  JsonValue out;
  out.kind = JsonKind::kBoolean;
  out.truth = value;
  return out;
}

JsonValue make_array(std::vector<JsonValue> items) {
  JsonValue out;
  out.kind = JsonKind::kArray;
  out.items = std::move(items);
  return out;
}

// 成员顺序在树里是显式数组（契约 2：不依赖哈希迭代顺序），替换后必须逐字保持。
JsonValue make_object(std::vector<std::pair<std::string, JsonValue>> members) {
  JsonValue out;
  out.kind = JsonKind::kObject;
  out.members = std::move(members);
  return out;
}

// ---------------------------------------------------------------- 名字与字面量

// Extension §4.2 的参数名：ASCII，不看 locale（契约 2 的 C++ 版）。
bool is_param_name(const std::string& name) {
  if (name.empty() || name.size() > 64) return false;
  if (name[0] < 0x61 || name[0] > 0x7a) return false;
  for (std::size_t index = 1; index < name.size(); ++index) {
    const char ch = name[index];
    const bool ok = (ch >= 0x61 && ch <= 0x7a) || (ch >= 0x30 && ch <= 0x39) || ch == 0x5f;
    if (!ok) return false;
  }
  return true;
}

// 参引：符号 + 合法名字。以符号开头但名字不合法的候选不算参引（那是"参引语法错"）。
bool is_reference(const std::string& text) {
  return text.size() > 1 && text[0] == 0x24 && is_param_name(text.substr(1));
}

bool is_eight_upper_hex(const std::string& text) {
  if (text.size() != 8) return false;
  for (const char ch : text) {
    const bool upper_hex = (ch >= 0x30 && ch <= 0x39) || (ch >= 0x41 && ch <= 0x46);
    if (!upper_hex) return false;
  }
  return true;
}

// §6.4 的规范整数：无前导零、无加号、无小数点、无指数。
bool is_canonical_integer(const std::string& text) {
  std::size_t index = 0;
  if (index < text.size() && text[index] == 0x2d) ++index;
  if (index >= text.size()) return false;
  if (text[index] == 0x30) return index + 1 == text.size();
  if (text[index] < 0x31 || text[index] > 0x39) return false;
  for (++index; index < text.size(); ++index) {
    if (text[index] < 0x30 || text[index] > 0x39) return false;
  }
  return true;
}

// 诊断文案里的类型名：与参考实现的取值逐字相同。
const char* type_name(ParamType type) {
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

bool parse_declared_type(const std::string& text, ParamType& out) {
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

bool contains(const std::vector<std::string>& names, const std::string& value) {
  for (const std::string& name : names) {
    if (name == value) return true;
  }
  return false;
}

bool declares_member(const JsonValue* group, const std::string& name) {
  return group != nullptr && group->is_object() && group->member(name) != nullptr;
}

// ---------------------------------------------------------------- 声明的模型

// 一条已通过阶段 P 的声明。default 直接指向解析树里的节点：ParamDecl.integer_default
// 只在 int64 范围内有意义，超出范围的规范整数字面量必须回树里取（§6.4 的域由使用位置判）。
struct Decl {
  ParamType type = ParamType::kInteger;
  const JsonValue* fallback = nullptr;
};

// std::map 的键序是 byte-wise 的 ASCII 升序：参考实现显式排序，两者同序（契约 2）。
using Declarations = std::map<std::string, Decl>;
using Canonical = std::map<std::string, JsonValue>;

// 阶段 P 已经通过，这里的形状必然合法；剩下的分支只可能来自本模块的不变式被破坏，
// 因此仍然 fail（静默返回空表会把错误推给后面的阶段，换上不相干的码）。
Declarations read_declarations(const JsonValue& root) {
  Declarations out;
  const JsonValue* params = root.member("params");
  if (params == nullptr) return out;
  if (!params->is_object()) fail(codes::k001, "\"params\" 必须是对象");
  for (const auto& entry : params->members) {
    const JsonValue* type = entry.second.member("type");
    if (type == nullptr) fail(codes::k001, "参数 \"" + entry.first + "\" 缺少 \"type\"");
    if (!type->is_string()) {
      fail(codes::k001, "参数 \"" + entry.first + "\" 的 \"type\" 必须是字符串");
    }
    Decl decl;
    if (!parse_declared_type(type->text, decl.type)) {
      fail(codes::k001, "参数 \"" + entry.first + "\" 的 type 取值非法: " + type->text);
    }
    decl.fallback = entry.second.member("default");
    out.emplace(entry.first, decl);
  }
  return out;
}
// ---------------------------------------------------------------- 阶段 P 的复用

// 只保留成员名：符号默认值的判定只用到"这个名字声明过没有"，用不到声明体。
JsonValue names_only_assets(const JsonValue* assets) {
  std::vector<std::pair<std::string, JsonValue>> members;
  if (assets != nullptr && assets->is_object()) {
    std::size_t index = 0;
    for (const auto& entry : assets->members) {
      std::vector<std::pair<std::string, JsonValue>> decl;
      decl.emplace_back("kind", make_string("pxl"));
      decl.emplace_back("path", make_string("probe" + syntax::number_text(static_cast<std::int64_t>(index)) + ".pxl"));
      members.emplace_back(entry.first, make_object(std::move(decl)));
      ++index;
    }
  }
  return make_object(std::move(members));
}

JsonValue names_only_sprites(const JsonValue* sprites) {
  std::vector<std::pair<std::string, JsonValue>> members;
  if (sprites != nullptr && sprites->is_object()) {
    for (const auto& entry : sprites->members) {
      // 一行的透明 token（char 档位是 "."）：行内容对符号默认值的判定毫无影响。
      std::vector<JsonValue> rows;
      rows.push_back(make_string("."));
      members.emplace_back(entry.first, make_array(std::move(rows)));
    }
  }
  return make_object(std::move(members));
}

// 最小骨架的图层：一个必然合法的 fill（palette 只有一项，slot 1 在域内）。
JsonValue probe_layers() {
  std::vector<std::pair<std::string, JsonValue>> op;
  op.emplace_back("op", make_string("fill"));
  op.emplace_back("slot", make_number("1"));
  std::vector<JsonValue> ops;
  ops.push_back(make_object(std::move(op)));
  std::vector<std::pair<std::string, JsonValue>> layer;
  layer.emplace_back("name", make_string("probe"));
  layer.emplace_back("blend", make_string("normal"));
  layer.emplace_back("ops", make_array(std::move(ops)));
  std::vector<JsonValue> layers;
  layers.push_back(make_object(std::move(layer)));
  return make_array(std::move(layers));
}

// 阶段 P（声明语法、参引语法、符号默认值）只在 validate_document 里有一份实现，诊断文案
// 必须与参考实现逐字相同——所以这里不抄它，而是喂它一份**最小骨架**：params 原样，
// assets/sprites 只留名字，其余成员取必然合法的值，于是 core 阶段不可能失败，任何错误
// 都必然来自阶段 P。用一条不可达的分支换掉 300 行会漂移的复制品。
JsonValue param_phase_probe(const JsonValue& root) {
  std::vector<std::pair<std::string, JsonValue>> members;
  members.emplace_back("format", make_string("PXL"));
  members.emplace_back("version", make_number("1"));
  members.emplace_back("width", make_number("1"));
  members.emplace_back("height", make_number("1"));
  members.emplace_back("encoding", make_string("char"));
  std::vector<JsonValue> palette;
  palette.push_back(make_string("FF0000FF"));
  members.emplace_back("palette", make_array(std::move(palette)));
  members.emplace_back("layers", probe_layers());
  const JsonValue* params = root.member("params");
  if (params != nullptr) members.emplace_back("params", *params);
  members.emplace_back("assets", names_only_assets(root.member("assets")));
  members.emplace_back("sprites", names_only_sprites(root.member("sprites")));
  // 未知顶层成员**原样搬进骨架**：它们只可能让阶段 3 报 PXL001，而「257 个 params +
  // 未定义顶层字段」必须报结构错而不是 PXL002。不搬的话骨架里没有它，阶段 3 永远放行，
  // 声明数上限就会抢在结构错之前——这正是 issue #37 的一侧。
  for (const auto& entry : root.members) {
    static const char* const kSynthesized[] = {"format",     "version", "width",  "height", "encoding",
                                               "palette",    "layers",  "params", "assets", "sprites"};
    bool synthesized = false;
    for (const char* name : kSynthesized) {
      if (entry.first == name) {
        synthesized = true;
        break;
      }
    }
    if (!synthesized) members.push_back(entry);
  }
  return make_object(std::move(members));
}

// 声明数上限属于文档级数值域，参考实现把它排在 bindings 之后、替换之前（阶段表第 7 行）。
bool is_declaration_count_error(const PxlError& error) {
  if (error.code != codes::k002) return false;
  return error.detail.rfind("params 声明数 ", 0) == 0
      || error.detail.rfind("assets 声明数 ", 0) == 0;
}

// PxlCompiler.java:1009 的 validEncoding：缺失或非字符串都算"通过"，只有「是字符串且取值
// 非法」才是假。声明数上限不能抢在 PXL003 前面报，所以这条判据必须落在**真实 root** 上——
// 阶段 P 的骨架把 encoding 固定成 "char"，那里读不出文档自己的声明。
bool encoding_permits_declaration_counts(const JsonValue& root) {
  const JsonValue* encoding = root.member("encoding");
  if (encoding == nullptr || !encoding->is_string()) return true;
  const std::string& text = encoding->text;
  return text == "char" || text == "index" || text == "index4";
}

struct ParamPhase {
  Declarations declarations;
  bool counts_failed = false;
  PxlError counts_error;
};

ParamPhase run_param_phase(const JsonValue& root) {
  ParamPhase phase;
  try {
    // 字节数给 0：文档级字节上限是调用方（loader）的判定，不该在这里抢先。
    validate_document(0, param_phase_probe(root), "");
  } catch (const PxlException& error) {
    if (!is_declaration_count_error(error.error)) throw;
    phase.counts_failed = true;
    phase.counts_error = error.error;
  }
  phase.declarations = read_declarations(root);
  return phase;
}

// 参引语法与白名单位置（§6.2）跑在**原始树**上：阶段 P 是唯一产生 PXL012 的地方
// （见 codes.h 的码域），所以这里只接 PXL012。其余错误属于原始树自己的 core 阶段，
// 而参考实现从不校验原始树——它校验的是替换后的具体文档——因此一律忽略。
void scan_param_references(const JsonValue& root, std::size_t doc_bytes) {
  try {
    validate_document(doc_bytes, root, "");
  } catch (const PxlException& error) {
    if (error.error.code == codes::k012) throw;
  }
}

// ---------------------------------------------------------------- 字面量与类型

// 外部文本按声明类型变成强类型字面量；不符合规范形式即 PXL012（§6.5 第 2 步）。
JsonValue literal(const std::string& name, ParamType type, const std::string& text) {
  if (type == ParamType::kColor) {
    if (!is_eight_upper_hex(text)) {
      fail(codes::k012, "参数 \"" + name + "\" 的颜色必须是八位大写 RGBA 十六进制: " + text);
    }
    return make_string(text);
  }
  if (type == ParamType::kInteger) {
    // 位数不在这里限：规范整数字面量的范围由**使用位置**判（坐标越界是 PXL002，§6.5）。
    if (!is_canonical_integer(text)) {
      fail(codes::k012, "参数 \"" + name + "\" 的整数形式非法: " + text);
    }
    return make_number(text);
  }
  if (type == ParamType::kBoolean) {
    if (text != "true" && text != "false") {
      fail(codes::k012, "参数 \"" + name + "\" 的布尔值只能是 true/false: " + text);
    }
    return make_boolean(text == "true");
  }
  // asset / sprite 的值是**符号名**，合法性由"是否已声明"判定：不能套参数名规则，
  // v0 的 sprite 名允许连字符，也可以到 65 字符。
  return make_string(text);
}

// 已定型的 JSON 值必须与声明类型一致（§6.3：不做隐式转换）。参考实现对 bindTyped 的取值
// 复用默认值那套判据，连措辞一起——这里逐字保留，包括它原有的一处笔误。
void check_kind(const std::string& name, ParamType type, const JsonValue& value) {
  if (type == ParamType::kColor) {
    if (!value.is_string() || !is_eight_upper_hex(value.text)) {
      fail(codes::k012, "参数 \"" + name + "\" 的默认值必须是八位大写十七进制");
    }
    return;
  }
  if (type == ParamType::kInteger) {
    if (!value.is_number()) fail(codes::k012, "参数 \"" + name + "\" 的默认值必须是整数");
    literal(name, type, value.text);
    return;
  }
  if (type == ParamType::kBoolean) {
    if (!value.is_boolean()) fail(codes::k012, "参数 \"" + name + "\" 的默认值必须是布尔");
    return;
  }
  if (!value.is_string()) fail(codes::k012, "参数 \"" + name + "\" 的默认值必须是已声明的名字");
}

// 绑定得到的 asset/sprite 值也必须已声明：只查 default 会让未使用的非法绑定溜过去。
void validate_symbol_values(const Canonical& bound, const Declarations& declarations,
                            const JsonValue& root) {
  const JsonValue* assets = root.member("assets");
  const JsonValue* sprites = root.member("sprites");
  for (const auto& entry : bound) {
    const auto declaration = declarations.find(entry.first);
    if (declaration == declarations.end()) continue;
    if (!entry.second.is_string()) continue;
    const std::string& value = entry.second.text;
    if (declaration->second.type == ParamType::kAsset && !declares_member(assets, value)) {
      fail(codes::k012, "参数 \"" + entry.first + "\" 的绑定引用了未声明的 asset: " + value);
    }
    if (declaration->second.type == ParamType::kSprite && !declares_member(sprites, value)) {
      fail(codes::k012, "参数 \"" + entry.first + "\" 的绑定引用了未声明的 sprite: " + value);
    }
  }
}

// ---------------------------------------------------------------- §6.2 替换白名单

// 各 op 的整数成员（替换用的表与阶段 P 的白名单表**是两张表**，参考实现如此，逐条对齐）。
std::vector<std::string> integer_members(const std::string& kind) {
  if (kind == "fill") return {"slot"};
  if (kind == "rect") return {"x", "y", "w", "h", "slot"};
  if (kind == "pixel" || kind == "line") return {"x", "y", "x0", "y0", "x1", "y1", "slot"};
  if (kind == "grid" || kind == "erase") return {"x", "y", "w", "h"};
  if (kind == "stamp") return {"x", "y"};
  return {};
}

// 取一条绑定并按**位置需要的类型**判定：缺失、声明类型不符、JSON 形状不符都是 PXL012。
// 声明类型也是判据——sprite 与 asset 都是字符串，只看 JSON 形状分不开。
const JsonValue& require_reference(const Canonical& values, const Declarations& declarations,
                                   const std::string& reference, ParamType type) {
  const std::string name = reference.substr(1);
  const auto bound = values.find(name);
  if (bound == values.end()) fail(codes::k012, "引用了未声明的参数: \"" + name + "\"");
  const auto declared = declarations.find(name);
  if (declared != declarations.end() && declared->second.type != type) {
    fail(codes::k012, "参数 \"" + name + "\" 声明为 " + type_name(declared->second.type)
         + "，不能出现在需要 " + type_name(type) + " 的位置");
  }
  const JsonValue& value = bound->second;
  bool ok = value.is_string();
  if (type == ParamType::kBoolean) {
    ok = value.is_boolean();
  } else if (type == ParamType::kInteger) {
    ok = value.is_number();
  }
  if (!ok) {
    fail(codes::k012, "参数 \"" + name + "\" 的类型与该位置不符（需要 " + type_name(type) + "）");
  }
  return value;
}

void reject_reference(const JsonValue& value, const std::string& where) {
  if (value.is_string() && is_reference(value.text)) {
    fail(codes::k012, "参引出现在白名单之外的字段: \"" + where + "\"");
  }
}

JsonValue substitute_point(const JsonValue& point, const Canonical& values,
                           const Declarations& declarations) {
  if (!point.is_object()) return point;
  std::vector<std::pair<std::string, JsonValue>> members;
  for (const auto& entry : point.members) {
    const std::string& name = entry.first;
    const JsonValue& value = entry.second;
    if ((name == "x" || name == "y" || name == "w" || name == "h") && value.is_string()
        && is_reference(value.text)) {
      members.emplace_back(name, require_reference(values, declarations, value.text,
                                                  ParamType::kInteger));
    } else {
      reject_reference(value, name);
      members.emplace_back(name, value);
    }
  }
  return make_object(std::move(members));
}

JsonValue substitute_op(const JsonValue& op, const Canonical& values,
                        const Declarations& declarations) {
  if (!op.is_object()) return op;
  const JsonValue* kind_value = op.member("op");
  const std::string kind =
      kind_value != nullptr && kind_value->is_string() ? kind_value->text : std::string();
  const std::vector<std::string> integers = integer_members(kind);
  const bool is_stamp = kind == "stamp";
  std::vector<std::pair<std::string, JsonValue>> members;
  for (const auto& entry : op.members) {
    const std::string& name = entry.first;
    const JsonValue& value = entry.second;
    const bool deferred = value.is_string() && is_reference(value.text);
    if (contains(integers, name) && deferred) {
      members.emplace_back(name, require_reference(values, declarations, value.text,
                                                  ParamType::kInteger));
    } else if (is_stamp && (name == "flipX" || name == "flipY") && deferred) {
      members.emplace_back(name, require_reference(values, declarations, value.text,
                                                  ParamType::kBoolean));
    } else if (is_stamp && (name == "asset" || name == "sprite") && deferred) {
      const std::string bound_name = value.text.substr(1);
      const auto bound = values.find(bound_name);
      if (bound == values.end() || !bound->second.is_string()) {
        fail(codes::k012, "stamp 的 \"" + name + "\" 绑定的参数类型不符: " + value.text);
      }
      const ParamType wanted = name == "asset" ? ParamType::kAsset : ParamType::kSprite;
      const auto declared = declarations.find(bound_name);
      if (declared != declarations.end() && declared->second.type != wanted) {
        fail(codes::k012, "参数 \"" + bound_name + "\" 声明为 "
             + type_name(declared->second.type) + "，不能出现在需要 " + name + " 的位置");
      }
      members.emplace_back(name, bound->second);
    } else if (name == "from" || name == "to") {
      members.emplace_back(name, substitute_point(value, values, declarations));
    } else {
      reject_reference(value, name);
      members.emplace_back(name, value);
    }
  }
  return make_object(std::move(members));
}

JsonValue substitute_layers(const JsonValue& layers, const Canonical& values,
                            const Declarations& declarations) {
  std::vector<JsonValue> out;
  for (const JsonValue& layer : layers.items) {
    if (!layer.is_object()) {
      out.push_back(layer);
      continue;
    }
    std::vector<std::pair<std::string, JsonValue>> members;
    for (const auto& item : layer.members) {
      if (item.first == "ops" && item.second.is_array()) {
        std::vector<JsonValue> ops;
        ops.reserve(item.second.items.size());
        for (const JsonValue& op : item.second.items) {
          ops.push_back(substitute_op(op, values, declarations));
        }
        members.emplace_back(item.first, make_array(std::move(ops)));
      } else {
        reject_reference(item.second, item.first);
        members.emplace_back(item.first, item.second);
      }
    }
    out.push_back(make_object(std::move(members)));
  }
  return make_array(std::move(out));
}

// asset 声明里的父参引（§5.2）：值直接换成**已定型的 JSON 值**，强类型因此得以保留。
// 来源参数类型的转发（参考实现里的 forwarded 表）属于 resolver 的职责，本模块不产生。
JsonValue substitute_assets(const JsonValue& assets, const Canonical& values) {
  std::vector<std::pair<std::string, JsonValue>> out;
  for (const auto& entry : assets.members) {
    const JsonValue& declaration = entry.second;
    if (!declaration.is_object()) {
      out.emplace_back(entry.first, declaration);
      continue;
    }
    std::vector<std::pair<std::string, JsonValue>> members;
    for (const auto& item : declaration.members) {
      if (item.first == "params" && item.second.is_object()) {
        std::vector<std::pair<std::string, JsonValue>> mapped;
        for (const auto& bound : item.second.members) {
          const JsonValue& bound_value = bound.second;
          if (bound_value.is_string() && is_reference(bound_value.text)) {
            const std::string name = bound_value.text.substr(1);
            const auto resolved = values.find(name);
            if (resolved == values.end()) {
              fail(codes::k012, "asset \"" + entry.first + "\" 的参数 \"" + bound.first
                   + "\" 引用了未声明的参数: \"" + bound_value.text + "\"");
            }
            mapped.emplace_back(bound.first, resolved->second);
          } else {
            mapped.emplace_back(bound.first, bound_value);
          }
        }
        members.emplace_back(item.first, make_object(std::move(mapped)));
      } else {
        reject_reference(item.second, item.first);
        members.emplace_back(item.first, item.second);
      }
    }
    out.emplace_back(entry.first, make_object(std::move(members)));
  }
  return make_object(std::move(out));
}

// 按白名单位置替换，并去掉 params 成员：结果是**具体文档**，不含任何参引。
JsonValue substitute(const JsonValue& root, const Canonical& values,
                     const Declarations& declarations) {
  std::vector<std::pair<std::string, JsonValue>> members;
  for (const auto& entry : root.members) {
    if (entry.first == "params") continue;  // 参数声明本身不进具体文档
    const std::string& name = entry.first;
    const JsonValue& value = entry.second;
    if (name == "palette" && value.is_array()) {
      std::vector<JsonValue> items;
      items.reserve(value.items.size());
      for (const JsonValue& item : value.items) {
        if (item.is_string() && is_reference(item.text)) {
          items.push_back(require_reference(values, declarations, item.text, ParamType::kColor));
        } else {
          items.push_back(item);
        }
      }
      members.emplace_back(name, make_array(std::move(items)));
    } else if (name == "assets" && value.is_object()) {
      members.emplace_back(name, substitute_assets(value, values));
    } else if (name == "layers" && value.is_array()) {
      members.emplace_back(name, substitute_layers(value, values, declarations));
    } else {
      reject_reference(value, name);
      members.emplace_back(name, value);
    }
  }
  return make_object(std::move(members));
}

// ---------------------------------------------------------------- 六步流水线

template <typename Given, typename Convert>
Doc bind_and_substitute(std::size_t doc_bytes, const JsonValue& root, const Given& given,
                       const std::string& document_path, bool typed, Convert convert) {
  // 顶层对象性由 loader 先判；这里再判一次是因为替换只能作用在对象上（别的形状进来
  // 会被静默改写成对象，报出的码与参考实现无关）。
  if (!root.is_object()) fail(codes::k001, "顶层必须是 JSON 对象");

  // 1–2：声明语法 / 引参语法（阶段 P）。
  ParamPhase phase = run_param_phase(root);
  scan_param_references(root, doc_bytes);

  // 3：绑定存在 / 名字 / 类型。名字与存在性按 ASCII 升序判定，与参考实现同序。
  for (const auto& entry : given) {
    if (phase.declarations.find(entry.first) == phase.declarations.end()) {
      if (typed) fail(codes::k012, "绑定了未声明的参数");
      fail(codes::k012, "绑定了未声明的参数: \"" + entry.first + "\"");
    }
  }
  Canonical canonical;
  for (const auto& entry : phase.declarations) {
    const std::string& name = entry.first;
    const Decl& declaration = entry.second;
    const auto found = given.find(name);
    if (found != given.end()) {
      canonical.emplace(name, convert(name, declaration, found->second));
      continue;
    }
    if (declaration.fallback == nullptr) {
      if (typed) fail(codes::k012, "缺少必需参数");
      fail(codes::k012, "缺少必需参数: \"" + name + "\"");
    }
    canonical.emplace(name, *declaration.fallback);
  }
  validate_symbol_values(canonical, phase.declarations, root);

  // 4：声明数上限（参考实现排在 bindings 之后、替换之前）。参考实现还要求文档自己的
  // encoding 已声明为合法取值才查（PxlCompiler.java:477 的守卫）：否则 PXL003 才是终判，
  // 因此这里丢掉后延的声明数错误，把它留给第 6 步的九阶段校验。
  if (phase.counts_failed && encoding_permits_declaration_counts(root)) {
    throw PxlException{phase.counts_error};
  }

  // 5：替换。树由返回的 Doc 持有：Asset::params 是指向它的非拥有指针。
  const std::shared_ptr<const JsonValue> concrete =
      std::make_shared<const JsonValue>(substitute(root, canonical, phase.declarations));

  // 6：具体文档再走一次九阶段校验（§6.5 第 6 步）。
  Doc doc = validate_document(doc_bytes, *concrete, document_path);
  doc.tree = concrete;
  return doc;
}

JsonValue text_binding(const std::string& name, const Decl& declaration,
                       const std::string& given) {
  return literal(name, declaration.type, given);
}

JsonValue typed_binding(const std::string& name, const Decl& declaration,
                        const JsonValue& given) {
  check_kind(name, declaration.type, given);
  return given;
}

// §6.4：整数的身份是数学值，所以 -0 与 0 是同一条绑定；非数值原样返回。
std::string identity_text(const JsonValue& value) {
  if (!value.is_number()) return value.text;
  const std::string& text = value.text;
  const bool negative = !text.empty() && text[0] == 0x2d;
  const std::string digits = negative ? text.substr(1) : text;
  bool all_zero = !digits.empty();
  for (const char ch : digits) {
    if (ch != 0x30) {
      all_zero = false;
      break;
    }
  }
  return negative && all_zero ? std::string("0") : text;
}

}  // namespace

Doc bind_document(std::size_t doc_bytes, const JsonValue& root,
                  const std::map<std::string, std::string>& bindings,
                  const std::string& document_path) {
  return bind_and_substitute(doc_bytes, root, bindings, document_path, false, text_binding);
}

Doc bind_document_typed(std::size_t doc_bytes, const JsonValue& root,
                        const std::map<std::string, JsonValue>& bindings,
                        const std::string& document_path) {
  return bind_and_substitute(doc_bytes, root, bindings, document_path, true, typed_binding);
}

std::string canonical_bindings_key(const std::map<std::string, JsonValue>& canonical) {
  std::string out;
  for (const auto& entry : canonical) {
    if (!out.empty()) out.push_back(0x2c);
    out += entry.first;
    out.push_back(0x3d);
    out += identity_text(entry.second);
  }
  return out;
}

}  // namespace texel
