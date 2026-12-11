#include "core/graph.h"

#include <algorithm>
#include <utility>

#include "raster/raster.h"

namespace texel {
namespace {

void append_step(std::string* out, const std::string& step) {
  if (!out->empty()) *out += " -> ";
  *out += step;
}

// f32 文档里的整数坐标都是 int：差值的绝对值也用 64 位算，避免 INT_MIN 取反 UB。
std::int64_t abs_diff(int left, int right) {
  const std::int64_t a = left;
  const std::int64_t b = right;
  return a > b ? a - b : b - a;
}

}  // namespace

Budget::Budget(std::string label, std::int64_t limit)
    : label_(std::move(label)), limit_(limit) {}

void Budget::add(std::int64_t amount, const std::string& where, const std::string& chain) {
  value_ += amount;
  if (failing_path_.empty() && value_ > limit_) {
    failing_path_ = where;
    failing_chain_ = chain;
  }
}

std::string Budget::describe() const {
  return label_ + " " + std::to_string(value_) + " 超过上限 " + std::to_string(limit_)
      + "（越过上限的源文件: " + failing_path_ + "；引用链: " + failing_chain_ + "）";
}

std::int64_t clip_area(int width, int height, int x, int y, int w, int h) {
  const std::int64_t x0 = x > 0 ? x : 0;
  const std::int64_t y0 = y > 0 ? y : 0;
  const std::int64_t x1 = std::min<std::int64_t>(width, static_cast<std::int64_t>(x) + w);
  const std::int64_t y1 = std::min<std::int64_t>(height, static_cast<std::int64_t>(y) + h);
  if (x1 <= x0 || y1 <= y0) return 0;
  return (x1 - x0) * (y1 - y0);
}

std::int64_t internal_raster_work(const Doc& doc) {
  const std::size_t token = static_cast<std::size_t>(token_width(doc.encoding));
  std::int64_t total = 0;
  for (const Layer& layer : doc.layers) {
    for (const Op& op : layer.ops) {
      if (op.kind == "fill") {
        total += static_cast<std::int64_t>(doc.width) * doc.height;
      } else if (op.kind == "rect" || op.kind == "erase") {
        // erase 也是矩形（v0 §5）：按裁剪后面积计，按整幅画布计会把零面积 erase 算成 w*h。
        total += clip_area(doc.width, doc.height, op.x, op.y, op.w, op.h);
      } else if (op.kind == "pixel") {
        const bool inside = op.x >= 0 && op.x < doc.width && op.y >= 0 && op.y < doc.height;
        total += inside ? 1 : 0;
      } else if (op.kind == "line") {
        total += abs_diff(op.x0, op.x1) > abs_diff(op.y0, op.y1) ? abs_diff(op.x0, op.x1)
                                                                 : abs_diff(op.y0, op.y1);
        total += 1;
      } else if (op.kind == "grid") {
        const int columns = op.rows.empty()
            ? 0
            : static_cast<int>(op.rows[0].size() / token);
        total += clip_area(doc.width, doc.height, op.x, op.y, columns,
                           static_cast<int>(op.rows.size()));
      } else if (op.kind == "mirror") {
        // §5.0.2：mirror 按**目标侧**面积计，尺寸来自 from 矩形（mirror 的 w/h 从不赋值）。
        total += clip_area(doc.width, doc.height, op.x, op.y, op.from_w, op.from_h);
      } else if (op.kind == "stamp" && op.asset.empty()) {
        // asset stamp 的写入面积由会话按实际面积另计，这里只算 sprite stamp。
        const std::map<std::string, std::vector<std::string>>* sprite_table =
            doc.sprites != nullptr ? doc.sprites.get() : nullptr;
        const bool found_sprite = sprite_table != nullptr
            && sprite_table->find(op.sprite) != sprite_table->end()
            && !sprite_table->at(op.sprite).empty();
        const std::vector<std::string>* sprite_rows = found_sprite ? &sprite_table->at(op.sprite) : nullptr;
        int columns = 0;
        int rows = 0;
        if (!op.sprite.empty() && found_sprite) {
          columns = static_cast<int>(sprite_rows->at(0).size() / token);
          rows = static_cast<int>(sprite_rows->size());
        }
        total += clip_area(doc.width, doc.height, op.x, op.y, columns, rows);
      }
    }
  }
  return total;
}

std::string chain_of(const std::vector<std::string>& stack, const std::string& failing) {
  std::string out;
  for (const std::string& step : stack) append_step(&out, step);
  const bool stacked = !stack.empty() && stack.back() == failing;
  if (!stacked) append_step(&out, failing);
  return out;
}

}  // namespace texel
