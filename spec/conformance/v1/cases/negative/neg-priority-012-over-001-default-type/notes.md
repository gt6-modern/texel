# v1/cases/negative/neg-priority-012-over-001-default-type

- 形态:`negative` 负例(**优先级冲突例**,PXL.md Extension §11.2);`defect: priority`
- **受测侧**:阶段 P(Extension §11.2 阶段表第 3 行:默认值类型不符 → `PXL012`)
- 受测输入:`entry.pxl`(无 `bindings.json`)
- 期望错误码:**`PXL012`**(见 `expected.error`,一行 + LF)—— **不是** `PXL001`
- 缺陷数量:2(刻意同时在场:`type: integer` 配 `default: true` + 非法参数名 `B`;按阶段序只报先到的 `PXL012`)

## 为什么它是 neg-priority-*

阶段 P 位于阶段 4 之前(Extension §11.2 第 3 行先于第 4 行)。本用例让阶段 P 的
「`default` 与 `type` 不符」与阶段 4 的「参数名 `B` 非法 → `PXL001`」同时成立,
只允许阶段 P 的错误 `PXL012` 生效。`B` 在 JSON 中声明在 `p` 之前,使非法名在扫描时
先被看到,用来钉住「报错码与声明出现顺序无关」。

## 覆盖条款

- §6.1:`default` 与 `type` 不符 → `PXL012`(例如 `type: integer` 配非整数默认值);
- §6.4 类型的规范形式:`integer` 的规范形式是十进制整数;JSON 布尔 `true` 不是整数;
- §11.2 阶段表第 3 行(阶段 P)先于第 4 行(core 阶段 3:参数名/成员集合 → `PXL001`)。

## 缺陷(同时在场,顺序决定结果)

1. **`params.p`: `{"type":"integer","default":true}`** —— 默认值是布尔而非整数,
   阶段 P 的 `PXL012`。
2. **`params.B`** —— 参数名 `B` 不匹配 `[a-z][a-z0-9_]{0,63}`,阶段 4 的 `PXL001`。

文档主体是不含参引的简单 `fill slot 1`。两者都真实存在,但阶段 P 先于阶段 4:
实现必须先报 `PXL012`。

## 判定方式

实现必须以 `PXL012` 失败,且不产出任何输出文件。
