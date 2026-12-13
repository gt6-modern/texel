#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "core/error.h"
#include "core/manifest.h"
#include "core/sha256.h"

namespace {
int g_failures = 0;
void check(bool condition, const std::string& name) {
  if (!condition) {
    std::printf("FAIL %s\n", name.c_str());
    ++g_failures;
  }
}
std::string read_text(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream out;
  out << in.rdbuf();
  return out.str();
}
}  // namespace

int main() {
  const std::string repo = TEXEL_REPO_ROOT;
  const std::string case_dir = repo + "/spec/conformance/v1/cases/graph-stamp-pxl-reuse/";

  std::vector<texel::Dependency> rows;
  rows.push_back({"entry", "pxl", "entry.pxl", texel::sha256_hex(read_text(case_dir + "entry.pxl"))});
  rows.push_back({"dependency", "pxl", "parts/blade.pxl",
                  texel::sha256_hex(read_text(case_dir + "parts/blade.pxl"))});
  // 乱序插入 + 重复路径：排序与去重都必须与规范输出一致。
  std::vector<texel::Dependency> shuffled = {rows[1], rows[0], rows[1]};
  check(texel::format_manifest(rows) == read_text(case_dir + "expected.dependencies.tsv"),
        "manifest: matches corpus expected.dependencies.tsv byte for byte");
  // 与**独立写出的期望文本**比，不要和 format_manifest(rows) 比：那样两侧都由被测函数生成，
  // 排序一旦失效两边会一起变，断言照样通过。这里用两个不同路径、按与排序结果相反的
  // 顺序输入，并保留一个重复项来同时钉住排序与去重。
  const std::string e = "entry\tpxl\tentry.pxl\tE\n";
  const std::string y = "dependency\tpxl\tparts/zulu.pxl\tZ\n";
  const std::string b = "dependency\tpxl\tparts/beta.pxl\tB\n";
  std::vector<texel::Dependency> unordered = {
      {"entry", "pxl", "entry.pxl", "E"},
      {"dependency", "pxl", "parts/zulu.pxl", "Z"},
      {"dependency", "pxl", "parts/beta.pxl", "B"},
      {"dependency", "pxl", "parts/zulu.pxl", "Z"},
  };
  check(texel::format_manifest(unordered) == e + b + y,
        "manifest: entry first, then dependencies sorted by path, duplicates dropped");

  bool threw = false;
  try {
    texel::format_manifest({rows[1]});
  } catch (const texel::PxlException&) {
    threw = true;
  }
  check(threw, "manifest: missing entry row is rejected");

  if (g_failures != 0) {
    std::printf("%d manifest checks failed\n", g_failures);
    return 1;
  }
  std::printf("manifest_tests: OK\n");
  return 0;
}
