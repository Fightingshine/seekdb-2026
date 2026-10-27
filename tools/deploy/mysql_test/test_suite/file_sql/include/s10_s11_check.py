#!/usr/bin/env python3
"""Check File SQL and asynchronous AI columns together in a disposable instance."""
import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import subprocess
import tempfile
import threading
import time
import uuid


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--port', type=int, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    repo = Path(__file__).resolve().parents[6]
    client = repo / 'deps/3rd/u01/obclient/bin/obclient'
    args.output.mkdir(parents=True, exist_ok=False)
    root = Path(tempfile.mkdtemp(prefix='seekdb-s10-s11-'))
    db = 'cross_' + uuid.uuid4().hex[:10]
    model = db + '_model'
    checks, transcript, events = [], [], []
    event_lock = threading.Lock()
    report = {'checks': checks, 'database': db, 'fixture_directory': str(root),
              'platform_score': None}

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *unused):
            pass

        def do_POST(self):
            body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
            value = next(m['content'] for m in body['messages'] if m['role'] == 'user')
            with event_lock:
                events.append(value)
            payload = json.dumps({'choices': [{'message': {'role': 'assistant',
                                  'content': 'echo:' + value}}]}).encode()
            self.send_response(200)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)

    server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()

    def save():
        report['passed'] = sum(c['pass'] for c in checks)
        report['total'] = len(checks)
        (args.output / 'summary.json').write_text(json.dumps(report, ensure_ascii=False, indent=2))
        (args.output / 'sql.json').write_text(json.dumps(transcript, ensure_ascii=False, indent=2))
        (args.output / 'http-events.json').write_text(json.dumps(events, ensure_ascii=False, indent=2))

    def sql(statement, *, error=None, prefix=True):
        setup = 'SET SESSION enable_file_sql=ON; SET SESSION ai_column_strict_read=OFF; ' if prefix else ''
        r = subprocess.run([str(client), '--no-defaults', '-h127.0.0.1',
                            '-P' + str(args.port), '-uroot', '-N', '-B',
                            '--default-character-set=utf8mb4', '-Doceanbase'],
                           input=setup + statement + ';\n', text=True,
                           capture_output=True, timeout=45)
        transcript.append({'sql': statement, 'returncode': r.returncode,
                           'stdout': r.stdout, 'stderr': r.stderr})
        save()
        if error is None:
            assert r.returncode == 0, (statement, r.stdout, r.stderr)
        else:
            assert r.returncode != 0 and ('ERROR ' + str(error) + ' ') in r.stderr, r.stderr
        return r.stdout.strip()

    def check(name, actual, expected):
        ok = actual == expected
        checks.append({'name': name, 'pass': ok, 'actual': actual, 'expected': expected})
        save()
        assert ok, (name, actual, expected)
        print('PASS ' + name, flush=True)

    def wait(statement, expected):
        deadline = time.monotonic() + 20
        while True:
            actual = sql(statement)
            if actual == expected:
                return actual
            assert time.monotonic() < deadline, (statement, actual, expected)
            time.sleep(.1)

    try:
        for file_on, strict_on in [(0, 0), (1, 0), (0, 1), (1, 1)]:
            actual = sql(f'SET SESSION enable_file_sql={file_on}; '
                         f'SET SESSION ai_column_strict_read={strict_on}; '
                         'SELECT @@enable_file_sql,@@ai_column_strict_read', prefix=False)
            check(f'independent_variables_{file_on}_{strict_on}', actual,
                  f'{file_on}\t{strict_on}')
        sql('CREATE DATABASE ' + db)
        endpoint = {'ai_model_name': model, 'url': f'http://127.0.0.1:{server.server_port}/v1/chat/completions',
                    'access_key': 'local-test', 'provider': 'openai', 'request_model_name': 'cross'}
        sql(f"CALL DBMS_AI_SERVICE.CREATE_AI_MODEL('{model}',"
            "'{\"type\":\"completion\",\"model_name\":\"cross\"}'); "
            f"CALL DBMS_AI_SERVICE.CREATE_AI_MODEL_ENDPOINT('{model}_ep','{json.dumps(endpoint)}')")
        sql(f'CREATE TABLE {db}.docs(id BIGINT PRIMARY KEY,content VARCHAR(100),'
            f"result VARCHAR(200) AI COLUMN(AI_COMPLETE('{model}',content)) WITH(max_retries=0))")
        csv = root / 'input.csv'
        csv.write_text('id,content\n1,first\n2,second\n')
        sql(f"INSERT INTO {db}.docs(id,content) SELECT id,content FROM read_csv('{csv}')")
        query = f'SELECT id,result FROM {db}.docs ORDER BY id'
        check('csv_insert_ai_completion', wait(query, '1\techo:first\n2\techo:second'),
              '1\techo:first\n2\techo:second')
        check('csv_committed_rows_request_count', len(events), 2)
        ndjson = root / 'input.jsonl'
        ndjson.write_text('{"id":3,"content":"third"}\n')
        sql(f"INSERT INTO {db}.docs(id,content) SELECT id,content FROM read_ndjson('{ndjson}')")
        check('jsonl_insert_ai_completion', wait(f'SELECT result FROM {db}.docs WHERE id=3', 'echo:third'), 'echo:third')
        exported = root / 'ready.csv'
        sql('SET SESSION ai_column_strict_read=ON; '
            f"COPY (SELECT id,content,result FROM {db}.docs ORDER BY id) TO '{exported}' (HEADER)")
        check('copy_ready_ai_rows_roundtrip', sql(f"SELECT id,result FROM read_csv('{exported}') ORDER BY id"),
              '1\techo:first\n2\techo:second\n3\techo:third')
        before = len(events)
        rollback_csv = root / 'rollback.csv'
        rollback_csv.write_text('id,content\n10,rolled-back-ten\n11,rolled-back-eleven\n')
        sql(f"START TRANSACTION; INSERT INTO {db}.docs(id,content) SELECT id,content FROM read_csv('{rollback_csv}'); ROLLBACK")
        check('file_insert_rollback_removes_rows', sql(f'SELECT COUNT(*) FROM {db}.docs WHERE id>=10'), '0')
        tasks = ("SELECT COUNT(*) FROM oceanbase.__all_ai_column_task task JOIN oceanbase.__all_table t ON t.table_id=task.table_id "
                 "JOIN oceanbase.__all_database d ON d.database_id=t.database_id "
                 f"WHERE d.database_name='{db}'")
        check('rollback_leaves_no_tasks', sql(tasks), '0')
        time.sleep(.5)
        check('rollback_makes_no_external_calls', len(events), before)
        rejected = root / 'pending.csv'
        sql('SET SESSION ai_column_strict_read=ON; START TRANSACTION; '
            f"INSERT INTO {db}.docs(id,content) VALUES(12,'pending-twelve'); "
            f"COPY (SELECT id,result FROM {db}.docs) TO '{rejected}' (HEADER)", error=11120)
        check('strict_copy_creates_no_partial_file', rejected.exists(), False)
        check('strict_copy_error_rolls_back_disconnected_transaction', sql(f'SELECT COUNT(*) FROM {db}.docs WHERE id=12'), '0')
        check('strict_file_scan_without_ai_reference', sql('SET SESSION ai_column_strict_read=ON; '
              f"SELECT COUNT(*) FROM read_csv('{csv}')"), '2')
        check('strict_failure_makes_no_external_calls', len(events), before)
    except Exception as exc:
        report['runner_error'] = repr(exc)
        raise
    finally:
        sql('DROP DATABASE IF EXISTS ' + db)
        sql(f"CALL DBMS_AI_SERVICE.DROP_AI_MODEL_ENDPOINT('{model}_ep')")
        sql(f"CALL DBMS_AI_SERVICE.DROP_AI_MODEL('{model}')")
        server.shutdown()
        save()


if __name__ == '__main__':
    main()
