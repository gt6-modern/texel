# v1/cases/negative/neg-priority-001-over-012-malformed-param-no-default

- 形态:`negative` 负例(**优先级冲突例**,PXL.md Extension §11.2);`defect: priority`
- **受测侧**:阶段 4(Extension §11.2 阶段表第 4 行:`params` 名字/成员集合 → `PXL001`)
- 受测输入:`entry.pxl`(无 `bindings.json`)
- 期望错误码:**`PXL001`**(见 `expected.error`,一行 + LF)—— **不是** `PXL012`
- 缺陷数量:1(参数 `B` 的声明形状非法:名字不匹配声明名语法,且缺 `default`;只有阶段 4 的结构错误生效)

## 为什么它是 neg-priority-*

`params.B` 同时踩到两条规则:声明名 `B` 不匹配 `[a-z][a-z0-9_]{0,63}`(阶段 4,
`PXL001`),而且它没有 `default`(若声明形状合法,缺 `default` 的参数是必需参数,
缺绑定会触发阶段 P 的 `PXL012`)。§6.3 的澄清钉住:`PXL012` 的「缺少必需参数」
检查只作用于形状合法的声明;形状非法的声明即使没有 `default` 也不在阶段 P 报
`PXL012`,留给阶段 4 的结构校验,因此本用例只报 `PXL001`。

## 覆盖条款

- §6.1:参数声明成员集合必须是 `{type, default}` 的子集且含 `type`,参数名必须匹配
  声明名语法 `[a-z][a-z0-9_]{0,63}`(Extension §4.1/§4.2);
- §6.3:只有形状合法的声明参与缺失必需绑定的 `PXL012` 检查;形状非法且无 `default`
  的声明本身不触发 `缺少必需参数`,由阶段 4 的 `PXL001` 处理;
- §11.2 阶段表第 3/4 行:阶段 P 不报,阶段 4 报 `params` 名字/成员集合 `PXL001`。

## 缺陷

1. **`params.B`** —— 参数名 `B` 不匹配 `[a-z][a-z0-9_]{0,63}`,且只含 `type`、
   没有 `default`,声明形状非法,阶段 4 的 `PXL001`。

文档主体是不含参引的简单 `fill slot 1`。实现必须报 `PXL001`,不能报 `PXL012`。

## 判定方式

实现必须以 `PXL001` 失败,且不产出任何输出文件。

## 与 core 的差异

v0 没有参数声明与参引,不存在该错误码;v0 的 `PXL01x` 编号止于 `PXL006`。
