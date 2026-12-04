# Spec 273 · T20d 第一切片回执：单节点 1/2/4/8 rank 投影校验

> 分支 `spec273`。扩展 `prepare-native-deployment.py` 的单节点 Slurm 投影，使其按
> **1/2/4/8 个 Provider（对应 legal degree）** 校验 rank 布局；实际 4/8 投影仍依赖 T20b 的多 rank catalog。

## 1. 改动

| 文件 | 变更 |
| --- | --- |
| `Experiments/prepare-native-deployment.py` | `SINGLE_NODE_PROVIDER_IDS` 扩展到 `provider-0..7`；`SINGLE_NODE_GPU_COUNTS=(1,2,4,8)`；单节点校验按 count 接受对应 Provider 数量与互斥 `allocated:N` 设备；`validate_single_node_placement`/`apply_slurm_single_node_projection` 文档更新 |
| 同上 | 修复既有 two-node/multi-GPU 字段集合逻辑：`load_slurm_placement` 原先要求 two-node 同时具备 `turns` 与 `provider_slots`，导致合法的 turns-only two-node placement 被拒；改为 **required ⊆ keys ⊆ required|optional**（two-node 仍可用 turns-only，多 GPU 用 provider_slots） |
| `tests/python/test_native_deployment_preparation.py` | 新增多 rank 投影用例（4/8 合法；3/5/6 拒绝；缺 rank/重用设备/未知 rank id 拒绝；1-provider profile 对 4-rank placement 报 `SINGLE_NODE_PROVIDER_COUNT_MISMATCH`） |

## 2. 实测

- `pytest test_native_deployment_preparation.py`：**34 passed**（含新增 1 个多 rank 用例组）。
- `pytest test_ndnsf_di_deployment_config.py`：**943 passed**（162.9 s）。
- `model-contracts --run_test='Spec220OnnxReference,Spec182*,WanSource*'`：**171 cases / 78,562 assertions PASS**（后台作业完成）。

## 3. 边界（未完成）

- 4/8 rank 的**实际投影**（把本地 profile 的 N 个 Provider/role 绑定到 N 个 allocated 设备）
  需要 T20b 的多 rank DeepSeek catalog；当前对 1-provider profile + 4-rank placement 会显式
  `SINGLE_NODE_PROVIDER_COUNT_MISMATCH`，不会静默降级。
- 设备预检目前仍按单 Provider 的最低显存（80 GiB 基线）筛选节点；多 rank 的每 rank 预算/总显存
  统一核算与 Slurm `--gres` 汇总属 T20d 后续批次。
- Slurm `source-cache` 输入要求、exact host/UUID 绑定与分配内设备身份核对仍按 plan 的 T20d 范围。

## 4. 回归

- 受影响 Python 套件如上全过；不改 C++ 库，无新增 native 目标。

## 追加：部署投影 Python 套件复跑（2026-11-30）

在本分支全部 C++ 改动后，用既有 venv（`/home/tma1/.cache/ndnsf/venvs/deployment-py38`，`umask 077`）
复跑宿主部署套件：
- `tests/python/test_native_deployment_preparation.py` → **34 passed**（0.36 s）
- `tests/python/test_ndnsf_di_deployment_config.py` → **943 passed**（158.19 s）

说明：该结果只覆盖宿主 Python 投影/配置校验基线，不代表 4/8 rank 实际投影可用；4/8 rank 实际投影仍待
T20b 多 rank catalog 与 T20c per-rank artifact。
