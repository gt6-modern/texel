#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "core/doc.h"
#include "core/error.h"

namespace texel {

// Extension §10.2 的编译会话预算：**只累计，不判定**。判定统一放在相位 B（§11.2 R4），
// 因为「依赖缺失」必须先于「预算超限」报出。记账时顺手记住第一个把计数推过上限的源文件
// 与那一刻的引用链，PXL011 的消息因此能带上 §9.3 要求的失败文件与完整链。
class Budget {
 public:
  Budget(std::string label, std::int64_t limit);

  void add(std::int64_t amount, const std::string& where, const std::vector<std::string>& stack);

  bool exceeded() const { return value_ > limit_; }

  // 与参考实现逐字相同：'<标签> <值> 超过上限 <上限>（越过上限的源文件: X；引用链: Y）'。
  std::string describe() const;

 private:
  std::string label_;
  std::int64_t limit_;
  std::int64_t value_ = 0;
  std::string failing_path_;
  std::string failing_chain_;
};

// §5.0.2 的裁剪口径。坐标与宽高都是 int：乘积必须用 64 位算，负宽高按空矩形处理。
std::int64_t clip_area(int width, int height, int x, int y, int w, int h);

// 一份文档**内部** op 的光栅工作量。asset stamp 的写入面积不在其中：那一项由会话按
// **实际裁剪面积**另计（§10.3 规定同一依赖被多次 stamp 时每次都计）。
std::int64_t internal_raster_work(const Doc& doc);

// 携带 §9.3 引用链的失败：error.detail 不含链，链在**首次包装处**定型。
// 会话内部一路抛本类型；公开边界（session_compile）再折成 PxlException，调用方不必分辨
// 两种异常，诊断行仍与 Java 的 PxlFormatException#getMessage 同形。
struct ChainedError {
  PxlError error;
  std::string chain;
};

// 链文本：'根入口 -> … -> 失败文件'。失败者已经在栈顶时不再重复追加，否则会印出
// 'entry.pxl -> entry.pxl' 这种自相矛盾的链（与参考实现同判据）。
std::string chain_of(const std::vector<std::string>& stack, const std::string& failing);

}  // namespace texel
