#pragma once

#include <cstddef>
#include <map>
#include <string>

#include "core/doc.h"
#include "core/json.h"

namespace texel {

// Extension §6「参数与绑定」的参数化编译路径（参考实现：Params + PxlCompiler 的参数段）。
//
// 六步顺序（Extension §11.1 的阶段表，首个失败即返回）：
//   1 声明语法（含"符号默认值必须已声明"）；
//   2 参引语法（'$' + 合法名字）与白名单位置；
//   3 bindings 的存在 / 名字 / 类型（缺失、未声明、类型不符都是 PXL012）；
//   4 规范默认值校验（default 按声明类型判定）；
//   5 按白名单位置替换参引，并去掉 params 成员；
//   6 对**具体文档**重新走 texel::validate_document：替换后的 slot 越界是 PXL005、
//     坐标越界是 PXL002，替换后不获得任何参数豁免（§6.5）。
//
// 第 1–2 步由 validate_document 负责（诊断文案在 validator.cpp 里只存在一份），本模块
// 只补它留给调用方的那三重委派：bindings、替换、替换后的重校验。
//
// 两条绑定入口与参考实现一一对应：
//   bind_document        ← Params.bind     （CLI 文本：--bind name=value，值按声明类型解析）
//   bind_document_typed  ← Params.bindTyped（子文档 params 里的 JSON 字面量，类型必须本来就对）
//
// 替换作用在**整棵解析树**上并返回持有该树的新 Doc：Doc 里的值域字段（例如
// ParamDecl.integer_default）装不下超出 int64 的规范整数字面量，树才是权威来源。

// Static parameter analysis; fallback pointers borrow from the original JSON tree.
struct RowCache;

struct ParamPhase {
  struct Decl {
    ParamDecl analyzed;
    const JsonValue* fallback;
  };
  std::map<std::string, Decl> declarations;
};

// 只做绑定形状校验（名字、必需、类型），不替换。会话在**节点缓存命中前**调用它：
// 规范化绑定会丢掉 JSON 类型（{"k":"1"} 与 {"k":1} 同键）与未声明名字（{"extra":0}），
// 只按规范化键命中就会让该报 PXL012 的绑定通过。这里复用阶段 P，只检查本次绑定。
void check_entry_bindings_text(const ParamPhase& phase,
                               const std::map<std::string, std::string>& bindings);
using BindingOrigins = std::map<std::string, std::string>;
void check_entry_bindings_typed(const ParamPhase& phase,
                                const std::map<std::string, JsonValue>& bindings,
                                const BindingOrigins* origins = nullptr,
                                const std::string* missing_location = nullptr);
// For an exact raw binding cache hit, only the forwarding origin can have changed.
void check_forwarded_origins(const ParamPhase& phase,
                             const std::map<std::string, JsonValue>& bindings,
                             const BindingOrigins& origins);

// bindings：参数名 → 值文本。值文本按声明类型解析（不做隐式转换，§6.3）。
Doc bind_document(std::size_t doc_bytes, const JsonValue& root,
                  const std::map<std::string, std::string>& bindings,
                  const std::string& document_path, const ParamPhase* phase = nullptr);

// bindings：参数名 → 已定型的 JSON 值。类型必须与声明一致（不转换），值为 asset/sprite
// 时还必须已声明。
Doc bind_document_typed(std::size_t doc_bytes, const JsonValue& root,
                        const std::map<std::string, JsonValue>& bindings,
                        const std::string& document_path, const ParamPhase* phase = nullptr,
                        RowCache* row_cache = nullptr,
                        const std::string* missing_location = nullptr);

// 规范 bindings 的身份文本（§9.2 渲染节点身份）：名字 ASCII 升序、整数取数学值（-0 即 0）。
std::string canonical_bindings_key(const std::map<std::string, JsonValue>& canonical);

}  // namespace texel
