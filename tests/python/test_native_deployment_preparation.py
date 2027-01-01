"""Fresh input preparation rejects bad delivery before creating credentials."""
import contextlib
import hashlib
import importlib.util
import io
import json
import os
import runpy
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
    def test_slurm_image_scan_has_a_separate_bounded_timeout(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            ledger = root / "ledger.json"
            ledger.write_bytes(b'{"schema":1,"files":{}}')
            placement = {"platform": {"sif": "/project/model.sif", "build_record": "record",
                                      "sif_sha256": "sha256:" + "a" * 64},
                         "release": {"prefix": "/opt/native", "manifest": str(ledger)}}
            with patch.object(prepare, "PREPARATION_RESOURCES", ()), \
                    patch.object(prepare, "slurm_image_command", return_value=["read-ledger"]), \
                    patch.object(prepare, "run") as run:
                for options, bounds in [({}, [600, 60]), ({"seconds": 17}, [17, 17])]:
                    run.reset_mock()
                    run.side_effect = ["", ledger.read_bytes()]
                    result = prepare.check_slurm_image_inputs(
                        placement, root, {"TMPDIR": tmp}, **options)
                    self.assertEqual(result, ledger)
                    self.assertEqual([c.kwargs["seconds"] for c in run.call_args_list], bounds)
                    self.assertIn(placement["platform"]["sif_sha256"], run.call_args_list[0].args[0])
                run.reset_mock()
                run.side_effect = ValueError("SIF mismatch")
                with self.assertRaisesRegex(ValueError, "SIF mismatch"):
                    prepare.check_slurm_image_inputs(placement, root, {"TMPDIR": tmp})
                self.assertEqual(run.call_count, 1)

    def test_builtin_layouts_resolve_recipe_from_the_loaded_profile(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            resources = root / "prefix/share/ndnsf"
            resources.mkdir(parents=True)
            (resources / "Experiments").symlink_to(ROOT / "Experiments", target_is_directory=True)
            for name in (prepare.TP_PROFILE, "qwen06b-pp-cpu-distributed", prepare.HYBRID_PROFILE):
                with self.subTest(profile=name), contextlib.redirect_stdout(io.StringIO()) as output, \
                        patch.object(prepare, "reject_ephemeral_work_root"), \
                        patch.object(prepare, "installed_inputs"), \
                        patch.object(prepare, "validate_manifest", return_value={}) as validate, \
                        patch.object(prepare.shutil, "which", return_value="/usr/bin/fake-tool"):
                    self.assertEqual(prepare.main([
                        "--profile", name, "--prefix", str(root / "prefix"),
                        "--asset-manifest", str(root / "assets.json"),
                        "--work-root", str(root / "work"), "--namespace", "/local/test",
                        "--offline", "--plan",
                    ]), 0)
                    self.assertEqual(json.loads(output.getvalue())["profile"], name)
                    self.assertEqual(validate.call_args.args[1], prepare.read_json(
                        ROOT / "Experiments/recipes/qwen3-0.6b-int4.json"))
            self.assertFalse((root / "work").exists())

    def test_benchmark_turns_are_shared_without_changing_layout(self):
        experiments = ROOT / "Experiments"
        workload = experiments / "profiles/qwen06b-tp-benchmark-turns.json"
        for name in (prepare.TP_PROFILE, "qwen06b-pp-cpu-distributed", "qwen06b-single-cpu"):
            with self.subTest(profile=name):
                profile, layout = prepare.load_profile(experiments, name)
                prepare.apply_benchmark_turns(profile, workload)
                self.assertEqual(profile["id"], name)
                self.assertEqual(layout, prepare.load_profile(experiments, name)[1])
                self.assertEqual(len(profile["turns"]), 4)
                self.assertEqual(profile["rendering"]["inputTokens"], [32] * 4)
                self.assertEqual(profile["rendering"]["expectedCommittedPrefix"], [64, 128, 192, 256])
        wired = json.loads((experiments / "profiles/qwen06b-wired-star-cpu.json").read_text())
        prepare.apply_benchmark_turns(wired, workload)
        self.assertEqual(wired["rendering"]["priorTurnSuffix"], "<|im_end|>\n")

    def test_benchmark_turns_reject_mismatched_counts_before_rendering(self):
        profile, _ = prepare.load_profile(ROOT / "Experiments", prepare.TP_PROFILE)
        workload = ROOT / "Experiments/profiles/qwen06b-tp-benchmark-turns.json"
        broken = json.loads(workload.read_text())
        broken["rendering"]["inputTokens"] = [32]
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "turns.json"
            path.write_text(json.dumps(broken))
            with self.assertRaisesRegex(ValueError, "DEPLOYMENT_BENCHMARK_TURNS_INVALID"):
                prepare.apply_benchmark_turns(profile, path)

    def test_policy_keeps_the_layout_out_of_service_authorization(self):
        """Spec 259 T001: DI authorizes on the service grant, not a per-role one.

        The old contract wrote `service/ROLE/<role>` entries, which made a layout
        change require a new Controller policy. Roles are still registered and
        still validated against the signed assignment; they are simply no longer
        part of the permission that selects a stage or rank.
        """
        policy = prepare.policy_text(
            dict(controller='/controller', authority='/authority', requester='/user',
                 provider='/provider'),
            dict(service='/infer', artifact_service='/grant'),
            {'provider': ['umt5-single', '/dit/rank/0']})
        self.assertIn('/infer', policy)
        self.assertNotIn('/infer/ROLE', policy)
        # Any layout, absolute or flat, produces the same permission set: that is
        # what lets one policy cover every layout.
        other = prepare.policy_text(
            dict(controller='/controller', authority='/authority', requester='/user',
                 provider='/provider'),
            dict(service='/infer', artifact_service='/grant'),
            {'provider': ['umt5-single']})
        self.assertEqual(policy, other)

    def test_repo_probe_is_available_to_all_without_granting_other_services(self):
        identities = dict(controller='/controller', authority='/authority', requester='/user',
                          repo='/repository', provider='/worker')
        network = dict(service='/infer', artifact_service='/grant', repo_service='/store')
        policy = prepare.policy_text(identities, network, {'provider': ['one']})
        repo = policy.split('provider-policy { for /repository allow { ', 1)[1].split(' } }', 1)[0]
        self.assertIn('/NDNSF/Network/Probe/v1', repo.splitlines())
        self.assertNotIn('/infer', repo)
        self.assertIn('/store/PROBE', repo.splitlines())
        for identity in identities.values():
            marker = 'user-policy { for ' + identity + ' allow { '
            self.assertEqual(policy.count(marker), 1)
            grants = policy.split(marker, 1)[1].split(' } }', 1)[0].splitlines()
            self.assertEqual(grants.count('/store/PROBE'), 1)
            if identity not in ('/user', '/worker'):
                self.assertEqual(grants, ['/store/PROBE'])
            if identity != '/user':
                self.assertNotIn('/NDNSF/Network/Probe/v1', grants)
                self.assertNotIn('/infer', grants)
        del identities['repo']
        local = prepare.policy_text(identities, network, {'provider': ['one']})
        self.assertNotIn('/repository', local)
        self.assertNotIn('/store/PROBE', local)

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

    def test_hybrid_profile_assigns_every_native_rank_and_preserves_workload(self):
        resources = ROOT / 'Experiments'
        profile, layout = prepare.load_profile(resources, prepare.HYBRID_PROFILE)
        baseline, _ = prepare.load_profile(resources, prepare.TP_PROFILE)
        self.assertEqual(profile['turns'], baseline['turns'])
        self.assertEqual(profile['rendering'], baseline['rendering'])
        self.assertEqual(profile['budgets'], baseline['budgets'])
        recipe = prepare.read_json(resources / 'recipes/qwen3-0.6b-int4.json')['files']
        options = prepare.read_json(resources / profile['generationOptions'])
        catalog = prepare.read_json(resources / profile['catalog'])
        roles = prepare.apply_pipeline_layout(catalog, layout, recipe['canonicalGraph'],
                                              recipe['canonicalWeights'], options)
        split = catalog['splitter']
        first, second = split['roles']
        self.assertEqual(split['tensor_degrees'], [2, 1])
        self.assertEqual(dict(zip(roles, layout['stageProviders'])),
                         {first + '/Tensor/Rank/0': 0, first + '/Tensor/Rank/1': 1,
                          second + '/Tensor/Rank/0': 2})
        self.assertEqual(set(split['rank_artifact_digests_by_role']), {first})
        rank_digests = split['rank_artifact_digests_by_role'][first]
        self.assertEqual(len(rank_digests), 2)
        self.assertEqual(len(set(rank_digests + list(split['artifact_digests_by_role'].values()))), 4)
        self.assertEqual(set(catalog['state_inputs']), {first, second})
        with self.assertRaisesRegex(ValueError, 'DEPLOYMENT_PROFILE_TENSOR_DEGREES_INVALID'):
            prepare.apply_pipeline_layout(catalog, dict(layout, tensorDegrees=[True, 1]),
                                          recipe['canonicalGraph'], recipe['canonicalWeights'],
                                          options)

    def fixture_prefix(self, root, *, prepare_source_cache=False):
        prefix = root / 'prefix'
        ledger = dict(schema=1, files={})
        names = ['bin/' + name for name in prepare.NATIVE_PROGRAMS]
        if prepare_source_cache:
            names.append('bin/di-prepare-model-cache')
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

    def test_source_cache_preparer_requires_matching_installed_identity(self):
        with tempfile.TemporaryDirectory() as tmp:
            prefix, receipt, _ = self.fixture_prefix(Path(tmp), prepare_source_cache=True)
            (prefix / "bin/DistributedRepoServer").unlink()
            with self.assertRaisesRegex(ValueError, "DEPLOYMENT_INSTALL"):
                prepare.installed_inputs(prefix)
            self.assertEqual(prepare.installed_inputs(prefix, prepare_source_cache=True), receipt)
            (prefix / 'bin/di-prepare-model-cache').write_bytes(b'changed executable')
            with self.assertRaisesRegex(ValueError, 'INSTALLED_FILE_MISMATCH.*di-prepare-model-cache'):
                prepare.installed_inputs(prefix, prepare_source_cache=True)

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


class GgufCaptureProfileTest(unittest.TestCase):
    def test_1214_capture_preserves_input_and_validates_before_setup(self):
        recipes = ROOT / "Experiments/recipes"
        renderer = runpy.run_path(str(recipes / "render-deepseek-v41-flash-1214-q1m-profile.py"))
        pipeline = runpy.run_path(str(ROOT / "Experiments/TigerCluster/jobs/spec273/prepare-gguf-pipeline.py"))
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            meta = root / "index.json"
            meta.write_text(json.dumps({"shards": [{"bytes": 100}], "materialIndexDigest": "sha256:" + "4" * 64}))
            bundle = root / "input.bundle"
            output = root / "profile.json"
            argv = ["render", "--prefix", td, "--material-index", str(meta), "--role-index", str(meta),
                    "--metadata", td, "--tokenizer", str(meta), "--input", str(bundle),
                    "--source-manifest", str(meta), "--release-manifest", str(meta),
                    "--topology", str(meta), "--output", str(output)]
            bundle.write_bytes(prepare.encode_native_input_bundle([19923]))
            with patch.object(sys, "argv", argv + ["--prompt-tokens", "1"]):
                renderer["main"]()
            short = json.loads(output.read_text())
            self.assertEqual(short["workload"]["prompt_token_ids"], [19923])
            self.assertNotIn("captureFormat", short["oracle"])

            tokens = list(range(127))
            bundle.write_bytes(prepare.encode_native_input_bundle(tokens))
            args = argv + ["--prompt-tokens", "127", "--context-tokens", "256"]
            with patch.object(sys, "argv", args), self.assertRaises(SystemExit):
                renderer["main"]()
            digest = "sha256:" + "3" * 64
            args += ["--block-position-policy-digest", digest, "--prompt-token-ids", *map(str, tokens)]
            with patch.object(sys, "argv", args):
                renderer["main"]()
            profile = json.loads(output.read_text())
            self.assertEqual(profile["workload"]["prompt_token_ids"], tokens)
            self.assertEqual(profile["oracle"]["positionPolicyDigest"], digest)
            self.assertEqual(profile["oracle"]["captureFormat"], "blocks-v1")

            for case, outputs, independent in ((short, ["first", "repeat"], True),
                                               (profile, ["first"], False)):
                blocks = pipeline["block_capture_prompt_tokens"](case) is not None
                turns, mode = pipeline["request_turns"](root, case["workload"], "options", blocks=blocks)
                self.assertEqual([Path(t["output_file"]).stem for t in turns], outputs)
                self.assertIs(mode, independent)

            # Keep file hashes valid. An unrelated but well-formed token sequence must still fail.
            target = root / "deploy"
            for field, value in (("captureFormat", "other"), ("positionPolicyDigest", "bad"),
                                 ("layerOracle", None), ("vocabularySize", 129281),
                                 ("prompt_tokens", 128), ("prompt_token_ids", [129280] + tokens[1:]),
                                 ("prompt_token_ids", [True] + tokens[1:]),
                                 ("prompt_token_ids", tokens[::-1])):
                with self.subTest(field=field, value=value):
                    invalid = json.loads(output.read_text())
                    section = "workload" if field.startswith("prompt_") else "oracle"
                    invalid[section][field] = value
                    with self.assertRaises(ValueError):
                        pipeline["render"](invalid, target, "unused")
                    self.assertFalse(target.exists())
            profile["stages"][0]["cpu_limits"]["context_tokens"] = 129
            with self.assertRaisesRegex(ValueError, "context_tokens differ"):
                pipeline["render"](profile, target, "unused")
            for stage in profile["stages"]:
                stage["cpu_limits"]["context_tokens"] = 128
            with self.assertRaises(ValueError):
                pipeline["render"](profile, target, "unused")
            self.assertFalse(target.exists())


class LocalProfileProjectionTest(unittest.TestCase):
    def test_transfer_profile_preserves_catalog_index_across_ranked_layout(self):
        stages = ["/stage/0", "/stage/1"]
        layouts = [dict(roles=stages, layer_ranges=[[0, cut], [cut, 6]],
                        tensor_degrees=[2 if cut == 3 else 1, 1]) for cut in (2, 3, 4)]
        catalog = dict(splitter=dict(kind="QWEN", layouts=layouts),
                       source={"digest": "fixture"}, node_mapping={})

        def shapes(source, digest, mapping, roles, ranges, payload, count, *, include_decode):
            self.assertTrue(include_decode)
            row = {"producer_role": roles[0]["role"], "consumer_role": roles[1]["role"],
                   "cut": ranges[0][1]}
            return dict(dependencies=[row], shape_template=dict(dependencies=[dict(row)]))

        with patch("native_qwen_transfer_profile.initial_transfer_profile", shapes):
            profile, = prepare.qwen_transfer_profiles(catalog, "fixture", b"prompt", 4)
        for view in (profile, profile["shape_template"]):
            self.assertEqual([(row["layout_index"], row["cut"]) for row in view["dependencies"]],
                             [(0, 2), (2, 4)])
        self.assertEqual(prepare.declared_qwen_layout_roles(catalog["splitter"]),
                         stages + ["/stage/0/Tensor/Rank/0", "/stage/0/Tensor/Rank/1",
                                   "/stage/1/Tensor/Rank/0"])


    def fixture(self, root, *, platform=None, providers=None, turns=None,
                nodes=None, budgets=None, generation=None, catalog=None, model=None):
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
        catalog = catalog if catalog is not None else dict(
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
            model=model if model is not None else dict(
                name="deepseek-v41-toy", family="deepseek",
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

    def qwen_single_stage(self, *, degree, weights=None):
        base = "/LLM/Pipeline/Stage/0"
        splitter = dict(kind="QWEN", roles=[base], tensor_degrees=[degree])
        if degree > 1:
            splitter["rank_artifact_digests_by_role"] = {base: [
                "sha256:" + hashlib.sha256(f"rank-{rank}".encode()).hexdigest()
                for rank in range(degree)]}
        if weights is not None:
            splitter["tensor_rank_weights_by_role"] = {base: weights}
        return (dict(model=dict(model_name="/Model/Qwen/Toy", source_revision="frozen",
                                precision="float32"),
                     splitter=splitter),
                dict(name="/Model/Qwen/Toy", family="qwen", repository="/Model/Qwen/Toy",
                     revision="frozen", precision="float32", quantization="none"),
                base)

    def test_local_profile_keeps_qwen_pipeline_stage_roles(self):
        path = ROOT / "Experiments/profiles/qwen3-4b-pp2-local/profile.json"
        _, _, catalog, _, roles, projection = prepare.load_local_profile(path)
        self.assertEqual(roles, catalog["splitter"]["roles"])
        self.assertEqual(projection["stage_providers"], [0, 1])

    def test_local_profile_expands_one_qwen_tensor_stage_for_each_degree(self):
        for degree in (2, 3, 4):
            with self.subTest(degree=degree), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp).resolve()
                weights = list(range(1, degree + 1))
                catalog, model, base = self.qwen_single_stage(degree=degree, weights=weights)
                roles = [base + "/Tensor/Rank/" + str(rank) for rank in range(degree)]
                target, _ = self.fixture(
                    root, catalog=catalog, model=model,
                    providers=[dict(roles=[role], node="local", gpu_devices=[str(index)])
                               for index, role in enumerate(roles)])
                _, _, loaded, _, expanded, projection = prepare.load_local_profile(target)
                self.assertEqual(expanded, roles)
                self.assertEqual(loaded["splitter"]["roles"], [base])
                self.assertEqual(loaded["splitter"]["tensor_degrees"], [degree])
                self.assertEqual(loaded["splitter"]["tensor_rank_weights_by_role"],
                                 {base: weights})
                self.assertEqual(projection["stage_providers"], list(range(degree)))
                self.assertEqual([row["roles"] for row in
                                  json.loads(target.read_text())["providers"]],
                                 [[role] for role in roles])

    def test_local_profile_rejects_unsupported_qwen_tensor_degrees(self):
        for degree in (0, True, 1025):
            with self.subTest(degree=degree), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp).resolve()
                catalog, model, base = self.qwen_single_stage(degree=1)
                catalog["splitter"]["tensor_degrees"] = [degree]
                roles = [base]
                target, _ = self.fixture(
                    root, catalog=catalog, model=model,
                    providers=[dict(roles=[role], node="local", gpu_devices=[str(index)])
                               for index, role in enumerate(roles)])
                with self.assertRaisesRegex(ValueError, "SPLITTER_INVALID"):
                    prepare.load_local_profile(target)

    def test_minindn_profile_permits_four_tensor_parallel_providers(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            hosts = ["node-" + str(index) for index in range(4)]
            topology = root / "toy-topology.conf"
            topology.write_text("[nodes]\n" + "".join(host + ": _\n" for host in hosts))
            commitment = dict(path="toy-topology.conf", bytes=topology.stat().st_size,
                              sha256=hashlib.sha256(topology.read_bytes()).hexdigest())
            catalog, model, base = self.qwen_single_stage(degree=4)
            roles = [base + "/Tensor/Rank/" + str(rank) for rank in range(4)]
            target, _ = self.fixture(
                root, catalog=catalog, model=model,
                platform={"kind": "minindn", "topology": commitment},
                providers=[dict(roles=[role], node=host, gpu_devices=["0"])
                           for role, host in zip(roles, hosts)],
                nodes=[dict(id=host, host=host, gpu_devices=["0"]) for host in hosts])
            _, _, _, _, expanded, projection = prepare.load_local_profile(target)
            self.assertEqual(expanded, roles)
            self.assertEqual(projection["platform"], "minindn")
            self.assertEqual(projection["node_order"], hosts)
            self.assertEqual(projection["provider_nodes"], hosts)
            self.assertEqual(projection["stage_providers"], [0, 1, 2, 3])
            self.assertEqual(projection["default_node"], hosts[0])

    def test_final_only_local_profile_has_independent_generation_ids(self):
        with tempfile.TemporaryDirectory() as tmp:
            turns = [dict(input_tokens=[5, 6], generation=dict(generationId=str(i) * 32))
                     for i in range(1, 5)]
            path, profile = self.fixture(Path(tmp), generation={"outputMode": "FULL"}, turns=turns)
            with self.assertRaisesRegex(ValueError, "REQUIRES_INDEPENDENT_TURNS"):
                prepare.load_local_profile(path)
            del profile["fixture"]["expected_committed_prefix"]
            path.write_text(json.dumps(profile))
            *_, projection = prepare.load_local_profile(path)
            self.assertTrue(projection["final_only"])
            capture = {"capture-complete-kv-state": False,
                       "sample-kv-state-values": True, "capture-logits-output": ["logits"]}
            profile["providerCapture"] = {"provider-0": capture}
            path.write_text(json.dumps(profile))
            *_, projection = prepare.load_local_profile(path)
            self.assertTrue(projection["providerCapture"]["provider-0"]["sample-kv-state-values"])
            capture["capture-complete-kv-state"] = True
            path.write_text(json.dumps(profile))
            with self.assertRaisesRegex(ValueError, "PROVIDER_CAPTURE_INVALID"):
                prepare.load_local_profile(path)
            del profile["providerCapture"]
            self.assertEqual([turn["generation_id"] for turn in projection["turns"]],
                             [str(i) * 32 for i in range(1, 5)])
            for override, error in (({"generationId": "2" * 32}, "NOT_DISTINCT"),
                                    ({"generationId": "0" * 32}, "generationId"),
                                    ({"outputMode": "TOKEN_STREAMING"}, "outputMode")):
                turns[0]["generation"] = override
                path.write_text(json.dumps(profile))
                with self.assertRaisesRegex(ValueError, error):
                    prepare.load_local_profile(path)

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
                providers=[dict(roles=["/deepseek/pipeline/stage/0"], node="control", gpu_devices=["0"]),
                           dict(roles=["/deepseek/pipeline/stage/1"], node="worker", gpu_devices=["0"])],
                nodes=[dict(id="control", host="control", gpu_devices=["0"]),
                       dict(id="worker", host="worker", gpu_devices=["0"])])
            *_, projection = prepare.load_local_profile(target)
            self.assertEqual(projection["platform"], "minindn")
            self.assertEqual(projection["topology_source"], topology)
            self.assertEqual(projection["provider_nodes"], ["control", "worker"])
            self.assertEqual(projection["provider_devices"], {"provider-0": ["0"], "provider-1": ["0"]})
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


def fixture_native_command(argv, env, cwd, *, binary=False):
    if argv[1] == "key-gen":
        return b"fixture certificate"
    if argv[1] == "--credential-metadata":
        identity = argv[-1]
        return json.dumps(dict(identity=identity, keyName=identity + "/KEY/key",
                               certificateName=identity + "/KEY/key/issuer/v=1"))
    if argv[1] == "--tokenizer":
        text = Path(argv[argv.index("--text-file") + 1]).read_text()
        digest = argv[argv.index("--tokenizer-digest") + 1]
        return json.dumps(dict(
            tokenIds=[1], decodedText=text, addSpecialTokens=False,
            tensorBundleHex=prepare.encode_native_input_bundle([1]).hex(),
            tokenizerDigest=digest))
    if argv[1] in ("cluster", "-I"):
        return "{}"
    raise AssertionError("unexpected preparation command: " + repr(argv))

def fixture_ed25519_key(openssl, stem, public, env, cwd):
    private = stem.with_suffix(".pem")
    private.write_bytes(b"fixture private key")
    public.write_bytes(b"fixture public key")
    return private, public, prepare.digest(str(stem).encode())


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
                NativePreparationBoundaryTest(), root / "delivery", prepare_source_cache=True)
            work = root / "work"
            cache = root / ".cache/ndnsf-di/models"
            args = ["--local-profile-file", str(target), "--prefix", str(prefix),
                    "--asset-manifest", str(manifest), "--work-root", str(work),
                    "--namespace", "/portable/local-toy", "--plan"]
            for flags in ([], ["--use-repo"]):
                output = io.StringIO()
                with patch.object(Path, "home", return_value=root), contextlib.redirect_stdout(output):
                    self.assertEqual(prepare.main(args + flags), 0)
                plan = json.loads(output.getvalue())
                self.assertEqual(plan["profile"], "deepseek-toy-plan")
                self.assertEqual(plan.get("model_cache_dir"), None if flags else str(cache))
                self.assertFalse(plan["actors_launched"])
                self.assertFalse(cache.exists())
                self.assertFalse(work.exists())

    def test_dynamic_profile_plan_keeps_roster_independent_of_model_roles(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            target, manifest = self.build(root)
            profile = json.loads(target.read_text())
            limits = {"cpus": 2, "limit-memory-mib": 512, "limit-disk-mib": 1024,
                      "limit-nic-mbps": 250, "disk-media": "nvme"}
            profile.update(
                placementMode="dynamic",
                providers=[dict(resources=dict(limits, cpus=cpus)) for cpus in (1, 2, 4)],
                nodes=[dict(id="local", cpus=12)])
            resources = profile["providers"][-1]["resources"]
            resources.update({"onnx-cpu-threads": 4, "limit-cpu-millicores": 3999})
            target.write_text(json.dumps(profile))
            with self.assertRaisesRegex(ValueError, "PROVIDER_RESOURCE_INVALID: provider-2"):
                prepare.load_local_profile(target)
            resources["limit-cpu-millicores"] = 4000
            target.write_text(json.dumps(profile))
            *_, roles, projection = prepare.load_local_profile(target)
            self.assertGreater(len(projection["provider_nodes"]), len(roles))
            self.assertEqual(projection["stage_providers"], [])
            prefix, _, _ = NativePreparationBoundaryTest.fixture_prefix(
                NativePreparationBoundaryTest(), root / "delivery", prepare_source_cache=True)
            work = root / "work"
            cache = root / "model-cache"
            cache.mkdir()
            output = io.StringIO()
            with contextlib.redirect_stdout(output), contextlib.redirect_stderr(io.StringIO()):
                result = prepare.main([
                    "--local-profile-file", str(target), "--prefix", str(prefix),
                    "--asset-manifest", str(manifest), "--work-root", str(work),
                    "--model-cache-dir", str(cache),
                    "--namespace", "/portable/dynamic-toy", "--plan"])
            self.assertEqual(result, 0, output.getvalue())
            plan = json.loads(output.getvalue())
            self.assertEqual(plan["placement_strategy"], "native-observation-aware-v4")
            self.assertEqual(plan["model_cache_dir"], str(cache))
            self.assertEqual([p["resources"]["cpus"] for p in plan["providers"]], [1, 2, 4])
            self.assertEqual(plan["providers"][-1]["resources"]["onnx-cpu-threads"], 4)
            self.assertEqual([p["resources"]["limit-cpu-millicores"] for p in plan["providers"]],
                             [1000, 2000, 4000])
            self.assertTrue(all("roles" not in p for p in plan["providers"]))
            self.assertFalse(work.exists())
            self.assertEqual(list(cache.iterdir()), [])

            provider = profile["providers"][0]
            for lease in (True, 999, "120000", profile["budgets"]["requestTimeoutMs"] + 1):
                provider["resources"]["admission-lease-ttl-ms"] = lease
                target.write_text(json.dumps(profile))
                with self.assertRaisesRegex(ValueError, "PROVIDER_LEASE_INVALID: provider-0"):
                    prepare.load_local_profile(target)
            del provider["resources"]["admission-lease-ttl-ms"]
            provider["roles"] = [roles[0]]
            target.write_text(json.dumps(profile))
            with self.assertRaisesRegex(ValueError, "FIELDS_INVALID: providers"):
                prepare.load_local_profile(target)
            del provider["roles"]
            provider["resources"].pop("limit-nic-mbps")
            target.write_text(json.dumps(profile))
            with self.assertRaisesRegex(ValueError, "FIELDS_INVALID: providers.resources"):
                prepare.load_local_profile(target)

    def test_local_deployment_renders_fixed_and_dynamic_provider_contracts(self):
        from qwen_catalog_layout import SCHEMA

        for mode in ("fixed", "fixed-provisioned", "dynamic", "dynamic-qwen", "dynamic-slurm"):
            with self.subTest(mode=mode), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp).resolve()
                target, manifest = self.build(root)
                profile = json.loads(target.read_text())
                profile["providerSigning"] = "rsa"
                limits = {"limit-memory-mib": 512, "limit-disk-mib": 1024,
                          "limit-nic-mbps": 250, "nic-interface": "p0-eth0", "disk-media": "nvme"}
                if mode.startswith("dynamic"):
                    profile["placementMode"] = "dynamic"
                    profile["placementScoreMode"] = "network-only"
                    profile["providers"] = [
                        dict(resources=dict(limits, cpus=cpus)) for cpus in (1, 2, 3)]
                elif mode == "fixed-provisioned":
                    for cpus, provider in enumerate(profile["providers"], start=1):
                        provider["resources"] = dict(limits, cpus=cpus)
                    profile["providers"].append(dict(roles=[], resources=dict(limits, cpus=3)))
                catalog_path = root / "catalog.json"
                catalog = json.loads(catalog_path.read_text())
                catalog["schema"] = SCHEMA
                catalog["node_mapping"] = {"layer-0": [0], "layer-1": [1]}
                graph_identity = profile["canonicalGraphIdentity"]
                catalog.setdefault("source", {})["canonical_graph_digest"] = graph_identity
                catalog["model"].update(
                    graph_digest=graph_identity,
                    content_digest="sha256:" + "c" * 64)
                catalog["recipe"] = dict(max_source_bytes=1024, max_assembled_bytes=2048,
                                         artifact_profile_digest="sha256:" + "d" * 64)
                if mode == "dynamic-qwen":
                    profile["providers"][0]["resources"]["admission-lease-ttl-ms"] = 120000
                    profile["model"]["family"] = "qwen"
                    catalog["splitter"] = {"kind": "QWEN", "layouts": [
                        {"roles": ["/PP/0", "/PP/1"], "tensor_degrees": [1, 1]},
                        {"roles": ["/Hybrid/0", "/Hybrid/1"], "tensor_degrees": [1, 2]},
                    ]}
                catalog_path.write_text(json.dumps(catalog))
                profile["catalog"].update(bytes=catalog_path.stat().st_size,
                                          sha256=prepare.file_digest(catalog_path))
                target.write_text(json.dumps(profile))
                profile, recipe, catalog, options, roles, projection = prepare.load_local_profile(target)
                placement = None
                if mode == "dynamic-slurm":
                    placement_path = root / "placement.json"
                    placement_path.write_text(json.dumps({
                        "platform": {"kind": "slurm-apptainer", "slurm": {"gpu": {"count": 1}}},
                        "release": {"prefix": "/opt/ndnsf-di/current"},
                        "nodes": [
                            dict(id=node, host=node, cpus=8, gpu_devices=["allocated:0"])
                            for node in ("control", "worker")],
                        "provider_slots": [[1, 0], [0, -1], [1, -1]],
                        "model_input": {"mode": "source"},
                    }))
                    placement = prepare.load_slurm_placement(placement_path)
                    projection = prepare.apply_slurm_multi_node_projection(projection, placement)
                assets = {label: root / row["path"] for label, row in recipe["files"].items()}
                prefix, receipt, _ = NativePreparationBoundaryTest.fixture_prefix(
                    NativePreparationBoundaryTest(), root / "delivery")
                work = root / "work"
                work.mkdir()
                with contextlib.ExitStack() as mocks:
                    mocks.enter_context(patch.object(prepare, "run", side_effect=fixture_native_command))
                    mocks.enter_context(patch.object(prepare, "ed25519_key", side_effect=fixture_ed25519_key))
                    output = prepare.prepare(
                        profile, None, recipe, assets, manifest, prefix, work, "/toy",
                        receipt, "ndnsec", "openssl", {}, root, "python3", {}, placement=placement,
                        explicit_inputs=(catalog, options, roles), local_projection=projection)
                config = json.loads(output.read_text())
                requester = config["requester"]
                self.assertEqual(requester["catalog"]["model"]["graph_digest"], graph_identity)
                if mode == "dynamic-qwen":
                    self.assertEqual(roles, ["/PP/0", "/PP/1", "/Hybrid/0/Tensor/Rank/0",
                                             "/Hybrid/1/Tensor/Rank/0", "/Hybrid/1/Tensor/Rank/1"])
                    self.assertEqual(requester["catalog"]["splitter"], catalog["splitter"])
                if mode == "dynamic":
                    bad_catalog = json.loads(catalog_path.read_text())
                    bad_catalog["model"]["graph_digest"] = "sha256:" + "e" * 64
                    rejected = root / "rejected"
                    rejected.mkdir()
                    with self.assertRaisesRegex(ValueError, "DeepSeek source graph identity"):
                        prepare.prepare(
                            profile, None, recipe, assets, manifest, prefix, rejected, "/toy",
                            receipt, "ndnsec", "openssl", {}, root, "python3", {},
                            explicit_inputs=(bad_catalog, options, roles), local_projection=projection)
                providers = [actor for actor in config["actors"] if actor["kind"] == "provider"]
                identities = [actor["identity"] for actor in providers]
                if mode == "dynamic-slurm":
                    by_id = {actor["id"]: actor for actor in config["actors"]}
                    self.assertEqual(by_id["repo"]["node"], "control")
                    self.assertEqual(requester["model_input"]["mode"], "source")
                    self.assertEqual(requester["model_input"]["repo_target"]["repo_node"],
                                     by_id["repo"]["identity"])
                    self.assertTrue(any(row["from"] == "worker" and row["to"] == "control" and
                                        row["prefix"] == by_id["repo"]["identity"]
                                        for row in config["network"]["routes"]))
                    self.assertEqual([actor["node"] for actor in providers],
                                     ["worker", "control", "worker"])
                    self.assertEqual([actor["parameters"]["offer-backend"] for actor in providers],
                                     ["onnxruntime-cuda", "onnxruntime-cpu", "onnxruntime-cpu"])
                self.assertEqual(requester["request"]["provider_names"], identities)
                self.assertEqual(len({actor["credential_home"] for actor in providers}), len(providers))
                if mode.startswith("dynamic"):
                    self.assertNotIn("fixed_placement", requester)
                    self.assertEqual(requester["request"]["placement_strategy"], "native-observation-aware-v4")
                    self.assertEqual(requester["request"]["max_candidates"], 2)
                    self.assertEqual(requester["request"]["placement_score_mode"], "network-only")
                else:
                    self.assertNotIn("placement_strategy", requester["request"])
                    self.assertEqual(requester["fixed_placement"]["role_providers"],
                                     dict(zip(roles, identities)))
                    if mode == "fixed-provisioned":
                        self.assertEqual(len(providers), len(roles) + 1)
                        self.assertNotIn(identities[-1], requester["fixed_placement"][
                            "role_providers"].values())
                if mode != "fixed":
                    tokenizer_digest = "sha256:" + recipe["files"]["tokenizer"]["sha256"]
                    self.assertEqual(requester["catalog"]["publication"]["tokenizer_digest"],
                                     tokenizer_digest)
                    self.assertEqual(requester["request"]["tokenizer_file"], str(assets["tokenizer"]))
                    self.assertEqual(requester["request"]["tokenizer_digest"], tokenizer_digest)

                    self.assertEqual([actor["resources"]["cpus"] for actor in providers],
                                     list(range(1, len(providers) + 1)))
                    for i, actor in enumerate(providers):
                        expected = 120000 if mode == "dynamic-qwen" and i == 0 else None
                        self.assertEqual(actor["parameters"].get("admission-lease-ttl-ms"), expected)
                        self.assertNotIn("roles", actor["parameters"])
                        self.assertTrue(actor["parameters"]["selection-provisioned"])
                        self.assertEqual(actor["parameters"]["limit-nic-mbps"], 250)
                        self.assertEqual(actor["parameters"]["nic-interface"], "p0-eth0")
                        registry_path = (Path(actor["parameters"]["grant-authority-public-key"]).parent
                                         / "trust-root-registry-v1.json")
                        registry = json.loads(registry_path.read_text())
                        self.assertEqual(registry["artifactPolicyAuthority"]["acceptedModelFamilies"],
                                         [requester["catalog"]["model"]["model_name"]])
                    policy = Path(config["security"]["controller_policy"]).read_text()
                    self.assertEqual(policy.count("/Inference/Control/Lease"), len(providers) + 1)
                else:
                    self.assertEqual([actor["parameters"]["roles"] for actor in providers], roles)


class SourceCacheRepoOmissionTest(unittest.TestCase):
    """Cover the local source directory and explicit Repo modes."""

    def qwen_inputs(self, resources, *, degree=2, weights=None):
        from qwen_catalog_layout import SCHEMA, planning_graph_digest
        base = "/LLM/Pipeline/Stage/0"
        identity = planning_graph_digest("/Model/Qwen/Toy", "frozen", "float32", [[0, 2]])
        splitter = dict(kind="QWEN", roles=[base], layer_ranges=[[0, 2]],
                        tensor_degrees=[degree],
                        artifact_digests_by_role={base: "sha256:" + "e" * 64},
                        weight_bytes_by_role={base: 1},
                        resources_by_role={base: dict(backends=["onnxruntime"])},
                        input_ingress_role=base, result_egress_role=base)
        if degree > 1:
            splitter["rank_artifact_digests_by_role"] = {base: [
                "sha256:" + hashlib.sha256(f"rank-{rank}".encode()).hexdigest()
                for rank in range(degree)]}
        if weights is not None:
            splitter["tensor_rank_weights_by_role"] = {base: weights}
        catalog = dict(
            schema=SCHEMA,
            model=dict(model_name="/Model/Qwen/Toy", source_revision="frozen",
                       precision="float32", quantization_subtype="weight_only_int4",
                       graph_digest=identity, content_digest="sha256:" + "c" * 64),
            node_mapping={"layer-0": [0], "layer-1": [1]},
            recipe=dict(max_source_bytes=1024, max_assembled_bytes=2048,
                        artifact_profile_digest="sha256:" + "d" * 64),
            splitter=splitter)
        options = dict(maxNewTokens=2, outputMode="TOKEN_STREAMING", useCache=True,
                       sampling={"mode": "Greedy"})
        (resources / "catalog.json").write_text(json.dumps(catalog))
        (resources / "options.json").write_text(json.dumps(options))
        (resources / "topology.conf").write_text(
            "[nodes]\ncontrol: _\nworker: _\n[links]\ncontrol:worker delay=0.05ms\n")
        return catalog, options, identity, base

    def builtin_profile(self, *, wired):
        profile = dict(
            schema="ndnsf-experiment-profile-v1",
            id=prepare.WIRED_TP if wired else "qwen06b-toy-tp-cpu",
            providerSigning="rsa", backend="onnxruntime-cpu",
            catalog="catalog.json", generationOptions="options.json",
            topology="topology.conf", canonicalGraphIdentity=None,
            model=dict(name="/Model/Qwen/Toy", family="qwen", repository="/Model/Qwen/Toy",
                       revision="frozen", precision="float32",
                       quantization="weight_only_int4"),
            budgets=dict(maxPreparedBytes=1 << 30, conversationRetentionMs=600000,
                         requestTimeoutMs=300000, permissionWaitMs=30000,
                         noProgressMs=30000, publicationMarginBytes=1 << 20,
                         storageBytes=1 << 30, bootstrapMs=60000, largeDataImsLimit=64,
                         journalBytes=1 << 20),
            requestIdentities={field: "sha256:" + "a" * 64 for field in
                               ("taskDescriptor", "adapterComposition", "inputLayout")},
            turns=["first", "next"],
            rendering=dict(userPrefix="", priorTurnSuffix="", assistantSuffix="",
                           inputTokens=[1, 1], maxNewTokens=[2, 2],
                           expectedCommittedPrefix=[3, 5], addSpecialTokens=False,
                           bos="none", sampling="Greedy"),
            providerDevices=[[], []])
        if wired:
            profile.update(providers=2, nodes=["control", "worker"],
                           actorNodes={"controller": "control", "authority": "control",
                                       "requester": "control", "repo": "control",
                                       "provider-0": "control", "provider-1": "worker"})
        else:
            profile.update(providerNodes=["control", "worker"])
        return profile

    def prepare_once(self, root, *, mode, model_cache, degree=2, weights=None):
        if mode == "local":
            target, manifest = LocalProfilePlanEntryTest.build(
                LocalProfilePlanEntryTest(), root)
            catalog, options, identity, base = self.qwen_inputs(
                root, degree=degree, weights=weights)
            profile = json.loads(target.read_text())
            roles = [base + "/Tensor/Rank/" + str(rank) for rank in range(degree)]
            profile["catalog"] = dict(
                path="catalog.json", bytes=(root / "catalog.json").stat().st_size,
                sha256=hashlib.sha256((root / "catalog.json").read_bytes()).hexdigest())
            profile["generationOptions"] = dict(
                path="options.json", bytes=(root / "options.json").stat().st_size,
                sha256=hashlib.sha256((root / "options.json").read_bytes()).hexdigest())
            profile["canonicalGraphIdentity"] = identity
            profile["model"] = dict(name="/Model/Qwen/Toy", family="qwen",
                                    repository="/Model/Qwen/Toy", revision="frozen",
                                    precision="float32", quantization="weight_only_int4")
            profile["providers"] = [
                dict(roles=[role], node="local", gpu_devices=[str(index)])
                for index, role in enumerate(roles)]
            profile["nodes"] = [dict(id="local", cpus=8,
                                     gpu_devices=[str(index) for index in range(degree)])]
            target.write_text(json.dumps(profile))
            profile, recipe, catalog, options, roles, projection = prepare.load_local_profile(target)
            assets = {label: root / row["path"] for label, row in recipe["files"].items()}
            explicit, layout, resources = (catalog, options, roles), None, root
        else:
            _, manifest = LocalProfilePlanEntryTest.build(LocalProfilePlanEntryTest(), root)
            recipe = json.loads((root / "asset-recipe.json").read_text())
            resources = root / "resources"
            resources.mkdir()
            catalog, options, identity, _ = self.qwen_inputs(resources)
            profile = self.builtin_profile(wired=mode == "wired")
            profile["canonicalGraphIdentity"] = identity
            assets = {label: root / row["path"] for label, row in recipe["files"].items()}
            explicit, layout, projection = None, None, None
        prefix, receipt, _ = NativePreparationBoundaryTest.fixture_prefix(
            NativePreparationBoundaryTest(), root / "delivery")
        work = root / "work"
        work.mkdir()
        with contextlib.ExitStack() as mocks:
            mocks.enter_context(patch.object(prepare, "run", side_effect=fixture_native_command))
            mocks.enter_context(patch.object(prepare, "ed25519_key", side_effect=fixture_ed25519_key))
            output = prepare.prepare(
                profile, layout, recipe, assets, manifest, prefix, work, "/toy",
                receipt, "ndnsec", "openssl", {}, resources,
                "python3", {}, model_cache=model_cache, explicit_inputs=explicit,
                local_projection=projection)
        return json.loads(output.read_text()), work

    def assert_no_repo(self, config, work, model_cache):
        ids = [actor["id"] for actor in config["actors"]]
        self.assertNotIn("repo", ids)
        self.assertNotIn("repo_service", config["network"])
        self.assertEqual(config["requester"]["model_input"], model_cache)
        self.assertFalse((work / "credentials/repo").exists())
        policy = Path(config["security"]["controller_policy"]).read_text()
        self.assertNotIn("/repo-service", policy)
        self.assertNotIn("/toy/repo", policy)
        trust = Path(config["security"]["trust_schema"]).read_text()
        self.assertNotIn("/toy/repo", trust)
        for route in config["network"].get("routes", []):
            self.assertNotEqual(route["prefix"], "/toy/repo")
        for actor in config["actors"]:
            if actor["kind"] == "provider":
                self.assertEqual(actor["parameters"]["cache-compatibility-source-dir"],
                                 model_cache["source_directory"])

    def test_local_source_cache_omits_repo_actor_grants_and_service(self):
        for mode in ("local", "built-in", "wired"):
            with self.subTest(mode=mode), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp).resolve()
                cache = root / "model-cache"
                cache.mkdir()
                model_cache = dict(mode="source-cache", source_directory=str(cache),
                                   source_namespace="sha256:" + "f" * 64)
                config, work = self.prepare_once(root, mode=mode, model_cache=model_cache)
                self.assert_no_repo(config, work, model_cache)
                self.assertEqual(len([actor for actor in config["actors"]
                                      if actor["kind"] == "provider"]), 2)

    def test_local_catalog_tensor_rank_weights_need_no_cli_option(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            cache = root / "model-cache"
            cache.mkdir()
            model_cache = dict(mode="source-cache", source_directory=str(cache),
                               source_namespace="sha256:" + "f" * 64)
            config, _ = self.prepare_once(
                root, mode="local", model_cache=model_cache, degree=3,
                weights=[3, 3, 2])
            base = "/LLM/Pipeline/Stage/0"
            splitter = config["requester"]["catalog"]["splitter"]
            self.assertEqual(splitter["tensor_rank_weights_by_role"],
                             {base: [3, 3, 2]})
            # Two-layer fixture, including overlap during a TP rank switch.
            self.assertEqual([actor["parameters"]["runner-cache-entries"]
                              for actor in config["actors"] if actor["kind"] == "provider"],
                             [16, 16, 16])
            provider_roles = sorted(
                role for actor in config["actors"] if actor["kind"] == "provider"
                for role in actor["parameters"]["roles"].split(","))
            self.assertEqual(provider_roles,
                             [base + "/Tensor/Rank/" + str(rank) for rank in range(3)])

    def test_local_repo_source_still_keeps_repo_actor_and_service(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            config, work = self.prepare_once(root, mode="local", model_cache=None)
            ids = [actor["id"] for actor in config["actors"]]
            self.assertIn("repo", ids)
            self.assertEqual(config["network"]["repo_service"], "/toy/repo-service")
            model_input = config["requester"]["model_input"]
            self.assertEqual(model_input["mode"], "source")
            self.assertEqual(model_input["repo_target"]["repo_node"], "/toy/repo")
            self.assertTrue((work / "credentials/repo").is_dir())
            policy = Path(config["security"]["controller_policy"]).read_text()
            self.assertIn("/toy/repo-service", policy)


class SingleNodeSlurmProjectionTest(LocalProfilePlanEntryTest):
    """One allocation node, two Providers on distinct allocation GPUs."""

    def placement(self, root, *, gpu_count=2, slurm=None, nodes=None,
                  providers=None, extra=None):
        cache = root / "source-cache"
        cache.mkdir(exist_ok=True)
        (cache / "cache-identity.json").write_text("{}")
        (root / "install.json").write_text("{}")
        scheduler = dict(partition="bigTiger", account="devs", wallTime="00:30:00",
                         memory="16G", nodes=1, tasksPerNode=1, cpusPerTask=8,
                         gpu=dict(count=gpu_count, type="h100_80gb"))
        if slurm is not None:
            scheduler.update(slurm)
        placement = dict(
            platform=dict(kind="slurm-apptainer", apptainer="/usr/bin/apptainer",
                          sif=str(root / "candidate.sif"),
                          sif_sha256="sha256:" + "c" * 64,
                          build_record=str(root / "build-record.json"),
                          slurm=scheduler),
            release=dict(prefix="/opt/ndnsf-di/current",
                         manifest=str(root / "install.json")),
            nodes=nodes if nodes is not None else [
                dict(id="tiger", host="itiger05", cpus=8,
                     gpu_devices=["allocated:0", "allocated:1"])],
            providers=providers if providers is not None else [
                dict(id="provider-0", gpu_devices=["allocated:0"]),
                dict(id="provider-1", gpu_devices=["allocated:1"])],
            model_input=dict(mode="source-cache", source_directory=str(cache),
                             source_namespace="sha256:" + "d" * 64))
        if extra is not None:
            placement.update(extra)
        target = root / "placement.json"
        target.write_text(json.dumps(placement))
        return target, placement

    def projection(self, root):
        target, _ = self.build(root)
        *_, projection = prepare.load_local_profile(target)
        return projection

    def test_mps_projects_dynamic_providers_to_one_allocated_gpu(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            rows = [dict(id=f"provider-{i}", gpu_devices=["allocated:0"],
                         active_threads_percent=50, device_memory_mib=6144) for i in range(2)]
            path, placement = self.placement(
                root, slurm={"gpu": {"type": "rtx_5000", "count": 1}},
                nodes=[dict(id="tiger", host="itiger08", cpus=8,
                            gpu_devices=["allocated:0"])], providers=rows, extra={"mps": True})
            admitted = prepare.load_slurm_placement(path)
            projection = self.projection(root)
            projection["placement_mode"] = "dynamic"
            projected = prepare.apply_slurm_single_node_projection(projection, admitted)
            self.assertTrue(projected["allow_sharing"])
            self.assertEqual(projected["provider_devices"],
                             {row["id"]: ["allocated:0"] for row in rows})
            config = dict(nodes=[dict(node) for node in placement["nodes"]],
                          network={}, actors=[dict(id=row["id"], kind="provider",
                                                   resources={}, parameters={}) for row in rows])
            prepare.apply_slurm_single_node_placement(config, admitted)
            for actor in config["actors"]:
                self.assertEqual(actor["resources"]["mps_active_thread_percentage"], 50)
                self.assertEqual(actor["parameters"]["limit-device-memory-mib"], 6144)
                self.assertTrue(actor["resources"]["allow_sharing"])
            placement["providers"][0]["active_threads_percent"] = 51
            path.write_text(json.dumps(placement))
            with self.assertRaisesRegex(ValueError, "MPS_DEVICE_BUDGET"):
                prepare.load_slurm_placement(path)

    def test_single_node_plan_binds_two_providers_to_distinct_allocation_gpus(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            profile, manifest = self.build(root)
            placement_path, placement = self.placement(root)
            loaded = prepare.load_slurm_placement(placement_path)
            self.assertTrue(prepare.single_node_slurm_placement(loaded))
            projection = prepare.apply_slurm_single_node_projection(
                self.projection(root), loaded)
            self.assertEqual(projection["provider_devices"],
                             {"provider-0": ["allocated:0"],
                              "provider-1": ["allocated:1"]})
            self.assertEqual(projection["provider_nodes"], ["tiger", "tiger"])
            self.assertEqual(projection["node_order"], ["tiger"])
            self.assertEqual(projection["default_node"], "tiger")
            self.assertEqual(projection["actor_nodes"], {})
            self.assertEqual(projection["nodes"],
                             [dict(id="tiger", host="itiger05", cpus=8,
                                   gpu_devices=["allocated:0", "allocated:1"])])
            # The frozen two-turn token fixture is unchanged by the Slurm bind.
            self.assertEqual(len(projection["turns"]), 2)
            self.assertEqual([turn["input_tokens"] for turn in projection["turns"]],
                             [[0, 3, 7], [0, 3, 7]])
            prefix, _, _ = NativePreparationBoundaryTest.fixture_prefix(
                NativePreparationBoundaryTest(), root / "delivery")
            work = root / "work"
            output = io.StringIO()
            with patch.object(prepare, "reject_ephemeral_work_root"), \
                    contextlib.redirect_stdout(output), \
                    contextlib.redirect_stderr(io.StringIO()):
                result = prepare.main([
                    "--local-profile-file", str(profile),
                    "--slurm-placement", str(placement_path),
                    "--prefix", str(prefix), "--asset-manifest", str(manifest),
                    "--work-root", str(work),
                    "--namespace", "/portable/single-node-toy", "--plan"])
            self.assertEqual(result, 0, output.getvalue())
            self.assertEqual(json.loads(output.getvalue())["profile"], "deepseek-toy-plan")
            self.assertFalse(work.exists())

    def test_slurm_placement_rejects_local_model_material_before_writes(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            profile, manifest = self.build(root)
            placement_path, _ = self.placement(root)
            work = root / "work"
            cache = root / "cache"
            cache.mkdir()
            arguments = [
                "--local-profile-file", str(profile), "--slurm-placement", str(placement_path),
                "--prefix", str(root), "--asset-manifest", str(manifest),
                "--work-root", str(work), "--namespace", "/portable/single-node-toy"]
            for flags in (["--use-repo"], ["--model-cache-dir", str(cache)]):
                for mode in ([], ["--plan"]):
                    with self.subTest(flags=flags, mode=mode):
                        errors = io.StringIO()
                        with contextlib.redirect_stderr(errors):
                            result = prepare.main(arguments + flags + mode)
                        self.assertEqual(result, 2)
                        self.assertIn("DEPLOYMENT_SLURM_MODEL_INPUT_FROM_PLACEMENT",
                                      errors.getvalue())
                        self.assertFalse(work.exists())
                        self.assertEqual(list(cache.iterdir()), [])

    def test_single_node_config_apply_keeps_devices_disjoint_and_exclusive(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            self.build(root)
            _, placement = self.placement(root)
            config = dict(
                platform=placement["platform"], release=placement["release"],
                nodes=[dict(id="tiger", host="itiger05", cpus=8,
                            gpu_devices=["allocated:0", "allocated:1"],
                            nfd=dict(mode="managed", socket=str(root / "tiger.sock"),
                                     address="127.0.0.1", port=6363))],
                actors=[
                    dict(id="controller", kind="controller", node="tiger",
                         identity="/run/controller",
                         resources=dict(cpus=1, gpu_devices=[], allow_sharing=True),
                         parameters={}),
                    dict(id="provider-0", kind="provider", node="tiger",
                         identity="/run/provider-0",
                         resources=dict(cpus=1, gpu_devices=["0"], allow_sharing=True),
                         parameters={}),
                    dict(id="provider-1", kind="provider", node="tiger",
                         identity="/run/provider-1",
                         resources=dict(cpus=1, gpu_devices=["1"], allow_sharing=True),
                         parameters={})],
                network=dict(group="/run/group",
                             routes=[dict(from_node="tiger", to_node="tiger",
                                          prefix="/run/group")]))
            config["network"].pop("routes")
            prepare.apply_slurm_single_node_placement(config, placement)
            self.assertEqual(config["release"], placement["release"])
            self.assertEqual(config["network"]["routes"], [])
            for actor in config["actors"]:
                self.assertEqual(actor["node"], "tiger")
                self.assertFalse(actor["resources"]["allow_sharing"])
            providers = {actor["id"]: actor for actor in config["actors"]}
            self.assertEqual(providers["provider-0"]["resources"]["gpu_devices"],
                             ["allocated:0"])
            self.assertEqual(providers["provider-1"]["resources"]["gpu_devices"],
                             ["allocated:1"])
            self.assertEqual(providers["provider-0"]["parameters"]["offer-backend"],
                             "onnxruntime-cuda")
            self.assertEqual(providers["provider-1"]["parameters"]["offer-backend"],
                             "onnxruntime-cuda")
            self.assertEqual(providers["controller"]["resources"]["gpu_devices"], [])
            config["nodes"][0]["host"] = "itiger06"
            with self.assertRaisesRegex(ValueError, "NODE_MISMATCH"):
                prepare.apply_slurm_single_node_placement(config, placement)

    def test_single_node_placement_rejects_invalid_or_shared_devices(self):
        def shared_card(placement):
            placement["providers"][1]["gpu_devices"] = ["allocated:0"]

        def host_device(placement):
            placement["providers"][0]["gpu_devices"] = ["0"]

        def beyond_reservation(placement):
            placement["providers"][1]["gpu_devices"] = ["allocated:2"]

        def one_gpu(placement):
            placement["platform"]["slurm"]["gpu"]["count"] = 1

        def two_nodes(placement):
            placement["nodes"].append(dict(id="tiger2", host="itiger06", cpus=8,
                                           gpu_devices=[]))

        def wrong_scheduler_nodes(placement):
            placement["platform"]["slurm"]["nodes"] = 2

        def undeclared_node_device(placement):
            placement["nodes"][0]["gpu_devices"] = ["allocated:0"]

        def duplicate_provider(placement):
            placement["providers"][1]["id"] = "provider-0"

        def two_devices_per_provider(placement):
            placement["providers"][0]["gpu_devices"] = ["allocated:0", "allocated:1"]

        def legacy_turns(placement):
            placement["turns"] = ["first", "next"]

        cases = [(shared_card, "DEVICE_REUSED"),
                 (host_device, "DEVICE_INVALID"),
                 (beyond_reservation, "DEVICE_INVALID"),
                 (one_gpu, "PLACEMENT_INVALID"),
                 (two_nodes, "PLACEMENT_INVALID"),
                 (wrong_scheduler_nodes, "PLACEMENT_INVALID"),
                 (undeclared_node_device, "PLACEMENT_INVALID"),
                 (duplicate_provider, "PROVIDERS_INVALID"),
                 (two_devices_per_provider, "PROVIDERS_INVALID"),
                 (legacy_turns, "FIELDS_INVALID")]
        for mutate, message in cases:
            with self.subTest(message=message), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp).resolve()
                placement_path, placement = self.placement(root)
                mutate(placement)
                placement_path.write_text(json.dumps(placement))
                with self.assertRaisesRegex(ValueError, message):
                    prepare.load_slurm_placement(placement_path)

    def test_single_node_contract_requires_matching_profile_and_two_frozen_turns(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            profile, manifest = self.build(root)
            prefix, _, _ = NativePreparationBoundaryTest.fixture_prefix(
                NativePreparationBoundaryTest(), root / "delivery")
            placement_path, placement = self.placement(root)
            work = root / "work"

            def run(arguments):
                errors = io.StringIO()
                with patch.object(prepare, "reject_ephemeral_work_root"), \
                        contextlib.redirect_stderr(errors):
                    result = prepare.main([*arguments, "--prefix", str(prefix),
                        "--asset-manifest", str(manifest), "--work-root", str(work),
                        "--namespace", "/portable/single-node-toy"])
                return result, errors.getvalue()

            # A single-node projection is not the legacy rendered-turn form.
            result, errors = run(["--profile-file", str(root / "explicit.json"),
                                  "--slurm-placement", str(placement_path)])
            self.assertEqual(result, 2)
            self.assertIn("REQUIRES_TWO_NODE_SLURM_PLACEMENT", errors)
            # The frozen-token profile cannot use the legacy cache-and-rendered-turn mode.
            two_node = dict(placement, nodes=[
                dict(id="a", host="itiger05", gpu_devices=["allocated:0"]),
                dict(id="b", host="itiger06", gpu_devices=["allocated:0"])],
                platform=dict(placement["platform"],
                              slurm=dict(placement["platform"]["slurm"],
                                         nodes=2, gpu=dict(count=1, type="h100_80gb"))))
            two_node.pop("providers")
            two_node["turns"] = ["first", "next"]
            two_node_path = root / "two-node.json"
            two_node_path.write_text(json.dumps(two_node))
            result, errors = run(["--local-profile-file", str(profile),
                                  "--slurm-placement", str(two_node_path)])
            self.assertEqual(result, 2)
            self.assertIn("REQUIRES_REPO_SOURCE_AND_PROFILE_TURNS", errors)
            # The built-in profiles cannot express per-Provider allocation devices.
            result, errors = run(["--profile", "qwen06b-tp-cpu",
                                  "--slurm-placement", str(placement_path)])
            self.assertEqual(result, 2)
            self.assertIn("REQUIRES_LOCAL_PROFILE", errors)
            # The frozen token fixture must still be exactly two complete turns.
            data = json.loads(profile.read_text())
            data["fixture"]["turns"].append(dict(
                input_tokens=[0], generation=dict(generationId="3" * 32)))
            profile.write_text(json.dumps(data))
            result, errors = run(["--local-profile-file", str(profile),
                                  "--slurm-placement", str(placement_path)])
            self.assertEqual(result, 2)
            self.assertIn("REQUIRES_TWO_FROZEN_TURNS", errors)
            data["fixture"]["turns"] = data["fixture"]["turns"][:2]
            data["fixture"]["turns"][1].pop("input_tokens")
            profile.write_text(json.dumps(data))
            result, errors = run(["--local-profile-file", str(profile),
                                  "--slurm-placement", str(placement_path)])
            self.assertEqual(result, 2)
            self.assertIn("FIELDS_INVALID: fixture.turns", errors)
            data["fixture"]["turns"][1]["input_tokens"] = []
            profile.write_text(json.dumps(data))
            result, errors = run(["--local-profile-file", str(profile),
                                  "--slurm-placement", str(placement_path)])
            self.assertEqual(result, 2)
            self.assertIn("TOKENS_INVALID", errors)
            self.assertFalse(work.exists())


class SingleProviderGpuProjectionTest(unittest.TestCase):
    """A-route bounded component: one Provider on one exclusive Slurm GPU."""

    ROLE = "/deepseek/spec272/realcomp/pipeline/full"
    RESOURCE_PROFILE = dict(weight_bytes=23622320128, workspace_bytes=30064771072,
                            kv_bytes=8388608, activation_bytes=8388608,
                            transient_bytes=8589934592, safety_margin=1.1)
    # int((22 GiB + 28 GiB + 8 MiB + 8 MiB + 8 GiB) * 1.1) == int(sum * 1.1)
    PEAK_BYTES = 68523183308
    PEAK_MIB = 65349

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
        catalog = dict(
            model=dict(model_name="deepseek-v41-toy", source_revision="frozen",
                       precision="float32"),
            splitter=dict(kind="DEEPSEEK_V41", roles=[self.ROLE],
                          resources_by_role={self.ROLE: dict(
                              backends=["onnxruntime"], **self.RESOURCE_PROFILE)}))
        options = dict(maxNewTokens=2, outputMode="TOKEN_STREAMING", useCache=True,
                       sampling={"mode": "Greedy"})
        profile = dict(
            schema="ndnsf-experiment-local-profile-v1", id="deepseek-v41-single-gpu",
            assetRecipe=commit("asset-recipe.json", json.dumps(recipe).encode()),
            catalog=commit("catalog.json", json.dumps(catalog).encode()),
            generationOptions=commit("generation-options.json", json.dumps(options).encode()),
            model=dict(name="deepseek-v41-toy", family="deepseek",
                       repository="deepseek-v41-toy", revision="frozen",
                       precision="float32", quantization="none"),
            budgets=dict(maxPreparedBytes=1 << 30, conversationRetentionMs=600000,
                         requestTimeoutMs=300000, permissionWaitMs=30000, noProgressMs=30000,
                         publicationMarginBytes=1 << 20, storageBytes=1 << 30,
                         bootstrapMs=60000, largeDataImsLimit=64,
                         artifactCacheMaxMiB=81920),
            requestIdentities={field: "sha256:" + "a" * 64 for field in
                               ("taskDescriptor", "adapterComposition", "inputLayout")},
            canonicalGraphIdentity="sha256:" + "b" * 64,
            platform={"kind": "host"},
            nodes=[dict(id="local", cpus=8, gpu_devices=[])],
            providers=[dict(roles=[self.ROLE], node="local", gpu_devices=[])],
            fixture=dict(turns=[
                dict(input_tokens=[0, 3, 7], generation=dict(generationId="1" * 32)),
                dict(input_tokens=[19], generation=dict(generationId="2" * 32))],
                expected_committed_prefix=[3, 2]))
        target = root / "profile.json"
        target.write_text(json.dumps(profile))
        manifest_path = root / "asset-manifest.json"
        manifest_path.write_text(json.dumps(manifest))
        return target, manifest_path

    def placement(self, root, *, gpu_count=1, nodes=None, providers=None):
        cache = root / "source-cache"
        cache.mkdir(exist_ok=True)
        (cache / "cache-identity.json").write_text("{}")
        (root / "install.json").write_text("{}")
        placement = dict(
            platform=dict(kind="slurm-apptainer", apptainer="/usr/bin/apptainer",
                          sif=str(root / "candidate.sif"),
                          sif_sha256="sha256:" + "c" * 64,
                          build_record=str(root / "build-record.json"),
                          slurm=dict(partition="bigTiger", account="devs",
                                     wallTime="02:00:00", memory="64G", nodes=1,
                                     tasksPerNode=1, cpusPerTask=8,
                                     gpu=dict(count=gpu_count, type="h100_80gb"))),
            release=dict(prefix="/opt/ndnsf-di/current",
                         manifest=str(root / "install.json")),
            nodes=nodes if nodes is not None else [
                dict(id="tiger01", host="itiger01", cpus=8,
                     gpu_devices=["allocated:" + str(index) for index in range(gpu_count)])],
            providers=providers if providers is not None else [
                dict(id="provider-" + str(index),
                     gpu_devices=["allocated:" + str(index)]) for index in range(gpu_count)],
            model_input=dict(mode="source-cache", source_directory=str(cache),
                             source_namespace="sha256:" + "d" * 64))
        target = root / "placement.json"
        target.write_text(json.dumps(placement))
        return target, placement

    def delivery(self, root):
        return NativePreparationBoundaryTest.fixture_prefix(
            NativePreparationBoundaryTest(), root / "delivery")

    def invoke(self, arguments, *, inventory):
        output, errors = io.StringIO(), io.StringIO()
        with patch.object(prepare, "probe_slurm_gpu_inventory",
                          return_value=inventory), \
                patch.object(prepare, "reject_ephemeral_work_root"), \
                contextlib.redirect_stdout(output), \
                contextlib.redirect_stderr(errors):
            result = prepare.main(arguments)
        return result, output.getvalue(), errors.getvalue()

    def plan_arguments(self, root, prefix, profile, manifest, placement_path, work):
        return ["--local-profile-file", str(profile),
                "--slurm-placement", str(placement_path),
                "--prefix", str(prefix), "--asset-manifest", str(manifest),
                "--work-root", str(work), "--namespace", "/portable/single-gpu"]

    def test_local_profile_projects_one_provider_to_one_allocation_gpu(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            target, _ = self.build(root)
            loaded, recipe, catalog, options, roles, projection = prepare.load_local_profile(target)
            self.assertEqual(loaded["providers"],
                             [dict(roles=[self.ROLE], node="local", gpu_devices=[])])
            self.assertEqual(roles, [self.ROLE])
            self.assertEqual(projection["stage_providers"], [0])
            self.assertEqual(projection["provider_devices"], {"provider-0": []})
            placement_path, _ = self.placement(root)
            effective = prepare.load_slurm_placement(placement_path)
            self.assertTrue(prepare.single_node_slurm_placement(effective))
            projected = prepare.apply_slurm_single_node_projection(projection, effective)
            self.assertEqual(projected["provider_devices"],
                             {"provider-0": ["allocated:0"]})
            self.assertEqual(projected["provider_nodes"], ["tiger01"])
            self.assertEqual(projected["node_order"], ["tiger01"])
            self.assertEqual(projected["default_node"], "tiger01")
            self.assertEqual(projected["nodes"],
                             [dict(id="tiger01", host="itiger01", cpus=8,
                                   gpu_devices=["allocated:0"])])
            budgets = prepare.projected_provider_memory_budgets(projected, roles, catalog)
            self.assertEqual(budgets["provider-0"]["peakBytes"], self.PEAK_BYTES)
            self.assertEqual(budgets["provider-0"]["peakMiB"], self.PEAK_MIB)
            self.assertEqual(budgets["provider-0"]["roles"], [self.ROLE])
            self.assertEqual(budgets["provider-0"]["roleBudgets"][self.ROLE]["weightBytes"],
                             23622320128)
            self.assertEqual(budgets["provider-0"]["roleBudgets"][self.ROLE]["workspaceBytes"],
                             30064771072)
            self.assertEqual(budgets["provider-0"]["roleBudgets"][self.ROLE]["transientBytes"],
                             8589934592)
            self.assertEqual(budgets["provider-0"]["roleBudgets"][self.ROLE]["safetyMargin"], 1.1)

    def test_plan_projects_one_provider_one_gpu_and_the_cache_budget(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            profile, manifest = self.build(root)
            placement_path, _ = self.placement(root)
            prefix, _, _ = self.delivery(root)
            work = root / "work"
            inventory = [dict(node="itiger01", host="itiger01", state="IDLE",
                              gresType="h100_80gb", gpuTotal=8, gpuAllocated=0, gpuFree=8)]
            result, output, errors = self.invoke(
                self.plan_arguments(root, prefix, profile, manifest, placement_path, work)
                + ["--plan"], inventory=inventory)
            self.assertEqual(result, 0, output + errors)
            plan = json.loads(output)
            projection = plan["slurm_projection"]
            self.assertEqual(projection["providerCount"], 1)
            self.assertEqual(projection["nodes"],
                             [dict(id="tiger01", host="itiger01", cpus=8,
                                   gpu_devices=["allocated:0"])])
            providers = projection["providers"]
            self.assertEqual([row["id"] for row in providers], ["provider-0"])
            self.assertEqual(providers[0]["gpu_devices"], ["allocated:0"])
            self.assertEqual(providers[0]["offerBackend"], "onnxruntime-cuda")
            self.assertEqual(providers[0]["roles"], [self.ROLE])
            self.assertEqual(projection["artifactCacheMaxMiB"], 81920)
            budget = providers[0]["memoryBudget"]
            self.assertEqual(budget["peakBytes"], self.PEAK_BYTES)
            self.assertEqual(budget["peakMiB"], self.PEAK_MIB)
            precheck = projection["gpuPrecheck"]
            self.assertEqual(precheck["status"], "CANDIDATE")
            self.assertEqual(precheck["requiredMiB"], self.PEAK_MIB)
            self.assertEqual(precheck["minimumDeviceMiB"], 81920)
            self.assertEqual([row["node"] for row in precheck["candidates"]], ["itiger01"])
            self.assertEqual(precheck["candidates"][0]["memoryTotalMiB"], 81920)
            self.assertEqual(precheck["candidates"][0]["memoryFreeMiB"], 81920)
            self.assertEqual(precheck["candidates"][0]["memorySource"],
                             "gres-type-unallocated")
            self.assertFalse(work.exists())

    def test_plan_fails_before_writes_without_an_80gib_free_candidate(self):
        cases = {
            "draining h100": [dict(node="itiger01", host="itiger01", state="IDLE+DRAIN",
                                   gresType="h100_80gb", gpuTotal=8, gpuAllocated=0,
                                   gpuFree=8)],
            "48gib only": [dict(node="itiger06", host="itiger06", state="MIXED",
                                gresType="rtx_6000", gpuTotal=8, gpuAllocated=4,
                                gpuFree=4)],
            "no free gpu": [dict(node="itiger01", host="itiger01", state="MIXED",
                                 gresType="h100_80gb", gpuTotal=8, gpuAllocated=8,
                                 gpuFree=0)],
            "budget exceeds free memory": [dict(
                node="itiger01", host="itiger01", state="MIXED", gresType="h100_80gb",
                gpuTotal=8, gpuAllocated=0, gpuFree=8,
                memoryFreeMiB=self.PEAK_MIB - 1)],
        }
        for label, inventory in cases.items():
            with self.subTest(label=label), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp).resolve()
                profile, manifest = self.build(root)
                placement_path, _ = self.placement(root)
                prefix, _, _ = self.delivery(root)
                work = root / "work"
                result, output, errors = self.invoke(
                    self.plan_arguments(root, prefix, profile, manifest, placement_path, work)
                    + ["--plan"], inventory=inventory)
                self.assertEqual(result, 2, output)
                self.assertIn("GPU_PRECHECK_FAILED", errors)
                self.assertFalse(work.exists())

    def test_gpu_precheck_unavailable_is_tolerated_only_in_plan(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            profile, manifest = self.build(root)
            placement_path, _ = self.placement(root)
            prefix, _, _ = self.delivery(root)
            work = root / "work"
            arguments = self.plan_arguments(root, prefix, profile, manifest,
                                            placement_path, work)
            result, output, errors = self.invoke(arguments + ["--plan"], inventory=None)
            self.assertEqual(result, 0, output + errors)
            precheck = json.loads(output)["slurm_projection"]["gpuPrecheck"]
            self.assertEqual(precheck["status"], "UNAVAILABLE")
            self.assertEqual(precheck["candidates"], [])
            self.assertFalse(work.exists())
            # A real preparation cannot prove the window, so it fails before
            # credentials or a work root exist.
            result, output, errors = self.invoke(arguments, inventory=None)
            self.assertEqual(result, 2, output)
            self.assertIn("GPU_PRECHECK_UNAVAILABLE", errors)
            self.assertFalse(work.exists())

    def test_scheduler_query_failure_fails_before_writes(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            profile, manifest = self.build(root)
            placement_path, _ = self.placement(root)
            prefix, _, _ = self.delivery(root)
            work = root / "work"
            output, errors = io.StringIO(), io.StringIO()
            with patch.object(prepare, "probe_slurm_gpu_inventory",
                              side_effect=RuntimeError("scontrol exited 1")), \
                    patch.object(prepare, "reject_ephemeral_work_root"), \
                    contextlib.redirect_stdout(output), \
                    contextlib.redirect_stderr(errors):
                result = prepare.main(
                    self.plan_arguments(root, prefix, profile, manifest,
                                        placement_path, work) + ["--plan"])
            self.assertEqual(result, 2, output.getvalue())
            self.assertIn("GPU_PRECHECK_FAILED", errors.getvalue())
            self.assertIn("scontrol exited 1", errors.getvalue())
            self.assertFalse(work.exists())

    def test_skipped_precheck_is_reported_as_skipped(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            profile, manifest = self.build(root)
            placement_path, _ = self.placement(root)
            prefix, _, _ = self.delivery(root)
            work = root / "work"
            result, output, errors = self.invoke(
                self.plan_arguments(root, prefix, profile, manifest, placement_path, work)
                + ["--plan", "--skip-gpu-precheck"], inventory=None)
            self.assertEqual(result, 0, output + errors)
            precheck = json.loads(output)["slurm_projection"]["gpuPrecheck"]
            self.assertEqual(precheck["status"], "SKIPPED")
            self.assertEqual(precheck["requiredMiB"], self.PEAK_MIB)
            self.assertFalse(work.exists())

    def test_single_provider_placement_rejects_unsupported_forms(self):
        def no_providers(placement):
            placement["providers"] = []

        def three_providers(placement):
            placement["platform"]["slurm"]["gpu"]["count"] = 3
            placement["nodes"][0]["gpu_devices"] = [
                "allocated:0", "allocated:1", "allocated:2"]
            placement["providers"] = [
                dict(id="provider-" + str(index), gpu_devices=["allocated:" + str(index)])
                for index in range(3)]

        def two_gpus_one_provider(placement):
            placement["platform"]["slurm"]["gpu"]["count"] = 2
            placement["nodes"][0]["gpu_devices"] = ["allocated:0", "allocated:1"]

        def shared_device(placement):
            placement["platform"]["slurm"]["gpu"]["count"] = 2
            placement["nodes"][0]["gpu_devices"] = ["allocated:0", "allocated:1"]
            placement["providers"] = [
                dict(id="provider-0", gpu_devices=["allocated:0"]),
                dict(id="provider-1", gpu_devices=["allocated:0"])]

        def physical_device(placement):
            placement["providers"][0]["gpu_devices"] = ["0"]

        def beyond_reservation(placement):
            placement["providers"][0]["gpu_devices"] = ["allocated:1"]

        def undeclared_provider_device(placement):
            placement["nodes"][0]["gpu_devices"] = []

        def duplicate_provider(placement):
            placement["platform"]["slurm"]["gpu"]["count"] = 2
            placement["nodes"][0]["gpu_devices"] = ["allocated:0", "allocated:1"]
            placement["providers"] = [
                dict(id="provider-0", gpu_devices=["allocated:0"]),
                dict(id="provider-0", gpu_devices=["allocated:1"])]

        def two_devices_per_provider(placement):
            placement["providers"][0]["gpu_devices"] = ["allocated:0", "allocated:1"]

        def wrong_provider_id(placement):
            placement["providers"][0]["id"] = "provider-1"

        cases = [(no_providers, "PLACEMENT_INVALID"),
                 (three_providers, "PLACEMENT_INVALID"),
                 (two_gpus_one_provider, "PLACEMENT_INVALID"),
                 (shared_device, "DEVICE_REUSED"),
                 (physical_device, "DEVICE_INVALID"),
                 (beyond_reservation, "DEVICE_INVALID"),
                 (undeclared_provider_device, "PLACEMENT_INVALID"),
                 (duplicate_provider, "PROVIDERS_INVALID"),
                 (two_devices_per_provider, "PROVIDERS_INVALID"),
                 (wrong_provider_id, "PROVIDERS_INVALID")]
        for mutate, message in cases:
            with self.subTest(message=mutate.__name__), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp).resolve()
                placement_path, placement = self.placement(root)
                mutate(placement)
                placement_path.write_text(json.dumps(placement))
                with self.assertRaisesRegex(ValueError, message):
                    prepare.load_slurm_placement(placement_path)

    def test_multi_rank_single_node_projections_are_validated(self):
        def entries(count):
            return [dict(id="provider-" + str(index),
                         gpu_devices=["allocated:" + str(index)]) for index in range(count)]

        for count in (4, 8):
            with self.subTest(count=count), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp).resolve()
                placement_path, placement = self.placement(
                    root, gpu_count=count,
                    nodes=[dict(id="tiger01", host="itiger01", cpus=8,
                                gpu_devices=["allocated:" + str(index)
                                             for index in range(count)])],
                    providers=entries(count))
                effective = prepare.load_slurm_placement(placement_path)
                self.assertEqual(
                    [row["id"] for row in effective["providers"]],
                    ["provider-" + str(index) for index in range(count)])

        def unsupported_count(count):
            def mutate(placement):
                placement["platform"]["slurm"]["gpu"]["count"] = count
                placement["nodes"][0]["gpu_devices"] = [
                    "allocated:" + str(index) for index in range(count)]
                placement["providers"] = entries(count)
            return mutate

        def missing_rank(placement):
            placement["platform"]["slurm"]["gpu"]["count"] = 4
            placement["nodes"][0]["gpu_devices"] = [
                "allocated:" + str(index) for index in range(4)]
            placement["providers"] = entries(3)

        def reused_rank_device(placement):
            placement["platform"]["slurm"]["gpu"]["count"] = 4
            placement["nodes"][0]["gpu_devices"] = [
                "allocated:" + str(index) for index in range(4)]
            placement["providers"] = entries(4)
            placement["providers"][3]["gpu_devices"] = ["allocated:0"]

        def unknown_rank_id(placement):
            placement["platform"]["slurm"]["gpu"]["count"] = 4
            placement["nodes"][0]["gpu_devices"] = [
                "allocated:" + str(index) for index in range(4)]
            placement["providers"] = entries(4)
            placement["providers"][0]["id"] = "provider-9"

        cases = [(unsupported_count(3), "PLACEMENT_INVALID"),
                 (unsupported_count(5), "PLACEMENT_INVALID"),
                 (unsupported_count(6), "PLACEMENT_INVALID"),
                 (missing_rank, "PLACEMENT_INVALID"),
                 (reused_rank_device, "DEVICE_REUSED"),
                 (unknown_rank_id, "PROVIDERS_INVALID")]
        for mutate, message in cases:
            with self.subTest(message=mutate.__name__), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp).resolve()
                placement_path, placement = self.placement(root)
                mutate(placement)
                placement_path.write_text(json.dumps(placement))
                with self.assertRaisesRegex(ValueError, message):
                    prepare.load_slurm_placement(placement_path)

        # A one-provider local profile cannot claim a four-rank placement yet:
        # the multi-rank catalog (T20b) must exist before that projection binds.
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            profile, manifest = self.build(root)
            placement_path, _ = self.placement(
                root, gpu_count=4,
                nodes=[dict(id="tiger01", host="itiger01", cpus=8,
                            gpu_devices=["allocated:" + str(index)
                                         for index in range(4)])],
                providers=entries(4))
            prefix, _, _ = self.delivery(root)
            work = root / "work"
            inventory = [dict(node="itiger01", host="itiger01", state="IDLE",
                              gresType="h100_80gb", gpuTotal=8, gpuAllocated=0, gpuFree=8)]
            result, _, errors = self.invoke(
                self.plan_arguments(root, prefix, profile, manifest, placement_path, work),
                inventory=inventory)
            self.assertEqual(result, 2)
            self.assertIn("SINGLE_NODE_PROVIDER_COUNT_MISMATCH", errors)

    def test_projection_requires_matching_profile_and_placement_providers(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            one_provider = dict(provider_nodes=["local"], provider_devices={"provider-0": []})
            placement_path, placement = self.placement(root, gpu_count=2,
                nodes=[dict(id="tiger01", host="itiger01", cpus=8,
                            gpu_devices=["allocated:0", "allocated:1"])],
                providers=[dict(id="provider-0", gpu_devices=["allocated:0"]),
                           dict(id="provider-1", gpu_devices=["allocated:1"])])
            effective = prepare.load_slurm_placement(placement_path)
            with self.assertRaisesRegex(ValueError, "PROVIDER_COUNT_MISMATCH"):
                prepare.apply_slurm_single_node_projection(one_provider, effective)
            two_providers = dict(provider_nodes=["local", "local"],
                                 provider_devices={"provider-0": [], "provider-1": []})
            single_path, _ = self.placement(root)
            with self.assertRaisesRegex(ValueError, "PROVIDER_COUNT_MISMATCH"):
                prepare.apply_slurm_single_node_projection(
                    two_providers, prepare.load_slurm_placement(single_path))

    def test_role_budget_matches_native_peak_and_rejects_incomplete_profiles(self):
        catalog = dict(splitter=dict(
            roles=[self.ROLE],
            resources_by_role={self.ROLE: dict(backends=["onnxruntime"],
                                               **self.RESOURCE_PROFILE)}))
        budgets = prepare.estimated_role_memory_budgets(catalog)
        self.assertEqual(budgets[self.ROLE]["peakBytes"], self.PEAK_BYTES)
        self.assertEqual(budgets[self.ROLE]["peakMiB"], self.PEAK_MIB)
        self.assertEqual(budgets[self.ROLE]["safetyMargin"], 1.1)
        broken = [
            ("transient_bytes", None),
            ("transient_bytes", -1),
            ("safety_margin", 0.5),
            ("safety_margin", True),
            ("weight_bytes", True),
        ]
        for field, value in broken:
            with self.subTest(field=field, value=value):
                row = dict(backends=["onnxruntime"], **self.RESOURCE_PROFILE)
                if value is None:
                    row.pop(field)
                else:
                    row[field] = value
                self.assertEqual(prepare.estimated_role_memory_budgets(dict(
                    splitter=dict(roles=[self.ROLE],
                                  resources_by_role={self.ROLE: row}))), {})

    def test_candidate_selection_requires_state_slot_memory_and_budget(self):
        inventory = [
            dict(node="h100-idle", state="IDLE", gresType="h100_80gb",
                 gpuTotal=8, gpuAllocated=0, gpuFree=8),
            dict(node="h100-drain", state="IDLE+DRAIN", gresType="h100_80gb",
                 gpuTotal=8, gpuAllocated=0, gpuFree=8),
            dict(node="h100-full", state="MIXED", gresType="h100_80gb",
                 gpuTotal=8, gpuAllocated=8, gpuFree=0),
            dict(node="h100-small-free", state="MIXED", gresType="h100_80gb",
                 gpuTotal=8, gpuAllocated=0, gpuFree=8,
                 memoryFreeMiB=self.PEAK_MIB - 1),
            dict(node="rtx-48gib", state="MIXED", gresType="rtx_6000",
                 gpuTotal=8, gpuAllocated=4, gpuFree=4),
            dict(node="unknown-type", state="MIXED", gresType=None,
                 gpuTotal=8, gpuAllocated=0, gpuFree=8),
        ]
        candidates, rejected = prepare.select_gpu_candidates(inventory, self.PEAK_MIB)
        self.assertEqual([row["node"] for row in candidates], ["h100-idle"])
        self.assertEqual({row["node"] for row in rejected},
                         {"h100-drain", "h100-full", "h100-small-free",
                          "rtx-48gib", "unknown-type"})

    def test_gpu_preflight_requires_the_placement_node_itself(self):
        """A cluster-wide candidate must not satisfy a placement it does not cover.

        Slurm allocates one node. If the preflight only asks whether *any* node is
        eligible, an unsatisfiable placement passes and fails later at Selection.
        """
        inventory = [
            dict(node="h100-idle", state="IDLE", gresType="h100_80gb",
                 gpuTotal=8, gpuAllocated=0, gpuFree=8),
            dict(node="h100-busy", state="MIXED", gresType="h100_80gb",
                 gpuTotal=8, gpuAllocated=8, gpuFree=0),
        ]
        platform = dict(slurm=dict(gpu=dict(count=1)))
        covering = dict(platform=platform, nodes=[dict(id="h100-idle")])
        report = prepare.preflight_gpu_candidates(
            covering, self.PEAK_MIB, probe=lambda: inventory)
        self.assertEqual(report["status"], "CANDIDATE")
        self.assertEqual(report["targetCandidates"], ["h100-idle"])

        elsewhere = dict(platform=platform, nodes=[dict(id="h100-busy")])
        report = prepare.preflight_gpu_candidates(
            elsewhere, self.PEAK_MIB, probe=lambda: inventory)
        self.assertEqual(report["status"], "TARGET_NODE_NOT_CANDIDATE")
        self.assertEqual(report["targetNodes"], ["h100-busy"])

        # Host names are accepted as well as ids, since both pin the same machine.
        by_host = dict(platform=platform, nodes=[dict(id="n1", host="h100-idle")])
        report = prepare.preflight_gpu_candidates(
            by_host, self.PEAK_MIB, probe=lambda: inventory)
        self.assertEqual(report["status"], "CANDIDATE")

    def test_scontrol_node_parser_reads_gres_state_and_allocation(self):
        text = (
            "NodeName=itiger01 Arch=x86_64\n"
            "   Gres=gpu:h100_80gb:8(S:0-1)\n"
            "   State=IDLE+DRAIN\n"
            "   CfgTRES=cpu=64,mem=773000M,billing=64,gres/gpu=8,gres/gpu:h100_80gb=8\n"
            "   AllocTRES=\n"
            "\n"
            "NodeName=itiger06 Arch=x86_64\n"
            "   Gres=gpu:rtx_6000:8(S:0-1)\n"
            "   State=MIXED\n"
            "   CfgTRES=cpu=64,mem=515000M,billing=64,gres/gpu=8,gres/gpu:rtx_6000=8\n"
            "   AllocTRES=cpu=34,mem=140G,gres/gpu=4,gres/gpu:rtx_6000=4\n")
        rows = {row["node"]: row for row in prepare.parse_scontrol_show_node(text)}
        self.assertEqual(set(rows), {"itiger01", "itiger06"})
        self.assertEqual(rows["itiger01"]["gresType"], "h100_80gb")
        self.assertEqual(rows["itiger01"]["gpuTotal"], 8)
        self.assertEqual(rows["itiger01"]["gpuAllocated"], 0)
        self.assertEqual(rows["itiger01"]["gpuFree"], 8)
        self.assertEqual(rows["itiger01"]["state"], "IDLE+DRAIN")
        self.assertEqual(rows["itiger06"]["gresType"], "rtx_6000")
        self.assertEqual(rows["itiger06"]["gpuAllocated"], 4)
        self.assertEqual(rows["itiger06"]["gpuFree"], 4)

    def test_cuda_profiles_carry_provider_devices_without_touching_cpu_profiles(self):
        experiments = ROOT / "Experiments"
        cpu_profile, cpu_layout = prepare.load_profile(experiments, "qwen06b-pp-cpu-distributed")
        self.assertEqual(cpu_profile["backend"], "onnxruntime-cpu")
        self.assertIsNone(cpu_layout.get("providerDevices"))
        profile, layout = prepare.load_profile(experiments, "qwen06b-pp-cuda-distributed")
        self.assertEqual(profile["backend"], "onnxruntime-cuda")
        self.assertEqual(profile["catalog"], "fixtures/native-deployment/qwen06b-catalog-cuda.json")
        self.assertEqual(layout["providerDevices"], [["0"], ["0"]])
        self.assertEqual(len(profile["turns"]), 2)
        hybrid, hybrid_layout = prepare.load_profile(experiments, prepare.HYBRID_CUDA_PROFILE)
        self.assertEqual(hybrid_layout["providerDevices"], [["0"], ["0"], ["0"]])
        self.assertEqual(hybrid_layout["tensorDegrees"], [2, 1])
        self.assertEqual(len(hybrid["turns"]), 4)
        single, single_layout = prepare.load_profile(
            experiments, prepare.SINGLE_CUDA_PROFILE)
        self.assertEqual(single_layout["stageProviders"], [0])
        self.assertEqual(single_layout["providerDevices"], [["0"]])
        self.assertEqual(single["cudaRuntimeOptions"]["gpuMemLimitMb"], 4096)
        self.assertIn(prepare.SINGLE_CUDA_PROFILE, prepare.CUDA_PROFILES)
        tp, tp_layout = prepare.load_profile(experiments, prepare.TP_CUDA_PROFILE)
        self.assertIsNone(tp_layout)
        self.assertEqual(tp["providerDevices"], [["0"], ["0"]])
        self.assertEqual(tp["cudaRuntimeOptions"],
                         {"arenaExtendStrategy": "kSameAsRequested", "gpuMemLimitMb": 3072})
        self.assertEqual(hybrid["cudaRuntimeOptions"]["gpuMemLimitMb"], 2048)
        self.assertEqual(prepare.cuda_runtime_parameters(None), {})
        self.assertEqual(prepare.cuda_runtime_parameters(
            {"arenaExtendStrategy": "kSameAsRequested", "gpuMemLimitMb": 3072}),
            {"cuda-arena-strategy": "kSameAsRequested", "cuda-gpu-mem-limit-mb": 3072})
        with self.assertRaisesRegex(ValueError, "DEPLOYMENT_CUDA_RUNTIME_OPTIONS_INVALID"):
            prepare.cuda_runtime_parameters({"gpuMemLimitMb": 0})
        with self.assertRaisesRegex(ValueError, "DEPLOYMENT_CUDA_RUNTIME_OPTIONS_INVALID"):
            prepare.cuda_runtime_parameters({"arenaExtendStrategy": "default"})
        catalog = json.loads((experiments / "fixtures/native-deployment/qwen06b-catalog-cuda.json").read_text())
        self.assertEqual(catalog["recipe"]["backend_abi"], "onnxruntime-cuda-v1")
        self.assertIn("onnxruntime-cuda", catalog["model"]["adapter"]["backends"])

    def test_ecdsa_signing_is_the_default_with_rsa_fallback(self):
        self.assertEqual(prepare.resolve_signing_scheme(None, None), "ecdsa")
        self.assertEqual(prepare.resolve_signing_scheme("rsa", None), "rsa")
        self.assertEqual(prepare.resolve_signing_scheme(None, "rsa"), "rsa")
        self.assertEqual(prepare.resolve_signing_scheme("ecdsa", "rsa"), "ecdsa")
        with self.assertRaisesRegex(ValueError, "DEPLOYMENT_SIGNING_SCHEME_INVALID"):
            prepare.resolve_signing_scheme("ed25519", None)

    def test_ecdsa_signer_creates_ec_key_and_certificate_under_the_identity(self):
        calls = []
        identity = "/ndnsf/test/provider-0"
        key_name = identity + "/KEY/ecdsa-signing"
        metadata = {"identity": identity, "keyName": key_name}
        fallback = {"identity": identity, "keyName": identity + "/KEY/rsa"}
        checks = iter([json.dumps(metadata), json.dumps(fallback)])

        def fake_run(command, env, root, binary=False):
            calls.append(list(command))
            if "--credential-metadata" in command:
                return next(checks)
            return b"wire"

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            home = root / "home"
            inputs = root / "inputs"
            home.mkdir()
            inputs.mkdir()
            with patch.object(prepare, "run", side_effect=fake_run):
                selected = prepare.prepare_ecdsa_signer(
                    root / "prefix", "/usr/bin/ndnsec", identity, fallback, home, inputs,
                    {"HOME": str(home)}, root)
            self.assertEqual(selected["keyName"], key_name)
            joined = [" ".join(map(str, call)) for call in calls]
            self.assertTrue(any("key-gen" in call and "-t e" in call for call in joined))
            self.assertTrue(any("cert-gen" in call for call in joined))
            self.assertTrue(any("cert-install" in call for call in joined))
            self.assertTrue((inputs / "home-ecdsa.cert").exists())
            self.assertTrue((home / "ecdsa-signing-request.cert").exists())

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            home = root / "home"
            inputs = root / "inputs"
            home.mkdir()
            inputs.mkdir()

            def mismatching_run(command, env, root, binary=False):
                if "--credential-metadata" in command:
                    return json.dumps({"identity": identity, "keyName": identity + "/KEY/other"})
                return b"wire"

            with patch.object(prepare, "run", side_effect=mismatching_run):
                with self.assertRaisesRegex(ValueError, "ECDSA_SIGNING_CERTIFICATE_MISMATCH"):
                    prepare.prepare_ecdsa_signer(
                        root / "prefix", "/usr/bin/ndnsec", identity, fallback, home, inputs,
                        {"HOME": str(home)}, root)

    def test_provider_device_validation_and_node_mapping(self):
        self.assertEqual(
            prepare._node_gpu_devices("worker-0", ["worker-0", "worker-1"], [["0"], ["0"]]), ["0"])
        self.assertEqual(prepare._node_gpu_devices("control", ["worker-0"], [["0"]]), [])
        self.assertEqual(prepare._validated_provider_devices([["0"], ["0"]], 2), [["0"], ["0"]])
        with self.assertRaisesRegex(ValueError, "DEPLOYMENT_PROFILE_PROVIDER_DEVICES_INVALID"):
            prepare._validated_provider_devices([[]], 2)
        with self.assertRaisesRegex(ValueError, "DEPLOYMENT_PROFILE_PROVIDER_DEVICES_INVALID"):
            prepare._validated_provider_devices([["0", "0"]], 1)
        with self.assertRaisesRegex(ValueError, "DEPLOYMENT_PROFILE_PROVIDER_DEVICES_INVALID"):
            prepare._validated_provider_devices([["0"]], 2)

    def test_nvidia_smi_memory_parser_ignores_unrelated_csv(self):
        rows = prepare.parse_nvidia_smi_memory(
            "0, 81559, 80000\n1, 81559, 100\n[Not Supported]\n")
        self.assertEqual(rows, [dict(index=0, totalMiB=81559, freeMiB=80000),
                                dict(index=1, totalMiB=81559, freeMiB=100)])


if __name__ == '__main__':
    unittest.main()
