#include "core/manifest.h"

#include <algorithm>
#include <string_view>
#include <unordered_set>

#include "core/codes.h"
#include "core/error.h"

namespace texel {

std::string format_manifest(const std::vector<Dependency>& rows) {
  const auto entry = std::find_if(rows.begin(), rows.end(), [](const Dependency& row) {
    return row.role == "entry";
  });
  if (entry == rows.end()) {
    fail(codes::k001, "清单缺少入口行");
  }
  std::unordered_set<std::string_view> seen{entry->logical_path};
  std::vector<const Dependency*> rest;
  for (const Dependency& row : rows) {
    if (row.role != "entry" && seen.insert(row.logical_path).second) {
      rest.push_back(&row);
    }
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
