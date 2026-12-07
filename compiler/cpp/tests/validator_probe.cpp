// 探针：把一份文档按 parse_document 走一遍，只报告结果。
// 成功一行 OK（退出 0）；失败一行 "<CODE>: <detail>"（退出 3），供语料门禁逐行比对。
#include <cstdio>
#include <string>

#include "core/doc.h"
#include "core/error.h"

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
    texel::parse_document(bytes);
  } catch (const texel::PxlException& failure) {
    const std::string line = texel::format_error(failure.error);
    std::fwrite(line.data(), 1, line.size(), stdout);
    std::fputc('\n', stdout);
    return 3;
  }
  std::fputs("OK\n", stdout);
  return 0;
}
