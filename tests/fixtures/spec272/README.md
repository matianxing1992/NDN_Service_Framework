# Spec 272 · T01 第一阶段：DeepSeek-V4.1-Flash-1017 的确定性 FP32 同构 toy

本目录是 Spec 272 的 T01 第一阶段夹具：不下载任何权重，用确定性生成器造出与官方
`inference_model.py` / `inference_engram.py` 语义同构的 FP32 小模型（stateful ONNX，
opset 18 / IR 9，CPU FP32，单线程），并提供一份**不读 ONNX、不复用生成器 state 更新**
的纯 NumPy eager 参考，两者在 ONNX Runtime 上按 prefill + 3 个 decode 步逐步比对一致。

权威输入：

- 合同 `specs/272-deepseek-v41-flash-1017/contracts/deepseek-v41.md` §1（toy 参数表、
  机制清单）、§2「手推 toy 的一轮」、§4（状态字段）
- 冻结官方源码（本机只读快照 `/home/tma1/.cache/ndnsf/spec272/hf-source/`）：
  `inference_model.py`、`inference_engram.py`、`inference_config.json`、`config.json`。

本轮状态：T01 数值与状态合同已可运行（生成器 + 独立参考 + ORT 逐步比对 PASS），并已
接入真实 C++ whole-region runner 做逐 step 比对（见 §6.1，suite `Spec272DeepSeekToy`）；
runtime 负例覆盖缺 predecessor state、role1 缺 epoch_input、cursor 越界（图内 Gather）
与「runner 不支持 token append 上限」的如实登记（见 §9）。

## 1. 固定参数与随机种子

- 随机种子：**2721017**（权重按名字派生 `SeedSequence([2721017, crc32(name)])`；
  Engram 哈希乘数按官方公式 `np.random.default_rng(10007 * layer_id)`，与种子无关）。
- toy 版本串：`spec272.deepseek-v41-toy/1`；facts schema：
  `ndnsf.spec272.deepseek_v41_toy.facts/1`。
- 运行环境（固定，不新建 venv、不 pip install）：
  `/home/tma1/.cache/ndnsf/spec261/integration.bGpgKVHY/assets/yolo-export/bin/python`
  （onnx 1.17.0 / onnxruntime 1.23.2 / numpy 1.26.4）。CPU FP32、`intra_op_num_threads=1`、
  `inter_op_num_threads=1`、`ORT_SEQUENTIAL`、`ORT_ENABLE_BASIC`。

### 1.1 toy 维度（合同 §1，按比例缩小）

| 字段 | toy | 官方 1017 | 备注 |
| --- | --- | --- | --- |
| `n_layers` | 8 | 40 | 后 3 层在官方为 DSpark，toy 不建 |
| `dim` | 64 | 5120 | |
| `n_heads` | 4 | 64 | |
| `head_dim`（attention latent） | 16 | 512 | 合同「latent 16」 |
| `rope_head_dim` | 8 | 64 | |
| `q_lora_rank` / `o_lora_rank` | 16 / 8 | 1280 / 1024 | 合同「q/o LoRA rank 16/8」 |
| `o_groups` | 2 | 8 | 合同「两个 output groups」 |
| `moe_inter_dim` | 32 | 2304 | |
| `n_routed_experts` / top-k | 8 / 2 | 384 / 6 | 合同「8 routed/top-2」 |
| `n_shared_experts` | 1 | 1 | |
| `vocab_size` | 64 | 129280 | |
| `window_size` | 4 | 128 | 合同「窗口 4」 |
| `max_seq_len` | 32 | 1048576 | 合同「最大 32 tokens」 |
| `max_batch_size` | 1 | 4 | 合同「batch 1」 |
| `hc_mult` | 4 | 4 | mHC 4 路 |
| `hc_sinkhorn_iters` / `hc_eps` | 20 / 1e-6 | 20 / 1e-6 | Sinkhorn 保留 |
| `norm_eps` | 1e-20 | 1e-20 | 与官方 scale-independent 值一致 |
| `rope_theta` / `compress_rope_theta` | 10000 / 160000 | 10000 / 160000 | SWA 与压缩层分别用 |
| `original_seq_len` | 0 | 65536 | **YaRN 关闭**（未覆盖项，见 §9） |
| `index_n_heads` / `index_head_dim` | 2 / 8 | 32 / 128 | 缩放 |
| `index_topk` | 3 | 512 | 合同「index top-k 3」 |
| `candidate_block_size` / `candidate_topk_blocks` | 2 / 2 | 8 / 2048 | 合同「block 2、top blocks 2」 |
| `candidate_source_layer` | 4 | 20 | 只此层产生 candidate mask |
| `engram_layer_ids` | 1, 4 | 1, 14 | 合同「Engram 在层 1 和 4」 |
| `engram_max_ngram_size` | 4 | 4 | 2–4 gram |
| `engram_n_heads` / `engram_head_dim` | 2 / 8 | 8 / 256 | 缩放 |
| `engram_vocab_size`（素数搜索起点） | 11 | 16,000,000 | 每 (ngram, head) 独占一段素数桶 |
| `engram_compressed_vocab_size` | 23 | 99092 | 由归一化 token 映射得到 |
| `engram_num_embeddings` | [112, 252] | [384006168, 384016682] | 每层素数桶总量 |
| `engram_pad_id` / compressed pad | 2 / 2 | 2 | pad 参与 n-gram，但不产生 DEAD |
| BOS / EOS / PAD | 0 / 1 / 2 | 0 / 1 / 2 | 输入首 token 已是 0，**不补 BOS** |

### 1.2 层调度（合同 §1）

| 层 | kind | compress_ratio | KV owner | Index owner | Candidate | Engram | 自有持久 state |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 0 | SWA | 0 | - | - | - | - | `window_kv` + cursor |
| 1 | Full2 | 2 | 是（compress+index） | 是（owns_k） | - | 层 1 | window、`compress_kv`、`index_k`、`compress_len`、ratio2 尾 `kv_state`/`score_state` |
| 2 | Reuse2 | 2 | 否（复用层 1） | 否（复用 top-k） | - | - | window |
| 3 | Reindex2 | 2 | 否（复用层 1 的 index K） | 是（重算 top-k） | - | - | window |
| 4 | Full1+Candidates | 1 | 是 | 是（owns_k） | **源层** | 层 4 | window、`compress_kv`、`index_k`、`compress_len` |
| 5 | Reuse1 | 1 | 否 | 否 | 消费者 | - | window |
| 6 | Reindex1 | 1 | 否 | 是（candidate mask 内重算） | 消费者 | - | window |
| 7 | Reuse1 | 1 | 否 | 否 | 消费者 | - | window |

角色切分（合同要求在 4 处切两段）：`role0 = [0,4)`，`role1 = [4,8)`。层 4 的
candidate mask、index K、compressed KV 的消费者 5/6/7 全部在 role1 内闭合，因此该切分
无跨角色 live state。role0 产出 mHC 交接 `h[1,S,4,64]` 与 `pre_mix[1,S,4]`，role1 消费
并产出 logits。

### 1.3 token 流与停止策略

- 主用例 prompt：`[0, 3, 7, 11, 19, 23, 5]`（7 token，0 是显式首 token，不补 BOS）。
- 产出固定 4 枚：prefill 出第 1 枚，之后 3 个 decode 步各消费前一枚。
- 本轮实测 token 流（由 `eager_reference.py` 独立产生，ORT 逐步 argmax 复核）：
  main = `[60, 20, 30, 20]`；short = `[47, 23, 36]`。均不含 EOS(1)。
- 停止策略冻结为：greedy argmax；遇到 EOS(1) 停止。夹具路径不产生 EOS，因此固定 4 枚。
- 短 prompt 用例：`[0]`（1 token，小于一个 ratio2 压缩组），prefill + 2 个 decode，
  用于覆盖「零有效压缩历史」空路径。

## 2. 文件布局

```text
tests/fixtures/spec272/
├── README.md                     # 本文档
├── generate_deepseek_v41_toy.py  # 确定性权重 + Engram facts + 3 个 stateful ONNX + facts/manifest
├── eager_reference.py            # 纯 NumPy 独立 eager 参考（只读 facts/weights/token 流）
├── check_fixture.py              # 生成器 → 参考 → ORT 逐步比对、覆盖表、哈希、失败边界
├── export_cpp_reference.py       # 独立参考 → C++ 可读的 index.json + little-endian *.bin
└── generated/                    # 全部由脚本重建（含 .gitignore，不提交二进制）
    ├── deepseek_v41_toy_full.onnx         # 8 层整图（同时导出 stage 边界与 logits）
    ├── deepseek_v41_toy_role0.onnx        # [0,4)：输入 input_ids，输出 h/pre_mix
    ├── deepseek_v41_toy_role1.onnx        # [4,8)：输入 input_ids + h/pre_mix，输出 logits
    ├── tie_probe.onnx                     # 冻结 tie 规则的负例探针（ArgMax select_last_index=0）
    ├── weights.npz                        # 397 个确定性数组（MatMul-ready 朝向，2.5 MB）
    ├── facts.json                         # 调度/state/角色/Engram/token/预期/哈希
    ├── manifest.json                      # 所有生成文件 sha256
    ├── reference.npz                      # 独立参考的逐步张量（833 个数组）
    ├── reference_expected.json            # 参考 token 流 + 每步元数据 + key schema
    ├── cpp_reference/                     # C++ runner 测试消费的参考包
    │   ├── index.json                     # 每 artifact/步的张量名、dtype、shape、
    │   │                                  # offset/sha256、容差、state 有效区规则
    │   └── tensors/<case>/<artifact>/step<k>.bin
    ├── check_report.json                  # check_fixture 的机器可读结论
    ├── check_stdout.txt                   # 最近一次 check_fixture 的完整 stdout
    └── .gitignore                         # 忽略本目录全部生成物
```

ONNX 采用**内嵌 FP32 initializer**（与 `weights.npz` 是同一批确定性数组；二者各自有
sha256）。没有外部权重下载，也没有 `.npy` 大文件散落。

Spec 273 的两 rank 工件复用这套权重和参考。对每种 `tp`、`ep` 或 `tp-ep` 形态，在独立
生成目录运行 `check_fixture.py --parallel <形态> --generated <目录>`，随后运行
`export_catalog.py --generated <目录> --check`。生成的 `catalog-files.json` 记录每个归约
的 ONNX 节点、两 rank 分支和类型化端口。检查程序以独立 NumPy 参考逐 epoch 比较分支部分和
及归约输出，并核对原始权重切片和专家归属。这一批检查执行物理切分源图的完整 ONNX 计算。
`spec273-toy-rank-plan` 原生检查使用 `tp-ep` 夹具。将生成目录放在
`NDNSF_TEST_FIXTURE_ROOT/spec272/generated`，用现有 Waf 测试入口运行该 profile，
验证两 rank 与四 rank 的 CALL 端口、状态归属和归约依赖。

## 3. ONNX I/O 与 state 合同

每个 artifact 都是**整图 stateful**（不是 per-node 子图）：一次 `session.run` 完成一个
epoch/step 的整个角色区间，state 通过显式 typed 输入/输出传递。

命名约定：

| 方向 | 名称 | dtype / shape | 说明 |
| --- | --- | --- | --- |
| 输入 | `<art>.input_ids` | int64 `[1,seq]` | 本步 token；`seq` 为动态维 |
| 输入 | `<art>.epoch_input.h` | float32 `[1,seq,4,64]` | 仅 role1：stage0 的 mHC 交接 |
| 输入 | `<art>.epoch_input.pre_mix` | float32 `[1,seq,4]` | 仅 role1 |
| 输入/输出 | `<art>.layer{i}.window_kv` | float32 `[1,4,16]` | 每层窗环；successor `.next` |
| 输入/输出 | `<art>.layer{i}.window_cursor` | int64 `[1]` | 每层绝对 token 数；图内据此生成位置 |
| 输入/输出 | `<art>.layer{i}.compress_kv` | float32 `[1,M,16]` | Full 层；M = 32/ratio（ratio2 → 16） |
| 输入/输出 | `<art>.layer{i}.index_k` | float32 `[1,M,8]` | Full 层 index K 缓存 |
| 输入/输出 | `<art>.layer{i}.compress_len` | int64 `[1]` | 已提交压缩组数 |
| 输入/输出 | `<art>.layer{i}.kv_state` | float32 `[1,ratio,16]` | ratio2 待闭合尾（仅层 1） |
| 输入/输出 | `<art>.layer{i}.score_state` | float32 `[1,ratio,16]` | ratio2 待闭合尾的 gate 分数（初值 -inf） |
| 输入/输出 | `<art>.engram_tail` | int64 `[1,3]` | 归一化 ID 前缀尾（初值 pad compressed id） |
| 输出 | `<art>.logits` | float32 `[1,seq,64]` | 全位置 logits（含最后一个 prefill query） |
| 输出 | `<art>.epoch_output.h` / `.pre_mix` | float32 | 层 3 之后、层 4 之前的 mHC 交接 |
| 输出 | `<art>.diag.L{i}.*` | 见下 | 逐层覆盖诊断（同时用于 C++ 侧对照） |

逐层诊断输出（`<art>` 为 `full`/`role0`/`role1`）：

- `diag.L{i}.h_out` `[1,seq,4,64]`、`diag.L{i}.pre_mix_out` `[1,seq,4]`：层输出与下一层 pre_mix
- `diag.L{i}.window_pos` int64 `[1,seq,4]`：每 query 的窗内逻辑位置（升序，空位 -1）
- `diag.L{i}.compress_idx` int64 `[1,seq,3]`：压缩位置 top-k（升序，空位 -1，**不含 offset**）
- `diag.L{i}.compress_len` int64 `[1]`
- `diag.L{i}.moe_experts` int64 `[1,seq,2]`、`diag.L{i}.moe_weights` float32 `[1,seq,2]`
- `diag.L4.candidates` bool `[1,seq,32]`：候选块位图（超出可见宽度的列恒 false）
- `diag.L{1,4}.engram_hash` int64 `[1,seq,6]`、`diag.L{1,4}.engram_gate` float32 `[1,seq,4]`
- `diag.L{i}.attn_out`/`attn_o`/`q_rope`/`kv_rope`：注意力子层关键中间量（用于定位跨实现差异）

Successor 约定：每个 state slot 的输出名 = 输入名 + `.next`；`facts.json` 的
`artifacts[art].state_slots[].successor` 给出精确映射，C++ runner 直接据此绑定下一 epoch。

## 4. facts.json schema

顶层键（`schema = ndnsf.spec272.deepseek_v41_toy.facts/1`）：

| 键 | 内容 |
| --- | --- |
| `schema`, `toy_version`, `seed` | 版本与确定性种子 2721017 |
| `source` | 冻结官方快照路径、模型 revision、可用/缺失文件清单 |
| `config` | §1.1 全部维度（机器可读） |
| `layer_schedule` | 每层：kind、compress_ratio、kv_source/index_source/candidate/engram、owns/reuses 布尔 |
| `roles` | role0/role1：layers、artifact、epoch_inputs/outputs、说明 |
| `tokens` | BOS/EOS/PAD、prompt、num_outputs/decode_steps、停止策略、short 用例参数 |
| `engram` | layer_ids、n-gram/heads/head_dim、pad、compressed_vocab_size、`token_map[64]`、`primes[layer][ngram][head]`、`offsets`、`multipliers`、num_embeddings、归一化方式、surface 表 |
| `artifacts` | 每个 artifact：file、layers、has_embed/has_head、engram_layers、role、`state_slots`、`inputs`、`outputs`（name/dtype/shape）、用到的 weight 名 |
| `weights` | 每个数组：shape/dtype/sha256/朝向（397 项） |
| `artifact_digests` | 每个 artifact：`file_sha256` 与 `initializer_sha256` |
| `compare` | 冻结的比对公式、atol/rtol、离散项清单、state 有效区规则、tie 规则 |
| `assumptions` | 见 §9 的冻结假设/未覆盖项 |
| `expected` | main/short 的逐步结构预期（start_pos、input、compress_len、pending ratio2 行数、ring fill、Engram 尾区间、prefill 后 engram tail）、tie probe 输入/期望、参考 token 流来源 |
| `files` | 生成文件 → sha256（与 manifest.json 一致） |

`state_slots[]` 单项字段：`name`、`layer`（Engram 尾为 null）、`kind`、`dtype`、`shape`、
`init`（`zeros` / `neg_inf` / `value`）、`successor`、`compare`（`full` /
`prefix_rows` + cursor / `remainder_rows` + cursor + ratio / `exact`）。

使用方式：C++ 侧按 `artifacts[*].inputs/outputs` 建立 `NativeStateTensorMapping`
（slot → successor），role1 需要额外声明 `EPOCH_INPUT`（h、pre_mix）。本目录只提供夹具与
独立 oracle，不注册 Waf target、不改 `specs/`、不动产品 C++。

## 5. 哈希清单（本轮实测）

生成器与检查脚本都会重算并打印这些值；`manifest.json` 是每次构建的权威记录。
本轮（2026-11-28，本机、上述固定解释器）结果：

| 文件 | sha256 |
| --- | --- |
| `deepseek_v41_toy_full.onnx` | `8bac29021c0ad5b2a5cd7f0c2a3f09f636369a25e5fa8bb91aa42d0310fb532d` |
| `deepseek_v41_toy_role0.onnx` | `e5e7526b3ec447c50646da2f978767e67433402fbf710bf2871e44ef41f88596` |
| `deepseek_v41_toy_role1.onnx` | `a4c0856934e4bcd4ccb00536e18e3685d605380558d26ea9ac8838ed46d3f9b6` |
| `tie_probe.onnx` | `a1e3a6438fbe2ac5fbe3d35b52c539efcc5df88e3496773c509341094c92f8d1` |
| `weights.npz` | `1263872868c5dc8bcdb557dbf8f0854e537e7c12fdf4b9dcd94c078b9ba1b329` |
| `reference.npz` | `0ec5b886a5581d9d6e2197ce614550d141ce6d5ec23a444b6ba45535c04f89d2` |

initializer 聚合摘要（对 sorted `name|dtype|shape|sha256(bytes)` 再哈希）：

| artifact | initializer_sha256 |
| --- | --- |
| full | `bcb8bc8482a9d58847ce51ebe3c5bea66219c0282824e46283e5421f39ac4204` |
| role0 | `c035fb29b523236956f8dd5020f9b78fabb215ba2db3d5ebc124bd6071c58053` |
| role1 | `ca6bdc12ab3ecdace1a70edb0aad8b078126aacd689b74b43536b4797279feba` |

注：`facts.json` 的哈希随文档/字段修订变化，不在此固定；`manifest.json` 记录每轮实际值。
ONNX 字节级哈希依赖 onnx 序列化实现，跨 onnx 版本可能不同；tensor 级语义由
`weights.npz` 的 397 项 sha256 与 initializer 摘要固定。生成器确定性已实测：
同解释器重建 100% 一致（manifest 完全相同）。

## 6. 运行命令

固定解释器 `$PY` =
`/home/tma1/.cache/ndnsf/spec261/integration.bGpgKVHY/assets/yolo-export/bin/python`。

```bash
cd tests/fixtures/spec272

# 全流程：重建 -> 独立参考 -> ORT 逐步比对（默认会重建）
$PY check_fixture.py

# 只重建生成物
$PY generate_deepseek_v41_toy.py

# 只重算独立参考（读 facts.json + weights.npz，不读 ONNX）
$PY eager_reference.py

# 复用已有生成物再比对（快速复跑）
$PY check_fixture.py --no-rebuild

# 只重导 C++ 参考包（check_fixture.py 在 PASS 后会自动执行同一步）
$PY export_cpp_reference.py
```

成功时最后一行是 `RESULT: PASS`，退出码 0，并写
`generated/check_report.json`；失败时打印 `FIRST FAILURE BOUNDARY` 与退出码 1。
完整 stdout 保存在 `generated/check_stdout.txt`（本轮为 PASS 记录）。

`export_catalog.py --check` 同时生成原有未切分与闭合 PP 的 catalog，以及
`generated/cross-group/` 下的 `cut=2` catalog。跨组 PP 部署使用该目录内的 profile。
传入 `--minindn-topology Experiments/Topology/spec270-wired-star.conf` 可生成有线
MiniNDN profile。部署前用 `export_cpp_reference.py --cross-group` 生成跨组参考索引，
它逐 epoch 对照两条请求的八条跨组边界、logits 和各段状态。

### 6.1 C++ whole-region runner 验收（Spec272 T01(c)）

`check_fixture.py` 成功后会把同一份独立参考导出成 C++ 可直接读的
`generated/cpp_reference/`（`index.json` + little-endian、C 连续 `*.bin`，每个 bin 有
sha256；只导出 logits、stage 边界 h/pre_mix、全部 state successor 和期望 token）。
原生测试 `tests/unit-tests/di-deepseek-v41-toy.t.cpp`（suite
`Spec272DeepSeekToy`）经真实路径
`NativeSelectionProjectionV3` → `bindNativeWholeRegionEntry` →
`bindNativeRunnerPreparationContext` → `Factory::create` → `NativeEntryRunner` →
`OnnxRuntimeModelRunner` 加载 `generated/deepseek_v41_toy_{full,role0,role1}.onnx`：

- full：prefill(7 token) + 3 个单 token decode，逐 step 断言 greedy token 精确、
  logits 与 `epoch_output.h/pre_mix` 满足 `atol=rtol=1e-5`、全部 25 个 state successor
  dtype/shape 精确且数值（按 facts 的 state 有效区规则）在容差内；
- role0/role1：role0 的 h/pre_mix 作为 role1 的 epoch_input 跑同一 token 流，逐 step
  与 full 整图一致（同时验证多角色 epoch 接线）；
- 同一 artifact 跑两遍：request-resident 不透明 state handle 路径（流式）验证
  state successor 绑定的运行时命中计数，typed recurrence 路径暴露全部 state 输出用于
  数值比对；两条路径在 logits/边界张量上互相一致；
- 负例：缺 predecessor state 的 decode epoch、role1 缺 epoch_input 均被拒绝且不提交
  state；runner 不校验多 token append（记录为未支持），cursor 越过冻结 32 位置表由
  图内 Gather 拒绝并记录首个失败边界。

构建与运行（`generated/` 不提交，先跑过 `check_fixture.py`）：

```bash
./scripts/build-safe.sh build --targets=spec272-whole-region-stateful
LD_LIBRARY_PATH=$PWD/build ./build/spec272-whole-region-stateful --report_level=short
```

同一二进制同时运行已有的 3 个 `Spec272WholeRegion` 用例。

## 7. 比对合同与判定

冻结在 `facts.json.compare`（同时被 `check_fixture.py` 校验）：

- 浮点：`abs(actual - reference) <= atol + rtol * abs(reference)`，
  `atol = 1e-5`、`rtol = 1e-5`。依据：FP32 有效位 ~1.2e-7，toy 链约 10 层
  GEMM/softmax/Sinkhorn，NumPy 与 ORT Eigen 的求和顺序不同；该预算≈84 ulp（|x|≈1），
  实测最坏绝对误差 2.15e-6，仍留 ~5x 余量。不放宽阈值来求 PASS。
- 离散（必须精确）：greedy token id、window/compress top-k 索引、candidate 位图、
  `compress_len`、`window_cursor`、MoE expert 索引、Engram hash id 与尾状态。
- state 有效区：`window_kv` 只比前 `min(cursor, window)` 行；`kv_state`/`score_state`
  只比前 `total % ratio` 行（官方残留的陈旧槽不进比较，只要求两侧同一个 successor
  语义）；`compress_kv`/`index_k` 全比（顺序 append、零填充）；Engram 尾按 canonical
  规则精确比对。
- tie 规则：所有 top-k 用 `ArgMax(select_last_index=0)` 语义（相等取最小位置），
  由 `tie_probe.onnx` 固定；参考实现用同一冻结规则（rank = #greater + #更早的相等）。
- 每个 case 比对全部 token 与每步所有位置 logits（含最后一个 prefill query）。

## 8. 覆盖范围与本轮实测

已覆盖机制（全部由 ORT↔独立参考逐步比对证明）：

- embedding（Gather）、RMSNorm（含官方 `norm_eps=1e-20`）、RoPE（SWA 用 `rope_theta`，
  压缩层用 `compress_rope_theta`，含 inverse RoPE 去掉 query 旋转）
- attention sink（作为额外零值 logit 的冻结实现）、window ring KV 与**回绕**
- CSA2：Full / Reuse / Reindex 三种角色；Compressor ratio 1 与 ratio 2；
  **pending ratio2 尾跨 decode 步闭合**（prefill 7 token → 3 组 + 1 尾；第一个 decode
  步把 3→4）
- Indexer 两级选择：candidate block（block=2、top=2、位图 + **剪枝**）+ index top-k=3；
  短 prompt 的**零有效压缩历史**空路径
- mHC：`h[1,S,4,64]` 4 路残差、pre_mix 交接、Sinkhorn 双随机系数、`hc_pre`/`hc_post`
- MoE：`sqrtsoftplus`、correction bias 选专家、未加 bias 分数归一化、route_scale、
  top-2 routed + 1 shared expert、SwiGLU clamp
- q LoRA（wq_a→q_norm→wq_b）、o LoRA（分组 block-diagonal wo_a + wo_b）
- Engram：归一化 token 映射（NFKC/NFD/去重音/小写/空白折叠，23 个压缩 ID）、
  2/3/4-gram 滚动 XOR、每层素数桶与 multipliers、每层 hash id、sigmoid 门控、
  尾状态跨 prefill→decode
- 输出：final RMSNorm + 全位置 logits + greedy token
- 两角色切分（[0,4)/[4,8)）的 mHC h/pre_mix 交接：role0+role1 路径与整图路径**逐元素**
  同参考一致；整图额外独立验证全部 8 层

本轮比对规模（`check_report.json`）：

| 项 | 值 |
| --- | --- |
| 比较元素总数 | 131,719 |
| 运行步数 | role0/role1/full 各 7 步（main 4 + short 3），共 21 次 session.run |
| 浮点最大绝对误差 | 2.146e-06（`diag.kv_rope` / `state.window_kv`） |
| 浮点超出 `atol+rtol·|r|` 的元素 | 0（所有 kind 的 max excess < 0） |
| 离散不一致 | 0 |
| token.argmax 复核 | 14 次（2 个带 head 的 artifact × 7 步）全部等于参考 token |
| 负例 | tie 规则典型/全相等用例一致；同形 state 对交换被检出（max diff 0.544） |

主要 kind 的覆盖量（元素）：`diag.h_out` 53248、`state.compress_kv` 10752、
`diag.attn_out`/`attn_o`/`q_rope` 各 13312、`logits` 1664、`state.window_kv` 5632、
`state.index_k` 5376、`diag.candidates` 832、`engram.hash_ids` 312、
`state.kv_state`/`score_state` 128、`state.engram_tail` 63 等；逐层/逐步覆盖表见
`check_fixture.py` 打印的 `coverage by layer` 与 `coverage by step`。

工程量化的关键结构事实（`generated/reference_expected.json` 与证明）：

| case/step | kind | start_pos | 输入 | 下个 token | L1 compress_len（pending 行） | L4 compress_len | ring 有效行 | candidate 每 query 命中数 | Engram 尾 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| main/0 | prefill | 0 | `[0,3,7,11,19,23,5]` | 60 | 3（1） | 7 | 4（回绕） | 2,2,4,4,4,4,3 | `[19,3,5]` |
| main/1 | decode | 7 | `[60]` | 20 | **4（0）** | 8 | 4 | 4 | `[3,5,20]` |
| main/2 | decode | 8 | `[20]` | 30 | 4（1） | 9 | 4 | 3 | `[5,20,20]` |
| main/3 | decode | 9 | `[30]` | 20 | 5（0） | 10 | 4 | 4 | `[20,20,10]` |
| short/0 | prefill | 0 | `[0]` | 47 | 0（1，零有效历史） | 1 | 1 | 1 | `[2,2,0]` |
| short/1 | decode | 1 | `[47]` | 23 | 1（0） | 2 | 2 | 2 | `[2,0,7]` |
| short/2 | decode | 2 | `[23]` | 36 | 1（1） | 3 | 3 | 3 | `[0,7,3]` |

## 9. 未覆盖项与冻结假设（不夸大）

未覆盖 / 留待后续：

1. **C++ whole-region runner 接线**：已由 `di-deepseek-v41-toy.t.cpp` 经真实
   `bindNativeWholeRegionEntry`/`OnnxRuntimeModelRunner` 覆盖（full 整图 + role0/role1
   epoch 交接），Waf target 为 `spec272-whole-region-stateful`。未接入
   `NativeEpochCoordinator`/多 Provider 分布式调度（见第 9 条）。
2. **runtime 负例**：已覆盖缺 predecessor state、role1 缺 epoch_input、多 token append
   （runner 层未支持，记录为未支持）与 cursor 越界（由图内 Gather 拒绝并记录边界）。
   仍未覆盖：非法切分、错 state 形状、owner/epoch 不匹配、取消后迟到发布等 runner/DI
   层验收；本目录只有两个数值负例（tie 规则、同形 state 对交换）。
3. **`kernel.py` 缺失导致的冻结假设**：
   - `sparse_attn` 的 attention sink 体：toy 实现为「每 query/head 追加一个零值 key，
     logit 为该 head 的 learned sink」，softmax 分母含 sink。
   - `hc_split_sinkhorn` 体：toy 冻结为「pre/post = sigmoid(mixes·scale+base)；
     comb = softmax(mixes·scale+base) 后 20 次交替行/列 Sinkhorn 归一化」。
   两处都用 `facts.assumptions` 明确登记；官方源码补齐后应回归核对。
4. **量化**（`act_quant`、`fp8_gemm`、`fp4_gemm`、FP8/FP4 scale 格式）：FP32 toy 不做，
   只保留数学算子链；真实 1017 的 FP8/FP4 阈值需另行从格式推导。
5. **YaRN / rope_scaling**：`original_seq_len=0` 关闭，只验证 plain RoPE 与
   `compress_rope_theta` 两条分支。
6. **vision / image span / Engram DEAD token**：文本-only；官方 image token 的
   n-gram 阻断未建模。
7. **DSpark / MTP draft 层**（官方 40–42 层）与投机解码：不建模。
8. **跨进程/跨机器字节级确定性**：同解释器重建完全一致；ORT 数值在不同 CPU
   ISA/ORT 构建下可能有 1 ulp 级差异，故比对用冻结容差而非 bit-exact。`weights.npz`
   与 ONNX 字节哈希在本机本轮固定，跨 onnx 版本字节哈希可能变化。
9. **多角色真实调度**（Planner/ACK/Selection/NDN 传输/Repo 发布）：本夹具只在同一进程内
   依次执行 role0/role1 的 ONNX session 模拟 epoch 交接，不是 NDNSF 分布式执行证据。

## 10. 与官方源码的对应关系（便于审计）

| toy 片段 | 官方来源 |
| --- | --- |
| embedding、最终 norm、head | `Transformer.forward`（`ParallelEmbedding`/`RMSNorm`/`ParallelHead`） |
| window ring KV、window top-k 位置 | `Attention._window_kv`、`get_window_topk_idxs` |
| Compressor（ratio1/ratio2、ratio2 尾） | `Compressor.forward`（prefill/decode 两分支，提交时序完全一致） |
| 压缩 KV 先建 index K / 后写 RoPE KV | `Attention._compress_kv` + `Indexer.forward`（latent 为 pre-RoPE） |
| Reuse/Reindex、candidate mask | `SharedAttentionRuntime`、`Attention._compress_topk_idxs`、`Indexer`、`select_candidate_blocks` |
| mHC | `Block.hc_mixes/hc_pre/hc_post`、`make_identity_pre_mix` |
| MoE | `Gate.forward`（sqrtsoftplus + bias 选择）、`MoE.forward`、`Expert` swiglu clamp |
| Engram | `EngramLayout.from_args`、`NgramHashState.forward`、`Engram.forward`、`ParallelEngramEmbedding` |
| 两角色交接 | 合同 §2/§3（`h[B,S,4,D]` + `pre_mix[B,S,4]`） |

生成物全部可再生：删除 `generated/` 后重跑 `check_fixture.py` 即重建（约数秒）。
