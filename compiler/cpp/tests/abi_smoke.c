/* 以 C11 编译：证明 texel.h 没有 C++ 依赖，且 ABI 形状对宿主可用。 */
#include <stdio.h>
#include <string.h>

#include "texel.h"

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
    if (texel_result_dependencies_tsv(result) == NULL) {
      texel_result_free(result);
      return 1;
    }
  }
  texel_result_free(result);

  printf("abi_smoke: OK\n");
  return 0;
}
