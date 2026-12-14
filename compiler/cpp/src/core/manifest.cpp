#include "core/manifest.h"

#include <algorithm>
#include <string_view>
#include <unordered_set>

#include "core/codes.h"
#include "core/error.h"

namespace texel {

std::string format_manifest(const std::vector<Dependency>& rows) {
  const Dependency* entry = nullptr;
  std::vector<const Dependency*> rest;
  std::unordered_set<std::string_view> seen;
  for (const Dependency& row : rows) {
    if (!seen.insert(row.logical_path).second) {
      continue;
    }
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
