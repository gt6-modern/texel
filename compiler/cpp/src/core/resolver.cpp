#include "core/resolver.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "core/doc.h"
#include "core/utf8.h"

namespace fs = std::filesystem;

namespace texel {

ResolveResult ResolveResult::of(ResolveStatus status) {
  ResolveResult result;
  result.status = status;
  return result;
}

ResolveResult ResolveResult::ok(std::string bytes) {
  ResolveResult result;
  result.status = ResolveStatus::kOk;
  result.bytes = std::move(bytes);
  return result;
}

ResolveResult AssetResolver::resolve_png_for_diagnostics(const std::string& logical_path) const {
  ResolveResult result = resolve(logical_path, "png");
  result.bytes = result.bytes.substr(0, 8);
  return result;
}

namespace {

// ---------------------------------------------------------------- 按句柄校验
//
// 只校验路径字符串挡不住一件事：检查通过之后，本地参与者把中间目录换成指向根外的
// 符号链接，我们再按**路径名**打开——读到的就是根外文件（spec/PXL.md:1514-1515）。
// 所以安全判定必须落在**真正打开的那个对象**上：先打开，再从对象取真实路径，再判包含。
//
// 打开失败要分三种：真的不存在、权限/锁/设备这类宿主 I/O 条件、以及成功。折算成 kMissing
// 会让「没有读权限」变成 PXL009（exit 3），而规范要求宿主读取失败单独传播。
// 这个枚举必须在平台分支**之外**：两个分支都要用它，写进 #ifdef 里 Linux 侧就编不过。
enum class OpenOutcome { kOpened, kMissing, kFailure };
enum class ReadOutcome { kComplete, kOverLimit, kFailure };

// Read one extra byte to detect growth past the limit, without appending it.
std::size_t read_count(std::size_t chunk_size, std::size_t limit, std::size_t read) {
  return limit == 0 ? chunk_size : std::min<std::size_t>(chunk_size, limit - read + 1);
}

void append_read_bytes(std::string* out, const char* chunk, std::size_t count, bool prefix_only) {
  if (prefix_only) count = std::min<std::size_t>(count, 8 - out->size());
  out->append(chunk, count);
}

// 扩展长度（verbatim）原生路径：Windows 上关掉 Win32 的路径名规范化，使分量末尾的点与
// 空格原样到达文件系统（普通路径会把 x.png. 折成 x.png，打开另一个文件）。已经是扩展
// 前缀的原样返回；UNC 路径换成 \\?\UNC\ 前缀；其余绝对路径加 \\?\ 前缀；相对路径不变。
// POSIX 不需要这层，原样返回。
fs::path extended_path(const fs::path& path) {
#ifdef _WIN32
  const fs::path::string_type& native = path.native();
  // \\?\ (Win32 verbatim) and \??\ (native NT) are both already extended spellings:
  // prefixing either again would point at a non-existent name (F46-03).
  if (native.size() >= 4
      && (native.compare(0, 4, LR"(\\?\)") == 0
          || native.compare(0, 4, LR"(\??\)") == 0)) return path;
  if (!path.is_absolute()) return path;
  if (native.size() >= 2 && native[0] == L'\\' && native[1] == L'\\') {
    return fs::path(LR"(\\?\UNC\)" + native.substr(2));
  }
  return fs::path(LR"(\\?\)" + native);
#else
  return path;
#endif
}

#ifdef _WIN32
// 该路径的任一分量是否需要扩展（verbatim）拼写才能准确保留：分量以点/空格结尾
// （Win32 普通路径会削掉它们），或已经是扩展前缀路径。
bool path_needs_extended(const fs::path& path) {
  const fs::path::string_type& native = path.native();
  if (native.size() >= 4
      && (native.compare(0, 4, LR"(\\?\)") == 0
          || native.compare(0, 4, LR"(\??\)") == 0)) {
    return true;
  }
  for (const auto& part : path) {
    const fs::path::string_type& text = part.native();
    if (text.empty()) continue;
    if (text == L"." || text == L"..") continue;
    const wchar_t last = text.back();
    if (last == L'.' || last == L' ') return true;
  }
  return false;
}
#endif

// 扩展路径的普通拼写：去掉 \\?\（UNC 换成 \\）前缀，但不碰任何分量。用于组件比较与
// 诊断输出——两种拼写指向同一个目录，而 verbatim 拼写里多出来的前缀分量会打乱按下标
// 推进的包含判定。
fs::path plain_path(const fs::path& path) {
#ifdef _WIN32
  const fs::path::string_type& native = path.native();
  if (native.compare(0, 8, LR"(\\?\UNC\)") == 0) {
    return fs::path(fs::path::string_type(LR"(\\)") + native.substr(8));
  }
  if (native.compare(0, 4, LR"(\\?\)") == 0) {
    return fs::path(native.substr(4));
  }
#endif
  return path;
}

// 诊断里的路径文本：去掉扩展长度前缀，保持与普通路径相同的可读性（前缀不影响指向）。
std::string diagnostic_text(const fs::path& path) { return path_to_utf8(plain_path(path)); }

#ifdef _WIN32
struct FileHandle {
  HANDLE handle = INVALID_HANDLE_VALUE;
  FileHandle() = default;
  FileHandle(const FileHandle&) = delete;
  FileHandle& operator=(const FileHandle&) = delete;
  ~FileHandle() {
    if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
  }
  bool valid() const { return handle != INVALID_HANDLE_VALUE; }
};

// Inspect the named entry itself when proving identity; a new link is not
// evidence that the checked path still names the same object.
DWORD open_identity(const fs::path& path, FileHandle* out) {
  out->handle = CreateFileW(extended_path(path).c_str(), FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
      FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  return out->valid() ? ERROR_SUCCESS : GetLastError();
}

bool same_identity(const FileHandle& a, const FileHandle& b) {
  FILE_ATTRIBUTE_TAG_INFO attributes{};
  FILE_ID_INFO left{}, right{};
  return a.valid() && b.valid()
      && GetFileInformationByHandleEx(b.handle, FileAttributeTagInfo,
                                      &attributes, sizeof(attributes))
      && (!(attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
          || !IsReparseTagNameSurrogate(attributes.ReparseTag))
      && GetFileInformationByHandleEx(a.handle, FileIdInfo, &left, sizeof(left))
      && GetFileInformationByHandleEx(b.handle, FileIdInfo, &right, sizeof(right))
      && left.VolumeSerialNumber == right.VolumeSerialNumber
      && std::memcmp(left.FileId.Identifier, right.FileId.Identifier,
                     sizeof(left.FileId.Identifier)) == 0;
}

OpenOutcome open_for_read(const fs::path& path, FileHandle* out, std::string* why) {
  out->handle = CreateFileW(extended_path(path).c_str(), GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (out->valid()) return OpenOutcome::kOpened;
  const DWORD code = GetLastError();
  if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND
      || code == ERROR_BAD_NETPATH || code == ERROR_INVALID_NAME) {
    return OpenOutcome::kMissing;
  }
  *why = "打开文件失败: GetLastError=" + std::to_string(static_cast<unsigned long>(code));
  return OpenOutcome::kFailure;
}

bool handle_real_path(const FileHandle& file, fs::path* out, std::string* why) {
  // 4095 字节的逻辑路径（15 层 255 字符目录 + 255 字符文件名）再带资产根前缀会超过
  // 4096 个 wchar_t：定长缓冲会把合法的根内文件误报成 CLI001。按返回值动态扩容重试。
  constexpr DWORD kMaxRealPath = 32768;
  DWORD capacity = 4096;
  for (;;) {
    std::vector<wchar_t> buffer(capacity);
    const DWORD length = GetFinalPathNameByHandleW(file.handle, buffer.data(), capacity,
                                                   FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (length == 0) {
      *why = "无法从句柄取真实路径";
      return false;
    }
    if (length < capacity) {
      // 保留 GetFinalPathNameByHandleW 返回的扩展长度前缀（\\?\ 与 \\?\UNC\）：
      // 去掉前缀后这个路径再交给 CreateFileW / std::filesystem 就会被普通 Win32 规则
      // 规范化（x.png. → x.png），指向另一个文件。诊断输出走 plain_path 去前缀。
      *out = fs::path(std::wstring(buffer.data(), length));
      return true;
    }
    if (length >= kMaxRealPath) {
      *why = "无法从句柄取真实路径";
      return false;
    }
    capacity = length + 1;
  }
}

bool handle_size(const FileHandle& file, std::uintmax_t* out, std::string* why) {
  LARGE_INTEGER size{};
  if (!GetFileSizeEx(file.handle, &size)) {
    *why = "无法从句柄取文件大小";
    return false;
  }
  *out = static_cast<std::uintmax_t>(size.QuadPart);
  return true;
}

bool handle_head(const FileHandle& file, std::string* out, std::size_t want) {
  char buffer[8] = {0};
  DWORD got = 0;
  if (!ReadFile(file.handle, buffer, static_cast<DWORD>(want), &got, nullptr)) return false;
  out->assign(buffer, static_cast<std::size_t>(got));
  // 嗅探读动了文件偏移，必须复位：否则随后的整块读取从第 9 字节开始，PNG 签名不在，
  // 会话会把一份超 64 MiB 的合法 PNG 当成 PXL009（POSIX 分支本来就复位）。
  LARGE_INTEGER zero{};
  return SetFilePointerEx(file.handle, zero, nullptr, FILE_BEGIN) != 0;
}

ReadOutcome handle_read_all(const FileHandle& file, std::size_t limit, bool prefix_only,
                            std::string* out) {
  char chunk[65536];
  DWORD got = 0;
  out->clear();
  for (;;) {
    const auto want = static_cast<DWORD>(read_count(sizeof(chunk), limit, out->size()));
    if (!ReadFile(file.handle, chunk, want, &got, nullptr)) {
      // 正常 EOF（ERROR_HANDLE_EOF）与真失败要分开：混在一起会把宿主的读取失败
      // 当成一份被截断的文档，进而报成格式错误（PXL001/PXL006）而不是 I/O 错误。
      const DWORD code = GetLastError();
      if (code == ERROR_HANDLE_EOF || code == ERROR_BROKEN_PIPE) return ReadOutcome::kComplete;
      return ReadOutcome::kFailure;
    }
    if (got == 0) return ReadOutcome::kComplete;
    if (limit != 0 && got > limit - out->size()) return ReadOutcome::kOverLimit;
    append_read_bytes(out, chunk, static_cast<std::size_t>(got), prefix_only);
  }
}
#else
struct FileHandle {
  int fd = -1;
  FileHandle() = default;
  FileHandle(const FileHandle&) = delete;
  FileHandle& operator=(const FileHandle&) = delete;
  ~FileHandle() {
    if (fd >= 0) ::close(fd);
  }
  bool valid() const { return fd >= 0; }
};

OpenOutcome open_for_read(const fs::path& path, FileHandle* out, std::string* why) {
  // O_NONBLOCK：若此刻该路径已是**没有写端的 FIFO**，阻塞式 open 会一直等写端，后面的
  // 句柄校验根本执行不到（Linux 的 FIFO 打开规则允许这种阻塞）。
  // **不加** O_NOFOLLOW：指向根内的普通符号链接是合法的（Java 与 Windows 分支都会跟随），
  // 加了会把「root/link.pxl → root/real.pxl」判成 ELOOP/IoException。逃逸由下面的句柄真实
  // 路径包含检查兜住——跟随之后取到的仍是对**目标对象**的路径。
  out->fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  if (out->valid()) {
    struct stat info {};
    if (::fstat(out->fd, &info) != 0 || !S_ISREG(info.st_mode)) {
      *why = "打开的不是常规文件";
      ::close(out->fd);
      out->fd = -1;
      return OpenOutcome::kFailure;
    }
    return OpenOutcome::kOpened;
  }
  if (errno == ENOENT || errno == ENOTDIR) return OpenOutcome::kMissing;
  *why = std::string("打开文件失败: ") + std::strerror(errno);
  return OpenOutcome::kFailure;
}

std::string descriptor_path(const FileHandle& file) {
  return "/proc/self/fd/" + std::to_string(file.fd);
}

bool handle_real_path(const FileHandle& file, fs::path* out, std::string* why) {
  // 与 Windows 分支同一条判据：定长缓冲会把超长合法路径误报成 CLI001。
  // readlink 返回的 length == capacity 只说明可能被截断，扩容后重试；length < capacity
  // 是完整结果（POSIX 不把结尾 NUL 计入返回值）。
  constexpr std::size_t kMaxRealPath = 32768;
  std::size_t capacity = 4096;
  const std::string via = descriptor_path(file);
  for (;;) {
    std::vector<char> link(capacity);
    const ssize_t length = ::readlink(via.c_str(), link.data(), link.size());
    if (length <= 0) {
      *why = "无法从句柄取真实路径";
      return false;
    }
    if (static_cast<std::size_t>(length) < capacity) {
      *out = fs::path(std::string(link.data(), static_cast<std::size_t>(length)));
      return true;
    }
    if (capacity >= kMaxRealPath) {
      *why = "无法从句柄取真实路径";
      return false;
    }
    capacity *= 2;
    if (capacity > kMaxRealPath) capacity = kMaxRealPath;
  }
}

bool handle_size(const FileHandle& file, std::uintmax_t* out, std::string* why) {
  struct stat info {};
  if (::fstat(file.fd, &info) != 0) {
    *why = "无法从句柄取文件大小";
    return false;
  }
  *out = static_cast<std::uintmax_t>(info.st_size);
  return true;
}

bool handle_head(const FileHandle& file, std::string* out, std::size_t want) {
  char buffer[8] = {0};
  const ssize_t got = ::read(file.fd, buffer, want);
  if (got < 0) return false;
  out->assign(buffer, static_cast<std::size_t>(got));
  if (::lseek(file.fd, 0, SEEK_SET) != 0) return false;
  return true;
}

ReadOutcome handle_read_all(const FileHandle& file, std::size_t limit, bool prefix_only,
                            std::string* out) {
  char chunk[65536];
  out->clear();
  while (true) {
    const ssize_t got = ::read(file.fd, chunk, read_count(sizeof(chunk), limit, out->size()));
    if (got < 0) return ReadOutcome::kFailure;
    if (got == 0) return ReadOutcome::kComplete;
    if (limit != 0 && static_cast<std::size_t>(got) > limit - out->size()) {
      return ReadOutcome::kOverLimit;
    }
    append_read_bytes(out, chunk, static_cast<std::size_t>(got), prefix_only);
  }
}
#endif

// "路径不存在"的判定：ENOENT 与 ENOTDIR。其余错误码（权限、锁、不可读目录）都是宿主
// I/O 条件，必须交给调用方按 CLI001 报出。
bool is_missing_error(const std::error_code& failure) {
  return failure == std::errc::no_such_file_or_directory
      || failure == std::errc::not_a_directory;
}

std::string ascii_lower(std::string text) {
  for (char& ch : text) {
    if (ch >= 'A' && ch <= 'Z') {
      ch = static_cast<char>(ch - 'A' + 'a');
    }
  }
  return text;
}

// 段比较必须按**原生表示**做，且只折叠 ASCII 字母。`fs::path::string()` 在 Windows 上
// 按活动代码页把宽字符转成窄字符，非 ASCII 名字会退化成 '?' 或替换字符——两个**不同**的
// 目录因此折成同一串。这个纯字符串辅助函数不用于真实文件系统的越界判定。
// 用 string_type（Windows 上是 wstring）比较就没有这个转换。
fs::path::string_type fold_native(const fs::path::string_type& text) {
  fs::path::string_type folded = text;
  for (auto& unit : folded) {
    const unsigned long code = static_cast<unsigned long>(unit);
    if (code >= static_cast<unsigned long>('A') && code <= static_cast<unsigned long>('Z')) {
      unit = static_cast<fs::path::string_type::value_type>(code - 'A' + 'a');
    }
  }
  return folded;
}

}  // namespace

bool path_within(const std::string& candidate, const std::string& root, bool case_insensitive) {
  // 两个入参都是 UTF-8 文本：Windows 上必须经 u8path 解成 UTF-16，不能让 path(std::string)
  // 走活动代码页（否则非 ASCII 段会被折成 '?'，两个不同的目录变成同一串）。
  const fs::path candidate_path = path_from_utf8(candidate);
  const fs::path root_path = path_from_utf8(root);
  auto candidate_it = candidate_path.begin();
  for (auto root_it = root_path.begin(); root_it != root_path.end(); ++root_it, ++candidate_it) {
    if (candidate_it == candidate_path.end()) {
      return false;
    }
    const bool equal = case_insensitive
        ? fold_native(candidate_it->native()) == fold_native(root_it->native())
        : *candidate_it == *root_it;
    if (!equal) {
      return false;
    }
  }
  return true;
}

bool looks_like_png(const std::string& head_bytes) {
  static const unsigned char kSignature[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  if (head_bytes.size() < 8) {
    return false;
  }
  for (std::size_t index = 0; index < 8; ++index) {
    if (static_cast<unsigned char>(head_bytes[index]) != kSignature[index]) {
      return false;
    }
  }
  return true;
}

void MemoryResolver::add(const std::string& logical_path, std::string bytes) {
  assets_[logical_path] = std::move(bytes);
}

ResolveResult MemoryResolver::resolve(const std::string& logical_path,
                                      const std::string& /*expected_kind*/) const {
  auto found = assets_.find(logical_path);
  if (found != assets_.end()) {
    return ResolveResult::ok(found->second);
  }
  // Extension 8.3 要求内存 fixture 给出与真实目录**相同**的三分判定：完全一致 OK；
  // 仅大小写折叠后相等 CASE_MISMATCH（PXL008）；否则 MISSING（PXL009）。保存的键就是原始
  // 拼写，所以折叠后能对上就说明"拼写不符"而不是"不存在"——这不需要宿主文件系统。
  const std::string folded = ascii_lower(logical_path);
  for (const auto& entry : assets_) {
    if (ascii_lower(entry.first) == folded) {
      return ResolveResult::of(ResolveStatus::kCaseMismatch);
    }
  }
  return ResolveResult::of(ResolveStatus::kMissing);
}

namespace {

// 目录项名 -> UTF-8 字节串见 core/utf8 的 path_to_utf8：不走 path::string()（Windows 上按
// 活动代码页转换，非 ASCII 名字会退化成 '?'）。这里只保留一个短别名。
std::string to_bytes(const fs::path& name) { return path_to_utf8(name); }

std::vector<std::string> split_segments(const std::string& logical_path) {
  std::vector<std::string> segments;
  std::string current;
  for (char ch : logical_path) {
    if (ch == '/') {
      segments.push_back(current);
      current.clear();
      continue;
    }
    current.push_back(ch);
  }
  segments.push_back(current);
  return segments;
}

[[noreturn]] void throw_io(const std::string& detail) { throw IoException{detail}; }

// Compare whole components. On Windows two spellings can denote either the
// same directory or two distinct directories, depending on the parent.
// The verbatim \\?\ (or \\?\UNC\) spelling and its plain form are the same
// path for component alignment; identity probes still open the extended spelling so a
// trailing dot in a component is not folded away by Win32 normalization.
bool is_within(const fs::path& candidate, const fs::path& root) {
  const fs::path plain_candidate = plain_path(candidate);
  const fs::path plain_root = plain_path(root);
  auto part = plain_candidate.begin();
#ifdef _WIN32
  fs::path prefix, base_prefix;
#endif
  for (auto base = plain_root.begin(); base != plain_root.end(); ++base, ++part) {
    if (part == plain_candidate.end() || *part == "." || *part == "..") return false;
#ifdef _WIN32
    prefix /= *part;
    base_prefix /= *base;
    // A drive name alone or a UNC path without its share cannot be opened.
    const bool unc_server = base_prefix.root_name().native().size() > 2
        && !base_prefix.has_relative_path();
    if (!unc_server && prefix.is_absolute() && base_prefix.is_absolute()
        && prefix != base_prefix) {
      FileHandle a, b;
      open_identity(prefix, &a);
      open_identity(base_prefix, &b);
      if (!same_identity(a, b)) return false;
    }
#else
    if (*part != *base) return false;
#endif
  }
#ifdef _WIN32
  if (!prefix.is_absolute()) return false;
#endif
  return true;
}

#ifndef _WIN32
int open_identity(const fs::path& path, FileHandle* out) {
  out->fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
  return out->valid() ? 0 : errno;
}
#endif

// The path was already checked: disappearance or a new link is a replacement,
// whereas permissions and other host failures must keep their I/O diagnostic.
bool open_checked_identity(const fs::path& path, FileHandle* out) {
  const auto code = open_identity(path, out);
  if (code == 0) return true;
#ifdef _WIN32
  if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND
      || code == ERROR_DIRECTORY || code == ERROR_CANT_RESOLVE_FILENAME) return false;
  const std::string why = "GetLastError=" + std::to_string(code);
#else
  if (code == ENOENT || code == ENOTDIR || code == ELOOP) return false;
  const std::string why = std::strerror(code);
#endif
  throw_io("打开已验证路径失败: " + diagnostic_text(path) + ": " + why);
}

bool matches_validated_object(const FileHandle& file, const FileHandle& expected) {
#ifdef _WIN32
  return same_identity(file, expected);
#else
  struct stat opened {}, validated {};
  return expected.valid() && ::fstat(file.fd, &opened) == 0
      && ::fstat(expected.fd, &validated) == 0
      && (S_ISREG(validated.st_mode) || S_ISDIR(validated.st_mode))
      && opened.st_dev == validated.st_dev && opened.st_ino == validated.st_ino;
#endif
}

// Resolve each link before consuming the remaining components. A final
// canonical path alone loses both dangling links and hops that leave and reenter root.
bool walk_inside(const fs::path& path, const fs::path& root, fs::path& current,
                 unsigned& hops, bool& missing, const FileHandle* parent = nullptr) {
  // 绝对路径按普通拼写对齐分量：verbatim 根的前缀在 MSVC 下拆成两个额外分量，而普通拼写
  // 没有它们；两种拼写指向同一个目录。current 仍从 verbatim 的 root 起步，所以后面
  // current / *part 保持扩展长度拼写。
  const fs::path plain = plain_path(path);
  auto part = plain.begin();
  if (path.is_absolute()) {
    const fs::path base = plain_path(root);
    if (!is_within(path, root)) return false;
    for (auto root_part = base.begin(); root_part != base.end(); ++root_part) ++part;
    current = root;
  } else if (path.has_root_path()) {
    return false;
  }
  for (; part != plain.end(); ++part) {
    if (part->empty() || *part == ".") continue;
    if (*part == "..") {
      const fs::path plain_current = plain_path(current);
      if (plain_current == plain_path(root)) return false;
      // 在普通拼写上求父目录再补回扩展拼写：verbatim 的 parent_path 会把盘符根
      // "\\?\E:\" 截成 "\\?\E:"（丢掉根分隔符），不能直接用于包含判定。
      current = extended_path(plain_current.parent_path());
      continue;
    }
    const fs::path next = current / *part;
    if (!missing) {
      fs::path lookup = next;
#ifndef _WIN32
      if (parent != nullptr) lookup = path_from_utf8(descriptor_path(*parent)) / *part;
#else
      // Win32 has no handle-relative open in the supported API.
      (void)parent;
      lookup = extended_path(lookup);
#endif
      parent = nullptr;
      std::error_code failure;
      const auto status = fs::symlink_status(lookup, failure);
      if (failure && !is_missing_error(failure)) {
        throw_io("查询路径失败: " + diagnostic_text(next) + ": " + error_message_utf8(failure));
      }
      missing = !fs::exists(status);
      bool link = fs::is_symlink(status);
#ifdef _WIN32
      // symlink_status does not expose every reparse tag. Inspect the entry
      // itself; never follow an opaque name redirect whose hops cannot be checked.
      if (!missing && !link) {
        FileHandle entry;
        entry.handle = CreateFileW(extended_path(next).c_str(), FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
            OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        FILE_BASIC_INFO basic{};
        if (!entry.valid() || !GetFileInformationByHandleEx(entry.handle, FileBasicInfo,
                                                             &basic, sizeof(basic))) {
          const DWORD code = GetLastError();
          if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) {
            missing = true;
          } else {
            throw_io("查询路径失败: " + diagnostic_text(next) + ": GetLastError=" + std::to_string(code));
          }
        } else if (basic.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
          FILE_ATTRIBUTE_TAG_INFO info{};
          if (!GetFileInformationByHandleEx(entry.handle, FileAttributeTagInfo, &info, sizeof(info))) {
            throw_io("查询重解析点失败: " + diagnostic_text(next) + ": GetLastError="
                     + std::to_string(GetLastError()));
          }
          link = info.ReparseTag == IO_REPARSE_TAG_MOUNT_POINT
              || info.ReparseTag == IO_REPARSE_TAG_SYMLINK;
          if (!link && IsReparseTagNameSurrogate(info.ReparseTag)) return false;
        }
      }
#endif
      if (link) {
        if (++hops > 40) throw_io("符号链接解析跳数超限: " + diagnostic_text(next));
        fs::path target = fs::read_symlink(lookup, failure);
        if (failure) {
          if (!is_missing_error(failure)) {
            throw_io("读取符号链接失败: " + diagnostic_text(next) + ": " + error_message_utf8(failure));
          }
          missing = true;
        } else {
#ifdef _WIN32
          // A junction may return an NT substitute name rather than a DOS path.
          auto native = target.native();
          if (native.compare(0, 4, LR"(\??\)") == 0
              || native.compare(0, 4, LR"(\\?\)") == 0) {
            native.erase(0, 4);
            if (native.compare(0, 4, LR"(UNC\)") == 0) native.replace(0, 4, LR"(\\)");
            if (native.size() < 2 || (native[1] != L':' && native[1] != L'\\')) return false;
            target = fs::path(native);
          }
          if (target.has_root_directory() && !target.has_root_name()) {
            target = plain_path(current).root_name() / target;
          }
#endif
          if (!walk_inside(target, root, current, hops, missing)) return false;
#ifdef _WIN32
          // Check the actual destination as well: a reparse record can have
          // separate print and substitute names.
          // fs::canonical 在 Windows 上会剥掉 verbatim 前缀；结果只用于身份比较，
          // open_identity 内部再补回扩展拼写，所以点/空格不会被规范化掉。
          const fs::path actual = fs::canonical(extended_path(next), failure);
          if (failure) {
            if (!missing || !is_missing_error(failure)) return false;
          } else {
            if (!is_within(actual, root)) return false;
            FileHandle destination, checked;
            open_identity(actual, &destination);
            open_identity(current, &checked);
            if (!same_identity(destination, checked)) return false;
          }
#endif
          continue;
        }
      }
    }
    current = next;
  }
  return true;
}

bool escapes_root(const fs::path& path, const fs::path& root) {
  fs::path current = root;
  unsigned hops = 0;
  bool missing = false;
  return !walk_inside(path, root, current, hops, missing);
}

// 枚举**整个**目录，不因先遇到逐字节相同的目录项而提前返回：调用方既要知道精确项是否存在，
// 也要拿到全部仅大小写折叠命中的兄弟项。同一段可能同时有精确项与折叠兄弟（区分大小写的
// 文件系统上 root/parts/ 与 root/Parts/ 并存），精确分支后面走不通时还得继续试折叠分支。
// 返回 kOk 表示精确项存在（folded_out 仍填好其余折叠兄弟）；只有折叠命中返回 kCaseMismatch；
// 两者都没有返回 kMissing。folded_out 始终按排序去重后的顺序填充，与枚举顺序无关。
ResolveStatus match_segment(const fs::path& current, const fs::path& root,
                            const fs::path& checked, const std::string& segment, FileHandle& dir,
                            std::vector<std::string>* folded_out) {
  const auto missing = [&] {
    return escapes_root(current, root)
        ? ResolveStatus::kEscape : ResolveStatus::kMissing;
  };
#ifdef _WIN32
  dir.handle = CreateFileW(extended_path(current).c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (!dir.valid()) {
    const DWORD code = GetLastError();
    if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND
        || code == ERROR_DIRECTORY) return missing();
    throw_io("打开目录失败: " + diagnostic_text(current) + ": GetLastError=" + std::to_string(code));
  }
#else
  dir.fd = ::open(current.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (!dir.valid()) {
    const int code = errno;
    if (code == ENOENT || code == ENOTDIR) return missing();
    throw_io("打开目录失败: " + diagnostic_text(current) + ": " + std::strerror(code));
  }
#endif
  fs::path real;
  std::string why;
  if (!handle_real_path(dir, &real, &why)) throw_io(why + ": " + diagnostic_text(current));
  if (!is_within(real, root)) return ResolveStatus::kEscape;

  bool exact = false;
  const std::string folded_segment = ascii_lower(segment);
  std::vector<std::string> folded_matches;
  const auto match = [&](const fs::path& filename) {
    const std::string name = to_bytes(filename);
    if (name == segment) {
      exact = true;
      return;
    }
    if (ascii_lower(name) == folded_segment) folded_matches.push_back(name);
  };
  const auto finish = [&]() {
    const bool any_folded = !folded_matches.empty();
    if (folded_out != nullptr) {
      std::sort(folded_matches.begin(), folded_matches.end());
      folded_matches.erase(std::unique(folded_matches.begin(), folded_matches.end()),
                           folded_matches.end());
      *folded_out = std::move(folded_matches);
    }
    if (exact) return ResolveStatus::kOk;
    return any_folded ? ResolveStatus::kCaseMismatch : ResolveStatus::kMissing;
  };
#ifdef _WIN32
  FILE_STANDARD_INFO info{};
  if (!GetFileInformationByHandleEx(dir.handle, FileStandardInfo, &info, sizeof(info))) {
    throw_io("查询目录类型失败: " + diagnostic_text(current));
  }
  if (!info.Directory) return ResolveStatus::kMissing;
#endif
  FileHandle expected;
  if (!open_checked_identity(checked, &expected) || !matches_validated_object(dir, expected)) {
    return ResolveStatus::kEscape;
  }

#ifdef _WIN32
  alignas(FILE_ID_BOTH_DIR_INFO) unsigned char buffer[4096];
  while (GetFileInformationByHandleEx(dir.handle, FileIdBothDirectoryInfo, buffer,
                                     sizeof(buffer))) {
    for (std::size_t offset = 0;;) {
      FILE_ID_BOTH_DIR_INFO entry{};
      constexpr std::size_t header_size = offsetof(FILE_ID_BOTH_DIR_INFO, FileName);
      std::memcpy(&entry, buffer + offset, header_size);
      std::wstring name(entry.FileNameLength / sizeof(wchar_t), L'\0');
      std::memcpy(name.data(), buffer + offset + header_size, entry.FileNameLength);
      match(fs::path(name));
      if (entry.NextEntryOffset == 0) break;
      offset += entry.NextEntryOffset;
    }
  }
  const DWORD code = GetLastError();
  if (code != ERROR_NO_MORE_FILES) {
    throw_io("枚举目录失败: " + diagnostic_text(current) + ": GetLastError=" + std::to_string(code));
  }
#else
  // /proc/self/fd/N resolves to the open directory, even if its original name is replaced.
  std::error_code failure;
  fs::directory_iterator iterator(descriptor_path(dir), failure);
  const fs::directory_iterator end;
  for (; !failure && iterator != end; iterator.increment(failure)) {
    match(iterator->path().filename());
  }
  if (failure) throw_io("枚举目录失败: " + diagnostic_text(current) + ": " + error_message_utf8(failure));
#endif
  return finish();
}

// 逐段解析的状态：实际路径（current）、已校验路径（checked）与链接跳数。
struct ResolveWalk {
  fs::path current;
  fs::path checked;
  unsigned hops = 0;
  bool missing = false;
  bool folded = false;
};

// 目录身份：同一个目录经不同的大小写别名到达时身份相同，用来记住「该目录 + 该剩余路径」
// 已经搜过且失败，避免歧义分支沿符号链接别名指数级重复搜索（契约 2）。
struct DirectoryIdentity {
  std::uint64_t device = 0;
  std::uint64_t unit = 0;
  std::uint64_t high = 0;
  bool operator<(const DirectoryIdentity& other) const {
    if (device != other.device) return device < other.device;
    if (unit != other.unit) return unit < other.unit;
    return high < other.high;
  }
};

bool directory_identity(const FileHandle& dir, DirectoryIdentity* out) {
#ifdef _WIN32
  FILE_ID_INFO info{};
  if (!GetFileInformationByHandleEx(dir.handle, FileIdInfo, &info, sizeof(info))) return false;
  std::uint64_t low = 0;
  std::uint64_t high = 0;
  std::memcpy(&low, info.FileId.Identifier, sizeof(low));
  std::memcpy(&high, info.FileId.Identifier + sizeof(low), sizeof(high));
  out->device = info.VolumeSerialNumber;
  out->unit = low;
  out->high = high;
  return true;
#else
  struct stat info {};
  if (::fstat(dir.fd, &info) != 0 || info.st_ino == 0) return false;
  out->device = static_cast<std::uint64_t>(info.st_dev);
  out->unit = static_cast<std::uint64_t>(info.st_ino);
  out->high = 0;
  return true;
#endif
}

bool path_directory_identity(const fs::path& path, DirectoryIdentity* out) {
  FileHandle dir;
#ifdef _WIN32
  dir.handle = CreateFileW(extended_path(path).c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
#else
  dir.fd = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
#endif
  if (!dir.valid()) return false;
  return directory_identity(dir, out);
}

// 已完成的一次失败搜索。键是目录身份 + 剩余路径的起点（index）+ 累计的链接跳数与
// 悬垂标志；只记失败（MISSING / kEscape），成功分支返回后不会再次搜索。
struct SearchKey {
  DirectoryIdentity directory;
  std::size_t index = 0;
  unsigned hops = 0;
  bool missing = false;
  bool operator<(const SearchKey& other) const {
    if (directory < other.directory) return true;
    if (other.directory < directory) return false;
    if (index != other.index) return index < other.index;
    if (hops != other.hops) return hops < other.hops;
    return missing < other.missing;
  }
};

using WalkMemo = std::map<SearchKey, ResolveStatus>;

#ifndef _WIN32
// 走到下一段前，父目录句柄已经关掉。POSIX 的 walk_inside 用父句柄把第一段查找锚定在
// 已校验的目录对象上；这里按 match_segment 的同一组检查重新打开并复核，这样显式栈上
// 不必为每一层保留一个打开的目录 fd（默认 RLIMIT_NOFILE 只有 1024）。
// 父目录在两次打开之间消失时按缺失处理；逃出根或身份不符仍按 escape。
ResolveStatus open_walk_parent(const fs::path& current, const fs::path& root,
                               const fs::path& checked, FileHandle* dir) {
  const auto missing = [&] {
    return escapes_root(current, root) ? ResolveStatus::kEscape : ResolveStatus::kMissing;
  };
  dir->fd = ::open(current.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (!dir->valid()) {
    const int code = errno;
    if (code == ENOENT || code == ENOTDIR) return missing();
    throw_io("打开目录失败: " + diagnostic_text(current) + ": " + std::strerror(code));
  }
  fs::path real;
  std::string why;
  if (!handle_real_path(*dir, &real, &why)) throw_io(why + ": " + diagnostic_text(current));
  if (!is_within(real, root)) return ResolveStatus::kEscape;
  FileHandle expected;
  if (!open_checked_identity(checked, &expected) || !matches_validated_object(*dir, expected)) {
    return ResolveStatus::kEscape;
  }
  return ResolveStatus::kOk;
}
#endif

// 解析剩余各段。某段先试逐字节相同的名字（若有）；它缺失或在后续段走不通，再把
// **所有**仅大小写折叠命中的兄弟项按固定（排序后）顺序试一遍：任一支能走到完整文件
// 即 kOk（调用方据此报 CASE_MISMATCH），一支都不行才是 MISSING。结果因此与文件系统
// 枚举顺序无关。
// 每进入一个「目录 + 剩余路径起点」先查记忆（目录身份 + index + 链接跳数 + 悬垂标志）：
// 失败（kMissing / kEscape）记下来，经别名或路径收敛再次到达同一状态时直接复用，
// 避免歧义分支指数级重复搜索；成功分支不缓存。
//
// 显式帧栈迭代：歧义段的每个候选压一帧继续向后的段，帧里不保存任何 FileHandle。
// 进入歧义候选前才（在 POSIX 上）重开并复核父目录句柄，walk_inside 返回后立刻关闭，
// 因此路径深度不再消耗调用栈，也不再每层占一个目录 fd（RLIMIT_NOFILE/EMFILE）。
// 单候选段在同一帧内推进，与递归版的行为逐点一致。
ResolveStatus walk_segments(const std::vector<std::string>& segments, std::size_t start_index,
                            const fs::path& root, const ResolveWalk& state, ResolveWalk* found,
                            WalkMemo* memo) {
  struct WalkFrame {
    ResolveWalk state{};
    std::size_t index = 0;
    bool entered = false;
    bool identified = false;
    SearchKey key{};
    std::vector<std::pair<std::string, bool>> candidates{};
    std::size_t pos = 0;
    bool escaped = false;
  };
  std::vector<WalkFrame> stack;
  stack.reserve(segments.size() + 1);
  stack.push_back(WalkFrame{state, start_index});

  // 结束栈顶帧并把失败交给父帧的候选循环。父帧还有候选就返回 kOk 让主循环继续；
  // 全部祖先都耗尽时返回最终状态（失败状态只有 kMissing/kEscape）。
  // 每个非 OK 状态在弹出时按该帧进入时算好的键记忆，和递归版的 remember 一致。
  const auto propagate_failure = [&](ResolveStatus status) -> ResolveStatus {
    while (true) {
      WalkFrame failing = std::move(stack.back());
      stack.pop_back();
      if (failing.identified && status != ResolveStatus::kOk) {
        (*memo)[failing.key] = status;
      }
      if (stack.empty()) return status;
      WalkFrame& parent = stack.back();
      if (status == ResolveStatus::kEscape) parent.escaped = true;
      if (parent.pos < parent.candidates.size()) return ResolveStatus::kOk;
      status = parent.escaped ? ResolveStatus::kEscape : ResolveStatus::kMissing;
    }
  };

  for (;;) {
    WalkFrame& frame = stack.back();
    if (frame.index >= segments.size()) {
      *found = frame.state;
      return ResolveStatus::kOk;
    }
    if (!frame.entered) {
      DirectoryIdentity identity;
      frame.identified = path_directory_identity(frame.state.current, &identity);
      if (frame.identified) {
        frame.key = SearchKey{identity, frame.index, frame.state.hops, frame.state.missing};
        const auto remembered = memo->find(frame.key);
        if (remembered != memo->end()) {
          const ResolveStatus status = propagate_failure(remembered->second);
          if (status != ResolveStatus::kOk) return status;
          continue;
        }
      }
      const std::string& segment = segments[frame.index];
      if (segment.empty() || segment == "." || segment == "..") {
        const ResolveStatus status = propagate_failure(ResolveStatus::kEscape);
        if (status != ResolveStatus::kOk) return status;
        continue;
      }
      std::vector<std::string> folded;
      ResolveStatus spelling;
      {
        // 目录句柄只活到候选表建好：任何下降之前必须关掉，帧里不存句柄。
        FileHandle dir;
        spelling =
            match_segment(frame.state.current, root, frame.state.checked, segment, dir, &folded);
      }
      if (spelling == ResolveStatus::kEscape) {
        const ResolveStatus status = propagate_failure(ResolveStatus::kEscape);
        if (status != ResolveStatus::kOk) return status;
        continue;
      }
      // 精确项（若有）排第一：整条路径逐字节一致优先于任何折叠分支。精确分支在后面某段
      // 走不通时，仍要按排序顺序试本段的折叠兄弟项——否则区分大小写的文件系统上存在一个
      // 无关的空目录项（root/parts/ 与 root/Parts/ 并存）就会把 CASE_MISMATCH 变成 MISSING。
      frame.candidates.clear();
      if (spelling == ResolveStatus::kOk) frame.candidates.emplace_back(segment, false);
      for (const std::string& name : folded) frame.candidates.emplace_back(name, true);
      if (frame.candidates.empty()) {
        const ResolveStatus status = propagate_failure(ResolveStatus::kMissing);
        if (status != ResolveStatus::kOk) return status;
        continue;
      }
      frame.pos = 0;
      frame.escaped = false;
      frame.entered = true;
    }

    const bool last = frame.index + 1 == segments.size();
    const bool single = frame.candidates.size() == 1;
    // 末段必须是**常规文件**才算走通：只消费完所有段不算数。否则 root/PARTS/icon.pxl/
    // （目录）会在第一个折叠候选上返回 kOk，调用方看到「不是常规文件」就报 MISSING，
    // 而后面还有一个 root/Parts/icon.pxl 常规文件——结果取决于排序，Java/Python 报的是
    // CASE_MISMATCH/PXL008。所以终态判定属于每条候选分支自己的终止条件。
    const auto terminal = [&](const ResolveWalk& walk) -> ResolveStatus {
      if (!last) return ResolveStatus::kOk;
      std::error_code failure;
      const bool regular = fs::is_regular_file(walk.current, failure);
      if (failure && !is_missing_error(failure)) {
        // 状态查询本身失败（权限、锁、设备异常）：不能当成「文件不存在」。
        throw_io("查询文件类型失败: " + diagnostic_text(walk.current) + ": "
                 + error_message_utf8(failure));
      }
      if (regular && !failure) return ResolveStatus::kOk;
      return escapes_root(walk.current, root)
          ? ResolveStatus::kEscape : ResolveStatus::kMissing;
    };

    bool handled = false;
    while (frame.pos < frame.candidates.size()) {
      const std::string& name = frame.candidates[frame.pos].first;
      const bool folded = frame.candidates[frame.pos].second;
      ResolveWalk next = frame.state;
      next.folded = frame.state.folded || folded;
      const fs::path candidate_path = path_from_utf8(name);
      ResolveStatus parent_status = ResolveStatus::kOk;
      bool walked = false;
#ifdef _WIN32
      // Win32 has no handle-relative open in the supported API; walk_inside ignores parent.
      walked = walk_inside(candidate_path, root, next.checked, next.hops, next.missing, nullptr);
#else
      {
        FileHandle parent;
        parent_status = open_walk_parent(frame.state.current, root, frame.state.checked, &parent);
        if (parent_status == ResolveStatus::kOk) {
          walked = walk_inside(candidate_path, root, next.checked, next.hops, next.missing,
                               &parent);
        }
      }
#endif
      if (parent_status != ResolveStatus::kOk) {
        // 重新打开/复核失败只在竞态下发生：按得到的判定处理，不把消失的父目录硬说成逃逸。
        if (single) {
          const ResolveStatus result = propagate_failure(parent_status);
          if (result != ResolveStatus::kOk) return result;
          handled = true;
          break;
        }
        if (parent_status == ResolveStatus::kEscape) frame.escaped = true;
        ++frame.pos;
        continue;
      }
      if (!walked) {
        if (single) {
          const ResolveStatus result = propagate_failure(ResolveStatus::kEscape);
          if (result != ResolveStatus::kOk) return result;
          handled = true;
          break;
        }
        frame.escaped = true;
        ++frame.pos;
        continue;
      }
      next.current = frame.state.current / candidate_path;
      if (last) {
        const ResolveStatus status = terminal(next);
        if (status == ResolveStatus::kOk) {
          if (single) {
            frame.state = std::move(next);
            ++frame.index;
            frame.entered = false;
            frame.candidates.clear();
            frame.pos = 0;
            frame.escaped = false;
            handled = true;
            break;
          }
          *found = std::move(next);
          return ResolveStatus::kOk;
        }
        if (single) {
          const ResolveStatus result = propagate_failure(status);
          if (result != ResolveStatus::kOk) return result;
          handled = true;
          break;
        }
        // 目录/缺失的末段不返回 kOk：继续试剩下的候选分支。
        if (status == ResolveStatus::kEscape) frame.escaped = true;
        ++frame.pos;
        continue;
      }
      if (single) {
        frame.state = std::move(next);
        ++frame.index;
        frame.entered = false;
        frame.candidates.clear();
        frame.pos = 0;
        frame.escaped = false;
        handled = true;
        break;
      }
      // 歧义段：每个候选压入一个处理 index+1 的子帧；父帧的 pos 已推进，子帧失败返回后
      // 继续试下一个候选（成功则整个解析立即以 kOk 收束）。
      const std::size_t child_index = frame.index + 1;
      ++frame.pos;
      stack.push_back(WalkFrame{std::move(next), child_index});
      handled = true;
      break;
    }
    if (handled) continue;
    const ResolveStatus status = propagate_failure(
        frame.escaped ? ResolveStatus::kEscape : ResolveStatus::kMissing);
    if (status != ResolveStatus::kOk) return status;
  }
}

}  // namespace

FileResolver FileResolver::rooted_at(const std::string& root, ReadSources* sources) {
  // root 是 UTF-8 文本：必须显式解成原生路径（Windows 上 u8path -> UTF-16），不能走 ACP。
  return rooted_at(path_from_utf8(root), sources);
}

FileResolver FileResolver::rooted_at(const std::filesystem::path& root, ReadSources* sources) {
  std::error_code failure;
#ifdef _WIN32
  // Windows 上普通 Win32 路径会把分量末尾的点/空格削掉：`roots.` 会被当成 `roots`，
  // 于是带尾点的根目录解析到另一个目录（release 复审 F45-03）。凡是需要扩展拼写的根，
  // 绝对化只能用**词法**拼接（fs::absolute / fs::canonical 会走 GetFullPathNameW 剥点）。
  const bool extended_root = path_needs_extended(root);
  fs::path absolute;
  if (root.is_absolute()) {
    absolute = extended_root ? root.lexically_normal() : root;
  } else if (extended_root) {
    std::error_code cwd_failure;
    const fs::path cwd = fs::current_path(cwd_failure);
    if (cwd_failure) {
      throw_io("asset root 路径不可解析: " + diagnostic_text(root));
    }
    absolute = (cwd / root).lexically_normal();
  } else {
    absolute = fs::absolute(root, failure);
    if (failure) {
      throw_io("asset root 路径不可解析: " + diagnostic_text(root));
    }
  }
  const fs::path probe = extended_root ? extended_path(absolute) : absolute;
  if (!fs::is_directory(probe, failure) || failure) {
    throw_io("asset root 不是目录: " + diagnostic_text(absolute));
  }
  fs::path real = fs::canonical(probe, failure);
  if (failure) {
    throw_io("asset root 真实路径不可解析: " + diagnostic_text(absolute));
  }
  // 根目录按原生路径保存：不经过 UTF-8 往返（Windows 上名字可能含未配对代理项，
  // 转成 UTF-8 会变成 U+FFFD 指向另一个目录）。
  // Windows 上存扩展长度拼写：fs::canonical 会剥掉 \\?\ 前缀，之后 root_ / part
  // 走普通 Win32 规范化，把分量末尾的点/空格吃掉（x.png. 打开成 x.png）。
  return FileResolver(extended_path(real), sources);
#else
  // 已经是绝对路径的 verbatim 根不能再交给 fs::absolute：Windows 上它走
  // GetFullPathNameW，会把扩展路径分量末尾的点/空格规范化掉，指向另一个目录。
  fs::path absolute = root.is_absolute() ? root : fs::absolute(root, failure);
  if (failure) {
    throw_io("asset root 路径不可解析: " + diagnostic_text(root));
  }
  if (!fs::is_directory(absolute, failure) || failure) {
    throw_io("asset root 不是目录: " + diagnostic_text(absolute));
  }
  fs::path real = fs::canonical(absolute, failure);
  if (failure) {
    throw_io("asset root 真实路径不可解析: " + diagnostic_text(absolute));
  }
  // 根目录按原生路径保存：不经过 UTF-8 往返（Windows 上名字可能含未配对代理项，
  // 转成 UTF-8 会变成 U+FFFD 指向另一个目录）。
  // Windows 上存扩展长度拼写：fs::canonical 会剥掉 \?\ 前缀，之后 root_ / part
  // 走普通 Win32 规范化，把分量末尾的点/空格吃掉（x.png. 打开成 x.png）。
  return FileResolver(extended_path(real), sources);
#endif
}

ResolveResult FileResolver::resolve(const std::string& logical_path,
                                    const std::string& expected_kind) const {
  return resolve_file(logical_path, expected_kind, false);
}

ResolveResult FileResolver::resolve_png_for_diagnostics(const std::string& logical_path) const {
  return resolve_file(logical_path, "png", true);
}

ResolveResult FileResolver::resolve_file(const std::string& logical_path,
                                         const std::string& expected_kind, bool prefix_only) const {
  if (logical_path.empty()) {
    throw_io("logicalPath 为空");
  }
  const fs::path& root = root_;
  const std::vector<std::string> segments = split_segments(logical_path);
  ResolveWalk found;
  WalkMemo memo;
  const ResolveStatus walked = walk_segments(
      segments, 0, root, ResolveWalk{root, root, 0, false, false}, &found, &memo);
  if (walked != ResolveStatus::kOk) return ResolveResult::of(walked);
  const fs::path current = found.current;
  const fs::path checked = found.checked;
  const bool folded_any = found.folded;

  std::error_code failure;
  const bool regular = fs::is_regular_file(current, failure);
  if (failure && !is_missing_error(failure)) {
    // 状态查询本身失败（权限、锁、设备异常）：同样的道理，不能当成"文件不存在"。
    throw_io("查询文件类型失败: " + diagnostic_text(current) + ": " + error_message_utf8(failure));
  }
  if (!regular || failure) {
    if (escapes_root(current, root)) {
      return ResolveResult::of(ResolveStatus::kEscape);
    }
    return ResolveResult::of(ResolveStatus::kMissing);
  }
  // (2)(3) 包含判定必须落在**实际打开的那个对象**上：上面的路径级检查只是提前拒绝，
  // 从"检查通过"到"按路径打开"之间存在窗口（中间目录被换成指向根外的符号链接）。
  // 先固定校验所得目标的身份，再从实际读取句柄检查真实路径和文件身份。
  // 此后的字节读取只通过已经校验的句柄。
  FileHandle expected, file;
  if (!open_checked_identity(checked, &expected)) return ResolveResult::of(ResolveStatus::kEscape);
  std::string handle_why;
  switch (open_for_read(current, &file, &handle_why)) {
    case OpenOutcome::kOpened:
      break;
    case OpenOutcome::kMissing:
      return ResolveResult::of(escapes_root(current, root)
                                   ? ResolveStatus::kEscape : ResolveStatus::kMissing);
    case OpenOutcome::kFailure:
      // 权限、锁、非常规文件：宿主 I/O 条件，按 CLI001/exit 4 传播，不折成 PXL009。
      throw_io(handle_why + ": " + diagnostic_text(current));
  }
  fs::path real;
  if (!handle_real_path(file, &real, &handle_why)) throw_io(handle_why + ": " + diagnostic_text(current));
  if (!is_within(real, root) || !matches_validated_object(file, expected)) {
    return ResolveResult::of(ResolveStatus::kEscape);
  }
  if (folded_any) {
    // 整条路径存在、在 root 内、类型也对，只是拼写只能靠大小写折叠对上——这才是
    // CASE_MISMATCH（PXL008）。此前在读字节之前就返回，省掉无谓的 I/O。
    return ResolveResult::of(ResolveStatus::kCaseMismatch);
  }
  // 先看大小再读：超大文件在整块读取之前就必须被分类。
  std::uintmax_t size = 0;
  if (!handle_size(file, &size, &handle_why)) {
    throw_io(handle_why + ": " + diagnostic_text(real));
  }
  if (!prefix_only && size > static_cast<std::uintmax_t>(kMaxDocBytes)) {
    std::string head;
    if (!handle_head(file, &head, 8)) {
      throw_io("读取文件失败: " + diagnostic_text(real));
    }
    const bool png = looks_like_png(head);
    // 先按签名判类型，再报 PXL 文档的字节上限（Extension §11.1）。
    if (expected_kind == "pxl" || !png) {
      ResolveResult result = ResolveResult::of(ResolveStatus::kOk);
      result.too_large = (expected_kind == "pxl" && png) || expected_kind == "png";
      result.over_limit = expected_kind != "png";
      return result;
    }
  }
  std::string bytes;
  // 文件可能在取大小后继续增长。PXL 最多读上限加一个探测字节，PNG 不受此限制。
  switch (handle_read_all(file, expected_kind == "pxl" ? kMaxDocBytes : 0, prefix_only, &bytes)) {
    case ReadOutcome::kFailure:
      throw_io("读取文件失败: " + diagnostic_text(real));
    case ReadOutcome::kOverLimit: {
      ResolveResult result = ResolveResult::of(ResolveStatus::kOk);
      result.too_large = looks_like_png(bytes);
      result.over_limit = true;
      return result;
    }
    case ReadOutcome::kComplete:
      break;
  }
  if (prefix_only && size > static_cast<std::uintmax_t>(kMaxDocBytes) && !looks_like_png(bytes)) {
    ResolveResult result = ResolveResult::of(ResolveStatus::kOk);
    result.too_large = true;
    return result;
  }
  if (sources_ != nullptr) sources_->emplace_back(logical_path, std::move(real));
  return ResolveResult::ok(std::move(bytes));
}

}  // namespace texel
