#!/usr/bin/env python3
from pathlib import Path
import os,json,time,subprocess,signal,traceback,threading,hashlib,math
os.environ['OPENBLAS_NUM_THREADS']='8'
import argparse
parser=argparse.ArgumentParser(description="三组250K开发数据：冻结V5、旧候选与组合候选完整SQL配对；不是官方成绩")
parser.add_argument('--run-dir', type=Path, required=True)
parser.add_argument('--port', type=int, default=28840)
args=parser.parse_args()
import numpy as np
R=args.run_dir.resolve();R.mkdir(parents=True,exist_ok=True)
WORK=R/'sql-pairs-combined';status=R/'sql-pairs-combined-status.json'
import sql_validation_common as common
ns=vars(common);ns['RUN']=R;ns['PORT']=args.port
r={'state':'waiting_for_final_build','started':time.time(),'scope':'real_GPU_full_SQL_development_not_official_score','baseline':'634888d9b037153fa143d2c913ba4b25503e1d62','previous':'cebc741ac2ee3c1fc382ee6f3acb72a932c2a67d','datasets':{}};current_resource=None;monitor_stop=threading.Event();process=None;conn=None;dbdir=None
vram_files=list(Path('/sys/class/drm').glob('card[0-9]*/device/mem_info_vram_used'))
def save():
 p=status.with_suffix('.tmp');p.write_text(json.dumps(r,indent=2));os.replace(p,status)
def phase(x):r['active']=x;save()
def monitor():
 while not monitor_stop.wait(.1):
  item=current_resource
  if item is None:continue
  try:
   item['cgroup_sampled_peak_bytes']=max(item['cgroup_sampled_peak_bytes'],int(Path('/sys/fs/cgroup/memory.current').read_text()))
   item['vram_sampled_peak_bytes']=max(item['vram_sampled_peak_bytes'],sum(int(p.read_text()) for p in vram_files))
   if process and process.poll() is None:
    rss=int(Path('/proc',str(process.pid),'statm').read_text().split()[1])*4096;item['process_sampled_rss_peak_bytes']=max(item['process_sampled_rss_peak_bytes'],rss)
   item['samples']+=1
  except (OSError,ValueError):pass
thread=threading.Thread(target=monitor,daemon=True);thread.start()
def fetch(cur,v,k,allowed):return ns['fetch'](cur,ns['query_sql']('items',v,k),k,allowed)
try:
 save()
 b={'binary_sha256':{name:hashlib.sha256((R/(name+'-full/seekdb')).read_bytes()).hexdigest()
                     for name in ['baseline','previous','candidate']}}
 r['state']='running';r['binaries']=b['binary_sha256'];WORK.mkdir(exist_ok=False)
 for key,dim,order in [('public-sift128',128,['baseline','previous','candidate']),('synthetic256',256,['candidate','previous','baseline']),('synthetic128',128,['previous','baseline','candidate'])]:
  phase(key+'-load-prepared-data');p=R/'data-prepared'/key;base=np.load(p/'base.npy',allow_pickle=False);queries=np.load(p/'queries.npy',allow_pickle=False);truth=np.load(p/'truth.npy',allow_pickle=False);N=len(base);NQ=len(queries);assert N==250000 and NQ==4096
  ids=np.arange(N,dtype=np.int64)*17+1000001;allowed=set(ids.tolist());vectors=[ns['literal'](q) for q in queries]
  dataset={'dim':dim,'n':N,'nq':NQ,'kind':'public_SIFT_first250K_first4096_not_official_frozen_subset' if key.startswith('public') else 'fixed_seed_standard_normal_FP32_synthetic','input_sha256':hashlib.sha256(base.tobytes()).hexdigest(),'query_sha256':hashlib.sha256(queries.tobytes()).hexdigest(),'order':order,'cases':{}};r['datasets'][key]=dataset;save()
  for name in order:
   case={'state':'running','resources':{'cgroup_sampled_peak_bytes':0,'process_sampled_rss_peak_bytes':0,'vram_sampled_peak_bytes':0,'samples':0}};dataset['cases'][name]=case;current_resource=case['resources'];dbdir=WORK/(key+'-'+name+'-db')
   phase(key+'-'+name+'-bootstrap');process,conn,loaded=ns['start'](name,dbdir);case.update(loaded_bridge=loaded,initial_pid=process.pid);positions=ns['log_positions'](dbdir)
   with conn.cursor() as cur:
    cur.execute('SET SESSION ob_query_timeout=300000000');cur.execute('CREATE DATABASE pair_test');cur.execute('USE pair_test');cur.execute('CREATE TABLE items(id BIGINT PRIMARY KEY,v VECTOR('+str(dim)+'))')
    phase(key+'-'+name+'-load');start=time.perf_counter();cur.execute("LOAD DATA LOCAL INFILE %s INTO TABLE items FIELDS TERMINATED BY '\\t' LINES TERMINATED BY '\\n' (id,v)",(str(p/'items.tsv'),));case['load_seconds']=time.perf_counter()-start;cur.execute('SELECT COUNT(*) FROM items');assert cur.fetchone()[0]==N
    cur.execute('SELECT l2_distance(v,%s) FROM items WHERE id=%s',(ns['literal'](base[0]),int(ids[0])));assert float(cur.fetchone()[0])==0
    phase(key+'-'+name+'-DDL');start=time.perf_counter();cur.execute('CREATE VECTOR INDEX idx_items ON items(v) WITH (distance=l2,type=hnsw,lib=cuvs,m=16,ef_construction=200,ef_search=64)');case['ddl_seconds']=time.perf_counter()-start;fetch(cur,vectors[0],10,allowed);case['build_plus_first_query_seconds']=time.perf_counter()-start;case['queries']=[];save()
    for k in [10,100]:
     phase(key+'-'+name+'-queries-'+str(k));sqls=[ns['query_sql']('items',v,k) for v in vectors];rows=[];start=time.perf_counter()
     for sql in sqls:rows.append(ns['fetch'](cur,sql,k,allowed))
     elapsed=time.perf_counter()-start;recall=float(np.mean([ns['recall'](row,t[:k]) for row,t in zip(rows,truth)]));case['queries'].append({'k':k,'nq':NQ,'qps':NQ/elapsed,'seconds':elapsed,'recall':recall,'ids_valid_unique':True});save()
    before=[fetch(cur,v,100,allowed) for v in vectors[:16]];case['reload_recall_before']=float(np.mean([ns['recall'](row,t) for row,t in zip(before,truth[:16])]))
   events=ns['log_events_since'](dbdir,positions);assert any('serialized GPU CAGRA snapshot' in x for x in events);assert not any('lazily built VSAG fallback' in x for x in events);case['GPU_events_before_restart']=events
   conn.close();conn=None;ns['stop'](process,dbdir);process=None;positions=ns['log_positions'](dbdir)
   phase(key+'-'+name+'-restart');process,conn,_=ns['start'](name,dbdir);case['restart_pid']=process.pid;assert case['restart_pid']!=case['initial_pid']
   with conn.cursor() as cur:
    cur.execute('SET SESSION ob_query_timeout=300000000');cur.execute('USE pair_test');after=[fetch(cur,v,100,allowed) for v in vectors[:16]];case['reload_recall_after']=float(np.mean([ns['recall'](row,t) for row,t in zip(after,truth[:16])]))
   assert case['reload_recall_after']>=case['reload_recall_before']-.005
   events=ns['log_events_since'](dbdir,positions);assert any('deserialized GPU CAGRA snapshot' in x for x in events);assert not any('lazily built VSAG fallback' in x for x in events);case['GPU_events_after_restart']=events
   conn.close();conn=None;ns['stop'](process,dbdir);process=None;case['state']='passed';current_resource=None;save()
  b=dataset['cases']['baseline'];c=dataset['cases']['candidate'];old=dataset['cases']['previous'];dataset['build_ratio_vs_baseline']=b['build_plus_first_query_seconds']/c['build_plus_first_query_seconds'];dataset['build_ratio_vs_previous']=old['build_plus_first_query_seconds']/c['build_plus_first_query_seconds'];dataset['query_ratio_vs_baseline']=math.sqrt(math.prod(cq['qps']/bq['qps'] for bq,cq in zip(b['queries'],c['queries'])));dataset['query_ratio_vs_previous']=math.sqrt(math.prod(cq['qps']/bq['qps'] for bq,cq in zip(old['queries'],c['queries'])));dataset['quality_checks']=[]
  for bq,cq in zip(b['queries'],c['queries']):
   minimum=.95 if dim==128 else (.9 if cq['k']==10 else .85);dataset['quality_checks'].append({'k':cq['k'],'relative_gate':cq['recall']>=bq['recall']-.005,'absolute_gate_on_this_data':cq['recall']>=minimum,'minimum':minimum})
  dataset['query_regression_gate_on_this_data']=dataset['query_ratio_vs_baseline']>=.9;dataset['sampled_vram_ratio']=c['resources']['vram_sampled_peak_bytes']/max(1,b['resources']['vram_sampled_peak_bytes']);dataset['sampled_rss_ratio']=c['resources']['process_sampled_rss_peak_bytes']/max(1,b['resources']['process_sampled_rss_peak_bytes']);save()
 r['all_development_quality_gates_passed']=all(q['relative_gate'] and q['absolute_gate_on_this_data'] for d in r['datasets'].values() for q in d['quality_checks']);r['all_development_query_gates_passed']=all(d['query_regression_gate_on_this_data'] for d in r['datasets'].values());r['state']='passed' if r['all_development_quality_gates_passed'] and r['all_development_query_gates_passed'] else 'quality_or_query_gate_failed'
except Exception as e:r.update(state='failed',error=str(e),traceback=traceback.format_exc())
finally:
 if conn:
  try:conn.close()
  except Exception:pass
 if process:
  try:ns['stop'](process,dbdir)
  except Exception as e:r['cleanup_error']=str(e)
 monitor_stop.set();thread.join();r['finished']=time.time();r.pop('active',None);save()

if __name__ == "__main__":
 raise SystemExit(0 if r["state"]=="passed" else 1)
