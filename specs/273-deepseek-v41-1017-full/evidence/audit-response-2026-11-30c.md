# 审计回应 AUD-8476ce3e-0aa5-45aa-b23d-d272f15bd6b4（2026-11-30）

## 已接受并修入代码

| 审计项 | 修复 | 定向证据 |
| --- | --- | --- |
| #1 rank 投影无法通过 step 校验 | SUM 输入改为每 rank 唯一 `slotId=<partial>.<rank>`（producerSlotId 仍为 partial）；partial 与最终输出要求**不同名**；构造后对每个 step 调 `validate()` | `spec273-deepseek-parallel-catalog` 6/6、95 断言 |
| #3 FP4 权重尺度轴用错（应为 1×32） | FP8 保持 32×32 共享；FP4 恢复为 `[K/32,N]` 逐列、索引 `block*N+n`；新增“相同权重不同列尺度 → 输出按列缩放”的区分用例 | `spec273-quant-reference` 8/8、230 断言 |
| #4 CUDA 准入信任外来映射/SM | 观测 op 必须与已声明 ABI 的 `opType` **完全一致**（`KERNEL_ABI_OPTYPE_MISMATCH`）；新增 `deviceSm`，必须同时属于安装架构与期望架构（`_DEVICE_SM_MISSING`/`_DEVICE_SM_MISMATCH`） | `spec273-kernel-abi` 6/6、85 断言 |
| #5 oracle 对缺失数据假通过 | 双边空 logits 失败；`requiredStateSlices` 在参考/候选双方每轮必须存在；`maxRounds` 非零时参考轮数必须相等；非有限容差（policy 与 manifest）拒绝 | `spec273-oracle-compare` 5/5、49 断言 |
| #6 复制的 TP 切片 `byteRanges` 为空 | 复制张量现在也填唯一 `byteRanges={{0,bytes}}`，与分片张量统一入口语义 | `spec273-deepseek-tp-slices` 11/11、788 断言 |
| #6 容量判定允许 count>0/bytes=0 | `hostTableCount`/`hostTableBytes` 必须同为零或同为非零，否则 `CAPACITY_HOST_TABLE_INVALID` | `spec273-node-capacity` 2/2、16 断言 |
| #7 build 失败后仍跑旧二进制 | 本轮所有命令在 build!=0 时不执行测试；曾因 oracle 目标未重建出现旧二进制不一致，重建后为 5/5、49 断言，已记录 | 上述命令 |

## 接受但未完成（明确保留）

| 审计项 | 现状与下一步 |
| --- | --- |
| #1 生产入口/CUDA 归约 | rank 投影仍未被 `buildDeepSeekV41CatalogLayout` 采用，catalog 继续 degree>1 fail-closed；SUM 走宿主归约不满足 C12。需在真实 catalog 入口生成/封存 degree-2 计划并走 CUDA 归约 |
| #2 C11 正常入口/逐对象授权 | User 发布仍 `nativePublishStoredPreparedModel`，重开仍要求 `catalog-*`/`business-root`，Selection/Provider 仍 V1；meta loader 未读 marker 内容对账 `modelDigest`；读集测试直接传 part handle。需沿 Requester→Provider→Repo 真实路径验证精确读集与缺 part 具体错误 |
| #4 实际 CUDA 装载 | 准入函数尚未接入 ORT session；无真实安装库/设备 SM/缺库实验（D4 工具链门） |
| #6 host 映射 inode/并发、C14 期望输入提交 | registry 未绑定同一 fd inode/范围、无并发锁；gate 未接 coordinator 的“全部声明输入已消费才 commit”。cut24/37 需 coordinator 级验证；首选 cut20 可先走闭合路径 |
| #5 multiturn-oracle 接入 | 未复用真实 capture 数据；仅比较器与冻结 manifest 层就绪 |

## 边界

本轮仍无 Tiger 安装 SIF 装载、真实 Repo 重启、CUDA 执行、官方逐轮参考或全量冷暖证据；Tiger 仅作只读队列/资产查询，未启动新作业。上述缺口保持未验证。

## 追加修复（AUD-8476ce3e #6，2026-11-30）

- **host 映射绑定同一 fd/inode**：`acquire` 现在只打开一次 fd，用 `fstat`+`pread` 计算 digest 后
  同一 fd `mmap`；映射记录 `(st_dev, st_ino)`；同一 `(moduleId,tableDigest)` 若路径已指向另一 inode
  则拒绝（`module path now names another inode ...`），不再把替换文件当作同一表共享；注册表加互斥锁。
  证据：`spec273-host-module` **5/5、84 断言**（含替换 inode 拒绝与 drain 后重新映射）。
- **C14 commit 要求声明输入已消费**：新增 `expect(epoch, keys)`；commit 前每个声明输入必须已发布且已消费
  （`COMMIT_REQUIRES_CONSUMED`）；空/重复期望、对已提交 epoch 的期望均拒绝。
  证据：`spec273-deepseek-carried-state` **11/11、79 断言**。
- 仍缺：coordinator 级接线（cut24/37）、host 映射的 CUDA drain 释放顺序、deployment preflight 接入。

## 追加修复（AUD-8476ce3e #2 局部，2026-11-30）

- **meta 重开对账**：`nativeOpenStoredModelMetadata` 现在读取认证 meta catalog，强制
  `manifest.modelDigest == catalog.modelDigest()` 与 catalog root == handle root；新增字段
  `modelDigest/rootName/rootWireDigest`。证据：`spec273-multi-publication` **25/25、166 断言**，
  含人工构造 modelDigest 冲突的 meta publication 被拒绝。
- 仍缺：正常 Requester 发布/重开入口、Selection/Provider 授权链、真实 Repo 重启读集。

## 追加修复（AUD-8476ce3e #6 保留/清理，2026-11-30）

- C14 gate 新增 `releaseThrough(epoch)`：只释放已提交 epoch，保持有界保留；释放后旧 epoch 为 LATE，
  未提交/倒退释放拒绝。证据：`spec273-deepseek-carried-state` **12/12、87 断言**。
- 仍缺：coordinator 级接入与撤销后资源清理顺序。
