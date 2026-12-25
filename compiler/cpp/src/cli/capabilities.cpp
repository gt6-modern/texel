#include "cli/capabilities.h"

namespace {

// 能力档案只有**这一份字节**：ABI 与 CLI 都从这里取。
//
// 之前两端各有一条"分配失败就用备份串"的路径，而备份串是按另一段代码手写的——两份形状
// 一旦漂移，宿主就会按缺失的字段走错分支，而这类分叉只在内存紧张时才被触发，平时测不到。
// 现在改成常量：取值不分配内存，也就不存在失败回退，两端必然返回同一份字节。
constexpr char kCapabilities[] =
    "{\n"
    "  \"capabilities_version\": 1,\n"
    "  \"compiler_id\": \"io.github.texel.compiler\",\n"
    "  \"compiler_version\": \"0.1.0\",\n"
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

}  // namespace

namespace texel {

std::string capabilities_json() { return kCapabilities; }

const char* capabilities_text() { return kCapabilities; }

}  // namespace texel