# Spec 273 · T40b ORT custom op 首次通过（2026-11-30）

## 1. 结果

`ndnsf.deepseek::EngramGather` 作为 ORT custom op 在 candidate SIF 内加载并执行成功：

```
ORT_CUSTOM_OP_PROBE elements=24576 mismatches=0 outputs=1
```

- inputs：`indices` int64[4,24]、`table` uint8[2112]（8 行 ×264 编码字节）；
- output：bf16[4,24,256] = 24,576 个值，与 host E4M3/UE8M0 参考 0 失配；
- custom op 库导出 `RegisterCustomOps`（`nm -D` 确认），domain `ndnsf.deepseek`、execution provider CPU。

## 2. 工件

| 项 | 值 |
| --- | --- |
| 运行环境 | candidate SIF `candidate-spec272-56c85533-seal34b3ec22.sif`，ORT 1.31.1（`/opt/onnxruntime`） |
| custom op 源 | `Experiments/probes/spec273-ort/engram_gather_custom_op.cc` |
| probe 源 | `Experiments/probes/spec273-ort/ort_custom_op_probe.cc` |
| libengram_gather_op.so | sha256 `a700f21ec3f631c8a5c0df0ef6c8bff05eab69208216f77cb53eb908aa025922` |
| ort-custom-op-probe | sha256 `378f936a3d0e1f0cd28c8a1d408322d6c9e4f4420b876c3f5a79f2da4ff00fec` |
| engram_gather.onnx | sha256 `b87e11d6fc8a26e27b6b438b0e3c096d4e835130c627281ceea1f02925482da3`（207B） |
| 保留位置 | `/project/tma1/ndnsf-di/cuda/ort-probe/` |

## 3. 关键修正

首轮 Session 构造 segfault 的原因：在 `RegisterCustomOps` 中把 host 传入的
`OrtSessionOptions*` 包进**拥有所有权**的 `Ort::SessionOptions` 包装器，函数返回时 wrapper
析构并释放 host options，ORT 随后使用已释放内存。改为直接调用 C API
`Ort::GetApi().AddCustomOpDomain(options, domain)` 后 session/run 正常。
用最小 `Copy` op 与 identity 模型先隔离验证了注册机制，再接入 EngramGather。

## 4. 边界

- 这是 **CPU** custom op；CUDA EP 版本尚未接入（需要 candidate SIF + GPU 节点）；
- 未接入 NDNSF `OnnxRuntimeModelRunner` 的 session 创建与 kernel admission 链；
- 未使用真实 DeepSeek 1017 权重/203GB 表；未测性能；
- ONNX 模型由本地生成器链接 `build/libndnsf-distributed-inference.so` 产生
  （standalone `libonnx_proto.a` 链接在 protobuf 静态初始化阶段崩溃）。

## 5. 产品 runner 接线（2026-11-30 同轮）

- `NativeModelRunnerSpec` 新增 `customOpsLibraryPath` 与 `requiredCustomOpDomains`；
- `nativeRunnerCustomOpsLibrary(spec)`：显式路径优先、否则 `NDNSF_DI_CUSTOM_OPS_LIBRARY`；路径必须存在，
  否则 `DI_RUNNER_CUSTOM_OP_LIBRARY_INVALID`；要求 custom domain 但无库时
  `DI_RUNNER_CUSTOM_OP_LIBRARY_REQUIRED`，在 session 创建前 fail-closed；
- `OnnxRuntimeModelRunner` 的 `makeSessionOptions` 在创建 ORT session 前调用
  `RegisterCustomOpsLibrary`（C15 要求）；
- 单测：`spec273-kernel-abi` **7 用例/92 断言**（无库无域、要求域但无库、路径不存在、显式路径、环境变量路径）；
  `spec273` profile **140/140**。

边界：尚未把 catalog `kernel_abi` 自动映射到 `requiredCustomOpDomains`（Provider 侧接线），CUDA EP 版本未接。

## 6. kernel ABI → 自定义 domain 映射（2026-11-30 同轮）

`nativeRequiredCustomOpDomains(abis)`：从 sealed kernel ABI 表的 `domain::op` opType 提取排序去重的
custom ONNX domain 集合；空表返回空；opType 非 `domain::op` 即拒绝。测试：`spec273-kernel-abi`
**8 用例/101 断言**（FP8/FP4/Engram 同域去重、空表、畸形 opType、两个域排序）；`spec273` profile **141/141**。

## 7. 产品 Waf 目标与候选 SIF 装载（2026-11-30 同轮）

- 新增产品源 `NDNSF-DistributedInference/cpp/adapters/deepseek/ort/engram-gather-custom-op.cc`；
- Waf 新目标 `ndnsf-deepseek-custom-ops`（`HAVE_ONNXRUNTIME_CPP` 时构建，安装到 `${LIBDIR}`）：
  `build/libndnsf-deepseek-custom-ops.so` 构建成功（64,864B），`nm -D` 导出 `RegisterCustomOps`；
- 用 candidate SIF（ORT 1.31）加载该产品库运行 EngramGather：
  `ORT_CUSTOM_OP_PROBE elements=24576 mismatches=0 outputs=1`；
- 产品库 sha256 `6bc789c28cedeef438fb003d8e27b9c86fc4d11777db7f4156445c4c5fc50263`
  （本地 Waf 构建，ORT 1.26 headers；在 ORT 1.31 运行时向后兼容装载成功）。

边界：CUDA 变体仍只由实验探针构建（Waf 未接 nvcc）；产品 runner 的自动库路径注入仍由调用方/环境提供。

## 8. kernel ABI → runner spec 自动附加（2026-11-30 同轮）

`nativeAttachKernelAbiCustomOps(spec, abis)`：把 sealed kernel ABI 的 custom domains 写入
`NativeModelRunnerSpec.requiredCustomOpDomains`（库路径留空，由 session 创建时从
`NDNSF_DI_CUSTOM_OPS_LIBRARY`/显式值解析）；空表不附加；畸形 opType 抛错且不修改 spec。
测试：`spec273-kernel-abi` **9 用例/107 断言**；`spec273` profile **142/142**。

仍缺：Provider 侧在构造 runner spec 时调用该 helper（catalog/plan 的 kernel ABI 到达 Provider 的路径）。

## 9. catalog kernel_abi → 执行角色 → runner spec 接线（AUD-21f1b3fa #4，2026-11-30）

- `NativeSplitCandidate.customOpDomains` 由 catalog 的 sealed `kernel_abi` 经
  `nativeRequiredCustomOpDomains` 填充（仅 DeepSeek 路由）；
- `NativeSelectionRoleV3.customOpDomains` 新增，由 role preparer 从 candidate 复制；
  该字段只在非空时编码进 role JSON（旧 role wire/digest 不变），Provider 解码后由 assembler 的两个
  `NativeModelRunnerSpec` 构造点写入 `requiredCustomOpDomains`；runner 在 session 创建前按策略要求
  custom-op 库（缺库 fail-closed 已实现）；
- 回归：`spec272-deepseek-*`（211/1769/3629/2447/155）、`model-contracts` 184/185（唯一失败为既有
  env-gated `NDNSF_SPEC190_*` 用例）、`spec242-hybrid-cut-tests` 63/63、`spec273` roster 143/143。

**仍缺**：没有带 `kernel_abi` 的量化 catalog 夹具来端到端验证 catalog→role→Provider→session；库 digest/算子/
设备与 sealed ABI 的绑定仍未校验；CUDA custom-op 变体未进 Waf。

## 10. role V3 wire codec（custom_op_domains）（2026-11-30 同轮）

新增公开 codec：`nativeSelectionRoleV3ToJson` / `nativeSelectionRoleV3FromJson(selectedRole)`：
- role JSON 只有 `customOpDomains` 非空时才写 `custom_op_domains`（旧 role wire 不变）；
- 编码拒绝空/重复 domain；解码后再次拒绝空/重复 domain，并要求 role 本身能通过 V3 完整性校验。
测试：`spec273-kernel-abi` **10 用例/111 断言**（含 legacy 无字段、编码负例）；`spec273` roster 143/143。

解码的完整 role roundtrip 仍需要真实 assembly identity 夹具，未在单测中伪造通过；Provider 端 decode 由既有 selection 路径使用。

## 11. 真实组件 catalog → 角色 wire 的 custom_op_domains 端到端（2026-11-30）

在真实 1017 cut1 组件的 `catalog-full.json`（fp32、单 pipeline 角色）上复用
`NativeFilesystemSourceProvider` 打开 graph+12GB initializer sidecar，并给 catalog 追加
8 项完整 `kernel_abi`（FP8/FP4 GEMM、MoE experts/routing、Sinkhorn、SWA sink、EngramGather、ActQuant），
用 `NativeRequestCatalog::load` 加载：

```
LOADED kernelAbi=8 candidates=1
CANDIDATE_DOMAINS=1 ndnsf.deepseek
ROLE_DOMAINS [/deepseek/spec272/realcomp/pipeline/full ndnsf.deepseek]
prepared role JSON: "custom_op_domains":["ndnsf.deepseek"]
```

- 修复：`NativeSplitCandidate.customOpDomains` 赋值原先使用已被 move 的局部 `kernelAbi`，改为
  `result.kernelAbi`；修复后 candidate/role/prepared role JSON 都携带 `ndnsf.deepseek`；
- 这是 catalog→candidate→role wire 的真实资产证据；Provider 端 decode→assembler→runner spec 的赋值由
  `t40b` §9/§10 的代码路径与 role codec 单测覆盖，但未运行真实 Provider session；
- 探针：`Experiments/probes/spec273-component/catalog_probe.cc`（需把 graph/weights 放进
  `payloads/sha256/xx/<digest>` 缓存布局，并向 catalog source 加 `initializer_digest/bytes`）；
- 边界：descriptor 仍为 fp32（`NativeModelDescriptor` 不承认 fp8 subtype），kernel_abi 是附加绑定；
  8 项 ABI 为探针构造，非官方发布表。

## 11b. 真实 prepared role 的独立 decode 边界（2026-11-30）

从真实组件 catalog 得到的 prepared role JSON（含 `"custom_op_domains":["ndnsf.deepseek"]`）直接调用
`nativeSelectionRoleV3FromJson` 时，即使 selectedRole 与 role 一致，仍被既有 V3 校验
`V3 Selection projection contains an incomplete local role` 拒绝。原因是 prepared role 是未绑定
Provider/assignment 的本地角色片段，完整校验需要 Selection projection 上下文（provider ownership 等），
并非 codec 丢失域字段；role JSON 中的 `custom_op_domains` 已确认存在。

因此：catalog→candidate→role wire 的域传播有真实资产证据；Provider 侧 decode 由既有完整 projection
路径负责，独立 decode 不作为通过证据记录。

## 12. 库 digest 与算子名绑定（AUD-21f1b3fa #4，2026-11-30）

- `NativeModelRunnerSpec` 新增 `customOpsLibraryDigest` 与 `requiredCustomOpTypes`；
- `nativeRunnerCustomOpsLibrary` 在装载前读取库文件（≤256MiB）比对 SHA256，不匹配报
  `DI_RUNNER_CUSTOM_OP_LIBRARY_DIGEST`；缺失/不可读/超限仍报 `..._INVALID`；
- `nativeAttachKernelAbiCustomOps` 同时把 sealed ABI 的 opType 去重排序写入 `requiredCustomOpTypes`；
- 测试：`spec273-kernel-abi` **11 用例/120 断言**（正确 digest 通过、错误 digest 拒绝、opType 集合）。
- 边界：catalog/assembler 还没有把库 digest 传入 spec（ABI 表本身无库 digest 字段），设备/EP 绑定
  也未校验；目前是 Provider 可用的 fail-closed 校验能力。

## 13. 算子名也触发库 fail-closed；EP/设备边界已有覆盖（2026-11-30）

- `nativeRunnerCustomOpsLibrary` 现在同时要求：只要 spec 声明了 `requiredCustomOpDomains` **或**
  `requiredCustomOpTypes`，就必须有显式/环境提供的库，否则
  `DI_RUNNER_CUSTOM_OP_LIBRARY_REQUIRED`（此前只检查 domains）；
- 测试：`spec273-kernel-abi` 11 用例/121 断言；`spec273` roster 145/145；
- EP/设备绑定不是缺口：ORT runner 对 `backend=onnxruntime-cuda` 已有 fail-closed
  `required ONNX Runtime CUDAExecutionProvider is unavailable; CPU fallback is disabled`，
  既有 `tests/container/fixtures/backend-evidence-baseline.json`（fallbackDisabledError）与
  `tests/integration-tests/wan-checkpoint-oracle.t.cpp` 记录该语义；本轮未重复运行这些基线。
- 仍缺：Provider 把 sealed ABI 的库 digest 实际填入 spec（当前 ABI 表无库 digest 字段），以及真实
  Provider session 验证。

## 14. C15 执行前覆盖门（`nativeAuditKernelCoverage`，2026-11-30）

新增产品 API（`adapters/deepseek/deepseek-v41-kernel-coverage.*`）：
- 输入 sealed 图每个节点的 opType、sealed kernel ABI、所选 CUDA EP 内建算子集、显式整数例外 allowlist；
- 每个节点分类为 `CUDA_BUILTIN` / `CUSTOM_OP` / `INTEGER_EXCEPTION` / `UNCOVERED`；
- 未覆盖节点抛 `DI_QUANT_KERNEL_UNCOVERED_NODE`（附算子清单）；空图、重复例外、非法 ABI 表均 fail-closed；
- 返回各类计数与例外节点数，可直接写入覆盖审计 evidence。

测试：`spec273-kernel-abi` **12 用例/132 断言**（分类计数、未覆盖、空图、重复例外、非法 ABI）。
`spec273` roster 待下轮随其他改动一并跑。

边界：尚未接入 assembler/Provider 的首次 run 前门（需要从 sealed 图 node list 构造 request），也未在真实图/GPU
执行上产出覆盖表；内置算子集目前由调用方提供。

## 15. 真实组件图的覆盖清点（2026-11-30）

用 `nativeAuditKernelCoverage` 对官方 1017 cut1 组件 graph（768 nodes）分类；`builtinOps` 由调用方声明为
观测到的标准 ONNX 算子集合（**不是**从 ORT CUDA EP 测得的覆盖表），sealed ABI 用 8 项探针表，无整数例外：

```
{"schema":"ndnsf-spec273-kernel-coverage/1","nodes":768,
 "standardOps":{"Add":112,"ArgMax":6,"BitwiseAnd":3,"Cast":27,"Clip":4,"Concat":80,
 "Div":84,"Einsum":6,"Equal":6,"Exp":2,"Expand":4,"Gather":25,"GatherElements":6,
 "Identity":10,"Less":1,"LessOrEqual":1,"MatMul":11,"Max":2,"Min":1,"Mod":3,"Mul":54,
 "Neg":3,"Range":2,"Reciprocal":7,"ReduceMean":7,"ReduceSum":85,"Reshape":93,
 "ScatterND":2,"Shape":5,"Sigmoid":4,"Slice":31,"Softmax":3,"Softplus":1,"Sqrt":8,
 "Squeeze":6,"Sub":6,"Tile":1,"Unsqueeze":48,"Where":8},
 "customOps":{},"cudaBuiltinNodes":768,"customOpNodes":0,
 "exceptionNodes":0,"uncoveredNodes":0}
```

- 该组件为 fp32 图，无 custom domain 节点；覆盖门在声明 builtin 集合下分类 768/768；
- 这是**节点/算子清点**证据，不是 ORT CUDA EP 实际覆盖测量；真实量化图（FP8/FP4 custom op）与实测覆盖
  需要官方量化资产或完整模型。
- 探针：`Experiments/probes/spec273-component/component_probe.cc --coverage <graph>`。

## 16. 产品 CUDA custom-op 库（C13/C15），产品源调用产品 kernel ABI（2026-11-30）

迁移为产品源（删除实验里重复数学的 wrapper）：
- `adapters/deepseek/cuda/ort/engram-gather-cuda-custom-op.cu`：`EngramGather`，调用
  `ndnsf_deepseek_engram_gather_cuda`；
- `adapters/deepseek/cuda/ort/deepseek-quant-cuda-custom-ops.cu`：`FP8Gemm`/`FP4Gemm`，调用
  `ndnsf_deepseek_fp8_gemm_cuda` / `ndnsf_deepseek_fp4_gemm_cuda`；
- 两者均为 `Ort::CustomOpBase` 薄包装，使用 `CUDAExecutionProvider` 与 ORT compute stream，不含第二份数学。

构建：nvcc 12.4（glibc 2.31 u20 devel SIF），CUDA arch sm_89，链接产品
`deepseek-v41-cuda-kernels.cu` 与从 candidate SIF 暂存的 ORT 1.31 头/库（Waf 目前不配置 nvcc，属已知边界）。

GPU 实测（itiger06 RTX 6000 Ada，driver 560.28.03，candidate SIF）：
```
ORT_FP8_GEMM_CUDA_PROBE elements=256 mismatches=0
fp8_rc=0
ORT_FP4_GEMM_CUDA_PROBE elements=256 mismatches=0
fp4_rc=0
ORT_CUDA_CUSTOM_OP_PROBE elements=24576 mismatches=0 outputs=1
rc=0
```
库 sha256：quant `83c7c3a7783b8b1630fc2d71cf84ca7f6f0b15e680a819ace16ce892ad465498`，
Engram `cf2f8c200e364940cf43f1c53dbeb7f774049d5a52bdd076020e85ece2552a3c`。

边界：模型为探针生成的 M=4/N=64/K=64 与 4×24/8 行合成输入，不是官方权重；Waf 尚未注册 CUDA 目标；
runner 自动注入路径仍需 Provider 侧接线。
