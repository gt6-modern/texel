// C ABI v1 的实现：把 texel.h 的契约折到 session_compile 上。
//
// 边界纪律（见 texel.h）：不抛异常、不接管宿主内存、失败也返回句柄。
#include <cstddef>
#include <map>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include "cli/capabilities.h"
#include "core/error.h"
#include "core/json.h"
#include "core/manifest.h"
#include "core/resolver.h"
#include "core/session.h"
#include "texel.h"

namespace {

const char* const kVersion = TEXEL_VERSION_STRING;

}  // namespace

// texel.h 用不透明指针，这里把它落到一个拥有全部结果内存的结构上。
struct texel_result {
  int status = TEXEL_OK;
  std::string code;
  std::string message;
  // 不能分配时才用（bad_alloc / 未知异常）；字面量，赋值不需要堆。
  const char* static_message = nullptr;
  std::string dependencies_tsv;
  std::vector<unsigned char> rgba;
  int width = 0;
  int height = 0;
};

namespace {

// 宿主回调 → AssetResolver。回调给的字节只保证在本次调用期间有效，这里立刻拷进 string，
// 之后宿主要不要释放与库无关。
class CallbackResolver : public texel::AssetResolver {
 public:
  explicit CallbackResolver(const texel_resolver* resolver) : resolver_(resolver) {}

  texel::ResolveResult resolve(const std::string& logical_path,
                               const std::string& /*expected_kind*/) const override {
    if (resolver_ == nullptr || resolver_->read == nullptr) {
      return texel::ResolveResult::of(texel::ResolveStatus::kMissing);
    }
    const unsigned char* bytes = nullptr;
    std::size_t size = 0;
    const texel_asset_status status =
        resolver_->read(resolver_->user, logical_path.data(), logical_path.size(), &bytes, &size);
    switch (status) {
      case TEXEL_ASSET_OK:
        // 长度 0 是**合法内容**（空文档），不能因为指针为 NULL 就说成缺失：
        // 空 PXL 应当走到 JSON 解析并报 PXL001，而不是 PXL009。
        if (bytes == nullptr && size > 0) {
          return texel::ResolveResult::of(texel::ResolveStatus::kMissing);
        }
        return texel::ResolveResult::ok(
            bytes == nullptr ? std::string() : std::string(reinterpret_cast<const char*>(bytes), size));
      case TEXEL_ASSET_CASE_MISMATCH:
        return texel::ResolveResult::of(texel::ResolveStatus::kCaseMismatch);
      case TEXEL_ASSET_ESCAPE:
        return texel::ResolveResult::of(texel::ResolveStatus::kEscape);
      default:
        return texel::ResolveResult::of(texel::ResolveStatus::kMissing);
    }
  }

 private:
  const texel_resolver* resolver_;
};

struct UsageError {
  std::string detail;
};

// 入口绑定：JSON 对象 → CLI 同款的「名字 → 原始文本」。
//
// 数字必须用**原始词法**（JsonValue::text 就是词法），不能重新格式化：规范要求"01"、
// "1e41" 这类非规范拼写在绑定阶段原样判成 PXL012，重新格式化会把它们洗白。
std::map<std::string, std::string> bindings_of(const char* bindings_json) {
  std::map<std::string, std::string> out;
  if (bindings_json == nullptr || bindings_json[0] == 0) {
    return out;
  }
  texel::JsonValue root;
  try {
    root = texel::parse_json(std::string(bindings_json));
  } catch (const texel::PxlException& failure) {
    // bindings_json 是**调用参数**，不是 PXL 文档：它坏了属于用法错误（rc=2），
    // 不能把它报成文档的 PXL001（rc=3），否则宿主分不清「我传错了」和「资产坏了」。
    throw UsageError{"bindings 不是合法 JSON: " + failure.error.detail};
  }
  if (!root.is_object()) {
    throw UsageError{"bindings 必须是 JSON 对象"};
  }
  for (const auto& entry : root.members) {
    const texel::JsonValue& value = entry.second;
    if (value.is_string() || value.is_number()) {
      out[entry.first] = value.text;
    } else if (value.is_boolean()) {
      out[entry.first] = value.truth ? "true" : "false";
    } else {
      throw UsageError{"绑定的值只能是字符串、数字或布尔: " + entry.first};
    }
  }
  return out;
}

template <typename Body>
int guarded(texel_result** out_result, Body body) {
  if (out_result == nullptr) {
    return TEXEL_USAGE_ERROR;
  }
  texel_result* result = nullptr;
  try {
    result = new texel_result();
  } catch (const std::bad_alloc&) {
    return TEXEL_IO_ERROR;
  }
  int status = TEXEL_OK;
  try {
    body(*result);
  } catch (const UsageError& failure) {
    status = TEXEL_USAGE_ERROR;
    result->status = TEXEL_USAGE_ERROR;
    result->message = failure.detail;
  } catch (const texel::PxlException& failure) {
    status = TEXEL_FORMAT_ERROR;
    result->status = TEXEL_FORMAT_ERROR;
    result->code = failure.error.code;
    result->message = failure.error.detail;
  } catch (const texel::IoException& failure) {
    status = TEXEL_IO_ERROR;
    result->status = TEXEL_IO_ERROR;
    result->message = failure.detail;
  } catch (const std::bad_alloc&) {
    // 在 bad_alloc 处理器里给 std::string 赋值本身就要分配：一旦再抛，异常就会穿过
    // extern "C" 边界 —— 那是 terminate，正好违反"没有异常穿越边界"的 ABI 契约。
    // 所以这里只写一个字面量指针，访问器再把它交出去。
    status = TEXEL_IO_ERROR;
    result->status = TEXEL_IO_ERROR;
    result->static_message = "宿主内存不足";
  } catch (...) {
    status = TEXEL_IO_ERROR;
    result->status = TEXEL_IO_ERROR;
    result->static_message = "未预期的内部失败";
  }
  *out_result = result;
  return status;
}

template <typename Body>
int compile_like(const char* entry_path, const texel_resolver* resolver,
                 const char* bindings_json, texel_result** out_result, Body after) {
  return guarded(out_result, [&](texel_result& result) {
    // 参数错也必须交回句柄：texel.h 承诺「成功与失败都返回结果句柄」，宿主统一走
    // texel_result_free。中途直接 return 会让 *out_result 保持未初始化，宿主一 free 就崩。
    if (entry_path == nullptr || entry_path[0] == 0) {
      throw UsageError{"入口路径为空"};
    }
    const CallbackResolver assets(resolver);
    texel::Compiled compiled =
        texel::session_compile(entry_path, assets, bindings_of(bindings_json));
    result.width = compiled.width;
    result.height = compiled.height;
    result.dependencies_tsv = texel::format_manifest(compiled.dependencies);
    after(result, compiled);
  });
}

}  // namespace

extern "C" {

int texel_abi_version(void) { return TEXEL_ABI_VERSION; }

const char* texel_version(void) { return kVersion; }

const char* texel_capabilities_json(void) {
  // 函数内静态：C++11 起初始化有线程安全保证。原来用全局 std::string 懒填充，
  // 两个构建回调同时取能力档案就是数据竞争，而 texel.h 明说「没有全局可变状态」。
  static const std::string kCapabilities = texel::capabilities_json();
  return kCapabilities.c_str();
}

int texel_compile(const char* entry_path, const texel_resolver* resolver,
                  const char* bindings_json, texel_result** out_result) {
  return compile_like(entry_path, resolver, bindings_json, out_result,
                      [](texel_result& result, const texel::Compiled& compiled) {
                        result.rgba = compiled.raster.rgba;
                      });
}

// check 与 compile 走同一条会话（校验收支），只是不把像素交出去。
// 分开实现会让两条路径的诊断在某一版悄悄分叉，而构建脚本依赖它们一致。
int texel_check(const char* entry_path, const texel_resolver* resolver,
                const char* bindings_json, texel_result** out_result) {
  return compile_like(entry_path, resolver, bindings_json, out_result,
                      [](texel_result&, const texel::Compiled&) {});
}

const char* texel_result_error_code(const texel_result* result) {
  if (result == nullptr || result->code.empty()) {
    return nullptr;
  }
  return result->code.c_str();
}

const char* texel_result_error_message(const texel_result* result) {
  if (result == nullptr) {
    return nullptr;
  }
  if (!result->message.empty()) {
    return result->message.c_str();
  }
  return result->static_message;
}

const unsigned char* texel_result_pixels(const texel_result* result, int* width, int* height,
                                         size_t* rgba_size) {
  if (width != nullptr) {
    *width = result == nullptr ? 0 : result->width;
  }
  if (height != nullptr) {
    *height = result == nullptr ? 0 : result->height;
  }
  if (rgba_size != nullptr) {
    *rgba_size = result == nullptr ? 0 : result->rgba.size();
  }
  if (result == nullptr || result->rgba.empty()) {
    return nullptr;
  }
  return result->rgba.data();
}

const char* texel_result_dependencies_tsv(const texel_result* result) {
  // 失败句柄也返回空串而不是 NULL：头文件说过 compile/check 成功失败都交回句柄，宿主于是
  // 会无差别地读访问器。让它在失败时给 "" 比让每个宿主各写一次判空更不容易崩。
  if (result == nullptr) {
    return nullptr;
  }
  return result->dependencies_tsv.c_str();
}

void texel_result_free(texel_result* result) { delete result; }

}  // extern "C"