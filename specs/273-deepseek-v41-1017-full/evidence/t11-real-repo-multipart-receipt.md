# Spec 273 · T11 第二切片回执：真实 Repo 的两 part+meta 发布与重启读

> 分支 `spec273`。在既有真实 Repo 集成夹具（`repo-persistent-api`）上，用
> `nativeStoredModelRepositoryIo` 走认证 Repo 服务完成 C11 多发布，并在 Repo 重启（同一文件 store 重开）
> 后按原名读回 meta 与每个 weight part 的对象，逐字节比对。**仍不是** Requester/Provider 正常入口链路。

## 1. 改动

- 扩展 `runOwnerClientOriginalPacketRoundTrip(..., withMultiPart=false)`：可选地把两份 weight part
  （各含 `catalog`/`manifest` 对象）+ meta part 通过 `nativePublishStoredModelMultiPart` 发布到真实 Repo；
  记录 meta `NativeStoredModelHandle`、manifest、part publications 与重启前读取的每个对象 plaintext。
- 新增集成用例 `MultiPartPublicationSurvivesARealRepoRestart`：用同一 `FilesystemRepoStoreBackend` 重建
  `RepoCore`，构造只读 PacketIo，`nativeLoadStoredModelManifest` + 逐 part `nativeLoadStoredModelCatalog`/
  `nativeReadStoredModelObject` 读回，全部对象与重启前 plaintext 完全一致。

## 2. 实测

| 命令 | 结果 |
| --- | --- |
| `waf build --targets=repo-persistent-api` | exit 0 |
| `repo-persistent-api --run_test=DistributedRepoPersistentArtifactApi/OwnerClientCommits...` | 1/1、262 断言 |
| `.../RepeatedOriginalPacketCommitsKeepLargeManifestRepliesAlive` | 1/1、311 断言 |
| `.../MultiPartPublicationSurvivesARealRepoRestart` | **1/1、276 断言 PASS** |

覆盖：两 part+meta 发布、Repo 重启后 meta manifest 2 parts + modelDigest 一致、每 part catalog/对象按原名读回、
4 个对象 plaintext 与重启前逐字节相同。

## 3. 边界（未完成）

- 未走 Requester `publish-stored`/`stored` 正常入口、未验证 v2 密封 handle 的多 part masterKey 派生与
  重启后打开各 part 索引（当前 helper 直接持有 part handle）；
- 未验证 Selection/Provider 的真实 V2 授权链、缺 part/错 AAD 零写拒绝与旧 v1 兼容；
- journal 布局身份（同 modelDigest 换布局）与对象覆盖不足仍未关闭（审计 #1/#4）。

## 4. 回归（实跑）

`spec272-deepseek-catalog` 211/211、execution 1769/1769、stored-model 3629/3629、whole-region 2447/2447、
split 16/155；spec273 全部目标通过；真实 Repo 3 个重启用例 262/311/276 断言通过。

## 追加：错误 part key 的零接受（2026-11-30）

真实 Repo 重启测试增加负例：对每个 part 对象，把 part handle 的 masterKey 翻转一位后
`nativeReadStoredModelObject` 必须失败——证明对象 AAD/密钥与所属 part 绑定在真实 Repo 读回路径上生效。
测试断言数由 276 增至 **282**（1/1 用例通过）。

## 追加：v2 多 part 对象索引（Requester 侧原语，2026-11-30）

**新增**：`NativeStoredModelMultiObjectIndex::build(model, io)`：
- 加载每个 part 的 catalog（v1 handle 视为单 part），按**对象名**建立唯一索引；
- 拒绝两 part 发布同名对象、拒绝 part 属于另一模型、拒绝没有对象的模型；
- `lookup(name)`/`read(name, io)` 直接选中 owning part 的 handle 与 catalog 读取，无需调用方猜测 part。

**实测**：`spec273-multi-publication` **32 用例/263 断言**——两 part 4 对象按名读回正确、未知对象拒绝、
v1 单 part 索引、重复对象名拒绝；`spec273` profile **128/128**。

**仍缺**：把该索引接入 Requester/Provider 正常选择与 V2 对象授权链；真实 Repo 服务进程证据。

## 追加：对象索引→选中 part 的请求解析（T12 切片，2026-11-30）

**新增**：`nativeResolveModelIndexSelection(index, requestedNames, selectedPartIds)`：
- 每个请求对象必须存在于索引且属于**已选 part**；请求未选 part 的对象直接失败（不读取未选 part）；
- 校验 selected parts 非空/唯一/属于该模型，请求对象不重复；返回按请求顺序的 name→partId 解析结果。

**实测**：`spec273-multi-publication` **32 用例/272 断言**——选中 part 1 的对象解析成功、请求 part 2 对象被拒、
空/未知/重复选择、重复请求均拒绝；`spec273` profile **128/128**。

**仍缺**：把解析结果接入 Provider 的 V2 对象授权（lease/AAD）与真实 Selection 链路。

## 追加：角色→part→对象解析（T12 切片，2026-11-30）

**新增**：
- `nativeSelectedPartIdsForRoles(manifest, roles)`：按 manifest 的 `covers` 把 assignment roles 解析为 part ids；
  未被任何 part 覆盖的角色 fail-closed；
- `nativeResolveModelIndexSelectionForRoles(index, requested, manifest, roles)`：先由角色选 part，再解析对象，
  请求未选 part 的对象被拒。

**实测**：`spec273-multi-publication` **32 用例/281 断言**——单角色→part1、双角色→两 part、未知角色/空角色拒绝、
按角色解析 part2 对象成功而 part1 对象被拒；`spec273` profile **128/128**。

**仍缺**：Provider V2 lease/AAD 实际绑定与真实 Selection 链路。

## 追加：Provider V2 对象表与 lease 绑定（T12 切片，2026-11-30）

**新增**：
- `nativeBuildModelObjectKeyIndexV2(index, manifest)`：由多 part 索引 + manifest 构造 Provider V2 对象表
  （每个对象→owning part/root digest，part→root digest），并通过 V2 表校验；
- `nativeAddIndexSelectionToLease(index, selection, lease)`：把已解析对象及其 part 派生 key 加入**已绑定
  assignment** 的 lease；新增对象超出 assignment 由 lease fail-closed 拒绝。

**实测**：`spec273-multi-publication` **32 用例/290 断言**——V2 表大小/digest 正确、绑定到 stage0 的 lease
只含 part1 对象与 segment、part2 对象不在 lease，stage1 选择加入 stage0 lease 被拒；`spec273` profile **128/128**。

**仍缺**：真实 Selection/Provider 生产调用链、lease 的 `open()` 解密与真实 Repo 读取、11.86 GB 组件。

## 追加：assignment-bound lease 的对象解密（T12 切片，2026-11-30）

在 stage0 绑定的 lease 中加入一个属于其 assignment 的新封存对象（part key 派生）：
- `lease.open(name, ciphertext)` 在**不提供 master capability** 的情况下解出正确明文；
- 翻转密文一位被拒；用另一 part 的对象名 open 被拒（未在 assignment）。
证据：`spec273-multi-publication` **32 用例/292 断言**；`spec273` profile 128/128。

仍缺：真实 Selection/Provider 生产调用链与真实 Repo 读取。

## 追加：真实 Repo 上的多 part 索引 + V2 表 + assignment lease（T12 切片，2026-11-30）

真实 Repo 重启测试扩展：
- 由 meta handle + 重启后 Repo Io 构造 `NativeStoredModelMultiObjectIndex` 与 Provider V2 对象表；
- 以角色 `"/deepseek/spec273/pipeline/stage/0"` 绑定 assignment lease，只解析/加入 part1 对象并 finalize；
- 对 part1 每个对象：`lease.contains` 为真，`objectIndex.read` 从真实 Repo 读出的明文与发布前读取逐字节一致。

证据：`repo-persistent-api/MultiPartPublicationSurvivesARealRepoRestart` **1 用例/289 断言**；既有 OwnerClient 单发布 262 断言仍通过。
仍缺：真实 Selection/Provider 生产调用链、11.86 GB 组件。

## 追加：缺 part 包时真实 Repo 读失败且零写（2026-11-30）

新增 `MissingPartPacketFailsWithoutWriting`：
- 真实 Repo 重启后，从 part1 的一个对象删除其已持久化的 segment 包（按原 wire 精确匹配并删除全部副本）；
- 再次重建 RepoCore + 对象索引：`index.read(name)` 失败；失败前后 store 文件数不变（读路径零写）。

证据：`repo-persistent-api/MissingPartPacketFailsWithoutWriting` **1 用例/270 断言**；
`MultiPartPublicationSurvivesARealRepoRestart` 289 断言、`OwnerClient...` 262 断言仍通过。

## 追加：未选 part 零读取证据（2026-11-30）

真实 Repo 测试中记录 `io.fetch` 的每个 URI：只读 stage0（part1）对象后，断言没有任何 URI 含 `/part-2/`，
即未选 part 不被读取。证据：`repo-persistent-api/MultiPartPublicationSurvivesARealRepoRestart`
**1 用例/292 断言**。

## 追加：多 part 索引共享 catalog（AUD-21f1b3fa #2 质量修复，2026-11-30）

`NativeStoredModelMultiObjectIndex` 改为每个 part 只持有一份 `Part{partId,handle,catalog}`（`shared_ptr`），
每个对象条目只记录 `{part, objectId}`，避免按对象复制完整 catalog 导致的 O(part objects²) 内存；
`parts()` 暴露共享 part 视图，新增断言同一 part 的两个条目共享同一 catalog 对象、不同 part 不同。
测试：`spec273-multi-publication` **33 用例/306 断言**；`spec273` profile 142/142。

边界：Runtime 仍未接 C11 分阶段读取（meta→选中索引→对象），索引内存优化不等于契约接线完成。

## 追加：C11 分阶段读取 API（meta → 仅选中 part）（AUD-21f1b3fa #2，2026-11-30）

新增：
- `nativeExpandSelectedModelParts(model, io, selectedPartIds)`：先读 meta manifest 认证 part 列表，再**只**打开 selected
  part 的 catalog；选中 part 的 root/digest/modelDigest 必须与 manifest 一致；未选 part 永不打开；
- `nativeReadSelectedModelObject(views, name, io)`：只在已展开的选中 part 中按对象名读取，未选/未知对象拒绝。

测试 `StagedOpenExpandsOnlyTheSelectedParts`（真实 Repo Io 轨迹）：两 part 模型只选 part1 时，
fetch 轨迹不含 `/part-2/`；part1 对象读回正确；未选对象读取被拒；空/重复/未知 part 选择被拒。
`spec273-multi-publication` **34 用例/325 断言**；`spec273` profile **143/143**。

修复过程中发现并修正 `nativeExpandSelectedModelParts` 对 `partReferences()` 临时返回值取指针的悬垂引用缺陷
（改为按值保存）。

边界：Runtime 仍未调用该 API（仍走 V1 `business-root`/`catalog-*` 单发布开模型），Provider 准入后对象读取未接。

## 追加：真实 Repo 服务启动路径勘察（2026-11-30，本机）

本轮尝试在本机建立真实 Repo 服务进程，边界如下：

- 本机 NFD 24.07 可启动（`/usr/local/etc/ndn/nfd.conf`，Unix socket `/run/nfd/nfd.sock` 正常）；
- `DistributedRepoServer` 没有 permissive/测试模式，必需
  `--provider-identity/--authority-identity/--trust-schema`、控制器证书（`NDNSF_CONTROLLER_CERT_FILE`）与
  完整 PIB/证书链；本机没有现成部署凭据，需从部署 preset 重新生成；
- 轻量 `NDNSF_RepoPacketServer` 只**服务已存在**的 store（`No committed original Data packets`），不提供写入路径；
- 维护的跨进程重启验收 `tests/minindn/run_spec241_namespace_restart.py` 要求 root+MiniNDN、两个显式 Producer，
  并强制 installed/build 二进制 SHA256 一致；本机 installed 前缀与当前 build 不一致，不能直接复用；
- 因此真实服务重启与按名读取仍需：从部署 preset 生成凭据并起 NFD/Repo，或用 MiniNDN 运行上述验收脚本。
  本轮没有真实服务发布/重启证据，不能外推 T11/T12/T13 的服务边界。
