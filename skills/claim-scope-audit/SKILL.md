---
name: claim-scope-audit
description: Trace paper and dissertation limitations back to design, implementation and evaluation. Use when a caveat may hide a fixable system defect, when a claim depends on a workaround, or when deciding what to repair, test and rewrite. Verify fixes against the original failure before extending the claim.
---

# Investigate limitations in research claims

Start from the research question. Read its answer in the abstract, results, captions, discussion and conclusion together. Include implicit restrictions in examples, denominators, exclusions and comparisons. Searching for words such as “only” and “may” can locate candidates but cannot decide which ones to change.

## Find what forces the restriction

Before editing, state the outcome a user should be able to rely on. Derive it from the research objective, the public contract and the application, independently of what the prototype happened to do. Ask what would break if an ordinary user removed the workaround. Look for hard-coded identities, missing accounting, silent fallback, late events, retries that outlive their owner, stale state, incomplete measurements and precision changes.

Trace a concrete contrary case from input through the caller, decision, state transitions and cleanup to an independently observable result. Include alternative implementations, supported modes, failures and recovery. Identify the first divergence. Decide what owns it.

- If the design excludes an intended use, specify the smallest revised rule, who enforces it and which safety, authorization, resource and compatibility guarantees must survive. Test the resulting tradeoff.
- If the code violates an existing rule, reproduce the failing input against the maintained path. Repair the shared owner. Check other callers, adverse cases and recovery. Keep the rejected input or failure as a regression.
- If the experiment masks or creates a limitation, repair the measurement, denominator, control or reference. Rerun it without filtering failures. Separate historical data from the corrected series.
- If the boundary follows from information the decision maker cannot obtain, explain it with two indistinguishable cases that need different decisions. Consider whether an acknowledgment, readback or change of protocol could supply the missing information. Keep a genuine safety condition.

When authorized to execute, implement and verify justified repairs before changing the finding. Compare the same trigger, inputs, resource budget, versions and oracle, apart from the stated intervention. Record changes in correctness, time, traffic and resource cost where relevant. Check the original failure and the nearest case that must still fail. A narrowed sentence, a longer timeout or the removal of a hard case cannot close an engineering defect.

## Test the remaining condition

Recover the proposition in plain language. Identify the actor, decision, outcome, comparison, unit, population and time horizon. Trace the claim to the actual rule or implementation and to the observations that test it. Match versions. Distinguish what the design permits, what the implementation enforces, what happened, and why it happened.

For each qualifier ask what would follow if it were absent or changed.

- A necessary condition needs an argument that the outcome implies the condition. A sufficient condition needs the reverse argument. Seek a counterexample to each implication separately. A successful configuration establishes feasibility. A failed alternative rules out that alternative under the measured conditions.
- A protocol or mathematical consequence can apply beyond the tested configuration when its assumptions are explicit. Derive it from a rule, ordering, accounting identity or invariant. Check exceptions and failure paths. Keep measured magnitudes and frequencies tied to their samples.
- A setting such as a device, seed or timeout often describes how a number was obtained. Place shared settings once near the method or comparison. Retain a condition with the finding when it changes the sign, interpretation, baseline, applicability or user decision.
- An untested condition leaves its effect unknown. Never convert missing coverage into a requirement or impossibility. A counterexample refutes a universal assertion without establishing prevalence.

## Resolve remaining evidence gaps

Choose the least costly action that can change the answer.

1. If the evidence suffices, lead with the strongest supported finding. Explain the mechanism and give the observation that distinguishes it from an alternative. Replace a list of configurations with the common rule where justified.
2. Reuse original records first. Match comparable cases, preserve failures and denominators, check alternative baselines, units, pairing and repeated measures. Show meaningful reversals or ranges. Label exploratory comparisons. Separate changes in multiple factors from effects isolated by a control.
3. If explanations remain distinguishable, state the changed factor, fixed inputs, expected outcomes under each explanation and independent observable before a new test. Include the nearest boundary or adverse case and a recovery check where relevant. Distinguish a replay, component check and full run.
4. If the repair changes a result, give the original failure, the mechanism, the changed observation and any remaining boundary. Separate component evidence from end-to-end outcomes. Do not transfer a benefit across experiments without a matched check.

Respect the requested scope and permissions. In review-only work, report proposed actions. When execution is requested, carry out supported work and identify any evidence that still requires new resources. Stop expanding a study once the competing explanations are resolved or the next distinction needs unavailable evidence.

## Verify the revised argument

Try to falsify the revised sentence using the strongest contrary case in the study. Check every restatement, data source, threshold, sign, unit, uncertainty and citation. Preserve failures and open questions in both annotated and clean versions. Keep audit decisions and implementation history in the existing work record or response. Give readers the finding, the evidence and the conditions they need to apply it.
