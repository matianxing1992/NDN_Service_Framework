# Spec 273 · T30a 第一切片回执：C14 carried-state 声明与跨切点准入（facts 层）

> 分支 `spec273`。按 C14 合同扩展 facts v2 的 `carriedState[]`，并把声明接入切点合法性判定。
> catalog/split/plan/assembly/owner 输出与有效区绑定仍未做（T30a 后续 / T30b）。

## 1. 改动

| 文件 | 变更 |
| --- | --- |
| `deepseek-v41-facts.hpp/.cpp` | `DeepSeekV41CarriedTensorKind{compress_kv,index_k,topk_idx,candidate_mask,counters}`；`DeepSeekV41CarriedTensorFacts` 按 C14：`producerLayer/tensorKind/consumers/dtype/shape/validRegion{kind,capacity,ratio}/counters`；**仅 facts v2 允许** carriedState；canonical JSON 仅在非空时输出（v1 逐字节不变） |
| 校验 | consumers 严格递增且晚于 producer；dtype/shape/validRegion 合法；compress_kv/index_k 要求 producer 为 FULL owner 且 ratio==压缩组 ratio、capacity==0；topk_idx/candidate_mask 要求 producer 有 candidateSource、整数 dtype、非零 ratio；counters 要求 count 合法区且每个 counter 是 producer 的 COUNT state；consumer 闭包必须**精确**等于所有读取该 producer 的层（漏/多均拒绝）；`producerLayer` 允许 0 |
| 切点准入 | `derivedLegalWholeLayerCuts()` 现在对存在跨组冲突的切点检查 carriedState：**全部跨界依赖都被声明覆盖**时该 cut 合法（C14），否则维持 272 拒绝；`validateCarriedState()` 提前到切点校验之前执行 |
| 测试 | `tests/unit-tests/spec273-deepseek-carried-state.t.cpp` 重写为 C14 字段：**6 用例/20 断言**；含 v1 历史 digest 字面量钉住（`sha256:8542f636…47a9`）、声明跨切 cut2 合法、未声明 cut2 拒绝、v1+carriedState 拒绝、闭包漏/多/重复、未知 kind/错误 dtype/非 COUNT counter 拒绝 |

## 2. 实测

| 命令 | 结果 |
| --- | --- |
| `waf build --targets=ndnsf-distributed-inference,spec273-deepseek-carried-state` | **exit 0**（构建失败即中止后续测试） |
| `./build/spec273-deepseek-carried-state` | **6/6 cases、20/20 assertions PASS** |

## 3. 未完成（明确登记）

- **catalog/split 准入**：`buildDeepSeekV41CatalogLayout`/`DeepSeekV41SplitStrategy` 仍按旧闭合规则重复拒绝跨切；需按 facts 派生 cut + carriedState 放行并绑定 owner/consumer 角色。
- **plan/assembly**：owner 角色 extra outputs（`additionalOutputs`）、消费者 `REMOTE_STEP` 输入槽、step-bound 依赖、有效区/counter 绑定、同 epoch 单次发布/消费、回滚零残留均未实现（T30b 验收）。
- **旧夹具**：`deepseek-v41-split.t.cpp` 的合成 schedule 仍把 37–39 当纯 SWA，其 cut37 用例保留原覆盖；需新增绑定真实图端口（KV20/top-k36/有效区）的 C14 用例。
- 混合版本读取端（旧根白名单）与部署态未验证。

## 4. 回归（实跑）

`spec272-deepseek-catalog` 211/211、execution 1769/1769、stored-model 3629/3629、whole-region 2447/2447、
split 16/155；spec273 全部目标通过（multi-publication 116、parallel-facts 45、resource 32、parallel-catalog 25、
publication-transport 16、tp-slices 246、host-module 43、carried-state 20）。

## 5. 第二切片：catalog/split 共享切点准入（2026-11-30）

**新增**：`nativeValidateDeepSeekCut(facts, cut)`（`deepseek-v41-split.hpp/.cpp`），由 split strategy 与
catalog builder 共用：
- cut 必须在 facts `derivedLegalWholeLayerCuts()` 中（该集合已包含“全部跨界依赖被 carriedState 覆盖”的 C14 cut）；
- 且必须在声明的 `legalWholeLayerCuts` 中；
- 未声明跨切返回可读原因（如 `splits the compression group owned by layer 1`），越界 cut 先拒绝。

`buildDeepSeekV41CatalogLayout` 与 `DeepSeekV41SplitStrategy` 原先各自重复的 `dependencyConflict` 拒绝已删除，
改为调用该共享校验；闭合 cut 的原有身份/行为不变（272 split 16/155、catalog 211/211 回归通过）。

**实测**：`spec273-deepseek-carried-state` **7/7 cases、27/27 assertions PASS**——声明 cut 2/3 被准入、
cut 0/4 拒绝、未声明 cut2 仍按压缩组冲突拒绝、闭合 cut1 不受影响。

**仍缺（T30a 剩余/T30b）**：owner 角色额外输出（`additionalOutputs`）、消费者 `REMOTE_STEP` 输入槽与
step-bound 依赖、有效区/counter 绑定、同 epoch 单次发布/消费与回滚零残留、真实图端口 C14 用例。

## 6. 第三切片：plan 侧 carried remote slot/依赖（2026-11-30）

**新增**：`DeepSeekV41CarriedPlanSlot` + `nativeDeepSeekCarriedPlanSlots(facts, cut, roleRanges, roleOutputs)`
（`deepseek-v41-catalog.*`）：
- 按 role 层区间判断每个 carried tensor 是否跨切；跨切时生成唯一名字 `carried.<kind>.<producerLayer>`，
  dtype/shape 取自 facts，producer/consumer role 明确；
- **fail-closed**：owner assembly 未暴露该输出时抛 `C14 assembly wiring pending`（不凭空造 remote tensor）；
- 同一 role 内的 carried 不产生远程槽。

**接入**：`buildDeepSeekV41ExecutionPlan` 在两角色 plan 上调用该 helper，为 producer step 追加 `LOCAL_STEP`
输出槽、consumer step 追加 `REMOTE_STEP` 输入槽（`producerStepId`/`producerSlotId` 显式绑定），并生成
step-bound `NativeDependencySpec`（keyScope 含 carried 身份，复用 handoff 操作/topic 模板）。

**实测**：`spec273-deepseek-carried-state` **8/8 cases、42/42 assertions PASS**——cut2 生成 2 个跨切槽
（compress_kv/index_k，producer stage0、consumer stage1）、同 role cut1 不产生槽、缺 owner 输出 fail-closed。

**仍缺（T30a 剩余/T30b）**：导出器/assembler 真正暴露 owner extra outputs（`sourceRegion(additionalOutputs)`）、
有效区/counter 绑定与 wire 身份、同 epoch 单次发布/消费与回滚零残留、真实图端口 C14 端到端用例。

## 7. 第四切片：carried 物理输出映射与 plan 接线（2026-11-30）

**变更**：
- `nativeDeepSeekCarriedPlanSlots` 现在接收 `roleOutputs`（物理名 → dtype/shape 契约）与
  `carriedPhysicalOutputs`（逻辑 key `<kind>.<producerLayer>` → 物理 successor 张量列表）；
  **slot 名一律用物理输出名**，与 owner assembly 的真实输出对齐；
- `buildDeepSeekV41ExecutionPlan` 增加可选 `stateMapping` 参数：按 producer 层的 state slot
  （compress_kv/index_k/topk_idx/candidate_mask/counters）从 `state_mapping.outputs[role][slot]`
  取物理 successor 张量；缺失 state slot、缺失 state 映射、owner 未暴露输出均 fail-closed；
  `NativeRequestCatalog` 调用处传入 `result.stateMapping`；
- 无 carriedState 的 facts/plan 行为不变（stateMapping 可省）。

**实测**：`spec273-deepseek-carried-state` **8/8 cases、43/43 assertions PASS**——cut2 映射出两个物理
successor 槽（`role0.layer1.compress_kv.next`/`.index_k.next`，dtype/shape 来自 owner 契约）、同 role cut1 无槽、
缺物理映射/owner 未暴露输出均 `C14 assembly wiring pending` 拒绝。

**仍缺（T30a 剩余/T30b）**：真实导出器的 `additionalOutputs` 是否已包含这些物理 successor（toy 状态输出已包含；
真实 1017 导出需核对）、counters/top-k 的实际物理命名与有效区绑定、同 epoch 单次发布/消费与回滚零残留、
真实图端口 C14 端到端载体。

## 8. 第五切片：carried 声明必须绑定真实 producer state slot（2026-11-30）

**新增校验**（`validateCarriedState`）：
- 非 `counters` 的 carried kind 必须在 producer 层 stateSlots 中找到同名后缀 slot（`.compress_kv`/`.index_k`/`.topk_idx`/`.candidate_mask`），
  且 **validRegion/capacity/ratio/dtype/shape 必须与该 slot 完全一致**——否则视为与密封 state 合同并列的“第二实现”而拒绝；
- `counters` 中每个名字必须是 producer 层真实 COUNT slot（capacity>0、ratio=0）；
- 缺 slot/不一致均报出具体 slot 名与字段。

**实测**：`spec273-deepseek-carried-state` **8/8 cases、46/46 assertions PASS**——新增 validity/dtype/shape 不一致负例、
counter 非 COUNT slot 负例；v1 闭合 facts 的字面量 digest 按测试夹具（compressed slot bfloat16）更新并继续钉住。

**仍缺**：真实 1017 导出器的 top-k/counters 物理命名、有效区 wire 绑定、同 epoch 单次发布/消费与回滚（T30b）。

## 9. 审计修正（AUD-5b916e58，2026-11-30）

- **bool dtype**：facts 白名单接受 `bool`（C14 candidate mask），测试覆盖 bool state slot 的解析与 digest 往返。
- **计划槽去重**：carried remote 输入/owner 输出若与已封存 step 槽同名，现在校验 `REMOTE_STEP`/`LOCAL_STEP`、
  producer 绑定、dtype/shape 一致后才复用；冲突报 `carried input/output ... conflicts with the sealed ...`，
  不再产生重复 slot 使 `validateSteps()` 失败。
- 仍缺：真实跨切端口认证、`counters[]` 独立项之外的计划绑定、部分消费后回滚在 coordinator 上的表达（T30b）。

## 10. 审计修正续：counters 随 carried bundle 计划（2026-11-30）

**变更**：计划侧 carried 物理映射现在**始终**为每个 carried 项的 `counters[]` 生成独立物理输出表
（`<kind>.<producerLayer>.counters`），helper 要求每个声明 counters 的 carried 项都有导出的 counter 输出，
否则 `C14 assembly wiring pending`；同一个 counter tensor 被 compress_kv/index_k 共享时只携带一次（去重），
不再报“mapped twice”。消费端因此同时收到 tensor 与有效区计数器（C14 §5 禁止不带计数器的部分有效区）。

**实测**：`spec273-deepseek-carried-state` **10/10 cases、73/73 assertions PASS**——cut2 生成 3 个槽
（compress_kv/index_k + 共享 cursor,int64[1]）；缺 counter 导出、缺物理映射均拒绝；同 role cut1 仍无槽。

## 11. 第四切片：消费者端口一致性校验（2026-11-30）

**新增**：`nativeValidateCarriedConsumerPorts(slots, consumerInputs)`：每个 carried remote slot 的消费角色若有同名
sealed graph input，其 dtype/shape 必须一致（冲突报 `conflicts with the sealed consumer port`）；缺少该角色的
sealed input 契约则拒绝；端口不存在是合法的（remote slot 自行声明）。计划构建器在两角色 plan 上调用该校验。

**实测**：`spec273-deepseek-carried-state` **13/13 cases、91/91 assertions PASS**——匹配端口/缺端口通过、
同名不同 dtype 冲突、消费角色无契约拒绝；272 execution/catalog 回归不受影响。

**仍缺**：真实 1017 图端口（KV20/top-k36/有效区）的端到端载体与有效区 wire 绑定（T30b/T31）。
