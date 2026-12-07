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
## NDNSF implementation delegation

Applies only to `/home/tianxing/NDN/NDNSF`. When you read this rule, judge every
task against it before starting work; the user does not need to name the tool.

Delegate when the work is a substantive code change whose files and acceptance
check can be stated up front. Inspect the relevant code first, decide which files
may change and what must keep working, then call `delegate_ndnsf` with that
plan and finish by reviewing the diff and running the checks yourself.

Handle it yourself when it is a question, a trivial edit, or a change tangled with
uncommitted work you cannot separate. If the user names a model or says to stay in
Codex, that instruction wins.

Do not delegate credential or security changes, `git push`, deletions outside the
task, or any work whose acceptance you cannot verify locally.

### The handoff

`delegate_ndnsf` takes `task`, `workspace` and `model`. The `task` is the whole
handoff — the delegated session sees nothing of this conversation, so state the
problem, the files you allow it to touch, the behaviour that must be preserved,
and the acceptance check. It can read further source in the workspace.

`model` defaults to `deepseek-v4.1-flash`; `deepseek-v4.1-flash-eco` is the
cheaper option.

### After the session returns

The edits are already in the shared worktree. Compare against the state you
recorded before delegating, check the diff for anything outside the agreed scope,
and run the relevant tests. **The reply is not evidence** — `worktreeChanged`
reports whether anything changed, and the bridge performs no syntax, build or
type check. A broken edit still returns `exitCode: 0`. On timeout or failure,
inspect for partial edits before deciding to re-delegate or take over.
RULES
  printf 'install: appended delegation rules to %s\n' "${AGENTS}"
fi

printf 'install: registered ndnsf_dsh -> %s %s\n' "${NODE_BIN}" "${BRIDGE}"
printf 'install: run `codex mcp list` to confirm; `codex exec` needs --approve-for-me.\n'
printf 'install: touched outside the checkout: %s, %s\n' "${CONFIG}" "${AGENTS}"
