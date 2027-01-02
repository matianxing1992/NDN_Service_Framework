#!/usr/bin/env python3
"""Prepare an installed deployment of the C++ Wan video workload."""

import argparse
import copy
from datetime import timedelta
import errno
import json
import os
from pathlib import Path
import runpy
import shutil
import stat
import subprocess
import sys
import tempfile

CHECKOUT = Path(__file__).resolve().parents[2]
TOPOLOGY = CHECKOUT / 'Experiments/Topology/spec261-hybrid.conf'
HOSTS = ('requester', 'control', 'provider', 'provider2')
PROVIDERS = ('provider', 'provider2', 'control', 'provider3')
COMPONENTS = ('umt5', 'dit', 'vae')


def max_grant_ttl_ms():
    """Operator ceiling for local experiment budgets (default one hour)."""
    raw = os.environ.get('NDNSF_DI_MAX_GRANT_TTL_MS')
    if not raw:
        return 3600000
    try:
        value = int(raw)
    except ValueError:
        return 3600000
    return min(max(value, 1), 86400000)


def bind_child_timeout(request, actors, override, checkpoint, wire_320p):
    # The Provider also uses this lease to bound assembly after Selection.
    budget = override or (max_grant_ttl_ms() if checkpoint else 900000 if wire_320p else 180000)
    request['timeout_ms'] = budget
    for actor in actors:
        if actor['kind'] == 'provider':
            actor['parameters']['admission-lease-ttl-ms'] = budget


def requester_task(catalog):
    tasks = catalog['model']['adapter']['tasks']
    if (not isinstance(tasks, list) or len(tasks) != 1 or
            not isinstance(tasks[0], str) or not tasks[0]):
        raise ValueError('Wan component catalog must declare one request task')
    return tasks[0]


def installed_ledger(prefix, file_digest, capture_fixture_trace, local_model_cache,
                     *, require_device_query=False):
    files = {}
    paths = [prefix / 'bin' / program for program in (
        'App_ServiceController', 'DI_NativeArtifactAuthority', 'DI_NativeRequester',
        'di-native-provider', 'ndnsf-identity-check')]
    if not local_model_cache:
        paths.append(prefix / 'bin/DistributedRepoServer')
    if capture_fixture_trace:
        paths.append(prefix / 'bin/di-wan-video-oracle')
    paths.append(prefix / 'libexec/ndnsf-di/DI_NativeOnnxAssemblyWorker')
    if require_device_query:
        paths.append(prefix / 'libexec/ndnsf-di/ndnsf-di-device-query')
    paths += [prefix / 'lib' / name for name in (
        'libndn-service-framework.so', 'libndnsf-distributed-inference.so')]
    for path in paths:
        if path.is_symlink():
            files[str(path)] = {'installed': {'kind': 'symlink', 'target': os.readlink(path)}}
            path = path.resolve(strict=True)
            path.relative_to(prefix)
        files[str(path)] = {'installed': dict(
            kind='file', mode=stat.S_IMODE(path.stat().st_mode), sha256=file_digest(path))}
    return dict(schema=1, files=files)


def prepare(root, prefix, builder, mode, namespace, inline_limit, exact_packet_disk_mib,
            capture_fixture_trace, tile_dit=False, tensor_segment_bytes=None, wire_320p=False,
            checkpoint_workload=None, local_model_cache=False, vae_no_progress_ms=None,
            local_gpu_device=None,
            slurm_placement=None, proportional_layout=False, chunked_vae=False,
            child_timeout_ms=None, generation_timeout_ms=None, mixed_backend=False,
            single_gpu_layout=None, denoise_loop=False):
    if exact_packet_disk_mib is None:
        exact_packet_disk_mib = 0
        if checkpoint_workload and mode != 'single':
            # Collaboration originals and request-scoped replies share the Provider pool.
            exact_packet_disk_mib = 65537 if mode == 'pp' else 96 << 10
    sys.path.insert(0, str(CHECKOUT / 'Experiments'))
    deployment = runpy.run_path(str(CHECKOUT / 'Experiments/prepare-native-deployment.py'))
    credentials = runpy.run_path(str(CHECKOUT / 'tests/fixtures/spec242/prepare-deployment.py'))
    digest, write_json = deployment['digest'], deployment['write_json']
    image_command = None
    workstation = (slurm_placement or {}).get('workstation')
    if slurm_placement is not None and workstation is None:
        deployment['check_slurm_image_inputs'](slurm_placement, CHECKOUT / 'Experiments', os.environ)
        prefix = Path(slurm_placement['release']['prefix'])

        def image_command(home, argv, inputs=()):
            return deployment['slurm_image_command'](slurm_placement, home, argv, inputs,
                                                     env=os.environ)

    ledger = (installed_ledger(prefix, deployment['file_digest'], capture_fixture_trace,
                               local_model_cache, require_device_query=local_gpu_device is not None)
              if image_command is None else None)
    root.mkdir(mode=0o700)
    network = dict(group=namespace + '/group', service=namespace + '/infer',
                   artifact_service=namespace + '/grants', repo_service=namespace + '/repo-objects')
    if local_model_cache:
        del network['repo_service']
    requester = namespace + '/requester'
    authority = namespace + '/authority'
    model_family = '/Model/Test/Wan271'
    content_key_id = 'wan-fixture-content-v1'
    epoch = 'epoch-1'
    workload = root / 'workload'
    if checkpoint_workload is None:
        build_command = [str(builder), str(workload), requester, network['service'], epoch]
        if tile_dit:
            build_command.append('--tile-dit')
        if proportional_layout:
            build_command.append('--proportional-layout')
        if chunked_vae:
            build_command.append('--chunked-vae')
        if wire_320p:
            build_command.append('--wire-320p')
        if mode == 'single':
            build_command.append('--single')
            if single_gpu_layout is not None:
                build_command.append(single_gpu_layout)
        if image_command is not None:
            # The native exporter commits with RENAME_NOREPLACE. Keep that
            # commit on the owner node before copying the finished fixture.
            with tempfile.TemporaryDirectory(prefix='ndnsf-wan-fixture-') as temporary:
                stage = Path(temporary)
                generated = stage / 'workload'
                build_command[:2] = [str(prefix / 'bin/write-wan-video-fixture'), str(generated)]
                subprocess.run(image_command(stage, build_command), check=True, timeout=120)
                shutil.copytree(generated, workload)
        else:
            subprocess.run(build_command, check=True, timeout=120,
                           env=dict(os.environ, LD_LIBRARY_PATH=str(prefix / 'lib')))
        fixture = json.loads((workload / 'fixture.json').read_bytes())
    else:
        if tile_dit:
            raise ValueError('--tile-dit applies only to the generated tiny fixture')
        fixture = json.loads(checkpoint_workload.read_bytes())
        if (fixture.get('schema') != 'ndnsf-di-wan-checkpoint-workload-v1' or
                fixture['namespace'] != namespace or fixture['mode'] != mode):
            raise ValueError('checkpoint workload namespace or layout differs')
        workload.mkdir(mode=0o700)
        write_json(workload / 'fixture.json', fixture)
    layout = fixture['modes'][mode]
    catalogs, publication_sources = {}, {}
    for component in COMPONENTS:
        path = workload / layout[component]['catalog']
        catalog = json.loads(path.read_bytes())
        catalogs[component] = (catalog, path.parent)
        model, source = catalog['model'], catalog['source']
        publication_sources[source['model_manifest_digest']] = dict(
            model_name=model['model_name'], model_content_digest=model['content_digest'],
            canonical_source_digest=source['digest'],
            initializer_object_digest=source.get('initializer_digest', ''),
            artifact_profile_digest=catalog['recipe']['artifact_profile_digest'])

    # Fixed roles use the service family. A provisioned role checks the signed component name.
    accepted_models = [model_family] + sorted({c['model']['model_name'] for c, _ in catalogs.values()})
    roles_by_component = [sum(layout[component]['stages'], []) for component in COMPONENTS]
    roles = [role for group in roles_by_component for role in group]
    if len(set(roles)) != len(roles):
        raise ValueError('Wan workload contains duplicate component roles')
    by_slot = {role: slot for group in roles_by_component for slot, role in enumerate(group)}
    if workstation is not None and checkpoint_workload is None and mode == 'single':
        by_slot = {role: slot for slot, group in enumerate(
            (roles_by_component[0], roles_by_component[1] + roles_by_component[2]))
                   for role in group}
    if checkpoint_workload is not None and 'provider_slots' in fixture:
        by_slot = fixture['provider_slots']
        if (not isinstance(by_slot, dict) or set(by_slot) != set(roles) or
                any(type(slot) is not int or not 0 <= slot < len(PROVIDERS)
                    for slot in by_slot.values())):
            raise ValueError('Wan workload Provider slots must cover all component roles')
        if any(len({by_slot[role] for role in group}) != len(group)
               for group in roles_by_component):
            raise ValueError('Wan component roles require distinct Provider slots')
    count = max(by_slot.values(), default=-1) + 1
    if not 1 <= count <= len(PROVIDERS):
        raise ValueError('Wan fixture exceeds the supported Provider count')
    if set(by_slot.values()) != set(range(count)):
        raise ValueError('Wan workload Provider slots must be contiguous from zero')
    if slurm_placement is not None and workstation is None:
        if slurm_placement.get('provider_slots') is not None:
            if len(slurm_placement['provider_slots']) != count:
                raise ValueError('Wan provider slots must cover every Provider once')
        elif len(slurm_placement['nodes']) != count:
            raise ValueError('Slurm placement requires one node per Wan Provider in the fixture')
    providers = ['provider-' + str(rank) for rank in range(count)]
    by_role = {role: providers[slot] for role, slot in by_slot.items()}
    gpu_providers = set()
    if local_gpu_device is not None:
        for group in roles_by_component[1:]:
            gpu_providers.update(by_role[role] for role in group)
        if local_gpu_device < 0 or not gpu_providers:
            raise ValueError('local GPU device requires DiT or VAE roles')
    provider_roles = {provider: [role for role, actor in by_role.items() if actor == provider]
                      for provider in providers}
    external_provider = None
    if workstation is not None:
        text_providers = {by_role[role] for role in roles_by_component[0]}
        cuda_providers = {by_role[role] for group in roles_by_component[1:] for role in group}
        if (len(roles_by_component[0]) != 1 or len(text_providers) != 1 or
                text_providers & cuda_providers or
                len(slurm_placement['provider_slots']) != len(cuda_providers)):
            raise ValueError('workstation layout requires a dedicated UMT5 Provider and CUDA slots')
        external_provider = next(iter(text_providers))
    elif mixed_backend:
        slots = None
        if slurm_placement is not None:
            slots = slurm_placement.get('provider_slots')
        if slots is None:
            if local_gpu_device is None:
                raise ValueError('mixed backend requires explicit Provider slots')
            umt5_providers = {by_role[role] for role in roles_by_component[0]}
            other_providers = {by_role[role] for group in roles_by_component[1:] for role in group}
            if len(umt5_providers) != 1 or umt5_providers & other_providers:
                raise ValueError('local mixed backend requires one dedicated UMT5 Provider')
            if not other_providers:
                raise ValueError('local mixed backend requires DiT/VAE Providers')
            slots = None
        umt5_roles = set(roles_by_component[0])
        cpu_slots = ({index for index, slot in enumerate(slots) if slot[1] == -1}
                     if slots is not None else set())
        provider_slots = {provider: index for index, provider in enumerate(providers)}
        for role, provider in (by_role.items() if slots is not None else ()):
            slot = slots[provider_slots[provider]]
            if role in umt5_roles:
                if slot[1] != -1:
                    raise ValueError('mixed backend requires UMT5 on a CPU Provider')
            elif slot[1] < 0:
                raise ValueError('mixed backend requires DiT/VAE on CUDA Providers')
        if not umt5_roles or (slots is not None and len(cpu_slots) != 1):
            raise ValueError('mixed backend requires exactly one CPU Provider for UMT5')

    topology = root / 'topology.conf'
    shutil.copyfile(TOPOLOGY, topology)
    actor_rows = [('controller', 'controller', 'requester'),
                  ('authority', 'artifact-authority', 'requester'),
                  ('requester', 'requester', 'requester')]
    if not local_model_cache:
        actor_rows.insert(2, ('repo', 'repo', 'requester'))
    actor_rows += [(provider, 'provider', host)
                   for provider, host in zip(providers, PROVIDERS)]
    identities = {actor: namespace + '/' + actor for actor, _, _ in actor_rows}
    actors = [dict(id=actor, kind=kind, node=node, identity=identities[actor],
                   resources=dict(cpus=1, allow_sharing=True,
                                  gpu_devices=([str(local_gpu_device)]
                                               if actor in gpu_providers else [])),
                   parameters={})
              for actor, kind, node in actor_rows]
    if checkpoint_workload is not None and not local_model_cache:
        next(actor for actor in actors if actor['kind'] == 'repo')['parameters'].update({
            'request-timeout-ms': 60000,
        })
    # Cover a queued checkpoint run's wait, preparation, and 24-hour generation budget.
    identity_options = {'certificate_validity': timedelta(days=4)} if checkpoint_workload else {}
    environments, certificates, trust = credentials['prepare_identities'](
        root, prefix, namespace, network['group'], actors,
        native_command=image_command, **identity_options)
    credentials['prepare_file_keyrings'](root, actors, 'wan-fixture-protection')
    policy = root / 'controller-policy.info'
    policy.write_text(deployment['policy_text'](identities, network, provider_roles))

    key_root = root / 'artifact-keys'
    key_root.mkdir(mode=0o700)
    openssl = shutil.which('openssl')
    if not openssl:
        raise RuntimeError('openssl is required by the existing artifact key generator')
    def make_key(stem, actor):
        return deployment['ed25519_key'](openssl, key_root / stem,
                                         key_root / (stem + '-public.pem'),
                                         environments[actor], root)

    issuer_private, issuer_public, _ = make_key('issuer', 'authority')
    user_private, user_public, _ = make_key('requester', 'requester')
    content = key_root / 'content.bin'
    credentials['secure_random'](content)
    recipients, offer_keys, offer_entries = {}, {}, []
    for actor in actors:
        name, identity = actor['id'], actor['identity']
        if name not in provider_roles:
            continue
        env = environments[name]
        private, public, _ = make_key(name + '-recipient', name)
        offer, offer_public, signer = make_key(name + '-offer', name)
        recipients[identity], offer_keys[signer] = str(public), str(offer_public)
        mapping = key_root / (name + '-recipient.json')
        write_json(mapping, {identity: str(private)})
        public_dir = Path(actor['credential_home']) / 'public'
        public_dir.mkdir(mode=0o700)
        hint = public_dir / 'authority-public.pem'
        shutil.copyfile(issuer_public, hint)
        write_json(public_dir / 'trust-root-registry-v1.json', {
            'schemaVersion': 1, 'status': 'CONFIGURED',
            'artifactPolicyAuthority': dict(
                acceptedModelFamilies=accepted_models, authorityId=authority, keyId=content_key_id,
                protectionEpochs=[epoch], publicKeyAlgorithm='ed25519',
                publicKeyPath='public/authority-public.pem', publicKeySha256=digest(hint.read_bytes()),
                signatureAlgorithm='ed25519', grantSchema='ndnsf-di-key-grant-v1'),
        })
        metadata_command = [prefix / 'bin/ndnsf-identity-check', '--credential-metadata',
                            actor['credential_home'], identity]
        if image_command is not None:
            metadata_command = image_command(Path(actor['credential_home']),
                                             list(map(str, metadata_command)))
        metadata = json.loads(deployment['run'](metadata_command, env, root))
        offer_entries.append(dict(provider=identity, service=network['service'], signerKeyId=signer,
                                  keyLocatorPrefix=metadata['keyName'],
                                  certificateName=metadata['certificateName']))
        actor['parameters'].update({
            'roles': ','.join(provider_roles[name]), 'grant-authority-public-key': str(hint),
            'recipient-key-map': str(mapping), 'selection-offer-key-file': str(offer),
            'offer-backend': ('onnxruntime-cuda' if name in gpu_providers
                              else 'onnxruntime-cpu'), 'offer-can-provision': True,
            'enable-segment-manifest': True,
            'assembly-timeout-ms': 120000, 'permission-wait-ms': 30000,
            'repo-fetch-timeout-ms': 60000,
        })
        if exact_packet_disk_mib:
            actor['parameters']['exact-packet-disk-mib'] = exact_packet_disk_mib
        if checkpoint_workload is not None:
            actor['parameters'].update({
                'assembly-timeout-ms': max_grant_ttl_ms(), 'repo-fetch-timeout-ms': max_grant_ttl_ms(),
                # Admission reserves source + assembled ceilings for all three components.
                'artifact-cache-max-mib': 393216,
            })
        if tensor_segment_bytes is not None:
            actor['parameters']['tensor-segment-bytes'] = tensor_segment_bytes

    service_fields = dict(model=model_family, modelFamily='wan', modelFormat='onnx',
                          modelRepository='wan-test-fixture', modelRevision='1', dtype='fp32',
                          quantization='none', runtimeBackend='onnxruntime',
                          plannerKind='native-wan-canonical', roles=list(by_role), dependencies=[])
    plan, manifest = root / 'plan.json', root / 'service-manifest.json'
    write_json(plan, dict(version=2, services=[
        dict(service_fields, service=network['service'], executionPolicy='DATA_DRIVEN_V2',
             schemaVersion=3)]))
    write_json(manifest, dict(version=2, services=[
        dict(service_fields, name=network['service'], artifacts=[])]))
    tokenizer = root / 'tokenizer.json'
    write_json(tokenizer, {'version': '1.0', 'model': {'type': 'WordLevel',
        'vocab': {'<pad>': 0, '</s>': 1, 'clip': 2}, 'unk_token': '<pad>'}})

    local_input = None
    if local_model_cache:
        cache = root / 'cache' / 'local-model-cache'
        payloads = cache / 'payloads'
        node_local_payloads = (None if workstation else
                               (slurm_placement or {}).get('platform', {}).get('source_cache_payloads'))
        if node_local_payloads:
            node_local_payloads = Path(node_local_payloads)
            if (not node_local_payloads.is_absolute() or
                    node_local_payloads.resolve(strict=True) != node_local_payloads or
                    not node_local_payloads.is_dir()):
                raise ValueError('invalid Slurm source cache payload directory')
            payloads.mkdir(mode=0o700, parents=True)
            payloads = node_local_payloads
        sources = {}
        for component, (catalog, base) in catalogs.items():
            source = catalog['source']
            sources[component] = {}
            for field, digest_field in (('file', 'digest'),
                                        ('initializer_file', 'initializer_digest')):
                if field not in source:
                    continue
                identity = source[digest_field]
                hex_digest = identity[7:]
                if (len(hex_digest) != 64 or identity != 'sha256:' + hex_digest or
                        any(char not in '0123456789abcdef' for char in hex_digest)):
                    raise ValueError('invalid Wan local-model-cache digest')
                raw = (base / source[field]).resolve(strict=True)
                target = payloads / 'sha256' / hex_digest[:2] / hex_digest
                target.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
                if target.exists():
                    if target.is_symlink() or (not target.samefile(raw) and (
                            not node_local_payloads or deployment['file_digest'](target) != hex_digest)):
                        raise ValueError('duplicate Wan cache digest points to a different file')
                else:
                    try:
                        os.link(raw, target)
                    except OSError as error:
                        if not node_local_payloads or error.errno != errno.EXDEV:
                            raise
                        with tempfile.TemporaryDirectory(dir=target.parent) as pending:
                            copied = Path(pending) / 'payload'
                            shutil.copyfile(raw, copied)
                            if deployment['file_digest'](copied) != hex_digest:
                                raise ValueError('copied Wan cache payload digest differs')
                            os.link(copied, target)
                sources[component][field] = identity
        marker = dict(schema='ndnsf-di-model-source-cache-v1', sources=sources)
        write_json(cache / 'cache-identity.json', marker)
        local_input = dict(mode='source-cache', source_directory=str(cache),
                           source_namespace=digest((cache/'cache-identity.json').read_bytes()))
    else:
        repo_target = dict(repo_node=identities['repo'], provider_identity=identities['repo'],
                           service_prefix=network['repo_service'])
    grant = dict(authority_service=network['artifact_service'], authority_identity=authority,
                 requester_private_key_file=str(user_private),
                 authority_public_key_file=str(issuer_public), protection_epoch=epoch)
    core = dict(requester_identity=requester, authority_identity=identities['controller'],
                group=network['group'], trust_schema_file=str(trust))
    identity = digest(b'ndnsf-wan-fixture/request-v1')
    request = dict(schema='ndnsf-di-native-request-runtime-v1', service=network['service'],
                   provider_names=[identities[role] for role in providers],
                   adapter_composition_digest=identity, task_descriptor_digest=identity,
                   input_layout_digest=identity, security_policy_digest=digest(policy.read_bytes()),
                   ack_timeout_ms=2000,
                   max_candidates=1, max_policy_ms=5000)
    bind_child_timeout(request, actors, child_timeout_ms, checkpoint_workload, wire_320p)

    def requester_config(component):
        catalog, base = catalogs[component]
        catalog = copy.deepcopy(catalog)
        if local_model_cache:
            catalog['source'].pop('file', None)
            catalog['source'].pop('initializer_file', None)
        elif component == 'umt5' or checkpoint_workload is not None:
            for name in ('file', 'initializer_file'):
                if name in catalog['source']:
                    catalog['source'][name] = str(base / catalog['source'][name])
        candidate = layout[component]['candidate_digest']
        model_input = {'mode': 'source'}
        if not local_model_cache:
            model_input.update(repo_target=repo_target,
                               preparation_state_file=str(root/'models'/component/'preparation.json'),
                               private_handle_file=str(root/'models'/component/'handle.json'))
        component_request = dict(request, task=requester_task(catalog))
        if component == 'vae' and vae_no_progress_ms is not None:
            component_request['no_progress_ms'] = vae_no_progress_ms
        return dict(schema='ndnsf-di-native-requester-v1', core=core, grant=grant,
                    request=component_request,
                    catalog=catalog, model_input=model_input,
                    limits=dict(bootstrap_ms=7200000 if checkpoint_workload else 120000,
                                max_prepared_entries=6,
                                max_prepared_bytes=512 << 30 if checkpoint_workload else 512 << 20,
                                max_assembled_bytes=catalog['recipe']['max_assembled_bytes'],
                                max_source_bytes=catalog['recipe']['max_source_bytes']),
                    offer_admission=dict(candidate_digest=candidate, public_key_files=offer_keys,
                        policy=dict(schema='spec180-provider-offer-trust-v1',
                                    candidateDigest=candidate, candidateId=candidate[7:],
                                    trustSchema=namespace + '/trust', entries=offer_entries)))

    wan = copy.deepcopy(fixture['generation']) if checkpoint_workload else {
        name: fixture[name] for name in (
            'latent_shape', 'padded_video_tokens', 'text_width', 'steps', 'shift',
            'guidance', 'seed', 'positive_tokens', 'negative_tokens')}
    clip_parent = root / ('clips' if slurm_placement is not None else 'evidence')
    wan.update(output_directory=str(clip_parent / 'clip'), generation_id='wan-video-' + mode,
               timeout_ms=generation_timeout_ms or (
                   86400000 if checkpoint_workload else 900000),
               inline_limit_bytes=inline_limit)
    # A loop catalog makes the Provider own the whole denoise schedule. Both
    # sides then read the same generation block: the requester sends one call
    # and the DiT Provider loops with exactly these parameters, so the deployed
    # configuration (not an environment variable) decides the schedule.
    if denoise_loop or catalogs['dit'][0].get('denoise_loop'):
        wan['single_request'] = True
        loop = dict(steps=int(wan['steps']), guidance=float(wan['guidance']),
                    shift=float(wan['shift']))
        for actor in actors:
            if actor['kind'] != 'provider':
                continue
            roles = str(actor['parameters'].get('roles', '')).split(',')
            if any(role.startswith('/dit/') for role in roles):
                actor['parameters']['wan-denoise-loop'] = json.dumps(loop, sort_keys=True)
    if checkpoint_workload and mode != 'single':
        # A real VAE edge can exceed the default 4096 segments.
        request['max_segments'] = 16384
    for component, config_name in (('dit', 'denoiser_config_file'), ('vae', 'decoder_config_file')):
        base = workload / component if checkpoint_workload else catalogs[component][1]
        base.mkdir(mode=0o700, exist_ok=True)
        path = base / 'requester.json'
        write_json(path, requester_config(component))
        wan[config_name] = str(path)
    main = requester_config('umt5')
    if local_input:
        main['model_input'] = local_input
    main.update(wan_generation=wan, fixed_placement={
        'role_providers': {role: identities[provider] for role, provider in by_role.items()}})
    if capture_fixture_trace:
        main.update(test_only=True, test_wan_fixture_trace=True)
        if checkpoint_workload:
            main['test_wan_fixture_trace_max_bytes'] = 2 << 30
    artifact_authority = dict(authority=dict(
        authority_private_key_file=str(issuer_private), content_key_file=str(content),
        content_key_id=content_key_id, protection_epoch=epoch,
        requester_public_key_files={requester: str(user_public)},
        recipient_public_key_files=recipients, allowed_model_manifests=sorted(publication_sources),
        publication_sources=publication_sources),
        max_grant_ttl_ms=(max_grant_ttl_ms() if checkpoint_workload else 900000))
    ledger_path = root / 'installed.json'
    if ledger is not None:
        write_json(ledger_path, ledger)
    path = root / 'deployment.json'
    config = dict(
        schema='ndnsf-di-deployment-v1', deployment_id='wan-video-' + mode,
        release=dict(prefix=str(prefix), manifest=str(ledger_path)),
        platform=dict(kind='minindn', topology=str(topology),
                      topology_sha256=digest(topology.read_bytes())),
        nodes=[dict(id=node, host=node, cpus=8,
                    gpu_devices=([str(local_gpu_device)]
                                 if node in {PROVIDERS[int(p.split('-')[1])] for p in gpu_providers}
                                 else []), nfd=dict(
            mode='managed', socket=str(root / 'sockets' / (node + '.sock')),
            address='127.0.0.1', port=6363)) for node in HOSTS],
        actors=actors, network=network,
        security=dict(trust_schema=str(trust), controller_policy=str(policy),
                      controller_certificate=certificates['controller']),
        storage={**{key + '_root': str(root / key) for key in
                    ('cache', 'evidence', 'repo', 'scratch', 'state')},
                 'max_bytes': 192 << 30 if checkpoint_workload else 512 << 20},
        model=dict(plan=str(plan), manifest=str(manifest), tokenizer=str(tokenizer)),
        requester=main, artifact_authority=artifact_authority)
    if workstation is not None:
        local = copy.deepcopy(config)
        local['deployment_id'] += '-workstation'
        local['platform'] = {'kind': 'host'}
        local['nodes'] = [workstation['node']]
        local['storage']['max_bytes'] = workstation.get('storage_max_bytes',
                                                        local['storage']['max_bytes'])
        for actor in local['actors']:
            if actor['id'] in ('requester', external_provider):
                actor['node'] = workstation['node']['id']
                if actor['id'] == external_provider:
                    actor['resources']['cpus'] = max(1, workstation['node']['cpus'] - 1)
            else:
                for field in ('node', 'credential_home', 'resources', 'parameters', 'file_keyring'):
                    actor.pop(field, None)
                actor['external'] = True
        local['security'].pop('controller_policy')
        local['artifact_authority'] = {}
        write_json(root / 'workstation.json', local)

        next(actor for actor in config['actors'] if actor['kind'] == 'requester')['external'] = True
        config['requester'] = {}
        config['service_window_seconds'] = workstation['service_window_seconds']
        config['requester_edge'] = workstation['requester_edge']
        for actor in config['actors']:
            if actor['kind'] == 'provider' and actor['id'] != external_provider:
                actor['parameters']['cache-compatibility-source-dir'] = local_input['source_directory']
        slurm_placement = dict(slurm_placement, external_providers=[external_provider])
    if slurm_placement is not None:
        deployment['apply_slurm_placement'](config, slurm_placement)
        if capture_fixture_trace:
            for actor in config['actors']:
                if actor['kind'] == 'provider' and actor.get('resources', {}).get('gpu_devices'):
                    actor['parameters']['capture-ort-profiles'] = True
    write_json(path, config)
    return path


def prepare_warm(cold_path):
    root = cold_path.parent
    cold = json.loads(cold_path.read_bytes())
    for actor in cold['actors']:
        if actor['kind'] != 'provider':
            continue
        parameters = actor.setdefault('parameters', {})
        if parameters.setdefault('enable-segment-manifest', True) is not True:
            raise ValueError('warm Wan run requires a cold deployment with signed segment manifests')
    main = cold['requester']
    generation = main['wan_generation']
    if not (root / 'workload/fixture.json').is_file():
        raise ValueError('warm preparation requires a generated Wan fixture')
    if not (Path(generation['output_directory']) / 'manifest.json').is_file():
        raise ValueError('warm preparation requires a completed cold clip')
    def bind_handle(config):
        model = config['model_input']
        handle = Path(model['private_handle_file'])
        handle.resolve().relative_to(root / 'models')
        if model['mode'] != 'source' or not handle.is_file():
            raise ValueError('warm preparation requires a cold private model handle')
        model['mode'] = 'stored'
        del model['preparation_state_file']
        source = config['catalog']['source']
        for field in ('file', 'initializer_file'):
            source.pop(field, None)

    files = {}
    if main['model_input']['mode'] != 'source-cache':
        bind_handle(main)
        for component in ('denoiser', 'decoder'):
            field = component + '_config_file'
            path = Path(generation[field]).resolve()
            path.relative_to(root / 'workload')
            secondary = json.loads(path.read_bytes())
            bind_handle(secondary)
            path = path.with_name('requester-warm.json')
            files[path] = secondary
            generation[field] = str(path)
    generation['output_directory'] = str(Path(generation['output_directory']).with_name('clip-warm'))
    output = root / 'deployment-warm.json'
    files[output] = cold
    if any(path.exists() for path in files):
        raise FileExistsError('warm fixture configuration already exists')
    created = []
    try:
        for path, value in files.items():
            with path.open('x', encoding='utf-8') as stream:
                created.append(path)
                json.dump(value, stream, sort_keys=True, separators=(',', ':'))
                stream.write('\n')
    except Exception:
        for path in created:
            path.unlink()
        raise
    return output


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--warm-from', type=Path, help='cold fixture deployment.json')
    parser.add_argument('--prefix', type=Path)
    parser.add_argument('--builder', type=Path)
    parser.add_argument('--checkpoint-workload', type=Path,
                        help='explicit real-checkpoint experiment manifest; no tiny builder')
    parser.add_argument('--output', type=Path)
    parser.add_argument('--namespace', default='/ndnsf-test/wan')
    parser.add_argument('--mode', choices=('single', 'tp', 'pp', 'pp-tp', 'tp-pp'))
    parser.add_argument('--inline-limit-bytes', type=int, default=4096)
    parser.add_argument('--exact-packet-disk-mib', type=int,
                        help='original packet retention quota (checkpoint defaults: PP 65537 MiB, '
                             'TP and Hybrid 96 GiB; leave room for Core response originals)')
    parser.add_argument('--tensor-segment-bytes', type=int)
    parser.add_argument('--vae-no-progress-ms', type=int,
                        help='override the checkpoint decoder request no-progress interval')
    parser.add_argument('--child-timeout-ms', type=int,
                        help='override one child request budget (max 3600000, the grant TTL cap)')
    parser.add_argument('--generation-timeout-ms', type=int,
                        help='override the whole generation budget (max 259200000)')
    parser.add_argument('--capture-fixture-trace', action='store_true')
    parser.add_argument('--tile-dit', action='store_true')
    parser.add_argument('--wire-320p', action='store_true',
                        help='tiny fixture with real 320p wire geometry (24x320x320 response)')
    parser.add_argument('--proportional-layout', action='store_true',
                        help='use the tiny fixture with a later PP cut and unequal PP-to-TP ranks')
    parser.add_argument('--chunked-vae', action='store_true',
                        help='use the tiny PP fixture with local VAE chunk execution')
    parser.add_argument('--local-model-cache', action='store_true')
    parser.add_argument('--mixed-backend', action='store_true',
                        help='require UMT5 roles on a CPU Provider and DiT/VAE roles on CUDA')
    parser.add_argument('--single-gpu-layout', choices=('pp', 'tp', 'pp-tp', 'tp-pp'),
                        help='choose the local DiT cut in the tiny single-provider fixture')
    parser.add_argument('--denoise-loop', action='store_true',
                        help='run the toy DiT schedule in one full-graph Provider request')
    parser.add_argument('--local-gpu-device', type=int,
                        help='assign this local CUDA device to the DiT/VAE Providers')
    parser.add_argument('--slurm-placement', type=Path,
                        help='JSON for allocation nodes, Provider slots and optional workstation')
    args = parser.parse_args()
    if args.inline_limit_bytes <= 0:
        parser.error('--inline-limit-bytes must be positive')
    if args.exact_packet_disk_mib is not None and args.exact_packet_disk_mib < 0:
        parser.error('--exact-packet-disk-mib must be nonnegative')
    if args.tensor_segment_bytes is not None and args.tensor_segment_bytes <= 0:
        parser.error('--tensor-segment-bytes must be positive')
    if args.vae_no_progress_ms is not None:
        if not args.checkpoint_workload or not 0 < args.vae_no_progress_ms <= max_grant_ttl_ms():
            parser.error('--vae-no-progress-ms requires a checkpoint and must be in [1, 3600000]')
    if args.child_timeout_ms is not None and not 0 < args.child_timeout_ms <= max_grant_ttl_ms():
        parser.error('--child-timeout-ms must be in [1, %d]' % max_grant_ttl_ms())
    if args.generation_timeout_ms is not None and not 0 < args.generation_timeout_ms <= 259200000:
        parser.error('--generation-timeout-ms must be in [1, 259200000]')
    if args.mixed_backend and ((not args.slurm_placement and args.local_gpu_device is None) or
                               args.mode not in ('single', 'tp', 'pp', 'pp-tp', 'tp-pp')):
        parser.error('--mixed-backend requires Slurm or a local GPU, with single/TP/PP/HYBRID')
    if args.proportional_layout and (args.checkpoint_workload or args.tile_dit or
                                   args.mode not in ('pp', 'pp-tp')):
        parser.error('--proportional-layout requires a tiny pp or pp-tp fixture without --tile-dit')
    if args.wire_320p and (args.checkpoint_workload or args.proportional_layout or
                           args.chunked_vae or args.tile_dit or args.mode in (None, 'single')):
        parser.error('--wire-320p applies only to the generated tiny fixture')
    if args.mode == 'single' and args.tile_dit:
        parser.error('--tile-dit requires a split layout')
    if args.denoise_loop and (args.checkpoint_workload or args.mode != 'single' or
                              args.single_gpu_layout):
        parser.error('--denoise-loop requires a generated single-provider full graph')
    if args.single_gpu_layout and (args.checkpoint_workload or args.mode != 'single'):
        parser.error('--single-gpu-layout requires a generated single-provider fixture')
    if args.chunked_vae and (args.checkpoint_workload or args.tile_dit or
                            args.proportional_layout or args.mode != 'pp'):
        parser.error('--chunked-vae requires a tiny pp fixture without other fixture options')
    os.umask(0o077)
    placement = None
    if args.slurm_placement:
        if not args.local_model_cache or not args.mode or args.warm_from:
            parser.error('--slurm-placement requires a cold --mode and --local-model-cache')
        placement = json.loads(args.slurm_placement.read_bytes())
        if (not isinstance(placement, dict) or
                not {'platform', 'release', 'nodes'} <= set(placement) or
                set(placement) - {'platform', 'release', 'nodes', 'provider_slots', 'workstation'}):
            parser.error('Slurm placement requires platform, release, and nodes')
        if placement['platform'].get('kind') != 'slurm-apptainer':
            parser.error('Slurm placement requires platform.kind=slurm-apptainer')
        nodes = placement['nodes']
        if (not isinstance(nodes, list) or not 1 <= len(nodes) <= len(PROVIDERS) or
                any(not isinstance(node, dict) for node in nodes)):
            parser.error('Slurm placement requires a valid Wan Provider node list')
        gpu_count = placement['platform'].get('slurm', {}).get('gpu', {}).get('count')
        expected_devices = ['allocated:' + str(index) for index in range(gpu_count or 0)]
        if any(node.get('gpu_devices') != expected_devices for node in nodes):
            parser.error('Tiger Wan requires the node GPU devices declared by the platform')
        slots = placement.get('provider_slots')
        # -1 marks a CPU Provider that shares the node without claiming a GPU.
        if slots is not None and (not isinstance(slots, list) or not slots or
                                  any(not isinstance(slot, list) or len(slot) != 2 or
                                      any(type(value) is not int for value in slot) or
                                      not 0 <= slot[0] < len(nodes) or
                                      not (slot[1] == -1 or
                                           0 <= slot[1] < len(expected_devices))
                                      for slot in slots)):
            parser.error('Tiger Wan provider slots must map each Provider to a node GPU or -1')
        if slots is not None:
            gpu_slots = [(slot[0], slot[1]) for slot in slots if slot[1] >= 0]
            if len(set(gpu_slots)) != len(gpu_slots):
                parser.error('Tiger Wan provider slots must not reuse one node GPU')
        if 'workstation' in placement:
            local = placement['workstation']
            fields = {'node', 'requester_edge', 'service_window_seconds'}
            if (not isinstance(local, dict) or
                    not fields <= set(local) <= fields | {'storage_max_bytes'} or
                    not isinstance(local['node'], dict) or
                    local['node'].get('host') != 'local' or local['node'].get('gpu_devices') != [] or
                    type(local['node'].get('cpus')) is not int or local['node']['cpus'] < 1 or
                    not isinstance(local['node'].get('nfd'), dict) or
                    local['node']['nfd'].get('mode') != 'external'):
                parser.error('workstation placement requires one local node with an external NFD')
            limit = local.get('storage_max_bytes', 1)
            if type(limit) is not int or limit < 1:
                parser.error('workstation storage_max_bytes must be positive')
            if (not args.prefix or not args.mixed_backend or not slots or
                    any(slot[1] < 0 for slot in slots)):
                parser.error('workstation placement requires a local --prefix, --mixed-backend and CUDA slots')
    if args.warm_from:
        if args.wire_320p or args.exact_packet_disk_mib is not None or any((
                args.prefix, args.builder, args.output, args.mode,
                args.capture_fixture_trace, args.tile_dit, args.local_model_cache,
                args.tensor_segment_bytes,
                args.checkpoint_workload)):
            parser.error('--warm-from uses the cold deployment paths')
        print(prepare_warm(args.warm_from.resolve()))
    else:
        if (not args.output or not args.mode or (placement is None and not args.prefix) or
                (args.builder and args.checkpoint_workload) or
                (placement is None and not (args.builder or args.checkpoint_workload))):
            parser.error('cold preparation requires prefix/output/mode and one builder or workload')
        prefix = args.prefix.resolve() if args.prefix else Path(placement['release']['prefix'])
        print(prepare(
            root=args.output.resolve(), prefix=prefix,
            builder=args.builder.resolve() if args.builder else None,
            mode=args.mode, namespace=args.namespace, inline_limit=args.inline_limit_bytes,
            exact_packet_disk_mib=args.exact_packet_disk_mib,
            capture_fixture_trace=args.capture_fixture_trace, tile_dit=args.tile_dit,
            tensor_segment_bytes=args.tensor_segment_bytes, wire_320p=args.wire_320p,
            checkpoint_workload=args.checkpoint_workload.resolve() if args.checkpoint_workload else None,
            local_model_cache=args.local_model_cache, vae_no_progress_ms=args.vae_no_progress_ms,
            local_gpu_device=args.local_gpu_device, slurm_placement=placement,
            proportional_layout=args.proportional_layout, chunked_vae=args.chunked_vae,
            child_timeout_ms=args.child_timeout_ms, generation_timeout_ms=args.generation_timeout_ms,
            mixed_backend=args.mixed_backend, single_gpu_layout=args.single_gpu_layout,
            denoise_loop=args.denoise_loop))


if __name__ == '__main__':
    main()
