#!/usr/bin/env python3
from pathlib import Path
import os,time,json,traceback,hashlib
os.environ['OPENBLAS_NUM_THREADS']='8'
import argparse
parser=argparse.ArgumentParser(description="公开SIFT与固定种子FP32合成数据、精确FP64真值准备")
parser.add_argument('--sift-base',type=Path,required=True)
parser.add_argument('--sift-queries',type=Path,required=True)
parser.add_argument('--output',type=Path,required=True)
args=parser.parse_args()
import numpy as np
OUT=args.output.resolve();OUT.mkdir(parents=True,exist_ok=True)
status=OUT/'data-status.json';r={'state':'running','datasets':{}}
def save():
 p=status.with_suffix('.tmp');p.write_text(json.dumps(r,indent=2));os.replace(p,status)
def literal(v):return '['+','.join(format(float(x),'.9g') for x in v)+']'
try:
 for key,dim in [('public-sift128',128),('synthetic256',256),('synthetic128',128)]:
  r['active']=key;save();p=OUT/key;p.mkdir(exist_ok=True)
  if key.startswith('public'):
   base=np.load(args.sift_base,allow_pickle=False)[:250000];queries=np.load(args.sift_queries,allow_pickle=False)[:4096]
   assert base.shape==(250000,128) and queries.shape==(4096,128) and base.dtype==queries.dtype==np.float32
  else:
   rng=np.random.default_rng(20261028);base=rng.standard_normal((250000,dim)).astype(np.float32);queries=rng.standard_normal((4096,dim)).astype(np.float32)
  np.save(p/'base.npy',base);np.save(p/'queries.npy',queries);ids=np.arange(250000,dtype=np.int64)*17+1000001
  b=base.astype(np.float64);norm=np.sum(b*b,axis=1);truth=[]
  for first in range(0,4096,16):
   q=queries[first:first+16].astype(np.float64);d=np.sum(q*q,axis=1)[:,None]+norm[None,:]-2*q@b.T
   sel=np.argpartition(d,99,axis=1)[:,:100];order=np.take_along_axis(sel,np.argsort(np.take_along_axis(d,sel,axis=1),axis=1),axis=1);truth.append(ids[order])
  truth=np.concatenate(truth);np.save(p/'truth.npy',truth);del b,d
  with (p/'items.tsv').open('w') as f:
   for vid,v in zip(ids,base):f.write(str(int(vid))+'\t'+literal(v)+'\n')
  r['datasets'][key]={'n':250000,'nq':4096,'dim':dim,'base_sha256':hashlib.sha256(base.tobytes()).hexdigest(),'queries_sha256':hashlib.sha256(queries.tobytes()).hexdigest(),'state':'ready'};save()
 r['state']='passed'
except Exception as e:r.update(state='failed',error=str(e),traceback=traceback.format_exc())
finally:save()

if __name__ == "__main__":
 raise SystemExit(0 if r["state"]=="passed" else 1)
