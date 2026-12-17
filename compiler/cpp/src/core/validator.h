#pragma once

#include <cstddef>
#include <string>
#include <set>
#include <tuple>

#include "core/bind.h"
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
// declaration_source：替换**之前**的原始树。声明数上限（Extension §10.1）属阶段 6，
// 而替换后的具体文档已无 params 成员——不传它上限就永远数出 0。
// Per original source tree. Binding never changes grid/sprite row contents or ordering.
struct RowCache {
  std::map<const JsonValue*, std::shared_ptr<const Rows>> rows;
  std::set<std::pair<std::shared_ptr<const Rows>, int>> grid_tokens_checked;
  std::set<std::pair<std::shared_ptr<const Rows>, int>> grid_counts_checked;
  std::set<std::tuple<std::shared_ptr<const Rows>, int, std::int64_t>> grid_slots_checked;
  std::set<int> sprite_tokens_checked;
  std::set<int> sprite_counts_checked;
  std::set<std::pair<int, std::int64_t>> sprite_slots_checked;
};

struct ValidateOptions {
  const JsonValue* declaration_source = nullptr;
  RowCache* row_cache = nullptr;
};

// 只跑阶段 P（参数声明语法、参引语法、符号默认值）。bindings 侧需要它来"先判参数、再见
// 结构"：用整份 validate_document 跑一个骨架，骨架上的结构检查会抢在参数错误之前。
ParamPhase validate_param_phase(const JsonValue& root);

Doc validate_document(std::size_t doc_bytes, const JsonValue& root,
                      const std::string& document_path,
                      const ValidateOptions& options = ValidateOptions());

}  // namespace texel
