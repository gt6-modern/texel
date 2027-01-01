#pragma once

#include <string>
#include <utility>

#include "core/doc.h"
#include "raster/raster.h"

namespace texel {

// 已校验文档的渲染句柄（对应 Java 的 Renderer）。可重复渲染：每次都从全透明累加器
// 重新开始，因此两次调用逐字节相同（Core §9 的渲染器确定性要求）。
class Renderer {
 public:
  // 按值持有文档：句柄的生命周期不得短于它引用的 Doc。
  explicit Renderer(Doc doc) : doc_(std::move(doc)) {}

  int width() const { return doc_.width; }
  int height() const { return doc_.height; }

  // 只给 conformance harness 核对 CASES.tsv 的 encoding 列用；不进公开渲染 API。
  const std::string& encoding() const { return doc_.encoding; }

  // 调色板长度即 slot 数（同上）。
  int palette_size() const { return static_cast<int>(doc_.palette.size()); }

  Raster render() const;

 private:
  Doc doc_;
};

}  // namespace texel