// raster_probe：光栅与整数混合的独立探针。
//
// 主体只针对 core/doc.h 的结构体构造数据，不经过 parser。唯一的例外是 --doc 模式：
// 它把一份 .pxl 交给 core/json.h 解成 JsonValue，再用本文件里的最小字段映射（不是校验器）
// 搬进 Doc，好让同一份文档分别交给本渲染器和 spec/conformance/tools/pxl_render_ref.py，
// 两边的 "WxH sha256" 行可以直接逐字对比。

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <string>
#include <utility>
#include <vector>

#include "core/doc.h"
#include "core/error.h"
#include "core/json.h"
#include "core/num.h"
#include "core/sha256.h"
#include "raster/raster.h"
#include "raster/renderer.h"

namespace {

using texel::Doc;
using texel::Layer;
using texel::Op;
using texel::Raster;
using texel::Rgba;

int failures = 0;
int checks = 0;

void check(bool condition, const std::string& name) {
  ++checks;
  if (condition) {
    std::printf("[ OK ] %s\n", name.c_str());
    return;
  }
  std::fprintf(stderr, "FAIL %s\n", name.c_str());
  ++failures;
}

void check_equal(const std::string& actual, const std::string& want, const std::string& name) {
  ++checks;
  if (actual == want) {
    std::printf("[ OK ] %s\n", name.c_str());
    return;
  }
  std::fprintf(stderr, "FAIL %s\n  期望: %s\n  实际: %s\n", name.c_str(), want.c_str(),
               actual.c_str());
  ++failures;
}

int nibble(char ch) { return ch <= '9' ? ch - '0' : ch - 'A' + 10; }

// "RRGGBBAA" → 四字节；测试数据用大写，与规范 §3.2 的写法一致。
Rgba color(const char* hex) {
  Rgba value{0, 0, 0, 0};
  for (int index = 0; index < 4; ++index) {
    const int high = nibble(hex[index * 2]);
    const int low = nibble(hex[index * 2 + 1]);
    value[static_cast<std::size_t>(index)] = static_cast<std::uint8_t>((high << 4) | low);
  }
  return value;
}

// 第 index 个测试色：三通道都取 index 的低 8 位，用来验证 slot→调色板项的一一对应。
Rgba ramp(int index) {
  const std::uint8_t level = static_cast<std::uint8_t>(index & 0xFF);
  return Rgba{level, level, level, 255};
}

std::vector<Rgba> ramp_palette(int count) {
  std::vector<Rgba> palette;
  palette.reserve(static_cast<std::size_t>(count));
  for (int index = 0; index < count; ++index) {
    palette.push_back(ramp(index));
  }
  return palette;
}

std::string hex_of(const Raster& raster) {
  constexpr char kDigits[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(raster.rgba.size() * 2);
  for (const std::uint8_t byte : raster.rgba) {
    out += kDigits[byte >> 4];
    out += kDigits[byte & 0x0F];
  }
  return out;
}

std::string digest_of(const Raster& raster) {
  return texel::sha256_hex(raster.rgba.data(), raster.rgba.size());
}

// 验收要求 1：每份渲染结果都打印 "W H" + RGBA 的 SHA-256。
void report(const char* name, const Raster& raster) {
  std::printf("  [摘要] %-24s %d %d %s\n", name, raster.width, raster.height,
              digest_of(raster).c_str());
}

// 非全零像素的位置，按行主序（y 升序、x 升序）。
std::vector<std::pair<int, int>> lit(const Raster& raster) {
  std::vector<std::pair<int, int>> points;
  for (int y = 0; y < raster.height; ++y) {
    for (int x = 0; x < raster.width; ++x) {
      const std::size_t offset = (static_cast<std::size_t>(y) * raster.width
                                  + static_cast<std::size_t>(x))
                                 * 4;
      if ((raster.rgba[offset] | raster.rgba[offset + 1] | raster.rgba[offset + 2]
           | raster.rgba[offset + 3])
          != 0) {
        points.emplace_back(x, y);
      }
    }
  }
  return points;
}

std::string points_text(const std::vector<std::pair<int, int>>& points) {
  std::string out;
  for (const std::pair<int, int>& point : points) {
    if (!out.empty()) {
      out += ' ';
    }
    out += "(" + std::to_string(point.first) + "," + std::to_string(point.second) + ")";
  }
  return out;
}

Doc make_doc(int width, int height, const char* encoding, std::vector<Rgba> palette) {
  Doc doc;
  doc.width = width;
  doc.height = height;
  doc.encoding = encoding;
  doc.palette = std::move(palette);
  return doc;
}

Layer make_layer(const char* blend, std::vector<Op> ops) {
  Layer parsed;
  parsed.blend = blend;
  parsed.ops = std::move(ops);
  return parsed;
}

Op op_fill(int slot) {
  Op op;
  op.kind = "fill";
  op.slot = slot;
  return op;
}

Op op_rect(int x, int y, int w, int h, int slot) {
  Op op;
  op.kind = "rect";
  op.x = x;
  op.y = y;
  op.w = w;
  op.h = h;
  op.slot = slot;
  return op;
}

Op op_pixel(int x, int y, int slot) {
  Op op;
  op.kind = "pixel";
  op.x = x;
  op.y = y;
  op.slot = slot;
  return op;
}

Op op_line(int x0, int y0, int x1, int y1, int slot) {
  Op op;
  op.kind = "line";
  op.x0 = x0;
  op.y0 = y0;
  op.x1 = x1;
  op.y1 = y1;
  op.slot = slot;
  return op;
}

Op op_grid(int x, int y, std::vector<std::string> rows) {
  Op op;
  op.kind = "grid";
  op.x = x;
  op.y = y;
  op.rows = std::make_shared<const texel::Rows>(std::move(rows));
  return op;
}

Op op_mirror(int from_x, int from_y, int from_w, int from_h, int to_x, int to_y, bool flip_x,
             bool flip_y) {
  Op op;
  op.kind = "mirror";
  op.from_x = from_x;
  op.from_y = from_y;
  op.from_w = from_w;
  op.from_h = from_h;
  op.x = to_x;
  op.y = to_y;
  op.flip_x = flip_x;
  op.flip_y = flip_y;
  return op;
}

Op op_erase(int x, int y, int w, int h) {
  Op op;
  op.kind = "erase";
  op.x = x;
  op.y = y;
  op.w = w;
  op.h = h;
  return op;
}

Op op_stamp(const char* sprite, int x, int y, bool flip_x, bool flip_y) {
  Op op;
  op.kind = "stamp";
  op.sprite = sprite;
  op.x = x;
  op.y = y;
  op.flip_x = flip_x;
  op.flip_y = flip_y;
  return op;
}

// 一像素文档：下层 normal、上层用给定 blend，用来钉 §6.6 的算例与 §4 的边界。
// bottom_slot / top_slot 可以是 0，用来表达"该层在该像素上没有内容"。
std::string two_layer(int bottom_slot, int top_slot, const char* blend,
                      std::vector<Rgba> palette) {
  Doc doc = make_doc(1, 1, "char", std::move(palette));
  doc.layers.push_back(make_layer("normal", {op_fill(bottom_slot)}));
  doc.layers.push_back(make_layer(blend, {op_fill(top_slot)}));
  return hex_of(texel::render(doc));
}

// ---------------------------------------------------------------- §5 八条图元

void run_primitive_tests() {
  {
    Doc doc = make_doc(2, 2, "char", {color("FF0000FF")});
    doc.layers.push_back(make_layer("normal", {op_fill(1)}));
    const Raster raster = texel::render(doc);
    check_equal(hex_of(raster),
                "FF0000FF" "FF0000FF" "FF0000FF" "FF0000FF",
                "fill: 整层每个像素都等于该 slot");
    report("fill-2x2", raster);
  }
  {
    Doc doc = make_doc(4, 4, "char", {color("FF0000FF"), color("00FF00FF")});
    doc.layers.push_back(make_layer("normal", {op_fill(2), op_rect(-1, -1, 3, 3, 1),
                                            op_rect(10, 10, 2, 2, 1), op_rect(3, 3, 5, 5, 1)}));
    const Raster raster = texel::render(doc);
    check_equal(hex_of(raster),
                "FF0000FF" "FF0000FF" "00FF00FF" "00FF00FF"
                "FF0000FF" "FF0000FF" "00FF00FF" "00FF00FF"
                "00FF00FF" "00FF00FF" "00FF00FF" "00FF00FF"
                "00FF00FF" "00FF00FF" "00FF00FF" "FF0000FF",
                "rect: 右开下开 + 越界裁剪（含全越界空操作）");
    report("rect-clip-4x4", raster);
  }
  {
    Doc doc = make_doc(3, 3, "char", {color("FF0000FF")});
    doc.layers.push_back(make_layer("normal", {op_pixel(1, 1, 1), op_pixel(-1, 0, 1),
                                            op_pixel(3, 2, 1)}));
    const Raster raster = texel::render(doc);
    check_equal(hex_of(raster),
                "00000000" "00000000" "00000000"
                "00000000" "FF0000FF" "00000000"
                "00000000" "00000000" "00000000",
                "pixel: 只写一个像素，越界即空操作");
    report("pixel-3x3", raster);
  }
  {
    Doc doc = make_doc(5, 5, "char", {color("FF0000FF")});
    doc.layers.push_back(make_layer("normal", {op_line(0, 0, 4, 0, 1)}));
    check_equal(points_text(lit(texel::render(doc))), "(0,0) (1,0) (2,0) (3,0) (4,0)",
                "line: 水平线无锯齿偏移");
    Doc point = make_doc(5, 5, "char", {color("FF0000FF")});
    point.layers.push_back(make_layer("normal", {op_line(3, 4, 3, 4, 1)}));
    check_equal(points_text(lit(texel::render(point))), "(3,4)",
                "line: 两端点相同时只写 1 个像素");
  }
  {
    // §5.4 明写不做端点交换归一：同一对端点反向画在部分斜率下给出不同像素集。
    Doc forward = make_doc(16, 16, "char", {color("FF0000FF")});
    forward.layers.push_back(make_layer("normal", {op_line(2, 6, 10, 5, 1)}));
    Doc backward = make_doc(16, 16, "char", {color("FF0000FF")});
    backward.layers.push_back(make_layer("normal", {op_line(10, 5, 2, 6, 1)}));
    check_equal(points_text(lit(texel::render(forward))),
                "(6,5) (7,5) (8,5) (9,5) (10,5) (2,6) (3,6) (4,6) (5,6)",
                "line: (2,6)->(10,5) 逐点固定");
    check_equal(points_text(lit(texel::render(backward))),
                "(7,5) (8,5) (9,5) (10,5) (2,6) (3,6) (4,6) (5,6) (6,6)",
                "line: 反向不归一（点集与正向不同）");
    report("line-forward-16x16", texel::render(forward));
    report("line-backward-16x16", texel::render(backward));
  }
  {
    Doc doc = make_doc(3, 3, "char", {color("FF0000FF")});
    doc.layers.push_back(make_layer("normal", {op_fill(1), op_erase(1, 1, 5, 5)}));
    const Raster raster = texel::render(doc);
    check_equal(hex_of(raster),
                "FF0000FF" "FF0000FF" "FF0000FF"
                "FF0000FF" "00000000" "00000000"
                "FF0000FF" "00000000" "00000000",
                "erase: 该矩形设为透明 slot 0，越界裁剪");
    report("erase-3x3", raster);
  }
  {
    // §5.6 快照语义：源区域必须在任何写入前整体读出，否则与目标重叠时结果依赖写入顺序。
    Doc doc = make_doc(4, 1, "char",
                       {color("FF0000FF"), color("00FF00FF"), color("0000FFFF")});
    doc.layers.push_back(make_layer("normal", {op_pixel(0, 0, 1), op_pixel(1, 0, 2),
                                            op_pixel(2, 0, 3),
                                            op_mirror(0, 0, 3, 1, 1, 0, false, false)}));
    const Raster raster = texel::render(doc);
    check_equal(hex_of(raster), "FF0000FF" "FF0000FF" "00FF00FF" "0000FFFF",
                "mirror: 快照语义（重叠时仍是纯拷贝）");
    report("mirror-snapshot-4x1", raster);
  }
  {
    // §5.6 读出侧不裁剪：from 落在图层之外的像素按透明 slot 0 参与，会向目标写出 0。
    Doc doc = make_doc(3, 2, "char", {color("FF0000FF")});
    doc.layers.push_back(make_layer("normal", {op_fill(1), op_mirror(-1, -1, 2, 2, 0, 0, false, false)}));
    const Raster raster = texel::render(doc);
    check_equal(hex_of(raster),
                "00000000" "00000000" "FF0000FF"
                "00000000" "FF0000FF" "FF0000FF",
                "mirror: 越界源按透明 0 写出（读出侧不裁剪）");
    report("mirror-outside-3x2", raster);
  }
  {
    Doc doc = make_doc(4, 2, "char", {color("FF0000FF"), color("00FF00FF")});
    doc.layers.push_back(make_layer("normal", {op_pixel(0, 0, 1), op_pixel(1, 1, 2),
                                            op_mirror(0, 0, 2, 2, 2, 0, true, false)}));
    const Raster raster = texel::render(doc);
    check_equal(hex_of(raster),
                "FF0000FF" "00000000" "00000000" "FF0000FF"
                "00000000" "00FF00FF" "00FF00FF" "00000000",
                "mirror: flipX 水平翻转");
    report("mirror-flipx-4x2", raster);
  }
}

// ---------------------------------------------------------------- §4 三档编码

void run_tier_tests() {
  check(texel::token_width("char") == 1, "token 宽度：char = 1");
  check(texel::token_width("index") == 2, "token 宽度：index = 2");
  check(texel::token_width("index4") == 4, "token 宽度：index4 = 4");
  check(texel::decode_slot(".", 0, 1) == 0, "char 档 '.' 是透明 slot 0");
  check(texel::decode_slot("0", 0, 1) == 1, "char 档 '0' 是 slot 1");
  check(texel::decode_slot("y", 0, 1) == 61, "char 档 'y' 是 slot 61（档上限）");
  check(texel::decode_slot("00", 0, 2) == 0, "index 档 '00' 是透明 slot 0");
  check(texel::decode_slot("FF", 0, 2) == 255, "index 档 'FF' 是 slot 255（档上限）");
  check(texel::decode_slot("0000", 0, 4) == 0, "index4 档 '0000' 是透明 slot 0");
  check(texel::decode_slot("FFFF", 0, 4) == 65535, "index4 档 'FFFF' 是 slot 65535（档上限）");
  check(texel::decode_slot("0001", 0, 2) == 0 && texel::decode_slot("0001", 2, 2) == 1,
        "index 档按固定宽度逐段切分（\"0001\" → 00 / 01）");

  {
    Doc doc = make_doc(3, 1, "char", ramp_palette(61));
    doc.layers.push_back(make_layer("normal", {op_grid(0, 0, {"0.y"})}));
    const Raster raster = texel::render(doc);
    check_equal(hex_of(raster), "000000FF" "00000000" "3C3C3CFF",
                "char 档 grid：'.' 透明、'y' 解成 slot 61");
    report("grid-char-3x1", raster);
  }
  {
    Doc doc = make_doc(2, 2, "index", ramp_palette(62));
    doc.layers.push_back(make_layer("normal", {op_grid(0, 0, {"0100", "0A3E"})}));
    const Raster raster = texel::render(doc);
    check_equal(hex_of(raster), "000000FF" "00000000" "090909FF" "3D3D3DFF",
                "index 档 grid：'00' 透明、'3E' 解成 slot 62");
    report("grid-index-2x2", raster);
  }
  {
    Doc doc = make_doc(2, 2, "index4", ramp_palette(256));
    doc.layers.push_back(make_layer("normal", {op_grid(0, 0, {"00010000", "00FF0100"})}));
    const Raster raster = texel::render(doc);
    check_equal(hex_of(raster), "000000FF" "00000000" "FEFEFEFF" "FFFFFFFF",
                "index4 档 grid：'0000' 透明、'00FF'=255、'0100'=256");
    report("grid-index4-2x2", raster);
  }
  {
    // grid 是局部补丁：尺寸不必等于画布，越过画布的部分逐点丢弃。
    Doc doc = make_doc(3, 3, "char", {color("FF0000FF"), color("00FF00FF")});
    doc.layers.push_back(make_layer("normal", {op_grid(2, 2, {"01", "10"})}));
    const Raster raster = texel::render(doc);
    check_equal(hex_of(raster),
                "00000000" "00000000" "00000000"
                "00000000" "00000000" "00000000"
                "00000000" "00000000" "FF0000FF",
                "grid: 越过画布的部分逐点裁剪、不报错");
    report("grid-clip-3x3", raster);
  }
}

// ---------------------------------------------------------------- §6 整数混合

void run_blend_tests() {
  // §6.6 (a)(b)(c)(d) 的已算值，逐位复现。
  check_equal(two_layer(1, 2, "normal", {color("0000FFFF"), color("FF000080")}), "80007FFF",
              "§6.6a normal FF000080 over 0000FFFF = 80007FFF");
  check_equal(two_layer(1, 2, "multiply", {color("112233FF"), color("80FF0080")}), "0D2219FF",
              "§6.6b multiply 80FF0080 over 112233FF = 0D2219FF");
  check_equal(two_layer(1, 2, "mask", {color("112233FF"), color("00FF0080")}), "11223380",
              "§6.6c mask 00FF0080 over 112233FF = 11223380");
  check_equal(two_layer(1, 2, "mask", {color("112233FF"), color("00FF0000")}), "11223300",
              "§6.6d mask 造出 A=0 而 RGB 非零（不得折叠成 00000000）");
  // §6.6 (e)(f)：透明 slot 与不可见颜色的传播方向。
  check_equal(two_layer(1, 0, "normal", {color("FFFFFF00")}), "FFFFFF00",
              "§6.6e 透明 slot over FFFFFF00 = FFFFFF00（下层完好）");
  check_equal(two_layer(0, 1, "normal", {color("FFFFFF00")}), "FFFFFF00",
              "§6.6f FFFFFF00 over 空 = FFFFFF00（单图层恒等，§6.7 第 1 条）");
  // §6.6 (g)：用未取整的 aNum 归一，通道永远不需要钳位。
  check_equal(two_layer(1, 2, "normal", {color("FFFFFF80"), color("FFFFFF01")}), "FFFFFF80",
              "§6.6g normal FFFFFF01 over FFFFFF80 = FFFFFF80（不许钳位）");
  // 真正区分"先取整 ao 再归一"的输入：正确值 < 255，旧公式给 82。
  check_equal(two_layer(1, 2, "normal", {color("81818180"), color("81818101")}), "81818180",
              "§6.6g' normal 81818101 over 81818180 = 81818180（旧公式得 82828280）");
  check_equal(two_layer(1, 2, "multiply", {color("81818180"), color("FFFFFF01")}), "81818180",
              "§6.6g' multiply FFFFFF01 over 81818180 = 81818180");
  // §7 第 3 条：两层是不同颜色的不可见像素时取上层。
  check_equal(two_layer(1, 2, "normal", {color("FFFFFF00"), color("FF000000")}), "FF000000",
              "§7 normal FF000000 over FFFFFF00 取上层 RGB");
  // §6.7 第 4 条：multiply 不是覆盖；mask 作底层不保留 RGB。
  check_equal(two_layer(0, 1, "multiply", {color("FF0000FF")}), "000000FF",
              "§6.7#4 multiply over 空 = 000000FF（乘成黑，不加特例）");
  check_equal(two_layer(0, 1, "mask", {color("FF0000FF")}), "00000000",
              "§6.7#6 mask 作底层 = 00000000（不保留源 RGB）");
  // §6.7 第 3 条：normal 下 sa = 255 恒等于源值。
  check_equal(two_layer(1, 2, "normal", {color("FFFFFF80"), color("123456FF")}), "123456FF",
              "§6.7#3 normal sa=255 覆盖 = 源值");

  report("blend-normal-a",
         texel::render([] {
           Doc doc = make_doc(1, 1, "char", {color("0000FFFF"), color("FF000080")});
           doc.layers.push_back(make_layer("normal", {op_fill(1)}));
           doc.layers.push_back(make_layer("normal", {op_fill(2)}));
           return doc;
         }()));
  report("blend-multiply-b",
         texel::render([] {
           Doc doc = make_doc(1, 1, "char", {color("112233FF"), color("80FF0080")});
           doc.layers.push_back(make_layer("normal", {op_fill(1)}));
           doc.layers.push_back(make_layer("multiply", {op_fill(2)}));
           return doc;
         }()));
}

// ---------------------------------------------------------------- §5.8 sprite

void run_sprite_tests() {
  {
    Doc doc = make_doc(4, 2, "char", {color("FF0000FF"), color("00FF00FF")});
    doc.sprites = texel::sprites_of({{"s", {".0", "1."}}});
    doc.layers.push_back(make_layer("normal", {op_stamp("s", 0, 0, false, false),
                                            op_stamp("s", 2, 0, true, true)}));
    const Raster raster = texel::render(doc);
    check_equal(hex_of(raster),
                "00000000" "FF0000FF" "00000000" "00FF00FF"
                "00FF00FF" "00000000" "FF0000FF" "00000000",
                "stamp: sprite 原样贴 + flipX/flipY 同真即 180 度旋转");
    report("stamp-sprites-4x2", raster);
  }
  {
    // §5.8：sprite 自身不参与合成，只有被 stamp 引用时才产生像素。
    Doc plain = make_doc(4, 2, "char", {color("FF0000FF"), color("00FF00FF")});
    plain.sprites = texel::sprites_of({{"s", {".0", "1."}}});
    plain.layers.push_back(make_layer("normal", {op_stamp("s", 0, 0, false, false)}));
    Doc extra = plain;
    extra.sprites = texel::sprites_of({{"s", {".0", "1."}}, {"ghost", {"11", "11"}}});
    const Raster left = texel::render(plain);
    const Raster right = texel::render(extra);
    check(digest_of(left) == digest_of(right),
          "sprite: 定义但未被 stamp 引用的 sprite 对输出无影响");
    report("stamp-plain-4x2", left);
  }
  {
    // stamp 之后再 mirror：两层语义叠加，钉住"镜像读的是已绘内容"。
    Doc doc = make_doc(6, 2, "char", {color("FF0000FF"), color("00FF00FF")});
    doc.sprites = texel::sprites_of({{"s", {".0", "1."}}});
    doc.layers.push_back(make_layer("normal", {op_stamp("s", 0, 0, false, false),
                                            op_mirror(0, 0, 2, 2, 2, 0, true, false)}));
    const Raster raster = texel::render(doc);
    check_equal(hex_of(raster),
                "00000000" "FF0000FF" "FF0000FF" "00000000" "00000000" "00000000"
                "00FF00FF" "00000000" "00000000" "00FF00FF" "00000000" "00000000",
                "stamp + mirror 叠加：镜像的是 sprite 已绘内容");
    report("stamp-mirror-6x2", raster);
  }
  {
    // §5.8 / §8.4：asset stamp 贴的是被引用文档的最终位图，翻转语义与 sprite 一致。
    Doc doc = make_doc(3, 2, "char", {color("FF0000FF")});
    Op stamp;
    stamp.kind = "stamp";
    stamp.x = 0;
    stamp.y = 0;
    stamp.flip_x = true;
    stamp.asset_width = 2;
    stamp.asset_height = 2;
    stamp.asset_rgba = std::make_shared<const std::vector<std::uint8_t>>(
        std::vector<std::uint8_t>{0xAA, 0xBB, 0xCC, 0xFF, 0x11, 0x22, 0x33, 0xFF,
                                  0x44, 0x55, 0x66, 0xFF, 0x77, 0x88, 0x99, 0xFF});
    doc.layers.push_back(make_layer("normal", {stamp}));
    const Raster raster = texel::render(doc);
    check_equal(hex_of(raster),
                "112233FF" "AABBCCFF" "00000000"
                "778899FF" "445566FF" "00000000",
                "stamp: asset 整图贴上，flipX 与 sprite 逐像素同语义");
    report("stamp-asset-3x2", raster);
  }
  {
    // 回归：大 sprite 裁剪到 1x1 画布。旧实现每次 render 都把整张 sprite 解码成 slot 表，
    // 成本按素材尺寸乘以绑定组数计；现在只解码可见的 token。4096x4096 的 char sprite
    // 约 16 MiB，两个角各放一个不同的 slot，只有可见的那个像素应当被读出。
    const std::size_t large_rows = 4096;
    const std::size_t large_columns = 4096;
    const std::string blank(large_columns, '.');
    std::vector<std::string> large_text(large_rows, blank);
    large_text[0][0] = '0';
    large_text[large_rows - 1][large_columns - 1] = '1';
    Doc doc = make_doc(1, 1, "char", {color("FF0000FF"), color("00FF00FF")});
    doc.sprites = texel::sprites_of({{"big", std::move(large_text)}});
    const int offset = -static_cast<int>(large_rows - 1);
    doc.layers.push_back(
        make_layer("normal", {op_stamp("big", offset, offset, false, false)}));
    const auto started = std::chrono::steady_clock::now();
    const Raster corner = texel::render(doc);
    check_equal(hex_of(corner), "00FF00FF",
                "stamp: 4096x4096 sprite 裁剪到 1x1 只解码右下角可见 token");
    report("stamp-large-1x1", corner);
    // 两轴翻转：可见目标像素改取 sprite 的左上角。
    Doc flipped = doc;
    flipped.layers[0] =
        make_layer("normal", {op_stamp("big", offset, offset, true, true)});
    const Raster rotated = texel::render(flipped);
    check_equal(hex_of(rotated), "FF0000FF",
                "stamp: 4096x4096 sprite 翻转后 1x1 只解码左上角可见 token");
    const double elapsed_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started)
            .count();
    std::printf("  [耗时] 4096x4096 sprite -> 1x1 画布两次 render: %.2f ms\n", elapsed_ms);
  }
}

// ---------------------------------------------------------------- P2 回归：裁剪与 sprite 缓存

// 构造一条 sprite stamp：名称通过共享 TextRef 复用（与 validator/session 的共享块形态一致），
// sprite_data 可选填（模拟 validator.cpp:1112 在解析期填好的形态）或留空（走 map 查找）。
Op op_stamp_rows(const texel::TextRef& name, const std::shared_ptr<const texel::Rows>& rows,
                 int x, int y, bool flip_x, bool flip_y) {
  Op op;
  op.kind = "stamp";
  op.sprite.share(name);
  op.sprite_data = rows;
  op.x = x;
  op.y = y;
  op.flip_x = flip_x;
  op.flip_y = flip_y;
  return op;
}

// 把每条 stamp 的 sprite_data 清空，只留下 doc.sprites 的 map 查找路径。
Doc without_sprite_cache(const Doc& source) {
  Doc copy = source;
  for (Layer& layer : copy.layers) {
    for (Op& op : layer.ops) {
      op.sprite_data.reset();
    }
  }
  return copy;
}

// 渲染并返回错误行；没抛异常时返回固定占位文本（测试据此判红）。
std::string render_failure(const Doc& doc) {
  try {
    (void)texel::render(doc);
  } catch (const texel::PxlException& failure) {
    return texel::format_error(failure.error);
  }
  return "(没有抛出异常)";
}

// P2 问题 1：grid 的可见行/列区间必须先与画布求交。旧实现对每一行从 0 扫到
// columns-1，靠循环体里的 continue 丢弃画布外的列；65536 列、1x1 画布的合法 grid 会
// 空转数亿次。以下断言既钉输出又钉耗时量级。
void run_grid_clip_regression_tests() {
  {
    const int columns = 65536;
    std::string row(static_cast<std::size_t>(columns), '.');
    row[0] = '0';
    row[static_cast<std::size_t>(columns - 1)] = '1';
    // op.x = -(columns - 1)：只有最后一列（column_index = 65535）落在画布 x = 0 上。
    Doc doc = make_doc(1, 1, "char", {color("FF0000FF"), color("00FF00FF")});
    doc.layers.push_back(
        make_layer("normal", {op_grid(-(columns - 1), 0, {row})}));
    const auto started = std::chrono::steady_clock::now();
    const Raster raster = texel::render(doc);
    const double elapsed_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started)
            .count();
    check_equal(hex_of(raster), "00FF00FF",
                "grid: 65536 列仅最后一列可见（列索引语义与像素一致）");
    report("grid-cols-65536-1x1", raster);
    std::printf("  [耗时] grid 65536 列 x 1 行 -> 1x1 画布（op.x=-65535）单次 render: %.2f ms\n",
                elapsed_ms);
    // 耗时阈值只在优化构建里断言：Debug 的逐语句未优化执行不具代表性，
    // 无条件断言会让 Debug 的 CTest 误红（值仍打印在上一行）。
#ifdef NDEBUG
    check(elapsed_ms <= 2000.0,
          "grid: 65536 列裁剪到可见区间后耗时 <= 2 s（宽松上界，避免机器抖动假红）");
#endif
    // 可见区间左端：op.x = 0 时只应读出第一列，不能因偏移算错而取到别的列。
    Doc first = make_doc(1, 1, "char", {color("FF0000FF"), color("00FF00FF")});
    first.layers.push_back(make_layer("normal", {op_grid(0, 0, {row})}));
    check_equal(hex_of(texel::render(first)), "FF0000FF",
                "grid: op.x=0 时 65536 列的第一列可见（可见区间左端正确）");
  }
  {
    // 行方向同样只遍历可见行区间：65536 行 x 1 列、1x1 画布、op.y = -65535 时只有最后一行可见。
    const int row_count = 65536;
    std::vector<std::string> text(static_cast<std::size_t>(row_count), ".");
    text[0] = "0";
    text[static_cast<std::size_t>(row_count - 1)] = "1";
    Doc doc = make_doc(1, 1, "char", {color("FF0000FF"), color("00FF00FF")});
    doc.layers.push_back(
        make_layer("normal", {op_grid(0, -(row_count - 1), std::move(text))}));
    const auto started = std::chrono::steady_clock::now();
    const Raster raster = texel::render(doc);
    const double elapsed_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started)
            .count();
    check_equal(hex_of(raster), "00FF00FF",
                "grid: 65536 行仅最后一行可见（行索引语义与像素一致）");
    std::printf("  [耗时] grid 1 列 x 65536 行 -> 1x1 画布（op.y=-65535）单次 render: %.2f ms\n",
                elapsed_ms);
#ifdef NDEBUG
    check(elapsed_ms <= 2000.0, "grid: 65536 行裁剪到可见区间后耗时 <= 2 s（宽松上界）");
#endif
  }
  {
    // 四个方向完全落在画布外：可见区间为空，不写像素也不报错。
    Doc doc = make_doc(2, 2, "char", {color("FF0000FF")});
    doc.layers.push_back(make_layer(
        "normal", {op_grid(-5, 0, {"11", "11"}), op_grid(5, 0, {"11", "11"}),
                    op_grid(0, -5, {"11", "11"}), op_grid(0, 5, {"11", "11"})}));
    check_equal(hex_of(texel::render(doc)),
                "00000000" "00000000" "00000000" "00000000",
                "grid: 四向完全越界时不写像素也不报错");
  }
  {
    // index / index4 的 token 偏移必须仍是 column_index * width_per_token。
    Doc index_doc = make_doc(2, 1, "index", ramp_palette(4));
    index_doc.layers.push_back(make_layer("normal", {op_grid(-1, 0, {"01020304"})}));
    check_equal(hex_of(texel::render(index_doc)), "010101FF" "020202FF",
                "index 档 grid: 裁剪后仍按 2 字节 token 解码可见列");
    Doc index4_doc = make_doc(2, 1, "index4", ramp_palette(4));
    index4_doc.layers.push_back(
        make_layer("normal", {op_grid(-2, 0, {"0001000200030004"})}));
    check_equal(hex_of(texel::render(index4_doc)), "020202FF" "030303FF",
                "index4 档 grid: 裁剪后仍按 4 字节 token 解码可见列");
  }
}

// P2 问题 2：draw_sprite_stamp 优先用 op.sprite_data，完全不做 doc.sprites 的 map 查找；
// sprite_data 为空时保留原 map 路径与 PXL005 兜底诊断。
void run_sprite_cache_regression_tests() {
  {
    const std::string long_name(8192, 'n');
    const texel::TextRef shared_name(long_name);
    Doc doc = make_doc(8, 8, "char",
                       {color("FF0000FF"), color("00FF00FF"), color("0000FFFF"),
                        color("FF00FFFF")});
    doc.sprites = texel::sprites_of({{long_name, {"0123", "123.", "2301", ".321"}}});
    const std::shared_ptr<const texel::Rows> rows = doc.sprites->at(long_name);
    std::vector<Op> ops;
    for (int i = 0; i < 128; ++i) {
      ops.push_back(op_stamp_rows(shared_name, rows, i % 8, (i / 8) % 8, (i & 1) != 0,
                                  (i & 2) != 0));
    }
    // 负坐标与越界：钉住裁剪交集与 flip_x/flip_y 映射在 sprite_data 路径下不变。
    for (int i = 0; i < 64; ++i) {
      ops.push_back(op_stamp_rows(shared_name, rows, -3 + (i % 10), -2 + (i / 10),
                                  (i & 1) != 0, (i & 2) != 0));
    }
    doc.layers.push_back(make_layer("normal", std::move(ops)));
    const Raster cached = texel::render(doc);
    const Raster mapped = texel::render(without_sprite_cache(doc));
    check_equal(hex_of(cached), hex_of(mapped),
                "stamp: sprite_data 路径与 doc.sprites map 路径逐字节一致（含翻转与裁剪）");
    check(digest_of(cached) == digest_of(mapped) && !lit(cached).empty(),
          "stamp: 对比样本确实写了像素（非全零），一致性断言不是空对空");
    // sprite_data 非空时连 doc.sprites 都不读：整张表缺失仍渲染同一结果。
    Doc no_map = doc;
    no_map.sprites = nullptr;
    check_equal(hex_of(texel::render(no_map)), hex_of(cached),
                "stamp: sprite_data 非空时完全不查 doc.sprites（sprites=nullptr 仍渲染）");
  }
  {
    // 空 sprite（零行）与零列 sprite 在 sprite_data 路径下同样是不写像素的空操作。
    const texel::TextRef empty_name("empty");
    const texel::TextRef zero_name("zero");
    Doc doc = make_doc(2, 2, "char", {color("FF0000FF")});
    doc.sprites = texel::sprites_of({{"empty", {}}, {"zero", {""}}});
    doc.layers.push_back(
        make_layer("normal", {op_stamp_rows(empty_name, doc.sprites->at("empty"), 0, 0, false,
                                            false),
                               op_stamp_rows(zero_name, doc.sprites->at("zero"), 0, 0, true, true)}));
    check_equal(hex_of(texel::render(doc)),
                "00000000" "00000000" "00000000" "00000000",
                "stamp: 空 sprite 与零列 sprite 在 sprite_data 路径下不写像素");
  }
  {
    // sprite_data 为 nullptr 且名称未声明：走原来的 map 路径，仍是 PXL005。
    Doc doc = make_doc(2, 2, "char", {color("FF0000FF")});
    doc.sprites = texel::sprites_of({{"s", {"0."}}});
    doc.layers.push_back(make_layer("normal", {op_stamp("missing", 0, 0, false, false)}));
    const std::string message = render_failure(doc);
    check(message.rfind("PXL005", 0) == 0 && message.find("未声明的 sprite") != std::string::npos,
          "stamp: sprite_data 为 nullptr 且名称未声明仍报 PXL005");
  }
  {
    // sprite_data 为 nullptr 且整张 sprite 表缺失：同一条兜底诊断，不能因优化漏掉。
    Doc doc = make_doc(2, 2, "char", {color("FF0000FF")});
    doc.layers.push_back(make_layer("normal", {op_stamp("s", 0, 0, false, false)}));
    const std::string message = render_failure(doc);
    check(message.rfind("PXL005", 0) == 0 && message.find("未声明的 sprite") != std::string::npos,
          "stamp: sprite_data 为 nullptr 且 sprites 缺失仍报 PXL005");
  }
  {
    // 长名称 x 32768 次 stamp：sprite_data 已填时不做任何 map 查找；同一输入清空 sprite_data
    // 走 map 路径，输出必须逐字节一致，耗时直接量出两条路径的差距。
    const std::string long_name(64 * 1024, 'n');
    const texel::TextRef shared_name(long_name);
    Doc doc = make_doc(8, 8, "char",
                       {color("FF0000FF"), color("00FF00FF"), color("0000FFFF"),
                        color("FF00FFFF")});
    doc.sprites = texel::sprites_of({{long_name, {"0123", "123.", "2301", ".321"}}});
    const std::shared_ptr<const texel::Rows> rows = doc.sprites->at(long_name);
    std::vector<Op> ops;
    ops.reserve(32768);
    for (int i = 0; i < 32768; ++i) {
      ops.push_back(op_stamp_rows(shared_name, rows, i % 5, (i / 5) % 5, (i & 1) != 0,
                                  (i & 2) != 0));
    }
    doc.layers.push_back(make_layer("normal", std::move(ops)));
    const auto cached_started = std::chrono::steady_clock::now();
    const Raster cached = texel::render(doc);
    const double cached_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - cached_started)
            .count();
    const Doc uncached = without_sprite_cache(doc);
    const auto mapped_started = std::chrono::steady_clock::now();
    const Raster mapped = texel::render(uncached);
    const double mapped_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - mapped_started)
            .count();
    std::printf(
        "  [耗时] 32768 次 stamp x %zu 字节 sprite 名: sprite_data %.2f ms / map 查找 %.2f ms\n",
        long_name.size(), cached_ms, mapped_ms);
    // 耗时阈值只在优化构建里断言（Debug 下未优化执行会超过该上界，功能与逐字节一致断言不受影响）。
#ifdef NDEBUG
    check(cached_ms <= 2000.0,
          "stamp: sprite_data 已填时 32768 次 stamp 耗时 <= 2 s（宽松上界）");
#endif
    check_equal(hex_of(cached), hex_of(mapped),
                "stamp: 32768 次 stamp 的两条路径输出逐字节一致");
  }
}

// ---------------------------------------------------------------- 确定性与句柄

void run_renderer_tests() {
  Doc doc = make_doc(3, 2, "char", {color("FF0000FF"), color("00FF00FF")});
  doc.sprites = texel::sprites_of({{"s", {"0."}}});
  doc.layers.push_back(make_layer("normal", {op_fill(2), op_grid(0, 0, {"01", "10"})}));
  doc.layers.push_back(make_layer("multiply", {op_stamp("s", 0, 0, false, false)}));
  texel::Renderer renderer(doc);
  const Raster first = renderer.render();
  const Raster second = renderer.render();
  check(digest_of(first) == digest_of(second), "Renderer: 同一句柄两次渲染逐字节相同");
  check(first.width == 3 && first.height == 2 && first.rgba.size() == 3u * 2u * 4u,
        "Renderer: 尺寸与字节数 = 4 x w x h");
  check(renderer.encoding() == "char" && renderer.palette_size() == 2,
        "Renderer: encoding 与 palette 长度可读");
  report("renderer-3x2", first);
}

// ---------------------------------------------------------------- --doc 模式

int int_of(const texel::JsonValue& value) {
  return static_cast<int>(texel::analyze_number(value.text).value);
}

const texel::JsonValue& need_member(const texel::JsonValue& object, const char* name) {
  const texel::JsonValue* found = object.member(name);
  if (found == nullptr) {
    std::fprintf(stderr, "文档缺少成员 %s\n", name);
    std::exit(2);
  }
  return *found;
}

void set_int(const texel::JsonValue& object, const char* name, int& target) {
  if (const texel::JsonValue* found = object.member(name)) {
    target = int_of(*found);
  }
}

void set_bool(const texel::JsonValue& object, const char* name, bool& target) {
  if (const texel::JsonValue* found = object.member(name)) {
    target = found->truth;
  }
}

Op op_from_json(const texel::JsonValue& value) {
  Op op;
  op.kind = need_member(value, "op").text;
  set_int(value, "slot", op.slot);
  if (op.kind == "rect" || op.kind == "erase") {
    set_int(value, "x", op.x);
    set_int(value, "y", op.y);
    set_int(value, "w", op.w);
    set_int(value, "h", op.h);
  } else if (op.kind == "pixel") {
    set_int(value, "x", op.x);
    set_int(value, "y", op.y);
  } else if (op.kind == "line") {
    set_int(value, "x0", op.x0);
    set_int(value, "y0", op.y0);
    set_int(value, "x1", op.x1);
    set_int(value, "y1", op.y1);
  } else if (op.kind == "grid") {
    set_int(value, "x", op.x);
    set_int(value, "y", op.y);
    texel::Rows grid_rows;
    for (const texel::JsonValue& row : need_member(value, "grid").items) {
      grid_rows.push_back(row.text);
    }
    op.rows = std::make_shared<const texel::Rows>(std::move(grid_rows));
  } else if (op.kind == "stamp") {
    set_int(value, "x", op.x);
    set_int(value, "y", op.y);
    set_bool(value, "flipX", op.flip_x);
    set_bool(value, "flipY", op.flip_y);
    op.sprite = need_member(value, "sprite").text;
  } else if (op.kind == "mirror") {
    const texel::JsonValue& from = need_member(value, "from");
    const texel::JsonValue& to = need_member(value, "to");
    op.from_x = int_of(need_member(from, "x"));
    op.from_y = int_of(need_member(from, "y"));
    op.from_w = int_of(need_member(from, "w"));
    op.from_h = int_of(need_member(from, "h"));
    op.x = int_of(need_member(to, "x"));
    op.y = int_of(need_member(to, "y"));
    set_bool(value, "flipX", op.flip_x);
    set_bool(value, "flipY", op.flip_y);
  }
  return op;
}

// 只搬字段，不做任何校验：进了这条路径的文档已由参考 oracle 接受过。
Doc doc_from_json(const texel::JsonValue& root) {
  Doc doc;
  doc.width = int_of(need_member(root, "width"));
  doc.height = int_of(need_member(root, "height"));
  doc.encoding = need_member(root, "encoding").text;
  // palette 可以缺失：全透明的文档（只有 '.'）在规范里就是 palette 长度 0。
  if (const texel::JsonValue* palette = root.member("palette")) {
    for (const texel::JsonValue& item : palette->items) {
      doc.palette.push_back(color(item.text.c_str()));
    }
  }
  if (const texel::JsonValue* sprites = root.member("sprites")) {
    std::map<std::string, std::vector<std::string>> rows_by_name;
    for (const auto& entry : sprites->members) {
      std::vector<std::string> rows;
      for (const texel::JsonValue& row : entry.second.items) {
        rows.push_back(row.text);
      }
      rows_by_name[entry.first] = std::move(rows);
    }
    doc.sprites = texel::sprites_of(std::move(rows_by_name));
  }
  for (const texel::JsonValue& value : need_member(root, "layers").items) {
    Layer parsed;
    parsed.blend = need_member(value, "blend").text;
    for (const texel::JsonValue& op_value : need_member(value, "ops").items) {
      parsed.ops.push_back(op_from_json(op_value));
    }
    doc.layers.push_back(std::move(parsed));
  }
  return doc;
}

std::string read_file(const char* path) {
  std::FILE* file = std::fopen(path, "rb");
  if (file == nullptr) {
    std::fprintf(stderr, "无法打开 %s\n", path);
    std::exit(2);
  }
  std::string bytes;
  char buffer[4096];
  std::size_t got = 0;
  while ((got = std::fread(buffer, 1, sizeof buffer, file)) > 0) {
    bytes.append(buffer, got);
  }
  std::fclose(file);
  return bytes;
}

// 尺寸与摘要的格式和参考脚本一致，但路径前缀可能不同：参考脚本调用
// `Path(args[0]).as_posix()`，例如把 `./a.pxl` 写成 `a.pxl`，探针则保留原参数。
// 逐字 diff 前先统一路径前缀，或只比较尺寸与摘要。
int run_doc_mode(const char* path) {
  try {
    const Doc doc = doc_from_json(texel::parse_json(read_file(path)));
    const Raster raster = texel::render(doc);
    std::printf("%s: %dx%d  sha256=%s\n", path, raster.width, raster.height,
                digest_of(raster).c_str());
  } catch (const texel::PxlException& failure) {
    std::fprintf(stderr, "%s\n", texel::format_error(failure.error).c_str());
    return 1;
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc == 3 && std::strcmp(argv[1], "--doc") == 0) {
    return run_doc_mode(argv[2]);
  }
  run_primitive_tests();
  run_tier_tests();
  run_blend_tests();
  run_sprite_tests();
  run_grid_clip_regression_tests();
  run_sprite_cache_regression_tests();
  run_renderer_tests();
  std::printf("\n%d/%d 条检查通过\n", checks - failures, checks);
  return failures == 0 ? 0 : 1;
}
