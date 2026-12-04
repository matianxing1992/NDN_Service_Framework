# Spec 273 · 1017 执行契约

当前 `IQ2_XXS` 交付使用 [C16](#c16-moe)。以下 C11–C15 与
2026-12-01 复核保留官方 FP8／FP4、Repo 多发布的历史候选及证据。

## 生产路径复核（2026-12-01）

全量模型可复用 Requester、受保护的 Repo 工件、固定角色 Selection、Provider C++ 生命周期和 ORT CUDA runner。当前仍缺全量生产工件与运行合同，Toy 的 FP32 rank 计划不能承接官方量化权重。

| 调用点 | 已修正的逻辑与全量剩余工作 |
| --- | --- |
| `NativeRequestCatalog` → `NativeCanonicalRolePreparer` → `NativeV3Placement` | 量化 DeepSeek 每个角色必须声明 CUDA，ABI 表进入 recipe 身份，放置校验保留 custom domain。仍需生成完整 checkpoint 的 canonical ONNX、分片和独立参考，并按真实权重校验源图、scale、轴与预算。`rank_source` 当前仅准入 FP32。 |
| `NativeExecutionPlanJson` → `NativeRunnerPreparation` → `OnnxRuntimeModelRunner` | 量化 Selection 要求 CUDA 和 DeepSeek custom domain。Provider 从候选镜像取得库的绝对路径和摘要，核验字节后由 ORT 注册并管理库生命周期。组合库源码可在一个 domain 注册 `EngramGather`、`FP8Gemm` 和 `FP4Gemm`。仍需将符合完整图的 CUDA 实现纳入同一镜像交付，并把既有 C15 覆盖、架构、driver 及 build 准入接到真实 Provider。现有 GEMM 输入是已编码数据及 scales，独立动态量化、官方 MoE、Sinkhorn、SWA sink 的 ORT 注册仍有缺口。 |
| `ProviderRoleWorker` → `NativeEpochCoordinator` | 当前 Toy rank 用主机 FP32 SUM。全量 C12 需要原生 CUDA 归约及对口的 dtype、rank 次序和终止语义。现有 Engram CUDA wrapper 把整张编码表作为设备输入，只把索引复制回主机做校验。C13 的 CPU 常驻 mmap、按行读入和有界设备传输尚未接到该路径。 |
| Tiger 制备与 `multiturn-oracle` | 当前这套独立请求入口只覆盖单节点 Toy，严格参考加载器使用 Toy schema。正式配置需要按每 stage 的已验证内存峰值生成单节点或多节点 placement，封存节点与设备归属。全量验收消费独立真实模型 token、logits 和状态参考，并用每节点本地时钟核对执行窗口。用户确认的 1 TB 项目存储用于持久工件规划，GPU 容量和作业临时空间仍按各自口径检查。 |

静态复核基线为 `23e3476c`。现存冻结输入包含官方推理源码与有界 cut-1 组件。官方推理配置声明 40 层、384 个 routed experts、每 token 选 6 个，以及目标层为 37–39 的三层 DSpark。生产导出还须明确 DSpark 的启用方式及覆盖范围。全量图、quantized TP／EP 工件和完整 CUDA 安装均无本轮资格证据。保留实际 GPU 运行与全量验收为待完成状态。

### CPU 与 GPU 全路径续审

基线 `93128f7d`。对照 `origin/KVCache@8027f6c6` 的 ORT runner 和证据入口，未找到 DeepSeek 的 Engram 或对应该资格张量采集的实现。以下区分官方 FP8／FP4 运行和显式导出的全量 CPU 对照。CPU 对照拥有独立的精度、图、工件摘要和参考身份。保持 C15 的官方量化执行合同。

| 调用段 | CPU 对照 | GPU 官方量化 |
| --- | --- | --- |
| 冻结 → 导出 → 受保护发布 → 重开 | 现有 cut-1 只证明可转换并验证局部权重。全量需按已冻结官方快照逐段转换为 CPU 支持的 ONNX，导出不同的工件身份。用流式外置权重及 C11 已有多发布入口控制工作集。按主存、临时空间和持久用量分别计峰值。 | canonical ONNX 必须携带实际 FP8／FP4、scale、状态端口及内核 ABI。现有 C11 能拆分并重开有界材料，官方全量 manifest 和逐角色选料仍缺。Tiger 的 source-cache 部署辅助脚本当前从单个 `canonicalWeights` 文件建立缓存，不能当作全量逐 rank Repo 读回的交付证据。 |
| `NativeRequestCatalog` → `NativeCanonicalRolePreparer` → Selection | CPU Offer 可以绑定普通 ONNX 角色，当前放置不会替 CPU 角色验证主存余量。完整 CPU 对照需在制备和部署时核对各节点的真实驻留峰值。 | 量化 catalog 的精确 CUDA 后端和角色资源现在在读取初始化器摘要或重开图元数据之前核对。物理 `rank_source` 仍只能承载 FP32，且 Planner 还会拒绝依赖未接线的 host-module／collective 扩展预算。 |
| `NativeProviderHandler` → `NativeEntryRunner` → ORT → `NativeEpochCoordinator` | 通过已验证 Named Data 交付输入；CPU child 在 streaming 路径持有状态，只向事务返回 opaque handle。独立 CPU `EngramGather` 可读其输入的编码表，现已安全检查行号与布局，尚需把真实全量表和受信主机模块生命周期接到推理图。 | 已认证 CALL 必须绑定 CUDA 库和实际设备；prefill 建立 state，decode 按 session／successor 复用 CUDA 状态。当前量化全量缺 CUDA SUM 入口及按行供数等正式执行路径。结束或取消仍由原 rank 生命周期释放状态。 |
| `sampleKvState` → 资格写入 → `multiturn-oracle` | BF16 和 FP16 带原 dtype 进入比较；离散值、形状、状态归属及容差保持严格。完整捕获故障仍明确失败。 | BF16 完整捕获使用已有大小门限、一次有界 D2H，避免逐元素发起 CUDA 复制。官方词表 129,280，若 prefill 导出完整多 token logits，现有 131,072 元素上限就会拒绝。全量验收需封存参与解码的最后时刻 logits 和状态有效区，配套独立参考及专用 schema。现有 Toy schema 继续只表达原工作负载。 |

顺序为先冻结可各自重建的 CPU 对照和 CUDA 官方工件，再核对 C11 读回、角色内存预算、实际执行图及参考覆盖。此次仅审源和静态类型，未启动任何推理、CUDA 构建或集群作业。

冻结官方 `inference_model.py::linear` 对 FP4 专家权重先调用 `act_quant` 生成 FP8 激活；`kernel_fetch.py::fp4_gemm` 以 `[N,K/2]` 权重按 K 轴解包，每 32 个 K 元素分别读 activation 和 weight 的 UE8M0 scale，用 FP32 分块累积并输出 BF16。原组件 `FP4Gemm` 接收两份 FP4 输入，保持其独立工件合同。新增 `ndnsf.deepseek::FP8FP4Linear` 按上述官方专家路径接收已量化激活。全量导出须将 FP4 专家的该算子、展平与还原绑定进 ABI 和 ONNX，还须接上动态激活量化。此算子与 Engram CUDA 修改仅完成源码核对，CUDA 工具链和数值尚未验收。

### 全量存储制备与量化参考续审

基线 `238913d4`。对照 `origin/KVCache@8027f6c6` 的旧 catalog 初始化器扫描和准备缓存。该分支有原始对象与 canonical 身份的独立判定，未包含 DeepSeek 的 graph inspection 分支以及官方 FP8 激活参考。当前 DeepSeek 在同一次源制备中复用 graph inspection 已计算出的 canonical initializer 摘要，仍单独核验原始对象 digest，仍核验封存 graph digest，stored 重开继续核对自身的封存元数据。

部署制备在读取全量资产前拒绝把分包发布 catalog 用于普通推理配置。Ops 在 `source-cache` 模式也提前拒绝该组合，原生 Requester 的分包工作仍由 `publish-stored` 执行，随后用独立 `stored` 推理配置和原有私有 handle。继续保留全部分包读回与 resume 合同。

CPU 的独立激活参考按冻结官方 `act_quant_kernel` 的 `amax >= 1e-4` 和 E4M3 最近偶数舍入修正，补上形状乘法上限和零、小激活、正负中点用例。GPU 的生产动态激活算子仍需按这些字节与形状合同接线。

项目当前 1000 GB 的容量与路线裁决见 [资源基线](../evidence/resource-baseline.md)。容量计算使用冻结索引及用户报告，未重新查询集群或运行推理。

> 本契约记录 Spec 273 的正式模型方案。本机 CPU + MiniNDN toy 切分推理见 [Spec 274](../../274-deepseek-v41-toy/spec.md) 与 [验收任务](../../274-deepseek-v41-toy/tasks.md)。
> 以下原文保留用于追溯全量模型、GPU 和存储容量方案。文中的验收条件适用于该历史提案。
>
> 写作基线：`Experimental@bc42d478`；模型冻结修订 `1bae0e1088993b9b82de08f59de5be5a34e42170`。
> 文中 `MUST` / `MUST NOT` 是准入条件；`EVIDENCE` 是该条通过所需的最小证据形态；
> `272-COMPAT` 给出与 272 的兼容或取代关系。未在源码确认处标注**待确认**并给出查验路径。

---

## C11 · 多发布（publication manifest / 有限子包）

**范围**：冻结首版 text AR 张量范围，按实际导出与逐份预算拆成一份 meta 和至少六份重量 `NativeStoredModelPublication`，上层按需展开；Repo 仍只存/取
原始 Named Data，不改 Repo wire、对象名或校验语义。

### C11.1 必须（MUST）

1. **manifest 是独立、不可变、Producer 拥有的 Data 对象。**
   - 对象 id 固定为 `publication-manifest`，位于 **meta part**（`partId=0`）的 publication 前缀下；
     schema 字符串 `ndnsf-di-publication-manifest-v1`；上限在实现时冻结（建议 64 KiB，不得依赖 4 KiB 的 receipt 信封上限）。
   - 字段（canonical JSON，键序由 `nativeCanonicalJson` 固定）：
     `schema`、`modelDigest`、`graphDigest`、`initializerDigest`、`sourceRevision`、`partCount`、
     `coverage`（`{objectCount, materialBytes, roles[], rankCoverage[], missing:[]}`）、
     `parts[]`、`manifestDigest`（对除自身外字段的 `nativePlanningDigest`）。
   - `parts[]` 每项：`partId`(uint32)、`producer`(Name)、`rootName`(Name)、`rootWireDigest`、
     `materialBytes`(uint64)、`objectCount`(uint32)、`bundleObjectMaxBytes`(uint64)、
     `coverageDigest`、`area`（`{roleIds[], rankRanges[], layerBegin, layerEnd, objectIdRanges[]}`）。
   - `partCount` 为总 part 数（`1+N`）。`parts[]` 仅列已提交的重量 part `1..N`，覆盖计数也只统计重量材料，
     不含 meta 自己的 root 名字或 wire digest。公开锚点和密封 handle 头绑定 meta root。
   - manifest 无密钥材料。Repo 存取被引用 Named Data 的原始 wire。
2. **单一公开锚点。** 请求/计划侧仍只携带一个 `NativeStoredModelReference`（272 结构不变），
   其 `rootName`/`rootWireDigest` 指向 **meta part** 的根；`partCount == 1` 时即 272 的单发布语义。
3. **私有 handle v2。** `NativeStoredModelHandle` 增加 `parts[]`（每项 `NativeStoredModelPartReference`
   与一份 part 级 `masterKey`），文件信封 schema 升为 `ndnsf-di-stored-model-handle-v2`；
   272 的 v1 handle 必须能在内存中降级为 `parts.size()==1` 继续打开（只读兼容）。
4. **发布顺序与提交语义。** 重量 parts（`partId>=1`）先各自提交并落 journal，**meta part 最后提交**；
   只有在 meta part 的 root 与 `publication-manifest` 均 durable 后，才允许导出 handle 文件。
   每一 part 复用 272 的 `NativeStoredModelPublication`/journal 语义（原 prefix、原密文、原摘要），
   outer journal 固定 split-plan digest、稳定对象名、密文和已提交 roots，续跑只补未完成的 part。
   v2 密封文件须给出可读写的大小与 part 数边界，沿用现有文件权限、原子导出和密钥清理语义。
5. **按需展开。** `User::openStoredModel` 只读取 meta part 的认证元数据。role proposal 确定后，
   Requester 在编码和发送 Selection 前读取选中重量 part 的认证 root 和完整有界加密索引元数据，
   供 `nativeBuildStoredModelObjectKeyIndex` 与 `nativeSelectModelObjectKeyDataNames` 解析。到这里仍无 weight bundle。
   Provider 只在 Selection 准入后读取本 assignment 的对象。缺 meta、选中 part 索引、对象本体分别在各自边界失败，
   未选中的重量 part 不在 warm open 的读集合内。
   在读取任何重量 part 前，认证 meta 中的模型摘要及私有 handle 的全部 root/Repo 绑定，并先验证完整选择集。
   角色选取和 v2 key index 只使用该次认证的 manifest 摘要。新发布的 part Producer 和 root 来自持久提交回执。
   canonical preparation 的 meta part 封存现有五个准备对象与 `publication-manifest`。meta 索引绑定 `catalog-<digest>` 和
   `publication-manifest`。准备阶段对账每个 part 的对象数、重量字节与 bundle 命名范围，Selection 再核对实际对象索引。
   缓存身份覆盖同一 handle 的全部 part root、Repo 和密钥摘要，重量对象的密钥可用性由选中 part 的实际读取验证。
6. **两层绑定。** 静态对象密文及 part 内索引沿用 `stored-model-capability.cpp` 的 AEAD/KDF，
   绑定加密前就能确定的 part-qualified Producer 对象名。请求对象密钥表 v2 的每个 recipient capsule AAD
   在已有 request/role/recipient/name 绑定上增加 `partId` 和已提交的 `partRootWireDigest`。
   `NativeStoredModelObjectKeyLease::open()` 用条目所属 part 绑定解封。Provider 只接收对象派生密钥。
   请求表独立执行 4 MiB、4,096 条上限。v1 仍按 v1 AAD 验证。
   v2 表的每行 `part` 带 `partId`、`rootName`、`rootWireDigest` 并参与 capsule AAD 和本地 cache identity。
   `partId=0` 对应认证的 meta root，只分配组装所需的 meta 对象。重量 part 的索引可包含其他角色的对象，
   所发密钥按当前角色的精确 payload 闭包，part 整体读取权限不来自对象密钥表。
7. **覆盖守恒。** `Σ parts.materialBytes` 与 `Σ parts.objectCount` 必须等于全量材料/对象；
   每个 `NativePreparedCanonicalPublication` 的 `materialPayloadIds` 必须恰好被一个 part 覆盖，
   不允许静默缺失，也不允许同一 payload 出现在两个 part。
8. **单份预算不放宽。** 每份 part 仍然 ≤ 272 的有效上限（wire 预算 `NATIVE_STORED_MODEL_MAX_PUBLICATION_BYTES`
   = 100,000,000,000 B 折算后的 96,482,371,704 B 材料、对象 `MAX_OBJECTS=4096`、
   `NativeCanonicalMaterialPublicationMaxBytes=64 MiB`、`NativeCanonicalMaterialBundleMaxBytes=1 MiB`）。
   **不得**通过调大 `NATIVE_STORED_MODEL_MAX_PUBLICATION_BYTES` 过关。
9. **发布是独立操作。** 发布预算由新的显式 publication 超时/会话控制，**不得**复用/放宽
   `limits.bootstrap_ms`（272 的冻结值 600,000 ms 继续约束准备/请求阶段）；完整文本执行材料的首次发布
   允许多会话、可续跑，每次会话有自有 deadline 与 receipt。

### C11.2 禁止（MUST NOT）

- 不新增 Repo 的 wire 枚举、消息或名字规则；不要求 Repo 解析 manifest；不把 DI 语义写进 Repo。
- 不在同一模型上重复使用旧名字承载变化内容（新 part 布局 = 新 publication 前缀 + 新 catalog digest）。
- 不允许"缺一份也能跑"：只要该角色 assignment 需要任一缺失/坏 part 的对象，必须 fail-closed，
  错误码 `DI_MODEL_OBJECT_PART_UNAVAILABLE`（或既有等价 `MODEL_REPO_*`），不得降级为部分执行。
- 不允许跨 Repo 分片（part 全部发布到同一 `RepoArtifactTarget`）；跨 Repo 是 273 的"不做"项。
- 不允许把 part 布局写进模型/图/量化身份（`modelDigest`/`graphDigest`/`initializerDigest` 不变）；
  part 布局属于 publication identity（`nativeCanonicalPublicationIdentity`），另行出 digest。

### C11.3 证据（EVIDENCE）

- 冷发布：有界组件两份重量 part + meta；全量至少六份重量 part + meta；每份 `NativeStoredModelPublication` receipt
  （`sourceBytes/wireBytes/packetGroups/objectCount`）与 manifest 的 `parts[]` 逐项对账。
- **重启读回**：Repo 进程 stop/start（新进程、同一持久 store）后按原名读回 meta 全部对象 +
  每 part root + 抽样对象；wire 逐字节相等（沿用 272 `evidence/repo-restart-and-launcher-receipt.md` 方法）。
- 负例：缺 part 根、part 摘要不匹配、对象落在错误 part、manifest 覆盖缺口、重复 payload、
  handle part 数与 manifest 不符、v2 表用 v1 AAD 解封——逐项拒绝且无后续计算。
- 吞吐表：每次会话的 part 数、每 part MB/s、并发组数、packet group、总 wall、续跑次数；
  `limits.bootstrap_ms` 保持 600000 的记录。

### C11.4 272-COMPAT

- `partCount==1` 时对象集合、对象名、`business-root`/catalog id、handle v1 语义、catalog
  `schema=ndnsf-di-native-request-catalog-v1` **全部逐字节不变**；272 的 stored-model 回执、
  fixtures 与已发布产物可以直接打开。
- `sourceFreeConfiguration` 保留 `publication` 段。canonical v2 使用
  `publication.stored_part_material_bytes` 冻结单份重量预算，拆分布局摘要绑定同一发布的所有重量 part 名。
  认证 manifest 记录确切的 part 计数、对象范围和重量 roots。meta root 和 manifest 最终身份由发布完成后的
  公开引用与私有 handle 绑定。
- 取代关系：**C11 取代** 272 合同 §5"单 handle 不扩大限额"的**实施边界**，但**保留**其结论
  （单份发布限额继续适用，完整模型由一个 aggregate handle 引用多份原始发布）。

---

## C12 · 角色设备集、rank 与集合通信（TP/EP）

**范围**：把"一个逻辑角色 = 一个 Provider = 一张卡"扩展为"一个逻辑阶段 = N 个执行单元（rank）"，
每个单元仍是一个 V3 role、一个 Provider、一张独占设备；dense/attention 用 TP，MoE 用 EP（partial-sum）。

### C12.1 必须（MUST）

1. **几何表达。** 一个逻辑 stage 的 degree = N，其成员是 N 个 V3 role：`role` 为基名，
   `NativeSelectionRoleV3.rank ∈ {0..N-1}`；sealed plan 必须同时给出
   `NativeExecutionPlan.tensorDegree`（各 stage 最大值）、`stageLayout[]`（`unitRoleIds` 顺序 = rank 顺序）、
   `tensorIdentityByRole`（`degree`/`rank`/可选 `tensor_shard_v1`）与
   `rankArtifactDigestsByRole`（每 rank 一个 artifact digest）。
   任何 `degree > 1` 必须同时有 sealed `NativeHybridPlan`（现有校验：无 hybridPlan 的 degree>1 候选被拒）。
2. **每 rank 工件自治。** 图和量化事实同时检查 64 query heads、8 output groups、32 index heads、
   5120 hidden、2304 FFN、384 experts 及每条真实量化轴和合法复制。等分候选 degree 为 1/2/4/8，
   具体形状和块均须整除。典型 FP8 GEMM 为 32×32，FP4 专家权重按行每 32 列分块。
3. **TP 切分边界。**
   - attention 保留官方复制的 q-LoRA 下投影/norm 与 latent/RoPE owner，按 query heads 处理上投影，
     按 group 切 `wo_a`，`wo_b` 进行归约。Indexer 先归约各 rank 的 score 再选 top-k，
     按官方 mask、排序和并列规则比较。FFN/shared expert 的分片或单次副本贡献每个逻辑输出只记一次。
   - 每个跨 rank 张量必须是 v2 step template 的精确 typed slot：
     `LOCAL_STEP`/`REMOTE_STEP` + `producerStepId`/`producerSlotId`（现有 `NativeStepSlotSpec` 规则），
     归约使用已封存的 CUDA entry，按 canonical rank 顺序读恰好一份认证贡献、校验 dtype/shape，
     再走下一状态步骤。现有宿主 `SUM` 调 `sumTensorBundleViews` 只覆盖 FP32/FP16，
     此路径不能承担本契约的 BF16 或无宿主浮点归约要求。
4. **EP（MoE）。** 384 routed experts 按连续区间分给 N 个 rank（top-6、1 shared 不变）；
   每个 rank 计算自己 expert 子集的**部分 MoE 输出**，由 SUM step 归约；routing 由复制的 router
   权重在每个 rank 上独立、确定性地计算（同输入同结果）。**P2 不允许动态 all-to-all**：
   静态边 + 部分和是唯一被准入的 EP 形态；动态 dispatch/combine 若需要，另立契约。
5. **放置。** 每 rank 一个 Provider，每 Provider 恰一张 `allocated:N` 设备；V3 role key 对 ranked role
   为 `role#rank`（现有 `NativeV3Placement` 规则）；"tensor peers 不得同 Provider"的现有拒绝规则保留；
   设备占用互斥、内存预算按 `NativeRoleResourceRequirement::estimatedPeakGpuMemoryBytes`（含 safety margin）
   逐 rank 校验。单节点 8 卡的部署投影必须能表达 1..8 个 Provider（当前 `SINGLE_NODE_GPU_COUNTS=(1,2)`
   是缺口，扩展由可证明的候选 rank 数驱动）。逻辑 `allocated:N` 不证明物理唯一，
   准入时核对每个独占 `job/step + host + UUID`、实际内存与 sealed 角色。
6. **计划/状态/身份。** rank 的 layer 区间相同、state 槽按 rank 复制或按 owner 规则分派；
   每 rank 的 state successor map 必须由 facts 与 assembly 事实核对（同 272 C5）；
   `NativeRequestPreparation` 现有的 role 展开（degree→(role,rank)）与 `validateRoleBindingsForCheckedCandidate`
   校验不得被绕过。
7. **执行证据。** 每 rank：Provider boot、offer digest、`allocated:N` 设备、`cuda:index`、PCI/UUID
   （`CudaDeviceIdentity.hpp`/`cuda-device-memory.hpp` 已有设施）、每 epoch 的 step backend timing、
   CUDA 归约贡献份数、实际浮点节点禁用 CPU fallback 的证据及限定整数例外清单。

### C12.2 禁止（MUST NOT）

- 禁止一个 V3 role 跨多个 Provider（保留 `NativeExecutionRoleV3` 现有不变式）。
- 禁止从角色名/rank 数字推断切分轴；切分轴必须来自 facts 的 `shardableAxes` 并由 splitter 校验。
- 禁止 rank 缺失、重复贡献、跨 rank artifact 混用、量化轴未按该 op 的实际块对齐的 candidate/plan 进入 Selection。
- 禁止把 EP 实现为"复制全部 384 experts 到每 rank"（那是 DP 伪造 EP，权重会超预算）。
- 禁止在 TP/EP 路径上启用 quiet CPU fallback；浮点计算必须全部在 CUDA EP（272 C5 §4.1 的整数例外仍适用）。
- 禁止本轮为 NVLink 放宽"peers 不同 Provider"与"每 Provider 一设备"两条封存不变式；
  若 P2 实测证明 NDN 集合通信不可接受，需新的 P0 决策 + 新契约（暂记 C12-b，不在本契约内）。

### C12.3 证据（EVIDENCE）

- 有界载体（P2 最小真实）：两 rank 的 dense 层（attention+shared FFN）在真实 CUDA 上跑同一输入，
  与单卡 whole-region 参考逐元素比较（浮点按冻结容差，离散/路由决策必须精确）；MoE 两 rank
  EP partial-sum 与单 rank 全 384 专家的参考比较（含"某 rank 无贡献"路径）。
- 全量：每 rank 设备表、每 token 的 SUM 份数、通信字节、step 时序；全模型 tokens 与分段参考一致。
- 负例：缺 rank artifact、两 Provider 同设备、degree 与 stageLayout 不一致、块不对齐切分、
  重复 SUM 贡献、rank 预算不足（`role.requiredDeviceMemoryMb`）、tensor peer 同 Provider。

### C12.4 272-COMPAT

- degree=1 的 272 FULL/PP 路径逐字节不变：`tensorDegree=1`、无 `stageLayout` 扩展、
  `facts.schema=ndnsf-di-deepseek-v41-facts-v1` 仍被接收并按单设备执行。
- degree>1 只在新增的 `facts` v2 `parallel` 段出现时准入；272 的 candidate/plan/hybrid 校验规则复用不改。
- 取代关系：**C12 扩展** 272 合同 §1/§2.3 中"角色=单设备"的假设；不取代 272 的 C4/C5 状态与执行语义。

---

## C13 · Engram 归属、host 子模块与精度

**范围**：layer 1/14 的表与 scale 共 203,073,076,240 B，见资源基线。
P0 决策推荐 **host 常驻 + 按 token gather**（节点内共享只读 mmap）；TP 行分片为备选；FP4 重量化在 273 拒绝。

### C13.1 必须（MUST）

1. **模式是可识别的事实。** `deepseek_v41` facts v2 增加 `engram.mode ∈ {host-gather, tp-row-shard}`、
   `engram.moduleDigest`、`engram.blockMultiple`；`engram.layout`（272 语义）保留。
   catalog/layout/candidate 必须把 mode 与 module digest 绑进 `candidate`/`prepared-metadata` 的
   规范身份；请求期不得改写。
2. **host 模块对象。** 新增认证对象 `hostModule`（schema `ndnsf-di-host-module-v1`），字段：
   `moduleId`、`tableDigest`（官方表字节/解码身份）、`quant`（fp8-e4m3×1×32-ue8m0）、
   `rowCount`、`rowBytes`、`layoutDigest`、`sourceRevision`、`objectIds[]`（该表在 publication 中的对象）、
   `bytes`、`checksum`、`mode="host-readonly-mmap"`。该对象是**元数据**，表本体仍是被保护的普通对象。
3. **Provider 侧所有权与生命周期。** DeepSeek adapter 持有 Provider 管理的只读表租约。
   Selection 准入后以对象键 lease 走已保护的物化路径，复用 `ProviderArtifactCache` 的有界设施。
   同节点 Provider 只有在授权已校验、摘要一致并映射同一不可变 inode 和 byte range 时才可共享。
   本机路径由受信配置选择，使用受限权限、原子提交、并发锁及共享租约。请求退出先 drain CUDA
   才释放 mapping 与有界 staging，最后一个引用退出后的磁盘清理遵循配置和所有权。
4. **gather ABI。** `ndnsf.deepseek::EngramGather` v1 输入 `indices`（int64 `[B,S,K]`）
   与已注册的 `moduleId`，输出 BF16 embedding（按 facts 的 `[B,S,K,256]` 布局折叠）。
   当前冻结配置 `K=(4−1)×8=24`，检查 ID 边界及模块、布局和真实设备 ABI。
   host 只读 index 指定的编码和值/scale 字节，有界复制到设备，由 CUDA 解码。
5. **解码与精度。** `[rows,256]` E4M3 对应 `[rows,8]` UE8M0，每行每 32 列一个 scale，
   官方逐组乘积后转 BF16。独立参考覆盖行、块、分包边界和短历史，并记录任何共用解码的边界。
6. **字节与同步。** 每 token 每层逻辑 packed 读取 `24×(256+8)=6,336 B`，
   BF16 输出 `24×256×2=12,288 B`。H2D、D2H、对齐/控制、驻留、cold touch、
   同步和延迟单列实测，使用实际 `B,S` 与固定 buffer 上限。
7. **state 不变。** Engram 的 `PREFIX_TAIL` 持久 state 仍是角色本地 state（272 语义），
   host 模块只替代表本体，不进入 state successor、不跨角色迁移。

### C13.2 禁止（MUST NOT）

- 禁止重量化/重新编码 Engram 表（FP4 方案在 273 明确不做：会变成新模型身份且 4-bit 哈希表无公开先例）。
- 禁止把"host 子模块"扩成任意算子落 host（这是 C5 §4.1 的窄例外，不是通用 backdoor）。
- 禁止在 host-gather 模式下把表留在 ONNX initializer 里（双份驻留 = 预算错误）。
- 记录每个宿主同步点。通用 CPU 浮点回落、未授权 inode 和遗留无主 staging 均拒绝。
- 禁止把 host 驻留表算作 GPU 权重预算（预算公式要分项，见 T20）。

### C13.3 证据（EVIDENCE）

- 表身份：layer 1/14 官方分片 sha256 与 `hostModule.tableDigest` 对账（分片 `model-00047`/`model-00048`、表与 scale 合计 203,073,076,240 B，分片文件头单列）。
- 数值：layer 1/14 每 token gathered embedding 与独立参考逐元素比较（含 padding/短历史/空 n-gram 路径）；
  端到端 tokens 与分段参考一致。
- 开销：每 token/layer gather 次数、字节、延迟；主机 RSS/共享内存证据（同节点 2 个 Provider 同时挂载 → 物理一份）。
- 负例：表缺失/摘要不匹配/moduleId 不匹配/cudaArch 不匹配/超预算 → fail-closed；关闭后内存释放。

### C13.4 272-COMPAT

- 272 有界组件（无 Engram）与 toy（Engram 为 initializer）继续按 facts v1 运行，不受 C13 影响。
- 与 272 C5 §4.1 的关系：**C13 是新增的、命名明确的 host 例外**，不修改也不放宽 §4.1 的整数例外。
- 与 272 `evidence/1017-index-capacity-matrix.md` §5.4/§6 的关系：**C13 关闭**"Engram 单表不能进单发布/单卡"
  的阻塞方式（host 归属），但**不减少**发布总量（预算见 C11）。
- 取代关系：**C13 取代** 272 合同 §5 中"Engram 处置留决策门"的未决状态。

---

## C14 · 跨段 live state 迁移

**范围**：当角色切点把 Full owner 与其压缩 KV/index K/candidate mask 消费者分开时，让消费者在**同一
epoch 内**读到 owner 本 epoch 更新后的 live state（layer 20 → 24/28/32/36；cut 37 需 20 与 36 的 state）。

### C14.1 必须（MUST）

1. **声明。** facts v2 增加 `carriedState[]`：`{producerLayer, tensorKind ∈ {compress_kv, index_k, topk_idx,
   candidate_mask, counters}, consumers[], dtype, shape, validRegion {kind, capacity, ratio},
   counters[]}`。切点只有在其**全部**跨界 producer→consumer 依赖都被 `carriedState` 覆盖时才合法
   （`DeepSeekV41Facts::dependencyConflict` 的扩展）；未声明的 cut 继续拒绝（保持 272 C2 的闭合规则）。
2. **生产端暴露。** owner 角色的 assembly 必须把本 epoch 更新后的 owner state 张量作为**角色额外输出**
   暴露：使用现有 `sourceRegion(model, nodeIds, additionalOutputs, control)` 的 `additionalOutputs` 通道，
   **不**新增持久 state 槽、**不**改变 successor map。该输出是普通 typed 角色输出，走现有
   `NativeCanonicalOnnxAssembler` 边界。
3. **计划绑定。** `buildDeepSeekV41ExecutionPlan` 把每个 carried 张量生成为消费者 step 的
   `REMOTE_STEP` 输入槽（`producerStepId` = owner 的 `CALL_SUBGRAPH` step、`producerSlotId` = 张量名），
   并为每个张量生成一条 step-bound `NativeDependencySpec`（沿用 272 handoff 边的操作类型与命名模板，
   keyScope 必须含 carried 张量身份）；恰好一个 producer、恰好声明的 consumers。
4. **同一 epoch、零持久转移。** 所有者在同一 epoch 内**发布一次**，消费者在同一 epoch 内**读取一次**；
   ownership 始终在 producer 角色，consumer 只接受一次状态推进。同身份和同摘要的重取可幂等。
   冻结官方 `compress_ratios[37:40]=[1,1,1]`。cut 24 携带 KV20、index K20、candidate mask20，
   cut 37 携带 KV20、top-k36 及确切有效区。
5. **有效区语义。** carried bundle 必须同时携带计数器（`compress_len`、窗口 cursor、candidate block 计数等）；
   消费者只可读有效区。官方 `V=floor((start_pos+S)/ratio)`，压缩 KV BF16 宽 512、index K BF16 宽 128。
   candidate mask 逻辑为 bool `[B,S,V]`；top-k36 为 int32 `[B,S,min(512,V)]`，保留窗口 offset 和 `-1`。
   codec 和分包另计实际字节，必要时区分累计 prefix 与单 epoch 增量。
6. **身份与回滚。** carried 张量的 wire 身份沿用现有 tensor object 绑定（request/attempt/epoch/step/
   role/rank/摘要）；迟到、冲突摘要、跨 attempt/epoch 或重复推进都拒绝。失败/取消只丢弃未提交候选，
   不推进持久 state，不留跨段残留（请求 scope 结束即释放）。
7. **不新增消息类型。** 复用现有 `CALL_SUBGRAPH`/`REMOTE_STEP`/`TOKEN_FEEDBACK` 与
   `DependencyIo`/`ProviderRoleWorker` 的 step 级预取/挂起机制；不新增 Core 消息枚举或 wire 版本。

### C14.2 禁止（MUST NOT）

- 禁止 roles 之间直接读对方持久 state（272 §4 规则的延续）；跨段只允许本 epoch 的张量流。
- 禁止把 carried state 混入 `stateInputNames/stateOutputNames`（会破坏 successor 语义与请求态校验）。
- 禁止部分有效区传输（如只传 mask 不传 block 计数）或"按 mask 全 0 猜长度"。
- 禁止在 failure 后由消费者角色本地重建/补算 owner state（等于第二实现）。
- 禁止对未声明 carried 的 cut 走兼容默认放行。

### C14.3 证据（EVIDENCE）

- 最小载体（P3 出口）：单一 Full owner 层 + 一个跨界 consumer 层的两角色 plan，在真实 C++ runner 上
  跑 ≥2 epoch；逐元素比较 carried 张量、有效长度、cursor、mask 位图；对 uncut 整图参考位级/容差一致。
- 负例：未声明 carried 的 cut（拒绝）、缺 carried 张量、shape/dtype 不符、越界有效区、
  同一 epoch 重复消费、迟到包、回滚后零残留。
- 全量（仅当几何选择 PP+cross-cut）：cut 37/24 的 tokens 与分段参考一致 + 每 token carried 字节
  与延迟表，分别记录 prefill、decode、逻辑值、codec 和原始 wire。

### C14.4 272-COMPAT

- 272 的 cut 8/14/20（自包含）**继续是默认合法切点**，行为与身份不变；不会因为 C14 出现而改变
  已有 catalog/plan 的 digest。
- 272 合同 §4.0 记录的"cut 37 合同/来源矛盾"在 C14 下**通过显式 carriedState 声明关闭**：
  cut 37 只有在 facts 声明 20/36 的 carried state 后才准入，而不是通过修正旧表述来放行。
- 取代关系：**C14 扩展** 272 C2 的"只接受闭合 cut"限制；对未声明 carried 的模型/布局，272 规则原样生效。

---

## C15 · 量化内核 ABI 与失败语义

**范围**：FP8 E4M3×32×32 UE8M0 GEMM、FP4 E2M1×1×32 UE8M0 GEMM、MoE experts/路由、Sinkhorn、
SWA sink、Engram hash/gather、动态激活量化的 CUDA 实现方式、注册、覆盖审计与数值判据。

### C15.1 必须（MUST）

1. **ABI 记录。** 新增 `kernelAbi` 对象（schema `ndnsf-di-quant-kernel-abi-v1`），每内核一条：
   `kernelId`、`domain="ndnsf.deepseek"`、`opType`、`version`、`quant{weight, act, blockScale}`、
   `layout{...}`、`sourceRevision`、`fallbackPolicy="none"` 定义可移植 op ABI，绑定 prepared-metadata/catalog。
   实际 `cudaArch[]`、`libraryDigest`、`buildId` 属受信安装与该次执行身份。Provider 在 session 创建前校验库、
   设备和 driver ABI，兼容架构切换时允许复用同一已保护模型包。设备与构件身份进入本地 runner cache。
2. **注册路径（P0 推荐：扩展现有 ONNX adapter）。** 内核以 ORT custom op library 形式注册
   （`Ort::SessionOptions::RegisterCustomOpsLibrary` + 自定义 domain），kernel 用
   `Ort::KernelDefBuilder::SetExecutionProvider("CUDAExecutionProvider")` + 设备内存类型；
   内核内通过 `KernelContext_GetGPUComputeStream` 取流并 launch。
   `OnnxRuntimeModelRunner` 继续 `ORT_DISABLE_ALL`。例外表空时禁用 CPU EP fallback。
   有有界整数例外时核对明确的 allowlist 与实际每节点 Provider，Engram 用独立的 host 字节 I/O 计数。
3. **执行前覆盖门。** 首次 run 之前，对 sealed ONNX 图做节点清点：每个节点必须被
   `CUDAExecutionProvider` 内建 kernel、已注册 custom op、或 272 C5 §4.1 的有界整数 metadata 例外覆盖；
   任一节点未覆盖 → `DI_QUANT_KERNEL_UNCOVERED_NODE`，禁止进入执行。覆盖表必须落 evidence
   （节点数按 kernel 分类、例外清单与上限余量）。用请求级 profiling 和 custom op
   运行记录证明实际执行的设备和节点。未覆盖、空 profile、缺关键算子均不出资格。
4. **块缩放语义。** 权重：FP8 E4M3 每 32×32 块一个 UE8M0 scale；FP4 E2M1 每 1×32 一个 UE8M0 scale；
   scale 为 F8_E8M0（仅指数），解码公式与 272 `realcomp_lib.py` 的官方解码一致。
   动态量化逐 op 校验 layout、组宽和 scale 类型。Indexer q/k 有 FP4 group32，
   压缩 KV 路径用 FP4 group16 + E4M3 scale。CUDA 内完成，并按每种 op 的实际块验证。
5. **数值判据。** 每内核：官方权重字节 → 独立参考（NumPy FP64，复用 272 `realcomp_reference.py` 风格）
   的逐元素比较，容差按 dtype/归约选择并冻结（对齐 272 的 `atol+rtol` 结构，但分别给出 FP8/FP4 门槛）；
   端到端：逐 token 离散决策精确 + logits 容差 + 每 epoch state 覆盖；性能（首 token/逐 token/kernel GFLOPS）
   **单独**记录，不并入数值结论。
6. **失败语义。** 缺库、digest 不符、cudaArch 不符、无覆盖、CPU fallback=0 校验失败、
   块缩放越界、非有限值 → 全部 fail-closed，错误码稳定且可审计；不得静默回落、不得降精度重生。

### C15.2 禁止（MUST NOT）

- 禁止静默 CPU 回落（含"float 算子落 CPU"）；整数 metadata 例外必须逐节点列举并计上限。
- 禁止用"反量化成 FP32/BF16 后普通 MatMul"替代块缩放 GEMM 作为资格路径（若需要，只能作为独立声明、
  独立证据的对照，不得称作官方量化等价）。
- 禁止修改 ORT/CUDA 外部库（AGENTS §10）；禁止在 kernel 库外再实现同一数学的第二份代码。
- 禁止未测量就声称性能目标；禁止用性能结果替代数值资格。
- 禁止把内核只做成"实验旁路"（例如只在 Python/TileLang 脚本里跑）。

### C15.3 证据（EVIDENCE）

- 内核清单 + `libraryDigest`/`buildId`；SIF/安装前缀内实际入口与闭包核对（272 AGENTS 交付规则）。
- 覆盖审计：sealed 图节点总数、CUDA 内建/custom op/整数例外分类计数、未覆盖=0 的记录。
- 每内核数值表（最大误差、元素数、参考身份）与负例（删库/坏 digest/错 arch/超限例外）。
- 性能表：首 token、逐 token、端到端、每 kernel 有效 GFLOPS/带宽；与 CPU/参考实现分开。
- 若走 C15 备选（专用 GPU 后端 adapter）：另需 `NativeModelRunnerFactory::registerBackend`
  的 backend 名、计划/状态/投影合同不变的证明、以及和 ONNX 路径的同输入同输出对照。

### C15.4 272-COMPAT

- 272 的 CPU FP64 有界组件数值（`t04-bounded-real-component-receipt.md`）继续是**参考**，
  不因 C15 变成生产资格；272 C5 §4.1 的整数例外继续有效，C15 不修改它。
- ONNX graph 语义、state 合同、plan 投影、请求准入全部不变；C15 只增加算子实现与注册/审计。
- C15 提供 272 合同 §1/§4 中官方量化 CUDA 等价的待验收路径。

<a id="c16-moe"></a>

## C16 · 通用 MoE 卸载与 1017 接入

### 文件身份与执行范围

选用 ISTA-DASLab 的公开 1017 GSQ-RCO `IQ2_XXS`，冻结于
`65d53bc8be65123e255ff02f3ded958b6dbf54fd`。T52 使用的六个物理文件共 248,834,257,920 字节，
含一张 110,595,290,816 字节的 `IQ4_NL` Engram 表文件，由首段内第 1 和第 14 层共享。
主干混合量化的实际编码由各张量的 type、shape 和 block layout 决定。制备固定每个物料文件、
模型 manifest 和 tokenizer 的摘要，将发布仓库的 Engram 引用解析为规范文件后按封存路径打开。
[T50 文件索引与核验结果](../evidence/t50-real-gguf-inventory.md#artifact-identities)

每个角色工件绑定源修订、侧车／区段图、角色与 rank、切点／状态图、数据类型、kernel ABI 和
制备 recipe 摘要。每个区段包含所属文件、张量／专家身份、字节范围和摘要，覆盖非专家权重、全部
专家及 Engram。用可验证的原编码区段和视图，必要时离线重排已验证的量化块。工件身份随布局与编码
变化，避免全量展开为 BF16。制备先验证并标记完整，再原子发布目录或完成回执。准备好的一份持久
表示放 `/project`，转换在作业私有 `/tmp`，运行前仅将分配节点所需的闭包 staging 到本地 NVMe。
计算初始 staging、峰值临时空间、每节点副本和 Engram 的归属；从 `/project` 直接读取需要作为
独立测量口径。容量按实际 Slurm allocation、cgroup 及设备实测核对，避免把历史模型体积或文件
系统空闲容量当作本次作业预算。

只接受部署显式配置并校验过根身份的本地物料。权限、Selection 绑定和激活／结果的 Producer 名字、
验证与执行身份依原流程处理。服务授权成功后才能取得角色执行租约。随后工件检查必须证明所选角色
完整，首触某个冷区段时仍需校验区段摘要再交给内核。只读文件以受约束的路径和固定打开的文件对象
使用，目录替换、软链逃逸、截断或摘要错误立即失败。已有单 Repo、multipart 和默认 ONNX 维持
各自入口。文件模式缺项明确返回错误，Repo 调用数保持为零。

### 生产调用链与类级改动

| 步骤与 owner | 实际入口和交接条件 | 证据与剩余范围 |
| --- | --- | --- |
| 1 · 原生制备与 Tiger 部署，T50 | `prepare-deepseek-gguf-material.py` 调用 `ndnsf-di-gguf-index` 生成索引和角色清单。`prepare-gguf-pipeline.py` 渲染每段物料、资源与信任配置。 | 六个物理文件的索引已封存，两个角色闭包均有真实独立重开回执。 |
| 2 · Slurm 生命周期与文件供应，T50／T52 | `allocation.run_allocation` 通过 `role_step` 和 `step_arguments` 启动独立 step。`node.run_role` 经 `container.stage_gguf_material` 用 SIF 内的索引工具复制，再用新进程重开并对比回执。验证完的角色目录只读交付 Provider，两个 Provider 就绪后才启动 Requester。 | 已验证静态绑定、节点物料与安装版小模型。T52 保留同一次全量运行的两段暂存、重开与退出回执。 |
| 3 · 申请、选择与资源，T51 | `DI_NativeRequester` → `NativeRequestCatalog::load` → `nativeBuildGgufPipelineCatalogLayout` → `NativeRequestPreparation`／`NativeRequestPlanner`。封存图、后端 ABI、范围和资源，Requester 通过 Request／ACK／Selection 绑定所选 Provider。 | 小模型已验证授权、身份与角色放置。传输契约摘要，节点路径由各自部署配置解析。 |
| 4 · Provider 准备与 runner，T51 | Provider 核验授权和 Selection，`prepareMaintainedNativeRole` 按角色调用 `nativeOpenGgufPipelineRoleMaterial`，将契约和已打开的分片放入 `NativeModelRunnerSpec`。经 `registerMaintainedNativeProviderBackends` 注册的工厂创建对应 CPU 或 CUDA stage。 | CPU／CUDA 安装版小模型与 Wan／Qwen 回归已验证。物料、角色或预算不符，在创建执行状态前拒绝。 |
| 5 · 执行，T51 | `ProviderRoleWorker` → `runStreamed` → `GgufStageRunner::run` → `GgufCpuStage`。CPU 负责 attention、Engram、路由和状态，所选专家由 `GgufCpuExpert::runMoe` 调对应 CPU 或 CUDA backend。 | 已验证真实权重局部算子、小模型全段和取消。实际 40 层串接及其资源峰值属于 T52。 |
| 6 · 提交与消费，T51／T52 | `runNativeEpochCoordinator` 经已授权的 Named Data 把当前切点激活交给下游，末段采样向首段发布反馈，Requester 接收终端流和最终结果。每轮提交绑定 request、role、epoch 与 lineage。 | C++ 比较器逐轮读取请求方结果与两端提交文件。失败、取消及自然退出通过原 owner 排空，T52 对账全量结果、字节和两节点清理。 |

Ops 的 GPU resident step 使用 `--overlap --exact` 请求节点 CPU 池和已分配 GPU。修订后的
`step_arguments` 为 GPU step 显式使用 `--cpu-bind=none`，由 Slurm step cgroup 划定可用 CPU。
`container.role_cpu_affinity` 从实际 CPU 池切出角色子集，执行前核对绑定。GPU UUID 仍按分配校验，
CPU resident step 继续使用线程绑定。Slurm 提前拒绝 step 时 supervisor 记录首个失败、停止已启动的
依赖并执行节点审计。[T52 启动失败及安装版修复验证](../../../Experiments/TigerCluster/docs/t52-static-gate.md#full-model-qualification)

当前 `run_allocation` 对每个 Provider 调用 `role_step` 后等待 `await_ready`，再启动下一角色。
因此全量暂存的剩余时间要计入两段各自读取、复制和重开。Slurm 的 step 写入计量用于估计传输进度，
物料闭包及独立重开结果以 `gguf_staging` 原生回执为准。

T50 的文件制备边界使用 `nativeReadGgufMaterialIndexFile` 验证实际分片后，从同一组核验通过的
`GgufShardIndex` 推导角色清单。角色清单绑定 canonical material index 的摘要。
`ndnsf-di-gguf-index --verify INDEX ROLE_INDEX` 在新进程重新核对实际分片和角色清单后才报告成功。
旧 `--roles SHARD...` 保留为头部分析入口。Provider 准入须从实际部署配置绑定可信根并使用核验后的
分片索引，才会启用下述首触核验。

T50 的 material index v2 在原有整文件摘要之外，保存从文件起点划分的 1 MiB SHA-256 区段表，
末块按实际长度计算。制备过程在一次遍历中计算两种摘要。`nativeOpenPinnedGgufMaterialIndexFile`
接收来自部署配置的预期摘要，先核对索引身份再读取其分片头，核验图谱和区段覆盖。供数使用有界的
`nativeReadGgufTensorRange`，验证所有被触及的块并且只返回所需字节。范围读取从一个只读描述符完成。
头部探针和旧 v1 索引仍可用于离线检查，在线准入要求 v2 和独立预期摘要。

节点部署使用 `nativeOpenPinnedGgufRoleMaterialIndexFile(indexFile, roleFile, expectedDigest, shardDirectory)`。
`expectedDigest` 由启动配置独立提供。保留清单里的封存路径作为身份，通过唯一分片文件名映射到启动配置
指定的绝对目录。原生入口认证完整清单，从封存张量目录重算工件分组并对账，再打开所需的本地分片。
追加 `materialRoles` 可只重开指定组所需的分片，返回索引只保留选中组的张量。省略该参数会核对全模型分片。
节点 staging 可以保留清单原件。缺所需分片、同名冲突、文件链接、摘要、分片头或分组错配都拒绝。

原生纯 PP 物料规划 `nativePlanGgufPipelineRoleMaterial` 从独立固定摘要的完整清单和
`NativeSelectionRoleV3` 的半开层范围推导物料分组及 staging 所需文件名。首段负责 embedding，
末段负责 final norm 和输出层，包含 Engram 层的段负责相应查表物料。该入口接受每段一个 rank 的文本 PP。
`artifactDigest` 绑定物料根、stage、执行角色、rank、层范围、adapter、后端 ABI、图、recipe 和
有类型的输入输出契约。Provider 侧 `nativeOpenGgufPipelineRoleMaterial` 在外层授权后重算该摘要，
核对通过才重开所需的节点本地分片。每段闭包同时绑定承载模型层数的唯一元数据分片，以便各段后端使用
同一份图参数。Requester catalog 仍需生成角色及对应的 v2 物料身份。
如果同一个 Engram 张量跨多个物理段，当前文件布局会要求这些节点各有可读的分片，容量按实际副本计。

Selection 的 GGUF PP 角色用 `gguf_material_index_digest` 承诺完整物料索引。此字段参加普通投影、
角色与 assembly 一致性检查及固定计划身份。仅适用于明确的 `deepseek-v41-gguf-cpu`／`-cuda`
单 rank PP 角色。ONNX initializer、组装节点、source transform、custom op 和自动 ONNX 契约
均与该格式互斥。原生物料规划和重开将 Selection 中的摘要与部署的独立 pin 核对。
两个 Provider 入口复用 `prepareMaintainedNativeRole`，从启动 manifest 的角色配置取得可信路径、
物料摘要、模型摘要和后端 ABI，经授权后按 Selection 重开。它在请求有效期内交付持有角色契约与分片
索引的 `NativeModelRunnerSpec`。`validateNativePreparedRunnerSpec` 在 runner 构造前再核对该契约。
已通过校验的索引由当前准备结果持有，物料按预置文件的实际总字节检查 `maxSourceBytes`，无 ONNX
组装临时文件。启用 GGML 的 Waf 构建在共享 Provider 工厂注册 `deepseek-v41-gguf-cpu` 和
`deepseek-v41-gguf-cuda`。角色与启动 manifest 分别绑定相应 ABI
`ndnsf-deepseek-v41-gguf-cpu-v1` 和 `ndnsf-deepseek-v41-gguf-cuda-experts-v2`。
混合切分由 Requester recipe 的 `backend_abi_by_role` 封存每个角色的 ABI。执行上限由本地
`ggufCpuLimits` 提供，CUDA 角色另由 `ggufCudaLimits` 限定专家权重与图 buffer。两项之和须在
Selection 封存的设备内存预算内。CUDA runner 只使用 Selection 绑定的 `cuda:<slot>`，就绪检查用
GGUF CUDA 执行证据对账设备和工件。它在 GPU 执行专家矩阵，在同节点 CPU 执行 attention、路由、
归约、Engram 和 KV 管理。角色 runner 持有一次请求的活动状态，跨请求 runner 缓存不收录该实例。

对 `cut20`，冻结 GGUF 元数据中的 KV 来源层为 `2, 8, 14, 20`，共享 index 来源层为
`2, 8, 14, 20, 24, 28, 32, 36`，候选 mask 来源层为 `20`。原生图读取从独立固定的
v2 清单重开唯一元数据分片并核对块摘要。压缩比数组有 43 项，按 `block_count=40` 为文本层建立
依赖。Provider 在重开物料时使用同一解析器，拒绝压缩 KV、index top-k 或候选选择必须从较早段迁移的
角色。`[0,20)` 和 `[20,40)` 的这些依赖均在本段闭合。PP 接口仍要交付多流 hidden、上一层 FFN
的 pre-mix，以及调用所需位置／状态身份。两处 Engram 层 `1, 14` 均在首段，属同一张物理表的两个
逻辑模块。[固定参考的依赖图](https://raw.githubusercontent.com/ggml-org/llama.cpp/74bca3950054eed1795f525cb9cf06bfe796492d/src/models/deepseek41.cpp#L21)

`nativeReadGgufEngramRows` 接受已封存的 `IQ4_NL` 查表分片、选中行和输出预算。每次调用使用一个
文件描述符，按偏移读取并复用已验证的当前块，最后按调用顺序输出连续 `float32` 行。越界、坏摘要、
非有限缩放或请求取消会使整个 gather 失败。单个冷行可能触及两个 1 MiB 校验块。
`nativeReadGgufEngramIndex` 先认证包含元数据的分片块，再解析有界的 typed 数组。它封存层归属、
token 归一化、pad、分桶和乘数，并按层、token、n-gram 阶数和 head 生成连续行号。调用方拥有
序列状态，分块执行时传入连续的既有 token 尾部（1017 最多 3 个、时间顺序），用于保持冷暖和 epoch
切分一致。`GgufCpuEngram` 从同一经认证物料绑定表、位置历史和各层投影、gate。该层只在声明的
层号执行，按当前位置校验历史长度，从已验证表读出 IQ4_NL 行，执行 Q5_K 投影及四路归一 gate，
将共享 value 加回各路 hidden。段执行者负责认证 token 内容并提交 epoch 历史；此计算只读输入，
发生读盘、形状或取消错误时不会推进历史。

`GgufCpuExpert::runMoe` 消费经授权选定的 stage 物料及 FFN norm 后的 token 行。它校验 BF16 路由权重、
文本选择 bias、路由和共享专家的矩阵几何，读取认证头的专家数、top-K、权重缩放和两组 SwiGLU
限幅。文本路由对 BF16 权重与 FP32 激活计算 logits，以平方根 softplus 得到 affinity。bias 只用于
决定 top-K，输出权重按原 affinity 归一并缩放。相同专家的 token 行合成一次计算，按每行原路由
顺序归约并只加一次共享专家。权重通过 cache lease 或 NVMe 直读消费原量化块。实例只准入一个计算，
在读权重、图节点及归约边界检查取消。

已安装的 expert probe 可用 `makeGgufCudaExpertBackend` 从 GGML CUDA 注册表绑定一个实际设备槽。
同一 adapter 将已核验的路由专家 triplet 上传到已选设备，按层和专家身份管理常驻编码权重。
v2 以 CPU 的 `Q8_K` 规则舍入激活，再在设备逐个展开矩阵并用 FP32 累加。共享专家
继续走 CPU，避免共享路径重新量化带来的数值偏差。权重和图 buffer 分开限额，每个投影同步完成后释放
临时矩阵。取消或错误不返回部分结果。这两个限额尚未覆盖 CUDA kernel 临时内存。
后端由 Selection 绑定到获授权的 Provider。H100 和 RTX 6000 Ada 上的真实路由专家对照、
安装版 v2 小模型的两次请求，以及 CUDA／CPU 混合执行已有回执。全量端到端预算由 T52 验收。

`GgufCpuDecoderLayer` 通过封存的 F32 mHC 投影、scale、base、RMS 权重和 Sinkhorn 参数完成
两次多流混合。全局第 0 层以 stream 0 进入 attention，后续层以输入的上一层 FFN pre-mix 折叠。
attention 的输出和原始四流残差先合回，当前 attention pre-mix 再折叠进入 FFN，并经过 FFN RMSNorm
交给 `runMoe`。下一层收到 `hidden [tokens,4,hidden]` 和当前 FFN 的 `preMix [tokens,4]`。
含 Engram 的层在 attention mHC 前消费当前 token 与其前缀尾部。该包装器调用由段 owner 提供的
attention，段执行路径负责 KV 提交、GPU 和受保护 epoch。

`GgufCpuSwa` 的无压缩分支从同一份认证元数据和角色物料读取
窗口、单 KV head、查询/输出投影和 RoPE 参数，按绝对位置做尾部旋转、带 sink 的因果滑窗、
反向旋转及分组输出。旋转后的 KV 存为 FP16，value 用 FP32 累加。显式状态只保留下一步
仍可访问的 `window - 1` 行，绑定同一份认证物料、层号和位置。计算返回候选状态，段 owner 在
整段成功后才提交。

压缩 KV 生产者 `GgufCpuKvCompressor` 仅接受已封存的 KV 来源层，消费 attention RMSNorm 后的
输入。比例 2 使用每个通道的两项 softmax gate 加权，比例 1 每个 token 直接形成一行。两者均先做
latent RMSNorm，再从未旋转的 latent 投影并归一 index K。按每组首 token 的绝对位置对两部分执行
压缩专用 YaRN RoPE，按 `latent | index K` 输出 FP16。第 `p` 个 token 仅可见
`floor((p+1)/ratio)` 行，未完成的比例 2 分组保留一对 FP32 projection/gate。输出有首行号，
跨 epoch 使用同一角色绑定的连续位置。该计算返回增量和候选状态；段 owner 履行提交和容量限制，
消费端由 `GgufCpuIndexer` 将同段已完成的行与该层归一输入和 query latent 对齐。索引 writer
做 BF16 投影、按 query 绝对位置旋转、计算带权 ReLU 点积并应用逐 query 可见行上限。同分时
取较小行号，返回时按行号升序。第 20 层对可见块取块内最大分数并强制保留最新块，24/28/32/36
在同一位置范围消费来源 20 的候选，按各自分数选择 top-k。共享层核对同认证物料、writer 和 chunk
边界再复用选择。`GgufCpuSwa` 的压缩模式对本层 `q_a` 投影只求一次归一 latent，
交给本层索引计算和 `q_b`；对共享层直接读取上游本 epoch 的选择。当前 query 的可见滑窗
和选中 latent 按该顺序进入同一次带 sink 的 attention。两者使用同一压缩 YaRN 位置坐标，
完成反向 RoPE 后走共享分组输出。每 query 最多 gather `window + topK` 行，暂存占用受工作区
约束。下一滑窗和新索引保留为候选。

`GgufCpuStage` 按封存范围逐层执行。一号段读 token embedding 并复制到四路 mHC，后续段接
`hidden` 和 `preMix`。段内在每层 attention 回调中按 owner 生成压缩行或复用已生成行，按输入
token 位置履行 Engram 前缀。末段按最后一层 FFN pre-mix 折叠，执行 RMSNorm 和词表投影。
每序列使用一个实例，按声明的上下文 token 和状态字节上限预留前缀。层或输出错误会回缩本轮
追加的压缩行，保留上一位置的滑窗、压缩尾部和 token 历史。runner 先编码段间结果或 logits，
通过末次取消检查后再提交本地状态。下一 epoch 必须交付 Provider 本地的前驱句柄，并匹配已认证的
请求、角色、尝试、生成 lineage 和连续位置。网络发布和提交由现有协调器控制。catalog 为每个角色
封存固定大小的 `uint8` 前驱和后继端口。Planner 从已选候选绑定状态对，拒绝应用传入的状态映射。
Provider 按 Selection 核对本角色状态对。内存夹具校验每轮 logits，安装版 MiniNDN 小模型验收核对
两次请求的授权、保护数据、全部 token 和进程收尾。iTiger 小模型另行验证了实际设备绑定、CUDA 专家
计算及跨节点切点。

Requester 的 `NativeRequestPreparation` 已可校验预先生成的 GGUF 角色。它核对物料摘要与已检查源，
按每层一个规划节点的所有权校验半开范围，并检查候选的 rank、工件摘要和预算。准备阶段允许 CUDA
角色的设备留空，已选角色进入工件端口之前仍须有经现有放置流程绑定的设备。本地物料路径使用
Authority 已独立配置允许的模型 manifest 摘要，Selection 的工件名称来自已检查模型的稳定元数据
Data 名称。每个角色仍独立绑定自己的工件摘要。这个绑定关闭旧模型预取，并拒绝被 ONNX 发布回执
或对象密钥索引替换，原有的 Request／授权／Selection 与激活交付流程照常执行。

`NativeRequestCatalog::load` 的 `DEEPSEEK_V41_GGUF` 路径已从认证元数据生成角色。Requester
只需元数据分片，完整索引仍用于对账 embedding／输出维度、角色闭包和物理分片总字节。规划图独立于
本次切点。角色按已选切点封存逐层范围，以及 hidden、FFN pre-mix、位置和 token ID 的端口。
跨段激活的名称从实际生产者前缀、session 和 epoch 派生。catalog 将角色和本地物料绑定交给同一个
`NativeRequestPreparation`。

安装版 `DI_NativeRequester --prepare-only` 可以通过 `User::prepare` 从本地 GGUF 索引生成模型包。
两个索引文件和经认证的元数据头共享 `limits.max_source_bytes`，完整权重仍由 Provider 读取。
模型缓存跳过模型 Repo 的查找、读取和发布，显式存储模式或混入模型 Repo 配置会被拒绝。
已有的请求时授权和 Named Data 交付依然是运行阶段的前置条件。

`NativeRequestPlanner` 已从前述封存模板做 GGUF generation 的 token 准入。
认证 GGUF 头给出 EOS 和上下文上限，词表由封存的 embedding／输出权重形状核对。Planner 以准备阶段
持有的同一模型和 splitter 找到模板，检查内联 `input_ids`、EOS、token 范围和上下文总预算后才准入
Offer。角色仍拥有位置游标。Selection 将一条 GGUF 跨段依赖投影成一个受保护对象，
共同携带四个张量及一份经过验证的 lineage。本地状态句柄留在 Provider，首段从已验证的反馈边消费解码 token。

**全量证据边界。** T50 的 v2 索引及两段切点物料已独立重开。T52 的独立 CPU 作业 315512 已采集
全量模型三轮输出及每轮 126 个有类型的层张量。应用 SIF 由安装版小模型验证了实际 CUDA 执行。
全量候选仍需以实际角色提交的六轮结果通过独立比较，再核对资源和自然退出。
[全量资格回执](../../../Experiments/TigerCluster/docs/t52-static-gate.md#full-model-qualification)

**一次执行手推。** 已授权的 CUDA 角色在第 14 层完成 CPU 路由后，可依次消费六个选中专家的
GPU 常驻权重、RAM 缓存或本地 NVMe。GPU 命中复用已上传的权重。其余权重经已选的 host 或
直接读取路径取得，冷块通过摘要核验后上传。CUDA stage 在 GPU 上计算专家贡献，CPU 按路由次序
加权归约并加一次共享专家贡献。显式 CPU 角色运行对应的 CPU 专家求值。角色在请求开始时由
Selection 绑定后端。任何摘要、预算或取消错误均阻止当前 epoch 提交。正在运行的 CUDA 调用耗尽后
释放临时图和权重引用。新请求独立完成授权及角色工件核验。

### 资源与调度

当前 CUDA stage 为路由专家权重和图工作区分别限额。Attention、KV、路由、共享专家和 Engram 计入
CPU 侧预算。Stage0 从节点私有 NVMe 读取选中的 Engram 行。资源记录区分 CPU 进程内存和 OS 文件页。
每轮先按专家聚合同一批 token，再走所选角色的显式 backend 和权重层级。两次独立请求各创建自己的
有状态 runner，暖轮可受同一作业的系统页缓存影响。T52 当前布局为闭合 PP，两段分别有 8 GiB
设备专家权重和 512 MiB 图上限，Stage0 的 CPU layer workspace 为经实测核定的 160 MiB。
自适应在 CPU／GPU 间改派、预测预取、整表 mmap 和段内 EP／TP 可作为后续独立验证。

### iTiger 上机前调用链手推

使用 [计划的冻结候选](../plan.md#itiger-提交前静态门)及其实际渲染配置，从一个短请求和一个
已确定的 PP 布局开始。以明确的角色、设备、输入槽和请求／session／epoch 身份逐跳代入实际代码。
上文第 14 层的三层缓存示例可用于选取用例，审查时以候选真正启用的分支和字段为准。

1. **启动与物料。** 从实际 Slurm job／launcher、容器内入口、挂载和渲染配置，追到
   `DEEPSEEK_V41_GGUF` catalog 和节点本地的分片与角色闭包。核对配置中的后端在真实 Waf 目标及
   SIF 中的位置、注册入口和链接依赖。
   手推首次准备和新进程重开，确认命中须校验同一工件身份，缺 shard、截断或错误摘要在消费前拒绝，
   各分支的模型 Repo 写入和拉取均为零。
2. **请求与准入。** 走 Request／ACK／Selection，追授权和计划绑定到 Provider 工件准备和 runner
   工厂。对账 Producer、角色／rank、后端、文件摘要与预算，确认同一个候选从序列化到消费一致。手推
   无授权、角色错配或资源不足时的首个拒绝，核对没有建立执行状态；稠密候选仍命中原 runner。
3. **首步、后继与跨段。** 从 `ProviderRoleWorker` 调实际 runner 走 prefill、首个 decode、至少一个
   后继和末轮，核对 Engram 行索引、专家 ID 和路由权重、已启用的 GPU／RAM／NVMe 供数分支、
   CPU／GPU 计算及共享专家一次贡献。按 role／rank 对齐所有跨段输入、输出、dtype、shape、状态
   owner 与 successor，并沿 `runNativeEpochCoordinator` 和 Named Data 验证到下一段／Requester，
   核对独立 oracle 实际消费的是对应轮次的 logits、token 与状态。每个等待项须有可达生产者，资源
   持有与等候顺序须允许在预算内继续推进。
4. **失败与释放。** 对适用的依赖晚到、重复和错绑定，以及 I/O 错误、超时和取消分支，追到拒绝
   或终止的提交点。核对已发出的读盘和 GPU 工作如何收尾，晚回调如何被终态挡住，确认错误能传到
   Requester、失败 epoch 不提交部分结果、租约和缓冲按所有权释放，作业能归档并退出。为实际候选不启用
   的分支确认禁用条件，避免把未审查的备用路径带入作业。

### 独立验收

- **局部 C++ 原生路径。** T50 使用真实区段的独立格式读回核对闭包、布局及编码。T51 在生产 runner
  上用同一小权重刻意触发三层和 CPU/GPU 两条计算路径。测重复读取合并、容量边界、负例与取消，
  并核对共享专家一次贡献以及所有发布的输出。
- **同量化参考。** 固定模型、tokenizer、输入 token、模板、上下文和贪心采样，关闭视觉与 DSpark。
  `ndnsf-di-gguf-compare` 读取两端提交文件、Requester 最终结果和冻结的独立 CPU 参考。它从参考
  token 重算逻辑前缀摘要，精确比较离散路由、状态形状、角色和 epoch，核对两端 `positionDigest`
  与提交的 Data 名称。实际位置值在 `GgufStageRunner::run` 由下游逐元素检查。
  以冻结容差比较连续值，缺少张量或轮次会明确失败。小工件承担全驻留和卸载的对照，T52 验收实际
  40 层完整权重的两次三轮请求。
- **路径与资源。** 安装版生产入口按 T52 运行，冷启动和新进程重开都证明模型 Repo 读写为零。
  冷启动、一次性 staging、逐请求数据交付和运行时间分开计。记录显存／RAM 高水位、设备间字节、
  NVMe 读字节/token、各层命中、prefill 和 decode 延迟及首个失败边界。保留本机所选 Wan 与
  Qwen 的已有任务断言，在同候选上比较 runner、工件路径、专家资源实例数和性能漂移。稠密路径的计时与允许波动先按重复基线封存。
