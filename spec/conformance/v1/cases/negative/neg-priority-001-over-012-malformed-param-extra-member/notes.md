# v1/cases/negative/neg-priority-001-over-012-malformed-param-extra-member

- 形态:`negative` 负例(**优先级冲突例**,PXL.md Extension §11.2);`defect: priority`
- **受测侧**:阶段 4(Extension §11.2 阶段表第 4 行:`params` 成员集合 → `PXL001`)
- 受测输入:`entry.pxl`(无 `bindings.json`)
- 期望错误码:**`PXL001`**(见 `expected.error`,一行 + LF)—— **不是** `PXL012`
- 缺陷数量:1(声明多出未定义成员 `extra`;阶段 P 的绑定与替换均正常)

## 为什么它是 neg-priority-*

`params.n` 带 `default: 1`,对阶段 P 而言可用:`fill` 的 `slot` 是整数的白名单
参引位置,`"$n"` 在阶段 P 被绑定/替换为 `1`,不产生 `PXL012`。但声明的成员集合
含 `{type, default}` 之外的 `extra`,形状非法;按 §6.3 的澄清,形状非法的声明不参与
「缺少必需绑定」检查(本用例 `n` 有 `default`,本来也不缺绑定),阶段 4 的结构校验
随后以 `PXL001` 拒绝多出的成员。注意 `width` 不是参引白名单位置,`width: "$n"`
本身会在阶段 P 报 `PXL012`,所以这里用 `fill` 的 `slot`。

## 覆盖条款

- §6.2:整数参数可出现在已知 op 的 `slot`;白名单位置的 `$n` 由声明
  `default: 1` 绑定并替换;
- §6.1:参数声明的成员集合必须是 `{type, default}` 的子集且含 `type`,
  多出 `extra` → 阶段 4 的 `PXL001`;
- §6.3:阶段 P 只检查参引/绑定/默认值替换;形状非法的声明不参与必需绑定检查,
  由阶段 4 的 `PXL001` 处理;
- §11.2 阶段表第 3/4 行。

## 缺陷

1. **`params.n`** —— `{"type":"integer","default":1,"extra":1}` 多出成员 `extra`,
   阶段 4 的 `PXL001`。

阶段 P 先用 `default: 1` 把 `fill` 的 `slot` 里的 `"$n"` 绑定为 `1`,不报
`PXL012`;阶段 4 随后拒绝非法成员集合,报 `PXL001`。

## 判定方式

实现必须以 `PXL001` 失败,且不产出任何输出文件。

## 与 core 的差异

v0 没有参数声明与参引,不存在该错误码;v0 的 `PXL01x` 编号止于 `PXL006`。
