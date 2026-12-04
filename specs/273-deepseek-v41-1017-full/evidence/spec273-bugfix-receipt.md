# Spec 273 分支缺陷审查与修复回执（2026-11-30）

独立审查（3 个只读 reviewer）+ 本地复现/回归，确认并修复以下缺陷。每条都先复现，修复后由对应
单测/集成用例或 ASAN 覆盖；未修复的契约缺口单列在 §3，不声称已验证。

## 1. 已确认并修复

| # | 缺陷 | 修复 | 验证 |
| --- | --- | --- | --- |
| 1 | `NativeHostModuleLease` move 构造/赋值未搬运 `rowsRead/bytesRead`，按值返回时 C13 gather 计量归零 | move 两个方向都搬运计量，源对象清零 | `spec273-host-module` 新增 `LeaseMoveKeepsGatherMetering` |
| 2 | host-module 注册表命中缓存时跳过 digest 校验：先 `verifyDigest=false` 映射错误内容，后 `verifyDigest=true` 直接复用 | 映射记录 `digestVerified`；验证性 acquire 命中未验证映射时先对该 fd 重算 sha256 | 新增 `VerifyingAcquireCannotInheritAnUnverifiedMapping` |
| 3 | host-module `rowCount*rowBytes` 无溢出检查；诊断接口无锁读 map | 先做除法界检查；`mappingCount/mappedBytes` 加锁 | 现有用例 + ASAN |
| 4 | carried-state gate 的 `produced(0)`/`consumed(0)` 恒 false（`m_releasedEpoch=0` 且未看 `m_hasReleased`） | 仅当 `m_hasReleased` 时才按 released 判断 | epoch-0 用例新增查询断言 |
| 5 | rank-artifact external_data 缺省 `length` 被当成整文件大小，`offset>0` 且无 length 的合法 ONNX 被拒；`checksum` 键被拒 | 缺省长度改为 `file.size()-offset`；接受并忽略可选 checksum | 新增 `ExternalDataDefaultsToTheRestOfTheFile` |
| 6 | rank-artifact 4-bit 非字节对齐测试喂错 raw 大小，真正的对齐 guard 未覆盖 | 用例改为 3 字节 `{2,3}` INT4 | 现有 `BOOST_CHECK_THROW` 现在命中对齐 guard |
| 7 | partition 按对象分组 `currentBytes + bytes` 可 uint64 回绕，产生 0 字节 part 且无异常 | 改为 `bytes > maxPartBytes - currentBytes` | 新增 `ObjectGroupingDoesNotWrapTheByteSum`；另修复总分区 ceil 溢出 |
| 8 | capacity 的 `totalDeviceBytes += peak` 可回绕 | 加界并拒绝 `CAPACITY_TOTAL_DEVICE_BYTES_OVERFLOW` | 构建 + 现有容量用例 |
| 9 | 多 part 发布不校验 part catalog 的 `modelDigest`，错误模型可成功发布并 commit meta | 每个 part 发布后读回 catalog，要求 `modelDigest == manifest.modelDigest` | 新增 `PublicationRejectsAPartFromAnotherModel`；并修正测试 helper 默认 digest |
| 10 | manifest `coverageDigest` 编码/解码不对称（别名可写入非法摘要，round-trip 失败） | 校验非空 coverageDigest 为合法 sha256 且等于 catalogDigest | 新增 `ManifestRejectsACoverageDigestAliasMismatch` |
| 11 | manifest part 名用 DEFAULT URI，`NDN_NAME_ALT_URI` 改变字节/摘要 | 改用 CANONICAL URI | 现有 round-trip + 全量回归 |
| 12 | journal `flush()` 用 `ofstream::flush`，无 fsync/目录持久化；meta 发布与 journal 记录之间有崩溃窗口 | journal 改用 `detail::writePrivateCheckpointBytes`（fsync 文件+目录）；meta 使用确定性的 `.meta` preparation state，崩溃后重试复用同一 meta publication | 现有 resume/sealed-handle 用例 + 全量回归；崩溃注入未做（见 §3） |
| 13 | `NativeSplitCandidate::canonicalJson` 不包含 `customOpDomains`，不同 kernel ABI 的 candidateDigest 相同 | 非空时按排序去重写入 candidate JSON（旧候选字节不变） | 代码审查 + 真实 catalog 探针（§2） |
| 14 | coverage gate 用 full `domain::op` 对比真实 graph 的裸 `op_type`，真实 custom 节点恒未覆盖 | 同时接受裸 op 名，冲突的裸名报 `DI_QUANT_KERNEL_ABI_AMBIGUOUS`；删除不可达的空例外分支 | `spec273-kernel-abi` 改为裸 op 名并通过 |
| 15 | CUDA EngramGather 无表行边界检查，越界 index 导致 GPU OOB 读 | Compute 先从该 stream 拷回 indices，校验 `0<=row<rows`，再启动 kernel | 产品库重编译 + GPU 探针 24576 元素 0 失配 |
| 16 | EngramGather ABI 形状在节点/契约（`[B,S,K]->[B,S,K,256]`）与 ORT op（`[tokens,24]->[tokens,24,256]`）不一致 | CPU/CUDA op 改为任意前导维 + 末维 K，输出前导维+`[K,256]`；旧 rank-2 形状仍得到 `[tokens,24,256]` | GPU 探针 0 失配；CPU 库重建 |
| 17 | FP8/FP4 custom op 只检查部分形状，错误 scale/B 形状会 OOB | 校验 A/B/两 scale 的完整形状与块数 | GPU 探针 FP8/FP4 256 元素 0 失配 |
| 18 | role V3 生产 writer/reader 不校验 `custom_op_domains`，`sameAssembly` 不比较该字段 | 增加非空/唯一/含域校验；`sameAssembly` 比较；codec 同样校验 | `spec273-kernel-abi` role codec 用例 + 全量 roster |
| 19 | kernel ABI `opType` 允许非 `ndnsf.deepseek` 域，与固定 domain 字段矛盾 | `DeepSeekV41KernelAbi::validate` 要求 `ndnsf.deepseek::` 前缀 | `spec273-kernel-abi` 新增 foreign-domain 拒绝用例 |
| 20 | ORT session identity 不包含 custom-op 库/域/opType，装库升级后可复用旧 session | identity 在任一 custom-op 字段非空时框架化这些字段（旧 identity 不变） | 构建 + 现有 runner 回归 |
| 21 | MOE partial-sum 秩校验假设计划秩为 `0..n-1`，外部构造计划可错配 egress | 用实际 shard rank 集合/最后 shard rank 校验 | 构建 + `spec272-deepseek-*` 回归 |
| 22 | oracle typed capture 缺 `rounds` 时抛 `nlohmann::out_of_range` 而非 `invalid_argument` | 显式 find + `invalid_argument` | `spec273-oracle-compare` |
| 23 | 测试缺陷：META_EARLY 手工 journal 仍用 v1 导致只测 schema；duplicate-name 用例先被 handle 校验拦下；manifestDigest 断言同源自证 | 改为 v2 + 断言 `DI_STORED_JOURNAL_META_EARLY`；重复几何用例断言实际 `DI_STORED_MANIFEST_HANDLE_PARTS`；改为修改 manifest 字段证明 digest 覆盖 | `spec273-multi-publication` 36 用例/336 断言 |

## 2. 本轮验证

- `spec273` roster：**155/155 executed, 0 failed**（含新增用例）；
- 受影响单元：multi-publication 36/336、kernel-abi 12/131、rank-artifact 10/153、host-module 9/653、
  oracle-compare 9/102、partition 9/87、carried-state 15/121；
- ASAN/UBSAN（build-ASAN-UBSAN）同样全部通过，无 sanitizer 报告；
- `spec272-deepseek-*`：211/1769/3629/2447/155 全过；真实 Repo 三个多 part 集成用例 292/270/262 断言通过；
- 产品 GPU custom ops：FP8/FP4 各 256 元素、EngramGather 24576 元素，**0 失配**（RTX 6000 Ada，driver 560.28.03）；
- 真实 11.86 GB 组件 catalog probe：candidate/role 携带 `ndnsf.deepseek`（见 t40b 回执 §11）。

## 3. 仍未闭合、明确记录（不再声称无缺陷）

- C15 的 Provider 首次 run 前 **覆盖门/ABI 准入函数仍无生产调用点**；库 digest/cudaArch/buildId 校验已有 API 但无安装清单接线；
- `NativeModelDescriptor` 只有 none/int8/int4/dynamic_int8 子类型，真实 FP8/FP4 模型无法靠 descriptor 触发
  `kernel_abi` 强制绑定（当前只有显式声明 kernel_abi 时启用）；
- 多 part journal 的“meta 已发布但 journal 未记录”窗口只做了确定性 preparation state 缓解，未做故障注入；
- 真实 Repo 服务重启/会话吞吐、全模型 T41/T43 仍受资源与资产限制（见 `spec273-resource-freeze.md`）。
