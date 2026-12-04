# Spec 273 · T13/T20c 真实 11.86GB 1017 cut1 组件：分区规划与 per-rank 物化（2026-11-30）

## 1. 官方资产身份（本地缓存，已有）

| 项 | 值 |
| --- | --- |
| 资产 | `/home/tma1/.cache/ndnsf/spec272/realcomp/component/` |
| repository / revision | `deepseek-ai/DeepSeek-V4.1-Flash-1017` / `1bae0e1088993b9b82de08f59de5be5a34e42170` |
| canonical graph | `deepseek_v41_1017_cut1_component.onnx`，1,248,516 B，sha256 `c1e2e94be98e2e48abb00bb80b2a87b262adff36a5d931f01c75fda282bd63ac` |
| canonical weights | `model.onnx.data`，**11,862,540,288 B**，sha256 `9c9fbd3e42af9d3cb6fa50a096a46a9c04fdb085a162e2a3031f45ce5b8f639d` |
| tokenizer | `tokenizer.json` 6,367,257 B，sha256 `c90dfa01…` |
| component | `deepseek-v41-1017-cut1-stage0-plus-output-projection`，2 layers / hidden 5120，768 nodes |

该资产此前只用于 Spec 272 的有界组件证据；本轮用它做 Spec 273 的 C11 分区与 per-rank 物化探针。

## 2. C11 两 part 规划（真实 initializer 清单）

探针：`Experiments/probes/spec273-component/component_probe.cc --plan`。

```
{"initializers":76,"externalInitializers":19,"materialBytes":11863736721,
 "largestObjectBytes":2647654400,"minimumParts":2,"maxPartBytes":8000000000,
 "parts":2,"plannedBytes":11863736721,
 "partBytes":[7049719889,4814016832]}
```

- 76 个 initializer（19 个 external_data），material 合计 11,863,736,721 B；
- **两 part 精确覆盖**，part 字节 [7,049,719,889 / 4,814,016,832]；最大单对象 2,647,654,400 B 可放入任一 part；
- 分区由 `nativePlanStoredModelPartitionByObjects` 计算并校验 `sum(parts)==total`。
- 这是 T13 的**规划/容量**证据，不是实际 Repo 发布/冷读证据。

## 3. 真实 initializer 的 per-rank 物化（T20c 机制）

探针：`--slice graph.onnx model.onnx.data 2`（external_data 经 loader 读取 12GB 文件）。

```
{"tensor":"L0.wq_b_t","degree":2,"rows":1280,"bytes":167772160,
 "rankBytes":83886080,"concatenatedMatchesSource":true}
```

- 选取真实 external initializer `L0.wq_b_t`（1280 行、160 MiB），按行切成 2 rank；
- 每 rank 派生图保留 tensor 名、行数减半（80 MiB），两 rank raw bytes 拼接与源文件对应区段**逐字节一致**；
- 产品 `nativeMaterializeRankOnnx` + external_data loader 已在真实 11.86GB 组件上验证。

## 4. 边界

- 未做 11.86GB 的真实 Repo 多 part 发布、冷/暖读与会话吞吐测量（需要 Repo 服务与约 24GB 临时空间；
  本机 `/` 77G 可用、Tiger `/project` 配额接近上限）；
- 两 part 规划使用 component material 总字节；tokenizer/graph 作为单独对象尚未并入 part 字节；
- per-rank 物化是机制验证（单 tensor、degree=2），尚未由 facts 轴/scale packing 驱动整模型 per-rank 工件；
- 官方资产为 local cache（非 tracked input），复现依赖该缓存或重建 recipe。

## 5. 追加：1GiB 对象上限下的 payload 分块规划（2026-11-30）

真实组件的 initializer 最大 2,647,654,400 B，超过单 stored object 的 1 GiB 上限，因此发布计划按
512 MiB payload 分块（T13 发布探针同口径）。同一 graph 的分块规划：

```
{"initializers":94,"externalInitializers":19,"materialBytes":11863736721,
 "largestObjectBytes":536870912,"minimumParts":2,"maxPartBytes":8000000000,
 "parts":2,"plannedBytes":11863736721,
 "partBytes":[7586590801,4277145920]}
```

- 37 个只发布 weights 的 external chunk（见发布回执）与计划中的 94 个对象口径不同：计划含所有 initializer
  （含 inline 小张量）分块，发布探针只发布了 external weights；
- 两 part 预算 8GB 下仍为 2 parts，精确覆盖且单对象 ≤512MiB。
