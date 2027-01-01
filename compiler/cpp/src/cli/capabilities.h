#pragma once

#include <string>

namespace texel {

// 规范形式的能力档案，末尾恰好一个 LF。成员顺序与空白是契约的一部分，故为常量字符串。
std::string capabilities_json();

// 同一份档案的非拥有指针，供 C ABI 直接返回：ABI 不该为了交一份常量文本去分配内存。
const char* capabilities_text();

}  // namespace texel