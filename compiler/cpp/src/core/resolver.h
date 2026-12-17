#pragma once

#include <filesystem>
#include <map>
#include <utility>
#include <vector>
#include <string>

namespace texel {

// 规范 Extension §8：resolver 结果必须把「缺失」与「拼写不符」「越界」分开，
// 否则外部目录的存在性会经由错误码泄露。
enum class ResolveStatus { kOk, kMissing, kCaseMismatch, kEscape };

struct ResolveResult {
  ResolveStatus status = ResolveStatus::kMissing;
  std::string bytes;
  // 超过 PXL 文档字节上限的**非 png** 资源：让调用方在读盘前就按 PXL002/PXL009 分类。
  bool too_large = false;
  // 超过字节上限、因此**没有**把字节读出来。调用方必须据此判错，不能拿「bytes 为空」
  // 去猜超限——那会把真正 0 字节的文档误报成 PXL002（Java 对空文档报 PXL001）。
  bool over_limit = false;

  static ResolveResult of(ResolveStatus status);
  static ResolveResult ok(std::string bytes);
};

// 宿主 I/O 失败（权限、锁、设备错误）不是语言格式错误，必须能被 CLI 映射成 CLI001/CLI003。
struct IoException {
  std::string detail;
};

class AssetResolver {
 public:
  virtual ~AssetResolver() = default;
  virtual ResolveResult resolve(const std::string& logical_path,
                               const std::string& expected_kind) const = 0;
  // Preserve path and I/O diagnostics while retaining only the PNG signature prefix.
  virtual ResolveResult resolve_png_for_diagnostics(const std::string& logical_path) const;
};

class MemoryResolver : public AssetResolver {
 public:
  void add(const std::string& logical_path, std::string bytes);
  ResolveResult resolve(const std::string& logical_path,
                        const std::string& expected_kind) const override;

 private:
  std::map<std::string, std::string> assets_;
};

class FileResolver : public AssetResolver {
 public:
  // root 不存在或不是目录时抛 IoException。
  using ReadSources = std::vector<std::pair<std::string, std::filesystem::path>>;
  // Optional caller-owned log of logical names and handle-confirmed read paths.
  static FileResolver rooted_at(const std::string& root, ReadSources* sources = nullptr);

  ResolveResult resolve(const std::string& logical_path,
                        const std::string& expected_kind) const override;

  ResolveResult resolve_png_for_diagnostics(const std::string& logical_path) const override;

  const std::string& root() const { return root_; }

 private:
  ResolveResult resolve_file(const std::string& logical_path, const std::string& expected_kind,
                             bool prefix_only) const;

  FileResolver(std::string root, ReadSources* sources)
      : root_(std::move(root)), sources_(sources) {}
  std::string root_;
  ReadSources* sources_;
};

bool looks_like_png(const std::string& head_bytes);

// 段级包含判断，暴露出来是为了让「Windows 大小写不敏感 / POSIX 敏感」这条分歧
// 能在任意平台上被测到：真机 Windows 门禁之外，这是唯一能跑的双向断言。
bool path_within(const std::string& candidate, const std::string& root, bool case_insensitive);

}  // namespace texel