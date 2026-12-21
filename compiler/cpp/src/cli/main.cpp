#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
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
      *failure = candidate.string() + ": 无法创建";
      return false;
    }
  }
  if (handle == nullptr) {
    // 八个候选全被占用：一个都不是我们创建的，所以 out->temp 保持为空，
    // discard_staged 不会去删任何**别人的**文件。
    *failure = target.string() + ": 暂存文件名连续冲突";
    return false;
  }
  const std::size_t written = bytes.empty() ? 0 : std::fwrite(bytes.data(), 1, bytes.size(), handle);
  const bool flushed = std::fflush(handle) == 0;
  const bool closed = std::fclose(handle) == 0;
  if (written != bytes.size() || !flushed || !closed) {
    std::error_code ignored;
    std::filesystem::remove(out->temp, ignored);
    *failure = out->temp.string() + ": 写入不完整";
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
    if (pin()) return true;
    *failure = original_.string() + ": 无法固定输出目录";
    return false;
  }

  std::filesystem::path target(const std::filesystem::path& path) const {
    auto leaf = path.filename();
#ifdef _WIN32
    // The pinned path uses Win32's extended syntax, which otherwise preserves
    // suffixes that ordinary DOS paths strip.
    if (path.native().compare(0, 4, LR"(\\?\)") != 0) {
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
    *failure = original_.string() + ": 输出目录在发布前已更换或无法验证";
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
        *failure = path_.string() + ": 无法打开锁文件: " + why;
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    *failure = path_.string() + ": 输出目标被另一个进程占用（锁等待超时）";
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
  std::error_code code;
  const std::filesystem::path absolute = std::filesystem::absolute(path, code);
  const std::filesystem::path base = code ? path : absolute;
  const std::filesystem::path real = std::filesystem::weakly_canonical(base, code);
  return code ? base.lexically_normal() : real;
}

#ifdef _WIN32
// 非 ASCII 名称段 -> 比较键：按 Windows NLS 的简单大写映射（LCMapStringEx），与 NTFS 的
// $UpCase 名称比较表一致（实测 σ/Σ 共键，而 ς、µ、ſ、K 开尔文符号不与同形字母共键）。
// 旧实现对 UTF-8 第二个字节机械 +0x20，跨字节边界的希腊/西里尔字母会算出错误的键
// （Σ -> 0xCE 0xC3，σ 保持不变），同一目标的两种拼写于是绕过 CLI002，清单覆盖 PNG
// 且命令仍返回 0。
std::string fold_case(const char* data, std::size_t length) {
  std::uint32_t code_point = 0;
  if (length == 2) {
    code_point = (static_cast<std::uint32_t>(static_cast<unsigned char>(data[0]) & 0x1Fu) << 6)
        | (static_cast<std::uint32_t>(static_cast<unsigned char>(data[1])) & 0x3Fu);
  } else if (length == 3) {
    code_point = (static_cast<std::uint32_t>(static_cast<unsigned char>(data[0]) & 0x0Fu) << 12)
        | (static_cast<std::uint32_t>(static_cast<unsigned char>(data[1]) & 0x3Fu) << 6)
        | (static_cast<std::uint32_t>(static_cast<unsigned char>(data[2])) & 0x3Fu);
  } else if (length == 4) {
    code_point = (static_cast<std::uint32_t>(static_cast<unsigned char>(data[0]) & 0x07u) << 18)
        | (static_cast<std::uint32_t>(static_cast<unsigned char>(data[1]) & 0x3Fu) << 12)
        | (static_cast<std::uint32_t>(static_cast<unsigned char>(data[2]) & 0x3Fu) << 6)
        | (static_cast<std::uint32_t>(static_cast<unsigned char>(data[3])) & 0x3Fu);
  } else {
    return std::string(data, length);
  }
  wchar_t source[2];
  int units = 0;
  if (code_point >= 0x10000) {
    const std::uint32_t offset = code_point - 0x10000;
    source[0] = static_cast<wchar_t>(0xD800 + (offset >> 10));
    source[1] = static_cast<wchar_t>(0xDC00 + (offset & 0x3FF));
    units = 2;
  } else {
    source[0] = static_cast<wchar_t>(code_point);
    units = 1;
  }
  wchar_t mapped[4];
  const int written = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE, source, units,
                                    mapped, 4, nullptr, nullptr, 0);
  if (written <= 0 || written > 4) return std::string(data, length);
  // 结果若落回 ASCII 大写（理论上不会，但保持与 ASCII 分支的小写键一致）。
  if (written == 1 && mapped[0] >= L'A' && mapped[0] <= L'Z') {
    mapped[0] = static_cast<wchar_t>(mapped[0] + (L'a' - L'A'));
  }
  std::uint32_t first = mapped[0];
  if (written == 1 && first == code_point) return std::string(data, length);
  std::string out;
  for (int step = 0; step < written; ++step) {
    std::uint32_t value = static_cast<std::uint32_t>(mapped[step]);
    if (value >= 0xD800 && value <= 0xDBFF && step + 1 < written) {
      const std::uint32_t low = static_cast<std::uint32_t>(mapped[step + 1]);
      if (low >= 0xDC00 && low <= 0xDFFF) {
        value = 0x10000 + ((value - 0xD800) << 10) + (low - 0xDC00);
        ++step;
      }
    }
    texel::append_code_point(out, value);
  }
  return out;
}
#endif

std::string comparable_spelling(const std::filesystem::path& path) {
  std::string text = path.generic_u8string();
#ifdef _WIN32
  // Windows 上两个路径是否指向同一文件由**文件系统命名规则**决定，而不是字节相等：
  // 大小写不敏感（含非 ASCII 的 Unicode 折叠），且文件名末尾的点与空格会被 Win32 去掉
  // （"out.png." 与 "out.png" 是同一个文件）。只折叠 A-Z 会漏掉两点，导致两个输出路径
  // 绕过 CLI002，随后清单把 PNG 顶掉而命令仍返回 0。
  //
  // 这里不依赖 std::filesystem::equivalent：两个目标都还不存在时它判不了身份。
  std::string folded;
  folded.reserve(text.size());
  // 游标只在一个地方前进：每轮恰好走掉一个**字符**的字节数。早先在分支里 `++index`/`index += length`
  // 之外又让 for 的增量再 +1，于是每轮跳过一个字节——`a1.png` 与 `a2.png` 折叠成同一个串，
  // 保留名检查也把 `.texel-lock.*` 吞成别的样子。
  for (std::size_t index = 0; index < text.size();) {
    const unsigned char lead = static_cast<unsigned char>(text[index]);
    std::size_t length = 1;
    if (lead >= 0xF0) {
      length = 4;
    } else if (lead >= 0xE0) {
      length = 3;
    } else if (lead >= 0xC0) {
      length = 2;
    }
    if (index + length > text.size()) length = text.size() - index;
    if (length == 1) {
      folded.push_back(static_cast<char>(std::tolower(lead)));
    } else {
      // 非 ASCII：按简单 Unicode 折叠（只处理有大小写对偶的常见区段）。
      folded += fold_case(text.data() + index, length);
    }
    index += length;
  }
  // Win32 会去掉每个路径分量末尾的点与空格。
  std::string trimmed;
  trimmed.reserve(folded.size());
  std::size_t segment = 0;
  for (std::size_t index = 0; index <= folded.size(); ++index) {
    if (index == folded.size() || folded[index] == '/') {
      std::size_t stop = index;
      while (stop > segment && (folded[stop - 1] == '.' || folded[stop - 1] == ' ')) {
        --stop;
      }
      trimmed.append(folded, segment, stop - segment);
      if (index < folded.size()) trimmed.push_back('/');
      segment = index + 1;
    }
  }
  return trimmed;
#else
  return text;
#endif
}

std::string comparable(const std::filesystem::path& path) {
  return comparable_spelling(realish(path));
}

std::filesystem::path lock_path(const std::filesystem::path& target) {
  // The lock lives in the target directory, so parent aliases already share it.
  // Hash only the final name: rename replaces that directory entry, even if it is a link.
  return target.parent_path() /
      (".texel-lock." + texel::sha256_hex(comparable_spelling(target.filename())));
}

bool same_target(const std::filesystem::path& first, const std::filesystem::path& second) {
  std::error_code code;
  return comparable(first) == comparable(second)
      || std::filesystem::equivalent(first, second, code);
}

bool strict_ancestor(const std::filesystem::path& first, const std::filesystem::path& second) {
  // Compare canonical parent components using the same host spelling rules as same_target.
  const std::string ancestor = comparable(first);
  const auto directory = second.parent_path();
  for (auto parent = realish(directory.empty() ? "." : directory); !parent.empty();) {
    if (comparable_spelling(parent) == ancestor) return true;
    auto next = parent.parent_path();
    if (next == parent) break;
    parent = std::move(next);
  }
  return false;
}

// 输出/清单不得覆盖任何**源文件**（入口或依赖）：写完 PNG 就把 .pxl 顶掉，命令还报成功。
// 只解析发布目标；源路径是在读取时从已打开的句柄取得的。
std::string conflicting_source(const std::filesystem::path& target,
                               const texel::FileResolver::ReadSources& sources) {
  const std::string wanted = comparable(target);
  for (const auto& [logical, physical] : sources) {
    if (comparable_spelling(physical) == wanted) {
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
  const std::string wanted = comparable(target);
  for (const auto& [logical, physical] : sources) {
    std::error_code code;
    if (comparable_spelling(physical) == wanted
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
      return usage(std::string(label) + "是一个目录: " + target.string());
    }
    if (!code && kind != std::filesystem::file_type::regular) {
      return usage(std::string(label) + "是已存在的非常规文件: " + target.string());
    }
  }
  if (is_symlink_loop(code)) {
    return usage(std::string("CLI002: ") + label + "包含符号链接环: " + target.string());
  }
  if (code && code != std::errc::no_such_file_or_directory) {
    return io_failure("CLI003", target.string() + ": 无法查询目标");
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
    *why = target.string() + ": 无法查看目标类型: " + status_error.message();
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
        *why = target.string() + ": 无法读取符号链接目标: " + read_error.message();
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
      *why = target.string() + ": 无法为符号链接产物建立备份: " + link_error.message();
      return false;
    }
    // 硬链接不可用（或这卷不支持）：只有能证明目标没有别的名字时才允许复制。
    std::error_code count_error;
    const auto links = std::filesystem::hard_link_count(target, count_error);
    if (count_error || links != 1) {
      *why = target.string() + ": 无法为与其它名字共享 inode 的产物建立保身份备份: "
             + link_error.message();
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
      *why = target.string() + ": 备份文件名连续冲突";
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
      *why = target.string() + ": 备份复制失败";
      return false;
    }
    guard.armed = false;
    backup_out->swap(partial);
    return true;
  }
  *why = target.string() + ": 备份文件名连续冲突";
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
      message = target.string() + ": " + detail;
      if (first_restore_failure < staged.size()) {
        const auto& item = staged[first_restore_failure];
        const auto directory = (first_restore_failure == 0 ? out_dir : deps_dir).display_directory();
        message += "；无法恢复 " + item.target.filename().string();
        if (!directory.empty()) {
          message += "，备份保留在 " + (directory / item.backup.filename()).string();
        } else {
          message += "，无法获取备份目录；备份文件名为 " + item.backup.filename().string();
        }
      }
      if (first_remove_failure < staged.size()) {
        message += "；无法移除新目标 " + staged[first_remove_failure].target.string();
      }
    } catch (...) {
      message = target.string() + ": " + detail + "；回滚已完成，但诊断文本分配失败";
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
bool is_internal_name(const std::filesystem::path& component) {
  const std::string name = comparable_spelling(component);
  for (const char* prefix : { ".texel-lock.", ".texel-tmp.", ".texel-bak." }) {
    if (name.rfind(prefix, 0) == 0) return true;
  }
  constexpr std::string_view lock_suffix = ".texel-lock";
  if (name.size() >= lock_suffix.size()
      && name.compare(name.size() - lock_suffix.size(), lock_suffix.size(), lock_suffix) == 0) {
    return true;
  }
  for (const std::string_view marker : {".texel-tmp.", ".texel-bak."}) {
    const auto pos = name.rfind(marker);
    if (pos == std::string::npos) continue;
    const auto digits = name.find_first_not_of("0123456789", pos + marker.size());
    if (digits != std::string::npos && digits > pos + marker.size() && name[digits] == '-'
        && digits + 1 < name.size()
        && name.find_first_not_of("0123456789", digits + 1) == std::string::npos) {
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

int ensure_output_parent(const std::filesystem::path& target) {
  const auto parent = target.parent_path();
  if (parent.empty()) return 0;
  std::error_code code;
  std::filesystem::create_directories(parent, code);
  if (code) return io_failure("CLI003", parent.string() + ": 无法创建输出目录: " + code.message());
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
    *failure = path.string() + ": " + why;
    return false;
  }
  // 替换成功：暂存文件已经变成目标文件，不能再删。
  guard.release();
  return true;
}

int publish_manifest(const std::string& deps, const std::string& manifest,
                     const texel::FileResolver::ReadSources& sources, std::string* failure) {
  if (deps.empty()) {
    return 0;
  }
  if (deps == "-") {
    const std::size_t written = std::fwrite(manifest.data(), 1, manifest.size(), stdout);
    const bool flushed = std::fflush(stdout) == 0;
    if (written != manifest.size() || !flushed) {
      return io_failure("CLI003", "stdout: 清单写入不完整");
    }
    return 0;
  }
  PublishDirectory directory;
  if (!directory.pin(deps, failure)) return io_failure("CLI003", *failure);
  const auto target = directory.target(deps);
  PublishLock lock;
  if (!lock.acquire(lock_path(target), failure)) return io_failure("CLI003", *failure);
  if (const int result = check_output_target(target, "--deps 路径"); result != 0) return result;
  if (const int result = check_pinned_source(target, deps, "--deps 路径", sources); result != 0) return result;
  if (!write_file_atomically(directory, target, manifest, failure)) {
    return io_failure("CLI003", *failure);
  }
  return 0;
}

struct Options {
  std::string mode;
  std::string entry;
  std::string asset_root;
  std::string out;
  std::string deps;
};

}  // namespace

int run_main(int argc, char** argv) {
  std::vector<std::string> args(argv + 1, argv + argc);
  if (!args.empty() && args[0] == "capabilities") {
    if (args.size() == 2 && args[1] == "--json") {
      const std::string json = texel::capabilities_json();
      std::fwrite(json.data(), 1, json.size(), stdout);
      return 0;
    }
    return usage("capabilities 只接受 --json");
  }
  if (!args.empty() && (args[0] == "--help" || args[0] == "-h")) {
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
  options.mode = args[0];
  if (options.mode != "compile" && options.mode != "check") {
    return usage("未知子命令 " + options.mode);
  }
  std::map<std::string, std::string> binds;
  for (std::size_t i = 1; i < args.size(); ++i) {
    const std::string& argument = args[i];
    const bool has_value = i + 1 < args.size();
    if (argument == "--asset-root" || argument == "--deps" || argument == "-o" || argument == "--out"
        || argument == "--bind") {
      if (!has_value) {
        return usage(argument + " 缺少参数");
      }
      const std::string value = args[++i];
      if (argument == "--asset-root") {
        options.asset_root = value;
      } else if (argument == "--deps") {
        // 显式给出空值是用法错误：`--deps ""` 会让 options.deps 变成空串，而空串与「没给
        // --deps」在这里不可区分，结果是不写清单却退出 0——调用方以为拿到了依赖表。
        // 省略 --deps 与 `--deps -` 的行为不变。
        if (value.empty()) {
          return usage("--deps 需要非空路径（省略 --deps 不写清单，--deps - 写到标准输出）");
        }
        options.deps = value;
      } else if (argument == "-o" || argument == "--out") {
        if (!options.out.empty()) {
          return usage("只能给出一个输出参数（-o / --out）");
        }
        options.out = value;
      }
      if (argument == "--bind") {
        const std::size_t equals = value.find('=');
        // 与 Main.java:1058-1063 一致：缺 '=' 或 '=' 在首位都是用法错误，不能把空名塞进绑定表
        //（那样它会被当成"未声明参数"，报出与用法无关的 PXL012）。
        if (equals == std::string::npos || equals == 0) {
          return usage("--bind 需要 name=value，收到 " + value);
        }
        // 与 Main.java:1063 一致：裸文本入 map，同名后者覆盖前者。
        binds[value.substr(0, equals)] = value.substr(equals + 1);
      }
      continue;
    }
    if (!argument.empty() && argument[0] == '-') {
      return usage("未知选项 " + argument);
    }
    if (!options.entry.empty()) {
      return usage("一次调用只接受一个入口（PRD §17.1）");
    }
    options.entry = argument;
  }
  if (options.entry.empty()) {
    return usage(options.mode + " 需要入口的逻辑路径");
  }
  if (options.asset_root.empty()) {
    return usage(options.mode + " 需要 --asset-root");
  }
  if (options.mode == "check" && !options.out.empty()) {
    return usage("check 不接受输出路径");
  }
  if (options.mode == "compile" && options.out.empty()) {
    return usage("compile 需要一个显式 -o 输出路径");
  }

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
  const bool writes_manifest = !options.deps.empty() && options.deps != "-";
  // 内部命名空间（锁、暂存、备份）不能被业务输出占用：B 用 -o out.png.texel-lock 就能把
  // A 正在持有的锁文件替换掉——POSIX 上 A 的锁绑在旧 inode，C 随后锁住新 inode，两个发布
  // 同时进行，留下「C 的 PNG + A 的清单」。所以业务目标一律禁止落在这些后缀上。
  if (options.mode != "check") {
    if (uses_internal_namespace(options.out)) {
      return usage("输出路径占用了内部文件的命名空间: " + options.out);
    }
  }
  if (writes_manifest && uses_internal_namespace(options.deps)) {
    return usage("--deps 路径占用了内部文件的命名空间: " + options.deps);
  }
  if (options.mode != "check" && writes_manifest
      && (strict_ancestor(options.out, options.deps)
          || strict_ancestor(options.deps, options.out))) {
    return io_failure("CLI003", "输出与清单路径不能互相嵌套");
  }
  if (options.mode != "check") {
    if (const int result = check_output_target(options.out, "输出路径"); result != 0) return result;
  }
  if (writes_manifest) {
    if (const int result = check_output_target(options.deps, "--deps 路径"); result != 0) return result;
  }
  if (writes_manifest) {
    const std::string clash =
        conflicting_source(options.deps, sources);
    if (!clash.empty()) {
      return usage("CLI002: --deps 路径与源文件相同: " + options.deps + "（" + clash + "）");
    }
  }
  if (options.mode != "check") {
    const std::string clash =
        conflicting_source(options.out, sources);
    if (!clash.empty()) {
      return usage("CLI002: 输出路径与源文件相同: " + options.out + "（" + clash + "）");
    }
    if (writes_manifest && same_target(options.out, options.deps)) {
      return usage("CLI002: 输出与清单指向同一路径: " + options.out);
    }
    // 清单路径不能落在**内部锁文件**上，理由是路径本身，不是内容：
    //   Windows —— 句柄以 dwShareMode=0 打开，而 commit 阶段要把清单 rename 到该路径，
    //              共享模式禁止这种替换，rename 必然失败；
    //   POSIX   —— rename 会**替换 inode**，我们持有的 fd 指向旧 inode，之后另一个进程
    //              加锁落在新 inode 上，互斥从那一刻起真的失效。
    if (writes_manifest && comparable(options.deps) == comparable(lock_path(options.out))) {
      return usage("CLI002: 清单路径与内部锁文件相同: " + options.deps);
    }
  }
  if (options.mode != "check") {
    if (const int result = ensure_output_parent(options.out); result != 0) return result;
  }
  if (writes_manifest) {
    if (const int result = ensure_output_parent(options.deps); result != 0) return result;
  }
  if (options.mode == "check") {
    // check 不产出 PNG，清单就是它唯一的产物（集成层靠 check --deps 收集依赖）。
    return publish_manifest(options.deps, manifest, sources, &failure);
  }
  // PNG 与清单**一组提交**：先各自 stage，再一起 commit。分开做的话，清单写失败会在
  // 磁盘上留下「新 PNG + 旧清单」，而调用方只看到一个退出码 4。
  // 锁必须覆盖"两个目标都提交完"这一段；提前拿、commit 之后自然析构释放。
  PublishDirectory out_dir, deps_dir;
  if (!out_dir.pin(options.out, &failure)
      || (writes_manifest && !deps_dir.pin(options.deps, &failure))) {
    return io_failure("CLI003", failure);
  }
  const auto out_target = out_dir.target(options.out);
  const auto deps_target = writes_manifest ? deps_dir.target(options.deps) : std::filesystem::path();
  auto first_lock_path = lock_path(out_target);
  std::filesystem::path second_lock_path;
  if (writes_manifest) {
    second_lock_path = lock_path(deps_target);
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
  if (const int result = check_pinned_source(out_target, options.out, "输出路径", sources); result != 0) return result;
  if (writes_manifest) {
    if (const int result = check_pinned_source(deps_target, options.deps, "--deps 路径", sources); result != 0) return result;
  }
  if (!writes_manifest) {
    if (!out_dir.verify(&failure)) return io_failure("CLI003", failure);
    // 只有一个 PNG：一次原子替换即可。双阶段提交会先把旧 PNG 挪到备份再装新的，
    // 两步之间读侧看不到文件，进程此时退出还会把旧 PNG 留在备份路径。
    std::string why;
    if (!replace_file(staged[0].temp, out_target, &why)) {
      return io_failure("CLI003", options.out + ": " + why);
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
  return options.deps == "-" ? publish_manifest(options.deps, manifest, sources, &failure) : 0;
}

int main(int argc, char** argv) {
#ifdef _WIN32
  // stdout/stderr 必须是**二进制**模式：Windows 文本模式会把 '\n' 翻成 CRLF，而 Java CLI
  // 与 texel_capabilities_json() 都只写 '\n'。翻了之后 `--deps -` 与 capabilities 的字节
  // 就不一致，与 Java CLI 的逐字节差分也会在 Windows 上假红。
  _setmode(_fileno(stdout), _O_BINARY);
  _setmode(_fileno(stderr), _O_BINARY);
#endif
  // 最外层兜底：发布阶段的 bad_alloc（备份路径、暂存表、清单缓冲）不该让进程异常终止。
  // 规范 Extension §10.2.1 要求以受控方式报告内存不足，所以这里只写静态文本、不分配。
  try {
    return run_main(argc, argv);
  } catch (const std::bad_alloc&) {
    std::fputs("texel-compiler-cpp: CLI001: 内存不足\n", stderr);
    return 4;
  } catch (...) {
    std::fputs("texel-compiler-cpp: CLI001: 未预期的内部失败\n", stderr);
    return 4;
  }
}
