#!/usr/bin/env python3
"""Run the Spec182 native C++ token-stream process case.

The driver owns only process lifecycle and private NFD/PIB/TPM setup.  The
    request, grant verification, Provider execution, stream decoding, and
    token oracle remain in the C++ production executables.
"""

import argparse
import copy
import sys, json, signal
import hashlib, os, shutil, subprocess, tempfile, time, sqlite3, struct
from cryptography.hazmat.primitives.serialization import load_pem_public_key, Encoding, PublicFormat
from cryptography.hazmat.backends import default_backend
from pathlib import Path
ROOT=Path(__file__).resolve().parents[2]
CONVERSATION_RETENTION_MS=120000
sys.path.insert(0, str(ROOT/'tests/standalone'))
import importlib.util
s=importlib.util.spec_from_file_location('b1', str(ROOT/'tests/standalone/run-spec182-native-grant-process.py')); b=importlib.util.module_from_spec(s); s.loader.exec_module(b)
parser=argparse.ArgumentParser(description=__doc__)
parser.add_argument('--build', type=Path, default=Path(os.environ.get("SPEC185_BUILD_DIR", ROOT / "build")))
parser.add_argument('--run-root', type=Path, default=None,
                    help='retain the raw run under this directory')
parser.add_argument('--four-stage', action='store_true',
                    help='prepare the canonical four-stage source on four CPU Providers')
parser.add_argument('--stage-tcp', action='store_true',
                    help='connect stage 1 by TCP in a loopback-only test namespace')
parser.add_argument('--two-stage', action='store_true',
                    help='prepare the canonical source on two pipeline roles and three Providers')
parser.add_argument('--repository-input', action='store_true',
                    help='publish application input through the native Runtime User')
parser.add_argument('--host-requester', action='store_true',
                    help='use the installed Python facade with the four native Providers')
parser.add_argument('--host-cancel-after-event', type=int, choices=(0, 3), default=0,
                    help='cancel the installed host request after its third event')
parser.add_argument('--conversation', action='store_true',
                    help='run two persisted native conversation turns and a wrong-parent negative')
parser.add_argument('--recovery', action='store_true',
                    help='restart the Provider between turns and require safe native rejection')
parser.add_argument('--replacement', action='store_true',
                    help='fail the first Provider after ACK and require a second Provider replacement')
parser.add_argument('--replacement-no-backup', action='store_true',
                    help='fail the only Provider and require one terminal native failure')
parser.add_argument('--replacement-after-first-event', action='store_true',
                    help='pause the primary after the requester emits its first token')
parser.add_argument('--disable-replacement-after-first-event', action='store_true',
                    help='disable replacement after the first event and require terminal failure')
parser.add_argument('--stage-interruption', choices=('short','off','on'), default=None,
                    help='stop A after token 1. Short resumes A, off/on wait '
                         'until requester exit with replacement disabled/enabled')
parser.add_argument('--require-stage-recovery', action='store_true',
                    help='verify short/off/on outcomes from native logs and final statistics '
                         'after cleanup, retaining the original T008 check by default')
parser.add_argument('--stored-model-reuse', action='store_true',
                    help='A publishes to real Repo, then independent B/C use the stored model')
parser.add_argument('--request-time-model-preparation', action='store_true',
                    help='use native source preparation/open before the stored reuse case')
parser.add_argument('--placement-control', choices=('fixed','fixed-b','adaptive'), default=None,
                    help='run the two-Provider placement-control case')
parser.add_argument('--pause-provider-a-before-request', action='store_true',
                    help='pause the ready Provider A immediately before requester launch')
parser.add_argument('--memory-a-mib', type=int, choices=(1,64), default=64,
                    help='host memory limit for Provider A in placement control')
parser.add_argument('--memory-b-mib', type=int, choices=(1,64), default=64,
                    help='host memory limit for Provider B in placement control')
args=parser.parse_args()
if args.stage_tcp:
 if not args.two_stage:
  parser.error('--stage-tcp requires --two-stage')
 links=json.loads(subprocess.check_output(['ip','-j','link'],timeout=5))
 if [link['ifname'] for link in links] != ['lo'] or 'UP' not in links[0]['flags']:
  parser.error('--stage-tcp requires an isolated namespace with only loopback up')
if args.two_stage:
 if args.four_stage:
  parser.error('--two-stage cannot be combined with --four-stage')
 if args.placement_control not in ('fixed','adaptive'):
  parser.error('--two-stage requires --placement-control fixed or adaptive')
 if args.memory_b_mib != 64:
  parser.error('--two-stage requires --memory-b-mib 64')
 if args.pause_provider_a_before_request:
  parser.error('--two-stage cannot pause Provider A before the request')
 if (args.conversation or args.recovery or args.replacement or
     args.replacement_no_backup or args.replacement_after_first_event or
     args.disable_replacement_after_first_event or args.stored_model_reuse or
     args.request_time_model_preparation or args.repository_input or
     args.host_requester or args.host_cancel_after_event):
  parser.error('--two-stage cannot be combined with unrelated modes')
if args.require_stage_recovery and not args.stage_interruption:
 parser.error('--require-stage-recovery requires --stage-interruption')
if args.stage_interruption:
 if not args.two_stage:
  parser.error('--stage-interruption requires --two-stage')
 if args.placement_control != 'adaptive':
  parser.error('--stage-interruption requires --placement-control adaptive')
 if args.memory_a_mib != 64 or args.memory_b_mib != 64:
  parser.error('--stage-interruption requires --memory-a-mib 64 --memory-b-mib 64')
if args.host_requester and not args.four_stage:
 parser.error('--host-requester requires --four-stage')
if args.host_cancel_after_event and not args.host_requester:
 parser.error('--host-cancel-after-event requires --host-requester')
if args.four_stage and (args.conversation or args.recovery or args.replacement or
                       args.stored_model_reuse or args.request_time_model_preparation):
 parser.error('--four-stage runs the four-Provider stream qualification only')
if args.request_time_model_preparation and not args.stored_model_reuse:
 parser.error('--request-time-model-preparation requires --stored-model-reuse')
if args.placement_control and (args.conversation or args.recovery or args.four_stage or
                               args.replacement or args.stored_model_reuse or
                               args.repository_input or args.host_requester or
                               args.host_cancel_after_event or
                               args.request_time_model_preparation):
 parser.error('--placement-control cannot be combined with unrelated modes')
if not args.placement_control and (args.memory_a_mib != 64 or args.memory_b_mib != 64):
 parser.error('--memory-a-mib/--memory-b-mib require --placement-control')
if args.placement_control and args.memory_a_mib == 1 and args.memory_b_mib == 1:
 parser.error('--placement-control rejects both Providers limited to 1 MiB')
if args.placement_control == 'fixed-b' and (args.memory_a_mib != 64 or args.memory_b_mib != 64):
 parser.error('--placement-control fixed-b requires both memory quotas 64 MiB')
if args.pause_provider_a_before_request and (
        args.placement_control not in ('fixed','fixed-b') or
        args.memory_a_mib != 64 or args.memory_b_mib != 64):
 parser.error('--pause-provider-a-before-request requires --placement-control fixed or '
              'fixed-b with both memory quotas 64 MiB')
driver_started=time.monotonic()
if args.recovery and not args.conversation:
 parser.error('--recovery requires --conversation')
if args.replacement_no_backup and not args.replacement:
 parser.error('--replacement-no-backup requires --replacement')
if args.replacement_after_first_event and (not args.replacement or args.replacement_no_backup):
 parser.error('--replacement-after-first-event requires replacement with a backup')
if args.disable_replacement_after_first_event and not args.replacement_after_first_event:
 parser.error('--disable-replacement-after-first-event requires --replacement --replacement-after-first-event')
expected_requester_exit = int(args.replacement_no_backup or args.disable_replacement_after_first_event)
placement_expected_exits = {int(args.placement_control == 'fixed' and
                                (args.memory_a_mib == 1 or args.pause_provider_a_before_request))}
if args.stage_interruption == 'off':
 placement_expected_exits={1}
elif args.stage_interruption == 'on':
 placement_expected_exits={0,1}  # Native refusal or a fully verified replacement.
if args.replacement and args.conversation:
 parser.error('--replacement cannot be combined with --conversation')
if args.stored_model_reuse and (args.conversation or args.recovery or args.replacement):
 parser.error('--stored-model-reuse owns its independent conversation cases')
# At most six children remain live; each stop is bounded by4+2s. Reserve45s
# inside the existing180s outer watchdog rather than stacking phase timeouts.
work_deadline=driver_started+135
def remaining_timeout(requested):
 if not args.stored_model_reuse:
  return requested
 remaining=work_deadline-time.monotonic()
 if remaining <= 0:
  raise TimeoutError('stored process shared work deadline expired')
 return min(requested,remaining)
def run_command(*command,**options):
 if args.stored_model_reuse:
  options['timeout']=remaining_timeout(options.get('timeout',30))
 return subprocess.run(*command,**options)
def wait_ready(process,log,marker,timeout):
 return b.wait_marker(process,log,marker,remaining_timeout(timeout))
def steady_us():
 return time.monotonic_ns()//1000
def second_dependency(request):
 # Tensor rounds start at zero. The coordinator's operation index is distinct.
 rows=[]
 for line in (run_root/'provider-b.log').read_text(errors='replace').splitlines():
  if 'NDNSF_DI_PROVIDER_STAGE stage=DEPENDENCY_FETCH ' not in line:
   continue
  fields=dict(part.split('=',1) for part in line.split() if '=' in part)
  name=fields.get('plannedName','')
  if (fields.get('requestId')==request and fields.get('attemptEpoch')=='1' and
      fields.get('role')==stream_roles[1] and fields.get('provider')==provider_b and
      name.startswith('/8=example/8=hello/8=provider-a/8=NDNSF-DI/8=tensor/') and
      '/8=round/8=1/8=phase/8=continuation/' in name):
   rows.append(fields)
 return rows
def check_interruption(stage,code):
 text=(run_root/'requester.log').read_text(errors='replace')
 lines=text.splitlines()
 failures=[json.loads(line.split('NDNSF_DI_REQUEST_TERMINAL ',1)[1])
           for line in lines if 'NDNSF_DI_REQUEST_TERMINAL ' in line]
 stage['failure_records']=failures
 success=text.count('NATIVE_REQUEST_SUCCEEDED ')
 request=stage['request']
 plan=stage['dependency'].get('planDigest')
 if args.stage_interruption!='on':
  if 'NDNSF_DI_NATIVE_REQUEST_REPLACEMENT ' in text:
   raise RuntimeError('native replacement observed with replacement disabled')
  first_ack='NDNSF_DI_NATIVE_ACK_CLOSED requestId='+request+' attemptEpoch=1 '
  first_timer='NDNSF_DI_NATIVE_CORE_TIMER requestId='+request+' attempt=1 '
  if (text.count('NDNSF_DI_NATIVE_ACK_CLOSED ')!=1 or first_ack not in text or
      text.count('NDNSF_DI_NATIVE_CORE_TIMER ')!=1 or first_timer not in text or
      any(row.get('attemptEpoch')!=1 for row in failures)):
   raise RuntimeError('expected only the original Core request with replacement disabled')
 if 'NATIVE_STREAM_ORACLE_FAILED' in text or 'NATIVE_RUNTIME_DRAIN_INCOMPLETE' in text:
  raise RuntimeError('stream assertion or native drain failed')
 if code==1:
  # The CLI prints the same diagnostic for a local wait error on a pending request.
  failure=failures[0] if len(failures)==1 else {}
  reason=failure.get('code')
  boundary=failure.get('boundary')
  if (failure.get('requestId')!=request or success or not reason or not boundary or
      boundary=='wait' or reason in ('LOCAL_WAIT_TIMEOUT','WAIT_TIMEOUT') or
      f'NATIVE_REQUEST_STAGE_FAILED code={reason} boundary={boundary}' not in lines or
      text.index('NDNSF_DI_REQUEST_TERMINAL ')<text.index('NATIVE_STREAM_FIRST_EVENT_STATUS=')):
   raise RuntimeError('missing explicit native failure after the first event')
 if getattr(args,'require_stage_recovery',False):
  return check_stage_recovery(stage,code,text)
 if code==1:
  return
 if args.stage_interruption=='on':
  # The native replacement marker precedes the new Core request and all execution.
  raise RuntimeError('unverified replacement success: review new Core request, plan, '
                     'C-to-B execution, delivered prefix and unique terminal result')
 if (args.stage_interruption!='short' or not plan or success!=1 or failures or
       text.count('NATIVE_STREAM_ORACLE_PASS tokens=8 events=8')!=1 or
       text.count('NATIVE_STREAM_TERMINAL ')!=1 or
       f'NATIVE_STREAM_TERMINAL index=0 request={request}' not in lines or
       f'NATIVE_REQUEST_SUCCEEDED request={request} plan={plan}' not in lines):
  raise RuntimeError('missing original request completion or plan mismatch')

def check_stage_recovery(stage,code,text):
 # Check the C++ stream oracle against the delivered text and the independent
 # Provider logs. The public handle stays fixed across distinct Core requests.
 import re
 def records(lines,marker):
  return [dict(v.split('=',1) for v in line.split(marker,1)[1].split() if '=' in v)
          for line in lines if marker in line]
 mode=args.stage_interruption
 request=stage['request']
 plan=stage['dependency']['planDigest']
 lines=text.splitlines()
 replacement=mode=='on'
 expected={'requester':int(mode=='off'),'authority':0,'controller':0,'nfd':0,
           'provider':0,'provider-b':0,'provider-c':0}
 if (stage['mode']!=mode or code!=expected['requester'] or
     measurements['actor_exit_codes']!=expected or measurements['forced_cleanup'] or
     measurements['cleanup_errors'] or measurements['live_processes']):
  raise RuntimeError('stage outcome or process cleanup mismatch')
 edges=stage['edge_at_exit']
 if (edges!=second_dependency(request) or
     [e['status'] for e in edges]!=['begin','complete' if mode=='short' else 'failed'] or
     edges[0]!=stage['dependency'] or edges[1]['plannedName']!=edges[0]['plannedName'] or
     edges[1]['planDigest']!=plan or not plan):
  raise RuntimeError('missing second dependency outcome for the original plan')
 if (stage['request_timeout_ms']!=30000 or stage['dependency_timeout_ms']!=6000 or
     not stage['launch_us'] < stage['first_seen_us'] <= stage['stopped_us'] <=
     stage['waiting_us'] < stage['exit_us'] < stage['launch_us']+stage['request_timeout_ms']*1000):
  raise RuntimeError('invalid interruption order or request deadline exhausted')
 if mode=='short':
  if not stage['waiting_us'] < stage['resume_us'] <= int(edges[1]['steady_us']) <= stage['exit_us']:
   raise RuntimeError('B did not resume the original dependency after A resumed')
 elif ('resume_us' in stage or stage['cleanup_resume_us']<stage['exit_us'] or
       not stage['waiting_us']<int(edges[1]['steady_us'])<=stage['exit_us']):
  raise RuntimeError('A must remain stopped until the requester exits')
 # A flushed token can immediately precede the next NDN log timestamp.
 tokens=[int(v) for v in re.findall(r'(?<![a-zA-Z])token-([0-9]+?)(?=[0-9]{10}\.[0-9]{6}|\D|$)',text)]
 if (tokens!=([4] if mode=='off' else [4,5,6,7,8,9,10,2]) or
     text.count('NATIVE_STREAM_FIRST_EVENT_STATUS=')!=1 or
     f'NATIVE_STREAM_FIRST_EVENT_STATUS=PENDING index=0 request={request}' not in lines):
  raise RuntimeError('unexpected delivered prefix or token order')
 attempts=[(request,plan,provider_a)]
 markers=records(lines,'NDNSF_DI_NATIVE_REQUEST_REPLACEMENT ')
 if replacement:
  marker=markers[0] if len(markers)==1 else {}
  second=marker.get('replacementCoreRequestId')
  results=records(lines,'NATIVE_REQUEST_SUCCEEDED ')
  new_plan=results[0].get('plan') if len(results)==1 else None
  if (not second or second==request or not new_plan or new_plan==plan or
      marker.get('requestId')!=request or marker.get('previousCoreRequestId')!=request or
      marker.get('excludedProvider')!=provider_a or marker.get('acceptedPrefixTokens')!='1' or
      text.index('NDNSF_DI_NATIVE_REQUEST_REPLACEMENT ')<text.index('NATIVE_STREAM_FIRST_EVENT_STATUS=')):
   raise RuntimeError('missing new Core request, plan or single accepted prefix token')
  attempts.append((second,new_plan,provider_c))
 # The native stream can end before result() reports its typed failure.
 # A stream terminal is distinct from a successful request. The CLI and
 # ndn-cxx share a log file. A trace can end immediately before the marker
 # on the same line. Still require the complete record and exact request.
 terminal=f'NATIVE_STREAM_TERMINAL index=0 request={request}'
 if (text.count('NATIVE_STREAM_TERMINAL ')!=1 or
     not any(line==terminal or ('[NDNSF_TRACE]' in line and line.endswith(terminal))
             for line in lines) or
     text.index('NATIVE_STREAM_TERMINAL ')<=max(text.rindex('token-'),
       text.index('NATIVE_STREAM_FIRST_EVENT_STATUS='))):
  raise RuntimeError('missing unique stream terminal for the public request')
 if mode=='off':
  failure=stage['failure_records'][0]
  if (failure['code']!='NATIVE_STREAM_FAILED' or failure['boundary']!='stream' or
      text.count('NATIVE_REQUEST_STAGE_FAILED code=')!=1 or
      'NATIVE_STREAM_ORACLE_PASS ' in text or 'NATIVE_STREAM_EVENTS ' in text):
   raise RuntimeError('ambiguous terminal error with replacement disabled')
 elif (stage['failure_records'] or 'NATIVE_REQUEST_STAGE_FAILED ' in text or
       text.count('NATIVE_REQUEST_SUCCEEDED ')!=1 or
       f'NATIVE_REQUEST_SUCCEEDED request={request} plan={attempts[-1][1]}' not in lines or
       text.count('NATIVE_STREAM_EVENTS ')!=1 or text.count('NATIVE_STREAM_ORACLE_PASS ')!=1 or
       'NATIVE_STREAM_EVENTS index=0 NATIVE_STREAM_EVENTS=8' not in lines or
       'NATIVE_STREAM_ORACLE_PASS tokens=8 events=8' not in lines or
       not text.index('NATIVE_STREAM_TERMINAL ') < text.index('NATIVE_STREAM_EVENTS ') <
       text.index('NATIVE_STREAM_ORACLE_PASS ') < text.index('NATIVE_REQUEST_SUCCEEDED ')):
  raise RuntimeError('missing unique verified terminal result for the public request')
 for label,field in [('NDNSF_DI_NATIVE_ACK_CLOSED ','attemptEpoch'),
                     ('NDNSF_DI_NATIVE_CORE_TIMER ','attempt')]:
  if [(row['requestId'],row[field]) for row in records(lines,label)]!=[
      (request,str(i)) for i in range(1,len(attempts)+1)]:
   raise RuntimeError('unexpected native attempt sequence: '+label)
 budget=stage['request_timeout_ms']+1
 for row in records(lines,'NDNSF_DI_NATIVE_CORE_TIMER '):
  if (row['ack_timeout_ms']!='5000' or row['timeout_ms']!=row['budget_remaining_ms'] or
      not 5000 < int(row['timeout_ms']) < budget):
   raise RuntimeError('invalid ACK timeout or renewed request budget')
  budget=int(row['timeout_ms'])
 selections=[(row['requestId'],row['providerName'],row['messageName'].split('/NDNSF/SELECTION/')[0])
             for row in records(lines,'event=SELECTION_PUBLISHED ')
             if row.get('serviceName')=='/Inference/NativeStream']
 if sorted(selections)!=sorted((sid,name,'/example/hello/user')
                               for sid,_,upstream in attempts for name in (upstream,provider_b)):
  raise RuntimeError('unexpected requester or selected Providers')
 published={}
 fetched=[]
 for directory,name in provider_dirs:
  log=(run_root/(directory+'.log')).read_text(errors='replace').splitlines()
  stats=[json.loads(line) for line in (run_root/directory/'statistics.jsonl').read_text().splitlines()]
  proof='NDNSF_DI_EXECUTION_EVIDENCE_OBSERVED '
  evidence=[json.loads(line.split(proof,1)[1]) for line in log if proof in line]
  handlers=records(log,'NDNSF_DI_PROVIDER_HANDLER_TIMING event=end ')
  role=stream_roles[int(name==provider_b)]
  runs=[(i,sid,digest) for i,(sid,digest,upstream) in enumerate(attempts,1)
        if name in (upstream,provider_b)]
  sessions={sid for _,sid,_ in runs}
  if (not any('NDNSF_DI_DEPENDENCY_FETCH_TIMEOUT_MS 6000' in line for line in log) or
      not stats or stats[0]['type']!='serve-ready' or stats[0]['provider']!=name or
      len(stats)!=1+len(runs) or any(ev['requestId'] not in sessions for ev in evidence) or
      any(row['role']!=role or row['session'] not in sessions for row in handlers)):
   raise RuntimeError('unexpected Provider participation: '+name)
  for i,sid,digest in runs:
   done=mode=='short' or i==2
   rows=[row for row in stats[1:] if row['requestId']==sid]
   # OBSERVED suppresses unchanged runner profiles, including B's next
   # attempt. Completed requests retain their own final execution record.
   proofs=([rows[0]['finalExecutionEvidence']] if done and len(rows)==1 else
           [ev for ev in evidence if ev['requestId']==sid])
   if len(rows)!=1 or len(proofs)!=1 or not proofs[0]:
    raise RuntimeError('missing per-attempt Provider evidence: '+name)
   row,ev=rows[0],proofs[0]
   # A may finish one in-flight handler on cleanup SIGCONT. B must never
   # consume that late activation or execute a second old-attempt handler.
   counts=(8,) if done else ((1,2) if name==provider_a else (1,))
   if (row['type']!='request' or row['provider']!=name or row['role']!=role or
       ev['requestId']!=sid or ev['providerBootId']!=stats[0]['providerBootId'] or
       row['providerBootId']!=stats[0]['providerBootId'] or
       row['attemptEpoch']!=i or row['planDigest']!=digest or row['completionAdmitted']!=done or
       ev['providerName']!=name or ev['roles']!=[role] or ev['attemptEpoch']!=str(i) or
       ev['planDigest']!=digest or ev['runnerKind']!='onnxruntime-cpu' or
       ev['realCompute']!='true' or ev['executionCompleted']!='true' or
       sum(h['session']==sid for h in handlers) not in counts):
    raise RuntimeError('missing native execution for the selected role: '+name)
   if not done and name==provider_b:
    reason=row['failureReason']
    timeout='PIPELINE_INPUT_TIMEOUT:'+json.dumps([plan,*stream_roles],separators=(',',':'))
    if reason!=timeout or (mode=='off' and failure['message']!='Core stream failed: '+reason):
     raise RuntimeError('missing original B failure or inconsistent native error')
   replay=int(i==2 and name==provider_b)
   if done and (not row['hasEpochStatistics'] or row['epochsExecuted']!=8 or
                row['prefixTokensRecomputed']!=replay or
                row['eventsPublished']!=(8-replay if name==provider_b else 0)):
    raise RuntimeError('unexpected epoch or prefix accounting: '+name)
  for obj in records(log,'NDNSF_DI_DEPENDENCY_OBJECT '):
   if (obj['producer'],obj['consumer'])!=tuple(stream_roles):
    continue
   if name==provider_b:
    fetched.append(obj)
   elif obj['direction']=='publish-exact-ndn':
    key=obj['planned_name']
    if (key in published or obj['session'] not in sessions or
        not key.startswith('/8='+name[1:].replace('/','/8=')+'/8=NDNSF-DI/8=tensor/')):
     raise RuntimeError('duplicate activation or incorrect Producer name')
    published[key]=dict(obj,direction='fetch-exact-ndn')
 expected=[(sid,i,j) for i,(sid,_,_) in enumerate(attempts,1)
           for j in range(8 if mode=='short' or i==2 else 1)]
 if len(fetched)!=len(expected):
  raise RuntimeError('unexpected number of activations received by B')
 for obj,(sid,i,j) in zip(fetched,expected):
  key=obj['planned_name']
  if (obj['status']!='ok' or obj!=published.get(key) or obj['session']!=sid or
      f'/8=attempt/8={i}/8=round/8={j}/8=phase/' not in key):
   raise RuntimeError('activation not matched to the published attempt and round')

b.install_termination_handlers()
BUILD=args.build.resolve()
CONTROLLER=b.native_program(BUILD, 'App_ServiceController'); AUTHORITY=b.native_program(BUILD, 'DI_NativeArtifactAuthority'); PROVIDER=b.native_program(BUILD, 'di-native-provider'); REQUESTER=b.native_program(BUILD, 'DI_NativeRequester'); WORKER=b.native_program(BUILD, "DI_NativeOnnxAssemblyWorker", source_subdir="", installed_subdir="libexec/ndnsf-di")
provider_a=('/example/hello/provider-a' if args.replacement or args.placement_control
            else '/example/hello/provider')
provider_b='/example/hello/provider-b'
provider_c='/example/hello/provider-c'
provider_names=[provider_a]
if args.four_stage:
 provider_names += ['/example/hello/provider-'+str(index) for index in range(1,4)]
elif args.two_stage:
 provider_names += [provider_c, provider_b]
repo_provider='/example/hello/repo-provider'
repo_node='/example/hello/repo-node'
repo_service='/Repo/Spec222'
consumer_ids={'consumer-b':'/example/hello/consumer-b',
              'consumer-c':'/example/hello/consumer-c'}
repo_suffixes=('USER_STORAGE_GRANT','USER_STORAGE_USAGE','USER_STORAGE_LIST',
              'USER_STORAGE_DELETE','STORE','STORE_RANGE','COMMIT_RANGES','ABORT_RANGES',
              'INSERT','STORE_MANIFEST','FETCH','FETCH_RANGE','MANIFEST','DATA_RECEIPT',
              'DATA_LOCATION','INVENTORY','CAPABILITY','CACHE_STATUS','STATUS',
              'CATALOG_STATUS','CATALOG_SNAPSHOT')
if not args.two_stage and ((args.replacement and not args.replacement_no_backup) or
                           args.placement_control):
 provider_names.append(provider_b)
# make descriptor/catalog.  These helpers are deliberately pure Python fixture
# metadata; the process driver must not import the native Python wrapper when
# the selected C++ binaries are sanitizer-instrumented.
sys.path.insert(0, str(ROOT/'tests/standalone'))
from di_native_fixture import adapter_descriptor, canonical_bytes, digest, model_descriptor, fixture_path
def dg(x): return 'sha256:'+hashlib.sha256(x.encode()).hexdigest()
src=fixture_path('spec175/tiny-causal-lm-v1/one-role/role-0.onnx').read_bytes(); src_digest='sha256:'+hashlib.sha256(src).hexdigest()
stream_role='/LLM/Pipeline/Stage/0'
stream_graph='sha256:fd13cfff524de62eb16c000c68cb9a09adcf5baa1083556acff0dc6c58228274'
ad=adapter_descriptor('qwen-fixture','1',dg('fixture-adapter-state'),'fixture-abi-v1',('onnx',),('task',),('onnxruntime',),('float32',),dg('fixture-input-schema'),dg('fixture-options-schema'),dg('fixture-result-schema'),dg('fixture-graph-schema'),dg('fixture-split-schema'),dg('fixture-state-schema'),True,True,True)
model=model_descriptor('QwenFixture',dg('QwenFixture-content'),dg('QwenFixture-semantics'),stream_graph,'onnx','float32',ad,'pinned-r1')
adapter_digest=digest(ad)
package=dg('stream-package-manifest'); profile=dg('stream-artifact-profile'); asm=dg('stream-assembler'); offer_policy=dg('stream-offer-policy'); artifact=dg('stream-artifact')
node_mapping={'embedding':[0],'layer-00':list(range(1,8)),'layer-01':list(range(8,15)),'layer-02':list(range(15,22)),'layer-03':list(range(22,29)),'final-norm-head':[29,30]}
state_inputs={stream_role:{'attention_kv_in':['attention_kv_in'],'recurrent_state_in':['recurrent_state_in'],'convolution_state_in':['convolution_state_in']}}
state_outputs={stream_role:{'attention_kv_out':['attention_kv_out'],'recurrent_state_out':['recurrent_state_out'],'convolution_state_out':['convolution_state_out']}}
catalog={"schema":"ndnsf-di-native-request-catalog-v1","model":json.loads(canonical_bytes(model).decode()),"source":{"data_name":"/catalog/qwen/source","digest":src_digest,"model_manifest_digest":package,"canonical_graph_digest":"sha256:b162fb0cb3735aa3209939521052ca5ff290aadbf9a1f9567f35f7d3dc912ef4"},"recipe":{"artifact_profile_digest":profile,"assembler_descriptor_digest":asm,"backend_abi":"onnxruntime-cpu-v1","precision":"float32","quantization":"none","layout":"native","padding":"none","protection_epoch":"epoch-1","max_source_bytes":1000000,"max_assembled_bytes":1000000,"max_nodes":64},"publication":{"artifact_root":"/Model/QwenFixture/artifacts","package_manifest_digest":package},"input_format":"OPAQUE","max_payload_bytes":4096,"conversation_input":{"kind":"TENSOR_BUNDLE_TOKEN_IDS","tensor_name":"input_ids"},"splitter":{"kind":"QWEN","layer_ranges":[[0,4]],"artifact_digests_by_role":{stream_role:artifact},"weight_bytes_by_role":{stream_role:1},"roles":[stream_role],"tensor_degrees":[1],"input_ingress_role":stream_role,"result_egress_role":stream_role},"node_mapping":node_mapping,"state_inputs":state_inputs,"state_outputs":state_outputs}
plan={"version":2,"services":[{"service":"/Inference/NativeStream","schemaVersion":2,"model":"/Model/QwenFixture","modelFamily":"qwen","modelFormat":"onnx","plannerKind":"native-qwen-layer","runtimeBackend":"onnxruntime","executionPolicy":"DATA_DRIVEN_V2","roles":[stream_role],"dependencies":[],"planner":{"schemaVersion":2,"modelFamily":"qwen","modelFormat":"onnx","plannerKind":"native-qwen-layer","runtimeBackend":"onnxruntime","executionPolicy":"DATA_DRIVEN_V2"}}]}
manifest={"services":[{"name":"/Inference/NativeStream","model":"/Model/QwenFixture","roles":[stream_role],"artifacts":[{"artifact":"/Artifact/Qwen/Stage/0","backend":"onnxruntime-cpu","kind":"model","role":stream_role,"metadata":{"streamingGeneration":"true","statefulModel":"true","maxGeneratedTokens":"8","eosTokenIds":"2","samplingDigest":"sha256:f924aa62a0ced09ee7e05e43971f95cdae88f7cc116b2dd9bf6ca8d6661d224b","inputNames":"input_ids,attention_kv_in,recurrent_state_in,convolution_state_in","outputNames":"logits,attention_kv_out,recurrent_state_out,convolution_state_out","stateInputNames":"attention_kv_in,recurrent_state_in,convolution_state_in","stateOutputNames":"attention_kv_out,recurrent_state_out,convolution_state_out","executionProvider":"cpu","fragmentDigest":artifact}}],"input":{"codec":"tensor-bundle","fields":{"input_ids":{"dtype":"int64"}}},"output":{"codec":"json"}}]}
# Match the existing native Qwen fixture's explicit resource profile.
# This is a functional tiny-model fixture, not a measured GPU memory profile.
catalog['splitter']['resources_by_role']={stream_role:{
 'backends':['onnxruntime'],'weight_bytes':1 << 20,'workspace_bytes':0,'kv_bytes':0,
 'activation_bytes':0,'transient_bytes':0,'safety_margin':1.0}}
if args.placement_control:
 catalog['splitter']['resources_by_role'][stream_role]['workspace_bytes']=2 << 20
stream_roles=[stream_role]
source_identity=None
if args.four_stage or args.two_stage:
 binding=json.loads(fixture_path('spec175/tiny-causal-lm-v1/standalone/four-role/source.json').read_text())
 source_path=fixture_path('spec175/tiny-causal-lm-v1/'+binding['source']['path'])
 src=source_path.read_bytes(); src_digest='sha256:'+hashlib.sha256(src).hexdigest()
 if src_digest != binding['source']['digest']:
  raise RuntimeError('four-stage canonical source digest mismatch')
 for relative,expected in binding['reference_digests'].items():
  if 'sha256:'+hashlib.sha256(fixture_path('spec175/tiny-causal-lm-v1/'+relative).read_bytes()).hexdigest()!=expected:
   raise RuntimeError('four-stage independent reference digest mismatch: '+relative)
 inspector=b.native_program(BUILD,'native-source-inspect',source_subdir='',installed_subdir='libexec/ndnsf-tests')
 source_identity=json.loads(subprocess.run([str(inspector),str(source_path)],check=True,
                                         capture_output=True,text=True,timeout=30).stdout)
 stage_roles=['/LLM/Pipeline/Stage/'+str(index) for index in range(4)]
 if args.four_stage:
  stream_roles=stage_roles
  layer_ranges=[[index,index+1] for index in range(4)]
 else:
  stream_roles=stage_roles[:2]
  layer_ranges=[[0,2],[2,4]]
 graph_nodes=['embedding']+['layer-%02d'%index for index in range(4)]+['final-norm-head']
 graph_edges=['hidden-embedding-to-layer-00']+['hidden-layer-%d-to-%d'%(i,i+1) for i in range(3)]+['hidden-layer-3-to-final']
 model['graph_digest']=digest({'model':model['model_name'],'revision':model['source_revision'],
  'precision':model['precision'],'decode_mode':'single-token-autoregressive','modality':'text-only',
  'mtp_enabled':False,'thinking_mode':'disabled','layer_ranges':layer_ranges,
  'nodes':graph_nodes,'edges':graph_edges,'legal_cuts':graph_edges})
 model['content_digest']=src_digest
 model['semantics_digest']=digest(binding['reference_digests'])
 package=digest({'source':src_digest,'reference_digests':binding['reference_digests']})
 catalog['model']=json.loads(canonical_bytes(model).decode())
 catalog['source'].update(digest=src_digest,model_manifest_digest=package,
                          canonical_graph_digest=source_identity['canonical_graph_digest'])
 catalog['publication']['package_manifest_digest']=package
 catalog['recipe']['max_nodes']=128
 # Canonical material receipts need 8*manifest + 16*receipt parser workspace;
 # the frozen 82-node source needs about 1.18 MB, above the one-stage budget.
 catalog['recipe']['max_assembled_bytes']=2 << 20
 catalog['node_mapping']=binding['node_mapping']
 if args.four_stage:
  catalog['state_inputs']=binding['state_inputs']; catalog['state_outputs']=binding['state_outputs']
 else:
  # Each two-stage role owns two source stages, so its state contract is the
  # ordered union of both stages' per-family ports.
  state_families=('attention_kv','recurrent_state','convolution_state')
  groups=(stage_roles[:2],stage_roles[2:])
  catalog['state_inputs']={role:{family+'_in':[name for stage in stages
   for name in binding['state_inputs'][stage][family+'_in']] for family in state_families}
   for role,stages in zip(stream_roles,groups)}
  catalog['state_outputs']={role:{family+'_out':[name for stage in stages
   for name in binding['state_outputs'][stage][family+'_out']] for family in state_families}
   for role,stages in zip(stream_roles,groups)}
 resource=dict(catalog['splitter']['resources_by_role'][stream_role],workspace_bytes=2 << 20)
 artifacts={role:digest({'source':src_digest,'role':role,'profile':profile}) for role in stream_roles}
 catalog['splitter'].update(layer_ranges=layer_ranges,roles=stream_roles,
  tensor_degrees=[1]*len(stream_roles),
  artifact_digests_by_role=artifacts,weight_bytes_by_role={role:len(src) for role in stream_roles},
  resources_by_role={role:dict(resource) for role in stream_roles},result_egress_role=stream_roles[-1])
 plan['services'][0]['roles']=stream_roles
# provider plan and manifest files generated later

def provider_role(name):
 if args.two_stage:
  return stream_roles[1] if name == provider_b else stream_roles[0]
 if args.four_stage:
  return stream_roles[provider_names.index(name)]
 return stream_role

def policy_text():
 providers=''.join(' provider-policy\n {\n  for '+name+'\n  allow { /Inference/NativeStream\n  /Inference/NativeStream/ROLE'+provider_role(name)+' }\n }\n' for name in provider_names)
 users=' user-policy\n {\n  for /example/hello/user\n  allow { /Inference/NativeStream\n  /HELLO }\n }\n'
 if args.stored_model_reuse:
  services='\n'.join(repo_service+'/'+suffix for suffix in repo_suffixes)
  providers+=' provider-policy\n {\n  for '+repo_provider+'\n  allow { '+services+' }\n }\n'
  users=''.join(' user-policy\n {\n  for '+name+'\n  allow { '+services+' }\n }\n'
                for name in ('/example/hello/user',repo_provider))
  users+=''.join(' user-policy\n {\n  for '+name+'\n  allow { /Inference/NativeStream\n /HELLO }\n }\n'
                 for name in consumer_ids.values())
 return ('name /example/hello/controller/NDNSF/ControllerPolicy/v1\n\n'
         'provider-policies\n{\n provider-policy\n {\n  for /example/hello/authority\n  allow { /HELLO }\n }\n' + providers + '}\n\nuser-policies\n{\n'+users+'}\n')
if args.run_root is None:
 run_root=Path(tempfile.mkdtemp(prefix='spec182-r11-b3-probe-',dir='/tmp'))
else:
 run_root=args.run_root.resolve()
 run_root.mkdir(parents=True, exist_ok=True)
run_root.chmod(0o700)
provider_dirs=[('provider', provider_a)]
if args.four_stage:
 provider_dirs += [('provider-'+str(index),name) for index,name in enumerate(provider_names[1:],1)]
elif args.two_stage:
 provider_dirs += [('provider-c', provider_c), ('provider-b', provider_b)]
if not args.two_stage and ((args.replacement and not args.replacement_no_backup) or
                           args.placement_control):
 provider_dirs.append(('provider-b', provider_b))
extra_dirs=['repo']+list(consumer_ids) if args.stored_model_reuse else []
for n in ['shared','bootstrap-store','authority','requester']+[d for d,_ in provider_dirs]+extra_dirs:(run_root/n).mkdir(mode=0o700)
(run_root/'shared/home').mkdir(); (run_root/'bootstrap-store/home').mkdir()
nfd_socket=b.bounded_nfd_socket(run_root); nfdconf=run_root/'nfd.conf'; b.nfd_config(nfdconf,nfd_socket); policy=run_root/'hello.policies'; b.write(policy,policy_text(),0o600)
if args.stage_tcp:
 # Only B uses IP. Other actors retain their private Unix socket.
 stanza='  tcp\n  {\n    listen yes\n    port 6363\n    enable_v6 no\n  }\n'
 config=nfdconf.read_text()
 if config.count('face_system\n{\n') != 1:
  raise RuntimeError('missing private face system')
 b.write(nfdconf,config.replace('face_system\n{\n','face_system\n{\n'+stanza),0o600)
# bootstrap identities
bootenv=os.environ.copy(); bootenv.update({'HOME':str(run_root/'bootstrap-store/home'),'NDN_CLIENT_PIB':'pib-sqlite3:'+str(run_root/'bootstrap-store/pib'),'NDN_CLIENT_TPM':'tpm-file:'+str(run_root/'bootstrap-store/tpm'),'PATH':'/usr/bin:/bin:/usr/sbin:/sbin:/usr/local/bin'})
extra_identities=[repo_provider]+list(consumer_ids.values()) if args.stored_model_reuse else []
actor_identities=['/example/hello/controller','/example/hello/authority']+provider_names+['/example/hello/user']+extra_identities
root_certificate=b.provision_actor_identities(run_root,bootenv,actor_identities,runner=run_command)
fixture_schema=b.actor_trust_schema(actor_identities)
(run_root/'shared/trust-schema.conf').write_text(fixture_schema)
for directory in ['authority','requester']+[name for name,_ in provider_dirs]:
 (run_root/directory/'root.cert').write_bytes(root_certificate)
store_dirs=[('controller-store',['/example/hello/controller']),('authority-store',['/example/hello/authority']),('provider-store',[provider_a]),('requester-store',['/example/hello/user'])]
if args.two_stage:
 store_dirs.extend([('provider-c-store',[provider_c]),('provider-b-store',[provider_b])])
elif (args.replacement and not args.replacement_no_backup) or args.placement_control:
 store_dirs.insert(3,('provider-b-store',[provider_b]))
if args.four_stage:
 store_dirs.extend((directory+'-store',[name]) for directory,name in provider_dirs[1:])
if args.stored_model_reuse:
 store_dirs.extend([('repo-store',[repo_provider])]+[(name+'-store',[identity])
                   for name,identity in consumer_ids.items()])
for n,_ in store_dirs:
 shutil.copytree(run_root/'bootstrap-store',run_root/n)
 with sqlite3.connect(run_root/n/'pib/pib.db') as db: db.execute('UPDATE tpmInfo SET tpm_locator=?',(f'tpm-file:{run_root/n}/tpm',)); db.commit()
for n,keep in store_dirs:
 actor_env=dict(bootenv)
 actor_env.update({'HOME':str(run_root/n/'home'),
                   'NDN_CLIENT_PIB':'pib-sqlite3:'+str(run_root/n/'pib'),
                   'NDN_CLIENT_TPM':'tpm-file:'+str(run_root/n/'tpm')})
 run_command(['/usr/local/bin/ndnsec','set-default',keep[0]],env=actor_env,check=True,
             stdout=subprocess.DEVNULL,stderr=subprocess.PIPE)
 b.remove_private_keys_except(run_root/n,keep)
# external keys
def edkey(d,prefix):
 prefix.mkdir(parents=True, exist_ok=True)
 priv=prefix/'private.pem'; pub=prefix/'public.pem'; run_command(['/usr/bin/openssl','genpkey','-algorithm','ED25519','-out',str(priv)],check=True,stdout=subprocess.DEVNULL); run_command(['/usr/bin/openssl','pkey','-in',str(priv),'-pubout','-out',str(pub)],check=True,stdout=subprocess.DEVNULL); priv.chmod(0o600); pub.chmod(0o644); return priv,pub
reqpriv,reqpub=edkey(0,run_root/'requester'); authpriv,authpub=edkey(0,run_root/'authority')
provider_keys={}
for dirname,name in provider_dirs:
 recippriv,recippub=edkey(0,run_root/dirname)
 offerpriv,offerpub=edkey(0,run_root/dirname/'offer')
 provider_keys[name]={'dir':dirname,'recipient_private':recippriv,'recipient_public':recippub,'offer_private':offerpriv,'offer_public':offerpub}
recippriv=provider_keys[provider_a]['recipient_private']; recippub=provider_keys[provider_a]['recipient_public']
offerpriv=provider_keys[provider_a]['offer_private']; offerpub=provider_keys[provider_a]['offer_public']
(run_root/'authority/content-key.bin').write_bytes(b'spec182-b2-content-key-000000000'); (run_root/'authority/content-key.bin').chmod(0o600)
(run_root/'authority/trust-schema.conf').write_text(fixture_schema)
for dirname,_ in provider_dirs: (run_root/dirname/'trust-schema.conf').write_text(fixture_schema)
# registry for provider
registry={"schemaVersion":1,"status":"CONFIGURED","artifactPolicyAuthority":{"publicKeyAlgorithm":"ed25519","signatureAlgorithm":"ed25519","grantSchema":"ndnsf-di-key-grant-v1","authorityId":"/example/hello/authority","keyId":"model-key","publicKeyPath":"provider/authority-public.pem","publicKeySha256":"sha256:"+hashlib.sha256(authpub.read_bytes()).hexdigest(),"acceptedModelFamilies":["QwenFixture"],"protectionEpochs":["epoch-1"]}}
for name,data in provider_keys.items():
 provider_dir=run_root/data['dir']
 (provider_dir/'trust-root-registry-v1.json').write_text(json.dumps(registry)); shutil.copy2(authpub,provider_dir/'authority-public.pem')
 (provider_dir/'recipient-private.pem').write_bytes(data['recipient_private'].read_bytes()); (provider_dir/'recipient-private.pem').chmod(0o600)
 (provider_dir/'recipient-key-map.json').write_text(json.dumps({name:str(provider_dir/'recipient-private.pem')}))
# authority config
recipient_public_key_files={name:'../'+data['dir']+'/public.pem' for name,data in provider_keys.items()}
ac={"schema":"ndnsf-di-native-authority-v1","run_for_ms":120000,"permission_bootstrap_ms":30000,"max_grant_ttl_ms":60000,"authority":{"identity":"/example/hello/authority","service":"/HELLO","group":"/example/hello/group","controller_identity":"/example/hello/controller","requester_identity":"/example/hello/user","protection_epoch":"epoch-1","content_key_id":"model-key","trust_schema_file":"trust-schema.conf","authority_private_key_file":"private.pem","requester_public_key_file":"../requester/public.pem","content_key_file":"content-key.bin","allowed_model_manifests":[package],"recipient_public_key_files":recipient_public_key_files,"publication_sources":{package:{"model_name":model["model_name"],"model_content_digest":model["content_digest"],"canonical_source_digest":src_digest,"artifact_profile_digest":profile}}}}
if args.stored_model_reuse:
 ac['run_for_ms']=180000
if args.conversation or args.stored_model_reuse:
 ac['max_grant_ttl_ms']=CONVERSATION_RETENTION_MS
(run_root/'authority/authority.json').write_text(json.dumps(ac))
# requester files
(run_root/'requester/requester-private.pem').write_bytes(reqpriv.read_bytes());(run_root/'requester/requester-private.pem').chmod(0o600); shutil.copy2(authpub,run_root/'requester/authority-public.pem'); (run_root/'requester/trust-schema.conf').write_text(fixture_schema); (run_root/'requester/model.onnx').write_bytes(src); (run_root/'requester/catalog.json').write_text(json.dumps(catalog));
# Cert name query from the provider PIB lets the requester validate the
# signed offer without sharing the provider's private NDN key.
offer_entries=[]; public_key_files={}
for index,name in enumerate(provider_names):
 data=provider_keys[name]
 cert=b.certificate_name(bootenv,name)
 keyprefix=b.certificate_key_name(cert)
 offer_public=data['offer_public']; offer_key_id='sha256:'+hashlib.sha256(load_pem_public_key(offer_public.read_bytes(), backend=default_backend()).public_bytes(Encoding.Raw,PublicFormat.Raw)).hexdigest()
 offer_file='offer-public.pem' if len(provider_names)==1 else 'offer-%s-public.pem' % chr(ord('a')+index)
 shutil.copy2(offer_public,run_root/'requester'/offer_file)
 public_key_files[offer_key_id]=offer_file
 offer_entries.append({"provider":name,"service":"/Inference/NativeStream","keyLocatorPrefix":keyprefix,"signerKeyId":offer_key_id,"certificateName":cert})
# offer policy
op={"schema":"spec180-provider-offer-trust-v1","candidateId":"b2","candidateDigest":offer_policy,"trustSchema":"/example/hello/trust","entries":offer_entries}
# requester config
rc={"schema":"ndnsf-di-native-requester-v1","catalog":dict(catalog,source=dict(catalog['source'],file='model.onnx')),"core":{"requester_identity":"/example/hello/user","authority_identity":"/example/hello/controller","group":"/example/hello/group","trust_schema_file":"trust-schema.conf"},"grant":{"authority_identity":"/example/hello/authority","authority_service":"/HELLO","authority_public_key_file":"authority-public.pem","requester_private_key_file":"requester-private.pem","protection_epoch":"epoch-1"},"offer_admission":{"policy":op,"public_key_files":public_key_files,"candidate_digest":offer_policy},"limits":{"bootstrap_ms":30000,"max_source_bytes":1000000,"max_assembled_bytes":1000000},"request":{"service":"/Inference/NativeStream","task":"task","adapter_composition_digest":adapter_digest,"task_descriptor_digest":dg('task'),"generation_mode":"TOKEN_STREAMING","tokenizer_digest":"sha256:bf0f0fa65dc5aafe690ee497b4c8e2abe408fb4788c5ef035964dc94f15ca5a6","input_layout_digest":dg('input-layout'),"security_policy_digest":dg('security'),"max_candidates":1,"max_policy_ms":1000,"provider_names":provider_names,"max_reentries":1,"no_progress_ms":5000,"timeout_ms":30000,"ack_timeout_ms":5000}}
if args.four_stage or args.two_stage:
 rc['limits']['max_assembled_bytes']=2 << 20
if args.replacement:
 rc['request']['allow_replacement']=not args.disable_replacement_after_first_event
 rc['request']['max_replacements']=0 if args.disable_replacement_after_first_event else 1
if args.placement_control:
 rc['request']['allow_replacement']=args.stage_interruption=='on'
 rc['request']['max_replacements']=int(rc['request']['allow_replacement'])
 if args.two_stage:
  if args.placement_control == 'fixed':
   rc['fixed_placement']={'role_providers':{stream_roles[0]:provider_a,
                                            stream_roles[1]:provider_b}}
  else:
   rc['request']['placement_strategy']='native-observation-aware-v4'
 elif args.placement_control == 'fixed':
  rc['fixed_placement']={'role_providers':{stream_role:provider_a}}
 elif args.placement_control == 'fixed-b':
  rc['fixed_placement']={'role_providers':{stream_role:provider_b}}
 else:
  rc['request']['placement_strategy']='native-observation-aware-v4'
options={"useCache":True,"outputMode":"TOKEN_STREAMING","generationId":"0123456789abcdef0123456789abcdef","maxNewTokens":8,"tokenizerDigest":"sha256:bf0f0fa65dc5aafe690ee497b4c8e2abe408fb4788c5ef035964dc94f15ca5a6","eosTokenIds":[2],"sampling":{"mode":"Greedy","temperature":0.0,"topK":1,"topP":1.0,"repetitionPenalty":1.0,"seed":1750001},"stopStrings":[],"tokenInputName":"input_ids","stateInputNames":["attention_kv_in","recurrent_state_in","convolution_state_in"],"stateOutputNames":["attention_kv_out","recurrent_state_out","convolution_state_out"]}
if args.four_stage or args.two_stage:
 options['stateInputNames']=[value for role in stream_roles for values in
  catalog['state_inputs'][role].values() for value in values]
 options['stateOutputNames']=[value for role in stream_roles for values in
  catalog['state_outputs'][role].values() for value in values]
 if args.four_stage:
  options['stateSuccessorMap']=','.join(
   catalog['state_inputs'][role][family+'_in'][0]+'='+catalog['state_outputs'][role][family+'_out'][0]
   for role in stream_roles for family in ('attention_kv','recurrent_state','convolution_state'))
 else:
  # The canonical successor contract pairs every grouped state input with its
  # corresponding output in the same role.
  options['stateSuccessorMap']=','.join(left+'='+right for left,right in
   zip(options['stateInputNames'],options['stateOutputNames']))
 prepared=subprocess.run([str(inspector),'--preflight',str(run_root/'requester/catalog.json'),
                          str(run_root/'requester/model.onnx')],check=True,
                         capture_output=True,text=True,timeout=30)
 (run_root/'source-identity.json').write_text(json.dumps(source_identity,indent=2)+'\n')
 (run_root/'source-preflight.json').write_text(prepared.stdout)
 prepared_roles={row['role']:row for row in json.loads(prepared.stdout)['roles']}
 if set(prepared_roles)!=set(stream_roles):
  raise RuntimeError('native source preparation omitted a '
                     +('two-stage' if args.two_stage else 'four-stage')+' role')
 artifact_template=manifest['services'][0]['artifacts'][0]
 role_artifacts=[]
 for index,role in enumerate(stream_roles):
  artifact_row=copy.deepcopy(artifact_template)
  artifact_row.update(artifact='/Artifact/Qwen/Stage/'+str(index),role=role)
  metadata=artifact_row['metadata']; facts=prepared_roles[role]
  inputs=[value for values in catalog['state_inputs'][role].values() for value in values]
  outputs=[value for values in catalog['state_outputs'][role].values() for value in values]
  if not set(inputs).issubset(facts['input_names']) or not set(outputs).issubset(facts['output_names']):
   raise RuntimeError('native prepared state ports differ from the frozen source')
  metadata.update(inputNames=','.join(facts['input_names']),outputNames=','.join(facts['output_names']),
   stateInputNames=','.join(inputs),stateOutputNames=','.join(outputs),fragmentDigest=artifacts[role])
  role_artifacts.append(artifact_row)
 manifest['services'][0].update(roles=stream_roles,artifacts=role_artifacts)
(run_root/'requester/options.json').write_text(json.dumps(options)); rc['request']['options_file']='options.json'; rc['stream_oracle']={'token_ids':[4,5,6,7,8,9,10,2]}
if args.replacement_after_first_event or args.stage_interruption:
 first_event=run_root/'requester/first-event'
 resume_reader=run_root/'requester/resume-reader'
 rc['test_only']=True
 rc['test_stream_barrier']={'ready_file':str(first_event), 'release_file':str(resume_reader)}
if args.repository_input:
 rc['request']['input_transport']='REPO_REF'
if args.conversation or args.stored_model_reuse:
 conversation_key_dir=run_root/'requester/keys'; conversation_key_dir.mkdir(mode=0o700)
 conversation_key=(conversation_key_dir/'conversation.key'); conversation_key.write_bytes(os.urandom(32)); conversation_key.chmod(0o600)
 role_map_digest=dg(json.dumps([[stream_role,'/example/hello/provider']],separators=(',',':')))
 retention=int(time.time()*1000)+CONVERSATION_RETENTION_MS
 # The Provider receipt binds this field to the authenticated Selection
 # security-policy snapshot carried by the request contract.
 rc['conversation']={"schema":"ndnsf-di-native-conversation-v1","journal":{"state_root":"conversation-state","identity":"requester-a","keys":[{"id":"active","file":"keys/conversation.key"}],"quota_bytes":67108864,"test_only_allow_ephemeral_state_root":True},"owner":{"requester_identity":"/example/hello/user","service_name":"/Inference/NativeStream","security_domain_digest":dg('security')},"turn":{"conversation_id":"spec182-r11-b4-conversation","parent_context_epoch":0,"service_name":"/Inference/NativeStream","plan_role_map_digest":role_map_digest,"retention_deadline_ms":retention,"mode":"FULL_CONTEXT","generation_id":options['generationId'],"canonical_token_ids":[3],"expected_roles":[stream_role]},"checkpoint_output_file":"conversation-state.json"}
(run_root/'requester/config.json').write_text(json.dumps(rc))
repo_target={'repo_node':repo_node,'provider_identity':repo_provider,'service_prefix':repo_service}
if args.stored_model_reuse:
 preparer=copy.deepcopy(rc)
 preparer.pop('conversation',None)
 preparer.pop('stream_oracle',None)
 preparer['model_input']={'mode':'source' if args.request_time_model_preparation else 'publish-stored',
                         'repo_target':repo_target,
                         'preparation_state_file':'stored-preparation.json',
                         'private_handle_file':'stored-handle.json'}
 (run_root/'requester/prepare.json').write_text(json.dumps(preparer))
 requester_keys={}
 for name,identity in consumer_ids.items():
  directory=run_root/name
  private,public=edkey(0,directory)
  shutil.copy2(private,directory/'requester-private.pem')
  requester_keys[identity]='../'+name+'/public.pem'
  for filename in ('authority-public.pem','trust-schema.conf','root.cert')+tuple(public_key_files.values()):
   shutil.copy2(run_root/'requester'/filename,directory/filename)
  consumer=copy.deepcopy(rc)
  consumer['statistics_file']='statistics.jsonl'
  consumer['core']['requester_identity']=identity
  consumer['catalog']['source'].pop('file',None)
  consumer['model_input']={'mode':'stored','repo_target':repo_target,
                           'private_handle_file':'stored-handle.json'}
  consumer_options=dict(options,generationId=hashlib.sha256(name.encode()).hexdigest()[:32])
  (directory/'options.json').write_text(json.dumps(consumer_options))
  journal=consumer['conversation']
  journal['journal']['identity']=name
  journal['owner']['requester_identity']=identity
  journal['turn']['conversation_id']='spec222-stored-'+name
  journal['turn']['generation_id']=consumer_options['generationId']
  (directory/'keys').mkdir(mode=0o700)
  key=directory/'keys/conversation.key'
  key.write_bytes(os.urandom(32)); key.chmod(0o600)
  (directory/'config.json').write_text(json.dumps(consumer))
 ac['authority'].pop('requester_identity')
 ac['authority'].pop('requester_public_key_file')
 ac['authority']['requester_public_key_files']=requester_keys
 (run_root/'authority/authority.json').write_text(json.dumps(ac))
for dirname,_ in provider_dirs:
 provider_manifest=manifest
 if ((args.replacement_after_first_event or args.stage_interruption) and
     dirname == provider_keys[provider_a]['dir']):
  provider_manifest=copy.deepcopy(manifest)
  # Space apart actual ONNX epochs so the fault lands before the second token.
  provider_manifest['services'][0]['artifacts'][0]['metadata']['executionDelayMs']='500'
 (run_root/dirname/'plan.json').write_text(json.dumps(plan))
 (run_root/dirname/'manifest.json').write_text(json.dumps(provider_manifest))
# input bundle
payload=struct.pack('<q',3); outb=b'NDITB001'+struct.pack('<I',1)+struct.pack('<I',9)+b'input_ids'+struct.pack('<I',3)+struct.pack('<I',2)+struct.pack('<q',1)+struct.pack('<q',1)+struct.pack('<Q',len(payload))+payload;(run_root/'requester/input.bin').write_bytes(outb)
if args.stored_model_reuse:
 for name in consumer_ids:
  (run_root/name/'input.bin').write_bytes(outb)
# launch env
base=os.environ.copy(); base.update({'NDN_CLIENT_TRANSPORT':'unix://'+str(nfd_socket),'PATH':'/usr/bin:/bin:/usr/sbin:/sbin:/usr/local/bin','NDNSF_CONTROLLER_GENERATION_STATE':str(run_root/'shared/controller-generation.state'),'NDN_LOG':'ndn_service_framework.*=TRACE:ndnsf.di.NativeRequester=WARN','NDNSF_DI_RUNTIME_TIMING':'1'})
# Qualification oracles consume the native evidence component explicitly;
# ordinary runtime logging remains controlled by its application configuration.
base['NDN_LOG']+=':ndnsf.di.RuntimeEvidence='+('TRACE' if args.four_stage or args.two_stage else 'WARN')
if args.stored_model_reuse:
 base['NDN_LOG']=base['NDN_LOG'].replace('ndn_service_framework.*=TRACE',
                                      'ndn_service_framework.*=WARN')
def launch(cmd,env,name):
 p=b.run(cmd,env,run_root/(name+'.log'),wait=False)
 (run_root/(name+'.pid')).write_text(str(p.pid)+'\n')
 starts[p.pid]=(name,time.monotonic())
 return p
starts={}
measurements={'scope':'native tiny causal-LM stored-model process qualification',
              'source_bytes':len(src),'phases':[],'first_failure':None,'forced_cleanup':[],
              'cleanup_errors':[],'live_processes':[]}
if args.four_stage:
 measurements['scope']='native canonical four-stage CPU process qualification'
if args.replacement:
 measurements['scope']='native tiny causal-LM stream replacement process qualification'
if args.placement_control:
 measurements['scope']=('native canonical two-stage placement-control process qualification'
                        if args.two_stage else
                        'native tiny causal-LM stream placement-control process qualification')
 measurements['placement_control']=args.placement_control
 measurements['placement_target']=rc.get('fixed_placement',{}).get('role_providers',{}).get(stream_role)
 measurements['pause_provider_a_before_request']=args.pause_provider_a_before_request
 if args.two_stage:
  measurements['placement_targets']=rc.get('fixed_placement',{}).get('role_providers',{})
  measurements['placement_strategy']=rc['request'].get('placement_strategy')
  measurements['stage_transport']='tcp4://127.0.0.1:6363' if args.stage_tcp else 'unix'
  measurements['memory_mib']={name:(args.memory_a_mib if name==provider_a else 64)
                              for name in provider_names}
  measurements['provider_roles']={name:provider_role(name) for name in provider_names}
def wait_phase(process,timeout=60,require_success=True):
 name,started=starts[process.pid]
 try:
  result=process.wait(timeout=remaining_timeout(timeout))
 finally:
  measurements['phases'].append({'name':name,'wall_seconds':time.monotonic()-started,
                                 'cpu_seconds':None,'exit_code':process.poll()})
 if require_success and result != 0:
  raise RuntimeError(name+' exited '+str(result)+'; see '+str(run_root/(name+'.log')))
 return result
def refresh_consumer_retention(directory):
 path=directory/'config.json'
 config=json.loads(path.read_text())
 # Conversation grant expiry is the retention deadline, bounded by Authority policy.
 config['conversation']['turn']['retention_deadline_ms']=int(time.time()*1000)+ac['max_grant_ttl_ms']
 path.write_text(json.dumps(config))
children=[]
try:
 nfd=launch(['/usr/local/bin/nfd','--config',str(nfdconf)],base,'nfd');children.append(nfd)
 nfd_deadline=time.monotonic()+remaining_timeout(10)
 while not nfd_socket.exists():
  if nfd.poll() is not None or time.monotonic() >= nfd_deadline:
   raise RuntimeError('private NFD socket unavailable; see '+str(run_root/'nfd.log'))
  time.sleep(.05)
 run_command(['/usr/local/bin/nfdc','strategy','set','/example/hello/group','/localhost/nfd/strategy/multicast'],env=base,check=True,stdout=subprocess.PIPE,stderr=subprocess.PIPE)
 def penv(store):
  return b.actor_environment(base,store)
 ensure_identities=','.join(['/example/hello/authority']+provider_names+['/example/hello/user']+extra_identities)
 controller_env=b.controller_environment(base,run_root/'controller-store')
 c=launch([str(CONTROLLER),'--controller-prefix','/example/hello/controller','--policy-file',str(policy),'--trust-schema',str(run_root/'shared/trust-schema.conf'),'--ensure-identities',ensure_identities,'--no-serve-certificates','--run-for-ms','180000' if args.stored_model_reuse else '120000'],controller_env,'controller');children.append(c); wait_ready(c,run_root/'controller.log','NDNSF_CONTROLLER_READY',30)
 if args.stored_model_reuse:
  repo_env=penv(run_root/'repo-store')
  repo_env['NDNSF_DEPLOYMENT_BOOT_ID']='spec222-owned-repo'
  repo=launch([str(b.native_program(BUILD, "DistributedRepoServer", source_subdir="NDNSF-DistributedRepo")),
               '--repo-node',repo_node,'--provider-identity',repo_provider,
               '--database',str(run_root/'repo/store.sqlite'),'--repo-mode','persistent',
               '--group-prefix','/example/hello/group',
               '--authority-identity','/example/hello/controller',
               '--service-prefix',repo_service,
               '--trust-schema',str(run_root/'authority/trust-schema.conf')],repo_env,'repo')
  children.append(repo)
  wait_ready(repo,run_root/'repo.log','NDNSF_REPO_READY',60)
  prepare_env=penv(run_root/'requester-store')
  prepare_env['NDNSF_DI_WORKER_BINARY']=str(WORKER)
  preparer=launch([str(REQUESTER),'--config',str(run_root/'requester/prepare.json'),
                   '--prepare-only'],prepare_env,'preparer')
  children.append(preparer)
  wait_phase(preparer)
  print('preparer rc',preparer.returncode)
  handle=run_root/'requester/stored-handle.json'
  if args.request_time_model_preparation:
   original_handle=handle.read_bytes()
   (run_root/'requester/model.onnx').unlink()
   ready=launch([str(REQUESTER),'--config',str(run_root/'requester/prepare.json'),
                 '--prepare-only'],prepare_env,'preparer-ready')
   children.append(ready)
   wait_phase(ready)
   print('preparer-ready rc',ready.returncode)
   measurements['source_preparation']={'ready_exit_code':ready.returncode,
       'source_absent':not (run_root/'requester/model.onnx').exists(),
       'same_private_handle':handle.read_bytes()==original_handle}
  for name in consumer_ids:
   shutil.copy2(handle,run_root/name/'stored-handle.json')
   (run_root/name/'stored-handle.json').chmod(0o600)
  for filename in ('model.onnx','private.pem','requester-private.pem',
                   'stored-handle.json','stored-preparation.json'):
   (run_root/'requester'/filename).unlink(missing_ok=True)
  shutil.rmtree(run_root/'requester-store')
  shutil.rmtree(run_root/'bootstrap-store')
  restart_started=time.monotonic()
  restart_exits=[]
  measurements['infrastructure_restart']={'exits':restart_exits,'wall_seconds':None,
                                          'same_stores_and_credentials':True}
  for process in (repo,c,nfd):
   stopped_at=time.monotonic()
   status=b.stop(process,timeout=remaining_timeout(4))
   restart_exits.append({'name':starts[process.pid][0],'exit_code':status,
                         'stop_wall_seconds':time.monotonic()-stopped_at})
   measurements['infrastructure_restart']['wall_seconds']=time.monotonic()-restart_started
   if status != 0:
    raise RuntimeError('infrastructure restart did not drain '+starts[process.pid][0]+
                       ' exit='+str(status))
  state_path=run_root/'shared/controller-generation.state'
  shutil.copy2(state_path,run_root/'shared/controller-before-restart.state')
  (run_root/'shared/controller-before-restart.state').chmod(0o600)
  if nfd_socket.exists() or nfd_socket.is_symlink():
   if nfd_socket.is_symlink() or not nfd_socket.is_socket():
    raise RuntimeError('owned NFD restart path is not a socket')
   nfd_socket.unlink()
  nfd=launch(nfd.args,base,'nfd-restart');children.append(nfd)
  nfd_deadline=time.monotonic()+remaining_timeout(10)
  while not nfd_socket.exists():
   if nfd.poll() is not None or time.monotonic() >= nfd_deadline:
    raise RuntimeError('restarted private NFD socket unavailable')
   time.sleep(.05)
  run_command(['/usr/local/bin/nfdc','strategy','set','/example/hello/group',
               '/localhost/nfd/strategy/multicast'],env=base,check=True,
               stdout=subprocess.PIPE,stderr=subprocess.PIPE)
  c=launch(c.args,controller_env,'controller-restart');children.append(c)
  wait_ready(c,run_root/'controller-restart.log','NDNSF_CONTROLLER_READY',30)
  repo=launch(repo.args,repo_env,'repo-restart');children.append(repo)
  wait_ready(repo,run_root/'repo-restart.log','NDNSF_REPO_READY',60)
  measurements['infrastructure_restart']['wall_seconds']=time.monotonic()-restart_started
  # With CS disabled and A gone, only the restored Repo route can serve A's Data.
  routes=run_command(['/usr/local/bin/nfdc','route','list'],env=base,check=True,
                        text=True,stdout=subprocess.PIPE,stderr=subprocess.PIPE)
  (run_root/'routes-after-preparer.txt').write_text(routes.stdout)
  measurements['preparer_offline']=preparer.poll() == 0
  measurements['source_removed']=not (run_root/'requester/model.onnx').exists()
  measurements['credential_store_removed']=not (run_root/'requester-store').exists()
  measurements['fixture_setup_seconds']=time.monotonic()-driver_started
 a=launch([str(AUTHORITY),'--config',str(run_root/'authority/authority.json')],penv(run_root/'authority-store'),'authority');children.append(a); wait_ready(a,run_root/'authority.log','NATIVE_GRANT_AUTHORITY_READY',30)
 def provider_command(name):
  data=provider_keys[name]; provider_dir=run_root/data['dir']
  shutil.copy2(data['offer_private'],provider_dir/'offer-private.pem')
  role=provider_role(name)
  return [str(PROVIDER),'--plan',str(provider_dir/'plan.json'),'--manifest',str(provider_dir/'manifest.json'),'--service','/Inference/NativeStream','--provider',name,'--group','/example/hello/group','--controller','/example/hello/controller','--trust-schema',str(provider_dir/'trust-schema.conf'),'--roles',role,'--serve','--run-for-ms','60000','--artifact-cache-dir',str(provider_dir/'cache'),'--tokenizer-json',str(fixture_path('spec175/tiny-causal-lm-v1/standalone/tokenizer.json')),'--selection-offer-key-file',str(provider_dir/'offer-private.pem'),'--offer-backend','onnxruntime-cpu','--offer-can-provision','--offer-has-model']
 provider_processes={}
 provider_envs={}
 for index,name in enumerate(provider_names):
  data=provider_keys[name]; provider_dir=run_root/data['dir']; store=run_root/(data['dir']+'-store')
  pe=penv(store); pe['SPEC181_GRANT_AUTHORITY_PUBLIC_KEY']=str(provider_dir/'authority-public.pem'); pe['SPEC181_PROVIDER_RECIPIENT_KEY_MAP']=str(provider_dir/'recipient-key-map.json'); pe['NDNSF_DI_WORKER_BINARY']=str(WORKER)
  provider_log=(data['dir'] if args.four_stage or args.two_stage else
                ('provider' if index == 0 else 'provider-b'))
  if args.stage_tcp and name == provider_b:
   pe['NDN_CLIENT_TRANSPORT']='tcp4://127.0.0.1:6363'
  command=provider_command(name)
  if args.stage_interruption:
   # Keep the same fetch setting as the archived T008 trials.
   command+=['--repo-fetch-timeout-ms','6000']
  if args.replacement_after_first_event or args.placement_control:
   command+=['--statistics-file',str(provider_dir/'statistics.jsonl')]
  if args.placement_control:
   memory_mib=args.memory_a_mib if name == provider_a else args.memory_b_mib
   command+=['--limit-memory-mib',str(memory_mib)]
  if args.stored_model_reuse:
   command[command.index('--run-for-ms')+1]='180000'
  process=launch(command,pe,provider_log); children.append(process); wait_ready(process,run_root/(provider_log+'.log'),'NDNSF_DI_NATIVE_PROVIDER_READY',45)
  provider_processes[name]=process; provider_envs[name]=pe
 p=provider_processes[provider_a]; pe=provider_envs[provider_a]; pm=provider_command(provider_a)
 if args.stage_tcp:
  sockets=run_command(['ss','-Htnp','dst','127.0.0.1:6363'],check=True,timeout=5,
                      capture_output=True,text=True).stdout
  if 'pid='+str(provider_processes[provider_b].pid)+',' not in sockets:
   raise RuntimeError('stage 1 TCP connection not observed')
  measurements['stage_socket']=sockets.strip()
 # requester direct first (and, when requested, a second process using the
 # native journal checkpoint produced by the first process).
 requester_dir=run_root/('consumer-b' if args.stored_model_reuse else 'requester')
 requester_store=run_root/('consumer-b-store' if args.stored_model_reuse else 'requester-store')
 if args.stored_model_reuse:
  refresh_consumer_retention(requester_dir)
 re=penv(requester_store); re.update({'NDNSF_DI_WORKER_BINARY':str(WORKER)})
 requester_command=[str(REQUESTER)]
 if args.host_requester:
  prefix=Path(os.environ['NDNSF_TEST_RUNTIME_PREFIX'])
  site=Path(os.environ['NDNSF_TEST_PYTHON_SITE'])
  if not prefix.is_absolute() or not (prefix/'lib').is_dir():
   raise RuntimeError('installed host requester requires an absolute SDK prefix')
  if not site.is_absolute() or not site.is_dir():
   raise RuntimeError('installed host requester requires an absolute Python site')
  re['LD_LIBRARY_PATH']=str(prefix/'lib')+':'+re.get('LD_LIBRARY_PATH','')
  re['PYTHONPATH']=str(site)
  re['PYTHONNOUSERSITE']='1'
  requester_command=[os.environ.get('NDNSF_TEST_PYTHON','/usr/bin/python3'),
                     str(ROOT/'tests/installed-api/native-host-stream.py'),
                     '--cancel-after-event',str(args.host_cancel_after_event)]
  if args.repository_input:
   requester_command+=['--repository-input']
 if args.repository_input:
  # The caller's temporary DataRef is destroyed before ACK closes. Native
  # request ownership must keep the original protected input available.
  re['NDNSF_REQUEST_LARGE_DATA_RETENTION_MS']='50'
 requester_command+=['--config',str(requester_dir/'config.json'),'--input',str(requester_dir/'input.bin'),'--output',str(requester_dir/'output.bin')]
 stopped_provider_a=False
 if args.pause_provider_a_before_request:
  os.kill(p.pid,signal.SIGSTOP); stopped_provider_a=True
 if args.require_stage_recovery:
  measurements['runtime_prefix']=os.environ.get('NDNSF_TEST_RUNTIME_PREFIX')
  measurements['native_programs']={path.name:str(path.resolve()) for path in
                                    (CONTROLLER,AUTHORITY,PROVIDER,REQUESTER,WORKER,inspector)}
  launch_us=steady_us()
 rq=launch(requester_command,re,'requester');children.append(rq)
 if args.replacement:
  if args.replacement_after_first_event:
   wait_ready(rq,first_event,'first-event-flushed',30)
  else:
   # Pause between A's authenticated ACK and the first Selection/stream attempt.
   wait_ready(rq,run_root/'requester.log','providerName='+provider_a+' status=true',30)
  os.kill(p.pid,signal.SIGSTOP); stopped_provider_a=True
  if args.replacement_after_first_event:
   resume_reader.touch()
 if args.stage_interruption:
  stage=measurements['stage_interruption']={'mode':args.stage_interruption,
    'dependency_timeout_ms':6000,'request_timeout_ms':rc['request']['timeout_ms'],
    'provider_a_pid':p.pid,'provider_b_pid':provider_processes[provider_b].pid,
    'requester_pid':rq.pid}
  if args.require_stage_recovery:
   stage['launch_us']=launch_us
  wait_ready(rq,first_event,'first-event-flushed',30)
  stage['first_seen_us']=steady_us()
  pending=[line.split(' request=')[1] for line in (run_root/'requester.log').read_text().splitlines()
           if line.startswith('NATIVE_STREAM_FIRST_EVENT_STATUS=PENDING index=0 request=')]
  if len(pending)!=1 or rq.poll() is not None:
   raise RuntimeError('request was not pending after its first output')
  stage['request']=pending[0]
  os.kill(p.pid,signal.SIGSTOP); stopped_provider_a=True
  limit=time.monotonic()+remaining_timeout(1)
  while Path('/proc/'+str(p.pid)+'/status').read_text().split('State:')[1].split()[0]!='T':
   if time.monotonic()>=limit:
    raise RuntimeError('provider A did not stop')
   time.sleep(.005)
  stage['stopped_us']=steady_us()
  resume_reader.touch()
  # The reader barrier alone says nothing about B's actual input wait.
  limit=time.monotonic()+remaining_timeout(2)
  while not (edges:=second_dependency(stage['request'])):
   if rq.poll() is not None or time.monotonic()>=limit:
    raise RuntimeError('provider B did not request the second activation')
   time.sleep(.01)
  if [row['status'] for row in edges]!=['begin']:
   raise RuntimeError('provider B already finished its second fetch')
  stage['waiting_us']=steady_us()
  stage['dependency']=edges[0]
  if args.stage_interruption=='short':
   time.sleep(.75)
   if (rq.poll() is not None or second_dependency(stage['request'])!=edges or
       'NDNSF_DI_REQUEST_TERMINAL ' in (run_root/'requester.log').read_text()):
    raise RuntimeError('request or dependency closed before resuming A')
   stage['resume_us']=steady_us()
   os.kill(p.pid,signal.SIGCONT); stopped_provider_a=False
 if args.stored_model_reuse or args.four_stage:
  wait_phase(rq)
 elif args.placement_control:
  wait_phase(rq,require_success=False)
 else:
  rq.wait()
 print('requester rc',rq.returncode)
 if args.replacement and rq.returncode != expected_requester_exit:
  raise RuntimeError('unexpected native requester exit; see requester.log')
 if args.placement_control and rq.returncode not in placement_expected_exits:
  raise RuntimeError('unexpected native placement requester exit; see requester.log')
 if args.stage_interruption:
  stage['exit_us']=steady_us()
  stage['edge_at_exit']=second_dependency(stage['request'])
  fetched=[row for row in stage['edge_at_exit'] if row['status']=='complete']
  if args.stage_interruption=='short':
   if (len(fetched)!=1 or fetched[0]['plannedName']!=edges[0]['plannedName'] or
       int(fetched[0]['steady_us'])<stage['resume_us']):
    raise RuntimeError('B did not fetch the original dependency after resume')
  elif fetched:
   raise RuntimeError('B completed the paused dependency')
  elif args.require_stage_recovery and (
      Path('/proc/'+str(p.pid)+'/status').read_text().split('State:')[1].split()[0]!='T' or
      (run_root/'provider.log').read_text(errors='replace').count(
       'NDNSF_DI_PROVIDER_HANDLER_TIMING event=end ')!=1):
   raise RuntimeError('A was not paused after its first handler at requester exit')
  if not args.require_stage_recovery:
   check_interruption(stage,rq.returncode)
 if args.conversation and (run_root/'requester/conversation-state.json').is_file():
  state_path=run_root/'requester/conversation-state.json'
  if args.recovery:
   p.kill(); stopped=p.wait(); children.remove(p); print('provider first rc',stopped)
   p=launch(pm,pe,'provider-restart'); children.append(p)
   wait_ready(p,run_root/'provider-restart.log','NDNSF_DI_NATIVE_PROVIDER_READY',45)
  second=json.loads((run_root/'requester/config.json').read_text())
  # A resumed turn keeps the conversation parent but must use a fresh
  # request/generation identity.  The native coordinator rejects reusing the
  # first turn's generationId because it would alias request-local state.
  second_generation_id='fedcba9876543210fedcba9876543210'
  second_options=dict(options, generationId=second_generation_id)
  (run_root/'requester/options-second.json').write_text(json.dumps(second_options))
  second['request']['options_file']='options-second.json'
  second['conversation']['turn']={"mode":"APPEND_DELTA","generation_id":second_generation_id,"parent_state_file":"conversation-state.json","delta_token_ids":[3]}
  second.pop('stream_oracle',None)
  second['conversation'].pop('checkpoint_output_file',None)
  (run_root/'requester/config-second.json').write_text(json.dumps(second))
  rq2=launch([str(REQUESTER),'--config',str(run_root/'requester/config-second.json'),'--input',str(run_root/'requester/input.bin'),'--output',str(run_root/'requester/output-second.bin')],re,'requester-second');children.append(rq2); rq2.wait(); print('requester-second rc',rq2.returncode)
  wrong=json.loads((run_root/'requester/config-second.json').read_text())
  wrong['conversation']['turn']['parent_checkpoint_digest']='sha256:'+'0'*64
  (run_root/'requester/config-wrong-parent.json').write_text(json.dumps(wrong))
  rq3=launch([str(REQUESTER),'--config',str(run_root/'requester/config-wrong-parent.json'),'--input',str(run_root/'requester/input.bin'),'--output',str(run_root/'requester/output-wrong-parent.bin')],re,'requester-wrong-parent');children.append(rq3); rq3.wait(); print('requester-wrong-parent rc',rq3.returncode)
 elif args.conversation:
  # Leave the missing checkpoint for the C++ oracle to report from the
  # retained requester log; this driver only controls process lifecycle.
  print('conversation checkpoint handoff unavailable')
 if args.stored_model_reuse:
  directory=run_root/'consumer-c'
  refresh_consumer_retention(directory)
  env=penv(run_root/'consumer-c-store'); env['NDNSF_DI_WORKER_BINARY']=str(WORKER)
  consumer=launch([str(REQUESTER),'--config',str(directory/'config.json'),
                   '--input',str(directory/'input.bin'),'--output',str(directory/'output.bin')],
                  env,'requester-c')
  children.append(consumer)
  wait_phase(consumer)
  print('requester-c rc',consumer.returncode)
 print('ROOT',run_root)
 # The Python process driver deliberately stops at lifecycle orchestration.
 # The C++ parent selector reads these retained logs and owns every business
 # oracle for stream, conversation, recovery and replacement outcomes.
except BaseException as error:
 measurements['first_failure']=str(error)
 raise
finally:
 if 'stopped_provider_a' in locals() and stopped_provider_a:
  if args.stage_interruption:
   stage['cleanup_resume_us']=steady_us()
  if p.poll() is None:
   os.kill(p.pid,signal.SIGCONT)
 active_failure=sys.exc_info()[0] is not None
 strict_cleanup=(args.stored_model_reuse or args.four_stage or args.replacement or
                 args.placement_control)
 for p in reversed(children):
  try:
   b.stop(p)
  except Exception as error:
   if not strict_cleanup:
    raise
   measurements['cleanup_errors'].append(starts[p.pid][0]+': '+str(error))
  try:
   p._ndnsf_log_handle.close()
  except Exception as error:
   if not strict_cleanup:
    raise
   measurements['cleanup_errors'].append(starts[p.pid][0]+' log: '+str(error))
  if strict_cleanup and p.poll() == -signal.SIGKILL:
   measurements['forced_cleanup'].append(starts[p.pid][0])
 if strict_cleanup:
  measurements['actor_exit_codes']={starts[p.pid][0]:p.poll() for p in children}
  if args.four_stage:
   for name,code in measurements['actor_exit_codes'].items():
    if code != 0:
     measurements['cleanup_errors'].append(name+' exited '+str(code))
  if args.replacement:
   for name,code in measurements['actor_exit_codes'].items():
    expected = expected_requester_exit if name == "requester" else 0
    if code != expected:
     measurements['cleanup_errors'].append(name+' exited '+str(code))
  if args.placement_control:
   for name,code in measurements['actor_exit_codes'].items():
    expected=placement_expected_exits if name == "requester" else {0}
    if code not in expected:
     measurements['cleanup_errors'].append(name+' exited '+str(code))
  measurements['live_processes']=[p.pid for p in children if p.poll() is None]
  measurements['total_wall_seconds']=time.monotonic()-driver_started
  cleanup_failed=(measurements['forced_cleanup'] or measurements['cleanup_errors']
                  or measurements['live_processes'])
  if cleanup_failed and measurements['first_failure'] is None:
   measurements['first_failure']='owned process cleanup failed'
  receipt=('placement-process-measurements.json' if args.placement_control else
           'replacement-process-measurements.json' if args.replacement else
           'four-stage-process-measurements.json' if args.four_stage else
           'stored-process-measurements.json')
  try:
   # Providers flush their final attempt statistics during orderly shutdown.
   if args.require_stage_recovery and not active_failure and not cleanup_failed:
    check_interruption(stage,rq.returncode)
  except Exception as error:
   measurements['first_failure']=str(error)
   raise
  finally:
   (run_root/receipt).write_text(json.dumps(measurements,indent=2)+'\n')
  if not active_failure and cleanup_failed:
   raise RuntimeError('owned process cleanup was not clean; see '+receipt)
