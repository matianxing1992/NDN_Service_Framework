# Spec 273 · T10a 第一切片回执：Multi-publication manifest 契约

> 分支 `spec273` @ `bc42d478`。本轮实现 T10a 的**纯 manifest 层**（不涉及 Repo 写入与运行时编排），
> 作为多发布协议的可验证基础。T10a 整体仍未完成（缺 part 发布/meta 提交/journal/集成）。

## 1. 改动

| 文件 | 变更 | 说明 |
| --- | --- | --- |
| `NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-manifest.hpp`（新增） | `NativeStoredModelPart`、`NativeStoredModelManifest`、`StoredModelManifestError`、预算常量（96.48 GB 材料/4096 对象/64 MiB bundle）；API：encode/decode/digest/validate/partsForRole | 与 plan §3 链 A 的 C11 一致；meta 为 partId 0，权重 part 为 1..N，**meta 不列入 parts** |
| `.../stored-model-manifest.cpp`（新增） | canonical JSON 编解码（复用 `NativeCanonicalJson` + `nativePlanningDigest`）；严格校验：digest 格式、连续十进制 partId、covers 非空且全局不重叠、part 预算、未知字段/超大输入/坏 JSON 拒绝；`nativeStoredModelPartsForRole` 按 `role:<name>`/裸名匹配 | 失败一律 `DI_STORED_MANIFEST_*` 显式错误 |
| `tests/unit-tests/spec273-multi-publication.t.cpp`（新增） | 8 用例/35 断言 | round-trip + 稳定性、partId 负例、covers 重叠/空、预算负例、digest/modelKey/空 parts、decode 未知字段/超大/坏 JSON、role→part 选择、单 part 显式化 |
| `tests/wscript` | 新 target `spec273-multi-publication`（`tests/main.cpp` + 上述用例） | 独立可执行，不入安装 |
| `tests/check-profiles.json` | `sourceComponents["tests/unit-tests/spec273-multi-publication.t.cpp"] = "di"` | 组件声明，否则构建期 `TEST_SOURCE_COMPONENT_UNDECLARED` |

## 2. 构建与测试（实跑）

| 命令 | 结果 |
| --- | --- |
| `waf build --targets=ndnsf-distributed-inference,spec273-multi-publication` | **exit 0**（59.6 s；含 DI 库重链） |
| `LD_LIBRARY_PATH=build ./build/spec273-multi-publication` | **8/8 cases、35/35 assertions PASS** |

## 3. 回归（实跑）

| 检查 | 结果 |
| --- | --- |
| `spec272-whole-region-stateful` | 8 cases、**2447/2447 assertions PASS** |
| `model-contracts --run_test=Spec220OnnxReference` | 13 cases、**687/687 assertions PASS** |

**发现的既有构建问题（已修，非本切片引入）**：`build/model-contracts` 是 18:18 的旧二进制，
链接的是 Spec271 合并前的 Wan adapter ABI（`lowerNormalizedProjection` 6 参），而当前源码库为 7 参
（`bc42d478` 带来），运行报 `undefined symbol`。重建 `model-contracts` 后 687/687 通过；
后续若其它旧二进制（如 `integration-tests`）出现同类问题，按需重建对应 target，不改源码。

## 4. 语义要点（实现时已固化）

- **单 part 兼容**：单份 manifest 的 `parts.size()==1` 且 partId="1"，不改变 272 v1 语义；encode 规范化。
- **meta 最后**：manifest 只列权重 part；meta 自身通过其 `metaRootWireDigest` 绑定，避免“meta 未提交即可见”。
- **覆盖对账**：covers 全局不重叠（同一切片只能由一份 part 声明），`partsForRole` 只返回该 role 需要的 part，
  供 T12 的 assignment-scoped 读取。
- **预算**：单 part 材料 ≤96.48 GB、对象 ≤4096、bundle ≤64 MiB，均在创建 root 之前校验（后续接入
  `nativePreflightStoredModelPublication`）。

## 5. T10a 剩余（下一轮）

1. `stored-model-repository.*`：part 发布/`nativeCommitStoredModelManifest`/manifest 读取；
2. `stored-model-preparation.*`：多 part 重载、material 流分区、source-free 重开 manifest-first；
3. `model-repository-publication.*`：逐 part 持久化 + journal 续跑、meta-last；
4. `model-object-keys.*`：v2 AAD（partId/partRoot）与 v1 双读；
5. 集成测试：有界组件 11.86 GB 拆 2 part + meta，发布→重启→按名读回→缺 part/坏 part/续跑负例。

## 6. 第二轮切片（meta part 的发布与重开）

**新增**：`stored-model-multi-publication.hpp/.cpp`（`nativePublishStoredModelManifest` / `nativeLoadStoredModelManifest`），
并提供 `MemoryRepository` 测试替身（T11 用真实 Repo 重启验证）。

**关键设计修正**：manifest 不能在自身载荷里携带自己的 meta root wire digest（自引用循环）；
meta root 由私有 handle 的 `rootWireDigest` 绑定，manifest 只列权重 part。字段已从 schema 移除。

**对象约定**：meta part 复用既有 publication 机制，包含两个对象：`meta-catalog`（catalog）与
`manifest`（manifest 载荷，manifestId 与 object id 相同）。loader 要求恰好这两个对象，其它形状显式拒绝。

**实测**（`spec273-multi-publication`）：**11/11 cases、45/45 assertions PASS**，覆盖：
publish→load 往返（manifest 字节/digest 一致）、无效 manifest 在发布前拒绝且零提交、
单对象/三对象非 meta 形状被 loader 拒绝。

**回归**：`spec272-whole-region-stateful` 2447/2447；`model-contracts Spec220` 687/687；
`spec272-deepseek-catalog` 211/211。

**T10a 剩余**：`stored-model-repository/publication` 的逐 part 持久化与 journal 续跑、meta-last 提交、
对象键 v2、真实 2-part 集成（含重启读回与缺/坏 part 负例）。

## 7. 第三轮切片（对象键 v2：part 绑定）

**新增**：`NativeModelObjectPartBinding`、`NativeModelObjectKeyIndexV2`、
`nativeValidateModelObjectKeyIndexV2`、`nativeStoredModelObjectKeyAssociatedDataV2`（`model-object-keys.*`）。

**语义**：
- V2 表在 V1 之上为**每个 stored object** 绑定 owning part（`partId` + `partRootWireDigest`），
  并维护 `partId -> rootWireDigest`；校验要求绑定集合与 V1 对象集合完全一致、partId 为规范十进制（非 0）、
  digest 格式合法、绑定与 root 表一致——缺绑定/错 digest/非法 partId/`0` 均拒绝。
- AAD v2 在 v1 基础上加入 `part:{partId,rootWireDigest}`；同一对象换 part 会产生不同 AAD，
  防止对象密钥跨 part 重放。V1 API 与运行时路径未改（双读兼容）。

**实测**：`spec273-multi-publication` **13/13 cases、54/54 assertions PASS**（v2 校验正/负例、AAD v2 绑定与不同 part 产生不同 AAD）。

**回归**：`spec272-whole-region-stateful` 2447/2447；`model-contracts Spec220` 687/687；
`spec272-deepseek-stored-model` 3629/3629。

**T10a 剩余**：逐 part 持久化/journal 续跑 + meta-last 提交、真实 2-part 集成（T11/T13）。

## 8. 第四轮切片（逐 part 持久化 journal + meta-last）

**新增**：`NativeStoredModelMultiPublicationJournal`（`stored-model-multi-publication.*`），
文件 `ndnsf-di-multi-publication-journal-v1`：
- 绑定一个 manifest/modelDigest；`record(partId, publication)` 只接受 manifest 声明的 part、
  校验 `objectCount` 与声明一致、拒绝重复/未声明 part，每次 record 后原子落盘（tmp + rename、0600）；
- `readyForMeta()` 要求全部权重 part 已记录；`commitMeta()` 在此之前拒绝（`DI_STORED_JOURNAL_META_EARLY`），
  重复提交不同 meta 拒绝、相同 meta 幂等；
- `open()` 支持**续跑**：读取已有 journal、校验 schema/modelDigest/part 连续/对象数/meta-last；
  外来模型、损坏 JSON、提前 meta 全部拒绝且不静默重置。

**实测**：`spec273-multi-publication` **15/15 cases、78/78 assertions PASS**（续跑、重复/未声明 part、
meta-early 拒绝、外来 modelDigest、损坏 journal、meta 幂等与重开）。

**回归**：`spec272-whole-region-stateful` 2447/2447；`model-contracts Spec220` 687/687；
`spec272-deepseek-stored-model` 3629/3629。

**T10a 剩余**：把 journal 接入真实发布编排（`stored-model-preparation`/Requester 循环发 part）、
Repo 重启读回与缺/坏 part 负例（T11/T13）。

## 9. 第五轮切片（多 part 发布编排：续跑 + meta-last）

**新增**：`nativePublishStoredModelMultiPart` + `NativeStoredModelMultiPublicationResult`：
- 打开/续跑 journal；按 manifest 顺序发布未记录的权重 part（已记录的**跳过**），校验 `objectCount` 与声明一致；
- 全部 part 就绪后才发布 meta part，并 `commitMeta(handle)`；失败时 journal 保留已完成 part 供续跑，
  不返回任何 meta handle；
- journal 已提交 meta 时拒绝静默重跑（`DI_STORED_MULTI_PUBLICATION_META_COMMITTED`）。

**实测**：`spec273-multi-publication` **17/17 cases、96/96 assertions PASS**：
- 首轮 part 2 失败 → journal 只含 part 1、无 meta；第二轮只重发 part 2（发布回调仅被调用 1 次）并完成；
- 完成后 meta handle 可经生产读取器重开 manifest（字节一致）、journal 记录 meta 与 2 个 part；
- 已提交 meta 的 journal 再次运行被拒绝；声明 objectCount 与实际不符的 part 在记录前拒绝且 journal 仍为空。

**回归**：`spec272-whole-region-stateful` 2447/2447；`model-contracts Spec220` 687/687；
`spec272-deepseek-stored-model` 3629/3629。

**T10a 剩余**：把真实 prepared-model 材料按 part 分区并接入该编排（依赖 T20c per-rank lowering）；
Repo 重启读回与缺/坏 part 端到端负例（T11/T13）。

## 10. 第六轮切片（磁盘 store 重启读回，T11 雏形）

**测试替身**：`DiskRepository`（测试内，确定性文件名 = 规范化 Name URI 的百分号编码）：
commit 写文件并校验同名 wire 不可变，fetch 只从磁盘读——**新实例无内存索引**，因此能暴露只存在于
进程内的数据；`removeWire` 用于缺失负例。

**实测**：`spec273-multi-publication` **19/19 cases、112/112 assertions PASS**：
- 2 part + meta 经 `nativePublishStoredModelMultiPart` 发布到磁盘 store；**全新 DiskRepository 实例**
  重开 meta handle → manifest 字节/digest 一致，journal 仍为 committed 且含 2 part，part 目录可读；
- 删除 part 2 的某个对象 wire 后，新实例上该对象读取显式失败（`nativeReadStoredModelObject` 抛错），
  而 meta manifest 仍可独立读取——半成品不会被静默补齐。

**边界**：这是“磁盘 packet store + 新实例”的 Repo 重启模拟（与 272 C6 同一方法），不是真实 Repo 服务；
真实 Repo 路径（`nativeStoredModelRepositoryIo`/`nativeStorePreparedModelPublication`）的端到端仍在 T11。

**回归**：`spec272-whole-region-stateful` 2447/2447；`model-contracts Spec220` 687/687；
`spec272-deepseek-stored-model` 3629/3629。

## T10a/T11 状况

- T10a 的协议/编排层已完成到“可对任意 part 发布回调使用”的程度；真实 material 分区依赖 T20c（P2）。
- T11 的磁盘重启读回已有测试证据；真实 Repo 服务路径与缺/坏 part 的运维级负例待 T11 正式批次。

## 追加：journal 绑定完整 manifest 布局（2026-11-30）

审计指出同 `modelDigest` 换布局且对象数相同时会跳过旧 part 并复用旧 root。修复：
- journal schema 升级为 `ndnsf-di-multi-publication-journal-v2`，新增 `manifestDigest`
  （`nativeStoredModelManifestDigest`，覆盖 parts/预算/covers 等完整布局）；
- `open()` 要求 `manifestDigest` 与当前 manifest 完全一致，否则 `DI_STORED_JOURNAL_MANIFEST`
  （another manifest layout），不再 resume 旧 receipts；
- 测试：记录两 part 后用**同 modelDigest、不同 part 布局**重开被拒；原布局重开仍保留两 part 且 readyForMeta。
  证据：`spec273-multi-publication` **29 用例/184 断言**。

**仍缺**：真实 Requester 入口、v2 密封 handle 与逐 part 索引打开（T11/T12 后续）。

## 追加：C11 私有 handle v2（parts + part keys）（2026-11-30）

按 C11 §3 实现 `NativeStoredModelHandle` v2：
- 新增 `NativeStoredModelPartReference{partId, publication, masterKey}` 与 `handle.parts`；
  `partReferences()` 对 v1 handle 在内存中降级为**一个隐式 part**（read-only 兼容）；
- `validate()` 校验 part id 数字/唯一、publication 合法、每 part masterKey 32B、part producer 与 meta 一致；
- sealed handle body 携带 parts 元数据与 hex part keys（只在私有信封内），unsealed 导出对 v2 handle 拒绝
  （必须走 sealed 信封）；v1 body 逐字节不变；
- `nativePublishStoredModelMultiPart` 在**本次运行发布全部 part** 时用回调 handle 填充 v2 parts；
  续跑（journal 已有 part、本进程无 part key）不伪造密钥，保持 meta-only handle（待 sealed part-key 持久化）。
- 真实 Repo 集成测试改为**仅用 meta handle 的 partReferences()** 打开每个 part，重启后逐字节一致。

**实测**：`spec273-multi-publication` **30 用例/199 断言**（parts/keys/sealed 往返/v1 降级/unsealed 拒绝）；
`repo-persistent-api` 多 part 重启 **278 断言**，既有 OwnerClient 单发布 262 断言仍通过。

## 追加：按对象选择 part handle（2026-11-30）

**新增**：`NativeStoredModelHandle::objectHandle(objectName)`：
- v2 handle 按各 part 的 publication prefix（`rootName.getPrefix(-1)`）选择拥有该对象的 part，返回该 part 的
  publication 引用 + part-level masterKey；v1 handle 返回自身；
- 无可匹配 part 时 fail-closed（不猜测默认 part）。
- 测试：两 part handle 中每个对象都解析到对应 part 的 key 并成功读取；未知对象拒绝。
  证据：`spec273-multi-publication` **30 用例/208 断言**。

**仍缺**：Requester/Provider 正常入口调用该 helper；续跑 part-key 持久化。

## 追加：v2 handle parts 与认证 manifest 对账（2026-11-30）

**新增**：`nativeLoadStoredModelManifest` 在解码后校验私有 handle 的 v2 parts：
- parts 数量必须等于 manifest parts；
- 每 part 的 `rootName`/`rootWireDigest` 必须与 manifest 声明一致；
- 不一致报 `DI_STORED_MANIFEST_HANDLE_PARTS`（fail-closed）；v1 handle（无 parts）保持原行为。

**实测**：`spec273-multi-publication` **30 用例/211 断言**——正确 handle 可重开 manifest；
错 digest/错 root 的 handle 被拒。真实 Repo 多 part 重启测试仍 **278 断言**通过。

## 追加：续跑 handle 预检与 handle 赋值修复（2026-11-30）

- 续跑在**任何新写入/meta 之前**要求每个已记录 part 提供保留 handle，并逐个执行 validate、journal
  root/digest 对账与**一次真实对象解密**；失败即 `RESUME_HANDLE_REQUIRED`/`PART_HANDLE`，不会提交不可读 meta。
- `NativeStoredModelHandle` 的 copy/move 赋值现在保留 `parts`；PartReference 析构 wipe part key。
- 证据：`spec273-multi-publication` **30 用例/221 断言**。
- 仍缺：meta 无 preparationState checkpoint、record 前中断的同名包密文复用、正常 Requester 入口。

## 追加：密封 handle 跨 store 实例的续跑与重开（2026-11-30）

新增测试 `SealedHandleReopensAcrossAFreshStoreAfterResume`（审计最小下一步的本地形态）：
1. 磁盘 store 上发布 part 1 后模拟中断（part 2 抛错），journal 仅记录 part 1；
2. 把 part 1 的私有 handle **密封导出**，在新 `DiskRepository` 实例上按同一文件 store 恢复；
3. 用保留 handle 续跑：只发布 part 2 并提交 meta；校验返回 handle 含两把 part key；
4. 再密封导出 meta handle，用**第三个** store 实例 + 正确保护密钥加载，凭 meta handle 的 parts 逐个打开
   part catalog 并读回 4 个对象（内容正确）；错误保护密钥加载被拒。

证据：`spec273-multi-publication` **31 用例/237 断言**；`spec273` profile **127/127**。
仍缺：真实独立 Repo 服务进程重启、11.86 GB 组件、Requester/Provider 正常入口与 V2 授权链。

## 追加：meta 已提交但 handle 未导出时可恢复（2026-11-30）

- `nativePublishStoredModelMultiPart` 新增 `metaPreparationState`：当 journal 已提交 meta 时，只要提供该锁定
  preparation state 与全部 part 保留 handle，就能在不重发布、不换 key 的情况下恢复同一私有 handle；
  缺 state / state 文件不存在 / 与 journal 记录不符均 fail-closed。
- 配合 `requireCommitted` 的磁盘 store 夹具（校验已提交 packet 的 wire 大小与 digest），在
  `SealedHandleReopensAcrossAFreshStoreAfterResume` 中验证：中断→续跑→meta 提交→再次调用恢复同一
  root/rootWireDigest/manifestDigest，且 publisher 调用次数为 0；随后仍可用密封 meta handle 在第三实例重开。
- 证据：`spec273-multi-publication` **31 用例/251 断言**；`spec273` profile **127/127**。

## 追加：meta 恢复的负例（2026-11-30）

恢复路径增加“错误保留 part key”负例：已提交 meta + 正确 meta state 时，若传入的 part handle key 与封存对象
不匹配，恢复在发布前失败，publisher 调用 0 次。证据：`spec273-multi-publication` **31 用例/254 断言**；
`spec273` profile **127/127**。

（meta state 属于另一 publication 的负例本轮尝试后因其夹具需额外 checkpoint 语义而暂未保留，留待后续。）

## 追加：manifest 对齐 C11.1 字段（2026-11-30）

按合同 C11.1 重写 meta manifest 编解码（schema 仍 `ndnsf-di-publication-manifest-v1`）：
- 顶层字段：`schema/modelDigest/graphDigest/initializerDigest/sourceRevision/partCount/coverage/parts[]/manifestDigest`；
- `coverage = {objectCount, materialBytes, roles[], rankCoverage[], missing[]}`，由重量 parts 计算并校验一致；
- `parts[]`：`partId`(uint32)、`producer`(Name，须为 root 前缀)、`rootName`、`rootWireDigest`、
  `materialBytes`、`objectCount`、`bundleObjectMaxBytes`、`coverageDigest`、
  `area={roleIds[], rankRanges[], layerBegin, layerEnd, objectIdRanges[]}`；
- `partCount = 1 + N`，meta part 不列入 parts；`manifestDigest` 是对除自身外字段的 `nativePlanningDigest`，
  解码时重算并拒绝不一致；
- meta 对象 id 改为 `publication-manifest`（catalog id 仍 `meta-catalog`）。

**实测**：`spec273-multi-publication` **32 用例/292 断言**、`spec273-partition-plan` 6/72、
真实 Repo 三用例 292/270/262 断言、`spec273` profile **128/128**。

**仍缺**：与 272 既有 manifest 的持久化兼容迁移（当前该分支无外部消费者）；C11.1 rankCoverage/layer 范围
目前编码为空/0（无数据来源）；`User::openStoredModel` 正常入口仍未使用 V2 manifest。
