# 本地 native / MiniNDN 验证

本机与Tiger消费同一 installed Controller、ArtifactAuthority、Repo、Provider、Requester
和 deployment schema；Python仅编排。Tiger规则见[portable guide](../TigerCluster/docs/portable-deployment.md)。

## 维护入口

~~~bash
ndnsf-di cluster check --config deployment.json
sudo ndnsf-di cluster up --config deployment.json --timeout <seconds>
sudo ndnsf-di cluster status --config deployment.json
sudo ndnsf-di cluster down --config deployment.json
~~~

MiniNDN使用 platform.kind=minindn，声明绝对topology路径与其SHA256，
nodes覆盖全部拓扑主机。每个managed NFD使用独立socket，各actor使用独立凭据HOME。
本机/MiniNDN up的当前最大timeout为3600秒；状态与失败仍以原生结果为准。
有线性能基线使用每条直连的单向 `delay=0.05ms`，对应约 0.1 ms 的传播往返时延。
记录拓扑摘要、链路延迟与带宽，匹配比较使用同一拓扑。历史兼容入口和显式网络扰动
沿用各自的拓扑参数。

维护的 Qwen 实验入口是 `Experiments/NDNSF_DI_Qwen06B_Native_Minindn.py`。
`run --deployment deployment.json --verify` 使用安装态部署入口开启计时并运行独立的未切分 C++
模型参考。部署配置未包含本地参考源路径时，用 `--model-reference-source` 传入冻结的参考描述符。
先读当前 --help/schema，再使用明确支持的参数。
历史 --profile/stage/native-tracer 入口属于兼容实验，不证明统一部署路径。

LlamaServer 本地 GGUF 聊天使用 `Experiments/NDNSF_DI_LlamaServer_Minindn.py`。
`check --deployment deployment.json` 审核冻结配置，`run --deployment deployment.json`
通过已安装的原生 Requester 和 Provider 执行。配置使用 `GGUF_FOLDER` 和
`gguf-llama-chat`。同一准备模型上的多条独立聊天请求可用
`request.workload: {"mode": "closed-loop", "concurrency": 1}` 和各自的 `turns`。
运行只需配置中已经封存的本地模型材料。使用 `native-toy --help` 查看本机 toy 入口。
单独验收语义缓存网络路径时，以 MiniNDN 所需的权限运行
`examples/python/NDNSF-DistributedInference/llama_server/run_semantic_cache_network_smoke.py`
并指定 `--prefix` 和 `--output-dir`。默认四次请求复用同一个原生 Provider，结果来自
`cache-network/result.json`，其中包含逐请求缓存状态、真实 HTTP 调用数和进程退出回执。
`run_semantic_cache_provider_smoke.py` 复用这一运行路径，默认提交八次请求，可加
`--metrics-csv` 和 `--summary-json`。汇总延迟取 Requester 墙钟时间，token 节省比为估算。
用 `native-toy --cache-isolation --prefix ... --output-dir ...` 单独复验两个已授权
Requester 在同一个 Provider 上的响应缓存隔离。组合 smoke 也包含该用例。
交互式示例 `examples/python/NDNSF-DistributedInference/llama_server/user.py` 由已安装的
Python 原生绑定消费运行中部署的 Requester JSON。用 `--config` 指定该文件，`--prompt`
指定聊天内容。`--requests` 或 `--duration-s` 在同一个已准备模型上提交独立完整请求。
`--dry-run` 输出发送前的聊天 JSON，可单独运行。
单独启动示例 Controller 或 Provider 时，`controller.py` 和 `provider.py` 接收安装前缀
`--prefix`，并把 `--` 后的参数交给 `App_ServiceController` 或 `di-native-provider`。
Provider 可传 `-- --config /path/to/provider.json`，文件使用原生本机 Provider schema，
GGUF 聊天运行参数通过 `--gguf-chat-runtime-config` 引用。
向运行中的 DistributedRepo 发布模型时，使用
`examples/python/NDNSF-DistributedInference/llama_server/deploy_artifacts.py --prefix ... --config requester.json`。
Requester JSON 填入 `model_input.mode=publish-stored`、目标 Repo、准备状态和私有句柄路径。
发布物是 GGUF 模型包。llama-server 可执行文件由 Provider 本机运行配置固定。
通过 `NDNSF_DI_Run_Minindn_Regressions.py --case llama-server-local`
或 `NDNSF_Run_Minindn_Quick_Checks.py --case di-llama-server` 跑完整的安装态 toy smoke。
两条入口都接收 `--native-install-prefix` 与 `--results-dir`，并验收模型切换、材料拒绝、
语义缓存、预热放置和持久 Repo 缓存重开。Quick Checks 的 `all` 在提供这两个参数时
包含该用例。

本地持久 Repo 中的 GGUF 分片由同一安装前缀的 `di-prepare-model-cache` 取回。
发布和取回都使用同一份封存 manifest 与真实发布者的完整 NDN 前缀。

~~~bash
di-prepare-model-cache --gguf-manifest cache-identity.json --gguf-repo-dir /path/to/repo \
  --producer /example/model-publisher --gguf-source-dir /path/to/shards
di-prepare-model-cache --gguf-manifest cache-identity.json --gguf-repo-dir /path/to/repo \
  --producer /example/model-publisher --cache-root /path/to/gguf-cache \
  --source-digest "$admitted_digest" --max-source-bytes "$admitted_bytes"
~~~

第二条命令先核对声明的 manifest 摘要和源文件总预算，再读回并验证分片，最后提交按摘要索引的
GGUF 文件夹。Requester 与 Provider 可恢复到各自的缓存根。可用 `llama-server-repo-cache-toy`
本机回归核对重开 Repo、按名读回和完整推理。缓存命中且通过校验时直接复用已有内容。

向本机分布式 Repo 发布 GGUF 聊天包时，部署配置使用 `operation=prepare` 与
`requester.model_input.mode=publish-stored`，并声明 `catalog.source.gguf_folder`、
Repo 目标、私有句柄和 preparation journal。通过 `ndnsf-di cluster check/up --config`
执行。收到 `PUBLISHED` 后保留私有句柄和 journal，重启 Repo 后用相同 journal 重跑可核对
原发布的签名证明。

本机 GGUF 聊天冷启动验收使用同一 Repo 存储及私有句柄。把部署的
`requester.model_input.mode` 改成 `stored`，移除 `preparation_state_file` 和
`catalog.source.gguf_folder`，保留模型和配方摘要。给 Provider 配置一个空 GGUF 缓存根，
再通过 `NDNSF_DI_LlamaServer_Minindn.py run --deployment` 提交完整请求。用同一 prompt
的本机输出核对完整结果，并检查任务结束后 Provider 的临时明文目录已经回收。
需要同模型本机对照时，运行 `NDNSF_DI_Run_Minindn_Regressions.py --case llama-server-real-minindn`，
传入 `--deployment` 和新的 `--results-dir`。使用 `stored` 时加 `--baseline-folder` 指向
独立的同摘要目录。脚本校验全部分片与可执行文件，逐轮重放同一请求并比较完整应答。

NativeTracer 全网 campaign 通过安装态控制环境运行
`python run_llm_full_network_campaign.py --case-manifest cases.json --out-root new-results`。
清单是 JSON 数组，每项包含 `mode`、`workload`、`deployment` 和
`expected_outputs`。后者按部署的 `requester.turns` 顺序列出独立参考文件。
两个文件路径字段可以相对于清单。每项使用独立的部署 ID 与输出路径，调度模式、间隔和并发
由 `requester.request.workload` 决定。只有声明 `allow_drops: true` 的场景允许本地背压
丢弃。速率 sweep 使用相同清单，传给 `run_rate_sweep_campaign.py --minindn-case-manifest`，
并在需要时用 `--minindn-rps-list` 核对实际配置的开环到达速率。
布局和自动放置分别由 `run_layout_campaign.py` 和 `run_auto_assignment_campaign.py` 启动，
使用同一 `--case-manifest` 参数。每项额外声明 `expected_providers_by_role`，例如
`{"Whole": "/example/provider"}`。核对以原生 Provider 的完成回执为准。
Provider 准入使用 `run_provider_admission_campaign.py`。预期拒绝的轮次在
`expected_outputs` 对应位置填写 `null`，并在 `expected_rejections` 按 1 起始的轮次
填写 `code`、`boundary` 和 `message_contains`。该轮需有匹配的原生拒绝回执且无输出。
若场景在请求中主动停止 Provider，给同一轮声明
`provider_stop: {"actor": "provider-1", "request_index": 1}`。运行器等原生
`RUNNER_READY` 后执行本机 Ops 的定向停止，并保存该部署 boot 的停机回执。
文本流的同请求替换使用 C++ `DiProcess/NativeStreamReplacement*`，分别在首 token
前后暂停主 Provider。
给 `di-prepared-process` 提供 `NDNSF_TEST_RUNTIME_PREFIX` 和对应 `LD_LIBRARY_PATH`；
前缀需要安装 ONNX assembly worker 和 native-source-inspect。选择器用私有 NFD
运行单次替换及无备用 Provider 的终止用例，并核对完整原生结果、请求身份及清理。
首 token 后的用例还核对备用 Provider 的前缀重算、后续发布计数和独立 token 序列。

宿主应用 API 的 toy smoke 由 `Experiments/NDNSF_DI_AppApi_Smoke.py` 调用现有 C++
进程验证器。Waf 构建 `di-prepared-process`，候选安装包含 `--install-experiment-fixtures`。
用与安装绑定匹配的 Python 执行，并以 `--build`、`--runtime-prefix`、`--python-site` 指向
验证器、安装前缀和 Python site-packages。成功时输出 `APP_API_NATIVE_TOY_OK`。

Provider 可用 `parameters.tensor-segment-bytes` 配置 DI 张量分段的载荷上限，默认 7,000 B。
做大对象验收时将其与 `exact-packet-disk-mib`、实际 Producer 名、签名方案和拓扑一起记录。
安装版在已认证 ACK 中声明分段上限，并对每个实际签名包及整批保留执行现有 wire 检查。

同一执行组的 Provider 用 `parameters.tensor-auth` 选择内部张量认证方式，命令行参数为
`--tensor-auth`。请求、ACK、Selection 和响应继续独立验签。各模式均保留张量加密。

| 配置 | 线上认证 |
| --- | --- |
| `hmac-salt`（默认） | 每组随机生成 salt，分别加密给获准成员。清单、分段和反馈共用组 HMAC。任一组员都能冒充组内发布者 |
| `rsa` 或 `ecdsa` | 每个 Data 包均用指定证书签名并验签 |
| `rsa-manifest` 或 `ecdsa-manifest` | 多段对象按指定算法签清单根，接收端按清单验原包。单段、反馈或未封定清单几何时逐包签名 |

整组使用相同配置。全员声明 `tp-shared-members-v1` 且使用组 HMAC 时，长度已封定的
`TOKEN_FINAL` 共享 TP 贡献按段认证，所有接收者取同一组原包，无需额外的清单根。
旧端没有声明组能力时，在封定前协商原有双端或证书路径。
已选 HMAC 后密钥缺失或验证失败即终止。显式证书模式需本机具备相应证书，避免再配
冲突的 `enable-segment-manifest`。按需取件 `tensor-on-demand` 只控制调度。
要求签名清单的请求保留原约束。独立的 EP3 流沿用按方向派生的双端 HMAC。

Qwen CPU TP 三轮验收可直接对已有部署收据重放独立参考。使用同一安装前缀和本次部署
的状态文件，其路径为 `deployment.json` 中的 `storage.state_root` 加
`deployment_id/state.json`。Requester 正常退出后，确认所有角色和 MiniNDN
网络均已关闭，再用同一部署用户运行以下命令。

~~~bash
sudo /path/to/prefix/bin/multiturn-oracle \
  --deployment-state /path/to/state.json --require-multi-token --model-reference
~~~

检查每轮的实际输出数、检查点认证和提交前缀。该对照逐 token 比较独立 CPU 输出，
并报告 `providerStateValuesCompared`，据此判断是否做了 Provider 内部状态数值比较。

用 `--with-tests` 安装 DI 后，从源码树外运行同批次的 ONNX 安装探针：

~~~bash
env -u LD_LIBRARY_PATH -u LD_PRELOAD \
  /path/to/prefix/libexec/ndnsf-tests/onnx-source \
  --run_test=Spec233OnnxSource/InstalledSourceProbeUsesTheCurrentFloatingContractAbi
~~~

它启动同目录的 `automatic-source-probe`，验证实际安装库返回的 ONNX 合约版本、
浮点事实和摘要。

宿主的 MiniNDN 环境随[普通 DI 安装](installation.md#minindn-宿主运行环境)交付。
YOLO 网络验证使用原生 Requester 和 Provider。准备冻结的候选 JSON、候选 SHA-256 和匹配的模型后，运行以下命令并检查 `YOLO_2X2_NATIVE_REQUESTER_MININDN_OK` 及其推理记录。

~~~bash
sudo -E python3 Experiments/NDNSF_DI_Run_Minindn_Regressions.py \
  --case yolo-2x2 --spec201-candidate "$candidate" \
  --spec201-candidate-sha256 "$candidate_sha256" --model "$model"
~~~

授权 MiniNDN 实验用 `Experiments/run_authorization_evaluation.py --mode minindn`，
显式传入 `--ndn-svs-source`、`--output` 和所选构建的 `--unit-tests`。
它记录三个原生进程实际解析出的同一个 NDN-SVS 库。

Wi-Fi gRPC 比较在运行实验的同一个 Python 环境中加载服务器、客户端与仓库内的
protobuf 生成文件。Python 3.8 可用 `python -m pip install -r
Experiments/gRPC/requirements-py38.txt` 准备依赖，再用该解释器运行 launcher。
只有重建 gRPC 上游源码时，才需要初始化 `Experiments/gRPC/grpc` 固定 gitlink
`b8a04acbbf18fd1c805e5d53d62ed9fa4721a4d1` 及其子模块。
独立 Repo 兼容性探针 `spec192-repo-client` 要用
`NDNSF_NDN_CXX_SOURCE_TREE` 指定 ndn-cxx 源树，固定提交
`1204b7528986bea82651f3fa9088c165667cd598`。对应的候选凭据构建器
`tests/minindn/build_candidate.py` 接收 `--ndn-cxx-source` 和
`--output-dir`，在 checkout 外的新目录构建并安装候选库及 Python 绑定。
使用同一个装有 setuptools、pybind11、PyYAML、python-ndn、cryptography 和
MiniNDN 的 Python 解释器构建与验收。绑定构建禁用用户 site-packages。
默认使用安装器锁定的 NDN-SVS。需要指定其它 SDK 时，
`--svs-source` 和 `--svs-build` 必须同时提供，并符合 Waf 的 SDK 路径要求。
用 `run_spec192_real_cpp_repo.py --build-receipt` 选择该目录中的构建凭据。
加上 `--campaign-case` 和 `--preflight-only` 可以验证凭据及运行库而无需启动 MiniNDN。

Wi-Fi 逻辑测试可以单独用 MiniNDN 的基础 Python 包运行。执行 Wi-Fi 拓扑还需
Mininet-WiFi 的 `mn_wifi`、wmediumd 及实验权限。离线 Qwen workload 校验使用
Python 3.10 加 `tokenizers==0.21.4` 和 Jinja2；Ubuntu 20.04 的 Python 3.8
没有该 tokenizer 版本的预编译 wheel。当前 ONNX CPU 原生路径使用安装器交付的
原生 tokenizer 桥接库。

Go SVS 对照实验从 `Experiments/GoExperiment_AutoConfig.py --preflight-only`
核对拓扑及 tracked Linux x86_64 版 `syncps` 的 SHA-256。需要在其它 ABI 下
构建时，用 Go 1.23 在 `Experiments/` 执行
`go build -mod=readonly -o /absolute/scratch/syncps syncps.go`，通过
`--syncps` 和 `--syncps-sha256` 指定产物。模块依赖由 `go.mod` 和
`go.sum` 固定。实际运行需 MiniNDN、NFD、NLSR 和独立输出目录。

## 最短有意义的检查

- 固定source/model/tokenizer/config、实际安装程序/库以及当前图的quantization和IO dtype。
- 先沿配置→Catalog→Selection→Handler→worker→runner→结果走源码，检查生产接缝。
- 共享机制修改先做受影响native C++回归，再做小模型installed cold/warm。
  内部helper、同进程Dummy Face、手填plan/inputs不替代实际两个Provider进程。
- 调试可先用2个token覆盖反馈/decode；正式输出长度及warm条件服从任务要求。
  新准备的qwen06b-tp-cpu验收固定24/24/24个新输入、每轮32输出、无自动BOS，
  committed prefix为56/112/168。旧25/24诊断数据保留原身份，不混作这套验收输入。
- 原生独立参考核对结果和必要状态；自然退出、错误边界及角色清理单独验收。
  Repo改动先以生产读API写入、重新打开实例、按名读回。
- TP存在steps时，生产投影round-trip必须保留每条step/slot及唯一scope。
  提前发Interest不等于阻塞；确认谁真正等待future。缺绑定应前置拒绝。

## 记录和关闭

每个请求保留request/attempt、role、epoch和候选身份。追加统计只读取本次run，
模型量化标签与真实MatMulNBits/MatMulInteger及activation类型要一致。
将可重算统计归档到当前任务证据位置，关闭后回收自己的临时副本，保留模型和有效缓存。
本地通过只证明相应本地条件，不自动成为Tiger、CUDA、跨物理节点或大模型资格。

本页收敛了旧 docs/ndnsf-di-minindn-environment.md 与
docs/ndnsf-di-qwen06b-local-experiments.md 的现行操作；旧Spec184构建目录和profile示例不再是默认。
