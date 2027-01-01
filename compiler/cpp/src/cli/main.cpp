#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <cstdio>
#include <fstream>
#include <thread>
#include <cstdlib>
#include <filesystem>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#include <map>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "cli/capabilities.h"
#include "core/doc.h"
#include "core/error.h"
#include "core/manifest.h"
#include "core/resolver.h"
#include "core/session.h"
#include "core/sha256.h"
#include "core/text.h"
#include "core/utf8.h"
#include "png/writer.h"
#include "raster/raster.h"

namespace {

const char* const kProgram = "texel-compiler-cpp";

// 路径诊断文本统一走 UTF-8：Windows 上 path::string() 按活动代码页转换，非 ACP 字符会退化成
// '?' 或替换字符；path_to_utf8 按 UTF-16 码元手工编码（未配对代理项写成 U+FFFD），
// POSIX 上返回原始字节。
std::string path_text(const std::filesystem::path& path) { return texel::path_to_utf8(path); }

// 宿主路径参数（--asset-root / -o / --deps）从 wmain 进来就保持原生形式（Windows 上是
// UTF-16 宽串），一直到 Options 与 resolver/publish 调用都不经过 UTF-8 往返：NTFS 允许
// 文件名里出现未配对的代理项，转成 UTF-8 会抛出（generic_u8string）或静默变成 U+FFFD
// 指向另一个文件。严格 UTF-8 转换只用于文本/逻辑参数（mode、入口逻辑路径、--bind 值）。
using NativeString = std::filesystem::path::string_type;
using NativeChar = NativeString::value_type;
using NativeKey = std::filesystem::path::string_type;

NativeKey ascii_key(const char* text) {
  NativeKey out;
  for (; *text != '\0'; ++text) {
    out.push_back(static_cast<NativeChar>(static_cast<unsigned char>(*text)));
  }
  return out;
}

bool native_equals(const NativeString& value, const char* ascii) {
  std::size_t index = 0;
  for (; ascii[index] != '\0'; ++index) {
    if (index >= value.size()
        || value[index] != static_cast<NativeChar>(static_cast<unsigned char>(ascii[index]))) {
      return false;
    }
  }
  return index == value.size();
}

// 文本参数严格转 UTF-8：Windows 上未配对的 UTF-16 代理项不是合法 Unicode，报用法错误
// （CLI004）；POSIX 上参数本来就是字节串，原样使用。
bool native_to_utf8_strict(const NativeString& value, std::string* out) {
#ifdef _WIN32
  return texel::utf16_to_utf8_strict(value.c_str(), value.size(), out);
#else
  *out = value;
  return true;
#endif
}

// R11-01：Win32 也接受正斜杠拼写的扩展前缀 `//?/...`。统一规范化为标准 `\\?\...`
// 拼写（并统一分隔符），后续所有路径辅助函数只管一种 verbatim 前缀，逐字语义与
// `\\?\` 完全相同；否则只有建目录逻辑认得 `//?/`，身份判定与发布会折掉尾点。
std::filesystem::path normalize_verbatim_prefix(const std::filesystem::path& path) {
#ifdef _WIN32
  const NativeString& native = path.native();
  if (native.size() >= 4 && native[0] == L'/' && native[1] == L'/'
      && native[2] == L'?' && native[3] == L'/') {
    NativeString text = native;
    for (NativeChar& unit : text) {
      if (unit == L'/') unit = L'\\';
    }
    return std::filesystem::path(text);
  }
#endif
  return path;
}

// 仅用于诊断：未配对代理项换成 U+FFFD（不会抛异常）。
std::string native_to_utf8_display(const NativeString& value) {
#ifdef _WIN32
  return texel::utf16_to_utf8(value.c_str(), value.size());
#else
  return value;
#endif
}

std::string usage_text() {
  return std::string("usage: texel-compiler-cpp capabilities --json\n")
      + "       texel-compiler-cpp compile ENTRY --asset-root ROOT -o OUT\n"
      + "       texel-compiler-cpp check ENTRY --asset-root ROOT\n"
      + "\n"
      + "  ENTRY              入口逻辑路径(相对 --asset-root),compile/check 用\n"
      + "  --asset-root ROOT  资产根目录,compile/check 用\n"
      + "  --bind name=value  给入口参数绑一个值,可重复\n"
      + "  --deps FILE        写出依赖清单,FILE 为 - 时写到标准输出\n"
      + "  -o, --out OUT      输出路径\n"
      + "  --json             只与 capabilities 合用:打印能力档案\n"
      + "  --                 其后的参数一律视为位置参数(入口逻辑路径可以 - 开头)\n"
      + "\n"
      + "一次调用只编译一个入口;批量请由构建脚本(UE 的 UAT 前置步骤、Unity 的\n"
      + "IPreprocessBuildWithReport)逐个驱动,这样每个资产的失败也不会拖垮整批。\n"
      + "compile 必须显式给 -o;check 不接受输出路径。\n";
}

// 退出码取自 Main.java：2 用法(CLI002/CLI004)、3 PXL 语义错、4 宿主 I/O(CLI001/CLI003)。
// 用法错误的文本里可能混入用户输入（未知子命令、未知选项、--bind 的取值），I/O 细节来自
// 宿主，两者都可能带换行或 U+2028/2029。诊断按行消费，所以这两个边界同样要转义。
int usage(const std::string& message) {
  const std::string line = message.rfind("CLI00", 0) == 0 ? message : "CLI004: " + message;
  std::fprintf(stderr, "%s: %s\n", kProgram, texel::escape_line(line).c_str());
  return 2;
}

int io_failure(const std::string& code, const std::string& detail) {
  std::fprintf(stderr, "%s: %s: I/O 失败: %s\n", kProgram, code.c_str(),
               texel::escape_line(detail).c_str());
  return 4;
}

int format_failure(const texel::PxlError& error) {
  // 诊断是**按行**消费的：细节里若混进用户输入带来的换行（例如 encoding 写成 "zz\nqq"），
  // 一行诊断就会变成两行，调用方会收到一条没有错误码的伪记录。转义用 core 里的共享实现
  // （它同时处理 NUL 与 U+2028/U+2029，局部副本漏掉的那几个码点正是问题所在）。
  std::fprintf(stderr, "%s: %s: %s\n", kProgram, error.code.c_str(),
               texel::escape_line(error.detail).c_str());
  return 3;
}


namespace {

// 临时文件名必须**每个进程各自唯一**：固定名 two builds writing the same target
// would interleave into one file and both exit 0. 名字不进产物，所以用 pid + 计数器即可，
// 不需要随机数，也不违反「输出确定性」（契约 2 约束的是产物内容）。
std::string unique_suffix() {
#ifdef _WIN32
  const unsigned long pid = static_cast<unsigned long>(GetCurrentProcessId());
#else
  const unsigned long pid = static_cast<unsigned long>(getpid());
#endif
  static std::atomic<unsigned long> counter{0};
  return std::to_string(pid) + "-" + std::to_string(counter.fetch_add(1));
}

// 一次写盘 = 先 stage（写临时文件），再 commit（rename）。两个目标一起提交时，
// 任何一个失败都要把已经换上的旧文件换回去，否则「清单写失败但 PNG 是新的」就是
// 一份自相矛盾的产物。
struct Staged {
  std::filesystem::path target;
  std::filesystem::path temp;
  std::filesystem::path backup;
  bool had_target = false;
  bool committed = false;
};

// 暂存文件必须**独占创建**：输出目录可能对他人可写，攻击者可以预置一个
// `.texel-tmp.<pid>-<n>` 符号链接指向编译器有写权限的源文件；fopen"wb" 会跟随
// 链接并把目标截断。独占创建对已存在路径直接失败（不跟随、不截断）。
bool create_exclusive(const std::filesystem::path& path, std::FILE** out) {
#ifdef _WIN32
  const HANDLE handle = CreateFileW(path.c_str(), GENERIC_WRITE, 0,
                                    nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return false;
  const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(handle), _O_WRONLY | _O_BINARY);
  if (fd < 0) {
    CloseHandle(handle);
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
    return false;
  }
  *out = _fdopen(fd, "wb");
  if (*out == nullptr) {
    _close(fd);
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
    return false;
  }
  return true;
#else
  const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (fd < 0) return false;
  *out = ::fdopen(fd, "wb");
  if (*out == nullptr) {
    ::close(fd);
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
    return false;
  }
  return true;
#endif
}

bool stage_file(const std::filesystem::path& target, const std::string& bytes, Staged* out,
                std::string* failure) {
  out->target = target;
  // 所有权从"真的创建出来"那一刻开始：这里**不**预先写 out->temp。否则八个候选名全被
  // 占用时它仍是某个候选，清理就会删掉别人的文件。
  out->temp.clear();
  // 名字被占用时不覆盖：可能是别人预置的链接（跟随就会截断源文件），也可能是并发进程
  // 的正常暂存。换名字重试，仍冲突就受控失败。
  std::FILE* handle = nullptr;
  for (int attempt = 0; attempt < 8 && handle == nullptr; ++attempt) {
    std::filesystem::path candidate = target.parent_path() / (".texel-tmp." + unique_suffix());
    if (create_exclusive(candidate, &handle)) {
      // swap 不分配内存："文件已创建"到"所有权已登记"之间不存在会抛出的赋值。
      out->temp.swap(candidate);
      break;
    }
    std::error_code probe;
    const auto status = std::filesystem::symlink_status(candidate, probe);
    if (probe || !std::filesystem::exists(status)) {
      *failure = path_text(candidate) + ": 无法创建";
      return false;
    }
  }
  if (handle == nullptr) {
    // 八个候选全被占用：一个都不是我们创建的，所以 out->temp 保持为空，
    // discard_staged 不会去删任何**别人的**文件。
    *failure = path_text(target) + ": 暂存文件名连续冲突";
    return false;
  }
  const std::size_t written = bytes.empty() ? 0 : std::fwrite(bytes.data(), 1, bytes.size(), handle);
  const bool flushed = std::fflush(handle) == 0;
  const bool closed = std::fclose(handle) == 0;
  if (written != bytes.size() || !flushed || !closed) {
    std::error_code ignored;
    std::filesystem::remove(out->temp, ignored);
    *failure = path_text(out->temp) + ": 写入不完整";
    return false;
  }
  return true;
}

// Bind all publish operations to a single directory instance. The original
// spelling is only used for the precommit identity check.
class PublishDirectory {
 public:
  PublishDirectory() = default;
  PublishDirectory(const PublishDirectory&) = delete;
  PublishDirectory& operator=(const PublishDirectory&) = delete;
  ~PublishDirectory() {
#ifdef _WIN32
    for (HANDLE handle : handles_) {
      if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
    }
    if (initial_ != INVALID_HANDLE_VALUE) CloseHandle(initial_);
#else
    if (fd_ >= 0) ::close(fd_);
#endif
  }

  bool pin(const std::filesystem::path& target, std::string* failure) {
    original_ = target.parent_path();
    if (original_.empty()) original_ = ".";
#ifdef _WIN32
    // R9-1: Win32 parses a component as an intermediate component differently
    // from a path that ends at it. "dir..\\out.png" resolves the directory
    // "dir..", while CreateFileW("dir..") opens "dir". Appending a separator
    // makes the directory open follow the same normalization path as the
    // full output target, so staging, the lock file and the final replace all
    // live in the directory Win32 actually selects for the target.
    const auto& native = original_.native();
    // F52-02: "E:review.png" 的父路径是 "E:"（该盘当前目录），补分隔符会变成
    // "E:\\" = 卷根目录，把合法输出重定向到别处。只有盘符（root_name == 整条路径、
    // 没有 root_directory/relative_path）时保留原拼写；其余仍补尾随分隔符，让
    // "dir..\\out.png" 里的 "dir.." 按中间分量解析。
    const bool bare_drive = !original_.root_name().empty()
        && original_.root_directory().empty()
        && original_.relative_path().empty()
        && original_.native() == original_.root_name().native();
    if (!bare_drive && !native.empty() && native.back() != L'\\' && native.back() != L'/') {
      original_ += L'\\';
    }
#endif
    if (pin()) return true;
    *failure = path_text(original_) + ": 无法固定输出目录";
    return false;
  }

  std::filesystem::path target(const std::filesystem::path& path) const {
    auto leaf = path.filename();
#ifdef _WIN32
    // The pinned path uses Win32's extended syntax, which otherwise preserves
    // suffixes that ordinary DOS paths strip. Native NT \??\ is the same
    // verbatim namespace as \\?\ (R9-2), so it must not drop dots either.
    const auto& native = path.native();
    const bool verbatim = native.compare(0, 4, LR"(\\?\)") == 0
        || native.compare(0, 4, LR"(\??\)") == 0;
    if (!verbatim) {
      auto spelling = leaf.native();
      const auto last = spelling.find_last_not_of(L". ");
      if (last != std::wstring::npos) leaf = spelling.substr(0, last + 1);
    }
#endif
    return pinned_ / leaf;
  }

  // Use for diagnostics only; filesystem operations stay on the pinned target.
  std::filesystem::path display_directory() const {
#ifdef _WIN32
    return pinned_;
#else
    std::error_code code;
    auto path = std::filesystem::read_symlink(pinned_, code);
    return code ? std::filesystem::path() : path;
#endif
  }

  bool verify(std::string* failure) const {
#ifdef _WIN32
    const HANDLE current = open_dir(original_, false);
    const bool same = same_directory(initial_, current);
    if (current != INVALID_HANDLE_VALUE) CloseHandle(current);
#else
    const int current = ::open(original_.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
    const bool same = same_directory(fd_, current);
    if (current >= 0) ::close(current);
#endif
    if (same) return true;
    *failure = path_text(original_) + ": 输出目录在发布前已更换或无法验证";
    return false;
  }

 private:
#ifdef _WIN32
  static HANDLE open_dir(const std::filesystem::path& path, bool freeze) {
    // 冻结句柄绝不能给 FILE_SHARE_DELETE——那正是阻止目录本身被改名/删除的开关。
    // 但必须给 FILE_SHARE_WRITE：只读共享的目录句柄会让该目录里**任何文件**的 rename
    // 都拿到 ERROR_SHARING_VIOLATION(32)，于是发布永远走不到替换那一步（CI 实测：
    // LISTDIR+READ → 子文件改名失败 32、目录改名也失败 32；LISTDIR+RW → 子文件成功、
    // 目录仍失败 32）。所以冻结=只挡目录被换，不挡目录内的文件发布。
    const DWORD share = freeze ? (FILE_SHARE_READ | FILE_SHARE_WRITE)
                               : FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    // Attribute-only access does not enforce sharing. Listing access makes
    // the pinned handles deny conflicting write and delete opens.
    const DWORD access = FILE_READ_ATTRIBUTES | (freeze ? FILE_LIST_DIRECTORY : 0);
    return CreateFileW(path.c_str(), access, share, nullptr, OPEN_EXISTING,
                       FILE_FLAG_BACKUP_SEMANTICS | (freeze ? FILE_FLAG_OPEN_REPARSE_POINT : 0),
                       nullptr);
  }

  static bool same_directory(HANDLE first, HANDLE second) {
    FILE_ID_INFO a{}, b{};
    return first != INVALID_HANDLE_VALUE && second != INVALID_HANDLE_VALUE
        && GetFileInformationByHandleEx(first, FileIdInfo, &a, sizeof(a))
        && GetFileInformationByHandleEx(second, FileIdInfo, &b, sizeof(b))
        && a.VolumeSerialNumber == b.VolumeSerialNumber
        && std::memcmp(a.FileId.Identifier, b.FileId.Identifier, sizeof(a.FileId.Identifier)) == 0;
  }

  bool pin() {
    initial_ = open_dir(original_, false);
    if (initial_ == INVALID_HANDLE_VALUE) return false;
    wchar_t buffer[32768];
    DWORD size = GetFinalPathNameByHandleW(initial_, buffer, 32768, VOLUME_NAME_GUID);
    if (size == 0) {
      // Remote shares do not have a local volume GUID.
      size = GetFinalPathNameByHandleW(initial_, buffer, 32768, VOLUME_NAME_DOS);
    }
    if (size == 0 || size >= 32768) return false;
    const std::wstring name(buffer, size);
    const bool unc = name.compare(0, 8, LR"(\\?\UNC\)") == 0;
    auto end = name.find(L'\\', 4);
    // UNC root includes the server and share. Local paths must use a volume
    // GUID so that drive-letter mappings cannot redirect the held path.
    if (unc) {
      end = name.find(L'\\', 8);
      if (end == std::wstring::npos) return false;
      end = name.find(L'\\', end + 1);
    } else if (name.compare(0, 11, LR"(\\?\Volume{)") != 0 || end == std::wstring::npos) {
      return false;
    }
    if (end != std::wstring::npos) ++end;  // include the root's trailing slash
    // Open ancestors top down, without delete/write sharing, and reject any
    // reparse point installed between path discovery and pinning.
    for (;;) {
      const std::filesystem::path prefix(name.substr(0, end));
      handles_.push_back(INVALID_HANDLE_VALUE);
      const HANDLE handle = handles_.back() = open_dir(prefix, true);
      FILE_ATTRIBUTE_TAG_INFO info{};
      if (handle == INVALID_HANDLE_VALUE
          || !GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &info, sizeof(info))
          || !(info.FileAttributes & FILE_ATTRIBUTE_DIRECTORY)
          || (info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
      if (end >= name.size()) break;
      end = name.find(L'\\', prefix.native().back() == L'\\' ? end : end + 1);
    }
    if (!same_directory(initial_, handles_.back())) return false;
    pinned_ = name;
    return true;
  }

  HANDLE initial_ = INVALID_HANDLE_VALUE;
  std::vector<HANDLE> handles_;
#else
  static bool same_directory(int first, int second) {
    struct stat a {}, b {};
    return first >= 0 && second >= 0 && ::fstat(first, &a) == 0 && ::fstat(second, &b) == 0
        && a.st_dev == b.st_dev && a.st_ino == b.st_ino;
  }

  bool pin() {
    fd_ = ::open(original_.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (fd_ < 0) return false;
    // Linux resolves this magic link to the open directory even after a rename.
    pinned_ = "/proc/self/fd/" + std::to_string(fd_);
    return true;
  }

  int fd_ = -1;
#endif
  std::filesystem::path original_;
  std::filesystem::path pinned_;
};

// 整组发布（PNG + 清单）必须跨进程互斥：唯一临时名只能防单个文件写坏，防不住
// 「PNG 来自 A、清单来自 B」这种混用。用输出旁的锁文件做，不依赖平台原生锁语义。
class PublishLock {
 public:
  enum class LockResult { kAcquired, kBusy, kFailure };

  PublishLock() = default;
  PublishLock(const PublishLock&) = delete;
  PublishLock& operator=(const PublishLock&) = delete;
  ~PublishLock() { release(); }

  bool acquire(const std::filesystem::path& path, std::string* failure) {
    path_ = path;
    // 用**操作系统级建议锁**而不是"建文件 + 删文件"：后者有一个真实的 TOCTOU——
    // A、B 同时判定旧锁陈旧，A 删掉并重新加锁，B 随后按路径删掉的其实是 A 的新锁，
    // 互斥就没了。句柄锁由内核在进程退出时释放，不存在"陈旧锁"这个概念，也就不需要
    // 回收；代价是输出目录里会留一个 0 字节的锁文件（不删正是为了避免再引入竞态）。
    for (int attempt = 0; attempt < 40; ++attempt) {
      std::string why;
      const LockResult result = try_lock(&why);
      if (result == LockResult::kAcquired) {
        held_ = true;
        return true;
      }
      if (result == LockResult::kFailure) {
        // 打不开锁文件（只读目录、路径上是目录、权限不足）与"被别人持有"是两件事：
        // 混成一句"被另一个进程占用"会把可修复的配置错误报成并发冲突。
        *failure = path_text(path_) + ": 无法打开锁文件: " + why;
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    *failure = path_text(path_) + ": 输出目标被另一个进程占用（锁等待超时）";
    return false;
  }

 private:
  // 非阻塞申请独占锁，并把"被别人持有"与"根本打不开"分开：
  // 只有前者才值得重试，后者（只读目录、路径上是目录、权限不足）重试 40 次也不会变好。
  LockResult try_lock(std::string* why) {
#ifdef _WIN32
    // dwShareMode=0：别人已经打开它时打开失败（ERROR_SHARING_VIOLATION）。
    handle_ = CreateFileW(path_.c_str(),
                          GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
                          FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle_ == INVALID_HANDLE_VALUE) {
      const DWORD code = GetLastError();
      if (code == ERROR_SHARING_VIOLATION || code == ERROR_LOCK_VIOLATION) {
        return LockResult::kBusy;
      }
      *why = "GetLastError=" + std::to_string(static_cast<unsigned long>(code));
      return LockResult::kFailure;
    }
    FILE_ATTRIBUTE_TAG_INFO info{};
    if (!GetFileInformationByHandleEx(handle_, FileAttributeTagInfo, &info, sizeof(info))
        || (info.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
      CloseHandle(handle_);
      handle_ = INVALID_HANDLE_VALUE;
      *why = "锁路径不是常规文件";
      return LockResult::kFailure;
    }
    return LockResult::kAcquired;
#else
    // O_NONBLOCK 必须有：锁路径上若是**没有写端的 FIFO**，O_RDONLY 打开会一直等写端，
    // 后面的 LOCK_NB 与有限重试根本执行不到（Linux 的 FIFO 打开规则允许这种阻塞）。
    fd_ = ::open(path_.c_str(), O_RDWR | O_CREAT | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC, 0666);
    if (fd_ < 0) {
      // 只读共享目录里，锁文件可能已由别人建成 0644：flock 用只读 fd 同样能加独占锁。
      fd_ = ::open(path_.c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
      if (fd_ < 0) {
        *why = std::strerror(errno);
        return LockResult::kFailure;
      }
    }
    // 非阻塞打开之后还要确认它是**常规文件**：FIFO/设备/目录都能被 open 成功，
    // 而 flock 对它们的语义不是我们要的互斥。
    struct stat info {};
    if (::fstat(fd_, &info) != 0 || !S_ISREG(info.st_mode)) {
      ::close(fd_);
      fd_ = -1;
      *why = "锁路径不是常规文件";
      return LockResult::kFailure;
    }
    if (::flock(fd_, LOCK_EX | LOCK_NB) != 0) {
      const int code = errno;
      ::close(fd_);
      fd_ = -1;
      if (code == EWOULDBLOCK || code == EAGAIN) {
        return LockResult::kBusy;
      }
      *why = std::strerror(code);
      return LockResult::kFailure;
    }
    return LockResult::kAcquired;
#endif
  }

  void release() {
    if (!held_) {
      return;
    }
#ifdef _WIN32
    // 关句柄即释放内核锁；锁文件本身留着（删它会重新引入竞态）。
    CloseHandle(handle_);
    handle_ = INVALID_HANDLE_VALUE;
#else
    ::flock(fd_, LOCK_UN);
    ::close(fd_);
    fd_ = -1;
#endif
    held_ = false;
  }

  std::filesystem::path path_;
  bool held_ = false;
#ifdef _WIN32
  HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
  int fd_ = -1;
#endif
};

std::filesystem::path realish(const std::filesystem::path& path) {
#ifdef _WIN32
  // \?\ 前缀关闭了 Win32 的名字规范化（末尾的点/空格有意义），而 weakly_canonical 会
  // 剥掉这个前缀，随后 comparable_spelling 就按普通路径去尾点，把两个不同文件判成同一个。
  // verbatim 路径已经是绝对且不做规范化的，直接原样保留。
  const std::filesystem::path::string_type& native = path.native();
  if (native.size() >= 4 && native[0] == L'\\'
      && ((native[1] == L'\\' && native[2] == L'?' && native[3] == L'\\')
          || (native[1] == L'?' && native[2] == L'?' && native[3] == L'\\'))) {
    return path;
  }
#endif
  std::error_code code;
  const std::filesystem::path absolute = std::filesystem::absolute(path, code);
  const std::filesystem::path base = code ? path : absolute;
  const std::filesystem::path real = std::filesystem::weakly_canonical(base, code);
  return code ? base.lexically_normal() : real;
}

#ifdef _WIN32
// 单个原生 UTF-16 码元的比较键：A-Z 折成小写；其余码元送进 Windows NLS 的简单大写映射
// （LCMapStringEx），与 NTFS 的 $UpCase 名称比较表一致（实测 σ/Σ 共键，而 ς、µ、ſ、K
// 开尔文符号不与同形字母共键）。只有 BMP 一个码元时才折叠：NTFS 的 $UpCase 表只覆盖
// U+0000..U+FFFF 的单个 UTF-16 码元，非 BMP 名字（𐐨 U+10428 与 𐐀 U+10400）在 NTFS 上
// 是两个不同文件，把代理对当整体送进 LCMapStringEx 会误报 CLI002。未配对的代理项在映射表
// 里没有表项，LCMapStringEx 原样返回，键也就不变——NTFS 允许这样的名字，比较键必须同样无损。
std::uint16_t fold_unit(std::uint16_t unit) {
  if (unit >= 'A' && unit <= 'Z') {
    return static_cast<std::uint16_t>(unit - 'A' + 'a');
  }
  if (unit < 0x80) return unit;
  wchar_t source[1];
  source[0] = static_cast<wchar_t>(unit);
  wchar_t mapped[4];
  const int written = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE, source, 1,
                                    mapped, 4, nullptr, nullptr, 0);
  if (written <= 0 || written > 4) return unit;
  if (written == 1 && mapped[0] >= L'A' && mapped[0] <= L'Z') {
    return static_cast<std::uint16_t>(mapped[0] + (L'a' - L'A'));
  }
  if (written == 1) return static_cast<std::uint16_t>(mapped[0]);
  return unit;
}
#endif

// Windows 上两个路径是否指向同一文件由**文件系统命名规则**决定，而不是字节相等：
// 大小写不敏感（含非 ASCII 的 Unicode 折叠），且每个路径分量末尾的点与空格会被 Win32 去掉
// （"out.png." 与 "out.png" 是同一个文件）。这里不依赖 std::filesystem::equivalent：两个目标
// 都还不存在时它判不了身份。
//
// 比较键直接建立在原生表示上（Windows 是 UTF-16 码元序列，POSIX 是字节串）：此前的实现走
// path.generic_u8string()，对含未配对代理项的 NTFS 名字直接抛 system_error（CLI001），
// 而这类名字是合法的宿主路径。POSIX 上保持原始字节串（区分大小写）。
NativeKey comparable_spelling(const std::filesystem::path& path, bool verbatim_hint = false,
                              bool as_directory = false) {
  const NativeString& native = path.native();
#ifdef _WIN32
  // \\?\ 前缀关闭了 Win32 的名字规范化：末尾的点与空格有意义（x.png. 与 x.png 是两个文件），
  // 而普通路径会被去掉。键里先把这个前缀剥掉（这样 verbatim 拼写仍能与普通拼写比较——
  // 源文件冲突、输出与清单同一路径这些判定不会因为写法不同而漏掉），再按 verbatim 与否
  // 决定要不要去尾点。verbatim 标志由调用方在整条路径上判断后传入（lock_path 只拿文件名）。
  NativeString text = native;
  bool verbatim = verbatim_hint;
  if (text.size() >= 8 && text.compare(0, 8, LR"(\\?\UNC\)") == 0) {
    text = LR"(\\)" + text.substr(8);
    verbatim = true;
  } else if (text.size() >= 4 && text.compare(0, 4, LR"(\\?\)") == 0) {
    text = text.substr(4);
    verbatim = true;
  } else if (text.size() >= 8 && text.compare(0, 8, LR"(\??\UNC\)") == 0) {
    text = LR"(\\)" + text.substr(8);
    verbatim = true;
  } else if (text.size() >= 4 && text.compare(0, 4, LR"(\??\)") == 0) {
    text = text.substr(4);
    verbatim = true;
  }
  NativeKey folded;
  folded.reserve(text.size());
  for (const NativeChar raw : text) {
    folded.push_back(static_cast<NativeChar>(fold_unit(static_cast<std::uint16_t>(raw))));
  }
  if (verbatim || as_directory) return folded;
  // R10-03：Win32 普通拼写只在**末段**（真正被打开/创建的文件名）去掉末尾点与空格；
  // 中间目录分量保留字面名字（dir..\a 的 dir.. 是字面目录，见 R9-1）。因此只裁最后
  // 一个分隔符之后的部分；末段为空（尾随分隔符）时不裁。
  std::size_t start = 0;
  for (std::size_t index = 0; index < folded.size(); ++index) {
    if (folded[index] == L'/' || folded[index] == L'\\') start = index + 1;
  }
  std::size_t stop = folded.size();
  while (stop > start && (folded[stop - 1] == L'.' || folded[stop - 1] == L' ')) {
    --stop;
  }
  folded.erase(stop);
  return folded;
#else
  (void)verbatim_hint;
  (void)as_directory;
  return native;
#endif
}

NativeKey comparable(const std::filesystem::path& path) {
  return comparable_spelling(realish(path));
}

#ifdef _WIN32
// 剥掉 \\?\ / \\?\UNC\ 前缀，返回普通拼写；verbatim 记录输入是否带扩展前缀。
NativeString strip_verbatim_prefix(const NativeString& native, bool* verbatim) {
  NativeString text = native;
  bool flag = false;
  if (text.size() >= 8 && text.compare(0, 8, LR"(\\?\UNC\)") == 0) {
    text = LR"(\\)" + text.substr(8);
    flag = true;
  } else if (text.size() >= 4 && text.compare(0, 4, LR"(\\?\)") == 0) {
    text = text.substr(4);
    flag = true;
  } else if (text.size() >= 8 && text.compare(0, 8, LR"(\??\UNC\)") == 0) {
    text = LR"(\\)" + text.substr(8);
    flag = true;
  } else if (text.size() >= 4 && text.compare(0, 4, LR"(\??\)") == 0) {
    text = text.substr(4);
    flag = true;
  }
  if (verbatim != nullptr) *verbatim = flag;
  return text;
}

// 通过已打开句柄解析真实路径：junction/symlink 被展开，盘上大小写被规范化。
NativeString real_path_of_existing(const std::filesystem::path& path) {
  const HANDLE handle = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING,
                                    FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return NativeString();
  NativeString buffer(32768, L'\0');
  DWORD size = GetFinalPathNameByHandleW(handle, &buffer[0],
                                         static_cast<DWORD>(buffer.size()),
                                         FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
  if (size == 0 || size >= buffer.size()) {
    size = GetFinalPathNameByHandleW(handle, &buffer[0],
                                     static_cast<DWORD>(buffer.size()),
                                     FILE_NAME_NORMALIZED | VOLUME_NAME_GUID);
  }
  CloseHandle(handle);
  if (size == 0 || size >= buffer.size()) return NativeString();
  buffer.resize(size);
  return buffer;
}
#endif

// 输出目标的规范比较键：把最深的存在祖先（目标本身若存在就是它）经文件系统真实路径解析，
// 再把尚不存在的后缀分量按词法接回。普通拼写与 \\?\ 拼写因此得到同一个键；尾点/空格
// 仍按 comparable_spelling 的规则处理（verbatim 保留，普通拼写去掉）。
NativeKey target_key(const std::filesystem::path& target, bool as_directory = false) {
#ifndef _WIN32
  (void)as_directory;
#endif
#ifdef _WIN32
  bool verbatim = false;
  const NativeString plain = strip_verbatim_prefix(target.native(), &verbatim);
  std::error_code code;
  std::filesystem::path probe;
  if (verbatim) {
    probe = target;  // 保留扩展前缀：尾点/空格对文件系统查询仍是字面量
  } else {
    probe = std::filesystem::absolute(std::filesystem::path(plain), code);
    if (code) probe = std::filesystem::path(plain);
    probe = probe.lexically_normal();
  }

  std::filesystem::path existing = probe;
  std::filesystem::path probe_path = probe;
  bool found = false;
  for (;;) {
    // R10-03：目标前缀在真实路径里处于中间分量位置时，Win32 保留字面尾点/尾空格
    // （dir..\\a 的 dir..）；只有把该前缀当末段查询才会折成 dir。给目录前缀补尾随
    // 分隔符，status 与句柄解析才会命中完整目标实际经过的那一层目录。
    std::filesystem::path check = existing;
    if (as_directory || existing != probe) {
      NativeString text = check.native();
      if (!text.empty() && text.back() != L'\\' && text.back() != L'/') {
        text.push_back(L'\\');
        check = std::filesystem::path(text);
      }
    }
    code.clear();
    const auto status = std::filesystem::status(check, code);
    if (!code && std::filesystem::exists(status)) {
      found = true;
      probe_path = check;
      break;
    }
    const std::filesystem::path parent = existing.parent_path();
    if (parent.empty() || parent == existing) break;
    existing = parent;
  }
  if (found) {
    const NativeString resolved = real_path_of_existing(probe_path);
    if (!resolved.empty()) {
      bool ignored = false;
      NativeString composed = strip_verbatim_prefix(resolved, &ignored);
      if (existing != probe) {
        std::filesystem::path rel = probe.lexically_relative(existing);
        if (verbatim && !rel.empty()) {
          // R11-02 Windows 对称面：staging 会把缺失分量建成目录，其后的 `..` 从该分量回退；
          // 若还有多余的 `..`，它继续越过已存在的父目录（Python _final_write_path 同样逐段回退）。
          // 折叠只发生在相对后缀，已存在前缀中原有的字面分量名不被规范化。
          NativeString base = composed;
          std::vector<NativeString> kept;
          for (const auto& part : rel) {
            const NativeString& text = part.native();
            if (text.empty() || text == L".") continue;
            if (text == L"..") {
              if (!kept.empty()) {
                if (kept.back() != L"..") {
                  kept.pop_back();
                  continue;
                }
                kept.push_back(text);
                continue;
              }
              const std::filesystem::path parent = std::filesystem::path(base).parent_path();
              if (!parent.empty() && parent.native() != base) {
                base = parent.native();
              } else {
                kept.push_back(text);
              }
            } else {
              kept.push_back(text);
            }
          }
          composed = base;
          for (const NativeString& piece : kept) {
            if (!composed.empty() && composed.back() != L'\\' && composed.back() != L'/') {
              composed.push_back(L'\\');
            }
            composed += piece;
          }
          rel.clear();
        }
        if (!rel.empty() && rel.native() != L".") {
          if (!composed.empty() && composed.back() != L'\\' && composed.back() != L'/') {
            composed.push_back(L'\\');
          }
          composed += rel.native();
        }
      }
      return comparable_spelling(std::filesystem::path(composed), verbatim, as_directory);
    }
  }
  const NativeString fallback = verbatim ? plain : probe.native();
  return comparable_spelling(std::filesystem::path(fallback), verbatim, as_directory);
#else
  std::error_code code;
  // R10-02/R11-02：POSIX 链接语义是“先解析已有目录链接，再处理其后的 ..”。不能在
  // 解析链接之前 lexically_normal()（那会把 link/../x 折成 ./x，丢掉链接目标的父目录）。
  // 同时必须预测 staging 的落点：已存在分量按内核语义规范化（canonical 跟随目录链接），
  // 缺失分量会被 create_directories 建成真实目录，所以其后的 `..` 从该分量回退，而不是
  // 原样留在比较键里。这样 `missing/../entry.pxl` 会在建目录、加锁之前就判为同一目标。
  std::filesystem::path probe = std::filesystem::absolute(target, code);
  if (code) return target.native();
  std::filesystem::path current = probe.root_path();
  for (const auto& component : probe.relative_path()) {
    const NativeString& part = component.native();
    if (part.empty() || part == ".") continue;
    if (part == "..") {
      const std::filesystem::path parent = current.parent_path();
      if (!parent.empty()) current = parent;
      continue;
    }
    const std::filesystem::path candidate = current / component;
    code.clear();
    const auto status = std::filesystem::status(candidate, code);
    if (!code && std::filesystem::exists(status)) {
      std::error_code resolve_code;
      const std::filesystem::path resolved = std::filesystem::canonical(candidate, resolve_code);
      current = resolve_code ? candidate : resolved;
    } else {
      current = candidate;
    }
  }
  if (!current.empty()) return current.native();
  return probe.native();
#endif
}
// 锁文件名必须是确定的原生短名（ASCII）：从比较键的原生字节取 SHA-256。
// Windows 上取 UTF-16 码元的小端字节序列（含未配对代理项，无损、确定）；
// POSIX 上取原始字节串。哈希结果只取决于比较键，与平台文本编码无关。
std::string native_key_bytes_hex(const NativeKey& key) {
#ifdef _WIN32
  std::string bytes;
  bytes.reserve(key.size() * 2);
  for (const NativeChar unit : key) {
    const std::uint16_t value = static_cast<std::uint16_t>(unit);
    bytes.push_back(static_cast<char>(value & 0xFFu));
    bytes.push_back(static_cast<char>((value >> 8) & 0xFFu));
  }
  return texel::sha256_hex(bytes);
#else
  return texel::sha256_hex(key);
#endif
}

std::filesystem::path lock_path(const std::filesystem::path& target) {
  // The lock lives in the target directory, so parent aliases already share it.
  // Hash only the final name: rename replaces that directory entry, even if it is a link.
  bool verbatim = false;
#ifdef _WIN32
  const NativeString& native = target.native();
  verbatim = native.size() >= 4 && native[0] == L'\\'
      && ((native[1] == L'\\' && native[2] == L'?' && native[3] == L'\\')
          || (native[1] == L'?' && native[2] == L'?' && native[3] == L'\\'));
#endif
  return target.parent_path() /
      (".texel-lock." + native_key_bytes_hex(comparable_spelling(target.filename(), verbatim)));
}

bool same_target(const std::filesystem::path& first, const std::filesystem::path& second) {
  std::error_code code;
  return target_key(first) == target_key(second)
      || std::filesystem::equivalent(first, second, code);
}

bool strict_ancestor(const std::filesystem::path& first, const std::filesystem::path& second) {
  // Compare canonical parent components using the same real-ancestor key as same_target.
  const NativeKey ancestor = target_key(first);
  std::error_code code;
  std::filesystem::path probe = second;
#ifdef _WIN32
  bool verbatim = false;
  const NativeString plain = strip_verbatim_prefix(second.native(), &verbatim);
  if (!verbatim) {
    probe = std::filesystem::absolute(std::filesystem::path(plain), code);
    if (code) probe = second;
    probe = probe.lexically_normal();
  }
#else
  probe = std::filesystem::absolute(second, code);
  if (code) probe = second;
#endif
  for (auto directory = probe.parent_path(); !directory.empty();) {
    if (target_key(directory, true) == ancestor) return true;
    auto next = directory.parent_path();
    if (next == directory) break;
    directory = std::move(next);
  }
  return false;
}

// 输出/清单不得覆盖任何**源文件**（入口或依赖）：写完 PNG 就把 .pxl 顶掉，命令还报成功。
// 只解析发布目标；源路径是在读取时从已打开的句柄取得的。
std::string conflicting_source(const std::filesystem::path& target,
                               const texel::FileResolver::ReadSources& sources) {
  const NativeKey wanted = target_key(target);
  for (const auto& [logical, physical] : sources) {
    if (target_key(physical) == wanted) {
      return logical;
    }
  }
  return std::string();
}

bool is_symlink_loop(const std::error_code& code) {
#ifdef _WIN32
  if (code.category() == std::system_category()
      && code.value() == ERROR_CANT_RESOLVE_FILENAME) return true;
#endif
  return code == std::errc::too_many_symbolic_link_levels;
}

int check_pinned_source(const std::filesystem::path& target, const std::string& requested,
                        const char* label, const texel::FileResolver::ReadSources& sources) {
  const NativeKey wanted = target_key(target);
  for (const auto& [logical, physical] : sources) {
    std::error_code code;
    if (target_key(physical) == wanted
        || std::filesystem::equivalent(target, physical, code)) {
      return usage(std::string("CLI002: ") + label + "与源文件相同: " + requested + "（" + logical + "）");
    }
  }
  return 0;
}

// Keep the original target diagnostics, including symlinks to regular files.
int check_output_target(const std::filesystem::path& target, const char* label) {
  std::error_code code;
  const auto status = std::filesystem::symlink_status(target, code);
  if (!code && std::filesystem::exists(status)) {
    const auto kind = std::filesystem::status(target, code).type();
    if (!code && kind == std::filesystem::file_type::directory) {
      return usage(std::string(label) + "是一个目录: " + path_text(target));
    }
    if (!code && kind != std::filesystem::file_type::regular) {
      return usage(std::string(label) + "是已存在的非常规文件: " + path_text(target));
    }
  }
  if (is_symlink_loop(code)) {
    return usage(std::string("CLI002: ") + label + "包含符号链接环: " + path_text(target));
  }
  if (code && code != std::errc::no_such_file_or_directory) {
    return io_failure("CLI003", path_text(target) + ": 无法查询目标");
  }
  return 0;
}

void discard_staged(const Staged& staged) {
  // temp 为空表示**本次调用没有创建任何暂存文件**（八个候选名全被占用）：此时不能调用
  // remove，否则删掉的是别人的文件。
  if (staged.temp.empty()) return;
  std::error_code ignored;
  std::filesystem::remove(staged.temp, ignored);
}

// 作用域清理：替换失败后要删掉暂存文件，而拼诊断本身会分配内存——若 bad_alloc 正好
// 在那一刻抛出，紧随其后的清理语句就永远不会执行，暂存文件留在输出目录里。交给析构函数
// 就与抛出路径无关了。替换成功后 release()，正常路径仍然只做一次原子替换。
class StagedGuard {
 public:
  explicit StagedGuard(Staged& staged) : staged_(&staged) {}
  StagedGuard(const StagedGuard&) = delete;
  StagedGuard& operator=(const StagedGuard&) = delete;
  ~StagedGuard() {
    if (staged_ != nullptr) discard_staged(*staged_);
  }
  void release() { staged_ = nullptr; }

 private:
  Staged* staged_;
};

// 单文件发布用**一次**原子替换，而不是"把旧的挪走再装新的"：后者两次 rename 之间
// 目标路径是不存在的，读侧会看到文件消失，进程若在中间退出则旧文件只剩备份路径。
#ifdef _WIN32
bool replace_file(const std::filesystem::path& from, const std::filesystem::path& to,
                  std::string* why) {
  if (MoveFileExW(from.wstring().c_str(), to.wstring().c_str(),
                  MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    return true;
  }
  *why = "替换失败: GetLastError=" + std::to_string(static_cast<unsigned long>(GetLastError()));
  return false;
}
#else
bool replace_file(const std::filesystem::path& from, const std::filesystem::path& to,
                  std::string* why) {
  if (::rename(from.c_str(), to.c_str()) == 0) {
    return true;
  }
  *why = std::string("替换失败: ") + std::strerror(errno);
  return false;
}
#endif

// 回滚专用的无分配替换：bad_alloc 处理路径里再分配一次就会把恢复本身打断。
// path::c_str() 直接给出原生字符串（Windows 上是 const wchar_t*），不构造新串。
bool replace_file_noexcept(const std::filesystem::path& from,
                           const std::filesystem::path& to) noexcept {
#ifdef _WIN32
  return MoveFileExW(from.c_str(), to.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
  return ::rename(from.c_str(), to.c_str()) == 0;
#endif
}

// 为既有目标建一份**保身份**的备份：回滚要还原的是目录项，不只是字节。
#ifdef _WIN32
// MSVC 的 std::filesystem::create_symlink 不传 SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE，
// 于是在开启了开发者模式的非管理员账户上也会 ERROR_PRIVILEGE_NOT_HELD。备份符号链接产物
// 必须和仓库夹具一样显式带上该标志，否则更新一个已存在的链接输出会被权限卡住。
std::error_code make_symlink_backup(const std::filesystem::path& link_text,
                                    const std::filesystem::path& link,
                                    bool directory_target) {
  DWORD flags = SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE;
  if (directory_target) flags |= SYMBOLIC_LINK_FLAG_DIRECTORY;
  if (CreateSymbolicLinkW(link.c_str(), link_text.c_str(), flags) != 0) return {};
  return std::error_code(static_cast<int>(GetLastError()), std::system_category());
}
#else
std::error_code make_symlink_backup(const std::filesystem::path& link_text,
                                    const std::filesystem::path& link,
                                    bool /*directory_target*/) {
  std::error_code out;
  std::filesystem::create_symlink(link_text, link, out);
  return out;
}
#endif

//  - 符号链接：再建一个指向同一目标的链接（回滚时整项改名回去，链接本体原样回来）；
//  - 普通文件：先试硬链接（同一 inode：别的硬链接名之间的共享关系保持不变，也不必把
//    旧产物整份抄一遍）；
//  - 硬链接建不了时，只有能**证明目标没有别的名字**（nlink == 1）才退化成复制。
// 备份名一律**不覆盖**：create_hard_link / create_symlink 在名字已存在时直接失败（重试新名），
// 复制则写进 create_exclusive 独占创建的新文件并直接写它的句柄——没有「先建占位、删掉、
// 再按名字重开」的窗口，同目录写者无法把备份换成符号链接把旧字节倒进别人的文件。
// 任何半成品都在本函数内删除，失败的复制不会在目录里留下没人跟踪的 .texel-bak.*。
bool make_backup(const std::filesystem::path& target, std::filesystem::path* backup_out,
                 std::string* why) {
  std::error_code status_error;
  const auto status = std::filesystem::symlink_status(target, status_error);
  if (status_error) {
    *why = path_text(target) + ": 无法查看目标类型: " + texel::error_message_utf8(status_error);
    return false;
  }
  const bool link_target = std::filesystem::is_symlink(status);
  for (int attempt = 0; attempt < 8; ++attempt) {
    std::filesystem::path candidate =
        target.parent_path() / (".texel-bak." + unique_suffix());
    std::error_code link_error;
    if (link_target) {
      std::error_code read_error;
      const auto link = std::filesystem::read_symlink(target, read_error);
      if (read_error) {
        *why = path_text(target) + ": 无法读取符号链接目标: " + texel::error_message_utf8(read_error);
        return false;
      }
      std::error_code type_error;
      const bool directory_target =
          std::filesystem::is_directory(std::filesystem::status(target, type_error));
      link_error = make_symlink_backup(link, candidate, directory_target);
    } else {
      std::filesystem::create_hard_link(target, candidate, link_error);
    }
    if (!link_error) {
      // swap 不分配：登记之后即使后续分配失败，备份也在册可删。
      backup_out->swap(candidate);
      return true;
    }
    if (link_error == std::errc::file_exists) continue;
    if (link_target) {
      *why = path_text(target) + ": 无法为符号链接产物建立备份: " + texel::error_message_utf8(link_error);
      return false;
    }
    // 硬链接不可用（或这卷不支持）：只有能证明目标没有别的名字时才允许复制。
    std::error_code count_error;
    const auto links = std::filesystem::hard_link_count(target, count_error);
    if (count_error || links != 1) {
      *why = path_text(target) + ": 无法为与其它名字共享 inode 的产物建立保身份备份: "
             + texel::error_message_utf8(link_error);
      return false;
    }
    std::FILE* out = nullptr;
    std::filesystem::path partial;
    for (int copy_attempt = 0; copy_attempt < 8 && out == nullptr; ++copy_attempt) {
      std::filesystem::path candidate_copy =
          target.parent_path() / (".texel-bak." + unique_suffix());
      if (create_exclusive(candidate_copy, &out)) {
        // swap 不分配：登记之后这个半成品就在册，后续任何抛出都由 guard 清掉。
        partial.swap(candidate_copy);
        break;
      }
    }
    if (out == nullptr) {
      *why = path_text(target) + ": 备份文件名连续冲突";
      return false;
    }
    // 句柄与半成品都挂在 guard 名下：复制期间任何抛出（含 bad_alloc）都会关闭句柄并删掉半成品。
    struct CopyGuard {
      std::FILE** handle;
      const std::filesystem::path* path;
      bool armed = true;
      ~CopyGuard() {
        if (!armed) return;
        if (*handle != nullptr) {
          std::fclose(*handle);
          *handle = nullptr;
        }
        std::error_code ignored;
        std::filesystem::remove(*path, ignored);
      }
    } guard{&out, &partial};
    bool ok = true;
    try {
      std::ifstream in(target, std::ios::binary);
      if (!in.is_open()) {
        ok = false;
      } else {
        char buffer[65536];
        for (;;) {
          in.read(buffer, sizeof(buffer));
          const std::streamsize got = in.gcount();
          if (got > 0
              && std::fwrite(buffer, 1, static_cast<std::size_t>(got), out)
                     != static_cast<std::size_t>(got)) {
            ok = false;
            break;
          }
          if (in.eof()) break;
          if (!in) {
            ok = false;
            break;
          }
        }
      }
    } catch (...) {
      ok = false;
    }
    const bool flushed = std::fflush(out) == 0;
    const bool closed = std::fclose(out) == 0;
    out = nullptr;
    if (!ok || !flushed || !closed) {
      *why = path_text(target) + ": 备份复制失败";
      return false;
    }
    guard.armed = false;
    backup_out->swap(partial);
    return true;
  }
  *why = path_text(target) + ": 备份文件名连续冲突";
  return false;
}

// 提交一组 staged 文件：先把已有目标挪到备份，再逐个换上；中途失败全部回滚。
bool commit_staged(std::vector<Staged>& staged, const PublishDirectory& out_dir,
                   const PublishDirectory& deps_dir, std::string* failure) {
  std::error_code code;
  auto rollback = [&staged, &out_dir, &deps_dir, failure](const std::filesystem::path& target, const char* detail) {
    // **先恢复、再拼诊断**：拼字符串要分配内存，若在这里抛 bad_alloc，恢复循环一次都不会
    // 执行——旧产物就永远留在备份路径上，而命令只报一个"内存不足"。恢复阶段只用索引记录
    // 失败位置（不分配），消息在最后一次性构造，构造失败就退化成静态文本。
    std::size_t first_restore_failure = staged.size();
    std::size_t first_remove_failure = staged.size();
    for (std::size_t index = 0; index < staged.size(); ++index) {
      const Staged& item = staged[index];
      std::error_code cleanup;
      if (item.committed && item.had_target) {
        if (!replace_file_noexcept(item.backup, item.target)) {
          if (first_restore_failure == staged.size()) first_restore_failure = index;
        }
      } else if (item.committed) {
        std::filesystem::remove(item.target, cleanup);
        if (cleanup && first_remove_failure == staged.size()) first_remove_failure = index;
      } else if (item.had_target) {
        // 目标还没被替换：旧内容仍在原处，删掉备份副本即可。
        std::filesystem::remove(item.backup, cleanup);
      }
      discard_staged(item);
    }
    std::string message;
    try {
      message = path_text(target) + ": " + detail;
      if (first_restore_failure < staged.size()) {
        const auto& item = staged[first_restore_failure];
        const auto directory = (first_restore_failure == 0 ? out_dir : deps_dir).display_directory();
        message += "；无法恢复 " + path_text(item.target.filename());
        if (!directory.empty()) {
          message += "，备份保留在 " + path_text(directory / item.backup.filename());
        } else {
          message += "，无法获取备份目录；备份文件名为 " + path_text(item.backup.filename());
        }
      }
      if (first_remove_failure < staged.size()) {
        message += "；无法移除新目标 " + path_text(staged[first_remove_failure].target);
      }
    } catch (...) {
      message = path_text(target) + ": " + detail + "；回滚已完成，但诊断文本分配失败";
    }
    *failure = std::move(message);  // 移动赋值不分配，不会再抛
    return false;
  };
  if (!out_dir.verify(failure) || !deps_dir.verify(failure)) return false;
  const std::filesystem::path* current = nullptr;
  try {
    for (Staged& item : staged) {
      current = &item.target;
      const auto status = std::filesystem::symlink_status(item.target, code);
      if (code && status.type() != std::filesystem::file_type::not_found) {
        return rollback(item.target, "无法检查旧目标");
      }
      if (std::filesystem::exists(status)) {
        // 旧目标**留在原处**直到被原子替换，备份保留目录项身份（链接/硬链接），见 make_backup。
        std::string why;
        if (!make_backup(item.target, &item.backup, &why)) {
          return rollback(item.target, why.c_str());
        }
        item.had_target = true;
      }
      code.clear();
    }
    for (Staged& item : staged) {
      current = &item.target;
      std::string why;
      if (!replace_file(item.temp, item.target, &why)) {
        return rollback(item.target, why.c_str());
      }
      item.committed = true;
    }
  } catch (const std::bad_alloc&) {
    // 尽力回滚：回滚本身也可能再抛（它要拼失败文本），那种情况交给 main 的兜底报告。
    try {
      if (current != nullptr) {
        rollback(*current, "提交阶段内存不足");
      }
    } catch (...) {
    }
    throw;
  }
  for (Staged& item : staged) {
    if (item.had_target) {
      std::error_code ignored;
      std::filesystem::remove(item.backup, ignored);
    }
  }
  return true;
}

}  // namespace



// Reserve internal file names, including the suffixes used by older builds.
// 比较键是原生类型（Windows 上是 UTF-16 码元串）：含未配对代理项的组件不能再经过 UTF-8。
bool is_internal_name(const std::filesystem::path& component) {
  const NativeKey name = comparable_spelling(component);
  const NativeKey digits_set = ascii_key("0123456789");
  for (const char* prefix : { ".texel-lock.", ".texel-tmp.", ".texel-bak." }) {
    if (name.rfind(ascii_key(prefix), 0) == 0) return true;
  }
  const NativeKey lock_suffix = ascii_key(".texel-lock");
  if (name.size() >= lock_suffix.size()
      && name.compare(name.size() - lock_suffix.size(), lock_suffix.size(), lock_suffix) == 0) {
    return true;
  }
  for (const char* marker_text : {".texel-tmp.", ".texel-bak."}) {
    const NativeKey marker = ascii_key(marker_text);
    const auto pos = name.rfind(marker);
    if (pos == NativeKey::npos) continue;
    const auto digits = name.find_first_not_of(digits_set, pos + marker.size());
    if (digits != NativeKey::npos && digits > pos + marker.size()
        && name[digits] == static_cast<NativeChar>('-')
        && digits + 1 < name.size()
        && name.find_first_not_of(digits_set, digits + 1) == NativeKey::npos) {
      return true;
    }
  }
  return false;
}

bool uses_internal_namespace(const std::filesystem::path& path) {
  for (const auto& component : path.relative_path()) {
    if (is_internal_name(component)) return true;
  }
  return false;
}

// R9-1：Win32 只在路径分量后面还有分隔符时按“中间分量”的规则解析（dir..\\out.png
// 里的 dir.. 是字面目录 dir..，而 CreateFileW/CreateDirectoryW 单独打开或创建 dir.. 会
// 命中无点的 dir）。建目录必须对每个前缀带上尾随分隔符，才能建出完整目标路径真正使用的
// 那一层。扩展/原生 NT 前缀本身已是逐字语义，直接用 create_directories。
bool create_parent_directories(const std::filesystem::path& parent, std::error_code* failure) {
#ifdef _WIN32
  const NativeString& native = parent.native();
  bool verbatim = native.size() >= 4 && native[0] == L'\\'
      && ((native[1] == L'\\' && native[2] == L'?' && native[3] == L'\\')
          || (native[1] == L'?' && native[2] == L'?' && native[3] == L'\\'));
  // R10-04：Win32 也接受正斜杠拼写的扩展前缀 `//?/...`（14b3f7f 用
  // create_directories 时可通过）。这种拼写不能走下面的逐前缀 CreateDirectoryW
  // 循环，否则会把根前缀/E: 当普通分量重复建目录并报 Access denied。
  if (native.size() >= 4 && native[0] == L'/' && native[1] == L'/'
      && native[2] == L'?' && native[3] == L'/') {
    verbatim = true;
  }
  if (verbatim) {
    std::filesystem::create_directories(parent, *failure);
    return !*failure;
  }
  // 不能用 std::filesystem::absolute：它的 GetFullPathNameW 会把分量末尾的点/空格削掉
  // （fresh.. -> fresh），也就建错了目录。原生 parent 本身已是输出路径的父目录拼写，
  // 直接按它的分量逐级创建。
  std::filesystem::path absolute = parent;
  const std::filesystem::path root = absolute.root_path();
  std::filesystem::path current = root;
  for (const auto& component : absolute.relative_path()) {
    current /= component;
    NativeString prefix = current.native();
    if (prefix.empty() || (prefix.back() != L'\\' && prefix.back() != L'/')) {
      prefix.push_back(L'\\');
    }
    if (CreateDirectoryW(prefix.c_str(), nullptr) != 0) continue;
    const DWORD error = GetLastError();
    if (error == ERROR_ALREADY_EXISTS) continue;
    *failure = std::error_code(static_cast<int>(error), std::system_category());
    return false;
  }
  return true;
#else
  std::filesystem::create_directories(parent, *failure);
  return !*failure;
#endif
}

int ensure_output_parent(const std::filesystem::path& target) {
  const auto parent = target.parent_path();
  if (parent.empty()) return 0;
  std::error_code code;
  if (!create_parent_directories(parent, &code)) {
    return io_failure("CLI003", path_text(parent) + ": 无法创建输出目录: " + texel::error_message_utf8(code));
  }
  return 0;
}

bool write_file_atomically(const PublishDirectory& directory, const std::filesystem::path& path,
                           const std::string& bytes, std::string* failure) {
  Staged staged;
  if (!stage_file(path, bytes, &staged, failure)) {
    return false;
  }
  StagedGuard guard(staged);
  if (!directory.verify(failure)) return false;
  std::string why;
  if (!replace_file(staged.temp, path, &why)) {
    *failure = path_text(path) + ": " + why;
    return false;
  }
  // 替换成功：暂存文件已经变成目标文件，不能再删。
  guard.release();
  return true;
}

// deps 是原生宿主路径参数：空 = 不写清单；"-" = 写到 stdout；其余按原生路径发布。
// 不经过 UTF-8 往返，含未配对代理项的 NTFS 名字也能无损落盘。
int publish_manifest(const std::filesystem::path& deps, const std::string& manifest,
                     const texel::FileResolver::ReadSources& sources, std::string* failure) {
  if (deps.empty()) {
    return 0;
  }
  if (native_equals(deps.native(), "-")) {
    const std::size_t written = std::fwrite(manifest.data(), 1, manifest.size(), stdout);
    const bool flushed = std::fflush(stdout) == 0;
    if (written != manifest.size() || !flushed) {
      return io_failure("CLI003", "stdout: 清单写入不完整");
    }
    return 0;
  }
  const std::filesystem::path& deps_path = deps;
  PublishDirectory directory;
  if (!directory.pin(deps_path, failure)) return io_failure("CLI003", *failure);
  const auto target = directory.target(deps_path);
  PublishLock lock;
  if (!lock.acquire(lock_path(target), failure)) return io_failure("CLI003", *failure);
  if (const int result = check_output_target(target, "--deps 路径"); result != 0) return result;
  if (const int result = check_pinned_source(target, path_text(deps), "--deps 路径", sources); result != 0) return result;
  if (!write_file_atomically(directory, target, manifest, failure)) {
    return io_failure("CLI003", *failure);
  }
  return 0;
}

struct Options {
  std::string mode;
  std::string entry;
  // 宿主路径参数保持原生形式（Windows 上是 UTF-16）：不转成 UTF-8 再转回来，
  // NTFS 名字里的未配对代理项才不会在往返中抛异常或变成 U+FFFD。
  std::filesystem::path asset_root;
  std::filesystem::path out;
  std::filesystem::path deps;
  // 「给了但值为空」与「没给」必须分开：空串不能冒充缺席，否则
  // `check -o ""` 或重复的 `-o "" -o real.png` 会绕过存在性判定并退出 0。
  bool has_entry = false;
  bool has_asset_root = false;
  bool has_out = false;
};

}  // namespace

// 宿主路径参数（--asset-root / -o / --deps）在参数表里已经是原生形式：wmain 给出的宽参数
// 直接落到 std::filesystem::path，不经过 UTF-8 往返。文本/逻辑参数（子命令、入口逻辑路径、
// --bind 的键值）在这里严格转成 UTF-8，未配对代理项按 CLI004 拒绝。
int run_main(const std::vector<NativeString>& args) {
  if (!args.empty() && native_equals(args[0], "capabilities")) {
    if (args.size() == 2 && native_equals(args[1], "--json")) {
      const std::string json = texel::capabilities_json();
      const std::size_t written = std::fwrite(json.data(), 1, json.size(), stdout);
      const bool flushed = std::fflush(stdout) == 0;
      if (written != json.size() || !flushed) {
        return io_failure("CLI003", "stdout: 能力档案写入不完整");
      }
      return 0;
    }
    return usage("capabilities 只接受 --json");
  }
  if (!args.empty() && (native_equals(args[0], "--help") || native_equals(args[0], "-h"))) {
    const std::string text = usage_text();
    const std::size_t written = std::fwrite(text.data(), 1, text.size(), stdout);
    const bool flushed = std::fflush(stdout) == 0;
    if (written != text.size() || !flushed) {
      return io_failure("CLI003", "stdout: 帮助文本写入不完整");
    }
    return 0;
  }
  if (args.empty()) {
    return usage("缺少子命令");
  }

  Options options;
  if (!native_to_utf8_strict(args[0], &options.mode)) {
    return usage("未知子命令 " + native_to_utf8_display(args[0]));
  }
  if (options.mode != "compile" && options.mode != "check") {
    return usage("未知子命令 " + options.mode);
  }
  std::map<std::string, std::string> binds;
  // `--` 之后不再识别选项：入口逻辑路径允许以 '-' 开头（与 Java CLI 的 Main.java:83 一致）。
  bool literal = false;
  for (std::size_t i = 1; i < args.size(); ++i) {
    const NativeString& argument = args[i];
    if (!literal && native_equals(argument, "--")) {
      literal = true;
      continue;
    }
    const bool has_value = i + 1 < args.size();
    if (!literal
        && (native_equals(argument, "--asset-root") || native_equals(argument, "--deps")
            || native_equals(argument, "-o") || native_equals(argument, "--out")
            || native_equals(argument, "--bind"))) {
      if (!has_value) {
        return usage(native_to_utf8_display(argument) + " 缺少参数");
      }
      const NativeString& value = args[++i];
      if (native_equals(argument, "--asset-root")) {
        if (value.empty()) {
          return usage("--asset-root 需要非空路径");
        }
        options.asset_root = normalize_verbatim_prefix(std::filesystem::path(value));
        options.has_asset_root = true;
      } else if (native_equals(argument, "--deps")) {
        // 显式给出空值是用法错误：`--deps ""` 会让 options.deps 变成空串，而空串与「没给
        // --deps」在这里不可区分，结果是不写清单却退出 0——调用方以为拿到了依赖表。
        // 省略 --deps 与 `--deps -` 的行为不变。
        if (value.empty()) {
          return usage("--deps 需要非空路径（省略 --deps 不写清单，--deps - 写到标准输出）");
        }
        options.deps = normalize_verbatim_prefix(std::filesystem::path(value));
      } else if (native_equals(argument, "-o") || native_equals(argument, "--out")) {
        if (options.has_out) {
          return usage("只能给出一个输出参数（-o / --out）");
        }
        options.out = normalize_verbatim_prefix(std::filesystem::path(value));
        options.has_out = true;
      }
      if (native_equals(argument, "--bind")) {
        std::string text;
        if (!native_to_utf8_strict(value, &text)) {
          return usage("--bind 的取值包含未配对的 UTF-16 代理项，不是合法 UTF-8 文本");
        }
        const std::size_t equals = text.find('=');
        // 与 Main.java:1058-1063 一致：缺 '=' 或 '=' 在首位都是用法错误，不能把空名塞进绑定表
        //（那样它会被当成"未声明参数"，报出与用法无关的 PXL012）。
        if (equals == std::string::npos || equals == 0) {
          return usage("--bind 需要 name=value，收到 " + text);
        }
        // 与 Main.java:1063 一致：裸文本入 map，同名后者覆盖前者。
        binds[text.substr(0, equals)] = text.substr(equals + 1);
      }
      continue;
    }
    if (!literal && !argument.empty() && argument[0] == static_cast<NativeChar>('-')) {
      return usage("未知选项 " + native_to_utf8_display(argument));
    }
    // 入口的存在与否按「是否见过操作数」判定，不按值是否为空：空串入口会漏过重复判定，
    // 也会被误报成「缺少入口」。空入口本身交给编译期的逻辑路径校验报 PXL008。
    if (options.has_entry) {
      return usage("一次调用只接受一个入口（PRD §17.1）");
    }
    if (!native_to_utf8_strict(argument, &options.entry)) {
      return usage("入口逻辑路径包含未配对的 UTF-16 代理项，不是合法 UTF-8 文本");
    }
    options.has_entry = true;
  }
  if (!options.has_entry) {
    return usage(options.mode + " 需要入口的逻辑路径");
  }
  if (!options.has_asset_root) {
    return usage(options.mode + " 需要 --asset-root");
  }
  if (options.mode == "check" && options.has_out) {
    return usage("check 不接受输出路径");
  }
  if (options.mode == "compile" && !options.has_out) {
    return usage("compile 需要一个显式 -o 输出路径");
  }
  if (options.mode == "compile" && options.out.empty()) {
    return usage("输出路径不能为空");
  }

  // 宿主路径已经是原生形式（Windows 上是 wmain 的宽参数逐字拷入，POSIX 上是原始字节），
  // 落盘、查询、冲突判定都直接用它们，不再让 std::string 构造 path（那会走活动代码页）。
  const std::filesystem::path out_path = options.out;
  const bool deps_is_stdout = native_equals(options.deps.native(), "-");
  const std::filesystem::path deps_path =
      options.deps.empty() || deps_is_stdout ? std::filesystem::path() : options.deps;

  // 三相位编译（Extension §9/§10）：依赖图、会话预算与光栅化都在 core/session 里，入口也由它
  // 经 resolver 读入——这样「声明 pxl、实际是 PNG」这类类型不符才能先于 JSON 解析报出。
  texel::Compiled compiled;
  texel::FileResolver::ReadSources sources;
  try {
    const auto resolver = texel::FileResolver::rooted_at(options.asset_root, &sources);
    compiled = texel::session_compile(options.entry, resolver, binds);
  } catch (const texel::PxlException& error) {
    return format_failure(error.error);
  } catch (const texel::IoException& error) {
    return io_failure("CLI001", error.detail);
  }
  // check 也要走完整编码（Main.java:1173）：只渲染不编码时，编码器的失败对 check 不可见。
  // 清单在编码**之后**才发布：先写清单再编码，编码阶段失败会留下「命令失败、清单却是新的」。
  std::string failure;
  // 编码与清单都要分配内存，而它们发生在任何写盘之前：这里失败必须当场以 CLI001 报出，
  // 不能让 std::bad_alloc 穿过 main。规范 Extension §10.2.1 要求「以受控方式报告」。
  std::string png;
  std::string manifest;
  try {
    png = texel::encode_png(compiled.raster.width, compiled.raster.height,
                            compiled.raster.rgba.data());
    manifest =
        options.deps.empty() ? std::string() : texel::format_manifest(compiled.dependencies);
  } catch (const std::bad_alloc&) {
    return io_failure("CLI001", "内存不足：PNG 编码或清单格式化失败");
  }

  // 三个输出冲突必须在**写任何文件之前**判掉（Java Main.java:1130-1162 的同一条判据）：
  // 覆盖入口或依赖会把源文件顶掉却仍报成功；输出与清单同路径会互相覆盖。
  const bool writes_manifest = !options.deps.empty() && !deps_is_stdout;
  // 内部命名空间（锁、暂存、备份）不能被业务输出占用：B 用 -o out.png.texel-lock 就能把
  // A 正在持有的锁文件替换掉——POSIX 上 A 的锁绑在旧 inode，C 随后锁住新 inode，两个发布
  // 同时进行，留下「C 的 PNG + A 的清单」。所以业务目标一律禁止落在这些后缀上。
  if (options.mode != "check") {
    if (uses_internal_namespace(out_path)) {
      return usage("输出路径占用了内部文件的命名空间: " + path_text(options.out));
    }
  }
  if (writes_manifest && uses_internal_namespace(deps_path)) {
    return usage("--deps 路径占用了内部文件的命名空间: " + path_text(options.deps));
  }
  if (options.mode != "check" && writes_manifest
      && (strict_ancestor(out_path, deps_path)
          || strict_ancestor(deps_path, out_path))) {
    return io_failure("CLI003", "输出与清单路径不能互相嵌套");
  }
  if (writes_manifest) {
    const std::string clash =
        conflicting_source(deps_path, sources);
    if (!clash.empty()) {
      return usage("CLI002: --deps 路径与源文件相同: " + path_text(options.deps) + "（" + clash + "）");
    }
  }
  if (options.mode != "check") {
    const std::string clash =
        conflicting_source(out_path, sources);
    if (!clash.empty()) {
      return usage("CLI002: 输出路径与源文件相同: " + path_text(options.out) + "（" + clash + "）");
    }
    if (writes_manifest && same_target(out_path, deps_path)) {
      return usage("CLI002: 输出与清单指向同一路径: " + path_text(options.out));
    }
    // 清单路径不能落在**内部锁文件**上，理由是路径本身，不是内容：
    //   Windows —— 句柄以 dwShareMode=0 打开，而 commit 阶段要把清单 rename 到该路径，
    //              共享模式禁止这种替换，rename 必然失败；
    //   POSIX   —— rename 会**替换 inode**，我们持有的 fd 指向旧 inode，之后另一个进程
    //              加锁落在新 inode 上，互斥从那一刻起真的失效。
    if (writes_manifest && target_key(deps_path) == target_key(lock_path(out_path))) {
      return usage("CLI002: 清单路径与内部锁文件相同: " + path_text(options.deps));
    }
  }
  if (options.mode != "check") {
    if (const int result = check_output_target(out_path, "输出路径"); result != 0) return result;
  }
  if (writes_manifest) {
    if (const int result = check_output_target(deps_path, "--deps 路径"); result != 0) return result;
  }
  if (options.mode != "check") {
    if (const int result = ensure_output_parent(out_path); result != 0) return result;
  }
  if (writes_manifest) {
    if (const int result = ensure_output_parent(deps_path); result != 0) return result;
  }
  if (options.mode == "check") {
    // check 不产出 PNG，清单就是它唯一的产物（集成层靠 check --deps 收集依赖）。
    return publish_manifest(options.deps, manifest, sources, &failure);
  }
  // PNG 与清单**一组提交**：先各自 stage，再一起 commit。分开做的话，清单写失败会在
  // 磁盘上留下「新 PNG + 旧清单」，而调用方只看到一个退出码 4。
  // 锁必须覆盖"两个目标都提交完"这一段；提前拿、commit 之后自然析构释放。
  PublishDirectory out_dir, deps_dir;
  if (!out_dir.pin(out_path, &failure)
      || (writes_manifest && !deps_dir.pin(deps_path, &failure))) {
    return io_failure("CLI003", failure);
  }
  const auto out_target = out_dir.target(out_path);
  const auto deps_target = writes_manifest ? deps_dir.target(deps_path) : std::filesystem::path();
  auto first_lock_path = lock_path(out_target);
  std::filesystem::path second_lock_path;
  if (writes_manifest) {
    second_lock_path = lock_path(deps_target);
    // Defensive: both spellings may pin to the same physical directory/file; never
    // attempt to acquire the same lock twice or publish two targets that are one file.
    if (target_key(out_target) == target_key(deps_target)
        || target_key(first_lock_path) == target_key(second_lock_path)) {
      return usage("CLI002: 输出与清单指向同一路径: " + path_text(options.out));
    }
    // Ordering by lock identity also handles invocations that swap the targets.
    if (comparable(second_lock_path) < comparable(first_lock_path)) {
      std::swap(first_lock_path, second_lock_path);
    }
  }
  PublishLock first_lock, second_lock;
  if (!first_lock.acquire(first_lock_path, &failure)
      || (writes_manifest && !second_lock.acquire(second_lock_path, &failure))) {
    return io_failure("CLI003", failure);
  }
  std::vector<Staged> staged;
  // 兜底清理：暂存文件一旦写盘，任何抛出（例如给备份路径分配内存时 bad_alloc）都会跳过
  // 下面逐个 return 的清理。作用域守卫在"未全部提交"时删掉所有暂存文件。
  bool all_committed = false;
  struct StagedCleanup {
    std::vector<Staged>& items;
    bool& committed;
    ~StagedCleanup() {
      if (committed) return;
      for (const Staged& item : items) discard_staged(item);
    }
  } cleanup{staged, all_committed};
  staged.resize(writes_manifest ? 2 : 1);
  if (!stage_file(out_target, png, &staged[0], &failure)) {
    return io_failure("CLI003", failure);
  }
  if (writes_manifest && !stage_file(deps_target, manifest, &staged[1], &failure)) {
    return io_failure("CLI003", failure);
  }
  // The targets may have changed while waiting for the locks. Check both before replacing either.
  if (const int result = check_output_target(out_target, "输出路径"); result != 0) return result;
  if (writes_manifest) {
    if (const int result = check_output_target(deps_target, "--deps 路径"); result != 0) return result;
  }
  if (const int result = check_pinned_source(out_target, path_text(options.out), "输出路径", sources); result != 0) return result;
  if (writes_manifest) {
    if (const int result = check_pinned_source(deps_target, path_text(options.deps), "--deps 路径", sources); result != 0) return result;
  }
  if (!writes_manifest) {
    if (!out_dir.verify(&failure)) return io_failure("CLI003", failure);
    // 只有一个 PNG：一次原子替换即可。双阶段提交会先把旧 PNG 挪到备份再装新的，
    // 两步之间读侧看不到文件，进程此时退出还会把旧 PNG 留在备份路径。
    std::string why;
    if (!replace_file(staged[0].temp, out_target, &why)) {
      return io_failure("CLI003", path_text(options.out) + ": " + why);
    }
    all_committed = true;
    // 单文件路径不等于没有清单：--deps - 要把清单写到 stdout（writes_manifest 为 false
    // 只表示「不写清单文件」）。漏掉这一句会让命令返回 0 却什么都不输出。
    return publish_manifest(options.deps, manifest, sources, &failure);
  }
  if (!commit_staged(staged, out_dir, deps_dir, &failure)) {
    return io_failure("CLI003", failure);
  }
  all_committed = true;
  return deps_is_stdout ? publish_manifest(options.deps, manifest, sources, &failure) : 0;
}

#ifdef _WIN32
// 窄 argv 的转换在 CRT 启动阶段按**进程活动代码页**完成，代码页 936 下 `root-😀` 会变成
// `root-??`，合法路径因此指向别的目录（exit 4 / CLI001）。走 wmain 拿宽参数、按原生
// 宽字符串原样传给 run_main：宿主路径参数不经过任何代码页或 UTF-8 往返，NTFS 名字里
// 合法的未配对代理项也能无损落盘。文本/逻辑参数由 run_main 自己严格转成 UTF-8。
int wmain(int argc, wchar_t** argv) {
  // stdout/stderr 必须是**二进制**模式：Windows 文本模式会把 '\n' 翻成 CRLF，而 Java CLI
  // 与 texel_capabilities_json() 都只写 '\n'。翻了之后 `--deps -` 与 capabilities 的字节
  // 就不一致，与 Java CLI 的逐字节差分也会在 Windows 上假红。
  _setmode(_fileno(stdout), _O_BINARY);
  _setmode(_fileno(stderr), _O_BINARY);
  // 最外层兜底：发布阶段的 bad_alloc（备份路径、暂存表、清单缓冲）不该让进程异常终止。
  // 规范 Extension §10.2.1 要求以受控方式报告内存不足，所以这里只写静态文本、不分配。
  try {
    std::vector<NativeString> args;
    args.reserve(argc > 1 ? static_cast<std::size_t>(argc - 1) : 0);
    for (int index = 1; index < argc; ++index) {
      args.emplace_back(argv[index], std::wcslen(argv[index]));
    }
    return run_main(args);
  } catch (const std::bad_alloc&) {
    std::fputs("texel-compiler-cpp: CLI001: 内存不足\n", stderr);
    return 4;
  } catch (...) {
    std::fputs("texel-compiler-cpp: CLI001: 未预期的内部失败\n", stderr);
    return 4;
  }
}
#else
int main(int argc, char** argv) {
  // 管道被读端提前关闭时，默认处置是 SIGPIPE 直接杀死进程（返回码 -13），受控的 I/O 错误
  // 路径（fwrite/fflush 返回错误 -> CLI003 / exit 4）根本执行不到。忽略它，写入改为返回
  // EPIPE，让现有的检查照常触发。只在 CLI 入口设置：库代码（core/capi）不安装任何处理器。
  std::signal(SIGPIPE, SIG_IGN);
  // 最外层兜底：发布阶段的 bad_alloc（备份路径、暂存表、清单缓冲）不该让进程异常终止。
  // 规范 Extension §10.2.1 要求以受控方式报告内存不足，所以这里只写静态文本、不分配。
  try {
    return run_main(std::vector<std::string>(argv + 1, argv + argc));
  } catch (const std::bad_alloc&) {
    std::fputs("texel-compiler-cpp: CLI001: 内存不足\n", stderr);
    return 4;
  } catch (...) {
    std::fputs("texel-compiler-cpp: CLI001: 未预期的内部失败\n", stderr);
    return 4;
  }
}
#endif
