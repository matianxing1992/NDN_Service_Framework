# Spec 273 · 基线策略（团队通知，2026-11-30）

> 以下是旧 Repo 候选的基线通知。当前 [IQ2_XXS 交付](../spec.md) 使用预置文件物料，
> Repo 默认发布路径、旧基点或吞吐测量均退出当前验收依赖。

## 1. 三条核心信息

1. `Experimental` 已前移到 **`bc42d478`**（含 Spec 271 合并），但**模型发布路径尚未把 271 的 manifest 认证设为默认**：
   从 `Experimental` 切出的分支做保护发布仍走旧的逐包路径（约 8 MB/s）。**不得用该分支的发布耗时/吞吐做结论或验收。**
2. 负责人将把「manifest 认证 + compact INSERT 作为模型发布默认」作为**单独提交**落在 `Experimental` 之上；
   落地后会给出 commit 哈希。落地前 **`bc42d478` 是唯一基线**；落地后需 rebase 过去再测。
3. 如果分支只需要 Spec 272 的工作、不想带 271 合并，正确基点是 **`a2090369`**（272 tip），不是 `bc42d478`。

## 2. 本分支（`spec273`）的处理

- 当前 `spec273` = `bc42d478` + Spec 273 自己的提交；它**需要** 273 的新工作且以最新 `Experimental` 为基线，
  因此暂保留 `bc42d478` 作为基点。
- 已记录：本分支的 **T06 存储探针（NFS O_DIRECT/页缓存）不是模型发布吞吐**；T10a/T11 的发布
  测试均使用测试替身（内存/磁盘 packet store），不产生“发布速率”结论。全部回执中不得出现
  “本分支发布吞吐 ≈ X MB/s 可作验收”的表述。
- **暂停改动 Repo 发布默认路径**（T10a/T11 的真实发布接线）直到负责人的默认路径提交落地，
  避免 wire/schema 与 `stored-model` 发布默认冲突。可继续：facts v2、资源预算、测试、文档与非发布类实现；
  需要动发布路径时先 rebase 到新基线并单独评审。
- 基线更新后的动作：`git rebase --onto <新提交> bc42d478 spec273`（本分支自己的提交仅 273 工作），
  然后重跑受影响的目标与回执；若发现分支实际只需 272，则按通知改用 `a2090369` 重建。

## 3. 自检命令

```bash
git merge-base --is-ancestor bc42d478 HEAD && echo "含 271" || echo "不含"
# 只保留自己的提交重放到新基线
git rebase --onto <目标基线> <切出时旧基点> <分支>
# 没有自己的提交：直接重切
git switch -c <新分支> <目标基线>
```

## 3.1 2026-11-30 用户补充指令

- **只在本分支（`spec273`）上改**：不再等待/协调负责人落地 manifest-default 提交，也不在 `Experimental`
  上直接改；本分支落地后合并进 `Experimental` 时即继承默认 manifest 路径。
- 合并后（负责人提交 + 本分支合并）才允许以那时的发布路径讨论吞吐；在此之前仍不得用本分支发布耗时下结论。
- 因此暂停发布路径的约束解除：可以继续实现/修改本分支的 Repo/stored-model 发布语义，但避免把
  “旧发布速率”写进任何验收结论；合并前保持 `bc42d478` 基点，合并时一并 rebase/合并。

## 4. 状态

- 基线：`bc42d478`（待负责人给出 manifest-default 提交后 rebase）。
- 本文件在 `specs/`（gitignore），不随代码提交；团队文档同步见
  `Experiments/TigerCluster/docs/portable-deployment.md` 的“基线与发布默认”一节。

## 范围变更（2026-11-30，用户指示）

用户明确：默认 segment manifest 的 Repo 全局默认由**另一台机器**完成；本分支只做实验相关修改。
因此 `spec273` 不再尝试接线 Core writer manifest 全局默认路径，legacy fallback 与现有 transport 决策保持不变；
本分支的 11.86GB 发布/全量实验不使用默认 manifest 结论。
