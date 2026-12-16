# 声明数上限也不能抢在 encoding 取值之前

257 个 `params` 声明配 `encoding: zzz`。阶段 4 的 `PXL003` 先于阶段 6 的声明数上限，
所以期望 `PXL003` 而不是 `PXL002`；这条同时锁住「encoding 让路」规则不被后续重构改掉。
