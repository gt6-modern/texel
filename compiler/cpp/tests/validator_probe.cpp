// 探针：把一份文档按版本分派和绑定流程走一遍，只报告结果。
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
  // 文档上限是 64 MiB（Core §5.0.2）。这里最多读到上限 + 1 字节：既能把"超限"判出来，
  // 又不会把一个几百 MiB 的文件整个读进内存再判——探针本身也不该被超大输入拖垮。
  constexpr std::size_t kProbeMaxBytes = 64u * 1024u * 1024u;
  while (out.size() <= kProbeMaxBytes
         && (read = std::fread(buffer, 1, sizeof(buffer), file)) > 0) {
    out.append(buffer, read);
  }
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
    // 先做字节上限、JSON 与版本分派。阶段 P 必须先于顶层成员等结构校验。
    const std::shared_ptr<const texel::JsonValue> tree = texel::parse_document_header(bytes);
    texel::bind_document(bytes.size(), *tree, {}, "");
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
