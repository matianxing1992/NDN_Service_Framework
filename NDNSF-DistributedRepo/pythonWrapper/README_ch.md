# py-repoclient

Python 通过原生 `ArtifactRepositoryApi` 发布和取回制品。安装步骤见
[英文说明](README.md)，完整发布、选择与读回示例见 [API 参考](../API_REFERENCE_zh.md)。

原有 Python `RepoClient` 包装已移除。调用方准备已获授权、事件循环在另一线程运行的
`ServiceUser`，并显式设置版本化的服务前缀。

```python
from py_repoclient import ArtifactRepositoryApi, PersistentRepoClientConfig

config = PersistentRepoClientConfig()
config.service_prefix = "/NDNSF/DistributedRepo/Object/v1"
repo = ArtifactRepositoryApi.make_persistent(user, config)
result = repo.publish_file(source_path, reference, selected, timeout_ms=30000)
repo.fetch_file(result.handle, destination_path, timeout_ms=30000)
```

`selected` 是应用根据认证候选选定的 `SelectedRepoSet`。服务端使用 C++ `DistributedRepoServer`。
