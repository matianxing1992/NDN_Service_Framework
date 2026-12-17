"""Host-side reconciliation of the Strata routing and EP decode logs."""

from pathlib import Path
import runpy
import unittest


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


class DecodeTimingTest(unittest.TestCase):
    def sample(self, *, wrong_name=False, wrong_count=False, extra_seal=False, retry=False,
               overlap=False):
        # One first decode, one fixed-size dispatch, then the terminal echo.
        timing = coverage['DecodeTiming']([dict(requestId='r', phase='warm', promptBlocks=0,
                                                decodeBlocks=2, timesUs=[90, 190])])
        for op in range(6):
            reply = op % 2
            producer, consumer = ('remote', 'main') if reply else ('main', 'remote')
            kind = 'EXPERT_RETURN' if reply else 'EXPERT_DISPATCH'
            key = f'/8={producer}/8=OP/8={kind}/8=INDEX/8={op}'
            name = key + '/8=RANK/8=0'
            t = 50 * op - (70 if overlap and op == 2 else 0)
            for stage, stamp in [('begin', t + 1), ('complete', t + 40)]:
                timing.observe(consumer, f'stage=DEPENDENCY_FETCH status={stage} requestId=r '
                               f'operationIndex={op} plannedName={name} steady_us={stamp}')
            segments = 2 if op == 3 and wrong_count else 1
            seal = f'NDNSF_DI_SEAL_SPLIT_MS segments={segments} seal=0.1 encode=0.01'
            if reply and op < 4:
                # stdout can be appended to the logger's last field.
                seal = (f'phase=expert_backend_decode requestId=r duration_us=5 '
                        f'steady_us={t + 2}' + seal)
            timing.observe(producer, seal)
            if wrong_name and op == 3:
                name += '/8=changed'
            timing.observe(producer, f'direction=publish-exact-ndn producer={producer} '
                           f'session=r planned_name={name}')
            for role in (producer, consumer):
                sent = role == producer
                timing.record_wire(role, dict(
                    name=key, data=int(sent), receivedData=int(not sent), dataBytes=80,
                    interests=2 if retry and op == 3 else int(not sent), interestBytes=10,
                    receivedInterests=int(sent), firstInterestUs=t + 5, lastDataUs=t + 30,
                    segmentInterestUs=str(t + (8 if sent else 5)),
                    segmentDataUs=str(t + (20 if sent else 30))))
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
        self.assertIsNone(self.sample(retry=True)[1]['return_firstSendUs'])

    def test_bad_joins(self):
        for defect in ('wrong_name', 'wrong_count', 'extra_seal', 'overlap'):
            with self.subTest(defect=defect), self.assertRaises(ValueError):
                self.sample(**{defect: True})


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
