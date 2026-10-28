# hipVS/cuVS GPU vector backend

Status: **Phase 1 implemented and review-gated** on AMD `gfx1100` with ROCm
7.2.4. This directory documents the current integration and its reproducible
validation assets. Historical feasibility experiments remain available in Git
history rather than in the product-facing tree.

The local V5 candidate described below has host-only contract coverage. The
upstream integration status above is not a claim that this candidate has passed
ROCm compilation, GPU execution, SQL integration, or performance validation.

## Scope

The backend adds optional hipVS/cuVS acceleration behind seekdb's existing
vector adaptor. It does not replace VSAG globally.

- GPU support is compiled only with `OB_BUILD_CUVS=ON`; the default is `OFF`.
- A dense L2 HNSW/HGRAPH index opts in with `WITH (lib=cuvs)`.
- `lib=vsag` indexes keep their existing CPU behavior.
- Cosine and inner-product metrics are rejected for `lib=cuvs` at DDL time.
- Filters, deletes, stale GPU indexes, and unavailable GPUs fall back to VSAG.
- `dbms_vector.batch_knn` exposes one-call batched GPU ANN for explicit batch
  workloads.

The product integration lives in:

- [`ob_vsag_adaptor.cpp`](../../src/oblib/lib/vector/ob_vsag_adaptor.cpp):
  per-index marking, buffered vectors, lazy CAGRA build/search, freshness and
  safety fallback, trace points, and batch entry points.
- [`ob_plugin_vector_index_adaptor.cpp`](../../src/observer/vector_index/ob_plugin_vector_index_adaptor.cpp):
  maps declarative `lib=cuvs` indexes to the adaptor handle.
- [`ob_vector_index_util.cpp`](../../src/observer/vector_index/ob_vector_index_util.cpp):
  validates the L2-only DDL contract.
- [`ob_dbms_vector_mysql.cpp`](../../src/pl/sys_package/ob_dbms_vector_mysql.cpp):
  implements `dbms_vector.batch_knn`.

## Bridge

seekdb links a small C ABI bridge instead of importing hipVS/cuVS C++ types into
the server. The maintained bridge source and build entry point are under
[`tools/hipvs_bridge`](../../tools/hipvs_bridge/):

```bash
tools/hipvs_bridge/build.sh /work/bridge/libseekdb_cuvs_bridge.so
```

The bridge exports:

```text
seekdb_cuvs_build
seekdb_cuvs_search
seekdb_cuvs_free
seekdb_cuvs_cagra_knn
seekdb_cuvs_serialize
seekdb_cuvs_deserialize
```

Build seekdb with the resulting library:

```bash
cmake -S . -B build_release -G "Unix Makefiles" \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DOB_ENABLE_UNITY=ON -DOB_USE_LLD=ON \
  -DOB_BUILD_CUVS=ON -DOB_BUILD_CUVS_TRACE=OFF \
  -DCUVS_BRIDGE_LIB=/work/bridge/libseekdb_cuvs_bridge.so
cmake --build build_release --target seekdb
```

For a CPU-only build, leave the defaults or pass:

```bash
./build.sh release \
  -DOB_BUILD_CUVS=OFF \
  -DOB_BUILD_CUVS_TRACE=OFF \
  --make -j64
```

## SQL usage

Per-index GPU opt-in:

```sql
CREATE TABLE items(
  id BIGINT PRIMARY KEY,
  embedding VECTOR(128),
  VECTOR INDEX idx_embedding(embedding)
    WITH (distance=l2, type=hnsw, lib=cuvs)
);
```

Explicit batch ANN writes results to a caller-created output table:

```sql
CALL dbms_vector.batch_knn(
  "items",
  "query_vectors",
  10,
  "batch_results"
);
```

See [`examples/batch_knn.sql`](examples/batch_knn.sql) for the table contract.

## Validation

The self-contained GPU smoke runner generates deterministic vectors and ground
truth; it does not use private `/work/datasets` or `/work/bench` assets:

```bash
LD_LIBRARY_PATH=/work/bridge:/opt/hipvs/lib:/opt/rocm/lib \
  docs/gpu-vector-index-hipvs-cuvs/validation/run_gpu_smoke.sh \
    --observer /path/to/trace-build/seekdb \
    --bridge /work/bridge/libseekdb_cuvs_bridge.so \
    --base-dir /tmp/seekdb-cuvs-smoke \
    --port 2981 \
    --render /dev/dri/renderD135 \
    --evidence /tmp/seekdb-cuvs-evidence
```

The runner validates:

- cuVS L2 build/serve and same-process VSAG isolation;
- non-L2 DDL rejection;
- filter, delete, and freshness fallback;
- threshold-triggered CAGRA rebuild;
- one-call `batch_knn`, row cardinality, and recall for Top-10 and Top-100;
- GPU device file descriptors and hidden-GPU fallback;
- bounded observer cleanup and closed ports.

The runner writes a machine-readable `summary.json` into its evidence directory.
Results for a specific candidate belong in that pull request's description or a
validation comment rather than in the source tree.
The no-GPU DDL contract remains covered by
[`vector_index_cuvs_ddl.test`](../../tools/deploy/mysql_test/test_suite/vector_index/t/vector_index_cuvs_ddl.test).

## V5 bridge candidate and host contract tests

This candidate is based on frozen V5 commit
`634888d9b037153fa143d2c913ba4b25503e1d62`. It retains the original six bridge
APIs and reads V5 `OBCUVS02` snapshots. New seekdb snapshots use `OBCUVS03`, with
one original FP32 dataset, the external IDs and the unchanged GPU graph.
Build parameters are dimension-aware: 128D data uses NN_DESCENT with graph
degree 128, intermediate degree 256 and 5 iterations; data above 128D uses
degree 144, intermediate degree 288 and 20 iterations. The wider graph and
larger iteration budget are selected for higher-dimensional recall. Search
uses `MULTI_CTA`, a dimension-aware floor (`itopk_size = max(fresh_default,
256, 4 * topk)` at <=128D and `max(fresh_default, 512, 4 * topk)` above 128D),
and `search_width` 4. Reusing a parameter object must not retain a larger
previous request's `itopk_size`.

Development measurements on a W7900D (ROCm 7.2.4, fixed hipVS commit, 250K
rows) compare the candidate with the unmodified V5 bridge on the same host:

| Dataset | Profile | Build | vs V5 | Recall@10 | Recall@100 |
| --- | --- | ---: | ---: | ---: | ---: |
| SIFT 250K, 128D | 128/256/5, itopk 256, MULTI_CTA | 9.02 s | 5.07x | 0.999902 | 0.999727 |
| V5, SIFT 250K, 128D | 128/256/100, itopk 512, default | 45.73 s | 1.00x | 1.00000 | 0.99999 |
| 256D random proxy | 144/288/20, itopk 512, MULTI_CTA | 16.87 s | 2.30x | 0.916016 | 0.858086 |
| V5, 256D random proxy | 128/256/100, itopk 512, default | 38.83 s | 1.00x | 0.896875 | 0.825937 |

The weighted build speedup is about 3.15x, which would saturate the 14-point
construction score if it transfers to the organizer's paired run. Single-row
bridge Top-10/Top-100 QPS was 1557/1546 vs 372/372 on SIFT and 1413/1407 vs
275/275 on the 256D proxy; the weighted query ratio is about 4.8x, far above
the 1.5x query-score cap. Real SQL QPS includes a large fixed executor cost
and is not measured yet, so the query score is not proven.

If both bridge ratios transferred unchanged, the development estimate would be
20/20. That is an upper bound: the 256D proxy is synthetic, not Hidden250K, the
host is the 16-core/64GiB development quota rather than the official
24-core/96GB configuration, and V5 build times here are slower than the
organizer's 20-27 s reference. The paired official GPU run, SQL path, VRAM and
Hidden250K recall remain required before any score claim.

The bridge reuses one 256-byte-aligned scratch allocation per handle, containing
FP32 queries, uint32 neighbor offsets and FP32 distances. A grow releases the old
allocation before allocating a larger one. Requests above the 8 MiB idle cache
bound still run, but release their scratch when finished. The bound applies only
to bridge scratch per handle, not total GPU memory or internal hipVS allocations.
Failure discards cached search state; pending scratch release is retried before
further work. Calls sharing a handle, including serialize/free, remain serialized
as in the current adaptor.

Run the production C file against host-only external API test doubles:

```bash
cmake -S unittest/hipvs_bridge -B /tmp/seekdb-bridge-host \
  -DBRIDGE_TEST_SANITIZERS=ON -DCMAKE_BUILD_TYPE=Debug
cmake --build /tmp/seekdb-bridge-host -j2
ctest --test-dir /tmp/seekdb-bridge-host --output-on-failure
/tmp/seekdb-bridge-host/hipvs_bridge_host_tests --allocation-counts
```

The native targets cover default/small cache limits, 500 changing query shapes
and inputs, byte layout, all result-copy failures, partial-create cleanup,
repeated free failures, overflow rejection, V5 parameter equivalence across
large/small top-k, and snapshot shape/failure/reload ownership. The mock snapshot
format is explicitly `HOSTMOCK`; it is not the real cuVS format. Allocation-count
mode reports calls from 100 small bridge queries only, not hipVS internal work.
`BRIDGE_TEST_SOURCE` plus `BRIDGE_TEST_LEGACY_ABI=ON` can select an unmodified V5
bridge for the allocation-count diagnostic on Linux (the compact/adaptor targets
are omitted for that ABI). The unmodified baseline's `long` DLPack shapes may require
the Linux ABI, unlike this candidate's explicit `int64_t` shapes.

### Reusable adaptor worker and result validation

The adaptor routes build, single/batch search and snapshot jobs through one
lazily created 32 MiB-stack worker. Every dispatch remains synchronous, so its
stack-owned job and vector buffers live until completion. The worker clears the
callback and argument after each call; it retains no index, graph, dataset or
result. Index destruction and per-round graph construction remain unchanged.
The same callbacks run throughout the normal lifecycle, with no benchmark-stage
or dataset detection. CPU-disabled builds do not create this worker.

Concurrent callers are serialized as the registered GPU path already was.
Creation failures leave the job unexecuted and allow retry. Reentrant dispatch
is rejected. After fork, the helper avoids inherited locks and uses the previous
per-call large-stack dispatch behavior; actual HIP/GPU use after fork still
needs platform validation. Shutdown joins the worker after the last submitted
job. Callers must finish using the object before its destruction.

The registered single-query path reuses host intermediates for top-k <= 4096;
larger requests use local vectors released on return. Caller-visible results
still use the caller's allocator and ownership rules. Before publishing results,
the adaptor verifies in-range offsets, finite distances and distinct final
external IDs. Unique offsets alone do not establish unique external IDs.
Registered batches validate all rows before publishing any result. Rejected GPU
results take the existing failure/fallback route; they do not establish that a
formal run passed the required GPU path.

CTest includes the real worker header, as well as a harness that extracts the
actual anonymous adaptor helpers and batch entry points without rewriting their
bodies. Only logging, time, allocator/filter interfaces and external cuVS APIs
are test doubles. This covers snapshot ID mapping, fresh-process reload,
malformed snapshots, stale data, filters, partial allocation failures and invalid
GPU outputs; it does not compile the complete seekdb module or execute SQL.
There is a separate CPU-disabled dispatch check.

For an explicitly host-only dispatch diagnostic:

```bash
/tmp/seekdb-bridge-host/hipvs_worker_host_tests --dispatch-benchmark
```

Its JSON measures thread dispatch, not GPU kNN or contest speedup. The optional
adaptor benchmark driver also uses CPU test doubles and the same candidate C
bridge for both frozen/candidate adaptors, isolating host adaptor overhead.
Actual benefit, GPU thread/context behavior, peak VRAM and the formal QPS/Recall
limits still require the target AMD system. The CAGRA construction settings stay
at V5 values; host diagnostics cannot establish the 14-point build speedup.

### Direct graph persistence in the construction path

The V5 wrapper stored FP32 vectors outside a cuVS file that also included them.
It first serialized graph and dataset into a temporary file, then copied that
file into the seekdb stream. The new writer exports the existing GPU graph in
chunks directly into that stream. This removes the second dataset payload and
the inner temporary file, without changing graph construction or search math.
Graph export uses at most 4 MiB of scratch for normal degrees (at least one row
for larger degrees). It never reads or reuses a graph from another cold build.

`OBCUVS03` uses the existing 32-byte wrapper layout with new magic and graph
degree in the previously reserved int32 field. Its payload is external int64
IDs, original FP32 vectors, then row-major uint32 graph edges. The graph byte
count must equal `rows * degree * 4`. Snapshot size is exactly
`32 + rows * (8 + dim * 4 + degree * 4)` bytes, with the same native byte order
as V5. Readers validate dimensions, byte counts and edge ranges before GPU use.
The candidate can read both formats; an older V5 binary cannot read `OBCUVS03`.

Two added C bridge exports implement graph transfer and restoration:
`seekdb_cuvs_copy_graph` uses the fixed library's `cuvsCagraIndexGetGraph` and
releases its DLPack view metadata after every call. `seekdb_cuvs_from_graph` uses
`cuvsCagraIndexFromArgs` with host graph and FP32 arrays, L2Expanded metric, and
the original row order. The pinned host/host constructor owns GPU copies and
synchronizes before returning. Restoration does not invoke NN-Descent or reuse
a live built handle. Neither installed hipVS sources nor libraries are changed.
Legacy standalone serialize/deserialize APIs continue to use the cuVS file.

The adaptor tests check legacy-to-compact migration, byte-identical compact
round trips, more than one graph chunk, external IDs, corrupt edge rejection,
partial API failures, view cleanup, failed stream writes and fresh-process
reload. Those tests use an explicit CPU double for cuVS; they cannot prove GPU
transfer behavior, SQL persistence, Recall, resource limits or build speedup.
The serialize log separates build and persistence durations for later profiling.

### GPU bridge and fresh-process snapshot probe

The pure-standard-library probe can exercise a real GPU bridge before a full
seekdb build. Use the same GPU, shape, generated FP32 data and seed for V5 and the
candidate:

```bash
python3 docs/gpu-vector-index-hipvs-cuvs/validation/probe_bridge.py \
  --bridge /workspace/bridge/baseline/libseekdb_cuvs_bridge.so \
  --output /workspace/evidence/probe-baseline.json
python3 docs/gpu-vector-index-hipvs-cuvs/validation/probe_bridge.py \
  --bridge /workspace/bridge/candidate/libseekdb_cuvs_bridge.so \
  --snapshot-format compact \
  --baseline-report /workspace/evidence/probe-baseline.json \
  --output /workspace/evidence/probe-candidate.json
```

Each probe validates changing batches and top-k, unique/legal IDs and returned
FP32 squared-L2 distances, writes a snapshot, releases the original handle, and
launches a separate process to reload/query it. GPU mode requires observed device
FDs and loaded hipVS libraries in both processes. Built and reloaded Recall are
compared to the matching baseline reports with a 0.005 regression limit on this
small generated dataset. Timing fields are diagnostic only.

The generated-data Recall@10 floor of 0.75 is a development smoke threshold. It
does not replace formal SIFT250K/Hidden250K Recall requirements, the official
4096 single-row SQL query workload, GPU profiling, VRAM checks, or cold-start
measurements. A bridge reload also does not validate SQL restart/ID mapping.
Run the upstream `run_gpu_smoke.sh` and the separate
[`run_ddl_persistence_smoke.sh`](validation/run_ddl_persistence_smoke.sh) on the
real V5 deployment before accepting SQL lifecycle behavior.

CTest invokes this probe against an explicitly fake backend when Python 3 is
available. `--host-test` labels results as `host_contract` and always records
`gpu_execution_observed=false`; cloud workflows never enable that option.
Passing host tests or C API declaration syntax checks does not verify the actual
ROCm headers/runtime, real GPU snapshots, Recall, SQL, or speed.

## Current limitations

- Phase 1 supports dense float32 L2 indexes only.
- GPU graphs, IDs and FP32 datasets are persisted; the candidate reads legacy
  and compact snapshots and requires real SQL restart validation in addition
  to bridge-level tests.
- The explicit batch API rebuilds its CAGRA index per call.
- GPU validation is manual because upstream CI has no compatible GPU runner.
- Multi-GPU and long-duration coverage remain out of scope for this phase.
