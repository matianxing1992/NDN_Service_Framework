#!/usr/bin/env python3
"""Freeze a CPU MiniNDN profile using the installed Qwen adapter and tokenizer."""

import argparse
import hashlib
from itertools import combinations
import json
from pathlib import Path
import subprocess

from model_assets import read_json, validate_manifest
from qwen_catalog_layout import declared_qwen_layout_roles

LAYOUTS = {
    'pp12': ([12, 16], [1, 1]),
    'pp14': ([14, 14], [1, 1]),
    'pp16': ([16, 12], [1, 1]),
    'tp': ([28], [2]),
    'pp3': ([12, 8, 8], [1, 1, 1]),
    'hybrid3': ([14, 14], [2, 1]),
    'hybrid4': ([12, 8, 8], [2, 1, 1]),
    'pp4': ([7, 7, 7, 7], [1, 1, 1, 1]),
    'tp2x2': ([14, 14], [2, 2]),
}
# Spec 290 PP-2 cuts: front k layers, back 28-k layers.
for _k in range(1, 28):
    LAYOUTS[f'pp{_k:02d}'] = ([_k, 28 - _k], [1, 1])


ADAPTIVE_LAYER_PROFILE_KEYS = {
    'layers', 'hidden', 'vocab', 'weight_bytes', 'embedding_bytes',
    'kv_bytes_per_token', 'kv_bytes_at_ref_context', 'ref_context_tokens',
    'activation_bytes', 'workspace_bytes', 'transient_bytes'}
ADAPTIVE_LAYER_PROFILE_REQUIRED = {
    'layers', 'hidden', 'vocab', 'weight_bytes', 'embedding_bytes',
    'activation_bytes', 'workspace_bytes', 'transient_bytes'}


def load_layer_resource_profile(path):
    """Validate one Spec 295 whole-model layer resource profile."""
    profile = read_json(path)
    if (not isinstance(profile, dict) or
            set(profile) - ADAPTIVE_LAYER_PROFILE_KEYS or
            ADAPTIVE_LAYER_PROFILE_REQUIRED - set(profile)):
        raise ValueError('Invalid layer resource profile fields')
    for field, value in profile.items():
        if type(value) is not int or value < 0:
            raise ValueError('Invalid layer resource profile value: ' + field)
    if profile['layers'] <= 0 or (
            'ref_context_tokens' in profile and profile['ref_context_tokens'] <= 0):
        raise ValueError('Invalid layer resource profile bounds')
    if 'kv_bytes_per_token' not in profile and not (
            'kv_bytes_at_ref_context' in profile and 'ref_context_tokens' in profile):
        raise ValueError('Layer resource profile requires KV bytes per token')
    return profile


def freeze(args):
    resources = args.prefix / 'share/ndnsf/Experiments'
    base = read_json(resources / 'profiles/qwen06b-tp-cpu.json')
    fixtures = resources / 'fixtures/native-deployment'
    recipe = resources / 'recipes/qwen3-0.6b-int4.json'
    assets = validate_manifest(args.asset_manifest, read_json(recipe))
    root = args.output
    root.mkdir(mode=0o700)

    def artifact(name, data):
        (root / name).write_bytes(data)
        return dict(path=name, bytes=len(data), sha256=hashlib.sha256(data).hexdigest())

    def invoke(binary, *argv):
        return subprocess.check_output([args.prefix / 'bin' / binary, *argv],
                                       stdin=subprocess.DEVNULL, timeout=60, cwd=root)

    score = args.score or ('request-cost-v2' if args.adaptive else 'preparation-and-network')
    if score == 'request-cost-v2' and not args.calibration:
        raise ValueError('request-cost-v2 requires a calibration')
    if args.adaptive:
        # The Spec 295 adaptive splitter derives PP-K/TP/Hybrid layouts at
        # request time from a whole-model source catalog. A layout argument is
        # accepted only for CLI compatibility and does not change that base.
        if args.layout and len(args.layout) != 1:
            raise ValueError('Adaptive profile accepts at most one base layout')
        if args.fixed:
            raise ValueError('Adaptive profile requires dynamic placement')
        if not args.layer_resource_profile:
            raise ValueError('Adaptive profile requires --layer-resource-profile')
        specs = [dict(layer_counts=LAYOUTS[name][0], tensor_degrees=LAYOUTS[name][1])
                 for name in (args.layout or [])]
        derived = read_json(fixtures / 'qwen06b-full-catalog.json')
        derived['splitter']['adaptive'] = True
        derived['splitter']['layer_resource_profile'] = load_layer_resource_profile(
            args.layer_resource_profile)
        # Keep the whole-model catalog's own recipe ceiling. The whole-model
        # catalog already allows 3,392,676,128 B, which covers the largest
        # k=27 stage (2,957,684,736 B required by Spec 290/295); per-role
        # maxAssembledBytes is still clamped by the C11 headroom formula.
        if args.max_assembled_bytes is not None:
            if args.max_assembled_bytes <= 0:
                raise ValueError('max assembled bytes must be positive')
            derived['recipe']['max_assembled_bytes'] = args.max_assembled_bytes
    else:
        if not args.layout:
            raise ValueError('Profile requires --layout')
        specs = [dict(layer_counts=LAYOUTS[name][0], tensor_degrees=LAYOUTS[name][1])
                 for name in args.layout]
        request = dict(catalog=read_json(fixtures / 'qwen06b-full-catalog.json'),
                       layouts=specs, max_candidates=len(specs))
        (root / 'domain.json').write_text(json.dumps(request))
        derived = json.loads(invoke('DI_NativeRequester', '--derive-qwen-layouts', root / 'domain.json'))
        # Charge all shared weights to each stage, even an intermediate one.
        # This frozen CPU source contains 918,786,048 B of canonical weights.
        # Source-bound tensor lowering also retains unsliced material alongside
        # the derived entry set. Budget both before admitting any rank.
        # Allow 14 MiB per
        # layer for <10 MiB of initializers plus graph/packing overhead. A TP
        # rank retains the whole stage allowance, including replicated tensors.
        mib = 1 << 20
        tensor = any(max(layout['tensor_degrees']) > 1 for layout in specs)
        derived['recipe']['max_assembled_bytes'] = (
            2 * derived['recipe']['max_source_bytes'] if tensor else 1088 * mib)
        if args.max_assembled_bytes is not None:
            if args.max_assembled_bytes <= 0:
                raise ValueError('max assembled bytes must be positive')
            derived['recipe']['max_assembled_bytes'] = args.max_assembled_bytes
        split = derived['splitter']
        for layout in split.get('layouts', [split]):
            for role, (begin, end) in zip(layout['roles'], layout['layer_ranges']):
                weights = min(1024, 640 + (end - begin) * 14) * mib
                layout['weight_bytes_by_role'][role] = weights
                layout['resources_by_role'][role].update(
                    weight_bytes=weights, workspace_bytes=384 * mib,
                    activation_bytes=256 * mib, transient_bytes=256 * mib)
    split = derived['splitter']
    catalog = json.dumps(derived, separators=(',', ':')).encode()
    rendering = base['rendering']
    question = base['turns'][0]
    context = ' Sunlight travels through the atmosphere and scatters.'
    prompts = {16: 'Explain daylight.', 24: question, 64: question + context * 4,
               256: question + context * 23 + ' Explain.'}
    text = rendering['userPrefix'] + prompts[args.input_tokens] + rendering['assistantSuffix']
    (root / 'prompt.txt').write_text(text)
    tokens = json.loads(invoke(
        'ndnsf-di-tokenize-input', '--tokenizer', assets['tokenizer'],
        '--tokenizer-digest', 'sha256:' + read_json(recipe)['files']['tokenizer']['sha256'],
        '--text-file', root / 'prompt.txt', '--no-special-tokens'))
    if tokens['decodedText'] != text or tokens['addSpecialTokens'] or len(tokens['tokenIds']) != args.input_tokens:
        raise ValueError('Unexpected Qwen prompt encoding')
    turn = dict(input_tokens=tokens['tokenIds'], generation=dict(maxNewTokens=args.output_tokens))
    if args.star_topology:
        if args.providers not in (2, 3, 4):
            raise ValueError('Star topology requires two to four Providers')
        names = [f'provider{index}' for index in range(args.providers)]
        node_names = ['requester', 'router'] + names
        link = (f'delay={args.link_delay} bw={args.link_bandwidth} '
                f'loss={args.link_loss}')
        links = [f'{leaf}:router {link}' for leaf in ['requester'] + names]
        topology = ('[nodes]\n' + ''.join(f'{n}: _\n' for n in node_names) +
                    '\n[links]\n' + '\n'.join(links) + '\n')
    else:
        names = ['control', 'worker', 'worker2', 'worker3'][:args.providers]
        links = [f'{a}:{b} delay=0.5ms bw=1000' for a, b in combinations(names, 2)]
        topology = '[nodes]\n' + ''.join(f'{n}: _\n' for n in names) + '\n[links]\n' + '\n'.join(links) + '\n'
    profile = {key: base[key] for key in
               ('model', 'canonicalGraphIdentity', 'requestIdentities', 'budgets')}
    profile['budgets']['maxPreparedBytes'] = 6417469728
    profile['budgets']['storageBytes'] = read_json(
        resources / 'profiles/qwen06b-pp-cpu.json')['storageBytes']
    if args.queue_wait_bound_ms_per_item is not None:
        if args.queue_wait_bound_ms_per_item < 0:
            raise ValueError('queue wait bound must be nonnegative')
        profile['budgets']['queueWaitBoundMsPerItem'] = args.queue_wait_bound_ms_per_item
    profile.update(schema='ndnsf-experiment-local-profile-v1', id='qwen-placement-cpu',
                   placementMode='dynamic', requireResourceEvidence=True,
                   probeRefresh=args.refresh, placementScoreMode=score,
                   plannerKind='onnx-dag', fixture=dict(turns=[turn, turn]),
                   assetRecipe=artifact('recipe.json', recipe.read_bytes()),
                   catalog=artifact('catalog.json', catalog),
                   generationOptions=artifact('generation.json',
                                              (resources / base['generationOptions']).read_bytes()),
                   platform=dict(kind='minindn', topology=artifact('topology.conf', topology.encode()),
                                 **({'default_node': 'requester',
                                     'actor_nodes': {'controller': 'requester',
                                                     'authority': 'requester',
                                                     'requester': 'requester',
                                                     'repo': 'requester'}}
                                    if args.star_topology else {})),
                   providers=[dict(node=name, gpu_devices=[], resources={
                       'cpus': 1, 'limit-memory-mib': args.memory_mib,
                       'limit-disk-mib': 4096,
                       'limit-nic-mbps': 1000, 'disk-media': 'ssd', 'nic-interface': name + '-eth0',
                   }) for name in names])
    policy_required = args.adaptive or score == 'request-cost-v2'
    if args.expected_turns is not None:
        if args.expected_turns <= 0:
            raise ValueError('expected turns must be positive')
        profile['expectedTurns'] = args.expected_turns
    if args.max_policy_ms is not None:
        if args.max_policy_ms <= 0 or args.max_policy_ms > (2000 if policy_required else 60000):
            raise ValueError('max policy budget out of range')
        profile['maxPolicyMs'] = args.max_policy_ms
    elif policy_required:
        profile['maxPolicyMs'] = 2000
    if args.max_candidates is not None:
        if not 2 <= args.max_candidates <= 16:
            raise ValueError('max candidates must be within 2..16')
        profile['maxCandidates'] = args.max_candidates
    elif args.adaptive:
        profile['maxCandidates'] = 8
    if args.adaptive:
        profile['adaptive'] = True
        if score == 'request-cost-v2' and not args.calibration:
            raise ValueError('request-cost-v2 requires a calibration')
    if args.layer_resource_profile is not None and not args.adaptive:
        raise ValueError('layer resource profile requires --adaptive')
    if args.star_topology:
        profile['nodes'] = [dict(id=name, host=name, cpus=2, gpu_devices=[])
                            for name in node_names]
    if args.provider_lease_ms is not None:
        for provider in profile['providers']:
            provider['resources']['admission-lease-ttl-ms'] = args.provider_lease_ms
    if args.first_memory_mib is not None:
        profile['providers'][0]['resources']['limit-memory-mib'] = args.first_memory_mib
    if args.fixed is not None:
        roles = declared_qwen_layout_roles(split, single=True)
        if (len(specs) != 1 or len(args.fixed) != len(roles) or
                len(set(args.fixed)) != len(roles) or
                any(i < 0 or i >= args.providers for i in args.fixed) or args.calibration):
            raise ValueError('Fixed control needs one layout and one distinct Provider per role')
        profile['placementMode'] = 'fixed'
        del profile['placementScoreMode']
        for provider in profile['providers']:
            provider['roles'] = []
        for index, role in zip(args.fixed, roles):
            profile['providers'][index]['roles'].append(role)
    if args.rates:
        if args.providers != 3 or args.star_topology:
            raise ValueError('Directional comparison requires three non-star nodes')
        rows = []
        for i, peer in enumerate(names[1:]):
            forward = {'from': names[0], 'to': peer, 'mbps': args.rates[i]}
            if args.swap:
                forward['next_mbps'] = args.rates[1 - i]
            rows.extend((forward, {'from': peer, 'to': names[0], 'mbps': 50}))
        profile['platform']['egress'] = [dict(row, queue_packets=100, delay_us=500)
                                         for row in rows]
    elif args.swap:
        raise ValueError('Swap requires directional rates')
    if args.advisor != 'off':
        if (args.fixed or score not in ('request-cost', 'request-cost-v2',
                                        'preparation-and-network') or
                (not args.adaptive and len(specs) < 2) or
                (score in ('request-cost', 'request-cost-v2') and not args.calibration)):
            raise ValueError('Advice requires independent dynamic requests')
        profile['placementAdvisor'] = args.advisor
    learned = score in ('learned-cost', 'linear-rank')
    if (learned != bool(args.weights) or (learned and (args.fixed or not args.calibration))
            or (args.apply_weights and not learned)):
        raise ValueError('Linear modes require a calibration and a matching weight file')
    if learned:
        if not 0 < args.weights.stat().st_size <= 65536:
            raise ValueError('Invalid placement weights size')
        profile['placementWeights'] = artifact('weights.json', args.weights.read_bytes())
        profile['placementShadow'] = not args.apply_weights
    if args.calibration:
        profile['placementCalibration'] = artifact('calibration.json', args.calibration.read_bytes())
    (root / 'profile.json').write_text(json.dumps(profile, indent=2) + '\n')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--asset-manifest', type=Path, required=True)
    parser.add_argument('--prefix', type=Path, default=Path('/usr/local'))
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--providers', type=int, choices=[2, 3, 4], required=True)
    parser.add_argument('--memory-mib', type=int, required=True)
    parser.add_argument('--first-memory-mib', type=int)
    parser.add_argument('--input-tokens', type=int, choices=[16, 24, 64, 256], default=24)
    parser.add_argument('--output-tokens', type=int, choices=[2, 8, 32], default=2)
    parser.add_argument('--layout', nargs='+', choices=LAYOUTS,
                        help='derived layout(s); optional with --adaptive')
    parser.add_argument('--fixed', type=int, nargs='+', help='Provider indices in role order')
    parser.add_argument('--rates', type=int, nargs=2, metavar=('AB', 'AC'))
    parser.add_argument('--swap', action='store_true')
    parser.add_argument('--refresh', choices=['off', 'short-period', 'periodic', 'paired-short'], default='off')
    parser.add_argument('--score', choices=['network-only', 'preparation-and-network', 'request-cost',
                                           'request-cost-v2', 'learned-cost', 'linear-rank'],
                        default=None,
                        help='placement objective; adaptive defaults to request-cost-v2')
    parser.add_argument('--adaptive', action='store_true',
                        help='freeze a Spec 295 adaptive whole-model catalog')
    parser.add_argument('--layer-resource-profile', type=Path,
                        help='whole-model layer resource profile JSON for --adaptive')
    parser.add_argument('--expected-turns', type=int, default=None,
                        help='expected turns for prepareMs amortization (default 1)')
    parser.add_argument('--max-policy-ms', type=int, default=None,
                        help='placement policy budget; adaptive/request-cost-v2 cap 2000 ms')
    parser.add_argument('--max-candidates', type=int, default=None,
                        help='bounded Top-B candidates; adaptive default 8')
    parser.add_argument('--queue-wait-bound-ms-per-item', type=int, default=None,
                        help='Provider queue-wait bound in milliseconds per item')
    parser.add_argument('--provider-lease-ms', type=int,
                        help='Explicit local Provider execution lease, default from the Provider')
    parser.add_argument('--calibration', type=Path)
    parser.add_argument('--advisor', choices=['off', 'shadow', 'online'], default='off')
    parser.add_argument('--weights', type=Path)
    parser.add_argument('--apply-weights', action='store_true')
    parser.add_argument('--star-topology', action='store_true',
                        help='generate requester/router/providerN star topology')
    parser.add_argument('--link-bandwidth', type=int, default=1000,
                        help='leaf-router link bandwidth in Mbps for star topology')
    parser.add_argument('--link-delay', default='1ms',
                        help='leaf-router one-way delay for star topology')
    parser.add_argument('--link-loss', default='0',
                        help='leaf-router loss percentage for star topology')
    parser.add_argument('--max-assembled-bytes', type=int, default=None,
                        help='override catalog recipe maxAssembledBytes for large stages')
    options = parser.parse_args()
    options.output = options.output.absolute()
    freeze(options)
