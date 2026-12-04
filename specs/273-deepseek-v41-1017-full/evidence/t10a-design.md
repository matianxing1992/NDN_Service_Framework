# Spec 273 · T10a 多发布实现设计（调用链级）

> 基线 `spec273` @ `bc42d478`。本文件是 T10a（C11 多发布）的实现级设计，供编码与测试直接使用；
> 当时的契约约束见 [C11](../contracts/deepseek-v41-full.md) 与 [原全量计划](../../../results/spec273-canonical/scope-before-local-toy/plan.md) 链 A。P0 决策 D2（wire/schema）待批准，
> 本文件先冻结“单 part 逐字节等同 272、meta 最后提交”的兼容策略。

## 1. 现有调用链（源码位置，已验证）

| 环节 | 入口 |
| --- | --- |
| 发布编排 | `examples/DI_NativeRequester.cpp` → `nativePublishStoredPreparedModel`（`stored-model-preparation.hpp:33/42/48`） |
| 预发布几何检查 | `nativePreflightStoredModelPublication`（`stored-model-repository.hpp` 末段声明） |
| 单包发布 | `nativePublishStoredModel`（`stored-model-repository.hpp` friend 声明）→ `NativeStoredModelPublication` |
| 包/对象命名 | `nativeStoredModelObjectName`、`nativeStoredModelPackagePrefix`（`stored-model-repository.hpp`） |
| 目录加载 | `nativeLoadStoredModelCatalog`、`NativeStoredModelCatalog::objects()`（同上） |
| 持久化 | `nativeStoredModelRepositoryIo`、`nativeStorePreparedModelPublication`（`model-repository-publication.hpp:29/53`） |
| 对象键/AAD | `storedObjectKeyAssociatedData`（`model-object-keys.cpp:145` 起） |
| 重开 | `nativeOpenStoredPreparedModel`（`stored-model-preparation.hpp:68`） |
| catalog publication 段 | `NativeRequestCatalog::load`（`NativeRequestCatalog.cpp`，284 行附近已出现 `nativePreflightStoredModelPublication` 调用） |
| Ops 投影 | `Experiments/prepare-native-deployment.py`、`ops/deployment_config.py`（仅投影/编排） |

现状：一个 prepared model = **一个** `NativeStoredModelPublication`（root+index+objects），
catalog/prepared 引用单一 root；对象键表 v1（`ndnsf-di-model-object-keys-v1`）不区分 part。

## 2. 目标数据结构（新增/扩展）

### 2.1 `NativeStoredModelPart`（new，`stored-model-repository.hpp`）

```
struct NativeStoredModelPart {
  std::string partId;                 // "0"=meta, "1"..N=weight parts；稳定十进制
  ndn::Name    root;                  // 该 part 的 publication root（真实 Producer 前缀）
  ndn::Name    manifestName;          // 该 part 的 manifest/index 名
  std::string  rootWireDigest;        // sha256:...（root wire 身份）
  std::string  catalogDigest;         // 该 part 覆盖的张量/对象摘要
  std::uint64_t materialBytes = 0;    // 计入 96.48 GB 预算
  std::uint64_t objectCount = 0;      // ≤4096
  std::uint64_t segmentBytes = 0;     // ≤64 MiB
  std::vector<std::string> covers;    // 逻辑张量/层/角色区间（覆盖对账）
};
```

### 2.2 `NativeStoredModelManifest`（new，meta part 的载荷）

```
struct NativeStoredModelManifest {
  std::string schema;          // "ndnsf-di-publication-manifest-v1"
  std::string modelDigest;     // 与 272 相同的逻辑模型身份（source/graph/initializer）
  std::string canonicalGraphDigest;
  std::string initializerDigest;
  std::string modelKey;
  std::vector<NativeStoredModelPart> parts;  // partId 1..N；meta 自身不列入
  std::uint64_t totalMaterialBytes;
  std::uint64_t totalObjectCount;
  std::string partsCoverageDigest;           // covers 并集的排序摘要（覆盖对账）
};
```

### 2.3 扩展 `NativeStoredModelPublication`

新增字段（保持旧字段语义）：`std::vector<NativeStoredModelPart> parts; bool manifestCommitted;`
单 part 时 `parts.size()==1` 且 `parts[0].root == handle.publication().root()`，保证 v1 等价。

### 2.4 扩展 `NativeStoredModelHandle`（`stored-model-capability.hpp`）

v2 句柄绑定：`metaRoot` + `parts[]`（各自私有 key 的受限索引）+ `manifestDigest`。
source-free 重开只读 manifest，按请求所需 role/assignment 拉取对应 part，不展开全部。

## 3. 逐文件改动

| # | 文件 | 新增/修改 | 不变量与失败语义 |
| --- | --- | --- | --- |
| 1 | `stored-model-repository.hpp/.cpp` | `NativeStoredModelPart`/`NativeStoredModelManifest`；`nativePublishStoredModelPart(...)`、`nativeCommitStoredModelManifest(...)`、`nativeLoadStoredModelManifest(...)`；`nativePreflightStoredModelPublication` 增加 parts 几何检查 | 单 part 与 v1 字节等价；partId 唯一、covers 不重叠且并集=全模型；预算超限在**创建 root 前**拒绝 |
| 2 | `stored-model-preparation.hpp/.cpp` | `nativePublishStoredPreparedModel` 增加多 part 重载：从 prepared handle 按 role/张量区间产出 `NativeStoredModelInput` 流；`nativeOpenStoredPreparedModel` 增加 manifest-first 读取与按需 part 拉取 | meta 未提交前不可见；缺失/坏 part 明确 `DI_STORED_PART_*`；不读未分配 part |
| 3 | `model-repository-publication.hpp/.cpp` | `nativeStorePreparedModelPublication` 支持逐 part 持久化 + journal（续跑标记）；meta 最后写 | 崩溃恢复幂等；journal 记录 part 完成度；不把半成品当成功 |
| 4 | `model-object-keys.hpp/.cpp` | 对象键表 v2：`ndnsf-di-model-object-keys-v2`，AAD 增加 `partId` + `partRootDigest`；保留 v1 读取 | v1/v2 双读；v2 对象不能由 v1 AAD 解密（负例）；Provider 只拿本 assignment 的派生密钥 |
| 5 | `NativeRequestCatalog.cpp`（publication 段） | 区分 `logicalModelIdentity`（graph/facts，不变）与 `publicationGeometry`（parts）；candidate/prepared 引用 manifest；单 part 时按 v1 规范化 | 只换 part 几何不得改 source/graph 摘要；meta 覆盖校验；坏 manifest 拒绝 |
| 6 | `examples/DI_NativeRequester.cpp` | 发布编排：循环发 part（可并行）、journal 续跑、meta 最后提交；统计每 part MB/s/对象数 | 失败保留已完成 part 与 journal；重跑从断点继续；不重复提交 |
| 7 | `prepare-native-deployment.py` / `ops/deployment_config.py` | 投影允许 part 数量/预算字段；preflight 校验每 part ≤96.48 GB/4096 对象/64 MiB | Python 仅投影；协议/生命周期仍在 C++ |
| 8 | 测试 | 新增 `Spec273MultiPublication` 单元/集成 | 见 §5 |

## 4. 关键流程（伪代码）

```
publish(model):
  manifest = buildManifest(model)                 // 全量覆盖/covers/预算
  for part in manifest.parts:                     // 可并行（有界）
     if journal.done(part): continue
     NativeStoredModelPublication p = nativePublishStoredModelPart(part.inputs)
     journal.markDone(part, p.root, digests)      // 先持久化完成标记
  metaPublication = nativePublishStoredModelPart(manifest, partId=0)  // meta 最后
  handle = nativeCommitStoredModelManifest(metaPublication, manifest) // v2 句柄
  return handle

open(handle):
  manifest = nativeLoadStoredModelManifest(handle.metaRoot)  // 只读元数据
  needed = planner.neededParts(assignment)                   // 按 role/assignment
  for part in needed: nativeLoadStoredModelPart(part)        // Provider 只取所需
```

## 5. 测试矩阵

| 层 | 用例 |
| --- | --- |
| 单元 | part 契约（唯一/覆盖/预算）、manifest 编解码、v1/v2 AAD 双读与混用拒绝、preflight 超限在 root 前拒绝 |
| 集成（CPU，2 part） | 有界组件 11.86 GB 拆 2 重量 part + meta：发布→重启→按原名读回；wire 字节与单 part 场景对照；缺 part/坏 part/漏 meta 拒绝 |
| 故障注入 | part 之间崩溃后重启续跑（幂等、无重复对象）；meta 写失败后不暴露半成品；journal 损坏拒绝 |
| 兼容 | 272 v1 单 part 句柄继续可读；单 part 场景 catalog 规范化字节与旧版一致 |
| 全量（T13b） | 510.29 GB ≥6 part 冷发布 + 重启读回 + 对象/字节/吞吐表；`bootstrap_ms` 不动 |

## 6. 依赖与顺序

T10a（本设计+单元/集成基础设施）→ T10b（catalog/prepared 读取与 source-free 重开）→ T11（Repo 持久化/重启）
→ T12（对象键 v2/Provider 按 assignment 取）→ T13（Requester 编排/续跑）→ T13b（全量 6 part 冷发布）。

## 7. 待批准/待确认

- D2 wire/schema 需团队批准；本文档的字段名/版本号在批准前视为草案。
- 单 part 96.48 GB 上限的具体来源需在实现时用 `nativePreflightStoredModelPublication` 的现有 wire 上界复核。
- meta part 是否计入 4,096 对象/96.48 GB 预算：建议**计入对象数、不计入材料字节**（待 D2 决定并冻结）。
