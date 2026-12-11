#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "core/doc.h"

namespace texel {

// 行主序 RGBA8 画布：rgba 的长度恒为 4 * width * height，无行间填充（Core §13.4）。
struct Raster {
  int width = 0;
  int height = 0;
  std::vector<std::uint8_t> rgba;
};

// token 宽度由 encoding 唯一派生（Core §4.1）：char=1、index=2，其余按 index4=4。
// 放在渲染侧而不放在校验器里，是因为渲染器只拿到 Doc、不能依赖尚未成型的校验器内部函数。
int token_width(const std::string& encoding);

// 按固定宽度逐段位置切分一行并解成 slot（Core §4.2 / §4.3）；0 是透明 token。
// 切分是纯位置的：index 档下 "0001" 只能切成 "00"、"01"（Core §4.6）。
int decode_slot(const std::string& row, std::size_t offset, int token_width);

// Doc → RGBA8。前置条件有两条：
//   1) doc 是 parse_document 的产物（越界坐标已完成校验）；
//   2) **所有 asset 已解析并把像素挂到 Doc 上**。单独调用 parse_document 不会填 asset_rgba，
//      含外部依赖的文档必须走 session_compile。没解析就渲染时，asset stamp 会落到 sprite
//      分支并报 `PXL005: 渲染时 stamp 引用了未声明的 sprite`——**错误码会误导**（问题在
//      「asset 没被解析」而不是「sprite 不存在」），所以这不是可以忽略的前置条件。
// 本函数不读文件、不解析路径，只做像素运算。
Raster render(const Doc& doc);

}  // namespace texel