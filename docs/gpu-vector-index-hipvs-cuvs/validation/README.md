# Official SQL development reproduction

The organizer's [AMD task](https://oceanbase.yuque.com/org-wiki-obtech-vh7w9r/hc3pio/seebnbaoxot1b0tb)
fixes `ef_search=64`, FP32/L2 SQL and Top-10/100 requests sent individually.
`verify_official_sql.py` prepares identity-preserving FP32 input, computes
independent FP64 L2 ground truth, and runs fresh SQL indexes. Its results are
explicitly development validation. Public NYTimes is a high-dimensional proxy,
not the organizer's Hidden dataset.

The driver needs Python 3.9+, NumPy, h5py, PyMySQL, a MySQL client, Linux and
ROCm 7.2.4. These are external validation tools; the production build adds no
online dependencies. Use the contest's frozen dependency tree and read-only
hipVS at `f96a663d0a4441d6f5344bd3ef552b71ae7b370b`.

## Build both versions

Use separate clean V5 and candidate checkouts, with the same frozen dependencies.
For each checkout, run the published commands, substituting an absolute output
path for `BRIDGE`:

```bash
export BRIDGE=/absolute/output/bridge/libseekdb_cuvs_bridge.so
HIPVS_ROOT=/opt/hipvs ROCM_ROOT=/opt/rocm tools/hipvs_bridge/build.sh "$BRIDGE"
cmake -S . -B build_release -G "Unix Makefiles" \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DOB_ENABLE_UNITY=ON -DOB_USE_LLD=ON \
  -DOB_BUILD_CUVS=ON -DOB_BUILD_CUVS_TRACE=OFF -DCUVS_BRIDGE_LIB="$BRIDGE"
cmake --build build_release --target seekdb
```

The baseline is the whole frozen V5 source at
`634888d9b037153fa143d2c913ba4b25503e1d62`, including its original bridge.
Record source, server and bridge hashes. Do not substitute an old bridge into a
new server and call it frozen V5. V5's CMake defaults to its bundled Clang 17;
GCC 13.3 is an environment component and is not a reason to override the
published CMake command. Record the actual CMake compiler selection.

## Prepare inputs

Copy `datasets.example.json`, replace source paths, and run:

```bash
export OMP_NUM_THREADS=8 OPENBLAS_NUM_THREADS=8
python3 docs/gpu-vector-index-hipvs-cuvs/validation/verify_official_sql.py \
  --mode prepare --datasets /absolute/datasets.json --output /absolute/prepared
```

Nine significant decimal digits preserve FP32 values, including signed zero.
Preparation retains original row IDs, writes data hashes, and computes L2 truth
from the exact selected FP32 values. The public NYTimes configuration excludes
zero vectors to remove its large zero-vector tie cluster; this is an explicitly
selected development proxy and is never represented as unmodified Hidden data.

## Paired performance and correctness

Replace absolute paths below; each output directory must be new. No other build
or benchmark should run concurrently with measured performance pairs.

```bash
python3 docs/gpu-vector-index-hipvs-cuvs/validation/verify_official_sql.py \
  --mode paired --datasets /absolute/prepared/prepared.json \
  --output /absolute/results/paired --rounds 3 --queries 4096 \
  --baseline-observer /absolute/v5/seekdb \
  --baseline-bridge /absolute/v5/bridge/libseekdb_cuvs_bridge.so \
  --candidate-observer /absolute/candidate/seekdb \
  --candidate-bridge /absolute/candidate/bridge/libseekdb_cuvs_bridge.so \
  --vram-sysfs /sys/class/drm/card1/device/mem_info_vram_used
```

Each run creates a new server process, database directory and graph, with 250K
rows loaded before CREATE. Build timing ends after the first legal approximate
query; all 4096 queries run separately for each k. Pairs alternate execution
order. The first candidate round also restarts the server and repeats all
queries. Checks cover legal unique IDs, absolute/relative recall, per-dataset
geometric QPS ratio and sampled VRAM ratio. Logs, returned IDs, latencies,
commands, loaded library paths and binary/input hashes are retained.

## GPU path and CPU functionality

Use the same TRACE=OFF candidate binaries as in the paired run:

```bash
python3 docs/gpu-vector-index-hipvs-cuvs/validation/verify_official_sql.py \
  --mode profile --datasets /absolute/prepared/prepared.json \
  --output /absolute/results/profile --queries 4096 \
  --candidate-observer /absolute/candidate/seekdb \
  --candidate-bridge /absolute/candidate/bridge/libseekdb_cuvs_bridge.so \
  --vram-sysfs /sys/class/drm/card1/device/mem_info_vram_used
python3 docs/gpu-vector-index-hipvs-cuvs/validation/verify_official_sql.py \
  --mode cpu --datasets /absolute/prepared/prepared.json \
  --output /absolute/results/cpu --cpu-queries 64 \
  --candidate-observer /absolute/candidate/seekdb \
  --candidate-bridge /absolute/candidate/bridge/libseekdb_cuvs_bridge.so \
  --vram-sysfs /sys/class/drm/card1/device/mem_info_vram_used
```

Profile mode uses rocprofv3 HIP, kernel, memory-copy and allocation traces. It
requires NN-Descent build kernels and a CAGRA search kernel for every request;
reload requires GPU searches and zero rebuild kernels. It also rejects logged
CPU fallback or GPU build failure. The CSV parser matches agent-less free
records by address, and uses allocation start/free end for a conservative live
allocation peak. Raw traces remain available for independent verification.

The harness blocks SIGUSR1 before exec so library-created threads inherit the
service signal mask. V5's normal stop uses `_Exit`, which skips profiler atexit
callbacks. Profile mode therefore requests rocprof termination, requires an
explicit completed-finalization log, and then sends the service stop signal if
needed. Timeout/SIGKILL is a failure. Shutdown method and exit status are saved. SDK signal-handler chaining can
terminate the process by signal after completed profiling; that is recorded as
signal termination, not normal service exit. Segfault or SIGKILL still fails.
This collection protocol changes no production algorithm. CPU mode uses
`lib=vsag` for full-size offline indexes, legal SQL queries and restart checks.

## Interpretation limits

A local PASS cannot certify the unavailable Hidden data or unpublished GPU gate.
Whole-board VRAM and observer RSS use 20 ms samples; allocator traces cover SDK
GPU allocation events, not all physical memory. Host page cache is not evicted.
The machine's actual CPU/memory quotas and toolchain are written to the manifest.
Use the official environment for final acceptance. TRACE=ON product smoke tests
are separate diagnostics and do not replace TRACE=OFF performance results.
