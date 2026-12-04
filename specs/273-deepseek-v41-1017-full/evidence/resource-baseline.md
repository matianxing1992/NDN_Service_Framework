# Spec 273 · 模型、资源和历史证据

源码基线 `Experimental@bc42d4781584a1186c27cd3ca4d6c3823578d0e6`。模型冻结 `1bae0e1088993b9b82de08f59de5be5a34e42170`。模型索引清点沿用 [Spec 272 容量矩阵](../../272-deepseek-v41-flash-1017/evidence/1017-index-capacity-matrix.md)。GB 按十进制，GiB 按二进制计量。

| 口径 | 数值 |
| --- | --- |
| 官方归档 | 510,286,023,000 B，含 MTP/vision |
| 首版 text AR 张量清点 | 501,029,310,928 B，排除 MTP/vision，实际导出物/原包另算 |
| CPU Engram 查表权重和 scale | L1 101,377,628,352 B，L14 101,380,404,048 B，共 202,758,032,400 B（188.83 GiB）。冻结的两个 Engram shard 含附属投影等权重，张量总量为 203,073,076,240 B |
| 权重或 state 格式 | 以冻结官方每种 op 的 quant/scale 为准，详见 [契约](../contracts/deepseek-v41-full.md)。设备承载预算见 [原全量计划 §13](../../../results/spec273-canonical/scope-before-local-toy/plan.md#13-分配容量与混合放置) |

当前候选为 [C16 的 IQ2_XXS](../contracts/deepseek-v41-full.md#c16-moe)。
上表和下方 4+4、FP8／FP4、Repo 的估算属于历史候选。真实混合布局重新按量化工件、
本地文件布置、运行时峰值和作业分配对账。

## TigerCluster 只读快照

2026-11-29 21:44:10 CST（登录节点回报 `-06:00`）。实际 Slurm 节点名为 `itiger01`，与对话称 `tigers01` 指同一个待排除节点。

| Slurm 节点 | 状态 | 配置 GRES（每节点） | Slurm 配置内存字段 `%m` | 裁决 |
| --- | --- | --- | ---: | --- |
| `itiger01` | drain | `gpu:h100_80gb:8` | 773000 | `SlurmdSpoolDir is full`，本轮排除 |
| `itiger02` | down | — | — | 无响应，排除 |
| `itiger03–06` | mixed | `gpu:rtx_6000:8` | 515000 | 初筛，按当次作业资源检查 |
| `itiger07,08,10,11` | mixed | `gpu:rtx_5000:8` | 515000 | 初筛，按当次作业资源检查 |
| `itiger09` | inval | 配置 8，节点报告 7 | — | GRES 数不一致，排除 |

使用 SSH alias `itiger` 运行下列只读命令。未发作业或改变节点。

```bash
date -Iseconds
sinfo -N -h -o "%N|%P|%t|%G|%m|%E"
scontrol show reservation -o
squeue -h -u "$USER" -o "%i|%P|%T|%D|%R"
sacctmgr -n -P show assoc where user="$USER" format=Cluster,Account,Partition,QOS,MaxJobs,MaxTRES,GrpTRES
```

当时本账户两项 running（05、10），三项 pending（两项 `Resources`、一项所请求节点不可用）。关联返回的上限是同时最多 6 jobs、120 CPU、24 GPU、3 nodes。实际剩余额度随作业变化。列出的下一条维护预留 `root_3` 为 2027-01-06 且当时 inactive。GRES 字符串、Slurm 内存字段与 MIXED 都用于静态发现，实际 GPU 能力、可用设备数、显存、cgroup/NUMA 和配额余额在当次已获 allocation 下验证。

2026-12-01 12:58 CST 只读复查 `sinfo`、`scontrol show node -o`、预留与自己的 `squeue`。
`itiger01` 已为 `MIXED`，8 张 H100 都已分配。可用的 RTX6000 按 `CfgTRES − AllocTRES` 为
`itiger06` 4 张、`itiger04` 1 张，其余 0 张；无法在该快照组成 4+4。`itiger08` 另有约 5 张
RTX5000 的配置/分配差额，设备档与内存预算仍要单独验。`itiger09–11` 均 `DRAIN`。`/project`
的文件系统余量约 906 TB，`quota -s` 无配额输出。只读检查 `/project/$USER` 和 `$HOME/ndnsf-di`
四级目录未识别到完整冻结 1017 快照。未申请 GPU allocation 或改动既有作业。详细 TRES 输出见
`results/spec273-c11/tiger-readonly.log`。

同日用户确认本项目的 `/project/$USER` 当前剩余 **1000 GB**。资源规划沿用 [Tiger 部署存储约定](../../../Experiments/TigerCluster/docs/portable-deployment.md#4-存储与身份复用)，分开计算项目剩余空间和分配内临时空间。

按冻结索引估算，一份全量张量归档约 510.29 GB，余约 489.71 GB，尚需扣除 safetensors 头、运行镜像和证据。两份纯文本 AR 张量已需 1002.06 GB。全量原归档再加历史估计的 528.89 GB 完整 Repo wire 副本，共约 1039.18 GB，至少超出 39.18 GB，未计角色工件与存储开销。Engram 权重已计入归档，另建一份主机查表文件需另计 202.76 GB。同一文件系统内的硬链接可复用 inode，新建加密 Repo 原包需要另计。用一份持久模型表示，转换、解密和角色组装等大副本安排在实际作业的私有 `/tmp`。结束前从作业 scratch 归档需要保留的回执和输出。

官方参考的示例按 TP8 先转换再运行。项目可留一份冻结权重，兼容八卡及足够内存的作业可在本作业 scratch 放转换结果，运行最短的全权重文本 prefill／decode。此路线产生独立基线。NDNSF 官方量化部署优先评估 cut20、Engram 表留主机、每段四张 RTX6000 档卡。现有每 rank 34.96／36.57 GiB 只是均摊权重估算，仍须扣除复制度、KV、工作区和通信缓冲。GPU 分配以实际作业为准。若显式生成 CPU 全量浮点对照，仅约 551.57B backbone 参数就需约 1,103 GB BF16 或 2,206 GB FP32，Engram 和运行内存另算，单份完整展开也超出当前项目剩余空间。

## 可引用的历史验收边界

| 测量 | 观测或首个失败 | 适用范围 |
| --- | --- | --- |
| Spec 272 toy 真 GPU | `itiger06`、作业 `313150`、双 RTX6000，原生 oracle 与自然清理 | 对应候选 toy 的 CUDA 路径。证据见 [272 回执](../../272-deepseek-v41-flash-1017/evidence/t04-fix-batch-receipt.md) |
| 272 官方组件的独立参考 | CPU 限定范围共比较 4,998,554 元素，最大误差 2.861e-6 | 有限解码/转换范围，见 [272 回执](../../272-deepseek-v41-flash-1017/evidence/t04-bounded-real-component-receipt.md) |
| 11.86 GB 旧组件发布 | 约 7.47 MB/s，600 s 约完成 37.8%，首个边界 `repo-original-publication-deadline` | 旧运行与原计量口径，不能当新路径或全量吞吐。证据见同一组件回执 |
| 273 目标 GPU、全量 FP4/FP8、容量、TPS 与跨段通信 | 待按选中候选实测 | 不把归档均摊或主机标称资源标为峰值或资格 |

已冻结的数值依据链接集中在 [审计记录](audit-spec273-2026-11-29.md)。

## 2026-12-01 本机 Engram 与文件物料路径

`spec274@63203fb7`，本机 263.52 GiB RAM、无 swap。尺寸来自本页冻结模型的 safetensors
张量头，按每行连续打包 256 B 权重和 8 B scale。原生稀疏文件探针通过
`NativeHostModuleRegistry::acquire` 打开两张正式尺寸的表，每表填入并核对 24 行，验证同一表的
两个 lease 共享映射，释放后登记的映射数为 0。稀疏文件探针只验证文件偏移、读取和释放，摘要校验
由 `build/spec273-host-module --log_level=message --report_level=detailed` 覆盖（9/9 通过）。

独立 C++ 容量探针以 `g++ -std=c++17 -O2 -Wall -Wextra` 构建，经 `timeout 195` 运行。
用 `memfd` 映射两张同尺寸合成表，逐 4 KiB 页写入，再将映射设为只读。`mincore` 观察到
L1 的 24,750,398 页和 L14 的 24,751,076 页全部驻留。两表在 124.19 秒完成填充，4,096 个
合成 token 共复制 51,904,512 B，首尾行校验通过。运行期间最低 `MemAvailable` 为
73,950,711,808 B（68.87 GiB）。该测量覆盖 RAM 驻留和合成查表，真实权重文件 I/O、量化解码
和 Tiger 往返延迟另测。解除映射并清理临时夹具成功。原始输出在 `results/spec273-c11/local-engram-residency.log`。

使用 `build/unit-tests --run_test=Spec182CanonicalPublisher/FilesystemMaterialCacheUsesCheckedExternalRanges`
和 `build/unit-tests --run_test=Spec233PreparedMetadata/AutomaticFilesystemCacheReopensInFreshProcess`，
分别通过带摘要的文件区段校验及新进程重开。第二个用例禁止 Repo 拉取回调，走现有 C++ 文件路径。
部署上可用作业内私有 `/tmp` 保存原始权重及转换临时文件，在 `/project` 保存能够重建角色工件的
canonical graph、外部权重与摘要绑定的物料元数据。Provider 可重开匹配的角色缓存，首次启动的
Requester 仍需 canonical 源物料。文件物料方案保留依赖与授权的 NDN 流程；全量 1017 转换与文件
冷启动仍需整栈验证。当前 CUDA gather 消费已提供的表张量，跨节点本机 CPU 查表需要独立验证其
接线和延迟。
