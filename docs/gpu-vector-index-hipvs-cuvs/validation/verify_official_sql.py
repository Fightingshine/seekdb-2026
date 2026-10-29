#!/usr/bin/env python3
"""Reproducible public-data validation using the published V5 SQL contract.

The organizer's Hidden data and gate program are not included. Local PASS is
always labelled development validation, never an official score. Preparation
preserves FP32 values with nine significant decimal digits. Timing includes
CREATE VECTOR INDEX and the first ordinary single-row approximate query.
"""
import argparse
import csv
import hashlib
import json
import math
import os
from pathlib import Path
import resource
import shutil
import signal
import subprocess
import threading
import time

os.environ.setdefault('OMP_NUM_THREADS', '8')
os.environ.setdefault('OPENBLAS_NUM_THREADS', '8')


def save(path, value):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_name(path.name + '.tmp')
    temporary.write_text(json.dumps(value, indent=2, ensure_ascii=False) + '\n')
    temporary.replace(path)


def sha(path):
    digest = hashlib.sha256()
    with open(path, 'rb') as stream:
        for chunk in iter(lambda: stream.read(8 << 20), b''):
            digest.update(chunk)
    return digest.hexdigest()


def log(message):
    print(time.strftime('[%H:%M:%S] ') + message, flush=True)


def sql(port, text, timeout=900, local=False):
    command = ['mysql', '--connect-timeout=5', '--protocol=TCP', '-h127.0.0.1',
               f'-P{port}', '-uroot', '-ANB']
    if local:
        command.append('--local-infile=1')
    result = subprocess.run(command, input=text, text=True, capture_output=True, timeout=timeout)
    if result.returncode:
        raise RuntimeError(result.stderr[-6000:])
    return result.stdout


def vector(row):
    return '[' + ','.join(format(float(value), '.9g') for value in row) + ']'


def prepare(configuration, output):
    import h5py
    import numpy as np
    prepared = []
    for item in configuration['datasets']:
        name = item['name']
        assert name and all(c.isalnum() or c in '_-' for c in name)
        root = output / name
        root.mkdir(parents=True, exist_ok=False)
        rows, nq, dim = item['rows'], item['queries'], item['dim']
        assert rows >= 100 and nq > 0 and dim > 0
        log(f'{name}: preserve {rows} FP32 rows; prepare {nq} single-row SQL queries')
        with h5py.File(item['source'], 'r') as data:
            train = data[item.get('base_key', 'train')]
            selected, chunks, total = [], [], 0
            for first in range(0, len(train), 50000):
                chunk = np.asarray(train[first:first + 50000], dtype=np.float32)
                keep = np.flatnonzero(np.any(chunk != 0, axis=1)) if item.get('exclude_zero') else np.arange(len(chunk))
                keep = keep[:rows - total]
                chunks.append(chunk[keep])
                selected.append(keep.astype(np.int64) + first)
                total += len(keep)
                if total == rows:
                    break
            assert total == rows, (name, total, rows)
            base = np.concatenate(chunks)
            ids = np.concatenate(selected)
            queries = np.asarray(data[item.get('query_key', 'test')][:nq], dtype=np.float32)
        assert base.shape == (rows, dim) and queries.shape == (nq, dim)
        assert np.isfinite(base).all() and np.isfinite(queries).all()
        np.save(root / 'base.npy', base)
        np.save(root / 'ids.npy', ids)
        np.save(root / 'queries.npy', queries)
        with open(root / 'base.tsv', 'w') as stream:
            for index, row in enumerate(base):
                text = vector(row)
                if index % 10000 == 0:
                    restored = np.fromstring(text[1:-1], sep=',', dtype=np.float32)
                    assert np.array_equal(restored.view(np.uint32), row.view(np.uint32))
                stream.write(f'{ids[index]}\t{text}\n')
        for k in (10, 100):
            with open(root / f'queries-k{k}.sql', 'w') as stream:
                for query in queries:
                    stream.write(f"SELECT id FROM t ORDER BY l2_distance(v, '{vector(query)}') APPROXIMATE LIMIT {k};\n")
        # FP64 exhaustive L2 screening, followed by direct FP64 distance
        # refinement of the nearest 256 candidates. IDs break exact ties.
        log(f'{name}: compute independent FP64 L2 truth')
        base64 = base.astype(np.float64)
        norms = np.einsum('ij,ij->i', base64, base64)
        truth = np.empty((nq, 100), dtype=np.int64)
        candidates = min(256, rows)
        for first in range(0, nq, 32):
            query64 = queries[first:first + 32].astype(np.float64)
            distances = norms[:, None] + np.einsum('ij,ij->i', query64, query64)[None, :] - 2 * (base64 @ query64.T)
            neighbors = np.argpartition(distances, candidates - 1, axis=0)[:candidates]
            for column, query in enumerate(query64):
                offsets = neighbors[:, column]
                delta = base64[offsets] - query
                exact = np.einsum('ij,ij->i', delta, delta)
                order = np.lexsort((ids[offsets], exact))[:100]
                truth[first + column] = ids[offsets[order]]
        np.save(root / 'truth.npy', truth)
        meta = dict(item, root=str(root.resolve()), fp32_decimal_significant_digits=9,
                    truth='FP64 L2; exact tie order by original source row ID',
                    source_sha256=sha(item['source']), official_hidden=False,
                    file_sha256={file: sha(root / file) for file in
                                 ('base.npy', 'ids.npy', 'queries.npy', 'truth.npy', 'base.tsv',
                                  'queries-k10.sql', 'queries-k100.sql')})
        save(root / 'meta.json', meta)
        prepared.append(meta)
        log(f'{name}: preparation complete')
    save(output / 'prepared.json', {'datasets': prepared, 'official_hidden_available': False})


class MemorySamples:
    def __init__(self, pid, gpu_path):
        self.pid, self.gpu_path = pid, gpu_path
        self.done = threading.Event()
        self.samples = []

    def __enter__(self):
        self.thread = threading.Thread(target=self.run, daemon=True)
        self.thread.start()
        return self

    def run(self):
        while not self.done.is_set():
            try:
                status = Path(f'/proc/{self.pid}/status').read_text()
                fields = {line.split(':', 1)[0]: int(line.split()[1]) * 1024
                          for line in status.splitlines() if line.startswith(('VmRSS:', 'VmHWM:'))}
                self.samples.append({'monotonic_ns': time.monotonic_ns(),
                                     'vram_bytes': int(self.gpu_path.read_text()), **fields})
            except (FileNotFoundError, ProcessLookupError):
                break
            self.done.wait(.02)

    def __exit__(self, *args):
        self.done.set()
        self.thread.join()

    def summary(self):
        assert self.samples, 'Memory sampling produced no evidence'
        return {'vram_peak_bytes': max(x['vram_bytes'] for x in self.samples),
                'observer_rss_peak_bytes': max(x.get('VmHWM', 0) for x in self.samples),
                'interval_ms': 20, 'samples': len(self.samples),
                'scope': 'sampled whole GPU and observer RSS; not allocator peak certification'}


def observer_pid(root):
    found = []
    for process in Path('/proc').iterdir():
        if not process.name.isdigit():
            continue
        try:
            arguments = process.joinpath('cmdline').read_bytes().split(b'\0')
            command_name = process.joinpath('comm').read_text().strip()
            if command_name.startswith('seekdb') and b'--data-dir' in arguments and os.fsencode(root / 'store') in arguments:
                found.append(int(process.name))
        except (FileNotFoundError, PermissionError, ProcessLookupError):
            pass
    assert len(found) == 1, found
    return found[0]


def start(args, observer, bridge, root, restart=False, profiler=False):
    root.mkdir(parents=True, exist_ok=True)
    suffix = 'restart' if restart else 'initial'
    command = [str(observer), '--nodaemon', '--port', str(args.port), '--data-dir', str(root / 'store'),
               '--base-dir', str(root), '--parameter', '__min_full_resource_pool_memory=2147483648',
               '--parameter', 'memory_budget=6G', '--parameter', 'datafile_size=20G',
               '--parameter', 'cpu_count=24', '--parameter', 'local_ip=127.0.0.1']
    if profiler:
        trace = root / f'profiler-{suffix}'
        trace.mkdir()
        command = [args.profiler, '--hip-trace', '--kernel-trace', '--memory-copy-trace',
                   '--memory-allocation-trace', '--output-format', 'csv', '--output-directory', str(trace),
                   '--output-file', 'observer', '--', *command]
    environment = os.environ.copy()
    environment['LD_LIBRARY_PATH'] = f'{bridge.parent}:/opt/hipvs/lib:/opt/rocm/lib'
    for name in ('OB_VSAG_TRACE', 'OB_VSAG_TRACE_FILE', 'OB_VSAG_USE_CUVS'):
        environment.pop(name, None)
    save(root / f'command-{suffix}.json', command)
    handle = open(root / f'stdout-{suffix}.log', 'w')
    process = subprocess.Popen(command, env=environment, stdout=handle, stderr=subprocess.STDOUT,
                               start_new_session=True,
                               # Libraries can create threads before main. All
                               # must inherit this blocked service signal so
                               # only Observer's sigtimedwait consumes it.
                               preexec_fn=lambda: signal.pthread_sigmask(signal.SIG_BLOCK, {signal.SIGUSR1}))
    process.profile_root = root if profiler else None
    try:
        for _ in range(120):
            if process.poll() is not None:
                raise RuntimeError((root / f'stdout-{suffix}.log').read_text()[-6000:])
            try:
                sql(args.port, 'SELECT 1;', timeout=5)
                break
            except Exception:
                time.sleep(1)
        else:
            raise RuntimeError('Observer did not become SQL-ready')
        pid = observer_pid(root)
        process.observer_pid = pid
        maps = Path(f'/proc/{pid}/maps').read_text()
        assert str(bridge.resolve()) in maps, 'Wrong bridge loaded'
        (root / f'loaded-libraries-{suffix}.txt').write_text('\n'.join(
            line for line in maps.splitlines() if any(s in line for s in
                ('libseekdb_cuvs_bridge', 'libcuvs', 'libamdhip64', 'rocprofiler'))))
        return process, handle, pid
    except BaseException:
        stop(process, handle)
        raise


def stop(process, handle):
    if process is None:
        return
    profile_root = getattr(process, 'profile_root', None)
    finalized = False
    if process.poll() is None and profile_root is not None:
        # V5's ObServer::wait ends with _Exit(0), bypassing SDK atexit.
        # Ask rocprof's documented termination handler to finish its files
        # before requesting the service stop. SDK 1.1 can remain alive in a
        # chained SIGABRT handler after finalization; never equate a timeout
        # or partially written CSV with successful profiling.
        os.killpg(process.pid, signal.SIGTERM)
        for _ in range(90):
            paths = [Path(handle.name), profile_root / 'log/seekdb.log']
            finalized = any(path.is_file() and 'tool finalization ::' in path.read_text(errors='replace')
                            for path in paths)
            if finalized or process.poll() is not None:
                break
            time.sleep(1)
        if not finalized:
            if process.poll() is None:
                os.killpg(process.pid, signal.SIGKILL)
                process.wait(timeout=10)
            handle.close()
            raise RuntimeError('rocprof did not confirm completed finalization')
    if process.poll() is None:
        # Observer documents SIGUSR1 as prepare_stop/set_stop. SIGTERM takes
        # its force-kill path, while rocprof's SIGTERM handler finalizes and
        # raises SIGABRT. Use the service's normal exit so atexit can flush
        # profiler buffers and the restart check sees a closed database.
        pid = getattr(process, 'observer_pid', None)
        if pid is not None:
            os.kill(pid, signal.SIGUSR1)
        else:
            os.killpg(process.pid, signal.SIGTERM)
    try:
        process.wait(timeout=90)
        expected_profile_exit = finalized and process.returncode in (
            0, -signal.SIGUSR1, -signal.SIGTERM, -signal.SIGABRT)
        if getattr(process, 'observer_pid', None) is not None and process.returncode != 0 and not expected_profile_exit:
            raise RuntimeError(f'Observer normal shutdown returned {process.returncode}')
        return {'signal': 'SIGTERM profiler flush then SIGUSR1 service stop' if profile_root else 'SIGUSR1',
                'profiler_finalized': finalized, 'returncode': process.returncode, 'forced_sigkill': False,
                'service_exit': 'normal' if process.returncode == 0 else 'signal after profiler finalization'}
    except subprocess.TimeoutExpired:
        os.killpg(process.pid, signal.SIGKILL)
        process.wait(timeout=10)
        raise RuntimeError('Observer required SIGKILL; diagnostic logs may be incomplete')
    finally:
        handle.close()


def queries(args, dataset, root, count, prefix=''):
    import numpy as np
    import pymysql
    data = Path(dataset['root'])
    truth = np.load(data / 'truth.npy')[:count]
    allowed = np.load(data / 'ids.npy')
    result = {}
    connection = pymysql.connect(host='127.0.0.1', port=args.port, user='root',
                                 database='b', autocommit=True, read_timeout=900, write_timeout=900)
    try:
        with connection.cursor() as cursor:
            cursor.execute('SET ob_query_timeout=900000000;')
            for k in (10, 100):
                statements = (data / f'queries-k{k}.sql').read_text().splitlines()[:count]
                assert len(statements) == count
                ids, latencies = [], []
                begin = time.perf_counter()
                for statement in statements:
                    query_begin = time.perf_counter_ns()
                    cursor.execute(statement)
                    values = cursor.fetchall()
                    latencies.append((time.perf_counter_ns() - query_begin) / 1e6)
                    assert len(values) == k, ('result cardinality', k, len(values))
                    ids.append([int(value[0]) for value in values])
                elapsed = time.perf_counter() - begin
                ids = np.asarray(ids, dtype=np.int64)
                assert np.isin(ids, allowed).all(), 'Unknown external ID'
                assert (np.diff(np.sort(ids, axis=1), axis=1) != 0).all(), 'Duplicate external ID'
                hits = sum(int(np.isin(ids[index], truth[index, :k]).sum()) for index in range(count))
                np.savetxt(root / f'{prefix}ids-k{k}.tsv', ids, fmt='%d', delimiter='\t')
                save(root / f'{prefix}latency-k{k}-ms.json', latencies)
                result[str(k)] = {'queries': count, 'qps': count / elapsed, 'seconds': elapsed,
                                  'p95_ms': float(np.percentile(latencies, 95)),
                                  'recall': hits / (count * k), 'legal_unique_ids': True,
                                  'driver': 'PyMySQL; one ordinary SQL request at a time'}
    finally:
        connection.close()
    return result


def gpu_logs(root):
    counts = {'snapshot_writes': 0, 'snapshot_loads': 0, 'cpu_fallback_builds': 0,
              'pthread_stack_growth': 0, 'gpu_build_failures': 0}
    markers = {'snapshot_writes': ' serialized GPU CAGRA snapshot',
               'snapshot_loads': 'deserialized GPU CAGRA snapshot',
               'cpu_fallback_builds': 'lazily built VSAG fallback',
               'pthread_stack_growth': 'pthread stack grew after EINVAL',
               'gpu_build_failures': 'GPU CAGRA build failed'}
    selected = []
    for path in (root / 'log').glob('*.log*'):
        if path.is_symlink() or not path.is_file():
            continue
        with open(path, errors='replace') as stream:
            for line in stream:
                if any(value in line for value in markers.values()):
                    selected.append(line.rstrip())
                for key, marker in markers.items():
                    counts[key] += marker in line
    (root / 'gpu-lifecycle.log').write_text('\n'.join(selected) + '\n')
    return counts


def profiler_summary(root, suffix='initial', trace_directory=None):
    trace = Path(trace_directory) if trace_directory else root / f'profiler-{suffix}'
    kernels, files, agents = [], {}, {}
    for path in trace.glob('*agent_info.csv'):
        with open(path) as stream:
            for row in csv.DictReader(stream):
                agents[row['Node_Id']] = row
    allocation_events = []
    for path in trace.glob('*.csv'):
        with open(path) as stream:
            reader = csv.DictReader(stream)
            count = 0
            for row in reader:
                count += 1
                if 'kernel_trace' in path.name:
                    kernels.append(row['Kernel_Name'])
                if 'memory_allocation_trace' in path.name:
                    allocation_events.append(row)
            files[path.name] = {'rows': count, 'columns': reader.fieldnames}
    gpu_agents = {key for key, value in agents.items() if value.get('Agent_Type') == 'GPU'}
    def agent_id(value):
        return value.removeprefix('Agent ').strip()
    live, peak, unknown = {}, 0, set()
    events = []
    for row in allocation_events:
        operation = row['Operation'].upper()
        if 'FREE' in operation:
            # SDK 1.1 free records have an empty Agent_Id. Match the address
            # against prior GPU allocations rather than discarding the free.
            events.append((int(row['End_Timestamp']), 0, row))
        elif 'ALLOC' in operation and agent_id(row['Agent_Id']) in gpu_agents:
            events.append((int(row['Start_Timestamp']), 1, row))
        elif agent_id(row['Agent_Id']) in gpu_agents:
            unknown.add(operation)
    current, gpu_events, overlaps = 0, 0, 0
    for _, kind, row in sorted(events, key=lambda item: (item[0], -item[1])):
        key = row['Address'].strip().lower()
        if kind:
            size = int(row['Allocation_Size'])
            overlaps += bool(live.get(key))
            live.setdefault(key, []).append(size)
            gpu_events += 1
            current += size
            peak = max(peak, current)
        elif live.get(key):
            current -= live[key].pop(0)
            gpu_events += 1
    result = {'files': files, 'gpu_agents': sorted(gpu_agents),
              'kernel_dispatches': len(kernels),
              'build_kernels': sum('nn_descent::' in value for value in kernels),
              'search_kernels': sum('::search_kernel<' in value and 'cagra::' in value for value in kernels),
              'allocator_peak_bytes': peak if events and not unknown else None,
              'allocator_events': gpu_events, 'conservative_address_overlaps': overlaps,
              'unknown_allocation_operations': sorted(unknown),
              'allocator_scope': 'rocprofiler GPU allocation events; allocate start to free end; separate from physical board use'}
    save(root / f'profiler-summary-{suffix}.json', result)
    return result


def run(args, dataset, flavor, observer, bridge, tag, count, restart=False, profiler=False, cpu=False):
    import numpy as np
    run_begin = time.monotonic()
    root = args.output / tag
    root.mkdir(parents=True, exist_ok=False)
    process = handle = None
    try:
        log(f'{tag}: new observer, fresh data directory and {dataset["rows"]} input rows')
        process, handle, pid = start(args, observer, bridge, root, profiler=profiler)
        sql(args.port, 'ALTER SYSTEM SET ob_vector_memory_limit_percentage=30; CREATE DATABASE b;')
        sql(args.port, f'USE b; CREATE TABLE t(id BIGINT PRIMARY KEY,v VECTOR({dataset["dim"]}));')
        sql(args.port, 'SET ob_query_timeout=7200000000; SET ob_trx_timeout=7200000000; USE b; '
            f"LOAD DATA LOCAL INFILE '{Path(dataset['root']) / 'base.tsv'}' INTO TABLE t "
            "FIELDS TERMINATED BY '\\t' LINES TERMINATED BY '\\n' (id,v);", local=True)
        assert int(sql(args.port, 'USE b; SELECT COUNT(*) FROM t;').strip()) == dataset['rows']
        os.sync()
        first_query = (Path(dataset['root']) / 'queries-k10.sql').read_text().splitlines()[0]
        with MemorySamples(pid, args.vram_sysfs) as memory:
            begin = time.perf_counter()
            ddl_begin_ns = time.monotonic_ns()
            sql(args.port, 'SET ob_query_timeout=900000000; SET ob_trx_timeout=900000000; USE b; '
                'CREATE VECTOR INDEX idx ON t(v) WITH '
                f'(distance=l2,type=hnsw,lib={"vsag" if cpu else "cuvs"},m=16,ef_construction=200,ef_search=64);')
            ddl_end = time.perf_counter()
            first_ids = [int(value) for value in sql(args.port, 'USE b; ' + first_query).split()]
            first_end = time.perf_counter()
            assert len(first_ids) == len(set(first_ids)) == 10
            assert np.isin(first_ids, np.load(Path(dataset['root']) / 'ids.npy')).all()
            measured = queries(args, dataset, root, count)
        save(root / 'memory-samples.json', memory.samples)
        result = {'dataset': dataset['name'], 'flavor': flavor, 'root': str(root),
                  'observer_sha256': sha(observer), 'bridge_sha256': sha(bridge),
                  'input_sha256': dataset['file_sha256'], 'ef_search': 64, 'rows': dataset['rows'],
                  'dim': dataset['dim'], 'queries': count, 'external_profiler': profiler,
                  'build_first_s': first_end - begin, 'ddl_s': ddl_end - begin,
                  'first_query_s': first_end - ddl_end, 'ddl_begin_monotonic_ns': ddl_begin_ns,
                  'query': measured, 'memory': memory.summary(), 'official_hidden': False}
        result['shutdown'] = stop(process, handle)
        process = handle = None
        if profiler:
            result['profiler'] = profiler_summary(root)
            assert result['profiler']['build_kernels'] > 0
            assert result['profiler']['search_kernels'] >= 2 * count + 1
            assert result['profiler']['allocator_events'] > 0
            assert result['profiler']['allocator_peak_bytes'] is not None, 'Missing or unknown GPU allocation evidence'
            assert result['profiler']['allocator_peak_bytes'] <= 45 * 10**9
        if restart:
            process, handle, pid = start(args, observer, bridge, root, restart=True, profiler=profiler)
            result['restart_query'] = queries(args, dataset, root, count, prefix='restart-')
            result['restart_shutdown'] = stop(process, handle)
            process = handle = None
            if profiler:
                result['restart_profiler'] = profiler_summary(root, 'restart')
                assert result['restart_profiler']['search_kernels'] >= 2 * count
                assert result['restart_profiler']['build_kernels'] == 0, 'Unexpected graph rebuild after reload'
                assert result['restart_profiler']['allocator_events'] > 0
                assert result['restart_profiler']['allocator_peak_bytes'] is not None
                assert result['restart_profiler']['allocator_peak_bytes'] <= 45 * 10**9
        result['gpu_logs'] = gpu_logs(root)
        if not cpu:
            assert all(measured[str(k)]['recall'] >= dataset['recall_min'][str(k)] for k in (10, 100))
            assert result['gpu_logs']['snapshot_writes'] > 0
            assert result['gpu_logs']['cpu_fallback_builds'] == 0
            assert result['gpu_logs']['gpu_build_failures'] == 0
            if restart:
                assert all(result['restart_query'][str(k)]['recall'] >= dataset['recall_min'][str(k)] for k in (10, 100))
                assert result['gpu_logs']['snapshot_loads'] > 0
        else:
            assert result['gpu_logs']['snapshot_writes'] == 0
        result['run_wall_s'] = time.monotonic() - run_begin
        save(root / 'result.json', result)
        # Only this invocation's disposable database, after its process stopped.
        assert root.is_relative_to(args.output) and not (root / 'store').is_symlink()
        shutil.rmtree(root / 'store')
        log(f'{tag}: PASS build+first={result["build_first_s"]:.3f}s')
        return result
    finally:
        if process is not None:
            stop(process, handle)


def compare(dataset, baseline, candidate):
    ratios = [candidate['query'][str(k)]['qps'] / baseline['query'][str(k)]['qps'] for k in (10, 100)]
    deltas = {str(k): candidate['query'][str(k)]['recall'] - baseline['query'][str(k)]['recall'] for k in (10, 100)}
    floors = dataset['recall_min']
    query_ratio = math.sqrt(math.prod(ratios))
    checks = {'absolute_recall': all(candidate['query'][str(k)]['recall'] >= floors[str(k)] for k in (10, 100)),
              'relative_recall': min(deltas.values()) >= -.005,
              'query_90_percent': query_ratio >= .9,
              'sampled_vram_125_percent': candidate['memory']['vram_peak_bytes'] <= 1.25 * baseline['memory']['vram_peak_bytes']}
    if 'restart_query' in candidate:
        checks['restart_recall'] = all(candidate['restart_query'][str(k)]['recall'] >= floors[str(k)] and
            candidate['restart_query'][str(k)]['recall'] >= baseline['query'][str(k)]['recall'] - .005 for k in (10, 100))
    return {'dataset': dataset['name'], 'build_speedup': baseline['build_first_s'] / candidate['build_first_s'],
            'query_speedup': query_ratio, 'recall_delta': deltas, 'checks': checks,
            'all_development_checks_pass': all(checks.values()), 'formal_gates_certified': False}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mode', choices=('prepare', 'paired', 'profile', 'cpu'), required=True)
    parser.add_argument('--datasets', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--baseline-observer', type=Path)
    parser.add_argument('--baseline-bridge', type=Path)
    parser.add_argument('--candidate-observer', type=Path)
    parser.add_argument('--candidate-bridge', type=Path)
    parser.add_argument('--rounds', type=int, default=3)
    parser.add_argument('--queries', type=int, default=4096)
    parser.add_argument('--cpu-queries', type=int, default=64)
    parser.add_argument('--port', type=int, default=2899)
    parser.add_argument('--profiler', default='/opt/rocm/bin/rocprofv3')
    parser.add_argument('--vram-sysfs', type=Path)
    args = parser.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    resource.setrlimit(resource.RLIMIT_STACK, (64 << 20, resource.RLIM_INFINITY))
    soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    resource.setrlimit(resource.RLIMIT_NOFILE, (min(65535, hard) if hard != resource.RLIM_INFINITY else 65535, hard))
    configuration = json.loads(args.datasets.read_text())
    if args.mode == 'prepare':
        prepare(configuration, args.output)
        return 0
    for item in configuration['datasets']:
        assert args.queries <= item['queries']
        for file, digest in item['file_sha256'].items():
            assert sha(Path(item['root']) / file) == digest, ('Input identity mismatch', file)
    if args.vram_sysfs is None:
        paths = sorted({path.resolve() for node in Path('/dev/dri').glob('card[0-9]*')
                        for path in [Path('/sys/class/drm') / node.name / 'device/mem_info_vram_used']
                        if path.is_file()})
        assert len(paths) == 1, 'Select --vram-sysfs explicitly when multiple GPUs are present'
        args.vram_sysfs = paths[0]
    manifest = {'development_only': True, 'official_score': None, 'official_hidden_available': False,
                'mode': args.mode, 'ef_search': 64, 'queries': args.cpu_queries if args.mode == 'cpu' else args.queries,
                'vram_sysfs': str(args.vram_sysfs), 'rounds': args.rounds,
                'host_page_cache_evicted': False,
                'environment': {name: os.environ.get(name) for name in ('OMP_NUM_THREADS', 'OPENBLAS_NUM_THREADS')},
                'cpu_max': Path('/sys/fs/cgroup/cpu.max').read_text().strip(),
                'memory_max': Path('/sys/fs/cgroup/memory.max').read_text().strip(),
                'script_sha256': sha(__file__), 'dataset_manifest_sha256': sha(args.datasets)}
    save(args.output / 'manifest.json', manifest)
    results, comparisons = [], []
    if args.mode == 'paired':
        for index in range(args.rounds):
            for dataset_index, item in enumerate(configuration['datasets']):
                versions = [('v5', args.baseline_observer, args.baseline_bridge),
                            ('candidate', args.candidate_observer, args.candidate_bridge)]
                if (index + dataset_index) % 2:
                    versions.reverse()
                pair = {}
                for flavor, observer, bridge in versions:
                    pair[flavor] = run(args, item, flavor, observer, bridge,
                        f'{item["name"]}-round{index + 1}-{flavor}', args.queries,
                        restart=index == 0 and flavor == 'candidate')
                    results.append(pair[flavor])
                    save(args.output / 'results.json', results)
                comparison = compare(item, pair['v5'], pair['candidate'])
                comparison['round'] = index + 1
                comparisons.append(comparison)
                save(args.output / 'comparisons.json', comparisons)
                log(json.dumps(comparison))
                assert comparison['all_development_checks_pass'], comparison
    else:
        for item in configuration['datasets']:
            results.append(run(args, item, 'candidate', args.candidate_observer, args.candidate_bridge,
                item['name'], args.cpu_queries if args.mode == 'cpu' else args.queries,
                restart=True, profiler=args.mode == 'profile', cpu=args.mode == 'cpu'))
            save(args.output / 'results.json', results)
    save(args.output / 'complete.json', {'status': 'PASS', 'mode': args.mode,
        'runs': len(results), 'official_score': None, 'official_hidden_available': False,
        'full_4096_query_workload': args.queries == 4096 and args.mode != 'cpu'})
    log('COMPLETE: development validation passed; official Hidden/gates still require platform')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
