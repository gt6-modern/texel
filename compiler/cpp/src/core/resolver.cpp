#include "core/resolver.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "core/doc.h"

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

namespace {

// ---------------------------------------------------------------- 按句柄校验
//
// 只校验路径字符串挡不住一件事：检查通过之后，本地参与者把中间目录换成指向根外的
// 符号链接，我们再按**路径名**打开——读到的就是根外文件（spec/PXL.md:1514-1515）。
// 所以安全判定必须落在**真正打开的那个对象**上：先打开，再从对象取真实路径，再判包含。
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

bool open_for_read(const fs::path& path, FileHandle* out) {
  out->handle = CreateFileW(path.wstring().c_str(), GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  return out->valid();
}

bool handle_real_path(const FileHandle& file, fs::path* out, std::string* why) {
  wchar_t buffer[4096];
  const DWORD length = GetFinalPathNameByHandleW(file.handle, buffer, 4096,
                                                 FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
  if (length == 0 || length >= 4096) {
    *why = "无法从句柄取真实路径";
    return false;
  }
  std::wstring text(buffer, length);
  // GetFinalPathNameByHandleW 返回 \?\ 前缀（长路径形式），比较前要剥掉。
  // 长路径形式的前缀是 4 个字符：反斜杠、反斜杠、问号、反斜杠。用字符数组比较，避免转义歧义。
  static const wchar_t kLongPrefix[] = {L'\\', L'\\', L'?', L'\\', 0};
  if (text.compare(0, 4, kLongPrefix) == 0) text.erase(0, 4);
  *out = fs::path(text);
  return true;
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
  return true;
}

bool handle_read_all(const FileHandle& file, std::string* out) {
  char chunk[65536];
  DWORD got = 0;
  out->clear();
  while (ReadFile(file.handle, chunk, sizeof(chunk), &got, nullptr) && got != 0) {
    out->append(chunk, static_cast<std::size_t>(got));
  }
  return true;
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

bool open_for_read(const fs::path& path, FileHandle* out) {
  // O_NOFOLLOW：最后一段本身是符号链接就直接失败（中间段由下面的句柄真实路径兜住）。
  out->fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  return out->valid();
}

bool handle_real_path(const FileHandle& file, fs::path* out, std::string* why) {
  char link[4096];
  const std::string via = "/proc/self/fd/" + std::to_string(file.fd);
  const ssize_t length = ::readlink(via.c_str(), link, sizeof(link) - 1);
  if (length <= 0) {
    *why = "无法从句柄取真实路径";
    return false;
  }
  link[length] = 0;
  *out = fs::path(std::string(link, static_cast<std::size_t>(length)));
  return true;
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

bool handle_read_all(const FileHandle& file, std::string* out) {
  char chunk[65536];
  out->clear();
  while (true) {
    const ssize_t got = ::read(file.fd, chunk, sizeof(chunk));
    if (got < 0) return false;
    if (got == 0) break;
    out->append(chunk, static_cast<std::size_t>(got));
  }
  return true;
}
#endif

std::string ascii_lower(std::string text) {
  for (char& ch : text) {
    if (ch >= 'A' && ch <= 'Z') {
      ch = static_cast<char>(ch - 'A' + 'a');
    }
  }
  return text;
}

}  // namespace

bool path_within(const std::string& candidate, const std::string& root, bool case_insensitive) {
  const fs::path candidate_path(candidate);
  const fs::path root_path(root);
  auto candidate_it = candidate_path.begin();
  for (auto root_it = root_path.begin(); root_it != root_path.end(); ++root_it, ++candidate_it) {
    if (candidate_it == candidate_path.end()) {
      return false;
    }
    const bool equal = case_insensitive
        ? ascii_lower(candidate_it->string()) == ascii_lower(root_it->string())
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
  // 逻辑名缺失与拼写不符在内存 resolver 里无法区分：只有真实目录才持有实际拼写。
  return ResolveResult::of(ResolveStatus::kMissing);
}

namespace {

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

// 本平台的文件系统是否大小写不敏感。Java 的 Path.startsWith 用的是文件系统语义：
// 在 Windows 上 'C:\ROOT\x' 属于根 'C:\root'，在 Linux 上不属于。
constexpr bool kCaseInsensitiveFs =
#ifdef _WIN32
    true;
#else
    false;
#endif

// 段级包含判断：'/a/bc' 不是 '/a/b' 的子路径，字符串前缀比较会误判。
bool is_within(const fs::path& candidate, const fs::path& root) {
  auto candidate_it = candidate.begin();
  for (auto root_it = root.begin(); root_it != root.end(); ++root_it, ++candidate_it) {
    if (candidate_it == candidate.end()) {
      return false;
    }
    if (kCaseInsensitiveFs) {
      if (ascii_lower(candidate_it->string()) != ascii_lower(root_it->string())) {
        return false;
      }
    } else if (*candidate_it != *root_it) {
      return false;
    }
  }
  return true;
}

bool escapes_root(const fs::path& path, const fs::path& root) {
  std::error_code failure;
  fs::path real = fs::canonical(path, failure);
  if (failure) {
    // 目标不存在：越界判定由调用方的悬空链接检查负责，这里不把缺失说成越界。
    return false;
  }
  return !is_within(real, root);
}

}  // namespace

FileResolver FileResolver::rooted_at(const std::string& root) {
  std::error_code failure;
  fs::path absolute = fs::absolute(fs::path(root), failure);
  if (failure) {
    throw_io("asset root 路径不可解析: " + root);
  }
  if (!fs::is_directory(absolute, failure) || failure) {
    throw_io("asset root 不是目录: " + absolute.string());
  }
  fs::path real = fs::canonical(absolute, failure);
  if (failure) {
    throw_io("asset root 真实路径不可解析: " + absolute.string());
  }
  return FileResolver(real.string());
}

ResolveResult FileResolver::resolve(const std::string& logical_path,
                                    const std::string& expected_kind) const {
  if (logical_path.empty()) {
    throw_io("logicalPath 为空");
  }
  const fs::path root(root_);
  fs::path current = root;
  for (const std::string& segment : split_segments(logical_path)) {
    if (segment.empty() || segment == "." || segment == "..") {
      return ResolveResult::of(ResolveStatus::kEscape);
    }
    // (1) 逐段校验实际拼写：目录里必须有逐字节相同的名字，不能靠 File.exists 之类的大小写折叠。
    bool exact = false;
    bool folded = false;
    std::error_code failure;
    fs::directory_iterator iterator(current, failure);
    if (failure) {
      return ResolveResult::of(ResolveStatus::kMissing);
    }
    for (const fs::directory_entry& entry : iterator) {
      const std::string name = entry.path().filename().string();
      if (name == segment) {
        exact = true;
        break;
      }
      if (ascii_lower(name) == ascii_lower(segment)) {
        folded = true;
      }
    }
    if (!exact) {
      return ResolveResult::of(folded ? ResolveStatus::kCaseMismatch : ResolveStatus::kMissing);
    }
    fs::path next = current / segment;
    // 越界必须在枚举下一段之前判掉，否则外部目录的存在性会泄露成 PXL009。
    if (escapes_root(next, root)) {
      return ResolveResult::of(ResolveStatus::kEscape);
    }
    current = next;
  }

  std::error_code failure;
  if (!fs::is_regular_file(current, failure) || failure) {
    // 悬空的外链仍必须报 ESCAPE，与目标存在时相同。
    std::error_code link_failure;
    if (fs::is_symlink(current, link_failure)) {
      fs::path target = fs::read_symlink(current, link_failure);
      if (!link_failure) {
        fs::path absolute_target = target.is_absolute() ? target : (current.parent_path() / target);
        fs::path normalized = absolute_target.lexically_normal();
        if (!is_within(normalized, root)) {
          return ResolveResult::of(ResolveStatus::kEscape);
        }
      }
    }
    return ResolveResult::of(ResolveStatus::kMissing);
  }
  // (2)(3) 包含判定必须落在**实际打开的那个对象**上：上面的路径级检查只是提前拒绝，
  // 从"检查通过"到"按路径打开"之间存在窗口（中间目录被换成指向根外的符号链接）。
  // 先打开，再从句柄取真实路径，再判包含——此后读的也是同一个句柄，窗口消失。
  FileHandle file;
  if (!open_for_read(current, &file)) {
    return ResolveResult::of(ResolveStatus::kMissing);
  }
  std::string handle_why;
  fs::path real;
  if (!handle_real_path(file, &real, &handle_why)) {
    throw_io(handle_why + ": " + current.string());
  }
  if (!is_within(real, root)) {
    return ResolveResult::of(ResolveStatus::kEscape);
  }
  // 先看大小再读：超大文件在整块读取之前就必须被分类。
  std::uintmax_t size = 0;
  if (!handle_size(file, &size, &handle_why)) {
    throw_io(handle_why + ": " + real.string());
  }
  if (size > static_cast<std::uintmax_t>(kMaxDocBytes)) {
    std::string head;
    if (!handle_head(file, &head, 8)) {
      throw_io("读取文件失败: " + real.string());
    }
    const bool png = looks_like_png(head);
    // 声明的 kind 与真实字节不符时，类型不符（PXL009）优先于 64 MiB 的文档字节边界：
    // Extension §11.1 说的是「声明 kind 与实际资源不符」，而 64 MiB 限的是 PXL **文档**。
    // 两侧顺序反过来就会出现「声明 png、实际是任意二进制、且超过 64 MiB」→ 报 PXL002 的分歧。
    if ("pxl" == expected_kind && png) {
      ResolveResult result = ResolveResult::of(ResolveStatus::kOk);
      result.too_large = true;
      result.over_limit = true;
      return result;
    }
    if ("png" == expected_kind && !png) {
      ResolveResult result = ResolveResult::of(ResolveStatus::kOk);
      result.too_large = true;
      return result;
    }
    if (!png) {
      ResolveResult result = ResolveResult::of(ResolveStatus::kOk);
      result.too_large = false;
      result.over_limit = true;
      return result;
    }
  }
  std::string bytes;
  if (!handle_read_all(file, &bytes)) {
    throw_io("读取文件失败: " + real.string());
  }
  return ResolveResult::ok(std::move(bytes));
}

}  // namespace texel