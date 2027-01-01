/* texel.h — Texel PXL 编译器的 C ABI v1。
 *
 * 设计目标只有两个：UE 能直接链静态库、Unity 能直接 P/Invoke。因此：
 *  - 头文件可被 C11 直接包含，不出现任何 C++ 类型；
 *  - 没有异常穿越边界，没有回调线程，没有全局可变状态；
 *  - 一次调用产出一个结果句柄，句柄拥有全部内存，读完一次性释放。
 *
 * 所有权：texel_compile / texel_check 成功与失败都返回结果句柄（失败时带状态，取错误码或消息），
 * 必须用 texel_result_free 释放。其余 const char* / 指针都指向句柄内部，句柄释放前有效。
 *
 * 唯一例外是**结果句柄自身的分配失败**：texel_compile / texel_check 返回 TEXEL_IO_ERROR
 * 且 `*out_result == NULL`——既没有句柄，也没有任何诊断可读。宿主必须先判 `result != NULL`
 * 再读错误码或消息；`texel_result_free(NULL)` 是空操作，所以返回后仍可无条件释放，
 * 各访问器对 NULL 句柄也安全地返回 NULL。
 *
 * 用法错误（返回 2）的句柄**没有 PXL 错误码**：`texel_result_error_code()` 返回 NULL，
 * 消息仍可通过 `texel_result_error_message()` 读到。所以宿主必须先看返回状态，再决定
 * 是读消息、还是读 PXL 错误码——按顺序无条件读 error_code 会拿到 NULL。
 * 版本与能力查询返回的是**静态字符串**，不属于结果句柄，也不要释放。
 *
 * 返回码与 CLI 退出码同值，构建脚本可以直接复用：0 成功、2 用法错、3 PXL 语义错、
 * 4 内部失败。注意 4 在 ABI 上的含义比 CLI 窄：宿主的 I/O 条件都通过 texel_asset_status
 * 返回（MISSING / ESCAPE 等），不会变成 4；4 只来自内存不足与未预期的内部异常。 */
#ifndef TEXEL_H
#define TEXEL_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 共享库导出/导入。静态库消费方与 P/Invoke 消费方都不需要定义任何宏；
 * 构建动态库那一侧由 CMake 传入 TEXEL_BUILDING。Windows 用 dllexport 标记导出；
 * 非 MSVC 构建默认隐藏符号（CMAKE_CXX_VISIBILITY_PRESET hidden），所以动态库那一份
 * 必须显式 visibility("default")，否则 C ABI 的导出表为空。 */
#ifndef TEXEL_API
#  if defined(_WIN32) && defined(TEXEL_BUILDING)
#    define TEXEL_API __declspec(dllexport)
#  elif (defined(__GNUC__) || defined(__clang__)) && defined(TEXEL_BUILDING)
#    define TEXEL_API __attribute__((visibility("default")))
#  else
#    define TEXEL_API
#  endif
#endif

#define TEXEL_ABI_VERSION 1

/* 发布版本号。必须与仓库根 VERSION 一致（由 tools/check_release_metadata.py 守）。 */
#define TEXEL_VERSION_STRING "0.1.0"

#define TEXEL_OK 0
#define TEXEL_USAGE_ERROR 2
#define TEXEL_FORMAT_ERROR 3
#define TEXEL_IO_ERROR 4

typedef struct texel_result texel_result;

/* 资产读取结果分类。CASE_MISMATCH 与 MISSING 必须分开：前者是 PXL008（拼写不符），
 * 后者是 PXL009（确实缺失）。ESCAPE 表示解析出的真实路径逃出了资产根。 */
typedef enum texel_asset_status {
  TEXEL_ASSET_OK = 0,
  TEXEL_ASSET_MISSING = 1,
  TEXEL_ASSET_CASE_MISMATCH = 2,
  TEXEL_ASSET_ESCAPE = 3
} texel_asset_status;

/* 由宿主实现：把逻辑路径读成字节。logical_path 不是 NUL 结尾，长度另给。
 * 返回 OK 时 out_bytes 必须在 texel_compile / texel_check 返回前保持有效；
 * 库不接管、不释放它。
 *
 * 空资产（0 字节）是合法的：out_bytes 可以是 NULL，只要 out_size 为 0。空文档会走到
 * JSON 解析并报 PXL001；把 NULL 当「缺失」会让空文档错误地变成 PXL009。 */

typedef texel_asset_status (*texel_read_asset_fn)(void* user,
                                                  const char* logical_path,
                                                  size_t logical_path_len,
                                                  const unsigned char** out_bytes,
                                                  size_t* out_size);

typedef struct texel_resolver {
  void* user;
  texel_read_asset_fn read;
} texel_resolver;

TEXEL_API int texel_abi_version(void);

/* 版本号与能力档案（与 CLI 的 `capabilities --json` 完全相同的一份字节）。 */
TEXEL_API const char* texel_version(void);
TEXEL_API const char* texel_capabilities_json(void);

/* 栈要求：规范允许 64 层引用深度，会话按层递归。Release 构建每层约 1 KB，Debug（含
 * MSVC 的迭代器与 /GS 填充）约 16 KB —— 也就是说深度 64 在最坏配置下需要 ~1 MiB 以上。
 * 宿主线程栈小于 8 MiB 时请用 Release 构建，或自行把嵌套深度限制在更小的值；本库不改变
 * 调用线程的栈大小（自己生成的可执行文件由 CMake 链接 /STACK 处理，那不是 ABI 的一部分）。
 *
 * 入口逻辑路径 + 显式资产根解析器 + 入口绑定。bindings_json 是 JSON 对象文本
 * （成员名 → 值），NULL 或空串表示没有绑定。
 *
 * 值按 **JSON 类型**判定（Extension §6.3 的强类型语义）：字符串 "1" 与数字 1 是两种
 * 不同的绑定，类型不符报 PXL012。合法 JSON 数字保留原始词法：整数参数收到
 * {"n":1e1} 时报告 PXL012；{"n":01} 是 JSON 语法错误，返回用法错误 2。
 * CLI 的 `--bind name=value` 走的是文本入口，那里无法区分 "true" 与 true——这是 CLI 的
 * 既有语义（对齐 Java），不是 ABI 的。 */
TEXEL_API int texel_compile(const char* entry_path,
                  const texel_resolver* resolver,
                  const char* bindings_json,
                  texel_result** out_result);

/* 与 texel_compile 同语义但不产像素，用于构建期的校验收。 */
TEXEL_API int texel_check(const char* entry_path,
                const texel_resolver* resolver,
                const char* bindings_json,
                texel_result** out_result);

/* 错误消息是单行 UTF-8：控制字符（含 NUL）、U+2028/U+2029 与非法字节写成 \\uXXXX，
 * 因此可以安全地当作 NUL 结尾的 C 字符串读取而不被截断。 */
TEXEL_API const char* texel_result_error_code(const texel_result* result);
TEXEL_API const char* texel_result_error_message(const texel_result* result);

/* 只在成功编译后非空。rgba 按行主序 8 位 RGBA 排列，长度 4*width*height。 */
TEXEL_API const unsigned char* texel_result_pixels(const texel_result* result,
                                         int* width,
                                         int* height,
                                         size_t* rgba_size);

/* 依赖清单文本（Extension §9，制表符分隔、无表头）。
 * compile 与 check 都会填；失败句柄上没有清单，此时返回空串而不是 NULL——只有 result 本身
 * 为 NULL 时才返回 NULL。 */
TEXEL_API const char* texel_result_dependencies_tsv(const texel_result* result);

TEXEL_API void texel_result_free(texel_result* result);

#ifdef __cplusplus
}  /* extern "C" */
#endif

#endif /* TEXEL_H */
