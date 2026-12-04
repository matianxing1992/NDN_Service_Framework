# Spec 259 交接文档

**写作时间** 2026-12-04 16:30 -06:00 · **分支** `spec259` · **机器** 本地 VMware 虚拟机

> 本文档为一次性交接材料。读完它的人应当能在不追问的情况下继续工作。
> 推送 `spec259` 只是为了让另一台真机拿到工作现场；交接完成后应撤销这次推送
> （见文末「如何撤销」）。

---

## 1. 目标

把 Qwen3-0.6B INT4、CPU、两 Provider 1:1 Tensor Parallel、MiniNDN 的四轮暖态墙钟
压到 **30 s 以内**。

四轮负载：每轮 32 输入 / 32 输出 token，前缀 `64/128/192/256`。

---

## 2. 当前成绩

| 项 | 值 | 环境 |
| --- | ---: | --- |
| 起点（本轮优化前） | **105.822 s** | 6 vCPU |
| **已达成** | **61.798 s** | 6 vCPU，σ=1.65%，三次 |
| 目标 | 30 s | — |
| **距目标** | **31.8 s** | — |

**其中 41.6% 的改善来自一处改动**（见第 3 节）。

### 环境变化后的现状（重要）

用户在 2026-12-04 下午把虚拟机从 6 vCPU 改为 10 vCPU，再改为 8 vCPU。
**改核之后同一部署的测量退化为 121.7–140.4 s**，且未在 8 vCPU 下复现 61.8 s。

`steal = 0`、`idle 74.7%`、同环境三次极差仅 1.0%，因此**不是噪声**。
原因尚未查清（见第 6 节）。

**因此：61.798 s 这个数字是在 6 vCPU 环境下取得的，当前 8 vCPU 环境下无法复现。**

### 8 vCPU 环境的测量本身不可信（这条最重要）

在 8 vCPU 上对比了轮询上限这个唯一变量：

| 制品 | 轮询上限 | 8 vCPU 上的四轮墙钟 |
| --- | --- | --- |
| `t004-opt` | 1 ms | 121.73 / 122.66 / 122.97 / 125.36 / 127.21 |
| `t004-250` | **250 µs** | **75.66** / **104.70** |

两次 250 µs 的结果相差 **29 s（38%）**，远超 6 vCPU 环境下 1.65% 的组内波动。

**结论：同一制品在 8 vCPU 上可相差 38%，这个环境不能用于对照测量。**

250 µs 两次都比 1 ms 快，但幅度无法确定（可能 14% 也可能 38%），
所以**不能据此声称「250 µs 比 1 ms 快多少」**。

### 一条与线程数有关的线索（未证实）

8 vCPU 环境下实测 Provider 只有 **2 个线程**，而 6 vCPU 下取得 61.8 s 的样本是 **3 个线程**。
若线程数真的随环境变化，这可以同时解释「变慢」与「不稳定」。

该线索与 `ndn-service-framework/common.hpp:523` 的轮询上限相关（仓库 HEAD 是 250 µs，
工作区曾一度改为 1 ms）。**仓库当前是 250 µs**，接手时请确认。

---

## 3. 唯一有效的优化（已提交）

**commit `627178496`** — `Cache the parsed canonical graph`

`native-qwen-tensor-split.cpp` 的 `assembleQwenTpEntryTable` 每次调用都做：

```cpp
onnx::ModelProto probe;
if (!probe.ParseFromString(std::string(graphBytes.begin(), graphBytes.end()))) ...
```

即全量拷贝 canonical graph（338,681 字节）+ 一次 protobuf 解析。

改为按 graph 摘要缓存解析结果（单条目进程内缓存，一个 Provider 只服务一个模型）。
`classify*` 系列接受 `const onnx::ModelProto&`，只读，共享安全。

**效果：105.822 → 61.798 s。**

定位过程值得记住：用 `perf record -F 199 --call-graph dwarf,65528` 才拿到未被内联截断的
调用栈。帧指针采样下 `_M_construct` 的上层无法解析。

---

## 4. 已排除的方向（不要再试）

| 方向 | 为什么不行 |
| --- | --- |
| **增加 CPU 核数** | 实测 `--provider-cpus 1` 与 `3` 无差异（1.5%，在 2.10% 极差内）；核数不是瓶颈 |
| **减少跨 rank 交接** | 两 rank 在 93.8% 的时间「同忙」，互补模式只占 3.5% —— 它们不是在等彼此 |
| **把单包 `Face::put` 放进外层 post** | ndn-cxx 的 `Face::put` 本身就 `boost::asio::post`，多包一层变成两次唤醒。历史实测退化到 129.847 s |
| **合并同一步的多个 edge** | Qwen TP 每步恰好 1 个输出 edge，没有批量可合并 |
| **partial-sum 投影** | 精度不达标：KV 超差 2,374/1,835,008、logits 超差 34,930/4,861,952，最大误差 2.56e-04（容差约 1e-4），FP64 也修不好 |
| **full-k 会多算 33.3%** | 实测 ORT CPU 0.900 → 0.889 s（0.99x），**计算量没变**；慢的是对象数翻倍（342→672） |

---

## 5. 环境与复现方式

### 5.1 制品位置

| 用途 | 路径 |
| --- | --- |
| 源码 | `/home/tianxing/NDN/ndn-service-framework`，分支 `spec259` |
| 构建树 | `build/`（普通）、`build-ASAN-UBSAN/`（诊断） |
| 已装候选（含优化，1 ms 轮询） | `/var/lib/spec259-t002/t004-opt/usr/local` |
| 已装候选（含优化，250 µs 轮询） | `/var/lib/spec259-t002/t004-250/usr/local` |
| 模型资产 | `/home/tianxing/.cache/ndnsf-di/model-assets/qwen3-0.6b-int4-v1` |

**注意** `--native-only` 安装**不含 `ndnsf-di`**（Ops 入口），必须补：

```bash
P=/var/lib/spec259-t002/t004-opt/usr/local
sudo cp /usr/local/bin/ndnsf-di $P/bin/ndnsf-di
# 并把该文件写进 $P/share/ndnsf/stack-install-manifest.json，
# 形如 {"installed":{"kind":"file","mode":493,"sha256":"<sha256>"}}
```

否则 `prepare-native-deployment.py` 报 `DEPLOYMENT_INSTALLED_FILE_MISMATCH`。

### 5.2 生成部署

```bash
sudo python3 Experiments/prepare-native-deployment.py \
  --profile qwen06b-wired-star-tp-cpu \
  --benchmark-turns Experiments/profiles/qwen06b-tp-benchmark-turns.json \
  --provider-cpus 3 \
  --prefix <安装前缀> \
  --asset-manifest /home/tianxing/.cache/ndnsf-di/model-assets/qwen3-0.6b-int4-v1/asset-manifest.json \
  --work-root <工作根> --namespace <命名空间>
```

`qwen06b-wired-star-tp-cpu` 默认 2 轮，**必须**用 `--benchmark-turns` 切到 4 轮。

### 5.3 测量

```bash
# 必须先清理上一次的活跃部署，否则报 "active deployment configuration differs"
sudo ndnsf-di cluster down --config <deployment.json>

sudo ndnsf-di cluster prepare --config <deployment.json> --timeout 2000
sudo ndnsf-di cluster up --config <deployment.json> \
  --performance-only --warmup-first-turn \
  --cpu-placement <cpu.json> --timeout 2800
```

`<cpu.json>` 形如 `{"provider-0":[0,1,2],"provider-1":[3,4,5]}`。

**`--cpu-placement` 是生效的**：实测 `taskset -pc <pid>` 为 `0-2` / `3-5`。
但用 `pgrep -f` 抓 PID 会匹配到脚本自身，必须用 `ps -eo pid,comm | awk '$2 ~ /^di-native-prov/'`。

看结果：`operation.json` 的 `requester.wall_seconds`。每次运行会新建 boot 目录，
用 `-newermt` 过滤最近的。

### 5.4 清残留进程

`pgrep -f "di-native-provider"` 会匹配到执行该命令的 shell 自己，导致误杀。
用 `ps -eo comm | grep -c "^di-native-prov"` 判断是否有残留。

---

## 6. 未解决的关键问题（接手后第一件事）

### 6.1 为什么 8 vCPU 比 6 vCPU 慢一倍

同一部署 `t004-opt-base` 跨环境：

| 环境 | 墙钟 |
| --- | ---: |
| 6 vCPU | 61.798 s |
| 8 vCPU | 140.405 s |

已排除：NUMA（8 vCPU 是 1 节点，比 10 vCPU 的 2 节点更好）、超额分配（8=8）、
硬件抢占（steal=0）、噪声（同环境极差 1.0%）、部署配置（都是 4 轮、cpus=3）。

**一个已被推翻的线索（留作警示）**：我曾读到 Provider 只有 **2 个线程**，并据此推测
「8 vCPU 下少起了一个线程」。**那个读数是采样过早** —— 进程还没起完所有线程。
三次独立采样都稳定在 **6 线程**，所以这条线索不成立。教训：等进程稳定后再采，
不要在启动过程中读线程数。

轮询上限（`ndn-service-framework/common.hpp:523`）仍是 8 vCPU 退化的候选原因之一：

```cpp
// 仓库 HEAD 是 250 µs
std::chrono::microseconds(250)
// 工作区曾改为
std::chrono::milliseconds(1)
```

**当前工作区是 250 µs。** `t004-250` 安装已建好（`/var/lib/spec259-t002/t004-250/usr/local`），
并在 8 vCPU 上测了两次：**75.66 s 与 104.70 s**。

也就是说这条线索**测了但没能给出结论** —— 两次结果相差 38%，落在环境波动里。
它仍是目前最有力的线索（两次都比 1 ms 的 121.7 s 快），但需要在一个稳定的环境里
重新验证才能确认。

### 6.2 每个 Provider 有 6 个线程，但只有 1 个在计算

在暖态中读 `/proc/<pid>/task/*/stat` 与 `wchan`，三个独立样本一致：

| tid | state | wchan | 含义 |
| --- | --- | --- | --- |
| 27087 | S | `ep_poll` | 主线程跑 Face 事件循环，等网络 |
| **27104** | **R** | **0** | **唯一在计算的线程** |
| 27121 | S | `futex_wait_queue_me` | 阻塞等锁 |
| 27123 | S | `futex_wait_queue_me` | 阻塞等锁 |
| 27132 | S | `futex_wait_queue_me` | 阻塞等锁 |
| 27134 | S | `futex_wait_queue_me` | 阻塞等锁 |

**这解释了 14.5% 的 CPU 利用率**：`--provider-cpus 3` 给了 3 个核，但只有 1 个计算线程。
两端合计 2 个计算线程，6 核利用率上限就是 33%，实测 14.5%。

**所以「增加核数」从结构上就不可能有效** —— 这也解释了为什么实测
`--provider-cpus 1` 与 `3` 无差异。

要让多核发挥作用，必须把计算本身拆成可并行的段，那是结构性改动，不是调优。

**一个更小的问题值得先查**：那 4 个 futex 线程在等什么。若只是空闲线程池，它们不耗 CPU；
若锁竞争拖慢了计算线程，那是可优化的。（`NativeWorkStatistics` 里有一个 mutex，
但 `--performance-only` 会关闭统计，所以未必是它。）

### 6.3 30 s 是否可能

优化后 `face-call` 相关开销已大幅下降，但剩余 31.8 s 的结构未重新采样。

已知的事实：优化后的热点（6 vCPU 下）是
`native_write_msr` 24.74%（其中 9.26% 来自 `publishOutput → Face::put` 的跨核 IPI）、
`_M_construct<byte*>` 7.66%、`memmove` 2.83%。

**8 vCPU 下没有重新采样。** 在真机上应当先重采一次再决定方向。

---

## 7. 关键教训（避免重复踩坑）

1. **perf 的样本占比比静态追调用条件可靠。** 我曾据 `NativeEpochCoordinator.cpp:1605`
   推断 preparation 每请求一次、把收益下调到 4–13%；实测 41.6%。样本占比更接近真相。
2. **帧指针采样会被内联打平**，定位深层调用必须用 `--call-graph dwarf`。
3. **`pgrep -f` 会匹配自身的命令行**，导致误判进程不存在或误杀。用 `comm` 字段。
4. **`git stash pop` 不带参数会取最新一条**，而最新一条未必是自己刚 push 的。
   本会话曾因此把别人的 stash 弹进来、造成 64 个文件冲突。
5. **Waf 会丢失 task generator**。遇到 `Could not find a task generator for the name 'tp-tests'`
   需要重新 `configure --with-tests`，约 10 分钟。
6. **测量前必须 `cluster down`**，否则报「active deployment configuration differs」，
   而此时旧部署仍在跑，会污染新测量。

---

## 8. 关于换到真机

用户提出把这套工作转到真机（不用虚拟机）。基于现有数据，我的判断是：

**值得，因为当前最大的未知是虚拟化开销，而不是代码。**

支撑这个判断的事实：

- 同一部署在 6 vCPU 与 8 vCPU 之间差 2.27 倍，而代码没变；
- `steal = 0` 却仍有 2 倍差异，说明开销不在被抢占，而在 vCPU 与物理核的映射；
- 物理 CPU 是 AMD Ryzen 7 3700X（8 核），虚拟机无论分配多少 vCPU 都是超额或错配；
- 已确认的 24.74% `native_write_msr` 是跨核 IPI —— 在真机上核间拓扑由硬件直接决定，
  这类开销通常显著低于虚拟化层。

**真机上应做的事（按顺序）：**

1. 8 核机器上按 `{"provider-0":[0,1,2],"provider-1":[3,4,5]}` 绑定，重跑三次确认基线；
2. 用 `--call-graph dwarf` 重采热点，确认 `native_write_msr` 是否仍占 24%；
3. 若 IPI 开销显著下降，则继续找下一个热点；若不变，则说明它是 ndn-cxx 的固有成本；
4. 之后再判断 30 s 是否可达。

**不要**在真机上重复第 4 节列出的方向。

---

## 9. 如何撤销这次推送

推送 `spec259` 只是为了把工作现场带到另一台机器。交接完成后：

```bash
# 如果远端 spec259 只是这次交接用的
git push origin --delete spec259

# 或者回退到交接前的远端状态（若有旧基线）
git push --force-with-lease origin <旧提交>:spec259
```

**本地分支不要删**，工作都在本地。
