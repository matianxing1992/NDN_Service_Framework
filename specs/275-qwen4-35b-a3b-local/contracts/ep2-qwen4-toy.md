# Qwen4 EP2 专家与部分量契约

Toy 和 BF16 35B 使用同一专家划分。rank0 拥有全局专家 ID `[0,128)`，rank1 拥有
`[128,256)`。每个局部专家保留完整的 gate、up、down 权重。FULL 和 PP 在各自的层使用
`[0,256)`。35B 每层每 rank 的 `gate_up_proj` 视图为 `[128,1024,2048]`，
`down_proj` 为 `[128,2048,512]`。共享专家、路由器、注意力和 PLE 在 EP2 按 rank 本地执行。

## 层内协议

1. 两个 rank 以同一 token、位置和上一层完整结果生成 FFN 输入。router 在全部 256 个
   logits 上计算全局 top-8 及其归一化权重。保持固定专家 ID、权重和 token 行对应关系。
2. `MOE_EXPERT_PARTIAL` 过滤本地专家，并按专家聚合同批 token。全局专家 ID 到本地物料索引
   为 `globalId - expertBegin`。权重已由角色计划封存，算子从声明的 BF16 范围读取选中的行。
3. 各 rank 独立将本地贡献累加为 FP32 `[T,H]` 并发布 `TENSOR_PARTIAL`。无本地命中时仍发布
   形状相同的全零部分量。发布发生在等待对端前，两边都可以先行。
4. 两边复用 NDNSF-DI `SUM`。用同一计划中的两个 slot 和经过验证的 Data 身份绑定 rank 0、1、
   layer、epoch 和请求谱系，按计划次序求和。然后各 rank 在自己的结果上加一次本地 shared
   expert 输出并执行 HC 残差，得到相同的下一层输入。仅 rank0 执行词表头和采样，既有 feedback
   将已选 token 交给两边。这一步不需要额外的跨 rank shared expert 传输。

例如一个 token 的 top-8 为 `[7,129,3,175,2,9,201,254]`。rank0 计算专家 7、3、2、9，
rank1 计算 129、175、201、254，使用各自原有全局权重。另一 token 的八个专家都在
`[0,128)` 时，rank1 对该行贡献零。若整个 batch 都没有 rank1 命中，rank1 仍发一份有效零部分量。
缺失 rank1 Data 则超时或取消，不能进入下一层或提交本轮会话。

## 当前状态

`MoeExpertPartial`、`MoeExpertPartialBf16` 和原生归约夹具已存在。`qwen4MoeSumChecked`
验证夹具传入的顺序、epoch 等参数，生产链仍须由角色计划与 NDNSF-DI 准入执行真实检查。
一层 `ONNX_SOURCE`/V2 catalog 已将 `MoeExpertPartialBf16Local` 绑定到两个角色闭包和双向 SUM，
原生 entry 提取覆盖了各自的 BF16 权重和本地状态。旧 BF16 入口接收全局专家 initializer，
用于历史夹具对照。安装版两轮传输和状态接续待核验。
以[执行契约](execution.md#当前调用链与改动)和 [T00](../tasks.md#t00--toy-合同与两轮会话)
定义的安装版 MiniNDN 结果作为运行证据。
