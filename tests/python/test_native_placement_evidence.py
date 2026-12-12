"""Offline evidence reader: request identity and the ambiguous-request gate.

`Experiments/native_placement_evidence.py` is the only consumer of the native
placement receipts for T004, and nothing exercised it. These checks pin the two
behaviours a report depends on: request identity is taken from the receipt
markers in log order, and a report without exactly one identifiable request is
a FAIL for both boundaries instead of a silently empty PASS.
"""
import hashlib
import importlib.util
import math
import json
import pathlib
import unittest

MODULE_PATH = (pathlib.Path(__file__).resolve().parents[2]
               / 'Experiments' / 'native_placement_evidence.py')


def load_module():
    spec = importlib.util.spec_from_file_location('native_placement_evidence', MODULE_PATH)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class PlacementTrainingTest(unittest.TestCase):
    def test_cost_sample_binds_winner_workload_and_monotonic_interval(self):
        module = load_module()
        turn = dict(requestId='/r', inputTokens=16, tokenIds=[1, 2], planDigest='plan',
                    selectedRoles={'stage': {'provider': '/a'}})
        choice = dict(role_key='stage', provider='/a', backend='onnxruntime-cpu')
        decision = dict(snapshot_digest='s', score_mode='request-cost', status='SCORED',
                        truncated=False, candidate_digest='c', selected_assignments=[choice],
                        control_path_ms=1, prepare_ms=2, prefill_ms=3, decode_ms=4,
                        peer_rtt_max_ms=5, score_ms=11)
        snapshot = ('NDNSF_DI_NATIVE_PLACEMENT_OBSERVATION_SNAPSHOT requestId=/r '
                    'status=accepted snapshotDigest=s')
        timing = 'NDNSF_PHASE_TIMING requestId=/r phase='

        def sample():
            events = [snapshot, 'NDNSF_DI_NATIVE_PLACEMENT_DECISION requestId=/r decisionJson=' +
                      json.dumps(decision, separators=(',', ':')),
                      'NDNSF_DI_REQUEST_COST requestId=/r candidate=c status=SCORED tokens=2',
                      timing + 'planEnd steady_us=100', timing + 'planEnd steady_us=200',
                      timing + 'selectionCommitted steady_us=300',
                      timing + 'finalResponseProcessingEnd steady_us=12300']
            return module._cost_sample(module._EvidenceSnapshot('\n'.join(events)), turn, 'cal')

        row = sample()
        self.assertEqual(row['measured_ms'], 12)
        self.assertEqual(row['predicted_ms'], 11)
        self.assertEqual(tuple(row['features']), module.PLACEMENT_FEATURES)
        choice['provider'] = '/b'
        with self.assertRaisesRegex(ValueError, 'roles differ'):
            sample()
        choice['provider'] = '/a'
        turn['tokenIds'].pop()
        with self.assertRaisesRegex(ValueError, 'generation length'):
            sample()
        decision['snapshot_digest'] = 'other'
        with self.assertRaisesRegex(ValueError, 'incomplete analytical'):
            sample()

    def test_rank_uses_only_a_unique_exact_execution_in_the_reference_snapshot(self):
        module = load_module()
        role = dict(provider='/a', artifact='a', begin=0, end=12)
        turn = dict(selectedRoles={'r': role}, inputTokens=16, tokenIds=[1, 2],
                    requestId='r1', planDigest='sealed')
        row = dict(mapping={'r': dict(role, backend='onnxruntime-cpu')}, snapshot='s1',
                   candidate='c1', features=[16, 2, 1, 1, 2, 3, 4, 5, 0], predicted_ms=5)

        def match(*alternatives):
            return module._rank_sample(alternatives, turn, 's1', 6, 'cal', {'r': '/a'})

        for fixed in (None, {}, {'r': '/b'}, {'r': '/a', 'extra': '/b'}):
            with self.assertRaisesRegex(ValueError, 'differs from fixed'):
                module._rank_sample([row], turn, 's1', 6, 'cal', fixed)

        result = match(row)
        self.assertEqual(result['group'], ['s1', 'c1', 1])
        self.assertEqual(result['measured_ms'], 6)
        self.assertIsNone(match(dict(row, snapshot='s2')))
        for field, value in [('provider', '/b'), ('backend', 'cuda'), ('artifact', 'other'),
                             ('begin', 1), ('end', 14)]:
            other = dict(row['mapping']['r'], **{field: value})
            self.assertIsNone(match(dict(row, mapping={'r': other})))
        with self.assertRaises(ValueError):
            match(row, row)
        for features in ([], [17] + row['features'][1:], row['features'][:-1] + [1]):
            with self.assertRaisesRegex(ValueError, 'unmatched rank'):
                match(dict(row, features=features))

    def test_fit_uses_verified_training_pairs_only(self):
        module = load_module()
        calibration = b"calibration"
        rows = [dict(fold="train", group="snapshot-layout-depth", mapping=key,
                     calibration_digest="sha256:" + hashlib.sha256(calibration).hexdigest(),
                     features=dict(dict.fromkeys(module.PLACEMENT_FEATURES, 1), peer_rtt_ms=delay),
                     measured_ms=delay, predicted_ms=1, status="verified")
                for key, delay in [("a", 1), ("b", 3)]]

        def fit(mode):
            return module.fit_placement_weights(json.dumps(rows).encode(), mode, calibration)

        learned = fit("learned-cost")
        self.assertAlmostEqual(learned["intercept"], math.log(3) / 2)
        self.assertAlmostEqual(learned["features"][7]["weight"], math.log(3) / 3)
        self.assertAlmostEqual(fit("linear-rank")["features"][7]["weight"], 0.4)
        rows[0]["group"] = "other"
        with self.assertRaisesRegex(ValueError, "no aligned"):
            fit("linear-rank")
        rows[0]["fold"] = "held-out"
        with self.assertRaisesRegex(ValueError, "unverified"):
            fit("learned-cost")


class CalibrationTimingTest(unittest.TestCase):
    def test_assembly_stops_before_waiting_for_dependencies(self):
        module = load_module()
        marker = 'NDNSF_DI_PROVIDER_STAGE '
        text = '\n'.join(f'{marker}requestId=/r stage={name} steady_us={time}'
                         for name, time in [('ASSEMBLY_STARTED', 2000), ('RUNNER_READY', 3500),
                                            ('DEPENDENCY_FETCH', 505000)])

        def elapsed(log):
            return module._elapsed_ms(module._EvidenceSnapshot(log), marker, '/r', 'stage',
                                      'ASSEMBLY_STARTED', 'RUNNER_READY')

        self.assertEqual(elapsed(text), 1.5)
        with self.assertRaisesRegex(ValueError, 'ambiguous'):
            elapsed(text + '\n' + text)
        with self.assertRaisesRegex(ValueError, 'inverted'):
            elapsed(text.replace('3500', '1500'))

    def test_tensor_steps_are_counted_once(self):
        module = load_module()
        first = dict(startedSteadyNs=0, finishedSteadyNs=3000000, completed=True)
        last = dict(startedSteadyNs=9000000, finishedSteadyNs=10000000, completed=True)
        self.assertEqual(module._backend_ms(dict(lastBackendExecution=last)), 1)
        epoch = dict(stepBackendExecutions=[first, last], lastBackendExecution=last)
        self.assertEqual(module._backend_ms(epoch), 4)
        first['completed'] = False
        with self.assertRaisesRegex(ValueError, 'incomplete'):
            module._backend_ms(epoch)


class EvidenceFieldParsingTest(unittest.TestCase):
    def test_peer_rtt_has_a_direction_and_a_sample_identity(self):
        module = load_module()
        digest = 'sha256:' + 'a' * 64
        row = dict(reported_by='/a', src_provider='/a', dst_provider='/b')

        def read(**fields):
            rows = json.dumps([dict(row, **fields)], separators=(',', ':'))
            text = (
                'NDNSF_DI_NATIVE_PLACEMENT_PROBE_DISPATCH requestId=/r observer=/a '
                'invocation=NDNSF_Targeted rttCount=1 goodputEdgeCount=0 goodputEdges=[] '
                'rttPairs=[{"src_provider":"/a","dst_provider":"/b"}]\n'
                'NDNSF_DI_NATIVE_PLACEMENT_PROBE_RESPONSE requestId=/r observer=/a status=accepted\n'
                'NDNSF_DI_NATIVE_PLACEMENT_OBSERVATION_SNAPSHOT requestId=/r status=accepted '
                f'snapshotDigest={digest} ageMs=0 expiresInMs=20 activeProbeRttRows={rows} '
                'activeProbeGoodputRows=[]')
            return module.validate_native_probe_evidence(text, '/r')['activeProbeRttSamples']

        self.assertEqual(read(), [])  # Historical endpoint-only receipts.
        self.assertEqual(read(rtt_ms=3.5, sample_digest=digest), [('/a', '/b', 3.5, digest)])
        for changes in ({'rtt_ms': -1}, {'sample_digest': None}, {'reported_by': '/b'},
                        {'dst_provider': None}):
            with self.subTest(changes), self.assertRaisesRegex(RuntimeError, 'SPEC236_INVALID_PEER_RTT'):
                read(**dict({'rtt_ms': 3.5, 'sample_digest': digest}, **changes))

    def test_fields_split_on_whitespace_and_keep_manifest_json(self):
        module = load_module()
        line = ('NDNSF_DI_NATIVE_PLACEMENT_DECISION requestId=/req/1 attempt=2 '
                'score_mode=CONTROL_PLUS_DATA_FLOW manifestJson={"a":1}')
        fields = module._evidence_fields(line)
        self.assertEqual(fields['requestId'], '/req/1')
        self.assertEqual(fields['attempt'], '2')
        self.assertEqual(fields['manifestJson'], '{"a":1}')


class RequestIdentityTest(unittest.TestCase):
    def test_ids_follow_log_order_and_are_deduplicated(self):
        module = load_module()
        text = '\n'.join([
            'NDNSF_DI_NATIVE_PLACEMENT_DECISION requestId=/req/b',
            'noise requestId=/req/noise',
            'NDNSF_DI_NATIVE_PLACEMENT_PROBE_DISPATCH requestId=/req/a',
            'NDNSF_DI_NATIVE_PLACEMENT_CACHE_DISPATCH requestId=/req/b',
        ])
        self.assertEqual(module.native_placement_request_ids(text), ['/req/b', '/req/a'])

    def test_no_receipts_yields_no_identities(self):
        module = load_module()
        self.assertEqual(module.native_placement_request_ids('plain log line'), [])


class CandidateComparisonRowsTest(unittest.TestCase):
    def test_advice_preserves_local_and_selected_winner(self):
        text = ("NDNSF_DI_ADVICE requestId=/r localWinner=0 selected=1 status=ACCEPTED "
                "http=200 elapsedUs=42 choice=c12345678 usage=null version=v1 "
                "permutation=[1,0] digest=sha256:demo\n"
                "NDNSF_DI_PLAN_CANDIDATE_COMPARISON requestId=/r comparedWinner=1")
        module = load_module()
        row, = module.native_candidate_comparison_rows(text)
        self.assertEqual((row["localWinner"], row["comparedWinner"]), ("0", "1"))
        self.assertEqual(row["advice"]["permutation"], [1, 0])
        with self.assertRaisesRegex(ValueError, "final winner"):
            module.native_candidate_comparison_rows(text.replace("selected=1", "selected=0"))

    def test_rows_report_the_planner_comparison_fields(self):
        module = load_module()
        text = '\n'.join([
            'noise line',
            'NDNSF_DI_PLAN_CANDIDATE_COMPARISON requestId=/req/a candidates=2 '
            'evaluated=2 policyDeadlineReached=0 scoreAvailable=1 '
            'firstFeasible=0 comparedWinner=1 agree=0 scoredCandidatesJson='
            '[{"index":0,"candidate_digest":"sha256:a","score_mode":"network-only","score_ms":125.5},'
            '{"index":1,"candidate_digest":"sha256:b","score_mode":"network-only","score_ms":110.0}]',
            'NDNSF_DI_PLAN_CANDIDATE_COMPARISON requestId=/req/b candidates=1 '
            'firstFeasible=0 comparedWinner=0 agree=1',
        ])
        rows = module.native_candidate_comparison_rows(text)
        self.assertEqual([row['requestId'] for row in rows], ['/req/a', '/req/b'])
        self.assertEqual(rows[0]['comparedWinner'], '1')
        self.assertEqual(rows[0]['evaluated'], '2')
        self.assertEqual(rows[0]['policyDeadlineReached'], '0')
        self.assertEqual(rows[0]['scoreAvailable'], '1')
        self.assertEqual(rows[0]['agree'], '0')
        self.assertEqual(rows[0]['scoredCandidates'], [
            {'index': 0, 'candidate_digest': 'sha256:a', 'score_mode': 'network-only', 'score_ms': 125.5},
            {'index': 1, 'candidate_digest': 'sha256:b', 'score_mode': 'network-only', 'score_ms': 110.0},
        ])
        self.assertEqual(rows[1]['evaluated'], '')
        self.assertEqual(rows[1]['agree'], '1')
        self.assertNotIn('scoredCandidates', rows[1])

    def test_no_receipt_means_no_rows(self):
        module = load_module()
        self.assertEqual(module.native_candidate_comparison_rows('plain log'), [])

    def test_a_row_without_a_request_id_is_dropped(self):
        module = load_module()
        text = 'NDNSF_DI_PLAN_CANDIDATE_COMPARISON candidates=2 firstFeasible=0'
        self.assertEqual(module.native_candidate_comparison_rows(text), [])


class AmbiguousRequestGateTest(unittest.TestCase):
    def test_two_requests_without_a_selection_fail_both_boundaries(self):
        module = load_module()
        user_text = '\n'.join([
            'NDNSF_DI_NATIVE_PLACEMENT_DECISION requestId=/req/a',
            'NDNSF_DI_NATIVE_PLACEMENT_DECISION requestId=/req/b',
        ])
        report = module.collect_native_placement_evidence(
            user_text, '', ['/Stage/0'], expected_manifest_digest='sha256:' + '0' * 64)
        self.assertEqual(report['status'], 'FAIL')
        for boundary in ('probe', 'placement'):
            self.assertEqual(report['boundaries'][boundary]['status'], 'FAIL')
            self.assertEqual(report['boundaries'][boundary]['reason'],
                             'SPEC196_NATIVE_REQUEST_ID_AMBIGUOUS')

    def test_explicit_request_must_appear_in_the_evidence(self):
        module = load_module()
        user_text = 'NDNSF_DI_NATIVE_PLACEMENT_DECISION requestId=/req/a'
        report = module.collect_native_placement_evidence(
            user_text, '', ['/Stage/0'], expected_manifest_digest='sha256:' + '0' * 64,
            request_id='/req/missing')
        self.assertEqual(report['status'], 'FAIL')


if __name__ == '__main__':
    unittest.main()
