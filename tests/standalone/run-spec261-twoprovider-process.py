#!/usr/bin/env python3
"""Run Spec 261 source partitions through the native Requester and Providers.

The driver owns only process lifecycle and private NFD/PIB/TPM setup.  The
request, grant verification, provider execution, response decoding, and
numerical oracle remain in the C++ production executables.
"""

import argparse
import sys, json
import hashlib, os, shutil, subprocess, tempfile, time, sqlite3, struct
import re as regex
from cryptography.hazmat.primitives.serialization import load_pem_public_key, Encoding, PublicFormat
from cryptography.hazmat.backends import default_backend
from pathlib import Path
ROOT=Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT/'tests/standalone'))
import importlib.util
s=importlib.util.spec_from_file_location('b1', str(ROOT/'tests/standalone/run-spec182-native-grant-process.py')); b=importlib.util.module_from_spec(s); s.loader.exec_module(b)
b.install_termination_handlers()
parser=argparse.ArgumentParser(description=__doc__)
parser.add_argument('--build', type=Path, default=Path(os.environ.get("SPEC185_BUILD_DIR", ROOT / "build")))
parser.add_argument('--run-root', type=Path, default=None,
                    help='retain the raw run under this directory')
parser.add_argument('--restart-provider2', action='store_true',
                    help='stop and restart the second Provider before a second request')
repeat_mode = parser.add_mutually_exclusive_group()
repeat_mode.add_argument('--repeat', action='store_true',
                         help='issue two independent requests from the same Requester process')
repeat_mode.add_argument('--restart-requester', action='store_true',
                         help='start a new Requester for the second request with both Providers live')
parser.add_argument('--no-local-nfd', action='store_true',
                    help='use external per-actor transports instead of a private NFD')
parser.add_argument('--revoke', action='store_true',
                    help='revoke the Provider identity from the real Controller before the request')
parser.add_argument('--compare-cuts', action='store_true',
                    help='compare two component cuts of the same Conv model through V4 placement')
parser.add_argument('--source-model', action='store_true',
                    help='use the requester source for the two-cut Conv test instead of a stored handle')
parser.add_argument('--memory-cut-pair', action='store_true',
                    help='repeat the two-cut request after reducing the Suffix Provider RAM cap')
parser.add_argument('--cross-candidate-links', action='store_true',
                    help='give each Conv cut a different feasible Provider direction')
parser.add_argument('--ndnping-reference', action='store_true',
                    help='record standard peer ndnping after the cross-candidate request')
parser.add_argument('--whole-model-tp', action='store_true',
                    help='tensor-parallelize the full Conv graph across two Providers')
parser.add_argument('--int8-weights', action='store_true',
                    help='compare component cuts of the same Conv with INT8 QDQ weights')
parser.add_argument('--central-permit', action='store_true',
                    help='reserve the selected Provider group with one native permit')
parser.add_argument('--hybrid-providers', type=int, choices=[3, 4],
                    help='place the four hybrid roles on three or four independent Providers')
args=parser.parse_args()
if args.ndnping_reference and not args.cross_candidate_links:
 parser.error('--ndnping-reference requires --cross-candidate-links')
if args.ndnping_reference:
 for program in ('ndnping', 'ndnpingserver', 'nfdc'):
  if not shutil.which(program):
   parser.error('standard NDN diagnostics require ' + program)
if args.central_permit and (not (args.whole_model_tp or args.hybrid_providers) or args.restart_provider2):
 parser.error('--central-permit requires a fixed-boot TP or hybrid layout')
if args.hybrid_providers and (args.whole_model_tp or args.restart_provider2 or args.compare_cuts or
                              args.memory_cut_pair or args.cross_candidate_links or args.int8_weights or
                              args.revoke):
 parser.error('--hybrid-providers uses the original Conv hybrid graph without other case modifiers')
if args.memory_cut_pair and (not args.compare_cuts or args.revoke):
 parser.error('--memory-cut-pair requires --compare-cuts and no revocation')
if args.cross_candidate_links and (args.memory_cut_pair or args.restart_provider2 or args.revoke):
 parser.error('--cross-candidate-links runs one cold request without a Provider restart or revocation')
if args.whole_model_tp and (args.compare_cuts or args.cross_candidate_links or args.revoke):
 parser.error('--whole-model-tp requires the two-rank source plan without cut comparison or revocation')
if args.int8_weights and (args.memory_cut_pair or args.cross_candidate_links or
                          args.whole_model_tp or args.revoke):
 parser.error('--int8-weights isolates the weight encoding in the component-cut fixture')
if args.cross_candidate_links or args.int8_weights:
 args.compare_cuts = True
wide_conv = args.memory_cut_pair or args.cross_candidate_links
if (args.repeat or args.restart_requester) and (
    not args.compare_cuts or args.restart_provider2 or args.revoke or
    wide_conv or args.int8_weights or args.source_model):
 parser.error('repeating requires stored --compare-cuts without Provider restart or revocation')
if args.source_model and (not args.compare_cuts or wide_conv or args.int8_weights):
 parser.error('--source-model requires the standard --compare-cuts model')
compare_placements = args.compare_cuts or args.whole_model_tp
uses_repo = compare_placements and not args.source_model
provider_tags = ['provider', *(f'provider{i}' for i in range(2, (args.hybrid_providers or 2) + 1))]
provider_ids = {tag: '/example/hello/' + tag for tag in provider_tags}
hybrid_placement = {}
if args.hybrid_providers:
 owners = provider_tags if len(provider_tags) == 4 else provider_tags + [provider_tags[0]]
 hybrid_placement = dict(zip(('Prefix', 'Rank0', 'Rank1', 'Suffix'), owners))
BUILD=args.build.resolve()
if uses_repo:
 repo_bin=b.native_program(BUILD,'DistributedRepoServer',source_subdir='NDNSF-DistributedRepo')
CONTROLLER=b.native_program(BUILD, 'App_ServiceController'); AUTHORITY=b.native_program(BUILD, 'DI_NativeArtifactAuthority'); PROVIDER=b.native_program(BUILD, 'di-native-provider'); REQUESTER=b.native_program(BUILD, 'DI_NativeRequester'); WORKER=b.native_program(BUILD, "DI_NativeOnnxAssemblyWorker", source_subdir="", installed_subdir="libexec/ndnsf-di")
# make descriptor/catalog.  These helpers are deliberately pure Python fixture
# metadata; the process driver must not import the native Python wrapper when
# the selected C++ binaries are sanitizer-instrumented.
sys.path.insert(0, str(ROOT/'tests/standalone'))
from di_native_fixture import adapter_descriptor, canonical_bytes, digest, model_descriptor, fixture_path
def dg(x): return 'sha256:'+hashlib.sha256(x.encode()).hexdigest()
src=(ROOT/'tests/fixtures/spec261/conv-single.onnx').read_bytes(); src_digest='sha256:'+hashlib.sha256(src).hexdigest()
PLANNING_DIGEST='sha256:6c3e39cb7fd9f6ca6e4358e6a66809462f4f0c07f731b25810fbf1665ffe8b06'
CANONICAL_DIGEST='sha256:1a8a259dedba38f4c99641532b99c9e42c2fa5e6f1391104ff242a930b296a22'
ad=adapter_descriptor('spec261','1',dg('fixture-adapter-state'),'fixture-abi-v1',('onnx',),('task',),('onnxruntime',),('float32',),dg('fixture-input-schema'),dg('fixture-options-schema'),dg('fixture-result-schema'),dg('fixture-graph-schema'),dg('fixture-split-schema'),dg('fixture-state-schema'),True,True,True)
model=model_descriptor('ConvSingle',dg('conv-single-content'),dg('conv-single-semantics'),PLANNING_DIGEST,'onnx','float32',ad)
if args.whole_model_tp:
 import numpy as np
 import onnx
 tp_model = onnx.load_model_from_string(src)
 if [node.op_type for node in tp_model.graph.node] != ['Mul', 'Conv', 'Relu', 'Identity']:
  raise ValueError('the tracked Conv fixture no longer has the expected operators')
 # The terminal Gather reconstructs all Conv channels on the result rank.
 # Compute a fresh reference because the original graph ends in Relu.
 del tp_model.graph.node[2:]
 channel_count = tp_model.graph.output[0].type.tensor_type.shape.dim[1].dim_value
 tp_model.graph.initializer.append(onnx.helper.make_tensor(
  'result_channels', onnx.TensorProto.INT64, [channel_count], range(channel_count)))
 tp_model.graph.node.append(onnx.helper.make_node(
  'Gather', [tp_model.graph.node[-1].output[0], 'result_channels'],
  [tp_model.graph.output[0].name], axis=1))
 tp_model = onnx.shape_inference.infer_shapes(tp_model)
 onnx.checker.check_model(tp_model)
 src = tp_model.SerializeToString()
 src_digest = 'sha256:' + hashlib.sha256(src).hexdigest()
 model['content_digest'] = src_digest
 model['semantics_digest'] = dg('conv-single-pre-activation')
if args.int8_weights:
 import numpy as np
 import onnx
 int8_model = onnx.load_model_from_string(src)
 weight = next(tensor for tensor in int8_model.graph.initializer if tensor.name == 'w_conv')
 fp32_weight = onnx.numpy_helper.to_array(weight)
 weight_scale = np.float32(np.max(np.abs(fp32_weight)) / 127)
 packed_weight = np.rint(fp32_weight / weight_scale).clip(-127, 127).astype(np.int8)
 weight.CopyFrom(onnx.numpy_helper.from_array(packed_weight, 'w_conv_int8'))
 int8_model.graph.initializer.append(onnx.numpy_helper.from_array(weight_scale, 'w_conv_scale'))
 conv_index = next(index for index, node in enumerate(int8_model.graph.node)
                   if node.op_type == 'Conv')
 int8_model.graph.node.insert(conv_index, onnx.helper.make_node(
  'DequantizeLinear', ['w_conv_int8', 'w_conv_scale'], ['w_conv']))
 int8_model = onnx.shape_inference.infer_shapes(int8_model)
 onnx.checker.check_model(int8_model)
 src = int8_model.SerializeToString()
 src_digest = 'sha256:' + hashlib.sha256(src).hexdigest()
 model.update(content_digest=src_digest, quantization_subtype='weight_only_int8')
if wide_conv:
 # Move enough real initializer bytes across the cut to cross a MiB boundary.
 # Centering the original weights keeps the frozen, independent output oracle.
 import numpy as np
 import onnx
 expanded = onnx.load_model_from_string(src)
 weights = next(tensor for tensor in expanded.graph.initializer if tensor.name == 'w_conv')
 original = onnx.numpy_helper.to_array(weights)
 radius = 32
 padded = np.zeros((*original.shape[:2], 2 * radius + 1, 2 * radius + 1), dtype=original.dtype)
 padded[:, :, radius-1:radius+2, radius-1:radius+2] = original
 weights.CopyFrom(onnx.numpy_helper.from_array(padded, weights.name))
 conv = next(node for node in expanded.graph.node if node.op_type == 'Conv')
 next(attribute for attribute in conv.attribute if attribute.name == 'pads').ints[:] = [radius] * 4
 onnx.checker.check_model(expanded)
 src = expanded.SerializeToString()
 src_digest = 'sha256:'+hashlib.sha256(src).hexdigest()
 model['content_digest'] = src_digest
adapter_digest=digest(ad)
package=dg('yolo-package-manifest'); profile=dg('yolo-artifact-profile'); asm=dg('yolo-assembler'); offer_policy=dg('yolo-offer-policy')
if args.whole_model_tp:
 package = dg('conv-tensor-source:' + src_digest)
if args.int8_weights:
 package = dg('conv-component-source:' + src_digest)
catalog={"schema":"ndnsf-di-native-request-catalog-v1","model":json.loads(canonical_bytes(model).decode()),"source":{"data_name":"/catalog/source","digest":src_digest,"model_manifest_digest":package,"canonical_graph_digest":CANONICAL_DIGEST},"recipe":{"artifact_profile_digest":profile,"assembler_descriptor_digest":asm,"backend_abi":"onnxruntime-cpu-v1","precision":"float32","quantization":"none","layout":"native","padding":"none","protection_epoch":"epoch-1","max_source_bytes":1000000,"max_assembled_bytes":1000000,"max_nodes":64},"publication":{"artifact_root":"/Model/YOLOFixture/artifacts","package_manifest_digest":package},"input_format":"OPAQUE","max_payload_bytes":16384,"splitter":{"kind":"ONNX_SOURCE","selection_mode":"hybrid","roles":["Prefix","Rank0","Rank1","Suffix"],"boundary_node":"onnx-node-1","input_ingress_role":"Prefix","result_egress_role":"Suffix","postprocessing":{},"input_channels":16,"conv_input_axis":"input-channel","activation_shape":[1,16,8,8],"partial_shape":[1,4,8,8],"activation_dtype":"float32","conv_input_tensor":"scaled","conv_weight_initializer":"w_conv","conv_bias_initializer":"b_conv","conv_output_tensor":"conv_out","conv_weight_bytes":2304,"conv_bias_bytes":16,"conv_pads":[1,1,1,1],"conv_strides":[1,1],"conv_dilations":[1,1]},"node_mapping":{},"state_inputs":{},"state_outputs":{}}
plan={"version":2,"services":[{"service":"/Inference/NativeUnary","schemaVersion":2,"model":"/Model/ConvSingle","modelFamily":"spec261","modelFormat":"onnx","plannerKind":"native-source-hybrid","runtimeBackend":"onnxruntime","executionPolicy":"DATA_DRIVEN_V2","roles":["Prefix","Rank0","Rank1","Suffix"],"dependencies":[],"planner":{"schemaVersion":2,"modelFamily":"spec261","modelFormat":"onnx","plannerKind":"native-source-hybrid","runtimeBackend":"onnxruntime","executionPolicy":"DATA_DRIVEN_V2"}}]}
manifest={"services":[{"name":"/Inference/NativeUnary","model":"/Model/ConvSingle","roles":["Prefix","Rank0","Rank1","Suffix"],"artifacts":[{"artifact":"/Artifact/Source/Prefix","backend":"onnxruntime-cpu","kind":"model","role":"Prefix"},{"artifact":"/Artifact/Source/Rank0","backend":"onnxruntime-cpu","kind":"model","role":"Rank0"},{"artifact":"/Artifact/Source/Rank1","backend":"onnxruntime-cpu","kind":"model","role":"Rank1"},{"artifact":"/Artifact/Source/Suffix","backend":"onnxruntime-cpu","kind":"model","role":"Suffix"}],"inputs":{"Prefix":{"codec":"tensor-bundle","fields":{"images":{"dtype":"float32","shape":[1,16,8,8]}}},"Rank0":{"codec":"tensor-bundle","fields":{"scaled":{"dtype":"float32","shape":[1,16,8,8]}}},"Rank1":{"codec":"tensor-bundle","fields":{"scaled":{"dtype":"float32","shape":[1,16,8,8]}}},"Suffix":{"codec":"tensor-bundle","fields":{"conv_out":{"dtype":"float32","shape":[1,4,8,8]}}}},"outputs":{"Prefix":{"codec":"tensor-bundle","fields":{"scaled":{"dtype":"float32","shape":[1,16,8,8]}}},"Rank0":{"codec":"tensor-bundle","fields":{"conv_out":{"dtype":"float32","shape":[1,4,8,8]}}},"Rank1":{"codec":"tensor-bundle","fields":{"conv_out":{"dtype":"float32","shape":[1,4,8,8]}}},"Suffix":{"codec":"tensor-bundle","fields":{"predictions":{"dtype":"float32","shape":[1,4,8,8]}}}}}]}
if uses_repo:
 repo_identity = '/example/hello/repo-provider'
 repo_target = {'repo_node': '/example/hello/repo-node',
                'provider_identity': repo_identity, 'service_prefix': '/Repo/Spec261'}
 repo_operations = ('USER_STORAGE_GRANT', 'USER_STORAGE_USAGE', 'USER_STORAGE_LIST',
                    'USER_STORAGE_DELETE', 'STORE', 'STORE_RANGE', 'COMMIT_RANGES', 'ABORT_RANGES',
                    'INSERT', 'STORE_MANIFEST', 'FETCH', 'FETCH_RANGE', 'MANIFEST', 'DATA_RECEIPT',
                    'DATA_LOCATION', 'INVENTORY', 'CAPABILITY', 'CACHE_STATUS', 'STATUS',
                    'CATALOG_STATUS', 'CATALOG_SNAPSHOT')
if compare_placements:
 if args.whole_model_tp:
  catalog['splitter'] = {
   'kind': 'ONNX_SOURCE', 'selection_mode': 'tensor_parallel', 'roles': ['Rank0', 'Rank1'],
   'input_ingress_role': 'Rank0', 'result_egress_role': 'Rank0',
  }
 else:
  catalog['splitter'] = {
   'kind': 'ONNX_SOURCE', 'selection_mode': 'component', 'roles': ['Prefix', 'Suffix'],
   'boundary_nodes': ['onnx-node-1', 'onnx-node-2'],
   'input_ingress_role': 'Prefix', 'result_egress_role': 'Suffix',
  }
 node_count = len(tp_model.graph.node) if args.whole_model_tp else 4
 if args.int8_weights:
  # Keep DequantizeLinear and its Conv consumer together in both candidates.
  catalog['splitter']['boundary_nodes'] = [f'onnx-node-{conv_index}', f'onnx-node-{conv_index + 2}']
  catalog['recipe']['quantization'] = model['quantization_subtype']
  node_count = len(int8_model.graph.node)
 catalog['node_mapping'] = {f'onnx-node-{index}': [index] for index in range(node_count)}
 roles = catalog['splitter']['roles']
 planner_kind = 'native-source-full' if args.whole_model_tp else 'native-source-component'
 service_plan = plan['services'][0]
 service_plan['roles'] = roles
 service_plan['plannerKind'] = planner_kind
 service_plan['planner']['plannerKind'] = planner_kind
 service_manifest = manifest['services'][0]
 service_manifest['roles'] = roles
 service_manifest['artifacts'] = [
  entry for entry in service_manifest['artifacts'] if entry['role'] in service_manifest['roles']
 ]
 for direction in ('inputs', 'outputs'):
  fixed_contracts = service_manifest.pop(direction)
  if not args.whole_model_tp:
   service_manifest[direction] = {role: fixed_contracts[role] for role in roles}

def policy_text():
 policy = """name /example/hello/controller/NDNSF/ControllerPolicy/v1

provider-policies
{
 provider-policy
 {
  for /example/hello/authority
  allow { /HELLO }
 }
 provider-policy
 {
  for /example/hello/provider
  allow { /Inference/NativeUnary
  /NDNSF/Network/Probe/v1
  /Inference/NativeUnary/ROLE/Prefix
  /Inference/NativeUnary/ROLE/Rank0 }
 }
 provider-policy
 {
  for /example/hello/provider2
  allow { /Inference/NativeUnary
  /NDNSF/Network/Probe/v1
  /Inference/NativeUnary/ROLE/Rank1
  /Inference/NativeUnary/ROLE/Suffix }
 }
}

user-policies
{
 user-policy
 {
  for /example/hello/user
  allow { /Inference/NativeUnary
  /NDNSF/Network/Probe/v1
  /HELLO }
 }
}
"""
 if uses_repo:
  def repo_rule(kind, actor, operations):
   services = '\n  '.join(repo_target['service_prefix']+'/'+op for op in operations)
   return f' {kind}-policy {{ for {actor} allow {{ {services} }} }}\n'
  reads = ('FETCH', 'FETCH_RANGE', 'MANIFEST', 'CATALOG_STATUS', 'CATALOG_SNAPSHOT',
           'DATA_RECEIPT', 'DATA_LOCATION', 'STATUS', 'CAPABILITY', 'CACHE_STATUS')
  provider_rules = repo_rule('provider',repo_identity,repo_operations)
  user_rules = repo_rule('user','/example/hello/user',repo_operations)
  user_rules += repo_rule('user',repo_identity,repo_operations)
  for actor in provider_ids.values():
   user_rules += repo_rule('user',actor,reads)
  policy = policy.replace('provider-policies\n{\n','provider-policies\n{\n'+provider_rules)
  policy = policy.replace('user-policies\n{\n','user-policies\n{\n'+user_rules)
 if args.cross_candidate_links:
  policy = policy.replace('/Inference/NativeUnary/ROLE/Rank0', '/Inference/NativeUnary/ROLE/Suffix')
  policy = policy.replace('/Inference/NativeUnary/ROLE/Rank1', '/Inference/NativeUnary/ROLE/Prefix')
 if args.hybrid_providers:
  layout_policies = ''
  for tag in provider_tags:
   roles = ''.join(f'  /Inference/NativeUnary/ROLE/{role}\n'
                   for role, owner in hybrid_placement.items() if owner == tag)
   layout_policies += (f' provider-policy\n {{\n  for {provider_ids[tag]}\n'
                       f'  allow {{ /Inference/NativeUnary\n{roles}  }}\n }}\n')
  start = policy.index(' provider-policy\n {\n  for /example/hello/provider\n')
  end = policy.index('}\n\nuser-policies', start)
  policy = policy[:start] + layout_policies + policy[end:]
 if args.central_permit:
  policy = policy.replace('/HELLO }', '/HELLO\n  /Inference/Control/Conflict }')
 if args.central_permit or args.hybrid_providers:
  policy = policy.replace('allow { /Inference/NativeUnary\n',
                          'allow { /Inference/NativeUnary\n  /Inference/Control/Lease\n')
 return policy
if args.run_root is None:
 run_root=Path(tempfile.mkdtemp(prefix='spec182-r11-b2-probe-',dir='/tmp'))
else:
 run_root=args.run_root.resolve()
 run_root.mkdir(parents=True, exist_ok=True)
run_root.chmod(0o700)
for n in ['shared','bootstrap-store','authority',*provider_tags,'requester']:
 (run_root/n).mkdir(mode=0o700)
if wide_conv or args.whole_model_tp or args.int8_weights:
 source_path = run_root/'requester/model.onnx'
 source_path.write_bytes(src)
 descriptor_path = run_root/'requester/descriptor.json'
 descriptor_path.write_text(json.dumps({'model': catalog['model']}))
 inspector = b.native_program(BUILD,'native-source-inspect',source_subdir='',
                              installed_subdir='libexec/ndnsf-tests')
 inspected = subprocess.run([str(inspector),'--planning',str(descriptor_path),str(source_path)],
                            capture_output=True,text=True,check=True,timeout=60)
 graph_facts = json.loads(inspected.stdout)
 catalog['model']['graph_digest'] = graph_facts['planning_graph_digest']
 catalog['source']['canonical_graph_digest'] = graph_facts['canonical_graph_digest']
 if wide_conv:
  catalog['recipe'].update(max_source_bytes=8 << 20, max_assembled_bytes=8 << 20)
(run_root/'shared/home').mkdir(); (run_root/'bootstrap-store/home').mkdir()
nfd_socket=b.bounded_nfd_socket(run_root); nfdconf=run_root/'nfd.conf'; b.nfd_config(nfdconf,nfd_socket); policy=run_root/'hello.policies'; b.write(policy,policy_text(),0o600)
# bootstrap identities
bootenv=os.environ.copy(); bootenv.update({'HOME':str(run_root/'bootstrap-store/home'),'NDN_CLIENT_PIB':'pib-sqlite3:'+str(run_root/'bootstrap-store/pib'),'NDN_CLIENT_TPM':'tpm-file:'+str(run_root/'bootstrap-store/tpm'),'PATH':'/usr/bin:/bin:/usr/sbin:/sbin:/usr/local/bin'})
actor_identities=['/example/hello/controller','/example/hello/authority',*provider_ids.values(),'/example/hello/user']
if uses_repo:
 actor_identities.append(repo_identity)
root_certificate=b.provision_actor_identities(run_root,bootenv,actor_identities)
if compare_placements:
 sys.path.insert(0, str(ROOT/'Experiments'))
 from native_probe_validation_links import render_anchored_probe_validation_schema
 root_anchor = run_root/'shared/root.cert'
 b.write(root_anchor,root_certificate,0o644)
 fixture_schema = render_anchored_probe_validation_schema(
  '/example/hello', [root_anchor], sync_prefix='/example/hello/group')
else:
 fixture_schema=b.actor_trust_schema(actor_identities)
b.write(run_root/'shared/trust-schema.conf',fixture_schema,0o644)
for directory in ['authority',*provider_tags,'requester']:
 b.write(run_root/directory/'root.cert',root_certificate,0o644)
stores = dict(zip(
 ('controller-store','authority-store',*(tag+'-store' for tag in provider_tags),'requester-store'),
 actor_identities[:len(provider_tags) + 3]))
if uses_repo:
 stores['repo-store'] = repo_identity
for n,identity in stores.items():
 shutil.copytree(run_root/'bootstrap-store',run_root/n)
 with sqlite3.connect(run_root/n/'pib/pib.db') as db: db.execute('UPDATE tpmInfo SET tpm_locator=?',(f'tpm-file:{run_root/n}/tpm',)); db.commit()
 store=run_root/n
 b.remove_private_keys_except(store,[identity])
 subprocess.run(['/usr/local/bin/ndnsec','set-default',identity],
                env=b.actor_environment(bootenv,store),check=True,stdout=subprocess.DEVNULL)
# external keys
def edkey(d,prefix):
 prefix.mkdir(parents=True, exist_ok=True)
 priv=prefix/'private.pem'; pub=prefix/'public.pem'; subprocess.run(['/usr/bin/openssl','genpkey','-algorithm','ED25519','-out',str(priv)],check=True,stdout=subprocess.DEVNULL); subprocess.run(['/usr/bin/openssl','pkey','-in',str(priv),'-pubout','-out',str(pub)],check=True,stdout=subprocess.DEVNULL); priv.chmod(0o600); pub.chmod(0o644); return priv,pub
reqpriv,reqpub=edkey(0,run_root/'requester')
authpriv,authpub=edkey(0,run_root/'authority')
(run_root/'authority/content-key.bin').write_bytes(b'spec182-b2-content-key-000000000')
(run_root/'authority/content-key.bin').chmod(0o600)
(run_root/'authority/trust-schema.conf').write_text(fixture_schema)
offer_keys = {}
offer_public_files = {}
offer_entries = []
recipient_keys = {}
for tag, identity in provider_ids.items():
 directory = run_root / tag
 recipient_private, recipient_public = edkey(0, directory)
 offer_private, offer_public = edkey(0, directory / 'offer')
 offer_keys[tag] = offer_private
 recipient_keys[identity] = f'../{tag}/{recipient_public.name}'
 (directory/'trust-schema.conf').write_text(fixture_schema)
 shutil.copy2(authpub, directory/'authority-public.pem')
 local_key = directory / 'recipient-private.pem'
 shutil.copy2(recipient_private, local_key)
 (directory/'recipient-key-map.json').write_text(json.dumps({identity: str(local_key)}))
 registry = {"schemaVersion":1,"status":"CONFIGURED","artifactPolicyAuthority":{
  "publicKeyAlgorithm":"ed25519","signatureAlgorithm":"ed25519","grantSchema":"ndnsf-di-key-grant-v1",
  "authorityId":"/example/hello/authority","keyId":"model-key",
  "publicKeyPath":f"{tag}/authority-public.pem",
  "publicKeySha256":"sha256:"+hashlib.sha256(authpub.read_bytes()).hexdigest(),
  "acceptedModelFamilies":["ConvSingle"],"protectionEpochs":["epoch-1"]}}
 (directory/'trust-root-registry-v1.json').write_text(json.dumps(registry))
 public_file = f'{tag}-offer-public.pem'
 shutil.copy2(offer_public, run_root/'requester'/public_file)
 public_bytes = load_pem_public_key(offer_public.read_bytes(), backend=default_backend())
 signer = 'sha256:'+hashlib.sha256(public_bytes.public_bytes(Encoding.Raw, PublicFormat.Raw)).hexdigest()
 certificate = b.certificate_name(bootenv, identity)
 offer_entries.append({"provider":identity,"service":"/Inference/NativeUnary",
                       "keyLocatorPrefix":b.certificate_key_name(certificate),
                       "signerKeyId":signer,"certificateName":certificate})
 offer_public_files[signer] = public_file
# authority config
ac={"schema":"ndnsf-di-native-authority-v1","run_for_ms":120000,"permission_bootstrap_ms":30000,"max_grant_ttl_ms":60000,"authority":{"identity":"/example/hello/authority","service":"/HELLO","group":"/example/hello/group","controller_identity":"/example/hello/controller","requester_identity":"/example/hello/user","protection_epoch":"epoch-1","content_key_id":"model-key","trust_schema_file":"trust-schema.conf","authority_private_key_file":"private.pem","requester_public_key_file":"../requester/public.pem","content_key_file":"content-key.bin","allowed_model_manifests":[package],"recipient_public_key_files":recipient_keys,"publication_sources":{package:{"model_name":model["model_name"],"model_content_digest":model["content_digest"],"canonical_source_digest":src_digest,"artifact_profile_digest":profile}}}}
(run_root/'authority/authority.json').write_text(json.dumps(ac))
# requester files
shutil.copy2(reqpriv, run_root/'requester/requester-private.pem')
shutil.copy2(authpub, run_root/'requester/authority-public.pem')
(run_root/'requester/trust-schema.conf').write_text(fixture_schema)
(run_root/'requester/model.onnx').write_bytes(src)
(run_root/'requester/catalog.json').write_text(json.dumps(catalog))
op={"schema":"spec180-provider-offer-trust-v1","candidateId":"b2","candidateDigest":offer_policy,
    "trustSchema":"/example/hello/trust","entries":offer_entries}
# requester config
rc={"schema":"ndnsf-di-native-requester-v1","catalog":dict(catalog,source=dict(catalog['source'],file='model.onnx')),"core":{"requester_identity":"/example/hello/user","authority_identity":"/example/hello/controller","group":"/example/hello/group","trust_schema_file":"trust-schema.conf"},"grant":{"authority_identity":"/example/hello/authority","authority_service":"/HELLO","authority_public_key_file":"authority-public.pem","requester_private_key_file":"requester-private.pem","protection_epoch":"epoch-1"},"offer_admission":{"policy":op,"public_key_files":offer_public_files,"candidate_digest":offer_policy},"limits":{"bootstrap_ms":30000,"max_source_bytes":1000000,"max_assembled_bytes":1000000},"request":{"service":"/Inference/NativeUnary","task":"task","adapter_composition_digest":adapter_digest,"task_descriptor_digest":dg('task'),"generation_mode":"TOKEN_DIAGNOSTIC","input_layout_digest":dg('input-layout'),"security_policy_digest":dg('security'),"max_candidates":2,"max_policy_ms":1000,"provider_names":list(provider_ids.values()),"max_reentries":1,"no_progress_ms":5000,"timeout_ms":30000,"ack_timeout_ms":5000}}
rc['oracle']={'tensor':'predictions','float32':[4.0,0.0,12.0],'tolerance':1e-5};(run_root/'requester/config.json').write_text(json.dumps(rc))
for tag in provider_tags:
 (run_root/tag/'plan.json').write_text(json.dumps(plan))
 (run_root/tag/'manifest.json').write_text(json.dumps(manifest))
# input bundle: deterministic Conv input and its independent ORT oracle
oracle=json.loads((ROOT/'tests/fixtures/spec261/conv-single-oracle.json').read_text())
vals=[((i%13)-6)/8.0 for i in range(1024)]; payload=b''.join(struct.pack('<f',v) for v in vals)
dims=[1,16,8,8]
if args.whole_model_tp or args.int8_weights:
 graph = tp_model.graph if args.whole_model_tp else int8_model.graph
 params = {tensor.name: onnx.numpy_helper.to_array(tensor) for tensor in graph.initializer}
 images = np.asarray(vals, dtype=np.float32).reshape(dims)
 scaled = images * params['scale']
 weights = params['w_conv'] if args.whole_model_tp else packed_weight.astype(np.float32) * weight_scale
 padded = np.pad(scaled, ((0, 0), (0, 0), (1, 1), (1, 1)))
 windows = np.lib.stride_tricks.sliding_window_view(padded, weights.shape[-2:], axis=(-2, -1))
 predictions = np.einsum('bcijhw,ochw->boij', windows, weights)
 predictions += params['b_conv'].reshape(1, -1, 1, 1)
 if args.int8_weights:
  np.maximum(predictions, np.float32(0), out=predictions)
 oracle['float32'] = predictions.ravel().tolist()
# TensorBundle member: count, name, elementType(1=float32), rank, dims, payload size.
hdr=b'NDITB001'+struct.pack('<I',1)+struct.pack('<I',6)+b'images'+struct.pack('<I',1)+struct.pack('<I',len(dims))
for d in dims: hdr+=struct.pack('<q',d)
hdr+=struct.pack('<Q',len(payload))
(run_root/'requester/input.bin').write_bytes(hdr+payload)
rc['oracle']={'tensor':'predictions','float32':oracle['float32'],'tolerance':1e-4}
if compare_placements:
 rc['request'].update(placement_strategy='native-observation-aware-v4',
                      placement_score_mode='network-only')
 if args.memory_cut_pair:
  rc['request']['placement_score_mode'] = 'preparation-and-network'
 if wide_conv:
  rc['limits'].update(max_source_bytes=8 << 20, max_assembled_bytes=8 << 20)
if uses_repo:
 stored_input = {'mode': 'stored', 'repo_target': repo_target,
                 'private_handle_file': 'stored-handle.json'}
 prepare_config = dict(rc, model_input=dict(
  stored_input, mode='publish-stored', preparation_state_file='preparation-state.json'))
 (run_root/'requester/prepare.json').write_text(json.dumps(prepare_config))
 rc['catalog']['source'].pop('file')
 rc['model_input'] = stored_input
if args.repeat:
 rc['request']['independent_requests'] = True
 (run_root/'requester/options.json').write_text('{}')
 rc['turns'] = [{'input_file': 'input.bin', 'options_file': 'options.json', 'output_file': name}
                for name in ('output.bin', 'output-warm.bin')]
 rc['statistics_file'] = 'statistics.jsonl'
if hybrid_placement:
 rc['fixed_placement'] = {'role_providers': {role: provider_ids[tag]
                                             for role, tag in hybrid_placement.items()}}
(run_root/'requester/config.json').write_text(json.dumps(rc))
if args.central_permit:
 conflict_authority = {'scope': '/conflicts/conv-tp', 'authority_identity': ac['authority']['identity'],
                       'epoch': 1, 'boot_epoch': 'conv-tp-conflict'}
 conflict_claims = {}
 for tag, identity in provider_ids.items():
  claim = {'resource': identity, 'quantity': 1, 'exclusive': True}
  conflict_claims[identity] = claim
  conflict_policy = {'schema': 'ndnsf-di-conflict-lease-policy-v1',
                     'authority': conflict_authority,
                     'verification_key_file': str(authpub), 'resource': identity, 'quantity': 1}
  (run_root / tag / 'conflict-lease-policy.json').write_text(json.dumps(conflict_policy))
 rc['conflict_admission'] = {'authority': conflict_authority, 'verification_key_file': str(authpub),
                             'providers': conflict_claims}
 (run_root/'requester/config.json').write_text(json.dumps(rc))
# launch env
base=os.environ.copy(); base.update({'NDN_CLIENT_TRANSPORT':'unix://'+str(nfd_socket),'PATH':'/usr/bin:/bin:/usr/sbin:/sbin:/usr/local/bin','NDNSF_CONTROLLER_GENERATION_STATE':str(run_root/'shared/controller-generation.state'),'NDNSF_DI_RUNTIME_TIMING':'1'})
base.setdefault('NDN_LOG', 'ndn_service_framework.*=TRACE:ndnsf.di.NativeRequester=WARN')
# The process oracle reads readiness and execution evidence from this logger.
base['NDN_LOG'] += ':ndnsf.di.RuntimeEvidence=WARN'
def wrap_for(role):
 # A MiniNDN orchestrator runs each actor inside its node's network namespace;
 # the PID of that node's init process is handed over per role.
 pid=os.environ.get('SPEC261_NETNS_PID_'+role,'')
 if not pid: return []
 command = shutil.which('mnexec')
 if not command:
  raise RuntimeError('mnexec is required for a network namespace')
 return [command,'-a',pid]

def launch(cmd,env,name,role=''):
 full=wrap_for(role)+[str(value) for value in cmd]
 p=b.run(full,env,run_root/(name+'.log'),wait=False)
 (run_root/(name+'.pid')).write_text(str(p.pid)+'\n')
 return p
children=[]
central_verified = False
def transport_for(role):
 # An external orchestrator (for example MiniNDN) may hand each actor the
 # transport of the forwarder it should use; otherwise one private NFD serves
 # every actor.
 value=os.environ.get('SPEC261_TRANSPORT_'+role,'')
 return value
try:
 if not args.no_local_nfd:
  nfd=launch(['/usr/local/bin/nfd','--config',str(nfdconf)],base,'nfd');children.append(nfd)
  nfd_deadline=time.monotonic()+30
  while not nfd_socket.exists():
   if time.monotonic()>nfd_deadline: raise RuntimeError('NFD socket did not appear within 30s')
   time.sleep(.05)
 def set_strategy(env):
  subprocess.run(['/usr/local/bin/nfdc','strategy','set','/example/hello/group','/localhost/nfd/strategy/multicast'],env=env,check=True,stdout=subprocess.PIPE,stderr=subprocess.PIPE)
 if not args.no_local_nfd: set_strategy(base)
 def penv(store,role=''):
  environment = b.controller_environment if role == 'controller' else b.actor_environment
  env=environment(base,store)
  transport=transport_for(role)
  if transport: env['NDN_CLIENT_TRANSPORT']=transport
  elif args.no_local_nfd:
   # Without a private NFD every actor needs its own forwarder transport; a
   # missing one would silently fall back to a socket this run never creates.
   raise RuntimeError('SPEC261_TRANSPORT_MISSING: ' + (role or 'unnamed-actor'))
  return env
 controller_command=[str(CONTROLLER),'--controller-prefix','/example/hello/controller','--policy-file',str(policy),'--trust-schema',str(run_root/'shared/trust-schema.conf'),'--ensure-identities',','.join(actor_identities[1:]),'--no-serve-certificates']
 revoke_after_ms=60000
 if args.revoke:
  controller_command += ['--revoke-after-ms',str(revoke_after_ms),'--revoke-kind','identity','--revoke-identity','/example/hello/provider']
 controller_command += ['--run-for-ms','120000']
 controller_started_at=time.monotonic()
 c=launch(controller_command,penv(run_root/'controller-store','controller'),'controller','controller');children.append(c); b.wait_marker(c,run_root/'controller.log','NDNSF_CONTROLLER_READY',30)
 def start_authority(marker):
  process = launch([AUTHORITY, '--config', run_root/'authority/authority.json'],
                   penv(run_root/'authority-store', 'authority'), 'authority', 'authority')
  children.append(process)
  b.wait_marker(process, run_root/'authority.log', marker, 30)

 if not args.central_permit:
  start_authority('NATIVE_GRANT_AUTHORITY_READY')
 re=penv(run_root/'requester-store','requester'); re.update({'NDNSF_DI_WORKER_BINARY':str(WORKER)})
 if uses_repo:
  keyring=run_root/'requester-store/model.keyring'
  b.write(keyring,'requester-model '+os.urandom(32).hex()+'\n',0o600)
  re['NDNSF_FILE_KEYRING']=str(keyring)
  repo_env=penv(run_root/'repo-store','authority')
  repo_env['NDNSF_DEPLOYMENT_BOOT_ID']='spec261-component-cuts'
  repo_command=[str(repo_bin),'--repo-node',repo_target['repo_node'],'--provider-identity',
                repo_identity,'--database',str(run_root/'repo-store/repo.sqlite'),
                '--repo-mode','persistent','--group-prefix','/example/hello/group',
                '--authority-identity','/example/hello/controller','--service-prefix',
                repo_target['service_prefix'],'--trust-schema',
                str(run_root/'shared/trust-schema.conf')]
  def start_repo(tag):
   process=launch(repo_command,repo_env,tag,'authority')
   children.append(process)
   b.wait_marker(process,run_root/(tag+'.log'),'NDNSF_REPO_READY',60)
   return process
  repo=start_repo('repo')
  preparer=launch([str(REQUESTER),'--config',str(run_root/'requester/prepare.json'),'--prepare-only'],
                  re,'preparer','requester')
  children.append(preparer)
  if preparer.wait(timeout=60):
   raise RuntimeError('native Repo model publication failed; see preparer.log')
  (run_root/'requester/model.onnx').rename(run_root/'requester/model.source')
  if b.stop(repo) != 0:
   raise RuntimeError('Repo did not close cleanly before reopening its store')
  start_repo('repo-restarted')
 first_roles = 'Prefix' if args.compare_cuts else 'Prefix,Rank0'
 second_roles = 'Suffix' if args.compare_cuts else 'Rank1,Suffix'
 if args.cross_candidate_links:
  first_roles = second_roles = 'Prefix,Suffix'
 elif args.whole_model_tp:
  first_roles, second_roles = 'Rank0', 'Rank1'
 if hybrid_placement:
  roles_by_provider = {tag: ','.join(role for role, owner in hybrid_placement.items() if owner == tag)
                       for tag in provider_tags}
 else:
  roles_by_provider = {'provider': first_roles, 'provider2': second_roles}
 providers = [(identity, roles_by_provider[tag], tag, offer_keys[tag])
              for tag, identity in provider_ids.items()]
 def start_provider(identity,roles,tag,offerkey,memory_mib=None,log_tag=None):
  pe=penv(run_root/(tag+'-store'),tag)
  shutil.copy2(offerkey,run_root/(tag+'/offer-private.pem'))
  pm=[str(PROVIDER),'--plan',str(run_root/'provider/plan.json'),'--manifest',str(run_root/(tag+'/manifest.json')),'--service','/Inference/NativeUnary','--provider',identity,'--group','/example/hello/group','--controller','/example/hello/controller','--trust-schema',str(run_root/(tag+'/trust-schema.conf')),'--roles',roles,'--workers','4','--handler-threads','4','--serve','--run-for-ms','120000','--artifact-cache-dir',str(run_root/(tag+'/cache')),'--selection-offer-key-file',str(run_root/(tag+'/offer-private.pem')),'--offer-backend','onnxruntime-cpu','--offer-can-provision','--offer-has-model']
  if args.central_permit or args.hybrid_providers:
   for flag in ('--plan', '--manifest', '--roles'):
    index = pm.index(flag)
    del pm[index:index + 2]
   pm.remove('--offer-has-model')
   pm.append('--selection-provisioned')
   if args.central_permit:
    pm.extend(['--conflict-lease-policy', run_root / tag / 'conflict-lease-policy.json'])
  pe['SPEC181_GRANT_AUTHORITY_PUBLIC_KEY']=str(run_root/(tag+'/authority-public.pem'));pe['SPEC181_PROVIDER_RECIPIENT_KEY_MAP']=str(run_root/(tag+'/recipient-key-map.json'));pe['NDNSF_DI_WORKER_BINARY']=str(WORKER)
  if uses_repo:
   pm += ['--repo-service',repo_target['service_prefix']]
  if memory_mib is not None:
   pm += ['--limit-memory-mib',str(memory_mib)]
  log_tag = log_tag or tag
  ps=launch(pm,pe,log_tag,tag);children.append(ps); b.wait_marker(ps,run_root/(log_tag+'.log'),'NDNSF_DI_NATIVE_PROVIDER_READY',60)
  return ps
 running={}
 for identity,roles,tag,offerkey in providers:
  cap = 1024 if args.memory_cut_pair and tag == 'provider2' else None
  if args.cross_candidate_links:
   cap = 634 if tag == 'provider' else 635
  running[tag]=start_provider(identity,roles,tag,offerkey,memory_mib=cap)
 if args.central_permit:
  resources = {}
  for identity, _, tag, _ in providers:
   log = (run_root / (tag + '.log')).read_text()
   boot, = regex.findall(r'NDNSF_DI_PROVIDER_BOOT_READY .*?providerBootId=(\S+)', log)
   resources[identity] = {'provider': identity, 'provider_boot': boot, 'capacity': 1,
                          'exclusive': True}
  marks = run_root / 'authority' / 'boots'
  marks.mkdir()
  ac['conflict_admission'] = {'scope': conflict_authority['scope'], 'epoch': conflict_authority['epoch'],
    'boot_epoch': conflict_authority['boot_epoch'], 'max_permit_ms': 30000,
    'boot_state_dir': str(marks), 'signing_key_file': str(authpriv), 'resources': resources}
  (run_root/'authority/authority.json').write_text(json.dumps(ac))
  start_authority('NATIVE_CONFLICT_AUTHORITY_READY')
 if args.revoke:
  # Establish the independent pre-revocation success first.  The later
  # request is started only after Controller publication; its native error and
  # the retained Provider log boundary let the C++ driver prove receiver-side enforcement.
  baseline_requester=launch([str(REQUESTER),'--config',str(run_root/'requester/config.json'),'--input',str(run_root/'requester/input.bin'),'--output',str(run_root/'requester/baseline-output.bin')],re,'requester-baseline','requester');children.append(baseline_requester)
  baseline_wait_budget=controller_started_at + revoke_after_ms / 1000.0 - time.monotonic() - 1.0
  if baseline_wait_budget <= 0:
   raise RuntimeError('scheduled revocation window elapsed before baseline request')
  try:
   baseline_requester.wait(timeout=baseline_wait_budget)
  except subprocess.TimeoutExpired:
   b.stop(baseline_requester)
   raise RuntimeError('baseline request did not complete before scheduled revocation')
  print('requester-baseline rc',baseline_requester.returncode)
  time.sleep(0.2)
  provider_snapshot=(run_root/'provider.log').read_bytes()
  boundary=provider_snapshot.rfind(b'\n') + 1
  (run_root/'provider-baseline-boundary').write_text(str(boundary)+'\n')
  print('NATIVE_REQUEST_BASELINE_PROCESS_EXITED')
  # The Controller publishes the scheduled revocation after the baseline
  # request window.  Wait against that explicit schedule plus a bounded
  # startup/transport margin instead of a shorter fixed timeout.
  revoke_wait_seconds=max(30, int(revoke_after_ms / 1000) + 30)
  b.wait_marker(c,run_root/'controller.log','NDNSF_REVOCATION_APPLIED success=1',revoke_wait_seconds)
 def request_once(tag, output):
  cmd = [str(REQUESTER), '--config', run_root/'requester/config.json']
  if not args.repeat:
   cmd.extend(['--input', run_root/'requester/input.bin', '--output', run_root/'requester'/output])
  start = time.monotonic()
  process = launch(cmd, re, tag, 'requester')
  children.append(process)
  try:
   process.wait(timeout=120)
  except subprocess.TimeoutExpired:
   b.stop(process)
   raise RuntimeError(tag + ' did not finish within 120s')
  print(tag, 'rc', process.returncode, 'wall_ms', round(1000 * (time.monotonic() - start), 3))
  if process.returncode != 0:
   raise SystemExit(process.returncode)
 request_once('requester', 'output.bin')
 if args.restart_requester:
  request_once('requester-warm', 'output-warm.bin')
  ids = set()
  for tag in ('requester', 'requester-warm'):
   text = (run_root / (tag + '.log')).read_text()
   request_id, = regex.findall(r'^NATIVE_REQUEST_SUCCEEDED request=(\S+) ', text, regex.M)
   ids.add(request_id)
   if text.count(f'NATIVE_NUMERICAL_ORACLE_PASS tensor=predictions values={len(oracle["float32"])}') != 1:
    raise RuntimeError(f'{tag} did not verify the entire output exactly once')
  if len(ids) != 2:
   raise RuntimeError('the restarted Requester reused the previous request ID')
 if args.repeat:
  text = (run_root/'requester.log').read_text()
  if (text.count(f'NATIVE_NUMERICAL_ORACLE_PASS tensor=predictions values={len(oracle["float32"])}') != 2
      or 'NATIVE_INDEPENDENT_REQUESTS_SUCCEEDED count=2' not in text):
   raise RuntimeError('both independent requests must pass the native oracle')
 if args.central_permit or hybrid_placement:
  text = (run_root/'requester.log').read_text()
  request_id, = regex.findall(r'^NATIVE_REQUEST_SUCCEEDED request=(\S+) ', text, regex.M)
  if f'NATIVE_NUMERICAL_ORACLE_PASS tensor=predictions values={len(oracle["float32"])}' not in text:
   raise RuntimeError('the native numerical oracle did not verify the entire output')
  permit_counts = {}
  for marker in ('ACQUIRED', 'RELEASED'):
   count = text.count(f'NDNSF_DI_CONFLICT_PERMIT_{marker} requestId={request_id}\n')
   if count != int(args.central_permit):
    raise RuntimeError('the request did not follow the configured central admission mode')
   permit_counts[marker.lower()] = count
  # Independent TP Providers have no startup rank. Check the actual decision
  # against the expected rank set, then compare each execution to that decision.
  expected_roles = {identity: roles.split(',') for identity, roles, _, _ in providers}
  if args.whole_model_tp:
   marker = f'NDNSF_DI_NATIVE_PLACEMENT_DECISION requestId={request_id} '
   decision, = (json.loads(line.split('decisionJson=', 1)[1])
                for line in text.splitlines() if marker in line)
   assignments = decision['selected_assignments']
   if (sorted(row['provider'] for row in assignments) != sorted(expected_roles) or
       sorted(row['role_key'] for row in assignments) != ['Rank0', 'Rank1']):
    raise RuntimeError('TP requires one distinct rank on each independent Provider')
   expected_roles = {row['provider']: [row['role_key']] for row in assignments}
  completed_roles = {}
  for identity, _, tag, _ in providers:
   text = (run_root / (tag + '.log')).read_text()
   completed = regex.findall(r'stage=EXECUTION_COMPLETED status=observed '
                             rf'requestId={regex.escape(request_id)} .*? role=(\S+) ', text)
   if (sorted(completed) != sorted(expected_roles[identity]) or
       text.count(f'NDNSF_DI_NATIVE_PROVIDER_READY provider={identity} activeRoles=0') != 1):
    raise RuntimeError(f'{tag} did not start independently and complete precisely its selected roles')
   completed_roles[identity] = completed
  central_verified = args.central_permit
 if args.restart_provider2 or args.memory_cut_pair:
  if b.stop(running['provider2']) != 0:
   raise RuntimeError('Suffix Provider did not exit cleanly before restart')
  time.sleep(1.0)
  cap = 634 if args.memory_cut_pair else None
  running['provider2']=start_provider('/example/hello/provider2',second_roles,'provider2',offer_keys['provider2'],
                                      memory_mib=cap,log_tag='provider2-restarted')
  request_once('requester-restarted', 'output-restarted.bin')
 if args.ndnping_reference:
  # Run after inference so the independent diagnostic cannot warm the planner's links.
  for observer, target in (('provider', 'provider2'), ('provider2', 'provider')):
   prefix = provider_ids[target] + '/reference/' + os.urandom(8).hex()
   target_env = penv(run_root/(target + '-store'), target)
   server = launch(['ndnpingserver', '-p', '3', prefix], target_env,
                   'ndnpingserver-' + target, target)
   children.append(server)
   deadline = time.monotonic() + 5
   while True:
    routes = subprocess.run(wrap_for(target) + ['nfdc', 'route', 'list'], env=target_env,
                            text=True, capture_output=True, timeout=3, check=True)
    if prefix + '/ping' in routes.stdout:
     break
    if server.poll() is not None or time.monotonic() >= deadline:
     raise RuntimeError('ndnpingserver route missing on ' + target)
    time.sleep(0.05)
   client = launch(['ndnping', '-c', '3', '-i', '200', '-o', '1000', prefix],
                   penv(run_root/(observer + '-store'), observer), 'ndnping-' + observer, observer)
   children.append(client)
   if client.wait(timeout=8) or server.wait(timeout=4):
    raise RuntimeError('ndnping reference failed from ' + observer + ' to ' + target)
 print('ROOT',run_root)
 # A clean exit checks process lifecycle. Retain the native oracle and role logs separately.
 if args.revoke:
  time.sleep(0.2)
  print('NATIVE_REQUEST_REVOKE_ORCHESTRATION_COMPLETE')
finally:
 exit_codes = []
 for process in reversed(children):
  returncode = b.stop(process)
  exit_codes.append(returncode)
  if compare_placements or args.hybrid_providers:
   print('NDNSF_FIXTURE_PROCESS_EXIT', f'pid={process.pid}', f'returncode={returncode}')
 if central_verified:
  if any(code != 0 for code in exit_codes):
   raise RuntimeError('the central permit fixture did not drain cleanly')
  if not args.hybrid_providers:
   print('NDNSF_DI_NATIVE_TWO_PROVIDER_CENTRAL_PERMIT_OK')

if args.compare_cuts and any(code != 0 for code in exit_codes):
 raise RuntimeError('the cut comparison did not drain cleanly')

if hybrid_placement:
 if any(code != 0 for code in exit_codes):
  raise RuntimeError('the hybrid Provider group did not drain cleanly')
 receipt = {'status': 'PASS', 'mode': 'centralized' if args.central_permit else 'lease-only',
            'requestId': request_id, 'completedRoles': completed_roles,
            'permitCounts': permit_counts, 'outputValues': len(oracle['float32']),
            'sourceDigest': src_digest, 'inputSha256': hashlib.sha256(
             (run_root/'requester/input.bin').read_bytes()).hexdigest(),
            'requestConfigurationSha256': hashlib.sha256(
             (run_root/'requester/config.json').read_bytes()).hexdigest(),
            'outputSha256': hashlib.sha256((run_root/'requester/output.bin').read_bytes()).hexdigest(),
            'processExitCodes': exit_codes}
 (run_root/'hybrid-result.json').write_text(json.dumps(receipt, indent=2) + '\n')
