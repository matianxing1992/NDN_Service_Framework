# Feature Specification: Persistent MiniNDN Qwen Partition Sweep

**Created**: 2026-12-01

**Status**: Draft

**Source baseline**: GitHub `Experimental` at `bc8d4fa1c250e7969149defc5a377ce329cfe6f2`

**Input**: 在本机用 CPU、MiniNDN 和 Qwen3-0.6B INT4 补齐切分实验。一次启动网络及 Provider，由 Requester 连续提交不同切分的请求，比较延迟、流量和资源取舍。

## Motivation

建议补做。现有周报的 GPU 对比和本地 Hybrid 数据使用不同的模型、拓扑、计时边界和流量定义。固定一个小模型、同一套请求和同一测量口径，可以回答按层切、按张量切和混合切分各自在哪里等待、每轮多传多少数据，以及带宽、时延、丢包或输入输出长度改变时，差异会如何变化。本地结果限定在共享 CPU 宿主上的受控 MiniNDN 条件。GPU 结果继续作为独立实验。

原则上可行。Provider 的进程、身份和网络位置可以保持不变，每次请求的 native catalog、角色范围和固定放置由 Requester 指定，并通过真实 ACK 和 Selection 生效。当前部署入口在有限 Requester 退出后就结束 MiniNDN，因此需要让同一个部署 owner 顺序运行一组 Requester 配置。首轮小规模验证要证明同一组 Provider 能接纳种子矩阵中的布局，且旧请求结束后能干净地接下一条。

## User Scenarios & Testing

### User Story 1 - Run the suite from one boot (Priority: P1)

实验人员给出一份矩阵，启动一个 MiniNDN 实例和固定的三个 Provider。每个案例在同一 Requester 节点串行执行，可选择其中一个、两个或三个 Provider。

1. **Given** 三个 Provider 已经就绪，**When** Requester 依次提交单 Provider、PP、TP、Hybrid、再回到 PP 的短请求，**Then** 实际布局符合各自配置，Provider 的 PID、启动 epoch、身份及 NFD 保持一致。
2. **Given** 某请求失败或达到截止时间，**When** 编排器回收该请求，**Then** 保留首个失败原因，按已验证的终态判断是否可接下一条，并在结束时回收本批资源。

### User Story 2 - Compare traffic and latency with matched inputs (Priority: P1)

研究人员可以从相同模型和输入下的原始数据回答三类问题。切法不同造成多少流量及延迟差异，网络变差时每种切法的耗时变化多大，输入或输出变长时开销落在何处。

1. **Given** 一份冻结矩阵，**When** 运行完整批次，**Then** 每个计划样本都有实际配置、请求结果、独立 token oracle、计时及流量口径，并记录有效、失败和未运行数量。
2. **Given** 单 Provider、PP、TP、Hybrid 的实测样本，**When** 汇总比较，**Then** 可按同一网络、请求阶段和流量层级横向比较，也可评估相同 Provider 数的布局。

### Edge Cases

- 固定角色缺少合格 ACK、切分超出 GQA/INT4 合法边界、对错节点或错误接口施加网络整形，都必须定位到首次失败的边界。
- 前一请求还有在途工作、检查点不匹配、权重缓存未达到预定状态时，保留证据并按真实状态判定该样本。
- Provider、NFD 或拓扑改变即中止该 boot 的同进程批次。续跑使用新的 boot 标识并重新检查前置条件。

## Requirements

### Functional Requirements

- **FR-001 — Persistent deployment**. 一次 MiniNDN 启动覆盖计划批次。拓扑、NFD、Provider 身份、进程、CPU 配置和信任关系保持固定。Requester 串行发起请求，并逐案检查角色分配和生命周期。
- **FR-002 — Comparable partitions**. 覆盖单 Provider、不同层切点的 PP、不同 rank 权重的 TP，以及两个 stage 顺序的 Hybrid。用相同的三 Provider 资源另比较 PP、TP、Hybrid。具体布局及原生接纳验收见 [plan.md](plan.md#experiment-matrix)。
- **FR-003 — Comparable network and requests**. 在固定布局上分别改变带宽、单向延迟、丢包，以及固定网络下的输入长度和生成长度。每个对照带有明确基准、实际生效值和重复次数。
- **FR-004 — Correctness and cache state**. 每个正式请求使用真实授权、放置和执行路径。每一轮的完整输出 token 与独立的原始模型参考结果一致。区分模型材料/ORT session 是否驻留和 KV 是否继承。
- **FR-005 — Request evidence**. 逐请求记录从提交到首 token、最后 token 和业务终态的时间，记录依赖对象与 Data 字节、链路流量、CPU、内存、缓存状态、失败和清理。按相同定义汇总全部布局。
- **FR-006 — Bounded and reproducible run**. 使用同一安装候选、可验证的模型输入和受限目录、缓存、日志及执行预算。保留矩阵顺序、失败样本和收尾证据，输出可由记录重算的表和图。

### Key Entities

- **Campaign**：固定的部署、安装候选、模型、布局与网络矩阵。
- **Boot**：一次 MiniNDN 启动获得的网络及常驻进程身份。
- **Sample**：一个布局、网络和输入配置下的一对关联请求及其证据。
- **Layout**：精确层区间、各 stage 的 TP degree、实际 rank 切片和角色到 Provider 的映射。

## Success Criteria

- **SC-001**. 小型切换实验及正式批次均能用真实请求、选择证据和进程标识证明固定 Provider 复用。其间每个样本有唯一请求与会话标识，只有同一会话的后续轮次继承 KV。
- **SC-002**. [矩阵](plan.md#experiment-matrix)的每个规定单元都达到计划有效重复数；缺失或失败保留在结果中，正式比较在完整性不足时标明范围。
- **SC-003**. 同一结果可从逐请求记录重新计算，给出耗时、流量和资源的对照，区分实测、派生和缺失指标。至少可解释差异来自哪里等待或传输了什么。没有直接观测就保留为机制解释。
- **SC-004**. 正常完成、取消和单案失败都留下结果及清理回执。批次退出后，没有本批残留的工作进程、MiniNDN 网络或挂载。
