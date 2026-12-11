import json, pathlib, subprocess, time
PREFIX='/opt/onnxruntime/ndnsf-283/bin/ndnsf-di'
OUT=pathlib.Path('/home/featurize/results/spec283/screen')
REF=json.loads(pathlib.Path('/home/featurize/results/spec283/reference/turn-0-reference.json').read_text())['tokenIds']
def cli(*a): return subprocess.run([PREFIX,*a],capture_output=True,text=True)
for block in (1,2,3):
    for name in ('tp2b','pp2'):
        work=pathlib.Path(f'/var/lib/spec283/{name}'); config=str(work/'deployment.json')
        cli('cluster','down','--config',config)
        start=time.time(); cli('cluster','up','--config',config,'--timeout','900','--timing')
        rec={'layout':name,'block':block,'wallSeconds':round(time.time()-start,1)}
        ops=sorted(work.glob('evidence/*/*/operation.json'),key=lambda p:p.stat().st_mtime)
        if ops:
            d=json.loads(ops[-1].read_text()); r=d.get('requester') or {}
            rec.update({'exit':r.get('exit_code'),'requesterWall':round(r.get('wall_seconds') or 0,1)})
        o=work/'evidence/turn-0-output.json'
        if o.is_file():
            t=json.loads(o.read_text()).get('tokenIds') or []
            rec['mismatch']=sum(1 for i in range(min(len(t),len(REF))) if t[i]!=REF[i])
        (OUT/'cells-k2.jsonl').open('a').write(json.dumps(rec,sort_keys=True)+'\n')
        print(json.dumps(rec,sort_keys=True),flush=True)
        cli('cluster','down','--config',config)
