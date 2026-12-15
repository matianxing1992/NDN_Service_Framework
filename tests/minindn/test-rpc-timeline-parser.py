#!/usr/bin/env python3
"""Regression tests for the current NDNSF RPC timeline parser.

The parser lives in a MiniNDN experiment that imports Mininet at module load.
These tests extract only its function definitions with AST so they run on the
plain host Python without MiniNDN.
"""

import ast
import csv
import json
import re
import statistics
import tempfile
import unittest
from collections import Counter, defaultdict
from pathlib import Path


PERF = Path(__file__).resolve().parents[2] / "Experiments" / "NDNSF_NewAPI_Minindn_Perf.py"


def load_parser():
    tree = ast.parse(PERF.read_text())
    names = {
        "parse_key_values", "percentile", "parse_loaded_rtt",
        "current_trace_markers", "logs_contain_marker",
        "collect_current_telemetry_events", "current_event_steady_us", "current_event_attempt",
        "group_current_rows_by_attempt", "current_first_steady", "current_interval",
        "current_interval_specs", "collect_current_post_ack_pipeline",
        "collect_legacy_post_ack_pipeline", "collect_post_ack_pipeline",
    }
    functions = [node for node in tree.body
                 if isinstance(node, ast.FunctionDef) and node.name in names]
    constants = [node for node in tree.body
                 if isinstance(node, ast.Assign)
                 and any(isinstance(target, ast.Name) and target.id == "CONNECTIVITY_PREFIX"
                         for target in node.targets)]
    module = ast.Module(body=constants + functions, type_ignores=[])
    ast.fix_missing_locations(module)
    namespace = {
        "Counter": Counter,
        "defaultdict": defaultdict,
        "csv": csv,
        "json": json,
        "re": re,
        "statistics": statistics,
    }
    exec(compile(module, str(PERF), "exec"), namespace)
    return namespace


PARSER = load_parser()


def control(marker, role, event, steady_us, request_id, **fields):
    parts = [
        "{} role={} event={} steady_us={} timestamp_us={} requestId={}".format(
            marker, role, event, steady_us, steady_us, request_id)
    ]
    parts.extend("{}={}".format(key, value) for key, value in fields.items())
    return "2026-01-01 00:00:00.000 INFO " + " ".join(parts)


class RpcTimelineParserTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.output = Path(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def write_log(self, name, lines):
        (self.output / name).write_text("\n".join(lines) + "\n")

    def collect(self, cohort=None):
        return PARSER["collect_post_ack_pipeline"](self.output, cohort)

    def rows(self, result):
        with open(result["csv"], newline="") as f:
            return list(csv.DictReader(f))

    def parse_rtt(self, lines, start=100, end=200):
        self.write_log("rtt.log", lines)
        return PARSER["parse_loaded_rtt"](self.output / "rtt.log", start, end)

    def test_loaded_rtt_clips_half_open_window(self):
        reply = "content from /connectivity/providerA: seq={} time={} ms"
        result = self.parse_rtt(["10 PING /connectivity/providerA",
                                 "99 " + reply.format(1, 100),
                                 "100 " + reply.format(2, 1.5),
                                 "150 ", "160 " + reply.format(3, 2),
                                 "199 " + reply.format(4, 4),
                                 "200 " + reply.format(5, 99),
                                 "300 --- /connectivity/providerA ping statistics ---"])
        self.assertEqual(result, {"samples": 3, "mean_ms": 2.5,
                                  "p50_ms": 2, "p95_ms": 4, "p99_ms": 4})
        with self.assertRaisesRegex(RuntimeError, "no ndnping replies"):
            self.parse_rtt(["99 " + reply.format(1, 1), "200 " + reply.format(2, 2)])

    def test_loaded_rtt_rejects_bad_reply_or_window(self):
        good = "150 content from /connectivity/providerA: seq=1 time=8.6 ms"
        other = "160 content from /connectivity/providerA: seq=2 time={} ms"
        for line in [good, "160 ndnping failed", "160 PING /connectivity/providerA",
                     "160 timeout", other.format(0), other.format(-1), other.format("inf"),
                     other.format("nan"), other.format("timeout"), other.format(1)[:-3],
                     other.format(1).replace("providerA", "providerB"),
                     good.replace("150 ", "abc "), good.replace("150 ", "150")]:
            with self.subTest(line=line), self.assertRaises(ValueError):
                self.parse_rtt([good, line])
        for start, end in [(None, 200), (100, None), (100.0, 200), (200, 100), (-1, 200), (0, 200)]:
            with self.subTest(start=start, end=end), self.assertRaisesRegex(ValueError, "window"):
                self.parse_rtt([good], start, end)

    def test_modern_positive_schema_intervals_and_publish_separation(self):
        user = [
            control("NDNSF_CONTROL_TIMING", "user", "QUEUED_LOCAL", 1000, "/r/1"),
            control("NDNSF_CONTROL_TIMING", "user", "ADMITTED", 1100, "/r/1"),
            control("NDNSF_CONTROL_TIMING", "user", "REQUEST_PUBLISHED", 1200, "/r/1",
                    messageType="REQUEST"),
            control("NDNSF_CONTROL_TIMING", "user", "ACK_OBSERVED", 1300, "/r/1"),
            control("NDNSF_CONTROL_TIMING", "user", "ACK_MATCHED", 1400, "/r/1"),
            control("NDNSF_CONTROL_TIMING", "user", "PROVIDER_SELECTED", 1500, "/r/1"),
            control("NDNSF_CONTROL_TIMING", "user", "SELECTION_PUBLISHED", 1600, "/r/1",
                    messageType="SELECTION"),
            control("NDNSF_CONTROL_TIMING", "user", "RESPONSE_OBSERVED", 1700, "/r/1"),
            control("NDNSF_CONTROL_TIMING", "user", "RESPONSE_DECRYPTED", 1800, "/r/1"),
            control("NDNSF_CONTROL_TIMING", "user", "CALLBACK_FIRED", 1900, "/r/1"),
            control("NDNSF_CONTROL_TIMING", "user", "COMPLETED", 2000, "/r/1"),
            control("NDNSF_CONTROL_TIMING", "user", "SVS_PUBLISH_BEGIN", 1150, "/r/1",
                    messageType="REQUEST"),
            control("NDNSF_CONTROL_TIMING", "user", "SVS_PUBLISH_DONE", 1250, "/r/1",
                    messageType="REQUEST"),
            control("NDNSF_CONTROL_TIMING", "user", "SVS_PUBLISH_BEGIN", 1550, "/r/1",
                    messageType="SELECTION"),
            control("NDNSF_CONTROL_TIMING", "user", "SVS_PUBLISH_DONE", 1650, "/r/1",
                    messageType="SELECTION"),
            control("NDNSF_CONTROL_TIMING", "user", "SVS_PUBLISH_BEGIN", 1450, "/r/1",
                    messageType="REQUEST"),
            control("NDNSF_CONTROL_TIMING", "user", "SVS_PUBLISH_DONE", 1550, "/r/1",
                    messageType="REQUEST"),
            control("NDNSF_CONTROL_TIMING", "user", "QUEUED_LOCAL", 5000, "/r/2"),
            "2026-01-01 00:00:00.000 DEBUG NDNSF_PHASE_TIMING component=user "
            "phase=submit steady_us=900 timestamp_us=900 requestId=/r/1 attempt=request",
        ]
        provider = [
            control("NDNSF_CONTROL_TIMING", "provider", "REQUEST_RECEIVED", 900, "/r/1"),
            control("NDNSF_CONTROL_TIMING", "provider", "ACK_PUBLISHED", 950, "/r/1"),
            control("NDNSF_CONTROL_TIMING", "provider", "SELECTION_RECEIVED", 1500, "/r/1"),
            control("NDNSF_CONTROL_TIMING", "provider", "SCOPED_INPUT_ACQUIRE_BEGIN", 1600,
                    "/r/1", attempt=1),
            control("NDNSF_CONTROL_TIMING", "provider", "SCOPED_INPUT_READY", 1700,
                    "/r/1", attempt=1),
            control("NDNSF_CONTROL_TIMING", "provider", "SCOPED_INPUT_DISPATCH_ENTER", 1800,
                    "/r/1", attempt=1),
            control("NDNSF_CONTROL_TIMING", "provider", "EXECUTION_DONE", 1950,
                    "/r/1", attempt=1),
            control("NDNSF_CONTROL_TIMING", "provider", "RESPONSE_PUBLISHED", 2100,
                    "/r/1", attempt=1),
            control("NDNSF_CONTROL_TIMING", "provider", "SVS_PUBLISH_BEGIN", 960, "/r/1",
                    messageType="ACK"),
            control("NDNSF_CONTROL_TIMING", "provider", "SVS_PUBLISH_DONE", 1060, "/r/1",
                    messageType="ACK"),
            control("NDNSF_CONTROL_TIMING", "provider", "SVS_PUBLISH_BEGIN", 2000, "/r/1",
                    messageType="RESPONSE"),
            control("NDNSF_CONTROL_TIMING", "provider", "SVS_PUBLISH_DONE", 2100, "/r/1",
                    messageType="RESPONSE"),
        ]
        self.write_log("user.log", user)
        self.write_log("provider-0.log", provider)
        result = self.collect({"/r/1"})
        summary = result["summary"]
        self.assertEqual(summary["schema"], "current_control_timing_v1")
        self.assertEqual(summary["status"], "complete")
        self.assertEqual(summary["complete_sample_count"], 1)
        self.assertEqual(summary["interval_stats"]["user_queued_local_to_completed"]["p50_us"], 1000)
        self.assertEqual(summary["interval_stats"]["provider_scoped_input_acquire_begin_to_ready"]["p50_us"], 100)
        self.assertEqual(summary["publish_interval_stats"]["user.REQUEST"]["p50_us"], 100)
        self.assertEqual(summary["publish_interval_stats"]["user.REQUEST"]["count"], 2)
        self.assertEqual(summary["publish_interval_stats"]["provider.ACK"]["p50_us"], 100)
        self.assertNotIn("user.ACK", summary["publish_interval_stats"])
        rows = self.rows(result)
        self.assertEqual(len(rows), 1)
        self.assertEqual(rows[0]["attempt"], "1")
        self.assertEqual(rows[0]["complete_sample"], "True")
        self.assertEqual(summary["request_count"], 1)
        self.assertEqual(summary["trace_request_count"], 2)
        raw = [json.loads(line) for line in Path(result["raw_jsonl"]).read_text().splitlines()]
        self.assertEqual(len(raw), len(user) + len(provider))
        self.assertTrue(any(row["trace_marker"] == "NDNSF_PHASE_TIMING" for row in raw))
        self.assertTrue(any(row.get("requestId") == "/r/2" for row in raw))
        self.assertTrue(all(row.get("source_log") for row in raw))

    def test_nonzero_trace_without_complete_sample_is_incomplete(self):
        self.write_log("user.log", [
            control("NDNSF_CONTROL_TIMING", "user", "QUEUED_LOCAL", 1000, "/r/1"),
            control("NDNSF_CONTROL_TIMING", "user", "ADMITTED", 1100, "/r/1"),
        ])
        summary = self.collect()["summary"]
        self.assertEqual(summary["status"], "incomplete")
        self.assertEqual(summary["complete_sample_count"], 0)
        self.assertGreater(summary["interval_stats"]["user_admitted_to_request_published"]["missing_count"], 0)
        self.assertEqual(summary["interval_stats"]["user_queued_local_to_admitted"]["p50_us"], 100)

    def test_negative_interval_is_retained_but_not_in_valid_percentiles(self):
        self.write_log("user.log", [
            control("NDNSF_CONTROL_TIMING", "user", "QUEUED_LOCAL", 200, "/r/1"),
            control("NDNSF_CONTROL_TIMING", "user", "ADMITTED", 100, "/r/1"),
        ])
        result = self.collect()
        summary = result["summary"]
        self.assertEqual(summary["status"], "incomplete")
        stats = summary["interval_stats"]["user_queued_local_to_admitted"]
        self.assertEqual(stats["negative_count"], 1)
        self.assertEqual(stats["valid_count"], 0)
        self.assertIsNone(stats["p50_us"])
        row = self.rows(result)[0]
        self.assertEqual(row["user_queued_local_to_admitted_us"], "-100")
        self.assertEqual(row["user_queued_local_to_admitted_status"], "negative")

    def test_two_attempts_are_not_merged(self):
        self.write_log("provider-0.log", [
            control("NDNSF_CONTROL_TIMING", "provider", "SCOPED_INPUT_ACQUIRE_BEGIN", 1000,
                    "/r/1", attempt=1),
            control("NDNSF_CONTROL_TIMING", "provider", "SCOPED_INPUT_READY", 1100,
                    "/r/1", attempt=1),
            control("NDNSF_CONTROL_TIMING", "provider", "SCOPED_INPUT_ACQUIRE_BEGIN", 2000,
                    "/r/1", attempt=2),
            control("NDNSF_CONTROL_TIMING", "provider", "SCOPED_INPUT_READY", 2300,
                    "/r/1", attempt=2),
        ])
        result = self.collect()
        rows = self.rows(result)
        self.assertEqual({row["attempt"] for row in rows}, {"1", "2"})
        by_attempt = {row["attempt"]: row for row in rows}
        self.assertEqual(by_attempt["1"]["provider_scoped_input_acquire_begin_to_ready_us"], "100")
        self.assertEqual(by_attempt["2"]["provider_scoped_input_acquire_begin_to_ready_us"], "300")
        self.assertEqual(result["summary"]["attempt_ambiguous_request_count"], 0)

    def test_legacy_fallback_when_control_markers_absent(self):
        self.write_log("user.log", [
            "[NDNSF_TRACE] role=user event=REQUEST_PENDING_CREATED timestamp_us=1000 "
            "requestId=/r/1",
            "[NDNSF_TRACE] role=user event=ACK_MATCHED_PENDING_CALL timestamp_us=1100 "
            "requestId=/r/1",
            "[NDNSF_TRACE] role=user event=CALLBACK_FIRED timestamp_us=1200 requestId=/r/1",
        ])
        result = self.collect({"/r/1"})
        summary = result["summary"]
        self.assertEqual(summary["schema"], "legacy_ndnsf_trace")
        self.assertEqual(summary["status"], "legacy_available")
        self.assertEqual(summary["request_count"], 1)
        self.assertEqual(summary["bucket_1_request_never_created_pending_call"], 0)
        row = self.rows(result)[0]
        self.assertEqual(row["final_classification"], "success")
        self.assertEqual(row["callback_fired_us"], "1200")

    def test_endpoints_do_not_prove_complete_path(self):
        self.write_log("user.log", [
            control("NDNSF_CONTROL_TIMING", "user", "QUEUED_LOCAL", 1, "/r/1"),
            control("NDNSF_CONTROL_TIMING", "user", "COMPLETED", 50, "/r/1"),
        ])
        summary = self.collect()["summary"]
        self.assertEqual(summary["status"], "incomplete")
        self.assertEqual(summary["complete_sample_count"], 0)
        self.assertEqual(summary["interval_stats"]["user_queued_local_to_completed"]
                         ["valid_count"], 1)

    def test_no_logs_is_unavailable(self):
        summary = self.collect()["summary"]
        self.assertEqual(summary["schema"], "legacy_ndnsf_trace")
        self.assertEqual(summary["status"], "unavailable")


if __name__ == "__main__":
    unittest.main()
