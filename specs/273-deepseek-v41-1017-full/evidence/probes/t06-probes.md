# Spec 273 · T06 探针记录（2026-11-30）

> 分支 `spec273` @ `bc42d478`。P0 小探针：只读 Slurm 短作业，未构建产品、未跑推理、未下载权重。
> 原始作业：313359（/project mmap + 读吞吐，CPU）、313360（GPU PCIe 查询）、313361（/project O_DIRECT 冷读）。
> 采集节点：Slurm 分配节点（313359/313361 为 `bigTiger` CPU 分配；313360 为 itiger11）。

## 1. `/project` 存储事实（NFS4）

| 项 | 实测 |
| --- | --- |
| 挂载 | `/project` = `itigercage-ibnet:/project`，**NFS4.2**（`rsize/wsize=1MiB, proto=tcp`） |
| 写吞吐 | 2 GiB 顺序写约 **106 MB/s**（20.24 s） |
| O_DIRECT 冷读 | 2 GiB 约 **104.9 MB/s**（20.47 s） |
| 页缓存热读 | 约 **11.1 GB/s**（0.193 s / 2 GiB） |
| mmap 共享（修正后探针 313376） | 两进程同时持有同一 2 GiB 文件映射、触页后在同步点采样：双方 `Rss≈2.0 GiB`、`Shared_Clean≈2.0 GiB`、**`Pss_File=1.0 GiB`（PS S 的一半 = 文件大小，证明物理页只驻留一份）**；child 正常退出 `child_exit=0`，文件与 marker 清理后 `root_removed=true` |

**推论（Engram host 常驻，按每表 101.54 GB 计）**：
- 首次装载（从 /project 冷读，单流 104.9 MB/s）≈ **单表 16.1 分钟、两张表同节点顺序装载 ≈32 分钟**；必须计入启动/预热，不能假设“毫秒级 mmap”。
- 修正说明：首版探针（313359）父进程在采样前已退出 mmap 作用域，`Pss_File=0` 不能作证据；313376 已按“双方同时持映射 + 同步屏障采样 + 协作退出并核验清理”重做，旧的“NFS 计数不可靠”结论撤回。
- 多流并行是否线性放大取决于 NFS server；P1/P2 需用 4/8 并发流复测（下一步 T06 扩展）。
- 页缓存：itiger01 773 GB、itiger03–06 384–448 GB，203 GB 表可驻留，但与 OS/其它作业竞争，需按节点单独准入。
- 热态下每 token gather（约 12 KB/层）延迟应远小于 1 ms，待真实表与 GPU 探针复测。

## 2. GPU/PCIe 事实（itiger11，RTX 5000 Ada）

| 项 | 值 |
| --- | --- |
| GPU | NVIDIA RTX 5000 Ada Generation，32,760 MiB，UUID `GPU-0de60705-…` |
| PCIe | link gen max **4**，width max **16**；idle 时 current gen 1 / width 16（省电降速） |
| 拓扑 | `GPU0 — NODE — NIC0`（同一 NUMA node 内的 PCIe host bridge，无 NVLink） |
| 驱动 | 560.28.03 |

**推论**：
- Gen4 x16 单向理论 32 GB/s，实测有效通常 20–25 GB/s（待 CUDA 工具链就绪后实测）。
- 若做 routed-expert 流式：每 token 约 4.5 GB → **约 180–225 ms** 纯传输（Gen4），比此前按 50 GB/s 的估计更慢；
  只适合离线/资格模式，不能作为默认路径。
- H100 节点（itiger01，当前 `DRAIN`）可能是 Gen5 x16；恢复后需补探针，否则不能按 Gen5 估算。
- 无 NVLink 的 RTX 节点做 TP 集合通信需走 host/PCIe，进一步限制其作为默认几何。

## 3. 对 P0 决策的影响

| 决策 | 影响 |
| --- | --- |
| D1/D6 Engram host | 方向不变（仍是“搬迁对象中每 token 流量最小”）；但**首 touch 约 32–34 min/节点**必须纳入部署与预热设计，且共享页证据要用真实表 + PSS/cgroup 复测 |
| D3 几何 | 不支持“按 Gen5 大带宽估算”的激进方案；TP/EP 通信按 Gen4 保守估计 |
| D4 内核工具链 | 本机/Tiger 登录/SIF 均无 nvcc → 仍需 D4 工具链决策（在 /project 装 CUDA toolkit 或进 SIF） |
| D5 发布 | /project 100 MB/s 是发布/缓存路径的下界之一；发布吞吐瓶颈仍在加密/签名与 NDN 路径（272 实测 7.5 MB/s），不在盘 |

## 4. 待补探针（依赖后续条件）

1. 真实 203.07 GB Engram 表（或 >50 GB 合成文件）上的首 touch、并行流吞吐、共享 PSS/cgroup；
2. itiger01（H100）恢复后的 PCIe gen/width 与 pinned H2D 实测（需 D4 工具链）；
3. 每 token gather 延迟实测（在真实表 + gather 内核具备后，T23b/T24）；
4. 发布路径（加密/签名/NDN）吞吐与并行度（T13）。

## 5. 复现命令

- 313359：`/home/tma1/spec273-t06-probe.py`（本地副本 `/tmp/spec273-t06-probe.py`），sbatch `spec273-t06.sbatch`
- 313360：`/home/tma1/spec273-t06-gpu.sbatch`（`--gres=gpu:rtx_5000:1`）
- 313361：`/home/tma1/spec273-t06-cold.py`，sbatch `spec273-t06-cold.sbatch`
- 全部为短作业（最长 42 s，含写入 2 GiB），结束后清理了 `/project/tma1/spec273-t06*` 临时文件。
