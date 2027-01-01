#include <chrono>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

#include "core/doc.h"
#include "core/error.h"
#include "core/manifest.h"
#include "core/resolver.h"
#include "core/session.h"
#include "png/writer.h"

namespace {

int g_failures = 0;

void check(bool condition, const std::string& name) {
  if (!condition) {
    std::printf("FAIL %s\n", name.c_str());
    ++g_failures;
  }
}

// 一份文档的最小构件：ops/assets/params/sprites 都是**完整**的 JSON 片段文本，空则省略成员。
struct DocSpec {
  int width = 1;
  int height = 1;
  std::string encoding = "char";
  std::string palette = "[\"FF0000FF\"]";
  std::string ops = "[{\"op\":\"fill\",\"slot\":1}]";
  std::string assets;
  std::string params;
  std::string sprites;
};

std::string document(const DocSpec& spec) {
  std::string out = "{\"format\":\"PXL\",\"version\":1,\"encoding\":\"" + spec.encoding
      + "\",\"width\":" + std::to_string(spec.width) + ",\"height\":"
      + std::to_string(spec.height) + ",\"palette\":" + spec.palette;
  if (!spec.params.empty()) out += ",\"params\":" + spec.params;
  if (!spec.sprites.empty()) out += ",\"sprites\":" + spec.sprites;
  if (!spec.assets.empty()) out += ",\"assets\":" + spec.assets;
  out += ",\"layers\":[{\"name\":\"base\",\"blend\":\"normal\",\"ops\":" + spec.ops + "}]}";
  return out;
}

DocSpec solid(int width, int height, const std::string& color = "FF0000FF") {
  DocSpec spec;
  spec.width = width;
  spec.height = height;
  spec.palette = "[\"" + color + "\"]";
  return spec;
}

struct Outcome {
  bool ok = false;
  std::string code;
  std::string detail;
  texel::Compiled compiled;
};

typedef std::map<std::string, std::string> Files;

Outcome compile_with(const texel::AssetResolver& resolver, const std::string& entry = "entry.pxl",
                    const std::map<std::string, std::string>& bindings =
                        std::map<std::string, std::string>()) {
  Outcome out;
  try {
    out.compiled = texel::session_compile(entry, resolver, bindings);
    out.ok = true;
  } catch (const texel::PxlException& failure) {
    out.code = failure.error.code;
    out.detail = failure.error.detail;
  }
  return out;
}

Outcome run(const Files& files, const std::string& entry = "entry.pxl",
            const std::map<std::string, std::string>& bindings = std::map<std::string, std::string>()) {
  texel::MemoryResolver resolver;
  for (const auto& file : files) resolver.add(file.first, file.second);
  return compile_with(resolver, entry, bindings);
}

// 把 resolver 的两个「没读出字节」标志直接摆到会话面前：不用造 64 MiB 夹具也能钉住分类。
class LimitingResolver : public texel::AssetResolver {
 public:
  LimitingResolver(bool over_limit, bool type_mismatch)
      : over_limit_(over_limit), type_mismatch_(type_mismatch) {}

  texel::ResolveResult resolve(const std::string& /*logical_path*/,
                               const std::string& /*expected_kind*/) const override {
    texel::ResolveResult result = texel::ResolveResult::ok(std::string());
    result.over_limit = over_limit_;
    result.too_large = type_mismatch_;
    return result;
  }

 private:
  bool over_limit_;
  bool type_mismatch_;
};

bool has_chain(const std::string& detail, const std::string& chain) {
  return detail.find("（引用链: " + chain + "）") != std::string::npos;
}

std::uint8_t channel(const texel::Raster& raster, int x, int y, std::size_t index) {
  return raster.rgba[(static_cast<std::size_t>(y) * raster.width + x) * 4 + index];
}

std::string stamp_entry(int width, int height, const std::string& op_extra,
                        const std::string& assets) {
  DocSpec spec = solid(width, height);
  spec.ops = "[{\"op\":\"stamp\"," + op_extra + "}]";
  spec.assets = assets;
  return document(spec);
}

// ---------------------------------------------------------------- 资产图与清单

void test_single_pxl_stamp() {
  const std::string child = document(solid(2, 2, "00FF00FF"));
  const Files files = {
      {"entry.pxl",
       stamp_entry(4, 4, "\"asset\":\"blade\",\"x\":0,\"y\":0",
                   "{\"blade\":{\"kind\":\"pxl\",\"path\":\"parts/blade.pxl\"}}")},
      {"parts/blade.pxl", child}};
  const Outcome out = run(files);
  check(out.ok, "stamp: 单 pxl 依赖应编译成功");
  // 失败时 compiled 是空对象：继续读 RGBA 缓冲与清单行只会读到越界内存，断言便失去意义。
  // 结构合法之前不再求值后续断言。
  if (!out.ok) {
    check(false, "stamp: 编译失败时后续断言不再求值");
    return;
  }
  check(out.compiled.width == 4 && out.compiled.height == 4, "stamp: 画布尺寸取自入口");
  check(channel(out.compiled.raster, 0, 0, 1) == 0xFF, "stamp: (0,0) 被写入素材颜色");
  check(channel(out.compiled.raster, 2, 2, 3) == 0, "stamp: 素材矩形之外保持透明");
  const std::vector<texel::Dependency>& rows = out.compiled.dependencies;
  check(rows.size() == 2, "manifest: 两行（入口 + 一个依赖）");
  if (rows.size() < 2) {
    return;
  }
  check(rows[0].role == "entry" && rows[0].logical_path == "entry.pxl", "manifest: 入口行在首行");
  check(rows[1].role == "dependency" && rows[1].kind == "pxl"
        && rows[1].logical_path == "parts/blade.pxl", "manifest: 依赖行按逻辑路径");
}

void test_reused_stamp_dedupes_manifest() {
  const std::string child = document(solid(2, 2, "00FF00FF"));
  DocSpec spec = solid(4, 4);
  spec.ops = "[{\"op\":\"stamp\",\"asset\":\"blade\",\"x\":0,\"y\":0},"
             "{\"op\":\"stamp\",\"asset\":\"blade\",\"x\":2,\"y\":2}]";
  spec.assets = "{\"blade\":{\"kind\":\"pxl\",\"path\":\"parts/blade.pxl\"}}";
  const Files files = {{"entry.pxl", document(spec)}, {"parts/blade.pxl", child}};
  const Outcome out = run(files);
  check(out.ok, "reuse: 同一素材 stamp 两次应编译成功");
  check(out.compiled.dependencies.size() == 2, "reuse: 清单按唯一源文件去重（仍是两行）");
  check(channel(out.compiled.raster, 2, 2, 1) == 0xFF, "reuse: 第二处 stamp 生效");
}

void test_distinct_bindings_are_distinct_nodes() {
  DocSpec child = solid(2, 1, "00FF00FF");
  child.params = "{\"k\":{\"type\":\"integer\"}}";
  child.ops = "[{\"op\":\"pixel\",\"x\":\"$k\",\"y\":0,\"slot\":1}]";
  // 两处 stamp 落在互不重叠的矩形里：asset stamp 是整矩形拷贝，重叠会把前一次的像素抹成透明。
  DocSpec spec = solid(4, 1);
  spec.ops = "[{\"op\":\"stamp\",\"asset\":\"a\",\"x\":0,\"y\":0},"
             "{\"op\":\"stamp\",\"asset\":\"b\",\"x\":2,\"y\":0}]";
  spec.assets = "{\"a\":{\"kind\":\"pxl\",\"path\":\"child.pxl\",\"params\":{\"k\":0}},"
                "\"b\":{\"kind\":\"pxl\",\"path\":\"child.pxl\",\"params\":{\"k\":1}}}";
  const Files files = {{"entry.pxl", document(spec)}, {"child.pxl", document(child)}};
  const Outcome out = run(files);
  check(out.ok, "identity: 同一路径不同绑定是不同节点，应编译成功");
  // 身份若只用路径，第二个节点会命中第一个的缓存，k=1 的像素就永远不会出现。
  check(channel(out.compiled.raster, 0, 0, 1) == 0xFF, "identity: k=0 那次 stamp 生效");
  check(channel(out.compiled.raster, 3, 0, 1) == 0xFF, "identity: k=1 那次 stamp 也生效");
  check(out.compiled.dependencies.size() == 2, "identity: 清单仍按唯一源文件去重");
}

// ---------------------------------------------------------------- 错误码与引用链

void test_self_cycle_reports_chain() {
  const std::string entry = stamp_entry(1, 1, "\"asset\":\"again\",\"x\":0,\"y\":0",
                                        "{\"again\":{\"kind\":\"pxl\",\"path\":\"entry.pxl\"}}");
  const Outcome out = run(Files{{"entry.pxl", entry}});
  check(!out.ok && out.code == "PXL010", "cycle: 自引用是 PXL010");
  check(has_chain(out.detail, "entry.pxl -> entry.pxl"), "cycle: 链收口到闭环末端");
}

void test_two_document_cycle() {
  const std::string entry = stamp_entry(1, 1, "\"asset\":\"back\",\"x\":0,\"y\":0",
                                        "{\"back\":{\"kind\":\"pxl\",\"path\":\"b.pxl\"}}");
  const std::string back = stamp_entry(1, 1, "\"asset\":\"back\",\"x\":0,\"y\":0",
                                       "{\"back\":{\"kind\":\"pxl\",\"path\":\"entry.pxl\"}}");
  const Outcome out = run(Files{{"entry.pxl", entry}, {"b.pxl", back}});
  check(!out.ok && out.code == "PXL010", "cycle: 两文档互引是 PXL010");
  check(out.detail.find("循环引用: entry.pxl -> b.pxl -> entry.pxl") != std::string::npos,
        "cycle: 链覆盖两跳并回到入口");
}

void test_missing_dependency() {
  const std::string entry = stamp_entry(1, 1, "\"asset\":\"blade\",\"x\":0,\"y\":0",
                                        "{\"blade\":{\"kind\":\"pxl\",\"path\":\"parts/blade.pxl\"}}");
  const Outcome out = run(Files{{"entry.pxl", entry}});
  check(!out.ok && out.code == "PXL009", "missing: 缺失依赖是 PXL009");
  check(out.detail.find("依赖不存在: parts/blade.pxl") != std::string::npos,
        "missing: 消息指出缺失的逻辑路径");
  check(has_chain(out.detail, "entry.pxl -> parts/blade.pxl"), "missing: 链 = 入口 -> 失败文件");
}

void test_pxl_declared_png_payload() {
  std::vector<std::uint8_t> rgba(4, 0xFF);
  const std::string png = texel::encode_png(1, 1, rgba.data());
  const std::string entry = stamp_entry(1, 1, "\"asset\":\"a\",\"x\":0,\"y\":0",
                                        "{\"a\":{\"kind\":\"pxl\",\"path\":\"a.png\"}}");
  const Outcome out = run(Files{{"entry.pxl", entry}, {"a.png", png}});
  check(!out.ok && out.code == "PXL009", "kind: 声明 pxl 实际是 PNG 是 PXL009");
  check(out.detail.find("实际是 PNG") != std::string::npos, "kind: 消息指出类型不符");
}

// 0 字节的文档是空文档（PXL001），不是「超过字节上限」（PXL002）：两者都表现为「没有字节」，
// 只有 resolver 的 over_limit 能分开它们。
void test_empty_document_is_pxl001() {
  const Outcome out = run(Files{{"entry.pxl", ""}});
  check(!out.ok && out.code == "PXL001", "empty: 0 字节入口是 PXL001");
  check(out.detail.find("字节上限") == std::string::npos, "empty: 不得被误判成超限");
  const Outcome over = compile_with(LimitingResolver(true, false));
  check(!over.ok && over.code == "PXL002", "limit: over_limit 标志给出 PXL002");
  check(over.detail.find("字节上限") != std::string::npos, "limit: PXL002 消息点出字节上限");
  const Outcome mismatch = compile_with(LimitingResolver(true, true));
  check(!mismatch.ok && mismatch.code == "PXL009", "limit: too_large 的类型不符先于 PXL002");
}

// ---------------------------------------------------------------- PNG 子资产

void test_png_asset_stamp() {
  std::vector<std::uint8_t> rgba;
  for (int index = 0; index < 4; ++index) {
    rgba.push_back(0x00);
    rgba.push_back(0xFF);
    rgba.push_back(0x00);
    rgba.push_back(0xFF);
  }
  const std::string png = texel::encode_png(2, 2, rgba.data());
  const std::string entry = stamp_entry(4, 4, "\"asset\":\"tile\",\"x\":1,\"y\":1",
                                        "{\"tile\":{\"kind\":\"png\",\"path\":\"art/tile.png\"}}");
  const Outcome out = run(Files{{"entry.pxl", entry}, {"art/tile.png", png}});
  check(out.ok, "png: 合法子资产应参与光栅");
  check(channel(out.compiled.raster, 2, 2, 1) == 0xFF, "png: 素材像素被写入 (2,2)");
  check(channel(out.compiled.raster, 0, 0, 3) == 0, "png: 素材之外的区域保持透明");
  check(out.compiled.dependencies.size() == 2 && out.compiled.dependencies[1].kind == "png",
        "png: 清单第二行 kind 是 png");
}

void test_png_asset_not_png() {
  const std::string entry = stamp_entry(1, 1, "\"asset\":\"tile\",\"x\":0,\"y\":0",
                                        "{\"tile\":{\"kind\":\"png\",\"path\":\"art/tile.png\"}}");
  const Outcome out = run(Files{{"entry.pxl", entry}, {"art/tile.png", "not a png at all"}});
  check(!out.ok && out.code == "PXL009", "png: 无签名是 PXL009（不是 PXL006）");
  check(has_chain(out.detail, "entry.pxl -> art/tile.png"), "png: 链收口到 png 文件");
}

void test_png_asset_structure_invalid() {
  std::string broken;
  const char signature[8] = {'\x89', 'P', 'N', 'G', '\r', '\n', '\x1a', '\n'};
  for (int index = 0; index < 8; ++index) broken.push_back(signature[index]);
  broken += "garbage";
  const std::string entry = stamp_entry(1, 1, "\"asset\":\"tile\",\"x\":0,\"y\":0",
                                        "{\"tile\":{\"kind\":\"png\",\"path\":\"art/tile.png\"}}");
  const Outcome out = run(Files{{"entry.pxl", entry}, {"art/tile.png", broken}});
  check(!out.ok && out.code == "PXL006", "png: 有签名但结构非法是 PXL006");
  check(has_chain(out.detail, "entry.pxl -> art/tile.png"),
        "png: 解码失败的链收口到 png 资产，而不是入口");

  broken.assign(signature, sizeof(signature));
  broken.append("\x80\0\0\0IHDR\0\0\0\0", 12);
  const Outcome oversized = run(Files{{"entry.pxl", entry}, {"art/tile.png", broken}});
  check(oversized.code == "PXL006" && oversized.detail.find("chunk 长度最高位为 1") != std::string::npos,
        "png: an out-of-range IHDR length precedes the remaining-bytes check");
  broken[8] = '\x7f';
  const Outcome truncated = run(Files{{"entry.pxl", entry}, {"art/tile.png", broken}});
  check(truncated.code == "PXL006" && truncated.detail.find("IHDR 被截断") != std::string::npos,
        "png: an in-range IHDR length can still be truncated");
}

// ---------------------------------------------------------------- 参数与转发

Files typed_child_files(const std::string& child_params, const std::string& mapping) {
  DocSpec child = solid(1, 1);
  child.params = child_params;
  child.ops = "[{\"op\":\"pixel\",\"x\":0,\"y\":0,\"slot\":1}]";
  DocSpec entry = solid(1, 1);
  entry.ops = "[{\"op\":\"stamp\",\"asset\":\"c\",\"x\":0,\"y\":0}]";
  entry.assets = "{\"c\":{\"kind\":\"pxl\",\"path\":\"child.pxl\"" + mapping + "}}";
  return Files{{"entry.pxl", document(entry)}, {"child.pxl", document(child)}};
}

void test_typed_binding_type_mismatch() {
  const Outcome number_as_color =
      run(typed_child_files("{\"c\":{\"type\":\"color\"}}", ",\"params\":{\"c\":12345678}"));
  check(!number_as_color.ok && number_as_color.code == "PXL012",
        "params: JSON 数字不能当 color（PXL012）");
  const Outcome string_as_integer =
      run(typed_child_files("{\"n\":{\"type\":\"integer\"}}", ",\"params\":{\"n\":\"1\"}"));
  check(!string_as_integer.ok && string_as_integer.code == "PXL012",
        "params: JSON 字符串不能当 integer（PXL012）");
}

void test_asset_params_structural_values() {
  const auto with_assets = [](const std::string& assets) {
    DocSpec spec = solid(1, 1);
    spec.assets = assets;
    return document(spec);
  };
  const Outcome null_value = run(Files{{"entry.pxl", with_assets(
      "{\"a\":{\"kind\":\"pxl\",\"path\":\"nonexistent.pxl\",\"params\":{\"x\":null}}}")}});
  check(!null_value.ok && null_value.code == "PXL001"
            && null_value.detail.find("asset \"a\" 的 params 值 \"x\" 必须是常量或参引")
                   != std::string::npos,
        "asset params: null mapping value is PXL001 without loading the child");
  const Outcome array_value = run(Files{{"entry.pxl", with_assets(
      "{\"a\":{\"kind\":\"pxl\",\"path\":\"nonexistent.pxl\",\"params\":{\"!\":[]}}}")}});
  check(!array_value.ok && array_value.code == "PXL001"
            && array_value.detail.find("必须是常量或参引") != std::string::npos,
        "asset params: array mapping value is PXL001");
  const Outcome object_value = run(Files{{"entry.pxl", with_assets(
      "{\"a\":{\"kind\":\"pxl\",\"path\":\"nonexistent.pxl\",\"params\":{\"x\":{}}}}")}});
  check(!object_value.ok && object_value.code == "PXL001"
            && object_value.detail.find("必须是常量或参引") != std::string::npos,
        "asset params: object mapping value is PXL001");
  const Outcome scalar_value = run(Files{{"entry.pxl", with_assets(
      "{\"a\":{\"kind\":\"pxl\",\"path\":\"nonexistent.pxl\",\"params\":{\"n\":1}}}")}});
  check(scalar_value.ok, "asset params: scalar mapping value on an unused asset is legal");
  DocSpec referenced = solid(1, 1);
  referenced.params = "{\"n\":{\"type\":\"integer\",\"default\":1}}";
  referenced.assets =
      "{\"a\":{\"kind\":\"pxl\",\"path\":\"nonexistent.pxl\",\"params\":{\"n\":\"$n\"}}}";
  check(run(Files{{"entry.pxl", document(referenced)}}).ok,
        "asset params: parent reference mapping value on an unused asset is legal");
  const Outcome png_params = run(Files{{"entry.pxl", with_assets(
      "{\"a\":{\"kind\":\"png\",\"path\":\"a.png\",\"params\":{\"n\":1}}}")}});
  check(!png_params.ok && png_params.code == "PXL001"
            && png_params.detail.find("不得有") != std::string::npos,
        "asset params: kind=png with params is still PXL001");
  const Outcome selected = run(Files{{"entry.pxl", stamp_entry(
      1, 1, "\"asset\":\"a\",\"x\":0,\"y\":0",
      "{\"a\":{\"kind\":\"pxl\",\"path\":\"nonexistent.pxl\",\"params\":{\"x\":null}}}")}});
  check(!selected.ok && selected.code == "PXL001",
        "asset params: selected child with invalid mapping fails PXL001 before resolution");
}

void test_token_code_point_diagnostic() {
  DocSpec supplementary = solid(1, 1);
  supplementary.ops =
      "[{\"op\":\"grid\",\"x\":0,\"y\":0,\"grid\":[\"\xF0\x90\x80\xB0\"]}]";
  const Outcome high = run(Files{{"entry.pxl", document(supplementary)}});
  check(!high.ok && high.code == "PXL001" && high.detail.find("U+10030") != std::string::npos,
        "token: supplementary code point prints as U+10030");
  DocSpec bmp = solid(1, 1);
  bmp.ops = "[{\"op\":\"grid\",\"x\":0,\"y\":0,\"grid\":[\"\xC3\xA9\"]}]";
  const Outcome low = run(Files{{"entry.pxl", document(bmp)}});
  check(!low.ok && low.code == "PXL001" && low.detail.find("U+00E9") != std::string::npos,
        "token: BMP code point keeps at least four hex digits");
}

void test_subdoc_missing_param_names_asset() {
  DocSpec tile = solid(1, 1);
  tile.params = R"({"n":{"type":"integer"}})";
  tile.ops = R"([{"op":"fill","slot":1}])";
  DocSpec entry = solid(1, 1);
  entry.ops = R"([{"op":"stamp","asset":"blue","x":0,"y":0},
                 {"op":"stamp","asset":"red","x":0,"y":0}])";
  entry.assets = R"({"blue":{"kind":"pxl","path":"tile.pxl"},
                    "red":{"kind":"pxl","path":"tile.pxl","params":{"n":1}}})";
  Files files = {{"entry.pxl", document(entry)}, {"tile.pxl", document(tile)}};
  Outcome out = run(files);
  check(!out.ok && out.code == "PXL012"
            && out.detail.find("assets.blue.params.n") != std::string::npos,
        "subdoc: missing required param locates the asset declaration");
  check(has_chain(out.detail, "entry.pxl -> tile.pxl"),
        "subdoc: missing required param keeps the reference chain");

  entry.assets = R"({"blue":{"kind":"pxl","path":"tile.pxl","params":{"n":1}},
                    "red":{"kind":"pxl","path":"tile.pxl"}})";
  files["entry.pxl"] = document(entry);
  out = run(files);
  check(!out.ok && out.code == "PXL012"
            && out.detail.find("assets.red.params.n") != std::string::npos,
        "subdoc: swapped asset reports its own declaration");
  check(has_chain(out.detail, "entry.pxl -> tile.pxl"),
        "subdoc: swapped asset keeps the reference chain");
}

void test_forwarded_source_type_is_checked() {
  DocSpec leaf = solid(1, 1);
  DocSpec child = solid(1, 1);
  child.params = "{\"k\":{\"type\":\"asset\"}}";
  child.assets = "{\"x\":{\"kind\":\"pxl\",\"path\":\"leaf.pxl\"},"
                 "\"s\":{\"kind\":\"pxl\",\"path\":\"leaf.pxl\"}}";
  child.ops = "[{\"op\":\"stamp\",\"asset\":\"$k\",\"x\":0,\"y\":0}]";
  DocSpec entry = solid(1, 1);
  entry.palette = "[\"FFFFFFFF\",\"FF0000FF\"]";
  entry.sprites = "{\"s\":[\"1\"]}";
  entry.params = "{\"p\":{\"type\":\"sprite\"}}";
  entry.assets = "{\"c\":{\"kind\":\"pxl\",\"path\":\"child.pxl\",\"params\":{\"k\":\"$p\"}}}";
  entry.ops = "[{\"op\":\"stamp\",\"asset\":\"c\",\"x\":0,\"y\":0}]";
  const Files files = {{"entry.pxl", document(entry)},
                       {"child.pxl", document(child)},
                       {"leaf.pxl", document(leaf)}};
  const Outcome out = run(files, "entry.pxl", std::map<std::string, std::string>{{"p", "s"}});
  check(!out.ok && out.code == "PXL012", "forward: sprite 转发给 asset 参数是 PXL012");
  check(out.detail.find("来源类型 sprite 与声明的 asset 不符") != std::string::npos,
        "forward: 消息指出来源类型与声明不符");
}

void test_forwarding_priority_and_warm_origin() {
  DocSpec parent = solid(1, 1);
  parent.sprites = R"({"s":["0"]})";
  parent.params = R"({"p":{"type":"sprite","default":"s"}})";
  parent.ops = R"([{"op":"stamp","asset":"direct","x":0,"y":0},
                   {"op":"stamp","asset":"forward","x":0,"y":0}])";
  parent.assets = R"({"direct":{"kind":"pxl","path":"child.pxl","params":{"z":"s"}},
                      "forward":{"kind":"pxl","path":"child.pxl","params":{"z":"$p"}}})";
  DocSpec child = solid(1, 1);
  child.params = R"({"z":{"type":"asset"}})";
  child.assets = R"({"s":{"kind":"pxl","path":"leaf.pxl"}})";
  child.ops = R"([{"op":"stamp","asset":"$z","x":0,"y":0}])";
  Files files = {{"entry.pxl", document(parent)}, {"child.pxl", document(child)},
                 {"leaf.pxl", document(solid(1, 1))}};
  Outcome out = run(files);
  check(out.code == "PXL012" && out.detail.find("来源类型 sprite") != std::string::npos,
        "forward: an exact raw cache hit must still check the new source type");

  parent.ops = R"([{"op":"stamp","asset":"forward","x":0,"y":0}])";
  files["entry.pxl"] = document(parent);
  child.params = R"({"z":{"type":"asset"},"a":{"type":"integer"}})";
  files["child.pxl"] = document(child);
  out = run(files);
  check(out.code == "PXL012" && out.detail.find("缺少必需参数") == 0,
        "forward: earlier missing name wins over later source mismatch");

  child.params = R"({"z":{"type":"integer"}})";
  files["child.pxl"] = document(child);
  out = run(files);
  check(out.code == "PXL012" && out.detail.find("默认值必须是整数") != std::string::npos,
        "forward: JSON type wins over source type for the same name");
}

void test_entry_path_normalization() {
  const Files files = {{"entry.pxl", document(solid(1, 1))}};
  const Outcome out = run(files, "unused/../entry.pxl");
  check(out.ok && out.compiled.dependencies.at(0).logical_path == "entry.pxl",
        "entry: normalize before resolving and recording the manifest");
  class NoReadResolver : public texel::MemoryResolver {
   public:
    texel::ResolveResult resolve(const std::string&, const std::string&) const override {
      check(false, "entry: an invalid path must not reach the resolver");
      return texel::ResolveResult::ok("");
    }
  } resolver;
  const std::string invalid = "../entry.pxl";
  const Outcome text = compile_with(resolver, invalid);
  check(text.code == "PXL008" && has_chain(text.detail, invalid),
        "entry: reject escaping the root with the original name in the chain");
  try {
    texel::session_compile_typed(invalid, resolver, {});
    check(false, "typed entry: reject escaping the root");
  } catch (const texel::PxlException& failure) {
    check(failure.error.code == "PXL008" && has_chain(failure.error.detail, invalid),
          "typed entry: reject escaping the root with the original name in the chain");
  }
  check(run(files, "Entry.pxl").code == "PXL008", "entry: reject illegal characters");
}

// ---------------------------------------------------------------- 会话预算

std::string part_name(int index) {
  return "a" + std::string(index < 10 ? "0" : "") + std::to_string(index);
}

Files depth_chain(int documents) {
  Files files;
  for (int index = 1; index < documents; ++index) {
    DocSpec spec = solid(1, 1);
    if (index + 1 < documents) {
      spec.ops = "[{\"op\":\"stamp\",\"asset\":\"next\",\"x\":0,\"y\":0}]";
      spec.assets = "{\"next\":{\"kind\":\"pxl\",\"path\":\"" + part_name(index + 1) + ".pxl\"}}";
    }
    files["parts/" + part_name(index) + ".pxl"] = document(spec);
  }
  files["entry.pxl"] = stamp_entry(1, 1, "\"asset\":\"next\",\"x\":0,\"y\":0",
                                   "{\"next\":{\"kind\":\"pxl\",\"path\":\"parts/a01.pxl\"}}");
  return files;
}

void test_reference_depth_budget() {
  const Outcome ok = run(depth_chain(64));
  check(ok.ok, "depth: 64 篇的链合法");
  const Outcome deep = run(depth_chain(65));
  check(!deep.ok && deep.code == "PXL011", "depth: 65 篇的链是 PXL011");
  check(deep.detail.find("引用深度") != std::string::npos, "depth: 消息点出引用深度");
}

void test_global_raster_budget_counts_every_stamp() {
  // 单个文档恰好 2^22 面积与 2^22 光栅工作（都不越界）；同一素材被 stamp 4 次则累计越界。
  DocSpec child = solid(2048, 2048);
  DocSpec entry = solid(2048, 2048);
  entry.assets = "{\"a\":{\"kind\":\"pxl\",\"path\":\"child.pxl\"}}";
  std::string ops = "[";
  for (int index = 0; index < 4; ++index) {
    if (index != 0) ops += ",";
    ops += "{\"op\":\"stamp\",\"asset\":\"a\",\"x\":0,\"y\":0}";
  }
  ops += "]";
  entry.ops = ops;
  const Files files = {{"entry.pxl", document(entry)}, {"child.pxl", document(child)}};
  const Outcome out = run(files);
  check(!out.ok && out.code == "PXL011", "raster: 四次 stamp 的累计写入面积越界是 PXL011");
  check(out.detail.find("全局光栅工作") != std::string::npos, "raster: 消息点出全局光栅项");
  entry.ops = "[{\"op\":\"stamp\",\"asset\":\"a\",\"x\":0,\"y\":0},"
              "{\"op\":\"stamp\",\"asset\":\"a\",\"x\":0,\"y\":0}]";
  const Outcome below = run(Files{{"entry.pxl", document(entry)}, {"child.pxl", document(child)}});
  check(below.ok, "raster: 两次 stamp 未越界，应编译成功");
}

void test_png_target_repeats_current_document_in_chain() {
  const Files files = {{"entry.pxl",
      stamp_entry(1, 1, "\"asset\":\"img\",\"x\":0,\"y\":0",
                   R"({"img":{"kind":"png","path":"entry.pxl"}})")}};
  const Outcome out = run(files);
  check(out.code == "PXL009" && has_chain(out.detail, "entry.pxl -> entry.pxl"),
        "PNG declaration targeting current PXL still adds a chain hop");
}

void test_reference_syntax_precedes_invalid_symbol_default() {
  DocSpec spec;
  spec.params = R"({"a":{"type":"asset","default":"missing"}})";
  const Outcome invalid_default = run({{"entry.pxl", document(spec)}});
  check(invalid_default.code == "PXL012" && invalid_default.detail.find("default") != std::string::npos,
        "invalid symbol default retains its diagnostic");
  std::string invalid_reference = document(spec);
  const std::string width = R"("width":1)";
  invalid_reference.replace(invalid_reference.find(width), width.size(), R"("width":"$a")");
  const Outcome both = run({{"entry.pxl", invalid_reference}});
  check(both.code == "PXL012" && both.detail.find("width") != std::string::npos,
        "reference in width is reported before the invalid symbol default");
}

void test_param_phase_priority() {
  // 阶段 P（§11.2 行 3）的白名单外参引必须先于阶段 4 的 params 名字/成员集合检查。
  const std::string width = R"("width":1)";
  auto with_width_reference = [&width](const std::string& source) {
    std::string doc = source;
    doc.replace(doc.find(width), width.size(), R"("width":"$n")");
    return doc;
  };
  DocSpec control;
  control.params = R"({"n":{"type":"integer","default":1}})";
  check(run({{"entry.pxl", document(control)}}).ok,
        "param priority: valid control compiles");

  DocSpec bad_name;
  bad_name.params = R"({"B":{"type":"integer","default":1}})";
  const Outcome name_only = run({{"entry.pxl", document(bad_name)}});
  check(name_only.code == "PXL001", "param priority: invalid param name alone is PXL001");

  const Outcome ref_only = run({{"entry.pxl", with_width_reference(document(control))}});
  check(ref_only.code == "PXL012"
        && ref_only.detail.find("参引 $n 出现在不允许的位置") != std::string::npos,
        "param priority: forbidden width reference is PXL012");

  DocSpec both;
  both.params = R"({"n":{"type":"integer","default":1},"B":{"type":"integer","default":1}})";
  const Outcome both_out = run({{"entry.pxl", with_width_reference(document(both))}});
  check(both_out.code == "PXL012"
        && both_out.detail.find("参引 $n 出现在不允许的位置") != std::string::npos,
        "param priority: stage P reference precedes invalid param name");

  DocSpec extra_member;
  extra_member.params = R"({"n":{"type":"integer","default":1,"required":true}})";
  const Outcome extra_out = run({{"entry.pxl", with_width_reference(document(extra_member))}});
  check(extra_out.code == "PXL012"
        && extra_out.detail.find("参引 $n 出现在不允许的位置") != std::string::npos,
        "param priority: stage P reference precedes unexpected param member");

  // 只有形状合法的声明才参与缺失必需绑定的 PXL012 检查（§6.3）：形状非法的声明即使
  // 没有 default 也不触发「缺少必需参数」，留给阶段 4 的 PXL001。
  DocSpec malformed_name_no_default;
  malformed_name_no_default.params = R"({"B":{"type":"integer"}})";
  const Outcome malformed_name_out = run({{"entry.pxl", document(malformed_name_no_default)}});
  check(malformed_name_out.code == "PXL001"
        && malformed_name_out.detail.find("缺少必需参数") == std::string::npos,
        "param priority: malformed name without default is PXL001, not missing-required PXL012");

  DocSpec malformed_extra_no_default;
  malformed_extra_no_default.params = R"({"n":{"type":"integer","extra":1}})";
  const Outcome malformed_extra_out = run({{"entry.pxl", document(malformed_extra_no_default)}});
  check(malformed_extra_out.code == "PXL001"
        && malformed_extra_out.detail.find("缺少必需参数") == std::string::npos,
        "param priority: extra member without default is PXL001, not missing-required PXL012");

  // 多成员声明带 default 且被白名单位置的 slot "$n" 引用：阶段 P 正常绑定/替换，
  // 阶段 4 再拒绝 unexpected member -> PXL001。
  DocSpec extra_with_default_bound;
  extra_with_default_bound.params = R"({"n":{"type":"integer","default":1,"extra":1}})";
  extra_with_default_bound.ops = R"([{"op":"fill","slot":"$n"}])";
  const Outcome extra_bound_out = run({{"entry.pxl", document(extra_with_default_bound)}});
  check(extra_bound_out.code == "PXL001"
        && extra_bound_out.detail.find("extra") != std::string::npos,
        "param priority: bound extra-member declaration reaches phase 4 and is PXL001");

  DocSpec extra_with_default_unused;
  extra_with_default_unused.params = R"({"n":{"type":"integer","default":1,"extra":1}})";
  const Outcome extra_unused_out = run({{"entry.pxl", document(extra_with_default_unused)}});
  check(extra_unused_out.code == "PXL001",
        "param priority: unused extra-member declaration with default is PXL001");

  // 形状非法的 a 被跳过必需绑定检查；形状合法却无 default 且无绑定的 z 是真正的
  // 缺必需参数，阶段 P 必须报 PXL012 并点名 z（先于阶段 4 对 a 的 PXL001）。
  DocSpec missing_over_malformed;
  missing_over_malformed.params = R"({"a":{"type":"integer","extra":1},"z":{"type":"integer"}})";
  const Outcome missing_over_malformed_out =
      run({{"entry.pxl", document(missing_over_malformed)}});
  check(missing_over_malformed_out.code == "PXL012"
        && missing_over_malformed_out.detail.find("缺少必需参数") != std::string::npos
        && missing_over_malformed_out.detail.find("z") != std::string::npos,
        "param priority: missing required z is PXL012 naming z despite malformed a");
}

std::string many_params_json(int count, const std::string& last_entry) {
  std::string out = "{";
  for (int index = 0; index < count; ++index) {
    if (index != 0) out += ",";
    const std::string name = "p" + std::to_string(index);
    if (index == count - 1 && !last_entry.empty()) {
      out += "\"" + name + "\":" + last_entry;
    } else {
      out += "\"" + name + "\":{\"type\":\"integer\",\"default\":0}";
    }
  }
  return out + "}";
}

void test_phase_p_consistency_matrix() {
  const std::string width = R"("width":1)";
  const auto with_width_reference = [&width](const std::string& source) {
    std::string doc = source;
    doc.replace(doc.find(width), width.size(), R"("width":"$n")");
    return doc;
  };

  // params 必须是对象（null / 数组），且先于任何参引扫描报 PXL001。
  for (const char* shape : {"null", "[]"}) {
    DocSpec spec = solid(1, 1);
    spec.params = shape;
    const Outcome out = run({{"entry.pxl", with_width_reference(document(spec))}});
    check(out.code == "PXL001", "phase P: non-object params precedes width reference");
  }

  // 阶段 P 的参引/默认值错误不能被非法参数名抢占。
  const std::string mixed_params =
      R"({"n":{"type":"integer","default":1},"B":{"type":"integer","default":1}})";
  {
    DocSpec spec = solid(1, 1);
    spec.params = mixed_params;
    spec.palette = R"(["$Invalid"])";
    const Outcome out = run({{"entry.pxl", document(spec)}});
    check(out.code == "PXL012", "phase P: invalid palette reference name with invalid param name");
  }
  {
    DocSpec spec = solid(1, 1);
    spec.params = mixed_params;
    spec.palette = R"(["$foo"])";
    const Outcome out = run({{"entry.pxl", document(spec)}});
    check(out.code == "PXL012", "phase P: undeclared palette reference with invalid param name");
  }
  {
    DocSpec spec = solid(1, 1);
    spec.params = R"({"B":{"type":"integer","default":1},"r":{"type":"integer"}})";
    const Outcome out = run({{"entry.pxl", document(spec)}});
    check(out.code == "PXL012", "phase P: missing required binding beats invalid param name");
  }
  for (const char* params : {
           R"({"B":{"type":"integer","default":1},"bad":{"type":"integer","default":true}})",
           R"({"bad":{"type":"integer","default":true},"B":{"type":"integer","default":1}})"}) {
    DocSpec spec = solid(1, 1);
    spec.params = params;
    const Outcome out = run({{"entry.pxl", document(spec)}});
    check(out.code == "PXL012", "phase P: invalid default beats invalid param name in both orders");
  }
  {
    DocSpec spec = solid(1, 1);
    spec.params = R"({"B":{"type":"integer","default":1}})";
    const Outcome out = run({{"entry.pxl", document(spec)}});
    check(out.code == "PXL001", "phase P: invalid param name alone is PXL001");
  }
  {
    DocSpec spec = solid(1, 1);
    spec.params = R"({"n":{"type":"integer","default":1}})";
    const Outcome out = run({{"entry.pxl", with_width_reference(document(spec))}});
    check(out.code == "PXL012", "phase P: forbidden-position reference alone is PXL012");
  }

  // 声明数上限（PXL002）排在阶段 3/4/5 之后：缺 type / 默认值类型错都要先报出来。
  for (const int count : {256, 257}) {
    DocSpec valid = solid(1, 1);
    valid.params = many_params_json(count, "");
    const Outcome out = run({{"entry.pxl", document(valid)}});
    if (count == 256) {
      check(out.ok, "phase P: 256 valid params compile");
    } else {
      check(out.code == "PXL002", "phase P: 257 valid params hit declaration limit");
    }
    DocSpec missing_type = solid(1, 1);
    missing_type.params = many_params_json(count, R"({"default":0})");
    check(run({{"entry.pxl", document(missing_type)}}).code == "PXL001",
          "phase P: missing type at " + std::to_string(count)
              + " declarations is PXL001 before PXL002");
    DocSpec bad_default = solid(1, 1);
    bad_default.params = many_params_json(count, R"({"type":"integer","default":true})");
    check(run({{"entry.pxl", document(bad_default)}}).code == "PXL012",
          "phase P: bad default at " + std::to_string(count)
              + " declarations is PXL012 before PXL002");
  }
  check(run({{"entry.pxl", document(solid(1, 1))}}).ok, "phase P: valid control compiles");

  {
    DocSpec many_assets = solid(1, 1);
    std::string assets = "{";
    for (int index = 0; index < 4097; ++index) {
      if (index != 0) assets += ",";
      const std::string name = "a" + std::to_string(index);
      assets += "\"" + name + "\":{\"kind\":\"pxl\",\"path\":\"unused"
          + std::to_string(index) + ".pxl\"}";
    }
    assets += "}";
    many_assets.assets = assets;
    check(run({{"entry.pxl", document(many_assets)}}).code == "PXL002",
          "phase P: 4097 unused assets hit the declaration limit");
  }
}

// 一份用 $p 绑定到名字的 stamp 文档：name 同时出现在 params 默认值与 sprites 键里。
std::string sprite_stamp_document(const std::string& name, int op_count) {
  std::string ops = "[";
  for (int index = 0; index < op_count; ++index) {
    if (index != 0) ops += ",";
    ops += "{\"op\":\"stamp\",\"sprite\":\"$p\",\"x\":0,\"y\":0}";
  }
  ops += "]";
  DocSpec spec;
  spec.params = "{\"p\":{\"type\":\"sprite\",\"default\":\"" + name + "\"}}";
  spec.sprites = "{\"" + name + "\":[\"0\"]}";
  spec.ops = ops;
  return document(spec);
}

void test_long_sprite_name_cleanup() {
  const std::string long_name = "s" + std::string(1024 * 1024 - 1, 'a');
  const std::string short_name = "s" + std::string(1024 - 1, 'a');
  // 功能：1 MiB 的 sprite 名被 32768 条 stamp 共享（全部 32768 条 op 在单层上限内），
  // 清理未被引用的 sprite 时不得丢掉被引用的那一条。
  const std::string long_doc = sprite_stamp_document(long_name, texel::kMaxOpsPerLayer);
  check(long_doc.size() < static_cast<std::size_t>(texel::kMaxDocBytes),
        "long sprite name fixture fits under 64 MiB");
  const Outcome out = run({{"entry.pxl", long_doc}}, "entry.pxl",
                          std::map<std::string, std::string>{{"p", long_name}});
  if (!out.ok) {
    std::printf("long sprite name fixture rejected: %s %s\n", out.code.c_str(),
                out.detail.c_str());
  }
  check(out.ok, "long sprite name: 1 MiB name with 32768 stamps compiles");
  if (out.ok) {
    check(out.compiled.raster.width == 1 && out.compiled.raster.height == 1,
          "long sprite name: canvas stays 1x1");
    check(channel(out.compiled.raster, 0, 0, 0) == 0xFF
              && channel(out.compiled.raster, 0, 0, 1) == 0x00
              && channel(out.compiled.raster, 0, 0, 2) == 0x00
              && channel(out.compiled.raster, 0, 0, 3) == 0xFF,
          "long sprite name: stamp writes 0xFF0000FF");
  }
  // 时序：清理按共享行数据指针判引用，不再逐条复制/比较 1 MiB 名。
  const auto measure = [](const std::string& name) {
    const std::string doc = sprite_stamp_document(name, texel::kMaxOpsPerLayer);
    texel::MemoryResolver resolver;
    resolver.add("entry.pxl", doc);
    const std::map<std::string, std::string> bindings = {{"p", name}};
    const auto begin = std::chrono::steady_clock::now();
    const Outcome compiled = compile_with(resolver, "entry.pxl", bindings);
    const auto end = std::chrono::steady_clock::now();
    if (!compiled.ok) {
      std::printf("timed compile rejected: %s %s\n", compiled.code.c_str(),
                  compiled.detail.c_str());
    }
    check(compiled.ok, "timing: fixture compiles");
    return std::chrono::duration<double, std::milli>(end - begin).count();
  };
  const double long_ms = measure(long_name);
  const double short_ms = measure(short_name);
  std::printf("long sprite name compile: 1 MiB name %.1f ms, 1 KiB name %.1f ms\n",
              long_ms, short_ms);
  // 阈值只对优化构建成立：MSVC Debug 下同一份 1 MiB 名文档要 5 s 以上（编译/像素断言已在上方通过），
  // 无条件断言会让 Debug 的 CTest 误红。Debug 仍打印耗时供人观察。
#ifdef NDEBUG
  check(long_ms < 2000.0, "timing: 1 MiB sprite name compiles under 2 seconds");
#endif
}

void test_node_budget_counts_distinct_bindings() {
  DocSpec child = solid(1, 1);
  child.params = "{\"k\":{\"type\":\"integer\"}}";
  child.ops = "[{\"op\":\"pixel\",\"x\":0,\"y\":0,\"slot\":1}]";
  DocSpec entry = solid(1, 1);
  std::string ops = "[";
  std::string assets = "{";
  // 声明数上限是 4096，所以用 4096 个 asset 名 × 同一路径的不同绑定 = 4097 个渲染节点。
  for (int index = 0; index < 4096; ++index) {
    const std::string name = "a" + std::to_string(index);
    if (index != 0) {
      ops += ",";
      assets += ",";
    }
    ops += "{\"op\":\"stamp\",\"asset\":\"" + name + "\",\"x\":0,\"y\":0}";
    assets += "\"" + name + "\":{\"kind\":\"pxl\",\"path\":\"child.pxl\",\"params\":{\"k\":"
        + std::to_string(index) + "}}";
  }
  // Remove one stamp and declaration to test the exact limit.
  const auto last_op = ops.rfind(",{");
  const auto last_asset = assets.rfind(",\"a");
  const std::string boundary_ops = ops.substr(0, last_op) + "]";
  const std::string boundary_assets = assets.substr(0, last_asset) + "}";
  ops += "]";
  assets += "}";
  entry.ops = ops;
  entry.assets = assets;
  const Files files = {{"entry.pxl", document(entry)}, {"child.pxl", document(child)}};
  const Outcome out = run(files);
  check(!out.ok && out.code == "PXL011", "nodes: 唯一渲染节点数越界是 PXL011");
  check(out.detail.find("唯一渲染节点数") != std::string::npos,
        "nodes: 不同绑定算不同节点（4097 个）");

  // Replace the binding for 1 with -0. Reusing the 0 node now fits the 4096-node budget.
  DocSpec rebound = entry;
  const std::string one = R"("k":1})";
  rebound.assets.replace(rebound.assets.find(one), one.size(), R"("k":-0})");
  const Outcome reused = run(Files{{"entry.pxl", document(rebound)}, {"child.pxl", document(child)}});
  check(reused.ok, "nodes: -0 reuses the 0 render node");

  entry.ops = boundary_ops;
  entry.assets = boundary_assets;
  check(run({{"entry.pxl", document(entry)}, {"child.pxl", document(child)}}).ok,
        "nodes: exactly 4096 nodes are allowed");

  // z sorts after a* and is the first node beyond the limit.
  entry.ops.pop_back();
  entry.assets.pop_back();
  entry.ops += R"(,{"op":"stamp","asset":"z","x":0,"y":0}])";
  entry.assets += R"(,"z":{"kind":"pxl","path":"branch.pxl"}})";
  const auto branch = [](const std::string& path) {
    return stamp_entry(1, 1, R"("asset":"dep","x":0,"y":0)",
                       R"({"dep":{"kind":"pxl","path":")" + path + R"("}})");
  };
  Files after_limit = {{"entry.pxl", document(entry)}, {"child.pxl", document(child)},
                       {"branch.pxl", branch("missing.pxl")}};
  const Outcome missing = run(after_limit);
  check(missing.code == "PXL009"
            && has_chain(missing.detail, "entry.pxl -> branch.pxl -> missing.pxl"),
        "nodes: R2 dependency checks continue beyond the node budget");
  after_limit["branch.pxl"] = branch("entry.pxl");
  check(run(after_limit).code == "PXL010", "nodes: cycles still take priority over the node budget");

  class DiagnosticResolver : public texel::MemoryResolver {
   public:
    texel::ResolveResult resolve_png_for_diagnostics(const std::string& path) const override {
      ++diagnostic_reads;
      return texel::AssetResolver::resolve_png_for_diagnostics(path);
    }

    mutable int diagnostic_reads = 0;
  } resolver;
  resolver.add("entry.pxl", after_limit.at("entry.pxl"));
  resolver.add("child.pxl", after_limit.at("child.pxl"));
  resolver.add("branch.pxl", stamp_entry(1, 1, R"("asset":"img","x":0,"y":0)",
                                        R"({"img":{"kind":"png","path":"img.png"}})"));
  resolver.add("img.png", "\x89PNG\r\n\x1a\n");  // Signature only: invalid before the limit.
  const Outcome png = compile_with(resolver);
  check(png.code == "PXL011" && resolver.diagnostic_reads == 1,
        "nodes: PNGs after the node budget use the signature-only resolver");

  // A different asset alias to the same completed branch should not read its PNG again.
  entry.ops = boundary_ops.substr(0, boundary_ops.rfind(",{"));
  entry.assets = boundary_assets.substr(0, boundary_assets.rfind(",\"a"));
  entry.ops += R"(,{"op":"stamp","asset":"z","x":0,"y":0},{"op":"stamp","asset":"zz","x":0,"y":0}])";
  entry.assets += R"(,"z":{"kind":"pxl","path":"wrapper.pxl"},"zz":{"kind":"pxl","path":"branch.pxl"}})";
  resolver.add("entry.pxl", document(entry));
  resolver.add("wrapper.pxl", branch("branch.pxl"));
  resolver.diagnostic_reads = 0;
  check(compile_with(resolver).code == "PXL011" && resolver.diagnostic_reads == 1,
        "nodes: reuse a successful diagnostic subtree on another reference chain");
}

}  // namespace

int main() {
  test_single_pxl_stamp();
  test_reused_stamp_dedupes_manifest();
  test_distinct_bindings_are_distinct_nodes();
  test_self_cycle_reports_chain();
  test_two_document_cycle();
  test_missing_dependency();
  test_pxl_declared_png_payload();
  test_empty_document_is_pxl001();
  test_png_asset_stamp();
  test_png_asset_not_png();
  test_png_asset_structure_invalid();
  test_typed_binding_type_mismatch();
  test_asset_params_structural_values();
  test_token_code_point_diagnostic();
  test_subdoc_missing_param_names_asset();
  test_forwarded_source_type_is_checked();
  test_forwarding_priority_and_warm_origin();
  test_entry_path_normalization();
  test_reference_depth_budget();
  test_global_raster_budget_counts_every_stamp();
  test_node_budget_counts_distinct_bindings();
  test_png_target_repeats_current_document_in_chain();
  test_reference_syntax_precedes_invalid_symbol_default();
  test_param_phase_priority();
  test_phase_p_consistency_matrix();
  test_long_sprite_name_cleanup();
  if (g_failures != 0) {
    std::printf("%d graph checks failed\n", g_failures);
    return 1;
  }
  std::printf("graph checks passed\n");
  return 0;
}
