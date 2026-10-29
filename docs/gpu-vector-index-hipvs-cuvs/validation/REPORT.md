# AMD fixed-configuration validation report

2026-10-29, Asia/Shanghai. **Development validation passed. Official Hidden and gpu_path acceptance remain unverified until platform feedback.**

Implementation commit: `45e4cc67fd601a0dd8d3ffd50434b9dd9b922a8e`; frozen V5: `634888d9b037153fa143d2c913ba4b25503e1d62`. Subsequent report commits change documentation only.

## Defect and fix

Under ROCm 7.2.4 rocprofv3, startup libraries increase static TLS. GDB reproduced a 228352-byte caller-supplied service stack below libc’s 267456-byte minimum, with pthread_create returning EINVAL before SQL readiness. Frozen V5 and the previous candidate both reproduce this local startup defect. A bridge-only probe does not cover server startup. This does not establish the sole cause of the organizer’s unpublished gpu_path failure.

The Linux thread runtime retries only pthread_create EINVAL with bounded doubling up to 8 MiB. Successful original sizes are preserved; other errors retain failure behavior. No profiler, dataset or evaluation-phase detection is added. CAGRA construction/search, SQL interfaces and snapshot algorithms are unchanged from R12. A real static-TLS regression covers EINVAL recovery, ownership, ENOMEM, EAGAIN and retry bounds.

## Configuration

Both complete V5 and candidate were rebuilt through the published bridge/CMake commands, with RelWithDebInfo, UNITY/LLD/CUVS ON and CUVS_TRACE OFF. ROCm 7.2.4, GCC 13.3.0 available, CMake 3.31.10 and Rust 1.97.1; the unmodified V5 CMake entry actually selects its frozen Clang 17.0.6/devtools. hipVS stays at f96a663d0a4441d6f5344bd3ef552b71ae7b370b. No production build dependency or protected build input is changed.

The W7900D development instance has a 16-CPU quota and 64 GiB, below the official 24 CPU/96 GB evaluation allocation. OMP/OpenBLAS use 8 threads. Host page cache is not evicted. Paired measurements and the final CPU comparison run without concurrent task-owned compilation.

Each fresh run loads 250K rows before CREATE. SQL uses FP32/L2, m=16, ef_construction=200 and **ef_search=64**. Nine significant decimal digits preserve input FP32 bits. Each k uses 4096 separate ordinary SQL requests; build timing covers CREATE through the first legal query. Independent FP64 L2 truth is computed from exactly those FP32 inputs. NYTimes selects the first 250K nonzero rows with original row IDs, as an explicit public proxy; it is not official Hidden data.

## Three alternating pairs per dataset

Times are medians in seconds. Speedups are geometric means of same-round pairs, weighted 0.4/0.6 across datasets. The first candidate round also repeats all queries after restart.

| Public dataset | V5 build + first SQL | Candidate | Build speedup | Query speedup |
| --- | ---: | ---: | ---: | ---: |
| sift | 22.814 | 4.712 | 4.841x | 8.900x |
| nytimes_nonzero | 27.399 | 6.525 | 4.180x | 5.218x |

Weighted build speedup: **4.433x**. Weighted query speedup: **6.460x**. No contest score is inferred.

| Dataset / version | Recall@10 range | Recall@100 range | Median QPS@10 / @100 | Median P95 ms@10 / @100 |
| --- | --- | --- | ---: | ---: |
| sift / v5 | 0.999927–0.999976 | 0.999968–0.999976 | 138.0 / 130.5 | 7.928 / 8.411 |
| sift / candidate | 0.999927–0.999951 | 0.999707–0.999734 | 1817.4 / 794.6 | 0.574 / 1.326 |
| nytimes_nonzero / v5 | 0.983667–0.984302 | 0.982336–0.982686 | 118.8 / 111.6 | 9.137 / 9.667 |
| nytimes_nonzero / candidate | 0.986719–0.986914 | 0.998923–0.998933 | 718.8 / 494.3 | 1.422 / 2.108 |

All six absolute/relative recall, per-dataset geometric QPS >=0.90, restart and sampled VRAM <=1.25x checks pass. Worst same-round recall change: -0.000264. Independent rereading of ID files checks 147,968 single-row requests for cardinality, membership, uniqueness and recall.

## GPU path evidence

The same final TRACE=OFF binaries are profiled for all 4096 Top-10/100 queries, including fresh build and restart. Raw HIP/kernel/copy/allocation CSV files are retained.

| Dataset | NN-Descent build kernels | Initial / reload search kernels | Reload build kernels | Peak SDK GPU allocations |
| --- | ---: | ---: | ---: | ---: |
| sift | 18 | 8193 / 8192 | 0 | 202.117 MB |
| nytimes_nonzero | 12 | 8193 / 8192 | 0 | 363.264 MB |

Total CAGRA search dispatches: **32,770**. All captured runs have zero logged VSAG fallback builds or GPU build failures. Snapshot reload issues no NN-Descent build kernels. GPU free events without agent IDs are matched by address; allocation start/free end and allocation-first ordering at equal timestamps give a conservative SDK allocation peak. No unknown allocation operation or address overlap is present.

V5 stops with _Exit, bypassing profiler atexit. The collection harness requests profiler termination, requires explicit completed finalization, then requests service stop if still alive. SDK signal chaining can terminate after the completed trace; that status is recorded separately from a normal exit. Segfault, missing finalization, incomplete allocation evidence or forced SIGKILL fail the check. Production algorithm code is unchanged by this collection protocol.

## CPU/GPU construction and regression

CPU uses lib=vsag with the same 250K FP32 data, m/ef settings and offline CREATE-to-first-query boundary. Each dataset has one fresh, isolated CPU build plus Top-10/100 legal-query and restart checks; GPU comparison uses the median of three fresh builds. These ratios are development measurements, not the official GPU-V5 score baseline.

| Dataset | CPU build + first SQL (s) | GPU median (s) | CPU/GPU ratio |
| --- | ---: | ---: | ---: |
| sift | 83.665 | 4.712 | 17.757x |
| nytimes_nonzero | 166.558 | 6.525 | 25.527x |

- ASan+UBSan host suite: 9/9, including real Linux TLS recovery. Validation numerical/CSV contracts: 2/2.
- Product GPU smoke: 12/12, using a separate TRACE=ON diagnostic server with the same production code.
- Final TRACE=OFF SQL edges pass: finite values above FP16 range, 250K without explicit primary key (snapshot complete before CREATE return), randomized insertion, negative/large IDs, NULL vectors and a 129-D tail batch, before/after restart.
- A preliminary edge restart failed because this invocation’s diagnostic stores filled the test disk. Only stopped disposable stores were removed; logs remain. The fresh retry passes. Failed profiler preflights remain diagnostic history and are excluded from passing results.

## Resource scope, identities and limits

The largest sum of four paired run wall times in a development round, including loading, queries and scheduled restart checks, is 400.5s. SDK allocation events peak at 363.264 MB, below 45 GB in these runs. Observer HWM and physical board VRAM are additionally sampled every 20 ms. These samples and SDK allocation events do not certify every physical allocation or the formal baseline-relative allocator gate; frozen V5’s profiler startup defect prevents an unmodified full-server profiler baseline here.

Candidate server SHA256: `a2b0c411080493b58c71febf583ec8320a963d76f1b13fd6ab896ad32bafbad1`.
Candidate bridge SHA256: `320963055a49b053754ea43cb21dc8227d8829dbbeb891ecb314182a55d5ebfc`.
Frozen V5 server SHA256: `cb72efb469e03facba9ca2c7be48a2a0c189f4588995c53a516bdad543481f6f`.
Frozen V5 bridge SHA256: `478865db72db6aacd88b8ba54220962d6ddd3450bd1d0599e2d8939b7bc80fee`.

All 37 changed files in implementation commit 45e4cc67 match the tested remote source. Inputs and outputs carry SHA256 manifests. Retained evidence includes complete results/latencies/IDs, server logs, raw profiler files, CMake caches, actual compiler selection and binary/runtime-library hashes. No credentials are included.

Machine-readable measurements and input identities: [results-20261029.json](results-20261029.json).

Reproduce with [README.md](README.md), [datasets.example.json](datasets.example.json) and [verify_official_sql.py](verify_official_sql.py). Official Hidden recall, the unpublished gpu_path gate, official resource measurements and final score require platform feedback.
