# hipVS/cuVS GPU vector backend

## 当前参赛版本：2026-10-29 组合优化第二轮

当前分支在 V5 冻结基线上组合线程/显存复用、DDL 批量输入、窄条件消除排序、
仅限稠密 L2 GPU 新建索引的并发辅助表、图快照直写和严格无损的 FP16 存储。
当前版本与验证边界见 `contest/COMBINED_ITERATION2_V5.md`；完整 SQL GPU profiler 的128/256维建图、搜索和重载已在开发环境通过。
`contest/COMBINED_V5.md` 保留上一轮的历史记录。
以下 Phase 1 部分是历史接入说明；通用构建示例不能替代赛事固定的 CMake 命令。


Status: **Phase 1 implemented and review-gated** on AMD `gfx1100` with ROCm
7.2.4. This directory documents the current integration and its reproducible
validation assets. Historical feasibility experiments remain available in Git
history rather than in the product-facing tree.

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
seekdb_cuvs_serialize / seekdb_cuvs_deserialize
seekdb_cuvs_serialize_graph / seekdb_cuvs_deserialize_graph
seekdb_cuvs_copy_graph / seekdb_cuvs_from_graph
```

Build seekdb with the resulting library:

```bash
./build.sh release \
  -DOB_BUILD_CUVS=ON \
  -DOB_BUILD_CUVS_TRACE=OFF \
  -DCUVS_BRIDGE_LIB=/work/bridge/libseekdb_cuvs_bridge.so \
  --make -j64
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

## Current limitations

- Phase 1 supports dense float32 L2 indexes only.
- V5 offline DDL persists the GPU graph and original FP32 semantics; reload imports
  the saved graph without rebuilding. Process-local lazy build remains a dynamic path.
- The explicit batch API rebuilds its CAGRA index per call.
- GPU validation is manual because upstream CI has no compatible GPU runner.
- Multi-GPU and long-duration validation remain outside current coverage;
  snapshot reload is exercised by the V5 SQL development regressions.


## 2026-10-28：V5 本地优化候选

本工作区的候选基于冻结 V5 `634888d9b037153fa143d2c913ba4b25503e1d62`，不是旧 V1 提交。
新增大栈线程复用、索引内查询工作区复用，以及保留原始 FP32 向量的 `OBCUVS03` 紧凑图快照；新 reader 仍可读取 V5 `OBCUVS02`。

- 交付入口：仓库根目录 `AMD_SUBMISSION.md`。
- 设计：`contest/IMPLEMENTATION_V5.md`。
- 验证分层和未完成项：`contest/BENCHMARK_REPORT_V5.md`。
- 固定离线构建命令：`contest/build_v5.sh`。
- 无 GPU 检查：`tools/hipvs_bridge/tests/run_local_checks.py`。
- 实际 GPU 桥接层诊断：`tools/hipvs_bridge/tests/validate_gpu.py`。

上文既有基线实验记录不等于本候选的实测。没有实际 GPU、完整 SQL 和官方同轮评测结果前，不宣称通过硬门槛或取得加速分。

## 2026-10-29 V5 在线验证更新

已完成真实 Radeon bridge 编译、seekdb 基线全量/候选增量编译和两组 250K 合成 FP32 完整 SQL 自测。查询提速约 1.92× / 1.83×，但构建耗时增加约 4.44% / 5.44%；尚不是官方 SIFT/Hidden 成绩。详见 [V5 验证与性能报告](contest/BENCHMARK_REPORT_V5.md) 和 [结构化验证结果](contest/VALIDATION_V5_20261029.json)。
