#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

namespace texel {

// 严格 UTF-8 校验（REPORT 策略）：非法字节序列以 PXL001 显式失败，绝不替换成 U+FFFD。
std::string validate_utf8(const std::string& bytes);

void append_code_point(std::string& out, std::uint32_t code_point);

// 前缀的 UTF-16 码元数：JSON 语法错的偏移量按 Java 的 char 下标计，不是字节数。
std::size_t utf16_units(const char* data, std::size_t bytes);

// UTF-8 文本 -> 原生路径。Windows 上经 std::filesystem::u8path 把 UTF-8 显式解成 UTF-16，
// 不经过活动代码页（ACP 936 会把 'root-😀' 变成 'root-??'）；POSIX 上原样保留字节。
std::filesystem::path path_from_utf8(const std::string& text);

// 原生路径 -> UTF-8 文本，用于诊断。Windows 上按 UTF-16 码元手工编码成 UTF-8，不走
// path::string()（它按 ACP 转换，非 ASCII 名字会退化成 '?' 或替换字符）；POSIX 上返回原始字节。
std::string path_to_utf8(const std::filesystem::path& path);

#ifdef _WIN32
// UTF-16 码元串 -> UTF-8（诊断文本用）。未配对的代理项（高/低）一律编码成 U+FFFD：
// 代理项本身不是合法码点，直接 append_code_point 会产出 ED A0 80 这类非法 UTF-8。
std::string utf16_to_utf8(const wchar_t* text, std::size_t units);

// 严格版：含未配对代理项时返回 false 且不写 *out。会落到文件系统或逻辑路径的字符串必须
// 走这里：把孤立代理项换成 U+FFFD 会静默指向另一个真实文件（如 `a\uD800.png` 变成 `a�.png`）。
bool utf16_to_utf8_strict(const wchar_t* text, std::size_t units, std::string* out);
#endif

// 诊断里的系统错误文本（std::error_code::message()）：Windows 上 MSVC 的 error_category::message
// 按 ACP 把系统消息译成窄串（中文 ACP 936 下是 GBK 字节），混进 UTF-8 诊断会变成非法 UTF-8。
// 这里不用任何 Win32 API：POSIX 上原样返回；Windows 上检查是否合法 UTF-8，若是则说明已是
// UTF-8（例如测试注入的 std::generic_category 文本），不是则只保留 ASCII（系统消息的错误前缀
// 与 ASCII 部分）——绝不猜测代码页。
std::string error_message_utf8(const std::error_code& code);

}  // namespace texel