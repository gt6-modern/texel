#pragma once

#include <cstdint>
#include <string>

namespace texel {

// 逻辑路径是规范 §7 的可移植命名空间，不是宿主文件系统字符串。
// 两个入口的差别只在“之后做什么”：normalize 处理 .. 并判规范化后总长，syntax_only 只查形状。
std::string logical_path_normalize(const std::string& text);
std::string logical_path_syntax_only(const std::string& text);
std::string logical_path_resolve(const std::string& base_document, const std::string& reference);

// 单个码元的可读描述。独立暴露是为了让「代理项不能被编成非法 UTF-8」这条能被测试
// 直接断言——它只在诊断里出现，没有别的可观察入口。
std::string logical_path_describe(std::uint32_t unit);

}  // namespace texel
