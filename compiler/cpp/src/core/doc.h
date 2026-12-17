#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "core/json.h"

namespace texel {

// 规范 §5.0.2 与 §10 的硬上限：数值是规范定义的一部分，不许在实现侧分叉。
constexpr int kMaxDimension = 65536;
constexpr std::int64_t kMaxArea = 4194304;              // 2^22
constexpr int kMaxLayers = 256;
constexpr std::int64_t kMaxLayersTimesArea = 16777216;  // 2^24
constexpr int kMaxOpsPerLayer = 32768;
constexpr int kMaxSprites = 4096;
constexpr int kMaxSpriteRows = 65536;
constexpr std::int64_t kMaxDocBytes = 67108864;         // 64 MiB
constexpr std::int64_t kMaxRasterWork = 4194304;        // 2^22
constexpr int kMaxTokensPerRow = 65536;
constexpr int kMaxCoord = 65536;
constexpr int kMaxSlot = 65535;
constexpr int kMaxPalette = 65535;
constexpr int kTierChar = 61;
constexpr int kTierIndex = 255;
constexpr int kTierIndex4 = 65535;

// 'pxl-v1'：唯一公开档位，同时是 capabilities 的 conformance_profile。
const char* conformance_profile();

// 一条调色板项：RGBA8 四字节，索引 slot-1（slot 0 不在此数组中）。
using Rgba = std::array<std::uint8_t, 4>;

struct Asset {
  std::string kind;            // "pxl" | "png"
  std::string path;            // 已规范化的逻辑路径
  const JsonValue* params;     // 指向解析树中的 members["params"]，可为 nullptr
};

using Rows = std::vector<std::string>;

struct Op {
  std::string kind;
  int x = 0, y = 0;
  int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
  int w = 0, h = 0;
  int slot = 0;
  int from_x = 0, from_y = 0, from_w = 0, from_h = 0;
  bool flip_x = false, flip_y = false;
  // 名字用共享不可变块：一个 1 MiB 的 sprite 名被 4096 条 stamp 引用时，值语义的 string
  // 会在每个 RawOp 与每个最终 Op 里各复制一份（两份模型同时存活时约 8 GiB）。
  // TextRef 对读取点保持"像 std::string 一样能用"，空串语义不变。
  TextRef sprite;              // 空串表示未引用
  TextRef asset;               // 空串表示未引用
  // 解析期填入的被引用位图（RGBA8）。用 shared_ptr 共享而不是值拷贝：一份文档在同一个
  // asset 上 stamp N 次，值拷贝就是 N 份整图，而这份内存不在 64 MiB 缓冲预算内。
  // Doc 仍然是自包含的（引用计数保证数据活着），所以 render(doc) 的前置条件不变。
  std::shared_ptr<const std::vector<std::uint8_t>> asset_rgba;
  int asset_width = 0, asset_height = 0;
  std::shared_ptr<const Rows> rows;       // grid 的 token 行
  std::shared_ptr<const Rows> sprite_data; // 已解析的 stamp 来源
};

struct Layer {
  std::string name;
  std::string blend;
  std::vector<Op> ops;
};

// Extension §6 的五类参数。默认值按类型分槽存放，避免把 JSON 树钉进调用方生命周期。
enum class ParamType { kColor, kInteger, kBoolean, kSprite, kAsset };

struct ParamDecl {
  ParamType type = ParamType::kInteger;
  bool has_default = false;
  bool required = false;
  std::int64_t integer_default = 0;
  bool boolean_default = false;
  std::string text_default;  // color 的规范大写十六进制，或 sprite/asset 的符号名
};

// 校验通过后的文档模型（对应 Java 的 Doc）。字段顺序与语义一一对应。
struct Doc {
  int width = 0;
  int height = 0;
  std::string encoding;
  std::vector<Rgba> palette;
  // sprite 正文可以很大（规范允许 65536 行），而一个子文档常被上千个节点以不同绑定
  // 引用：每节点各留一份正文就是 O(节点数) 的重复。共享只读映射，渲染只读。
  std::shared_ptr<const std::map<std::string,
                                   std::shared_ptr<const std::vector<std::string>>>> sprites;
  std::map<std::string, Asset> assets;
  std::vector<Layer> layers;
  std::map<std::string, ParamDecl> params;
  // 拥有解析树：Asset::params 是指向它的非拥有指针，树必须活到 Doc 之后。
  std::shared_ptr<const JsonValue> tree;
};

// 建一份共享 sprite 表（校验器与测试共用）。
std::shared_ptr<const std::map<std::string, std::shared_ptr<const std::vector<std::string>>>>
sprites_of(std::map<std::string, std::vector<std::string>> rows);

// PXL 文档字节 → 已校验模型。任何不合法的输入都从这里以 PxlException 抛出：
// 字节上限（PXL002）先于 UTF-8/JSON 语法（PXL001），版本分派再先于九阶段校验。
Doc parse_document(const std::string& bytes);

std::string max_doc_bytes_text();

// 只做前置判定（字节上限 / JSON / 顶层对象 / format / 版本分派），不做结构校验。
// 供「先绑定、后看结构」的调用方使用，避免结构校验抢占首错。
std::shared_ptr<const JsonValue> parse_document_header(const std::string& bytes);

}  // namespace texel
