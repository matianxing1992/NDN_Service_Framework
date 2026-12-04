# Spec 273 · T20c 第一切片回执：DeepSeek 张量并行切片计划

> 分支 `spec273`。新增独立、纯计算的 per-rank 切片计划，作为后续 per-rank lowering/export 的契约基础；
> 不涉及 ONNX 图、不改变任何既有 wire。

## 1. 改动

| 文件 | 变更 |
| --- | --- |
| `cpp/adapters/deepseek/deepseek-v41-tp.hpp/.cpp`（新增） | `nativeDeepSeekRankRole(base, degree, rank)`（degree 1 → base；>1 → `base#rank`，rank 0 起）；`nativeDeepSeekRankSlices(parallel, degree)` 返回每 rank 的 `DeepSeekV41AxisSlice` 列表 |
| 切片规则 | 非 replicable 轴：`degree` 个连续半开区间、覆盖整个 extent 恰好一次、每片仍对齐 `blockMultiple`；replicable 轴：每 rank 保留完整 extent 并标记 replicated；routed-expert 轴由 `expertParallel{count,topK,shardMultiple}` 拥有（不重复列入切片），要求 `count % degree == 0` 且 `(count/degree) % shardMultiple == 0`；degree 必须属于 facts v2 `legalDegrees` |
| `tests/unit-tests/spec273-deepseek-tp-slices.t.cpp`（新增） | 5 用例/80 断言 |
| `tests/wscript`、`tests/check-profiles.json` | 新 target `spec273-deepseek-tp-slices` 与 source component 登记 |

## 2. 实测

| 命令 | 结果 |
| --- | --- |
| `waf build --targets=ndnsf-distributed-inference,spec273-deepseek-tp-slices` | exit 0 |
| `./build/spec273-deepseek-tp-slices` | **5/5 cases、80/80 assertions PASS** |

覆盖：rank role 命名与越界；degree 4 下 query heads 16/rank、hidden 256/rank（block 32 对齐）、LoRA 复制；
degree 8 下宽度减半；覆盖恰好一次（64/1024）且 replicable 不计覆盖；非法 degree 3、block 不对齐（1024/4=256 vs block 512）、
专家切片不满足 shardMultiple（96 vs 100）、专家数不被 degree 整除均拒绝；专家轴不出现在普通切片列表。

## 3. 边界

- 这是**切片契约**，尚未接入导出器/assembler（T20c 后续：per-rank ONNX artifact、权重切片与 scale 对账、字节守恒）。
- 切片规则与 plan §B.2.1 的轴/块要求一致，但真实张量轴与量化 scale 布局仍需 T20b/T20c 用真实 facts 复核。

## 4. 回归（实跑）

`spec272-deepseek-catalog` 211/211、execution 1769/1769、stored-model 3629/3629、whole-region 2447/2447；
spec273：multi-publication 116、parallel-facts 45、resource 32、parallel-catalog 25、publication-transport 16、
tp-slices 80，全部通过。

## 5. 第二切片：per-rank 权重字节守恒（2026-11-30）

**新增**（`deepseek-v41-tp.*`）：`DeepSeekV41TensorSpec`、`DeepSeekV41RankTensorSlice`、
`DeepSeekV41RankWeightPlan`、`DeepSeekV41WeightByteSummary`、`nativeDeepSeekRankWeightPlan`、
`nativeDeepSeekWeightByteSummary`。

**规则**：
- sharded tensor 必须引用已声明轴、把该轴映射到真实维度且维度 extent 等于轴 extent；
  每 rank 切片按 `elementBytes × 其余维度乘积` 计算字节，并要求切片宽度对齐轴 `blockMultiple`；
- replicated tensor 每 rank 保留完整字节；
- 汇总检查 **字节守恒**（所有 rank 的 sharded 切片之和 == 全量 sharded 字节）、
  每 rank 总字节与最坏 rank（admission 相关）；不守恒即抛错，不会静默丢/重复计权重。

**实测**：`spec273-deepseek-tp-slices` **7/7 cases、201/201 assertions PASS**（degree 2/4/8 下
hidden [64,1024] FP16 切片 + LoRA 复制；每 rank 总字节、全量守恒、replicated 按 degree 计、
extent 不符/未声明轴/零元素大小/越界维度/block 不对齐均拒绝）。

**边界**：仍是纯计划层；per-rank ONNX artifact 生成、量化 scale/打包字节对账、与 assembler 的接线待 T20c 后续。

## 6. 第三切片：per-rank initializer 字节范围（2026-11-30）

**新增**（`deepseek-v41-tp.*`）：`DeepSeekV41InitializerSpec`（name/elementBits/dims/raw bytes/axis/dim）、
`DeepSeekV41InitializerSlice`（element 区间 + byteOffset/byteLength）、
`nativeDeepSeekRankInitializerSlices(parallel, degree, initializers)`。

**规则与限制**：
- 支持 4/8/16/32-bit 元素；4-bit 为每 byte 两值打包；`bytes.size()` 必须等于按 shape 计算的打包字节数，否则拒绝；
- 只支持**最外层维度**切片（连续单字节范围）；内层维度切片是 strided rows，当前明确拒绝而不是给出错误 range；
- 切片宽度必须对齐轴 `blockMultiple`（专家轴用 `expertParallel.shardMultiple`），字节边界必须整除 8；
- 同一 tensor 的 per-rank byte ranges 必须连续、不重叠、恰好覆盖整个 initializer；
- replicated tensor 每 rank 返回完整范围。

**实测**：`spec273-deepseek-tp-slices` **10/10 cases、246/246 assertions PASS**：
FP16 `[1024,64]`/degree4（每 rank 32,768 B、offset 连续 0/32K/64K/96K）、FP8 experts `[384,512]`/degree4
（96×512 B/rank）、FP4-packed `[1024,64]`/degree4（每 rank 8,192 B）、replicated 全量；
字节数不符/非法位宽/未声明轴/extent 不符/4-bit 奇数字节边界均拒绝。

**边界**：这是**initializer 字节范围计划**，尚未生成真实 per-rank ONNX（节点/initializer 裁剪、scale 张量打包、
与 assembler/export 的接线）——属 T20c 后续。

## 7. 第四切片：非最外层维度的 strided initializer 切片（2026-11-30）

**变更**：`DeepSeekV41InitializerSlice` 增加 `byteRanges` 列表；`nativeDeepSeekRankInitializerSlices`
现在支持**任意维度**的 shard：
- 外层维度（dim 0）：每个 rank 一个连续 range；
- 非最外层维度：外层索引 × 内层连续元素，每 rank 得到 `outerElements` 个 strided range
  （如 `[64,1024]` FP16 沿 hidden 切 4 rank → 64 个 512 B range/rank，offset = row*2048 + rank*512）；
- 字节边界、block 对齐、覆盖守恒（每 rank ranges 总字节与全量守恒）与 4-bit 打包的对齐检查保持；
- 专家轴同样走统一逻辑。

**实测**：`spec273-deepseek-tp-slices` **11/11 cases、776/776 assertions PASS**——dim0 单 range、
dim1 64 个 strided range 的 offset/length/覆盖、4-bit 内层奇数字节边界拒绝。

**仍缺**：真实 per-rank ONNX artifact 生成与 assembler 接线（T20c 验收）。
