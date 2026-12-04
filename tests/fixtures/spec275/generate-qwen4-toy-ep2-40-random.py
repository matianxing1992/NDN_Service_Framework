import onnx, struct, sys, random
from pathlib import Path
LAYER=int(sys.argv[1]) if len(sys.argv)>1 else 0
OUTPUT_DIR = Path(sys.argv[2]) if len(sys.argv) > 2 else Path("/tmp")
from onnx import helper, TensorProto
H=64;S=4;C=H*S;LOW=16
GDN_KH=4;GDN_VH=8;GDN_KD=4;GDN_VD=4;GDN_CONV=GP=2*GDN_KH*GDN_KD+GDN_VH*GDN_VD
EXPERTS=256;TOPK=8;INTER=16
nodes=[];inits=[]
def f(n,shape):
 k=1
 for d in shape:k*=d
 rng = random.Random("spec275/qwen4-toy/" + n)
 inits.append(helper.make_tensor(n, TensorProto.FLOAT, shape,
                                  [rng.uniform(-0.01, 0.01) for _ in range(k)]))
 return n
def i(n,v):inits.append(helper.make_tensor(n,TensorProto.INT64,[len(v)],v));return n
def bf(n,shape,words):
 t=onnx.TensorProto();t.name=n;t.data_type=TensorProto.BFLOAT16;t.dims.extend(shape);t.raw_data=b''.join(struct.pack('<H',w) for w in words);inits.append(t);return n
# weights
hn=f('hn',[C]);hd=f('hd',[LOW*C]);hu=f('hu',[C*LOW]);hb=f('hb',[S*C]);hinj=f('hinj',[1]);cfgH=i('cfgH',[5,1,S,H,LOW]);cfgE=i('cfgE',[4,1,S,H])
gq=f('gq',[GDN_CONV*H]);gz=f('gz',[GDN_VH*GDN_VD*H]);gb=f('gb',[GDN_VH*H]);ga=f('ga',[GDN_VH*H]);gc=f('gc',[GDN_CONV*4]);go=f('go',[H*GDN_VH*GDN_VD]);gng=f('gng',[GDN_VD]);gal=f('gal',[GDN_VH]);gdt=f('gdt',[GDN_VH]);gcs=f('gcs',[GDN_CONV*3]);grs=f('grs',[GDN_VH*GDN_KD*GDN_VD]);cfgG=i('cfgG',[5,H,GDN_KH,GDN_VH,GDN_KD,GDN_VD])
mr=f('mr',[EXPERTS*H]);mgu=f('mgu',[EXPERTS*2*INTER*H]);md=f('md',[EXPERTS*H*INTER]);msg=f('msg',[INTER*H]);msu=f('msu',[INTER*H]);msd=f('msd',[H*INTER]);mg=f('mg',[H]);cfgM=i('cfgM',[8,1,H,INTER,EXPERTS,TOPK,0,INTER])
HEADS=8;KVH=1;HD=8
aq=f('aq',[2*HEADS*HD*H]);ak=f('ak',[KVH*HD*H]);av=f('av',[KVH*HD*H]);ao=f('ao',[H*HEADS*HD]);aqn=f('aqn',[HD]);akn=f('akn',[HD]);acos=f('acos',[HD]);asin=f('asin',[HD]);ck=f('ck',[0,KVH*HD]);cvv=f('cvv',[0,KVH*HD]);sel=i('sel',[]);cfgA=i('cfgA',[5,H,HEADS,KVH,HD])
cfgP=i('cfgP',[8,1,H,INTER,EXPERTS,TOPK,0,50]) # unused
# rank configs
i('cfgM0',[8,1,H,INTER,EXPERTS,TOPK,0,128]);i('cfgM1',[8,1,H,INTER,EXPERTS,TOPK,128,256]);i('cfgShared',[5,1,H,INTER])
# pre path function
def pre(prefix):
 n=[];n.append(helper.make_node('Identity',['hidden'],[f'{prefix}h0']));cur=f'{prefix}h0'
 n.append(helper.make_node('HcMix',[cur,'hn','hd','hu','hb','hinj','cfgH'],[f'{prefix}mix',f'{prefix}inj'],domain='ndnsf.qwen4'))
 if LAYER % 4 == 3:
  n.append(helper.make_node('Attention',[f'{prefix}mix','aq','ak','av','ao','aqn','akn','acos','asin','ck','cvv','sel','cfgA'],[f'{prefix}sub',f'{prefix}k',f'{prefix}v'],domain='ndnsf.qwen4'))
 else:
  n.append(helper.make_node('GatedDelta',[f'{prefix}mix','gq','gz','gb','ga','gc','go','gng','gal','gdt','gcs','grs','cfgG'],[f'{prefix}sub',f'{prefix}cs',f'{prefix}rs'],domain='ndnsf.qwen4'))
 n.append(helper.make_node('HcExpand',[cur,f'{prefix}sub',f'{prefix}inj','cfgE'],[f'{prefix}h1'],domain='ndnsf.qwen4'))
 n.append(helper.make_node('HcMix',[f'{prefix}h1','hn','hd','hu','hb','hinj','cfgH'],[f'{prefix}mix2',f'{prefix}inj2'],domain='ndnsf.qwen4'))
 return n
# full
nf=pre('f_'); nf += [helper.make_node('MoeForward',['f_mix2','mr','mgu','md','msg','msu','cfgM','msd','mg'],['f_moe'],domain='ndnsf.qwen4'), helper.make_node('HcExpand',['f_h1','f_moe','f_inj2','cfgE'],['f_out'],domain='ndnsf.qwen4')]
# rank0
nr=pre('r_'); nr += [helper.make_node('MoeExpertPartial',['r_mix2','mr','mgu','md','cfgM0'],['r_part'],domain='ndnsf.qwen4'), helper.make_node('MoeShared',['r_mix2','msg','msu','msd','mg','cfgShared'],['r_shared'],domain='ndnsf.qwen4')]
# post graph separately: takes h1, inj2, moe
# build models helper
def build(nodes, inputs, outputs, name):
 g=helper.make_graph(nodes,name,inputs,outputs,inits)
 m=helper.make_model(g,opset_imports=[helper.make_opsetid('',17),helper.make_opsetid('ndnsf.qwen4',1)])
 onnx.save(m, OUTPUT_DIR / f"{name}_{LAYER}.onnx")
 print(name,len(nodes))
hidden=helper.make_tensor_value_info('hidden',TensorProto.FLOAT,[1,S,H]); ids=helper.make_tensor_value_info('ids',TensorProto.INT64,[16])
build(nf,[hidden,ids],[helper.make_tensor_value_info('f_out',TensorProto.FLOAT,[1,S,H])],'toy_tp_full')
build(nr,[hidden,ids],[helper.make_tensor_value_info('r_part',TensorProto.FLOAT,[1,H]),helper.make_tensor_value_info('r_shared',TensorProto.FLOAT,[1,H]),helper.make_tensor_value_info('r_h1',TensorProto.FLOAT,[1,S,H]),helper.make_tensor_value_info('r_inj2',TensorProto.FLOAT,[1,S])],'toy_tp_rank0')
# rank1: same pre, partial 8..16, shared zero omitted; output part
nr1=pre('q_'); nr1 += [helper.make_node('MoeExpertPartial',['q_mix2','mr','mgu','md','cfgM1'],['q_part'],domain='ndnsf.qwen4')]
build(nr1,[hidden,ids],[helper.make_tensor_value_info('q_part',TensorProto.FLOAT,[1,H])],'toy_tp_rank1')
# post graph
pg=[helper.make_node('HcExpand',['h1','moe','inj2','cfgE'],['out'],domain='ndnsf.qwen4')]
build(pg,[helper.make_tensor_value_info('h1',TensorProto.FLOAT,[1,S,H]),helper.make_tensor_value_info('moe',TensorProto.FLOAT,[1,H]),helper.make_tensor_value_info('inj2',TensorProto.FLOAT,[1,S])],[helper.make_tensor_value_info('out',TensorProto.FLOAT,[1,S,H])],'toy_tp_post')
