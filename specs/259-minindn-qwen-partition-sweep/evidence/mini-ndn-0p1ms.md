# MiniNDN 0.1 ms comparison

2026-12-01 America/Chicago。使用历史周报的七节点星形拓扑和冻结的四轮对话。每轮 32 个输入 token、32 个输出 token。两个 Provider 接入链路各方向均配置 1,000 Mbps、0.1 ms、0% 随机丢包，其余链路保留 1,000 Mbps、2 ms。运行中读回 1 Gbit/s HTB、约 99 μs netem 延迟，未配置随机丢包。

- 源码核对基线 `bc8d4fa1c250e7969149defc5a377ce329cfe6f2`。实验使用 `/usr/local` 11 月 21 日的安装候选。Requester、Repo Server、Provider、DI/Core 库和 Ops 与安装清单一致。Requester SHA-256 为 `6ff5c37603d3dbae369b49fa81fe37a4885397a549ba4aeed62ea8c0b3f3779e`，Repo Server 为 `8a7f3294179ec8f16dbeb794ed82b234211e09feae8d14ef40d841274fdd51e4`。
- 模型是 Qwen3-0.6B INT4 原始 ONNX，SHA-256 `d43d836fc5e240df9013733ccd214972c5d21bd9ec47e574e4f1e359cf90aed0`。tokenizer 和四轮输入 SHA-256 分别为 `aeb13307a71acd8fe81861d94ad54ab689df773318809eed3cbe794b4492dae4` 和 `4fabc39702e9ee47c136c16b645bf03ac2e1e73cb29017cad6867484d7bf0407`，复用了历史实验冻结输入。
- 使用 `sudo /usr/local/bin/ndnsf-di cluster up --config <case>/deployment.json --timing --timeout 600`，分离准备时先用 `cluster prepare --timeout 520`。由已装 `multiturn-oracle --deployment-state <state.json> --require-multi-token --model-reference --require-fixed-role-conversation 32 32` 逐 token 核对。

| Attempt | Observable outcome | Evidence |
| --- | --- | --- |
| Single Provider | Provider 拉取完材料后触发 `DI_NATIVE_ONNX_MATERIAL_LIMIT`，未生成 token。 | `op/evidence/spec234-qwen-int4/3e7d432f9acb442aa87b744a68607d82` |
| PP 14/14 | Repo 材料包的原始发布进入回复接纳后停滞。用本次部署的 `cluster down` 有界收尾。 | `pp/evidence/spec234-qwen-int4/364296b7e3ca4a84b21d93061164311f` |
| Equal TP | 模型材料发布的 INSERT 回执未确认。Requester 退出，未进入正式推理。 | `tp/evidence/spec234-qwen-int4/325be60004a74826ae5aa83bb6d1a906` |
| Single Provider, adjusted assembly budget | 4/4 轮结束，128 token 和参考一致。冷 Provider 请求窗口 198.375 s，Requester 进程墙钟 329.116 s。 | `op-r2/evidence/spec234-qwen-int4/f0ba676c6afb409689a2725a4a8fd53d` |
| PP 14/14, separate Repo preparation | 4/4 轮结束，128 token 和参考一致。冷 Provider 请求窗口 172.824 s，Requester 进程墙钟 173.905 s。 | `pp-r2/evidence/spec234-qwen-int4/5376ea2fb3f546218a128e29b4b368df` |
| Equal TP, separate Repo preparation | 准备入口从已保留的 Repo 状态继续，成功生成 handle。正式推理在全局安装前通过 owner 收尾，未采纳耗时。 | `tp/evidence/spec234-qwen-int4/cd55cc30b2db418f8c51415d4b7bc3ec` 和 `24aa4031ac464d6f9d2fea5f7f758d55` |

修改组装配置前，核对了固定历史版本 `3d0608619`、`origin/KVCache@8027f6c6b` 和当前代码的材料工作集计算。依据维护的 `assembled_model_budget`，把组装上限从 1,053,314,313 调为 3,944,821,796 字节。模型、切法、输入和网络保持原设置。将 Repo 准备与推理拆开，保留实际准备和请求计时。原始运行证据位于 `/var/lib/ndnsf-01ms-20261201`，临时观测文件位于 `/tmp/ndnsf-01ms-prep.zEfvy0pP`。

切换全局候选前，所有旧尝试均完成进程和网络收尾。经核对 owner 和挂载，回收本次独占且可再生的五个布局工作根下的 Repo 和 Provider 缓存。保留原始运行日志、配置、输出及证据。安装前磁盘可用空间回到 21.53 GiB。

## Experimental installation

以 GitHub `Experimental@bc8d4fa1c250e7969149defc5a377ce329cfe6f2` 为准，执行
`./install_ndnsf_stack.sh --source --no-system-packages --components all --with-minindn --prefix /usr/local --jobs 4`。
复用仓库已有 `build/` 和兼容的宿主依赖。安装器重新封存 MiniNDN/Mininet，按验收回执推广原生和 Python 产物，并回收 install-stage。

已通过安装器的 Python smoke、全局依赖闭包检查、关键原生文件与 Waf 产物及安装清单 SHA-256 三方对照、`ldd -r` 和新版 `ServiceUser::prepareManifestPublication`、`RepoClient::publishProducerObject` 符号检查。普通 shell 及 Python 已实查解析到 `/usr/local`。旧用户级入口和 editable 链接备份位于 `~/.local/share/ndnsf/retired-user-overrides-bc8d4fa1c`。

新候选的 Requester SHA-256 为 `7e4192726b61f23a19d0a726f68d985e36fe9f05a02ef6db9a9ab54dd4e45e21`，
Repo Server 为 `bb6d22fbf9b994839829ecf9b7f9686b06ed755553da12ee26e4d0a70b11fe80`，
DI 共享库为 `92a7bd3a478cbee4cf0ddb8435a30fec909fba5c0a3bd464d3561dc99cd9a34b`。
安装日志为 `/tmp/ndnsf-01ms-prep.zEfvy0pP/experimental-install.log`。

新版首次用旧部署配置启动时，三个布局都在 Controller 初始化处退出，日志为
`ServiceController generation writer is unavailable`。调用当前
`tests/fixtures/spec242/prepare-deployment.py` 的 `prepare_file_keyrings`，为每个部署
补齐独立的 Controller 和 Requester 密钥文件。三个配置重新通过已安装的
`ndnsf-di cluster check`。首次失败回执保留为 `experimental/*-pre-keyring-result.json`。

新版测试分别启动 `cluster prepare` 和 `cluster up`。DI 的模型发布日志为
`requested=segment-manifest effective=legacy readiness=requires-writer-manifest-preparation`。
当前 DI 调用 `RepoClient::publishData` 发布模型，源码入口在
`NDNSF-DistributedInference/cpp/ndnsf-di/model-repository-publication.cpp`。

## Experimental measurement

同一全局候选、同一冻结对话。每个布局先单独发布模型，再启动新的 MiniNDN 进程和冷
Provider。两条 Provider 接入链路的四个方向均从运行中的 qdisc 读回设置。Requester
进程墙钟包括首轮 Provider 拉取、组装和启动，排除前置 Repo 发布。请求窗口从第一轮提交
到第四轮完成。每个布局一次。独立 C++ ONNX CPU 参考逐轮核对全部 128 个输出 token
及上下文推进。

| Layout | Repo prepare (s) | Requester wall (s) | First submit to last completion (s) | Oracle | Measurement boot ID |
| --- | ---: | ---: | ---: | --- | --- |
| 1 Provider, complete model | 208.480 | 207.281 | 204.979 | 4/4 turns, 128/128 tokens | `b5f68ecfc1064d5f9fe795d1096a3513` |
| PP, layers 0–13 and 14–27 | 190.845 | 180.145 | 177.947 | 4/4 turns, 128/128 tokens | `ab644c784ac348cca878d0b04b5930bf` |
| TP, two equal ranks | 163.890 | 426.706 | 425.301 | 4/4 turns, 128/128 tokens | `2bed35000db449d99c1b155ab58e91f4` |

三个冷布局均正常结束，清理回执为 `ZERO_NONFORCED`。空闲时回收本次冷单 Provider
和 PP 的 Repo 与 Provider 缓存，共释放 6.581 GiB，保留实验配置、日志、输出与结束回执。
TP 的 Repo 留给暖态批次复用。

## Single-boot warm measurement

按用户指定的暖态口径，固定两台 Provider、NFD、Repo 与 Controller。三种布局各先发一次
预热请求，然后分三次开启独立对话，每次计完整的四轮。请求和模型执行使用全局安装的
C++ 入口。一次性 Python 编排复用安装版 `cluster` 的启动、进程验证、等待与收尾逻辑，
在同一个 MiniNDN 生命周期内串行发起各有限 Requester。

首个批次 `df0089b39cd04bb99094ccffa5afd475` 的 Controller 策略只授权了 TP 角色。
单 Provider 预热在原生选择检查处收到
`Provider lacks controller-authorized collaboration role /Stage/All`，该次无计时样本。
正常收尾后重试，在实验专用策略里按原有分配为两台 Provider 明确声明全部五个角色，
同步更新所有 Requester 的策略摘要。首次失败日志与回执仍在原始证据目录中。

补齐角色策略后的批次 `6b9a4fcd5ae04629af7157f2a8f72e0b` 完成三组单 Provider 暖态
样本（26.467、26.661、29.678 s）及 PP 预热。第一组 PP 计时的首轮中，两台
Provider 均记录 `ACK_PUBLISHED`，Requester 的 ACK 窗口关闭时有 0 个候选，
报 `ACK_CLOSED: DI_NATIVE_NO_ADMITTED_PROVIDER`，无 token。单 Provider 样本及
首个 PP 失败保留在该批证据中。下一批对每种布局至多容许一次同类失败后的额外尝试，
失败样本保留退出状态，耗时统计只用通过核对的样本。

周报采用批次 `97f104dd2f4a4780a9fe31fc55f2bee6`。Provider P0 和 P1 分别是 PID
87507 和 87516。它们从预热到最终 TP 请求一直常驻。运行时读回两个 Provider
接入链路的四个方向均为 1 Gbit/s、约 99 µs、无随机丢包，其余链路保留 2 ms。
每组四轮都用冻结输入，逐轮校验 32 个生成 token，共核对 1,024 个 token。Provider
日志确认实际分配到预定角色，且有效计时请求未重新从 Repo 取模型材料。表格秒数
包含 Requester 启动和准备已存模型引用，排除单独的预热请求。

| Layout | Warm requester wall samples (s) | Median (s) | Median first submit to last completion (s) | Valid / attempted |
| --- | --- | ---: | ---: | ---: |
| 1 Provider | 30.016, 30.357, 31.668 | 30.357 | 27.836 | 3 / 3 |
| PP 14/14 | 40.535, 44.105, 50.348 | 44.105 | 36.557 | 3 / 3 |
| TP 1:1 | 454.287, 602.210 | 528.249 | 508.829 | 2 / 3 |

第三组 TP 首轮只收到一个可用 ACK，P0 未被接纳，退出为
`ACK_CLOSED: DI_NATIVE_NO_FEASIBLE_CANDIDATE`，生成 0 个 token。以同一起动内
两组有效 TP 样本计算中位数。最终正常回收所有进程、命名空间与接口。原始日志在
`/var/lib/ndnsf-01ms-20261201/experimental/tp/evidence/qwen-int4-warm-0p1ms/97f104dd2f4a4780a9fe31fc55f2bee6`，
结构化样本与收尾回执保存在 `/tmp/ndnsf-01ms-prep.zEfvy0pP/experimental/warm-final*.json`。
确认两次 TP 部署均已退出，且没有挂载或进程引用后，回收本次 TP Repo 和 Provider
缓存，释放 11.703 GiB。保留运行日志、配置、输出与源模型，收尾时磁盘可用 19.464 GiB。

## PP/TP isolated retest and CPU profiling fix

旧暖态 TP 的第 2 轮，两组墙钟分别为 99.37 s、139.90 s。两轮 P0 的 ORT 执行累计
为 2.34 s、2.35 s，P1 为 3.72 s、3.68 s。每个 rank 同一轮约有 1,850 次张量
manifest 就绪等待，这些等待区间并发重叠。单独 TP 关闭逐事件跟踪后仍生成 ORT
profile。旧版隔离复测 boot `2ac2b1e3e78a4fa9b0c54759fa814193` 在一轮预热及两轮
计时完成时读回两个 Provider 缓存分别已有 5,822、5,925 份 profile JSON。

源码路径为 `bindNativeRunnerPreparationContext` 写入默认 profile 配置，
`OnnxRuntimeModelRunner::runImpl` 在每次子图调用前后枚举目录并生成和解析文件。
对照 `origin/KVCache@8027f6c6b5e9c339e809da24a85661c183cbb421` 也会为非驻留
会话注入 profile。修复后 CPU 和 CUDA 服务都默认关闭逐次 ORT profile。显式诊断通过
`NDNSF_DI_ORT_PROFILE_PREFIX` 或部署的 Provider 参数 `capture-ort-profiles: true`
开启，保留原有逐 epoch 诊断和驻留会话的加载证据。旧版隔离复测的一组有效暖态 TP
墙钟为 247.508 s，四轮请求窗耗时分别为 41.51、57.91、65.44、75.08 s。关闭旧部署时
两 rank 共生成 18,975 份 profile，合计约 91.2 MiB。

用户随后提供另一台机器的 0.1 ms 暖态结果。P1 采用用户提供的四轮墙钟
37 s（单 Provider）、41 s（PP）、143 s（TP）。本机旧测量保留为故障诊断证据。
默认关闭 profile 的修复通过 7 项 C++ 聚焦测试和 946 项 Python 部署配置测试。
按用户要求取消本机复测安排。全局安装在编译阶段停止，尚未推广新运行时。
