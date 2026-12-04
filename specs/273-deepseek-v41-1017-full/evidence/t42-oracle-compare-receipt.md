# Spec 273 · T42 第一切片回执：冻结 oracle 逐轮比对

> 分支 `spec273`。实现 T42 的逐轮比较器：token/logits/规定 state 逐轮对账，
> 缺失/多余轮、越界容差、缺失 state、非有限值都报出**第一个失败轮**，不做聚合掩盖。
> 尚未冻结真实模型 revision/tokenizer 或接入真实参考数据（T42 后续）。

## 1. 改动

| 文件 | 变更 |
| --- | --- |
| `cpp/adapters/deepseek/deepseek-v41-oracle.hpp/.cpp`（新增） | `DeepSeekV41OracleRound{tokens, logits, states}`、`DeepSeekV41OraclePolicy{tokensExact, logitsAbsoluteTolerance, stateAbsoluteTolerance, requireStateCoverage}`、`DeepSeekV41OracleComparison{matched, firstMismatchRound, reason}`、`nativeCompareDeepSeekOracle(reference, candidate, policy)` |
| 规则 | 参考为空/负容差抛错；候选轮数少→缺轮、多→多余轮；token 数/值不符；logit 长度不符或任一 `|diff|>tol`；必需 state 缺失/长度不符/越界/非有限；全部通过才 matched，`firstMismatchRound == rounds` |
| `tests/unit-tests/spec273-oracle-compare.t.cpp`（新增） | 3 用例/23 断言 |
| `tests/wscript`、`tests/check-profiles.json` | 新 target `spec273-oracle-compare` 与 source component 登记 |

## 2. 实测

| 命令 | 结果 |
| --- | --- |
| `waf build --targets=ndnsf-distributed-inference,spec273-oracle-compare` | exit 0 |
| `./build/spec273-oracle-compare` | **3/3 cases、23/23 assertions PASS** |

覆盖：完全一致；token/logit/state 各自在第 0/1 轮失败并给原因；state 缺失/长度/非有限；
候选缺轮/多轮；空参考与负容差抛错。

## 3. 边界（未完成）

- 未冻结真实模型 revision/tokenizer/BOS/精度/容差与状态切片清单（T42 验收）；
- 未接入真实 `multiturn-oracle`/参考数据生成；
- logits 目前按绝对容差比较，官方 logits/normalized 比较与 bf16 rounding 需真实数据确定。

## 4. 回归（实跑）

`spec272-deepseek-catalog` 211/211、execution 1769/1769、stored-model 3629/3629、whole-region 2447/2447、
split 16/155；spec273 全部目标通过（multi-publication 149、parallel-facts 45、resource 32、parallel-catalog 25、
publication-transport 16、tp-slices 246、host-module 74、carried-state 61、kernel-abi 82、engram 50、quant 228、
moe 52、oracle 23）。

## 5. 第二切片：冻结 oracle manifest（2026-11-30）

**新增**：`DeepSeekV41OracleManifest`（schema `ndnsf-di-deepseek-v41-oracle-v1`）与 canonical JSON 严格编解码：
冻结 `modelRevision`、`tokenizerDigest`、`bosPolicy`（add_bos/none）、`eosTokenIds`、logits/state 容差、
`requiredStateSlices`、`maxRounds`、`seed`；`nativeMatchOracleCandidate` 对候选 revision/tokenizer 漂移返回
`ORACLE_MODEL_REVISION_MISMATCH`/`ORACLE_TOKENIZER_DIGEST_MISMATCH`。

**实测**：`spec273-oracle-compare` **4/4 cases、41/41 assertions PASS**——manifest 往返、匹配/漂移码、
坏 schema/坏 digest/坏 BOS/空或重复 EOS/负容差/重复切片/0 轮、未知 JSON 字段拒绝。

**仍缺**：真实官方 revision/tokenizer 字节与 BOS/容差取值、multiturn-oracle 接入与真实参考数据。

## 6. 第三切片：冻结参考 capture 读取（2026-11-30）

**新增**：`DEEPSEEK_V41_ORACLE_CAPTURE_SCHEMA` + `nativeParseOracleCapture(json)`：
- 输入 schema `ndnsf-di-deepseek-v41-oracle-capture-v1`，`rounds[]` 每轮 `tokens`（非负 int、非空）、
  `logits`（非空、有限、≤2^20）、`states`（非空 object，每个切片非空且有限）；
- 未知 schema/字段、空轮、空 token/logit/state、非有限值均 fail-closed，不产生空比较。

**实测**：`spec273-oracle-compare` **6/6 cases、61/61 assertions PASS**——2 轮 capture 解析后可与自身比较
matched；6 类非法 capture 全部拒绝。

**仍缺**：真实官方参考 capture 生成与 `multiturn-oracle` 接入；真实模型/部署证据仍受外部条件阻塞。

## 7. 第四切片：typed capture（state shape）与截短拒绝（2026-11-30）

**新增**：capture v2 schema `ndnsf-di-deepseek-v41-oracle-capture-v2` + `nativeParseOracleCaptureV2`：
- 必须声明 `stateShapes`（每个 state 切片的维度，元素数由此确定）；
- 每轮的 state 集合必须与声明完全一致、长度必须等于 shape 元素数（截短/多出/未声明均拒绝）；
- 比较器 policy 新增 `requiredStateShapes`：双方长度都必须等于声明 shape，两个同样截短的向量不再通过。

**实测**：`spec273-oracle-compare` **7/7 cases、71/71 assertions PASS**——typed capture 解析、shape 匹配通过、
截短双方失败、引用缺失失败、空 shapes/截短/未声明 state/空 states 拒绝。

**仍缺**：role/rank/epoch/dtype 的完整身份仍未进入 capture（当前仅 shape/长度）；真实多轮 capture 与
`multiturn-oracle` 接入未做。

## 8. 第五切片：shape 维度相等与溢出（2026-11-30）

capture v2 暴露 `stateShapes`；比较器 policy 新增 `referenceStateShapes`/`candidateStateShapes`，
两者都存在时要求完整维度相等（`[2,2] != [4]`），并对 shape 元素数做 uint64 溢出拒绝。
`spec273-oracle-compare` **7 用例/77 断言**。role/rank/epoch/dtype 身份与真实 capture 仍未接。

## 9. 第六切片：v3 完整状态身份（role/rank/epoch/dtype/shape）（2026-11-30）

**新增**：capture v3 schema `ndnsf-di-deepseek-v41-oracle-capture-v3` + `nativeParseOracleCaptureV3`：
- 每个 state 声明 `role/rank/epoch/dtype/shape` 完整身份；解析校验 identity 非空、维度正、元素数=shape 乘积
  （含溢出保护）、rounds 的 state 集与身份集一致；
- 比较器 policy 新增 `referenceStateIdentities/candidateStateIdentities`：两边同一 slice 的 role/rank/epoch/
  dtype/shape 必须完全相同，缺候选身份即失败；另保留 shape 长度与数值比较。

**实测**：`spec273-oracle-compare` **8/8 cases、97/97 assertions PASS**——v3 解析、身份一致通过、
role/rank/epoch/dtype/shape 五种篡改均失败、缺身份失败、缺 stateIdentities/长度不符拒绝；
`spec273` roster profile **126/126**。

**仍缺**：真实官方多轮 capture 与 `multiturn-oracle` 接入、`sourceRevision`/独立 oracle 摘要绑定。

## 10. 第七切片：capture 绑定冻结 manifest 身份（2026-11-30）

**新增**：capture v3 可选字段 `modelDigest`/`sourceRevision` + `nativeBindOracleCaptureToManifest`：
- capture 必须显式声明冻结模型身份，且与 manifest 的 modelDigest/sourceRevision 完全一致；
- 缺失身份不是通配符（拒绝），避免把其它 revision 的参考静默用于比较；
- modelDigest 或 sourceRevision 任一不符即拒绝。

**实测**：`spec273-oracle-compare` **9 用例/102 断言**——匹配通过，modelDigest 不符、sourceRevision 不符、
未声明身份均拒绝；`spec273` profile **135/135**。

**仍缺**：真实官方 capture 与 `multiturn-oracle` 接入。
