#pragma once

#include <string>

namespace texel {

// 规范形式的能力档案，末尾恰好一个 LF。成员顺序与空白是契约的一部分，故为常量字符串。
std::string capabilities_json();

}  // namespace texel