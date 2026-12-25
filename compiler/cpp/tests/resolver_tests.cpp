#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#ifdef _WIN32
#include <process.h>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <cstring>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "core/resolver.h"

namespace fs = std::filesystem;
// 每次运行独占的临时目录名：两个构建目录并行跑同一测试时，一个进程不能删掉
// 另一个进程正在读取的夹具。
std::string unique_temp_name(const char* stem) {
#ifdef _WIN32
  return std::string(stem) + "." + std::to_string(_getpid());
#else
  return std::string(stem) + "." + std::to_string(getpid());
#endif
}


namespace {
int g_failures = 0;
int g_checks = 0;
#ifdef _WIN32
fs::path deep_extended_path(const fs::path& value) {
  const fs::path::string_type& native = value.native();
  if (native.compare(0, 4, LR"(\\?\)") == 0) return value;
  if (native.size() >= 2 && native[0] == L'\\' && native[1] == L'\\') {
    return fs::path(LR"(\\?\UNC\)" + native.substr(2));
  }
  return fs::path(LR"(\\?\)" + native);
}
#endif
void check(bool condition, const std::string& name) {
  ++g_checks;
  if (!condition) {
    std::printf("FAIL %s\n", name.c_str());
    ++g_failures;
  }
}
void write_file(const fs::path& path, const std::string& bytes) {
  fs::create_directories(path.parent_path());
  std::ofstream out(path, std::ios::binary);
  out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}
// 只有「缺少建链接的权限」才允许跳过：其它创建失败是夹具问题，必须报出来。
bool is_permission_error(const std::filesystem::filesystem_error& failure) {
  const std::error_code code = failure.code();
  // Windows 建符号链接缺权限报 ERROR_PRIVILEGE_NOT_HELD(1314)，它不映射到通用的
  // permission_denied：只认后者会让这台机器上 resolver_tests 整个变红，而不是报 Skipped。
#ifdef _WIN32
  if (code.value() == 1314) return true;
#endif
  return code == std::errc::operation_not_permitted || code == std::errc::permission_denied
      || code == std::errc::function_not_supported;
}
// 1200 层深路径夹具只把「文件系统明确不支持该能力」的建目录错误当成合法跳过；
// 权限、盘满、非法路径等其它失败是夹具故障，必须记为测试失败而不是静默缩小覆盖面。
#ifdef _WIN32
bool is_deep_capability_error(DWORD code) {
  return code == ERROR_NOT_SUPPORTED || code == ERROR_INVALID_FUNCTION
      || code == ERROR_FILENAME_EXCED_RANGE;
}
#else
bool is_deep_capability_error(int code) {
  return code == ENOTSUP || code == EOPNOTSUPP || code == ENAMETOOLONG;
}
#endif

}  // namespace

int main() {
  fs::path sandbox = fs::temp_directory_path() / unique_temp_name("texel_resolver_tests");
  fs::remove_all(sandbox);
  fs::create_directories(sandbox / "root" / "parts");
  fs::create_directories(sandbox / "outside");
  write_file(sandbox / "root" / "parts" / "blade.pxl", "hello");
  write_file(sandbox / "outside" / "secret.pxl", "secret");
  // 符号链接在 Windows 上要区分文件/目录（std::filesystem 的 create_symlink 只建文件链接），
  // 而且没有开发者模式或权限时会抛 filesystem_error——测试不能因此整个 abort（0xC0000409
  // 什么信息都不给）。跳过时返回 77，由 CMake 的 SKIP_RETURN_CODE 报成 Skipped。
  // 两种链接**分别**处理：文件链接成功而目录链接失败时，前者的断言仍然有意义，一起跳过
  // 会少测一条。只有明确的「缺少权限」才跳过（这台机器确实建不了）；其它创建错误是
  // 夹具故障，必须报出来，而不是静默缩小覆盖面。
  bool file_link = false;
  bool dir_link = false;
  try {
    fs::create_symlink(sandbox / "outside" / "secret.pxl", sandbox / "root" / "link.pxl");
    fs::create_symlink("parts/blade.pxl", sandbox / "root" / "alias.pxl");
    file_link = true;
  } catch (const fs::filesystem_error& failure) {
    if (!is_permission_error(failure)) {
      std::printf("FAIL symlink fixture (file): %s\n", failure.what());
      return 1;
    }
    std::printf("SKIP file symlink: %s\n", failure.what());
  }
  try {
    fs::create_directory_symlink(sandbox / "outside", sandbox / "root" / "outdir");
    fs::create_directory_symlink("parts", sandbox / "root" / "indir");
    dir_link = true;
  } catch (const fs::filesystem_error& failure) {
    if (!is_permission_error(failure)) {
      std::printf("FAIL symlink fixture (dir): %s\n", failure.what());
      return 1;
    }
    std::printf("SKIP dir symlink: %s\n", failure.what());
  }
  const bool symlinks = file_link && dir_link;
  // 深路径夹具因文件系统能力限制而跳过时记在这里，最终在没有其它失败时以 77 退出。
  bool deep_skipped = false;

  texel::FileResolver::ReadSources sources;
  const auto resolver = texel::FileResolver::rooted_at(sandbox / "root", &sources);

  const std::string signature = "\x89PNG\r\n\x1a\n";
  const std::string png = signature + std::string(150000, 'a');
  write_file(sandbox / "root" / "large.png", png);
  const auto prefix = resolver.resolve_png_for_diagnostics("large.png");
  check(prefix.status == texel::ResolveStatus::kOk && prefix.bytes == signature,
        "resolver: PNG diagnostic read retains only the signature");
  check(resolver.resolve("large.png", "png").bytes == png,
        "resolver: normal PNG read retains all bytes");
  check(resolver.resolve_png_for_diagnostics("parts/blade.pxl").bytes == "hello",
        "resolver: diagnostic read preserves short files for kind checking");
  check(resolver.resolve_png_for_diagnostics("Large.png").status == texel::ResolveStatus::kCaseMismatch,
        "resolver: diagnostic read checks path spelling");

  auto ok = resolver.resolve("parts/blade.pxl", "");
  check(ok.status == texel::ResolveStatus::kOk && ok.bytes == "hello", "resolver: exact spelling");
  check(resolver.resolve("Parts/blade.pxl", "").status == texel::ResolveStatus::kCaseMismatch,
        "resolver: case mismatch is distinct from missing");
  check(resolver.resolve("parts/missing.pxl", "").status == texel::ResolveStatus::kMissing,
        "resolver: missing");
  // 混合用例：目录段只有大小写不同（实际是 parts/），末段却不存在 —— 整条逻辑路径折叠后
  // 并不等于任何现有文件，所以是 MISSING（PXL009），不是拼写不符（PXL008）。
  check(resolver.resolve("Parts/missing.pxl", "").status == texel::ResolveStatus::kMissing,
        "resolver: folded directory with a missing leaf is MISSING");
  check(resolver.resolve("Parts/Blade.pxl", "").status == texel::ResolveStatus::kCaseMismatch,
        "resolver: whole path matching only after folding is still a case mismatch");
  // Extension 8.3：内存 fixture 必须给出与真实目录相同的三分判定，否则大小写规则只能
  // 在 Windows 上被测到，平台无关的语料就用不上它了。
  texel::MemoryResolver memory;
  memory.add("parts/blade.pxl", "hello");
  check(memory.resolve("parts/blade.pxl", "").status == texel::ResolveStatus::kOk,
        "memory resolver: exact spelling");
  check(memory.resolve("Parts/blade.pxl", "").status == texel::ResolveStatus::kCaseMismatch,
        "memory resolver: case mismatch is distinct from missing");
  check(memory.resolve("parts/absent.pxl", "").status == texel::ResolveStatus::kMissing,
        "memory resolver: missing");
  check(memory.resolve("Parts/missing.pxl", "").status == texel::ResolveStatus::kMissing,
        "memory resolver: folded directory with a missing leaf is MISSING");
  check(resolver.resolve("../outside/secret.pxl", "").status == texel::ResolveStatus::kEscape,
        "resolver: dotdot segment is escape");
  if (file_link) {
    check(resolver.resolve("link.pxl", "").status == texel::ResolveStatus::kEscape,
          "resolver: symlink out of root is escape");
    const auto blade = fs::canonical(sandbox / "root" / "parts" / "blade.pxl");
    const auto alias = sandbox / "root" / "alias.pxl";
    fs::remove(sandbox / "outside" / "secret.pxl");
    check(resolver.resolve("link.pxl", "").status == texel::ResolveStatus::kEscape,
          "resolver: dangling external file link is still escape");
    check(resolver.resolve("alias.pxl", "").bytes == "hello", "resolver: reads internal alias");
    const auto root = sandbox / "root";
    fs::create_symlink("link.pxl", root / "outer.pxl");
    fs::create_symlink("parts/absent/leaf.pxl", root / "missing.pxl");
    fs::create_symlink("missing.pxl", root / "inner.pxl");
    check(resolver.resolve("outer.pxl", "").status == texel::ResolveStatus::kEscape,
          "resolver: indirect dangling external link is escape");
    check(resolver.resolve("inner.pxl", "").status == texel::ResolveStatus::kMissing,
          "resolver: indirect dangling internal link is missing");
    fs::create_symlink("loop-b.pxl", root / "loop-a.pxl");
    fs::create_symlink("loop-a.pxl", root / "loop-b.pxl");
    bool loop_io = false;
    try {
      resolver.resolve("loop-a.pxl", "");
    } catch (const texel::IoException&) {
      loop_io = true;
    }
    check(loop_io, "resolver: link cycle is a bounded host I/O error");
    fs::remove(alias);
    write_file(alias, "replacement");
    std::error_code alias_error;
    check(!sources.empty() && sources.back().first == "alias.pxl"
              && fs::equivalent(sources.back().second, blade, alias_error)
              && !alias_error,
          "resolver: read log keeps physical path after logical path changes");
  }
  if (dir_link) {
    write_file(sandbox / "outside" / "secret.pxl", "secret");
    check(resolver.resolve("outdir/secret.pxl", "").status == texel::ResolveStatus::kEscape,
          "resolver: symlinked directory out of root is escape");
    check(resolver.resolve("outdir/absent.pxl", "").status == texel::ResolveStatus::kEscape,
          "resolver: outside leaf existence does not affect escape");
    fs::create_directory_symlink(sandbox / "root" / "parts", sandbox / "outside" / "return");
    check(resolver.resolve("outdir/return/blade.pxl", "").status == texel::ResolveStatus::kEscape,
          "resolver: an external directory hop remains an escape");
    if (file_link) {
      fs::create_symlink("outdir/return/blade.pxl", sandbox / "root" / "roundtrip.pxl");
      check(resolver.resolve("roundtrip.pxl", "").status == texel::ResolveStatus::kEscape,
            "resolver: one link destination cannot leave and reenter root");
    }
    fs::remove_all(sandbox / "outside");
    check(resolver.resolve("outdir/absent.pxl", "").status == texel::ResolveStatus::kEscape,
          "resolver: dangling external directory link is still escape");
    check(resolver.resolve("indir/blade.pxl", "").status == texel::ResolveStatus::kOk,
          "resolver: follows internal directory link");
    check(resolver.resolve("indir/Blade.pxl", "").status == texel::ResolveStatus::kCaseMismatch,
          "resolver: exact spelling through internal directory link");
    // 24 层、每层两个仅大小写不同的目录别名（AA / Aa）：不记忆失败子树就会走成 2^24 条分支。
    // 大小写不敏感的文件系统（Windows / macOS 默认）上 AA 与 Aa 是同一个目录项，第二个别名
    // 建不出来，多别名歧义也不存在——这条回归只在区分大小写的文件系统上有意义。
    const auto root = sandbox / "root";
    bool alias_chain = true;
    fs::path previous = root;
    for (int level = 0; level < 24 && alias_chain; ++level) {
      const auto following = root / (".level" + std::to_string(level + 1));
      fs::create_directory(following);
      try {
        fs::create_directory_symlink(following, previous / "AA");
      } catch (const fs::filesystem_error& failure) {
        if (!is_permission_error(failure)) {
          std::printf("FAIL alias chain fixture: %s\n", failure.what());
          return 1;
        }
        alias_chain = false;
        break;
      }
      if (fs::exists(previous / "Aa")) {
        alias_chain = false;   // 大小写不敏感：两个名字是同一个目录项。
        break;
      }
      try {
        fs::create_directory_symlink(following, previous / "Aa");
      } catch (const fs::filesystem_error& failure) {
        if (!is_permission_error(failure)) {
          std::printf("FAIL alias chain fixture: %s\n", failure.what());
          return 1;
        }
        alias_chain = false;
        break;
      }
      previous = following;
    }
    if (alias_chain) {
      std::string aliased;
      for (int level = 0; level < 24; ++level) aliased += "aa/";
      aliased += "missing.pxl";
      check(resolver.resolve(aliased, "").status == texel::ResolveStatus::kMissing,
            "resolver: repeated alias searches are remembered by directory identity");
    } else {
      std::printf("SKIP alias chain: 文件系统区分大小写或无法建两个仅大小写不同的别名\n");
    }
  }

  // 同一段有两个仅大小写不同的兄弟目录时，完整折叠路径在哪个分支里都必须被找到。
  // 目录名避开已有的 parts，否则精确匹配会先命中。大小写不敏感的文件系统上两个名字
  // 是同一个目录，这条断言退化为单分支，由 Linux CI 覆盖多分支情形。
  {
    const auto root = sandbox / "root";
    fs::create_directory(root / "GEAR");
    fs::create_directory(root / "Gear");
    write_file(root / "Gear" / "blade.pxl", "hello");
    if (!fs::exists(root / "GEAR" / "blade.pxl")) {
      check(resolver.resolve("gear/blade.pxl", "").status == texel::ResolveStatus::kCaseMismatch,
            "resolver: folded match found in a later sibling branch");
      check(resolver.resolve("gear/absent.pxl", "").status == texel::ResolveStatus::kMissing,
            "resolver: missing in every folded sibling branch is MISSING");
    }
  }

  // 末段是目录（不是常规文件）的折叠候选不能把搜索停在 MISSING：候选分支走完所有段
  // 不算走通，必须继续试排在后面的 branch。布局：root/ICONS/icon.pxl 是目录，
  // root/Icons/icon.pxl 是常规文件，逻辑路径 icons/icon.pxl 应得 CASE_MISMATCH。
  // 目录名不能复用夹具里已有的 root/parts（它已精确存在），否则精确匹配先命中，永远
  // 走不到折叠候选分支。仅在两个大小写变体可共存（区分大小写）的文件系统上有意义：
  // 大小写不敏感的文件系统上它们是同一个目录项，这里直接跳过。
  {
    const auto root = sandbox / "root";
    fs::create_directories(root / "ICONS" / "icon.pxl");
    if (!fs::exists(root / "Icons" / "icon.pxl")) {
      write_file(root / "Icons" / "icon.pxl", "hello");
      check(resolver.resolve("icons/icon.pxl", "").status == texel::ResolveStatus::kCaseMismatch,
            "resolver: directory leaf in first folded candidate does not stop the search");
    }
  }

  // 区分大小写的文件系统上，一个目录可以同时有逐字节命中的空目录项 switch/parts/ 和仅大小写
  // 不同的 switch/PARTS/blade.pxl。请求 switch/parts/blade.pxl 时精确分支走不通，必须继续试
  // 折叠兄弟 PARTS 并报 CASE_MISMATCH（PXL008），而不是因为那个无关的空目录项报 MISSING；
  // 精确完整路径 switch/PARTS/blade.pxl 则必须 kOk。同样适用于中间段：switch/DEEP/ 为空，
  // 完整文件在 switch/deep/inner/blade.pxl。大小写不敏感的文件系统上大小写变体是同一个
  // 目录项，多分支断言直接跳过。
  {
    const auto root = sandbox / "root";
    fs::create_directories(root / "switch" / "parts");
    std::error_code ignored;
    fs::create_directory(root / "switch" / "PARTS", ignored);
    write_file(root / "switch" / "PARTS" / "blade.pxl", "switched");
    write_file(root / "switch" / "deep" / "inner" / "blade.pxl", "nested");
    fs::create_directory(root / "switch" / "DEEP", ignored);
    if (!fs::exists(root / "switch" / "parts" / "blade.pxl")
        && !fs::exists(root / "switch" / "DEEP" / "inner" / "blade.pxl")) {
      const auto exact = resolver.resolve("switch/PARTS/blade.pxl", "");
      check(exact.status == texel::ResolveStatus::kOk && exact.bytes == "switched",
            "resolver: exact complete path wins beside an empty folded sibling directory");
      const auto nested_exact = resolver.resolve("switch/deep/inner/blade.pxl", "");
      check(nested_exact.status == texel::ResolveStatus::kOk && nested_exact.bytes == "nested",
            "resolver: exact nested spelling resolves");
      check(resolver.resolve("switch/parts/blade.pxl", "").status
                == texel::ResolveStatus::kCaseMismatch,
            "resolver: exact empty directory does not hide a folded sibling file");
      check(resolver.resolve("switch/DEEP/inner/blade.pxl", "").status
                == texel::ResolveStatus::kCaseMismatch,
            "resolver: exact empty directory at an inner segment falls back to folded siblings");
    }
  }

  // Windows 上 NTFS 允许同时存在 x.png 与 x.png.，而普通 Win32 路径会把分量末尾的点
  // 规范化掉（x.png. 打开成 x.png）。resolver 的根由普通路径给出（与 CLI 相同），
  // 但每一次文件系统操作必须保留扩展长度拼写，才能读到各自的文件。
  {
    const fs::path root = sandbox / "root";
#ifdef _WIN32
    const auto extended = [](const fs::path& path) {
      const fs::path::string_type& native = path.native();
      if (native.compare(0, 4, LR"(\\?\)") == 0) return path;
      if (native.size() >= 2 && native[0] == L'\\' && native[1] == L'\\') {
        return fs::path(LR"(\\?\UNC\)" + native.substr(2));
      }
      return fs::path(LR"(\\?\)" + native);
    };
#else
    const auto extended = [](const fs::path& path) { return path; };
#endif
    write_file(root / "x.png", "nodot");
    {
      std::ofstream out(extended(root / "x.png."), std::ios::binary);
      out << "dot";
    }
    const auto nodot = resolver.resolve("x.png", "");
    const auto dot = resolver.resolve("x.png.", "");
    check(nodot.status == texel::ResolveStatus::kOk && nodot.bytes == "nodot",
          "resolver: plain name reads its own bytes beside a trailing-dot sibling");
    check(dot.status == texel::ResolveStatus::kOk && dot.bytes == "dot",
          "resolver: trailing-dot name reads its own bytes");
    // 清理也必须走扩展拼写：普通路径删不掉 x.png.。
    fs::remove(extended(root / "x.png."));
    fs::remove(root / "x.png");
  }

  // 长路径：十五层 255 字节目录 + 255 字节文件名，逻辑路径 4095 字节（logical_path 的上限
  // 4096 之内）。根前缀加在前面后 GetFinalPathNameByHandleW 需要超过 4096 个 wchar_t，
  // 定长缓冲会把合法的根内文件误报成宿主 I/O（CLI001）。Windows 上只有扩展长度拼写能
  // 建出并清理这种深度；建不出夹具时跳过，不把夹具问题算成实现失败。
  {
#ifdef _WIN32
    const auto long_extended = [](const fs::path& value) {
      const fs::path::string_type& native = value.native();
      if (native.compare(0, 4, LR"(\\?\)") == 0) return value;
      if (native.size() >= 2 && native[0] == L'\\' && native[1] == L'\\') {
        return fs::path(LR"(\\?\UNC\)" + native.substr(2));
      }
      return fs::path(LR"(\\?\)" + native);
    };
    const fs::path long_root = sandbox / "root";
    const std::string leaf = "f" + std::string(250, 'q') + ".pxl";
    std::string long_logical;
    fs::path long_dir = long_root;
    bool long_created = false;
    fs::path deepest;
    try {
      for (int level = 0; level < 15; ++level) {
        const std::string digits = std::to_string(level);
        const std::string name = "d" + digits + std::string(254 - digits.size(), 'p');
        long_dir /= name;
        fs::create_directory(long_extended(long_dir));
        long_logical += name + "/";
      }
      long_logical += leaf;
      deepest = long_dir;
      std::ofstream out(long_extended(long_dir / leaf), std::ios::binary);
      out << "long";
      out.close();
      long_created = static_cast<bool>(out);
    } catch (const fs::filesystem_error& failure) {
      std::printf("SKIP long path fixture: %s\n", failure.what());
    }
    if (long_created && long_logical.size() == 4095) {
      const auto long_result = resolver.resolve(long_logical, "");
      check(long_result.status == texel::ResolveStatus::kOk && long_result.bytes == "long",
            "resolver: long in-root path resolves through the dynamic real-path buffer");
      std::error_code ignored;
      fs::remove(long_extended(deepest / leaf), ignored);
      for (int level = 15; level > 0; --level) {
        // 逐层向上删：从最深一层开始，每次都用扩展拼写拼出该层路径。
        fs::path path;
        for (int step = 0; step < level; ++step) {
          const std::string step_digits = std::to_string(step);
          path /= "d" + step_digits + std::string(254 - step_digits.size(), 'p');
        }
        fs::remove(long_extended(long_root / path), ignored);
      }
    } else if (long_created) {
      std::printf("FAIL long path fixture: logical length=%zu\n", long_logical.size());
      ++g_failures;
    } else {
      std::printf("SKIP long path fixture: could not create deep path\n");
    }
#else
    std::printf("SKIP long path fixture: POSIX PATH_MAX\n");
#endif
  }

  // 段级包含：Windows 上大小写不敏感、POSIX 上敏感。真机 Windows 门禁之外，
  // 这条双断言是唯一能证明「平台差异被表达出来」的地方。
  check(texel::path_within("/root/a/b", "/root", false), "path_within: posix segment prefix");
  check(!texel::path_within("/root/bc", "/root/a", false), "path_within: no string prefix confusion");
  check(!texel::path_within("/ROOT/a", "/root", false), "path_within: posix is case sensitive");
  check(texel::path_within("/ROOT/a", "/root", true), "path_within: windows is case insensitive");
  check(!texel::path_within("/root", "/ROOT/a", true), "path_within: a shorter candidate is not contained");
  check(!texel::path_within("/other/a", "/root", true), "path_within: outside stays outside");
  check(texel::path_within("/root", "/root", true), "path_within: root contains itself");

  bool threw = false;
  try {
    texel::FileResolver::rooted_at(sandbox / "not-a-root");
  } catch (const texel::IoException&) {
    threw = true;
  }
  check(threw, "resolver: non-directory root is host io failure");

  // 深路径：每层先建精确目录 a，再尝试建仅大小写不同的兄弟 A（区分大小写文件系统上两者
  // 并存并形成歧义分支；Windows 上 A 与 a 是同一个目录项）。真实入口在 (.../a)^1200/e.pxl。
  // 旧实现每层递归一帧、并在递归期间一直持有父目录句柄：POSIX 默认 1024 个 fd 会 EMFILE，
  // 递归栈深度也随路径长度线性增长。这里钉住：显式栈迭代 + 任意时刻至多一个目录句柄。
  {
    const auto root = sandbox / "root";
    constexpr int kDepth = 1200;
    std::vector<fs::path> created;
    std::string skip_reason;
    bool failed = false;
    fs::path parent = root;
    for (int level = 0; level < kDepth && !failed; ++level) {
      const fs::path exact = parent / "a";
      const fs::path folded = parent / "A";
#ifdef _WIN32
      // Windows 的路径长度上限是 259 个字符：整条 1200 层链只能走 \\?\(或 \\?\UNC\) 扩展拼写。
      if (CreateDirectoryW(deep_extended_path(exact).c_str(), nullptr)) {
        created.push_back(exact);
      } else {
        const DWORD code = GetLastError();
        if (code != ERROR_ALREADY_EXISTS) {
          const std::string detail = "CreateDirectoryW(a) GetLastError="
              + std::to_string(static_cast<unsigned long>(code));
          if (is_deep_capability_error(code)) {
            skip_reason = detail;
            deep_skipped = true;
          } else {
            check(false, "deep path fixture setup failed: " + detail);
          }
          failed = true;
          break;
        }
      }
      // 大小写不敏感的文件系统（本机 NTFS）上第二个名字就是同一个目录项，报
      // ERROR_ALREADY_EXISTS；这不影响夹具，精确分支仍然存在。
      if (CreateDirectoryW(deep_extended_path(folded).c_str(), nullptr)) {
        created.push_back(folded);
      } else {
        const DWORD code = GetLastError();
        if (code != ERROR_ALREADY_EXISTS) {
          const std::string detail = "CreateDirectoryW(A) GetLastError="
              + std::to_string(static_cast<unsigned long>(code));
          if (is_deep_capability_error(code)) {
            skip_reason = detail;
            deep_skipped = true;
          } else {
            check(false, "deep path fixture setup failed: " + detail);
          }
          failed = true;
          break;
        }
      }
#else
      if (::mkdir(exact.c_str(), 0777) == 0) {
        created.push_back(exact);
      } else {
        const int code = errno;
        if (code != EEXIST) {
          const std::string detail = std::string("mkdir(a): ") + std::strerror(code);
          if (is_deep_capability_error(code)) {
            skip_reason = detail;
            deep_skipped = true;
          } else {
            check(false, "deep path fixture setup failed: " + detail);
          }
          failed = true;
          break;
        }
      }
      if (::mkdir(folded.c_str(), 0777) == 0) {
        created.push_back(folded);
      } else {
        const int code = errno;
        if (code != EEXIST) {
          const std::string detail = std::string("mkdir(A): ") + std::strerror(code);
          if (is_deep_capability_error(code)) {
            skip_reason = detail;
            deep_skipped = true;
          } else {
            check(false, "deep path fixture setup failed: " + detail);
          }
          failed = true;
          break;
        }
      }
#endif
      parent = exact;
    }
    fs::path leaf = parent / "e.pxl";
    // leaf_attempted 在打开之前就置位：打开成功但写入/关闭失败时，盘上仍可能留下
    // 一个空文件；清理必须照样删掉它，否则上层目录删不掉，remove_all 会抛异常。
    bool leaf_attempted = false;
    bool leaf_written = false;
    if (!failed) {
      leaf_attempted = true;
#ifdef _WIN32
      std::ofstream out(deep_extended_path(leaf), std::ios::binary);
#else
      std::ofstream out(leaf, std::ios::binary);
#endif
      out << "deep";
      out.close();
      leaf_written = static_cast<bool>(out);
      if (!leaf_written) {
        // 目录已经建好，写叶子失败只能是夹具故障，不能当成能力跳过。
        check(false, "deep path fixture leaf write failed: 无法在 1200 层目录下创建 e.pxl");
      }
    }
    if (leaf_written) {
      std::string chain;
      chain.reserve(static_cast<std::size_t>(kDepth) * 2 + 16);
      for (int level = 0; level < kDepth; ++level) chain += "a/";
      const auto deep_ok = resolver.resolve(chain + "e.pxl", "");
      check(deep_ok.status == texel::ResolveStatus::kOk && deep_ok.bytes == "deep",
            "resolver: 1200-level sibling chain resolves with bounded stack and handles");
      const auto deep_missing = resolver.resolve(chain + "absent.pxl", "");
      check(deep_missing.status == texel::ResolveStatus::kMissing,
            "resolver: 1200-level chain missing leaf is MISSING");
    } else if (deep_skipped) {
      std::printf("SKIP deep path fixture: %s\n", skip_reason.c_str());
    }
    // 清理必须自己从最深处向根逐层删：Windows 上普通路径超过 MAX_PATH，remove_all 也未必
    // 处理超长链；逐层使用扩展拼写最稳。全程走 error_code 重载，清理永远不抛异常——
    // 夹具写失败已经由上面的 check(false, ...) 记为失败，不能让清理把它变成 terminate。
    std::error_code ignored;
    if (leaf_attempted) {
#ifdef _WIN32
      fs::remove(deep_extended_path(leaf), ignored);
#else
      fs::remove(leaf, ignored);
#endif
    }
    for (auto it = created.rbegin(); it != created.rend(); ++it) {
#ifdef _WIN32
      fs::remove(deep_extended_path(*it), ignored);
#else
      fs::remove(*it, ignored);
#endif
    }
  }

  std::error_code cleanup_error;
  fs::remove_all(sandbox, cleanup_error);
  if (g_failures != 0) {
    std::printf("%d resolver checks failed\n", g_failures);
    return 1;
  }
  if (!symlinks || deep_skipped) {
    if (!symlinks) {
      std::printf("resolver_tests: %d checks OK, symlink assertions SKIPPED (需要符号链接权限)\n", g_checks);
    }
    if (deep_skipped) {
      std::printf("resolver_tests: %d checks OK, deep path fixture SKIPPED\n", g_checks);
    }
    return 77;
  }
  std::printf("resolver_tests: OK\n");
  return 0;
}
