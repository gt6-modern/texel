// C ABI v1 的实现：把 texel.h 的契约折到 session_compile 上。
//
// 边界纪律（见 texel.h）：不抛异常、不接管宿主内存、失败也返回句柄。
#include <atomic>
#include <cstddef>
#include <map>
#include <cstring>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include "cli/capabilities.h"
#include "core/error.h"
#include "core/doc.h"
#include "core/json.h"
#include "core/manifest.h"
#include "core/resolver.h"
#include "core/session.h"
#include "core/text.h"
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
                               const std::string& expected_kind) const override {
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
        // 与 FileResolver 同口径（resolver.cpp:491-517）：超限字节在**复制之前**分类，
        // 否则一个 200 MiB 的资产会被整块拷进 string 才判错。kind 与真实字节不符仍优先，
        // 因为 Extension 11.1 判的是「声明 kind 与实际资源不符」，而 64 MiB 限的是文档。
        if (size > static_cast<std::size_t>(texel::kMaxDocBytes)) {
          const bool png = size >= 8 && bytes != nullptr
              && std::memcmp(bytes, "\x89PNG\r\n\x1a\n", 8) == 0;
          texel::ResolveResult large = texel::ResolveResult::of(texel::ResolveStatus::kOk);
          if ("pxl" == expected_kind && png) {
            large.too_large = true;
            large.over_limit = true;
            return large;
          }
          if ("png" == expected_kind && !png) {
            large.too_large = true;
            return large;
          }
          if (!png) {
            large.over_limit = true;
            return large;
          }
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

// 入口绑定：JSON 对象 → **强类型**值表。
//
// 直接保留 JsonValue，不降成 CLI 文本：字符串 "1" 与数字 1 是两种不同的绑定，
// 降成文本后二者不可区分。合法 JSON 数字的原始词法随 JsonValue::text 保留：
// {"n":1e1} 不符合整数词法，报 PXL012；{"n":01} 不是合法 JSON，返回用法错误 2。
std::map<std::string, texel::JsonValue> bindings_of(const char* bindings_json) {
  std::map<std::string, texel::JsonValue> out;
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
  // 成员值的类型不再在这里预先筛：数组/对象也是合法的 JSON 值，交给强类型绑定校验器
  // 判定，类型不符报 PXL012——那是格式层面的错误，比"调用用法错误"定位更准。
  // 只有非对象顶层值才是真正的用法错误（上面已判）。
  for (const auto& entry : root.members) {
    out[entry.first] = entry.second;
  }
  return out;
}

template <typename Body>
int guarded(texel_result** out_result, Body body) {
  if (out_result == nullptr) {
    return TEXEL_USAGE_ERROR;
  }
  // 先写空指针：句柄分配失败时没有句柄可交回，但头文件要求"成功与失败都交出句柄"，
  // 宿主按该合同统一 free，读到未初始化指针就是崩。失败时返回 NULL 并在合同里写明。
  *out_result = nullptr;
  texel_result* result = nullptr;
  try {
    result = new texel_result();
  } catch (const std::bad_alloc&) {
    return TEXEL_IO_ERROR;
  } catch (...) {
    return TEXEL_IO_ERROR;
  }
  int status = TEXEL_OK;
  try {
    body(*result);
  } catch (const UsageError& failure) {
    status = TEXEL_USAGE_ERROR;
    // 填诊断本身要分配：再抛就没人接得住，只能退化成不分配的字面量。
    try {
      result->status = TEXEL_USAGE_ERROR;
      result->message = texel::escape_line(failure.detail);
    } catch (...) {
      result->status = TEXEL_USAGE_ERROR;
      result->static_message = "用法错误（诊断文本分配失败）";
    }
  } catch (const texel::PxlException& failure) {
    status = TEXEL_FORMAT_ERROR;
    try {
      result->status = TEXEL_FORMAT_ERROR;
      result->code = failure.error.code;
      result->message = texel::escape_line(failure.error.detail);
    } catch (...) {
      result->status = TEXEL_FORMAT_ERROR;
      result->static_message = "PXL 语义错误（诊断文本分配失败）";
    }
  } catch (const texel::IoException& failure) {
    status = TEXEL_IO_ERROR;
    try {
      result->status = TEXEL_IO_ERROR;
      result->message = texel::escape_line(failure.detail);
    } catch (...) {
      result->status = TEXEL_IO_ERROR;
      result->static_message = "宿主 I/O 错误（诊断文本分配失败）";
    }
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
        texel::session_compile_typed(entry_path, assets, bindings_of(bindings_json));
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
  // 直接交回那份常量字节，不再为它分配内存：档案是编译期字符串，取值不会失败，
  // 于是既不需要缓存也不需要"分配失败就换一份备份串"的回退。备份串此前是按另一段
  // 代码手写的，两份形状一旦漂移，宿主就会按缺失字段走错分支——而那只在内存紧张时
  // 才被触发。现在 ABI 与 CLI 必然读到同一份字节（有测试逐字节比对两者）。
  return texel::capabilities_text();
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
  // 失败句柄一律读写零尺寸：与 texel_result_dependencies_tsv 的处理一致，宿主可以
  // 无差别地读访问器而不会拿到一对"有尺寸却没有像素"的数字。
  const bool usable = result != nullptr && result->status == TEXEL_OK;
  if (width != nullptr) {
    *width = usable ? result->width : 0;
  }
  if (height != nullptr) {
    *height = usable ? result->height : 0;
  }
  if (rgba_size != nullptr) {
    *rgba_size = usable ? result->rgba.size() : 0;
  }
  if (!usable || result->rgba.empty()) {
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
  // 失败句柄一律空串：清单可能已经填了一半（填清单之后复制像素仍可能 bad_alloc）。
  if (result->status != TEXEL_OK) {
    return "";
  }
  return result->dependencies_tsv.c_str();
}

void texel_result_free(texel_result* result) { delete result; }

}  // extern "C"
