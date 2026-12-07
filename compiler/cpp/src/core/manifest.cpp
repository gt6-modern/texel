#include "core/manifest.h"

#include <algorithm>

#include "core/codes.h"
#include "core/error.h"

namespace texel {

std::string format_manifest(const std::vector<Dependency>& rows) {
  const Dependency* entry = nullptr;
  std::vector<const Dependency*> rest;
  std::vector<std::string> seen;
  for (const Dependency& row : rows) {
    if (std::find(seen.begin(), seen.end(), row.logical_path) != seen.end()) {
      continue;
    }
    seen.push_back(row.logical_path);
    if (row.role == "entry") {
      entry = &row;
    } else {
      rest.push_back(&row);
    }
  }
  if (entry == nullptr) {
    fail(codes::k001, "清单缺少入口行");
  }
  std::sort(rest.begin(), rest.end(), [](const Dependency* a, const Dependency* b) {
    return a->logical_path < b->logical_path;
  });
  std::string out;
  auto append = [&out](const Dependency& row) {
    out += row.role;
    out += '\t';
    out += row.kind;
    out += '\t';
    out += row.logical_path;
    out += '\t';
    out += row.sha256;
    out += '\n';
  };
  append(*entry);
  for (const Dependency* row : rest) {
    append(*row);
  }
  return out;
}

}  // namespace texel
