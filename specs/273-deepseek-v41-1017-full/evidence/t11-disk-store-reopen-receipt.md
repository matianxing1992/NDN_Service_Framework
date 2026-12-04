# Spec 273 · T11 回执：磁盘 store 新实例重开与按 part 读集

> 分支 `spec273`。真实 Repo 服务进程尚未接入；本回执记录磁盘 store（持久文件）上的
> 两 part+meta 发布、新实例重开与读集验证。


## 追加：新实例按原名读回与 part 读集（2026-11-30）

磁盘 store 端到端（`spec273-multi-publication`，24 用例/162 断言）：
- 两份 weight part + meta 通过 `nativePublishStoredModelMultiPart` 发布，**新 `DiskRepository` 实例**仅凭持久文件
  重开 manifest、比对 digest，journal 保持 meta-last；
- 统计 fetch 的读集：读取 part1 的 catalog+对象时，所有请求名都在 part-1 命名空间内，**不出现 part-2**；
- 删除 part2 的对象 wire 后，按原名读取显式失败（不回退），meta 仍可独立重开。

边界：仍非真实 Repo 服务进程；真实 Repo 重启读集与运维负例待 T11/T13。
