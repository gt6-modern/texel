#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#endif
#include <map>
#include <string>
#include <vector>

#include "cli/capabilities.h"
#include "core/doc.h"
#include "core/error.h"
#include "core/manifest.h"
#include "core/resolver.h"
#include "core/session.h"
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
int usage(const std::string& message) {
  const std::string line = message.rfind("CLI00", 0) == 0 ? message : "CLI004: " + message;
  std::fprintf(stderr, "%s: %s\n", kProgram, line.c_str());
  return 2;
}

int io_failure(const std::string& code, const std::string& detail) {
  std::fprintf(stderr, "%s: %s: I/O 失败: %s\n", kProgram, code.c_str(), detail.c_str());
  return 4;
}

int format_failure(const texel::PxlError& error) {
  std::fprintf(stderr, "%s: %s: %s\n", kProgram, error.code.c_str(), error.detail.c_str());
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

bool stage_file(const std::filesystem::path& target, const std::string& bytes, Staged* out,
                std::string* failure) {
  out->target = target;
  out->temp = target.string() + ".texel-tmp." + unique_suffix();
  std::FILE* handle = std::fopen(out->temp.string().c_str(), "wb");
  if (handle == nullptr) {
    *failure = out->temp.string() + ": 无法创建";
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

void discard_staged(const Staged& staged) {
  std::error_code ignored;
  std::filesystem::remove(staged.temp, ignored);
}

// 提交一组 staged 文件：先把已有目标挪到备份，再逐个换上；中途失败全部回滚。
bool commit_staged(std::vector<Staged>& staged, std::string* failure) {
  std::error_code code;
  for (Staged& item : staged) {
    if (std::filesystem::exists(item.target, code) && !code) {
      item.backup = item.target.string() + ".texel-bak." + unique_suffix();
      std::filesystem::rename(item.target, item.backup, code);
      if (code) {
        *failure = item.target.string() + ": 无法备份旧目标";
        return false;
      }
      item.had_target = true;
    }
  }
  for (Staged& item : staged) {
    std::filesystem::rename(item.temp, item.target, code);
    if (code) {
      *failure = item.target.string() + ": 无法替换目标";
      // 回滚：已经换上的删掉，备份全部恢复。
      for (Staged& other : staged) {
        if (other.committed) {
          std::filesystem::remove(other.target, code);
        }
        if (other.had_target) {
          std::error_code restore;
          std::filesystem::rename(other.backup, other.target, restore);
        }
        discard_staged(other);
      }
      return false;
    }
    item.committed = true;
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

bool write_file_atomically(const std::filesystem::path& path, const std::string& bytes,
                           std::string* failure) {
  std::vector<Staged> staged(1);
  if (!stage_file(path, bytes, &staged[0], failure)) {
    return false;
  }
  return commit_staged(staged, failure);
}

// 清单的两条出口：写文件，或 '-' 打到 stdout（Main.java:1186-1192 的同一分支）。
// 空 deps 表示调用方没要清单，直接成功。
int publish_manifest(const std::string& deps, const std::string& manifest, std::string* failure) {
  if (deps.empty()) {
    return 0;
  }
  if (deps == "-") {
    std::fwrite(manifest.data(), 1, manifest.size(), stdout);
    std::fflush(stdout);
    return 0;
  }
  if (!write_file_atomically(deps, manifest, failure)) {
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

int main(int argc, char** argv) {
#ifdef _WIN32
  // stdout/stderr 必须是**二进制**模式：Windows 文本模式会把 '\n' 翻成 CRLF，而 Java CLI
  // 与 texel_capabilities_json() 都只写 '\n'。翻了之后 `--deps -` 与 capabilities 的字节
  // 就不一致，与 Java CLI 的逐字节差分也会在 Windows 上假红。
  _setmode(_fileno(stdout), _O_BINARY);
  _setmode(_fileno(stderr), _O_BINARY);
#endif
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
    std::fwrite(text.data(), 1, text.size(), stdout);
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
        options.deps = value;
      } else if (argument == "-o" || argument == "--out") {
        if (!options.out.empty()) {
          return usage("只能给出一个输出参数（-o / --out）");
        }
        options.out = value;
      }
      if (argument == "--bind") {
        const std::size_t equals = value.find('=');
        if (equals == std::string::npos) {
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
  try {
    const texel::FileResolver resolver = texel::FileResolver::rooted_at(options.asset_root);
    compiled = texel::session_compile(options.entry, resolver, binds);
  } catch (const texel::PxlException& error) {
    return format_failure(error.error);
  } catch (const texel::IoException& error) {
    return io_failure("CLI001", error.detail);
  }
  // check 也要走完整编码（Main.java:1173）：只渲染不编码时，编码器的失败对 check 不可见。
  // 清单在编码**之后**才发布：先写清单再编码，编码阶段失败会留下「命令失败、清单却是新的」。
  std::string failure;
  const std::string png = texel::encode_png(compiled.raster.width, compiled.raster.height,
                                            compiled.raster.rgba.data());
  const std::string manifest =
      options.deps.empty() ? std::string() : texel::format_manifest(compiled.dependencies);

  if (options.mode == "check") {
    // check 不产出 PNG，清单就是它唯一的产物（集成层靠 check --deps 收集依赖）。
    return publish_manifest(options.deps, manifest, &failure);
  }
  // PNG 与清单**一组提交**：先各自 stage，再一起 commit。分开做的话，清单写失败会在
  // 磁盘上留下「新 PNG + 旧清单」，而调用方只看到一个退出码 4。
  std::vector<Staged> staged;
  staged.resize(options.deps.empty() ? 1 : 2);
  if (!stage_file(options.out, png, &staged[0], &failure)) {
    return io_failure("CLI003", failure);
  }
  if (!options.deps.empty() && !stage_file(options.deps, manifest, &staged[1], &failure)) {
    discard_staged(staged[0]);
    return io_failure("CLI003", failure);
  }
  if (!commit_staged(staged, &failure)) {
    return io_failure("CLI003", failure);
  }
  return 0;
}