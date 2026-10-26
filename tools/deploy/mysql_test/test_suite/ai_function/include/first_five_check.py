#!/usr/bin/env python3
"""Local AI function integration checks with an offline, OpenAI-compatible mock.

Run inside the seekdb development container. This supplements the official
mysqltests; it is not an official contest scorer. It never calls a real model.
"""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--port', type=int, default=2881)
    args = parser.parse_args()
    out = args.output
    out.mkdir(parents=True, exist_ok=True)
    repo = Path(__file__).resolve().parents[6]
    suite = Path(__file__).resolve().parents[1]
    client = repo / 'deps/3rd/u01/obclient/bin/obclient'
    mysqltest = client.with_name('mysqltest')
    state = {'fault': None}
    events, checks, transcript = [], [], []

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_POST(self):
            body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
            events.append({'path': self.path, 'body': body,
                           'authorization': self.headers.get('Authorization'),
                           'fault': state['fault']})
            fault = state['fault']
            if self.path.endswith('/embeddings'):
                values = body['input']
                dim = min(body.get('dimensions', 768), 4096)
                payload = {'data': [{'index': i, 'embedding': [float(i + 1)] * dim}
                                    for i, _ in enumerate(values)]}
                if fault == 'data-object':
                    payload = {'data': {}}
                elif fault == 'data-empty':
                    payload = {'data': []}
                elif fault == 'item-null':
                    payload = {'data': [None]}
                elif fault == 'missing-vector':
                    payload = {'data': [{'index': 0}]}
                elif fault == 'vector-object':
                    payload['data'][0]['embedding'] = {}
                elif fault == 'vector-empty':
                    payload['data'][0]['embedding'] = []
                elif fault == 'vector-string':
                    payload['data'][0]['embedding'] = ['bad'] * dim
                elif fault == 'vector-null':
                    payload['data'][0]['embedding'] = [None] * dim
                elif fault == 'vector-bool':
                    payload['data'][0]['embedding'] = [True] * dim
                elif fault == 'wrong-dimension':
                    payload['data'][0]['embedding'] = [1.0] * (dim + 1)
                elif fault == 'index-negative':
                    payload['data'][0]['index'] = -1
                elif fault == 'index-string':
                    payload['data'][0]['index'] = '0'
                elif fault == 'index-overflow':
                    payload['data'][0]['index'] = 18446744073709551615
                elif fault == 'missing-index':
                    del payload['data'][0]['index']
            else:
                content = 'mock:' + body['messages'][-1]['content']
                if fault == 'content-empty':
                    content = ''
                elif fault == 'content-null':
                    content = None
                elif fault == 'content-number':
                    content = 7
                elif fault == 'content-object':
                    content = {'bad': 'shape'}
                payload = {'choices': [{'message': {'content': content}}]}
                if fault == 'choices-empty':
                    payload = {'choices': []}
                elif fault == 'message-missing':
                    payload = {'choices': [{}]}
                elif fault == 'choices-object':
                    payload = {'choices': {'message': {'content': 'bad'}}}
                elif fault == 'message-array':
                    payload = {'choices': [{'message': [{'content': 'bad'}]}]}
            if fault == 'root-array':
                payload = []
            elif fault == 'root-null':
                payload = None
            elif fault == 'root-string':
                payload = 'bad'
            raw = (b'not-json' if fault == 'invalid-json' else
                   json.dumps(payload, ensure_ascii=False).encode())
            status = 400 if fault == 'http-400' else 200
            self.send_response(status)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)

    server = ThreadingHTTPServer(('127.0.0.1', 8000), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    common = [str(client), '--no-defaults', '-h127.0.0.1', '-P' + str(args.port),
              '-uroot', '-N', '-B', '--raw', '--default-character-set=utf8mb4', '-A']
    db = 'first_five_ai_check'

    def sql(statement, database=db):
        command = common + (['-D' + database] if database else [])
        result = subprocess.run(command, input='SET ob_query_timeout=5000000;\n' + statement + ';\n',
                                text=True, capture_output=True, timeout=25)
        transcript.append({'sql': statement, 'returncode': result.returncode,
                           'stdout': result.stdout, 'stderr': result.stderr})
        return result

    def execute(statement):
        r = sql(statement)
        if r.returncode:
            raise RuntimeError(r.stderr)
        return r.stdout.strip()

    def check(name, statement, expected=None, error=False, decoded=False):
        r = sql(statement)
        value = r.stdout.strip()
        if decoded and r.returncode == 0:
            value = json.loads(value)
        ok = r.returncode != 0 if error else r.returncode == 0 and value == expected
        checks.append({'name': name, 'pass': ok, 'actual': value, 'expected': expected,
                       'stderr': r.stderr, 'error_expected': error})
        print(('PASS ' if ok else 'FAIL ') + name, flush=True)
        return ok

    def assertion(name, ok):
        checks.append({'name': name, 'pass': bool(ok)})
        print(('PASS ' if ok else 'FAIL ') + name, flush=True)

    def quote(value):
        return "'" + value.replace('\\', '\\\\').replace("'", "''") + "'"

    def complete(prompt, config='NULL'):
        return "SELECT JSON_QUOTE(AI_COMPLETE('ff_complete'," + prompt + ',' + config + '))'

    def official(case, selected=False):
        src = suite / 't' / (case + '.test')
        expected = suite / 'r/mysql' / (case + '.result')
        test_text, result_text = src.read_text(), expected.read_text()
        if selected:
            test_text = test_text.split('# 多行在表达式 batch')[0]
            result_text = result_text.split('drop table if exists ai_enhance_batch;')[0]
        test_file, result_file = out / (case + '.test'), out / (case + '.result')
        test_file.write_text(test_text)
        result_file.write_text(result_text)
        r = subprocess.run([str(mysqltest), '--no-defaults', '-h127.0.0.1',
                            '-P' + str(args.port), '-uroot', '-D' + db,
                            '--default-character-set=utf8mb4', '--test-file=' + str(test_file),
                            '--result-file=' + str(result_file), '--logdir=' + str(out),
                            '--tmpdir=' + str(out)], text=True, capture_output=True, timeout=90)
        (out / (case + '.log')).write_text(r.stdout + r.stderr)
        checks.append({'name': case + ('_official_selected_sections' if selected else '_official_full'),
                       'pass': r.returncode == 0, 'exit_code': r.returncode,
                       'source_sha256': hashlib.sha256(src.read_bytes()).hexdigest(),
                       'expected_sha256': hashlib.sha256(expected.read_bytes()).hexdigest(),
                       'selection': 'AI_PROMPT, AI_COMPLETE and single-row AI_EMBED only' if selected else 'full'})
        print(('PASS ' if r.returncode == 0 else 'FAIL ') + checks[-1]['name'], flush=True)

    try:
        r = sql('CREATE DATABASE ' + db, database=None)
        if r.returncode:
            raise RuntimeError(r.stderr)
        official('ai_prompt')
        official('ai_function_enhancement', selected=True)
        execute("CALL DBMS_AI_SERVICE.CREATE_AI_MODEL('ff_complete','{\"type\":\"completion\",\"model_name\":\"mock-completion\"}')")
        execute("CALL DBMS_AI_SERVICE.CREATE_AI_MODEL_ENDPOINT('ff_complete_ep','{\"ai_model_name\":\"ff_complete\",\"url\":\"http://127.0.0.1:8000/v1/chat/completions\",\"provider\":\"openai\",\"access_key\":\"offline-test\"}')")
        execute("CALL DBMS_AI_SERVICE.CREATE_AI_MODEL('ff_embed','{\"type\":\"dense_embedding\",\"model_name\":\"mock-embedding\"}')")
        execute("CALL DBMS_AI_SERVICE.CREATE_AI_MODEL_ENDPOINT('ff_embed_ep','{\"ai_model_name\":\"ff_embed\",\"url\":\"http://127.0.0.1:8000/v1/embeddings\",\"provider\":\"openai\",\"access_key\":\"offline-test\"}')")
        check('prompt_json_preserved', "SELECT AI_PROMPT('{0}/{0}/{1}',JSON_ARRAY(1,true),JSON_OBJECT('k',2))",
              {'template': '{0}/{0}/{1}', 'args': [[1, True], {'k': 2}]}, decoded=True)
        check('complete_null_config', complete("'hello'"), 'mock:hello', decoded=True)
        check('complete_two_args', "SELECT JSON_QUOTE(AI_COMPLETE('ff_complete','two args'))", 'mock:two args', decoded=True)
        check('complete_string_config', complete("'config'", "'{\"temperature\":0.2,\"max_tokens\":16}'"), 'mock:config', decoded=True)
        event = events[-1]['body']
        assertion('config_reaches_http_request', event.get('temperature') == 0.2 and event.get('max_tokens') == 16)
        check('complete_native_json_config', complete("'json config'", "JSON_OBJECT('temperature',0.7,'max_tokens',19)"), 'mock:json config', decoded=True)
        assertion('native_config_reaches_http_request', events[-1]['body'].get('temperature') == 0.7 and events[-1]['body'].get('max_tokens') == 19)
        check('prompt_repeated_large_argument', complete("AI_PROMPT('{0}/{0}/{0}',REPEAT('x',6000))"), 'mock:' + '/'.join(['x' * 6000] * 3), decoded=True)
        check('prompt_json_render', complete("AI_PROMPT('{0}|{1}',JSON_ARRAY(1,true),JSON_OBJECT('k',2))"), 'mock:[1, true]|{"k": 2}', decoded=True)
        check('prompt_nested', complete("AI_PROMPT('outer {0}',AI_PROMPT('inner {0}','value'))"), 'mock:outer inner value', decoded=True)
        check('prompt_inserted_braces_literal', complete("AI_PROMPT('{0}/{1}','{1}','end')"), 'mock:{1}/end', decoded=True)
        special = '你好☃"\\\n\t世界'
        check('prompt_unicode_and_escaping', complete('AI_PROMPT(\'{0}/{0}\',' + quote(special) + ')'), 'mock:' + special + '/' + special, decoded=True)
        check('prompt_invalid_index', complete("AI_PROMPT('{1}','x')"), error=True)
        check('prompt_overflow_index', complete("AI_PROMPT('{18446744073709551616}','x')"), error=True)
        check('prompt_wrapped_index', complete("AI_PROMPT('{184467440737095516160}','x')"), error=True)
        check('complete_config_array', complete("'x'", 'JSON_ARRAY(1)'), error=True)
        check('complete_config_json_null', complete("'x'", "CAST('null' AS JSON)"), error=True)
        execute('CREATE TABLE lob_inputs(t LONGTEXT,a TEXT,p LONGTEXT,c JSON)')
        execute("INSERT INTO lob_inputs VALUES(CONCAT(REPEAT('t',80000),'{0}'),REPEAT('a',60000),REPEAT('p',180000),JSON_OBJECT('max_tokens',23))")
        check('prompt_lob_without_truncation', "SELECT LENGTH(JSON_UNQUOTE(JSON_EXTRACT(AI_PROMPT(t,a),'$.template'))),LENGTH(JSON_UNQUOTE(JSON_EXTRACT(AI_PROMPT(t,a),'$.args[0]'))) FROM lob_inputs", '80003\t60000')
        check('complete_lob_prompt_and_native_config', "SELECT LENGTH(AI_COMPLETE('ff_complete',p,c)) FROM lob_inputs", '180005')
        assertion('lob_request_not_truncated', len(events[-1]['body']['messages'][-1]['content']) == 180000 and events[-1]['body']['max_tokens'] == 23)
        check('complete_lob_template_and_argument', "SELECT LENGTH(AI_COMPLETE('ff_complete',AI_PROMPT(t,a))) FROM lob_inputs", '140005')
        check('embed_default_dimension', "SELECT JSON_LENGTH(AI_EMBED('ff_embed','hello'))", '768')
        check('embed_explicit_dimension', "SELECT JSON_LENGTH(AI_EMBED('ff_embed','hello',3))", '3')
        assertion('embed_dimension_reaches_http_request', events[-1]['body'].get('dimensions') == 3)
        before = len(events)
        check('embed_null_propagation', "SELECT AI_EMBED('ff_embed',NULL)", 'NULL')
        assertion('null_embed_no_http_request', len(events) == before)
        execute('CREATE TABLE embed_rows(id INT PRIMARY KEY,content TEXT)')
        execute("INSERT INTO embed_rows VALUES(1,'first'),(2,NULL),(3,'third')")
        check('embed_multirow_order_and_null', "SELECT id,JSON_LENGTH(AI_EMBED('ff_embed',content,3)) FROM embed_rows ORDER BY id", '1\t3\n2\tNULL\n3\t3')
        for dim in ['0', '-1', 'NULL', '1.5', "'3'", '18446744073709551615']:
            before = len(events)
            check('embed_invalid_dimension_' + dim, "SELECT AI_EMBED('ff_embed','x'," + dim + ')', error=True)
            assertion('invalid_dimension_no_http_' + dim, len(events) == before)
        for fault in ['data-object','data-empty','item-null','missing-vector','vector-object',
                      'vector-empty','vector-string','vector-null','vector-bool','wrong-dimension',
                      'index-negative','index-string','index-overflow','missing-index','invalid-json','http-400',
                      'root-array','root-null','root-string']:
            state['fault'] = fault
            check('embed_reject_' + fault, "SELECT AI_EMBED('ff_embed','bad',3)", error=True)
        for fault in ['content-empty','content-null','content-number','content-object',
                      'choices-empty','choices-object','message-array','message-missing','invalid-json','http-400',
                      'root-array','root-null','root-string']:
            state['fault'] = fault
            check('complete_reject_' + fault, complete("'bad'"), error=True)
        state['fault'] = None
        check('service_alive_after_bad_responses', 'SELECT 1', '1')
        assertion('all_requests_authenticated', all(e['authorization'] and e['authorization'].startswith('Bearer ') for e in events))
    except Exception as error:
        checks.append({'name': 'runner', 'pass': False, 'error': str(error)})
        print('ERROR ' + str(error), flush=True)
    finally:
        state['fault'] = None
        for model in ['ff_complete', 'ff_embed', 'enhance_complete', 'enhance_embed']:
            sql("CALL DBMS_AI_SERVICE.DROP_AI_MODEL('" + model + "')")
            sql("CALL DBMS_AI_SERVICE.DROP_AI_MODEL_ENDPOINT('" + model + "_ep')")
        sql('DROP DATABASE IF EXISTS ' + db, database=None)
        server.shutdown()
        (out / 'summary.json').write_text(json.dumps({'checks': checks, 'passed': sum(c['pass'] for c in checks),
                                                     'total': len(checks), 'official_platform_score': None,
                                                     'binary_version': subprocess.run([str(repo / 'build_release/src/observer/seekdb'),'--version'],stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True).stdout.strip(),
                                                     'source_sha256': {str(p.relative_to(repo)): hashlib.sha256(p.read_bytes()).hexdigest() for p in (repo / 'src/sql/engine/expr/ob_expr_ai').glob('*.cpp')}}, ensure_ascii=False, indent=2))
        (out / 'sql-transcript.json').write_text(json.dumps(transcript, ensure_ascii=False, indent=2))
        (out / 'http-events.json').write_text(json.dumps(events, ensure_ascii=False, indent=2))
    return 0 if checks and all(c['pass'] for c in checks) else 1


if __name__ == '__main__':
    raise SystemExit(main())
