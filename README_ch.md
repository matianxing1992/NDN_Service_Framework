# ndn_service_framework

NDNSF 是一个基于 Named Data Networking 的通用动态 service framework。本仓库包含
C++ core runtime、Python bindings、distributed repo prototype、distributed inference
package，以及用于应用驱动验证的 UAV application。新应用应使用统一 service name 和动态
user/provider/controller API。旧的 generated service/stub 路径已经不再是支持的新开发方向。

当前主要组件：

```text
ndn-service-framework/        C++ core runtime 和通用动态 API
pythonWrapper/                Python 业务逻辑 API 和进程编排
NDNSF-DistributedRepo/        Distributed repo prototype 和 Python binding
NDNSF-DistributedInference/   高层 distributed inference package
NDNSF-UAV-APP/                基于 NDNSF 的 UAV network application
examples/                     C++ 和 Python smoke/regression examples
Experiments/                  MiniNDN 和实验 harness
RELEASE/                      本地 release packaging artifacts 和 manuals
```

框架贡献本身是 service runtime：provider discovery、permission distribution、
NAC-ABE-backed message protection、一次性 token handshake、ACK/Selection/Response
execution、面向已知 provider 的 Targeted invocation、同进程 trusted local invocation、
基于 ServiceContainer 的进程内组合，以及通用 large-data reference abstraction。
UAV 和 DistributedInference 是应用层 workload，用来验证并压力测试这些框架机制。

### 选择 C++ 调用接口

独立任务用 `RequestService`。一个请求可以选择多个提供者。若 B 需要 A 的输出，
只列出 A 和 B 还无法表达由谁产生输入。

- 已知角色和依赖时，用 `RequestCollaboration`。收集 ACK 和最终决策时都可能
  调用选人策略，因此策略应避免副作用。
- 需要根据报价确定角色时，用 `BeginCollaboration`。应用从闭窗集合生成分工，
  填入所需的租约绑定，再回到用户的 Face 线程提交。

```cpp
// plan 已包含角色、依赖和原请求的时间预算
plan.setSelectedParticipants(std::move(participants));
user.CommitCollaborationPlan(closure.requestId, closure.digest, std::move(plan));
```

新方法用已选分工的快照替换原策略。Core 核对所有成员的正 ACK 后才发出
Selection。同一提供者可承担不同角色，每个角色只能算它一次。旧版流式计划须实际
选中一个终端成员。V3 会在发布请求前拒绝旧版流式选项。改动制品 Data 名称
会与已接受的计划冲突。提交成功后仍需等待
结果。异步规划可以在闭窗回调返回后、原请求到期前提交。若放弃规划，在 Face
线程调用 `CancelCollaboration` 释放请求。

把依赖两端的生产者和消费者都列入 `plan.roles`。必需依赖的每个角色都要选到人。
若只要求角色到场，可将 `keyScope` 留空。多条依赖共用同一范围时，Core 汇总所有
端点角色。若在 `plan.keyScopes` 中显式列出成员，名单须覆盖全部端点，也可以另授
其他角色访问权。接收者不同时请分设范围。预设分工的 V3 请求可以为每名成员
提供 `scopeKeyData.<scope>` 外置引用，也可以让 Core 生成密钥。

V3 处理器从 `assignment.selectedRoleProviders` 读取每个角色的完整名单。
`assignment.roleProviders` 只列出由单人承担的角色。名单说明应当接收谁的输出，
消费者仍要在计算前核验收到的数据是否属于本次操作。

当前 NDNSF-DI 本机部署结论是有证据支持的 **BLOCK**，不是生产 PASS：evidence
integrity 与 correctness 通过，但固定 1 RPS 性能、live recovery、operations 和 soak
未通过或未执行。真机工作只归 Spec 106。架构、CLI、构建测试、实验和 release 细节见
[`docs/NDNSF-DI-deployment-candidate.md`](docs/NDNSF-DI-deployment-candidate.md)，
本机运维步骤见
[`packaging/ndnsf-di-systemd/README_ch.md`](packaging/ndnsf-di-systemd/README_ch.md)。

## 1. 前置条件

为了保证整个软件栈的版本一致，建议使用下面这些仓库：

```text
ndn-cxx: https://github.com/matianxing1992/ndn-cxx
NDNSD:   https://github.com/matianxing1992/NDNSD
ndn-svs: https://github.com/matianxing1992/ndn-svs
NAC-ABE: https://github.com/matianxing1992/NAC-ABE
NDNSF:   https://github.com/matianxing1992/NDN_Service_Framework
```

推荐使用下面的安装脚本。脚本会先检查外部 NDN 依赖是否已经安装；如果缺少某个依赖，它会从上面的仓库列表 clone 对应源码，编译安装依赖，然后再编译安装 NDNSF。

## 2. 安装

推荐使用仓库顶层的一键安装脚本：

```bash
sudo ./install_ndnsf_stack.sh
```

首次安装后，固定复用`<checkout>/build`（普通构建、发布候选和全局安装）及
`<checkout>/build-ASAN-UBSAN`（插桩诊断和测试）两套目录。Waf配置／锁状态、对象、
生成头文件和链接产物独立；ASan/UBSan测试须核实加载插桩库。全局安装入口只接受普通
`build/`，禁止安装诊断目录；正常运行和资格验证仍使用全局安装的程序、库和绑定。
先修configure／`--out`接线并正常生成配置，禁止手改`_cache.py`等Waf缓存绕过失败。
保留增量缓存，按需清理失效产物，不按Spec、时间或重试创建副本。当前bootstrap安装脚本
要求源码树外的临时构建目录；安装结束应收尾清理，不能把它留成额外正常build。

该脚本按依赖顺序安装整个栈：

1. 安装 NDNSF 栈默认需要的编译/运行时系统包。
2. 使用 `pkg-config` 检查外部依赖。
3. clone、编译并安装缺失依赖：`ndn-cxx`、`NDNSD`、`ndn-svs`、`OpenABE` 和 `NAC-ABE`。
4. 使用 `waf` 编译 NDNSF C++ 核心和仓库内的 C++ 子项目。
5. 安装 NDNSF Python wrapper 包 `ndnsf`。
6. 安装 NDNSF-DistributedRepo 的 Python binding `py_repoclient`。
7. 安装 NDNSF-DistributedInference Python 包。
8. 运行一个很小的 Python import/API smoke test。

默认系统包集合用于编译和运行：

```text
ndn-cxx, NDNSD, ndn-svs, OpenABE, NAC-ABE, and NDNSF
```

按需启用额外依赖组：

```bash
# 测试和文档常用额外包。
sudo ./install_ndnsf_stack.sh --with-system-tests-deps

# MiniNDN/Mininet 实验常用额外包。
sudo ./install_ndnsf_stack.sh --with-minindn-deps

# 从源码编译 NFD/NLSR 时常用额外包。
sudo ./install_ndnsf_stack.sh --with-nfd-nlsr-deps
```

`apt-get install` 是幂等的，已经安装的包会由包管理器自动跳过。

默认情况下，依赖源码会复用或 clone 到 `install_ndnsf_stack.sh` 旁边的 `dependencies/` 目录下。如果目录不存在，脚本会自动创建。也可以用 `--deps-dir` 指定其它源码目录：

```bash
sudo ./install_ndnsf_stack.sh --deps-dir ./dependencies
```

如果依赖已经安装好，只想重新编译 NDNSF：

```bash
./install_ndnsf_stack.sh --no-dependencies --no-system-install
```

如果想强制重新编译所有外部依赖，可以从本地源码树或重新 clone 的仓库构建：

```bash
sudo ./install_ndnsf_stack.sh --force-dependencies
```

### OpenABE 和 OpenSSL 说明

NAC-ABE 依赖 OpenABE。上游 OpenABE 对 OpenSSL 版本比较敏感，目前最稳定的是与 OpenSSL 1.1.x 一起构建。Ubuntu 20.04 默认提供 OpenSSL 1.1，但 Ubuntu 22.04 和 24.04 默认提供 OpenSSL 3。为了避免替换系统 OpenSSL，当缺少 `libopenabe` 时，安装脚本会使用 OpenABE 私有的 OpenSSL 1.1 依赖来构建 OpenABE。私有 OpenABE 会安装到：

```text
dependencies/local/openabe
```

这样可以在较新的 Ubuntu 上保持 OpenABE/NAC-ABE 兼容，同时不改变 `apt`、`git`、`curl`、Python 等系统工具使用的 OpenSSL。

如果是源码树开发，或者不想把 C++ 库和头文件安装到系统目录，可以使用：

```bash
./install_ndnsf_stack.sh --no-system-install
```

常用变体：

```bash
./install_ndnsf_stack.sh --configure --with-examples
./install_ndnsf_stack.sh --configure --with-tests
./install_ndnsf_stack.sh --no-system-install --with-examples
./install_ndnsf_stack.sh --no-dependencies --no-system-install
```

必要时可以覆盖依赖仓库 URL：

```bash
NDNCXX_REPO_URL=https://github.com/matianxing1992/ndn-cxx \
NDNSD_REPO_URL=https://github.com/matianxing1992/NDNSD \
NDNSVS_REPO_URL=https://github.com/matianxing1992/ndn-svs \
OPENABE_REPO_URL=https://github.com/zeutro/openabe \
NACABE_REPO_URL=https://github.com/matianxing1992/NAC-ABE \
sudo ./install_ndnsf_stack.sh --force-dependencies
```

仍然可以手动只安装 C++：

```bash
./waf configure
./waf
sudo ./waf install
```

当前开发机的 C++ 工具链是 GCC 10：`/usr/bin/gcc-10` 和 `/usr/bin/g++-10`，
由 `install_ndnsf_stack.sh` 对 Waf 构建图和 CMake 构建的 NAC-ABE 依赖统一固定。
不要用 Ubuntu 20.04 默认的 GCC 9.4 构建本树：它会在大型 TU 上产生非确定性的
内部编译器错误（`ggc_set_mark, at ggc-page.c:1547` 和
`instantiate_decl, at cp/pt.c:24765`），几行的 ndn-cxx/Boost 探针同样会触发，
1 路和 6 路并发都一样。更换编译器会改变产物身份，跨编译器的测量结果必须重新基线。

当前开发机为 6 vCPU / 9.7 GB RAM，日常原生构建使用 `./waf build -j4`：
六路会把本树压进 swap（实测 6 个 `cc1plus` 合计约 7.0 GB、可用内存 199 MB、
swap 4.3 GB），四路约 4.4 GB、swap 1.7 GB。六路默认只适用于单个 TU 装得下的构建树，
详见 `docs/native-build-parallelism.md`。
同一 Waf 树只运行一个构建进程，也不要叠加独立的原生依赖构建。观察可用内存和
`vmstat 1`；只有出现持续换页或桌面卡顿时，当前调用安全收尾或停止，下一次才降为
`-j2`。这是本机执行策略，不是已经测得的加速保证；其他主机和容器 builder 需单独
核对资源。

如果本批只修改 `NDNSF-DistributedInference/`，应复用已经验证的 Waf 构建树，
只选择受影响的 DI 目标和定向测试。不要因为批次编号变化就重编 Core、Repo、UAV，
也不要清空构建目录或新建全量构建。只有共享头文件、生成输入、构建配置、ABI 或依赖
变化时，才扩大到传递消费者，并在当前 Spec 证据中记录实际构建边界。

`integration-tests` target 与可安装 DI library 使用同一个递归 DI core/adapters 源闭包。
新增 native translation unit 时保持这个自动闭包，不要恢复手工子集；批次需要集成选择器时，
在已验证构建树中显式执行 `./waf build --targets=integration-tests -j4`。

如果手动安装，并且需要 Python API，请在 C++ 编译后安装这些 Python 包：

```bash
python3 -m pip install -e ./pythonWrapper
python3 -m pip install -e ./NDNSF-DistributedRepo/pythonWrapper
python3 -m pip install -e ./NDNSF-DistributedInference
```

### 2.1 MiniNDN quick checks

每次更新 API 或实验脚本后，可以先跑短 MiniNDN/script 健康检查：

```bash
python3 Experiments/NDNSF_Run_Minindn_Quick_Checks.py
```

默认 suite 会先对更新过的 NDNSF、Repo、DI 和 UAV MiniNDN 实验脚本做
syntax/import sanity 检查，然后调用较长旧实验 launcher 的 no-MiniNDN
quick-smoke 分支。之后它会覆盖 Python HELLO MiniNDN smoke、DistributedRepo 单对象
MiniNDN quick smoke、DI runtime-compatibility contract smoke、DI Qwen GGUF +
llama-server 本地 smoke、DI 本地 YOLO layout smoke，以及 UAV launcher quick smoke。
较慢的 DI native-provider MiniNDN smoke 默认不跑；需要时显式加：

```bash
python3 Experiments/NDNSF_Run_Minindn_Quick_Checks.py --include-di-minindn
```

## 3. 使用方法

### 3.1 通用动态 API，新应用推荐使用

新应用应该直接使用 framework-core 的通用动态 API。

Provider 侧：

```cpp
ndn_service_framework::ServiceProvider provider(
  face,
  ndn::Name("/muas/group"),
  providerCert,
  aaCert,
  "examples/trust-any.conf");

provider.addHandler<ObjectDetectionRequest, ObjectDetectionResponse>(
  ndn::Name("/ObjectDetection/YOLOv8"),
  [](const ndn::Name& requesterIdentity,
     const ObjectDetectionRequest& request,
     ObjectDetectionResponse& response) {
    // 服务逻辑从这里开始。
    response.set_label("person");
  });
```

User 侧：

```cpp
ndn_service_framework::ServiceUser user(
  face,
  ndn::Name("/muas/group"),
  userCert,
  aaCert,
  "examples/trust-any.conf");

ObjectDetectionRequest request;
request.set_image("frame-bytes");

user.RequestService<ObjectDetectionRequest, ObjectDetectionResponse>(
  ndn::Name("/ObjectDetection/YOLOv8"),
  request,
  300, // ACK collection window，单位 ms。
  ndn_service_framework::strategy::FirstResponding,
  1000, // 总 response timeout，单位 ms。
  [](const ObjectDetectionResponse& response) {
    // 处理 typed response。
  },
  [](const ndn::Name& requestId) {
    // 处理 timeout。
  });
```

对于新的 C++ application code，建议把公开 API surface 控制在下面这组入口：

```text
Provider normal service:       addHandler<RequestT, ResponseT>(serviceName, handler)
Provider known-target service: addTargetedService(serviceName, handler)
User normal service:           RequestService<RequestT, ResponseT>(serviceName, request, ackMs, policy, timeoutMs, onResponse, onTimeout)
User known-target service:     RequestServiceTargeted<RequestT, ResponseT>(provider, serviceName, request, onResponse, onTimeout, timeoutMs)
Same-process helper:           ServiceContainer::addLocalService<RequestT, ResponseT>(serviceName, handler)
```

接受 raw `RequestMessage`、legacy integer strategy、或显式 provider list 的低层 overload
仍然保留给 framework internals、tests 和兼容用途，但不建议作为新应用的起点。

对于已经知道目标 provider 的低延迟命令，例如 UAV flight-control/MAVLink
执行，使用 targeted invocation。Targeted invocation 仍然使用 NDNSF 的
`RequestMessage`/`ResponseMessage`、签名、权限检查、一次性 token 检查和
replay 防护。它只有在这个 provider/service 已经 bootstrap 出一批 token pair
之后，才跳过普通 ACK/Selection 阶段：

```cpp
provider.addTargetedService(
  ndn::Name("/UAV/MAVLink/Execute"),
  handler);

user.RequestServiceTargeted<MavlinkCommand, MavlinkResult>(
  ndn::Name("/example/uav/drone/A"),
  ndn::Name("/UAV/MAVLink/Execute"),
  command,
  onResponse,
  onTimeout,
  timeoutMs);
```

已知 provider 的低延迟调用只使用 `Targeted` API 名称。旧的 Direct API 名称
不再作为兼容别名保留。

Targeted invocation 的安全模型：

```text
第一次调用或 token 用完后的 refill:
  TargetedBootstrapRequest -> ACK -> SELECTION -> RESPONSE
  provider 的 response 会带回一批后续使用的一次性 token pair。

有缓存 token pair 时的 fast path:
  REQUEST -> RESPONSE
  request 携带一个没用过的 ProviderToken。
  response 回显与之配对的 UserToken。
  provider 在执行 handler 前消费这个 ProviderToken。
```

这样已知 provider 的控制命令仍然可以低延迟执行，同时不丢失 provider
authorization 和 replay resistance。缓存 token pool 用完后，下一次
`RequestServiceTargeted(...)` 会自动重新走 bootstrap/refill 流程。

### 请求级机密性

对于已经配置 Controller 且安装了签名 `ControllerVersion` 的 runtime，普通
V2 request 默认使用请求级机密路径。NAC-ABE 只保护 Provider 选择前的服务级
discovery descriptor；选择完成后，User 发布精确名字的 Input Data，Provider
返回 inline 或 segmented Response Data。输入和结果使用一次 invocation 新建的
AES-GCM key，并绑定 requesting User、selected Provider、request、attempt 和
ControllerVersion。请求级 Targeted 调用会使用有界的
bootstrap/ACK/Selection 路径，以便携带 recipient-bound key envelope；只有非请求级
兼容流量继续使用 token-only Targeted fast path。旧的 service-wide response-key
carrier 与其临时回退开关 `NDNSF_REQUEST_SCOPED_COMPATIBILITY` 已在跨用户机密性与
ControllerVersion 撤销 MiniNDN 门通过后移除（Spec179 T012）：配置了 Controller
runtime 时，request-scoped 路径是唯一受保护的 V2 invocation 模式，残留的
`NDNSF_REQUEST_SCOPED_COMPATIBILITY=1` 环境变量会被忽略。没有 request-scoped
invocation 状态的大响应现在以类型化错误 fail closed，而不会回退到已移除的
service-wide carrier。

### 如何选择传输 API

NDNSF 把连续发布和按名字精确获取对象分开：

- **LiveStream API**（`ServiceProvider::createLiveStream` 和
  `ServiceUser::openLiveStream`）适合 video、telemetry、log 等 live 或 near-live
  序列。应用在生产前预留有语义且不可变的 Data name；带签名的连续 Mapping Data
  让 Core 把内部 cursor 解析为原始 name，并维持有界的未来 exact-name Interest。
  payload Content 对 Core 是 opaque bytes，不再包成嵌套 Data；可选的一丢失 XOR
  恢复也只作用于这些 opaque bytes。
- **large-data / segmented object path** 适合大文件、model artifact、catalog
  snapshot、导出的完整录像文件和 DI tensor bundle。这类对象本来就有精确的 NDN name，
  应该用 large-data helper 或 `CollaborationContext::publishLargeNamed(...)`
  发布，并用 `fetchLarge(...)` / SegmentFetcher-style retrieval 按名字获取。

UAV 直播和它的持久化包历史使用同一组 canonical LiveStream Data：应用把完全相同的
已签名 wire 保存到 Repo，并通过 manifest/catalog 让历史回放重新进入普通 stream
consumer。只有另行导出的完整 MP4 才走 large-data path。

简单说：stream 是持续发布的序列；large object 是按 exact name 获取的完整对象。

最小生命周期：

```cpp
auto publisher = provider.createLiveStream(definition);
auto reservation = publisher->reserveAhead(semanticDataName);
publisher->publish(reservation, opaqueBytes);
auto descriptor = publisher->activate(readiness);

auto consumer = user.openLiveStream(descriptor, options);
consumer->start();
// onItem 收到经过 Provider 验证、保留语义名称的 opaque bytes。
consumer->stop();
```

加密仍由应用负责：先加密再调用 `publish`，在 `onItem` 中解密并决定是否接受。
Core 不接触密钥或明文。`Latest`/`Beginning` 起点、status/stop、有界重试、预取策略
回退以及可选 FEC 都属于共享 C++/Python API。详见
[`docs/streaming-substrate.md`](docs/streaming-substrate.md)。

配对的 30-cell MiniNDN campaign 最终保留 `mapped-pressure` 作为默认策略。
future-on 虽然降低了 5% 丢包下的中位 p95 live lag，但 timeout/Nack 负载增加
137.5%，Mapping Interest 占比达到 98.85%；因此它只保留为显式实验选项，不能
宣称为已经成立的性能优化。

Spec 123 修复了 Spec 122 负面结果暴露出的 exact-name future pipeline：Core 直接测量
Interest 到 Data 的 DRD，在有界 APP 处理前先补满网络 Interest 管线，让 Chasing 和
Adjusting 的窗口真正控制 cursor 发出范围，并把一个分段 sample 转换为一个完整组的
安全余量。UAV 保留原始 3600 字节、12 个源包加 1 个修复包的工作量，并使用 32-name
Mapping block。通过验收的 60 秒 MiniNDN UAV 实验共解码 1830 帧，Provider future
Interest 命中 7153/7153，capture-to-decode p50/p95/p99 为
142.654/205.946/269.402 ms。在执行更广泛的配对晋升矩阵前，默认仍保留
`legacy-pipe`；也不宣称已经测量物理屏幕扫描输出时间。

对于超过 inline/single-segment 阈值的 service payload，NDNSF 使用统一的
large-data reference abstraction。小 request/response payload 仍然内联放在
`RequestMessage.payload` 和 `ResponseMessage.payload` 里。大的 request input 应该用
Core large-data helper 准备：runtime 会把字节发布为签名的 segmented NDN Data，并且只把
`LargeDataReference` 放进 request payload。大的 response 则由 NDNSF Core 自动处理：
如果成功的 `ResponseMessage.payload` 超过配置阈值，provider 会把它发布为签名的
segmented NDN Data，并把内联 response payload 替换为 `LargeDataReference`。user
runtime 识别该 reference 后，会自动 fetch segments、解密、验证 size/hash，然后把原始
response payload 交给同一个应用 callback。应用层 response API 不需要改变。

大的 request 和 response 使用 hybrid message encryption，而不是对整个大 payload 使用
NAC-ABE 加密。payload 本体用 AES-GCM 加密，并作为 segmented
`HybridMessageEnvelope` 保存；NAC-ABE 只在 message key 尚未缓存时用于包装这个很小的
message key。大的 request 使用 `REQUEST-LARGE` envelope type，自动 large response
使用 `RESPONSE-LARGE`，避免 large object 的 key state 与外层控制消息 `REQUEST` /
`RESPONSE` 冲突。这样既保留 service-level authorization，又避免在大型 catalog
snapshot、model artifact、activation、recording 等 body 上调用性能很差的 NAC-ABE
`produce/consume`。

NDNSF provider 还会为从 in-memory storage 服务的 Data 保留一个短期 pending
Interest 队列。如果某个可预测 Data name 的 Interest 早于 Data 本身到达，
provider 会在该 Interest 的正常 InterestLifetime 过期前保留它；当后续插入的
Data 能匹配这个 Interest 时，provider 会立即回复。这是 large-data reference、
repo object 和 distributed-inference activation object 的传输优化。它不改变
Request/ACK/Selection/Response 协议、Data 名字、签名、加密或应用 callback。

通用 exact-name large-data retrieval 默认使用一个共享的 30 秒 request budget
（`NDNSF_REQUEST_LARGE_FETCH_TIMEOUT_MS`）。该 budget 同时覆盖 segmented transport
尝试、legacy NAC-ABE fallback 和 message-key 解密，因此缺失对象不会为每条路径各自
等待一个完整 timeout。负例测试可以显式降低这个值；需要更长 cold transfer 时再显式
提高它。

Provider collaboration large-data fetch 默认使用 30 秒 Interest lifetime
（`NDNSF_COLLAB_LARGE_INTEREST_LIFETIME_MS`）。这个默认值刻意比普通低延迟命令
timeout 更长，因为 distributed-inference role 可能会在上游 role 完成 segments
发布前，就预取一个确定性 activation name。实验仍然可以通过这个环境变量显式调低
或调高该值。
对于静态 planned object，exact segment fetch 使用更短的单 segment Interest lifetime
（`NDNSF_COLLAB_LARGE_EXACT_SEGMENT_INTEREST_LIFETIME_MS`，默认 `5000`）和有界
exact segment window（`NDNSF_COLLAB_LARGE_EXACT_SEGMENT_WINDOW`，默认 `64`）。
整体 fetch 仍然可以运行到 collaboration timeout，但单个缺失 segment 会更快重试，
避免大 activation 因一个 segment 丢失或未命中而整次超时。
设置 `NDNSF_COLLAB_LARGE_FETCH_INIT_CWND` 可以调节 collaboration large-data fetch
的 SegmentFetcher 初始 pipeline window，默认值是 `8`。设置
`NDNSF_COLLAB_LARGE_FETCH_TIMING=1` 时，Core 会为这些 collaboration large-data
fetch 输出 SegmentFetcher 级 timing 日志。DI MiniNDN 回归会把这些日志解析到
`collab-large-fetch-stats.json`，这样可以把应用层 dependency wait 和 native segmented
fetch 时间分开比较。

自动 response reference 的默认阈值是 6000 bytes，用来保证内联控制 response 低于常规
single-segment payload size。Request helper 可以对已知的大 input 选择更严格的阈值。
Response 阈值可以用环境变量调整或关闭：

```bash
NDNSF_RESPONSE_LARGE_DATA_THRESHOLD=4096 ./your-app
NDNSF_DISABLE_RESPONSE_LARGE_DATA_REFERENCE=1 ./your-app
```

User 侧解析自动 large response reference 时也走同样的 segmented-fetch 纪律。
`NDNSF_RESPONSE_LARGE_INTEREST_LIFETIME_MS` 控制 Interest lifetime，
`NDNSF_RESPONSE_LARGE_FETCH_INIT_CWND` 控制 SegmentFetcher 初始窗口，
`NDNSF_RESPONSE_LARGE_FETCH_TIMING=1` 会输出 timing 日志。当 distributed inference
这类应用故意让较大的最终输出走 response-reference path 时，这些配置可以用于调试和调优。

对于同一个进程内部的可信服务组合，NDNSF 也提供 `LocalServiceRegistry`。
这不是一种网络调用模式，远程 caller 看不到也不能选择它。只有 container 显式把某个
service 注册到 local registry 后，这个 service 才能被 local call；未注册时 local call
默认失败。Local invocation 会绕过 NDNSF 签名、NAC-ABE、permission fetch、SVS 发布以及
token/replay 检查，所以只能用于同一个可信进程或 service container 内部：

```cpp
ndn_service_framework::LocalServiceRegistry localRegistry;

localRegistry.registerLocalService<TelemetryRequest, TelemetryStatus>(
  ndn::Name("/UAV/Telemetry/GetStatus"),
  telemetryHandler);

auto result = localRegistry.localInvoke<TelemetryRequest, TelemetryStatus>(
  ndn::Name("/UAV/Telemetry/GetStatus"),
  request);

auto future = localRegistry.localInvokeAsync<TelemetryRequest, TelemetryStatus>(
  ndn::Name("/UAV/Telemetry/GetStatus"),
  request);
```

跨进程、跨节点或不可信 caller 仍然必须使用普通 `RequestService(...)` 或
`RequestServiceTargeted(...)`。Local invocation 不会增加 `/NDNSF/LOCAL/...` 名字，
也不能被远程节点通过 request 指定。

对于更复杂的 service-oriented application，NDNSF core 还提供
`ServiceContainer`，作为同一进程内的 runtime composition 和 lifecycle
边界。它不会替代 `ServiceController`、`ServiceUser`、`ServiceProvider` 或
`LocalServiceRegistry`，而是拥有或引用它们，让一个应用可以在同一个进程级
配置下管理多个角色。一个 container 可以包含 controller、user、provider 和
local helper 的任意组合，但不要求每个进程都运行所有角色。UAV-APP 和
DistributedInference 这类应用中，一个进程可能同时是 user、provider、本地
helper host，有时还会嵌入 controller runtime，这正是 ServiceContainer 的适用场景。

`ServiceContainer` 负责：

```text
管理同一进程内的多个 ServiceController、ServiceUser、ServiceProvider、helper 和
local-only module；
提供共享的进程级 runtime configuration；
协调应用自己拥有的 module 的 lifecycle start/stop hook；
暴露 LocalServiceRegistry，用于可信的同进程组合；
把 remote、Targeted 和 local service registration 放在同一个应用边界里管理；
为复杂 NDNSF 应用提供标准结构。
```

`ServiceContainer` 不负责：

```text
改变 Request/ACK/Selection/Response wire protocol；
让远程 caller 选择 container-local mode；
绕过 remote permission、signature、NAC-ABE、UserToken、ProviderToken 或 replay protection；
把应用特定状态模型强塞进 NDNSF core。
```

Container registration 采用保守语义。应用应该在调用 `start()` 之前完成 user、
provider、local service 和 lifecycle hook 注册。`start()` 之后，role 和 hook
注册会被拒绝，避免进程级 service 边界在 request 运行期间改变。`start()` 是幂等的；
如果某个 start hook 抛异常，已经启动的 hook 会按相反顺序停止，container 保持 stopped。
`stop()` 也是幂等的，并按相反顺序执行 stop hook。

对于由 container 管理的本地 helper，推荐使用 `container.addLocalService(...)`，
而不是直接调用 `container.localRegistry().registerLocalService(...)`。registry accessor
仍然保留为低层 escape hatch，并用于 local invocation；但 `addLocalService(...)` 会使用
与 role 和 hook registration 一致的 lifecycle 边界。`start()` 前重复注册同一个 local
service name 时，沿用 `LocalServiceRegistry` 语义，新的 handler 会替换旧 handler。
`stop()` 之后，应用可以在再次启动 container 前调整 role、local service 和 lifecycle hook。

真正调用服务的 API 保持不变：

```cpp
ndn_service_framework::ServiceContainer container({
  ndn::Name("/example/app/container"),
  ndn::Name("/example/group"),
  ndn::Name("/example/controller"),
  "examples/trust-any.conf"
});

container.addUser("operator", user);
container.addProvider("drone-services", provider);
container.addController("controller", controller);

container.provider("drone-services").addHandler<RequestT, ResponseT>(
  serviceName, handler);

container.user("operator").RequestService<RequestT, ResponseT>(
  providers, serviceName, request, onResponse, onTimeout, timeoutMs, strategy);

container.addLocalService<LocalRequest, LocalResponse>(
  localServiceName, localHandler);

container.addLifecycleHook("repo-helper", {
  [] { /* start application helper */ },
  [] { /* stop application helper */ }
});

container.start();
container.stop();
```

简单说，`ServiceController` 是面向网络的 authority/policy role，`ServiceProvider`
是面向网络的 provider role，`ServiceUser` 是面向网络的 caller role，而
`ServiceContainer` 是可信进程内部用于组合和管理这些角色的 runtime。

`RequestT` 和 `ResponseT` 只需要提供类似 protobuf 的方法：

```cpp
bool SerializeToString(std::string* out) const;
bool ParseFromArray(const void* data, size_t size);
```

应用 handler callback 可以从 Face/event-loop 线程移到 worker 线程：

```cpp
provider.setHandlerThreads(2);
user.setHandlerThreads(1);
```

默认值是 `0`，表示保持 inline callback 执行。设置 `handlerThreads > 0` 后，provider ACK/admission callback、provider selected request execution callback 和 user response callback 会在有界 worker queue 上运行。Face、IMS、SVS、NAC-ABE 消费/发布步骤、token 检查和 framework 状态表仍保留在 Face event loop 上。如果 `handlerThreads > 1`，应用 handler 必须是线程安全的，或者由应用自行同步。

HELLO 示例也暴露同样设置：

```bash
./build/examples/App_Provider --handler-threads 2
./build/examples/App_User --handler-threads 1
```

### 3.2 统一 serviceName 规则

完整 endpoint 路径应使用一个统一的 `serviceName`：

```text
/ObjectDetection/YOLOv8
/FlightControl/Takeoff
/LLM/Llama3/Prefill
```

新代码不要围绕分离的 `ServiceName + FunctionName` 路径设计。拆分形式只保留给 legacy compatibility。

### 3.3 V2 naming 说明

通用 runtime 路径使用 V2 naming helper，并使用一个统一的可变长度 `serviceName`。Service name 通过位置倒推解析：Request、ACK、Selection 和 Response 名字末尾的 `requestId` 是固定字段。当 user 或 provider identity 出现在另一个 identity 的命名空间内部时，它会被编码为单个 URI component，因此中间剩余 components 可以无歧义地解释为 service name。

Request：

```text
/<requester>/NDNSF/REQUEST/<serviceName...>/<requestId>
```

Response：

```text
/<provider>/NDNSF/RESPONSE/<requester-uri-component>/<serviceName...>/<requestId>
```

ACK：

```text
/<provider>/NDNSF/ACK/<requester-uri-component>/<serviceName...>/<requestId>
```

Selection：

```text
/<requester>/NDNSF/SELECTION/<serviceName...>/<requestId>
```

新的 V2 selection message 对单 provider 和 multi-provider selection 都使用这一种
统一 name 形状。被选中的 provider 集合放在 `ServiceSelectionMessage` payload 的
provider entries 里。每个 entry 绑定一个具体 provider identity，携带 provider-bound
token proof 和可选的 provider-specific assignment payload。Provider 解开
service-level selection payload 后，只在找到自己的 entry 时执行，否则拒绝该 message。旧的
`.../SELECTION/<provider-uri-component>/<service>/<requestId>` provider-specific
selection name 只作为已有 regression 和 deployment 的兼容输入继续解析，不再是新路径。

### 3.4 权限模型

权限直接从 `ServiceController` 获取。

Permission Interest 名字：

```text
/<controller>/NDNSF/PERMISSIONS/USER/<targetIdentity...>
/<controller>/NDNSF/PERMISSIONS/PROVIDER/<targetIdentity...>
```

Permission discovery Interest 通常不签名。`ServiceController` 从 Interest 名字中解析 target identity，为该 target 构造 `PermissionResponse`，使用 target identity certificate 加密 payload，用 controller identity 签名返回 Data，然后 put Data。其它 identity 可以 fetch 某个 target 的加密 PermissionResponse，但无法解密。User 和 provider runtime 会拒绝这条路径上的明文 `PermissionResponse` Data。`PermissionResponse` 描述允许的 user/provider/service 映射；其中 legacy token 字段已废弃并保持为空。

Controller 不再发放 service invocation token。服务调用使用 `ServiceUser` 为每个请求生成的一次性 `UserToken`，以及 `ServiceProvider` 为每个 ACK 生成的一次性 `ProviderToken`。NAC-ABE attribute 负责 group-level access，一次性 token 则把 ACK、selection 和 response 绑定到特定请求。

这个 PermissionResponse encryption 不是 NAC-ABE。

对于请求级 V2 invocation，NAC-ABE 只负责服务级 discovery authorization；请求输入和结果
使用上面描述的每次 invocation 独立 AES-GCM key。旧的 service-wide response-key carrier
已在迁移 MiniNDN 门通过后移除，不会作为失败后的自动 fallback；非 request-scoped
大响应会 fail closed。

运行时证书选择会在启动时区分 encryption certificate 和 signing certificate。由于当前
NAC-ABE 和 PermissionResponse unwrap 仍要求 identity 具有 RSA-capable
certificate，每个 user/provider/controller identity 必须至少有一个 RSA encryption
certificate。如果同一个 identity 还安装了 EC/ECDSA certificate，`ServiceUser`、
`ServiceProvider` 以及应用内部高频 Data publisher 会在启动时缓存它作为 signing
certificate，用来给 NDN Data、Interest 和 SVS 消息签名。如果启动时找不到 EC signing
certificate，该 runtime 会一直回退使用 RSA encryption certificate 签名，直到进程重启。
已有 constructor 会自动执行这个兼容选择；如果部署者希望显式指定，也可以使用分别传入
`encryptionCert` 和 `signingCert` 的 constructor。ServiceController/AA 路径为了兼容
NAC-ABE public parameters 和 DKEY，目前仍保持 RSA-bound，除非后续单独验证它可安全使用
ECDSA 签名。

### 3.5 分布式部署中的证书发布

NDN certificate 本身也是具名 Data packet。在分布式部署中，user、provider、controller 和 AA certificate 必须能通过 certificate name 被路由/FIB 到达，就像普通 service Data 一样。远端 validator、NAC-ABE authority 和 controller 可能会在 DKEY、permission 和 bootstrap 流程中 fetch 这些 certificate。

NDNSF 部署应使用一个应用级 root identity 作为 trust anchor。推荐让 root identity 就是应用
namespace 本身，例如 `/example/hello`、`/example/uav` 或 `/example/repo`，而不是额外加一个
非父节点后缀，例如 `/root`。每个节点先创建自己的 identity key，然后获取由应用 root 签名的 NDN
certificate。节点只保留自己的私钥，安装 root certificate 作为本地信任锚，并按 certificate name
对外服务自己的 root-signed certificate。MiniNDN HELLO harness 现在也采用这个流程：先创建
`/example/hello`，再用它签发 `/example/hello/controller`、`/example/hello/user` 和 provider
certificates，然后把对应 keychain 材料分发到各节点。

框架提供 `ndn_service_framework::CertificatePublisher`：

```cpp
ndn_service_framework::CertificatePublisher certPublisher(
  face,
  keyChain,
  providerCert.getName());
```

它会在本地 KeyChain 中找到 certificate，并默认同时服务同一 identity 下其它 key 的默认
certificates，例如 RSA encryption certificate 加 EC/ECDSA signing certificate。它会为每个被服务 certificate 注册对应的 `.../KEY/<key-id>` prefix，并且只返回 Data name 与 incoming Interest 匹配的 certificate。HELLO 示例默认启用这个功能；如果部署环境已经用其它机制服务 certificate，可以使用 `--no-serve-certificates`。

有物理 access 时的手动证书 bootstrap：

如果 operator 能接触每台机器，NDNCERT 是可选的。最安全的手动流程是每个节点在本机生成自己的私钥；只有 certificate request 离开节点。CA/root 机器只负责签这个 request，然后把公开 certificate 发回节点。

在 CA/root 机器上：

```bash
ndnsec key-gen -t r /ndn/ndnsf/demo > root.cert
ndnsec cert-install -f root.cert
```

在某个节点上，例如 drone A：

```bash
ndnsec key-gen -n -t r /ndn/ndnsf/demo/drone/A > drone-A.req
```

把 `drone-A.req` 复制到 CA/root 机器并签发：

```bash
ndnsec cert-gen -s /ndn/ndnsf/demo -i ROOT drone-A.req > drone-A.cert
```

把 `root.cert` 和 `drone-A.cert` 复制回 drone A，并在 drone A 上安装：

```bash
ndnsec cert-install -f root.cert
ndnsec cert-install -f drone-A.cert
ndnsec-ls-identity -c
```

这个流程不要 export/import safebag；节点私钥永远不离开本机。只有当部署方式明确要求在一台机器上集中生成 key、再把 private key 发给另一台机器时，才使用 safebag。

### 3.6 示例

`/examples/generic-dynamic-user-provider.cpp` 是最小通用动态示例。它直接使用 `ServiceProvider::addHandler<RequestT, ResponseT>` 和 `ServiceUser::RequestService<RequestT, ResponseT>`。它使用本地/mock request publication，因此可以不依赖真实 NFD/network 展示 request/response 流程。

`/examples/ServiceContainer_LocalHelper.cpp` 是最小 ServiceContainer 组合示例。
同一个进程拥有 user role、provider role 和一个可信 local helper。provider 的 remote
service handler 会通过 `LocalServiceRegistry` 调用这个 local helper，但 user 仍然只看到
普通 remote service invocation。这个例子说明 local helper 是进程内部组合工具，不会变成
外部 caller 可以选择的网络服务。

构建：

```bash
./waf configure --with-examples
./waf build --target=generic-dynamic-user-provider
./waf build --target=service-container-local-helper
```

`/examples/App_ServiceController.cpp`、`/examples/App_Provider.cpp` 和 `/examples/App_User.cpp` 是当前 HELLO regression examples。它们使用 controller-issued permission mapping、动态 `addService(...)`、`RequestMessage.payload = "HELLO"`、`ResponseMessage.payload = "HELLO"`、`AckDecision` metadata payload、`UserToken`/`ProviderToken` 握手，以及基于 timeout 的 `AckSelectionCandidate` custom selection。

编译示例的方式见 `/examples/wscript`。

### 3.7 如何运行示例

如果要在多台机器上运行示例，请先按上面的手动证书 bootstrap 流程安装 identity certificates。本地 regression scripts 会自动创建临时 keychain material。

当前 HELLO 示例由下面这些 regression script 测试：

```bash
./examples/run_hello_auth_regression.sh
./examples/run_hello_ack_payload_regression.sh
./examples/run_selective_ack_custom_selection_regression.sh
./examples/run_nac_abe_attribute_routing_regression.sh
./examples/run_token_handshake_negative_regression.sh
```

`run_hello_auth_regression.sh` 验证 controller-issued user/provider permission mapping、通用 HELLO request/response 流程，以及 `UserToken` 在 request、ACK 和 response 中的传播。

`run_hello_ack_payload_regression.sh` 验证 provider 发布 ACK metadata payload，并且 user 在收到 HELLO response 前收集 payload。

`run_selective_ack_custom_selection_regression.sh` 验证 multi-provider selective ACK、ACK payload metadata、timeout-driven custom selection、Provider C rejection、Provider B selection，以及只有 Provider B 发布最终 response。

`run_nac_abe_attribute_routing_regression.sh` 验证 NAC-ABE routing 的 runtime `GetAttributesByName` 日志：REQUEST 和 SELECTION 使用 `/SERVICE/HELLO`，ACK 和 RESPONSE 使用 `/PERMISSION/HELLO`。

`run_token_handshake_negative_regression.sh` 验证错误 `UserToken` 的 ACK/response 会被拒绝，错误 `ProviderToken` 的 selection 会被拒绝，以及 replayed ProviderToken 会被拒绝。

### 3.8 Python wrapper 和高层应用包

Python wrapper 是当前 C++ runtime 的 binding，不是另一个独立 framework implementation。
它支持普通 service handler、service-independent ACK decision、应用自定义 ACK selection、
异步请求、collaboration handler、collaboration request、encrypted large-data publication、
标准 large-data reference payload，以及 NDN segmented Data helpers。API 示例见
`pythonWrapper/README.md`。

`NDNSF-DistributedInference` 构建在这个 wrapper 之上，并暴露 model-plan 和 distributed
inference API。当前路径支持 ONNX chunk policy、dependency-driven execution、repo-backed
或 NDN-backed artifacts、通过 large-data reference 交换 activation，以及 MiniNDN smoke
tests。它仍然是 NDNSF core 之上的应用包；model-specific splitter 和 planner 保留在该包中，
不会放进 framework core。

NativeTracer 部署汇总以 provider 初始化后发布的 `executionEvidence` 作为执行身份真值；
`runnerClassification` 由这些记录机械推导。记录绑定 provider boot/epoch、角色、模型和
artifact digest、plan digest、runtime 版本及 device。旧 `runnerMode` 仅是派生兼容字段，
不能证明真实模型计算。可用
`python3 tools/ndnsf_runtime.py di evidence --summary results/.../summary.json`
检查。证据缺失、synthetic、mixed、矛盾或 digest 不一致时，Spec 105 MiniNDN 候选门禁
必须 BLOCK；真机验收归 Spec 106。

Spec 084 简化完成后，多个 user 不再依赖 advisory coordinator。每个 user 根据 typed
provider hint 独立规划；只有 provider 自己签发并 fail-closed 管理的 lease 才能授权独占
执行。被拒绝的 user 做有界重规划。模型生命周期和调度策略仍归 DI，通用 lease 与
telemetry facts 归 Core。

`NDNSF-DistributedRepo` 是 repository-oriented application layer。它应该保存和服务应用
已经发布的 NDN Data segments 或 references，而不是重新定义 NDNSF service security。
Repo 细节有意保持在 core service invocation protocol 之外。

`NDNSF-UAV-APP` 是基于 NDNSF 的 UAV service application。跨节点 control、telemetry、
video、recording discovery 和 mission operations 走 NDNSF remote/Targeted services。
同进程 helper 可以通过 `container.addLocalService(...)` 使用
`ServiceContainer::localRegistry()`，但 local helper 不是外部可选择的 service。

最终的 Core/应用 ownership matrix 见 `docs/ndnsf-core-app-boundary.md`。新应用应复用
typed Core envelope，不应把存储、模型、任务安全或 codec policy 移进 framework。

### 3.9 这些 regression 对应的安全机制

```text
Permission distribution:
  User fetches /NDNSF/PERMISSIONS/USER/<user>.
  Provider fetches /NDNSF/PERMISSIONS/PROVIDER/<provider>.
  Permission discovery Interests are normally unsigned.
  ServiceController signs the returned Data with the controller identity.
  PermissionResponse payloads are encrypted to the target identity certificate.

NAC-ABE attributes:
  REQUEST and SELECTION use /SERVICE/<service>.
  ACK and RESPONSE use /PERMISSION/<service>.

Authorization:
  User requests carry a one-time UserToken generated by ServiceUser.
  ACKs carry the same UserToken and a one-time ProviderToken generated by ServiceProvider.
  V2 Selection messages carry provider-specific entries. 新的统一 V2 selection 不在共享的
  service-level payload 中暴露明文 ProviderToken；每个 entry 携带 provider-bound
  ProviderToken proof。
  Responses carry the original UserToken.
  Users reject ACK/response UserToken mismatches.
  Providers reject selection ProviderToken mismatches.
  Providers reject replayed ProviderTokens for consumed or new request IDs.
  Targeted fast-path requests carry one unused ProviderToken obtained from a
  prior targeted bootstrap/refill response, and targeted responses echo the
  paired UserToken.
  Targeted services refill token batches through the normal ACK/Selection path.
  Providers must install their own provider permission before serving a service.
  Service authorization is enforced by NAC-ABE attributes, provider permission checks, and token handshake validation.
```

### 3.10 如何把日志写到文件

例如程序是 `./app`，并且希望记录所有日志，先在命令行设置 log level：

```bash
export NDN_LOG="*=TRACE"
```

然后运行：

```bash
./app > filename.log 2>&1
```

输出会保存到当前目录下的 `filename.log`。如果使用 MiniNDN，输出会存储到 `/tmp/minindn/<nodeName>`。

### 3.11 MiniNDN latency reproduction profile

低延迟 HELLO benchmark 使用动态 API：Memphis 作为 user，UCLA 作为 provider，
CSU 作为 controller，默认禁用 adaptive admission control，SVS maximum
suppression 设为 1 ms，并启用 performance mode。hot path 上的逐请求日志必须
低于 `INFO`；否则 request/ACK/selection/response 日志本身就会主导 benchmark。

做性能测试时应尽量少打印。代码中逐请求、逐 ACK/selection/response、
lifecycle、publication 和详细诊断事件应使用 `TRACE` 级别。正常性能测试使用
`NDN_LOG=ndn_service_framework.*=INFO`；如果需要确认启动和状态但不想打开 hot
path trace，可以使用 `DEBUG`。只有专门做性能分析或排查瓶颈时才使用 `TRACE`。
性能分析 trace 默认也要采样：`--timeline-trace` 会打开 timeline/lifecycle
诊断，`--timeline-trace-sample-rate N` 会按 request ID 稳定保留每 `N` 个请求
中的一个样本，默认值为 `100`。只有非常短的定点调试才使用
`--timeline-trace-sample-rate 1` 全量记录。同理，NFD packet dump 和其它详细
诊断只应在分析问题时打开。10 分钟 rate run 会产生大量原始输出，可能扰动
latency，甚至填满文件系统；有用结论记录后，`results/` 中应只保留
summary/aggregate 结果。

关键运行设置：

```text
NDN_LOG=ndn_service_framework.*=INFO
NFD log level: WARN
NDNSF_SVS_PROTOCOL_VERSION=v3
NDNSF_SVS_MAX_SUPPRESSION_MS=1
NDNSF_SVS_ASYNC_PUBLISH=1
NDNSF_SVS_PARALLEL_SYNC=1
NDNSF_SVS_PARALLEL_WORKERS=4
NDNSF_SVS_PARALLEL_QUEUE=256
NDNSF_SVS_PARALLEL_PRODUCTION=4
NDNSF_SVS_PARALLEL_PRODUCTION_SIGNING=0
NDNSF_SVS_PARALLEL_PRODUCTION_EXTRA_BLOCK=1
adaptive admission: disabled
provider handler threads: 2
provider ACK worker threads: 2
strategy: first-responding
workload: open-loop, latency floor 验证使用 60 s warmup + 60 s measured duration
```

`NDNSF_SVS_PROTOCOL_VERSION` 只接受 `v3`（默认）或显式回滚值 `v2`；其它值会使
runtime 构造失败。未设置 `NDNSF_SVS_MAX_SUPPRESSION_MS` 时，由所选 profile
保留自己的默认值：V3 为 200 ms，V2 为 500 ms。上面的 `1` 是低延迟实验的显式
覆盖值，不是正常的 V3 默认值。NDNSF-DI GUI 遵循同一规则：默认输出 `v3`，只有
操作员填写覆盖值时才输出 suppression 环境变量。NDN-SVS protocol options 保证
源码兼容但不保证 C++ ABI 兼容，因此更新后必须重新编译所有相关消费者。

V3 会签名共享的状态向量 Data 名称 `/<group>/v=3`。参与者身份并不是该共享名称
的前缀，因此信任模式必须明确允许已准入参与者证书签名这个组对象。NDNSF 只把
非层级名称例外绑定到配置的组，并继续验证 Data 签名；其它名称的验证不会放宽。
示例信任模式已包含对应的 `/example/.../group/...` 规则。

100 RPS latency-floor run 历史已验证的软件栈（记录于主机切换到 GCC 10 之前；
工具链说明见第 2 节）：

```text
OS: Ubuntu 20.04.3 LTS
Compiler: g++ 9.4.0
Python: 3.8.10
Boost: 1.71.0
OpenSSL: 1.1.1f
ndn-cxx: 0.9.0 (/usr/local/lib/libndn-cxx.so.0.9.0)
NFD: 24.07-14-g2b43d675
MiniNDN: 0.7.0 (/home/tianxing/NDN/mini-ndn)
Mininet: 2.3.1b4
ndn-svs: /home/tianxing/NDN/ndn-svs commit 70302b6
NDNSF: 记录该 profile 的当前仓库 commit
OpenABE: /usr/local/lib/libopenabe.so，基于 OpenSSL 1.1.x 构建
```

这里的 commit hash 是复现实验记录的一部分，不表示永久最低版本要求。如果更新了
`ndn-cxx`、`NFD`、`ndn-svs`、MiniNDN/Mininet、OpenABE 或本仓库后 latency
floor 退化，应先重新执行下面的复现命令，再和 166 ms reference 比较。同时要确认
程序实际链接的是期望的 `/usr/local/lib/libndn-svs.so` 和
`/usr/local/lib/libndn-cxx.so`；如果还在使用旧的系统库，源码修改可能看起来没有生效。

复现命令：

```bash
sudo -n python3 Experiments/NDNSF_NewAPI_Minindn_Perf.py \
  --topology-file 'Experiments/Topology/testbed(loss=0%).conf' \
  --user-node memphis \
  --provider-nodes ucla \
  --controller-node csu \
  --providers 1 \
  --rate-rps 100 \
  --duration 60 \
  --warmup 60 \
  --max-total-runtime-seconds 300 \
  --workload-mode open-loop \
  --strategy first-responding \
  --disable-adaptive-admission-control \
  --performance-mode \
  --handler-threads 2 \
  --ack-threads 2 \
  --nfd-log-level WARN \
  --skip-post-run-diagnostics
```

参考结果来自 `results/newapi_testbed_rate_series_20260528_194238`：

```text
RPS   Actual   Success   Avg ms   P50 ms   P95 ms   P99 ms   Timeout
20    20.00    100%      166.19   165.20   172.88   178.70   0
60    60.00    100%      168.85   166.61   184.34   199.18   0
100   99.99    100%      166.40   165.67   169.04   174.19   0
```

当前 60 秒诊断确认，在切换到 StateVectorSync v3 bootstrap-time wire format
之后，低延迟区间仍然可以达到。新的 SVS wire format 为
`StateVectorEntry(Name, SeqNoEntry(BootstrapTime, SeqNo))`。关键 harness 设置是
`NDNSF_SVS_PARALLEL_PRODUCTION=4`。之前 `--performance-mode` 默认值误把它设成
`0`，导致相同 20 RPS workload 上升到约 210 ms。恢复 parallel Sync Interest
production 后，20 RPS 和 100 RPS 都回到了 160-170 ms 区间：

```text
Result directory                                      RPS    Actual   Success   Avg ms   P50 ms   P95 ms   P99 ms   Timeout
results/newapi_testbed_rate_series_20260529_201154   20     20.00    100%      162.04   161.92   163.68   165.83   0
results/newapi_testbed_rate_series_20260529_201458   100    100.00   100%      164.38   164.00   167.46   173.67   0
```

除非实验明确要测试 periodic Sync Interest timer，否则不要修改这个 timer：
periodic sync 会影响 piggyback 机会。Sync Interest suppression 应保持在
1-5 ms 范围内；本复现 profile 使用 1 ms。

当前 open-loop 生成器避免零延迟 catch-up burst。event loop 落后时，它会记录
delayed publications，并用有下限的 catch-up 间隔，而不是把多个已到期请求连续
发布出去。在 60 秒 100 RPS 测试
(`results/newapi_minindn_perf_20260529_125158`) 中，生成器保持 99.995 actual RPS，
同时把小于 1 ms 的发送间隔降为 0 次：

```text
Actual RPS  Success  Avg ms  P50 ms  P95 ms  P99 ms  Timeout
99.995      99.95%   203.81  201.47  235.27  251.08  3
```

采样 timeline 测试 (`results/newapi_minindn_perf_20260529_125523`) 显示，AES-GCM
加密和本地 publish 调用不是瓶颈，二者 p50 都在亚毫秒级。剩余延迟主要在
SVS/NFD delivery：REQUEST-to-ACK p50 约 97 ms，SELECTION-to-RESPONSE p50 约
96 ms。user/provider 四个单向 delivery leg 各约 46-50 ms，而 Memphis 到 UCLA
的 route cost 为 37 ms。因此后续优化应聚焦 SVS/NFD delivery path 和
piggyback delivery effectiveness，而不是继续调整 periodic-sync timer、增加
hot-path 日志，或优化应用层 crypto。

2026-05-29 这次 regression 的主要经验是：即使协议和代码路径本身正确，如果
harness 悄悄关闭 parallel SVS production，benchmark 也会显得很慢。验证
latency floor 时应保持 `--performance-mode` 与上面的 runtime profile 一致；
只有在实验明确研究单线程 production 行为时，才设置
`--svs-disable-parallel-production`。

## 分布式推理

宿主 Python 应用从 `ndnsf_distributed_inference.api` 打开原生 `Runtime`，
用 `User.request` 提交完整任务。每次提交返回一个 `RequestHandle`，用于读取进度、
取消和获取最终结果。模型替换需要应用明确授权。
参见[原生应用请求](NDNSF-DistributedInference/README_ch.md#原生应用请求)。
