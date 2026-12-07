#pragma once

#include <string>
#include <utility>
#include <vector>

namespace texel {

enum class JsonKind { kObject, kArray, kString, kNumber, kBoolean, kNull };

struct JsonValue {
  JsonKind kind = JsonKind::kNull;
  std::string text;
  bool truth = false;
  std::vector<JsonValue> items;
  std::vector<std::pair<std::string, JsonValue>> members;

  bool is_object() const { return kind == JsonKind::kObject; }
  bool is_array() const { return kind == JsonKind::kArray; }
  bool is_string() const { return kind == JsonKind::kString; }
  bool is_number() const { return kind == JsonKind::kNumber; }
  bool is_boolean() const { return kind == JsonKind::kBoolean; }

  // 重复成员名在解析阶段已被拒绝，所以查找是单值的。
  const JsonValue* member(const std::string& name) const;
};

// 原始字节 → JSON 值：允许并忽略开头的 BOM，非法 UTF-8 与非法 JSON 一律 PXL001。
JsonValue parse_json(const std::string& bytes);

}  // namespace texel