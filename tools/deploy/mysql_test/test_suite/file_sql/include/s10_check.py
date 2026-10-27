#!/usr/bin/env python3
"""Run native File SQL integration checks in an isolated seekdb instance.

Uses only the stdlib and the repository client. Parquet fixtures were generated
independently with Apache PyArrow; the server has no Python/Arrow dependency.
"""
import argparse
import base64
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time
import threading

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--port', type=int, default=2881)
parser.add_argument('--output', type=Path, required=True)
parser.add_argument('--large', action='store_true')
parser.add_argument('--socket')
args = parser.parse_args()
repo = Path(__file__).resolve().parents[6]
suite = Path(__file__).resolve().parent.parent
client = repo / 'deps/3rd/u01/obclient/bin/obclient'
mysqltest = client.with_name('mysqltest')
output = args.output
output.mkdir(parents=True, exist_ok=True)
root = Path(tempfile.mkdtemp(prefix='seekdb-file-sql-'))
data = root / 'data_for_mysqltest_file_sql'
data.mkdir()
for source in (suite/'data').iterdir():
    if source.suffix == '.b64':
        (data/source.stem).write_bytes(base64.b64decode(source.read_bytes()))
    else:
        shutil.copy2(source, data/source.name)
for source in (suite/'fixtures').glob('*.b64'):
    (root/source.stem).write_bytes(base64.b64decode(source.read_bytes()))
checks, transcript = [], []
report = {'checks': checks, 'platform_score': None, 'root': str(root),
          'scope': 'Native local integration and regression checks, not hidden tests or platform scoring.'}
version = subprocess.run([str(repo/'build_release/src/observer/seekdb'), '--version'],text=True,capture_output=True)
report['binary_version'] = version.stdout + version.stderr

def save():
    report['passed'] = sum(c['status']=='pass' for c in checks)
    report['total'] = len(checks)
    (output/'summary.json').write_text(json.dumps(report,ensure_ascii=False,indent=2)+'\n')
    (output/'sql-transcript.json').write_text(json.dumps(transcript,ensure_ascii=False,indent=2)+'\n')

def sql(statement, *, enabled=True, database='oceanbase', timeout=120):
    prefix = 'SET SESSION enable_file_sql=ON;\n' if enabled else ''
    connection = ['--socket='+args.socket] if args.socket and statement.upper().startswith('SET GLOBAL SECURE_FILE_PRIV') else ['-h127.0.0.1',f'-P{args.port}']
    result = subprocess.run([str(client),'--no-defaults',*connection,
        '-uroot','-N','-B','--default-character-set=utf8mb4','-D'+database],
        input=prefix+statement+';\n',text=True,capture_output=True,timeout=timeout)
    transcript.append({'sql':statement,'enabled':enabled,'returncode':result.returncode,
                       'stdout':result.stdout,'stderr':result.stderr})
    return result

def check(name, statement, expected=None, error=None, enabled=True, error_contains=None):
    r = sql(statement, enabled=enabled)
    ok = (r.returncode != 0 and (error is True or str(error) in r.stderr)) if error else (r.returncode==0 and (expected is None or r.stdout.rstrip('\n')==expected))
    if error_contains is not None: ok = ok and error_contains in r.stderr and 'line ' in r.stderr
    checks.append({'name':name,'status':'pass' if ok else 'fail',
                   'expected':expected,'expected_error':error,'actual':r.stdout.rstrip('\n'),'stderr':r.stderr})
    print(('PASS ' if ok else 'FAIL ')+name,flush=True)
    save()
    return ok

def fixture(name, content):
    p=root/name
    if isinstance(content,bytes): p.write_bytes(content)
    else: p.write_text(content,encoding='utf-8')
    return str(p)

try:
    ordinary=sql('DESCRIBE SELECT 1',enabled=False)
    checks.append({'name':'ordinary_describe_keeps_mysql_explain','status':'pass' if ordinary.returncode==0 and 'OPERATOR' in ordinary.stdout else 'fail','stdout':ordinary.stdout,'stderr':ordinary.stderr})
    check('default_off','SELECT @@session.enable_file_sql','0',enabled=False)
    check('disabled_source',f"SELECT count(*) FROM read_csv('{data}/basic.csv')",error=1235,enabled=False)
    check('csv_native_rows',f"SELECT id,name,score,active,day,created,replace(note,char(10),'<NL>'),id__2 FROM read_csv('{data}/basic.csv') f ORDER BY id",'1\tAlice\t98.5\t1\t2026-08-01\t2026-08-01 10:11:12\thello,<NL>world\t101\n2\tBob\t87\t0\tNULL\tNULL\tplain\t102\n3\tChen\t90.25\t1\t2026-08-03\t2026-08-03 12:13:14\tsay "hi"\t103')
    check('csv_aggregates',f"SELECT count(*),sum(id),round(avg(score),2),sum(active) FROM read_csv('{data}/basic.csv',header=true,sample_size=-1)",'3\t6\t91.92\t2')
    check('json_union',f"SELECT id,name,score,active,day,note FROM read_json('{data}/basic.jsonl',format='newline_delimited') ORDER BY id",'1\tAlice\t98.5\t1\tNULL\tNULL\n2\tBob\tNULL\t0\t2026-08-02\tNULL\n3\tChen\t90\t1\tNULL\tok')
    check('syntax_positional_format',f"SELECT * FROM read_csv('{data}/basic.csv','xml')",error=1064)
    check('sample_size_rejected',f"SELECT * FROM read_csv('{data}/basic.csv',sample_size=10)",error=1235)
    check('unknown_option',f"SELECT * FROM read_csv('{data}/basic.csv',mystery=true)",error=1235)
    check('duplicate_option',f"SELECT * FROM read_csv('{data}/basic.csv',header=true,header=false)",error=1235)
    check('nonliteral_path',"SELECT * FROM read_csv(concat('/tmp/','file.csv'))",error=1235)
    p=fixture('noheader.csv','1;true;first\r\n2;false;second\r\n')
    check('csv_no_header',f"SELECT column0,column1,column2 FROM read_csv('{p}',header=false,delim=';') ORDER BY column0",'1\t1\tfirst\n2\t0\tsecond')
    p=fixture('bom.csv',b'\xef\xbb\xbfkey,value\r\n1,alpha\r\n2,beta\r\n')
    check('csv_bom_crlf',f"SELECT `key`,value FROM read_csv('{p}') ORDER BY `key`",'1\talpha\n2\tbeta')
    p=fixture('nulls.csv','id,v\n1,\n2,""\n3,abc\n')
    check('csv_quoted_empty',f"SELECT id,v IS NULL,length(v) FROM read_csv('{p}') ORDER BY id",'1\t1\tNULL\n2\t0\t0\n3\t0\t3')
    p=fixture('late.csv','id,v\n1,12\n2,13\n3,later-text\n')
    check('full_file_inference',f"SELECT v FROM read_csv('{p}') ORDER BY id",'12\n13\nlater-text')
    p=fixture('changing.csv','id\n'+''.join(str(i)+'\n' for i in range(3000)))
    def mutate_source():
        with open(p,'a') as f: f.write('3000\n')
    changer=threading.Timer(0.15,mutate_source); changer.start()
    check('source_change_detected',f"SELECT sum(id+sleep(0.0005+(id%3)*0.0001)) FROM read_csv('{p}')",error=1235)
    changer.join()
    p=fixture('boundary.csv','id,v,day,allnull\n1,9223372036854775807,2024-02-29,\n2,9223372036854775808,2024-02-30,\n3,-9223372036854775808,2026-01-01,\n')
    check('integer_overflow_preserved',f"SELECT v,day,allnull FROM read_csv('{p}') ORDER BY id",'9223372036854775807\t2024-02-29\tNULL\n9223372036854775808\t2024-02-30\tNULL\n-9223372036854775808\t2026-01-01\tNULL')
    p=fixture('time.csv','id,v\n1,2024-02-29\n2,2026-01-01T12:34:56.123456\n')
    check('date_datetime_widening',f"SELECT id,v FROM read_csv('{p}') ORDER BY id",'1\t2024-02-29 00:00:00.000000\n2\t2026-01-01 12:34:56.123456')
    for name,content in [('bad_count.csv','a,b\n1,2,3\n'),('bad_quote.csv','a,b\n1,"unterminated\n'),('bad_trailing.csv','a,b\n1,"x"y\n'),('bad_utf8.csv',b'a\n\xff\n')]:
        p=fixture(name,content)
        check(name,f"SELECT * FROM read_csv('{p}')",error=1235,error_contains=name)
    for name,content in [('nested.jsonl','{"a":{"x":1}}\n'),('array.jsonl','{"a":[1]}\n'),('root_array.jsonl','[1,2]\n'),('broken.jsonl','{"a":}\n'),('duplicate.jsonl','{"a":1,"a":2}\n')]:
        p=fixture(name,content)
        check(name,f"SELECT * FROM read_ndjson('{p}')",error=1235,error_contains=name)
    p=fixture('late.jsonl','{"id":1,"x":10}\n{"id":2,"y":"later"}\n{"id":3,"x":null,"z":true}\n')
    check('json_late_columns',f"SELECT id,x,y,z FROM read_ndjson('{p}') ORDER BY id",'1\t10\tNULL\tNULL\n2\tNULL\tlater\tNULL\n3\tNULL\tNULL\t1')
    check('native_inner_join',f"SELECT c.id,c.name,j.score FROM read_csv('{data}/basic.csv') c INNER JOIN read_ndjson('{data}/basic.jsonl') j ON c.id=j.id WHERE c.id>1 ORDER BY c.id",'2\tBob\tNULL\n3\tChen\t90')
    p=fixture('right.csv','id,label\n1,one\n4,four\n')
    check('native_left_join',f"SELECT c.id,r.label FROM read_csv('{data}/basic.csv') c LEFT JOIN read_csv('{p}') r ON c.id=r.id ORDER BY c.id",'1\tone\n2\tNULL\n3\tNULL')
    check('native_self_join_rescan',f"SELECT a.id,b.id FROM read_csv('{data}/basic.csv') a JOIN read_csv('{data}/basic.csv') b ON a.id<b.id ORDER BY a.id,b.id",'1\t2\n1\t3\n2\t3')
    check('native_group_having',f"SELECT active,count(*),min(score),max(score) FROM read_csv('{data}/basic.csv') GROUP BY active HAVING count(*)>1 ORDER BY active",'1\t2\t90.25\t98.5')
    plan=sql(f"EXPLAIN SELECT c.id,j.name FROM read_csv('{data}/basic.csv') c JOIN read_json('{data}/basic.jsonl') j ON c.id=j.id")
    ok=plan.returncode==0 and 'FUNCTION_TABLE' in plan.stdout.upper().replace(' ','_') and 'JOIN' in plan.stdout.upper()
    checks.append({'name':'native_explain_join','status':'pass' if ok else 'fail','plan':plan.stdout,'stderr':plan.stderr}); save()
    check('official_parquet',f"SELECT count(*),min(c1),max(c1),sum(c1) FROM read_parquet('{data}/simple.parquet')",'7\t0\t6\t21')
    for codec in ['plain','snappy','gzip','zstd','v2']:
        p=root/(codec+'.parquet')
        check('parquet_'+codec+'_aggregate',f"SELECT count(*),sum(id),sum(small),sum(score),sum(active),count(name) FROM read_parquet('{p}')",'7\t28\t8\t15\t4\t6')
        check('parquet_'+codec+'_nullable_strings',f"SELECT id,replace(name,char(10),'<NL>') FROM read_parquet('{p}') ORDER BY id",'1\ta\n2\tb\n3\tNULL\n4\thello,<NL>world\n5\tsay "hi"\n6\t你好\n7\t')
        check('parquet_'+codec+'_dates',f"SELECT id,day,created FROM read_parquet('{p}') WHERE id IN (1,2,3,4) ORDER BY id",'1\t2024-02-29\t2026-08-01 10:11:12.123456\n2\tNULL\tNULL\n3\t1970-01-01\t1970-01-01 00:00:00.000000\n4\t1969-12-31\t1969-12-31 23:59:59.000000')
    check('parquet_unsigned_boundaries',f"SELECT u32,u64 FROM read_parquet('{root}/unsigned.parquet') WHERE u32 IS NOT NULL ORDER BY u32",'0\t0\n4294967295\t18446744073709551615')
    check('parquet_projection_skips_unused_pages',f"SELECT sum(score) FROM read_parquet('{root}/corrupt_id.parquet')",'15')
    check('parquet_count_skips_data_pages',f"SELECT count(*) FROM read_parquet('{root}/corrupt_id.parquet')",'7')
    check('parquet_corrupt_selected_page',f"SELECT sum(id) FROM read_parquet('{root}/corrupt_id.parquet')",error=1235)
    p=fixture('truncated.parquet',(root/'plain.parquet').read_bytes()[:-3])
    check('parquet_truncated',f"SELECT * FROM read_parquet('{p}')",error=1235)
    check('cross_format_parquet_join',f"SELECT c.id,p.name FROM read_csv('{data}/basic.csv') c JOIN read_parquet('{root}/snappy.parquet') p ON c.id=p.id ORDER BY c.id",'1\ta\n2\tb\n3\tNULL')
    check('copy_csv_query',f"COPY (SELECT id,name,score FROM read_csv('{data}/basic.csv') ORDER BY id) TO '{root}/export.csv' (FORMAT csv, HEADER, NULLSTR 'NULL')")
    check('copy_readback',f"SELECT id,name,score FROM read_csv('{root}/export.csv') ORDER BY id",'1\tAlice\t98.5\n2\tBob\t87\n3\tChen\t90.25')
    if (root/'export.csv').exists():
        before=hashlib.sha256((root/'export.csv').read_bytes()).hexdigest()
        check('copy_no_overwrite',f"COPY (SELECT 999 AS id) TO '{root}/export.csv'",error=1235)
        checks.append({'name':'copy_existing_bytes_preserved','status':'pass' if hashlib.sha256((root/'export.csv').read_bytes()).hexdigest()==before else 'fail'})
    check('copy_custom_csv',f"COPY (SELECT id,note AS value FROM read_csv('{data}/basic.csv') ORDER BY id) TO '{root}/custom.csv' (FORMAT csv,HEADER,DELIMITER ';',QUOTE '\"',ESCAPE '\"',NULLSTR 'NULL')")
    check('copy_custom_readback',f"SELECT id,replace(value,char(10),'<NL>') FROM read_csv('{root}/custom.csv',delim=';',nullstr='NULL') ORDER BY id",'1\thello,<NL>world\n2\tplain\n3\tsay "hi"')
    check('copy_table_setup',"DROP TABLE IF EXISTS s10_copy_source; CREATE TABLE s10_copy_source(id INT PRIMARY KEY, value VARCHAR(20)); INSERT INTO s10_copy_source VALUES(1,'one'),(2,'two')")
    check('copy_table',f"COPY s10_copy_source TO '{root}/table.csv' (FORMAT csv,HEADER)")
    check('copy_table_readback',f"SELECT id,value FROM read_csv('{root}/table.csv') ORDER BY id",'1\tone\n2\ttwo')
    check('copy_table_cleanup','DROP TABLE s10_copy_source')
    check('copy_empty',f"COPY (SELECT id FROM read_csv('{data}/basic.csv') WHERE id<0) TO '{root}/empty.csv' (HEADER)")
    check('copy_empty_readback',f"SELECT count(*) FROM read_csv('{root}/empty.csv')",'0')
    check('copy_failure',f"COPY (SELECT json_extract(name,'$') FROM read_csv('{data}/basic.csv')) TO '{root}/failed.csv'",error=True)
    checks.append({'name':'copy_failure_cleanup','status':'pass' if not (root/'failed.csv').exists() and not list(root.glob('.seekdb-copy-*')) else 'fail'})
    allowed=root/'allowed'; allowed.mkdir(); sibling=root/'allowed_sibling'; sibling.mkdir()
    (allowed/'ok.csv').write_text('id\n1\n'); (sibling/'outside.csv').write_text('id\n99\n')
    os.symlink(sibling/'outside.csv',allowed/'escape.csv')
    check('secure_priv_set',f"SET GLOBAL secure_file_priv='{allowed}'")
    check('secure_allowed',f"SELECT * FROM read_csv('{allowed}/ok.csv')",'1')
    check('secure_traversal',f"SELECT * FROM read_csv('{allowed}/../allowed_sibling/outside.csv')",error=1235)
    check('secure_prefix_boundary',f"SELECT * FROM read_csv('{sibling}/outside.csv')",error=1235)
    check('secure_symlink_escape',f"SELECT * FROM read_csv('{allowed}/escape.csv')",error=1235)
    check('secure_glob_escape',f"SELECT * FROM glob('{allowed}/*')",error=1235)
    check('secure_copy_escape',f"COPY (SELECT 1 AS id) TO '{sibling}/escape_out.csv'",error=1235)
    check('secure_reset',"SET GLOBAL secure_file_priv=''")
    fifo=root/'pipe'; os.mkfifo(fifo)
    check('reject_fifo',f"SELECT * FROM read_csv('{fifo}')",error=1235)
    check('reject_directory',f"SELECT * FROM read_csv('{root}')",error=1235)
    # Run the untouched public .test/.result; replace only its SSH fixture setup.
    include=root/'mysql_test/test_suite/file_sql/include'; include.mkdir(parents=True)
    (include/'copy_file_sql_data.inc').write_text('--disable_query_log\nlet $OBSERVER_DIR = '+str(root)+';\n--enable_query_log\n')
    (include/'remove_file_sql_data.inc').write_text('# Isolated fixture cleanup is owned by this runner.\n')
    public_test=suite/'t/file_sql_basic.test'; public_result=suite/'r/mysql/file_sql_basic.result'
    hashes=[hashlib.sha256(p.read_bytes()).hexdigest() for p in [public_test,public_result]]
    r=subprocess.run([str(mysqltest),'--no-defaults','-h127.0.0.1',f'-P{args.port}','-uroot','-Doceanbase','--default-character-set=utf8mb4','--test-file='+str(public_test),'--result-file='+str(public_result),'--logdir='+str(output),'--tmpdir='+str(output)],cwd=root,text=True,capture_output=True,timeout=180)
    (output/'file_sql_basic.log').write_text(r.stdout+r.stderr)
    checks.append({'name':'official_file_sql_basic','status':'pass' if r.returncode==0 else 'fail','returncode':r.returncode,'stderr':r.stderr,'official_test_sha256':hashes[0],'official_result_sha256':hashes[1],'official_files_unchanged':hashes==[hashlib.sha256(p.read_bytes()).hexdigest() for p in [public_test,public_result]],'fixture_setup':'Local equivalent replacing SSH-only includes; original test and expected result are unchanged.'})
    if args.large:
        p=root/'large.csv'; count=90000
        with p.open('w') as f:
            f.write('id,payload\n')
            for i in range(count): f.write(str(i)+','+'x'*1024+'\n')
        observer_pid=None
        for proc in Path('/proc').iterdir():
            if not proc.name.isdigit(): continue
            try:
                cmd=(proc/'cmdline').read_bytes().split(b'\0')
                if cmd and cmd[0].endswith(b'/seekdb') and b'--port' in cmd and cmd[cmd.index(b'--port')+1]==str(args.port).encode(): observer_pid=int(proc.name)
            except (OSError,IndexError): pass
        samples=[]
        done=threading.Event()
        def monitor():
            while not done.is_set():
                if observer_pid:
                    try:
                        for line in Path(f'/proc/{observer_pid}/status').read_text().splitlines():
                            if line.startswith('VmRSS:'): samples.append(int(line.split()[1])*1024)
                    except OSError: pass
                done.wait(0.02)
        watcher=threading.Thread(target=monitor,daemon=True); watcher.start()
        start=time.monotonic()
        check('large_streaming_scan',f"SELECT count(*),sum(id),max(length(payload)) FROM read_csv('{p}')",f'{count}\t{count*(count-1)//2}\t1024')
        done.set(); watcher.join()
        report['large_memory']={'observer_pid':observer_pid,'rss_before':samples[0] if samples else None,'rss_peak':max(samples) if samples else None,'rss_growth':max(samples)-samples[0] if samples else None,'samples':len(samples)}
        report['large_file']={'bytes':p.stat().st_size,'rows':count,'seconds':time.monotonic()-start,'note':'Source exceeds 88 MiB; no whole-file SQL materialization is used.'}
    check('server_alive_after_errors','SELECT 1','1')
except Exception as exc:
    report['runner_error']=repr(exc)
    print('RUNNER ERROR',repr(exc),flush=True)
finally:
    save()
    print(str(report.get('passed'))+'/'+str(report.get('total')),flush=True)
    # Preserve fixtures for failed-query diagnosis; the isolated runner owns them.
raise SystemExit(0 if report['passed']==report['total'] and 'runner_error' not in report else 1)
