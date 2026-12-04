# Spec 273 · 模型发布 transport 策略回执

> 分支 `spec273`。用户要求模型发布默认使用 segment manifest，旧逐包路径用于 fallback。本切片实现配置解析和 fallback 观测。

## 1. 改动

| 文件 | 变更 |
| --- | --- |
| `model-publication-transport.hpp/.cpp` | `NDNSF_MODEL_PUBLICATION_TRANSPORT` 缺省请求 `segment-manifest`，支持显式 `legacy`，非法值抛错。`nativeResolveModelPublicationTransport(readiness)` 返回 requested、effective、readiness 和 fallback |
| `model-repository-publication.cpp` | `commitPacketGroup` 固定传 `RequiresWriterManifestPreparation`。第一次解析的 manifest 请求可记录 requested、effective 和 readiness。实际组包后仍由 `RepoClient::publishData` 写入 |
| `tests/unit-tests/spec273-publication-transport.t.cpp` | 5 用例、16 断言，覆盖默认请求、未就绪回退、`Ready` 时的策略选择、显式 legacy 和非法值 |

## 2. 实测

| 命令 | 结果 |
| --- | --- |
| `waf build --targets=ndnsf-distributed-inference,spec273-publication-transport` | exit 0 |
| `./build/spec273-publication-transport` | **5/5 用例、16/16 断言通过** |

## 3. 当前路径和接入边界

`commitPacketGroup` 当前记录的 `effective` 为 `legacy`。`Ready` 的证据来自策略单测。生产入口仍待接入 writer 侧 manifest 准备、stored-model 对象命名和身份绑定、`publishPreparedManifest` 的 compact INSERT 分支，以及实际回退和原名读回检查。

用户随后授权在 `spec273` 内实现默认路径，见 [基线策略](baseline-policy.md#31-2026-11-30-用户补充指令)。合并或提供 writer API 后仍需从生产入口确认实际分支。旧逐包数据保留其原有测量范围，发布吞吐按基线策略验收。

## 4. 回归（原切片）

与 T20b 同批通过 `spec272-deepseek-catalog` 211/211、execution 1769/1769、stored-model 3629/3629、whole-region 2447/2447，以及当时的 Spec 273 组件目标。此切片只修改策略和观测，未改变 Repo wire/schema。
