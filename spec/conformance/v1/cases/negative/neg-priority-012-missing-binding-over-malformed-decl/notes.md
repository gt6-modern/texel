# v1/cases/negative/neg-priority-012-missing-binding-over-malformed-decl

- 形态:`negative` 负例(**优先级冲突例**,PXL.md Extension §11.2);`defect: priority`
- **受测侧**:阶段 P(Extension §11.2 阶段表第 3 行:必需参数缺失 → `PXL012`)
- 受测输入:`entry.pxl`(无 `bindings.json`)
- 期望错误码:**`PXL012`**(见 `expected.error`,一行 + LF)—— **不是** `PXL001`
- 缺陷数量:2(刻意同时在场:`params.a` 多出成员 `extra` 的形状非法声明 + `params.z` 形状合法却缺绑定的必需参数;按阶段序只报先到的 `PXL012`)

## 为什么它是 neg-priority-*

阶段 P 先于阶段 4。`params.a` 的成员集合含未定义成员 `extra`,是阶段 4 的
`PXL001`;按 §6.3 的澄清,只有形状合法的声明参与缺失必需绑定的检查,所以
`a` 即使没有 `default` 也不触发 `缺少必需参数`。但 `params.z` 形状合法
(`{"type":"integer"}`)且没有 `default`,又没有任何绑定,是真缺必需参数,
阶段 P 必须报 `PXL012` 并点名 `z`。`a` 在 JSON 中声明在 `z` 之前,用来钉住
「先检查到非法声明也不能抢报阶段 4 的 `PXL001`」。

## 覆盖条款

- §6.1:没有 `default` 的形状合法参数是必需参数,缺绑定 → `PXL012`;
- §6.3:形状非法的声明(成员集合多出 `extra`)不参与缺失必需绑定检查,
  由阶段 4 的 `PXL001` 处理;
- §11.2 阶段表第 3 行先于第 4 行:阶段 P 的 `PXL012` 先报。

## 缺陷(同时在场,顺序决定结果)

1. **`params.a`: `{"type":"integer","extra":1}`** —— 成员集合非法,阶段 4 的
   `PXL001`;形状非法,不触发阶段 P 的必需绑定 `PXL012`。
2. **`params.z`: `{"type":"integer"}`** —— 形状合法、无 `default` 的必需参数,
   且无绑定,阶段 P 的 `PXL012`(消息点名 `z`)。

文档主体是不含参引的简单 `fill slot 1`。实现必须先报 `PXL012`,且失败消息包含
`expected.error_detail` 的一行 `缺少必需参数: `(C++/Java 消息为
`缺少必需参数: "z"`,Python 为 `缺少必需参数: z`)。

## 判定方式

实现必须以 `PXL012` 失败,失败消息命中 `expected.error_detail`,且不产出任何输出文件。

## 与 core 的差异

v0 没有参数声明与参引,不存在该错误码;v0 的 `PXL01x` 编号止于 `PXL006`。
