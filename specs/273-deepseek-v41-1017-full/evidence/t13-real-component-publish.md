# Spec 273 · T13 真实 11.86GB 1017 cut1 组件：两 part C11 发布与重启读（2026-11-30）

## 1. 资产

`deepseek-ai/DeepSeek-V4.1-Flash-1017` revision `1bae0e10…`（cut1 stage0+output projection）：
canonical graph sha256 `c1e2e94b…`（1,248,516 B）、weights sha256 `9c9fbd3e…`（**11,862,540,288 B**）、
tokenizer sha256 `c90dfa01…`。本地缓存路径见 `t13-real-component-planning.md`。

## 2. 发布/读取结果

探针：`Experiments/probes/spec273-component/component_publish.cc`（disk-backed original-packet store，
fresh instance 模拟 Repo restart；**不是 Repo 服务/网络测量**）。

```
{"schema":"ndnsf-spec273-component-publish/1","degree":2,"objects":37,
 "materialBytes":11862540288,"partBytes":[5730467840,6132072448],
 "metaParts":2,"objectCount":2,
 "publishSeconds":214.001,"readSeconds":119.205,
 "publishMbPerSecond":55.4323,"readMbPerSecond":99.5137,"readMismatches":0}
```

- 19 个 external initializer 按 512MiB payload 上限切成 37 个对象；
- 两 part 字节 [5,730,467,840 / 6,132,072,448]，meta manifest 两个 part，C11 handle parts=2；
- 冷发布 214.0s（55.4 MB/s 本地磁盘 store），fresh instance 读回 119.2s（99.5 MB/s），
  逐对象 plaintext 与源文件对应区段 **0 失配**；
- 峰值 store 约 16GB，任务结束后已删除临时 store。

## 3. 边界

- 使用本地 disk-backed PacketIo 而非真实 RepoNode/服务进程；55.4/99.5 MB/s 是本机
  AES+分段+文件写的流水线速率，**不是 Repo/网络吞吐**，不能用于 T13 的分会话 MB/s 结论；
- 仅发布 weights external initializers；graph/tokenizer 与 inline tensors（约 1.2MB）未纳入 part 字节；
- 未做故障注入续跑、并发会话、真实 wire、Repo 服务重启与清理证据；
- 复核依赖 local cache 资产（非 tracked input）。

## 4. 追加：完整 11.86GB 的故障注入续跑 + 冷/暖读（2026-11-30）

同一官方组件、同一 disk-backed store；首次尝试在 part 2 前模拟中断（part 1 已 durable），
随后用保留的 part 1 handle 续跑，只补 part 2 与 meta：

```
{"schema":"ndnsf-spec273-component-publish/1","degree":2,"objects":37,
 "materialBytes":11862540288,"partBytes":[5730467840,6132072448],
 "metaParts":2,"objectCount":2,
 "publishSeconds":218.57,"readSeconds":118.078,
 "publishMbPerSecond":54.2733,"readMbPerSecond":100.463,
 "warmReadMbPerSecond":101.685,"interrupted":true,
 "readMismatches":0,"warmReadMismatches":0}
```

- 中断后续跑成功，最终两 part + meta 完整，37 个对象读回明文 0 失配；
- 冷读 100.5 MB/s，暖读 101.7 MB/s（本地 page cache；AES/解密 CPU 仍是瓶颈，暖读提升很小）；
- 本地临时 store 约 16GB，运行后已清理。

### 更小真实子集（2.94GB，7 chunks）独立复跑

```
publishMbPerSecond=53.1177 readMbPerSecond=99.7422 warmReadMbPerSecond=101.533
interrupted=true readMismatches=0 warmReadMismatches=0
```

两次运行一致表明：中断续跑、两 part 组装、冷/暖读在本机流水线上稳定。

**仍非 Repo/网络证据**：这些速率是本地文件 store 的 AES+分段+写/读流水线速率，不能代替 Repo 服务进程、
真实 wire、分会话并发与网络吞吐测量。

## 5. RepoCore 诊断尝试（未完成，2026-11-30 审计后）

尝试把同一探针切到真实 `RepoCore` + `makeSqliteRepoStore`（`store=repocore`）：
- 修正了入口 workdir 所有权、`create_directories` 错误检查、重开前释放旧 sqlite authority lock；
- 但 `makeSqliteRepoStore` 逐包事务在 3GB 子集上 30s 仅写入约 84KB，无法在合理时间内完成；
  已主动停止并删除临时 store，**不声称 RepoCore/服务重启通过**；
- 正式服务使用 tiered filesystem store，下一步应按审计建议复用认证 Repo 服务小载体。

## 6. 追加：密封 handle 导出后重开（完整 11.86GB，2026-11-30）

发布完成（meta durable）后把私有 handle 密封导出（固定 32B 测试保护密钥），再用
`nativeLoadSealedStoredModelHandle` 重新加载，**仅凭该 handle 文件**执行两遍读：

```
{"degree":2,"objects":37,"materialBytes":11862540288,
 "partBytes":[5730467840,6132072448],"metaParts":2,"objectCount":2,
 "publishSeconds":219.153,"readSeconds":118.565,
 "publishMbPerSecond":54.1289,"readMbPerSecond":100.051,
 "warmReadMbPerSecond":101.378,"interrupted":true,"store":"disk",
 "handleBytes":1093,"sealedHandleParts":2,
 "readMismatches":0,"warmReadMismatches":0}
```

- 密封 handle 仅 **1093 B**，含 2 个 part 的 publication 引用与 part key；
- 从密封文件重载后读回 37 个对象，冷/暖各 0 失配；中断续跑仍为 true；
- 2.94GB 子集独立复跑同样通过（handleBytes=1093，0 失配）。

这覆盖了 C11 “meta durable 后才导出 handle、凭密封 handle 重开”的本地流水线语义；仍是本地文件 store，
不是 Repo 服务/跨进程服务重启证据。
