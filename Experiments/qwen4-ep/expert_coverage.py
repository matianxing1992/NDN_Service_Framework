"""Reconcile Strata routing and execution evidence for one fixed placement."""

import re
from bisect import bisect_left
from collections import defaultdict, deque
from math import ceil, isfinite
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


def _member_window(producer, consumer):
    """Return producer arrival and send bounds for a fully sampled exact batch."""
    n = int(producer['data'])
    if not (0 < n == int(consumer['receivedData']) ==
            int(consumer['interests']) == int(producer['receivedInterests'])):
        return None
    stamps = []
    for side, field in ((consumer, 'segmentInterestUs'), (producer, 'segmentInterestUs'),
                        (producer, 'segmentDataUs'), (consumer, 'segmentDataUs')):
        values = list(map(int, side[field].split(',')))
        if len(values) < n or min(values[:n]) <= 0 or any(values[n:]):
            return None
        stamps.append(values[:n])
    if (min(stamps[0]) != int(consumer['firstInterestUs']) or
            max(stamps[3]) != int(consumer['lastDataUs']) or
            any(not a <= b <= c <= d for a, b, c, d in zip(*stamps))):
        return None
    return dict(firstArrivalUs=min(stamps[1]), lastArrivalUs=max(stamps[1]),
                firstSendUs=min(stamps[2]), lastSendUs=max(stamps[2]))


def _fields(line):
    return dict(item.split('=', 1) for item in line.split() if '=' in item)


_PROMPT_PEER = re.compile(
    r'NDNSF_EP_PROMPT_PEER layer=(\d+) start=(\d+) rows=(\d+) hot=(\d+) cold=(\d+)')
_PROMPT = re.compile(
    r'NDNSF_EP_PROMPT layer=(\d+) start=(\d+) tokens=(\d+) peerRows=(\d+) '
    r'peerRoutes=(\d+) peerBlocks=(\d+)')


class ExchangeTiming:
    """Join serial two-role markers by request, operation and planned name.

    Dispatch and return are the wire directions. In gather mode both carry
    contributions, and either side may finish reading first.
    """

    def __init__(self, requests, *, gather=False, detailed=True):
        self.requests = requests
        self.gather = gather
        self.detailed = detailed
        self.terminal = []
        self.fetch = {}
        self.publish = defaultdict(deque)
        self.backend = {}
        self.packets = defaultdict(dict)
        self._seal = defaultdict(deque)
        self._member = {}
        self._active = None
        self._reading = {}
        self._blocks = {}

    def _publication_sample(self, role, line):
        # A logger line can share its newline with a stdout measurement.
        if 'NDNSF_DI_SEAL_SPLIT_MS ' in line:
            line, _, sample = line.partition('NDNSF_DI_SEAL_SPLIT_MS ')
            fields = _fields(sample)
            self._seal[role].append(dict(segments=int(fields['segments']),
                                         seal=float(fields['seal']), encode=float(fields['encode'])))
        # These three stdout records are serialized by the publishing worker.
        # Attach the two manifest-only splits to that worker's last seal.
        for marker, keys in (
                ('NDNSF_CORE_PUBLISH_SPLIT_MS ', ('prepare', 'packet_copy', 'commit')),
                ('NDNSF_DI_PUBLISH_SPLIT_MS ', ('manifest_build', 'manifest_sign',
                                               'manifest_encode'))):
            if marker not in line:
                continue
            line, _, sample = line.partition(marker)
            fields = _fields(sample)
            if not self._seal[role]:
                raise ValueError('EP publication split before seal')
            split = self._seal[role][-1]
            for key in keys:
                value = float(fields[key])
                if key in split or not isfinite(value) or value < 0:
                    raise ValueError('invalid EP publication split')
                split[key] = value
        return line

    def observe(self, role, line):
        # Both gather directions publish exact members, including prefill and
        # the echo. Use their keyed clocks, not the interleaved stdout splits.
        if self.gather and 'NDNSF_DI_MEMBER_PUBLISH_US ' in line:
            fields = _fields(line.partition('NDNSF_DI_MEMBER_PUBLISH_US ')[2])
            op = int(fields['op'])
            key = fields['requestId'], op
            if fields['role'] != role or op % 2 != (role == 'remote') or key in self._member:
                raise ValueError('misplaced or duplicate EP member publication')
            stamps = [int(fields[k]) for k in (
                'begin', 'reference', 'checked', 'chunks', 'reserved', 'seal',
                'encoded', 'core', 'published', 'finish')]
            if stamps[0] <= 0 or stamps != sorted(stamps):
                raise ValueError('invalid EP member publication clocks')
            self._member[key] = stamps
        if not self.gather and '_SPLIT_MS ' in line:
            line = self._publication_sample(role, line)
        if 'stage=DEPENDENCY_FETCH ' in line:
            # A Face trace can precede or follow the stage on the same line.
            # Both have steady_us. Only the stage clock bounds the fetch.
            stage_line = line.split('stage=DEPENDENCY_FETCH ', 1)[1]
            fields = _fields(stage_line.partition('EP_ROOT_WIRE ')[0])
            op = int(fields['operationIndex'])
            key = fields['requestId'], op
            stage = fields['status']
            if op % 2 != (role == 'main') or stage not in ('begin', 'complete'):
                raise ValueError('unexpected EP fetch direction or stage')
            name, marks = self.fetch.setdefault(key, (fields['plannedName'], {}))
            if name != fields['plannedName'] or stage in marks:
                raise ValueError('ambiguous EP fetch markers')
            marks[stage] = int(fields['steady_us'])
            if stage == 'begin':
                if role in self._reading:
                    raise ValueError('overlapping EP reads')
                self._reading[role] = key
            elif self._reading.pop(role, None) != key:
                raise ValueError('unmatched EP read completion')
            if role == ('main' if self.gather else 'remote'):
                self._active = key if stage == 'complete' else None
        elif self.gather and role == 'main' and 'NDNSF_EP_PROMPT layer=' in line:
            # The chunk ends after its last odd fetch. A zero-share block
            # still exchanges IDs but has no corresponding local kernel log.
            match = _PROMPT.search(line)
            if not match or not self._active:
                raise ValueError('unmatched EP gather chunk')
            layer, start, tokens, _, _, count = map(int, match.groups())
            rid, last = self._active
            if not tokens or count != (tokens + 31) // 32 or count > (last + 1) // 2:
                raise ValueError('invalid EP gather chunk')
            for i in range(count):
                key = rid, last - 2 * (count - i - 1)
                if key in self._blocks:
                    raise ValueError('overlapping EP gather chunks')
                self._blocks[key] = layer, start + 32 * i, min(32, tokens - 32 * i)
        elif not self.gather and 'NDNSF_EP_PROMPT_PEER ' in line:
            match = _PROMPT_PEER.search(line)
            if (role != 'remote' or not match or not self._active or
                    self._active in self._blocks):
                raise ValueError('unmatched EP prefill block')
            self._blocks[self._active] = tuple(map(int, match.groups()))
        elif ((self.gather and 'phase=tensor_members_decode_open ' in line) or
              'phase=tensor_segments_decode_decrypt ' in line or
              'phase=tensor_reconstruct_validate ' in line):
            fields = _fields(line)
            key = self._reading.get(role)
            if not key or key[0] != fields['requestId'] or role != fields['role']:
                raise ValueError('unmatched EP input phase')
            marks = self.fetch[key][1]
            phase, duration = fields['phase'], int(fields['duration_us'])
            if duration < 0 or phase in marks:
                raise ValueError('invalid EP input phase')
            marks[phase] = duration
        elif 'phase=expert_backend_decode ' in line:
            fields = _fields(line)
            if (role != 'remote' or not self._active or self._active in self.backend or
                    self._active[0] != fields['requestId']):
                raise ValueError('unmatched EP backend phase')
            # Older traces provide the duration but no backend end timestamp.
            end = int(fields['steady_us']) if 'steady_us' in fields else None
            self.backend[self._active] = int(fields['duration_us']), end
        elif 'direction=publish-exact-ndn ' in line:
            fields = _fields(line)
            name = fields['planned_name']
            if fields['producer'] != role:
                raise ValueError('misplaced EP publication')
            self.publish[role].append((fields['session'], name))
            if not self.gather and role == 'remote':
                self._active = None

    def record_wire(self, role, record):
        pair = self.packets[record['name']]
        if role in pair:
            raise ValueError('duplicate EP exchange wire record')
        # Keep only the counters and samples needed after the other role's log.
        fields = ('interests', 'interestBytes', 'data', 'dataBytes', 'receivedInterests',
                  'receivedData', 'firstInterestUs', 'lastDataUs')
        if self.detailed:
            fields += ('segmentInterestUs', 'segmentDataUs')
        else:
            fields += ('receivedInterestBytes', 'receivedDataBytes')
        pair[role] = {k: record[k] for k in fields}

    def _direction(self, request_id, op, exact, prefill):
        name, marks = self.fetch.pop((request_id, op))
        # Each stream is serial. Consume both in plan order, including prefill
        # and the terminal echo, and verify the full planned name.
        role = 'remote' if op % 2 else 'main'
        if self.detailed:
            if not self.publish[role] or (not self.gather and not self._seal[role]):
                raise ValueError('missing EP publication or sealing measurement')
            session, published = self.publish[role].popleft()
            if session != request_id or name != published:
                raise ValueError('EP publication differs from fetch')
        wire_name, sep, _ = name.rpartition('/8=RANK/')
        kind = 'EXPERT_RETURN' if op % 2 else 'EXPERT_DISPATCH'
        if not sep or not wire_name.endswith(f'/8=OP/8={kind}/8=INDEX/8={op}'):
            raise ValueError('EP wire operation mismatch')
        pair = self.packets.pop(wire_name)
        producer, consumer = pair['main'], pair['remote']
        if op % 2:
            producer, consumer = consumer, producer
        first, last = int(consumer['firstInterestUs']), int(consumer['lastDataUs'])
        if not 0 < marks['begin'] <= first <= last <= marks['complete']:
            raise ValueError('noncausal EP fetch window')
        result = dict(interests=int(consumer['interests']),
                      interestBytes=int(consumer['interestBytes']),
                      data=int(producer['data']), dataBytes=int(producer['dataBytes']))
        result.update(faceUs=last - first, beginUs=marks['begin'], firstInterestUs=first,
                      lastDataUs=last, completeUs=marks['complete'])
        if not self.detailed:
            # Both Faces observe a serial direction. A retry can increase packet
            # counts without adding a logical exchange or a new start time.
            result.update(receivedInterests=int(producer['receivedInterests']),
                          receivedInterestBytes=int(producer['receivedInterestBytes']),
                          receivedData=int(consumer['receivedData']),
                          receivedDataBytes=int(consumer['receivedDataBytes']),
                          waitUs=marks['complete'] - marks['begin'])
            if (any(int(producer[k]) or int(consumer[v]) for k, v in (
                    ('interests', 'data'), ('interestBytes', 'dataBytes'),
                    ('receivedData', 'receivedInterests'),
                    ('receivedDataBytes', 'receivedInterestBytes'))) or
                    any(result[k] <= 0 for k in (
                        'interests', 'interestBytes', 'data', 'dataBytes', 'receivedInterests',
                        'receivedInterestBytes', 'receivedData', 'receivedDataBytes'))):
                raise ValueError('invalid EP operation traffic')
            return result
        if self.gather:
            opened = marks['tensor_members_decode_open']
            # The stage and Face timestamps are independently truncated to microseconds.
            if (min(result['data'], result['interests'], result['dataBytes'],
                    result['interestBytes'], int(consumer['receivedData']),
                    int(producer['receivedInterests'])) <= 0 or
                    opened > marks['complete'] - last + 1):
                raise ValueError('invalid EP gather wire or open window')
            begin, _, _, _, _, seal, encoded, core, published, finish = self._member.pop(
                (request_id, op))
            result.update(publishBeginUs=begin, sealBeginUs=seal, encodedUs=encoded,
                          coreBeginUs=core, publishedUs=published, publishEndUs=finish,
                          openUs=opened)
        else:
            split = self._seal[role].popleft()
            segments, seal, encode = split['segments'], split['seal'], split['encode']
            if segments <= 0 or not all(isfinite(x) and x >= 0 for x in (seal, encode)):
                raise ValueError('invalid EP sealing sample')
            result.update(sealMs=seal, encodeMs=encode)
        if prefill and not self.gather:
            # Counts include the manifest, pages and any retries. A manifest
            # transfer cannot be timed from the first ten member samples.
            if min(result['data'], result['interests'], int(consumer['receivedData'])) <= segments:
                raise ValueError('incomplete EP prefill wire counts')
            if (marks['tensor_segments_decode_decrypt'] + marks['tensor_reconstruct_validate'] >
                    marks['complete'] - marks['begin']):
                raise ValueError('EP prefill input phases exceed fetch window')
            result.update(segments=segments, manifestBuildMs=split['manifest_build'],
                          manifestSignMs=split['manifest_sign'],
                          manifestEncodeMs=split['manifest_encode'], corePrepareMs=split['prepare'],
                          packetCopyMs=split['packet_copy'], commitMs=split['commit'],
                          openUs=marks['tensor_segments_decode_decrypt'],
                          reconstructUs=marks['tensor_reconstruct_validate'])
            return result
        # The first dispatch discovers the phase through a manifest. Its
        # segment stamps alone cannot describe the complete exchange.
        span = _member_window(producer, consumer) if exact or self.gather else None
        if self.gather and core > (span['firstSendUs'] if span else last):
            raise ValueError('EP gather Data preceded publication')
        if span and not self.gather and segments != int(producer['data']):
            raise ValueError('EP seal and wire segment counts differ')
        result.update(span or dict(firstArrivalUs=None, lastArrivalUs=None,
                                   firstSendUs=None, lastSendUs=None))
        return result

    def rows(self):
        """Report each active prefill and decode exchange. Face windows can overlap."""
        for request in self.requests:
            rid = request['requestId']
            first = request['promptBlocks']
            times = request['timesUs']
            end = first + request['decodeBlocks']
            if self.gather and request['decodeBlocks'] != 40 * len(times):
                raise ValueError('incomplete EP gather decode')
            previous_dispatch = previous_reply = 0
            for i in range(end + 1):
                dispatch = self._direction(rid, 2 * i, first < i < end, i < first)
                reply = self._direction(rid, 2 * i + 1, first <= i < end, i < first)
                if dispatch['beginUs'] < previous_dispatch or reply['beginUs'] < previous_reply:
                    raise ValueError('out-of-order serial EP fetch')
                previous_dispatch, previous_reply = dispatch['completeUs'], reply['completeUs']
                if i == end:
                    self.terminal.append(dict(requestId=rid, exchange=i, dispatch=dispatch,
                                              reply=reply))
                    continue
                if self.gather:
                    row = dict(requestId=rid, phase=request['phase'], exchange=i)
                    if i < first:
                        layer, start, rows = self._blocks.pop((rid, 2 * i + 1))
                        row.update(layer=layer, start=start, rows=rows)
                    else:
                        token, layer = divmod(i - first, 40)
                        if bisect_left(times, reply['completeUs']) != token:
                            raise ValueError('EP gather outside token interval')
                        row.update(token=token + 1, layer=layer)
                elif i < first:
                    layer, start, rows, hot, cold = self._blocks.pop((rid, 2 * i))
                    if dispatch['completeUs'] > reply['lastDataUs']:
                        raise ValueError('noncausal EP prefill return')
                    row = dict(requestId=rid, phase=request['phase'], exchange=i, layer=layer,
                               start=start, rows=rows, hot=hot, cold=cold)
                else:
                    token = bisect_left(times, reply['completeUs'])
                    if token == len(times) or dispatch['completeUs'] > reply['lastDataUs']:
                        raise ValueError('EP decode outside token or return interval')
                    row = dict(requestId=rid, phase=request['phase'], token=token + 1, exchange=i)
                    if self.detailed:
                        backend, backend_end = self.backend.pop((rid, 2 * i))
                        earliest = dispatch['completeUs'] + backend
                        latest = reply['firstSendUs'] or reply['lastDataUs']
                        if (backend < 0 or earliest > latest or
                                (backend_end is not None and not earliest <= backend_end <= latest)):
                            raise ValueError('EP decode markers outside the exchange')
                        row.update(backendAndIpcUs=backend, backendEndUs=backend_end)
                for direction, data in [('dispatch', dispatch), ('return', reply)]:
                    row.update((direction + '_' + k, v) for k, v in data.items())
                yield row
        if (self._blocks or self._member or self.backend or self.fetch or self.packets or
                any(self._seal.values()) or any(self.publish.values())):
            raise ValueError('unmatched EP timing markers')


def _match_prompt_blocks(chunks, peer_blocks, batched, rounds, layers, boundaries, gather=False):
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
        limit = (tokens + 31) // 32
        if gather and blocks != limit:
            return []
        if blocks > limit or (not gather and cursor + blocks > len(peer_blocks)):
            return []
        previous = start - 1
        for block in range(blocks):
            # A zero-share gather exchanges routing IDs but runs no local kernel.
            if gather and (cursor == len(peer_blocks) or
                           peer_blocks[cursor][:2] != (layer, start + 32 * block)):
                continue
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
                     all_layers=True, target_layer=0, strict=True, prompt_boundaries=None, gather=False):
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
    for match in _PROMPT.finditer(main):
        layer, start, tokens, active, routes, blocks = map(int, match.groups())
        chunks.append((layer, start, tokens, active, routes, blocks))
        info = prompt.setdefault(layer, dict(tokens=0, rows=0, routes=0, blocks=0))
        prompt_ok &= (info['tokens'] % batched == start and 0 < tokens <= batched - start and
                      (gather or blocks <= active) and active <= tokens and active <= routes <= 8 * active)
        info['tokens'] += tokens
        info['rows'] += active
        info['routes'] += routes
        info['blocks'] += blocks
    for match in _PROMPT_PEER.finditer(remote):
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
                                      prompt_boundaries, gather)
        summary['promptBlocksByRound'] = counts
        if gather:
            for layer in expected:
                peer_prompt.setdefault(layer, dict(rows=0, hot=0, cold=0, blocks=0))
        prompt_ok &= bool(counts) and set(prompt) == set(peer_prompt) == expected
    summary['promptMatch'] = prompt_ok
    summary['promptBlocks'] = sum(item['blocks'] for item in peer_prompt.values())
    if gather:
        summary['promptBlocks'] = sum(item['blocks'] for item in prompt.values())
    summary['decodeBlocks'] = sum(item['blocks'] for item in coverage.values())
    summary['coverageMatch'] = (
        unique and prompt_ok and
        (not all_layers or summary["mixedBlocks"] > 0) and
        covered == expected and summary['decodeBlocks'] + summary['promptBlocks'] == completed and
        (not all_layers or set(routing) == expected) and
        all(layer in routing and routing[layer]['slots'] == outputs * 8 * rounds and
            (not gather or routing[layer]['blocks'] == outputs * rounds) and
            routing[layer]['blocks'] == coverage[layer]['blocks'] and
            routing[layer]['peer'] == coverage[layer]['hot'] + coverage[layer]['cold']
            for layer in expected))
    return summary
