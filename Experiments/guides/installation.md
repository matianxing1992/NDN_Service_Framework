# 安装与配置

唯一宿主安装入口是[install_ndnsf_stack.sh](../../install_ndnsf_stack.sh)，
根Waf只编译本仓库，外部项目使用各自构建系统。
当前脚本的支持平台、源码pins、SDK版本及组件范围，以该脚本和锁文件为准，
不能从旧实验的Boost/ORT版本或Python包名推断兼容性。

从仓库根先查看计划；本文不授权自动执行系统安装：

~~~bash
./install_ndnsf_stack.sh --source --plan
./install_ndnsf_stack.sh --check-dependencies
~~~

新环境确认平台和依赖授权后，可按当前help选择 --source、--deps-only、
--no-dependencies、--components di 或 --prefix。编译并发采用[宿主内存档位](local-development.md)；
已有配置的增量开发优先[复用 build/](local-development.md)，
避免旧installer临时build覆盖正确的Waf锁。

configure.sh是兼容包装，保留configure-only语义。--plan/--dry-run不等于已安装或configure通过。

## 固定全局安装位置

宿主依赖与 NDNSF 栈使用固定的全局位置，不按 Spec 或实验创建临时前缀：

| 内容 | 位置 |
| --- | --- |
| NDNSF 栈（原生应用、SDK、Python 包、MiniNDN 运行文件） | `/usr/local` |
| ndn-cxx、ndnsd、ndn-svs、NAC-ABE 等全局 NDN 库与 pkg-config | `/usr/local/lib`、`/usr/local/lib/pkgconfig` |
| ONNX | `/opt/onnx-1.17.0` |
| ONNX Runtime | `/opt/onnxruntime-1.26.0` |
| CMake 3.31.6（构建 Strata 后端所需，≥3.24） | `/usr/local/bin/cmake`（`/usr/local/cmake-3.31.6`） |

安装与验收默认使用这些位置（`install_ndnsf_stack.sh` 的默认 `--prefix` 就是 `/usr/local`）。
`--prefix` 只用于需要隔离的显式场景；日常构建、已安装验收和 `Experiments/prepare-native-deployment.py`
都应指向 `/usr/local`，不要在 `/opt/onnxruntime/` 下创建 `ndnsf-*` 之类的前缀。

## 宿主 SDK 版本与迁移

以准备安装的 NDNSF 提交及其[宿主源码锁](../../packaging/host-dependencies.lock.json)
为准。当前锁的 NAC-ABE `host_release` 指向发布提交 `7592082a`，安装到 `/usr/local`。
`--prefix` 只选择 NDNSF 安装位置。NAC-ABE 的头文件、pkg-config、库和收据仍由宿主
安装器管理。`--deps-dir deps` 指定源码缓存目录。

迁移前确认相关服务可以停机重启并保留旧安装的回滚材料。安装新版时，已有程序可能
因搜索顺序而立即加载新版 `libnac-abe.so`。因此把全局依赖迁移、NDNSF 原生应用及
Python 绑定的重建重装、消费者重启安排在同一次维护操作中。

已具备系统构建包的实验主机按以下顺序执行。第一步只安装锁定的宿主依赖，安装器
可能更新校验或收据不符的其它依赖（例如 OpenABE）。

~~~bash
./install_ndnsf_stack.sh --deps-only --deps-dir deps --no-system-packages --without-minindn
./install_ndnsf_stack.sh --check-dependencies --with-minindn
./install_ndnsf_stack.sh --no-dependencies --no-system-packages --with-qwen-minindn
~~~

第二步要求 MiniNDN 已安装。如果缺少，把第一步换成
`./install_ndnsf_stack.sh --deps-only --deps-dir deps --with-minindn`，同时安装 MiniNDN
和所需系统包。普通生产主机可在第二步省去 `--with-minindn`，第三步把
`--with-qwen-minindn` 换成 `--without-minindn`，仍重装整栈。
迁移后清除 `LD_LIBRARY_PATH` 和 `LD_PRELOAD`。用 `ldd -r` 检查使用该 SDK 的原生
可执行文件和库，应解析到 `/usr/local/lib/libnac-abe.so` 且无缺失依赖或未定义符号。
从源码树外用系统 Python `-I` 实际导入 `ndnsf._ndnsf` 和 `py_repoclient._py_repoclient`，
从进程的 `/proc/self/maps` 核对它们加载同一全局库。随后按[本地验收指南](local-validation.md)
运行已安装的原生探针和 MiniNDN 冷暖检查。确认消费者重启和检查均通过后，将旧 SDK
归档到编译器、pkg-config 和动态加载器的搜索路径之外。

## MiniNDN 宿主运行环境

普通 `all` 和 `di` 安装（含 `--deps-only`）默认安装共用的 MiniNDN 环境。
用 `--deps-dir deps` 将固定版本的 MiniNDN、Mininet 和所需工具源码保存在 `deps/`。
运行文件装入 `/usr/local`，系统 Python 在隔离模式下可导入 MiniNDN 和 Mininet。
使用 `--check-dependencies --with-minindn` 检查全局命令和 Python 导入。

非实验主机可选 `--without-minindn`。`--no-dependencies --with-minindn` 仅复核已安装环境。
Qwen 和 YOLO 安装配置共用这套运行环境。仅 YOLO 专用配置会准备 YOLO 模型和 CPU Python 包。
实际拓扑验收见[本地 MiniNDN 验证](local-validation.md)。

## SDK closure

在受支持的 Ubuntu 主机上，默认 `all` 安装交付 MiniMUAS 使用的 NDNSF 跟踪 SDK、
原生程序和系统 Python 绑定。MiniMUAS 独立构建，通过
`pkg-config ndnsf-uav-tracking` 选择已安装 SDK。OpenCV 开发包、aiohttp、
FFmpeg、模型、场景录像和运行身份均由 MiniMUAS 应用部署准备。

普通OS开发包、NDN库、ONNX full-protobuf、ONNX Runtime C++ SDK和tokenizer bridge
是不同的依赖边界。pip onnx或numpy成功不证明C++ SDK齐全。
缺receipt、错误Boost ABI或装载旧库应修实际闭包，不伪造回执/放宽比较。

同源安装后检查实际console入口、native应用及动态库解析，再按任务运行相应回归和
[installed MiniNDN](local-validation.md)。仅check-dependencies、--help或build成功不证明推理成功。
生产宿主采用全局已声明依赖，不把历史 .local-boost171 或Spec暂存路径当可选运行回退。

SIF与宿主是两套ABI边界：见[SIF构建](../TigerCluster/docs/sif-build.md)。
构建/依赖调整之外的模型与参数变化复用原镜像。
本页取代旧 unified-stack-install.md 和 configure-dependencies.md 中相互重复/过期的操作段。

## 模型与新部署输入

### 最小模型、准备命令与两种调用

默认 `unit` 与 `integration` 档使用生成的小型或仓库内 fixture。显式选择 `model` 档时使用
`Experiments/recipes/qwen3-0.6b-int4.json`（0.6B INT4，CPU 可跑），`all` 档也只登记这一份真实模型工件。
Qwen4-35B-A3B 属于独立性能实验。需要运行该实验时，到实验主机按
[Qwen4-35B-A3B GGUF 配方](../recipes/README.md#qwen4-35b-a3b-gguf) 准备权重和 tokenizer。
安装和常规测试均无需准备这些 35B 工件。

准备（两种来源，任选其一；`--asset-root` 的父目录须已存在）：

~~~bash
python3 -m venv /path/to/model-tools
/path/to/model-tools/bin/python -m pip install --only-binary=:all: \
  -r Experiments/recipes/model-tools-py38.txt

# 显式下载（经授权）
/path/to/model-tools/bin/python Experiments/prepare-model-assets.py \
  --recipe qwen3-0.6b-int4 --asset-root /persistent/models/qwen3-0.6b-int4-v1 --allow-download

# 本地源镜像（离线）
/path/to/model-tools/bin/python Experiments/prepare-model-assets.py \
  --recipe qwen3-0.6b-int4 --asset-root /persistent/models/qwen3-0.6b-int4-v1 \
  --source-dir /persistent/models/qwen3-0.6b-int4-source --offline
~~~

依赖：Python 3.8 工具环境、配方锁定的上游 revision、至少 4 GiB 空闲；准备过程保留约 1.8 GiB
不可变输入输出。`--offline --allow-download` 会被拒绝；缺文件、LFS 指针、错误 revision、
权重变化、空间不足或转换失败都不会产出可准入的 SEALED 清单。

准备成功后，清单路径是 `<asset-root>/asset-manifest.json`。两种调用都只把该清单交给 runner，
由它按配方与逐文件承诺校验，再把精确的角色路径传给原生用例：

~~~bash
# 源码树
python3 tests/run-checks.py --profile model \
  --asset-manifest /persistent/models/qwen3-0.6b-int4-v1/asset-manifest.json

# 已安装前缀（从源码树外）
<prefix>/bin/ndnsf-checks --profile model \
  --asset-manifest /persistent/models/qwen3-0.6b-int4-v1/asset-manifest.json
~~~

`--profile all` 会**主动包含** `model` 与 `qualification` 档，因此它要求这些档的输入都已准备；
只跑默认检查时用 `--profile unit` 或 `--profile integration`。清单无效或缺失按前置失败处理，
不计为通过；准备回执只证明文件与结构契约，不代表原生执行或数值资格。

使用 `--with-tests` 安装且启用了 Repo 时，可以运行
`<prefix>/bin/ndnsf-checks --profile migration`，验证离线迁移 CLI 的重放、结果一致性与源数据不变。
默认 `integration` 档继续运行原生迁移 API 用例。

普通安装只安装软件，不隐式下载模型。先按[固定模型配方](../recipes/README.md)
显式准备SEALED资产；随后在已经安装并具有完整receipt的prefix上单独运行：

~~~bash
./install_ndnsf_stack.sh --prepare-experiment qwen06b-tp-cpu --prefix /usr/local \
  --asset-manifest /persistent/models/qwen3-0.6b-int4-v1/asset-manifest.json \
  --work-root /persistent/experiments/qwen06b-tp-cpu --namespace /my-lab/cpu --offline --plan
~~~

确认路径后去掉--plan实际准备。资产root和实验root的父目录须已存在；实验root必须尚未存在。
该动作不与--source/--native-only/卸载等安装模式组合，也不启动推理。它通过所选prefix中
的原生工具、ndnsec和OpenSSL生成新凭据及配置，不复制旧results、PIB或baseline。
在准备者实际使用的Ops解释器中检查MiniNDN/Mininet，缺平台依赖时先补软件安装。
MiniNDN要求root：准备和运行须使用同一owner与可被该owner信任的父目录，
例如root所有的/var/lib/ndnsf-experiments。不要把用户现有凭据改属root。
实验包含持久化Conversation journal，拒绝/tmp、/run、/dev/shm；模型缓存也不放临时目录。
准备receipt的CONFIGURATION_AND_NATIVE_INPUTS_CHECKED不代表runtime准入或推理成功。
