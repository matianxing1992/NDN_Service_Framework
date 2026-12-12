#!/usr/bin/env python3
"""Spec 168 model-first API and deferred-planning boundary tests."""

from __future__ import annotations

import unittest

from ndnsf_distributed_inference.app_sdk.application import (
    ApplicationDefinitionSigner,
    InferenceApplication,
)
from ndnsf_distributed_inference.app_sdk.contracts import ApplicationRuntimeConfig


class Deployments:
    def authorize_application(self, *args):
        self.authorization = args


class Client:
    def __init__(self):
        self.deployments = Deployments()
        self.calls = []
        self.requests = object()


class Spec168DeferredPlanningTest(unittest.TestCase):
    def setUp(self):
        self.client = Client()
        self.application = InferenceApplication(
            ApplicationDefinitionSigner.generate("/spec168/user"), self.client)

    def test_normal_application_config_rejects_deployment_plan_fields(self):
        valid = ApplicationRuntimeConfig.from_mapping({
            "application": {"identity": "/spec168/user"},
            "controller": "/spec168/controller",
            "service": "/Inference/Generate",
            # The runtime identity now binds a group prefix and trust schema as well; without them the
            # identity check fires first and hides what this case is about.
            "group": "/spec168/group",
            "trust_schema": "tests/fixtures/trust.conf",
            "ack_timeout_ms": 500,
            "hard_deadline_ms": 900_000,
            "progress_idle_ms": 30_000,
        })
        self.assertEqual(valid.service, "/Inference/Generate")
        for field in ("roles", "dependencies", "shards", "deployment",
                      "deployment_revision"):
            payload = {
                "application": {"identity": "/spec168/user"},
                "controller": "/spec168/controller",
                "service": "/Inference/Generate",
                "group": "/spec168/group",
                "trust_schema": "tests/fixtures/trust.conf",
                field: [],
            }
            with self.subTest(field=field), self.assertRaisesRegex(
                    ValueError, "preplanned"):
                ApplicationRuntimeConfig.from_mapping(payload)


    def test_definition_authority_cannot_invoke_an_explicit_plan(self):
        self.assertFalse(hasattr(self.application, "request_preplanned"))
        self.assertFalse(self.client.calls)


if __name__ == "__main__":
    unittest.main()
