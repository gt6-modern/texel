// 探针：把一份文档按 parse_document 走一遍，只报告结果。
// 成功一行 OK（退出 0）；失败一行 "<CODE>: <detail>"（退出 3），供语料门禁逐行比对。
#include <cstdio>
#include <string>

#include "core/bind.h"
#include "core/doc.h"
#include "core/error.h"
#include "core/text.h"

namespace {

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

}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) {
    std::fprintf(stderr, "usage: validator_probe <file.pxl>\n");
    return 2;
  }
  std::string bytes;
  if (!read_all(argv[1], bytes)) {
    std::fprintf(stderr, "validator_probe: 读不到 %s\n", argv[1]);
    return 2;
  }
  try {
    // 结构检查（尺寸、format、版本、阶段 P/3…）只允许**占位值**通过：参引保留原样、
    // slot 暂记 0。因此还要跑一次**完整校验**，否则「没有 params 却用 $n」这种文档会被
    // 报成 OK——真实编译路径是 PXL012。无参引的合法文档仍然成功。
    texel::Doc structured = texel::parse_document(bytes);
    texel::bind_document(bytes.size(), *structured.tree, {}, "");
  } catch (const texel::PxlException& failure) {
    // 诊断必须单行：detail 里可能含用户输入带来的换行或 U+2028/2029，
    // 不转义会让结果变成两行，破坏本探针「一行结果」的输出约定。
    const std::string line = texel::escape_line(texel::format_error(failure.error));
    std::fwrite(line.data(), 1, line.size(), stdout);
    std::fputc('\n', stdout);
    return 3;
  }
  std::fputs("OK\n", stdout);
  return 0;
}
