// 探针：把一份文档按 parse_document 走一遍，只报告结果。
// 成功一行 OK（退出 0）；失败一行 "<CODE>: <detail>"（退出 3），供语料门禁逐行比对。
#include <cstdio>
#include <string>

#include "core/bind.h"
#include "core/doc.h"
#include "core/json.h"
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
    // 直接走**完整绑定**路径（声明 → 绑定 → 替换 → 重校验），不再先单独跑一遍结构校验：
    // 结构校验允许占位值通过，会把「没有 params 却用 $n」报成 OK；而且它会抢在缺参数的
    // PXL012 之前报未知成员的 PXL001，首错顺序与编译器不一致。
    const texel::JsonValue root = texel::parse_json(bytes);
    texel::bind_document(bytes.size(), root, {}, "");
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
