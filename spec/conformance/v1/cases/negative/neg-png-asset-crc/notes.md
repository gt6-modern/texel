IDAT 的 CRC 被破坏：PNG 解码必须逐块校验 CRC（契约 6），因此整份资产按 PXL006 拒绝。
这条用例是 C++ 侧的门禁覆盖：base/ 下的 neg-png-* 是 importer 侧用例，C++ runner 会把它们跳过。
