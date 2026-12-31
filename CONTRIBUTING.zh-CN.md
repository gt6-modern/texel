
# 参与 Texel 开发

[English](CONTRIBUTING.md)

感谢参与 Texel。参与即表示同意遵守[行为准则](CODE_OF_CONDUCT.zh-CN.md)。

## 基本规则

1. 行为变化先修改中文权威规范，再改实现。
2. 先补 conformance 正反例，再改变实现。
3. Java 与 Python 语义对齐，但不共享生产代码。
4. 不新增生产运行时依赖；发布工具依赖必须有明确决策记录。
5. 保持输出确定性，并如实列出实际运行的门禁。

## 提交前自审

检查完整差异、新增文件、提交消息和附件。使用 AI 时，先让它按 [自审规则](AGENTS.md#self-review-before-handoff) 检查并修正本次引入的问题，再由人核对。每次修订后重跑受影响的检查，在 PR 中写明相关证据和未验证项。

- **仓库卫生**。排除本机配置、备份、调试输出和无用途的补丁。保留有意采用非规范格式的测试输入、规定入库的生成样例和素材署名。
- **文档卫生**。优先更新现有指南，避免重复说明、工作流水和未经确认的结论。中英文公开文档与中文权威规范保持一致。
- **防御性编程**。校验应对应真实失败条件，保留诊断信息，避免重复检查或掩盖错误。保留文件安全措施、输入校验和明确的格式错误。新增或收紧安全限制前，说明风险依据、方案、受影响的用户和流程、兼容性影响，取得维护者明确批准后再实施。
- **避免过度工程化**。用满足当前需求的最小合理改动解决问题。在各实现内部复用已有逻辑，Java 与 Python 编译器保持独立。分开处理无关重构，不为假想需求引入抽象层、开关或依赖。
- **提交卫生**。每次提交围绕一个目的，标题写清组件和变化。由实际作者署名，保留人类共同作者、原有签署、许可和来源。更换模型不改变作者身份，去掉无关工具前缀、AI 署名和生成水印。
- **注释质量**。解释不明显的约束和取舍，删去复述代码和过时的说明。保留像素语义和故意构造的异常用例所需的说明。
- **脱敏**。检查补丁、帖子、回复、日志、截图和附件，移除凭据、个人信息、私有路径和内部地址。用可公开的最小样例复现，保留相关命令、版本和错误信息。
- **目录结构**。新增或移动文件前先找同类文件，沿用所在目录和命名方式。根目录只放项目入口、许可证和仓库级配置等必要文件。
  - 语言规范放在 `spec/`，共用一致性用例放在 `spec/conformance/`，导入器放在 `importer/`。`compiler/java/` 与 `compiler/python/` 保持独立。构建适配器放在 `integrations/`，样例及来源记录放在 `samples/`，指南放在 `docs/`。测试沿用各实现的目录安排。
  - 在现有模块范围内，有独立用途即可新建子目录。避免多余层级和 `scripts_v2/` 这类重复目录。不要按个人、AI 工具或临时任务分目录。临时报告和本地构建产物不入库。
  - 新增顶层目录（含隐藏目录）前，先说明要放什么、现有目录为何不合适，获得维护者明确同意后再创建。在 PR 中说明这项调整。
  - 移动或重命名后，搜索旧路径，更新并验证受影响的导入、测试发现、构建与打包脚本、`samples/MANIFEST.tsv` 和文档引用。

使用求助和初步设计讨论请前往 Discussions。先搜索已有讨论，明确的问题请使用 [Issue 表单](https://github.com/gt6-modern/texel/issues/new/choose)，并关联相关工作。详见[支持说明](SUPPORT.zh-CN.md)。

## 开发环境与门禁

需要 Python 3.8+、用于构建 Java 8 字节码的 JDK 21、Git；Gradle 集成探针另需 Bash。

```console
python spec/conformance/tools/gen_cases.py --all
python spec/conformance/tools/check_spec_sync.py
python tools/check_release_metadata.py
python -m unittest discover -s tests
python spec/conformance/tools/python_ref_verify.py
python compiler/python/tools/conformance.py
cd compiler/java
./gradlew --no-daemon clean check -Ppython=python
```

PR 必须说明行为变化、链接规范条款与语料，必要时同步两个实现，并同步更新中英文公开文档。
