# 审计回应 AUD-66872c2a-4bce-4ec6-9cc3-a99651e3d020（2026-11-30）

## 接受并已修的项

| 审计项 | 修复 | 证据 |
| --- | --- | --- |
| #5 host 同 inode 不同范围返回旧地址、每次 acquire 重新哈希整文件 | 缓存命中同时核对 `(dev, ino, byteOffset, rangeBytes)`，不同范围拒绝（`another byte range`）；digest 仅在该 sealed 身份首次映射时流式计算一次 | `spec273-host-module` 6/6、607 断言 |
| #5 C14 gate 初值把 epoch 0 判 LATE、未提交 epoch 可空向量重写期望 | 引入 `hasEpoch`/`hasReleased`：epoch 0 合法；期望集一次写死后不可再声明（`EXPECT_DUPLICATE`）；release 水位仅在真正释放后生效 | `spec273-deepseek-carried-state` 15/15、116 断言 |
| （最小下一步）真实 Repo 上的多 part 窄闭环 | 既有真实 Repo 夹具上新增 `MultiPartPublicationSurvivesARealRepoRestart`：两 weight part+meta 经 `nativeStoredModelRepositoryIo` 发布，Repo 重启后 meta/part/对象按原名读回并逐字节一致 | `repo-persistent-api` **1/1、276 断言**；相邻两个重启用例 262/311 断言 |

## 接受但未完成（保持 IN_PROGRESS，不声称完成）

| 审计项 | 现状与下一步 |
| --- | --- |
| #1 C11 正常入口/多 part handle 派生/V2 授权 | 仍走单发布 `Runtime.cpp` 与 V1 Provider 导入；新测试直接持有 part handle，未验证 Requester 重启后仅凭 meta masterKey 打开各 part 索引。下一步把 v2 密封 handle、选中索引与精确对象授权接进同一生产链 |
| #2 C12 整计划 SUM 归属/rank 身份 | rank 投影仍以未声明的 `base` 作为 SUM unit，整 plan 校验会拒绝；未把 SUM 移到 rank 并把本 rank 贡献改 LOCAL_STEP；catalog 仍 degree>1 fail-closed；kernel_abi 未接 ORT session |
| #3 T42 capture 类型/形状/来源身份 | capture/比较器仅 tokens/logits/浮点状态数组，未表达 role/rank/epoch/dtype/shape/分片身份；未接 `multiturn-oracle` 真实参考 |
| #4 分区校验只查形状/预算 | 已加 manifest 数量/顺序/预算/对象数对账，但仍允许实际字节少于声明预算、未按对象身份证明覆盖；`stored-model-preparation` 实际打包路径未接 |
| #5 C14 coordinator 真实轮次接线 | gate 组件已修正，但 `NativeEpochCoordinator` 从 epoch 0 起的真实接入、部分消费/释放失败副作用未验证 |
| #6 流程：构建失败仍跑旧二进制/回归过宽 | 本轮所有构建 exit 0 后才执行；Repo 集成测试按目标单独运行并记录断言数；后续只跑受影响闭包 |

## 边界

本轮无 exact SIF 装载、GPU UUID/当次 job、官方完整模型资产、独立逐轮 capture 或全量冷暖结果；
真实多 part Repo 证据仅限本机集成夹具与合成对象，不等价于 11.86 GB 组件或全量发布。

## 追加修复（AUD-66872c2a #4，2026-11-30）

- 切分算术：余数分摊到前几个 part，`14/4` 不再被错误拒绝（[4,4,3,3]）。
- 新增 `nativeValidateStoredModelPartitionCoverage`：每 part 字节 == 对象字节和、对象唯一、并集覆盖全部
  sealed 对象，短填/交换/缺覆盖均拒绝。证据：`spec273-partition-plan` **6/6、69 断言**。
- 仍缺：与实际 `stored-model-preparation` 打包路径/编码预算接线。

## 追加修复（AUD-66872c2a #2 投影侧，2026-11-30）

- rank 投影：SUM 现在由最后一个已声明 rank unit 执行，本 rank 贡献为 LOCAL_STEP，其余为 REMOTE_STEP +
  RANK_PARTIAL 依赖；新增完整 `NativeExecutionPlan` v2 `validateSteps()` 通过断言（**6/6、92 断言**）。
- 仍缺：catalog 的 degree>1 采用、真实 per-rank artifact、worker CUDA 归约与 kernel_abi session 接线。

## 追加修复（AUD-66872c2a #1 局部，2026-11-30）

- journal 绑定完整 manifest 布局：schema v2 + `manifestDigest`；同 modelDigest 换布局不再跳过旧 part。
  证据：`spec273-multi-publication` **29/29、184 断言**。
- 仍缺：Requester 正常入口、v2 密封 handle 多 part 派生、V2 授权链与真实 11.86 GB 组件。

## 追加修复（AUD-66872c2a #3 部分，2026-11-30）

- capture v2 引入 `stateShapes`：每轮 state 集合/长度必须与声明一致；比较器 `requiredStateShapes` 要求
  双方长度等于 shape，两个同样截短的向量不再通过。证据：`spec273-oracle-compare` **7/7、71 断言**。
- 仍缺：role/rank/epoch/dtype 身份、`multiturn-oracle` 真实参考接入。

## 追加修复（AUD-66872c2a #1 handle v2，2026-11-30）

- 实现 C11 私有 handle v2：`parts[]`（partId/publication/part-level masterKey）、v1 内存降级为单隐式 part、
  sealed 信封携带 part keys、unsealed 导出拒绝 v2；多 part 发布返回完整 parts，真实 Repo 重启测试仅凭
  meta handle 打开各 part。证据：`spec273-multi-publication` **30/30、199 断言**；`repo-persistent-api`
  多 part 278 断言 + 既有单发布 262 断言。
- 仍缺：续跑场景的 part-key 持久化（当前保持 meta-only handle）、Requester `publish-stored`/`stored`
  正常入口、V2 授权链与 11.86 GB 组件。

## 追加修复（AUD-66872c2a #2 shared expert，2026-11-30）

- MoE 计划新增 `nativeValidateMoePartialContributions`：shared expert 在 reduction 中只计一次且只能由 egress
  rank 计数，每 rank 必须有 routed-expert 输出；证据：`spec273-deepseek-moe-plan` **3/3、81 断言**。
- 仍缺：真实 MoE lowering、CUDA partial-sum 与两 rank 参考。

## 追加修复（AUD-66872c2a #1 对象→part handle，2026-11-30）

- v2 handle 新增 `objectHandle(name)`：按 part publication 前缀选择 owning part 及其 key，未知对象 fail-closed。
  证据：`spec273-multi-publication` **30/30、208 断言**。
- 仍缺：Requester/Provider 实际调用该 helper、续跑 part-key 持久化、V2 授权链。

## 追加修复（AUD-66872c2a #1 handle/manifest 对账，2026-11-30）

- `nativeLoadStoredModelManifest` 现在把私有 v2 handle 的 parts 与认证 manifest 的 root/digest 对账，
  不一致 fail-closed。证据：`spec273-multi-publication` **30/30、211 断言**；真实 Repo 多 part 重启 278 断言。
- 仍缺：Requester/Provider 正常入口、续跑 part-key 持久化、V2 授权链。
