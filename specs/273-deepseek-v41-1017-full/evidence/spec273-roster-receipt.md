# Spec 273 · check-profile 收口回执（2026-11-30）

## 1. 改动

- `tests/check-profiles.json` 新增 profile `spec273`：16 个本分支新增单元目标，全部
  `requiresComponents: ["di"]`，selector 限定各 suite（asset-free、无网络、无集群）。
- 重新生成受管 build roster（`waf build --targets=ndnsf-test-roster`）后运行：

## 2. 实测

```
umask 077
python tests/run-checks.py --profile spec273 --build-root $PWD/build \
  --report /tmp/spec273-checks.json
=> {"status": "PASSED", "profile": "spec273", "discovered": 125,
    "selectedCases": 125, "executed": 125, "failed": 0,
    "unavailable": 0, "skipped": 0, "unmatched": 0}
```

| 目标 | suites | cases |
| --- | --- | --- |
| `spec273-multi-publication` | 1 | 30 |
| `spec273-parallel-facts` | 1 | 5 |
| `spec273-resource-budget` | 1 | 5 |
| `spec273-deepseek-parallel-catalog` | 1 | 6 |
| `spec273-publication-transport` | 1 | 5 |
| `spec273-deepseek-tp-slices` | 1 | 11 |
| `spec273-host-module` | 1 | 6 |
| `spec273-deepseek-carried-state` | 1 | 15 |
| `spec273-kernel-abi` | 1 | 6 |
| `spec273-deepseek-engram` | 1 | 6 |
| `spec273-quant-reference` | 1 | 8 |
| `spec273-moe-reference` | 1 | 4 |
| `spec273-oracle-compare` | 1 | 7 |
| `spec273-node-capacity` | 1 | 2 |
| `spec273-partition-plan` | 1 | 6 |
| `spec273-deepseek-moe-plan` | 1 | 3 |

## 3. 意义

- roster 规则“未被任何 profile 选中的 case 是错误”对本分支新增测试成立：125 个 case 全部被 profile 选中并执行，
  无未匹配/不可用/跳过。
- 该 profile 可复现本分支全部 Spec 273 组件级验证；真实 Repo 集成（repo-persistent-api）与宿主 Python 套件
  按各自 owner 单独运行，不并入此 profile。

## 4. 边界

- asset-free 组件证据，不覆盖模型资产、GPU/CUDA、Tiger 分配、真实 Repo 服务或全量冷暖。
- profile 仅覆盖 Spec 273 新增目标；既有 272 目标仍由 `spec272-toy` 选。
