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

`ndnsf_dsh` is an MCP server that exposes one tool, `delegate_ndnsf`. It boots a
headless DSH session pinned to Open Design's Flash model
(`open-design/deepseek-v4.1-flash`), independent of whichever model this Codex
session is using.

Use it only when the task is inside the workspace, bounded to a named file set
and one behaviour, and fully describable without this conversation's context.

The delegated session can claim success without doing anything — judge the
result by the returned `worktreeChanged` / `worktreeStatus`, review the diff
yourself, and run the build and checks yourself before reporting it done.

Do not delegate: anything needing this conversation's context, credential or
security changes, irreversible operations, or work you cannot verify locally.
RULES
  printf 'install: appended delegation rules to %s\n' "${AGENTS}"
fi

printf 'install: registered ndnsf_dsh -> %s %s\n' "${NODE_BIN}" "${BRIDGE}"
printf 'install: run `codex mcp list` to confirm; `codex exec` needs --approve-for-me.\n'
printf 'install: touched outside the checkout: %s, %s\n' "${CONFIG}" "${AGENTS}"
