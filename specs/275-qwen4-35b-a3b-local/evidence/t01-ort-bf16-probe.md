# T01 · ORT 1.26 CPU BF16 外部物料探针

日期：2026-12-04。探针使用本机 C++ ORT `/opt/onnxruntime-1.26.0`，不是 Python
`onnxruntime` 包。目标只回答一个前置问题：Qwen4 的 BF16 外置 initializer 能否在没有
全模型 Cast 的情况下被 CPU 读取并按行 Gather。

## 探针 A：BF16 initializer + Cast + MatMul

- ONNX opset 17，initializer `W_bf16` 为 `[4,2]` BF16，`Cast` 到 FLOAT 后与
  `[1,4]` 输入做 `MatMul`。
- 结果：`y = [50,60]`，形状 `[1,2]`，与手算一致。
- 结论：ORT CPU 可读取 BF16 initializer，`Cast` 和后续 FLOAT MatMul 正常。

## 探针 B：外部数据 BF16 Gather + Cast

- `W_bf16` 为 `[2,4]`，保存到 `bf16_probe.data` 外部文件；模型
  `Gather(axis=0, indices=[1])` 后 `Cast` 为 FLOAT。
- 结果：`[5,6,7,8]`，形状 `[1,4]`，证明 external data 的 BF16 行读取和 Cast 可用。

## 探针 C：BF16 MatMul 直接执行

- 输入和 initializer 都是 BF16，op 为 `MatMul`。
- 结果：`Could not find an implementation for MatMul(13) node`。
- 结论：ORT CPU 没有 BF16 MatMul kernel；Qwen4 的专家/投影计算必须按选中行
  `Gather` 后 `Cast` 到 FLOAT，或由已声明的 C++ CPU 自定义算子承担。不能把整表
  initializer Cast 成 FP32（会突破 200 GB 预算）。

## T01 影响

1. `OnnxRuntimeModelRunner` 的 Qwen4 entry 必须把 BF16 外置权重保留到
   `Gather`/专家选择边界，之后才 Cast；图级全 Cast 不可接受。
2. 这也给出 T01 的首个失败边界：若某个 entry 出现 BF16 MatMul，应停在 session
   初始化/首算子，而不是改用另一 backend。
3. 仍需用同一 ORT 1.26 C++ 接口验证 Qwen4 的 QSA、Gated DeltaNet 自定义算子、
   Qwen4 PLE 的 128 shard 合并和外部文件数限制；本探针不覆盖这些。

相同断言已移入维护中的 native test target：
`tests/unit-tests/onnx-source.t.cpp::ExternalBf16RowsRequireCastBeforeCpuMatMul`，
由 `build/onnx-source --run_test='*/ExternalBf16RowsRequireCastBeforeCpuMatMul'` 覆盖。
临时探针模型不提交为产品输入。
