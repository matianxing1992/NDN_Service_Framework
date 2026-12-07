#!/usr/bin/env bash
# Install (or re-install) the Codex -> DSH bridge on this host.
#
# Idempotent: re-running replaces the MCP registration and re-appends the
# delegation rules only if they are missing. Everything it touches outside the
# checkout is listed at the end so you can undo it by hand.
set -euo pipefail

WORKSPACE="${DSH_BRIDGE_WORKSPACE:-/home/tianxing/NDN/NDNSF}"
SOURCE="${WORKSPACE}/tools/dsh-bridge/bridge.mjs"
# Install outside the checkout: the MCP entry must keep working when the
# checkout is on a branch that does not carry tools/dsh-bridge.
TARGET_DIR="${DSH_BRIDGE_HOME:-${HOME}/.local/share/dsh-bridge}"
BRIDGE="${TARGET_DIR}/bridge.mjs"
CODEX_HOME="${CODEX_HOME:-${HOME}/.codex}"
CONFIG="${CODEX_HOME}/config.toml"
AGENTS="${CODEX_HOME}/AGENTS.md"
NODE_BIN="${NODE_BIN:-$(command -v node || true)}"

fail() { printf 'install: %s\n' "$1" >&2; exit 1; }

# --check: report whether the published copy is current, change nothing.
if [ "${1:-}" = "--check" ]; then
  [ -f "${BRIDGE}" ] || { printf 'check: not installed\n'; exit 1; }
  if cmp -s "${SOURCE}" "${BRIDGE}"; then
    printf 'check: published copy matches %s\n' "${SOURCE}"
    exit 0
  fi
  printf 'check: published copy differs from %s — re-run without --check\n' "${SOURCE}"
  exit 1
fi

[ -f "${SOURCE}" ] || fail "bridge source not found at ${SOURCE}"
[ -n "${NODE_BIN}" ] || fail 'node not found; set NODE_BIN'
[ -d "${CODEX_HOME}" ] || fail "no codex home at ${CODEX_HOME}"
command -v codex >/dev/null 2>&1 || fail 'codex not found on PATH'

# 1. Publish the bridge outside the checkout, then prove it answers MCP.
mkdir -p "${TARGET_DIR}"
install -m 0644 "${SOURCE}" "${BRIDGE}"

# 1b. The installed copy must answer the MCP handshake before we register it.
printf '%s\n' '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2024-11-05"}}' \
  | timeout 20 node "${BRIDGE}" 2>/dev/null | grep -q '"serverInfo"' \
  || fail 'bridge did not answer the MCP handshake'

# 2. Register (or replace) the MCP server entry.
if codex mcp list 2>/dev/null | awk '{print $1}' | grep -qx ndnsf_dsh; then
  codex mcp remove ndnsf_dsh >/dev/null 2>&1 || true
fi
codex mcp add ndnsf_dsh -- "${NODE_BIN}" "${BRIDGE}" >/dev/null

# 3. Append the delegation rules once.
if ! grep -q 'Delegating NDNSF work to a Flash model' "${AGENTS}" 2>/dev/null; then
  cat >> "${AGENTS}" <<'RULES'
## Delegating NDNSF work to a Flash model

`ndnsf_dsh` is an MCP server exposing one tool, `delegate_ndnsf`. It runs a
headless DSH session pinned to `open-design/deepseek-v4.1-flash`, independent of
this session's model.

**Default to delegating in `/home/tianxing/NDN/NDNSF`.** For a bounded code
change — a named file set, one behaviour, a mechanical edit, a scoped
investigation — plan the scope, hand the edit to `delegate_ndnsf`, then review
and verify the result yourself. Do the work directly only when it is cheaper than
writing the prompt: a single read, a one-line answer, a command whose output you
already need.

Keep for yourself, never delegate:

- anything that needs this conversation's context;
- credential, security or trust changes;
- irreversible operations (`git push`, deletions outside the task);
- work whose acceptance you cannot verify locally;
- the review, the build, and the checks after a delegation.

The delegated session cannot see this conversation, so the prompt must be
self-contained: the goal, the files, the exact behaviour, the constraints, and
how it will be verified.

**It can claim success without doing anything.** Judge the result by the returned
`worktreeChanged` and `worktreeStatus`, read the diff yourself, and run the build
and checks yourself before reporting the work done.
RULES
  printf 'install: appended delegation rules to %s\n' "${AGENTS}"
fi

printf 'install: registered ndnsf_dsh -> %s %s\n' "${NODE_BIN}" "${BRIDGE}"
printf 'install: run `codex mcp list` to confirm; `codex exec` needs --approve-for-me.\n'
printf 'install: touched outside the checkout: %s, %s\n' "${CONFIG}" "${AGENTS}"
