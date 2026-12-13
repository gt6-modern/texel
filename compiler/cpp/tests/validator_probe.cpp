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
    // 字节上限、JSON 语法、对象性、format 与**版本分派**都与编译器共用 parse_document 的
    // 前半段：探针自己 parse_json 会跳过版本分派，把 version:0 的文档带进绑定阶段，而
    // 编译器在那里之前就报 PXL007。version == 1 时 parse_document 会继续做结构校验，
    // 那一步允许占位值通过（会把「没有 params 却用 $n」报成 OK），所以探针在它之后**再走**
    // 一次完整绑定：首错顺序因此与编译器一致，而不是被结构校验抢占。
    const texel::Doc structured = texel::parse_document(bytes);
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
