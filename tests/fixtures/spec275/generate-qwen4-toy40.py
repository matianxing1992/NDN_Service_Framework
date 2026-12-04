import sys
import onnx, struct
from onnx import helper, TensorProto
START=int(sys.argv[2]) if len(sys.argv)>2 else 0
END=int(sys.argv[3]) if len(sys.argv)>3 else 40
H=64; S=4; C=H*S; EMB=128; LOW=16
GDN_KH=4; GDN_VH=8; GDN_KD=4; GDN_VD=4; GDN_CONV=2*GDN_KH*GDN_KD+GDN_VH*GDN_VD
HEADS=8; KVH=1; HD=8
EXPERTS=256; TOPK=8; INTER=16
nodes=[]; inits=[]
def f(name, shape):
    n=1
    for d in shape: n*=d
    t=onnx.TensorProto(); t.name=name; t.data_type=TensorProto.FLOAT; t.dims.extend(shape)
    t.raw_data=b"\0"*(4*n); inits.append(t); return name
def i(name, vals):
    inits.append(helper.make_tensor(name,TensorProto.INT64,[len(vals)],vals)); return name
def bf(name, shape, words):
    t=onnx.TensorProto();t.name=name;t.data_type=TensorProto.BFLOAT16;t.dims.extend(shape);t.raw_data=b''.join(struct.pack('<H',w) for w in words);inits.append(t);return name
# shared weights
table=bf('table',[1,8],[0x3f80]*8)
ids=helper.make_tensor_value_info('ids',TensorProto.INT64,[16])
# PLE weights
pk=f('pk',[C*EMB]); pv=f('pv',[H*EMB]); pnk=f('pnk',[C]); pnq=f('pnq',[C]); pnc=f('pnc',[C]); pc=f('pc',[C*4]); pcs=f('pcs',[C*9]); cfgP=i('cfgP',[1,S,H])
# HC
hn=f('hn',[C]); hd=f('hd',[LOW*C]); hu=f('hu',[C*LOW]); hb=f('hb',[S*C]); hinj=f('hinj',[1]) # nonempty => injection
cfgH=i('cfgH',[5,1,S,H,LOW])
cfgE=i('cfgE',[4,1,S,H])
# GDN
gq=f('gq',[GDN_CONV*H]); gz=f('gz',[GDN_VH*GDN_VD*H]); gb=f('gb',[GDN_VH*H]); ga=f('ga',[GDN_VH*H]); gc=f('gc',[GDN_CONV*4]); go=f('go',[H*GDN_VH*GDN_VD]); gng=f('gng',[GDN_VD]); gal=f('gal',[GDN_VH]); gdt=f('gdt',[GDN_VH]); gcs=f('gcs',[GDN_CONV*3]); grs=f('grs',[GDN_VH*GDN_KD*GDN_VD]); cfgG=i('cfgG',[5,H,GDN_KH,GDN_VH,GDN_KD,GDN_VD])
# Attention
aq=f('aq',[2*HEADS*HD*H]); ak=f('ak',[KVH*HD*H]); av=f('av',[KVH*HD*H]); ao=f('ao',[H*HEADS*HD]); aqn=f('aqn',[HD]); akn=f('akn',[HD]); acos=f('acos',[HD]); asin=f('asin',[HD]); ck=f('ck',[0,KVH*HD]); cvv=f('cvv',[0,KVH*HD]); sel=i('sel',[]); cfgA=i('cfgA',[5,H,HEADS,KVH,HD])
# MoE
mr=f('mr',[EXPERTS*H]); mgu=f('mgu',[EXPERTS*2*INTER*H]); md=f('md',[EXPERTS*H*INTER]); msg=f('msg',[INTER*H]); msu=f('msu',[INTER*H]); msd=f('msd',[H*INTER]); mg=f('mg',[H]); cfgM=i('cfgM',[8,1,H,INTER,EXPERTS,TOPK,0,INTER])
inp=[helper.make_tensor_value_info('hidden',TensorProto.FLOAT,[1,S,H]),ids]
cur='hidden'
for layer in range(START, END):
    if layer==1:
        nodes.append(helper.make_node('PleLayer',[cur,'ids',table,'pk','pv','pnk','pnq','pnc','pc','pcs','cfgP'],[f'ple{layer}',f'pst{layer}'],domain='ndnsf.qwen4'))
        nodes.append(helper.make_node('Add',[cur,f'ple{layer}'],[f'h{layer}a']))
        cur=f'h{layer}a'
    nodes.append(helper.make_node('HcMix',[cur,'hn','hd','hu','hb','hinj','cfgH'],[f'mix_{layer}',f'inj_{layer}'],domain='ndnsf.qwen4'))
    if layer % 4 == 3:
        nodes.append(helper.make_node('Attention',[f'mix_{layer}','aq','ak','av','ao','aqn','akn','acos','asin','ck','cvv','sel','cfgA'],[f'sub_{layer}',f'k{layer}',f'v{layer}'],domain='ndnsf.qwen4'))
    else:
        nodes.append(helper.make_node('GatedDelta',[f'mix_{layer}','gq','gz','gb','ga','gc','go','gng','gal','gdt','gcs','grs','cfgG'],[f'sub_{layer}',f'cs{layer}',f'rs{layer}'],domain='ndnsf.qwen4'))
    nodes.append(helper.make_node('HcExpand',[cur,f'sub_{layer}',f'inj_{layer}','cfgE'],[f'h{layer}b'],domain='ndnsf.qwen4'))
    nodes.append(helper.make_node('HcMix',[f'h{layer}b','hn','hd','hu','hb','hinj','cfgH'],[f'mix2_{layer}',f'inj2_{layer}'],domain='ndnsf.qwen4'))
    nodes.append(helper.make_node('MoeForward',[f'mix2_{layer}','mr','mgu','md','msg','msu','cfgM','msd','mg'],[f'moe_{layer}'],domain='ndnsf.qwen4'))
    nodes.append(helper.make_node('HcExpand',[f'h{layer}b',f'moe_{layer}',f'inj2_{layer}','cfgE'],[f'h{layer}c'],domain='ndnsf.qwen4'))
    nodes.append(helper.make_node('Identity',[f'h{layer}c'],[f'cut_{layer}']))
    cur=f'cut_{layer}'
if END == 40:
    nodes.append(helper.make_node('HcMix',[cur,'hn','hd','hu','hb','hinj','cfgH'],[f'final',f'finalinj'],domain='ndnsf.qwen4'))
    nodes.append(helper.make_node('Identity',['final'],['out']))
    out=helper.make_tensor_value_info('out',TensorProto.FLOAT,[1,H])
else:
    nodes.append(helper.make_node('Identity',[cur],['out']))
    out=helper.make_tensor_value_info('out',TensorProto.FLOAT,[1,S,H])
values=[]
for layer in range(40):
    values.append(helper.make_tensor_value_info(f'h{layer}c',TensorProto.FLOAT,[1,S,H]))
    values.append(helper.make_tensor_value_info(f'cut_{layer}',TensorProto.FLOAT,[1,S,H]))
g=helper.make_graph(nodes,'toy40',inp,[out],inits,value_info=values)
m=helper.make_model(g,opset_imports=[helper.make_opsetid('',17),helper.make_opsetid('ndnsf.qwen4',1)])
onnx.save(m,sys.argv[1] if len(sys.argv)>1 else 'qwen4_toy40.onnx'); print('saved nodes',len(nodes),'inits',len(inits))
