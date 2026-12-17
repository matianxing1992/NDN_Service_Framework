"""Reconcile Strata routing and execution evidence for one fixed placement."""

import re
from collections import defaultdict
from math import ceil
from statistics import mean


def timing_summary(samples):
    if not samples:
        return {'count': 0}
    ordered = sorted(samples)
    return {'count': len(ordered), 'meanMs': mean(ordered),
            **{f'p{q}Ms': ordered[ceil(q * len(ordered) / 100) - 1] for q in (50, 95, 99)}}


def transfer_timing_receipt(main, remote, prompt_blocks, decode_blocks):
    """Align both Face clocks on one host and summarize the decode operations."""
    first, last = 2 * prompt_blocks, 2 * (prompt_blocks + decode_blocks)
    events = defaultdict(lambda: defaultdict(list))
    work = {}
    root = re.compile(
        r'EP_ROOT_WIRE kind=(\w+) steady_us=(\d+) name=.*?/(?:8=)?OP/'
        r'(?:8=)?(EXPERT_RETURN|EXPERT_DISPATCH)/(?:8=)?INDEX/(?:8=)?(\d+)/')
    markers = {
        'corePrepare': re.compile(r'NDNSF_CORE_PUBLISH_SPLIT_MS prepare=([\d.eE+-]+)'),
        'diSealEncode': re.compile(r'NDNSF_DI_PUBLISH_SPLIT_MS .*?seal_encode=([\d.eE+-]+)'),
        'rootValidation': re.compile(r'NDNSF_EXACT_DATA_MANIFEST_ROOT_MS ([\d.eE+-]+) accepted=1'),
    }
    limited = False
    for role, path in [('main', main), ('remote', remote)]:
        measured = {key: [] for key in markers}
        peer_backend = []
        for line in path:
            limited |= 'EP_ROOT_WIRE_LIMIT' in line
            match = root.search(line)
            if match:
                event, stamp, kind, index = match.groups()
                number = int(index)
                if first <= number < last:
                    events[(kind, number)][event].append(int(stamp))
            for key, pattern in markers.items():
                match = pattern.search(line)
                if match:
                    measured[key].append(float(match[1]))
            backend = re.search(r'phase=expert_backend_decode duration_us=(\d+)', line)
            if backend:
                peer_backend.append(int(backend[1]) / 1000)
        # An extra record would make the stage boundary ambiguous.
        work[role] = {key: timing_summary(values[prompt_blocks:-1])
                      if len(values) == prompt_blocks + decode_blocks + 1
                      else {'count': 0, 'observedRecords': len(values)}
                      for key, values in measured.items()}
        if role == 'remote':
            work[role]['backendAndLocalIpc'] = timing_summary(peer_backend)

    kinds = ('interestSent', 'interestReceived', 'dataSent', 'dataReceived')
    wire = {}
    for direction in ('EXPERT_DISPATCH', 'EXPERT_RETURN'):
        legs, hold = [], []
        for (operation, _), stamps in events.items():
            if operation != direction or any(len(stamps[kind]) != 1 for kind in kinds):
                continue
            requested, arrived, sent, received = (stamps[kind][0] for kind in kinds)
            if not requested <= arrived <= sent <= received:
                continue
            legs.append(((arrived - requested) + (received - sent)) / 1000)
            hold.append((sent - arrived) / 1000)
        wire[direction] = {'faceTransit': timing_summary(legs),
                           'interestHoldAtProducer': timing_summary(hold),
                           'unpaired': decode_blocks - len(legs)}
    return {'rootWire': wire, 'decodeStages': work, 'traceLimitReached': limited}


def _match_prompt_blocks(chunks, peer_blocks, batched, rounds, layers, boundaries):
    """Match ordered sparse Strata blocks to each routed layer of each prompt chunk."""
    counts = []
    ends = []
    next_layer = first = cursor = count = chunk_tokens = 0
    for index, chunk in enumerate(chunks, 1):
        layer, start, tokens, rows, routes, blocks = chunk
        if layer != next_layer or start != first or not 0 < tokens <= batched - start:
            return []
        if layer == 0:
            chunk_tokens = tokens
        elif tokens != chunk_tokens:
            return []
        if blocks > (tokens + 31) // 32 or cursor + blocks > len(peer_blocks):
            return []
        previous = start - 1
        for _ in range(blocks):
            peer_layer, position, active, hot, cold = peer_blocks[cursor]
            # Strata compacts the active rows within each 32-token block. Entirely
            # local blocks have no peer record, so gaps are legal but repeats are not.
            if (peer_layer != layer or position <= previous or (position - start) % 32 or
                    not 0 < active <= min(32, start + tokens - position) or
                    not active <= hot + cold <= 8 * active):
                return []
            previous = position
            rows -= active
            routes -= hot + cold
            cursor += 1
        if rows or routes:
            return []
        count += blocks
        next_layer += 1
        if next_layer == layers:
            next_layer = 0
            first += tokens
            if first == batched:
                ends.append((index, cursor))
                counts.append(count)
                first = count = 0
    if next_layer or first or cursor != len(peer_blocks) or len(counts) != rounds:
        return []
    if boundaries is not None and ends != boundaries:
        return []
    return counts


def coverage_receipt(main, remote, completed, *, inputs=4096, outputs=512, rounds=1,
                     all_layers=True, target_layer=0, strict=True, prompt_boundaries=None):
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
    chunks = []
    peer_blocks = []
    prompt_ok = True
    for match in re.finditer(r'NDNSF_EP_PROMPT layer=(\d+) start=(\d+) tokens=(\d+) peerRows=(\d+) '
                             r'peerRoutes=(\d+) peerBlocks=(\d+)',
                             main):
        layer, start, tokens, active, routes, blocks = map(int, match.groups())
        chunks.append((layer, start, tokens, active, routes, blocks))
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
        peer_blocks.append((layer, start, active, hot, cold))
        info = peer_prompt.setdefault(layer, dict(rows=0, hot=0, cold=0, blocks=0))
        prompt_ok &= 0 <= start < batched and 0 < active <= min(32, batched - start)
        info['rows'] += active
        info['hot'] += hot
        info['cold'] += cold
        info['blocks'] += 1
    summary.update(promptRouting=prompt, promptCoverage=peer_prompt)
    if strict and all_layers:
        counts = _match_prompt_blocks(chunks, peer_blocks, batched, rounds, len(expected),
                                      prompt_boundaries)
        summary['promptBlocksByRound'] = counts
        prompt_ok &= bool(counts) and set(prompt) == set(peer_prompt) == expected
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
