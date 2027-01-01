#pragma once

#include <map>
#include <string>
#include <vector>

#include "core/manifest.h"
#include "core/resolver.h"
#include "raster/raster.h"

namespace texel {

// 编译产物（参考实现 PxlCompiler.Compiled）：位图 + 依赖清单（§9.4）。
struct Compiled {
  int width = 0;
  int height = 0;
  Raster raster;
  std::vector<Dependency> dependencies;
};

// Extension §9/§10 的三相位编译：
//   A 只解析与记账（宽高、每个 stamp 的裁剪面积），一个像素都不写；
//   B 依赖图固定之后，按 §11.2 R4 的表内顺序统一判预算；
//   C 预算通过才光栅化。
//
// 预算若只在末尾判，超预算的图会先被完整渲染（出现「先 OOM 再报 PXL011」）；预算若插在
// 解析中途判，「依赖缺失」就会被误报成「预算超限」（§11.2：R2 先于 R4）。
//
// bindings 只影响**入口**文档；子文档的参数由 asset 声明里的 params 映射给出（§5.2/§6.3）。
// 失败一律抛 PxlException，detail 已含「（引用链: …）」（§9.3）；宿主 I/O 失败是 IoException。
// 第三种情况是**宿主资源不足**：会话内的分配失败会以 std::bad_alloc 穿出，不当成格式错误
// 也不转成 PxlException——C ABI 与 CLI 把它报成宿主错误（CLI001 / TEXEL_ERR_HOST），
// 与「文档不合法」区分开，否则调用方会把内存不足当成输入问题去改文档。
Compiled session_compile(const std::string& entry_logical_path, const AssetResolver& resolver,
                         const std::map<std::string, std::string>& bindings);

// 强类型入口绑定（C ABI 用）：值与声明类型的匹配按 JSON 类型判定，字符串 "1" 与数字 1
// 是两种不同的绑定。CLI 的 --bind name=value 走上面那个文本入口。
Compiled session_compile_typed(const std::string& entry_logical_path,
                               const AssetResolver& resolver,
                               const std::map<std::string, JsonValue>& bindings);

}  // namespace texel
