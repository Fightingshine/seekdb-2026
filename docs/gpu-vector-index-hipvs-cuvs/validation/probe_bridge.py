#!/usr/bin/env python3
"""Exercise the bridge before a full seekdb build; never a formal benchmark.

GPU mode requires device files, loaded hipVS libraries and device FDs. The
explicit --host-test mode is only for this probe's own mock integration tests.
No NumPy, model, private dataset or seekdb process is required.
"""
import argparse
from array import array
import ctypes
import hashlib
import heapq
import json
import math
import os
from pathlib import Path
import platform
import random
import resource
import struct
import subprocess
import sys
import tempfile
import time


def save(path, report):
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_name(path.name + '.tmp')
    temporary.write_text(json.dumps(report, indent=2, ensure_ascii=False) + '\n')
    temporary.replace(path)


def device_fds():
    result = set()
    for entry in Path('/proc/self/fd').glob('*'):
        try:
            target = os.readlink(entry)
            if target == '/dev/kfd' or target.startswith('/dev/dri/'):
                result.add(target)
        except OSError:
            pass
    return sorted(result)


def loaded_gpu_libraries():
    try:
        lines = Path('/proc/self/maps').read_text().splitlines()
    except OSError:
        return []
    return sorted({line.split()[-1] for line in lines
                   if '/' in line and ('libcuvs' in line or 'libamdhip64' in line)})


def make_data(rows, dim, count, seed):
    generator = random.Random(seed)
    base = array('f')
    for _ in range(rows):
        row = [generator.gauss(0, 1) for _ in range(dim)]
        norm = math.sqrt(sum(x * x for x in row))
        base.extend(x / norm for x in row)
    queries = array('f')
    for q in range(count):
        offset = (q * (rows - 1) // max(1, count - 1)) * dim
        row = [base[offset + c] + generator.gauss(0, 0.002) for c in range(dim)]
        norm = math.sqrt(sum(x * x for x in row))
        queries.extend(x / norm for x in row)
    return base, queries


def truth_for(base, queries, dim, count, k):
    result = []
    for q in range(count):
        query = queries[q * dim:(q + 1) * dim]
        def distances():
            for row in range(len(base) // dim):
                offset = row * dim
                yield sum((float(base[offset + c]) - float(query[c])) ** 2 for c in range(dim)), row
        result.append([row for _, row in heapq.nsmallest(k, distances())])
    return result


def compare_quality(report, baseline):
    for key in ('data_sha256', 'rows', 'dim', 'queries', 'ks', 'mode'):
        if report[key] != baseline.get(key):
            raise ValueError('Baseline report configuration mismatch: ' + key)
    if baseline.get('status') != 'PASS':
        raise ValueError('Baseline probe did not pass')
    drops = {}
    for k, value in report['quality'].items():
        previous = baseline.get('quality', {}).get(k)
        if previous is None:
            raise ValueError('Baseline report is missing Recall@' + k)
        drops[k] = previous - value
        if drops[k] > 0.005 + 1e-12:
            raise ValueError('Recall@' + k + ' dropped by more than 0.005 on the probe dataset')
    return drops


def execute(args, report):
    gpu_mode = not args.host_test
    if gpu_mode:
        if platform.system() != 'Linux' or not os.access('/dev/kfd', os.R_OK | os.W_OK):
            raise RuntimeError('GPU mode requires Linux with accessible /dev/kfd')
        soft, hard = resource.getrlimit(resource.RLIMIT_STACK)
        wanted = 32 * 1024**2
        if soft != resource.RLIM_INFINITY and soft < wanted:
            if hard != resource.RLIM_INFINITY and hard < wanted:
                raise RuntimeError('The bridge probe needs a stack limit of at least 32 MiB')
            resource.setrlimit(resource.RLIMIT_STACK, (wanted, hard))
    library = args.bridge.resolve(strict=True)
    report['bridge_path'] = str(library)
    report['bridge_sha256'] = hashlib.sha256(library.read_bytes()).hexdigest()
    base, queries = make_data(args.rows, args.dim, args.queries, args.seed)
    digest = hashlib.sha256(base.tobytes())
    digest.update(queries.tobytes())
    report['data_sha256'] = digest.hexdigest()
    truth = truth_for(base, queries, args.dim, args.queries, max(args.ks))
    lib = ctypes.CDLL(str(library))
    floating, unsigned = ctypes.c_float, ctypes.c_uint
    float_pointer = ctypes.POINTER(floating)
    lib.seekdb_cuvs_build.argtypes = [float_pointer, ctypes.c_long, ctypes.c_long]
    lib.seekdb_cuvs_build.restype = ctypes.c_void_p
    lib.seekdb_cuvs_search.argtypes = [ctypes.c_void_p, float_pointer, ctypes.c_long,
                                     ctypes.c_long, ctypes.POINTER(unsigned), float_pointer]
    lib.seekdb_cuvs_search.restype = ctypes.c_int
    lib.seekdb_cuvs_free.argtypes = [ctypes.c_void_p]
    lib.seekdb_cuvs_free.restype = None
    lib.seekdb_cuvs_serialize.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
    lib.seekdb_cuvs_serialize.restype = ctypes.c_int
    lib.seekdb_cuvs_deserialize.argtypes = [ctypes.c_char_p, ctypes.c_long, ctypes.c_long]
    lib.seekdb_cuvs_deserialize.restype = ctypes.c_void_p
    compact = args.snapshot_format == 'compact'
    header = struct.Struct('=8sQiiq')
    if compact:
        lib.seekdb_cuvs_copy_graph.argtypes = [ctypes.c_void_p, ctypes.POINTER(unsigned),
                                             ctypes.c_long, ctypes.c_long, ctypes.POINTER(ctypes.c_long)]
        lib.seekdb_cuvs_copy_graph.restype = ctypes.c_int
        lib.seekdb_cuvs_from_graph.argtypes = [float_pointer, ctypes.POINTER(unsigned), ctypes.c_long,
                                             ctypes.c_long, ctypes.c_long]
        lib.seekdb_cuvs_from_graph.restype = ctypes.c_void_p
    start = time.perf_counter()
    if args.load_snapshot:
        if compact:
            with args.load_snapshot.open('rb') as stream:
                magic, graph_bytes, dim, degree, rows = header.unpack(stream.read(header.size))
                if (magic != b'OBCUVS03' or rows != args.rows or dim != args.dim or not 0 < degree < rows
                        or graph_bytes != rows * degree * 4):
                    raise RuntimeError('Invalid compact snapshot header')
                stored_ids = array('q'); stored_ids.fromfile(stream, rows)
                if stored_ids != array('q', range(rows)):
                    raise RuntimeError('Compact snapshot IDs changed')
                stored_base = array('f'); stored_base.fromfile(stream, rows * dim)
                if stored_base != base:
                    raise RuntimeError('Compact snapshot FP32 payload changed')
                graph = array('I'); graph.fromfile(stream, rows * degree)
                if stream.read(1):
                    raise RuntimeError('Unexpected compact snapshot trailing bytes')
            source = (floating * len(stored_base)).from_buffer(stored_base)
            edges = (unsigned * len(graph)).from_buffer(graph)
            handle = lib.seekdb_cuvs_from_graph(source, edges, rows, dim, degree)
            del source, edges, stored_base, graph
        else:
            handle = lib.seekdb_cuvs_deserialize(os.fsencode(args.load_snapshot), args.rows, args.dim)
        report['snapshot_reload_seconds_diagnostic'] = time.perf_counter() - start
    else:
        # Use a temporary host buffer, exercising the documented build ownership.
        build_base = array('f', base)
        build_input = (floating * len(build_base)).from_buffer(build_base)
        handle = lib.seekdb_cuvs_build(build_input, args.rows, args.dim)
        report['bridge_build_seconds_diagnostic'] = time.perf_counter() - start
        del build_input, build_base
    if not handle:
        raise RuntimeError('Bridge build/deserialize returned NULL; inspect captured bridge stderr')
    try:
        report['device_fds_after_build'] = device_fds()
        report['loaded_gpu_libraries'] = loaded_gpu_libraries()
        if gpu_mode:
            if '/dev/kfd' not in report['device_fds_after_build']:
                raise RuntimeError('The successful build did not open /dev/kfd')
            if not any('/dev/dri/' in p for p in report['device_fds_after_build']):
                raise RuntimeError('The successful build did not open a render device')
            if not any('libcuvs' in p for p in report['loaded_gpu_libraries']):
                raise RuntimeError('No loaded hipVS/cuVS shared library was observed')
        for batch in (1, min(4, args.queries), args.queries, min(2, args.queries), 1):
            selected = [(i + len(report['cases'])) % args.queries for i in range(batch)]
            for k in args.ks:
                values = array('f')
                for q in selected:
                    values.extend(queries[q * args.dim:(q + 1) * args.dim])
                query_input = (floating * len(values)).from_buffer(values)
                ids = (unsigned * (batch * k))(*([2**32 - 1] * (batch * k)))
                distances = (floating * (batch * k))(*([float('nan')] * (batch * k)))
                query_start = time.perf_counter()
                rc = lib.seekdb_cuvs_search(handle, query_input, batch, k, ids, distances)
                seconds = time.perf_counter() - query_start
                if rc:
                    raise RuntimeError('seekdb_cuvs_search returned rc=' + str(rc))
                hits = 0
                for position, q in enumerate(selected):
                    got = [ids[position * k + rank] for rank in range(k)]
                    if len(set(got)) != k or any(row >= args.rows for row in got):
                        raise RuntimeError('Duplicate or out-of-range neighbor IDs')
                    for rank, row in enumerate(got):
                        distance = distances[position * k + rank]
                        actual = sum((float(base[row * args.dim + c]) - float(queries[q * args.dim + c])) ** 2
                                     for c in range(args.dim))
                        if not math.isfinite(distance) or abs(distance - actual) > 1e-4 + 1e-4 * actual:
                            raise RuntimeError('Returned FP32 L2 distance disagrees with the returned ID')
                    hits += len(set(got) & set(truth[q][:k]))
                recall = hits / (batch * k)
                report['cases'].append({'nq': batch, 'k': k, 'query_ids': selected,
                                        'recall': recall, 'seconds_diagnostic': seconds})
                if batch == args.queries:
                    report['quality'][str(k)] = recall
                if len(report['cases']) == 1:
                    report['build_plus_first_query_seconds_diagnostic'] = time.perf_counter() - start
                save(args.output, report)
        if '10' in report['quality'] and report['quality']['10'] < args.min_recall10:
            raise RuntimeError('Probe Recall@10 is below the selected development smoke threshold')
        if not args.load_snapshot:
            with tempfile.TemporaryDirectory(prefix='v5-snapshot-', dir=args.output.parent) as directory:
                snapshot = Path(directory) / 'cagra.snapshot'
                if compact:
                    degree = ctypes.c_long()
                    if lib.seekdb_cuvs_copy_graph(handle, None, 0, 0, ctypes.byref(degree)):
                        raise RuntimeError('Compact graph shape query failed')
                    with snapshot.open('wb') as stream:
                        stream.write(header.pack(b'OBCUVS03', args.rows * degree.value * 4,
                                                 args.dim, degree.value, args.rows))
                        array('q', range(args.rows)).tofile(stream)
                        base.tofile(stream)
                        chunk_rows = max(1, 4 * 1024**2 // (degree.value * 4))
                        for first in range(0, args.rows, chunk_rows):
                            count = min(chunk_rows, args.rows - first)
                            graph = (unsigned * (count * degree.value))()
                            if lib.seekdb_cuvs_copy_graph(handle, graph, first, count, ctypes.byref(degree)):
                                raise RuntimeError('Compact graph export failed')
                            stream.write(bytes(graph))
                elif lib.seekdb_cuvs_serialize(handle, os.fsencode(snapshot)):
                    raise RuntimeError('V5 snapshot serialization failed')
                if not snapshot.is_file() or snapshot.stat().st_size == 0:
                    raise RuntimeError('V5 snapshot file is missing or empty')
                report['snapshot_bytes'] = snapshot.stat().st_size
                report['snapshot_sha256'] = hashlib.sha256(snapshot.read_bytes()).hexdigest()
                # No live built handle or process-local graph reaches the child.
                lib.seekdb_cuvs_free(handle)
                handle = None
                child_output = Path(directory) / 'reload.json'
                command = [sys.executable, str(Path(__file__).resolve()), '--bridge', str(library),
                           '--output', str(child_output), '--load-snapshot', str(snapshot),
                           '--snapshot-format', args.snapshot_format,
                           '--rows', str(args.rows), '--dim', str(args.dim), '--queries', str(args.queries),
                           '--ks', ','.join(map(str, args.ks)), '--seed', str(args.seed),
                           '--min-recall10', str(args.min_recall10)]
                if args.host_test:
                    command.append('--host-test')
                child = subprocess.run(command, capture_output=True, text=True, timeout=600)
                args.output.with_suffix('.reload.log').write_text(child.stdout + child.stderr)
                if child_output.is_file():
                    report['snapshot_reload'] = json.loads(child_output.read_text())
                if child.returncode or report.get('snapshot_reload', {}).get('status') != 'PASS':
                    raise RuntimeError('Fresh-process V5 snapshot reload failed; inspect the reload log')
                report['snapshot_recall_drop_vs_built'] = compare_quality(
                    report['snapshot_reload'], dict(report, status='PASS'))
                report['snapshot_roundtrip'] = 'PASS'
        if args.baseline_report:
            baseline = json.loads(args.baseline_report.read_text())
            report['snapshot_recall_drop_vs_baseline'] = compare_quality(
                report['snapshot_reload'], baseline['snapshot_reload'])
            report['recall_drop_vs_baseline'] = compare_quality(
                report, baseline)
        report['gpu_execution_observed'] = gpu_mode
    finally:
        if handle:
            lib.seekdb_cuvs_free(handle)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bridge', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--baseline-report', type=Path)
    parser.add_argument('--host-test', action='store_true')
    parser.add_argument('--snapshot-format', choices=('legacy', 'compact'), default='legacy')
    parser.add_argument('--load-snapshot', type=Path, help=argparse.SUPPRESS)
    parser.add_argument('--rows', type=int, default=10000)
    parser.add_argument('--dim', type=int, default=128)
    parser.add_argument('--queries', type=int, default=32)
    parser.add_argument('--ks', default='10,100')
    parser.add_argument('--seed', type=int, default=20261028)
    parser.add_argument('--min-recall10', type=float, default=0.75)
    args = parser.parse_args()
    try:
        args.ks = sorted(set(int(k) for k in args.ks.split(',')))
    except ValueError:
        parser.error('--ks must contain comma-separated positive integers')
    if min(args.rows, args.dim, args.queries, *args.ks) <= 0 or max(args.ks) > args.rows:
        parser.error('Invalid positive dimensions or top-k exceeds row count')
    if not 0 <= args.min_recall10 <= 1:
        parser.error('--min-recall10 must be between zero and one')
    report = {'status': 'RUNNING', 'mode': 'host_contract' if args.host_test else 'gpu_bridge_probe',
              'rows': args.rows, 'dim': args.dim, 'queries': args.queries, 'ks': args.ks,
              'seed': args.seed, 'stage': 'snapshot_reload' if args.load_snapshot else 'build',
              'cases': [], 'quality': {}, 'gpu_execution_observed': False,
              'formal_benchmark': False, 'development_probe_only': True}
    report['snapshot_format'] = args.snapshot_format
    save(args.output, report)
    try:
        execute(args, report)
        report['status'] = 'PASS'
    except Exception as error:
        report['status'] = 'FAIL'
        report['error'] = str(error)
    save(args.output, report)
    print(json.dumps({'status': report['status'], 'mode': report['mode'],
                      'quality': report['quality'], 'output': str(args.output)}, ensure_ascii=False))
    return 0 if report['status'] == 'PASS' else 1


if __name__ == '__main__':
    raise SystemExit(main())
