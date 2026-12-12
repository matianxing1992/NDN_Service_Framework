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

### 按角色安排资源与轮询

先定实验要回答的问题、角色切分和验收范围，再安排资源。先做无需 GPU 的配置、物料封存和
微型 CPU 检查。进入 GPU 分配后先验证设备、短轮数值和收尾，再按实测安排正式轮。

| 资源 | 用实际配置与观测对账 |
| --- | --- |
| CPU | `nodes[].cpus` 覆盖同时运行的 `actor.resources.cpus`。受管 Slurm NFD 每节点另占 1 CPU，给重叠的控制步骤和正常收尾留出余量。ORT 等后端的线程数单独记录。 |
| 主机内存 | `platform.slurm.memory` 是每节点请求。按同一时间窗口核算多个进程、冷加载、解包及 spool 驻留的总压力。用作业内峰值取样和调度收据复核，单个 step 的 MaxRSS 不能代表节点峰值。工作站的 RAM 与磁盘单独预算。 |
| GPU | Slurm 的 `platform.slurm.gpu` 声明每节点所需设备类型和数量。节点声明 `allocated:N` 槽，Provider 只认领其节点上的槽。以实际 step 的 UUID、可用显存、原生 offer 和角色权重、临时区、运行峰值决定是否可行。单卡运行多个本地切分角色与跨 GPU 布局分别记录。 |
| 分工 | CPU 准备或参考单独提交 CPU 作业。同节点 CPU Provider 留空设备集合。Wan 生成器的显式 `provider_slots` 可表达节点和 GPU 槽位，`-1` 表示该节点上的 CPU Provider。工作站分置配置使用外部角色，Tiger 配置只列需要由分配管理的 CUDA 槽位。 |

每次轮询保留时间、owner 与 child 作业号、PENDING 原因、节点状态和预约。可对已知 child
查 `sacct -j "$CHILD_JOB_ID" --format=JobID,State,ExitCode,Elapsed,MaxRSS,AllocTRES`。
排队时把 owner 和 child 一起计入 association 作业配额。目标节点忙而同类节点可用时，
确认旧 child 尚未启动并按原 owner 关闭，再提交等价配置。遇到 `AssocMaxJobsLimit`，
先对账已被替代的自有 owner/child。全群暂缺适合的 GPU 时，可先完成已授权的 CPU 准备，
或用已验证能放进现有设备的短轮回答另一个已明确的问题。
更换 GPU 型号、分工、切分或输入规模时重新生成配置，重新核对准入与 oracle，
并单独记录候选。已有运行保持原 owner。暂时缺少 accounting 时按授权窗口有界补查，
同时保存已收到的原生与节点收尾回执。

### NFD 就绪、路由与跨站协作

1. 在实际 child job 的每个节点核对冻结配置中的节点、可供同伴访问的非回环 IPv4、
   端口和短 Unix socket。替换节点后重新冻结主机、地址、路由和角色映射。
   NFD 目录使用 job-local 私有盘，与凭据、Repo 和业务输出分开。Schema 能检查重复的声明，
   实际监听冲突仍要在目标 host 用 `ss -ltnp` 和 `ss -lunp` 核对。当前受管 NFD 在同端口
   启用 IPv4 TCP 和 UDP，`nodes[].nfd.address` 用于对端路由和边缘匹配。两个作业即使各有
   私有 `/tmp`，同一物理 host 的监听端口仍可能冲突。优先选站点允许、当前空闲且避开
   实际临时端口范围的端口。确立所有权后才处理旧 socket。
2. `SOCKET_BOUND` 只证明受管进程已创建 socket。把 `NFD_SOCKET` 设为该节点的绝对路径，
   用同一发行版执行 `NDN_CLIENT_TRANSPORT="unix://$NFD_SOCKET" nfdc status show`。受管节点的 Ops
   按配置安装内部 UDP face 和路由，再读回 group multicast、face ID 与确切 prefix 的
   nexthop，得到 `MANAGEMENT_VERIFIED` 后才启动服务。工作站 external NFD 先用其
   实际配置单独准备并检查。Ops 对 external forwarder 只读管理状态。
3. 分置时冻结工作站和 Tiger 两份配置，统一模型及角色契约、服务名称、组前缀和信任输入。
   工作站用原生 Requester，也可放本地 CPU Provider。Tiger 管理其 Controller、
   Authority、NFD 与指定 Provider；两端各持自身私钥。用本次 EDGE 的 job、boot、
   配置与 release 摘要核对分配地址和端口，再保持授权的私有 TCP 隧道到整轮结束。
   SSH 本地转发绑定工作站回环地址。`requester_edge.peer_ipv4` 对应 Tiger NFD
   观察到的 TCP 源地址，例如经登录节点转发时对应实际转发端的地址。
   读取实际建立的数字 face ID，用有界等待核对 RIB。验证 group、双方实际角色和
   证书取件需要的前缀及双向小流量，等归属本次 child 的服务窗口就绪后才发正式请求。
   EDGE 初始收据只描述连接端点，服务窗口描述已通过路由检查并启动的服务。
4. 提交前把排队、初始化、服务窗口和正常排空计入 owner 超时。child wall time 覆盖
   分配内准备、服务和清理。顺序复用窗口时先核对各组所需的 Provider 能力、准入范围和
   可隔离的状态，上一组完全收尾后才提交下一组。连接、角色范围或剩余预算不满足时，
   结束该窗口并保留收据，按新配置另开分配。

维护入口是安装版 `cluster`，`configure-allocation-routes.sh --deployment` 也走同一
Ops owner。旧 `--process-map`、集成基线和网络探针的通过仅限其历史路径，不能覆盖当前
回读与应用交付。当前 `resolve-requester-edge.py` 与 `allocation.py` 的原始
`requester-edge.json` 有契约差异。脚本期待 `schema` 和顶层配置摘要，而实际 EDGE
无该 schema，公开 `cluster up/status` 的配置摘要在 `job_reference`。出现该拒绝时保留
原始收据和冻结配置，按上述 job/boot/摘要与端点核对。缺少 RIB 或原生收据仍停在该边界。
排查没有 NFD 日志的节点时核对实际进程的日志级别。登录 shell 设置
`NDNSF_NFD_DEBUG` 不会自动经过 Slurm 的隔离环境传给计算步骤。

## 3. 分离模型准备和模型使用

TigerCluster 功能和性能实验默认使用 `source-cache`，复用 `/project` 中按冻结模型摘要绑定的
缓存。显式要求验收 Repo 发布、冷取材、跨进程回读或重启恢复时，才使用
`publish-stored` 和 `stored`。提交资源申请前确认缓存齐全、身份匹配且目标作业能读取；
发现缺项先修复缓存再审查。缓存实验继续运行原生请求、授权、角色装配和结果校验。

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

GGUF 预置权重使用 `DEEPSEEK_V41_GGUF` catalog 的原生 source 路径。按模型配方封存物料，
将各 Provider 的角色和预置分片目录写入部署配置，逐段检查后运行。[1017 GGUF 部署配方](../../recipes/deepseek-v41-flash-1017-gguf.md#provider-pipeline-material-configuration)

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

本项目在 iTiger 的 `/project/$USER` 下的可复用缓存合计上限 **1 TB**。部署前核对实际额度、余额及并存的文件峰值。作业临时空间使用下文的 `/tmp`。

`df` 报告文件系统容量，`cache.max_bytes` 一类配置限制应用本身的用量。账号或项目剩余配额按管理员或存储服务的报告记录。一次有界写入只验证该次写入。2024 年文档对 home 目录与 `/project` 的建议见 [Running A Model](https://github.com/itiger-cluster/itiger-cluster.github.io/wiki/Running-A-Model)。

容量按原件 + Repo 包 + fragment + spool + assembled + 临时图/运行时工作区的同时峰值估计。
来源缓存可在同文件系统使用已核验 hardlink，跨文件系统才做有界复制。
只读输入根与可写 objects/output 分开挂载；不要让 RW 父目录覆盖冻结输入。

### Tiger 的作业私有存储

管理员确认计算作业内的 `/tmp` 绑定到该节点的 `/scratch/$SLURM_JOB_ID`，后端是约
15 TB 的 NVMe。受影响节点的 `/var/tmp` 位于约 250 GB 的系统盘，管理员报告 NDNSF
相关文件约占当时所见用量的 90%。以每个 allocation 的挂载和剩余空间实测为准。
`/var/tmp` 仅供只读盘点。镜像 staging、容器临时文件、每节点 spool、临时缓存和中间结果
放在实际作业内私有的 `/tmp` 目录。模型、原始 Repo Data、已验证 SIF、控制配置和需跨作业
保留的结果存放在项目拥有的 `/project/$USER/ndnsf-di/` 目录下。

可复用 Apptainer 缓存用 `APPTAINER_CACHEDIR` 指向项目下的独立目录。仅运行现有 SIF 时关闭 Apptainer 缓存，解包目录由 `APPTAINER_TMPDIR` 指定，
主机 `TMPDIR` 同样指向作业 scratch。`--containall` 配合位于该作业内的 `--workdir`，把
容器自身的临时目录落到受控磁盘。`container.py` 在真正执行的节点为 Apptainer 和 trust
probe 设置这些路径，SIF staging 继续校验原始 digest。同一节点后续作业从已验证的项目
副本重新 staging。 [Apptainer 1.5 构建环境](https://apptainer.org/docs/user/1.5/build_env.html) [Apptainer exec](https://apptainer.org/docs/user/1.5/cli/apptainer_exec.html)

原生大对象路径把 `libc tmpfile()` 使用的容器临时目录和 bulk spool 一并计入
`storage.scratch_root` 的磁盘预算。提交此类 Tiger 作业时，将该根指向实际执行作业的
私有 `/tmp`，在该节点记录挂载和容量。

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

   默认只接受 `/tmp/ndnsf-di-*` 与 `/project/` 前缀；`/var/tmp`、`/home`、`/dev/shm`
   和相对路径一律以 `RUN_OUTPUT_ROOT_POLICY_INVALID` 拒绝，需要额外根时显式传
   `--allow <prefix>`。`--job-bound` 还要求路径内含当前 `SLURM_JOB_ID`。
2. 在 child allocation 内逐节点检查 `/tmp` 是否为单独挂载、实际 scratch 的挂载来源、
   `df -B1` 和有界写入，再启动 pull、build 或 exec。批处理的 `preflight-compute.sh`
   把这些信息写入 `scratch-filesystem.txt`。GPU 探针也会核对容器内 `/tmp` 和 `/var/tmp`
   能读到 job-local workdir 中的标记。计算解包后的 rootfs、缓存、spool 和输出的同时峰值。
   最终 SIF 和可重用的大输入放在已核实配额的项目目录，以既有 hash/manifest 绑定重用。
3. 诊断脚本不要默认开启 `--capture-fixture-trace`；它会按轨迹产生数十 GB 输出。
4. 提交前按已有任务记录核对节点介质；itiger01 的 `/var/tmp` 是 tmpfs 这一事实早已记录，
   新脚本仍按旧模板写入即属于可避免的运维错误。
5. **跨作业/跨节点可见性**：`container.py` 会把 `output_directory` 的父目录与
   `storage.actor_log_root` 显式以 `:rw` 绑定进容器，容器本身能写它们；真正的问题是
   Tiger 的 `/tmp` 按 **Slurm 作业**隔离：`cluster up` 的 owner（Job A）提交的分配是
   独立作业（Job B），Job B 写入自身 `/tmp` 后随退出销毁，Job A 看不到。因此：
   - 控制配置、`storage.actor_log_root` 和多节点 `--control-python` venv 使用 `/project`
     下互不相交的目录。各计算节点从 child job 内创建自己的 `/tmp` scratch 和 socket，
     按 actor/boot 隔离。相同路径的内容属于各自节点和作业。
   - `output_directory` 由原生进程提交到它的父目录。使用 `/project` 时先在该镜像和节点上
     证明目录创建、同目录 rename 与读回。若 NFS 无法满足这一合同，由同一个 child job 在
     requester 节点的 `/tmp` 完成原生提交并把已完成的输出复制到 `/project` 后再退出。
     此路线应在提交前具备 allocation 内归档步骤，并验收 retained 路径及其摘要，避免让
     allocation 退出后再从 owner 的 `/tmp` 查找结果。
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
8. **清理前先排除活跃作业**。Slurm 回收本作业的临时根。手工清理前查 `squeue -u $USER`
   和 owner/child 所用路径，保留在途作业及其输入。维护版入口是
   `Experiments/TigerCluster/adapters/slurm-apptainer/scripts/cleanup-run-tmp.sh`
   `[--root DIR] [--dry-run]`，默认在 `/tmp` 检查当前用户拥有且符合 allowlist 的
   `wan271-*` 运行目录。`/var/tmp` 只接受 `--dry-run`，查询作业失败直接停止。
9. **Wan 5B 独立参考与 oracle 前置**（2026-11-29 实测）：①用
   `Experiments/TigerCluster/scripts/wan-initial-latent.py --seed <seed> --shape 48,7,20,20`
   复现 native 初始 latent（应与归档 `initial_latent_digest` 一致）；②在含官方资产与参考 venv 的节点运行
   `prepare-wan22-video-reference.py --asset-root <assets> --workload <pp-1.json>
   --initial-latent <raw> --initial-receipt <json> --device cuda --output <dir>`
   生成轨迹参考；③oracle 的 `--deployment-state` 模式**只接受带 `requester.test_only` 与
   `test_wan_fixture_trace` 的运行**（即 prepare 时加 `--capture-fixture-trace`），并会用
   `release.json` 的原始 sha256 校验 `state.release_sha256`——因此必须用与构建记录一致的镜像；
   对 312647 镜像该 sha256 为 `bfa93450…`，而旧 311117 为 `becfe3e8…`，不能互换。
   该开关同时为 Slurm CUDA Provider 开启逐请求 ORT profiling。归档器从本轮 boot 下的
   `actors/<provider>/runtime/<deployment>/` 读取该 Provider 的 profile。
   Requester 在工作站时，归档需指定 Provider 节点可写的 `--output-root`，复验使用同一路径。
   本地 Provider 停止后，归档器会收尾。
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
从实际节点收集终态。后续恢复取得 `ZERO` 时保留原业务结果。工作站的 external 角色
仍由工作站 owner 检查和停止。

关闭且证据已归档后，按精确路径 allowlist 回收旧SIF、闲置构建/传输副本和过期缓存。
保留最新合格且仍被引用的模型、Repo、私有状态、运行目录与调查子集；检查进程、mount、锁、
symlink和文件身份。不得 blanket rm /var/tmp，也不得修改系统swap来让实验通过。

## 8. 本地与 Tiger 的方案选择（T52 经验）

先按真实资源选择执行位置，再谈实验方案：

- 本地 CPU/MiniNDN 适合 toy、0.6B/4B、索引/渲染/小夹具；**只有在本地
  RAM/磁盘能容纳完整工作集时才在本机跑对应规模**。不能因为模型放在
  `/project` 就默认本机能跑全量。
- 本次 1017 全量的输入是 248,834,257,920 B；T52 独立 CPU 参考实测峰值
  RSS 约 135 GB，单节点 staging 分别为 189.9 GB 和 138.2 GB。双 RTX 6000 /
  RTX 5000 全量布局要求两个非 DRAIN 节点各一张 GPU、每节点 64 GiB 主机内存。
- 本地优先做确定性、无 GPU 的检查；全量 staging、CUDA 数值和跨节点 PP 放到
  Tiger。不要为省 Tiger 时间把全量工作塞进本机内存。
- 本机能跑通 render、索引、小模型或 CPU 逻辑，不等于全量候选通过；反之，
  Tiger 的真实 allocation 也不能替代本地快速失败检查。

T52 重试时确认的工程边界：

- `ReqNodeNotAvail`/`UnavailableNodes` 先查 `sinfo`、`scontrol show node`
  和目标节点是否 DRAIN；换 pending 节点或等维护状态解除，不要重复提交同一资源请求。
- 大 SIF（本次约 4.7 GB）首次 `apptainer exec` 可能超过 30–60 秒；镜像 manifest
  读取、`ndnsec` 初始化和资格检查必须使用显式较大、但仍有界的超时。不要用
  放宽全部 timeout 掩盖确定性错误。
- 源码 seal 的 workspace 归档必须保留原布局中的 **symlink 目标重复路径**
  （例如 `packaging/ndnsf-di-container/jobs/...` 与
  `Experiments/TigerCluster/jobs/...` 同时存在），不能只打 `git archive`
  的普通文件。
- GGML CUDA base 的构建记录在
  `.../retry-ownership/base/build-record.json`，不是
  `base-recovery-record.json`；用错目录会在构建前直接失败。
- 同一个 deployment 处于 active/unknown 时不能直接 `cluster up`；先按原
  deployment 执行 `cluster down` 并确认终态，再启动新 boot。
- `sacct` 的持久连接超时会把作业标成失败/UNKNOWN；这是监控边界，不一定是
  推理失败。保留首个实际失败点，同时用 `squeue`/节点审计确认真实终态。
- overlay、热替换库、包装 `apptainer` 只可作为诊断，不能作为 T52 候选；
  正式结果必须来自 source-sealed SIF、重建的 installed input 和新 render。
- 全量首轮已观测到 layer-0 routed weights 约 3.2e-4 的差异；修复后仍需
  重建 SIF 并重新运行 oracle，不能复用旧 SIF 的结果。
