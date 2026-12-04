# Spec 273 · 资源未准入冻结（2026-11-30）

## 1. 资源快照（用户 2026-11-30 提供）

| 节点 | GPU | 已分配 | 空闲 |
| --- | --- | --- | --- |
| itiger01 | 8×H100 80G | 8/8 | 0 |
| itiger02 | 8×RTX6000 48G | 8/8 | 0 |
| itiger03 | 8×RTX6000 | 6/8 | **2** |
| itiger04 | 8×RTX6000 | 8/8 | 0 |
| itiger05 | 8×RTX6000 | 8/8 | 0 |
| itiger06 | 8×RTX6000 | 5/8 | **3** |

全群无 8 卡空整节点；短 GPU 探针（1 卡 3 分钟）仍可运行。

## 2. 资产缺口

- 本机/Tiger `/project/tma1` 无官方冻结 DeepSeek-V4.1-1017 全量权重（约 510 GB）与真实 203 GB Engram 表；
- 本机只有 Spec 272 缓存的 **11.86 GB cut1 组件**（stage0+output projection），可做真实数据组件证据，不能替代全模型；
- 因此 T41/T43、T23b（真实图改写）、T30b（真实两 epoch 全模型循环）、T42（真实 capture）以及 T20c 全模型 per-rank 工件均缺输入资产；
- Tiger 用户 cage 配额接近上限（多次 `Disk quota exceeded`），大文件/模型暂存不可行。

## 3. 已站住的组件级结论（详见各回执）

- 真实 11.86 GB 组件：两 part C11 发布 + 中断续跑 + 密封 handle 重开 + 冷/暖读 0 失配（本地 disk store）；
- 真实张量两 rank 物化逐字节一致；字节对齐 dtype + FP4/INT4 nibble 重打包 + scale 块对齐；
- CUDA 产品 custom-op 库（Engram/FP8/FP4）在 RTX 6000 Ada 上 GPU 0 失配；decode 形状 60.4/220.3 GFLOPS（空闲降频）；
- TP 列/行并行、BF16 归约、indexer、MoE partial-sum 合成探针 0 失配；
- C14 闸门/两 epoch 槽载体、oracle 比较器、C15 覆盖门/库 digest fail-closed 有单元/组件测试。

## 4. 冻结决定

- **T41/T43 冻结为“资源未准入”**：不再为等 8 卡窗口反复重试；保留已验证组件与候选构建信息，待整节点窗口或 4+4 RTX6000 几何获批后执行一次冷/暖全模型运行；
- 优先推荐的后续几何：**4+4 RTX6000（48 GB/卡）**，stage0≈37.5 GB/rank、stage1≈39.3 GB/rank，节点池更大；
- 不再新增组件切片；剩余可做项必须能直接服务 T41 或提高失败边界可诊断性，并优先复用现有资产。

## 5. 已知非本次改动引入的失败

`repo-persistent-api` 的 `PersistentApiSelectsProvidersAndCountsOnlyDurableReceipts`（line 6059）在整机负载下
重复出现抑制 STATUS 请求得到 `repo-request-timeout` 而非预期的 `repo-ack-authentication-failed`（546/547 断言）；
该用例与 273 改动无调用关系，记录为环境/时序边界，未改断言或放宽判据。
