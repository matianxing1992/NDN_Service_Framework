# Spec 273 · T20c 第一切片回执：per-rank ONNX 工件物化

## 1. 范围

`nativeMaterializeRankOnnx(frozenModel, slices)`：从冻结 ONNX `ModelProto` 物化一个 rank 的派生图：
- 每个 slice 指定 initializer 名、切片维（0=行分片/1=列分片）、offset/extent；
- 只支持 raw_data 的 float32/float16/bfloat16（其他 dtype fail-closed）；
- 行分片取连续行块，列分片逐行取窗口并保持行序；更新 dims 后重新序列化；
- 冻结输入不被修改；未知 initializer、重复 slice/initializer、越界范围、零 extent、非正维、形状/字节不一致、
  无法解析/截断输入、非 float dtype 均拒绝。

## 2. 实测

`spec273-deepseek-rank-artifact`：**4 用例/19 断言 PASS**
- 行切片 [4,6]→[2,6] 行数据正确；
- 列切片 [4,6]→[4,3] 每行窗口正确；
- 两 rank 行分片互补（0/2+2/2，覆盖 24 元素、首尾正确）；
- 缺 name/维越界/零 extent/范围越界/重复 slice/截断/空模型均拒绝。

`spec273` roster profile：**132/132 executed、0 failed**（新目标已纳入）。

## 3. 边界

- 尚未与 `deepseek-v41-tp` 的 per-rank 权重范围/scale packing 自动衔接，也未生成真实 DeepSeek 1017 的
  per-rank 工件（需冻结源模型资产）。
- 未处理 ONNX 外部数据（external_data）initializer；当前要求 raw_data。

## 4. 第二切片：per-rank 权重计划 → ONNX 切片

**新增**：`nativeRankArtifactSlices(plan, tensors)`：
- 复制张量（replicated）不切片，每个 rank 保留完整 initializer；
- 分片张量必须已声明、`shardDimension` 合法、slice extent 等于张量该维、范围在 extent 内；
- 重复/未声明张量 fail-closed；输出按计划顺序给出 `{name, dimension, offset, extent}`。

**实测**：`spec273-deepseek-rank-artifact` **5 用例/34 断言**——两 rank 行分片物化 OFNx 图
（`w_sharded` [4,6]→各 [2,6]、起点 0/2，replicated `w_replicated` 保持 [2,2]）、错误 extent/未声明/
重复张量拒绝；`spec273` profile **133/133**。

**仍缺**：与真实 1017 initializer 清单/scale packing 衔接、external_data 支持。

## 5. 第三切片：权重分片 → 量化 scale 张量切片

**新增**：`nativeRankArtifactScaleSlices(plan, scales)`：
- 复制权重保留完整 scale 张量；
- 分片权重必须与 scale 块对齐（begin/end 均为 `unitsPerScale` 的整数倍，FP8/FP4 均为 32）；
- scale 范围 `[begin/units, end/units)` 必须落在声明 shape 内；未声明权重/重复 scale/越界均 fail-closed；
- 与 `nativeRankArtifactSlices` 组合后，同一份冻结 ONNX 可物化出带 rank-local 权重+scale 的派生图。

**实测**：`spec273-deepseek-rank-artifact` **6 用例/50 断言**——两 rank 权重行分片对应 scale 行 [0,1)/[1,2)，
组合物化后 `w_sharded` [64,16]→[32,16]、`w_scale` [2,2]→[1,2]；未对齐/未声明/越界/复制权重均按预期处理。
`spec273` profile **134/134**。

**仍缺**：真实 1017 initializer/scale 清单、FP4 打包维度与 external_data。

## 6. 第四切片：ONNX external_data initializer

**新增**：`nativeMaterializeRankOnnx(model, slices, externalData)`：
- 支持 `data_location=EXTERNAL` 的 initializer：按 `location/offset/length` 经调用方 loader 读取并内联为 raw_data，
  再执行 rank 切片；派生模型不再引用外部文件；
- 缺 loader、空文件、越界范围、未知 external key 均 fail-closed。

**实测**：`spec273-deepseek-rank-artifact` **7 用例/56 断言**——外部数据权重切 [4,6]→[2,6]、切片值正确；
无 loader/过短文件拒绝。`spec273` profile **139/139**。

**仍缺**：真实 1017 external_data 清单、FP4 打包维度。

## 追加：字节对齐量化 dtype 的行/列切片（2026-11-30）

`nativeMaterializeRankOnnx` 的 element size 支持从 FLOAT/FLOAT16/BFLOAT16 扩展到
FLOAT8E4M3FN/FNUZ、FLOAT8E5M2、INT8/UINT8/BOOL（1B）、INT16（2B）、INT32（4B）、INT64/DOUBLE（8B）；
行切片按 dtype 字节宽度精确复制。INT4/UINT4 为 sub-byte 打包，当前**显式 fail-closed**
（`packed sub-byte initializer needs explicit packing support`），不会按整字节误切。

测试：`spec273-deepseek-rank-artifact` **8 用例/66 断言**（FP8 [4,32] 取行 1..2 得到 64B 且字节一致；
INT4 拒绝）。`spec273` roster 待下一同批运行。

边界：FP4 E2M1 打包/scale 1×32 的 rank 物化仍未实现；真实组件 fp32 之外的量化资产未用于本项。

## 追加：FP4/INT4 4-bit 打包切片的实现（2026-11-30）

- `elementBits` 区分 4-bit 打包类型；`applySlice` 对 INT4/UINT4 按 nibble 序列切片并**重新打包**
  （ONNX 约定：每个字节低 nibble 为前一个元素，高 nibble 为后一个元素）；
- 若切片后的 nibble 数为奇数（无法整字节对齐）→ fail closed `packed 4-bit slice is not byte-aligned`；
- 实现过程中修正了两处自身缺陷：条件运算符优先级导致覆盖写、nibble 与字节索引混用
  （每字节 2 nibble，不应按 8 计）；
- 测试：`spec273-deepseek-rank-artifact` **8 用例/136 断言**：INT4 [4,32] 取行 1..2 → 2×32、
  raw 32B，输出字节序列 `10 32 54 76 98 ba dc fe` 循环（与源 nibble 32..95 一致）；奇数 nibble 切片拒绝。
- 边界：ONNX 4-bit nibble 顺序按“低 nibble 在先”约定实现，未用官方 FP4 资产交叉验证；
  scale（1×32）仍由 `nativeRankArtifactScaleSlices` 单独切分。

## 追加：FP8/FP4 scale 张量按块对齐切片（2026-11-30）

`nativeRankArtifactScaleSlices` 的契约测试：
- 权重 dim0 切片 [32,64) → scale dim0 slice offset=1 extent=1（unitsPerScale=32）；
- 未对齐切片 [16,48) → 拒绝；
- replicated 权重 → 不产生 scale 切片（保留完整 scale）；
- scale 维不足 / weightName 不存在 → 拒绝。
测试：`spec273-deepseek-rank-artifact` **9 用例/145 断言**。
边界：仅按声明 dims/unitsPerScale 校验，不解析真实 FP8 32×32/FP4 1×32 packed scale 语义。
