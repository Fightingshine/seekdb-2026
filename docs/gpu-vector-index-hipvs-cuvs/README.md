# hipVS/cuVS GPU vector backend

Status: **Phase 1 implemented and review-gated** on AMD `gfx1100` with ROCm
7.2.4. This directory documents the current integration and its reproducible
validation assets. Historical feasibility experiments remain available in Git
history rather than in the product-facing tree.

The current development candidate uses a joint build/search budget. For dimensions
up to 128 it builds a 32/64-degree NN-Descent graph with at most 5 iterations;
higher dimensions use 64/64 degrees and at most 3 iterations. MULTI_CTA
search keeps at least 512/16384 intermediate candidates respectively, or four
times top-k when larger, while respecting a larger library default. This
frontier is recomputed per request rather than inherited from a preceding query.

New snapshots use the OBCUVS04 FP16 payload only when every finite FP32 component
round-trips bit-for-bit, including signed zero. Other inputs use the OBCUVS03
FP32 payload. Both preserve the existing graph and external IDs; OBCUVS02/03/04
remain readable. Previously written lossy OBCUVS04 data cannot recover discarded
precision. The precision guarantee applies to newly written snapshots.

Public-data development measurements do not certify the organizer's Hidden
dataset or constitute a platform score. Benchmarks must include full frozen V5
and fresh candidate builds, the first SQL query, and single-row Recall@10/@100.
Report exact-distance ties separately instead of attributing arbitrary tied-ID
differences entirely to graph quality.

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
seekdb_cuvs_copy_graph
seekdb_cuvs_from_graph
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

## Official SQL reproduction and profiler startup

The official SQL uses `ef_search=64`, FP32 L2 inputs, and one ordinary SQL
request per query. The complete reproduction driver, data preparation and
limitations are documented in [validation/README.md](validation/README.md).
Older development measurements with `ef_search=200` or TRACE compiled ON are
not measurements of that fixed configuration.

Linux service threads use caller-allocated stacks. Static TLS from libraries
loaded at startup can make a previously sufficient stack fail
`pthread_create` with `EINVAL`; this was reproduced with ROCm 7.2.4 rocprofv3.
The thread runtime now retries only that error with bounded stack growth up to
8 MiB, keeping successful original stack sizes unchanged. It does not inspect
profiler state, environment names, datasets or evaluation phases, and does not
change GPU construction/search callbacks. Other pthread errors retain their
normal failure behavior. A Linux test reproduces the libc failure using real
static TLS and checks allocation ownership and retry limits.

Development kernel traces and passing public-data checks do not certify the
organizer's `gpu_path` gate or Hidden dataset. The platform result is the
acceptance criterion. The implementation and public-data test results belong
in the accompanying [validation report](validation/REPORT.md).

## V5 bridge candidate and host contract tests

This candidate is based on frozen V5 commit
`634888d9b037153fa143d2c913ba4b25503e1d62`. It retains the original six bridge
APIs and reads V5 `OBCUVS02` snapshots. The two graph-copy/restore exports
support compact snapshots without duplicate FP32 payloads or an intermediate
cuVS snapshot file. The current graph/search profiles and exact snapshot
encoding rule are described above.

Benchmark each new graph independently. SQL construction includes scanning,
auxiliary DDL, transfers, graph creation, snapshot writing, and the first query.
Bridge-only speedups omit those fixed costs. Use alternating same-environment
pairs, and bind source plus observer/bridge binary hashes to the results. A
public development proxy cannot certify Hidden recall or a contest score.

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
repeated free failures, overflow rejection, dimension boundaries and parameter resets across
large/small top-k, and snapshot shape/failure/reload ownership. The adaptor tests
verify fractional values, FP16 underflow/overflow, and signed-zero preservation. The mock snapshot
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
limits require target-system measurements. The current CAGRA settings differ
from V5 as documented above; host diagnostics do not establish a contest score.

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
