# Spec 273 · T24 第一切片回执：节点级容量准入

> 分支 `spec273`。实现 T24 前置的节点容量判定：用已计算的 per-rank 需求（与原生 admission 同一个峰值公式）
> 加 host 表字节，判断一台节点能否容纳多 rank + host Engram；不新增或复制资源公式。
> 尚未用真实 allocation/节点内存/共享 PSS 验证（T24 验收）。

## 1. 改动

| 文件 | 变更 |
| --- | --- |
| `cpp/adapters/deepseek/deepseek-v41-capacity.hpp/.cpp`（新增） | `DeepSeekV41NodeCapacityRequest{ranks, hostTableCount, hostTableBytes, deviceCount, deviceBytes, hostRamBytes}`、`DeepSeekV41NodeCapacityResult{admitted, failureCode, worstRankDeviceBytes, totalDeviceBytes, hostTableBytes}`、`nativeEvaluateDeepSeekNodeCapacity` |
| 规则 | rank 数 > device 数 → `CAPACITY_INSUFFICIENT_DEVICES`；任一 rank `estimatedPeakDeviceBytesWithCollectives() > deviceBytes` → `CAPACITY_DEVICE_RANK_OVER_BUDGET`；host 表按**distinct table** 计一次（`hostTableCount*hostTableBytes`）> host RAM → `CAPACITY_HOST_RAM_OVER_BUDGET`；per-rank 预算不完整/非法 → `CAPACITY_RANK_BUDGET_INCOMPLETE`（fail-closed，不平均）；空 rank/缺节点边界抛错 |
| `tests/unit-tests/spec273-node-capacity.t.cpp`（新增） | 2 用例/14 断言 |
| `tests/wscript`、`tests/check-profiles.json` | 新 target `spec273-node-capacity` 与 source component 登记 |

## 2. 实测

| 命令 | 结果 |
| --- | --- |
| `waf build --targets=ndnsf-distributed-inference,spec273-node-capacity` | exit 0 |
| `./build/spec273-node-capacity` | **2/2 cases、14/14 assertions PASS** |

覆盖：4 rank 装下并报告最坏 rank/总设备字节/单表只计一份；设备不足、单 rank 超卡、两张不同表超 host RAM、
两张表装下、rank 预算不完整、空 rank 抛错。

## 3. 边界（未完成）

- 未使用真实 allocation 的 GPU 数/显存/节点 RAM 与共享 PSS/cgroup 峰值验证（T24/T06）；
- 未含 H2D/cold touch/驻留时间与主存 shared page 计量；
- 未接入部署预检/`prepare-native-deployment.py` 的实际准入路径。

## 4. 回归（实跑）

`spec272-deepseek-catalog` 211/211、execution 1769/1769、stored-model 3629/3629、whole-region 2447/2447、
split 16/155；spec273 全部目标通过（multi-publication 149、parallel-facts 45、resource 32、parallel-catalog 89、
publication-transport 16、tp-slices 246、host-module 74、carried-state 66、kernel-abi 82、engram 50、quant 228、
moe 52、oracle 23、capacity 14）。
