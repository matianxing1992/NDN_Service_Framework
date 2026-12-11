import json, pathlib, shutil, subprocess, time
PREFIX='/opt/onnxruntime/ndnsf-283'
FIX=pathlib.Path('/home/featurize/NDN/NDNSF/specs/283-qwen-4b-partition-placement/fixtures')
OUT=pathlib.Path('/home/featurize/results/spec283/placement')
REF=json.loads(pathlib.Path('/home/featurize/results/spec283/reference/turn-0-reference.json').read_text())['tokenIds']
LAYOUTS=['tp2-nat','pp2-nat','tp3-nat','tp4-nat']
def cli(*a): return subprocess.run([f'{PREFIX}/bin/ndnsf-di',*a],capture_output=True,text=True)
for name in LAYOUTS:
    profile=FIX/name/'profile.json'; work=f'/var/lib/spec283/nat-{name}'
    shutil.rmtree(work, ignore_errors=True)
    prep=subprocess.run(['/usr/bin/python3','/home/featurize/NDN/NDNSF/Experiments/prepare-native-deployment.py',
        '--local-profile-file',str(profile),'--provider-signing','ecdsa','--offline','--prefix',PREFIX,
        '--asset-manifest','/home/featurize/models/qwen3-4b-int4-fp16-v1/asset-manifest.json',
        '--model-cache-dir','/var/lib/ndnsf-caches/qwen4b-native','--work-root',work,
        '--namespace',f'/ndnsf/spec283/nat{name.replace("-","")}'],capture_output=True,text=True)
    if prep.returncode!=0:
        print(json.dumps({'layout':name,'prepareError':(prep.stdout+prep.stderr)[-240:]},sort_keys=True),flush=True); continue
    config=f'{work}/deployment.json'
    for label in ('cold','warm'):
        start=time.time(); cli('cluster','up','--config',config,'--timeout','1200','--timing')
        rec={'layout':name,'pass_name':label,'wallSeconds':round(time.time()-start,1)}
        ops=sorted(pathlib.Path(work).glob('evidence/*/*/operation.json'),key=lambda p:p.stat().st_mtime)
        if ops:
            d=json.loads(ops[-1].read_text()); r=d.get('requester') or {}
            rec.update({'exit':r.get('exit_code'),'requesterWall':round(r.get('wall_seconds') or 0,1)})
        o=pathlib.Path(work)/'evidence/turn-0-output.json'
        if o.is_file():
            t=json.loads(o.read_text()).get('tokenIds') or []
            rec['mismatch']=sum(1 for i in range(min(len(t),len(REF))) if t[i]!=REF[i])
        (OUT/'cells-natural.jsonl').open('a').write(json.dumps(rec,sort_keys=True)+'\n')
        print(json.dumps(rec,sort_keys=True),flush=True)
        cli('cluster','down','--config',config)
