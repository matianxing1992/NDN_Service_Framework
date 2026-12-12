#!/bin/bash
# Verify native request admission, cancellation, capacity reuse and cache leases.

set -euo pipefail

if [[ $# != 4 || $1 != --prefix || $3 != --output-dir ]]; then
    echo "Usage: $0 --prefix INSTALLED_PREFIX --output-dir NEW_EVIDENCE_DIRECTORY" >&2
    exit 2
fi

repo=$(cd "$(dirname "$0")/.." && pwd)
prefix=$(realpath -e -- "$2")
output=$(realpath -m -- "$4")
cache_test="$prefix/libexec/ndnsf-tests/di-provider-assembly"
if [[ ! -x $cache_test ]]; then
    echo "Missing installed native cache test: $cache_test" >&2
    exit 2
fi

if [[ $EUID != 0 ]]; then
    exec sudo -n -- "$repo/Experiments/run_deployment_lifecycle_experiment.sh" \
        --prefix "$prefix" --output-dir "$output"
fi

umask 077
env -u PYTHONPATH -u PYTHONHOME /usr/bin/python3 \
    "$repo/Experiments/NDNSF_DI_NativeTracer_Minindn.py" native-workload-toy \
    --prefix "$prefix" --output-dir "$output"
cache_suite=DiProviderAssembly/Spec188ProviderReferenceAssembly
LD_LIBRARY_PATH="$prefix/lib" "$cache_test" \
    --run_test="$cache_suite/ProviderArtifactCacheStopPreservesActiveLeaseUntilRelease,MemoryLifecycleAlternatesModelsAndReclaimsEvictedArtifacts" \
    --report_level=detailed 2>&1 | tee "$output/native-cache-lease.log"
echo "NDNSF_DI_DEPLOYMENT_LIFECYCLE_TOY_OK evidence=$output"
