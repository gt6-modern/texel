#pragma once

#include <string>

namespace texel {

// 逻辑路径是规范 §7 的可移植命名空间，不是宿主文件系统字符串。
// 两个入口的差别只在“之后做什么”：normalize 处理 .. 并判规范化后总长，syntax_only 只查形状。
std::string logical_path_normalize(const std::string& text);
std::string logical_path_syntax_only(const std::string& text);
std::string logical_path_resolve(const std::string& base_document, const std::string& reference);

}  // namespace texel