# Spec 283：Qwen3-4B INT4 的切分与放置实验（配置 / 结果 / 结论）

2026-12-11。本目录是 Spec 283 的完整交接包：实验配置（fixtures）、驱动脚本
（scripts）、原始回执（results）、分项证据与结论（evidence），以及本 README 的汇总。

## 1. 研究问题

- **RQ1 怎么切**：单 Provider、PP、TP 在同一请求上的代价与收益。
- **RQ2 什么因素影响**：延迟、丢包、带宽、Provider 数量、切分粒度。
- **RQ3 怎么放**：同卡多进程 vs 跨两张卡；跨卡的价值是容量（设计事实，不作实验命题），
  实验只测其成本。

## 2. 测量口径（重要）

- **per-token**：requester 日志 `NDFNS_PHASE_TIMING ... phase=tokenReceived` 的中位间隔，
  是推理速度的主指标，与直接 ONNX Runtime 可比。
- **TTFT**：`planBegin` 到首个 `tokenReceived`。
- **部署生命周期**：`cluster up` 的整轮墙钟（boot + 装配 + 请求，77–126 s），只作生命周期
  指标，**不是**推理时延。早期记录曾误用该口径，已在 evidence 各文件中标注修正。
- cold = 新工作根首轮；warm = 同一工作根再次 `cluster up`。per-token 在 cold/warm 间基本相同。

## 3. 实验配置

- 模型：`qwen3-4b-int4-fp16-v1`（36 层、8 个 KV 头、head 128、INT4 block 32、FP16 KV），
  封存资产 `/home/featurize/models/qwen3-4b-int4-fp16-v1`（5.67 GB）。
- 机器：2 × RTX 2080 Ti 22528 MiB（sm_75），16 vCPU，~50 GB RAM。
- 前缀：`/opt/onnxruntime/ndnsf-283`；共享源缓存 `/var/lib/ndnsf-caches/qwen4b-native`。
- 工作负载：单请求 32 token 输入 / 24 token 输出（流式），自然放置（K=2 一卡一个，
  K=3 拆 2+1，K=4 拆 2+2）。
- `fixtures/`（63 个目录）：每个含 `catalog.json`、`recipe.json`、
  `generation-options.json`、`profile.json`，覆盖：
  - 单布局：`oneprovider`、`tp2`/`tp2b`、`tp3`、`tp4`、`pp2`、`pp3`、`pp4`；
  - 自然放置：`tp2-nat`、`pp2-nat`、`tp3-nat`、`tp4-nat`；
  - 同卡对照：`pp3-same`、`pp4-same`、`pp3-split`、`pp4-split`；
  - MiniNDN：`tp3-minindn`、`pp3-minindn`；网络档：`net-*`（3×3 延迟×丢包网格）；
  - TP 权重变体：`tpw-*`；PP 切点：`pp2-*`、`pp3-1-1-34`、`pp3-1-17-18`、
    `pp4-1-1-1-33`、`pp4-1-11-12-12`。
- `results/plan/plan.json`：冻结的 71 布局计划
  （`planDigest=sha256:76c563bf89552e165bc9b02c7ba346764e1bcc8217ebfdd219adc15bceb417de`）。

## 4. 驱动脚本（scripts/）

| 脚本 | 用途 |
| --- | --- |
| `screen.py` | 单卡 5 布局 × 3 配对块的基准筛选 |
| `k2-blocks.py` | PP-2 / TP-2 的 3 配对块 |
| `placement.py` / `placement-blocks.py` | 同卡 vs 跨卡（PP-3/PP-4）及补块 |
| `nat-placement.py` | TP/PP 的自然放置（K=2/3/4） |
| `network.py` / `network-warm.py` | MiniNDN 6 个单因素条件（冷/暖） |
| `network-matrix.py` | 3×3 延迟×丢包网格（每档冷+暖） |
| `network-blocks.py` | 单因素条件的补块 |
| `oneprovider-controls.py` | 每档同链路 OneProvider 对照 |
| `tp-weights.py` | TP 非均衡权重变体（自然放置） |
| `pp2-cuts.py` | PP-2 切点采样（1/6/12/18/24/30/35） |
| `pp-seeds.py` | PP-3/PP-4 极端切点 |

所有脚本都以 `sudo` 运行（需要读写 root 拥有的工作根），每档结束 `cluster down`。

## 5. 原始结果（results/）

| 文件 | 内容 |
| --- | --- |
| `screen/cells.jsonl` | 5 布局 × 3 块（部署墙钟；per-token 从各工作根日志重算） |
| `screen/cells-k2.jsonl` | PP-2 / TP-2 的 3 块 |
| `placement/cells*.jsonl` | PP-3/PP-4 同卡 vs 跨卡，3 块 |
| `placement/cells-natural.jsonl` | TP/PP 自然放置 |
| `network/cells.jsonl`、`cells-warm.jsonl` | 6 单因素：冷/暖 |
| `network/cells-matrix.jsonl` | 9 档网格（冷+暖） |
| `network/cells-oneprovider.jsonl` | 9 档 OneProvider 对照（冷+暖） |
| `network/cells-blocks.jsonl` | 单因素补块 |
| `tpweights/cells.jsonl` | 7 个 TP 权重变体 |
| `pp2/cuts.jsonl` | PP-2 切点采样 |
| `ppseeds/cells.jsonl` | PP-3/PP-4 极端切点 |
| `plan/plan.json` | 冻结的 71 布局计划 |

## 6. 规律结论

### RQ1 怎么切（per-token，warm）

| 布局 | 每 token | 相对 OneProvider | TTFT |
| --- | ---: | ---: | ---: |
| OneProvider | 18–19 ms | 基线 | 2.67 s |
| PP-2 `18:18` | 47–48 ms | 2.5× | 2.63 s |
| PP-3 `12:12:12` | 59 ms | 3.1× | 3.06 s |
| PP-4 `9:9:9:9` | 68 ms | 3.6× | 3.55 s |
| TP-2 `1:1` | 431 ms | 23× | 15.0 s |
| TP-3 `1:1:1` | 525 ms | 28× | 17.7 s |
| TP-4 `1:1:1:1` | 606 ms | 32× | 21.7 s |

- OneProvider 与直接 ORT（0.6 s / 32 token）一致，不分布时管线无额外开销。
- PP 只在 decode 付交接费，每多一阶段约 +30–40 ms/token；TTFT 与单 Provider 相同。
- TP 在 prefill 与 decode 都付集体通信费，TTFT 15–22 s。
- **切点位置几乎无关**：PP-2 的 1/6/12/18/24/30 全在 47–51 ms；PP-3 `1:1:34` 与
  `12:12:12` 同为 59 ms；PP-4 `1:1:1:33` 与 `9:9:9:9` 同为 68 ms。
  每层 GPU 计算约 1–2 ms，远低于一次交接（30–50 ms）。
- **非均衡 TP 权重不改善**：TP-2 `1:2` 460 / `1:3` 450 vs `1:1` 431 ms；
  TP-3 各偏置 502–521 vs 525 ms。

### RQ2 什么因素影响（PP-3 over MiniNDN，per-token，warm）

| 条件 | 每 token | 相对基线 |
| --- | ---: | ---: |
| 1 ms / 1000 Mbit / 0% | 67 ms | 基线 |
| 10 Mbit | 93 ms | +39% |
| 10 ms | 119 ms | +78% |
| 30 ms | 243 ms | +263% |
| 0.1% 丢包 | 64 ms | −4% |
| 1% 丢包 | 231 ms | +245% |

- 同链路 OneProvider 在全部 9 档维持 18–21 ms：不分布时网络几乎不构成约束。
- 分布后逐 token 的延迟与丢包都是一阶成本，10 Mbit 也开始有影响。
- MiniNDN 给 TP-3 增加约 270 ms/token（804 vs 主机 525 ms）。

### RQ3 怎么放

| 布局 | 同卡 | 跨卡 | 差 |
| --- | ---: | ---: | ---: |
| PP-3 | 60 ms | 59 ms | −1.7% |
| PP-4 | 68 ms | 70 ms | +2.9% |

跨卡对 per-token 延迟是中性的（±3%）；第二张卡的价值是容量（放下单卡放不下的模型），
不是延迟优化。

## 7. 验证与边界

- 所有布局与网络档的 token 与独立 unfused ORT 参考逐 token 一致（0 mismatch），
  唯一例外是 PP-2 `35:1` 冷/暖两次失败，边界为
  `DI_PROTECTED_GRANT_REJECTED: content key lease is unavailable or expired`
  （Provider 授权租约，不是布局被拒）。
- 安装态：已安装入口在 `/tmp` 下用 `env -i` 执行成功（exit 0）。
- 物化方法：TP 用互不相同的 `sha256:` rank 标签；PP 用
  `Experiments/qwen_catalog_layout.py::derive_catalog` + 按层裁剪 state 绑定。
- **未测**：四路并发/吞吐（原生 `independent_requests` 固定 2 turn）；`512/512`、
  `4096/512`（流式展开上限：K=1 约 90 token、K≥3 约 32）；PP-2 全 35 切点（采样 6 个 +
  1 个失败）；网络交互档仅 1 块。

## 8. 目录结构

```
spec.md / plan.md / tasks.md / HANDOFF.md   规格、计划、任务、交接
fixtures/                                   每个布局的 catalog/recipe/options/profile
scripts/                                    驱动脚本
results/                                    原始回执（JSONL / 计划）
evidence/                                   分项证据与结论（含 RESULTS-answers.md、VERDICT.md）
```
