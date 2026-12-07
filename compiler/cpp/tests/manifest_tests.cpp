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
  check(texel::format_manifest(shuffled) == texel::format_manifest(rows),
        "manifest: input order and duplicates do not change the bytes");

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
