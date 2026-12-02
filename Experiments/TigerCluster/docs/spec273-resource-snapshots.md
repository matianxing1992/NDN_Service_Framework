# Spec 273 resource snapshots (read-only)

Poll command: `Experiments/TigerCluster/scripts/poll-spec273-resources.sh`.

## 2026-12-02T02:22:04-06:00

- Allocatable GPU nodes: `itiger01` (8x H100), `itiger02-06` (8x RTX6000),
  `itiger07,08,10` (8x RTX5000); `itiger09` drain.
- At snapshot time every listed GPU node had all configured GPUs in
  `AllocTRES` (8/8), so no free 4+4 GPU placement existed.
- The T51 CPU runner smoke job remained `PENDING (Priority)`.
- Project filesystem reported 900T total / 825T available; the frozen 248.83GB
  GGUF set is present at
  `/project/tma1/ndnsf-di/models/deepseek-v41-flash-1017-gsq-rco-65d53bc8`.

This snapshot is operational evidence only; it is not a T51/T52 result.
