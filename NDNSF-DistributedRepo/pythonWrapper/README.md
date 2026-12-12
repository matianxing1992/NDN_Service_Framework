# py-repoclient

`py_repoclient` is a thin pybind projection of the C++ Repo API. C++ owns artifact
validation, local storage, Persistent operations, receipts, availability, and
error results. Python converts paths and retains the native `ServiceUser` owner.

## Build and install

From the repository root, install the editable wrapper after its native
dependencies and `ndnsf` extension have been built. Host builds pin the
installed NDNSF libraries by digest before setuptools compiles the binding:

```bash
export NDNSF_LIBRARY_DIR=/usr/local/lib
export NDNSF_GLOBAL_NATIVE_DIGESTS="$(python3 -c 'import hashlib,json; names=("libndn-service-framework.so","libndnsf-distributed-inference.so"); print(json.dumps({n:hashlib.sha256(open("/usr/local/lib/"+n,"rb").read()).hexdigest() for n in names}, sort_keys=True))')"
python3 -m pip install -e NDNSF-DistributedRepo/pythonWrapper
```

The extension links the C++ `ArtifactRepositoryApi`; it does not install a
Python filesystem backend or Repo service handler.

## In-App API

```python
import hashlib
from pathlib import Path

from py_repoclient import ArtifactReference, ArtifactRepositoryApi

source = Path("model.onnx")
payload = source.read_bytes()
digest = hashlib.sha256(payload).hexdigest()
reference = ArtifactReference(
    "/models/example",
    digest,
    len(payload),
    f"/example/publisher/NDNSF/ARTIFACT/{digest}/root",
    "/example/publisher",
    "policy-epoch-1",
)

api = ArtifactRepositoryApi.make_in_app(
    durable_root="/var/lib/ndnsf-artifacts",
    owner_id="/example/application",
)
published = api.publish_file(source, reference)
api.fetch_file(reference, Path("cache/model.onnx"))
receipt = published.receipt
handle = published.handle
```

`ArtifactReference`, `ArtifactHandle`, receipts, operation status, capability
requirements, selected targets, and result values are native C++ types. Their
JSON methods use the same strict codecs as C++.

## Persistent client lifetime

Construct the framework `ServiceUser` over an application-owned `Face` whose
event loop is already running on another thread. Calls release the Python GIL
while waiting. The native Repo API retains its `NativeServiceUser` owner for its
full lifetime. Stop and join the Face loop before releasing the service user;
destroy the Repo API first.

```python
api = ArtifactRepositoryApi.make_persistent(
    service_user,
    ack_timeout_ms=1000,
    timeout_ms=30000,
)
```

The standalone Persistent server is the C++ `DistributedRepoServer`. Python
does not register Repo handlers or own a network backend.

The former Python `RepoClient` wrapper has been removed. Call
`ArtifactRepositoryApi.make_persistent` directly with the versioned
`service_prefix`, default ACK timeout of 1000 ms and request timeout of
30000 ms. Pass an explicit `SelectedRepoSet` to publish a file. Keep the
returned `ArtifactHandle` for retrieval.
