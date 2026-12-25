#include <cstdio>
#include <filesystem>
#include <system_error>

#ifdef _WIN32
#include <windows.h>
#endif

int create_link(const std::filesystem::path& target, const std::filesystem::path& link) {
#ifdef _WIN32
  if (CreateSymbolicLinkW(link.c_str(), target.c_str(),
                          SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)) return 0;
  DWORD error = GetLastError();
  // Older Windows versions don't recognize the flag. Retry with the regular privilege check.
  if (error == ERROR_INVALID_PARAMETER) {
    if (CreateSymbolicLinkW(link.c_str(), target.c_str(), 0)) return 0;
    error = GetLastError();
  }
  std::fprintf(stderr, "CreateSymbolicLinkW failed with error %lu\n",
               static_cast<unsigned long>(error));
  return error == ERROR_PRIVILEGE_NOT_HELD ? 77 : 1;
#else
  std::error_code error;
  std::filesystem::create_symlink(target, link, error);
  if (!error) return 0;
  std::fprintf(stderr, "Cannot create symlink %s: %s\n", link.c_str(), error.message().c_str());
  // EPERM can also mean the filesystem does not support symlinks.
  return error == std::errc::permission_denied ? 77 : 1;
#endif
}

int main() {
  const int result = create_link("loop", "loop");
  if (result != 0) return result;
  return create_link("source.pxl", "assets/entry.pxl");
}
