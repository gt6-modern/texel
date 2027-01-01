#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <system_error>

#include "cli/capabilities.h"
#include "core/error.h"
#include "core/json.h"
#include "core/logical_path.h"
#include "core/num.h"
#include "core/resolver.h"
#include "core/text.h"
#include "core/utf8.h"
#include "texel.h"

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

// 返回 "CODE|detail"；没有抛出时返回 "<none>"。
std::string json_failure(const std::string& document) {
  try {
    texel::parse_json(document);
  } catch (const texel::PxlException& failure) {
    return failure.error.code + "|" + failure.error.detail;
  }
  return "<none>";
}

bool contains(const std::string& haystack, const std::string& needle) {
  return haystack.find(needle) != std::string::npos;
}
}  // namespace

int main() {
  using texel::JsonKind;

  // --- JSON 接受集 ---
  check(texel::parse_json("{}").is_object(), "json: empty object");
  check(texel::parse_json("{\r\n\t\"a\" : 1 \r\n}").is_object(), "json: CRLF and tabs");
  check(texel::parse_json("\xEF\xBB\xBF{\"a\":1}").is_object(), "json: BOM stripped");
  check(texel::parse_json("[]").is_array(), "json: empty array");
  check(texel::parse_json("null").kind == JsonKind::kNull, "json: null");
  check(texel::parse_json("true").truth, "json: true");
  check_equal(texel::parse_json("6.5536e4").text, "6.5536e4", "json: number keeps lexeme");
  check(texel::parse_json("\"\\uD83D\\uDE00\"").text == std::string("\xF0\x9F\x98\x80"),
        "json: surrogate pair is one code point");
  check(texel::parse_json("\"-0\"").text == "-0", "json: negative zero string");
  check(texel::parse_json("{\"a\":1,\"b\":2}").members.size() == 2, "json: member count");
  check(texel::parse_json("{\"a\":1}").member("a")->text == "1", "json: member lookup");

  // --- JSON 拒绝 ---
  check(contains(json_failure("{\"a\":1,\"a\":2}"), "同一对象内成员名重复"),
        "json: duplicate member");
  check(contains(json_failure("{}{}"), "JSON 之后还有多余内容"), "json: trailing content");
  check(contains(json_failure("\"\\uDC00\""), "孤立的低代理项"), "json: lone low surrogate");
  check(contains(json_failure("\"\\uD83D\\u0041\""), "代理对不完整"), "json: broken pair");
  check(contains(json_failure("\"\\uD83D\""), "高代理项之后缺少低代理项"),
        "json: high without low");
  // 孤立代理项没有合法的 UTF-8 编码：诊断必须写成 ASCII 转义，不能按 3 字节分支
  // 编出去（那是非法序列，调用方解码会拿到替换字符）。
  check(texel::logical_path_describe(0xD83Du) == "'\\uD83D' (U+D83D)",
        "logical path: surrogate is an ASCII escape");
  check(contains(json_failure("\"a\x01b\""), "字符串里出现未转义的控制字符"),
        "json: raw control character");
  check(contains(json_failure("\"\\x\""), "非法转义"), "json: illegal escape");
  check(contains(json_failure("\xFF\xFE"), "文本不是合法 UTF-8"), "json: invalid utf-8");
  check(contains(json_failure("{\"a\" 1}"), "JSON 语法错(偏移 5)"), "json: offset in utf-16 units");
  check(contains(json_failure("\"\xE4\xBD\xA0\" x"), "JSON 之后还有多余内容"),
        "json: non-BMP free text tail");
  {
    std::string deep(130, '[');
    deep.append(130, ']');
    check(contains(json_failure(deep), "JSON 嵌套过深"), "json: depth limit");
    std::string ok(129, '[');
    ok.append(129, ']');
    check(json_failure(ok) == "<none>", "json: depth 129 accepted");
  }

  // --- 数字域 ---
  check(texel::analyze_number("1").value == 1, "num: 1");
  check(texel::analyze_number("-12").value == -12, "num: -12");
  check(texel::analyze_number("4.0").value == 4, "num: 4.0 integral");
  check(texel::analyze_number("6.5536e4").value == 65536, "num: 6.5536e4");
  check(texel::analyze_number("0.000").value == 0, "num: zero with fraction");
  check(texel::analyze_number("-0").value == 0, "num: negative zero");
  // INT64_MIN 的幅值在 long 正半轴之外：整数写法与"删掉小数末尾零"的写法都必须成立，
  // 而正数同幅值（超 INT64_MAX）必须拒绝。
  check(texel::analyze_number("-9223372036854775808").integral
        && texel::analyze_number("-9223372036854775808").value
               == std::numeric_limits<std::int64_t>::min(),
        "num: INT64_MIN literal");
  check(texel::analyze_number("-9223372036854775808.0").integral
        && texel::analyze_number("-9223372036854775808.0").value
               == std::numeric_limits<std::int64_t>::min(),
        "num: INT64_MIN with a trailing zero fraction");
  // 记号本身是整数（integral），但它不在 int64 值域内（in_range 为假）——两个标志分开。
  check(!texel::analyze_number("9223372036854775808").in_range,
        "num: magnitude above INT64_MAX is out of range");
  check(!texel::analyze_number("2.5").integral, "num: 2.5 not integral");
  check(!texel::analyze_number("1e-1").integral, "num: 0.1 not integral");
  check(!texel::analyze_number("1.0000000000000001").integral, "num: 1.0000000000000001");
  check(!texel::analyze_number("65536.0000000000001").integral, "num: 65536.0000000000001");
  {
    const texel::NumInfo big = texel::analyze_number("9223372036854775808");
    check(big.integral && !big.in_range, "num: INT64_MAX+1 out of range");
  }
  check(texel::analyze_number("-9223372036854775808").value == INT64_MIN,
        "num: INT64_MIN representable");
  check(!texel::analyze_number("1e19").in_range, "num: 1e19 out of range");
  check(texel::analyze_number("1e18").value == 1000000000000000000LL, "num: 1e18");
  check(texel::analyze_number("1e999999").integral && !texel::analyze_number("1e999999").in_range,
        "num: saturating exponent");

  // --- 单行转义 ---
  check_equal(texel::escape_line("a\x01" "b"), "a\\u0001b", "text: control char escaped");
  check_equal(texel::escape_line("\x7F"), "\\u007F", "text: DEL escaped");
  check_equal(texel::escape_line("\xC2\x85"), "\\u0085", "text: NEL escaped");
  // C1 整段 U+0080..U+009F 都是控制字符：之前只转义 U+0085，其余原样作为 UTF-8
  // 漏进 C ABI 诊断，违反 texel.h 的单行承诺。
  check_equal(texel::escape_line("x\xC2\x9B.pxl"), "x\\u009B.pxl",
              "text: C1 control U+009B escaped");
  check_equal(texel::escape_line("\xC2\x9F"), "\\u009F", "text: C1 control U+009F escaped");
  check_equal(texel::escape_line("\xC2\xA0"), "\xC2\xA0",
              "text: printable U+00A0 passthrough");
  check_equal(texel::describe_code_point(0x9B), "\\u009B", "text: describe U+009B escaped");
  check_equal(texel::describe_code_point(0x85), "\\u0085", "text: describe U+0085 escaped");
  check_equal(texel::describe_code_point(0x9F), "\\u009F", "text: describe U+009F escaped");
  check_equal(texel::describe_code_point(0xA0), "\xC2\xA0",
              "text: describe U+00A0 passthrough");
  check_equal(texel::escape_line("\xE2\x80\xA8"), "\\u2028", "text: LINE SEPARATOR escaped");
  check_equal(texel::escape_line("\xE4\xBD\xA0\xE5\xA5\xBD"), "\xE4\xBD\xA0\xE5\xA5\xBD",
              "text: CJK passthrough");

  // --- 能力档案 ---
  {
    const std::string json = texel::capabilities_json();
    const std::string want =
        "{\n"
        "  \"capabilities_version\": 1,\n"
        "  \"compiler_id\": \"io.github.texel.compiler\",\n"
        "  \"compiler_version\": \"" TEXEL_VERSION_STRING "\",\n"
        "  \"conformance_profile\": \"pxl-v1\",\n"
        "  \"language_versions\": [\n"
        "    1\n"
        "  ],\n"
        "  \"error_code_ranges\": {\n"
        "    \"1\": {\n"
        "      \"min\": \"PXL001\",\n"
        "      \"max\": \"PXL012\"\n"
        "    }\n"
        "  },\n"
        "  \"png_input_profile\": \"pxl-png\"\n"
        "}\n";
    check_equal(json, want, "capabilities: exact bytes");
    check(texel::parse_json(json).is_object(), "capabilities: valid json");
  }


#ifdef _WIN32
  // UTF-16 -> UTF-8：合法代理对按一个码点编码；未配对的代理项写成 U+FFFD，绝不能
  // 产出 ED A0 80（代理项的 UTF-8 编码不是合法 UTF-8）。
  {
    const wchar_t paired[] = {static_cast<wchar_t>(0xD83D), static_cast<wchar_t>(0xDE00), 0};
    check_equal(texel::utf16_to_utf8(paired, 2), std::string("\xF0\x9F\x98\x80"),
                "utf16_to_utf8: surrogate pair is one code point");
    const wchar_t lone_high[] = {L'a', static_cast<wchar_t>(0xD800), L'b', 0};
    check_equal(texel::utf16_to_utf8(lone_high, 3), std::string("a\xEF\xBF\xBD" "b"),
                "utf16_to_utf8: lone high surrogate becomes U+FFFD");
    const wchar_t lone_low[] = {static_cast<wchar_t>(0xDC00), 0};
    check_equal(texel::utf16_to_utf8(lone_low, 1), std::string("\xEF\xBF\xBD"),
                "utf16_to_utf8: lone low surrogate becomes U+FFFD");
    const wchar_t reversed[] = {static_cast<wchar_t>(0xDC00), static_cast<wchar_t>(0xD800), 0};
    check_equal(texel::utf16_to_utf8(reversed, 2), std::string("\xEF\xBF\xBD\xEF\xBF\xBD"),
                "utf16_to_utf8: reversed pair becomes two U+FFFD");
    bool valid = true;
    for (const std::string& sample : {std::string("a\xEF\xBF\xBD" "b"), std::string("\xEF\xBF\xBD")}) {
      try { texel::validate_utf8(sample); } catch (const texel::PxlException&) { valid = false; }
    }
    check(valid, "utf16_to_utf8: replacement bytes are valid UTF-8");

    // 严格版：操作路径（--asset-root / -o / --deps）必须拒绝未配对代理项，不能替换成 U+FFFD。
    std::string out;
    check(texel::utf16_to_utf8_strict(paired, 2, &out) && out == std::string("\xF0\x9F\x98\x80"),
          "utf16_to_utf8_strict: accepts a surrogate pair");
    out = "untouched";
    check(!texel::utf16_to_utf8_strict(lone_high, 3, &out),
          "utf16_to_utf8_strict: rejects a lone high surrogate");
    check(out == "untouched", "utf16_to_utf8_strict: leaves output untouched on failure");
    check(!texel::utf16_to_utf8_strict(lone_low, 1, &out),
          "utf16_to_utf8_strict: rejects a lone low surrogate");
    check(!texel::utf16_to_utf8_strict(reversed, 2, &out),
          "utf16_to_utf8_strict: rejects a reversed pair");
  }

  // 原生路径入口（FileResolver::rooted_at 的 path 重载）不得把根目录转成 UTF-8：
  // NTFS 允许名字里出现未配对的 UTF-16 代理项，转码会抛异常或变成 U+FFFD 指向另一个目录。
  {
    namespace fs = std::filesystem;
    std::error_code ignored;
    const fs::path base = fs::temp_directory_path(ignored) / L"texel_core_tests_surrogate_root";
    fs::remove_all(base, ignored);
    std::wstring leaf = L"root-";
    leaf.push_back(static_cast<wchar_t>(0xD800));
    leaf += L"-dir";
    const fs::path root = base / leaf;
    fs::create_directories(root, ignored);
    check(!ignored, "native root: create directory containing a lone surrogate");
    {
      std::ofstream entry(root / L"entry.pxl", std::ios::binary);
      entry << "hello";
    }
    bool ok = false;
    try {
      texel::FileResolver resolver = texel::FileResolver::rooted_at(root);
      const auto result = resolver.resolve("entry.pxl", "pxl");
      ok = result.status == texel::ResolveStatus::kOk && result.bytes == "hello";
      const fs::path canonical = fs::canonical(root, ignored);
      // On Windows the resolver stores an extended-length (verbatim) root so that
      // names differing only by a trailing dot stay distinct. Compare semantically
      // instead of byte-for-byte: the stored root must still be the same directory.
      std::error_code equivalent_error;
      if (!ignored) {
        ok = ok && fs::equivalent(resolver.root(), canonical, equivalent_error)
            && !equivalent_error;
      }
    } catch (const std::exception&) {
      ok = false;
    }
    check(ok, "native root: lone-surrogate root resolves without UTF-8 round trip");
    fs::remove_all(base, ignored);
  }
#endif

  // FileResolver::rooted_at 同时有 std::string 与 std::filesystem::path 重载；字面量会隐式转成
  // 两者，没有 const char* 转发时是二义调用（MSVC C2668）。这里钉住该调用确实能编过。
  {
    bool literal_ok = true;
    try {
      const auto here = texel::FileResolver::rooted_at(".");
      (void)here;
    } catch (const texel::IoException&) {
      literal_ok = false;
    }
    check(literal_ok, "resolver: rooted_at accepts a string literal");
  }

  if (failures != 0) {
    std::fprintf(stderr, "%d failure(s)\n", failures);
    return 1;
  }
  std::printf("all checks passed\n");
  return 0;
}
