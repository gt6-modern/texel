#pragma once

#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace texel {

enum class JsonKind { kObject, kArray, kString, kNumber, kBoolean, kNull };

// 词法的**共享不可变块**：替换会把同一个规范字面量挂到成千上万个位置，值语义的
// std::string 每次都要深拷贝（1 MiB 默认值 x 4096 次引用 = 4 GiB 的副本）。Java 的
// Json.Value 用 final 字段共享同一实例；这里用引用计数块达到同样效果。
//
// 对读取点保持"像 std::string 一样能用"：隐式转换到 const std::string&，并把常见的
// 只读成员直接转发。写入总是建立新块——块本身从不被改写（不可变），共享才是安全的。
class TextRef {
 public:
  TextRef() = default;
  TextRef(const std::string& value) : store_(std::make_shared<const std::string>(value)) {}
  TextRef(std::string&& value) : store_(std::make_shared<const std::string>(std::move(value))) {}
  TextRef(const char* value) : store_(std::make_shared<const std::string>(value)) {}

  const std::string& get() const {
    static const std::string kEmpty;
    return store_ != nullptr ? *store_ : kEmpty;
  }
  operator const std::string&() const { return get(); }

  void share(const TextRef& other) { store_ = other.store_; }
  bool shared() const { return store_ != nullptr; }

  TextRef& operator=(const std::string& value) {
    store_ = std::make_shared<const std::string>(value);
    return *this;
  }
  TextRef& operator=(std::string&& value) {
    store_ = std::make_shared<const std::string>(std::move(value));
    return *this;
  }
  TextRef& operator=(const char* value) { return *this = std::string(value); }

  // 只读转发（与 std::string 同名同义）。
  std::size_t size() const { return get().size(); }
  bool empty() const { return get().empty(); }
  const char* c_str() const { return get().c_str(); }
  const char* data() const { return get().data(); }
  std::string substr(std::size_t pos = 0, std::size_t count = std::string::npos) const {
    return get().substr(pos, count);
  }
  std::size_t find(const std::string& needle, std::size_t pos = 0) const {
    return get().find(needle, pos);
  }
  char front() const { return get().front(); }
  char back() const { return get().back(); }
  char operator[](std::size_t index) const { return get()[index]; }
  int compare(const std::string& other) const { return get().compare(other); }
  int compare(const TextRef& other) const { return get().compare(other.get()); }
  bool operator==(const std::string& other) const { return get() == other; }
  bool operator!=(const std::string& other) const { return get() != other; }
  bool operator==(const char* other) const { return get() == other; }
  bool operator<(const TextRef& other) const { return store_ != other.store_ && get() < other.get(); }
  bool operator<(const std::string& other) const { return get() < other; }
  bool operator!=(const char* other) const { return get() != other; }

 private:
  std::shared_ptr<const std::string> store_;
};

inline std::string operator+(const std::string& left, const TextRef& right) {
  return left + right.get();
}
inline std::string operator+(const TextRef& left, const std::string& right) {
  return left.get() + right;
}
inline std::string operator+(const TextRef& left, const char* right) {
  return left.get() + right;
}
inline std::string operator+(const char* left, const TextRef& right) {
  return left + right.get();
}

struct JsonValue {
  JsonKind kind = JsonKind::kNull;
  TextRef text;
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