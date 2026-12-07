#include <cstdint>
#include <memory>
#include <string>

#include "core/codes.h"
#include "core/doc.h"
#include "core/error.h"
#include "core/json.h"
#include "core/num.h"
#include "core/syntax.h"
#include "core/validator.h"

namespace texel {
namespace {

using syntax::number_text;

// format 的判定与版本无关（§11.1 阶段 3 的前半段）。
void require_format(const JsonValue& root) {
  const JsonValue* format = root.member("format");
  if (format == nullptr) fail(codes::k001, "缺少必需字段 \"format\"");
  if (!format->is_string() || format->text != "PXL") {
    fail(codes::k001, "format 必须恒为 \"PXL\"");
  }
}

// 只判"能不能表示"：缺失 / 非数 / 不可表示一律 PXL001，域判定在调用方。
std::int64_t version_of(const JsonValue& root) {
  const JsonValue* version = root.member("version");
  if (version == nullptr) fail(codes::k001, "缺少必需字段 \"version\"");
  if (!version->is_number()) fail(codes::k001, "\"version\" 必须是数字");
  const NumInfo info = analyze_number(version->text);
  if (!info.integral || !info.in_range) {
    fail(codes::k001, "version 必须是可表示的整数: " + version->text);
  }
  return info.value;
}

}  // namespace

const char* conformance_profile() { return "pxl-v1"; }

std::string max_doc_bytes_text() {
  return number_text(kMaxDocBytes / (1024 * 1024)) + " MiB";
}

Doc parse_document(const std::string& bytes) {
  // 字节上限必须**在解析之前**判（§11.1 的例外条款）：一份 67 MB 的文档在 JSON
  // 解析阶段就已经超出预算，先解析再判等于没有上限。它优先于 UTF-8 与 JSON 语法错。
  const std::int64_t byte_count = static_cast<std::int64_t>(bytes.size());
  if (byte_count > kMaxDocBytes) {
    fail(codes::k002, "文档 UTF-8 字节数 " + number_text(byte_count) + " 超过 "
         + max_doc_bytes_text());
  }

  // 解析树由返回的 Doc 持有：Asset::params 是指向它的非拥有指针。
  const std::shared_ptr<const JsonValue> tree =
      std::make_shared<const JsonValue>(parse_json(bytes));
  if (!tree->is_object()) fail(codes::k001, "顶层必须是 JSON 对象");
  require_format(*tree);

  const std::int64_t version = version_of(*tree);
  if (version == 1) {
    Doc doc = validate_document(bytes.size(), *tree, "");
    doc.tree = tree;
    return doc;
  }
  if (version >= 0 && version <= 65535) {
    // 只接受当前 wire version 1：合法但不受支持的版本报 PXL007，而不是 PXL001。
    fail(codes::k007, std::string("本 compiler 的档位 ") + conformance_profile()
         + " 不支持 version " + number_text(version));
  }
  fail(codes::k001, "version 超出通用域 0..65535: " + number_text(version));
}

}  // namespace texel
