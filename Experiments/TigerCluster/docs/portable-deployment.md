# TigerCluster：推荐实验路径

这是可随 Git 交付的操作指南；项目规则仍由根 AGENTS.md 定义。
结果与来源见 [经验和证据](lessons-and-evidence.md)，构建见 [SIF](sif-build.md)，
本地前置验证见 [local-validation](../../guides/local-validation.md)。

## 1. 固定一次运行的输入

从任务 checkout 确认源码、工作区差异、依赖锁、SIF/host wheel、模型和 tokenizer、
配置、oracle 的身份。HEAD 不涵盖未提交代码；旧镜像的 PASS 不转移给新源码。
先沿实际入口核对配置消费与产物接纳，随后才决定重建范围：

| 改动 | 最小动作 |
| --- | --- |
| 支持范围内的模型、输入、token 数、Provider 放置 | 更新配置和运行身份，复用合格 SIF |
| 仅宿主 launcher/挂载逻辑 | 更新 host 控制包并验证；镜像内代码不会因此更新 |
| 容器内 C++、SDK/ABI、实际执行闭包 | 重建受影响候选；外部依赖变化才回到 base |
| 编译完成，仅最终 SIF 打包失败 | 核验 builder checkpoint 后复用编译结果，仍需最终镜像验收 |

容器 runtime、诊断和 oracle 使用原生 C++。Python 限宿主编排或离线准备。
仅在确实交付 Python 扩展时检查其容器构建 ABI；它不是默认推理依赖。
通过 CLI help、SDK、build 或 model preparation 不等于推理通过。

## 2. 每次提交前查全群

登录节点只做轻量编辑、传输/提交控制输入和状态查询。模型准备/量化、推理、
SIF/依赖构建、大文件完整 SHA、大目录扫描在 Slurm allocation 内执行；CPU 工作不申请 GPU。

使用当前账号和维护的连接，提交前留存时间及下列轻量快照：

~~~bash
sinfo -N -o '%N %t %c %m %G'
scontrol show node
scontrol show reservation
squeue -u "$USER"
~~~

查看全群 GPU 型号/数量、未分配 GRES、空闲 CPU、内存调度余量、预约及故障状态。
内存余量按 max(0, RealMemory - AllocMem - MemSpecLimit) 估算；它不是 Linux MemAvailable。
Slurm 未分配 GPU 数不是实际剩余显存；获配后还要核对设备 UUID、可用显存和 native offer。

选择任意满足模型、存储、CPU/内存/GPU要求的节点，不固定历史服务器。
优先给 Slurm 合格候选集合；入口要求具体节点时再据快照选择。
资源请求按本阶段实测峰值/模型与工作区估计，不照抄 192 GiB、64 GiB 或每 Provider 15 GB。
CPU 准备和 CPU 推理不因全群 GPU 繁忙而等待。

排队时通常每 600 秒复查；用户指定的窗口/频率优先。
一个 owner 管理一个有效实验作业；提交响应不明先查原 job，不重复提交。
其他节点先可用时，关闭尚未执行的旧操作并确认终态后改投；已运行作业不因预测变化重启。
squeue --start / sbatch --test-only 是预测，后者要带真实资源和时长参数。
不杀他人作业、不绕过预约，也不并发运行两份会写同一 Repo/cache 的部署。

## 3. 分离模型准备和模型使用

默认使用当前安装的维护入口，从仓库外也能解析其 native 程序和库：

~~~bash
ndnsf-di cluster check --config deployment.json
ndnsf-di cluster prepare --config prepare.json --timeout <seconds>
ndnsf-di cluster up --config inference.json --timeout <seconds>
ndnsf-di cluster status --config inference.json
ndnsf-di cluster down --config inference.json
~~~

按当前 CLI help/schema 设置预算；Slurm up/prepare 最高 86400 秒，
本机/MiniNDN及 status/down 最高 3600 秒。总预算协调排队、bootstrap、组装、请求、
oracle 和清理；准备时间按材料量与实测速率估计，用真实就绪/提交回执判定完成。

| model_input.mode | 用途与成功边界 |
| --- | --- |
| publish-stored | 单独 prepare 发布模型；PREPARED 后仍要验证 exact root/object 可被目标 Repo 读回 |
| stored | 使用 private handle、同一持久身份与原始 Repo Data |
| source | 请求中准备源模型；以实际 native 分支和提交回执判断是否完成发布，不能从 journal 字段推断 |
| source-cache | 已支持的显式推理模式，以摘要核验的文件缓存替代模型网络获取；不证明 Repo 分发通过 |

prepare 不运行 Provider 推理。journal ready、文件存在或对象总数，都不能证明
当前 handle 对应的精确版本已在本次 Repo 中提交。存储修改先用生产读 API 做跨实例/重启读回。
model/quantization 改变时同步 catalog、Authority source/initializer/profile 和权限范围；
保留原生拒绝检查，不扩大 allowlist 来掩盖错配。

## 4. 存储与身份复用

| 数据 | 放置与复用原则 |
| --- | --- |
| 模型源和 Repo 原包 | 在用户拥有的 `/project` 配额目录中分开存放。Repo 使用 `storage.repo_root` |
| Provider fragment/assembled cache | `storage.cache_root` 指向 `/project` 下的专用路径。按完整 Provider Name 的规范 TLV 身份使用稳定逻辑路径；模型/recipe/保护上下文由 native cache 再区分 |
| private handle、Controller/Authority 状态 | 已核实配额和保留策略的独立持久目录 |
| ORT Session、会话 KV | 进程/授权 lease 内复用；文件命中不等于 Session 命中或 Warm |
| spool、builder、传输副本 | allocation 内已验证的磁盘 scratch，按 actor/boot 隔离；关闭前归档必要证据 |
| 每轮日志和结果 | 独立 operation/run/request 身份；不与可复用模型目录混用 |

df 是整盘容量，配置的 cache max_bytes 是应用上限，两者都不是用户 quota。
官方 [Running A Model](https://github.com/itiger-cluster/itiger-cluster.github.io/wiki/Running-A-Model)
的 2024 页面提及 home 20 GB 和 /project 建议。2026-12-01 项目所有者确认
`/project/tma1/wan271-cuda-308265` 已有 **1 TB** 项目配额（用户提供；`df` 只显示
900 TB 文件系统，`quota -s` 在该挂载上无输出，因此仍需在每次大写入前用实际写入/
配额核对确认）。未核对到限额就标未知；一次有界写入只验证该次写入，不证明整个
模型峰值能容纳。

容量按原件 + Repo 包 + fragment + spool + assembled + 临时图/运行时工作区的同时峰值估计。
来源缓存可在同文件系统使用已核验 hardlink，跨文件系统才做有界复制。
只读输入根与可写 objects/output 分开挂载；不要让 RW 父目录覆盖冻结输入。

### Tiger 的作业私有存储

Tiger 管理员确认，Slurm 把每个计算节点在本次分配中看到的 `/tmp` 绑定到
`/scratch/$SLURM_JOB_ID`，介质是约 15 TB 的 NVMe。不同节点或不同 Slurm job
使用各自的目录。登录节点、工作站和容器内的 `/tmp` 需要分别核对。`/var/tmp`
保留给历史问题的只读诊断。实测 itiger01 的该路径曾与 `SlurmdSpoolDir` 共用
tmpfs，itiger11 的该路径位于约 250 GB 的系统盘。

1. 在每个实际分配节点检查挂载、容量和原子写入。运行支持外部缓存配置的
   Apptainer 工具时，将缓存指到项目目录，临时目录放到当前作业的 `/tmp`。
   `PROJECT_CACHE_ROOT` 由操作者设为已核对配额且本人拥有的 `/project` 子目录。

   ```bash
   findmnt -T /tmp -o TARGET,SOURCE,FSTYPE
   df -B1 /tmp
   job_tmp=$(mktemp -d "/tmp/ndnsf-di-${SLURM_JOB_ID}.XXXXXXXX")
   : "${PROJECT_CACHE_ROOT:?set an owned cache directory under /project}"
   install -d -m 700 "$PROJECT_CACHE_ROOT/apptainer" "$job_tmp/tmp"
   export APPTAINER_CACHEDIR="$PROJECT_CACHE_ROOT/apptainer"
   export APPTAINER_TMPDIR="$job_tmp/tmp"
   export TMPDIR="$job_tmp/tmp"
   ```

2. `storage.scratch_root`、SIF 临时副本、装配 spool、Unix socket、多 GB 的 trace 和
   成片临时目录都用当前 job 的 `/tmp`。多节点可以用相同的配置路径，在各自的 job
   step 创建并验证目录。应用的临时文件由 `--workdir`、显式 `TMPDIR` 或受管路径
   绑定到这块盘，仍须在实际容器内读回确认。
3. `cluster up` 的 owner 和它提交的 Slurm child 具有不同的 `/tmp`。成片在
   Requester 所在节点的 child `/tmp` 完成原子提交。`wan_generation.output_directory`
   指向持久目录时，宿主管理器在同一个 Requester step 等待 C++ 进程成功退出，
   在 `storage.max_bytes` 内复制和读回校验原件，然后发布完整目录及
   `wan_clip_archive` 收据。显式设为 `/tmp` 下的路径时，成片留在该 job，
   需要保留时须在它退出前收集。普通 host owner 在 child 退出后无法读它的 `/tmp`。
   待归档的运行须在提交前验证这个步骤。`--capture-fixture-trace` 只为确需对照的轮次开启。
4. 两侧共享的配置、控制环境、收据以及要跨作业复用的模型或 SIF，存入独立的
   用户 HOME 或 `/project` 目录。`/project/tma1/wan271-cuda-308265` 现有 1 TB
   项目配额。从同一额度为缓存、当前 SIF、catalog 与证据预留空间。每个 job 的装配
   spool、trace 与成片临时目录使用该分配自己的 `/tmp`。提交前按目标位置的实际配额预算完整归档和
   控制回执。多个目录若共用一个配额，分别命名也会相互挤占。先确认同步写入，
   并为最终状态和清理回执留空间。
   共享配额不足时，可把大 SIF 保留在工作站，并设 `platform.sif_source` 为
   `job-tmp`，`platform.sif` 指向计算节点 `/tmp` 下的专用路径。`build_record`、
   release 清单、冻结配置和角色收据仍由共享目录持有。`cluster up` 先校验构建记录，
   计算节点在原有 staging 时限内等实际 SIF。取得本次 child 作业号后，可用
   `srun --jobid=<child> --overlap -N <节点数> -n <节点数> --ntasks-per-node=1 --input=all`
   把同一份 SIF 送到各节点。接收 step 在 `0700` 目录写临时文件，核对摘要后
   原子改名为配置路径。
   镜像加载前仍由同一 staging 入口校验完整字节和 SHA-256。时限须包含传输时间。
5. 对通过脚本创建的节点本地输出根，可调用维护入口校验其路径及 job ID。

   ```bash
   python3 Experiments/TigerCluster/adapters/slurm-apptainer/scripts/require-run-output-root.py \
       --path "$job_tmp" --job-bound
   ```

6. **角色预算重绑入口**：`Experiments/TigerCluster/jobs/wan/rebind-role-budget.sbatch`
   `LAYOUT FROZEN_DIR CACHE_ROOT IMAGE OUT_DIR [WEIGHT_GIB]`。它在计算节点上用冻结
   `pipelines` 的 catalog 与 `/project` 下的 payload 缓存调
   `di-prepare-wan-checkpoint --absolute-roles` 重新生成 `umt5-pp.json`/`dit-pp.json`
   与 `pp-1/pp-50.json`，输出目录可直接作为 `prepare-wan-video-run.py
   --checkpoint-workload` 的候选。用于把按整组件 `initializer_bytes` 虚高的预算
   换成按实测/分片的预算（例如 18 GiB/角色），再验证小卡（32 GiB）能否准入与执行。
   预算不得低于实测峰值；一次通过后仍要完整成片与逐阶段验收。Hybrid 的单组件重绑入口是同目录的
   `rebind-hybrid-dit.sbatch MODE BATCH_DIR CACHE IMAGE OUT_DIR WEIGHT_GIB`（MODE 为 `tp-pp` 或
   `pp-tp`），它只重绑定 DiT 三角色并保留当前 graph 身份。
7. **小卡角色预算按实测峰值核定**（2026-11-29 实测）：320p PP 一步在 RTX 5000 Ada（32,760 MiB）
   上单卡峰值约 12.7–15.8 GiB；把 DiT 三角色从 24 → 10 GiB 权重（总 22 GiB/角色）重绑后，
   3 张 32 GiB 卡完成 Hybrid(tp-pp/pp-tp) 一步，且与 3×H100、与纯 PP 布局的成片
   `max_abs=1`、`gt1=0`。可用 `Experiments/TigerCluster/jobs/wan/rebind-role-budget.sbatch`
   （pp catalog）或项目内同类单组件重绑作业（hybrid catalog）把声明预算降到
   「实测 + ≥4 GiB 余量」；低于实测峰值的预算不得用于正式轮。连续峰值采样用
   `Experiments/TigerCluster/scripts/sample-gpu-memory.sh --jobid <child> --nodes N
   --gpus-per-node K --output <file> --drain <file>`：owner 在 child RUNNING 后启动它，
   收口时创建 drain 文件停止；采样走 child 分配的共享 GRES，不额外申请资源。
8. **清理前先排除活跃作业**。清理任何明确归属的旧路径前，先查
   `squeue -u $USER`（以及正在运行的 owner/child job id），跳过其依赖目录；只删除
   allowlist 内且确认不属于活跃作业的路径。2026-11-29 的清理因未做该检查，误删了
   排队正式轮 `312902` 的 `/var/tmp` 运行时目录，导致其重投前即失效。维护版入口是
   `Experiments/TigerCluster/adapters/slurm-apptainer/scripts/cleanup-run-tmp.sh`。
   `--dry-run` 可列候选。实际删除传入每个已复核的 `--path`，先确认所有者、
   进程和挂载、保留证据及源物料。Slurm 查询失败或活跃作业变化时停止本批。
   `[--root DIR] [--dry-run]`：它只删 allowlist 内的 `wan271-*` 运行目录，跳过镜像/payload cache
   以及任何名称含活跃 `squeue` 作业号的目录。
9. **Wan 5B 独立参考与 oracle 前置**（2026-11-29 实测）：①用
   `Experiments/TigerCluster/scripts/wan-initial-latent.py --seed <seed> --shape 48,7,20,20`
   复现 native 初始 latent（应与归档 `initial_latent_digest` 一致）；②在含官方资产与参考 venv 的节点运行
   `prepare-wan22-video-reference.py --asset-root <assets> --workload <pp-1.json>
   --initial-latent <raw> --initial-receipt <json> --device cuda --output <dir>`
   生成轨迹参考；③oracle 的 `--deployment-state` 模式**只接受带 `requester.test_only` 与
   `test_wan_fixture_trace` 的运行**（即 prepare 时加 `--capture-fixture-trace`），并会用
   `release.json` 的原始 sha256 校验 `state.release_sha256`——因此必须用与构建记录一致的镜像；
   对 312647 镜像该 sha256 为 `bfa93450…`，而旧 311117 为 `becfe3e8…`，不能互换。
10. 节点因 `SlurmdSpoolDir is full` 被 root 自动 `MIXED+DRAIN` 后，`pam_slurm_adopt`
   会拒绝无活动作业的 ssh，也不能提交新作业；需按官方优先级（UofM Wiki → 
   bigblue-FAQ Issues → `hpc-admins@memphis.edu` / TopDesk `https://umhelpdesk.memphis.edu`）
   联系管理员清理 spool 并 resume，恢复后只清理自己 allowlist 内的路径。

2026-11-29 事故：Hybrid 320p 50 步诊断（`312714`，itiger01 单机 3×H100）的输出目录写到了
itiger01 `/var/tmp` 且仍带 `--capture-fixture-trace`，产出 25 GB，打满该 tmpfs 与 slurmd
spool，节点于 00:30 被自动 drain。根因是输出落点选择错误，不是模型或网络失败。

Controller public parameters、配对 master key、根证书/私钥和必要代际/撤销状态要匹配保存。
目录 0700、私有文件 0600，仅相应角色可读，不进 Git。必须验证完整跨进程恢复；
保存证书不证明 ABE 主密钥/公参已恢复，持久身份也不替代当前授权检查。

## 基线（2026-11-30）

- `Experimental` 当前基线为 `bc42d478`（含 Spec 271 合并）。**模型发布路径尚未默认启用 271 的
  manifest 认证与 compact INSERT**，从该基线切出的分支做保护发布仍走旧逐包路径（约 8 MB/s）：
  **不要用该分支的发布耗时/吞吐做结论或验收。**
- 「manifest 认证 + compact INSERT 作为模型发布默认」将由负责人在 `Experimental` 之上单独提交；
  落地后以新 commit 为基线，rebase 后再测。
- 只需 Spec 272 工作、不想带 271 的分支，正确基点是 `a2090369`（272 tip），不是 `bc42d478`。
- 自检：`git merge-base --is-ancestor bc42d478 HEAD`；只保留自己的提交：
  `git rebase --onto <新基线> <旧基点> <分支>`；无自有提交则从目标基线重切。

## 5. 从小模型到目标模型

共享机制修改先完成 focused native 检查和 installed MiniNDN CPU cold/warm。
GPU 目标先核对同一候选的 native SDK/ELF/设备初始化，再完成 0.6B GPU cold/warm、
独立输出/状态 oracle 和自然退出，之后才上昂贵的 27B GPU。
已有结果只在相应源码/runtime/SIF未变时复用；0.6B不替代4B/27B的图、挂载和内存验证。

先做单节点两个 Provider，减少跨节点网络变量；跨节点是独立验收条件。
GPU不可用时按授权继续CPU路径或保留一个GPU排队作业，不改变模型/精度来伪造匹配对照。
CPU与CUDA优先消费同一可兼容的原始图/权重包；实际算子、dtype或runtime不兼容才另立变体。
设备优化 Session/cache 属于 Provider，本地优化不重新发布源模型。

## 6. 一次 allocation 做多组，证据按请求分开

复用现有 Requester turns/conversation groups 和 allocation owner，顺序运行独立会话，
不在每组循环 sbatch。先核对整个 oracle 链的上限：已验证的27B基线为四组/八请求；
Requester单端更高的上限不意味着独立参考也能接受。
现有独立 oracle 如要求主作业 COMPLETED，应正常结束后再提交，不能伪造 scheduler 终态。

比较32/128/256输出时，每组从相同 cold 建立相同 warm context。
例如 cold 输入25/输出32，再追加24，warm起点81；核对实际token和checkpoint，
不能在同一会话依次追加后当作同context比较。固定模型/量化、线程、拓扑和采样条件；
Slurm CPU配额不等于ORT intra-op线程数。

分别记录 allocation/启动、源准备、Session加载与warmup、cold、warm、
prefill/decode/finalize、独立参考和清理。互斥wall分区可相加，嵌套CPU/机制计时另列。
并行ORT累计时间不能直接除以wall当端到端占比，wall减ORT也不是网络时间。
普通性能运行关闭诊断日志，保留结构化统计；故障定位才显式打开 debug/timing。
逐包 `NDNSF_EXACT_DATA_DISPATCH` 明细还要求
`ndn_service_framework.ServiceProvider=TRACE` 和控制计时开关。
阶段统计和签名清单证据的原有日志级别不变；普通 WARN/INFO 不写逐包发送明细。

每次按 run + request/attempt + role + epoch 过滤统计，禁止把追加文件中的旧PP结果当本轮TP结果。
有token事件不等于请求/checkpoint成功；逐token参考、实际设备执行、完整role receipts和清理分别报告。
对象字节、wire字节、物理链路字节、face.put→onData延迟、应用delivery及RTT使用各自边界。

## 7. SSH、失败与收尾

VPN Connected 不证明 SSH可达；TCP22超时不证明账号封禁。
按 DNS/route → TCP → host-key握手 → 认证 → 远端命令分段诊断，保留有限输出，不打印凭据。
用户重连VPN后可立即复查。收到IT故障邮件时保存来源/接收日期，不能推断作业已死；
恢复后先查原 job、退出码和产物。

按照授权的600秒间隔和等待窗口，以单owner、有界命令续查。
一个轮询窗口结束不是实验完成；先查旧进程/作业再从检查点续开，响应不明不重复提交。
本文更新不授权启动SSH轮询、构建或作业。

错误后保留首个失败边界，修消费该输入的最小路径，再重验受影响范围。
区分调度、quota/mount、源码、ABI、模型、网络、oracle和清理；不靠扩大timeout掩盖确定性错误。
Response、leader退出、Slurm COMPLETED 与进程组清理不是同一事实。
down/recovery 绑定原job/node/boot及进程身份；拿不到原节点审计就保持 needs_closeout。

关闭且证据已归档后，按精确路径 allowlist 回收旧SIF、闲置构建/传输副本和过期缓存。
保留最新合格且仍被引用的模型、Repo、私有状态、运行目录与调查子集；检查进程、mount、锁、
symlink和文件身份。不得 blanket rm /var/tmp，也不得修改系统swap来让实验通过。

## 8. 分置工作站经验（本机 CPU UMT5 + Tiger 单卡）

本节记录 2026-12 的 360p 5B 单卡分置实测。分置模式下 Tiger 只承载 CUDA
DiT/VAE Provider；本机承载 Requester 和 CPU UMT5 Provider。

- **启动前**：先核对本机 CPU 内存。真实 360p CPU UMT5 曾测到约 54.7 GiB
  MaxRSS，至少需要约 60 GiB 余量；Tiger 主机内存不是 UMT5 的预算条件。
  本机存储使用 112 GiB 检查额度，UMT5 material、spool 和 sidecar 可能同时
  存在，实测约 90 GiB；必须通过配置的容量检查，不能只看全局 `df`。
- **存储**：持久 cache/Repo/model 放 `/project`；SIF staging、spool、socket
  和临时输出放 job 私有 `/tmp`；Tiger 的 `/var/tmp` 只读，不得写入任务数据。
- **NFD 边**：本机 NFD 经私有 TCP face/SSH 转发连接 Tiger 管理 NFD；工作站
  配置 `nfd.mode=external` 的 socket 必须与本地 runner 实际启动的 socket
  完全一致。路径写错时 `cluster up` 会在 `_start_forwarder` 持续调用
  `nfdc status show`，直到 `DEPLOYMENT_TIMEOUT:STARTING`，且没有 Requester
  进程或明确错误。启动前用 `nfdc status show` 和实际 socket 路径核对。
- **时间与窗口**：本机 UMT5/DiT/VAE material 约 225–248/207–211/24–25 s；
  Requester 启动到首个请求约 950–990 s；冷 DiT 装配可到 1,250–2,200 s。
  子请求超时至少 3,600 s；50 步布局不要使用 90 分钟服务窗，实测安全组合为
  `service_window_seconds=72000`、`wallTime=30:00:00`、`cluster up
  --timeout=86400`，并保持 service < cluster-up timeout。CLI 拒绝超过
  86,400 s 的 timeout。
- **物料**：Slurm Provider 的 material spool 在
  `NDNSF_DI_MATERIAL_SCRATCH_DIR=/tmp`，发布 sidecar 留在 `/project` 同一
  文件系统；一个 PP 角色可同时有约 20 GB spool 和 20 GB sidecar。SIF 通过
  job 私有 `/tmp` 注入并关闭镜像缓存，核对 size/SHA。
- **独立参考**：优先同型号 GPU。H100 参考对 RTX 6000 Ada 原生轮曾出现
  2 个 conditioned 超差；同型号 RTX 参考为 0。记录 native/reference 型号及
  是否同型。参考容器需要 stdin SIF、可写容器 HOME（`--home`，不能用
  `--env HOME`）以及 seed/build-record 和 evidence 的只读 bind；`missing-round-file`
  通常是缺少 bind，不是数值缺张量。
- **显存与布局**：实测 360p TP 一步 H100 峰值约 18.6 GiB，PP 正式轮约
  38.2 GiB；声明的 70 GiB 不等于实际占用，但更换显卡前必须重新规划
  placement。单卡 Hybrid 不是多 GPU TP；测试配置为 CPU UMT5 在 provider-0、
  DiT/VAE 在 provider-1，仅把节点换成 RTX 会得到
  `NATIVE_REQUESTER_FAILED: Wan component placements must share the same
  Provider identities`，不能只换 GPU 类型。
- **验收**：正式判据是 conditioned 轨迹（50 步为 153 检查点），容差
  `2e-4 + 2e-4|ref|`；closed 轨迹失败单独保留。同一 job/boot 绑定两站收据，
  两侧清理均须非强制 `ZERO`。失败按 socket、服务窗、物料装配、请求超时、
  provider 身份、数值阶段记录首个边界。
