#!/usr/bin/env python3
"""完整 SQL 测试共用的隔离进程与结果校验工具；不接触赛事平台。"""

from pathlib import Path
import os,sys,json,time,subprocess,signal,socket,traceback,hashlib
import numpy as np
import pymysql
RUN=Path(__file__).resolve().parent
WORK=RUN/'sql-smoke-v5-3'
PORT=28831
r={'marker':'CODEX_AMD_V5_SQL_SMOKE','state':'running','started':time.time(),'scope':'full_seekdb_SQL_on_provided_10K_not_official_250K_score','source_base':'634888d9b037153fa143d2c913ba4b25503e1d62','cases':{},'steps':[]}
status=RUN/'sql-smoke-status-v3.txt'
def save():
 p=status.with_suffix('.tmp');p.write_text(json.dumps(r,ensure_ascii=False,indent=2));os.replace(p,status)
def phase(name):r['active_step']=name;save()
def connect():
 return pymysql.connect(host='127.0.0.1',port=PORT,user='root',charset='utf8mb4',autocommit=True,local_infile=True,connect_timeout=2,read_timeout=300,write_timeout=300)
def logtext(base):
 p=base/'log/seekdb.log'
 return p.read_text(errors='replace') if p.exists() else ''
def log_positions(base):
 return {p.stat().st_ino:p.stat().st_size for p in (base/'log').glob('seekdb.log*') if p.is_file() and not p.name.endswith(('.zst','.gz','.lz4'))}
def log_events_since(base,positions):
 events=[];seen=set()
 for p in (base/'log').glob('seekdb.log*'):
  if not p.is_file() or p.name.endswith(('.zst','.gz','.lz4')):continue
  stat=p.stat()
  if stat.st_ino in seen:continue
  seen.add(stat.st_ino);offset=positions.get(stat.st_ino,0)
  if stat.st_size<offset:offset=0
  with p.open('rb') as f:
   f.seek(offset)
   for raw in f:
    line=raw.decode('utf-8',errors='replace')
    if any(term in line for term in ['serialized GPU CAGRA snapshot','deserialized GPU CAGRA snapshot','lazily built VSAG fallback']):events.append(line.strip())
 return events
def stop(process,base):
 if process is None or process.poll() is not None:return
 command=Path('/proc')/str(process.pid)/'cmdline'
 if str(base).encode() not in command.read_bytes():raise RuntimeError('refusing to stop unrelated process')
 process.terminate()
 try:process.wait(timeout=90)
 except subprocess.TimeoutExpired:process.kill();process.wait();raise RuntimeError('database graceful shutdown timeout')
def start(name,base):
 binary=RUN/(name+'-full')/'seekdb';bridge=RUN/(name+'-bridge')
 base.mkdir(parents=True,exist_ok=True)
 env=os.environ.copy();env['LD_LIBRARY_PATH']=str(bridge)+':/opt/hipvs/lib:/opt/rocm/lib:/usr/lib/x86_64-linux-gnu:'+env.get('LD_LIBRARY_PATH','')
 args=[str(binary),'--base-dir='+str(base),'--port='+str(PORT),'--nodaemon','--parameter','_memory_budget=12G','--parameter','datafile_size=2G','--parameter','datafile_maxsize=8G','--parameter','log_disk_size=2G','--log-level','INFO']
 log=(base.parent/(base.name+'.stdout.log')).open('a');process=subprocess.Popen(args,env=env,stdout=log,stderr=subprocess.STDOUT,start_new_session=True)
 deadline=time.monotonic()+240
 while time.monotonic()<deadline:
  if process.poll() is not None:raise RuntimeError('database exited '+str(process.returncode)+'; '+(base.parent/(base.name+'.stdout.log')).read_text(errors='replace')[-5000:])
  try:
   conn=connect()
   with conn.cursor() as cur:cur.execute('select 1');assert cur.fetchone()[0]==1
   maps=Path('/proc')/str(process.pid)/'maps';loaded=maps.read_text(errors='replace');expected=str(bridge/'libseekdb_cuvs_bridge.so')
   if expected not in loaded:conn.close();stop(process,base);raise RuntimeError('database did not load the expected bridge: '+name)
   return process,conn,expected
  except (pymysql.MySQLError,OSError):time.sleep(1)
 stop(process,base);raise RuntimeError('database readiness timeout: '+logtext(base)[-6000:])
def literal(v):return '['+','.join(format(float(x),'.9g') for x in v)+']'
def query_sql(table,vector,k,approx=True):
 return 'SELECT id FROM '+table+" ORDER BY l2_distance(v,'"+vector+"')"+(' APPROXIMATE' if approx else '')+' LIMIT '+str(k)
def fetch(cur,sql,k,allowed):
 cur.execute(sql);values=[int(x[0]) for x in cur.fetchall()]
 if len(values)!=k or len(set(values))!=k or not set(values)<=allowed:raise RuntimeError('SQL result_integrity failed')
 return values
def recall(values,truth):return len(set(values)&set(truth))/len(truth)
