"""Offline evidence reader: request identity and the ambiguous-request gate.

`Experiments/native_placement_evidence.py` is the only consumer of the native
placement receipts for T004, and nothing exercised it. These checks pin the two
behaviours a report depends on: request identity is taken from the receipt
markers in log order, and a report without exactly one identifiable request is
a FAIL for both boundaries instead of a silently empty PASS.
"""
import importlib.util
import pathlib
import unittest

MODULE_PATH = (pathlib.Path(__file__).resolve().parents[2]
               / 'Experiments' / 'native_placement_evidence.py')


def load_module():
    spec = importlib.util.spec_from_file_location('native_placement_evidence', MODULE_PATH)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class EvidenceFieldParsingTest(unittest.TestCase):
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
