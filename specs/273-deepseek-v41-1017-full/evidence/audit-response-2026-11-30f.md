# 审计回应 AUD-21f1b3fa-2bf9-4756-942a-2b3d9af8958a（2026-11-30）

## 接受

| 编号 | 定性 | 处置 |
| --- | --- | --- |
| #1 RepoCore 探针重开仍持旧库排他锁；入口无主 remove_all；目录错误被忽略 | **接受（代码已修，运行未完成）** | 探针现在：拒绝删除非空调用方 workdir（要求空/不存在）；检查 `create_directories` 错误；重开前 `repository.reset()` 释放旧 sqlite authority lock；暖读失配纳入退出码；identity digest 改为 graph/weights 实际哈希。修复后 RepoCore 子集运行在 30s 内只写入 84KB——`makeSqliteRepoStore` 逐包事务过慢，已主动停止并删除临时 store；**不声称 RepoCore 重启读通过**。正式服务/tiered store 路径仍未做 |
| #2 “未选 part 零读取”只覆盖对象读取、index build 已读全部 part；多 part 索引按值存完整 catalog 的拷贝风险 | **接受（缺口）** | 现有断言保留为“选中对象读取”证据，不再外推；Runtime 仍 V1 `business-root`/`catalog-*`，C11 分阶段读取未接入。索引拷贝问题记录为接入前必须重构点 |
| #3 预检对象集未绑定实际发布；暖读失配未进退出码 | **接受（已修）** | `nativePublishStoredModelMultiPart` 在 `journal.record` 与 meta 之前读回已发布 part catalog，核对**对象 id 集合完全一致**且 `publication.sourceBytes == 计划字节`，否则 `DI_STORED_MULTI_PUBLICATION_OBJECTS`（同数量错对象被拒、journal 无 part、meta 未提交）；测试新增该负例（`spec273-multi-publication` 33 用例/304 断言）。探针暖读失配已纳入退出码；11.86GB 探针的数字仍只作为本地文件流水线证据，且已加真实 graph/weights digest |
| #4 GPU 结果缺生产准入闭环；Waf 只含 CPU op；worker SUM 仍 host；T22 两次运行语义不同 | **接受（缺口）** | `nativeAttachKernelAbiCustomOps` 仍无 Provider 调用点；runner 注册未绑定 sealed ABI digest/算子/设备；T22 首次 140/256 与分项 0 失配两次运行的比较语义差异已保留在回执中，不合并为单一结论 |

## 下一步顺序（按审计建议）

1. 复用认证 Repo 服务路径与小两 part 载体，验证发布、所有权交接、按名重开与角色选择（T11/T12）；
2. 服务路径通过后用既有 2.94GB 子集检查资源/会话边界、跨进程续跑与清理，再关闭 T13；
3. GPU 推进到安装候选：sealed ABI + 安装 CUDA 库 + 真实 Provider 路径，缺库/错 ABI/缺 rank 拒绝；T41 仍需冻结独立参考。

## 未验证

RepoCore 子集重开、独立 Repo 服务进程重启、真实 V2 Selection/Provider 链、完整模型容量与独立逐轮参考均无合格证据。本轮所有数字（磁盘 store 发布/读、GPU 探针）保持原工件/工作负载边界。
