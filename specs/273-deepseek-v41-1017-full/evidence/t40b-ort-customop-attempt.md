# Spec 273 · T40b ORT custom-op 集成尝试（2026-11-30，未通过）

## 目标

把 `ndnsf.deepseek::EngramGather` 包成 ORT custom op，在 candidate SIF 的 ORT 1.31 上加载并执行，
输出与 host 参考对照。

## 已完成步骤

1. ONNX 模型：本地生成 `engram_gather.onnx`（207B，inputs `indices` int64[4,24]、`table` uint8[2112]，
   output `gathered` bf16[4,24,256]，custom domain `ndnsf.deepseek`/op `EngramGather`）。
   本地 standalone 链接 `/opt/onnx-1.17.0/lib/libonnx_proto.a` 会在静态初始化阶段崩溃
   （`std::system_error Unknown error -1`），改为链接 `build/libndnsf-distributed-inference.so`
   （其已内联 ONNX proto）后成功生成模型。
2. custom op .so：在 candidate SIF（g++9 + `/opt/onnxruntime/include`）内编译成功：
   `g++ -std=c++17 -fPIC -shared -DORT_API_MANUAL_INIT -I/opt/onnxruntime/include -o libengram_gather_op.so engram_gather_custom_op.cc`
3. probe：在 candidate SIF 内编译成功并链接 `libonnxruntime.so`。

## 首个失败边界

probe 在 `Ort::Session` 构造（注册 custom op 后加载模型）时 **Segmentation fault**；
env/register 步骤均正常打印，run 之前崩溃。尚未定位到 ORT 内部还是 custom-op 注册对象生命周期。

## 未完成

- ORT custom op 真正执行与逐值对照；
- 修复该崩溃（下一步：最小空域/简单 op 对照、检查 ORT 1.31 对 `CustomOpBase` 注册对象生命周期要求）；
- CUDA EP 下的 custom op（需 candidate SIF + GPU 节点）。

## 工件/命令

源文件位于 `Experiments/probes/spec273-ort/`；运行环境 candidate SIF
`candidate-spec272-56c85533-seal34b3ec22.sif`，ORT `/opt/onnxruntime`（1.31.1）。
本次尝试未修改产品代码。

## 后续（已解决，2026-11-30 同轮）

该 segfault 已定位并修复：`RegisterCustomOps` 中把 host 的 `OrtSessionOptions*` 放进**拥有所有权**的
`Ort::SessionOptions` 包装器，函数返回时 wrapper 释放 host options，ORT 随后使用已释放内存。改用 C API
`Ort::GetApi().AddCustomOpDomain(options, domain)` 后通过。成功回执见 `t40b-ort-customop-receipt.md`
（CPU EngramGather，24,576 值 0 失配）。本文仅保留为首个失败边界记录。
