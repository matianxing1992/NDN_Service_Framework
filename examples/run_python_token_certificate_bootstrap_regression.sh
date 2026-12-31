#!/usr/bin/env bash
set -u
umask 077

repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
tmpdir="$(mktemp -d /tmp/ndnsf-python-token-cert-bootstrap.XXXXXX)"
source "${repo_root}/examples/common_regression.sh"
controller_pid=""
provider_pid=""

cleanup() {
  if [[ -n "${provider_pid}" ]]; then
    kill "${provider_pid}" 2>/dev/null || true
    wait "${provider_pid}" 2>/dev/null || true
  fi
  if [[ -n "${controller_pid}" ]]; then
    kill "${controller_pid}" 2>/dev/null || true
    wait "${controller_pid}" 2>/dev/null || true
  fi
  ndnsf_stop_nfd_if_started
}
trap cleanup EXIT

cd "${repo_root}"
export PYTHONDONTWRITEBYTECODE=1
export HOME="${tmpdir}/home"
export NDNSF_CONFIG="${tmpdir}/ndnsf.conf"
export NDNSF_SESSION_BASE="$(( $(date +%s) + $$ ))"
export NDN_LOG="${NDN_LOG:-ndn_service_framework.*=INFO:lp_bootstrap.*=INFO}"
mkdir -p "${HOME}"

ndnsf_prepare_hello_bootstrap "$tmpdir" || exit 1
ndnsf_start_nfd_if_needed "${tmpdir}/nfd.log" || exit 1

python3 examples/python_token_certificate_bootstrap_smoke.py --role controller \
  >"${tmpdir}/controller.log" 2>&1 &
controller_pid=$!

ndnsf_wait_for_log "${tmpdir}/controller.log" "PYTHON_CONTROLLER_READY" 20 || exit 1

python3 examples/python_token_certificate_bootstrap_smoke.py --role provider \
  >"${tmpdir}/provider.log" 2>&1 &
provider_pid=$!

ndnsf_wait_for_log "${tmpdir}/provider.log" "PYTHON_PROVIDER_READY" 20 || exit 1

timeout 30s python3 examples/python_token_certificate_bootstrap_smoke.py \
  --role user --label PYTHON_TOKEN_BOOTSTRAP_FIRST_REQUEST \
  >"${tmpdir}/user.log" 2>&1
first_status=$?

timeout 30s python3 examples/python_token_certificate_bootstrap_smoke.py \
  --role user --label PYTHON_TOKEN_BOOTSTRAP_REUSE_REQUEST \
  >"${tmpdir}/user-reuse.log" 2>&1
reuse_status=$?
sleep 1

user_issued_count=$(grep -c "NDNSF_CERT_BOOTSTRAP_ISSUED identity=/8=example/8=hello/8=user" \
  "${tmpdir}/controller.log" || true)

echo "tmpdir=${tmpdir}"
echo "first_status=${first_status}"
echo "reuse_status=${reuse_status}"
echo "user_issued_count=${user_issued_count}"
echo
echo "--- controller ---"
tail -n 180 "${tmpdir}/controller.log"
echo
echo "--- provider ---"
tail -n 160 "${tmpdir}/provider.log"
echo
echo "--- user ---"
tail -n 160 "${tmpdir}/user.log"
echo
echo "--- user reuse ---"
tail -n 160 "${tmpdir}/user-reuse.log"
if [[ -f "${tmpdir}/nfd.log" ]]; then
  echo
  echo "--- nfd ---"
  tail -n 80 "${tmpdir}/nfd.log"
fi

if [[ "${first_status}" -eq 0 ]] &&
   [[ "${reuse_status}" -eq 0 ]] &&
   [[ "${user_issued_count}" -eq 1 ]] &&
   grep -q "NDNSF_CERT_BOOTSTRAP_ISSUED identity=/8=example/8=hello/8=provider" "${tmpdir}/controller.log" &&
   grep -q "NDNSF_CERT_BOOTSTRAP_ISSUED identity=/8=example/8=hello/8=user" "${tmpdir}/controller.log" &&
   grep -q "NDNSF_CERT_BOOTSTRAP_INSTALLED identity=/example/hello/provider" "${tmpdir}/provider.log" &&
   grep -q "NDNSF_CERT_BOOTSTRAP_INSTALLED identity=/example/hello/user" "${tmpdir}/user.log" &&
   grep -q "NDNSF_CERT_BOOTSTRAP_REUSED identity=/example/hello/user" "${tmpdir}/user-reuse.log" &&
   grep -q "PYTHON_TOKEN_BOOTSTRAP_FIRST_REQUEST=OK" "${tmpdir}/user.log" &&
   grep -q "PYTHON_TOKEN_BOOTSTRAP_REUSE_REQUEST=OK" "${tmpdir}/user-reuse.log"; then
  echo
  echo "PYTHON_TOKEN_CERTIFICATE_BOOTSTRAP_REGRESSION=PASS"
  exit 0
fi

echo
echo "PYTHON_TOKEN_CERTIFICATE_BOOTSTRAP_REGRESSION=FAIL"
exit 1
