# Spec 273 · T23b 第一切片回执：Engram 放置计划（host-gather / tp-row-shard）

> 分支 `spec273`。实现 C13 的 Engram 表放置计划：host-gather 每个 Engram 层一个
> Provider 进程共享只读 host module；tp-row-shard 按 rank 切分声明的 Engram 行轴。
> 尚未替换 ONNX 子图/注入 gather 节点，也未接触真实表（T23b 后续）。

## 1. 改动

| 文件 | 变更 |
| --- | --- |
| `cpp/adapters/deepseek/deepseek-v41-engram.hpp/.cpp`（新增） | `DeepSeekV41EngramGatherSpec`（layer/placement/opType/hostModuleId/ranks/row range/rowsPerTokenMax/bytesPerTokenMax）；`nativeDeepSeekEngramPlan(facts, degree)` |
| 规则 | 无 Engram 层 → 空计划；有层但 `parallel.engramMode` 非 host-gather/tp-row-shard → 拒绝；degree 必须 legal；host-gather：module id `deepseek.engram.layer<L>`、所有 rank 共享、rowsPerTokenMax=topK、bytesPerTokenMax=topK×hiddenSize×2；tp-row-shard：要求声明的 `engram_rows` 轴（不可 replicable、extent 被 degree 整除、rank 切片对齐 blockMultiple），每 rank 一段行区间 |
| `tests/unit-tests/spec273-deepseek-engram.t.cpp`（新增） | 4 用例/44 断言 |
| `tests/wscript`、`tests/check-profiles.json` | 新 target `spec273-deepseek-engram` 与 source component 登记 |

## 2. 实测

| 命令 | 结果 |
| --- | --- |
| `waf build --targets=ndnsf-distributed-inference,spec273-deepseek-engram` | exit 0 |
| `./build/spec273-deepseek-engram` | **4/4 cases、44/44 assertions PASS** |

覆盖：无 Engram 层空计划；host-gather degree 4 共享 module/ranks 0–3/行字节界；tp-row-shard degree 4
行区间 0–256–512–768–1024、每 rank 单 rank、rowExtent 正确；engramMode=none、缺 engram_rows 轴、非法 degree 均拒绝。

## 3. 边界（未完成）

- 未做 ONNX 子图替换/去除表 initializer、未注入 `ndnsf.deepseek::engram_gather` 节点（T23b 后续）；
- 未生成/校验真实 host module 文件与 digest（T23a 注册表已就绪）；
- 行字节界暂按 topK×hiddenSize×2 估算，真实 Engram 表身份/布局由准备导出提供；
- 与 runtime/assembly 的接线未做。

## 4. 回归（实跑）

`spec272-deepseek-catalog` 211/211、execution 1769/1769、stored-model 3629/3629、whole-region 2447/2447、
split 16/155；spec273 全部目标通过（multi-publication 116、parallel-facts 45、resource 32、parallel-catalog 25、
publication-transport 16、tp-slices 246、host-module 43、carried-state 46、kernel-abi 69、engram 44）。

## 5. 审计修正（AUD-5b916e58，2026-11-30）

- C13 冻结常量改用官方值：每 token 每层 `rowsPerTokenMax=24`、`encodedBytesPerToken=24×(256+8)=6,336`、
  `outputBytesPerToken=24×256×2=12,288`（不再借用 MoE topK / hiddenSize）。
- opType 改为 C13 ABI 的 `ndnsf.deepseek::EngramGather` v1。
- 仍缺：`hostModule` 的认证表身份（tableDigest/rowBytes/layoutDigest/objectIds）与 moduleId 绑定、
  官方小表上的行/字节核对、去 initializer 与租约释放，均在 T23a/T23b 后续。

## 6. 第三切片：hostModule 身份绑定（2026-11-30）

**变更**：`nativeDeepSeekEngramPlan(facts, degree, hostModules)` 现在对 host-gather **强制要求**
每层已封存的 `NativeHostModuleDescriptor`：
- descriptor 必须通过 `validate()`、`rowBytes == 264`（`[rows,256]+[rows,8]`）、`rowCount >= 24`、有 objectIds；
- 计划槽携带真实 `hostModuleId`、`tableDigest`、`rowCount`；缺失 module 或行布局不符都 fail-closed；
- tp-row-shard 不消费 hostModules（表留在 rank initializer 分片），行为不变。

**实测**：`spec273-deepseek-engram` **4/4 cases、50/50 assertions PASS**——合法 module 绑定并填充
id/digest/rows；缺 module、`rowBytes=256`、tp-row-shard 免 module 均符合预期。

**仍缺**：moduleId 与 sealed 图/表身份的最终对账、objectIds 授权读取、ONNX 子图替换/去 initializer。

## 7. 第四切片：host-gather 去 initializer 计划（2026-11-30）

**新增**：`DeepSeekV41EngramInitializer`（name/layer/kind∈{table,scale}/byteCount）与
`nativePlanEngramInitializerRemoval(gatherPlan, hostModules, initializers)`：
- 每个 host-gather Engram 层必须恰有 1 个 `table`（`rowCount*256` 字节）与 1 个 `scale`
  （`rowCount*8` 字节），字节数必须与 sealed hostModule 一致；
- 返回删除的 initializer 名、删除字节、每层字节与保留计数（C13：host-gather 下不得保留第二份设备内拷贝）；
- 重名/缺 table 或 scale/尺寸不符/空 plan/非 host-gather（tp-row-shard）均 fail-closed。

**实测**：`spec273-deepseek-engram` **5/5 cases、62/62 assertions PASS**——1 层 table+scale+额外权重：
删除 2 个、删除 264,000 B（rowCount=1000）、保留 1、按层计账；缺 scale/错误字节/重名/tp-row-shard/空 plan 拒绝。

**仍缺**：真实 ONNX 图改写执行（去 initializer + 注入 `EngramGather` 节点）、objectIds 授权读取与
真实层 1/14 表身份对账（T23b/T23c）。

## 8. 第五切片：EngramGather 节点 ABI（2026-11-30）

**新增**：`DeepSeekV41EngramGatherNode` + `nativeBuildEngramGatherNode(spec, hostModule, batch, sequence)`：
- 固定 C13 ABI：domain `ndnsf.deepseek`、opType `EngramGather`、version 1；
- indices `int64 [B,S,24]`、output `bfloat16 [B,S,24,256]`；
- 每 token 6,336 编码字节 / 12,288 输出字节；moduleId/tableDigest 来自 sealed hostModule；
- 仅 host-gather、module id/digest 必须与计划一致、rowCount≥24、计划字节与 ABI 一致、B/S 非零。

**实测**：`spec273-deepseek-engram` **6/6 cases、84/84 assertions PASS**——B=1/S=128 节点字段与形状/字节；
tp-row-shard、module id 不符、rowCount<24、计划字节不符、B=0 均拒绝。

**仍缺**：真实 ONNX 图改写执行（删除 initializer + 替换节点）、objectIds 授权读取与真实表身份/端到端数值。
