#!/usr/bin/env python3
"""完整 seekdb SQL GPU 建图/查询/重载的外部 profiler 开发验证。"""
import argparse
from pathlib import Path


def arguments():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--run-dir', type=Path, required=True, help='包含 candidate-full 和 candidate-bridge 的独立测试目录')
    p.add_argument('--base-npy', type=Path, required=True)
    p.add_argument('--queries-npy', type=Path, required=True)
    p.add_argument('--evidence', type=Path, required=True, help='必须是尚不存在的新目录')
    p.add_argument('--rows', type=int, default=10000)
    p.add_argument('--query-count', type=int, default=16)
    p.add_argument('--port', type=int, default=28860)
    p.add_argument('--profiler', default='/opt/rocm/bin/rocprofv3')
    p.add_argument('--expected-nn-iterations', type=int)
    return p.parse_args()


def main(args):
    import csv
    import json
    import os
    import resource
    import signal
    import subprocess
    import time
    import traceback
    import numpy as np
    import pymysql

    root = args.run_dir.resolve()
    binary = root / 'candidate-full/seekdb'
    bridge = root / 'candidate-bridge/libseekdb_cuvs_bridge.so'
    assert binary.is_file() and bridge.is_file()
    evidence = args.evidence.resolve()
    evidence.mkdir(parents=True, exist_ok=False)
    database = evidence / 'database'
    base = np.load(args.base_npy, allow_pickle=False)[:args.rows]
    queries = np.load(args.queries_npy, allow_pickle=False)[:args.query_count]
    assert args.rows >= 256 and base.ndim == queries.ndim == 2
    assert len(base) == args.rows and len(queries) == args.query_count > 0
    assert base.dtype == queries.dtype == np.float32 and base.shape[1] == queries.shape[1]
    assert np.isfinite(base).all() and np.isfinite(queries).all()
    dimension = base.shape[1]
    expected = args.expected_nn_iterations
    if expected is None:
        expected = 3 if dimension > 128 else 5
    state = {'state': 'running', 'scope': 'full_SQL_external_GPU_profiler_not_official_score',
             'n': len(base), 'dim': dimension, 'queries_per_k': len(queries), 'profiles': []}
    status = evidence / 'profile-status.json'
    process = None
    connection = None

    def save():
        temporary = status.with_suffix('.tmp')
        temporary.write_text(json.dumps(state, indent=2), encoding='utf-8')
        os.replace(temporary, status)

    def engine_pids():
        matches = []
        for path in Path('/proc').iterdir():
            if not path.name.isdigit():
                continue
            try:
                command = (path / 'cmdline').read_bytes().split(b'\0')
                if command and command[0] == str(binary).encode() and ('--base-dir=' + str(database)).encode() in command:
                    matches.append(int(path.name))
            except OSError:
                pass
        return matches

    def stop():
        # Only this exact binary AND private database directory. Signal both
        # launcher/backend gracefully; neither unrelated DBs nor Jupyter match.
        for pid in engine_pids():
            try:
                os.kill(pid, signal.SIGTERM)
            except ProcessLookupError:
                pass
        deadline = time.monotonic() + 60
        repeat_at = time.monotonic() + 3
        repeated = False
        while engine_pids() and time.monotonic() < deadline:
            # rocprofv3 may consume the first termination signal while flushing
            # traces. Repeat SIGTERM once for the same verified test processes;
            # do not escalate to SIGKILL or touch another database.
            if not repeated and time.monotonic() >= repeat_at:
                for pid in engine_pids():
                    try:
                        os.kill(pid, signal.SIGTERM)
                    except ProcessLookupError:
                        pass
                repeated = True
            time.sleep(.2)
        if engine_pids():
            raise RuntimeError('测试数据库未按时停止；未清理其数据目录')
        if process:
            process.wait(timeout=60)

    def stack():
        resource.setrlimit(resource.RLIMIT_STACK, (64 * 1024 * 1024, resource.getrlimit(resource.RLIMIT_STACK)[1]))

    def literal(vector):
        return '[' + ','.join(format(float(x), '.9g') for x in vector) + ']'

    try:
        save()
        env = os.environ.copy()
        env['LD_LIBRARY_PATH'] = str(bridge.parent) + ':/opt/hipvs/lib:/opt/rocm/lib:' + env.get('LD_LIBRARY_PATH', '')
        allowed = {1000001 + 17 * i for i in range(len(base))}
        source = evidence / 'items.tsv'
        with source.open('w', encoding='utf-8') as output:
            for i, vector in enumerate(base):
                output.write(str(1000001 + 17 * i) + '\t' + literal(vector) + '\n')
        for phase in ['build', 'reload']:
            state['active'] = phase
            save()
            out = evidence / phase
            out.mkdir()
            command = [args.profiler, '--kernel-trace', '--stats', '--output-format', 'csv',
                       '--output-directory', str(out), '--output-file', 'sql', '--', str(binary),
                       '--base-dir=' + str(database), '--port=' + str(args.port), '--nodaemon',
                       '--parameter', '_memory_budget=12G', '--parameter', 'datafile_size=2G',
                       '--parameter', 'datafile_maxsize=8G', '--parameter', 'log_disk_size=2G', '--log-level', 'INFO']
            with (out / 'profiler.log').open('w') as log:
                process = subprocess.Popen(command, env=env, stdout=log, stderr=subprocess.STDOUT,
                                           start_new_session=True, preexec_fn=stack)
            deadline = time.monotonic() + 240
            while time.monotonic() < deadline:
                if process.poll() is not None:
                    raise RuntimeError('profiler/数据库在 SQL 就绪前退出：' + str(process.returncode))
                try:
                    connection = pymysql.connect(host='127.0.0.1', port=args.port, user='root', autocommit=True,
                                                 local_infile=True, connect_timeout=2, read_timeout=300, write_timeout=300)
                    break
                except pymysql.MySQLError:
                    time.sleep(1)
            if connection is None:
                raise RuntimeError('SQL 就绪等待超时')
            mapped = any(str(bridge) in Path('/proc', str(pid), 'maps').read_text(errors='replace') for pid in engine_pids())
            assert mapped, '数据库未加载对应 bridge'
            with connection.cursor() as cursor:
                cursor.execute('SET SESSION ob_query_timeout=300000000')
                if phase == 'build':
                    cursor.execute('CREATE DATABASE profiled')
                    cursor.execute('USE profiled')
                    cursor.execute('CREATE TABLE items(id BIGINT PRIMARY KEY,v VECTOR(' + str(dimension) + '))')
                    cursor.execute("LOAD DATA LOCAL INFILE %s INTO TABLE items FIELDS TERMINATED BY '\\t' LINES TERMINATED BY '\\n' (id,v)", (str(source),))
                    cursor.execute('CREATE VECTOR INDEX idx_items ON items(v) WITH(distance=l2,type=hnsw,lib=cuvs,m=16,ef_construction=200,ef_search=64)')
                else:
                    cursor.execute('USE profiled')
                for k in [10, 100]:
                    for vector in queries:
                        cursor.execute("SELECT id FROM items ORDER BY l2_distance(v,'" + literal(vector) + "') APPROXIMATE LIMIT " + str(k))
                        ids = [int(row[0]) for row in cursor.fetchall()]
                        assert len(ids) == len(set(ids)) == k and set(ids) <= allowed
            connection.close()
            connection = None
            stop()
            exitcode = process.returncode
            process = None
            assert exitcode in (0, -signal.SIGTERM, 128 + signal.SIGTERM), exitcode
            rows = list(csv.DictReader((out / 'sql_kernel_trace.csv').open()))
            names = [row['Kernel_Name'] for row in rows]
            build_dispatches = sum('nn_descent' in name and 'local_join' in name for name in names)
            searches = sum('cagra' in name and 'search_kernel' in name for name in names)
            assert searches == 2 * len(queries), searches
            assert build_dispatches == (expected if phase == 'build' else 0), build_dispatches
            state['profiles'].append({'phase': phase, 'state': 'passed', 'dispatches': len(rows),
                                      'NN_descent_local_join_dispatches': build_dispatches,
                                      'CAGRA_search_dispatches': searches, 'profiler_exit_after_requested_stop': exitcode})
            save()
        state['state'] = 'passed'
    except Exception as error:
        state.update(state='failed', error=str(error), traceback=traceback.format_exc())
    finally:
        if connection:
            connection.close()
        if process:
            try:
                stop()
            except Exception as error:
                state['cleanup_error'] = str(error)
        state.pop('active', None)
        state['finished'] = time.time()
        save()
    return 0 if state['state'] == 'passed' else 1


if __name__ == '__main__':
    raise SystemExit(main(arguments()))
