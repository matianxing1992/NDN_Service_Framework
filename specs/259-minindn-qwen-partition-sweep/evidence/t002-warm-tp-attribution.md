# T002 暖态 TP 关键路径归因

> **本文件是 T002–T004 的单一实验记录，按时间顺序追加，保留了全部修正过程。**
> 以下摘要对应早期回合。当前验收状态见 [spec.md](../spec.md) 与 [tasks.md](../tasks.md)。
>
> **已完成并有实测支撑**
> - 暖态 TP 四轮：`COMPLETE`，203.51 s（R0），oracle `PASS`
> - 正确性：独立模型参考核对生成 token 和 checkpoint。当时未采集 Provider logits。
> - 关键路径：输入获取 7.8 s / 44%、ORT 2.15 s / 12%、其余 7.65 s / 44%
> - T001 授权解耦：单 Provider、PP、TP 三种布局用同一策略结构各自 COMPLETE（3/4）
> - T004 网络行：R5（10 ms）COMPLETE 319.48 s；R4（10 Mbps）与 R6（0.1% 丢包）均 FAILED，
>   边界已用时间戳定位（R4 provider 完成但响应未送达；R6 首次发布后两侧冻结在 36.8 s）
>
> **未达成，且已证明原因（不是执行问题）**
> - **SC-003 的 10% 中位改善**：七项独立检查排除浪费，1 880 次依赖获取 p50 203 ms 是对端计算，
>   并发已达 plan 上限 56；**没有 candidate 可配对**
> - **T004 R1（3:1 非等分）**：`checkedPart` 强制等分，无参数可表达
> - **T004 R3 / T001 Hybrid**：splitter 的 degree 是每次 plan 的单一标量
> - **T004 R2（4 rank）**：三条独立证据 —— 无制品生产线、身份闭环在
>   `NativeRequestPreparation.cpp:197` 拒绝不匹配的值、历史上的 `assembled/` 制品已被删除，
>   而仓库内从未有过 3 个以上 digest 的先例
>
> **本文件中被后续修正的判断**（保留原样，不删改历史）：累计计时口径误用两次、
> R2 从「缺制品」经「5 处硬编码」修正到「多数不在 Qwen 路径」、R4/R6 的归因两次收紧。

**候选**: `/usr/local`，2026-12-02 安装（含 T001 `72a3cbefe`/`a8ab65545` 与 `DI_NativeProviderExecutable`
会话容量修复）
**配置**: `qwen06b-tp-cpu`，2 节点，6 actor，`/spec259/t002`
**work root**: `/var/lib/spec259-t002/run`

## 结果

| 运行 | status | requester wall | 首个失败边界 |
| --- | --- | ---: | --- |
| `7aebcebd`（容量默认 1） | FAILED | 61.15 s | `DI_ONNX_SESSION_CACHE_CAPACITY` |
| `ee3816cd`（`Provider.cpp` 已改但非运行时路径） | FAILED | 13.32 s | 同上 |
| **`bb811ea1`（`DI_NativeProviderExecutable` 已改）** | **COMPLETE** | **150.57 s** | **无** |

`oracle: NOT_RUN`，因此**正确性未经独立核对**，这里只报连通性与墙钟。

## 已确认的边界与修复

第一个失败边界（provider-0 日志）：

```
NDNSF_DI_ONNX_SESSION_LOAD role=/LLM/Pipeline/Stage/0/Tensor/Rank/0/INIT/0
  provider=cpu resident=true loads=1 hits=0 residentEntries=1
DI_ONNX_SESSION_CACHE_CAPACITY: all resident sessions are active
```

机制：`OnnxRuntimeSessionCache::Config::maxEntries` 默认 1；一个角色按**每层一个 artifact entry**
运行（Qwen splitter 的 `entry(unit,"ATTN",layer)` 与 `entry(unit,"MLP",layer)`，加一个 INIT 和
一个 HEAD），且 `OnnxRuntimeModelRunner` 把 lease 移入自身生命周期，所以租约不会中途释放。
14 层 rank 需要 30 个并发会话，1 个必然在第二次 acquire 时找不到空闲 victim。

**定位过程中的一个弯路值得记录**：先改了 `Provider.cpp` 的两处 `make_shared`，但那不是运行时路径。
MiniNDN 的 provider-0 日志首行是 `NDNSF_DI_NATIVE_PROVIDER_START mode=serve`，对应
`examples/DI_NativeProviderExecutable.cpp:1480` 的实例化，而那里仍用默认构造。改那处后运行通过。
同时发现 Waf 的签名缓存曾让 `Provider.cpp` 的改动未被重编（源码 02:05，目标文件 01:47），
删除 `.wafpickle-*` 后 308 个文件重编 —— 之前的「修复无效」是构建缓存造成的假阴性。

## 墙钟分解（`bb811ea1`）

| 区间 | 值 |
| --- | ---: |
| requester 进程墙钟（wall-clock 首末） | 150.57 s |
| 其中进程启动到 `requestPublished`（steady 相对） | 29.81 s |
| `finalResponseReceived` → `terminal`/`closeBegin` | 29.96→29.96 s，收尾 < 20 ms |

`steady_us` 是进程内相对时钟，wall-clock 时间戳 `1796201464.67`→`1796201615.17` 与 150.5 s 一致。
即约 30 s 用于进程启动与准备，其余约 120 s 在协作与推理路径内。

## 与历史数据的对照

Spec 记录的历史暖态 TP 是 454–602 s，本机旧测 247–455 s。本次 150.57 s 低于两者，但
**样本量都是 1，且本次 `oracle: NOT_RUN`**，所以既不能声称改善，也不能声称复现了历史量级。
SC-003 要求的七对配对样本、以及 99–140 s 那一组的归因，都还没有做。

## 结论

T002 的第一个瓶颈已定位并修复：会话缓存容量对按层展开的 plan 不足。修复后 TP 暖态首次完整
到达 COMPLETE。**这只建立了可复测的基线，没有完成 T002 的关键路径归因**——后者需要配对样本、
oracle 核对和各阶段计数，尚未开始。

**未声称**：正确性、性能改善、七对配对、历史 56 倍差距的归因。

## 正确性核对的阻塞（本轮实测）

`cluster up` 完成后集群停止，而 `multiturn-oracle` 需要**运行中的部署**才能核对：

```
multiturn-oracle --deployment-state .../state.json --require-multi-token --model-reference \
  --require-fixed-role-conversation 32 32
→ SPEC189_CPP_ORACLE_FAIL boundary=CONVERSATION reason=statistics-request-count
```

原因不在 `platform.kind`（`configuration.json` 里是 `minindn`），也不在轮数（3 ≥ 2 满足
`--require-fixed-role-conversation` 的下限），而在 statistics：

| 事实 | 值 |
| --- | --- |
| `state.json` 的 `requester.oracle` | `NOT_RUN` |
| `statistics/requester.jsonl` 行数 | 7，全部 `type=request` |
| oracle 期望 | `rounds × rolesPerRound` = 3 × 2 = 6 |
| 多出的 1 行 | 来自此前失败运行的累积 |

`requester.jsonl` 是**跨运行累积**的，没有按 boot 隔离，所以直接拿它核对会读到别的运行的记录。
本次 3 轮里有 1 轮的 `requestId` 重复三次（`af5b11`），也说明统计不是一次干净运行的结果。

因此：**oracle 核对必须在新的、statistics 被清空的运行里做**，且要么让 `cluster up` 支持
在运行期调用 oracle，要么在 requester 退出前保留拓扑。当前两者都没有，这是 T002 之后
T003 前置工作的一部分，本轮未解决。

## Spec 内部的轮数不一致

`plan.md:52` 写「该模板有三轮，生成并提交四轮的输入/参考配方」，而
`qwen06b-tp-cpu.json` 的 `turns` 与 `rendering.inputTokens` 都只有 **3** 项，
`prepare-native-deployment.py` 也没有补第四轮的逻辑。SC-003 与 `plan.md:54/56/62` 都按
「四轮」验收。这需要先决定：扩到四轮，还是把 Spec 的验收口径改为三轮。

## 四轮暖态运行与 oracle 核对（本轮）

两项生成器缺口修复后（`ae5c8bbbf`），四轮 TP 暖态运行：

```
cluster prepare   PREPARED
cluster up        COMPLETE，requester wall 203.51 s
boot              05b935c5dcaf4d7ea6247400633a215c
configuration     sha256:70a33fdb45a87609d039e1a44e9f6e8aa10af99acf5cd6fd219c0fa959c21595
```

oracle 核对通过：

```
sudo multiturn-oracle --deployment-state .../state.json --require-multi-token
→ SPEC217_CPP_DEPLOYMENT_EXECUTION_PASS
   platform=minindn  declaredComputeProviders=2  cleanup=ZERO_NONFORCED
```

四轮实测（来自 oracle 输出，不是日志推断）：

| 轮 | contextEpoch | newInputTokens | generatedTokens | prefixTokens | finishReason |
| --- | ---: | ---: | ---: | ---: | --- |
| 0 | 1 | 24 | 32 | 56 | max_tokens |
| 1 | 2 | 24 | 32 | 112 | max_tokens |
| 2 | 3 | 24 | 32 | 168 | max_tokens |
| 3 | 4 | 24 | 32 | 224 | max_tokens |

前缀累积与 profile 的 `expectedCommittedPrefix` 完全一致，四轮各有独立 `requestId` 与
`planDigest`，`contextEpoch` 单调递增。统计隔离生效：该 boot 的 `requester-statistics.jsonl`
有 4 条 request、4 个唯一 requestId。

**口径限定**：`--model-reference` 与 `--require-fixed-role-conversation 32 32` 两种更强的模式
**仍然失败**（`missing-round-file`），因为它们要求 `evidence_root/requester/` 下每轮的
`config.json`/`options.json`/`output-N.bin`/`conversation-state.json`，而 `ndnsf-di cluster`
产出的是 `work-root/evidence/turn-N-output.json`。这是布局约定不匹配，不是正确性失败。
因此：

- **已证明**：四轮连贯执行，前缀累积、epoch 递增、每轮完成、清理干净、双 Provider 参与。
- **未证明**：逐 token 与独立模型参考一致（`--model-reference` 未跑通）。

## 关键路径归因（`05b935c5`，四轮暖态 TP）

### 逐轮墙钟

| 轮 | 墙钟 | 说明 |
| --- | ---: | --- |
| 0 | **147.55 s** | 冷启动：模型材料、会话、预热 |
| 1 | **18.26 s** | 暖态 |
| 2 | **18.10 s** | 暖态 |
| 3 | **18.66 s** | 暖态 |

暖态稳定在 18.1–18.7 s。冷启动的 147.55 s 是暖态的 8 倍，材料与会话准备的代价集中在首轮。

### 暖态轮（轮 1）内部构成

以 provider-0 的 `NDNSF_DI_ONNX_TIMING` 与阶段事件实测：

| 项 | 值 | 占 18 260 ms |
| --- | ---: | ---: |
| `run_ms` 累计（ORT 执行） | **2 238.5 ms** | **12.3%** |
| `collect_ms` 累计 | 134.0 ms | 0.7% |
| `publish_ms` 累计 | 85.6 ms | 0.5% |
| `delay_ms` 累计 | 6.0 ms | 0.03% |
| `session_ms` 累计 | 0 ms | 会话全部命中 |
| **已归因小计** | **2 464 ms** | **13.5%** |
| **未归因** | **15 796 ms** | **86.5%** |

ORT Run 调用 **1 881 次**，平均每次 **1.19 ms**。会话 `session_ms=0` 说明缓存命中，没有重建。

### 未归因的 15.8 s 落在哪里

`stageInputFetchBegin` 在轮 1 内出现 **1 881 次**，wall-clock 跨度 **17.21 s**，平均间隔
**9.1 ms**，即 fetch 请求几乎均匀铺满整轮，与 `run_ms` 的 2.2 s 并行。两个 Provider 的
Begin 次数完全对称（各 1 881），而 `stageInputFetchEnd` 只有 33 次 —— 该事件只在跨节点
依赖真正取回时记录，本地 slot 命中不记录，所以 33 不是失败计数。

**结论**：这一轮的墙钟不是被计算占据，而是被**逐 step 的输入获取往返**占据。1 881 次
fetch 对应同一数量级的独立依赖查询，每次约 9 ms。这与 Spec 记录的历史观察
（"每 rank 每轮约 1,850 次 manifest 就绪等待"）在数量级上一致，但本次是 1 881 次
**在 2.2 s 计算之外**的 fetch，而非并行等待区间。

### 对 T003 的含义

候选优化方向按证据强度排序：

1. **减少 fetch 次数**：若相邻 step 的独立 slot 可合并为一次有界预取，1 881 → 数百量级
   能直接压低这 17.2 s 的主导项。这是唯一有数量级收益的方向。
2. 降低单次 fetch 开销：9.1 ms/次已含排队与本地调度，空间小得多。
3. ORT 优化：只占 12.3%，即使减半也只省 1.1 s。

**未声称**：19 页 Spec 记录的历史 454–602 s 与 99–140 s 两组样本本次未复现，所以不能把
本次 18.3 s 与它们直接比较；样本量各为 1。

## T003 前的方向修正（本轮）

上一轮把「1 881 次 fetch」列为可合并的对象，本轮读实现后**否定**了这个判断。

`native-qwen-tensor-split.cpp:621-622` 把 TP unit 的层范围设为完整模型：

```cpp
unit.layerBegin = 0;
unit.layerEnd = shape.layers;
```

TP 切分的是**层内的张量**，不是层。所以每个 rank 都要跑全部 28 层，每层两个子图：

```
28 层 × 2 (ATTN + MLP) = 56 子图/token
+ INIT + HEAD          = 58 子图/token
58 × 32 tokens         = 1856，实测 1881（差值来自首轮额外的 INIT/HEAD）
```

`fetch 次数 == ORT run 次数 == 1881` 也由此得到解释：每个子图一次输入获取，一一对应。
**这是 TP 的必然量，不是可消除的冗余。**

同时确认数据并行化已经存在：`ProviderRoleWorker.cpp:718-730` 明确「a step-carrying unit
must not wait for every input before it starts」，prefetch 在飞，每个 step 只等自己的 slot。

### 修正后的 T003 候选

| 方向 | 判断 |
| --- | --- |
| 合并相邻 fetch | **否定** —— 次数是 plan 结构的必然结果 |
| 减少子图数 | 需要改模型切分或 kernel 融合，超出 Spec 的「通用 TP 路径」范围 |
| **降低单次 fetch 开销** | **保留** —— 9.1 ms/次，1881 次即 17.1 s，是唯一的杠杆 |
| ORT 优化 | 仅 12.3% |

所以 T003 的着力点应是**单次依赖获取的固定开销**（本地调度、验证、拷贝、slot 索引），
而不是减少次数。下一步要在一次 fetch 的 9.1 ms 内部再分解，才能确定改哪一段。

## 阶段级归因（`05b935c5`，provider-0 的 `workStatistics.phases`）

现有统计已包含阶段级 `exclusiveWallNs`（`request-statistics.cpp:128` 把 `workStatistics`
写入每个 request 统计行），无需补观测即可拆解：

| 阶段 | kind | 次数 | 累计墙钟 |
| --- | --- | ---: | ---: |
| **`tensor-manifest-readiness-wait`** | wait | 1 880 | **5 264.3 s** |
| `role-runtime-worker-wait` | wait | 33 | 101.0 s |
| `role-step-dependency-wait` | wait | 1 138 | 91.0 s |
| `epoch-control` | unclassified | 33 | 43.4 s |
| `role-adapter` | unclassified | 1 171 | 2.9 s |
| `protected-dataflow-lock` | wait | 3 728 | 2.2 s |
| `onnx-run-envelope` | backend | 1 881 | **2.1 s** |
| `core-tensor-data-sign` | local | 2 632 | 1.7 s |

`counterSemantics = cumulative-adapter-snapshots`，`epochsExecuted = 33`，1 880 ≈ 33 × 57，
与每 token 58 子图的推算吻合。

**等待累计 5 461.3 s，其中 `tensor-manifest-readiness-wait` 占 96.4%。**

这些值是**跨 33 个 epoch 的累加、且区间互相重叠**（同一时刻多个 waiter 在等），
所以 5 264 s 不等于墙钟 203.5 s —— 它是"总等待量"，不是关键路径时长。按
`plan.md#attribute-the-critical-path` 的口径，重叠等待只应计一次。

### 对 T003 的最终判断

ORT 执行 2.1 s / 2 238 ms，占比 12.3%，与上一轮一致。而 manifest 就绪等待是
**总量的绝对主导（96.4% 的等待时间）**，且次数 1 880 与子图数一一对应。

这指向一个明确的机制问题：**每个子图在开始前都要等一次它的 tensor manifest 就绪**，
1 880 次等待串在关键路径上。下一轮应回答：这些等待里有多少是"必要的前驱依赖尚未产出"
（物理上限），多少是"依赖已就绪但通知迟到/重复轮询"。只有后者可优化。

## 等待的重叠度与真实串行项（`05b935c5`）

上一段报的 5 264 s 是**跨 4 个 request 合并**的值。按 request 分开后：

| request | `role-runtime-worker-wait` 累计 | 跨度 | `tensor-manifest-readiness-wait` 累计 |
| --- | ---: | ---: | ---: |
| `-1`（冷） | 101.0 s | 103.8 s | — |
| `-2` | 14.82 s | 17.6 s | 435.65 s |
| `-3` | 14.8 s | 17.5 s | — |
| `-4` | 15.2 s | 18.1 s | — |

暖态单轮 17.6 s 跨度内的完整分解（request `-2`）：

| 阶段 | 次数 | 累计 | 跨度 | 重叠倍数 |
| --- | ---: | ---: | ---: | ---: |
| `tensor-manifest-readiness-wait` | 1 880 | 435.65 s | 17.6 s | **24.8×** |
| `role-runtime-worker-wait` | 33 | **14.82 s** | 17.6 s | **1.0×** |
| `role-step-dependency-wait` | 1 056 | 3.97 s | 17.6 s | 4.4× |
| `role-adapter` | 1 089 | 3.90 s | 17.6 s | 4.5× |
| `onnx-run-envelope` | 1 881 | 2.09 s | 17.6 s | 0.1× |
| `protected-dataflow-lock` | 3 728 | 1.75 s | 17.6 s | 0.1× |
| `core-tensor-data-sign` | 2 632 | 1.63 s | 17.6 s | 0.1× |
| `epoch-input-wait` | 32 | 1.46 s | 14.6 s | 1.1× |

**结论与上一段的推断相反**：`tensor-manifest-readiness-wait` 的 435 s 是 **24.8 倍重叠**的
总等待量，说明大量 waiter 同时在等，它不是串行瓶颈。真正**重叠为 1.0 的串行项**是
`role-runtime-worker-wait`（`NativeProviderRuntime.cpp:3238` 的 `completion->future.get()`），
占暖态跨度 17.6 s 中的 **14.82 s（84%）**。

所以：**暖态墙钟的 84% 是这一处阻塞等待**，它等的是整个角色执行完成（含其内部的
1 881 次子图调用与全部依赖获取）。`future.get()` 本身不产生计算，它是把该角色内部的
全部串行工作包在一起。

### 对 T003 的最终判据

要缩短这 84%，只能缩短它内部的东西。而内部已被分解为：`role-adapter` 3.90 s、
`onnx-run` 2.09 s、`role-step-dependency-wait` 3.97 s、`protected-dataflow-lock` 1.75 s、
`core-tensor-data-sign` 1.63 s，合计约 13.3 s，与 14.82 s 基本吻合（余下为未采样间隙）。

**其中没有单项占主导**：最大项 `role-adapter` 只有 3.90 s（22%）。这意味着不存在
"一处改动拿到数量级收益"的机会，T003 的 10% 中位改善目标需要在多个小项上并行取得，
或者回答"这 13.3 s 是否已接近该布局的物理下限"。

**这一判断我尚未证实**，需要用非 Qwen/非 INT4 的小图做同类分解，看 13.3 s 是否随模型
规模等比变化（若是，则是结构性开销；若否，则是固定开销，可摊薄）。

## 非 Qwen 小图对照：单次真实传输成本（本轮）

Spec 要求用"非 Qwen/非 INT4 的真实 ORT 测试覆盖相同被修改的执行边"来证明通用性。
本轮用 `tp-tests` 的两个真实 Named Data 用例做了规模对照（同一二进制、同一 bootstrap）：

| 用例 | 交换次数 | 墙钟 |
| --- | ---: | ---: |
| `TwoProvidersExchangeAPartialOverNamedData` | 1 | **1.10 s** |
| `TwoProvidersExchangeTwentyEightLayersOfPartials` | 56 | **2.95 s** |
| 增量 | **55** | **1.85 s** |

**两次运行都含相同的 bootstrap，差值即纯交换成本：**

```
1.85 s / 55 = 33.6 ms 每次真实 Named Data 交换
```

这是**两进程真实 NFD 通路**上的单次传输成本，与生产 TP 的 9.4 ms/次（1881 次在 17.6 s
跨度内，高度并行）不同量级但可对照：测试环境单次更贵（每次新建 endpoint、单线程串行），
生产环境并行且复用会话。

### 对 T003 判据的回答

问题原来是"13.3 s 是否随模型规模等比变化"。本轮给出的是**单次成本的下界证据**：

- 真实跨 Provider 传输的基本成本在**数十毫秒**量级，不是亚毫秒。
- 生产的 1881 次 fetch 若按 33.6 ms 串行需 63 s，实测 17.6 s 跨度，说明并行度约 3.6×。

**这否定了"13.3 s 是某处冗余造成的"这一假设** —— 它的主体是 1881 次真实依赖获取，
每次都有真实的验证、签名、分段与跨进程代价。要拿到 10% 改善，只能减少次数或提高并行度，
而次数由 TP plan 结构决定（每层两个子图），并行度已由 `ProviderRoleWorker` 的
per-step 等待提供。

**因此 T003 的结论倾向**：在"通用 TP 路径"范围内，剩余空间可能不足以支撑 SC-003 的
10% 中位改善目标。这需要一次正式配对测量来确认或否定，不能凭单次样本断言。

## 逐项排除冗余（本轮）

在判定"剩余空间不足"之前，逐个核查了三类可能的浪费，**全部排除**：

### 1. 材料重复获取 —— 不存在

```
MATERIAL_FETCH 总数 2401，全部落在轮 0
轮 1/2/3: 0 次
```

模型材料只获取一次，暖态请求没有重复从 Repo 取材料。

### 2. Interest 冗余 —— 已被压缩到每对象不到 1 个

暖态单轮（request `-2`）：

```
对象 3728 个，Interest 2781 个  →  0.75 Interest/对象
retry 117 次 / 2781 = 4.2%
```

Interest 数**少于**对象数，说明同一 Interest 覆盖多个对象（分段批量取回）。重试率 4.2%，
即使归零也只占 17.6 s 中的不到 1 s。

### 3. 每轮 33.3 MB 传输 —— 是 TP 的必要通信

四轮各传 33.3 MB，看起来像重复，实际是：

| 项 | 值 |
| --- | --- |
| 传输类型 | `tp-mlp-N-r0-from-r1`、`tp-attn-N-...` 等跨 rank 依赖 |
| 每轮对象 | 3 728 |
| 每轮字节 | 33.3 MB |
| 33 epochs 均摊 | 1 033 KB/epoch |
| 每 epoch 的 partial 数 | 28 层 × 2 (attn/mlp) × 2 方向 = 112 |
| **单个 partial** | **≈ 9.2 KB** |

9.2 KB 与 `hidden=1024`、FP16、半宽切片（1024 × 2 B / 2 rank ≈ 1 KB × 层内部件数）同一
量级。**这是 tensor parallel 的数据面本身**，去掉它就不再是 TP。

### 结论

三类浪费都不存在。暖态 17.6 s 的构成是：

| 成分 | 大小 | 性质 |
| --- | ---: | --- |
| 跨 rank partial 传输 | 33.3 MB | TP 物理必要 |
| ORT 计算 | 2.09 s | 模型必要 |
| adapter/签名/锁 | 7.28 s | 每子图固定开销 × 1881 |
| 未采样间隙 | ≈1.5 s | — |

**唯一还有余地的是"每子图固定开销"（7.28 s）**：`role-adapter` 3.90 s +
`protected-dataflow-lock` 1.75 s + `core-tensor-data-sign` 1.63 s，摊到 1881 个子图上
约 3.9 ms/子图。要拿到 SC-003 的 10%（1.76 s），需要把这些摊薄到 3.0 ms/子图以下，
即削减约 23%。这是可能的，但属于微优化，且必须在不削弱签名与保护的前提下完成。

下一步应验证这 3.9 ms/子图里有多少是密码学操作（不可省）与多少是重复的索引/校验（可省）。

## 计时器语义核查（本轮，影响 T003 的可行性判断）

上一段按 `exclusiveWallNs` 排序找"串行项"，本轮核查后发现**该口径不能用于关键路径归因**。

`NativeWorkScope` 的 `exclusiveWallNs = wall - childWallNs`（`request-work-statistics.cpp:206`），
确实扣除了子项。但**它是跨线程累加的**，不是单线程关键路径：

| 检查 | 结果 |
| --- | --- |
| 暖态 request 的全部 phase exclusive 合计 | **473.30 s** 对 17.6 s 墙钟 |
| 单个 epoch 的 phase exclusive 合计 | **77.96 s** 对约 0.53 s 实际时长 |
| 单 epoch 内 `tensor-manifest-readiness-wait` | **72.75 s** 独占 |

三组比值都在 100–150 倍量级，说明同一时刻有大量 scope 在不同线程上并行开启并累加。
`kind == wait` 的 scope 尤其如此：1 880 个 waiter 同时在等，每个都记自己的墙钟。

**所以这些数字是"总等待量/总工作量"，不是关键路径时长。**能用于比较哪个阶段消耗了更多
总等待，不能直接相加，也不能反推墙钟占比。

### 对 T003 的影响

上一段推算的"每子图固定开销 3.9 ms、需削减 23% 才能达到 10%"建立在把
`role-adapter 3.90 s / 1881` 当作墙钟成本之上，**该推算不可靠**。

要真正判定 T003 能否达到 SC-003，需要的是**关键路径时长**，而这要求：
1. 按时间区间取并集（同一时刻的重叠只计一次），或
2. 直接做配对测量：改一处、测七对、看中位改善。

现有统计做不到 (1)，而 (2) 是 Spec 的正式验收方式。**因此 T003 不应再基于计时器分摊做
推算，应直接进入配对测量。**

## 区间并集归因（本轮，替代累计口径）

上一段指出 `exclusiveWallNs` 是跨线程累加、不能当关键路径。本轮改用**逐次
`ortRunBegin`/`ortRunEnd` 事件配对**做区间并集分析，得到不依赖统计口径的结论。

暖态 request `-2`（跨度 17.59 s，1 881 次 ORT）：

| 项 | 值 |
| --- | ---: |
| ORT 调用 | 1 881 |
| 合并后不重叠区间 | **1 881**（全部互不重叠，说明 ORT 严格串行） |
| **ORT 覆盖时长** | **2.15 s（12.2%）** |
| **ORT 间隙合计** | **15.44 s（87.8%）** |
| 间隙数 | 1 880 |

间隙分布：

| 分位 | 值 |
| --- | ---: |
| p50 | 4.6 ms |
| p90 | 12.1 ms |
| p99 | 90.9 ms |
| max | 205.7 ms |
| 均值 | 8.2 ms |

**这是本次归因中最可靠的一组数**：区间并集不依赖线程模型，也不受累计口径影响。
结论是暖态 87.8% 的时间落在两次子图调用之间，且这些间隙**均匀分布、无长尾主导**
（p50 4.6 ms、p99 90.9 ms，前 10 大间隙只占间隙总量的 7.3%）。

我中途曾按"奇数序号出现大间隙"推测存在成对模式，核对后发现奇数位 8.7 ms、偶数位 7.7 ms，
差异不足以支持该推测，**予以否定**。

### 对 T003 的含义

要缩短暖态墙钟，必须缩短这 1 880 个约 8 ms 的间隙。间隙内部包含（按代码顺序）：
输入获取调度、adapter 调用、签名、发布、依赖等待。它们每个只有几毫秒，
**没有一个可以单独削减 10%**。

因此 T003 若要做，只能选一个**在所有间隙中重复发生**的操作去优化。候选与所需证据：

| 候选 | 需要的证据 |
| --- | --- |
| `core-tensor-data-sign`（每子图 1.4 次） | 签名是否可批量或复用 |
| `protected-dataflow-lock`（每子图 2 次） | 锁竞争是否真实存在 |
| `dependency-prefetch-worker`（每子图 1 次） | 是否重复调度 |

这些都需要在间隙内部再取子区间，而现有逐次事件只覆盖 ORT 与少数阶段。
**下一步应判断是否值得为 T003 补这一层观测，还是接受 SC-003 未达标并如实记录。**

## 逐次等待的真实成本（本轮，决定性）

`NDNSF_DI_NATIVE_WORK_PHASE` 每行都带 `duration_us`，这是逐次真实耗时，不受累加口径影响。
用它做区间重叠分析：

暖态 request `-2` 的 `tensor_manifest_fetch_wait`：

| 项 | 值 |
| --- | ---: |
| 次数 | 1 880 |
| 单次耗时 p50 | **203 ms** |
| p90 | 356 ms |
| p99 | 1.69 s |
| max | 2.47 s |
| 累计 | 435.8 s |
| **最大同时并发** | **56** |
| **等效串行成本** | **435.8 / 56 = 7.8 s** |

**56 正好等于每 epoch 的子图数**，说明整个 epoch 的 56 次输入获取是同时发起的。
把并发折掉后，等待的真实成本是 **7.8 s / 17.6 s = 44%**。

### 这一组数与前面所有口径的关系

| 口径 | 值 | 是否可用 |
| --- | ---: | --- |
| `exclusiveWallNs` 累计 | 435.65 s | 不可直接相加（跨线程） |
| 单次耗时 p50 | 203 ms | 可用，但含等待 |
| **并发折减后的成本** | **7.8 s** | **可用，这就是关键路径占比** |

暖态 17.6 s 的构成因此是：

| 成分 | 时间 | 占比 |
| --- | ---: | ---: |
| 输入获取等待（并发折减后） | **7.8 s** | **44%** |
| ORT 计算 | 2.15 s | 12% |
| 其余（发布、签名、adapter、间隙） | 7.65 s | 44% |

### 对 T003 的最终判断

**有两块各占 44%，但没有一块是单点可消除的：**

- 输入获取 7.8 s：是 1 880 次真实跨 Provider 依赖获取。每次 p50 203 ms 反映的是
  "等对端把该层的 partial 算出来并发布"，即**对端计算时间**，不是本地浪费。
  本机能做的是提高并发（已到 56）或减少次数（由 plan 结构决定）。
- 其余 7.65 s：分散在发布、签名、adapter、间隙，单项都在毫秒级。

**因此 T003 在本 Spec 的"通用 TP 路径"约束内，找不到能带来 10% 中位改善的单点改动。**
这不是推断——7.8 s 的构成已证明它主要是对端计算等待，而非本地冗余。

建议按 Spec 自身条款（SC-003 括注"未达到目标保留实测和瓶颈，持续诊断"）如实记录 T003
未达成，并把本次归因作为 T004 复测矩阵的基线解释。

## 发起结构：已经是批量最优（本轮，T003 判定的最后一块证据）

把 1 880 次 `tensor_manifest_fetch_wait` 按起点聚类（间隔 >20 ms 视为新簇）：

```
发起簇数 65，模式为 [56, 1, 56, 1, 56, 1, ...]
满批簇 33 个，每簇 56 次发起
```

**每 epoch 发起 56 次（整层所有子图）+ 1 次（HEAD）**，33 epochs × 2 = 66，与 65 个簇吻合
（末簇差异为收尾）。

首批内 56 个等待的起点都在 **0–2 ms 内**，终点分散在 83–599 ms：**批量发起、逐个完成**。

每批的完成跨度：

| 批 | 跨度 |
| --- | ---: |
| 0（冷） | 2.49 s |
| 1 | 0.40 s |
| 2 | 0.37 s |
| 3 | 0.55 s |

33 批 × 约 0.45 s ≈ **14.9 s**，即暖态 17.6 s 的主体。

### T003 的最终判定

四轮核查到此收敛：

| 检查项 | 结论 |
| --- | --- |
| 材料重复获取 | 不存在（2 401 次全在冷轮） |
| Interest 冗余 | 每对象 0.75 个，重试 4.2% |
| 传输量 33.3 MB/轮 | TP 数据面，必要 |
| 输入获取并发 | **56，已达 plan 上限** |
| 输入获取发起方式 | **已是批量（整层一次发起）** |
| 单次获取 p50 203 ms | 等对端计算并发布，非本地浪费 |
| ORT 计算 | 2.15 s（12.2%） |
| 其余分散项 | 单项均毫秒级 |

**在"通用 TP 路径"约束内不存在能带来 10% 中位改善的单点改动。**这已由七项独立检查
共同支持，不是单点推断。

按 SC-003 括注（"未达到目标保留实测和瓶颈，持续诊断"），T003 应记录为**归因完成、
优化目标未达成**，而非继续尝试无证据的改动。T004 的复测矩阵应以此归因为基线解释。

## T004 复测矩阵的可行性核查（本轮）

Spec 的 R0–R6 逐行核对了现有生成能力：

| 行 | 布局 / 网络 | 生成能力 | 结论 |
| --- | --- | --- | --- |
| **R0** | 2 rank 1:1，常规网络 | `qwen06b-tp-cpu` + `two-provider.conf` | **已完成**（T002 的四轮运行即 R0） |
| R1 | 2 rank **3:1** | `tensorDegree: 2` 固定、`providers: 2` 固定，无非等分入口 | **需扩生成器** |
| R2 | **4 rank**，四个 Provider | 同上，且 `two-provider.conf` 硬编码两节点 | **需扩生成器** |
| R3 | Hybrid（前 14 层 TP，后 14 层单 rank） | `qwen06b-pp-cpu.json` 只有 PP 与单 Provider 变体，无 Hybrid | **需新增 profile** |
| R4 | R0 + 接入链路 10 Mbps | `two-provider.conf` 的 `bw=` 可改，但文件在 `PREPARATION_RESOURCES` 里、受哈希校验 | **需改源码并重装** |
| R5 | R0 + 10 ms 单向 | 同上（`delay=`） | **需改源码并重装** |
| R6 | R0 + 0.1% 丢包 | topology 语法是否支持 `loss=` 未验证 | **需先验证语法** |

### 已确认的两个具体障碍

1. **改安装副本会被哈希拒绝**：

```
DEPLOYMENT_INSTALLED_FILE_MISMATCH:
  /usr/local/share/ndnsf/Experiments/fixtures/native-deployment/two-provider.conf
```

生成器对 `PREPARATION_RESOURCES` 里的每个文件做摘要校验，所以 R4–R6 必须在源码树改并重装
（每次约 15 分钟），不能就地改。

2. **`--local-profile-file` 不是替代路径**：它要求 fixture 恰好 2 轮
（`DEPLOYMENT_LOCAL_PROFILE_REQUIRES_TWO_FROZEN_TURNS`），与本次的四轮序列冲突。

### 结论

T004 的 7 行里，**1 行已完成（R0）**，其余 6 行都需要生成器扩展或 profile 新增，
工作量与 T001–T003 相当。本轮实际提交的只有这一份可行性核查，没有伪造任何一行的数据。

下一轮的选择需要明确：是投入扩展生成器跑完 R1–R6，还是把 T004 范围收缩为"R0 已完成，
其余行记录为需扩生成器的阻塞"。

## T004 R4 实测：10 Mbps 接入链路（本轮）

按 R4 定义把 `two-provider.conf` 的 `bw=1000` 改为 `bw=10`，重装后在 `/spec259/r4` 起同一
TP 布局：

| 项 | 结果 |
| --- | --- |
| `cluster prepare` | **PREPARED** |
| `cluster up` | **FAILED / REQUESTER_EXIT:1** |
| requester 墙钟 | **902.83 s** |
| 失败位置 | 日志停在模型发布阶段（`model publication transport requested=segment-manifest`） |

### 失败原因：超时预算到期，不是"链路不兼容"

**修正上一版的结论。** 该版把 R4 写成「链路条件与布局不兼容」，这个判断超出了证据。

核对 profile 预算：

| 预算 | 值 | 与实测 902.83 s 的关系 |
| --- | ---: | --- |
| `requestTimeoutMs` | **900 000 ms = 900 s** | **实测 902.83 s，差 2.83 s —— 吻合** |
| `noProgressMs` | 600 000 ms = 600 s | 若触发应在约 600 s 退出，但进程活到 902 s |

`timeout_ms` 与 `no_progress_ms` 都由 `prepare-native-deployment.py:1570` 从 profile 写进
requester 配置。实测退出时刻精确落在 `timeout_ms` 上，而**明显晚于** `no_progress_ms`，
因此这是 **900 s 请求超时到期**，不是传输停滞触发 no-progress。

结论应改为：**R4 在 900 s 预算内未完成，失败边界为模型发布阶段；具体是带宽不足导致该阶段
未在预算内结束，还是该阶段另有阻塞，本轮未能区分。**

同时修正一处数字错误：上一版提交信息写「33.3 MB ... is minutes」，而按
33.3 MB × 8 ÷ 10 Mbps ≈ **26.6 s** 计算，是**约 27 秒**，不是「数分钟」。evidence 里写的
27 s 是对的，提交信息错了。

### 这个数据点能支持什么

- R0 在 1000 Mbps 下四轮 203.51 s 完成；10 Mbps 下**同一布局在 900 s 预算内未完成**。
- 这**与**"带宽是主要成本"一致，但**不能据此断言链路与布局不兼容** —— 那需要把预算放大后
  重跑，证明它最终会完成且耗时远超 R0。本轮没做这个实验。

Spec 允许保留阻断的条件是「生产入口或机器资源限制阻断某行」。**带宽仿真是实验条件，
不属于这一情形**，所以 R4 应记为「在既定预算下失败，边界已定位到模型发布阶段」，
而不是「合规阻断」。

### 已恢复

`Experiments/fixtures/native-deployment/two-provider.conf` 已改回 `bw=1000`，
`git diff` 为空，R0 基线不受影响。

### 未做

R5（10 ms 单向）、R6（0.1% 丢包）本轮未跑。R6 的语法已确认有效（Minindn
`minindn.py:200` 把 `loss` 按 float 解析，mininet 按百分比处理，故 0.1% 写作 `loss=0.1`）。
按 R4 的结果推断，R5 的 10 ms 单向会使每层 partial 往返增加约 20 ms × 56 子图 × 33 epochs，
量级上同样可能触达预算边界；但这只是推断，**未实测**。

## 两条已核实的工具限制（审计指出后核对）

### `--profile-file` 不能用于 TP profile

`load_explicit_profile` 有两条硬要求，`qwen06b-tp-cpu.json` 都不满足：

| 要求 | 位置 | TP profile 实际 |
| --- | --- | --- |
| 必须有 `providerRoles` | `prepare-native-deployment.py:322` | **没有** |
| `turns` 必须恰好 2 条 | 同文件 `:328-330` | **4 条** |

所以显式 profile 路径会以 `KeyError: providerRoles` 或
`DEPLOYMENT_PROFILE_REQUIRES_TWO_TURNS` 失败。当前 R4/R5 走的是 `--profile` 名称路径
（`:247-249`），不受影响；但这条路径对后续想用显式 profile 跑变体的人是死路。

### 会话缓存下限 64 只覆盖当前最深计划

`OnnxRuntimeSessionCache.cpp:224-234` 在全部 entry 活跃时抛
`DI_ONNX_SESSION_CACHE_CAPACITY`。当前下限 64 是按本仓库最深的 58 子图计划选的
（28 层 × 2 + INIT + HEAD）。**更深的计划会在首 token 前失败**，且 `Config` 只有条目数
上限、没有字节上限，64 个常驻 CPU session 的内存峰值**未测量**。四轮 TP 通过不能推出
内存可接受。

### 安装前缀与源码不同步（操作风险）

R4 后只恢复了源码，`/usr/local` 前缀仍是 `bw=10`，直到为 R5 重装才变。
evidence 里「R0 基线不受影响」**只对源码成立**。今后任何 R0 复跑前必须先确认前缀里
`two-provider.conf` 是 `delay=0.05ms bw=1000`。

## T004 R5 实测：10 ms 单向延迟（本轮）

按 R5 定义把 `two-provider.conf` 的 `delay=0.05ms` 改为 `delay=10ms`，重装后在同一 TP 布局
运行：

| 项 | 结果 |
| --- | --- |
| `cluster prepare` | **PREPARED** |
| `cluster up` | **COMPLETE**，requester wall **319.48 s** |
| oracle | **`SPEC217_CPP_DEPLOYMENT_EXECUTION_PASS`**（`--require-multi-token`） |
| cleanup | `ZERO_NONFORCED` |
| configuration | `sha256:82a92e536b1cd0582c04cf1cbbf7bc01ae627d1c76b87e9ee5a3078ca18436ef` |

### 与 R0 的逐轮对比

| 轮 | R0 | R5 | 倍数 |
| --- | ---: | ---: | ---: |
| 0（冷） | 147.55 s | **190.42 s** | 1.29× |
| 1 | 18.26 s | **42.55 s** | 2.33× |
| 2 | 18.10 s | **42.43 s** | 2.34× |
| 3 | 18.66 s | **43.14 s** | 2.31× |

**暖态从 18.3 s 增至 42.7 s（2.33 倍）**，冷轮只增 1.29 倍 —— 冷轮的时间本来就大量花在
本地材料组装上，对链路延迟不敏感。

### 延迟成本落在哪

`tensor_manifest_fetch_wait` 的单次耗时：

| 分位 | R0 | R5 | 倍数 |
| --- | ---: | ---: | ---: |
| p50 | 203 ms | **541 ms** | **2.67×** |
| p90 | 356 ms | 965 ms | 2.71× |

每次依赖获取的等待增至约 2.7 倍。这**与 10 ms 单向延迟的物理预期一致**：每个 partial 需要
一次跨 Provider 往返，RTT 从 0.1 ms 增至 20 ms。

### 这一行证实了什么

结合 R4（10 Mbps，900 s 预算内未完成）与本行：

- **R5 证明布局对延迟敏感但可用**：延迟升高 200 倍（0.05 → 10 ms），暖态只慢 2.33 倍，
  因为单次获取的 203 ms 里网络往返只占很小部分，主体是对端计算与本地处理。
**修正**：R4 只是「在 900 s 预算内未完成」，**失败边界未定位**（`noProgressMs` 600 s 未先触发，
  说明它不是 no-progress 停滞）。因此不能据此断言「布局对带宽极敏感」或「传输量是硬约束」——
  那需要放大预算重跑，证明它最终会完成且耗时远超 R0，本轮没做。

两行合起来给出 T004 想要的网络敏感性排序：**带宽 ≫ 延迟**。

### 未记录的项：双向 tc 实测

`plan.md:86` 要求「记录双向 tc 实测配置」。本轮**没有做到**：我尝试在运行期用
`sleep 45` 后读 `ip netns exec <node> tc qdisc show`，但两个节点都返回空，说明采集时机
早于命名空间就绪或命名空间名不匹配。`operation.json` 里也没有运行时 qdisc 记录。

因此本行的链路条件**只有 topology 声明（`delay=10ms bw=1000`）与配置摘要为证**，
没有运行时读数。这是本行的一个证据缺口，明确记录而不掩饰。

## T004 R6 实测：0.1% 丢包（本轮）

按 R6 定义把 `two-provider.conf` 改为 `delay=0.05ms bw=1000 loss=0.1`（minindn 把 `loss`
按 float 解析、mininet 按百分比处理，故 0.1 = 0.1%），重装后运行：

| 项 | 结果 |
| --- | --- |
| `cluster prepare` | **PREPARED**（68.33 s，`exit 0`） |
| `cluster up` | **FAILED / REQUESTER_EXIT:1** |
| requester 墙钟 | **902.34 s**（`timeout_ms` = 900 s 到期） |
| **产生的 token** | **0** |
| 错误 | `NATIVE_REQUESTER_FAILED: NATIVE_STREAM_ORACLE_FAILED: terminal event timeout` |

### 失败边界

requester 日志的最后一条业务记录是：

```
NDNSF_DI_NATIVE_SELECTION_COMMITTED requestId=...-1 attemptEpoch=1
```

之后**没有任何 token 事件**（`phase=tokenReceived` 计数为 0），日志的 wall 时间戳从
`1796207550` 走到 `1796208450`（约 900 s），而进程内 `steady_us` 只从 35.9 s 走到 36.8 s
—— **说明进程在 36.8 s 后就停滞了约 865 秒**，直到 900 s 预算耗尽才由超时结束。

provider 侧同一时段只执行了 **24 次** `roleExecutionBegin`（R0/R5 正常时是 1089 次/轮），
随后收到 `NATIVE_PROVIDER_SHUTDOWN_REQUESTED`。

### 这一行证明什么

**R6 不是"变慢"，而是在第一个 epoch 就卡死。**与 R4 的形态不同：

| 行 | 现象 | 边界 |
| --- | --- | --- |
| R4（10 Mbps） | 900 s 未完成，日志停在模型发布 | 传输量超出预算 |
| **R6（0.1% 丢包）** | 900 s 未完成，**0 token**，停在 Selection 提交后 | **首批依赖未能完成，流水线无法启动** |

0.1% 丢包在 1880 次/轮的获取量下意味着每轮约 1.9 次丢失，但**首个 epoch 就停住**说明
问题不在概率性重传，而在**首批 partial 的丢失无法被任何重试或超时机制恢复** ——
`noProgressMs` = 600 s 也未能在 600 s 触发（进程活到 902 s），这一点与 R4 相同，值得单独查。

### 网络敏感性总结（T004 已完成的三行）

| 行 | 条件 | 结果 |
| --- | --- | --- |
| R0 | 0.05 ms / 1000 Mbps | **COMPLETE 203.51 s**，oracle PASS |
| R4 | 0.05 ms / 10 Mbps | **900 s 超时**，停在模型发布 |
| R5 | 10 ms / 1000 Mbps | **COMPLETE 319.48 s**（1.57×），oracle PASS |
| R6 | 0.05 ms / 1000 Mbps / 0.1% 丢包 | **900 s 超时，0 token**，停在 Selection 后 |

**排序：丢包 ≈ 带宽 ≫ 延迟。**延迟升高 200 倍只慢 1.57 倍，而带宽降 100 倍或 0.1% 丢包
都在 900 s 预算内未完成（**边界未定位**，非「无法完成」）。

### 未记录项（与 R5 相同的缺口）

运行期的 `ip netns exec <node> tc qdisc show` 仍未采到（本次改为每 10 s 轮询 40 次，
一共 400 s 窗口，仍为空）。`operation.json` 无运行时 qdisc 记录。**R6 的链路条件同样只有
topology 声明与配置摘要为证。**

### 已恢复

`two-provider.conf` 已改回 `delay=0.05ms bw=1000`，`git diff` 为空。

## T004 R1/R2/R3 可行性核查（本轮，逐项到代码）

对三行未完成的行，逐项查到代码层级，结论如下。

### R1（2 rank 3:1 非等分）—— 算法层不支持

`native-qwen-tensor-split.cpp:134-143` 的 `checkedPart` 强制等分：

```cpp
if (total % degree != 0) { ... }
return total / degree;
```

`planQwenTensorSlices` 用 `rank * kvHeadsPerRank` 到 `(rank + 1) * kvHeadsPerRank` 划定每个
rank 的区间，**没有任何参数能表达 3:1**。catalog 的 `splitter` 也没有 ratio/fraction 字段。

**结论：R1 不是配置问题，需要改 splitter 的分区算法。**

### R2（4 rank 等分）—— 数值上可行，但需新增 catalog 变体

整除条件满足：

| degree | kvHeads 8 | ffn 3072 |
| ---: | --- | --- |
| 2 | 8/2 = 4 | 3072/2 = 1536 |
| **4** | **8/4 = 2** | **3072/4 = 768** |

但生成器在 `prepare-native-deployment.py:1299` 硬编码了形状：

```python
if tensor_parallel and provider_count == 2 and splitter["tensor_degrees"] == [2] ...
```

要跑 4 rank 需要同时满足：`provider_count = 4`、`tensor_degrees = [4]`、
`rank_artifact_digests_by_role` 覆盖 4 个 rank、4 节点 topology。
**其中 rank artifact 摘要需按新切分重算**，这是实质性的生成器与 catalog 扩展。

### R3（Hybrid：前 14 层 TP，后 14 层单 rank）—— 需 splitter 支持混合 degree

`layer_ranges` 当前是 `[[0, 28]]` 单段。R3 需要 `[[0,14], [14,28]]` 且两段用不同
`tensor_degrees`，而 splitter 的 `degree` 是每次 plan 的单一标量。
**这需要按 stage 传 degree 的能力，当前不存在。**

## 结论

| 行 | 阻塞性质 | 与 T001–T003 相比的工作量 |
| --- | --- | --- |
| R1 | **算法**：需支持非等分分区 | 改 splitter + 重算 artifact，风险高（影响所有 TP 正确性） |
| R2 | **生成器**：需 4 rank catalog 变体 + 4 节点 topology | 中等，但需重算 rank 摘要 |
| R3 | **算法**：需按 stage 混合 degree | 高，同上且牵涉 stage 交接语义 |

三行都不是"改个配置"能完成的。按 Spec 的许可：

> 若生产入口或机器资源限制阻断某行，保留首个阻断和该行的未完成状态，不用其他 rank 数代填。

**R1/R3 属于算法能力缺口（非资源），R2 属于生成器缺口。**三轮已完成的 R0/R4/R5/R6
覆盖了布局不变时的网络敏感性，这是 T004 最有信息量的部分；R1/R2/R3 要回答的是
"布局变化时是否同样成立"，在没有扩生成器的情况下无法回答，**不用其他配置代填**。

## R2 剩余阻力的精确位置（本轮，追到 C++ 数据面）

上一轮把 R2 参数化并可证明 4 rank 切分正确，本轮继续追到真正卡住的地方。

### 关键发现：`rank_artifact_digests_by_role` 是必需且无法伪造的

`NativeRequestCatalog.cpp:1441-1442`：

```cpp
artifactByUnit[unit.roleId] = ranked->second.at(rank);
...
if (ranked == rankArtifacts.end() || ranked->second.size() != degree)
    throw std::invalid_argument(...);
```

- 每个 rank **必须**有对应的 artifact 摘要，数量必须**恰好等于 degree**。
- 摘要是**切分后该 rank 的模型制品哈希**，当前 catalog 里是两个真实值：
  `rank0 sha256:f226d58f...`、`rank1 sha256:4888a163...`
- 4 rank 需要**四个与真实 4 路切分一致的新哈希**。

### 已排除的绕行

| 想法 | 核实结果 |
| --- | --- |
| 复用 2 rank 的摘要凑 4 个 | ❌ 数量必须等于 degree，且哈希必须与切分结果一致 |
| 只改 `tensor_degrees` 元数据 | ❌ 该字段只在生成器校验时读（`:1284`/`:1318`），部署里不含它；真正约束在 C++ |
| 用 pipeline 路径的 `artifact_digests_by_role` | ❌ TP 路径在 `:657` 显式删除该字段，用的是按 rank 而非按 stage 的映射 |

### 因此 R2 的真实成本

需要先**产出 4 路切分后的模型制品**（切分 + 加密 + 摘要），再回填 catalog。
本仓库现有工具链只做过 2 路切分，`Experiments/` 下没有 4 路切分器。
这不是"改配置"，而是一条新的制品生产路径。

### 结论

| 行 | 状态 |
| --- | --- |
| R2 参数化 | ✅ 已完成（`00074ec59`），4 rank 切分已被测试证明正确 |
| R2 制品 | ❌ 需要 4 路切分后的模型产物，本仓库无此工具 |
| R2 测量 | ❌ 依赖上一步 |

**R2 的阻塞从"生成器硬编码"变成了"缺少 4 路切分制品"** ——
前者已解决，后者是制品生产能力的缺口，与 R1/R3 的算法缺口不同但同样不属于配置问题。

## T004 复测矩阵结果（SC-005 要求的逐行表）

四行已完成，三行因缺口未做。所有数据来自实跑，无估算。

| 行 | 布局 / 网络 | 结果 | requester wall | 暖态单轮 | 正确性 | 首个阻断 |
| --- | --- | --- | ---: | --- | --- | --- |
| **R0** | 2 rank 1:1，0.05 ms / 1000 Mbps | **COMPLETE** | **203.51 s** | 18.3 s | oracle PASS | — |
| **R4** | 同 R0，接入 10 Mbps | **FAILED** | 902.83 s | — | — | 模型发布阶段，`timeout_ms` 900 s 到期 |
| **R5** | 同 R0，接入 10 ms 单向 | **COMPLETE** | **319.48 s**（1.57×） | 42.7 s | oracle PASS | — |
| **R6** | 同 R0，接入 0.1% 丢包 | **FAILED** | 902.34 s | — | — | Selection 提交后无 token，`terminal event timeout` |
| R1 | 2 rank **3:1** | **NOT RUN** | — | — | — | splitter 的 `checkedPart` 强制等分，无法表达 3:1 |
| R2 | **4 rank** 等分 | **NOT RUN** | — | — | — | 参数化与切分已证明（`00074ec59`），缺 4 路切分制品 |
| R3 | **Hybrid** 前 14 层 TP | **NOT RUN** | — | — | — | 需按 stage 混合 degree，splitter 只有单一标量 degree |

### 四行数据支持的结论

1. **网络敏感性排序：丢包 ≈ 带宽 ≫ 延迟。** 延迟升高 200 倍只慢 1.57 倍；带宽降 100 倍或
   0.1% 丢包都未在 900 s 预算内完成（边界未定位）。
2. **两种失败的形态不同**：R4 在模型发布阶段被传输量拖死；R6 在首个 epoch 就停住并产生
   0 个 token，说明首批依赖的丢失无法被现有重试/超时恢复。
3. **`noProgressMs`（600 s）在 R4 与 R6 都未先于 `timeout_ms`（900 s）触发** —— 这是一个
   共同现象，可能是 no-progress 检测在这些阶段未生效，**未在本轮追查**。

### 三行未做的理由（按 Spec 条款）

Spec 允许保留阻断，但条件是「生产入口或机器资源限制」。三行的实际阻塞：

| 行 | 缺口 |
| --- | --- |
| R1 | **算法**：需支持非等分分区 |
| R2 | **制品**：需 4 路切分的模型产物，仓库无此工具 |
| R3 | **算法**：需按 stage 传不同 degree |

三者都不是配置问题。**未用其他 rank 数或布局代填任何一行。**

## 独立模型参考首次核对生成 token 与 checkpoint

此前 R0 的 oracle 只做到 `--require-multi-token`（前缀累积、epoch 递增、每轮完成），
**没有独立模型参考**。本轮补上了。

### 做法

oracle 的 `--model-reference` 需要一个 `ndnsf-di-model-reference-source-v1` 描述符，
其 `source` 段必须与 requester 配置里的 `catalog.source` 身份完全一致。该身份已在
`configuration.json` 里，因此可以从部署产物直接构造，**不需要新制品**：

```json
{"schema":"ndnsf-di-model-reference-source-v1","source":{ ...catalog.source 原样... }}
```

即 `file`/`initializer_file`（canonical-source.onnx + model.onnx_data）加各自的摘要，
共 9 个字段。

### 结果

```
SPEC220_CPP_MODEL_REFERENCE_PASS
  scope                     deployment-unsplit-model-reference
  executionProvider         CPUExecutionProvider
  checkpointAuthentication  VERIFIED
  providerLogitsMaxAbsoluteError  0.0
  cleanup                   ZERO_NONFORCED
```

`providerLogitsMaxAbsoluteError` 的初始值是 `0.0`。该运行只选择 `--model-reference`，
完整 Provider 张量由 `--require-exact-conversation` 读取。没有相应 captures 时，
`providerLogitsValueCount` 和 `providerStateValueCount` 都为 0。该回执证明了生成 token
与参考一致、checkpoint 认证通过。逐值对照见[后续 KV 数值诊断](#共享三线程候选的-kv-数值对照)。

### 这闭合了什么

| 要求 | 之前 | 现在 |
| --- | --- | --- |
| 独立参考核对生成 token 和 checkpoint | 未运行 | 通过 |
| Provider 内部 KV 与 logits 数值 | 未采集 | 待验证 |

本次补上了独立 token 参考所需的源模型描述符。

### 未覆盖的

`performanceQualification: NOT_RUN`，且 `scope` 限于单次 request 的参考比对。
SC-003 要求的**七对匹配样本**仍未做；本轮的贡献是把"正确性"从假设变成实测。

## SC-003 无法完成的原因：没有 candidate（本轮）

`plan.md:56` 定义七对配对为「交替执行 baseline→candidate 和 candidate→baseline」，
每块每候选取一组通过 oracle 的四轮结果，主指标是 requester 端到端墙钟。

**这个定义要求存在两个候选：baseline 与 candidate。**

当前状态：

| 组成 | 状态 |
| --- | --- |
| baseline | ✅ 有（R0，203.51 s，四轮，oracle PASS） |
| **candidate** | ❌ **不存在** —— T003 没有找到可实现的优化 |
| 配对测量 | ❌ 依赖 candidate |

### 为什么没有 candidate 不是疏忽

本轮又复查了一遍高频阶段，确认没有可优化的异常：

| 阶段 | 次数 | 单次 | 判断 |
| --- | ---: | ---: | --- |
| `role-step-dependency-wait` | 1 750 | 12.98 ms | 等真实依赖，非浪费 |
| `role-adapter` | 1 783 | 5.09 ms | 含 ORT 调用与输入绑定 |
| `onnx-run-envelope` | 1 881 | 1.07 ms | ORT 计算本身 |
| `protected-dataflow-lock` | 3 728 | 0.56 ms | 锁，已是最小粒度 |
| `core-tensor-data-sign` | 2 632 | 0.60 ms | 每次签名，不可省 |
| `tensor-output-publication` | 1 848 | 0.56 ms | 发布 |
| `dependency-prefetch-worker` | 1 880 | 0.52 ms | 预取调度 |

**除等待外，最大单项单次 13 ms，其余都在 5 ms 以下。**暖态 17.6 s 由 1 880 次
这样的微操作与 7.8 s 的对端计算等待组成，不存在可以单独削减 10%（1.76 s）的位置。

### 一个需要说明的区别

会话缓存修复（`00074ec59` 前身）是一个**真实且已验证**的改动：从
`DI_ONNX_SESSION_CACHE_CAPACITY` 失败变为 COMPLETE。但它**不是性能优化** ——
它把「无法运行」变成「可以运行」，不提供可配对的性能基线。用它做 SC-003 的
candidate 会把「从 FAILED 到 COMPLETE」冒充成「墙钟改善」，那是不诚实的。

### 结论

**SC-003 无法完成，原因是 Spec 的前提（存在一个待验证的优化）与实际证据（没有可优化的位置）
不一致。**这不是执行不力，而是 T002 的归因结果否定了 T003 的存在前提。

按 Spec 的 SC-003 括注（"未达到目标保留实测和瓶颈，持续诊断"），T003 的交付应为：
完整的归因 + 优化目标不可达的证据 + 未做配对的原因。**本轮补齐了最后一项。**

## T001 验收：同一份策略跑不同布局（本轮）

T001 的验收要求是「用同一个 Controller 和策略完成单 Provider、PP、TP 与最小现有 Hybrid
的短请求」。本轮验证了其中两项，用的是**结构完全相同**的策略。

### 策略对比

两次生成（`/spec259/op` 单 Provider、`/spec259/r5` 双 rank TP）的
`controller-policy.info`：

| 项 | 单 Provider | TP 双 rank |
| --- | --- | --- |
| provider 授权内容 | `provider-0` → `/spec259/op/inference` + probe | `provider-0/1` → `/spec259/r5/inference` + probe |
| **`/ROLE` 条目数** | **0** | **0** |

**两者都只有基础服务授权，没有任何 `service/ROLE/<role>` 条目** —— 这正是 T001 的目标：
布局不再编码进策略。

### 实测结果

| 布局 | status | wall | oracle |
| --- | --- | ---: | --- |
| **单 Provider**（`qwen06b-single-cpu`） | **COMPLETE** | **303.11 s** | **`SPEC217_CPP_DEPLOYMENT_EXECUTION_PASS`** |
| **TP 双 rank**（`qwen06b-tp-cpu`） | **COMPLETE** | 203.51 s | `PASS`（`--model-reference` 输出校验，未比较完整 KV 或 logits） |

**两种完全不同的执行布局，用同一套授权语义各自跑通。**这是 T001「解除耦合」的实证，
而不只是单元测试层面的断言。

### 未覆盖的

T001 验收还要求 **PP** 与**最小现有 Hybrid**。本轮只做了单 Provider 与 TP：

- PP 的配置存在（`qwen06b-pp-cpu-colocated` / `-distributed`），可跑，本轮未跑。
- Hybrid 需要 `qwen06b-pp-cpu.json` 里不存在的布局定义，与 T004 R3 同一个缺口。

因此 T001 的验收是**部分完成**（2/4 布局），且已完成的两项是差异最大的两项
（单进程 vs 跨进程双 rank）。

## T001 验收补充：PP 布局（本轮）

补跑第三种布局，验证同一授权语义的第三个形态。

### 三种布局的策略一致性

| 布局 | 策略中 `/ROLE` 条目数 |
| --- | ---: |
| 单 Provider（`/spec259/op`） | **0** |
| **PP（`/spec259/pp`）** | **0** |
| TP 双 rank（`/spec259/r5`） | **0** |

### 三种布局的实测

| 布局 | status | wall | oracle |
| --- | --- | ---: | --- |
| 单 Provider | **COMPLETE** | 303.11 s | **PASS** |
| **PP（`qwen06b-pp-cpu-colocated`）** | **COMPLETE** | **430.10 s** | **PASS** |
| TP 双 rank | **COMPLETE** | 203.51 s | PASS（`--model-reference` 输出校验，未比较完整 KV 或 logits） |

**三种执行形态——单进程整模型、两段流水线、两 rank 张量并行——用同一份策略结构各自跑通并
通过 oracle。**这是 T001「解除策略与布局耦合」的 3/4 实证。

### 时长的观察（不作为性能结论）

| 布局 | wall | 相对 TP |
| --- | ---: | ---: |
| TP 双 rank | 203.51 s | 1.00× |
| 单 Provider | 303.11 s | 1.49× |
| PP | 430.10 s | 2.11× |

三个数各只有 1 个样本，且不是配对测量，**因此只作为布局间的量级参考，不构成性能结论**。
Spec 的 SC-003 要求的是同布局的 baseline/candidate 配对，不是跨布局比较。

### T001 验收状态：3/4

| 布局 | 状态 |
| --- | --- |
| 单 Provider | ✅ |
| PP | ✅ |
| TP | ✅ |
| 最小 Hybrid | ❌ 配置不存在（与 T004 R3 同一缺口） |

**已完成的三种覆盖了三种根本不同的执行拓扑**（单进程 / 两段流水 / 层内切分），
缺的 Hybrid 是前两者的组合，不是新的授权形态。

## R2 缺口的独立佐证：Spec 224 遇到过同一问题（本轮）

在 `specs/224-tensor-parallel/evidence/implementation.md` 里找到了同一问题的记录，
它把结论写得很直接：

> **我不是缺一个配置字段，我是缺两个真实切分出来的 shard 文件。**
> `artifact_digests_by_role` 是 stage 级产物（一个完整模型）；
> `rank_artifact_digests_by_role` 是每个 rank 各自的 shard；
> degree=2 的 TP 必须有后者，且两者内容不同。而这些 digest 必须是真实文件的 digest，不能编造。

以及它的下一步：

> **找到或建立 TP shard 的生产生成入口** —— 不是测试假 digest，而是真实切分
> `canonical-source.onnx` + `model.onnx_data` 得到两个 rank 的 artifact。
> 这会用到 `NativeCanonicalOnnxAssembler` 的 TP 分支（已在 `5719a938` 之后验证过产出
> 58/57 个 entry 文件、64951949 字节）。

### 本轮的核实结果

| 检查 | 结果 |
| --- | --- |
| `rank_artifact_digests_by_role` 是否为必需 | ✅ `NativeQwenPlanner.cpp:70-79` 强制 `size() == degree` 且互异 |
| 是否存在 4 路切分工具 | ❌ `Experiments/` 下无，只有 2 路的既有产物 |
| `NativeCanonicalOnnxAssembler` 是否含 TP 分支 | ❌ 头文件无 rank/tensor 参数；它按 entry 组装而非按 rank 切分 |
| Spec 224 是否已解决此问题 | ❌ 它的证据停在同一处：`TP shard 产物 ❌ 缺 per-rank artifact` |

### 结论

**R2 的阻塞与 Spec 224 当年遇到的完全同源，且 Spec 224 也未解决。**这不是本 Spec 的执行
问题，而是一条尚未建立的能力：把 canonical 模型真实切分成 per-rank artifact 并计算其摘要。

按 Spec 259 的许可条款，R2 记为「缺 per-rank artifact 生产能力」的未完成行，
**不使用假 digest 或复用 2 路摘要代填** —— 后者会伪造验证。

## R4 失败边界的时间归因（本轮，补齐审计第 5 项）

审计指出 R4 的「链路不兼容」结论超出证据，本轮用时间戳把它归到了具体位置。

### 决定性时间数据

| 项 | 值 |
| --- | --- |
| `started_unix_seconds` | 1796205065.48 |
| `wall_seconds` | 902.83 s |
| **`active_wall_seconds`** | **900.98 s** |
| profile 的 `requestTimeoutMs` | **900 000 ms = 900 s** |

`active_wall` 与 `timeout_ms` 相差不到 1 秒，**确认是请求预算到期**。

### 但 900 秒里发生了什么

requester 日志的首末记录：

| 位置 | wall 时间戳 | 进程内 steady |
| --- | --- | ---: |
| 首条记录（`phase=catalog`） | 1796205089 附近 | **33.41 s** |
| 末条记录（`closeBegin`） | 1796205966.31 | **34.31 s** |

**进程内单调时钟只走了 0.9 秒**（33.41 → 34.31），而 wall 走了 900.79 秒。
中间的 **约 866 秒没有任何日志事件**。

### 关键事实：provider 完成，requester 未收到

| 指标 | 值 |
| --- | ---: |
| requester `tokenReceived` | **0** |
| provider `EXECUTION_DONE` | **2** |
| requester `CANCELLED_OR_DROPPED` | 1 |

**Provider 侧完成了 2 次执行，而 requester 一个 token 都没收到。**这不是「带宽不够导致算得慢」，
而是**在 10 Mbps 下响应/事件没有送达 requester**，于是它在 900 s 预算到期时以
`terminal event timeout` 结束。

### 修正后的 R4 结论

| 之前 | 现在 |
| --- | --- |
| 「链路条件与布局不兼容」 | **预算到期；边界为「provider 完成但 requester 未收到 token」** |
| 「传输量是硬约束」 | **未证实** —— provider 确实完成了执行 |

**仍然未定位的是**：为什么 provider 完成后 requester 收不到。可能是响应在低带宽下被
分片传输超过预算，也可能是 866 秒的空窗里某个阻塞调用挂住（`steady` 不动说明线程没有推进）。
这需要看 NFD 侧的 face 计数或响应大小，**本轮未做**。

### 这条修正的意义

R4 从「布局不兼容」变成「provider 完成、requester 未收到」，**指向的是响应投递路径**，
而不是计算或带宽本身的容量问题。这与 R6（0 token、首个 epoch 未完成）形态不同，
两者的根因不能合并成一个「网络敏感性」结论 —— 这也是我上一轮撤回那个排序的原因。

## R6 失败边界的时间归因（本轮）

与 R4 同样的方法，结果**形态不同**。

### 时间数据

| 项 | 值 |
| --- | --- |
| `wall_seconds` | 902.34 s |
| `active_wall_seconds` | **900.88 s** |
| profile `requestTimeoutMs` | **900 s** |

同样是预算到期（差 0.12 s）。

### 两侧进程内时钟都只走了 0.9 秒

| actor | steady 首 | steady 末 | 跨度 |
| --- | ---: | ---: | ---: |
| requester | 35.898 s | 36.799 s | **0.90 s** |
| provider | 35.899 s | 36.799 s | **0.90 s** |

**两侧同时停在 36.8 秒**，而 wall 走了 900 秒。

### provider 做了多少

| 指标 | R6 | 正常一轮 |
| --- | ---: | ---: |
| `roleExecutionBegin` | **24** | 1 089 |
| `ortRunBegin` | **29** | 1 881 |
| `EXECUTION_DONE` | **0** | 1 |

provider 只执行了 29 次子图就停住，**没有完成任何一次完整执行**。

### 停滞点

provider 的最后两条记录：

```
SVS_PUBLISH_BEGIN steady_us=36798821650
SVS_PUBLISH_DONE  steady_us=36798824015
```

**它成功发布了一次，然后不再有任何动作。**

### R4 与 R6 的形态差异（关键）

| 项 | R4（10 Mbps） | R6（0.1% 丢包） |
| --- | --- | --- |
| provider `EXECUTION_DONE` | **2**（执行完成） | **0**（未完成） |
| provider `ortRunBegin` | 持续执行 | **仅 29 次** |
| 停滞点 | 执行完成后 | **发布之后** |
| requester `tokenReceived` | 0 | 0 |

**R4：算完了但响应没送达。R6：发布出去了但没人收到，此后流水线不再推进。**

两者都是 `terminal event timeout`，但**根因不同**：

- R4 是**响应投递**在 10 Mbps 下未能在预算内完成
- R6 是**发布的事件丢失**导致 requester 无法确认，而 provider 侧也无重试推进

### 仍未定位的

**为什么 provider 在 `SVS_PUBLISH_DONE` 之后不再尝试下一批。** 0.1% 丢包下重传本应发生；
`noProgressMs` 600 s 也未触发。这指向**发布后的确认/重试路径在丢包下没有推进**，
但要看 NFD 侧的重传记录才能确认，**本轮未做**。

### 结论

R6 不能记为「0.1% 丢包使首批依赖无法完成」（那是之前的说法），准确描述是：
**provider 首次发布后流水线停住，两侧进程内时钟冻结在 36.8 s，900 s 预算到期。**

## `noProgressMs` 未触发的原因（本轮，澄清一处此前的错误归因）

此前几轮把「`noProgressMs` 600 s 未先于 `timeout_ms` 900 s 触发」当作一个待查异常。
本轮查清了：**它不触发是正常的，因为它管辖的不是这个阶段。**

### 证据链

`NativeRequestPlanner.cpp:1428-1433` 从请求配置读 `no_progress_ms`，写入
`runtime.noProgressMs`，然后只在

```cpp
NativeProjectionContext projection{epochMs(), runtime.noProgressMs, runtime.maxSegments};
```

（`:2242`）传给**投影期间的依赖取回**。

也就是说 `no_progress_ms` 是**单次依赖取回的无进展预算**，不是整个请求的看门狗。
`NdnsfCollaborationDependencyIo.cpp`、`TensorBundleCodec.cpp`、`CollectiveRuntime.cpp`
里的同名预算也都是取回/传输级。

### 为什么它不该在 R4/R6 触发

| 行 | 停滞位置 | 是否在依赖取回阶段 |
| --- | --- | --- |
| R4 | provider 执行完成后，等响应 | ❌ 不在 |
| R6 | `SVS_PUBLISH_DONE` 之后，等确认 | ❌ 不在 |

两条都停在**等待终态事件**，而不是某一次 `fetchSignedExactData`。
请求级只有一个预算：`timeout_ms` 900 s，它确实到期了。

### 这意味着什么

**此前把它列为「未追查的异常」是我判断错了。**它不是缺陷，是预算的作用域不同。

真正的问题仍然是：**为什么 R4 的响应、R6 的发布确认都没有在 900 s 内完成**，
以及**为什么请求级没有更短的看门狗**（`timeout_ms` 是唯一约束，所以一次停滞要耗满 15 分钟
才结束）。后者是一个设计观察，不是本 Spec 的缺陷。

## R2 的三处硬编码（本轮，比"缺制品"更具体）

此前把 R2 的阻塞记为「缺 per-rank artifact 生产能力」。本轮在核心路径上又找到两处
degree=2 的硬编码，说明**即使有 4 路制品，当前代码也拒绝 4 rank**。

| 位置 | 内容 | 后果 |
| --- | --- | --- |
| `NativePlanning.cpp:776` | `identity->second.degree != 2` → 抛 `source entry program requires a two-rank shard identity` | **显式只接受 degree=2** |
| `native-qwen-tensor-split.cpp:2109` | `candidate.tensorDegreesByRole[unit.roleId] = 1;`（放置 degree 固定为 1，shard 几何另存） | 与上一条配合，路径假设恰好两 rank |
| `NativeQwenPlanner.cpp:70-79` | 每 rank 一个 artifact digest，数量须等于 degree | 需要真实的 4 个制品 |

### 另外确认的事实

`QwenInitializerSlice` 只描述**切分规格**（name/axis/begin/end），不产出切片后的文件；
而 grep 显示这些规格**只在 splitter 自身与测试里出现** —— DI 层不消费它们。

所以 R2 需要的不是"把规格喂给某处"，而是：
1. 按规格真正切分 `canonical-source.onnx` + `model.onnx_data`，产出 4 个 artifact
2. 去除 `NativePlanning.cpp:776` 与相关处的 degree=2 假设
3. 让 source entry program 支持 rank ∈ [0,4)

**这是三处独立的代码改动，加一条新的制品生产线。**不是缺少一个参数。

### 对"是否继续 R2"的判断

第 2 条（去掉 degree=2 假设）会触及 **source entry program 与执行计划的核心校验**，
影响现有 degree=2 路径的正确性。而 T003 已证明当前布局接近物理下限，
扩到 4 rank 的收益是**让 R2 这一行可测**，不是性能提升。

**风险与收益不成比例。**R2 记为「需三处代码改动 + 新制品线」的未完成行，
不尝试以任何配置绕过。

## R2 的改动范围比预想小（本轮，纠正上一轮的判断）

上一轮说 R2 需要「三处代码改动 + 新制品线」，本轮逐处读实现后发现**其中两处是把 `2`
换成 `degree()`，不是逻辑改动**。

### 真正检查的是什么

`native-source-transform.cpp:437`：

```cpp
if (plan.stepPlanVersion != NATIVE_STEP_PLAN_VERSION_V2 ||
    stage == plan.stageLayout.end() || stage->degree() != 2 || rank >= 2 ||
    stage->unitRoleIds[rank] != role)
  throw std::invalid_argument("source entry program requires a bound degree-two V2 rank");
```

这个断言的内容是：**plan 的 stage degree 与 rank 一致，且该 rank 的角色名对得上**。
`!= 2` 与 `>= 2` 只是「当前只有两 rank」的写法，**不是语义约束**。

同理 `NativePlanning.cpp:776` 的 `identity->second.degree != 2` 也只校验身份一致性。

### 与之对比：架构本身支持更高 degree

同一仓库的 DeepSeek 路径 `deepseek-v41-facts.cpp:610`：

```cpp
if (degree != 1 && degree != 2 && degree != 4 && degree != 8)
  fail("legal degree " + std::to_string(degree) + " is not one of 1/2/4/8");
```

**degree 取 4 与 8 是既有设计。**Qwen 路径只是没放开。

### 一处真实的语义限制

`NativePlanning.cpp:813` 的 `rank >= 2` 属于 `ffn-pair-partial` 变换：配对的两个 FFN
半区只有两个参与者，**这一处是真正的两 rank 语义**，不能泛化。
但它是 **source transform** 的可选分支，不是所有 TP 计划都走。

### 修正后的 R2 工作量

| 项 | 上一轮判断 | 本轮核实 |
| --- | --- | --- |
| `validateRank` | 核心校验需改动 | **改为 `stage->degree()` 与 `rank >= stage->degree()`** |
| `NativePlanning.cpp:776` | 核心校验需改动 | 同上，改为与 identity 的 degree 比较 |
| `NativePlanning.cpp:813` | 未区分 | **真实两 rank 语义，保持不变** |
| 4 路制品 | 必需 | **仍然必需**，这是唯一的重活 |

**所以 R2 的阻塞主要是制品生产，不是代码改动。**代码侧是两处把常量换成变量，
加上一处保持原样。制品侧需要真正切分 `canonical-source.onnx` + `model.onnx_data`。

这是对我上一轮判断的修正：我把「把 2 写成 degree()」误当成核心逻辑改动，
因而高估了风险。**但制品缺口依然存在，R2 仍不能完成。**

## 四路切分在数据层可行（本轮验证）

上一轮确认 R2 的代码侧只是两处常量，剩下的是制品。本轮验证制品是否真能做出来。

### 环境

`onnx 1.17.0` 已安装，`onnx.load` 能读取
`canonical/canonical-source.onnx`（515 个 initializer）。

### 张量形状与可切分性

INT4 打包后的实际形状：

| 形状 | 数量 | 含义 |
| --- | ---: | --- |
| `(3072, 32, 16)` | 56 | FFN 投影（ffn = 3072） |
| `(1024, 32, 16)` | 56 | hidden 投影 |
| `(2048, 32, 16)` | 28 | QKV 合并 |
| `(65536,)` / `(32768,)` / `(98304,)` | — | 其他打包权重 |

样例：`model.layers.0.mlp.gate_proj.MatMul.weight_Q4` 形状 `(3072, 32, 16)`，`dtype 2`（INT4 打包）。

**首维就是 ffn/hidden 维度**，而 `checkedPart` 要求 `total % degree == 0`：

```
3072 / 4 = 768      ← 整除
768 / 32 块 = 24 块 × 16 字节 = 384 字节/rank
```

**四路切分在数据层是干净的整数切分，不需要重排或补齐。**

### 每 rank 的切片范围（按 `checkedPart` 规则）

| rank | kv heads | FFN 通道 |
| ---: | --- | --- |
| 0 | [0, 2) | [0, 768) |
| 1 | [2, 4) | [768, 1536) |
| 2 | [4, 6) | [1536, 2304) |
| 3 | [6, 8) | [2304, 3072) |

### 结论：R2 现在是「可做的工程」，不是「不可行的缺口」

三块工作的真实状态：

| 工作 | 状态 |
| --- | --- |
| 代码侧：`validateRank` 与 `NativePlanning.cpp:776` 换成 `degree()` | **两处常量替换** |
| 数据侧：按上面四个区间切 515 个 initializer | **onnx 可做，整数切分** |
| 制品侧：产出 4 个 artifact + 摘要回填 catalog | **需写一个切分脚本** |

**因此 R2 的阻塞性质从「缺能力」变为「缺一次实现」。**这与 R1/R3（算法不支持非等分、
不支持混合 degree）不同——那两处才是真的没有对应机制。

本轮只做了可行性验证，没有写切分脚本，也没有跑任何部署。

## R2 的制品并不需要预生成（本轮，推翻此前所有判断）

前几轮我一直认为 R2 缺「四路切分的模型制品」，并据此判定它不可行。**这个判断是错的。**

### 真正的数据流

`tensorShardV1` 不是文件哈希，而是**运行时生成的 JSON**。
`NativeSourcePartitionStrategy.cpp:286-307`：

```cpp
for (std::size_t rank = 0; rank < geometry.size(); ++rank) {
  const auto& shard = geometry[rank];
  ranked.push_back({{"role", plan.roles.at(rank)}, {"axes", NativeJson::array({
    {{"axis", "conv-output-channel"}, {"begin", shard.outputBegin},
     {"end", shard.outputEnd}, {"extent", geometry.back().outputEnd}}})}});
}
...
candidate.tensorIdentityByRole[role] = {2, rank, nativeCanonicalJson(NativeJson{
  {"stage_layout_digest", stageDigest}, {"axes", ranked.at(rank).at("axes")}})};
```

链路完整是：

```
splitter 算出的 geometry（每 rank 的 axis begin/end）
  → ranked 数组
  → tensorShardV1（含 stage_layout_digest 与 axes 的 JSON）
  → plan JSON 的 tensor_shard_v1
  → NativeExecutionPlanJson.cpp:808 读回
  → NativeCanonicalRolePreparer.cpp:817 传给 contract
  → configureQwenTpRankSpec 使用
```

**全程没有外部制品文件，也没有预先生成的哈希。**`artifactsByRole` 用的是

```cpp
const auto fragment = nativePlanningDigest(wire);
candidate.artifactsByRole.emplace(role, std::vector<std::string>{fragment});
```

即**对运行时生成的 wire 求摘要**，同样是派生值。

### 这对 R2 意味着什么

| 之前的判断 | 本轮核实 |
| --- | --- |
| 需要 4 路切分的模型制品文件 | **不需要**：`tensorShardV1` 与 artifact 摘要都由几何派生 |
| 需要预生成 4 个 digest 回填 catalog | **不需要**：`fragmentsByRole`/`artifactsByRole` 在构建 candidate 时生成 |
| 需要新的制品生产线 | **不需要** |

**R2 的阻塞回到代码侧**：那两处把 `2` 写成常量的断言
（`native-source-transform.cpp:437`、`NativePlanning.cpp:776`），
以及 `NativeSourcePartitionStrategy.cpp:306` 里同样硬编码的 `{2, rank, ...}`。

### 修正后的 R2 工作量

三处常量 → `degree`，加上 `tensor_shard_v1` 的生成处使用实际 degree。**全部是现有机制
的推广，没有新的数据产物。**

### 我此前的判断错在哪

我把 `rank_artifact_digests_by_role`（catalog 里那个字段）当成了「必须来自真实文件」，
并因此推断需要切分制品。**但我没有一路追到 `NativeSourcePartitionStrategy`**——
那里显示这些身份是**由 splitter 的几何推导出来的**，不是从文件读的。

Spec 224 里「不能编造 digest」的说法，在它的语境下指的是**不要跳过切分直接填假值**；
而当前实现是**真的按几何切分**，只是切分发生在 plan 构建期，不在离线制品阶段。

### 一处必须限定的更正

上面引用的 `NativeSourcePartitionStrategy.cpp` 走的是 **conv 布局**
（`convInputAxis`、`conv-output-channel`），那是 YOLO 一类模型的路径，**Qwen 不走它**。

Qwen 的对应实现在 `native-qwen-tensor-split.cpp:2532-2545`：

```cpp
rankedAxes.push_back({{"role", list[rank].roleId}, {"axes", NativeJson::array({
  {{"axis", "ffn-channel"}, {"begin", range.ffnBegin}, {"end", range.ffnEnd},
   {"extent", shape.ffn}},
  {{"axis", "kv-group"}, {"begin", range.kvBegin}, {"end", range.kvEnd},
   {"extent", shape.kvHeads}}}})});
```

`range` 来自 `planQwenTensorSlices`，**同样是运行时几何，不读文件**。
并且这一处用的是 `stageDegree`（已是变量），不是字面量 2。

### 关于 `rank_artifact_digests_by_role`

它仍然来自 catalog（`artifactByUnit`），但核实其消费方式后可以确定：

- `ProviderArtifactCache.cpp:65` 只检查它**非空**，并把它放进放置身份；
- `NativeCanonicalOnnxAssembler.cpp:1300` 比对的是 `manifest.json` 里的同名值；
- 而 `QwenGenerationSession.cpp:246` 的 `root.put("artifactDigest", spec.artifactDigest)`
  说明 manifest 里那个值**就是从 spec 复制的**。

**所以它是一个身份标签，在整条链上自洽传递，不校验制品文件内容。**
这也解释了为何 2 rank 的 catalog 只需两个互不相同的值。

### 修正后的结论

Qwen 侧的 shard 几何与身份都是运行时派生的，**没有离线制品依赖**。R2 的真实阻塞是
三处把 `2` 固定下来的断言，加上 catalog 需要提供 `degree` 个互不相同的 digest 值。
**前者的推广是常量替换，后者只需按 degree 生成互异值。**

**本轮只做代码追踪，未改代码、未运行验证。**任何改动仍须实测。

## R2 范围更正：Hardcoded 2 不止两处（审计指出后核实）

上一轮称 R2 的代码侧「只是两处常量」。**核实后确认这个说法不准确**，审计列出的位置成立：

| 位置 | 内容 | 性质 |
| --- | --- | --- |
| `native-source-transform.cpp:439-446` | `validateRank` 的 rank 界检查 | **已改为 `stage->degree()`**（本轮） |
| `NativePlanning.cpp:776` | `degree != 2` 的 shard 身份检查 | **已改为 `degree < 2`**（本轮） |
| `native-source-transform.cpp:496` | `nativeConvInputChannelRanges(transform.extent, 2)` 后 `ranges[rank]` | **仍为 2**，degree>2 时索引越界式拒绝 |
| `native-source-transform.cpp:579` | attention-heads 要求 `reducers.size() == 2` | 仍为 2 |
| `NativeExecutionPlanJson.cpp:4651-4652` | `tensorParallelDegree != 2 \|\| rank >= 2` | **仍为 2**，直接拒绝 |
| `NativePlanning.cpp:1139` | `nativeDistinctProviderPairs` 的 `degree()!=2` | 仍为 2 |
| `NativePlanning.cpp:817-820` | `ffn-pair` 要求两路 | **设计内两路，保留** |

Python 侧 `load_explicit_profile` 仍要求两 provider、两 turn。

### 因此 R2 的真实范围

**不是「两处常量」，而是至少 5 处需要参数化，其中 `native-source-transform.cpp:496`
与 `NativeExecutionPlanJson.cpp:4651` 在 degree>2 时会 fail-closed。**

我上一轮的结论（「R2 只需常量替换」）**低估了工作量**。审计的第 2 项判断正确。

### 本轮实际做过的验证

为排除我的改动引入回归，做了对比测试：

| 构建 | `tp-tests` 结果 |
| --- | --- |
| 含本轮的 `validateRank` + `NativePlanning.cpp:776` 改动 | **11 failures** |
| `git stash` 后重建基线 | **11 failures（相同）** |

**结论：这 11 个失败是预先存在的，与我的改动无关。**我的改动未引入回归，但也**未使 4 rank
通过**——它只是放宽了两处不影响现有路径的断言。

既有失败的典型是 `TwoWorkersRunAllLayersAndSampleAToken` 的
`worstExcess 2.54e-05 > 0` 与 `ProviderAcceptsATensorParallelPreparedSpec` 的
`DI_PROVIDER_ASSEMBLY_STEP_CONTRACT_MISMATCH`，**属于本轮之前的状态**，未修复。

### 对 R2 的结论

**R2 仍不可完成**，且真实成本高于我此前的估计：至少 5 处 C++ 参数化（其中两处是
fail-closed 的显式拒绝）加 Python 侧的 profile 解析限制。**本轮的两处改动不足以跑 4 rank，
也未尝试 4 rank 部署。**

## 一次操作事故与恢复（本轮，必须记录）

本轮为了确认 11 个 `tp-tests` 失败是否由我的改动引起，用了
`git stash push <两个文件>` 暂存改动、重建基线、再 `git stash pop` 恢复。

**`git stash pop` 弹出的是别人先前留下的 stash，不是我的那条**：

```
stash@{0}: On Experimental: Experimental original tracked state before merging Specs 251 and 252
```

结果是 **64 个文件进入冲突状态**（UU/AA/DU），包括 `AGENTS.md`、`ProviderRoleWorker.cpp`、
`NativeOnnxRecipeAssembler.cpp` 等与本 Spec 无关的文件。

### 恢复过程

| 步骤 | 处理 |
| --- | --- |
| 60 个 `UU`/`AA`/`UD` | `git checkout HEAD -- <file>` 逐个恢复 |
| 4 个 `DU`（HEAD 中本就删除） | `git rm --cached` 恢复删除语义并移除工作区文件 |
| 1 个 `UA` + 3 个未跟踪文件 | 均为 stash 带入、HEAD 中不存在，移除 |
| `NativeRequestEnvelope.cpp` 的 5 行改动 | 经 `git stash show --name-only stash@{0}` 确认来自该 stash，已 `checkout HEAD` 还原 |

**stash 本身未被丢弃**（`git stash list` 仍有 7 条），别的工作未损失。

### 恢复后核对

| 项 | 结果 |
| --- | --- |
| 冲突文件数 | **0** |
| `AGENTS.md` 冲突标记 | **0** |
| 工作区剩余改动 | 3 项，均为本会话之前就存在的（`docs/NDNSFDI/` 两处与 `plan.md`），**未触碰** |
| 我的两处代码改动 | 已在 `bcd352f47` 提交中，完好 |
| `tp-tests` 重建 | 成功 |
| `FourRankEqualSplitProjectsACompletePlan` | **No errors detected** |

### 教训

`git stash pop` 不带参数时弹出**最新一条**，而最新一条未必是自己刚 push 的。
在多 stash 的仓库里必须显式指定 `stash@{n}`，或者更稳妥地用
`git diff <file> > patch` + `git checkout HEAD -- <file>` 这种不改动 stash 栈的方式。

**本轮的时间基本花在这起事故的恢复上，没有推进 R2。**

## 审计第 2 项的重新核对：多数 literal-2 不在 Qwen 路径上（本轮）

上一条记录接受了审计列出的 literal-2 清单。**逐处核对后，多数不在 Qwen 的代码路径上。**

| 位置 | 是否影响 Qwen | 依据 |
| --- | --- | --- |
| `NativeExecutionPlanJson.cpp:4651` | **不影响** | 条件是 `role.adapterId == "qwen" \|\| ...`，即 **Qwen 被显式排除**在此 `ffn-pair` 分支之外；而 grep 显示 Qwen 适配器**不产生 `ffn-pair`** |
| `NativeExecutionPlanJson.cpp:4723` | **不限制** | Qwen 分支只做 recipe digest 校验，条件是 `degree >= 2`，**不是 `== 2`** |
| `native-source-transform.cpp` 全文 | **不影响** | 该文件处理 `TENSOR_LAYOUT_ENTRY` 与卷积轴；而 Qwen 适配器里 `sourceTransformV1` 出现 **0 次** |
| `native-source-transform.cpp:579` attention-heads | **不影响** | 同上，Qwen 不走该路径 |
| `NativePlanning.cpp:1139` | 待核 | `nativeDistinctProviderPairs` 的 `degree()!=2` |
| **`native-qwen-tensor-split.cpp:3825`** | **不限制** | `axes.size() != 2` 校验的是**两个轴**（`ffn-channel` + `kv-group`），与 rank 数无关 |

### 关键结论

**Qwen 的 C++ 路径里没有 rank 数等于 2 的限制。**唯一一处 `!= 2` 是轴的个数，不是分片数。

这意味着我前两轮改的三处（`validateRank`、`NativePlanning.cpp:776`、extent 切分）
**对 Qwen 的 4 rank 也没有实质影响** —— 它们服务的是卷积类模型，而 Qwen 不走那条路。

### 那 Qwen 的 4 rank 卡在哪

已确认的**真正**阻塞点回到生成器侧：

| 位置 | 内容 |
| --- | --- |
| `prepare-native-deployment.py:1299` | wired 分支 `provider_count == 2 and tensor_degrees == [2]` |
| 同文件 `load_explicit_profile` | 要求两 provider、两 turn |
| catalog | `rank_artifact_digests_by_role` 只有 2 个值，而 `NativeQwenPlanner.cpp:70-79` 要求数量等于 degree |

**这三处都是 Python 与 catalog，不是 C++ 的 Qwen 路径。**

### 修正

我此前把「三处 C++ 常量」当作 R2 的主线，**这是错误的路线**：改它们不影响 Qwen。
真正要做的是 catalog 给出 4 个 digest 值，并让生成器接受 4 个 provider。

**本轮未做这两件事，也未尝试 4 rank 部署。**

## 4 rank 的两个真正阻塞点：核实结果（本轮）

上一轮定位到阻塞在 catalog 与生成器。本轮核实这两处的实际约束。

### catalog 的 `rank_artifact_digests_by_role`

校验规则（`NativeQwenPlanner.cpp:70-82`）：需要**恰好 degree 个、互不相同、格式合法**的值；
`isDigest` 只检查 71 字符、`sha256:` 前缀与 hex（`:14-19`），**不检查内容对应哪个文件**。

而它的消费方式（`NativeCanonicalRolePreparer.cpp:780`）：

```cpp
role.artifactDigest = digests.at(rank);
```

即**从 catalog 复制到角色身份**。全仓库 grep 未发现任何从制品内容推导 `artifactDigest` 的代码；
组装侧的三处比对（`NativeCanonicalOnnxAssembler.cpp:1300`、`:1449`、`:2449`）都是
**manifest 与 candidate 身份的自洽校验**，而 manifest 由同一身份写出。

**结论：这 4 个值是身份标签，机制上可以按 degree 生成 4 个互异值，不需要新的制品产物。**

### 但这涉及一个我不应单方面决定的问题

现有 catalog 里 `rank0` 的 digest **与 stage 级 `artifact_digests_by_role` 完全相同**
（都是 `sha256:f226d58f...`），说明这两个值是**某次真实组装产出的身份**，不是任意字符串。

如果我按 degree 生成 4 个新值写进 catalog，那么：

- 机制上会通过（校验只要求互异与格式）；
- 但**这 4 个身份不再对应任何一次真实组装**，也就是 AGENTS.md 所说的
  「不能编造 digest」那类情况。

### 生成器侧

`prepare-native-deployment.py:1299` 的 `provider_count == 2 and tensor_degrees == [2]`
是明确的硬编码，改为接受 `provider_count == len(providers)` 即可；
`load_explicit_profile` 要求两 provider、两 turn 的限制也会挡住 4 rank。

**这两处是纯工程改动，风险低。**

### 结论

R2 现在分成两半：

| 部分 | 性质 | 我的判断 |
| --- | --- | --- |
| 生成器接受 4 provider | 纯工程 | 可以做 |
| catalog 4 个 digest | **身份语义** | 需要用户确认是否接受「新生成的 4 个身份」 |

**本轮未改任何代码，也未生成 digest。**上一轮改的三处 C++ 保持原样。

## 探针实测：4 rank 的入口有两个硬限制（本轮）

用 `/tmp` 下的探针 profile（4 provider、4 节点 topology）实际跑生成器，两次都停在入口：

| 尝试 | 结果 |
| --- | --- |
| `--profile-file /tmp/tp4-probe.json` | `DEPLOYMENT_PROFILE_FILE_REQUIRES_SLURM_PLACEMENT` |
| `--profile qwen06b-tp4-cpu-probe`（已放进 profiles 目录） | `invalid choice: 'qwen06b-tp4-cpu-probe'` |

第二条是关键：`prepare-native-deployment.py:1752`

```python
profiles.add_argument("--profile", choices=(TP_PROFILE, *PIPELINE_PROFILES, *WIRED_VARIANTS))
```

**`--profile` 是一个冻结的 choices 列表。**新增布局必须同时注册常量（`:38-45`）与该常量指向的
profile 文件，否则参数解析阶段就被拒绝，根本走不到第 26 轮参数化的那个分支。

### 修正我此前的说法

我在第 26 轮改的 `elif layout is None` 分支（`provider_nodes` 从 profile 读、按
`len(provider_nodes)` 生成 roles）**是对的，但它不是入口**。4 rank 的路径是：

1. `--profile` 的 choices 列表要接受新名字；
2. profile 里要有 `providerNodes` 与 `topology`；
3. catalog 的 `rank_artifact_digests_by_role` 要有 4 个值（**本轮未触碰**）。

### 探针已清理

两个探针文件均已删除，`git status` 无残留。**本轮没有新增任何 profile 或 catalog 值**，
因为第 3 条涉及身份语义，仍在等你裁决。

## digest 无法推导，R2 到此为止（本轮）

上一轮提出按 degree 生成 4 个 digest 的选项。本轮先尝试**推导**而非编造。

### 推导尝试

目标值 `sha256:f226d58ffcac48ed...`（rank0，与 stage 级相同）。测试的候选输入：

| 候选 | 结果 |
| --- | --- |
| 空串、stage 角色名、`stage\|rank` 组合、`Tensor/Rank/0`、axes JSON | **均不匹配** |

在 catalog 内全文搜索该值，只命中两处：`artifact_digests_by_role` 与
`rank_artifact_digests_by_role[0]` —— **都是制品身份字段本身**，没有第三个可作来源的字段。

Spec 224 的证据里也**没有记录这两个值的生成方式**（grep `f226d58f` 与 `4888a163` 均无命中）。

**结论：这两个值来自某次真实组装，当前仓库无法重建它们，也无法按规则推导出第 3、4 个。**

### 因此 R2 的最终状态

| 步骤 | 状态 | 原因 |
| --- | --- | --- |
| `--profile` choices 注册 4 rank 名字 | ❌ 未做 | 需同时改常量、`PREPARATION_RESOURCES`（触发哈希校验）并重装；为 R2 新增产品能力 |
| profile 带 4 个 `providerNodes` | ❌ 未做 | 同上 |
| catalog 4 个 digest | ❌ **不做** | 无法推导，只能编造 —— **拒绝** |

**R2 无法在不编造制品身份的前提下完成。**这不是工程难度问题，而是缺少真实切分制品的
生产线（Spec 224 记录过同一缺口），而凭空生成身份会让部署伪装成有真实制品。

### 我拒绝的具体理由

按 degree 生成 4 个合法格式的 `sha256:` 值，能让 `NativeQwenPlanner` 的互异性与格式校验通过，
部署也大概率能跑起来。但那样跑出来的 4 rank 结果**对应的是一份不存在的制品身份**，
其性能数据不能作为 `plan.md` R2 行的证据。**这比不做更糟：它会产出一个看起来合格、
实际无意义的数字。**

### 本轮改动

无。**没有改代码、没有新增 profile、没有生成 digest。**

## 编造 digest 会在校验处失败（本轮，闭环核实）

上一轮拒绝编造 4 个 digest，理由是「身份不对应真实制品」。本轮核实了它**是否会失败**，
而不只是「是否诚实」。

### 完整的身份闭环

```
catalog.rank_artifact_digests_by_role
  → NativeRequestCatalog.cpp:1445  artifactByUnit[role] = ranked->second.at(rank)
  → native-qwen-tensor-split.cpp:2114  candidate.artifactsByRole[role]
  → NativePlanning.cpp:1272  artifactsByRole.at(role)
  → NativePlanSealer.cpp:513-514  core.artifacts / core.artifactDigestByRole
  → NativeRequestPreparation.cpp:116  validateArtifactBinding
  → :197  artifact->second != role.artifactDigest  → 抛异常
```

关键在最后一步（`NativeRequestPreparation.cpp:196-198`）：

```cpp
const auto artifact = artifacts.artifactDigestByRole.find(role.selectedRole);
if (... || artifact == artifacts.artifactDigestByRole.end() ||
    artifact->second != role.artifactDigest || ...)
  throw std::invalid_argument("native published root differs from the selected role contract");
```

**catalog 里的 digest 必须与发布制品清单里的身份完全相等。**

### 这意味着

| 假设 | 实际情况 |
| --- | --- |
| 「编造 4 个值能让部署跑起来」 | **不会。** 若这 4 个值与真实发布身份不符，`validateArtifactBinding` 会拒绝 |
| 「至少能通过 planner 校验」 | planner（`NativeQwenPlanner.cpp:70-82`）只看互异与格式，能过；但后面 seal/preparation 会失败 |

**所以编造不是「产出无意义的数字」，而是「部署直接起不来」。**我上一轮的措辞（「能跑起来但数据无意义」）
**不够准确** —— 实际是在 preparation 阶段就失败。

### 修正后的 R2 结论

R2 要完成，前提是**真实存在 4 个 rank 的制品**，其身份被写进 catalog。当前仓库没有生产这些
制品的路径（Spec 224 记录同一缺口），也没有记录现有 2 个值是如何产生的。

**这不是靠改代码或改配置能绕过的**：闭环要求 catalog 值与真实发布制品身份一致，
而两者都缺一致的真实制品。

**本轮无代码改动。**

## 追溯现有 digest 的制品（本轮）

上一轮确认没有 4 个 digest 的先例。本轮继续追现有 2 个值的来源，找是否还能重建。

### 找到制品路径，但制品已删除

`results/ndnsf-integration/naming/cpu/structural-audit.json` 里记录了 rank1 的完整信息：

```
artifactDigest    sha256:4888a163cab102bab8b620a942b9593ba9549fb93680a0068b649d7233ef7ca7
entrySetSha256    49424db435e562891abd82a41953304aab7321e2ef63cc14f1e220ac1e70cdef
manifestPath      /var/tmp/ndnsf-di-spec220-file-pair-cache-0/provider-1/assembled/...
```

该目录**仍存在**（139 MB），但内容是：

```
/var/tmp/ndnsf-di-spec220-file-pair-cache-0/provider-0/ort-profile-*.json
/var/tmp/ndnsf-di-spec220-file-pair-cache-0/provider-1/ort-profile-*.json
```

**只有 ORT profile 缓存，`assembled/` 子目录已被删除。**真实制品不在了。

### 仓库内没有任何 4 个 digest 的先例

检查了所有含 `rank_artifact_digests_by_role` 的记录：

| 文件 | digest 数 |
| --- | --- |
| `results/ndnsf-integration/naming/cpu/deployment.json` | 2 |
| `specs/224-tensor-parallel/evidence/cpu-acceptance/deployment.json` | 2 |
| `specs/259/.../qwen06b-catalog.json` | 2 |

**从没有一份记录出现 3 个或 4 个。**

### 结论

| 路径 | 可行性 |
| --- | --- |
| 从真实制品重建 | ❌ `assembled/` 已删除 |
| 从 `entrySetSha256` 推导 | ❌ 该字段只存在于证据 JSON，代码里无对应实现 |
| 换用其他模型的 4 rank 记录 | ❌ 仓库内不存在 |
| 编造 | ❌ 会在 `NativeRequestPreparation.cpp:197` 失败 |

**R2 的四条路径全部排除。**这是本轮新增的第三条证据（前两条：无制品生产线、身份闭环校验）。

**本轮无代码改动。**

## 纠正：Hybrid 与「混合 degree」的机制已经存在（本轮）

此前多处记录称「splitter 的 degree 是每次 plan 的单一标量，无法按 stage 混合」，
并据此把 R3 与 T001 的 Hybrid 判为「无对应机制」。**这个判断是错的。**

### 证据

`NativeQwenPlanner.hpp:34-46` 的构造函数接受**逐 stage 的 degree 向量**：

```cpp
NativeQwenLayerSplit(
  std::vector<LayerRange> layerRanges,
  std::map<std::string, std::string> artifactDigestsByRole,
  std::map<std::string, std::uint64_t> weightBytesByRole,
  std::vector<std::string> roles = {"...Stage/0", "...Stage/1", "...Stage/2"},
  std::vector<std::uint64_t> tensorDegrees = {1, 1, 1},
  ...
```

而 `NativeQwenPlanner.cpp:131-137` 按 stage 取用：

```cpp
const auto degree = m_tensorDegrees[stage];
...
for (std::uint64_t rank = 0; rank < degree; ++rank) {
  const auto unit = hybridRankRole(role, rank);
  artifacts.emplace(unit, degree == 1 ? m_artifactDigestsByRole.at(role)
                                      : m_rankArtifactDigestsByRole.at(role).at(rank));
```

**每个 stage 有独立的 `layerRanges` 与 `tensorDegrees`**，这正好是 R3 需要的
「前 14 层 TP + 后 14 层单 rank」。

### 还存在专用的 Hybrid 构建路径

| 位置 | 内容 |
| --- | --- |
| `NativeQwenPlanner.cpp:186` | `buildQwenHybridCandidate(graph, shape, windows, stageUnits, ...)` |
| `:388` | `NativeHybridPlan hybrid;` |
| `native-qwen-tensor-split.cpp:2250` | `bindHybridSourcePorts(...)` |
| `NativeQwenPlanner.cpp:23` | `hybridRankRole(stage, rank)` |

**Hybrid 不是缺失能力，而是已实现的候选构建路径。**

### 我此前的错误

我把「splitter 的两参数形式 `planQwenTensorSlices(shape, degree, rank)` 只吃一个 degree」
当成了整个机制的结论。但实际上：

- 单 stage 的切分函数确实只吃一个 degree；
- **而 planner 层是按 stage 组织 degree 向量的**，Hybrid 走的是 planner，不是那个两参数函数。

**结论：R3 与 T001 的 Hybrid 阻塞不是「无机制」，而是「缺少对应的 profile 配置」
（`qwen06b-pp-cpu.json` 里没有 Hybrid 变体）。这比「无机制」轻得多。**

**本轮只做代码核实，未构造 Hybrid 配置，也未运行。**

## R3 / Hybrid 的改动范围（本轮核实到具体行）

上一轮确认 planner 支持逐 stage 的 degree。本轮核实生成器侧要改哪里。

### 好消息：layerRanges 已经符合 R3

`qwen06b-pp-cpu.json` 的 `qwen06b-pp-cpu-distributed` 变体：

```
layerRanges : [[0, 14], [14, 28]]      ← 正好是 R3 要的分段
stageProviders : [0, 1]
providerNodes : ['worker-0', 'worker-1']
```

**R3 需要的「前 14 层 + 后 14 层」分段已存在**，缺的只是让前段用 degree=2。

### 需要改的三处

| 位置 | 现状 | R3 需要 |
| --- | --- | --- |
| `prepare-native-deployment.py:652` | `tensor_degrees=[1] * len(roles)` | 从 layout 读，允许 `[2, 1]` |
| 同文件 `:316-319` | 只接受 `[2]`（单 role）或 `[1,1]`（双 role） | 增加 `[2,1]` 分支 |
| `:652` 的 `artifacts` 与 `del rank_artifact_digests_by_role` | 全部按 stage 身份 | degree>1 的 stage 需要 per-rank digest |

### 第三处是真正的难点

`:648-657` 目前：

```python
artifacts = {role: digest(json.dumps([graph, weight, profile, layer_range]))}
split.update(..., tensor_degrees=[1] * len(roles),
             artifact_digests_by_role=artifacts, ...)
del split["rank_artifact_digests_by_role"]
```

它**删除**了 `rank_artifact_digests_by_role`，因为 pipeline 布局全是 degree 1。

若前段改为 degree=2，则需要为那一段生成**两个互不相同的 rank digest**。而这两个值正是
R2 里确认**无法凭空生成**的那类身份 —— 但注意：这里的 artifacts 是
**由 `digest(json.dumps([graph, weight, profile, layer_range]))` 计算出来的派生值**，
不是手工维护的固定值。

**这是关键区别**：pipeline 路径的 artifact 身份是**可计算的**（有明确输入），
而 TP catalog 里那两个是历史固定值。所以 R3 的 per-rank digest **可以由同一公式派生**，
只需把 rank 纳入输入。

### 因此 R3 是可做的

| 项 | 判断 |
| --- | --- |
| 机制 | ✅ planner 已支持逐 stage degree |
| 分段 | ✅ `[[0,14],[14,28]]` 已存在 |
| per-rank digest | ✅ 可由现有公式加 rank 派生（非编造） |
| 改动量 | 生成器三处，不触及 C++ |

**这是本轮最重要的进展：R3 从「无机制」变为「三处生成器改动」。**

**本轮未改代码，未构造 Hybrid 配置。**

## 双 rank 归因复核及优化候选（2026-12-02）

复核 `05b935c5dcaf4d7ea6247400633a215c` 的 `provider-{0,1}.log` 和
`provider-{0,1}-statistics.jsonl`。两个进程声明同一 `clockDomain`。对第二轮按
`executionRole`、`inferenceEpoch` 和线程配对 ORT 开始/结束，两个 rank 合计分别为
2.161 s 和 3.430 s。时间并集为 **5.038 s**，重叠 **0.553 s**，覆盖 17.640 s ORT
首末区间的 28.6%。历史 2.15 s 取自一个 rank。累计等待除以最大并发数也不能作为关键路径耗时。

把后三轮的 `TENSOR_PARTIAL` 发送和接收按 `plannedDataName` 连接，排除每轮预填充。
每个方向每轮匹配 1,792 条。10,752 条记录中有 15 条在发布调用返回前已到达对端，
所以两个应用边界间的差值包含可能重叠的时间，不能当作单向网络延迟。六组 p50 如下。

| 边界 | 六组 p50 范围 |
| --- | ---: |
| 输出就绪 → 发布调用完成 | 1.648–1.746 ms |
| 发布调用完成 → 接收端报告 Data 就绪 | 1.833–1.965 ms |
| 接收端 Data 就绪 → 获取返回 | 0.097–0.110 ms |
| 获取返回 → Worker 接纳输入 | 0.165–0.190 ms |
| 输出就绪 → Worker 接纳输入 | 4.775–4.990 ms |

第二轮每 rank 的授权锁近 3,728 次，累计等待分别为 1.75 s 和 1.88 s，属于重叠等待。
`ProtectedRuntime::authorizeDataflow` 在锁内扫描不可变的 compact Dataflow 并重算匹配
端点的摘要。优先测试将这段纯校验移到锁外。持锁部分仍核对当前授权、到期、取消和
端点结果，并在同一把锁下失败关闭。先比较同一测试条件下的锁等待及四轮墙钟。
历史样本开启细粒度 timing，不能充当正式无 trace 配对样本。

### Hybrid 准备验证

以 `2cd6e6c4c` 加准备器、profile、安装注册及聚焦测试的工作树为输入。`test_native_deployment_preparation.py`
36 项通过。已安装脚本的 `--plan` 通过。`install_ndnsf_stack.sh --prepare-experiment
qwen06b-hybrid-cpu-distributed --prefix /usr/local --offline` 生成的部署回执为
`CONFIGURATION_AND_NATIVE_INPUTS_CHECKED`，配置 SHA-256 为
`346e12e6e98f4dd0dca7b58fd174ac629be7ca3152caee2457ed7c75ab4f4e57`。
固定分配依次为 `Stage/0/Tensor/Rank/0`、`Stage/0/Tensor/Rank/1`、
`Stage/1/Tensor/Rank/0`，分别位于 `worker`、`worker2`、`worker3`。准备器记录
`actors_launched=false`。实际跨段执行以及同一策略文件下的四布局切换仍待验证。

### R0 优化前样本（关闭细粒度计时）

用 `install_ndnsf_stack.sh --prepare-experiment qwen06b-tp-cpu` 准备基线，已安装运行时库
SHA-256 `eb7b0f65797085a5d2c6162c145386b4c03a729789e079f3a2f4404f41864c27`。
原配置的 24 GiB 存储预检在 actor 启动前拒绝。派生 `deployment-perf.json` 只将
`.storage.max_bytes` 改为 8 GiB，复测候选沿用同值。其余采用原配置。用
`ndnsf-di cluster up --config <deployment-perf.json> --timeout 1800` 启动，关闭 `--timing`
和 `--debug`。运行中检查两个节点的 `tc qdisc` 和 `tc class`，双向均为 `49us` 和 `1Gbit`。

Boot `6c63d5312ab24085b1df37d5d8ce82af`，配置摘要
`0c2964bb5be5c1567be9d0ff3af971f9bf42b3fd13bae98a690ce92d50c4657d`。部署 `COMPLETE`，
requester 进程墙钟 243.926 s，整个运行 248.895 s，8 个进程和两个命名空间均非强制退出。
下表的请求区间来自 `requester-statistics.jsonl`，不含独立的运行启动及模型准备区间。

| 轮 | Requester 请求墙钟 | Requester 进程 CPU | Rank 0 / Rank 1 授权锁累计等待 |
| --- | ---: | ---: | ---: |
| 0 | 137.426 s | 1.006 s | 6.916 / 6.570 s |
| 1 | 12.951 s | 0.409 s | 8.033 / 6.762 s |
| 2 | 13.249 s | 0.427 s | 7.133 / 6.785 s |
| 3 | 13.311 s | 0.410 s | 7.022 / 6.598 s |

相同的角色端点每个 Provider 每轮校验 3,728 次。两端累计锁等待包含重叠，作为诊断指标。
`--require-exact-conversation 32 2` 在 oracle 的配置入口拒绝 `qwen06b-tp-cpu` 的自动分配。
改用安装的 `multiturn-oracle --deployment-state <state.json> --require-multi-token
--model-reference --model-reference-source <reference-source.json>`，得到
`SPEC220_CPP_MODEL_REFERENCE_PASS`。两个 Provider 均参与，逐轮为 24 输入 / 32 输出，
前缀 56、112、168、224，checkpoint 认证 `VERIFIED`，清理 `ZERO_NONFORCED`。
该回执核对独立未切分模型的贪心输出及状态推进。`providerLogitsValueCount=0` 和
`providerStateValuesCompared=false` 说明本样本未比较内部数值张量。
基线根 `/var/lib/spec259-t002/tp-perf-base-20261202` 保留准备和运行配置、oracle、
统计、清理回执及 Repo。验证停止且无挂载后，仅移除该次可重建 `cache/`（3.7 GiB）。

### R0 端点身份核对移出授权锁

同机、同输入字节、同生成选项（每次新建 generation ID）、同存储预算与 `tc` 参数。
安装库 SHA-256 `429ba90af06151efbb71b7cb08eda9f9c405a1ae956b77b375168a6e15904bd7`，
boot `9dc4b86306044262b3c9be2746866b55`，配置
`69cd87be316cbe9837515f4ab94444ea0223f6820ac310591f839f146defdadc`。
候选通过 8 个授权回归（264 个断言）。`TwoProvidersExchangeTwentyEightLayersOfPartials`
通过。并选的完整 TP fixture 由于本次命令缺少 `NDNSF_TEST_CANONICAL_MODEL_DIR` 在启动时
中断，该 case 未计通过。MiniNDN 实跑和独立模型 oracle 都通过，128 个 token、前缀推进及
两个 Provider 的执行证据齐全。8 个进程和两个命名空间均非强制退出。

| 轮 | Requester 请求墙钟 | Requester 进程 CPU | Rank 0 / Rank 1 授权锁累计等待 |
| --- | ---: | ---: | ---: |
| 0 | 132.959 s | 1.033 s | 4.372 / 4.380 s |
| 1 | 13.505 s | 0.432 s | 4.428 / 4.163 s |
| 2 | 13.619 s | 0.446 s | 3.826 / 4.782 s |
| 3 | 13.642 s | 0.411 s | 3.655 / 4.243 s |

requester 进程墙钟 239.502 s，整个运行 244.304 s。暖态累计锁等待 42.333 → 25.097 s
（两 rank、三轮合计，重叠），但暖态三轮中位 13.249 → 13.619 s（+2.79%）。进程墙钟的
1.81% 改善主要来自冷轮。单对样本不给出统计上的退化结论，也不支持暖态提速。
因此将授权锁改动退出下一候选，保留证据。下一候选只验证通用逐步依赖读取和线程宽度。
回执见 `/var/lib/spec259-t002/tp-perf-candidate-20261202/oracle.json`。安全停止后删除本次
可重建 `cache/`（3.7 GiB），保留配置、运行统计、oracle 和 Repo。

### R0 只在当前步骤取 partial

仅含 `NativeProviderHandler` 的逐步骤读取配置，撤掉上面的授权锁改动。
安装库 SHA-256 `99fc5084e142a9cca902955e70099a8fd44e2b585153a99122a40485151d86ec`，
boot `7bd554210301471b844d775481d57ae0`，配置
`77600e30f66368535e03cb82d9ffae29e4087ee2b63dd62cf81cb08524e8cd4d`。
4 项聚焦测试通过，覆盖真实小 ONNX、依赖按需启动、超时和 28 层双端 partial 交换。
同样以双 Provider、CPU、同网络在 MiniNDN 跑完四轮，requester 进程墙钟 255.494 s，
整个运行 260.299 s，8 个进程和两个命名空间均非强制退出。两个 Provider 在测量期间
观测到 21 / 20 个总线程，暖态授权锁累计等待约 0.005 s/rank/轮。

| 轮 | Requester 请求墙钟 | Requester 进程 CPU | Rank 0 / Rank 1 步骤依赖累计等待 |
| --- | ---: | ---: | ---: |
| 0 | 143.279 s | 1.063 s | 93.230 / 5.423 s |
| 1 | 15.023 s | 0.432 s | 5.191 / 5.098 s |
| 2 | 15.346 s | 0.417 s | 5.393 / 5.367 s |
| 3 | 15.878 s | 0.426 s | 5.462 / 5.464 s |

暖态三轮中位 15.346 s，比整轮预取基线多 15.82%。这一结果指向保留相邻步骤计算和
取回的重叠，同时测量较小且有序的预取宽度。按需读取方案不作为性能交付。
安装 oracle 为 `SPEC220_CPP_MODEL_REFERENCE_PASS`，128 个 token、前缀推进、两个
Provider 角色和清理均通过。回执位于 `/var/lib/spec259-t002/tp-perf-step-20261202/oracle.json`。
安全停止后移除本轮可重建 `cache/`（3.7 GiB）。保存锁候选的结果后，移除其旧 Repo
（`tp-perf-candidate-20261202/repo/`，约 958 MiB），没有维护的测试和实验引用这个实例。
重测时从 `qwen06b-tp-cpu` 和锁定的 0.6B 资产清单重新生成、由 Requester 重新发布。

### R0 单步前瞻

只在当前步骤接纳输入后提前发起下一步的签名 partial 读取。候选复用预算和失效清理，
角色仍在消费步骤校验输入与 lineage。安装库 SHA-256
`2223e90865a15ae68e6055f564ab2f9b98022e04307666a88b3ab0be36191a11`，boot
`0e4f34cc774047beb2e6014efb6cd7a4`，配置
`0b23321f673f68f0a9365aaa72861964764d9c358bb42769f95019ec19198fdc`。
同四项聚焦测试和部署的 `SPEC220_CPP_MODEL_REFERENCE_PASS` 均通过。8 个进程及两个
命名空间非强制退出。原始回执见 `/var/lib/spec259-t002/tp-perf-lookahead-20261202/oracle.json`。

| 轮 | Requester 请求墙钟 | Requester 进程 CPU | Rank 0 / Rank 1 步骤依赖累计等待 |
| --- | ---: | ---: | ---: |
| 0 | 149.021 s | 1.062 s | 99.235 / 4.454 s |
| 1 | 13.672 s | 0.427 s | 3.611 / 3.462 s |
| 2 | 14.624 s | 0.419 s | 4.613 / 4.485 s |
| 3 | 14.335 s | 0.414 s | 4.039 / 4.036 s |

requester 进程墙钟 257.550 s，整个运行 262.316 s。提前一步将暖态中位由按需的
15.346 降至 14.335 s，仍比整轮预取 13.249 s 慢 8.19%。撤回调度变更。下一轮在
原生代码不变的条件下单试既有 P-256 签名证书路径。NAC 仍用 RSA，加密和验签语义不变。
保留本轮配置、统计、回执和 Repo，安全停止后移除本轮可重建 `cache/`（3.7 GiB）和已
归档的按需候选旧 Repo（`tp-perf-step-20261202/repo/`，约 959 MiB）。

### R0 分离 P-256 签名与 RSA 解密

使用安装的 `prepare-native-deployment.py --profile qwen06b-tp-cpu --provider-signing ecdsa`，
保留 RSA 解密和独立的 Ed25519 offer payload 密钥。两个 Provider 的 ACK 准入绑定同一
身份下的 `/KEY/ecdsa-signing`。原生库与 RSA 基线逐字节一致（SHA-256 `eb7b0f65797085a5d2c6162c145386b4c03a729789e079f3a2f4404f41864c27`）。
同样关闭细粒度 trace，8 GiB 存储预算，双向实测 `49us` / `1Gbit`，两 rank 身份和
放置相同。Boot `adde03217eab4a03a360d8da4bda8234`，配置
`213f3480da531ac6d4aca0a4f7dd7c358ea3562bc34b67240ee56b865d33e800`。

| 轮 | Requester 请求墙钟 | Requester 进程 CPU | Rank 0 / Rank 1 签名 CPU |
| --- | ---: | ---: | ---: |
| 0 | 151.304 s | 1.103 s | 0.155 / 0.156 s |
| 1 | 12.703 s | 0.433 s | 0.164 / 0.161 s |
| 2 | 13.161 s | 0.433 s | 0.173 / 0.171 s |
| 3 | 12.569 s | 0.433 s | 0.165 / 0.165 s |

128 个 token 通过 `SPEC220_CPP_MODEL_REFERENCE_PASS`，两个 rank 正常执行且非强制退出。
签名 CPU（两 rank、后三轮的中位）1.453 → 0.165 s（−88.6%），验签调用 CPU
0.611 → 0.806 s（+32.0%）。暖态三轮中位 13.249 → 12.703 s（−4.12%）。Requester
进程墙钟 243.926 → 256.053 s（+4.97%），主要差在首轮。该样本不能证明查看范围以外
的部署收益，也未满足 SC-003。结果见 `/var/lib/spec259-t002/tp-perf-ec-20261202/oracle.json`。

### R0 反序复测（先 P-256）

同原生库、同配置变量，重新生成运行身份。从 P-256 开始，随后运行 RSA。P-256 boot
`cf95ddcab3604e12ac93b5121ecadf75`，配置
`2a3f1d4fb586c06f1b36290bb05784182ff2a2bbc4a6ebdbbd3582e2b996f5e0`。双向实测
`49us` / `1Gbit`。四轮 `SPEC220_CPP_MODEL_REFERENCE_PASS`。Requester 进程墙钟 247.011 s，
整个运行 251.916 s，四轮请求墙钟 144.349、12.035、11.766、12.765 s，进程 CPU
1.101、0.423、0.433、0.427 s。回执位于 `/var/lib/spec259-t002/tp-perf-ec-repeat-20261202`。

RSA boot `cbc08b1fb391488c8e9554427bd87026`，配置
`a027324d71ea86492e377e0a78f395b67e4a4c127fdb79b00691b6154af3753f`。同双向 `49us` /
`1Gbit`。四轮 `SPEC220_CPP_MODEL_REFERENCE_PASS`。Requester 进程墙钟 249.813 s，整个
运行 254.801 s。四轮请求墙钟 135.332、14.180、16.143、15.708 s，进程 CPU 1.067、
0.427、0.443、0.450 s。两次均由 Provider-0 执行 rank 0、Provider-1 执行 rank 1。
回执位于 `/var/lib/spec259-t002/tp-perf-rsa-repeat-20261202`。

| 顺序 | RSA / P-256 暖态三轮中位 | 暖态降幅 | RSA / P-256 请求进程墙钟 | 进程降幅 |
| --- | ---: | ---: | ---: | ---: |
| RSA 先 | 13.249 / 12.703 s | 4.12% | 243.926 / 256.053 s | −4.97% |
| P-256 先 | 15.708 / 12.035 s | 23.39% | 249.813 / 247.011 s | 1.12% |

两次都观测到暖态降低，幅度随样本变动。反序样本的两 rank 暖态签名 CPU 中位为 RSA
1.500 s、P-256 0.160 s，验签 CPU 为 0.679 / 0.778 s。含冷轮的进程耗时没有一致下降。
保留安装准备器的显式 P-256 选项，默认仍为 RSA。所有原生调度试验均已撤回。
正式 SC-003 需要预热后的七对、同口径单 Provider/PP 控制及完整性验证，本轮仍是诊断样本。
两轮反序复测各自停止且 oracle 通过后，清理各自可重建 `cache/` 和被新样本替代的旧 Repo。
最后一批删除 `tp-perf-rsa-repeat-20261202/cache/`、`tp-perf-base-20261202/repo/`，
实测释放 4,880,961,536 字节，保留每种算法最新的可用 Repo。7 个实跑样本的全部 128 个
输出 token ID 逐个相同，各保留原始配置、独立参考回执、统计和正常退出记录。

## T002 同配置计时校准与双 rank 关键路径

使用安装版 `prepare-native-deployment.py --profile qwen06b-tp-cpu --provider-signing rsa
--offline` 准备 MiniNDN CPU TP，`ndnsf-di cluster up --config <deployment-timing.json>
--timeout 1800 --timing` 启动，退出后执行 `cluster down --timeout 60`。运行根为
`/var/lib/spec259-t002/t002-tp-timing-resumed-20261202`，boot `24657f1bb25b4fadbb65963db5899ec6`，
配置 SHA-256 `561d06f3357e34112c4dd4721326d3697b2ff5fc99ce0c904a257df9bc40eaef`。
无 trace 对照在同一 Linux boot，位于 `t002-tp-no-trace-same-boot-20261202`，
部署 boot `aba83bee06cb4402950e4c85ce353e25`，配置 SHA-256
`3286a89d86cef371c6fd46ee4ebe3c95a3dafa73500fd3bd54195031560eb722`。
`tp-perf-rsa-repeat-20261202` 是跨 Linux 启动的历史对照，单列以保留波动证据。
同一安装库 SHA-256 `eb7b0f65797085a5d2c6162c145386b4c03a729789e079f3a2f4404f41864c27`。
两侧实测 `1 Gbit/s`、`49 us`。两台逻辑节点均使用六核预算，计时轮 `/proc` 亲和掩码
均为 `0-5`、`OMP_NUM_THREADS=1`，两轮都未启用逐调用 ORT profile。输入文件逐字节相同，
生成选项仅请求身份 `generationId` 不同，证书和内容密钥随运行重建。两 rank 各 33 次
epoch 执行，四轮 128 个输出 token 逐个一致，均通过 `SPEC220_CPP_MODEL_REFERENCE_PASS`，
前缀为 56、112、168、224，checkpoint 认证通过，8 个进程与 MiniNDN 拓扑非强制退出。

| 诊断样本 | 冷请求 | 三次暖请求 | 暖请求中位 | Requester 进程墙钟 | 运行总墙钟 |
| --- | ---: | --- | ---: | ---: | ---: |
| trace 开 | 152.441 s | 17.466 / 18.040 / 17.912 s | 17.912 s | 281.573 s | 287.010 s |
| trace 关，同一 Linux boot | 158.935 s | 17.379 / 17.485 / 17.676 s | 17.485 s | 281.691 s | 286.632 s |
| trace 关，跨 Linux boot | 135.332 s | 14.180 / 16.143 / 15.708 s | 15.708 s | 249.813 s | 254.801 s |

同一 Linux boot 的配对暖态中位差为 +2.44%，进程墙钟差为 −0.04%。跨 Linux boot
得到 +14.0% 和 +12.7%，包含系统重启及独立运行间的波动。每种设置只取一个配对样本，
该差值供诊断口径校准使用。
正式性能计时保持 trace 关闭。沿两侧同一 `clockDomain` 的 `provider-*-statistics.jsonl`
以签名计划中精确的 `plannedDataName` 连接实际发送和 `worker-input` 接纳记录，再按步骤、
层和 epoch 配对两个方向。
每轮 3,696 对发布/接纳边，形成 1,848 个两 rank 归约边界。每轮 partial 原始张量
25,690,112 B、Data wire 33,272,964 B。取两方向最后一个输出就绪至最后一个输入被接纳的
区间，裁剪到相应阶段后取并集，再与 ORT 并集扣除重叠。该区间记录等待两端都具备归约
输入的墙钟，包含生产者封装、传输与消费者接纳。没有匹配到这两个边界的时间单独保留。

| 暖轮 | 提交至首 ORT | 首 ORT 至首 token | 逐 token 解码 | 解码 ORT 并集 | 解码归约等待并集 | 两者重叠 | 解码待归因 | 末 token 至请求完成 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 0.487 s | 2.622 s | 14.331 s | 4.236 s | 9.137 s | 1.092 s | 2.051 s | 0.025 s |
| 2 | 0.476 s | 2.748 s | 14.789 s | 4.526 s | 9.415 s | 1.230 s | 2.078 s | 0.027 s |
| 3 | 0.467 s | 2.596 s | 14.816 s | 4.646 s | 9.182 s | 1.159 s | 2.147 s | 0.032 s |

暖轮两端各只有 attempt 1，解码接收总计 3,503–3,504 次 Interest、0–1 次重传，
预填充总计 1,895–1,917 次 Interest、215–237 次重传。逐 token 间隔中位
0.441–0.459 s。两 rank 暖轮进程 CPU 分别为 11.326–12.011 s、12.846–13.619 s。
每 rank 的 Core Data 签名线程 CPU 为 1.449–1.491 s，接收端验证器为 0.643–0.675 s。
这些 CPU 区间有并发，单列，不加到请求墙钟。

冷轮单列。Requester 启动至首个提交约 76 s，含材料准备与 Repo 发布。提交到 Selection
0.693 s，Selection 至首个 ORT 44.325 s。两 rank 分别报告 2,266 条材料 payload 获取记录，
各自首末间隔为 27.423 s、111.442 s。第二个 rank 的准备与第一个 rank 的预填充重叠，
首 ORT 到首 token 的 93.574 s 因此不视作纯预填充计算。之前由用户取消的 boot
`f55dc658e1fb4084adcec81bbfe089de` 在首轮完成前退出，未纳入配对。恢复后第一次 oracle
调用缺少 source 描述符外层，按 `reference-source-checked.json` 修正调用，未重跑推理。

下一个候选检查 Core 的确切 Data 发布：构造和签名目前持有 Provider 的 IMS 缓存锁。
保留签名、不可变名检查、授权提交及原包重用，验证缩短持锁区间能否减少
输出就绪到接纳的等待。在关闭 trace 的同配置短跑中若暖态墙钟未下降，或接纳前等待
没有缩短，保留结果并撤回该候选。P-256 诊断仍单独记录。

三个本轮运行均已收尾，无挂载、网络命名空间或进程引用后，回收取消运行的可重建 Repo
和两个完成运行的可重建 cache，共 8,757,432,320 B。保留完整运行统计、原始 trace、
oracle 日志和两个完成运行的 Repo。

## T003 独立预热与四轮计时入口

`scripts/build-safe.sh build --targets=multiturn-oracle` 通过（48.540 s）。候选 oracle
用 Waf 安装到本轮暂存 prefix，加载 T002 的全局原生库。Ops wheel 安装到独立环境，
从源码目录之外核验 `ndnsf-di cluster up --help`。共 46 项聚焦 Python 测试通过，覆盖
预热配置隔离、无固定角色提前拒绝、现有收尾和共享四轮 fixture。

第一次安装入口验证的工作根为 `/var/lib/spec259-t002/t003-warmup-entry-20261202`，
boot `0391fe28f1d04ef69eb84b696c63ee71`。两个固定 Provider 的原生预热 Requester
执行成功，244.927 s 后非强制退组。测量 Requester 随后启动，首个失败边界为
`ACK_CLOSED / DI_NATIVE_NO_ADMITTED_PROVIDER`，退出码 1，未得到四轮计时样本。
所有 9 个进程均非强制退出，拓扑已清理。保留同一工作根的首轮统计和故障回执，复用
该根的 Repo/Provider cache，以 `--timing` 重跑核对 REQUEST 与 ACK 事件。

诊断复跑 boot `5329782fda3a4d868ee9ae024eff9711`。预热 30.411 s，测量进程 76.239 s，
分别使用独立 PID、生成身份和 checkpoint。每个 Provider 同一 boot 的五条请求记录中，
首个 epoch 的对话状态命中顺序均为 `false, false, true, true, true`。两侧各四次 `RUNNER_REUSE_HIT`，
测量阶段无模型 payload 获取。安装版 oracle 用 `--require-fixed-role-conversation 24 32
--model-reference` 核对四轮，结果 `SPEC220_CPP_MODEL_REFERENCE_PASS`。缓存初态及 trace
设置均与首次运行不同，首次 ACK 失败的根因尚未确认。

正式工作负载的第一次有线拓扑准备在第 2 个输入报 `DEPLOYMENT_PROMPT_TOKENIZATION_MISMATCH`。
旧有线 profile 的 `priorTurnSuffix` 与普通 TP 不同。改由同一工作负载固定完整渲染规则，
两个签名配置的安装版 `cluster check` 均通过，生成四轮每轮 32 个 token 输入。

关闭 trace 的 RSA 有线试跑 boot `906e2a26a47f4549b59f1b6790d296d2`，两侧 Provider
接入接口实测 `99 us` / `1 Gbit/s`，Requester 接入接口 `2 ms` / `1 Gbit/s`。
预热 335.665 s 后成功退组，计时 Requester 再次在 `ACK_CLOSED`、
`DI_NATIVE_NO_ADMITTED_PROVIDER` 失败。全部进程非强制退出，P-256 试跑尚未启动。
确认已关闭后回收该次可重建 Provider cache 3,876,028,416 B，保留原 Repo 与句柄。
随后用空 Provider cache、既有 Repo 和限定的 REQUEST/ACK 日志定位故障。

上述诊断 boot `dd616bdf0ed543008f3ae8e5720390c8`，配置摘要
`296c5293ebcfe008e6a7094a846a50124c950310a4043d1916e58f4dad85b464`。预热 257.774 s，
测量进程 109.422 s。四轮均 32 输入、32 输出，前缀 64、128、192、256；安装 oracle
`SPEC220_CPP_MODEL_REFERENCE_PASS`、checkpoint `VERIFIED`，所有进程非强制退出。
启用 trace 且沿用已发布 Repo，数据只作诊断。正式样本先用原生 `cluster prepare` 完成
持久化发布与收尾，再启动各自的预热和计时进程。两次失败均发生于首次同一 boot 发布，
两次沿用已发布 Repo 的重跑通过；这些运行同时有采样设置差异，尚未定位首次 ACK 失败根因。

第一批 Waf 构建计划在注册处拒绝 `tp-tests`，普通树的现配置 `WITH_TESTS=False`，
未编译代码。ASAN 树虽启用测试，但指向已不存在的旧 NAC-ABE SDK 前缀。先构建普通树
的 `ndnsf-distributed-inference`、`DI_NativeRequester` 和 `multiturn-oracle`。测试树
需重新配置为现有全局 NAC-ABE 后再验证，不把现存旧二进制算作新候选证据。

为本次复测回收已停止且无引用的历史 `run/cache` 和 `r5/cache`，实测可用空间增加
7,752,286,208 B。保留原始 Repo、统计、历史运行配置和独立校验结果。

## 单 Provider、PP 和 TP 的同机暖态对照

使用已安装原生库 `eb7b0f65797085a5d2c6162c145386b4c03a729789e079f3a2f4404f41864c27`，
统一 RSA、CPU 和 Qwen3-0.6B INT4。三个配置各自的四个输入文件摘要完全一致，生成选项
只在 `generationId` 上不同，拓扑摘要一致。单 Provider 运行完整模型，PP 分 14/14 层，
TP 在全部 28 层使用两个等分 rank。正式计时关闭 trace，Repo 发布和每种布局的预热另计。
每种布局启动一个新的 Requester 执行四轮，逐轮独立验证 32 个输出 token 和提交状态。
命令为 `cluster prepare`（若缺已发布句柄）、`cluster up --warmup-first-turn`、`cluster down`
及 `multiturn-oracle --require-fixed-role-conversation 32 32 --model-reference`。

拓扑为 MiniNDN 星形，1 Gbit/s、无随机丢包。运行时 `tc` 显示 Provider 两端各 99 µs，
Requester 两端各 2 ms。每种布局各一次，Provider 的配置均为 `cpus=1`，PP 和 TP 各用
两个 Provider。结果目录为 `/var/lib/spec259-t002/t003-wired32-{full,pp,rsa}-20261202`。

2026-12-01 的七节点记录见 `d51f4e247:specs/259-minindn-qwen-partition-sweep/evidence/mini-ndn-0p1ms.md`。
四轮暖态 Requester 的旧中位数是单 Provider 30.357 s、PP 44.105 s、TP 528.249 s。
当时 TP 有 2/3 个有效样本，另一次没有接纳所需 rank。旧版关闭逐事件记录后的一次
TP 复测为 247.508 s，仍产生逐次 ORT profile。历史的拓扑、输入与采样设置和本次有差异，
旧数据用于展示历史量级。

TP boot `2fa333822ec6461b8a69a04e6493d925` 四轮成功，原生 oracle 验证 128 个 token
及前缀 64、128、192、256，全部进程非强制退出。Requester 启动至第四轮完成
65.836 s（1.944 token/s），四个请求窗口为 16.459、15.947、16.074、16.451 s。
预热 240.972 s。四轮中两 rank 报告 14,784 次跨 Provider `TENSOR_PARTIAL` 发布，
对应 149,382,864 B 的 Data wire。该统计来自发送端的依赖发布，范围为推理阶段的 partial。

单 Provider boot `1f2a097bfb3c4e409009e165c735e14f` 的四轮端到端墙钟为 21.593 s
（5.928 token/s），四个请求窗口为 5.063、5.049、5.226、5.580 s，预热 176.127 s。
该布局没有跨 Provider 依赖发布。

PP boot `3e9fefa37bf14db3a3f2bc9994b981b2` 的四轮端到端墙钟为 26.921 s
（4.755 token/s），四个请求窗口为 6.686、6.298、6.564、6.658 s，预热 174.622 s。
两段间有 132 次 `PIPELINE` 依赖发布，共 2,590,944 B 的 Data wire。
上述两种跨 Provider 字节统计分别对应 `TENSOR_PARTIAL` 和 `PIPELINE`，另有各 128 次
`decode` 反馈发布。它们不包含链路上全部流量，例如 Interest、模型资产检索和控制消息。

三种布局使用同一源图摘要
`sha256:8eb17a80e52cbf79110c881ecf0fcaa5df36304792666e0a50381333f28a6ad5`，
四轮独立模型校验和前缀检查均通过，128 个输出 token 逐个相同，实际进程全部非强制退出。
本轮 TP 用时是单 Provider 的 3.05 倍、等分 PP 的 2.45 倍，同时约为旧 TP 中位数的
1/8、旧单次无事件 trace TP 复测的 1/3.76。每种布局的原生统计、oracle 与清理回执均保留，
退出后只回收该布局的 `cache/`。本轮使用已有全局安装，新编译的 T003 Worker 未参与。

### 30 秒目标的传输边界

复查同一 Linux boot 的 T002 trace，取暖轮中两个 rank 上同名 `TENSOR_PARTIAL` 的完整
发收配对。下表是单条依赖的中位数，不把两 rank 的并发区间加成 Requester 墙钟。

| 阶段 | 边数 | 输出就绪 → 开始发布 | 发布 | 发布结束 → 远端 future 就绪 | future 就绪 → Worker 接纳 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 预填充 | 112 | 0.177 ms | 13.251 ms | 25.780 ms | 0.470 ms |
| 解码及状态收尾 | 3,584 | 0.118 ms | 1.484 ms | 1.768 ms | 0.309 ms |

预填充在每 rank 记录约 840 次 Core Data 签名。解码 epoch 每 rank 只有 56 次 TP Data
签名，示例为每个 4,096 B 张量带 lineage 和传输元数据后，封装进约 5.8 kB 的单个内联
Data。签名清单可降低预填充分段的证书签名次数。对已单包的解码，仍需单次 ECDSA
签名和验证，额外发清单会增加取包。现有整轮异步读取已使下游在产出前有待处理的
Interest，曾实测逐步读取和仅提前一步均更慢。预取试验保留这一重叠：优先提前取得
有签名的根清单，由通过验证的根索引驱动分段有界批读。根绑定、哈希和 deadline 均
通过后再接纳 partial。若预填充和解码耗时仍无法合计达标，继续分解高频的签发后到远端
future 就绪及下一步恢复，同时维持现有校验。

Worker 入边索引和新增 Requester 计时字段的组合候选，在同一基线部署、同一已发布
Repo 下完成诊断运行（boot `dc3c8c3d85454ddda36f0b3132b58de3`）。原生候选库为
`a3a04f5a9c08e8b92b4d0f3a8f39a14b990ad484b74f4e713ee50b2aa9e34c55`，通过
私有挂载命名空间提供给实际安装路径，未改全局安装。预热 278.345 s，四个请求窗口
分别为 24.194、17.170、17.846、18.826 s，主指标 78.935 s，进程退出 79.018 s。
四轮 oracle 通过，进程与 MiniNDN 非强制退出。单次诊断未观察到加速。原始回执见
`/var/lib/spec259-t002/t003-wired32-rsa-20261202/index-smoke-*`，收尾后已回收重建 cache。

同一全局库和固定输入的 P-256 诊断（boot `bf42d28f2add41348c2794c776957052`，配置
`3c9cfe5082ad762a780116bf4991b18596441b36263a9ffe873884ddc7d0ae65`）完成四轮并通过
`SPEC220_CPP_MODEL_REFERENCE_PASS`；四个请求窗口为 28.010、27.128、27.748、28.838 s，
主指标 112.603 s，预热 259.881 s。两 rank 的每轮签名 CPU 中位数从 RSA
1.587/1.605 s 降到 0.203/0.206 s，验证 CPU 从 0.680/0.688 s 增至 0.959/0.961 s。
四轮解码及状态收尾的接收 `retryCount`，原 RSA 为 0，索引候选为 463，P-256 为 3,047。
该计数也包含 `ServiceProvider` 以默认 500 ms 间隔进行的 `publication-refresh`。周期续订
可能只是慢 epoch 的结果。下轮沿 Interest 到达 Producer、根发布、消费端收包三个边界
区分续订、真实超时和排队。三组分别独立重启，单样本差异不能归因于签名算法或索引本身。
P-256 回执见
`/var/lib/spec259-t002/t003-wired32-ecdsa-20261202/ecdsa-screen-*`，非强制收尾后移除该轮
可重建 cache，实际释放 3,875,987,456 B。

Core exact-read 使用既有请求观察器额外记录 `core.exact-data.readiness-renewals`，仅在
续订实际赢得当前 attempt 重试调度时计入，保持既有 `retryCount`、拥塞记账、重试预算
和取消逻辑。`origin/KVCache@8027f6c6b` 使用相同续订触发原因，未单列计数。普通 Core
构建通过。为补编目标在同一 `build/` 增加 `--with-tests`，`exact-data-wire` 构建通过。
三个现有 exact-read 用例通过，其中续订退避用例新增计数断言，另外两项覆盖 Nack 和
取消后晚包。两个清单用例通过，覆盖原始 Data 与摘要 Interest 及先接纳根后读取成员。
本次用例覆盖 Core，生成端点的规划与真实 MiniNDN 自适应路径仍待实现和验证。

### 生成清单的计划验证

`scripts/build-safe.sh build --targets=ndnsf-distributed-inference,di-epoch-projection,DI_NativeRequester,multiturn-oracle`
用时 7m28s。补齐 Provider、Authority 和原生组装程序后暂存候选。`origin/KVCache@8027f6c6b`
未发现生成用分段清单入口，沿当前 Core 清单接口实现本版的紧凑流式端点绑定。

`Spec182V3Placement/ProjectionBuilderDerivesApplicationInputAndDependencyReadiness` 通过，
覆盖旧无状态传输、固定角色发布及已有的长生成预算。三 Provider 的
`SharedTpPlanningUsesSignedAckAndReopensFixedSelections` 首次在 `/tmp/ndnsf-large-data` 的
现有 root 所有目录上报 `Permission denied`，确认发生在旧夹具的固定角色发布、尚未进入
新增模式断言。用普通用户专有目录设置 `NDNSF_REQUEST_LARGE_DATA_DIR` 后通过。新增
断言使用 2,048 宽 FP32 partial，预填充两个 token 规划三段，单 token 解码规划两段，
两类 Selection 重开后得到不同的表示名。两个支持新能力的 Provider 间启用清单，共四条
依赖。连接旧能力 Provider 的八条依赖保持既有传输。较大解码的证据范围是规划与重开。

### 双 Provider 生成清单实跑

采用 R0 同一有线拓扑、RSA、CPU 与四轮 32 输入 / 32 输出，将 Waf 暂存的 Core、DI 库
及其原生程序只读绑定到私有挂载命名空间的安装路径。核对实际 Requester 的映射 inode
与暂存文件一致，安装清单和程序配套，全局安装仍为原版本。实跑 boot
`205af1b0136c408fa271bb151d8c8f91` 完成，`SPEC220_CPP_MODEL_REFERENCE_PASS` 验证
128 个 token 和四轮 64、128、192、256 前缀。两个 Provider 每轮各记录 56 份清单的
证书签名和验签，并验证 1,064 个分段的整包哈希。四个暖态请求窗口分别为 30.528、
29.082、29.062、30.816 s，Requester 至第四轮完成为 120.455 s。
预热 233.175 s 单列，非强制收尾。

该诊断样本 Provider 0 四轮记录 2,583 次续订，Provider 1 记录 2,620 次。续订与实际
传输损失沿 Core 独立计数。保留形状规划及端到端正确性证据，当前样本未达到 30 秒。
旧 65.836 s 样本用不同安装库。随后复用同一组程序和库摘要，只给两个 Provider 加
`enable-segment-manifest: false`，重新启动 MiniNDN、Provider 与预热进程。实际
`tc` 仍显示两 Provider 接入双向 99 µs，Requester 接入双向 2 ms。关闭组 boot
`3fb0baa01f584d92937aa48d82a4f9b8` 的四轮墙钟为 121.877 s，独立 oracle 通过，
清单计数如预期为零。开启离关闭约 1.17%，实际记录是一对样本。两次共用同一 Repo，
后一组复用了本地已组装制品，因此预热时间从 233.175 s 降到 41.627 s，分别列记。
四轮续订开启 5,203 次、关闭 5,496 次，拥塞丢失信号分别为 10 次和 0 次。
每轮实测到约 650 次 Producer readiness 续订／rank。后续诊断先对两侧关键边分解
输出就绪、发包到接纳、下一步恢复这三个区间。保留预取的重叠，单独验证有界预取窗口
能否减少提前太多的 Interest 和调度开销。问询和认证顺序不变。
原始回执位于 `/var/lib/spec259-t002/t003-wired32-rsa-20261202/manifest-{smoke,off}-*`。

同一关闭组配置另跑 `--timing`，boot `280c9696d35e489ab89c20d12832a808`，四轮
121.096 s、独立 oracle 通过、非强制收尾。三次安装产物摘要逐项相同。每个测量轮匹配
两个 rank 合计 3,584 条解码/状态收尾依赖。四轮的逐边中位区间为：输出就绪到调用发布
0.106–0.122 ms，发布调用 1.434–1.533 ms，发布返回到远端 future 就绪
5.787–7.559 ms，future 就绪到 Worker 接纳 0.329–0.360 ms。第三段的 P95 为
19.689–22.406 ms；旧负载的诊断样本中位约 1.768 ms。该段同时涵盖发送端 Face
排队、转发、接收校验与 future 完成，下一次从真实发包和首次收包界定各段。该 trace
与两次开关对照使用同一个本地组装缓存，仅保留该份可重用缓存供下一步测试。

关闭清单配置的线速诊断 boot `9fc6666f83e047198613821bfca12a74` 以相同暂存库运行
`cluster up --timing --debug --warmup-first-turn`。限制 `NDNSF_DI_DIAGNOSTIC_LOG_FILTER`
为 `*=NONE:ndn_service_framework.ServiceProvider=TRACE:ndnsf.di.RuntimeEvidence=WARN`。
在首个计时请求的 31.16 s 内，于两个 Provider 的真实 MiniNDN 接口运行
`tcpdump -p -s 1016 --time-stamp-precision=nano ip and ((udp and port 6363) or (ip[6:2] & 0x1fff != 0))`，
从 NDN Data 的确切名字匹配双方抓包、Core 提交及接收和 Worker 接纳，按 IP 标识关联
同一接口的首/末分片。用运行前后的 realtime/monotonic 对采样校正时间，差值漂移 400 ns。
两侧 tcpdump 均报告零捕获丢弃。首个暖轮的 3,584 条解码依赖中成功匹配 3,558 条，
19 条重复或多包候选与 6 条 Core 关联不全的样本排除，另 1 条未同时命中两侧。

| 单边解码依赖区间 | 中位 ms | P95 ms |
| --- | ---: | ---: |
| 输出就绪到 Face 提交返回 | 1.447 | 2.123 |
| Face 提交返回到发送端首片 | 1.198 | 11.193 |
| 发送端首片到末片 | 0.058 | 0.995 |
| 发送端末片到接收端首片 | 0.815 | 14.743 |
| 接收端首片到末片 | 0.065 | 1.146 |
| 接收端末片到 Core Data 回调 | 0.218 | 0.816 |
| Core Data 回调到 future 就绪 | 0.878 | 1.295 |
| future 就绪到 Worker 接纳 | 0.328 | 2.900 |

同安装候选、RSA 和四轮负载的 MTU 试跑（boot `914057c0ea4b4f7a8710060b3cc2de3d`）
只把两条 Provider 接入链路的两端改为 9000，保留原 qdisc（99 µs）并关闭跟踪。
到第二轮完成时，两个 Provider 的 IPv4 分片与重组计数均未增加。Requester 接入链路
仍为 1500，路由节点仍有 536 个原包经分片发送。四轮由原 MTU 的 121.877 s 降到
118.639 s（单对 2.7%）；独立 token / 状态校验通过，11 项进程回执均为正常退出。
这次试跑保留原拓扑默认值。回执在同目录 `manifest-mtu-{links,down}.json` 和
`manifest-mtu-oracle.log`。分片消失后 Provider 路径的总体耗时仍接近原运行，下一步
用同一候选比较在途依赖数量与解码长尾。

八步预取候选只更换 DI 库，SHA-256
`3009a1b7d39e61a11cf103fc8b3b282488d00f737518b91b1f0e5500a188874e`。
在密封步骤中按消费顺序提前发起至多八个具有可取消 partial 读取的步骤，并保留各步
接纳、lineage 和终态清理。Waf 构建后，`di-epoch-projection` 的两项规划回归和
`tp-tests` 的六项执行/缺片/取消/真实 Named Data 回归通过。实跑 boot
`7a256e872b3344c597020c585221dc55`，与整轮预取对照 `3fb0baa01f584d92937aa48d82a4f9b8`
共用配置、RSA、1500 MTU、四轮输入、同一暂存的其他组件及独立预热，均关闭跟踪和清单。

| 预取方式 | Requester 四轮墙钟 | 每轮 token 间隔 P50 的中位 | 四轮周期续订 | 独立参考 / 清理 |
| --- | ---: | ---: | ---: | --- |
| 整轮 | 121.877 s | 790.51 ms | 5,496 | 通过 / 11 项正常退出 |
| 八步 | 101.247 s | 642.94 ms | 40 | 通过 / 11 项正常退出 |

单对墙钟缩短 16.9%。128 个输出 token 与独立模型一致，四轮 checkpoint 认证通过；
本轮未比较 KV 张量数值。各回执为同目录 `bounded-prefetch-{up,down}.json`、
`bounded-prefetch-artifacts.sha256` 和 `bounded-prefetch-oracle.log`。两 rank 的进程仍各有
约 75 个线程，实测亲和掩码为主机全部 6 个 CPU。本组用于选候选，尚需正式的同资源配对。

同一 DI 库另通过非 Qwen C++ 回归。`spec242-hybrid-cut-tests` 的三个聚焦用例执行真实
FP32 多端口 ORT、混合图切分与原图数值比较，以及 V2 SUM 多成员归约，共 260 条断言。
`di-core-assignment` 的 `Spec175NativeTinyOnnxI02TwoProviderEpochCoordinator` 在两个实际
Provider 上运行微型 ONNX 生成模型，共 32 条断言，检查四个 token 事件、两端版本化状态
提交/读取和回收。这些回归覆盖非 Qwen 的通用执行与状态边界。八步预取的实际跨包调度
仍由上述 Qwen MiniNDN 样本验证。

同一八步候选开启清单（两个 Provider 删除 `enable-segment-manifest=false`，其余配置相同），
boot `2d8e0d053f1c4213a74244d00f5e9a57`。四轮主指标 58.947 s（2.17 token/s），
token 间隔每轮 P50 的中位为 371.66 ms。周期续订共 14 次。每 rank 四轮签名清单 224 份，
核对 4,256 个分段哈希。128 个 token 与独立参考一致，四轮 checkpoint 认证通过，
11 项退出均正常。回执前缀为 `bounded-prefetch-manifest-`。

由两 rank 的统计按完整 Data 名字配对，开启/关闭分别各有 448 条预填充、14,336 条解码
或收尾依赖。开启后，预填充发布的中位耗时由 16.187 降至 5.453 ms，发布返回至接收
future 就绪由 34.735 降至 13.346 ms。解码 Data 的中位 wire 大小均为 5,780 B，发布
耗时也接近（1.383 / 1.367 ms），发布返回至 future 就绪的 P95 由 16.558 降至
3.198 ms。此试跑记录了解码长尾差异，复测前不把差异归因于单包传输格式。

原安装版（DI SHA-256 `eb7b0f65797085a5d2c6162c145386b4c03a729789e079f3a2f4404f41864c27`）
随后复测同拓扑、RSA 与四轮负载，boot `e91877cb4b3a42428c1afbfc8898fd05`，主指标
64.934 s，11 项进程均正常退出。原安装 oracle 停在预热 Requester 的命名空间计数，
使用与候选相同的暂存 oracle 重新读取这个 boot 的回执后通过 128 token 和 checkpoint
认证。原失败与补验分别见 `refrozen-global-oracle.err`、`refrozen-global-oracle-stage.log`。
候选比此单次原版复测快 9.22%。30 秒目标与至少 10% 的七对中位数仍待验证。

取包池上限改为八步窗口的最宽贡献加窗口外读取。Waf 产物 DI SHA-256
`a4731dcbfd7c38c21560d696008df9de4268b27b1e49609e5f183e9ff54969d9`；六项 `tp-tests`
（含双远端贡献和独立 feedback 的容量回归）与两项 `di-epoch-projection` 均通过。保持
上一组开启清单的配置及其他安装组件，boot `3ad0e05d647a47b79ff14de4aea5f231` 四轮
59.562 s，token 间隔每轮 P50 的中位为 383.07 ms。两 rank 持有实际计时请求期间的
线程数为 28 / 27，上一候选计时期间约为 76 / 75。采样一同核对了实际加载的 DI 库
inode。线程数量大幅下降，单对墙钟仍接近原 58.947 s。启动回执内的 11 项进程均正常
退出；外层脚本在退出后报语法错误，按同一个已停止 boot 单独执行独立 oracle，128 个
token 和四轮 checkpoint 认证通过。回执前缀是 `bounded-prefetch-workers-`。

为下一次签名策略复测回收两个已被替代的 Waf 暂存安装 `candidate-index` 和 `install`。
核对目录仅含安装输出、无进程或挂载引用后移除，文件系统可用空间增加 708,116,480 B。
保留已安装基线、当前暂存候选、两次运行的统计和 oracle 回执。

P-256 试跑首次使用同一物理缓存根，boot `e91a01693915489c9d82d67c67edc03a`。两个部署
的拓扑、放置、模型入口、tokenizer、四轮输入一致，生成选项仅 `generationId` 不同。原生
准备路径为两套配置生成了不同缓存标识。两套缓存和其他运行数据触发
`STORAGE_BUDGET_EXCEEDED:8736250314`，停止于预热，计时 Requester 未启动，10 项进程
均正常退出。两组停止后，把本轮准备出的两个 P-256 条目移回 P-256 自己的缓存根，回收
未被任何进程使用的两个 RSA 组装缓存条目，增加 3,876,151,296 B 可用空间。基线原始
模型、Repo、安装制品及回执保留。复测使用 P-256 原配置和原 8 GiB 预算。

隔离缓存后 P-256 复测 boot `f477352b66564d179de1a32477fbf553`，同一 `a4731dcb` DI
制品，NAC 解密仍使用 RSA。四轮 55.491 s（2.307 token/s），相对同候选的 RSA 配置
59.562 s 缩短 6.83%。两 rank 每轮 Data 签名 CPU 的中位分别从 1.010/1.028 s 降为
0.130/0.132 s，验证 CPU 从 0.480/0.479 s 增至 0.588/0.583 s。独立模型的 128 个 token
和四轮 checkpoint 认证通过，11 项进程均正常退出。回执前缀为
`bounded-prefetch-workers-ecdsa-isolated-`。本组衡量签名配置，正式性能比较的两份安装
产物须复用同一签名配置。

两次各按完整 Data 名字匹配 14,336 条解码/收尾依赖。发布时段中位由 1.380 ms 降至
0.868 ms，发布返回至远端 future 就绪的中位为 1.989 / 2.069 ms，P95 为
3.214 / 3.305 ms（RSA / P-256）。这次节省集中在发布阶段，后段传输时延仍在。

原安装版随后以同一 P-256 配置、同一已组装缓存和同一独立预热入口复测，boot
`1e8d8978767b4dd9adc2a7c62211066b`，主指标 59.912 s。与候选共用暂存独立 oracle，
128 个 token、四轮 checkpoint 认证及 11 项正常退出均通过。原版回执前缀为
`refrozen-global-ecdsa-`。这组相同签名配置的单对改善 7.38%，仍待满足 SC-003 和 30 秒目标。

P-256 八步候选的四接口诊断 boot `c0cdcec08d4b4ddab2fd8ea343fd5eee` 保持同一拓扑和
产物，在计时 Requester 开始后采样 21.14 s。两个 Provider 和 Router 两侧各自采集 NDN
Data，四接口均无内核采样丢弃。两侧保持同内核单调时钟校准，采样前后偏移差为 525 ns。
首个计时轮的 3,584 条解码和收尾依赖用完整 Data 名字关联，匹配 3,583 条，排除一条时间
次序异常。下表以各接口首片为界，入站回调从接收端末片起算。

| 单边区间 | P50 ms | P95 ms |
| --- | ---: | ---: |
| Face 返回到发送 Provider 接口 | 0.511 | 1.173 |
| 发送 Provider 接口到 Router 入站接口 | 0.002 | 0.006 |
| Router 入站接口到出站接口 | 0.522 | 1.180 |
| Router 出站接口到接收 Provider 接口 | 0.002 | 0.004 |
| 接收 Provider 末片到 Core 回调 | 0.145 | 0.548 |
| Core 回调到 future 就绪 | 0.924 | 1.421 |
| future 就绪到 Worker 接纳 | 0.311 | 1.469 |

发送端和 Router 的接口采样可能已在出口 qdisc 之后，跨接口区间不能用来推断网络传播
时延。当前记录把发送端、Router 和接收回调后的耗时区分开。诊断墙钟为 62.688 s，独立
128 token 校验及 checkpoint 认证通过，11 项进程均正常退出。原始回执前缀
`p256-fourhop-`，抓包仅用于诊断，不进入性能配对。

`cluster up --cpu-placement` 复用既有 MiniNDN 启动绑定和回执，部署配置测试 949 项通过。
从专用环境离线构建的 Ops wheel SHA-256 为
`b65138e1fbd966a056f142c03e29fe04bdbc401859597ca88f095db910c524fc`。检查包内 console
entry point 并在独立前缀安装，从 `/` 执行安装后的命令。实跑 boot
`01e6b51108e3401d9e2964432d46b0b1` 使用同一 P-256 原生候选，实际绑定两个 Provider
分别为 CPU `0,1` 和 `2,3`，Router NFD 为 `4`，其余三个 NFD 为 `5`，独立预热和
计时 Requester 都为 `4,5`。实际掩码随 state 的 `launches` 项记录。
四轮用时 64.525 s，128 token、四轮 checkpoint 认证和 11 项正常退出均通过。之前未绑核
样本为 55.491 s。这组分配没有作为加速方案采用。回执和输入摘要前缀为 `p256-affinity-`。
两 rank 的每轮归约等待中位从 4.457/4.539 s 增至 5.447/5.406 s，ORT 时段中位从
2.112/3.440 s 增至 2.235/3.746 s。该布局的退化同时出现在计算和依赖等待阶段。

复核 DSH 交接中的矩阵准备问题。按实际模型配置的 16 个 query heads、8 个 KV heads、
3072 个 FFN 通道和 INT4 对齐要求，R1 的 3:1 可按 12/4 query heads、6/2 KV heads、
2304/768 FFN 通道配置。R2 四等分每 rank 为 4 query heads、2 KV heads、768 FFN 通道。
用冻结 recipe 的 `files.canonicalGraph`、`files.canonicalWeights` 和生成选项调用已有
`apply_pipeline_layout`，R2 生成四个不同的 source-bound rank 标识和每侧 56 个状态绑定。
三个 C++ 切片检查及三个带源图的加权/多 rank Hybrid 原生回归通过。它们验证切片规则
和合并边界，R1/R2 的实际角色制品和安装版 MiniNDN 复测仍待闭合。回执见
`/tmp/ndnsf-spec259-warmup/t003-partition-{shape,oracle}-preflight.log`。

ASAN/UBSAN 链接前，核对上一版 `candidate-prefetch` 无打开文件或挂载引用，且原 58.947 s
运行与候选摘要、独立 oracle 均已有回执后，回收这个已被替代的临时安装，释放
330,493,952 B。当前运行候选、基准安装、实验回执和两个 Waf 构建树均保留。

`WAFLOCK=.lock-waf_build_asan ./waf build -j4 --targets=tp-tests-asan` 在保留的
`build-ASAN-UBSAN` 成功，耗时 11m55.460s。核对 `tp-tests-asan` 链接 ASAN、UBSAN 及
同构建树的 DI 和 Core。使用 `halt_on_error=1` 运行容量计算、双 rank epoch、多贡献
恢复、晚到 partial、超时、单次结算取消和真实 Named Data 七个用例，共 90 条断言通过。
构建、链接和测试回执见 `/tmp/ndnsf-spec259-warmup/t003-asan-worker-{build,linkage,tests}.log`。

四个已结束诊断的八份 Provider trace 文本改存同目录 `.log.zst`。逐份解压核对原始
SHA-256 后回收明文副本，实测增加 1,692,721,152 B 可用空间。原名、压缩名和摘要见
`/var/lib/spec259-t002/t003-closed-trace-log-archives-20261202.jsonl`，可按原名无损恢复。

TCP 诊断首次在 MiniNDN 节点启动前被 `_host_preflight` 拒绝。它把未使用的配置额度当成
需要预留的磁盘空间，报 `insufficient free capacity for the declared storage budget`；无新
boot。核对 `origin/KVCache@8027f6c6b` 后修复当前预检，MiniNDN 剩余空间不足只向 stderr
发提醒，实际占用仍由 `_check_budget` 检查。回归同时断言提醒放行与实际超额拒绝，四项
聚焦部署测试通过。复测保持 8 GiB 配置额度，候选、负载与拓扑继续复用。

复测 boot `2c8fd61f23f74fe6a1bb7c53b59954b5`。两份 wheel 内容核对证明诊断包仅将
MiniNDN 邻接 Face URI 改为 TCP。`routes.json` 中六条实际 Face 均为 TCP。四轮墙钟
56.720 s，token 间隔每轮 P50 的中位为 355.25 ms；同 P-256 候选的 UDP 记录分别为
55.491 s 和 351.90 ms。两组均通过 128 token 独立校验、四轮 checkpoint 认证和 11 项
正常退出。诊断结束后暂存 Ops 恢复 UDP，保留磁盘预检提醒。回执前缀为 `p256-tcp-retry-`。

角色绑定索引在 Selection 内复用依赖 ID 和旧 keyScope 的查找表。生成每个 epoch 时
只派生需要的端点列表，并用已经生成的对象前缀派生清单名。14 项原生聚焦测试通过，覆盖
紧凑端点、名称合约、共享 TP 绑定、超时取消和 Hybrid。候选 DI SHA-256
`c2acaafb12b2fcb1877aee2c6aed65af88da1803a360433ed5ba2037059f8b72`。

同配置 P-256/UDP 四轮先跑索引候选 boot `9c7295f7eae944e08eca084d31dfbd52`，再跑
上一候选 boot `36ab6806fe4141d6bf0f970c490d7433`。按启动回执的统一
`requester.wall_seconds` 取 54.648 / 55.010 s。
两 rank 每轮 `epoch-role-factory-decode` CPU 中位分别由 0.599/0.563 s 降至
0.444/0.414 s。两组均通过独立 128 token 校验、四轮 checkpoint 认证和 11 项正常退出。
回执前缀为 `p256-role-index-` 和 `p256-role-index-control-`。本轮实测支持角色绑定 CPU
开销下降，整轮收益约 0.4 s，正式配对和 30 秒目标仍待验证。

索引改动用现有 ASAN/UBSAN 构建树验证。链接核对确认两个测试程序使用同一构建树的
DI 和 Core。`di-epoch-projection` 的 4 个端点、命名与共享绑定用例通过 1,845 条断言，
`tp-tests-asan` 的 7 个执行和生命周期用例通过 90 条断言，无 sanitizer 错误。日志见
`/tmp/ndnsf-spec259-warmup/t003-role-index-asan-tests.log` 和
`/tmp/ndnsf-spec259-warmup/t003-role-index-worker-asan.log`。

完整四轮诊断 118.786 s、独立 oracle 通过，原始数据在
`/var/lib/spec259-t002/t003-wired32-rsa-20261202/manifest-wire-*`。发送前的 Face/NFD
路径和跨节点转发分别出现长尾。随后用同一制品、配置和留存的缓存试验，把两 Provider
接入线的四个 veth 端点 MTU 从 1,500 改为 9,000，保留原有 qdisc 和原始验收输入；该轮
单独检验 IP 分片是否是主要影响因素。

## T001 同一 Controller 授权的布局切换

基线为 `2cd6e6c4c` 加本分支已安装的部署准备和布局配置。Controller 二进制 SHA-256
`2eaf57024da566970ad913a040b458af7b0c45525596171bbd26fb693445c60f`，授权域
`/spec259/authorization`。使用首次 Hybrid 准备产生的同一 `controller-policy.info`，SHA-256
`c528d93d55bb6bdc9c84962e3837e4cd56f6a69207d5f6aa29a13e74755fdcdf`。后续布局配置引用
同一个 Controller 凭据目录、密钥环及策略，并在各自信任输入中保留同一 Controller 公开
证书。每次 MiniNDN 正常停止后才启动下一布局，Requester 和 Provider 的工作根隔离。
单 Provider、PP、TP 三份派生配置均通过安装版 `cluster check`。

以 `LD_LIBRARY_PATH=/usr/local/lib` 运行现有 C++ 选择器，在隔离 HOME 中通过 34 项。
包括 `Spec182OfferAdmission`、`ExplicitShardPlacementRequiresAnAdmittedCapability`、
`RejectForeignSnapshotAndIncompleteRankCover`、`Spec231ValidSignatureDoesNotReplaceServicePermission`、
`Spec259Authorization`、`RealTargetedProviderRejectsRevokedExecution`、
`NativeV3ProjectionRejectsWrongPlanOrAttempt`、`ExecutionAttemptAuthorityRejectsOldCancelledAndDuplicateTerminal`
及 `MissingAndForgedCapabilitiesFailBeforeSelection`。另通过伪造分配、缺失端点 owner、
运行控制取消与替换选择器。准备器测试 36 项通过。历史 Qwen runner 的 `policy_text` 实际
调用在固定身份下以单角色和分段角色生成逐字节相同的策略，均无 `/ROLE/` 权限。
旧独立 `di-core-assignment` 与当前安装 ABI 有未解析符号，未计入通过。

Hybrid 正向运行由安装的 `prepare-native-deployment.py --profile qwen06b-hybrid-cpu-distributed`
和 `ndnsf-di cluster up` 启动。存储上限 8 GiB，四条接口均观察到 `49us` netem。
boot `cdbe16663f5243178c1c12e961ba522c`，配置
`c727ea32c153c61fde33a6c637a488e7ae6e682db6855dbff2c804a162ed6810`。
所有四轮中三 Provider 分别执行 `Stage/0/Tensor/Rank/0`、`Stage/0/Tensor/Rank/1`、
`Stage/1/Tensor/Rank/0`。四轮请求墙钟 143.472、9.980、10.196、10.408 s，Requester
进程 246.714 s，端到端 252.680 s，11 个 actor 及四个 MiniNDN namespace 正常退出。
四轮 128 个 token 与独立未切分模型一致，前缀 56、112、168、224，checkpoint 认证通过。
`--require-exact-conversation 32 3 --model-reference` 在完整 KV 私有目录缺失处拒绝。
该额外数值门未通过。`--require-multi-token --model-reference` 已检查 T001 的固定角色
分配、实际输出及正常清理。原始回执在 `/var/lib/spec259-t002/t001-auth-hybrid-20261202`。

正向切换的 Controller 公开证书 SHA-256 为
`493d9b33d4891799a191753b332d8f96c5ffa6de66d85a59e11811f8f0f934d2`，四份配置均引用同一
证书内容和 Hybrid 创建的 Controller 私有目录。§T001 后续各布局固定为相同的前两轮输入。

| 布局 | boot | 配置 SHA-256 | 两轮 Requester 请求墙钟（进程 CPU） | Requester 进程 / 部署墙钟 | 独立 oracle / 清理 |
| --- | --- | --- | --- | --- | --- |
| 单 Provider | `15956a8991dc443da1e0e4d409cba324` | `60f84140390508656311ec42768e2e11d520badc68b51891e22bf07153637` | 102.096 / 4.583 s（0.443 / 0.146 s） | 176.741 / 181.460 s | 两轮 64 token、前缀 56/112，7 个 actor 正常退出 |
| 分布式 PP | `a297997b5f374d3fa35fc68d404803a5` | `2ba3a105d8c02298a003613dd00315c58550e53bfd254cd82e8d938bc687fb99` | 99.860 / 5.496 s（0.538 / 0.200 s） | 175.087 / 180.155 s | 两轮 64 token、前缀 56/112，9 个 actor 正常退出 |
| 双 Provider TP | `82cd9502a4ac4c4f95916b810fe3fc5f` | `cabadb1e8b4df4983192aab657d0088205dfce8ebf7adbb9306ed4024ddef303` | 147.398 / 17.265 s（1.085 / 0.450 s） | 233.407 / 238.289 s | 两轮 64 token、前缀 56/112，8 个 actor 正常退出 |

单 Provider 两轮均执行 `Stage/0`。PP 的两个 Provider 分别执行 `Stage/0`、`Stage/1`。
Hybrid、单 Provider、PP 安全停止后分别回收可重建的 4.5、1.8、3.0 GiB `cache/`，
保留原始配置、统计、oracle、Repo 和共用 Controller 凭据。

TP 的两个 Provider 分别执行 `Stage/0/Tensor/Rank/0`、`Stage/0/Tensor/Rank/1`。四份
实际启动配置的策略摘要、Controller 证书摘要和凭据路径相同，前两轮的 64 个 token ID
逐个相同。每次正常重启由 `ServiceController` 在共用持久状态上创建新的运行代际。
验证安全停止后，回收 TP 的可重建 `cache/` 和已由后续运行替代的单 Provider/PP Repo。
原始配置、统计和 oracle 保留，旧 Repo 可从相同模型清单经安装版准备和发布入口重新生成。

### T001 拒绝路径

无服务权限的真实部署保留 Provider 的 Probe 权限，只去掉推理服务授权。安装版配置预检通过，
boot `55e71a8242ad4aa0bb0031d05b01fbcd`，配置
`835a588e975b05c7bb2e2b843633f73258a4e3ff951da2b10a511e5d4587dff8`。Provider 只收到
Probe 权限，120 s 内未获推理权限，原生可用性门返回 `provider permission or request decryption
not ready`，流程在 `CHILD_EXIT:provider-0:2` 停止。端到端 124.732 s，Requester 未启动，
没有请求、Selection 或 ORT 调用统计，已启 actor/namespace 均无强制清理。
这条边界是部署可用性。真实签名 ACK 已有 `Spec231ValidSignatureDoesNotReplaceServicePermission`
回归验证，撤销后没有入选或执行副作用。

有权限但无所需 rank 的部署复用同一 Controller。只把 Provider-1 的本地角色注册从 rank 1
改为 rank 0，Requester 仍要求每个 Provider 各执行一个固定 rank。boot
`912a787b12d84fe69db3ae2bed817fa1`，配置
`16b95ba18f2301d0114c2e52dc96fc71778112ca54a55a60abde4d7495d44761`。两个 Provider
均产生 offer，Requester 在 `ACK_CLOSED` 时已收到两个候选，原生 planner 返回
`DI_NATIVE_NO_FEASIBLE_CANDIDATE`。Requester 70.412 s（部署 74.168 s）退出，统计显示
`completed=false` 且无 plan digest。没有 Selection、Provider 请求统计或 ORT 执行。
8 个进程与两个 namespace 已退出，无强制清理。Ops 首次保留 `needs_closeout`，已用同一
配置执行 `ndnsf-di cluster down --timeout 60`，确认 `STOPPED` 且 `needs_closeout=false`。

| T001 静态复核范围 | 覆盖 |
| --- | --- |
| 生产入口与调用方 | 安装准备脚本、Ops `cluster`、Controller 按身份授权、DI Selector 固定角色分配。 |
| 实现和 wire | `policy_text` 只写服务授权，`NativeQwenLayerSplit` 的逐段 degree/展开 rank 在实际 Provider 回执验证，使用既有签名 wire。 |
| 测试与 oracle | 34 项 C++、36 项准备器测试、历史策略入口等值检查、四种布局的独立输出 oracle 和两条安装版拒绝路径。 |
| 构建/安装闭包 | Waf 安装 Hybrid profile 和拓扑，安装脚本公开入口，已装准备器验证文件摘要并启动。 |
| 迁移与证据 | 旧 PP/单角色默认行为、显式 rank 分配以及旧角色权限边界均已覆盖，损坏的旧测试二进制不计入结果。 |

## T003 已停止部署的存储回收

核对部署锁、进程映射、挂载和配置路径后，删除 15 个已停止实验的 Repo payload、
四个历史 Provider 缓存和四个过时 wheel 目录，共 23 个目录、15,277 个文件。
文件系统可用空间由 2,575,867,904 B 增至 28,253,319,168 B（净增 23.91 GiB）。
回收回执位于 `/var/lib/spec259-t002/t003-closed-deployment-cleanup-20261202.jsonl`。
保留原始模型、历史配置及结果、Repo 索引和清单，以及当前基线 `run` 和 P-256 复测
目录的完整材料。被清理的历史部署重跑前须按原配置重新准备和发布；原签名包的逐字节
复放需要当时的 payload。

## T003 Provider 线程采样

在 P-256 四轮诊断 boot `43f2098c96ff447a9cc6ff8f76e4ab52` 中，两个 Provider
允许的 CPU 为 `0-5`。每秒采样一次 `/proc/<pid>/task`、等待状态和调度计时。
首次观测各 13 个线程；预热和计时区间的峰值为 28 / 27。多数线程采样时在 futex
等待，CPU 时间集中在少量线程上。这个结果尚未达到每个 Provider 的分配核数上限。
线程采样和各阶段回执位于 P-256 复测目录的 `p256-role-overlap-*`。

该候选把纯端点绑定提前到既有计算等待期间。四轮独立 token 参考及 checkpoint 认证
通过，11 个进程均正常退出。Requester 退出计时 86.977 s，现有候选同字段为 54.648 s。
157 项原生投影测试的隔离复跑与本次计时部分重叠，本次数据只用于线程诊断。
端点提前绑定未进入候选源码，暂存安装已回收（额外 330,887,168 B）；保留其摘要、
工作负载、线程样本和独立参考回执。后续线程预算以保留的角色索引候选为起点。

依赖等待池在收到实际工作前不创建线程，按并发等待需求扩展到原上限。
`origin/KVCache@8027f6c6b` 同一路径仍固定创建四个线程。Waf 正常构建加三项等待池、
两项协调器取消、两项 TP 推进与取消检查通过。等待池和协调器的五项检查在
`build-ASAN-UBSAN` 中复跑通过，DI 链接 `libasan.so.5` 和 `libubsan.so.1`。
用相同 P-256 配置
`3c9cfe5082ad762a780116bf4991b18596441b36263a9ffe873884ddc7d0ae65` 和独立预热
顺序运行，Requester 计时到第四轮完成。按需等待版的 DI SHA-256 为
`61dc92f99ed118c56754d37b52257f636e27bc2b1b062ada766902792e5a2e62`。

| 等待池 | boot | 两 Provider 线程峰值 | 四轮用时 |
| --- | --- | --- | --- |
| 按需创建 | `db94e9ae53524cfc801a9f4a9ef79230` | 25 / 24 | 93.821 s |
| 固定创建 | `89c6e4421db6452fa9dad47e11f02168` | 28 / 27 | 92.081 s |

两组均通过 128 token 独立参考、四轮 checkpoint 认证及 11 项非强制退出检查。
回执和每秒线程样本见 P-256 复测目录 `p256-demand-wait-*`。按需版各少三个线程，
这一对的用时相差 1.89%。两组在第四轮的 manifest 等待都高于之前最快样本，累计量
有并行重叠，不能作为关键路径时间相加。线程预算和正式性能门均未通过。
本对未设置 actor 亲和，每个进程继承 `0-5`。配置的 `actor.resources.cpus=1`
用于 Ops 资源核对，未把进程限制在一个 CPU 上。

### Face 根包就绪通知

Core 在精确读取完成或有签名清单的根包就绪后通知 DI。Face 回调投递处理任务，
DI 工作线程负责解码、执行绑定验证和张量重建。预取窗口限制未完成的根包读取数，
根包和分段继续经过原验证路径。正常 Waf 构建通过 10 项 Core/DI 检查，覆盖首读顺序、
129 个分段的签名清单、内联单包、取消和工作退出后排空。

同一 P-256 配置顺序运行新版、上一版与新版，各自单独预热。

| 取包处理 | boot | 两 Provider 线程峰值 | 四轮用时 |
| --- | --- | --- | --- |
| 根包就绪后入队 | `c1dae7e325184de8829a8ee9caa90236` | 16 / 16 | 56.687 s |
| 线程池内等待根包 | `41d16867970d4f3d9585693d55fb51fe` | 25 / 24 | 94.106 s |
| 根包就绪后入队 | `194d8ed4cf4b4bf79a8199e42b0432a6` | 16 / 16 | 65.347 s |

三组均通过 128 token 独立参考、各轮 checkpoint 与 11 个进程非强制退出验证。
首组与相邻对照的 Provider CPU 时间接近，逐轮的归约输入等待中位数从 11.40 / 11.35 s
降到 4.59 / 4.71 s。前一次历史样本按启动回执低至 54.648 s，因此这三组用于诊断，
仍需正式配对控制跨运行变化。回执位于同一目录的 `p256-face-ready-*`。
这三组的就绪执行者属于各自的请求。

随后将就绪处理移到 Provider runtime 共享的单线程有界池。Face 的完成回调只入队，
请求取消只撤销自身的待取根包和等待自身已入队的工作。正常 Waf 构建的 10 项检查
通过，两个请求先完成并发首读，再验证排空第一个请求后另一个仍能重用同一执行者。
同一组检查在 `build-ASAN-UBSAN` 中复跑通过。DI 库有 ASan/UBSan 插桩，
该构建的 Core 库未插桩。
共享池候选 boot `ab941d54af864ca19832f16c2e08053e` 的 DI SHA-256 为
`683e22183efa72c6a6322cbbfae162bf87ad78fd56dd1905bd7339cd54aebd2d`，与
Face 根包通知候选使用相同 Core 摘要 `f21450e2d990d8d6c02bcd2de56ca2f23dd97ab4f78cbd9da9336e02845cb614`。
四轮 128 token、checkpoint 和 11 项非强制退出通过，采样峰值 16 / 16，耗时
95.943 s。与逐请求版最近一次 65.347 s 相比，两个 rank 的接收对象数、Interest 数和
重传数分别一致，归约输入等待的四轮中位由 5.49 / 5.55 s 增至 10.78 / 10.87 s。
本次保留真实时延波动，线程峰值仍在预算之上。回执前缀为 `p256-shared-ready-`。

### Core 工作线程按需启动

`BoundedWorkerPool` 保留配置线程上限，根据活跃工作和队列占用启动线程。
Provider 的 handler、ACK、取包和 DI 就绪处理沿用自己的队列。应用任务仍在工作线程执行。
DI 就绪任务由请求计数并排空，工作线程不持有共享池的所有权。
由于 Core 对象布局改变，使用 Waf 重建并暂存 Controller、Repo、Authority、Provider、
Requester、oracle、组装 Worker 和两份动态库。12 项聚焦检查通过，含无空载线程、
并发首读、共享池复用、关闭和认证分段。候选的 Core 摘要为
`3daf69a9a3f707c583ccbde5b8ec76b994f1f6d42306527c4c3fa9e1bbda17d5`，
DI 摘要为 `1607b56ec282dce225f69656396469400c4538217e88b6c34fd93ed493c265ba`。

沿同一 P-256 配置，按需版和上一版顺序运行，每组均先独立预热。

| Core 池 | boot | 每个 Provider 首次采样 / 峰值 | 四轮用时 |
| --- | --- | --- | --- |
| 按需 | `350b595e81a54f218c6ce33c9d31c653` | 5 / 12 | 88.061 s |
| 预启动 | `9ccb6530c94a4921bb384fd7cc292bc9` | 13 / 16 | 90.034 s |

两组均通过 128 token、checkpoint 与 11 个进程的非强制退出检查。按秒采样的
峰值各减少四个线程，用时相差 2.19%。这是一组诊断对照，线程预算和正式性能门
尚未通过。回执前缀为 `p256-demand-core-`。

### 合并资源采样后的 Provider 线程归属

`NativeProviderTelemetryCollector` 的同一个线程负责采样和缓存发布。6 项聚焦
检查通过。沿用上表按需版 Core，在同一配置的安装版双 Provider CPU TP 1:1
暖态实跑中，首次采样各为 4 个线程，峰值各为 11。四轮 128 token 通过独立参考，
checkpoint 为 VERIFIED，11 个进程非强制退出。从计时 Requester 启动至第四轮完成
为 65.792 s。boot 为 `abb21336540543179415381ce2e88f40`，DI SHA-256 为
`cfb52463662b16efae41cc4bfdda1589c98b58083346fbfec1073b8509148efa`。
配置文件 SHA-256 为
`3c9cfe5082ad762a780116bf4991b18596441b36263a9ffe873884ddc7d0ae65`。
该组按秒采样、未指定 CPU 亲和，两个 Provider 均继承宿主 `0-5` 掩码，
而部署声明各 1 vCPU（允许共享）。线程与性能门仍待验证。回执前缀为
`p256-single-telemetry-`。

同产物另跑计时请求，在进入解码约 8 秒后对 Provider-0 做一次 GDB 栈采样。
11 个线程分别为 Face 主线程、role 计算 worker、依赖等待调度器、停在
role result KV 完成路径的协调线程、遥测、Core 串行 NAC-ABE 发布队列、OpenABE
执行者、以及 4 个 `BoundedWorkerPool` worker。按 TID 对照 1 Hz 采样，KV 完成
路径所在 TID 从预热出现并贯穿四轮。`NativeEpochCoordinator` 通过同步 runtime
入口在现有调用线程执行该完成逻辑，不能把这一栈帧计为独立创建的 KV 线程。
优化后的栈无法辨认 4 个 worker 的具体池实例。未见额外的 ORT worker。
此次诊断正常退出，boot 为
`0fedb354cd5643d08a37eca8609dd2b2`。首次诊断在请求刚启动时附加，
随后出现 ACK_CLOSED / DI_NATIVE_NO_FEASIBLE_CANDIDATE，未完成计时请求。
两次 GDB 诊断均排除出性能比较。原始归属快照为同一目录的
`p256-thread-owner-warm-provider-0.backtrace`。

该快照中的 Core 串行发布队列从进程首次采样起一直存在，在整个样本内无 CPU
时间增量。沿 Provider、Requester 初始化和关闭查到两个成员的创建和销毁，
现行代码和 `origin/KVCache@8027f6c6b` 都没有向它们投递生产任务。
移除两个私有成员及 shutdown 调用，保留现有 NAC-ABE publish 路径。
独立只读审查核对了生产入口、wire、测试、构建和迁移，发现
`SerializedWorkerQueue` 属于已安装 SDK。已恢复其公开类型、日志符号和单测，
复审通过四处私有成员及关闭调用的删除。Core 对象布局改变，需成套重建，由已安装
双 Provider 运行验证线程差异和模型输出。

采样合并版四轮的 `role-step-dependency-wait` 累计为 20.876 / 21.207 s，
线程 CPU 为 0.28 / 0.37 s。这是两个 rank 各自的等待，不能把两列相加当墙钟。
`onnx-run-envelope` 线程 CPU 为 8.351 / 13.867 s，`role-adapter` 自占
线程 CPU 为 5.553 / 5.775 s。下一次同时盯住等待和角色内热路径。
`ProviderRoleWorker::runSealedSteps` 为每个子图复制包含输入 TensorBundle 的
上下文，`NativeEntryRunner::run` 再复制并清空其中的输入 map 后绑定实际 graph
输入。沿当前调用链核对这些本地复制的成本，保留原有 slot 绑定、状态和数值校验。

### 移除未使用的 Core 加密发布队列

源码基线为 `24e5f1183`，在其 T003 工作区增量上，按 ABI 闭包使用同一 Waf
`build/` 并行度 4 重编 Core、DI 和本轮所有原生程序，用时 419.996 s。独立暂存
成功。符号检查确认 Core 仍导出 `SerializedWorkerQueue::ndn_cxx_getLogger()`。
测试加载该暂存的 Core 和 DI。清单根包顺序与读取销毁 2 项、有界取包和共享/取消
10 项、资源采样与遥测 6 项通过。129 次重复读取探针没有新增 task ID。
首次聚焦调用错误地把不同层级的 Boost 选择器拼接；第二次通配 129 次探针时缺少
它要求的 `NDNSF_DI_PREFETCH_REUSE_PROBE`。拆开选择器并显式启用探针后，18 项
全部通过。日志分别为 `t003-remove-unused-queues-tests{,-corrected,-final}.log`。

同一 P-256 配置运行双 Provider Qwen3-0.6B INT4 CPU TP 1:1。boot 为
`4ba88bea29904dfcac3b6a8a96d6d953`。Core / DI SHA-256 分别为
`58b63388422ec80531d8d6da019daaae40cc7a122025390ff5b1ab43916d2870` 和
`5dca5f0bd9074be80acd3fb9c4ca6b6c6cdb27082acb3488e22036717b3212e5`。
四轮 128 token 独立参考通过，checkpoint VERIFIED，11 个进程非强制正常退出。
每个 Provider 首次采样从 4 降到 3，计时峰值仍为 11。新候选两端在计时前
20.2 / 8.1 s 又各出现一个工作线程，贯穿计时阶段。计时从 Requester 进程启动至
第四轮完成为 99.764 s，上一候选诊断样本为 65.792 s。两次均继承宿主 `0-5`，
并且没有做匹配组，保留波动并继续定位额外线程。回执前缀为
`p256-remove-unused-queues-`。

同产物做一次独立归属诊断，boot 为 `1bd0f57dbffc476582964cc7b84cff36`。
Provider-0 快照有 10 个线程，Provider-1 有 11 个。两端都已无串行 NAC-ABE 发布
队列。Provider-1 比 Provider-0 多一条 `DependencyWaitScheduler::workerLoop`，
两端其余线程归属一致。深栈还确认 Provider-1 的 KV 完成路径在既有
`NativeEpochCoordinator` 所在 Core handler worker。诊断通过独立参考且各进程
正常退出，不纳入性能比较。两份栈的前缀为 `p256-thread-owner-after-removal-`。

当前按需扩容规则使用活跃等待数和队列深度。等待结束后，`finish` 在回调返回后
才减少活跃等待数。生产回调会把 role 交回计算队列，此时 role 可能已经提交下一
次等待，旧等待仍暂占名额。固定 4 worker 的 KVCache 分支没有按需决策。
本次确认了多起的是等待线程。用受控的连续等待和同时等待用例区分交接扩容和
真正的并行需求，再更改调度计数。

### 连续等待的交接复用

`DependencyWaitSchedulerReusesWaiterAcrossCompletionHandoff` 在首个等待的回调
尚未返回时提交下一次等待。原实现确定性失败，worker 数为 2，预期 1。修复在
`finish` 进入回调前释放活跃等待名额，原 job 仍在 `m_jobs` 中保留重复拒绝及
drain 所有权。实际同时等待、队列溢出、取消、超时、关闭继续走原状态机。
独立静态复审通过。普通 Waf 增量 build 用时 9.633 s，使用同一 Core 及角色应用，
单独暂存 DI 库，9 项聚焦检查通过。测试记录为
`t003-wait-handoff-{red-test,tests}.log`。

双 Provider CPU TP 1:1 四轮 128 token 通过独立参考，checkpoint VERIFIED，
11 个进程正常退出。每个 Provider 首次采样 3 个线程、计时峰值 10 个。上一候选
同配置峰值各 11 个。仍继承宿主 `0-5`，从计时 Requester 启动至第四轮结束
为 95.336 s。该组用于验证交接及诊断线程数，显式 vCPU 预算和正式延迟门未过。
boot `75178cbd4ce640e99b79405d463874b0`，DI SHA-256
`aa22dcab6d810395b9c1b07c277cef40b9954b24b4cde0a3c1164bcf3ac82f95`，
Core 和配置文件同上。回执前缀为 `p256-wait-handoff-`。

### 完整张量通知与应用续跑

普通 Waf 成套构建用时 290.902 s，并行度 4。通知接口的返回对象和 DI worker
实例布局改变，暂存同一构建的 DI/Core、所有运行程序和 SDK。三组 C++ 目标实际
加载暂存库，共 17 项聚焦检查通过。覆盖真实签名传输的早到与晚注册、验证失败，
以及一个应用线程的按 slot 续跑、满队列、仅 guard 撤销、绝对期限与迟到包。
独立静态复审核对 transport、worker 所有权、旧调用路径、停止和安装闭包。
guard 检查使用应用线程，长算子和准备任务会推迟检测，现有执行与提交检查保留。

安装版双 Provider CPU TP 1:1 跑完四轮 128 token，独立未切分模型参考通过，
checkpoint VERIFIED，11 个进程正常退出。两 Provider 的计时采样峰值为 9 / 9，
上一个候选为 10 / 10。本轮首次采样为 4 / 4，实际掩码仍为宿主 `0-5`。
计时阶段分别有 6,173 / 6,214 次事件续跑，旧 `role-step-dependency-wait` 为 0 次。
该事件计数包含挂起至应用恢复，不能用其累计时长代换单线程 CPU 或两 rank
的关键路径并集。Requester 启动到第四轮结束为 99.327 s，性能门仍待验收。
boot 为 `54645f156a5944b0ae6ee1d3fa48e148`，DI SHA-256 为
`1e4e9c42f1edfac615a538418e981c34b2bdc08ce707f8fd477b286244b59870`，
Core 和 P-256 配置文件同上。回执前缀为 `p256-event-wait-`。

按原始 Data 名跨 rank 配对，仅计解码 partial。每个接收端匹配 7,168 个对象，每个
对象一个 Interest，无重传。事件版从生产者发布结束到接收端组装完成的中位为
4.379 / 4.315 ms，P95 为 16.802 / 17.056 ms。组装完成到 role 接纳的中位仅为
0.275 / 0.292 ms，上一候选为 0.285 / 0.301 ms。该组逐对象统计不等于跨 rank
关键路径总时长。进一步缩短延迟应先分辨发布结束至可用之间的转发、Face 排队和
认证重组耗时，再选择共享路径上的下一项优化。

固定 `build-ASAN-UBSAN/` 用并行度 2 重建，用时 920.571 s。DI 库和
`tp-tests-asan` 有 ASan/UBSan 插桩，加载的 Core 库未插桩。续跑、超时与真实
Named Data 3 项通过。取包测试程序首次在进入用例前退出 139，未直接链接 ASan
运行库。对同一产物预载 GCC 的 ASan 运行库后，双读就绪、取消、验证失败和
任务排空 4 项通过。日志为 `t003-event-wait-asan-{role,transport,transport-preloaded}.log`。

### 分段成员完成通知

Core 在已认证成员批次结果落定后通知 DI。DI 校验根包并启动已授权成员读取后交还
共享处理线程，保留同一在途额度，成员完成后再排队重组。单 worker 回归扣住一个
真实签名成员，验证同一 worker 能处理后续任务，超额读取被拒，取消与迟到 Data
只完成一次。普通 Waf 成套构建用时 313.162 s，并行度 4，17 项聚焦检查通过。

P-256 配置下的安装版双 Provider CPU TP 实跑完成四轮各 32 token。独立参考校验通过，
prefix 为 64 / 128 / 192 / 256，checkpoint VERIFIED，11 个进程非强制退出。两 rank
各有 224 次成员批次挂起和 4,256 个 hash 校验通过的成员。下面的阶段时长分别累计两端
的线程占用区间，不能相加作为整次请求的关键路径。

| 四轮暖态指标 | 上一候选 | 分段完成通知 |
| --- | ---: | ---: |
| Provider-0 / Provider-1 的成员批次 `get()` 墙钟 | 5.363 / 4.126 s | 0.010 / 0.012 s |
| Provider-0 / Provider-1 的协调调用等待 role 结果墙钟 | 84.504 / 90.448 s | 80.546 / 87.566 s |
| Provider-0 / Provider-1 的计时采样线程峰值 | 9 / 9 | 9 / 9 |
| Requester 启动至第四轮结束 | 99.327 s | 96.612 s |

新候选的成员批次从挂起至再次进入应用任务累计 5.132 / 5.371 s。这段时间已让出
共享 worker，计时结果仍只是一组诊断样本。两 rank 均继承宿主 `0-5` 掩码，未验证
独立 vCPU 分配。`role-runtime-worker-wait` 仍占住 Core handler；下一批沿请求
生命周期、role 结果和 feedback 完成条件解除该等待，再合并应用执行者。

boot 为 `1af4e64f7d064a00bdf585362bf894c5`，Core SHA-256 为
`5108d9efbe2fda4288be4cd2f41b0945048f45afda9b6bbb99bfcda79e1c6e03`，DI SHA-256 为
`7cc8b52662830a85812da856bd74f2f924e2c3008d9ab8d839fd0821606b6fa6`，配置 SHA-256 为
`3c9cfe5082ad762a780116bf4991b18596441b36263a9ffe873884ddc7d0ae65`。
回执前缀为 `p256-segment-members-`。

扩大回归首次只在两项显式取包探针失败，原因为缺 `NDNSF_DI_PREFETCH_REUSE_PROBE`。
同一构建设置该环境变量后，`prefetch-transport` 83 项及 `exact-data-wire` 16 项全部
通过。两个探针各取 129 次，池化路径未新增线程，兼容路径每次新增一个。独立
`build-ASAN-UBSAN/` 构建用时 425.569 s，预载本机 GCC ASan 运行库后，分段、取消和
排空等六项通过，共 1,211 条断言。日志为 `t003-segment-members-{prefetch-full,prefetch-full-enabled,wire-full,asan-build,asan-tests}.log`。

### 当前 TP 优化审计

沿同一 Data 名配对四轮解码 partial。每端 7,168 对，各一次 Interest、零重传。
发布结束至远端可用的中位为 4.003 / 3.943 ms，P95 为 15.677 / 15.651 ms。
从远端可用至 step 接纳的中位为 0.323 / 0.342 ms。两个区间的计时都跨线程，
需要用相邻配对及已有四接口探针进一步区分转发、Face 排队与认证。
两端 `onnx-run-envelope` CPU 为 8.140 / 13.696 s，`role-adapter` 自占 CPU 为
5.552 / 5.781 s。沿 step 到 `NativeEntryRunner` 确认有复制后立即清空的输入 map，
优先单独验证[子图入口的输入所有权](../contracts/code-design.md#子图入口的输入所有权)。
释放同步协调线程的收益另测，它当前的等待墙钟约 81 / 88 s，CPU 各约 2.7 ms。

只读审查覆盖 T003 生产调用、接收与 wire、回归与 oracle、构建安装、迁移与证据。
`ServiceProvider::dispatchCollaborationExecutionAsync` 的栈上 context 与注册 lease
一直持有到 `NativeEpochCoordinator` 同步返回。把整段改放到计算队列会等待同队列
的 role 或 runner 准备。下一批保持有界 invocation 所有权，按准备、首 Interest、
输入就绪和 role 完成分别恢复。测试沿现有 Core 注册排空、feedback 回滚和 native
双 Provider 测试，补单执行者下的注册关闭、迟到完成和队列饱和。当前安装实跑只证明
分段续跑；异步协调、vCPU 配额与 30 秒目标仍需实测。

### 子图输入复制的相邻对照

`ProviderRoleWorker` 在 slot 齐备后移交输入，`NativeEntryRunner` 直接构造当前子图
上下文，保留原有元数据、guard 和绑定。普通 Waf 构建 58.654 s。真实 FP32 子图、
多 rank 归约、Qwen 位置输入及原生双 Provider 小模型等六项通过，共 564 条断言。
同一 P-256 配置顺序运行旧库与新库，比对已装文件摘要确认只有 DI 库变化，单独预热。

| 四轮指标 | 对照 | 输入移交 |
| --- | ---: | ---: |
| Requester 启动至第四轮结束 | 95.503 s | 95.963 s |
| 四轮 token 间隔 P50 的中位 | 609.346 ms | 617.250 ms |
| Provider-0 / Provider-1 `role-adapter` 自占 CPU | 5.442 / 5.693 s | 4.968 / 5.281 s |
| Provider-0 / Provider-1 `onnx-run-envelope` 调用数 | 7,524 / 7,656 | 7,524 / 7,656 |
| Provider-0 / Provider-1 的计时线程峰值 | 9 / 9 | 9 / 9 |

两组均通过四轮 128 token 独立参考，checkpoint VERIFIED，11 个进程正常退出。两端
自占 CPU 降 8.71% / 7.24%，四轮墙钟增加 0.48%。保留这两处局部所有权改动和 CPU
收益，继续诊断墙钟。两组继承 `0-5` 掩码，仍属于筛选样本。对照与候选 boot 分别为
`15005de26eb649f98e80eddd4b91d53e` 与 `f018ee66c4b94fb5968a4e9cd3201733`。
候选 DI SHA-256 为 `a4c3fc8a72a54273995627598329a1bc44b916638ac77d166dee7a0b85c1dae8`。
回执前缀为 `p256-entry-inputs-`，对照在前缀后加 `control-`。本轮 oracle 比对 token
与逻辑前缀并认证 checkpoint，Provider 内部 KV 数值比较仍无样本。

同一改动用原有 `build-ASAN-UBSAN/` 重建 DI 库和 `spec242-hybrid-cut-tests`，用时
64.938 s。三项真实 FP32 检查通过，共 358 条断言。日志为
`t003-entry-inputs-asan-{build,tests}.log`。

同一候选另用 `perf record -e cpu-clock -F 199 --call-graph dwarf,8192` 对两端
Provider 在解码期间采样 30 s，累计约 29.643 s CPU，无丢失样本。`NativeEntryRunner`
统计汇总的包含子调用的采样占比为 1.51%。`do_epoll_ctl` 出现在 928 个栈中，其中
584 个可回溯到 `publishOutput → satisfyPendingImsInterestsLocked → enqueueDataOnFace
→ Face::put`。这给出发送端唤醒的源码取样位置，跨节点时延仍需用接口与接纳时间点
拆分。先实测已有 Interest 等待时的发布至发送和接收段，统计汇总留作次级 CPU 优化。
该测量单独运行，仍通过四轮独立参考。回执及原始采样为 `p256-entry-metrics-profile-*`
和 `p256-entry-metrics-profile.perf.data`。

### 最新候选的四接口诊断

输入移交候选使用相同 P-256 配置，打开控制计时和 Provider TRACE，boot
`622f1abcd3ac42c3bed7d8bb96ae224e`。首次取样误用接口简称 `eth0`，从该 boot 的
NFD 网络命名空间核实实际接口名后原地重启采集，未重启部署。28 秒内，四处抓包的
内核丢弃计数均为零，实时和单调时钟的偏移在采样前后相差 20 ns。
按完整 Data 名将发布、四接口和接收记录相连。只取单包、一次 Interest、零重传的
逐 token partial，按计划对象名补传输层 `MANIFEST` 后缀。4,287 个匹配中有 3 个
时间顺序异常，以下使用其余 4,284 个，每个方向各 2,142 个。

| 单边区间 | P50 ms | P95 ms |
| --- | ---: | ---: |
| `Face::put` 调用本身 | 0.033 | 0.191 |
| `Face::put` 返回至发送 Provider 接口首片 | 0.666 | 4.428 |
| Router 入站至出站首片 | 0.791 | 4.804 |
| 接收端首片至末片 | 0.072 | 0.972 |
| 接收末片至 Core 数据回调 | 0.217 | 1.219 |
| Core 数据回调至张量就绪 | 1.135 | 1.980 |
| 张量就绪至 role 接纳 | 0.462 | 3.174 |

两个相邻网络接口的首片差值 P50 均为 0.008 ms，受接口抓包点影响。主要长尾在发送
返回之后、Router 转发和应用接纳。`Face::put` 自身返回较快。下一轮保持程序与模型
相同，用独立的 Router CPU 试验验证调度影响，并复核共享应用执行者能否消除一次
接收侧唤醒。全程四轮耗时 97.067 s，独立参考通过，checkpoint VERIFIED，11 个进程
正常退出。此次有 TRACE，留作归因。回执和接口级原始抓包前缀 `p256-entry-fourhop-`。
两份 Provider trace 在进程退出后改存同目录 `.log.zst`，解压逐份核对 SHA-256 后回收
明文，净释放 439,491,914 B。原文件名和摘要已追加到 `t003-closed-trace-log-archives-20261202.jsonl`。

同一二进制关闭 TRACE 后，另用 `cluster up --cpu-placement` 将两个 Provider 放到
`0-1`、`2-3`，Router NFD 放到 `4`，其余 NFD 和辅助 actor 放到 `5`。实际 Provider
掩码符合指定值，计时线程峰值仍各 9。四轮由共享 `0-5` 的 95.963 s 增到 104.810 s，
每轮 token 间隔 P50 的中位由 617.250 ms 增到 680.481 ms。限制多类 actor 的亲和同时
改变计算和转发的竞争，不能单独估出 Router 的因果收益。保留共享掩码作为候选的诊断
配置。boot `56e6ae9f32d74c4a93c05549061287fc`，四轮独立参考、checkpoint 和 11 个
非强制退出检查通过，前缀 `p256-entry-affinity-`。

### 内联根包的旧式分段回退

合并应用执行者前的源码复核发现，内联提示在实际根包溢出时仍可声明更多分段。旧实现
从公用 ready worker 同步等余包。现实现认证根包后保留同一读取额度，在余包尚未就绪时
使用现有有界兼容队列。首次余包读取沿用根包后的 no-progress 截止和原硬截止，后续只由
验证通过的成员推进。真正内联一包和认证分段分别保持原续跑路径。

Waf 普通编译 119.965 s。9 个传输用例、1 个真实双 Provider ONNX 小模型用例通过，
共 1,343 条断言。两个新用例扣住实际溢出余包，验证单个 ready worker 能继续处理任务、
在途额度仍生效、根包只取一次，以及取消排空后迟到 Data 不重复完成。

同配置安装版 Qwen CPU TP 双 Provider 四轮 96.458 s，独立模型参考、128 token、
前缀 64/128/192/256、checkpoint 认证及 11 个进程非强制退出全部通过。计时阶段每端
有 224 次认证分段续跑。从预热到结束，`tensor.inlineRootFallbacks` 两端均为零，
确认该负载可沿已就绪路径进入共享应用执行者。当前线程峰值仍各 9，亲和掩码 `0-5`。
boot `257de4ef0b154eeeae6f9f0e58f1585f`，DI SHA-256 为
`7be3c14ee66dd7ee23bed5fb081f93ed9dbe8372bbdf29475fae6e1fbf4279b3`，回执前缀为
`p256-inline-fallback-`。

`build-ASAN-UBSAN/` 重建 184.453 s，DI 库链接 ASan 和 UBSan。同构建树上复跑内联
回退、取消、认证分段与排空等 7 项，共 1,237 条断言通过。日志为
`/tmp/ndnsf-spec259-warmup/t003-inline-fallback-asan-{build,tests}.log`。

### 张量就绪处理复用应用线程

认证生成路径把根包和 manifest 成员的就绪处理提交给原有的
`ProviderRoleWorker`。队列有界，关闭后拒绝新任务并排空已接纳任务。等待额外
网包的兼容路径仍用原有等待队列。首读失败时，协调器在 Core 调用线程等待已启动
的运行器准备退出，再释放其借用的调用上下文。

同一配置的安装版 MiniNDN Qwen3-0.6B INT4 CPU TP 1:1 诊断，预热后四轮
共生成 128 token，前缀为 64/128/192/256。checkpoint 认证和独立未切分模型
的输出及状态进展检查通过，11 个进程均以零状态非强制退出。两端实际执行
7,744 / 7,616 个共享队列任务、各 224 次认证分段续跑，内联根包回退均为零。

| 诊断顺序 | 内联分段回退 | 共享应用执行者 | 计时线程峰值 |
|---|---:|---:|---|
| 回退 → 共享应用 | 96.458 s | 65.348 s | 基线 9 / 9，候选 8 / 8 |
| 共享应用 → 回退 | 95.487 s | 181.287 s | 基线 9 / 9，候选 8 / 8 |

两端共享 `0-5`，峰值各 8 仍未达到线程预算。参考检查未逐元素比较 Provider KV。
四次均通过独立参考，前缀一致，各 11 个进程正常退出。首个共享应用候选 boot
`8c63502941924dc68ff62c6dc78e1a15`，安装 DI SHA-256 为
`df95f2af09f182e0ceb398f43716bf3e672c2822be64701f0e45ca730ae1abc3`，
回执、原始线程采样、独立参考及安装制品摘要使用 `p256-application-ready-` 前缀。

候选两端 request 范围内的进程 CPU 分别为 38.334 / 44.215 s，上一候选为
41.799 / 48.536 s。采样端 `role-runtime-worker-wait` 覆盖 58.621 s，
内部包含运算和依赖等待；同一端 ORT 13.965 s、张量发布 3.654 s、128 次流事件接纳
0.093 s。解除同步协调是线程预算改造，不能把该等待区间直接计为可消除延迟。
两端 8 个线程各有 5 个在计时采样窗内仅累计约 0–10 ms CPU。下一批依据
调用归属和实际关闭条件合并等待及控制工作，避免根据静态线程名删去低频执行者。

反向复跑逐项核对九份制品摘要与两份原始 receipt 完全一致，候选共享队列任务仍为
7,744 / 7,616。每次配对两端共 14,336 个同名解码 partial。下表的远端可用
包含传输、接收、应用队列、组装及验证，接纳是随后把已就绪输入交给 role 的边界。

| 诊断 | 发布完至远端可用 P50 / P95 | 远端可用至 role 接纳 P50 / P95 |
|---|---:|---:|
| 回退首跑 | 3.943 / 16.151 ms | 0.331 / 1.950 ms |
| 共享应用首跑 | 2.798 / 4.652 ms | 0.185 / 0.330 ms |
| 共享应用复跑 | 13.979 / 40.116 ms | 0.259 / 0.453 ms |
| 回退复跑 | 3.867 / 15.909 ms | 0.348 / 2.052 ms |

共享应用候选复跑的等待主要增加在张量可用之前。不能从该聚合区间区分网络、应用
队列等待或组装，当前无法确认稳定墙钟收益。按计划补齐读就绪、任务入队与开始边界
后再做无 trace 配对。两份复跑 boot 分别为 `2c5a0870c60e43eba20bbd9b763a06fb`
和 `fd7fba8d99f84a44991340d6b1040fc8`。回执前缀为
`p256-application-ready-repeat-` 及 `p256-inline-fallback-repeat-`。
回退复跑首次在候选制品装配前失败，随后按原九项摘要重建只读挂载。计时启动后，
采样器遇到尚无 `proof` 的 actor 记录退出，改为跳过未就绪记录重新采样。
基线复跑线程峰值仅用接续的 75 个计时采样，首次基线仍保留完整采样。

普通 Waf 构建首次在新增用例的 chrono 字面量上失败。改为显式 duration 后编译
和暂存安装成功。`prefetch-transport`、`native-sampling`、`di-core-assignment`
共 12 个用例、1,410 条断言通过。覆盖同一应用线程推进任务、容量、取消排空和
首读失败后的准备收尾。日志使用
`/tmp/ndnsf-spec259-warmup/t003-application-ready-` 前缀。
小型 ONNX 双 Provider 用例覆盖普通分配入口。共享队列的 C++ 集成用例经过真实签名
分段和应用执行者，认证生成整链的安装版实跑仍使用 Qwen INT4。

ASan/UBSan 增量构建 476.056 s。确认 DI 库链接两个 sanitizer，聚焦传输和运行时
共 9 个用例、1,235 条断言通过。该轮只验证 DI 变更和对应选择器。日志为
`/tmp/ndnsf-spec259-warmup/t003-application-ready-asan-{build,tests}.log`。

独立只读复核 `/root/review259_segmented` 基于 `24e5f1183` 的工作树变更，
覆盖本批 DI 及测试。对应机制在 `origin/KVCache@8027f6c6b` 没有可直接移植的
共享应用续跑实现。复核范围及验证入口如下。

| 范围 | 核对点 | 结果 |
|---|---|---|
| 生产入口 | `NativeProviderHandler::makeNetworkIo` 所在生成分支及 `NativeEpochCoordinator` 的准备、输入与退出顺序 | 覆盖 |
| 实现及 wire | `ProviderRoleWorker::dependencyReadySubmitter`、`PrefetchQueue::dispatch`；原根包和认证成员校验继续执行 | 覆盖 |
| 测试与独立参考 | `prefetch-transport`、`native-sampling`、`di-core-assignment` 和安装版 `multiturn-oracle` | 覆盖 |
| 构建安装 | 复用原 Waf DI/原生程序目标及两类测试目标，候选私有安装附九项制品摘要 | 覆盖 |
| 兼容与证据 | 内联溢出走原有等待队列；固定输入、独立停止回执和实际队列计数 | 覆盖 |

本批已验证安装版连续生成、就绪队列实际执行及线程峰值。T003 仍开放，先切分候选
发布到可用的等待并复测，然后处理 Core 调用所有权及协调完成。继续核对取消、
关闭及迟到结果后再扩大样本。

### 应用线程接手就绪任务的等待

在 `PrefetchQueue::dispatch` 记录接到就绪通知、提交前和执行者开始的单调时间，
按根包与已认证成员区分。通知到提交包含队列锁等待；提交到开始包含提交动作、任务
排队及执行者调度。若注册发生在 Core 已经可读之后，本观测从通知进入 DI 时起算。
同一候选的八项其他制品摘要与上一共享队列候选一致，只换 DI 库
`53929484ac06caa26719c93f9ae9b05fbba7fb1b03c5bb16277c7883e769627b`。

原配置的安装版 MiniNDN 四轮为 **190.789 s**，128 个 token、前缀 64/128/192/256
及 checkpoint 通过独立参考，各 11 个进程非强制零状态退出。计时峰值各 8，实际
亲和仍共享 `0-5`。八条 Provider request 的统计均完整，每条用 59–64 个计数键。

| Provider / 阶段 | 任务数 | 通知至提交累计 | 提交至执行累计 | 单次提交至执行最大值 |
|---|---:|---:|---:|---:|
| 0 根包 | 7,520 | 20.494 ms | 68.686 s | 73.273 ms |
| 1 根包 | 7,392 | 17.408 ms | 68.372 s | 77.729 ms |
| 0 成员 | 224 | 0.252 ms | 1.408 s | 41.365 ms |
| 1 成员 | 224 | 0.265 ms | 1.461 s | 44.659 ms |

14,336 个同名解码 partial 从发布完成到远端可用 P50 / P95 为 15.591 / 41.889 ms，
可用到 role 接纳为 0.240 / 0.399 ms。根包任务从提交到开始平均约 9.1 / 9.2 ms，
明显大于通知后取得提交锁的开销。队列等待可重叠，累计值不可从墙钟直接扣除；现有
统计也未区分真正卡住当前 step 的包和提前预取的包。最重 CPU 的两个 Provider 线程
在计时采样中分别累计约 7.1 / 7.4 s Linux runnable 等待，调度与应用队列等待
可能重叠。下一批核对当前 step 所等的数据和提前预取的队列顺序，再验证优先处理。

boot `f3e36b45a5104435abda3d03ba1614a8`，回执前缀 `p256-ready-handoff-`。
本批独立复核 `/root/review259_segmented` 以 `24e5f1183` 工作树为基线，
核对真实生成入口、双阶段锁可见性和排空、原 wire 和授权、两种执行者的签名分段
fixture、原 Waf 注册及兼容队列。首次静态检查发现独立执行者 fixture 缺统计 owner，
修正后复审通过。Waf 增量 32.786 s，`prefetch-transport` 4 个用例和 2,359 条断言通过。
日志为 `/tmp/ndnsf-spec259-warmup/t003-ready-handoff-{build,tests}.log`。本批
完成该诊断出口，未满足性能及 vCPU 验收。

### 当前 step 的需求与就绪队列顺序

在 `24e5f1183` 工作树把同一读取的本地需求状态传到共享就绪队列。SUM 先标记当前
step 的全部远端输入，再按原顺序取值及挂起。八步前瞻本身只发读，角色达到对应 step
后才标记。根包和成员共用单次读取的需求状态。现有取消、授权、截止时间和最大在途额度
继续生效。统计记录应用处理开始时已标记的任务，覆盖已出队到开始这段期间新标记的任务。

单 worker 的反例在任务已入队后标记当前需求。FIFO Waf 构建 270.428 s；
`ProviderRoleWorkerServesCurrentStepThenOlderPrefetch` 原先产生 `1,2,3,4`，
与预期 `2,1,3,4` 不同，失败边界为首两项。改为至多一次越过后，下一次取原队首。
多个 Worker 共用队列锁与这一上界。优先候选五项静态复核通过，普通 Waf 构建
266.398 s，`native-sampling` 3 项 21 断言和 `prefetch-transport` 6 项 2,414
断言通过，覆盖排队后需求变化、容量、排空、签名清单及兼容回退。Waf 暂存安装
2.324 s，核对 SDK 头与重建的 DI 库、Provider、Requester 及 oracle。

同配置顺序运行 FIFO、当前 step 优先。两次均独立预热，128 个 token 与四轮前缀
64/128/192/256 通过独立参考，11 个进程均正常非强制退出。配置 SHA-256 为
`3c9cfe5082ad762a780116bf4991b18596441b36263a9ffe873884ddc7d0ae65`。
Core、Controller、Repo、Authority 和 assembly worker 的安装摘要相同，DI 库、
Requester、Provider 与 oracle 随本次构建重建并逐项核对。

| 同配置诊断 | 四轮暖态 | Provider 线程峰值 | 已标记根包平均等待，P0 / P1 | 远端发布至张量可用 P50 / P95 |
|---|---:|---:|---:|---:|
| FIFO | 106.712 s | 8 / 8 | 3.651 / 3.518 ms | 3.504 / 28.903 ms |
| 当前 step 优先 | 160.905 s | 8 / 8 | 7.286 / 7.270 ms | 12.639 / 41.520 ms |

两份候选各自配对 14,336 个同名解码 partial。远端张量可用至接纳的 P50 为
0.199 / 0.216 ms。两端根包任务中 98% 以上在处理开始时已经标为当前需求；
该口径不能把它们在入队时的状态或被越过次数反推出来。受控反例证实了出队次序，
单次实跑未取得墙钟或已标记任务等待收益。保留此候选作为诊断，下一项在冻结队列
顺序后验证[有效 Data 补发](../contracts/code-design.md#由有效-data-驱动-tp-预取补发)，
直接观察在途 Interest、预取的发出时点与关键 slot 等待。

两次 boot 分别是 `ee3a1cb0461b4aea800fc1a32e95719a` 和
`65e4b05fa368442d94cccf75302ae21b`。回执前缀为 `p256-step-demand-fifo-` 与
`p256-step-demand-priority-`。代表两组的 DI SHA-256 分别是
`8dd58035ab16032e22b34f53e7f867c2992536c03e9ad3b8fa55f8cb343dc2cb` 和
`ec30bfeea1008344df464f06ba921fc5834c7b7c23dc2fa7bd7d6fdda36a6fa5`。

### 接纳有效贡献后再补预取

生产 `runSealedSteps` 候选为每 Producer 保留一个未来读。当前 step 的必需读先启动。
贡献通过传输校验、lineage、当前性和 slot 去重后，才为它的 Producer 补第一项尚未
开始的未来读。已开始的首项仍占额度，即使 Data 已提前到达。此改动保留队列排序、对象内
拥塞窗口、第一条 Interest 屏障、原截止与取消。统计里的 bootstrap/refill 是提交数，
实际发包和接收从部署统计核对。

本批只读复核以 `24e5f1183` 工作树为基线，沿生产入口、Producer 读取额度与
跨挂起作用域、鉴权和 wire、实际 C++ fixture、Waf 及旧路径检查。按复核意见加强
受控用例，先交付 A，扣住 B 让当前 SUM 无法结束，确认下一项 A 已提出。提前交付
它仍保持三次读，释放 B 后才由下一步的接纳补第四次。缺 lineage 的负例保持两次。
`native-sampling` 4 个用例 33 条断言通过，`prefetch-transport` 6 个用例
1,664 条断言通过，包含分段续发、增长、拥塞标记、丢包及取消。Waf 构建 34.074 s，
加强后 fixture 增量构建 30.710 s，Waf 暂存安装 2.233 s。

同配置依次运行八步前瞻对照和单额度补发候选，队列排序相同，均独立预热。
九项安装制品仅 DI 动态库摘要不同，配置 SHA-256 为
`3c9cfe5082ad762a780116bf4991b18596441b36263a9ffe873884ddc7d0ae65`。
两次四轮共 128 个 token 与前缀 64/128/192/256 均通过独立参考，
11 个进程正常非强制退出，Provider 计时线程峰值均各为 8。

| 同配置诊断 | 四轮暖态 | 每端解码 partial 提交至可用的峰值重叠 | Producer 发布后才提交的读 | 发布至远端可用 P50 / P95 |
|---|---:|---:|---:|---:|
| 八步前瞻 | 140.256 s | 8 | 38 / 14,336 | 9.325 / 35.592 ms |
| 单额度补发 | 242.821 s | 1 | 3,785 / 14,336 | 24.727 / 56.661 ms |
| 双额度补发 | 69.955 s | 2 | 64 / 14,336 | 2.932 / 4.806 ms |
| 八步前瞻，双额度之后反向对照 | 170.077 s | 8 | 28 / 14,336 | 2.860 / 4.956 ms |

同名解码 partial 的提交中位数由发布前 112.418 ms 移到发布前 3.047 ms。
候选每端记录 132 个 bootstrap 提交、7,260 个接纳后补发提交。
峰值重叠是应用提交至最终张量可用的区间重叠，涵盖等待和本地处理，不能当作
Face 实发在途或 PIT 峰值。单额度使读取发起更晚，四轮墙钟变慢。

八步前瞻 boot `f7ecfcb878b245478b3e9eea5ab3ec3d`，补发 boot
`053edee249a44b84a057178f8cf97f3d`，回执前缀分别为
`p256-progress-prefetch-control-` 和 `p256-progress-prefetch-`。
候选 DI SHA-256 为 `712c2352c0038d4405f3c8a330c77c5b93871591079e23b46b3df3a1a937f2a6`。

双额度每 Producer 启动最多两项未来读取，之后每次有效接纳最多补一项。
只读复核核实已开始但提前完成的读占额度。受控夹具扣住 B 的当前贡献，验证 A 的当前
贡献先触发补发；缺 lineage 的 A 被拒绝，读取数不变。Waf 增量构建 35.080 s，
暂存安装 2.334 s。Worker 4 项共 35 条断言、分段传输 6 项共 1,664 条断言均通过。

双额度回执前缀 `p256-progress-prefetch-two-`，boot `b21a799395ad4291b56c9db98c5ac0f5`，
DI SHA-256 `23d83d37bf1aba2b024f2f85370fc1b4e74ba1169df78907d94e08e3eb143d8a`。
与八步对照九项制品中只有 DI 动态库不同。四轮累计时间为
19.034 / 36.096 / 52.516 / 69.955 s。四轮共 128 个 token、前缀 64/128/192/256
和 checkpoint 通过独立参考。11 个进程正常退出，计时线程峰值为每 Provider 8。
每端 264 项 bootstrap、7,128 项接纳后补发。已配对解码 partial 共 14,336 次 Interest，
零重传，提交中位时点为发布前 8.805 ms。

反向对照紧接双额度运行，前缀 `p256-progress-prefetch-two-control-`，boot
`2c086cd154ec42a582827fcc616e8c27`，复用原八步制品和配置，仍通过同一四轮 oracle、
checkpoint 认证及 11 个进程正常退出。线程峰值仍为每端 8。已有 14,351 次 Interest，
其中 15 次为重传；提交中位时点为发布前 44.466 ms。

反向八步首次提交至两 Provider 的 `ack-offer` 约 101.468 s，进入 role 为
102.159 / 102.171 s。双额度同边界约 0.031 s 及 0.730 / 0.737 s。首 token 到该轮
完结的耗时在双额度为 13.068–13.865 s，在反向八步为 13.209–14.021 s。四轮墙钟差
主要在首轮生成 ACK 之前。该区间尚未归因到具体环节，不能计入 TP 预取收益。
下一次诊断配对按 request ID 连现有 `REQUEST_PUBLISHED`、`REQUEST_RECEIVED`、
`REQUEST_DECRYPT_DONE`、`ACK_PUBLISHED` 与首 token。诊断 trace 与正式计时分开。
双额度可保留为降低读取峰值重叠的候选。当前无证据要求主动缩窗，CPU 配额、30 秒
目标及正式配对仍待完成。 [请求发布](../../../ndn-service-framework/ServiceUser.cpp#L7460) ·
[请求接收](../../../ndn-service-framework/ServiceProvider.cpp#L19804)

原八步对照的诊断复跑使用 `cluster up --warmup-first-turn --debug`，只给 `ServiceUser`
和 `ServiceProvider` 开 TRACE。boot `fb2b801c52374ca1b86324b2e20b1aaf`，回执前缀为
`p256-first-request-trace-control-`，九项安装摘要和配置摘要与反向对照相同。
首轮以 `REQUEST_PUBLISH_BEGIN` 为零点，按同一 request ID 配对。

| 跟踪点 | 自开始发布起 |
| --- | ---: |
| Request 发布完成 | 8.155 ms |
| P0 / P1 接收并校验发布 | 14.462 / 14.468 ms |
| P0 / P1 解密结束 | 30.447 / 30.447 ms |
| P0 / P1 发出 ACK | 31.807 / 31.823 ms |

复跑未重现 101 s 等待。先前四份无 TRACE 的回执中，三个首轮的提交至 ACK 生成均为
31–96 ms，反向对照为 101.468 s；各回执后续三轮均为 8–19 ms。已有证据把异常限制
在首轮提交至 Provider 开始构建 ACK，尚不足以区分发布、转发或接收前处理。
诊断轮在 68.024 s 内完成四轮，128 token、前缀、checkpoint 认证和 11 个进程的
正常退出均通过。TRACE 用时只记录诊断，正式配对继续使用无 TRACE 样本。

### 双额度候选的实际线程归属

同一双额度制品与配置另跑诊断，boot `6c36a4c6dcca4b3487c0d1f6e979d9a0`。
计时请求 ACK 已生成后采集 Provider-0 的 GDB 栈。8 个线程为一个 Face、一个
`ProviderRoleWorker`、一个 `NativeProviderTelemetryCollector`、一个 OpenABE
执行者、两个 Core handler worker、一个 ACK worker 和一个 fetch worker。
四个 `BoundedWorkerPool` 栈按条件变量归为 2/1/1，锁地址的相对偏移与同构建 Core 的
handler/ACK getter 及按关闭顺序的 fetch 成员偏移相符。该快照未出现 retained-read
worker 或独立的 KV 等待线程。等待时的线程归属不能单凭这一帧证明负载期间可移除。

诊断计时四轮 73.525 s，128 token、前缀、checkpoint 认证及 11 个正常退出均通过。
原始栈 `p256-current-thread-owner-provider-0.backtrace` 和运行回执使用同一 P-256 目录。
GDB 样本排除出性能比较。源上 `dispatchCollaborationExecutionAsync` 在 handler pool
上同步调用 DI，Core 的 collaboration 就绪回调也用该 pool。缩到一个 handler 可以
验证固定工作负载的可达性，还需在异步 owner 的验收中扣住依赖并验证取消与有界推进。

复用同一九项制品，诊断配置只把两个 Provider 的 `handler-threads` 从默认值改为 1。
`deployment-benchmark-handler-one.json`，配置 SHA-256
`db95b0af4a30768457e727b5cbd8fcec4e9b714b8c3a83f5e5c78fa3705e47f5`，
boot `ad324934aeb04ef2ad8badd1d4e13aed`，回执前缀 `p256-handler-one-`。
实际 Provider argv 均含 `--handler-threads 1`。预热后 68.349 s 完成四轮，128 token、
前缀 64/128/192/256、checkpoint 认证和 11 个进程正常退出均通过。两端样本线程峰值
均为 7，仍共享 `0-5` 掩码，部署声明各 1 vCPU，因此未通过资源预算。当前工作负载
在单 Core handler 容量下可以完成。这份回执未覆盖并发请求、等待取消或同机多 role。
异步调用 owner 应先验证这些边界，再合并 Core handler、ACK 和其他应用任务。

### 角色完成与 KV 结算复用已有 worker

复核 `origin/KVCache@8027f6c6b` 的 Runtime 与协调器后，沿现有模型结果、候选 KV、
提交与回滚实现新增 `submitRole`。本地 plan 与 V3 role 提交上的作用域拥有返回结果，
退出先触发取消，再等角色和仍借用调用上下文的网络预取排空。成功结果在产生该结果的
worker 完成 KV 结算。依赖或准入失败走同一回滚逻辑；每项结果只结算一次。
独立只读复核发现旧有状态 future 的析构等待和网络预取的独立生命周期。修订后保留旧
公开接口的调用线程与析构行为，并在采用新接口的网络路径同时取消和排空预取。

Waf 主构建用时 293.573 s，复核后 drain 增量重建 53.313 s，暂存安装 2.186 s。
`native-sampling` 5 项 50 条断言，`conversation-session-runner` 4 项 873 条，
`di-logits-dtype` 3 项 595 条，`di-core-assignment` 两个实际 D2B handler 49 条，
`tp-tests` 三项 1,345 条均通过。真实模型资产用例首次以缺少资产绑定退出，旧暂存清单
也缺失两个大文件。随后使用当前 MiniNDN 独立参考使用的缓存下 SEALED 清单，通过项目
验证器核对后复跑，完整模型用例 1,205 条断言通过。回执前缀 `t003-role-finalization-`。

连续生成 `runNativeEpochCoordinator` 仍以同步接口推进。当前验证覆盖可复用的 role
结算，以及已有同步和异步调用契约。协调器的 role、首读、反馈完成还需接入 Core 的
有界 invocation owner，之后才能合并调用线程与确认 vCPU 预算。

暂存候选用单 handler 配置 `db95b0af4a30768457e727b5cbd8fcec4e9b714b8c3a83f5e5c78fa3705e47f5`
重跑。boot `55e6af916ca44177b043779542d56fb5`，回执 `p256-role-finalization-`，
DI SHA-256 `f58d1dc1646955be0e5ce4204cbfac34aa3302e71d61b52282591c64119ed8f0`。
同配置旧候选与本候选的 DI 库、Requester、Provider 和 oracle 摘要不同，其余五项相同。
本次四轮 189.837 s，128 token 和前缀 64/128/192/256 通过独立参考，checkpoint 为
VERIFIED，11 个进程正常退出，两端线程峰值各 7。

相对前一个同配置的 68.349 s 样本，按需根包任务平均队列等待从约 0.83 ms 增至
9.206 / 9.150 ms，发布至远端可用的 P50 / P95 从 2.951 / 4.806 ms 增至
15.226 / 43.666 ms。两端 KV 结算自占 CPU 仍分别约 0.065 / 0.067 s，ORT 调用包络
自占 CPU 约 7.991 / 12.951 s，未随墙钟成比例增加。此差异属于运行样本的队列与等待
变化。

随即用相同配置和旧九项制品复跑，boot `07e2ec19ffe7441fb12159755b68ca14`，
回执 `p256-role-finalization-control-`。旧制品用时 188.045 s，按需根包任务均值
9.240 / 9.145 ms，发布至远端可用 P50 / P95 为 15.162 / 43.961 ms。新旧均完成
四轮独立参考、checkpoint 认证和 11 个进程正常退出，线程峰值各 7。两者墙钟相差约
0.95%。这对相邻样本把较长队列等待复现于旧制品。该诊断不能用作 30 秒或 vCPU 验收。

动态检查针对并发退出时的借用生命周期和 KV 回滚。复用 `build-ASAN-UBSAN/`，
GCC 9.4.0、`ld.bfd`、`libasan.so.5` 与 `libubsan.so.1`，源码为 `24e5f1183` 加本批
工作树增量。输出沿用 `t003-role-finalization-asan-*`。每个二进制限时 120 s，正常、
拒绝与退出条件由 C++ 测试断言，保持泄漏检测开启。

| 动态 selector | 应观察的结果 |
| --- | --- |
| `ProviderRoleWorkerFinalizesRoleResultOnTheExistingWorker`、`ProviderRoleWorkerBoundsAndDrainsReadyDependencies` | 成功与 runner 抛错均只结算一次，worker 归属正确；有界依赖队列排空。 |
| `Spec216StateCompletionUsesCallerAndPreservesAsyncReadiness`、`Spec216CallerCompletionRollsBackStagedCandidate` | 保留两个公开调用契约；承担结算的 worker 发布结果时 KV 已提交；提交前拒绝时回滚、无残余候选或 pin。 |
| `ProductionNativeHandlersRunD2bRequestToFinalResponse`、`ProductionNativeHandlersRunStreamedD2bRequestToFinalResponse` | 实际本地与网络 handler 向 Requester 完成请求，相关作用域正常退出。 |

ASan/UBSan 构建 260.077 s。首次启动三个二进制均在执行 selector 前以 139 退出。
`t003-role-finalization-asan-entry.backtrace` 将首个故障定位在 `ndn-cxx` 启动时触发的
Boost 静态初始化。修订启动方式，用 `LD_PRELOAD=$(gcc -print-file-name=libasan.so)`
让当前编译器的 ASan runtime 先加载，保留 `detect_leaks=1:halt_on_error=1` 和 UBSan
失败退出。相同六个 selector 共 111 条断言通过，退出码均为 0，无 sanitizer 报告。
初次启动日志与复跑的 `*-runtime-first.log` 均保留。六个具名 selector 为
`DYNAMIC_PASS`。跨 Core invocation 的迟到通知、取消与并发重注册仍属后续验收。

### Core 协作完成保留注册代际与终态

沿 `dispatchCollaborationExecutionAsync` 查到两个实际 Selection 入口共用的回调。旧代码
由 handler 返回后向 Face 投递 `EXECUTION_DONE`，投递后关闭再注册时仍可覆盖状态，
也会把 `RESPONSE_PUBLISHED` 或 `PROVIDER_REQUEST_EXPIRED` 退回 `EXECUTION_DONE`。
参考 `origin/KVCache@8027f6c6b` 的 scoped 关闭与同步 dispatch，当前在完成回调重新
取得短期 Provider 借用并核对注册身份。已有终态保留其状态和最终结果，补执行完成时间。
普通完成先写记录并快照观察者，释放借用后在同一 Face 回合通知。独立复核发现多投递
一轮会重排观察顺序，修订后复核通过。当前仍由同步 handler 返回触发完成。

`CollaborationCompletionRespectsRegistrationAndTerminalState` 用前一份安装的 Core
运行时，终态、换代及完成时间共 4 条断言失败（退出 201）。当前 Waf 构建 224.674 s，
暂存安装 2.294 s。注册、排空和两项新完成回归共 20 项 240 条断言通过；实际 D2B、
两 Provider 连续生成和第三事件后取消四项 103 条断言通过。回执前缀
`t003-core-completion-`。

同一 `handler-threads=1` 配置 `db95b0af4a30768457e727b5cbd8fcec4e9b714b8c3a83f5e5c78fa3705e47f5`
运行暂存 Core 和 DI。boot `818d699d4fb14bdb8acfb9f42383cfbb`，回执前缀
`p256-core-completion-`。Core SHA-256 `ff6de8511019fbe791c3869c21fa38a1c705caa3cca1c6c5fd96f55ffbd791b9`，
DI SHA-256 `411c1fa3a46feb2200f2e112e1c148be9ea36bfd8d61b7e0eaeb27530c5b967c`。
四轮 187.214 s，128 token、前缀 64/128/192/256、checkpoint 验证和 11 个进程正常
退出均通过。每端峰值 7 线程，根包应用队列均值 9.207 / 9.334 ms。本轮是正确性复测。

动态检查风险为 Face 回调重入、关闭后引用生命周期和丢弃旧完成通知。复用 GCC 9.4.0
的 `build-ASAN-UBSAN/`，同一 `24e5f1183` 工作树增量，GCC ASan runtime 优先加载，
泄漏检测开启。`async-ack-lifecycle` 限时 120 s，选择三项 `CollaborationCompletion*`
和 `Spec182RegistrationCloseAfterProviderDestruction`。预期旧完成不能推进终态或新注册，
观察者顺序与 Face 完成顺序一致，且能在通知内销毁 Provider，销毁后的注册收尾正常退出。

补充重入销毁夹具后，普通 Waf 用 17.424 s 重建测试程序。三项完成回归重跑共 48 条
断言，新增重入销毁项的 7 条全部通过。ASan/UBSan 构建 220.858 s，四项具名回归共
60 条断言通过，退出码为 0，泄漏检测开启且无 sanitizer 报告。回执为
`t003-core-completion-asan-{callbacks,registration}.log`。本组在四项范围内取得
`DYNAMIC_PASS`。连续生成的调用等待仍由原同步 handler 承担。

### 连续生成的 Worker 结算与三核绑核诊断

在 `24e5f1183` 工作树上把连续生成的 role 和会话租约交由现有 worker 结算，保留
Coordinator 的 token 事件、反馈与延后 KV 提交顺序。Waf 目标
`native-sampling,di-logits-dtype,conversation-session-runner,di-core-assignment,DI_NativeRequester,di-native-provider,multiturn-oracle`
增量构建 257.176 s，四组聚焦检查共 24 项、1846 条断言通过。回执前缀
`t003-epoch-worker-settlement-`，从同次安装制品出发运行原 P-256 配置。

boot `527d5a59ed4246238eacbb770eaa6c66`，回执前缀 `p256-epoch-worker-settlement-`，
DI SHA-256 `034cfa0a6d8ffc85b39266727eb82aca4239bf08dc324894153ff913ba3bd5d6`。
四轮累计时间 18.508 / 35.002 / 52.382 / 69.102 s，128 token、前缀 64/128/192/256、
checkpoint 认证及 11 进程正常退出通过。两端各 7 线程，共享宿主六核。14,336 个已
配对根包的发布至就绪 P50/P95 为 2.928/5.234 ms，当前依赖队列均值 0.854/0.860 ms。
这是同配置正确性诊断，性能归因留给正式交替配对。

用完全相同的九项安装制品再跑 CPU 核预算检查。两个 Provider 的 `resources.cpus`
由 1 改为 3，启动时使用
`cluster up --config deployment-benchmark-handler-one-cores3.json --timeout 900 --warmup-first-turn --cpu-placement p256-cores3-placement.json`。
配置及掩码文件 SHA-256 为 `ea8832d02d4cd8292b1ebdb1a28c4e673c7da3927b646ec3aac19030843c1181`
和 `4a7536174dd82176f6f46451ea11349344eef39eff1498c91efafc173c09ffc9`，均在同一
P-256 运行目录。辅助进程沿用宿主掩码。每端 230 个样本的 Provider 实际掩码始终为
`0–2` / `3–5`，峰值仍各 7 线程。绑核通过，三核线程上限未通过。
既有 CPU 掩码校验的 Python 聚焦用例通过，覆盖不可用、重复和无归属的 CPU 映射。

boot `48983164b2934aeb9491d989a0c894b8`，回执前缀 `p256-cores3-`。预热 57.006 s，
四轮累计 44.808 / 87.922 / 128.262 / 171.812 s。128 token 全部通过独立参考，
前缀 64/128/192/256，checkpoint 为 `VERIFIED`，11 个进程正常退出。根包等待均值
8.359 / 7.869 ms，发布至就绪 P50/P95 13.163/37.832 ms。本次同时修改了 Provider
配置额度及掩码，且没有交替重复。记录为诊断，不用于计算绑核效果或正式布局对比。

首读通知沿已存在的物理 Interest 和拒绝路径接入。协调器查看同一 epoch 的全部首读；
前一条未启动时仍能看到后续失败。保留截止、取消优先，并在失败时先取消、排空预取，
再释放借用。独立复核后统一混合读路径，缺通知的读取沿用原有截止检查唤醒。
Waf 增量构建 273.009 s，暂存安装 2.941 s。协调器回归 16 项 / 334 条断言，含后一路
先失败且未生成事件、反馈或提交 KV。真实分段传输回归 4 项 / 94 条断言，覆盖首读与完整
结果分别完成、验证错误和取消。回执前缀 `t003-first-read-events-`。

同一三核配置和掩码复跑首读通知候选。boot `96574dd08ed34dc5b14b7f8cbef14e1e`，
回执前缀 `p256-cores3-first-read-events-`。九个安装制品中更新 DI 库、Requester、
Provider 和 oracle。DI SHA-256
`7863110d0b13d940801b341e1e1bcb835c7831bf5178216edbeac9781caa9adf`。
预热 55.689 s，四轮累计 45.909 / 90.026 / 137.460 / 187.046 s。128 token、
前缀 64/128/192/256、checkpoint 认证和 11 个正常退出均通过。每端 243 个样本，
掩码始终为 `0–2` / `3–5`，峰值各 7 线程。14,336 个依赖的发布至就绪 P50/P95
为 14.812/43.844 ms，根包等待均值 9.705/9.432 ms。本次验证首读改动的安装路径，
异步调用 owner、三核线程预算和正式性能配对仍待完成。

### ACK worker 采样与线程预算

上一组相同负载的三核回执中，每端前三个线程共用 CPU 42.55 / 47.86 s，其余每个
线程低于 0.04 s。缓存遥测改由已存在的 ACK worker 按需采样，安装流程先采样再
注册。此改动验证常驻线程预算。上一组三核样本的 ORT 自占 CPU 为 8.154 / 13.256 s，
领取根包工作前的排队和已发布 Data 传递仍是耗时归因的重点。

只读审查发现短截止可能把完整读预算截断后覆盖缓存，另有旧容量快照可能后完成并
覆盖新快照。现用完整读预算判断是否采样，并在采集前领取刷新序号。安装前复核两条
反例后，普通 Waf 用 112.318 s 构建，暂存安装 2.645 s。遥测与 readiness 聚焦
7 项 / 38,902 条断言通过，Core 异步 ACK 5 项 / 30 条断言通过。首次 Core 命令的
选择器缺套件前缀，枚举测试后改为 `Spec182Registration/Spec194AsyncAck*`。回执
前缀 `t003-telemetry-ack-worker-`。

同一 MiniNDN 三核配置和工作负载重测，boot `2c930f387f354a55a00a449d4a74a4a7`，
回执前缀 `p256-cores3-telemetry-ack-worker-`。九项安装制品只有 DI 库和 Provider
程序摘要变化。DI SHA-256
`666a4d70e762960f380004c4ce6c62cc0fef0bce23eb9b8e394fb201ab22f1de`。
预热 63.676 s，每端均有五份成功 V3 offer，四轮累计
50.396 / 100.381 / 149.199 / 198.651 s。128 token、前缀 64/128/192/256 和
checkpoint 认证通过，11 个进程均正常退出。Provider 掩码始终为 `0–2` / `3–5`，
共 264 / 263 个样本，两端线程峰值都由 7 降至 6。三核线程预算仍超出。
根包排队均值 10.728 / 10.384 ms，发布至就绪 P50/P95 16.395/45.106 ms。
本次验证线程回收与 CPU 路径正确性，正式性能配对仍待完成。

### 应用事件的 Face 提交与超时竞争

核对 `origin/KVCache@8027f6c6b` 及当前 `24e5f1183` 工作树。旧代码的五秒
等待到期会令应用事件报告失败，但没有撤回已排队的 Face 提交。Core 继续采用同一
发布入口，在首次写 IMS 前领取提交权。调用方先耗尽 Face 等待或协议剩余时间时，
Face 不再插入或发出迟到应用事件。Face 先领取提交权时由真实结果结算。保留已经
结算的 End 路径，以及被该 End 计入的已接纳应用事件。发起投递和执行 Face 提交各自
短借用 Provider，保留清理回调同样按有效 owner 执行。

只读核对后，测试 handler 按值持有结果承诺。负例在写 IMS 前扣住真实 Face，
待应用发布返回失败后放行，断言原名未保留，无 SVS 发出且用户没有收到应用事件。
首轮构建 230.053 s，具名负例 1 项 / 13 条断言通过。复核 Completed 路径兼容后，
Waf 增量构建 94.914 s，`Spec175InvocationStream/NormalStream*` 12 项 /
138 条断言通过，覆盖超时、End、取消、精确重取与顺序。回执前缀
`t003-stream-face-claim-`，安装 2.249 s。

以同一三核掩码和 Qwen3-0.6B INT4 TP 负载复跑，boot
`ffbf238c96864654b6153e102e5eb959`，回执前缀 `p256-cores3-stream-face-claim-`。
九项安装制品中更换 Core、DI 和 Provider，Core SHA-256
`8abbcde3b8ce867f752561ec3fa506e4faf54f3441d270d092076e0afc631767`。
预热 59.109 s，四轮累计 46.709 / 96.884 / 144.693 / 193.543 s。128 token、
前缀 64/128/192/256、checkpoint 验证和 11 个非强制退出均通过。两端各 253
个采样，掩码 `0–2` / `3–5`，线程峰值各 6。根包任务均值 10.493 / 9.523 ms，
14,336 个对象的发布至就绪 P50/P95 为 16.030/44.547 ms。此轮验证改动后的生产
发布链；完整异步调用、线程预算和正式性能配对仍待完成。

### Core 协作调用的挂起与续跑

在 `24e5f1183` 工作树对照 `origin/KVCache@8027f6c6b` 的实际派发入口。新增
`CollaborationContext::defer`，让 handler 返回后仍保留调用上下文与注册计数；
一次性回调只弱引用该调用。同一调用的续跑在当前步骤退出后由原有有界 handler
池执行，出队重新检查截止和调用权限。注册关闭时旧回调失效，截止时正在运行的
步骤仍保有计数至退出。到期结算复用原生命周期，Response 和流终态由原所有者
处理；已提交的 End 和已完成的 selection 保留。

只读复核沿注册、派发、完成和 Face 回调检查。修订了延迟 Face 定时器与出队截止
的竞争、运行期间的到期和观察者重入。Waf 清单
`async-ack-lifecycle,DI_NativeRequester,di-native-provider,multiturn-oracle`
构建 220.231 s，最终增量 94.254 s，暂存安装 2.277 s。Core 用例
`CollaborationDeferred*,CollaborationCompletion*` 共 6 项 / 100 条断言通过。
覆盖单 worker 已挂起时仍服务另一请求、内联通知入队、重复续跑、关闭后换注册、
无通知到期、排队和运行到期以及原 Face 完成观察顺序。回执前缀
`t003-collaboration-defer-`。DI 连续生成入口仍使用同步 handler。

同一三核 MiniNDN 配置验证改动后的同步生产入口，boot
`06434d160e1e4b028e63e3877e77ae79`，回执前缀 `p256-cores3-collaboration-defer-`。
九项安装制品中更换 Core、DI、Provider、Requester 和 oracle。Core SHA-256
`2ee4a7674d3763703924aa788ad09e1285d7699cc8af6465535e17198ccd5097`。
预热 58.096 s，四轮累计 46.562 / 92.273 / 136.871 / 182.342 s。128 token、
前缀 64/128/192/256、checkpoint 验证和 11 个非强制退出均通过。每端 243 个
采样，掩码为 `0–2` / `3–5`，线程峰值各 6。真实运行覆盖同步入口兼容；
挂起与续跑由上述 Core 用例直接覆盖。连续生成接入和正式性能配对待完成。
随后 `Spec231ScopedDrain` 7 项 / 81 条断言通过，覆盖既有普通 handler、
准备期取包和关闭后的排空接口，回执为 `t003-collaboration-defer-scoped-drain.log`。

### 连续生成协调器的 role 结算边界

对照 `origin/KVCache@8027f6c6b` 及当前 `24e5f1183` 工作树，在同一
协调循环中把提交和消费 role 结果拆开。Worker 在候选 KV 暂存或回滚、promise
可读后发通知。未就绪的 `advance` 返回，其余输入、checkpoint 和发布路径复用
原逻辑。同步入口仍在边界之间等待。作用域计时按实际调用线程分段，放弃未消费
role 的协调执行者先取消并等待 role 与借用的读取排空。已失败的协调器不可重进。

只读复核发现通知可以内联发生或晚于 future 就绪，并找到异常后重入风险。修订了
通知生命周期约束和失败退役。Waf 构建 260.359 s，暂存安装 2.623 s。
`NativeEpochCoordinator*,ProviderRoleWorkerFinalizesRoleResultOnTheExistingWorker`
17 项 / 358 条断言通过。事件驱动用例逐轮消费可读结果并核对 KV 谱系；扣住 runner
的用例验证未就绪时交回线程，结算后到期导致回滚、无事件及重入拒绝。Worker 用例
分别检查成功与失败的就绪通知。回执前缀 `t003-epoch-advance-`。生产 DI handler
仍通过同步入口，挂起后的 Context 与 lease 归属需沿真实 handler 接通。

安装候选用相同三核 MiniNDN 配置复跑，boot `6cebc012f6fe47d5b38a693c0b95b9b5`，
回执前缀 `p256-cores3-epoch-advance-`。九项安装制品中更新 DI 库、Provider、
Requester 和 oracle，Core 摘要相同。DI SHA-256
`356f9ddb566e9ed4b4f44471d9e22e4e0cb0d70dba866c0363ee4a9b9fa3debb`。
预热 58.888 s，四轮累计 48.086 / 92.651 / 137.872 / 183.986 s。128 个 token、
前缀 64/128/192/256、checkpoint 认证与 11 个正常退出通过。每端 246 个样本，
Provider 掩码始终为 `0–2` / `3–5`，峰值各 6 线程。该实跑覆盖新协调器在
现有同步入口的回归，挂起接入和正式性能配对仍待完成。

Provider CPU 配额校验沿 `cluster up --cpu-placement` 在启动前执行。加载现有单
Provider、PP 1:1、TP 1:1 配置后，以每端 3 个 CPU 验证 `0–2` 和 `3–5` 映射，
三种布局均接纳，分别删去一端映射中的一个 CPU 后均拒绝。部署虚拟环境中执行
`python -m pytest -q tests/python/test_ndnsf_di_deployment_config.py`，951 项通过。
这轮验证配置检查，单 Provider 和 PP 的三核实跑留给同候选性能配对。

### Core 挂起工作排空

复核 `origin/KVCache@8027f6c6b5e9` 的协作派发路径，未找到可移植的挂起租约。
当前候选用 `CollaborationContext::retainDeferredWork` 保留 Context 和注册调用计数。
关闭与到期先封住续跑。正常、异常和到期结算在执行步骤和外部工作都退出后转交 Face。
复核后将续跑提交异常也纳入同一结算路径。DI 仍须由宿主保留 Provider 与 runtime，
并在关闭时排空。Core 租约覆盖注册和 Context，实际 DI handler 尚未迁移。

`scripts/build-safe.sh build -j4 --targets=async-ack-lifecycle` 首轮用时 203.808 s，
补齐提交异常后的增量构建用时 89.993 s。最终 Core SHA-256
`6c8b7669b9542f18ba7915e20b80a06a276bcfe317a6d6c7bee6f7c89f9af3ac`。
`async-ack-lifecycle --run_test='CollaborationDeferred*,CollaborationCompletion*'`
通过 7 项、139 条断言。`--run_test=Spec231ScopedDrain` 通过 7 项、81 条断言。
新增用例在持有租约时分别触发关闭、到期和正常完成，核对续跑、登记排空及最终通知。

### DI 请求终态和续跑状态的拆分

基线 `24e5f118387e` 加前序工作树候选。以 `origin/KVCache@8027f6c6b5e9` 核对原
同步协调调用，保留状态暂存、COMMIT/FINALIZE、最终响应及执行租约清理顺序。
`NativeProviderInvocation` 持有请求统计和执行租约。生成结果先完成会话交接，再走
单次执行共用的角色结算。交接回滚及状态发布持有各自所需标识。当前仍由同步 handler
调用，生产续跑和 I/O 排空所有权待接通。

构建 `tp-tests,async-ack-lifecycle,ndnsf-distributed-inference,DI_NativeRequester,di-native-provider,multiturn-oracle`
时先定位提取后的 C++ 捕获错误，修正后增量用时 52.438 s，暂存安装用时 2.370 s。
`async-ack-lifecycle` 选中 14 项 / 220 条断言全过，重建的 `native-sampling` 选中
17 项 / 358 条全过。首次全量 TP 因缺 canonical 模型绑定而中止资产用例。用
`Experiments/prepare-model-assets.py --recipe qwen3-0.6b-int4 --asset-root
~/.cache/ndnsf-di/model-assets/qwen3-0.6b-int4-v1 --offline` 验证现有 SEALED 清单。
以 `NDNSF_TEST_CANONICAL_MODEL_DIR` 指向其 canonical 目录复跑，178/181 通过。

两项既有 TP 夹具缺少真实验证器所需的来源层号或密封 step 声明，补齐后各原用例
通过，共 32 条断言。一次修补最先命中相似夹具，定向失败后改到正确位置。
余下 `TwoWorkersRunAllLayersAndSampleAToken` 在 C8 元素误差比较超出约
`2.54e-5` 和 `7.29e-7`，与先前基线一致，保留原阈值和失败。

同三核配置通过 `cluster up --warmup-first-turn --cpu-placement` 跑安装候选。
boot `1e5f1fef3cc3439c842a6be299704a79`，回执前缀 `p256-cores3-provider-completion-`。
DI SHA-256 `4f7e53b1f6fb43da9e6ccdf3b3340925a1f68831893be82cd1661f17655c9647`，
配置回执 SHA-256 `e58124820f2c8f714944076565c169e4c9e2187a3671f2fa6d16022a341f9802`。
预热 64.322 s，计时四轮 195.339 s。128 个 token 通过独立原生 ONNX 参考，提交前缀
64/128/192/256，checkpoint 为 `VERIFIED`，11 个进程均正常退出。两 Provider 各采
261 组，掩码为 `0–2` 和 `3–5`，每端线程峰值仍为 6。这次运行覆盖同步生产路径
的终态拆分，续跑接入、三核线程上限和正式配对仍待完成。

### 原生 Provider 的 role 续跑

原生可执行程序在已有的关闭登记、维持 Face 和排空宿主的路径内启用续跑。提交每个
role 前预分配一个 handler 队列位置，计入原容量。结果结算回调将任务移回该队列。
续跑资格已关闭时，由同一执行者丢弃任务并排空借用 Context 的工作。阶段和统计只在
请求真正结算或排空后完成，瞬时控制步骤和状态提交顺序沿用前一候选。

第一轮 `scripts/build-safe.sh build -j4` 的原生和回归目标用时 505.360 s。
`async-ack-lifecycle` 选中 15 项 / 231 条，通过登记已关闭且普通队列塞满时的
预留任务排空。 `native-sampling` 选中 17 项 / 358 条。复核补齐最后一个预留任务
在关闭期间对所有 worker 的唤醒。独立双 worker 探针验证该任务排空后两个 worker 均退出。

修正关闭唤醒后的 Waf 构建用时 485.984 s，最终二进制重复通过上述两组，共 32 项 /
589 条。预热 boot `77474750be164cb88fc01f34421e8628` 在核对到共享队列布局变更
涉及初次暂存沿用的旧辅助程序后主动结束，10 个进程正常退出。补建 Controller、Repo、
Artifact Authority 和装配 Worker 的目标闭包用时 17.525 s，终版从同一构建树暂存
九个实验制品。中断的预热排除出性能数据。终版退出后清除未被挂载或引用的初次安装
暂存，回收 390,103,040 B，保留安装日志和运行回执。

终版暂存安装 2.404 s，boot `6bb0508218ae403ebe38fb1155f70a6a`，回执前缀
`p256-cores3-native-resumption-final-`。Core SHA-256
`8eceda369c235b5539be8cde76e5ad220dd4a594391e370c0ebee10da8ff430b`，DI SHA-256
`bc93ab30b1bedbb3fc5b70634bbdc139386bf2e62cb6cef17580ccfcac8577da`，配置回执仍为
`e58124820f2c8f714944076565c169e4c9e2187a3671f2fa6d16022a341f9802`。预热
56.087 s，计时四轮 190.058 s。独立 ONNX 参考逐轮校验 128 个 token，通过前缀
64/128/192/256 和 checkpoint 认证。11 组进程正常退出。

八份计时 Provider 统计均接纳完成，各有 34 次 `provider-generation-continuation`
阶段调用，含首次推进。同步 `role-runtime-worker-wait` 调用均为零。这证明安装版
两 rank 实际使用续跑。每端 246 组线程样本，掩码仍为 `0–2` 和 `3–5`，峰值各 6。
上一同步候选为 195.339 s，两次诊断不足以估算稳定收益。输入准备和发布等待仍留在
当前阶段，线程上限、30 秒验收与正式配对仍待完成。

### 下一轮反馈输入通知

对照 `origin/KVCache@8027f6c6b5e9` 的同步 `completeInputPrefetch`。仍按封存顺序
消费输入，前一槽未就绪时保留 role 和已验收输入，登记一次结果通知并交还 handler。
续步由 Core 调用计时器持有，读取只弱引用通知。关闭时先退役调用，再由同一 handler
回收续步和排空 I/O。设置期间权限过期时保留本地清理，拒绝过期调用的失败响应。

同版九个实验制品编译用时 268.801 s，暂存安装用时 45.115 s，含权限检查补丁带来
的增量重编。`async-ack-lifecycle` 选中 16 项 / 239 条，验证关闭后无需等待输入通知
即可回收，晚到通知无效。`native-sampling` 选中 17 项 / 379 条，验证真实协调器
在反馈结果延迟期间不启动下一轮计算，就绪后继续生成。

boot `5477a03a5637416dacb0d8bc945594b0`，回执前缀 `p256-cores3-notified-input-`。
Core SHA-256 `0bb12f80768454913ec2208e076dbc08245dc2faa10d7f03048a134938cfa666`，
DI SHA-256 `0fa09e3d765d59ae0382a6fddef0342917eaf026082ad4184613ed5b2d3fa35a`，
沿用上一轮配置和 CPU 掩码。预热 65.121 s，计时四轮 201.818 s。128 个 token
通过独立 ONNX 参考，前缀 64/128/192/256、checkpoint 认证和 11 个进程正常退出。

非采样端计时四轮的输入挂起次数分别为 32、32、32、31，采样端均为零。
非采样端 `epoch-input-wait` 的 handler 独占墙钟累计从上一样本的 6.056 s
变为 0.667 ms。两端每端 267 组采样，峰值仍各 6 线程。四轮墙钟比上一样本长
11.760 s，保留为诊断样本。首轮取包、首读屏障、发布等待、正式配对和三核线程预算待完成。

### 异步 ACK 复用 handler worker

上一安装版的计时回执中，采样端 128 次首读屏障累计约 0.2 ms。先减少实际常驻
线程，保持首读屏障及事件顺序。对照 `origin/KVCache@8027f6c6b5e9` 的专用 ACK
提交，`ack-threads: 0` 允许异步 ACK 复用 handler worker，正值仍用专用池。遥测
随原 ACK 路径执行，截止、取消及 Face 提交不变。专用池深度读数不用于推断共享
队列的等待。

Waf 增量构建九个实验制品用时 108.180 s，暂存安装 2.362 s。Core ACK 回归
5 项 / 33 条，涵盖共享 worker 身份和关闭后的迟到完成；调用生命周期回归
16 项 / 239 条。部署虚拟环境中的 `tests/python/test_ndnsf_di_deployment_config.py`
951 项通过。隔离安装的 Ops wheel SHA-256
`89873004458a196d7573cf0e73c2fde468edcd4fd4369fcf8e40fe1de93248eb`，
以实际 console entry point 核对异步 ACK 参数从已安装配置到原生命令的传递。

沿用上一轮模型、拓扑、输入和 CPU 掩码，只在两端配置设置 `ack-threads: 0`。
boot `0d8703c6c1de4cba8738499a07ac7955`，回执前缀 `p256-cores3-shared-ack-`，
配置回执 SHA-256 `e232a607ac01295fb8e6c1709e076e1f5c78bc4650898826ec4da1be61fd86e1`，
Core SHA-256 `573a8f345d5dbd7e9ee32075c8cac36ae6bfbe3f2285ed2fa69922bee552e47f`，
DI SHA-256 `0fa09e3d765d59ae0382a6fddef0342917eaf026082ad4184613ed5b2d3fa35a`。
预热 60.180 s，计时四轮 200.035 s。独立 ONNX 参考验证 128 个 token，提交前缀
64/128/192/256，checkpoint 认证和 11 项非强制退出通过。

两个 Provider 实际以零专用 ACK worker 启动。采样各 261 / 260 组，掩码为
`0–2` / `3–5`，线程峰值各由 6 降至 5。非采样端仍按输入通知挂起，四轮
次数 32/32/30/32。上一专用 ACK 样本为 201.818 s，当前仍缺正式性能配对。
保留隔离安装的 Ops 和原 wheel，清除闲置 pytest 暂存 301,465,600 B。

该次正常计时的四轮中，两端共匹配 14,336 条解码 `TENSOR_PARTIAL` 的同名发收。
输出就绪至开始发布、发布、发布结束至远端 ready、ready 至接纳的中位数分别为
0.118、0.867、16.430、0.552 ms。发布结束至远端 ready 的 P95 为 45.116 ms。
448 条预填充依赖在该边界的 P50/P95 为 53.658/116.831 ms。两端按需根包任务从提交
至应用 worker 开始的平均排队为 11.210/10.002 ms。分布统计中的并行等待会重叠，保留
同名匹配以归因远端 ready，后续优先测量收到根包时 worker 是在执行计算、处理其它已
就绪任务还是等待 CPU 调度。

### 三核 Provider 常驻线程定位

用相同安装制品和配置启动诊断 boot `292e014d51e94da8b7aac5c6561fb3d7`，对
Provider-0 抓取一次线程栈。五个常驻线程分别执行 Face、DI role/ORT、Core 应用
handler、Core 协作取包和 OpenABE。同配置正常运行的线程计数在两端均达 5。当前
NAC-ABE checkout `5ed23e6` 的 `OpenAbeExecutor` 将初始化和调用放在一个线程，以
满足 RELIC 的线程归属要求。应保留这项归属约束和独立的 Face I/O，继续定位取包池的
首个入队调用，并检查 DI role 与 handler 是否能复用执行者且避免同步自等。

诊断的回执前缀为 `p256-cores3-fetch-owner-`。独立参考、checkpoint 和 11 个进程的
清理通过。捕获线程栈期间暂停过进程，这次墙钟不用于布局或候选的性能对比。

### 每 Provider 三核的布局对照

复用异步 ACK 共享 handler 的安装候选。单 Provider 用 `0–2`，PP 和 TP 的两端分别用
`0–2`、`3–5`。各端声明 `resources.cpus: 3`，通过安装版 `cluster up --cpu-placement`
绑定，ORT 算子内线程数均为 1。三种配置采用 RSA 数据签名、同一拓扑和源模型、同样的
四轮 32 输入 / 32 输出 token。按计时 Requester 启动至四轮完成统计，另记预热。
本节用于跨布局对照。SC-003 的七组同布局候选配对仍需独立完成。

将每端三核配置接入准备入口后，用本地 Qwen3-0.6B INT4 资产和现有安装制品调用
`prepare-native-deployment.py --provider-cpus 3 --benchmark-turns …`，分别生成内置
有线单 Provider、PP、TP 的部署配置。三组均通过安装版部署检查。生成的 Provider
额度分别为 `[3]`、`[3,3]`、`[3,3]`，非 Provider actor 仍各声明 1 CPU，四轮输入均保留。
回执目录为 `/var/lib/spec259-t002/provider-cpu-config-{full,pp,tp}`。这是配置生成验证，
下表的实际绑核和计时来自之前运行的同额度配置。准备和部署 Python 回归共 989 项通过。

现在显式绑核的推理启动会拒绝缺失的受管 Provider 映射。用三种已生成配置核对 `[0,1,2]`
和 `[3,4,5]`。TP 少写第二端时，`cluster up --cpu-placement` 在启动前以退出码 2 报
`CPU placement is missing Providers: provider-1`。更新后准备与部署的 989 项回归全部通过。

| 布局 | 实际 Provider 亲和 | 预热 | 四轮 | 吞吐 | 核验 |
| --- | --- | --- | --- | --- | --- |
| 单 Provider | `0–2` | 182.439 s | 23.565 s | 5.432 token/s | 四轮 128 token、前缀 64/128/192/256 与 checkpoint 通过，10 个进程非强制退出 |
| PP 14/14 层 | `0–2`、`3–5` | 148.609 s | 26.943 s | 4.751 token/s | 四轮 128 token、前缀 64/128/192/256 与 checkpoint 通过，11 个进程非强制退出 |
| TP 1:1 | `0–2`、`3–5` | 284.486 s | 204.214 s | 0.627 token/s | 四轮 128 token、前缀 64/128/192/256 与 checkpoint 通过，11 个进程非强制退出 |

单 Provider 的 boot 为 `5cea6df7c3a442009bf1190f8fd99047`，配置 SHA-256 为
`08a7024397a2b68b0be15706ae31b3b54c7c188f2f2fdf0c53afde681de9ae4c`。206 组
线程样本的峰值为 6。回执在 `/var/lib/spec259-t002/t003-wired32-full-20261202/`，
前缀 `p256-cores3-matched-rsa-newstate-`。旧 Repo 索引指向已经清理的包文件，
首次在 Repo 启动前置检查失败。只换 Repo 时旧准备状态仍引用旧发布，取包超时。
使用配套的独立 Repo、部署状态和模型准备状态，重新发布后再预热和计时。

PP 的 boot 为 `f425f321c01a499c8cb47f66f4f335f2`，配置 SHA-256 为
`83460c0769fbd37a5389908c4b8a2264a890409218fe5142a1c03a4b8661cc73`。两端各
176 组线程采样，峰值各为 6。回执在 `/var/lib/spec259-t002/t003-wired32-pp-20261202/`，
前缀与单 Provider 相同。两次安装制品的九项摘要与独立参考源摘要一致。清理完整关闭的
单 Provider、PP 本轮可重取的 Provider 缓存，独占分配合计 4,975,263,744 B。保留发布
Repo、模型准备状态、原始统计、oracle 和关闭回执。

TP 的 boot 为 `90130fed5df64633af04c354281cc2a1`，配置 SHA-256 为
`f665c47f00bfaf23a45dd0e2569781bc17ffcd82194ceeb5a75b2d86344fcae8`。两端采样
488/487 组，峰值各为 6。计时阶段两端各有 203 组记录为 5 线程，Provider-0 另有
1 组为 6 线程。三种布局的九项安装制品摘要和独立参考源摘要一致。TP 回执根为
`/var/lib/spec259-t002/t003-wired32-rsa-20261202/`，前缀同上。TP 的四轮时间是单
Provider 的 8.67 倍、PP 的 7.58 倍。14,336 条同名解码依赖在发布结束至远端 ready
的 P50/P95 为 16.794/44.676 ms。每端按需根包任务的平均排队为 11.134/10.252 ms。
当前三核线程峰值和 TP 30 秒目标均未达到。
三种布局均完成 oracle 和关闭确认后，回收本轮可重取的 Provider 缓存共 8,851,251,200 B
独占分配。保留发布 Repo、模型准备状态和完整验证回执。

### 根包完成执行者的三核诊断

上一三核 RSA 样本中，两端各 7,168 条解码 `TENSOR_PARTIAL` 读取均只发出一个
Interest，重试为零。计时区间的 `/proc/<pid>/task/<tid>/schedstat` 显示两端 role
线程分别累计约 8.20/8.32 s 的 runnable 排队。同期按需根包在应用执行者上的累计
排队为 82.30/75.78 s，任务间可重叠。这组数据把检查范围收窄到完成任务的调度路径。

复核 `origin/KVCache@8027f6c6b5e9` 未找到应用根包完成执行器的对应实现。临时将
`NativeProviderHandler` 的跨 Provider 生成路径接到现有独立单 ready worker，保留
`PrefetchQueue` 的验证、准入、取消和排空逻辑。这个对照同时改变了完成任务与 role
计算的并发方式，以及 ready 队列的优先顺序。独立只读审查后构建用时 56.125 s，
暂存安装 2.643 s。`prefetch-transport` 的排队、读注册和分段交接三项通过，共 1,135
条断言。该行源码在隔离候选安装后恢复。

沿用 `p256-cores3-shared-ack-` 的 ECDSA 配置、warmup、四轮输入和 CPU 掩码，九项
安装制品中只有 DI 库摘要变化，新摘要为
`3a6cb5c0ea2f0dc51601aacd5f483922298b74457c6d67291f8e627ec8b367ce`。新 boot
`9b3cc2d5c3ed4d6f8c1ad6af4fd02673`，回执前缀 `p256-cores3-independent-ready-`。

| 观测 | 与 role 共用执行者 | 独立单 ready worker |
| --- | ---: | ---: |
| 预热 | 60.180 s | 39.645 s |
| 暖态四轮 | 200.035 s | 100.208 s |
| 全部根包任务平均排队（Provider-0 / Provider-1） | 11.023 / 10.002 ms | 0.059 / 0.060 ms |
| 解码 partial 发布结束至远端 ready（P50 / P95） | 16.430 / 45.116 ms | 4.344 / 17.240 ms |
| 计时阶段稳定线程数（每端） | 5 | 6 |

本次独立参考核对 128 个输出 token、前缀 64/128/192/256 和 checkpoint，11 个进程
非强制退出。下一候选需要让现有 Core 执行者接手这类已就绪的短任务，同时保持 Face
只做 I/O，并检查取消、关停和兼容 I/O 等待能否共存。30 秒、三核线程预算和正式配对
仍需验证。

关闭后按恢复的源码重建常规 Waf 制品，用时 51.038 s。DI 库与该对照基线的暂存库逐字节
一致。回收诊断候选暂存目录 427,388,928 B，保留九项制品摘要、原始统计、oracle 和关闭
回执。

### Core 取包池接手已就绪依赖

跨 Provider 生成由 `NativeProviderHandler` 将已就绪根包完成任务提交到 Core 的
`CollaborationContext::makeDependencyCompletionSubmitter`。该提交短借 Provider owner，
复用现有有界取包队列，允许空池启动一个 worker。已有 worker 时这条路径不触发扩容。
长期等待的兼容读取继续走原独立队列。Provider 关闭先封住 owner，取包池在销毁前排空。
对照 `origin/KVCache@8027f6c6b5e9`，原 Core 取包池已存在，旧版 DI 没有这个就绪
完成提交口。

独立只读复核后用 Waf 统一构建耗时 497.863 s，暂存安装 2.706 s。`prefetch-transport`
五项 / 2,417 条断言通过，包含真实 Core 提交口在成员缺失时继续执行其他任务，以及取消
后迟到成员只结算一次。ACK 五项 / 33 条和 Core 调用及排空十六项 / 239 条通过。竞争的
同步分配或 scope key 读取还需单独压力验证。

使用相同 ECDSA P256 配置和三个一组的显式 CPU 掩码。boot
`b32c0b69f22a4666a9d319c27fa83a7b`，前缀 `p256-cores3-core-fetch-ready-`，配置 SHA-256
`e232a607ac01295fb8e6c1709e076e1f5c78bc4650898826ec4da1be61fd86e1`。Core/DI 库摘要为
`8548737bf900a8cc15912b92c23fece3ae112a91e1687ace62d6f11630f28ac1` 和
`28d414ad53499dbc3816fb6059556f6f22eba614d53a32889b5ea1a76b5718f5`。安装候选和九项
制品摘要保留于本轮暂存与回执目录。

预热 38.854 s，四轮 98.167 s，吞吐 1.304 token/s。独立 ONNX 参考核验 128 个 token、
四轮前缀 64/128/192/256 和 checkpoint，11 个进程非强制退出。两端分别采样 139/138 组，
掩码为 `0–2` / `3–5`，峰值各为 5。两端各 98 组计时样本均为 5 个进程线程。

| 四轮观测 | role 共用执行者 | Core 取包池 |
| --- | ---: | ---: |
| 根包任务平均排队（两端） | 11.023 / 10.002 ms | 0.063 / 0.059 ms |
| 14,336 条解码 partial 发布结束至远端 ready（P50 / P95） | 16.430 / 45.116 ms | 4.204 / 17.436 ms |
| 上述区间并集（解码） | 162.380 s | 59.736 s |
| 发布结束至远端 ready 区间并集（448 条预填充依赖） | 16.696 s | 10.267 s |

并集消除了同类发收的重叠，仍可能与其他计算阶段重叠。接下来在剩余区间内分别核对首个
Interest 的发送、Face 收到 Data、验证完成和重组可用的时间。此轮通过正确性和清理核验，
30 s、三核线程预算、饱和场景和正式配对仍待完成。

### Core 共享完成路径的收发分解

使用同一安装制品、模型、ECDSA 签名和 `0–2` / `3–5` 亲和，
用 `cluster up --timing --debug --warmup-first-turn --cpu-placement` 打开 Core Provider
TRACE 和控制计时。第一个诊断 boot `7f1f80c9e1964a74b5b474ad965d7129`
使用了错误的接口简称，随后又触发旧证据目录的 `STORAGE_BUDGET_EXCEEDED`，保留失败
和清理回执。第二次使用实际接口 `provider0-eth0`、`provider1-eth0`，把部署状态和日志
放到独立目录并复用原 Repo 和缓存。boot `3addf9b77a854f2790a51c8684c93a36`，回执前缀
`p256-cores3-wire-fresh-`。四轮 92.052 s，独立参考、checkpoint 和 11 个非强制退出
通过。此轮开启跟踪，仅用于归因。

在计时 Requester 启动后，用 `tcpdump -p -s 1016 -B 4096 -c 50000 --time-stamp-precision=nano`
捕获两个 Provider 的 UDP 6363 首片和 IPv4 后续分片。每端捕获 50,000
帧，内核丢弃为零，前后时钟偏移差为 0 ns。首轮 3,584 条解码 partial 中有 3,580 条同名
Data 连到两端抓包与 Core 时间戳。缺失或歧义的 Data 3 条，Core 时间戳 1 条。按实际
线上的 `/MANIFEST` 根名和 IPv4 标识配对。3,550 条的 Interest 在发布返回前已到生产端。

| 区间 | P50 ms | P95 ms |
| --- | ---: | ---: |
| 生产端收到 Interest 相对发布返回 | −7.039 | −3.860 |
| `Face::put` 返回至生产接口首片 | 0.549 | 10.762 |
| 生产接口首片至末片 | 0.064 | 0.580 |
| 生产接口末片至接收接口首片 | 0.575 | 9.861 |
| 接收接口首片至末片 | 0.065 | 0.905 |
| 接收接口末片至 Core 回调 | 0.159 | 0.650 |
| 回调至验证完成 | 0.391 | 0.589 |
| 验证完成至张量 ready | 0.504 | 0.750 |
| 张量 ready 至 role 接纳 | 0.650 | 2.557 |

各段分位数分别计算。`Face::put` 返回前异步发送已经开始的 3 条样本保留在带符号统计
中。在当前负载，发送后至生产接口及两 Provider 接口间的长尾仍需分解。两次诊断的四个
Provider TRACE 日志均在退出后压缩为 `.log.zst`，解压校验 SHA-256 后回收明文，日志文件
总大小缩小 677,314,241 B。保留抓包、运行配置和完整验证回执。

### 只固定 Router NFD 的对照

关闭跟踪，继续用同一组制品、ECDSA、四轮负载及 Provider 亲和。两次运行的独立参考源和
九项安装制品摘要一致。配置仅使用独立的状态和输出目录，并通过 `cluster up --cpu-placement`
在第二次对照加入 `"nfd.router": [2]`。CPU 2 也属于 Provider-0 的三核组。其他 NFD
和辅助进程继承原亲和设置。

| Router NFD 亲和 | 预热 s | 暖态四轮 s | 发布结束至远端 ready P50 / P95 ms | 解码区间并集 s |
| --- | ---: | ---: | ---: | ---: |
| 继承宿主亲和 | 36.328 | 96.117 | 3.961 / 16.704 | 56.430 |
| 固定 CPU 2 | 37.195 | 100.256 | 4.341 / 18.819 | 62.041 |

boot `30e5ff7b8d5e45fa9074b1cabd20374c` 和 `94cbce1b77c34aa39895acedb3f8de0f`
分别使用 `p256-cores3-router-shared-` 和 `p256-cores3-router-pinned-` 回执。两次均核验
了 128 个 token、四轮前缀、checkpoint 和 11 个非强制退出。Provider 掩码为 `0–2` /
`3–5`，线程峰值均为 5。固定 CPU 2 的一次对照多用 4.139 s（4.3%）。保留 Router
默认亲和。此对照测量 Router 与 Provider-0 共用 CPU 2 时的效果。

### Face 与 NFD 的调度优先级对照

沿已安装 `di-native-provider` 的 `face.processEvents()` 和 ndn-cxx `Face::put` 检查，发送由
主线程事件循环接手，Provider 使用本地 Unix socket 连接 NFD。各组关闭跟踪，保留同一
安装制品、ECDSA、四轮输入和 `0–2` / `3–5` Provider 掩码。控制组保持 `nice 0`；
Face 组只将两端 Provider 主线程设为 `nice -5`，NFD 组只将四个 NFD 主线程设为
`nice -5`。通过已记录 PID 和实际可执行文件核实执行者，并在计时 Requester 启动后
约 17 ms / 20 ms 调整 Face / NFD 组的优先级。各组采样的 Provider 工作线程都为 `nice 0`。

| 调度权重 | 暖态四轮 s | 解码 partial 发布结束至远端 ready P50 / P95 ms | 解码区间并集 s | Face 可运行排队累计（两端） s |
| --- | ---: | ---: | ---: | ---: |
| 默认 | 98.961 | 4.173 / 17.314 | 59.556 | 4.728 / 4.207 |
| 提高 Face 主线程权重 | 99.606 | 4.098 / 17.944 | 59.969 | 1.072 / 1.143 |
| 提高 NFD 主线程权重 | 97.500 | 4.138 / 17.323 | 59.073 | 5.018 / 4.708 |

控制组、Face 组、NFD 组的 boot 分别为 `282be44f12c94ef69ef93db4f486cb50`、
`2e55c68b51604251afc1c30838a5bbec`、`225adf80de0e48c8b6d48df3ee829b18`，回执前缀为
`p256-cores3-io-control-`、`p256-cores3-io-face-`、`p256-cores3-io-nfd-`。控制组采样脚本
最初使用了 Python 3.8 不支持的 `Path.readlink`，回执保留了错误。计时过程中用
`os.readlink` 复核了原有 `nice 0`，进程自然结束后用同一隔离安装 oracle 校验数据。
三组均独立验证 128 个 token、四轮前缀和 checkpoint，11 项退出非强制。两端峰值均为
5 线程。优先级改动随隔离进程退出释放。

提高 Face 权重减少了操作系统可运行排队，四轮耗时和逐包余量接近控制组。提高 NFD
权重的单次样本缩短约 1.5%，观测仍在约 98 s。保留原优先级，后续将发送端内部、
转发和既有角色执行资源拆分验证。

### Core 依赖完成队列饱和回归

在认证分段的真实 Core 提交口已有用例中，先占住取包 worker，再提交任务直到同一有界
队列拒绝。队列满时仍只有一个 worker，已接纳的任务保持排队。解除占用后全部排空，
同一个测试继续验证真实清单传输。取消变体保留迟到成员只结算一次的断言。只读复核了
同一池的身份以及异常退出时 promise 的释放路径。Waf 构建 `prefetch-transport`
23.189 s。认证分段、共享 Core worker、显式共享 pool 和取消排空共五项、2,424 条
断言通过。该用例验证 ready 完成队列有界，实际同步 assignment、scope key 与 ready
任务争用仍待单独覆盖。

### 三核 Core 共享池下的单额度对照

用当前 Core 取包池路径复测旧单额度结论。隔离候选仅把
`GENERATION_PREFETCH_PER_PRODUCER` 从 2 调成 1。此额度作用于每个生成角色和 epoch
内的 Producer 读取前瞻。当前 step 的必需输入、签名校验、lineage、取消和截止沿原路径。
只读复核后 Waf 构建 36.464 s，隔离安装 3.428 s。18 项协调器、取消及角色工作队列
检查共 384 条断言通过。固定断言双额度的补发用例由恢复后的正式构建验证。

控制为 `p256-cores3-io-control-`，隔离候选为 `p256-cores3-one-future-read-`。两组共用
ECDSA、四轮负载、独立参考源和每端三核的掩码。运行状态及证据目录隔离。九项制品
中仅 DI 库摘要变化，隔离候选摘要为
`bca17bd276eed57e6f0ff67cb4d96b8c1b9d98060110783790856909b634e8a4`。

| 指标 | 双额度 | 单额度 |
| --- | ---: | ---: |
| 预热 | 36.649 s | 57.903 s |
| 暖态四轮 | 98.961 s | 184.808 s |
| 每端 bootstrap / 接纳后补发 | 264 / 7,128 | 132 / 7,260 |
| 每端提交至 ready 的解码读取峰值重叠 | 2 | 1 |
| 发布返回后才提交的解码读取 | 95 / 14,336 | 2,187 / 14,336 |
| 解码发布结束至远端 ready P50 / P95 | 4.172 / 17.314 ms | 14.169 / 42.815 ms |

提交时间来自应用读取记录。峰值为应用提交至张量 ready 的区间重叠。隔离候选 boot
`45db65ffd190483caa6b70036792b082`，128 个 token、四轮前缀及 checkpoint 通过独立
参考，11 个进程非强制退出。两端峰值均为 5 线程。保留双额度，后续优化各已到达
Interest 对应的发送与转发延迟。

恢复双额度并重新构建用时 21.996 s，DI 库与正常 Core 取包池候选逐字节一致。双额度
补发用例在恢复后的制品上通过 14 条断言。退出和校验完成后回收隔离候选的可再建暂存
427,401,216 B，保留原始统计、artifact 摘要、oracle 和关闭回执。

### Core 完成任务与缺对象的 admission 同时推进

扩展 `ConcurrentMissingInputsDoNotBlockIndependentCoreRead`。该测试经真实
`startInputAdmission` 启动两个缺对象的读取与一个能完成的独立读取，再经
`makeDependencyCompletionSubmitter` 提交 ready 任务。在两个读取仍未结算时，独立
admission 和 ready 任务均须完成。随后取消两个缺读，检查两项都以 `Cancelled` 收尾，
独立结果仍有效。该夹具的 acquisition 预算设为 2 s，使检查发生在主动取消之前。其余
场景沿用各自预算。

同一批构建后的 `input-admission` 四项、33 条断言通过，覆盖混合推进、有限输入、Face
线程等待约束和取消时的凭据失效。这个结果覆盖挂起的通用 admission 与 ready 工作共存，
同步 assignment 与 scope key 任务占住 Core worker 时的排队仍待实测。

### Provider 链路整形对三核 TP 的影响

同一 Core 取包池候选、同一 P-256 四轮工作负载、同一 ECDSA 和同一参考源。三组均用
已安装 CLI 的 `cluster check`、`cluster up --timeout 900 --warmup-first-turn --cpu-placement
<placement.json>`、`cluster down --timeout 60`。Provider-0 绑 CPU `0–2`，Provider-1
绑 `3–5`。各端实测峰值均为 5 线程。请求端到 Router 的双向 2 ms 延迟、各端 1 Gbit/s
HTB 限速、应用制品摘要、默认调度权重均一致。仅改变两条 Provider 链路的 NetEm 延迟
配置，并用运行中六个接口的 `tc -s -j qdisc` 和 `tc class` 回读。

| Provider 链路 | boot ID | 预热（s） | 暖态四轮（s） | 解码发布完成到远端 ready P50 / P95（ms） | 等待区间并集（s） |
| --- | --- | ---: | ---: | ---: | ---: |
| 正式拓扑，配置 0.1 ms，回读 99 µs | `c3262b76ef554a2291eecf2df7098950` | 37.017 | 98.484 | 4.112 / 16.982 | 58.568 |
| 保留 NetEm，延迟设为 0 ms | `fb26bfea9ee1425eaef63d80a20d89a8` | 26.699 | 56.407 | 1.157 / 2.742 | 17.431 |
| 省略延迟项，未挂 NetEm | `708d1ab1379b4c8fb1fd0df46f9a9cbf` | 26.849 | 55.642 | 1.149 / 2.505 | 17.188 |

每组匹配 14,336 条解码依赖。正式组和零延迟组的 54 条 NFD 路由命令完全一致。省略
延迟项时，MiniNDN 的默认链路代价使其中 30 条命令的 `cost` 数字改变，前缀、接口和
下一跳相同。个别解码读取在发送 API 返回之前已 ready，按零等待计入并集。三组的独立
`multiturn-oracle` 均通过 128 个 token、前缀 64/128/192/256
和 checkpoint 校验，11 个进程均正常退出。原始配置、制品摘要、qdisc、线程、oracle
和退出回执位于 `/var/lib/spec259-t002/t003-wired32-ecdsa-20261202/`，按
`p256-cores3-shape-{standard,zero-netem,no-netem}-` 定位，前两次的成功回读文件为
`*-qdisc-recheck.json`，零延迟组为 `*-qdisc.json`。

将 NetEm 延迟归零使本次四轮耗时减少 42.077 s。保留零延迟 NetEm 与直接移除的差值为
0.765 s。正式组与零延迟组，解码张量 ready 至发布完成的 P95 分别为 1.685 / 1.636 ms，
远端 ready 至接纳的 P95 分别为 2.256 / 1.965 ms。四轮 Provider 进程 CPU 时间分别为
37.488 / 42.993 s 和 35.117 / 40.331 s，按两端单独计量。这三个区间均没有跟随墙钟
同比缩短。三个配置各跑一次，证据将主要差值收窄到发布完成至远端 ready。内核定时、
排队和转发各自的贡献待查。固定正式拓扑评估应用改动，零延迟组仅用于归因。三组均
高于 30 s 且超过每端三线程预算。

### 双 rank 归约与 IP 分片

按轮次、解码 epoch、ATTN/MLP 和层号匹配两端的 7,168 个归约。每个归约分别取两端
最晚的输出 ready、发布返回、输入 ready 和接纳，再对同类区间取并集。这里衡量两端
都完成各边界的时间。上一节分别计算每条边。

| Provider 链路 | 输出 ready 至发布返回并集（s） | 发布返回至输入 ready 并集（s） | 输入 ready 至接纳并集（s） | 输出 ready 至接纳总并集（s） |
| --- | ---: | ---: | ---: | ---: |
| 0.1 ms，MTU 1500 | 8.096 | 47.738 | 5.464 | 61.298 |
| 0 ms，MTU 1500 | 8.294 | 10.034 | 4.657 | 22.970 |
| 0.1 ms，Provider 路径 MTU 9000 | 8.600 | 40.053 | 5.734 | 54.387 |

MTU 对照使用同一九项安装制品。用 `nsenter --target <NFD PID> --net ip link set dev
<interface> mtu 9000` 设置本次部署的两个 Provider 接口及对应的 Router 接口，核对实际
进程归属和命名空间。Requester 链路仍为 MTU 1500。六个接口的 NetEm 回读和 HTB 速率、
NFD 路由命令和 Provider 亲和与正常配置一致。初次回读脚本未处理 `tc` 的嵌套延迟字段，
在计时 Requester 启动前重新回读到四个 9000 端口。计时阶段 88 组 IPv4 计数中，两端
Provider 的 IP 分片与重组计数均为零。对照 boot `9cdf0c343d3b4347a847e3cc4db733ae`，
配置 SHA-256 `938070f601222cecc0d31cff4110b7e7dcde566e385cef89b44ea716d99be0e5`，回执前缀
`p256-cores3-mtu9000-`。预热 34.778 s，暖态四轮 88.618 s，独立参考、checkpoint 和
11 个进程非强制退出均通过。较标准样本快 9.866 s，仍有约 40 s 落在发布和输入 ready
之间。每种 MTU 此处各一组。正式拓扑沿用原 MTU。

### 内联发布只构造选中的批次

`NdnsfCollaborationDependencyIo` 沿 `origin/KVCache@8027f6c6b5e9` 已有的内联封装、
签名整批大小检查、回退和原件重放路径，改为按选中的表示构造批次。能内联时直接把
根包缓冲移交给发布批次，余段照原顺序发布。普通根包和全部分段的缓冲只在需要非内联
发布时构造。清单认证、签名、保护参数、名称、顺序及续读条件沿原路径。

Waf `-j4 --targets=ndnsf-distributed-inference,prefetch-transport,tp-tests` 构建 47.609 s，
暂存安装 2.700 s。内联单包、内联余段、实际签名后超限回退、取消、变更拒绝、原件重放
及磁盘回读共 11 项 / 1,324 条断言通过。三个 TP 用例在验证 SEALED 模型清单并绑定到
构建库后通过 44 条断言。第一次测试筛选未匹配用例，TP 首次缺少模型绑定。修正选择器
与调用环境后验证，未变更夹具或判据。

仅替换已安装候选的 DI 库，SHA-256
`9f132deb0f39c22012859f79ea6ee1ab52da99b6a6f5c412daa0b3c4e8b11598`。同一正式拓扑
回读全部接口 MTU 1500，保留签名、四轮输入和三核掩码。boot
`89b7e659ada6499eb67455f7389c64db`，配置 SHA-256
`3ef484adf1f9b306b61bb0d800f7e8a1bac6ae07f77d8e9a8e3c751b5c39c35d`，回执前缀
`p256-cores3-inline-buffer-`。预热 35.255 s，四轮 94.688 s，128 token、四轮前缀和
checkpoint 通过独立参考，11 个进程非强制退出，两端峰值各为 5 线程。解码 14,336
条 partial 读取无重传。两端最后输出 ready 至发布返回并集为 8.214 s，标准旧样本
为 8.096 s。总墙钟的单次差值主要落在远端 ready 之前，尚未测出减少缓冲构造对墙钟
的独立收益。

退出后按候选 DI 摘要核对隔离安装目录，回收本次生成的重复暂存制品 130,695,168 B，
保留候选 DI 库、构建与测试日志、模型输入和运行回执。

### 内联余包到齐后续跑

复核 `origin/KVCache@8027f6c6b5e9` 的 rolling batch，保留原 exact name、Producer
签名检查、根包绑定、分段承诺和 AEAD 验证。可内联的对象在实际发布时，可能把首段
嵌进根包，也可能因签名后的包超过上限而把全部分段分开发布。接收端完成根包检查后，
若余段可装进原首个批次额度，复用同一 exact batch 入口、no-progress 截止和完成通知，
保存根与取包句柄并交还现有 worker。余段到齐才入队，仍沿原路径重组并接纳。跨多个
预算批次的读取继续用滚动兼容路径。对象仍占同一读取槽，取消撤回该批次，迟到包不再
结算。技术边界及原有兼容路径见 [设计](../contracts/code-design.md#依赖完成后调度计算)。

Waf `-j4 --targets=ndnsf-distributed-inference,prefetch-transport` 构建 27.547 s，隔离安装
2.173 s。安装版正式配置只换 DI 库，SHA-256
`86514180dd69843f5bab79a47fb66266d55e46826f240d758ca7afa736602058`。boot
`325be4126ac04c0a9b7f98c149f72b67`，配置 SHA-256
`2ef721a40fb5801de258e33573efbbad7c14f0f2e908bd94af22153ae9f90a67`，回执前缀
`p256-cores3-async-members-`。预热 37.505 s，四轮 99.476 s，独立参考通过 128 token、
前缀 64/128/192/256 及 checkpoint，11 个进程正常退出。两端各采样 138 组，实测亲和
`0–2` / `3–5`，峰值各 5 线程。计时阶段两端的内联根包回退计数都为 0。这一行确认原
CPU TP 的生成仍可达。新分段路径由 Core 发布、取包、验证和接纳的集成夹具覆盖。最终
复跑 19 项 / 3,416 条断言，包含首段内嵌和实际签名后超限两种包布局。扣住一个成员
时，独立任务在同一 Core worker 上完成，读取槽未释放且兼容池未启动。取消后结果只
结算一次，恢复送达的成员不会再次推进。退出后回收重复暂存制品 130,686,976 B，保留
候选 DI 库、测试日志和运行回执。

### 内联余包跨窗口续跑

沿 `origin/KVCache@8027f6c6b5e9` 的 exact 批次和滚动字节额度，把读取光标、已收段、
承诺摘要和累计字节留在当前读取槽。每次只发下一批，收到完成通知后用同一执行者验证
并更新读状态。重组和张量接纳仍等全部分段验证，取消撤销正在等待的批次，同一槽只
结算一次。跨 worker 的墙钟保留，线程 CPU 仅在同一执行线程的计时区间记录。

新夹具用七段对象验证首段内嵌后至少跨两批。扣住第二批中的一个成员时，独立工作仍
能由同一个 Core worker 推进，后续批次未发，读取槽未释放，兼容 worker 未启动。另
一次在此边界取消，重复送达迟到成员仍只结算一次。新增用例独立通过 94 条断言。原生
transport 套件选中 80 项 / 6,518 条断言全部通过。未选需要专用性能探针或大文件压力
输入的四项。Waf 批次构建 90.365 s。补齐跨线程计时边界后增量构建 25.818 s，打开
计时复跑 20 项 / 3,510 条断言全部通过。

隔离安装 1.939 s。同一 ECDSA P-256 正式配置只替换 DI 库，SHA-256
`1badc9cd53c6d05ea55ba02e145a13239ac6d6065515d9faf8b8fbde0759d24c`。boot
`c454755f6103454dbf67511b2de6d035`，配置 SHA-256
`37e8c9ac7223b630890a67d9dd6a4ad6efd69ca24feffe686d90afef5fa7a158`，回执前缀
`p256-cores3-rolling-members-`。预热 37.977 s，暖态四轮 100.085 s，独立参考校验了
128 个 token、前缀 64/128/192/256 和 checkpoint，11 个进程正常退出。139 组线程样本
核实两端掩码 `0–2` / `3–5`，峰值仍各 5 线程。常用 0.6B 配置的内联余包计数为 0，
跨窗口行为由 transport 夹具覆盖。回收本次重复暂存制品 130,695,168 B，保留候选 DI
库和验证回执。

### 实际线程来源与保护组准备复用

同一 MiniNDN、ECDSA 和三核 P-256 配置对已安装的跨窗口候选做两次诊断。用
`strace -ff -ttt -k --seccomp-bpf -e trace=clone,clone3` 记录同一 Provider 进程的
线程创建和退出，再用仅对两个 Provider 加载的诊断 `pthread_create` 包装记录用户栈。
按已安装制品摘要及符号偏移解码，正式计时不使用这些探针。clone 诊断 boot
`df86ae3a8d7442a7b343d71c23e742f1`，创建栈诊断 boot `be7ce35658644232aea91e49b5dc35ed`。
回执前缀分别为 `p256-cores3-thread-creation-` 和 `p256-cores3-thread-origin-`。
两次均完成四轮、独立参考和 checkpoint，11 个进程正常退出。

每端创建 12 个线程，其中保护组准备占 5 个，对应预热与四次请求。clone/exit 计算
全程同时存活峰值各为 6，7 个线程的寿命小于一秒。每端取包池的**首个任务**来自
`prepareCollaborationAssignmentAsync` 的外部 assignment 读取。收到 Selection 后
它沿原路径验签、解密并检查长度和摘要。ACK 使用已有应用 handler，随后 DI 计算、
OpenABE 和 Face 均有独立归属。安装、ndn-cxx 日志和末尾关停均能在创建栈区分。
秒级采样只适合稳定线程数，不能证明短线程的峰值。

复核共享执行者前的等待边界。最新冷密钥续跑回执中，保护组工厂在 grant 获取期间已完成。
各端预热与四轮合计 10 次 `protected-group-join`，等待区间为 7.69–14.10 µs；Provider-0
首个样本的组工厂解析和 TPM 解封分别占 2.564 ms、1.058 ms，同轮 grant 获取占 9.304 ms。
工厂目前借用调用 Context，handler 在 grant 成功后 `.get()`，提前返回的 guard 也 `.wait()`。
把这些工作直接提交回当前唯一 handler 会自等。共享执行者的先验检查应覆盖工厂内联
或完成驱动后的授权 join，以及旧同步大对象读取保留自身排空路径的情况。

沿 `origin/KVCache@8027f6c6b5e9` 的授权 join 复核组工厂。生产工厂只用已接纳的
Selection 字段、不可变 Context 及本地 TPM 解封，沿 `makeDependencyCompletionSubmitter`
进入已有有界取包池。继续与 grant 获取重叠，在装配和执行前取得组准备结果。grant
提前返回或抛出时，作用域结束前等待已提交工厂归还 Context，队列拒绝则终止本次调用。
Waf 构建 59.833 s，隔离安装 2.359 s。正向两 role、真实 ORT，错误请求绑定、错误
sealed grant 以及阻塞时关闭，共 4 项 / 109 条断言通过。首次测试使用了无写权限的
默认发布暂存目录；用 `tests/run-checks.py` 的进程隔离环境复跑通过。

对候选再次记录 clone/exit 与创建栈。九项制品中只替换 DI 库，SHA-256
`0b749429e9fa1da2488e20766f1d5894f067f477f57ea1df7e9f6e321e2adc4f`。boot
`00f13be1d94f4da19ad4e62d795615ef`，配置 SHA-256
`5ad47073478d4f6e206b7fd1ba1c6e575004074d95ccdba930a9f91c3c2a960a`，回执前缀
`p256-cores3-bounded-group-`。两个 Provider 的全程创建数各从 12 降至 7，保护组准备
的 5 个临时线程全部消失。关停前的同时存活峰值各从 6 降至 5。关停仍启动一个
`shutdownWithLiveFace` 的清理线程，因此全程峰值仍为 6。预热 36.019 s，带探针四轮
88.713 s。独立参考校验 128 个 token、前缀 64/128/192/256 和 checkpoint，11 个进程
正常退出。耗时仅用于诊断，正式速度配对待完成。退出后回收重复暂存制品 130,691,072 B，
保留候选库、创建栈、clone/exit 记录和验证回执。

### 关停期间在 Face 事件间检查排空

`DI_NativeProviderExecutable` 沿现有关闭、排空和资源释放顺序，在 Face 事件之间调用
`drain(0ms)`。host、session 和 resident 继续使用各自原有的截止时间。host 超时仍以
失败退出，避免销毁仍被 handler 借用的对象。沿 `origin/KVCache@8027f6c6b5e9` 复核
旧路径也以 `std::async` 单独启动清理线程。Waf 构建 37.570 s，隔离安装 2.334 s。
`async-ack-lifecycle` 的 `Spec231ScopedDrain` 通过 7 项 / 81 条断言，覆盖普通 handler
阻塞、外部 assignment、在途 exact 读取、关闭和注册替换。

同一 P-256 诊断制品仅换已安装的 `di-native-provider`，SHA-256
`dc8a02aaeb39e8aad1c162de05189b492d03a3c04a6190e258e4e6ac00048bc7`。boot
`f51e8ed651604d25a37507f8f2f87ad2`，配置 SHA-256
`499e223fd962a8e97556ca19f647e58ccf01812a2354728fbce7be00ba3b966f`，回执前缀
`p256-cores3-poll-drain-`。带探针四轮 89.665 s，128 个 token、各轮前缀与 checkpoint
通过独立参考，11 个进程正常退出。clone/exit 显示两端均少创建 1 个线程，全程同时
存活峰值从 6 降至 5，实际亲和为 `0–2` / `3–5`。此样本用于诊断线程预算。

运行中关闭的 boot 为 `ed17a5ec28e240c48d41f9ddf805f79a`，配置 SHA-256
`50f49a58042ccbc2d80b422abe5ee1ee2c1b004173a18af6a4f6ebac3adee490`，回执前缀
`p256-cores3-poll-drain-live-close-`。确认计时 Requester 已启动、Provider-0 的该次
生成已进入协调器且尚未完成后，按 PID、启动时间、可执行程序和部署 boot 核对归属，
由 pidfd 发送 `SIGTERM`。该 Provider 完成 host 和缓存排空，session/resident 均已
drain，线程跟踪证实退出码 0。Requester 随 Provider 退出结束，首个失败点为
`CHILD_EXIT:provider-0:0`。11 个进程均无强制清理，两端全程各最多 5 个线程。
回收重复暂存制品 332,398,592 B，保留候选程序和运行回执。

### 首轮输入和模型准备续跑

对照 `origin/KVCache@8027f6c6b5e9` 的 `fetchInputs` 与 `prepareRunnerAsync`。现有
`advanceWithWorkReady` 接收可取消的首轮读取和模型准备完成通知。首轮所有远端协调
输入均支持可取消预取时，沿现有读槽等结果并保存 role 和已接纳输入。含旧式读取的
布局继续按原顺序读。模型准备继续由有界 role worker 执行，成功、失败或队列拒绝均
在 future 结算后通知。首读失败、取消和退出仍沿原 guard 排空借用 Context 的准备任务。

Waf 将 Provider、协调器 C++ 用例和 transport/Core 目标合批构建 259.016 s，隔离安装
2.980 s。`native-sampling` 18 项 / 385 条断言，`prefetch-transport` 15 项 / 2,930 条，
`di-core-assignment` 4 项 / 109 条全部通过。扣住首轮的输入和模型准备，确认当前
协调调用返回、通知前无角色执行、后续续步只消费一次。还验证了有界队列拒绝、真实
两 role ORT 推进、错误 grant 及进行中关闭。

同一三核 ECDSA P-256 配置换两个安装制品。DI 库 SHA-256
`c459470facf09fe73aa953f3c5e0146b51df27def7cc43cf9f9ee6593912f3ec`，Provider 程序
SHA-256 `0adf48936addcd432f20b3d38de48776aadee29773a78155b402a2062fe5b35e`。boot
`8182a8faae8948fc8290a3781c1872fa`，配置 SHA-256
`f5da34e31e1e4c7dbc7c5914556220cd4890f46100b47f0ee3d655dfd7932b3e`，回执前缀
`p256-cores3-startup-continuations-`。预热 38.926 s，暖态四轮 95.071 s。独立参考
校验 128 token、四轮前缀及 checkpoint，11 个进程正常退出。每端在预热和四次请求
中实际报告两次模型准备挂起。136 组采样的亲和为 `0–2` / `3–5`，峰值各 5；此次
正常运行用秒级采样，短线程仍需用创建/退出事件核对。

同一安装候选的运行中关闭诊断使用 boot `4f6346b5c346482d906579bfe00bc312`，
配置 SHA-256 `71dc081a4048b587b749d3e851394a898e2cba6c1d52462f85cdbf296a2a43bb`，
回执前缀 `p256-cores3-startup-continuations-live-close-`。测量 Requester 已启动，
确认 Provider-0 的该次协调进入且尚未结算后，用 pidfd 给该运行的 Provider 发
`SIGTERM`。该次请求未报告完成，session 和 resident 均排空，Provider 退出码 0。
部署首个失败点为 `CHILD_EXIT:provider-0:0`，11 个进程均无强制清理。kernel
clone/exit 记录确认两个 Provider 各最多同时存活 5 个线程。回收重复暂存制品
130,691,072 B，保留经 SHA-256 复核的两个候选制品和运行回执。

### Core 同步读取与 CPU 布局复核

复核 `origin/KVCache@8027f6c6b5e9`，旧实现的外部 assignment 和 scope key 读取也在
Pool worker 等待 `fetchAndDecryptLargeDataUntil`，该分支未提供 Ops CPU 布局校验。
当前 `prepareCollaborationAssignmentAsync` 和 `maybeFetchCollaborationScopeKey` 与
`makeDependencyCompletionSubmitter` 共用 Core 取包池。扩展
`CloseDuringExternalAssignmentPreparationDrainsWithoutHandler`，用两次真实挂起的
外部 assignment 确认两个缺读 Interest 均已发出，再经实际提交口投递已就绪任务。
不给两个 Interest 回包，已接纳的任务在 200 ms 内未执行。关闭注册后，两次缺读退出，
任务执行完成，两个请求均未进入应用 handler。最终 Waf 增量构建 18.888 s，
`async-ack-lifecycle --run_test=Spec231ScopedDrain` 通过 7 项 / 90 条断言。
回执 `/tmp/ndnsf-spec259-warmup/t003-mixed-fetch-closure-checks.log`。这条诊断见证
批量缺读的队列阻塞，scope key 尚缺单独的运行验证。

MiniNDN 启动前校验不同 Provider 的显式 CPU 列表互斥，同时允许单独设置辅助进程的
亲和。六个本机逻辑 CPU 对应六个物理核。部署套件 951 项通过。隔离构建安装 Ops wheel
SHA-256 `ae6b8df96526abab80e0cf5064945a20c4edcfa93d71de5e0a17b866`，解包核对
`cluster.py` 与源码一致及 console entry point。用安装版从 `/` 启动隔离配置，
Provider 两端各声明 3 核且共享 CPU 2，CLI 退出码 2 且未创建状态目录。回执
`/tmp/ndnsf-spec259-warmup/cpu-affinity-guard.5Ny4UI/stderr-root.log`。之后删除重复
安装的虚拟环境 9,003,008 B，保留 wheel 和测试回执。

### 协作准备的分段读取续跑

沿 `origin/KVCache@8027f6c6b5e9` 复核旧版 assignment 与 scope key 等待路径。
先将 `fetchAndDecryptLargeDataUntil` 的 body 读取集中到 Face 上的
`ProtectedBlobBodyRead`。它保留 SegmentFetcher 和受保护分段 manifest 两种传输的
Producer 签名、名字、分段几何及完整长度检查。到期或取消时释放在途读取，停包后
仅交付一次结果。同步调用者复用该读取，manifest 根选择和 MessageKey 解密仍沿原路径。
Waf 最终构建 89.879 s。关停、输入 admission、外部 assignment / Repo 引用及
原包发布目标分别通过 7 / 43 / 2 / 3 项，共 55 项、920 条断言。

在同一三核 ECDSA P-256 配置的私有挂载空间只换 Core 库，SHA-256
`5d2aad3a9a92d077601132fb797fb73d3c9014bf8fb34341d233da21f29e4e46`。boot
`463281fe2bcd4c7699f8fd7e459de8b5`，配置 SHA-256
`064bd62f3cb7936946d9eb9b90f9c825d35cdd865267fd8e4061684f5b196d49`，
回执前缀 `p256-cores3-body-read-retry-`。预热 35.175 s，计时四轮 93.721 s。
128 token、前缀 64/128/192/256 和 checkpoint 认证通过。11 个进程正常退出，Provider
秒级采样 132 / 131 次，掩码 `0–2` / `3–5`，峰值各 5。回收重复安装制品
279,392,256 B，保留候选 Core、既有 DI 库与 Provider 程序及运行回执。

第二候选将外部 assignment、artifact 和 scope key 接到统一的有界准备队列。直接
canonical BLOB 的 body 等待由 Face 持有，body 通过签名和 Producer 检查后进入已有
worker 执行原解密路径。读取额度沿用取包池的配置，两条读取在途时第三条等待。manifest
引用和 legacy 继续走兼容读取，MessageKey 等待仍会占用 worker。Waf 合批构建
246.721 s，隔离安装 2.189 s。`Spec231ScopedDrain` 通过 7 项 / 99 条断言。真实的
外部 assignment 和 scope key Interest 同时无响应时，已就绪依赖能推进。第三个读取
未发出 Interest。关闭注册后全部排空，三个请求均未进入 handler。外部 assignment /
Repo 引用和原包发布的 5 项检查也通过。

完整 `input-admission` 首次达到外层 90 s 后退出。延长外层观测限时、保持用例期限后，
42/43 项通过。失败项 `SignedInputManifestAdmitsPagedProtectedUpload` 收到终态响应，
成员 Interest 数为 336，原断言为 304。随后单例实测既有通过，也有一次 311。前一
Core 制品连续 12 次普通单例通过。追加两对带 `ndn.Face=DEBUG` 的交替诊断。基线计数
333 / 351，候选计数 343 / 348；四次均有相同的 152 个成员名，每个名均收到两次或
三次 Interest。超出 304 的数量全部来自同名第三次请求。四次均完成签名 manifest
成员校验，也均无准备读 `event=start`。保留源断言和失败回执。诊断证明计数超额在
基线也可复现，带跟踪样本不用于推断默认条件的重发率。普通回执前缀
`/tmp/ndnsf-spec259-warmup/t003-preparation-network-suspend-`，抓取摘要来自
同前缀的 `paged-wire-*` 文件。

第二候选在同一正式拓扑与三核 ECDSA P-256 用安装版 `cluster check`、
`cluster up --timing --warmup-first-turn --cpu-placement`、`multiturn-oracle` 和
`cluster down` 完成。复用六项安装制品，只换本次合批构建的 Core、DI 库及 Provider
程序，制品 SHA-256 分别为
`1e6a849df8047c8ef1353bdf805997d4c2a6d0cb98a645207cc53f5d89e6ad06`、
`bd72b282192aafec17ff8625eafee763b5d227824f233392aa1dc1792758ece1` 和
`b0939e0f6ddffb7bc73e179c74c88d8b94ff3e4f8407695336b8f3ffbcc7c95f`。
boot `9e77df003f264b4ba022c60ae01c0de9`，配置 SHA-256
`15f239dbdfbb85b7a5d28cbeef6dde0cf024af8f9db3117d392ae012afda23ea`。
预热 39.211 s，暖态四轮 97.323 s，两端从预热至第四轮各读取 5 个外部 assignment。
独立参考验证 128 个 token、四轮前缀 64/128/192/256 和 checkpoint。11 个进程
均无强制清理，两端各 139 次采样，绑核 `0–2` / `3–5`，峰值各 5。此行用于
真实调用链与正确性验收，30 s 和每端 3 线程预算仍未达成。回执前缀
`p256-cores3-preparation-network-suspend-`。回收重复暂存制品 71,110,656 B，保留
三个候选制品与运行回执。

### 冷 MessageKey 续跑

按 `origin/KVCache@8027f6c6b5e9` 对照旧的 wrapped-key、远端 wrapper 和撤销检查。
直接 canonical BLOB 的 body 已验签但接收端没有 MessageKey 时，将 key reader 挂起，
沿既有 wrapper 与 NAC 解封接口等待。wrapper 验签复用同一 trust schema 的共享
验证器，保留 Producer 检查、显式 Producer 绑定及原始 CK 的认证路径。收到密钥后
复核 work fence，在应用池完成 AES 和内容摘要检查。wrapper 取消确认沿已有回调，
解封迟到时准备结果仍按原截止时间结算。兼容同步接口复用密钥读取，AES 在调用
worker 上执行。

同一冷密钥夹具使用签名 body 和两次真实 wrapper Interest。将新测试链接到上一版
Core 候选，失败于等待独立 ready 工作，两个 wrapper Interest 已发出。最终候选通过
8 项生命周期 / 127 条断言，第三次准备未送出 Interest，关闭注册后各项排空。
另有 7 项输入接纳、2 项原生 assignment/Repo 引用及 3 项原包验证检查通过。
本次聚焦范围为 20 项 / 294 条断言。首编译发现测试使用了本机 ndn-cxx
`Buffer` 不支持的构造方式，改用已安装头文件中的定长构造。最终所有目标合批链接，
共享验证器收尾增量构建 89.815 s。回执前缀
`/tmp/ndnsf-spec259-warmup/t003-preparation-key-continuation-`。

对上一安装候选 97.323 s 的记录按 Data 全名匹配两端发送和接纳，再按轮、epoch、层
和 ATTN/MLP 对齐 7,168 个双向归约。每次归约取两端最晚时点。输出 ready 至发布返回、
发布返回至两输入 ready、两输入 ready 至接纳的分段加总分别为 8.25 / 46.56 / 5.45 s；
发布返回至两输入 ready 的 P50/P95 为 3.97 / 16.65 ms。其中一次 ready 先于异步
发布返回，保留有符号区间。同一 epoch 内从上次归约接纳到下次本地输出的间隔加总 9.64 s。
Requester 四轮首 token 等待合计 17.20 s，首末 token 间隔合计 78.28 s。
这些分段有并行与交界，用于归因，不能直接当作各项可扣除的耗时。后续优化继续以
跨 rank 的发布到接纳为主，并核对每轮初始化和首 token 边界。

同一正式拓扑、ECDSA 和三核 P-256 配置下从隔离安装运行，复用六项已校验的安装制品。
Core、DI 和 Provider 程序 SHA-256 分别为
`c54d3c7dfdb8bb476281b2220fae7623b0b8308701f2f49e094e0f27a084f5ec`、
`08a50a0d4611c53eaa5a25ae7b7a5f8a16b836f79d94f494bca747d3c32359b8` 和
`aef37e0f3870e87eb86160c12d6b0edc7b81c91132cea8134bf31341bc5df9ce`。
boot `004d396b68f84ed487d84232c60ae01c0de9`，配置 SHA-256
`e7cf921d99ecf79fabfba76e7341ef7f105e4968f4d0ab5c05278bd3248781fd`。预热
37.630 s，四轮 96.422 s，两端各接纳预热和四轮的 5 个外部 assignment。
独立参考校验 128 个 token、四次前缀 64/128/192/256 和 checkpoint 认证通过，11 个进程
均无强制清理。两端各采样 136 次，实际绑核 `0–2` / `3–5`，峰值各 5。回执前缀
`p256-cores3-preparation-key-continuation-`。回收重复暂存制品 71,118,848 B，
保留三个候选制品和回执。此行验证真实调用链和正确性，正式性能配对仍待进行。

### Provider 链路排队与 HTB 等待

在冷 MessageKey 续跑的同一安装候选、三核 ECDSA 和标准拓扑下，运行一次 14 秒的
四接口抓包及 `perf net:net_dev_queue/net:net_dev_start_xmit` 诊断。按 canonical Data
全名将生产端、Router 进出接口、对端和应用记录对齐。生产端可识别 3,073 条，四份
抓包匹配 3,065 条，加入内核及应用时戳后匹配 2,668 条。四接口报告零抓包丢失。
两套时钟的偏移变化为 −5 ns。2,645 条记录在发布返回之前已经收到 Interest。

| 同名 Data 的时间区间 | P50 (ms) | P95 (ms) |
| --- | ---: | ---: |
| 发布返回 → 生产端设备入队 | 0.033 | 0.352 |
| 生产端设备入队 → 发送 | 0.343 | 10.881 |
| 生产端发送 → Router 收包 | 0.006 | 0.026 |
| Router 收包 → Router 出口入队 | 0.169 | 0.720 |
| Router 出口入队 → 发送 | 0.509 | 10.311 |
| Router 发送 → 对端收包 | 0.006 | 0.028 |
| 对端收包 → 依赖可用 | 1.125 | 2.438 |
| 发布返回 → 依赖可用 | 3.559 | 14.157 |

生产端有 1,052 条异步发布在调用返回前已设备入队，表中保留带符号区间。带抓包的
样本 boot `23e00ea0885348a9836deec7180d4d70`，配置 SHA-256
`a574a0dfdf9d94dae21cb431df95f30e26533910b622fcc026465f85775a2fe9`。预热
36.598 s，暖态四轮 92.061 s，独立参考的 128 token、四轮前缀及 checkpoint 通过，
11 个进程均非强制退出。两端核亲和为 `0–2` / `3–5`，峰值各 5 线程。回执前缀为
`p256-cores3-key-qdisc-trace-`，`wire/summary.json` 记录覆盖范围与分位数。这是诊断样本。

在同一 MiniNDN Provider–Router 链路单独做 5,800 B UDP 回显 A/B/B/A 对照，每组 700
次往返，统计预热后的 650 次。保持 `1 Gbit/s`、NetEm 99 µs、MTU 1500 与原队列层次，
仅把 HTB `cburst` 从 1,375 B 提到 15,125 B。原配置两次每端增加 2,616–2,660 次
HTB `overlimits`，调整后均为 0。RTT P95 从 31.686/31.687 ms 到 31.780/31.664 ms，
设备队列 P95 仍约 15.8 ms，队列 watchdog 到期处理延迟 P95 仍约 15.4–15.7 ms。
提高 `cburst` 可消除限速器的超限计数，未缩短回显队列尾延迟，故不纳入候选。与既有
[链路整形对照](#provider-链路整形对三核-tp-的影响)合看，后续排查标准链路的定时唤醒和调度。
这次回显没有启动 NDNSF/NFD。专属网络命名空间已回收，摘要见同目录
`p256-cores3-key-qdisc-cburst-echo.json`。

用普通进程绑在逻辑 CPU 0 和 3 上，设置 timer slack 为 1 ns，分别在无额外负载、
同核放置一个忙循环、撤掉忙循环三段测量 `time.sleep` 的唤醒超时。每核、每段、每个
间隔测量 128 次。100 µs 的无额外负载 P95 超时为 11.9–16.0 ms，忙循环时为
1.92–1.93 ms；1 ms 的无额外负载 P95 超时为 14.96–15.13 ms，忙循环时为
1.26–1.52 ms。独立定时器可复现相近尾延迟，说明这台 VMware 来宾的定时唤醒是需要
控制的环境因素。忙循环只用于区分原因，未加入 Provider、MiniNDN 或正式采样。

### R1 的 3:1 部署生成和模型准备

用 `prepare-native-deployment.py --profile qwen06b-wired-star-tp-cpu --tensor-rank-weights 3 1`
生成完整的原生配置，和 R0 使用同一四轮输入、三核额度及 ECDSA。校验 rank 身份分别
绑定到两个 Provider，源绑定制品身份包含归一化后的权重。`6 2` 的计划输出为 `[3,1]`；
零权重、超出 C++ 正整数上限、PP 使用权重三项均在准备前拒绝。准备 Python 套件 38 项通过。

从和前三核样本相同的隔离安装候选调用 `cluster check` 和 `cluster prepare --timing`。
用 Spec 259 的标准星形拓扑，真实 Qwen3-0.6B INT4 源图经原生 Requester 检查，模型发布
到本轮 Repo 后返回 `PREPARED`，8 个进程退出无强制清理。boot
`1394b98e42d04c0ab45e9d9826590ad2`。包含原始配置、精确安装摘要、发布准备和收尾的
回执目录为 `/var/lib/spec259-t002/r1-wired-weighted-config/`。

为此次准备和组装回收已结束运行的明文日志占用。八份 Provider 日志和分批归档的
Provider 统计均按原文件 SHA-256 做全量解压校验后再移除明文。首次归档的文件系统可用量
分别增加 1,237,114,880 B 和 2,210,672,640 B；再一批统计归档与冷态组装并行时净增
462,008,320 B。路径映射见既有
`/var/lib/spec259-t002/t003-closed-trace-log-archives-20261202.jsonl`。

在同一候选安装、标准链路和三核绑定下执行 `cluster up --timing --warmup-first-turn
--cpu-placement …`。延续独立发布的模型句柄，使用 R0 的 `handler-threads: 1` 和
`ack-threads: 0`。两端从冷缓存组装，预热 263.376 s，暖态四轮 93.184 s（1.374 token/s）。
boot `70daa1ed65d64e11bc70cfc52d27d9eb`，启动配置文件 SHA-256
`9cbc705c8756fdf3c44aebedcffa5dcd3a85f5b15ecfaaff70d61c19606f95e7`。
绑核回执为 `0–2` 和 `3–5`，两端各 357 组采样，峰值各 6 线程，包含冷态组装。独立
`multiturn-oracle` 核对 128 个 token、前缀 64/128/192/256 和 checkpoint，11 个进程
无强制清理。回执前缀 `r1-p256-cores3-run-`。该样本完成 R1 的候选侧布局和正确性验证。
四个计时请求的 `onnx-run-envelope` 线程 CPU 合计为 11.236 / 9.055 s，两个 rank
的 `role-adapter` 独占墙钟累计分别为 23.648 / 24.151 s。两组都是各端累计范围，
用于比较计算偏斜，不能与端到端墙钟直接相加。退出后无损归档两份 Provider 日志，
可用空间增加 316,076,032 B，保留配对所需的模型缓存和统计。

复读各 rank 实际组装的全部 28 层，共 112 个 ATTN/MLP ONNX 子图。每层 query heads、
KV heads、FFN 通道分别为 `12/6/2304` 和 `4/2/768`。使用原始 ONNX 的外部权重，按
输出投影的连续行和输入投影的连续 INT4 块独立切片。逐字节验证 784 份 Q4 权重和缩放
数据，含 rank 0 的外部 initializer。回执和探针为 `r1-p256-cores3-weight-audit.log`
和同名前缀的 `.py`。本轮验收范围是切片、输出和 checkpoint，R1 的正式前后配对待完成。

### 关闭时撤销已入队的依赖任务

`NdnsfCollaborationDependencyIo` 原先把入队和开始执行都记为 `running`。当关闭路径
与这些任务共用执行器时，`drainPendingPrefetches` 会等自己队列中尚未开始的任务。
复核 `origin/KVCache@8027f6c6b5e9`，旧入口为 future 兼容预取，没有当前的
`PrefetchQueue::dispatch`，此处按现有精确读取和调用栈修复。

队列中的根包和成员任务只持弱引用，开始运行前在队列锁内取得活动所有权。关闭时，
尚未开始的任务结算为取消并释放读取句柄，迟到的回调退出；已开始的任务释放活动所有权
后关闭才能返回。`prefetch-transport` 的新用例扣住真实内联 Data 到达后提交的回调。
将同一测试程序链接到前一版 DI 与 Core 时，排空和结算均在扣住期间没有完成。换上
新库后，含已活动任务退场、分段、兼容与取消在内的 15 项 / 2,676 条断言通过。

首次构建的剩余可用空间为 1,509,437,440 B，构建器在启动 Waf 前拒绝。R1 的 11 个
进程已退出，独立参考、权重审计、原始模型、Repo 和模型句柄均已核对。回收两个
R1 Provider 派生缓存 3,876,139,008 B，保留 120 个实际 ONNX 制品摘要及原回执，见
`r1-p256-cores3-provider-cache-retirement.json`。另无损归档已关闭运行的统计，释放
538,902,528 B。构建前 5,924,098,048 B 可用，使用现有 Waf 构建树合批构建
`prefetch-transport,di-native-provider` 用时 83.244 s，隔离安装 2.576 s。回执前缀
`/tmp/ndnsf-spec259-warmup/t003-queued-ready-retirement-`。

首次安装版 R0 boot `4789503f0e514d97943f2c1f157f038d`，配置文件 SHA-256
`715a13769f8919ed594bc3dffe091d5db8a3c08a2811cd493d523ebf1a40eae6`。同三核 ECDSA、
标准星形链路和同一 32/32 四轮配置，预热 28.913 s。两个计时请求完成，第三个请求中
Provider-0 报 `DI_MODEL_OBJECT_KEYS_INVALID`，Requester 在 31.344 s 退出。已验证 grant，
密钥表取包 27.336 ms，失败发生在随后 36.161 ms 的 stored object key 导入区间；该端
本轮执行 epoch 为 0，尚未创建生成期取包队列。Provider-1 的首层依赖失败发生在其后。
`nativeInstallModelObjectKeys` 的通用错误码覆盖表记录、密钥胶囊认证及截止/授权判定，
这个回执未判明具体校验。收尾命令退出 0。用同一模型和启动配置跑原安装版对照，保留
首次失败做归因，失败样本不用于计算暖态时间。

原库对照 boot `8fe45f553ca24f12b56e4345cd71407c`。按文件逐项比对，除运行独享的
状态和证据根，启动配置相同；九项安装制品只有 DI 库和 Provider 可执行程序不同。
预热 25.729 s，暖态 58.344 s，128 个 token、四轮前缀与 checkpoint 通过独立参考，
两端各 86 组采样，峰值各 5 个线程。该对照未出现密钥导入拒绝，单次结果不足以判定
该失败是否依赖新库。回执前缀 `p256-cores3-queued-ready-old-control-`。

新库原配置复跑 boot `ad8708e5819348d9a4f1dee6824a7ef3`，配置文件 SHA-256
`dde9f3c58843c79996808685f3424ba481ad30ed808238b0a827182ee84be843`。复核安装件：
DI SHA-256 `5deea97a10e9bb40ad5c57e9c9260cb55a5f3d240cd716d1586eb7ccb74edcc6`，
Provider SHA-256 `893404b20f8c18eadaf953fab9aedaad5108e70fe24d6b6873474a83e38cb4c7`。
预热 26.074 s，暖态四轮 57.840 s。独立参考、128 token、四轮前缀和 checkpoint 通过，
11 个进程非强制退出。两端绑核 `0–2` / `3–5`，86 / 85 组采样，峰值各 5 线程。
回执前缀 `p256-cores3-queued-ready-retirement-repeat-`。首次密钥拒绝未复现，原因仍未定位。
此改动验证共享队列的关闭前置条件，不把单次时间差作为 30 秒、三线程或正式配对证据。
两个成功运行结束后无损归档四份 Provider 日志，增加可用空间 616,235,008 B。保留
首次失败的明文日志、统计和收尾回执供继续定位。

### 复用 handler 处理已就绪的协作数据

原生 Provider 配置一个 handler 和零个独立 ACK worker 时启用共享模式。Core 把已经验证
的 canonical BLOB body 和冷 MessageKey 的解密续步投到现有 handler；等待网络的兼容
读取仍由原取包池负责。可挂起的 DI 生成使用同一就绪提交者，本地保护组工厂先在当前
handler 完成，再获取 grant 并检查授权 join。这样单线程 handler 不会等待排在自身后面的
保护组任务。底层提交选择保存在私有注册控制对象中，保留现有 `ServiceProvider` 布局和
原无参数提交接口。

首次构建在发现提交选择会改变公开对象布局时中止。移到内部控制对象后，复用已有
Waf 树合批构建 `prefetch-transport,async-ack-lifecycle,di-native-provider`，用时
169.543 s，观测峰值增加 88,395,776 B。传输和作用域关闭的 25 项 / 4,116 条断言通过。
同一 handler 等待 manifest 成员和冷 MessageKey 时，独立就绪任务仍可运行，取消后
保留原注册排空、读取额度和认证检查。回执前缀
`/tmp/ndnsf-spec259-warmup/t003-` 后接 `shared-handler-*` 或
`shared-collaboration-handler-*`。用两个候选测试程序确认加载本轮的 Core 和 DI 库。

同一标准星形链路与三核 ECDSA 配置以隔离安装运行，记录 `strace -ff -ttt --seccomp-bpf
-e trace=clone,clone3` 与 Provider 创建栈。boot `5e6b9d9a34c34c15bf38d0467d89d0d3`，
配置文件 SHA-256 `25059032c0fc478e31a07285f2358e01fa368572c2e2f9961c47304a0edfd152`，
回执前缀 `p256-cores3-shared-collaboration-handler-`。预热 73.437 s，四轮 212.264 s，
128 个 token、四轮前缀、checkpoint 及 11 个非强制退出均通过。跟踪样本仅核对线程
生命周期和运行正确性。Provider 实际亲和分别为 `0–2`、`3–5`，clone/exit 与 290 / 289
组采样均显示各端峰值 **4**。两端各先后创建 5 个线程，短命日志和安装线程先后结束，
实跑只留下 Face、role/ORT、OpenABE 和共享 handler。独立 Core 取包 worker 未启动。
各端成功请求的 work statistics 中无 `protected-group-join` 等待。靠创建栈识别的
分类和单线程寿命见 `thread-attribution.json`。

安装 Core、DI、Provider SHA-256 分别为
`9cd2df4b6952da3f8efd3583a86d24a78ec31192aad3a5d0913736f82c174d77`、
`9b5c3dac9bd851752f8caab2992a69e6d958413abba5981a1e3dcde45d8cde96`、
`812c190bb04ae347b1f33dc599c916a40267aa2e822f7dec059a4fff4526d36c`。
与上版未跟踪样本相比，跟踪样本根包平均排队从 0.053/0.048 ms 变为
0.174/0.154 ms，张量发布独占墙钟从 3.292/3.335 s 变为 17.946/24.319 s。
保持同一候选关闭跟踪再测墙钟，避免把跟踪样本的时延直接归给应用调度合并。

关闭线程跟踪后，boot `dce186975a99489f8d7e602a7027f95b`、配置文件 SHA-256
`67db4f592e1bd66eeb5ec2ca313b36cb8df24bddb86faf8a237b5763bfe41ead`。同一安装制品
通过预热、四轮连续生成、128 个 token 及四轮 checkpoint 独立校验，11 个进程非强制
退出。预热 26.038 s，暖态 **58.418 s**，86 / 85 组采样峰值各 **4**。两端根包平均
排队 0.063/0.060 ms，张量发布独占墙钟 3.333/3.387 s。上版相同工作负载的未跟踪
单轮次试跑为 57.840 s；两个关闭跟踪的试跑中，合并后少一个线程，暖态墙钟相差约
1%。正式性能配对仍待完成。回执前缀 `p256-cores3-shared-collaboration-handler-untraced-`。
两条运行使用同一九项安装制品及同一工作负载。正常退出后对四份 Provider 日志归档并
验证解压 SHA-256，增加可用空间 617,029,632 B。构建前对已关闭运行的统计做同样处理，
增加可用空间 374,439,936 B，路径和摘要继续追加到既有日志归档回执。

### role 调度的单次就绪执行

在 `origin/KVCache@8027f6c6b5e9` 对照了旧 `ProviderRoleWorker::workerLoop`。本轮将
生产队列锁内的 `takeReadyTurn` 和锁外的 `runReadyTurn` 拆开。现有独立 worker 保持
等待、优先级、截止时间与依赖交替推进。源码复核发现 `NativeEpochCoordinator::Impl`
和 `SharedPreparation` 在 R0 失败收尾仍同步等待 role 和模型准备的 future。与 handler
合并前，应先将这两处的完成通知与取消收尾合入已有的调用生命周期，避免等待同一队列。

`scripts/build-safe.sh build -j4 --targets=native-sampling,di-native-provider` 完成，耗时
223.011 s。隔离加载本轮 DI 库，通过 `native-sampling` 和 `tp-tests` 的两个既有多等待
用例，合计 18 项、163 条断言。Waf 安装到受管临时前缀，通过私有 mount namespace
执行实际安装版 CLI，DI 与 Provider 摘要分别为
`d72c57494fbaa8637fc1b2a9c21fe671b24278e088091f7598b46c8013ea2ec7`、
`0c0e44f295c56c77f6151b46e687a17a196659f6b27baa89d5b599137df47bc6`，其余七个安装制品
与上一个未跟踪候选一致。

双 Provider 继续使用独立 `0–2`、`3–5`，有线星形与 ECDSA，Qwen3-0.6B INT4
四轮各 32 输入 / 32 输出。实际 boot `63c00e3ba4a14399803ab97c71ccb1a8`，预热
27.781 s，计时 Requester **58.652 s**。两端各 89 组亲和与线程采样，峰值各 **4**。
回执位于 `/var/lib/spec259-t002/t003-wired32-ecdsa-20261202/`，前缀
`p256-cores3-role-ready-turn-`，配置 SHA-256
`c17344337e9abb035a2b6463a4a6c1b53403b75d9f041004144f6373c9ebbd58`。原运行包装进程
在关停回执已经写出后以 143 结束。两份回执均为 `COMPLETE`，11 个进程非强制退出。
重新挂载同样九个制品，只对保存状态运行原生 `multiturn-oracle --require-multi-token
--model-reference --require-fixed-role-conversation 32 32`，128 个 token、四轮前缀
64/128/192/256 与 checkpoint 认证均通过。按单次诊断留存，三线程、30 秒及正式配对
仍待完成。归档两端已关闭日志并核对解压 SHA-256，释放 308,125,696 B，沿用现有归档回执。

### 首次输入失败与模型准备结算

`origin/KVCache@8027f6c6b5e9` 的 `runNativeEpochCoordinator` 已经重叠准备与输入等待，
仍由同步调用方驱动。当前安装版沿 `NativeProviderInvocation::advanceGeneration` 进入
`advanceWithWorkReady`。若第一份输入失败且准备尚未结束，进入 `SharedPreparation`
析构等待会占着 handler。本轮先请求取消准备和输入预取，保留原始异常，用该准备的
`WorkReadyNotification` 预约一次已拥有的 handler 续跑，等准备结果结算后才报告失败。
现有同步调用仍排空准备。Core 在注册关闭时可能丢弃 continuation，仍需单独验证并改造
同一执行者上的释放责任。

首次 `-j4` 在磁盘预检退出 75，尚未开始编译。按本机允许的构建并行度改用
`scripts/build-safe.sh build -j2 --targets=native-sampling,di-native-provider`，完成于
171.488 s。隔离环境核对新 DI 库并通过 19 项、390 条断言。新用例阻塞模型准备，确认
失败的异步 handler 提前返回、准备放行前无通知、完成后重抛原始输入错误，以及同一
worker 可再次接收准备任务。同步用例确认准备完成前调用方仍等待。回执位于
`/tmp/ndnsf-spec259-warmup/t003-preparation-failure-resume-{build-j2,sampling,install}.log`。

隔离安装后用原生 MiniNDN 入口复跑 Qwen3-0.6B INT4 的四轮 32 输入 / 32 输出，保持
原三核分配、签名及链路参数。配置 SHA-256
`71bd7e025dc38d12123c9025af05971105fac3722f8c628e427119e04bdb1174`，DI 库 SHA-256
`7b1c37d3eeb0213ef21e6697f7da121295d0e18c5a58e3f487f3f44d5668d25c`，另八项安装制品
摘要与上一运行一致。boot `fa85adf336214fa4ba50b7bd3569fad6`，预热 25.066 s，暖态
**58.595 s**。两端 85/84 组采样的峰值各 **4**，CPU 掩码为 `0–2`、`3–5`。原生
oracle 校验 128 个 token、前缀 64/128/192/256、checkpoint 认证。11 个进程均非强制
退出。回执位于 `/var/lib/spec259-t002/t003-wired32-ecdsa-20261202/`，前缀
`p256-cores3-preparation-failure-resume-`。本次实跑覆盖正常四轮，失败续跑边界由聚焦
回归验证。归档两端已关闭日志并复核解压 SHA-256，释放 308,166,656 B，凭据继续写入
现有日志归档回执。三线程、30 秒目标及正式配对仍待完成。

### 注册关闭时在工作结算后释放 Context

对照 `origin/KVCache@8027f6c6b5e9` 的同步协调器及 Core 注册，旧版本无拥有续跑和预约
清理队列的等价逻辑。当前生产链 `NativeProviderInvocation` 在提交模型准备或 role 前，
通过 Core 获取注册排空租约并预留一个 handler 清理名额。关闭导致续跑被丢弃时，
协调器请求取消；仍在途的准备或 role 把通知转成清理提交。已进入关闭的请求不会经此
续跑或发布，Context、原生状态释放和现有预取排空由已预约的清理承担。

Waf 复用现有配置合批构建 `native-sampling,async-ack-lifecycle,di-native-provider`，
磁盘余量选用 `-j1`，构建 13m15.713s。Core/DI 隔离加载核对通过。`native-sampling`
20 项、404 条断言，覆盖阻塞模型准备与阻塞 role，确认关闭不等待、完成前不交付清理
通知且不会唤醒正常续跑。`async-ack-lifecycle` 16 项、276 条断言，覆盖普通队列已满时
预约清理仍在 handler 执行、注册等清理后排空、重复提交拒绝。回执前缀
`/tmp/ndnsf-spec259-warmup/t003-owned-generation-retirement-`。

计时请求启动后的关闭诊断 boot `a389af2f47804f7aa86723785b3fc2cf`。核对实际 PID、进程
启动标识及程序后通过 pidfd 给该次 Provider-0 发 `SIGTERM`。原生 Provider 记录
`sessionsDrained=true residentsDrained=true`，首个停止原因 `CHILD_EXIT:provider-0:0`，
全部 11 个进程非强制退出。该次没有 `EPOCH_COORDINATOR_RETIRING`，因此还需在准备未
结算时验证真实清理分支。回执前缀 `p256-cores3-owned-generation-retirement-live-close-`。

以同一隔离安装候选关掉预热，在第一份 `RUNNER_PREPARATION_BEGIN` 后终止冷请求的
Provider-0。boot `25fd42ff179e464fa1c8657964b8f713`，配置 SHA-256
`739b4bc580882f9b22e83ae092c95bfe8133aef61869234c188dffa6a650d2f3`。真实日志出现
一次 `EPOCH_COORDINATOR_RETIRING`，约 10 s 后记录 session 和 resident 均已排空。
该部署按预期停止于 `CHILD_EXIT:provider-0:0`，10 个进程均非强制退出。回执前缀
`p256-cores3-owned-generation-retirement-cold-close-`。

常规三核 R0 的 boot 为 `2d61465d74c5437d987fa51b5c54b111`，配置 SHA-256
`68c6097a2da0b39ac820559318bc30de901d8c0bcd38fa6f6c3f912f0d080d90`。新版 Core、DI、Provider
摘要按顺序为 `88a9869d5cc18ed99dbfe6e132d5f74bcf8902be214b78ecac1431f0880cc599`、
`88eaec7bab60e58107cc94d1667906e073263352ddc9dc2f2bb724018bf1c0bf`、
`aa476b671445caa69a7f876a3246c31b16f0cdd820cdc7b5eec11c59685702ae`，其余六项安装制品
摘要与前一候选一致。预热 35.162 s，暖态四轮 **96.382 s**，通过 128 个 token、四轮前缀
和 checkpoint 独立校验，11 个进程均非强制退出。两端各 133 个线程样本，掩码为
`0–2` 和 `3–5`，峰值各 **4**。这三次运行回执均在
`/var/lib/spec259-t002/t003-wired32-ecdsa-20261202/`，正常样本前缀
`p256-cores3-owned-generation-retirement-`。归档两端已关闭日志并核对解压 SHA-256，释放
309,252,096 B，沿用现有归档回执。

相比前一候选单次 58.595 s，14,784 条同名 TP partial 的发送结束至远端 ready 的
P50/P95 从 `2.107 / 4.111 ms` 增至 `4.106 / 18.955 ms`（各有 3 / 4 条时间差为负，
保留在分布中）。两端根包平均排队从 `0.056 / 0.054 ms` 增至 `0.079 / 0.077 ms`。
两次样本有显著跨 rank 时延差，仍需匹配配对确认新增逻辑的实际代价。三线程和 30 秒
验收未通过。

### 现有 handler 执行 role 就绪任务

对照 `origin/KVCache@8027f6c6b5e9` 的独立 role 循环和普通 handler 池。当前串行
`BoundedWorkerPool` 附加一个有界就绪源，在普通处理任务与 role 就绪任务间交替，使用
原条件变量等待队列事件和 guard 截止时间。单 handler 配置下，异步生成通过
`attachHandlerWorkSource → runApplicationTurn → takeReadyTurn/runReadyTurn` 驱动 DI，
复用准备、依赖、超时和 ORT 的原实现。Face 仍负责 I/O。同步角色和同步 KV 恢复沿原
私有 role 线程模式，遇到该兼容入口后，本运行时保留私有模式。

两台 Provider 的 ABI 相关应用、两项聚焦目标和原生 oracle 在同一 Waf 配置重建。首次
构建在 `DI_NativeProviderExecutable` 的安装回调缺少 `shareCompletions` 捕获处失败。
补齐捕获后用原 targets 增量重编，36.014 s 完成。安装在独立前缀内，保留九项制品摘要。
`native-sampling` 22 项 / 420 条断言，覆盖满 handler 队列的 readiness、role 准备和
没有外部通知时的截止唤醒。`async-ack-lifecycle` 16 项 / 276 条断言，覆盖已有关闭、
取消与清理行为。日志前缀 `/tmp/ndnsf-spec259-warmup/t003-shared-role-application-executor-`。
构建前将 14 套已关闭的旧暂存安装制品压缩，并逐份回读比对后移除原暂存，释放
3,282,460,672 B。原路径及 SHA-256 保存在
`/tmp/ndnsf-spec259-warmup/archived-installs/receipt.jsonl`。

用隔离安装的九项制品在原三核 R0 配置实跑，配置 SHA-256
`f211760658b1fd4f03860151e5d047d56fbf559caade4acdfb81144f491198fc`。Core、DI 和 Provider
SHA-256 分别为 `67b228590d283296ff576e6f56d37473436b348a887c16a4f43beaaad90bc429`、
`8007019a3ae379d1e8713a4366d934fa4de5366f20d5ffe12848438bfcfaae45`、
`9f714cb6b6b37602c75ed617d0a6610d63dd7fda3bec163885ee5ac15d086692`。从集群 launcher 继承
记录 `sched_process_exec/fork/exit`，以部署回执中的两个 Provider TGID 匹配线程生命
区间。boot `0f2bfda3b1444959af1354ceb8d359ac` 的启动到退出期间，两端各有 5 个 TID
先后存在，同时存活的峰值均为 **3**。163 组采样与内核峰值一致，亲和掩码各为 `0–2`、
`3–5`。实际预热 44.627 s，四轮用时 116.688 s，通过独立模型参考、128 个输出 token、
四轮前缀和 checkpoint，11 个进程均非强制退出。回执根为
`/var/lib/spec259-t002/t003-wired32-ecdsa-20261202/`，前缀
`p256-cores3-shared-role-application-executor-traced-`，内核事件和汇总以
`sched.data`、`kernel-threads.json` 结尾。保留带追踪墙钟为诊断值。

关闭追踪后复用相同九项安装制品，boot `c5f99ee3c82d4741b830680cf1841ae6`，配置 SHA-256
`b5c52eb9498a7e5f2ae490af2cccd6c8ed94f6af09e24e0ba36f388f9b6eee05`。预热 49.185 s，
暖态四轮 **145.063 s**（0.882 token/s）。128 个输出 token、四轮前缀和 checkpoint 均
通过独立校验，11 个进程均非强制退出。196/195 组亲和与线程采样峰值仍各 3。原路径前缀
`p256-cores3-shared-role-application-executor-`。线程预算已有全生命周期见证。当前结果
距离 30 秒目标仍有差距，不能用这两个样本替代正式配对。

与前一关闭追踪样本（96.382 s）比较，14784 条同名 TP partial 的发送结束至远端 ready
的 P50/P95 从 `4.106 / 18.955 ms` 变为 `11.849 / 29.189 ms`，两样本负值区间分别为
4 条和 1 条，均保留。根包就绪任务平均排队从两端 `0.079 / 0.077 ms` 上升到
`4.441 / 4.582 ms`，四轮 Provider 进程累计 CPU 时间从 `41.930 / 47.351 s` 变为
`42.572 / 47.849 s`。当前 `makeNetworkIo` 将 `DependencyReadyTask` 的 `run` 送入普通
handler 队列，未沿既有 role 就绪队列传递 `neededByStep`。接下来在同一三线程预算下
匹配复测此排队边界，区分队列顺序的影响与链路长尾。

在同一共享执行候选另做一次冷准备中途关闭，boot `decd81b787cb47e8a2137f48db6f3143`，
配置 SHA-256 `acf861e49b0943637a9e3f869c7ddad8ecdccaa652c4b9eb1033d3076078a04b`。对验证过
PID 和启动标识的 Provider-0 发送 SIGTERM，日志确认 `sessionsDrained=true` 和
`residentsDrained=true`，部署按预期停在 `CHILD_EXIT:provider-0:0`，10 个进程均非强制
退出。本轮未出现 `EPOCH_COORDINATOR_RETIRING`，作为共享执行模式的实跑关停见证保留。
回执前缀 `p256-cores3-shared-role-application-executor-cold-close-`。

归档两次正常关闭后的四份 Provider 日志并复核解压 SHA-256，释放 622,989,312 B，沿用
现有日志归档回执。保留原始内核事件、制品摘要、模型参考和关闭回执。

### 共享执行模式下的根包任务排序对照

沿 `NdnsfCollaborationDependencyIo::PrefetchQueue::dispatch → makeNetworkIo` 核对
`neededByStep`。已安装的共享执行者仅把 `task.run` 送入 Core 普通 handler 队列。候选把
完整任务送入既有 role 就绪队列，让等待中的算子可在一次选取中优先处理对应的 ready
对象，后续选取恢复 FIFO 顺序。`origin/KVCache@8027f6c6b5e9` 的旧调用链无等价共享
调度入口。现有独立和同步处理路线沿用各自队列。

`scripts/build-safe.sh build --targets=native-sampling,di-native-provider` 增量构建
52.723 s。`native-sampling` 22 项、422 条断言通过，新增断言让已入队的第二项在 handler
普通队列满时变为 needed，验证实际完成顺序为 `2, 1, 3`。安装候选只换 DI 与 Provider，
其余七项摘要与前一个原队列候选一致。探针仅追踪内核 exec、fork、exit，沿相同
拓扑、预算、签名及四轮 P256 配置运行。配置 SHA-256
`fede890a7a007011edadb66e48dad3c17340cc9b1fb9980fabf1dd17a320a2da`，boot
`f3945b7ec6c345d08f1442b0a9c72fbf`。预热 64.687 s、四轮 **218.213 s**，128 个输出 token、
各轮前缀和 checkpoint 独立校验通过，11 个进程均非强制退出。内核事件确认两端全程
同时存活峰值各 3，283 组采样峰值一致，真实亲和为 `0–2` 和 `3–5`。运行期接入端
NetEm 回读 99 µs、0 随机抖动、0 已统计丢包。原始回执前缀
`/var/lib/spec259-t002/t003-wired32-ecdsa-20261202/p256-cores3-shared-role-demand-order-traced-`。

紧接着以原共享执行制品和普通 handler 队列运行相同追踪。两次配置仅更换各自运行目录
和安装清单内容。原队列 boot `8573a5d7eb854b259aacdb0321f319f8`，配置 SHA-256
`95f380ee685815a8db89f52af19de3cc964495445fb354fe730ba7670b6d155e`。原队列四轮同样通过
128 个 token、四轮前缀和 checkpoint 校验，11 个进程非强制退出，内核峰值仍为 3。

| 相邻运行 | 预热 s | 四轮 s | 根包平均排队 ms，两端 | 发布完成至远端 ready P50/P95 ms | 两端 Provider CPU s |
| --- | ---: | ---: | ---: | ---: | ---: |
| role 就绪队列优先候选 | 64.687 | 218.213 | 12.473 / 11.972 | 20.067 / 56.024 | 45.523 / 50.462 |
| 原普通 handler 队列 | 48.745 | 145.550 | 4.720 / 4.525 | 11.798 / 29.367 | 43.069 / 48.052 |

两组各匹配 14,784 条同名 partial，分别保留 1 / 2 条负区间。两组各端均有超过 98% 的
根包任务在实际执行时已标记为需要，按该标记重排的机会有限。延迟变化涵盖预热和远端
传输，因此该相邻对照不能独立证明排序造成的延迟比例。优先候选未显示净收益，源码
恢复到已有三线程通过回执的 Core 普通 handler 提交。继续验证标准拓扑的唤醒与相等待
边界。原队列回执前缀 `p256-cores3-shared-role-demand-order-control-traced-`。归档两个已停止
样本的原始 Provider 日志并复核解压 SHA-256，释放 622,764,032 B。

### 共享三线程候选的 KV 数值对照

沿 `di-native-provider --capture-complete-kv-state → OnnxKvStateProbe → multiturn-oracle
--model-reference --require-exact-conversation` 核对独立模型比较入口。用保留的原队列
候选另跑两轮，每轮输入 32、生成 4，目的为数值诊断。独立参考源和分布式制品不变，
每个 Provider 的单请求记录额度为 512 MiB。首轮同时在采样 rank 请求 logits。

boot `76fb00b0eecd42fe9ffb7a9908f5f5fd`，回执前缀
`p256-cores3-shared-role-exact-kv-`。采样 rank 在第一次 prefill 报出
`complete qualification tensor exceeds element bound`，随后 Requester 退出 1，
10 个进程均非强制退出。状态采集器对完整张量使用 131,072 元素上限，现有端点在
选择完整 logits 时复用该上限。失败发生在 oracle 数值比较之前，保留该捕获边界。

保留 32 输入 / 4 输出的两轮负载，关闭 logits 采集并保留完整 KV 采集，boot
`56119d6d35854815ab06fa38bb54db7b`、配置 SHA-256
`cb3508e387adae7fe7a9d2ab39018cbf0c21f1d311da460ecdccaa652c4b9eb1033d3076078a04b`。
Requester 两轮完成，10 个进程均非强制退出，36 组采样的峰值各 3。原生数值 oracle
在第 0 轮预填充首次报告 rank 0 的 `past_key_values.11.key` 元素索引 `7667` 超出容差。
该索引按参考张量的平坦布局计，报错顺序不能用于推断最早出现差异的算子。

给已有 oracle 的首个 KV 比较失败补充观察值、参考值、绝对误差和容差，在相同 Core/DI
安装制品下从保存的 captures 离线复现，未重跑模型服务或改变容差。观察值
`0.07502751052379608`，参考值 `0.07504543662071228`，绝对误差
`1.792609691619873e-05`，容差 `1.750454366207123e-05`。该短运行尚未通过 KV 数值资格，
未取得 logits 数值对照。回执前缀 `p256-cores3-shared-role-exact-kv-state-`，增强后
的离线错误记录为 `oracle-diagnostic.err`。源码恢复普通队列后增量重建通过，DI 和
Provider 的 SHA-256 与原队列控制组完全相同，22 项现有聚焦回归通过。
两次已关闭的数值诊断共 616 个原始捕获文件已压缩归档并逐成员核对，释放
339,439,616 B，沿用现有归档回执。原配置、部署退出、参考结果和错误保留在原路径。

#### 首轮预填充的完整 KV 误差范围

保留全部已有容差及失败判定。独立 oracle 在首个失败 epoch 继续检查同一步的全部 KV
分片，再以原首条误差及逐分片计数拒绝。复用同一 2 rank 部署的归档，临时解包并验证
两个 capture 的 SHA-256，依原路径离线重放；没有重新执行 Provider。

首轮预填充比较 **1,835,008** 个标量，**2,374** 个超出容差，涉及 56 个 KV 张量中的
39 个，以及 112 个 rank 分片中的 70 个，最大绝对误差 `2.563297748565674e-04`。
编号最小的超差层是 **第 2 层**（零起始），两端 `past_key_values.2.key` 分片各 1 个值
超差。第 0、1 层全部值在容差内。第 11 层只是按张量名遍历时最早报告的元素，首个
导致差异的算子仍需沿计算路径追溯。
原始回执 `p256-cores3-shared-role-exact-kv-state-oracle-epoch-diagnostic.err`。

同一源模型、相同两轮 32-token 输入、每轮生成 4 token 的单 Provider 数值对照沿用
已安装的共享应用执行者候选和 RSA 控制配置。绑核掩码为 `0,1,2`，两轮输出共 8 token，
前缀长度为 36、72。独立完整模型参考通过，比较 **29,818,880** 个 KV 值，最大绝对误差
为 0；logits 比较数量为 0。9 个进程退出码均为 0，无强制终止。应用进程采到 4 个线程，
本次带完整 KV 记录且签名配置不同，耗时不用于三布局配对。结果将数值差异收敛到 TP
路径，尚需比较前两层的计算中间值才能确认首个差异算子。
原回执 `t003-wired32-full-20261202/p256-cores3-single-role-exact-kv-state-oracle.log`，
boot `4d511e6da0d0420db45caf486dc78da9`，配置 SHA-256
`bc4aaa24d2d2eac75e38d3c1a4ecf94ea0838494f2e0ed408a984486e4ce2f96`。
单端原始捕获共 134 个文件，逐成员校验后归档，释放 318,236,790 B；归档 SHA-256
`b7577a83ffcbefa45482453e3c5f3c6a5ee659b799a9e39bde25c3577d904910`。
旧 [Spec 224 数值归因](../../224-tensor-parallel/evidence/implementation.md#第-96-轮kv-差异的归因结论子-agent-调查--主-agent-复核)
在另一冻结输入上观察到 K 轴切分的 O/down 投影与整模型采用不同 FP32 累加顺序，以及残差
路径传播误差。此次首个失败 epoch 采用不同输入和独立比较判据。后续将复用已有 O/down
真实激活检查，确定本次是否在同一边界首次分歧。

### 历史最快 TP 样本与当前候选

复查 `/var/lib/spec259-t002/` 可读的已完成双 Provider TP 四轮运行回执，共 111 份。
下表按计时 Requester 启动至退出的 `requester.wall_seconds` 取值。所列运行均有独立
模型参考、128 个输出 token、前缀 64/128/192/256、checkpoint 认证及 11 个非强制退出
回执。严格完整 KV 和 logits 数值资格另见前节。两端的 P-256 Data 签名与已发布材料保留。

| 条件 | 暖态四轮 | 实际核掩码、线程 | 解码 partial 发布完成至远端 ready P50/P95 | 两端根包平均排队 |
| --- | ---: | --- | ---: | ---: |
| 角色绑定索引，历史最低 | 54.648 s | 两端均为 `0–5`，计时期间单点 28/27 | 2.056 / 3.227 ms | 无此计数 |
| 三核，省略 NetEm 的链路诊断 | 55.642 s | `0–2` / `3–5`，峰值 5/5 | 1.149 / 2.505 ms | 0.071 / 0.063 ms |
| 三核，标准拓扑，已入队读取关闭修复 | 57.840 s | `0–2` / `3–5`，峰值 5/5 | 2.043 / 3.252 ms | 0.053 / 0.048 ms |
| 三核，标准拓扑，独立 role + 共享 handler | 58.418 s | `0–2` / `3–5`，峰值 4/4 | 2.085 / 3.402 ms | 0.063 / 0.060 ms |
| 三核，标准拓扑，共享 role + handler，内核生命周期跟踪 | 116.688 s | `0–2` / `3–5`，内核峰值 3/3 | 4.175 / 27.861 ms | 3.079 / 3.087 ms |
| 同一三线程候选，关闭内核跟踪 | 145.063 s | `0–2` / `3–5`，采样峰值 3/3 | 11.655 / 27.578 ms | 4.441 / 4.582 ms |

延时按每次运行的完整 Data 名双端匹配，仅取非预填充的 14,336 条 TP partial，排除
token 反馈。保留负区间的原值，正区间取时间并集。58.418 s 与 145.063 s 两次的解码
发布完成到远端 ready 并集为 29.154 s、104.465 s；该并集可与计算重叠。对应 ORT
`onnx-run-envelope` 的两端线程 CPU 为 7.423/12.129 s、7.823/12.797 s。历史快样本
的 ready 与 ORT 数字表明恢复就绪任务及时推进更值得优先验证。两份制品之间包含多个
变更，且相邻对照观察到宿主链路和唤醒长尾，单次时间差无法分摊给某个变更。

54.648 s 样本采用已发布模型、独立预热、标准 P-256/UDP 路径和有界预取；Selection 内
复用依赖索引和派生端点，四轮角色绑定 CPU 从两端的 2.393/2.253 s 降至
1.776/1.661 s，邻接对照 55.010 s。P-256 的同制品签名对照也主要改善发送端，
见[签名诊断](#30-秒目标的传输边界)后的原始配对。57.840 s 到 58.418 s 换掉一个
独立取包执行线程时，根包排队仍在约 0.06 ms。进一步共享计算和完成处理后达到线程
上限；需要逐段测量实际的唤醒及服务时序。零延迟与无 NetEm 的结果只用于诊断链路。

各条回执位于 `t003-wired32-ecdsa-20261202/`，按表顺序使用 `p256-role-index-`、
`p256-cores3-shape-no-netem-`、`p256-cores3-queued-ready-retirement-repeat-`、
`p256-cores3-shared-collaboration-handler-untraced-`、
`p256-cores3-shared-role-application-executor-traced-`、
`p256-cores3-shared-role-application-executor-` 前缀，包含 up、oracle 和采样记录。
第四、六行的 Core、DI 与 Provider 暂存文件摘要已复核匹配，可直接作为诊断对照制品。

同轮检查旧 `tp-tests` 与当前 DI 的 ABI 失配。磁盘预检拒绝首次构建，逐成员验证归档
两套已结束的旧暂存，释放 658,571,264 B 后以 `scripts/build-safe.sh build -j1
--targets=tp-tests` 重建，57.019 s。加载当前候选运行真实 ORT 小图、两项 Named Data
交换和等待期间其他 role 可进展共四项，156 条断言通过。原 C8 的
`TwoWorkersRunAllLayersAndSampleAToken` 复现同两条数值断言失败，超容差量分别为
`2.5406208448112009e-05`、`7.2917118668555376e-07`；日志
`/tmp/ndnsf-spec259-warmup/t003-cpu-placements-tp-c8.log`。小图和 Named Data
分别测得，通用非 Qwen/非 INT4 的同路径覆盖仍待完成。

#### 同机反序复测四线程与三线程

四线程快版的四个缺失安装件从已验证的 `candidate-core-fetch-ready.tar.zst` 恢复。
逐文件按两次历史安装回执复核九项摘要，独立挂载后均通过部署检查。两版只使用同一
配置模板，除独享状态和证据目录外逐项相同。通过安装的 `ndnsf-di cluster up
--timeout 900 --timing --warmup-first-turn --cpu-placement …` 在同一宿主 boot 执行
快版→当前版、当前版→快版。每轮用对应原生 oracle 认证 128 token 和四轮 checkpoint，
11 个进程退出码均为 0，无强制关闭。所有运行实际绑核 `0–2` / `3–5`，计时开始时
六个接口的 `tc` 回读一致，两个 Provider 双向 99 µs、Requester 双向 2 ms。
沿用历史 `--timing` 日志设置，本表用于诊断。

| 顺序 | 部署 boot | 暖态四轮 | 峰值线程 | 根包平均排队 ms，两端 | 发布至 ready P50/P95 ms | 解码区间并集 s |
| --- | --- | ---: | --- | --- | --- | ---: |
| 快版 | `2e8826834b0d4814ab316d3f896c30cb` | 67.849 s | 4/4 | 0.091 / 0.083 | 2.199 / 4.499 | 31.734 |
| 当前版 | `f54d3167964347388e6889579843719b` | 67.065 s | 3/3 | 0.373 / 0.368 | 2.437 / 4.055 | 26.886 |
| 当前版 | `07609828d63241fbbfe44d76ec997cf6` | 98.764 s | 3/3 | 2.136 / 2.003 | 2.972 / 24.425 | 58.318 |
| 快版 | `24d4672eb3ef49cdbad5628716abf457` | 62.436 s | 4/4 | 0.061 / 0.067 | 2.151 / 3.798 | 29.911 |

每轮匹配全部 14,336 条非预填充 partial。三线程版最快行比同组快版快 0.784 s，反序
组慢 36.328 s。三线程版相同制品两行之间相差 31.699 s，与解码发布至远端可用并集
增加的 31.432 s 同量级。较慢行的 ORT CPU 为 7.832/13.383 s，较快行
为 7.918/13.713 s。根包通知到提交平均不足 0.002 ms；较慢行抬高的是提交到开始和
远端可用时间。两端负载较高的应用线程在计时采样区间实际消耗 34.159/39.675 s 和
34.297/40.036 s CPU，各线程在 OS 运行队列另等约 3.1–4.8 s。按现有日志设置，单靠
缩短网络等待无法令单线程的应用工作在 30 秒内结束。

原回执与计算结果存于 `t003-wired32-ecdsa-20261202/executor-contrast-20261203/`；
汇总为 `ab-ba-summary.jsonl`。正式配对与完整数值资格仍待验证。

同一三线程制品保持上述配置，仅去掉 CLI 的 `--timing`。boot
`f90fb3c0dc8b4e398b20af6ad93b6120` 完成暖态四轮 **75.592 s**，峰值采样 3/3，
两端最忙应用线程占用 **31.527/36.492 s CPU**，ORT 为 7.815/12.901 s。根包平均排队
0.871/0.860 ms，解码发布至 ready 的 P50/P95 为 2.612/13.387 ms，并集 41.432 s，
14,336 条依赖全部匹配。独立 token、四轮 checkpoint 与 11 个非强制退出均通过。
原生聚合统计仍可用，日志开关的墙钟效应需配对判断。这次低日志运行里最忙应用线程本身
仍超过 30 s CPU。回执为 `05-current-quiet/`，汇总为 `quiet-summary.jsonl`。
四组已停止运行的八份大日志已压缩归档并逐份解压核对 SHA-256，
释放 1,240,158,208 B。原始日志映射保存在既有归档回执。

同配置用 `perf record -e cpu-clock -F 99 --call-graph dwarf,4096` 对两个 Provider
在计时请求内采样 25 s，不开详细日志。boot `508ad99df3544029bae92aeba7174791`
暖态四轮 **60.828 s**、两端采样峰值各 3，仍通过独立 token、四轮 checkpoint 和
11 个非强制退出。Perf 收到 3,358 个样本、无丢失；其中 610 个叶节点为 `do_epoll_ctl`
（18.17%，均在应用线程）。277 个栈沿 `satisfyPendingImsInterestsLocked →
enqueueDataOnFace → ndn::Face::put → scheduler::post_immediate_completion`，
另一类代表栈来自 `startCollaborationSignedExactDataBatch → post_immediate_completion`。
这说明发 Data 和启动精确读取的 Face 唤醒是当前候选可测的 CPU 成本。后续只在成批
已就绪工作上试验减少独立投递，分别核对唤醒次数、首包等待和四轮时间。此带采样运行
用于归因。首个候选改动前先核对安全验证、取消和 Face 线程归属。
`06-current-cpu-profile/` 保留 `provider.perf.data`、`perf-report.txt` 和
`epoll-callers.txt`，汇总为 `cpu-profile-summary.jsonl`。

### Core 多包 Face 唤醒合并、应用热路径减负与三线程边界实测

沿 `06-current-cpu-profile/provider.perf.data` 做 `perf report --stdio --children --call-graph none --sort dso,symbol --percent-limit 1.5` 含子调用热点排行，确认三线程安静模式下的主要 CPU 构成：
- 跨线程 Face 唤醒与内核态锁争用：`do_epoll_ctl` `18.17%`、`__lock_text_start` `14.98%`、`exit_to_user_mode_prepare` / `sysvec_call_function_single` `10.60%`（合计 **`43.75%`**），另加 `futex` / `futex_wake` `8.99%` 与 `unix_stream_sendmsg` `6.16%`。
- 用户态堆分配与 URI 解析：`operator new` `10.93%`（`_int_malloc` `6.28%`、`_int_free` `3.07%`），`ndn::Name::Name` / `Component::fromUri` / `parseUriEscapedValue` 占 **`5.90%`**，`OnnxRuntimeModelRunner::runtimeMetricsSnapshot` 单独占 `0.39%`。

在保持每端 3 线程上限（Face + 共享 handler/role + OpenABE）、原安全/签名/授权与异步取消契约不变的前提下，分边界实施并验证了以下优化：
1. **Core 侧多包 Face 唤醒合并**（`ndn-service-framework/ServiceProvider.{hpp,cpp}`）：在 `publishOwnedExactData`、`replayCollaborationOwnedExactData` 与 `replayManifestAuthenticatedExactData` 中批量收集本批命中的 pending IMS 待发包，在 `enqueueDataOnFace` 对多包批次合并为单次 `boost::asio::post(face.getIoContext(), ...)`（单包保持直发不增队列跳）；`startCollaborationSignedExactDataBatch` 中 `refill` 改 `boost::asio::dispatch`，并仅在 `attempt > 1` 或已终结时调用 `cancelPending` 跳过空 handle 投递。
2. **DI 应用线程热路径 CPU 减负**（`NativeModelRunner.{hpp,cpp}`、`NativeProviderRunnerReuseCache.cpp`、`native-entry-runner.{hpp,cpp}`、`ProviderRoleWorker.{hpp,cpp}`、`NdnsfCollaborationDependencyIo.cpp`）：
   - 增加 `NativeModelRunner::lastBackendExecution()` 与 `NativeEntryRunner::lastBackendExecution()`，替换 `ProviderRoleWorker::runSealedSteps` 中每步调用 `runtimeMetricsSnapshot()` 遍历 58 个子 runner 的全量汇总（4 轮消除 ~44 万次无效子 runner 快照）。
   - `publishOutput` 以紧凑长度前缀序列化替代 35 字段 `nativeCanonicalJson` 冲突指纹，未压缩时直接复用 `payloadDigest` 消除每端 7,392 次重复 SHA-256。
   - `runSealedSteps` 在 `SealedStepIndex` 建立 `inputTimingIndexByScope` O(1) 索引替代每步 2 次 `std::find_if` 线性扫描，并消除每步重复 `std::getenv`。
   - `NdnsfCollaborationDependencyIo` 在 `validateTensorReference` 一次解析并返回 `plannedName`/`manifestName`/`producerName`，静态常量化 N5/legacy 组件名，将发送端和接收端每条 partial 的 `ndn::Name` URI 解析从 6–7 次降至 1 次。
3. **负例验证与回退（`08-face-piggyback-quiet`）**：试验将 2-ahead 预取启动闭包暂存并搭车下一次 `publishOutput` 共用同一次 `boost::asio::post`。实测将单包 `Face::put` 放入外层 `post` 会把关键 Data 的真实发送推迟至预取启动之后，导致根包排队升至 `3.195 / 3.004 ms`、解码发布至 ready P50/P95 升至 `10.121 / 28.251 ms`、四轮退化至 `129.847 s`。已完整回退该搭车改动。

**聚焦回归验证**：
- `exact-data-wire`：16/16 通过（`*** No errors detected`）。
- `async-ack-lifecycle`：41/41 通过（`*** No errors detected`）。
- `native-sampling`：213/213 通过（`*** No errors detected`）。
- `spec242-hybrid-cut-tests`：全部非 Qwen / FP32 真实 ORT 多端口子图回归（含 `GenericMixedSourceEntriesMatchTheCompleteOriginalGraph`、`VersionTwoSumPreservesSharedMembersAcrossPortAliases`、`FiniteAttentionUsesIndependentGlobalQueryAndKeyStatistics` 等）全部通过（`*** No errors detected`）。
- `tp-tests`（真实 ORT / Named Data / 非 Qwen 小图与全栈）：`TinyRankArtifactRunsAStepThroughTheRealFactory`、`TwoProvidersExchangeAPartialOverNamedData`、`TwoProvidersExchangeTwentyEightLayersOfPartials`（`crossed=56 matched=56`）、`LatePartialFailsTheUnitInsteadOfReducingASubset`、`AStepWithTwoRemoteContributionsKeepsBothAcrossItsWaits`、`CancellationTerminatesTheUnitExactlyOnce`、`BothTensorParallelUnitsRunATokenEpochThroughTheCoordinator`、`TheRealOProjectionAgreesWithItsTwoShards`、`TwoProvidersRunTheFullStackOverNamedDataAndSample`、`CoordinatorDrivesOneEpochWithARealAssembledStepTemplate`、`AssembledRankTablesRunThroughTheRealRunnerAndSumToTheReference` 全部通过。其中 `TheRealOProjectionAgreesWithItsTwoShards` 实测 `rank 0/1 real GQA vs full slice: worst=0`、`double-reassociation=4.44e-16`、`full32-vs-conditional64 worst=4.61e-6`，与 Spec 224 的 K 轴 FP32 累加顺序差异归因一致。

**三核 R0 安静模式（无 `--timing`）隔离安装实测对比**（均在 `0–2`/`3–5` 亲和、99 µs 标准链路、峰值线程 3/3、独立 oracle 128 token + 四轮前缀 64/128/192/256 + checkpoint + 11 进程非强制退出条件下记录；目录 `/var/lib/spec259-t002/t003-wired32-ecdsa-20261202/executor-contrast-20261203/`）：

| 运行标签 | 制品 | boot ID | 四轮墙钟 | 应用线程 CPU (P0 / P1) | ORT CPU (P0 / P1) | 根包平均排队 ms | 发布→ready P50/P95 ms | 备注 |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | --- |
| `05-current-quiet` | 原三线程基线 | `f90fb3c0...` | 75.592 s | 31.527 / 36.492 s | 7.815 / 12.901 s | 0.871 / 0.860 | 2.612 / 13.387 | 空闲窗口基线 |
| `07-face-cpu-opt-quiet` | Core Face 批量 + DI CPU 减负 | `6f6780fa...` | **64.283 s** | **29.894 / 35.381 s** | 7.704 / 13.179 s | **0.410 / 0.454** | **2.456 / 4.509** | 较 `05` 快 11.309 s (−15.0%)，P95 降 66% |
| `08-face-piggyback-quiet` | 2-ahead 搭车试验（已回退） | `1847f3ea...` | 129.847 s | 30.483 / 36.097 s | 7.949 / 13.511 s | 3.195 / 3.004 | 10.121 / 28.251 | 单包延迟放大，已回退 |
| `09-name-reuse-quiet` | `07` + `ndn::Name` 复用 | `d305ed67...` | 119.559 s | 36.374 / 42.710 s | 8.744 / 14.874 s | 2.317 / 3.169 | 5.775 / 23.989 | 后台 `waf build -j2` 并发抢核污染，不采信 |
| `10-name-reuse-clean-quiet` | 同上 | `f0ce2e62...` | 失败 | — | — | — | — | 轮 1 `ACK_CLOSED: DI_NATIVE_NO_FEASIBLE_CANDIDATE`，11 进程非强制退出 |
| `13-name-reuse-clean-quiet` | 同上 | `939cbbb5...` | 95.232 s | 34.495 / 40.527 s | 8.640 / 15.009 s | 1.545 / 1.736 | 3.376 / 17.014 | 宿主机负载期（ORT 与 `runQueue` 同步抬高） |
| `14-baseline-quiet` | 原三线程基线（紧邻 `13`） | `d208cecc...` | 82.577 s | 34.342 / 40.395 s | 8.396 / 14.666 s | 1.004 / 0.937 | 2.726 / 13.269 | 紧邻对照：非 ORT CPU `25.95/25.73 s` vs `13` `25.86/25.52 s` |
| `pair1-baseline` | `/usr/local` T001 冻结基线 | `0024155a...` | 72.694 s | 峰值线程 **76 / 75** | — | — | — | 新版 oracle 离线校验 `SPEC220_CPP_MODEL_REFERENCE_PASS` + `ZERO_NONFORCED` |
| `pair1-candidate` | `candidate-name-reuse`（紧邻 `pair1-baseline`） | `ec946af3...` | **66.919 s** | 峰值线程 **3 / 3** | — | — | — | 较 T001 基线快 5.776 s (+7.95%)，线程从 76/75 压至 3/3，oracle 通过 |

保留候选暂存目录 `/tmp/ndnsf-spec259-warmup/candidate-name-reuse/usr/local/`（Core SHA-256 `5c3b83082536736f4b8430411509c68b89af5f73e73591150f02b330ff7c36fe`，DI SHA-256 `55701d3d6767a87ad15d7a8a93618a2111c52f0e9162ccf21dd016ee03c57b95`，Provider SHA-256 `523a56c9eafe887459dbffc9cf74c900fc2fedf927199339ae57903387c7c0a2`）。实测同时明确了当前环境与架构下 30 秒目标的剩余物理上限：
1. 三线程预算中 OpenABE 外部库常驻占用 1 线程（64 s 计时窗内仅消耗 `9.3 ms` CPU），迫使全部 ORT（`13.2 s`）与 14,784 次收发/安全/归约（`~22.2–25.5 s`）串行落在同一应用线程上，单线程总 CPU（`35.4 s`）已超过 30 s 墙钟目标。
2. 虚拟机内核态跨核 `do_epoll_ctl` + `__lock_text_start` + `sysvec_call_function_single` 合计占 `43.75%` CPU；0 ms NetEm 诊断对照比 99 µs 对照快 `42.077 s`。这些样本确认了当前候选的开销，尚未量化可消除的比例。正式配对仍使用 99 µs，三线程预算保持原验收口径。

#### 预取启动前撤销的回归复核

2026-12-03 16:22 -06:00。用当前 Core/DI 制品复现
`CurrentLargeFetchRejectsMissingExpiredOrCancelledFenceBeforeIo` 的两处失败。
KVCache `8027f6c6b5e9` 的原夹具在第二次谓词调用时返回 false，之后又返回 true；
当前 `ProtectedBlobBodyRead::begin` 在 Face 开始取包前再次检查，worker 等待期间也会检查。
这会将夹具已模拟的撤销重新变成有效授权。夹具改为在 Face 启动边界一次性撤销，
断言确实到达该边界、读取失败、没有新增该来源的 Interest，并保留撤销后的 pending
和无关并发读取检查。此次仅修正夹具。

`scripts/build-safe.sh build --targets=prefetch-transport` 通过。单例连续三次通过
（每次 22 条断言）。启用 `NDNSF_DI_PREFETCH_REUSE_PROBE=1` 后整套 **91/91 项、
9,028/9,028 断言**通过。复用线程探针在 129 次读取中新建线程数为 0。
Core 和 DI 的 SHA-256 与 `candidate-name-reuse` 相同。日志为
`/tmp/ndnsf-spec259-warmup/t003-prefetch-fence-resume.log` 和
`/tmp/ndnsf-spec259-warmup/t003-prefetch-transport-resume.log`。

#### 固定 32-token 首轮输入的 O 投影与 KV 对照

2026-12-03 16:26 -06:00。在 C++ 两 rank 夹具中复用四轮部署的首轮
`inputs/turn-0-input.bin`（SHA-256
`2f426e5dd87e27164d10b1dfddc4f5666bba46bf37154ec3fcf19fe1b02b146c`），
由现有 tensor bundle 解码器读取 32 个 ID。该模式对首 token 使用相同输入的未切分
ONNX 模型作为独立参考。默认 24-token 历史夹具与它的已记录输出保持原口径。

| 边界 | 32-token 原生诊断 |
| --- | --- |
| Layer 0 嵌入、位置、mask 和当前序列长度 | 两条路径的可见输入相同 |
| Layer 0 K/V | 两 rank 的合并状态对未切分模型，最大绝对误差为 0 |
| Layer 0 O 投影 | 同一输入在未切分入口重放最大误差为 0；真实 rank 部分量经 SUM 后对未切分最大绝对误差为 `5.00679e-6` |
| MLP0 残差 | 最大绝对误差为 `5.00679e-6` |
| Layer 25/26 K/V | 用各 rank 自己实际接纳的输入重放，8 个同输入分片最大误差均为 0 |
| 首 token | 两 rank 与独立参考同为 `785` |
| 历史 C8 数值断言 | 1,835,008 个状态值中，两端各 1 个值超 C8 容差，均在第 27 层 V |

偏差在未经过 MiniNDN 的同一模型计算中也能复现。该结果将目前观察到的最早偏差定位在
第 0 层切分后的 O 投影输出，尚未证明所有实网差异均来自这一路径。C8 的原数值判据
和安装版 oracle 的更严格判据各自保留。两次原生诊断均返回 201，仅各有两条 C8 数值
断言失败。分别通过 1,968,108 和 1,476,587 条其余断言。

构建用 `scripts/build-safe.sh build --targets=tp-tests`。运行前用 `ldd` 确认链接到
候选 ABI；默认加载 `/usr/local` 会在 `lastBackendExecution` 的符号解析处失败。
执行时设置 `LD_LIBRARY_PATH="$PWD/build"`、
`NDNSF_TEST_CANONICAL_MODEL_DIR` 及
`NDNSF_TEST_TP_BENCHMARK_INPUT=<turn-0-input.bin>`，选择
`TensorParallel/PlanAndPlacement/TwoWorkersRunAllLayersAndSampleAToken`。
日志在 `/tmp/ndnsf-spec259-warmup/t003-c8-resume-{benchmark,frozen}.log`。

在同一首轮输入上，用原始 ONNX 权重对 56 个 O/down `MatMulNBits` 仅按输出通道分成两份，
每份保留完整输入宽度，在单进程图内拼接输出。CPU ORT 1.26.0、单核、同一 BASIC 选项下，
与原始图逐值比较 **1,835,008 个 KV** 和 **4,861,952 个 logits**，差异均为 0。
这验证了完整 K 投影对该样本的数值行为，仍需单独验证分布式实现。若每 rank 只保存一半
输出权重，必须在投影前拼接激活、投影后拼接结果。按当前几何，逐 token 每层每 rank 的
FP32 张量负载预计由 8 KiB 增至 14 KiB，依赖交换由两次增至四次，未计分段或签名开销。
这个代价与 30 秒目标直接相关，当前生产切分保持原状。
复现实验用 `/tmp/ndnsf-spec259-face-wake.jwvDQBMm/projection/` 的
`column_split.py`、`compare.cpp` 和 `projection-results.txt`；
派生图 SHA-256 为 `ae3af121711e600627c615ef5deb17a5d08c14397ba2e6afe01a8548bb3636a5`。
模型 sidecar 的临时硬链接已删除。

#### 当前候选的 Face 唤醒诊断

2026-12-03 16:35 -06:00。标准链路上复用 `candidate-name-reuse` 及四轮输入，
关闭详细日志，在测量开始至少 8 s 后触发 25 s CPU 栈采样。部署配置
`2a7285ec18bfed434886e508cea648a55ee056b71f6d893ab4a66b6d26285cab`，
部署 boot `0508887e06884b1badc846209dbd84a1`。暖态四轮 118.726 s，128 个输出 token
和 checkpoint 参考通过，11 个进程全部非强制退出。峰值各 3 线程，核掩码
`0–2`、`3–5`。两个最忙应用线程按采样端点计 CPU 为 34.686 和 40.770 s。
带采样的墙钟仅用于本次诊断。

1,890 个栈中有 210 个含 `do_epoll_ctl`，105 个来自 `enqueueDataOnFace`，
102 个来自 `startCollaborationSignedExactDataBatch`。未在这些栈中观察到调度器定时器注册。
同一 VM 上以两个固定核心、每用例 20,000 次、三对交替顺序比较单次 Asio 唤醒与
`eventfd` 描述符。Asio 的中位数范围为 17.47–18.69 µs，`eventfd` 为
19.09–20.21 µs。P95 分别为 31.99–40.55 µs 和 35.58–44.58 µs。
该隔离诊断未发现替换唤醒机制的收益，未给 Core 新增队列。

生产采样回执位于 `executor-contrast-20261203/resume-name-reuse-cpu-profile/`；
保留 `provider.perf.data` 供持续归因。隔离诊断源和结果在
`/tmp/ndnsf-spec259-face-wake.jwvDQBMm/wake.cpp`、`results.txt`。

随后的安静诊断 `sc003-paired-20261203/resume-diagnostic-candidate/` 复用同一候选，
四轮 93.221 s。部署 boot `bca16f33069f44318971762b56ade9f5`、配置 SHA-256
`2acb6be5a7f695de65bc711b9ed5d8fdb3537830f8eb859b7e26f9b1faa52fe5`。
独立参考确认 128 个 token、四轮 checkpoint 和前缀 64/128/192/256，两端各峰值
3 线程，11 个进程全部非强制退出。未给该样本配同窗基线，不计入正式七对。

#### 原始基线复核与投影精度对照

同一 Linux boot 补跑 T001 原始安装基线，回执位于
`sc003-paired-20261203/resume-diagnostic-baseline/`。原始 DI SHA-256
`eb7b0f65797085a5d2c6162c145386b4c03a729789e079f3a2f4404f41864c27`。
四轮暖态 129.287 s，两 Provider 线程峰值 76/75，11 个进程非强制退出。
旧安装自带 oracle 在 `deployment-minindn-actor-namespace` 拒绝读取当前回执。
保留该失败，用候选的 `multiturn-oracle` 及配套库对已停止运行的原始状态做离线校验，
得到 `SPEC220_CPP_MODEL_REFERENCE_PASS`、checkpoint 认证及原清理回执，生成 128 token。
独立校验日志为 `/tmp/ndnsf-spec259-warmup/resume-diagnostic-baseline-offline-oracle.log`。
此前 93.221 s 的候选样本比本次原始基线快 27.90%，两次启动未紧邻，故仅作诊断。

仍以相同首轮 32 tokens、CPU ORT 1.26.0 BASIC 和原始未切分模型为参照。仅重写 56 个
O/down 投影，其余原图不变。以下比较使用安装版原有 `1e-5 + 1e-4 × abs(reference)`
容差。

| O/down 运算 | KV 超差 / 1,835,008 | logits 超差 / 4,861,952 |
| --- | ---: | ---: |
| 每 rank 维持原 K，另一半 INT4 blocks 置零，最后相加 | 2,374 | 34,930 |
| 按原 INT4 量化数据反量化，FP64 MatMul 后一次转 FP32 | 2,579 | 39,317 |
| 保持完整 K，按输出通道分片后拼接 | 0 | 0 |

FP64 对照前用原 `MatMulNBits` 与解包权重跑 O0/down0 的 12 个基向量，两处共 24,576
个值相同。保持原 K 形状仍无法消除分片独立累加及最后加和带来的偏差。提高计算精度也无法
使结果通过当前未切分参考容差。两者均未改入生产路径。原 K 形状对照的超差总数与现有
安装版首轮相同，尚需用真正分布式的精确投影方案跑两轮完整 KV。

当前候选的两个跨线程投递点都存在 Asio 回调内再次投递。在相同 VM、固定两个核心、每用例
20,000 次、三对交换顺序的双层 `post` 隔离测试里，默认 `io_context` P50 为 17.99–18.18 µs，
单执行线程提示 P50 为 18.02–19.30 µs，未观察到稳定收益。未改 Provider 的 Face 执行方式。
精度对照脚本与汇总保留在
`/tmp/ndnsf-spec259-face-wake.jwvDQBMm/projection/`，单线程提示的结果为同级
`nested-results.txt`。

再直接链接当前构建的 `sliceNativeOnnxLinearProjection`，用原始权重切出 O/down
的 1:1 和 3:1 输出分片，并在同一 CPU ORT 图中拼接。两种比例均与未切分模型逐值
相同，分别比较 1,835,008 个 KV 和 4,861,952 个 logits。两份分片权重总计
91,750,400 B，覆盖全部 56 个投影。派生图 SHA-256 分别为
`fb404291a2f632f6593c2dae1a80eb234d039744d90127da2792900f9761390d` 和
`cc6dcf0e429bc450d94735cb4f371a46202bbe7647e0a719f9fd9393ba1cd252`。
诊断源及结果为同目录的 `native-split.cpp`、`native-{2,3}-results.txt`。
这验证了可直接复用的 C++ 权重切分操作和两种比例，未执行网络、角色接纳或两轮状态演进。

#### 原始安装和当前候选的两轮 KV 数值复核

两次均以 3 vCPU/Provider、相同的两轮输入和生成参数、相同的标准有线拓扑执行。原始安装
保持其默认线程设置。当前候选沿用三线程配置，安装制品逐文件按前一回执确认摘要。
启动和记录目录分别为 `resume-old-baseline-exact-kv/`、`resume-current-exact-kv/`，
均位于 `/var/lib/spec259-t002/t003-wired32-ecdsa-20261202/`。

| 安装 | 部署 boot | 配置 SHA-256 | Requester 墙钟 | 输出与清理 |
| --- | --- | --- | ---: | --- |
| T001 原始安装 | `7da544e5e6914612848c845f4ce92598` | `438694f2e9a9e442d5eb0b5d0f8571307f6d4c9b71286b5036d5f81fa9937537` | 34.112 s | 独立 token 和 checkpoint 通过，10 个进程非强制退出 |
| 当前候选 | `1aa7c4403b3d4993ab7e707c202db21e` | `d6db72c61dca29e000a5b0595b6981b40556658f5122b8de47483ed4b975728b` | 31.711 s | 独立 token 和 checkpoint 通过，10 个进程非强制退出 |

用同一个当前原生 oracle 和原容差，两次均在 turn 0、epoch 0 报首处
`past_key_values.11.key[7667]` 超差。两份 `strict-oracle.err` 的 SHA-256 都为
`d055f0e184b34e4b3c5d0c4b4030dabe090b55197246fae7ab239da79f57a95b`。
首个失败 epoch 的 1,835,008 个标量中，均有 70 个分片、2,374 个值超差。

原始捕获独立按 role、轮次、epoch 和张量名匹配。两轮 prefill、decode 和最终状态
共 1,120 个张量、29,818,880 个记录值，形状、类型和逐值摘要完全一致。
这确认现有 TP 对未切分参考的数值偏差早于调度优化。短跑的独立完整 KV 门仍未通过。
带采集的墙钟仅录入诊断。比较方法及结果分别为
`/tmp/ndnsf-spec259-face-wake.jwvDQBMm/compare-captures.py` 和 `compare-captures.txt`。
两次捕获分别压缩到各自的 `kv-captures.tar.zst`。校验压缩流并逐成员比较后移除原件，
共释放 648,597,504 B。原始安装归档 SHA-256
`4305879485156d3f5e679d008eeeaf31fe1d37ada71ef4fea95d0ae3422ee76c`，
当前候选归档 SHA-256
`4304a93f933e0df552a09cd7f9b25c4f3938792ef135070f8d1db50ff6423a8b`。

#### 完整累加轴投影的原生组装

在 `spec259@24e5f1183` 当前工作树，`classifyQwenTpFullKEntries` 对真实冻结导出
拆出 28 个 O 和 28 个 down 投影。检查 56 条激活边的输入/输出类型和源图节点覆盖，
改坏 O 的激活来源后分类拒绝。固定 `origin/KVCache@8027f6c6b5e9` 核对 Qwen
entry 分类与投影切片实现，该分支没有这条完整 K 投影路径。
冻结导出 SHA-256 为 `8eb17a80e52cbf79110c881ecf0fcaa5df36304792666e0a50381333f28a6ad5`。

`writeQwenTpEntry` 对独立投影构造按 rank 顺序合并激活的 ONNX `Concat`，保留原 K，
按本 rank 的 N 区间引用连续权重行并切分相同区间的缩放数据。用第 0 层真实 O/down
激活，分别生成 1:1 和 3:1 的双 rank 制品并从文件启动 CPU ORT。24 个输入位置的
98,304 个投影输出标量与原图对应行相同。分片覆盖有空洞时拒绝且不写制品。
另用 3:1 首 rank 组装并加载第 0 层 ATTN、MLP 和第 1 层 ATTN，核对激活导出、
分片输入绑定和 ORT 端口数。加上既有 residual/KV 链回归，三项用例全部通过。

```sh
scripts/build-safe.sh build --targets=tp-tests
NDNSF_TEST_CANONICAL_MODEL_DIR="$model_dir" LD_LIBRARY_PATH="$PWD/build" \
  build/tp-tests \
  --run_test='TensorParallel/PlanAndPlacement/FrozenGraphClassifiesIntoTheEntryTaxonomy,TheRealOProjectionAgreesWithItsTwoShards,ConsecutiveLayersCarryResidualAndKvAcrossTheStepChain'
```

该检查覆盖已组装的投影、前置子图和分片端口。

#### 完整 K 投影的签名计划和冷启动

`splitter.tensor_projection=full-k` 现在经实际 Requester catalog、原生计划及
Provider 制品表组装入口传递。有序分片范围绑定到制品坐标，Provider 从封存输入端口
复原范围并核对自己的 shard。旧投影仍是未选择该选项时的默认行为。
Waf 目标 `tp-tests,DI_NativeRequester,di-native-provider` 成功。三项 C++ 聚焦用例、
38 项 Python 部署准备测试及本地生成器的 3:1 `--tensor-full-k --plan` 检查通过。

实际 MiniNDN 候选的 DI/Requester/Provider SHA-256 分别为
`2fcc93d6e9ad3cc18af986445faa1d9bf8fd883ea7e1e9254435206ffa330aed`、
`fa8f74ca58c6c9d264016a5312772cfbdc50c65dd2436a530cf5d6e659fed5dc`、
`13429ed276c79bbe6466e5e795fb3fa2c8ad03b125d242d655b5c31d2b7819fe`。
运行目录位于 `/var/lib/spec259-t002/t003-wired32-ecdsa-20261202/`。本轮 native
制品用私有挂载并按安装摘要校验，宿主 Ops 使用当前源码 CLI。

| 运行 | 首个边界与处置 |
| --- | --- |
| `full-k-002` | Catalog 角色准备通过。原句柄与新 catalog 不符，Requester 在准备阶段拒绝 `DI_STORED_MODEL_LOCAL_POLICY_MISMATCH`。 |
| `full-k-003` | 为新 catalog 创建 Repo 句柄，模型发布回执为 PREPARED。进入两端冷材料读取后，公用缓存与 Repo 总占用触发 `STORAGE_BUDGET_EXCEEDED:8612027921`。10 个命名 actor 均正常回收。采样时两 Provider 分别绑到 `0–2`、`3–5` 且各三线程。 |
| `full-k-004` | 保持原 8 GiB 运行预算、相同句柄和候选，将已取回的材料移入独立缓存后复测。两端组装整套 entry，并发布第一层 ATTN 分片。首个投影调用无法用 `…GroupQueryAttention/output_0.rank.0` 找到生产者发布的 `…GroupQueryAttention/output_0`，随后退出，全部进程非强制结束。修复在 entry 契约里声明已接纳生产者的原始张量名，由通用 runner 转换为消费子图的端口名。 |
| `full-k-005` | Alias 修复后的隔离安装完成两轮 32 入 / 4 出，前缀 36、72。两端各执行 280 次 ATTN、O 投影、MLP、down 投影，egress HEAD 执行 10 次。10 个进程均以 0 非强制退出。 |

`full-k-005` 的独立 `multiturn-oracle --model-reference --require-exact-conversation 4 2`
退出码为 0。CPU 未切分参考验证 token、checkpoint 和父轮状态，比较 29,818,880 个 KV
标量，最大绝对误差 0.0。部署 boot `9d5b6d39f6d54bed8c980f80e79211a8`，配置摘要
`6b4f0477a6dc5d9f28bd9e0a330a7dc7d057a4d3593c9f2316426ca52dc0a087`。
修复后 DI/Provider SHA-256 分别为
`f44bcb3754496023f5ac29aa391fc7635b5c1fc7f929b707eaf589b39cb0d908` 和
`f4ebd546a46d7e17b1cd40ae16cbb9074c0a3f16ea5462625bf61e4a759cca71`。
该次启用了 KV 收集和细粒度 timing。捕获归档 `kv-captures.tar.zst` 已逐成员对照原件后
替换原始目录，SHA-256 为 `689a51ec41d9d19d151217fec89a43fefb452daa4222097a72bdba576d73718b`。
重新验证时先把归档解压到该运行目录，再复用原 `state.json` 与同版 oracle。

#### 完整 K 候选的四轮暖态诊断

`full-k-warm-001` 复用 `full-k-005` 的制品、Repo 句柄和 Provider 缓存，使用原
R0 拓扑、1:1、三核亲和及原四轮 32 入 / 32 出，独立预热，关闭细粒度 trace 和 KV
采集。计时 Requester 墙钟 **218.883 s**（**0.585 token/s**）。部署 boot
`12280c80540b4d3ab50a25d68c8a0754`，配置摘要
`612f978e18c4758e1e2fabeb5a046399f5775ee58e50f846150d9e7957934af7`。
四轮前缀 64、128、192、256，通过独立 token 和 checkpoint，11 个进程以 0
非强制退出。首次离线校验因两个 checkpoint 权限为 0644 而拒绝，收紧本轮文件至
0600 后重新校验同一字节，回执为 `oracle-private.log`。

对齐两轮短负载的每端角色统计。旧 `resume-current-exact-kv` 只通过 token、
checkpoint 和清理，完整 KV 失败。两次短跑均启用完整 KV 采集。

| 指标 | 原 K 切分 P0 / P1 | 完整 K 切分 P0 / P1 |
| --- | ---: | ---: |
| 解码阶段接收对象数 | 342 / 336 | 672 / 672 |
| 解码阶段入站 Data 字节 | 1,891,340 / 1,882,300 | 3,411,396 / 3,423,757 |
| ORT 调用线程 CPU | 0.900 / 1.472 s | 0.889 / 1.434 s |
| Provider 请求期间进程 CPU | 18.535 / 20.780 s | 30.596 / 33.129 s |

四轮诊断中每端各收到 13,888 个解码对象。历史 `pair1-candidate` 为 7,068 / 6,944
个。两次不是正式配对。后续先在同一短负载上对齐四类交接的已发布、表达 Interest、
验证完成及接纳时点，区分多出来的交接数和单次交接变慢，保持原始数值判据。

#### 完整 K 的交接复核与预填充 manifest

从两轮 32 入 / 4 出的收发记录按完整 Data 名连接。原方案 1,120 条、完整 K
方案 2,230 条 `TENSOR_PARTIAL` 均有匹配的发布和接收。续写依赖超过 99.8% 已在
对端发布前启动读取。旧两类续写发布至 ready 的 P50 为 8.320、8.968 ms，完整 K
四类为 8.559、5.648、8.576、7.395 ms。ready 至 role 接纳的 P50 均在 0.57–0.61 ms。
这组短样本指向两次新增的串行交接。下一轮的对象已提前读取，因此延长预取距离没有
命中这个边界。

完整 K 起初将源图的 `batch_size`、`sequence_length` 原样用于封存端口。
`generationPartialBytes` 只按单会话和标准 `sequence` 轴计算预计编码长度，处理未知
符号时回退到普通传输。此候选按实际单会话形状声明两个轴，并用已接纳的物理张量名
计入编码长度。接收仍依据封存的大小、签名和段散列。

| 两轮短跑 | 预填充分片 | 续写分片 | Requester 墙钟 | 完整 KV |
| --- | --- | --- | ---: | --- |
| `full-k-005` | 446 个均为普通首段内嵌 | 1,784 个均为内嵌 | 51.293 s | 29,818,880 个值，最大误差 0 |
| `full-k-006` | 446 个均启用签名 manifest | 1,784 个均为内嵌 | 50.344 s | 29,818,880 个值，最大误差 0 |

`full-k-006` boot `b21ac464fd1843b1a45cb7815db84d75`，签名 manifest 接收日志记录
446 次证书验证和 7,596 个段的散列验证。四类预填充发布至 ready 的 P50 分别从
34.992、27.570、42.524、28.106 ms 降到 30.382、21.252、33.846、24.410 ms。
两轮严格 oracle 和非强制清理均通过。捕获归档已逐成员比较，SHA-256
`b245507d10d50d761501db690c4b83292ca1a2bd35747b7fe5cc442ad47d7b5c`。
Waf 编译、两项 TP 聚焦检查及 projection builder 的传输契约检查通过。

#### 完整 K 的相邻四轮对照与调用链审查

在同一主机顺序运行 T001 全局安装基线与 `full-k-006` 隔离安装候选。使用两
Provider 的 R0 1:1、每端 3 vCPU、标准有线星形及相同四轮 32 入 / 32 出，分别
预热，关闭细粒度 trace 和 KV 采集。两次均由独立的未切分模型校验 128 个输出
token、四轮前缀 64/128/192/256 及 checkpoint。各 11 个进程正常退出，无残留
网络命名空间或接口。回执在同一证据根的 `full-k-manifest-pair/{baseline,candidate}/`。

| 安装 | 部署 boot | Requester 墙钟 | 生成速率 |
| --- | --- | ---: | ---: |
| T001 原始基线 | `27be6cc0673c4b49ac0bd1fc64e39ff8` | 64.859 s | 1.974 token/s |
| `full-k-006` | `82f627f4c8514738a630a4902a1d014e` | 171.661 s | 0.746 token/s |

候选多用 106.802 s，墙钟为基线的 2.65 倍。这一对只用于诊断，两轮完整 KV
数值与四轮 token/checkpoint 分别沿各自回执认定。当前短跑的额外交接和耗时
落在每层两次新增的串行数据依赖，四轮对照也显示整体仍有明显退化。暂未将全部
差值归因到单一组件。

- 计划和接纳沿 `projectFullKSteps`、`NativeExecutionPlan::validateSteps`、
  `validateFixedProviderOwnership` 和 `configureQwenTpRankSpec` 核对。签名计划
  约束谁可读写哪条边，Qwen 组装只从首层通道端口推导分片宽度，另检查本 rank 的
  范围。应在组装前按封存的 stage rank 顺序核对每层归集端口的通道区间、生产
  rank、算子、层和输出槽位，并在现有 TP 测试覆盖同宽错绑的明确拒绝。
- 张量走 `NdnsfCollaborationDependencyIo` 的授权命名与 `ProviderGroupCoordinator`
  的组密钥 AEAD。大对象验签名 manifest 和成员散列，小对象保留内联。接收还核对
  计划、attempt、round、生产者、消费角色、尺寸上限和截止时间。Worker 接纳贡献
  时核对生成 lineage。缓存命中沿 `NativeProviderHandler` 的当前授权路径。
- `NativeEpochCoordinator` 在本地 KV 提交前完成 token 事件接纳与 peer feedback
  发布。现有正常退出与独立 checkpoint 通过。应在发布与提交之间验证取消时的 peer
  收尾、状态释放及后续尝试隔离，确认不完整轮次无法产出可复用 checkpoint。
- `NativeProviderRunnerReuseCache` 命中时多个租约可持有同一个 runner。
  `NativeEntryRunner` 通过成员记录最近一次后端执行，Worker 在 `run` 返回后分开读取。
  多 worker 并发进入同一 runner 时，这两处访问没有共同的锁。检查同一 Provider
  两个并行请求的 runner 所有权及证据归属，再开放此配置。相邻对照未覆盖这个场景。
- 量测优先覆盖发布前、Face/NFD 传送、签名和接纳至 Worker 的分段耗时。现有预取
  窗口已有大小、并发和超时限制。`ProviderRoleWorker::admitFetchedStepInput` 对
  每个已取输入线性找计时条目，同一执行过程已建 scope 索引。此处及
  `NativeEntryRunner::findEntry` 可在剖析确认占比后优化。

#### 归集 rank 接纳和两端就绪排队复核

`NativeCanonicalOnnxAssembler` 的冷组装和缓存打开都先按封存 stage 的 rank
顺序校验每层 `activation.N`、`merged.N`、`previous_mlp.N`，以及采样端的最终
归集。校验包括生产步骤、层、生产槽位和本地或远端来源。同宽 rank 对调和接错层的
回归均明确拒绝。固定 `origin/KVCache@8027f6c6b5e9` 复核相关实现，该分支没有
完整 K 归集路径。Waf 构建 `tp-tests,di-epoch-projection,DI_NativeRequester,di-native-provider`
通过，新增回归和 projection builder 聚焦检查均通过。

相同安装候选和两轮 32 入 / 4 出均开启原生计时。两次 10 个进程均非强制退出。
开启捕获的两轮逐值独立参考通过，关闭捕获的两轮通过独立 token、前缀 36/72 和
checkpoint。后者的严格 oracle 在捕获目录缺失处拒绝，保留原始回执，另用
只验证输出和 checkpoint 的入口完成对照。以下为两次诊断样本。

| 捕获 | 回执前缀 | Requester 墙钟 | 1,784 条解码发布至就绪 P50 / P95 | 两端根包平均排队 | 各端 KV 捕获 CPU 时间 |
| --- | --- | ---: | ---: | ---: | ---: |
| 完整 KV | `full-k-rank-ports-001` | 51.516 s | 8.391 / 24.755 ms | 3.108 / 3.378 ms | 2.206 / 2.189 s |
| 关闭 KV 捕获 | `full-k-ready-no-capture-001` | 37.522 s | 2.557 / 4.487 ms | 0.527 / 0.500 ms | 0 / 0 s |

开启捕获时的 446 条有匹配包头的解码依赖子样本中，两 Provider 网口之间
P50/P95 为 1.224/12.640 ms，同名发布结束至就绪为 7.489/22.934 ms。没有匹配到
重传，捕获仅覆盖结尾部分，接口正常清理使抓包提前结束。网口两侧直接使用同一宿主的
抓包时钟，应用区间使用单调时钟，各区间的分位数不能相加。关闭捕获后 ORT 执行包络
的线程 CPU 时间由 0.893/1.397 s 变为 0.867/1.429 s，确认算子没有对应的加速。
线程抓取时每端分别观察到 Face、OpenABE 与应用线程。调度跟踪落在首轮准备，未与
上述解码对象重叠，不能用于判断解码根包的排队来自正在运行的应用任务还是宿主迟调度。

生产路径中 ORT 单线程同步运行在应用执行者，验签后的张量接纳任务也由该执行者推进。
下一轮用关闭诊断的同配置复测，并在可比较的解码窗内进一步区分应用任务占用和调度等待。
先保留三线程上限、独立 Face 以及同一验证策略。

#### 暖态解码的应用队列与调度分解

`full-k-warm-sched-001` 沿用 rank 接纳候选和标准 R0 四轮 32 入 / 32 出。
禁用完整 KV 捕获和细粒度日志，独立预热，在第一个计时轮完成后记录 20.016 s
单调时钟调度与用户态探针。探针记录入队时间、开始处理及 ORT 调用包络，按每端
同一就绪任务的处理区间匹配解码接收时点。匹配 2,446 / 2,468 个内联依赖，覆盖
探针窗内全部有就绪时点的解码接收。每端的已匹配任务均由一个应用线程处理。

| 两端解码样本 | 根包排队 P50 / P95 | 排队时 ORT 在 CPU 上 | 排队时应用线程在 CPU 上处理其它任务 | 排队时可运行但未获调度 | 未归因或阻塞 |
| --- | ---: | ---: | ---: | ---: | ---: |
| Provider 0 | 0.105 / 1.524 ms | 0.060 s | 0.402 s | 0.163 s | 0.314 s |
| Provider 1 | 0.126 / 1.799 ms | 0.083 s | 0.455 s | 0.200 s | 0.383 s |

开始处理至依赖就绪的中位数为 0.321 / 0.324 ms。两端累计的排队时间约
2.060 s，其中 ORT 占约 6.9%。累计区间可重叠，用于解释排队成因，不能作为墙钟
节省量。该窗的证据不支持把串行交接的主要延迟解释为 ORT 抢占应用线程。四轮全部
28,544 条方向性解码交接的发布结束至就绪 P50/P95 为 2.628/4.390 ms，记录零次重试。
部署 boot `9620d6cc17a0497a9802ad907532e88a`，诊断墙钟 110.203 s。独立参考核对
128 个 token、前缀 64/128/192/256 和 checkpoint。11 个进程无强制退出，接口、
命名空间和本次探针均已清理。探针窗内的时延仅用于归因。

同一回执中，四轮首 token 至末 token 各为 21.049、21.599、21.466、21.175 s。
按两 rank 的完整 Data 名连接，限制在各轮的首末 token 窗内，发布结束至接收 ready
的时间并集为 15.506、15.893、15.952、15.702 s。统计区间与其它计算可重叠。
发布调用本身的并集各约 5.3 s，ready 到接纳的并集各约 4.0 s。下一项性能改动
优先以缩短 Named Data 交接为目标，保留四轮验收和两轮严格 KV 判据。

#### 统计记录直接组装 JSON

Requester、Provider 请求记录和 ACK 统计原先将工作统计先转成 JSON 文本，再解析
并嵌进外层记录。现在直接嵌入同一生成器产出的 JSON 对象，独立序列化入口仍保持原
契约。用暖态实际记录的 7,424 条传输元数据构造相同输出，11 个交替顺序对照均逐
字节一致。7,014,033 字节记录的组装中位数由 248.424 ms 降至 89.611 ms。这个
数字只衡量记录组装，整轮推理需要另做对照。

Waf `work-statistics,DI_NativeRequester,di-native-provider` 构建通过。
`NativeRequestWorkStatistics` 共 21 项、33,239 条断言通过，比较嵌入值与独立
记录的完整字段。更新后的安装候选 `full-k-json-embed-001` 通过两轮真实 MiniNDN，
29,818,880 个 KV 值逐值相同，两轮独立 token 和 checkpoint 校验通过。Requester
墙钟 39.685 s，带完整 KV 捕获，配置与构建摘要保存在该回执目录。10 个进程正常退出，
无残留网络命名空间或接口。相邻四轮和正式配对仍待确认。

#### 分段保护复用规范名与接纳摘要

`ProviderGroupCoordinator` 对发送端的重复分段检查直接使用规范 Data 名。接收端用
同一份密钥快照完成认证与接纳，复用已绑定清单摘要做 nonce、操作密钥和重放窗口索引。
仍先验证完整 Producer 名，再核对能力、操作、明文或密文承诺、AEAD 和解密后密钥
代际，锁内重放接纳再次验证代际。`origin/KVCache@8027f6c6b5e9` 有相同原校验，
重复解析及派生仍在，用它核对兼容行为。测试覆盖不同 URI 拼写指向同一分段时仍拒绝
重复发布，且合法重读仍幂等。

Waf 构建 `readiness-progress,prefetch-transport,DI_NativeRequester,di-native-provider`
通过。Group 19 项 / 1,123 条断言通过。Transport 首次运行中 89 项通过，两项重复
取包探针缺 `NDNSF_DI_PREFETCH_REUSE_PROBE`，显式打开并单独复跑后两项 / 1,175 条
断言通过。`full-k-bound-segment-001` 两轮走真实跨 Provider 传输，独立参考比较
29,818,880 个 KV 值，最大绝对误差为 0，checkpoint 认证通过。10 个进程正常退出，
无残留接口或命名空间。短验墙钟 37.594 s，包含 KV 捕获与详细计时。

`full-k-bound-segment-pair-001/{before,after}` 在同一主机顺序执行。部署除工作目录
及安装摘要外逐字段一致，两端分别绑在 `0–2`、`3–5`，沿用标准星形链路。分别预热，
关闭完整 KV 捕获及详细计时，四轮均为 32 入 / 32 出。两侧各通过 128 个 token、
前缀 64/128/192/256 和 checkpoint 的独立参考，各 11 个进程正常退出。

| 四轮对照 | Requester 墙钟 | 两端发送绑定准备 CPU | 两端接收解析、绑定与解密 CPU | 28,544 条解码交接发布至 ready P50 / P95 |
| --- | ---: | ---: | ---: | ---: |
| 修改前 | 102.239 s | 1.792 / 1.771 s | 3.166 / 3.138 s | 2.539 / 4.003 ms |
| 修改后 | 99.883 s | 1.060 / 1.055 s | 2.240 / 2.237 s | 2.492 / 4.022 ms |

接收 CPU 取解密父阶段与其绑定及解密子阶段的 exclusive CPU 合计，密钥派生统一
计入共享阶段。发送准备累计减约 1.45 s CPU，接收阶段累计减约 1.83 s CPU。
墙钟减少 2.356 s（2.30%），交接 P95 接近。这一对仅比较分段绑定改动，正式
SC-003 的 T001 基线、七组交替顺序及单 Provider/PP 对照仍需执行。

## 仅生产推理的四轮计时

首对使用 `cluster up --warmup-first-turn --performance-only`，同一有线星形拓扑，
两 Provider 各绑三核。各轮 32 入 / 32 出。进程启动至退出由外侧单调时钟计时，
预热、清场和独立参考均在计时窗口外。运行只保留普通输出及生产会话 journal，
两侧均无逐包统计、profile、KV 捕获或 checkpoint 导出文件。

| 运行 | 候选 | 暖态四轮 | 配置摘要 | 独立参考 |
| --- | --- | ---: | --- | --- |
| `production-timing-pair-001/baseline` | T001 原安装 | 59.205 s | `6e39bdb5d112` | 128 token，四轮认证记录 |
| `production-timing-pair-001/candidate` | 完整 K，分段绑定验证 | 98.906 s | `f3b68354fcea` | 128 token，四轮认证记录 |

从生产 journal 读取认证 checkpoint，重新计算前缀摘要，核对前缀长度
64/128/192/256。两侧各 11 个进程组非强制退出。运行目录在
`/var/lib/spec259-t002/t003-wired32-ecdsa-20261202/`。当前完整 K 候选在这次
对照慢 39.701 s（67.1%）。首对用于筛选，正式七对与单 Provider/PP 控制待完成。

随后把已发布 scope 从 Worker 诊断记录中分离。不开诊断时跳过 Worker 的依赖和
逐子图统计，checkpoint 提交后仍依据真实发布状态续发。Waf 构建
`di-native-provider,DI_NativeRequester,multiturn-oracle,tp-tests`。
部署配置的 952 项 pytest 全通过。绑定 canonical fixture 和本批 DI 库后，
三个真实 ORT / Named Data 聚焦用例通过 150 条断言。
`production-worker-timing-001/exact-kv` 使用 DI 库摘要 `a1a1a32fe5de3f20`，
配置摘要 `ba1f6f910ec2`，独立诊断中的 29,818,880 个 KV 值逐值一致，
两个 checkpoint 通过认证，全部进程非强制退出。
`production-worker-timing-001/candidate` 用同一安装产物正式计时，配置摘要
`c6ce2a78372f`。四轮用时 **94.455 s**，较上一完整 K 单次样本少 4.451 s（4.5%），
较原安装的单次样本多 35.250 s。退出后用同一 oracle 核对 128 个 token、四轮认证
checkpoint 和前缀 64/128/192/256。11 个进程组非强制收尾，运行目录没有诊断采集文件。
该结果仍未达到 SC-003 的改善要求。

#### 保留完整 K 并在本地消费投影输出

候选复用输入归集及源图组装。O/down 保留完整输出通道，下一子图消费本 rank
已完成的结果。每层跨 rank 交接由四次降为两次，代价是各 rank 额外保存并执行
O/down 的输出行。模型准备、请求输入、CPU 限额、精确 KV 门及四轮计时口径沿用 R0。
设计见[完整累加轴候选](../contracts/code-design.md#保留完整累加轴的-tp-候选)。

对应缓存分支 `origin/KVCache@8027f6c6b5e9` 无这套源图归集组装。
Waf 构建 `di-native-provider,DI_NativeRequester,multiturn-oracle,tp-tests` 成功。
38 项部署准备测试及 3:1 `--tensor-full-k-local-output --plan` 检查通过。
生产 entry 的 O/down 单项对照在 1:1 和 3:1 上分别核对两 rank 结果；
本地投影模式各端结果与原完整投影逐值相等。三项 C++ 聚焦用例共通过
5,833,035 条断言，包含封存 slot 换错 rank 的拒绝和真实 ORT 小图。
安装 DI 库摘要前缀为 `1d00c06e12a8142e`，本地运行目录
`/var/lib/spec259-t002/t003-wired32-ecdsa-20261202/full-k-local-output-001/`。

新 catalog 的准备运行正常结束。首次两轮运行在冷取材料时达
`STORAGE_BUDGET_EXCEEDED:8591305288`，尚无 KV 验收结果。10 个进程非强制停止，
沿原启动器 `cluster down` 完成终态收尾。将本次两个缓存条目移到该候选自己的缓存根，
复用同一已发布句柄、原安装和 8 GiB 限额，保留原缓存根里的旧候选条目。

| 运行 | 结果 |
| --- | --- |
| `exact-kv-retry` | 配置 `241748769ce331e`。两轮 29,818,880 个 KV 值逐值相等，两个 checkpoint 通过认证，10 个进程非强制退出。Provider 分别绑在 `0–2`、`3–5`。冷跑峰值 RSS 分别约 791 MiB、1,749 MiB，各采样到 4 个线程。两端在 Worker 组装阶段都发出了独立线程的 heartbeat。 |
| `candidate` | 配置 `dffa4dd51f7fbe`。暖态四轮 **63.926 s**，比双归集精确候选的 94.455 s 少 30.529 s。计时运行没有 KV 转储、统计或额外 checkpoint 文件。退出后独立参考验收 128 token、四轮 checkpoint 和前缀 64/128/192/256，11 个进程非强制退出。 |

本地投影的单次样本仍比原安装的 59.205 s 多 4.721 s。保留两项独立证据：纯计时
的墙钟与生产输出，以及短诊断的数值范围和冷启动线程缺口。正式改进门仍待验证。

#### 两端 ORT 重叠和依赖接纳

从 `exact-kv-retry` 配对同一 request、epoch、层和 ONNX entry，用双方相同的 Linux
单调时钟取开始和结束区间。预填充的 226 对有 127 对重叠。续写 678 对有 264 对
重叠，起跑间隔 P50/P95 为 1.087/3.440 ms，rank 0 先起跑 341 次。续写各端 ORT
区间累计 0.507/0.510 s，同时处于任意 ORT 调用的区间为 0.177 s。区间证据来自独立
短诊断，并未纳入四轮 63.926 s 的计时样本。

旧双归集候选的 `full-k-warm-sched-001/scheduler.perf` 提供内核交叉核验。以
`ort_in/ort_out` 划定各调用，再与对应线程的 `sched_switch` 在核区间求交；
丢弃前后线程身份接不上的调度片段。在 20.016 s 的记录内，两端确认在核的 ORT 时间分别
为 1.769/2.818 s，其中 **0.192 s** 确认同时占用不同核心。单个 ORT 包络同时存在
只说明两边调用时间重叠。该内核证据进一步验证了所观察到的实际并行执行。

新本地投影短诊断的 672 条续写跨 rank partial 均在生产端完成发布之前启动读取，
记录零次重试。输出 ready 至发布结束、发布结束至对端 ready、对端 ready 至接纳的
P50/P95 分别为 **0.983/1.851、2.449/5.691、0.623/1.297 ms**。读启动取自 Worker
回执，精确到线上的 Interest 到达须用另一次网络抓取。下一项归因优先拆解发布到
对端 ready 的区间，并核对生产者状态发布与计算上下文的可省工作。

冷组装额外线程由 `NativeAssemblyProgressHeartbeat` 创建。两端冷跑均记录该线程发出
`ASSEMBLY_HEARTBEAT`。改动将进度发布放到组装子进程现有的 active 检查中，仍按一秒
节流。保留子进程失败、撤销和超时的优先级。实际组装、启动前取消和子进程超时三项
通过 46 条断言，线程峰值待同版冷启动复测。

接纳链 `admitFetchedStepInput → extractGenerationEpochLineage → stripGenerationEpochLineage
→ NativeEntryRunner::run` 原先为读取和移除 lineage、绑定子图输入而复制完整张量。
改用原 codec 的视图读取并在需要改变编码时直接写最终缓冲区。恢复一个已挂起的 step
时沿用已有本地输入，保留原 shape、dtype、端点和 lineage 校验。Waf 构建及六项 C++
聚焦用例通过，覆盖 Named Data 跨端交换、两个远端输入、重复贡献拒绝和真实 ORT，
共 218 条断言。63.926 s 是此前安装的实测，尚未计入本批减拷贝。

#### 投影就绪与 ORT 开始偏差

在同一 Linux boot 内，按 request、epoch、层和投影类型对齐每次调用。每端的输入就绪
取本地激活输出和已收到的对端贡献中的较晚时点。以下三次独立诊断各匹配 336 对续写
投影，672 个 rank 投影入口均最后等到远端输入。相同时间单位为毫秒。

| 运行 | 两端输入就绪相差 P50/P95 | 两端 ORT 起跑相差 P50/P95 | 两端就绪至开算 P50 | 先就绪者也先开算 |
| --- | --- | --- | --- | ---: |
| 本地投影前版 `exact-kv-retry` | 0.992/2.522 | 1.101/2.987 | 0.757/0.802 | 297/336 |
| 减拷贝版 `cold-exact`，复用组装缓存 | 2.976/11.914 | 2.968/12.578 | 0.771/0.788 | 319/336 |
| 减拷贝版 `cold-thread-check`，重新组装，关闭 KV 采集 | 1.526/3.305 | 1.550/3.410 | 0.632/0.652 | 328/336 |

减拷贝版 DI SHA-256 前缀 `8898fd59c59de16b`。由旧材料缓存建立独立的可重建组装缓存，
两端实际记录 `WORKER_START → ASSEMBLY_HEARTBEAT → WORKER_DONE`，线程采样
1,814 / 1,803 次，峰值 **3 / 3**，实际 CPU 掩码分别是 `0–2` 和 `3–5`。
冷检查配置 `31593f871b5da`，独立输出参考与认证 checkpoint 通过，10 个进程均正常退出。
保留冷检查回执，回收本次可重建组装缓存。减拷贝版在同一安装中另跑两轮严格 KV，
29,818,880 个值逐值一致，10 个进程正常退出。

这次采用对应制品的四轮计时为 **125.928 s**，128 个 token 和四轮 checkpoint 通过，
11 个进程正常退出。配置 `b44706cad27d`，实测启动时沿用旧缓存和同样的三核配额。
与 63.926 s 的旧样本相比存在退化；两个短诊断的发布结束至对端就绪 P50 分别为
7.263 和 2.643 ms，说明同一制品下交接也有波动。用同窗、同缓存的相邻样本再判断
代码变化的净效果。原完整 KV 采集已用 `kv-captures.tar.zst` 保存并逐成员核对摘要，
归档位置沿用对应运行目录。

下一批在 `NativeSelectionProjectionRoleFactory` 中沿用首轮验证后封存的本端步骤表，
每轮继续派生并校验动态端点。发布已有编码的本地输出时直接借用包，只有类型化输出
需生成传输包。Waf 构建通过，角色投影、跨端 Named Data、双远端贡献和真实 ORT 的
5 项 C++ 检查通过，共 1,807 条断言。相邻对照的新 DI 库摘要前缀 `1e3ad459cfbc1ce5`。

`local-output-adjacent-001` 在同机先后用前版本地投影和本批新版本复测。两端沿用
`0–2`、`3–5`，共用同一暖态缓存，各自重启并独立预热。命令统一使用
`cluster up --cpu-placement <placement.json> --warmup-first-turn --performance-only`。

| 安装 DI 摘要前缀 | 输入配置摘要前缀 | 四轮 Requester 墙钟 | 退出后参考校验 |
| --- | --- | ---: | --- |
| `1d00c06e12a8142e` | `c11aad70d4084439` | 127.813 s | 128 token、四轮认证 checkpoint、11 个进程正常退出 |
| `1e3ad459cfbc1ce5` | `374008eccf164158` | 128.061 s | 128 token、四轮认证 checkpoint、11 个进程正常退出 |

新版本在此对慢 0.249 s（0.19%）。同一旧安装此前达到 63.926 s，本次达到
127.813 s。相邻对照没有显示这批改动降低墙钟，也不能用旧单次样本归因退化。
这是一对探索样本，正式配对仍需冻结原安装基线、候选和控制布局。

#### 新版两端 ORT 实际同时在核

同一新安装另做两轮 32 输入、4 输出短诊断，启用 `cluster up --timing`，关闭 KV
采集。初次启动监视误把状态 JSON 的冒号后空格视为必需，生成通过但未录到调度。
在 `local-output-adjacent-001/scheduler-check-retry` 修正监视后重跑，配置摘要前缀
`a903aa2928731d9a`。两个认证 checkpoint、8 个 token 的独立模型参考及 10 个进程正常
退出均通过。正式计时样本未使用这项诊断。

用 `perf record -a --clockid mono -m 512 -e sched:sched_switch -- sleep 30` 记录
188,827 个调度事件。按 PID/TID 及共同 Linux 单调时钟，将生产统计里的实际 `Session::Run`
时间与线程的在核区间相交，仅计完整落在共同记录窗口中的调用。配对键是 request、epoch、
同名子图和层。rank 0 的 ORT 线程实际仅在逻辑 CPU `0–2` 执行，rank 1 仅在 `3–5` 执行。
共同记录 30.008 s，未观察到 sched-switch 链断点。

| 匹配范围 | 调用对数 | 两端 ORT 调用时间重叠 | 两端同时在核 | 同时在核累计 |
| --- | ---: | ---: | ---: | ---: |
| 全部同名子图 | 603 | 95 | 94 | 55.823 ms |
| 续写子图 | 452 | 74 | 73 | 24.234 ms |
| 续写 ATTN/MLP 投影 | 224 | 39 | 38 | 11.820 ms |

两轮诊断的完整生产记录共对齐 448 对续写投影。896 次 rank 投影均由对端贡献最后就绪。
两端输入就绪相差 P50/P95 为 **2.613/14.452 ms**，ORT 起跑相差 **2.746/14.517 ms**。
各端就绪至开算 P50 为 **0.706/0.739 ms**，429 对为先就绪的一端先开算。缩短两端
交接尾延迟才能提高同层计算重叠。生产仍各自按数据就绪推进，保持依赖接纳和取消边界。

#### 关闭诊断后的传输路径

按完整 Data 名配对两轮诊断里全部非预填充 partial，每组 896 条。`exact-kv-retry`、
`cold-exact`、`scheduler-check-retry` 的发布完成至对端 ready P50/P95 为
2.491/6.532、7.562/23.742、7.955/24.083 ms；对端 ready 至 Worker 接纳 P50 为
0.630、0.606、0.563 ms。两端合计 ORT 线程 CPU 为 1.499、1.447、1.350 s。
因此优化本地传输固定开销时仍需单独复测跨端尾延迟，不能把后者归给 ORT。

`NativeProviderHandler` 把原有 Worker 诊断条件传给 `NdnsfCollaborationDependencyIo`。
生产关闭诊断时，已验证的张量直接返回给 Worker，发布和接收均不构造
`StageTransferObservation`。这一步原先再次解析 lineage，并为统计 payload 大小解码复制
张量。阶段日志先检查同一个 RuntimeEvidence 日志级别再构造文字。原始包缓存和传输所需
计数、验签、前瞻上限、接纳、取消及数据身份仍走原有路径。既有公开构造入口默认保留回执。
`origin/KVCache@8027f6c6b` 的同一接收入口也会无条件构造回执，无可直接移植的关闭逻辑。

核对全局基线 DI 库仍为 `eb7b0f65797085a5`，与历史 T001 回执一致。当前全局
`ndnsf-di` 未包含 `--performance-only`、`--warmup-first-turn` 和 `--cpu-placement`。
在 `/tmp/ndnsf-spec259-installed-ops.lD52nSo1/runtime` 安装同源码 Ops wheel
`cc6c85bce291b807`。从源码目录外核对实际 CLI 模块来自该安装、三个参数可用，且
原 T001 配置通过 `cluster check`。实际 MiniNDN 复用系统依赖。已有绑核和性能模式
五项测试、新建环境控制入口一项测试通过。后续用此安装启动候选和基线，保留各自
原生制品；这次检查还未运行推理。

已把 T001 原安装与本批候选的对照配置放到 `local-output-quiet-001/baseline-contrast`。
核对双方四轮输入文件、生成选项、拓扑及两端三核映射逐字节一致，分别沿用自己的
模型准备回执及句柄。旧单 Provider 和 PP 四轮控制的输入同样一致，生成选项仅有各自的
`generationId` 差异，均通过隔离安装版的 `cluster check`。PP 缓存曾回收，控制实际
计时前须在同一制品下重新预热。原始基线对照在本批严格 KV 和相邻对照通过后再启动，
在 Requester 开始前从两端和 Router 的命名空间回读 `tc`。这些准备不计作样本。

Waf 构建 `prefetch-transport,di-native-provider,DI_NativeRequester,multiturn-oracle`
通过，单并行复编用时 28m43.680s。`Spec181ExactTensorTransport` 的关闭回执传输、十三
分段预取、共享 Worker 释放、成员取消及跨窗口续跑五项通过，共 1,465 条断言。
`local-output-quiet-001` 安装 DI、Provider、Requester 与独立参考程序摘要前缀分别为
`04211943c2f6b368`、`be1591c275482b50`、`c99e41154387721c`、`d050e7d0df1ee329`。
同版严格 KV 和相邻计时由隔离安装的 Ops 执行。既有混合切分测试二进制来自更早的
构建。直接搭配该 DI 时，切片用例通过，但一个组装用例拒绝了布局，另一个归约用例
出现内存访问异常。两项结果均待用同一构建重新链接后复核。

`local-output-quiet-001/exact` 在同版隔离安装、原暖态缓存上完成两轮 32 入 / 4 出。
状态回执读回两端 CPU 掩码 `0–2` 和 `3–5`；独立参考逐值比较全部 29,818,880 个
KV 值，最大绝对误差 **0.0**，8 个生成 token、两个 checkpoint 的认证、前驱状态和
后续输入范围均通过，10 个进程组正常退出。独立诊断墙钟为 44.281 s，不计入四轮性能。

关闭回执前后的相邻四轮分别为 **140.055 s**（`1e3ad459cfbc1ce5`，配置
`6bc912ab7bef2de8d`）和 **145.045 s**（`04211943c2f6b368`，配置
`d0f42b89365cd1e2`）。两次都关闭 `--timing`，未生成统计 JSONL，各自启动并独立预热。
计时后均通过 128 token、四个认证 checkpoint 和非强制退出校验。这一对新版慢 3.56%，
尚无去掉传输回执能缩短四轮墙钟的实测证据。与 T001 原安装的结果单独记录。

原安装对照已启动。首次链路回读遇到无 traffic class 的命名空间，`tc -j class show`
返回空文本，观测程序解析失败。发现时原安装已进入计时，保留这次缺失并让推理继续。
候选的计时前回读将空输出归一为空数组。未采到两侧实际链路条件的配对保留为探索证据。

T001 原安装 **111.095 s**（配置 `671fce5df57fa334`），关闭传输回执的候选
**128.233 s**（配置 `4e772df2eb16f810`），单对候选慢 15.43%。两边均由相同隔离
Ops wheel 启动，各自完成预热，并在运行结束后通过 128 token、四个认证 checkpoint
和非强制退出校验。候选在计时前回读了四个命名空间，Provider 与 Router 两侧的接入
接口 NetEm 为 99 µs、0 抖动。基线链路回读缺失，保留此结果用于候选筛选。

严格 KV 完整捕获归档为 `exact/kv-captures.tar.zst`（SHA-256
`97105d0ad64f4c36a901c731befc9550bfb449a4ddb25de084cd5150615639d5`）。逐成员
比对 560 份原件后回收明文，净减少 318,634,190 B。归档和后续编译均在计时结束后执行。

继续检查纯计时热路径时，发现 `OnnxRuntimeModelRunner::runImpl` 在无统计输出时仍为
每次 ORT 调用构造 `ScopedBackendExecutionTiming` 和阶段日志字段。该实际计时记录由
`NativeEntryRunner` 转交 Worker 的诊断分支。正式冻结前还需关闭这些采集，同时保留
诊断模式的原生时序、后端执行和设备验收证据。

本批后续改动由现有 `--performance-only` 在受管进程环境中传递计时模式。ORT 调用不再
读取诊断时钟、创建后端计时对象或构造阶段日志字段；清除 runner 上先前的计时记录，
避免复用时泄露旧样本。普通过程仍保留原生后端计时，显式 `--timing` 仍记录阶段时间。
计算、状态绑定、设备验收信息及取消边界沿用原实现。通过真实 FP32 ORT 回归分别检查
普通执行和纯计时模式的记录及 logits，使用已安装 Ops wheel 验证 launcher 设置。
`origin/KVCache@8027f6c6b` 没有纯计时的下传入口。当前原始基线对照仍使用改动前冻结的
制品，结束后再批量构建变更过的 ORT 实现、原生入口及聚焦回归。

同一 Waf 配置针对 ORT 实现、三个原生入口及四组回归增量构建通过，耗时 **4m04s**，
新增磁盘峰值 81,920,000 B，保留原 2 GiB 余量。重编后的非 Qwen 混合切分及双 Provider
小图共 4 项、311 条断言通过，旧测试二进制的两个异常均未复现。真实 CPU ORT 与
Worker 计时两项、65 条断言通过，关闭记录后 logits 仍逐字节一致，也不保留上一调用的
计时。签名张量传输五项、1,465 条断言复测通过。纯计时参数下传和隔离 Ops 入口的
Python 两项通过。新 DI 摘要前缀 `3d23f0c30420dae6`，Ops wheel 为 `368e174d808b5705`。

`local-output-ort-quiet-001/exact` 的诊断配置 `53f3c6020f33fb49` 使用独立的冷组装缓存。
仅链接逐文件核对过 SHA-256 的 4,532 个不可变材料文件，组装结果由本次两个 Provider
生成。通过 `task:task_newtask` 的 `CLONE_THREAD` 和进程 exec/exit 事件计算实际线程生命
周期峰值。在严格 KV 和线程门通过后，才启动该安装与 T001 原安装的四轮临近对照。

同版冷组装完成。两端各记录一次 `WORKER_START → ASSEMBLY_HEARTBEAT → WORKER_DONE`。
boot `66e754aad4e947b68ba10cb6c7dec5ff` 的内核生命周期峰值为 **3 / 3**，CPU 掩码
保持 `0–2`、`3–5`。该次两轮 32 入 / 4 出通过独立参考，逐值比较 29,818,880 个
KV 值，最大绝对误差 **0.0**，两个 checkpoint 通过认证，10 个进程组正常退出。诊断
墙钟 62.643 s。原装基线和新版的四轮对照随后启动，基线已在计时前记录四个网络命名空间
的 `tc` 配置，这次回读将没有 class 的空输出保留为空数组。

同机探索对照用相同的 `0–2`、`3–5` 核掩码。两侧均在计时前回读了四个命名空间，
Provider 接入双向 NetEm 为 99 µs，Requester 接入双向为 2 ms。原安装四轮
**111.826 s**，`3d23f0c30420dae6` 候选四轮 **70.087 s**，该对缩短 **37.32%**。
两边各 128 token、四个认证 checkpoint 和非强制退出均通过。这一对用于冻结候选；
正式配对按预先固定的顺序另行采样。

冷诊断的 560 份 KV 原件已逐份验证归档为 `exact/kv-captures.tar.zst`，SHA-256
`5052a3bf6b52eb061c6d1aab60b400d325cc3124303253c782a80851b82c6072`。两边计时
结束后回收了该次冷组装缓存和已归档原件，可用空间从 1,455,214,592 B 增至
3,808,587,776 B。两侧暖态缓存仍被正式配置引用。

正式复测输入冻结在 `local-output-ort-quiet-001/formal/run-plan.json`，SHA-256
`3488de27000a546649a53c333aaa1885fab042837bbec87cf8f78806aa034178`。七个区块中，
每块执行 TP、单 Provider、PP，各布局交替 baseline→candidate 与 candidate→baseline，
两侧各 600 s。三个布局的四轮输入、生成选项（除各布局的 generation ID）和 tokenizer
已核对一致；每次从实际接口记录 NetEm 和 HTB class，再离线验证两侧输出。

冻结候选的独立暖态 `scheduler-check` 通过两轮输出参考。以同一单调时钟把真实
`Session::Run` 与内核调度区间相交。35.003 s 记录无调度链断点，904 对续写同层调用中
**168 对同时在各自 CPU 上执行**，累计 55.905 ms；448 对续写投影中有 83 对同时在核。
两端 ORT 开始相差的中位数为 1.653 ms。结构化结果保存在 `matched-oncore.json`。
此诊断与四轮正式计时独立执行。

第一区块首次原装 TP 因本机 iproute2 的 HTB class 输出为文本，采集程序解析 JSON 失败。
运行正常退出，该 **68.361 s** 样本和采集错误保存在 `formal/block-01/tp/baseline`，
不进入配对统计。用独立网络命名空间的 1 Gbit/s HTB class 验证文本解析后，依原顺序
重跑 `baseline-retry-1`。重跑在启动计时 Requester 前采齐原拓扑六个接口的 HTB rate，
均为 1 Gbit/s，另保留逐接口 NetEm 配置。冻结的顺序、输入、制品和每侧预算均沿用原值。

第一区块候选已读回链路并进入四轮计时。从两个实际 Provider 进程回读，CPU 掩码分别为
`0–2`、`3–5`，均收到 `NDNSF_DI_PERFORMANCE_ONLY=1`，未启用运行阶段计时。

第一区块正式 TP 对照已完成。原装 **110.384 s**，候选 **123.216 s**，候选耗时增加
**11.62%**。两侧网络回读一致，各 128 token、四个认证 checkpoint 和非强制退出均通过。
`formal/block-01/tp/pair.json` 保留该对，按原顺序继续采样。

第一区块原装单 Provider 在预热前拒绝 `--ack-threads 0`，标准错误是
`--workers must be greater than zero`。原安装可解析 `--ack-threads 1 --handler-threads 1`。
`formal/control-launch-compatibility.json` 固定单 Provider 和 PP 原装侧的最小兼容参数
`ack-threads=1`，候选继续使用 `0` 并由 handler 处理 ACK。保留原始启动失败记录，已启动
单 Provider 原装侧重试。两侧制品、CPU 掩码、输入、网络、计时边界和区块顺序沿用冻结配置。

第一区块单 Provider 重试后完成配对。原装 **24.361 s**，候选 **25.232 s**，耗时增加
**3.57%**。两侧 128 token、四个认证 checkpoint、链路回读和非强制退出通过。
配对保存在 `formal/block-01/single/pair.json`。

第一区块 PP 原装 **26.584 s**，候选 **25.077 s**，耗时减少 **5.67%**。两侧通过相同的
输出、checkpoint、链路和清理校验。`formal/block-01/pp/pair.json` 保留该对。第二区块
按冻结顺序先运行 TP 候选。

T004 的 R4/R5/R6 拓扑已从冻结的 R0 四节点星形配置派生，保存在 `reruns/topology/`。
双侧配置和文件 SHA-256 均从正式计划核对。每个派生文件只改两个 Provider 接入口的
一个参数，依次是 10 Mbps、10 ms 和 0.1% 随机丢包。Requester 接入保持双向
2 ms、1000 Mbps。六个派生部署、三个交替区块和每侧 900 s 预算记录在
`reruns/link-inputs.json`，SHA-256 `6b1e22a59c8dd9a771bc7e48a1ded96dc1264833b8afee1bc541c397431f5b08`。
旧两节点拓扑的回执只保留作历史归因。配对采样仍等待 T003 通过。

第二区块 TP 反序配对已完成。候选 **131.679 s**，原装 **112.322 s**，候选耗时增加
**17.23%**。两个安装均通过 128 token、四个 checkpoint、同一链路读回及非强制退出。
`formal/block-02/tp/pair.json` 保留该对。该冻结候选前两对均变慢，余下五对即使
全部改善也无法达到 SC-003 的 6/7。T003 保持未完成。

同一区块两个控制的输出复核通过。单 Provider 原装 **23.354 s**，候选 **23.313 s**。
PP 原装 **27.176 s**，候选 **26.095 s**。两组同样记录了计时前链路和非强制退出。

下一候选的静态复核发现，`ProviderRoleWorker::startRoleInput` 只消费最终结果及完成
通知，却经过 `prefetchInputWithFirstReadBarrier`；Core 会为每个 Interest 再投递一次 Face
任务。`NativeEpochCoordinator` 的读启动屏障仍用于事件发布前的检查。已在逐算子入口
改用只等待结果的读取，跨进程路径仍使用同一读取、签名验证和取消逻辑。Core 只有
存在首读观察者或启用逐包 trace 时才投递额外任务。`origin/KVCache@8027f6c6b5e9`
使用同样的首读回调，无已实现的只观察完成入口。现有内联传输用例已覆盖完成通知，
纳入分支合并前的验证。

旧候选在第三组两侧自然退出后停止编排。第三组 TP 原装 **110.437 s**，候选
**116.347 s**，耗时增加 **5.35%**。同一独立模型参考、checkpoint、链路和清理校验通过。
三个有效 TP 配对及停止回执保留于 `formal/`，这批结果未达到 T003 的正式门槛。

合并前审查恢复 `--performance-only` 的运行期存储预算检查。启动前可用空间不足仍仅提示，
实际受管目录超额按原路径停止。逐步诊断继续从后端快照获取计时，按当前调用身份匹配，
移除 entry runner 上额外共享的最近执行计时成员。纯计时仍跳过该诊断采集。

从 `full-k-004` 只回收已停止失败尝试的生成组装缓存。双份组装 manifest、配置、首个
失败边界和运行回执保留。可用空间增加 **3,832,430,592 B**。逐项清单与收据位于
`formal/superseded-full-k-cache-retirement/`。

合并检查点复用同一 Waf 配置。首次构建在审查修正期间沿用了旧 `NativeEntryRunner`
对象，与已重新编译的测试使用不同的对象布局，两个内存错误由此复现。增量重编并重新
链接后，两项原用例共 35 条断言全部通过。最终隔离安装 DI SHA-256 为
`3e9f7a9e1d675cb8f148209961e984aeb91fe2859340ac4d260f6939add68264`。最终 Ops wheel
SHA-256 为 `9429ff79e7f7e686d35e0bafd8cea39d1da863acca30260ea319a5b787e142d5`，已在
源目录外走实际 CLI 入口确认加载该 wheel。部署与准备 Python 套件 990 项通过。

重新绑定已验证的 SEALED 模型后，旧输入轴切分用例 `TwoWorkersRunAllLayersAndSampleAToken`
复现先前的两条 C8 超容差断言，超差约 `2.54e-5` 和 `7.29e-7`。原断言和容差保留。
`tp-tests` 共 182 项，181 项通过，失败仅为上述用例。

最终安装 `spec259-delivery-002/exact` 在 MiniNDN 以两 Provider、三核互斥掩码执行 Qwen3-0.6B
INT4 CPU，完成两轮 32 入 / 4 出。boot `a83d120e67a04972afdf1cc0c1983052`，配置 SHA-256
`2781509537426256b765cf827702304e0f8ac5e9a0891f8ee925a2bd7ef9aae4`。独立未切分 ONNX
参考核对 8 个 token、前缀 36/72、两个 checkpoint 和 29,818,880 个 KV 值，最大绝对误差
**0.0**。10 个进程组均非强制退出。与模型单元测试并行的两次参考读取因夹具硬链接
改变权重 inode 元数据而被保护条件拒绝；测试退出后对同一运行回执离线重验通过。
本次是正确性检查，七对正式性能门和 T004 仍待完成。

同一重链接构建运行了 12 个受影响的原生测试目标，11 个全过。TP 目标的唯一失败是
上面保留的旧 C8 用例。签名传输 90 项含两项显式预取复用探针，旧 WAN 压力用例和
需要冻结 CUDA profile 的用例不在此次 CPU 验证范围内。测试使用自有大对象暂存目录，
避免宿主其他进程留下的共享目录权限影响结果。

### Experimental 合入后的静态审计

基线 `57bb4f1fc9346069516e7c358e4aba52625c64ad` 包含 `a07aed22f` 合入及后续共享修复。
用 `git diff --name-only e967be8a5 HEAD` 核对受影响闭包，再从当前符号和 Waf 注册反查。
本次仅确认源码及计划接线。当前基线的安装制品、原生测试和 MiniNDN 样本待验证。

| 检查边界 | 实际入口与查询 | 结论和下一步判据 |
| --- | --- | --- |
| 生产入口 | `rg -n 'policy_text|BaseService' Experiments/prepare-native-deployment.py NDNSF-DistributedInference/cpp/ndnsf-di/NativeInferenceProvider.cpp ndn-service-framework/ServiceProvider.cpp` | 配置生成基础服务策略。`serve` 的同步/异步入口在登记代际中绑定 `BaseService`。Core 先检查当前授权和本地注册，DI 再验证签名的角色和端点。T003 用同一安装短跑核对这种接线。 |
| 实现与生命周期 | 在 `ProviderRoleWorker.cpp` 查 `startRoleInput`、`runSealedSteps`，在 `NativeProviderHandler.cpp` 查 `makeNetworkIo`、`attachApplicationExecutor`，在 `NdnsfCollaborationDependencyIo.cpp` 查 `activeReadyTasks`；`git show fcc1083c6` 和 `git show 1099403aa` 核对合入后的变更。 | Worker 逐步读只等完成，Coordinator 的前置读取另有真实首读屏障。生产就绪回调进 Core 队列，终结不会预取下一 token。已开始任务受排空所有权保护。全无状态的 ONNX 角色可按调用释放子 runner，需记录实际 cache 命中、重建和队列阶段。 |
| 测试与 oracle | `rg -n 'FullKGatherPortsFollowTheSealedStageOrder|TwoProvidersExchangeAPartialOverNamedData|TransfersVerifiedTensorWithoutDiagnosticReceipts|StopsAnActivationOnlyPeerOfTheTerminalRank|BackendExecutionStatisticsWorkWithDiagnosticsDisabled' tests` | 封存 rank 端口、真实跨 Face partial、完成通知、终结和纯计时分别对准相应 C++ 用例。正式路径经安装的 `multiturn-oracle` 核对 token、认证 checkpoint、连续状态和清场。严格 KV 只在最终候选单独核对。 |
| 构建与安装 | `rg -n 'naming-control-authorization|di-logits-dtype|tp-tests|prefetch-transport|di-epoch-projection|activation-conversion' tests/wscript`，对照 `wscript`、`examples/wscript` 和 `ops/cluster.py::_up`。 | 复用现有 Waf 目标及安装的 Core、DI、Repo、Controller、Authority、Requester、Provider、组装 worker 和 oracle。安装版 Ops 单独核对 wheel/CLI 及实际加载路径。编译前冻结源闭包，安装前重新核对产物摘要与符号，防止沿用旧对象或旧启动器。 |
| 迁移与数据 | 对照 `spec259` 合入前的三对回执、`spec259-delivery-002` 和 `Experiments/profiles/qwen06b-wired-star-cpu.json`。 | `3d23f0c…` 的性能资格失败与 `3e9f7a9…` 的严格 KV/C8 结果各归所属制品。新 R0 不复用旧计时样本。内置 profile 的默认拓扑是 Spec 270，按计划另绑定 Spec 259 的拓扑摘要并读回实际双向链路。 |

下一批先验证合入版短跑与同配置暖态归因。只有最新数据指向的通用传输、队列或会话
边才进入实现。已批准的匹配样本数、改善门槛、线程预算及负例继续适用。

### 2026-12-04 范围审计与磁盘回收

当前唯一活动任务 T003 验收本机双 Provider 1:1 TP 的通用路径优化，模型为 Qwen3-0.6B
INT4，环境为 ONNX CPU 和 MiniNDN。授权迁移、单 Provider、PP、Hybrid、非等分
和网络扰动沿用历史记录。T004 退出活动范围。原 R1 与 R5 的完成样本及 R4、R6 的超时
回执仍保留，四轮正式 7 对等比 TP 和 30 秒目标仍需当前制品的证据。旧 C8 判据保留。

根分区的主要重复产物集中在旧实验工作根 `/var/lib/spec259-t002`，清理前分配
`38,761,398,272 B`。确认 153 个运行状态为 `STOPPED`，核对挂载、进程文件描述符和映射，
持有已存在的运行/Provider 租约后执行。用维护的准备配方验证了独立 SEALED 模型的 12 个
输入角色。保留主构建 `build/`、sanitizer 构建、系统安装、原始模型、配置和运行回执。

| 类别 | 处理 |
| --- | --- |
| Provider 模型派生缓存 | 回收 12,695,130,112 B 的已闭合运行缓存，可从 SEALED 模型及部署配方重建 |
| 旧 Repo | 回收 7,690,002,432 B 的旧发布 payload，保留清单和索引。复跑通过 `cluster prepare` 重新发布，旧签名或加密包的原始字节随 payload 退役 |
| 暂存安装 | 回收 4,721,258,496 B 的退役 ELF，保留候选身份、构建源及测试回执 |
| 原始证据 | 3,086 个文件从 9,193,869,312 B 压成 2,217,922,560 B。以每个成员 SHA-256 核对归档后清理原副本 |

同一根分区可用量由 `3,913,887,744 B` 增至 `35,792,261,120 B`，净释放
`31,878,373,376 B`。清单、证据归档和哈希位于
`/var/lib/spec259-t002/retired-20261204/` 的 `summary.json`、`removed.jsonl.gz`、
`raw-evidence.tar.zst` 和 `archive-sha256.json.gz`。部分历史回执链接指向原始路径，
大型日志及 KV 文件可按路径在归档中找到。本次进行范围和静态审计，没有运行产品构建
或 MiniNDN。文档修订保存在本地 Spec 目录。

### T003 当前基线

`2026-12-04 02:10 -06:00`，源码 `57bb4f1fc9346069516e7c358e4aba52625c64ad`。
先建立未改源码的原生基线。复用普通 `build/` 的系统 GCC/ORT 配置，主机物理内存
约 12.56 GB，按配置使用默认 6 jobs。安装闭包来自 Waf 注册的 provider、requester、
authority、repo、controller、identity check、tokenizer、assembly worker 和 oracle。
保留现有全局安装，为匹配比较保留一份私有基线安装和独立的同源 Ops wheel。
实验预算按同一 `/dev/sda5` 核算。当前可用约 35.79 GB，基线预算 10 GiB、
留 8 GiB 余量，普通 Waf 由 `build-safe.sh` 守护。后续候选复用同一构建目录。
从已校验的 SEALED 资产定点发布，复用冻结模型和四轮输入。准备并测量 R0 后再选择
产品修改，基线构建与配置检查不记为推理通过。

私有安装与实验输出位于 `/var/lib/spec259-r0-57bb4f1fc`。Ops wheel
`fce653d0f57e9b316c47a2d377fa9e8045bdf056707db3d1262a0038078a36f9`
按当前 checkout 构建。初次 pip 因全局同版本返回 already satisfied，私有前缀没有
CLI。改为在隔离 venv 显式安装本地 wheel，复核实际 console script 的解释器和
`cluster up` 支持的三项参数。系统 MiniNDN、Mininet 和 python-ndn 在该隔离入口
可导入。确认 `sched:sched_switch` 采样可用，后续仅在独立诊断启动。

常规 Waf `-j6` 的九个原生目标闭包用时 502.04 s。原生阶段通过，私有 Waf 安装用时
3.962 s。Repo 与 oracle 的私有副本补相对库搜索路径，实际 ELF 和库摘要记录在
`baseline/loader-closure.jsonl`。源码外执行安装准备器首次失败
`DEPLOYMENT_PREPARATION_FAILED: 'publication'`。仓库的 Qwen catalog 允许没有
`publication`，合并版对可选 `stored_part_material_bytes` 检查仍直接索引该字段。
`origin/KVCache@8027f6c6b` 未含该准备器，合入前 `e967be8a5` 对缺省 publication
走现有 `.get()` 路径。改动限于可选字段检查，两侧复用同一修复后的安装准备器，
基线 C++ 制品仍对应 `57bb4f1fc`。

重装单个准备资源后，走同一个普通安装入口生成 ECDSA、两 Provider full-K local-output、
四轮 32 入 / 32 出，并在源码目录外通过 `cluster check`。部署配置摘要
`657944420e1c426aae480ad203bf0ff23c881fc69e9fec0c99fa240bc2f1c42d`，已有准备套件
38 项通过。只读复核确认缺省和存在字段的行为，Ops 和 C++ 的实质 multipart 校验未变。
第一次实际 `cluster prepare` 在创建运行前拒绝非 root 所有的状态目录祖先。将仅本次
受管操作根及其新生成配置交由同一 root 操作者所有，按原配置重试。当前已进入
`PREPARING`，部署 boot `ebb2193b5fc14779a8974b210dbd7361`。

发布完成，Requester 发布与持久记录用时 70.694 s，8 个进程组正常退出，Repo
约 1.00 GB。冷诊断 boot `f6eec826c0754dbcb6c2b2229231325e` 使用同一发布结果，
Provider 缓存从空开始。两轮 32 入 / 4 出完成，Requester 273.900 s。安装版独立
ONNX oracle 验证 8 个 token、36/72 前缀和 checkpoint，10 个进程组非强制退出。
两端约 2.6k 次存活采样中线程峰值均为 3，亲和性为 `0–2` 和 `3–5`，实际映射同一
私有 Core/DI 安装和系统 ORT 1.26.0。冷态各加载 113/114 个 ORT entry 会话。
已回读两端与 Router 的 NetEm，Provider 99 µs、Requester 2 ms。
冷诊断结果位于 `/var/lib/spec259-r0-57bb4f1fc/b-cold`。

第一次暖诊断完成推理和清场，随后 oracle 在 `deployment-private-evidence` 拒绝
双层 sudo 生成的 0644 预热 checkpoint。保留原回执，对照重复仅移除内层 sudo，
使安装运行和 oracle 继承同一 root shell 的 `umask 077`。重跑 boot
`7890d324bed34314af90030e19c2a983`，独立预热 29.331 s，测量 Requester
18.110 s，两个 checkpoint 为 0600，8 个 token、36/72 前缀、checkpoint 及
11 个进程组非强制退出全部通过。Provider 峰值 3/3，核掩码及产物一致。
前后六个接口的 `tc class show dev …` 确认实际 1 Gbit/s，NetEm 为 99 µs
或 2 ms。运行和内核调度记录位于 `/var/lib/spec259-r0-57bb4f1fc/b-warm-r2`。

暖诊断匹配了 1,120 条跨 rank partial。发布完成至 ready 的 P50/P95 为
10.491/47.629 ms，ready 到 Worker 接纳为 0.637/2.069 ms。发布到 ready 时间并集
12.346 s，其中 1.705 s 与 ORT 重叠。两端 ORT 包络并集 2.841 s。在互斥 CPU 上
实测 ORT 在核 1.150/1.671 s，其中同时在核 0.162 s。根包就绪任务的平均排队
3.351/3.149 ms，而通知至提交约 0.002/0.001 ms。113/114 个会话在各自预热时加载，
后续两轮未出现加载，优先沿跨端交接和应用就绪/调度调查，避免先调整会话常驻。

同一安装的首个无统计、无导出四轮计时，boot `493c72a72c3c461780c2447f6e399c25`，
Requester **123.505 s**（1.036 token/s），四轮各 32 入 / 32 出，认证前缀
64/128/192/256 与独立 ONNX 参考均通过。两端峰值 3/3，11 个进程组非强制退出，
实际端口链路证据在 `/var/lib/spec259-r0-57bb4f1fc/b-formal-1`。离 30 秒目标
差 93.505 s。这是未修改 C++ 的基线锚点，尚未计入冻结候选的 7 对正式区块。

源码还确认两项发生在实跑 partial 入口的交接缺陷。IMS 查询与登记等待项之间原有
未持锁窗口，发布者可能在窗口内提交 Data 并错过唤醒。满足或过期也会留下已退役的
FIFO 名称，导致同名重新加入后被旧记录提前驱逐。候选将查询和登记放入一个 cache
锁区，把 FIFO 与实际等待项绑定，交给 Face 的已签名原件沿用共享所有权。
`origin/KVCache@8027f6c6b` 同样经过拆开的入口，无现成修复可移植。
去除发生重试的 9 个 partial 后，发布至 ready 仍为 P50/P95 10.437/46.452 ms。
本批修复等待与清理边界，仍需实测总体收益。继续用同名读回细分两端 Face 与转发阶段。

`2026-12-04 02:43 -06:00` 开始候选增量构建。工作树差异摘要
`706037d8641270853ef79257512e13885d333bd250e2e4751eee9466422fd04f`（四个任务路径）。
服务端私有布局有变化，普通 Waf 一批重新链接九项运行目标及
`prefetch-transport,dependency-recovery,exact-data-wire,tp-tests`，默认 6 jobs。
独立审查覆盖 onInterest→IMS/retained→发布、授权和锁序、同名双 MustBeFresh 槽及原包
共享所有权、Boost fixture 与链接注册、合入前回执和部署可比性。按反馈补了双槽独立回收
断言。旧运行保留为基线。构建日志 `/tmp/ndnsf-spec259-r0.2o9kNyTA/candidate-build.log`。

候选一批构建成功，281.91 s（`-j6`），私有安装 3.085 s。两个 Waf 安装前缀分别
记录实际 ELF 和库闭包。`exact-data-wire` 16 项、1,160 条断言通过。依赖续租 1 项
6 条断言通过，非 Qwen 等 TP 正/负 4 项共 41 条断言通过。TP 使用源码模式 runner
所在构建树的库搜索路径，第一次组合 selector 未匹配任何用例，按二进制 roster
逐一选择再跑。新 FIFO/双槽回归通过 12 条断言。
`prefetch-transport` 普通 84 项实际执行通过。第一次整 suite 的两项显式预取
复用探针缺 `NDNSF_DI_PREFETCH_REUSE_PROBE`，单独加原开关重跑，两项共 1,175 条
断言通过，池化路径 129 次取数未新增线程。两个旧 WAN 压力用例无执行断言，
保留为范围外。已开始候选短冷态，复用同一校验发布，Provider 的候选缓存从空开始。

候选短冷态 boot `036095b0a6ed4591b25a916ac1692d38`，Requester 236.657 s。
暖诊断 boot `1bc59bfceeae42648aa42cc6bc1afb92`，两轮测量 19.930 s。
两次均通过 8 个 token、36/72 前缀、认证 checkpoint，与正常清理。实测加载候选
Core/DI 和系统 ORT 1.26.0，每端 3 个线程，亲和仍为 `0–2` 与 `3–5`。
暖诊断仅采新对话第一个计时轮的四个接口上 1,024 B 包头。匹配 354 个无重试的
续写 partial 根包。发布返回到发端 veth 的首片可见 P50/P95 为 0.565/10.652 ms，
Router 入口到出口为 1.045/11.662 ms，接收端首片可见到 ready 为 2.034/14.895 ms。
最后一段包含 IP 重组、NFD、本地 Face 及应用接纳队列。两端 veth 采点的数微秒
只表示采点之间的交付，发送端 trace 包含 qdisc 等待，不能据此推断 NetEm 未生效。
五个发端首片早于发布函数返回，按实际顺序保留。原始和派生证据位于
`/var/lib/spec259-r0-57bb4f1fc/c-warm-wire`。候选与基线正在同一主机做首次相邻
纯计时筛选，和正式七对分开。

首次 pilot 的基线持久状态 `ef88a74eea8149ba8a85cfe9326d288a` 显示四轮用时
127.160 s，11 个进程组正常结束。执行期间修改原脚本导致收尾读到变更后的命令，
退出 127 且采样回执缺失，候选侧未启动。原样保留 `b-pilot` 并用持久状态回验
独立参考。冻结脚本副本 `run-r0-frozen.sh`，新目录 `b-pilot-r2`、`c-pilot-r2`
按同一基线→候选顺序重跑。该编排故障不归于推理链。

冻结脚本后的相邻筛选通过独立参考及正常清理。基线
`fc60af3e97d740d391f28b533361f92e` 为 **142.149 s**，候选
`1ef184aa3b3c41418188ce5f6363c547` 为 **141.830 s**，改善 **0.22%**。
两侧 128 token、四轮前缀 64/128/192/256、每端 3 线程、同一核掩码及四节点链路回读。
该样本支持等待项正确性修复，当前还没有 10% 性能改善证据。已启动基线同口径四接口
短诊断，需与候选短诊断比较真正的出包、Router 驻留和远端接纳。正式七对待选定
具有实测加速的制品，最终严格 KV 仍留到冻结制品。

同口径基线短诊断 boot `cd7ac10266914df68a42fceda4e5e977`，8 token 与两个
checkpoint 校验通过，11 个进程组正常结束。336 个配准 partial 的三段 P50/P95
分别为出包 0.477/8.322 ms、Router 0.773/6.410 ms、接收首片至 ready
2.662/17.288 ms。候选对应为 0.565/10.652、1.045/11.662、2.034/14.895 ms。
候选接收段缩短，发送及 Router 段在这两个样本中增长，短诊断总时间 19.940/19.930 s。
进一步优化应减少本地可控的接纳耗时，Router 的差异仍按实验条件核对。

在既有 `build-ASAN-UBSAN/` 中用当前全局 NAC-ABE 重配，同时插桩 Core 和 DI。
exact wire 16 项、1,160 条断言和 dependency renewal 1 项、6 条断言通过。
结果见 `/tmp/ndnsf-spec259-r0.2o9kNyTA/asan-{exact-wire,dependency}.log`。

### 2026-12-04 03:25 -06:00 范围复核与新增空间回收

T003 是唯一执行项。沿用本机 R0 的双 Provider 1:1、每端 3 核、Qwen3-0.6B INT4、
ONNX CPU、MiniNDN 和生产 ECDSA。保留影响同一调用边的 C++ 回归、独立 token/checkpoint
参考、正常收尾、既定四轮配对和一次最终短严格 KV。已完成的冷暖与链路诊断直接复用。
预备阶段的可选 `publication` 字段修复是两侧重建部署的共同前置。现有候选的
0.22% 初筛仅证明了可比较性，仍缺验收要求的性能改善。

`startSignedExactDataBatch → AwaitPublication → exact slot` 的续发事件会保留已结束
读取的捕获状态，状态 guard 会阻止其续发。计时器草稿还会在 Face executor 之外读取
ndn-cxx 的非原子过期状态，与调度器写入存在竞态。现有测量未建立该草稿与墙钟收益的
因果关系，已撤回草稿，保留验证过的等待项修复。四个产品和测试路径的差异摘要仍为
`706037d8641270853ef79257512e13885d333bd250e2e4751eee9466422fd04f`。

同一 `/dev/sda5` 根分区本轮可用量由 `24,714,743,808 B` 增至
`54,952,054,784 B`，净增 `30,237,310,976 B`。Nix GC 回收了 7,456 个无根构建
缓存，Nix 报告 16.1 GiB。逐路径核对挂载、进程、锁和全局安装链接后，回收七套旧
私有安装的 94 个 ELF 或静态库，分配量 `11,854,712,832 B`，保留其清单和历史
配置。系统安装、标准两棵 Waf 树、本机模型、当前 R0 对照安装及缓存未参与本轮删除。
回执见仓库 `results/storage-cleanup-20261204.2ModhKg0/` 的
`nix-gc.log` 和 `retired-binaries.jsonl`。

上轮重获 31.88 GB 后，本机模型发布和基线/候选验证重新写入
`/var/lib/spec259-r0-57bb4f1fc`，本轮清理前该目录共 `10,229,047,296 B`，
两侧 Provider 派生缓存各约 3.88 GB。同期根分区可用空间比上轮清理后少 11.08 GB。
以后按同一声明工作根重用安装和发布；每轮关闭后立即回收弃用候选的派生缓存。

从同一四接口捕获离线配对 Interest 与 Data。基线 333/336、候选 350/354 个无重试
partial 的 Interest 在发布函数返回之前已到发端 veth，中位提前 14.069/10.834 ms。
此样本多数已在生产端等待 Data。增大预取窗口对这些包的发布后等待没有帮助。
Core 签名及验证的排他 CPU 时间合计为基线 0.494 s、候选 0.385 s，各覆盖
904 次签名及 904 次验证。保留这些安全校验，现有诊断优先指向发布后的转发、
接收端入队和唤醒，尚未把接收段剩余时间归因到单一组件。

### T003 已验证根包完成的执行者

沿冻结 R0 基线做单独两轮诊断。首次抓包从预热开始，24,000 帧上限在计时首轮
预填充时耗尽，不能分析解码。第二次在计时 Requester 启动后抓 IPv4 首片及余片，
同时采集限制在四个接口的 `net_dev_queue` 与 `net_dev_start_xmit`，开启仅相关
Provider TRACE。boot `646fcd3259874ff0ade15cf70df3bfb1`，8 token、36/72 前缀、
checkpoint 和 11 项非强制清理通过，Provider 峰值均为 3，Requester 诊断为 11.206 s。
原始捕获和 `breakdown.json` 在 `/var/lib/spec259-r0-57bb4f1fc/b-warm-breakdown2`。

442 个无重试 decode partial 的 4/6 个 IPv4 分片及 Core 收取、验签事件完整配对，
抓包内核零丢弃。接收末片至 Face 回调、Face 回调至验签、验签至 ready、ready 至
role 接纳的 P50/P95 分别为 0.149/0.480、0.392/0.605、0.611/2.922、0.516/1.031 ms。
用 6 µs 内唯一设备时戳匹配的子集中，发端 147 条、Router 102 条，设备队列分别为
0.303/0.689、0.413/0.811 ms。其余内核事件匹配存在歧义，保留报文和 Core 的完整口径。
根包应用任务平均队列等待为 0.467/0.520 ms，该基线在前次诊断为 3.168/2.912 ms。
同一制品下波动明显，候选仍以相邻四轮及正式配对判断。

旧独立 ready worker 曾显著缩短根包等待，但增加了线程。当前候选只调整
`PrefetchQueue::dispatch → makeNetworkIo → makeDependencyCompletionSubmitter(true)`
使用的 Core 提交口。已有 fetch worker 空闲时复用，在锁内检查占用和队列容量；
不存在或占满时继续走原 handler。不会启动额外 worker。取消、验证、依赖接纳及排空
继续使用同一任务与现有 owner；同步兼容读取与准备队列容量不变。
`origin/KVCache@8027f6c6b` 有普通 fetch 池，但没有此 ready 提交入口。

独立审查核对 DI 队列、Core 入队、借用线程、terminal fence 和取消排空。新增实际
Provider 回归以线程 ID 验证取包线程忙时由 handler 执行，handler 挂起且已有取包
线程空闲时由同一个取包线程执行。基线仍为 `57bb4f1fc`，六个工作路径的差异摘要
`21c73344fb9e665b3867dd2813cb882442ce0e7e41c6f4c24b2bee2916570f53`。
`scripts/build-safe.sh build` 同批复用普通 Waf 构建及 6 路并行，291 个受影响
动作完成，墙钟 473.04 s，受管构建峰值新增 96,374,784 B。编译日志位于
`/tmp/ndnsf-spec259-r0.2o9kNyTA/idle-fetch-build.log`。

新增线程身份、忙时后备、关闭取消及四个传输选择器首轮通过。
`input-admission` 全量首轮 40/43 通过，剩余 3 项在调用
`publishEncryptedLargeData` 创建 staging 文件时因默认 `/tmp/ndnsf-large-data`
属于 root 而中止。先记录 `idle-input-admission-host-staging-denied.log`，再以
普通测试用户拥有的专用 `NDNSF_REQUEST_LARGE_DATA_DIR` 重跑同一二进制和选择器。
43 项、740 条断言全部通过。Exact wire 16 项、1,160 条断言通过。TP 初次选择器
遗漏 `PlanAndPlacement` 层级，未执行用例，原输出保存在 `idle-tp-filter-mismatch.log`。
按目标 roster 使用完整路径后四项、41 条断言通过，其中含非 Qwen 的真实 ONNX
后端和跨 Provider Named Data。合计 70 个有效用例、3,355 条断言。

候选安装在 `/var/lib/spec259-r0-57bb4f1fc/candidate-idle/usr/local`。安装使用同一
Waf 树，4.053 s，50 个文件关联安装清单，九个启动目标的动态库路径和内容摘要
保存于同一暂存根的 `loader-closure.jsonl`。

安装短跑 boot `4baef6941a3f46ea808590379334116b` 通过独立参考：8 token、两次
认证 checkpoint、前缀 36/72、11 项非强制退出。分离 `PrefetchQueue::run` 和
`ProviderRoleWorker::runApplicationTurn` 的用户态探针，结合线程创建与退出事件，
确认两端计时对话的 680/672 个依赖完成任务全部在各自 handler 上运行，借用次数为零。
完整线程峰值为 3/3，分别绑 `0–2`、`3–5`，内核无丢记录。剩余线程在
18.119 s 计时窗内各只用 9.4 ms CPU。原始跟踪 `c-idle-worker.perf` 和结果
`c-warm-idle/idle-executor.json` 位于 R0 根目录。

该分支的候选在有效工作负载上未进入借用路径，当前不具备性能对照价值。撤回此次
`common.hpp`、提交口和专用回归的差异。保留原等待项修复，其四路径差异摘要复核为
`706037d8641270853ef79257512e13885d333bd250e2e4751eee9466422fd04f`。撤回前的
差异保存在 `c-warm-idle/retired-source.diff`。普通构建目录中最后一次编译仍对应
已撤回的候选，后续运行使用原隔离安装或在下一批重建。正式配对与最终严格 KV 尚未开始。

匹配的基线诊断 boot `72b4b08cdbd84ee1a16db35cfb7f8989` 用时 16.259 s，同样通过
8 token、前缀 36/72、checkpoint 与 11 项非强制退出，线程峰值仍为 3/3。基线额外
探测了本机 `libnac-abe.so` 的 OpenABE worker 入口，确认两端第三个常驻线程就是
OpenABE，另外两个是 Face 与 handler。最初 perf 按名字注册该局部符号失败，尚未启动
基线。改用已安装 ELF 的符号地址后，两个进程都记录到 OpenABE 入口，未丢事件。
回执为 `b-idle-worker.perf` 和 `b-warm-idle/idle-executor.json`。已安装
`nac-abe/algo/abe-support.hpp` 仅提供 ABE 接口，执行者为库内部所有，RELIC 初始化与
后续调用要求同一线程。当前三线程布局不能通过借用 Core fetch 池实现并行接纳。

保留已验证候选的差异、安装清单、动态库回执及 runtime 证据后，回收弃用私有安装
`436,932,608 B` 和首次未覆盖解码的抓包、内核跟踪 `114,720,768 B`。范围、
哈希及清单位于 `c-warm-idle/retirement.json`。正式基线与等待项候选的安装和各自
Provider 缓存继续供同条件比较。

### T003 普通精确读取的恢复准备开销

用等待项修复的隔离安装和标准 R0 配置运行四轮，`cluster up --performance-only`
关闭产品诊断。计时开始后第 5 秒，用 `perf record -F 199 -e cpu-clock
--call-graph dwarf,4096` 对两个实际 Provider PID 独立采样 25 秒。boot
`3b28a05f53a945078e0387b17f1ef026`，四轮 **120.601 s**，128 token、四个认证
checkpoint 与 11 个非强制退出均通过。带采样耗时属于诊断。捕获存于
`/var/lib/spec259-r0-57bb4f1fc/c-formal-3/provider.perf`。

3,259 个 CPU 样本无丢失。587 个落在 `do_epoll_ctl`，均在应用线程，353 个沿
Data 发送、230 个沿精确读启动，4 个来自其他路径。另有 272 个样本的调用栈包含
精确读且不在 `do_epoll_ctl`，其中看到锁、调度、名称和内存分配。这些样本把
优先级放在普通精确读自己的开销。当前改动未合并或绕过 Face 唤醒，因此不能用这
587 个样本预测提速。

静态审查确认 R0 的内联根读取和普通有界 manifest 入口都不提供 `recoverMissing`。
沿 `dependency-transfer.cpp` 的真正 XOR 入口、`finishSlot` 的到期和原包重新读取
分支复核。候选只在存在恢复能力时构造恢复执行器及必需源的恢复验签和重新发起回调；
普通单名不插入去重集合，仍拒绝空名及多名重复。保留签名、权限、原先的 Interest
寿命、首次读取屏障、终态 fence 以及无恢复的六次原包上限。原
`origin/KVCache@8027f6c6b` 的单名非空检查和原部署恢复协议已核实。

差异摘要 `681ec829b0bd0ea9923bcab637d9051359922dad48cb55ab9f9a657e517b5c30`
的相关 Waf 目标一次构建通过（467.42 s）。15 项 C++ 聚焦检查、538 条断言通过，覆盖首根包、
普通内联、等待续期、晚到完成、取消、原包重试上限、有效及无效 XOR 恢复、当前
执行绑定和真实双 Provider 小图。私有安装制品清单核对 50 项，装入
`/var/lib/spec259-r0-57bb4f1fc/candidate-lazy`，复用同一已发布模型。

现有缓存的短暖态复测 boot `18d42e0092334bab9d3dc52d43ffc40c`，
Requester **17.560 s**。独立参考通过两轮生成和认证 checkpoint，11 个进程正常退出。
两个 Provider 各观察到 3 个线程，实际 CPU 掩码分别为 `0–2` 和 `3–5`。安装版
读取、认证和清理检查通过，四轮表现由独立纯计时初筛判断。

生产计时的反序初筛结果为候选 `9cf882697081482988a18add39ddcfc0` **132.944 s**，
基线 `ea77b72b0204453ca56d80a1cd76e359` **134.183 s**，改善 **0.92%**。
两侧均验证 128 个 token、四个 checkpoint、实际 CPU 掩码、峰值各 3 个线程和
11 个正常退出。除安装和实例输出路径外配置一致，四个网络命名空间的 qdisc/class
回读一致。结果未达到启动正式配对所需的改善，撤回该优化的七个改动块。产品和测试
差异摘要回到 `706037d8641270853ef79257512e13885d333bd250e2e4751eee9466422fd04f`。
保留初筛证据、撤回差异及清单，回收该候选私有安装 `436,940,800 B`。
回执在 `/var/lib/spec259-r0-57bb4f1fc/c-pilot-lazy/retirement.json`。

复用两侧的 `{b,c}-warm-wire` 四接口抓包审查成对补充预取。保持每 Producer
最多两项，若把前一项延至后一项的实际 Interest 到达时间，在两种配对相位中，
原本已到达的 Interest 将分别有基线 51/181、50/175 和候选 49/200、62/193
越过首个 Data 发出时刻。未捕获完整 Interest/Data 的组未纳入。这个离线估算
支持保留现有预取节奏，避免单为合并 Face 唤醒而推迟先到期的取包。

短暖态的内核调度记录覆盖完整计时区间，两个应用线程换核 353/378 次，
已可运行但未在 CPU 上的间隔合计分别为 0.707/0.673 s。这项开销可观测，
当前证据不足以把 30 秒目标归因于绑核细化。生产采样中另有 115 个样本
沿 `PrefetchQueue` 的完成提交到 `BoundedWorkerPool::post`，叶节点在
`pthread_cond_signal` 的内核唤醒路径。现有 `runReadyTurn` 已在应用线程内
直接恢复通过校验的 step。重读现有诊断计数，三组短暖态每端各 560–568 项根包，
提交前平均耗时 0.6–19.9 µs，提交至开始平均 2.728–3.383 ms，实际执行时
至少 97.9% 已被当前算子等待。沿 `makeNetworkIo` 复核，通用 Core 队列确实
丢弃 `neededByStep` 调度提示，但[已有优先级对照](#共享执行模式下的根包任务排序对照)
曾切换到既有 role 就绪队列，结果已退化。沿用该反例，后续定位重心为应用线程
在这段排队时间内正在执行什么，以及它何时从等待转为可运行。

### T003 根包提交与应用线程睡眠

复用等待项修复的原安装及 R0 资源。两组短诊断通过独立参考及 11 个正常退出。
每组将两端 680/672 个根或成员任务与 `sched_switch`、`sched_waking` 对齐。
带阶段统计时，提交至开始处理 P95 约 14–15 ms，累计排队间隔约七成处于睡眠态。
短负载使用 `--performance-only` 后，P95 约 2.5/3.1 ms，睡眠占约 2%。
短跑不足以判断四轮解码的长尾。

用 `--performance-only --warmup-first-turn` 再采标准四轮。boot
`951bf03284864e1d8e3288a027cfab90`，诊断墙钟 **128.811 s**。独立参考验证 128 个
token 和四轮认证 checkpoint，11 个进程正常退出。根据安装版 ORT C API 表的
`Run` 入口捕获实际调用区间，和两个应用线程的 CPU 调度相交，共配对
7,744/7,616 个根或成员任务。根地址在取消后可重用，过期派发从相关性分析中移除。

| Provider | 派发入口至应用处理 P50/P95 | 睡眠占累计排队 | 实际在核 ORT 占累计排队 |
| --- | --- | ---: | ---: |
| 0 | 0.148/14.519 ms | 78.8% | 3.5% |
| 1 | 0.182/14.763 ms | 79.6% | 3.3% |

累计间隔存在重叠，不能直接换算成节省量。派发函数自身 P95 为 0.047/0.044 ms。
四轮纯计时复现长等待，优先检查使应用线程睡眠的具体调用。采样和分析在
`/var/lib/spec259-r0-57bb4f1fc/root-queue-r5.perf` 与
`c-queue-r5/root-queue-attribution-reviewed.json`。

两次追加观察的四轮诊断分别为 **110.957 s** 和 **109.736 s**。该两次的两端
排队 P95 为 1.60/1.67 ms、1.71/1.56 ms，与上面的慢样本差异明显。四轮任务
数和独立参考相同，保留原回执。追加探针精确映射 libstdc++ futex 的调用者，
识别到已挂起的 step 在 `ProviderRoleWorker::takeReadyTurn` 进行
`wait_for(0)`。一次四轮中，两端分别进入 futex 调用 **30,612/30,957** 次。
另有每端 7,387 次来自新读取在 `runSealedSteps` 初次检查。地址映射由安装
ELF 的机器代码和调试位置复核。在本机 GCC 9 的实现中，未就绪的零时长探测
仍进入内核 futex。探针的寄存器字段记录了 futex 期望值，定时调用的判断
以已核对的调用点为准。低延迟实跑也观察到了这段重复开销。

候选让已注册通知的挂起 step 只在已有结果通知到达后变为可运行。通知在值或
异常完成后设置执行者读取的状态，注册后再次唤醒覆盖同步通知先到的情况。
消费时仍从已完成的 future 取值并按原合同检查执行状态、截止时间和 lineage。
无通知入口及 collective 沿原等待调度器处理，未修改第一读屏障、线程预算或
网络协议。未在 `origin/KVCache@8027f6c6b` 找到同一事件调度入口可直接移植。
只读复核核对了生产包装器透传、取消、截止时间、晚到通知和延续所有权。

候选差异摘要 `b9a1f187db432d2be4c1f7488b6dc47fe03cdabc0b6eed024a7f95e01c0b82f2`。
复用普通 Waf 构建，相关目标一次通过（285.20 s）。`native-sampling`、
`prefetch-transport` 和 `tp-tests` 的 11 项定向回归、136 条断言通过，覆盖
同执行者队列、截止时间、无通知兼容、逐步预取、异常和取消以及非 Qwen 双端入口。
安装封存清单核对 50 项，使用 `candidate-event-ready` 复用 R0 已发布输入。

短暖态 boot `ed15af9b40af468f95dcdb352e8bd860`，Requester **18.659 s**，
两端分别记录 560/557 次 step 事件挂起后恢复，独立参考通过两轮及认证 checkpoint。
11 个进程正常退出。两端观察到峰值各 3 个线程，掩码仍为 `0–2`、`3–5`。
该短跑用于验证实际通知链，四轮收益使用独立的纯计时配对判断。
逐一反汇编新旧私有安装的 `takeReadyTurn`。旧版进入
`_M_futex_wait_until` 的调用点在已确认的轮询位置，新版在此函数内已无该调用。
首次读的检查和无通知路径仍用原 future 合同。

四轮纯计时初筛先跑候选，再跑基线。候选 boot
`a58897a36f504bf5859487ac8255cfa2` **122.806 s**，基线 boot
`50d23033b93141118d47a1d53ff7f4cc` **135.951 s**，相对改善 **9.67%**。
两侧源模型、输入、实际网络配置和绑核一致，独立参考均核对 128 个 token
及四个认证 checkpoint，两端样本峰值均为 3 个线程，11 个进程非强制退出。
该初筛支持冻结此候选，正式配对单独统计。ASan/UBSan 初次启动使用了本机
构建器不接受的 `-j3`，尚未开始编译，改用现有配置允许的 `-j4`。
保留第二次四轮调度原始记录的 Zstandard 归档。解压 SHA-256 与原件相同后，
将 517,875,840 B 原件替换为 37,295,995 B 归档，净回收 480,579,845 B。
详见 `/var/lib/spec259-r0-57bb4f1fc/c-queue-r6/archive-receipt.txt`。

`build-ASAN-UBSAN` 的 ASan/UBSan 构建完成（638.67 s），`native-sampling`
与 `prefetch-transport` 的 5 项、69 条断言通过。正式计划封存两侧安装清单、
部署和核掩码，交替顺序 AB/BA，单侧限时 600 s。内核 exec/clone/exit 用于
线程峰值读回，推理入口沿用 `--performance-only`。计划
`/var/lib/spec259-r0-57bb4f1fc/event-ready-formal-plan.json` 的 SHA-256
为 `00c3f8f2476d299797467d3b4963509a6d7d56c4f1a2658c6765455412e4aee4`。
第 1 对按基线→候选实跑，**132.333→126.735 s（4.23%）**。
两侧独立参考、认证 checkpoint、内核生命周期峰值各 3 及 11 个正常退出通过。
第 2 对按候选→基线实跑，基线 **135.238 s**、候选 **121.913 s（9.85%）**，
通过相同校验。
第 3 对按基线→候选实跑，**121.888→121.370 s（0.42%）**，通过相同校验。
第 4 对按候选→基线实跑，基线 **132.112 s**、候选 **123.587 s（6.45%）**，
通过相同校验。四对都缩短耗时，已观测配对改善中位数 **5.34%**，候选四轮
中位数 **122.750 s**，距 30 s 目标 **92.750 s**。四对都低于 10%，余下三对
已无法满足七对中位数要求，冻结批次判为未达到性能验收，未启动最终严格 KV。
保留已验证的事件恢复改动和原回执，继续以同一 R0 识别共享路径耗时。
后续逐对原值和 boot 位于 `/var/lib/spec259-r0-57bb4f1fc/event-ready-paired.jsonl`。

复查恢复时重建的角色上下文。`runReadyRole` 会重复绑定现有输入，
且为不能命中纯输出缓存的 sealed role 构造该 key。现有安装版短统计
`role-input-bind` 每端约 27–29 ms CPU，`role-exact-forward-cache-key`
约 4 ms CPU，已知 key 还有结果字段及既有用例依赖。先核对主时延边界；
此证据不足以将删除这些工作作为达到正式改善的主要路径。

在事件恢复候选上以和 `r5` 相同的低干扰探针复查四轮。boot
`f0d88c1bf3714402b7b28e03a23ed0e4`，诊断墙钟 **116.220 s**，逐轮独立参考和
11 个正常退出通过。两端与旧四轮样本各配对同样的 7,744/7,616 个任务。
排队 P95 为 **4.414/4.225 ms**，累计排队期间睡眠 3.439/3.067 s。
旧样本 P95 为 14.519/14.763 ms，另一旧实跑也观察过约 1.6 ms，
这些单次诊断的长尾对照保留原波动范围。新版仍有长等待，下一步核对剩余首次
就绪检查和应用线程睡眠的实际调用，不削减签名、授权、状态或撤销检查。
回执为 `/var/lib/spec259-r0-57bb4f1fc/c-queue-r8/root-queue-attribution.json`。

### T003 首次消费检查复用完成信号

在挂起队列上消减轮询之后，`runSealedSteps` 第一次检查仍会在本机 GCC 9
进入 futex。原四轮诊断每端记录 7,387 次来自此调用点的进入。候选将现有
`WorkReadyNotification` 的完成状态随 ready-queue 读取转发给 step。用同一个
控制块引用状态，future 先写入值或异常，再以 release 发布完成，消费端 acquire。
未提供该标记的旧接口沿用 future 检查，取消、超时、授权和输入接纳沿原路径。
就绪通知文件在 `origin/KVCache@8027f6c6b` 不存在，沿当前生产路径复核。

只读复核确认了两个预取入口、SelfFeedback 和 LocalPipeline 的网络转发，
并核对同步订阅、异常和关停顺序。追加字段涉及虚接口的 C++ 按值返回布局，
统一重建 DI、原生入口及测试。对已有真实传输 fixture 增加断言，分别在成员
尚被扣留、正常完成、验证异常和取消后核对通知所公开的完成状态。候选差异
摘要 `4902f5ea496e656248e1a40ba6489a5da0fb1face7c659203b84e5901676cf93`。

普通 Waf 重建通过（241.86 s），补齐 fixture 断言后增量构建通过（26.02 s）。
`native-sampling`、`prefetch-transport`、`tp-tests` 的 12 项、1,432 条断言通过。
隔离安装 `candidate-initial-ready` 核对了 50 项清单，复用已发布的 R0 输入及
候选侧暖态缓存。先跑短暖态确认实际通知链，再做四轮纯计时初筛。

短暖态 boot `01b8770f9374429488fd256231cc85f9` 用时 **19.930 s**。两端各
记录 558 次挂起恢复，独立参考核对两轮及认证 checkpoint。每端采样线程峰值 3，
11 个进程正常退出。四轮纯计时候选 boot `3b463fe0759b449c9bd73130b25b7807`
**117.442 s**，随后基线 boot `284f7508442f45fab0c90ce791934b63` **123.305 s**，
相对改善 **4.75%**。实际网络回读、配置、模型、128 个 token、各轮 checkpoint
和正常退出一致。此候选的初筛仍低于目标，没有重复启动正式七对。

复用前两份完整调度采集。在两端 Face 和应用线程的完整计时窗内，唤醒请求后至在核
与被抢占后等待的四条时间线取并集，旧样本为 **23.645 s**，事件恢复样本为
**18.950 s**，这些区间中只有落在关键路径的部分有机会转化为墙钟收益。短暖态中
采样到的同步 token 事件交付约 13–14 ms/8 事件，当前优先核实 CPU 调度影响。
仅对新候选的一次诊断运行，在预热时把各 Provider 的 Face、应用和辅助线程
分别绑定到其现有三核，计时前回读。保留原拓扑和纯生产负载，单列诊断结果。

绑核样本 boot `2b039ffad2224c4e892421f0cd91e3e5` 完成四轮 **120.716 s**。
同制品较早的整进程掩码样本为 **117.442 s**，这次多用 3.275 s（2.79%）。
两侧实际链路回读、模型摘要和四轮 token ID 相同，各通过认证 checkpoint、
前缀 64/128/192/256 与 11 个非强制退出。两个 Provider 的采样线程峰值均为 3。
计时开始的线程核回读见
`/var/lib/spec259-r0-57bb4f1fc/c-lane-affinity-initial/lane-affinity.json`。
这是一组单次顺序诊断，当前结果无法支持增加逐线程绑核配置。

对同一候选的四轮诊断 boot `a16b3ed0d87d43de8758d0d85738ebdc`，只在计时
开始后对两端 Provider 采样 25 s，199 Hz CPU clock，保留生产模式。3,535 个
样本无丢失，564 个叶节点为 `do_epoll_ctl`，其中 326 个来自发送，229 个来自
精确读启动，均在非 Face 线程。此组为 **109.992 s**，通过 128 个 token、
四个认证 checkpoint 和 11 个非强制退出，运行入口已成功；外层采样脚本在
末尾报 shell 语法错误，原始 `up.exit`、`oracle.log` 和 `perf.log` 保留。
证据位于 `/var/lib/spec259-r0-57bb4f1fc/c-cpu-initial-ready/`。

用当前 Boost 和单一 I/O 上下文，在各自 Provider 的两核间执行 24,000 次同步
完成的无负载唤醒对照，两个核对顺序相反。Asio 投递的 P50 为
13.58/15.96 µs，`eventfd` 通知为 14.06/17.41 µs，P95 为
16.24/18.72 与 16.12/20.48 µs。该微基准仅估计已有接口的唤醒代价。
结果不足以为生产路径引入另一套 Face 唤醒队列。

以同一差异重建 `build-ASAN-UBSAN`（313.23 s）。`native-sampling` 与
`prefetch-transport` 的 6 项、1,299 条断言通过，覆盖串行执行者、挂起恢复、
成员占用、异常和取消。复用隔离安装且无需重新发布模型。当前候选的独立初筛
改善 4.75%，同制品采样诊断计时落在 109.992–120.716 s，尚无法稳定估计成对
收益，按原 R0 配置开始 AB/BA 配对。正式计划封存于
`/var/lib/spec259-r0-57bb4f1fc/initial-ready-formal-plan.json`，摘要为
`0ef4fe3bcf7845e13fa4c61d1e555aab7c1903e2b36db8e767280bad4904adcd`。

当前候选两组正式对照通过；每侧四轮参考、认证 checkpoint、内核 TID 峰值 3
和 11 个非强制退出均核对。原值存于 `initial-ready-paired.jsonl`。

| 配对顺序 | 原版 | 候选 | 改善 |
| --- | ---: | ---: | ---: |
| 原版→候选 | 125.692 s | 119.942 s | 4.57% |
| 候选→原版 | 122.976 s | 117.680 s | 4.31% |

第三组原版 boot `3b561416aa5040baacddeb7390237377` 在第四轮返回
`DI_MODEL_OBJECT_KEYS_INVALID`，Requester 退出 1。保留前三轮输出和
11 个非强制退出回执。脚本因此结束，候选侧未启动，失败不计入改善。
同一通用错误在旧三核诊断里已出现。源码复查发现
`consumeProducerCryptoUntil` 用 `io.stopped()` 判定接纳等待结束，而
原生 Provider 的 `Face::processEvents(100ms)` 周期停止再恢复同一上下文。
`origin/KVCache@8027f6c6b5e` 的接纳实现使用同样的判断。
当前实跑仅报告通用接纳错误，需用受控停泵复现区分这个条件。

沿现有接收者 fixture 显式暂停 Face，提交真实密钥胶囊，再恢复同一上下文。
修改前回归失败，4 条断言有 3 条失败，证明当前等待代码会过早退出且未解出原密钥。
改由 Provider 的真实关闭标志判定关闭，继续检查原有效授权和截止时间。
普通合批构建 91.88 s，5 项密钥接纳和签名用例共 133 条断言通过，覆盖恢复、
认证上下文、过期、撤销和共享执行容量。实际传输的成员挂起用例 1,285 条断言通过。
新隔离制品 `candidate-crypto-pump` 的 50 个清单项已复核。正在通过相同 R0 四轮
确认修复后的安装路径，原版实跑失败的具体拒绝条件仍缺独立跟踪。

新制品 boot `4312e72e4aec4f4298c933f95198a586` 四轮 **117.697 s**。比对第二组
候选，除制品与实例路径外配置、实际网络回读、模型摘要和全部 128 个 token ID
一致。四个 checkpoint 认证、前缀 64/128/192/256、两端采样线程峰值 3、
核掩码 0–2/3–5 及 11 个非强制退出均通过。单次验证确认安装路径可运行，
未把该结果加到正式提速统计。新差异摘要为
`b5d4784ab245dcbcd2b1f76033b9c7dd423b62a810649d950fcdf5be7869b766`，
安装清单摘要 `7d8e3147504552e2741adb0bb73a8897217bd152eaca055899b51eb518a0699a`。
同差异的 `repo-persistent-service` ASan/UBSan 构建用时 117.02 s，5 项、
133 条断言通过。

上述 CPU 采样有 18 个栈落在 `runSealedSteps` 的整个 `RoleExecutionContext`
复制中。一次子图调用只需要改变 step 和 slot 字段，但复制了角色已接纳的输入
与索引。在同步 runner 调用期间复用同一个栈上上下文，调用后恢复模板参数和回调，
保持归约观测、执行守卫、数据接纳及输出可见性。
普通构建通过（236.04 s）。第一次测试加载了全局旧库，第二次未绑定 canonical
模型，按构建库路径及离线验证的 Qwen3-0.6B 模型清单重新选择后，
8 项 `tp-tests`、1,444 条断言通过。覆盖已有的小图真实工厂、原生多端及
等待续跑等边界。当前私有安装的四轮验证与旧修复候选独立比较。

相邻四轮初筛按候选→原版运行。候选 boot `69375db0e1f84249848c861e2c318561`
**110.974 s**，原版 boot `a53f8c905e3044aea474cb3de663802a` **121.952 s**，
改善 **9.00%**。核对同源模型、配置、qdisc/class、全部 token ID、四个认证
checkpoint、各端采样线程峰值 3 和两侧各 11 个非强制退出。当前差异摘要
`fc73c819ad2ee2d67b912ced7fbe45f331f89b59868ea299b796cf15d7113f65`，
安装清单摘要 `f0eacb3ce8e72c818950f6cfb925801789e76097dcdb00c5e78e65e6ab9f638d`。
两侧原始回执在 `/var/lib/spec259-r0-57bb4f1fc/{b,c}-step-context-four-turn`。

另用实际 Boost 版本模拟应用线程投递及两个 Face 本地后续投递。默认并发提示的
两个核对 P50 为 11.49/11.98 µs，提示设为 1 时为 11.79/11.88 µs。
当前证据不支持改变 Face 的调度配置。

同一候选复用 sanitizer 树构建 `tp-tests-asan`（329.28 s），5 项、
111 条断言通过。为隔离接纳故障对正式性能比较的影响，对照只在
`57bb4f1fc` Core 源上应用同样的 Face 停泵接纳修复。单独重建 Core（154.71 s），
编译器、编译和链接标志与普通树相同。重新安装后导出符号集一致，原版 DI 库、
Repo 静态库、Provider、Requester 和 oracle 二进制逐字节一致。安装清单有
56 项，摘要 `178bb2f550584023e7d07f5c27843f4ca585cb5fe137eb9b7a7b6b876a507f41`，
新 Core 摘要 `91195a4c7d4215b9c6afb8b0555c0528b2857c989fd7aecc1b5f55be9548cc63`。
动态链接和部署检查通过。临时源与 Core 构建确认无挂载、无进程引用后回收
1,228,521,472 B，保留封存安装及修复差异。

从同一 R0 输入重新开始七对，既有配对留作历史。两侧公共修复、安装清单及配置
封存于 `/var/lib/spec259-r0-57bb4f1fc/step-context-formal-plan.json`，
摘要 `353d3495eedd11a4db417a2da6d14766dfcc4037407f25eb63aef071e95e7036`。

前六对两侧均通过四轮参考、认证 checkpoint、每端内核 TID 峰值 3 和
11 个进程非强制清理。两侧使用共同的接纳修复，这批无密钥接纳拒绝。

| 配对 | 对照 | 候选 | 改善 |
| --- | ---: | ---: | ---: |
| 1 | 129.769 s | 119.647 s | 7.80% |
| 2 | 135.343 s | 123.765 s | 8.55% |
| 3 | 138.887 s | 114.408 s | 17.63% |
| 4 | 132.624 s | 122.681 s | 7.50% |
| 5 | 136.060 s | 114.006 s | 16.21% |
| 6 | 133.303 s | 120.237 s | 9.80% |

六对全部提速，已观测配对改善中位数 **9.18%**，候选中位 **119.942 s**，
距 30 s 目标 **89.942 s**。已出现四对改善低于 10%，第七对即使任意快，
七对中位数上限仍为 9.80%，因此结束本候选配对。最终严格 KV 尚未执行。
原始数据位于 `/var/lib/spec259-r0-57bb4f1fc/step-context-paired.jsonl`。

在同一候选上做两对调度诊断。计时前核对 Provider-0 的 Face 和应用线程共用 CPU 0，
Provider-1 共用 CPU 3，辅助线程各在 CPU 2、5。每对保持原来的三核分配、拓扑和输入。
第一对为同核 **114.334 s**、未逐线程绑定 **122.187 s**，改善 **6.43%**。
第二对为同核 **119.209 s**、未逐线程绑定 **112.374 s**，耗时增加 **6.08%**。
四侧均校验全部 token ID、四个 checkpoint、两端采样线程峰值 3、实际链路及
11 个非强制退出。诊断方向相反，尚无证据支持采用同核绑定。
原始回执位于 R0 根目录的 `c-co-located-lanes`、`c-after-co-located`、
`c-co-located-repeat` 和 `c-after-co-located-repeat`。

核对已退役的三个私有安装的挂载、进程引用和文件摘要后，回收 35 个单链接 ELF
及静态库，分配量 1,043,210,240 B。保留安装清单、实验原始回执和仍有其它硬链接的文件。
回收清单位于 `/var/lib/spec259-r0-57bb4f1fc/retired-candidate-binaries-0840.json`。

#### 已挂起依赖的执行器短轮询

用封存制品重跑同一 R0 四轮。boot `35b3b3de5be6408083193a5f312becc9`
通过独立参考和清理，采样诊断墙钟为 105.078 s。两端在计时开始后各采集同一
30 s 区间，合计 4,414 个 CPU 栈。叶节点有 732 个 `do_epoll_ctl`
和 741 个 `__lock_text_start`。后者中可见
`markReadable → PrefetchQueue::dispatch → BoundedWorkerPool::post →
pthread_cond_signal → futex_wake → try_to_wake_up`，232 个 Face 栈经过
精确读取的 `markReadable`。这个调用边唤醒已有的串行应用工作线程。

在已挂起且有截止时间的附着工作源上，每次工作线程变为空闲后试一次最多
250 µs 的轮询，收取已有任务通知。保留同一互斥锁下的任务选择、退出和截止检查，
以及未及时就绪时的条件变量等待。无附着源的池不会进入轮询。
`origin/KVCache@8027f6c6b5e` 未定义对应的附着工作源。
普通增量构建 490.64 s，三组聚焦选择共 11 项、1,447 条断言通过。
安装清单有 50 项，隔离制品位于 `candidate-ready-poll`。

短暖态 boot `9949dc81dc1142f399c549686214964b` 两轮通过，用时 17.149 s。
相邻四轮初筛按短轮询候选→上一候选运行。除制品与各运行的独享路径外，
配置、两端核掩码、实际 qdisc/class、源模型摘要和全部 token ID 一致。

| 制品 | boot | 四轮墙钟 | Provider 端 CPU 秒 |
| --- | --- | ---: | ---: |
| 先跑，短轮询 | `42da1d55237c42d7a945163ec79ebd16` | 98.092 s | 42.03 / 46.07 |
| 后跑，上一个候选 | `2b1fbf839ede4a61b6111a28bff76c7d` | 118.641 s | 37.49 / 42.13 |

墙钟缩短 17.32%，两个 Provider 的合计 CPU 时间增加约 8.48 s，读数来自
计时 Requester 生命周期内的 `/proc/<pid>/stat` 采样。两侧各端峰值均为
3 个线程，独立参考、四个 checkpoint 和 11 个非强制退出均通过。
这是相邻初筛，正式配对继续使用 `baseline-crypto`。
最终构建在重新取得调度锁后释放轮询时临时持有的工作源引用，再由原调度循环重新确认
工作源。回归、私有安装和 ASan/UBSan 先于正式计时。

最终普通构建 461.17 s，11 项、1,465 条断言通过。ASan/UBSan 构建 554.56 s，
7 项、1,308 条断言通过。源码差异摘要
`495131ca8cb19d5cb9c9e6883b75e5c47c1ac302d4f29ca428d6b18ea70d301d`，
50 项安装清单摘要
`63a2f15cdd4f624d02c88914529b83cc45c9a4e9c6b01a049722d6fe564848b8`。
制品位于 `candidate-bounded-poll`。

最终制品复用同一 Repo 发布和派生模型缓存，从新 Provider 进程检查短冷态。
boot `7daec67f86374c8593e124daa0ba80e0` 计时 Requester 为 38.890 s。
另以独立预热请求检查短暖态，boot `08eedd2182fe461aad25fb1de057fa28` 为
15.354 s。两侧均通过两轮独立模型参考、checkpoint 和非强制清理。
正式对照计划位于 `/var/lib/spec259-r0-57bb4f1fc/bounded-poll-formal-plan.json`，
摘要 `50dd6478c1061cc76818730d0ef17a5db9e05ecd4c7f7d8616aca593cd7a0abc`。

历史绝对耗时同时保留三条。T001 原安装纯计时 **59.205 s**，旧三线程制品的
带采样归因运行 **60.828 s**，较早完整 K 本地输出候选在一次临近对照中 **70.087 s**。
旧 59.205 s、70.087 s 与本轮第 4 组候选的独立回执采用相同模型源摘要和
tokenizer 文件，四轮实际输入文件及前缀长度一致。两版计划的差异为服务名，
已封存制品和发布命名空间不同。正式配对衡量相对当前基线的收益，历史值保留作绝对耗时参照。

同一最终候选的第 4、5 组分别为 **110.411 s**、**64.536 s**，两端 Provider
合计 CPU 时间为 **85.35 s**、**83.24 s**。从生产 journal 的 checkpoint 时间看，
第 4 组候选四轮各约 26–29 s，第 5 组各约 16 s。同一基线安装在第 5 组内已从
第一轮约 37 s 降到第四轮约 16 s。这支持把主要波动继续追到依赖交接和等待时间；
这组低开销回执没有逐段时序，无法将波动归因到某条队列或宿主机上的特定事件。

#### 七组正式配对

同一有线 MiniNDN 运行 `Qwen3-0.6B INT4`、两 Provider 1:1、ONNX CPU、完整 K
本地输出。按冻结顺序以 `cluster up --performance-only --warmup-first-turn` 分别
跑四轮。计时 Requester 每轮输入和生成各 32 token。计时内不启用 KV 捕获、逐包日志
或独立参考。外侧采集进程/线程生命周期和 CPU 读数，退出后离线核对生产 journal。
两端观察到 CPU 掩码 `0–2`、`3–5`，全生命周期线程峰值均为 3。实际链路为
Provider 双向 99 µs、Requester 双向 2 ms、各 1 Gbit/s。

| 组 | 顺序 | 基线 s | 候选 s | 配对改善 |
| ---: | --- | ---: | ---: | ---: |
| 1 | 基线、候选 | 138.089 | 110.443 | 20.02% |
| 2 | 候选、基线 | 137.938 | 112.101 | 18.73% |
| 3 | 基线、候选 | 134.554 | 107.390 | 20.19% |
| 4 | 候选、基线 | 137.687 | 110.411 | 19.81% |
| 5 | 基线、候选 | 115.134 | 64.536 | 43.95% |
| 6 | 候选、基线 | 130.425 | 104.293 | 20.04% |
| 7 | 基线、候选 | 137.580 | 107.862 | 21.60% |

七组全部改善，配对改善中位数 **20.04%**。基线、候选四轮中位数为
**137.580 s、107.862 s**，候选吞吐 **1.187 token/s**，距 30 s 目标
**77.862 s**。两端合计 CPU 时间的样本中位数由 **82.34** 升至 **85.21 CPU s**。
每次运行的 128 个 token 均通过独立参考，认证前缀为 64/128/192/256。逐对 token
完全一致，11 个进程组各自非强制退出，无遗留运行命名空间或接口。
冻结基线与候选采用相同的 Face 加密关闭条件修复。
原始配对与汇总位于 `/var/lib/spec259-r0-57bb4f1fc/` 的
`bounded-poll-paired.jsonl` 和 `bounded-poll-formal-summary.json`。

最终安装制品另跑一次严格 KV，boot `83f740be59e54933946a54d0f72eaa7c`。
两轮各 32 入 / 4 出，前缀 36/72。独立 ONNX 参考使用既有容差校验两个真实
Provider 分片，比较 **29,818,880** 个 KV 值，最大绝对误差 **0.0**。连续状态计数、
输入 token 范围和认证 checkpoint 均通过。10 个进程组正常退出，无剩余命名空间或接口。
诊断 Requester 耗时 41.239 s，单独记录。原始回执位于 R0 根目录
`c-bounded-poll-exact/{up.json,oracle.log,runtime-sample.json}`。

验收结束后核对挂载、运行进程引用和全局加载器缓存。按安装清单验证摘要，退役
`baseline`、`baseline-crypto`、`candidate-bounded-poll`、`candidate-ready-poll`
和 `candidate-step-context` 的 59 个单硬链接 ELF 或静态库。分配量
`1,877,028,864 B`，根分区可用空间由 `48,005,177,344 B` 增至
`49,882,206,208 B`。原安装清单、隔离部署配置与实验回执保存在各自目录。

`spec259` 本地提交 `2f922ae84` 的代码差异摘要与上述冻结候选一致。

### T004 复原历史性能对照

从 `2f922ae84` 的普通 Waf 构建目录重新安装到 `t004-current/usr/local`。安装用时
4.721 s，50 项安装清单逐项与 T003 最终制品一致。保留 R0 已验证发布和暖态缓存。
全局原安装的 DI 库摘要
`eb7b0f65797085a5d2c6162c145386b4c03a729789e079f3a2f4404f41864c27`
与 59.205 s 的早期制品记录吻合。70.087 s 样本使用的 DI 摘要前缀为
`3d23f0c30420dae6`，它是另一制品。隔离检出合入前的 checkpoint `e967be8a5`，
用同一全局依赖完成 Waf 配置，作为后续历史源码对照。

原安装以同一 R0 发布、拓扑和绑核启动，首次在 Provider 参数解析明确拒绝
`ack-threads=0`，该版把 ACK 线程参数交给要求正数的解析器。该次未进入推理。
复跑按早期启动配置省略三个 Provider 参数 `ack-threads`、`handler-threads`、
`runner-cache-entries`，保留当前模型、拓扑、授权、节点亲和性和输入。
复跑已进入两端冷模型组装，独享派生缓存为 `t004-old-cache`。旧版实测线程与耗时
在收到短跑回执后核对。运行目录为 `t004-old-short`、`t004-old-short-r2`。

旧原安装短跑 boot `f020f260d5db4de1b7e64ef3b8f2088c` 通过两轮 32 入 / 4 出、
认证前缀 36/72 和独立参考。冷态 275.986 s，进程采样峰值为 77/76，10 个进程组
正常结束。使用同一发布和各自预热后的缓存，交替跑两对纯推理。

| 顺序 | 旧原安装四轮 | 当前安装四轮 | 旧版线程峰值 | 当前版线程峰值 |
| --- | ---: | ---: | --- | --- |
| 旧 → 现 | 111.381 s | 108.334 s | 76/75 | 3/3 |
| 现 → 旧 | 110.523 s | 106.078 s | 76/75 | 3/3 |

四次均核对实际安装库、相同模型摘要、128 个相同 token ID、四个认证 checkpoint、
两端核掩码和实际 qdisc/class。每次 11 个进程组非强制退出，无残留命名空间或接口。
进程峰值来自内核 exec/newtask/exit 记录。原始回执位于 R0 根下的
`t004-{historical,current}-arm-{1,2}`。旧安装本次未重现 59.205 s，且使用了旧默认
线程配置。两对结果用于诊断，不能单独判定所有版本在同一线程预算下的差异。

合入前的 `e967be8a5` 已开始在一个有空间预算的临时 Waf 构建中生成九个必需的
安装目标。重建制品会按其实际摘要记录，早期 70.087 s 的原安装摘要仍单独保留。

#### 同一制品的单 Provider、PP、TP 对照

复用同一 `2f922ae84` 的原生程序和动态库。向这套私有安装补入当前已验证 Ops
入口以运行准备器，原 50 项 native 安装清单另存为 `native-only-install-manifest.json`。
实际执行的 Ops 解释器和包与前两对诊断一致。沿同一 ECDSA、CPU、原始模型和
`qwen-cpu-tp-star.conf` 拓扑生成单 Provider 与两阶段 PP 各自的发布；两个 Repo 发布
过程分别为 `26d11d24c9e84303ac5dfe5eec299059` 和 `bae0babbeebc4c5d8821e0397181e34e`，
各 8 个进程非强制退出。PP 的层范围为 `[0,14)`、`[14,28)`。

三组均匹配四份输入的逐文件摘要、运行时三个线程相关选项和每端 3 个逻辑 CPU。
单 Provider 使用 `0–2`；PP/TP 分别在 `0–2`、`3–5`。依单 Provider → PP →
TP 顺序以 `cluster up --performance-only --warmup-first-turn` 串行计时。计时外
的独立参考核验 128 个相同 token、四个认证 checkpoint 和前缀 64/128/192/256。
实际网络 qdisc/class 和源模型摘要一致。线程峰值为内核记录，格式为全程/计时窗内。

| 布局 | 四轮 s | 输出 token/s | Provider CPU s | 各 Provider 线程峰值 | 非强制退出 |
| --- | ---: | ---: | --- | --- | ---: |
| 单 Provider | 23.693 | 5.402 | 20.96 | 3/3 | 10 |
| PP 14/14 | 26.843 | 4.768 | 8.61 + 14.28 | 3/3、4/4 | 11 |
| TP 1:1 | 107.710 | 1.188 | 44.09 + 49.79 | 3/3、3/3 | 11 |

PP 比单 Provider 多 3.150 s，TP 比 PP 多 80.867 s。TP 的两端合计 CPU 时间也是
PP 的 4.10 倍。PP 后端存在四线程峰值，实际亲和仍限制在三个逻辑 CPU。这个同版布局
对照表明慢点与 TP 路径相关，需要同时解释额外工作和等待。仅凭合计 CPU 时间，无法
量化模型图重复计算、包处理、队列和网络等各自的份额。原始证据位于 R0 根下的
`t004-layout-{full,pp,tp}-warm`。三组是布局对照，均为一次暖态样本。

历史源码安装首次到安装步骤时，由于自建暂存的上级目录属 root，Waf 无法创建
`usr/local/lib`。修正四个暂存目录的归属后在同一构建树继续，生成 48 项安装清单。
重建 DI 库 SHA-256 为
`4b087651a2f768eb893c97bf6b996fad3e8d2627c47d1f29c0c5bc61cb278c3a`，
是有明确提交来源的重建制品，早期 70.087 s 的原二进制摘要不同。
重建版已在同一 R0 发布和三核配置下开始短冷态验证。

重建版短冷态 boot `c361f75be420441e9f9b8effe348024c` 通过两轮 32 入 / 4 出
的独立参考，耗时 279.341 s。四轮暖态 boot `5d9977277c994f688bc7493b59e94491`
为 **122.845 s**，两端峰值各 3，128 个 token、四轮认证 checkpoint 和 11 个非强制
退出通过。该次用同一模型发布和实际链路。重建版本在当前条件下也未复现早期低耗时。

#### TP 的 CPU 采样与待验证的短轮询调整

在 107.710 s 布局对照结束后，独立运行当前制品，从计时 Requester 启动 3 s 后
对两个 Provider 与各 NFD 用 151 Hz CPU clock 采样 25 s。诊断 boot
`80bf538b5c28467cb7f090e0e4fe11bb`，用时 106.529 s，通过同一独立参考和正常退出。
外层脚本在完成后报 shell 语法错误，已从 `up.json`、`oracle.log`、`profile.log`
和已捕获的内核数据独立核对采样及运行结果。

共 3,251 个样本。其中 Provider 2,896 个，NFD 355 个。Provider 的独占叶节点中，
内核 1,441 个（49.8%），ONNX Runtime 659 个（22.8%），加密库 51 个（1.8%）。
内核叶节点含 `do_epoll_ctl` 503 个、`__lock_text_start` 474 个及
`exit_to_user_mode_prepare` 430 个。记录位于 `t004-cost-tp/active-cpu.perf`。
采样覆盖首个计时轮的一段，不能把这些比例直接换算为整次墙钟节省量。
包含子调用的计数中，精确读启动出现 515 个样本，Face 发送 302 个，依赖就绪投递
176 个。三类可重叠。紧凑授权检查只有 34 个样本，继续保留现有权限及验签路径。
503 个 `do_epoll_ctl` 样本均在应用线程。474 个内核锁样本中的 370 个在 Face
线程。后续通过实际调用栈核对两侧开销，再判断哪些跨线程通知可以合并或省掉。

沿 `PrefetchQueue::dispatch → BoundedWorkerPool::post` 和已挂起工作源复核。
T003 的 250 µs 轮询曾改善同机配对，当前先将**同一次、同应用线程、同截止时间**
下的轮询上限定为 1 ms 做单变量候选。保留队列唤醒、同一互斥锁下的期限/终止复查、
网络路径与 Provider 线程上限。对同一安装基线测墙钟与各端 CPU 时间。上一轮
`origin/KVCache@8027f6c6b` 没有附着工作源的结论已从当前引用复核。

1 ms 候选只有 `common.hpp` 的一个时长改动，差异摘要
`050b25939034ec883577d9334c326d777d83452cf88b9d1a2d54e3c291a40b28`。
同一 Waf 构建树增量用时 481.226 s，隔离安装清单 50 项，摘要
`ca30136488994be16af3012dd3f6c6c64327778e3bf374f7dc975e13498b95f8`。
现有 `native-sampling`、`prefetch-transport` 和 `tp-tests` 分别实际执行 4、4、3 项，
全部通过。短暖态独立核验后，按 250 µs → 1 ms、1 ms → 250 µs 运行两对四轮初筛。

短暖态 boot `9d07e2bc1ffa4429b5053cef8ed4770e` 为 16.703 s，8 个 token 含两个独立
核验的认证前缀，11 个进程正常退出。四轮两对的实际结果如下。

| 顺序 | 250 µs s | 1 ms s | 墙钟改善 | 两端合计 CPU s |
| --- | ---: | ---: | ---: | --- |
| 250 µs → 1 ms | 108.014 | 103.686 | 4.01% | 85.64 → 101.96 |
| 1 ms → 250 µs | 105.049 | 97.060 | 7.60% | 85.24 → 103.87 |

四次均通过 128 个相同 token、四个认证 checkpoint、链路、线程全程峰值 3/3 和
11 个进程组非强制退出。回执位于 R0 根的 `t004-poll-{250,1000}-arm-{1,2}`。
较长轮询用约 16–19 个附加 CPU 秒换取约 4–8 秒墙钟，仍与 30 s 有明显距离。

下一独立候选保留 1 ms 对照，只让原生 Provider 把同一个主线程驱动的 Face 构造为
`ndn::Face(faceIoContext)`，其中 `boost::asio::io_context` 显式给出 1 的并发提示。
从安装 Boost 头文件确认此提示保留锁，运行该上下文的线程可把内部投递先放在线程
本地队列。Native 主循环、证书引导与退出泵仍使用原线程，安装与应用 Worker 继续从
其它线程投递。该候选只改 Provider 入口，比较两侧 CPU 和墙钟，核对实际加载制品。

在关闭这些运行并核对进程与挂载引用后，回收旧原安装的独享派生缓存
`t004-old-cache` 和已安装出库的临时历史源码工作树。根分区分别净回收
3,876,024,320 B 和 2,236,264,448 B，保留 Repo、已安装对照、源码 Git 身份与回执。

#### 复核历史约 60 秒的切分、日志与慢点

按 Requester 的实际运行配置复核，59.205 s 和 60.828 s 都使用历史
`partial-sum` 路径。所有对照的四份输入文件、tokenizer 和星形拓扑摘要相同。
59.205 s 与其相邻 98.906 s 候选都显式启用 `--performance-only`，后者实际配置为
`full-k`。完整 K 修正了旧路径的 FP32 累加精度，其早期双归集有每层四次交接。
本地消费 O/down 结果后回到每层两次交接，代价是两 rank 各自计算完整 O/down 输出。
该模式早期 63.926 s 的独立回执和当前 107.710 s 样本见上文。

更正旧原安装复跑的对照边界。T004 的 110–111 s 两次诊断给旧安装传的是当前 R0
catalog。它声明 `full-k-local-output`，但旧 DI 二进制无 `tensor_projection`
及完整 K 本地投影标记，历史源码也没有该分支。这两次能确认旧安装在当前部署和负载
下也会慢，不能作为两个版本实际执行同一完整 K 路径的证据。

60.828、75.592、67.065、98.764 s 四次的九项二进制摘要清单逐字节一致，
同一个 Linux boot、同样的绑核。67.065 与 98.764 s 的生成配置只差各次输出目录，
且都开了 `--timing`。较慢一次的两端 ORT CPU 合计还低 0.416 s，解码期间发布
到远端 ready 的区间并集却多 31.432 s，四轮多 31.699 s。60.828 与 75.592 s
的配置同样只差输出目录，均关闭详细计时，前者额外做了 25 s CPU 采样。

直接复查 Provider 日志。59.205、60.828、75.592 s 的两端各合计 28,842 B，
107.710 s 为 28,832 B，前三者均无逐依赖阶段日志，当前也无。60.828 和 75.592 s
另有少量 ACK/Requester 统计，59.205 和 107.710 s 的纯计时均已关闭这些统计。
已有数字支持继续隔离 Face、NFD 设备队列和应用就绪开销。记录 `--timing`
日志的干扰单独验证，保持正式计时只含生产工作。

## 30 s 目标与 full-k 固有下限的核算（本轮分析）

新目标：把 0.6B 四轮 TP 压到 30 s 内。当前 107.710 s，需减少 72.1%。
本轮先用三布局实测做可行性核算，再决定优化方向。

### 三布局的 CPU 与墙钟关系

| 布局 | 墙钟 | Provider CPU | 核 | 利用率 |
| --- | ---: | ---: | ---: | ---: |
| 单 Provider | 23.693 s | 20.96 s | 3 | 29.5% |
| PP 14/14 | 26.843 s | 22.89 s | 6 | 14.2% |
| TP 1:1 | **107.710 s** | **93.88 s** | 6 | 14.5% |

**TP/PP 的墙钟比 4.01x，CPU 比 4.10x，几乎相等。**这说明 TP 的慢主要来自
**做了 4 倍的 CPU 工作**，而不是等待——若只是等待，CPU 不应同比例上升。

### full-k 的固有代价

`full-k-local-output` 的实现（`native-qwen-tensor-split.cpp:2747`）：

```cpp
if (localOutput && producer.unitId != step.unitId) continue;
```

本地已有输出就不建立跨 rank 依赖，因此**每个 rank 必须自己算完整的 O/down 输出**。

按 Qwen3-0.6B 几何（H=1024, FFN=3072, QH=16, KVH=8, HD=128, V=151936, 28 层）：

| 项 | 每层参数量 |
| --- | ---: |
| QKV | 4,194,304 |
| **O** | **2,097,152** |
| gate / up | 各 3,145,728 |
| **down** | **3,145,728** |

**O + down = 5,242,880，占每层 33.3%；全模型含 embedding 后占 24.6%。**

### 关键核算：30 s 是否可达

| 步骤 | 值 |
| --- | ---: |
| PP 墙钟（同一制品） | 26.843 s |
| full-k 固有增量 | × 1.246 |
| **理论下限** | **33.5 s** |

而实测 TP 为 107.710 s，即 **93.88 s CPU 中约 2.77x 是超出 full-k 下限的额外开销**
（内核 49.8%、调度、跨 rank 传输）。

### 结论

**即使把全部额外开销压到零，full-k 的固有代价也使最低值约 33.5 s，高于 30 s 目标 3.5 s。**

这给出两条路径：

1. **消减额外开销**（当前 107.710 → 33.5 s 的区间），这是主要空间，但下限止于 33.5 s；
2. **减少 full-k 的固有代价**，需要让 rank 之间共享 O/down 结果而不重复计算，
   同时保持 FP32 累加精度 —— 这正是 `partial-sum` 做不到的地方
   （实测 KV 超差 2,374、logits 超差 34,930）。

**因此 30 s 目标要求同时做到两者，而不只是调优轮询与通知。**本轮只做核算，
未改代码、未跑测量。

## 测量方差与主机干扰（本轮，先于任何优化的发现）

目标是把四轮 TP 压到 30 s 内。本轮在选优化点之前先核对了历史样本的方差，
结果说明**当前测量不足以支撑任何单变量结论**。

### 同一制品的方差

`candidate-name-reuse` 这一份制品被两次独立测量：

| 场景 | 四轮墙钟 | 备注 |
| --- | ---: | --- |
| `pair1-candidate`（紧邻 `pair1-baseline`） | **66.919 s** | 峰值线程 3/3，oracle 通过 |
| Face 唤醒诊断（同一 Core/DI SHA-256） | **118.726 s** | 峰值各 3 线程，oracle 通过 |

**同一制品差 77%。**

历史四轮暖态样本（混制品）：

```
66.919  72.694  82.577  93.221  95.232
107.710  107.862  118.726  122.845  129.287
```

极差 **62.4 s（1.93x）**。

### 已记录的干扰源

| 运行 | 墙钟 | 记录的原因 |
| --- | ---: | --- |
| `09-name-reuse-quiet` | 119.559 s | 后台 `waf build -j2` 抢核，**不采信** |
| `13-name-reuse-clean-quiet` | 95.232 s | 宿主机负载期（ORT 与 `runQueue` 同步抬高） |

### 本轮的现场核查

```
$ nproc                 → 6
$ uptime                → load average: 1.53, 3.21, 3.94
$ ps -eo pcpu,comm      → gnome-shell 12.7%, Xorg 10.0%, code×3 ≈10%
```

**这台机器是 6 核桌面环境，而测量要求 Provider0 绑 `0,1,2`、Provider1 绑 `3,4,5`
——覆盖全部 6 核。**桌面进程（合计约 33% CPU）与测量直接竞争，且其负载本身在波动
（1 分钟 1.53 vs 15 分钟 3.94）。

### 结论

**30 s 目标的当前障碍不只是代码。**

在 6 核机器上让两个 Provider 各占 3 核，同时桌面占用约三分之一 CPU，可使同一制品
在 66.9–129.3 s 之间波动。**任何 4–8% 的候选改善（如前一轮的 1 ms 轮询 4.01%/7.60%）
都淹没在这个噪声里**，无法区分。

因此下一步的顺序应是：

1. **先稳定测量**：在无桌面负载的窗口运行，或记录每次测量的 `load average` 与
   `/proc/stat` 抢占计数，把干扰量化后作为协变量报告；
2. **再评估候选**：只有超出噪声带的差异才值得继续。

**本轮未改代码、未跑测量。**这一结论修正了"直接找优化点"的路线 ——
在没有可复现基线的条件下优化，会把噪声当成收益。

## 纠正：主机干扰被高估（本轮实测）

上一条记录据 `ps` 的 `%CPU` 估算桌面占用约 33%，并据此认为测量被严重污染。
**本轮实测证明这个估计是错的。**

### 实测方法

`ps -eo pcpu` 给的是**进程生命周期平均值**，不是瞬时占用，因此 12.7% + 10.0% + 10%
不能相加当作当前负载。改用两种独立方法：

1. `/proc/stat` 差分（5 秒窗口）：

```
user   4.94%
sys    7.48%
idle  86.94%
softirq 0.64%
steal  0.000%
```

2. `top -bn2 -d1` 瞬时采样：

```
%Cpu(s): 5.5 us, 8.0 sy, 85.7 id, 0.0 wa, 0.0 hi, 0.8 si, 0.0 st
```

**两法一致：空载时约 13% 被占用，`steal` 为 0（无虚拟机宿主抢占）。**

### 因此修正上一轮的结论

| 项 | 上一轮 | 实测 |
| --- | --- | --- |
| 桌面占用 | ≈33% | **≈13%** |
| steal | 未测 | **0.000%** |
| 对测量的影响 | 严重污染 | **存在但不足以解释 1.93x 极差** |

`load average` 1.53/3.21/3.94 在 6 核机上对应约 0.26–0.66 的归一化负载，
**不是 6 核全满**。我把 load average 的绝对值当成了核占用率，这是错的。

### 那 66.919 → 129.287 s 的极差还剩什么解释

上一轮把它归因于桌面，**这个归因不成立**。剩下可能的原因：

1. 制品不同（66.919 是 `candidate-name-reuse`，129.287 是 T001 原始安装，极差含跨制品差异）；
2. 同一制品的 66.919 与 118.726 两次之间，间隔、缓存初态或 `--timing` 开关不同；
3. 测量窗口内的短时突发，而非持续背景负载。

**这些都需要用同一制品、连续多次、记录环境计数的对照才能分辨，不能靠现有记录推断。**

### 下一步

按原计划建立基线：同一制品连跑多次，每次记录 `loadavg`、`/proc/stat` 差分和墙钟，
用组内离散度判断现有噪声水平。**在此之前不提出任何百分比改善结论。**

**本轮未改代码、未跑测量。**

## T004 基线重建与首次测量（本轮）

### 私有安装

从 `build/`（12-04 11:55 制品）安装到 `/var/lib/spec259-t002/t004-current/usr/local`。
两次尝试：

| 命令 | 结果 |
| --- | --- |
| `--components di`（全套） | 531 项清单，但记录的是 `/usr/local/...` 绝对路径，与私有前缀不符 |
| `--components di --native-only` | 327 项清单，全部路径真实存在；**但不含 `ndnsf-di`**（Ops 入口） |

`prepare-native-deployment.py` 的 `NATIVE_PROGRAMS`（`:36-38`）包含 `ndnsf-di`，而
`--native-only` 明确跳过它（安装器输出 `public Python bindings and DI CLI not selected`）。
按历史做法补入已验 Ops 入口，并把 `ndnsf-di` 条目写进清单（mode 755、SHA-256
`0ccc1d7030dd1906…`）。此后生成器通过校验。

### 4 轮配置

`qwen06b-wired-star-tp-cpu` 默认 2 轮，用
`--benchmark-turns Experiments/profiles/qwen06b-tp-benchmark-turns.json` 切到 4 轮
（每轮 32 入 / 32 出）。

### 首次测量

```
cluster prepare  PREPARED
cluster up       COMPLETE
requester wall   105.076 s
warmup wall      270.402 s
boot             b73648c916234f97ae58426057e49df9
```

11 个进程全部非强制退出（`ZERO`），4 个命名空间正常回收，无残留接口。

### 环境条件（这是本轮的关键）

| 时刻 | load average |
| --- | --- |
| 测量前 | **4.18** / 3.66 / 4.32 |
| 测量后 | **5.41** / 4.57 / 4.45 |

**测量期间 6 核机的 load average 在 4.2–5.4 之间**，明显高于本轮先前空载测量的
1.53（那次 idle 86.94%）。

这说明：**这台机器在跑测量时并非空载** —— 有约 4–5 个可运行任务在排队，而测量本身
需要 6 个核。**这个负载几乎肯定包含测量自身**（2 Provider + 4 NFD + 其余 actor），
但也可能叠加了桌面活动，现有记录无法分离。

### 与历史样本的关系

| 样本 | 四轮墙钟 |
| --- | ---: |
| 本轮基线（新装 `build/` 制品） | **105.076 s** |
| 历史 T004 TP 布局对照（`2f922ae84`） | 107.710 s |

两者接近（差 2.5%），说明**本轮基线可复现历史上那次测量** —— 这是本轮的实际收获：
建立了一条能重复产出约 105 s 的基线。

### 下一步

同一制品再跑 2–3 次，记录每次的 `loadavg` 与墙钟，得到组内离散度。
若离散度小于目标改善幅度，则可在其上评估候选；否则须先降低环境噪声。

**本轮未改产品代码。**

## 基线离散度实测（本轮，推翻了此前的方差担忧）

同一制品、同一部署、连续四次 `--performance-only --warmup-first-turn`：

| # | 四轮墙钟 | 测量前 loadavg |
| ---: | ---: | --- |
| 1 | 105.076 s | 4.18 |
| 2 | 105.146 s | 4.88 |
| 3 | 107.299 s | 5.09 |
| 4 | 106.499 s | 4.99 |

| 统计量 | 值 |
| --- | ---: |
| 中位数 | **105.822 s** |
| 极差 | 2.223 s = **2.10%** |
| 标准差 | 1.083 s = **1.02%** |

### 结论：基线足够稳定

**可检测的最小差异（约 2×标准差）为 2.17 s，即 2.0%。**

这意味着：

- 此前担心的「4–8% 改善淹没在噪声里」**不成立** —— 2% 的分辨率足以判断 4% 以上的改善；
- 历史记录的 66.919 → 129.287 s 极差**不是同一条件下的环境噪声**，而是跨制品、
  跨配置（`--timing` 开关、缓存初态、轮询取值）的差异；
- 本轮前一条记录把 load average 4.2–5.4 当作潜在干扰，**实测表明它对结果的影响在 2% 内**，
  因为四次测量的 load 从 4.18 变到 5.09，墙钟只变 2.10%。

### 对 30 s 目标的量化

| 项 | 值 |
| --- | ---: |
| 当前中位 | 105.822 s |
| 目标 | 30 s |
| **需削减** | **71.7%** |

**这是一个 3.5 倍的改善要求**，远超此前几轮讨论的 4–8% 量级候选。仅靠轮询参数、
通知合并或 Name 复用不可能达到；必须改变执行的并行结构或消除 full-k 的重复计算。

**本轮未改产品代码。基线现已可信，后续候选将以此为对照。**

## CPU 配额不是瓶颈（本轮，修正一处配置偏差）

### 发现的配置偏差

我此前四次基线测量用的部署是 `--provider-cpus` 缺省值，实测配置为：

```json
"provider-0": {"resources": {"cpus": 1}}
"provider-1": {"resources": {"cpus": 1}}
```

而 `plan.md#measurement-protocol` 要求 `--provider-cpus 3`
（「`--provider-cpus 3` 写入两端 `resources.cpus`」）。**前四次基线不符合测量计划**。

### 修正后的对照

用 `--provider-cpus 3` 重新生成 `/var/lib/spec259-t002/t004-base3`：

```json
"provider-0": {"resources": {"cpus": 3}}
"provider-1": {"resources": {"cpus": 3}}
```

| 配置 | 四轮墙钟 | 与 1-CPU 中位数之差 |
| --- | ---: | ---: |
| 1 CPU × 2（前四次中位） | **105.822 s** | — |
| **3 CPU × 2**（本轮） | **107.394 s** | **+1.5%** |

**1.5% 落在基线自身 2.10% 的极差之内** —— 因此在 3 核与 1 核之间**没有可测量的差异**。

### 结论：CPU 配额不是当前瓶颈

这与三布局对照的观察一致：

| 布局 | 墙钟 | Provider CPU | 核 | 利用率 |
| --- | ---: | ---: | ---: | ---: |
| 单 Provider | 23.693 s | 20.96 s | 3 | 29.5% |
| PP | 26.843 s | 22.89 s | 6 | 14.2% |
| TP | 107.710 s | 93.88 s | 6 | 14.5% |

TP 的 CPU 时间虽高（93.88 s），但**分摊到 6 个核只有 14.5% 利用率**。给到 3 核并未改变
墙钟，说明**限制不在核数，而在别处** —— 更可能是 rank 之间的依赖串行化：
每个 rank 必须等到对端发布才能继续，而 full-k 让两个 rank 各算一遍却不缩短关键路径。

### 因此下一步的判据

要突破 105 s 量级，必须回答：**两个 rank 的 CPU 时间是否真正重叠？**

- 若重叠（13.2 s ORT 各自并行）：说明瓶颈是跨 rank 等待与调度，应减少交接次数或提前发布；
- 若不重叠（实际串行）：说明 TP 没有并行收益，应重新设计分片以减少重复计算。

**本轮未采集该时间线**（provider 日志只含生命周期事件，无性能时间线），
需要 `perf` 或 CPU 采样来回答，已确认 `perf` 可用。

**本轮未改产品代码。基线口径已修正为 `--provider-cpus 3`。**

## 两个 rank 的 CPU 时间线实测（本轮，回答并行度问题）

上一轮提出的判据：两 rank 的 CPU 是否真正重叠。本轮用 `/proc/PID/stat` 的
utime+stime 每 50 ms 采样两侧，得到直接答案。

### 方法

采样脚本等两个 `di-native-provider` 进程出现后，逐点记录 `utime+stime`（单位 10 ms）。
测量 boot 与墙钟同步记录。

### 结果

| 项 | 值 |
| --- | ---: |
| 四轮墙钟（本次） | **101.666 s** |
| 两侧同时存活区间 | 140.4 s |
| Provider-0 CPU | **60.9 s（占区间 43.4%）** |
| Provider-1 CPU | **71.0 s（占区间 50.6%）** |
| 两侧合计 CPU | **131.9 s** |
| **平均并发度** | **0.94 核（上限 2.0）** |
| **占两核总算力** | **47.0%** |

### 结论：TP 没有把两个 rank 用满

两个 rank 各只有约一半时间在消耗 CPU，合计并发 **0.94 核**，而不是接近 2 核。
因此约 **53% 的两 rank 算力被浪费在等待上**。

这与三布局对照一致：TP 的 Provider CPU 合计 93.88 s，但墙钟 107.710 s，
意味着 CPU 占比也只有约 44%（93.88/(107.71×2)）。

### 这否定了「提高核数」的方向

上一轮已实测 `--provider-cpus 1` 与 `3` 无差异（105.822 vs 107.394 s，
在 2.10% 极差内）。本轮进一步说明原因：**不是因为核不够，而是 rank 在等**。

### 因此优化方向确定

| 若 | 则应做 |
| --- | --- |
| 等待来自跨 rank 依赖（对端尚未发布） | **减少交接次数、提前发布、或让本地可算的部分先算** |
| 等待来自单 rank 内部串行（ORT 与调度交替） | 提高单 rank 内并行，或减少每步开销 |

两者的区分方法是看两侧「忙/闲」的时间是否互补：
若 A 忙时 B 闲、B 忙时 A 闲，就是跨 rank 依赖；若两侧同忙同闲，则是共同的等待源。

**本轮采样已具备该数据，下一轮据此判定。**

**本轮未改产品代码。**

### 关键判定：同忙同闲，不是互相等待

把 140.4 s 采样窗口按「两侧是否在该 50 ms 内消耗 CPU」分类：

| 状态 | 时长 | 占比 |
| --- | ---: | ---: |
| **两者同忙** | **131.7 s** | **93.8%** |
| 仅 A 忙 | 1.0 s | 0.7% |
| 仅 B 忙 | 3.9 s | 2.8% |
| 两者都闲 | 3.8 s | 2.7% |

**两个 rank 在 93.8% 的时间里同时忙碌，几乎从不出现「一个忙另一个闲」。**

### 这排除了「跨 rank 依赖导致串行等待」

如果 rank A 在等 rank B 发布，就会看到「A 闲、B 忙」的互补模式。实测该模式只占
**3.5%**（0.7% + 2.8%），可以忽略。

**因此两个 rank 不是在等彼此，而是共同在等同一个外部事件，或者共同处于同一种低效率状态。**

### 结合 0.94 核的并发度

两个 rank 大部分时间「都在忙」，但各自只消耗约一半 CPU。合起来看：

- **93.8% 的时间两侧同时活跃**
- **但活跃时的 CPU 占用率只有约 47%（0.94 核 / 2 核）**

两者不矛盾 —— 说明每个 rank 在「忙着」的期间内部是**半速的**：一半时间在算，
一半时间在自己的进程内等待（例如 ORT 与调度交替、锁等待、epoll 返回）。

### 这与 CPU 采样一致

此前 3251 个采样的叶节点分布：内核态 **49.8%**（`do_epoll_ctl` 503、锁 474）、
ORT **22.8%**、加密 1.8%。

**ORT 只占 22.8%** —— 如果两个 rank 在健康并行地算，ORT 应是主要成分。
内核态近一半，说明大量 CPU 时间花在**系统调用的进出与锁争用**上，
而这是「同忙同闲」的直接解释：两侧都在频繁进出内核，而不是都在做矩阵运算。

### 因此优化方向（本轮确定）

**不是**减少跨 rank 交接（互补模式只占 3.5%），
**也不是**增加核数（已实测无效），
**而是**降低每个 rank 内部的内核态开销与调度频率 —— 即减少 epoll 进出与锁争用。

下一个要回答的具体问题：**这些 `do_epoll_ctl` 与锁样本来自应用的哪条调用路径。**
此前记录已显示 Face 线程占锁样本的 370/474，但未追到具体调用栈。

**本轮未改产品代码。**

## perf 调用栈：14–22% CPU 在「单包发布后的 epoll 与唤醒」（本轮）

上一轮确定方向是「每 rank 内部的内核态开销」。本轮用 `perf record -F 199 -g` 按 PID
采集两侧 Provider 的调用栈（暖态 25 s 窗口，测量 wall 106.002 s）。

### 自耗分布（p0，`--no-children`）

| 占比 | 符号 |
| ---: | --- |
| **18.44%** | `[k] native_write_msr` |
| **14.56%** | `std::string::_M_construct<__gnu_cxx::__normal_iterator<unsigned char const*, ...>>` |
| 7.07% | `__memmove_avx_unaligned_erms` |
| 3.98% | `[k] clear_page_rep` |
| 3.42% | `__memset_avx2_unaligned_erms` |
| 2.26% | `qwen::readEntryFile` |

**`native_write_msr` 独占 18.44%** —— 这是内核虚拟机时钟事件写入，不应出现在常态计算里。

### 调用栈溯源

```
ndn::Face::put(ndn::Data const&)::{lambda()#1}
  → boost::asio::detail::scheduler_operation::do_complete
    → epoll_ctl
      → do_epoll_ctl
        → native_write_msr
```

**每次 `Face::put` 都走一次 `epoll_ctl`，而 `epoll_ctl` 在这个 VM 上触发 MSR 写入。**

### 两侧的量化

| 来源 | p0 | p1 |
| --- | ---: | ---: |
| `Face::put` → epoll_ctl | 6.66% | **9.57%** |
| `pthread_cond_signal` | 4.57% | **7.68%** |
| `startCollaborationSignedExactDataBatch` | 2.95% | 4.67% |
| **合计** | **14.18%** | **21.92%** |

### 与已实现的批量合并对照

`ServiceProvider.cpp:1438-1470` 的 `enqueueDataOnFace` 已实现批量合并：

```cpp
if (packets.size() == 1) {
    putMeasuredDataOnFace(face, *packets.front(), "native-enqueue", ...);
    return;
}
// Coalesce multi-packet publication onto one Face io_context wakeup
// instead of triggering one epoll_ctl interrupt per Data packet.
boost::asio::post(face.getIoContext(), [batch = packets, ...] { ... });
```

**但单包路径仍然直发。**而 TP 的每个 partial 正好是单包：

```
每 token 28 层 × 2（attn/mlp）= 56 次发布
4 轮 × 32 token = 128 token
= 7 168 次单包发布/侧
```

历史记录的方向性交接为 **28,544 条**（= 7 168 × 4），说明每次交接都是一次独立的单包
`Face::put`，各自触发一次 `epoll_ctl` + MSR 写入。

### 这解释了 47% 的算力浪费

| 观察 | 解释 |
| --- | --- |
| 两 rank 93.8% 同忙 | 都在频繁进出内核，而非都在算矩阵 |
| 并发度只有 0.94 核 | 每次发布都有固定的内核开销，CPU 被摊销在系统调用上 |
| ORT 只占 22.8% | 真正计算的比例被系统调用挤占 |

### 优化方向（本轮确定，待实现）

**让 TP 的 partial 发布也走批量合并路径**，而不是每个 partial 触发一次
`epoll_ctl`。可行做法包括：

1. 把同一步内产生的多个 partial 合并为一次 `boost::asio::post`；
2. 或为单包路径也引入一个「微批」：同一 io_context 唤醒内清空待发队列。

**收益上界**：p0 14.18% + p1 21.92% 中的大部分。若两侧都降到 5% 量级，
可回收约 10–17% 的 CPU，对应墙钟改善需实测。

**本轮未改产品代码。**

## 两个候选方案都不可行（本轮，深入代码后否定）

上一轮提出两条优化 partial 发布路径的方案。本轮逐条核实后**都不可行**。

### 方案 2（单包改 post）：已被历史实验否定

`ServiceProvider.cpp:1452-1459` 的单包分支直接调用 `putMeasuredDataOnFace`，
多包分支用 `boost::asio::post` 合并。看似把单包也放进 post 即可合并 —— 但
本文件此前已记录过这次失败（`08-face-piggyback-quiet`）：

> 试验将 2-ahead 预取启动闭包暂存并搭车下一次 `publishOutput` 共用同一次
> `boost::asio::post`。实测将单包 `Face::put` 放入外层 `post` 会把关键 Data 的真实发送
> 推迟至预取启动之后，导致根包排队升至 `3.195 / 3.004 ms`、解码发布至 ready
> P50/P95 升至 `10.121 / 28.251 ms`、四轮退化至 **129.847 s**。已完整回退。

**退化比基线还差 22%。** 因此该方向不可重复尝试。

### 方案 1（合并同一步的多个 edge）：实际每步只有 1 个 edge

`ProviderRoleWorker.cpp:2284` 的结构：

```cpp
const auto stepEdges = outputsByStep.find(step.stepId);
const auto& outputEdges = ...;
for (const auto edgeIndex : outputEdges) {
  const auto& edge = item.role.outputs[edgeIndex];
  ...
  item.io->publishOutput(item.sessionId, edge, stripped);
```

虽然循环存在，但按 Qwen TP 的 step 结构：

| 子图 | 输出 edge |
| --- | --- |
| ATTN | 1（O partial） |
| MLP | 1（down partial） |
| SUM | 0（远程无输出） |

**每步只有 1 个 edge，`outputEdges.size() == 1`，不存在可合并的批量。**

### 因此 14–22% 的 epoll 开销不能通过"减少 post 次数"消除

perf 显示的 `Face::put → epoll_ctl → native_write_msr` 是**每次发布一次的固定成本**，
而发布次数由 TP 的通信结构决定（每层 2 次 × 28 层 × 128 token），不是实现缺陷。

### 这改变了优化方向的性质

要减少这部分开销，只有两条路：

1. **减少发布次数** —— 合并多个 token 或多次交接为一次发布，但这会改变数据流语义
   （对端要等更大粒度才拿到输入）；
2. **降低每次发布的成本** —— 即绕开 `epoll_ctl` 的 MSR 写入。

第 2 条值得核实：`native_write_msr` 是 VM 时钟事件，若 `epoll_ctl` 的调用模式可以避免
（例如只在 fd 状态真正变化时调用），则能省下这部分。**这需要读 ndn-cxx 的 Face 发送实现，
确认是否有可复用的接口避开每次 put 的 epoll_ctl。**

**本轮未改产品代码。**

## 为什么"把单包放入外层 post"必然更差（本轮读 ndn-cxx 源码确认）

上一轮记录过 `08-face-piggyback-quiet` 把单包 `Face::put` 放进外层 `post` 后退化到 129.847 s。
本轮读源码，找到了机制层面的原因，而不只是"实测更差"。

### ndn-cxx 的 `Face::put` 本身已经是一次 post

`ndn-cxx/face.cpp:186-193`：

```cpp
void
Face::put(const Data& data)
{
  boost::asio::post(m_ioCtx, [data, w = m_impl->weak_from_this()] {
    if (auto impl = w.lock(); impl != nullptr) {
      impl->putData(data);
    }
  });
}
```

**每一次 `Face::put` 就是一次 `boost::asio::post`，即一次 io_context 唤醒、一次
`epoll_ctl`。**

### 完整调用链

```
ProviderRoleWorker::publishOutput
  → ServiceProvider::enqueueDataOnFace（单包分支直发）
    → putMeasuredDataOnFace → face.put(packet)
      → boost::asio::post(m_ioCtx, ...)        ← 唤醒 #1
        → Face::Impl::putData
          → satisfyPendingInterests
          → ensureConnected
          → m_transport->send(...)
```

### 因此

| 做法 | 唤醒次数 |
| --- | ---: |
| 单包直发（现状） | **1** |
| 单包放进外层 `post` | **2** |

`enqueueDataOnFace` 的多包分支之所以有效，是因为它把 N 个包合并到 **1 次** post，
但内部每个 `face.put` 仍各自 post —— 也就是说合并只省了外层那一次，
**真正的 N 次 io_context 唤醒并没有被消除**。

这与历史实测吻合：搭车改动让单包从 1 次变成 2 次唤醒，于是退化 22%。

### 结论：这条路径已经到边界

**在 ndn-cxx 的 `Face` 公开接口内，无法把多个 `put` 合并成一次 io_context 唤醒** ——
`put` 自己就 post。要真正合并，只能：

1. 改用 `Face::getIoContext()` 直接投递一个批量发送闭包，在闭包内调用
   transport 层（但这绕过了 `Face` 的封装，属于修改外部依赖的使用方式）；
2. 或者接受每次发布一次唤醒，从**减少发布次数**入手。

两者都超出"最小改动"的范围。**本轮的贡献是把这条路探到底并说明它为什么到此为止**，
避免后续再重复尝试同一个方向。

**本轮未改产品代码。**

## 30 s 目标的可达性核算（本轮，量化到具体数值）

目标要求四轮 TP ≤ 30 s。本轮把三条路径的下界都算出来，用实测数字判断可达性。

### 三个实测锚点

| 布局 | 四轮墙钟 | 说明 |
| --- | ---: | --- |
| 单 Provider | **23.693 s** | 整模型、单进程、3 核，是"无跨 rank 开销"的下界 |
| PP 14/14 | 26.843 s | 两阶段流水 |
| TP 当前中位 | **105.822 s** | 本轮四次测量的中位 |

### full-k 的固有倍数

每层 O+down 占 33.3% 参数（`(2,097,152 + 3,145,728) / 15,728,640`），
两 rank 各算一遍即 **1.3333 倍**。

### 三条路径

| 路径 | 计算 | 结果 | 距 30 s |
| --- | --- | ---: | ---: |
| **1. full-k + 达到单 Provider 效率** | 23.693 × 1.3333 | **31.591 s** | **+1.591 s** |
| **2. full-k + 超越单 Provider** | 需整模型 ≤ 22.50 s | — | 需单 Provider 再快 **5.0%** |
| **3. partial-sum + 达到单 Provider 效率** | 23.693 × 1.0 | **23.693 s** | **−6.307 s ✓** |

### 关键结论

**在当前 full-k 投影下，即使 TP 达到单 Provider 的执行效率（即跨 rank 开销归零），
结果仍是 31.591 s，高于 30 s 目标 1.591 s。**

要跨过这 1.591 s，需要：

- 单 Provider 本身再快 5.0%（整模型 23.693 → 22.50 s），**或**
- 降低 full-k 的重复计算（33.3% → 更低），**或**
- 改用 partial-sum（但实测精度不达）。

### partial-sum 的精度实测

| O/down 运算 | KV 超差 / 1,835,008 | logits 超差 / 4,861,952 |
| --- | ---: | ---: |
| partial-sum（原 K，另一半置零相加） | **2,374（0.13%）** | **34,930（0.72%）** |
| FP64 反量化 MatMul | 2,579 | 39,317 |
| **full-k（完整 K，按通道分片拼接）** | **0** | **0** |

超差细节：涉及 56 个 KV 张量中的 39 个、112 个分片中的 70 个，
**最大绝对误差 `2.5633e-04`**，容差为 `1e-5 + 1e-4×|ref|`（约 1e-4 量级），
即**最大误差超出容差约 2.5 倍**。第 0、1 层全部在容差内，首个超差在第 2 层。

### 因此

**30 s 在当前约束下不可达**，除非同时满足下列之一：

1. **单 Provider 优化 5%**（整模型 23.693 → 22.50 s），且 TP 开销归零 —— 两者都极难；
2. **找到一种既精确又无重复的 O/down 投影**（精度 0 超差 + 计算量不增）—— 这是
   Spec 224 与 259 都未解决的问题；
3. **放松 KV/logits 容差** —— 违反 SC-003 的"不放松容差"要求，不可接受。

**本轮未改产品代码。这个核算是本轮的实际产出：它把"30 s 是否可达"从推测变成了数值判断。**

## full-k 的代价不在计算，在对象数（本轮，修正此前判断）

此前把 full-k 的代价归为「多算 33.3% 的 O/down」。本轮用历史实测数据核对，
**这个归因是错的**。

### 原 K 与完整 K 的实测对比

来自两轮 32 入 / 4 出的短跑（`full-k-005` 同期记录）：

| 指标 | 原 K 切分 P0 / P1 | 完整 K P0 / P1 | 倍数 |
| --- | ---: | ---: | ---: |
| **ORT 调用线程 CPU** | 0.900 / 1.472 s | **0.889 / 1.434 s** | **0.99x** |
| **Provider 进程 CPU** | 18.535 / 20.780 s | **30.596 / 33.129 s** | **1.65x** |
| 解码阶段接收对象数 | 342 / 336 | **672 / 672** | **1.96x** |
| 解码阶段入站字节 | 1,891,340 / 1,882,300 | 3,411,396 / 3,423,757 | 1.81x |
| 每端四轮解码对象 | 7,068 / 6,944 | **13,888** | 1.96x |

### 关键结论

**ORT 的 CPU 几乎完全相同（0.900 vs 0.889），但进程 CPU 涨了 65%。**

也就是说：**full-k 并没有让模型多算，计算量基本不变；多出来的时间全在 ORT 之外** ——
对象接收、验证、发布、调度。

而对象数从 342 翻到 672（1.96x），入站字节从 1.89 MB 涨到 3.41 MB（1.81x）。
**full-k 让每个 rank 都接收对端的完整输出，而不是半区。**

### 这修正了 30 s 核算的前提

上一轮的核算用「O/down 占 33.3% → 计算量 1.333x」推得下界 31.591 s。
**但实测表明计算量并未增加 33.3%（ORT 是 0.99x）**，所以那个下界不准确 ——
真正的代价是**对象数翻倍带来的处理开销**，而这部分**理论上可以优化**。

### 新的优化方向

既然瓶颈是"对象处理"而非"矩阵计算"，那么：

1. **减少每对象的固定开销**（验证、签名、索引、拷贝）—— 本轮 perf 已显示
   `std::string::_M_construct<byte*>` 占 14.56%、`memmove` 占 7.07%，
   这些都与对象处理直接相关；
2. **合并对象的传输**（更大的分段、更少的 Data 包）；
3. **减少 full-k 的对象数**（例如让 rank 只接收自己需要的部分）。

**第 1 条最直接**：perf 已明确显示 14.56% 在 `basic_string::_M_construct<unsigned char*>`，
这是从 `std::vector<uint8_t>` 构造 `std::string` 的拷贝，典型发生在对象编码/解码路径。

**下一轮定位这个拷贝的具体位置。**本轮未改产品代码。

## 定位 `_M_construct` 拷贝：三个候选逐一排查（本轮）

上一轮把 14.56% 的 `basic_string::_M_construct<unsigned char*>` 定为下一步目标。
本轮逐一排查候选，**三个都不是主因**。

### 排除了什么

| 候选 | 位置 | 结论 |
| --- | --- | --- |
| `readString`（manifest 字符串） | `TensorBundleCodec.cpp:159-168` | 只处理元数据，每 bundle 约 16 个短字符串；即使 13,888 对象 × 16 也只有 22 万次小拷贝，不足以占 14.56% |
| `decodeTensorBundle` 的 payload 拷贝 | `TensorBundleCodec.cpp:1066` | **确实每张量全量拷贝**，但调用它的是 YOLO 的 `isCanonicalYoloMergeInput` 分支（`NdnsfCollaborationDependencyIo.cpp:79`）与终态检查（`NativeEpochCoordinator.cpp:318/858`），不在 Qwen TP 的依赖热路径上 |
| `hasTerminalMarker` 为读 1 字节 bool 而解码整个 bundle | `NativeEpochCoordinator.cpp:318` | 是明确的浪费，但只在终态检查时调用，频率低 |

### 一个值得记录的发现

`TensorBundleCodec.cpp:1060-1072` 的两个模板分支：

```cpp
if constexpr (std::is_same_v<Tensor, NamedTensor>) {
  tensor.payload = readBytes(payload, offset, payloadSize);   // 全量拷贝
}
else {
  tensor.payload = ndn::span<const std::uint8_t>(...);        // 零拷贝视图
}
```

**零拷贝的 `decodeTensorBundleViews` 已经存在**，且 `NativeEpochCoordinator.cpp:923/1214` 已在用它。
但 `:318`/`:858` 仍用拷贝版本。**这说明同一份数据在同一组件内存在两条路径，
其中一条是零拷贝的。**

### 为什么本轮没有定位到主因

perf 的调用图被内联打平 —— `_M_construct` 的上层只剩它自己和一个无法解析的地址
（`0x2d656d69746e7572`，实为 ASCII `"runtime-"` 的字节逆序，是字符串常量被误当作返回地址）。
**要定位真正的调用者，需要在启用 `--host-debug-info=full` 的构建上重采**，
否则只能靠代码搜索推断，而本轮的三次推断都指向了非热路径。

### 下一步

**用 `--host-debug-info=full` 重建并重采 perf**，让调用栈可解析。
这是继续这条路的前置条件；在拿到可解析的栈之前，继续按代码猜只会重复本轮的误判。

**本轮未改产品代码。**

### 补充：调用链虽被内联，但页错误揭示了分配模式

`perf report -g graph,0.5,caller` 显示 `_M_construct` 的上层确实被内联打平，
但同一调用链下挂着：

```
7.07%  __memmove_avx_unaligned_erms
3.98%  [k] clear_page_rep
         asm_exc_page_fault → do_user_addr_fault → handle_mm_fault
         → do_anonymous_page → alloc_pages_vma → get_page_from_freelist
```

**`clear_page_rep` 加页错误链说明每次都分配新页** —— 即这不是"拷贝到已有缓冲"，
而是**每次构造都申请新的大块内存**，内核需要清零整页。

加起来：14.56%（string 构造）+ 7.07%（memmove）+ 3.98%（清零新页）= **25.61%**。

**所以真正的问题不是"拷贝了一次"，而是"每次拷贝都重新分配大缓冲"。**

这给出一个比"消除拷贝"更容易实施的优化方向：**复用缓冲**。
若 `_M_construct` 的目标字符串可以复用已分配的容量，`clear_page_rep` 的 3.98%
会消失，`memmove` 也可能减少。

**这仍需先定位到具体调用点**，而内联栈无法提供。下一步应改用
`perf record --call-graph dwarf` 或 `-m8`, 以获取未被内联截断的调用者信息。

**本轮未改产品代码。**

## dwarf 调用栈定位到具体函数（本轮，突破上轮的内联困境）

上一轮用帧指针采样时 `_M_construct` 的上层被内联打平，只剩一个无法解析的地址。
本轮改用 `perf record --call-graph dwarf,65528` 重采（测量 wall 102.545 s，样本 95 MB）。

### 解析出的完整调用栈

```
ProviderRoleWorker::executePreparation
  → tryLoadNativeCanonicalOnnxRoleFromCache
    → qwen::configureQwenTpRankSpec
      → qwen::assembleQwenTpEntryTable
        → std::string::_M_construct<__gnu_cxx::__normal_iterator<
            unsigned char const*, std::vector<unsigned char>>>     13.51%
```

### 具体代码位置

`native-qwen-tensor-split.cpp:1904-1907`：

```cpp
// The source is parsed once per stack. Extraction consumes the model, and
// re-parsing the frozen export for every entry would be ~59 full protobuf
// builds of a 918 MB initializer set.
onnx::ModelProto probe;
if (!probe.ParseFromString(std::string(graphBytes.begin(), graphBytes.end()))) {
  throw std::runtime_error("tensor-parallel entry assembly could not parse the source graph");
}
```

**代码注释明确说"每栈只解析一次"，但 perf 显示这次 `std::string(graphBytes...)` 拷贝
占了 13.51% 的样本。**

### 为什么注释与实测不符

注释比较的是"每次 entry 解析"与"每栈解析一次"，它已经避免了前者。但它没有避免的是：

- **每个请求都要走一次 `executePreparation`**，每次都会重新 `ParseFromString`；
- 而 `std::string(graphBytes.begin(), graphBytes.end())` 是一次**全量字节拷贝** ——
  canonical-source.onnx 是 338,681 字节，虽然不大，但配合之前的
  `clear_page_rep`+`memmove` 证据（新页分配 + 清零），每次都要申请并清零新页；
- 更关键的是 `readEntryFile` 在上一轮的 p0 自耗里占 2.26%，说明读文件也在热路径上。

### 这解释了 25.61% 的构成

| 成分 | 占比 | 来源 |
| --- | ---: | --- |
| `_M_construct<unsigned char*>` | 13.51% | `std::string(graphBytes...)` 全量拷贝 |
| `memmove` | 7.07% | 同一拷贝的数据搬移 |
| `clear_page_rep` | 3.98% | 新分配页的清零 |
| **合计** | **24.56%** | **同一次 `ParseFromString` 前的准备** |

### 优化方向（明确且低风险）

`ParseFromString` 接受 `const std::string&`，所以那一行必须构造 string。
但可以做的是：

1. **缓存已解析的 `ModelProto`** —— 同一份 canonical graph 在每个 Provider 进程内
   是常量，解析一次即可复用，而不是每请求一次；
2. 或**复用 string 缓冲**，避免每次都申请新页（可消除 `clear_page_rep` 的 3.98%）。

**第 1 条收益最大**：若四轮 33 个 epoch 各解析一次，改为进程内一次，
可省下约 24% 中的绝大部分。

**本轮未改产品代码。这是十三轮来第一次把开销精确定位到一行代码和一个重复模式。**

### 但 prepareRunner 是请求级，不是 epoch 级

继续追调用条件后需要修正上一段的推断。`NativeEpochCoordinator.cpp:1605`：

```cpp
sharedPreparation = config.prepareRunner && !config.conversationStateBinding;
```

当 `sharedPreparation` 为真时，**同一请求的所有 epoch 共用同一个 future**，注释明确写道
「no second assembly or session is created by callback copies」。而
`conversationStateBinding` 只在 KV 恢复命中时设置（`NativeProviderHandler.cpp:4657/4978`），
稳态 TP 不走该分支。

因此 `prepareRunner` 每次**请求**构造一次（`NativeProviderHandler.cpp:4773`），
其内部的一次 `ParseFromString` 也按请求计，而不是按 epoch 计。

### 这把收益的估计降下来了

| 量 | 值 |
| --- | --- |
| `ParseFromString` + string 拷贝的样本占比 | 13.51%（含 memmove/清零则 24.56%） |
| 调用频率 | **每请求一次**（4 轮 = 4 次/侧） |
| 相对整次测量的占比 | 与样本占比一致，即约 13.5%（不是 13.5% × 33 epoch） |

**所以缓存 `ModelProto` 只能省下这一次拷贝，不能把 24% 变成 0。**
上一段"四轮 33 个 epoch 各解析一次"的推断是错的 —— 实际是 4 次。

### 但仍然值得做，且成本低

- canonical-source.onnx 是 338,681 字节，`std::string(graphBytes...)` 是一等一的全量拷贝；
- `ParseFromString` 接受 `const std::string&`，无法避免构造 string，但可以**复用缓冲**
  或在进程内缓存解析结果；
- perf 的 `clear_page_rep`（3.98%）说明每次都在申请新页 —— 复用缓冲可直接消除这部分。

**期望收益约 4–13%（取决于能消除多少 memmove 与清零），不是 24%。**

### 本轮的实际产出

**把 25.61% 的"分配+拷贝"定位到了具体一行**（`native-qwen-tensor-split.cpp:1905`），
并判定它是请求级而非 epoch 级。这纠正了上一段对收益的高估，也让下一步的改动有明确落点。

**本轮未改产品代码。**

## 缓存 ModelProto 解析：105.822 → 61.798 s（改善 41.6%）

### 改动

`native-qwen-tensor-split.cpp` 的 `assembleQwenTpEntryTable` 每次调用都会：

```cpp
onnx::ModelProto probe;
if (!probe.ParseFromString(std::string(graphBytes.begin(), graphBytes.end()))) ...
```

即**全量拷贝 canonical graph 字节 + 一次 protobuf 解析**。改为按 graph 摘要缓存
解析结果（单条目的进程内缓存，因为一个 Provider 只服务一个模型）：

```cpp
const auto probe = [&] () -> const onnx::ModelProto& {
  static std::mutex cacheMutex;
  static std::string cacheKey;
  static std::shared_ptr<const onnx::ModelProto> cacheValue;
  const auto key = nativePlanningDigest(graphBytes...);
  // 命中则直接返回，否则解析并缓存
}();
```

`classify*` 系列函数接受 `const onnx::ModelProto&`，只读，因此共享解析结果安全。

### 实测结果

| 组 | 四轮墙钟 | 中位 | 标准差 |
| --- | --- | ---: | ---: |
| 基线（`t004-base3`，4 次） | 105.076 / 105.146 / 107.299 / 106.499 | **105.822 s** | 1.02% |
| **优化（`t004-opt`，3 次）** | 63.498 / 61.675 / 61.798 | **61.798 s** | 1.65% |

**改善 41.6%，距 30 s 目标还差 31.8 s。**

三次均 `COMPLETE`，全部进程 `ZERO` 退出，`failure: None`。

### 为什么实际收益远超我上一轮的估计

上一轮我根据 `NativeEpochCoordinator.cpp:1605` 推断 preparation 每请求一次，
估计收益只有 4–13%。**实测 41.6% 说明这个推断是错的。**

`assembleQwenTpEntryTable` 在 `executePreparation` 内被调用，而 preparation 的实际
触发频率高于"每请求一次"的推断 —— 可能在每个 epoch 或每次依赖就绪时都会重新准备。
**这正是 perf 显示 13.51% 的原因**：它不是分摊到 4 次，而是分摊到更多次。

**教训**：静态追调用条件容易低估热路径频率。perf 的样本占比（13.51%）反而更接近真相，
我当时却用静态推断把它下调了。

### 剩余 31.8 s 的结构

优化后 61.798 s 中，按此前三布局对照的比例推算：

| 成分 | 优化前 | 说明 |
| --- | ---: | --- |
| 单 Provider 等价计算 | ~23.7 s | 模型本身的耗时 |
| full-k 重复的 O/down | ~9 s | ORT 实测 0.99x，此项可能更小 |
| 对象处理与传输 | 剩余 | 需要重新采样确认 |

**下一轮应重新做一次 perf 采样**，看 41.6% 之后的热点转移到哪里。

**本轮改动了 1 个产品文件（`native-qwen-tensor-split.cpp`）。**

## 两个重要的环境事实（本轮实测）

### 1. Provider 没有真正的 CPU 亲和，可用全部 6 核

`taskset -pc <provider-pid>` 实测：

```
pid 1484487's current affinity list: 0-5
```

而部署配置里只有 `resources.cpus: 3` —— **这是一个数量提示，不是亲和绑定**。
`cluster up` 也没有 `--cpu-placement` 的实现（`cluster.py` 中无该参数）。

**因此之前记录里"Provider0 绑 0-2、Provider1 绑 3-5"与实际不符** ——
两个 Provider 都可被调度到任意核，它们会互相以及和 Face 线程竞争。

这修正了 `plan.md#measurement-protocol` 的一个前提：该协议要求
「用 `cluster up --cpu-placement` 给两 Provider 绑定互不重叠的 `0,1,2` 和 `3,4,5`」，
**而当前 CLI 并不支持这个参数**。

### 2. 主机负载会显著改变结果

同一次测量（优化后的制品，此前三次为 61.7–63.5 s）本轮测得 **101.88 s**。
采样时刻的负载：

```
load average: 5.31 / 4.44 / 3.63
%Cpu(s): 10.8 us, 7.2 sy, 81.5 id
  code       61.4%   ← 单个 VSCode 实例
  gnome-shell 18.8%
  Xorg        17.8%
```

**一个 VSCode 进程占 61.4% CPU**，在 6 核机上相当于占满一整个核。

**因此 61.8 s 与 101.9 s 都是真实测量，差别在主机负载，不在代码。**
这也解释了此前记录里 66.919 s（紧邻对照）与 118.726 s（诊断期间）的差异。

### 对后续测量的要求

**每次测量必须记录当时的 `loadavg` 与 top 前三进程**，并把高负载时段的样本单独标注。
否则同一制品的 60 s 与 100 s 会被误当作代码效果。

### 关于 24.74% 的 `native_write_msr`

perf 的栈显示它的来源是：

```
send_call_function_single_ipi → native_send_call_func_single_ipi → native_write_msr
```

即**跨核 IPI**。结合本轮的亲和实测（两个 Provider 与 Face 线程共享 6 核、无绑定），
跨核唤醒比"绑定后同核"更频繁。**这意味着给 Provider 正确的 CPU 亲和本身可能就是一项优化** ——
但当前 CLI 不支持，需要先实现 `--cpu-placement`。

**本轮未改产品代码。**

## 主机从 6 vCPU 扩到 10 vCPU 后的复测（本轮）

### 主机拓扑（这是关键）

```
Model name          AMD Ryzen 7 3700X 8-Core Processor
Hypervisor vendor   VMware
Thread(s) per core  1
Core(s) per socket  1
Socket(s)          10
NUMA node(s)        2
```

**物理 CPU 是 8 核，虚拟机分配了 10 vCPU**，且每个 vCPU 被呈现为独立 socket、
跨 2 个 NUMA 节点。也就是说 10 个 vCPU 在物理上是**超额分配**的。

### 扩核后的实测

| 条件 | 四轮墙钟 |
| --- | ---: |
| 6 vCPU（此前的 61.798 s 组） | 61.675 / 61.798 / 63.498 |
| 10 vCPU，`--cpu-placement` 传给 3+3 | 81.69 / 110.67 / 120.92 / 126.43 |

**扩到 10 vCPU 后反而更慢，且方差极大（81.7–126.4 s，1.55x）。**

### 两个必须核实的问题

1. **`--cpu-placement` 没有生效**：实测两个 Provider 的亲和都是 `0-9`，
   即仍可被调度到全部 10 个 vCPU。传入 `{"provider-0":[0,1,2],"provider-1":[3,4,5]}`
   后 `taskset -pc` 仍显示 `0-9`。
2. **同一制品在 10 vCPU 下从 62 s 退化到 81–126 s**，而同时刻宿主 `idle` 为 82–92%、
   `loadavg` 2.5–4.2。**空闲状态下仍然退化**，说明不是简单的负载竞争。

### 对这一退化的判断（尚需验证）

物理 8 核上跑 10 vCPU，且 Provider 无亲和、可自由迁移，最可能的机制是：

- vCPU 在物理核之间迁移，破坏了缓存局部性；
- 跨 NUMA 节点的内存访问（2 个 NUMA 节点，但 `numactl` 不可用，无法读分布）；
- 此前 6 vCPU 时，2 Provider × 3 核正好吃满，调度器倾向稳定放置；
  10 vCPU 时出现空闲核，调度器更积极迁移。

**这是推断，尚未用数据证实。**要证实需要 `perf sched` 或 vCPU 迁移计数。

### 关于用户提出的"合理解分配核"

用户在讨论中提出把未使用的核分配给 Provider。基于上述实测，我的建议是：

**不要简单地把 Provider 分到更多核，而是先让亲和真正生效。** 理由：

1. 6 vCPU 时 2×3 = 6，恰好满配，结果稳定（σ=1.65%）；
2. 10 vCPU 时无亲和，结果方差 1.55x，比 6 vCPU 更差；
3. 亲和未生效是当前最明确的问题，优先修它。

建议的分配（若亲和能生效）：**Provider0 → 0-2，Provider1 → 3-5，
其余 6-9 留给 4 个 NFD + Controller + Requester + Repo + 桌面**。

**本轮未改产品代码，也未完成任何有效测量**（所有 10 vCPU 样本方差过大，
不足以作为对照）。

### 扩核后的结论：10 vCPU 比 6 vCPU 更差

| 环境 | 四轮墙钟 | 中位 | 极差 |
| --- | --- | ---: | ---: |
| 6 vCPU | 61.675 / 61.798 / 63.498 | **61.798 s** | 1.65% |
| **10 vCPU** | 81.69 / 110.67 / 120.92 / 126.43 / 148.44 | **120.9 s** | **55%** |

**中位数从 61.8 s 退化到 120.9 s，极差从 1.65% 放大到 55%。**

物理原因：

```
AMD Ryzen 7 3700X = 8 物理核
虚拟机分配       = 10 vCPU（125% 超额）
NUMA             = 2 节点
```

**10 个 vCPU 在 8 个物理核上超额分配，且跨 NUMA 节点。** Provider 与 NFD 的线程在
物理核间迁移、跨节点访问内存，导致既变慢又不稳定。

### 一处需要更正的判断

上一段说「`--cpu-placement` 没有生效」。**这个判断基于错误的采样** ——
我的探测脚本用 `pgrep -f "di-native-provider.*provider-0"` 抓 PID，
结果匹配到了脚本自身（cmdline 里含有该字符串），测到的是 bash 而非 Provider。

代码核实表明亲和路径是完整的：`cluster.py:534` 用
`taskset -c 0,1,2 <argv>` 包装启动，且 `_benchmark_cpu_placement` 会校验
Provider 列表与 CPU 数量。**所以亲和很可能是生效的，只是未被正确观测。**

要确认需要按精确 PID（从 `state.json` 或 `operation.json` 的 launch 记录取）
重新观测，而不是 grep cmdline。

### 对"如何分配 10 核"的回答

**在当前这台机器上，把核分给 Provider 并不能改善结果** —— 实测 10 vCPU 全面差于 6 vCPU。
真实瓶颈是 8 物理核上的超额分配，而不是分配方式。

若要让 10 vCPU 有意义，需要二选一：

1. **把虚拟机降到 8 vCPU**（与物理核 1:1），消除超额与迁移 —— 这是最可能恢复 62 s 的做法；
2. 或保持 10 vCPU，但把 Provider 与 NFD 绑到同一 NUMA 节点内的核，减少跨节点访问。

**建议先降到 8 vCPU 验证。** 当前 10 vCPU 的所有样本方差过大，不能作为对照。

**本轮未改产品代码。**

## 8 vCPU 环境下基线退化了 2.27 倍（本轮实测）

用户把虚拟机改为 8 vCPU（与物理 8 核 1:1）。拓扑比 10 vCPU 时更合理：

```
Model name       AMD Ryzen 7 3700X 8-Core
Socket(s)        8
NUMA node(s)     1        ← 10 vCPU 时是 2
Steal            0.00%
idle             74.7%
```

**但测量结果显著变差。**

### 同一部署跨环境对比

| 环境 | 部署 | 四轮墙钟 | 中位 |
| --- | --- | --- | ---: |
| 6 vCPU | `t004-opt-base` | 61.675 / 61.798 / 63.498 | **61.798 s** |
| 8 vCPU | `t004-opt2` + 亲和 | 121.73 / 122.66 / 122.97 | **122.66 s** |
| 8 vCPU | `t004-opt-base`（第 14 轮那个部署） | 140.41 | — |

**同一部署 `t004-opt-base` 从 61.8 s 变成 140.4 s，差 2.27 倍。**

### 这不是噪声

- 8 vCPU 下三次测量的极差只有 **1.0%**（121.73–122.97），比 6 vCPU 时的 1.65% 还小；
- `steal` 为 **0**，`idle` 74.7%，硬件未被抢占；
- 两个部署的配置一致（都是 4 轮、`cpus: 3`）。

**所以 122 s 是稳定的、系统性的结果，不是随机波动。**

### 尚未解释的部分

**为什么 8 vCPU 比 6 vCPU 慢一倍，本轮没有找到原因。**已排除：

| 假设 | 排除依据 |
| --- | --- |
| NUMA 跨节点 | 8 vCPU 是 1 个节点，比 10 vCPU 的 2 个更好 |
| 超额分配 | 8 vCPU = 8 物理核，1:1 |
| 硬件抢占 | `steal = 0` |
| 测量噪声 | 同环境极差 1.0% |
| 部署配置差异 | 两者都是 4 轮、`cpus: 3` |

剩余可能：

1. **虚拟机重配置后 CPU 频率/电源策略变化** —— `cpu MHz` 显示 3600，但没有 cpufreq 接口可查实际频率；
2. **8 vCPU 下的物理核绑定与 6 vCPU 不同** —— VMware 可能把 vCPU 放到不同的物理核组合上；
3. **宿主机自身负载变化** —— 本轮 `loadavg` 从 1.9 涨到 6.4，虽然是 guest 内负载，但无法排除宿主影响。

### 对后续的影响

**在解释这个差异之前，任何以"6 vCPU 的 61.8 s"为对照的优化都无法验证。**

用户的目标是 30 s。当前状态：

| 项 | 值 |
| --- | --- |
| 已实现的最好成绩 | 61.798 s（6 vCPU 环境） |
| 当前环境（8 vCPU）实测 | 121.7–140.4 s |
| 目标 | 30 s |

**下一步应先解释 8 vCPU 的退化**，而不是继续优化 —— 否则会把环境效应误认为代码效果。

**本轮未改产品代码。**

## 线程状态实测：6 线程里只有 1 个在计算（本轮）

此前记录过「TP 的两端 CPU 利用率只有 14.5%」，但没解释原因。本轮直接读
`/proc/<pid>/task/*/stat` 与 `wchan`，看清了每个线程在做什么。

### 实测（provider-0，暖态中采样）

| tid | state | wchan | 含义 |
| --- | --- | --- | --- |
| 27087 | S | `ep_poll` | 主线程跑 Face 事件循环，等网络 |
| **27104** | **R** | **0** | **唯一真正在计算的线程** |
| 27121 | S | `futex_wait_queue_me` | 阻塞等锁 |
| 27123 | S | `futex_wait_queue_me` | 阻塞等锁 |
| 27132 | S | `futex_wait_queue_me` | 阻塞等锁 |
| 27134 | S | `futex_wait_queue_me` | 阻塞等锁 |

**6 个线程中：1 个运行、1 个等网络、4 个等 futex。**

### 这解释了 14.5% 的利用率

配置 `--provider-cpus 3`，但实际只有 **1 个线程在做计算**。两端加起来 2 个计算线程，
6 核的利用率上限就是 33%，实测 14.5% 说明这 1 个线程本身还有大量时间在等。

**所以「给 Provider 更多核」从一开始就不会有效果** —— 程序没有能并行的第二个计算线程。
这也与早前实测「`--provider-cpus 1` 与 `3` 无差异」完全一致。

### 对 30 s 目标的含义

| 现状 | 含义 |
| --- | --- |
| 1 个计算线程 / 端 | 并行度上限由代码结构决定，不由核数 |
| 4 个线程阻塞在 futex | 存在锁争用或条件变量等待 |
| 主线程单独跑 ep_poll | Face I/O 与计算在**不同线程**，所以每次发布跨线程 |

**若要让多核发挥作用，必须让计算本身并行化**（例如把 28 层切成多个可并行的段），
这是远超「调优」的改动。

**另一条更小的路径**：那 4 个 futex 线程在等什么、能否减少。若它们是 ORT 的内存池或
NDN 的 worker，阻塞本身不消耗 CPU；但若存在锁竞争导致计算线程被拖慢，则是可优化的。

### 一个必须更正的读数

本轮之前的记录说「Provider 只有 2 个线程」。**那是采样过早**（进程尚未起完所有线程）。
三次独立采样都稳定在 6 线程，所以「线程从 3 降到 2」这个线索**不成立**。

**本轮未改产品代码。**
