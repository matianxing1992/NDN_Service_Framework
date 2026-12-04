# Spec 273 · T30b 第一切片回执：carried state 的 epoch 准入闸门

> 分支 `spec273`。实现 C14 “同一 epoch 单次发布/单次消费、幂等重取、迟到/冲突拒绝、
> 回滚不推进持久 state”的纯状态机，供 runtime 调用；尚未接入
> `NativeEpochCoordinator`/`ProviderRoleWorker` 的真实执行循环。

## 1. 改动

| 文件 | 变更 |
| --- | --- |
| `carried-state-gate.hpp/.cpp`（新增） | `NativeCarriedStateGate`：`publish(epoch,key,wireDigest)`、`consume(...)`、`rollback(epoch)`、`produced/consumed/lastEpoch` |
| 语义 | 同 epoch/key 相同 digest 重发布幂等；不同 digest → `CONFLICT`；消费前必须有发布（`CONSUME_BEFORE_PUBLISH`）；digest 不符 → `DIGEST_MISMATCH`；同 epoch 重复消费 → `DUPLICATE_CONSUME`；旧 epoch → `LATE`；未消费 epoch 可回滚（丢弃），已消费 epoch 回滚 → `ROLLBACK_COMMITTED` |
| `tests/unit-tests/spec273-deepseek-carried-state.t.cpp` | 新增 2 用例（10 用例/59 断言总量） |

## 2. 实测

| 命令 | 结果 |
| --- | --- |
| `waf build --targets=ndnsf-distributed-inference,spec273-deepseek-carried-state` | exit 0 |
| `./build/spec273-deepseek-carried-state` | **10/10 cases、59/59 assertions PASS** |

覆盖：一次发布+一次消费、同 digest 幂等、冲突 digest、消费前无发布、重复消费、跨 epoch 迟到、
未消费回滚后可重试、已消费回滚拒绝且保持 committed。

## 3. 边界（未完成）

- 尚未接入 `NativeEpochCoordinator`/`ProviderRoleWorker` 的真实请求循环与 wire 读取；
- 未覆盖实际两角色/两 epoch C++ 载体（值/计数/offset 对账）与失败/取消后的资源清理（T30b 验收）；
- 未接入有效区/counter 的 wire 绑定。

## 4. 回归（实跑）

`spec272-deepseek-catalog` 211/211、execution 1769/1769、stored-model 3629/3629、whole-region 2447/2447、
split 16/155；spec273 全部目标通过（multi-publication 141、parallel-facts 45、resource 32、parallel-catalog 25、
publication-transport 16、tp-slices 246、host-module 43、carried-state 59、kernel-abi 69、engram 44）。

## 5. 第二切片：显式 commit 与部分消费回滚（2026-11-30）

**修正**（针对审计 AUD-5b916e58 #5）：此前 `consume()` 即视为提交，第一次消费后整轮无法回滚，
无法表达“部分输入已消费、另一输入失败、候选尚未提交”。现在：
- 新增 `commit(epoch)`：显式提交；无发布→`COMMIT_WITHOUT_PUBLICATION`，重复→`COMMIT_DUPLICATE`；
- `rollback(epoch)`：未提交即可回滚（即使已消费部分输入），丢弃候选后可重试同一 epoch；
- 已提交 epoch：rollback→`ROLLBACK_COMMITTED`，再发布/再消费→`EPOCH_COMMITTED`；
- `lastEpoch` 仅在 commit（及新 epoch 发布）推进，旧 epoch 仍 `LATE`。

**实测**：`spec273-deepseek-carried-state` **10/10 cases、66/66 assertions PASS**——部分消费后回滚、
同 epoch 重试、commit 后 rollback/重发布/再消费拒绝、commit 无发布/重复 commit、旧 epoch late。

**仍缺**：与 `NativeEpochCoordinator`/`ProviderRoleWorker` 的真实接入与两 epoch 载体对账。

## 6. 第三切片：已提交 epoch 的有界保留（2026-11-30）

**变更**：`releaseThrough(epoch)` 释放 ≤ epoch 的**已提交** epoch，避免长请求下 gate 无界增长；
释放后旧 epoch 的 publish/consume 报 `LATE`，`produced/consumed` 返回 false；
未提交 epoch 或超过已提交水位的释放被拒绝（`RELEASE_UNCOMMITTED`），倒退释放被拒绝（`RELEASE_BACKWARDS`）。

**实测**：`spec273-deepseek-carried-state` **12/12 cases、87/87 assertions PASS**——commit 后释放、
释放后不可再发布/查询、未知/未提交/倒退释放拒绝、结束后 `lastEpoch` 保持。

**仍缺**：coordinator/ProviderRoleWorker 真实循环接线与两 epoch 载体（T30b 验收）。

## 7. 第四切片：计划槽驱动两 epoch 载体（组件级，2026-11-30）

**目的**：把 C14 计划侧产出的物理 carried 槽直接作为 gate 的声明输入，在**两个 epoch** 上跑通
publish→consume→commit→release，并验证：
- 同一组计划身份在 epoch 7/8 各自以新 digest 携带；两轮 commit 后 release 第一轮，第二轮仍可查询，
  第一轮变 LATE；
- 少一个声明输入时 commit 被 `COMMIT_REQUIRES_CONSUMED` 拒绝。

**实测**：`spec273-deepseek-carried-state` **14/14 cases、108/108 assertions PASS**（cut2 计划 3 个槽：
compress_kv/index_k/共享 cursor）。这是组件级两 epoch 对账，**不是** `NativeEpochCoordinator`/
`ProviderRoleWorker` 的真实请求循环证据。

**仍缺**：真实 worker/coordinator 接入、wire 读取与撤销后资源清理（T30b 验收）。

## 8. 保留计数可观测（2026-11-30）

新增 `retainedEpochs()` 供有界保留断言：两 epoch 提交后 retained=2，`releaseThrough(7)` 后=1，
`releaseThrough(8)` 后=0。`spec273-deepseek-carried-state` **14 用例/111 断言**。
