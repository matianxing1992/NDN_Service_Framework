# Spec 291 — DeepSeek-V4.1-Flash-1214 Q1_M 本地 prepared-cache CPU PP-2 推理

状态：**PASS（T01–T07 验收通过；真实 MiniNDN CPU PP-2 输出 `[223,19,223]` 与独立 reference 一致、comparator matched=true；source 已删除并完成 repeat；T02 逐类型测试、T04/T05 负例、字面 READY 标记与 shard 路径采样均已补齐）**。本文件只定义问题、调用链、
类级改动和验收，不表示当前代码已经实现，也不启动下载、构建或实验。实现前仍须按
本 Spec 的 T01/T03 做 GGUF tensor-type census；没有 census 结果时不得声称 Q1_M 的
native CPU 路径已通过。Q1_M 目前只是候选，不是已经合格的量化。

## 1. 目标与完成定义

在本机使用两个 CPU Provider、MiniNDN 和 PP-2 完成
`DeepSeek-V4.1-Flash-1214` 的文本推理；模型采用 **Q1_M 量化**，只保留
**prepared Q1_M cache**，不再依赖原模型 shard。

完成必须同时满足：

1. 新 1214 source recipe 固定 revision、5 个 GGUF shard、tokenizer 和 SHA-256；
2. 从 source 生成 sealed material index / role index，再生成 Stage0/Stage1 的
   prepared cache，验证后再删除原 source shard；
3. 在 source shard 已删除的情况下，Requester/Authority/Controller 和两个 CPU
   Provider 仍能从 prepared cache 完整启动并完成两次请求；
4. 至少完成一次首次请求和一次重复请求，输出 token 由独立 reference oracle 核对；
5. 记录每个 Provider 的峰值 RSS、主机可用内存、磁盘峰值、启动阶段和首个失败边界；
6. 不改变现有 1017/ONNX/Qwen 路径的契约、hash 或历史 evidence。

### 资源前提（当前机器实测）

| 项目 | 实测/约束 |
| --- | --- |
| 内存 | 436 GiB total，430 GiB available；无 swap |
| CPU | 14 logical CPUs |
| 可用磁盘 | 约 627 GiB |
| Q1_M source | 250,404,355,421 B ≈ 233.2 GiB（5 shard，已于 2026-12-16 删除；删除前 inode 清单见 `evidence/real/source-inode-manifest.pre-delete.json`） |
| Q1_M source + prepared cache | prepared cache T03 实测 `349,410,251,130 B ≈ 325.4 GiB`（Stage0 `209,601,186,301 B` + Stage1 `139,809,064,829 B`）；连同 source 预处理阶段约 558.6 GiB |
| Q1_S | 232,979,612,925 B ≈ 217 GiB；本任务不选择 Q1_S，未对其做 1214 census/资格验证 |
| Q2_K_XL | 334.79 GB / 311.8 GiB；双份约 624 GiB，接近满盘；且类型路径未确认 |
| Q4_K_XL | 506.85 GB / 472 GiB；大于本机内存，双份约 944 GiB，超出磁盘 |

Q1_M 是本地约束下的候选。T02 已从实际 Q1_M GGUF header 完成 census：它不是纯
`IQ1_M` 类型，而是包含 `IQ1_S`、`IQ2_S`、`IQ2_XXS`、`IQ2_XS`、`Q6_K`、`Q5_K`、`Q8_0`、
`F32`、`BF16` 和 Engram `IQ4_NL` 的混合动态量化。原 native CPU 类型映射缺少
`IQ1_S`、`IQ2_S`、`Q6_K` 和 Q8_0 expert 映射；这些精确映射已加入本分支源码，编译通过，
但真实 1214 运行和资格仍未完成。Q1_S quant preset、Q2、Q4 仍不是本 Spec 的成功或回退路径。

### 外部证据核查（2026-12-16）

Bing 搜索没有返回 1214-specific 的可核查页面（只返回通用 DeepSeek 站点的
结果）；DuckDuckGo/Google/Brave 受反爬限制。以下结论使用可读取的原始页面：

- Unsloth 官方运行指南（2026-12-14）：
  <https://unsloth.ai/docs/models/deepseek-v4.1-flash.md>
  - `UD-IQ1_M`：250.4 GB、5 shards；其中 Engram 表为 110.6 GB（IQ4_NL），
    其他权重 139.8 GB。
  - 指南给出的运行条件：Engram 表放在 SSD、MoE 使用 LRU cache 时，约
    **64 GB RAM + VRAM** 即可运行（1-bit 档）；CPU-only llama.cpp 构建使用
    `-DGGML_CUDA=OFF`，并建议 `--load-mode mmap`、`--lazy-mode on`、
    `--no-repack`。
  - 1214 量化质量表：`UD-IQ1_M` 平均 top-1 约 91.03%，平均 KLD 0.1033；
    `UD-IQ1_S` 为 88.51% / 0.1609。这是**功能验证级低比特量化**，不应作为
    高质量模型结论。
- Unsloth model card：
  <https://huggingface.co/unsloth/DeepSeek-V4.1-Flash-1214-GGUF>
  确认 1214 Q1_M 的文件清单、5 shard 结构和 Engram IQ4_NL 版本。
- llama.cpp 的 DeepSeek-V4.1 讨论中，`UD-IQ1_M` 的 CPU-only 构建曾被报告为
  可执行（1017 版本；非 1214 的直接资格证据），说明 `IQ1_M` 本身不是 CPU
  路径的已知阻塞类型：
  <https://github.com/ggml-org/llama.cpp/issues/32367>

对本方案的直接含义：

1. **容量层面更确定可行**：本机 436 GiB RAM 远高于 Unsloth 给出的 ~64 GB
   RAM+VRAM 典型条件；627 GiB 可用磁盘大于 Q1_M 250.4 GB 和
   source+prepared-cache 的约 500.8 GB。Q1_M 的 Engram 表可以按行从 SSD
   读取，不需要整张表常驻。
2. **CPU-only 有外部先例，但仅限 llama.cpp**：外部指南给出 CPU-only 构建和
   mmap/lazy/Engram 放到 SSD 的运行方式；这不能证明 NDNSF native
   `GgufCpuStage`/`GgufCpuEngram` 的 1214 路径已经实现，也不能证明
   `DeepSeekV41` 的 PP-2 两 Provider 调度已通过。
3. **PP-2 仍没有外部等价证据**：Unsloth/llama.cpp 指南展示的是单进程
   offloading，不是两个 NDNSF CPU Provider 的层切分、state transport 和
   cross-provider epoch。因此 T02/T03/T04/T06/T07 仍必须执行。
4. **质量预期要明确**：Q1_M 是低比特功能验证候选，适合验证单 token/少量
   token 的 Native path、PP-2、prepared cache 和 CPU 资源，不适合作为
   1214 质量、长上下文或生产吞吐的验收。

## 2. 输入和命名

### 2.1 固定模型输入

- Hugging Face repo：`unsloth/DeepSeek-V4.1-Flash-1214-GGUF`。
- 量化目录：`UD-IQ1_M/`，5 个 GGUF shard；不使用 mmproj、vision 或 dspark 文件。
- 预估文件与字节数：

| 文件 | 字节数 |
| --- | ---: |
| `DeepSeek-V4.1-Flash-1214-UD-IQ1_M-00001-of-00005.gguf` | 5,782,365 |
| `...-00002-of-00005.gguf` | 49,707,334,240 |
| `...-00003-of-00005.gguf` | 49,292,779,104 |
| `...-00004-of-00005.gguf` | 40,803,169,120 |
| `...-00005-of-00005.gguf`（待 metadata 确认；预计为 Engram IQ4_NL） | 110,595,290,592 |
| **合计** | **250,404,355,421** |

- 1214 官方 config 的文本结构：40 层、hidden 5120、Engram layers 1/14。
- 第五个 shard 是否为 Engram IQ4_NL 必须从 GGUF metadata 与 tensor census 确认；
  文件名和 1017 recipe 的 Engram 经验都不能代替验证。若实际不是 IQ4_NL，改用同 revision
  的 `engram/...engram-IQ4_NL.gguf_file` 并重新生成 index。
- 1214 使用官方 tokenizer 的固定 revision；tokenizer 的 SHA-256 必须写入 recipe。
- 实际 SHAs 由新 recipe 的 source manifest 记录；不得从 1017 复制 hash。

### 2.2 固定协议命名

- `model_name`：`/Model/DeepSeekV41Flash1214`（模型 family 使用单 component）。
- `quantization`：`iq1-m-iq4-nl`（符合现有量化标签字符约束）。
- `source_revision`：新 recipe 的冻结 revision（不含动态 branch/tag）。
- `splitter.kind`：`DEEPSEEK_V41_GGUF`。
- `splitter.roles`：`["Stage0", "Stage1"]`。
- `splitter.cuts`：初始使用 `[20]`；必须由 1214 metadata 的 `requireClosedRange`
  和 `canCut` 验证，不能仅因 1017 使用 cut 20 就沿用。
- PP-2 角色：Stage0 持 `[0,20)`，Stage1 持 `[20,40)`。

## 3. 当前问题与代码事实

1. 当前 Experimental 里只有 `DeepSeek-V4.1-Flash-1017` 的
   `Experiments/recipes/deepseek-v41-flash-1017-gguf.md` 与下载脚本；没有 1214
   recipe、pin、tokenizer 或 1214 的 evidence。
2. GGUF 路径本身是通用的：`NativeRequestCatalog` 的
   `usesLocalGguf`/`nativeBuildGgufPipelineCatalogLayout` 从 sealed material index、
   role index 和 metadata shard 读取 40 层图信息；`PreparedGgufPipelineSplit` 执行
   two-role cuts。它没有硬编码 1017 文件名。
3. `prepare-deepseek-gguf-material.py` 接受调用方重复传入的 `--shard`，当前检查
   material index v2、role closure 和 `blockCount == 40`；它不硬编码 shard 数（1017
   为 6 个，1214 Q1_M 预计为 5 个）。1214 的 blockCount 仍是 40，但不能跳过重新生成
   和重新验证。
4. **T02 实际 census 结果（evidence/q1m-tensor-census.json）**：Q1_M 不是纯
   `IQ1_M`；其 tensor 类型为 `F32`、`Q8_0`、`Q5_K`、`Q6_K`、`IQ2_XXS`、`IQ2_XS`、
   `IQ1_S`、`IQ2_S`、`IQ4_NL`、`BF16`，共 1043 个 tensor（shard 1 为 metadata-only）。
   原源码中 `gguf-cpu-expert.cpp` 的匿名命名空间 `matrixType()` 缺少 `Q8_0`、`IQ1_S`、
   `IQ2_S`；`gguf-cpu-stage.cpp` 的匿名命名空间 `edgeType()` 缺少 `Q6_K`；
   `gguf-cpu-swa.cpp` 的匿名命名空间 `cpuType()` 缺少 `Q6_K`；
   `gguf-cpu-engram.cpp` 的匿名命名空间 `projectionType()` 缺少 `Q6_K`。
   本分支已加入这些精确映射并完成 GGML-enabled build；这不等于真实模型推理通过。
   注意：`IQ1_S` tensor 类型是 Q1_M 量化本身的组成部分，不能把“支持 Q1_M 所需的
   IQ1_S 映射”误认为“采用 Q1_S quant preset”；Q1_S preset 仍是非目标。
5. 当前 recipe 的 staging/verify 已支持“source shard → 独立 role 目录”的
   `--pipeline-material` / `--stage-pipeline-material`；但是仓库没有 1214 的
   prepared-cache receipt、删除 source 后的重建验收，也没有真实 1214 的 MiniNDN
   运行入口。`tests/minindn/run-spec273-gguf.py` 是三层合成 fixture，不是 1214
   实模型运行。
6. 现有 `prepare-gguf-pipeline.py` 的 profile 渲染路径用于 Slurm/Apptainer；
   本机 MiniNDN 需要单独的本地 profile/launcher，不能把 Slurm 路径改坏。

## 4. 端到端调用链与目标改动

### 4.1 获取和封存 source

新增：

- `Experiments/recipes/deepseek-v41-flash-1214-q1m-gguf.md`
- `Experiments/recipes/download-deepseek-v41-flash-1214-q1m-gguf.sh`

脚本必须：

1. 只下载 `UD-IQ1_M` 的 5 个 shard 和固定 tokenizer 文件；
2. 拒绝 mmproj/vision/dspark 文件进入 text-only source manifest；
3. 校验每个文件的字节数和 SHA-256，写入 `source-manifest.json` 和 `READY`；
4. 断点续传只允许同一 revision、同一 hash 的 partial；失败不产生 `READY`；
5. 不把 source 写进 `/tmp`、`/var/tmp` 或 Git 工作树；使用用户指定的持久目录。

验收：从空目录下载后可得到 5 个 shard、总字节数 250,404,355,421 B；修改一个字节、
缺 shard、或把 1017 shard 混入都必须被拒绝。

### 4.2 material index 与 role index

调用链：

```text
download recipe
  -> Experiments/prepare-deepseek-gguf-material.py
  -> ndnsf-di-gguf-index <5 shards>
  -> material-index.json (v2)
  -> ndnsf-di-gguf-index --roles-from-index material-index.json
  -> role-materials.json
  -> ndnsf-di-gguf-index --verify material-index.json role-materials.json
```

相关类/函数：

- `deepseek::GgufTensorType` / `GgufShardIndex`：解析且只接受已知 tensor id；
- `buildMaterialIndex`、`buildRoleMaterials`、`readVerifiedMaterialIndex`：
  生成并核对 shard/tensor/role closure；
- `prepare-deepseek-gguf-material.py`：文件身份、原子写、第二进程重开。

要求：

- `blockCount` 必须为 40，不能因总文件数变化放宽；
- 5 个 shard 全部进入 index；tensor role closure 必须完整；
- `materialIndexDigest` 和 `modelManifestDigest` 写入 profile，后续不得手改；
- 1214 的 Engram 必须确认为 `IQ4_NL`；若是别的类型，不使用该 shard，改用同 revision
  的 `engram/...engram-IQ4_NL.gguf_file` 重新生成 index。

验收：从新进程执行 `--verify`；把任一 shard 截断/替换/重命名后验证失败；index 和 role
index 的 canonical digest 与 receipt 一致。

### 4.3 prepared Q1_M cache 与删除 source

调用链：

```text
skeleton requester catalog
  -> ndnsf-di-gguf-index --pipeline-material <requester.json>
  -> plan for Stage0/Stage1
  -> ndnsf-di-gguf-index --stage-pipeline-material <requester.json> <role> <source> <stage-dir>
  -> ndnsf-di-gguf-index --pipeline-material <requester.json> <role> <stage-dir>
  -> optional source delete
  -> ndnsf-di-gguf-index --verify-pinned ... <stage-dir>
```

相关函数/类：

- `nativePlanGgufPipelineRoleMaterial`：从 sealed index/role 计算 role closure；
- `nativeStageGgufPipelineRoleMaterial`：逐 block 校验、分配磁盘预算、写独立目录并原子发布；
- `nativeOpenGgufPipelineRoleMaterial`：Provider 从 role 目录重新打开并验证；
- `GgufPipelineMaterials`、`GgufPipelineDeployment`：把 role 目录绑定到运行期；
- `readVerifiedMaterialIndex(..., sealedMetadataOnly=true)`：Requester 只需 index 的
  sealed metadata，不打开原始 source shard；必须继续保持这个行为。

目标：

- source 和 prepared cache 同时存在时，路径和预算都由显式 profile 指定；
- Stage0/Stage1 每个目录只含该 role 的 shard closure 和 metadata shard；
- 在 source 删除前，必须从新进程执行一次 stage 目录的 `--pipeline-material` 和
  `--verify-pinned`；receipt 记录 material digest、role digest、shard basenames、
  source bytes、层范围和 staging 时间；
- 删除 source 后重新执行同一 catalog 和 Provider 启动；任何对原 source 路径的访问
  都是失败，不是 fallback；
- source 删除只由清理步骤执行，不能由运行中的 Provider 自动删除。

验收：

1. Stage0/Stage1 的总物理字节、文件列表与 plan 完全一致；
2. 原 source shard 删除后，Requester preparation、Provider readiness 和两次请求仍通过；
3. 破坏一个 stage 文件后，重新打开在新进程失败，错误发生在模型执行前；
4. 磁盘不足（低于 2 GiB reserve 或 stage plan 预算）在写 stage 前失败。

### 4.4 1214 catalog/profile 与 PP-2 切分

调用链：

```text
profile + requester catalog
  -> NativeRequestCatalog::load
  -> usesLocalGguf == true
  -> nativeBuildGgufPipelineCatalogLayout
  -> readVerifiedMaterialIndex(sealedMetadataOnly=true)
  -> readPipelineGraph(metadata shard)
  -> PreparedGgufPipelineSplit
  -> DeepSeekV41GenerationFacts
  -> Requester fixed-placement / Provider ACK selection
```

类/函数职责：

- `NativeRequestCatalog::load`：解析 catalog，识别 `DEEPSEEK_V41_GGUF` 路径；
- `nativeBuildGgufPipelineCatalogLayout`：从 metadata 读取 40 层、hidden、Engram、
  attention/index/candidate facts，生成 Stage0/Stage1 的边界端口和 generation contract；
- `PreparedGgufPipelineSplit`：只接受 sealed two-role cut；不重新选择模型；
- `DeepSeekV41GenerationFacts`：把 tokenizer/eos/context 信息绑定到请求；
- `DeepSeekV41Facts` / `DeepSeekV41SplitStrategy` 是 ONNX 路径，1214 GGUF 不新增
  手工 facts section，也不复用 1017 的 ONNX receipt。

要求：

- 新 profile 必须包含两个 Stage、节点、预算、`threads`、`context_tokens`、全部
  `ggufCpuLimits`、metadata/index/role 路径、cut 20 和 resources_by_role；
- cut 20 只有在 `readPipelineGraph` 的 `requireClosedRange(0,20)`、`(20,40)` 均通过后
  才写入 profile；否则在 T04 选择新的合法 cut，不能运行时绕过；
- `source.gguf_metadata_directory` 只保留 metadata shard；不把原 source 目录作为
  运行时必需路径；
- profile 的 `model_name`、`quantization`、`source_revision` 和所有 digest 必须固定。

验收：`DI_NativeRequester --config ... --prepare-only`、`ndnsf-di cluster check`
通过；缺少/错误 metadata、错误 cut、错误 full-file digest、错误 tokenizer digest
全部在 Provider 启动前拒绝。

### 4.5 Provider 准备与 CPU 执行

调用链：

```text
NativeProviderHandler
  -> NativeRunnerPreparation::prepareMaintainedNativeRole
  -> nativeOpenGgufPipelineRoleMaterial
  -> GgufStageRunner
  -> GgufCpuStage / file-local GgufStageRunner limits
  -> GgufCpuDecoderLayer
       -> GgufCpuSwa
       -> GgufCpuKvCompressor
       -> GgufCpuIndexer
       -> GgufCpuEngram
       -> GgufCpuExpert
            -> GgufExpertSupply / GgufExpertCache (nvme/host)
  -> intermediate tensors -> Stage1 logits
```

类级责任和改动：

| 文件/类或函数 | 当前状态 | 目标改动 | 验收 |
| --- | --- | --- | --- |
| `deepseek-v41-gguf.cpp` / `readPipelineGraph` | 从 GGUF metadata 验证图 facts | 不改；要求 1214 metadata 通过 40 层、Engram、attention/index/candidate facts | T03/T04：输出 1214 facts 摘要和合法 cut 判定 |
| `deepseek-v41-gguf.cpp` / `nativeBuildGgufPipelineCatalogLayout`（由 `NativeRequestCatalog::load` 调用） | 支持 `DEEPSEEK_V41_GGUF` two-role | 不改控制逻辑；仅接受新 1214 profile/digest | T04：catalog load 与 prepare-only 通过 |
| `NativeRequestCatalog.cpp` / `PreparedGgufPipelineSplit` | 支持 sealed cut | 不改；验证 cut 20 合法，若非法则由 profile 选择新 cut | T04：非法 cut 被拒绝，合法两段覆盖全 40 层 |
| `gguf-cpu-expert.cpp` / 匿名命名空间 `matrixType()`（由 `GgufCpuExpert` 调用） | 现状已加入 Q8_0、IQ1_S、IQ2_S、IQ1_M、IQ2_XXS、IQ2_XS、Q4_K、Q5_K、Q6_K | 保持精确映射；router logits 改用 ggml_mul_mat(F32)，权重归一化改用 double 累加后转 float，与 reference 一致；census 的 expert 类型全部覆盖 | T02：1043 tensor census；实际 expert 调用通过；layer-0 router weights 与 reference 逐位一致 |
| `gguf-cpu-stage.cpp` / 匿名命名空间 `edgeType()`（由 `GgufCpuStage` 调用） | 已加入 Q6_K；支持 F32/Q5_K/Q6_K/Q8_0 | 保持精确映射；Q1_M attention/output Q6_K 已覆盖 | T02/T03：每个实际 edge tensor 类型有测试；未知类型失败 |
| `gguf-cpu-swa.cpp` / 匿名命名空间 `cpuType()`（由 `GgufCpuSwa` 调用） | 已加入 Q6_K；支持 F32/Q8_0/Q5_K/Q6_K | 同上；Q1_M attention Q6_K 已覆盖 | T02/T06：attention 实跑与参考一致 |
| `gguf-cpu-engram.cpp` / `GgufCpuEngram`（及匿名命名空间 `projectionType()`） | Engram 表要求 IQ4_NL；projection 已加入 Q6_K，支持 Q5_K/Q6_K/F32 | 保持精确映射；gate 改为 reference 算子顺序（rms_norm/mul/sum_rows/scale/abs/clamp/sqrt/step/sigmoid 与 x+value*gate），避免 double 合并公式的舍入差异 | T02/T03：类型失败必须在执行前报错；layer-1 engram 探针与 reference 逐位一致 |
| `gguf-cpu-layer.cpp` / `GgufCpuDecoderLayer` | 组合 mHC、Engram、attention、MoE | T06 诊断后最小算术对齐：mHC mixes/pre/post 用 ggml rms_norm+mul_mat 与 dsv4_hc_comb 产生参考等价参数，rms_norm 舍入顺序对齐；保持 expand/collapse 手工顺序 | T06：layer-0 探针三个输出与 reference 逐位一致；Stage0 0–19 层捕获逐位一致 |
| `gguf-cpu-kv-compressor.cpp` / `GgufCpuKvCompressor` | compressed KV 逻辑 | 不改；验证 Q1_M 权重量化和 FP16 状态 | T06：prefix/cursor/state 相关断言通过 |
| `gguf-cpu-indexer.cpp` / `GgufCpuIndexer` | candidate/index 逻辑 | 不改；验证 1214 index_topk 参数 | T06：索引选择和 mask 与 reference 一致 |
| `gguf-cpu-stage.cpp` / `GgufCpuStage` | 负责 stage 层范围、workspace、预算 | 不改结构；profile 设置 `expert_tier=nvme`、bounded host cache、workspaces | T06：RSS/workspace 观测和预算断言 |
| `gguf-cpu-stage-runner.cpp` / file-local `GgufStageRunner` | 绑定 stage、limits、state ports | 不改；以 1214 role/layer range 启动 | T05/T06：两个 Provider 均 READY，state port 匹配 |
| `NativeRunnerPreparation.cpp` / `prepareMaintainedNativeRole` | 打开 role material、装配 runner | 不改；使用 prepared cache 的 stage 目录 | T05：source 删除后仍能准备两个 role |
| `NativeProviderHandler.cpp` / `NativeProviderHandler` | Provider 选择/ACK/执行 | 不改；CPU-only 时不得请求 CUDA device | T06：readiness 和执行证据均为 CPU |
| `registry` / `registerGgufStageBackends` | 注册 `deepseek-v41-gguf-cpu` | 不改 | T05：backend ABI 与 profile 一致 |
| `ndnsf-di-gguf-index` / `nativeStageGgufPipelineRoleMaterial` | 逐块复制、验证、原子发布 | 不改；复用现有 staging 和 reserve 检查 | T02/T03：stage 后从新进程重开 |
| `prepare-gguf-pipeline.py` | 现有 profile 渲染器偏 Slurm | 新 1214 本地 profile 不破坏已有 Slurm profile；必要时增加本地 profile 入口 | T04：旧 profile 回归不变，新 profile `cluster check` 通过 |
| `tests/minindn/run-spec273-gguf.py` | 3 层 fixture 入口 | 不复用为真实模型入口；新增 1214 实模型 MiniNDN 入口 | T06：读取真实 prepared cache、完成两 Provider 两请求 |


**T06 实测后的算术对齐说明（2026-12-17）**：真实运行显示 native CPU 路径与 pinned llama.cpp b11870 reference 在 mHC、router、Engram gate 与注意力归约顺序上存在 1 ULP 级差异，且 reference 对输入扰动呈混沌敏感性。因此对 `gguf-cpu-layer.cpp`、`gguf-cpu-expert.cpp`、`gguf-cpu-engram.cpp` 做了最小算术对齐，并按 reference 的 pad/mask/split-KV 结构重做 `gguf-cpu-swa.cpp` 的 raw/compressed 注意力（F16 K/V、raw 256 + compressed 256 = 512 键布局、6 线程 split-KV）；`gguf-cpu-swa.cpp` 的最终行为见 §7.2。T06 曾记录的首失败边界保留在证据 JSON 历史中；不因算术对齐而放宽 oracle 或容差。

**类型处理原则**：census 已完成。实际 Q1_M 的 `IQ1_S`/`IQ2_S` 是混合动态量化的
tensor 类型，必须支持它们才能运行 Q1_M；这与“不选择 Q1_S quant preset”并不矛盾。
不要把 Q1_S preset 加入成功路径，也不能把未知类型默认为 F32。若某个真实 tensor 类型
对应的 GGML CPU kernel 无法正确执行，Q1_M 保持 BLOCKED，不切到 Q1_S/Q2/Q4 作为伪通过。

### 4.6 MiniNDN CPU PP-2 运行入口

新增或扩展的本地运行入口（具体文件名在实现任务冻结）：

- 新 `tests/minindn/run-spec291-deepseek-q1m.py`（或同义维护入口）；
- 新 `tests/minindn/fixtures/spec291-deepseek-q1m.conf`；
- 新 profile `Experiments/profiles/deepseek-v41-flash-1214-q1m-cpu-pp2.json`。

该入口必须：

1. 读取用户给定的 model root / prepared cache root；
2. 只用 prepared cache 中的 Stage0/Stage1 目录、material index、role index 和
   metadata shard，不读取原 source；
3. 启动 Requester、Controller、Authority、两个 CPU Provider 和 NFD；
4. 在请求中固定 `input_ids`、`context_tokens=64`、`maxNewTokens=3`、greedy、EOS；
5. 两轮请求：首次和重复；保存两次完整输出、token 序列、provider readiness、
   NFD/Data 证据和 timing；
6. 默认 fail-closed：任何 provider 非 READY、state port 不匹配、unknown tensor type、
   source path 缺失导致读取、内存/磁盘预算不足都立即失败。

运行时参数建议（实现时以实际 header/benchmark 校准）：

- 每个 Provider `threads` 总量不超过 14 核；两 Provider 并行时每个约 7 线程；
- `expert_tier=nvme` 或明确限定 `host_expert_cache_bytes`，不得让 cache 无界增长；
- 固定 `context_tokens=64`、`state_bytes`、expert/layer/attention/index/compressor/
  edge workspace，并记录它们在 profile 中的值；
- 不使用 GPU、CUDA device 或 visual/mmproj 路径。

### 4.7 source 删除后的再启动

流程：

1. 完成 source 下载、index、Stage0/Stage1 stage 和 fresh-process verify；
2. 记录 source shard inode、bytes、hash、role closure、stage receipt；
3. 删除原 source 目录（仅 source shard，不删除 index/role/stage/metadata/tokenizer）；
4. 用同一 profile 启动两 Provider 和 Requester；
5. 断言不存在对原 source path 的读取，且两次请求成功；
6. 重启后再做一次 prepared-cache-only 运行，确认不依赖 page cache 或旧进程状态。

## 5. 工作单元、改动顺序和验收

### T01 — 1214 Q1_M source recipe 与封存

**改动**

- 新增 1214 recipe 和 downloader；记录 5 个 shard、tokenizer、revision 和 SHA-256。
- 不改变现有 1017 recipe。

**验收**

- 空目录下载后 5 个 shard 字节数精确等于表中数值；
- source manifest、tokenizer digest 和 READY 标记存在；
- 缺文件、错 hash、额外 mmproj/dspark 均拒绝；
- recipe 文档和脚本在 fresh process 可复现，且不依赖 1017 文件。

### T02 — material index、role closure 与 tensor census

**改动（T02 是 Q1_M 是否继续的阻塞门）**

- 运行 `prepare-deepseek-gguf-material.py` 生成 v2 index 和 role index；
- 从 native parser 导出 1214 Q1_M tensor-type census，按 class/role 统计
  `GgufTensorType`；
- 仅在 census 发现实际类型不被 native CPU 支持时修改
  `gguf-cpu-stage.cpp` 的 `edgeType()` / `gguf-cpu-swa.cpp` 的 `cpuType()` 等匿名命名空间精确映射，并新增测试；
- 保持已加入的 `Q8_0`/`IQ1_S`/`IQ2_S` 等 Q1_M tensor 精确映射；Q1_S quant preset 仍不是
  成功路径；在真实 1214 运行通过前不把 Q1_M 写成 DONE。

**验收**

- `blockCount == 40`，role closure 完整，5 shard 都被绑定；
- `--verify` 从新进程通过；
- census 给出每个 tensor 类型、出现次数、所属 class/role；
- unsupported type 在 Provider 启动前报明确错误；修改过的类型有 C++ fixture 和负例；
- Q1_S preset 不在本任务的验收/回退集合中；未知或未验证 tensor 类型必须被明确拒绝。

### T03 — prepared cache staging 与 source 删除协议

**改动**

- 使用现有 `--pipeline-material` / `--stage-pipeline-material`；
- 生成并记录 prepared-cache receipt（material/role digest、stage 层范围、物理字节、
  source inode/hash、stage 文件列表）；
- 新本地入口在运行前拒绝任何原 source 路径；
- 删除 source 后从新进程重开 Stage0/Stage1 并验证。

**验收**

- Stage0/Stage1 文件列表和字节数等于 plan；
- 原 source 删除后，prepared cache-only 的 index、role、stage、metadata 校验全通过；
- 破坏任一 stage 文件，重开在模型执行前失败；
- 磁盘 reserve 不足时 stage 在写之前失败；
- 原 source 路径存在与否不改变 prepared-cache 启动结果。

### T04 — 1214 profile/catalog 与 PP-2 cut

**改动**

- 新 CPU PP-2 profile，固定 model name、quantization、source/role metadata 路径、
  `ggufCpuLimits` 和 role resources；
- 验证 cut 20 的 `requireClosedRange(0,20)` 和 `(20,40)`；
- 若 cut 20 非法，选择一个合法 cut 并重新生成 profile，不硬编码 1017 的 cut。

**验收**

- `DI_NativeRequester --prepare-only`、`ndnsf-di cluster check` 通过；
- catalog 产生两个 Stage、正确的层范围和 state/boundary ports；
- 错误 cut、错误 metadata、错误 tokenizer digest、错误 source digest 均拒绝；
- 1214 的 two-role graph digest 与 profile 记录一致。

### T05 — CPU Provider 准备与 CPU-only 约束

**改动/复用**

- 复用 `NativeRunnerPreparation::prepareMaintainedNativeRole`、
  `nativeOpenGgufPipelineRoleMaterial`、`GgufStageRunner`；
- 两个 Provider 使用 Stage0/Stage1、`deepseek-v41-gguf-cpu`、同一 `ggufCpuLimits`
  语法和显式 `expert_tier`；
- 不修改 `NativeProviderHandler` 的授权/ACK/Selection 语义。

**验收**

- 两 Provider 均以 `NATIVE_READY` 进入执行，且 evidence 标记 device=cpu；
- 实际打开的 shard 路径全部在 prepared cache 下；
- source path 即使不存在也能启动；
- state ports、role digest、material index digest 全匹配。

### T06 — 真实 1214 Q1_M MiniNDN CPU PP-2 运行和独立 oracle

**改动**

- 新增真实模型 MiniNDN 入口和拓扑；
- 固定请求：context 64、greedy、max new tokens 3、无隐式 BOS；
- 独立 reference：固定版本的 llama.cpp CPU runner，加载同一 1214 Q1_M shard 和
  对应 tokenizer，输出同样 3 个 token 及首 token logits；
- 记录首次/重复请求的 token 序列、首 token logits 误差、wall time、每 Provider RSS、
  两 Provider 峰值和主机 `MemAvailable`。

**验收**

- 两轮请求均完成；
- 3 个输出 token 与 reference 一致；若使用 logits 门，固定容差并保留原始差值；
- 无 CUDA/CUDA-fallback 证据；无 forced cleanup；
- 主机峰值内存低于总内存减去显式预留（建议至少 32 GiB headroom，且不得 swap）；
- 记录实际 token/s 或 wall time，但本 Spec 不把 CPU 速度当成生产性能承诺。

### T07 — 删除 source 后的 repeat 与清理证据

**改动**

- 记录 source 删除前的 stage/receipt；删除 source；
- 使用同一 prepared cache 重跑 T06 至少一轮；
- 保存清理 manifest、最终 free bytes 和所需最小保留路径。

**验收**

- 删除 source 后两 Provider、Requester 和 oracle 仍全部成功；
- 没有原 source path 的 open/stat 依赖；任何尝试读取 source 的行为失败；
- 第二次运行不要求重新执行 source staging 或重新生成 material index；
- 记录最终磁盘占用：prepared cache 约 233 GiB，剩余空间满足后续运行；
- source 删除是不可逆操作，必须在 receipt 中写明原始 source 路径和保留的 index/role/
  metadata/stage 路径。

## 6. 必需测试/回归矩阵

| 层 | 用例 | 期望 |
| --- | --- | --- |
| C++ 单元 | `deepseek-v41-gguf` 现有 fixture 与 Q1_M 类型映射/拒绝用例 | 支持类型通过；未知类型在加载/执行前失败 |
| C++ 单元 | `deepseek-v41-split`/`PreparedGgufPipelineSplit` 两段 cut、全层覆盖、非法 cut | cut 20 合法；越界/分离依赖被拒绝 |
| C++ 单元 | `NativeRunnerPreparation`/`GgufStageRunner` 的 stage ABI、CPU limits、state ports | 缺 limit/错 ABI/错 state port 失败 |
| Python | `test_prepare_deepseek_gguf_material.py` 扩展 1214 5-shard、blockCount、digest、缺失/篡改 | 正确输入通过，负例在写 index 前失败 |
| 安装/工具 | `ndnsf-di-gguf-index` index/verify/stage/verify-pinned fresh process | 全部 digest 和字节匹配；source 删除后可用 |
| 真实模型 | MiniNDN CPU PP-2 Stage0/Stage1，两次请求 | 两 Provider READY，两轮请求完成，reference token 一致 |
| 资源 | RSS、MemAvailable、无 swap、磁盘峰值、prepared cache 最终占用 | 峰值低于预算，保留至少 32 GiB 内存余量；无 OOM |
| 负例 | Q1_S / 错误 Engram 类型 / 缺少 source、缺少 stage、截断 shard | 均 fail-closed，不得 fallback 到 1017 或其他量化 |

## 7. 不变量和失败边界

- 不把 `Q1_S` 当作 `Q1_M` 的 fallback；不把 `Q2_K_XL`/`Q4_K_XL` 当作回退。
- 不把 1017 的 material digest、cut、receipt 或 SHA-256 当作 1214 的证据。
- 不在 source 删除前宣称 prepared-cache-only 成功。
- 不使用 GPU、CUDA backend、mmproj 或 vision 文件来“帮助”CPU PP-2 通过。
- 任何未知 GGUF tensor type、Engram 类型不匹配、workspace 超预算、state port 不匹配、
  source path 依赖都必须报错并停止，不能默认跳过。
- `expert_tier=host` 只允许在显式、有限 `host_expert_cache_bytes` 下使用；
  推荐本地 prepared-cache 方案使用 `expert_tier=nvme`，以磁盘读取换取内存余量。
- 14 个 logical CPU 和 436 GiB 内存是当前资源快照；最终运行必须再次检查 `free -h`、
  `df -B1` 和实际 cgroup/进程限制。

## 7.1 源码审计修订记录

- 修正匿名命名空间 helper 的归属：`matrixType()`、`edgeType()`、`cpuType()`、
  `projectionType()` 不是公开类方法；它们分别位于 `gguf-cpu-expert.cpp`、
  `gguf-cpu-stage.cpp`、`gguf-cpu-swa.cpp`、`gguf-cpu-engram.cpp`。
- 修正 `PreparedGgufPipelineSplit` 的归属为 `NativeRequestCatalog.cpp`；
  `nativeBuildGgufPipelineCatalogLayout` 在 `deepseek-v41-gguf.cpp`，由
  `NativeRequestCatalog::load` 调用。
- 修正 `prepare-deepseek-gguf-material.py` 的现状描述：它不硬编码 shard 数，
  检查由调用方提供的 shard、`blockCount == 40` 和 role closure。
- 保留并强化 census 条件：Q1_S 量化 preset 不在本任务验收集合中；Q1_M 的完整
  tensor-type census 已完成，但在真实 1214 运行通过前不得把 Q1_M 宣称为可用。
- Q1_M 第五个 shard 是否就是 Engram IQ4_NL 仍属待确认事实；由 T02 从 GGUF
  metadata 和 census 决定，不能从文件名推定。
- T02 census 已完成并记录在 `evidence/q1m-tensor-census.json`：实际类型包含
  `IQ1_S`、`IQ2_S`、`Q6_K`、`Q8_0` 等；因此已经把 Q1_M 所需的精确 CPU tensor 映射加入
  本分支并完成 GGML-enabled build。此前“不加入 IQ1_S”的表述已修正：**不选择 Q1_S
  quant preset，但必须支持 Q1_M 中真实存在的 IQ1_S tensor 类型**。

## 7.2 当前执行进展与实测结果（2026-12-16/17）

状态为 **PASS**。真实 1214 Q1_M 的 prepared cache、source 删除、prepared-cache-only 重开与真实 MiniNDN CPU PP-2 请求均已完成并可复现；T06/T07 的 token、内部 mandatory 张量、logits、清理与 source 删除后 repeat 均通过；T02/T04/T05 的逐类型测试、负例、字面 READY 标记与打开 shard 路径采样已补齐（见 `evidence/real/`）。

### T01 — source recipe 与封存

- source `unsloth/DeepSeek-V4.1-Flash-1214-GGUF`、revision `d84dcdef7b153330554f89c54070152486b12b8f`、UD-IQ1_M 五 shard 共 `250,404,355,421 B`；manifest/READY/源文件 SHA 已归档。
- 2026-12-16 21:39 执行 source 删除；删除前 inode/bytes/mtime 清单与 receipt 见 `evidence/real/source-inode-manifest.pre-delete.json`、`evidence/real/t03-prepared-cache-receipt.pre-delete.json`；source 路径现已不存在。

### T02 — material index、role closure 与 census

- 1043 tensor census 见 `evidence/q1m-tensor-census.json`；blockCount 40、5 shard、role closure 完整；未使用 Q1_S preset 作为验收/回退路径。
- `deepseek-v41-gguf.cpp` 修复 metadata-only shard：0 tensor 时允许 aligned dataOffset 超出 EOF 至多 alignment-1；非空 tensor 仍报 `GGUF_DATA_OFFSET`。
- 逐类型 C++ fixture：`IndexReadsAdditionalPackedTensorTypes` 覆盖 14 种类型（含 Q1_M 的 Q8_0/Q5_K/Q6_K/IQ2_XXS/IQ2_XS/IQ1_S/IQ4_NL/IQ2_S/IQ1_M，校验名称与精确块字节）；`CpuExpertRunsPackedTripletsFromNvmeAndHost` 覆盖 Q8_0/Q4_K/Q5_K/Q6_K/IQ1_S/IQ1_M/IQ2_XXS/IQ2_XS/IQ2_S 的 NVMe/Host 执行，并以 `IQ4_NL` 负例断言 `GGUF_CPU_EXPERT_TYPE`；`IndexRejectsMalformedHeadersAndBounds` 以未知类型 999 断言 `GGUF_TENSOR_TYPE_UNSUPPORTED`；既有 F32 expert、Q8_0 stage-edge 与 metadata-only shard 测试保留。
- 已运行：`Spec273DeepSeekGguf/Index*:Spec273DeepSeekGguf/Cpu*` 共 12 cases 全部通过（log `evidence/real/spec291-t02-final-tests.log`、`t02-test-evidence.json`）。

### T03 — prepared cache staging 与 source 删除协议

- prepared cache `349,410,251,130 B`（Stage0 `209,601,186,301 B`，层 0–20；Stage1 `139,809,064,829 B`，层 20–40；各 4 shard，包含 00001 metadata）。原 `prepared-cache.json` 的 role artifactDigest 已按当前 `--pipeline-material` plan 对账为 `25e276ee…`/`2a6b777b…`（原记录为旧 `7d9c492f…`/`29879b84…`，见 pre-delete receipt）。
- source 删除后 fresh-process 校验 11 项全部通过：`pipeline-material`（all/Stage0/Stage1）、`--verify-pinned`（两段）、`--pipeline-graph`（两段）exit 0；source 路径不存在；损坏 Stage0 metadata shard 负例 exit 1 `GGUF_INDEX_MISMATCH` 且恢复；`NDNSF_DISK_RESERVE_BYTES=999999999999999` staging 负例 exit 1 `GGUF_STAGE_DISK_BUDGET` 且目标未创建。见 `evidence/real/t03-prepared-cache-fresh-verify.json`。

### T04 — profile/catalog 与 cut 20

- profile `Experiments/profiles/deepseek-v41-flash-1214-q1m-cpu-pp2.json`：quantization `iq1-m-iq4-nl`、cut 20、hidden 5120、40 层、material pin `1f8fe563…`、graph digest `a21937c1…`、stage dirs、资源限额。
- 由于旧部署根（`spec291-real-deploy`，config digest `4196ad0b…`）的 1 天证书已于 `2026-12-17T21:50:31Z` 过期，本轮用 `prepare-gguf-pipeline.py` 重新生成同 profile 的新鲜证书部署根 `/var/lib/ndnsf-di/spec291-real-deploy-2`（config digest `sha256:98cfd5f5…`；旧根与旧证据保留）；`cluster check` 返回 `CONFIGURATION_CHECKED`。
- `stage-plan.json`：Stage0 层 0–20（`25e276ee…`，`209,601,186,301 B`）、Stage1 层 20–40（`2a6b777b…`，`139,809,064,829 B`）；`service-plan.json` 两个 Stage role；oracle policy 冻结 `vocabularySize=129280`、`hiddenSize=5120`、嵌套 `layerOracle`、`promptTokens=[19923]`、cut 20；state/boundary ports 为 `h.20` 与 `pre_mix.20`，由 comparator 的 `requiredStateSlices` 强制校验并通过。
- `DI_NativeRequester --prepare-only` 正例 exit 0（`status=PREPARED`，`elapsedMs≈513`；命令与配置副本见 `t04-profile-catalog.json`/`t04-requester.base.json`）。
- 负例（均在执行前拒绝，exit 1）：
  - 错误 cut：`cuts=[19]` → `PREPARATION_FAILED … GGUF_PIPELINE_GRAPH_OPEN_RANGE: compressed KV 14 -> 19`；`cuts=[21]` → `… compressed KV 20 -> 21`。
  - 错误 metadata：空 metadata 目录 → `GGUF_OPEN_FAILED`；伪造 64-byte metadata shard → `GGUF_MAGIC`。
  - 错误 tokenizer digest：profile 中 `workload.tokenizer_digest` 错误 → `prepare-gguf-pipeline.py` 在创建 root 前抛出 `GGUF tokenizer digest mismatch`（root_created=false）。说明：`--prepare-only` 在 catalog 无 `publication.tokenizer_digest` 时仅校验格式；本 profile 路径的 tokenizer 校验发生在部署配置生成。
  - 错误 source digest：requester `catalog.source.digest` 错误 → `PREPARATION_FAILED … GGUF_PIPELINE_CATALOG_MODEL_IDENTITY`；profile `material.manifest_digest` 错误 → pipeline 抛出 `GGUF source manifest digest mismatch`。
- 详细正/负例命令与输出见 `evidence/real/t04-profile-catalog.json`。

### T05 — CPU Provider 准备与 CPU-only 约束

- 在新鲜证书部署根上以 `--debug`（`NDN_LOG` 过滤为 `*=WARN`）运行：boot `7c466514…`（wall `148.99 s`）与 strace 采样 boot `e5583957…`（wall `182.82 s`），均输出 `[223,19,223]`、comparator `matched=true`、cleanup 全 ZERO/forced=false。
- 字面 READY 标记：`stage0.log`/`stage1.log` 均包含 `NDNSF_DI_NATIVE_PROVIDER_READY provider=… activeRoles=1`、`NDNSF_DI_PROVIDER_BOOT_READY`、`NDNSF_DI_PROVIDER_STAGE stage=RUNNER_READY`以及 `NDNSF_DI_EXECUTION_EVIDENCE_OBSERVED`；后者记录 `device.kind=cpu`、`device.id=0`、`cudaVisibleDevices=""`、`cpuFallbackUsed=false`、`realCompute=true`、`runnerKind=deepseek-v41-gguf-cpu`、`executionCompleted=true`、`artifactDigests` 与 `planDigest`（见 `t05-readiness-evidence.json` 及 `spec291-t05-{7c46,e558}-stage0/1.log`）。
- 打开的 shard 路径采样：对 boot `e5583957…` 用 `strace -f -e trace=openat` 捕获全部 `.gguf` openat；9 个唯一路径全部位于 prepared cache 的 `Stage0/Stage1` 与 `prepared/metadata` 下，`source/` 引用为 0，失败的 `.gguf` openat 为 0（摘要 `t05-shard-openat.json`；完整日志保留在 `work/t05-openat.log`）。
- 角色/材料摘要匹配：Stage0 artifact `25e276ee…`、Stage1 artifact `2a6b777b…`、model manifest `b3e46a79…`、material index `1f8fe563…`；`sourceExists=false`；两 Provider `providerBootId` 分别为 `1797545749527614`/`1797545749551145`（7c46）与 `1797545948078700`/`1797545948097451`（e558）。state ports `h.20`/`pre_mix.20` 由 comparator 校验通过。`openChecks` 为空。

### T06 — 真实 MiniNDN CPU PP-2 与独立 oracle

- 独立 oracle：llama.cpp b11870 CPU runner（`work/oracle-first`；删除 source 后另用 prepared Stage0/Stage1 硬链接视图运行 `work/oracle-post-delete`），prompt `[19923]`、cut 20、context 64、max new 3、greedy、无 BOS、EOS 1，均输出 `[223,19,223]`。
- 最终 clean build（移除调试导出后重新构建并安装）真实运行，同一 deployment、CPU PP-2、无 CUDA/fallback：
  - T06 run A boot `e70ba673…`：首请求与 repeat 均 `[223,19,223]`，wall `150.18 s`，cleanup 全部 ZERO、forced=false。
  - T07 repeat run B boot `a45d4f57…`：首请求与 repeat 均 `[223,19,223]`，wall `150.56 s`，cleanup 全部 ZERO、forced=false。
  - 两次运行 `ndnsf-di-gguf-compare` 均为 `matched=true, matchedEpochs=3`（exit 0），token、阶段层 mandatory 张量、状态边界与 final 结果均在 policy 容差内；证据 `comparator` 输出见 `t06-run-comparison.json`。
  - 新鲜证书根 `spec291-real-deploy-2` 上另跑 T05 debug boot `7c466514…`（`[223,19,223]`，wall `148.99 s`，comparator matched）与 strace boot `e5583957…`（`[223,19,223]`，wall `182.82 s`，comparator matched）；均满足 token 与内部张量一致性。
- SWA 重做要点（`gguf-cpu-swa.cpp`）：
  - raw 路径：F16 K/V 直接传入 flash attention（reference raw 路径同为 F16 K/V；6 线程下 `n_kv<512` 走 one-chunk，mask 只留可见 raw 行）。
  - compressed 路径：按 reference 布局构造 `n_kv = rawNkv + compNkv` 的 F16 K/V 与 mask；context 64 时 `rawNkv=256`、`compNkv=256`、总 `n_kv=512`，mask 零位与 reference 一致（`step0 [0,256]`、`step1 [0,1,256,257]`、`step2 [0,1,2,256,257,258]`）；可见 raw 行放在 `0..visibleRaw-1`，可见 compressed 行按升序放在 `rawNkv..rawNkv+visibleComp-1`，其余行填零且 mask=-inf。
  - K/V 使用 F16，且 `n_kv=512` 触发 flash attention split-KV 路径（6 线程、per-chunk F16 累加后 F32 归并、sink 在 chunk0 应用），与 reference 的 `use_split_kv_path` 结构一致。
- 探针验证（`t06-swa-probe.json`）：9 位精度 reference 输入下，layer 0（raw）、layer 2（CSA ratio 2，`n_kv=512`）、layer 20（HCA ratio 1，`n_kv=512`）在 steps 0/1/2 的 native 输出对 reference `attn_out` 均为 `max=0, nd=0`；最终 clean build 复验同样逐位一致。此前 6 位有效数字 JSON 引用输入曾产生 0.019 的假差异，已由 9 位精度捕获排除。
- 分层/ logits 原始差异（run A；对 oracle-first 的 129 个 mandatory 张量）：三个 epoch 的 `ffn_moe_topk` 全部整数一致（`topkDiffCount=0`）；`ffn_moe_weights_scaled` 最大差约 `5e-10`；`ffn_shexp` 最大差约 `5e-8…4.5e-7`；engram 最大差约 `5e-9`；logits maxabs 约 `5e-8`，三个 epoch 的 argmax 均与 reference 一致（223/19/223）。这些量级为 JSON 9 位捕获精度/浮点末位差异，远小于 comparator 容差（1e-4/1e-3）。
- 历史失败记录（保留不删除）：预对齐 boot `1fb0b7aa…` 两请求 `[271,271,271]`；首次算术对齐 boot `94e46880…` `[223,19,201]`；F16-V 不完整实验 boot `12b52534…`/`bf723379…` `[223,643,27]`；回退后旧 product boot `281708d4…` `[223,19,201]`。旧的首失败边界（layer0 raw/compressed 归约顺序差异，以及 layer20 HCA 在缺少 pad/split-KV 时的 1.43e-6 残差）已在本次 SWA 重做中消除。
- 资源/清理：对齐运行 monitor（`spec291-t06-aligned-monitor.jsonl`）记录 `memTotal=468,968,001,536 B`、最小 `MemAvailable=457,581,707,264 B`（headroom 远大于 32 GiB）、`swapTotal=0`、最小 `diskAvail=320,011,698,176 B`；max provider RSS `1,195,077,632 B`（ps 命令行匹配得到的上界）、max total RSS `1,512,808,448 B`。早先原始基线 monitor（min MemAvailable `457,119,424,512 B`，max provider RSS `1,175,392,256 B`）保留在历史字段。OOM 未发生，无 forced cleanup。

### T07 — 删除 source 后的 repeat 与清理证据

- 删除前已归档 source inode/hash 清单、pre-delete prepared-cache receipt；删除只执行 `source/`（helper `prepare-deepseek-gguf-cache.py --delete-existing-source --delete-source`，exit 0），保留 index/role/metadata/tokenizer/Stage0/Stage1。
- 删除后 oracle：从 prepared Stage0/Stage1 五 shard 的硬链接视图（`work/oracle-shards-post-delete`）运行 reference，输出 `[223,19,223]`（与删除前 oracle 一致）；oracle 不读取原 source 路径。
- 删除后 prepared-cache-only 校验 11 项通过（见 T03）；同一 deployment 在最终 clean build 下完成两轮运行：T06 run A `e70ba673…`（两请求 `[223,19,223]`）与 T07 repeat run B `a45d4f57…`（两请求 `[223,19,223]`），两次 comparator 均 `matched=true, matchedEpochs=3`，exit 0，cleanup 全部 ZERO、forced=false；未重新 staging 或重建 material index，未读取 source 路径。
- 最终磁盘：prepared cache `349,440,568,125 B`（含 metadata/tokenizer，16 files）；删除后文件系统 free `319,743,565,824 B`（对齐运行期间最小 `diskAvail=320,011,698,176 B`；retention 记录见 `evidence/real/t07-retention.json`）；source 删除不可逆，原始路径与保留路径写入 `t07-source-delete-receipt.json`。
- T07 验收通过：source 删除后两 Provider、Requester 与 oracle 均成功；输出与独立 reference 一致（`[223,19,223]`）；无 source path 依赖；不重新 staging/重建 index；清理与保留记录完整。
- 新鲜证书根上的两轮 post-delete 运行（`7c466514…` debug、`e5583957…` strace repeat）同样为 `[223,19,223]` 且 comparator matched；source 路径仍不存在，未重新 staging/重建 material index。

### 残余说明（非验收阻塞）

- 全量 `spec273-deepseek-gguf`（除 Index/Cpu focused 外）未在本轮逐项重跑；T02 的逐类型覆盖以 Index/Cpu 12 cases、Q8_0 stage-edge/F32 expert 既有用例、全部 Q1_M 类型的 index/expert 新用例及真实 T06 运行为准。
- 旧部署根 `spec291-real-deploy` 的证书已过期；其历史运行/证据保留，当前 PASS 证据来自新鲜证书根 `spec291-real-deploy-2`；两套根的 config digest 分别为 `4196ad0b…`（历史）与 `98cfd5f5…`（当前）。
- T05 的 READY 标记与 openat 采样在 `--debug`（`NDN_LOG=*=WARN`）与 `strace` 条件下取得；T06 的性能数值仍以不带 debug/strace 的 clean build 运行（`e70ba673…`/`a45d4f57…`，wall `150.18/150.56 s`）为准，debug/strace 运行的 wall（`148.99/182.82 s`）不作为性能值。
- 未修改 1017/Qwen/其他非 DeepSeek 路径的既有接口或证据；未放宽 oracle、未替换 reference。

## 8. 完成判据（Definition of Done）

当且仅当以下全部成立，本 Spec 的实现和资格工作才算完成：

- T01—T07 的所有必需验收通过，且每个失败例都保留首失败边界；
- 1214 Q1_M 的 5 shard recipe、material index、role index、prepared Stage0/Stage1
  和 prepared-cache receipt 可复现；
- 删除原 source 后，CPU PP-2 两 Provider 仍能完成首次和重复请求，输出与独立 reference
  一致；
- 没有修改或破坏 1017、Qwen 或其他非 DeepSeek 路径的既有行为和证据；
- 最终记录包含实际内存峰值、磁盘前后值、命令、digest、adapter/Runner 身份、oracle
  差异和是否发生 OOM/forced cleanup；
- 若任一条件未满足，状态保持 `PARTIAL`/`BLOCKED`，不得写成“Q1_M 已可推理”。

**当前状态说明（2026-12-17）**：本 Spec 状态为 **PASS**。T01–T07 的验收已具备证据：真实 CPU PP-2 输出 `[223,19,223]` 与独立 reference 一致、comparator `matched=true, matchedEpochs=3`、source 删除后 repeat 成功、T02 逐类型测试与 T04/T05 负例/字面 READY 标记/shard openat 采样均已补齐。上述结论限定于本 Spec 的 prepared-cache CPU PP-2 推理与给定 workload；不等于对 Q1_M 质量、速度或其它部署拓扑的承诺。
