# ndn_service_framework

NDNSF is a generic dynamic service framework over Named Data Networking. This
repository contains the C++ core runtime, Python bindings, a distributed repo
prototype, a distributed inference package, and a UAV application used as an
application-driven validation workload. New applications should use unified
service names and the dynamic user/provider/controller APIs. The old generated
service/stub path is no longer the supported development direction.

Current major components:

```text
ndn-service-framework/        C++ core runtime and generic dynamic API
pythonWrapper/                Python business-logic API and process orchestration
NDNSF-DistributedRepo/        Distributed repo prototype and Python binding
NDNSF-DistributedInference/   Higher-level distributed inference package
NDNSF-UAV-APP/                UAV network application over NDNSF
examples/                     C++ and Python smoke/regression examples
Experiments/                  MiniNDN and experiment harnesses
RELEASE/                      Local release packaging artifacts and manuals
```

The framework contribution is the service runtime itself: provider discovery,
permission distribution, NAC-ABE-backed message protection, one-time token
handshakes, ACK/Selection/Response execution, Targeted invocation for known
providers, trusted local invocation inside one process, ServiceContainer-based
process composition, and a common large-data reference abstraction. The UAV and
DistributedInference applications are application layers that validate and
stress these framework mechanisms.

### Choosing a C++ invocation

Use `RequestService` for independent work. A single request can select
several providers. If B needs A's output, the set {A, B} alone cannot
express which provider should produce it.

* `RequestCollaboration` takes the roles and dependencies up front. Its
  policy may run during ACK collection and again at the final decision.
  Keep it free of side effects.
* `BeginCollaboration` lets a planner choose the roles after seeing the
  offers. On the user's Face thread, submit the assignments computed from
  that closure, including any required lease bindings.

```cpp
// plan already contains the roles, dependencies and original time limits.
plan.setSelectedParticipants(std::move(participants));
user.CommitCollaborationPlan(closure.requestId, closure.digest, std::move(plan));
```

The setter replaces the policy with a snapshot. Core checks every member
against a positive ACK before sending any Selection. A provider may fill
different roles once each. Legacy streaming requires exactly one selected
terminal participant. V3 rejects legacy stream options before publishing
the request. A changed artifact Data name conflicts with an
accepted plan. A successful commit still requires the caller to wait for
the result. If planning is abandoned, call `CancelCollaboration` on the
Face thread to release the request. An asynchronous planner can return
from the closure callback and submit later within the original deadline.

Declare each dependency's producers and consumers in `plan.roles`. A
required dependency needs a selected provider for each endpoint. Leave
`keyScope` empty for a role check alone. When several edges name the
same scope, Core includes the roles on all of them. An explicit
`plan.keyScopes` entry must cover those roles and may grant additional
roles access. Use separate scopes when the recipients differ. With a
preplanned V3 request, supply an external `scopeKeyData.<scope>` reference
for every member or let Core generate the key.

In a V3 handler, `assignment.selectedRoleProviders` lists all providers
per role. Use `assignment.roleProviders` only for roles with one provider.
The roster tells a consumer whose output to expect. The consumer still
has to admit the actual input for this operation before computing.

For installed NDNSF-DI experiments, start with the
[Tiger and SIF guide](Experiments/TigerCluster/README.md) or
[MiniNDN experiment launcher](Experiments/NDNSF_DI_Qwen06B_Native_Minindn.py).
Use the launcher's `--help` for its supported commands. Historical results retain
their recorded candidate and verification scope.
See
[`packaging/ndnsf-di-systemd/README.md`](packaging/ndnsf-di-systemd/README.md)
for the local operator runbook.

## 1. Prerequisites

To keep the stack version-consistent, use the following repositories:

```text
ndn-cxx: https://github.com/matianxing1992/ndn-cxx
NDNSD:   https://github.com/matianxing1992/NDNSD
ndn-svs: https://github.com/matianxing1992/ndn-svs
NAC-ABE: https://github.com/matianxing1992/NAC-ABE
NDNSF:   https://github.com/matianxing1992/NDN_Service_Framework
```

The recommended installer below checks whether the external NDN dependencies
are already installed. If a dependency is missing, it clones the corresponding
repository from the list above, builds it, and installs it before building
NDNSF.

## 2. Installation

The host installer targets Ubuntu 20.04 and 26.04 x86-64 with the system Python.
It checks installed dependencies and builds missing NDN libraries from the
source lock, NFD from a fixed commit, and host SDKs from the SDK lock. Running a
service also needs application-specific configuration:

```bash
sudo -v
./install_ndnsf_stack.sh --python /usr/bin/python3 --jobs 6
nfd-start
nfdc status
```

### Fresh Ubuntu 20.04 host

On a machine that has never run NDNSF, start from a clean clone of this
repository (the branch you want to deploy) and run the installer once:

```bash
# 1. One-time host prerequisites: git, network access to GitHub, sudo.
sudo apt-get update
sudo apt-get install -y git curl ca-certificates

# 2. Clone the branch to deploy (this repository's dependencies are cloned by
#    the installer into ./dependencies from the pinned GitHub sources).
git clone --branch spec233-automatic-model-precision \
  https://github.com/matianxing1992/NDN_Service_Framework.git
cd NDN_Service_Framework

# 3. Run the installer as root (or with passwordless sudo, because it uses
#    non-interactive sudo internally). It installs OS packages, the pinned
#    GCC 10 toolchain, the NDN dependencies, NFD, and NDNSF itself.
sudo ./install_ndnsf_stack.sh --python /usr/bin/python3 --jobs 6

# 4. Start NFD and check the installation.
sudo nfd-start
nfdc status
python3 -c "import ndnsf, py_repoclient, ndnsf_di"  # import smoke test
```

Notes for a fresh host:

- The installer pins GCC 10 (`/usr/bin/gcc-10`, `/usr/bin/g++-10`); on 20.04 it
  installs `gcc-10`/`g++-10` automatically. A host where those packages are
  unavailable stops with `Missing canonical host tool`.
- `sudo -n` is used for privileged steps, so either run the script as root or
  configure `NOPASSWD` sudo for the installing user.
- The dependency source trees are cloned from the pinned GitHub repositories on
  first run (network access to GitHub is required); later runs reuse them.
- Reserve at least 20 GB of free disk for the dependency builds, the NDNSF
  build tree, and the installed stack under `/usr/local`.
- The first run builds ndn-cxx, NFD, NDNSD, ndn-svs, OpenABE, NAC-ABE and NDNSF
  and takes roughly 30-60 minutes on 4+ cores; rerun the same command to
  continue after a transient network or package failure (steps are idempotent).

After bootstrap, reuse two fixed NDNSF build trees: `<checkout>/build` for normal
builds, release candidates and global installation (normally `/usr/local`), and
`<checkout>/build-ASAN-UBSAN` for instrumented diagnostics and tests. Keep their
Waf state, objects, generated headers and linked outputs independent; diagnostic
tests must load instrumented libraries. Global installation accepts only `build/`;
never install the diagnostic tree. Normal runtime and qualification checks use
installed programs, libraries and bindings. Fix configure/`--out` selection rather
than editing Waf caches. Retain incremental caches, remove invalidated outputs as
needed, and do not create per-feature, timestamped or per-retry build copies.
The bootstrap installer's required out-of-checkout scratch is temporary and must
be retired after bootstrap, not retained as another normal build.

It installs the stack in dependency order:

1. Install default build/runtime OS packages needed by the NDNSF stack.
2. Check external dependencies with `pkg-config`.
3. Build and install missing pinned dependencies:
   `ndn-cxx`, `NFD`, `NDNSD`, `ndn-svs`, `OpenABE`, and `NAC-ABE`.
4. Build the NDNSF-owned C++ core, Repo/DI modules, examples, and native tests
   with the repository `waf`; external dependencies build through their own
   upstream entrypoints.
5. Install the NDNSF Python wrapper package, `ndnsf`.
6. Install the NDNSF-DistributedRepo Python binding, `py_repoclient`.
7. Install the NDNSF-DistributedInference Python package.
8. Run a small Python import/API smoke test.

The default OS package set is intended to build and run:

```text
ndn-cxx, NFD, NDNSD, ndn-svs, OpenABE, NAC-ABE, and NDNSF
```

Additional optional package groups can be enabled when needed:

```bash
# Extra packages commonly used by tests and documentation.
./install_ndnsf_stack.sh --with-system-tests-deps

# Extra packages commonly used by MiniNDN/Mininet experiments.
./install_ndnsf_stack.sh --with-minindn-deps

# Extra packages commonly used when building NFD/NLSR from source.
./install_ndnsf_stack.sh --with-nfd-nlsr-deps
```

`apt-get install` is idempotent, so already installed packages are skipped by
the package manager. Use `--no-system-packages` to skip apt entirely. The default
packages include Protobuf and gtkmm, which the current Waf configuration
requires even when optional NFD/NLSR package installation is not requested.
`--jobs N` (or `NDNSF_BUILD_JOBS`) controls build parallelism, defaulting to six.

By default, dependency source trees are reused or cloned under `dependencies/` next to `install_ndnsf_stack.sh`. The directory is created automatically if it does not
exist. Use `--deps-dir` to choose a different source directory:

```bash
./install_ndnsf_stack.sh --deps-dir ./dependencies
```

If the dependencies are already installed and you only want to rebuild NDNSF:

```bash
./install_ndnsf_stack.sh --no-dependencies --no-system-install
```

To force rebuilding all external dependencies from the local source trees or
from freshly cloned repositories:

```bash
sudo ./install_ndnsf_stack.sh --force-dependencies
```

### OpenABE and global dependency closure

NAC-ABE depends on OpenABE. The installer may build OpenABE's private OpenSSL
and Relic sources inside the dependency checkout, but the resulting OpenABE,
NAC-ABE and all other NDNSF host libraries are installed under the canonical
`/usr/local` prefix. The checkout is a build input only; it must not appear in
`LD_LIBRARY_PATH`, RPATH or `pkg-config` results. Missing or ABI-incompatible
dependencies must be installed and verified before configuring NDNSF; do not
work around them with a temporary prefix.

For source-tree development while keeping the host dependency closure intact,
use:

```bash
./install_ndnsf_stack.sh --no-system-install
```

This mode builds C++ only and exits with status 2 to indicate that the complete
stack was not installed; it does not install Python bindings. `--no-configure`
is rejected before any installation because the global closure must be checked
on every build. A dependency check alone is available with
`./install_ndnsf_stack.sh --check-dependencies`.

Useful variants:

```bash
./install_ndnsf_stack.sh --configure --with-examples
./install_ndnsf_stack.sh --configure --with-tests
./install_ndnsf_stack.sh --no-system-install --with-examples
./install_ndnsf_stack.sh --no-dependencies --no-system-install
```

Repository URLs can be overridden if needed:

```bash
NDNCXX_REPO_URL=https://github.com/matianxing1992/ndn-cxx \
NDNSD_REPO_URL=https://github.com/matianxing1992/NDNSD \
NDNSVS_REPO_URL=https://github.com/matianxing1992/ndn-svs \
OPENABE_REPO_URL=https://github.com/zeutro/openabe \
NACABE_REPO_URL=https://github.com/matianxing1992/NAC-ABE \
sudo ./install_ndnsf_stack.sh --force-dependencies
```

Manual C++-only installation is still possible. The unqualified installer is
for a complete stack/dependency refresh; routine source changes should select
one affected target from the already configured build tree:

```bash
scripts/install-global-target.sh --target ndnsf-distributed-inference
```

The target helper reuses the ordinary `build/` tree configured for `/usr/local`.
It checks the installed dependency receipt and Waf cache/RPATH before building
one target, then promotes and verifies it through the owned install stage. It does not install Python
bindings or run the Repo editable-install hook. It does not rebuild ONNX Runtime.
`libonnxruntime.so` is the
external versioned SDK under `/opt/onnxruntime`; it is installed or replaced
only when that SDK itself changes. After replacing it, reconfigure and rebuild
all affected NDNSF consumers only after the canonical SDK provisioning step has
updated the global dependency identity receipt; this helper fails closed until
that receipt matches. The helper never installs Python bindings.

Host builds require the compiler and binutils to come from one explicit
toolchain root (default: `/usr/bin`). This prevents a Linuxbrew `ld`, `ar`, or
related tool earlier in `PATH` from being combined with system GTK/UAV
libraries. For an intentional alternate toolchain, set `CXX` explicitly and
pass its common root with `--toolchain-root`; do not mix roots.

The host C++ toolchain on the current development machine is GCC 10:
`/usr/bin/gcc-10` and `/usr/bin/g++-10`. `install_ndnsf_stack.sh` pins that pair
for the Waf graph and for the CMake-built NAC-ABE dependency, so do not bypass
it with the Ubuntu 20.04 default GCC 9.4. GCC 9.4 raises non-deterministic
internal compiler errors on this tree (`ggc_set_mark, at ggc-page.c:1547` and
`instantiate_decl, at cp/pt.c:24765`) on large translation units and even on
small ndn-cxx/Boost probes, at one job as well as at six. Moving to another
compiler changes artifact identity, so re-baseline any measurement that is
compared across the switch.

All NDNSF C++ libraries, Repo/DI subprojects, examples and native tests are
configured and built through the repository-root `waf`/`wscript` graph, as in
the NDN-CXX projects. NAC-ABE and the other external dependencies remain
owned by their own repositories and build systems; the NDNSF Waf graph only
consumes their installed headers, libraries, and package metadata from the
declared global closure. NDNSF targets must not be compiled by ad-hoc `g++`,
CMake, or a second hand-maintained source list. The
configured Waf tree gives in-tree selectors a target-local RUNPATH before the
installed same-SONAME libraries; `readelf -d`/`ldd` must confirm that the tested
binary loads the just-built NDNSF targets. Installed bindings and production
runtime candidates use the separately declared global/container runtime paths.

On the current development host (6 vCPUs, 9.7 GB RAM) use `./waf build -j4` for
routine native builds: six jobs push this tree into swap (measured 7.0 GB across
six `cc1plus`, 199 MB free, 4.3 GB swap), while four jobs stay at about 4.4 GB
and 1.7 GB swap. The general six-job default applies only to trees whose
individual units fit; see `docs/native-build-parallelism.md`. Keep one build process per Waf tree and do not
stack independent native builds. Observe available memory and `vmstat 1`; if
sustained swap-in/out or desktop stalls appear, let the current invocation
finish or stop safely and use `-j2` for the next invocation. This is a host
policy, not a measured speedup guarantee; other hosts and container builders
must be checked separately.

For a change confined to `NDNSF-DistributedInference/`, reuse the verified Waf
tree and select the affected DI target(s) and focused tests. Do not rebuild
Core, Repo, or UAV targets or create a fresh whole-tree build solely because a
batch identifier changed. Expand the rebuild to transitive consumers only for
shared-header, generated-input, build-configuration, ABI, or dependency changes,
and record the selected boundary in the active Spec evidence.

The `integration-tests` target reuses the complete recursive DI core and adapter
source closure used by the installable DI library. Keep that closure automatic
when adding native translation units; build it explicitly from the verified tree
with `./waf build --targets=integration-tests -j4` when an integration selector
is part of the batch.

If you install manually and also need Python APIs, install the Python packages
after the C++ build:

```bash
python3 -m pip install -e ./pythonWrapper
python3 -m pip install -e ./NDNSF-DistributedRepo/pythonWrapper
python3 -m pip install -e ./NDNSF-DistributedInference
```

### 2.1 MiniNDN quick checks

After an API or script update, run the short MiniNDN/script health suite:

```bash
python3 Experiments/NDNSF_Run_Minindn_Quick_Checks.py
```

The default suite first runs syntax/import sanity for the updated NDNSF, Repo,
DI, and UAV MiniNDN experiment scripts, then calls the no-MiniNDN quick-smoke
branches for the longer legacy experiment launchers. It then covers the Python
HELLO MiniNDN smoke, DistributedRepo single-object MiniNDN quick smoke, DI local
runtime-compatibility contract smoke, DI Qwen GGUF + llama-server local smoke,
DI local YOLO layout smoke, and UAV launcher quick smoke. It intentionally
skips the slower DI native-provider MiniNDN smoke unless requested:

```bash
python3 Experiments/NDNSF_Run_Minindn_Quick_Checks.py --include-di-minindn
```

### 2.2 Runtime doctor and structured profile

For local development, CI, and MiniNDN nodes, use the stdlib-only runtime doctor
to check a complete NDNSF runtime profile before debugging individual logs.

For NDNSF-DI experiments, use the shorter workflow document as the single entry
point:

- [Native MiniNDN experiment launcher](Experiments/NDNSF_DI_Qwen06B_Native_Minindn.py)
- [Tiger deployment and reusable models](Experiments/TigerCluster/README.md)

These entry points use the installed native actors and maintained cluster owner.
Historical profile/NativeTracer campaigns retain their own evidence scope.

For the HELLO/token-bootstrap path:

```bash
python3 tools/ndnsf_runtime.py doctor \
  --profile examples/hello.runtime.json \
  --fix \
  --event-log /tmp/ndnsf-runtime-events.jsonl \
  --write-resolved /tmp/ndnsf-runtime-resolved.json
```

The profile centralizes controller, policy, trust schema, token file,
provider, user, service, and common environment settings. The doctor checks the
resolved files and built example binaries, reports NFD socket status, and emits
machine-readable JSONL events such as `DOCTOR_START`, `TOKEN_FILE_LOADED`,
`TOKEN_FILE_GENERATED`, and `DOCTOR_RESULT`.

When `--fix` is set and the configured bootstrap token file is missing, the
doctor generates it from the policy identities using 8-character tokens. This
matches the ServiceController first-start token generation behavior and gives
tests a single place to inspect the resolved runtime state.

## 3. How-to

### 3.1 Generic dynamic API, preferred for new applications

New applications should use the framework-core generic dynamic API directly.

Provider side:

```cpp
ndn_service_framework::ServiceProvider provider(
  face,
  ndn::Name("/muas/group"),
  providerCert,
  aaCert,
  "examples/trust-any.conf");

provider.addHandler<ObjectDetectionRequest, ObjectDetectionResponse>(
  ndn::Name("/ObjectDetection/YOLOv8"),
  [](const ndn::Name& requesterIdentity,
     const ObjectDetectionRequest& request,
     ObjectDetectionResponse& response) {
    // Service logic starts here.
    response.set_label("person");
  });
```

User side:

```cpp
ndn_service_framework::ServiceUser user(
  face,
  ndn::Name("/muas/group"),
  userCert,
  aaCert,
  "examples/trust-any.conf");

ObjectDetectionRequest request;
request.set_image("frame-bytes");

user.RequestService<ObjectDetectionRequest, ObjectDetectionResponse>(
  ndn::Name("/ObjectDetection/YOLOv8"),
  request,
  300, // ACK collection window in milliseconds.
  ndn_service_framework::strategy::FirstResponding,
  1000, // Overall response timeout in milliseconds.
  [](const ObjectDetectionResponse& response) {
    // Handle typed response.
  },
  [](const ndn::Name& requestId) {
    // Handle timeout.
  });
```

For new C++ application code, keep the public API surface small:

```text
Provider normal service:       addHandler<RequestT, ResponseT>(serviceName, handler)
Provider known-target service: addTargetedService(serviceName, handler)
User normal service:           RequestService<RequestT, ResponseT>(serviceName, request, ackMs, policy, timeoutMs, onResponse, onTimeout)
User known-target service:     RequestServiceTargeted<RequestT, ResponseT>(provider, serviceName, request, onResponse, onTimeout, timeoutMs)
Same-process helper:           ServiceContainer::addLocalService<RequestT, ResponseT>(serviceName, handler)
```

Lower-level overloads that accept raw `RequestMessage`, legacy integer strategy
values, or explicit provider lists remain available for framework internals,
tests, and compatibility. They are not the recommended starting point for new
applications.

For known-provider low-latency commands, such as UAV flight-control/MAVLink
execution, use targeted invocation. Targeted invocation still uses NDNSF
`RequestMessage`/`ResponseMessage`, signing, permission checks, one-time token
checks, and replay protection. It skips the normal ACK/Selection phase only
after a token batch has been bootstrapped for that provider/service:

```cpp
provider.addTargetedService(
  ndn::Name("/UAV/MAVLink/Execute"),
  handler);

user.RequestServiceTargeted<MavlinkCommand, MavlinkResult>(
  ndn::Name("/example/uav/drone/A"),
  ndn::Name("/UAV/MAVLink/Execute"),
  command,
  onResponse,
  onTimeout,
  timeoutMs);
```

Known-provider low-latency calls use only the `Targeted` API names. The old
Direct API names are intentionally not kept as compatibility aliases.

Security model for Targeted invocation:

```text
First call or token refill:
  TargetedBootstrapRequest -> ACK -> SELECTION -> RESPONSE
  The provider response includes a batch of future one-time token pairs.

Fast path while cached token pairs remain:
  REQUEST -> RESPONSE
  The request carries one unused ProviderToken.
  The response echoes the paired UserToken.
  The provider consumes the ProviderToken before executing the handler.
```

This keeps known-provider commands low-latency without losing provider
authorization or replay resistance. When the cached token pool is exhausted,
the next `RequestServiceTargeted(...)` call automatically uses the bootstrap
flow again.

### Request-scoped confidentiality

For a runtime configured with a Controller and an installed, signed
`ControllerVersion`, ordinary V2 requests use request-scoped confidentiality by
default. NAC-ABE protects only the discovery descriptor before Provider
selection. After selection, the User publishes an exact-name Input Data packet
and the Provider returns inline or segmented Response Data encrypted with fresh
request keys and bound to the requesting User, selected Provider, request,
attempt, and ControllerVersion. A request-scoped Targeted call uses the bounded
bootstrap/ACK/Selection path so it has a recipient-bound key envelope; the
token-only Targeted fast path is retained for non-request-scoped compatibility
traffic. The old service-wide response-key carrier and its temporary
`NDNSF_REQUEST_SCOPED_COMPATIBILITY` rollback switch were removed after the
cross-user confidentiality and ControllerVersion-revocation MiniNDN gates
passed (Spec179 T012); the request-scoped path is the only V2 protected
invocation mode on a configured Controller runtime, and a stale
`NDNSF_REQUEST_SCOPED_COMPATIBILITY=1` environment variable is ignored.
A large response without request-scoped invocation state now fails closed with
a typed error instead of falling back to the removed service-wide carrier.

### Choosing the transfer API

NDNSF separates continuous publication from exact-name object transfer:

- Use the **LiveStream API** (`ServiceProvider::createLiveStream` and
  `ServiceUser::openLiveStream`) for video, telemetry, logs, and other live or
  near-live sequences. The application reserves meaningful immutable Data
  names ahead of production; signed sequential Mapping Data lets Core resolve
  an internal cursor and keep bounded future exact-name Interests outstanding.
  Payload Content stays opaque, is never wrapped as a nested Data packet, and
  optional one-loss XOR recovery operates over those opaque bytes.
- Use the **large-data / segmented object path** for large files, model
  artifacts, catalog snapshots, exported recording files, and DI tensor bundles. These
  objects already have exact NDN names, so they should be published with the
  large-data helper or `CollaborationContext::publishLargeNamed(...)` and
  fetched with `fetchLarge(...)` / SegmentFetcher-style retrieval.

The decision rule is:

```text
ongoing sequence with freshness/ordering/buffer state -> stream substrate
known object name with complete-object retrieval        -> large-data path
```

For example, live UAV video and its durable packet history use the same
canonical LiveStream Data: the application retains the exact signed wires and
publishes a manifest/catalog for historical replay through the normal stream
consumer. A separately exported complete MP4 is large data. Live telemetry
updates are a stream, while a telemetry log file
or mission snapshot is large data. A DI activation tensor with a planned
dependency name is large data, while a future token-by-token generation feed
would be a stream.

In short: a stream is an ongoing sequence; a large object is fetched by its
exact name. StreamChunk is not a generic replacement for SegmentFetcher-style
large-object retrieval.

Minimal lifecycle:

```cpp
auto publisher = provider.createLiveStream(definition);
auto reservation = publisher->reserveAhead(semanticDataName);
publisher->publish(reservation, opaqueBytes);
auto descriptor = publisher->activate(readiness);

auto consumer = user.openLiveStream(descriptor, options);
consumer->start();
// onItem receives Provider-validated semantic-name opaque bytes.
consumer->stop();
```

Encryption remains application-owned: encrypt before `publish`, then decrypt
and admit inside `onItem`. Core sees no key or plaintext. `Latest` and
`Beginning` starts, status/stop, bounded retries, prefetch-policy rollback, and
optional FEC are part of the shared C++/Python API. See
[`docs/streaming-substrate.md`](docs/streaming-substrate.md).

The matched 30-cell MiniNDN campaign kept `mapped-pressure` as the default.
Future-on lowered 5% median p95 live lag, but increased timeout/Nack load by
137.5% and Mapping Interest share to 98.85%; it therefore remains an explicit
experimental option rather than a claimed optimization.

Spec 123 repairs the exact-name future pipeline exposed by the negative Spec
122 media result. Core measures Interest-to-Data DRD directly, refills the
network pipeline before bounded APP processing, makes Chasing/Adjusting windows
control actual cursor issuance, and translates one segmented sample into a
complete-group reserve. UAV keeps the original 3600-byte, 12-source plus
one-repair workload and uses 32-name Mapping blocks. In the accepted 60-second
MiniNDN UAV run, 1830 frames decoded, Provider future Interests hit 7153/7153,
and capture-to-decode p50/p95/p99 was 142.654/205.946/269.402 ms.
`legacy-pipe` remains the default until a broader paired promotion matrix is
requested; physical scan-out is still not claimed.

For payloads that exceed the inline/single-segment threshold, NDNSF uses one
common large-data reference abstraction. Small request and response payloads
remain inline in `RequestMessage.payload` and `ResponseMessage.payload`.
Large request inputs should be prepared with the Core large-data helper, which
publishes the bytes as signed segmented NDN Data and puts only a
`LargeDataReference` in the request payload. Large responses are handled
automatically by NDNSF Core: if a successful `ResponseMessage.payload` exceeds
the configured threshold, the provider publishes it as signed segmented NDN
Data and replaces the inline response payload with a `LargeDataReference`.
The user runtime detects that reference, fetches the segments, decrypts and
verifies the object, and then delivers the original response payload to the
same application callback. Application response APIs do not need to change.

Large request and response objects use hybrid message encryption rather than
NAC-ABE encryption over the whole large payload. The payload body is encrypted
with AES-GCM and stored as a segmented `HybridMessageEnvelope`; NAC-ABE is used
only to wrap the small message key when that key is not already cached. Large
requests use the `REQUEST-LARGE` envelope type, while automatic large responses
use `RESPONSE-LARGE` so the large-object key state cannot collide with the
outer control `REQUEST`/`RESPONSE` messages. This preserves normal
service-level authorization while avoiding the high cost of NAC-ABE
`produce/consume` on large catalog snapshots, model artifacts, activations,
recordings, and other large response bodies.

NDNSF providers also keep a short pending-Interest queue for Data served from
their in-memory storage. If an Interest for a predictable Data name arrives
before the corresponding Data has been produced, the provider retains that
Interest until its normal InterestLifetime expires; when matching Data is later
inserted, the provider replies immediately. This is a transport optimization
for large-data references, repo objects, and distributed-inference activation
objects. It does not change the Request/ACK/Selection/Response protocol, Data
names, signatures, encryption, or application callbacks.

Generic exact-name large-data retrieval uses one shared 30-second request
budget by default (`NDNSF_REQUEST_LARGE_FETCH_TIMEOUT_MS`). The budget covers
the segmented transport attempt, the legacy NAC-ABE fallback, and message-key
decryption; a missing object therefore cannot consume one full timeout for
each path. Lower this value for bounded negative tests or raise it explicitly
for a deployment with a longer cold transfer.

Provider collaboration large-data fetches default to a 30-second Interest
lifetime (`NDNSF_COLLAB_LARGE_INTEREST_LIFETIME_MS`). This is intentionally
longer than a normal low-latency command timeout because distributed-inference
roles may prefetch a deterministic activation name before the upstream role has
finished publishing the segments. Experiments can still lower or raise this
value explicitly with the environment variable.
For static planned objects, exact segment fetch uses a shorter per-segment
Interest lifetime (`NDNSF_COLLAB_LARGE_EXACT_SEGMENT_INTEREST_LIFETIME_MS`,
default `5000`) and a bounded exact segment window
(`NDNSF_COLLAB_LARGE_EXACT_SEGMENT_WINDOW`, default `64`). The total fetch can
still run up to the collaboration timeout, but individual missing segments are
retried quickly enough for large activation objects.
Set `NDNSF_COLLAB_LARGE_FETCH_INIT_CWND` to tune the initial SegmentFetcher
pipeline window for collaboration large-data fetches; the default is `8`.
Set `NDNSF_COLLAB_LARGE_FETCH_TIMING=1` to emit Core-level SegmentFetcher
timing lines for these collaboration large-data fetches. The DI MiniNDN
regression parses those lines into `collab-large-fetch-stats.json` so the
application-level dependency wait can be compared with native segmented fetch
time.

The default automatic response threshold is 6000 bytes and can be changed or
disabled with environment variables:

Automatic response references default to a 6000-byte threshold, which keeps the
inline control response below the normal single-segment payload size. Request
helpers can choose a stricter threshold for known large inputs. The response
threshold can be adjusted or disabled with:

```bash
NDNSF_RESPONSE_LARGE_DATA_THRESHOLD=4096 ./your-app
NDNSF_DISABLE_RESPONSE_LARGE_DATA_REFERENCE=1 ./your-app
```

User-side resolution of automatic large response references uses the same
segmented-fetch discipline. `NDNSF_RESPONSE_LARGE_INTEREST_LIFETIME_MS`
controls the Interest lifetime. For request-scoped results, the signed manifest
fetcher uses a fixed window of 16 segments for up to 128 source segments
and 64 for larger results. The request-scoped SegmentFetcher path uses 8. Set
`NDNSF_RESPONSE_LARGE_FETCH_INIT_CWND` to override either window (1 to 256).
On high-delay links, measure throughput and receiver drops before increasing
the window. `NDNSF_RESPONSE_LARGE_FETCH_TIMING=1` emits timing logs.

For trusted composition inside one process, NDNSF also provides
`LocalServiceRegistry`. This is not a network invocation mode and is not
visible to remote callers. A service becomes local-callable only when the
container explicitly registers it in the local registry; otherwise local calls
fail closed. Local invocation bypasses NDNSF signing, NAC-ABE, permission
fetching, SVS publication, and token/replay checks, so it should only be used
inside one trusted process or service container:

```cpp
ndn_service_framework::LocalServiceRegistry localRegistry;

localRegistry.registerLocalService<TelemetryRequest, TelemetryStatus>(
  ndn::Name("/UAV/Telemetry/GetStatus"),
  telemetryHandler);

auto result = localRegistry.localInvoke<TelemetryRequest, TelemetryStatus>(
  ndn::Name("/UAV/Telemetry/GetStatus"),
  request);

auto future = localRegistry.localInvokeAsync<TelemetryRequest, TelemetryStatus>(
  ndn::Name("/UAV/Telemetry/GetStatus"),
  request);
```

Use normal `RequestService(...)` or `RequestServiceTargeted(...)` for any
cross-process, cross-node, or untrusted caller. Local invocation does not add
`/NDNSF/LOCAL/...` names and cannot be requested by a remote node.

For larger service-oriented applications, NDNSF core also provides
`ServiceContainer` as an in-process runtime composition and lifecycle boundary.
It does not replace `ServiceController`, `ServiceUser`, `ServiceProvider`, or
`LocalServiceRegistry`; it owns or references them so an application can manage
multiple roles under one process-level configuration. A container may hold any
combination of controller, user, provider, and local helper roles. It does not
require every process to run every role. This is useful for applications such as
UAV-APP and DistributedInference, where one process may act as a user, a
provider, a local helper host, and sometimes an embedded controller runtime at
the same time.

`ServiceContainer` is responsible for:

```text
managing multiple ServiceController, ServiceUser, ServiceProvider, helper, and
local-only modules inside one process;
providing a shared process-level runtime configuration;
coordinating lifecycle start/stop hooks for application-owned modules;
exposing LocalServiceRegistry for trusted same-process composition;
keeping remote, Targeted, and local service registration in one application
boundary;
providing a standard structure for complex NDNSF applications.
```

`ServiceContainer` is not responsible for:

```text
changing the Request/ACK/Selection/Response wire protocol;
letting a remote caller select a container-local mode;
bypassing remote permissions, signatures, NAC-ABE, UserToken, ProviderToken, or
replay protection;
embedding application-specific state models into NDNSF core.
```

Container registration is intentionally conservative. Applications should
register users, providers, local services, and lifecycle hooks before calling
`start()`. After `start()`, role and hook registration is rejected so the
process-level service boundary does not change while requests are in flight.
`start()` is idempotent; if a start hook throws, hooks that already started are
stopped in reverse order and the container remains stopped. `stop()` is also
idempotent and runs stop hooks in reverse order.

For container-owned local helpers, prefer `container.addLocalService(...)` over
calling `container.localRegistry().registerLocalService(...)` directly. The
registry accessor remains available as a low-level escape hatch and for local
invocation, but `addLocalService(...)` applies the same lifecycle boundary as
role and hook registration. Re-registering the same local service name before
`start()` follows `LocalServiceRegistry` semantics and replaces the previous
handler. After `stop()`, the application may adjust roles, local services, and
lifecycle hooks before starting the container again.

The service invocation APIs remain unchanged:

```cpp
ndn_service_framework::ServiceContainer container({
  ndn::Name("/example/app/container"),
  ndn::Name("/example/group"),
  ndn::Name("/example/controller"),
  "examples/trust-any.conf"
});

container.addUser("operator", user);
container.addProvider("drone-services", provider);
container.addController("controller", controller);

container.provider("drone-services").addHandler<RequestT, ResponseT>(
  serviceName, handler);

container.user("operator").RequestService<RequestT, ResponseT>(
  providers, serviceName, request, onResponse, onTimeout, timeoutMs, strategy);

container.addLocalService<LocalRequest, LocalResponse>(
  localServiceName, localHandler);

container.addLifecycleHook("repo-helper", {
  [] { /* start application helper */ },
  [] { /* stop application helper */ }
});

container.start();
container.stop();
```

In short, `ServiceController` is the network-facing authority/policy role,
`ServiceProvider` is the network-facing provider role, `ServiceUser` is the
network-facing caller role, and `ServiceContainer` is the trusted process-local
runtime that composes and manages those roles.

`RequestT` and `ResponseT` only need protobuf-like methods:

```cpp
bool SerializeToString(std::string* out) const;
bool ParseFromArray(const void* data, size_t size);
```

Application handler callbacks can be moved off the Face/event-loop thread:

```cpp
provider.setHandlerThreads(2);
user.setHandlerThreads(1);
```

The default is `0`, which preserves inline callback execution. With
`handlerThreads > 0`, provider ACK/admission callbacks, provider selected
request execution callbacks, and user response callbacks run on bounded worker
queues. Face, IMS, SVS, NAC-ABE consume/produce publication steps, token checks,
and framework state maps stay on the Face event loop. If `handlerThreads > 1`,
application handlers must be thread-safe or externally synchronized.

The HELLO examples expose the same setting:

```bash
./build/examples/App_Provider --handler-threads 2
./build/examples/App_User --handler-threads 1
```

### 3.2 Unified serviceName rule

Use one unified `serviceName` for the complete endpoint path:

```text
/ObjectDetection/YOLOv8
/FlightControl/Takeoff
/LLM/Llama3/Prefill
```

Do not design new code around separate `ServiceName + FunctionName` paths. The split form remains only for legacy compatibility.

### 3.3 V2 naming note

Generic runtime paths use V2 naming helpers with one unified variable-length
`serviceName`. The service name is parsed by position: the trailing `requestId`
is fixed in Request, ACK, Selection, and Response names.
When a user or provider identity appears inside another identity's namespace,
it is encoded as a single URI component so the remaining middle components are
unambiguously the service name.

Request:

```text
/<requester>/NDNSF/REQUEST/<serviceName...>/<requestId>
```

Response:

```text
/<provider>/NDNSF/RESPONSE/<requester-uri-component>/<serviceName...>/<requestId>
```

ACK:

```text
/<provider>/NDNSF/ACK/<requester-uri-component>/<serviceName...>/<requestId>
```

Selection:

```text
/<requester>/NDNSF/SELECTION/<serviceName...>/<requestId>
```

New V2 selection messages use this one unified name shape for both single-provider
and multi-provider selections. The selected provider set is carried in the
`ServiceSelectionMessage` payload as provider entries. Each entry is bound to one
provider identity and contains a provider-bound token proof plus any
provider-specific assignment payload. A provider decrypts the service-level
selection payload, executes only if it finds its own entry, and rejects the
message otherwise. Older provider-specific selection names of the form
`.../SELECTION/<provider-uri-component>/<service>/<requestId>` remain parseable
only as compatibility input for existing regressions and deployments.

### 3.4 Permission model

Permissions are fetched directly from `ServiceController`.

Permission Interest names:

```text
/<controller>/NDNSF/PERMISSIONS/USER/<targetIdentity...>
/<controller>/NDNSF/PERMISSIONS/PROVIDER/<targetIdentity...>
```

Permission discovery Interests are normally unsigned. `ServiceController` parses the target identity from the Interest name, builds a `PermissionResponse` for that target, encrypts it to the target identity certificate, signs the returned Data with the controller identity, and puts the Data. A different identity may fetch another target's encrypted PermissionResponse but cannot decrypt it. User and provider runtimes reject plaintext `PermissionResponse` Data on this path. `PermissionResponse` describes allowed user/provider/service mappings; its legacy token field is deprecated and empty.

The controller does not issue service invocation tokens. Service invocation uses per-request `UserToken` values generated by `ServiceUser` and per-ACK `ProviderToken` values generated by `ServiceProvider`. NAC-ABE attributes enforce group-level access, while the one-time tokens bind ACK, selection, and response messages to a specific request.

This PermissionResponse encryption is not NAC-ABE.

For request-scoped V2 invocations, NAC-ABE is limited to service-level
discovery authorization. Request input and results use the per-invocation
AES-GCM keys described above. The older service-wide response-key carrier was
removed after the migration MiniNDN gate passed; it is not an automatic
fallback, and non-request-scoped large responses fail closed.

Runtime certificate selection separates encryption from signing at startup.
NAC-ABE and PermissionResponse unwrap currently require an RSA-capable identity
certificate, so each user/provider/controller identity must have an RSA
encryption certificate. If the same identity also has an EC/ECDSA certificate,
`ServiceUser`, `ServiceProvider`, and application-local high-frequency Data
publishers cache it as the signing certificate for NDN Data, Interest, and SVS
signing. If no EC signing certificate is installed at startup, that runtime keeps
using the RSA encryption certificate for signing until it is restarted. Existing
constructors perform this compatible selection automatically; explicit
constructors are also available when a deployment wants to pass `encryptionCert`
and `signingCert` separately. The ServiceController/AA path remains RSA-bound
for NAC-ABE public-parameter and DKEY compatibility unless it is separately
validated.

### 3.5 Certificate publishing in distributed deployments

NDN certificates are named Data packets. In a distributed deployment, user,
provider, controller, and AA certificates must be reachable by their certificate
names through routing/FIB, just like service Data. Remote validators, NAC-ABE
authorities, and controllers may fetch these certificates during DKEY,
permission, and bootstrap flows.

NDNSF deployments should use an application root identity as the trust anchor.
Prefer making this root identity the application namespace itself, such as
`/example/hello`, `/example/uav`, or `/example/repo`, rather than adding a
non-parent suffix such as `/root`.
Each node first creates its own identity key, then obtains an NDN certificate
for that key signed by the application root. The node keeps the private key for
its own identity, installs the root certificate as the local trust anchor, and
serves its root-signed certificate by name. The historical MiniNDN performance
fixture distributes example keychains. The [LP experiment mode](#standalone-lp-in-minindn)
uses a separate key store per actor and pins the Controller as issuer.

The framework provides `ndn_service_framework::CertificatePublisher` for this:

```cpp
ndn_service_framework::CertificatePublisher certPublisher(
  face,
  keyChain,
  providerCert.getName());
```

It locates the certificate in the local KeyChain. By default it also serves the
default certificates for the other keys under the same identity, such as an RSA
encryption certificate plus an EC/ECDSA signing certificate. It registers each
served certificate's `.../KEY/<key-id>` prefix and returns only the certificate
whose Data name matches the incoming Interest. The HELLO examples enable this by
default and accept `--no-serve-certificates` for deployments that already serve
certificates through another mechanism.

Manual certificate bootstrap with physical access:

When the operator has physical access to every machine, NDNCERT is optional.
The safest manual flow is to let each node generate its own private key locally;
only the certificate request leaves the node. The CA/root machine signs that
request and returns a public certificate.

On the CA/root machine:

```bash
ndnsec key-gen -t r /ndn/ndnsf/demo > root.cert
ndnsec cert-install -f root.cert
```

On one node, for example drone A:

```bash
ndnsec key-gen -n -t r /ndn/ndnsf/demo/drone/A > drone-A.req
```

Copy `drone-A.req` to the CA/root machine and sign it:

```bash
ndnsec cert-gen -s /ndn/ndnsf/demo -i ROOT drone-A.req > drone-A.cert
```

Copy `root.cert` and `drone-A.cert` back to drone A and install them:

```bash
ndnsec cert-install -f root.cert
ndnsec cert-install -f drone-A.cert
ndnsec-ls-identity -c
```

Do not export/import a safebag in this flow; the node private key never leaves
the node. Use safebags only when a deployment intentionally generates keys on
one machine and transfers private keys to another machine.

### Provisioning an NDN identity

The default SDK uses the identities, public certificates and trust schema
you supply. It does not install or start an issuer. You can use an existing
provisioning system or LP Bootstrap. MiniMUAS Live handles provisioning
during deployment. A certificate establishes an identity. Service access
still requires a Controller policy grant.

For independent LP provisioning, install LP Bootstrap on the authority and
device, set their private KeyChain locations, and follow the LP Bootstrap
README for the `serve` and `join` commands. Keep the authority certificate
as the trust anchor. Supply verified public recipient certificates to the
Controller before starting the application. Do not copy any private key.

### Standalone LP in MiniNDN

Use a dedicated MiniNDN host. Install LP Bootstrap 1.x separately and use an
installed NDNSF build configured with `--with-tests --with-examples
--install-experiment-fixtures`. The normal SDK needs no LP build option.
Run from the NDNSF root. The examples assume `/usr/local`. For other prefixes
pass `NDNSF_PREFIX` and the absolute `LP_BOOTSTRAP` executable through
`sudo env` and make both installations' libraries available to the loader.

```bash
sudo python3 Experiments/NDNSF_Run_Minindn_Quick_Checks.py --case ndnsf-lp-hello
```

After NFD routes are ready, the runner starts a temporary LP authority on the
Controller node. Each actor generates its own key in its own PIB/TPM, even
when roles share a host. The runner passes each setup secret through standard
input. LP exchanges packets over NDN, verifies the issued certificates and
installs public recipients before the application starts. The authority exits
before the NDNSF Controller grants permissions. MiniNDN shares the host
filesystem, so this tests routing and enrollment, not hardware isolation.

The quick check expects two HELLO replies across a User restart and prints
`LP_BOOTSTRAP_MININDN_OK`. For a full network restart, run the next command
twice. Use a new private directory outside the checkout and result tree.

```bash
sudo python3 Experiments/NDNSF_TokenBootstrap_Minindn.py --lp-state /var/lib/ndnsf-hello-lp
```

Expect `enrolled=2 reused=0`, then `enrolled=0 reused=2`. Each run writes a
fresh result directory with `lp-bootstrap.json`. Without `--lp-state`, private
state is temporary. Keep one directory per role and node mapping. A missing
receipt or changed identity must be investigated before reuse. Never upload
the private directory with experiment logs.

```bash
sudo python3 Experiments/NDNSF_NetworkProbeCalibration_Minindn.py \
  --smoke --no-capture --output-dir "results/probe-$(date +%s)"
sudo python3 Experiments/NDNSF_NewAPI_Minindn_Perf.py \
  --bootstrap lp --providers 2 --warmup 0 --duration 3 --interval-ms 500
```

The four-node probe needs the installed `DI_NetworkProbeCalibration`.
`--no-capture` is restricted to functional smoke runs. HELLO and the probe
default to LP. Use `--bootstrap token` only with the compatibility build below.
The performance runner keeps its split ECDSA fixture by default. Its LP mode
uses one RSA certificate per actor and completes enrollment before requests.
Compare only runs with the same signing profile.

### Compatibility with staged enrollment

The following staged examples and the HELLO token regression require a
separate installation configured with `./waf configure --with-lp-bootstrap`.
Add this flag to your normal configuration with the installed
`lp-bootstrap` pkg-config module available. Rebuild consumers in this
profile. The default build rejects explicit enrollment options.


This standalone Linux example is for SDK users. MiniMUAS Live handles these
steps during deployment. Run Controller and device commands on their own hosts.

The compatibility SDK installs `ndn-service-framework/device-pairing.hpp` and
`ndnsf-pair`. Use them before ordinary certificate enrollment when a new
device knows the Controller name but has no authenticated Controller
certificate. Existing pinned deployments can keep their current workflow.

Each endpoint needs its own persistent `NDN_CLIENT_PIB` and `NDN_CLIENT_TPM`,
an NFD route to the Controller, and an RSA identity. Generate an identity
once on its owner with `ndnsec key-gen -t r NAME`. Keep private files in a
directory with mode 0700 and use `umask 077`. Provision one fresh random
256-bit secret per pending device over a trusted channel. The Controller's
owner-only roster has one line per device with the device name, secret
(64 lowercase hex characters), and role separated by whitespace. The role
is a label and does not grant service access.

On the Controller, run the following command and wait for `PAIR_READY`.
Use new output paths. The round accepts up to 64 devices within 45 seconds.

```sh
ndnsf-pair offer /fleet/controller roster issuer.tokens
```

At each device, supply only that device's secret on stdin. The helper checks
the reply against the request, fresh challenges, public key digest and
Controller identity. Keep the authenticated certificate as a local pin.
Never replace an existing pin automatically.

```sh
(
  set -eu
  umask 077
  test ! -e controller.cert || { echo "Existing pin. Use the restart instructions." >&2; exit 1; }
  candidate=$(mktemp ./controller.XXXXXXXX)
  trap 'rm -f "$candidate"' EXIT
  ndnsf-pair discover /fleet/uav1 /fleet/controller device.token <device.secret >"$candidate"
  ln -T "$candidate" controller.cert
)
```

After a successful round, start the normal `App_ServiceController` with
the same identity, the deployment's policy and trust configuration, and
`--bootstrap-token-file issuer.tokens`. Wait for `NDNSF_CONTROLLER_READY`.
Then run on each device with the original local key store.

```sh
export NDNSF_CONTROLLER_CERT_FILE="$PWD/controller.cert"
ndnsf-pair enroll /fleet/uav1 /fleet/controller <device.token >issued.cert
```

Enrollment uses the existing encrypted CERTBOOTSTRAP request, signature
and proof of key possession. The default certificate is updated on success.
On a restart use the same pin and key store with stdin from `/dev/null`
to reuse a valid certificate. Skip offer and discover on restart.

```sh
export NDNSF_CONTROLLER_CERT_FILE="$PWD/controller.cert"
ndnsf-pair enroll /fleet/uav1 /fleet/controller </dev/null
```

Remove temporary secrets and tokens after use and stop the provisioning issuer.
Its tokens
remain usable while loaded. On a failed round discard the temporary outputs
and use fresh secrets. Preserve retained identity keys and verified pins.

C++ clients can call `servePairingChallenges` and `discoverPairingController`
directly. Both block on a dedicated Face. Persist the returned anchor only
after checking local pin policy, then use `ensureControllerSignedCertificate`.
The PAIR exchange does not replace service authorization.

### Legacy ServiceController certificate bootstrap

In the compatibility build, the `ServiceController` can also act
as a built-in certificate signer. This keeps the same security intent as the
manual flow: each user or provider generates its own private key locally, and
only a certificate request is sent to the controller. The controller never sees
requester private keys.

The operator can give the controller a token file:

```text
/example/hello/provider prov045A provider
/example/hello/user user045A user
```

If `--bootstrap-token-file` points to a missing file, the controller creates it
on first startup from the identities in the policy file. Generated tokens are
8-character bootstrap secrets, and the generated file is then reused on later
starts. Existing token files are never regenerated or overwritten.

Each row binds exactly one identity name to one preconfigured bootstrap token. A
user/provider only supplies its normal configured identity plus the token; it
does not pass a second bootstrap name. The controller accepts issuance only when
all of these names match:

```text
CERTBOOTSTRAP Interest name identity
CertificateBootstrapRequest.identity
token-file identity
certificate request identity
```

The token-bearing request is protected before it is sent. The requester signs a
proof over the requested identity, token, certificate request, and nonce using
the private key that corresponds to the certificate request. Then it encrypts
the whole bootstrap request to the controller certificate with an
RSA-wrapped AES-CBC envelope. The controller decrypts the request, verifies the
name-bound token, verifies the requester proof against the public key in the
certificate request, and only then issues a controller-signed certificate.

The identity-token map is a stable controller configuration. Successful
issuance does not rewrite the map, so restarting the controller with the same
token file produces the same mapping. If the file was auto-generated, that
generated file is the stable configuration for later runs. The same running
controller can sign again for the same identity if the requester proves
possession of the requested certificate key. The regression suite checks
auto-generation of missing token files, wrong tokens, wrong names, encrypted
requests with tampered requester proofs, and repeated valid probes against the
same preconfigured token. A tampered proof is rejected with:

```text
NDNSF_CERT_BOOTSTRAP_REFUSED ... reason=request-proof-invalid
```

After a certificate is issued, normal user/provider startup first checks the
local KeyChain for an already installed certificate signed by the controller
identity. If one exists, startup reuses it and skips token bootstrap. This keeps
normal restarts from requiring controller signing again.

This built-in controller signer uses the same `<identity> <token> [role]`
token-file shape as the local NDNCERT token challenge support. That lets a
deployment start with `ServiceController`-integrated signing for simple NDNSF
experiments and later move the same token inventory to a standalone NDNCERT CA
when a full certificate-management service is needed.

Provision the Controller's private keyring before starting the native examples.
See [the Controller setup in examples/README.md](examples/README.md#run-on-one-real-machine).

```bash
./build/examples/App_ServiceController \
  --bootstrap-token-file examples/hello.bootstrap-tokens

./build/examples/App_Provider \
  --bootstrap-token prov045A

./build/examples/App_User \
  --bootstrap-token user045A
```

The full local regression is:

```bash
./examples/run_token_certificate_bootstrap_regression.sh
```

### 3.6 Examples

`/examples/generic-dynamic-user-provider.cpp` is the minimal generic dynamic example. It uses `ServiceProvider::addHandler<RequestT, ResponseT>` and `ServiceUser::RequestService<RequestT, ResponseT>` directly, without generated service users, generated service providers, generated services, or stubs. It uses local/mock request publication so it can demonstrate the request/response flow without requiring real NFD/network.

`/examples/ServiceContainer_LocalHelper.cpp` is the minimal ServiceContainer
composition example. One process owns a user role, a provider role, and a
trusted local helper. The provider's remote service handler invokes the local
helper through `LocalServiceRegistry`, while the user still sees only the normal
remote service invocation. This demonstrates that local helpers are internal
composition tools and do not become externally selectable network services.

Build it with:

```bash
./waf configure --with-examples
./waf build --target=generic-dynamic-user-provider
./waf build --target=service-container-local-helper
```

`/examples/App_ServiceController.cpp`, `/examples/App_Provider.cpp`, and `/examples/App_User.cpp` are the current HELLO regression examples. They use controller-issued permission mappings, dynamic `addService(...)`, `RequestMessage.payload = "HELLO"`, `ResponseMessage.payload = "HELLO"`, `AckDecision` metadata payloads, `UserToken`/`ProviderToken` handshakes, and timeout-driven custom selection over `AckSelectionCandidate`.

Generic runtime metadata helpers are available for applications that need
structured ACK state without adding application-specific concepts to NDNSF
core. `GenericAckMetadata` can carry a `GenericProviderRuntimeHint`, directed
`PeerNetworkMetric` entries, and optional `GenericAdmissionLease` offers.
Admission leases are opt-in and are validated before selected service
execution only for services that enable them. They complement, but do not
replace, the normal UserToken, ProviderToken, NAC-ABE, permission, and replay
checks. Application layers such as NDNSF-DI interpret the service payload; core
helpers remain model-agnostic.

See `/examples/wscript` for how to compile the examples.

### 3.7 How to run examples

Before running examples on multiple machines, install identity certificates as
described in the manual certificate bootstrap section above. Local regression
scripts create their own temporary keychain material automatically.

The current HELLO examples are exercised by the regression scripts below.

```bash
./examples/run_security_regressions.sh
./examples/run_hello_auth_regression.sh
./examples/run_hello_ack_payload_regression.sh
./examples/run_selective_ack_custom_selection_regression.sh
./examples/run_nac_abe_attribute_routing_regression.sh
./examples/run_token_handshake_negative_regression.sh
./examples/run_token_certificate_bootstrap_regression.sh
```

`run_security_regressions.sh` runs the core security regression suite in sequence.

`run_hello_auth_regression.sh` verifies controller-issued user/provider permission mappings, the generic HELLO request/response flow, and `UserToken` propagation through request, ACK, and response.

`run_hello_ack_payload_regression.sh` verifies that providers publish ACK metadata payloads and users collect the payload before receiving the HELLO response.

`run_selective_ack_custom_selection_regression.sh` verifies multi-provider selective ACK, ACK payload metadata, timeout-driven custom selection, Provider C rejection, Provider B selection, and that only Provider B publishes the final response.

`run_nac_abe_attribute_routing_regression.sh` verifies runtime `GetAttributesByName` logs for NAC-ABE routing: REQUEST and SELECTION use `/SERVICE/HELLO`, while ACK and RESPONSE use `/PERMISSION/HELLO`.

`run_token_handshake_negative_regression.sh` verifies rejection of ACKs and responses with wrong `UserToken` values, selection messages with wrong `ProviderToken` values, and replayed ProviderTokens.

`run_token_certificate_bootstrap_regression.sh` verifies encrypted name-bound token certificate bootstrap, auto-generation of a missing token file with 8-character tokens, requester proof validation, wrong token/name rejection, tampered proof rejection with `request-proof-invalid`, repeated valid probes against the same preconfigured identity-token map, and local certificate reuse.

### 3.8 Python wrapper and higher-level application packages

The Python wrapper is a binding to the current C++ runtime, not a separate
framework implementation. It supports ordinary service handlers,
service-independent ACK decisions, application-defined ACK selection,
asynchronous requests, collaboration handlers, collaboration requests,
encrypted large-data publication, standard large-data reference payloads, and
NDN segmented Data helpers. See `pythonWrapper/README.md` for API examples.

`NDNSF-DistributedInference` builds on this wrapper and exposes model-plan and
distributed inference APIs. Its current path supports ONNX chunk policies,
dependency-driven execution, repo-backed or NDN-backed artifacts, activation
exchange through large-data references, and MiniNDN smoke tests. It remains an
application package above NDNSF core; model-specific splitters and planners are
kept there rather than inside the framework core.

The runtime-aware DI planner keeps planning user-side. It creates reusable plan
templates, then selects per-request runtime assignments from provider ACK
metadata, fragment residency, directed provider-to-provider metrics, and
optional admission leases. The workflow entry point is
[the deployment guide](Experiments/TigerCluster/README.md).

After the Spec 084 simplification, users do not share an advisory coordinator.
Each user plans independently from typed provider hints; provider-owned,
fail-closed leases are the only authority for exclusive execution, and a
rejected user performs bounded replanning. Model lifecycle and scheduling stay
in DI, while the generic lease and telemetry facts stay in Core.

`NDNSF-DistributedRepo` is a repository-oriented application layer. It should
store and serve application-published NDN Data segments or references without
redefining NDNSF service security. Repo details are intentionally outside the
core service invocation protocol.

`NDNSF-UAV-APP` is a UAV service application over NDNSF. Cross-node control,
telemetry, video, recording discovery, and mission operations use NDNSF
remote/Targeted services. Same-process helpers may use
`ServiceContainer::localRegistry()` through `container.addLocalService(...)`,
but local helpers are not externally selectable services.

The complete accepted ownership matrix is documented in
`docs/ndnsf-core-app-boundary.md`. New application features should reuse the
typed Core envelopes without moving storage, model, mission, or codec policy
into the framework.

### 3.9 Security-mechanism alignment for these regressions

```text
Permission distribution:
  User fetches /NDNSF/PERMISSIONS/USER/<user>.
  Provider fetches /NDNSF/PERMISSIONS/PROVIDER/<provider>.
  Permission discovery Interests are normally unsigned.
  ServiceController signs the returned Data with the controller identity.
  PermissionResponse payloads are encrypted to the target identity certificate.

NAC-ABE attributes:
  REQUEST and SELECTION use /SERVICE/<service>.
  ACK and RESPONSE use /PERMISSION/<service>.

Authorization:
  User requests carry a one-time UserToken generated by ServiceUser.
  ACKs carry the same UserToken and a one-time ProviderToken generated by ServiceProvider.
  V2 Selection messages carry provider-specific entries. New unified V2
  selections do not expose plaintext ProviderTokens in the shared service-level
  payload; each entry carries a provider-bound ProviderToken proof instead.
  Responses carry the original UserToken.
  Users reject ACK/response UserToken mismatches.
  Providers reject selection ProviderToken mismatches.
  Providers reject replayed ProviderTokens for consumed or new request IDs.
  Targeted fast-path requests carry one unused ProviderToken obtained from a
  prior targeted bootstrap/refill response, and targeted responses echo the
  paired UserToken.
  Targeted services refill token batches through the normal ACK/Selection path.
  Providers must install their own provider permission before serving a service.
  Service authorization is enforced by NAC-ABE attributes, provider permission checks, and token handshake validation.
```

### 3.10 How to log to file
For example, assuming your program is `./app` and you want to log everything, first set the log level in the command line using:

```bash
export NDN_LOG="*=TRACE"
```

Then run:

```bash
./app > filename.log 2>&1
```

The output will be saved in the file `filename.log` in the current directory.
If you're using MiniNDN, the output will be stored under `/tmp/minindn/<nodeName>`.

### 3.11 MiniNDN latency reproduction profile

The low-latency HELLO benchmark uses the dynamic API with one Memphis user, one
UCLA provider, the CSU controller, no adaptive admission control, SVS maximum
suppression set to 1 ms, and performance-mode logging. Hot-path per-message logs
must stay below `INFO`; otherwise request/ACK/selection/response logging can
dominate the benchmark.

For performance runs, keep output intentionally sparse. The code treats
per-request, per-ACK/selection/response, lifecycle, publication, and detailed
diagnostic events as `TRACE` logs. Use `NDN_LOG=ndn_service_framework.*=INFO`
for normal performance measurements, or `DEBUG` when checking startup/state
without hot-path traces. Use `TRACE` only for performance analysis or debugging.
Performance-analysis traces are sampled by default: `--timeline-trace` enables
timeline/lifecycle diagnostics, and `--timeline-trace-sample-rate N` keeps one
stable request sample out of every `N` request IDs (`100` by default). Use
`--timeline-trace-sample-rate 1` only for very short focused debugging. Likewise,
keep NFD packet dumps and other detailed diagnostics disabled unless the run is
specifically investigating a bottleneck. Long 10-minute rate runs can generate
enough raw output to perturb latency and fill the filesystem; keep only summary
artifacts after the useful finding has been recorded.

Key runtime settings:

```text
NDN_LOG=ndn_service_framework.*=INFO
NFD log level: WARN
NDNSF_SVS_PROTOCOL_VERSION=v3
NDNSF_SVS_MAX_SUPPRESSION_MS=1
NDNSF_SVS_ASYNC_PUBLISH=1
NDNSF_SVS_PARALLEL_SYNC=1
NDNSF_SVS_PARALLEL_WORKERS=4
NDNSF_SVS_PARALLEL_QUEUE=256
NDNSF_SVS_PARALLEL_PRODUCTION=4
NDNSF_SVS_PARALLEL_PRODUCTION_SIGNING=0
NDNSF_SVS_PARALLEL_PRODUCTION_EXTRA_BLOCK=1
adaptive admission: disabled
provider handler threads: 2
provider ACK worker threads: 2
strategy: first-responding
workload: open-loop, 60 s warmup + 60 s measured duration for latency floor validation
```

`NDNSF_SVS_PROTOCOL_VERSION` accepts only `v3` (the default) or explicit
rollback `v2`; an invalid value fails runtime construction. When
`NDNSF_SVS_MAX_SUPPRESSION_MS` is unset, the selected profile owns the default:
V3 resolves to 200 ms and V2 to 500 ms. The `1` above is an explicit latency
experiment override, not the normal V3 default. The NDNSF-DI GUI follows the
same rule: it emits `v3` by default and omits the suppression variable until an
operator enters an override. Every affected C++ consumer must be rebuilt after
changing NDN-SVS because the protocol-options change is source compatible, not
ABI compatible.

V3 signs the shared StateVector Data name `/<group>/v=3`. Because a participant
identity is not a prefix of that shared name, the trust schema must authorize
admitted participant certificates for this exact group object. NDNSF binds the
non-hierarchical name exception to its configured group and still verifies the
Data signature; it does not relax validation for other names. The example trust
schema includes the corresponding `/example/.../group/...` rule.

Verified software stack for the historical 100 RPS latency-floor run (recorded
before the host moved to GCC 10; see the toolchain note in section 2):

```text
OS: Ubuntu 20.04.3 LTS
Compiler: g++ 9.4.0
Python: 3.8.10
Boost: 1.71.0
OpenSSL: 1.1.1f
ndn-cxx: 0.9.0 (/usr/local/lib/libndn-cxx.so.0.9.0)
NFD: 24.07-14-g2b43d675
MiniNDN: 0.7.0 (/home/tianxing/NDN/mini-ndn)
Mininet: 2.3.1b4
ndn-svs: /home/tianxing/NDN/ndn-svs commit 70302b6
NDNSF: this repository commit that records the profile
OpenABE: /usr/local/lib/libopenabe.so, built against OpenSSL 1.1.x
```

The exact commit hashes are part of the reproduction record, not a permanent
minimum version claim. If the latency floor regresses after updating any of
`ndn-cxx`, `NFD`, `ndn-svs`, MiniNDN/Mininet, OpenABE, or this repository, rerun
the command below before comparing against the 166 ms reference. Also verify
that the application links against the intended `/usr/local/lib/libndn-svs.so`
and `/usr/local/lib/libndn-cxx.so`; stale system libraries can make source
changes appear ineffective.

Reproduction command:

```bash
sudo -n python3 Experiments/NDNSF_NewAPI_Minindn_Perf.py \
  --topology-file 'Experiments/Topology/testbed(loss=0%).conf' \
  --user-node memphis \
  --provider-nodes ucla \
  --controller-node csu \
  --providers 1 \
  --rate-rps 100 \
  --duration 60 \
  --warmup 60 \
  --max-total-runtime-seconds 300 \
  --workload-mode open-loop \
  --strategy first-responding \
  --disable-adaptive-admission-control \
  --performance-mode \
  --handler-threads 2 \
  --ack-threads 2 \
  --nfd-log-level WARN \
  --skip-post-run-diagnostics
```

Reference result from `results/newapi_testbed_rate_series_20260528_194238`:

```text
RPS   Actual   Success   Avg ms   P50 ms   P95 ms   P99 ms   Timeout
20    20.00    100%      166.19   165.20   172.88   178.70   0
60    60.00    100%      168.85   166.61   184.34   199.18   0
100   99.99    100%      166.40   165.67   169.04   174.19   0
```

Current 60-second diagnostics with the StateVectorSync v3 bootstrap-time ndn-svs
build confirm that the low-latency band is still reachable after switching the
SVS wire format to `StateVectorEntry(Name, SeqNoEntry(BootstrapTime, SeqNo))`.
The key harness setting is `NDNSF_SVS_PARALLEL_PRODUCTION=4`. A previous
`--performance-mode` default accidentally forced this value to `0`, which pushed
the same 20 RPS workload to about 210 ms. Restoring the performance profile to
parallel Sync Interest production brought both 20 RPS and 100 RPS back to the
160-170 ms band:

```text
Result directory                                      RPS    Actual   Success   Avg ms   P50 ms   P95 ms   P99 ms   Timeout
results/newapi_testbed_rate_series_20260529_201154   20     20.00    100%      162.04   161.92   163.68   165.83   0
results/newapi_testbed_rate_series_20260529_201458   100    100.00   100%      164.38   164.00   167.46   173.67   0
```

Do not change ndn-svs periodic Sync Interest timing for this benchmark unless
the experiment explicitly studies that timer: periodic sync affects piggyback
opportunities. Keep the Sync Interest suppression interval in the 1-5 ms range;
the reproduction profile uses 1 ms.

The current open-loop generator avoids zero-delay catch-up bursts. When the
event loop falls behind, it records delayed publications and uses bounded
catch-up spacing instead of publishing multiple due requests back-to-back. In a
60-second 100 RPS run (`results/newapi_minindn_perf_20260529_125158`), the
generator kept 99.995 actual RPS while reducing sub-1 ms send gaps to zero:

```text
Actual RPS  Success  Avg ms  P50 ms  P95 ms  P99 ms  Timeout
99.995      99.95%   203.81  201.47  235.27  251.08  3
```

A sampled timeline run (`results/newapi_minindn_perf_20260529_125523`) showed
that AES-GCM encryption and local publish calls are not the bottleneck
(publish/crypto p50 is sub-millisecond). The remaining latency is in SVS/NFD
delivery: REQUEST-to-ACK p50 is about 97 ms, and SELECTION-to-RESPONSE p50 is
about 96 ms. The four one-way user/provider delivery legs are each about
46-50 ms, while the Memphis-to-UCLA route cost is 37 ms. Future optimization
should therefore focus on the SVS/NFD delivery path and piggyback delivery
effectiveness, not on periodic-sync timer changes, extra hot-path logging, or
application crypto.

The main lesson from the 2026-05-29 regression is that a benchmark can look slow
even when the protocol and code path are correct if the harness silently disables
parallel SVS production. Keep `--performance-mode` aligned with the runtime
profile above when validating the latency floor, and only set
`--svs-disable-parallel-production` when an experiment is specifically studying
single-threaded production behavior.

## Distributed inference

Host Python applications open a native `Runtime` through
`ndnsf_distributed_inference.api` and submit a complete task with `User.request`.
Each call returns one `RequestHandle` for progress, cancellation and the final
result. Model substitutions require explicit application authorization.
See [Native application requests](NDNSF-DistributedInference/README.md#native-application-requests).
