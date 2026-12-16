# Spec 290 — Qwen3-0.6B INT4 在 PP-2 逐层切分与多网络状态下的测量方案（修订版 v2）

状态：方案和文档已按已执行证据修订；诊断实验、受控顺序验证和 ACK 边界实验已完成；
**正式 3 次重复矩阵尚未执行**。当前所有图像和统计仍标记为 provisional，不作为正式性能结论。

## 目标

测量 `qwen3-0.6b-int4` 在 PP-2（两个 Provider、两层流水）下，第一段持有 `k` 层、
第二段持有 `28-k` 层时的端到端时延和传输成本随 `k` 的变化；同一批切分分别放到
带宽、链路时延、丢包率不同的 NDN 星型网络中。模型、后端、输入、输出 oracle、CPU
资源和请求安全保持固定，不用其他模型或不同输入代替。

| 维度 | 取值 | 说明 |
| --- | --- | --- |
| 模型 | `qwen3-0.6b-int4`（`qwen3-0.6b-int4-frozen-export`） | 使用 `Experiments/recipes/qwen3-0.6b-int4.json` 的封存工件和 revision |
| 切分 | `k=1..27`，`/LLM/Pipeline/Stage/0` 持 `[0,k)`，`/LLM/Pipeline/Stage/1` 持 `[k,28)` | 共 28 层；`k=14` 便于与 PP-14 对照 |
| 后端 | `onnxruntime-cpu` | 本机 CPU |
| 链路带宽 | `1000 Mbps`、`10 Mbps` | 每条叶节点到 router 的链路；MiniNDN `bw` 以 Mbps 计 |
| 链路时延 | `1 ms`、`10 ms`、`30 ms` | 每条链路单向传播时延；跨 router 两跳为两倍单链延迟 |
| 链路丢包 | `0%`、`0.01%`、`1%` | MiniNDN/TCLink `loss` 参数，按百分数配置 |
| 网络组合 | `2 × 3 × 3 = 18` 个状态 | 主矩阵配置单元为 `27 × 18 = 486` |
| 拓扑 | 星型：`requester`、`provider0`、`provider1` 各只连 `router` | 叶节点通信经过 router 两跳；router 也是 MiniNDN 拓扑节点 |

## 固定输入和部署配置

1. 节点和星型拓扑参照 `Experiments/profiles/qwen06b-wired-star-cpu.json`；模型、请求身份、
   预算和 fixture 由 `prepare-qwen-placement-profile.py` 从其基 profile
   `qwen06b-tp-cpu.json` 生成。固定 fixture 为同一 prompt 两轮，每轮 24 个输入 token、
   32 个新 token 上限。
2. 每个 `k` 的 catalog 必须通过 native 派生入口生成，不能手改 PP-14 模板：
   `DI_NativeRequester --derive-qwen-layouts`，`layer_counts=[k,28-k]`、
   `tensor_degrees=[1,1]`；结果须包含两个 Stage 角色、`layer_ranges`、新的
   `graph_digest`、按角色的 artifact digests、state 绑定和资源行。用
   `qwen_catalog_layout.validate_catalog_layout` 和 `ndnsf-di cluster check` 校验。
   27 层大 stage 使用 `max_assembled_bytes=2,957,684,736`（`3 × max_source_bytes`）；
   默认 1088 MiB 在 `k=27` 实测触发 `DI_NATIVE_ONNX_MATERIAL_LIMIT`。该数值必须写入
   profile/deployment digest。
3. 每个网络状态生成 `Experiments/Topology/spec290-star-<bw>-<delay>-<loss>.conf`，
   三条叶到 router 链路全部使用同一组 `bw`、`delay`、`loss`；deployment 绑定绝对
   topology 路径和 `sha256:` 摘要。
4. 每个单元必须使用新的 deployment；MiniNDN 需要 root，准备和启动使用同一 root 身份，
   work-root 位于 root 拥有、可验证的目录（模式 0700 或满足同样的祖先可信条件）。
   启动使用安装后的 `ndnsf-di cluster up --timing`；配置检查使用
   `ndnsf-di cluster check`；清理使用成功清理或 `cluster down`。
5. 独立 oracle 使用安装前缀的
   `multiturn-oracle --deployment-state <state.json> --require-multi-token --model-reference`
   （或同义 wrapper）。没有 timing selection/progress 标记时 oracle 会以
   `independent-onnx-unselected-role` 失败；因此正确性验证运行保留 `--timing`，并使用
   timing 数据。`--performance-only` 对 independent local profile 已实测被拒绝。
6. 计时定义固定为两轮 fixture：冷轮 `e2e_cold_ms`、暖轮 `e2e_warm_ms`。网络状态矩阵
   使用 warm e2e 作主要排名指标；冷启动必须单独实验，不能与 warm-cache 网络敏感性
   混为一表。

## 正式实验协议（修订版）

### E0 — 冷启动基线

- 网络：`1000 Mbps / 1 ms / 0% loss`。
- 切分：全部 `k=1..27`。
- 每个单元独立 deployment、空 Provider artifact cache、串行执行、3 次重复。
- 当前已有 27 个基线冷启动单元各 1 次 `COMPLETE`（T1 基线），但尚未完成 3 次正式重复。

### E1 — warm-cache 网络敏感性矩阵

- 切分和网络：`27 × 18 = 486` 个单元。
- 每个 `k` 预置已封存的 Provider artifact cache；每个单元仍使用全新的 deployment。
- **必须串行执行**（`--workers 1`），或在独立主机/严格 CPU 隔离下运行；固定执行顺序并
  记录并发度。并发批次只用于吞吐/探索性结果，不作为正式时延结论。
- **每个单元 3 次独立重复**，报告 `n`、中位数、IQR、最小值、最大值、均值和标准差；
  不得用单次 T1 样本选择最优切分。
- ACK 收集窗口使用 `ack_timeout_ms=5000`（见下文失败协议）；该参数记录在 deployment 中。
- 失败、超时、缺失和 admission rejection 均保留为具名结果，不画成零时延，不从缺失
  单元推断最优 `k`。

### E2 — 稳定性与 admission

- 基线网络的全部 27 个切分和每个网络状态的最优/最差切分各重复 3 次，作为 E1 之外的
  独立确认；若 E1 已完整执行 3 次重复，可把 E1 样本用于主排名，把 E2 作为独立复核。
- admission failure rate 作为独立指标报告：
  `失败次数 / (成功次数 + 失败次数)`，并记录失败阶段（ACK、placement、执行、清理）。
- 只有全部成功且满足 oracle 校验的单元才进入时延排名；缺失/失败单元必须显式标注。

## 指标

| 指标 | 边界 | 用途 |
| --- | --- | --- |
| `e2e_warm_ms` | 第二轮请求提交到最终 token 完整返回 | 主要排名指标 |
| `e2e_cold_ms` | 第一轮同类边界，包含首次加载，单列 | E0 冷启动 |
| `ttft_ms` / `decode_ms_per_token` | 首 token 与逐 token 区间 | 计算/传输解释 |
| `front_compute_ms` / `back_compute_ms` | Provider 执行区间 | 计算均衡 |
| `activation_transfer_ms` / `feedback_transfer_ms` | 跨 Provider 数据/反馈区间 | 网络敏感性解释 |
| `wire_bytes` / `signed_data_count` | 跨 Provider 实际对象 | 传输账本 |
| `sync_fetch_wait_ms`、`retries`、`timeouts` | SVS/ACK/获取边界 | 失败和高延迟解释 |
| `cpu_seconds`、`peak_rss_bytes` | 进程统计 | 资源漂移 |
| `admission_failure_rate` | 单元级 admission 结果 | 独立可靠性指标 |

## 已执行证据（诊断性，不是正式结论）

### T0 与基线诊断

- 修复 `NativeCanonicalOnnxAssembler` 的 materialized worker `layerBegin/layerEnd`
  冲突并重新安装后，`k=1,14,27` 均 `COMPLETE` 且 oracle PASS；27 个基线冷启动单元
  全部完成。
- 修复依据和原始日志保留在 `evidence/qwen06b-pp2-ack5000-diagnostic.log`、
  `evidence/qwen06b-pp2-ack5000-state.json` 及本记录。

### T1/T2 诊断批次

- T1：486 个单元全部尝试；432 个 `COMPLETE` + oracle PASS，54 个具名失败。失败全部
  发生在 `1%` 丢包状态，主要是 requester ACK 收集/固定 placement admission 失败
  (`DI_NATIVE_NO_FEASIBLE_CANDIDATE`)；失败分布见
  [qwen06b-pp2-summary.json](evidence/qwen06b-pp2-summary.json)。
- T2：183 个任务，167 个完成、16 个失败；基线 81/81 完成，失败均位于 1% 丢包状态。
- 该批次的非基线 T1 与 T2 使用最多 8 个并发 MiniNDN 单元（尾部辅助 worker 使峰值约
  11 个）；因此只能作为诊断/探索数据。
- 非基线 T1 使用预热的 per-k Provider cache；只有 27 个基线单元是空缓存冷启动证据。

### 受控顺序验证（2026-12-15）

串行、每次一个 MiniNDN deployment、`ack_timeout_ms=5000`、warm Provider cache：

- 基线 1 Gbps/1 ms/0% 的 `k=1,14,27` 各 3 次 warm 结果：

  | k | 三次 warm (s) | 均值 (s) | 标准差 (s) |
  | --- | --- | --- | --- |
  | 1 | 4.935, 5.433, 5.304 | 5.224 | 0.258 |
  | 14 | 5.984, 5.578, 5.178 | 5.580 | 0.403 |
  | 27 | 5.465, 5.782, 5.677 | 5.641 | 0.162 |

  同一基线网络下原 T2 并发均值为 `5.962/5.457/5.463 s`；顺序与并发的差异和重复内
  标准差同量级，说明当前单个样本不足以确定最优 `k`。
- 1% 丢包 ACK 抽样：6 个不同失败状态各取一个单元，5/6 `COMPLETE`；一个
  `k01-bw10-d30ms-l1` 在 ACK 收集后仍然在 `NativeV3Placement` capacity 检查失败
  (`placement exceeds Provider host, staging or CPU capacity`)。
- ACK 窗口补充试验（单次串行，不是完整矩阵）：
  - `k04-bw1000-d1ms-l1`：`1000 ms` 失败（ACK candidateCount=1）、`3000 ms` 完成、
    `5000 ms` 失败（ACK candidateCount=0）；
  - `k01-bw10-d30ms-l1`：`1000/3000/5000/7000 ms` 在该次 sweep 中均完成；此前另一个
    `5000 ms` 复测曾在 placement capacity 失败。
  因此 5 s ACK 窗口不是确定性修复；ACK 丢失、迟到和 placement 资源证据问题都可能在
  1% 丢包下发生。需要 production 侧 ACK 重新获取/Provider ACK 重发和 placement
  capacity/资源证据生命周期的修复；不能在实验脚本里继续单调加长超时。

证据：

- [顺序验证 JSON](evidence/qwen06b-pp2-sequential-validation.json)
- [顺序验证日志](evidence/qwen06b-pp2-sequential-validation.log)
- [ACK sweep JSON](evidence/qwen06b-pp2-ack-sweep.json)
- [ACK sweep 日志](evidence/qwen06b-pp2-ack-sweep.log)

### 当前图像

- [冷启动基线图](evidence/qwen06b-pp2-cold-baseline.png) 与
  [冷启动 CSV](evidence/qwen06b-pp2-cold-baseline.csv)：27 个切分的 cold/warm baseline。
- [warm-cache 网络敏感性诊断图](evidence/qwen06b-pp2-warm-e2e.png) 与
  [CSV](evidence/qwen06b-pp2-warm-e2e.csv)：18 个状态的 27 点曲线、T2 重复误差条和
  T1 失败标记；标题标明 provisional。
- [6 面板网络因子对比图](evidence/qwen06b-pp2-warm-e2e-grid.png)：同一张图中
  下 x=`k`（Stage 0 层数）、y=`e2e_warm`（秒）；行=链路时延（1/10/30 ms）、
  列=带宽（1000/10 Mbps）、每面板 3 条线=丢包率（0/0.01/1%）。左上角的
  `1 Gbps/1 ms/0%` 作为黑色加粗 baseline，其余状态按相同坐标比较；红色叉表示
  T1 失败/缺失，不能当作 0 秒。
- [单 panel 按切分着色图](evidence/qwen06b-pp2-warm-e2e-by-k.png)：x=网络状态
  （baseline 在第一个位置），y=warm e2e；每种颜色/每条线对应一个切分 `k=1..27`，
  色条给出 `k` 映射；失败/缺失位置断线并用红叉标记。28 层的 PP-2 只有 27 个
  两个 stage 均非空的合法切分（`k=1..27`）；若加入空 stage 的 `k=0` 或 `k=28`
  则会变成 29 个端点且不是现有矩阵的合法配置。
- [主方向建议图：x=k，y=warm e2e，不同网络状态为曲线](evidence/qwen06b-pp2-warm-e2e-conditions.png)：
  baseline `1 Gbps / 1 ms / 0%` 为黑色粗线；带宽×时延用颜色、丢包率用
  实线/虚线/点线；红色叉为失败/缺失。该方向把切分作为连续自变量、网络状态作为
  曲线，比“x=网络状态、颜色=k”的转置图更符合主分析问题。
- [机器可读汇总](evidence/qwen06b-pp2-summary.json) 明确标记 `qualification` 为
  `diagnostic-provisional`。

## 结论和当前限制

- 定性上，时延随链路时延/带宽/丢包变化的曲线形态符合预期；但并发批次、warm-cache
  设置、单次 T1 样本和 1% 丢包失败率使当前 `best k` 和定量排名不能作为正式结论。
- 5 s ACK 窗口只覆盖了一部分 ACK 丢失场景；ACK sweep 显示仍可出现 candidateCount=0
  或 placement capacity 失败，故 production 代码修复尚未完成。
- 完整正式 E0/E1/E2 矩阵尚未执行；预计需要大量串行 MiniNDN 单元运行，必须在独立
  运行时段或严格隔离环境中完成。

## 交付物与验收条件

已存在的输入与工具：

- 27 份 native 派生 catalog/profile；486 份矩阵 local profile（external work/input
  root：`/home/tma1/NDN/spec290-work/matrix-profiles`）；
- 18 份星型拓扑：[Experiments/Topology](Experiments/Topology) 下 `spec290-star-*.conf`；
- [run_qwen06b_pp2_matrix.py](Experiments/run_qwen06b_pp2_matrix.py)、
  [run_qwen06b_pp2_t2.py](Experiments/run_qwen06b_pp2_t2.py)、
  [plot_qwen06b_pp2.py](Experiments/plot_qwen06b_pp2.py)；
- 本记录的诊断/验证证据、冷/暖图、JSON/CSV 汇总。

正式验收必须满足：

1. E0 冷启动基线 27×3 完成且全部 oracle PASS；
2. E1 warm-cache 27×18×3 完成，串行或严格隔离执行，记录每单元 3 次样本、失败率和
   admission 边界；每个失败单元有具名失败，不画成零时延；
3. E2 独立稳定性确认完成，并报告 median/IQR/min/max/样本数；
4. 用同一结构化结果重新生成冷/暖分离图和汇总 JSON；当前 provisional 图不进入正式
   验收；
5. 在 5 s ACK 仍未通过的单元上完成 production ACK 重试/重发或 placement capacity/
   资源证据修复，并记录修复前后边界。

## 5 次顺序重复试点与完整矩阵决策（2026-12-15）

按修订协议增加了一轮**每次新 deployment、串行、ACK 5000 ms** 的 5 次重复试点：

- Baseline `1 Gbps / 1 ms / 0% loss`：

  | k | 完成/尝试 | 5 次 warm (s) | mean (s) | median (s) | sd (s) | mean 95% CI ± (s) |
  | --- | --- | --- | --- | --- | --- | --- |
  | 1 | 5/5 | 4.935, 5.434, 5.304, 5.574, 5.530 | 5.355 | 5.433 | 0.257 | 0.319 |
  | 14 | 5/5 | 5.984, 5.578, 5.178, 5.844, 5.731 | 5.663 | 5.731 | 0.309 | 0.384 |
  | 27 | 5/5 | 5.465, 5.782, 5.677, 5.617, 5.739 | 5.656 | 5.677 | 0.124 | 0.154 |

  3 次到 5 次的 mean 仍可移动约 `0.01–0.13 s`，5 次重复的 95% CI 约为 `0.15–0.38 s`；
  对多数相邻 `k` 的差异仍不够稳定。

- 1% 丢包代表单元（每单元 5 次串行尝试，不自动重试）：

  | 单元 | 完成/尝试 | 成功 warm (s) | mean (s) | median (s) | sd (s) | failure rate |
  | --- | --- | --- | --- | --- | --- | --- |
  | `k=4, 1000M/1ms/1%` | 2/5 | 10.295, 10.654 | 10.475 | 10.475 | 0.254 | 60% |
  | `k=14, 1000M/1ms/1%` | 2/5 | 15.414, 21.001 | 18.207 | 18.207 | 3.951 | 60% |
  | `k=1, 10M/30ms/1%` | 4/5 | 16.269, 19.160, 20.211, 16.122 | 17.940 | 17.715 | 2.061 | 20% |

  这些均值只基于 2–4 个成功样本；n=2 的 95% CI 不可用于精确比较。1% 丢包的失败仍
  同时包含 ACK/placement 边界，不能当作稳定时延样本。

**决策：不启动完整 486×5 矩阵。** 当前 5 次重复仍不能给出稳定的逐 k 曲线；1% 状态
的 admission failure 尚未修复。下一步应先修复 production ACK/placement 失败，并在
正式设计中使用配对/分块重复（或至少 7–10 次重复的受控子集）来估计所需样本量；
在此之前不把当前 T1 单次图或 5 次试点当作正式矩阵结论。

证据：

- [5 次重复试点图](evidence/qwen06b-pp2-repeat-pilot.png)
- [5 次重复试点 CSV](evidence/qwen06b-pp2-repeat-pilot.csv)
- [5 次重复试点 JSON](evidence/qwen06b-pp2-repeat-pilot.json)
- [更新后的网络状态主方向图](evidence/qwen06b-pp2-warm-e2e-conditions.png)

## 1% 丢包机制修复与 T1 补跑（2026-12-15 补充）

诊断 5 次重复试点中的失败边界后，确认原来的断线主要不是时延缺失，而是丢包下
resource-observation/offer 链路缺少恢复机制。已修复并重新安装 native 组件：

1. **V4 observation offer 的传输**：原先 offer 以单独对象发布，requester 对对象只发
   一次 Interest（1 s timeout）；1% 丢包下该 Interest 丢失后 placement 缺少
   resource evidence，`facts=0`，报 `placement exceeds Provider host, staging or CPU
   capacity`。现在 ACK 优先携带 inline V4 offer，对象 reference 仅作为包长 fallback；
   对 reference fetch 增加 3 次有界并发尝试（2 s/次）。
2. **观察值 freshness**：5 s 的 provider offer/observation TTL 在 10 Mbps/30 ms/1%
   状态下会被 ACK 延迟超过；现将 `offerTtlMs`、`telemetryMaxAgeMs` 和
   `MAX_PROVIDER_OBSERVATION_AGE_MS` 扩展到 30 s（仍随请求 deadline 约束）。
3. **fixed-source 读取**：fixed role 的加密 source 分段读取在单个 segment 丢失后会
   使 stream 失败；现在在 source deadline 内最多重试 3 次再失败。

验证结果：

- `k=4, 1000M/1ms/1%`：修复后 5/5 次顺序重复全部 `COMPLETE`（之前为 2/5）。
- `k=14, 1000M/1ms/1%`：修复后 5/5 次顺序重复全部 `COMPLETE`（之前为 2/5）。
- `k=1, 10M/30ms/1%`：修复后 5/5 次顺序重复全部 `COMPLETE`（之前为 4/5）。
- 对原 T1 的 54 个 1% 失败单元逐单元补跑：54/54 `COMPLETE`；当前 T1 有效结果为
  486/486 `COMPLETE`。原始失败结果保留在 `t1/`，补跑结果在 `t1-repair/`，绘图脚本
  覆盖读取补跑结果；因此图上的 1% 曲线已连续连接，不再使用断线。
- T2 原来的 16 个失败仍保留在诊断记录中；本次没有重新计算 T2 选择/完整重复。
- 证据日志：`/tmp/spec290-t1-repair.log` 的运行结果和 `t1-repair/` 结果目录。

重新生成的图：

- [修复后的单 panel 方向图](evidence/qwen06b-pp2-warm-e2e-conditions.png)
- [修复后的 6 面板图](evidence/qwen06b-pp2-warm-e2e-grid.png)
- [修复后的 18 面板图](evidence/qwen06b-pp2-warm-e2e.png)

说明：这确认了 1% 丢包的机制恢复能力，也补上了 T1 缺失点；但由于 T1 修复单元是在
原诊断并发批次下补跑的，且 T2 尚未重跑，结果仍不是最终的单机串行 3 次重复正式矩阵。

## 1% 丢包机制修复与 T1 补跑（2026-12-15 补充）

诊断 5 次重复中的失败边界后，确认失联主要来自丢包下 observation/resource 传输缺少恢复路径，
不是单纯的时延测量噪声。已修复并重新安装 native 组件：

1. **V4 placement offer 传输**：原先 V4 offer 以单独 NDN 对象发布，requester 只发一次
   fetch Interest（超时后无恢复）；1% 丢包下该对象丢失会让 placement 缺少 resource facts，
   `facts=0`，报 `placement exceeds Provider host, staging or CPU capacity`。现在 ACK 优先
   携带 inline V4 offer，对象 reference 仅作为包长 fallback；reference fetch 在 2 s timeout
   下最多并发尝试 3 次。
2. **observation freshness**：5 s 的 offer/observation TTL 在 `10 Mbps / 30 ms / 1%` 下会被
   ACK 延迟超过；`offerTtlMs`、`telemetryMaxAgeMs` 与 `MAX_PROVIDER_OBSERVATION_AGE_MS`
   已扩展到 30 s，仍受请求 deadline 约束。
3. **fixed-source 读取**：fixed role 的加密 source 分段读取在单个 segment 丢失时会令
   stream 失败；现在 source deadline 内最多重试 3 次后再失败。

验证：

- `k=4, 1000M/1ms/1%`：5/5 次顺序重复 `COMPLETE`（原为 2/5）。
- `k=14, 1000M/1ms/1%`：5/5 次顺序重复 `COMPLETE`（原为 2/5）。
- `k=1, 10M/30ms/1%`：5/5 次顺序重复 `COMPLETE`（原为 4/5）。
- 原 T1 的 54 个 1% 失败单元按单元补跑：54/54 `COMPLETE`。T1 有效结果现为
  486/486 `COMPLETE`；原始失败仍保存在 `t1/`，修复结果在 `t1-repair/`，绘图脚本合并
  修复结果，因此 on-figure 的 1% 曲线已连接。
- T2 原 16 个失败仍保留；本次没有重新计算 T2 选择或重跑 T2。

图件已按修复后的 T1 结果重新生成；T2 未重跑，因此图仍标为 provisional、并非完整正式矩阵。


## 10 次重复代表单元试点（2026-12-15 补充）

按受控试点方案，在已有 5 次代表单元结果基础上追加 5 次串行重复，形成每单元最多
10 次观测（新结果在 `validate-10/`）。统计和绘图脚本：
`Experiments/plot_qwen06b_pp2_repeats.py`（读取 `qwen06b-pp2-repeat-pilot-10.*`），
main 图件也改用这些 10 次代表单元统计。

| 单元 | complete/attempts | mean | median | sd | 95% CI 半宽 |
| --- | ---: | ---: | ---: | ---: | ---: |
| baseline k=1, 1000M/1ms/0% | 10/10 | 5362.86 ms | 5399.30 ms | 176.74 ms | 126.43 ms |
| baseline k=14, 1000M/1ms/0% | 10/10 | 5725.88 ms | 5776.46 ms | 223.42 ms | 159.82 ms |
| baseline k=27, 1000M/1ms/0% | 9/10 | 5572.79 ms | 5615.44 ms | 181.39 ms | 139.43 ms |
| 1% k=4, 1000M/1ms | 10/10 | 12333.98 ms | 12305.42 ms | 1607.20 ms | 1149.64 ms |
| 1% k=14, 1000M/1ms | 9/10 | 11535.88 ms | 11813.19 ms | 1898.43 ms | 1459.26 ms |
| 1% k=1, 10M/30ms | 10/10 | 19342.30 ms | 19202.78 ms | 2063.67 ms | 1476.16 ms |

5 次到 10 次的 CI 有下降（例如 baseline k=1 为 318.75 ms → 126.43 ms），但
1% 的 k=14/k=1 仍有明显长尾与约 1.46–1.48 s 的半宽，10 次平均不能使 1% 曲线真正
平滑。两次失败分别保留：

- baseline k=27：`NATIVE_STREAM_ORACLE_FAILED: terminal event missing`（1/10）。
- 1% k=14：5 s ACK 窗口内只收到一个候选，随后
  `DI_NATIVE_NO_FEASIBLE_CANDIDATE`（1/10）；这仍是 1% 丢包下的 admission 失败，
  说明修复机制降低了 placement/source 失败，但不能把 5 s ACK 窗口内的丢包影响降到零。

已更新图件：

- [10 次重复 stability pilot](evidence/qwen06b-pp2-repeat-pilot-10.png)
- [10 次代表单元参与的主方向图](evidence/qwen06b-pp2-warm-e2e-conditions.png)

T2 仍未重跑，正式全矩阵仍未做 10 次串行重复。


## 图例与交换数据量说明（2026-12-15 补充）

- `qwen06b-pp2-warm-e2e-conditions.*` 的右侧图例已改为单列竖排（`ncol=1`），字体增大到 10 pt，并用增大的 `labelspacing` 占据右侧上下空间；18 条网络状态曲线按顺序纵向排列。标题第三行直接写明每 2-turn trial 的平均交换量。
- 交换量数据来自 T1 的 `provider_statistics` 中 `workStatistics.transfers` 的 sender 侧
  `direction=send` 记录（每个 sender 只计一次，避免 receiver 重复计数），并统计
  provider `runtimeMetrics` 末尾累计的 control 计数器。单个 cell 含 4 个 request
  record（2 Provider × 2 turn）和 130 个 send transfer。

全 T1（486 cells）的均值：

| 指标 | 每 2-turn trial | 每 turn |
| --- | ---: | ---: |
| activation tensor payload (`tensorBytes`) | 903,090 B = 0.861 MiB | 451,545 B |
| NDN wire bytes (`wireBytes`, tensor transfers) | 1,187,366.79 B = 1.132 MiB | 593,683.40 B |
| wire overhead over tensor payload | 284,276.79 B = 0.271 MiB | 142,138.40 B |
| Provider control counters (cumulative final per request record) | 701,376 B = 0.669 MiB | 350,688 B |

`activation tensor payload` 是应用层 tensor 数据；`NDN wire bytes` 是该批 tensor 传输实际经过的 wire bytes（含传输封装/元数据），二者不是同一个口径。`Provider control counters` 是单独的控制计数，不计入 tensor wire bytes。`Experiments/plot_qwen06b_pp2.py` 生成的 `qwen06b-pp2-exchange-volume.csv` 保留逐 cell 数据。

图件：

- [图例竖排、标题含交换量的主方向图](evidence/qwen06b-pp2-warm-e2e-conditions.png)
- [交换数据量随 k 图](evidence/qwen06b-pp2-exchange-volume.png)
- [逐 cell 交换量 CSV](evidence/qwen06b-pp2-exchange-volume.csv)

## 任务 T31 — NDNSF 协议命名、nonce/challenge 与 ACK metadata 一致性（2026-12-15）

来源：lanwang 与 Tianxing 的 Review 对话。目标是把实现与已确认的协议语义对齐，
同时把尚未定案的安全设计明确列出，不把它们伪装成已完成。

### 已确认需求

1. **RequestNonce 保留，但不承担 request correlation**
   - request-ID 仍是 Request/ACK/Response 的关联键；
   - RequestNonce 是对受保护 Request content 的持有性证明，Provider 在 ACK/Response 中返回它；
   - 当前实现中对应字段为 `userToken`，本任务不改变其语义。
2. **service name 与 request ID 作为单个 opaque name component**
   - 应用 API 仍接受 `ndn::Name`（可含多个 components）；
   - 协议 Data name 构造时把多 component 的 service / request ID 编码为一个
     reversible URI component；单 component 保持单 component；
   - Request、ACK、Response、Selection 的 name parser 必须能以同一规则恢复完整
     Name，并保留旧的多 component 解析 fallback，避免破坏历史名字。
3. **Selection 中的 ProviderChallenge 改为原值，不再传派生 hash**
   - current implementation 对应 `providerTokenHash`；改为在 Selection 中返回原始
     `providerToken`，Provider 校验 raw token（兼容旧 hash 输入用于回退验证）。
4. **字段命名**
   - paper/design 中的 AckMetaData 对应现有 `GenericAckMetadata` payload；本任务不改变
     wire payload 结构，只记录这一对应关系。
   - paper/design 中的 ProviderChallenge 在实现中对应 `providerToken`；Selection 侧
     字段改为返回原始 challenge；代码中的历史 `userToken`/`providerToken` 名称在
     本任务中保留，避免引入无必要的全局 API 重命名。
5. **不进入本任务的开放设计项**
   - 单对称密钥 vs input/response 双密钥、移除显式 encryption certificate、采用 ABE
     分发对称密钥、Selection 只带 input name、每 Provider 独立 response key；
   - 这些项在对话中有讨论但未形成可执行的最终指令；保留在 Spec 记录，不在
     T31 中改变当前 request-scoped key 架构。
   - Response 的 Status 与 Error Information 关系、paper 图/文字字段顺序也不属于
     本任务的代码变更。

### 验收

- 多 component service/request-ID 的 V2 Request/ACK/Response/Selection name 编码可往返，
  单 component 与旧格式解析不回归；
- Selection 返回 raw providerToken 后，正常 Selection 与 replay 检查仍通过；
- 相关 C++ unit/integration 与 Python tests 通过；文档与证据记录保留。

### T31 状态（2026-12-15）

已完成本任务中可执行且已确认的部分：

- `utils.cpp` 增加协议逻辑名 component 编解码：单 component 保持原样，多 component
  service / request-ID 以 reversible URI component 写入 V2 Request、ACK、Response、
  Selection name；parser 先走新格式，再保留旧多 component fallback；Provider request
  订阅 regex 按新 service component 生成。
- Selection 不再为 Provider challenge 发送派生 hash：`ServiceUser` 和
  `ProtectedTargetedRequest` 写入原始 Provider token，Provider 同时接受 raw token
  和旧 hash 以保持回退兼容；RequestNonce/userToken 的既有返回语义不变。
- 未改变 `GenericAckMetadata` / ACK payload 的 wire 结构；未做全局的
  `userToken`/`providerToken` API 重命名；单对称密钥、移除 encryption certificate、
  ABE 分发和 Selection 数据放置等开放设计项仍按上文保留为后续任务。

验证：

- `./waf build --targets=ndn-service-framework,unit-tests` 通过。
- `GenericDynamicApi`：132 个 test cases 通过。
- `GenericOpaqueSelection` + `GenericAdmissionLease`：21 个 test cases 通过。
- Python ACK/metadata tests：17 passed。
- `V2RequestAndResponseNames` 新增断言确认多 component request-ID 编码为一个 component。
