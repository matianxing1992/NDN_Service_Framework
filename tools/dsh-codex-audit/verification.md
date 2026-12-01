## 0.2.26 robustness audit fixes (2026-12-01)

- Report parsing: tolerant fenced/prefaced JSON, trailing commas, extra keys and
  missing optional fields; up to two JSON-only repair turns; raw analysis is kept
  as a completed needs-user report if repair still fails.
- `grep_snapshot`: bounded to 64 MiB and 2000 files per call, 8 KiB line matching,
  with an explicit partial-coverage note, and rejects nested-quantifier patterns
  that can cause pathological backtracking.
- Snapshot: malformed optional `.specify/feature.json` no longer aborts the
  audit; `basis.featureError` is recorded and stated in the prompt. Snapshot
  cleanup errors are swallowed so they cannot replace the audit result.
- Tests: 130/130, including malformed report, raw fallback, defaults/extra keys,
  trailing commas, and malformed feature pointer.
- Remaining limits: grep is still a JS regex without a hard timeout; the nested
  quantifier check is heuristic. `persist()`/provider failures can still fail a
  record, which is intentional rather than reported as success.

## 0.2.21–0.2.24 focused provenance and live activation (2026-12-01)

- 0.2.25: malformed DSH reports are repaired with two JSON-only correction turns;
  if repair still fails, the raw analysis is kept as a completed report with a
  needs-user recovery note instead of failing the audit.
- 0.2.22/0.2.23 (commit cd27a098): the focused non-omission wording was unified
  first in the snapshot describer and then in the panel's `conversationInput`;
  the panel branch has a rendered test, not only a source assertion.

- `describeConversationInput` maps section `focused` to the stored
  `basis.conversation.focus` key. A missing key or a legacy `focused` key returns
  the explicit `本快照未包含输入统计` fallback, never
  `旧记录未保存输入统计`. `node --test test/snapshot.test.js` covers both the
  normal and legacy shapes (5/5); `npm test` is 130/130; `test/audit-panel-conversation.test.js` renders the panel and covers all three focused branches.
- `createSnapshot` always writes `basis.conversation.focus` and both `focus.txt`
  and the prompt use the same describer, so a correctly generated snapshot shows
  the focused event count, byte count, seq range and omission note; a non-omitted
  focused window now states `未省略` for parity with the background section, and
  the panel's `conversationInput` string states it too; legacy records without a
  focus section show the explicit missing-statistics sentence, and the rendered
  panel test covers the non-omitted, omitted and legacy branches.
- Live activation gap: the installed 0.2.24 package could not be activated in the
  running Host; `plugin_manager set_bundle` returned
  `HMR transactions cannot be nested`, so snapshots generated before a Host
  restart still came from 0.2.18 and still printed the legacy sentence. Source and
  package tests do not prove live activation. A DSH Web Host restart (or clearing
  the pending HMR transaction) is required; the live panel should then be checked
  for `dsh-codex-audit 0.2.24` and a new snapshot's first focus line.

## 0.2.18 prompt-cache measurements and config source (2026-12-01)

- Prefix layout: message 1 is a byte-stable audit contract/tool schema, message 2
  is the configured prompt when the snapshot embeds it, and message 3 is the
  per-audit snapshot description; tool results are append-only. The stored
  `cachePrefixDigest` for the measured audits was
  `ad34e49782daad9efc0a8aef85ca5d4f425ee86b32677f9e289f006d49cc9edf`.
- Provider: installed DSH pi-ai adapter at
  `/home/tma1/.local/share/dsh-vscode/runtime/lib/node_modules/@deepseek-ai/dsh/node_modules/@deepseek-ai/dsh-llm-pi-ai/lib/index.js`.
  Its `mapUsage` maps `usage.input` to `inputTokens` and `usage.cacheRead` to
  `cacheReadTokens`; pi-ai's `openai-responses-shared.js` sets `usage.input` to
  `input_tokens - cached_tokens - cache_write_tokens`, so the recorded
  `inputTokens` does not include cache reads. The observed sample satisfies
  `totalTokens = inputTokens + cacheReadTokens + outputTokens`
  (e.g. 1141 + 1273 + 227 = 2641).
- Retention config is outside the repository, in
  `/home/tma1/.dsh/profiles/web/cordis.patch.yml` under `llm-pi-ai.providers.open-design`:
  `cacheRetention: long`. The installed pi-ai `resolveCacheRetention` defaults to
  `short` when the profile does not set it; `long` sends the longer retention
  request when the provider compatibility supports it. The plugin neither reads
  nor sets this provider field.
- Measured in the live host, same session and same audit prompt:
  - `AUD-71f87786`: 6 calls, input 39,156 / cacheRead 65,172 / hit 62.47%;
    first call input 1,141 + cacheRead 1,273; final call input 10,494 +
    cacheRead 29,923.
  - `AUD-f24f35c2`: 6 calls, input 38,939 / cacheRead 66,749 / hit 63.16%;
    first call input 1,141 + cacheRead 1,273; final call input 427 +
    cacheRead 39,775.
  - Both audits share the prefix digest above and the same audit cache key
    `dsh-audit-a930a6f20306a7be164a8c73caa14c73`.
- Baseline before the cache fixes (`AUD-9dfb68b0` with 0.2.11): 14 calls,
  input 122,761 / cacheRead 318,238 / hit 72.16%, but the final call was
  input 61,736 + cacheRead 0 because the prefix was mutated by context pruning.
- `npm test`: 124 passed. Failed transient attempts no longer contribute usage
  to the aggregate (only a completed attempt's usage is appended).
- Limitation: provider-side caching is automatic and not guaranteed by the
  plugin; profile config is deployment-side and must be repeated on another
  host. `cacheRetention: long` storage/expiry behavior is provider-specific.

# Verification: dsh-codex-audit

## 0.2.4 DSH models (2026-11-30)

- The DSH group uses the Host LLM registry and keeps provider and model IDs
  distinct. GUI tests cover DSV4.1F at the top, a hidden effort selector when
  only the provider default is available, and hidden CLI paths for DSH.
- The DSH runner fixture covers the exact provider route, multi-round
  snapshot reads, rejection of traversal and symlinks, structured report
  output, and missing credentials without an engine fallback.
- `npm test`: 117 passed against the local Harness dependencies; the
  0.2.4 tarball includes `lib/dsh-runner.js`. No live provider request was
  made during verification.

## 0.2.3 long sessions are byte-bounded instead of rejected (2026-11-30)

- Repro: audit of session `8353786a` failed in ~500 ms with
  `CONVERSATION_CAPACITY` before any Git work. Its stored session is 64 MiB
  compressed / 112392 events, and `serializeConversation` expands it to 64.8 MiB
  (48825 retained events); the guard rejected exactly that string, so the plugin
  could no longer audit this session at all. Earlier records (0.1.25) completed at
  62–65.6 MiB, i.e. the cap was reached by ordinary growth, not a new regression.
- Sizes were measured on the real transcript: 3 h ≈ 1.7 MiB, 7 d ≈ 23.9 MiB,
  30 d ≈ 64.8 MiB; an 8 MiB newest-first tail reaches back ~10 days. A single event
  is at most ~0.1 MiB, so per-line loss is not the problem.
- Fix: `boundConversation` keeps the newest events within a byte budget and counts
  what it dropped; `createSnapshot` records `basis.conversation` (total events/bytes,
  focused and background kept/omitted/seq range), states both sections in the audit
  prompt and `focus.txt`/`conversation.txt`, and the panel renders the same counts.
  The 64 MiB throw is gone; an oversized event stops the retained tail and is
  counted instead of being half-read. Omitted events are declared unknown, not
  absent or unfinished.
- Budgets: focused 8 MiB, background 16 MiB, single event 16 MiB. Rationale: the
  focused window carries the audit's actual subject; background only needs to reach
  back past the largest plausible audit interval. If the focused window itself is
  over budget, `basis.scope.coverage` says so.
- `node test/run.js` 114/114 in `build/dsh-audit-plugin-test` (tracked `node_modules`
  is a read-only symlink into the DSH install and has no `@iarna/toml`, so the scratch
  copy links the DSH packages and the profile's `@iarna`). New cases: newest-first
  budget keeps the tail and reports omission, oversized event, within-budget whole
  retention, and a real 25 MiB snapshot whose background omits oldest events while
  the focused window stays complete.
- Real transcript check (decompressed `session.v4.jsonl.zstd`, 113147 events,
  65.4 MiB serialized): a manual lookback snapshots in 8.3 s with the focused
  window complete (1481 events, 2.3 MiB) and background 16.0 MiB / 10620 events
  reaching back ~10 days, omitting the 38529 older events it reports.
- Packed `dsh-codex-audit-0.2.3.tgz` (SHA-256
  `dd7b2ed6c5ec9bb15b99cf7dbe890e32368335b3317804fcbcc5cbb36ccb6d78`) and
  installed it into the Web profile; every installed `lib/` file matches this
  source and `list_bundles` shows `dsh-codex-audit 0.2.3` active. The same probe
  against the installed package reproduces the bounded snapshot on the real
  session (65.4 MiB, focus 1504 events complete, background 10620 kept /
  38552 omitted, 26.7 s including the 3101-file source hash pass).
- Not verified yet: the live host still runs the 0.1.25 code loaded at its
  2026-11-29 start, so the capacity fix activates only after the DSH host is
  restarted in an idle window; the panel rendering of the new counts is
  likewise unverified in the browser.

## 0.2.2 restore the composer dock button after the 0.2.0 regression (2026-11-28)

- 0.2.0 merged the panel's two executable-path state slots into one `paths` state
  but left the session-reset effect calling the removed `setPath('')`. React runs
  that effect on mount, the ReferenceError unmounts the component tree, and the
  composer's audit button disappears — the 0.2.0 dock was never visible.
- The client tests rendered the component but stubbed `React.useEffect` out, so
  they could not see a throwing effect. `test/client-lifecycle.test.js` now mounts
  the dock with effects executing and re-runs their cleanups; reintroducing
  `setPath('')` makes it fail. A second case statically rejects any `setX(...)`
  call that neither `React.useState` nor a local helper declares.
- Reverted the two speculative layout changes from 0.2.1 (a dock wrap rule and
  hiding the built-in turns/steps pill): they were aimed at a width theory that
  the crash explains, and the user asked not to hide the stats pill.
- `node test/run.js` 101/101. Installed 0.2.2 and verified the served client
  bundle rev changed and no longer contains `setPath(`.

## 0.2.0 audit is no longer Codex-only (2026-11-28)

- The audit card now selects models from two local agent CLI engines. Codex models
  come from the existing `models_cache.json`; Antigravity models come from
  `agy models` when the CLI is signed in, otherwise from a bundled list that the
  panel marks as such. Model ids stay the plain slug, so stored settings and
  history records migrate without rewriting. The record also stores the engine
  and the display label.
- Defaults: `gpt-6.2-sol` at `high` for Codex, `gemini-4-neon-high` at `high` for
  Antigravity. The panel groups models by engine and renames the dock/card to AI 审计.
- The Antigravity runner is `agy --print <prompt> --model <slug> --effort <level>
  --json-schema <file> --output-format json --sandbox --disable-slash-commands`.
  Its print-mode JSON envelope is parsed; a structured error keeps its own
  classification (auth/quota/model/transient) and the record states that no
  per-turn model observation is available instead of implying confirmation.
- Verified: `node test/run.js` 99/99, including new cases for slug labels and
  default efforts, `agy models` parsing (with ANSI and duplicate rows), signed-out
  fallback marking, live-vs-bundled catalog replacement, envelope parsing and
  classification, runner argument construction, `resolveAgy` order, and a host
  test proving both engines reach the panel and each keeps its own effort list.
- Real catalog on this host: 10 Codex models from `~/.codex/models_cache.json` and
  33 Antigravity models from the bundled list, `agy.source = fallback` with the
  sign-in notice. The installed 0.2.0 host runs `agy models` at startup (observed
  at 12:01:08 and again after reinstall at 12:02:39), so the live host built the
  same catalog.
- Installed `dsh-codex-audit-0.2.0.tgz` into the Web profile. A same-version
  reinstall is rejected as already installed, so the second packaging was applied
  with `remove_bundle` then `install_bundle`; every installed `lib/` file now
  matches the tracked source byte for byte and row `codex-audit` is active.
- Not verified: a real Antigravity model request (the CLI on this host is not
  signed in; it prints a Google authorization URL and waits), and the refreshed
  Web panel rendering in the browser.

## 0.1.25 accepts the 0.2.2 release-candidate line (2026-11-28)

- The manifest pinned `engines.dsh` to `0.2.2-rc.1`, so DSH 0.2.2-rc.5 rejected
  the installation with `incompatible-version`. `engines.dsh` is now
  `^0.2.2-rc.1`; the storage, storage-domain and typert-protocol peers carry the
  same range, Cordis stays `4.1.0`, and the lockfile resolves them to `0.2.2-rc.5`.
- Compatibility evidence: a scratch copy installed the 0.2.2-rc.5 packages and
  `node test/run.js` passed 84/84.
- Installed `dsh-codex-audit-0.1.25.tgz` (`npm pack --ignore-scripts`) into the
  Web profile. The manager reported `application: applied` with no warnings, and
  row `codex-audit` reports `fiberPhase: active`. Not verified: a real Codex
  audit and the refreshed Web panel.

## 0.1.17 migrate the pinned selection for existing sessions (2026-11-18)

- An existing Web session still persisted `gpt-6.1-sol` after 0.1.16 was installed.
  The manager used the default only for new sessions; the runner passed the saved
  selection to `codex -m`. Opening the manager now updates saved session model and
  effort to the pinned values. Settings unrelated to model selection and model
  evidence in completed records are preserved.
- All 78 tests passed. The migration test covers the saved settings, the next
  audit's runner inputs, and the prior record. Replayed the migration in memory
  with the installed module and the actual storage shape; the saved session became
  `gpt-6.2-sol / xhigh` and completed history was identical.
- Installed 0.1.17 into the Web profile with the official offline plugin command.
  After installation, the live `codexAudit/view` still reported `gpt-6.1-sol` and
  an active DSH goal. The running service was left in place. Live startup migration
  and a real audit with the new model remain unverified.
- Verified the served prompt dialog in an isolated Chrome profile with caching
  disabled, against the existing session on the live Web service. A real click
  on 立即审计 opened a visible centred dialog mounted under `document.body`.
  The prompt was prefilled, all four actions were present, and 取消 dismissed
  the dialog. The test did not click 开始审计. Existing tabs were not inspected.

## 0.1.16 the prompt dialog is a sibling portal, not a child of the panel body (2026-11-18)

- 0.1.15 made the dialog a portal, but the expression still sat in the children of `ca-body`, so the
  React element tree passed it as a child of the scrolling body. A portal's DOM parent is its second
  argument, so the DOM was correct -- but its React parent was still the body, which the panel
  re-renders on every state change. The block is now a sibling of the panel's own portal at the top of
  the returned fragment.
- Reported symptom after 0.1.15: the text "本次审计提示词" appeared inline in the panel between
  "恢复历史" and "连接与运行环境", i.e. exactly where it was in 0.1.14. That places it as the earlier
  layout, not the overlay: it was still being rendered as a body child.
- `test/client-guard.test.js` had selected the prompt dialog by `role="dialog"`, which also matches the
  panel itself; it now selects by `aria-label="本次审计提示词"`. That wrong selector is why the 0.1.15
  test passed while the dialog was in the wrong place.
- `npm test`: 77 passed, 0 failed.
- Not verified: still no real click in the Web GUI. The harness proves the element tree and the
  handlers, not the rendered position.

# Verification: dsh-codex-audit

## 0.1.15 the prompt dialog is a real overlay (2026-11-17; source only, not activated)

- 0.1.14 put the prompt panel inside the scrolling body, after the guard card and the connection
  details. Clicking 立即审计 therefore did appear to do nothing unless the operator scrolled down --
  reported as "没有弹窗". It was rendered, just not visible.
- Two causes, both fixed. The card was in the document flow rather than an overlay, and it sat inside
  an ancestor with `backdrop-filter`, which makes that ancestor the containing block for
  `position: fixed`; a modal nested there would have been positioned against the panel instead of
  the viewport. The dialog is now its own `createPortal` to `document.body`, centred, with a fixed
  backdrop, and the panel is a `role="dialog" aria-modal` overlay.
- Verified with `test/prompt-dialog.test.js`, which drives the component with a persistent state store
  and a setter that re-renders, then clicks the real nodes: no prompt dialog before the click, one
  after, prefilled with the configured default, buttons 清除 / 恢复默认 / 取消 / 开始审计, and
  开始审计 issuing exactly one `control` call carrying only this run's prompt before closing.
  `npm test`: 77 passed, 0 failed.
- Not verified: still no real click in the Web GUI. The harness renders the tree and invokes the
  handlers; it does not prove layout, stacking against other surfaces, focus trapping or Escape
  handling.

## 0.1.14 per-run audit prompt (2026-11-17; source only, not activated)

- "立即审计" now opens a dialog showing the configured default prompt. It can be cleared, replaced
  with a prompt for that one audit, and started. The text is this audit's only: it is stored on the
  record (`promptSource: 'run'`), never written into the session settings, and is gone when the
  panel closes or the page reloads. A scheduled audit still uses the configured prompt.
- An empty box is treated as "changed my mind", not "audit with no instructions": the request omits
  the prompt and the configured default applies. Otherwise clearing the box would silently strip the
  standing instructions from one run.
- `npm test`: 76 passed, 0 failed, including two manager cases (override applied and not persisted;
  blank override falls back) and one client case (dialog renders, starts from the default, offers 清除
  and 开始审计).
- Not verified: no real audit ran with an override, and the dialog was asserted through the existing
  `vm`-rendered client harness, not by clicking in the Web GUI. That harness renders the component
  tree; it does not prove layout, focus behaviour or that the host accepts the extra `prompt` field
  over RPC.

## 0.1.13 audit selection raised to gpt-6.2-sol (2026-11-17; source only, not activated)

- The audit selection now lives in one place, `AUDIT_MODEL` / `AUDIT_EFFORT` in
  `lib/audit-manager.js`. Previously the literal appeared in the default settings, the guard and
  the error text, and the GUI caption in `lib/client.js` was a third copy -- so advancing the model
  needed four coordinated edits and the panel could display a model the audit was not selecting.
- `AUDIT_MODEL` is `gpt-6.2-sol`; `AUDIT_EFFORT` stays `xhigh`. The host's `~/.codex/config.toml`
  names `gpt-6.2-sol`, and 14 recorded turn contexts in `~/.codex/sessions` report that model, so
  the pinned name matches what this host can actually select.
- The panel caption is derived from the settings the host reports, with an effort label table,
  instead of a hard-coded `GPT-6.1-Sol · Extra high`.
- `npm test`: 73 passed, 0 failed.
- Not verified: no real audit ran against `gpt-6.2-sol`. `npm test` exercises the guard, the
  default, the caption and the turn-context reader with fixtures; it does not prove the account can
  select that model at `xhigh`, nor that a live audit's observed context matches. The 0.1.6
  acceptance entry below still records what `gpt-6.1-sol` did and must not be read as covering this
  selection. `~/.codex/config.toml` sets `model_reasoning_effort = "medium"` for interactive use;
  the plugin passes `xhigh` explicitly and does not read that value.

## 0.1.12 activation-bounded audit scope (2026-11-16; installed and activated)

- Every off/on captures the observed session cursor plus bounded source hashes.
  Configuration edits and skip preserve the period; full successful reviews
  advance to their capture cursor. Failed/cancelled/blocked reviews do not consume
  full coverage. Completing an old period cannot advance a newly enabled one.
- Manual no-new-work and disabled-timer reviews explicitly look back one configured
  interval. ISO and numeric event times are supported. A lookback without a source
  baseline reports file-change counts as unknown, not zero. Full history remains
  available as background, with separate focused transcript and change manifests.
- Prompt now follows the user goal and related contracts where present, prioritizes
  current work and actionable evidence, and rejects the inference that missing
  snapshot material/empty commits prove no implementation or validation. Only the
  exact previous default migrates; custom and historical dispatched prompts remain.
- UI shows activation, coverage point, focus period/counts and limitations. Baseline
  hashes stay out of GUI polling. Baseline-only capture creates no scratch copy;
  secrets/source-size exclusions and stable-capture admission remain in force.
- `/home/tianxing/.local/share/deepseek-harness/runtime/node-v24.22.2-linux-x64/bin/node
  tools/dsh-codex-audit/test/run.js`: **73 passed, zero failures/skips**. Includes
  real CodexAudit host enable→observe cursor→workspace snapshot→focused transcript→
  completion→public view with a temporary Git repository, without a model request.
  Regressions cover off/on, failure, blocked scope, capture-vs-completion cutoff,
  delayed configuration superseded by disable, shutdown, and old-period completion.
  The real client factory test covers scope text while preserving folded defaults.
- Checked `origin/KVCache@8027f6c6b5e9c339e809da24a85661c183cbb421`:
  no corresponding plugin implementation exists. This plugin remains untracked;
  unrelated project/index edits were preserved. Reviewed changed owner, snapshot,
  GUI, storage and actual DSH RPC paths; `git diff --check` passed.
- Archived with `npm pack --offline --ignore-scripts`; **13 files** byte-match
  source and the installed package. SHA256:
  `ee80e09dd97b311871c4518ecd7c32838886b4a9edf8f4547e14f59cc0832ede`.
  Durable archive is `~/.dsh/profiles/web/plugin-packages/dsh-codex-audit-0.1.12.tgz`.
  Installed using the official DSH CLI/offline pnpm and persistent archive path;
  no dependency on disposable `/tmp` packaging files remains.
- Activation used the authenticated local **public**
  `pluginManager/setPluginEnabled(include:codex-audit, true)` operation. No service
  restart, module-cache manipulation, paid audit or injected task message was used.
  RPC returned `application=applied`, no warnings. Independent `codexAudit/view`
  then showed the new `auditWindow` interface and migrated prompt. The existing
  goal ID/revision/phase/activation were unchanged, audit idle, no plugin error;
  periodic auditing remained disabled and blocked-goal guard remained enabled.
- Functional scope capture uses the real host fixture; a paid live Codex report
  and pixel-level browser review were not run. Existing DSH sessions/history and
  configured interval were retained. Packaging scratch is retired after verification.

## 0.1.10 manual/periodic deadline repair (2026-11-15; installed)

- Confirmed from the real retained records: manual audit
  `AUD-ba091031-f60c-44a1-b55b-634804650227` started at 15:59:57 CST and
  finished at 16:08:59; the unchanged old timer admitted scheduled audit
  `AUD-9b8167fc-65e9-4eaf-8c88-093c9048fbf7` at 16:44:13, cancelled at
  16:45:24. These were sequential audits, not simultaneous duplicate jobs.
- Root cause: `AuditManager.start` reserved one job but did not advance an
  enabled schedule for manual or blocked triggers. Existing in-flight job
  deduplication worked; an old future deadline could still start another audit.
- New audit admission now advances the enabled timer to start + interval.
  Joining an existing job does not advance it again; disabled timers stay
  disabled. Periodic missed-slot coalescing and the separate blocked-goal queue
  retain their existing ownership. History rows show the trigger category.
- Added four manager regressions; the original implementation failed three
  with the observed stale deadline/extra-record behavior. After the fix, all
  **59 tests passed**, including simultaneous tick/click and a long audit
  crossing another deadline. The real client factory test checks trigger text
  and the timer explanation. No paid audit or three-hour wall-clock wait was
  used as a substitute for these deterministic checks.
- Inspected `origin/KVCache` at
  `8027f6c6b5e9c339e809da24a85661c183cbb421`; it has no corresponding
  `tools/dsh-codex-audit` implementation or regression to port. The plugin is
  currently untracked in this checkout; unrelated pending changes were retained.
- Package SHA256:
  `8491409f0fad84e312368d2c8c952f45af92e5766c606ee67543df4f65061b56`.
  All 12 packaged files matched source and the installed web-profile package.
  Installation used the official DSH plugin CLI with offline pnpm. The running
  instance was independently confirmed to retain the old start function;
  installation alone was not treated as activation.
- Activation waits for a normal `completed` turn boundary, all agents idle,
  empty inboxes and no audit. A bounded one-shot listener uses only public
  Cordis events, native `goals.pause` and session flush; it does not replace
  services, module caches or fibers, and never cancels a running turn. The
  user previously explicitly authorized a safe-window restart and restoration
  of this same goal. Final activation evidence will be appended below.

## 0.1.9 blocked-goal review (2026-11-15; installed and activated)

- User-authorized behavior: a native goal becoming blocked triggers an immediate
  independent audit, produces a repair plan, delivers it to DSH and resumes the
  same goal when the plan is actionable. Public downloads, compatible database
  selection/configuration, dependency setup and resource alternatives are choices
  the auditor can make. DSH executes and verifies the plan. Genuinely unavailable
  private credentials, payment authorization or user-only information remain
  waiting cases. Existing permissions, acceptance requirements and explicit
  resource limits are retained.
- `node tools/dsh-codex-audit/test/run.js`: **55 passed**. Includes immediate
  block-event dispatch while periodic auditing is off, capacity queueing,
  deduplication, report admission before native resume, actionable downloads and
  database setup, waiting decisions, stale sources, round limits, changed/paused
  goals, human-stop veto, bounded source-capture retries and repeated-block caps.
  The component test executes the real client factory with a React hook fixture,
  verifies its collapsed default, blocked progress and revision-bound retry RPC.
  Native scheduling/recovery tests and previous audit tests also passed.
- Archive `dsh-codex-audit-0.1.9.tgz`, SHA256
  `3256f8b72e60c9312f6fc7f573fbbf46d0bf091b59a941dacab2e5985add9a4e`.
  All 12 packaged files matched source and the installed web-profile package.
  Installed using DSH's existing plugin CLI and isolated Node/pnpm, without
  modifying other plugins or the default Node runtime. An intermediate 0.1.8
  archive was superseded before activation by this clarified decision policy.
- Initial activation was deferred. The running DSH goal was active/armed at
  round 23 with work and input pending. No whole-service restart was performed.
  A native replacement preview reported only `codex-audit` and six own modules;
  native partial reload returned without replacing its old instance. Read-only
  checks still showed the original fiber and no guard. A proposed manual
  cache/registry/fiber replacement was rejected by automatic approval review for
  risk to the live goal/session; it was not executed.
- The user subsequently explicitly approved an idle-window restart and restoration
  of the same goal. After round 26 completed normally, a maintenance pause was
  recorded through native `goals.pause` and flushed. All agents were idle, no
  non-goal input or audit was pending, and the exact paused goal revision was
  rechecked through public RPC. DSH exited gracefully on SIGTERM; no force kill,
  module/registry manipulation or active-command interruption was used.
- Restarted through the original Node 24 launcher and web profile. Restored the
  original `open-design / deepseek-v4.1-flash` selection. Public `goals/resume`
  resumed goal `goal-ff447d2b-6e07-45ab-8407-35649026b4f3`; revision changed from
  2 to 3 for the pause and 4 for the explicit resume. The native driver admitted
  round 27 while retaining the 256-round cap. Public `codexAudit/control` enabled
  the guard for that exact goal. Independent RPC checks confirmed guard enabled,
  guard status running, goal active/armed, DSH running, no plugin error and the
  original enabled three-hour periodic audit setting. Completed at
  `2026-11-15T20:37:52.819Z`. See `activation-20261115.json`.
- No real blocked-goal Codex audit/automatic unblock has been claimed
  from these fixture tests. No product build, Spec edit, product-source change,
  commit or push was performed. User conversation and active NDNSF work were
  retained. `origin/KVCache` at
  `8027f6c6b5e9c339e809da24a85661c183cbb421` has no corresponding plugin source.

## 0.1.7 working-tree audit update (2026-11-15)

- Each invocation still copies actual working files, and now explicitly records
  `sourceMode=working-tree`, capture time and selected-source staged/unstaged/
  untracked/deleted path status. Prompt, delivery and history distinguish the
  working tree from its HEAD baseline. Legacy records do not invent this metadata.
- Admission rechecks both path status and complete admitted source contents/list.
  Completion retains the existing stale-source warning for work performed by DSH
  after capture. Historical conversation cannot override current snapshot files.
- `node tools/dsh-codex-audit/test/run.js`: 32 tests passed. Snapshot fixtures
  exercise staged-only changes, staged content subsequently edited again,
  deletions, untracked source, ignored active Spec, secret exclusions, source
  staleness and fresh recapture at unchanged HEAD. Real host `steer()` fixture
  asserts working-tree language in the delivered report.
- Package `dsh-codex-audit-0.1.7.tgz`, SHA256
  `ced0c96fbcd2862432d5e45bff887360c391e069ea9256f77287941236dd985b`;
  all 11 packaged files matched source and the installed web-profile package.
  Installed through DSH's maintained plugin CLI using its isolated Node 24/pnpm.
- An attempted HMR reconciliation was followed by loss of the Inspector endpoint
  and DSH process. Its async result could not be retrieved (invalid remote object
  ID); no successful hot replacement is claimed. Restored the original web profile
  with the existing DSH launcher on loopback port 3080. The restored service
  returned its expected unauthenticated HTTP 401, and Inspector script-source
  checks confirmed both loaded `index.js` and `snapshot.js` contain the new
  `describeBasis` implementation. A disconnected VS Code panel may need to reconnect.
- No new paid Codex audit was launched, and no claim is made that an interrupted
  DSH model request resumed automatically. No product build, product code edit,
  commit or push was performed. `origin/KVCache` at
  `8027f6c6b5e9c339e809da24a85661c183cbb421` has no corresponding plugin path.

## Historical 0.1.6 verification

Verified locally on 2026-11-15, using the existing DSH web profile and isolated
Node 24. Original DSH work continued throughout. No NDNSF product build, cluster
job or product-source edit was performed by this plugin task.

## Frozen delivery

- Source: `tools/dsh-codex-audit/`; installed version: **0.1.6**.
- Archive: `~/.dsh/profiles/web/plugin-packages/dsh-codex-audit-0.1.6.tgz`.
- SHA256: `ac15c03d9e57a29a8138572eded600c81ce8df87e6467fd610bff325b6ad82c8`.
- All eleven packaged files matched source, archive and installed bytes.
- Backup: `~/.dsh/backups/before-codex-audit-20261115T152352Z`.
- `origin/KVCache` at `8027f6c6b5e9c339e809da24a85661c183cbb421` contains no
  corresponding `tools/dsh-codex-audit` implementation to port.

## Acceptance evidence

| Requirement | Actual verification |
| --- | --- |
| Parallel execution | Real Codex process ran while original DSH agent remained running. |
| Model/effort | Explicit arguments and exact matching Codex turn contexts confirmed `gpt-6.1-sol` / `xhigh`; no fallback. Version 0.1.6 backfilled both completed audits from matching thread IDs. Real GUI displayed `Codex 运行记录确认：gpt-6.1-sol · Extra high（xhigh）`, removed the unconfirmed row and remained collapsed. This confirms Codex runtime selection, not a remote server's internal routing. |
| Host schedule and controls | Core due-time/restart tests; real GUI 1 → 5 → 3 hours, enable switch, skip 12:39 → 15:39, then restore three hours. Final schedule enabled at three hours. No wall-clock three-hour wait claimed. |
| Snapshot | Real Spec 224 audit: HEAD `187f6d016396cfac21196f6bc3325239d16c7d57`, seq 63869, 2725 files / 76838596 bytes, 37787206 transcript bytes in 146 hashed chunks. |
| Read-only | Read-only Codex sandbox and isolated configuration; audit independently checked snapshot hashes unchanged. Fixture source, instructions and contract also unchanged. |
| Report and actual response | `AUD-0be93e15-b012-4716-aae4-8a0d868dd529`, Codex thread `01a1dfda-7d78-7bb2-8a53-540d80a5c762`: 5181-character report admitted at original DSH seq 63964; explicit DSH response `71bc71f4-6a73-4c7c-9974-ce6744dced17`. |
| Document correction | Real isolated audit `AUD-0b6e655e-e316-4a6b-90b5-b10caa03d404` proposed README's deliberate `add(1,2)=4` → `3`. Plugin applied it. arithmetic.cpp, AGENTS.md, feature pointer and Spec bytes stayed unchanged. |
| Lost-input recovery | Fixture initially lacked a DSH model; report left inbox before admission. After selecting the existing main route for that fixture, the production reconciler resent the same identity: admitted seq 24, two delivery attempts, explicit response `16413cb9-8344-4a13-93bf-b8ed6b8cc6e9`. No second Codex audit. |
| Actionable errors | Real GUI invalid Codex path displayed `CODEX_NOT_FOUND`, path and remedy; automatic discovery restored. Core tests cover auth/model errors, bounds, timeout/cancel, storage and delivery failures. |
| Visual history | Final GUI paginates summaries, loads full reports on expansion, renders real Markdown tables and actual replies, shows token usage and successfully locates the original response in Chat. |
| Collapsed GUI | Starts closed; click opens; body Portal has 744px panel height in 776px viewport; advanced settings folded; Esc closes; hidden/visible transitions leave it collapsed. Left closed. |
| Persistence | Real plugin reloads retained reports, failures, replies and settings through the storage-domain facility. Core restart tests mark interrupted work. Host/OS power loss not separately exercised. |

`node test/run.js` with isolated DSH Node 24: **31 tests passed**. They include
real subprocesses, real temporary Git snapshots, installed DSH service contracts,
reply chronology, dropped-input recovery, conflicts and bounded retry behavior.
Metadata tests cover exact thread identity, differing local config, missing
evidence, mixed selection, path traversal and excluding later thread resumes.

## Review and scope

Review corrected packaging dependencies, storage-domain naming, repeated stream
capture, user-event deduplication, persistence before delivery, reply chronology,
full-report polling, stale-source checks, output/retry bounds, invalid proposals,
guarded document writes, log-admission recovery and GUI clipping/default state.
Same-version package cache reuse was fixed through immutable version increments
and source/archive/installed byte comparison. Initial failed attempts remain in
history instead of being presented as successes.

Spec 224 findings are static audit advice, not inference qualification. Its task
changes remain proposals and quickstart correction awaits review against current
work. Fixture acceptance qualifies plugin behavior only. Unsupported local Codex
conditions and custom provider configurations produce errors instead of downgrade.

Own fixture Agent was released through its exact owned lifecycle callback while
the original DSH agent remained running. Snapshot owners already removed their
directories. Closeout removes the owned acceptance directory, pack cache and
superseded local tarballs; durable reports, backup and final delivery remain.
## Clean-directory delivery check — 2026-11-18

Version `0.1.18` was tested from a copy containing only the Git-visible plugin
files and its new lockfile, with an empty HOME and no inherited DSH, Codex or
Node module paths. `npm ci --ignore-scripts` and `npm test` passed 79/79,
including standalone CLI discovery. `npm pack --ignore-scripts` produced
`dsh-codex-audit-0.1.18.tgz` (SHA-256
`da5d9da2e2d42cf5931cd3f786b793162611f2aba0d06946fb987ccdcf5f5e6b`).
Installed that tarball alone with `dsh plugin --profile web add` in a fresh DSH
`0.2.2-rc.1` Web profile. An authenticated request to `codexAudit/view` on the
loopback Host returned disabled settings and empty history for a new session.

## 0.1.19 selectable audit reasoning effort (2026-11-18)

The local Codex model catalog lists all four offered levels for
`gpt-6.2-sol`. The session setting defaults to `xhigh` and preserves valid
saved selections when the Host opens. Changing only the effort preserves the
audit deadline and coverage period.

Node 24 passed 81/81 tests, including the rendered selector, Host control,
storage reopen, invalid selection, and the actual arguments received by a
fixture Codex executable for each of the four choices. Nested Node stdout was
empty under the default tool sandbox (`EPERM` in a direct spawn probe). The
same suite passed on the host with fixture-only model execution.

The exact tarball was installed and started in a clean DSH Web profile.
Its authenticated RPC accepted the four choices, rejected `max`, and
returned the previously selected `ultra` after a Host restart. No real
Codex audit was started.

SHA-256 `58cac33a12bba2b279f872930bd4667c7aadbd58589d102543b4365cb4d73efd`.
All 13 installed files in the local Web profile matched the archive.
The live service still had active DSH tasks at installation.
This check made no Codex model request and did not use the personal profile.
# Model and effort selection in 0.1.20 (2026-11-18)

- Node 24 plugin suite passed 82 tests. An isolated DSH Web profile installed
  the archive, switched models, applied the new model's compatible efforts,
  rejected an invalid combination, and retained the choice after restart.
  The runner's fixture verified Codex argument forwarding without a live audit.
- The production Web profile contains the verified package. Its current
  Host still serves the previous audit API and owns a running goal. Activation
  waits for an idle window because the plugin manager reconciles the whole profile.
