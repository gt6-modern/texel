#include "core/bind.h"

#include <cstddef>
#include <map>
#include <set>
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

bool contains(const std::vector<std::string>& names, const std::string& value) {
  for (const std::string& name : names) {
    if (name == value) return true;
  }
  return false;
}

// 与 validator.cpp 的 declared_names 同理：member() 是线性扫描，逐条绑定都扫一遍全部
// 声明是 N×M 次比较。收成集合再查。
std::set<std::string> declared_names(const JsonValue* group) {
  std::set<std::string> out;
  if (group != nullptr && group->is_object()) {
    for (const auto& entry : group->members) out.insert(entry.first);
  }
  return out;
}

// ---------------------------------------------------------------- 声明的模型

using Decl = ParamPhase::Decl;
using Declarations = std::map<std::string, Decl>;
using Canonical = std::map<std::string, JsonValue>;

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
// 复用默认值那套判据，措辞逐字保留。
void check_kind(const std::string& name, ParamType type, const JsonValue& value) {
  if (type == ParamType::kColor) {
    if (!value.is_string() || !is_eight_upper_hex(value.text)) {
      fail(codes::k012, "参数 \"" + name + "\" 的默认值必须是八位大写十六进制");
    }
    return;
  }
  if (type == ParamType::kInteger) {
    if (!value.is_number()) fail(codes::k012, "参数 \"" + name + "\" 的默认值必须是整数");
    if (!is_canonical_integer(value.text)) {
      fail(codes::k012, "参数 \"" + name + "\" 的整数形式非法: " + value.text);
    }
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
  const std::set<std::string> assets = declared_names(root.member("assets"));
  const std::set<std::string> sprites = declared_names(root.member("sprites"));
  for (const auto& entry : bound) {
    const auto declaration = declarations.find(entry.first);
    if (declaration == declarations.end()) continue;
    if (!entry.second.is_string()) continue;
    const std::string& value = entry.second.text;
    if (declaration->second.analyzed.type == ParamType::kAsset && assets.count(value) == 0) {
      fail(codes::k012, "参数 \"" + entry.first + "\" 的绑定引用了未声明的 asset: " + value);
    }
    if (declaration->second.analyzed.type == ParamType::kSprite && sprites.count(value) == 0) {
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

// 把一份字面量挂到具体文档的位置上：复制 JsonValue 时**共享**词法块，不深拷贝。
// 共享块不计入文档 UTF-8 字节上限，内存分配失败仍由宿主处理。
JsonValue shared_literal(const JsonValue& value) {
  JsonValue out;
  out.kind = value.kind;
  out.truth = value.truth;
  out.items = value.items;
  out.members = value.members;
  out.text.share(value.text);
  return out;
}

// 取一条绑定并按**位置需要的类型**判定：缺失、声明类型不符、JSON 形状不符都是 PXL012。
// 声明类型也是判据——sprite 与 asset 都是字符串，只看 JSON 形状分不开。
const JsonValue& require_reference(const Canonical& values, const Declarations& declarations,
                                   const std::string& reference, ParamType type) {
  const std::string name = reference.substr(1);
  const auto bound = values.find(name);
  if (bound == values.end()) fail(codes::k012, "引用了未声明的参数: \"" + name + "\"");
  const auto declared = declarations.find(name);
  if (declared != declarations.end() && declared->second.analyzed.type != type) {
    fail(codes::k012, "参数 \"" + name + "\" 声明为 " + type_name(declared->second.analyzed.type)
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
      members.emplace_back(name, shared_literal(require_reference(values, declarations, value.text,
                                                                 ParamType::kInteger)));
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
      kind_value != nullptr && kind_value->is_string() ? kind_value->text.get() : std::string();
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
      members.emplace_back(name, shared_literal(require_reference(values, declarations, value.text,
                                                                 ParamType::kBoolean)));
    } else if (is_stamp && (name == "asset" || name == "sprite") && deferred) {
      const std::string bound_name = value.text.substr(1);
      const auto bound = values.find(bound_name);
      if (bound == values.end() || !bound->second.is_string()) {
        fail(codes::k012, "stamp 的 \"" + name + "\" 绑定的参数类型不符: " + value.text);
      }
      const ParamType wanted = name == "asset" ? ParamType::kAsset : ParamType::kSprite;
      const auto declared = declarations.find(bound_name);
      if (declared != declarations.end() && declared->second.analyzed.type != wanted) {
        fail(codes::k012, "参数 \"" + bound_name + "\" 声明为 "
             + type_name(declared->second.analyzed.type) + "，不能出现在需要 " + name + " 的位置");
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

// §6.4：规范整数中只有 -0 需要改写；形状与类型仍由绑定校验负责。
const std::string& canonical_text(const JsonValue& value) {
  static const std::string kZero = "0";
  return value.is_number() && value.text == "-0" ? kZero : value.text.get();
}

// ---------------------------------------------------------------- 六步流水线

// §6.3：缺必需参数。子文档的 asset 声明位置由会话传进来（形如 "assets.<name>.params."）；
// 没有位置上下文时（入口绑定 / 直接调用 bind_document*）沿用带引号的名字形式。
[[noreturn]] void fail_missing_required(const std::string& name,
                                        const std::string* missing_location) {
  if (missing_location != nullptr) {
    fail(codes::k012, "缺少必需参数: " + *missing_location + name);
  }
  fail(codes::k012, "缺少必需参数: \"" + name + "\"");
}

template <typename Given, typename Convert>
Doc bind_and_substitute(std::size_t doc_bytes, const JsonValue& root, const Given& given,
                       const std::string& document_path, bool typed, Convert convert,
                       const ParamPhase* cached_phase, RowCache* row_cache = nullptr,
                       const std::string* missing_location = nullptr) {
  // 顶层对象性由 loader 先判；这里再判一次是因为替换只能作用在对象上（别的形状进来
  // 会被静默改写成对象，报出的码与参考实现无关）。
  if (!root.is_object()) fail(codes::k001, "顶层必须是 JSON 对象");

  // 1–2：声明语法 / 引参语法（阶段 P）。
  const ParamPhase local_phase = cached_phase == nullptr ? validate_param_phase(root) : ParamPhase{};
  const ParamPhase& phase = cached_phase == nullptr ? local_phase : *cached_phase;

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
    if (declaration.fallback != nullptr) {
      canonical.emplace(name, *declaration.fallback);
      continue;
    }
    // 只有形状完整的声明才按"必需参数"在阶段 P 报 PXL012；名字或成员集合非法的条目
    // 留给阶段 4 的 PXL001（默认值/符号/参引检查仍已在阶段 P 跑过）。
    if (declaration.analyzed.required) {
      fail_missing_required(name, missing_location);
    }
  }
  for (auto& entry : canonical) {
    JsonValue& value = entry.second;
    const std::string& text = canonical_text(value);
    if (&text != &value.text.get()) value.text = text;
  }
  validate_symbol_values(canonical, phase.declarations, root);

  // 4：替换。声明数上限（§10.1）不在这里判——它属于阶段 6 的文档级数值域，
  // 必须在阶段 3/4/5 之后；交给第 6 步的 validate_document（带上替换前的树）。
  //树由返回的 Doc 持有：Asset::params 是指向它的非拥有指针。
  const std::shared_ptr<const JsonValue> concrete =
      std::make_shared<const JsonValue>(substitute(root, canonical, phase.declarations));

  // 6：具体文档再走一次九阶段校验（§6.5 第 6 步）。
  ValidateOptions options;
  options.declaration_source = &root;
  options.row_cache = row_cache;
  Doc doc = validate_document(doc_bytes, *concrete, document_path, options);
  doc.tree = concrete;
  return doc;
}

JsonValue text_binding(const std::string& name, const Decl& declaration,
                       const std::string& given) {
  return literal(name, declaration.analyzed.type, given);
}

JsonValue typed_binding(const std::string& name, const Decl& declaration,
                        const JsonValue& given) {
  check_kind(name, declaration.analyzed.type, given);
  return given;
}

}  // namespace

// 只做绑定形状校验（名字、必需、类型），**不替换**。节点缓存命中前必须跑它：
// 规范化绑定会丢掉 JSON 类型（{"k":"1"} 与 {"k":1} 同键），也会丢掉未声明的名字
// （{"extra":0}），只按规范化键命中缓存就会把该报 PXL012 的绑定放过去。
template <typename Given, typename Convert>
void check_bindings_impl(const ParamPhase& phase, const Given& given, bool typed, Convert convert,
                         const std::string* missing_location) {
  for (const auto& entry : given) {
    if (phase.declarations.find(entry.first) == phase.declarations.end()) {
      if (typed) fail(codes::k012, "绑定了未声明的参数");
      fail(codes::k012, "绑定了未声明的参数: \"" + entry.first + "\"");
    }
  }
  for (const auto& entry : phase.declarations) {
    const auto found = given.find(entry.first);
    if (found != given.end()) {
      (void)convert(entry.first, entry.second, found->second);
      continue;
    }
    if (entry.second.fallback == nullptr && entry.second.analyzed.required) {
      fail_missing_required(entry.first, missing_location);
    }
  }
}

void check_entry_bindings_text(const ParamPhase& phase,
                               const std::map<std::string, std::string>& bindings) {
  check_bindings_impl(phase, bindings, false,
                      [](const std::string& name, const Decl& declaration, const std::string& text) {
                        return text_binding(name, declaration, text);
                      },
                      nullptr);
}

static void check_forwarded_origin(const std::string& name, const Decl& declaration,
                                   const BindingOrigins* origins) {
  if (origins == nullptr) return;
  const auto origin = origins->find(name);
  if (origin != origins->end() && origin->second != type_name(declaration.analyzed.type)) {
    fail(codes::k012, "参数 \"" + name + "\" 的来源类型 " + origin->second
         + " 与声明的 " + type_name(declaration.analyzed.type) + " 不符");
  }
}

void check_entry_bindings_typed(const ParamPhase& phase,
                                const std::map<std::string, JsonValue>& bindings,
                                const BindingOrigins* origins,
                                const std::string* missing_location) {
  check_bindings_impl(phase, bindings, true,
                      [origins](const std::string& name, const Decl& declaration,
                                const JsonValue& value) {
                        check_kind(name, declaration.analyzed.type, value);
                        check_forwarded_origin(name, declaration, origins);
                      },
                      missing_location);
}

void check_forwarded_origins(const ParamPhase& phase,
                             const std::map<std::string, JsonValue>& bindings,
                             const BindingOrigins& origins) {
  for (const auto& origin : origins) {
    if (bindings.count(origin.first) != 0) {
      check_forwarded_origin(origin.first, phase.declarations.at(origin.first), &origins);
    }
  }
}

Doc bind_document(std::size_t doc_bytes, const JsonValue& root,
                  const std::map<std::string, std::string>& bindings,
                  const std::string& document_path, const ParamPhase* phase) {
  return bind_and_substitute(doc_bytes, root, bindings, document_path, false, text_binding, phase);
}

Doc bind_document_typed(std::size_t doc_bytes, const JsonValue& root,
                        const std::map<std::string, JsonValue>& bindings,
                        const std::string& document_path, const ParamPhase* phase,
                        RowCache* row_cache, const std::string* missing_location) {
  return bind_and_substitute(doc_bytes, root, bindings, document_path, true, typed_binding,
                             phase, row_cache, missing_location);
}

std::string canonical_bindings_key(const std::map<std::string, JsonValue>& canonical) {
  std::string out;
  for (const auto& entry : canonical) {
    if (!out.empty()) out.push_back(0x2c);
    out += entry.first;
    out.push_back(0x3d);
    out += canonical_text(entry.second);
  }
  return out;
}

}  // namespace texel
