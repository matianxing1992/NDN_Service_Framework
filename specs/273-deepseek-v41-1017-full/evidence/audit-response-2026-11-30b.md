# 审计回应 AUD-5b916e58-8aad-4e6c-b26c-e6216d29bcd7（2026-11-30）

## 接受并已修

| 审计项 | 处置 | 证据 |
| --- | --- | --- |
| #3 B scale 未体现 32×32 权重共享块 | FP8/FP4 参考改为 `N%32==0`、`bScales=(K/32)×(N/32)`、索引 `block*columnBlocks+n/32` | `spec273-quant-reference` 8/8、228 断言 |
| #3 `decodeUE8M0(0xff)` 非有限、NaN 负例被长度检查截胡 | 0x00/0xFF 均拒绝；GEMM 0xFF scale 负例；NaN 改为满 32 元素块 | 同上 |
| #4 Engram 误用 MoE topK/hiddenSize、opType 不符 C13 | 常量改 24 行/6,336 B/12,288 B；opType=`ndnsf.deepseek::EngramGather` | `spec273-deepseek-engram` 4/4、45 断言 |
| #5 `candidate_mask` bool 被白名单拒绝 | facts 白名单加 bool（state/carried），新增 bool 解析/digest 往返用例 | `spec273-deepseek-carried-state` 11/11、61 断言 |
| #5 carried 槽与已封存输入同名会重复并 fail | 计划追加槽改为校验/复用已封存槽，冲突显式报错 | 同上；catalog/execution 回归通过 |
| #6 build 失败仍运行旧二进制 | 本轮所有命令在 build!=0 时不再执行测试；保留每个二进制退出码与用例数 | 本回执命令 |

## 接受但未完成（保持 IN_PROGRESS，不声称完成）

| 审计项 | 现状与最小下一步 |
| --- | --- |
| #1 多 rank plan + CUDA 未接通 | catalog 仍对 degree>1 fail-closed；Provider ORT session 未消费 kernel_abi；下一步 T20b 多 rank 计划 + T40d session 前 ABI/库校验 |
| #1 kernel_abi 对历史量化 catalog 的条件兼容风险 | 仅 DeepSeek 路由且 `quantizationSubtype` 非空/non-none 才强制；旧 CPU/FP32 候选不受影响，历史量化候选会 fail-closed，属有意收紧；如需兼容需显式 `kernelAbi` 或迁移方案 |
| #2 C11 正常发布/重开/授权链路未闭环 | `nativeOpenStoredModelMetadata`/part 选择是辅助函数；`User::openStoredModel` 仍走单发布 catalog-/business-root；V1 key 表未切 V2；接下来沿 Requester/Provider/Repo 真实路径接 v2 handle 与逐对象密钥 |
| #2 T10b 未读 catalog marker、未对账 modelDigest/root | 未做；需在 meta 重开路径加入 catalog 签名/marker 校验与 modelDigest 对账，并用同形错配/自引用负例 |
| #5 部分消费后回滚/真实两 epoch 载体 | gate 单测已覆盖回滚语义，但 coordinator 级“部分消费未提交”表达未做；需接 `NativeEpochCoordinator`/`ProviderRoleWorker` |
| #4 hostModule 认证表身份/moduleId 绑定 | 未做；需按 C13 描述符（tableDigest/rowBytes/layoutDigest/objectIds）绑定 |

## 边界

- 本轮仍不涉及安装 SIF、真实 Repo 重启读集、CUDA 节点 profile、当次分配或全量冷暖逐轮 oracle；
  这些证据缺口保持未验证，不以本机单测替代。
