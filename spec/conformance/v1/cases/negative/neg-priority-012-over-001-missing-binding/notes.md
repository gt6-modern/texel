# v1/cases/negative/neg-priority-012-over-001-missing-binding

- 形态:`negative` 负例(**优先级冲突例**,PXL.md Extension §11.2);`defect: priority`
- **受测侧**:阶段 P(Extension §11.2 阶段表第 3 行:必需参数没有绑定 → `PXL012`)
- 受测输入:`entry.pxl`(未提供任何 bindings,目录中无 `bindings.json`)
- 期望错误码:**`PXL012`**(见 `expected.error`,一行 + LF)—— **不是** `PXL001`
- 缺陷数量:2(刻意同时在场:必需参数 `need` 缺失绑定 + 非法参数名 `B`;按阶段序只报先到的 `PXL012`)

## 为什么它是 neg-priority-*

阶段 P 位于阶段 4 之前(Extension §11.2 第 3 行先于第 4 行)。本用例让阶段 P 的
「必需参数 `need` 没有 `default` 且未被绑定」与阶段 4 的「参数名 `B` 非法 → `PXL001`」
同时成立,只允许阶段 P 的错误 `PXL012` 生效。

## 覆盖条款

- §6.1:缺 `default` 的参数是**必需参数**;`need` 没有 `default`;
- §6.3:必需参数缺失 → `PXL012`;调用方未提供 bindings,故 `need` 缺失;
- §11.2 阶段表第 3 行(阶段 P:bindings 集合完整性)先于第 4 行
  (core 阶段 3:参数名/成员集合 → `PXL001`)。

## 缺陷(同时在场,顺序决定结果)

1. **`params.need`** —— `type: integer` 且无 `default`,无绑定时是必需参数缺失,`PXL012`。
2. **`params.B`** —— 参数名 `B` 不匹配 `[a-z][a-z0-9_]{0,63}`,阶段 4 的 `PXL001`。

文档的 `layers`/`palette`/`fill slot 1` 本身与一个合法简单文档相同,不含任何参引;
两个缺陷都真实存在,但阶段 P 先于阶段 4:实现必须先报 `PXL012`。

## 判定方式

实现必须以 `PXL012` 失败,且不产出任何输出文件。
