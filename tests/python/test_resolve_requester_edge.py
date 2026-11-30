import hashlib
import sys
import importlib.util
import json
from pathlib import Path

import pytest

sys.dont_write_bytecode = True

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / 'Experiments/TigerCluster/scripts/resolve-requester-edge.py'


def load_module():
    spec = importlib.util.spec_from_file_location('_resolve_requester_edge', SCRIPT)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def digest(value):
    canonical = json.dumps(value, sort_keys=True, separators=(',', ':')).encode()
    return hashlib.sha256(canonical).hexdigest()


def fixtures():
    configuration = {
        'deployment_id': 'wan-video-tp',
        'nodes': [{'id': 'gpu0', 'nfd': {'mode': 'managed', 'address': '10.0.0.2', 'port': 6363}}],
        'requester_edge': {'node': 'gpu0', 'peer_ipv4': '10.0.0.9'},
    }
    sha = digest(configuration)
    reference = {'job_id': '123', 'boot_id': 'abc', 'configuration_sha256': sha,
                 'release_sha256': 'rel'}
    operation = {'schema': 'ndnsf-di-slurm-operation-v1', 'job_reference': reference,
                 'configuration_sha256': sha, 'boot_id': 'abc',
                 'deployment_id': 'wan-video-tp'}
    receipt = {'schema': 'ndnsf-di-external-requester-edge-v1', 'job_id': '123',
               'boot_id': 'abc', 'configuration_sha256': sha, 'release_sha256': 'rel',
               'node': 'gpu0', 'address': '10.0.0.2', 'port': 6363}
    return configuration, operation, receipt


def test_resolve_returns_managed_edge_endpoint():
    module = load_module()
    address, port = module.resolve(*fixtures())
    assert str(address) == '10.0.0.2' and port == 6363


def test_resolve_rejects_foreign_allocation():
    module = load_module()
    configuration, operation, receipt = fixtures()
    receipt['boot_id'] = 'other'
    with pytest.raises(ValueError):
        module.resolve(configuration, operation, receipt)


def test_resolve_rejects_loopback_or_unmanaged_edge():
    module = load_module()
    configuration, operation, receipt = fixtures()
    configuration['nodes'][0]['nfd']['address'] = '127.0.0.1'
    sha = digest(configuration)
    operation['configuration_sha256'] = sha
    operation['job_reference']['configuration_sha256'] = sha
    receipt['configuration_sha256'] = sha
    receipt['address'] = '127.0.0.1'
    with pytest.raises(ValueError):
        module.resolve(configuration, operation, receipt)


def test_resolve_requires_known_schemas():
    module = load_module()
    configuration, operation, receipt = fixtures()
    operation['schema'] = 'other'
    with pytest.raises(ValueError):
        module.resolve(configuration, operation, receipt)
