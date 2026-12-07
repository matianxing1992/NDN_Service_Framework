# dsh-bridge

An MCP stdio server that lets Codex delegate one scoped task to a headless DSH
session pinned to a specific provider/model — so the delegated work runs on a
Flash model instead of the caller's own model.

```
Codex  →  ~/.codex/config.toml  [mcp_servers.ndnsf_dsh]
       →  tools/dsh-bridge/bridge.mjs        (this directory)
       →  dsh headless --patch <temp overlay>
       →  open-design/deepseek-v4.1-flash
```

## Why the overlay is needed

The `headless` DSH profile ships with `deepseek-official` only, and it does not
load `$DSH_HOME/.credentials.yaml`. So the bridge does three things the `web`
profile would otherwise do for free:

1. declares the `open-design` provider inside the overlay (`llm-pi-ai.providers`),
2. reads `OPEN_DESIGN_API_KEY` from `$DSH_HOME/.credentials.yaml` and passes it in
   the child environment,
3. reads the provider's `baseURL` out of the profile that already declares it
   (`dsh --profile web --dump-config`) instead of hard-coding the URL.

## The overlay

The bridge writes the overlay into a fresh temp file on every delegation. It is
not checked in: the provider block and the model selection are what matter, and
`renderPatch()` in `bridge.mjs` is the single source for them.

## Registration

Run `./install.sh`. It publishes the bridge to `$DSH_BRIDGE_HOME`
(default `~/.local/share/dsh-bridge`), checks that installed copy answers the MCP
handshake, registers (or replaces) the server through `codex mcp add`, and
appends the delegation rules to `$CODEX_HOME/AGENTS.md` once. Re-running it is
safe: it does not duplicate either.

**The MCP entry points at the published copy, not at this checkout**, so the
bridge keeps working when the checkout is on a branch that does not carry
`tools/dsh-bridge/`. To update after changing `bridge.mjs`, re-run the installer.

`./install.sh --check` reports whether the published copy still matches the
source and exits non-zero when it does not, so a stale install is visible without
re-reading the code.

Both commands live in this directory, so they exist only on branches that carry
it. The published copy does not: it sits under `$DSH_BRIDGE_HOME`, so the MCP
entry keeps working after switching to a branch without `tools/dsh-bridge/`
(verified by delegating from `spec259`). Maintenance — reinstalling or checking —
has to happen on the branch that has the script.

The equivalent manual entry is:

```toml
# ~/.codex/config.toml
[mcp_servers.ndnsf_dsh]
command = "/usr/local/bin/node"
args = ["/home/tianxing/NDN/NDNSF/tools/dsh-bridge/bridge.mjs"]
startup_timeout_sec = 30
tool_timeout_sec = 1800
```

`codex exec` needs `--approve-for-me` for MCP tool calls; plain `exec` reports
`interactive approval is unavailable in exec mode`. Use `--approve-for-me`
(workspace-write review), not `--dangerously-bypass-approvals-and-sandbox`.

## Environment

| Variable | Default |
| --- | --- |
| `DSH_BRIDGE_WORKSPACE` | `/home/tianxing/NDN/NDNSF` (the only allowed cwd) |
| `DSH_BRIDGE_DSH` | `~/.local/bin/dsh` |
| `DSH_BRIDGE_PROFILE` | `headless` |
| `DSH_BRIDGE_PROVIDER` | `open-design` |
| `DSH_BRIDGE_MODEL` | `deepseek-v4.1-flash` (also available: `deepseek-v4.1-flash-eco`) |
| `DSH_BRIDGE_SOURCE_PROFILE` | `web` (where the provider is declared) |
| `DSH_BRIDGE_BASE_URL` | derived from the source profile |
| `DSH_BRIDGE_TIMEOUT_MS` | `1800000` |

## Verified on this host

| Check | Result |
| --- | --- |
| overlay applied to `agent-default-model` | `open-design/deepseek-v4.1-flash` |
| direct MCP `tools/call` | returns the delegated text, `exitCode: 0` |
| `codex mcp list` | `ndnsf_dsh` enabled |
| `codex exec --approve-for-me` | completes the round trip |
| reads a file in the workspace | correct first heading returned |
| writes a file in the workspace | file appears |
| precise code edit | one line changed, nothing else |
| absolute-path cwd escape | rejected after `resolve` + `realpath` |
| relative-path cwd escape | rejected |
| valid subdirectory cwd | accepted |
| timeout | child killed at the configured limit |
| scratch directory | none left behind over three runs |
| concurrent delegations | independent results, no cross-talk |
| fresh install | works after deleting the published copy and the MCP entry |
| re-run installer | no duplicate MCP entry or rule block |
| `--check` | exits 0 when in sync, 1 on drift |
| `DSH_BRIDGE_MODEL` override | the returned `model` field follows it |
| unknown model | `model_not_found`, surfaced as `isError: true` |

## Judging a delegated result

The session cannot see the caller's conversation, so the prompt must be
self-contained.

**It answers the prompt you wrote, not the one you meant.** Told "write /tmp/x,
then reply DONE" it replied `DONE` while the file never appeared; adding "do not
claim success unless you verified" made it report the failure instead. The bridge
therefore appends a verification clause to every prompt that does not already
mention verifying. Phrase the task so a careless answer is visibly wrong, and
still check:

1. `worktreeChanged` — `false` means it changed nothing, whatever it said.
2. `worktreeStatus` — the actual paths it touched.
3. `git diff` — read it yourself.
4. The build and the checks you planned — run them yourself.

The bridge itself validates nothing: `exitCode` only reports whether `dsh
headless` exited cleanly, not whether the edit was correct. A change that breaks
the build still comes back as `exitCode: 0` with `worktreeChanged: true`. There
is no syntax check, no build and no type check on this path — that is what step 4
is for.

## Two /tmp layers

The delegated session's `bash` tool runs inside a bwrap namespace where `/tmp`
is a fresh tmpfs per command, while its file tools reach the host `/tmp`. A file
written with the file tool persists on the host yet is invisible to `bash -c
"cat /tmp/..."` in the same session. Do not read this as a write failure.

## Codex does not delegate on its own

Dispatching is manual. The tool is available and `~/.codex/AGENTS.md` asks for
delegation by default, but three runs show Codex doing the work itself instead of
calling `delegate_ndnsf`: a first-line read, a one-line append, and a line-by-line
review of this 200-line file. Even the review, which is the workload delegation is
best at, ran locally.

So ask explicitly:

    codex exec --approve-for-me -C <workspace> "用 delegate_ndnsf 让 Flash <task>"

Rewording the rule did not change this. Codex judges the direct path cheaper than
composing a self-contained prompt, and an instruction in AGENTS.md does not
override that. Forcing dispatch would mean removing its own file and shell tools,
which costs far more than it saves.


## Known limits (from a delegated review)

Two residual risks were identified by reviewing the bridge with the delegated
model itself, and are accepted rather than fixed:

- **Scratch cleanup does not survive SIGKILL.** The `finally` that removes
  `/tmp/dsh-bridge-*` only runs on normal exit, throw, or timeout. A killed
  process leaves one directory behind; the OS eventually clears `/tmp`.
- **TOCTOU between the cwd check and the spawn.** `insideWorkspace` canonicalizes
  with `resolve` + `realpath`, but `spawn` re-resolves the path. Another process
  replacing a parent directory with a symlink in that window could move the child
  outside the workspace. Closing this needs `open`+`fchdir` or a container, which
  is disproportionate for a single-user host.

Neither is reachable by the `cwd` argument alone: `..` traversal, symlinks, and
non-existent paths are all rejected.
