# 审计回应 AUD-559c5a07-d990-45e7-8f3b-45bf5dd9313e（2026-11-30）

## 接受并已修入本轮

| 审计项 | 修复 | 证据 |
| --- | --- | --- |
| #1 续跑可提交无法读重量的 meta；同长度错 key 被接受；格式错误延迟到 meta 后 | 续跑在任何新发布/meta 之前做预检：所有已记录 part 必须提供保留的私有 handle，否则 `RESUME_HANDLE_REQUIRED`；每个 resumed handle 先 `validate()`、与 journal record 的 root/digest 对账，并**实际打开该 part 的一个封存对象**验证 key，失败即 `PART_HANDLE`；parts 表在 meta 发布前完成构造/校验 | `spec273-multi-publication` 30/30、**221 断言**（无 handle/错 digest/同长度错 key 均在新写前拒绝） |
| #1 返回 parts.empty() 的 handle | 现在缺少任一 part handle 时在 meta 发布前 fail-closed，不再提交不可读 meta | 同上 |
| #2 自定义赋值漏掉 `parts` | 复制赋值（copy-and-move）与 move 赋值都移动 `parts`；`NativeStoredModelPartReference` 析构清 wipe part key | `spec273-multi-publication` 新增 copy/move parts 保留断言 |
| #5 T42 可接受等长异形状态 | capture v2 暴露 `stateShapes`；policy 增加 `referenceStateShapes/candidateStateShapes`，两者都存在时要求**完整维度相等**（`[2,2] != [4]`）；shape 元素数乘法加 uint64 溢出检查 | `spec273-oracle-compare` 7/7、**77 断言** |

## 接受但未完成（明确保留）

| 审计项 | 现状 |
| --- | --- |
| #1 meta 发布仍无 preparationState checkpoint；中断点在 record 之前重试会生成新 key，无法保证同名包复用原密文 | 未修；需要把 part checkpoint/handle 持久化到受保护 preparation journal 后重试复用 |
| #2 Requester/Provider 正常入口 | `stored` 的 `loadedHandle` 赋值已修 parts，但 Runtime 单发布 reader 仍要求 `catalog-*`/`business-root`，V1 索引/Provider 导入未切 V2；安装头 C++ 符号变化需按安装候选核对 |
| #3 默认 segment manifest 未进入发布路径 | 未修。当前 `commitPacketGroup` 仍只记录 transport 决策并走 legacy `publishData`；实际接入需 Core writer 侧 manifest 准备 API + stored-model 命名迁移（`publishPreparedManifest` + compact INSERT），本轮未做，不声称默认 manifest 已生效 |
| #4 C11 字段/覆盖契约差异 | 未修：当前 manifest schema 字段与 C11 指定 `publication-manifest`/`sourceRevision`/`partCount`/覆盖摘要不同；分区校验虽已对象唯一/字节覆盖，但未进实际打包，跨 part 交换等长对象仍可能通过 |
| #5 coordinator/CUDA 接线 | C14 gate 与 rank 投影仍未进入真实 worker/coordinator；catalog 仍拒绝 degree>1 |

## 流程

本轮只重建并运行受影响闭包：`spec273` roster profile（125/125）、`repo-persistent-api` 的
`MultiPartPublicationSurvivesARealRepoRestart`（282 断言）与 `OwnerClient...`（262 断言）；未重复整套 272 回归。

## 未验证边界

无 exact SIF 装载、真实独立 Repo 服务进程重启、跨进程密封 handle 恢复、11.86 GB 组件、GPU/CUDA 与全量冷暖证据；
本轮不据此声称生产通过。

## 追加修复（AUD-559c5a07 #4 覆盖，2026-11-30）

- 分区覆盖校验新增权威 `expectedPartByObject`：等长对象跨 part 交换在提供归属表时被拒绝；归属表须覆盖
  全部对象。证据：`spec273-partition-plan` **6/6、72 断言**；`spec273` roster profile 125/125 通过。
- 仍缺：该校验与实际打包路径接线；C11 manifest 字段/自摘要/结构化覆盖与当前编码差异。

## 追加修复（AUD-559c5a07 #5 身份，2026-11-30）

- capture v3 引入每个 state 的完整身份（role/rank/epoch/dtype/shape）；比较器要求参考/候选身份完全一致，缺身份
  失败。证据：`spec273-oracle-compare` **8/8、97 断言**；`spec273` profile **126/126**。
- 仍缺：真实官方 capture 与 multiturn-oracle 接入、sourceRevision 绑定。

## 追加修复（AUD-559c5a07 最小下一步的本地闭环，2026-11-30）

- 新增“磁盘 store 上中断 → 密封 part handle 导出 → 新 store 实例续跑 → 密封 meta handle → 第三实例仅凭 handle
  重开并逐对象读回”的测试；错误保护密钥拒绝。证据：`spec273-multi-publication` **31/31、237 断言**；
  `spec273` profile **127/127**。
- 仍缺：真实独立 Repo 服务进程、Selection/Provider V2 授权链、缺 part 零写拒绝、11.86 GB 负载。

## 追加修复（AUD-559c5a07 #1 meta 恢复导出，2026-11-30）

- meta 已提交但 handle 未导出时，可从锁定 meta preparation state + 全部 part handle 恢复同一私有 handle，
  **不重发布/不换 key**；缺 state 或不一致即拒绝。证据：`spec273-multi-publication` **31/31、251 断言**
  （恢复时 publisher 调用 0 次，root/rootWireDigest/manifestDigest 与提交时一致）；`spec273` profile 127/127。
- 仍缺：真实独立 Repo 服务进程、Selection/Provider V2 授权链、缺 part 零写拒绝、11.86 GB 负载。

## 追加修复（AUD-559c5a07 #4 manifest 字段，2026-11-30）

- meta manifest 改为 C11.1 字段集（sourceRevision/partCount/结构化 coverage/parts producer/bundleObjectMaxBytes/
  coverageDigest/area/manifestDigest 自摘要），meta 对象 id `publication-manifest`；编解码校验 coverage 与 parts、
  partCount、自摘要。
- 证据：`spec273-multi-publication` 32/292、partition 6/72、真实 Repo 292/270/262、profile 128/128。
- 仍缺：272 既有 manifest 持久化兼容迁移、rankCoverage/layer 数据、openStoredModel 正常入口接入 V2。
