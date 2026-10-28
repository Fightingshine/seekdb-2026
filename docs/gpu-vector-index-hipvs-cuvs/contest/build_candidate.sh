#!/usr/bin/env bash
# Build only. Does not start seekdb, execute SQL, run tests or submit a score.
set -Eeuo pipefail
SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd "$SCRIPT_DIR/../../.." && pwd)
BASE=08c76418a8e1fef3c1aae83010658ff56a4faa57
ARTIFACTS=${AMD_ARTIFACT_DIR:-"$ROOT/.amd-artifacts"}
JOBS=${JOBS:-4}
[[ "$JOBS" =~ ^[1-9][0-9]*$ ]] || { echo "JOBS 必须是正整数" >&2; exit 2; }
git -C "$ROOT" merge-base --is-ancestor "$BASE" HEAD || {
  echo "当前代码不是比赛冻结基线的后代，拒绝构建" >&2; exit 2;
}
HIPVS_ROOT=${HIPVS_ROOT:-/opt/hipvs}
ROCM_ROOT=${ROCM_ROOT:-/opt/rocm}
export HIPVS_ROOT ROCM_ROOT
[[ -f "$HIPVS_ROOT/include/cuvs/neighbors/cagra.h" ]] || {
  echo "缺少比赛环境的 hipVS 头文件；请使用官方镜像，不自动替换版本" >&2; exit 2;
}
mkdir -p "$ARTIFACTS"
ARTIFACTS=$(cd "$ARTIFACTS" && pwd)
BRIDGE="$ROOT/build_release/hipvs_bridge/libseekdb_cuvs_bridge_candidate.so"
cd "$ROOT"
# Deliberately keep tracing disabled in the performance candidate.
bash "$ROOT/build.sh" release \
  -DOB_BUILD_CUVS=ON -DOB_BUILD_CUVS_TRACE=OFF \
  -DSEEKDB_BUILD_CUVS_BRIDGE_FROM_SOURCE=ON \
  "-DHIPVS_ROOT=$HIPVS_ROOT" "-DROCM_ROOT=$ROCM_ROOT" \
  --make "-j$JOBS" \
  2>&1 | tee "$ARTIFACTS/seekdb-build.log"
{
  printf 'base_commit=%s\n' "$BASE"
  printf 'head_commit=%s\n' "$(git rev-parse HEAD)"
  printf 'tests=not_run\n'
  printf 'gpu_runtime_validation=not_run\n'
  printf 'performance_validation=not_run\n'
  printf 'bridge=%s\n' "$BRIDGE"
  printf 'hipvs_root=%s\n' "$HIPVS_ROOT"
  printf 'rocm_root=%s\n' "$ROCM_ROOT"
  if ! git diff --quiet HEAD --; then printf 'working_tree=modified\n'; fi
  git ls-files --others --exclude-standard | sed 's/^/untracked=/'
} > "$ARTIFACTS/build-provenance.txt"
echo "仅完成源码构建；没有运行数据库、测试、性能基准或提测。"
echo "构建日志与版本记录：$ARTIFACTS"
