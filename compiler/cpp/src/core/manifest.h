#pragma once

#include <string>
#include <vector>

namespace texel {

// 规范 Extension §9：清单无表头，行是 role<TAB>kind<TAB>logicalPath<TAB>sha256。
// 入口行恒在首行，其余行按逻辑路径升序；同一逻辑路径只记一次（首次访问者定 role/kind）。
struct Dependency {
  std::string role;   // "entry" | "dependency"
  std::string kind;   // "pxl" | "png"
  std::string logical_path;
  std::string sha256;
};

// 按规范排序并序列化。恰好一行 role=="entry" 是调用方的前置条件。
std::string format_manifest(const std::vector<Dependency>& rows);

}  // namespace texel
