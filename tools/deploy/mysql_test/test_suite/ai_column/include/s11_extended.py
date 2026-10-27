#!/usr/bin/env python3
"""Additional end-to-end AI column cases; execute inside the build container."""
import argparse
from collections import Counter
import json
from pathlib import Path
import subprocess
import time
import urllib.request
import urllib.error

CLIENT='/workspace/seekdb/deps/3rd/u01/obclient/bin/obclient'
DB='s11_extended'

def main():
    p=argparse.ArgumentParser();p.add_argument('--port',type=int,default=28941);p.add_argument('--output',default='/tmp/s11-extended');a=p.parse_args()
    out=Path(a.output);out.mkdir(parents=True,exist_ok=True)
    transcript=[];checks=[]
    def sql(s,expected_error=None,ignore_errors=False):
        r=subprocess.run([CLIENT,'--no-defaults','-h127.0.0.1','-P'+str(a.port),'-uroot','-N','-B','--default-character-set=utf8mb4'],input=s+'\n',text=True,capture_output=True,timeout=45)
        transcript.append({'sql':s,'returncode':r.returncode,'stdout':r.stdout,'stderr':r.stderr})
        (out/'sql.json').write_text(json.dumps(transcript,ensure_ascii=False,indent=2))
        if expected_error is not None:
            assert r.returncode and ('ERROR '+str(expected_error)+' ') in r.stderr,(s,r.stdout,r.stderr)
        elif not ignore_errors:assert r.returncode==0,(s,r.stdout,r.stderr)
        return r.stdout.strip()
    def check(name,query,expected='1',eventual=False):
        deadline=time.monotonic()+(20 if eventual else 0)
        while True:
            value=sql(query)
            if value==expected:break
            if time.monotonic()>=deadline:raise AssertionError((name,value,expected))
            time.sleep(.08)
        checks.append({'name':name,'pass':True})
        (out/'summary.json').write_text(json.dumps({'checks':checks,'passed':len(checks),'platform_score':None},ensure_ascii=False,indent=2))
        print(name,flush=True)
    def model(name,route,embedding=False):
        sql("CALL DBMS_AI_SERVICE.DROP_AI_MODEL_ENDPOINT('"+name+"_ep')",ignore_errors=True)
        sql("CALL DBMS_AI_SERVICE.DROP_AI_MODEL('"+name+"')",ignore_errors=True)
        info={'type':'dense_embedding' if embedding else 'completion','model_name':'edge-model'}
        endpoint={'ai_model_name':name,'url':'http://127.0.0.1:19125/'+route+'/v1/'+('embeddings' if embedding else 'chat/completions'),'access_key':'local-test','provider':'openai','request_model_name':'edge-model'}
        sql("CALL DBMS_AI_SERVICE.CREATE_AI_MODEL('"+name+"','"+json.dumps(info)+"'); CALL DBMS_AI_SERVICE.CREATE_AI_MODEL_ENDPOINT('"+name+"_ep','"+json.dumps(endpoint)+"');")
    def tasks(table):
        return "SELECT COUNT(*)=0 FROM oceanbase.__all_ai_column_task WHERE table_id=(SELECT t.table_id FROM oceanbase.__all_table t JOIN oceanbase.__all_database d ON d.database_id=t.database_id WHERE d.database_name='"+DB+"' AND t.table_name='"+table+"')"
    models=[]
    try:
        sql('DROP DATABASE IF EXISTS '+DB+'; CREATE DATABASE '+DB)
        deadline=time.monotonic()+8
        while True:
            try:
                urllib.request.urlopen('http://127.0.0.1:19125/reset',timeout=2).close();break
            except urllib.error.HTTPError as e:
                if e.code!=409 or time.monotonic()>=deadline:raise
                time.sleep(.1)
        for route in ['ok','slow','fail','429-once','drop-once','bad-json','bad-integer','overflow','oversized','bad-number','float-overflow','tiny-overflow']:
            name='s11_edge_'+route.replace('-','_');model(name,route);models.append(name)
        model('s11_edge_bad_vector','bad-vector',True);models.append('s11_edge_bad_vector')
        sql(f'''CREATE TABLE {DB}.mixed(id BIGINT PRIMARY KEY, content TEXT,
          good JSON AI COLUMN(AI_COMPLETE('s11_edge_ok',content)) WITH(max_retries=0),
          bad VARCHAR(200) AI COLUMN(AI_COMPLETE('s11_edge_fail',content)) WITH(max_retries=1));
          INSERT INTO {DB}.mixed(id,content) VALUES(1,'mixed-group');''')
        deadline=time.monotonic()+15
        partial=False
        while True:
            state=sql(f"SELECT good IS NOT NULL,(SELECT COUNT(*) FROM oceanbase.__all_ai_column_task task JOIN oceanbase.__all_table t ON t.table_id=task.table_id JOIN oceanbase.__all_database d ON d.database_id=t.database_id WHERE d.database_name='{DB}' AND t.table_name='mixed') FROM {DB}.mixed WHERE id=1")
            if state=='1\t0':break
            if state.startswith('1\t'):partial=True
            assert time.monotonic()<deadline,state
            time.sleep(.06)
        assert not partial
        check('mixed_success_failure_publish_together',f'SELECT good IS NOT NULL AND bad IS NULL FROM {DB}.mixed WHERE id=1')
        check('mixed_terminal_jobs_removed',tasks('mixed'),eventual=True)
        for route in ['429_once','drop_once']:
            sql(f"CREATE TABLE {DB}.{route}(id BIGINT PRIMARY KEY,content VARCHAR(100),result VARCHAR(200) AI COLUMN(AI_COMPLETE('s11_edge_{route}',content)) WITH(max_retries=1)); INSERT INTO {DB}.{route}(id,content) VALUES(1,'{route}');")
            check(route+'_recovers',f"SELECT result='echo:{route}' FROM {DB}.{route} WHERE id=1",eventual=True)
            check(route+'_jobs_removed',tasks(route),eventual=True)
        definitions=[('bad_json','JSON'),('bad_integer','BIGINT'),('overflow','BIGINT'),('oversized','VARCHAR(10)'),('bad_vector','VECTOR(4)'),('bad_number','DECIMAL(10,2)'),('float_overflow','FLOAT'),('tiny_overflow','TINYINT')]
        for route,typ in definitions:
            function='AI_EMBED' if route=='bad_vector' else 'AI_COMPLETE'
            sql(f"CREATE TABLE {DB}.{route}(id BIGINT PRIMARY KEY,content VARCHAR(100),result {typ} AI COLUMN({function}('s11_edge_{route}',content)) WITH(max_retries=0)); INSERT INTO {DB}.{route}(id,content) VALUES(1,'{route}');")
            check(route+'_jobs_removed',tasks(route),eventual=True)
            check(route+'_fails_cleanly',f'SELECT result IS NULL FROM {DB}.{route} WHERE id=1')
            sql(f'SET SESSION ai_column_strict_read=ON; SELECT result FROM {DB}.{route}',11120)
        sql(f"CREATE TABLE {DB}.existing(id BIGINT PRIMARY KEY,content VARCHAR(100)); INSERT INTO {DB}.existing VALUES(1,'existing-one'),(2,'existing-two'); ALTER TABLE {DB}.existing ADD result JSON AI COLUMN(AI_COMPLETE('s11_edge_ok',content)) WITH(max_retries=0)")
        check('alter_add_backfills_existing_rows',f'SELECT COUNT(*)=2 FROM {DB}.existing WHERE result IS NOT NULL',eventual=True)
        sql(f"ALTER TABLE {DB}.existing MODIFY result JSON AI COLUMN(AI_COMPLETE('s11_edge_ok',CONCAT('changed:',content))) WITH(max_retries=0)")
        check('modify_recomputes_existing_rows',f"SELECT COUNT(*)=2 FROM {DB}.existing WHERE JSON_UNQUOTE(JSON_EXTRACT(result,'$.source'))=CONCAT('changed:',content)",eventual=True)
        check('modify_keeps_three_hidden_columns',"SELECT COUNT(*)=3 FROM oceanbase.__all_column c JOIN oceanbase.__all_table t ON t.table_id=c.table_id JOIN oceanbase.__all_database d ON d.database_id=t.database_id WHERE d.database_name='s11_extended' AND t.table_name='existing' AND c.is_hidden=1")
        sql(f'CREATE TABLE {DB}.copied LIKE {DB}.existing; INSERT INTO {DB}.copied(id,content) VALUES(3,\'copy-row\')')
        check('create_table_like_preserves_ai_definition',f"SELECT JSON_UNQUOTE(JSON_EXTRACT(result,'$.source'))='changed:copy-row' FROM {DB}.copied WHERE id=3",eventual=True)
        sql(f"CREATE TABLE {DB}.late(id BIGINT PRIMARY KEY,content VARCHAR(100),result VARCHAR(200) AI COLUMN(AI_COMPLETE('s11_edge_slow',content)) WITH(max_retries=0)); INSERT INTO {DB}.late(id,content) VALUES(7,'deleted-old')")
        time.sleep(.35)
        sql(f"DELETE FROM {DB}.late WHERE id=7; INSERT INTO {DB}.late(id,content) VALUES(7,'reinsert-new')")
        check('delete_reinsert_rejects_old_response',f"SELECT result='echo:reinsert-new' FROM {DB}.late WHERE id=7",eventual=True)
        time.sleep(1.6)
        check('old_response_cannot_overwrite_reinsert',f"SELECT result='echo:reinsert-new' FROM {DB}.late WHERE id=7")
        sql(f"CREATE TABLE {DB}.plain(id BIGINT PRIMARY KEY, content VARCHAR(100), result VARCHAR(200) AI COLUMN(AI_COMPLETE('s11_edge_ok',content)) WITH(max_retries=0)); INSERT INTO {DB}.plain VALUES(1,'implicit-column-list')")
        check('insert_without_column_list',f"SELECT result='echo:implicit-column-list' FROM {DB}.plain WHERE id=1",eventual=True)
        sql(f"CREATE TABLE {DB}.strict(id BIGINT PRIMARY KEY,content VARCHAR(100),result VARCHAR(200) AI COLUMN(AI_COMPLETE('s11_edge_fail',content)) WITH(max_retries=0)); INSERT INTO {DB}.strict(id,content) VALUES(1,'strict-error')")
        check('strict_fixture_no_jobs',tasks('strict'),eventual=True)
        for query in [f'SELECT result FROM {DB}.strict WHERE 1=0',f'SELECT 1 WHERE EXISTS(SELECT result FROM {DB}.strict WHERE 1=0)']:
            sql('SET SESSION ai_column_strict_read=ON; '+query,11120)
            checks.append({'name':'strict_optimized_query_'+str(len(checks)),'pass':True})
        for name,definition,error in [
            ('missing_dependency',"result VARCHAR(100) AI COLUMN(AI_COMPLETE('s11_edge_ok',missing))",1054),
            ('self_dependency',"result VARCHAR(100) AI COLUMN(AI_COMPLETE('s11_edge_ok',result))",1235),
            ('invalid_function',"result VARCHAR(100) AI COLUMN(CONCAT('x',content))",1235),
            ('nondeterministic',"result VARCHAR(100) AI COLUMN(AI_COMPLETE('s11_edge_ok',RAND()))",1235),
            ('not_null',"result VARCHAR(100) NOT NULL AI COLUMN(AI_COMPLETE('s11_edge_ok',content))",1235),
            ('invalid_retries',"result VARCHAR(100) AI COLUMN(AI_COMPLETE('s11_edge_ok',content)) WITH(max_retries=-1)",1210)]:
            sql(f'CREATE TABLE {DB}.{name}(id BIGINT PRIMARY KEY,content VARCHAR(100),{definition})',error)
            checks.append({'name':name+'_rejected','pass':True})
        sql(f'ALTER TABLE {DB}.existing DROP COLUMN content',1235)
        checks.append({'name':'drop_dependency_rejected','pass':True})
        sql(f'ALTER TABLE {DB}.copied DROP COLUMN result')
        check('drop_ai_removes_hidden_columns',"SELECT COUNT(*)=0 FROM oceanbase.__all_column c JOIN oceanbase.__all_table t ON t.table_id=c.table_id JOIN oceanbase.__all_database d ON d.database_id=t.database_id WHERE d.database_name='s11_extended' AND t.table_name='copied' AND c.is_hidden=1")
        check('drop_ai_removes_metadata',"SELECT COUNT(*)=0 FROM oceanbase.__all_ai_column a JOIN oceanbase.__all_table t ON t.table_id=a.table_id JOIN oceanbase.__all_database d ON d.database_id=t.database_id WHERE d.database_name='s11_extended' AND t.table_name='copied'")
        content="中文 'quoted' \\ slashes\nsecond line"
        literal="CONVERT(X'"+content.encode().hex()+"' USING utf8mb4)"
        sql(f"CREATE TABLE {DB}.lob(id BIGINT PRIMARY KEY,content LONGTEXT,result JSON AI COLUMN(AI_COMPLETE('s11_edge_ok',CONCAT('prefix:',content))) WITH(max_retries=0)); INSERT INTO {DB}.lob(id,content) VALUES(1,{literal})")
        check('text_input_quotes_unicode_newline',f"SELECT JSON_UNQUOTE(JSON_EXTRACT(result,'$.source'))=CONCAT('prefix:',content) FROM {DB}.lob WHERE id=1",eventual=True)
        events=[json.loads(x) for x in Path('/tmp/s11-fault-events.jsonl').read_text().splitlines()]
        counts=Counter((e['path'],e['input']) for e in events if e['phase']=='arrived')
        for route,content in [('429-once','429_once'),('drop-once','drop_once'),('fail','mixed-group')]:
            assert counts[('/'+route+'/v1/chat/completions',content)]==2,counts
            checks.append({'name':route+'_exactly_two_requests','pass':True})
        (out/'http-events.json').write_text(json.dumps(events,ensure_ascii=False,indent=2))
        (out/'summary.json').write_text(json.dumps({'checks':checks,'passed':len(checks),'peak_http_concurrency':max(e.get('peak',0) for e in events),'platform_score':None},ensure_ascii=False,indent=2))
    except Exception as e:
        (out/'failure.txt').write_text(repr(e));raise
    finally:
        (out/'sql.json').write_text(json.dumps(transcript,ensure_ascii=False,indent=2))

if __name__=='__main__':main()
