---
name: speckit-code-design
description: Write, revise, and execute source-grounded specs, plans, and tasks. Trace production call chains and verify implementation and experiments against the design.
---

# Spec Kit Code Design

## Repository Context

在目标仓库工作目录运行 `git rev-parse --show-toplevel` 确定 repo root。
仓库文件路径从该 root 解析。本技能的说明、模板参考和自带脚本以本技能目录为根解析，
复制和安装时一同交付。设计与审计使用随包的规则，能直接核查目标仓库的生产链路。
目标仓库的源码、Spec、模板和测试仍由目标项目提供。仓库特有的入口同步或正式验收按
该项目的设施执行，安装技能时一并核对随包链接和脚本是否齐全。
可直接用本技能撰写、修订并执行 Spec。规则和模板参考均随技能分发，启动无需生成式
Spec Kit 入口、个人安装或仓库外说明。按目标仓库现有规则工作。读取用户指定的 Spec、
plan、tasks 和相关源码。项目有活动 feature 指针或额外设计约束时一并核对。

## Context Pointer Updates

使用 `speckit-agent-context-update` 时，只维护 `AGENTS.md` 或其他 coding-agent context
文件中的托管 Spec Kit plan 指针；它是运维同步，不是 feature artifact、逻辑批次、产品实现
或资格验收。托管区只保留指针和必要的上下文说明，不复制任务状态、审查发现、构建输出、
秘密或产品结论。更新后检查恰好一对 start/end marker、指针是否指向活动 feature 的
`plan.md`，并运行 `git diff --check` 与
`python3 skills/speckit-code-design/scripts/verify-spec-kit-sync.py --require-entrypoints`。
若活动 feature 或 plan 指针变化，先刷新 Context Mode authority index，再运行 project 和
active health checks；这些检查只证明指针/工作流一致性，不能产生 `STATIC_PASS`、
`BUILD_PASS` 或 `DONE`。

## Outcome

让接手者知道改什么、为什么、怎么改、如何调用、怎样验收。设计覆盖受影响的接口、职责、重要字段与状态；不预写普通局部变量或每行实现。

## Core Goal And Necessary Work

先从当前用户决定确定一个核心成果、完成边界和必要验收，再检查 Spec 自身是否偏离；
FR/SC 或任务中已经写入某项工作，并不自动证明它必要。审计同时检查逻辑完整性、步骤
与依赖是否可执行，以及哪些工作不该做；不能只补缺项而使 Spec 持续膨胀。
按 [review-gate.md](references/review-gate.md#core-goal-and-necessity-review) 做反事实必要性
检查，在同一审查中给出保留、复用、合并、删除或移出本 Spec 的建议及最小剩余路径。
必要的安全、兼容、生命周期、独立验证和真实阻塞前置属于核心成果的支撑，不能为了
精简而删除；用户已批准的行为不能擅自缩减。审计默认不修改受审 Spec 或产品代码。

## Scope

遵守用户当前授权。仅设计或审查时不启动实现、构建或实验；不自动回填旧 Spec。
先读仓库指令、constitution、活动 feature、现有设计和相关架构证据。
代码设计章节允许必要实现细节，但用户成果与可观察验收仍是依据。
本 skill 是所有 Spec Kit 入口的共同规则来源；新 Spec 使用的需求、计划、任务和
审查 skill 必须引用同一套 references，不在单个命令中另建批次或测试状态定义。

## Single Source Of Truth

| Artifact | Responsibility |
| --- | --- |
| spec.md | 目标、范围、FR/SC、关键决策和设计索引 |
| contracts / data-model.md | 接口、状态、调用关系和约束的唯一详细定义 |
| plan.md | 阶段、依赖、迁移、环境与验证顺序 |
| tasks.md | 连贯工作单元、依赖、契约引用和当前进度 |
| evidence | 实际命令、结果与必要日志链接；短记录可直接放 tasks.md |

同一规则定义一次，其余文档引用。不要把契约、审查表和验收清单逐任务复制。

实现任务默认必须落到产品代码变更，或对具名生产 C++ target 的行为验证；NDNSF 原生行为断言
必须由 C++ fixture/oracle 执行。仅改说明、API 清单、PDF、任务追踪或 evidence 不算实现任务。
只有接口、可观察行为或安全契约发生变化时，才同步对应契约/设计文档，并把同步放进同一实现任务；
不要把同一行为拆成代码任务和文档任务。真正阻塞实现的未决契约，应作为所属实现任务中的有界源码核查，
而不是先堆一轮通用文档交付。详见 [work-unit-contract](references/work-unit-contract.md#code-first-tasks-and-contract-docs)
和 [review-gate](references/review-gate.md)。

在已有实现任务中（理解真实调用链后、结束该任务审查前）加入一次 `ponytail` 最小化检查：按需存在、复用仓库能力、标准库、原生能力、已安装依赖、最小可维护实现的顺序审视代码。它是同一任务的检查项，不另建 task、报告或 gate；不能以少写代码为由缩小已授权行为或削减 C++ 验证、安全和生命周期要求。细则见[work-unit-contract](references/work-unit-contract.md#minimality-pass)。

## Design Before Coding

1. 核对当前源码、调用方、构建入口和旧实现。区分 existing、planned 与未知事实。
   按 [Call-Chain Design Review](references/review-gate.md#call-chain-design-review)
   从具体业务入口沿真实调用、数据/状态传递、异步/消息边追到结果消费与失败收尾；
   逐跳说明关键机制，先建立现状链，再定位目标改动，不以类/API 清单代替设计。
   对跨组件或状态相关设计，在现有FLOW中按该参考的
   [Concrete Walkthrough](references/review-gate.md#concrete-walkthrough)携带具体输入、
   身份和状态手推一次主链及影响设计的分支。写spec时用它核对目标/边界，写plan和
   修订设计时落到源码与契约；不把全部实现细节复制进需求文档，不为小局部改动造流程表。
2. 明确成果、架构所有权、兼容/退出路径；优先复用共享 API。
3. 在写 plan 或审计修订设计时，按 [symbol-contract.md](references/symbol-contract.md)
   从已证实的 FLOW 编制受影响类、方法和字段的增改删移/复用清单。在同一契约里写
   前后签名、实际调用边、关键分支、状态与失败收尾。生成 tasks 前必须完成
   [Class-Level Design Review](references/review-gate.md#class-level-design-review)，
   检查每项类级改动的必要性和任务归属。需求文档引用契约，纯局部编码细节由实现者决定。
4. 用 [design-template.md](references/design-template.md) 按需要组织设计；不适用的章节省略。
5. 用 [work-unit-contract.md](references/work-unit-contract.md) 拆成可独立审阅和验证的工作单元。
   明确真实入口、可观察结果、独立判据和必要负例，不以测试数量代替行为。
   将手推断点归入已有行为owner；检查每项验收所需能力在该任务或其前置内产生，
   局部检查与后续端到端资格分开，不让前置任务依赖尚未实现的后续闭环。
   对重构和相关测试、实验修正，按 [Batch Allocation Decision](references/batch-quality-gates.md#batch-allocation-decision)
   在 plan 写清逻辑批次与共同验收出口，在 tasks 把必须共同落地的改动写成一个任务的有序步骤。
   有独立验收的既有任务可复用同批构建，分别保留 ID、判据与结果。
6. 用 [review-gate.md](references/review-gate.md) 检查设计是否可实施。
   未知项只阻塞受影响范围，不能以文档结构检查 PASS 宣称整个设计就绪。
   若计划包含 TigerCluster 实验，在原任务写明实际启动链、配置与脚本来源，以及
   [提交前的静态审查](references/experiment-static-review-loop.md#tigercluster-pre-launch-review)。
   按同一任务的证据记录检查结论，不额外拆审查任务。

## Implementation And Validation

每项实现任务必须有 **Design binding**：精确链接到类/文件增改删清单、前后函数签名、重要字段owner、
关键流程/失败收尾和独立判据，并写设计状态；详见[work-unit-contract](references/work-unit-contract.md#design-binding-before-coding)。
API总表或“提取/接入/实现某类”不能代替内部实现设计。生成tasks时双向核对；开始编码前核对最新源码，
缺契约的受影响范围保持DRAFT/BLOCK并先补设计。无需为不影响职责/接口/状态/安全的LOCAL_DETAIL另行审批。

所有执行者必须使用 [task progress registry](references/task-progress.md)：
tasks.md 顶部必须用逐执行单元的 `Execution Progress` 表完整登记每个 T ID（及必要的稳定子任务 ID）、
依赖、状态、证据和剩余项；批次进度表只能补充批次出口，不能替代逐单元 registry。每个工作单元结束后同步。
此规则不取决于模型或 bounded-executor 模式；详细卡片与当前进度分工明确。
`Updated`按[Progress Timestamp](references/task-progress.md#progress-timestamp)使用`YYYY-MM-DD HH:mm ±HH:MM`；只刷新实际变化行，新checkpoint同样精确到分钟。历史未知时刻不补造。

通过已安装的 Spec Kit 命令创建或更新 feature 时，先从仓库根运行
`python3 skills/speckit-code-design/scripts/verify-spec-kit-sync.py --require-entrypoints`
检查版本化模板和本机入口副本；若要验证个人安装副本，再加
`--require-personal`。检查失败时必须先修复同步或在证据中登记明确的 workflow
`gap`，不能继续生成 `STATIC_PASS` 或 `DONE`。该检查只验证技能/模板同步，不构成
产品实现、编译、运行或资格证据。直接使用本技能时按随包参考编写和执行任务，
无需生成或检查本机 Spec Kit 命令副本。

用户要求 Spark 或有限范围执行时，应用 [bounded executor](references/bounded-executor.md)：
设计者冻结决策，按行为提供定向阅读/精确写入范围/检查命令，执行者一次完成一张就绪卡。
已有上层任务与正式验收保持；执行卡不自动表示设计已就绪。

执行规则见 [pre-test-static-review.md](references/pre-test-static-review.md)。
真实运行、MiniNDN、模型和资格实验按
[experiment-static-review-loop.md](references/experiment-static-review-loop.md) 审查初轮和重试。
所有 TigerCluster 实验在提交或开始前必须完成该参考的静态审查，修复并复审已发现的问题。
每个可独立审阅的批次成员完成后应用只读 review-agent profile 静态门。同一任务内必须共同
落地的改动按内部顺序完成后审阅。按该参考的 Dependency-Scoped Dispatch：依赖该成员的
工作等待静态确认；无依赖、文件边界清晰且自身前置已满足的任务可在异步审查期间继续。
单主会话使用编码主代理和只读审查子代理，审查固定快照。整批成员静态通过并完成组合审查后，
按所需构建配置集中构建与测试。批次测试未完成保持 PARTIAL；集成与真实实验沿用既定验证阶段。
Static review PASS != Behavior PASS。

批次覆盖、稳定出口、漏检分类和构建测量统一遵循
[batch-quality-gates.md](references/batch-quality-gates.md)。该参考由所有 Spec Kit
写作、分析、审计和执行技能引用；不要在单个 Spec 或模型专用表中另建一套规则。
运行时风险还必须按该 reference 选择 `asan-ubsan`、`tsan`、`parser-fuzz` 或有理由的
`none`，并登记可观察的不变量；动态分析只补充 C++ 行为测试，不把工具无报告当成协议
或资格通过。动态验证按批次建立一张 `Dynamic gate card`，冻结参数边界、C++ selector、
业务不变量、重复/预算、toolchain/source identity 与输出路径；不把动态步骤拆成每个小
任务的重复构建。外部依赖的 sanitizer ABI 报告必须保留未抑制日志并保持 `DYNAMIC_FAIL`/
`PARTIAL`，不能用 `ASAN_OPTIONS` 等抑制直接升级为 `DYNAMIC_PASS`。
卡片还必须提供有界 `Dynamic Parameter Matrix`，按行为等价类覆盖正常值、关键边界、
故意非法值和生命周期/并发顺序变化，并将每行绑定到生产 C++ fixture/oracle 的预期结果。
动态工具负责发现内存、线程、未定义行为或解析崩溃；参数是否满足协议/模型语义由 C++
断言负责。等价类和 case 数在批次级冻结，未覆盖边界转交 qualification row，不把每个
参数拆成新的执行任务。

动态分析采用四步最小循环，避免把参数检查变成行政任务：

1. **Freeze**：批次达到稳定出口后，先完成静态五 lane 覆盖和组合审查；在同一份 evidence
   中冻结一张 `Dynamic gate card`，写清风险、profile、C++ selector、工具链/源码身份、
   输出目录和预算。
2. **Sample**：把参数按行为/风险等价类压缩成少量 `nominal`、关键边界、故意非法和
   生命周期/并发顺序用例；同一批只共享一张矩阵，不为每个字段或继承行重新建任务。
3. **Run**：在独立 sanitizer 或 fuzz 构建中运行具名 C++ selector，重复次数和超时按卡片
   执行；C++ oracle 判定业务结果，动态工具只报告内存、线程、未定义行为或解析崩溃。
4. **Classify**：将每个 case 标为 `DYNAMIC_PASS`、`DYNAMIC_FAIL` 或 `NOT_RUN`，保留首个
   失败边界。未覆盖或失败的 case 进入下一批/qualification row；动态通过不能单独把任务
   标成 `DONE`，重复原命令也不能关闭漏检。

这四步是批次门，不是新增的任务层级。若某个 batch 没有稳定出口或没有可执行的 C++
selector，停止动态运行并记录 `gap`/`NOT_RUN`，先修复接线或拆分批次。
编码前必须记录每批的分配依据（入口/调用方、共同契约、oracle/selector、source
closure、验收出口）。同一改动波及多个目标或选择器时列出受影响闭包；独立成果或
需要提前通过不同硬验收的工作另分批次。
每个静态门和批末门还必须留下五 lane Coverage matrix；没有实际文件/符号和查询
命令的覆盖声称不能产生 `STATIC_PASS`。
矩阵格式统一采用 [review-agent.md](references/review-agent.md) 的 **Minimum Review Record**；
测试 lane 必须同时检查 harness/oracle 与测试注册，build lane 必须检查
target/source closure。缺少任一项时先记 `gap`，不得用 `No findings` 补齐。
build lane 还必须记录实际输出路径、source identity 和 artifact digest；runner/qualification
manifest 必须从该实际输出重生成并核对 digest。
当目标有新增入口、跨库调用或历史链接漏项时，build lane 还必须附 project-symbol
definition map（符号→定义 translation unit→target/library），并用 `rg`/CodeGraph 与
`nm -C`/`readelf` 核对；链接漏检重试前必须把该 map 作为 `Changed gate`，不能只重跑构建。
在写 `STATIC_PASS` 前还要完成该 reference 的 **Static Gate Release Checklist**，并在
重试编译/运行漏检时记录 `Changed gate`；只重跑原命令不能关闭漏检。
测试 helper 或 fixture 若复算 production serializer 的 canonical bytes/digest/identity，
还必须对照生产字段集合、顺序、规范化和 source identity；对照不完整时保持 `gap`。
批次已经有独立可观察出口后应立即进入批末验证，不得为了少一次构建继续吸收无关职责；
复盘必须把静态、编译/链接、运行/测试漏检和可比构建耗时分开记录；每个成员和批末组合门
还要记录 review-agent 的路径、SHA、基线和实际差异范围，以及 `CLOSED_FOR_VALIDATION` /
`OPEN_FOR_NEXT_BATCH` 的关闭决定和触发条件。
批末记录必须包含四类 **Batch Retrospective**（`static`、`compile/link`、`runtime/test`、
`unobserved`）及其首个失败边界；缺少分类时保持 `PARTIAL`。
各 Spec Kit 入口还必须遵守该 reference 的 **Command Output Contract**：编辑前登记
`Batch growth decision`，审查时留下五 lane 的实际查询，批末在同一结果记录中写完整字段，
重试时登记 `Changed gate`。入口 skill 只引用规则而未生成这些字段时，不得写入
`STATIC_PASS` 或 `DONE`；技能副本同步本身不构成执行证据。
编译/链接或运行/测试漏检在重试前必须链接原始边界并登记改变的静态检查；同类漏检再次
出现时先修订共享 skill、模板或 checklist，或在证据中说明替代门禁。只重跑原命令不能
关闭漏检，单次构建耗时也不能证明流程提效。
维护中的 legacy/compatibility 回归同样必须经过真实调用方和迁移 lane：当前源码探针
发现的运行时失败要保留首个边界、原始日志和 `PARTIAL` 状态，并交给
`speckit-converge` 追加有独立出口的修复/迁移任务；在 receipt、newness、状态或兼容契约
边界明确前，不直接改共享 freshness、重试或发布逻辑。
NDNSF-DI 原生运行时和协议行为的 unit/integration/regression 测试，其断言主体、
fixture/driver 与 oracle 必须用 C++ 实现并直接调用生产 C++ target；Python 可以编排
外部设施、启动 C++ 测试 executable，或证明绑定/兼容/离线 oracle 边界，但不能替代
C++ 行为、C++/Python parity 或跨进程资格测试。
对 detached 或延迟 native worker，fixture 还必须显式拥有外部 Face、io_context、scheduler
及回调依赖，或证明 join/drain 后再析构；静态门检查 ownership/destructor 顺序，重复
selector 检查 runtime 稳定性，不能为测试竞态改动生产 close/callback 语义。
静态门同时检查生产异步回调的 `shared_ptr`/`std::function` 闭包是否形成强引用环；自调度
回调使用 `weak_ptr` 或在终态显式断环，并以无抑制 LeakSanitizer 结果确认释放。泄漏必须
先按生产、fixture、库/运行时残留分类，不能用 `detect_leaks=0` 代替动态结论。
CLI `--help`、usage/schema rejection、target/link smoke 或 harness 启动只证明接线边界，
不能写成 native request/result 或 qualification PASS；没有真实生产请求与独立结果时保持
对应 production/qualification lane 的 `PARTIAL` 或 `gap`。

真实实验失败后，先按 [experiment-static-review-loop.md](references/experiment-static-review-loop.md)
冻结原始结果、分类首个边界、登记 Changed gate 并完成受影响范围复审；只改 run id、超时、
日志级别或重复运行不能关闭漏检。需求成形（`speckit-specify`、`speckit-clarify`、`speckit-checklist`）、计划与任务生成
（`speckit-plan`、`speckit-tasks`）、代码现实分析（`speckit-analyze`、`speckit-audit`、
`speckit-converge`）以及执行（`speckit-implement`）都必须使用这份 reference。
`speckit-constitution` 修改治理规则时要同步模板和依赖 skill；`speckit-taskstoissues`
只能转换已有行为任务，不能把审查、构建或证据记录拆成无行为出口的行政 issue。

接口、职责、状态或验收改变时先修订对应契约；普通局部实现选择无需新报告或批准。
完成时核对最终 diff 和实际证据，同步 tasks.md。未完成的实现/验证保持未勾选。
仅重审、重跑变化影响的范围；不能自动把旧 PASS 延续到新行为。

## Deliverable

返回修改路径、实际检查结果、未决事项和下一步。报告简短，详细证据只保存一份。
遵守仓库 checkpoint 规则，隔离预存改动。
