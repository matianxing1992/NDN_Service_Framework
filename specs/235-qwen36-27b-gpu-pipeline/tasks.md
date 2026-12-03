# Spec 235 · TigerCluster 实验与数据收集任务

## Execution Progress

按2026-11-22用户决定，T001—T006统一在Tiger物理节点完成。两节点以NFD face、路由和转发策略直连。
原实现和本机检查见[历史进度与证据](#历史进度与证据)。下表记录任务状态和最近更新时间，
具体作业、失败边界及候选资格见[当前检查点](#当前检查点)和[实验结果](#tiger-实验结果)。

| Unit / Details | Status | Depends | Evidence / Remaining | Updated |
| --- | --- | --- | --- | --- |
| [T001](#t001) | DONE | — | 304688真实双机0.6B CPU完成两轮32/32、跨节点激活及自然清理，304692未切分CPU参考逐token和两轮状态接续通过。 | 2026-11-22 14:18 -06:00 |
| [T002](#t002) | DONE | T001 | 0.6B、4B及27B Tiger双机CPU与同源整图参考全部通过；27B 304905及参考304932，两轮32/32、checkpoint认证、跨机激活和非强制清理。 | 2026-11-22 17:59 -06:00 |
| [T003](#t003) | DONE | T001 | 304915/304914通过原SIF小模型CUDA前置。新形状节点修订SIF用305080/305112重新验收，两轮各32 token、CUDA、checkpoint与非强制清理通过。原图逐值失败保留。 | 2026-11-22 19:58 -06:00 |
| [T004](#t004) | DONE | T001、T003 | 305286双GPU两轮32/32逐token匹配原CPU，305272严格独立CPU参考通过；实测CUDA、checkpoint、72状态端口和两节点自然清理已核验。 | 2026-11-22 22:35 -06:00 |
| [T005](#t005) | DONE | T001、T003 | 306277 在 itiger02/04 完成两轮真实 CUDA，冷暖各 32/32 严格匹配原 CPU 整图冻结输出。306256 独立验签及 306294 原生 CPU 整图复核均通过，非强制清理，零前缀重算。历史失败及修复保留在 T005。 | 2026-11-23 13:19 -06:00 |
| [T006](#t006) | DONE | 各模型与设备的 PP 1:1 | 24 个 GPU 格中 16 格各三组严格通过，8 格由安装态探针确认不支持。历史 40 组同配置补采及 1,820 份 profile 通过审计 `307794`，当前 27B 候选的 24 份通过审计 `307791`。 | 2026-11-24 21:04 -06:00 |
| [T007](#t007) | IN_PROGRESS | P4；复用 T001–T006 历史证据 | 双 RTX 6000 TP `315390` 冷轮在 `ACK_CLOSED` 失败，两节点非强制清理通过。参考 `315391`、Hybrid 接续 `315392` 随依赖取消。PP `315310` 仍在排队。 | 2026-12-03 01:21 -06:00 |

## 当前检查点

接续审计覆盖 DSH 事件至 `75381`。本轮沿已拉取的 `Experimental@bc8d4fa1` 使用已跑正式入口的
`spec235-t007-experimental-bc8d4fa1@e9f746377` 为窄修复基线。DSH 的另一候选 `4e6852cc3`
及其本地降低测试单独保留；两条分支的测试与镜像证据按各自源码身份引用。
紧凑投影修复提交 `78e70ec6f` 在此基线上通过 Waf 的 `di-epoch-projection` 和
`readiness-progress` 构建。 `Spec182V3Placement` 50/50（3,508 assertions），其中生产 V3
投影的宽请求回归 1,590 assertions；`DistributedInferenceCrossProviderGroup` 19/19（1,121 assertions）。
已封存工作区源码归档 `a23d3de2…`、seal 文件 `a62780fe…`。安装态 MiniNDN 的部署配置
`cc78b2f3…` 通过两轮冻结输入比对，推理与独立 oracle 状态另按实际结果记录。Tiger CPU 镜像
作业 `315230` 已在 `itiger02` 开始构建，Sealed handoff 与项目盘写入预检通过。构建记录位于
`/project/tma1/ndnsf-di/source-bundles/spec235-t007-78e70ec6f/build-315230.log`。
`315230 COMPLETED 0:0`（18:58）。镜像 4,335,349,760 B 已持久发布为
`release-315230/candidate.sif`，SHA-256 `1ce6ed3db951bb5789ac4b66e341e3eb1a07892218cde1ea17963748b3194fa5`。
构建记录的源码为 `78e70ec6f8ca`，`sourceValidation` 与 `containerNativeBuild` 均通过，
镜像内记录精确归约环境 `ORT_CUDA_GEMM_OPTIONS=2`。单文件写入、`fsync`、摘要和交付记录均已验证。
此镜像的 Slurm 推理资格仍待验证。`315238` 用单个 CPU allocation 冻结 `itiger02/05` 的 PP/TP
配置，输出为 `/project/tma1/ndnsf-di/runs/s235-t007-78e70ec6f`。

Tiger 现有父镜像为 `/home/tma1/ndnsf-di/recovery-spec272-t04/base/base-recovered.sif`
（SHA-256 `3c822b5a…`），配套 SDK 为
`/project/tma1/ndnsf-di/runs/spec235-27b-compact-receipt-candidate-306570/base-sdk-r8.json`
（`260c6f7e…`）。原生输入由 `spec235-3feb4f369c56/base-maintenance-input-r1/native/native-inputs.json`
（`c6756791…`）声明。维护校验 `require_nac_sdk` 与 `require_tokenizer_sdk` 对上述两个源码提交都通过。
作业 `314902` 的交接和镜像构建通过。它用独立工作区归档和 `--source-seal` 在计算节点执行
`prepare-runtime`，不需要计算节点安装 Git。作业终态因发布失败为 `FAILED 1:0`，同一镜像随后在
`314902.0` 恢复发布。后续复用这一交接，无需补做 NAC 父层或下载整个父 SIF。
宿主 Ops 使用其独立 wheel；容器运行时按 C++ ORT SDK/ELF 核验。

当前顺序按 [P4](plan.md#p4--27b-fp16-tp-与-hybrid-交付顺序) 和 [D5](design.md#d5-call-chain)。
先验证两处 27B 紧凑投影修复及安装态共享机制，再生成与签封摘要一致的 27B 候选，
核验 PP 准备路径后做 GPU PP/TP 配对和 Hybrid。历史 0.6B Tiger 结果继续保留。
Tiger 作业的持久输入、交付与结果按 P1 使用项目盘，作业内中间数据使用绑定的私有 `/tmp`。
旧 PP `314960` 的配置已使用项目盘 source-cache，缓存身份 `8af47ab7…`。Requester 统计为空，
日志只定位到准备超时。诊断作业 `315231` 退出 `127:0`，首边界为计算节点没有
`/usr/bin/time`，发生在复制前。`315232` 改用 Bash 内置计时，53,860,098,048 B 从项目盘复制至
作业 NVMe 用时 96.251 s，容器从 NVMe 对图、权重及身份文件的完整摘要校验通过，用时 217.389 s。
同节点容器直读项目盘时在摘要阶段超出 25 分钟作业限额，`315232 TIMEOUT`，未产生直读校验或
显式清理回执。该对照定位读入风险，PP `314960` 的原生准备超时仍保留原边界。接续按 P4 验证同一
推理 allocation 内的 NVMe 暂存、只读绑定和 Provider 挂载合同。
安装的 Ops wheel 挂载回归 11/11 通过，覆盖 Requester/Provider 只读 payload 绑定、共享
`objects` 写入权限与占用、重叠、缺目录拒绝。实机配对准备 `315238` 已通过 SIF 暂存校验，
仍在读取模型输入，生产推理作业内的完整 NVMe 暂存尚待核验。
宿主 Ops `6bbbe948d` 在现有 Slurm allocation owner 中先按冻结 catalog 暂存图与权重，再启动
角色。继承原来的 Provider 根和只读 payload 挂载；实际复制范围与摘要逐文件检验，暂存失败由
同一 owner 收尾。定向安装 wheel 测试通过 19/19，覆盖错误摘要、错误作业挂载、已占用目标、正常与
失败的启动顺序和旧绑定合同。新 wheel SHA-256
`b037d1f39069327a36a9632582be543c742bf7b8e39c9e39a7bbbbd0c28fa887`，Tiger 离线隔离安装、
`pip check` 和安装态 CLI 均通过。C++ 继续使用 `315230` 的 SIF。CPU 作业 `315250` 在
`/project/tma1/ndnsf-di/source-bundles/spec235-t007-6bbbe948d-ops` 核验实际的 27B 文件与作业 NVMe。
配对准备 `315238` 已生成 27B PP 的两轮 32/32、前缀 64/128 冻结输入。加入 NVMe 配置后文件摘要为
`bb4897676aeb4b0d0bdd4db463c2befb723800178c59fa4d6895c6b90c0596e1`。在原 CPU 作业内复用
已验摘要的本地 SIF，安装态 `cluster check` 对该 PP 配置返回 `CONFIGURATION_CHECKED`，两个节点、
五个受管 actor，推理与 readiness 未运行。TP 配置准备接续运行。
`315238 TIMEOUT`（35:05）。PP 配置已有完整检查收据，TP 在重复读取模型输入时未留下完整配置。
从已检查的 TP `314948` 复用小型冻结输入，逐项比对 PP/TP 的输入 tensor、生成参数、tokenizer、
图和权重摘要，保持 TP `[2]`。新运行目录 `tp-rebound-315238` 与 PP 同用 `itiger02/05`、
同一 SIF 和每 Provider 2 GiB 的单请求状态采集预算。TP NVMe 配置摘要
`4812c37034e252332eb83523bb01094c3d6352ca5ce194403f1482233eca3541`，待安装态配置检查和实机资格。
CPU owner `315274` 已提交，成功依赖 `afterok:315250`，无效依赖自动终止。它核对冻结节点
`itiger02/05` 的剩余 RTX 6000、CPU 和 112 GiB/节点内存，再用已安装 Ops 启动 PP。
实际 GPU 作业 ID 出现后按同一 boot/config 收据建立独立 CPU 整图参考的成功依赖。
`315250 TIMEOUT`（20:26）。Slurm batch 写入约 53.86 GB，但未留下完整 SHA-256 或清理回执；
`315274 CANCELLED`，从未获配节点。按实测时长取样，`315283` 在 CPU allocation 重试相同字节
范围与摘要校验，Slurm 上限 45 分钟，并在同一 allocation 检查 PP/TP 新配置。`315284`
绑定 `afterok:315283`。CPU 预检的耗时独立记账，27B GPU 独立参考和接受判据沿用 P4。
`315283` 已在 `itiger08` 用安装态 Ops 核验完整原图和 53,860,098,048 B 权重。
权重的复制/校验为 262.920/59.915 s，摘要 `630fdcfa…` 一致，临时副本清理通过。
完整收据在该 Ops 项目目录的 `preflight-315283/stage-receipt.json`。`315283 COMPLETED 0:0`
（07:31）。重用同一作业内验证过的 SIF，PP/TP 均返回 `CONFIGURATION_CHECKED`，两节点与五个
受管 actor；检查收据记录的本地 SIF 配置摘要分别为 `7037b455…`、`4fa5a517…`。
`315284` 在 `itiger10` 启动，并观测冻结的 `itiger02/05` 均满足 RTX 6000、CPU 和内存预算。
宿主 Ops 启动、取消、清理与暂存合并回归通过 34/34。
正式 PP 主作业 `315297 PENDING (Resources)`，请求 `itiger02/05`、每节点 8 CPU、112 GiB
与一张 RTX 6000，时限 03:00:00。boot `9e82c07dabca4b0bb4714fe217d32105`，
规范化配置摘要 `3fd738dfff338438647a172d71278556f3cc57cf7ed2a116960ff0b3e2a68316`。
独立 CPU 整图参考 `315298 PENDING (Dependency)` 绑定 `afterok:315297`、`itiger02`，
8 CPU、160 GiB、01:20:00。提交及调度回执位于 PP 运行目录的 `submit-project-owner-315284.log`。
正式样本等待实际 GPU 执行、原始节点清理和参考验收。

12:28–12:33 复查 `315297` 仍无节点，`squeue --start` 先给出 12 月 3 日 23:47，后更新至
12 月 4 日 09:00，晚于 `315284` 的 12 月 2 日 18:34 停止时间。其他同型号节点的试排未给出更早
预估。宿主 Ops `165e4fe21` 增加 `cluster up --submit-only`，沿用原提交意图、超时恢复和停止
机制。宿主安装态回归 11/11，包括重复提交、丢回执、配额不足、实时状态和未获配收尾。wheel
SHA-256 `6cd8408262b9c9f5c57a4605e4657352d2f45e614dc41da00acfef50332e2487`，
`315308 COMPLETED 0:0` 在 `itiger04` 离线安装、校验依赖并运行安装入口。`315309` 负责确认旧
PP 从未获配并闭合，再以同一规范化配置、候选 SIF 和 `itiger02/05` 提交新 owner，并重绑独立参考。
`315309 COMPLETED 0:0`（7 s）。原 PP `315297 CANCELLED`，安装态 `cluster down` 返回
`SCHEDULER_NEVER_ALLOCATED / ZERO`，重复感知 accounting 核对节点、CPU、运行时均为零。
原参考 `315298 CANCELLED`、分配节点数为零。`315284 FAILED 1:0` 是附着 owner 响应主动收尾后的
退出码。新 PP `315310 PENDING (Resources)`，boot `53ad4acea8a14369a38429f05fb1562d`，
规范化配置摘要与原 PP 完全相同。独立 CPU 参考 `315311` 绑定 `afterok:315310`，资源相同。
其验收使用安装态 `cluster status` 核验实际闭合，并从项目 cache 归档绑定到该次执行的冷轮 CUDA
profile。两轮计算仍由原生 oracle 核对。12:35 查询时的预估为 12 月 4 日 09:00，本次排队由 Slurm
及持久提交状态接续。收据 `handoff-315309-{before,closed,submitted}.json` 在原 PP 运行目录。
`315312 COMPLETED 0:0`（29 s）复用 `314949` Hybrid `[2,1]` 小型输入。两轮输入字节与 PP
相同，布局 `itiger04/05/06`，与同一原图、SIF、原生入口和项目盘目录绑定。安装态返回
`CONFIGURATION_CHECKED`，三个节点和六个受管 actor，配置摘要 `182076a5…`，推理待验。
`315316 PENDING (Dependency)` 绑定 `afterok:315311`。该 CPU 提交作业复核 PP 的同一 boot、实际
CUDA、独立逐值回执和非强制清理，之后才提交同节点对的 TP 与独立参考。Hybrid GPU 及参考同样由
实际 TP 参考的成功回执解锁。12:39 Slurm 将 PP 预计开始时间调整回 12 月 3 日 23:47（UTC−06:00）。
运维技能的持久提交和调度验收说明更新于 `1078cba60`。
12:40 复查 `315310` 仍为 `PENDING (Resources)`，预计 12 月 4 日 11:38。随后对同节点对、GRES
绑定、CPU 与内存按 `TimeMin` 90、105、120、150、180 分钟分别试排，各档均预估 12 月 10 日
14:31。历史合格 27B PP `306277` 耗时 21:33。本候选正式采集尚无完整耗时，直接项目盘读入的旧
重试 `314960` 已在 65 分钟处失败。保留 `315310` 的队列位置和三小时执行限额。12:42 的
预估为 12 月 4 日 09:00（UTC−06:00），两级后继依赖均仍在队列中。
12:43 从 Slurm 读取 `315310`、`315311`、`315316` 保存的脚本。SHA-256 分别为
`5dd4c9fe…`、`273e7d82…`、`91b72d27…`，与对应提交或项目盘脚本一致。三布局独立检查
项目盘 Repo/cache 所有者与 `0700` 模式、两轮输入文件、原图 984,566 B 和外部权重
53,860,098,048 B；各路径和声明大小一致。
15:51 资源复查。`315310` 预计 12 月 4 日 01:30（UTC−06:00）。`itiger02` 已分满 GPU 和 CPU，
五台 RTX 6000 节点只有 `itiger05` 还有两张卡。H100 在 `itiger01` 一台主机，双节点同型号试排
返回资源配置不可用。混合 `itiger01/05` 试排时 Slurm 预计 12 月 9 日开始，任何同型号 RTX 6000
两节点试排为 12 月 8 日。当前冻结 27B PP 每角色预算为 34,763 MiB，Tiger RTX 5000 Ada 现场
记录为 32,760 MiB。RTX 6000 是按布局预算与可配对主机选出的硬件。已在本机用户会话启动
十分钟只读轮询，记录现场资源和有余量的替代节点试排，直到 PP 获配或进入终态。

16:05 用户允许 TP 采用 H100 与 RTX 6000 混合、双 RTX 6000 或双 H100。按双物理节点口径试排，
双 RTX 6000 的 `itiger03/06` 比混合 `itiger01/05` 更早。同机双 H100 单列为计算诊断选项。
短 CPU 提交作业 `315389 COMPLETED 0:0`（01:07）从原 TP 配置重新绑定 `itiger03/06`、各自 NFD
地址及原设备 selector；每节点 8 CPU、112 GiB、一张 RTX 6000。继续用原 27B `[2]` 图、两轮
输入、SIF、项目盘及作业 NVMe。安装态检查 `CONFIGURATION_CHECKED`，规范化配置摘要
`0f74cb4576dbf4d39e4b9a07d93ef964b8ed16c76888fd4e27756f0476c89706`。
正式 TP `315390 SUBMITTED`，boot `0cb2c053fa934de2af94c6d147ad140b`。实际入队后 `squeue`
于 16:09 给出同日 21:19（UTC−06:00），早于试排。独立 CPU 整图参考 `315391` 绑定
`afterok:315390`、`itiger03`、8 CPU、160 GiB。Hybrid 提交 `315392` 绑定 `afterok:315391`，
继续核对正式 TP 的 GPU、逐值和收尾回执。原 TP 提交入口 `315316 CANCELLED`，从未获配。
PP `315310` 和参考 `315311` 独立保留。旧 PP 节点对为 `itiger02/05`，与本次 TP 分开计量。
十分钟轮询已切换到 `315390`，同时记录 PP 和已知依赖链。

12 月 3 日结果核对。TP `315390` 于 12 月 2 日 19:33:06–20:40:15（UTC−06:00）在
`itiger03/06` 运行，Slurm 终态 `FAILED 1:0`，耗时 01:07:09。两节点完整暂存并核对原图和
53,860,098,048 B 权重。control 的权重复制/校验耗时 1,626.192/34.785 s，worker 为
1,414.819/49.355 s。服务达到 `SERVICES_READY`。Requester 冷轮的首个原生失败为
`NATIVE_REQUEST_STAGE_FAILED boundary=ACK_CLOSED`，详细原因 `expanded invocation exceeds wire bound`。
Requester 统计为 `completed=false`。本次没有合格推理、传输性能或独立数值结果。
外层回执为 `ALLOCATION_STEP_EXIT:requester:1`，20 项纳管清理均为 `ZERO` 且 `forced=false`，
两节点最终 host audit 均为 `ZERO`。`315391` 和 `315392` 因依赖失败而取消，分配节点数为零。
PP `315310` 仍为 `PENDING (Resources)`，12 月 3 日 01:21 查询时预计 12 月 4 日 13:11 开始，
PP 参考 `315311` 继续等待成功依赖。

原始证据位于项目盘 `runs/s235-t007-78e70ec6f/tp-rebound-315238/evidence/`
下的 `spec235-t007-27b-tp-c8114ffd/0cb2c053fa934de2af94c6d147ad140b/`。
`allocation.json` SHA-256 为 `faecf975e47ff96420fc8dcb162a1d03aba03b012466376fda2cb4ca23e9982a`。
首个原生失败见该目录 `actors/requester` 下的 `requester.log`。

持久存储调整。PP、TP 与 Hybrid 的 `storage.cache_root`、`storage.repo_root` 分别在
`/project/tma1/ndnsf-di/cache/spec235-t007`、`/project/tma1/ndnsf-di/repo/spec235-t007`
下按 deployment 隔离。配置文件摘要分别为 `891b15f8…`、`1f436e29…`、`e734cdec…`，CUDA 取证按新项目缓存路径
校验原有请求及 Provider 绑定。暂存 payload 和 `storage.scratch_root` 仍在 Slurm 作业私有 `/tmp`。
仓库运维技能存储规则更新为 `c73b35eaa`。

过期缓存清理。仅用 `rmdir` 回收已确认空、非挂载点的历史项目临时目录
`/project/tma1/ndnsf-di/apptainer-tmp/spec186-r52` 及空上级。删除前该树 `du -x -B1` 为
1,024 B。旧 `/home/tma1/ndnsf-di/cache` 同样为空，复查在途批作业脚本、挂载和句柄后用
`rmdir` 删除，删除前目录分配 60,928 B。已确认两处路径不存在，共享 `df` 读数相同。当前模型、
SIF、Repo Data、活跃任务缓存与失败取证目录保留。登录节点 `/var/tmp` 只做挂载与身份读取。

英文五页报告 [spec235-latency-review-en-5p.pdf](spec235-latency-review-en-5p.pdf)
保留已验收的 27B GPU/CPU PP、GPU 切分比例、4B PP/TP、CPU Hybrid 和各布局传输量。
图表引用原样本和计量边界，并标注 T007 的 27B GPU TP 与 Hybrid 待验。已逐页渲染核对文字、
坐标轴和页码。

安装态 MiniNDN `cc78b2f3…` 的两 Provider 推理完成，Requester 退出 0，进程及 namespace 自然
清理 `ZERO`。CPU oracle 在 `complete-kv-private-directory` 拒绝，首次部署配置未启用采集。
重试配置 `8de25019…` 复用上次通过的两轮输入及每 Provider 每请求 384 MiB 的采集上限。
重试通过独立未切分 CPU 整图参考。两轮各 32/32 逐 token 匹配，257,359,872 个状态值逐值误差为 0，
认证 checkpoint 接续通过，所有进程和网络命名空间自然清理 `ZERO_NONFORCED`。安装清单
`78ac3a4a…`，实际 ORT C++ 库 `a96f132e…`，规范化运行配置 `569b5b6a…`。
按同一 Requester 计时边界，冷/暖 wall 为 131.184/6.558 s，Requester CPU 为 1.003/0.254 s；
同输入历史 `t007-cpu-packed-b3` 为 172.945/14.441 s 和 1.162/0.274 s。该对照用于安装态回归。

以下为 DSH 和原候选的历史进展；早期关于父镜像、Git 和 0.6B GPU 前置的推断以本检查点复核为准。

2026-12-02 08:45 -06:00：`spec235-t007` 已推进到 `7a81fa46a`（含 `6b659d7da` 分组注意力与 KV 状态的
rank-local ONNX 图 lowering、`d2e804860` 源程序 KV 状态绑定到原生 rank entry、`1b917ebbd` 共享
ONNX 切片器的互斥区间打包、`7a81fa46a` grouped linear attention 与其局部状态 lowering）。我在该
head 上重跑验证：`waf build`（DI 库 + model-contracts + spec242-hybrid-cut-tests）成功；
`model-contracts` MC_EXIT=0、fatal 0（排除门控 INT8）；`spec242-hybrid-cut-tests` HYBRID_EXIT=0、
"No errors detected"。日志 `/tmp/h-mc.log`、`/tmp/h-hybrid.log`。
我此前基于 INT4 边界的未提交微调已被这些提交覆盖，**已回退**，工作树干净。
Tiger 侧 `s235-e9-measurements` 的运行目录经 sacct 核验为**输入准备作业**且均 COMPLETED（0:0）：
`s235-27b-pp-input` 314947（8:16）、`s235-27b-tp-input` 314948（6:07）、`s235-27b-hybrid-input`
314949（3:51）、tp-cpu 314963。读回三者 `frozen-inputs.json` 一致：2 turns × 每轮 32 new tokens、
budget [32,32]、`expected_committed_prefix=[64,128]`、tokenizer SHA256 前缀 `5f9e4d49…`——与冻结合同
（两轮 32/32、前缀 64/128）相符。**正式测量作业本身尚未在该目录产生结果**，所以我只记录"输入已
就绪并核对"，不记任何 TP/Hybrid 资格。

2026-12-02 08:55 -06:00：核对 T007 下一步的实际门禁——`/project/tma1/ndnsf-di` 下**没有**
`2026-11-30` 之后构建的 `.sif`（`find -newermt 2026-11-30 -name '*.sif'` 为空），而当前分支
`spec235-t007@7a81fa46a` 含新的 FP16 lowering。因此 E9 的三份输入虽已就绪，**测量作业仍缺
一个由该 head 构建的候选 SIF**：须先在 Tiger CPU allocation 用维护的 SIF 交付入口构建并核验
（P1 第 3 条）。该条 DSH 日志沿用了旧的 0.6B GPU 前置，当前执行以 P4 为准。当时 squeue 只有 `wan271-360-sif`
（他 spec）在跑，没有 235 的测量作业在途。

构建前置的具体缺口（2026-12-02 09:05 核对）：`/project/tma1/ndnsf-di/source-bundles/` 里最新的
235 源归档仍是 `spec235-3feb4f369c56`（11-22 的源码身份），**没有 `7a81fa46a` 的归档**；Tiger
上没有可复用的 `build-local-sif.sh` 调用脚本（`build-job-table-r3e.txt` 等是 spec186 的历史批次），
SIF 目录里也只有历史 pull 日志。因此下一步必须先封存当前分支源码（带 seal/摘要）、按
`Experiments/TigerCluster/docs/sif-build.md` 生成 definition 与 build record，再提交 CPU 构建
作业。

2026-12-02 09:15 -06:00：**源码封存已完成**。用 `git archive --format=tar.gz --prefix=spec235-7a81fa46a/ 7a81fa46a`
生成归档（77,946,041 B），本地与 Tiger 侧读回摘要一致：
`sha256:559959518c24593e3f48aa7a…`，位于
`/project/tma1/ndnsf-di/source-bundles/spec235-7a81fa46a.tar.gz`。下一步据此生成 definition
与 build record 并提交 CPU 构建作业（definition/参数尚未生成）。

2026-12-02 09:25 -06:00：构建入口已定位，但**基镜像选择尚未裁定**，这是下一处真实的决策点：
- 应用层定义模板为 `Experiments/TigerCluster/adapters/slurm-apptainer/templates/development-runtime.def.in`，
  由 `build-local-sif.sh` 消费（Apptainer 1.5.3、`--source-seal`、`--build-only` 产出
  `BUILT_UNQUALIFIED`，不等于资格）；
- 历史 spec235 候选走的是**分层链**（304428 tokenizer 依赖 4,098,023,424 B、
  304429 的 NAC/元数据修复层，最后 ORT 依赖镜像 4,291,575,808 B，SHA256 `8bb0b26c73a1…`），
  另有更早的 `spec220-ort-base-r1/output-r2/base.sif`；
- 用哪条链作为本次 `7a81fa46a` 候选的父镜像（单一 base 还是复现的 ORT 1.31.1 分层链）、
  以及相应的 `--definition`/SDK manifest 参数，需要按 P1 第 2 条"优先复用合格 base"裁定后才能提交。
  在裁定前不提交构建，避免产出不可复现或基于错误基线的候选。

2026-12-02 09:35 -06:00：按"无答复即采用推荐项"的约定，**假定采用 (A) 历史 ORT 1.31.1 分层链**
作为 `7a81fa46a` 候选的父镜像（理由是 P4 要求同候选 PP/TP 对照，须与既有 27B PP 结果保持可比）。
该假定记录在此，若用户后续裁定 (B)，候选需重建且既有对照作废。据此，构建作业还缺两项输入：
① 由 `development-runtime.def.in` 生成的本次 definition（含 `BASE_SIF` 指向 ORT 1.31.1 层、
`SOURCE_SEAL` 指向 `sha256:559959518c24593e3f48aa7a…`）；② 该层的 SDK manifest 路径与摘要
（304429 记录的 SDK SHA256 `260c6f7e7e21dc9cb7e43c7987f5989d503540a081c51363b16082677b5957cc`）。
补齐这两项后即可提交 CPU 构建作业，产物状态应记 `BUILT_UNQUALIFIED`。

2026-12-02 09:45 -06:00：从历史构建记录（`runs/spec235-resident-cuda-candidate-305873/build-record-r8.json`）
读出了本 spec 实际使用的构建配方，可直接复用：
- `buildInput.baseSif`：4,291,575,808 B，路径形如 `<job>/ort-base-chain-r1/base.sif`（即假定 (A) 的 ORT 1.31.1 层）；
- 源码以 **handoff 包**形式进入构建：`handoff-r8/source/source-seal.json` + workspace 归档
  （该记录：26,275,840 B、1,010 文件）；`containerNativeBuild.baseImage` 指向同一 base 链；
- 产物：`candidate-r8.sif` 4,329,500,672 B，`status=BUILT_UNQUALIFIED`、`hostGate=NOT_RUN`、
  `tigerAction=NOT_AUTHORIZED`（说明构建记录本身不含 GPU 资格）。
- 入口 CLI 已确认：`prepare-local-sif-source.py --workspace <dir> --output-dir <handoff>`（可选
  `--ndn-svs-workspace/--nac-abe-workspace/--ndnsd-workspace`），随后
  `build-local-sif.sh --definition … --sif … --record … --source-seal … --build-only --apptainer … --expected-apptainer 1.5.3`。
因此下一轮可直接在 Tiger CPU allocation 用上述配方把 `spec235-7a81fa46a.tar.gz` 展开为 workspace、
生成 handoff、以 ORT 1.31.1 层为 base 构建候选；不需要再探索入口。

2026-12-02 09:55 -06:00：核对基镜像持久性后发现**假定 (A) 不可直接复用**——
- Tiger 上唯一持久化的 base 是 `source-bundles/spec235-3feb4f369c56/legacy-parent-transfer/base.sif`
  （4,087,824,384 B，SHA256 `8ebfc4646a5f96109a8480b1…`），即 ORT 升级**之前**的父镜像（304411 记录）；
- 历史候选用的 `ort-base-chain-r1/base.sif`（4,291,575,808 B，`8bb0b26c73a1…`）只存在于当时作业的私有
  `/tmp`，**未持久化**；`/project` 下的 15 个 SIF 全是 *candidate*（已装 NDNSF），不是 base。
因此走 (A) 必须先重建 304428/304429 那条分层链（tokenizer 依赖 → NAC → 元数据修复 → ORT 1.31.1，
每层 4.1–4.3 GB）。这是多阶段流水线（数十分钟到数小时），不是单个构建作业；本轮不做，
避免在上下文不足时开启无法监控的长流水线。下一步的两条路径：
 (A') 先重建并持久化 ORT 1.31.1 基链（与历史候选可比，代价高）；
 (B') 直接用持久化的 `8ebfc464…` base（ORT 旧版）构建，接受与历史 27B 候选**不可直接对照**的代价。
这需要用户或后续会话明确取舍。

2026-12-02 10:05 -06:00：(A′) 的可行性核对——Tiger 上没有持久化的 ORT 1.31.1 SDK/安装
（`find -iname '*onnxruntime*1.31*'` 为空），`bundles/` 下只有 spec175 的诊断/运行时包。因此重建
ORT 1.31.1 基链必须从 ORT 发行包重新引入（`onnxruntime-upgrade.def.in` 阶段），不是在既有层上
快速重打包。结论：
- (A′) 成本 = 重新拉取并安装 ORT 1.31.1 + 四层链重建（每层 4.1–4.3 GB），预计数十分钟至数小时；
- (B′) 成本 = 直接用持久化的 `8ebfc464…`（ORT 旧版）base 构建候选，但**与历史 27B PP 结果不可
  直接对照**，会使 SC-04/SC-07 的同候选对照失效。
在获得明确取舍前，T007 的 Tiger 资格停在"候选 SIF 无法产出可对照基线"这一外部前置上。

2026-12-02 10:20 -06:00：本地补充验证——尝试用维护的 `tests/run-checks.py --profile unit` 在
`/tmp/spec235-t007-build` 上跑更宽的范围。过程与结论：
- roster 必须由 Waf 目标生成（`--targets=ndnsf-test-roster` 产出 53,085 B 的
  `tests/check-profiles.json`；直接拷贝源文件会因缺 `configuredComponents` 被拒）；
- 生成后运行 `unit` profile，退出码 **2**，原因是 **3 个夹具前置缺失**，不是代码失败：
  `identity-check` 与 `repo-owner-delete` 缺 `NDNSF-DistributedRepo` 测试输入、
  `gpu-query-fixtures` 缺 `spec217-gpu-fixtures/libcudart.so`。
因此本分支的验证口径仍以两个 focused 套件（`model-contracts`、`spec242-hybrid-cut-tests`）为准；
要跑完整 `unit` profile，需要另建包含 Repo 测试输入与 CUDA 夹具的构建树，或显式提供
`--asset-manifest`。这不影响 T007 的代码状态判定。

2026-12-02 10:30 -06:00：T007 两个新 lowering 的定向用例已单独跑通（在 `7a81fa46a` 的构建上）：
- `Spec182NativePlanning/GroupedQueryAttentionShardsGatedProjectionAndPersistentHeads` → 1 case，No errors
- `Spec182NativePlanning/LinearAttentionKeepsRankLocalConvolutionAndRecurringState` → 1 case，No errors
2026-12-02 20:50 -06:00：把 `tokenizer.sif`（4,098,023,424 B，sha256 `c5a50bf3…`）下载到本机后，
`prepare-runtime` 终于跑进源码身份检查，并按预期暴露最后一处机制约束：
- 用 handoffC 的 seal 时报 `HANDOFF_RUNTIME_SOURCE_CHANGED`——原因是该 seal **带 dependencies**
  （`prepare` 生成），而 `prepare_runtime:295` 要求 `dependencies` 为空；
- 换用无依赖的 `seal3/source-seal.json` 后越过源码身份，报 **`HANDOFF_NAC_SDK_MISSING`**：
  `require_nac_sdk(bundle/'base-sdk.json')` 要求 base SDK **已经声明 NAC 补丁栈**。
  我们的链（header → tokenizer）从未封过 NAC，因此 tokenizer base 的 SDK 没有 nac 段——
  这与"用该 base 去封 NAC"形成循环。
这次交接只证明 tokenizer 父层缺 NAC 声明。配套父制品见本节的接续审计。

DSH 尝试在 Tiger 作业内生成源码 seal，因缺 Git 失败。现行做法是在开发机生成 seal，
计算节点对解包后的原始内容执行 `prepare-runtime --source-seal`。作业 `314902` 已通过这一入口。

2026-12-02 20:25 -06:00：`base-sdk.json` 的来源已经确定2026-12-02 20:25 -06:00：`base-sdk.json` 的来源已经确定——它由 **`prepare-runtime`** 写出
（`prepare-development-handoff.py:335`），而 `prepare-runtime` 的 `--native-inputs` 要的是**文件**
（`:283` `is_file()` 检查）。修正输入路径后该次封存仍报 `HANDOFF_RUNTIME_SOURCE_CHANGED`。
`selected_files` 枚举解包后的文件以核对摘要。提供 `--source-seal` 时，`prepare-runtime` 从 seal
读取已封存的源码身份。父镜像、SDK 和 handoff 文件由维护入口登记。

2026-12-02 20:10 -06:00：baseSif/baseSdk 已配对2026-12-02 20:10 -06:00：baseSif/baseSdk 已配对（`tokenizer.sif` 的 SDK manifest 摘要
`a9005fef1c97cee66b8a6b4c739946663a3f947401b066e486a3461cd2b45305` 写回 lock，重新 `prepare`
生成 handoffC），但仍卡两处：
- `--complete-nac-abe` 需要 `<handoff>/base-sdk.json`（`FileNotFoundError`），而我把父镜像里的
  `dependency-sdk.json` 拷进 handoff 后又被 `HANDOFF_UNEXPECTED_FILE` 拒绝——说明该文件必须由
  `prepare` 在生成 handoff 时写出并登记在 `handoff.json`，不能事后补；
- 因此下一步是查 `prepare` 何时写 `base-sdk.json`（可能与 lock 的 `baseSdk` 路径或
  `--native-inputs/base-sdk` 有关），按它的方式生成后再跑 NAC → metadata → ORT。

2026-12-02 19:55 -06:00：NAC 父身份已通过2026-12-02 19:55 -06:00：NAC 父身份已通过（`baseSif` 改成 `tokenizer.sif` 后不再报
`NAC_PARENT_IDENTITY`），但容器内又报 **`SDK_NAC_PARENT_MANIFEST`**（`dependency-sdk.py:362`）：
它比对的是**父镜像的 `/opt/ndn-base/manifest/dependency-sdk.json` 摘要**与 handoff 声明的 `baseSdk`。
当前 `baseSif` 已指向 `tokenizer.sif`，但 `baseSdk` 仍是 spec187 时代的旧值，两者必须来自**同一个镜像**。
下一步（两条命令即可）：在作业里对 `tokenizer.sif` 执行
`apptainer exec … sha256sum /opt/ndn-base/manifest/dependency-sdk.json` 取实际摘要，写回
`lock-v1-nac.json` 的 `baseSdk`，重新 `prepare` 生成 handoff，再跑 NAC → metadata → ORT。

2026-12-02 19:40 -06:00：`NAC_PARENT_IDENTITY` 的确切判据已读出2026-12-02 19:40 -06:00：`NAC_PARENT_IDENTITY` 的确切判据已读出（`build-base-sif.py:239-248`）：
`helper.load_lock(bundle/'dependency-lock.json')` 后要求 **`lock['baseSif']['sha256']` 等于父 SIF 的
sha256**。也就是说 handoff 的 `dependency-lock.json` 声明的 `baseSif` 必须就是拿来当 NAC 父层的那个镜像。
当前 handoff 是用 `lock-v1.json` 生成的，其 `baseSif` 指向历史镜像（已不存在），所以对 tokenizer.sif
必然不匹配。正确做法：把 `lock-v1.json` 的 `baseSif` 改为目标父镜像（`tokenizer.sif`，
sha256 见本轮记录）后**重新跑 `prepare`**，再 `--complete-nac-abe`，然后 metadata → ORT。

2026-12-02 19:25 -06:00：NAC 封存被 `NAC_PARENT_IDENTITY` 拒绝2026-12-02 19:25 -06:00：NAC 封存被 `NAC_PARENT_IDENTITY` 拒绝——**顺序又错了一层**：
handoff 的 `dependency-lock.json` 派生自 bundle 的 `base-sdk.json`（NAC 之前那个 base），而我拿它去封存
**已升级 ORT** 的 base（SDK manifest 已变），父身份自然不等。正确顺序应为
**header → tokenizer → NAC → 应用元数据修复 → ORT 升级**（NAC 必须在 ORT 之前）。下一次尝试应用
`s235-ort-base7` 产出的 `tokenizer.sif` 作为 NAC 的父层，NAC 成功后再做 metadata 与 ORT 两次 reseal。

2026-12-02 19:10 -06:00：**native 制品生成成功、`prepare` 也成功产出 NAC 声明的 handoff**2026-12-02 19:10 -06:00：**native 制品生成成功、`prepare` 也成功产出 NAC 声明的 handoff**：
- tokenizer crate 与记录摘要完全一致（`Cargo.lock d5dba65e…`、`Cargo.toml 3a9fce93…`）；
- `prepare-native-build-inputs.py` 产出 `/tmp/native-out`：`onnx.tar` 36,423,680 B、
  `vendor.tar` 41,420,800 B、`cargo/rustc/rust-std 1.90.0` 三个归档、`native-inputs.json`（924 B）
  与 `prepare-record.json`；
- `prepare-development-handoff.py prepare`（v1 lock、四个干净 workspace、`/tmp/wh2` 的 5 个依赖 wheel、
  `/tmp/native-out`）**成功**，输出 `/tmp/handoffA`（`handoff.json`、`dependency-lock.json`、
  `native/`、`runtime.def.in`，18 个文件），已打包为 `/tmp/handoffA.tgz` 上传到
  `/project/tma1/ndnsf-di/source-bundles/`。
当时计划用该 handoff 从 NAC 重新封存。现有配套父制品和执行顺序见当前检查点及 P4。

2026-12-02 18:55 -06:00：native 制品的三项输入已备齐两项2026-12-02 18:55 -06:00：native 制品的三项输入已备齐两项：
- **Rust 1.90.0 已隔离安装**到 `/tmp/rust190/prefix`（用官方 cargo/rustc/rust-std 归档的
  `install.sh --prefix=… --disable-ldconfig`；`rustc 1.90.0 (1159e78c4 2025-09-14)`、
  `cargo 1.90.0 (840b83a10 2025-07-30)`），未改动系统 `/usr/bin` 的 1.75.0；
- **ONNX 源码已按 pin 取到** `/tmp/onnx-src`（`HEAD=b8baa8446`，147 MB）。
还剩 tokenizer crate 的 `cargo vendor`（需用 1.90 的 cargo + 独立 CARGO_HOME），之后即可跑
`prepare-native-build-inputs.py` 产出 `onnx.tar`/`vendor.tar` 与新的 `native-inputs.json`。

2026-12-02 18:40 -06:00：生成 native 制品所需的三项输入已核对清楚2026-12-02 18:40 -06:00：生成 native 制品所需的三项输入已核对清楚：
- 本机 `rustc/cargo` 是 **1.75.0**，而 `native-inputs.rustVersion=1.90.0` → 需用已下载的官方
  cargo/rustc/rust-std `1.90.0` 安装包装到独立前缀（`--rust-prefix`）；
- ONNX 源码需 pin 到 **`b8baa8446686496da4cc8fda09f2b6fe65c2a02c`**（`onnxRevision`）；
- tokenizer crate 的 `Cargo.lock`/`Cargo.toml` 摘要已给出，需 `cargo vendor` 到独立 CARGO_HOME
  （`--cargo-home`）。
三步齐备后才能跑 `prepare-native-build-inputs.py` 产出 `onnx.tar`/`vendor.tar`，随后
`prepare` → `--complete-nac-abe` → `prepare-runtime` → 候选构建。

2026-12-02 18:30 -06:00：`onnx.tar`/`vendor.tar` 的生成入口已找到2026-12-02 18:30 -06:00：`onnx.tar`/`vendor.tar` 的生成入口已找到：
`prepare-native-build-inputs.py --onnx-source <ONNX 源码目录> --rust-archives <rust tar 目录>
--rust-prefix <已安装的 rust 1.90 工具链> --cargo-home <含 vendored crate 的 CARGO_HOME>
--crate <tokenizer crate> --output <native 目录>`，它会打包 `onnx.tar`、`vendor.tar` 并重算
`native-inputs.json`。本机检查：`deps/` 下**没有** onnx 源码目录、`which rustc cargo` 为空、
`~/.cargo/registry` 不存在。因此生成这两个 tar 还需要：ONNX 源码、Rust 1.90 工具链安装、
以及 tokenizer crate 的 cargo vendor 结果——这是一整段宿主准备流程，本会话无法完成。

2026-12-02 18:20 -06:00：Rust 工具链已解决，剩两个 native 制品2026-12-02 18:20 -06:00：Rust 工具链已解决，剩两个 native 制品：
- 从 `https://static.rust-lang.org/dist/2025-09-18/` 取得 cargo/rustc/rust-std `1.90.0`，
  三者 sha256 与 `native-inputs` 声明**逐一相符**（cargo `9853db03…`、rustc `48c2a42d…`、
  rust-std `663f4ab7…`）；
- `--native-inputs` 需要的是**目录**（不是 json 文件），文件名必须与 `nativeBuild.files` 的键一致；
- 随后报 `HANDOFF_NATIVE_DIGEST:onnx.tar` → 说明还缺 `onnx.tar`（ONNX 源码）与 `vendor.tar`
  （Rust crate vendor 包），两者需由维护的准备步骤生成或从历史 handoff 取回。

2026-12-02 18:05 -06:00：`prepare` 的输入链基本打通2026-12-02 18:05 -06:00：`prepare` 的输入链基本打通，最后卡在 Rust 工具链归档：
- 需要 **v1 开发 lock**（`ndnsf-development-lock-v1`，四仓库 + 5 个 wheel）；仓库里已有
  `Experiments/TigerCluster/development-handoff.lock.json`，把 `repositories.ndnsf.revision` 改成
  `4e6852cc39cc…`、`wheels` 换成按 `REQUIRED_WHEELS` 下载的 5 个（pybind11 2.13.6、python-ndn 0.3、
  pygtrie 2.5.0、aenum 3.1.17、pycryptodomex 3.23.0），得到 `/tmp/lock-v1.json`；
- 依赖仓库必须干净：`HANDOFF_CHECKOUT_DIRTY` 用 `git clone --no-hardlinks` 到 `/tmp/dc/{nac,svs,nsd}`
  解决（各自 HEAD 5ed23e6 / 9f2d8a4 / 375a35c，worktree 干净）；
- 最终报 **`HANDOFF_NATIVE_DIGEST:cargo-1.90.0-x86_64-unknown-linux-gnu.tar.xz`**：native-inputs 声明的
  Rust 工具链归档缺失/摘要不符。这是候选构建当前唯一的缺失外部制品。
另：`ndnsf-0.1.0-cp38-cp38-linux_x86_64.whl`（27,963,594 B，sha256 `7377c9f2…`）已产出，
但 `prepare` 需要的是 5 个依赖 wheel（不是它），两者都记录在案。

2026-12-02 17:45 -06:00：**host 控制 wheel 已产出**2026-12-02 17:45 -06:00：**host 控制 wheel 已产出**（这是候选 handoff 的最后一块拼图）：
- 一次性 venv `/tmp/wheelvenv`（pybind11 3.0.4 + setuptools + wheel），未改动宿主环境；
- 关键口径：`NDNSF_GLOBAL_NATIVE_DIGESTS` 要的是**不带 `sha256:` 前缀的十六进制**（`setup.py:235-239`
  直接比 `expected.get(name)` 与纯 hex），带前缀会报 `digest mismatch`；
- 不能在 `pip wheel .`（临时副本）里构建：扩展要按仓库根解析
  `NDNSF-DistributedInference/cpp/...` 头文件；改为在 `pythonWrapper/` 就地
  `setup.py bdist_wheel`，成功产出
  `/tmp/host-wheels/ndnsf-0.1.0-cp38-cp38-linux_x86_64.whl`，**27,963,594 B**。
下一步：把该 wheel 的文件名/摘要写入 handoff lock 的 `wheels`，跑 `prepare`（四 workspace）生成
声明 NAC 归档的 handoff → `--complete-nac-abe` → `prepare-runtime` → `build-local-sif --build-only`。

2026-12-02 17:30 -06:00：pybind11 用**一次性 venv** 解决2026-12-02 17:30 -06:00：pybind11 用**一次性 venv** 解决（`/tmp/wheelvenv`，不动宿主环境），随后 wheel
构建进入项目自身的校验：`NDNSF_GLOBAL_NATIVE_DIGESTS is required` → 按 `pythonWrapper/README.md:80-86`
用 `/usr/local/lib` 的两份 .so 计算并导出后，报 **`NDNSF global library digest mismatch:
libndn-service-framework.so`**。说明 `setup.py` 的期望摘要不是"对 `libndn-service-framework.so`
当前字节做 sha256"，而是按安装闭包/符号链接目标或安装清单计算。下一步需要读
`pythonWrapper/setup.py` 里该摘要的生成/比较规则，按同口径导出 env；之后才能产出
`ndnsf_di-*.whl` 并写入 lock 的 `wheels`。

2026-12-02 17:15 -06:00：host wheel 构建在本机受阻于缺少构建依赖2026-12-02 17:15 -06:00：host wheel 构建在本机受阻于缺少构建依赖：`pythonWrapper/` 有
`pyproject.toml`/`setup.py`，但 `python3 -m pip wheel --no-deps .` 在隔离环境里失败，
`--no-build-isolation` 时报 **`ModuleNotFoundError: pybind11`**；`/opt/venv`、`/usr/bin/python3.11`
与用户 site-packages 都没有 pybind11。因此 wheel 只能二选一：
①在维护的宿主环境里安装 `pybind11`（环境变更，需授权）；
②直接用**已有 wheel**（若历史 handoff 或 `dist/` 里保留了 `ndnsf_di-*.whl`）——本轮未找到。
在此之前 NAC handoff 与候选 SIF 都无法产出。

2026-12-02 17:05 -06:00：`prepare` 的 wheel 前提核实2026-12-02 17:05 -06:00：`prepare` 的 wheel 前提核实——`prepare-development-handoff.py:84-92` 对 `prepare`
（非 runtime）要求 lock 里的 `wheels` **非空**且每项 `filename` 形如 `*.whl`；而
`Experiments/TigerCluster/base-runtime.lock.json` 与 bundle 的 `base-maintenance-input-dependency-lock.json`
的 `wheels` 都是空（bundle 的 lock 甚至没有该键）。因此生成"声明了 NAC 归档"的 handoff，前置是：
①构建 host 控制 wheel（`ndnsf_di` 等）并写入 lock 的 `wheels`（本树未见现成 wheel 构建脚本）；
②再用该 lock 跑 `prepare`（四 workspace + wheels）→ 得到 NAC 声明的 handoff；
③`--complete-nac-abe` 封存 NAC → 重跑 `prepare-runtime` → `build-local-sif --build-only`。
在此之前候选 SIF 无法产出，T007 的 GPU 资格也无法开始。

2026-12-02 16:50 -06:00：NAC 封存两次被 handoff 完整性校验挡住2026-12-02 16:50 -06:00：NAC 封存两次被 handoff 完整性校验挡住，机制已清楚：
- 315156（整目录复制 bundle 的 `base-maintenance-input-r1`）→ `HANDOFF_UNEXPECTED_FILE`
  （目录里的 `base-sdk.json`/`dependency-lock.json`/`runtime.def.in` 不在 handoff 声明集合内）；
- 315157（只放 `handoff.json` + `native/native-inputs.json` + `source/{source-seal.json,workspace.tar}`
  + 额外 `source/nacAbe.tar`）→ 仍 `HANDOFF_UNEXPECTED_FILE`：说明 bundle 里的 `handoff.json`
  **本身不声明** `source/nacAbe.tar`，而 NAC 完成流程要求该文件被声明。
因此 NAC 层不能靠拼装现有文件完成；必须生成**声明了 NAC 归档**的 handoff，即用
`prepare-development-handoff.py prepare`（四个 workspace + wheels，本机 git 与 deps 都具备）产出，
再走 `--complete-nac-abe`。这一步尚未执行。

2026-12-02 16:35 -06:00：**定位到候选 handoff 的真正原因2026-12-02 16:35 -06:00：**定位到候选 handoff 的真正原因——base 的 NAC 源文件摘要与本分支不一致**：
- `prepare_runtime` 要求 seal 的 `dependencies` 为空（带依赖会被拒），因此我改用"仅 workspace"的
  seal（`rev=4e6852cc39cc…`，1056 个文件）；
- 随后报 `HANDOFF_NAC_SOURCE_MISMATCH:scripts/stack_sources.py`：`prepare-development-handoff.py:153-161`
  会把 `patches/nac-abe/*.patch`、`scripts/stack_sources.py` 等与 base SDK 的
  `nac.sourceFiles` 逐文件比对。当前 base 的 SDK 来自历史 bundle（spec220 时代的 NAC），而
  t007 分支的 NAC 补丁已更新，两者天然不等。
结论：候选构建的前提是**先为当前分支封存 NAC 层**，即对已登记的 base 跑
`build-base-sif.py --complete-nac-abe <bundle/base-maintenance-input-r1>`（该 handoff 在 bundle 内），
使 base SDK 的 `nac.sourceFiles` 与本分支一致；再重跑 `prepare-runtime` + `build-local-sif --build-only`。
这是机制要求，不是路径问题。

2026-12-02 16:20 -06:00：候选 handoff 又排除三种做法2026-12-02 16:20 -06:00：候选 handoff 又排除三种做法，剩一个明确原因：
- 315150：在作业内跑 `prepare-local-sif-source.py` 生成 seal 失败——计算节点**没有 `git`**
  （`FileNotFoundError: 'git'`），所以 seal 必须在有 git 的机器上生成；
- 315152：把本机 seal 的归档按原绝对路径放回 `/tmp/seal2/`，`--workspace` 用 git archive 解包树 →
  `HANDOFF_RUNTIME_SOURCE_CHANGED`（seal 记录的源码身份与 git-archive 树不一致）；
- 315153：`--workspace` 改用 seal 自己的 `workspace.tar` 解包树 → 仍 `HANDOFF_RUNTIME_SOURCE_CHANGED`，
  说明 seal 记录的源码摘要不是对 `workspace.tar` 解包树重算的那个（可能按工作树逐文件+模式计算）。
下一步：读 `prepare_runtime` 里源码身份的算法（`prepare-development-handoff.py` 的 seal/runtime 校验段），
按它的口径重新生成 seal（本机有 git），或在 seal 里带上它期望的 workspace 摘要；在这之前不再盲试。

2026-12-02 16:00 -06:00：候选构建已推进到 handoff 阶段2026-12-02 16:00 -06:00：候选构建已推进到 handoff 阶段，四次失败各自暴露一处前置（均已定位）：
- 315122：workspace.tar 解包后没有正确的仓库根（脚本报找不到 `prepare-development-handoff.py`）；
- 315133/315143：`find -maxdepth 2 -name wscript` 命中的是 `examples/wscript`；改为"目录含
  `Experiments/`"后确定根为解包目录本身；
- 315144：host 工具不在 seal 的 workspace.tar 里（seal 只打包运行期所需子集），改为从完整源码
  归档取工具、`--workspace` 仍指向 seal 解包目录；随后报
  `LOCAL_SIF_SOURCE_ARCHIVE_PATH_MISMATCH:nacAbe`（seal 内记录的是本机 `/tmp/seal2/...` 路径）；
- 315148：在作业内把 seal 的路径改写为上传目录后，报
  `LOCAL_SIF_SOURCE_ARCHIVE_MISSING:workspace` —— 说明 seal 期望的归档**命名/相对路径**与上传目录不同，
  需要在 Tiger 上**原生生成 seal**（deps 也上传），而不是本地生成后改写路径。
下一步（明确）：把 `deps/NAC-ABE-…`、`deps/ndn-svs-…`、`deps/NDNSD-…` 上传到
`/project/tma1/ndnsf-di/source-bundles/`，在**作业内**用 `prepare-local-sif-source.py` 生成 seal，
再 `prepare-runtime` + `build-local-sif.sh --build-only`；这样 seal 内路径与归档位置天然一致。

2026-12-02 15:40 -06:00：`prepare` 的 wheel 契约已查明2026-12-02 15:40 -06:00：`prepare` 的 wheel 契约已查明——它不做构建，只**打包**：读取
`Experiments/TigerCluster/base-runtime.lock.json` 里的 `lock["wheels"]` 列表，要求 `--wheels` 目录里
存在同名 wheel 文件并记录摘要。因此候选 seal 的前置是：①四个 workspace（本机 deps 已有）；
②该 lock；③lock 列出的 wheel 产物（需先由维护的 host 构建产出）。已从 Tiger 取回
`native-inputs.json`（924 B）备用。下一步：确认 lock 里要求的 wheel 文件名是否已存在于本机
（`dist/` 或 wheel 构建目录），缺则用维护的 wheel 构建步骤生成，再跑 `prepare`。

2026-12-02 15:30 -06:00：**依赖源码在开发机上有**2026-12-02 15:30 -06:00：**依赖源码在开发机上有**，候选 seal 可在本机生成后上传：
`deps/NAC-ABE-5ed23e68…`、`deps/ndn-svs-9f2d8a47…`、`deps/NDNSD-375a35c5…`（其中 NDNSD 的仓库根是
`deps/NDNSD-375a35c5…/ndnsd`、ndn-svs 的是 `deps/ndn-svs-9f2d8a47…/ndn-svs`）。下一步命令（本机执行、
只读源码、产物写 /tmp）：
```
python3 Experiments/TigerCluster/adapters/slurm-apptainer/scripts/prepare-development-handoff.py prepare \
  --lock <base-runtime.lock.json> \
  --ndnsf-workspace /home/ndn/NDN/NDN_Service_Framework-t007 \
  --nac-abe-workspace deps/NAC-ABE-5ed23e68… \
  --ndn-svs-workspace deps/ndn-svs-9f2d8a47…/ndn-svs \
  --ndnsd-workspace deps/NDNSD-375a35c5…/ndnsd \
  --wheels <host 控制轮目录> --native-inputs <bundle native-inputs.json> --output /tmp/seal-4e6852cc3
```
再把 seal 与 `workspace.tar` 上传，配合已登记的 `ort-1.31.1-tok-084bd666…` 父镜像走
`prepare-runtime` → `build-local-sif.sh --build-only`。

2026-12-02 15:20 -06:00：候选 SIF 的前置输入核对2026-12-02 15:20 -06:00：候选 SIF 的前置输入核对——`prepare-development-handoff.py prepare` 需要四个
workspace（ndnsf、nac-abe、ndn-svs、ndnsd）加 wheels；Tiger 上
`find /project/tma1 -maxdepth 3 -type d -iname 'nac-abe*'|'ndn-svs*'|'ndnsd*'` **无结果**（这些依赖
源码不在项目盘）。`prepare-runtime` 只需 ndnsf 源码 + `--base-sdk` + `--native-inputs` + `--source-seal`，
但 `--source-seal` 需要一个已封存的 seal（`source-seal.json` + 相邻 `workspace.tar`），而现有 bundle 里的
seal 对应旧源码，不能用于 `4e6852cc3`。因此候选构建还有两个可选实现路径：
1. 在本地生成 `4e6852cc3` 的 seal（`prepare` 需要四个 workspace，本机是否有 nac-abe/ndn-svs/ndnsd
   需另查），再把 seal + workspace.tar 传上去；
2. 用 `build-sif-app.py`（旧的应用层构建器）直接以登记 base 为父、源码 workspace 为输入构建候选。
在选定前不提交候选构建，以免产出无法复现的镜像。

2026-12-02 15:05 -06:00：**可用的候选父镜像已登记**2026-12-02 15:05 -06:00：**可用的候选父镜像已登记**（含 tokenizer 桥 + ORT 1.31.1）：
- 作业 315113：`header → tokenizer → 应用元数据修复 → ORT 1.31.1`，`metadata_rc=0`、`ort_rc=0`
  （构建成功；我的 Python 版本探针再次误判，已确认为判据错误）；
- 登记产物：`artifacts/base/ort-1.31.1-tok-084bd666…/base.sif`，
  **4,081,475,584 B**，`sha256:084bd666b512e7988faa91b37ae7b2089981bd1b50b9468de562f908c1c0d45b`，
  只读（0444），`manifest.txt` 记录 `ORT_CPP_CPU_IDENTITY_PASS 1.31.1` 与容器内
  `dependency-sdk.py verify` 通过（tokenizer 探针 legacy-ascii/unicode/byte-fallback 均 PASS）；
- 另有一个不含 tokenizer 的父镜像 `ort-1.31.1-39c1594a…`（4,071,288,832 B，作业 315093），留作对照；
- 链路上 **NAC 仍未参与**（其历史构建记录为 FAIL），这点在 manifest 与本文档都写明。

2026-12-02 14:40 -06:00：候选 SIF 的入口已确认2026-12-02 14:40 -06:00：候选 SIF 的入口已确认（下一步机械执行，无需再探索）：
- 先用 `prepare-development-handoff.py prepare-runtime` 把分支源码封装到指定 base 上：
  `--workspace <解开的源码目录> --base-sif <本次 ORT1.31.1 base.sif> --base-sdk <bundle/base-sdk.json>
   --native-inputs <bundle/base-maintenance-input-r1/native/native-inputs.json> --output <handoff>
   [--source-seal <seal>]`；
- 再用维护的 `build-local-sif.sh --definition <handoff 渲染出的 def> --sif <out> --record <json>
   --source-seal <seal> --build-only --apptainer <1.5.3> --expected-apptainer 1.5.3`
  产出 `BUILT_UNQUALIFIED` 候选（其帮助文本已写明"必须 1.5.3"）；
- GPU 验收顺序见当前 P4。该历史提案的 0.6B GPU 前置已被当轮范围决定取代。
补充：`build-local-sif.sh` 的帮助文本本身已经警告登录节点版本差异，与我写入 `AGENTS.md` 的规则一致。

2026-12-02 14:20 -06:00（本地 12-02 00:20 -06:00）：**ORT 1.31.1 的 base SIF 已经产出**2026-12-02 14:20 -06:00（本地 12-02 00:20 -06:00）：**ORT 1.31.1 的 base SIF 已经产出**（作业 315093）：
- 路径 `runs/s235-ort-meta-1796189981/out2-1796191338/base.sif`，**4,071,288,832 B**；
- 两阶段都 PASS：`BASE_APPLICATION_METADATA_REPAIR`（parent `0620c532…`）与
  `BASE_DEPENDENCY_SDK`（manifest `74dce91b…`）；
- 构建日志出现 **`ORT_CPP_CPU_IDENTITY_PASS 1.31.1`**（两次），即容器内 C++ SDK 身份为 1.31.1。
- 注意：该 base 的**Python 包仍是 1.20.0**（`/opt/venv` 的 `onnxruntime` 未随之升级），所以我的
  `import onnxruntime` 探针返回 1.20.0 并把脚本判成 `ort_probe_failed`；这是**判据用错**（应以
  `dependency-sdk.py verify`/C++ 身份行为准），不是构建失败。`ort_rc=0` 本身是成功的。
- 链路（本路径）：legacy `8ebfc464…` → header 修复（`s235-ort-base7` 的 header.sif）→ 应用元数据修复
  → ORT 1.31.1 升级；**未经 tokenizer/NAC**（NAC 历史记录为 FAIL）。

2026-12-02 22:20 -06:00：按审计建议追查 304428/304429 的收据后确认2026-12-02 22:20 -06:00：按审计建议追查 304428/304429 的收据后确认——**NAC 层当年就是失败的**：
`source-bundles/spec235-3feb4f369c56/nac-base-r1/build-record.json` 的
`status=FAIL`、`sifBytes=null`、`sifSha256=null`，其 `parentBytes=4,291,575,808`、
`parentSha256=b81e71a9…`。也就是说历史链在 NAC 处没有产出；后来可用的 ORT 基镜像
（4,291,575,808 B、`8bb0b26c…`）并非由这条 NAC→ORT 路径得到，而是另一条路线（304428 的
tokenizer 层之后的 ORT 升级）。因此：
- 我按 `nac-base-r1/base.def` 重放 NAC 必然复现当年失败，不是"父镜像丢失"造成的唯一原因；
- 恢复应改为：以 304428 的 tokenizer 产物为父层直接做 ORT 升级（跳过 NAC），或在 spec220 线上
  重新生成 NAC 所需父层再升级；这两条都还不等价于历史成功链，需以 315043 已产出的
  `header.sif`/`tokenizer.sif` 为起点试 `--upgrade-onnxruntime`。

2026-12-02 22:05 -06:00（时间戳更正：此前几条本地时标写成了 UTC 日期，实为 12-01 22:0x -06:00）：
只读搜索在**所查范围**内未找到 spec220 父镜像（Tiger `find /project/tma1 -maxdepth 4 -path "*spec220*"`
与 `-maxdepth 5 -name base.sif -size +3G`；本机 `find /home/ndn /opt /tmp -maxdepth 4 -name "*.sif" -size +1G`）——
**不能据此断言"不可恢复"**，应按 304428 的成功收据追查其实际输入。收到的审计补充：315043 的 NAC 失配
是因为我把 `nac-base-r1/base.def` 的 `From:` 直接改指新 tokenizer.sif，**未先比对父 SDK 摘要**；正确做法是
从 304428 的逐层产物摘要恢复真实输入。以下原始记录保留，但"不可恢复"应读作"所查范围未找到"：

2026-12-02 13:05 -06:00：只读搜索未找到 spec220 父镜像：
- `/project/tma1` 下 `spec220*` 只剩源码/锁文件（`wan271-cuda-308265/repo360/...` 的
  `spec220-onnx-reference-oracle.*`、`cache/qwen36-27b-huggingface/.spec220-source.lock`），没有镜像；
- 全盘 `base.sif`（>3 GB）只有 **`source-bundles/spec235-3feb4f369c56/legacy-parent-transfer/base.sif`**
  （4,087,824,384 B，`8ebfc464…`，ORT 1.20.0）；
- 本机同样没有 `.sif`（只有 `build/spec220-*` 的编译产物与示例源码）。
因此 (A′-1) 不可行：没有与 NAC 层 `SDK_NAC_PARENT_MANIFEST` 匹配的父镜像，(A′) 无法在本环境复现；
(B′) 虽可用 legacy base 构建候选，但其 ORT 1.20.0 与冻结 27B 图所要求的 GQA 语义（1.31.1 的
`total_sequence_length` 第七输入）不一致，推理会在接纳阶段被拒，仍拿不到 TP/Hybrid 数据。

结论：T007 的 Tiger 资格被一个**已丢失的外部制品**卡住（spec220-ort-base-r1/output-r2/base.sif
或等价的、带匹配 SDK manifest 的 ORT ≥1.31 基镜像），这不是代码或调度问题。

2026-12-02 12:55 -06:00：按历史 def 逐层重建取得实质进展2026-12-02 12:55 -06:00：按历史 def 逐层重建取得实质进展，并定位到最后的硬缺口：
- 315043（`unshare -r apptainer build`**不带** `--fakeroot`）跑通了两层：`header_rc=0`、
  `tokenizer_rc=0`（tokenizer 层含 Rust 编译，整作业约 7 分 47 秒）；
- `nac_rc=255` 失败于 `ValueError: SDK_NAC_PARENT_MANIFEST` —— NAC 层的 `nac_contract` 要求父镜像的
  SDK manifest 与它记录的值一致，而历史父镜像是 **`spec220-ort-base-r1/output-r2/base.sif`
  （已不存在）**，改用 tokenizer 输出后不再匹配。
- 操作结论：本环境可用 `unshare -r` + `apptainer build`（**不带** `--fakeroot`）；带
  `--fakeroot` 会因 `newuidmap` 不归 root 所有而失败。
因此复现 ORT 1.31.1 base 的最后外部前置是：**恢复 `spec220-ort-base-r1/output-r2/base.sif`**，
或提供与 NAC 层 `SDK_NAC_PARENT_MANIFEST` 匹配的父镜像；否则只能走 (B′)（持久 ORT 1.20 base，
但与历史 27B 结果不可对照）。

2026-12-02 12:35 -06:00：历史链的**定义文件仍在、但中间 SIF 已被删**，这是可复现性的真正缺口：
- `header-base-r2/base.def` → `From: …/legacy-parent-transfer/base.sif`（**仍在**）✅；
- `tokenizer-base-chain-r1/base.def` → `From: …/header-base-r2/base.sif`（**已不存在**，该目录只剩
  base.def/build.log/build-record.json/inputs）；
- `nac-base-r1/base.def` → `From: …/spec220-ort-base-r1/output-r2/base.sif`（**已不存在**）。
因此不能用历史 def 直接连续构建；必须逐个把这些 `From:` 重新指向**本次重生成的上一阶段 SIF**，
每阶段构建后用 `sha256sum` 记录，并按 `header → tokenizer → NAC →（元数据修复）→ ORT` 的顺序推进。
这些 def 的 %post 自带当年 `base-runtime.py`/`dependency-sdk.py`（bundle `inputs/` 内），所以不会触发
新脚本的严格检查——这正是能绕开上一条"互锁"的路径。

2026-12-02 12:25 -06:00：**发现版本错配**（这是本轮关键结论）：315041 的 stage1
（`--repair-application-metadata`）报 `APPLICATION_HEADERS_IN_BASE`，而 315040 的 stage1
（`--repair-framework-headers`）报 `APPLICATION_METADATA_IN_BASE` —— 两个方向互相要求对方先完成，
形成死锁。原因是：我用的 `base-runtime.py` 来自当前分支（`4e6852cc3`）的新版校验，而
2026-11-22 的 304415 用同一 legacy parent（`8ebfc464…`）做 header 修复时**成功**，说明当时的
`base-runtime.py` 没有这条"应用元数据必须已移除"的检查。
因此正确复现方式不是用分支里的新脚本，而是用 **bundle 内的历史 handoff 脚本**：
`source-bundles/spec235-3feb4f369c56/header-base-r2/inputs/base-runtime.py`
（304415 记录的摘要 `f5abf301d0906006314411cbee87b0dc63380210f861adff36be14702de600e7`），
并按 `base-maintenance-input-r1/` 的 handoff 顺序执行。下一步据此重跑，而不是继续调检查顺序。

2026-12-02 12:15 -06:00：审计指出的两点已核实并纠正：
1. **未发生自动发布**：`/project/tma1/ndnsf-di/artifacts/base/` 至今**不存在**（我所有作业都在
   rc≠0 时退出，发布分支从未执行）。但"成功即自动落共享目录"的设计确实不该保留，后续改为
   "作业内暂存 + 显式提升"，且提升前由用户确认。
2. **阶段顺序更正**：315040 的 stage1（header 修复）仍报
   `APPLICATION_METADATA_IN_BASE:/opt/venv/bin/ndnsf-di`，说明 header 修复本身也验证应用元数据
   已移除。因此正确顺序是**先应用元数据修复、再 header 修复、最后 ORT 升级**（我此前写反）。
3. 审计另指出"用修复后 SIF 覆盖 lock 的 parentBytes/parentSha256 会弱化身份链"——接受：
   后续改为**保留冻结 lock 不动**，另写一份 chain 记录（legacy parent → 各阶段 digest 与
   bytes），builder 用的阶段 lock 从 chain 记录生成并标注 derived。
4. ORT 包来源混合（头文件取自本机 CPU 安装、库取自 GPU wheel）——接受为待证风险；缓解方式：
   记录两者 provenance，并在容器内用 builder 自带 probe 与 `import onnxruntime` 验证版本/ABI。

2026-12-02 12:05 -06:00：(A′) 的链式顺序已被实测确认，并推进到"第 4 层"：
- 315014/315016/315018：补齐 ORT/CUDA 厂商归档后，builder 通过 lock/parentSdk 校验（
  `parent=8ebfc464…`、`parent_sdk=fe85e2cc…`），进入 `%post`；先在 `lib/pkgconfig` 缺失处失败
  （已补），再在 `libonnxruntime.so.1` soname 缺失处失败（已补 `so.1`/`so` 双符号链接）。
- 315018 的新失败：`APPLICATION_HEADERS_IN_BASE:/opt/ndnsf-di/current/include/NDNSF-DistributedInference`
  —— 证明**必须先做 header 修复**（正是 304411/304415 那一步）。
- 315035（header 修复 + ORT 两阶段）：stage1 失败于
  `APPLICATION_METADATA_IN_BASE:/opt/venv/bin/ndnsf-di` —— 证明顺序还必须包含**应用元数据修复**
  （`--repair-application-metadata`），与 304429 记录的历史链一致。
因此完整顺序是：framework header 修复 → 应用元数据修复 →（tokenizer/NAC 完成层，如父 base 缺省）→
ORT 1.31.1 升级，每层各自一个 output 与 lock。已确认 bundle 内仍有
`base-maintenance-input-r1/`（handoff.json + source + native）与 `nac-parent-r1.lock.json`、
`tokenizer-handoff-chain-r1/dependency-lock.json` 可供后续层使用。

2026-12-02 11:20 -06:00：(A′) 执行到"输入包"这一层，得到两个确定结论：
1. **builder 的 root 门槛已解决**：为 `build-base-sif.py` 加了 `require_root_namespace()`
   （非 root 时自动 `unshare -r` 重新执行，带 `NDNSF_BASE_NS_WRAPPED` 防循环；无可用 userns 时报同名错误），
   并给 `NDNSF_DI_WORKSPACE` 默认值 `<output>.work`、把 `BASE_OUTPUT_EXISTS_OR_PARENT_MISSING`
   拆成两个具名错误、在 `--help` 写明契约；新增 `tests/python/test_build_base_sif_root_namespace.py`
   4 例全过。提交 `4e6852cc3`。作业 315011（用修好的脚本）已越过 euid/workspace/output 三项检查。
2. **下一处真实缺口是 ORT/CUDA 输入包**：`dependency-sdk.py` 的 `verify_onnxruntime_inputs` 要求
   `onnxruntime-upgrade.lock.json`（schema `ndnsf-ort-upgrade-v1`），其中 `onnxRuntimeCpp` 与
   `cudaRuntime` 两个**厂商归档**各需 `{filename, sha256, bytes, version}`，且 `parentSha256` /
   `parentSdkSha256` 必须匹配父 base 的 SIF 与 `/opt/ndn-base/manifest/dependency-sdk.json`。
   我上传的只是安装树（`/opt/onnxruntime-1.31.1`），既缺 lock，也没有 CUDA runtime 归档
   （本机无 `libcudart.so*`/CUDA 运行包）。因此 (A′) 还需要：①ORT 1.31.1 的**厂商发布 tarball**
   （单根目录）；②配套的 **CUDA runtime 归档**；③按父 base 计算的 `parentSha256`/`parentSdkSha256`。
   这三样在 Tiger 与开发机上都没有现成文件，需用户提供历史构建所用归档，或授权我从厂商渠道获取。

2026-12-02 10:55 -06:00：(A′) 已开始执行，取得三项硬事实（Tiger 侧，只读与两次失败构建）：
1. **ORT 1.31.1 安装已就位**：把本机 `/opt/onnxruntime-1.31.1` 打包为 11,413,835 B
   （`sha256:c4b47e79acf3ea518df98675…`）上传到
   `/project/tma1/ndnsf-di/bundles/ort-1.31.1-install.tar.gz`，两端摘要一致；
2. **持久 base 的实际内容**（诊断作业 314994，COMPLETED）：apptainer 1.5.3-3.el8（路径
   `~/.local/opt/apptainer-1.5.3-spec217/bin/apptainer`）；base 内 `/opt/venv` 的 **ORT 是 1.20.0**，
   manifest 目录含 `dependency-sdk.py/base-runtime.py/compiler.json/python-routes.json` 等——
   证实"持久 base 是 ORT 升级前"的判断；
3. **builder 契约**（两次真实失败，314995/314998）：`build-base-sif.py` 的完成模式互斥
   （`BASE_COMPLETION_MODE_CONFLICT`，upgrade 不能与 repair/tokenizer/nac/dependency 同时给）；
   单独 `--upgrade-onnxruntime` 时进入 `reseal_base`，而该路径要求 **euid==0**
   （`BASE_REPAIR_ROOT_NAMESPACE_REQUIRED`）且需与父镜像字节/摘要匹配的 `--lock`
   （默认 `DEFAULT_LOCK`，另有 `--lock` 参数）。
因此下一步是：在 `apptainer exec --fakeroot` 的 root 命名空间里运行该 builder，`--lock` 指向
`source-bundles/spec235-3feb4f369c56/base-maintenance-input-r1/dependency-lock.json`（或该 bundle
内的对应 lock），仅用 `--upgrade-onnxruntime`，产物落到
`artifacts/base/ort-1.31.1-<digest>/` 并 chmod 444。

2026-12-02 10:40 -06:00：(A′) 的最后一项前置已查明——`onnxruntime-upgrade.def.in` 是
`Bootstrap: localimage`，`%files` 需要 `@INPUT@/onnxruntime`（一份 ORT 1.31.1 安装/发行目录）
与 `dependency-sdk.py`、`base-runtime.py`；Tiger 上既无该目录也无缓存
（`find -iname '*onnxruntime*1.31*'` 为空）。因此 (A′) 的完整前置为：①取得 ORT 1.31.1 发行包并解到
作业可见路径；②以持久化 `8ebfc464…` base 为父层依次跑 tokenizer → NAC → 元数据修复 → ORT 升级
四层；③用升级后的 base 构建 `7a81fa46a` 候选。该流水线需要网络获取 + 四次 4.1–4.3 GB 层构建，
必须在有完整上下文与授权窗口时执行；本轮不启动，以免产出不可复现候选。
（两者都在 suite `Spec182NativePlanning` 下；按顶层名过滤会报 "no test cases matching filter"，需带 suite 前缀。）
这说明 27B 的两类注意力区域（GQA 的门控投影分片 + 持久 head、线性注意力的 rank-local 卷积与递归状态）
在生产 transform 入口上有可执行的定向证据；仍缺的是真实 27B 图上的整图执行与 Tiger 资格。


2026-12-02 08:30 -06:00：**项目盘额度扩大**。用户告知 `tma1` 在 iTiger 项目盘现有 **1 TB**
可用；只读实测：`df -h /project` → `itigercage-ibnet:/project` 900T/已用 76T/可用 825T（9%），
`/project/tma1/ndnsf-di` 148G，集群未提供 `lfs`/`repquota` 输出（1 TB 为用户授予口径）。
此前 EDQUOT 失败（304418、304585–304592、304658–304663）所记"项目盘写满"约束据此放宽，但
每次大写入仍须实测空间、不得沿用旧峰值账本。已更新 `plan.md` 的存储段（第 5 条 + 暂存段）。


2026-11-22 03:45 -06:00：Spec235分支技能提交 `29e409c7d`。显式账号 `tma1@itiger` 登录成功。
[资源快照](../../evidence/spec235-tiger-access-20261122.log) 显示匹配型号的GPU曾有未分配GRES，尚未获配或验证显存。
源码归档 SHA256 `3feb4f369c560369899b96b18c1c061fa61519eb4d20a49151a821bb857cc21a`
及 seal 已在 Tiger `/project/tma1/ndnsf-di/source-bundles/spec235-3feb4f369c56`。
基镜像为历史 `spec220-ort-base-r1/output-r2/base.sif`，交付入口在计算节点核验实际依赖。

| 作业 | 结果 | 首边界或后续 |
| --- | --- | --- |
| [304404](../../evidence/spec235-tiger-build-r1-submit.log) | FAILED 1:0，itiger11 | 计算节点无 `/scratch/tma1`，在校验归档、构建前停止。 |
| [304405](../../evidence/spec235-tiger-build-r2-submit.log) | FAILED 4:0，itiger11 | 独占临时目录容量检查及归档摘要通过。重试脚本误将历史依赖路径从r17替换成r27，交接拒绝 `HANDOFF_RUNTIME_INPUT_MISSING`。 |
| [304406](../../evidence/spec235-tiger-build-r3-submit.log) | FAILED 4:0，itiger11 | 计算节点验证归档成功。基镜像因 `HANDOFF_NAC_SOURCE_MISMATCH:packaging/host-dependencies.lock.json` 被拒绝。 |
| [304407](../../evidence/spec235-tiger-model06-r1-submit.log) | COMPLETED 0:0，itiger10 | 冻结0.6B INT4准备完成，清单SHA256 `991d39314130f6161740424202c030a8087fbf1f1014b4aaa232dc8c2a3b8d29`。模型在 `/project/tma1/ndnsf-di/models/qwen3-0.6b-int4-v1-spec235`。 |
| [304408](../../evidence/spec235-tiger-nac-base-r1-submit.log) | FAILED 1:0，itiger10 | NAC归档与交接校验通过。父层已有NAC封存，维护工具拒绝 `SDK_NAC_OUTPUT_EXISTS`。 |
| [304409](../../evidence/spec235-tiger-model4-r1-submit.log) | COMPLETED 0:0，itiger10 | 4B INT4/FP16资产封存在 `/project/tma1/ndnsf-di/models/qwen3-4b-q4f16-v1-spec235`，清单SHA256 `5fa08b18d066b6e47d71d7f48160fbde30005a6b7aaf92b43d3853bcab73d5e1`。 |
| [304410](../../evidence/spec235-tiger-build-r4-submit.log) | CANCELLED | afterok依赖304408失败。 |
| [304411](../../evidence/spec235-tiger-original-base-r1-submit.log) | FAILED 1:0，itiger10 | 原始父镜像SHA256 `8ebfc4646a5f96109a8480b120e684ee3923bf067d2e49aef53b42d29e5acdd9` 校验通过，未完成NAC封存。当前header修复工具的全量纯度检查拒绝历史应用入口 `/opt/venv/bin/ndnsf-di`。 |
| [304412](../../evidence/spec235-tiger-base-chain-r1-submit.log)、[304413](../../evidence/spec235-tiger-build-r5-submit.log) | CANCELLED | 上游304411失败，未运行。 |
| [304414](../../evidence/spec235-tiger-model27-inspect-r1.log) | COMPLETED 0:0，itiger10 | 27B固定revision配置摘要与历史文本图收据一致。历史文本图是二维位置输入、128对状态、53,860,098,048 B外部权重。该收据只绑定配置和图，未验权重同源或完整模型执行。登录侧能列出3个快照分片路径，计算节点实查0个可读分片且缺权重索引。 |
| [304415、304416、304417](../../evidence/spec235-tiger-base-chain-r2-submit.log) | 304415 COMPLETED 0:0，304416 FAILED 1:0，304417 CANCELLED | header修复复用原成功收据绑定的历史工具 SHA256 `f5abf301d0906006314411cbee87b0dc63380210f861adff36be14702de600e7`。其后用当前维护工具依次接入 tokenizer、NAC、应用元数据修复和 ORT，最后构建应用候选。逐步校验，保留所有父层与失败收据。304415镜像SHA256 `f76a64914b842b667424cf195f494bc8d85cb4914970ece8aa3a355094588d5f`。304416的两组tokenizer原生ABI验证通过，日志止于SIF打包，未生成镜像，afterok下游304417取消。 |
| [304418](../../evidence/spec235-tiger-model27-source-r1-submit.log) | FAILED 1:0，itiger10 | 最后持久收据11文件、15,737,332,264 B，包含4个权重分片。后续写入报EDQUOT，首次作业退出时没有异常堆栈/失败收据。串行重试脚本无法写入项目盘，未提交。 |
| [304419](../../evidence/spec235-tiger-minindn-host-probe-r1-submit.log)、[304420](../../evidence/spec235-tiger-minindn-host-install-r1-submit.log) | COMPLETED 0:0，itiger10 | 私有用户网络命名空间veth可用。按安装器固定提交安装MiniNDN/Mininet和mnexec，双主机ping 2/2并自然清理。计算节点缺系统tc，未验证1 ms netem，也未运行原生应用。 |
| [304421](../../evidence/spec235-tiger-host-ops-install-r1-submit.log) | COMPLETED 0:0，itiger10 | Ops wheel SHA256 `fe3453a0acbb4992a4cb116a769d4fa7e90a8c9e3ce70a0f8f59320a8cc62943`，23个包文件与冻结源码逐字节一致。远端全依赖离线安装、pip check、cluster及container真实入口help通过。 |
| [304422](../../evidence/spec235-tiger-minindn-tc-discovery-r1-submit.log) | COMPLETED 0:0，itiger01/02 | 两计算节点也未安装系统iproute-tc。自动审批拒绝复制登录节点tc二进制到项目目录执行，因仓库要求系统安装工具。未执行复制。 |
| [304423](../../evidence/spec235-tiger-model27-published-r1-submit.log) | FAILED 1:0，itiger10 | 重读共享FP16图和侧车。共享盘日志为空，未生成最终收据，首次失败边界未知。 |
| [304424](../../evidence/spec235-tiger-minindn-tc-discovery-r2-submit.log) | FAILED 0:53，itiger03/04/05 | batch未启动，有Slurm signal 53，无tc探针结论。 |
| [304425](../../evidence/spec235-tiger-quota-archive-r1-submit.log) | CANCELLED，itiger10 | 找到已有完整历史快照后取消重复写入登录scratch，保留已有文件与首片摘要日志。 |
| [304426](../../evidence/spec235-tiger-minindn-tc-itiger06-submit.log) | COMPLETED 0:0，itiger06 | 系统未安装iproute-tc，原生MiniNDN推理尚未运行。 |
| [304427](../../evidence/spec235-tiger-quota-readback-r1-submit.log) | COMPLETED 0:0，itiger10，仅首片 | 从计算节点读回登录scratch原快照的首片并匹配固定SHA256。SSH读取循环标准输入导致只处理1/6片。 |
| [304428](../../evidence/spec235-tiger-base-chain-local-r1-submit.log)、[304429](../../evidence/spec235-tiger-app-local-r1-submit.log) | 304428 COMPLETED 0:0，304429 CANCELLED | 计算节点xfs打包tokenizer依赖通过，SIF SHA256 `9464b5e4a360e858fd04c893017267abf280a42f8f3eefd75d6af70fdc6fbe06`，4,098,023,424 B；NAC依赖镜像SHA256 `02e07d7c2122d65f0266d3bc0450c63ca89b843c3bf347ffab99e87e6ea9e6a0`，4,098,506,752 B；元数据修复镜像SHA256 `49f9d632366e11b1cdebdd62fb2bb300d5b6b076a2ac4ac6c7b92c054dfccbd8`，4,098,498,560 B。最后ORT依赖镜像4,291,575,808 B，SHA256 `8bb0b26c73a12c0b682bddb12d56baf0bbf238ca2951a74d57ae07ae80c9a1f5`；在Tiger登录scratch读回已匹配，SDK SHA256 `260c6f7e7e21dc9cb7e43c7987f5989d503540a081c51363b16082677b5957cc`。应用作业在启动前取消，维护打包器在最终运行镜像中调用Python验收。 |
| [304430、304431](../../evidence/spec235-tiger-asset-verify-r2-submit.log) | 304430 COMPLETED 0:0，304431 FAILED 1:0，itiger10 | 304430读回6/6片，匹配固定SHA256，原项目盘文件保留。304431核对FP16图和完整53,860,098,048 B侧车，侧车SHA256 `630fdcfa2c6ef935fbe7fde39809e874ac6453a2144137d125d7dd501c0bdb40`；随后状态端口计数断言失败。 |
| [304432—304437](../../evidence/spec235-tiger-minindn-tc-discovery-r3-submit.log) | COMPLETED 0:0，itiger03/04/05/07/08/11 | 六台另行验证均缺系统iproute-tc。含早期探测的01/02/06/10，十台可调度节点均未通过系统tc前置。itiger09为inval，未提交。 |
| [304438](../../evidence/spec235-tiger-27b-layout-diag-304438.json)、[304439](../../evidence/spec235-tiger-27b-layout-verify-submit.log) | COMPLETED 0:0，itiger10 | 确认诊断脚本漏计 `past_key_values.<layer>.<key/value>`，修正后匹配冻结图和历史计划。两段各32层、64对状态，合计1,815个图节点，901个外部权重区间有效。15个声明跨段张量的实际传输待测。 |
| [304440](../../evidence/spec235-tiger-native-load-submit.log) | FAILED 2:0，itiger10 | ORT依赖镜像和探针SHA通过，Waf configure成功；测试目标注册时缺 `tests/fixtures/spec189/cli-oracle.cpp`，未构建探针。 |
| [304441](../../evidence/spec235-tiger-shared-stage-submit.log)、[304442](../../evidence/spec235-tiger-shared-stage-r2-submit.log) | 304441 FAILED 1:0；304442 COMPLETED 0:0，itiger10/11 | 首次选错脚本根，启动前退出。改用已安装宿主Ops wheel内的stage-sif.sh，两节点分别从共享HOME复制并校验同一16 MiB文件到作业私有xfs，临时副本随作业清理。仅验证传输路径与本次写入，镜像实际大小和HOME配额仍须核验。 |
| [304443](../../evidence/spec235-tiger-native-load-r2-submit.log)、[304444](../../evidence/spec235-tiger-native-load-r3-submit.log) | 304443 FAILED 1:0；304444 COMPLETED 0:0，itiger10 | 冻结测试输入只从已跟踪的 `29e409c7d` 补齐缺文件，既有源码不覆盖。304443安装探针通过，计算节点无/usr/bin/time，改用Bash内建计时。304444同一探针SHA256 `b80f787adf9902b21a89aac1b4885c93c7dd53023b23f4052e42fc7bb1b20f2c` 实跑ORT 1.31.1 CPU Session。0.6B耗时1.540秒、CPU 1.400秒，59入57出；4B耗时4.607秒、CPU 4.425秒，75入73出。整作业MaxRSS 3,372,760 KiB，含构建。 |
| [304445](../../evidence/spec235-tiger-native-load-27b-submit.log) | COMPLETED 0:0，itiger04 | 复用304444探针和304428 ORT 1.31.1镜像，加载完整27B FP16图及已校验侧车，131入129出。探针wall 925.244秒、CPU 158.723秒；整作业16分08秒，MaxRSS 159,876,720 KiB（约152.47 GiB），申请192 GiB。侧车inode、长度和mtime前后一致。范围为CPU Session构建，无token调用、数值对比或CUDA。 |
| [304532、304533](../../evidence/spec235-tiger-packaging-fix-submit.log)、[304534](../../evidence/spec235-tiger-packaging-fix-r2-test-submit.log) | 304532、304534 COMPLETED 0:0；304533 FAILED 127:0 | Tiger 打包回归 8 项及扩展后的 12 项均通过，覆盖缺文件、内容变更、保留 rootfs 重打包和入口参数。实物304533的C++目标链接、六个DI轮包安装均通过；构建阶段启动Ops时，入口的`-I`重执行丢弃`PYTHONPATH`，触发`ModuleNotFoundError`。 |
| [304535](../../evidence/spec235-tiger-gpu-inventory-submit.log) | FAILED 6:0，itiger02/03 | 确实获配两节点 RTX 6000，首版查询用 Slurm 全局索引，节点内 NVML 查询退出 6；补充绑卡/查询日志，未启动推理。 |
| [304544](../../evidence/spec235-tiger-gpu-inventory-r2-submit.log) | COMPLETED 0:0，itiger02/03 | 两台主机实际获配不同的 RTX 6000 Ada，每卡总显存49,140 MiB、查询时空闲48,482 MiB，驱动560.28.03。itiger03的step物理编号4映射为唯一可见本地编号0，重试确认。仅为资源可见性，无CUDA计算。 |
| [304546、304547](../../evidence/spec235-tiger-packaging-launcher-fix-submit.log) | 304546、304547 COMPLETED 0:0，itiger11 | 用冻结源、ORT依赖镜像和同样的六个轮包安装重现旧启动失败。修正构建阶段检查，通过临时venv的受控站点路径执行实际已安装的`ndnsf-di cluster --help`。304547通过成品文件和两条原生入口检查，状态`BUILT_UNQUALIFIED`。SIF SHA256 `93a15df904e033763e014d27d5c8c2b1e74c07942f29a1a0b3ea49e5f739e09d`，在Tiger登录scratch完整读回匹配。 |
| [304548](../../evidence/spec235-tiger-packaging-fix-r4-test-submit.log) | COMPLETED 0:0，itiger01 | 最终13项回归全部通过，新增对真实 launcher 隔离重执行的回归。 |
| [304571](../../evidence/spec235-tiger-candidate-shared-submit.log) | FAILED 15:0，itiger01/02 | 共享HOME已接收4,329,496,576 B成品，完整摘要和部署用途build record均通过。首轮原生探针缺可写HOME，.ndn创建失败；保留已核验镜像。 |
| [304577、304578](../../evidence/spec235-tiger-candidate-home-fix-submit.log) | COMPLETED 0:0，itiger11及itiger01/02 | 打包器隔离原生检查使用临时可写HOME，13项回归复验通过。两节点经维护stage-sif入口分别复验同一SIF并启动原生Requester，关闭后清理节点副本。两节点均确认系统tc缺失。 |
| [304580](../../evidence/spec235-tiger-installed-focused-submit.log)、[304583](../../evidence/spec235-tiger-installed-focused-r2-submit.log)、[304584](../../evidence/spec235-tiger-installed-focused-r3-submit.log) | 304580 FAILED 72:0；304583 FAILED 73:0；304584 COMPLETED 0:0，itiger11 | 验证304547镜像及冻结源码摘要。用已安装SDK及Waf维护入口构建原生 `installed-onnx-session-consumer`，测试从源码树外运行。首跑Boost过滤器未匹配；逐条执行后，INT32保真8项、外部权重12项通过，状态用例缺显式夹具路径。仅为状态用例补挂Git固定夹具再重试，92项通过。三个用例共112项断言，范围限CPU定向用例。 [执行收据](../../evidence/spec235-tiger-installed-focused-progress.log) |
| [304585](../../evidence/spec235-tiger-source-cache-publish-submit.log)、[304586](../../evidence/spec235-tiger-source-cache-home-submit.log)、[304588](../../evidence/spec235-tiger-source-cache-home-r2-submit.log)、[304592](../../evidence/spec235-tiger-source-cache-home-r3-submit.log) | 4次均 FAILED 1:0，itiger10 | 项目盘创建缓存目录报EDQUOT，无法发布同盘硬链接。HOME初次复制失败时日志只留下归档摘要；有界写入16 MiB通过，第三次用节点本地日志及Tiger登录scratch留证，确认复制0.6B现有外部权重时同样EDQUOT。0.6B和4B摘要缓存未发布，原权重保留。 [配额与错误收据](../../evidence/spec235-tiger-source-cache-progress.log) |
| [304587](../../evidence/spec235-tiger-frozen-token-inputs-submit.log) | COMPLETED 0:0，itiger10 | 已校验候选镜像和冻结配置，用安装的原生C++ tokenizer核对0.6B、4B两轮共四个输入。每轮32 token，无额外特殊token，两款模型的对应TensorBundle摘要与固定值匹配。 [摘要收据](../../evidence/spec235-tiger-frozen-token-inputs-progress.log) |
| [304632](../../evidence/spec235-tiger-physical-nfd-submit.log)、[304633](../../evidence/spec235-tiger-physical-nfd-r2-submit.log) | 304632 FAILED 15:0；304633 COMPLETED 0:0，itiger10/11 | 304632已建TCP face，注册路由和multicast策略，诊断时NFD 24.07拒绝`route list prefix`。304633使用兼容列表查询，双方face、RIB/FIB和同步组multicast均核验通过。镜像缺ndnping工具。 |
| [304634](../../evidence/spec235-tiger-physical-nfd-data-submit.log)、[304635](../../evidence/spec235-tiger-physical-nfd-data-r2-submit.log) | 304634 FAILED 1:0；304635 COMPLETED 0:0，itiger10/11 | 304634的Waf选择器漏生成`version.cpp`。修正后用同一候选SDK和项目固定ndn-tools `435d201dc6d4a52c86808dae604f0b1b78fdb59c`构建两原生探针。两端各3个Interest、3个带摘要签名的Data、0丢包或Nack；保留face、RIB/FIB和策略记录，2台NFD退出并清理。范围限物理转发预检；应用签名/授权及张量取数由正式作业验收。 [运行收据](../../evidence/spec235-tiger-physical-nfd-progress.log) |
| [304636](../../evidence/spec235-tiger-quota-candidate-audit-submit.log)、[304637](../../evidence/spec235-tiger-quota-candidate-audit-r2-submit.log) | 304636 FAILED 1:0；304637 COMPLETED 0:0，itiger05 | 首轮以另一台主机收据中的挂载设备编号作对照，未通过前置检查。重试仅使用同一共享文件的inode、长度、mtime及link数判定身份，并通过`/project`本轮下载的27B原始分片04–06逐文件SHA-256核验，共11,744,065,128 B，摘要与Tiger登录scratch已读回备份一致。当时自动审批拒绝提交删除作业，未修改文件。 |
| 304658、304660、304661、304662 | 前三次 FAILED；304662 COMPLETED 0:0，itiger02 | 用户扩大授权后，前两次因持久HF锁文件存在而在删除前退出；304661取得锁并核验项目盘和scratch三份副本一致，随后登录节点进程检查遇权限错误。304662持有三个HF锁，完成双份SHA-256核验和计算节点占用检查，删除项目盘04–06三个blob和对应snapshot链接，文件占用合计11,750,509,056 B（逻辑11,744,065,128 B）。登录节点的fuser参数解析报错，登录节点占用未获验证。远端回查六个删除路径均已消失，活跃27B FP16目录和scratch备份仍在；项目盘直写16 MiB并fsync通过。 [逐文件回执](../../evidence/spec235-tiger-quota-recovery-verification.log) |
| [304663](../../evidence/spec235-tiger-source-cache-recovered-submit.log) | COMPLETED 0:0，itiger02 | 核对冻结源码归档，0.6B和4B的source-cache均发布成功，以同一文件系统硬链接复用模型字节，保留两个SOURCE_CACHE_READY身份。 [发布回执](../../evidence/spec235-tiger-quota-recovery-verification.log) |
| [304665](../../evidence/spec235-tiger-native-prep-bridge-submit.log) | COMPLETED 0:0，itiger02 | 对304547候选重新核验SIF摘要。Slurm CPU作业内原生ndnsec在两个隔离HOME生成RSA身份，候选C++工具逐一验证证书和密钥名并拒绝对应的缺失身份。核对候选内准备器文件与安装清单的摘要，启动独立安装的宿主控制入口，探针临时目录退出时清理。 [运行回执](../../evidence/spec235-tiger-native-prep-bridge-progress.log) |
| [304666](../../evidence/spec235-tiger-slurm-image-prep-submit.log)、[304667](../../evidence/spec235-tiger-slurm-image-prep-r2-submit.log) | 304666 FAILED 2:0；304667 COMPLETED 0:0，itiger02 | 宿主准备器调用当前SIF内的C++工具并复用独立安装的宿主Ops。首轮生成原生输入后，cluster check拒绝无NFD余量的4 CPU；重试每节点预留6 CPU，成功验证配置、信任资源和两轮冻结32-token摘要。部署文件SHA-256为 `2487b4844df733ed4ebf4f378da4fed4eaee85b7df69fda8a278648061ff8cbc`。 [运行回执](../../evidence/spec235-tiger-slurm-image-prep-progress.log) |
| [304668、304669](../../evidence/spec235-tiger-06b-cpu-owner-submit.log) | 两者 FAILED 1:0；双机itiger10/11 | 两台NFD路由管理角色均为MANAGEMENT_VERIFIED且退出0。首失败为Authority在原生应用启动前的挂载准入，拒绝从Provider的私有HOME绑定 recipient-public.pem。监督进程9项非强制归零，两台最终host audit均报ZERO；维护聚合结果仍为UNVERIFIED（SLURM_RESULT_ALLOCATION_BINDING）。对照 `origin/KVCache@8027f6c6b5e9c339e809da24a85661c183cbb421`，该提交无对应维护准备器/容器准入文件。宿主输入生成已改为将跨角色公钥放入inputs，私钥继续按角色隔离；准备复验为304670。 [原始边界收据](../../evidence/spec235-tiger-06b-cpu-owner-progress.log) |
| [304670](../../evidence/spec235-tiger-slurm-image-prep-r3-submit.log)、[304671、304672](../../evidence/spec235-tiger-06b-cpu-owner-r2-submit.log) | 304670 COMPLETED 0:0；304671及304672 FAILED 1:0 | 独立输入目录内六个公钥引用及两个角色目录内私钥引用核验通过。使用相同SIF和冻结32/32工作负载在itiger10/11重试，规范化配置SHA-256 `7df0997e3a6d95a585c4a75b175482895b13a4f5892513dd4bcbb67a554dd9e6`。双机NFD、Authority和Provider启动，Requester的挂载检查拒绝写入含冻结配置的evidence根。监督进程15项非强制归零，两台最终host audit均报ZERO。 [重试回执](../../evidence/spec235-tiger-06b-cpu-owner-r2-progress.log) |
| [304683、304684](../../evidence/spec235-tiger-06b-cpu-owner-r3-submit.log) | 两者 FAILED 1:0；双机itiger10/11 | Slurm的轮次结果与checkpoint移至独立outputs。相同SIF与输入完成原生运行，两轮各产32 token及checkpoint，申请保留原始输出。规范化配置SHA-256 `04b4d7001d7b0dcc9011f5dbc88a0c311e1f320c251da068125cb70497ceeea8`。计算结束后，两台host audit均为ZERO，16项非强制归零；关闭NFD后的CS查询没有容量与包数，通用收尾将其错判为 `ALLOCATION_HOST_AUDIT_CS_NOT_ZERO:control`。Slurm原始终态保留failed，本轮未提交独立oracle。 [重试回执](../../evidence/spec235-tiger-06b-cpu-owner-r3-progress.log) |
| [304685](../../evidence/spec235-tiger-host-closeout-wheel-submit.log)、[304686](../../evidence/spec235-tiger-host-closeout-wheel-r2-submit.log) | 304685 FAILED 1:0；304686 COMPLETED 0:0，itiger02 | 对照 `origin/KVCache@8027f6c6b5e9c339e809da24a85661c183cbb421`，无该宿主Slurm所有者实现。将CS断言限定在既有Repo benchmark，推理收尾继续严格核对进程与作业身份。首次缺wheel打包工具，且旧pip会改变相对源码布局。补齐离线打包依赖后，在原布局调用setup.py。核对轮子内修复和控制入口、依赖闭包和树外安装入口；wheel SHA-256 `3a8f78e42fa8efbff1c4b35384feb2f6552c7c07083bd705deee7015cfc985cb`。 [构建回执](../../evidence/spec235-tiger-host-closeout-wheel-r2-progress.log) |
| [304687、304688](../../evidence/spec235-tiger-06b-cpu-closeout-submit.log) | 304687、304688 COMPLETED 0:0；双机itiger10/11 | 复用冻结SIF及模型，使用304686宿主Ops重新准备并运行0.6B CPU双节点。规范化配置SHA-256 `5e266b09bc3a8a12c5472d4e91bc9cb05ae6f9f5bc3ca57be53eaa67b3d40cd0`。原生两轮各32 token及checkpoint；16项非强制归零，两台host audit为ZERO，allocation STOPPED/COMPLETE。独立参考304692已提交。 [作业回执](../../evidence/spec235-tiger-06b-cpu-closeout-progress.log) |
| [304689](../../evidence/spec235-tiger-4b-cpu-prep-submit.log) | COMPLETED 0:0，itiger02 | 使用冻结4B profile、catalog、配方和同盘source-cache通过双节点CPU配置、信任及两轮各32输入token检查。配置文件SHA-256 `61cdf330b10a44efd23a5005d51ebb7ccd0494e52e76d54feacc38786ab16bed`。本轮只准备配置，未启动推理。 [准备回执](../../evidence/spec235-tiger-4b-cpu-prep-progress.log) |
| [304690](../../evidence/spec235-tiger-27b-tokenizer-submit.log) | COMPLETED 0:0，itiger02 | 已验证同revision tokenizer SHA-256 `5f9e4d4901a92b997e463c1f46055088b6cca5ca61a6522d1b9f64c4bb81cb42`。原生候选对两条冻结实验文本各编码32 token，未添加特殊token，回读完全一致。两轮TensorBundle摘要分别为 `0ed1ec23515e57a67afd9018adbfb217a530c998982975defabed83a401a04b7`、`1f428a472a498b8da0e69d30adc0ed8edf1db4a09beabfeecdf5ea1ee6892018`。范围仅输入编码。 [运行回执](../../evidence/spec235-tiger-06b-cpu-closeout-progress.log) |
| [304691](../../evidence/spec235-tiger-06b-gpu-prep-submit.log) | COMPLETED 0:0，itiger02 | 以同一SIF及source-cache准备两物理节点各一块RTX 5000；宿主CPU准备，验证32/32输入合同和信任配置。候选配置文件SHA-256 `dd1fffcc629944b70f7d8dad99f94858ffb19f03f845a77652916ed2c636a49e`；尚未申请该推理配置的GPU作业。 [准备回执](../../evidence/spec235-tiger-06b-cpu-closeout-progress.log) |
| [304692](../../evidence/spec235-tiger-06b-cpu-oracle-submit.log) | COMPLETED 0:0，itiger10 | 原生未切分CPU ORT 1.31.1逐token对照两轮共64个输出，checkpoint认证通过。每轮33次模型调用，前缀64、128；S0/S1均真实执行33 epoch/轮，第二轮状态命中且避免重算64 token。S1两轮首次跨机取S0激活各262,408逻辑B、263,348编码B、295,533 wire B；首次取数重试165、0。请求端cold/warm wall 90.959/4.872 s，进程CPU 0.483/0.238 s。结束后Provider cache 3.0 GiB，运行峰值未采集。验收覆盖逐token、角色/状态推进和清理，Provider内部状态逐值及性能资格未执行。 [独立参考与运行统计](../../evidence/spec235-tiger-06b-cpu-oracle-progress.log) |
| [304693、304694](../../evidence/spec235-tiger-06b-gpu-owner-submit.log) | 304693 FAILED 2:0；304694 FAILED 1:0，双机itiger07/11 | 两节点分别发现获配GPU，Requester已提交并开始材料装配；宿主共享状态文件写入EDQUOT，未产出轮次结果，规范化配置SHA-256 `91f0be830b329909b6e15063e2fa1f4cc6ff0f00751ba25bc2ec8523824da27c`。 [作业回执](../../evidence/spec235-tiger-06b-gpu-owner-progress.log) |
| [304695](../../evidence/spec235-tiger-large-model-node-storage-submit.log)、[304696](../../evidence/spec235-tiger-large-model-node-storage-r2-submit.log) | 304695 FAILED 1:0；304696 COMPLETED 0:0，itiger10/11 | 两节点禁止在/scratch根创建账号目录；Slurm私有/tmp为XFS/noquota，两个有界16 MiB试写和fsync均通过。 |
| [304697、304698](../../evidence/spec235-tiger-4b-cpu-owner-submit.log) | 304697 FAILED 2:0；304698 FAILED 1:0，双机itiger10/11 | 复用304689的冻结4B输入，Provider cache和spool改到Slurm私有/tmp，检查点及证据保留共享目录。宿主状态文件写入EDQUOT，未产出轮次结果。规范化配置SHA-256 `6b3560442cd233f69ddb418dc9ae6fed9ef204df7911bc89ec32c5d9b8774732`。 |
| [304703](../../evidence/spec235-tiger-retired-provider-cache-clean-submit.log) | COMPLETED 0:0，itiger10/11 | 首次清理提交被自动审核拦截，要求排除在途GPU作业对CPU缓存的引用。直接核对冻结配置后证实304694、304698各自使用独立缓存，并已终止。重新提交只回收304683、304687的可重建Provider cache，保留所有证据、检查点、冻结模型和source-cache。两节点fuser核对空闲，移除前占用合计6,409,103,360 B，/project 16 MiB写入并fsync通过。 [冻结配置审计](../../evidence/spec235-tiger-retired-provider-cache-active-audit.log) | [清理回执](../../evidence/spec235-tiger-retired-provider-cache-clean-progress.log)
| [304705、304706](../../evidence/spec235-tiger-06b-gpu-4b-cpu-quota-retry-submit.log) | 304708 FAILED 1:0 itiger07/11；304709 COMPLETED 0:0 itiger10/11 | 分别以新目录重跑0.6B双GPU和4B双机CPU；大块缓存和spool均用Slurm私有/tmp。两份规范化配置SHA-256分别为 `18f248e9f49f1b386d038be119479338399b1ab426546921b1f0912148e5663f`、`57c5af221e23774cd0059fea0137d38dc3f5500e67e08b286bf5a817922bf14b`。独立参考脚本已绑定实际主作业。 [重试进度](../../evidence/spec235-tiger-06b-gpu-4b-cpu-quota-retry-progress.log) |
| [304708 CUDA 首失败](../../evidence/spec235-tiger-06b-gpu-4b-cpu-quota-retry-progress.log) | FAILED 1:0 | 两块获配GPU进入原生链路，S0真实ONNX Session严格拒绝默认CPU EP分配，未产生轮次结果。两台最终host audit为ZERO。对照 `origin/KVCache@8027f6c6b5e9c339e809da24a85661c183cbb421` 同样保留严格CPU回退限制；当前图元数据分类整图拒绝自定义域，未确认实际CPU节点前不修改准入。 |
| [304713](../../evidence/spec235-tiger-06b-strict-cuda-placement-submit.log)、[304714](../../evidence/spec235-tiger-06b-strict-cuda-placement-r2-submit.log)、[304716](../../evidence/spec235-tiger-06b-cuda-assignment-submit.log) | 304713 FAILED 1:0；304714 COMPLETED 0:0；304716 COMPLETED 0:0 | 304713使用未提供的C++日志包装API。304714用已安装C API重新编译并在同候选复现整图严格拒绝；整图含com.microsoft量化矩阵乘及attention等算子。304716读取ORT分配节点名，在同冻结整图观察28个GQA模型节点与5个其他节点在CPU EP，仅构造诊断Session。 [CUDA GQA注册](https://github.com/microsoft/onnxruntime/blob/v1.31.1/onnxruntime/contrib_ops/cuda/bert/group_query_attention.cc#L52-L78) [严格拒绝回执](../../evidence/spec235-tiger-06b-strict-cuda-placement-progress.log) |
| [304715](../../evidence/spec235-tiger-4b-cpu-oracle-submit.log) | COMPLETED 0:0，itiger10 | 304709双机两轮各生成32 token，节点归零及16项非强制清理通过；绑定原作业的未切分参考逐token通过；两轮32/32，prefix 64/128，checkpoint VERIFIED，cleanup ZERO_NONFORCED，Provider内部状态逐值未比较。请求端cold/warm wall 130.444/29.452 s，进程CPU 0.557/0.283 s。每轮S1接收33个跨机激活，逻辑656,136 B、编码687,137 B、wire 787,202 B，重传58/3。 [阶段与传输统计](../../evidence/spec235-tiger-cpu-phase-transfer-stats.log) [4B推理回执](../../evidence/spec235-tiger-4b-cpu-owner-progress.log) |
| [304710](../../evidence/spec235-tiger-27b-cpu-prep-submit.log) | FAILED 2:0，itiger01 | 新增[27B FP16 配方](../../Experiments/recipes/qwen36-27b-fp16-text.json)及[两段实验输入](../../Experiments/profiles/qwen36-27b-pp11/profile.json)。同盘硬链接复用已导出图、权重和tokenizer；Tiger独立读取原图验证节点映射覆盖全部1815节点、两段各32层、128对实际状态端口。完整资产摘要通过，发布同盘缓存 `sha256:5b19cd184743cbdaf74d834f19d1ea683a01924fec56bd2151459819c0c0f44e`。随后正式配置因所设会话期限超过原生上限被拒。 [准备回执](../../evidence/spec235-tiger-27b-cpu-prep-progress.log) |
| [304717](../../evidence/spec235-tiger-gqa-dtype-submit.log) | COMPLETED 0:0，itiger01 | 同一冻结0.6B图28个GQA的Q/K/V及past K/V均声明FLOAT，4B的36个均为FLOAT16。结合304716节点分配与ORT 1.31.1 CUDA核注册，0.6B现有FP32 GQA不具备该CUDA内核；未启用CPU回退或改动基线。 |
| [304724](../../evidence/spec235-tiger-27b-cpu-owner-submit.log) | CANCELLED，由afterok拒绝 | 4B独立参考已通过。27B完整预检和配置通过才执行双机CPU，按每节点112 GiB、8 CPU发起；装配/cache路径使用Slurm私有磁盘。 |
| [304727](../../evidence/spec235-tiger-27b-cpu-prep-r2-submit.log)、[304728](../../evidence/spec235-tiger-27b-cpu-owner-r2-submit.log) | 304727 COMPLETED 0:0，itiger01；304728已提交双机作业 | 复用304710封存的同一模型清单和硬链接缓存；会话期限使用原生上限3,600,000 ms，预检配置SHA-256为 `80c353cb53561444752487710a55a19876061c55a386fb374e1e18500a1c635f`。 |
| 304749、[304750](../../evidence/spec235-tiger-27b-cpu-oracle-submit.log) | 304749 FAILED 1:0，itiger07/11；304750依赖取消 | 每节点8 CPU、112 GiB，Slurm私有 `/tmp`。NFD与服务就绪后，Requester准备报 `DI_NATIVE_PREPARATION_CACHE_BUDGET_EXCEEDED`；调度汇总另报host audit步骤非零，两节点最终回执均为ZERO。失败配置规范化SHA-256 `cc317ae124da9271fc9e56a27287e410c933cdfa127c5bd967c98bdaecaf1891`。 [运行回执](../../evidence/spec235-tiger-27b-cpu-owner-progress.log) |
| [304754](../../evidence/spec235-tiger-27b-cpu-budget-r3-submit.log)、304755、[304757](../../evidence/spec235-tiger-27b-cpu-oracle-r3-submit.log) | 304755 FAILED 1:0，itiger07/11；304757依赖取消 | Requester与Provider预算分别修正为208 GiB和156 GiB。越过原预算拒绝后，Requester在准备阶段报 `model descriptor contains unknown or lossy fields`。两节点最终清理均为ZERO。规范化配置SHA-256 `c6ed441cb09b68293f81efc02b76463c959a1a8d28d0332d1f998b01fd5de626`。 [运行回执](../../evidence/spec235-tiger-27b-cpu-owner-progress.log) |
| [304769](../../evidence/spec235-tiger-27b-descriptor-r4-submit.log)、[304772](../../evidence/spec235-tiger-profile-default-submit.log) | 均 COMPLETED 0:0，itiger02 | `origin/KVCache@8027f6c6b5e9c339e809da24a85661c183cbb421` 同样在描述规范化时省略默认 `none`。修正实验 catalog 和显式 profile 载入，保留 profile 和 recipe 的 `none`。冻结SIF的原生C++探针复现旧描述拒绝，并接纳规范FP16描述 `sha256:6d11e1d39129b861a63852b070725093681921e68d2f012cb67f940703c161f6`。显式载入验证默认省略、旧默认兼容、量化冲突拒绝及4B `weight_only_int4` 保留。 |
| [304773](../../evidence/spec235-tiger-27b-alternate-storage-submit.log)、[304775](../../evidence/spec235-tiger-27b-alternate-owner-submit.log)、304777、[304778](../../evidence/spec235-tiger-27b-alternate-oracle-submit.log) | 304773 COMPLETED 0:0；304777 FAILED 1:0，itiger02/03；304778依赖取消 | 私有XFS预算与16 MiB试写通过。304777通过原生模型准备并进入 `ACK_CLOSED`，随后因单轮请求与会话期限同为一小时，报 `DI_NATIVE_CONVERSATION_RETENTION_SHORTER_THAN_REQUEST`。两节点最终清理为ZERO。原生配置摘要 `d6f8a7997f3d9acd528ef3eace3ef674ff0671efa4b13a01ba63fef22a492b48`。 [原始回执](../../evidence/spec235-tiger-27b-cpu-owner-progress.log) |
| [304792](../../evidence/spec235-tiger-27b-retention-retry-submit.log)、304793、[304794](../../evidence/spec235-tiger-profile-retention-submit.log)、[304795](../../evidence/spec235-tiger-27b-retention-oracle-submit.log) | 304794 COMPLETED 0:0；304793在itiger02/03完成生成后清理失败；304795依赖取消 | 当前与 `origin/KVCache@8027f6c6b5e9c339e809da24a85661c183cbb421` 均要求授权会话到期严格晚于请求到期。配置采用一小时会话及bootstrap、每轮25分钟。304794验证有效配置接受及相等期限拒绝。保留模型、输入、布局、设备与存储预算，原生配置摘要 `7a5f870dc5601198e5d1177167ea9b17971f0bddfe0b93971d4493087ca3ec93`。 |
| 304793及304792、304795 | 304793及304792 FAILED 1:0；304795依赖取消 | CPU两轮各32 token，checkpoint前缀64/128，S0/S1各33步。Requester cold/warm wall 1395.270/457.373 s、进程CPU 4.306/1.504 s。每轮S0→S1逻辑1,319,978 B、编码1,371,736 B、线上1,565,629 B，重传2,115/1,377。旧宿主工具给S1和S0共用10 s，S1正常退出后S0仅余2.74 s，报 stop grace expired 后退出137。两台最终节点审核为ZERO，整图参考及非强制清理待复验。 [运行回执](../../evidence/spec235-tiger-27b-cpu-owner-progress.log) |
| 304878/304880/304879、304882/304883 | 304880在排队时因itiger02健康检查隔离被替换；304882/304883重提 | 使用已装机验证的逐角色10 s宿主wheel 304806。复用同一模型缓存、SIF、输入、PP1:1和请求期限，在itiger03/07执行。保留旧证据，新增独立run。304883在control itiger03申请192 GiB整图参考，覆盖304445实测152.47 GiB，由复跑成功解锁。 [运行回执](../../evidence/spec235-tiger-27b-cpu-owner-progress.log) |
| 304884/304886、304888/304889/304890/304891 | 旧两个真实子作业均在PENDING时替换；304888已启动实测304905；304891获配双GPU | 原预测启动晚于宿主管理进程期限。将宿主等待预算设为8小时，保留子作业每轮请求期限、Slurm申请、模型与两轮输入。27B CPU实测304905在itiger07/06，整图参考304889绑定control itiger07；0.6B GPU仍用itiger05/03。 [调度回执](../../evidence/spec235-tiger-27b-cpu-owner-progress.log) |
| 304905/304888、304926、304889/304932 | 304905/304888/304926/304932 COMPLETED 0:0；304889排队时取消 | 27B两轮32/32、与304793逐token重复一致，prefix 64/128，两段暖轮各避开64 token。冷暖wall 973.231/372.095 s，逻辑激活每轮1,319,978 B，16项清理全部ZERO且无强制终止。304926在原control以同SIF原生API及时核验两份签名和接续。304889因原节点资源延迟，304932在itiger06以192 GiB完成同一原生未切分参考，两轮逐token全部匹配并再次认证checkpoint，每轮128个参考状态端口。保留原itiger07/06审核，已在未分配前取消重复的304889。 [回执](../../evidence/spec235-tiger-27b-cpu-owner-progress.log) |
| 304907/304908 | 304907未进入图检查；304908 COMPLETED 0:0 | 仅读封存ONNX外权重索引，PP 1:2、3:1、1:3切点为21、48、16，派生各规划摘要。沿用等分固定开销和安全系数，较大段设备规划估算分别约42.52、46.42、46.42 GiB。等分基线32字节内吻合；变比结果待原生角色装配、实测峰值及完整推理验证。 [回执](../../evidence/spec235-tiger-27b-cpu-owner-progress.log) |
| [304798](../../evidence/spec235-tiger-27b-gpu-placement-submit.log)、[304799](../../evidence/spec235-tiger-27b-gpu-capacity-submit.log)、[304802](../../evidence/spec235-tiger-27b-gpu-capacity-r2-submit.log) | 304798和304802 COMPLETED 0:0；304799设备编号查询失败 | 原生配置预检确认每节点一GPU、S0/S1分别落在两节点、角色规划显存36,451,375,241 / 36,451,386,470 B。304802从冻版SIF的CUDA可见身份匹配UUID，实际获配的RTX 6000 Ada总显存49,140 MiB，覆盖估算。只探测一张板卡，实际双卡放置与分配峰值待推理。 |
| [304725](../../evidence/spec235-tiger-fp32-attention-submit.log)、[304726](../../evidence/spec235-tiger-frozen-gqa-abi-submit.log) | 均 COMPLETED 0:0 | 单节点严格CUDA FP32标准Attention探针，16查询头/8个KV头、head dim 128，实际执行32/1/32，全部输出最大绝对误差6.31e-8，K/V逐值匹配。核对冻结全图28个GQA的同一scale、3D Q/K/V、4D KV、do_rotary=0及长度输入。该证据仅为替换算子可行性。 [ORT标准Attention注册](https://github.com/microsoft/onnxruntime/blob/v1.31.1/onnxruntime/core/providers/cuda/llm/attention.cc#L138-L168) |
| [304729](../../evidence/spec235-tiger-fp32-attention-gqa-parity-submit.log) | COMPLETED 0:0，itiger07 | 使用与冻结图一致的3D Q/K/V及标量长度合同，比较严格CUDA标准Attention和旧FP32 CPU GQA的32/1/32数值与状态。三阶段均通过相同紧容差，最大绝对误差6.31e-8，全部K/V值与旧算子逐值相同。 [同精度对照](../../evidence/spec235-tiger-fp32-attention-gqa-parity-progress.log) |
| [304737](../../evidence/spec235-tiger-fp32-attention-full-graph-submit.log)、[304741](../../evidence/spec235-tiger-fp32-attention-full-graph-r2-submit.log)、[304743](../../evidence/spec235-tiger-fp32-attention-full-graph-r3-submit.log) | 304737 FAILED 1:0；304741 FAILED 1:0；304743 FAILED 1:0；304744同边界复现 | 在节点私有磁盘生成固定无padding合同下的独立FP32整图诊断变体，复用原权重。第一次在opset转换旧长度分支时遇rank 1/0形状冲突，未开始CUDA Session；剪除旧GQA长度分支后仍遇相同rank冲突。304743和CPU前置304744重推内部rank均未发现初始图提示冲突；opset转换仍在同一rank断言拒绝，未创建CUDA Session。原冻结资产不变。 [整图诊断回执](../../evidence/spec235-tiger-fp32-attention-full-graph-progress.log) |
| [304745](../../evidence/spec235-tiger-fp32-attention-graph-stages-submit.log) | FAILED 1:0，itiger02 | CPU 逐级检查确认转换首次在 opset 14→15 失败。保留内部提示时报 rank 1/0 冲突，移除全部内部提示时报缺少映射键。 [诊断回执](../../evidence/spec235-tiger-fp32-attention-full-graph-progress.log) |
| [304746](../../evidence/spec235-tiger-fp32-attention-schema-cpu-submit.log)、[304747](../../evidence/spec235-tiger-fp32-attention-schema-cpu-r2-submit.log) | 304746 FAILED 1:0；304747 COMPLETED 0:0，itiger02 | 首次诊断把已失去用途的旧 GQA 长度 Cast 纳入检查。按裁剪后仍执行的算子复核签名及属性后，597节点FP32诊断图的原生CPU Session通过初始化，57个输出。图SHA-256 `16eff467e7d773663757a185e61c8abe600dc48b62764c3ad30a18559433a5ba`，复用原权重。 |
| [304748](../../evidence/spec235-tiger-fp32-attention-schema-gpu-submit.log) | COMPLETED 0:0，itiger07 | 同一诊断图GPU分配确认全部28个Attention位于CUDA。三个 `pos_ids_reformat` 算子 Gather、Unsqueeze、Concat 分配给CPU。诊断Session允许记录CPU分配且未执行推理，生产严格验收仍待完成。 [分配证据](../../evidence/spec235-tiger-fp32-attention-full-graph-progress.log) |
| [304751](../../evidence/spec235-tiger-fp32-position-submit.log)、[304752](../../evidence/spec235-tiger-fp32-attention-schema-cpu-r3-submit.log)、[304753](../../evidence/spec235-tiger-fp32-attention-schema-strict-submit.log) | 均 COMPLETED 0:0 | 原图的 `position_ids` 和 `input_ids` 具有相同 batch 与 sequence 维度。旧路径按 `[-1, sequence_length]` 重整位置张量，56个消费者均为RotaryEmbedding。诊断图将相同二维位置输入直接交给这些消费者，保留全部模型输入输出。592节点图先通过CPU初始化，随后同一摘要也通过冻结SIF的严格CUDA Session初始化。该探针未执行整图推理。 [诊断回执](../../evidence/spec235-tiger-fp32-attention-full-graph-progress.log) |
| [304756](../../evidence/spec235-tiger-fp32-attention-parity-submit.log)、[304758](../../evidence/spec235-tiger-fp32-attention-parity-r2-submit.log) | 均 FAILED 1:0，itiger07 | 三方使用同一权重及32/1/32诊断输入，所有贪婪选择一致。原始CPU对改写CPU超容差112/119/356值，改写CPU对改写CUDA超容差3461/849/4696值，原始CPU对改写CUDA超容差3480/909/4205值。最大绝对差分别约9.92e-5、2.14e-4、2.14e-4。完整日志分别给出logits和KV值，保留原容差及两个失败。 [对照回执](../../evidence/spec235-tiger-fp32-attention-full-graph-progress.log) |
| [304766](../../evidence/spec235-tiger-fp32-attention-frozen-turns-submit.log) | FAILED 1:0，itiger07 | 同一FP32诊断图严格CUDA完整重放304688两轮输入及304692已核验的64个输出token。64个生成token、56对KV端口形状和prefix 64/128均吻合。两轮各33次前向，超原容差的logits值16,838/18,857、KV值47,409/95,246，累计含跨步驻留状态的重复观测，最大绝对差3.64e-4。单GPU诊断尚未满足双机验收。 [重放回执](../../evidence/spec235-tiger-fp32-attention-full-graph-progress.log) |
| [304782](../../evidence/spec235-tiger-fp32-attention-trace-submit.log)、[304783](../../evidence/spec235-tiger-fp32-attention-operators-submit.log) | 均 FAILED 1:0，itiger07，保留比较容差 | 原图与改写图均在CPU时，第0层KV逐值相同，注意力输出最大差2.38e-7，KV从第1层出现差异、第6层首次超容差。相同改写图跨CPU/CUDA时，第0层输入归一化已见2.86e-6差异，K投影4.29e-6，K归一化及旋转输出约1.83e-4；该层局部值均在容差内，第4层KV首次超容差。保存原图及其完整比较失败。 [逐算子回执](../../evidence/spec235-tiger-fp32-attention-full-graph-progress.log) |
| [304812](../../evidence/spec235-tiger-fp32-native-identity-submit.log)、[304813](../../evidence/spec235-tiger-fp32-diagnostic-asset-submit.log)、[304815](../../evidence/spec235-tiger-fp32-diagnostic-asset-r2-submit.log)、[304816](../../evidence/spec235-tiger-fp32-diagnostic-config-submit.log)、[304820](../../evidence/spec235-tiger-fp32-diagnostic-dual-submit.log) | 304812、304815、304816 COMPLETED 0:0；304813在离线目录生成失败；304820管理作业启动304824，itiger05/06各分配一张RTX 6000 Ada | 592节点诊断图语义SHA-256 `d042f56f5014a4cc0021ee434d1e5e5804fb63bc38f01c22e56f501882bb0e2a`，原生解析器验证归一化权重与原图一致，IO及权重文件保持同一内容，硬链接复用原权重。图仅覆盖batch 1、无padding及追加KV条件。保留其独立source-cache `02615e2ce4772f407976fbf41522e8d6be911fb986f0c5faeb171df63f107b7e`，在不同物理节点做真实双GPU诊断；原图逐值失败证据与T003验收标准保持。 |
| 304824、304835 | 304824及304820 FAILED 1:0，清理ZERO；后续修订见下一行 | 304824在S0首次前向前报 `generation position input policy does not match prepared role boundary`。派生图仍声明attention_mask，但替换算子后已无实际消费者，裁剪后同角色只留下position_ids；原生拒绝部分位置输入，KVCache同样要求完整边界。修订图让各段的Attention实际使用自身布尔遮罩，保留冻结输入、权重及FP32计算。 [诊断回执](../../evidence/spec235-tiger-fp32-attention-full-graph-progress.log) |
| 304835、304838/304839/304840 | 304835 COMPLETED 0:0；后续提交完成 | 修订图增加两段各自的真实attention遮罩，594节点，原生图摘要 `55fbe10efc5ae0915926fc8abb7a9c464cff02c7d237b35c4fa872160f072c1b`，原生归一化权重摘要与原图一致。304838/304839均COMPLETED 0:0，硬链接保留同一权重，部署预检通过。304840启动双GPU子作业304873，itiger06同型GPU用满且尚未启动，保留取消记录。304885改在itiger05/03提交，仍绑定同一修订图、SIF与两轮输入。 [诊断回执](../../evidence/spec235-tiger-fp32-attention-full-graph-progress.log) |
| 304909、304910/304911 | 304909 FAILED 1:0；修订图原生身份与严格CUDA重放已提交 | 冻结 32/32 输入重放首个Attention拒绝单行遮罩，要求遮罩查询维度等于Q。修订的每段用实际key遮罩和位置生成 [Q,K]，同权重、同FP32和原容差。双机304891在itiger03/05的S0首次前向复现同一错误，两个宿主最终ZERO。 [诊断回执](../../evidence/spec235-tiger-fp32-attention-full-graph-progress.log) |
| 304910/304911、304912/304913/304914 | 304910/304912/304913 COMPLETED 0:0；304911严格逐值FAIL；304914管理作业启动 | 602节点修订图原生摘要 `867a0396cfe66e0df01744ffc5c44d605fe9a8605dcf2fda3761628e5755ed97`。304911两轮与原CPU参考64个生成token和56对KV端口形状完全匹配，前缀64/128，66次实际CUDA前向；logits超原容差14,195/23,551值，KV 43,139/88,439值，最大绝对差3.1662e-4。保持原验收失败。304914对同一派生图启动真实双机及独立整图参考。 [诊断回执](../../evidence/spec235-tiger-fp32-attention-full-graph-progress.log) |
| 304915及304914独立参考 | 双GPU及独立整图均COMPLETED 0:0 | 兼容图保留同一INT4权重、FP32计算、原revision和冻结输入，沿用同一SIF及应用。两轮32/32，与原CPU token及同图独立参考全部吻合，prefix 64/128，checkpoint认证、两个RTX 6000实际CUDA和非强制清理通过。两段各33次/轮，暖轮均命中并避开64 token；无CPU回退。profile归属首轮，暖轮用实际ORT epoch及设备传输收据核验；整图oracle不覆盖Provider内部值，原图逐值失败仍保留。请求端 cold/warm 22.593/0.956 s，S0→S1逻辑537,472/554,368 B，线上655,647/672,543 B，重传25/0。 [回执](../../evidence/spec235-tiger-fp32-attention-full-graph-progress.log) |
| 304917/304920/304918、304921/304922 | 304920在itiger03/05运行；4B主作业与两份独立参考已提交 | 同一SIF、宿主wheel和已通过的小模型前置。27B继续用原冻结FP16图、32/32输入及两节点各一张RTX 6000，独立参考申请192 GiB。4B复用已验证CPU输入，串行等27B主作业终态。 [27B回执](../../evidence/spec235-tiger-27b-cpu-owner-progress.log) [4B回执](../../evidence/spec235-tiger-4b-cpu-owner-progress.log) |
| 304923—304925及304927—304931 | 三种不等分配置已过原生输入预检，五个运行已排队 | 0.6B双GPU兼容图基线再补两次，PP 1:2、3:1、1:3分别用同图切点9、21、7，先在itiger03/05各验证首组；逐个保留原CPU token、整图参考和清理。 [回执](../../evidence/spec235-tiger-fp32-attention-full-graph-progress.log) |
| 304920/304918及304939/304940 | 304920 FAILED 1:0；原参考依赖取消；修正后重提 | 两GPU分别报告48,479 MiB可用；现有C++按角色列表首项准备backend并拒绝CPU角色放到CUDA。当前和KVCache同一行为。27B配置以通用onnxruntime交由签名报价选具体后端，保留原图、权重、显存与两轮合同，不改变生产代码。工作区catalog更新为42,950 B，SHA-256 `26bf1852ffc01ab7626af0467f1d843d7b0b1ebf13f6d99913e5b09ef8a01dd7`。 [回执](../../evidence/spec235-tiger-27b-cpu-owner-progress.log) |
| 304937、304942/304944/304945、304950/304951 | 304937在严格Session准入失败，两节点清零；304942/304944/304945通过定点诊断 | 原整图诊断仅有5个形状节点在CPU，包括位置重排及attention总长度的Gather/Cast。保持strict CUDA，移除冗余位置reshape及改算无padding的长度。304945诊断所有节点CUDA归属，未推理；两段派生图独立保持attention_mask与position_ids原始输入，原生身份及冻结待验证。 [回执](../../evidence/spec235-tiger-4b-cpu-owner-progress.log) |
| 304941/304940、304968/304969/304970 | 304941 FAILED 1:0，原参考依赖取消；算子归属诊断继续 | 27B双GPU修订已通过角色选择、接纳材料与S0图装配，S0在首个前向前因严格CUDA Session有CPU节点而拒绝；两节点ZERO。整图诊断申请H100；分段诊断复用原侧车，首个诊断缺mRoPE中间声明，后续用正式ONNX形状推断补声明。 [回执](../../evidence/spec235-tiger-27b-cpu-owner-progress.log) |
| 304962—304966 | 原生身份、硬链接封存及配置通过；双GPU与参考待运行 | 4B 771节点派生图原生摘要 `fc2126392ad1a6b115a06f82ab9fc7601d55c63f5b504f66d0f31382218d2c33`，原始FP16/INT4权重归一化摘要一致。使用原生文件范围接口处理大侧车，保持原图源和统计。 [回执](../../evidence/spec235-tiger-4b-cpu-owner-progress.log) |
| 304968/304974/304975、304984—304987 | 完整原图归属、修订首段无CPU节点、权重身份和配置预检通过，双机待取证 | H100完整原图仅注意力长度Gather/Cast两处CPU归属。首段计算无padding的等价总长度，保留FP16、原始掩码和状态，RTX6000诊断Session全CUDA归属。新原生图摘要 `1ee4ec8b7c06d8b6ce921d607a539bd805e466423ba766c6ce2bbfaae12aade3`。硬链接复用权重。304985核验1,814节点及128个状态端口，部署文件SHA-256 `23e4ca40086721de243d287d92baf945c249f75ec865c28d9f6f1d804f779c0f`。 [回执](../../evidence/spec235-tiger-27b-cpu-owner-progress.log) |
| 305023、305027、305035、305040—305055 | GQA长度边界已复现并核对，修订候选与两款模型安排重试 | 305023在首段原生warmup报总长度无效。305027在RTX6000复现GPU求和的失败，主机INT32标量和保留形状算子的对照通过。305035生产分类器保留两款图的全部GQA为CUDA模型核验项，识别其标准形状算子和合法可选输出。外部库不变。305040重新封存并构建，305042等待同候选0.6B双GPU与参考复验。4B的305045已验证权重，27B的305047仍进行。 [回执](../../evidence/spec235-tiger-4b-cpu-owner-progress.log) |
| 305151、`afba4eb2a` | 4B真实权重单GPU首轮前向及生产profile准入通过 | itiger03，RTX6000 Ada，复用新SIF。固定32-token提示的首个贪婪选择等于CPU作业304709。核验4个主机形状事件及767个CUDA模型计算事件。范围只有一次整图prefill。唯一提交包含分类器和回归用例。 [回执](../../evidence/spec235-tiger-4b-cpu-owner-progress.log) |
| 304915、304955及第三组管理304928 | 0.6B兼容图GPU PP 1:1三组均通过两轮参考、CUDA与非强制清理 | 请求端cold/warm wall中位数22.593/0.978 s。两轮同一图和冻结token，保留三组独立配置摘要。PP 1:2首样本304929已启动。 [回执](../../evidence/spec235-tiger-fp32-attention-full-graph-progress.log) |
| 304980及304929；305003—305008 | 0.6B兼容图PP 1:2双GPU首组及独立参考通过 | 两轮32/32，prefix 64/128、严格CUDA与非强制清理。冷暖wall 17.505/1.026 s，两轮各33次跨机传输，逻辑540,048/561,040 B，线上660,167/682,000 B。三种不等分各补两组，分别等对应首组通过。 [回执](../../evidence/spec235-tiger-fp32-attention-full-graph-progress.log) |
| 304930、305010及304931；305011—305022 | 原兼容图PP 3:1位置输入拒绝，PP 1:3双GPU和参考通过；统一图已封存与预检 | PP 1:3 两轮32/32、prefix 64/128、冷暖wall 32.386/1.020 s、CUDA和非强制清理核验。PP 3:1 首错为S1缺完整位置输入，两节点清零。将两组计算放在层0、21，统一图原生摘要 `46a478d6fa4091c6dc9b1baf59945594dc11f8ba53705ff6cb780698fcf3f8ba`，权重不变。305017—305022按统一图排三组等分及三种不等分首组，旧未分配复测已取消。 [回执](../../evidence/spec235-tiger-fp32-attention-full-graph-progress.log) |
| [304759/304760/304761](../../evidence/spec235-tiger-06b-cpu-repeat-submit.log)、[304763](../../evidence/spec235-tiger-06b-cpu-pp12-submit.log)、[304764/304765](../../evidence/spec235-tiger-4b-cpu-repeat-submit.log) | 已排队，等待304755终态后串行执行 | 0.6B PP 1:1 三组采用同一计算节点私有盘口径。PP 1:2首组只改为 `[0,9)`、`[9,28)`，原生规划会验证布局摘要；4B补两组相同资源及私有盘口径的PP 1:1。各组使用原物理节点itiger10/11、冻结SIF和同一模型，派生独立部署，并绑定实际作业验两节点清理及32/32独立整图参考。 |
| 304768及304759参考 | COMPLETED 0:0，0.6B PP 1:1 私有盘第1组 | 两轮32/32，逐token参考通过，prefix 64/128，两阶段warm命中并避开64 token，checkpoint认证及非强制清理通过。Requester cold/warm wall 16.207/4.728 s、进程CPU 0.336/0.236 s。两轮各33次跨机激活，逻辑525,064 B、编码556,065 B、wire 648,552 B，重发22/0。 [测量回执](../../evidence/spec235-tiger-cpu-phase-transfer-stats.log) |
| 304776及304760参考 | COMPLETED 0:0，0.6B PP 1:1 私有盘第2组 | 原生配置摘要 `900f2a9fb16603d3c470c13f755fa1bd4d0ef93e828091a7ff2bf61e104cd185`。两轮32/32及逐token参考通过，prefix 64/128、checkpoint认证和非强制清理通过。Requester cold/warm wall 15.950/4.689 s、进程CPU 0.337/0.238 s。两轮跨机激活均为33次，逻辑、编码及线上字节与第1组一致。 [测量回执](../../evidence/spec235-tiger-cpu-phase-transfer-stats.log) |
| 304781及304761参考 | COMPLETED 0:0，0.6B PP 1:1 私有盘第3组 | 原生配置摘要 `4a362c375984cc0c4a850729a9c210bb810f1a2334a0eaf6ea97aa20d013b9d8`。两轮32/32逐token、prefix 64/128、checkpoint认证及非强制清理通过。Requester cold/warm wall 16.146/4.693 s、进程CPU 0.336/0.236 s。三组cold/warm wall中位数 16.146/4.693 s；各组每轮均33次跨机激活。 [测量回执](../../evidence/spec235-tiger-cpu-phase-transfer-stats.log) |
| 304763、[304785](../../evidence/spec235-tiger-06b-cpu-pp12-explicit-submit.log)、[304786](../../evidence/spec235-tiger-06b-cpu-pp12-plan-submit.log) | 304763 FAILED 2:0；304786 COMPLETED 0:0；304785启动304796 | 旧入口拒绝修改 SIF 已封存的默认 profile。用维护的 `apply_pipeline_layout` 制作单独封存的 `--profile-file`，保留模型和旧资源，预检通过 `[0,9)`、`[9,28)`，catalog SHA-256 `ee46818aed35bbdfdd01d4fd3bf3f9d4ab3ca9b38c13fd15838e980e9a74e7b7`。 |
| 304796、[304806](../../evidence/spec235-tiger-host-role-grace-wheel-submit.log)、[304807](../../evidence/spec235-tiger-06b-cpu-pp12-grace-retry-submit.log) | 304796 FAILED 1:0；304806及304807 COMPLETED 0:0 | 304796两轮各32个生成token与旧CPU基线相同。清理时先停Provider/Authority/Controller共用约4.83 s，worker NFD从自身停止请求到正常退出约5.31 s，超共享10 s期限，control NFD退出137；最终两节点为ZERO，样本不合格。`origin/KVCache@8027f6c6b5e9c339e809da24a85661c183cbb421` 无该宿主 owner 路径。宿主修复为每个角色独立10 s，保持顺序、硬超时与最终清理审核。304806用已安装wheel复现旧版失败和修复版通过，新wheel SHA-256 `a0682b661f9095aed80b68f0cf3d0cc87bbc01e8f14db18776d86b54fc519aa6`。 [调度顺序](../../evidence/spec235-tiger-cpu-pp12-queue-order.log) |
| 304808及304807参考、[304809/304810](../../evidence/spec235-tiger-06b-cpu-pp31-pp13-submit.log) | 304808及304807 COMPLETED 0:0；后续不等分首组进入串行队列 | 0.6B PP 1:2 两轮32/32、逐token参考、prefix 64/128和非强制清理通过。Requester cold/warm wall 19.123/4.847 s、进程CPU 0.332/0.231 s。每轮33次跨机激活，逻辑525,064 B、编码555,999 B、wire 648,384 B，重传20/0。后续按切点21、7执行PP 3:1、1:3。 [测量回执](../../evidence/spec235-tiger-cpu-phase-transfer-stats.log) |
| 304814及304809参考、304810 | 304814和304809 COMPLETED 0:0；PP 1:3作业304810已开始 | 0.6B PP 3:1两轮32/32和独立逐token参考通过，prefix 64/128，已验证warm接续和非强制清理。Requester cold/warm wall 33.976/4.816 s、进程CPU 0.372/0.239 s。每轮33次跨机激活，逻辑525,064 B、编码556,065 B、wire 648,552 B，重传25/0。 [测量回执](../../evidence/spec235-tiger-cpu-phase-transfer-stats.log) |
| 304825及304810参考 | COMPLETED 0:0，0.6B PP 1:3首组 | 两轮32/32，独立未切分参考逐token匹配，checkpoint认证与非强制清理通过。Requester cold/warm wall 27.697/4.870 s、进程CPU 0.348/0.225 s。每轮33次跨机激活，逻辑525,064 B、编码555,999 B、wire 648,384 B，重传19/0。 [测量回执](../../evidence/spec235-tiger-cpu-phase-transfer-stats.log) |
| [304828—304833、304897—304902](../../evidence/spec235-tiger-06b-cpu-pp-ratio-repetitions.log) | 0.6B不等分复测重新排队 | 304887尚未分配资源，预计启动超过旧宿主期限；新管理作业延长宿主等待。PP 1:2、3:1、1:3各补两组，复用模型与itiger10/11，分别记录独立参考和清理。 |
| [304804](../../evidence/spec235-tiger-tp-native-capability-submit.log)、[304805](../../evidence/spec235-tiger-tp-native-capability-r2-submit.log) | 304804编译缺依赖；304805 COMPLETED 0:0，itiger07 | 冻版C++ TP入口读取三份冻结图。0.6B、4B分别接纳196、252个INT4线性算子，四组比例均求解出KV与FFN范围。27B FP16图没有目标 `MatMulNBits`，在当前实现的TP公共入口拒绝，CPU/GPU各四组都属当前候选NOT_SUPPORTED。0.6B/4B几何检查尚不证明原生执行、授权或清理。 [回执](../../evidence/spec235-tiger-cpu-phase-transfer-stats.log) |
| 304933 | COMPLETED 0:0，0.6B兼容图当前TP原生准入不支持 | 保留196个MatMulNBits，原生形状入口明确拒绝没有GroupQueryAttention的同一兼容图，四种GPU TP布局均不能继续。原始0.6B CPU图及4B仍接纳四种形状，27B FP16仍拒绝。 [回执](../../evidence/spec235-tiger-cpu-phase-transfer-stats.log) |
| 304877、304903 | 旧依赖取消；0.6B首组CPU TP 1:1排队 | 复用冻结的原图、两轮输入及itiger10/11，使用显式TP profile的一段全层 [0,28) 和两个rank。排在PP复测之后，实际推理、独立参考及角色清理待验。 [回执](../../evidence/spec235-tiger-cpu-phase-transfer-stats.log) |
| [304780](../../evidence/spec235-tiger-4b-cpu-pp12-submit.log)、[304790](../../evidence/spec235-tiger-4b-cpu-pp12-plan-submit.log)、[304821/304822/304823](../../evidence/spec235-tiger-4b-cpu-pp-ratios-grace-submit.log) | 304790 COMPLETED 0:0；304780排队时被替换；新三项等4B等分复测 | 4B CPU PP 1:2 固定 `[0,12)`、`[12,36)`，重绑同一图的72对KV端口。保持冻结SIF、模型、分词及原生双机入口，catalog SHA-256 `3858b692d7956d69da9879191caf37d88231601cb647554ee639e1e1cc63dea6`。0.6B已在真实双机通过清理修复，4B三组首样本使用该宿主wheel，PP 3:1、1:3切点27、9。 |
| [304892—304896](../../evidence/spec235-tiger-4b-cpu-pp-ratios-grace-submit.log) | 4B CPU两次等分复测及三个不等分首测重新排队 | 304784在分配前因宿主等待超时取消，清理范围SCHEDULER_NEVER_ALLOCATED；其后304765和304821—304823依赖取消。新队列使用同一模型、节点、布局和0.6B已验证的宿主wheel，增加宿主等待预算，保持每次推理和独立参考门槛。304892等待0.6B TP作业304903终态。 |

[作业终态及节点探测日志](../../evidence/spec235-tiger-progress-20261122-native-boundary.log)。
旧打包器在最终运行镜像内执行 Python 诊断，曾导致 304429 在启动前取消。
用户随后授权修复程序缺陷。已核对 `origin/KVCache@8027f6c6b5e9c339e809da24a85661c183cbb421`
的打包器、镜像定义与回归历史，该版本也在成品镜像内运行 `verify-native.py final`，未找到对应修复。
现由构建阶段封存安装文件和 ELF 依赖清单，宿主核对成品镜像内收据和安装字节，实际镜像在隔离环境和独立可写 HOME 中启动两条 C++ 入口。
`--build-only` 保留未获推理资格状态。[本轮打包与资源收据](../../evidence/spec235-tiger-packaging-fix-progress.log)。本轮用户指定在 Tiger 物理节点用 NFD 直连验收，既有 MiniNDN/`tc` 作业仅保留历史证据。项目盘回收后已恢复本次模型源缓存写入；HOME的历史EDQUOT仍保留为记录。
已复核维护的 [Slurm 准备入口](../../Experiments/prepare-native-deployment.py#L330)。该入口接纳
`source-cache` 的缓存根，或带 `cache-identity.json` 的已发布目录与命名空间。
原始 ONNX 资产目录不能直接作为该参数。通用 `source` 模式走 Repo 发布路径和另外的状态、存储合同；
它不解决共享写入配额，也不生成当前计划所需的 source-cache。

[配额边界及作业记录](../../evidence/spec235-tiger-progress-20261122-quota.log)。
`/project`曾返回账号写入EDQUOT；304662和304663验证本次回收后的试写及缓存发布，未测量账号剩余额度。
[最新作业与读回收据](../../evidence/spec235-tiger-progress-20261122-readback.log)。
[历史导出与FP16缓存交接证据](../../evidence/spec235-tiger-model27-historical-export.log)
确认292925在Tiger逐一校验同一revision的28文件和15个LFS分片后成功导出，后续准备收据锁定当前文本图和外部权重摘要。
补齐的[历史同源摘要链](../../evidence/spec235-tiger-model27-provenance-20261122.json)已将292925路径的图和权重摘要与现有缓存收据对齐，且上游下载清单与收据中15权重分片及tokenizer的LFS摘要均匹配。304431核对现存图与侧车完整摘要，304439验证静态分段。独立的CPU/CUDA推理证据待收集。

[依赖核对记录](../../evidence/spec235-tiger-nac-boundary-20261122.log) 保留旧SDK所绑定的NAC提交与输入摘要。
基镜像维护交接包与推理候选分开，更新后的基镜像仍须通过原应用交接与验收。原始运行日志在上述Tiger源码交付目录。

## 审计结论与证据边界

下表保留范围修订当时的审计发现。已核验的Tiger CPU及0.6B双GPU结果见当前检查点。27B GPU实际运行已越过放置，当前诊断严格CUDA Session的节点归属。

| 发现 | 可核验出处 | 结论及最小修订 |
| --- | --- | --- |
| 最近历史SSH认证失败，未进入Slurm；SIF仅有40B夹具 | [T001历史](#t001-历史证据)、[T002历史](#t002-历史证据) | 资源未知、job未取得；真实候选及认证列为远端前置。 |
| 0.6B成功为本机24输入/32输出MiniNDN，非Tiger32/32 | `.tmp/spec235-assets/host-cold-warm-r4.log:3`、[T001历史](#t001-历史证据) | 只保留历史LOCAL范围，不关闭Tiger任务。 |
| 217 cases为CLI oracle收据夹具 | `.tmp/spec235-assets/slurm-fixed-oracle-native-fixtures-r2.log:1` | 不证明真实GPU、SIF或分布式推理。 |
| 27B原八层严格比较失败；舍入诊断成功不覆盖原失败 | `qwen27b-graph-audit/operator-preflight/eight-layer/exact-replay-and-negative.log:15-17`、`rounding-boundary/split-diagnostic.log:1-6`（均在`.tmp/spec235-assets/`） | 未执行完整27B；同源完整模型、数值和CUDA资格仍缺。 |
| 27B算子/系数存在兼容及数值边界 | 同一`operator-preflight/fp16-execution-r1.log:11-14`、`check-rmsnorm-impact.log:2-3` | 原MHA拒绝、RMSNorm输出差异保留；需要合格候选，不能靠诊断图/容差替代。 |
| 本机模型副本已按用户要求回收，旧路径不再可靠 | [清理收据](../../evidence/disk-cleanup-20261122/README.md) | 配方/身份保留；输入仅从Tiger可验证资产或声明准备步骤取得，不恢复本地模型。 |

**Batch growth decision：** 本次仅收敛四份文档，复用六个任务ID；不新增产品任务、报告层级、
构建或实验。FR/SC对应关系仍在spec，技术细节在design，顺序在plan，状态和实际收据只在本文件。
已完成代码改动不撤销、不提交、不推广；对实验真正阻塞的缺陷记录首边界并交外部候选交付。

**Workflow gap：** `python3 skills/speckit-code-design/scripts/verify-spec-kit-sync.py --require-entrypoints`
返回exit1：11/11仓库入口可用，但个人shared skill的`SKILL.md`及六个reference与仓库不同。
本次按仓库技能执行，不自动覆盖个人安装。constitution仍是占位模板，采用AGENTS及用户决定；
已加载`/home/ndn/.codex/skills/review-agent/SKILL.md`开展只读文档复审；不据此宣称产品门禁通过。文档结构检查不产生STATIC_PASS/BUILD_PASS/DONE。

## T001

- [x] 接纳Tiger远端实验环境、可用候选与模型输入位置。

**Design binding：** [D0](design.md#d0--实验范围与执行位置)、[D1](design.md#d1--模型与两段契约)、
[D2](design.md#d2--两主机部署与协议)、[P1](plan.md#p1--冻结材料与安装候选)。
本任务只接纳0.6B最小可执行远端候选和公共入口，不等待4B/27B完整资产或布局资格；
各模型后续准备属于T002/T004/T005。不包含产品代码设计/修改。

1. 取得可验证认证与全群/在途快照；缺GPU则同轮申请Tiger CPU，先完成可运行准备。
2. 复用已冻结SIF/wheel/模型；缺失时在Tiger CPU allocation沿维护入口构建/安装/准备，
   逐项记录candidate与该最小运行所需输入身份、quota/存储峰值及真实安装入口验证。
3. 在 Tiger 完成定向 C++ 检查。使用维护入口在两台物理节点启动作业专用 NFD，
   核对双向 face、服务/同步组/Producer 前缀路由和生效转发策略，验证双向 Interest/Data。
   使用同一候选完成 0.6B CPU PP 1:1 两轮、独立参考、实际跨节点张量消费和自然清理。

304663已发布0.6B和4B的source-cache。部署准备器仍要求通过安装清单逐项验真的宿主前缀，
并调用原生 `ndnsec`、`ndnsf-identity-check`、`ndnsf-di-tokenize-input`。
304665核验候选SIF原生身份工具、镜像安装清单和独立宿主入口。304667复用同一候选，
从宿主运行准备器，以独立HOME调用镜像内原生工具，使用同版宿主Ops核对正式配置及信任输入。
304668运行唯一的宿主管理入口，正式0.6B CPU子作业304669已在itiger10/11启动。
管理入口规范化配置SHA-256为 `92da7fb12f8164127614bf15c812569abb87463c493826962cfa594a65721066`。
[提交收据](../../evidence/spec235-tiger-06b-cpu-owner-submit.log)及[作业回执](../../evidence/spec235-tiger-06b-cpu-owner-progress.log)。Authority公钥挂载准入失败后，304670重新准备，304672执行双机重试。

**验收：** 有远端job/日志、准确候选/配置/输入清单和小模型独立参考/自然清理证据；
拒绝错摘要、缺入口、错挂载或授权，不用help/import/fixture替代生产闭环。实际双物理节点留各实验验收。

## T002

- [x] GPU无合格资源或仍排队时，收集Tiger CPU结果。

**Design binding：** [CPU调度](plan.md#gpu-缺位时先执行的-cpu-工作)、[D3](design.md#d3--gpu-与独立-oracle)。
依次推进0.6B、4B、27B的可接纳准备、完整独立参考及CPU PP 1:1；不依赖T003 GPU成功。
按资源/能力选择真实CPU作业，记录无法接纳模型的具体边界，不能偷偷替换精度或模型。
优先双物理节点；单机两Provider与子图诊断分别标范围。CPU成功仍保留GPU NOT_RUN。

**验收：** 实际job与CPU设备、两轮32/32、跨节点activation、逐token参考、checkpoint/warm接续、
资源与清理。单机结果不证明跨主机；只准备成功不能写CPU推理PASS。

## T003

- [x] 在冻结候选上取得0.6B双GPU PP 1:1 cold/warm。

**Design binding：** [D2](design.md#d2--两主机部署与协议)、[D3](design.md#d3--gpu-与独立-oracle)。
核验两台主机各独占GPU、完整实际CUDA计算与双向NDN依赖；独立Tiger oracle及自然清理完成后，
才解锁该候选的4B/27B GPU。新候选/共享运行闭包使此门失效时重验，不能沿用旧SIF小模型PASS。

**验收：** D3全部GPU条件及两轮32/32；缺CUDA、缺child/profile、错设备、缺warm状态或缺参考
均不能PASS。当前217例收据夹具不算本任务实验成果。

## T004

- [x] 用同一维护入口收集4B双GPU PP 1:1结果。

**Design binding：** [D1](design.md#d1--模型与两段契约)、[D3](design.md#d3--gpu-与独立-oracle)。
GPU执行依赖T003；CPU准备/参考/推理可走T002。按冻结36层与实际FP16/INT4图核对两段、
全侧车、资源、CUDA及未切分参考。只消费已交付profile/adapter，缺入口或算子留首失败，转外部交付。

**验收：** 真实两GPU主机、两轮32/32和D3独立核验；历史整图CPU、切点探针及catalog预检不替代。
用户于 2026-11-22 确认保留 CPU 整图严格逐 token 验收。305195 和 305229 的整图 CUDA 结果仅用于诊断。
最终 PP 1:1 实际作业 305286、独立 CPU 参考305272均为 COMPLETED 0:0。冷暖 wall 为 78.286/1.165 秒。
[身份、性能与自然清理收据](../../evidence/spec235-tiger-4b-cpu-owner-progress.log)。

## T005

- [x] 收集27B完整同源FP16模型的双GPU PP 1:1证据。

**Design binding：** [D1](design.md#d1--模型与两段契约)、[D3](design.md#d3--gpu-与独立-oracle)。
GPU执行依赖T003；模型下载/导出/归并、CPU参考及算子准入在Tiger CPU allocation先做。
完整图/权重来源、embedding、位置与KV/卷积/递归状态ABI、独立整图参考均须有真实证据。
若公开图差异、warm mask、RMSNorm或装配/容量边界未解决，冻结拒绝或失败并等外部候选，
不在本机继续小图诊断，不在本Spec开发一套新运行时。

**验收：** 完整27B实际权重、两GPU节点32/32 cold/warm、真实CUDA与跨节点依赖、
独立逐token与状态/认证范围、资源和非强制清理全部达标。子图成功、合成输入、结构摘要或CPU成功
均不能关闭27B GPU任务；原始严格比较失败继续保留。

实测305798在itiger02/05均执行CUDA，冷轮32个token与304932认证的原CPU输出逐个匹配，
wall/TTFT 572.127/569.422秒，S1跨节点获取33个激活对象，逻辑1,323,904 B。
暖轮signed ACK两卡free由48,477/48,479 MiB降至20,370/20,371 MiB，固定角色在
`ACK_CLOSED`拒绝，暖轮0 token。实际作业FAILED 1:0，两节点最终审计ZERO。
305759/305760因原作业失败未运行。修复 `bd1726fc5` 回收空闲CUDA runner并重新取样，
保持角色的完整预算和独立会话状态。完整复验依赖305803镜像、305812定向测试及
305814/305816同镜像0.6B CPU/GPU严格门禁。27B角色运行305818、签名认证305819和
独立CPU参考305820均保留原冻结输入。
[实际结果和重试收据](../../evidence/spec235-tiger-27b-cpu-owner-progress.log)。

原305798两角色确实以 adapter 路径提交且由 checkpoint 持有原 runner，前述空闲回收修复已撤销。
续轮修复 `fbd034450` 仅对固定 Provider 的同一 CUDA PP 角色及设备使用追加工作集预算，
继续检查完整设备容量、已签名运行时可用显存及原 Provider 绑定。执行前重新校验 checkpoint
对应的 CUDA runner、已加载模型产物和设备。305873镜像已封存且305897安装态定向回归16/16通过。CPU同镜像门禁305899通过。GPU原管理作业305901到时结束，实际305936冷暖各32/32与已冻结输出逐token匹配，留诊断结果。清理旧共享缓存后，完全相同的GPU门禁305960采用节点临时盘。物理GPU门禁305973和独立参考305960均通过。itiger05健康排空使305974在分配前取消；新配对itiger02/04下305976实际、305977 checkpoint认证、305978独立CPU整图参考依次执行。


305988 在 itiger02/04 完成两轮原生 CUDA 并复用原 Session，各角色无前缀重算，两节点最终审计 ZERO。
冷、暖 wall 分别为 452.834 和 3.087 秒。与原 CPU 参考比较，冷轮 32/32，暖轮 23/32，
首个差异在第 24 个生成 token，CPU 为 369，GPU 为 10551。此后序列已分叉。
独立验收和后续不等分仍等待基线通过。按用户确认，cold/warm 必须各 32/32 严格匹配原冻结 CPU 整图。
同前缀诊断 305992 在单 H100 上比较同一输入的原 FLOAT16 投影和 FP32 投影回舍入，两者均选 369。
原图 CPU/H100 稳定读取复查 305993/305994 均完成，在相同前缀下都选 369。
原整图两处切分边界对照 306002/306003 均完成。
探针镜像 305995 的同镜像 0.6B 实体 CPU/GPU 严格门禁 306004/305997、306005/305999 均通过。
双 RTX 6000 探针 306006 在冷轮第 24 步采齐两处切分张量，词表采样因 248320 超过旧上限 131072 终止。
诊断修复 306008 只允许本次冻结图的单行 FP16 词表，复用原生输出已有的主机副本。
安装态回归 306017 通过，实际接纳 248320 项和拒绝 248321 项。
只读准备 306013 和同镜像 0.6B 实体 CPU/GPU 门禁 306024/306010、306030/306012 已全部通过。
实机 306033 在 itiger02/04 完成两轮并自然清理，管理作业 306014 严格比较再次失败。
暖轮第 24 步，原 CPU 与原图 H100 两候选均为 23.3125，双 RTX 6000 的 10551 为 23.359375，369 为 23.3125。
双 RTX 在跨节点传输前的两处张量已有差异。306041/306042 同状态单步重放均通过，
换入这一时刻的实测切分张量后，两候选仍同分并选 369。末端对照图 306043 已封存。旧预检 306044 将唯一观测输出误列为状态，启动依赖 306046 取消。
预检 306052 已核验原有 128 个状态和单独的观测输出。实机作业 306061 将从同一个 RTX 激活
采原 FP16 分数、两列 FP32 投影和末端归一化张量。冷轮仍为 32/32，暖轮在 ACK_CLOSED 被拒。
冷轮约 671 秒，超过固定放置缓存 600 秒，认证会话有效期仍覆盖新请求。
`74606aa19` 在已验证会话放置下复用该授权持有的固定角色核心，使驻留追加预算脱离缓存有效期。
运行前沿用原角色与设备校验、当前签名能力和全设备容量门槛。
安装态 306108 回归 117/117，0.6B 物理 CPU/GPU 门禁通过。306148 完成两轮，暖轮严格仍为 23/32。
306183 同一个暖轮激活和完整词表的原生对照关闭低精度归约后选 369，306207 显式 FP32 回舍入也选 369。
模式 2 已从实验镜像 306196 的隔离环境读回。初次准备 306201 的镜像目录拼写错误，调度器随后取消依赖。修正实际发布目录后，原冻结图准备 306254、实机编排 306255、checkpoint 306256 和 CPU 整图复核 306257 已重新提交。
306277 在 itiger02/04 完成两轮原生 CUDA，两轮各 32/32 严格匹配 304932 封存的原 CPU 整图输出，两节点自然清理，零前缀重算。306256 独立验签通过。itiger02 的 CPU 内存排队，同一冻结部署的 worker itiger04 完成独立 CPU 整图复核 306294。两轮各验证 32 个 token 和全部 128 个参考状态摘要，前缀从 64 续到 128，内部 GPU 状态值数值覆盖见 D3。比例准备 306286–306289。itiger02 持续不响应，原比例作业 306295–306306 在分配前取消。替代比例样本统一使用 itiger05/06 的 RTX 6000，首批 306320–306331 等待 306294，后两组 306332–306363 按各布局首组严格结果解锁。
[本次双 GPU 和数值诊断收据](../../evidence/spec235-tiger-27b-cpu-owner-progress.log)。

## T006

- [x] 对通过相应基线的布局收集比例数据并完成结果矩阵。

**Design binding：** [D4](design.md#d4--动态布局与比例试验)、[P3](plan.md#p3--输出计时与重试)。
每模型/设备由自身PP 1:1解锁，先不等分PP，再按实际TP能力做TP 1:1及不等分。
未支持图只记录能力/拒绝证据并保留矩阵行，不把“扩展原生TP”作为本任务。
可比较格补三组独立cold/warm，每组保留oracle、失败分母、原始远端证据与清理收据；
模型图/精度变化独立列，不拿不同材料作布局因果比较。

修复镜像 `e4e77b33` 的 27B GPU 等分首组 `306799` 已在 itiger04/05 达到严格验收。
另三种布局接续本组独立参考 `306797`，同节点对的后续八组也已提交 Slurm。
首轮四个独立参考 `306797/306807/306810/306813` 已全部通过。八组按前组验收成功逐组启动。等分第二组 `306864/306816/306817` 和 1:2 第二组 `307035/307033/307034` 已通过。后者在相同型号的 itiger04/06，计时按节点对记录。
当前候选已通过 12/12 组严格输出验收。3:1 第二组 `307052/306824/306825` 在 itiger04/05 通过，冷暖各 32/32 匹配冻结和独立 CPU 整图输出，两侧原始 profile 的摘要已复核。1:3 第二组 `307107/306828/306829` 也在同一节点对通过相同验收，双侧原始 profile 已归档。等分第三组 `307126/306832/306833` 已通过同一严格验收，两侧原始 profile 已核对摘要。1:2 第三组 `307194/306836/306837` 在 itiger04/05 通过严格验收，双侧原始 profile 已归档。3:1 第三组 `307224/306840/306841` 在 itiger04/05 通过严格验收，双侧原始 profile 已归档。末组 1:3 `307232/306844/306845` 也在同一节点对通过严格验收，双侧原始 profile 已归档。
原 itiger05/06 队列 `306739` 在新节点对首组通过后确认从未分配并取消。
保留的 CUDA 收据含逐算子 ORT provider 归属，早期原始 profile 位于作业专属 `/tmp`。
独立分配 `306998` 在 itiger04 无法读回前五组原件。`307000` 已验证可从原分配内读取，
从 `307035` 起的七组复测均在各自的原 GPU 分配内归档两侧原始 ORT profile。14 份原始文件的摘要均已复核，非强制清理通过。
前五组已有严格输出结果和逐算子归属收据，旧作业的 profile 原文件已随分配释放。下文逐组索引列出同配置补采作业。
审计作业 `307006` 还核对了 40 组较早的 0.6B、4B 比例样本及物理门禁样本。
这些样本的 CUDA 归属、独立 CPU 参考和清理证据仍在，原始 profile 文件已随作业私有目录释放。
已确认代表样本 `305062`、`305502`、`305750` 的部署配置、SIF、ONNX 图和外部权重路径仍可访问。
Tiger CPU 作业 `307366` 已复核三个 SIF、两份 ONNX 图和两份外部权重的摘要。
0.6B PP 等分样本 `305062` 的同型号 itiger05/06 补采 `307515` 在 Provider 1 启动时遇到 Slurm CPU 绑定错误，双侧清理归零。
短探针 `307530`、`307534` 复现 GPU 步骤只得到六个分配 CPU 中的四个。
`307535` 在 itiger04/05 验证了启用整项分配的 GPU 邻近性约束后，普通步骤和 GPU 步骤获得相同的六个 CPU。
`307531` 在原故障节点对 itiger05/06 也通过。启用同一约束的实跑 `307538` 在 itiger05/04 通过严格 CPU、角色 CPU 隔离与双侧归档。
原队列 `307421` 从未分配，替代实跑验收后取消。计时按实际节点对保留。
0.6B PP 1:2 样本 `305192` 的同型号补采 `307558` 在 itiger05/04 通过，独立 CPU 和两份原始 profile 已核验。
4B PP 等分样本 `305502` 的同型号补采 `307546` 在 itiger04/05 通过，独立 CPU `307542` 和两份原始 profile 已核验。
按 Slurm 工作目录核对 40 组旧样本，39 组的镜像、模型和权重可在原路径访问。
门禁资产校验 `307388` 通过八个文件的摘要，包含旧 27B 图和全部外部权重。`306277` 的旧镜像仅在登录节点暂退目录可见，计算节点复验待恢复到共享路径。
旧 0.6B 物理门禁 `306625` 的同型号补采 `307496` 在 itiger07/10 的 Provider 启动阶段被 Slurm CPU 绑定拒绝。
复跑 `307502` 在 itiger07/10 通过同型号 GPU 验收。角色启动后接入归档，双侧原始 profile、独立 CPU 逐 token、checkpoint 与自然清理均通过。
4B TP 补采须归档 Provider 冷轮 `finalExecutionEvidence.entryProfiles` 引用的全部原始文件。
补采脚本已用全部 12 组历史 4B TP 收据核对 24 个角色的 1,764 条文件引用。
Tiger CPU 探针 `307383` 用 147 个小型测试文件验证批量复制、重复执行和损坏拒绝。
代表样本 `305750` 的补采已提交。CPU 准备 `307384` 通过后由 Owner `307385` 启动双 GPU，
随后由 `307386` 执行独立 CPU 整图复核。已启动实时观察器，要求两侧共 147 个文件全部归档。
`307384` 已通过。新旧两组的冻结输入、生成参数、模型、镜像和切分均一致，options 文件只有本次运行的 `generationId` 不同。
4B TP 双 GPU `307387` 在 itiger03/05 完成，独立 CPU 参考 `307386` 通过。冷暖各 32 个 token
匹配冻结与新 CPU 整图输出。147 份原始 profile 的摘要、冷轮请求和逐条 CUDA 归属均已复核。
原 4B TP 1:2 样本 `305800` 的同型号补采 `307435` 在 itiger06/05 通过。独立 CPU `307434` 验证冷暖各 32 个 token、
checkpoint 与自然清理，147 份 profile 均已复核。原 itiger03/05 队列 `307417` 从未分配，补采通过后取消。
4B TP 3:1 样本 `305861` 的同型号补采 `307545` 在 itiger06/05 通过，独立 CPU `307544` 和 147 份原始 profile 已核验。
两组都验证了邻近性约束下每台节点的完整六 CPU 集合和角色隔离。原队列 `307458/307469` 从未分配，验收后取消。
4B TP 1:3 样本 `305896` 的同型号补采 `307559` 在 itiger06/05 通过，独立 CPU `307557` 和 147 份原始 profile 已核验。
4B 四种 TP 比例均已完成一组归档补采，每种还缺两组对应补采。旧样本的原始文件仍按缺失记录。
其余八组已在 Tiger 启动串行补采。首组对应旧样本 `305794`，准备 `307560` 已核对冻结配置，
Owner `307561`、itiger06/05 双 GPU `307563` 和独立 CPU `307562` 已提交。每组验收后才提交下一组。
首两组 `307563`、`307574` 均已严格通过，各自的 147 份原始 profile 逐份复核。
剩余十组 0.6B PP 已安排在 itiger05/04 串行补采，首组旧样本 `305095` 的 CPU 准备为 `307564`。
首组实际双 GPU `307567` 已启动，Owner `307565` 负责随后在 itiger05 运行独立 CPU 参考。
该轮在 worker 的 NFD 路由配置阶段退出，未启动 Provider。失败记录已保留。使用新准备 `307586`、
Owner `307589` 与独立端口恢复串行批次。
复跑 `307592` 已严格通过，两份 profile 逐份核验。
余下十一组 4B PP 已在 itiger04/05 安排串行补采。首组 `305519` 的准备 `307566` 已与旧配置 `305405` 核对，
冻结输入和 SIF 匹配，Owner `307568`、独立 CPU `307569` 已提交。
实际 GPU `307570` 在 itiger04/05 完成，双节点自然清理、冻结 token 与两份原始 profile 已核验。
原 Owner 先于 GPU 分配退出，CPU 依赖被取消。已核对同一运行身份并补交独立 CPU `307588`，
后续十组等待该组完整验收。
itiger04 CPU 排队延长后，参考 `307588` 迁移到同一运行的 itiger05，替代作业 `307624` 已通过。
两份原始 profile 已复核，后续 PP 串行批次已恢复。
旧 27B 镜像恢复写入项目盘遇到配额上限。共享 HOME 尝试也未完成，两个临时文件已清理，原归档保留。
共享存储全树盘点 `307590` 达到 Slurm 时限。已定位两个独立 inode 的大基础镜像，
CPU 作业 `307597` 确认它们的字节摘要不同，保留两份文件。
改用已验证的计算节点私有暂存，在 itiger04/05 的 CPU 作业 `307598` 中传输并校验旧镜像。
该作业已完成，两节点均匹配原 SHA256。
旧 27B 门禁的准备 `307599`、Owner `307600`、在线认证 `307601`、独立 CPU `307602` 已按依赖排队。
准备 `307599` 已与原冻结配置核对通过，实际双 GPU `307603` 已在 itiger04/05 启动，
两侧 Provider 和 Requester 就绪后已接入归档。
实际 `307603` 冷暖各 32 个 token 均匹配冻结 CPU，两份原始 profile 的摘要和 CUDA 归属已核验，
在线认证 `307601` 两轮通过。独立 CPU 从未分配的 itiger05 作业 `307602` 迁到 itiger04 作业 `307634`，仍待完成。
替代 CPU 已在 checkpoint 有效期内开始，并保持 8 核 / 160 GiB，Slurm 分配 25 分钟回填窗口。
独立 CPU `307634` 已通过，冷暖各 32 个 token，前缀 64/128、每轮 128 个参考状态摘要与自然清理均核验。
该历史门禁补采已验收。回收 `307643` 删除 itiger04/05 两份节点镜像，共 8,659,001,344 B。
独立检查 `307646` 确认两个路径均不存在，同 UID 下的进程也没有持有或映射已删除的镜像。
已接受的十五组历史补采由 Tiger 只读审计 `307632` 复核原、新配置身份、严格 CPU 收据与 1,045 份 profile。
另两个旧门禁 `305080` 和 `305286` 的 CPU 准备 `307581`、`307582` 与旧配置核对通过，
Owner `307587`、`307583` 已提交，后者的实际 GPU 为 `307585`。
旧 4B 实际 GPU `307585` 已正常退出，独立 CPU `307584` 仍待核验。旧 0.6B 实际 GPU 为 `307591`。
旧 4B 参考由同一部署的 itiger05 作业 `307623` 执行并严格通过，原排队作业未获分配即取消。
旧 4B 门禁的两份原始 profile 已复核。
旧 0.6B 门禁 `307591` 的独立 CPU、checkpoint、自然清理与两份原始 profile 均已验收。
共享项目盘配额在 18:43 中断三组 Owner，未验收 GPU `307625`、`307660` 的失败收据保留。
旧基础镜像经 CPU `307670` 验证归档后，从项目盘回收 4,089,980,928 B，16 MiB 写入和 fsync 复验通过。
两组失败样本用新运行身份继续补采。未分配的 4B PP `307669` 恢复排队后预计等到凌晨，
已在 itiger06/05 重新核对冻结准备 `307685`，替代 Owner `307686` 和独立 CPU `307687` 已提交。原作业确认始终未分配后取消。
0.6B 的无固定 CPU 节点 Owner `307690` 已提交 itiger05/04 双 GPU `307692`，独立 CPU `307691`
安排在该部署的 control 节点。原 Owner `307681` 从未分配，已取消。
`307692` 的预计开跑时间已到 Owner 到期边界。确认始终未分配后，保留冻结准备 `307680`，
改用同型号 itiger05/06 的 `307696`（Owner `307694`，独立 CPU `307695`）。轮次、GPU 预算和 CPU 验收相同。
该轮的独立 CPU、checkpoint、两份原始 profile 与自然清理均已通过。
补采 `307293/307291/307292` 已通过严格验收，两侧原始 profile 摘要均已复核。
它提供 1:2 在 itiger04/05 上的第三组同节点对性能样本。原 12 组的样本分母保留。
其余四组已按独立 CPU 参考通过后串行启动。同一候选的原样本与补采作业对应如下。

| 原 GPU 作业 | 布局 | 准备 | Owner | 补采 GPU | 在线认证 | 独立 CPU 参考 |
| --- | --- | --- | --- | --- | --- | --- |
| 306799 | 1:1 | 307349 | 307350 | 307365 | 307351 | 307352 |
| 306864 | 1:1 | 307353 | 307354 | 307390 | 307355 | 307356 |
| 306859 | 3:1 | 307357 | 307358 | 307393 | 307359 | 307360 |
| 306863 | 1:3 | 307361 | 307362 | 307418 | 307363 | 307364 |

表中四组均在 itiger04/05 完成。每组冷暖各 32 个 token 与冻结 CPU 及新原生 CPU 整图输出逐个一致，
两轮均核验 128 个参考状态端口、checkpoint 认证、双节点 CUDA 和自然清理。
当前候选的七组原始样本和五组补采共归档 24 份原始 profile，均核对请求身份、文件摘要和逐算子归属。
Tiger CPU 审计 `307791` 重新读取了全部 24 份文件，验证各自物理节点、请求和 CUDA 算子归属。

历史 40 组同配置补采全部通过，包括 0.6B PP、4B PP、4B TP 各 12 组及四个物理门禁。
最终一组 `305227` 的补采是双 GPU `307792` 和独立 CPU `307790`。Tiger CPU 审计 `307794`
逐组复核了 Slurm 作业、冻结图和布局身份、冷暖各 32 个 token、认证 checkpoint、双节点自然清理，
并重新读取校验了全部 1,820 份 profile。原作业的输出、计时、CUDA 收据和失败记录继续按原作业号引用。
补采产生的原始文件绑定各自新作业的 boot 和配置。同型号换节点的性能数据按实际节点对记录。
两次审计路径、摘要和各次补采身份见 [实验账本](../../evidence/spec235-tiger-27b-cpu-owner-progress.log)。

**验收：** 24GPU格均有实际状态/证据或未跑原因，已接纳格满足D3及采样要求；
CPU单列不填GPU空缺。矩阵记录完整不代表未跑GPU实验完成；T003/T004/T005只能按真实验收关闭。

<a id="t007"></a>

## T007

- [ ] 通过通用原生分片路径实现 Qwen3.6-27B FP16 TP 1:1 与 Hybrid `[2,1]`，
  并在 Tiger 完成 P4 的最小正式样本及测量。

**Design binding（DRAFT）：** [当前调用边界](design.md#d5-baseline)、
[共享契约](design.md#d5-shared-contract)、[类及方法改动](design.md#d5-call-chain)、
[独立判据](design.md#d5-acceptance)。正式 FP16 图的 attention/MLP 连线和状态轴已在 Tiger 核对。
门控 MLP、GQA 与线性注意力的物理切片已经通过独立原生数值验证，小型两层图已覆盖整图
有状态 CALL 规划、逐 stage 放置和准备事实重开。待在正式模型上验证完整的装配、恢复与
独立数值比较。同一语义结构的尺寸和量化变体走同一入口，按图的实际编码处理稠密或打包投影。

**执行顺序：** [P4](plan.md#p4--27b-fp16-tp-与-hybrid-交付顺序)。规划、材料变换、装配、
状态与 oracle 作为同一批审查；复用 Waf `model-contracts`、`spec242-hybrid-cut-tests`、安装态
requester/provider/`multiturn-oracle`。状态数值验收按 D5 的 `CompleteKvReplay` 逐轮核对实比范围；生产提交与补偿用 `di-core-operation-closure` 验证。27B 准入和资源优先级以 P4 为准。
TP 和 Hybrid 均为必验，结果与同候选 PP 对照追加至下方。图无法被现有合同表达时，
先更新 D5 的相关类、字段和拒绝行为再实施。

**本次文档检查：** 隔离拉取并按 Git 对象核对 61 份源码/注册文件。两路复审核对了入口拓扑、FP16 端口、缓存重开与 child 状态、提交收尾及三角色 oracle；修正已并入 D5/P4。
`verify-spec-kit-sync.py --require-entrypoints` 识别了 11/11 个仓库入口，因个人技能副本差异返回 FAIL，
记录为 workflow gap。未同步个人技能，未写入 STATIC_PASS/DONE，未改产品源码，未构建或运行实验。

2026-12-01 检查点（T007 启动）：已重新拉取 `origin/Experimental` 至 D5 固定基线
`be40696752e1`（与设计一致），在独立 worktree `../NDN_Service_Framework-t007` 建产品分支
`spec235-t007`（基线树干净）。冻结 27B 图事实（`evidence/spec235-tiger-27b-layout-diag-304438.json`）：
131 输入 / 129 输出、64 层、16 个全注意力层（3,7,…,63）、48 个线性注意力层（conv/recurrent）、
128 个 KV 状态端口（64×key/value 对）、901 个外部权重区间、两 stage 字段集。Tiger 登录
（`tma1@itiger.memphis.edu`）从当前网络端口 22 超时（解析到 10.41.41.31，需校园网/VPN），
故 Tiger 侧的图核对与 GPU 运行暂不可执行。下一步（本地可做）：按 D5 扩展
`NativeSourcePartitionProfile`（纯 TP 单 stage、Hybrid 三角色两段一次 handoff，保留旧四角色
映射），再改 catalog/transform/状态绑定/装配/oracle；Tiger 恢复后先 0.6B GPU 小模型门，再 27B。

2026-12-01 04:45 -06:00（VPN 恢复后）：Tiger 登录可用（`tma1@itiger.memphis.edu`，节点 itiger，
UTC 04:41）。资源快照：itiger01 = 8×H100 80GB（MIXED，AllocTRES cpu=48/mem=640G），
itiger02–06 = 8×RTX 6000（MIXED），itiger07/08/10 = 8×RTX 5000（MIXED），itiger09 inval、
itiger11 drain；当前自有作业 wan271 系列占 itiger04/06；无生效预约（root_3 为 2027-01 维护窗）。
项目盘 156G，含 27B FP16 资产与历史候选 SIF。

D5 第一项产品改动已落地并验证：`ProviderRoleWorker` 的 sealed 单值 SUM 现在接受 FP16 端口与
view（归约仍由 `sumTensorBundleViews` 用 Float32 累加并一次舍入），提交 `341f1d250`（分支
`spec235-t007`，基线 `be40696752e1`）。本地 `--with-tests` 构建通过，
`spec242-hybrid-cut-tests` 63 例零错误（`NDNSF_DI_WORKER_BINARY` 指向同树
`DI_NativeOnnxAssemblyWorker`）。

同一验证循环又落地三项（每项均重编 DI 库 + 63 例回归通过）：
- `4c63a9877`：`native-onnx-source-transform` 的 initializer 元素宽度、源端口 dtype 与
  CALL value-info dtype 接受 FP16（原来只接受 FLOAT/INT64）；
- `2b037d7b2`：catalog 的 block-program frontier 与 paired-FFN window 接受 FP16
  （保留精确静态形状与字节数要求）；
- `e5c442b72`：`makeReceivingStageReduction`（两 stage：双 rank → 单 tail）接受 FP16 边界端口，
  这是 Hybrid `[2,1]` 拓扑所需的接收端归约计划；
- `b13f202f8`：为上述 FP16 接收端归约补回归（同一 baseline 改写为 float16，要求归约计划、
  receiver 的一个 SUM 与 ACTIVATION 边界仍成立）；
- `e694fe6f6`：两项通用两 rank 布局推导（`deriveNativeOnnxTwoRankLayouts`）原来只接受 FLOAT
  的 initializer/port 形状；现同时接受 FP16——这是纯 TP 1:1 在 FP16 图上能建立布局的前提。
  两个 focused 套件复跑均零错误。

2026-12-01 00:10 -06:00：D5 的"冻结图事实"已补齐到可直接编码的程度，全部由**本地解析
`model.onnx` 的 GraphProto** 得到（未复制权重、未提交集群作业、未改产品代码）：
- 1,813 节点、131 输入、129 输出、901 外部权重区间；
- 128 个状态端口 = 32 个全注意力 KV（`past_key_values.<3,7,…,63>.{key,value}`，float16
  `[batch,4,seq,head]`）+ 48×2 线性注意力状态（`past.<layer>.conv` float16 `[batch,10240,3]`、
  `past.<layer>.recurrent` float16 `[batch,48,128,128]`）；
- 逐层投影 extent：全注意力 `q[5120,12288]`、`k/v[5120,1024]`、`o[6144,5120]`、
  `gate/up[5120,17408]`、`down[17408,5120]`；线性注意力 `qkv[5120,10240]`、`z[5120,6144]`、
  `a/b[5120,48]`、`conv1d[10240,1,4]`、`out[6144,5120]`。
证据：`evidence/spec235-27b-frozen-graph-ports.json`、`evidence/spec235-27b-layer-extents.json`；
结论已写入 design.md 的 D5「冻结图的已核对事实」两节。据此，两 rank TP 必须按层类区分
（KV 4 头只能 2+2、`o/down` 走输入轴 partial、线性层按 `qkv/z/conv` 通道与 48 状态头分片）。

2026-12-01 00:55 -06:00 T007 代码进展（分支 `spec235-t007`，每项均有构建 + 两个 focused 套件证据）：
- `9a9e5066f`：`NativeOnnxTwoRankLayout` 记录 `extent`；operator-layout wire 写 3 元素、读端兼容
  2 元素（缺 extent 记 0 并回退到张量表）；`native-onnx-rank-transfers` 的结构化绑定与回退同步。
- `e20e7f548`：profile 增加 `NativeSourceRankAxis`/`rankAxes`；catalog 的 `sharedShardAxis` 从已验证
  布局取出唯一一致区间并填充；策略的 `TENSOR_PARALLEL` 分支优先消费 `rankAxes`（Conv 路径保留
  回退），因此无 Conv 的注意力图不再被 `has no sharded Conv` 拒绝；新增
  `validateNativeSourceRankAxes` 全覆盖校验与 `SourceRankAxesMustTileTheirAxis` 单测。
- `410d900e8`：rank-axis id 必须是 `source-axis-<index>` 形式（拒绝任意标签），负例入单测。
- `e7a147910`：FP16 图走到 INT4 分片规划器时，不再报含糊的 `has no MatMulNBits operator`，
  而是统计 `GroupQueryAttention`/`CausalConvWithState`/`LinearAttention` 节点并报"FP16 融合注意力导出"，
  便于 Tiger 侧按"明确原生不支持"记 `NOT_SUPPORTED`。
- 已知限制（已写入提交说明）：3 元素 wire 旧读端不可解析，不支持新旧混跑。

2026-12-01 01:05 -06:00 T007 方向修正（证据：`evidence/spec235-27b-op-census.json`）：27B FP16 全图
1,813 节点中 **498 个不在通用两 rank 布局白名单内**——`SkipSimplifiedLayerNormalization`(128)、
`LpNormalization`(96)、`CausalConvWithState`(48)、`LinearAttentionGate`(48)、`LinearAttention`(48)、
`GatedRMSNorm`(48)、`SimplifiedLayerNormalization`(33)、`MRotaryEmbedding`(32)、
`GroupQueryAttention`(16)、`ReduceSum`(1)。因此"放宽 dtype/形状后复用现有两 rank 布局"不可行；
纯 TP 必须走"每 rank 跑全图、仅对可切权重轴分片"的路径（MatMul N/K、GQA 的 4 个 KV head、
conv 的 10240 通道、recurrent 的 48 状态头），融合算子是否可逐 rank 复制须逐类证明状态轴归属。
本轮之前的 `rankAxes`/`extent` 改动仍是该路径的必需基础设施（布局需要 extent 才能定 shard 区间），
但不足以单独完成 T007。

按修正路径的实施入口（已核对源码位置）：
1. `native-qwen-tensor-split.cpp:466` 的 `deriveQwenTpShape` 在 `node.op_type() != "MatMulNBits"` 处
   跳过并最终在 `:532` 报 "has no MatMulNBits operator" —— 这就是 FP16 图被拒的实际位置；
   需为 FLOAT16 的 MatMul 权重补一条同类几何提取（K/N 来自 initializer 维度，已实测：
   q[5120,12288]、k/v[5120,1024]、o[6144,5120]、gate/up[5120,17408]、down[17408,5120]）。
2. `assembleQwenTpEntryTable`（`:1696`）按 INT4 的 `_Q4`/`_scales` 配对切分；FP16 需按
   `sliceNativeOnnxFloatInitializer`（已支持 FP16 宽度）切同一批 initializer，并保留
   `GroupQueryAttention`/`CausalConvWithState`/`LinearAttention*` 等融合算子逐 rank 整份复制。
3. 切分轴：全注意力 q 按 48 head、k/v 按 4 KV head（2+2）、o/down 按输入轴 partial；
   线性注意力 qkv 按 10240、z/out 按 6144、conv 按 10240 通道、recurrent 按 48 状态头。
4. 状态端口按 D5 表逐类绑定（32 KV + 96 递归），不允许整层复制。
   **实现前务必按 GQA 属性核对轴**：`GroupQueryAttention` 声明 `num_heads=24`、`kv_num_heads=4`、
   `head_dim=256`，因此 `q_proj[5120,12288]` 是"内容 6144 + 门控 6144"，不是 48 个 head；
   `k/v_proj[5120,1024]` 是 4 个 KV head；`o_proj` 的 K=6144 才是 24×256。按 48 头切会把内容与
   门控错位（该纠偏已同步到 D5 表格与 `evidence/spec235-27b-layer-extents.json`）。

下一处改动的确切接口（已核对源码，按此实施即可，不引入新类型族）：
1. `NativeOnnxTwoRankLayout`（`native-source-transform.hpp`）增加 `extent`（源轴总长，由
   `deriveNativeOnnxTwoRankLayouts` 从已核对的张量形状填入）；`operator==` 与全部构造点同步；
2. `NativeSourcePartitionProfile` 增加 `std::vector<NativeSourceRankAxis> rankAxes`
   （`{id, begin, end, extent}`，按 rank 顺序、来自已验证布局），由 catalog 在
   `InspectNativeOnnxTensorParallelGraph` 之后填充；
3. `NativeSourcePartitionStrategy` 的 `TENSOR_PARALLEL` 分支：`rankAxes` 非空时用它构造
   `rankedAxes` 与 stage digest（Conv 路径保留为回退），从而让无 Conv 的 FP16 注意力图也能
   得到合法的两 rank stage；
4. 同批补齐 profile 的 stage 窗口（纯 TP 单 stage；Hybrid `[2,1]` 两 stage）与逐 entry
   `localStateSlots` 生成。

下一处已定位的 T007 阻塞（本轮静态审阅，未改代码）：`NativeSourcePartitionStrategy` 的
`TENSOR_PARALLEL` 分支从 **sharded Conv** 取几何（`tensor source partition has no sharded Conv`），
并用 conv-output-channel 轴构造 stage digest。27B FP16 注意力图没有 Conv，两 rank 布局来自
`deriveNativeOnnxTwoRankLayouts` 的逐节点 `{axis, split}`（注意力/MatMul 走 head 轴）。因此纯 TP
1:1 需要把 stage-layout digest 改为由实际布局决定（逐输出张量的 axis/split 集合），而不是 Conv
通道；这是 profile/stage 窗口改造的一部分，须与三节点 Hybrid 的 stage 描述一起实现。

P4 要求的两个 focused 套件在同一候选上均通过：`spec242-hybrid-cut-tests` 63 例零错误；
`model-contracts` 以 `--run_test='!Spec175NativeAssembly/DirectInt8CandidateAssemblyRunsOrtAndContinuation'`
运行 **exit 0、零错误**（被排除项是需要 `NDNSF_SPEC190_RUN_INT8=1` 与 INT8 模型的显式门禁用例，
缺输入时按设计以名称失败，不属回归）。下一步：`NativeSourcePartitionProfile` 的有序 stage 窗口
（纯 TP 单 stage 2 rank；Hybrid `[0,32):[rank0,rank1]` + `[32,64):[tail]`），随后 catalog 的
FP16/状态入口、transform 的 FP16 宽度与装配/oracle。

2026-12-01 接续 DSH。产品实现沿 spec235-t007（交接末尾 b4498d6a6）继续。
Tiger 上的 PP 作业 307126 使用资产 305755，按部署配置及现场文件核实 raw/canonical SHA256，
在集群原地检查 16 个全注意力和 48 个线性注意力层的投影、常量与状态端口，结果见 D5。
正式图有 2,243 个节点，早期诊断图有 1,813 个节点。共享几何的结论已用正式图复核。

提交 `7dfb748fb` 在同一 ONNX 投影入口处理 FP32/FP16 稠密权重和块 32 INT4 的
FP32/FP16 scale。两种 FP16 宽度使用相同切片方法并比较权重字节。两个 rank 的区间和
各 layout 的实际分界须一致。fixed Slurm oracle 对声明三个角色的 GPU 配置核对三个独立
Provider、物理主机和设备，另保留唯一采样者及逐轮回执检查。原生 CLI 夹具覆盖三角色
接纳、缺 GPU 验收选项和两个 Provider 同机拒绝。

同候选 Waf 构建产物包含 DI、装配 worker、`model-contracts`、`spec242-hybrid-cut-tests`、
`multiturn-oracle` 和 `di-cli-oracle-tests`。本地 `model-contracts --run_test=Spec182NativePlanning`
55 例通过，`spec242-hybrid-cut-tests` 63 例零错误，`di-cli-oracle-tests ./multiturn-oracle`
220 例通过。三角色结果来自受控证据夹具。当前首个实现边界仍是 27B 混合注意力和门控
MLP 的通用有状态 CALL 与 PP 边界生成。随后按 D5 校验状态接续与独立整图参考，再走 P4。

提交 `73af1349d` 扩展目录、签封 recipe、Provider 能力、角色预算及装配检查，使用同一
FFN partial 机制规划和降低六节点门控 MLP。Tiger 原地核对正式图 `1b4c20e5…` 的 64 个
门控层。本地 4B INT4 图 `a8d986cc…` 的 36 个门控层使用同样的操作数连线。
该候选 Waf 构建 `di-native-provider,model-contracts,spec242-hybrid-cut-tests,di-native-assembly-worker`
通过。原生规划 55 例、12,314 条断言通过，Hybrid 63 例零错误。静态形状的 C++ 夹具比较
FP32、FP16 与块 32 INT4 的 rank 输出之和与相应未切分 ORT 输出，并拒绝错误 gate 连线。
这批验证覆盖 MLP 和原有 Hybrid 回归。混合注意力的有状态 CALL、逐 stage 放置、
暖轮恢复与 Tiger 冷暖资格待完成。

提交 `6b659d7da` 增加共享 GQA rank 降图，以 KV 头区间同时缩窄投影、RoPE/MRoPE 和
past/present 成对状态端口。Tiger 原地核对正式图 `1b4c20e5…` 全部 16 个 GQA 的
默认域归一化、MRoPE 包装和形状常量。首轮夹具在 ORT 加载时因归一化域错配拒绝，
按正式导出域重试通过。相同候选 Waf 构建 Provider、装配 worker 及回归套件通过。
原生规划 56 例、12,445 条断言通过，Hybrid 63 例零错误。GQA 夹具逐值比较未切分参考
和两 rank 的投影归约，同时核对每个 rank 从非空 past 续写的 K/V。FP16 动态维与
MRoPE 头数已做结构核验，另验证了外部 sidecar 降图后回读一致。

提交 `d2e804860` 将 GQA 的 rank 状态接到 V2 Selection 校验、认证材料重建、装配和现有
`NativeEntryRunner`。本地 CPU ORT 夹具核对两 rank partial 之和及 K/V 与未切分参考一致。
在 rank 0 入口，经真实 Session 提交冷轮、恢复到新会话并继续执行，K/V 从 64 B 增至 128 B。
覆盖缺状态、缺 SUM、错配及错序拒绝。Waf 以 ORT 1.26.0 构建
`di-native-provider,model-contracts,spec242-hybrid-cut-tests,di-native-assembly-worker` 通过。
指定 `NDNSF_DI_WORKER_BINARY` 后，原生规划 56/56（12,484 条断言）、Hybrid 63/63、
受保护源入口缓存重开及破坏拒绝 1/1（28 条断言）通过。Hybrid 首跑未设置 worker 路径，
在夹具定位 worker 时拒绝。现有回归覆盖已支持的稠密和块 32 INT4 投影。
真实图的线性注意力、整图候选派生、安装态闸门及 Tiger 验收仍待完成。

提交 `1b917ebbd` 在共享投影切片中加入有序不相交区间。稠密和块 32 INT4 使用相同范围，
打包权重和 scale 一起重排。两种投影的分段 K 与 N 结果均与同一个独立稠密 ORT 参考一致。
验证了 sidecar 的准确读范围，以及重叠、倒序和 INT4 K 轴未对齐拒绝。相同 Waf 目标通过。
原生规划 57/57（12,536 条断言）、Hybrid 63/63、受保护源入口缓存重开 1/1 通过。
Tiger 原地统计确认正式 `1b4c20e5…` 的 48 个线性层共用 D5 记录的连线和形状。

提交 `7a81fa46a` 以实际图连线选择线性注意力降图，共用稠密与 INT4 投影切片、KV 状态合同
和 sidecar 写入。卷积状态按 Q/K/V 三段取本 rank 的通道，递归状态按值头取同一组。
覆盖状态轴错误和中间量被窗口外消费时的拒绝。首次 Waf 在只读 initializer 查找处失败，
修正后 ORT 1.26.0 构建、规划 58/58（12,564 条断言）、Hybrid 63/63、受保护缓存 1/1 通过。
该运行时缺 `LinearAttentionGate`，线性用例执行结构和负例。原生降图产物在独立 ORT 1.31.1
探针执行稠密 2 组与 INT4 4 组的两轮参考，比较 4,480 个值，最大绝对误差 `2.32831e-9`。
ORT 1.31.1 完整 Waf 首次链接把部分应用目标绑定到宿主旧 ABI，加载时拒绝。隔离挂载相同
1.31.1 SDK 和 DSO 后，DI 库、装配 worker 及两个测试目标的 ELF 均绑定 `VERS_1.31.1`。
该候选的原生规划 58/58（17,104 条断言，包括线性注意力两种编码的实际执行）、
Hybrid 63/63 和受保护缓存 1/1 通过。真实整图候选和 Tiger 资格仍待完成。

提交 `fd2e65e01` 从已核对的 ONNX 节点、操作数位置和边界发现注意力及 FFN 窗口，生成
`[2]` 与 `[2,1]` 的 V2 CALL、SUM 和跨 stage 依赖。状态端口按实际图归相应的 rank 或
单角色后段，并独立于普通传输。小型两层源图验证两种布局，去掉源图与材料 payload 后通过
准备事实重开并重导出相同候选摘要。Waf 的 ORT 1.26.0 规划 58/58（12,609 条断言）、
Hybrid 63/63 和受保护缓存 1/1 通过。正式 Tiger 27B 图的中点核对见 D5。
运行时还需完成认证位置输入在入口间的投影，并在真实模型上核验规划与执行。

部署提交 `593b5030f` 使维护的 Slurm 准备入口直接使用源图规划声明的角色。TP 两角色与
Hybrid 三角色共用现有槽位和路由配置，33/33 部署准备测试通过。原分支把真正可选的槽位字段
误当成必填，原有两节点用例可复现；本次恢复两种既有输入格式。host Ops wheel SHA-256
`dbb14cceb1b39edba3394b6753a8c3607742ca09b4e1fef271d44f822aad46a5`，核对入口文件后在独立
venv 中执行了安装态 `ndnsf-di cluster --help`，属于交付入口检查。

认证位置输入的验证使用两个真实 ORT CALL。第一个只接 `position_ids` 并提交 KV，第二个只接
`attention_mask`，按完整前缀长度核对输出。缺 lineage 拒绝。ORT 1.26.0 的原生规划 58/58
（12,634 条断言）、Hybrid 63/63 及受保护缓存 1/1 通过。带持久注意力能力声明的 ORT 1.31.1
规划通过 58/58（17,176 条断言）。

提交 `dbf56cbe3` 按实际依赖提取与投影交错的共享 mask/position 控制，将同一已签封节点绑定
用于角色准备和装配。真实 0.6B INT4 图 `8eb17a80…` 初次在 reduction 多输出处拒绝，修复
后在试探的 1 GiB 角色预算处拒绝。核对重复初始化数据的保守上界 2,694,580,912 B 后，按
3 GiB 上限运行静态准备。TP 生成 336 步、111 条依赖；Hybrid 初次在 `onnx-node-305` 切入
MLP，改用完整 14 层边界 `onnx-node-308` 后生成 169 步、61 条依赖。两者使用同一源图和权重。
4B INT4 图 `a8d986cc…` 有同样的跨层预处理连线。ORT 1.31.1 原生规划 58/58（17,186 条断言）、
Hybrid 63/63、受保护缓存 1/1 和两/三角色 CLI oracle 220/220 通过。原生会话提交回归的
故障注入首次观察到 2 个预期回滚回执中的 1 个，独立重跑重现，保留同一判据追踪首个缺口。

同一源码使用 Waf 安装到 `/tmp/spec235-t007-ort131-install`，安装清单 SHA-256
`6150fd6af66b467ac3959b1f067b84480785ac5cd41672e9743bd6b378c5adbc`，ELF 绑定 `VERS_1.31.1`。
本地 0.6B PP 冷暖门首次在父目录的所有权校验拒绝。改用既有受保护资格目录后成功生成
配置，随后在容量检查拒绝。核验 576 个已安装文件或链接后回收同次 Waf 的重复暂存
2,271,002,054 B，沿用原模型、候选和配置复跑。

安装态 0.6B CPU PP 在 MiniNDN 完成，两轮各 24 输入及 32 输出 token，与未切分 C++ 整图参考
逐 token 一致。checkpoint 认证通过，前缀为 56 / 112 token，两个 Provider 均记录前缀重算 0。
配置 SHA-256 `819b9cb21b5098c4a43e094305e2e08b65abe40f03a0aa0ec8a7c76aa0c25b97`。
Requester 冷 / 暖 wall 154.103 / 6.122 s，进程 CPU 1.341 / 0.471 s，部署占用
4,185,302,884 B，全部 9 个进程组 `ZERO_NONFORCED`。没有启用 Provider 完整 KV 张量采集，
该数值检查在采集目录缺失处拒绝。本机门的独立参考覆盖两轮输出与已认证状态接续。

测试提交 `67e4a8567` 使负向用例持续驱动事件循环，直到会话协调器收齐补偿回执。ORT 1.31.1
下四个回滚和会话收尾用例通过 68 条断言；分别核对两角色的 2 个和三角色的 3 个回滚回执。
终态清理 8 个用例通过 188 条断言。

Tiger 管理员反馈后，按 [P1 作业临时盘](plan.md) 修正了 Slurm 构建、镜像 staging 和容器执行
入口（工作分支 `e146b432a`，T007 候选 `424f3adfe`）。物理预检 `314831` 在 `itiger10`
正常退出（`COMPLETED 0:0`），观测 `/tmp` 为 XFS
`/dev/nvme0n1p1[/314831/.314831/_tmp]`，总量 15,358,812,467,200 B，8 MiB 写入与 fsync
通过并回收探针。`/var/tmp` 在该节点解析到 268,606,234,624 B 的 rootfs。创建预检回执目录时
`/project/tma1` 和 `/home/tma1` 均返回 `EDQUOT`，改用 `srun` 将同一预检回执返回本机。
T007 SIF 源归档已在本机签封，SHA-256 `b17d8fbc2204116ba50d4b3a20e3f11144bf7dc2dc478ca2ca2da692fa60a876`。
持久路径配额使候选交付停在源归档上传前，尚无新 SIF 或 GPU 资格回执。

复查 Tiger 项目实验目录及账户家目录均仍返回 `EDQUOT`。本地 `5410e0f6f` 使整图参考使用
原始 Q/K/V 坐标验证卷积状态并逐轮登记覆盖。ORT 1.31.1 的 `Spec220OnnxReference` 14/14 通过
（691 条断言）。新三角色用例实际执行 ONNX 融合卷积和线性注意力，对冷暖共 3,675 个状态值
逐值通过，且拒绝暖轮 rank 1 的错误连续卷积分片。

已拉取 `Experimental@bc8d4fa1c250e7969149defc5a377ce329cfe6f2`，于独立候选分支合并为
`60150378f`。唯一文本冲突是 Slurm placement 的可选字段集合检查，两种既有配置均保留。
紧凑状态记录、源图状态属主及独立参考只读挂载处于该合并候选的定向验证。部署准备测试 34/34
（含 54 个子用例）、容器参考挂载测试 13/13 通过。先前签封源包只覆盖旧候选。
本轮 host Ops wheel SHA-256 `dea315cc4f4bff0f3d38b3b7135a509ab3e98b2e8f4aae2baf7577b8faeb62e1`，
核对启动器与容器模块后，在隔离安装中执行 `ndnsf-di cluster --help` 并确认启动器绑定的包根。
本机容量检查仅回收旧 ORT 1.26 Waf 树中 237 个可重建对象，共 4,778,795,008 B；可用空间
由 3,596,972,032 B 增至 8,368,447,488 B。核对旧测试链接产物、库和配置摘要一致。

提交 `d9c2b7522` 接通原生批量读回、私有紧凑记录、`ONNX_SOURCE` 状态属主及固定 Slurm
参考只读挂载。同一 ORT 1.31.1 Waf 构建中原生规划 58/58（17,186 条断言）、Hybrid 63/63
（4,893,195 条断言）、独立参考 14/14（60,763 条断言）通过。覆盖实际 ORT 生产者写入、完整
786,432 个 FP16 元素记录，以及原图 cut 绑定和暖轮错轴拒绝。新候选源归档含 1,098 份文件，
SHA-256 `f9059ae3e27330904fbd11a16a063cf8493ed48faee11fdc9e77ea078a474e58`。

Tiger 项目实验目录仍返回 `EDQUOT`。家目录恢复小规模写入，作业 `314867` 在 `itiger10`
经 NFS 写入并同步 16 MiB，`COMPLETED 0:0` 后登录节点复读 SHA-256 `7a63d2bc82bae7b4059b4d2db6bd3211d2393cc86b76e769ec30965c74882bce`
一致，探针已回收。新候选 `workspace.tar`、`source-seal.json` 和宿主 wheel 已发布到
`/home/tma1/ndnsf-di/runs/spec235-t007-d9c2b7522`，三份内容摘要逐项通过。家目录仍缺完整
SIF 和全部回执的可用配额额度，NFS 整盘空间不作为账户配额证明。

同一候选的会话补偿 4/4（68 条断言）、终态清理 8/8（188 条断言）和实际 CLI oracle 的
220 个夹具通过。Waf 安装清单 SHA-256 `04194fcc0fdddd2f59ca7e06bb41c44fc6906bfeb3a22f9cacf8ef915180a627`，
已确认 `VERS_1.31.1`；594 份安装文件或链接同暂存闭包逐项核验，之后回收暂存副本
2,322,157,568 B。安装态 0.6B 冷暖第一次在声明 8 GiB 容量检查处拒绝，未启动推理。
回收 43 个已链接的生成对象（979,333,120 B），保留已验证的程序和库；可用容量由
8,230,391,808 B 增至 9,209,708,544 B。按同一配置文件 SHA-256
`a0d86a7c4d10041ab1e2de0a933493a8199030fd153f05e7d5d4b6831d43c79a` 复跑。

Tiger 基座预检 `314870` 对共享恢复镜像按历史 SIF SHA 核查失败。复检 `314874` 在 `itiger10`
`COMPLETED 0:0`，固定该可共享镜像的实际 SHA-256 `3c822b5a80f61d5b110143888a7c64311d8fcff62eb5763e66ea52078520213b`。
其容器内 SDK 清单 SHA-256 `260c6f7e7e21dc9cb7e43c7987f5989d503540a081c51363b16082677b5957cc`
与历史基座一致，原生输入清单 SHA-256 `c67567915e1171cfcce5d7f4e5f563f2004f63522932e829b611e095d0020aa8` 与 SDK 绑定一致。
计算节点 Apptainer `1.5.3-3.el8` 的工具摘要一致。实际 SIF 构建仍会逐文件校验 SDK。

SIF 定义作业 `314878` 的源码、基座和 SDK 摘要通过，首个失败为运行时源包未包含宿主打包器。
从同一 `d9c2b7522` 提取宿主打包闭包独立封包，SHA-256
`9ef60a2808fab1c6bcdcbb28d8773dd913c533a9e6fa8c3e69c163b705aa9c2b`，Tiger 回读通过。
`314879` 在 `itiger10` 的同一 NVMe 隔离路径通过全部输入核验、`prepare-runtime` 和 `render`。

安装态复跑 `474f2d84eafb455fbe93c7a3d4d1ae0f` 冷轮完成，暖轮的第 26 次采集在每请求
256 MiB 上限拒绝。两 Provider 各有 58 条私有 CBOR 回执，分别占 415,337,161 B 和
415,338,901 B。由实际 14 层 × 2 张量 × 8 头 × 128 × 4 B 得每前缀 token 114,688 B，
暖轮前缀 80–112 共需 363,331,584 B 有效载荷，384 MiB 覆盖封装开销。保持 8 GiB 存储
和两轮输入、token 数与容差；独立目录重试逐字节核对输入，生成选项仅使用新的 `generationId`。
为保留失败回执，
回收当前 Waf 的 400 个可重建对象（4,750,118,912 B），确认已链接程序和库的摘要保持一致。

同一冻结 0.6B INT4 源的安装态 MiniNDN CPU 重试 `4a335aa7842e46d58bcaf56805564050`，
有效配置 SHA-256 `70317db6e0d5d48e3dc43c81f47285611419c6dda4aa2eb236f877869fae1a05`。
两轮各生成 32/32 个 token，前缀 56/112，检查点验签通过，九组进程 `ZERO_NONFORCED`。
首次独立回放在旧 PP 的裸 Stage 角色名处拒绝。`e9f746377` 保留该兼容名和完整验证合同，
通过 CLI 220 项，使用安装 SDK 与 ORT 1.31.1 重放同一捕获。每轮 33 次实际 ORT 调用，
独立整图逐 token 精确匹配，冷轮 75,694,080、暖轮 181,665,792 个状态值全部匹配，最大绝对误差 0。
Requester 两轮总运行时间 274.450 s。独立参考含状态比较的冷、暖 wall 为 70.079/44.215 s，
CPU 为 70.090/44.210 s，见 `/tmp/spec235-local-p4-cpu-packed-b3-replay.log`。

项目空间扩配期间保留同 allocation 的临时 NVMe 路径。`314888` 在 `itiger02/03`
分别确认作业 `/tmp` 为本地 XFS，`sbcast` 分发 1 MiB，两端 SHA-256
`a65e5e3af237e8de262a18382a3685b4e138927e302d6eb28f4db9941ace1668` 一致，探针文件清理通过，
作业 `COMPLETED 0:0`。此回执覆盖同 allocation 的分发机制；实际 SIF 和 GPU 结果另按其摘要与作业号登记。
`314891` 的整文件 `sbcast` 首败为 Slurm 报文长度校验。`314894` 分段分发同一 4,329,500,672 B
镜像，在 `itiger02/04` 均重组并核对 SHA-256
`e4e77b3332da32e630f52fa04f172ed7f9901077bc420f5a308134b6acedf627`，清理通过，`COMPLETED 0:0`。
本回执验证的是分发能力，使用的是已有镜像。`e9f746377` 的新候选签封源码和 SIF 定义通过
`314893` 输入核验。该作业首败于 Apptainer `newgidmap` 拒绝写入 `gid_map`，尚未开始编译。
`314894` 的同模式最小探针在两台主机都复现。`314897/314899` 的单用户映射均已得到容器内
UID 0，宿主断言分别因工具缺失和语法错误而停止。`314900` 在 `itiger04` 使用 Apptainer 1.5.3
单用户映射，通过从固定基座抽取、执行 `%post` 及 sandbox 生成，`COMPLETED 0:0`。正式构建
`314902` 通过同一源码、基座、SDK 和工具摘要，已进入 Waf 原生编译。该模式只应用于本次打包。
0.6B GPU 验收 profile 保持历史两轮输入、词元与冻结模型，SHA-256
`de07d0fdf43662548a505ba5dfe7c3a2e0026062c55903eca2e4916857f56ae7`，两 Provider 每请求
完整采集上限均为 384 MiB。27B 正式原图的 128 对 FP16 状态端口与 D5 的载荷计算已复核。
共享项目盘已恢复小文件写入和单文件 `fsync`。`314911` 的 6 GiB 预留在 NFS 全挂载点
`sync -f` 时返回 `EIO`。`314912` 在 `itiger10` 直接写入并以单文件 `fsync` 同步
6,442,450,944 B，检查实际分配块数和清理通过，`COMPLETED 0:0`。该容量覆盖单次 27B
状态回执的 5,523,505,152 B 有效载荷与必要开销。完整配额和多样本累积容量仍按实际发布测量。
正式构建 `314902` 生成 SIF SHA-256
`590e7b16af2dbe83e58088bb8625cf4c59b2cf6791cc5c368861b5366890c730`，通过容器原生构建、
安装态 SDK/ELF 检查及入口诊断。作业首个失败是持久发布阶段 `/home` 的 NFS `sync -f` 返回
`EIO`，因此总作业为 `FAILED 1:0`。同 allocation 的 `314902.0` 已保留同一个已写入的镜像 inode，
随后 `314914` 在 `itiger10` 以单文件同步和构建回执核验全部 4,335,349,760 B，摘要一致后
发布为 `release-314902/candidate.sif`，`COMPLETED 0:0`。0.6B GPU 准备 `314915` 选择
当时可用的同型号 RTX 5000 节点 `itiger08/10`。27B 原图双布局静态核验 `314916` 使用同一镜像。
`314915` 的首个失败是对共享 SIF 全量校验超过维护入口的 60 s 子命令上限。复跑 `314920` 先以
维护的 `stage-sif.sh` 把确切镜像校验并暂存在作业 NVMe，冻结部署时保留同摘要的持久路径。
`314920` 已通过 4,335,349,760 B 的暂存摘要和 SIF 准入，首个失败转到宿主启动器缺 `python-ndn`。
从已校验 wheelhouse 离线安装 `python-ndn==0.3` 及固定依赖，在隔离宿主环境验证 NDN 名称往返和
启动器来源。`314923` 使用同一个镜像和冻结 profile，只补齐宿主依赖，`COMPLETED 0:0`。
两轮词元二进制完全一致，生成选项仅使用新 `generationId`。有效配置 SHA-256
`af5950bd72a9e7aa84f14c3b8efedbf751d7789df6b9650a31af1ca16d4cfc94`，双 RTX 5000 Ada
物理作业 `314926` 在 `itiger08/10` 进入，boot `d64d88f39618487ba475c8be6172835a`。
独立整图与逐值状态回放 `314929` 依赖实际推理完成。
`314926` 冷轮两个实际 CUDA Provider 均完成 33 次调用，原始 ORT profile 在本 allocation
归档。暖轮首败为 Provider 0 完整逐值采集超过 384 MiB，Provider 1 随后缺上游合法输入，
GPU 作业 `FAILED 1:0`，`314929` 随依赖取消。两 Provider 暖轮均保留 48 份 CBOR 记录，
有效载荷各 394,641,408 B，到前缀 126。冻结输入回执和实际采集一致，Tiger 两轮各输入 32、生成
32 token，前缀 64/128。按 28 份 `[1,8,T,128]` FP32 张量 × 前缀 96–128 得暖轮单 Provider
423,886,848 B，加封装后选 416 MiB。复跑 profile 摘要
`c8e24c26161db1337169f3c423803cabb7cc7ce89f6310b5a6f952a55dc075f4`，保留原输入、模型、镜像和验收容差。
重试准备 `314930` 通过。实际 GPU 作业 `314931` 使用同一节点对，配置 SHA-256
`6ff2c46f5d39cc4ba1f66ea963a5c5f80247202e2d2d8b9c551e7291840cf6a7`，boot
`741a4eedcdb44f1489a36a7a9c9858ef`。独立回放 `314932` 使用解析后的 32/32 词元合同。
`314931` 在 `itiger08/10` 以 `COMPLETED 0:0` 结束。两 Provider 的两轮各 33 次原生调用，
零 prefix 重算和 CPU 回退，18 个分配进程组均非强制 `ZERO`。两份原始 CUDA profile 以 gzip
保留并完整解压复核，原始 SHA-256 分别为 `62a06987a316b5892f08041f4806042efbf44d431ee6df245c614bbbee8201ee`
和 `1fb6582ec533345fd2237cb753e319ea67314ec3689a95eace3f92db4015c15e`。
独立回放 `314932` 在冷轮 prefill 的 Stage 0 `past_key_values.10.key` 元素 7845 超出原逐值
容差，`FAILED 1:0`。两轮执行和 CUDA 归档回执有效，整体验收仍不通过。核对候选
`OnnxRuntimeModelRunner` 已固定 `use_tf32=0`，历史 `KVCache@8027f6c6b` 未含相同逐值对比。
`314939` 用同一冻结首轮输入、原图与 SIF，对保留捕获分别做未切分 CPU 和 CUDA prefill 诊断。
`314939` 保留 CPU 报告，独立 CUDA 步因缺部署态探针绑定未执行。`314940` 用相同原图、输入和
捕获，按 C++ ORT profile 核对 600 个 CUDA kernel 事件，`COMPLETED 0:0`。冷轮 prefill 的
1,835,008 个状态值对未切分 CUDA 完全一致、最大误差 0；对未切分 CPU 有 3,067 个超出原容差，
最大绝对误差 0.00054931640625。元素 7845 的实际误差为 0.0000225023832，原容差
0.0000102851072。该诊断覆盖冷轮首个 prefill，原跨设备逐值验收仍失败。
`314943` 的 CPU 对照关闭图优化时仍有 3,067 个超差值，关闭预打包时有 1,141 个，最大绝对误差
0.0002075433731。保留原判据。`314931` 两轮各 32 个 token 均与同一图的历史独立 CPU 回执
`306612` 完全一致，回执日志 SHA-256 `f989753e487c4e934dbdd94e6ae799e17e96fead132b2b4aaf54d9d7f8709b04`。
此比较仅覆盖 token，GPU 门禁尚未关闭。
`314944` 追加未切分 CUDA 的两轮完整状态诊断，读取同一作业的原始捕获。跨设备判据仍以 `314932`
为准。是否把双参考作为 0.6B 前置门禁需批准。
`314944 COMPLETED 0:0`，未切分 CUDA 冷轮与暖轮分别对照 90,832,896 和 211,943,424 个
状态值，最大误差均为 0，每轮 32/32 个 token，CUDA kernel 事件 39,600。结果 SHA-256
`97f579d027f57f72e12b706eeccae87551887fd1fb8eb4271b557d2591f1784f`。原始 CUDA profile
完整解压后 SHA-256 `d4280d502aec1fee39742ca26b2d8719a38e33bdf377c5866e52813d9b4b742a` 一致。
同一 boot/config 的安装态独立 CPU 回放 `314946 COMPLETED 0:0`，两轮 32/32 个 token、前缀
64/128、检查点认证 `VERIFIED`、CUDA 分布证据 `VERIFIED`、清理 `ZERO_NONFORCED`。
回执日志 SHA-256 `aee04bd7124d5705d06952a74a163407555ebe9792f00c650405f2c16d2040d9`。
`314916` 已在同一镜像 SDK 中编译原生探针，首次启动因缺私有可写 HOME 拒绝，未读取模型权重。
`314918` 用作业内私有 HOME 重新启动探针，继续核验正式 27B 图与实际 external initializer。
`314918` 核验实际 27B sidecar 后，在探针把历史 `QWEN` 规划摘要交给通用图校验入口时拒绝。
修订探针先由 `inspectNativeOnnxSourceGraph` 导出通用规划摘要，再交给 `NativeRequestCatalog` 校验。
`314933` 在探针误用 SDK 私有方法时构建失败，未复制权重。`314934` 先用公开 SDK 接口通过本机
Waf 链接，再使用同一候选 SIF 和作业内 NVMe 的副本核验权重原摘要并构造布局。
`314934` 分别验证 canonical 原图摘要 `26811194…` 和通用 ONNX 规划摘要 `0c15303a…`，首败于
原生角色的驻留权重预算。旧 PP 上限低于纯 TP rank 所需。按正式图及复制 embedding、输出头、
共享权重的保守估计，纯 TP 每 rank 不超过 29,509,541,888 B，Hybrid 首段每 rank 不超过
14,788,330,496 B，继续 `314945`，分别以 30 GiB 和 16 GiB 声明权重上限。保留独立 workspace、
KV、activation、transient 预算，实际显存峰值仍需 GPU 测量。
`314945` 已生成纯 TP `[2]` 的 768 步原生计划，每 rank 各 128 对原始状态端口。候选摘要
`c02344ab0e917f230230915fa059c020177f64b5aa5b69f67d2617a3987646c1`，导出 catalog 摘要
`3316ac78cbf6ae6b8d5f596e432dfd1c2bdca55f095e5e475a22d035b1eebe6f`。PP 和 TP 分别用
CPU 作业 `314947/314948` 生成 `itiger05/06` 的匹配配置。当前 GPU 准入和配对要求见 P4。
PP 准备 `314947 COMPLETED 0:0`，部署有效配置 SHA-256
`e6d1019c7c6b570b63115760d6c58f02e95e990881aaed50450b8b491a3bb754`。已核对冻结输入、
生成选项、SIF 和工作盘布局，配置落在 `/project/tma1/ndnsf-di/runs/s235-e9-measurements/pp-314947`。
`314945 COMPLETED 0:0`。同图 Hybrid `[2,1]` 生成 385 步、三个角色各覆盖 64 对状态端口的计划。
候选 SHA-256 `098ca94a7073cd96c143fc5940f4a42d25cc6c896f2dfa161a4cb574f02a91b3`，catalog SHA-256
`b89190772ead016f1f667853cf9108cb8cb4387bb566aaacda51229ce1c7ee7d`。CPU 作业 `314949` 准备
`itiger04/05/06` 的三节点配置，GPU 提交时按实际空闲情况复核。
`314948`（TP）和 `314949`（Hybrid）均 `COMPLETED 0:0`；配置分别保存在同一持久目录的
`tp-314948` 和 `hybrid-314949`。`cluster check` 有效配置 SHA-256 分别为
`5d63ecdc8ec49ef8639f00c930096d09f9a1e69e8f0a5e1b273a8416ec654dc2`、
`2b872b83a05b8dd6dd952caba25db2f19a3d2a9a87f94b29fb7862f49af236a9`。
三份配置复核了相同的源资产、tokenizer、SIF、两轮输入、生成选项和资源预算。PP/TP 请求同一对
RTX 6000 节点，Hybrid 请求三个独立节点。缓存和 spool 指向作业内 `/tmp`，Repo、状态和统计
指向各自的项目盘目录。TP/Hybrid 复用 `ONNX_SOURCE`，PP 使用既有 `QWEN` 对照。三份配置均为
`CONFIGURATION_CHECKED`，`native_admission` 与 `readiness` 仍为 `NOT_RUN`。

2026-12-01 用户决定 0.6B 的跨设备逐值超差不阻挡 27B。当前 SIF 的 0.6B 前置证据采用
`314931` 实机 CUDA 与非强制清理、`314946` 未切分 CPU 两轮逐 token、`314944` 未切分 CUDA
两轮完整状态逐值比较。`314932` 保留为原跨设备状态判据失败；27B 的 D5 判据未变。
PP 对照由 CPU 控制作业 `314951` 使用冻结配置 `pp-314947` 通过已安装入口发起。原主作业
`314952` 预计排队到 19:54，超过原 90 分钟控制预算，经维护入口确认从未分配并收尾。
CPU 控制作业 `314959` 仅延长控制端预算至 6 小时，以同一正式配置提交 GPU 作业 `314960`
（boot `03d9c5d6ce1a48aba1ec33fd431c3332`）。独立 CPU 整图 oracle `314962` 在对应物理节点
`itiger06` 等待 `314960` 成功，按原摘要在作业内 NVMe 读取冻结图与权重，比较两轮完整状态。
GPU 排队期间，`314963` 在 `itiger10` 准备并发起同图、同镜像、同输入的双物理 CPU 通用 TP
冷暖验证，目标节点 `itiger10/08`，专用端口 28086。该作业检查正式装配和有状态执行入口。
从 `314963` 的暂存镜像用 `apptainer inspect --environment` 查到未封存历史 T005 镜像的
`ORT_CUDA_GEMM_OPTIONS=2`。提交单 GPU 诊断 `314965`，用当前候选和 T005 已归档的暖轮
前缀 119 实际激活及完整 FP16 投影，对照 ORT 模式 0/2。冻结 27B 输入及 D5 判据均保持不变。
`314966` 已在 `itiger08/10` 双物理 CPU 节点进入同图 TP，boot
`7c42ca52e10040afb102eb5b01538ee5`，配置 SHA-256
`60b4f8ab4c740f5ddd00a175744164e5087d471683fa9aa1c62c9c94b2be48c2`。独立 oracle `314969`
依赖其实际完成。`314965 COMPLETED 0:0`，真实 RTX 6000 上模式 0 选 10551（23.359375），
模式 2 恢复与冻结 CPU 一致的 369（23.3125 并列后按编号选取）；激活 SHA-256
`4078a974378971f97b139a800ea6368351211d0adcbfbc0b059ab45f00965746`。构建 `314967` 使用相同
Waf 源封装 T005 的已知精确归约设置。`314968` 依赖镜像校验，在旧 PP 从未获得分配时换绑，
再以精确归约候选提交 PP；确认新 boot 后绑定独立 oracle。
Slurm 于 17:44 前为默认模式 PP `314960` 分配 `itiger05/06`，因此保留该实机和绑定的 `314962`
独立复核。精确归约 PP 若需复测，须用新 work root 和独立 boot，保留默认模式的采集和清理。
镜像构建成功后，准备作业 `314972` 用维护入口生成精确归约 PP 的新 work root。
`314966 FAILED 1:0`，两个 CPU Provider 就绪并完成真实材料与角色准备，Requester 在
`ACK_CLOSED` 报 `group operation expansion exceeds wire bounds`，进程清理 `ZERO`，依赖参考
`314969` 取消。`KVCache@8027f6c6b` 的同一守卫此前确实会逐项展开；当前候选 `af8e1790b`
已改用跨 epoch 的紧凑操作 run，提前守卫仍沿用旧估算。修复归属 `NativeGroupProjectionBuilder`，
以真实紧凑线编码和协调器的规范字节预算验收，回归覆盖超过旧估算的 32-token 请求。
`314967` 已完成 Waf、SIF 和容器原生入口检查，作业内镜像 SHA-256
`674f09a9afd41f9c637d447e49e1699c5d6c8a8e8f2a844b3c7285881578a305`。作业退出 `FAILED 1:0`，
在共享目录仅留下构建记录、安装清单和定义，首个可见失败边界是 SIF 发布摘要回执缺失。
依赖 `314968/314972` 已取消。后续将紧凑操作上限修复与同一精确归约设置一并封进新候选。

2026-12-01 18:06 -06:00 范围审计。复用 T001–T006 的结果，执行 [P4](plan.md#p4--27b-fp16-tp-与-hybrid-交付顺序)
的一组匹配 PP/TP 和一组 Hybrid。当前 `314960` 已在 `itiger05/06` 运行，`314962` 等待成功依赖；
两者绑定初始镜像，新候选的配对须核对 SIF、精度和节点。调度记录出现 `Resources` 和
`AssocMaxJobsLimit`，后者说明辅助工作也可能占用同一账户并发，按 [P1](plan.md#p1-tiger-resource-selection)
先保障主作业和独立参考。`squeue --start` 曾预测 19:54，实际 17:44 获配，预测用于设置观察预算。
本地 Waf 用 256 条传输和一条反馈核验 32-token 紧凑投影。移除第一处估算的试验在
`validateNativeRoleDataflowContractV3` 报 `generation endpoint expansion exceeds wire bounds`。
`readiness-progress` 的 `DistributedInferenceCrossProviderGroup` 19/19 通过，宽投影回归仍失败。
后续沿 [D5](design.md#d5-call-chain) 核验紧凑接收端后再提交重跑。仓库 Spec Kit 入口 11/11，
个人共享技能副本的 7 个文件仍与仓库版不同。本次审计使用仓库版。

2026-12-01 20:22 -06:00 磁盘清理及证据复核。`314960 FAILED 1:0`，首个失败是 Requester 的
`DI_NATIVE_PREPARATION_TIMEOUT`，节点清理 `ZERO`，依赖参考 `314962` 取消。原日志和配置保留在 Tiger
`/project/tma1/ndnsf-di/runs/s235-e9-measurements/pp-314947`。Tiger 的 27B 原图 SHA-256 复核一致，
原权重、SIF、三布局配置及原始证据路径可读，并核对了权重和镜像的长度。
本机按文件身份、占用和摘要回收老编译对象、旧二进制备份及 Spec 234 重复缓存，共 7,466 项，
分配块 22,812,491,776 B。0.6B 模型 12/12 文件的 SHA-256 一致。用保存的两个源权重分片恢复了
4B 已缺的 2,773,155,840 B canonical 侧车，完整读回 SHA-256 `24e16e8e966196a411b292f7f8251e10faffd8497a3b63b93981febcb2da513f`。
清理和恢复后本机可用约 18.6 GiB，已安装 Requester 的主要本地库和 ORT 1.31.1 链接仍可解析。
[本机清理回执](../../evidence/spec235-disk-cleanup-20261201-local-result.json) ·
[root Waf 对象回执](../../evidence/spec235-disk-cleanup-20261201-root-objects-result.json) ·
[`/var/tmp` 回执](../../evidence/spec235-disk-cleanup-20261201-var-result.json) ·
[重复缓存回执](../../evidence/spec235-disk-cleanup-20261201-old-cache-result.json)

## Tiger 实验结果

本表为唯一紧凑结果索引，逐run原始日志、profile、checkpoint和详细计时在Tiger留存。以下为旧候选矩阵。
T007 的 27B PP/TP/Hybrid 实机与独立复核结果按候选追加在同一索引。以下历史矩阵的 `NOT_SUPPORTED` 保留原候选身份。
24 个 GPU 格中 16 格通过，各有三组独立冷暖样本，共 48 组。0.6B 与 27B 各四个 TP 格由
安装态原生探针 `305087` 明确拒绝，分别缺少所需的 `GroupQueryAttention` 和 `MatMulNBits` 算子。
单作业磁盘占用峰值缺少实测的样本记 `unavailable`。项目盘配额诊断实测占用 207,265,790,464 B
（作业 `307689`），从项目盘回收 4,089,980,928 B，分别记录在同一实验账本。
`N` 表示尚未运行。0.6B、4B 和 27B 的 CPU PP 1:1 均已核验冷暖轮和独立参考。0.6B 三组已齐。
0.6B 原图被严格 CUDA 拒绝。同一应用/SIF 上的兼容 FP32 图按冻结图分别记录 GPU 资格和结果。三种模型的 GPU 等分 PP 基线均已通过。

| 模型 / 设备 | PP1:1 | PP1:2 | PP3:1 | PP1:3 | TP1:1 | TP1:2 | TP3:1 | TP1:3 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 0.6B GPU 原图 | 304708失败 | N | N | N | N | N | N | N |
| 0.6B GPU 兼容图（两组掩码切在14） | 相同候选3/3通过 | 304980及304929参考通过 | 304930拒绝 | 305010及304931参考通过 | NOT_SUPPORTED | NOT_SUPPORTED | NOT_SUPPORTED | NOT_SUPPORTED |
| 0.6B GPU 统一图 | 305062/305017、305172/305101、305187/305102，三组通过 | 305192/305103、305197/305104、305206/305105，三组通过 | 305219/305106、305223/305107、305227/305108，三组通过 | 305095/305022、305111/305078、305122/305079，三组通过 | NOT_SUPPORTED（305087） | 同左 | 同左 | 同左 |
| 4B GPU | 305286/305272两轮严格通过；共用图305502/305397、305507/305401、305515/305404三组通过 | 共用图305519/305407、305525/305410、305540/305413三组严格通过 | 305547策略回读失败、零推理；修订后305644/305640、305688/305649、305689/305652三组严格通过 | 305692/305655、305693/305658、305694/305661三组严格通过 | 305707预算拒绝，305718子图位置策略拒绝；新SIF305750/305744、305794/305763、305799/305766三组严格通过 | 305800/305769、305801/305772、305802/305775三组严格通过 | 305805配额中断；305861/305825、305864/305828、305883/305831三组严格通过 | 305920宿主审计超时；305896/305834、305935/305931、305940/305934三组严格通过 |
| 27B GPU | 305798 暖轮放置拒绝，305988 暖轮 23/32。306277/306256/306294 严格基线通过。旧镜像同节点对 306364/306322 通过。同一修复镜像及节点对 306799/306796/306797、306864/306816/306817、307126/306832/306833 冷暖各 32/32、验签和独立整图参考通过，3/3。第三组两侧原始 profile 已归档 | 306368 在 itiger05/06 冷轮回执提交超时。修复镜像已通过 0.6B 双 GPU 门禁 306625，首组 306852/306806/306807（04/05）、第二组 307035/307033/307034（04/06）、第三组 307194/306836/306837（04/05）冷暖各 32/32、验签和独立参考通过，3/3。第二、第三组原始 profile 已归档，性能按实际节点对记录 | 旧样本 306326 在分配前取消。首组 306859/306809/306810、第二组 307052/306824/306825、第三组 307224/306840/306841 冷暖各 32/32、验签和独立整图参考通过，3/3。第二、第三组两侧原始 profile 已归档 | 旧样本 306329 在分配前取消。首组 306863/306812/306813、第二组 307107/306828/306829、第三组 307232/306844/306845 冷暖各 32/32、验签和独立整图参考通过，3/3。第二、第三组两侧原始 profile 已归档 | NOT_SUPPORTED（305087） | 同左 | 同左 | 同左 |
| 0.6B CPU | 当前口径3/3通过 | 304808/304807及304904/305113，两组通过 | 304814及304809参考通过 | 304825及304810参考通过 | 304903作业失败，未获样本 | N | N | N |
| 4B CPU | 304709及304715通过，304892作业失败、304893取消 | 304894取消 | 304895取消 | 304896取消 | N | N | N | N |
| 27B CPU | 304905及304932参考通过 | 306606 冷暖各 32/32；306604 两轮验签，306605 原生整图参考验证前缀 64/128、每轮 128 个参考状态摘要及 ZERO_NONFORCED | N | N | NOT_SUPPORTED | NOT_SUPPORTED | NOT_SUPPORTED | NOT_SUPPORTED |

0.6B 统一图四种 GPU PP 均使用同一候选、同一对 RTX 6000 节点和固定双轮输入。
每种布局三个通过样本，以下为中位数。全量阶段计时、字节与参考收据见[结构化测量](../../evidence/spec235-tiger-fp32-attention-full-graph-progress.log)。

| PP | Cold / warm wall（秒） | Cold / warm 首 token（秒） | Cold / warm decode（token/秒） |
| --- | --- | --- | --- |
| 1:1 | 14.110 / 0.961 | 13.264 / 0.140 | 41.007 / 42.348 |
| 1:2 | 28.223 / 1.038 | 27.350 / 0.152 | 40.454 / 41.931 |
| 3:1 | 13.710 / 0.977 | 12.878 / 0.134 | 41.343 / 42.387 |
| 1:3 | 16.644 / 0.982 | 15.788 / 0.146 | 40.086 / 41.913 |

4B 共用图已获得四种 PP 布局各三组严格参考通过。四种布局均使用 itiger03/05 的
RTX 6000，部分板卡 UUID 随分配变化。逐样本身份和阶段指标见
[4B 结构化测量](../../evidence/spec235-tiger-4b-cpu-owner-progress.log)。

| 4B PP | Cold / warm wall（秒） | Cold / warm 首 token（秒） | Cold / warm decode（token/秒） |
| --- | --- | --- | --- |
| 1:1 | 30.900 / 1.156 | 29.876 / 0.159 | 34.044 / 34.529 |
| 1:2 | 37.447 / 1.201 | 36.427 / 0.163 | 33.658 / 33.784 |
| 3:1 | 34.926 / 1.158 | 33.916 / 0.157 | 34.725 / 34.936 |
| 1:3 | 35.445 / 1.143 | 34.445 / 0.155 | 34.508 / 34.659 |

4B TP 四种布局各有三组通过 CPU 整图严格验收。下表是同一 `a203927b` 运行镜像、
共用冻结图和 itiger03/05 RTX 6000 节点对的中位数。每轮两个方向各交付 2,376 个 partial，
每向逻辑载荷 23,592,960 B、编码 TensorBundle 25,049,796 B。
逐组 NDN wire 字节、重传和执行阶段见 [4B 结构化测量](../../evidence/spec235-tiger-4b-cpu-owner-progress.log)。

| 4B TP | Cold / warm wall（秒） | Cold / warm 首 token（秒） | Cold / warm decode（token/秒） |
| --- | --- | --- | --- |
| 1:1 | 77.248 / 16.278 | 65.577 / 4.393 | 2.734 / 2.706 |
| 1:2 | 73.517 / 16.157 | 61.510 / 4.408 | 2.731 / 2.714 |
| 3:1 | 71.109 / 17.346 | 59.142 / 5.345 | 2.702 / 2.676 |
| 1:3 | 74.854 / 16.574 | 63.033 / 4.441 | 2.692 / 2.652 |

27B 在同一 `e4e77b33` 镜像和冻结源图上完成四种 PP 各三组的严格输出验收。
同一节点对有多个样本时，下表报中位数。1:2 的 itiger04/05 行纳入补采 `307293`，
itiger04/06 的单组报实测值。
冷轮时钟包含请求端观测到的准备和等待。逐组 CUDA 设备、状态参考、传输与清理见
[27B 结构化测量](../../evidence/spec235-tiger-27b-cpu-owner-progress.log)。

| 27B PP | 节点对 | 样本数 | Cold / warm wall（秒） | Cold / warm 首 token（秒） | Cold / warm decode（token/秒） |
| --- | --- | ---: | --- | --- | --- |
| 1:1 | itiger04/05 | 3 | 489.292 / 3.044 | 486.554 / 0.304 | 11.588 / 11.529 |
| 1:2 | itiger04/05 | 3 | 603.302 / 3.055 | 600.538 / 0.321 | 11.605 / 11.545 |
| 1:2 | itiger04/06 | 1 | 1210.014 / 3.318 | 1207.253 / 0.568 | 11.408 / 11.434 |
| 3:1 | itiger04/05 | 3 | 562.753 / 3.036 | 560.070 / 0.312 | 11.779 / 11.559 |
| 1:3 | itiger04/05 | 3 | 689.086 / 3.056 | 686.328 / 0.326 | 11.697 / 11.740 |

CPU比例行仅在T002基线通过且资源/能力允许时采集，不新增必须凑齐的CPU矩阵。
4B和27B CPU等分已按与GPU统一的请求端时钟补录首token、解码吞吐及逐段执行数据。
[结构化统计与匹配收据](../../evidence/spec235-tiger-cpu-phase-transfer-stats.log)。
发生运行后在本节追加同一结果表，字段遵循P3，含run/job/reference job、candidate/config/source摘要、
实际节点/设备/布局、逐轮32/32与前缀、oracle/状态覆盖、计时/字节/资源峰值、终态/清理、
首次失败和远端证据URI/摘要。结构化统计与日志同run关联，不把本机历史样本混入。

## 本次文档审计验证

本次改动范围为spec/plan/design/tasks四份文档，Risk/Dynamic profile为N/A（无运行时代码修改）。
已做文本差异、链接、任务依赖与历史证据保留检查；SSH、Slurm、构建、产品测试、模型准备均NOT_RUN。
技术合同与旧设计指令不一致时以本次纯Tiger范围为准；缺陷不因文档修订被视为已修复。

本次只读复审使用`/home/ndn/.codex/skills/review-agent/SKILL.md`，SHA256
`07079efd0dc76f05fade424e5dfb048dce1de2df7626e1a4f56292a4f3f92228`；
基线为修订前四文件快照与`25c71edb2`工作树身份，仅审阅本次四文档差异。

| Coverage lane | 范围与实际检查 | 结论 |
| --- | --- | --- |
| production entry/callers | `spec/plan`远端入口/调度文本及`diff -u` | 文档一致；生产调用方源码N/A，本轮无代码变更或行为资格审计。 |
| implementation and wire | `design`的D0—D4范围/合同文本差异 | 无实现/wire变更；历史源码事实未重新验证。 |
| test/harness/oracle | `spec`验收与`design` D3、现有日志只读核对 | 夹具/本机结果范围分离；oracle实现/测试注册N/A，未改且未运行。 |
| build/source closure | `plan`构建/安装执行位置；命令块`bash -n` | 只校验shell语法；target/link/SIF闭包N/A，未构建或验收实际产物。 |
| migration/evidence | `tasks`六项registry/历史正文、相对路径与锚点 | 68处Markdown链接有效，六项原实测正文及旧registry时间戳完整保留；GPU未跑24格。 |

文档检查用一次性`/tmp/check-spec235-docs.py`的标准库文本断言及命令块`bash -n`，不运行所列命令。
复审修正历史首段保留、CPU扩展的选做边界、T001最小候选依赖和NOT_SUPPORTED的证据条件。
Batch retrospective：static为上述文档歧义；compile/link、runtime/test均NOT_RUN；
unobserved为Tiger认证/资源、真实SIF及完整27B推理。结果仅为文档修订完成，不产生产品STATIC_PASS或实验DONE。只读复审最终结论为No findings，范围仅本次四文档差异。

## 历史进度与证据

以下保留修订前registry及实测记录。历史“本机/本地继续”“修复/新增”及计划排队等描述
仅表示当时状态，不再是执行指令；未提交产品改动不在本次编辑范围。旧`.tmp`路径是证据出处，
不是未来输入authority；部分模型载荷已清理，历史路径存在不保证可重跑。

### 修订前 Execution Progress

| Unit / Details | Status | Depends | Evidence / Remaining | Updated |
| --- | --- | --- | --- | --- |
| [T001](#t001) | PARTIAL | — | 前一安装候选的 0.6B 冷暖通过，新源归档及宿主 Ops wheel 已验证，SIF 待构建 | 2026-11-21 22:50 -06:00 |
| [T002](#t002) | PARTIAL | T001 | 0.6B CPU 兜底的整图参考与宿主准备预检通过，Tiger 认证待恢复 | 2026-11-21 22:42 -06:00 |
| [T003](#t003) | PARTIAL | T001 | Slurm 的两轮固定负载和状态接续验收通过收据夹具，真实 GPU 待验 | 2026-11-21 22:47 -06:00 |
| [T004](#t004) | PARTIAL | T003（GPU），离线准备可先做 | 4B 整图 CPU 和四个 PP 规划通过，PP 1:1 已从归档复验，CUDA 待验收 | 2026-11-21 22:39 -06:00 |
| [T005](#t005) | PARTIAL | T003（GPU），离线准备可先做 | 草稿已核对分段、装配与参考的状态预算，完整资产及 CUDA 待验 | 2026-11-21 22:35 -06:00 |
| [T006](#t006) | PARTIAL | 各模型对应的 T003/T004/T005 等分结果，离线准备可先做 | 0.6B、4B 各四个 PP/TP 预检通过，两模型 PP 前沿字节已实测 | 2026-11-21 22:58 -06:00 |

### T001 历史证据

实测进度：在仓库现有准备入口加入 `--slurm-placement`。复用已准备的 0.6B INT4 模型/布局、
会话输入、凭据及 native config。设置 CPU 或独占 GPU、两个节点和按生产者前缀的路由。
仓库测试验证了 CPU/GPU 资源映射、同主机反例及现有 source-cache 配置翻译。容器
挂载测试在 fixture 设置时因本机 `/tmp` 所有者为 nobody 被安全边界拒绝。
追加验证：准备入口可从已封存的 asset manifest 建立按摘要寻址的 graph 和 initializer 缓存。
同一文件系统复用已验文件，跨文件系统仅发布校验通过的复制结果。宿主定向回归 26 项通过，覆盖复用、坏复制、坏身份、已安装 wheel 的双节点 schema 及容器挂载；
独立 Slurm/Tiger 配置筛选 77 项通过。此前沙箱的挂载 fixture 环境错误已由宿主补测排除。该结果未验证完整候选或真实跨节点。
Tiger SSH 默认账号认证失败，集群余量未知。

真实 0.6B INT4 资产按冻结配方准备并复验成功，manifest SHA256
`991d39314130f6161740424202c030a8087fbf1f1014b4aaa232dc8c2a3b8d29`，原生文件缓存命名空间
`sha256:7557b30a67a6d0d576f1e0fdfaaefb07581822ad29e877caef8593b530170a29` 两次准备一致。
安装版 tokenizer 对默认 Slurm 输入给出 32+32 个 token，TensorBundle SHA256 分别为
`e6e6fd03784f4ab23c32eb57b834547a461a9140f49dd2af2d7b4cbfd487a83b`、
`e4778f4b89cfff70c154f8444a107ad8a8530fa7c40f7e4a9325fa2d49fd7848`。
`--deps-only --without-minindn` 已将锁定 NAC SDK 安装到 `/usr/local`。
随后 `--check-dependencies --with-minindn` 首先拒绝过期的 MiniNDN/Mininet 安装收据，旧源码缓存
又因 remote 不同被安装器拒绝。保留原缓存后用新源码目录重试。应用重建与冷暖推理仍须取证。
新目录安装成功后，隔离 Python 仍优先导入旧 editable MiniNDN 和系统旧 Mininet。
安装器现在让固定版运行路径排在旧模块前，并保留旧包。在宿主以 `python3 -I -B` 复验，
两包从新固定安装路径加载，`--check-dependencies --with-minindn --no-system-packages` 通过。
安装器相关 17 项回归通过。全局应用重建记录在 `.tmp/spec235-assets/host-install.log`。
已在单一重建进程之后排定安装版 ONNX 探针和本机 0.6B 双 Provider MiniNDN 冷暖链。
仅当该安装成功才使用独立的 `/var/lib/ndnsf-experiments/spec235-qwen06b-pp-r1` 工作目录，
逐 token 参考和退出收尾写在 `.tmp/spec235-assets/host-cold-warm.log`，尚无推理结论。
首轮重建 `288/288` 通过，安装阶段磁盘门槛拒绝了四并发的峰值预算，未安装本轮应用。
暂停可续传 4B 输入后，以相同源码、依赖、Waf 状态和磁盘预留改用单并发，现有编译结果复用。
重试与冷暖链分别见 `.tmp/spec235-assets/host-install-r2.log` 与 `host-cold-warm-r2.log`。
安装重试期间，刚链接的 `build/onnx-source --list_content` 指向旧 `/usr/local` SDK，动态链接缺少
`NativeOnnxEntryPort::validateSourceTensor`，在 Boost case 前退出。未混用 build 目录的库取代全局
候选。已排定的安装版探针在同一候选推广后复验这一边界。
已创建持久工作目录的父目录 `/var/lib/ndnsf-experiments` 并核对操作用户可写。正式冷暖运行的目录仍为空缺。
单并发 Waf install 已完成并由安装器推广 C++ 产物。新全局候选在 checkout 外执行
`onnx-source --run_test=Spec233OnnxSource`，36 项及 410 个断言通过，覆盖已安装探针的 ABI。
五项 TP 定向检查也通过，涵盖 INT4 kernel 数值、GQA 切头、SUM、真实模型形状和装配限额。
真实模型检查首跑缺少 `NDNSF_TEST_CANONICAL_MODEL_DIR`，显式传入已封存 0.6B 的
`canonical/` 后通过。结果见 `host-installed-onnx-source-r2.log`、`host-installed-tp-focused-r2.log`
和 `host-installed-tp-assets-r2.log`。安装器继续构建并更新 Python wheel，随后进入预排定冷暖链。
全局 wheel 安装和 import smoke 已完成。安装版配置生成成功，第一次启动拒绝执行用户不信任的
父目录，状态为 ABSENT。改用 root 私有父目录后通过 `cluster check`，实际启动又在 8 GiB
存储检查前退出，无角色启动。根据历史相近候选的 3.82 GB cache 和 1.01 GB Repo 实际占用，
新部署保留原始配置并单独声明 6 GiB，配置已过检查。三次日志分别为
`host-cold-warm-r2.log`、`host-cold-warm-r3.log` 和 `host-cold-warm-r4.log`。
最后一轮使用模型包 `991d39314130f6161740424202c030a8087fbf1f1014b4aaa232dc8c2a3b8d29`
和配置 `cbb31ded86a486fafb6654b22915d86cafa87207fac5af50bf354d5ffd9a2426`，两轮均为
24 token 输入及 32 token 输出，独立 C++ CPU 参考逐 token 一致，认证 checkpoint，
前缀为 56 和 112，暖轮从 56 个已提交 token 接续。比较覆盖 token 和 checkpoint 认证，
Provider 内部状态数值未比对。安装版待验候选的本机冷轮提交至完成为 130.700 s，暖轮 4.641 s，
Requester CPU 分别为 0.848 和 0.222 s。工作流总 wall time 为 245.204 s，记录的退出时
storage 为 4159094607 B。9 个受管理进程正常退出，无强制终止。

原始配置、Repo、凭据、独立参考和统计均保留。验证 STOPPED、无待收尾、无缓存打开句柄、
无嵌套挂载及跨范围硬链接后，只释放本次两份可再生 Provider 缓存。净释放 3131555840 B，
收据见 `.tmp/spec235-assets/host-cold-warm-r4-cache-cleanup.log`。本地结果不覆盖 Tiger 的
32/32 workload、SIF 或物理跨节点 GPU。

本地 Tiger 封存预检发现源归档未覆盖 Waf 安装资料和安装器的 `host-build-jobs.sh`，
镜像定义还检查旧 oracle 路径。封存器现在从 Waf 声明取得资料清单，镜像统一用
`multiturn-oracle`。在 `KVCache@8027f6c6` 核对到旧 Waf 名称，当前目标命名已变化。
封存、迁移后安装器 plan 和缺输入回归共 8 项通过。当前工作树重新封存并通过归档验证，
1007 个文件，归档 SHA256 `b65f6aacf6dabd5e99369d8a8bf56159c2a2b952a56e11a5a2cccea204e3736e`。
归档包含 4B 配方、外部张量归并工具和 Waf 安装资料。此预检未包含外部依赖归档，SIF 未构建。
最新封存的源归档直接解包后离线构建宿主 `ndnsf_di_ops-0.111.0-py3-none-any.whl`，
SHA-256 为 `fe3453a0acbb4992a4cb116a769d4fa7e90a8c9e3ce70a0f8f59320a8cc62943`。
安装前逐字节核对 launcher、容器入口和资源与归档一致。将该 wheel 和四个依赖 wheel
移入独立目录，按相对路径的 `SHA256SUMS` 校验，在 checkout 外的独立 Python 3.10 环境离线安装。
`pip check`、实际安装的 `ndnsf-di cluster --help`、`ops.container --help` 均通过。
将固定负载参数误用于 NFD 管理命令时按预期拒绝。可迁移 wheelhouse 位于
`.tmp/spec235-assets/host-ops-wheel.ZsGK4HZb/wheels/`，日志见 `host-ops-wheel-current.log`
和 `host-ops-wheel-relocated.log`。这是宿主控制入口验证，SIF 仍待构建。
当前工作树的资产、归并、准备与封存测试为 28 项、7 个子测试通过。MiniNDN 固定依赖加载和双节点
安装 wheel schema 定向重验 3 项通过。扩大安装器测试时，首个失败在宿主真实磁盘预检
`NDNSF_DISK_REJECT`，原计划的故障注入尚未触发。保留当前全局已安装候选，待空间足够后再推广
FP16 TP 和 CUDA 取证改动，重新跑安装版小模型门禁。
22:59 复核，全局前缀、仓库、`/tmp` 与 `/var/lib` 均在同一文件系统，剩余 917 MiB。
当前宿主未发现 Apptainer 或 CUDA 设备工具。Spec 工作目录中的 `.sif` 仅为 40 B 的 oracle
夹具文件。当前真实候选仍缺全局安装版门禁和集群 SIF。

### T002 历史证据

已检查默认 Tiger 连接，首失败边界为 SSH 认证。尚未取得全群资源状态或 Slurm job ID，
GPU 资源是否充足也不可判定。当前继续本地安装验收与离线准备。
22:30、22:48、22:56、22:59 以相同默认账号及 `BatchMode=yes` 复查，SSH 均返回 `Permission denied`，
未进入 Slurm。

用已封存的 0.6B INT4 实物和 `qwen06b-pp-cpu-distributed` 的两条 Slurm 文本，从生产模板
渲染并用安装版 tokenizer 重建输入。两个 32-token Bundle 的摘要均与 T001 相同。
本机明确用 ORT 1.26.0 CPU、单线程、Basic 图优化执行完整图；两轮各生成 32 token，
提交前缀 64/128，56 对状态逐步核对 FP32 类型和形状。加载 2.215 s，两轮各耗 3.109 s
和 3.251 s，峰值 RSS 为 1,462,028 KiB。
重复运行得到相同的 64 个生成 token，并在两轮末尾以空 KV 重算完整前缀。
最后位置 argmax 均一致；前缀 64/128 的 3,670,016 / 7,340,032 个状态元素最大绝对差
均为 0.000518799，最后位置 logits 最大绝对差分别为 0.0000338554 / 0.0000362396。
这是 CPU 整图内的数值诊断，分布式角色和实际 checkpoint 未参与该检查。
使用两节点、零 GPU 的离线放置样例和同一真实资产 manifest，宿主 `--plan` 通过，
未创建部署目录。命令、token 和结果见 `.tmp/spec235-assets/whole-cpu-06b.M2PCjHFI/`
的 `whole-model.cpp`、`whole-model-replay.cpp`、`run.log`、`replay.log` 与
`cpu-fallback-plan.log`。Tiger 双机 CPU 运行及关联证据待提交和验收。

### T003 历史证据

已有 Slurm 容器验收入口现在透传 [固定负载验证](design.md#d3--gpu-与独立-oracle)，与 GPU 准入和
独立参考可并用。C++ 从原冻结配置、租约绑定的角色收据和统计检查两轮 token 数、角色与进程归属，
并检查计算角色的 warm 前缀确实来自已提交父状态。Slurm 的 PID 按主机区分，容器内 PID 从
现有 namespace 证明读取。`KVCache@8027f6c6` 上没有对应的固定角色 Slurm 验收。
Waf 构建成功，原生 CLI 的 217 个收据夹具用例通过，包括 CPU/GPU 固定负载、GPU 双层进程收据，
以及错输入预算、错输出预算、缺 warm hit 的拒绝。安装 ops wheel 的 12 项参数及只读挂载回归在
宿主临时目录通过，此前沙箱临时目录在 fixture 初始化阶段被路径所有权校验拒绝。
构建与结果见 `slurm-fixed-oracle-fixture-build-r2.log`、`slurm-fixed-oracle-native-fixtures-r2.log`
及 `slurm-fixed-oracle-wrapper-r3.log`。新源码归档 SHA-256 为
`e2bceb6a5cfe6c5e4f3292e704661ae87a7e5879a5418fbbee76d018480762df`，校验记录见
`slurm-fixed-oracle-source-seal.log`。当前验证使用收据夹具，仍待新 wheel/SIF 及真实 Tiger 作业取证。

### T004 历史证据

离线证据：已逐一比对公开 FP16 和 INT4/FP16 图文件的 LFS SHA256，使用
`onnx.load(..., load_external_data=False)` 检查真实图。INT4 图明确需要双 sidecar 归并，
并使用当前不等分 TP 不接纳的 FP16 KV。已下载图和冻结元数据保存在
`.tmp/spec235-assets/qwen4b-graph-audit/`。新增离线归并入口，两个独立夹具通过标准 ONNX loader
验证两分片合并后的张量值及哈希失败时的清理。实物权重、CUDA session 和独立参考仍未验证。
按公开分片长度逐个核对了真实图的 363 个外部张量范围。已启动固定提交的两分片下载和归并链，
输出仅在图及两分片全量摘要匹配后生成。离线追边另识别出尾段实际消费的共享 embedding 转置结果，
先在角色投影中校验静态所有权再验跨节点实际 bytes，见 [D1](design.md#d1--模型与两段契约)。
为给本机安装阶段保留磁盘，临时停止了两个本次下载进程。已下载文件保留，后续从相同冻结 URL
续传，再按原始 SHA256 全量复验并做归并。
复验确认 `model_q4f16.onnx_data_1` 已完整，其 SHA256 为
`363ff5e70ebeb5866afea8eb80b7bdfe22d94d735a8c4d2ebf90c75424c2a410`。仅第一分片需要续传。
Waf 原生安装阶段完成后，从 686559232 B 开始恢复该分片的同版本下载，保留至少 6 GiB
空间给宿主验收。进度见 `shard-resume-r2.log`。完整 SHA256 通过后再建立 source view，整图归并
另核对磁盘及冷暖作业状态。
第一分片已完整下载并验证冻结 SHA256。`actual-graph-contract-r2.log` 使用真实 4B 图和稀疏
区间夹具核对了 72 对 FP16 KV、128 head dim 和 363 个外部区间。错误的 FP32/INT8 KV、
按 hidden/heads 得到的 80 head dim 和末尾截断区间均被拒绝。
两份分片按归并次序流式核验，组合长度 2773155840 B，SHA256 为
`24e16e8e966196a411b292f7f8251e10faffd8497a3b63b93981febcb2da513f`。共享入口读取
`Experiments/recipes/qwen3-4b-q4f16.json`，用同文件系统上的 source view 归并并封存。
真实 manifest SHA256 为 `5fa08b18d066b6e47d71d7f48160fbde30005a6b7aaf92b43d3853bcab73d5e1`，
第二次离线调用通过全量摘要复验。日志见 `full-seal.log`。实体归并回归 4 项、资产准入 8 项、
SIF 源封存 8 项通过。实际模型资产的 ONNX 执行结果仍待验收。
从 checkout 外运行安装版 `automatic-source-probe --inspect` 打开该真实 4B 图和完整 sidecar，
返回 `ONNX_SOURCE_FACTS_PASS`，源摘要
`b105d0b0770040d861ac3f682f1e6bfbd06d2f1bace1991f8d23b96454f1696e`，wall 13.883 s。
本次只取证 descriptor、外部权重及 source facts，记录在 `installed-automatic-source.log`。
从 checkout 外用安装版 ORT 1.26.0 C++ 跑真实 INT4/FP16 完整图。两轮分别以冻结 tokenizer
和 Tiger prompt 得到 32 token，不加 BOS，均 greedy 输出 32 token，FP16 的 72 个状态端口
逐步核对类型和实际 extent，提交前缀为 64 和 128。加载 17.472 s，两轮分别为 30.267 和
23.992 s，最大 RSS 4989184 KiB。首次诊断直接编码原始 prompt 未得到 32 token，改用生产入口的
文本渲染配置后才执行。该结果用于证明独立 CPU 参考可行，无分布式对照或 CUDA 结论。
原始逐轮输入和 token 输出见 `whole-model-cpu/first-run.log` 及同目录 tokenizer 收据。

共享显式 profile 已进入宿主准备入口。以真实 0.6B 包和离线 Slurm 布局通过
`--profile-file ... --slurm-placement ... --plan`，未创建部署目录或启动进程。8 项准备回归
确认 TP rank 顺序、角色映射、缓存额度及承诺摘要。4B 首次独立规划探针重新枚举未经 state 绑定
的候选，报 role state output 首错。保持原失败记录，改用生产 catalog 自带的已绑定 planning cache，
PP 1:1 得到两段 390 与 382 个源节点。维护的 `native-source-inspect --preflight` 同步采用
这一入口及 catalog 已声明的 source/assembly 限额，Waf 定向构建通过。
以冻结真实 4B 资产跑 Waf 构建的 `native-source-inspect --preflight`。四个 PP 布局的
S0/S1 源节点数为 390/382、264/508、579/193、201/571，对应 1:1、1:2、3:1、1:3，
均覆盖 772 个节点、两名角色和一条逻辑依赖。独立的显式 4B profile plan 也通过。
运行收据见 `whole-model-cpu/pp-*-native-preflight.log` 和 `pp11-profile-plan.log`。
这是 catalog 绑定、切分和角色接口检查，尚未启动两个 Provider。
冻结的 4B 等分 PP profile、catalog 和 generation options 已登记到
`Experiments/profiles/qwen3-4b-pp11/` 和 Waf 安装清单。catalog 使用相对模型文件名，部署准备时
从已验 manifest 和部署 namespace 绑定真实路径与 Producer 名。按维护说明组装独立目录后，
真实 4B manifest 的宿主 `--plan` 通过，篡改 generation options 副本在 SHA-256 校验时被拒绝。
两次均未创建部署目录。当前源归档验证通过（1010 个文件），包含三份 profile 数据和 canonical recipe，
SHA-256 为 `a4ae7cf1cfb06295dc531e4539146442b77e80212fdf4e79b56f8865cf05536e`。
证据见 `portable-4b-profile-plan.log`、`portable-4b-profile-negative.log` 和
`portable-4b-source-seal.log`。另从该归档解出准备脚本和输入，重新组装 bundle，
使用同一真实 manifest 的 `--plan` 通过，见 `portable-4b-archive-plan.log`。
重建 `native-source-inspect` 后，用归档中的 catalog 和实物图、权重再次通过 C++ 预检，
S0/S1 分别为 390/382 个 ONNX 节点，仍是一条逻辑依赖。见 `portable-4b-native-preflight.log`。
实际 Tiger placement、安装版运行和 GPU 验收仍需取证。
已验公开 4B tokenizer 的 SHA256 为 `e7a95fce95bf5b0946d0ddb3f9d7caa030b7e850bbe92b0edb26bcf563e9f3d5`。
同一安装版原生 tokenizer、同一 Slurm prompt 渲染两轮各得到 32 个 token，回解字符串和
TensorBundle 摘要与 T001 所列 0.6B 输入一致。
显式 profile 入口已在隔离副本上跑宿主配置对照。0.6B PP 的原生 catalog、固定角色放置、资源上限
和路由与旧入口一致，反序放置保持原生 stage 顺序，重复角色及内容改写的 catalog 均被拒绝。
TP `3:1` 的显式 rank 权重保持原值，model revision 不符时拒绝。真实 0.6B 资产与宿主已安装的 release
receipts 也通过 `--plan`，未产生新工作目录或启动集群。该次位置配置为离线 stub，只覆盖准备前置检查。
临时补丁和输出见 `.tmp/spec235-assets/explicit-profile-draft.patch`、`explicit-profile-draft.log`。
待本轮安装候选完成验证后应用及重验安装版入口。4B 的四种实际切点权重区间预算见 [D1](design.md#d1--模型与两段契约)。
对 4B 已复现 Constant lowering 后的 advisory shape 冲突并在隔离副本验证修正，默认 0.6B 输出与旧工具
逐字节一致。重新取证的 772 个 ONNX 节点覆盖、72 对状态、四个切点及各自五个跨段端口记录见
`.tmp/spec235-assets/qwen4b-graph-audit/planning-inputs-draft.json`。正式 recipe 须以归并后的完整源资产重验。
复核发现 0.6B 配方还锁定规范化工具本身的 SHA256。原 `normalized-shapes-draft.patch` 被取代，实际修正
已进入归并工具的 `--normalize-shapes`。三项归并回归通过，4B 实图仅图阶段复验 7 个 Constant 和
772 个节点，0.6B 配方锁定的工具摘要完全一致。
4B 紧凑元数据与许可证已按固定 revision 核验。转换后图为 59759727 bytes，SHA256
`a8d986cc6daaae4aa77d7bd5a957a3a198cb1308f3e051dd0f3ab28124b3dd9d`。合并权重摘要须在第一分片
续传完成后补齐。现有资产准备器的外部数据草稿已通过旧 0.6B 资产重开与新夹具的封存、重开、错误摘要和
越界拒绝检查。草稿见 `.tmp/spec235-assets/external-onnx-asset-prep-draft.patch`。
显式 profile 草稿补充现有 Provider 缓存额度的透传，使大模型可通过相同部署入口配置预算。
宿主对照中 120000 MiB 只进入两个 Provider 参数，既有默认保留。布尔、空值、字符串、零、
负数和 signed int 越界均在准备早期被拒绝。凭据和原生安装版运行仍待同候选复验。

### T005 历史证据

离线复核：已校验公开 27B decoder 的图摘要及实际端口，确认受检查的图已逐层暴露 128 对 FP16 state，
但没有 `input_ids` 或二维 position 入口。其外部文件约 51.3 GB，本机只读取图和配置。
复用条件及官方快照路径见 [D1](design.md#d1--模型与两段契约)。8 层执行、权重同源、CPU/CUDA kernel 和
两节点 GPU 均待验证。
已验官方固定 revision 的 tokenizer SHA256 为
`5f9e4d4901a92b997e463c1f46055088b6cca5ca61a6522d1b9f64c4bb81cb42`。
沿同一安装版原生 tokenizer 和 Slurm prompt 渲染，两轮均为 32 token，回解文本与渲染一致。
TensorBundle SHA256 分别为 `0ed1ec23515e57a67afd9018adbfb217a530c998982975defabed83a401a04b7`
和 `1f428a472a498b8da0e69d30adc0ed8edf1db4a09beabfeecdf5ea1ee6892018`。这证明固定输入的可重建性。
另已核对官方 checkpoint 索引与首分片的 128 KiB 头部，确认独立输入 embedding 的真实名称、区间及
形状，并据图中区间更新 PP 的资源估算。权重文件本体和 GPU 资源仍待验证，见 [D1](design.md#d1--模型与两段契约)。
普通 CPU ORT 1.19.2 的小型合成图已对照执行 `Gather` 与三轴位置展开。32-token prefill、单 token decode
及从位置 64 开始的 32-token append 中，二维文本入口生成的两个输入张量与独立 NumPy 参考完全一致。
该探针只覆盖通用入口张量，未执行注意力或 27B 权重。记录见
`.tmp/spec235-assets/qwen27b-graph-audit/input-adapter-probe.log`。
已安装 ORT 1.26.0 的原生 session 探针能加载从实图提取的三种算子，FP32 和 FP16 共六个图均通过。
随后用同一 SDK 做独立 C++ 执行探针。FP16 `CausalConvWithState` 和 `LinearAttention` 在实际形状上
按 32、1、32 token 连续推进，逐值比较输出和下一轮状态通过。原图 `MultiHeadAttention` 虽能加载，
首个 prefill 在 Q 宽 6144 与 K 宽 1024 不同时失败。已在同形状探针上替换成标准的现有
`GroupQueryAttention`，保留 24/4 heads、256 head_dim、现有旋转后 Q/K 与 additive mask，
三步执行的输出、mask 与 K/V 状态均通过独立比较。记录在 `.tmp/spec235-assets/qwen27b-graph-audit/operator-preflight/`。
范围为独立真实形状的 CPU 算子，完整八层、公开权重、正式原生装配和 CUDA 仍待验。
对固定公开图生成 `gqa-source-draft.onnx`。16 个全注意力节点按真实 24/4/256 几何接到 GQA，
共享长度从原始 `attention_mask` 推导。全部原始外部权重区间、入出端口和其余 3982 个节点逐字节一致。
反例中 Q head 数与实际宽度不符、mask dtype 不符均拒绝且不改图。该草稿仅验证图结构，尚未加载权重，
正式候选仍需区分公开图来源与 Spec 固定官方 checkpoint，并完成共享 token/position 入口、原生装配和数值验证。

又构造了八层 FP16 合成图，每段三层卷积/递归和一层 GQA，使用真实算子几何。已安装 ORT 1.26.0
可依次执行两段和独立整图的 32/1/32 prefill、decode、append，每步检查全部 16 个旁路状态。
严格逐字节比较三步未通过，首轮为 2/32 输出元素不同，最大绝对差 `0.0625`，并出现后段状态差异。
实际优化图证明整图在该边将数值保留为 FP32，而两段通过 FP16 输出再在消费者提升到 FP32。
只在独立诊断图中补足同一舍入边界后，三步输出和 16 个状态逐字节一致，错 recurrent extent 在执行前拒绝。
原整图严格比较保留失败。材料均为合成且进程内，无真实模型权重、NDNSF 协作或 CUDA 资格。
日志见 `.tmp/spec235-assets/qwen27b-graph-audit/operator-preflight/eight-layer/` 的
`exact-replay-and-negative.log` 与 `rounding-boundary/split-diagnostic.log`。

从冻结发布的 HTTP 206 精确区间对比官方 safetensors 与公开 ONNX sidecar 的首层四个实际权重。
卷积、dt bias、gated RMSNorm 合计 41136 个元素与规定 dtype 转换逐值相符。首层普通 RMSNorm
的 5120 个系数全部符合 BF16 加一再提升；相对参考 FP32 加一，有 4870 个差异，最大差 0.00390625。
安装版 ORT 在 32×5120 的固定激活上比较该算子，公开系数与独立 NumPy 参考有 138956 个 FP16
输出不同，改用 FP32 加一系数仍有 323 个输出不同。最大绝对差从 0.013671875 降至 0.001953125。
这证实了一个导出差异及其影响，严格逐值资格仍未通过。原始样本摘要、结果与 161 项映射保存在
`.tmp/spec235-assets/qwen27b-graph-audit/operator-preflight/` 的 `compare-weight-samples-network.log`、
`compare-norm-rounding.log`、`check-rmsnorm-impact.log` 和 `rmsnorm-source-inventory.json`。

在实际公开图接回二维 token/position 入口时验证全部 node input，发现因果掩码引用了未声明的
`past_key_values.0.key`。只读取 S0 第一个实际 KV 端口 `past_key_values.3.key` 的长度后，安装版
ORT CPU 的真实掩码子图通过 32 token prefill 和 1 token decode，随后在 64+32 token warm append
的 `Expand` 首次失败。改用绝对 query/key 下标构造矩形因果 bias 后，前两步与原掩码逐 bit 一致，
追加的 73728 个掩码元素和两个 GQA 长度均通过独立检查。草稿按 16/21/32/48 层切出 32/96、
42/86、64/64、96/32 对状态，四种前沿均有七项，无状态跨段。embedding 仍只有外部区间声明。
草稿源图 SHA256 为 `01d5312cd021905ad50c9c59c0688f870fda87ab5bc70002901d356f1d9bdeed`。
失败及修复记录见同一 `operator-preflight/` 下的 `mask-prefix-original-failure.log`、
`mask-prefix-warm-probe.log` 和 `text-entry-plan-r4.log`。该子图未消费完整模型权重。
沿冷准备及 Provider 缓存源码核对了 27B 草稿的所有外部权重类型、长度和消费者。
`source-capacity-draft.json` 记录 56,716 个预计 material 记录及逻辑 cache admission 下界。
原生 Provider 的默认 8192 MiB 明确低于该下界。共享 profile 草稿已补参数透传，仍须从
完整资产生成并测量真正的 manifest、receipt、装配时长和热路径回收。
从新全局 C++ 安装直接调用 `readNativeFilesystemArtifact`。以稀疏夹具读取 27B embedding 对应
偏移 51318685696 处的 4096 B，并核对截断后的 32 位偏移、错误摘要、超预算及越 EOF 均拒绝。
记录见 `host-installed-large-range-r2.log`。这个检查只覆盖已安装消费者的高位偏移读取。
沿 `multiturn-oracle` 到 `validateOnnxReference` 复核了 27B 草稿图的端口。二维 INT64
token、mask、position 与现有参考的控制输入匹配。`stateShape` 可解析该图的
`batch_size`、`past_sequence_length`，并保留卷积/递归状态的固定维。输出逐项核对 extent
与 dtype，FP16 logits 由现有 greedy 路径消费。128 个状态输入在 batch 1 的初始张量共
78,446,592 B，128 token 前缀共 86,835,200 B，需计入两角色的 `kv_bytes` 总预算。
这些值只包含状态张量，实际 CPU session 的峰值和输出一致性仍待用完整资产实测。

### T006 历史证据

0.6B 的 PP 四种比例均用已封存源图和权重通过已绑定的 C++ catalog 预检，均有一条逻辑依赖。
S0/S1 分别覆盖 `306/297`、`201/402`、`453/150`、`159/444` 个 ONNX 节点，
对应切点 14、9、21、7。逐边核对原图后，把四个切点的输出端口额外暴露在临时整图探针中，
使用两轮冻结 32/32 输入实际执行 CPU ORT。每个切点都有两条 FP32 `[1,T,1024]`、
一个 INT32 标量、一个 INT32 `[1,1]` 和一个 INT64 `[1,T]`。冷暖首步的五个原始张量总计
262,408 B，第一 decode 步均为 8,208 B。探针生成的 64 个 token 与未暴露前沿的参考一致。
这是未切分 ONNX 的端口值，未计 TensorBundle、保护、NDN 包或重传。
配置和证据见 `.tmp/spec235-assets/pp-matrix-06b.M8PLj2rR/` 下的
`pp-*-preflight.log`、`onnx-frontier.json` 与 `frontier-probe.log`。

4B 的四个 PP 切点同样用实物权重执行临时整图探针。增加输出端口前后的两轮 64 个 token 完全
一致。各切点张量为两条 FP16 `[1,T,2560]`、一个 INT32 标量、一个 INT32 `[1,1]`
及一个 INT64 `[1,T]`。冷暖 prefill 各 **327,944 B**，第一 decode 步各 **10,256 B**，
计原始张量值。四个比例的时延差异不能仅归因于这些张量的字节数，需实测计算分布与传输。
证据见 `.tmp/spec235-assets/pp-frontier-4b.N1YvAMLq/frontier-summary.log`
及同目录 `frontier-probe.log`。探针复用 sidecar，执行后释放临时硬链接。

对照前一全局安装候选的本机 0.6B PP 1:1 冷暖统计（24 输入、32 输出）。
该候选两轮的 S0 已完成 prefill 包均为 197,748 B，第一 decode 包均为 9,147 B，
分别是 `stagedWireBytes` 记录的编码 TensorBundle 字节。两轮本地 prefill 发布调用为
19.700/21.509 ms，第一 decode 的同口径耗时为 1.889/1.753 ms。
每轮 33 项记录中有 32 项带完成时间，最后 epoch 仍标为递延。详见
`installed-pp11-publications-r2.json`。该历史统计不能用于最后一次发布的耗时或 NDN wire bytes。
当前协调器在 checkpoint activation 发布完成前复制了统计，导致收据保留递延标记和缺失开始时间。
`KVCache@8027f6c6` 有先提交后发布的实现，其统计尚未复制发布字段。保持现有提交与发布顺序，
改为由协调器在完成 checkpoint 发布后采集该 epoch 的统计。现有 32-token finalization 用例在修复前
明确失败 8 项，修复后与正常反馈及发布失败清理共 3 个原生用例通过。见
`final-publication-regression-before.log` 和 `final-publication-regression-after.log`。
更新后的源归档已验证，SHA-256 为
`3feb4f369c560369899b96b18c1c061fa61519eb4d20a49151a821bb857cc21a`。
当前修复还需安装版 MiniNDN 门禁和真实 Slurm 收据验证。

从已按 SHA256 核验的真实 4B sidecar `_1` 抽取 38 个 FP16 scale。用原有 `sliceInt4Scales`
以两字节步长，逐 raw bit 与独立 NumPy 切片对比。`1:1/1:2/3:1/1:3` 各完成 76 个 rank 切片，
覆盖按 N 行及按 K 块两类。记录见 `.tmp/spec235-assets/qwen4b-graph-audit/fp16-scale-slice-probe.log`。
已进一步用已验真实权重运行第 23 层 MLP down 的 `MatMulNBits`，使用实际切片函数和安装版
ORT 1.26 CPU。四种比例的 rank K 为 4864/4864、3232/6496、7296/2432、2432/7296。
每种比例的 17920 个单坐标参考值完全一致，另外 2560 个双 rank 共同贡献值与未切分投影完全一致。
记录见 `.tmp/spec235-assets/qwen4b-graph-audit/matmulnbits-probe/cpu-ratios.log`。
此证据覆盖一个投影，完整 rank graph 装配尚待验证。
以完整冻结 4B 资产运行 SOURCE V2 TP 3:1 的原生预检，首个失败边界是 layer 0
`q_proj.MatMul.weight` 的 projection facts。当前检查以 FP32 scale 为硬条件，实图为
FP16。复现见 `whole-model-cpu/tp-31-native-preflight-baseline.log`。
共享切分和归约修正已进入分支。Waf 定向构建通过，FP16 累加后仅舍入一次、FP32 兼容、
INT4 scale 切片、MatMulNBits 和 GQA 共五项验证通过。真实 0.6B INT4 权重和 FP32 计算图
通过 SOURCE V2 TP 的 1:1、1:2、3:1、1:3 规划预检，各得两 rank、227 步及 112 条依赖，
日志为 `t006-fp32-tp*-native-matrix.log`，其中 rank 摘要是本次预检标识。
真实 4B 在同候选越过 scale 检查，进入下一处
`source hybrid input has no producer: logits_fp16`。原因是实际图的匿名终端 Cast 被名字
分类误放进 INIT。现有图分类器改为让只依赖 HEAD 产物或 initializer 的后处理跟随 HEAD，
加入两级匿名后处理回归，重建后该回归的 5 个断言通过。真实 4B 复验随后到达
`native role weight budget is below its consumed initializers`。预检 catalog 原来只计
2,773,155,840 B sidecar，漏计 59,374,696 B 图内 initializer。独立扫描冻结 ONNX 的
张量长度后，将这四份预检 catalog 的 resident weight 界限设为 2,832,530,536 B，
源资产哈希和原生校验均按原配置。四个比例均完成 native catalog 内的原生规划及角色预检，
各为两个 rank、291 步、144 条依赖。该检查未物化 rank artifact，也未执行 rank 推理。
四份修正配置和结果见 `whole-model-cpu/tp-*-native-catalog-resident.json` 与
`whole-model-cpu/tp-*-native-preflight-resident.log`。其他证据见
`t006-fp16-focused-tests.log`、`t006-fp32-tp31-native-preflight.log`、
`tp-31-native-preflight-fp16-r2.log` 和 `t006-head-output-focused-build.log`。
半精度归约的隔离算术对照覆盖全部 65536 个
binary16 解码及 1000000 个固定随机 binary32 编码，和 NumPy 一致。补丁带原生多 rank 累加回归，
共享 rank 实现沿 SOURCE V2 使用实际 scale 字节宽度，核验每层输入输出的 KV dtype 一致，
并保留 hidden 端口类型。上述离线结果的范围是算术、CPU 投影和原生规划。
CUDA 取证复核进一步确认 Qwen rank 子 runner 从父 spec 复制同一 profile 前缀，ORT 按时间命名时
存在覆盖风险。原有 generic source program 的 entry 后缀已移入共享 `NativeEntryRunner`。
修正保留全部 entry 的 profile、GPU 和实际内核，对照已签封的 `CALL_SUBGRAPH` 集及逐 epoch 执行记录。
隔离 C++ 语法检查和 wire round trip 已通过，重复 profile 路径明确拒绝，ACK 仍只携带原有 readiness 摘要。
Waf 成功构建 `spec242-hybrid-cut-tests` 和 `multiturn-oracle`。C++ 的双 entry 证据往返及
漏 child、重路径、错 GPU 回归通过 16 个断言。共享路径的 CPU 加权分片执行、跨进程缓存重开和
无状态多端口 worker 回归也通过，合计 3 个用例。日志见 `t006-cuda-proof-build.log` 和
`t006-cuda-proof-focused-tests-r2.log`。设备证据来自 C++ fixture，正式 CUDA 取证仍待真机。

### 初始设计审计边界

已按 `Experimental@25c71edb2` 逐段核对冻结准备、native catalog、两种分段、CUDA runner 和 Slurm
oracle。发现 27B 位置/状态 ABI、TP 算子合同和多子模型 CUDA 取证三个需验证或改动的边界。
修 BUG 时先在 `origin/KVCache@8027f6c6b5e9c339e809da24a85661c183cbb421` 检查对应逻辑和历史回归。
只完成文档审计。构建、MiniNDN、SSH、Slurm、模型导出和推理均 NOT_RUN。后续证据追加到同一结果记录。

文档检查覆盖活动指针、四份文件的相对链接、命令块语法和六项依赖顺序。
CodeGraph 查询遇到 index lock 超时，改用固定提交的源码核实。Spec Kit 的 11 个仓库入口可用，个人副本与
仓库技能有差异，本次用仓库版本。Context Mode CLI 不在 PATH，authority 索引刷新未通过。
