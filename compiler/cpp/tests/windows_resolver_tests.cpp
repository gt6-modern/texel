// Windows 专属的 resolver 门禁：符号链接、junction、硬链接、大小写折叠。
//
// 为什么不能复用 resolver_tests：MSVC 的 std::filesystem::create_symlink 不带
// SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE，即使开了开发者模式也会 EPERM；
// junction 与硬链接在 std::filesystem 里根本没有对应入口。三者都必须走 Win32。
#include <windows.h>
#include <process.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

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

int g_checks = 0;
int g_failures = 0;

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

std::wstring wide(const fs::path& path) { return path.wstring(); }

// 开发者模式只放行**带标志**的非提权符号链接；MSVC STL 不传这个标志。
DWORD make_file_symlink(const fs::path& target, const fs::path& link) {
  return CreateSymbolicLinkW(wide(link).c_str(), wide(target).c_str(),
                             SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)
      ? ERROR_SUCCESS : GetLastError();
}

DWORD make_directory_symlink(const fs::path& target, const fs::path& link) {
  return CreateSymbolicLinkW(wide(link).c_str(), wide(target).c_str(),
                             SYMBOLIC_LINK_FLAG_DIRECTORY
                                 | SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)
      ? ERROR_SUCCESS : GetLastError();
}

bool symlink_created(DWORD error, const char* kind) {
  if (error == ERROR_SUCCESS) return true;
  const std::string detail = std::string(kind) + " symlink fixture: GetLastError="
      + std::to_string(error);
  if (error == ERROR_PRIVILEGE_NOT_HELD || error == ERROR_ACCESS_DENIED) {
    std::printf("SKIP %s\n", detail.c_str());
  } else {
    check(false, detail);
  }
  return false;
}

// junction：不需要任何权限，是最容易被忽略的逃逸面（std::filesystem 的 is_symlink 对它返回 false）。
bool make_junction(const fs::path& target, const fs::path& link) {
  // 命令串必须是宽的：.string() 按活动代码页转换，非 ASCII 临时目录（例如中文 %TEMP%）
  // 会变成不可用的路径，mklink 于是失败、整条 junction 断言跟着假红。
  const std::wstring command = L"cmd /c mklink /J \"" + link.wstring() + L"\" \""
      + target.wstring() + L"\" >nul 2>&1";
  return _wsystem(command.c_str()) == 0;
}

bool make_hardlink(const fs::path& target, const fs::path& link) {
  return CreateHardLinkW(wide(link).c_str(), wide(target).c_str(), nullptr) != 0;
}

// 扩展长度拼写：尾点目录项只能用 \\?\ 路径创建、写入与删除。
fs::path verbatim_path(const fs::path& path) {
  const fs::path::string_type& native = path.native();
  if (native.size() >= 4 && native.compare(0, 4, LR"(\\?\)") == 0) return path;
  return fs::path(LR"(\\?\)" + native);
}

}  // namespace

int main() {
  const fs::path sandbox = fs::temp_directory_path() / unique_temp_name("texel_windows_resolver_tests");
  std::error_code ignored;
  fs::remove_all(sandbox, ignored);
  fs::create_directories(sandbox / "root" / "Parts");
  fs::create_directories(sandbox / "outside");
  write_file(sandbox / "root" / "Parts" / "blade.pxl", "hello");
  write_file(sandbox / "outside" / "secret.pxl", "secret");

  const bool file_link = symlink_created(
      make_file_symlink(sandbox / "outside" / "secret.pxl", sandbox / "root" / "link.pxl"), "file");
  const bool dir_link = symlink_created(
      make_directory_symlink(sandbox / "outside", sandbox / "root" / "outdir"), "directory");
  const bool junction = make_junction(sandbox / "outside", sandbox / "root" / "junc");
  const bool hardlink = make_hardlink(sandbox / "outside" / "secret.pxl", sandbox / "root" / "hard.pxl");
  std::printf("links: file=%d dir=%d junction=%d hardlink=%d\n", file_link, dir_link, junction, hardlink);

  const texel::FileResolver resolver = texel::FileResolver::rooted_at(sandbox / "root");

  check(resolver.resolve("Parts/blade.pxl", "").status == texel::ResolveStatus::kOk,
        "windows: exact spelling resolves");
  // 大小写折叠：NTFS 默认不区分大小写，而规范要求逐字节拼写一致。
  check(resolver.resolve("parts/blade.pxl", "").status == texel::ResolveStatus::kCaseMismatch,
        "windows: case folding is CASE_MISMATCH, not OK");
  check(resolver.resolve("Parts/missing.pxl", "").status == texel::ResolveStatus::kMissing,
        "windows: missing stays distinct from case mismatch");
  // 混合用例：目录段只差大小写（实际存在的是 parts/），末段不存在 → 整条路径折叠后不
  // 等于任何现有文件，按 §8.2 是 MISSING 而不是 CASE_MISMATCH。
  check(resolver.resolve("parts/missing.pxl", "").status == texel::ResolveStatus::kMissing,
        "windows: folded directory with a missing leaf is MISSING");
  // 规范 Extension §7 把反斜杠与 .. 都判成 PXL008（逻辑路径非法），那个判定在 logical_path 层，
  // 不在这里。resolver 的契约是「绝不把根外的内容当成功读回来」，所以这里断言的是那条性质。
  const texel::ResolveResult backslash = resolver.resolve("..\\outside\\secret.pxl", "");
  check(!(backslash.status == texel::ResolveStatus::kOk && backslash.bytes == "secret"),
        "windows: backslash dotdot cannot read outside content");
  check(resolver.resolve("../outside/secret.pxl", "").status != texel::ResolveStatus::kOk,
        "windows: forward-slash dotdot cannot read outside content");

  if (file_link) {
    check(resolver.resolve("link.pxl", "").status == texel::ResolveStatus::kEscape,
          "windows: file symlink out of root is escape");
  }
  if (dir_link) {
    check(resolver.resolve("outdir/secret.pxl", "").status == texel::ResolveStatus::kEscape,
          "windows: directory symlink out of root is escape");
  }
  check(junction, "windows: create junction fixture");
  if (junction) {
    check(resolver.resolve("junc/secret.pxl", "").status == texel::ResolveStatus::kEscape,
          "windows: junction out of root is escape");
  }
  const bool alias = make_junction(sandbox / "ROOT" / "Parts", sandbox / "root" / "alias");
  check(alias, "windows: create junction with a case alias for the root");
  if (alias) {
    check(resolver.resolve("alias/blade.pxl", "").status == texel::ResolveStatus::kOk,
          "windows: a case alias for the same root directory stays inside");
  }

  // Enabling case sensitivity can require WSL support and host permissions.
  const fs::path sensitive = sandbox / "sensitive";
  fs::create_directory(sensitive);
  const HANDLE directory = CreateFileW(sensitive.c_str(), FILE_WRITE_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  DWORD case_sensitive = 1;  // FILE_CS_FLAG_CASE_SENSITIVE_DIR
  // Use the wire value for FileCaseSensitiveInfo for older Windows SDK headers.
  const bool enabled = directory != INVALID_HANDLE_VALUE
      && SetFileInformationByHandle(directory, static_cast<FILE_INFO_BY_HANDLE_CLASS>(23),
                                    &case_sensitive, sizeof(case_sensitive));
  if (directory != INVALID_HANDLE_VALUE) CloseHandle(directory);
  if (enabled) {
    write_file(sensitive / "root" / "asset.pxl", "inside");
    write_file(sensitive / "ROOT" / "asset.pxl", "outside");
    const bool sibling = make_junction(sensitive / "ROOT", sensitive / "root" / "sibling");
    check(sibling, "windows: create junction to distinct case-sensitive sibling");
    if (sibling) {
      const auto sensitive_resolver = texel::FileResolver::rooted_at(sensitive / "root");
      check(sensitive_resolver.resolve("asset.pxl", "").bytes == "inside",
            "windows: exact root works under a case-sensitive parent");
      check(sensitive_resolver.resolve("sibling/asset.pxl", "").status
                == texel::ResolveStatus::kEscape,
            "windows: a case-sensitive sibling is outside the root");
    }
  } else {
    std::puts("SKIP case-sensitive directory unavailable");
  }

  check(hardlink, "windows: create hardlink fixture");
  if (hardlink) {
    // 硬链接指向的是同一份文件数据，规范化路径仍在根内，所以**没有路径越界**可判。
    // 参考实现 FileAssetResolver 同样不查 nlink，这里如实断言当前语义而不是假装防住了。
    const texel::ResolveResult result = resolver.resolve("hard.pxl", "");
    check(result.status == texel::ResolveStatus::kOk && result.bytes == "secret",
          "windows: hardlink inside root reads through (parity with the Java resolver)");
  }

  if (junction) {
    const bool nested = make_junction(sandbox / "root" / "junc", sandbox / "root" / "nested");
    check(nested, "windows: create nested junction fixture");
    fs::remove_all(sandbox / "outside");
    if (nested) {
      check(resolver.resolve("nested/missing.pxl", "").status == texel::ResolveStatus::kEscape,
            "windows: nested dangling junction to an external directory is escape");
    }
    // mklink /J 要求目标目录已经存在：先建目标目录，再建 junction，成功后删掉目标目录，
    // 留下一个指向不存在目标的内部悬垂 junction。
    const fs::path absent = sandbox / "root" / "absent";
    fs::create_directories(absent);
    const bool internal = make_junction(absent, sandbox / "root" / "internal");
    check(internal, "windows: create dangling internal junction fixture");
    if (internal) {
      std::error_code removed_error;
      const bool removed = fs::remove(absent, removed_error);
      check(removed, "windows: remove dangling internal junction target");
      check(resolver.resolve("internal/missing.pxl", "").status == texel::ResolveStatus::kMissing,
            "windows: dangling internal junction is missing");
    }
  }

  // 尾点 asset root（F45-03）：roots 与 roots. 是两个不同的真实目录；普通拼写、verbatim
  // 拼写与相对路径都必须落到 roots.，不能静默读到无点兄弟。
  {
    fs::create_directories(sandbox / "roots");
    write_file(sandbox / "roots" / "entry.pxl", "plain-root");
    const fs::path dotted_root = sandbox / "roots.";
    std::error_code dotted_error;
    fs::create_directories(verbatim_path(dotted_root), dotted_error);
    check(!dotted_error, "windows: create trailing-dot roots directory fixture");
    if (!dotted_error) {
      {
        std::ofstream out(verbatim_path(dotted_root / "entry.pxl"), std::ios::binary);
        out << "dotted-root";
      }
      const texel::FileResolver plain_abs = texel::FileResolver::rooted_at(dotted_root);
      check(plain_abs.resolve("entry.pxl", "").bytes == "dotted-root",
            "windows: plain absolute trailing-dot root keeps its identity");
      const texel::FileResolver verbatim_abs =
          texel::FileResolver::rooted_at(verbatim_path(dotted_root));
      check(verbatim_abs.resolve("entry.pxl", "").bytes == "dotted-root",
            "windows: verbatim trailing-dot root keeps its identity");
      // Native NT prefix (\??\) must stay usable for both plain and dotted roots (F46-03).
      const fs::path nt_plain = fs::path(LR"(\??\)" + (sandbox / "roots").native());
      const texel::FileResolver nt_plain_resolver = texel::FileResolver::rooted_at(nt_plain);
      check(nt_plain_resolver.resolve("entry.pxl", "").bytes == "plain-root",
            "windows: NT-prefixed plain root keeps its identity");
      const fs::path nt_dotted = fs::path(LR"(\??\)" + dotted_root.native());
      const texel::FileResolver nt_dotted_resolver = texel::FileResolver::rooted_at(nt_dotted);
      check(nt_dotted_resolver.resolve("entry.pxl", "").bytes == "dotted-root",
            "windows: NT-prefixed trailing-dot root keeps its identity");
      const fs::path previous = fs::current_path();
      fs::current_path(sandbox);
      bool relative_ok = false;
      try {
        const texel::FileResolver relative = texel::FileResolver::rooted_at(fs::path("roots."));
        relative_ok = relative.resolve("entry.pxl", "").bytes == "dotted-root";
      } catch (const std::exception&) {
        relative_ok = false;
      }
      fs::current_path(previous);
      check(relative_ok, "windows: relative trailing-dot root keeps its identity");
      fs::remove_all(verbatim_path(dotted_root), ignored);
    }
  }

  fs::remove_all(sandbox, ignored);
  if (g_failures != 0) {
    std::printf("%d/%d windows resolver checks failed\n", g_failures, g_checks);
    return 1;
  }
  std::printf("windows_resolver_tests: %d checks OK\n", g_checks);
  return 0;
}
