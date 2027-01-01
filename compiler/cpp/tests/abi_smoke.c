/* 以 C11 编译：证明 texel.h 没有 C++ 依赖，且 ABI 形状对宿主可用。 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "texel.h"

/* 声明 png、实际是 PXL 文本、且超过 64 MiB：kind 不符(PXL009)必须优先于文档字节上限
   (PXL002)。顺序颠倒时同一份资产在两实现下报不同码。判据只看前 8 字节，所以用静态
   缓冲区，不真的在堆上分配 64 MiB。 */

static const char* kOversizedDoc =
    "{\"format\":\"PXL\",\"version\":1,\"width\":1,\"height\":1,\"encoding\":\"char\",\"palette\":[\"FF0000FF\"],\"layers\":[{\"name\":\"base\",\"blend\":\"normal\",\"ops\":[{\"op\":\"stamp\",\"asset\":\"big\",\"x\":0,\"y\":0}]}],\"assets\":{\"big\":{\"kind\":\"png\",\"path\":\"big.png\"}}}";

static unsigned char oversized[67108865];

static texel_asset_status oversized_pxl(void* user, const char* logical_path,
                                         size_t logical_path_len,
                                         const unsigned char** out_bytes, size_t* out_size) {
  (void)user;
  /* 入口文档照常交回：texel_compile 的第一个参数是**逻辑路径**，字节也要经 resolver 拿。 */
  static const char kEntry[] = "entry.pxl";
  if (logical_path_len == sizeof(kEntry) - 1
      && memcmp(logical_path, kEntry, logical_path_len) == 0) {
    *out_bytes = (const unsigned char*)kOversizedDoc;
    *out_size = strlen(kOversizedDoc);
    return TEXEL_ASSET_OK;
  }
  oversized[0] = '{';
  *out_bytes = oversized;
  *out_size = sizeof(oversized);
  return TEXEL_ASSET_OK;
}

static texel_asset_status no_assets(void* user, const char* logical_path,
                                   size_t logical_path_len,
                                   const unsigned char** out_bytes, size_t* out_size) {
  (void)user;
  (void)logical_path;
  (void)logical_path_len;
  (void)out_bytes;
  (void)out_size;
  return TEXEL_ASSET_MISSING;
}

/* A referenced child document whose encoding carries a NUL: the compiler reports PXL003,
   and the C accessor must expose the whole diagnostic (NUL escaped as \u0000) plus the
   reference chain. Storing the raw detail made c_str() stop at the NUL. */
static const char* kNestedEntry =
    "{\"format\":\"PXL\",\"version\":1,\"width\":1,\"height\":1,\"encoding\":\"char\",\"palette\":[\"FF0000FF\"],\"assets\":{\"c\":{\"kind\":\"pxl\",\"path\":\"child.pxl\"}},\"layers\":[{\"name\":\"base\",\"blend\":\"normal\",\"ops\":[{\"op\":\"stamp\",\"asset\":\"c\",\"x\":0,\"y\":0}]}]}";
static const char* kNestedChild =
    "{\"format\":\"PXL\",\"version\":1,\"width\":1,\"height\":1,\"encoding\":\"bad\\u0000tail\",\"palette\":[\"FF0000FF\"],\"layers\":[{\"name\":\"base\",\"blend\":\"normal\",\"ops\":[{\"op\":\"fill\",\"slot\":1}]}]}";

static texel_asset_status nested_assets(void* user, const char* logical_path,
                                        size_t logical_path_len,
                                        const unsigned char** out_bytes, size_t* out_size) {
  (void)user;
  static const char kEntry[] = "entry.pxl";
  static const char kChild[] = "child.pxl";
  if (logical_path_len == sizeof(kEntry) - 1
      && memcmp(logical_path, kEntry, logical_path_len) == 0) {
    *out_bytes = (const unsigned char*)kNestedEntry;
    *out_size = strlen(kNestedEntry);
    return TEXEL_ASSET_OK;
  }
  if (logical_path_len == sizeof(kChild) - 1
      && memcmp(logical_path, kChild, logical_path_len) == 0) {
    *out_bytes = (const unsigned char*)kNestedChild;
    *out_size = strlen(kNestedChild);
    return TEXEL_ASSET_OK;
  }
  return TEXEL_ASSET_MISSING;
}

typedef struct long_sprite_ctx {
  const char* doc;
  size_t size;
} long_sprite_ctx;

static texel_asset_status long_sprite_read(void* user, const char* logical_path,
                                           size_t logical_path_len,
                                           const unsigned char** out_bytes, size_t* out_size) {
  const long_sprite_ctx* ctx = (const long_sprite_ctx*)user;
  static const char kEntry[] = "entry.pxl";
  if (logical_path_len == sizeof(kEntry) - 1
      && memcmp(logical_path, kEntry, logical_path_len) == 0) {
    *out_bytes = (const unsigned char*)ctx->doc;
    *out_size = ctx->size;
    return TEXEL_ASSET_OK;
  }
  return TEXEL_ASSET_MISSING;
}

static char* append_text(char* cursor, const char* text, size_t length) {
  memcpy(cursor, text, length);
  return cursor + length;
}

/* One 64 KiB sprite name shared by a handful of stamps: validates through
   texel.h and stamps the red palette pixel at (0,0). */
static int long_sprite_name_ok(void) {
  enum { kNameLen = 65536, kStamps = 4 };
  static const char kPrefix[] =
      "{\"format\":\"PXL\",\"version\":1,\"encoding\":\"char\",\"width\":1,\"height\":1,"
      "\"palette\":[\"FF0000FF\"],\"sprites\":{\"";
  static const char kMid[] = "\":[\"0\"]},\"layers\":[{\"name\":\"base\",\"blend\":\"normal\",\"ops\":[";
  static const char kOpHead[] = "{\"op\":\"stamp\",\"sprite\":\"";
  static const char kOpTail[] = "\",\"x\":0,\"y\":0}";
  static const char kSuffix[] = "]}]}";
  char* name = (char*)malloc(kNameLen + 1);
  if (name == NULL) return 0;
  name[0] = 's';
  memset(name + 1, 'a', kNameLen - 1);
  name[kNameLen] = '\0';
  const size_t size = (sizeof(kPrefix) - 1) + kNameLen + (sizeof(kMid) - 1)
      + (size_t)kStamps * ((sizeof(kOpHead) - 1) + kNameLen + (sizeof(kOpTail) - 1) + 1)
      + (sizeof(kSuffix) - 1);
  char* doc = (char*)malloc(size + 1);
  if (doc == NULL) {
    free(name);
    return 0;
  }
  char* cursor = append_text(doc, kPrefix, sizeof(kPrefix) - 1);
  cursor = append_text(cursor, name, kNameLen);
  cursor = append_text(cursor, kMid, sizeof(kMid) - 1);
  for (int index = 0; index < kStamps; ++index) {
    if (index != 0) cursor = append_text(cursor, ",", 1);
    cursor = append_text(cursor, kOpHead, sizeof(kOpHead) - 1);
    cursor = append_text(cursor, name, kNameLen);
    cursor = append_text(cursor, kOpTail, sizeof(kOpTail) - 1);
  }
  cursor = append_text(cursor, kSuffix, sizeof(kSuffix) - 1);
  free(name);
  long_sprite_ctx ctx;
  ctx.doc = doc;
  ctx.size = (size_t)(cursor - doc);
  texel_resolver resolver;
  resolver.user = &ctx;
  resolver.read = long_sprite_read;
  texel_result* result = NULL;
  const int status = texel_compile("entry.pxl", &resolver, NULL, &result);
  int ok = status == TEXEL_OK && result != NULL;
  if (ok) {
    int width = 0;
    int height = 0;
    size_t rgba_size = 0;
    const unsigned char* pixels = texel_result_pixels(result, &width, &height, &rgba_size);
    ok = pixels != NULL && width == 1 && height == 1 && rgba_size == 4
        && pixels[0] == 0xFF && pixels[1] == 0x00 && pixels[2] == 0x00 && pixels[3] == 0xFF;
  }
  texel_result_free(result);
  free(doc);
  return ok;
}

int main(void) {
  if (texel_abi_version() != TEXEL_ABI_VERSION) {
    return 1;
  }
  if (texel_version() == NULL || texel_version()[0] == 0) {
    return 1;
  }
  const char* capabilities = texel_capabilities_json();
  if (capabilities == NULL || strstr(capabilities, "conformance_profile") == NULL) {
    return 1;
  }
  texel_resolver resolver;
  resolver.user = NULL;
  resolver.read = no_assets;
  texel_result* result = NULL;
  /* 不存在的入口：缺依赖是 PXL009（语言层），不是宿主 I/O 错。
     这里必须**只**接受 TEXEL_FORMAT_ERROR 并核对码，否则「把缺失资产误分类成 I/O 错误」
     的回归仍会静默通过——这正是这条断言曾经的样子。 */
  int status = texel_check("missing.pxl", &resolver, NULL, &result);
  if (status != TEXEL_FORMAT_ERROR) {
    texel_result_free(result);
    return 1;
  }
  {
    const char* code = texel_result_error_code(result);
    if (code == NULL || strcmp(code, "PXL009") != 0) {
      texel_result_free(result);
      return 1;
    }
  }
  texel_result_free(result);

  /* 用法错误也必须交回句柄：头文件承诺成功与失败都返回结果，宿主统一 free。
     这条曾被实现漏掉（直接 return 而不写 *out_result），宿主会拿未初始化指针去 free。 */
  /* 回调交回超过 64 MiB、却不是 PNG 的资产，而文档把 kind 声明成 png：必须报 kind 不符
     (PXL009)，不是文档字节上限(PXL002)。这条**不能**证明分类发生在复制之前：回调已把
     指针交到库手里，而断言只看返回值。它证明的是分类**结论**正确——外加消息确实指向
     类型不符，而不是把两种失败混成一个码。 */
  {
    texel_resolver big;
    big.user = NULL;
    big.read = oversized_pxl;
    texel_result* large = NULL;
    const int large_status = texel_compile("entry.pxl", &big, NULL, &large);
    if (large_status != TEXEL_FORMAT_ERROR) {
      texel_result_free(large);
      return 1;
    }
    const char* large_code = texel_result_error_code(large);
    /* 只对码还不够：PXL009 也用于"资源缺失"，那种情况下这条断言会静默通过。
       消息里必须出现"声明类型与实际资源不符"，才说明走的是 kind 不符这一支。 */
    const char* large_message = texel_result_error_message(large);
    const int ok = large_code != NULL && strcmp(large_code, "PXL009") == 0
        && large_message != NULL && strstr(large_message, "声明类型与实际资源不符") != NULL;
    texel_result_free(large);
    if (!ok) return 1;
  }

  result = NULL;
  status = texel_check(NULL, &resolver, NULL, &result);
  if (status != TEXEL_USAGE_ERROR || result == NULL) {
    texel_result_free(result);
    return 1;
  }
  /* 失败句柄的三个输出参数必须全部归零：宿主会无差别地读这些访问器，一对"有尺寸却
     没有像素"的数字会让它在失败之后照样按宽高分配缓冲。 */
  {
    int width = -1;
    int height = -1;
    size_t rgba_size = (size_t)-1;
    const unsigned char* pixels = texel_result_pixels(result, &width, &height, &rgba_size);
    if (pixels != NULL || width != 0 || height != 0 || rgba_size != 0) {
      texel_result_free(result);
      return 1;
    }
    /* 缺依赖的句柄拿不到像素，但错误码仍必须可读。 */
    /* 用法错误的句柄拿不到像素，但清单访问器仍必须交回**空串**（不是 NULL）：
     * 头文件承诺任何句柄都能安全地读这些访问器。只判 NULL 会放过"返回了非空
     * 垃圾"这种情况，所以还要确认首字节是终止符。 */
    const char* deps = texel_result_dependencies_tsv(result);
    if (deps == NULL || deps[0] != '\0') {
      texel_result_free(result);
      return 1;
    }
  }
  texel_result_free(result);

  /* Nested PXL failure: the message must stay one C string past the NUL and keep the chain. */
  {
    texel_resolver nested;
    nested.user = NULL;
    nested.read = nested_assets;
    texel_result* failed = NULL;
    const int nested_status = texel_check("entry.pxl", &nested, NULL, &failed);
    const char* nested_code = failed != NULL ? texel_result_error_code(failed) : NULL;
    const char* nested_message = failed != NULL ? texel_result_error_message(failed) : NULL;
    const int ok = nested_status == TEXEL_FORMAT_ERROR && nested_code != NULL
        && strcmp(nested_code, "PXL003") == 0 && nested_message != NULL
        && strstr(nested_message, "bad\\u0000tail") != NULL
        && strstr(nested_message, "child.pxl") != NULL;
    texel_result_free(failed);
    if (!ok) return 1;
  }

  /* C ABI diagnostics must escape every control character, including the C1 block
     U+0080..U+009F: U+009B becomes the ASCII sequence \\u009B and the raw UTF-8
     bytes C2 9B never leak into texel_result_error_message. */
  {
    texel_result* escaped = NULL;
    const int escaped_status = texel_compile("x\xC2\x9B.pxl", NULL, NULL, &escaped);
    const char* escaped_code = escaped != NULL ? texel_result_error_code(escaped) : NULL;
    const char* escaped_message =
        escaped != NULL ? texel_result_error_message(escaped) : NULL;
    const int ok = escaped_status != TEXEL_OK && escaped_status == TEXEL_FORMAT_ERROR
        && escaped != NULL && escaped_code != NULL
        && strcmp(escaped_code, "PXL008") == 0 && escaped_message != NULL
        && strstr(escaped_message, "\\u009B") != NULL
        && strstr(escaped_message, "\xC2\x9B") == NULL;
    texel_result_free(escaped);
    if (!ok) return 1;
  }

  /* A valid document with one 64 KiB sprite name, shared by a handful of stamps,
     must compile through the C ABI and stamp its pixel. */
  if (!long_sprite_name_ok()) return 1;

  printf("abi_smoke: OK\n");
  return 0;
}
