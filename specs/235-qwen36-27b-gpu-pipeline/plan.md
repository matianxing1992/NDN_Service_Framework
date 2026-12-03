# Spec 235 · TigerCluster 实验计划

当前执行 [P4 的 27B 核心实验](#p4--27b-fp16-tp-与-hybrid-交付顺序)。T001–T006 的三模型结果和比例矩阵
沿用历史候选及真实 Slurm 证据。正式实验、镜像构建与独立参考在 Tiger Slurm allocation 内，主机侧共享改动的局部验证见 P4。

## P1 · 冻结材料与安装候选

1. 先确认 Tiger 认证和共享目录可用。每次申请 CPU/GPU allocation 前，按
   [维护的调度规则](../../Experiments/TigerCluster/docs/portable-deployment.md#2-每次提交前查全群)
   留存 `sinfo -N -o '%N %t %c %m %G'`、`scontrol show node`、
   `scontrol show reservation`、`squeue -u "$USER"` 的时间与相关快照。
   不固定历史节点；据实际 GRES、CPU/内存、预约、磁盘与运行峰值选资源。
   认证失败时记录认证边界和未查询资源，不把“未知”写成“无GPU”，不回退本机。
2. 优先复用 Tiger 已有合格 base SIF、NDNSF SIF 和 host wheel，核对实际摘要与 SDK/ABI、
   原生入口及安装清单。源码基线、未提交改动、依赖锁和本次封存材料分别记录。
   T007 交接按[当前检查点](tasks.md#当前检查点)核对配套 base SIF、base SDK 和原生输入清单。
   开发机生成仅含工作区文件的 seal 与归档，计算节点解包同一归档后以 `--source-seal`
   调用 `prepare-runtime`。Host Ops wheel 单独核验安装入口，镜像运行时以容器内 C++ SDK 和 ELF 为准。
   缺候选时，只在 Tiger CPU allocation 走维护的 Waf/SIF 构建入口；不在开发机或登录节点构建。
   旧批次只验收实际交付候选。T007 的产品扩展及新候选重验见 P4。
3. 使用 [SIF交付入口](../../Experiments/TigerCluster/docs/sif-build.md)；
   `prepare-local-sif-source.py` / `build-local-sif.sh` 名字中的 local 指该工具所在环境，
   本 Spec 的重操作执行环境固定为 Tiger compute。Apptainer 固定 1.5.3。
   不复制宿主 `/usr/local` 的库到镜像冒充 SDK，不按模型或设备重复编译同一候选。

   ```bash
   bash "$repo/Experiments/TigerCluster/adapters/slurm-apptainer/scripts/build-local-sif.sh" \
     --definition "$definition" --sif "$candidate_sif" --record "$build_record" \
     --source-seal "$source_seal" --build-only \
     --apptainer "$apptainer_bin" --expected-apptainer 1.5.3
   ```

   此命令仅供已有 Tiger compute allocation。`--build-only` 不产生资格；
   在同一远端候选上检查文件/原生入口/ELF闭包、隔离安装与退出清理，再做下述CPU验证。
   保留同一候选的 focused C++ 检查。T007 用维护的 `slurm-apptainer` 入口按 D2 核验实际角色的 NFD
   直连、face、路由、策略和跨节点取数，并按 D3 核验独立参考与正常清理。T001 的小模型物理验收见 [任务](tasks.md#t001)。
4. 模型从固定上游或 Tiger 现存持久资产准备；不依赖本机 `/home/ndn/models`、`.tmp` 或旧结果目录。
   在 Tiger CPU allocation 下载/导出/归并、校验完整摘要及制作 source-cache，记录模型/图/
   tokenizer/工具版本、源文件与派生文件身份、实际状态端口及字节。兼容设备共用同一源材料。
   可迁移配方在仓库维护，权重和缓存不纳入源码包。
5. **项目盘额度已扩大（2026-12-01，用户告知 + 只读实测）**：`tma1` 在 iTiger 项目盘可用额度
   现为 **1 TB**。实测：`df -h /project` → `itigercage-ibnet:/project` 总量 900T、已用 76T、
   可用 825T（9%）；`/project/tma1/ndnsf-di` 当前占 **148G**；集群未提供 `lfs`/`repquota`
   可读输出，因此 1 TB 是**用户授予的额度口径**，不是配额命令的回读值。此前因 EDQUOT 失败的
   写入（304418、304585–304592、304658–304663 系列）记录的"项目盘写满"约束**据此放宽**，
   但每次大写入前仍须重新实测项目盘与作业 `/tmp` 的可用空间，不得沿用旧峰值账本，也不得
   把 1 TB 当作可一次性写满的预算。
6. Tiger 的持久状态、Repo 和 NDNSF-DI 缓存使用 `/project/tma1/ndnsf-di/`。T007 的
   `storage.repo_root` 与 `storage.cache_root` 分别置于项目盘的 `repo/spec235-t007/`
   和 `cache/spec235-t007/`，按 deployment 隔离。`storage.scratch_root` 和暂存的只读权重在
   同一 Slurm 作业的私有 `/tmp` 内。管理员确认计算节点把
   `/scratch/$SLURM_JOB_ID` 的 15 TB NVMe 绑定为作业内 `/tmp`，`/var/tmp` 属于独立的
   250 GB 系统盘，Spec 235 作业不得向 `/var/tmp` 写入。进入实际分配后，每节点记录
   `findmnt -T /tmp`、`df -h /tmp` 与有界
   写入回执。所有 Apptainer pull、build 和 exec 前设置
   `APPTAINER_CACHEDIR=/tmp`、`APPTAINER_TMPDIR=/tmp`、`TMPDIR=/tmp`。容器 `--workdir`
   使用该作业 `/tmp` 下的私有子目录。持久配额按实际额度另核。按源、fragment、spool、
   assembled 并存峰值预算，验证缓存路径在镜像内可见，尤其是会被 `/scratch` 绑定遮蔽的路径。
   27B按实际[D1](design.md#d1--模型与两段契约)预算申请，不能只用“参数×2B/2”作单节点峰值。
   27B FP16单份外部权重为53,860,098,048 B。共享项目盘保留可校验的源资产、源码和结果，
   同盘缓存复用同一个权重 inode。Requester 与 Provider 的大块临时文件使用各自计算节点的
   Slurm 私有 `/tmp`。把完成的 SIF、检查点和正式结果复制至声明的持久目录，逐文件
   `fsync` 并校验摘要，
   在原 allocation 内收集原始 profile 和清理回执。
   项目盘 1 TB 额度启用后，候选 SIF、冻结输入与结果应直接落在 `/project/tma1/...` 的声明目录；
   仍需在同一 Slurm allocation 内暂存可重建的大块中间数据时，可用节点私有 `/tmp`，
   在各目标节点创建私有 `/tmp` 目录。该约定已纳入 Experimental 的 `itiger-ndnsf-ops@4cd98f9ef`。
   使用 [SIF 运维技能](../../skills/itiger-ndnsf-ops/references/rootless-container-build.md#interpret-the-first-storage-or-staging-error)
   的分段 `sbcast` 方法分发 SIF，由每个节点验证完整字节数和 SHA-256。
   同 allocation 内完成依赖该临时镜像的工作。独立参考若使用另一 allocation，须先持久保存实际输入、
   状态和 profile，并为参考作业提供可重新取得且校验通过的同一镜像。证据空间不足以承载完整样本时，
   优先做能留存必要回执的定点诊断。按 D5 核查一个样本约 5.52 GB 状态有效载荷及记录开销。
   只保留每用途最新可用材料/候选；退休缓存按明确allowlist及owner/打开句柄/挂载检查回收，
   保留唯一来源、失败复现、原始Repo Data和原始实验记录。

<a id="p1-tiger-resource-selection"></a>

### Tiger 资源选择与排队

| 当前资源 | 调度动作 |
| --- | --- |
| 两台合格物理节点有 GPU | 优先提交 27B TP。每节点独占一个实际 GPU。允许双 RTX 6000、H100 与 RTX 6000 混合或双 H100，按 D5 逐角色核对 CUDA 和显存，按本阶段核对同节点 CPU、内存、GRES 绑定和 NVMe。混合节点记下每角色的卡型，匹配性能样本复用同一组合和节点。 |
| 第三台同型号节点可用 | 按 P4 调度 Hybrid。三节点可与 PP/TP 选用不同主机，每台一张 GPU、一个角色。记录实际节点、角色和 UUID。 |
| 可用 GPU 节点换了一对 | 用同一冻结候选重新生成节点到角色、NFD face/route 及设备 selector，并重新校验配置。PP/TP 性能配对使用同一新节点对，已在其他节点取得的正确性单独留证。两张 H100 在同一物理节点时可验证 TP 计算，跨节点资格需要两台物理节点。 |
| GPU 缺位或仍在排队 | 优先做对应 27B 的 CPU 材料准备、已就绪的独立参考，或能判定当前失败边界的定点验证。可用双 CPU 节点验证共用签封或装配链，CPU 行单独登记。无可解除的阻塞时保留队列中的一个主作业。 |

提交前以 `sinfo`、`scontrol show node` / `show reservation`、`squeue` 核对容量。结合 `squeue --start`、
`scontrol show job` 的原因核对可分配性。空闲 GPU 计数仅说明 GRES，实际还受节点内 CPU 绑定、内存、
预约及账户/QOS 并发限制。单台 H100 即使有多张空卡，也只代表一台物理主机。主机和型号以当时资源及
实际容量选择，固定节点名只用于已经匹配的一组比较。

通常每 600 秒复查排队。附着式 `up` 的 owner 预算覆盖预计排队、执行与收尾。预计等待超过 owner
时限时，用支持 `cluster up --submit-only` 的安装态 Ops 将绑定 boot、配置和镜像摘要的提交回执写到
项目盘，由 Slurm 接续，CPU 提交作业即可退出。`SUBMITTED` 只证明完成提交，使用 `cluster status`
检查实际计算与逐节点清理。Slurm wall time 按执行峰值估计，独立 oracle 绑定主作业的 `afterok`，
从安装态 `status` 核对同一 job、boot、配置、终态和非强制清理，再读取两轮 checkpoint 与项目盘
CUDA profile。独立参考的 CPU 节点和 checkpoint 有效期仍需匹配。

保留一份持久提交意图。提交结果不明时先核对同一 job。换队列前复查真实状态，已获配的作业继续
收证。从未获配的旧 job 通过原 owner 收尾并核对依赖终态后才提交替代。独立 CPU 工作使用独立目录，
资源优先给关键 GPU 作业与其 oracle。CPU 作业使用 `gpu.count=0`、`gpu_devices=[]` 和 CPU 后端。

## P2 · 验证配置并运行

所有下列准备、`cluster check/up`、独立oracle及小型验收命令在Tiger compute控制环境执行。
登录节点只查询/传输小控制文件/提交，不做完整SIF或模型摘要扫描。

复用维护的`Experiments/prepare-native-deployment.py`和安装版`ndnsf-di cluster`。
用实际交付版本的help/schema核验选项与准备器入口。
0.6B已有profile为`qwen06b-pp-cpu-distributed`，设备由`--slurm-placement`决定；
其他模型/布局仅使用候选已支持的`--profile-file`和按摘要固定的recipe/catalog。
缺能力或部署输入未交付时记录具体边界。T007 的共同生产路径缺口按 D5 修复，其他缺口由对应所有者交付。

```bash
python3 "$host_prefix/share/ndnsf/Experiments/prepare-native-deployment.py" \
  --profile qwen06b-pp-cpu-distributed --slurm-placement "$placement" \
  --prefix "$host_prefix" --asset-manifest "$asset_manifest" \
  --work-root "$work_root" --namespace "$namespace" --offline
```

Tiger 同时使用独立安装的宿主 Ops 和候选 SIF 时，从冻结资源目录启动准备器，
传入 `--slurm-image-tools`，`--prefix` 指向宿主 Ops 安装。placement 的
`release.prefix` 是镜像内安装路径，`release.manifest` 是从同一 SIF 读出的安装清单。
准备器在宿主核验候选及资源摘要，按角色隔离 HOME 后调用镜像内原生凭据和 tokenizer 工具。
Python 仅用于 Tiger 宿主准备、模型离线准备和编排；镜像内使用安装的 C++ 运行和诊断入口。

| 配置段 | 必须核对 |
| --- | --- |
| `platform` / `release` | `slurm-apptainer`、真实SIF及摘要、build record、Apptainer、运行前缀/installer manifest、实际节点及角色数、CPU/内存/walltime 与设备需求。 |
| `nodes` / `actors` | PP 与 TP 使用两个不同物理节点，Hybrid 使用三个；每节点一个 Provider，Controller/Authority/Requester 在控制节点。GPU 行各 Provider 独占本节点的 `allocated:0`，CPU 行设备列表为空。 |
| `network` / `security` | 双向精确producer/service前缀路由、NFD回包、角色独立HOME与证书；grant、source、manifest和执行身份绑定不放宽。 |
| `model` / `requester` | 同一资产、catalog/role/recipe、固定token bundle、greedy、checkpoint和授权；`source-cache`身份完整并如实限定分发资格。 |
| `storage` | 输入只读；state/evidence/scratch/cache/repo显式分开；quota、实际bind及峰值预算足够，无共享可写冲突。 |

执行顺序：

1. 接纳 P4 的候选检查。用冻结角色表生成并核验物理节点、NFD 路由、权限与端点配置。
2. 每个正式布局冻结两轮各32输入/32输出，
   warm接续cold完整提交。checkpoint TTL覆盖主作业及独立oracle排队/运行。
   EOS提前停止保留原失败和工作负载身份，不临时改输入、输出长度或阈值凑PASS。
3. 一个owner管理一次deployment，compute控制环境需能调用获准的`sbatch/sacct`和共享状态目录：

   ```bash
   ndnsf-di cluster check --config "$deployment"
   ndnsf-di cluster up --config "$deployment" --timeout "$run_budget" --timing
   ndnsf-di cluster status --config "$deployment" --timeout "$status_budget"
   ndnsf-di cluster down --config "$deployment" --timeout "$closeout_budget"
   ```

   附着式 `up` 的预算包含排队、启动、推理和清理。`--submit-only` 按 P1 留存提交回执后返回，
   Slurm 运行时限仍覆盖执行和收尾。`UNKNOWN` 时先核对同一 job 及角色收据。CPU 控制使用独立
   allocation。若站点不支持 compute 提交，确认站点允许的控制环境并保持同一 owner。大文件校验
   仍在 compute 上完成。
4. 主作业真实TERMINAL/COMPLETED/exit0并完成节点清理后，在独立Tiger compute作业执行
   [D3 oracle](design.md#d3--gpu-与独立-oracle)。oracle排队时记`INFERENCE_COMPLETE / ORACLE_PENDING`。
   只有逐token、状态/认证范围、CUDA证据和清理都达本格要求才记PASS。
5. 按 P4 的必验布局和停止条件安排下一作业。维护入口支持时，可在同一 allocation 内串行启用独立运行身份，
   各自保存完整的 oracle、清理和统计。其他情况分别提交完整冷暖 run。

## P3 · 输出、计时与重试

唯一实验结果记录在[tasks.md](tasks.md#tiger-实验结果)，远端原始证据按run保存。
每行绑定candidate/config/model/oracle摘要、主job与reference job、hostname/boot/cgroup/GPU UUID、
每轮输入输出token、开始/结束前缀及checkpoint、prefill/TTFT/decode吞吐与分母、Provider执行、
发布/等待、跨节点逻辑payload与编码TensorBundle字节、NDN wire字节/重传、RSS/显存/磁盘峰值、
CPU/wall时间、退出码及非强制清理。缺计量标unavailable，不用推算值冒充实测。
文件命中、assembled命中、Session热和会话状态热分别记录；诊断profile样本与正式性能样本分开。
跨机张量用接收方 `transfers` 的准入回执，按 `point`、实际生产者与接收节点、推理 epoch 和 sealed
依赖归类。单个接收边界记录 `tensorBytes`、`encodedPayloadBytes`、`wireBytes` 和 `retryCount`；
发布回执和节点内依赖另列。完整性检查使用 `droppedTransfers`、`invalidTransfers` 以及缺失的可选
计数，收据缺项时保留实际可比较的范围。

失败保留首边界（认证、调度、材料、build/link、配置/admission、CUDA、oracle、cleanup），
先静态诊断再重跑受影响范围。D5 范围内的缺陷由 T007 修复，其余转外部前置；更换候选后按 P4 重验相应边界。
不降容差、不删断言、不换参考或模型制造PASS。每次结束用job/host/boot/cgroup及独立host audit
核对owned进程归零。原始log/profile/状态证据留Tiger，主机只收紧凑统计、收据、摘要与远端索引，
不回传模型、Repo或整棵cache；回收保留测量与清理收据。

## P4 · 27B FP16 TP 与 Hybrid 交付顺序

[T007](tasks.md#t007) 是一个结果单元。正式性能实验沿 P1–P3 的 Tiger 物理分配、
原生安装入口和结果口径。T007 进展及已通过的验证记在任务卡。

1. 从 [D5 固定的 Experimental](design.md#d5-baseline) 建独立产品分支，对照历史 27B
   图、独立输出和最新通用 ONNX 路径。先用真实图关闭 D5 的区域、状态 ABI、归约与数值判据
   缺口，再实施。若更换基线重核入口与兼容路径，不能假定历史补丁应整批合并。
2. 按 D5 一起实施 planner、transform、装配、sealed step 和 oracle，合并审查后验证
   Waf `model-contracts` 与 `spec242-hybrid-cut-tests` 的 FP16 分片、恢复和拒绝收尾，
   用 `di-core-operation-closure` 验证 D5 的发布前补偿与发布后 FINALIZE 丢失；用独立状态参考检验分片轴、逐轮数值覆盖和错位拒绝。通过同一投影和装配入口复验不同宽度与受支持的 FP16、FP32、INT4，以及已有四角色 Hybrid。用同一 installed oracle 核对两/三角色正负例；三角色未通过 oracle 前不提交正式 Hybrid。共享 CPU/CUDA 机制有改动时，按 AGENTS.md 在部署到 Tiger 前通过
   focused C++ 与小型已安装 MiniNDN CPU 冷暖门。该门属于 T007 的新候选前置，
   使用现有小模型输入。27B 模型准备、正式镜像构建和资格留在 Tiger。
3. 按 P1 交付并验证确切 SIF/SDK/ELF 和原生入口。用户于 2026-12-01 指定本轮直接推进 27B。
   0.6B 双参考及跨设备超差保留在原镜像 `590e7b16…` 的记录。本轮 27B 资格依赖自身的 D5 验收。
   实际 offer 必须覆盖各节点的分片、显存、状态和权限。纯 TP 的 `ACK_CLOSED` 和紧凑角色投影
   校验需先用同一生产签封与安装态接收入口取得回归证据，随后开跑正式 GPU TP。
4. 优先提交纯 TP `[2]`，按 [D5 独立判据](design.md#d5-acceptance) 用整图参考验收。TP 的提交
   和验收独立于 PP `1:1`。做双 GPU PP 与 TP 的性能对照时，两组保持同图、精度设置、SIF、节点对及
   输入一致，复用已符合这些条件的结果。
   PP `314960` 在 Requester 准备超时，当时已使用项目盘 source-cache。重试前在 CPU allocation 用
   维护的 source-cache 准备路径验证同一冻结缓存的模型摘要、容器内挂载和读入耗时，对比项目盘读入与
   作业 NVMe 暂存。PP/TP 采用同一输入路径。本次用 `platform.stage_source_cache_payloads`
   在同一推理 allocation 的角色启动前准备各模型节点的私有 `/tmp`。安装态 Ops 根据冻结
   catalog 复制并校验每份 payload，再用现有 `platform.source_cache_payloads` 只读绑定。
   项目盘保留 source-cache 身份、空的 `payloads` 挂载点及共享 `objects`，Requester 和
   Providers 使用同一 source-cache 根。分别记录 staging、原生准备和推理耗时。
   TP 通过后，遇到三节点同型号资源且与配对作业资源互不冲突，调度一组 Hybrid `[2,1]`。
   Hybrid 按实际三节点记录正确性、计算和通信。缺合格资源时保留待验。
5. 逐值验收在冻结 profile 为每个 Provider 声明 `providerCapture` 和每请求字节上限。
   预检按 D5 的有效载荷加上记录开销核对持久回执路径，独立 `multiturn-oracle` 将各私有采集目录
   逐个只读挂载。记录采集配置、写入字节与 `onnx-kv-sample` 耗时，性能对照使用相同采集口径。
   主作业终态、独立 oracle、失败首边界与分阶段计量追加至[同一结果索引](tasks.md#tiger-实验结果)。
6. 三个核心样本各有一次完整合格结果和测量，即达到本轮的最小实机范围。
   若需要对 PP/TP 的性能差异作可重复的定量结论，只对该配对补齐三组。
   Hybrid 与双 GPU 布局按各自物理资源描述。0.6B、4B 和旧比例矩阵沿用已归档证据。
