#include "core/session.h"

#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "core/bind.h"
#include "core/codes.h"
#include "core/doc.h"
#include "core/error.h"
#include "core/graph.h"
#include "core/json.h"
#include "core/logical_path.h"
#include "core/num.h"
#include "core/sha256.h"
#include "core/validator.h"
#include "png/reader.h"
#include "raster/raster.h"

namespace texel {
namespace {

// 规范 §10.2 的会话上界。单文档的 64 MiB 边界复用 doc.h 的 kMaxDocBytes。
constexpr int kMaxDepth = 64;
constexpr std::int64_t kMaxNodes = 4096;
constexpr std::int64_t kMaxFiles = 8192;
constexpr std::int64_t kMaxPngPixels = 1LL << 24;
constexpr std::int64_t kMaxSessionRasterWork = 1LL << 24;

bool ends_with(const std::string& text, const std::string& suffix) {
  return text.size() >= suffix.size()
      && text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

[[noreturn]] void fail_chained(const char* code, std::string detail) {
  throw ChainedError{PxlError{code, std::move(detail)}, std::string()};
}

// 首见即定型：内层已经补过链就原样返回，外层不再改写（否则链会被从中间截断）。
ChainedError with_chain(ChainedError failure, std::string chain) {
  if (failure.chain.empty()) failure.chain = std::move(chain);
  return failure;
}

// ---------------------------------------------------------------- 文档入口判定

// 会话要加载**任意**逻辑路径的文档，而 parse_document 只认入口（document_path 恒为空串），
// 所以这三条判定在这里各有一份。文案与 parser.cpp 逐字相同：同一份文档无论是入口还是被
// 引用，都由同一句话解释。
// 编译入口的 format 判定：缺失与取值错共用一句话，对标 PxlCompiler.java:455-458。
// parse 入口（parser.cpp，对标 PxlParser.java:72）用的是另一句——Java 确实有两句，
// 两个入口各一条，这里不能“统一”掉，否则 CLI 的可见文本就和参考实现分叉。
void require_format(const JsonValue& root) {
  const JsonValue* format = root.member("format");
  if (format == nullptr || !format->is_string() || format->text != "PXL") {
    fail_chained(codes::k001, "format 必须是字符串 PXL");
  }
}

std::int64_t version_of(const JsonValue& root) {
  const JsonValue* version = root.member("version");
  if (version == nullptr) fail_chained(codes::k001, "缺少必需字段 \"version\"");
  if (!version->is_number()) fail_chained(codes::k001, "\"version\" 必须是数字");
  const NumInfo info = analyze_number(version->text);
  if (!info.integral || !info.in_range) {
    fail_chained(codes::k001, "version 必须是可表示的整数: " + version->text);
  }
  return info.value;
}

// ---------------------------------------------------------------- 参数身份与转发

// params 声明：名字 → 类型。阶段 P 已经通过，形状必然合法。
std::map<std::string, std::string> declared_types(const JsonValue& root) {
  std::map<std::string, std::string> out;
  const JsonValue* params = root.member("params");
  if (params == nullptr || !params->is_object()) return out;
  for (const auto& entry : params->members) {
    const JsonValue* type = entry.second.member("type");
    if (type != nullptr && type->is_string()) out.emplace(entry.first, type->text);
  }
  return out;
}

// 身份文本取的是 JsonValue::text，而解析树里的布尔只填了 truth（json.cpp），所以这里补上
// 规范字面量——否则 true 与 false 的身份会一起退化成空串，两个不同的渲染节点被并成一个。
JsonValue identity_value(JsonValue value) {
  if (value.is_boolean() && value.text.empty()) value.text = value.truth ? "true" : "false";
  return value;
}

// 规范 bindings（§6.4）：名字序由 std::map 保证 ASCII 升序，与参考实现显式排序同序。
std::map<std::string, JsonValue> canonical_of(const JsonValue& root,
                                             const std::map<std::string, JsonValue>& given) {
  std::map<std::string, JsonValue> out;
  const JsonValue* params = root.member("params");
  if (params == nullptr || !params->is_object()) return out;
  for (const auto& entry : params->members) {
    const auto bound = given.find(entry.first);
    if (bound != given.end()) {
      out.emplace(entry.first, identity_value(bound->second));
      continue;
    }
    const JsonValue* fallback = entry.second.member("default");
    if (fallback != nullptr) out.emplace(entry.first, identity_value(*fallback));
  }
  return out;
}

// 入口的文本绑定按声明类型还原成强类型字面量。bind_document 已经判过形式合法性，
// 这里只负责还原类型：身份文本因此与参考实现的 canonical 值逐字相同。
JsonValue text_literal(const std::string& type, const std::string& text) {
  JsonValue value;
  if (type == "integer") {
    value.kind = JsonKind::kNumber;
    value.text = text;
    return value;
  }
  if (type == "boolean") {
    value.kind = JsonKind::kBoolean;
    value.truth = text == "true";
    value.text = text;
    return value;
  }
  value.kind = JsonKind::kString;
  value.text = text;
  return value;
}

std::map<std::string, JsonValue> canonical_of_text(
    const JsonValue& root, const std::map<std::string, std::string>& bindings) {
  std::map<std::string, JsonValue> out;
  const JsonValue* params = root.member("params");
  if (params == nullptr || !params->is_object()) return out;
  for (const auto& entry : params->members) {
    const JsonValue* type = entry.second.member("type");
    if (type == nullptr || !type->is_string()) continue;
    const auto given = bindings.find(entry.first);
    if (given != bindings.end()) {
      out.emplace(entry.first, text_literal(type->text, given->second));
      continue;
    }
    const JsonValue* fallback = entry.second.member("default");
    if (fallback != nullptr) out.emplace(entry.first, identity_value(*fallback));
  }
  return out;
}

// 父→子的来源类型转发表（§5.2）：asset 名 → 子参数名 → 父参数的声明类型。
// 必须从**替换前**的原始树读：替换之后参引已经变成常量值，来源类型就丢了。
// 转发表的消费点是 check_forwarded_origins（bind_document_typed 的强类型校验只能看值）。
std::map<std::string, std::map<std::string, std::string>> source_kind_table(const JsonValue& root) {
  std::map<std::string, std::map<std::string, std::string>> out;
  const JsonValue* assets = root.member("assets");
  if (assets == nullptr || !assets->is_object()) return out;
  const std::map<std::string, std::string> types = declared_types(root);
  for (const auto& asset : assets->members) {
    const JsonValue* params = asset.second.member("params");
    if (params == nullptr || !params->is_object()) continue;
    for (const auto& bound : params->members) {
      if (!bound.second.is_string()) continue;
      const std::string& text = bound.second.text;
      if (text.size() < 2 || text[0] != 0x24) continue;
      // 参引合法性已由阶段 P 判定；匹配不到声明时留给绑定阶段报 PXL012。
      const auto declared = types.find(text.substr(1));
      if (declared == types.end()) continue;
      out[asset.first][bound.first] = declared->second;
    }
  }
  return out;
}

// asset 声明里的 params 映射 → 子文档的强类型绑定（值已由上一级替换成常量 JSON 值）。
std::map<std::string, JsonValue> typed_bindings_of(const JsonValue* params) {
  std::map<std::string, JsonValue> out;
  if (params == nullptr || !params->is_object()) return out;
  for (const auto& entry : params->members) out.emplace(entry.first, entry.second);
  return out;
}

// ---------------------------------------------------------------- 依赖图

struct Node;

// 一个已解析的 asset 引用：pxl 子节点，或已解码的 PNG（同一个 PNG 被多个节点引用时共用一份）。
struct Ref {
  Node* node = nullptr;
  std::shared_ptr<const PngImage> image;
  int width = 0;
  int height = 0;
};

struct Node {
  Node(std::string path_in, Doc doc_in)
      : path(std::move(path_in)), doc(std::move(doc_in)) {}

  // 这棵子树完整遍历过的后代逻辑路径：缓存命中时用来判「祖先是否已在其中」。
  std::set<std::string> subtree;
  // 已合并子树聚合量的直接子节点，按渲染节点身份去重。
  std::set<const Node*> children;
  // 这棵子树的高度（自身算 1）。
  int height = 1;
  bool summary_complete = true;

  std::string path;
  Doc doc;
  std::map<std::string, Ref> refs;
  bool rendered = false;
  std::vector<std::uint8_t> rgba;
};

// Preserve JSON kind and spelling; TextRef shares the raw lexeme with the source.
using RawBindingsKey = std::vector<std::tuple<std::string, JsonKind, bool, TextRef>>;

struct DiagnosticSubtree {
  std::set<std::string> paths;
  int height;
};

struct DiagnosticDocument {
  ParamPhase origins;
  std::map<RawBindingsKey, DiagnosticSubtree> bindings;
};

struct ParsedDocument {
  std::shared_ptr<const JsonValue> tree;
  std::size_t bytes = 0;
  std::optional<ParamPhase> params;
  std::map<RawBindingsKey, std::string> binding_keys;
  RowCache row_cache;
};

class Session {
 public:
  // C ABI 传进来的是**强类型** JSON 值（字符串 "1" 与数字 1 不同），入口绑定必须走
  // bind_document_typed，不能先降成 CLI 文本再还原——那样两种写法就不可区分了。
  void use_typed_entry_bindings() { typed_entry_ = true; }

  explicit Session(const AssetResolver& resolver)
      : resolver_(resolver),
        node_budget_("唯一渲染节点数", kMaxNodes),
        file_budget_("唯一实际源文件数", kMaxFiles),
        byte_budget_("累计 PXL UTF-8 字节数", kMaxDocBytes),
        pixel_budget_("累计 PNG 解码像素数", kMaxPngPixels),
        raster_budget_("全局光栅工作", kMaxSessionRasterWork) {}

  // 相位 A：解析并校验一个节点（递归），**不写任何像素**，只统计尺寸与几何量。
  Node* load_graph(const std::string& logical_path, bool entry,
                   const std::map<std::string, std::string>& bindings,
                   const std::map<std::string, JsonValue>& typed_bindings,
                   const std::map<std::string, std::string>* source_kinds,
                   Node* parent = nullptr,
                   const std::string* missing_location = nullptr) {
    if (static_cast<int>(stack_.size()) >= kMaxDepth) {
      // 印**实际进到第几篇**（= 祖先数 + 1）：只写「超过 64」会让 66 层与 65 层报同一句话。
      const int entering = static_cast<int>(stack_.size()) + 1;
      ChainedError failure = ChainedError{
          PxlError{codes::k011, "PXL 引用深度 " + std::to_string(entering) + " 超过 "
                                  + std::to_string(kMaxDepth) + "（已进入 "
                                  + std::to_string(stack_.size()) + " 篇，拒绝再进入第 "
                                  + std::to_string(entering) + " 篇；更深的层未被读取）"},
          std::string()};
      // chain() 只走已入栈的祖先；被拒绝的这一层还没入栈，链里就缺掉它，读者看到
      // 「第 65 篇」却找不到那一篇是谁。与循环分支同一处理：补上末端。
      std::string depth_chain = chain(logical_path);
      // 待进入的路径**等于栈顶**时（最后一篇自引用撞上深度上限），chain() 的结果已经以
      // " -> X" 结尾，只按 ends_with 判断就不会再补——被拒的那一跳又丢了，链里剩一次 X
      // 而读者数不出 65 层。下面循环分支早就用 self_loop 处理了同一条，这里同样处理。
      const bool depth_self_loop = !stack_.empty() && stack_.back() == logical_path;
      if (depth_self_loop || !ends_with(depth_chain, " -> " + logical_path)) {
        depth_chain += " -> " + logical_path;
      }
      throw with_chain(std::move(failure), depth_chain);
    }
    // §10.4 第 3 条：深度在进入更深一层之前判，不随其余预算延后。
    if (std::find(stack_.begin(), stack_.end(), logical_path) != stack_.end()) {
      std::string cycle_chain = chain(logical_path);
      const bool self_loop = !stack_.empty() && stack_.back() == logical_path;
      // 直接自环（栈顶就是自己）时 chain_of 不会再补一次，闭环末端就丢了。
      if (self_loop || !ends_with(cycle_chain, " -> " + logical_path)) {
        cycle_chain += " -> " + logical_path;
      }
      throw ChainedError{PxlError{codes::k010, "循环引用: " + cycle_chain}, cycle_chain};
    }
    stack_.push_back(logical_path);
    Node* node = nullptr;
    try {
      node = load_node(logical_path, entry, bindings, typed_bindings, source_kinds, parent,
                       missing_location);
    } catch (ChainedError& failure) {
      ChainedError wrapped = with_chain(std::move(failure), chain(logical_path));
      stack_.pop_back();
      throw wrapped;
    } catch (const PxlException& failure) {
      // 被引用文档**原样传播上来的码**也要带「入口 -> … -> 失败文件」（§9.3）。
      ChainedError wrapped = ChainedError{failure.error, std::string()};
      wrapped = with_chain(std::move(wrapped), chain(logical_path));
      stack_.pop_back();
      throw wrapped;
    }
    stack_.pop_back();
    return node;
  }

  // 相位 B：依赖图固定之后才判，按 §11.2 R4 的表内顺序（阶乘方式固定，不依赖哈希序）。
  bool budgets_exceeded() const {
    return node_budget_.exceeded() || file_budget_.exceeded() || byte_budget_.exceeded()
        || pixel_budget_.exceeded() || raster_budget_.exceeded();
  }

  void check_budgets() {
    check(node_budget_);
    check(file_budget_);
    check(byte_budget_);
    check(pixel_budget_);
    check(raster_budget_);
  }

  // 一条 asset stamp 的目标矩形是否和画布有交集。完全没有交集的 stamp 一个像素都不写，
  // 也就不该为它渲染子节点或保留位图——256 条 2048×2048 的空 stamp 能凭空留下约 8 GiB。
  static bool stamp_visible(const Op& op, int art_width, int art_height, int width, int height) {
    const long x_begin = std::max(0L, static_cast<long>(op.x));
    const long y_begin = std::max(0L, static_cast<long>(op.y));
    const long x_end = std::min(static_cast<long>(width), static_cast<long>(op.x) + art_width);
    const long y_end = std::min(static_cast<long>(height), static_cast<long>(op.y) + art_height);
    return x_end > x_begin && y_end > y_begin;
  }

  std::set<std::string> visible_assets(const Node& node) const {
    std::set<std::string> out;
    for (const Layer& layer : node.doc.layers) {
      for (const Op& op : layer.ops) {
        if (op.asset.empty()) continue;
        const auto found = node.refs.find(op.asset);
        if (found == node.refs.end()) continue;
        const Ref& ref = found->second;
        if (stamp_visible(op, ref.width, ref.height, node.doc.width, node.doc.height)) {
          out.insert(op.asset);
        }
      }
    }
    return out;
  }

  // 相位 C：预算通过之后才走这里。子节点先画，父节点再画。
  const std::vector<std::uint8_t>& rasterize(Node* node) {
    if (node->rendered) return node->rgba;
    // 只被"完全裁剪"的 stamp 引用的子节点不必渲染：它的像素不会被读到，而渲染与保留
    // 位图都是真实内存。依赖解析、诊断与清单在相位 A 已经完成，这里只省像素工作。
    const std::set<std::string> visible = visible_assets(*node);
    for (const auto& entry : node->refs) {
      if (entry.second.node != nullptr && visible.count(entry.first) != 0) {
        rasterize(entry.second.node);
      }
    }
    attach_assets(node, visible);
    Raster raster = render(node->doc);
    node->rgba = std::move(raster.rgba);
    node->rendered = true;
    return node->rgba;
  }

  // 依赖清单（§9.4）：入口行恒在首行，其余按逻辑路径 ASCII 升序。
  std::vector<Dependency> manifest() const {
    std::vector<Dependency> out;
    const Dependency* entry = nullptr;
    std::vector<const Dependency*> rest;
    for (const auto& item : manifest_) {
      if (item.second.role == "entry") {
        entry = &item.second;
      } else {
        rest.push_back(&item.second);
      }
    }
    if (entry == nullptr) throw std::logic_error("清单缺少入口行");
    std::sort(rest.begin(), rest.end(), [](const Dependency* left, const Dependency* right) {
      return left->logical_path < right->logical_path;
    });
    out.push_back(*entry);
    for (const Dependency* row : rest) out.push_back(*row);
    return out;
  }

 private:
  static void check(const Budget& budget) {
    if (budget.exceeded()) throw ChainedError{PxlError{codes::k011, budget.describe()}, std::string()};
  }

  std::string chain(const std::string& failing) const { return chain_of(stack_, failing); }

  bool reusable(const std::set<std::string>& paths, int height) const {
    if (static_cast<int>(stack_.size()) + height - 1 > kMaxDepth) return false;
    for (std::size_t index = 0; index + 1 < stack_.size(); ++index) {
      if (paths.count(stack_[index]) != 0) return false;
    }
    return true;
  }

  static void merge_subtree(Node* parent, const std::set<std::string>& paths, int height,
                            bool complete = true) {
    if (parent == nullptr || !parent->summary_complete) return;
    if (complete) {
      parent->subtree.insert(paths.begin(), paths.end());
      parent->height = (std::max)(parent->height, height + 1);
    }
    if (!complete || parent->subtree.size() > kMaxFiles) {
      // A wide diagnostic walk still checks every dependency, but its
      // incomplete aggregate cannot be used on another reference chain.
      parent->summary_complete = false;
      parent->subtree.clear();
    }
  }

  Node* load_node(const std::string& logical_path, bool entry,
                  const std::map<std::string, std::string>& bindings,
                  const std::map<std::string, JsonValue>& typed_bindings,
                  const std::map<std::string, std::string>* source_kinds, Node* parent,
                  const std::string* missing_location = nullptr) {
    const bool typed = !entry || typed_entry_;
    RawBindingsKey raw_key;
    if (typed) {
      raw_key.reserve(typed_bindings.size());
      for (const auto& binding : typed_bindings) {
        const JsonValue& value = binding.second;
        raw_key.emplace_back(binding.first, value.kind, value.truth, value.text);
      }
      const auto diagnostic = diagnostics_.find(logical_path);
      if (diagnostic != diagnostics_.end()) {
        const auto hit = diagnostic->second.bindings.find(raw_key);
        if (hit != diagnostic->second.bindings.end() && reusable(hit->second.paths, hit->second.height)) {
          if (source_kinds != nullptr) {
            check_forwarded_origins(diagnostic->second.origins, typed_bindings, *source_kinds);
          }
          merge_subtree(parent, hit->second.paths, hit->second.height);
          return nullptr;
        }
      }
    }
    // 节点数和累计字节均在预算内才缓存新解析树，超限后仅用于当前节点的诊断。
    ParsedDocument temporary;
    const auto found = parsed_docs_.find(logical_path);
    ParsedDocument* parsed = found == parsed_docs_.end() ? &temporary : &found->second;
    if (parsed == &temporary) {
      std::string raw = read(logical_path, "pxl", entry ? "entry" : "dependency");
      // 声明 kind=pxl、实际字节却是 PNG：类型不符（PXL009）先于 PXL 文档大小边界，否则一个超大
      // 的 PNG 会被错误地当成超大 PXL。
      if (looks_like_png(raw)) {
        fail_chained(codes::k009, "声明为 pxl 的文档实际是 PNG: " + logical_path);
      }
      // 单文档的格式边界（§5.0.2）是 PXL002，不是会话累计的 PXL011；而且必须排在 JSON 解析之前。
      if (static_cast<std::int64_t>(raw.size()) > kMaxDocBytes) {
        fail_chained(codes::k002, "文档 UTF-8 字节数 " + std::to_string(raw.size()) + " 超过 "
                                   + max_doc_bytes_text());
      }
      // 字节预算只对**唯一**路径计一次（pxl_counted_ 保证），缓存命中时不再重复计入。
      if (!node_budget_.exceeded() && pxl_counted_.insert(logical_path).second) {
        byte_budget_.add(static_cast<std::int64_t>(raw.size()), logical_path, stack_);
      }
      temporary.bytes = raw.size();
      temporary.tree = std::make_shared<const JsonValue>(parse_json(raw));
      if (!node_budget_.exceeded() && !byte_budget_.exceeded()) {
        parsed = &parsed_docs_.emplace(logical_path, std::move(temporary)).first->second;
      }
    }
    const JsonValue& root = *parsed->tree;
    if (!root.is_object()) fail_chained(codes::k001, "顶层必须是 JSON 对象");
    require_format(root);
    const std::int64_t version = version_of(root);
    if (version != 1) {
      if (version >= 0 && version <= 65535) {
        // Java 有两句 PXL007：parse 入口（PxlParser.java:49-50）说「本 compiler 的档位 …」，
        // 编译入口（PxlCompiler.java:483）说「不支持的文档版本 N: <logicalPath>」。这里是编译入口。
        fail_chained(codes::k007, "不支持的文档版本 " + std::to_string(version) + ": " + logical_path);
      }
      fail_chained(codes::k001, "version 超出通用域 0..65535: " + std::to_string(version));
    }
    if (!parsed->params) parsed->params.emplace(validate_param_phase(root));
    const ParamPhase& params = *parsed->params;
    std::string node_key;
    if (typed) {
      const auto raw_match = parsed->binding_keys.find(raw_key);
      if (raw_match != parsed->binding_keys.end()) {
        if (source_kinds != nullptr) {
          check_forwarded_origins(params, typed_bindings, *source_kinds);
        }
        node_key = raw_match->second;
      } else {
        check_entry_bindings_typed(params, typed_bindings, source_kinds, missing_location);
        node_key = logical_path + "|" + sha256_hex(
            canonical_bindings_key(canonical_of(root, typed_bindings)));
        if (parsed != &temporary) {
          parsed->binding_keys.emplace(raw_key, node_key);
        }
      }
    } else {
      check_entry_bindings_text(params, bindings);
      node_key = logical_path + "|" + sha256_hex(
          canonical_bindings_key(canonical_of_text(root, bindings)));
    }
    Node* cached = find_node(node_key);
    // 缓存子树可能把引用链推过深度上限时**不使用缓存**：聚合量表示不了「哪一次访问」。
    // A possible cycle or depth error must follow the original DFS order.
    if (cached != nullptr && reusable(cached->subtree, cached->height)) return cached;

    // 只有真正要新建节点时才构建并校验具体文档。
    Doc doc = typed
                  ? bind_document_typed(parsed->bytes, root, typed_bindings, logical_path, &params,
                                        parsed != &temporary ? &parsed->row_cache : nullptr,
                                        missing_location)
                  : bind_document(parsed->bytes, root, bindings, logical_path, &params);

    const auto forwarded = source_kind_table(root);
    // 不让诊断用的原始树随依赖递归留在栈上。
    // 唯一渲染节点数按规范身份(node_key = 逻辑路径 + 规范 bindings)计一次,与 nodes_ 的
    // 保留策略无关:超限后不再缓存节点,但同一个身份不能被重复计数(与 Java 的 nodes 表一致)。
    if (counted_nodes_.insert(node_key).second) {
      node_budget_.add(1, logical_path, stack_);
    }
    if (node_budget_.exceeded()) {
      // Keep only the declaration types needed to check forwarding on a cache hit.
      ParamPhase origins;
      const bool can_cache = typed && diagnostic_paths_ < kMaxFiles;
      if (can_cache && diagnostics_.count(logical_path) == 0) {
        for (const auto& [name, decl] : params.declarations) {
          ParamDecl type;
          type.type = decl.analyzed.type;
          origins.declarations.emplace(name, ParamPhase::Decl{std::move(type), nullptr});
        }
      }
      temporary = ParsedDocument{};
      Node transient_node(logical_path, std::move(doc));
      transient_node.subtree.insert(logical_path);
      resolve_assets(&transient_node, forwarded);
      merge_subtree(parent, transient_node.subtree, transient_node.height,
                    transient_node.summary_complete);
      // Bound retained summaries even when the over-budget graph is very wide.
      if (can_cache && transient_node.summary_complete
          && transient_node.subtree.size() <= kMaxFiles - diagnostic_paths_) {
        auto [it, inserted] = diagnostics_.try_emplace(logical_path);
        if (inserted) it->second.origins = std::move(origins);
        const auto [summary, added] = it->second.bindings.try_emplace(std::move(raw_key),
            DiagnosticSubtree{std::move(transient_node.subtree), transient_node.height});
        if (added) diagnostic_paths_ += summary->second.paths.size();
      }
      return nullptr;
    }
    temporary = ParsedDocument{};

    std::unique_ptr<Node> created(new Node(logical_path, std::move(doc)));
    Node* node = created.get();
    owned_nodes_.push_back(std::move(created));
    // 冷路径必须用**新**节点替换同一身份的旧聚合：subtree / height是"这一次遍历"
    // 看到的聚合量，沿用旧值就会让 -warm 用例漏掉环与深度超限。旧节点留在 owned_nodes_
    // 里，因此先前的 AssetRef 裸指针仍然有效。
    nodes_[node_key] = node;
    node->subtree.insert(logical_path);
    raster_budget_.add(internal_raster_work(node->doc), logical_path, stack_);
    // 走到这里说明确实要建节点；转发表只在这个分支里被 resolve_assets 消费。
    resolve_assets(node, forwarded);
    if (node_budget_.exceeded()) {
      // This node did not finish its render graph; do not reuse it.
      nodes_.erase(node_key);
      merge_subtree(parent, node->subtree, node->height, node->summary_complete);
      return nullptr;
    }
    const int token = token_width(node->doc.encoding);
    for (Layer& layer : node->doc.layers) {
      auto& ops = layer.ops;
      const auto end = std::remove_if(ops.begin(), ops.end(), [&](const Op& op) {
        int w, h;
        if (op.kind == "rect" || op.kind == "erase") {
          w = op.w;
          h = op.h;
        } else if (op.kind == "pixel") {
          w = h = 1;
        } else if (op.kind == "mirror") {
          // Only clip the destination; out-of-bounds source pixels write transparency.
          w = op.from_w;
          h = op.from_h;
        } else if (!op.asset.empty()) {
          const auto& ref = node->refs.at(op.asset);
          // A skipped PNG has unknown dimensions and will fail R4.
          if (ref.width == 0 || ref.height == 0) return false;
          w = ref.width;
          h = ref.height;
        } else if (op.kind == "grid" || (op.kind == "stamp" && op.sprite_data != nullptr)) {
          const auto& rows = op.kind == "grid" ? *op.rows : *op.sprite_data;
          w = static_cast<int>(rows.front().size() / token);
          h = static_cast<int>(rows.size());
        } else {
          return false;
        }
        return clip_area(node->doc.width, node->doc.height, op.x, op.y, w, h) == 0;
      });
      if (end != ops.end()) {
        ops.erase(end, ops.end());
        ops.shrink_to_fit();
      }
    }
    // resolve_assets 是 Doc::assets 的唯一消费者（session.cpp:651）：每个 stamp 都已经换成
    // node->refs 里的 Ref，渲染只看 refs/layers/ops/sprites/palette。留着这张表会让每个节点
    // 各存一份声明（含已规范化的路径与 params），4096 个绑定不同的节点就是 4096 份。
    // 只在成功之后清：抛出的路径上 Assets 还可能会被外层重读，提前清会让诊断失去上下文。
    node->doc.assets.clear();
    // 未被任何 stamp 引用的 sprite 对输出没有影响（规范如此，raster_probe 也有同名断言），
    // 但每个节点都会在 Doc::sprites 里留下一份完整正文。4096 个不同绑定的节点指向同一份
    // 含 60 MiB 未使用 sprite 的子文档时，这一项就是数百 GiB 里的另一半。
    drop_unused_sprites(node->doc);
    // 替换后的 JSON 树只有 Asset::params 一个消费者，而它在上一步就用完了（缓存命中时不会再解析资产）。释放它是安全的，也很值得：4096 个不同绑定的节点
    // 各留一份树时，仅未使用的大 sprite 正文就是数百 GiB（审查者的推算）。渲染只用
    // layers / ops / sprites / palette，不需要这棵树。
    node->doc.tree.reset();
    return node;
  }

  Node* find_node(const std::string& key) {
    const auto found = nodes_.find(key);
    return found == nodes_.end() ? nullptr : found->second;
  }

  // 解析本文档实际选中的 asset（§9.1），只记尺寸与几何量。
  void resolve_assets(Node* node,
                      const std::map<std::string, std::map<std::string, std::string>>& forwarded) {
    Doc& doc = node->doc;
    // §9.3：按 asset 名的 ASCII 升序访问，而不是 op 在文档里的先后——否则「第一个失败」
    // 取决于作者把哪条 op 写在前，两套实现的错误码就会分叉。
    std::vector<Op*> ordered;
    for (Layer& layer : doc.layers) {
      for (Op& op : layer.ops) {
        if (!op.asset.empty()) ordered.push_back(&op);
      }
    }
    std::stable_sort(ordered.begin(), ordered.end(), [](const Op* left, const Op* right) {
      return left->asset < right->asset;
    });
    for (Op* op : ordered) {
      if (node->refs.find(op->asset) == node->refs.end()) {
        const auto decl = doc.assets.find(op->asset);
        if (decl == doc.assets.end()) {
          fail_chained(codes::k005, "stamp 引用了未声明的 asset: " + op->asset);
        }
        // R1 已经把声明路径规范化成「相对 asset root 的唯一名称」，这里不能再 resolve 一次。
        const std::string& child_path = decl->second.path;
        Ref ref;
        if (decl->second.kind == "png") {
          const auto cached = png_cache_.find(child_path);
          if (cached != png_cache_.end()) {
            ref = cached->second;
          } else {
            ref = load_png(child_path);
            if (!node_budget_.exceeded()) png_cache_.emplace(child_path, ref);
          }
        } else {
          const std::map<std::string, JsonValue> typed = typed_bindings_of(decl->second.params);
          const auto kinds = forwarded.find(op->asset);
          const std::string location = "assets." + op->asset + ".params.";
          Node* child = load_graph(child_path, false, std::map<std::string, std::string>(), typed,
                                   kinds == forwarded.end() ? nullptr : &kinds->second, node,
                                   &location);
          if (child != nullptr) absorb(node, child);
          if (!node_budget_.exceeded()) {
            ref.node = child;
            ref.width = child->doc.width;
            ref.height = child->doc.height;
          }
        }
        node->refs.emplace(op->asset, ref);
      }
      if (node_budget_.exceeded()) continue;
      const Ref& ref = node->refs.at(op->asset);
      // §10.3：父文档里的每个 asset stamp 按**实际裁剪后**的写入面积计一次；同一依赖被多次
      // stamp 时每次都计（缓存命中不减免语义预算）。
      raster_budget_.add(clip_area(doc.width, doc.height, op->x, op->y, ref.width, ref.height),
                         node->path, stack_);
    }
  }

  // 把子树的聚合量并进父节点：缓存准入时用它们判定是否需要冷遍历。
  // 同一个已完成子节点只并一次：它的子树聚合是**不变的**，重复并入不会改变结果，只会
  // 让一千次引用重复做同一份合并。按子节点身份去重，而不是按逻辑路径——同一路径可以是
  // 不同绑定下的不同节点，那些必须各自合并。
  static void absorb(Node* node, Node* child) {
    if (!node->children.insert(child).second) return;
    merge_subtree(node, child->subtree, child->height);
  }

  // 读入并解码一个 PNG 叶节点。两个码的边界（§11.1，两个实现必须同码）：没有签名（含短于
  // 8 字节）是 PXL009；有签名但结构非法是 PXL006。
  Ref load_png(const std::string& child_path) {
    const auto asset_chain = [&] { return chain(stack_.back()) + " -> " + child_path; };
    try {
      // 阶段 B 已超预算时只看签名，这份 PNG 不会进清单（紧接着就抛 PXL011），
      // 仍读到文件末尾以捕获宿主 I/O 错误，但只保留签名所需的字节。
      const bool over_budget = budgets_exceeded();
      const std::string png = read(child_path, "png", "dependency", over_budget);
      if (!has_png_signature(png)) {
        fail_chained(codes::k009, "asset 声明为 png，但实际字节不是 PNG: " + child_path);
      }
      // 预算已经超了就不再解析**任何**后续 PNG 的结构：否则一个坏 IHDR 的 CRC 会抢在
      // 阶段 B 的 PXL011 之前报出 PXL006，而超预算是更早发生的既成事实。签名检查仍在前，
      // 因为「声明 png 实际不是 PNG」是 §11.1 R2 的类型问题，先于 R4 的预算。
      if (budgets_exceeded()) {
        return Ref();
      }
      const PngHeader header = read_png_header(png);
      pixel_budget_.add(static_cast<std::int64_t>(header.width) * header.height, child_path,
                        stack_);
      if (pixel_budget_.exceeded()) {
        // 本次计入后超预算：不解码，阶段 B 会报 PXL011。
        Ref ref;
        ref.width = header.width;
        ref.height = header.height;
        return ref;
      }
      PngImage image = decode_png(png);
      Ref ref;
      ref.width = image.width;
      ref.height = image.height;
      ref.image = std::make_shared<const PngImage>(std::move(image));
      return ref;
    } catch (ChainedError& failure) {
      throw with_chain(std::move(failure), asset_chain());
    } catch (const PxlException& failure) {
      // 解码器（png/reader.cpp）直接抛 PxlException（PXL006）。它不在引用栈上，链的最后一跳
      // 必须在这里补上，否则失败文件会被记成入口（§9.3：链指向**实际失败的文件**）。
      throw with_chain(ChainedError{failure.error, std::string()}, asset_chain());
    }
  }

  std::string read(const std::string& logical_path, const std::string& kind,
                   const std::string& role, bool diagnostic_png = false) {
    ResolveResult result = diagnostic_png ? resolver_.resolve_png_for_diagnostics(logical_path)
                                          : resolver_.resolve(logical_path, kind);
    if (result.status == ResolveStatus::kOk) {
      // 声明的 kind 与实际字节不符（声明 pxl、实际是 PNG）：§11.1 的 PXL009 先于大小边界。
      if (result.too_large) {
        fail_chained(codes::k009, "声明类型与实际资源不符: " + logical_path);
      }
      // resolver 因超过字节上限而**没有**读出字节：§5.0.2 的单文档边界先于 JSON 解析。
      // 判据只能是 over_limit，不能拿「bytes 为空」去猜——真正 0 字节的文档是 PXL001。
      if (result.over_limit) {
        fail_chained(codes::k002, "文档超过 " + max_doc_bytes_text() + " 字节上限: " + logical_path);
      }
      // §10.2 的口径是**唯一实际源文件数**，不是读取次数。
      if (!node_budget_.exceeded() && files_.insert(logical_path).second) {
        file_budget_.add(1, logical_path, stack_);
      }
      // 预算已超时这一次必然不会被写入清单（紧接着就抛 PXL011），摘要就是白算：
      // 一个数十 MiB 的 PNG 只为了一个立刻被丢弃的 SHA-256 也要整份散列一遍。
      if (!diagnostic_png && !node_budget_.exceeded()) record_file(role, kind, logical_path, result.bytes);
      return std::move(result.bytes);
    }
    if (result.status == ResolveStatus::kMissing) {
      fail_chained(codes::k009, "依赖不存在: " + logical_path);
    }
    // kCaseMismatch 与 kEscape 同码不同因：外部目录的存在性不得经由错误码泄露。
    // 但**文案必须指向真实原因**——越界路径说成"大小写不符"会让使用者去查一个不存在的
    // 拼写问题。两者同为 PXL008，外部可见的只有说明。
    if (result.status == ResolveStatus::kEscape) {
      fail_chained(codes::k008, "依赖路径越出资产根目录: " + logical_path);
    }
    fail_chained(codes::k008, "依赖路径不符合逻辑路径的实际拼写: " + logical_path);
  }

  void record_file(const std::string& role, const std::string& kind,
                   const std::string& logical_path, const std::string& raw) {
    if (manifest_.find(logical_path) != manifest_.end()) return;
    manifest_.emplace(logical_path,
                      Dependency{role, kind, logical_path, sha256_hex(raw)});
  }

  // 未被任何 stamp 引用的 sprite 对输出没影响（规范如此，raster_probe 亦有同名断言），
  // 但正文可能很大。映射共享只读：只有本站点确实要裁时才另建一份，绝不改别人还在读的。
  // 「被引用」按共享行数据的指针身份判定，而不是按名字内容：validator 把
  // doc.sprite_rows 里的同一份 shared_ptr 挂到 op.sprite_data（validator.cpp:1112），
  // Doc::sprites 又共享同一份映射（validator.cpp:1265）。sprite 名没有长度上限，
  // 32768 条 stamp 各自复制/比较 1 MiB 的名字曾在清理这一步耗掉约 1.66 s。
  static void drop_unused_sprites(Doc& doc) {
    if (doc.sprites == nullptr) return;
    std::set<const Rows*> used_rows;
    std::set<std::string> fallback_names;
    for (const Layer& layer : doc.layers) {
      for (const Op& op : layer.ops) {
        if (op.kind != "stamp" || op.sprite.empty()) continue;
        if (op.sprite_data != nullptr) {
          used_rows.insert(op.sprite_data.get());
        } else {
          // 校验通过后不应出现；保守起见仍按名字算作已引用。
          fallback_names.insert(op.sprite);
        }
      }
    }
    const auto is_used = [&](const auto& entry) {
      return used_rows.count(entry.second.get()) != 0
          || (!fallback_names.empty() && fallback_names.count(entry.first) != 0);
    };
    bool needs = false;
    for (const auto& entry : *doc.sprites) {
      if (!is_used(entry)) { needs = true; break; }
    }
    if (!needs) return;
      // 只**挑选**要留下的条目：值是指向行数组的共享指针，正文不会被复制一份。
    auto pruned = std::make_shared<
        std::map<std::string, std::shared_ptr<const std::vector<std::string>>>>();
    for (const auto& entry : *doc.sprites) {
      if (is_used(entry)) pruned->emplace(entry.first, entry.second);
    }
    doc.sprites = pruned;
  }

  void attach_assets(Node* node, const std::set<std::string>& visible) {
    for (Layer& layer : node->doc.layers) {
      for (Op& op : layer.ops) {
        if (op.asset.empty()) continue;
        // 完全裁剪的 stamp 不需要位图：不复制、不挂接。部分可见的仍照常。
        if (visible.count(op.asset) == 0) continue;
        const auto found = node->refs.find(op.asset);
        if (found == node->refs.end()) throw std::logic_error("asset 未解析: " + op.asset);
        const Ref& ref = found->second;
        const std::vector<std::uint8_t>* pixels = nullptr;
        if (ref.node != nullptr) {
          if (!ref.node->rendered) {
            throw std::logic_error("asset 未渲染就进入光栅化: " + op.asset);
          }
          pixels = &ref.node->rgba;
        } else if (ref.image != nullptr) {
          pixels = &ref.image->rgba;
        } else {
          // 只有一种可能：像素预算已超、loadPng 跳过了解码。相位 B 必先失败。
          throw std::logic_error("asset 未解码就进入光栅化: " + op.asset);
        }
        // 同一张位图只拷一次、之后共享：每条 stamp 各拷一份会在 4096 次 stamp 时放大成
        // 数 GiB，而那块内存不受文档缓冲预算约束。
        std::shared_ptr<const std::vector<std::uint8_t>>& slot = pixel_cache_[pixels];
        if (slot == nullptr) {
          slot = std::make_shared<const std::vector<std::uint8_t>>(*pixels);
        }
        op.asset_rgba = slot;
        op.asset_width = ref.width;
        op.asset_height = ref.height;
      }
    }
  }


  const AssetResolver& resolver_;
  std::vector<std::string> stack_;
  // 渲染节点身份 → 节点。既是去重表，也是「内部 op 工作只计一次」的依据（§10.3）。
  // 所有创建过的节点都留在这里：AssetRef 持裸 Node*，冷路径重算时要用**新**节点替换
  // nodes_ 里的旧聚合，但旧节点不能死——否则前面解析出的引用就悬垂了。
  // 源位图指针 → 共享副本。一次编译里每个被引用的位图只复制一次。
  // Cache original JSON and static parameter analysis per logical path.
  std::map<std::string, ParsedDocument> parsed_docs_;
  std::map<std::string, DiagnosticDocument> diagnostics_;
  std::size_t diagnostic_paths_ = 0;
  std::map<const void*, std::shared_ptr<const std::vector<std::uint8_t>>> pixel_cache_;
  std::vector<std::unique_ptr<Node>> owned_nodes_;
  std::map<std::string, Node*> nodes_;
  std::map<std::string, Dependency> manifest_;
  std::set<std::string> files_;
  std::set<std::string> pxl_counted_;
  std::set<std::string> counted_nodes_;
  std::map<std::string, Ref> png_cache_;
  Budget node_budget_;
  Budget file_budget_;
  Budget byte_budget_;
  Budget pixel_budget_;
  Budget raster_budget_;
  bool typed_entry_ = false;
};

std::string normalize_entry(const std::string& entry) {
  try {
    return logical_path_normalize(entry);
  } catch (const PxlException& failure) {
    PxlError error = failure.error;
    error.detail += "（引用链: " + entry + "）";
    throw PxlException{std::move(error)};
  }
}

}  // namespace

Compiled session_compile_typed(const std::string& entry_logical_path,
                               const AssetResolver& resolver,
                               const std::map<std::string, JsonValue>& bindings) {
  Session session(resolver);
  session.use_typed_entry_bindings();
  Node* root = nullptr;
  std::vector<Dependency> rows;
  try {
    root = session.load_graph(normalize_entry(entry_logical_path), true, std::map<std::string, std::string>(),
                              bindings, nullptr);
    session.check_budgets();
    session.rasterize(root);
    rows = session.manifest();
  } catch (const ChainedError& failure) {
    PxlError error = failure.error;
    if (!failure.chain.empty()) {
      error.detail += "（引用链: " + failure.chain + "）";
    }
    throw PxlException{error};
  }
  Compiled out;
  out.width = root->doc.width;
  out.height = root->doc.height;
  out.raster.width = root->doc.width;
  out.raster.height = root->doc.height;
  out.raster.rgba = std::move(root->rgba);
  out.dependencies = std::move(rows);
  return out;
}

Compiled session_compile(const std::string& entry_logical_path, const AssetResolver& resolver,
                         const std::map<std::string, std::string>& bindings) {
  Session session(resolver);
  Node* root = nullptr;
  std::vector<Dependency> rows;
  try {
    // 相位 A：只解析与记账，一个像素都不写。
    root = session.load_graph(normalize_entry(entry_logical_path), true, bindings,
                              std::map<std::string, JsonValue>(), nullptr);
    // 相位 B：R4。依赖图已固定，「依赖缺失」该报的早就报了（§11.2 的 R2 先于 R4）。
    session.check_budgets();
    // 相位 C：预算通过，才允许写像素。
    session.rasterize(root);
    rows = session.manifest();
  } catch (const ChainedError& failure) {
    // 公开边界：链折进 detail，诊断行因此仍是「<CODE>: <说明>（引用链: …）」。
    PxlError error = failure.error;
    if (!failure.chain.empty()) error.detail += "（引用链: " + failure.chain + "）";
    throw PxlException{error};
  }
  Compiled out;
  out.width = root->doc.width;
  out.height = root->doc.height;
  out.raster.width = root->doc.width;
  out.raster.height = root->doc.height;
  out.raster.rgba = std::move(root->rgba);
  out.dependencies = std::move(rows);
  return out;
}

}  // namespace texel
