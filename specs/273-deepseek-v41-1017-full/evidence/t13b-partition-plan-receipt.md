# Spec 273 · T13b 第一切片回执：多 part 发布字节计划

> 分支 `spec273`。实现 C11 发布前的纯字节计划：按冻结单 part 材料上限切分全量字节，
> 保证每 part 不超限、总字节守恒、并验证几何要求的 part 数；尚未接入真实发布编排/Repo（T13b 后续）。

## 1. 改动

| 文件 | 变更 |
| --- | --- |
| `cpp/ndnsf-di/stored-model-partition.hpp/.cpp`（新增） | `NativeStoredModelPartitionPlan{totalBytes,maxPartBytes,partBytes}`、`nativePlanStoredModelPartition(totalBytes,maxPartBytes,minimumParts)`：part 数 `ceil(total/limit)`，均匀切分、余数在最后；不足 `minimumParts`、零字节/零上限/零最小数均拒绝 |
| `tests/unit-tests/spec273-partition-plan.t.cpp`（新增） | 3 用例/23 断言 |
| `tests/wscript`、`tests/check-profiles.json` | 新 target `spec273-partition-plan` 与 source component 登记 |

## 2. 实测

| 命令 | 结果 |
| --- | --- |
| `waf build --targets=ndnsf-distributed-inference,spec273-partition-plan` | exit 0 |
| `./build/spec273-partition-plan` | **3/3 cases、23/23 assertions PASS** |

覆盖：510.29 GB / 96.48 GB 上限 → ≥6 parts、每 part ≤ 上限、总和守恒、上限常量一致；
恰好一个上限 → 1 part；11.86 GB 组件 → 1 part；10/4 → [3,3,4]；不足最小 part 数/零值拒绝。

## 3. 边界（未完成）

- 只按字节切分，未含 codec/保护开销、对象粒度（单对象不可跨 part）、角色覆盖与 manifest 生成；
- 未接入发布编排、journal、Repo 或真实 wire；真实全量发布证据仍待 T13b/T41。

## 5. 第二切片：对象粒度分区（2026-11-30）

**新增**：`nativePlanStoredModelPartitionByObjects(objectBytes, maxPartBytes, minimumParts)`：
- 按 publication 顺序**连续贪心分组**，任何 sealed 对象不得跨 part；
- 单对象超过材料上限、空对象表、分组后 part 数低于几何要求均拒绝；
- 返回每 part 字节、每 part 对象数与对象总数。

**实测**：`spec273-partition-plan` **4/4 cases、50/50 assertions PASS**——6×90 GB 对象/96.48 GB 上限 →
6 parts（每 part 1 对象）；小对象 {10,20,30,40,50}/50 → [30,30,40,50]、对象数 [2,1,1,1]、总字节守恒；
超限对象/空表/不可达最小 part 数拒绝。

**仍缺**：codec/保护开销、角色覆盖、manifest 生成与真实发布编排（T13b 后续）。

## 6. 第三切片：对象分区 ↔ sealed manifest 对账（2026-11-30）

**新增**：`nativeValidateStoredModelPartitionAgainstManifest(plan, manifest)`：
- 发布分区必须与 manifest 的 parts **数量/顺序**一致；
- 每 part 实际字节不得超过 manifest 声明的 `materialBytes`；
- 若 manifest 声明 `objectCount`，则每 part 的对象数必须相等；
- 任何不一致在发布前 fail-closed。

**实测**：`spec273-partition-plan` **5/5 cases、55/55 assertions PASS**——匹配计划通过；
part 超预算、对象数不符、part 数缺失均拒绝。

**仍缺**：真实发布编排/Repo 与 codec 开销（T13/T13b 后续）。

## 7. 第四切片：切分算术修正 + 对象身份覆盖校验（2026-11-30）

**修正**：`nativePlanStoredModelPartition` 余数改为分摊到前几个 part，不再全部压到最后而拒绝可行输入
（`14/4` 现在得 [4,4,3,3]，此前末份 5 触发拒绝）。

**新增**：`nativeValidateStoredModelPartitionCoverage(plan, objectIdsByPart, objectBytes)`：
- 每 part 声明字节必须等于其对象字节之和（**短填拒绝**）；
- 任何对象不得出现在两个 part（重复/交换拒绝）；
- 并集必须恰好覆盖全部 sealed 对象（缺覆盖拒绝），未知对象无 sealed 字节即拒绝。

**实测**：`spec273-partition-plan` **6/6 cases、69/69 assertions PASS**——14/4 可行性、10/4 [4,3,3]、
短填/重复/缺覆盖/未知对象拒绝。

**仍缺**：与 `stored-model-preparation` 实际打包路径接线；manifest 预算与实际覆盖的最终对账仍待真实发布。

## 8. 第五切片：对象归属映射（等长交换拒绝）（2026-11-30）

**新增**：`nativeValidateStoredModelPartitionCoverage(..., expectedPartByObject)` 可选权威归属表：
- 提供时，每个对象必须属于声明的 part（1-based partId），等长对象跨 part 交换即使字节和/计数/唯一性都满足
  也会被拒绝；
- 归属表必须覆盖全部 sealed 对象；缺归属/错 part 均 fail-closed。
- 测试：swap {a,c}/{b,d} 在无归属表时可过、有归属表时拒绝；正确归属通过。`spec273-partition-plan`
  **6 用例/72 断言**。

**仍缺**：把归属/覆盖校验接入实际 `stored-model-preparation` 打包路径；C11 字段差异（#4 审计）未处理。

## 9. 第六切片：对象→part 放置规划（2026-11-30）

**新增**：`nativePlanStoredModelObjectParts(manifest, objects)`：
- 每个对象按自身 coverage 必须**恰好匹配一个** manifest part；歧义/未覆盖拒绝；
- objectId 唯一、bytes>0；每个 part 必须至少收到一个对象；part 实际字节 ≤ 声明 materialBytes；
- 结果用 `nativeValidateStoredModelPartitionCoverage`（含权威归属）复核，返回每 part 的对象 id 列表。

**实测**：`spec273-partition-plan` **7 用例/80 断言**——两 part 正确放置 [o1,o2]/[o3,o4]；歧义覆盖、未覆盖、
超预算、空 part、重复 id 均拒绝；`spec273` profile **136/136**。

**仍缺**：把该规划接入 `stored-model-preparation` 实际打包（需要真实对象→覆盖映射输入）。

## 10. 第七切片：放置校验进入多 part 发布入口（2026-11-30）

`nativePublishStoredModelMultiPart` 新增可选 `expectedObjects`：
- 在**打开 journal / 写 Repo 之前**调用 `nativePlanStoredModelObjectParts` 校验对象→part 放置、
  对象唯一/覆盖、每 part 预算，并要求每 part 对象数与 manifest 声明一致；
- 失败转换为 `DI_STORED_MULTI_PUBLICATION_OBJECTS`（StoredModelManifestError），且无任何发布/ journal 副作用。

**实测**：`spec273-multi-publication` **33 用例/300 断言**——匹配对象集发布成功（两 part，含 part key）；
歧义覆盖与缺对象在发布前拒绝，publisher 调用 0 次、journal 文件不存在。`spec273` profile **137/137**。

**仍缺**：production preparation 生成该对象→覆盖映射并调用此入口；真实 11.86 GB 负载。

## 11. 第八切片：part 预算与计划材料精确对账（AUD-21f1b3fa #3，2026-11-30）

`expectedObjects` 预检现在要求 manifest 每个 part 的 `materialBytes` **等于**该 part 计划对象的字节和
（不再把声明值当任意上界）；不等则在打开 journal/publisher 之前报
`DI_STORED_MULTI_PUBLICATION_OBJECTS`，publisher 0 次、journal 不存在。测试新增该负例。
证据：`spec273-multi-publication` **34 用例/328 断言**；`spec273` profile **143/143**。
