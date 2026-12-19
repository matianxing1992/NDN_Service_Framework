"""Host-side reconciliation of the Strata routing and EP exchange logs."""

import csv
from pathlib import Path
import runpy
import sys
import tempfile
import unittest
from unittest.mock import patch


ROOT = Path(__file__).resolve().parents[2]
coverage = runpy.run_path(str(ROOT / 'Experiments/qwen4-ep/expert_coverage.py'))
coverage_receipt = coverage['coverage_receipt']
_member_window = coverage['_member_window']


def records(rounds):
    # The middle 32-token block is entirely local. The last block has just one token.
    main = []
    peer = []
    for _ in range(rounds):
        for layer in range(40):
            main.append(f'NDNSF_EP_PROMPT layer={layer} start=0 tokens=65 '
                        'peerRows=5 peerRoutes=11 peerBlocks=2')
            peer.append(f'NDNSF_EP_PROMPT_PEER layer={layer} start=0 rows=4 hot=5 cold=3')
            peer.append(f'NDNSF_EP_PROMPT_PEER layer={layer} start=64 rows=1 hot=1 cold=2')
    for layer in range(40):
        main.append(f'NDNSF_EP_ROUTING layer={layer} blocks={rounds} '
                    f'slots={8 * rounds} peer={2 * rounds}')
        peer.append(f'NDNSF_EP_COVERAGE layer={layer} blocks={rounds} hot={rounds} '
                    f'cold={rounds} mixed={rounds} cpu=0')
    return main, peer


def check(main, peer, rounds=1, boundaries=None):
    return coverage_receipt('\n'.join(main), '\n'.join(peer), 120 * rounds,
                            inputs=66, outputs=1, rounds=rounds, prompt_boundaries=boundaries)


class ExpertCoverageTest(unittest.TestCase):
    def test_compacted_rows_and_empty_blocks(self):
        for rounds in (1, 2):
            result = check(*records(rounds), rounds)
            self.assertTrue(result['coverageMatch'])
            self.assertEqual(result['promptBlocksByRound'], [80] * rounds)

    def test_duplicate_unaligned_and_reordered_blocks(self):
        main, peer = records(1)
        for start in (0, 33):
            with self.subTest(start=start):
                bad = peer.copy()
                bad[1] = bad[1].replace('start=64', f'start={start}')
                self.assertFalse(check(main, bad)['promptMatch'])
        for i in (1, 2):
            with self.subTest(swap=i):
                bad = peer.copy()
                bad[0], bad[i] = bad[i], bad[0]
                self.assertFalse(check(main, bad)['coverageMatch'])

    def test_partial_block_and_route_bounds_with_unchanged_totals(self):
        main, peer = records(1)
        bad = peer.copy()
        bad[0] = bad[0].replace('rows=4', 'rows=3')
        bad[1] = bad[1].replace('rows=1', 'rows=2')
        self.assertFalse(check(main, bad)['promptMatch'])
        bad[0] = peer[0].replace('hot=5 cold=3', 'hot=1 cold=1')
        bad[1] = peer[1].replace('hot=1 cold=2', 'hot=7 cold=2')
        self.assertFalse(check(main, bad)['promptMatch'])

    def test_chunks_and_rounds_cannot_compensate_each_other(self):
        main, peer = records(2)
        bad = peer.copy()
        bad[0] = bad[0].replace('hot=5', 'hot=6')
        bad[80] = bad[80].replace('hot=5', 'hot=4')
        self.assertFalse(check(main, bad, 2)['promptMatch'])
        main[0], main[1] = main[1], main[0]
        peer[:4] = peer[2:4] + peer[:2]
        self.assertFalse(check(main, peer, 2)['promptMatch'])

    def test_role_completion_must_follow_the_last_record_of_each_round(self):
        main, peer = records(2)
        self.assertTrue(check(main, peer, 2, [(40, 80), (80, 160)])['coverageMatch'])
        for end in [(39, 80), (40, 81)]:
            with self.subTest(end=end):
                self.assertFalse(check(main, peer, 2, [end, (80, 160)])['promptMatch'])

    def test_compensating_routes_across_chunks_of_one_prompt(self):
        main, peer = records(1)
        chunks = []
        blocks = []
        for start, tokens, rows, routes, hot in [(0, 33, 4, 8, 5), (33, 32, 1, 3, 0)]:
            for layer in range(40):
                chunks.append(f'NDNSF_EP_PROMPT layer={layer} start={start} tokens={tokens} '
                              f'peerRows={rows} peerRoutes={routes} peerBlocks=1')
                blocks.append(f'NDNSF_EP_PROMPT_PEER layer={layer} start={start} '
                              f'rows={rows} hot={hot} cold=3')
        main[:40] = chunks
        peer[:80] = blocks
        self.assertTrue(check(main, peer)['coverageMatch'])
        peer[0] = peer[0].replace('hot=5', 'hot=4')
        peer[40] = peer[40].replace('hot=0', 'hot=1')
        self.assertFalse(check(main, peer)['promptMatch'])


def wire_sample(key, t, sent, packets, retry):
    # One Interest is lost before reaching the Producer in the retry case.
    interests = 0 if sent else packets + int(retry)
    return dict(name=key, data=packets * sent, dataBytes=80 * packets * sent,
                receivedData=packets * (not sent), receivedDataBytes=80 * packets * (not sent),
                interests=interests, interestBytes=10 * interests,
                receivedInterests=packets * sent, receivedInterestBytes=10 * packets * sent,
                firstInterestUs=t + 5, lastDataUs=t + 30,
                segmentInterestUs=str(t + (8 if sent else 5)),
                segmentDataUs=str(t + (20 if sent else 30)))


class ExchangeTimingTest(unittest.TestCase):
    def sample(self, *, wrong_name=False, wrong_count=False, extra_seal=False, retry=False,
               overlap=False, prefill=False, defect=None):
        # Optional prompt block, first decode, fixed dispatch, terminal echo.
        offset = 100 if prefill else 0
        request = dict(requestId='r', phase='warm', promptBlocks=int(prefill),
                       decodeBlocks=2, timesUs=[offset + 90, offset + 190])
        timing = coverage['ExchangeTiming']([request])
        for op in range(6 + 2 * int(prefill)):
            block = prefill and op < 2
            reply = op % 2
            producer, consumer = ('remote', 'main') if reply else ('main', 'remote')
            kind = 'EXPERT_RETURN' if reply else 'EXPERT_DISPATCH'
            key = f'/8={producer}/8=OP/8={kind}/8=INDEX/8={op}'
            name = key + '/8=RANK/8=0'
            t = 50 * op - (70 if overlap and op == 2 else 0)
            for stage, stamp in [('begin', t + 1), ('complete', t + 40)]:
                if block and stage == 'complete':
                    rid = 'other' if defect == 'wrong_session' else 'r'
                    duration = 35 if defect == 'overrun' else op + 2
                    for phase in ('tensor_segments_decode_decrypt', 'tensor_reconstruct_validate'):
                        timing.observe(consumer, f'phase={phase} requestId={rid} '
                                       f'duration_us={duration} role={consumer}')
                line = (f'stage=DEPENDENCY_FETCH status={stage} requestId=r '
                        f'steady_us={stamp} plannedName={name} operationIndex={op} microbatch=0')
                if block:
                    trace = f'EP_ROOT_WIRE kind=dataSent steady_us={stamp + 1} name=/other'
                    line = trace + line if stage == 'begin' else line + trace
                timing.observe(consumer, line)
            if block and not reply and defect != 'missing_block':
                peer = 'NDNSF_EP_PROMPT_PEER layer=3 start=64 rows=2 hot=5 cold=1'
                timing.observe('remote', peer)
                if defect == 'extra_block':
                    timing.observe('remote', peer)
            segments = (2 + op) if block else (2 if op == 3 and wrong_count else 1)
            seal = f'NDNSF_DI_SEAL_SPLIT_MS segments={segments} seal=0.1 encode=0.01'
            if reply and not block and op < 4 + 2 * int(prefill):
                # stdout can be appended to the logger's last field.
                seal = (f'phase=expert_backend_decode requestId=r duration_us=5 '
                        f'steady_us={t + 2}' + seal)
            timing.observe(producer, seal)
            if block:
                core = (f'NDNSF_CORE_PUBLISH_SPLIT_MS prepare={op + 1} '
                        'packet_copy=0.02 commit=0.03')
                if defect != 'missing_core':
                    timing.observe(producer, core)
                if defect == 'duplicate_core':
                    timing.observe(producer, core)
                timing.observe(producer, 'NDNSF_DI_PUBLISH_SPLIT_MS manifest_build=0.1 '
                               'manifest_sign=0.01 manifest_encode=0.04')
            if wrong_name and op == 3:
                name += '/8=changed'
            timing.observe(producer, f'direction=publish-exact-ndn producer={producer} '
                           f'session=r planned_name={name}')
            for role in (producer, consumer):
                sent = role == producer
                packets = segments + int(defect != 'no_root') if block else 1
                record = wire_sample(key, t, sent, packets, retry and op == 3)
                if defect == 'wrong_direction' and sent and op == 1:
                    record['receivedDataBytes'] = 80
                timing.record_wire(role, record)
        if extra_seal:
            timing.observe('main', seal)
        return list(timing.rows())

    def test_token_boundary_and_first_dispatch(self):
        first, second = self.sample()
        self.assertEqual([first['token'], second['token']], [1, 2])
        self.assertIsNone(first['dispatch_firstSendUs'])
        self.assertEqual(second['dispatch_firstSendUs'], 120)
        self.assertEqual(second['backendEndUs'], 152)
        self.assertEqual(second['return_faceUs'], 25)
        self.assertEqual(second['return_firstSendUs'], 170)
        retry = self.sample(retry=True)[1]
        self.assertIsNone(retry['return_firstSendUs'])
        self.assertEqual((retry['return_interestBytes'], retry['return_receivedInterestBytes']),
                         (20, 10))
        self.assertEqual((retry['return_receivedInterests'], retry['return_receivedData']), (1, 1))
        self.assertEqual((retry['return_waitUs'], retry['return_receivedDataBytes']), (39, 80))

    def test_detailed_rejects_wrong_direction_bytes(self):
        with self.assertRaisesRegex(ValueError, 'invalid EP operation traffic'):
            self.sample(defect='wrong_direction')

    def test_bad_joins(self):
        for defect in ('wrong_name', 'wrong_count', 'extra_seal', 'overlap'):
            with self.subTest(defect=defect), self.assertRaises(ValueError):
                self.sample(**{defect: True})

    def test_prefill_and_decode_are_separate(self):
        block, first, second = self.sample(prefill=True)
        self.assertEqual((block['layer'], block['start'], block['rows'], block['hot'],
                          block['cold']), (3, 64, 2, 5, 1))
        self.assertEqual((block['dispatch_segments'], block['return_segments']), (2, 3))
        self.assertEqual((block['dispatch_data'], block['return_data']), (3, 4))
        self.assertEqual((block['dispatch_receivedDataBytes'], block['return_receivedDataBytes']),
                         (240, 320))
        self.assertEqual((block['dispatch_corePrepareMs'], block['return_corePrepareMs']), (1, 2))
        self.assertEqual((block['dispatch_openUs'], block['return_reconstructUs']), (2, 3))
        self.assertEqual((block['dispatch_beginUs'], block['dispatch_completeUs']), (1, 40))
        self.assertEqual((block['return_beginUs'], block['return_completeUs']), (51, 90))
        self.assertNotIn('token', block)
        self.assertNotIn('return_firstSendUs', block)
        self.assertEqual([first['token'], second['token']], [1, 2])
        self.assertIsNone(first['dispatch_firstSendUs'])
        self.assertEqual(second['dispatch_firstSendUs'], 220)

    def test_invalid_prefill_measurements(self):
        for defect in ('wrong_session', 'missing_block', 'extra_block', 'no_root',
                       'missing_core', 'duplicate_core', 'overrun'):
            with self.subTest(defect=defect), self.assertRaises((ValueError, KeyError)):
                self.sample(prefill=True, defect=defect)


class GatherTimingTest(unittest.TestCase):
    def sample(self, *, retry=False, defect=None):
        request = dict(requestId='r', phase='warm', promptBlocks=1,
                       decodeBlocks=40, timesUs=[4000 if defect == 'token_clock' else 4100])
        timing = coverage['ExchangeTiming']([request], gather=True)
        for i in range(42):
            t = 100 * i + 10
            for op in (2 * i, 2 * i + 1):
                reply = op % 2
                producer, consumer = ('remote', 'main') if reply else ('main', 'remote')
                kind = 'EXPERT_RETURN' if reply else 'EXPERT_DISPATCH'
                key = f'/8={producer}/8=OP/8={kind}/8=INDEX/8={op}'
                name = key + '/8=RANK/8=0'
                for stage, stamp in [('begin', t + 1), ('complete', t + 40)]:
                    timing.observe(consumer, f'stage=DEPENDENCY_FETCH status={stage} '
                                   f'requestId=r steady_us={stamp} plannedName={name} '
                                   f'operationIndex={op} microbatch=0')
                    if stage == 'begin':
                        opened = 50 if defect == 'open_overrun' else 2
                        timing.observe(consumer, f'phase=tensor_members_decode_open '
                                       f'requestId=r duration_us={opened} role={consumer}')
                if i == 0 and reply and defect != 'missing_chunk':
                    timing.observe('main', 'NDNSF_EP_PROMPT layer=0 start=0 tokens=32 '
                                   'peerRows=32 peerRoutes=128 peerBlocks=1')
                pub_role = consumer if defect == 'wrong_direction' else producer
                p = t + {'late_clock': 50, 'late_core': 15}.get(defect, 0)
                clock = (f'NDNSF_DI_MEMBER_PUBLISH_US requestId=r role={pub_role} op={op} '
                         f'begin={p + 1} reference={p + 2} checked={p + 3} chunks={p + 4} '
                         f'reserved={p + 5} seal={p + 6} encoded={p + 7} core={p + 8} '
                         f'published={p + 9} finish={p + 10}')
                if defect != 'missing_clock' or op != 83:
                    timing.observe(producer, clock)
                if defect == 'duplicate_clock':
                    timing.observe(producer, clock)
                timing.observe(producer, f'direction=publish-exact-ndn producer={producer} '
                               f'session=r planned_name={name}')
                for role in (producer, consumer):
                    sent = role == producer
                    timing.record_wire(role, wire_sample(key, t, sent, 1, retry and op == 3))
        return list(timing.rows())

    def test_gather_rows_and_windows(self):
        rows = self.sample()
        self.assertEqual(len(rows), 41)
        block = rows[0]
        self.assertNotIn('token', block)
        self.assertEqual((block['layer'], block['start'], block['rows']), (0, 0, 32))
        self.assertEqual([(row['token'], row['layer']) for row in rows[1:]],
                         [(1, layer) for layer in range(40)])
        self.assertEqual(block['dispatch_firstSendUs'], 30)
        self.assertEqual(block['return_openUs'], 2)
        self.assertEqual((block['dispatch_waitUs'], block['dispatch_receivedDataBytes']), (39, 80))
        self.assertEqual(rows[-1]['return_receivedInterestBytes'], 10)
        self.assertIsNone(self.sample(retry=True)[1]['return_firstSendUs'])

    def test_invalid_gather_timings(self):
        for defect in ('missing_clock', 'wrong_direction', 'open_overrun', 'token_clock',
                       'missing_chunk', 'duplicate_clock', 'late_clock', 'late_core'):
            with self.subTest(defect=defect), self.assertRaises((ValueError, KeyError)):
                self.sample(defect=defect)


class FaceAccountingTest(unittest.TestCase):
    def exercise(self, defect=None):
        runner = ROOT / 'Experiments/qwen4-ep/run-expert-stream.py'
        with patch.object(sys, 'path', [str(runner.parent), *sys.path]):
            reconcile = runpy.run_path(str(runner))['exchange_wire_receipt']
        requests = []
        logs = dict(main=[], remote=[])
        for seq, phase in enumerate(['cold', 'warm']):
            rid = f'/ep/{seq}'
            requests.append(dict(requestId=rid, phase=phase, promptBlocks=0, decodeBlocks=1,
                                 timesUs=[seq * 1000 + 190]))
            for op in range(4):  # Dispatch, return and the terminal pair.
                start = seq * 1000 + op * 100 + 1
                producer, consumer = ('main', 'remote') if not op % 2 else ('remote', 'main')
                kind = 'EXPERT_DISPATCH' if not op % 2 else 'EXPERT_RETURN'
                key = f'/8={producer}/8={seq}/8=OP/8={kind}/8=INDEX/8={op}'
                for stage, stamp in [('begin', start), ('complete', start + 50)]:
                    logs[consumer].append(f'stage=DEPENDENCY_FETCH status={stage} requestId={rid} '
                                          f'steady_us={stamp} plannedName={key}/8=RANK/8=0 '
                                          f'operationIndex={op}')
                for role in (producer, consumer):
                    sent = int(role == producer)
                    received = 1 - sent
                    fault = defect if seq and op == 3 and received else None
                    if fault == 'missing':
                        continue
                    if fault == 'wrong_request':
                        key = key.replace('/8=1/', '/8=0/')
                    if fault == 'wrong_direction':
                        sent, received = received, sent
                    first = start + (-1 if fault == 'clock' else 3)
                    logs[role].append(
                        f'EP_EXCHANGE_WIRE name={key} interests={2 * received} '
                        f'interestBytes={120 * received} data={sent} dataBytes={450 * sent} '
                        f'receivedInterests={2 * sent} receivedInterestBytes={120 * sent} '
                        f'receivedData={received} receivedDataBytes={450 * received} '
                        f'firstInterestUs={first * received} lastDataUs={(start + 37) * received}')
        if defect == 'limit':
            logs['remote'].append('EP_EXCHANGE_WIRE_LIMIT reached')
        traffic = dict(interests=8, interestBytes=480, data=4, dataBytes=1800)
        if defect == 'totals':
            traffic['dataBytes'] += 1
        receipt = dict(requests=requests, timing=False, traffic=dict.fromkeys(logs, traffic))
        with tempfile.TemporaryDirectory() as work:
            output = Path(work)
            for name, lines in logs.items():
                (output / (name + '.log')).write_text('\n'.join(lines))
            totals = reconcile(output, receipt)
            with (output / 'decode-exchanges.csv').open() as stream:
                rows = list(csv.DictReader(stream))
        return totals, rows, receipt['terminalWire']

    def test_count_retries_and_keep_requests_separate_without_detailed_timing(self):
        totals, rows, terminal = self.exercise()
        self.assertEqual(totals['remote']['exchangeRecords'], 8)
        self.assertEqual([row['phase'] for row in rows], ['cold', 'warm'])
        self.assertEqual([row['requestId'] for row in terminal], ['/ep/0', '/ep/1'])
        self.assertEqual(terminal[1]['reply']['dataBytes'], 450)
        self.assertEqual(rows[1]['return_interests'], '2')
        self.assertEqual(rows[0]['dispatch_faceUs'], '34')
        self.assertEqual(rows[0]['dispatch_waitUs'], '50')

    def test_incomplete_observation_rejected(self):
        for fault in ('missing', 'totals', 'limit', 'wrong_request', 'wrong_direction', 'clock'):
            with self.subTest(fault=fault), self.assertRaises((KeyError, ValueError)):
                self.exercise(fault)


class MemberWindowTest(unittest.TestCase):
    def test_member_window_and_invalid_exchanges(self):
        def valid():
            producer = {
                'data': '2', 'receivedInterests': '2',
                'segmentInterestUs': '17,12,0,0,0,0,0,0,0,0',
                'segmentDataUs': '20,18,0,0,0,0,0,0,0,0',
            }
            consumer = {
                'interests': '2', 'receivedData': '2',
                'firstInterestUs': '10', 'lastDataUs': '23',
                'segmentInterestUs': '15,10,0,0,0,0,0,0,0,0',
                'segmentDataUs': '23,22,0,0,0,0,0,0,0,0',
            }
            return producer, consumer

        self.assertEqual(_member_window(*valid()),
                         dict(firstArrivalUs=12, lastArrivalUs=17, firstSendUs=18, lastSendUs=20))
        cases = [
            ({'receivedInterests': '3'}, {'interests': '3'}),
            ({'segmentDataUs': '20,0,0,0,0,0,0,0,0,0'}, {}),
            ({'segmentDataUs': '20,18,5,0,0,0,0,0,0,0'}, {}),
            ({}, {'firstInterestUs': '15'}),
            ({}, {'lastDataUs': '22'}),
            ({'segmentInterestUs': '17,9,0,0,0,0,0,0,0,0'}, {}),
            ({'segmentDataUs': '16,18,0,0,0,0,0,0,0,0'}, {}),
            ({'segmentDataUs': '24,18,0,0,0,0,0,0,0,0'}, {}),
        ]
        for producer_edit, consumer_edit in cases:
            producer, consumer = valid()
            producer.update(producer_edit)
            consumer.update(consumer_edit)
            with self.subTest(producer=producer_edit, consumer=consumer_edit):
                self.assertIsNone(_member_window(producer, consumer))


if __name__ == '__main__':
    unittest.main()
