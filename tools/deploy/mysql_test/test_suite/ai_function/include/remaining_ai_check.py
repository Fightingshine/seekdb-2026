#!/usr/bin/env python3
"""Offline integration tests for Ollama, reranking and SQL-row embedding batches.

Supplemental local tests, not an official contest scorer. Uses synthetic keys.
"""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import threading
import uuid
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


def seed(text):
    return int.from_bytes(hashlib.sha256(text.encode()).digest()[:2], 'big') / 65535.0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--scope', choices=['all','baseline','ollama','rerank','batch'], default='all')
    parser.add_argument('--port', type=int, default=2881)
    args = parser.parse_args()
    out = args.output
    out.mkdir(parents=True, exist_ok=False)
    repo = Path(__file__).resolve().parents[6]
    suite = Path(__file__).resolve().parents[1]
    binary = repo / 'build_release/src/observer/seekdb'
    client = repo / 'deps/3rd/u01/obclient/bin/obclient'
    common = [str(client), '--no-defaults','-h127.0.0.1','-P'+str(args.port),'-uroot',
              '-N','-B','--raw','--default-character-set=utf8mb4','-A']
    db = 'remaining_ai_check_' + uuid.uuid4().hex[:8]
    state = {'fault':None,'fault_requests':0}
    events, checks, transcript = [], [], []

    class Handler(BaseHTTPRequestHandler):
        def log_message(self,*_):
            pass

        def do_POST(self):
            body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
            fault = state['fault']
            event = {'path':self.path,'body':body,'fault':fault,
                     'authorization':self.headers.get('Authorization'),
                     'content_type':self.headers.get('Content-Type')}
            events.append(event)
            status = 200
            if fault == 'fail-after-first-batch':
                state['fault_requests'] += 1
                if state['fault_requests'] > 1:
                    status = 400
            if self.path.endswith('/api/generate'):
                payload = {'response':'ollama:'+body.get('prompt',''),'done':True}
                if body.get('stream') is not False:
                    status,payload = 400,{'error':'stream must be false'}
                elif fault == 'empty':
                    payload['response'] = ''
                elif fault == 'wrong-type':
                    payload['response'] = []
                elif fault == 'missing':
                    payload = {'done':True}
            elif self.path.endswith('/embeddings') or self.path.endswith('/api/embed'):
                texts = body['input']
                if isinstance(texts,str):
                    texts = [texts]
                dim = min(body.get('dimensions',768),4096)
                vectors = [[seed(text)]+[0.25]*(dim-1) for text in texts]
                data = [{'index':i,'embedding':v} for i,v in enumerate(vectors)]
                if fault == 'duplicate-index' and len(data)>1:
                    data[-1]['index'] = 0
                elif fault == 'missing-item':
                    data = data[:-1]
                    vectors = vectors[:-1]
                elif fault == 'wrong-last-dimension':
                    data[-1]['embedding'] = vectors[-1] = [1.0]*(dim+1)
                elif fault == 'bad-last-element':
                    data[-1]['embedding'] = vectors[-1] = ['invalid']*dim
                elif fault == 'bad-index':
                    data[-1]['index'] = len(data)
                payload = {'embeddings':vectors} if self.path.endswith('/api/embed') else {'data':list(reversed(data))}
                if fault == 'wrong-type':
                    payload = {'embeddings':{}}
                elif fault == 'empty':
                    payload = {'embeddings':[]}
            elif self.path.endswith('/rerank'):
                docs,query = body['documents'],body['query']
                data = [{'index':i,'relevance_score':1 if query=='equal' else float(text.count(query)),
                         'document':{'text':text}} for i,text in enumerate(docs)]
                if fault == 'duplicate-index' and len(data)>1:
                    data[-1]['index'] = 0
                elif fault == 'missing-item':
                    data = data[:-1]
                elif fault == 'bad-index':
                    data[-1]['index'] = len(data)
                elif fault == 'negative-index':
                    data[-1]['index'] = -1
                elif fault == 'string-index':
                    data[-1]['index'] = '0'
                elif fault == 'bad-score':
                    data[-1]['relevance_score'] = '0.9'
                elif fault == 'null-score':
                    data[-1]['relevance_score'] = None
                elif fault == 'bool-score':
                    data[-1]['relevance_score'] = True
                elif fault == 'null-item':
                    data[-1] = None
                payload = {'results':list(reversed(data))}
                if fault == 'wrong-type':
                    payload['results'] = {}
            else:
                payload = {'choices':[{'message':{'content':'mock:'+body['messages'][-1]['content']}}]}
            if fault == 'root-array':
                payload = []
            if fault == 'http-400':
                status = 400
            raw = b'invalid json' if fault=='invalid-json' else json.dumps(payload,ensure_ascii=False).encode()
            self.send_response(status)
            self.send_header('Content-Type','application/json')
            self.send_header('Content-Length',str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)

    server = ThreadingHTTPServer(('127.0.0.1',8000),Handler)
    threading.Thread(target=server.serve_forever,daemon=True).start()

    def quote(value):
        return "'"+value.replace('\\','\\\\').replace("'","''")+"'"

    def sql(statement,database=db):
        r = subprocess.run(common+(['-D'+database] if database else []),
                           input='SET ob_query_timeout=5000000;\n'+statement+';\n',
                           text=True,capture_output=True,timeout=25)
        transcript.append({'sql':statement,'returncode':r.returncode,'stdout':r.stdout,'stderr':r.stderr})
        return r

    def execute(statement):
        r = sql(statement)
        if r.returncode:
            raise RuntimeError(r.stderr)
        return r.stdout.strip()

    def record(name,ok,**detail):
        checks.append({'name':name,'pass':bool(ok),**detail})
        print(('PASS ' if ok else 'FAIL ')+name,flush=True)

    def check(name,statement,expected=None,error=False,decoded=False):
        r=sql(statement)
        actual=r.stdout.strip()
        if decoded and r.returncode==0:
            actual=json.loads(actual)
        ok=r.returncode!=0 if error else r.returncode==0 and actual==expected
        record(name,ok,expected=expected,actual=actual,stderr=r.stderr)
        return actual

    def create(model,kind,provider,path,key='offline-test'):
        execute('CALL DBMS_AI_SERVICE.CREATE_AI_MODEL('+quote(model)+','+
                quote(json.dumps({'type':kind,'model_name':'offline-'+model}))+')')
        params={'ai_model_name':model,'provider':provider,'url':'http://127.0.0.1:8000'+path}
        if key is not None:
            params['access_key']=key
        execute('CALL DBMS_AI_SERVICE.CREATE_AI_MODEL_ENDPOINT('+quote(model+'_ep')+','+quote(json.dumps(params))+')')

    def run_ollama():
        create('ra_ollama','completion','oLlAmA','/api/generate','')
        check('ollama_complete',"SELECT JSON_QUOTE(AI_COMPLETE('ra_ollama','hello'))",'ollama:hello',decoded=True)
        check('ollama_forces_nonstream_config',"SELECT JSON_QUOTE(AI_COMPLETE('ra_ollama','hello','{\"stream\":true}'))",'ollama:hello',decoded=True)
        record('ollama_request_nonstream_json_no_auth',events[-1]['body'].get('stream') is False and
               events[-1]['content_type']=='application/json' and events[-1]['authorization'] is None)
        check('ollama_provider_preserved',"SELECT provider FROM oceanbase.DBA_OB_AI_MODEL_ENDPOINTS WHERE endpoint_name='ra_ollama_ep'",'oLlAmA')
        execute("CALL DBMS_AI_SERVICE.ALTER_AI_MODEL_ENDPOINT('ra_ollama_ep','{\"provider\":\"Ollama\"}')")
        check('ollama_alter_provider',"SELECT provider FROM oceanbase.DBA_OB_AI_MODEL_ENDPOINTS WHERE endpoint_name='ra_ollama_ep'",'Ollama')
        check('non_ollama_still_requires_key',"CALL DBMS_AI_SERVICE.ALTER_AI_MODEL_ENDPOINT('ra_ollama_ep','{\"provider\":\"openai\"}')",error=True)
        check('failed_alter_is_atomic',"SELECT provider FROM oceanbase.DBA_OB_AI_MODEL_ENDPOINTS WHERE endpoint_name='ra_ollama_ep'",'Ollama')
        create('ra_ollama_embed','dense_embedding','OLLAMA','/api/embed',None)
        check('ollama_no_key_embed',"SELECT JSON_LENGTH(AI_EMBED('ra_ollama_embed','hello',3))",'3')
        record('ollama_native_embed_protocol','messages' not in events[-1]['body'] and events[-1]['body']['dimensions']==3)
        execute("CALL DBMS_AI_SERVICE.ALTER_AI_MODEL_ENDPOINT('ra_ollama_ep','{\"provider\":\"openai\",\"access_key\":\"offline-test\",\"url\":\"http://127.0.0.1:8000/v1/chat/completions\"}')")
        check('switch_to_openai_with_key',"SELECT JSON_QUOTE(AI_COMPLETE('ra_ollama','hello'))",'mock:hello',decoded=True)
        execute("CALL DBMS_AI_SERVICE.ALTER_AI_MODEL_ENDPOINT('ra_ollama_ep','{\"provider\":\"ollama\",\"access_key\":\"\",\"url\":\"http://127.0.0.1:8000/api/generate\"}')")
        for fault in ['empty','wrong-type','missing','invalid-json','root-array','http-400']:
            state['fault']=fault
            check('ollama_complete_reject_'+fault,"SELECT AI_COMPLETE('ra_ollama','bad')",error=True)
        for fault in ['empty','wrong-type','wrong-last-dimension','bad-last-element','missing-item','invalid-json']:
            state['fault']=fault
            check('ollama_embed_reject_'+fault,"SELECT AI_EMBED('ra_ollama_embed','bad',3)",error=True)
        state['fault']=None

    def rerank(query,docs,key=None,explicit_null=False):
        suffix=','+('NULL' if key is None else quote(key)) if key is not None or explicit_null else ''
        return 'SELECT AI_RERANK(\'ra_rerank\','+quote(query)+','+quote(json.dumps(docs,ensure_ascii=False))+suffix+')'

    def run_rerank():
        create('ra_rerank','rerank','siliconflow','/v1/rerank')
        value=check('rerank_null_key',rerank('apple',['apple','banana'],explicit_null=True),
                    [{'index':0,'relevance_score':1.0,'document':{'text':'apple'}},
                     {'index':1,'relevance_score':0.0,'document':{'text':'banana'}}],decoded=True)
        record('rerank_null_key_count',isinstance(value,list) and len(value)==2)
        docs=['term '*(i+1) for i in range(45)]
        before=len(events)
        r=sql(rerank('term',docs))
        value=json.loads(r.stdout) if r.returncode==0 else []
        record('rerank_crossbatch_global_order',[v.get('index') for v in value]==list(reversed(range(45))),stderr=r.stderr)
        requests=events[before:]
        record('rerank_bounded_batches',len(requests)>=3 and max(len(e['body']['documents']) for e in requests)<=20)
        objects=[{'id':'id-'+str(i),'body':text,'meta':{'n':i}} for i,text in enumerate(docs)]
        before=len(events)
        r=sql(rerank('term',objects,'body'))
        value=json.loads(r.stdout) if r.returncode==0 else []
        record('rerank_objects_keep_identity',[v.get('id') for v in value]==['id-'+str(i) for i in reversed(range(45))],stderr=r.stderr)
        record('rerank_objects_preserve_fields',len(value)==45 and all(v.get('meta')=={'n':44-i} and v.get('_model_score')==45-i for i,v in enumerate(value)))
        record('rerank_objects_also_batched',len(events[before:])>=3 and max(len(e['body']['documents']) for e in events[before:])<=20)
        r=sql(rerank('equal',objects,'body'))
        value=json.loads(r.stdout) if r.returncode==0 else []
        record('rerank_equal_score_original_order',[v.get('id') for v in value]==['id-'+str(i) for i in range(45)],stderr=r.stderr)
        r=sql(rerank('equal',['same']*43))
        value=json.loads(r.stdout) if r.returncode==0 else []
        record('rerank_duplicate_text_identity',[v.get('index') for v in value]==list(range(43)),stderr=r.stderr)
        for docs,key in [([],None),([1],None),([{'body':None}],'body'),([{'other':'x'}],'body'),(['x',{'body':'x'}],None)]:
            before=len(events)
            check('rerank_invalid_input_'+str(len(checks)),rerank('x',docs,key),error=True)
            record('invalid_rerank_input_no_http_'+str(len(checks)),len(events)==before)
        if args.scope!='baseline':
            for fault in ['duplicate-index','missing-item','bad-index','negative-index','string-index','bad-score',
                          'null-score','bool-score','null-item','wrong-type','invalid-json','root-array','http-400']:
                state['fault']=fault
                check('rerank_reject_'+fault,rerank('x',['x','xx']),error=True)
        state['fault']=None

    def run_batch():
        create('ra_embed','dense_embedding','openai','/v1/embeddings')
        execute('CREATE TABLE batch_rows(id INT PRIMARY KEY,content TEXT,dim INT)')
        values=','.join('('+str(i)+','+('NULL' if i%7==0 else quote('row:'+str(i)))+','+str(3+i%2)+')' for i in range(1,146))
        execute('INSERT INTO batch_rows VALUES'+values)
        def query(name,tail='',dimension='3',expected_ids=None):
            ids=expected_ids if expected_ids is not None else list(range(1,146))
            before=len(events)
            r=sql("SELECT id,AI_EMBED('ra_embed',content,"+dimension+") FROM batch_rows "+tail)
            rows=[line.split('\t',1) for line in r.stdout.strip().splitlines()] if r.returncode==0 else []
            ok=len(rows)==len(ids)
            if ok:
                for (actual,raw),i in zip(rows,ids):
                    dim=3+i%2 if dimension=='dim' else int(dimension)
                    ok=ok and int(actual)==i
                    if i%7==0:
                        ok=ok and raw=='NULL'
                    else:
                        vector=json.loads(raw)
                        ok=ok and len(vector)==dim and abs(vector[0]-seed('row:'+str(i)))<1e-12
            record(name,ok,stderr=r.stderr)
            req=events[before:]
            texts=[v for e in req for v in e['body']['input']]
            expected=['row:'+str(i) for i in ids if i%7!=0]
            record(name+'_request_mapping',sorted(texts)==sorted(expected))
            record(name+'_requests_actually_coalesced',not expected or any(len(e['body']['input'])>1 for e in req),sizes=[len(e['body']['input']) for e in req])
        query('batch_reversed_responses','ORDER BY id')
        query('batch_varying_dimensions','ORDER BY id',dimension='dim')
        query('batch_filter','WHERE id%3=0 ORDER BY id',expected_ids=list(range(3,146,3)))
        query('batch_limit','ORDER BY id LIMIT 8',expected_ids=list(range(1,9)))
        before=len(events)
        check('batch_all_null',"SELECT AI_EMBED('ra_embed',content,3) FROM batch_rows WHERE id%7=0",'\n'.join(['NULL']*20))
        record('all_null_batch_no_http',len(events)==before)
        execute('CREATE TABLE batch_bad(id INT PRIMARY KEY,content TEXT,dim INT)')
        execute("INSERT INTO batch_bad VALUES(1,'valid',3),(2,'invalid',0)")
        before=len(events)
        check('batch_invalid_dimension',"SELECT AI_EMBED('ra_embed',content,dim) FROM batch_bad ORDER BY id",error=True)
        record('batch_validate_before_http',len(events)==before)
        before=len(events)
        r=sql("SELECT id,CASE WHEN id%2=0 THEN AI_EMBED('ra_embed',content,3) ELSE NULL END FROM batch_rows WHERE id<=12 ORDER BY id")
        rows=[line.split('\t',1) for line in r.stdout.strip().splitlines()] if r.returncode==0 else []
        ok=len(rows)==12
        if ok:
            for (actual,raw),i in zip(rows,range(1,13)):
                ok=ok and int(actual)==i and (raw=='NULL' if i%2 else abs(json.loads(raw)[0]-seed('row:'+str(i)))<1e-12)
        record('batch_case_skip_results',ok,stderr=r.stderr)
        texts=[v for e in events[before:] for v in e['body']['input']]
        record('batch_case_skip_no_requests_for_skipped_rows',sorted(texts)==sorted('row:'+str(i) for i in range(2,13,2)))
        create('ra_embed_other','dense_embedding','openai','/v1/embeddings')
        execute('CREATE TABLE mixed_models(id INT PRIMARY KEY,model VARCHAR(40),content TEXT,dim INT)')
        execute("INSERT INTO mixed_models VALUES(1,'ra_embed','same',3),(2,'ra_embed_other','other',4),(3,'ra_embed','same',3)")
        before=len(events)
        r=sql('SELECT id,AI_EMBED(model,content,dim) FROM mixed_models ORDER BY id')
        rows=[line.split('\t',1) for line in r.stdout.strip().splitlines()] if r.returncode==0 else []
        record('batch_mixed_models_rows',len(rows)==3 and all(int(row[0])==i and len(json.loads(row[1]))==dim and abs(json.loads(row[1])[0]-seed(text))<1e-12 for row,i,dim,text in zip(rows,[1,2,3],[3,4,3],['same','other','same'])),stderr=r.stderr)
        requests=events[before:]
        record('batch_models_kept_separate',len(requests)==2 and {e['body']['model'] for e in requests}=={'offline-ra_embed','offline-ra_embed_other'} and sorted(len(e['body']['input']) for e in requests)==[1,2])
        if args.scope!='baseline':
            state['fault']='fail-after-first-batch'
            state['fault_requests']=0
            before=len(events)
            r=sql("SELECT id,AI_EMBED('ra_embed',content,3) FROM batch_rows ORDER BY id")
            record('batch_later_request_failure',r.returncode!=0 and len(events[before:])>=2 and not r.stdout.strip(),stderr=r.stderr)
            state['fault']=None
        if args.scope!='baseline':
            for fault in ['duplicate-index','missing-item','bad-index','wrong-last-dimension','bad-last-element','invalid-json','root-array','http-400']:
                state['fault']=fault
                check('batch_reject_'+fault,"SELECT AI_EMBED('ra_embed',content,3) FROM batch_rows WHERE id<7 ORDER BY id",error=True)
        state['fault']=None

    def official():
        for case in ['ai_prompt','ai_function_enhancement']:
            test=suite/'t'/str(case+'.test')
            expected=suite/'r/mysql'/str(case+'.result')
            r=subprocess.run([str(client.with_name('mysqltest')),'--no-defaults','-h127.0.0.1','-P'+str(args.port),'-uroot','-D'+db,
                              '--default-character-set=utf8mb4','--test-file='+str(test),'--result-file='+str(expected),
                              '--logdir='+str(out),'--tmpdir='+str(out)],capture_output=True,text=True,timeout=90)
            (out/(case+'.log')).write_text(r.stdout+r.stderr)
            record(case+'_official_full',r.returncode==0,exit_code=r.returncode,
                   test_sha256=hashlib.sha256(test.read_bytes()).hexdigest(),expected_sha256=hashlib.sha256(expected.read_bytes()).hexdigest())
    try:
        r=sql('CREATE DATABASE '+db,database=None)
        if r.returncode:
            raise RuntimeError(r.stderr)
        for name,func in [('ollama',run_ollama),('rerank',run_rerank),('batch',run_batch)]:
            if args.scope in ['all','baseline',name]:
                try:
                    func()
                except Exception as e:
                    record(name+'_runner',False,error=str(e))
                finally:
                    state['fault']=None
        if args.scope=='all':
            official()
        check('database_alive_after_errors','SELECT 1','1')
    finally:
        for model in ['ra_ollama','ra_ollama_embed','ra_rerank','ra_embed','ra_embed_other','enhance_complete','enhance_embed','enhance_rerank','enhance_ollama_complete','enhance_ollama_embed']:
            sql('CALL DBMS_AI_SERVICE.DROP_AI_MODEL('+quote(model)+')')
            sql('CALL DBMS_AI_SERVICE.DROP_AI_MODEL_ENDPOINT('+quote(model+'_ep')+')')
        sql('DROP DATABASE IF EXISTS '+db,database=None)
        server.shutdown()
        report={'checks':checks,'passed':sum(c['pass'] for c in checks),'total':len(checks),'platform_score':None,
                'scope':args.scope,'binary_version':subprocess.run([str(binary),'--version'],stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True).stdout,
                'source_commit':subprocess.check_output(['git','-C',str(repo),'rev-parse','HEAD'],text=True).strip(),
                'source_sha256':{str(p.relative_to(repo)):hashlib.sha256(p.read_bytes()).hexdigest() for p in [*(repo/'src/sql/engine/expr/ob_expr_ai').glob('*.cpp'),*(repo/'src/sql/engine/expr/ob_expr_ai').glob('*.h'),repo/'src/share/ai_service/ob_ai_service_struct.cpp',repo/'src/observer/ai_service/ob_ai_service_proxy.cpp']}}
        (out/'summary.json').write_text(json.dumps(report,ensure_ascii=False,indent=2))
        (out/'http-events.json').write_text(json.dumps(events,ensure_ascii=False,indent=2))
        (out/'sql-transcript.json').write_text(json.dumps(transcript,ensure_ascii=False,indent=2))
    return 0 if checks and all(c['pass'] for c in checks) else 1


if __name__=='__main__':
    raise SystemExit(main())
