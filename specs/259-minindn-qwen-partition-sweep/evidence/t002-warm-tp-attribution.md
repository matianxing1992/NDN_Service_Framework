# T002 暖态 TP 关键路径归因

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
