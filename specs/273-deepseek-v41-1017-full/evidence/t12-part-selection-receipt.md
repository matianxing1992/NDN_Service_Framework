# Spec 273 · T12 第一切片回执：assignment 范围的 part/object 选择

> 分支 `spec273`。实现 C11/C12 的“只读自己 part”选择契约：Requester/Provider 在拿到
> 已认证 V2 object-key index 与 manifest 后，只解析被选中 part 的对象；未选中 part 的对象
> 永不出现在结果中；part 摘要与 manifest 不一致时 fail-closed。
> 尚未接入 `NativeRequestPlanner`/`NativeProviderHandler` 的真实选择流程（T12 后续）。

## 1. 改动

| 文件 | 变更 |
| --- | --- |
| `model-object-keys.hpp/.cpp` | 新增 `NativeModelObjectPartSelection` + `nativeSelectModelObjectPartsForAssignment(indexV2, manifest, selectedPartIds)`：先校验 manifest 与 V2 index；selected 为空 / 未声明 part / pinned digest 与 manifest 不一致 / object 绑定摘要不一致 / 选中 part 无对象 均抛错；只返回选中 part 的对象名与其 pinned root digest |
| `tests/unit-tests/spec273-multi-publication.t.cpp` | 新增 1 用例（20 用例/127 断言总量） |

## 2. 实测

| 命令 | 结果 |
| --- | --- |
| `waf build --targets=ndnsf-distributed-inference,spec273-multi-publication` | exit 0 |
| `./build/spec273-multi-publication` | **20/20 cases、127/127 assertions PASS** |

覆盖：只选 part1 时仅返回 part1 对象（part2 对象不出现）且 digest 表仅含 part1；同时选 1+2 返回两者；
空选择、未声明 part3、pinned digest 不符、object 绑定 digest 不符均拒绝。

## 3. 边界（未完成）

- 尚未接入 Requester 的 selection→object-key 请求与 Provider 的 lease/解密路径（T12 后续）；
- 未验证跨 part 的 AAD/密钥越界与未选 part 的实际网络读取（需真实 Repo，T11/T13）；
- 未与 `NativeRequestPlanner`/`NativeProviderHandler` 的 assignment 结构打通。

## 4. 回归（实跑）

`spec272-deepseek-catalog` 211/211、execution 1769/1769、stored-model 3629/3629、whole-region 2447/2447、
split 16/155；spec273 全部目标通过（multi-publication 127、parallel-facts 45、resource 32、parallel-catalog 25、
publication-transport 16、tp-slices 246、host-module 43、carried-state 46、kernel-abi 69、engram 44）。

## 5. 第二切片：assignment（角色）范围的选择（2026-11-30）

**新增**：`nativeSelectModelObjectPartsForRoles(indexV2, manifest, roles)`——调用方只给出被授予的
sealed roles，由 manifest 的 `covers` 解析对应 part，再由 object-key index 解析对象集合，复用已有
assignment 选择；空 role/重复 role/角色无 part 均 fail-closed。

**实测**：`spec273-multi-publication` **23/23 cases、149/149 assertions PASS**——stage0 只得到 part1 对象与
其 pinned digest；stage0+stage1 得到两个 part 的对象；空 role、未知 role（`ROLE_HAS_NO_PART`）、
重复 role 均拒绝。

**仍缺**：该选择尚未接入 `NativeRequestPlanner`/`NativeProviderHandler` 的真实 assignment→lease 流程；
未做真实 Repo 上的越界/AAD/未选 part 读取验证。

## 6. 第三切片：assignment 内对象集合校验（2026-11-30）

**新增**：`nativeValidateModelObjectSelectionForRoles(index, manifest, roles, requestedObjects)`：
sealed plan/assignment 声明的读取对象必须全部属于该 roles 的 manifest parts；任何属于其它 part 的对象
（`MODEL_OBJECT_SELECTION_FOREIGN_OBJECT`）、未知对象或重复请求名均拒绝，防止角色扩大自身读集。

**实测**：`spec273-multi-publication` **26/26 cases、170/170 assertions PASS**——stage0 请求自己的对象通过；
请求 part2 对象/未知对象/重复对象拒绝。

**仍缺**：该校验尚未接入 `NativeRequestPlanner`/`NativeProviderHandler` 的实际 assignment→lease；
真实 Repo 上的越界/AAD/未选 part 读取也未验证。

## 7. 第四切片：Provider object-key lease 绑定 assignment（2026-11-30）

**新增**：`NativeStoredModelObjectKeyLease::bindAssignment(indexV2, manifest, roles)`：
- Provider 在安装 lease 前绑定 sealed assignment；之后 `add()` 只接受该 roles 的 manifest parts 内对象，
  其它对象报 `MODEL_OBJECT_LEASE_FOREIGN_OBJECT`；
- 重复绑定或 finalize 后绑定报 `MODEL_OBJECT_LEASE_ASSIGNMENT_BOUND`/`MODEL_OBJECT_LEASE_FINALIZED`；
- 未绑定时保持旧单发布行为（向后兼容）。

**实测**：`spec273-multi-publication` **27/27 cases、174/174 assertions PASS**——stage0 lease 只接受
part1 对象、part2 对象被拒、绑定后 finalize/查询正常、重复/终态后绑定拒绝。

**仍缺**：RequestPlanner→Provider 实际调用链接线、真实 Repo 上的越界/AAD/未选 part 读取。

## 8. 第五切片：选中对象到 V2 part 绑定（2026-11-30）

**新增**：`nativeBindSelectedObjectsToParts(indexV2, selectedObjects)`——把 Requester/Provider 选择路径的
V1 对象引用映射到其 V2 weight part 绑定（partId + root digest）；缺绑定、未知对象、空选择、重复名均拒绝，
不假设默认 part。

**实测**：`spec273-multi-publication` **28/28 cases、180/180 assertions PASS**——part1 对象解析出
partId=1/digest=a；未知对象/空/重复选择拒绝。

**仍缺**：该映射尚未接入 Selection/Provider 实际调用链；真实 Repo 读取未验证。
