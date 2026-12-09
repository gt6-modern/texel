#pragma once

#include <cstddef>
#include <string>

#include "core/doc.h"
#include "core/json.h"

namespace texel {

// Extension §11.2 的阶段表：阶段 P（参数声明 / 参引语法 / 白名单位置）、core 阶段 3..9、
// 再到 current 阶段 R1（asset 逻辑路径）。首个失败即返回，顺序即优先级。
//
// document_path 是本文档自己的逻辑路径（入口文档为空串）：逃逸判定相对它所在的逻辑目录。
// 树不归本函数所有：parse_document 会把树挂到 Doc::tree 上，直接调用本函数的调用方
// 必须自己保证树的生存期（Asset::params 指向它）。
//
// 只有一层委派留给调用方：bindings 与替换。白名单位置上的参引不需要 bindings 也能
// 通过校验，但在模型里落为占位值——数值 0、颜色 00000000（透明）、Op::sprite / Op::asset
// 保留原样的 "$name"。插值后的具体文档必须再走一次本函数，才能按目标字段的原码判定
// （§6.5 的四条判定：替换后 slot 越界是 PXL005、坐标越界是 PXL002）。
// 声明数上限（Extension §10.1）属阶段 6 的文档级数值域，必须在阶段 3/4/5 之后判。
// 两条与它相关的开关：
//   declaration_source —— 替换**之前**的原始树；替换后的具体文档已无 params 成员，不传就永远数出 0。
//   skip_declaration_counts —— 阶段 P 的探针骨架会带上真实 params，但它不是"整份文档"的
//     校验，不能在那里判上限，否则上限又会抢到阶段 3 之前。
struct ValidateOptions {
  const JsonValue* declaration_source = nullptr;
  bool skip_declaration_counts = false;
};

Doc validate_document(std::size_t doc_bytes, const JsonValue& root,
                      const std::string& document_path,
                      const ValidateOptions& options = ValidateOptions());

}  // namespace texel
