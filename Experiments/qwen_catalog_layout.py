"""Derive and validate Qwen request-catalog layouts from one sealed model catalog.

The native planner identifies a planning graph by the digest of its layout: model
identity, precision, layer ranges, node order and the legal cut edges.  A catalog
that reuses a digest from a different layer layout passes configuration checks and
is only rejected by the native graph-snapshot validation at the first request.
This module derives that identity from the layout and validates it before a
deployment is generated.
"""

import copy
import hashlib
import json

SCHEMA = "ndnsf-di-native-request-catalog-v1"


class LayoutError(ValueError):
    """A catalog/layout combination the native planner would reject."""


def hybrid_state_bytes_by_layer(config, context):
    """FP32 state for one sequence in the mixed-attention ONNX export."""
    kinds = config["layer_types"]
    if (not kinds or set(kinds) - {"linear_attention", "full_attention"} or
            type(context) is not int or not 0 < context <= config["max_position_embeddings"]):
        raise LayoutError("invalid attention layout or context length")
    keys = config["linear_num_key_heads"] * config["linear_key_head_dim"]
    values = config["linear_num_value_heads"] * config["linear_value_head_dim"]
    history = (2 * keys + values) * (config["linear_conv_kernel_dim"] - 1)
    recurrent = values * config["linear_key_head_dim"]
    kv = 2 * config["num_key_value_heads"] * config["head_dim"] * context
    return [4 * (history + recurrent if kind == "linear_attention" else kv) for kind in kinds]


def planning_graph_digest(model_name, revision, precision, layer_ranges):
    """Reproduce NativeQwenLayerSplit::inspectGraph's graph identity."""
    layers = layer_ranges[-1][1]
    topo = ["embedding"] + ["layer-%02d" % i for i in range(layers)] + ["final-norm-head"]
    edges = []
    for i in range(1, len(topo)):
        if i == 1:
            edge = "hidden-embedding-to-layer-00"
        elif i == len(topo) - 1:
            edge = "hidden-layer-%d-to-final" % (layers - 1)
        else:
            edge = "hidden-layer-%d-to-%d" % (i - 2, i - 1)
        edges.append(edge)
    value = {
        "model": model_name,
        "revision": revision,
        "precision": precision,
        "decode_mode": "single-token-autoregressive",
        "modality": "text-only",
        "mtp_enabled": False,
        "thinking_mode": "disabled",
        "layer_ranges": layer_ranges,
        "nodes": topo,
        "edges": edges,
        "legal_cuts": edges,
    }
    canonical = json.dumps(value, sort_keys=True, separators=(",", ":"))
    return "sha256:" + hashlib.sha256(canonical.encode("utf-8")).hexdigest()


def _layer_count(catalog):
    layers = 0
    for key in catalog["node_mapping"]:
        if key.startswith("layer-"):
            layers += 1
    if layers == 0:
        raise LayoutError("catalog node_mapping has no layer entries")
    return layers


def derive_catalog(base_catalog, layout):
    """Return a catalog for ``layout``: tp degree or pipeline layer ranges."""
    catalog = copy.deepcopy(base_catalog)
    if catalog.get("schema") != SCHEMA:
        raise LayoutError("catalog schema is not " + SCHEMA)
    model = catalog["model"]
    layers = _layer_count(catalog)
    split = catalog["splitter"]
    base_role = split["roles"][0]
    kind = layout.get("kind")
    if kind == "tp":
        degree = layout.get("degree")
        if type(degree) is not int or degree < 1:
            raise LayoutError("tp layout requires a positive integer degree")
        ranges = [[0, layers]]
        roles = [base_role]
        degrees = [degree]
    elif kind == "pipeline":
        ranges = layout.get("layer_ranges")
        if (not isinstance(ranges, list) or not ranges or
                any(not isinstance(row, list) or len(row) != 2 or
                    type(row[0]) is not int or type(row[1]) is not int or
                    row[0] >= row[1] for row in ranges) or
                ranges[0][0] != 0 or ranges[-1][1] != layers or
                any(ranges[i][1] != ranges[i + 1][0] for i in range(len(ranges) - 1))):
            raise LayoutError("pipeline layout layer_ranges must cover the model")
        parent = base_role.rsplit("/", 1)[0]
        roles = [parent + "/" + str(index) for index in range(len(ranges))]
        degrees = [1] * len(roles)
    else:
        raise LayoutError("layout kind must be tp or pipeline")

    split["roles"] = roles
    split["layer_ranges"] = ranges
    split["tensor_degrees"] = degrees
    split["input_ingress_role"] = roles[0]
    split["result_egress_role"] = roles[-1]

    # State bindings: use the role that already declares every layer, otherwise
    # merge the per-stage declarations in rank order.
    for field in ("state_inputs", "state_outputs"):
        bindings = catalog.get(field)
        if not bindings:
            continue
        merged = {}
        for role in bindings:
            merged.update(bindings[role])
        catalog[field] = dict.fromkeys(roles, merged)

    expected = planning_graph_digest(model["model_name"], model["source_revision"],
                                     model["precision"], ranges)
    if layout.get("graph_digest") not in (None, expected):
        raise LayoutError("layout graph_digest does not match derived identity")
    model["graph_digest"] = expected

    resources = split.get("resources_by_role", {})
    if resources:
        ceiling = resources[roles[0]] if roles[0] in resources else next(iter(resources.values()))
        split["resources_by_role"] = dict.fromkeys(roles, copy.deepcopy(ceiling))
    weights = split.get("weight_bytes_by_role", {})
    if weights:
        total = max(weights.values())
        split["weight_bytes_by_role"] = dict.fromkeys(roles, total)

    if "artifact_digests_by_role" in split:
        digests = split["artifact_digests_by_role"]
        if len(digests) != len(roles):
            split["artifact_digests_by_role"] = dict.fromkeys(roles, next(iter(digests.values())))
    validate_catalog_layout(catalog)
    return catalog


def validate_catalog_layout(catalog):
    """Recompute the planning identity and reject layout/catalog mismatches."""
    if catalog.get("schema") != SCHEMA:
        raise LayoutError("catalog schema is not " + SCHEMA)
    model = catalog["model"]
    split = catalog["splitter"]
    layers = _layer_count(catalog)
    ranges = split.get("layer_ranges")
    roles = split.get("roles")
    degrees = split.get("tensor_degrees")
    if (not isinstance(roles, list) or not roles or
            not isinstance(ranges, list) or len(ranges) != len(roles) or
            not isinstance(degrees, list) or len(degrees) != len(roles)):
        raise LayoutError("splitter roles/ranges/degrees are inconsistent")
    if ranges[0][0] != 0 or ranges[-1][1] != layers:
        raise LayoutError("splitter layer_ranges do not cover the model")
    expected = planning_graph_digest(model["model_name"], model["source_revision"],
                                     model["precision"], ranges)
    if model.get("graph_digest") != expected:
        raise LayoutError("catalog graph_digest does not match its layer layout")
    node_ids = [node for group in catalog["node_mapping"].values() for node in group]
    if len(node_ids) != len(set(node_ids)):
        raise LayoutError("catalog node_mapping assigns a node more than once")
    for field in ("state_inputs", "state_outputs"):
        bindings = catalog.get(field)
        if not bindings:
            continue
        for role in roles:
            if role not in bindings:
                raise LayoutError(field + " has no binding for role " + role)
    return True


def declared_qwen_layout_roles(split, *, single=False):
    """Return role names for deployment grants; C++ admits and prepares layouts."""
    layouts = [split] if single else split.get("layouts")
    if (split.get("kind") != "QWEN" or not isinstance(layouts, list) or
            not (1 if single else 2) <= len(layouts) <= 1024):
        raise ValueError("DEPLOYMENT_LOCAL_PROFILE_SPLITTER_INVALID: layouts")
    names = []
    for layout in layouts:
        roles = layout.get("roles") if isinstance(layout, dict) else None
        degrees = layout.get("tensor_degrees") if isinstance(layout, dict) else None
        if (not isinstance(roles, list) or not roles or
                any(not isinstance(role, str) or not role for role in roles) or
                len(roles) != len(set(roles)) or not isinstance(degrees, list) or
                len(degrees) != len(roles) or
                any(type(degree) is not int or not 1 <= degree <= 1024 for degree in degrees)):
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_SPLITTER_INVALID: layout roles")
        if any(degree > 1 for degree in degrees):
            names.extend(f"{role}/Tensor/Rank/{rank}"
                         for role, degree in zip(roles, degrees) for rank in range(degree))
        else:
            names.extend(roles)
    return list(dict.fromkeys(names))
