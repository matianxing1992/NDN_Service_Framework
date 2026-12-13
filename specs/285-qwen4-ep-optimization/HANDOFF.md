# Spec 285 交接文档：Qwen4-35B-A3B 专家并行（EP）性能优化

**分支**：`spec285`（从 `Experimental@e7e97749a` 创建）
**Strata fork**：`https://github.com/matianxing1992/Strata`，分支 `spec285-ep`（`ff6410beb`）
**最后更新**：2026-12-13

## 1. 一句话状态

T01/T02/T03 已完成并有实测回执；T04 的块协议、probe 块交换、引擎块作业与预填充管道都已实现并验证，
**只差"在引擎 streamed 预填充 walk 里实现 relay 分支"和 US3 验收**；T05 的审计与清理已完成。

## 2. 环境（必须先满足）

| 项 | 要求 | 本机实测 |
| --- | --- | --- |
| GPU | 1× RTX 2080 Ti 11 GiB | driver 591.86，CUDA 13.1 |
| 内存 / 磁盘 | ≥ 31 GiB / ≥ 60 GiB 可用 | 31 GiB / 约 42 GiB 可用 |
| CUDA 工具链 | 12.8（`apt` 只有 10.1，不可用） | `/home/ndn/cuda-12.8`，nvcc 12.8.93 |
| 主机编译器 | **g++-12**（nvcc 12.8 + g++-10 会忽略 `-std=c++20`） | 12.5.0（ubuntu-toolchain-r PPA） |
| CMake | ≥ 3.24（系统 3.16 不行） | `/home/ndn/tools/cmake-3.31.6-linux-x86_64/bin/cmake` |
| Python | 3.8 可用；`strata_tokenizer.py` 需要 ≥ 3.10 | 系统 3.8 + uv 3.10 |
| Python 包 | `regex`（Strata tokenizer 工具需要） | 已装 |

## 3. 受跟踪的准备脚本（都在仓库里）

```bash
# 1) 权重（32 GB，按配方逐片校验 SHA-256，写 READY.json）
python3 Experiments/prepare-qwen4-35b-a3b-gguf.py \
  --recipe Experiments/recipes/qwen4-35b-a3b-ud-iq4-xs.json \
  --destination /home/ndn/models/qwen4-35b-a3b/UD-IQ4_XS

# 2) CUDA 12.8 工具链（12 个 redist 组件，逐个校验摘要，合并到前缀并写 READY.json）
python3 Experiments/prepare-cuda-toolkit.py --prefix /home/ndn/cuda-12.8

# 3) Strata 源码（默认从 fork 取固定 ref，并校验 relay 头文件）
bash Experiments/qwen4-ep/prepare-strata-source.sh \
  --destination /home/ndn/ndnsf-qwen4-local/spec285-strata-fork

# 4) 构建隔离 Strata 候选（151 个目标，CUDA arch 75-real）
bash Experiments/qwen4-ep/build-strata-ep.sh \
  --source /home/ndn/ndnsf-qwen4-local/spec285-strata-fork \
  --build  /home/ndn/ndnsf-qwen4-local/spec285-strata-fork/build-sm75 \
  --cuda   /home/ndn/cuda-12.8 \
  --cmake  /home/ndn/tools/cmake-3.31.6-linux-x86_64/bin/cmake
```

脚本**不包含**、需要人工准备的东西见第 7 节。

## 4. 模型 profile（派生材料，需重新生成）

权重就绪后还要生成 Strata profile（本轮已生成，摘要与历史封存 profile 一致）：

```bash
cd <strata source>
python3 terminal/tools/qwen4_split_gguf.py \
  --gguf /home/ndn/models/qwen4-35b-a3b/UD-IQ4_XS/Qwen4-35B-A3B-UD-IQ4_XS-00001-of-00002.gguf \
  --out  /home/ndn/ndnsf-qwen4-local/spec285-profile/trunk.gguf      # 19.9 GB，sha256 2d1d1cd5…

python3 terminal/tools/iq_pack.py --gguf <trunk.gguf> \
  --out /home/ndn/ndnsf-qwen4-local/spec285-profile/pack --compat-bf16
# tokenizer 步骤需要 Python ≥ 3.10；native_experts.txt 与 chat_template.jinja 取自历史封存 profile 并逐项核对摘要
```

`expert-profile.bin` 复用 `t010-residency.mSs9NTLb/strata-provider-profile-3y32FqQ3/`（trunk 摘要一致）。

## 5. 复现实验

```bash
# 受跟踪 C++ selector（必须先通过）
./waf build --targets=exact-tensor-transport
./build/exact-tensor-transport --run_test='Spec282SparseExpertTransport/*'

# 生成冻结配置
python3 Experiments/qwen4-ep/make-ep-config.py \
  --strata <build>/strata --pack <profile>/pack --trunk <profile>/trunk.gguf \
  --ple /home/ndn/models/qwen4-35b-a3b/UD-IQ4_XS/Qwen4-35B-A3B-UD-IQ4_XS-00002-of-00002.gguf \
  --expert-profile <profile>/expert-profile.bin \
  --reference Experiments/qwen4-ep/reference-4096-512.json --output /tmp/ep-config.json

# 全本地基线（两轮 4096/512）
python3 Experiments/qwen4-ep/benchmark.py /tmp/ep-config.json /tmp/baseline --rounds 2

# EP-2（两个私有 NFD，需要 root）
sudo -n python3 Experiments/qwen4-ep/run-real-ep.py /tmp/ep-run \
  --mtu 1500 --bounded --rows 1 --rounds 1 \
  --probe "$PWD/build/exact-tensor-transport" \
  --benchmark "$PWD/Experiments/qwen4-ep/benchmark.py" \
  --config /tmp/ep-config.json --expert-layer 18 --remote-slots 64 --benchmark-rounds 2 \
  --library-dir "$PWD/build" --library-dir /usr/local/lib/ndnsf/llama-v1.1.1-cuda/lib \
  --library-dir /home/ndn/cuda-12.8/lib --library-dir /opt/onnxruntime/lib --library-dir /usr/lib/wsl/lib

# 三组交替配对
bash Experiments/qwen4-ep/run-paired-boots.sh --config /tmp/ep-config.json \
  --results /tmp/pairs.jsonl --pairs 3
```

## 6. 已验证结果

| 项 | 结果 |
| --- | --- |
| T01 就绪 | 权重/工具链/Strata/profile/冒烟全部通过（`evidence/T01-readiness.md`） |
| T02 基线 | 三组交替配对：全本地暖轮 **60.99 tok/s**，EP-2 **53.20 tok/s**（**87.2%**），TTFT 持平，512 token 逐位一致 |
| T03 优化 | 两次 Core 改动回退；分解显示剩余差距主要是同机争用与发布侧开销，线路仅约 19% |
| T04 块协议 | 块帧（`0331a8843`）、probe 块交换（`cd8225765`）、引擎块作业（fork `56d86dbb1`）、预填充管道（fork `ff6410beb`）均已验证；真实候选跑块协议 token 逐位一致 |

## 7. 脚本没覆盖、需要你准备的东西

1. **CUDA 12.8 工具链的获取方式**：`prepare-cuda-toolkit.py` 从 NVIDIA redist 下载并校验，但需要网络可达
   `developer.download.nvidia.com`；如果目标机离线，需要预先把 12 个组件包放到 `--prefix` 同级的
   `<prefix>-archives/` 目录。
2. **g++-12 与 CMake ≥ 3.24**：脚本不安装它们。g++-12 来自 `ppa:ubuntu-toolchain-r/test`（本机已装），
   CMake 3.31.6 是手动解压到 `/home/ndn/tools/`。
3. **权重的 32 GB 与派生 profile 的 20 GB**：需要目标机有 ≥ 60 GiB 可用空间。
4. **`expert-profile.bin` 与 `native_experts.txt`/`chat_template.jinja`**：本轮从历史封存 profile 复用并逐项核对摘要；
   全新机器上需要从同一来源取得，或重新生成并重新封存。
5. **NDNSF 探针的运行库**：`exact-tensor-transport` 链接 `libggml.so.1`，需要
   `/usr/local/lib/ndnsf/llama-v1.1.1-cuda/lib`（本机已有）。
6. **root 权限**：EP 运行需要 netns + 两个 NFD。

## 8. 剩余工作（US3）

在引擎 **streamed 预填充 walk**（`Prefill::run_impl`）里为 relay 层加分支：

- 落点：`engine/src/prefill/prefill.cpp`，`route(m.logits, m.ids, m.w, T, n_expert, cs)`（~:6095）之后、
  shared expert（~:6158）与 streamed/fused 专家处理之前；
- 动作：读回 `m.ids`/`m.w` → 用 relay 判据选两个专家 → 收集其条目的去重行 → 用 `m.mixed`/`m.mixed_bf`
  构造块帧 → 通过已验证的 `RemoteExperts` 块作业派发 → 把这两个专家从本地 MoE 工作中排除 →
  按该 walk 的分组累加方式 scatter 返回的 `[expert][row]` 贡献；
- 验收：4096 输入真实 EP 预填充，逐 token、逐位置、逐槽位对照全本地参考，报告 TTFT 与每层每块几何 + 负例。

详细调查记录见 `evidence/T04-prefill-feasibility.md`。

## 9. 证据文件

| 文件 | 内容 |
| --- | --- |
| `evidence/T01-readiness.md` | 权重、工具链、Strata 候选、profile、GPU 冒烟回执 |
| `evidence/T02-us1-baseline.md` | US1 三组交替配对基线 |
| `evidence/T03-hotspot.md` | 热点定位、两次 Core 改动回退、差距分解 |
| `evidence/T04-prefill-feasibility.md` | 块协议/块作业/预填充路径的全部调查与实验 |
| `evidence/T05-audit.md` | 五 lane 审计与清理清单 |
