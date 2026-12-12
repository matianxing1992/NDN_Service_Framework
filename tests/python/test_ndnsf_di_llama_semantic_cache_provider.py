#!/usr/bin/env python3
"""Tests for llama-server provider semantic-cache integration."""

from __future__ import annotations

import importlib.util
import os
import sys
import unittest
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
EXAMPLE_DIR = ROOT / "examples/python/NDNSF-DistributedInference/llama_server"
if os.environ.get("NDNSF_PREFER_INSTALLED_NATIVE") != "1":
    sys.path.insert(0, str(ROOT / "pythonWrapper"))
sys.path.insert(0, str(ROOT / "NDNSF-DistributedInference"))
sys.path.insert(0, str(EXAMPLE_DIR))

smoke_spec = importlib.util.spec_from_file_location(
    "llama_server_semantic_cache_smoke",
    EXAMPLE_DIR / "run_semantic_cache_provider_smoke.py",
)
smoke_mod = importlib.util.module_from_spec(smoke_spec)
assert smoke_spec.loader is not None
sys.modules["llama_server_semantic_cache_smoke"] = smoke_mod
smoke_spec.loader.exec_module(smoke_mod)

network_smoke_spec = importlib.util.spec_from_file_location(
    "llama_server_semantic_cache_network_smoke",
    EXAMPLE_DIR / "run_semantic_cache_network_smoke.py",
)
network_smoke_mod = importlib.util.module_from_spec(network_smoke_spec)
assert network_smoke_spec.loader is not None
sys.modules["llama_server_semantic_cache_network_smoke"] = network_smoke_mod
network_smoke_spec.loader.exec_module(network_smoke_mod)

selection_campaign_spec = importlib.util.spec_from_file_location(
    "llama_server_semantic_cache_selection_campaign",
    EXAMPLE_DIR / "run_semantic_cache_selection_campaign.py",
)
selection_campaign_mod = importlib.util.module_from_spec(selection_campaign_spec)
assert selection_campaign_spec.loader is not None
sys.modules["llama_server_semantic_cache_selection_campaign"] = selection_campaign_mod
selection_campaign_spec.loader.exec_module(selection_campaign_mod)



class LlamaSemanticCacheProviderTests(unittest.TestCase):
    def test_smoke_runner_reports_hits_and_backend_call_savings(self) -> None:
        prompts = [
            "Will it rain in Memphis tomorrow?",
            "Give me tomorrow's Memphis weather forecast.",
            "Explain NDNSF semantic cache.",
            "How does NDNSF cache similar LLM answers?",
            "Will it rain in Memphis tomorrow?",
        ]
        statuses = ["miss", "hit", "miss", "hit", "hit"]
        receipt = {
            "status": "PASS",
            "rounds": [{"cacheStatus": status, "wallSeconds": 0.1, "responseBytes": 42}
                       for status in statuses],
            "responseCache": {"hits": 3, "misses": 2, "backendChatCalls": 2},
        }
        results, summary = smoke_mod.summarize_cache_smoke(
            prompts, 32, (prompts[:2], prompts[2:4]), receipt)
        self.assertEqual(summary.count, 5)
        self.assertEqual(summary.backend_calls, 2)
        self.assertEqual(summary.hits, 3)
        self.assertEqual(summary.misses, 2)
        self.assertGreater(summary.hit_ratio, 0.5)
        self.assertGreater(summary.token_saving_ratio, 0.0)
        self.assertEqual(results[1].cache_status, "hit")
        self.assertEqual(results[3].cache_status, "hit")
        self.assertEqual(results[4].cache_status, "hit")
        self.assertEqual(results[4].provider_backend_calls, 2)
        self.assertEqual(results[4].response_bytes, 42)
        self.assertEqual(summary.p95_latency_ms, 100)

    def test_network_smoke_uses_the_native_fixture_entry_point(self) -> None:
        with patch.object(network_smoke_mod.runpy, "run_path") as load:
            main = load.return_value.__getitem__.return_value
            main.return_value = 3
            self.assertEqual(network_smoke_mod.main(), 3)
        load.assert_called_once_with(str(ROOT / "tests/minindn/run-spec236-llama-chat.py"))
        main.assert_called_once_with(network_smoke=True)

    def test_selection_campaign_summary_uses_native_receipt(self) -> None:
        prompts = [
            "Will it rain in Memphis tomorrow?",
            "Give me tomorrow's Memphis weather forecast.",
            "Explain NDNSF semantic cache.",
            "How does NDNSF cache similar LLM answers?",
        ]
        rows = [{"round": f"{policy}-{index}", "provider": provider,
                 "cacheStatus": "miss" if provider == "cold" and index % 2 == 0 else "hit",
                 "wallSeconds": 0.1}
                for policy, provider in (("first-provider", "cold"),
                                         ("semantic-cache-aware", "warm"))
                for index in range(len(prompts))]
        results, summaries = selection_campaign_mod.summarize_selection(
            prompts, (prompts[:2], prompts[2:]), {"status": "PASS", "rounds": rows})
        by_policy = {item["policy"]: item for item in summaries}
        self.assertEqual(by_policy["first-provider"]["backend_calls"], 2)
        self.assertEqual(by_policy["semantic-cache-aware"]["backend_calls"], 0)
        self.assertEqual(by_policy["semantic-cache-aware"]["hits"], 4)
        selected = [
            item["selected_provider"] for item in results
            if item["policy"] == "semantic-cache-aware"
        ]
        self.assertEqual(selected, ["warm"] * 4)


if __name__ == "__main__":
    unittest.main()
