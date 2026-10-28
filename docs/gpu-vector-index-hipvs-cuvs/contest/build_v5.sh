#!/usr/bin/env bash
# Match the official offline V5 commands exactly; do not add cmake options.
set -Eeuo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)
OUTPUT=${1:?usage: bash docs/gpu-vector-index-hipvs-cuvs/contest/build_v5.sh /absolute/output}
[[ "$OUTPUT" = /* ]] || { echo "output directory must be absolute" >&2; exit 2; }
mkdir -p "$OUTPUT"
cd "$ROOT"
HIPVS_ROOT=/opt/hipvs ROCM_ROOT=/opt/rocm \
  tools/hipvs_bridge/build.sh "$OUTPUT/libseekdb_cuvs_bridge.so"
cmake -S . -B build_release -G "Unix Makefiles" \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DOB_ENABLE_UNITY=ON \
  -DOB_USE_LLD=ON \
  -DOB_BUILD_CUVS=ON \
  -DOB_BUILD_CUVS_TRACE=OFF \
  -DCUVS_BRIDGE_LIB="$OUTPUT/libseekdb_cuvs_bridge.so"
cmake --build build_release --target seekdb
