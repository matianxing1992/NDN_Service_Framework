#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
NATIVE_BUILD_DIR="$ROOT/build"
BUILD_STORAGE="$ROOT/scripts/build-storage.py"
PROMOTE_NATIVE_STAGE=0
PYTHON_BIN="${PYTHON:-python3}"
source "$ROOT/scripts/host-build-jobs.sh"
JOBS="${NDNSF_BUILD_JOBS:-$(ndnsf_default_host_build_jobs)}"
WAF_CONFIGURE_ARGS=()
QWEN_MININDN=0
PREPARE_EXPERIMENT=""
EXPERIMENT_ASSET_MANIFEST=""
EXPERIMENT_WORK_ROOT=""
EXPERIMENT_NAMESPACE=""
EXPERIMENT_OFFLINE=0
RUN_WAF_CONFIGURE=auto
RUN_SYSTEM_INSTALL=1
NATIVE_ONLY=0
USE_USER_FLAG=0
INSTALL_EDITABLE=0
INSTALL_DEPENDENCIES=auto
FORCE_DEPENDENCIES=0
NO_DEPENDENCIES_REQUESTED=0
DEPS_DIR="$ROOT/dependencies"
BUILD_DIR="${NDNSF_BUILD_DIR:-}"
DEFAULT_BUILD_SCRATCH=0
REUSE_BUILD_DIR="${NDNSF_REUSE_BUILD_DIR:-0}"
INSTALL_SYSTEM_PACKAGES=1
INSTALL_TEST_PACKAGES=0
INSTALL_DOC_PACKAGES=0
INSTALL_MININDN=auto
INSTALL_MININDN_PACKAGES=0
INSTALL_YOLO_MININDN=0
INSTALL_NFD_NLSR_PACKAGES=0
CHECK_DEPENDENCIES=0
UNINSTALL_STACK=0
LEGACY_BUILD_DIR="${NDNSF_LEGACY_BUILD_DIR:-}"
PLAN_ONLY=0
CONFIGURE_ONLY=0
DEPS_ONLY=0
NDNCXX_ONLY=0
SOURCE_MODE=0
LOCK_FILE="$ROOT/packaging/host-dependencies.lock.json"
SOURCE_HELPER="$ROOT/scripts/stack_sources.py"
# Every host-side NDNSF dependency is installed into one canonical prefix.
# The source checkout below is only a build input; it must never become a
# runtime or pkg-config dependency path.
GLOBAL_DEPENDENCY_PREFIX="/usr/local"
OPENABE_PREFIX="$GLOBAL_DEPENDENCY_PREFIX"
GLOBAL_LIBRARY_DIR="$GLOBAL_DEPENDENCY_PREFIX/lib"
RUNTIME_PREFIX="/usr/local"
RUNTIME_LIBRARY_DIR="$RUNTIME_PREFIX/lib"
NATIVE_COMPONENT_PROFILE=all
SYSTEM_PATH="/usr/bin:/bin:/usr/sbin:/sbin"
PKG_CONFIG_BIN="/usr/bin/pkg-config"
GLOBAL_PKG_CONFIG_PATH=""
NAC_SDK_PREFIX=""
# Host SDKs may have a versioned global prefix, but they must still be
# installed outside the repository and visible to every consumer.  ONNX
# Runtime is the only NDNSF dependency currently using such a versioned SDK;
# NDN dependency defaults remain in /usr/local; NDNSF has its own runtime prefix.
GLOBAL_SDK_ROOTS=("/usr" "/usr/local" "/opt/onnxruntime" "/opt/onnxruntime-1.26.0" "/opt/onnx-1.17.0" "/opt/ndn-base")
GLOBAL_ONNX_PREFIX="/opt/onnx-1.17.0"
BOOST_INCLUDE_DIR=""
BOOST_LIBRARY_DIR=""
BOOST_VERSION_NUMBER=""
BOOST_VERSION_STRING=""
HOST_UBUNTU_VERSION=""
GLOBAL_IDENTITY_DIR="/usr/local/share/ndnsf"
GLOBAL_IDENTITY_FILE="$GLOBAL_IDENTITY_DIR/global-dependency-identity.json"
INSTALL_MANIFEST="$GLOBAL_IDENTITY_DIR/stack-install-manifest.json"

# Minimum installed package metadata accepted by this host workflow.  A
# missing/older package or a package outside /usr/local is rebuilt and
# installed globally before NDNSF is configured.  The checkout in --deps-dir
# is only a build input and never becomes a runtime/search path.
MIN_NDNCXX_VERSION="0.9.0"
MIN_NDNSD_VERSION="0.1.0"
MIN_NDNSVS_VERSION="0.1.0"
MIN_NACABE_VERSION="0.1"

NDNCXX_REPO_URL="${NDNCXX_REPO_URL:-https://github.com/matianxing1992/ndn-cxx.git}"
NDNSD_REPO_URL="${NDNSD_REPO_URL:-https://github.com/matianxing1992/NDNSD.git}"
NDNSVS_REPO_URL="${NDNSVS_REPO_URL:-https://github.com/matianxing1992/ndn-svs.git}"
NACABE_REPO_URL="${NACABE_REPO_URL:-https://github.com/matianxing1992/NAC-ABE.git}"
OPENABE_REPO_URL="${OPENABE_REPO_URL:-https://github.com/matianxing1992/openabe.git}"
NFD_REPO_URL="https://github.com/named-data/NFD.git"
NFD_COMMIT="2b43d675e3fba37b5362fab0001ba542bb07b43b"

# Mini-NDN v0.7.0's 2024-08 release map is the compatibility set used by the
# official installer. Keep full commit IDs here so this profile never follows
# moving upstream branches or disturbs the installed ndn-cxx/NFD.
MININDN_REPO_URL="https://github.com/named-data/mini-ndn.git"
MININDN_COMMIT="73add71f860979426aef63136bf78ed525862e5c"
MININET_REPO_URL="https://github.com/mininet/mininet.git"
MININET_COMMIT="88f14e946a05cd0895e1a127bf89da9b3fb1d98b"
MININDN_PSYNC_URL="https://github.com/named-data/PSync.git"
MININDN_PSYNC_COMMIT="b65d6db9f6300a39e006c43f7a9a51d796a562a5"
MININDN_NLSR_URL="https://github.com/named-data/NLSR.git"
MININDN_NLSR_COMMIT="bb59d40e3a71f1433beccae4eafdddd016f4ae91"
MININDN_TOOLS_URL="https://github.com/named-data/ndn-tools.git"
MININDN_TOOLS_COMMIT="435d201dc6d4a52c86808dae604f0b1b78fdb59c"
MININDN_TRAFFIC_URL="https://github.com/named-data/ndn-traffic-generator.git"
MININDN_TRAFFIC_COMMIT="9bec15ac63ae2ac225c4e514daa9fc1366889d62"
MININDN_INFOEDIT_URL="https://github.com/NDN-Routing/infoedit.git"
MININDN_INFOEDIT_COMMIT="cecfe583f5d2df974f5cbd50996f91b9d321be99"
YOLO_MODEL_URL="https://github.com/ultralytics/assets/releases/download/v8.4.0/yolo26n.pt"
YOLO_MODEL_SHA256="9b09cc8bf347f0fc8a5f7657480587f25db09b34bf33b0652110fb03a8ad4fef"
YOLO_ULTRALYTICS_VERSION="8.4.164"

usage() {
  cat <<'EOF'
Usage: ./install_ndnsf_stack.sh [options]

Build and install compatible pinned NDN dependencies, the NDNSF C++ stack,
Python bindings, and distributed-inference packages.

Options:
  --source                 Build pinned source for missing/incompatible dependencies.
  --lock-file PATH         Dependency URLs, refs, and exact commits.
  --plan, --dry-run        Offline plan; no fetch, install, or configure.
  --deps-only              Install/check dependencies, then stop.
  --ndn-cxx-only           Install/check only the locked ndn-cxx dependency, then stop.
  --configure-only         Install prerequisites and configure Waf; do not build.
  --no-install              Configure without installing OS packages.
  --install-dependencies   Resolve missing dependencies from pinned sources.
  --no-dependencies        Check dependencies without rebuilding them.
  --force-dependencies     Rebuild dependencies even when found.
  --deps-dir PATH          Source checkout root (default: ./dependencies).
  NDNSF_BUILD_DIR=PATH     Explicit SDK scratch; default is one owned /tmp purpose per checkout.
  NDNSF_REUSE_BUILD_DIR=1  Reuse explicit SDK scratch only when its checkout marker matches.
  --install-system-packages Install common APT build packages (default).
  --no-system-packages     Do not install OS packages.
  --with-system-tests-deps Install test/documentation OS packages.
  --with-minindn           Select the pinned Mini-NDN runtime (default for DI installs).
  --without-minindn        Skip the Mini-NDN runtime during a normal install.
  --with-minindn-deps      Install Mini-NDN experiment OS packages.
  --with-yolo-minindn      Install the pinned two-node Mini-NDN + YOLO CPU profile.
  --with-qwen-minindn      Install the shared Mini-NDN runtime and native Qwen fixtures.
  --prepare-experiment PROFILE
                          Prepare inputs using an already installed prefix; no build or actor launch.
                          Profiles: qwen06b-tp-cpu, qwen06b-pp-cpu-colocated,
                          qwen06b-pp-cpu-distributed, qwen06b-single-cpu,
                          qwen06b-hybrid-cpu-distributed,
                          qwen06b-wired-star-tp-cpu, qwen06b-wired-star-pp-cpu,
                          qwen06b-wired-star-full-cpu.
  --asset-manifest FILE   SEALED model manifest for --prepare-experiment.
                          Prepare it first with Experiments/prepare-model-assets.py:
                            --recipe qwen3-0.6b-int4 --asset-root DIR
                            (--source-dir DIR --offline | --allow-download)
                          Needs Python 3.8 model tools (Experiments/recipes/model-tools-py38.txt),
                          the pinned upstream revision and >=4 GiB free. The receipt binds every
                          file and the structural model contract; it is not inference evidence.
                          Source-tree run:  python3 tests/run-checks.py --profile model \
                                              --asset-manifest DIR/asset-manifest.json
                          Installed run:    <prefix>/bin/ndnsf-checks --profile model \
                                              --asset-manifest DIR/asset-manifest.json
  --work-root DIR         New private deployment directory for --prepare-experiment.
  --namespace NAME        New absolute NDN root for --prepare-experiment.
  --offline               Require local inputs during explicit experiment preparation.
  --with-nfd-nlsr-deps     Install NFD/NLSR build OS packages.
  --check-dependencies     Verify the installed global dependency closure.
  --uninstall              Remove only installer-recorded files/packages/sources.
  --legacy-build-dir PATH  Validate/remove a pre-manifest build dir with --uninstall.
  --configure              Always run ./waf configure.
  --no-configure           Unsupported; configure is required for every install.
  --jobs N                 Build parallelism (default: NDNSF_BUILD_JOBS or the host RAM tier,
                          4 up to 12 GB, 6 above 12 GB and below 100 GB or with unknown RAM,
                          CPU count at 100 GB or more).
  NDNSF_TMPDIR=PATH        SDK temporary files (default: BUILD_DIR/tmp; native Waf uses ROOT/build).
  --with-examples          Pass --with-examples to Waf configure.
  --with-tests             Pass --with-tests to Waf configure.
  --no-system-install      Build without running ./waf install.
  --system-install         Run ./waf install (default).
  --native-only            Install native applications, SDK and tests; skip public Python wheels.
  --promote-native-stage   Verify and install the prepared native stage for --prefix.
  --user                   Unsupported; system Python is required.
  --no-user                Use system Python (default).
  --no-editable            Install wheels, not source-tree links (default).
  --python PATH            Python executable (default: python3 or $PYTHON).
  --prefix PATH            Native NDNSF installation prefix (default: /usr/local).
  --components PROFILE     all (default), core, repo or di, including dependencies.
  -h, --help               Show this help.

Notes:
  - Files, replaced-file backups, sources, and added APT packages are recorded in
    PREFIX/share/ndnsf/stack-install-manifest.json; uninstall restores backups
    and never guesses about reused or unrecorded paths.
  - Compatible global dependencies are probed and reused individually; missing
    ones use locked sources. Source trees must match their URL/commit and be clean.
  - The default stack also installs NFD 24.07 from a fixed commit when missing;
    start it with nfd-start after installation.
  - --with-yolo-minindn installs Mini-NDN, python-ndn, CPU-only YOLO dependencies,
    and the hash-checked yolo26n.pt model; run ndnsf-yolo-minindn for inference.
  - The optional Wi-Fi gRPC comparison uses tracked generated protocol modules.
    From its selected Python 3.8 environment, install the lock with
    python -m pip install -r Experiments/gRPC/requirements-py38.txt.
  - Experiment preparation and required inputs are listed in Experiments/profiles/index.json.
    The pinned NDN-SVS benchmarks use a disposable NDN-SVS clone and an explicit
    subject build manifest. See Experiments/ndn-svs-pubsub-benchmark/README.md.
  - Supports Ubuntu 20.04/22.04/26.04 x86-64. Boost must be the matching system pair
    (1.71 on 20.04; 1.74 on 22.04; 1.90 on 26.04). Missing SDKs and NFD use pinned inputs.
  - OpenABE is installed before NAC-ABE when needed. Waf/Python builds use the
    installed global NDNSF closure, never a checkout or per-run runtime path.
  - Options after -- are forwarded to Waf configure. --no-system-install is
    build-only; legacy installs require validated --uninstall --legacy-build-dir.
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --uninstall)
      UNINSTALL_STACK=1; shift ;;
    --legacy-build-dir)
      [[ $# -ge 2 && -n "$2" && "$2" != --* ]] || { echo '--legacy-build-dir requires a path' >&2; exit 2; }
      LEGACY_BUILD_DIR="$2"; shift 2 ;;
    --source)
      SOURCE_MODE=1; INSTALL_DEPENDENCIES=auto; shift ;;
    --lock-file)
      [[ $# -ge 2 && -n "$2" && "$2" != --* ]] || { echo '--lock-file requires a path' >&2; exit 2; }
      LOCK_FILE="$2"; shift 2 ;;
    --plan|--dry-run)
      PLAN_ONLY=1; shift ;;
    --deps-only)
      DEPS_ONLY=1; shift ;;
    --ndn-cxx-only)
      NDNCXX_ONLY=1; DEPS_ONLY=1; INSTALL_DEPENDENCIES=1; shift ;;
    --configure-only)
      CONFIGURE_ONLY=1; shift ;;
    --no-install)
      CONFIGURE_ONLY=1; INSTALL_SYSTEM_PACKAGES=0; shift ;;
    --)
      shift; WAF_CONFIGURE_ARGS+=("$@"); break ;;
    --install-dependencies)
      INSTALL_DEPENDENCIES=1
      shift
      ;;
    --no-dependencies)
      INSTALL_DEPENDENCIES=0
      NO_DEPENDENCIES_REQUESTED=1
      shift
      ;;
    --force-dependencies)
      INSTALL_DEPENDENCIES=1
      FORCE_DEPENDENCIES=1
      shift
      ;;
    --deps-dir)
      [[ $# -ge 2 && -n "$2" && "$2" != --* ]] || { echo '--deps-dir requires a path' >&2; exit 2; }
      DEPS_DIR="$2"
      shift 2
      ;;
    --install-system-packages)
      INSTALL_SYSTEM_PACKAGES=1
      shift
      ;;
    --no-system-packages)
      INSTALL_SYSTEM_PACKAGES=0
      shift
      ;;
    --with-system-tests-deps)
      INSTALL_TEST_PACKAGES=1
      INSTALL_DOC_PACKAGES=1
      shift
      ;;
    --with-qwen-minindn)
      QWEN_MININDN=1
      INSTALL_TEST_PACKAGES=1
      shift
      ;;
    --prepare-experiment)
      [[ $# -ge 2 && -n "$2" && "$2" != --* ]] || { echo '--prepare-experiment requires a profile' >&2; exit 2; }
      PREPARE_EXPERIMENT="$2"; shift 2 ;;
    --asset-manifest)
      [[ $# -ge 2 && -n "$2" && "$2" != --* ]] || { echo '--asset-manifest requires a file' >&2; exit 2; }
      EXPERIMENT_ASSET_MANIFEST="$2"; shift 2 ;;
    --work-root)
      [[ $# -ge 2 && -n "$2" && "$2" != --* ]] || { echo '--work-root requires a directory' >&2; exit 2; }
      EXPERIMENT_WORK_ROOT="$2"; shift 2 ;;
    --namespace)
      [[ $# -ge 2 && -n "$2" && "$2" != --* ]] || { echo '--namespace requires a name' >&2; exit 2; }
      EXPERIMENT_NAMESPACE="$2"; shift 2 ;;
    --offline)
      EXPERIMENT_OFFLINE=1; shift ;;
    --with-minindn)
      INSTALL_MININDN=1
      shift
      ;;
    --without-minindn)
      INSTALL_MININDN=0
      shift
      ;;
    --with-minindn-deps)
      INSTALL_MININDN_PACKAGES=1
      shift
      ;;
    --with-yolo-minindn)
      INSTALL_YOLO_MININDN=1
      shift
      ;;
    --with-nfd-nlsr-deps)
      INSTALL_NFD_NLSR_PACKAGES=1
      shift
      ;;
    --check-dependencies)
      CHECK_DEPENDENCIES=1
      INSTALL_DEPENDENCIES=0
      shift
      ;;
    --configure)
      RUN_WAF_CONFIGURE=1
      shift
      ;;
    --no-configure)
      RUN_WAF_CONFIGURE=0
      shift
      ;;
    --with-examples|--with-tests)
      WAF_CONFIGURE_ARGS+=("$1")
      if [[ "$1" == "--with-tests" ]]; then
        INSTALL_TEST_PACKAGES=1
      fi
      shift
      ;;
    --no-system-install)
      RUN_SYSTEM_INSTALL=0
      shift
      ;;
    --system-install)
      RUN_SYSTEM_INSTALL=1
      shift
      ;;
    --native-only)
      NATIVE_ONLY=1
      shift
      ;;
    --promote-native-stage)
      PROMOTE_NATIVE_STAGE=1
      shift
      ;;
    --user)
      USE_USER_FLAG=1
      shift
      ;;
    --no-user)
      USE_USER_FLAG=0
      shift
      ;;
    --no-editable)
      INSTALL_EDITABLE=0
      shift
      ;;
    --components)
      [[ $# -ge 2 && -n "$2" && "$2" != --* ]] || { echo '--components requires a profile' >&2; exit 2; }
      NATIVE_COMPONENT_PROFILE="$2"
      shift 2
      ;;
    --prefix)
      [[ $# -ge 2 && -n "$2" && "$2" != --* ]] || { echo '--prefix requires an absolute path' >&2; exit 2; }
      RUNTIME_PREFIX="$2"
      shift 2
      ;;
    --python)
      [[ $# -ge 2 && -n "$2" && "$2" != --* ]] || { echo '--python requires an executable' >&2; exit 2; }
      PYTHON_BIN="$2"
      shift 2
      ;;
    --jobs)
      [[ $# -ge 2 ]] || { echo '--jobs requires a positive integer' >&2; exit 2; }
      JOBS="$2"
      shift 2
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "Unknown option: $1" >&2
      usage >&2
      exit 2
      ;;
  esac
done

# Reject unsupported options before apt, dependency installation, or configure.
if [[ -n "$PREPARE_EXPERIMENT" ]]; then
  case "$PREPARE_EXPERIMENT" in
    qwen06b-tp-cpu|qwen06b-pp-cpu-colocated|qwen06b-pp-cpu-distributed|qwen06b-single-cpu|\
    qwen06b-hybrid-cpu-distributed|\
    qwen06b-wired-star-tp-cpu|qwen06b-wired-star-pp-cpu|qwen06b-wired-star-full-cpu) ;;
    *) echo "Unsupported experiment profile: $PREPARE_EXPERIMENT" >&2; exit 2 ;;
  esac
  [[ -n "$EXPERIMENT_ASSET_MANIFEST" &&
     -n "$EXPERIMENT_WORK_ROOT" && -n "$EXPERIMENT_NAMESPACE" ]] || {
    echo '--prepare-experiment requires --asset-manifest, --work-root and --namespace' >&2
    exit 2
  }
  if (( CONFIGURE_ONLY || DEPS_ONLY || CHECK_DEPENDENCIES || UNINSTALL_STACK || SOURCE_MODE ||
        QWEN_MININDN || INSTALL_YOLO_MININDN || FORCE_DEPENDENCIES || NATIVE_ONLY ||
        ! RUN_SYSTEM_INSTALL )) || [[ "$INSTALL_MININDN" != auto ]] ||
        ((${#WAF_CONFIGURE_ARGS[@]})); then
    echo '--prepare-experiment is an installed-input preparation action; do not combine it with build/install profiles' >&2
    exit 2
  fi
elif [[ -n "$EXPERIMENT_ASSET_MANIFEST$EXPERIMENT_WORK_ROOT$EXPERIMENT_NAMESPACE" ]] || (( EXPERIMENT_OFFLINE )); then
  echo '--asset-manifest, --work-root, --namespace and --offline require --prepare-experiment' >&2
  exit 2
fi
if (( NDNCXX_ONLY )); then
  if (( NO_DEPENDENCIES_REQUESTED )); then
    echo '--ndn-cxx-only cannot be combined with --no-dependencies' >&2
    exit 2
  fi
  INSTALL_DEPENDENCIES=1
  DEPS_ONLY=1
fi
if (( QWEN_MININDN )); then
  if (( CONFIGURE_ONLY || DEPS_ONLY || CHECK_DEPENDENCIES || ! RUN_SYSTEM_INSTALL )); then
    echo '--with-qwen-minindn requires a complete system installation' >&2
    exit 2
  fi
  WAF_CONFIGURE_ARGS+=(--with-examples --with-tests --install-experiment-fixtures)
fi
if (( INSTALL_YOLO_MININDN )); then
  if (( CONFIGURE_ONLY || DEPS_ONLY || CHECK_DEPENDENCIES || ! RUN_SYSTEM_INSTALL )); then
    echo '--with-yolo-minindn requires a complete system installation' >&2
    exit 2
  fi
  if (( QWEN_MININDN )); then
    echo '--with-yolo-minindn and --with-qwen-minindn are separate experiment profiles' >&2
    exit 2
  fi
fi
if (( CONFIGURE_ONLY && (SOURCE_MODE || DEPS_ONLY || CHECK_DEPENDENCIES || FORCE_DEPENDENCIES) )); then
  echo '--configure-only/--no-install cannot be combined with source/deps/check modes' >&2
  exit 2
fi
if (( CHECK_DEPENDENCIES && (SOURCE_MODE || DEPS_ONLY || FORCE_DEPENDENCIES) )); then
  echo '--check-dependencies cannot be combined with source/deps install modes' >&2
  exit 2
fi
if (( FORCE_DEPENDENCIES && NO_DEPENDENCIES_REQUESTED )); then
  echo '--force-dependencies cannot be combined with --no-dependencies' >&2
  exit 2
fi
ndnsf_host_build_jobs_allowed "$JOBS" || {
  ndnsf_report_invalid_host_build_jobs
  exit 2
}
[[ "$REUSE_BUILD_DIR" == 0 || "$REUSE_BUILD_DIR" == 1 ]] || {
  echo 'NDNSF_REUSE_BUILD_DIR must be 0 or 1' >&2
  exit 2
}
[[ "$USE_USER_FLAG" == "0" ]] || { echo '--user is incompatible with system-installed MiniNDN software' >&2; exit 2; }
if [[ "$RUN_WAF_CONFIGURE" == "0" ]]; then
  echo '--no-configure is not allowed for the global-closure installer' >&2
  exit 2
fi
if (( UNINSTALL_STACK )); then
  if (( PLAN_ONLY || CONFIGURE_ONLY || DEPS_ONLY || CHECK_DEPENDENCIES || FORCE_DEPENDENCIES ||
        SOURCE_MODE || QWEN_MININDN || INSTALL_YOLO_MININDN )) ||
        [[ "$INSTALL_MININDN" != auto ]] || ((${#WAF_CONFIGURE_ARGS[@]})); then
    echo '--uninstall cannot be combined with install/configure options' >&2
    exit 2
  fi
elif [[ -n "$LEGACY_BUILD_DIR" ]]; then
  echo '--legacy-build-dir is only valid with --uninstall' >&2
  exit 2
fi
# Resolve user-relative paths before changing to the repository root.
DEPS_DIR="$(realpath -m -- "$DEPS_DIR")"
LOCK_FILE="$(realpath -m -- "$LOCK_FILE")"
PYTHON_BIN="$(command -v -- "$PYTHON_BIN")" || { echo 'Python executable not found' >&2; exit 2; }
PYTHON_BIN="$(realpath -s -- "$PYTHON_BIN")"
RUNTIME_PREFIX="$("$PYTHON_BIN" - "$RUNTIME_PREFIX" "$ROOT" "${WAF_CONFIGURE_ARGS[@]}" <<'PY'
from pathlib import Path
import sys

raw, source, *options = sys.argv[1:]
prefix = Path(raw)
if (not prefix.is_absolute() or prefix == Path('/') or
        any(char.isspace() or char in '\x00:,$' or
            char in ("'", '"', chr(92), '#') for char in raw) or '..' in prefix.parts or
        prefix.resolve() != prefix or (prefix.exists() and not prefix.is_dir())):
    raise SystemExit('invalid NDNSF runtime prefix: ' + raw)
for forbidden in (Path(source).resolve(), Path('/dev'), Path('/proc'), Path('/sys')):
    if prefix == forbidden or forbidden in prefix.parents:
        raise SystemExit('unsafe NDNSF runtime prefix: ' + raw)
directory_options = {'--prefix', '--exec-prefix', '--bindir', '--sbindir', '--libdir',
                     '--libexecdir', '--includedir', '--datarootdir', '--datadir',
                     '--sysconfdir', '--sharedstatedir', '--localstatedir', '--mandir'}
for option in options:
    if option.split('=', 1)[0] in directory_options:
        raise SystemExit('installer owns runtime directories; use --prefix before --')
print(prefix)
PY
)" || exit 2
RUNTIME_LIBRARY_DIR="$RUNTIME_PREFIX/lib"
INSTALL_MANIFEST="$RUNTIME_PREFIX/share/ndnsf/stack-install-manifest.json"
component_closure="$("$PYTHON_BIN" - "$ROOT/scripts/configure_dependencies.py" "$NATIVE_COMPONENT_PROFILE" <<'PY'
import runpy
import sys
try:
    print(','.join(runpy.run_path(sys.argv[1])['resolve_components'](sys.argv[2])))
except ValueError as error:
    raise SystemExit(str(error))
PY
)" || exit 2
NDNSF_INSTALL_DI=0 NDNSF_INSTALL_REPO=0 NDNSF_INSTALL_UAV=0
case ",$component_closure," in *,di,*) NDNSF_INSTALL_DI=1 ;; esac
case ",$component_closure," in *,repo,*) NDNSF_INSTALL_REPO=1 ;; esac
case ",$component_closure," in *,uav,*) NDNSF_INSTALL_UAV=1 ;; esac
for component_arg in "${WAF_CONFIGURE_ARGS[@]}"; do
  case "$component_arg" in
    --out|--out=*|-o|-o?*|--top|--top=*|--sanitize-di|--sanitize-di=*)
      echo 'Native installation configures the ordinary checkout build/ tree' >&2
      exit 2 ;;
    --components|--components=*) echo 'Use installer --components before --' >&2; exit 2 ;;
    --with-examples|--install-experiment-fixtures)
      [[ "$NATIVE_COMPONENT_PROFILE" == all ]] || {
        echo 'Historical examples/experiment fixtures require --components all' >&2; exit 2;
      } ;;
  esac
done
if [[ "$NATIVE_COMPONENT_PROFILE" != all ]] && (( QWEN_MININDN || INSTALL_YOLO_MININDN )); then
  echo 'Legacy MiniNDN profiles require --components all' >&2
  exit 2
fi
if (( QWEN_MININDN || INSTALL_YOLO_MININDN )) && [[ "$INSTALL_MININDN" == 0 ]]; then
  echo 'The Qwen and YOLO MiniNDN profiles require the shared MiniNDN runtime' >&2
  exit 2
fi
if [[ "$INSTALL_MININDN" == 1 ]] &&
   (( CONFIGURE_ONLY || NDNCXX_ONLY || PROMOTE_NATIVE_STAGE || ! RUN_SYSTEM_INSTALL )); then
  echo '--with-minindn requires an install or dependency check' >&2
  exit 2
fi
if [[ "$INSTALL_MININDN" == auto ]]; then
  INSTALL_MININDN=0
  if (( QWEN_MININDN || INSTALL_YOLO_MININDN )); then
    INSTALL_MININDN=1
  elif (( NDNSF_INSTALL_DI && RUN_SYSTEM_INSTALL && ! CONFIGURE_ONLY && ! CHECK_DEPENDENCIES &&
          ! NDNCXX_ONLY && ! UNINSTALL_STACK && ! PROMOTE_NATIVE_STAGE )) &&
       [[ "$INSTALL_DEPENDENCIES" != 0 && -z "$PREPARE_EXPERIMENT" ]]; then
    INSTALL_MININDN=1
  fi
fi
if (( INSTALL_MININDN && ! CHECK_DEPENDENCIES )) && [[ "$INSTALL_DEPENDENCIES" != 0 ]]; then
  INSTALL_MININDN_PACKAGES=1
fi
if (( INSTALL_YOLO_MININDN )); then
  INSTALL_NFD_NLSR_PACKAGES=1
fi

run() {
  echo "+ $*"
  "$@"
}

run_bounded() {
  echo "+ bounded build: $*"
  bash "$ROOT/scripts/build-safe.sh" run -- "$@"
}

sudo_run() {
  if [[ "${EUID}" -eq 0 ]]; then
    run "$@"
  else
    run sudo -n "$@"
  fi
}

manifest_source() {
  cat <<'NDNSF_INSTALL_MANIFEST_PY'
#!/usr/bin/env python3
"""Track and conservatively remove files installed by install_ndnsf_stack.sh.

Only explicitly recorded files are eligible for removal. Existing file
contents are backed up before replacement and restored by the uninstall action.
"""

from __future__ import annotations

import argparse
import base64
import hashlib
import importlib.metadata
import json
import os
from pathlib import Path
import re
import secrets
import shutil
import stat
import subprocess
import sys
import tempfile
from urllib.parse import unquote, urlparse


SCHEMA = 1
MANAGED_PREFIXES = (Path("/usr/local"), Path("/opt/onnxruntime-1.26.0"), Path("/opt/onnx-1.17.0"))
if os.environ.get("NDNSF_RUNTIME_PREFIX"):
    MANAGED_PREFIXES += (Path(os.environ["NDNSF_RUNTIME_PREFIX"]).resolve(),)


def file_state(path: Path) -> dict[str, object] | None:
    try:
        info = path.lstat()
    except FileNotFoundError:
        return None
    if stat.S_ISLNK(info.st_mode):
        return {"kind": "symlink", "target": os.readlink(path), "mode": stat.S_IMODE(info.st_mode)}
    if not stat.S_ISREG(info.st_mode):
        raise ValueError(f"refusing non-file install target: {path}")
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return {"kind": "file", "sha256": digest.hexdigest(), "mode": stat.S_IMODE(info.st_mode)}


def is_relative_to(path: Path, root: Path) -> bool:
    try:
        path.relative_to(root)
        return True
    except ValueError:
        return False


def canonical_manifest_path(path: Path) -> Path:
    if not path.is_absolute() or path.name in ("", ".", ".."):
        raise ValueError(f"manifest file path must be absolute: {path}")
    # Resolve parent aliases and RECORD's ../../../bin entries, retaining a
    # final symlink as an owned link instead of replacing it with its target.
    return path.parent.resolve(strict=False) / path.name


def read_manifest(path: Path) -> dict[str, object]:
    if not path.exists():
        return {"schema": SCHEMA, "files": {}, "sources": [], "aptPackages": []}
    data = json.loads(path.read_text(encoding="utf-8"))
    if data.get("schema") != SCHEMA or not isinstance(data.get("files"), dict) or \
            not isinstance(data.get("sources"), list) or \
            not isinstance(data.get("aptPackages", []), list):
        raise ValueError(f"unsupported or corrupt install manifest: {path}")
    data.setdefault("aptPackages", [])
    files = {}
    for name, entry in data["files"].items():
        # Older schema-1 ledgers recorded the size of regular files in
        # addition to their SHA256 and mode. Use the current state fields.
        for key in ("installed", "backupState", "pendingPrevious"):
            state = entry.get(key)
            if isinstance(state, dict) and state.get("kind") == "file":
                state.pop("bytes", None)
        canonical = str(canonical_manifest_path(Path(name)))
        if canonical in files:
            previous = files[canonical]
            if ({key: value for key, value in previous.items() if key != "owners"} !=
                    {key: value for key, value in entry.items() if key != "owners"}):
                raise ValueError(f"conflicting manifest aliases: {canonical}")
            previous["owners"] = sorted(set(previous.get("owners", [])) | set(entry.get("owners", [])))
        else:
            files[canonical] = dict(entry)
    data["files"] = files
    return data


def write_manifest(path: Path, data: dict[str, object]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, temporary = tempfile.mkstemp(prefix=f".{path.name}.", dir=path.parent)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as stream:
            json.dump(data, stream, indent=2, sort_keys=True)
            stream.write("\n")
            stream.flush()
            os.fsync(stream.fileno())
        os.chmod(temporary, 0o644)
        os.replace(temporary, path)
    finally:
        if os.path.exists(temporary):
            os.unlink(temporary)


def backup_path(manifest: Path, target: Path) -> Path:
    key = hashlib.sha256(str(target).encode()).hexdigest()
    return manifest.parent / f"{manifest.stem}.backups" / key


def copy_install_entry(source: Path, target: Path, temporary: Path) -> None:
    created = False
    try:
        if source.is_symlink():
            os.symlink(os.readlink(source), temporary)
            created = True
        else:
            with source.open("rb") as src, temporary.open("xb") as dst:
                created = True
                shutil.copyfileobj(src, dst)
            shutil.copystat(source, temporary)
        os.replace(temporary, target)
    finally:
        if created:
            temporary.unlink(missing_ok=True)


def copy_backup(manifest: Path, target: Path) -> tuple[str | None, dict[str, object] | None]:
    before = file_state(target)
    if before is None:
        return None, None
    backup = backup_path(manifest, target)
    backup.parent.mkdir(parents=True, exist_ok=True)
    previous_backup = file_state(backup)
    if previous_backup is not None and previous_backup != before:
        # A previous install may have saved a different version at this path.
        state_key = hashlib.sha256(json.dumps(before, sort_keys=True).encode()).hexdigest()
        backup = backup.with_name(f"{backup.name}-{state_key}")
    if backup.exists() or backup.is_symlink():
        if file_state(backup) != before:
            raise ValueError(f"backup already exists with different contents: {backup}")
    elif before["kind"] == "symlink":
        os.symlink(str(before["target"]), backup)
    else:
        pending = backup.with_suffix(".pending")
        if pending.exists() or pending.is_symlink():
            info = pending.lstat()
            if (not stat.S_ISREG(info.st_mode) or info.st_uid != os.geteuid() or
                    info.st_nlink != 1):
                raise ValueError(f"unowned incomplete backup: {pending}")
            pending.unlink()
        copy_install_entry(target, backup, pending)
    return str(backup), before


def check_prefix(prefix: Path) -> Path:
    resolved = prefix.resolve()
    if resolved not in MANAGED_PREFIXES:
        raise ValueError(f"install prefix is outside the managed allowlist: {prefix}")
    return resolved


def check_target(target: Path, prefix: Path) -> Path:
    target = prefix / target if not target.is_absolute() else target
    lexical = Path(os.path.abspath(target))
    if lexical != prefix and prefix not in lexical.parents:
        raise ValueError(f"install target escapes its managed prefix: {target}")
    resolved_parent = lexical.parent.resolve()
    if resolved_parent != prefix and prefix not in resolved_parent.parents:
        raise ValueError(f"install target parent escapes its managed prefix: {target}")
    return lexical


def staged_files(root: Path):
    root = root.resolve(strict=True)
    for directory, dirs, files in os.walk(root, followlinks=False):
        dirs[:] = sorted(d for d in dirs if not (Path(directory) / d).is_symlink())
        for name in sorted(files):
            path = Path(directory) / name
            if path.is_symlink() or path.is_file():
                yield path, path.relative_to(root)
            else:
                raise ValueError(f"refusing special staged install entry: {path}")


def install_tree(args: argparse.Namespace) -> None:
    manifest_path = Path(args.manifest)
    prefix = check_prefix(Path(args.prefix))
    stage = Path(args.stage)
    data = read_manifest(manifest_path)
    entries: dict[str, dict[str, object]] = data["files"]  # type: ignore[assignment]
    plan = []
    for source, relative in staged_files(stage):
        target = check_target(prefix / relative, prefix)
        if target == manifest_path.absolute() or manifest_path.absolute() in target.parents:
            raise ValueError(f"installer payload may not overwrite its ownership ledger: {target}")
        current = file_state(target)
        installed = file_state(source)
        assert installed is not None
        key = str(target)
        old = entries.get(key)
        if old is not None:
            allowed = [old.get("installed"), old.get("backupState")]
            if "pendingPrevious" in old:
                allowed.append(old["pendingPrevious"])
            if current not in allowed:
                raise ValueError(f"managed install target was modified; refusing overwrite: {target}")
        backup = old.get("backup") if old is not None else None
        before = old.get("backupState") if old is not None else None
        owners = sorted(set((old or {}).get("owners", [])) | {args.component})
        entry = {"installed": installed, "backup": backup, "backupState": before,
                 "owners": owners}
        nonce = (old or {}).get("pendingCopy", secrets.token_hex(16))
        if not isinstance(nonce, str) or not re.fullmatch(r"[0-9a-f]{32}", nonce):
            raise ValueError(f"invalid pending install copy identity: {target}")
        entry["pendingPrevious"] = current
        entry["pendingCopy"] = nonce
        plan.append((source, target, key, entry, old, current))

    for offset in range(0, len(plan), 64):
        batch = plan[offset:offset + 64]
        for src, dst, key, entry, old, current in batch:
            dst.parent.mkdir(parents=True, exist_ok=True)
            if old is None:
                if file_state(dst) != current:
                    raise ValueError(f"install target changed during staging: {dst}")
                entry["backup"], entry["backupState"] = copy_backup(manifest_path, dst)
            data["files"][key] = entry
        write_manifest(manifest_path, data)
        for src, dst, _, entry, old, current in batch:
            temporary = dst.parent / f".ndnsf-install-{entry['pendingCopy']}"
            if old is not None and "pendingCopy" in old:
                temporary.unlink(missing_ok=True)
            if file_state(dst) != current:
                raise ValueError(f"install target changed during staging: {dst}")
            if file_state(dst) == entry["installed"]:
                continue
            copy_install_entry(src, dst, temporary)
        for _, _, _, entry, _, _ in batch:
            entry.pop("pendingCopy")
            entry.pop("pendingPrevious")
        write_manifest(manifest_path, data)


def volatile_python_cache(target: Path) -> bool:
    """Generated bytecode is recorded by pip with an empty hash and rewritten
    whenever the module is imported; it is not an installed file to verify."""
    return "__pycache__" in target.parts or target.suffix in (".pyc", ".pyo")


def snapshot_python(args: argparse.Namespace) -> None:
    manifest_path = Path(args.manifest)
    data = read_manifest(manifest_path)
    entries: dict[str, dict[str, object]] = data["files"]  # type: ignore[assignment]
    for package in args.packages:
        try:
            distribution = importlib.metadata.distribution(package)
        except importlib.metadata.PackageNotFoundError:
            continue
        for item in distribution.files or ():
            target = canonical_manifest_path(Path(distribution.locate_file(item)).absolute())
            if volatile_python_cache(target):
                continue
            if not target.is_file() and not target.is_symlink():
                continue
            key = str(target)
            old = entries.get(key)
            if old is not None:
                current = file_state(target)
                if old.get("installed") is not None and current != old.get("installed"):
                    raise ValueError(f"managed Python file was modified: {target}")
                if old.get("installed") is None and current != old.get("backupState"):
                    raise ValueError(f"Python file changed while install ownership was pending: {target}")
                old["owners"] = sorted(set(old.get("owners", [])) | {f"python:{package}"})
                entries[key] = old
                continue
            ensure_python_target(target)
            backup, before = copy_backup(manifest_path, target)
            entries[key] = {"installed": None, "backup": backup, "backupState": before,
                            "owners": [f"python:{package}"]}
            write_manifest(manifest_path, data)


def record_python(args: argparse.Namespace) -> None:
    manifest_path = Path(args.manifest)
    data = read_manifest(manifest_path)
    entries: dict[str, dict[str, object]] = data["files"]  # type: ignore[assignment]
    for package in args.packages:
        try:
            distribution = importlib.metadata.distribution(package)
        except importlib.metadata.PackageNotFoundError as error:
            raise ValueError(f"expected installed Python distribution is missing: {package}") from error
        for item in distribution.files or ():
            target = canonical_manifest_path(Path(distribution.locate_file(item)).absolute())
            if volatile_python_cache(target):
                continue
            ensure_python_target(target)
            current = file_state(target)
            if current is None:
                continue
            key = str(target)
            old = entries.get(key)
            if old is None:
                backup, before = None, None
                old = {"backup": backup, "backupState": before, "owners": []}
            elif old.get("installed") is not None and current != old.get("installed") and \
                    not args.after_reinstall:
                raise ValueError(f"managed Python file was modified: {target}")
            old["installed"] = current
            old["owners"] = sorted(set(old.get("owners", [])) | {f"python:{package}"})
            entries[key] = old
        write_manifest(manifest_path, data)


def ensure_python_target(target: Path) -> None:
    resolved = target.resolve(strict=False)
    roots = (Path("/usr/local/lib"), Path("/usr/local/bin"))
    # An explicitly selected prefix may host its operator wheel in a standard
    # isolated venv, so namespace packages cannot borrow stale global bindings.
    runtime = os.environ.get("NDNSF_RUNTIME_PREFIX")
    if runtime:
        roots += (Path(runtime).resolve() / "libexec/ndnsf-python",)
    if not any(is_relative_to(resolved, root) for root in roots):
        raise ValueError(f"Python package file is outside selected installation roots: {target}")


def add_source(args: argparse.Namespace) -> None:
    raw_source = Path(args.path).absolute()
    if raw_source.is_symlink():
        raise ValueError(f"refusing symlink source tree: {raw_source}")
    source = raw_source.resolve(strict=True)
    base = Path(args.base).resolve(strict=True)
    if source.parent != base or not (source / ".git").is_dir():
        raise ValueError(f"not a standalone source checkout directly under its recorded base: {source}")
    item = {"path": str(source), "base": str(base), "leaf": source.name, "name": args.name,
            "url": args.url, "commit": args.commit,
            "baseCreated": bool(getattr(args, "base_created", False))}
    data = read_manifest(Path(args.manifest))
    sources: list[dict[str, str]] = data["sources"]  # type: ignore[assignment]
    if item not in sources:
        sources.append(item)
        write_manifest(Path(args.manifest), data)


def list_manifest(args: argparse.Namespace) -> None:
    path = Path(args.manifest)
    if not path.is_file():
        raise ValueError(f"no installer ownership manifest found: {path}; legacy installs are not safe to guess")
    data = read_manifest(path)
    entries: dict[str, dict[str, object]] = data["files"]  # type: ignore[assignment]
    owners = sorted({owner for entry in entries.values() for owner in entry.get("owners", [])})
    print(f"Tracked files: {len(entries)}")
    print(f"Source checkouts: {len(data['sources'])}")
    for owner in owners:
        count = sum(owner in entry.get("owners", []) for entry in entries.values())
        print(f"  {owner}: {count} files")


def uninstall(args: argparse.Namespace) -> None:
    path = Path(args.manifest)
    if not path.is_file():
        raise ValueError(f"no installer ownership manifest found: {path}")
    data = read_manifest(path)
    entries: dict[str, dict[str, object]] = data["files"]  # type: ignore[assignment]
    actions = []
    for raw_target, entry in entries.items():
        target = checked_manifest_target(Path(raw_target), path)
        current = file_state(target)
        backup = Path(str(entry["backup"])) if entry.get("backup") else None
        installed = entry.get("installed")
        before = entry.get("backupState")
        if volatile_python_cache(target):
            # Older ledgers recorded pip's generated bytecode even though a
            # module import rewrites it and its recorded hash is empty or stale.
            # These are not installed files: skip the digest comparison and
            # remove the current bytecode (or ignore it when already gone),
            # while a genuinely managed .py stays verified byte-for-byte.
            if current is None:
                actions.append((target, entry,
                                "restore-missing" if backup is not None else "missing"))
            elif backup is None:
                actions.append((target, entry, "remove-volatile"))
            else:
                actions.append((target, entry, "remove-or-restore"))
        elif current is None:
            actions.append((target, entry, "restore-missing" if backup is not None else "missing"))
        elif installed is not None and current == installed:
            actions.append((target, entry, "remove-or-restore"))
        elif before is not None and current == before:
            actions.append((target, entry, "already-restored"))
        else:
            raise ValueError(f"installed file changed since install; refusing partial uninstall: {target}")
        if backup is not None and (not backup.exists() and not backup.is_symlink()):
            raise ValueError(f"required pre-install backup is missing: {backup}")
        if backup is not None and not is_relative_to(
                backup.absolute(), (path.parent / f"{path.stem}.backups").absolute()):
            raise ValueError(f"backup path escapes the manifest backup directory: {backup}")

    for item in data["sources"]:
        source = Path(item["path"])
        base = Path(item["base"]).resolve()
        if source.absolute().parent.resolve() != base or source.is_symlink():
            raise ValueError(f"managed source path escapes its recorded base: {source}")
        if not source.exists():
            continue
        if source.is_symlink() or source.name != item.get("leaf", f"{item['name']}-{item['commit']}"):
            raise ValueError(f"managed source path changed; refusing removal: {source}")
        remote = subprocess.check_output(
            ["git", "-C", str(source), "remote", "get-url", "origin"], text=True).strip()
        commit = subprocess.check_output(
            ["git", "-C", str(source), "rev-parse", "HEAD"], text=True).strip()
        dirty = subprocess.check_output(
            ["git", "-C", str(source), "status", "--porcelain", "--untracked-files=all"], text=True)
        if remote != item["url"] or commit != item["commit"] or dirty:
            raise ValueError(f"source checkout changed or is dirty; refusing removal: {source}")

    for package in data.get("aptPackages", []):
        if not isinstance(package, str) or not re.fullmatch(r"[a-z0-9][a-z0-9+.-]*(?::[a-z0-9]+)?", package):
            raise ValueError(f"invalid APT package name in ownership manifest: {package!r}")
    installed_packages = []
    for package in sorted(set(data.get("aptPackages", []))):
        query = subprocess.run(["dpkg-query", "-W", "-f=${Status}", package],
                               text=True, capture_output=True)
        if query.returncode == 0 and query.stdout.strip() == "install ok installed":
            installed_packages.append(package)
    if installed_packages:
        simulation = subprocess.run(
            ["apt-get", "-s", "remove", "--purge", "--", *installed_packages],
            text=True, capture_output=True)
        if simulation.returncode:
            raise ValueError("APT removal preflight failed: " + simulation.stderr.strip())
        removals = {line.split()[1] for line in simulation.stdout.splitlines()
                    if line.startswith("Remv ") and len(line.split()) >= 2}
        unexpected = removals - set(installed_packages)
        if unexpected:
            raise ValueError("APT would remove packages not owned by this installer: " +
                             ", ".join(sorted(unexpected)))

    for target, entry, action in actions:
        backup = Path(str(entry["backup"])) if entry.get("backup") else None
        current = file_state(target)
        before = entry.get("backupState")
        if action in {"already-restored", "missing"}:
            continue
        if action == "remove-volatile":
            # Generated bytecode is regenerable; unlinking it never follows a
            # symlink and leaves every managed source file untouched.
            target.unlink()
            continue
        target.parent.mkdir(parents=True, exist_ok=True)
        if backup is None:
            target.unlink()
        elif before and before["kind"] == "symlink":
            temporary = target.parent / f".{target.name}.ndnsf-restore-{os.getpid()}"
            os.symlink(str(before["target"]), temporary)
            os.replace(temporary, target)
        else:
            shutil.copy2(backup, target)
    for item in data["sources"]:
        source = Path(item["path"])
        if source.exists():
            shutil.rmtree(source)
    for item in data["sources"]:
        if item.get("baseCreated"):
            base = Path(item["base"])
            if base.is_dir() and not base.is_symlink():
                try:
                    base.rmdir()
                except OSError:
                    pass
    if installed_packages:
        subprocess.run(["apt-get", "remove", "--purge", "-y", "--", *installed_packages], check=True)
    for raw_target in entries:
        target = checked_manifest_target(Path(raw_target), path)
        for parent in target.parents:
            if parent in (*MANAGED_PREFIXES, Path("/")):
                break
            try:
                parent.rmdir()
            except OSError:
                break
    path.unlink(missing_ok=True)
    backup_root = path.parent / f"{path.stem}.backups"
    if backup_root.exists():
        shutil.rmtree(backup_root)
    print("Uninstalled all unchanged files and source checkouts recorded by this installer.")
    print("Reused APT/system packages were not removed; only installer-added APT packages were considered.")


def checked_manifest_target(target: Path, manifest: Path) -> Path:
    absolute = Path(os.path.abspath(target))
    if not any(absolute == root or root in absolute.parents for root in MANAGED_PREFIXES):
        raise ValueError(f"manifest target is outside managed install prefixes: {target}")
    if absolute == manifest.absolute() or manifest.absolute() in absolute.parents:
        raise ValueError(f"manifest may not list itself or its backup data as an install target: {target}")
    parent = absolute.parent.resolve()
    if not any(parent == root or root in parent.parents for root in MANAGED_PREFIXES):
        raise ValueError(f"manifest target parent escapes managed install prefixes: {target}")
    return absolute


def record_apt(args: argparse.Namespace) -> None:
    path = Path(args.manifest)
    data = read_manifest(path)
    for package in args.packages:
        if not re.fullmatch(r"[a-z0-9][a-z0-9+.-]*(?::[a-z0-9]+)?", package):
            raise ValueError(f"invalid APT package name: {package!r}")
    data["aptPackages"] = sorted(set(data.get("aptPackages", [])) | set(args.packages))
    write_manifest(path, data)


def verify_legacy_python(args: argparse.Namespace) -> None:
    raw_build_dir = Path(args.build_dir).absolute()
    if raw_build_dir.is_symlink():
        raise ValueError(f"legacy build directory may not be a symlink: {raw_build_dir}")
    build_dir = raw_build_dir.resolve(strict=True)
    if not build_dir.is_dir():
        raise ValueError(f"legacy build directory is not a directory: {build_dir}")
    expected_roots = {(build_dir / "tmp").resolve(),
                      (build_dir.parent / "tmp").resolve(), Path("/tmp").resolve()}
    observed_wheel_stage = None
    for package in args.packages:
        try:
            distribution = importlib.metadata.distribution(package)
        except importlib.metadata.PackageNotFoundError as error:
            raise ValueError(f"legacy installer package is missing: {package}") from error
        text = distribution.read_text("direct_url.json")
        if not text:
            raise ValueError(f"cannot prove legacy installer ownership for Python distribution: {package}")
        url = json.loads(text).get("url", "")
        parsed = urlparse(url)
        wheel = Path(unquote(parsed.path)) if parsed.scheme == "file" else Path()
        if parsed.scheme != "file" or not any(is_relative_to(wheel, root) for root in expected_roots) or \
                not wheel.name.endswith(".whl") or not wheel.parent.name.startswith("ndnsf-wheels."):
            raise ValueError(f"Python distribution is not from this build's installer wheel stage: {package}: {url}")
        if observed_wheel_stage is None:
            observed_wheel_stage = wheel.parent
        elif wheel.parent != observed_wheel_stage:
            raise ValueError(f"legacy Python distributions came from multiple wheel stages: {package}")
        for item in distribution.files or ():
            target = canonical_manifest_path(Path(distribution.locate_file(item)).absolute())
            ensure_python_target(target)
            if target.is_file() and item.hash is not None:
                digest = hashlib.new(item.hash.mode)
                with target.open("rb") as stream:
                    for block in iter(lambda: stream.read(1024 * 1024), b""):
                        digest.update(block)
                actual_hash = base64.urlsafe_b64encode(digest.digest()).decode().rstrip("=")
                if actual_hash != item.hash.value:
                    raise ValueError(f"legacy Python file differs from its wheel RECORD: {target}")
    print("Legacy Python package origins verified against the supplied installer build directory.")


def build_marker(args: argparse.Namespace) -> None:
    raw_build = Path(args.build_dir).absolute()
    if raw_build.is_symlink():
        raise ValueError(f"build directory may not be a symlink: {raw_build}")
    build = raw_build.resolve(strict=True)
    root = Path(args.root).resolve(strict=True)
    if (not build.is_dir() or build == root or
            (root in build.parents and build != root / "build")):
        raise ValueError(f"build directory must be outside the source checkout: {build}")
    marker = build / ".ndnsf-stack-build.json"
    expected = {"schema": SCHEMA, "root": str(root), "buildDir": str(build)}
    if args.verify:
        if not marker.is_file() or json.loads(marker.read_text(encoding="utf-8")) != expected:
            raise ValueError(f"build directory is not recorded as owned by this checkout: {build}")
        # Every native install configures Waf again. An interrupted first build may
        # not have saved its cache or task database; ownership still permits recovery.
        print(f"Verified reusable NDNSF build directory: {build}")
        return
    if marker.exists():
        if json.loads(marker.read_text(encoding="utf-8")) != expected:
            raise ValueError(f"build ownership marker belongs to another checkout: {marker}")
        return
    write_manifest(marker, expected)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)
    install = sub.add_parser("install-tree")
    install.add_argument("--manifest", required=True)
    install.add_argument("--stage", required=True)
    install.add_argument("--prefix", required=True)
    install.add_argument("--component", required=True)
    install.set_defaults(function=install_tree)
    snapshot = sub.add_parser("snapshot-python")
    snapshot.add_argument("--manifest", required=True)
    snapshot.add_argument("--python", required=True)
    snapshot.add_argument("--packages", nargs="+", required=True)
    snapshot.set_defaults(function=snapshot_python)
    record = sub.add_parser("record-python")
    record.add_argument("--manifest", required=True)
    record.add_argument("--python", required=True)
    record.add_argument("--packages", nargs="+", required=True)
    record.add_argument("--after-reinstall", action="store_true",
                        help="record files after the installer has verified the pre-install snapshot and reinstalled wheels")
    record.set_defaults(function=record_python)
    source = sub.add_parser("record-source")
    source.add_argument("--manifest", required=True)
    source.add_argument("--path", required=True)
    source.add_argument("--name", required=True)
    source.add_argument("--url", required=True)
    source.add_argument("--commit", required=True)
    source.add_argument("--base", required=True)
    source.add_argument("--base-created", action="store_true")
    source.set_defaults(function=add_source)
    listing = sub.add_parser("list")
    listing.add_argument("--manifest", required=True)
    listing.set_defaults(function=list_manifest)
    remove = sub.add_parser("uninstall")
    remove.add_argument("--manifest", required=True)
    remove.set_defaults(function=uninstall)
    apt = sub.add_parser("record-apt")
    apt.add_argument("--manifest", required=True)
    apt.add_argument("--packages", nargs="+", required=True)
    apt.set_defaults(function=record_apt)
    legacy = sub.add_parser("verify-legacy-python")
    legacy.add_argument("--build-dir", required=True)
    legacy.add_argument("--packages", nargs="+", required=True)
    legacy.set_defaults(function=verify_legacy_python)
    build = sub.add_parser("build-marker")
    build.add_argument("--build-dir", required=True)
    build.add_argument("--root", required=True)
    build.add_argument("--verify", action="store_true")
    build.add_argument("--dependencies-only", action="store_true")
    build.set_defaults(function=build_marker)
    args = parser.parse_args()
    try:
        args.function(args)
    except (OSError, ValueError, json.JSONDecodeError) as error:
        print(f"install-manifest: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
NDNSF_INSTALL_MANIFEST_PY
}

manifest_tool() {
  local privileged=0
  local -a consumer pipeline_status=()
  if [[ "${1:-}" == --privileged ]]; then
    privileged=1
    shift
  fi
  if (( privileged )); then
    consumer=(sudo_run env "NDNSF_RUNTIME_PREFIX=$RUNTIME_PREFIX" "$PYTHON_BIN" -I - "$@")
  else
    consumer=(env "NDNSF_RUNTIME_PREFIX=$RUNTIME_PREFIX" "$PYTHON_BIN" -I - "$@")
  fi
  manifest_source | "${consumer[@]}" || pipeline_status=("${PIPESTATUS[@]}")
  if ((${#pipeline_status[@]})); then
    (( pipeline_status[1] == 0 )) || return "${pipeline_status[1]}"
    (( pipeline_status[0] == 0 || pipeline_status[0] == 141 )) || \
      return "${pipeline_status[0]}"
  fi
}

install_manifest_tree() {
  local stage="$1" prefix="$2" component="$3"
  [[ -d "$stage" ]] || { echo "Install staging tree is missing: $stage" >&2; return 1; }
  manifest_tool --privileged install-tree \
    --manifest "$INSTALL_MANIFEST" --stage "$stage" --prefix "$prefix" \
    --component "$component"
}

lock_native_install() {
  mkdir -p -- "$NATIVE_BUILD_DIR"
  if [[ "$(readlink "/proc/$$/fd/7" 2>/dev/null || true)" != "$NATIVE_BUILD_DIR/.ndnsf-install.lock" ]]; then
    exec 7>"$NATIVE_BUILD_DIR/.ndnsf-install.lock"
  fi
  flock -n 7 || { echo "Native install already active: $NATIVE_BUILD_DIR" >&2; exit 75; }
}

native_stage() {
  "$PYTHON_BIN" "$BUILD_STORAGE" stage --build-dir "$NATIVE_BUILD_DIR" "$1"
}

promote_native_stage() {
  local stage="$NATIVE_BUILD_DIR/install-stage"
  "$PYTHON_BIN" "$BUILD_STORAGE" promotion-budget \
    --build-dir "$NATIVE_BUILD_DIR" --prefix "$RUNTIME_PREFIX"
  install_manifest_tree "$stage$RUNTIME_PREFIX" "$RUNTIME_PREFIX" ndnsf-native
  if [[ "$RUNTIME_PREFIX" == "$GLOBAL_DEPENDENCY_PREFIX" ]]; then
    sudo_run /sbin/ldconfig
  fi
  "$PYTHON_BIN" "$BUILD_STORAGE" verify-install \
    --build-dir "$NATIVE_BUILD_DIR" --prefix "$RUNTIME_PREFIX"
}

if (( PROMOTE_NATIVE_STAGE )); then
  lock_native_install
  promote_native_stage
  native_stage retire
  exit 0
fi

record_source_checkout() {
  local name="$1" url="$2" commit="$3" path="$4" base="$5" base_created="${6:-0}"
  local -a args=(--manifest "$INSTALL_MANIFEST" --path "$path" --base "$base"
    --name "$name" --url "$url" --commit "$commit")
  [[ "$base_created" == 1 ]] && args+=(--base-created)
  manifest_tool --privileged record-source "${args[@]}"
}

uninstall_stack() {
  if [[ -n "$LEGACY_BUILD_DIR" && "$RUNTIME_PREFIX" != /usr/local ]]; then
    echo 'Legacy uninstall is supported only for the original /usr/local installation' >&2
    return 2
  fi
  if [[ -f "$INSTALL_MANIFEST" ]]; then
    if [[ -d "$NATIVE_BUILD_DIR" ]]; then
      lock_native_install
    fi
    echo "==> Uninstalling the recorded NDNSF stack from $INSTALL_MANIFEST"
    manifest_tool --privileged uninstall --manifest "$INSTALL_MANIFEST"
    if [[ "$RUNTIME_PREFIX" == "$GLOBAL_DEPENDENCY_PREFIX" ]]; then
      sudo_run /sbin/ldconfig
    fi
    return
  fi
  if [[ -z "$LEGACY_BUILD_DIR" ]]; then
    echo "No ownership manifest exists at $INSTALL_MANIFEST." >&2
    echo "For a pre-manifest install, rerun with --uninstall --legacy-build-dir PATH after verifying the exact old build directory." >&2
    return 2
  fi

  local legacy_root
  [[ ! -L "$LEGACY_BUILD_DIR" ]] || {
    echo "Legacy build path may not be a symlink: $LEGACY_BUILD_DIR" >&2
    return 2
  }
  legacy_root="$(realpath -e -- "$LEGACY_BUILD_DIR")"
  case "$legacy_root" in
    "$ROOT"|"$ROOT"/*)
      echo "Legacy build directory must be outside the source checkout: $legacy_root" >&2
      return 2
      ;;
  esac
  [[ -f "$legacy_root/c4che/_cache.py" ]] && compgen -G "$legacy_root/.wafpickle-*" >/dev/null || {
    echo "Not a configured NDNSF build directory: $legacy_root" >&2
    return 2
  }
  local -a legacy_python_packages=(
    ndnsf py-repoclient ndnsf-distributed-inference ndnsf-di-core ndnsf-di-sdk
    ndnsf-di-planner ndnsf-di-app ndnsf-di-ops
  )
  manifest_tool verify-legacy-python \
    --build-dir "$legacy_root" --packages "${legacy_python_packages[@]}"
  [[ -f "$legacy_root/libndn-service-framework.so" && \
     -f "$legacy_root/libndnsf-distributed-inference.so" ]] || {
    echo "Legacy NDNSF build outputs are missing; refusing Waf uninstall" >&2
    return 1
  }
  if [[ -f "$GLOBAL_LIBRARY_DIR/libndn-service-framework.so.0.1.0" && \
        -f "$GLOBAL_LIBRARY_DIR/libndnsf-distributed-inference.so" ]]; then
    cmp -s "$legacy_root/libndn-service-framework.so" \
      "$GLOBAL_LIBRARY_DIR/libndn-service-framework.so.0.1.0" || {
      echo "Installed NDNSF Core library differs from the supplied legacy build; refusing cleanup" >&2
      return 1
    }
    cmp -s "$legacy_root/libndnsf-distributed-inference.so" \
      "$GLOBAL_LIBRARY_DIR/libndnsf-distributed-inference.so" || {
      echo "Installed NDNSF DI library differs from the supplied legacy build; refusing cleanup" >&2
      return 1
    }
    echo "==> Removing only the legacy build's Waf install targets"
    refresh_global_pkg_config_path
    sudo_run env -u PKG_CONFIG_LIBDIR -u PYTHONPATH -u PYTHONHOME \
      PATH="$SYSTEM_PATH" PKG_CONFIG_PATH="$GLOBAL_PKG_CONFIG_PATH" \
      NDNSF_SKIP_DEV_PIP_INSTALL=1 \
      "$PYTHON_BIN" ./waf --out="$legacy_root" --onnx-prefix="$GLOBAL_ONNX_PREFIX" uninstall
  elif [[ ! -e "$GLOBAL_LIBRARY_DIR/libndn-service-framework.so.0.1.0" && \
          ! -e "$GLOBAL_LIBRARY_DIR/libndnsf-distributed-inference.so" ]]; then
    echo "==> Legacy Waf targets are already absent; continuing the interrupted uninstall"
  else
    echo "Only part of the legacy Waf libraries remains; refusing ambiguous cleanup" >&2
    return 1
  fi
  echo "==> Removing the eight Python distributions proven to come from that build's wheel stage"
  sudo_run env PYTHONNOUSERSITE=1 PIP_BREAK_SYSTEM_PACKAGES=1 \
    "$PYTHON_BIN" -m pip --isolated uninstall --break-system-packages -y \
    "${legacy_python_packages[@]}"
  sudo_run /sbin/ldconfig
  echo "==> Legacy NDNSF install removed. Reused NDN/ONNX/system dependencies were left untouched."
}

stage_python_wheel_sources() {
  local stage_root="$1"
  shift
  local repository_copy="$stage_root/repository"
  local package relative staged relative_parent
  local repository_snapshot_needed=0
  local package_index=0
  local -a staged_packages=()
  local -a source_includes=()

  for package in "$@"; do
    case "$package" in
      "$ROOT"/*) repository_snapshot_needed=1 ;;
    esac
  done
  if (( repository_snapshot_needed )); then
    mkdir -p -- "$repository_copy"
    # Preserve the shared source layout needed by the wrappers and split DI
    # packages. Ancestors permit traversal without copying unrelated trees.
    source_includes=(
      --include='/*.h' --include='/*.hpp' --include='/README*' --include='/LICENSE*'
      --include='/pyproject.toml' --include='/setup.cfg' --include='/wscript'
      --include='/ndn-service-framework/***'
      --include='/NDNSF-DistributedRepo/'
      --include='/NDNSF-DistributedRepo/include/***'
      --include='/NDNSF-DistributedRepo/src/***'
      --include='/NDNSF-DistributedInference/'
      --include='/NDNSF-DistributedInference/ndnsf_di_launcher.py'
      --include='/NDNSF-DistributedInference/cpp/***'
      --include='/NDNSF-DistributedInference/ndnsf_distributed_inference/***'
      --include='/packaging/' --include='/packaging/ndnsf-di-container/'
      --include='/packaging/ndnsf-di-container/lib/'
      --include='/packaging/ndnsf-di-container/lib/allocation_topology.py'
      --include='/packaging/ndnsf-di-container/lib/adapters/'
      --include='/packaging/ndnsf-di-container/lib/adapters/__init__.py'
      --include='/packaging/ndnsf-di-container/lib/adapters/base.py'
      --include='/packaging/ndnsf-di-container/lib/adapters/slurm_apptainer.py'
      --include='/Experiments/' --include='/Experiments/TigerCluster/'
      --include='/Experiments/TigerCluster/adapters/'
      --include='/Experiments/TigerCluster/adapters/slurm-apptainer/'
      --include='/Experiments/TigerCluster/adapters/slurm-apptainer/scripts/'
      --include='/Experiments/TigerCluster/adapters/slurm-apptainer/scripts/run-allocation-topology.sh'
      --include='/Experiments/TigerCluster/adapters/slurm-apptainer/scripts/configure-allocation-routes.sh'
      --include='/Experiments/TigerCluster/adapters/slurm-apptainer/scripts/run-container.sh'
      --include='/Experiments/TigerCluster/adapters/slurm-apptainer/scripts/stage-sif.sh'
      --include='/Experiments/TigerCluster/adapters/slurm-apptainer/scripts/validate-local-sif-build-record.py'
      --include='/Experiments/TigerCluster/runtime/'
      --include='/Experiments/TigerCluster/runtime/processes.py'
    )
    for package in "$@"; do
      case "$package" in
        "$ROOT"/*)
          relative="${package#"$ROOT"/}"
          source_includes+=("--include=/$relative/***")
          relative_parent="$relative"
          while [[ "$relative_parent" == */* ]]; do
            relative_parent="${relative_parent%/*}"
            source_includes+=("--include=/$relative_parent/")
          done
          ;;
      esac
    done
    # Setuptools' PEP 517 wheel builds write build/lib into the source tree.
    # Keep cross-directory package sources and local edits, while excluding
    # generated binaries and unrelated runtime/document trees. Unanchored
    # directory patterns cover both repository-root and nested build output.
    rsync -a \
      --exclude='.git/' --exclude='build/' --exclude='/build*/' \
      --exclude='__pycache__/' --exclude='*.egg-info/' \
      --exclude='/docs/' --exclude='/specs/' --exclude='/results/' \
      --exclude='.[!.]*/' \
      --exclude='/models/' --exclude='/dependencies/' \
      --exclude='*.o' --exclude='*.a' --exclude='*.so' --exclude='*.so.*' \
      --exclude='*.pyc' --exclude='*.pyo' \
      "${source_includes[@]}" --exclude='*' \
      "$ROOT/" "$repository_copy/"
  fi

  for package in "$@"; do
    case "$package" in
      "$ROOT"/*)
        relative="${package#"$ROOT"/}"
        staged="$repository_copy/$relative"
        ;;
      *)
        staged="$stage_root/external/$package_index/$(basename -- "$package")"
        mkdir -p -- "$(dirname -- "$staged")"
        rsync -a \
          --exclude='build/' --exclude='__pycache__/' \
          --exclude='*.egg-info/' \
          "$package/" "$staged/"
        ;;
    esac
    [[ -f "$staged/pyproject.toml" || -f "$staged/setup.py" ]] || {
      echo "Python wheel source is missing its build definition: $package" >&2
      return 2
    }
    staged_packages+=("$staged")
    package_index=$((package_index + 1))
  done

  PYTHON_WHEEL_INPUTS=("${staged_packages[@]}")
}

prepare_installer_pip() {
  local stage="$1" help interpreter="$PYTHON_BIN"
  local -a clean=(env -u PYTHONPATH -u PYTHONHOME PYTHONNOUSERSITE=1)
  pip_bootstrap_env=()
  if ! help="$("${clean[@]}" "$PYTHON_BIN" -m pip --isolated help install 2>/dev/null)"; then
    # Focal's distro pip can fail before parsing options when a separately
    # installed cryptography conflicts with its system pyOpenSSL.
    echo '==> Bootstrapping pip without the system site packages'
    run "$PYTHON_BIN" -I -m venv "$stage/bootstrap-venv"
    interpreter="$stage/bootstrap-venv/bin/python"
  fi
  if [[ "$help" == *--break-system-packages* ]]; then
    return
  fi
  # Ubuntu 20.04's apt pip rejects newer wheel tags and lacks the install
  # option used below. Keep the bootstrap private to this installer stage.
  run_bounded "${clean[@]}" "$interpreter" -m pip --isolated install \
    --no-cache-dir --no-deps --target "$stage" 'pip==25.0.1'
  pip_bootstrap_env=("PYTHONPATH=$stage")
}

pip_install() (
  local wheel_dir package
  local -a pip_bootstrap_env=()
  local -a python_distributions=(
    ndnsf py-repoclient ndnsf-distributed-inference ndnsf-di-core ndnsf-di-sdk
    ndnsf-di-planner ndnsf-di-app ndnsf-di-ops
  )
  for package in "$@"; do
    if [[ "$package" == "$ROOT/NDNSF-DistributedInference/packaging/python/adapters/onnx" ]]; then
      python_distributions+=(ndnsf-di-adapter-onnx)
    fi
  done
  wheel_dir="$(mktemp -d -t ndnsf-wheels.XXXXXXXX)"
  trap 'rm -rf -- "$wheel_dir"' EXIT
  stage_python_wheel_sources "$wheel_dir/source-tree" "$@"
  prepare_installer_pip "$wheel_dir/pip"
  # Compile bindings as the caller, then install wheels into system Python.
  run_bounded env -u CFLAGS -u CXXFLAGS -u CPPFLAGS -u LDFLAGS \
    -u LD_LIBRARY_PATH -u LIBRARY_PATH -u CPATH -u C_INCLUDE_PATH \
    -u CPLUS_INCLUDE_PATH -u LDSHARED -u PKG_CONFIG_LIBDIR \
    -u PYTHONPATH -u PYTHONHOME \
    PATH="$SYSTEM_PATH" PKG_CONFIG_PATH="$RUNTIME_LIBRARY_DIR/pkgconfig:$GLOBAL_PKG_CONFIG_PATH" \
    NDNSF_RUNTIME_PREFIX="$RUNTIME_PREFIX" \
    NDNSF_NAC_ABE_PREFIX="$NAC_SDK_PREFIX" \
    NDNSF_GLOBAL_NATIVE_DIGESTS="$NDNSF_GLOBAL_NATIVE_DIGESTS" \
    CC=/usr/bin/gcc-10 CXX=/usr/bin/g++-10 PYTHONNOUSERSITE=1 "${pip_bootstrap_env[@]}" \
    "$PYTHON_BIN" -m pip --isolated wheel --wheel-dir "$wheel_dir" \
    "${PYTHON_WHEEL_INPUTS[@]}"
  manifest_tool --privileged snapshot-python \
    --manifest "$INSTALL_MANIFEST" --python "$PYTHON_BIN" \
    --packages "${python_distributions[@]}"
  sudo_run env -u PYTHONPATH -u PYTHONHOME PYTHONNOUSERSITE=1 \
    PIP_BREAK_SYSTEM_PACKAGES=1 "${pip_bootstrap_env[@]}" \
    "$PYTHON_BIN" -m pip --isolated install --break-system-packages \
    --no-index --no-deps \
    --force-reinstall "$wheel_dir"/*.whl
  manifest_tool --privileged record-python \
    --manifest "$INSTALL_MANIFEST" --python "$PYTHON_BIN" --after-reinstall \
    --packages "${python_distributions[@]}"
)

require_host_profile() {
  local ID VERSION_ID
  . /etc/os-release
  if [[ "$ID" != ubuntu || ( "$VERSION_ID" != 20.04 && "$VERSION_ID" != 22.04 && "$VERSION_ID" != 26.04 ) || "$(uname -m)" != x86_64 ]]; then
    echo 'Supported host profiles: Ubuntu 20.04, 22.04 or 26.04 x86_64; no system changes made.' >&2
    exit 2
  fi
  if [[ "$(readlink -f "$PYTHON_BIN")" != "$(readlink -f /usr/bin/python3)" ]]; then
    echo 'Use /usr/bin/python3; venv/custom Python is not the system installation target.' >&2
    exit 2
  fi
  # Resolve symlink-based venvs to the actual system invocation path as well.
  PYTHON_BIN=/usr/bin/python3
  HOST_UBUNTU_VERSION="$VERSION_ID"
  select_global_boost
}

check_waf_inventory() {
  refresh_global_pkg_config_path
  env -u PKG_CONFIG_LIBDIR -u NDNSF_TOKENIZER_BRIDGE_ARCHIVE \
    PKG_CONFIG_PATH="$GLOBAL_PKG_CONFIG_PATH" \
    PATH="$SYSTEM_PATH" "$PYTHON_BIN" "$ROOT/scripts/configure_dependencies.py" \
    "$@" --onnx-prefix "$GLOBAL_ONNX_PREFIX" --nac-abe-prefix "$NAC_SDK_PREFIX" \
    --components "$NATIVE_COMPONENT_PROFILE"
}

native_runtime_rpath() {
  local paths="" directory sdk_lib=""
  if [[ -n "$NAC_SDK_PREFIX" && "$NAC_SDK_PREFIX" != "$GLOBAL_DEPENDENCY_PREFIX" ]]; then
    sdk_lib="$NAC_SDK_PREFIX/lib"
  fi
  for directory in "$sdk_lib" "$RUNTIME_LIBRARY_DIR" "$GLOBAL_LIBRARY_DIR"; do
    if [[ -n "$directory" && ":$paths:" != *":$directory:"* ]]; then
      paths+="${paths:+:}$directory"
    fi
  done
  printf '%s' "$paths"
}

run_waf_clean() {
  refresh_global_pkg_config_path
  local -a waf_args=("$@")
  local profile=stack-native-build runtime_rpath
  runtime_rpath="$(native_runtime_rpath)"
  # Only an explicitly requested private-SDK driver needs an ndn-cxx source pin.
  local ndncxx_source_tree="${NDNSF_NDN_CXX_SOURCE_TREE:-}"
  if [[ "${waf_args[0]:-}" == "configure" ]]; then
    profile=stack-native-configure
    # Keep native outputs separate from the external SDK search roots.
    waf_args+=("--prefix=$RUNTIME_PREFIX" "--libdir=$RUNTIME_LIBRARY_DIR"
      "--components=$NATIVE_COMPONENT_PROFILE")
    [[ -z "$NAC_SDK_PREFIX" ]] || waf_args+=("--nac-abe-prefix=$NAC_SDK_PREFIX")
    if [[ "$RUN_WAF_CONFIGURE" == auto ]] &&
        "$PYTHON_BIN" "$BUILD_STORAGE" configured --build-dir "$NATIVE_BUILD_DIR" \
          --cxx "${CXX:-}" --runtime-rpath "$runtime_rpath" -- \
          "${waf_args[@]:1}" "--onnx-prefix=$GLOBAL_ONNX_PREFIX"; then
      echo "==> Reusing configured Waf state in $NATIVE_BUILD_DIR"
      return 0
    fi
  elif [[ "${waf_args[0]:-}" == "install" ]]; then
    profile=stack-native-stage
  fi
  # The top-level configure/build sees only canonical global pkg-config roots;
  # this includes NDN-CXX's valid /usr/local/lib64 installation.
  run_bounded "$PYTHON_BIN" "$BUILD_STORAGE" run --build-dir "$NATIVE_BUILD_DIR" \
    --profile "$profile" --jobs "$JOBS" "${native_storage_prefix[@]}" -- env \
    -u PKG_CONFIG_LIBDIR \
    -u CFLAGS -u CXXFLAGS -u CPPFLAGS -u LDFLAGS \
    -u LD_LIBRARY_PATH -u LIBRARY_PATH -u CPATH \
    -u C_INCLUDE_PATH -u CPLUS_INCLUDE_PATH -u LDSHARED -u WAFDIR \
    -u PKGCONFIG -u LD -u AR -u AS -u RANLIB -u NM -u STRIP \
    -u OBJCOPY -u OBJDUMP -u READELF \
    -u BOOST_ROOT -u BOOST_INCLUDEDIR -u BOOST_LIBRARYDIR \
    PATH="$SYSTEM_PATH" PKGCONFIG="$PKG_CONFIG_BIN" WAFLOCK=.lock-waf_linux_build \
    PKG_CONFIG_PATH="$GLOBAL_PKG_CONFIG_PATH" \
    CC="${CC:-/usr/bin/gcc}" CXX="${CXX:-/usr/bin/g++}" LD=/usr/bin/ld \
    AR=/usr/bin/ar AS=/usr/bin/as RANLIB=/usr/bin/ranlib \
    NM=/usr/bin/nm STRIP=/usr/bin/strip \
    NDNSF_LIBRARY_DIR="$RUNTIME_LIBRARY_DIR" \
    NDNSF_RUNTIME_RPATH="$runtime_rpath" \
    NDNSF_NDN_CXX_SOURCE_TREE="$ndncxx_source_tree" \
    "$PYTHON_BIN" ./waf \
    --out="$NATIVE_BUILD_DIR" --onnx-prefix="$GLOBAL_ONNX_PREFIX" "${waf_args[@]}"
}

prepare_build_dir() {
  local existed=0 temp_dir raw_build directory_mode
  local -a marker_mode=()
  (( ! DEPS_ONLY )) || marker_mode+=(--dependencies-only)
  if [[ -z "$BUILD_DIR" ]]; then
    [[ "$REUSE_BUILD_DIR" == 0 ]] || {
      echo 'NDNSF_REUSE_BUILD_DIR=1 requires NDNSF_BUILD_DIR to name an existing build directory' >&2
      exit 2
    }
    case "$(stat -f -c %T /tmp)" in
      tmpfs|ramfs) echo 'Default SDK scratch needs disk-backed /tmp; set NDNSF_BUILD_DIR explicitly.' >&2; exit 2 ;;
    esac
    BUILD_DIR="/tmp/ndnsf-stack-sdk-$UID-$(printf '%s' "$ROOT" | sha256sum | cut -c1-12)"
    DEFAULT_BUILD_SCRATCH=1
    REUSE_BUILD_DIR=1
  fi
  if [[ -n "$BUILD_DIR" ]]; then
    raw_build="$BUILD_DIR"
    while [[ "$raw_build" == */ && "$raw_build" != / ]]; do raw_build="${raw_build%/}"; done
    if [[ -L "$raw_build" ]]; then
      echo "build directory may not be a symlink: $BUILD_DIR" >&2
      exit 2
    fi
    BUILD_DIR="$(realpath -m -- "$BUILD_DIR")"
    case "$BUILD_DIR" in
      "$ROOT/build")
        # Maintained in-checkout host output tree (see AGENTS.md).
        ;;
      "$ROOT"|"$ROOT"/*)
        echo "Build artifacts must stay outside the repository: $BUILD_DIR" >&2
        exit 2
        ;;
    esac
    if [[ -e "$BUILD_DIR" || -L "$BUILD_DIR" ]]; then
      if (( DEFAULT_BUILD_SCRATCH )); then
        [[ "$(stat -c %u "$BUILD_DIR")" == "$UID" ]] || {
          echo "Default SDK scratch is not owned by this user: $BUILD_DIR" >&2; exit 2;
        }
        directory_mode="$(stat -c %a "$BUILD_DIR")"
        (( (8#$directory_mode & 0022) == 0 )) || {
          echo "Default SDK scratch is writable by another user/group: $BUILD_DIR" >&2; exit 2;
        }
      fi
      [[ "$REUSE_BUILD_DIR" == 1 && -d "$BUILD_DIR" && ! -L "$BUILD_DIR" ]] || {
        echo "Build directory already exists; refusing to reuse it without NDNSF_REUSE_BUILD_DIR=1: $BUILD_DIR" >&2
        exit 2
      }
      existed=1
      manifest_tool build-marker \
        --build-dir "$BUILD_DIR" --root "$ROOT" --verify "${marker_mode[@]}"
    else
      mkdir -p -m 700 -- "$BUILD_DIR"
    fi
  fi
  if (( ! existed )); then
    manifest_tool build-marker \
      --build-dir "$BUILD_DIR" --root "$ROOT"
  fi
  exec 8>"$BUILD_DIR/.ndnsf-stack-purpose.lock"
  flock -n 8 || { echo "SDK scratch is active: $BUILD_DIR" >&2; exit 75; }
  temp_dir="$(realpath -m -- "${NDNSF_TMPDIR:-$BUILD_DIR/tmp}")"
  if [[ "$BUILD_DIR" == "$NATIVE_BUILD_DIR" && -z "${NDNSF_TMPDIR:-}" ]]; then
    temp_dir="$NATIVE_BUILD_DIR/tmp"
  fi
  case "$temp_dir" in
    "$NATIVE_BUILD_DIR/tmp") ;;
    "$ROOT"|"$ROOT"/*)
      echo "Temporary files must stay outside the source checkout: $temp_dir" >&2
      exit 2
      ;;
  esac
  mkdir -p -- "$temp_dir"
  export TMPDIR="$temp_dir"
  echo "==> External temporary directory: $TMPDIR"
  echo "==> External build/log root: $BUILD_DIR"
}

release_default_sdk_scratch() {
  if (( DEFAULT_BUILD_SCRATCH )); then
    local retained
    for retained in "$DEPS_DIR" "$LOCK_FILE" "$RUNTIME_PREFIX" \
                    "${NDNSF_NDN_CXX_SOURCE_TREE:-}"; do
      [[ -n "$retained" ]] || continue
      retained="$(realpath -m -- "$retained")"
      case "$retained" in
        "$BUILD_DIR"|"$BUILD_DIR"/*)
          echo "==> Retaining SDK scratch containing an explicit input/install path: $retained"
          return 0 ;;
      esac
    done
    manifest_tool build-marker --build-dir "$BUILD_DIR" --root "$ROOT" --verify
    if [[ -d "$BUILD_DIR/waf-dependencies" ]]; then
      echo "==> Retaining incremental dependency objects in $BUILD_DIR/waf-dependencies"
      return 0
    fi
    rm -rf -- "$BUILD_DIR"
  fi
}

require_system_toolchain() {
  local tool
  select_global_boost || true
  require_global_boost
  for tool in gcc g++ gcc-10 g++-10 ld ar as ranlib nm strip readelf "$PKG_CONFIG_BIN"; do
    if [[ "$tool" == /* ]]; then
      [[ -x "$tool" ]] || { echo "Missing canonical host tool: $tool" >&2; exit 1; }
    else
      [[ -x "/usr/bin/$tool" ]] || { echo "Missing canonical host tool: /usr/bin/$tool" >&2; exit 1; }
    fi
  done
}

has_global_boost() {
  local version_line library path resolved soname
  [[ -n "$BOOST_INCLUDE_DIR" && -n "$BOOST_LIBRARY_DIR" && -n "$BOOST_VERSION_NUMBER" ]] || return 1
  if [[ ! -f "$BOOST_INCLUDE_DIR/boost/version.hpp" ]]; then
    return 1
  fi
  version_line="$(/usr/bin/grep -E '^#define[[:space:]]+BOOST_VERSION[[:space:]]+' \
    "$BOOST_INCLUDE_DIR/boost/version.hpp" | /usr/bin/awk '{print $3}' | /usr/bin/head -n 1)"
  if [[ "$version_line" != "$BOOST_VERSION_NUMBER" ]]; then
    return 1
  fi
  local libraries=(libboost_filesystem.so libboost_unit_test_framework.so)
  if [[ "$BOOST_VERSION_NUMBER" == 107100 ]]; then
    libraries+=(libboost_system.so)
  fi
  for library in "${libraries[@]}"; do
    path="$BOOST_LIBRARY_DIR/$library"
    if [[ ! -e "$path" ]]; then
      return 1
    fi
    resolved="$(/usr/bin/readlink -f "$path" 2>/dev/null || true)"
    if [[ "$resolved" != "$BOOST_LIBRARY_DIR/"* ]]; then
      return 1
    fi
    soname="${library}.${BOOST_VERSION_STRING}"
    if ! /usr/bin/readelf -d "$resolved" 2>/dev/null |
        /usr/bin/grep -Fq "Library soname: [$soname]"; then
      return 1
    fi
  done
  return 0
}

select_global_boost() {
  local selection
  if [[ -f "$ROOT/scripts/host_profile.py" ]]; then
    selection="$("$PYTHON_BIN" "$ROOT/scripts/host_profile.py" "$HOST_UBUNTU_VERSION")" || return 1
  elif [[ "$HOST_UBUNTU_VERSION" == 20.04 ]]; then
    # Restore the established host profile when the optional helper is absent.
    # require_global_boost still verifies the installed headers and libraries.
    selection=$'/usr/include\t/usr/lib/x86_64-linux-gnu\t107100\t1.71.0'
  else
    echo "Missing scripts/host_profile.py for Ubuntu $HOST_UBUNTU_VERSION" >&2
    return 1
  fi
  IFS=$'\t' read -r BOOST_INCLUDE_DIR BOOST_LIBRARY_DIR BOOST_VERSION_NUMBER BOOST_VERSION_STRING <<< "$selection"
}

refresh_global_pkg_config_path() {
  local candidate
  GLOBAL_PKG_CONFIG_PATH=""
  for candidate in \
      "${NAC_SDK_PREFIX:+$NAC_SDK_PREFIX/lib/pkgconfig}" \
      /usr/local/lib/pkgconfig /usr/local/lib64/pkgconfig \
      /opt/onnxruntime/lib/pkgconfig /opt/onnxruntime-1.26.0/lib/pkgconfig; do
    [[ -d "$candidate" ]] || continue
    [[ ":$GLOBAL_PKG_CONFIG_PATH:" != *":$candidate:"* ]] || continue
    GLOBAL_PKG_CONFIG_PATH="${GLOBAL_PKG_CONFIG_PATH:+$GLOBAL_PKG_CONFIG_PATH:}$candidate"
  done
}

pkg_config() {
  refresh_global_pkg_config_path
  env -u PKG_CONFIG_LIBDIR PKG_CONFIG_PATH="$GLOBAL_PKG_CONFIG_PATH" \
    "$PKG_CONFIG_BIN" "$@"
}

select_nac_sdk() {
  local arg
  NAC_SDK_PREFIX="$("$PYTHON_BIN" "$SOURCE_HELPER" sdk-prefix \
    --lock "$LOCK_FILE" --name NAC-ABE --prefix "$GLOBAL_DEPENDENCY_PREFIX")" || return 1
  for arg in "${WAF_CONFIGURE_ARGS[@]}"; do
    case "$arg" in
      --nac-abe-prefix)
        echo 'The stack installer selects the locked NAC SDK; omit --nac-abe-prefix.' >&2
        return 1 ;;
      --nac-abe-prefix=*)
        [[ "$arg" == "--nac-abe-prefix=$NAC_SDK_PREFIX" ]] || {
          echo 'NAC prefix differs from the SDK selected by the source lock.' >&2
          return 1
        } ;;
    esac
  done
  refresh_global_pkg_config_path
}

verify_nac_sdk() {
  local selected
  [[ -n "$NAC_SDK_PREFIX" ]] || return 1
  is_pkg_installed libnac-abe "$MIN_NACABE_VERSION" || return 1
  selected="$(pkg_config --variable=prefix libnac-abe)" || return 1
  [[ "$(readlink -f "$selected")" == "$(readlink -f "$NAC_SDK_PREFIX")" ]] || return 1
  "$PYTHON_BIN" "$SOURCE_HELPER" check --lock "$LOCK_FILE" --name NAC-ABE \
    --prefix "$NAC_SDK_PREFIX" --upstream-prefix "$GLOBAL_DEPENDENCY_PREFIX" || return 1
  refresh_global_pkg_config_path
  env -u PKG_CONFIG_LIBDIR PKG_CONFIG_PATH="$GLOBAL_PKG_CONFIG_PATH" \
    "$PYTHON_BIN" "$SOURCE_HELPER" probe-api --lock "$LOCK_FILE" \
    --name NAC-ABE --prefix "$NAC_SDK_PREFIX"
}

global_pkg_library_path() {
  local package="$1" library="$2" libdir
  libdir="$(pkg_config --variable=libdir "$package" 2>/dev/null)" || return 1
  [[ -n "$libdir" ]] || return 1
  printf '%s/%s\n' "$libdir" "$library"
}

has_global_sdk_pkg() {
  local package="$1" minimum="$2" library="$3"
  local version prefix libdir path resolved
  pkg_config --exists "$package" || return 1
  version="$(pkg_config --modversion "$package" 2>/dev/null)" || return 1
  [[ "$(printf '%s\n' "$minimum" "$version" | /usr/bin/sort -V | /usr/bin/head -n 1)" == "$minimum" ]] || return 1
  prefix="$(pkg_config --variable=prefix "$package" 2>/dev/null)" || return 1
  is_global_sdk_prefix "$prefix" || return 1
  libdir="$(pkg_config --variable=libdir "$package" 2>/dev/null)" || return 1
  path="$libdir/$library"
  resolved="$(/usr/bin/readlink -f "$path" 2>/dev/null || true)"
  [[ -f "$path" ]] && is_global_sdk_prefix "$resolved" || return 1
  require_global_pkg_flags "$package" >/dev/null 2>&1
}

require_global_boost() {
  local version_line
  if ! has_global_boost; then
    version_line="$(/usr/bin/grep -E '^#define[[:space:]]+BOOST_VERSION[[:space:]]+' \
      "$BOOST_INCLUDE_DIR/boost/version.hpp" 2>/dev/null | /usr/bin/awk '{print $3}' | /usr/bin/head -n 1 || true)"
    if [[ ! -f "$BOOST_INCLUDE_DIR/boost/version.hpp" ]]; then
      echo "Installed Boost headers are missing: $BOOST_INCLUDE_DIR/boost/version.hpp" >&2
    elif [[ "$version_line" != "$BOOST_VERSION_NUMBER" ]]; then
      echo "Installed Boost version is ${version_line:-unknown}; expected $BOOST_VERSION_NUMBER" >&2
    else
      echo "Installed Boost libraries are missing or resolve outside $BOOST_LIBRARY_DIR" >&2
    fi
    echo "Install a matching global Boost pair before configuring; no temporary prefix is allowed." >&2
    exit 1
  fi
  echo "==> Global Boost $BOOST_VERSION_STRING ($BOOST_INCLUDE_DIR, $BOOST_LIBRARY_DIR)"
}

is_global_sdk_prefix() {
  local raw="$1"
  local resolved
  resolved="$(/usr/bin/readlink -f "$raw" 2>/dev/null || true)"
  local root
  for root in "${GLOBAL_SDK_ROOTS[@]}"; do
    root="$(/usr/bin/readlink -f "$root" 2>/dev/null || true)"
    if [[ -n "$resolved" && ( "$resolved" == "$root" || "$resolved" == "$root"/* ) ]]; then
      return 0
    fi
  done
  return 1
}

require_global_sdk_pkg() {
  local package="$1"
  local minimum="$2"
  local library="$3"
  local version prefix
  if ! pkg_config --exists "$package"; then
    echo "Global SDK dependency is missing: $package >= $minimum" >&2
    echo "Install/rebuild it globally before continuing; no checkout or temporary prefix is allowed." >&2
    exit 1
  fi
  version="$(pkg_config --modversion "$package" 2>/dev/null || true)"
  if [[ "$(printf '%s\n' "$minimum" "$version" | /usr/bin/sort -V | /usr/bin/head -n 1)" != "$minimum" ]]; then
    echo "Global SDK dependency is too old: $package $version (need >= $minimum)" >&2
    echo "Install/rebuild it globally; do not point the build at a temporary prefix." >&2
    exit 1
  fi
  prefix="$(pkg_config --variable=prefix "$package" 2>/dev/null || true)"
  if ! is_global_sdk_prefix "$prefix"; then
    echo "$package resolves outside the declared global SDK roots: $prefix" >&2
    exit 1
  fi
  require_global_pkg_flags "$package"
  local libdir library_path resolved_library
  libdir="$(pkg_config --variable=libdir "$package" 2>/dev/null || true)"
  library_path="$libdir/$library"
  resolved_library="$(/usr/bin/readlink -f "$library_path" 2>/dev/null || true)"
  if [[ -z "$libdir" ]] || ! is_global_sdk_prefix "$libdir" || \
     [[ ! -e "$library_path" ]] || ! is_global_sdk_prefix "$resolved_library"; then
    echo "Global SDK library is missing or outside its prefix: $libdir/$library" >&2
    exit 1
  fi
  echo "==> Global SDK dependency $package $version ($prefix)"
}

global_dependency_identity_receipt() {
  local ndncxx_libdir ndnsd_libdir ndnsvs_libdir nacabe_libdir onnx_libdir
  ndncxx_libdir="$(pkg_config --variable=libdir libndn-cxx 2>/dev/null || true)"
  ndnsd_libdir="$(pkg_config --variable=libdir ndnsd 2>/dev/null || true)"
  ndnsvs_libdir="$(pkg_config --variable=libdir libndn-svs 2>/dev/null || true)"
  nacabe_libdir="$(pkg_config --variable=libdir libnac-abe 2>/dev/null || true)"
  onnx_libdir=""
  if (( NDNSF_INSTALL_DI )); then
    onnx_libdir="$(pkg_config --variable=libdir onnxruntime 2>/dev/null || true)"
  fi
  if [[ -z "$ndncxx_libdir" || -z "$ndnsd_libdir" || -z "$ndnsvs_libdir" || \
        -z "$nacabe_libdir" ]] || { (( NDNSF_INSTALL_DI )) && [[ -z "$onnx_libdir" ]]; }; then
    echo "Cannot determine a global dependency library directory" >&2
    return 1
  fi
  "$PYTHON_BIN" - "$ndncxx_libdir" "$ndnsd_libdir" "$ndnsvs_libdir" \
    "$nacabe_libdir" "$GLOBAL_LIBRARY_DIR" "$onnx_libdir" "$NDNSF_INSTALL_DI" "$GLOBAL_IDENTITY_FILE" <<'PY'
import hashlib
import json
import pathlib
import re
import subprocess
import sys

ndncxx_root, ndnsd_root, ndnsvs_root, nacabe_root = map(pathlib.Path, sys.argv[1:5])
openabe_root = pathlib.Path(sys.argv[5])
onnx_root = pathlib.Path(sys.argv[6])
paths = {
    "libndn-cxx.so": ndncxx_root / "libndn-cxx.so",
    "libndnsd.so": ndnsd_root / "libndnsd.so",
    "libndn-svs.so": ndnsvs_root / "libndn-svs.so",
    "libnac-abe.so": nacabe_root / "libnac-abe.so",
    "libopenabe.so": openabe_root / "libopenabe.so",
    "libonnxruntime.so": onnx_root / "libonnxruntime.so",
}
if sys.argv[7] == '0':
    paths.pop('libonnxruntime.so')
entries = {}
try:
    prior = json.loads(pathlib.Path(sys.argv[8]).read_text(encoding='utf-8'))
    if isinstance(prior, dict) and prior.get('schema') == 1 and isinstance(prior.get('libraries'), dict):
        entries.update(prior['libraries'])
except (OSError, ValueError):
    pass
for name, path in paths.items():
    if not path.is_file():
        raise SystemExit(f"missing global dependency library: {path}")
    resolved = path.resolve()
    output = subprocess.check_output(
        ["/usr/bin/readelf", "-d", str(resolved)], text=True)
    match = re.search(r"Library soname: \[([^]]+)\]", output)
    entries[name] = {
        "path": str(path),
        "realpath": str(resolved),
        "sha256": hashlib.sha256(resolved.read_bytes()).hexdigest(),
        "soname": match.group(1) if match else "",
    }
print(json.dumps({"schema": 1, "libraries": entries}, sort_keys=True))
PY
}

write_global_dependency_identity() {
  local receipt stage
  receipt="$(global_dependency_identity_receipt)" || exit 1
  stage="$(mktemp -d "$BUILD_DIR/global-identity-stage.XXXXXXXX")"
  mkdir -p -- "$stage/share/ndnsf"
  printf '%s\n' "$receipt" > "$stage/share/ndnsf/global-dependency-identity.json"
  install_manifest_tree "$stage" "$GLOBAL_DEPENDENCY_PREFIX" global-dependency-identity
  rm -rf -- "$stage"
  echo "==> Global dependency identity receipt: $GLOBAL_IDENTITY_FILE"
}

require_global_dependency_identity() {
  local ndncxx_libdir ndnsd_libdir ndnsvs_libdir nacabe_libdir onnx_libdir
  [[ -f "$GLOBAL_IDENTITY_FILE" ]] || {
    echo "Global dependency identity receipt is missing: $GLOBAL_IDENTITY_FILE" >&2
    echo "Run the installer to install/rebuild the global dependency closure." >&2
    exit 1
  }
  ndncxx_libdir="$(pkg_config --variable=libdir libndn-cxx 2>/dev/null || true)"
  ndnsd_libdir="$(pkg_config --variable=libdir ndnsd 2>/dev/null || true)"
  ndnsvs_libdir="$(pkg_config --variable=libdir libndn-svs 2>/dev/null || true)"
  nacabe_libdir="$(pkg_config --variable=libdir libnac-abe 2>/dev/null || true)"
  onnx_libdir=""
  if (( NDNSF_INSTALL_DI )); then
    onnx_libdir="$(pkg_config --variable=libdir onnxruntime 2>/dev/null || true)"
  fi
  "$PYTHON_BIN" - "$GLOBAL_IDENTITY_FILE" "$ndncxx_libdir" "$ndnsd_libdir" \
    "$ndnsvs_libdir" "$nacabe_libdir" "$GLOBAL_LIBRARY_DIR" "$onnx_libdir" "$NDNSF_INSTALL_DI" <<'PY'
import hashlib
import json
import pathlib
import re
import subprocess
import sys

receipt_path = pathlib.Path(sys.argv[1])
ndncxx_root, ndnsd_root, ndnsvs_root, nacabe_root = map(pathlib.Path, sys.argv[2:6])
openabe_root = pathlib.Path(sys.argv[6])
onnx_root = pathlib.Path(sys.argv[7])
try:
    receipt = json.loads(receipt_path.read_text(encoding="utf-8"))
except (OSError, ValueError) as error:
    raise SystemExit(f"cannot read global dependency identity receipt: {error}")
if receipt.get("schema") != 1 or not isinstance(receipt.get("libraries"), dict):
    raise SystemExit(f"invalid global dependency identity receipt: {receipt_path}")
expected_paths = {
    "libndn-cxx.so": ndncxx_root / "libndn-cxx.so",
    "libndnsd.so": ndnsd_root / "libndnsd.so",
    "libndn-svs.so": ndnsvs_root / "libndn-svs.so",
    "libnac-abe.so": nacabe_root / "libnac-abe.so",
    "libopenabe.so": openabe_root / "libopenabe.so",
    "libonnxruntime.so": onnx_root / "libonnxruntime.so",
}
for name, path in expected_paths.items():
    if name == 'libonnxruntime.so' and sys.argv[8] == '0':
        continue
    entry = receipt["libraries"].get(name)
    if not isinstance(entry, dict):
        raise SystemExit(f"identity receipt missing {name}")
    actual = path.resolve()
    if not path.is_file() or str(entry.get("path")) != str(path) or \
            str(entry.get("realpath")) != str(actual):
        raise SystemExit(f"global dependency realpath changed for {name}: {path}")
    digest = hashlib.sha256(actual.read_bytes()).hexdigest()
    if digest != entry.get("sha256"):
        raise SystemExit(f"global dependency digest changed for {name}: {path}")
    output = subprocess.check_output(["/usr/bin/readelf", "-d", str(actual)], text=True)
    match = re.search(r"Library soname: \[([^]]+)\]", output)
    actual_soname = match.group(1) if match else ""
    if actual_soname != entry.get("soname"):
        raise SystemExit(f"global dependency SONAME changed for {name}: {path}")
PY
}

has_global_dependency_identity() {
  require_global_dependency_identity >/dev/null 2>&1
}

has_global_onnx_identity() {
  local onnx_libdir
  [[ -f "$GLOBAL_IDENTITY_FILE" ]] || return 1
  onnx_libdir="$(pkg_config --variable=libdir onnxruntime 2>/dev/null || true)"
  "$PYTHON_BIN" - "$GLOBAL_IDENTITY_FILE" "$onnx_libdir" <<'PY' >/dev/null
import hashlib
import json
import pathlib
import re
import subprocess
import sys

receipt = json.loads(pathlib.Path(sys.argv[1]).read_text(encoding="utf-8"))
entry = receipt.get("libraries", {}).get("libonnxruntime.so")
path = pathlib.Path(sys.argv[2]) / "libonnxruntime.so"
if not isinstance(entry, dict) or str(entry.get("path")) != str(path):
    raise SystemExit(1)
resolved = path.resolve()
if not path.is_file() or str(entry.get("realpath")) != str(resolved):
    raise SystemExit(1)
if not any(str(resolved).startswith(root + "/")
           for root in ("/opt/onnxruntime", "/opt/onnxruntime-1.26.0")):
    raise SystemExit(1)
if hashlib.sha256(resolved.read_bytes()).hexdigest() != entry.get("sha256"):
    raise SystemExit(1)
output = subprocess.check_output(["/usr/bin/readelf", "-d", str(resolved)], text=True)
match = re.search(r"Library soname: \[([^]]+)\]", output)
if (match.group(1) if match else "") != entry.get("soname"):
    raise SystemExit(1)
PY
}

has_ndncxx_ims_lower_bound() {
  local cflags
  cflags="$(pkg_config --cflags libndn-cxx)" || return 1
  "$PYTHON_BIN" - "$cflags" <<'PY'
import os
import shlex
import subprocess
import sys

env = dict(os.environ)
for key in ("CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "GCC_EXEC_PREFIX",
            "COMPILER_PATH", "LIBRARY_PATH", "LD_LIBRARY_PATH"):
    env.pop(key, None)
env["PATH"] = "/usr/bin:/bin:/usr/sbin:/sbin"
source = """
#include <ndn-cxx/ims/in-memory-storage.hpp>
void check(const ndn::InMemoryStorage& storage, const ndn::Name& name) {
  ndn::InMemoryStorage::const_iterator entry = storage.lowerBound(name);
  (void)entry;
}
"""
result = subprocess.run(
    ["/usr/bin/g++-10", "-std=c++17", "-x", "c++", "-fsyntax-only", "-",
     *shlex.split(sys.argv[1])], input=source, text=True, env=env)
raise SystemExit(result.returncode)
PY
}

is_pkg_installed() {
  local package="$1"
  local minimum="${2:-0}"
  local version prefix libdir library library_path resolved_library
  if ! pkg_config --exists "$package"; then
    return 1
  fi
  version="$(pkg_config --modversion "$package" 2>/dev/null)" || return 1
  if [[ "$(printf '%s\n' "$minimum" "$version" | /usr/bin/sort -V | /usr/bin/head -n 1)" != "$minimum" ]]; then
    return 1
  fi
  prefix="$(pkg_config --variable=prefix "$package" 2>/dev/null)" || return 1
  prefix="$(/usr/bin/readlink -f "$prefix" 2>/dev/null || true)"
  [[ "$prefix" == "$GLOBAL_DEPENDENCY_PREFIX" || "$prefix" == "$GLOBAL_DEPENDENCY_PREFIX"/* ]] || return 1
  case "$package" in
    libndn-cxx) library="libndn-cxx.so" ;;
    ndnsd) library="libndnsd.so" ;;
    libndn-svs) library="libndn-svs.so" ;;
    libnac-abe) library="libnac-abe.so" ;;
    *) return 0 ;;
  esac
  libdir="$(pkg_config --variable=libdir "$package" 2>/dev/null)" || return 1
  library_path="$libdir/$library"
  resolved_library="$(/usr/bin/readlink -f "$library_path" 2>/dev/null || true)"
  [[ -f "$library_path" && "$resolved_library" == "$GLOBAL_DEPENDENCY_PREFIX"/* ]] || return 1
  require_global_pkg_flags "$package" >/dev/null 2>&1
}

require_global_pkg_flags() {
  refresh_global_pkg_config_path
  "$PYTHON_BIN" - "$GLOBAL_PKG_CONFIG_PATH" "$@" <<'PY'
import os
import pathlib
import shlex
import subprocess
import sys

roots = tuple(pathlib.Path(item).resolve()
              for item in ("/usr", "/usr/local", "/lib", "/lib64",
                           "/opt/onnxruntime", "/opt/onnxruntime-1.26.0"))
env = dict(os.environ)
env.pop("PKG_CONFIG_PATH", None)
env.pop("PKG_CONFIG_LIBDIR", None)
env["PKG_CONFIG_PATH"] = sys.argv[1]
env["PATH"] = "/usr/bin:/bin:/usr/sbin:/sbin"

for package in sys.argv[2:]:
    output = subprocess.check_output(
        ["/usr/bin/pkg-config", "--cflags", "--libs", package], env=env, text=True)
    tokens = shlex.split(output)
    paths = []
    index = 0
    while index < len(tokens):
        token = tokens[index]
        if token in ("-I", "-isystem", "-L") and index + 1 < len(tokens):
            paths.append(tokens[index + 1])
            index += 2
            continue
        if token.startswith(("-I", "-isystem", "-L")):
            for prefix in ("-isystem", "-I", "-L"):
                if token.startswith(prefix) and token != prefix:
                    paths.append(token[len(prefix):])
                    break
        if token.startswith("-Wl,"):
            parts = token[4:].split(",")
            for part_index, part in enumerate(parts):
                if part in ("-rpath", "-rpath-link", "-R", "-L",
                            "--rpath", "--rpath-link") and part_index + 1 < len(parts):
                    paths.append(parts[part_index + 1])
                elif part.startswith("-rpath="):
                    paths.append(part.split("=", 1)[1])
                elif part.startswith(("-rpath-link=", "--rpath=", "--rpath-link=")):
                    paths.append(part.split("=", 1)[1])
                elif part.startswith("-R") and part != "-R":
                    paths.append(part[2:])
                elif part.startswith("-L") and part != "-L":
                    paths.append(part[2:])
        index += 1
    for value in paths:
        path = pathlib.Path(value).expanduser().resolve()
        if not any(path == root or root in path.parents for root in roots):
            raise SystemExit(
                f"{package} exposes a non-global compiler/linker path: {path}")
PY
}

require_global_pkg() {
  local package="$1"
  local minimum="$2"
  local library="$3"
  local version prefix
  if ! is_pkg_installed "$package" "$minimum"; then
    echo "Global dependency is missing, too old, or outside $GLOBAL_DEPENDENCY_PREFIX: $package >= $minimum" >&2
    echo "Install/rebuild it globally before continuing; no checkout or temporary prefix is allowed." >&2
    exit 1
  fi
  version="$(pkg_config --modversion "$package")"
  prefix="$(/usr/bin/readlink -f "$(pkg_config --variable=prefix "$package")")"
  require_global_pkg_flags "$package"
  local library_path
  library_path="$(global_pkg_library_path "$package" "$library")"
  require_global_file "$library_path"
  echo "==> Global dependency $package $version ($prefix)"
}

require_global_file() {
  local path="$1"
  local resolved
  if [[ ! -f "$path" ]]; then
    echo "Global dependency file is missing: $path" >&2
    echo "Install the matching dependency under $GLOBAL_DEPENDENCY_PREFIX before continuing." >&2
    exit 1
  fi
  resolved="$(readlink -f "$path")"
  if ! is_global_sdk_prefix "$resolved"; then
    echo "Global dependency resolves outside the declared SDK roots: $path -> $resolved" >&2
    exit 1
  fi
}

require_global_external_closure() {
  verify_nac_sdk || {
    echo "Locked NAC SDK is absent or stale: $NAC_SDK_PREFIX; install dependencies first." >&2
    return 1
  }
  probe_configured_openssl_api
  require_global_boost
  require_global_pkg "libndn-cxx" "$MIN_NDNCXX_VERSION" "libndn-cxx.so"
  if ! has_global_nfd; then
    echo 'Compatible NFD/nfdc runtime is missing under /usr/local/bin' >&2
    return 1
  fi
  if ! has_ndncxx_ims_lower_bound; then
    echo 'Installed ndn-cxx lacks InMemoryStorage::lowerBound; rebuild from the locked ndn-cxx source with install_ndnsf_stack.sh --ndn-cxx-only.' >&2
    return 1
  fi
  require_global_pkg "ndnsd" "$MIN_NDNSD_VERSION" "libndnsd.so"
  require_global_pkg "libndn-svs" "$MIN_NDNSVS_VERSION" "libndn-svs.so"
  require_global_pkg "libnac-abe" "$MIN_NACABE_VERSION" "libnac-abe.so"
  "$PYTHON_BIN" "$SOURCE_HELPER" check-runtime --lock "$LOCK_FILE" --name NAC-ABE \
    --prefix "$NAC_SDK_PREFIX" --runtime-object "$(global_pkg_library_path ndnsd libndnsd.so)"
  require_global_file "$GLOBAL_LIBRARY_DIR/libopenabe.so"
  if (( NDNSF_INSTALL_DI )); then
    require_global_sdk_pkg "onnxruntime" "1.20.0" "libonnxruntime.so"
    require_global_file "$GLOBAL_ONNX_PREFIX/lib/libonnx.a"
    require_global_file "$GLOBAL_ONNX_PREFIX/lib/libonnx_proto.a"
    require_global_file "$GLOBAL_LIBRARY_DIR/libndnsf_tokenizer_bridge.a"
    require_global_file "$GLOBAL_ONNX_PREFIX/include/onnx/checker.h"
    require_global_file "$GLOBAL_ONNX_PREFIX/include/onnx/shape_inference/implementation.h"
  fi
  verify_openabe_runtime_closure
  require_global_dependency_identity
}

has_global_nfd() {
  [[ -x /usr/local/bin/nfd && -x /usr/local/bin/nfdc ]] &&
    [[ "$(/usr/local/bin/nfd --version 2>/dev/null)" == 24.07* ]]
}

native_digest_receipt() {
  "$PYTHON_BIN" - "$RUNTIME_LIBRARY_DIR" <<'PY'
import hashlib
import json
import pathlib
import sys

root = pathlib.Path(sys.argv[1])
names = ("libndn-service-framework.so", "libndnsf-distributed-inference.so",
         "libndnsf-distributed-repo.a")
paths = [root / name for name in names]
missing = [str(path) for path in paths if not path.is_file()]
if missing:
    raise SystemExit("missing installed NDNSF library: " + ", ".join(missing))
print(json.dumps({name: hashlib.sha256((root / name).read_bytes()).hexdigest()
                  for name in names}, sort_keys=True))
PY
}

has_openabe() {
  [[ "$OPENABE_PREFIX" == "$GLOBAL_DEPENDENCY_PREFIX" ]] || return 1
  local library="$GLOBAL_DEPENDENCY_PREFIX/lib/libopenabe.so"
  [[ -f "$library" ]] || return 1
  local resolved
  resolved="$(readlink -f "$library")"
  [[ "$resolved" == "$GLOBAL_DEPENDENCY_PREFIX/lib/"* ]] || return 1
  # These C ABI exports are consumed by NAC-ABE.  A same-name library with an
  # older or unrelated ABI must not silently satisfy the install preflight.
  for symbol in OpenABEalloc OpenABEfree openSslInitialize; do
    if ! nm -D --defined-only -C "$library" 2>/dev/null |
        grep -E " ${symbol}\\(" >/dev/null; then
      return 1
    fi
  done
  verify_openabe_runtime_closure || return 1
  return 0
}

probe_configured_openssl_api() {
  "$PYTHON_BIN" - <<'PY'
import os
import pathlib
import re
import shlex
import subprocess
import tempfile

env = os.environ.copy()
for key in ("PKG_CONFIG_PATH", "PKG_CONFIG_LIBDIR", "CFLAGS", "CXXFLAGS",
            "CPPFLAGS", "LDFLAGS", "CPATH", "C_INCLUDE_PATH",
            "CPLUS_INCLUDE_PATH", "LIBRARY_PATH", "LD_LIBRARY_PATH",
            "LD_PRELOAD", "PKG_CONFIG_SYSROOT_DIR", "PKG_CONFIG_TOP_BUILD_DIR"):
    env.pop(key, None)
env["PATH"] = "/usr/bin:/bin:/usr/sbin:/sbin"
def output(args):
    try:
        return subprocess.check_output(args, env=env, text=True).strip()
    except (OSError, subprocess.CalledProcessError) as error:
        raise SystemExit(f"system OpenSSL preflight command failed: {error}")

multiarch = output(["/usr/bin/gcc-10", "-print-multiarch"])
system_pc_dirs = []
if multiarch:
    native_pc_dir = pathlib.Path("/usr/lib") / multiarch / "pkgconfig"
    if native_pc_dir.is_dir():
        system_pc_dirs.append(native_pc_dir)
system_pc_dirs.extend(p for p in (pathlib.Path("/usr/lib/pkgconfig"),
                                  pathlib.Path("/usr/lib64/pkgconfig"),
                                  pathlib.Path("/usr/share/pkgconfig"))
                      if p.is_dir())
if not system_pc_dirs:
    raise SystemExit("system pkg-config metadata directories were not found")
env["PKG_CONFIG_LIBDIR"] = os.pathsep.join(str(p) for p in system_pc_dirs)
pkg = "/usr/bin/pkg-config"
version = output([pkg, "--modversion", "openssl"])
pc_dir = output([pkg, "--variable=pcfiledir", "openssl"])
if subprocess.run([pkg, "--atleast-version=1.1.1", "openssl"],
                  env=env, check=False).returncode != 0:
    raise SystemExit(f"selected OpenSSL {version} is older than 1.1.1")
cflags = shlex.split(output([pkg, "--cflags", "openssl"]))
libs = shlex.split(output([pkg, "--libs", "openssl"]))
source = """#include <openssl/evp.h>
int main() { return EVP_PKEY_get_raw_public_key(nullptr, nullptr, nullptr); }
"""
with tempfile.TemporaryDirectory(prefix="ndnsf-openssl-probe-") as temp:
    executable = pathlib.Path(temp) / "openssl-api-probe"
    result = subprocess.run(
        ["/usr/bin/g++-10", "-I/usr/local/include", *cflags, "-L/usr/local/lib",
         "-H", "-x", "c++", "-o", str(executable), "-", *libs],
        input=source, text=True, env=env, capture_output=True)
    if result.returncode != 0:
        raise SystemExit(
            "selected OpenSSL headers/libraries do not provide the required "
            "EVP_PKEY_get_raw_public_key API:\n" + result.stderr)
    headers = []
    for line in result.stderr.splitlines():
        match = re.match(r"^\.\s+(.*/openssl/evp\.h)$", line)
        if match:
            headers.append(match.group(1))
    if not headers or any(not path.startswith("/usr/include/") for path in headers):
        raise SystemExit("OpenSSL API probe did not use system headers:\n" + result.stderr)
    closure = subprocess.run(["/usr/bin/ldd", "-r", str(executable)],
                             env=env, text=True, capture_output=True)
    report = closure.stdout + closure.stderr
    if closure.returncode != 0 or "not found" in report or "undefined symbol:" in report:
        raise SystemExit("selected OpenSSL runtime closure is incomplete:\n" + report)
    resolved_crypto = [line for line in report.splitlines()
                       if re.match(r"\s*lib(?:ssl|crypto)\.so", line)]
    non_system_crypto = [line for line in resolved_crypto
                         if not re.search(r"=> /(usr/)?lib(64)?/", line)]
    if not resolved_crypto or non_system_crypto:
        raise SystemExit("OpenSSL API probe did not resolve system libraries:\n" + report)
print(f"OpenSSL {version} ({pc_dir}): system header, compile, link, and loader checks passed")
PY
}

verify_openabe_runtime_closure() {
  local library report
  library="$OPENABE_PREFIX/lib/libopenabe.so"
  [[ -f "$library" ]] || { echo "OpenABE library is missing: $library" >&2; return 1; }
  report="$(env -u LD_LIBRARY_PATH -u LD_PRELOAD /usr/bin/ldd -r "$library" 2>&1)" || {
    echo "OpenABE dynamic closure check failed:" >&2
    echo "$report" >&2
    return 1
  }
  if grep -E 'not found|undefined symbol:' <<<"$report" >/dev/null; then
    echo "OpenABE has an unresolved runtime dependency:" >&2
    echo "$report" >&2
    return 1
  fi
  local openssl_report
  openssl_report="$(grep -E 'lib(ssl|crypto)\.so[^ ]* => ' <<<"$report" || true)"
  if ! grep -E 'libssl\.so[^ ]* => ' <<<"$report" >/dev/null ||
     ! grep -E 'libcrypto\.so[^ ]* => ' <<<"$report" >/dev/null; then
    echo "OpenABE runtime closure does not include both system OpenSSL libraries:" >&2
    echo "$report" >&2
    return 1
  fi
  if grep -Ev '=> /(usr/)?lib(64)?/' <<<"$openssl_report" >/dev/null; then
    echo "OpenABE resolves OpenSSL outside system library directories:" >&2
    echo "$openssl_report" >&2
    return 1
  fi
}

install_common_system_packages() {
  if [[ "$INSTALL_SYSTEM_PACKAGES" != "1" ]]; then
    echo "==> Skipping OS package installation"
    return
  fi

  if command -v apt-get >/dev/null 2>&1; then
    echo "==> Installing common Debian/Ubuntu build packages"
    local packages=(
      build-essential binutils git pkg-config cmake python3 python3-pip wget curl unzip \
      python3-dev python3-setuptools python3-wheel python3-venv \
      autoconf automake libtool m4 bison flex libfl-dev ninja-build \
      libgmp-dev libssl-dev \
      libsqlite3-dev libpcap-dev libsodium-dev zlib1g-dev \
      liblog4cxx-dev sqlite3 libprotobuf-dev protobuf-compiler
    )
    if (( NDNSF_INSTALL_DI && ! NATIVE_ONLY )); then
      packages+=(rsync)
    fi
    # The pinned host toolchain is GCC 10; fresh 20.04 and 22.04 installs
    # ship GCC 9 / GCC 11 instead, so install the pinned pair when absent.
    if ! command -v gcc-10 >/dev/null 2>&1 || ! command -v g++-10 >/dev/null 2>&1; then
      packages+=(gcc-10 g++-10)
    fi
    if (( NDNSF_INSTALL_UAV )); then
      packages+=(libgtkmm-3.0-dev libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev libffi-dev libjpeg-dev
                 gstreamer1.0-plugins-good gstreamer1.0-plugins-bad gstreamer1.0-libav)
      for test_option in "${WAF_CONFIGURE_ARGS[@]}"; do
        if [[ "$test_option" == --with-tests ]]; then
          packages+=(xvfb xauth)
          break
        fi
      done
      if [[ "$HOST_UBUNTU_VERSION" == "20.04" ]]; then
        packages+=(libpcre3-dev)
      fi
    fi
    if ! has_global_boost; then
      packages+=(libboost-all-dev)
    fi
    if [[ "$INSTALL_TEST_PACKAGES" == "1" ]]; then
      packages+=(libgtest-dev)
      if (( NDNSF_INSTALL_DI )); then
        packages+=(python3-cryptography bubblewrap openssl)
      fi
    fi
    if [[ "$INSTALL_DOC_PACKAGES" == "1" ]]; then
      packages+=(doxygen graphviz)
    fi
    if [[ "$INSTALL_MININDN_PACKAGES" == "1" ]]; then
      packages+=(
        openvswitch-switch tcpdump iproute2 net-tools
        python3-pyroute2 python3-networkx python3-matplotlib python3-igraph
        python3-tqdm python3-joblib python3-packaging
      )
      # Ubuntu 20.04's Mininet package uses Python 2. The shared runtime
      # builds the pinned Python 3 Mininet and its native CLI from source.
      if (( ! INSTALL_MININDN )); then
        packages+=(mininet)
      fi
    fi
    if [[ "$INSTALL_YOLO_MININDN" == "1" ]]; then
      packages+=(libbz2-dev)
    fi
    if [[ "$INSTALL_NFD_NLSR_PACKAGES" == "1" ]]; then
      packages+=(
        libsystemd-dev libcap-dev libprotobuf-dev protobuf-compiler
        libsqlite3-dev libpcap-dev libsodium-dev
      )
    fi
    local missing=() package state apt_simulation
    for package in "${packages[@]}"; do
      state="$(dpkg-query -W -f='${Status}' "$package" 2>/dev/null || true)"
      [[ "$state" == 'install ok installed' ]] || missing+=("$package")
    done
    if ((${#missing[@]})); then
      if (( INSTALL_YOLO_MININDN )); then
        local -a newly_installed=() planned=()
        local -A seen_packages=()
        sudo_run apt-get update
        echo "==> Simulating APT so uninstall can track this profile's complete new package closure"
        if [[ "$EUID" -eq 0 ]]; then
          apt_simulation="$(apt-get -s install --no-install-recommends --no-upgrade -y "${missing[@]}")"
        else
          apt_simulation="$(sudo -n apt-get -s install --no-install-recommends --no-upgrade -y "${missing[@]}")"
        fi
        mapfile -t planned < <(printf '%s\n' "$apt_simulation" | /usr/bin/awk '$1 == "Inst" {print $2}')
        for package in "${missing[@]}" "${planned[@]}"; do
          state="$(dpkg-query -W -f='${Status}' "$package" 2>/dev/null || true)"
          if [[ "$state" != 'install ok installed' && -z "${seen_packages[$package]+present}" ]]; then
            newly_installed+=("$package")
            seen_packages["$package"]=1
          fi
        done
        if ((${#newly_installed[@]})); then
          manifest_tool --privileged record-apt \
            --manifest "$INSTALL_MANIFEST" --packages "${newly_installed[@]}"
        fi
        sudo_run env DEBIAN_FRONTEND=noninteractive apt-get install \
          --no-install-recommends --no-upgrade -y "${missing[@]}"
      else
        manifest_tool --privileged record-apt \
          --manifest "$INSTALL_MANIFEST" --packages "${missing[@]}"
        sudo_run apt-get update
        sudo_run env DEBIAN_FRONTEND=noninteractive apt-get install \
          --no-install-recommends -y "${missing[@]}"
      fi
    fi
    select_global_boost || {
      echo "No compatible Boost pair found after OS package installation" >&2
      return 1
    }
  else
    echo "==> No supported OS package manager detected; assuming build tools are installed"
    select_global_boost || {
      echo "No compatible Boost pair found on this host" >&2
      return 1
    }
  fi
}

ensure_source_tree() {
  local name="$1"
  local url="$2"
  local source_base="${3:-$DEPS_DIR}"
  local locked_url commit expected was_present was_base_present source_path
  locked_url="$(source_field "$name" url)"
  [[ "$url" == "$locked_url" ]] || { echo "URL differs from lock for $name; use --lock-file" >&2; return 1; }
  commit="$(source_field "$name" commit)"
  expected="$source_base/$name-$commit"
  was_present=0
  [[ -e "$expected" || -L "$expected" ]] && was_present=1
  was_base_present=0
  [[ -d "$source_base" ]] && was_base_present=1
  source_path="$("$PYTHON_BIN" "$SOURCE_HELPER" prepare --lock "$LOCK_FILE" --name "$name" --deps-dir "$source_base")"
  if (( ! was_present )); then
    if (( was_base_present )); then
      record_source_checkout "$name" "$locked_url" "$commit" "$source_path" "$source_base" 0
    else
      record_source_checkout "$name" "$locked_url" "$commit" "$source_path" "$source_base" 1
    fi
  fi
  printf '%s\n' "$source_path"
}

ensure_fixed_source_tree() {
  local name="$1" url="$2" commit="$3"
  local source_base source_path staging_root staging_path
  local was_present=0 was_base_present=0
  source_base="$(realpath -m -- "$DEPS_DIR")"
  source_path="$source_base/$name-$commit"
  [[ -e "$source_path" || -L "$source_path" ]] && was_present=1
  if (( was_present )); then
    [[ ! -L "$source_path" && -d "$source_path/.git" ]] || {
      echo "Not a standalone pinned source checkout: $source_path" >&2
      return 1
    }
    [[ "$(git -C "$source_path" remote get-url origin)" == "$url" ]] || {
      echo "Wrong source remote; preserving existing tree: $source_path" >&2
      return 1
    }
    [[ "$(git -C "$source_path" rev-parse HEAD)" == "$commit" ]] || {
      echo "Wrong source commit; preserving existing tree: $source_path" >&2
      return 1
    }
    [[ -z "$(git -C "$source_path" status --porcelain --untracked-files=all)" ]] || {
      echo "Dirty source tree; preserving existing changes: $source_path" >&2
      return 1
    }
  else
    [[ -d "$source_base" ]] && was_base_present=1
    mkdir -p -- "$source_base"
    staging_root="$(mktemp -d "$source_base/.ndnsf-source-${name}.XXXXXXXX")"
    staging_path="$staging_root/$name-$commit"
    if ! {
      run git clone --no-checkout -- "$url" "$staging_path" &&
        run git -C "$staging_path" fetch --no-tags origin "$commit" &&
        run git -C "$staging_path" -c advice.detachedHead=false checkout --detach "$commit" &&
        run git -C "$staging_path" submodule update --init --recursive
    }; then
      rm -rf -- "$staging_root"
      if (( ! was_base_present )); then
        rmdir -- "$source_base" 2>/dev/null || true
      fi
      return 1
    fi
    if [[ "$(git -C "$staging_path" remote get-url origin)" != "$url" ||
          "$(git -C "$staging_path" rev-parse HEAD)" != "$commit" ||
          -n "$(git -C "$staging_path" status --porcelain --untracked-files=all)" ]]; then
      echo "Pinned source checkout failed validation; preserving existing trees" >&2
      rm -rf -- "$staging_root"
      if (( ! was_base_present )); then
        rmdir -- "$source_base" 2>/dev/null || true
      fi
      return 1
    fi
    if ! mv -nT -- "$staging_path" "$source_path" ||
        [[ -e "$staging_path" || -L "$staging_path" ]]; then
      echo "Could not publish pinned source checkout without replacing an existing path: $source_path" >&2
      rm -rf -- "$staging_root"
      if (( ! was_base_present )); then
        rmdir -- "$source_base" 2>/dev/null || true
      fi
      return 1
    fi
    rmdir -- "$staging_root"
    if ! record_source_checkout "$name" "$url" "$commit" "$source_path" \
        "$source_base" "$(( ! was_base_present ))"; then
      echo "Could not record ownership of the new source checkout: $source_path" >&2
      rm -rf -- "$source_path"
      if (( ! was_base_present )); then
        rmdir -- "$source_base" 2>/dev/null || true
      fi
      return 1
    fi
  fi
  printf '%s\n' "$source_path"
}

source_field() {
  "$PYTHON_BIN" "$SOURCE_HELPER" field --lock "$LOCK_FILE" --name "$1" --field "$2"
}

host_sdk_lock_field() {
  "$PYTHON_BIN" - "$ROOT/packaging/host-sdk-dependencies.lock.json" "$1" <<'PY'
import json
import pathlib
import sys

document = json.loads(pathlib.Path(sys.argv[1]).read_text(encoding='utf-8'))
value = document
for key in sys.argv[2].split('.'):
    value = value[key]
if not isinstance(value, (str, int)):
    raise SystemExit(f'lock field is not scalar: {sys.argv[2]}')
print(value)
PY
}

validate_host_sdk_lock() {
  local key
  [[ -f "$ROOT/packaging/host-sdk-dependencies.lock.json" ]] || {
    echo 'Missing pinned host SDK lock: packaging/host-sdk-dependencies.lock.json' >&2
    return 1
  }
  for key in \
    onnxRuntimeCpp.version onnxRuntimeCpp.url onnxRuntimeCpp.sha256 \
    onnxRuntimeCpp.bytes onnxRuntimeCpp.installPrefix \
    onnxFullProto.version onnxFullProto.url onnxFullProto.ref \
    onnxFullProto.commit onnxFullProto.installPrefix \
    tokenizerBridge.crate tokenizerBridge.rustMinimum \
    tokenizerBridge.rustBundleVersion tokenizerBridge.rustBundleUrl \
    tokenizerBridge.rustBundleSha256 tokenizerBridge.installPath; do
    host_sdk_lock_field "$key" >/dev/null || {
      echo "Invalid pinned host SDK lock field: $key" >&2
      return 1
    }
  done
}

record_source_receipt() {
  local name="$1" prefix="${2:-$GLOBAL_DEPENDENCY_PREFIX}" stage relative component
  [[ "$prefix" == "$GLOBAL_DEPENDENCY_PREFIX" || "$prefix" == "$GLOBAL_DEPENDENCY_PREFIX"/* ]] || {
    echo 'Source receipt prefix must be inside the managed dependency root.' >&2
    return 1
  }
  relative="${prefix#"$GLOBAL_DEPENDENCY_PREFIX"}"
  relative="${relative#/}"
  relative="${relative:+$relative/}share/ndnsf/source-receipts/$name.json"
  component="source-receipt:$name"
  [[ "$prefix" == "$GLOBAL_DEPENDENCY_PREFIX" ]] || component+=":${prefix##*/}"
  stage="$(mktemp -d "$BUILD_DIR/receipt-stage.XXXXXXXX")"
  mkdir -p -- "$(dirname -- "$stage/$relative")"
  "$PYTHON_BIN" - "$ROOT/scripts" "$LOCK_FILE" "$name" \
    "$prefix" "$stage/$relative" "$GLOBAL_DEPENDENCY_PREFIX" <<'PY'
import json
from pathlib import Path
import sys

sys.path.insert(0, sys.argv[1])
import stack_sources

receipt = stack_sources.fingerprint(
    stack_sources.load_lock(sys.argv[2], host=True), sys.argv[3], sys.argv[4], sys.argv[6])
destination = Path(sys.argv[5])
destination.write_text(json.dumps(receipt, indent=2, sort_keys=True) + "\n",
                       encoding="utf-8")
PY
  install_manifest_tree "$stage" "$GLOBAL_DEPENDENCY_PREFIX" "$component"
  rm -rf -- "$stage"
}

build_openabe_dependency() {
  local dir materialized_root
  local source_base="$DEPS_DIR"
  local install_stage="$BUILD_DIR/install-staging/openabe/usr/local"

  if [[ "$FORCE_DEPENDENCIES" != "1" ]] && has_openabe &&
      "$PYTHON_BIN" "$SOURCE_HELPER" check --lock "$LOCK_FILE" --name openabe \
        --prefix "$GLOBAL_DEPENDENCY_PREFIX"; then
    echo "==> Locked patched OpenABE already installed; skipping"
    return
  fi

  dir="$(ensure_source_tree "openabe" "$OPENABE_REPO_URL" "$source_base" | tail -n 1)"
  dir="$("$PYTHON_BIN" "$SOURCE_HELPER" materialize --lock "$LOCK_FILE" \
    --name openabe --source-dir "$dir" --build-root "$BUILD_DIR/source-materializations")" || return 1
  materialized_root="$(dirname -- "$dir")"
  echo "==> Isolated patched OpenABE source/build: $materialized_root"
  mkdir -p -- "$install_stage"
  echo "==> Building OpenABE from the dependency source tree"
  run_bounded bash -e -s -- "$dir" "$SYSTEM_PATH" "$JOBS" <<'OPENABE_BUILD'
    cd "$1"
    . ./env
    unset PKG_CONFIG_PATH PKG_CONFIG_LIBDIR CFLAGS CXXFLAGS CPPFLAGS LDFLAGS \
      LD_LIBRARY_PATH LIBRARY_PATH CPATH C_INCLUDE_PATH CPLUS_INCLUDE_PATH \
      BOOST_ROOT BOOST_INCLUDEDIR BOOST_LIBRARYDIR
    export PATH="$2" CC=/usr/bin/gcc-10 CXX=/usr/bin/g++-10 LD=/usr/bin/ld \
      AR=/usr/bin/ar RANLIB=/usr/bin/ranlib NM=/usr/bin/nm STRIP=/usr/bin/strip \
      BOOST_ROOT= BOOST_INCLUDEDIR= BOOST_LIBRARYDIR= USE_DEPS="relic gtest"
    make clean
    make -j"$3" deps
    # The upstream scanner rule does not depend on the parser's public headers.
    # Generate and publish those headers before any parallel C++ compilation.
    make -C src header
    (cd src && "$(command -v bison)" -d -v zparser.yy && cp -- *.hh "$ZROOT/root/include/openabe/")
    BISON="$(command -v bison)" FLEX="$(command -v flex)" make -j"$3" src
    BISON="$(command -v bison)" FLEX="$(command -v flex)" make -j"$3" examples
    if [[ -e deps/root/include/openssl ]]; then
      echo "OpenABE selected bundled OpenSSL headers unexpectedly" >&2
      exit 1
    fi
    for artifact in deps/root/lib/libssl.* deps/root/lib/libcrypto.*; do
      if [[ -e "$artifact" ]]; then
        echo "OpenABE selected bundled OpenSSL library unexpectedly: $artifact" >&2
        exit 1
      fi
    done
OPENABE_BUILD
  echo "==> Installing OpenABE into the global prefix $OPENABE_PREFIX"
  run env \
    -u PKG_CONFIG_PATH -u CXXFLAGS -u CFLAGS -u CPPFLAGS -u LDFLAGS \
    -u LD_LIBRARY_PATH -u LIBRARY_PATH -u CPATH -u C_INCLUDE_PATH \
    -u CPLUS_INCLUDE_PATH -u BOOST_ROOT -u BOOST_INCLUDEDIR -u BOOST_LIBRARYDIR \
    PATH="$SYSTEM_PATH" CC=/usr/bin/gcc-10 CXX=/usr/bin/g++-10 LD=/usr/bin/ld \
    AR=/usr/bin/ar RANLIB=/usr/bin/ranlib NM=/usr/bin/nm STRIP=/usr/bin/strip \
    bash -e -c \
    "cd \"\$1\" && . ./env && unset PKG_CONFIG_PATH PKG_CONFIG_LIBDIR CFLAGS \
      CXXFLAGS CPPFLAGS LDFLAGS LD_LIBRARY_PATH LIBRARY_PATH CPATH \
      C_INCLUDE_PATH CPLUS_INCLUDE_PATH BOOST_ROOT BOOST_INCLUDEDIR \
      BOOST_LIBRARYDIR && export PATH='$SYSTEM_PATH' CC=/usr/bin/gcc-10 \
      CXX=/usr/bin/g++-10 LD=/usr/bin/ld AR=/usr/bin/ar RANLIB=/usr/bin/ranlib \
      NM=/usr/bin/nm STRIP=/usr/bin/strip && \
      USE_DEPS='relic gtest' make INSTALL_PREFIX=\"\$2\" install" _ "$dir" "$install_stage"
  install_manifest_tree "$install_stage" "$OPENABE_PREFIX" openabe
  sudo_run ldconfig
  verify_openabe_runtime_closure
  record_source_receipt openabe
  rm -rf -- "$materialized_root" "$BUILD_DIR/install-staging/openabe"
}

build_and_stage_waf_dependency() {
  local source="$1" output="$2" name="$3"
  shift 3
  local -a waf_command=("$@" WAFLOCK=.lock-waf_linux_build "$PYTHON_BIN" "$source/waf" "--out=$output"
    --no-lock-in-run --no-lock-in-top)
  local -a budget=("$PYTHON_BIN" "$BUILD_STORAGE" run --build-dir "$output"
    --prefix "$GLOBAL_DEPENDENCY_PREFIX" --jobs "$JOBS" --profile "dependency-$name")
  if ! "$PYTHON_BIN" "$BUILD_STORAGE" configured --build-dir "$output" \
    --source-dir "$source" --cxx /usr/bin/g++-10 -- "--prefix=$GLOBAL_DEPENDENCY_PREFIX"; then
    run_bounded "${budget[@]}" -- "${waf_command[@]}" configure "--prefix=$GLOBAL_DEPENDENCY_PREFIX"
  fi
  (cd "$output" && run_bounded "${budget[@]}" -- "${waf_command[@]}" build "-j$JOBS")
  "${budget[@]}"
  "$PYTHON_BIN" "$BUILD_STORAGE" stage --build-dir "$output" prepare
  (cd "$output" && run_bounded "${budget[@]}" -- "${waf_command[@]}" install \
    "--destdir=$output/install-stage" "-j$JOBS")
  "$PYTHON_BIN" "$BUILD_STORAGE" promotion-budget --build-dir "$output" \
    --prefix "$GLOBAL_DEPENDENCY_PREFIX"
}

build_waf_dependency() {
  local name="$1"
  local pkg="$2"
  local url="$3"
  local minimum="$4"
  local dir dependency_patch
  local build_out="$BUILD_DIR/waf-dependencies/$name"
  local install_stage="$build_out/install-stage"
  local -a waf_env

  if [[ "$name" == NFD ]]; then
    if [[ "$FORCE_DEPENDENCIES" != "1" ]] && has_global_nfd; then
      echo '==> Compatible NFD already installed; skipping'
      return
    fi
  elif [[ "$FORCE_DEPENDENCIES" != "1" ]] && is_pkg_installed "$pkg" "$minimum"; then
    if [[ "$name" != "ndn-cxx" ]] || has_ndncxx_ims_lower_bound >/dev/null 2>&1; then
      echo "==> $name already installed ($pkg); skipping"
      return
    fi
    echo '==> Installed ndn-cxx lacks InMemoryStorage::lowerBound; rebuilding from the locked ndn-cxx source'
  fi

  if [[ "$name" == NFD ]]; then
    dir="$(ensure_fixed_source_tree NFD "$url" "$NFD_COMMIT" | tail -n 1)"
  else
    dir="$(ensure_source_tree "$name" "$url" | tail -n 1)"
  fi
  mkdir -p -- "$build_out"
  "$PYTHON_BIN" "$BUILD_STORAGE" stage --build-dir "$build_out" retire
  echo "==> Building dependency $name"
  # Match Mini-NDN's per-project Waf lifecycle: finish one dependency before
  # moving on to the next, and report configure/build/install failures at the
  # exact command boundary. Use the same selected system Python for every Waf.
  waf_env=(
    env -u PKG_CONFIG_LIBDIR -u CXXFLAGS -u CFLAGS -u CPPFLAGS -u LDFLAGS
    -u LD_LIBRARY_PATH -u LIBRARY_PATH -u CPATH -u C_INCLUDE_PATH
    -u CPLUS_INCLUDE_PATH -u BOOST_ROOT -u BOOST_INCLUDEDIR -u BOOST_LIBRARYDIR
    PATH="$SYSTEM_PATH" PKGCONFIG="$PKG_CONFIG_BIN"
    PKG_CONFIG_PATH="$GLOBAL_PKG_CONFIG_PATH"
    CC=/usr/bin/gcc-10 CXX=/usr/bin/g++-10 LD=/usr/bin/ld AR=/usr/bin/ar
    AS=/usr/bin/as RANLIB=/usr/bin/ranlib NM=/usr/bin/nm STRIP=/usr/bin/strip
  )
  (
    cd "$dir"
    case "$name" in
      ndn-svs) dependency_patch="$ROOT/tools/ndn-svs/publication-latency.patch" ;;
      *) dependency_patch='' ;;
    esac
    if [[ -n "$dependency_patch" ]]; then
      if git apply --check "$dependency_patch"; then
        run git apply "$dependency_patch"
        # Restore only our patch, so the pinned-source clean-tree check remains
        # valid on retries. Preserve the original build/install failure status.
        trap 'build_status=$?; if ! git apply --reverse "$dependency_patch"; then
          echo "Could not restore the installer-owned $name patch in $dir" >&2
          if (( build_status == 0 )); then build_status=1; fi
        fi; exit "$build_status"' EXIT
      elif git apply --reverse --check "$dependency_patch"; then
        echo "==> $name patch already present; retaining it"
      else
        echo "$name source is incompatible with $dependency_patch; preserving it" >&2
        exit 1
      fi
    fi
    build_and_stage_waf_dependency "$dir" "$build_out" "$name" "${waf_env[@]}"
  )
  if [[ "$name" == NFD && ! -e /usr/local/etc/ndn/nfd.conf && \
        -f "$install_stage/usr/local/etc/ndn/nfd.conf.sample" ]]; then
    cp -p -- "$install_stage/usr/local/etc/ndn/nfd.conf.sample" \
      "$install_stage/usr/local/etc/ndn/nfd.conf"
  fi
  install_manifest_tree "$install_stage$GLOBAL_DEPENDENCY_PREFIX" "$GLOBAL_DEPENDENCY_PREFIX" "$name"
  sudo_run ldconfig
  if [[ "$name" != NFD ]]; then
    record_source_receipt "$name"
  fi
  "$PYTHON_BIN" "$BUILD_STORAGE" verify-install --build-dir "$build_out" \
    --prefix "$GLOBAL_DEPENDENCY_PREFIX"
  "$PYTHON_BIN" "$BUILD_STORAGE" stage --build-dir "$build_out" retire
}

preserve_existing_stage_targets() {
  local staged_root="$1" staged target relative
  [[ -d "$staged_root" ]] || return 0
  while IFS= read -r -d '' staged; do
    relative="${staged#"$staged_root"}"
    target="/usr/local$relative"
    if [[ -e "$target" || -L "$target" ]]; then
      rm -f -- "$staged"
    fi
  done < <(find "$staged_root" \( -type f -o -type l \) -print0)
}

build_fixed_minindn_waf_dependency() {
  local name="$1" url="$2" commit="$3"
  shift 3
  local -a required=("$@")
  local bin missing=0 dir build_out stage_root
  local -a waf_env

  for bin in "${required[@]}"; do
    if [[ "$bin" == pkg:* ]]; then
      if ! env -u PKG_CONFIG_LIBDIR PKG_CONFIG_PATH="$GLOBAL_PKG_CONFIG_PATH" \
          "$PKG_CONFIG_BIN" --exists "${bin#pkg:}"; then
        missing=1
      fi
    elif ! PATH="$SYSTEM_PATH:/usr/local/bin" command -v "$bin" >/dev/null; then
      missing=1
    fi
  done
  if (( ! missing )); then
    echo "==> Reusing installed Mini-NDN prerequisite(s): ${required[*]}"
    return 0
  fi

  dir="$(ensure_fixed_source_tree "$name" "$url" "$commit" | tail -n 1)"
  build_out="$BUILD_DIR/waf-dependencies/$name"
  stage_root="$build_out/install-stage"
  mkdir -p -- "$build_out"
  "$PYTHON_BIN" "$BUILD_STORAGE" stage --build-dir "$build_out" retire
  waf_env=(
    env -u PKG_CONFIG_LIBDIR -u CXXFLAGS -u CFLAGS -u CPPFLAGS -u LDFLAGS
    -u LD_LIBRARY_PATH -u LIBRARY_PATH -u CPATH -u C_INCLUDE_PATH
    -u CPLUS_INCLUDE_PATH -u BOOST_ROOT -u BOOST_INCLUDEDIR -u BOOST_LIBRARYDIR
    PATH="$SYSTEM_PATH:/usr/local/bin" PKGCONFIG="$PKG_CONFIG_BIN"
    PKG_CONFIG_PATH="$GLOBAL_PKG_CONFIG_PATH"
    CC=/usr/bin/gcc-10 CXX=/usr/bin/g++-10 LD=/usr/bin/ld AR=/usr/bin/ar
    AS=/usr/bin/as RANLIB=/usr/bin/ranlib NM=/usr/bin/nm STRIP=/usr/bin/strip
  )
  echo "==> Building pinned Mini-NDN prerequisite $name in $build_out"
  (
    cd "$dir"
    build_and_stage_waf_dependency "$dir" "$build_out" "$name" "${waf_env[@]}"
  )
  preserve_existing_stage_targets "$stage_root/usr/local"
  install_manifest_tree "$stage_root/usr/local" "$GLOBAL_DEPENDENCY_PREFIX" \
    "minindn:$name"
  if [[ -n "$(git -C "$dir" status --porcelain --untracked-files=all)" ]]; then
    echo "Pinned source tree is not clean after its out-of-tree build: $dir" >&2
    return 1
  fi
  sudo_run ldconfig
  "$PYTHON_BIN" "$BUILD_STORAGE" verify-install --build-dir "$build_out" \
    --prefix "$GLOBAL_DEPENDENCY_PREFIX"
  "$PYTHON_BIN" "$BUILD_STORAGE" stage --build-dir "$build_out" retire
}

build_fixed_minindn_infoedit() {
  local dir stage_root
  if PATH="$SYSTEM_PATH:/usr/local/bin" command -v infoedit >/dev/null &&
     PATH="$SYSTEM_PATH:/usr/local/bin" command -v infoconv >/dev/null; then
    echo '==> Reusing installed Mini-NDN prerequisites: infoedit and infoconv'
    return 0
  fi
  dir="$(ensure_fixed_source_tree infoedit "$MININDN_INFOEDIT_URL" \
    "$MININDN_INFOEDIT_COMMIT" | tail -n 1)"
  mkdir -p -- "$BUILD_DIR/install-staging"
  stage_root="$(mktemp -d "$BUILD_DIR/install-staging/minindn-infoedit.XXXXXXXX")"
  run_bounded env -u CFLAGS -u CXXFLAGS -u CPPFLAGS -u LDFLAGS \
    CC=/usr/bin/gcc-10 CXX=/usr/bin/g++-10 PATH="$SYSTEM_PATH" \
    make -C "$dir" -j"$JOBS"
  run env -u CFLAGS -u CXXFLAGS -u CPPFLAGS -u LDFLAGS \
    CC=/usr/bin/gcc-10 CXX=/usr/bin/g++-10 PATH="$SYSTEM_PATH" \
    make -C "$dir" DESTDIR="$stage_root" \
      PREFIX="$GLOBAL_DEPENDENCY_PREFIX" install
  run make -C "$dir" clean
  [[ -x "$stage_root/usr/local/bin/infoedit" && -x "$stage_root/usr/local/bin/infoconv" ]]
  preserve_existing_stage_targets "$stage_root/usr/local"
  install_manifest_tree "$stage_root/usr/local" "$GLOBAL_DEPENDENCY_PREFIX" \
    minindn:infoedit
  if [[ -n "$(git -C "$dir" status --porcelain --untracked-files=all)" ]]; then
    echo "Pinned infoedit source tree is not clean after make clean: $dir" >&2
    return 1
  fi
  rm -rf -- "$stage_root"
}

check_minindn_ndn_base() {
  local tool nfd_version cxx_version
  for tool in nfd nfdc ndnsec; do
    PATH="$SYSTEM_PATH:/usr/local/bin" command -v "$tool" >/dev/null || {
      echo "Mini-NDN profile requires the existing $tool command; it will not replace NFD/ndn-cxx" >&2
      return 1
    }
  done
  nfd_version="$(PATH="$SYSTEM_PATH:/usr/local/bin" nfd --version 2>/dev/null)"
  [[ "$nfd_version" == 24.07* ]] || {
    echo "Mini-NDN v0.7.0 profile is pinned for NFD 24.07; found '$nfd_version'. Existing NFD left untouched." >&2
    return 1
  }
  refresh_global_pkg_config_path
  cxx_version="$(env -u PKG_CONFIG_LIBDIR PKG_CONFIG_PATH="$GLOBAL_PKG_CONFIG_PATH" \
    "$PKG_CONFIG_BIN" --modversion libndn-cxx)"
  [[ "$cxx_version" == 0.9.0 ]] || {
    echo "Mini-NDN v0.7.0 profile is pinned for ndn-cxx 0.9.0; found '$cxx_version'. Existing ndn-cxx left untouched." >&2
    return 1
  }
}

ensure_minindn_boost_iostreams() {
  local version="$BOOST_VERSION_STRING" sha soname dir lib build archive
  soname="libboost_iostreams.so.$version"
  for dir in "$BOOST_LIBRARY_DIR" "$GLOBAL_LIBRARY_DIR"; do
    lib="$dir/libboost_iostreams.so"
    if [[ -e "$lib" || -L "$lib" || -e "$dir/$soname" || -L "$dir/$soname" ]]; then
      [[ -e "$lib" && -e "$dir/$soname" ]] &&
        readelf -d "$dir/$soname" 2>/dev/null | grep -Fq "Library soname: [$soname]" || return 1
      echo "==> Reusing Boost $version iostreams from $dir"
      return 0
    fi
  done
  # A source archive pin is needed only when the matching installed library
  # is absent. System Boost (including 1.90) remains owned by its OS profile.
  case "$version" in
    1.71.0) sha=d73a8da01e8bf8c7eda40b4c84915071a8c8a0df4a6734537ddde4a8580524ee ;;
    1.85.0) sha=7009fe1faa1697476bdc7027703a2badb84e849b7b0baad5086b087b971f8617 ;;
    *)
      echo "No pinned Boost $version archive; refusing to mix Boost versions" >&2
      return 1
      ;;
  esac
  build="$(mktemp -d "$BUILD_DIR/boost-iostreams-$version.XXXXXXXX")"
  archive="$build/boost_${version//./_}.tar.bz2"
  mkdir -p "$build/source" "$build/stage" "$build/install/usr/local/lib"
  run curl --fail --location --retry 3 --output "$archive" \
    "https://archives.boost.io/release/$version/source/${archive##*/}"
  printf '%s  %s\n' "$sha" "$archive" | sha256sum --check --status || return 1
  run tar -xjf "$archive" --strip-components=1 --no-same-owner --no-same-permissions -C "$build/source"
  (
    cd "$build/source"
    run env CC=/usr/bin/gcc-10 CXX=/usr/bin/g++-10 ./bootstrap.sh --with-libraries=iostreams
    run_bounded ./b2 --build-dir="$build/build" --stagedir="$build/stage" --with-iostreams \
      toolset=gcc link=shared runtime-link=shared threading=multi --layout=system "-j$JOBS" stage
  )
  lib="$build/stage/lib/$soname"
  readelf -d "$lib" 2>/dev/null | grep -Fq "Library soname: [$soname]" || return 1
  install -m 0755 "$lib" "$build/install/usr/local/lib/$soname"
  ln -s "$soname" "$build/install/usr/local/lib/libboost_iostreams.so"
  install_manifest_tree "$build/install/usr/local" "$GLOBAL_DEPENDENCY_PREFIX" "boost-iostreams:$version"
  sudo_run /sbin/ldconfig
  rm -rf -- "$build"
}

selected_python_ndn_version() {
  case "$("$PYTHON_BIN" -c 'import sys; print(f"{sys.version_info.major}.{sys.version_info.minor}")')" in
    3.8) printf '0.3' ;;
    3.10) printf '0.5.1' ;;
    3.14) printf '0.5.1' ;;
    *) echo "No supported python-ndn pin for $PYTHON_BIN" >&2; return 2 ;;
  esac
}

install_native_test_python_support() (
  (( NDNSF_INSTALL_DI )) || exit 0
  local enabled=0 test_option stage version test_stage_root
  local -a pip_bootstrap_env=()
  for test_option in "${WAF_CONFIGURE_ARGS[@]}"; do
    [[ "$test_option" != --with-tests ]] || enabled=1
  done
  (( enabled )) || exit 0
  version="$(selected_python_ndn_version)"
  env -u PYTHONPATH -u PYTHONHOME PYTHONNOUSERSITE=1 "$PYTHON_BIN" -I -c 'import cryptography' || {
    echo 'Native process tests require system python3-cryptography; enable system packages or prepare it explicitly.' >&2
    exit 2
  }
  test_stage_root="${TMPDIR:-/tmp}"
  case "$(stat -f -c %T "$test_stage_root")" in
    tmpfs|ramfs) echo 'Native test Python staging requires disk-backed scratch' >&2; exit 2 ;;
  esac
  [[ $(df -B1 --output=avail "$test_stage_root" | tail -n 1) -ge 536870912 ]] || {
    echo 'Native test Python preparation requires 512 MiB free scratch space' >&2; exit 2;
  }
  stage="$(mktemp -d "$test_stage_root/ndnsf-native-test-python.XXXXXXXX")"
  trap 'rm -rf -- "$stage"' EXIT
  mkdir -p -- "$stage/tmp" "$stage/tree/libexec/ndnsf-tests/python"
  prepare_installer_pip "$stage/pip"
  run_bounded env -u PYTHONPATH -u PYTHONHOME PYTHONNOUSERSITE=1 TMPDIR="$stage/tmp" \
    "${pip_bootstrap_env[@]}" \
    "$PYTHON_BIN" -m pip --isolated install --no-cache-dir --no-compile \
    --target "$stage/tree/libexec/ndnsf-tests/python" "python-ndn==$version"
  install_manifest_tree "$stage/tree" "$RUNTIME_PREFIX" ndnsf-test-python
)

minindn_python_site() {
  local python_tag
  python_tag="$("$PYTHON_BIN" -I -c 'import sys; print(f"python{sys.version_info.major}.{sys.version_info.minor}")')"
  printf '%s/ndnsf/mini-ndn/v0.7.0/%s/site-packages\n' "$GLOBAL_LIBRARY_DIR" "$python_tag"
}

write_minindn_site_registration() {
  local mini_site="$1" registration="$2"
  "$PYTHON_BIN" -I - "$mini_site" > "$registration" <<'PY'
import sys

print("import sys; sys.path.insert(0, " + repr(sys.argv[1]) + ")")
PY
}

check_minindn_runtime() {
  local tool mini_site
  for tool in mn mnexec ip tc ovs-vsctl nfd nfdc ndnsec infoedit infoconv; do
    if ! PATH="/usr/local/bin:$SYSTEM_PATH" command -v "$tool" >/dev/null; then
      echo "MiniNDN runtime command missing: $tool" >&2
      return 1
    fi
  done
  mini_site="$(minindn_python_site)"
  if ! cmp -s "$(dirname -- "$mini_site")/source-commits" \
       <(printf '%s\n' "$MININDN_COMMIT" "$MININET_COMMIT"); then
    echo 'Pinned MiniNDN/Mininet installation receipt is missing or stale' >&2
    return 1
  fi
  (
    cd /
    env -u PYTHONPATH -u PYTHONHOME "$PYTHON_BIN" -I -B - "$mini_site" "$QWEN_MININDN" <<'PY' || return 1
from pathlib import Path
import sys
import minindn
import mininet
from minindn.apps.app_manager import AppManager
from minindn.apps.nfd import Nfd
from minindn.helpers.ndn_routing_helper import NdnRoutingHelper
from minindn.minindn import Minindn
from ndn.encoding import Name

if sys.argv[2] == "1":
    import cryptography

expected = Path(sys.argv[1]).resolve()
for module in (minindn, mininet):
    origin = Path(module.__file__).resolve()
    if expected not in origin.parents:
        raise SystemExit(f"{module.__name__} loaded from {origin}, expected {expected}")
print("MININDN_RUNTIME_IMPORTS_OK")
PY
    env -u PYTHONPATH -u PYTHONHOME PYTHONNOUSERSITE=1 \
      "$GLOBAL_DEPENDENCY_PREFIX/bin/mn" --version
  )
}

install_minindn_runtime() (
  local mini_source mininet_source mini_site system_site stage_root mini_stage topology
  local -a pip_env pip_bootstrap_env=()

  check_minindn_ndn_base
  mini_source="$(ensure_fixed_source_tree mini-ndn "$MININDN_REPO_URL" \
    "$MININDN_COMMIT" | tail -n 1)"
  mininet_source="$(ensure_fixed_source_tree mininet "$MININET_REPO_URL" \
    "$MININET_COMMIT" | tail -n 1)"
  if [[ "$FORCE_DEPENDENCIES" != 1 ]] && check_minindn_runtime >/dev/null 2>&1; then
    echo '==> Reusing the pinned global MiniNDN runtime'
    return 0
  fi

  build_fixed_minindn_infoedit

  mini_site="$(minindn_python_site)"
  # Debian's sysconfig purelib can differ from the directories scanned by site.
  system_site="$("$PYTHON_BIN" -I - "$GLOBAL_DEPENDENCY_PREFIX" <<'PY'
from pathlib import Path
import site
import sys

prefix = Path(sys.argv[1])
for value in site.getsitepackages():
    directory = Path(value)
    if prefix in directory.parents and prefix in directory.resolve().parents:
        print(directory)
        break
else:
    raise SystemExit("selected system Python has no global /usr/local site directory")
PY
)"
  mkdir -p -- "$BUILD_DIR/install-staging"
  stage_root="$(mktemp -d "$BUILD_DIR/install-staging/minindn.XXXXXXXX")"
  trap 'rm -rf -- "$stage_root"' EXIT
  mini_stage="$stage_root$mini_site"
  mkdir -p -- "$mini_stage" "$stage_root/src/"{mini-ndn,mininet} \
    "$stage_root$system_site" "$stage_root/usr/local/"{bin,etc/mini-ndn}

  git -C "$mini_source" archive "$MININDN_COMMIT" | tar -xf - -C "$stage_root/src/mini-ndn"
  git -C "$mininet_source" archive "$MININET_COMMIT" | tar -xf - -C "$stage_root/src/mininet"
  prepare_installer_pip "$stage_root/pip"
  pip_env=(env -u PYTHONPATH -u PYTHONHOME PYTHONNOUSERSITE=1 "${pip_bootstrap_env[@]}")
  run "${pip_env[@]}" "$PYTHON_BIN" -m pip --isolated install \
    --no-deps --no-build-isolation --no-compile --target "$mini_stage" \
    "$stage_root/src/mini-ndn" "$stage_root/src/mininet"
  mv -- "$mini_stage/bin/mn" "$stage_root/usr/local/bin/mn"
  run_bounded make -C "$stage_root/src/mininet" "PYTHON=$PYTHON_BIN" CC=/usr/bin/cc \
    "BINDIR=$stage_root/usr/local/bin" install-mnexec
  run "${pip_env[@]}" "$PYTHON_BIN" -m pip --isolated install \
    --no-cache-dir --no-compile --target "$mini_stage" \
    "python-ndn==$(selected_python_ndn_version)"
  write_minindn_site_registration "$mini_site" "$stage_root$system_site/ndnsf-minindn.pth"
  printf '%s\n' "$MININDN_COMMIT" "$MININET_COMMIT" > "$(dirname -- "$mini_stage")/source-commits"
  while IFS= read -r -d '' topology; do
    install -m 0644 "$topology" "$stage_root/usr/local/etc/mini-ndn/"
  done < <(find "$stage_root/src/mini-ndn/topologies" -type f -name '*.conf' -print0)
  [[ -x "$stage_root/usr/local/bin/mn" && -x "$stage_root/usr/local/bin/mnexec" &&
     -f "$mini_stage/minindn/minindn.py" && -f "$mini_stage/mininet/net.py" ]]
  install_manifest_tree "$stage_root/usr/local" "$GLOBAL_DEPENDENCY_PREFIX" minindn-runtime
  check_minindn_runtime
)

install_yolo_minindn_profile() {
  local python_tag torch_version torchvision_version onnxruntime_python_version
  local yolo_prefix stage_root mini_site yolo_site yolo_stage model_stage profile_stage yolo_examples
  local -a pip_env pip_bootstrap_env=()

  case "$("$PYTHON_BIN" -c 'import sys; print(f"{sys.version_info.major}.{sys.version_info.minor}")')" in
    3.8)
      python_tag=python3.8
      torch_version=2.4.1+cpu
      torchvision_version=0.19.1+cpu
      onnxruntime_python_version=1.18.0
      ;;
    3.14)
      python_tag=python3.14
      torch_version=2.14.0+cpu
      torchvision_version=0.29.0+cpu
      onnxruntime_python_version=1.26.0
      ;;
    *)
      echo "--with-yolo-minindn has pinned CPU wheels for Python 3.8 or 3.14, not $PYTHON_BIN" >&2
      return 2
      ;;
  esac

  # The legacy YOLO launcher runs NLSR and ndnping. Native Qwen and YOLO
  # install exact routes through NFD and share the smaller runtime.
  ensure_minindn_boost_iostreams
  build_fixed_minindn_waf_dependency PSync "$MININDN_PSYNC_URL" \
    "$MININDN_PSYNC_COMMIT" 'pkg:PSync >= 0.5.0'
  build_fixed_minindn_waf_dependency NLSR "$MININDN_NLSR_URL" "$MININDN_NLSR_COMMIT" nlsr
  build_fixed_minindn_waf_dependency ndn-tools "$MININDN_TOOLS_URL" \
    "$MININDN_TOOLS_COMMIT" ndnping ndnpingserver
  build_fixed_minindn_waf_dependency ndn-traffic-generator "$MININDN_TRAFFIC_URL" \
    "$MININDN_TRAFFIC_COMMIT" ndn-traffic-client

  mkdir -p -- "$BUILD_DIR/install-staging"
  stage_root="$(mktemp -d "$BUILD_DIR/install-staging/yolo-minindn.XXXXXXXX")"
  mini_site="$(minindn_python_site)"
  yolo_prefix="torch-${torch_version//+/-}-ultralytics-$YOLO_ULTRALYTICS_VERSION"
  yolo_site="$GLOBAL_LIBRARY_DIR/ndnsf/yolo-minindn/$python_tag/$yolo_prefix/site-packages"
  yolo_stage="$stage_root/usr/local/${yolo_site#/usr/local/}"
  mkdir -p -- "$yolo_stage"
  prepare_installer_pip "$stage_root/pip"
  pip_env=(env -u PYTHONPATH -u PYTHONHOME PYTHONNOUSERSITE=1 "${pip_bootstrap_env[@]}")

  echo "==> Installing pinned CPU-only PyTorch and Ultralytics Python packages"
  run "${pip_env[@]}" "$PYTHON_BIN" -m pip --isolated install \
    --no-cache-dir --no-compile --only-binary=:all: --ignore-installed \
    --index-url https://download.pytorch.org/whl/cpu \
    --extra-index-url https://pypi.org/simple --target "$yolo_stage" \
    "torch==$torch_version" "torchvision==$torchvision_version" \
    "ultralytics==$YOLO_ULTRALYTICS_VERSION" \
    "lap==0.5.12" \
    "onnxruntime==$onnxruntime_python_version"

  model_stage="$stage_root/usr/local/share/ndnsf/models/yolo26n.pt"
  profile_stage="$stage_root/usr/local/share/ndnsf/yolo-minindn"
  yolo_examples="$ROOT/examples/python/NDNSF-DistributedInference/yolo_split"
  mkdir -p -- "$(dirname -- "$model_stage")" "$profile_stage/experiments" "$profile_stage/actors"
  install -m 0644 "$ROOT/Experiments/NDNSF_DI_YoloSplit_Minindn.py" \
    "$ROOT/Experiments/NDNSF_NewAPI_Minindn_Perf.py" "$profile_stage/experiments/"
  install -m 0644 "$yolo_examples"/{controller,provider,split_model,user,yolo_split_lib}.py \
    "$profile_stage/actors/"
  run curl --fail --location --retry 3 --output "$stage_root/yolo26n.pt.download" \
    "$YOLO_MODEL_URL"
  printf '%s  %s\n' "$YOLO_MODEL_SHA256" "$stage_root/yolo26n.pt.download" |
    sha256sum --check --status
  install -m 0644 "$stage_root/yolo26n.pt.download" "$model_stage"
  printf '%s\n' "$PYTHON_BIN" > "$profile_stage/python-executable"
  printf '%s\n' "$RUNTIME_LIBRARY_DIR" > "$profile_stage/native-library-dir"
  printf '%s\n' "$mini_site" "$yolo_site" \
    > "$stage_root/usr/local/share/ndnsf/yolo-minindn/python-site-paths"
  printf '%s\n' "$YOLO_MODEL_SHA256" \
    > "$stage_root/usr/local/share/ndnsf/yolo-minindn/yolo26n.sha256"

  mkdir -p -- "$stage_root/usr/local/bin"
  cat > "$stage_root/usr/local/bin/ndnsf-yolo-minindn" <<'LAUNCHER'
#!/usr/bin/env bash
set -euo pipefail

if [[ ${1:-} == --help && $# -eq 1 ]]; then
  echo 'Usage: ndnsf-yolo-minindn [--preflight-only]'
  exit 0
fi
preflight_only=0
if [[ ${1:-} == --preflight-only && $# -eq 1 ]]; then
  preflight_only=1
elif (($#)); then
  echo 'Usage: ndnsf-yolo-minindn [--preflight-only]' >&2
  exit 2
fi
if (( EUID != 0 && ! preflight_only )); then
  command -v sudo >/dev/null 2>&1 || { echo 'Mini-NDN needs root; sudo is unavailable' >&2; exit 1; }
  exec sudo -- "$0" "$@"
fi
prefix="$(dirname -- "$(dirname -- "$(realpath -e -- "$0")")")"
state_dir="$prefix/share/ndnsf/yolo-minindn"
model="$prefix/share/ndnsf/models/yolo26n.pt"
for input in python-executable native-library-dir python-site-paths yolo26n.sha256 \
  experiments/{NDNSF_DI_YoloSplit_Minindn,NDNSF_NewAPI_Minindn_Perf}.py \
  actors/{controller,provider,split_model,user,yolo_split_lib}.py; do
  [[ -f "$state_dir/$input" && -r "$state_dir/$input" ]] || {
    echo "Missing Mini-NDN/YOLO input: $state_dir/$input" >&2
    exit 1
  }
done
python="$(<"$state_dir/python-executable")"
native_lib="$(<"$state_dir/native-library-dir")"
[[ -x "$python" && -r "$native_lib/libndnsf-distributed-inference.so" ]] || {
  echo "Mini-NDN/YOLO runtime missing: $python or $native_lib/libndnsf-distributed-inference.so" >&2
  exit 1
}
[[ -f "$model" ]] || { echo "Cached YOLO model is missing: $model" >&2; exit 1; }
printf '%s  %s\n' "$(<"$state_dir/yolo26n.sha256")" "$model" | sha256sum --check --status || {
  echo 'Cached YOLO model failed SHA-256 verification' >&2
  exit 1
}
mapfile -t python_sites < "$state_dir/python-site-paths"
[[ ${#python_sites[@]} -eq 2 && -d "${python_sites[0]}" && -d "${python_sites[1]}" ]] || {
  echo 'Mini-NDN/YOLO Python package paths are missing' >&2
  exit 1
}

# Report which native binding and DI package the profile actually resolves, and their digests. The
# preflight otherwise proves only that files exist and the model hashes, which is not enough to say what will
# run: a stale binding or a source-tree copy resolves just as successfully.
report_runtime_identity() {
  local py="$1"
  local native_dir="${!#}"
  local sites=("${@:2:$#-2}")
  local identity_status=0
  PYTHONPATH="$(IFS=:; echo "${sites[*]}")" "$py" - <<'IDENTITY' || identity_status=$?
import hashlib, importlib, pathlib, sys
def digest(path):
    return hashlib.sha256(pathlib.Path(path).read_bytes()).hexdigest()
for module in ('ndnsf', 'ndnsf_distributed_inference'):
    try:
        loaded = importlib.import_module(module)
    except Exception as exc:
        print(f'YOLO_MININDN_PACKAGE {module} unavailable={type(exc).__name__}')
        continue
    where = pathlib.Path(loaded.__file__).resolve()
    print(f'YOLO_MININDN_PACKAGE {module} path={where}')
    binding = sorted(where.parent.glob('_ndnsf*.so'))
    for item in binding:
        print(f'YOLO_MININDN_BINDING {item} sha256={digest(item)}')
IDENTITY
  local library="$native_dir/libndnsf-distributed-inference.so"
  if [[ -f "$library" ]]; then
    printf 'YOLO_MININDN_NATIVE_LIBRARY %s sha256=%s\n' \
      "$library" "$(sha256sum -- "$library" | cut -d' ' -f1)"
  else
    printf 'YOLO_MININDN_NATIVE_LIBRARY %s unavailable\n' "$library"
    identity_status=1
  fi
  return "$identity_status"
}

if (( preflight_only )); then
  # The report decides the preflight: an unresolvable binding, a package that is not importable, or a missing
  # native library must fail here rather than be printed beside an OK line.
  if ! report_runtime_identity "$python" "${python_sites[@]}" "$native_lib"; then
    echo 'YOLO_MININDN_RUNTIME_IDENTITY_UNAVAILABLE' >&2
    exit 1
  fi
  echo 'YOLO_MININDN_INSTALLED_INPUTS_OK'
  exit 0
fi

run_root="$(realpath -e -- "${NDNSF_YOLO_RUN_ROOT:-${TMPDIR:-/tmp}}")"
case "$(stat -f -c %T -- "$run_root")" in
  tmpfs|ramfs) echo 'Mini-NDN/YOLO requires disk-backed run storage' >&2; exit 2 ;;
esac
run_dir="$(mktemp -d "$run_root/ndnsf-yolo-run.XXXXXXXX")"
model_cwd="$run_dir/model-cache"
mkdir -p -- "$model_cwd" "$run_dir/tmp" "$run_dir/matplotlib" "$run_dir/torch"
ln -s -- "$model" "$model_cwd/yolo26n.pt"

export PATH="/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin"
export NDNSF_YOLO_PROFILE_DIR="$state_dir" NDNSF_YOLO_NATIVE_LIB="$native_lib"
export NDNSF_YOLO_MODEL="$model"
export NDNSF_YOLO_RUN_DIR="$run_dir"
export NDNSF_YOLO_MODEL_CWD="$model_cwd"
export NDNSF_MININDN_SITE="${python_sites[0]}"
export NDNSF_YOLO_SITE="${python_sites[1]}"
export PYTHONPATH="${python_sites[0]}:${python_sites[1]}"
export PYTHONNOUSERSITE=1 PYTHONPYCACHEPREFIX="$run_dir/pycache"
export TMPDIR="$run_dir/tmp" MPLCONFIGDIR="$run_dir/matplotlib"
export TORCH_HOME="$run_dir/torch" YOLO_CONFIG_DIR="$run_dir/ultralytics-config"
unset DISPLAY GST_PLUGIN_PATH PYTHONHOME SUDO_USER LD_PRELOAD
export LD_LIBRARY_PATH="$native_lib"
cd -- "$run_dir"

set -o pipefail
"$python" - 2>&1 <<'PY' | tee "$run_dir/launcher.log"
import os
from pathlib import Path
import sys
import subprocess

profile_dir = Path(os.environ['NDNSF_YOLO_PROFILE_DIR'])
run_dir = Path(os.environ['NDNSF_YOLO_RUN_DIR']).resolve()
model = Path(os.environ['NDNSF_YOLO_MODEL']).resolve()
model_cwd = Path(os.environ['NDNSF_YOLO_MODEL_CWD']).resolve()
mini_site = os.environ['NDNSF_MININDN_SITE']
yolo_site = os.environ['NDNSF_YOLO_SITE']
py_dir = profile_dir / 'actors'
python_path = ':'.join((
    mini_site,
    yolo_site,
    str(py_dir),
    '/usr/lib/python3/dist-packages',
))
os.environ['PYTHONPATH'] = python_path
sys.path.insert(0, str(profile_dir / 'experiments'))

import NDNSF_DI_YoloSplit_Minindn as experiment
import minindn.minindn as minindn_impl

two_node_topology = run_dir / 'minindn-two-node.conf'
two_node_topology.write_text(
    '[nodes]\nucla:\nwustl:\n\n'
    '[links]\nucla:wustl delay=1ms bw=1000\n',
    encoding='utf-8',
)
experiment.TOPO = two_node_topology
experiment.PY_DIR = py_dir
experiment.OUT = run_dir / 'experiment'
experiment.ARTIFACT_CACHE_ROOT = run_dir / 'artifacts'
experiment.CONFIG = experiment.OUT / 'yolo_policy.yaml'
experiment.GEN_POLICY = str(run_dir / 'generated-policy')

# The existing two-stage harness normally uses a third host for controller and
# user roles. Co-locate those roles with Stage 0 so this launcher really creates
# only two Mininet hosts while retaining the unmodified experiment code.
mininet_getitem = minindn_impl.Mininet.__getitem__
def two_node_getitem(net, name):
    return mininet_getitem(net, 'ucla' if name == 'memphis' else name)
minindn_impl.Mininet.__getitem__ = two_node_getitem

minindn_init = experiment.Minindn.__init__
def verify_two_node_topology(self, *args, **kwargs):
    minindn_init(self, *args, **kwargs)
    names = sorted(node.name for node in self.net.hosts)
    if names != ['ucla', 'wustl']:
        raise RuntimeError(f'expected exactly two Mini-NDN hosts, found {names}')
    print(f'MININDN_TWO_NODE_TOPOLOGY_OK nodes={names}', flush=True)
experiment.Minindn.__init__ = verify_two_node_topology

def isolated_python_path():
    return python_path

def isolated_python_cmd(script, argv):
    args = ' '.join([experiment.perf.shell_quote(str(py_dir / script))] +
                    [experiment.perf.shell_quote(str(arg)) for arg in argv])
    return (f'cd {experiment.perf.shell_quote(str(model_cwd))} && '
            f'exec {experiment.perf.shell_quote(sys.executable)} {args}')

def generate_cached_policy():
    experiment.OUT.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ, PYTHONPATH=python_path)
    subprocess.run([
        sys.executable,
        str(py_dir / 'split_model.py'),
        '--model', str(model),
        '--input-size', '32',
        '--auto-split',
        '--out-dir', str(experiment.OUT / 'model'),
        '--policy', str(experiment.CONFIG),
        # Pin the file anchor up front. Without it the generated schema falls back to
        # `trust-anchor { type any }`, which the runtime rejects before the controller can start.
        '--trust-anchor-file', str(experiment.OUT / 'security' / 'di-root.cert'),
    ], cwd=str(run_dir), env=env, check=True)

experiment.build_python_path = isolated_python_path
experiment.python_cmd = isolated_python_cmd
experiment.generate_auto_split_policy = generate_cached_policy

app_env = experiment.perf.app_env
def installed_app_env(*args):
    environment = app_env(*args)
    environment['LD_LIBRARY_PATH'] = os.environ['NDNSF_YOLO_NATIVE_LIB']
    return environment
experiment.perf.app_env = installed_app_env

# The stock cleanUp calls host-level `nfd-stop` before `mn --clean`. The
# experiment owns this topology; ndn.stop() tears down its exact network.
experiment.Minindn.cleanUp = staticmethod(lambda: None)
parse_args = experiment.Minindn.parseArgs
def isolated_minindn_args(parent):
    parser = parse_args(parent)
    parser.set_defaults(workDir=str(run_dir / 'minindn-work'), resultDir=None)
    return parser
experiment.Minindn.parseArgs = staticmethod(isolated_minindn_args)

print(f'YOLO_MININDN_RUN_DIR={run_dir}', flush=True)
print('YOLO_MININDN_HOST_LAYOUT=ucla(controller,user,stage0),wustl(stage1)', flush=True)
experiment.main()
PY
LAUNCHER
  chmod 0755 "$stage_root/usr/local/bin/ndnsf-yolo-minindn"

  echo '==> Installing YOLO CPU packages, model cache, and launcher'
  preserve_existing_stage_targets "$stage_root/usr/local"
  install_manifest_tree "$stage_root/usr/local" "$GLOBAL_DEPENDENCY_PREFIX" \
    yolo-minindn-runtime
  run env -u PYTHONHOME PYTHONNOUSERSITE=1 PYTHONPATH="$mini_site:$yolo_site" \
    MPLCONFIGDIR="$TMPDIR/matplotlib" YOLO_CONFIG_DIR="$TMPDIR/ultralytics" \
    "$PYTHON_BIN" - "$YOLO_ULTRALYTICS_VERSION" "$torch_version" \
    "$torchvision_version" "$onnxruntime_python_version" <<'PY'
import importlib.metadata
import lap
import onnxruntime
import torch
import torchvision
import ultralytics
from minindn.minindn import Minindn
from minindn.helpers.ndn_routing_helper import NdnRoutingHelper
import mininet
import igraph
from ndn.encoding import Name, parse_data

expected_ultralytics, expected_torch, expected_torchvision, expected_onnxruntime = __import__('sys').argv[1:]
assert importlib.metadata.version('ultralytics') == expected_ultralytics
assert onnxruntime.__version__ == expected_onnxruntime, onnxruntime.__version__
assert 'CPUExecutionProvider' in onnxruntime.get_available_providers()
assert torch.__version__ == expected_torch, torch.__version__
assert torchvision.__version__ == expected_torchvision, torchvision.__version__
assert torch.version.cuda is None, torch.version.cuda
assert Minindn and NdnRoutingHelper and mininet and igraph and ultralytics and lap
assert Name and parse_data
print('MININDN_YOLO_PYTHON_IMPORTS_OK')
PY
  printf '%s  %s\n' "$YOLO_MODEL_SHA256" \
    "$GLOBAL_DEPENDENCY_PREFIX/share/ndnsf/models/yolo26n.pt" | sha256sum --check --status
  sudo_run ldconfig
  rm -rf -- "$stage_root"
  echo '==> Mini-NDN/YOLO profile installed; start a real two-stage run with ndnsf-yolo-minindn'
}

build_cmake_dependency() {
  local name="$1"
  local pkg="$2"
  local url="$3"
  local minimum="$4"
  local dir build_dir install_stage
  local dependency_prefix="$GLOBAL_DEPENDENCY_PREFIX"

  if [[ "$name" == "NAC-ABE" ]]; then
    [[ -n "$NAC_SDK_PREFIX" ]] || { echo 'Select the locked NAC SDK before building.' >&2; return 1; }
    if [[ "$FORCE_DEPENDENCIES" != "1" ]] && verify_nac_sdk; then
      echo "==> Locked NAC SDK already installed: $NAC_SDK_PREFIX"
      return
    fi
  elif [[ "$FORCE_DEPENDENCIES" != "1" ]] && is_pkg_installed "$pkg" "$minimum"; then
    echo "==> $name already installed ($pkg); skipping"
    return
  fi

  dir="$(ensure_source_tree "$name" "$url" | tail -n 1)"
  if [[ "$name" == "NAC-ABE" ]]; then
    build_dir="$(mktemp -d "$BUILD_DIR/nac-build.XXXXXXXX")" || return 1
    dependency_prefix="$NAC_SDK_PREFIX"
    install_stage="$(mktemp -d "$BUILD_DIR/nac-install-stage.XXXXXXXX")"
    echo "==> Building the published NAC source in $build_dir; install staging: $install_stage"
  else
    build_dir="$dir/.ndnsf-global-build-${name//[^A-Za-z0-9]/_}-$$"
    install_stage="$BUILD_DIR/install-staging/$name/usr/local"
  fi
  mkdir -p -- "$install_stage"
  echo "==> Building dependency $name"
  if [[ "$name" == "NAC-ABE" && -n "$OPENABE_PREFIX" && -f "$OPENABE_PREFIX/lib/libopenabe.so" ]]; then
    run_bounded bash -e -c "cd \"\$1\" && env \
      -u PKG_CONFIG_LIBDIR -u BOOST_ROOT -u BOOST_INCLUDEDIR -u BOOST_LIBRARYDIR \
      PKG_CONFIG_PATH='$GLOBAL_PKG_CONFIG_PATH' \
      PATH='$SYSTEM_PATH' CC=/usr/bin/gcc-10 CXX=/usr/bin/g++-10 LD=/usr/bin/ld \
      AR=/usr/bin/ar RANLIB=/usr/bin/ranlib \
      CMAKE_PREFIX_PATH='$OPENABE_PREFIX' \
      CMAKE_INCLUDE_PATH='$OPENABE_PREFIX/include' \
      CMAKE_LIBRARY_PATH='$OPENABE_PREFIX/lib' \
      CPPFLAGS='-I$OPENABE_PREFIX/include' \
      CXXFLAGS='-I$OPENABE_PREFIX/include' \
      LDFLAGS='-L$OPENABE_PREFIX/lib -Wl,-rpath,$OPENABE_PREFIX/lib' \
      LD_LIBRARY_PATH='$OPENABE_PREFIX/lib' \
      cmake -S . -B \"\$2\" \
        -DCMAKE_C_COMPILER=/usr/bin/gcc-10 -DCMAKE_CXX_COMPILER=/usr/bin/g++-10 \
        -DCMAKE_LINKER=/usr/bin/ld -DCMAKE_AR=/usr/bin/ar -DCMAKE_RANLIB=/usr/bin/ranlib \
        -DCMAKE_INSTALL_PREFIX='$dependency_prefix' \
        -DBoost_NO_BOOST_CMAKE=ON -DBoost_NO_SYSTEM_PATHS=ON \
        -DBOOST_INCLUDEDIR='$BOOST_INCLUDE_DIR' -DBOOST_LIBRARYDIR='$BOOST_LIBRARY_DIR' \
        -DCMAKE_BUILD_RPATH='$OPENABE_PREFIX/lib' \
        -DCMAKE_INSTALL_RPATH='$OPENABE_PREFIX/lib' && \
      env -u PKG_CONFIG_PATH -u CMAKE_PREFIX_PATH -u CMAKE_INCLUDE_PATH \
        -u CMAKE_LIBRARY_PATH -u CMAKE_FRAMEWORK_PATH -u CMAKE_APPBUNDLE_PATH \
        -u CXXFLAGS -u CFLAGS -u CPPFLAGS -u LDFLAGS -u LD_LIBRARY_PATH \
        -u LIBRARY_PATH -u CPATH -u C_INCLUDE_PATH -u CPLUS_INCLUDE_PATH \
        -u BOOST_ROOT -u BOOST_INCLUDEDIR -u BOOST_LIBRARYDIR \
        PATH='$SYSTEM_PATH' CC=/usr/bin/gcc-10 CXX=/usr/bin/g++-10 LD=/usr/bin/ld \
        AR=/usr/bin/ar RANLIB=/usr/bin/ranlib \
        cmake --build \"\$2\" --parallel '$JOBS'" _ "$dir" "$build_dir"
  else
    run_bounded bash -e -c "cd \"\$1\" && env \
      -u PKG_CONFIG_PATH -u CMAKE_PREFIX_PATH -u CMAKE_INCLUDE_PATH -u CMAKE_LIBRARY_PATH \
      -u CMAKE_FRAMEWORK_PATH -u CMAKE_APPBUNDLE_PATH -u CXXFLAGS \
      -u CFLAGS -u CPPFLAGS -u LDFLAGS -u LD_LIBRARY_PATH \
      -u LIBRARY_PATH -u CPATH -u C_INCLUDE_PATH -u CPLUS_INCLUDE_PATH \
      -u BOOST_ROOT -u BOOST_INCLUDEDIR -u BOOST_LIBRARYDIR \
      PATH='$SYSTEM_PATH' CC=/usr/bin/gcc-10 CXX=/usr/bin/g++-10 LD=/usr/bin/ld \
      AR=/usr/bin/ar RANLIB=/usr/bin/ranlib \
      cmake -S . -B \"\$2\" \
      -DCMAKE_C_COMPILER=/usr/bin/gcc-10 -DCMAKE_CXX_COMPILER=/usr/bin/g++-10 \
      -DCMAKE_LINKER=/usr/bin/ld -DCMAKE_AR=/usr/bin/ar -DCMAKE_RANLIB=/usr/bin/ranlib \
        -DCMAKE_INSTALL_PREFIX='$dependency_prefix' \
      -DBoost_NO_BOOST_CMAKE=ON -DBoost_NO_SYSTEM_PATHS=ON \
      -DBOOST_INCLUDEDIR='$BOOST_INCLUDE_DIR' -DBOOST_LIBRARYDIR='$BOOST_LIBRARY_DIR' && \
      env -u PKG_CONFIG_PATH -u CMAKE_PREFIX_PATH -u CMAKE_INCLUDE_PATH \
        -u CMAKE_LIBRARY_PATH -u CMAKE_FRAMEWORK_PATH -u CMAKE_APPBUNDLE_PATH \
        -u CXXFLAGS -u CFLAGS -u CPPFLAGS -u LDFLAGS -u LD_LIBRARY_PATH \
        -u LIBRARY_PATH -u CPATH -u C_INCLUDE_PATH -u CPLUS_INCLUDE_PATH \
        -u BOOST_ROOT -u BOOST_INCLUDEDIR -u BOOST_LIBRARYDIR \
        PATH='$SYSTEM_PATH' CC=/usr/bin/gcc-10 CXX=/usr/bin/g++-10 LD=/usr/bin/ld \
        AR=/usr/bin/ar RANLIB=/usr/bin/ranlib \
        cmake --build \"\$2\" --parallel '$JOBS'" _ "$dir" "$build_dir"
  fi
  echo "==> Installing dependency $name"
  if [[ "$name" == "NAC-ABE" ]]; then
    run env -u BOOST_ROOT -u BOOST_INCLUDEDIR -u BOOST_LIBRARYDIR \
      PATH="$SYSTEM_PATH" DESTDIR="$install_stage" cmake --install "$build_dir"
    install_manifest_tree "$install_stage$GLOBAL_DEPENDENCY_PREFIX" \
      "$GLOBAL_DEPENDENCY_PREFIX" "$name"
    sudo_run ldconfig
    record_source_receipt "$name" "$dependency_prefix"
    verify_nac_sdk || { echo "Installed NAC SDK failed verification; preserved $build_dir and $install_stage" >&2; return 1; }
    rm -rf -- "$build_dir" "$install_stage"
    return
  fi
  run bash -e -c "cd \"\$1\" && env -u BOOST_ROOT -u BOOST_INCLUDEDIR \
    -u BOOST_LIBRARYDIR PATH='$SYSTEM_PATH' CC=/usr/bin/gcc-10 CXX=/usr/bin/g++-10 \
    LD=/usr/bin/ld AR=/usr/bin/ar RANLIB=/usr/bin/ranlib \
    cmake --install \"\$2\" --prefix \"\$3\"" _ "$dir" "$build_dir" "$install_stage"
  install_manifest_tree "$install_stage" "$GLOBAL_DEPENDENCY_PREFIX" "$name"
  rm -rf "$build_dir"
  rm -rf -- "$BUILD_DIR/install-staging/$name"
  sudo_run ldconfig
  record_source_receipt "$name"
}

has_onnxruntime_sdk() {
  has_global_sdk_pkg onnxruntime 1.20.0 libonnxruntime.so || return 1
  local includedir
  includedir="$(pkg_config --variable=includedir onnxruntime 2>/dev/null)" || return 1
  [[ -f "$includedir/onnxruntime_c_api.h" && -f "$includedir/onnxruntime_cxx_api.h" ]]
}

has_onnx_full_proto_sdk() {
  local config="$GLOBAL_ONNX_PREFIX/lib/cmake/ONNX/ONNXConfigVersion.cmake"
  [[ -f "$config" && -f "$GLOBAL_ONNX_PREFIX/include/onnx/checker.h" && \
     -f "$GLOBAL_ONNX_PREFIX/include/onnx/shape_inference/implementation.h" && \
     -f "$GLOBAL_ONNX_PREFIX/lib/libonnx.a" && \
     -f "$GLOBAL_ONNX_PREFIX/lib/libonnx_proto.a" ]] || return 1
  /usr/bin/grep -Fq 'set(PACKAGE_VERSION "1.17.0")' "$config" || return 1
  /usr/bin/ar t "$GLOBAL_ONNX_PREFIX/lib/libonnx.a" >/dev/null 2>&1 &&
    /usr/bin/ar t "$GLOBAL_ONNX_PREFIX/lib/libonnx_proto.a" >/dev/null 2>&1
}

has_global_tokenizer_bridge() {
  local archive="$GLOBAL_LIBRARY_DIR/libndnsf_tokenizer_bridge.a" symbols symbol
  [[ -f "$archive" ]] || return 1
  symbols="$(/usr/bin/nm -g --defined-only "$archive" 2>/dev/null)" || return 1
  for symbol in ndi_token_create ndi_token_encode ndi_token_decode \
      ndi_token_decode_stable ndi_token_free ndi_token_destroy; do
    /usr/bin/grep -Eq "[[:space:]]${symbol}$" <<< "$symbols" || return 1
  done
}

install_host_sdk_prerequisites() {
  (( NDNSF_INSTALL_DI )) || return 0
  local ort_version ort_url ort_sha ort_bytes ort_prefix
  local onnx_version onnx_url onnx_ref onnx_commit onnx_prefix
  local crate rust_minimum bridge_path workspace archive extracted pc_file
  local rust_bundle_version rust_bundle_url rust_bundle_sha rust_toolchain
  local cargo_bin rustc_bin
  local stage build_dir actual_commit rust_version bridge_stage
  # Reusing a complete installed SDK needs no download metadata. Keep the
  # pinned lock mandatory whenever any SDK must actually be installed.
  if has_onnxruntime_sdk && has_onnx_full_proto_sdk && has_global_tokenizer_bridge; then
    echo '==> Complete host SDK prerequisites already installed; reusing'
    return 0
  fi
  ort_version="$(host_sdk_lock_field onnxRuntimeCpp.version)"
  ort_url="$(host_sdk_lock_field onnxRuntimeCpp.url)"
  ort_sha="$(host_sdk_lock_field onnxRuntimeCpp.sha256)"
  ort_bytes="$(host_sdk_lock_field onnxRuntimeCpp.bytes)"
  ort_prefix="$(host_sdk_lock_field onnxRuntimeCpp.installPrefix)"
  onnx_version="$(host_sdk_lock_field onnxFullProto.version)"
  onnx_url="$(host_sdk_lock_field onnxFullProto.url)"
  onnx_ref="$(host_sdk_lock_field onnxFullProto.ref)"
  onnx_commit="$(host_sdk_lock_field onnxFullProto.commit)"
  onnx_prefix="$(host_sdk_lock_field onnxFullProto.installPrefix)"
  crate="$(host_sdk_lock_field tokenizerBridge.crate)"
  rust_minimum="$(host_sdk_lock_field tokenizerBridge.rustMinimum)"
  rust_bundle_version="$(host_sdk_lock_field tokenizerBridge.rustBundleVersion)"
  rust_bundle_url="$(host_sdk_lock_field tokenizerBridge.rustBundleUrl)"
  rust_bundle_sha="$(host_sdk_lock_field tokenizerBridge.rustBundleSha256)"
  bridge_path="$(host_sdk_lock_field tokenizerBridge.installPath)"
  workspace="$BUILD_DIR/host-sdk-work"
  mkdir -p -- "$workspace"

  if has_onnxruntime_sdk; then
    echo "==> ONNX Runtime SDK $(pkg_config --modversion onnxruntime) already installed; reusing"
  else
    if [[ -e "$ort_prefix" || -L "$ort_prefix" ]]; then
      echo "Existing ONNX Runtime prefix is incomplete or incompatible; refusing to overwrite: $ort_prefix" >&2
      return 1
    fi
    archive="$workspace/onnxruntime-${ort_version}-linux-x64.tgz"
    extracted="$workspace/onnxruntime-${ort_version}"
    stage="$workspace/onnxruntime-stage"
    run wget -O "$archive" "$ort_url"
    [[ "$(/usr/bin/stat -c '%s' "$archive")" == "$ort_bytes" ]] || {
      echo "ONNX Runtime archive size does not match the host SDK lock" >&2
      return 1
    }
    printf '%s  %s\n' "$ort_sha" "$archive" | /usr/bin/sha256sum --check --status || {
      echo "ONNX Runtime archive SHA-256 does not match the host SDK lock" >&2
      return 1
    }
    mkdir -p -- "$extracted" "$stage"
    run tar -xzf "$archive" --strip-components=1 -C "$extracted"
    [[ -f "$extracted/include/onnxruntime_c_api.h" && \
       -f "$extracted/lib/libonnxruntime.so" ]] || {
      echo "Downloaded ONNX Runtime archive is missing required C++ SDK files" >&2
      return 1
    }
    cp -a "$extracted/." "$stage/"
    mkdir -p -- "$stage/lib/pkgconfig"
    pc_file="$stage/lib/pkgconfig/onnxruntime.pc"
    printf '%s\n' \
      "prefix=$ort_prefix" \
      'exec_prefix=${prefix}' \
      'libdir=${exec_prefix}/lib' \
      'includedir=${prefix}/include' \
      'Name: onnxruntime' \
      'Description: ONNX Runtime CPU C++ SDK' \
      "Version: $ort_version" \
      'Libs: -L${libdir} -Wl,-rpath,${libdir} -lonnxruntime' \
      'Cflags: -I${includedir}' > "$pc_file"
    install_manifest_tree "$stage" "$ort_prefix" "onnxruntime-sdk:$ort_version"
    rm -rf -- "$archive" "$extracted" "$stage"
    echo "==> Installed locked ONNX Runtime SDK $ort_version at $ort_prefix"
  fi

  if has_onnx_full_proto_sdk; then
    echo "==> ONNX full-protobuf SDK $onnx_version already installed; reusing"
  else
    if [[ -e "$onnx_prefix" || -L "$onnx_prefix" ]]; then
      echo "Existing ONNX prefix is incomplete or not version $onnx_version; refusing to overwrite: $onnx_prefix" >&2
      return 1
    fi
    local source_dir="$workspace/onnx-$onnx_version-source"
    local install_stage="$workspace/onnx-$onnx_version-stage"
    build_dir="$workspace/onnx-$onnx_version-build"
    if [[ -e "$source_dir" || -L "$source_dir" ]]; then
      [[ ! -L "$source_dir" && -d "$source_dir/.git" &&
         "$(git -C "$source_dir" remote get-url origin)" == "$onnx_url" &&
         -z "$(git -C "$source_dir" status --porcelain --untracked-files=all)" ]] || {
        echo "Cannot reuse ONNX source checkout: $source_dir" >&2
        return 1
      }
      echo "==> Reusing ONNX source checkout: $source_dir"
    else
      run git clone --depth=1 --no-tags --branch "$onnx_ref" "$onnx_url" "$source_dir"
    fi
    actual_commit="$(git -C "$source_dir" rev-parse HEAD)"
    [[ "$actual_commit" == "$onnx_commit" ]] || {
      echo "ONNX source commit $actual_commit differs from the host SDK lock $onnx_commit" >&2
      return 1
    }
    [[ "$(<"$source_dir/VERSION_NUMBER")" == "$onnx_version" ]] || {
      echo "ONNX source version does not match the host SDK lock" >&2
      return 1
    }
    record_source_checkout "onnx-full-proto" "$onnx_url" "$onnx_commit" \
      "$source_dir" "$workspace"
    mkdir -p -- "$install_stage"
    run env -u CFLAGS -u CXXFLAGS -u CPPFLAGS -u LDFLAGS \
      -u CMAKE_PREFIX_PATH -u CMAKE_INCLUDE_PATH -u CMAKE_LIBRARY_PATH \
      PATH="$SYSTEM_PATH" CC=/usr/bin/gcc-10 CXX=/usr/bin/g++-10 \
      cmake -S "$source_dir" -B "$build_dir" \
        -DCMAKE_C_COMPILER=/usr/bin/gcc-10 -DCMAKE_CXX_COMPILER=/usr/bin/g++-10 \
        -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$install_stage" \
        -DCMAKE_INSTALL_LIBDIR=lib -DBUILD_ONNX_PYTHON=OFF \
        -DONNX_BUILD_TESTS=OFF -DONNX_GEN_PB_TYPE_STUBS=OFF \
        -DONNX_USE_LITE_PROTO=OFF
    run_bounded cmake --build "$build_dir" --parallel "$JOBS"
    run cmake --install "$build_dir" --prefix "$install_stage"
    local staged_config="$install_stage/lib/cmake/ONNX/ONNXConfigVersion.cmake"
    [[ -f "$staged_config" && -f "$install_stage/include/onnx/checker.h" && \
       -f "$install_stage/include/onnx/shape_inference/implementation.h" && \
       -f "$install_stage/lib/libonnx.a" && \
       -f "$install_stage/lib/libonnx_proto.a" ]] || {
      echo "ONNX build did not stage the full-protobuf C++ SDK" >&2
      return 1
    }
    install_manifest_tree "$install_stage" "$onnx_prefix" "onnx-full-proto-sdk:$onnx_version"
    rm -rf -- "$install_stage" "$build_dir"
    echo "==> Installed locked ONNX full-protobuf SDK $onnx_version at $onnx_prefix"
  fi

  if has_global_tokenizer_bridge; then
    echo "==> Rust tokenizer bridge already installed; reusing"
  else
    if [[ -e "$bridge_path" || -L "$bridge_path" ]]; then
      echo "Existing tokenizer bridge archive is incompatible; refusing to overwrite: $bridge_path" >&2
      return 1
    fi
    cargo_bin="$(command -v cargo || true)"
    rustc_bin="$(command -v rustc || true)"
    rust_version=""
    if [[ -n "$cargo_bin" && -n "$rustc_bin" ]]; then
      rust_version="$("$rustc_bin" --version | /usr/bin/awk '{print $2}')"
    fi
    if [[ -z "$rust_version" || \
        "$(printf '%s\n' "$rust_minimum" "$rust_version" | /usr/bin/sort -V | /usr/bin/head -n 1)" != "$rust_minimum" ]]; then
      rust_toolchain="$workspace/rust-$rust_bundle_version"
      if [[ ! -x "$rust_toolchain/bin/rustc" || ! -x "$rust_toolchain/bin/cargo" ]]; then
        archive="$workspace/rust-$rust_bundle_version-x86_64-unknown-linux-gnu.tar.xz"
        extracted="$workspace/rust-$rust_bundle_version-extracted"
        run wget -O "$archive" "$rust_bundle_url"
        printf '%s  %s\n' "$rust_bundle_sha" "$archive" | /usr/bin/sha256sum --check --status || {
          echo 'Rust bundle SHA-256 does not match the host SDK lock' >&2
          return 1
        }
        mkdir -p -- "$extracted" "$rust_toolchain"
        run tar -xJf "$archive" --strip-components=1 -C "$extracted"
        run "$extracted/install.sh" --prefix="$rust_toolchain" --disable-ldconfig
        rm -rf -- "$archive" "$extracted"
      fi
      rustc_bin="$rust_toolchain/bin/rustc"
      cargo_bin="$rust_toolchain/bin/cargo"
      rust_version="$("$rustc_bin" --version | /usr/bin/awk '{print $2}')"
      [[ "$rust_version" == "$rust_bundle_version" ]] || {
        echo "Locked Rust bundle version mismatch: $rust_version" >&2
        return 1
      }
    fi
    run_bounded env CARGO_HOME="$workspace/cargo-home" \
      CARGO_TARGET_DIR="$workspace/cargo-target" \
      RUSTC="$rustc_bin" PATH="$SYSTEM_PATH" "$cargo_bin" build --locked --release \
        --manifest-path "$ROOT/$crate/Cargo.toml"
    archive="$workspace/cargo-target/release/libndnsf_tokenizer_bridge.a"
    [[ -f "$archive" ]] || {
      echo "Cargo did not produce the locked tokenizer static archive" >&2
      return 1
    }
    bridge_stage="$workspace/tokenizer-bridge-stage"
    mkdir -p -- "$bridge_stage/lib"
    install -m 0644 "$archive" "$bridge_stage/lib/$(basename -- "$bridge_path")"
    install_manifest_tree "$bridge_stage" "$GLOBAL_DEPENDENCY_PREFIX" tokenizer-bridge
    rm -rf -- "$bridge_stage"
    has_global_tokenizer_bridge || {
      echo "Installed tokenizer bridge is missing expected C ABI symbols" >&2
      return 1
    }
    echo "==> Installed locked Rust tokenizer bridge at $bridge_path"
  fi
}

install_external_dependencies() {
  echo "==> Checking external NDN dependencies"
  echo "==> Dependency source directory: $DEPS_DIR"
  # SDKs are prepared from the dedicated version/hash lock before this gate.
  if (( NDNSF_INSTALL_DI )); then
    check_waf_inventory --sdk-only
    require_global_sdk_pkg "onnxruntime" "1.20.0" "libonnxruntime.so"
    require_global_file "$GLOBAL_ONNX_PREFIX/lib/libonnx.a"
    require_global_file "$GLOBAL_ONNX_PREFIX/lib/libonnx_proto.a"
    require_global_file "$GLOBAL_LIBRARY_DIR/libndnsf_tokenizer_bridge.a"
    require_global_file "$GLOBAL_ONNX_PREFIX/include/onnx/checker.h"
    require_global_file "$GLOBAL_ONNX_PREFIX/include/onnx/shape_inference/implementation.h"
  fi
  probe_configured_openssl_api
  if [[ -f "$GLOBAL_IDENTITY_FILE" ]] && ! has_global_dependency_identity; then
    if (( NDNSF_INSTALL_DI )) && ! has_global_onnx_identity; then
      echo "Global ONNX Runtime identity changed; this installer cannot rebuild ONNX Runtime. Reinstall the canonical global SDK and refresh the identity receipt before continuing." >&2
      exit 1
    fi
    echo "==> Global identity is stale; individual package probes determine what must be rebuilt"
  fi
  require_global_boost
  build_waf_dependency "ndn-cxx" "libndn-cxx" "$NDNCXX_REPO_URL" "$MIN_NDNCXX_VERSION"
  build_waf_dependency "NFD" "" "$NFD_REPO_URL" ""
  build_waf_dependency "ndn-svs" "libndn-svs" "$NDNSVS_REPO_URL" "$MIN_NDNSVS_VERSION"
  build_waf_dependency "NDNSD" "ndnsd" "$NDNSD_REPO_URL" "$MIN_NDNSD_VERSION"
  build_openabe_dependency
  build_cmake_dependency "NAC-ABE" "libnac-abe" "$NACABE_REPO_URL" "$MIN_NACABE_VERSION"
  write_global_dependency_identity
  require_global_external_closure
  check_waf_inventory
}

check_qwen_installed_programs() {
  local program
  for program in bin/App_ServiceController bin/DI_NativeArtifactAuthority bin/DI_NativeRequester \
      bin/di-native-provider libexec/ndnsf-di/DI_NativeOnnxAssemblyWorker bin/multiturn-oracle; do
    [[ -f "$RUNTIME_PREFIX/$program" && -x "$RUNTIME_PREFIX/$program" ]] || {
      echo "Missing installed Qwen executable: $RUNTIME_PREFIX/$program" >&2
      return 1
    }
  done
  echo 'Qwen executables installed; this is NOT an inference PASS.'
  echo 'Prepare the fixed Qwen assets and deployment, then run the installed MiniNDN validation.'
  echo 'See Experiments/guides/local-validation.md for the installed validation commands.'
}

cd "$ROOT"

if [[ -n "$PREPARE_EXPERIMENT" ]]; then
  prepare_command=("$PYTHON_BIN" -B "$RUNTIME_PREFIX/share/ndnsf/Experiments/prepare-native-deployment.py"
    --profile "$PREPARE_EXPERIMENT" --prefix "$RUNTIME_PREFIX"
    --asset-manifest "$EXPERIMENT_ASSET_MANIFEST" --work-root "$EXPERIMENT_WORK_ROOT"
    --namespace "$EXPERIMENT_NAMESPACE")
  (( ! EXPERIMENT_OFFLINE )) || prepare_command+=(--offline)
  if (( PLAN_ONLY )); then
    printf 'Installed experiment preparation (no writes): '
    printf '%q ' "${prepare_command[@]}"
    printf '\n'
    exit 0
  fi
  [[ -f "${prepare_command[2]}" ]] || {
    echo "Installed preparation tool missing: ${prepare_command[2]}" >&2
    echo 'Install the DI native tools and ndnsf-di-ops owner CLI into the selected prefix first.' >&2
    exit 2
  }
  exec "${prepare_command[@]}"
fi

# One public entry point; configure.sh only translates legacy arguments.
if (( UNINSTALL_STACK )); then
  if [[ "$(readlink -f "$PYTHON_BIN")" != "$(readlink -f /usr/bin/python3)" ]]; then
    echo '--uninstall requires the system /usr/bin/python3 used by pip installation' >&2
    exit 2
  fi
  PYTHON_BIN=/usr/bin/python3
  uninstall_stack
  exit $?
fi

if (( NDNSF_INSTALL_DI && ! CONFIGURE_ONLY && ! CHECK_DEPENDENCIES )) && [[ "$INSTALL_DEPENDENCIES" != 0 ]]; then
  # Validate the pinned source before apt or any other system mutation.
  validate_host_sdk_lock
fi

if (( PLAN_ONLY )); then
  echo "NDNSF native destination: $RUNTIME_PREFIX (libraries: $RUNTIME_LIBRARY_DIR)"
  echo "NDNSF components: $NATIVE_COMPONENT_PROFILE ($component_closure)"
  if (( CONFIGURE_ONLY )); then
    echo "Mode: configure-only; OS package installation=$INSTALL_SYSTEM_PACKAGES"
  else
    echo "Mode: stack; source installation=$INSTALL_DEPENDENCIES; deps-only=$DEPS_ONLY; ndn-cxx-only=$NDNCXX_ONLY; check-only=$CHECK_DEPENDENCIES"
    "$PYTHON_BIN" "$SOURCE_HELPER" plan --lock "$LOCK_FILE"
    echo "NFD: $NFD_REPO_URL commit=$NFD_COMMIT (fixed runtime source)"
    echo "Install prefix: $GLOBAL_DEPENDENCY_PREFIX; source directory: $DEPS_DIR"
  fi
  if (( NDNSF_INSTALL_DI )); then
    echo 'The full install reuses or installs the host SDKs pinned in packaging/host-sdk-dependencies.lock.json.'
    echo 'Configure-only mode requires ONNX Runtime 1.20+, ONNX 1.17 full-protobuf, and the tokenizer bridge to be present.'
  else
    echo 'Selected Core/Repo roles require their NDN SDKs; no model or GUI SDK is selected.'
  fi
  echo 'MiniNDN/NFD/NLSR dependency flags and their source-build scope:'
  if (( INSTALL_MININDN_PACKAGES )); then
    echo '  Mini-NDN OS prerequisites: Open vSwitch, traffic tools and Python packages.'
  fi
  if (( INSTALL_MININDN )); then
    if (( CHECK_DEPENDENCIES )) || [[ "$INSTALL_DEPENDENCIES" == 0 ]]; then
      echo '  Verify the installed global MiniNDN runtime.'
    else
      echo '  Install and check the shared global MiniNDN runtime.'
    fi
    echo "  Mini-NDN: $MININDN_REPO_URL @ $MININDN_COMMIT"
    echo "  Mininet: $MININET_REPO_URL @ $MININET_COMMIT"
    echo "  infoedit: $MININDN_INFOEDIT_URL @ $MININDN_INFOEDIT_COMMIT"
    echo '  NFD, ndn-cxx, and ndnsec are reused, never rebuilt by this profile.'
  fi
  if (( INSTALL_YOLO_MININDN )); then
    echo "  PSync: $MININDN_PSYNC_URL @ $MININDN_PSYNC_COMMIT"
    echo "  NLSR: $MININDN_NLSR_URL @ $MININDN_NLSR_COMMIT"
    echo "  ndn-tools: $MININDN_TOOLS_URL @ $MININDN_TOOLS_COMMIT"
    echo "  Traffic generator: $MININDN_TRAFFIC_URL @ $MININDN_TRAFFIC_COMMIT"
    echo '  NDN source-build APT packages: libsystemd-dev libcap-dev libprotobuf-dev protobuf-compiler libsqlite3-dev libpcap-dev libsodium-dev.'
    python_minor="$("$PYTHON_BIN" -c 'import sys; print(f"{sys.version_info.major}.{sys.version_info.minor}")')"
    case "$python_minor" in
      3.8) torch_plan='2.4.1+cpu / torchvision 0.19.1+cpu' ;;
      3.14) torch_plan='2.14.0+cpu / torchvision 0.29.0+cpu' ;;
      *) torch_plan="unsupported Python $python_minor" ;;
    esac
    echo "  Python: $torch_plan; Ultralytics=$YOLO_ULTRALYTICS_VERSION."
    echo "  Model: yolo26n.pt SHA256=$YOLO_MODEL_SHA256."
    echo '  Launcher: ndnsf-yolo-minindn; run-specific outputs and logs go under disk-backed scratch.'
    echo '  Inference topology: exactly two Mini-NDN hosts; controller/user share ucla with stage 0, and stage 1 runs on wustl.'
  fi
  if (( QWEN_MININDN )); then
    echo 'Qwen MiniNDN: verify the shared runtime, then install and check the native examples and fixtures.'
    echo 'Models are separate inputs: no download, export, quantization, or inference is performed.'
  fi
  printf 'Waf configure options:'; printf ' %q' "${WAF_CONFIGURE_ARGS[@]}"; printf '\n'
  echo 'Offline plan only: no apt, git fetch, builds, installation or Waf execution.'
  exit 0
fi

# Resolve every source before any installation. URL-only overrides cannot
# silently change the pinned build identity.
for pair in 'ndn-cxx:NDNCXX_REPO_URL' 'ndn-svs:NDNSVS_REPO_URL' 'NDNSD:NDNSD_REPO_URL' 'openabe:OPENABE_REPO_URL' 'NAC-ABE:NACABE_REPO_URL'; do
  name="${pair%%:*}"; variable="${pair#*:}"
  locked_url="$(source_field "$name" url)"
  if env | /usr/bin/grep -q "^${variable}=" && [[ "${!variable}" != "$locked_url" ]]; then
    echo "$variable differs from --lock-file; update the lock instead" >&2
    exit 2
  fi
  printf -v "$variable" '%s' "$locked_url"
done
select_nac_sdk

native_storage_prefix=()
if (( CONFIGURE_ONLY )); then
  require_host_profile
  export PATH="$SYSTEM_PATH:/usr/local/bin:$PATH"
  verify_nac_sdk || {
    echo "Configure-only requires the installed locked NAC SDK: $NAC_SDK_PREFIX; no dependency build or fallback was attempted." >&2
    exit 1
  }
  install_common_system_packages
  require_system_toolchain
  prepare_build_dir
  lock_native_install
  run_waf_clean configure "${WAF_CONFIGURE_ARGS[@]}"
  release_default_sdk_scratch
  exit 0
fi

echo "==> NDNSF stack install root: $ROOT"
echo "==> Python: $PYTHON_BIN"
require_host_profile
if (( DEPS_ONLY && INSTALL_MININDN )); then
  lock_native_install
fi
if (( ! DEPS_ONLY && ! NDNCXX_ONLY && ! CHECK_DEPENDENCIES )); then
  if [[ "$RUN_SYSTEM_INSTALL" == "1" ]]; then
    lock_native_install
    native_stage retire
    native_storage_prefix=(--prefix "$RUNTIME_PREFIX")
  fi
  native_early_tmp="${NDNSF_TMPDIR:-${BUILD_DIR:+$BUILD_DIR/tmp}}"
  "$PYTHON_BIN" "$BUILD_STORAGE" run --build-dir "$NATIVE_BUILD_DIR" \
    --temporary-dir "${native_early_tmp:-/tmp}" \
    --profile stack-native-build --jobs "$JOBS" "${native_storage_prefix[@]}"
fi
if [[ "$CHECK_DEPENDENCIES" != "1" ]]; then
  install_common_system_packages
fi
require_system_toolchain

if [[ "$CHECK_DEPENDENCIES" == "1" ]]; then
  check_waf_inventory
  require_global_external_closure
  if (( INSTALL_MININDN )); then
    check_minindn_runtime
  fi
  echo "==> Installed NDNSF global dependency closure is valid"
  exit 0
fi

prepare_build_dir
if (( ! DEPS_ONLY && ! NDNCXX_ONLY )); then
  "$PYTHON_BIN" "$BUILD_STORAGE" run --build-dir "$NATIVE_BUILD_DIR" \
    --profile stack-native-build --jobs "$JOBS" "${native_storage_prefix[@]}"
fi
if (( NDNCXX_ONLY )); then
  echo '==> Updating only the locked ndn-cxx dependency'
  require_global_boost
  probe_configured_openssl_api
  build_waf_dependency "ndn-cxx" "libndn-cxx" "$NDNCXX_REPO_URL" "$MIN_NDNCXX_VERSION"
  if ! has_ndncxx_ims_lower_bound; then
    echo 'Locked ndn-cxx installation still lacks InMemoryStorage::lowerBound' >&2
    exit 1
  fi
  require_global_pkg "libndn-cxx" "$MIN_NDNCXX_VERSION" "libndn-cxx.so"
  if global_dependency_identity_receipt >/dev/null 2>&1; then
    write_global_dependency_identity
  else
    echo '==> Global dependency identity not refreshed because another library is missing'
  fi
  echo '==> Locked ndn-cxx dependency is installed; other dependency closure was not checked'
  exit 0
fi
if [[ "$INSTALL_DEPENDENCIES" != "0" ]]; then
  install_host_sdk_prerequisites
fi

if [[ "$INSTALL_DEPENDENCIES" == "auto" ]]; then
  # Match Mini-NDN's default resolver shape: each dependency's installed
  # package/version/path/ABI detector decides whether its pinned build is
  # needed. Whole-closure hashes must not turn a compatible installed package
  # into a source rebuild.
  INSTALL_DEPENDENCIES=1
fi

if [[ "$INSTALL_DEPENDENCIES" == "1" ]]; then
  install_external_dependencies
else
  echo "==> Skipping external dependency installation"
  # --no-dependencies skips external source builds and requires a complete
  # preinstalled closure. The common OS build-package bootstrap above remains
  # independently controlled by --no-system-packages.
  require_global_external_closure
  check_waf_inventory
fi

if (( INSTALL_MININDN )); then
  if [[ "$INSTALL_DEPENDENCIES" == 1 ]]; then
    install_minindn_runtime
  else
    check_minindn_runtime
  fi
fi

if (( INSTALL_YOLO_MININDN )); then
  install_yolo_minindn_profile
fi

if (( DEPS_ONLY )); then
  echo '==> External dependency stage complete; NDNSF build/install not run'
  release_default_sdk_scratch
  exit 0
fi

echo "==> Checking Waf configuration"
run_waf_clean configure "${WAF_CONFIGURE_ARGS[@]}"

echo "==> Building C++ libraries and bundled subprojects"
run_waf_clean -j"$JOBS"

if [[ "$RUN_SYSTEM_INSTALL" == "1" ]]; then
  echo "==> Installing C++ libraries and headers"
  "$PYTHON_BIN" "$BUILD_STORAGE" run --build-dir "$NATIVE_BUILD_DIR" \
    --profile stack-native-stage --jobs "$JOBS" --prefix "$RUNTIME_PREFIX"
  native_stage prepare
  NDNSF_SKIP_DEV_PIP_INSTALL=1 run_waf_clean install \
    "--destdir=$NATIVE_BUILD_DIR/install-stage" -j"$JOBS"
  promote_native_stage
  selected_native_libraries=(libndn-service-framework.so)
  (( ! NDNSF_INSTALL_DI )) || selected_native_libraries+=(libndnsf-distributed-inference.so)
  (( ! NDNSF_INSTALL_REPO )) || selected_native_libraries+=(libndnsf-distributed-repo.a)
  for native_library in "${selected_native_libraries[@]}"; do
    [[ -f "$RUNTIME_LIBRARY_DIR/$native_library" ]] || {
      echo "Installed runtime library missing: $RUNTIME_LIBRARY_DIR/$native_library" >&2; exit 1;
    }
  done
  native_runtime_targets=("$RUNTIME_LIBRARY_DIR/libndn-service-framework.so")
  native_runtime_programs=("$RUNTIME_PREFIX/bin/App_ServiceController"
    "$RUNTIME_PREFIX/bin/ndnsf-identity-check")
  if (( NDNSF_INSTALL_DI )); then
    native_runtime_targets+=("$RUNTIME_LIBRARY_DIR/libndnsf-distributed-inference.so")
    native_runtime_programs+=("$RUNTIME_PREFIX/bin/DI_NativeRequester" "$RUNTIME_PREFIX/bin/DI_NativeArtifactAuthority"
      "$RUNTIME_PREFIX/bin/ndnsf-di-tokenize-input"
      "$RUNTIME_PREFIX/bin/multiturn-oracle"
      "$RUNTIME_PREFIX/bin/di-native-provider"
      "$RUNTIME_PREFIX/libexec/ndnsf-di/ndnsf-di-device-query"
      "$RUNTIME_PREFIX/libexec/ndnsf-di/DI_NativeOnnxAssemblyWorker")
  fi
  if (( NDNSF_INSTALL_REPO )); then
    native_runtime_programs+=("$RUNTIME_PREFIX/bin/NDNSF_RepoPacketServer"
      "$RUNTIME_PREFIX/bin/DistributedRepoServer"
      "$RUNTIME_PREFIX/bin/ndnsf-historical-publish")
  fi
  if (( NDNSF_INSTALL_UAV )); then
    for tracking_file in bin/UavTrackingNode lib/libndnsf-uav-tracking.so \
      lib/pkgconfig/ndnsf-uav-tracking.pc include/ndnsf/uav/UavObservationSource.hpp; do
      [[ -f "$RUNTIME_PREFIX/$tracking_file" ]] || {
        echo "Installed tracking SDK file missing: $RUNTIME_PREFIX/$tracking_file" >&2; exit 1;
      }
    done
    native_runtime_targets+=("$RUNTIME_PREFIX/bin/UavTrackingNode")
  fi
  "$PYTHON_BIN" "$SOURCE_HELPER" check-runtime --lock "$LOCK_FILE" --name NAC-ABE \
    --prefix "$NAC_SDK_PREFIX" --require-nac --runtime-object "${native_runtime_targets[@]}"
  # Programs such as the assembly worker or transparent packet server need
  # no NAC dependency. Any NAC they do load must still match the selected SDK.
  "$PYTHON_BIN" "$SOURCE_HELPER" check-runtime --lock "$LOCK_FILE" --name NAC-ABE \
    --prefix "$NAC_SDK_PREFIX" --runtime-object "${native_runtime_programs[@]}"
  native_stage retire
else
  echo "==> Skipping system C++ install"
  echo "==> Build-only mode stops before Python bindings because the global Core/DI install is required" >&2
  exit 2
fi

install_native_test_python_support

if (( NATIVE_ONLY )); then
  echo "==> Native-only candidate installed; public Python bindings and DI CLI not selected"
  release_default_sdk_scratch
  exit 0
fi

if (( ! NDNSF_INSTALL_DI )); then
  echo "==> Selected native roles installed; DI bindings and CLI are not selected"
  release_default_sdk_scratch
  exit 0
fi

echo "==> Installing ndnsf Python wrapper"
export NDNSF_LIBRARY_DIR="$RUNTIME_LIBRARY_DIR"
export NDNSF_RUNTIME_PREFIX="$RUNTIME_PREFIX"
NDNSF_GLOBAL_NATIVE_DIGESTS="$(native_digest_receipt)"
export NDNSF_GLOBAL_NATIVE_DIGESTS
unset NDNSF_RUNTIME_RPATH NDNSF_NDN_SVS_SOURCE_TREE NDNSF_NDN_SVS_BUILD_TREE
# Resolve repository-owned packages together so pip cannot substitute an
# index copy of ndnsf or of a split DI owner package.
python_adapter_packages=()
if (( INSTALL_YOLO_MININDN )); then
  python_adapter_packages+=("$ROOT/NDNSF-DistributedInference/packaging/python/adapters/onnx")
fi
pip_install "$ROOT/pythonWrapper" "$ROOT/NDNSF-DistributedRepo/pythonWrapper" \
  "$ROOT/NDNSF-DistributedInference/packaging/python/core" \
  "$ROOT/NDNSF-DistributedInference/packaging/python/sdk" \
  "$ROOT/NDNSF-DistributedInference/packaging/python/planner" \
  "$ROOT/NDNSF-DistributedInference/packaging/python/app" \
  "$ROOT/NDNSF-DistributedInference/packaging/python/ops" \
  "$ROOT/NDNSF-DistributedInference/packaging/python/compat" \
  "${python_adapter_packages[@]}"

echo "==> Running Python import smoke checks"
run env -u PYTHONPATH -u PYTHONHOME -u LD_LIBRARY_PATH PYTHONNOUSERSITE=1 \
  "$PYTHON_BIN" -I - "$NDNSF_INSTALL_UAV" "$RUNTIME_LIBRARY_DIR" <<'PY'
import ndnsf
import py_repoclient
import ndnsf_distributed_inference
from pathlib import Path
import subprocess
import sys
for module in (ndnsf, py_repoclient, ndnsf_distributed_inference):
    path = Path(module.__file__).resolve()
    assert str(path).startswith('/usr/local/'), (module.__name__, path)

manifest = py_repoclient.make_manifest(
    "/NDNSF/InstallSmoke/Object",
    "blob",
    b"install-smoke",
    1,
    [],
    "/Policy/install-smoke/v1",
)
assert manifest.sha256
assert callable(py_repoclient.RepoClient)
if sys.argv[1] == "1":
    from ndnsf import _ndnsf

    loaded = subprocess.check_output(["/usr/bin/ldd", _ndnsf.__file__], text=True)
    for library in ("libndnsf-uav-tracking.so", "libndn-service-framework.so.0.1.0"):
        expected = (Path(sys.argv[2]) / library).resolve(strict=True)
        paths = [Path(fields[2]).resolve() for fields in map(str.split, loaded.splitlines())
                 if len(fields) >= 3 and fields[:2] == [library, "=>"]]
        if paths != [expected]:
            raise SystemExit(f"Installed ndnsf binding resolved {library} to {paths}, expected {expected}")
print("NDNSF_STACK_INSTALL_SMOKE_OK")
PY

if (( QWEN_MININDN )); then
  check_qwen_installed_programs
fi
echo "==> NDNSF stack installation complete"
release_default_sdk_scratch
