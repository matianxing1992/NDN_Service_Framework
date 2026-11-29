"""Fresh input preparation rejects bad delivery before creating credentials."""
import contextlib
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "Experiments"))
SPEC = importlib.util.spec_from_file_location("native_deployment_preparation", ROOT / "Experiments/prepare-native-deployment.py")
prepare = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(prepare)


class NativePreparationBoundaryTest(unittest.TestCase):
    def test_role_permission_handles_flat_and_absolute_roles(self):
        policy = prepare.policy_text(
            dict(controller='/controller', authority='/authority', requester='/user',
                 provider='/provider'),
            dict(service='/infer', artifact_service='/grant'),
            {'provider': ['umt5-single', '/dit/rank/0']}, None)
        self.assertIn('/infer/ROLE/umt5-single\n', policy)
        self.assertIn('/infer/ROLE/dit/rank/0\n', policy)
        with self.assertRaisesRegex(ValueError, 'absolute Name or a safe single label'):
            prepare.policy_text(
                dict(controller='/controller', authority='/authority', requester='/user',
                     provider='/provider'),
                dict(service='/infer', artifact_service='/grant'),
                {'provider': ['umt5/single']}, None)

    def test_explicit_profile_binds_portable_inputs_and_native_roles(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            path = root / "profile.json"

            def commit(name, value):
                payload = json.dumps(value).encode()
                (root / name).write_bytes(payload)
                return dict(path=name, bytes=len(payload), sha256=hashlib.sha256(payload).hexdigest())

            catalog = dict(model=dict(model_name="fixture", source_revision="frozen",
                                      precision="float16", quantization_subtype="weight_only_int4"),
                           splitter=dict(roles=["/Stage/0"], tensor_degrees=[2],
                                         tensor_rank_weights_by_role={"/Stage/0": [3, 1]}))
            roles = ["/Stage/0/Tensor/Rank/0", "/Stage/0/Tensor/Rank/1"]
            profile = dict(schema="ndnsf-experiment-profile-v1", id="two-rank-derived",
                           assetRecipe=commit("asset.json", {"recipeVersion": 1, "revision": "frozen"}),
                           catalog=commit("catalog.json", catalog),
                           generationOptions=commit("generation.json", {"maxNewTokens": 32}),
                           model=dict(repository="fixture", revision="frozen", precision="float16",
                                      quantization="weight_only_int4"),
                           budgets=dict(maxPreparedBytes=10 << 30, artifactCacheMaxMiB=8192,
                                        conversationRetentionMs=600000, requestTimeoutMs=300000),
                           providerRoles=roles[::-1], turns=["first", "next"],
                           rendering=dict(addSpecialTokens=False, bos="none"))

            def load():
                path.write_text(json.dumps(profile))
                return prepare.load_explicit_profile(path)

            loaded, _, native, _, canonical_roles = load()
            self.assertEqual(loaded["providerRoles"], roles[::-1])
            self.assertEqual(canonical_roles, roles)
            self.assertEqual(native["splitter"]["tensor_rank_weights_by_role"], {"/Stage/0": [3, 1]})
            profile["assetRecipe"] = commit("asset.json", {"recipeVersion": 1, "revision": "different"})
            with self.assertRaisesRegex(ValueError, "ASSET_REVISION_MISMATCH"):
                load()
            profile["assetRecipe"] = commit("asset.json", {"recipeVersion": 1, "revision": "frozen"})
            profile["providerRoles"] = [roles[0], roles[0]]
            with self.assertRaisesRegex(ValueError, "ROLE_MAP_INVALID"):
                load()
            profile["providerRoles"] = roles
            profile["budgets"]["requestTimeoutMs"] = 600000
            with self.assertRaisesRegex(ValueError, "CONVERSATION_RETENTION_MUST_OUTLAST_REQUEST"):
                load()
            profile["budgets"]["requestTimeoutMs"] = 300000
            profile["budgets"]["artifactCacheMaxMiB"] = True
            with self.assertRaisesRegex(ValueError, "ARTIFACT_CACHE_BUDGET_INVALID"):
                load()
            profile["budgets"]["artifactCacheMaxMiB"] = 8192
            (root / "catalog.json").write_text("{}")
            with self.assertRaisesRegex(ValueError, "FILE_COMMITMENT_MISMATCH"):
                load()

    def test_slurm_placement_preserves_roles_and_scopes_devices_and_routes(self):
        for gpu_count in (0, 1):
            with self.subTest(gpu_count=gpu_count), tempfile.TemporaryDirectory() as tmp:
                cache = Path(tmp) / "shared-source"
                cache.mkdir()
                (cache / "cache-identity.json").write_text("{}")
                placement = dict(platform=dict(kind="slurm-apptainer", slurm=dict(gpu=dict(count=gpu_count))),
                    release={"prefix": "/image"}, turns=["first", "next"],
                    model_input=dict(mode="source-cache", source_directory=str(cache),
                                     source_namespace="sha256:" + "a" * 64),
                    nodes=[dict(id=node, host="host-" + node, gpu_devices=["allocated:0"] * gpu_count)
                           for node in ("a", "b")])
                target = Path(tmp) / "placement.json"
                target.write_text(json.dumps(placement))
                effective = prepare.load_slurm_placement(target)
                config = dict(network={"group": "/run/group"},
                    requester={"fixed_placement": {"role_providers": {"/Stage/Last": "/run/p1"}}},
                    actors=[dict(id=name, identity="/run/" + name, kind=kind, resources={}, parameters={})
                            for name, kind in (("requester", "requester"),
                                               ("p0", "provider"), ("p1", "provider"))])
                prepare.apply_slurm_placement(config, effective)
                self.assertEqual([actor["node"] for actor in config["actors"]], ["a", "a", "b"])
                self.assertEqual(config["actors"][0]["resources"]["gpu_devices"], [])
                for actor in config["actors"][1:]:
                    self.assertEqual(actor["resources"]["gpu_devices"], ["allocated:0"] * gpu_count)
                    self.assertEqual(actor["parameters"]["offer-backend"],
                                     "onnxruntime-cuda" if gpu_count else "onnxruntime-cpu")
                self.assertIn({"from": "a", "to": "b", "prefix": "/run/p1"}, config["network"]["routes"])
                self.assertEqual(config["requester"]["fixed_placement"]["role_providers"],
                                 {"/Stage/Last": "/run/p1"})
                placement["nodes"][1]["host"] = placement["nodes"][0]["host"]
                target.write_text(json.dumps(placement))
                with self.assertRaisesRegex(ValueError, "SLURM_TWO_NODE_PLACEMENT_INVALID"):
                    prepare.load_slurm_placement(target)

    def test_pipeline_profiles_freeze_comparable_roles_and_workload(self):
        resources = ROOT / 'Experiments'
        recipe = prepare.read_json(resources / 'recipes/qwen3-0.6b-int4.json')
        split_catalogs = []
        placements = []
        for name in prepare.PIPELINE_PROFILES:
            profile, layout = prepare.load_profile(resources, name)
            catalog = prepare.read_json(resources / profile['catalog'])
            options = prepare.read_json(resources / profile['generationOptions'])
            roles = prepare.apply_pipeline_layout(catalog, layout,
                recipe['files']['canonicalGraph'], recipe['files']['canonicalWeights'], options)
            self.assertEqual(profile['rendering']['inputTokens'], [24, 24])
            self.assertEqual(profile['rendering']['maxNewTokens'], [32, 32])
            self.assertEqual(profile['rendering']['expectedCommittedPrefix'], [56, 112])
            self.assertEqual(profile['budgets']['storageBytes'], 8 * 1024 ** 3)
            self.assertEqual(catalog['splitter']['tensor_degrees'], [1] * len(roles))
            self.assertRegex(catalog['model']['graph_digest'], r'^sha256:[0-9a-f]{64}$')
            for field, option in (('state_inputs', 'stateInputNames'),
                                  ('state_outputs', 'stateOutputNames')):
                tensors = [name for role in roles for names in catalog[field][role].values()
                           for name in names]
                self.assertCountEqual(tensors, options[option])
            split_catalogs.append(catalog)
            placements.append(layout['stageProviders'])

        self.assertEqual(split_catalogs[0], split_catalogs[1])
        self.assertEqual(split_catalogs[0]['splitter']['layer_ranges'], [[0, 14], [14, 28]])
        self.assertEqual(split_catalogs[2]['splitter']['layer_ranges'], [[0, 28]])
        self.assertNotEqual(split_catalogs[0]['model']['graph_digest'],
                            split_catalogs[2]['model']['graph_digest'])
        self.assertEqual(placements, [[0, 0], [0, 1], [0]])

    def fixture_prefix(self, root):
        prefix = root / 'prefix'
        ledger = dict(schema=1, files={})
        names = ['bin/' + name for name in prepare.NATIVE_PROGRAMS]
        names += ['libexec/ndnsf-di/DI_NativeOnnxAssemblyWorker',
                  'lib/libndn-service-framework.so', 'lib/libndnsf-distributed-inference.so']
        names += ['share/ndnsf/Experiments/' + name for name in prepare.PREPARATION_RESOURCES]
        for name in names:
            path = prefix / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(b'synthetic delivery identity only\n')
            path.chmod(0o755)
            ledger['files'][str(path)] = dict(installed=dict(kind='file', mode=0o755,
                sha256=hashlib.sha256(path.read_bytes()).hexdigest()))
        receipt = prefix / 'share/ndnsf/stack-install-manifest.json'
        receipt.write_text(json.dumps(ledger))
        return prefix, receipt, ledger

    def test_selected_prefix_files_are_hashed_not_just_present(self):
        with tempfile.TemporaryDirectory() as tmp:
            prefix, receipt, _ = self.fixture_prefix(Path(tmp))
            self.assertEqual(prepare.installed_inputs(prefix), receipt)
            (prefix / 'bin/ndnsf-di-tokenize-input').write_bytes(b'changed executable')
            with self.assertRaisesRegex(ValueError, 'INSTALLED_FILE_MISMATCH'):
                prepare.installed_inputs(prefix)

    def test_external_symlink_cannot_borrow_another_installation(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            prefix, receipt, ledger = self.fixture_prefix(root)
            foreign = root / 'foreign-program'
            foreign.write_bytes(b'foreign')
            path = prefix / 'bin/ndnsf-di'
            path.unlink()
            path.symlink_to(foreign)
            ledger['files'][str(path)] = dict(installed=dict(kind='symlink', target=str(foreign)))
            receipt.write_text(json.dumps(ledger))
            with self.assertRaises(ValueError):
                prepare.installed_inputs(prefix)

    def test_invalid_namespace_and_existing_work_root_never_generate_keys(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for namespace, work in [('/bad namespace', root / 'absent'), ('/valid', root / 'retained')]:
                if work.name == 'retained':
                    work.mkdir()
                    (work / 'keep').write_text('retained')
                with contextlib.redirect_stderr(io.StringIO()), patch.object(prepare, 'installed_inputs') as installed:
                    self.assertEqual(prepare.main(['--profile', 'qwen06b-tp-cpu', '--prefix', str(root / 'prefix'),
                        '--asset-manifest', str(root / 'asset-manifest.json'), '--work-root', str(work),
                        '--namespace', namespace]), 2)
                    installed.assert_not_called()
            self.assertFalse((root / 'absent').exists())
            self.assertEqual((root / 'retained/keep').read_text(), 'retained')

    def test_owned_finite_command_preserves_error_and_outside_cwd(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            env = dict(PATH='/usr/bin:/bin', HOME=str(root))
            result = prepare.run([sys.executable, '-c', 'from pathlib import Path; print(Path.cwd())'], env, root)
            self.assertEqual(result.strip(), str(root))
            with self.assertRaisesRegex(ValueError, 'first boundary'):
                prepare.run([sys.executable, '-c', 'import sys; sys.stderr.write("first boundary"); sys.exit(7)'], env, root)

    def test_ephemeral_conversation_root_rejected_before_key_generation(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            with contextlib.redirect_stderr(io.StringIO()) as errors, patch.object(prepare, 'installed_inputs') as installed:
                self.assertEqual(prepare.main(['--profile', 'qwen06b-tp-cpu', '--prefix', str(root / 'prefix'),
                    '--asset-manifest', str(root / 'asset-manifest.json'), '--work-root', str(root / 'new'),
                    '--namespace', '/portable/test']), 2)
                installed.assert_not_called()
            self.assertIn('PERSISTENT_WORK_ROOT_REQUIRED', errors.getvalue())
            self.assertFalse((root / 'new').exists())


def _decode_bundle(payload):
    """Test-only readback of the maintained NDITB001 framing."""
    import struct
    assert payload[:8] == b"NDITB001"
    count, = struct.unpack_from("<I", payload, 8)
    offset = 12
    tensors = []
    for _ in range(count):
        name_length, = struct.unpack_from("<I", payload, offset)
        offset += 4
        name = payload[offset:offset + name_length].decode()
        offset += name_length
        element_type, rank = struct.unpack_from("<II", payload, offset)
        offset += 8
        shape = list(struct.unpack_from("<%dq" % rank, payload, offset))
        offset += 8 * rank
        byte_length, = struct.unpack_from("<Q", payload, offset)
        offset += 8
        tensors.append((name, element_type, shape, payload[offset:offset + byte_length]))
        offset += byte_length
    assert offset == len(payload)
    return tensors


class LocalProfileProjectionTest(unittest.TestCase):
    def fixture(self, root, *, platform=None, providers=None, turns=None,
                nodes=None, budgets=None, generation=None):
        def commit(name, value):
            payload = json.dumps(value).encode()
            (root / name).write_bytes(payload)
            return dict(path=name, bytes=len(payload),
                        sha256=hashlib.sha256(payload).hexdigest())
        tokenizer = commit("tokenizer.json", {"version": "1.0", "model": {"type": "BPE"}})
        recipe = dict(recipeVersion=1, revision="frozen", files=dict(
            canonicalGraph=dict(path="graph.onnx", bytes=1, sha256="0" * 64),
            canonicalWeights=dict(path="weights.bin", bytes=1, sha256="0" * 64),
            tokenizer=tokenizer))
        catalog = dict(
            model=dict(model_name="deepseek-v41-toy", source_revision="frozen",
                       precision="float32"),
            splitter=dict(kind="DEEPSEEK_V41",
                          roles=["/deepseek/pipeline/stage/0", "/deepseek/pipeline/stage/1"]))
        options = dict(maxNewTokens=4, outputMode="TOKEN_STREAMING", useCache=True,
                       tokenInputName="input_ids", sampling={"mode": "Greedy"})
        if generation is not None:
            options.update(generation)
        profile = dict(
            schema="ndnsf-experiment-local-profile-v1", id="deepseek-toy-local",
            assetRecipe=commit("asset-recipe.json", recipe),
            catalog=commit("catalog.json", catalog),
            generationOptions=commit("generation-options.json", options),
            model=dict(name="deepseek-v41-toy", family="deepseek",
                       repository="deepseek-v41-toy", revision="frozen",
                       precision="float32", quantization="none"),
            budgets=budgets if budgets is not None else dict(
                maxPreparedBytes=1 << 30, conversationRetentionMs=600000,
                requestTimeoutMs=300000, permissionWaitMs=30000, noProgressMs=30000,
                publicationMarginBytes=1 << 20, storageBytes=1 << 30, bootstrapMs=60000,
                largeDataImsLimit=64),
            requestIdentities={field: "sha256:" + "a" * 64 for field in
                               ("taskDescriptor", "adapterComposition", "inputLayout")},
            canonicalGraphIdentity="sha256:" + "b" * 64,
            platform=platform if platform is not None else {"kind": "host"},
            providers=providers if providers is not None else [
                dict(roles=["/deepseek/pipeline/stage/0"], node="local", gpu_devices=["0"]),
                dict(roles=["/deepseek/pipeline/stage/1"], node="local", gpu_devices=["1"])],
            fixture=dict(
                tensor_name="input_ids",
                turns=turns if turns is not None else [
                    dict(input_tokens=[0, 3, 7, 11, 19, 23, 5],
                         generation=dict(generationId="1" * 32)),
                    dict(input_tokens=[0, 3, 7, 11, 19, 23, 5],
                         generation=dict(generationId="2" * 32))],
                expected_committed_prefix=[4, 4]))
        if nodes is not None:
            profile["nodes"] = nodes
        target = root / "profile.json"
        target.write_text(json.dumps(profile))
        return target, profile

    def test_local_profile_projects_per_role_devices_and_frozen_turns(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            target, profile = self.fixture(
                root, nodes=[dict(id="local", cpus=8, gpu_devices=["0", "1"])])
            loaded, recipe, catalog, options, roles, projection = prepare.load_local_profile(target)
            self.assertEqual(loaded["id"], "deepseek-toy-local")
            self.assertEqual(roles, catalog["splitter"]["roles"])
            self.assertEqual(projection["platform"], "host")
            self.assertEqual(projection["provider_nodes"], ["local", "local"])
            self.assertEqual(projection["stage_providers"], [0, 1])
            self.assertEqual(projection["provider_devices"],
                             {"provider-0": ["0"], "provider-1": ["1"]})
            self.assertEqual(projection["nodes"],
                             [dict(id="local", host="local", cpus=8, gpu_devices=["0", "1"])])
            self.assertEqual(projection["default_node"], "local")
            self.assertEqual(projection["plannerKind"], "onnx-dag")
            self.assertEqual([len(turn["input_tokens"]) for turn in projection["turns"]], [7, 7])
            for turn in projection["turns"]:
                self.assertEqual(turn["generation"]["outputMode"], "TOKEN_STREAMING")
                self.assertEqual(turn["generation"]["useCache"], True)
                self.assertEqual(turn["max_new_tokens"], 4)
                self.assertEqual(turn["generation"]["tokenizerDigest"],
                                 "sha256:" + recipe["files"]["tokenizer"]["sha256"])
            self.assertEqual([turn["generation"]["generationId"] for turn in projection["turns"]],
                             ["1" * 32, "2" * 32])
            self.assertEqual(projection["expected_committed_prefix"], [4, 4])
            bundle = prepare.encode_native_input_bundle(projection["turns"][0]["input_tokens"])
            [(name, element_type, shape, payload)] = _decode_bundle(bundle)
            self.assertEqual((name, element_type, shape), ("input_ids", 3, [1, 7]))
            import struct
            self.assertEqual(list(struct.unpack("<7q", payload)), [0, 3, 7, 11, 19, 23, 5])

    def test_local_profile_infers_one_node_with_distinct_devices(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            target, _ = self.fixture(root)
            *_, projection = prepare.load_local_profile(target)
            self.assertEqual(projection["nodes"],
                             [dict(id="local", host="local", cpus=6, gpu_devices=["0", "1"])])
            self.assertEqual(projection["node_order"], ["local"])

    def test_local_profile_projects_a_minindn_topology(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            topology = root / "toy-topology.conf"
            topology.write_text("[nodes]\ncontrol: _\nworker: _\n[links]\ncontrol:worker delay=0.05ms\n")
            commitment = dict(path="toy-topology.conf", bytes=topology.stat().st_size,
                              sha256=hashlib.sha256(topology.read_bytes()).hexdigest())
            target, _ = self.fixture(
                root, platform={"kind": "minindn", "topology": commitment,
                                "default_node": "control",
                                "actor_nodes": {"requester": "worker", "repo": "control"}},
                providers=[dict(roles=["/deepseek/pipeline/stage/0"], node="control"),
                           dict(roles=["/deepseek/pipeline/stage/1"], node="worker")],
                nodes=[dict(id="control", host="control"), dict(id="worker", host="worker")])
            *_, projection = prepare.load_local_profile(target)
            self.assertEqual(projection["platform"], "minindn")
            self.assertEqual(projection["topology_source"], topology)
            self.assertEqual(projection["provider_nodes"], ["control", "worker"])
            self.assertEqual(projection["node_order"], ["control", "worker"])
            self.assertEqual(projection["default_node"], "control")
            self.assertEqual(projection["actor_nodes"],
                             {"requester": "worker", "repo": "control"})

    def test_local_profile_rejects_actor_placement_outside_declared_nodes(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            topology = root / "toy-topology.conf"
            topology.write_text("[nodes]\ncontrol: _\nworker: _\n[links]\ncontrol:worker delay=0.05ms\n")
            commitment = dict(path="toy-topology.conf", bytes=topology.stat().st_size,
                              sha256=hashlib.sha256(topology.read_bytes()).hexdigest())
            cases = {
                "unknown node": {"requester": "router"},
                "provider actor": {"provider-0": "control"},
                "undeclared actor": {"broker": "control"},
            }
            for label, placement in cases.items():
                with self.subTest(label=label):
                    target, _ = self.fixture(
                        root, platform={"kind": "minindn", "topology": commitment,
                                        "actor_nodes": placement},
                        providers=[dict(roles=["/deepseek/pipeline/stage/0"], node="control"),
                                   dict(roles=["/deepseek/pipeline/stage/1"], node="worker")],
                        nodes=[dict(id="control", host="control"),
                               dict(id="worker", host="worker")])
                    with self.assertRaisesRegex(ValueError, "ACTOR_NODES_INVALID"):
                        prepare.load_local_profile(target)

    def test_local_profile_rejects_unsafe_or_incomplete_configuration(self):
        def reuse_device(profile):
            profile["providers"][1]["gpu_devices"] = ["0"]

        def drop_role(profile):
            profile["providers"][1]["roles"] = ["/deepseek/pipeline/stage/0"]

        def three_turns(profile):
            profile["fixture"]["turns"].append(dict(
                input_tokens=[0], generation=dict(generationId="3" * 32)))

        def duplicate_generation(profile):
            profile["fixture"]["turns"][1]["generation"]["generationId"] = "1" * 32

        def mixed_generation(profile):
            profile["fixture"]["turns"][1]["generation"].pop("generationId")

        def allocation_relative_device(profile):
            profile["providers"][0]["gpu_devices"] = ["allocated:0"]

        def missing_budget(profile):
            profile["budgets"].pop("storageBytes")

        def bad_generation(profile):
            profile["fixture"]["turns"][0]["generation"]["useCache"] = False

        def foreign_host(profile):
            profile["platform"] = {"kind": "minindn", "topology": {"path": "absent.conf",
                                                                  "bytes": 0, "sha256": "0" * 64}}

        def tokenizer_drift(profile):
            profile["fixture"]["turns"][0]["generation"]["tokenizerDigest"] = "sha256:" + "c" * 64

        cases = [
            (reuse_device, "DEVICE_REUSED"),
            (drop_role, "ROLE_MAP_INVALID"),
            (three_turns, "REQUIRES_TWO_FROZEN_TURNS"),
            (duplicate_generation, "GENERATION_IDS_NOT_DISTINCT"),
            (mixed_generation, "GENERATION_INVALID"),
            (allocation_relative_device, "DEVICES_INVALID"),
            (missing_budget, "BUDGET_INVALID"),
            (bad_generation, "GENERATION_INVALID"),
            (foreign_host, "TOPOLOGY"),
            (tokenizer_drift, "TOKENIZER_DIGEST_MISMATCH"),
        ]
        for mutate, message in cases:
            with self.subTest(message=message), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp).resolve()
                target, profile = self.fixture(root)
                mutate(profile)
                target.write_text(json.dumps(profile))
                with self.assertRaisesRegex(ValueError, message):
                    prepare.load_local_profile(target)

    def test_slurm_profile_file_still_requires_its_platform_projection(self):
        profile = dict(schema="ndnsf-experiment-local-profile-v1", id="x",
                       assetRecipe=dict(path="a", bytes=1, sha256="0" * 64),
                       catalog=dict(path="b", bytes=1, sha256="0" * 64),
                       generationOptions=dict(path="c", bytes=1, sha256="0" * 64),
                       model=dict(repository="r", revision="v", precision="p",
                                  quantization="none"),
                       budgets=dict(maxPreparedBytes=1, conversationRetentionMs=2,
                                    requestTimeoutMs=1),
                       providerRoles=[], turns=[], rendering=dict())
        with tempfile.TemporaryDirectory() as tmp:
            target = Path(tmp) / "profile.json"
            target.write_text(json.dumps(profile))
            with self.assertRaisesRegex(ValueError, "PROFILE_FILE_INVALID"):
                prepare.load_explicit_profile(target)


class LocalProfilePlanEntryTest(unittest.TestCase):
    def build(self, root):
        def commit(name, payload):
            (root / name).write_bytes(payload)
            return dict(path=name, bytes=len(payload),
                        sha256=hashlib.sha256(payload).hexdigest())

        assets = dict(canonicalGraph=commit("graph.onnx", b"graph"),
                      canonicalWeights=commit("weights.bin", b"weights"),
                      tokenizer=commit("tokenizer.json", b'{"version":"1.0"}'))
        recipe = dict(assetId="deepseek-v41-toy", recipeVersion=1,
                      repository="deepseek-v41-toy", revision="frozen",
                      license="test-only", toolVersions=dict(onnx="test"),
                      transforms=[], modelContract=dict(), files=assets)
        manifest = dict(schema="ndnsf-model-assets-v1", state="SEALED",
                        assetId=recipe["assetId"], recipeVersion=recipe["recipeVersion"],
                        recipeDigest=hashlib.sha256(json.dumps(
                            recipe, sort_keys=True, separators=(",", ":")).encode()).hexdigest(),
                        repository=recipe["repository"], revision=recipe["revision"],
                        license=recipe["license"], toolVersions=recipe["toolVersions"],
                        transforms=recipe["transforms"], modelContract=recipe["modelContract"],
                        files=recipe["files"])
        catalog = dict(model=dict(model_name="deepseek-v41-toy", source_revision="frozen",
                                  precision="float32"),
                       splitter=dict(kind="DEEPSEEK_V41",
                                     roles=["/deepseek/pipeline/stage/0",
                                            "/deepseek/pipeline/stage/1"]))
        options = dict(maxNewTokens=4, outputMode="TOKEN_STREAMING", useCache=True,
                       sampling={"mode": "Greedy"})
        profile = dict(
            schema="ndnsf-experiment-local-profile-v1", id="deepseek-toy-plan",
            assetRecipe=commit("asset-recipe.json", json.dumps(recipe).encode()),
            catalog=commit("catalog.json", json.dumps(catalog).encode()),
            generationOptions=commit("generation-options.json", json.dumps(options).encode()),
            model=dict(name="deepseek-v41-toy", family="deepseek",
                       repository="deepseek-v41-toy", revision="frozen",
                       precision="float32", quantization="none"),
            budgets=dict(maxPreparedBytes=1 << 30, conversationRetentionMs=600000,
                         requestTimeoutMs=300000, permissionWaitMs=30000, noProgressMs=30000,
                         publicationMarginBytes=1 << 20, storageBytes=1 << 30,
                         bootstrapMs=60000, largeDataImsLimit=64),
            requestIdentities={field: "sha256:" + "a" * 64 for field in
                               ("taskDescriptor", "adapterComposition", "inputLayout")},
            canonicalGraphIdentity="sha256:" + "b" * 64,
            platform={"kind": "host"},
            nodes=[dict(id="local", cpus=8, gpu_devices=["0", "1"])],
            providers=[dict(roles=["/deepseek/pipeline/stage/0"], node="local", gpu_devices=["0"]),
                       dict(roles=["/deepseek/pipeline/stage/1"], node="local", gpu_devices=["1"])],
            fixture=dict(turns=[
                dict(input_tokens=[0, 3, 7], generation=dict(generationId="1" * 32)),
                dict(input_tokens=[0, 3, 7], generation=dict(generationId="2" * 32))],
                expected_committed_prefix=[4, 4]))
        target = root / "profile.json"
        target.write_text(json.dumps(profile))
        manifest_path = root / "asset-manifest.json"
        manifest_path.write_text(json.dumps(manifest))
        return target, manifest_path

    def test_local_profile_plan_validates_inputs_without_writing(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            target, manifest = self.build(root)
            prefix, _, _ = NativePreparationBoundaryTest.fixture_prefix(
                NativePreparationBoundaryTest(), root / "delivery")
            work = root / "work"
            output = io.StringIO()
            with contextlib.redirect_stdout(output), contextlib.redirect_stderr(io.StringIO()):
                result = prepare.main([
                    "--local-profile-file", str(target), "--prefix", str(prefix),
                    "--asset-manifest", str(manifest), "--work-root", str(work),
                    "--namespace", "/portable/local-toy", "--plan"])
            self.assertEqual(result, 0, output.getvalue())
            plan = json.loads(output.getvalue())
            self.assertEqual(plan["profile"], "deepseek-toy-plan")
            self.assertFalse(plan["actors_launched"])
            self.assertFalse(work.exists())


if __name__ == '__main__':
    unittest.main()
