#include <cstdio>
#include <string>
#include <vector>

#include "core/error.h"
#include "core/logical_path.h"

namespace {

int g_failures = 0;

void check(bool condition, const std::string& name) {
  if (!condition) {
    std::printf("FAIL %s\n", name.c_str());
    ++g_failures;
  }
}

std::string code_of(const std::string& text, bool normalize) {
  try {
    if (normalize) {
      texel::logical_path_normalize(text);
    } else {
      texel::logical_path_syntax_only(text);
    }
    return "";
  } catch (const texel::PxlException& failure) {
    return failure.error.code;
  }
}

std::string detail_of(const std::string& text, bool normalize) {
  try {
    if (normalize) {
      texel::logical_path_normalize(text);
    } else {
      texel::logical_path_syntax_only(text);
    }
    return "";
  } catch (const texel::PxlException& failure) {
    return failure.error.detail;
  }
}

}  // namespace

int main() {
  check(texel::logical_path_normalize("a/b/c.png") == "a/b/c.png", "logical: identity");
  check(texel::logical_path_normalize("a/b/../c") == "a/c", "logical: dotdot collapses");
  check(texel::logical_path_resolve("parts/blade.pxl", "../shared/x.png") == "shared/x.png",
        "logical: resolve relative to declaring directory");
  check(texel::logical_path_resolve("entry.pxl", "sub/x.pxl") == "sub/x.pxl", "logical: resolve at root");

  check(code_of("", true) == "PXL008", "logical: empty");
  check(code_of("/a", true) == "PXL008", "logical: leading slash");
  check(code_of("a/", true) == "PXL008", "logical: trailing slash");
  check(code_of("a//b", true) == "PXL008", "logical: empty segment");
  check(code_of("a/./b", true) == "PXL008", "logical: dot segment");
  check(code_of("../a", true) == "PXL008", "logical: root escape");
  check(code_of("A/b", true) == "PXL008", "logical: uppercase");
  check(code_of("a\\b", true) == "PXL008", "logical: backslash");
  check(detail_of("A/b", true) == "逻辑路径出现非法字符 大写字母 'A'（只允许 a-z 0-9 - _ . /）",
        "logical: uppercase detail");
  check(detail_of("a\x01" "b", true) == "逻辑路径出现非法字符 控制字符 U+0001（只允许 a-z 0-9 - _ . /）",
        "logical: control detail");
  check(detail_of("a\xC3\xA9" "b", true) == "逻辑路径出现非法字节 0xC3（解码为 'é' (U+00E9)；只允许 a-z 0-9 - _ . /）",
        "logical: non-ascii byte and decoded detail");
  check(code_of("a\xC1\xA1" "b", true) == "PXL008",
        "logical: reject overlong encoding of an allowed ASCII character");
  check(code_of(std::string(256, 'a'), true) == "PXL008", "logical: segment too long");
  check(code_of(std::string(255, 'a'), true).empty(), "logical: segment at limit");
  // 用 a/.. 而不是 a/../..：后者会先触发根越界，归一化后为空的拒绝分支就没被覆盖。
  check(code_of("a/..", true) == "PXL008", "logical: normalized empty is escape");

  std::string at_limit = "a";
  for (int i = 0; i < 15; ++i) at_limit += "/" + std::string(255, 'a');
  at_limit += "/" + std::string(254, 'b');
  check(texel::logical_path_normalize(at_limit) == at_limit,
        "logical: normalized path at 4096 bytes");
  check(code_of(at_limit + "b", true) == "PXL008",
        "logical: normalized path above 4096 bytes");
  check(texel::logical_path_normalize(std::string(255, 'c') + "/../" + at_limit) == at_limit,
        "logical: raw path above 4096 bytes can normalize to the limit");
  check(detail_of("../a//b", true) == "逻辑路径含空段: ../a//b",
        "logical: shape errors precede normalization errors");

  // syntax_only 不做根逃逸判定：规范 §11.2 的 R1 只查形状。
  check(texel::logical_path_syntax_only("../x.png") == "../x.png", "logical: syntax_only allows dotdot");
  check(code_of("../x.png", false).empty(), "logical: syntax_only no escape");

  if (g_failures != 0) {
    std::printf("%d logical_path checks failed\n", g_failures);
    return 1;
  }
  std::printf("logical_path_tests: OK\n");
  return 0;
}
