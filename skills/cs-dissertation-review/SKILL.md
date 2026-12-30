---
name: cs-dissertation-review
description: Audit or revise a computer science dissertation for cross-chapter consistency, originality, readability and agreement with implementations and experiments. Use for systems research, revision comparisons, committee preparation or evidence-based scoring.
---

# CS dissertation review

Use the author's standard and requested mode. A manuscript audit can end with findings.
For revision requests, fix supported problems and verify the result. Use the rubric
when a score or comparative assessment is wanted. Keep diagnostic scores separate
from university decisions. When reporting current Memphis CS requirements, check the
[department forms](https://www.memphis.edu/cs/current_students/forms.php) and
[defense form](https://www.memphis.edu/cs/pdfs/forms_grad_phd_dissertation_defense.docx).
Assess written evidence for problem solving and communication. Leave the speech,
live answers and official decision unassessed.

## Read independently, then reconcile

Identify the manuscript revision, companion material, relevant source revisions
and available records. For a comparison, name the starting version and what
would count as an improvement. Preserve unrelated edits and inspect the actual draft.

1. **Reader.** Read only the manuscript in order, including front matter, illustrations,
   notes, appendices and references. Use a fresh reader when available. Withhold
   previous findings, expected answers and project conventions. For each research
   question, retell the problem, prior capability, author's contribution, decision
   maker, comparison, outcome and remaining alternative explanation. Mark the first
   sentence where the reader has to guess. A concrete decision and why it matters
   should precede its mechanism, acronym or measurement in the abstract. Expand a
   term by explaining what it does. Check transitions between applications and versions.
2. **Evidence.** Independently reconstruct each answer from sources. Trace the actual
   entry point through configuration, decision, message or data, checks, execution
   and observable outcome. Match code to each historical run. Read the harness,
   assertions, raw records and analysis, including discarded observations. Identify
   who could see each event. Where possible, have a second reviewer do this before
   seeing the reader's account. For a solo review, separate the passes and say so.
3. **Compare.** Follow each question through methods, figures, captions, results,
   synthesis and conclusion. Trace the abstract and each answer back to a decisive
   comparison or counterexample. Include unmarked prose and qualitative claims.
   For each disagreement, locate both the earliest misleading phrase and the
   deciding observation. If history exists, inspect the old and revised passages
   and the reason for the change. Test whether later rewrites reintroduced the
   old error elsewhere. Treat previous verdicts as leads.

For a panel, distribute prior art, systems, domain results and whole-thesis
argument across relevant specialists. Have each reach a judgment before sharing
scores. Use a new reader for the revised draft where practical.

## Try to disprove the interpretation

Keep the numbers fixed and change one element of the reader's account. Ask which
sentence rules that reading out and which independent evidence decides it. Use
the relevant tests below, including plausible explanations favorable to the author.

- **Ownership and novelty.** Could the baseline already do this, or did the
  application make the choice before the framework ran? Distinguish inherited,
  joint and individual work. Verify decisive comparisons against primary sources
  at the relevant passage. A protocol reused twice gives no estimate of developer
  effort. Give the strongest baseline the same task. Can the author still name
  the contribution without quoting a speedup? Check whether a control bypasses
  an earlier filter and reaches the mechanism claimed to reject the input. For a universal claim, look for an
  alternate entry point or a partial side effect before rejection.
- **Events and observers.** Try substituting sent for received, received for
  admitted, a declared dependency for a transfer, a mock reply for computation,
  or a stored acknowledgment for a physical effect. Follow a request and its
  retries by identity. Can the actor making a decision see the researcher's
  evidence then? Distinguish what triggered a check from what let its reply
  arrive. Check what late, missing and duplicate replies establish. Locate
  the first observed interruption before assigning a cause. Test safe retry
  against a completed action with a lost reply.
- **Version and setting.** Separate the interface offered from the path exercised,
  injected input from network delivery, and a local process from simulated or
  physical hosts. Check actual device, precision, cache state and concurrency.
  A later unit test or repair cannot establish the cause of a historical result.
- **Units and population.** Rebuild scheduled, attempted, retried, completed,
  correct and timed populations. Keep original outcomes when summaries merge
  retests. Distinguish task, message, run and configuration. Check both clock
  endpoints, units, denominators, exclusions and rounding. A capacity limit is
  not a measured size. A mean of ratios may differ from a ratio of totals.
  Look for cumulative counters summed across reused workers. Find the exact
  row, column group and cell supporting a table citation. If it is absent,
  trace the underlying observation before adding a value or changing the citation.
- **Comparison and causality.** Name the common controls and every change.
  Compare matched observations at the independent sampling unit. Check ordering,
  first versus later requests, block effects, timeouts, uncertainty, sensitivity
  and reversals across conditions. Separate planned tests from exploratory ones.
  If several factors changed, report the observed contrast and identify what
  evidence would separate their effects.
- **Correctness.** Follow the independent reference, inputs, stopping rule and
  tolerance. Distinguish service completion, exact output, numerical agreement
  and domain success. Trace both sides of a check to their origins. Comparing
  a local expectation to its own copy cannot verify a returned value. Two runs
  within tolerance of a common reference can disagree with each other. Test
  the pair directly. Independently solve a checkable example even when the
  implementation matches its reference exactly. For sequences, inspect why
  generation stopped and compare like prefixes through the first divergence. Equal tokens need not imply equal scores or restored state.
  Check that negative controls reach the intended check and positive controls
  recover. Never discard an adverse result to improve a judgment.

## Choose a remedy and verify

Classify each consequential gap by the smallest action that could settle it.

- If the record already decides it, fix the earliest explanation and propagate
  the same actors, units and scope to every retelling. Preserve correct text.
  State the finding directly, with the relevant condition where it changes the
  interpretation. Avoid repeated disclaimers and internal task or debugging notes.
- If analysis is missing, reconstruct it from original records before proposing
  a rerun. If evidence is unavailable, identify the precise unresolved claim.
  Do not infer authorship, an unobserved event or an untested comparison.
- For a limitation, ask whether it is required by the problem, merely a tested
  setting, or a preventable design or implementation defect. Trace the last
  case to its owner, give a failing example and specify a paired check after
  repair. A caveat cannot fix a defect. Implement or run experiments only within
  the user's scope. If a new experiment is needed, name the competing explanations,
  control, observable and outcome that would change the answer.

Re-read changed sections together and test the strongest contrary reading again.
For central results, give a short answer, its locator, the supporting observation
and what would overturn it. Check that a reader can reach that answer unaided.
Recompute quantitative claims independently. Check each occurrence in context,
including captions, abstract and conclusion. If relying on automated checks, try
an isolated change in a number, unit or attribution while leaving its other
occurrences correct. Report where the check cannot distinguish meanings.

For manuscript edits, verify citations, equations and changed values against the
baseline. Build from the actual deliverable when possible. Inspect rendered pages,
reading order, references, links, tables, headings and chapter breaks. Separate
these checks from the scientific judgment. Report fixes, remaining objections and
what was actually checked in the existing record or response. Keep working notes
outside the thesis. Stop when material discrepancies are resolved or the missing
evidence and next discriminating test are explicit.

## Diagnostic rubric

Use these internal weights unless the author supplies a rubric. Give a finding,
locator and what would change the assessment for each scored criterion.

| Criterion | Max | Evidence to seek |
| --- | ---: | --- |
| Problem and significance | 10 | Concrete unsolved decision, beneficiaries and consequence |
| Original and independent contribution | 20 | Closest alternative, identifiable new mechanism, individual contribution |
| Related work | 10 | Comparable prior systems and differences justified from sources |
| Architecture and reasoning | 15 | Invariants, assumptions, counterexample and observable consequence |
| Experimental design | 15 | Matched comparison, controlled change, failure denominator and uncertainty |
| Evidence and reproducibility | 15 | Independent oracle, traceable configuration and reconstructible results |
| Argument and structure | 10 | Questions lead to mechanisms, tests and specific answers |
| Presentation | 5 | Precise language, accessible figures, references and formatting |

Use whole points. Full credit resolves plausible objections within the claim,
three quarters indicates a localized gap, half leaves a material alternative
explanation, and zero requires absent or contrary support in an inspected record.
Mark unavailable material unknown and report only the subtotal over assessable
criteria. Verify the arithmetic. Keep scales distinct. Report disagreement and
spread before summarizing a panel. Rescore with the same anchors and cite the
evidence behind changes. Flag a contradicted central claim, unresolved ownership
or invalid decisive comparison regardless of the total. Describe reviewers as
simulated and never turn scores into pass probabilities.
