#pragma once

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "core/doc.h"
#include "core/json.h"

namespace texel {
namespace syntax {

// 十进制的唯一格式化入口：std::to_chars 不受 locale 影响（规范 §9 禁止 locale 依赖）。
inline std::string number_text(std::int64_t value) {
  char buffer[24];
  const std::to_chars_result end = std::to_chars(buffer, buffer + sizeof(buffer), value);
  return std::string(buffer, end.ptr);
}

// 校验期的 op：字段直接复用 Doc::Op（渲染期要的同一份），只多一个指向原始 JSON 的指针。
// 校验结束切片成 Op，不再把 15 个字段抄第二遍（抄两遍就一定会漏抄一处）。
struct RawOp : Op {
  RawOp(std::string kind_text, const JsonValue* json) : value(json) {
    kind = std::move(kind_text);
  }

  const JsonValue* value;
};

struct RawLayer {
  std::string name;
  std::string blend;
  std::vector<RawOp> ops;
};

// 一条 asset 声明。path 在声明期只查语法，阶段 R1 才原地替换成规范化结果。
struct RawAsset {
  std::string name;
  std::string kind;
  std::string path;
  const JsonValue* params = nullptr;
};

// 一条 params 声明：Extension §6.1 的成员集合只有 {type, default?}，"必需"即"没有 default"。
struct RawParam {
  std::string name;
  ParamDecl decl;
};

// 校验期的文档骨架：阶段之间传递"已检查过的原始值"（与 Java Validator.Skeleton 同构）。
struct Skeleton {
  std::size_t doc_bytes = 0;
  std::string encoding;
  std::string width_lexeme;
  std::string height_lexeme;
  int width = 0;
  int height = 0;
  std::vector<std::string> palette;
  std::vector<std::string> sprite_names;
  std::map<std::string, std::shared_ptr<const Rows>> sprite_rows;
  std::vector<RawLayer> layers;
  std::vector<RawAsset> assets;
  std::vector<RawParam> params;
};

}  // namespace syntax
}  // namespace texel
