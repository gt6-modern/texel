#include "raster/raster.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "core/codes.h"
#include "core/doc.h"
#include "core/error.h"

namespace texel {

namespace {

constexpr int kChannels = 4;

// Core §4.2 的 61 字符表：slot k 的 token 是第 k 个字符（1 起始）。'.' 归透明，'z' 保留未用。
constexpr char kCharTokens[] =
    "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxy";

constexpr std::uint8_t kTransparent[kChannels] = {0, 0, 0, 0};

// Core §6.2：唯一的取整规则，整数除法向零取整；要求 0 <= value <= 65025。
int div255(int value) { return (value + 127) / 255; }

// slot 0 是透明 texel，不是调色板下标：palette 里存的是 slot 1..n 的四字节（Core §3.2）。
const std::uint8_t* pixel_of(const Doc& doc, int slot) {
  if (slot <= 0) {
    return kTransparent;
  }
  if (static_cast<std::size_t>(slot) > doc.palette.size()) {
    // 校验器不变量：slot <= palette 长度（Core §11.1 阶段 9）。越界不是可渲染状态，
    // 与其下标越界读内存，不如按同一个码报出来。
    fail(codes::k005, "渲染时 slot " + std::to_string(slot) + " 超过 palette 长度 "
         + std::to_string(doc.palette.size()));
  }
  return doc.palette[static_cast<std::size_t>(slot) - 1].data();
}

std::size_t offset_of(int width, long x, long y) {
  return (static_cast<std::size_t>(y) * static_cast<std::size_t>(width)
          + static_cast<std::size_t>(x))
         * static_cast<std::size_t>(kChannels);
}

void write_pixel(std::uint8_t* buffer, int width, int height, long x, long y,
                 const std::uint8_t* pixel) {
  if (x < 0 || x >= static_cast<long>(width) || y < 0 || y >= static_cast<long>(height)) {
    return;
  }
  std::memcpy(buffer + offset_of(width, x, y), pixel, kChannels);
}

// 右开、下开的矩形填充，越界裁剪（Core §5.0）。交集用 long 求：x + w 在合法输入下
// 也只到 131072，但渲染器不靠"输入已校验"这个前提来保证算术安全。
void fill_rect(std::uint8_t* buffer, int width, int height, long x, long y, long w, long h,
               const std::uint8_t* pixel) {
  if (w <= 0 || h <= 0) {
    return;
  }
  const long left = std::max(0L, x);
  const long top = std::max(0L, y);
  const long right = std::min(static_cast<long>(width), x + w);
  const long bottom = std::min(static_cast<long>(height), y + h);
  if (left >= right || top >= bottom) {
    return;
  }
  for (long row = top; row < bottom; ++row) {
    std::uint8_t* cursor = buffer + offset_of(width, left, row);
    for (long column = left; column < right; ++column) {
      std::memcpy(cursor, pixel, kChannels);
      cursor += kChannels;
    }
  }
}

// Core §5.4 逐字符固定的 Bresenham：含两端点，两个"若"各自独立判断。
// 刻意不做端点交换归一（同一对端点反向画会给出不同像素集），也不预做解析裁剪
// （Liang-Barsky 之类的裁剪结果是另一个像素集）——越界点逐点丢弃。
void draw_line(std::uint8_t* buffer, int width, int height, const Doc& doc, const Op& op) {
  const int dx = std::abs(op.x1 - op.x0);
  const int sx = (op.x0 < op.x1) ? 1 : -1;
  const int dy = -std::abs(op.y1 - op.y0);
  const int sy = (op.y0 < op.y1) ? 1 : -1;
  int err = dx + dy;
  int x = op.x0;
  int y = op.y0;
  const std::uint8_t* pixel = pixel_of(doc, op.slot);
  while (true) {
    write_pixel(buffer, width, height, x, y, pixel);
    if (x == op.x1 && y == op.y1) {
      return;
    }
    const int e2 = 2 * err;
    if (e2 >= dy) {
      err += dy;
      x += sx;
    }
    if (e2 <= dx) {
      err += dx;
      y += sy;
    }
  }
}

// Core §5.5：第 j 行第 i 段 token 写到 (x+i, y+j)。列数由行字符数 / token 宽度得出，
// 不重排、不缩放；越界逐点裁剪。行的合法字符集是纯 ASCII（Core §4.2 / §4.3），
// 所以按字节数切分与按码点数切分同值——这里用不着 UTF-8 码点遍历。
void draw_grid(std::uint8_t* buffer, int width, int height, const Doc& doc, const Op& op) {
  const int width_per_token = token_width(doc.encoding);
  // 先由 op.x/op.y、行列数和画布求可见区间再遍历：旧实现对每一行从 0 扫到 columns-1，
  // 只在循环体里丢掉画布外的列。65536 列、1 像素宽的合法 grid 会空转约 85.9 亿次。
  // 边界一律用 long 计算，避免 op.x + column_index 在 int 上回绕。
  const long row_count = static_cast<long>(op.rows->size());
  const long y_begin = std::max(0L, -static_cast<long>(op.y));
  const long y_end = std::min(row_count, static_cast<long>(height) - static_cast<long>(op.y));
  if (y_begin >= y_end) {
    return;
  }
  for (long row_index = y_begin; row_index < y_end; ++row_index) {
    const long y = static_cast<long>(op.y) + row_index;
    const std::string& row = (*op.rows)[static_cast<std::size_t>(row_index)];
    const std::size_t columns = row.size() / static_cast<std::size_t>(width_per_token);
    const long column_begin = std::max(0L, -static_cast<long>(op.x));
    const long column_end = std::min(static_cast<long>(columns),
                                    static_cast<long>(width) - static_cast<long>(op.x));
    if (column_begin >= column_end) {
      continue;
    }
    for (long column_index = column_begin; column_index < column_end; ++column_index) {
      const long x = static_cast<long>(op.x) + column_index;
      const std::uint8_t* pixel =
          pixel_of(doc, decode_slot(row,
                                    static_cast<std::size_t>(column_index)
                                        * static_cast<std::size_t>(width_per_token),
                                    width_per_token));
      std::memcpy(buffer + offset_of(width, x, y), pixel, kChannels);
    }
  }
}

// Core §5.8：先 X 后 Y 翻转，逐点越界裁剪。sprite 的 slot 取自同一份 palette，
// 与 encoding 共用同一 token 宽度。
// 只解码可见 token：整张 sprite 可以到 65536×65536，而裁剪后可见的常常只有几个像素。
// 旧实现每次 stamp 都把整张 sprite 解成 slot 表并缓存，被同一文档大量引用时按素材尺寸
// 乘以引用次数计成本；现在按可见像素逐个 decode，成本与可见面积成正比。
void draw_sprite_stamp(std::uint8_t* buffer, int width, int height, const Doc& doc, const Op& op) {
  // validator 在解析期已经把被引用的 sprite 行挂到 op.sprite_data（doc.h:66）；有它就完全
  // 跳过 map 查找——否则每一条 stamp 都要按可能很长的名称在 doc.sprites 里做 O(log n) 比较。
  const std::vector<std::string>* sprite_rows_ptr = op.sprite_data.get();
  if (sprite_rows_ptr == nullptr) {
    if (doc.sprites == nullptr || doc.sprites->find(op.sprite) == doc.sprites->end()) {
      // 校验器不变量：被 stamp 引用的 sprite 必然存在（Core §5.8）。
      // 相邻字面量拼接："a""b" 是 "ab"，运算符根本不参与。要把名字拼进去，左操作数必须
      // 是 std::string，否则诊断永远是同一句固定文本，看不出是哪个 sprite 出的问题。
      fail(codes::k005, std::string("渲染时 stamp 引用了未声明的 sprite \"") + op.sprite + "\"");
    }
    sprite_rows_ptr = doc.sprites->at(op.sprite).get();
  }
  const std::vector<std::string>& sprite_rows = *sprite_rows_ptr;
  if (sprite_rows.empty()) {
    return;
  }
  const int width_per_token = token_width(doc.encoding);
  const std::size_t rows = sprite_rows.size();
  const std::size_t columns = sprite_rows[0].size() / static_cast<std::size_t>(width_per_token);
  if (columns == 0) {
    return;
  }
  // 与 asset stamp 同理：先把目标矩形和画布求交。不裁剪时，一条完全落在画布外的 sprite
  // stamp 仍要按 sprite 尺寸逐像素判断，成本按素材而不是可见像素计。
  const long x_begin = std::max(0L, static_cast<long>(op.x));
  const long y_begin = std::max(0L, static_cast<long>(op.y));
  const long x_end = std::min(static_cast<long>(width), static_cast<long>(op.x) + static_cast<long>(columns));
  const long y_end = std::min(static_cast<long>(height), static_cast<long>(op.y) + static_cast<long>(rows));
  // 交集为空就没有任何可见像素：直接返回，不进入行循环。注释说的"先求交"必须真的
  // 体现在行为上——完全越界的 stamp 不该按 sprite 尺寸逐行遍历。
  if (x_begin >= x_end || y_begin >= y_end) return;
  for (long y = y_begin; y < y_end; ++y) {
    const long destination_row = y - static_cast<long>(op.y);
    const std::size_t row_index = static_cast<std::size_t>(
        op.flip_y ? (static_cast<long>(rows) - 1 - destination_row) : destination_row);
    const std::string& row = sprite_rows[row_index];
    for (long x = x_begin; x < x_end; ++x) {
      const long destination_column = x - static_cast<long>(op.x);
      const std::size_t column_index = static_cast<std::size_t>(
          op.flip_x ? (static_cast<long>(columns) - 1 - destination_column) : destination_column);
      const std::uint8_t* pixel = pixel_of(
          doc, decode_slot(row, column_index * static_cast<std::size_t>(width_per_token),
                           width_per_token));
      std::memcpy(buffer + offset_of(width, x, y), pixel, kChannels);
    }
  }
}

// Core §5.3 / §8.4：把被引用文档的最终位图整图贴上。翻转与裁剪语义与 sprite stamp
// 逐像素一致，唯一区别是源像素来自已解析的 RGBA 缓冲区而不是本文档的 palette slot。
void draw_asset_stamp(std::uint8_t* buffer, int width, int height, const Op& op) {
  const int rows = op.asset_height;
  const int columns = op.asset_width;
  // 下面的索引计算依赖 asset_rgba 恰好是 rows×columns 的 RGBA8。当前 attach_assets 总是
  // 成对赋值，但这条不变量若被将来某处只赋一半就会变成越界读——和 pixel_of 的 slot 检查
  // 一样，宁可在这里 fail 也不要在循环里踩内存。
  if (op.asset_rgba->size()
      != static_cast<std::size_t>(rows) * static_cast<std::size_t>(columns)
             * static_cast<std::size_t>(kChannels)) {
    fail(codes::k005, "asset 像素长度与声明的宽高不符");
  }
  // 先把目标矩形和画布求交，再遍历：不裁剪的话，一个 1×1 文档可以引用 65536×1 的 PNG、
  // 在 32 层里各放 32768 条 x=-65536 的 stamp，循环次数按素材尺寸而不是可见像素走。
  const long x_begin = std::max(0L, static_cast<long>(op.x));
  const long y_begin = std::max(0L, static_cast<long>(op.y));
  const long x_end = std::min(static_cast<long>(width), static_cast<long>(op.x) + columns);
  const long y_end = std::min(static_cast<long>(height), static_cast<long>(op.y) + rows);
  if (x_begin >= x_end || y_begin >= y_end) return;
  for (long y = y_begin; y < y_end; ++y) {
    const long row_index = y - static_cast<long>(op.y);
    const long source_row = op.flip_y ? (rows - 1 - row_index) : row_index;
    for (long x = x_begin; x < x_end; ++x) {
      const long column_index = x - static_cast<long>(op.x);
      const long source_column = op.flip_x ? (columns - 1 - column_index) : column_index;
      const std::size_t source = (static_cast<std::size_t>(source_row)
                                  * static_cast<std::size_t>(columns)
                                  + static_cast<std::size_t>(source_column))
                                 * static_cast<std::size_t>(kChannels);
      std::memcpy(buffer + offset_of(width, x, y), op.asset_rgba->data() + source, kChannels);
    }
  }
}

// Core §5.6：把 from 内的"已绘内容"翻转后写到 to。两条不可省的规则：
//   * 快照语义——源区域必须在任何写入前整体读出，否则与目标重叠时结果依赖写入顺序；
//   * 读出侧不裁剪——from 落在图层之外的像素按透明 slot 0 参与快照，因此会向目标写出 0。
//     若改成"越界源跳过、目标不动"，mirror 就不再是全函数，两个实现会分叉。
// 快照只保存会落到画布上的那部分目标像素：按目标侧分配，面积上界是 2^22，
// 而 from 本身可以到 65536 x 65536。
void draw_mirror(std::uint8_t* buffer, int width, int height, const Op& op) {
  const long destination_left = std::max(0L, static_cast<long>(op.x));
  const long destination_top = std::max(0L, static_cast<long>(op.y));
  const long destination_right =
      std::min(static_cast<long>(width), static_cast<long>(op.x) + static_cast<long>(op.from_w));
  const long destination_bottom =
      std::min(static_cast<long>(height), static_cast<long>(op.y) + static_cast<long>(op.from_h));
  if (destination_left >= destination_right || destination_top >= destination_bottom) {
    return;
  }
  const std::size_t dest_width = static_cast<std::size_t>(destination_right - destination_left);
  const std::size_t dest_height = static_cast<std::size_t>(destination_bottom - destination_top);
  std::vector<std::uint8_t> snapshot(dest_width * dest_height * static_cast<std::size_t>(kChannels),
                                     0);
  std::size_t cursor = 0;
  for (long destination_y = destination_top; destination_y < destination_bottom; ++destination_y) {
    const long j = destination_y - static_cast<long>(op.y);
    const long source_y =
        static_cast<long>(op.from_y)
        + (op.flip_y ? (static_cast<long>(op.from_h) - 1 - j) : j);
    for (long destination_x = destination_left; destination_x < destination_right;
         ++destination_x) {
      const long i = destination_x - static_cast<long>(op.x);
      const long source_x =
          static_cast<long>(op.from_x)
          + (op.flip_x ? (static_cast<long>(op.from_w) - 1 - i) : i);
      if (source_x >= 0 && source_x < static_cast<long>(width) && source_y >= 0
          && source_y < static_cast<long>(height)) {
        std::memcpy(snapshot.data() + cursor, buffer + offset_of(width, source_x, source_y),
                    kChannels);
      }
      // 越界源保持全零 = 透明 slot 0。
      cursor += kChannels;
    }
  }

  cursor = 0;
  for (long destination_y = destination_top; destination_y < destination_bottom; ++destination_y) {
    std::uint8_t* out = buffer + offset_of(width, destination_left, destination_y);
    for (std::size_t column = 0; column < dest_width; ++column) {
      std::memcpy(out, snapshot.data() + cursor, kChannels);
      out += kChannels;
      cursor += kChannels;
    }
  }
}

void apply(std::uint8_t* buffer, int width, int height, const Doc& doc, const Op& op) {
  if (op.kind == "fill") {
    fill_rect(buffer, width, height, 0, 0, width, height, pixel_of(doc, op.slot));
  } else if (op.kind == "rect") {
    fill_rect(buffer, width, height, op.x, op.y, op.w, op.h, pixel_of(doc, op.slot));
  } else if (op.kind == "pixel") {
    write_pixel(buffer, width, height, op.x, op.y, pixel_of(doc, op.slot));
  } else if (op.kind == "line") {
    draw_line(buffer, width, height, doc, op);
  } else if (op.kind == "grid") {
    draw_grid(buffer, width, height, doc, op);
  } else if (op.kind == "mirror") {
    draw_mirror(buffer, width, height, op);
  } else if (op.kind == "erase") {
    fill_rect(buffer, width, height, op.x, op.y, op.w, op.h, kTransparent);
  } else if (op.kind == "stamp") {
    // asset stamp 的判据是"挂了位图**或**有资产名"：会话只为至少有一条可见 stamp 的资产
    // 挂位图，所以「有资产名但位图为空」表示这条 stamp 与画布零交集——它不写任何像素，
    // 直接跳过；落进 sprite 分支会把资产名当 sprite 名查，报出不相干的 PXL005。
    const bool asset_stamp = !op.asset.empty() || op.asset_rgba != nullptr;
    if (asset_stamp) {
      if (op.asset_rgba != nullptr && !op.asset_rgba->empty()) {
        draw_asset_stamp(buffer, width, height, op);
      }
    } else {
      draw_sprite_stamp(buffer, width, height, doc, op);
    }
  } else {
    // 校验器只会放行八条图元（Core §3.3）；到这里说明前一层漏了检查。
    fail(codes::k001, "渲染时遇到未知 op: " + op.kind);
  }
}

// normal 与 multiply 的共用骨架（Core §6.3 / §6.4）：只差"源色"——multiply 先把源色
// 乘进目标色（mc = div255(s * d)），normal 直接用源色。透明短路、aNum 归一、alpha 取整
// 逐字相同，所以这里只是一个参数。
void compose_blend(std::uint8_t* destination, const std::uint8_t* source, std::size_t bytes,
                   bool multiply) {
  for (std::size_t offset = 0; offset < bytes; offset += static_cast<std::size_t>(kChannels)) {
    const int sr = source[offset];
    const int sg = source[offset + 1];
    const int sb = source[offset + 2];
    const int sa = source[offset + 3];
    const int dr = destination[offset];
    const int dg = destination[offset + 1];
    const int db = destination[offset + 2];
    const int da = destination[offset + 3];

    const int transparency = 255 - sa;
    const int a_num = sa * 255 + da * transparency;
    if (a_num == 0) {
      // 上下都不可见：谁有颜色就留谁的。源是透明 slot 则保留下层 RGB，否则保留上层 RGB
      // （Core §6.3 / §7 第 3 条）。multiply 在同一分支取 sr/sg/sb 而非 mc：底下没有
      // 东西可乘，源像素原样透过（Core §6.4）。
      if ((sr | sg | sb | sa) != 0) {
        destination[offset] = static_cast<std::uint8_t>(sr);
        destination[offset + 1] = static_cast<std::uint8_t>(sg);
        destination[offset + 2] = static_cast<std::uint8_t>(sb);
      }
      destination[offset + 3] = 0;
      continue;
    }
    const int mc_r = multiply ? div255(sr * dr) : sr;
    const int mc_g = multiply ? div255(sg * dg) : sg;
    const int mc_b = multiply ? div255(sb * db) : sb;
    const int half = a_num / 2;
    destination[offset] = static_cast<std::uint8_t>(
        (mc_r * sa * 255 + dr * da * transparency + half) / a_num);
    destination[offset + 1] = static_cast<std::uint8_t>(
        (mc_g * sa * 255 + dg * da * transparency + half) / a_num);
    destination[offset + 2] = static_cast<std::uint8_t>(
        (mc_b * sa * 255 + db * da * transparency + half) / a_num);
    destination[offset + 3] = static_cast<std::uint8_t>((a_num + 127) / 255);
  }
}

// Core §6.5：mask 只乘 alpha，RGB 恒取下层的原值；它只能压低 alpha，既不产生颜色，
// 也不丢弃下层 RGB——因此能造出 A = 0 而 RGB 非零的像素，那种像素必须原样保留。
void compose_mask(std::uint8_t* destination, const std::uint8_t* source, std::size_t bytes) {
  for (std::size_t offset = 0; offset < bytes; offset += static_cast<std::size_t>(kChannels)) {
    const int sa = source[offset + 3];
    if ((source[offset] | source[offset + 1] | source[offset + 2] | sa) == 0) {
      continue;
    }
    const int da = destination[offset + 3];
    destination[offset + 3] = static_cast<std::uint8_t>(div255(da * sa));
  }
}

}  // namespace

int token_width(const std::string& encoding) {
  if (encoding == "char") {
    return 1;
  }
  if (encoding == "index") {
    return 2;
  }
  return 4;
}

int decode_slot(const std::string& row, std::size_t offset, int token_width) {
  if (token_width == 1) {
    const char ch = row[offset];
    if (ch == '.') {
      return 0;
    }
    for (int index = 0; index < 61; ++index) {
      if (kCharTokens[index] == ch) {
        return index + 1;
      }
    }
    return 0;
  }
  int value = 0;
  for (int index = 0; index < token_width; ++index) {
    const char ch = row[offset + static_cast<std::size_t>(index)];
    value = value * 16 + (ch <= '9' ? ch - '0' : ch - 'A' + 10);
  }
  return value;
}

Raster render(const Doc& doc) {
  Raster canvas;
  canvas.width = doc.width;
  canvas.height = doc.height;
  if (doc.width <= 0 || doc.height <= 0) {
    // 校验器保证两者 >= 1（Core §5.0.1）；这里只为不按负长度分配缓冲。
    return canvas;
  }
  const std::size_t bytes = static_cast<std::size_t>(doc.width)
                            * static_cast<std::size_t>(doc.height)
                            * static_cast<std::size_t>(kChannels);
  canvas.rgba.assign(bytes, 0);

  // 每个图层先在自己的全透明缓冲上执行 ops，再整体合到累加器（Core §6.1）。
  // 图层缓冲复用一块内存：面积上界 2^22，每层重新分配毫无意义。
  std::vector<std::uint8_t> layer(bytes, 0);
  for (const Layer& current : doc.layers) {
    std::fill(layer.begin(), layer.end(), static_cast<std::uint8_t>(0));
    for (const Op& op : current.ops) {
      apply(layer.data(), doc.width, doc.height, doc, op);
    }
    if (current.blend == "normal") {
      compose_blend(canvas.rgba.data(), layer.data(), bytes, false);
    } else if (current.blend == "multiply") {
      compose_blend(canvas.rgba.data(), layer.data(), bytes, true);
    } else {
      compose_mask(canvas.rgba.data(), layer.data(), bytes);
    }
  }
  return canvas;
}

}  // namespace texel
