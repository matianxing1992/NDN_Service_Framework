---
name: dsh-delegate
description: Hand one bounded, file-scoped mechanical task to a headless DSH worker (open-design deepseek-v4.1-flash) through the codex-dsh-delegate MCP server, then verify the worker's edits yourself.
---

# Delegating mechanical work to DSH

Use this skill when a substantive task can be reduced to **one explicit file
scope** whose work is mechanical, auxiliary or experimental: a single-file
optimization, an auxiliary header, a diagnostic probe, a test fixture, an
adapter edge, a harness tweak. Codex keeps planning, cross-file interfaces,
build/lifecycle registration, integration, builds, tests and the commit.

Keep these in Codex instead: read-only questions, small direct edits, anything
whose boundary cannot be stated as a file list, and anything that changes a
security, wire or authorization contract.

## Preconditions

1. Work in the pinned checkout and record `git status` first. Unrelated dirty
   changes must be named in the handoff, and the file scope must not overlap them.
2. Record a baseline for every file the worker may touch: `HEAD`, blob SHA or
   file SHA. Codex and DSH never edit the same file at the same time.
3. `mcp__codex_dsh_delegate__delegate_status` must report the expected provider
   (`open-design`) and model. Do not pass credentials in the task text.

## Handoff template

Send through `delegate_work` with an absolute `workspace` and a task under
16,000 characters containing:

```
GOAL: <one observable outcome>
ALLOWED FILES: <exact paths, nothing else>
BASELINE: HEAD=<sha>; <path>=<sha256>
PRESERVE: <dirty files or unrelated edits that must stay untouched>
CONTEXT: <spec section, entry points, existing helper to reuse>
FORBIDDEN: do not build, do not commit, do not reset/checkout, do not run
           MiniNDN or cluster jobs, do not touch files outside ALLOWED FILES
ACCEPTANCE: <specific assertions or observable behavior>
REPORT: changed files, commands run, remaining problems
```

Prefer one task per file scope. If the worker reports a remaining problem, send
a smaller focused follow-up rather than re-sending the same task.

## After the worker returns

1. Compare each allowed file against its baseline; reject out-of-scope edits.
2. Read the actual diff; do not trust the summary.
3. Build and run the affected checks yourself (`v4-offer`, `native-sampling`,
   `model-contracts`, or the target named in the task).
4. Fix or revert a failed worker change; never retry blindly on a partial edit.
5. Commit yourself. The worker never commits, resets or pushes.

## Failure policy

`status: timeout` or `status: failed` means read the reported tail and inspect
the partial edits on disk before deciding. A busy worker (`ANOTHER_DELEGATE_RUNNING`)
is a queueing condition, not an error to retry in a loop.
