# Wan2.2 5B int8：单请求去噪循环（in-request denoise loop）

本记录只覆盖一件事：**把 30 步采样的 60 次 DiT 前向从 60 个请求收敛到 1 个
请求内部**，并记录实测数据与当前缺陷。NDNSF-DI 原生路径，prepare-cache
（source-cache）传输，不启用 Repo。

## 结论（tl;dr）

- 单请求链路已跑通：一次 `denoise/all` 请求内完成 `iteration=1..30`，
  `LOOP_DONE iterations=30 total_ms=269262 avg_step_ms=8975`。
- 一个视频共 4 次 service 请求：`text/positive`、`text/negative`、
  `denoise/all`（唯一一次采样请求）、`decode`。
- **已通过等价性**：与 epoch 路径（30 步、同参数、同模型）逐像素比较，
  19,070,976 字节中仅 560 字节相差 1 LSB（`mean_abs=2.9e-5`），属于 RGB8
  舍入，单请求与 63 请求结果在数值上一致。
- 修复方式：请求 payload 额外携带 `context-negative`，Provider 的入口
  runner 把请求级张量透传给子 runner，循环 runner 按张量名在已准入
  bundle 中查找，正/负分支分别绑定到 DiT 的 `context` 输入。不需要修改
  sealed step 模板，因此没有重新准备 catalog。

## 复现命令

```bash
# 1. 量化 checkpoint 的 catalog 打上 denoise_loop 标记（一次性）
python3 Experiments/prepare-wan22-checkpoint-request.py --denoise-loop ...

# 2. 由同一 workload 生成部署；脚本把 loop 参数与 single_request 一起封印
python3 tests/minindn/prepare-wan-video-run.py ... \
        --local-model-cache ...

# 3. 启动（不需要任何 NDNSF_DI_WAN_DENOISE_LOOP 环境变量）
sudo ndnsf-di cluster up --config <root>/deployment.json --timeout 21600 --debug
```

部署参数（`provider-1`，角色 `/dit/single`）：

```json
"wan-denoise-loop": "{\"guidance\": 5.0, \"shift\": 5.0, \"steps\": 30}"
```

requester 侧由同一 workload 写入 `wan_generation.single_request = true`，
因此 requester 与 Provider 不可能对「是否循环」产生分歧；loop 参数是
deployment 配置身份的一部分，而不是不可审计的进程环境变量。

## 实测数据

机器：RTX 2080 Ti 22 GB（22528 MiB），sm_75，CUDA 12 运行库；Ubuntu 22.04。
模型：DiT W8 int8（FFN-only，12.11 GB）、UMT5 W8 int8（CPU）、VAE F32。
布局：`provider-0`（UMT5，CPU）/`provider-1`（DiT+VAE，`cuda:0`）。
工作负载：latent `[48,25,16,16]`、97 帧 256×256、24 fps、guidance 5.0、
shift 5.0、seed 0、30 步。

| 指标 | 30 步单请求（CFG 修复后） | 30 步单请求（CFG 缺失） | epoch 路径（历史） |
| --- | --- | --- | --- |
| DiT 采样请求数 | **1** | **1** | 60 |
| 采样迭代 | 30（`1..30`） | 30（`1..30`） | 30 步 × 2 分支 |
| 视频总请求数 | 4 | 4 | 63 |
| 纯采样（`LOOP_DONE`） | 311.96 s | 269.26 s | — |
| 每步（2 次前向 + uniPC） | 10.40 s | 8.98 s | — |
| 整轮 requester 墙钟 | 1438.2 s（24.0 min） | 1419.4 s（23.6 min） | 59 min |
| GPU 峰值 | 20130 MiB | 20130 MiB | 20100 MiB |
| 与 epoch 路径 `mean_abs` | **2.9e-5** | 27.95 | 基线 |

产出：

- `frames.rgb24` 19,070,976 B = 97×256×256×3；
  `digest=sha256:128980c30e510b7e6e72aa748db1ffa43bb0786537cf47ce543d4550032f7311`；
  `initial_latent_digest=sha256:0fa1336e...`（与 epoch 路径一致，同一初始噪声）。
- 预览：`/home/featurize/wan-assets/out/wan22-5b-int8-single-30step.mp4`
  （H.264，4.04 s，97 帧，256×256，24 fps，可正常解码）。

请求回执（manifest.children）：

| phase | request id 后缀 |
| --- | --- |
| text/positive | `...-1` |
| text/negative | `...-2` |
| denoise/all | `...-3` |
| decode | `...-4` |

## 已修复的缺陷（本轮）

1. **循环从未激活**：装饰器按 `"/dit/"` 子串匹配角色，而 Provider 侧 ONNX
   runner 的 role 是 `dit/full/rank-0`（无前导斜杠）。改为按首段匹配。
2. **输入端口读错**：`NativeEntryRunner` 传给子 runner 的是 `inputsByScope`
   （图输入名），包装层只读 `stepInputsBySlot`，导致
   `Wan denoise loop has no latent input`。改为两者都读，并按图输入名回填。
3. **输出端口读错**：包装层固定返回 `latent`，而 sealed step 的输出槽是
   `prediction`。改为沿用子 runner 的唯一输出端口。
4. **timestep bundle 编码错误**：用空 Float32 view 承载 Int64 标量，触发
   `tensor payload size does not match dtype and shape`。
5. **循环参数来源**：从 `NDNSF_DI_WAN_DENOISE_LOOP` 环境变量迁到
   `provider.parameters.wan-denoise-loop`（部署身份内），requester 用
   `wan_generation.single_request`；`cluster.py` 的环境变量放行已删除。

## 合并到最新 Experimental

本机工作已 rebase 到 `origin/Experimental`（`4a32b73c`，181 个新提交）之上，
提交 `Support quantized Wan checkpoints and a bounded in-request denoise loop`。

远端 `2eed5e54` 已把 `wan-checkpoint` 改成 F16/BF16 加宽架构（`StorageWidth`
+ `TensorExtent`，按需把 half 加宽成 FP32 虚拟坐标），与本地 int8 改动同函数
冲突。合并策略是**叠加而非二选一**：保留远端的加宽架构，新增
`StorageWidth::INT8`（1 字节、不加宽、虚拟区间等于原始区间），`.scale`
张量仍单独存放并在 lowering 中做 DequantizeLinear；`addSlice` 按暴露的
dtype 取 1 或 4 字节。其余 9 个重叠文件由 git 自动合并，构建与端到端运行
验证通过。

## 未解决（下一轮）

- 量化脚本（int8/MatMulNBits）目前在 `/tmp`，宿主重启后已丢失，需要重建
  并纳入 `Experiments/`。
- Q4 MatMulNBits、one-provider / PP / TP 布局、MiniNDN 多节点测量仍待做。
