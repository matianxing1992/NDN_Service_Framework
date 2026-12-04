# Spec 273 · T10b 第一切片回执：多 part 模型只读元数据重开

> 分支 `spec273`。实现 `nativeOpenStoredModelMetadata(handle, io)`：只读取 meta part 的
> catalog+manifest 对象，返回完整 manifest、canonical digest 与**精确读取 trace**；
> 权重 part 的对象不在 trace 中。尚未接入 `NativeRequester`/Provider 的实际重开流程。

## 1. 改动

| 文件 | 变更 |
| --- | --- |
| `stored-model-multi-publication.hpp/.cpp` | 新增 `NativeStoredPreparedModelMetadata{manifest, manifestDigest, readObjectNames, readWireBytes}` + `nativeOpenStoredModelMetadata`：包装 read port 记录每个 fetch 的 Data 名字与字节；内部复用 `nativeLoadStoredModelManifest`（严格 meta 形状：恰 2 对象、manifest 大小上限、canonical 解码） |
| `tests/unit-tests/spec273-multi-publication.t.cpp` | 2 用例（22 用例/141 断言总量） |

## 2. 实测

| 命令 | 结果 |
| --- | --- |
| `waf build --targets=ndnsf-distributed-inference,spec273-multi-publication` | exit 0 |
| `./build/spec273-multi-publication` | **22/22 cases、141/141 assertions PASS** |

覆盖：meta part 重开得到与发布一致的 manifest/digest；读取 trace ≥2 个对象且全部位于 meta 前缀下、
不含 part-1/part-2 对象；非 meta 形状的普通 publication 重开被拒绝（`StoredModelManifestError`）。

## 3. 边界（未完成）

- 尚未接入 `NativeRequester`/Provider 的重开入口与实际 Repo 网络读取；
- 未验证坏 meta 的更多形态（自引用/catalog 覆盖/跨 part 替换）与重启后并发；
- 读取 trace 目前记录 meta 对象名，尚未反查 object-key index/授权。

## 4. 回归（实跑）

`spec272-deepseek-catalog` 211/211、execution 1769/1769、stored-model 3629/3629、whole-region 2447/2447、
split 16/155；spec273 全部目标通过（multi-publication 141、parallel-facts 45、resource 32、parallel-catalog 25、
publication-transport 16、tp-slices 246、host-module 43、carried-state 46、kernel-abi 69、engram 44）。

## 5. 第二切片：meta 重开对账认证 modelDigest 与 root（2026-11-30）

**变更**：`nativeOpenStoredModelMetadata` 现在直接加载认证 meta catalog，解码 manifest 后强制对账：
- `manifest.modelDigest == catalog.modelDigest()`（`DI_STORED_METADATA_MODEL_DIGEST_MISMATCH`）；
- catalog 的 rootName/rootWireDigest 必须等于私有 handle 的 trust anchor（`DI_STORED_METADATA_ROOT_MISMATCH`）；
- 返回值新增 `modelDigest/rootName/rootWireDigest`；原 `nativeLoadStoredModelManifest` 与重开共享同一解码 helper。

**实测**：`spec273-multi-publication` **25/25 cases、166/166 assertions PASS**——正常 meta 重开字段一致；
**人工构造** catalog modelDigest 与 manifest 不符的 meta 形状 publication 被 `MODEL_DIGEST_MISMATCH` 拒绝。

**仍缺**：正常 Requester 入口重开、Selection/Provider 授权路径、真实 Repo 进程读集。
