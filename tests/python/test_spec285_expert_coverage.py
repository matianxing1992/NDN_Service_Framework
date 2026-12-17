"""Host-side reconciliation of the two Strata prefill logs."""

from pathlib import Path
import runpy
import unittest


ROOT = Path(__file__).resolve().parents[2]
coverage_receipt = runpy.run_path(str(ROOT / 'Experiments/qwen4-ep/expert_coverage.py'))[
    'coverage_receipt']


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


if __name__ == '__main__':
    unittest.main()
