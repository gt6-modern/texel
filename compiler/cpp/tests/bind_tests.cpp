// 测试与探针两用（与 validator_probe 同形）：
//   bind_tests                       → 单元测试：§6 六步顺序 + 与参考实现的差分用例
//   bind_tests check <entry> --asset-root <dir> [--bind name=<JSON 词法>]...
//                                    [--bindings-json <file>]
//                                    → 探针：跑一遍绑定路径。成功打印 OK 退出 0，
//                                      失败打印 "<CODE>: <detail>" 退出 3。
//
// 探针**只**覆盖 §6 的参数与绑定路径：JSON 之前的字节上限、format/version 分派、
// 依赖图的读取都属于 loader（CLI 的集成面），不在本探针的判定范围内。
#include <cstddef>
#include <cstdio>
#include <map>
#include <string>
#include <utility>

#include "core/bind.h"
#include "core/error.h"
#include "core/text.h"
#include "core/json.h"
#include "core/syntax.h"
#include "core/validator.h"

namespace {

int failures = 0;

void check(bool condition, const std::string& name) {
  if (!condition) {
    std::fprintf(stderr, "FAIL %s\n", name.c_str());
    ++failures;
  }
}

void check_equal(const std::string& actual, const std::string& want, const std::string& name) {
  if (actual != want) {
    std::fprintf(stderr, "FAIL %s\n  want: %s\n  got : %s\n", name.c_str(), want.c_str(),
                 actual.c_str());
    ++failures;
  }
}

texel::JsonValue json(const std::string& text) { return texel::parse_json(text); }

texel::JsonValue text_value(std::string text) {
  texel::JsonValue out;
  out.kind = texel::JsonKind::kString;
  out.text = std::move(text);
  return out;
}

texel::JsonValue number_value(std::string lexeme) {
  texel::JsonValue out;
  out.kind = texel::JsonKind::kNumber;
  out.text = std::move(lexeme);
  return out;
}

using TypedBindings = std::map<std::string, texel::JsonValue>;
using TextBindings = std::map<std::string, std::string>;

TypedBindings typed(const std::string& name, const std::string& lexeme) {
  TypedBindings out;
  out.emplace(name, json(lexeme));
  return out;
}

TextBindings text(const std::string& name, const std::string& value) {
  TextBindings out;
  out.emplace(name, value);
  return out;
}

// 返回 "<CODE>|<detail>"；没有抛出时返回 "<none>"。
std::string typed_failure(const std::string& body, const TypedBindings& bindings) {
  try {
    const texel::JsonValue root = json(body);
    texel::bind_document_typed(body.size(), root, bindings, "");
  } catch (const texel::PxlException& failure) {
    return failure.error.code + "|" + failure.error.detail;
  }
  return "<none>";
}

std::string text_failure(const std::string& body, const TextBindings& bindings) {
  try {
    const texel::JsonValue root = json(body);
    texel::bind_document(body.size(), root, bindings, "");
  } catch (const texel::PxlException& failure) {
    return failure.error.code + "|" + failure.error.detail;
  }
  return "<none>";
}

texel::Doc bound(const std::string& body, const TextBindings& bindings) {
  const texel::JsonValue root = json(body);
  return texel::bind_document(body.size(), root, bindings, "");
}

// ------------------------------------------------------------ 探针

bool read_all(const char* path, std::string& out) {
  std::FILE* file = std::fopen(path, "rb");
  if (file == nullptr) return false;
  char buffer[65536];
  std::size_t read = 0;
  while ((read = std::fread(buffer, 1, sizeof(buffer), file)) > 0) out.append(buffer, read);
  const bool ok = std::ferror(file) == 0;
  std::fclose(file);
  return ok;
}

std::string join_path(const std::string& root, const std::string& entry) {
  if (root.empty()) return entry;
  if (root.back() == 47 || root.back() == 92) return root + entry;
  return root + "/" + entry;
}

// CLI 绑定的语义（= 参考实现 PxlCompiler.compile 的 Map<String,String>）：值是**文本**。
// 语料把值写成 JSON 词法，所以先按 JSON 解码再取文本：字符串取内容（去掉引号），
// 数字保留词法，布尔写成 true/false。走文本语义而不是强类型语义，是因为 §6.3 的
// “不做隐式转换”判据作用在**文本形式**上：40 位的规范整数必须能通过 bindings、
// 再由使用位置判域（PXL002），而不是在绑定阶段被当成类型不符（PXL012）。
std::string binding_text(const texel::JsonValue& value) {
  if (value.is_string()) return value.text;
  if (value.is_boolean()) return value.truth ? "true" : "false";
  return value.text;
}

TextBindings text_bindings_of(const TypedBindings& typed_bindings) {
  TextBindings out;
  for (const auto& entry : typed_bindings) out.emplace(entry.first, binding_text(entry.second));
  return out;
}

// bindings.json 的两种载体：{"targets":[{"name":…,"bindings":{…}}]} 与直接的名值表。
// 读取失败必须与"成功读到空对象"区分开：前者是探针没有按指示读取，后者才是空绑定。
// 返回 false 让调用方以非零状态退出，否则 `--bindings-json missing.json` 会静默报 OK。
bool load_bindings_json(const std::string& path, TypedBindings* out) {
  std::string bytes;
  if (!read_all(path.c_str(), bytes)) return false;
  const texel::JsonValue root = json(bytes);
  const texel::JsonValue* table = &root;
  const texel::JsonValue* targets = root.member("targets");
  if (targets != nullptr && targets->is_array() && !targets->items.empty()) {
    const texel::JsonValue* bindings = targets->items.front().member("bindings");
    if (bindings == nullptr || !bindings->is_object()) return true;
    table = bindings;
  }
  if (!table->is_object()) return true;
  for (const auto& entry : table->members) out->emplace(entry.first, entry.second);
  return true;
}

int probe(int argc, char** argv) {
  std::string entry;
  std::string asset_root;
  TextBindings bindings;
  // 参数里的 JSON 解析必须在**这里**就受保护：`--bind n=` 会解析空串并抛 PxlException，
  // 而 main 不捕获它，探针于是直接终止进程——既没输出单行诊断，也没按约定退出 3。
  // 格式错误的 --bindings-json 文件走同一条路径。
  try {
  for (int index = 2; index < argc; ++index) {
    const std::string argument = argv[index];
    const bool has_value = index + 1 < argc;
    if (argument == "--asset-root" && has_value) {
      asset_root = argv[++index];
    } else if (argument == "--bind" && has_value) {
      const std::string pair = argv[++index];
      const std::size_t equals = pair.find(0x3d);
      if (equals == std::string::npos) return 2;
      bindings[pair.substr(0, equals)] = binding_text(json(pair.substr(equals + 1)));
    } else if (argument == "--bindings-json" && has_value) {
      TypedBindings parsed;
      // 读不到指定的文件就是用法错误（退出 2）：否则探针会在没读绑定文件的情况下报 OK。
      if (!load_bindings_json(argv[++index], &parsed)) return 2;
      const TextBindings loaded = text_bindings_of(parsed);
      for (const auto& item : loaded) bindings[item.first] = item.second;
    } else if (entry.empty()) {
      entry = argument;
    } else {
      return 2;
    }
  }
  } catch (const texel::PxlException& failure) {
    const std::string line = texel::escape_line(texel::format_error(failure.error));
    std::fwrite(line.data(), 1, line.size(), stdout);
    std::fputc(10, stdout);
    return 3;
  }
  if (entry.empty()) {
    std::fprintf(stderr, "usage: bind_tests check <entry> --asset-root <dir> [--bind k=v]...\n");
    return 2;
  }
  std::string bytes;
  if (!read_all(join_path(asset_root, entry).c_str(), bytes)) {
    std::fprintf(stderr, "bind_tests: 读不到 %s\n", entry.c_str());
    return 2;
  }
  try {
    const texel::JsonValue root = json(bytes);
    texel::bind_document(bytes.size(), root, bindings, "");
  } catch (const texel::PxlException& failure) {
    // 诊断必须单行：detail 里可能含用户输入带来的换行或 U+2028/2029，
    // 不转义会让结果变成两行，破坏本探针「一行结果」的输出约定。
    const std::string line = texel::escape_line(texel::format_error(failure.error));
    std::fwrite(line.data(), 1, line.size(), stdout);
    std::fputc(10, stdout);
    return 3;
  }
  std::fputs("OK\n", stdout);
  return 0;
}

}  // namespace
// 测试夹具：只写变化的成员，其余取必然合法的值。
namespace {

std::string doc(const std::string& tail) {
  return std::string("{\"format\":\"PXL\",\"version\":1,\"width\":1,\"height\":1,\"encoding\":\"char\",\"palette\":[\"FF0000FF\"]") + tail + "}";
}

std::string doc_wide(const std::string& tail) {
  return std::string("{\"format\":\"PXL\",\"version\":1,\"width\":4,\"height\":4,\"encoding\":\"char\",\"palette\":[\"FF0000FF\",\"00FF00FF\"]") + tail + "}";
}

const std::string kFill = ",\"layers\":[{\"name\":\"b\",\"blend\":\"normal\",\"ops\":[{\"op\":\"fill\",\"slot\":1}]}]";
const std::string kSlotRef = ",\"layers\":[{\"name\":\"b\",\"blend\":\"normal\",\"ops\":[{\"op\":\"fill\",\"slot\":\"$n\"}]}]";
const std::string kStampFlip = ",\"sprites\":{\"s\":[\"1\"]},\"layers\":[{\"name\":\"b\",\"blend\":\"normal\",\"ops\":[{\"op\":\"stamp\",\"sprite\":\"s\",\"x\":0,\"y\":0,\"flipX\":\"$b\"}]}]";

// params 段 + fill 层。
std::string with_params(const std::string& params) { return doc(",\"params\":" + params + kFill); }

// 声明数上限的 encoding 守卫：声明数由骨架（encoding 恒为 char）数出来，能不能报必须回
// 真实 root 上判。参考实现 PxlCompiler.java:477 只在 validEncoding(root) 为真时才查计数，
// :1009 又把"缺失/非字符串"也算通过——只有"是字符串且取值非法"才让 PXL003 抢先。
std::string many_params(int count) {
  std::string out = ",\"params\":{";
  for (int index = 0; index < count; ++index) {
    if (index != 0) out.push_back(',');
    out += "\"p" + texel::syntax::number_text(index) + "\":{\"type\":\"integer\",\"default\":0}";
  }
  return out + "}";
}

std::string count_doc(int count, const std::string& encoding_member) {
  return std::string("{\"format\":\"PXL\",\"version\":1,\"width\":1,\"height\":1,") + encoding_member
      + ",\"palette\":[\"FF0000FF\"]" + many_params(count) + kFill + "}";
}

}  // namespace

int main(int argc, char** argv) {
  if (argc >= 2 && std::string(argv[1]) == "check") return probe(argc, argv);

  // ---------------- 1. 声明语法（阶段 P，PXL001） ----------------
  check_equal(text_failure(with_params("{\"Bad\":{\"type\":\"color\"}}"), {}), "PXL001|参数名不匹配 [a-z][a-z0-9_]{0,63}: \"Bad\"", "decl: bad param name");
  check_equal(text_failure(with_params("{\"c\":{\"type\":\"colour\"}}"), {}), "PXL001|参数 \"c\" 的 type 取值非法: colour", "decl: unknown type");
  check_equal(text_failure(with_params("{\"c\":{\"type\":\"color\",\"x\":1}}"), {}), "PXL001|参数 \"c\" 出现未定义字段: \"x\"", "decl: undefined field");
  check_equal(text_failure(with_params("{\"c\":{\"default\":\"00FF00FF\"}}"), {}), "PXL001|参数 \"c\" 缺少 \"type\"", "decl: missing type");
  check(text_failure(doc(",\"params\":[]"), {}).rfind("PXL001|", 0) == 0, "decl: params must be an object");

  // ---------------- 2. 参引语法与白名单位置（阶段 P，PXL012） ----------------
  check_equal(text_failure(doc(",\"layers\":[{\"name\":\"b\",\"blend\":\"normal\",\"ops\":[{\"op\":\"fill\",\"slot\":\"$Bad\"}]}]"), {}), "PXL012|参引不合法: $Bad", "reference: invalid name");
  check_equal(text_failure(doc_wide(",\"layers\":[{\"name\":\"b\",\"blend\":\"normal\",\"ops\":[{\"op\":\"pixel\",\"x\":\"$n\",\"y\":0,\"slot\":1}]}]"), {}), "PXL012|引用了未声明的参数: \"n\"", "reference: whitelisted but unbound");
  check_equal(text_failure(doc(",\"params\":{\"n\":{\"type\":\"integer\"}}," + std::string("\"layers\":[{\"name\":\"b\",\"blend\":\"normal\",\"ops\":[{\"op\":\"fill\",\"slot\":\"$n\",\"x\":\"$n\"}]}]")), {}), "PXL012|参引 $n 出现在不允许的位置: /layers/[0]/ops/[0]/x", "reference: fill has no x");

  // ---------------- 3. bindings 的存在 / 名字 / 类型（PXL012） ----------------
  check_equal(text_failure(with_params("{\"c\":{\"type\":\"color\"}}"), text("x", "FF0000FF")), "PXL012|绑定了未声明的参数: \"x\"", "bind: undeclared name");
  check_equal(text_failure(with_params("{\"c\":{\"type\":\"color\"}}"), {}), "PXL012|缺少必需参数: \"c\"", "bind: missing required");
  check_equal(text_failure(with_params("{\"c\":{\"type\":\"color\"}}"), text("c", "ff0000ff")), "PXL012|参数 \"c\" 的颜色必须是八位大写 RGBA 十六进制: ff0000ff", "bind: lowercase color");
  check_equal(text_failure(with_params("{\"n\":{\"type\":\"integer\"}}"), text("n", "01")), "PXL012|参数 \"n\" 的整数形式非法: 01", "bind: leading zero");
  check_equal(text_failure(with_params("{\"n\":{\"type\":\"integer\",\"default\":0}}"), text("n", "1e41")), "PXL012|参数 \"n\" 的整数形式非法: 1e41", "bind: exponential integer");
  check_equal(text_failure(with_params("{\"b\":{\"type\":\"boolean\"}}"), text("b", "TRUE")), "PXL012|参数 \"b\" 的布尔值只能是 true/false: TRUE", "bind: boolean form");
  check_equal(typed_failure(with_params("{\"n\":{\"type\":\"integer\"}}"), typed("n", "\"1\"")), "PXL012|参数 \"n\" 的默认值必须是整数", "bindTyped: string for integer");
  check_equal(typed_failure(with_params("{\"c\":{\"type\":\"color\"}}"), typed("c", "12345678")), "PXL012|参数 \"c\" 的默认值必须是八位大写十六进制", "bindTyped: number for color");
  check_equal(typed_failure(with_params("{\"c\":{\"type\":\"color\"}}"), typed("c", "null")), "PXL012|参数 \"c\" 的默认值必须是八位大写十六进制", "bindTyped: null for color");

  // ---------------- 4. 规范默认值校验 ----------------
  check_equal(text_failure(with_params("{\"c\":{\"type\":\"color\",\"default\":\"ff0000ff\"}}"), {}), "PXL012|参数 \"c\" 的默认值必须是八位大写十六进制", "default: color form");
  check_equal(text_failure(with_params("{\"n\":{\"type\":\"integer\",\"default\":1.5}}"), {}), "PXL012|参数 \"n\" 的整数形式非法: 1.5", "default: integrality");
  check_equal(text_failure(with_params("{\"b\":{\"type\":\"boolean\",\"default\":1}}"), {}), "PXL012|参数 \"b\" 的默认值必须是布尔", "default: boolean");
  check_equal(text_failure(with_params("{\"a\":{\"type\":\"asset\",\"default\":\"zz\"}}"), {}), "PXL012|参数 \"a\" 的 default 引用了未声明的 asset: zz", "default: symbol must be declared");

  // ---------------- 5. 替换（白名单位置与强类型字面量） ----------------
  {
    const std::string palette_ref = "{\"format\":\"PXL\",\"version\":1,\"width\":1,\"height\":1,\"encoding\":\"char\",\"params\":{\"c\":{\"type\":\"color\",\"default\":\"00FF00FF\"}},\"palette\":[\"$c\"]" + kFill + "}";
    const texel::Doc out = bound(palette_ref, {});
    check(out.palette.size() == 1 && out.palette[0][0] == 0 && out.palette[0][1] == 255 && out.palette[0][3] == 255, "substitute: palette default");
    check(out.tree != nullptr && out.tree->member("params") == nullptr, "substitute: params member dropped");
  }
  {
    const texel::Doc out = bound(doc(",\"params\":{\"n\":{\"type\":\"integer\"}}" + kSlotRef), text("n", "1"));
    check(out.layers.size() == 1 && !out.layers[0].ops.empty() && out.layers[0].ops[0].slot == 1, "substitute: integer into slot");
  }
  {
    const texel::Doc out = bound(doc_wide(",\"params\":{\"b\":{\"type\":\"boolean\"}}" + kStampFlip), text("b", "true"));
    check(out.layers.size() == 1 && !out.layers[0].ops.empty() && out.layers[0].ops[0].flip_x,
          "substitute: boolean into flipX");
  }

  {
    const std::string body = doc(",\"params\":{\"n\":{\"type\":\"integer\",\"default\":1}}" + kSlotRef);
    check(texel::parse_document(body).layers.at(0).ops.at(0).slot == 1,
          "parse: resolve a default before building the model");
    for (const auto& test : {std::make_pair("{}", "PXL012"),
                             std::make_pair("{\"n\":{\"type\":\"integer\",\"default\":5}}", "PXL005")}) {
      try {
        texel::parse_document(doc(",\"params\":" + std::string(test.first) + kSlotRef));
        check(false, "parse: must not return an unresolved or invalid slot");
      } catch (const texel::PxlException& error) {
        check_equal(error.error.code, test.second, "parse: reference error");
      }
    }
  }
  {
    const std::string body = R"({"format":"PXL","version":1,"encoding":"char","width":2,
      "height":1,"palette":["FF0000FF"],"params":{"x":{"type":"integer"}},
      "sprites":{"s":["0"]},"layers":[{"name":"b","blend":"normal","ops":[
      {"op":"grid","x":"$x","y":0,"grid":["0"]},{"op":"stamp","sprite":"s","x":2,"y":0}]}]})";
    const texel::JsonValue root = json(body);
    texel::RowCache cache;
    const auto first = texel::bind_document_typed(body.size(), root, typed("x", "0"), "", nullptr, &cache);
    const auto other = texel::bind_document_typed(body.size(), root, typed("x", "1"), "", nullptr, &cache);
    check(first.layers[0].ops[0].rows == other.layers[0].ops[0].rows
          && first.layers[0].ops[0].x == 0 && other.layers[0].ops[0].x == 1,
          "bindings: share grid rows while keeping distinct coordinates");
    check(first.sprites->at("s") == other.sprites->at("s"), "bindings: share sprite rows");
  }

  // ---------------- 6. 替换后对具体文档再校验（§6.5 第 6 步） ----------------
  check(text_failure(doc_wide(",\"params\":{\"n\":{\"type\":\"integer\"}}" + kSlotRef), text("n", "5")).rfind("PXL005|", 0) == 0, "revalidate: slot out of palette is PXL005");
  check(text_failure(doc_wide(",\"params\":{\"n\":{\"type\":\"integer\"}},\"layers\":[{\"name\":\"b\",\"blend\":\"normal\",\"ops\":[{\"op\":\"pixel\",\"x\":\"$n\",\"y\":0,\"slot\":1}]}]"), text("n", "10000000000000000000000000000000000000000")).rfind("PXL002|", 0) == 0, "revalidate: huge coordinate is PXL002");

  for (const std::string axis : {"x", "y"}) {
    const std::string mirror = R"({"op":"mirror","from":{"x":0,"y":0,"w":2048,"h":2048},"to":{)"
        + (axis == "x" ? std::string(R"("x":"$n","y":0)") : R"("x":0,"y":"$n")") + "}}";
    for (const int destination : {2048, 0}) {
      const std::string source = R"({"format":"PXL","version":1,"width":2048,"height":2048,)"
          R"("encoding":"char","palette":["FF0000FF"],"params":{"n":{"type":"integer","default":)"
          + std::to_string(destination) + R"(}},"layers":[{"name":"b","blend":"normal","ops":[)"
          R"({"op":"fill","slot":1},)" + mirror + "]}]}";
      const std::string result = text_failure(source, {});
      check(destination == 2048 ? result == "<none>" : result.rfind("PXL002|光栅工作", 0) == 0,
            "mirror: raster budget uses bound to." + axis + "=" + std::to_string(destination));
    }
  }

  // ---------------- 语料里的顺序与使用位置缺陷 ----------------
  check_equal(text_failure(doc(",\"params\":{\"n\":{\"type\":\"integer\",\"default\":0}},\"assets\":[]"), text("n", "bad")), "PXL012|参数 \"n\" 的整数形式非法: bad", "order: bad binding before malformed assets");
  check_equal(text_failure(doc(",\"params\":{\"c\":{\"type\":\"color\"}},\"assets\":[]"), {}), "PXL012|缺少必需参数: \"c\"", "order: required binding before malformed assets");
  check_equal(text_failure("[]", {}), "PXL001|顶层必须是 JSON 对象", "shape: top level must be an object");
  check_equal(text_failure(doc_wide(",\"params\":{\"p\":{\"type\":\"sprite\"}},\"sprites\":{\"s\":[\"1\"]},\"layers\":[{\"name\":\"b\",\"blend\":\"normal\",\"ops\":[{\"op\":\"stamp\",\"asset\":\"$p\",\"x\":0,\"y\":0}]}]"), text("p", "s")), "PXL012|参数 \"p\" 声明为 sprite，不能出现在需要 asset 的位置", "use site: sprite param in stamp.asset");
  check_equal(text_failure(with_params("{\"n\":{\"type\":\"integer\",\"default\":1}}"), {}), "<none>", "control: an unused default is legal");
  check_equal(text_failure(with_params("{\"n\":{\"type\":\"integer\",\"default\":9223372036854775808}}"),
                           {}), "<none>", "default: unused canonical integer beyond int64 is legal");

  check_equal(text_failure(with_params("{\"a\":{\"type\":\"asset\",\"default\":\"z\"}}"), text("a", "w")), "PXL012|参数 \"a\" 的 default 引用了未声明的 asset: z", "symbol default: precedes the binding it would have been checked against");
  check_equal(text_failure("{\"format\":\"PXL\",\"version\":1,\"width\":1,\"height\":1,\"encoding\":\"char\",\"palette\":[\"FF0000FF\"],\"params\":{\"a\":{\"type\":\"asset\",\"default\":\"z\"}},\"assets\":{\"z\":{\"kind\":\"pxl\",\"path\":\"z.pxl\"}}" + kFill + "}", text("a", "w")), "PXL012|参数 \"a\" 的绑定引用了未声明的 asset: w", "symbol value: bound asset must be declared");
  check_equal(text_failure(doc_wide(",\"params\":{\"b\":{\"type\":\"boolean\",\"default\":true}},\"layers\":[{\"name\":\"b\",\"blend\":\"normal\",\"ops\":[{\"op\":\"mirror\",\"from\":{\"x\":0,\"y\":0,\"w\":4,\"h\":4},\"to\":{\"x\":0,\"y\":0},\"flipX\":\"$b\"}]}]"), {}), "PXL012|参引出现在白名单之外的字段: \"flipX\"", "mirror flipX: allowed by the scan table, rejected by substitution");

  // ---------------- 声明数上限的 encoding 守卫（PxlCompiler.java:477 / :1009） ----------------
  check_equal(text_failure(count_doc(300, "\"encoding\":\"nope\""), {}), "PXL003|encoding 取值非法: nope", "counts: illegal encoding text wins over the declaration-count limit");
  // 非字符串的 encoding 属阶段 3 的类型错（PXL001），比阶段 6 的声明数上限更早；
  // 此前那条断言期望 PXL002，记录的是"上限被 bind.cpp 提前抛"的旧行为（已删）。
  check_equal(text_failure(count_doc(300, "\"encoding\":5"), {}), "PXL001|encoding 必须是字符串", "counts: non-string encoding is a stage-3 type error, ahead of the limit");
  check_equal(text_failure(count_doc(257, "\"encoding\":\"char\""), {}), "PXL002|params 声明数 257 超过上限 256", "counts: 257 declarations with a legal encoding");

  // ---------------- 身份文本（§9.2） ----------------
  {
    TypedBindings canonical;
    canonical.emplace("b", number_value("-0"));
    canonical.emplace("a", number_value("5"));
    canonical.emplace("c", text_value("FF0000FF"));
    check_equal(texel::canonical_bindings_key(canonical), "a=5,b=0,c=FF0000FF", "identity: -0 is 0 and names ascending");
  }

  {
    const std::string body = doc(R"(,"params":{"n":{"type":"integer","default":-0}})" + kSlotRef);
    const auto root = json(body);
    for (const auto& result : {bound(body, {}), bound(body, text("n", "-0")),
                               texel::bind_document_typed(body.size(), root, typed("n", "-0"), "")}) {
      const auto& op = result.tree->member("layers")->items.front().member("ops")->items.front();
      check_equal(op.member("slot")->text.get(), "0", "substitution: zero matches cache identity");
    }
  }

  if (failures != 0) {
    std::fprintf(stderr, "%d failure(s)\n", failures);
    return 1;
  }
  std::fputs("bind_tests: OK\n", stdout);
  return 0;
}
