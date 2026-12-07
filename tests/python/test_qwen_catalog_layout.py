"""Layout-derived catalog identity and rejection regression (no cluster required)."""

import importlib.util
import json
from pathlib import Path
import pytest

ROOT = Path(__file__).resolve().parents[2]


def load_module():
    spec = importlib.util.spec_from_file_location(
        "qwen_catalog_layout", ROOT / "Experiments/qwen_catalog_layout.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


LAYOUT = load_module()


def catalog(path):
    return json.loads((ROOT / path).read_text())


def test_digest_matches_frozen_catalogs():
    qwen = ("Qwen/Qwen3-0.6B", "58ca03a5e7b354b480b1a82b34bde8dc7b854cc0", "float32")
    assert LAYOUT.planning_graph_digest(*qwen, [[0, 28]]) == \
        "sha256:4a0fcda389ac8133efb56c7654b43265c5a6e2b7933c3e9ba0bfde7611306c16"
    assert LAYOUT.planning_graph_digest(*qwen, [[0, 14], [14, 28]]) == \
        "sha256:08896574dcd8a945be8a477a78d0a9a9e70e2a3ff0ddc7824d001a35424a0c0b"
    qwen4b = ("Qwen/Qwen3-4B", "ca652ef636e8b121ff4a1607c37ab578cb866987", "float16")
    assert LAYOUT.planning_graph_digest(*qwen4b, [[0, 18], [18, 36]]) == \
        "sha256:d792351935bb804847eaf551c6984dbc3504dfbbc92db6cb8473102fc3143769"


def test_derive_tp_catalog_from_pipeline_catalog():
    base = catalog("Experiments/profiles/qwen3-4b-pp11/catalog.json")
    derived = LAYOUT.derive_catalog(base, {"kind": "tp", "degree": 2})
    split = derived["splitter"]
    assert split["roles"] == ["/LLM/Pipeline/Stage/0"]
    assert split["layer_ranges"] == [[0, 36]]
    assert split["tensor_degrees"] == [2]
    assert derived["model"]["graph_digest"] == \
        "sha256:cb32bc725d408768222f8d2206ef7ccd89601cd7be6f0e7b211da58c3d0e7c3c"
    assert len(derived["state_inputs"][split["roles"][0]]) == 72


def test_reusing_pipeline_digest_for_tp_is_rejected():
    base = catalog("Experiments/profiles/qwen3-4b-pp11/catalog.json")
    derived = LAYOUT.derive_catalog(base, {"kind": "tp", "degree": 2})
    derived["model"]["graph_digest"] = base["model"]["graph_digest"]
    with pytest.raises(LAYOUT.LayoutError):
        LAYOUT.validate_catalog_layout(derived)


def test_derive_pipeline_catalog_identity():
    base = catalog("Experiments/profiles/qwen3-4b-pp11/catalog.json")
    derived = LAYOUT.derive_catalog(base, {"kind": "pipeline",
                                           "layer_ranges": [[0, 18], [18, 36]]})
    assert derived["model"]["graph_digest"] == base["model"]["graph_digest"]
    assert derived["splitter"]["roles"] == \
        ["/LLM/Pipeline/Stage/0", "/LLM/Pipeline/Stage/1"]
