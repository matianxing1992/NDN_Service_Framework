"""Reconcile Strata routing and execution evidence for one fixed placement."""

import re


def coverage_receipt(main, remote, completed, *, inputs=4096, outputs=512, rounds=1,
                     all_layers=True, target_layer=0, strict=True):
    batched = inputs - 1
    if batched <= 0:
        raise ValueError("two-phase coverage needs at least two input tokens")
    summary = {}
    unique = True
    coverage = {}
    for match in re.finditer(r'NDNSF_EP_COVERAGE layer=(\d+) blocks=(\d+) hot=(\d+) cold=(\d+) mixed=(\d+) cpu=(\d+)',
                             remote):
        layer, blocks, hot, cold, mixed, cpu = map(int, match.groups())
        unique &= layer not in coverage
        coverage[layer] = dict(blocks=blocks, hot=hot, cold=cold, mixed=mixed, cpu=cpu)
    summary['remoteCoverage'] = coverage
    covered = {layer for layer, item in coverage.items() if item['blocks']}
    expected = set(range(40)) if all_layers else {target_layer}
    routing = {}
    for match in re.finditer(r'NDNSF_EP_ROUTING layer=(\d+) blocks=(\d+) slots=(\d+) peer=(\d+)',
                             main):
        layer, blocks, slots, peer = map(int, match.groups())
        unique &= layer not in routing
        routing[layer] = dict(blocks=blocks, slots=slots, peer=peer)
    summary['mainRouting'] = routing
    summary['mixedBlocks'] = sum(item['mixed'] for item in coverage.values())
    # The last prompt token produces the first output in the single-row loop.
    prompt = {}
    peer_prompt = {}
    prompt_ok = True
    for match in re.finditer(r'NDNSF_EP_PROMPT layer=(\d+) start=(\d+) tokens=(\d+) peerRows=(\d+) '
                             r'peerRoutes=(\d+) peerBlocks=(\d+)',
                             main):
        layer, start, tokens, active, routes, blocks = map(int, match.groups())
        info = prompt.setdefault(layer, dict(tokens=0, rows=0, routes=0, blocks=0))
        prompt_ok &= (info['tokens'] % batched == start and 0 < tokens <= batched - start and
                      blocks <= active <= tokens and active <= routes <= 8 * active)
        info['tokens'] += tokens
        info['rows'] += active
        info['routes'] += routes
        info['blocks'] += blocks
    for match in re.finditer(r'NDNSF_EP_PROMPT_PEER layer=(\d+) start=(\d+) rows=(\d+) hot=(\d+) cold=(\d+)',
                             remote):
        layer, start, active, hot, cold = map(int, match.groups())
        info = peer_prompt.setdefault(layer, dict(rows=0, hot=0, cold=0, blocks=0))
        prompt_ok &= 0 <= start < batched and 0 < active <= min(32, batched - start)
        info['rows'] += active
        info['hot'] += hot
        info['cold'] += cold
        info['blocks'] += 1
    summary.update(promptRouting=prompt, promptCoverage=peer_prompt)
    if strict and all_layers:
        prompt_ok &= (set(prompt) == set(peer_prompt) == expected and
                      all(item['tokens'] == batched * rounds and
                          item['blocks'] == peer_prompt[layer]['blocks'] and
                          item['rows'] == peer_prompt[layer]['rows'] and
                          item['routes'] == peer_prompt[layer]['hot'] + peer_prompt[layer]['cold']
                          for layer, item in prompt.items()))
    summary['promptMatch'] = prompt_ok
    summary['promptBlocks'] = sum(item['blocks'] for item in peer_prompt.values())
    summary['decodeBlocks'] = sum(item['blocks'] for item in coverage.values())
    summary['coverageMatch'] = (
        unique and prompt_ok and
        (not all_layers or summary["mixedBlocks"] > 0) and
        covered == expected and summary['decodeBlocks'] + summary['promptBlocks'] == completed and
        (not all_layers or set(routing) == expected) and
        all(layer in routing and routing[layer]['slots'] == outputs * 8 * rounds and
            routing[layer]['blocks'] == coverage[layer]['blocks'] and
            routing[layer]['peer'] == coverage[layer]['hot'] + coverage[layer]['cold']
            for layer in expected))
    return summary
