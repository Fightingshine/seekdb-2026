#!/usr/bin/env python3
"""实际 ROCm 机器的桥接层验证；不是 seekdb SQL/官方计分程序。"""
import argparse
import ctypes as ct
import json
from pathlib import Path
import statistics
import subprocess
import sys
import tempfile
import threading
import time


def args_parser():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--candidate", type=Path, required=True, help="V5 候选真实 GPU 动态库")
    p.add_argument("--baseline", type=Path, help="冻结 V5 的独立动态库，可选配对诊断")
    p.add_argument("--base-npy", type=Path, help="原始 FP32 二维矩阵，不转换精度/归一化")
    p.add_argument("--queries-npy", type=Path, help="与 base 配套的 FP32 查询矩阵")
    p.add_argument("--report", type=Path, required=True)
    p.add_argument("--n", type=int, default=8192)
    p.add_argument("--dim", type=int, default=128)
    p.add_argument("--nq", type=int, default=128)
    p.add_argument("--seed", type=int, default=20261028)
    p.add_argument("--repeat", type=int, default=3)
    p.add_argument("--_worker", action="store_true", help=argparse.SUPPRESS)
    return p


def worker(args):
    import numpy as np
    base = np.load(args.base_npy, allow_pickle=False)
    queries = np.load(args.queries_npy, allow_pickle=False)
    if (base.dtype != np.float32 or queries.dtype != np.float32 or base.ndim != 2 or
            queries.ndim != 2 or base.shape[1] != queries.shape[1] or len(base) < 256 or not len(queries)):
        raise ValueError("输入必须为 FP32 二维矩阵，base 至少 256 行，查询非空且维度一致")
    if not np.isfinite(base).all() or not np.isfinite(queries).all():
        raise ValueError("输入包含 NaN/Inf")
    base = np.ascontiguousarray(base)
    queries = np.ascontiguousarray(queries)
    n, dim = base.shape
    lib = ct.CDLL(str(args.candidate.resolve()))
    fp, up = ct.POINTER(ct.c_float), ct.POINTER(ct.c_uint)
    lib.seekdb_cuvs_build.argtypes = [fp, ct.c_long, ct.c_long]
    lib.seekdb_cuvs_build.restype = ct.c_void_p
    lib.seekdb_cuvs_search.argtypes = [ct.c_void_p, fp, ct.c_long, ct.c_long, up, fp]
    lib.seekdb_cuvs_search.restype = ct.c_int
    lib.seekdb_cuvs_free.argtypes = [ct.c_void_p]
    lib.seekdb_cuvs_free.restype = None
    for symbol in ("seekdb_cuvs_serialize", "seekdb_cuvs_serialize_graph"):
        if hasattr(lib, symbol):
            getattr(lib, symbol).argtypes = [ct.c_void_p, ct.c_char_p]
            getattr(lib, symbol).restype = ct.c_int
    lib.seekdb_cuvs_deserialize.argtypes = [ct.c_char_p, ct.c_long, ct.c_long]
    lib.seekdb_cuvs_deserialize.restype = ct.c_void_p
    if hasattr(lib, "seekdb_cuvs_deserialize_graph"):
        lib.seekdb_cuvs_deserialize_graph.argtypes = [ct.c_char_p, fp, ct.c_long, ct.c_long]
        lib.seekdb_cuvs_deserialize_graph.restype = ct.c_void_p
    report = {"scope": "GPU_bridge_only_not_SQL_or_official_score", "n": n, "dim": dim,
              "nq": len(queries), "profiler_verified": False, "queries": [], "persistence": []}
    pointer = lambda a: a.ctypes.data_as(fp)
    handle = None
    saved = []
    reference_ids = None

    def search(q, k):
        ids = np.full((len(q), k), np.iinfo(np.uint32).max, dtype=np.uint32)
        distances = np.full(ids.shape, np.nan, dtype=np.float32)
        start = time.perf_counter()
        rc = lib.seekdb_cuvs_search(handle, pointer(q), len(q), k, ids.ctypes.data_as(up), pointer(distances))
        elapsed = time.perf_counter() - start
        if rc or np.any(ids >= n) or not np.isfinite(distances).all():
            raise RuntimeError("GPU 检索失败或返回非法结果，rc={}".format(rc))
        if k > 1 and np.any(np.diff(np.sort(ids, axis=1), axis=1) == 0):
            raise RuntimeError("GPU 返回重复 ID")
        return ids, distances, elapsed

    try:
        start = time.perf_counter()
        handle = lib.seekdb_cuvs_build(pointer(base), n, dim)
        report["bridge_build_ms"] = (time.perf_counter() - start) * 1000
        if not handle:
            raise RuntimeError("GPU CAGRA 构建失败")
        _, _, first = search(queries[:1], 10)
        report["first_query_ms"] = first * 1000
        report["bridge_build_plus_first_query_ms"] = report["bridge_build_ms"] + first * 1000
        for k in (10, 100):
            times = []
            for _ in range(args.repeat):
                ids, distances, elapsed = search(queries, k)
                times.append(elapsed)
            if k == 100:
                reference_ids = ids.copy()
            # Validate against the ORIGINAL vectors, outside the timed GPU calls.
            for row in range(min(8, len(queries))):
                delta = base[ids[row]] - queries[row]
                exact = np.sum(delta * delta, axis=1, dtype=np.float32)
                if not np.allclose(exact, distances[row], rtol=1e-3, atol=1e-3):
                    raise RuntimeError("返回距离不符合原始 FP32/L2 语义")
            gt = np.load(args.base_npy.parent / "ground_truth.npy", allow_pickle=False)[:, :k]
            recall = sum(len(set(a.tolist()) & set(b.tolist())) for a, b in zip(ids, gt)) / (len(queries) * k)
            # Sequential single-query calls expose allocation/thread overhead too.
            start = time.perf_counter()
            for row in range(len(queries)):
                search(queries[row:row+1], k)
            sequential = time.perf_counter() - start
            report["queries"].append({"k": k, "recall": recall, "ids_valid_unique": True,
                "distance_check": True, "batch_samples_ms": [v*1000 for v in times],
                "batch_qps": len(queries) / statistics.median(times),
                "sequential_bridge_qps": len(queries) / sequential})
        for mode in ("native", "compact"):
            if mode == "compact" and not hasattr(lib, "seekdb_cuvs_serialize_graph"):
                continue
            path = args.report.parent / (args.report.stem + "." + mode + ".cagra")
            fn = lib.seekdb_cuvs_serialize if mode == "native" else lib.seekdb_cuvs_serialize_graph
            start = time.perf_counter()
            if fn(handle, str(path).encode()):
                raise RuntimeError("GPU 图持久化失败: " + mode)
            saved.append((mode, path, (time.perf_counter() - start)*1000))
        # No live old graph during reload; this is not an index cache.
        lib.seekdb_cuvs_free(handle)
        handle = None
        for mode, path, save_ms in saved:
            start = time.perf_counter()
            if mode == "native":
                handle = lib.seekdb_cuvs_deserialize(str(path).encode(), n, dim)
            else:
                handle = lib.seekdb_cuvs_deserialize_graph(str(path).encode(), pointer(base), n, dim)
            load_ms = (time.perf_counter()-start)*1000
            if not handle:
                raise RuntimeError("GPU 快照重载失败: " + mode)
            ids, _, _ = search(queries, 100)
            truth = np.load(args.base_npy.parent / "ground_truth.npy", allow_pickle=False)[:len(ids), :100]
            def recall_for(values):
                return sum(len(set(a.tolist()) & set(b.tolist())) for a,b in zip(values, truth)) / (len(ids)*100)
            recall_before, recall_after = recall_for(reference_ids), recall_for(ids)
            if recall_after < recall_before - 0.005:
                raise RuntimeError("持久化后 Recall 下降超过 0.005: " + mode)
            report["persistence"].append({"mode": mode, "file_bytes": path.stat().st_size,
                "save_ms": save_ms, "load_ms": load_ms, "reload_search": "passed",
                "recall_before": recall_before, "recall_after": recall_after})
            lib.seekdb_cuvs_free(handle)
            handle = None
        report["state"] = "passed"
    finally:
        if handle:
            lib.seekdb_cuvs_free(handle)
    args.report.write_text(json.dumps(report, indent=2), encoding="utf-8")


def main():
    args = args_parser().parse_args()
    if args.repeat < 1 or args.repeat > 20:
        raise ValueError("repeat 必须为 1～20")
    if not Path("/dev/kfd").exists():
        raise RuntimeError("未发现 /dev/kfd；必须在真实 AMD GPU/ROCm 环境运行，拒绝以 mock 代替")
    args.report = args.report.resolve()
    args.report.parent.mkdir(parents=True, exist_ok=True)
    if args._worker:
        errors = []
        def execute():
            try:
                worker(args)
            except BaseException as exc:
                errors.append(exc)
        threading.stack_size(32 * 1024 * 1024)
        thread = threading.Thread(target=execute)
        thread.start()
        thread.join()
        if errors:
            raise errors[0]
        return
    import numpy as np
    # Inputs and exact references live only in this run's temporary directory.
    with tempfile.TemporaryDirectory(prefix="seekdb-v5-gpu-", dir=str(args.report.parent)) as temporary:
        temp = Path(temporary)
        if bool(args.base_npy) != bool(args.queries_npy):
            raise ValueError("base-npy 和 queries-npy 必须同时指定")
        if args.base_npy:
            base = np.load(args.base_npy, allow_pickle=False)
            queries = np.load(args.queries_npy, allow_pickle=False)
        else:
            if min(args.n, args.dim, args.nq) <= 0 or args.n < 256:
                raise ValueError("数据尺寸不合法")
            rng = np.random.default_rng(args.seed)
            base = rng.standard_normal((args.n, args.dim)).astype(np.float32)
            queries = rng.standard_normal((args.nq, args.dim)).astype(np.float32)
        if (base.ndim != 2 or queries.ndim != 2 or base.dtype != np.float32 or
                queries.dtype != np.float32 or base.shape[1] != queries.shape[1] or len(base) < 256 or not len(queries)):
            raise ValueError("必须提供维度一致的原始 FP32 矩阵，不自动转换或改变输入")
        np.save(temp / "base.npy", base)
        np.save(temp / "queries.npy", queries)
        gt = []
        base64 = base.astype(np.float64)
        base_norm = np.sum(base64**2, axis=1)
        # Bounded CPU ground truth is development-only and excluded from timings.
        for start in range(0, len(queries), 16):
            q = queries[start:start+16].astype(np.float64)
            scores = np.sum(q*q, axis=1)[:, None] + base_norm[None, :] - 2*q @ base64.T
            selected = np.argpartition(scores, 99, axis=1)[:, :100]
            ordered = np.take_along_axis(selected, np.argsort(np.take_along_axis(scores, selected, axis=1), axis=1), axis=1)
            gt.extend(ordered)
        np.save(temp / "ground_truth.npy", np.asarray(gt))
        reports = {}
        for name, library in (("baseline", args.baseline), ("candidate", args.candidate)):
            if library is None:
                continue
            child_report = temp / (name + ".json")
            command = [sys.executable, str(Path(__file__).resolve()), "--_worker", "--candidate", str(library.resolve()),
                "--base-npy", str(temp / "base.npy"), "--queries-npy", str(temp / "queries.npy"),
                "--report", str(child_report), "--repeat", str(args.repeat)]
            result = subprocess.run(command, capture_output=True, text=True)
            (args.report.parent / (args.report.stem + "." + name + ".log")).write_text(result.stdout+result.stderr, encoding="utf-8")
            if result.returncode:
                raise RuntimeError(name + " 验证失败；查看对应日志，不自动重跑")
            reports[name] = json.loads(child_report.read_text(encoding="utf-8"))
        report = {"scope": "bridge_diagnostic_not_official_SQL_score", "state": "passed", "results": reports,
                  "sql_tested": False, "profiler_verified": False, "official_evaluation": "not_submitted"}
        if "baseline" in reports:
            old, new = reports["baseline"], reports["candidate"]
            report["component_build_ratio"] = old["bridge_build_plus_first_query_ms"] / new["bridge_build_plus_first_query_ms"]
            report["recall_delta"] = {str(a["k"]): b["recall"]-a["recall"] for a,b in zip(old["queries"],new["queries"])}
        args.report.write_text(json.dumps(report, indent=2), encoding="utf-8")
        print("桥接层验证结束；完整 SQL、profiler 和官方成绩仍需另行验证。")

if __name__ == "__main__":
    try:
        main()
    except Exception as exc:
        print("验证失败：" + str(exc), file=sys.stderr)
        sys.exit(1)
