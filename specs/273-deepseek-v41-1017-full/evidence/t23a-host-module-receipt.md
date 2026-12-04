# Spec 273 · T23a 第一切片回执：host 模块描述与只读映射注册表

> 分支 `spec273`。实现 C13 的 host 子模块基础设施：描述符、JSON 身份、进程级只读映射注册表与引用计数。
> 尚未接入 ONNX runner/Provider 装配（T23a 后续）。

## 1. 改动

| 文件 | 变更 |
| --- | --- |
| `cpp/ndnsf-di/host-module.hpp/.cpp`（新增） | `NativeHostModuleDescriptor`（moduleId/tableDigest/bytes/path/sharingScope/rowsPerTokenMax/bytesPerTokenMax/hostRamBytes/verifyDigest）+ `validate()`；canonical JSON 编解码（schema `ndnsf-di-host-module-v1`，严格 10 字段）；`NativeHostModuleLease`（move-only，release/析构自动归还）；`NativeHostModuleRegistry`（进程单例，按 `(moduleId, tableDigest)` 共享同一只读映射） |
| 行为 | acquire 前校验：id 字符集、sha256 格式、bytes>0、scope ∈ {provider-process, node-shared-readonly}、rows/bytesPerToken 上限>0、hostRam ≥ bytes；`STAT` 校验文件存在且大小一致；`verifyDigest` 流式 sha256（1 MiB 块，避免整表入内存）；`mmap(PROT_READ, MAP_PRIVATE)`；两个 lease 指向同一 data/mappingId，最后一个 release 时 munmap；注册表析构兜底 munmap |
| `tests/unit-tests/spec273-host-module.t.cpp`（新增） | 3 用例/43 断言 |
| `tests/wscript`、`tests/check-profiles.json` | 新 target `spec273-host-module` 与 source component 登记 |

## 2. 实测

| 命令 | 结果 |
| --- | --- |
| `waf build --targets=ndnsf-distributed-inference,spec273-host-module` | exit 0 |
| `./build/spec273-host-module` | **3/3 cases、43/43 assertions PASS** |

覆盖：描述符 JSON 往返与严格负例（坏 digest/非法 scope/零 token 预算/hostRam<bytes/未知字段）；
同 (id,digest) 两次 acquire 共享同一映射（data 指针、mappingId 一致、mappedBytes 只计一份、引用计数正确，
首个 release 后仍可读）；错误 digest/错误大小/缺失文件均在映射前拒绝且不泄漏映射；
`verifyDigest=false` 时跳过摘要校验（显式标志，不默认跳过）。

## 3. 边界（未完成）

- 尚未接入 `OnnxRuntimeModelRunner` / Provider 装配 / facts-catalog 的 hostModule 引用；
- 203 GB 表的实际首触时间、PSS/cgroup 共享页计量仍待真实表 + 分配内探针（T06/T23c）；
- 权重表仍是 Repo 对象、Provider 通过对象键 lease 获取（T12/T23b），本切片只做本地映射基础设施。

## 4. 回归（实跑）

`spec272-deepseek-catalog` 211/211、execution 1769/1769、stored-model 3629/3629、whole-region 2447/2447；
spec273：multi-publication 116、parallel-facts 45、resource 32、parallel-catalog 25、publication-transport 16、
tp-slices 246、host-module 43，全部通过。

## 5. 第二切片：C13 hostModule 认证身份字段（2026-11-30）

**变更**：`NativeHostModuleDescriptor` 增加 C13 正式字段 `quant`（仅接受 `fp8-e4m3x1x32-ue8m0`）、
`rowCount`、`rowBytes`、`layoutDigest`、`sourceRevision`、`objectIds[]`、`checksum`、`mode`
（仅接受 `host-readonly-mmap`）；校验 `bytes == rowCount*rowBytes`、objectIds 非空且唯一、
digest/checksum 为 sha256 格式；canonical JSON 严格 18 字段。

**实测**：`spec273-host-module` **4/4 cases、74/74 assertions PASS**——JSON 往返、非法 quant/layout/checksum/mode、
重复 objectIds、bytes/rowCount 不一致均拒绝；共享映射/引用计数/坏文件负例保持通过。

**仍缺**：moduleId 与实际表 digest/layout 的绑定、objectIds 与 publication 对象的授权读取接线、
真实层 1/14 表身份对账（T23b/T23c）。

## 6. 第三切片：表范围（byte range）映射（2026-11-30）

**变更**：C13 允许表本体作为 publication 对象中的一段字节，hostModule 描述符新增：
- `fileBytes`（对象文件总大小，0 表示等于 `bytes`）、`byteOffset`（表在文件内偏移）、`bytes`（映射范围长度）；
- 校验：`bytes == rowCount*rowBytes`、`byteOffset + bytes <= fileBytes`；
- acquire 对同一 fd 做 `fstat` 大小校验、`pread` 全文件 sha256、按页对齐 `mmap` 后偏移到表起点；
  munmap 使用对齐 base/length；替换 inode 仍拒绝；
- canonical JSON 严格 20 字段。

**实测**：`spec273-host-module` **6/6 cases、606/606 assertions PASS**——8192 B 文件中 offset 4096/512 B
范围的逐字节内容正确、越范围/文件过小拒绝、未对齐 offset（100）经页对齐正确映射；原有 JSON/映射/引用计数/
替换 inode 用例保持通过。

**仍缺**：objectIds→对象范围的授权读取接线、CUDA drain 后释放顺序、真实层 1/14 表证据（T23b/T23c）。

## 7. 流程教训（2026-11-30）

修改头文件后未重建测试目标会读到旧结构体布局，表现为莫名其妙的 `bytes != rowCount*rowBytes` 断言；
重建目标后 6/6、606 断言通过。后续每次库/头变更都重建对应测试目标后再执行。

## 追加：C13 host-gather 行读取与计量（2026-11-30）

**新增**：`NativeHostModuleLease::gatherRows(rows, rowBytes, out)`：
- 仅按声明行号读取只读 mmap，行号越界或 `rowBytes` 不能整除映射范围即 fail-closed；
- 累计 `rowsRead()`/`bytesRead()` 供 C13 计量（仅计数实际 gather 的行/字节，失败不增加）。

**实测**：`spec273-host-module` **7 用例/623 断言**——24 行×6336B 的合成表按 [0,23,5] gather 内容正确，
计数=3 行/19008B；越界行与错误 rowBytes 被拒且计数不变；`spec273` profile **138/138**。

**仍缺**：真实 203GB Engram 表、与 GPU gather kernel 的同步/延迟测量（T23c）。
