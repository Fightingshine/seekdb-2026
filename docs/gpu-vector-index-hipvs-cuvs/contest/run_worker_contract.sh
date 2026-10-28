#!/usr/bin/env bash
# Optional future validation. This script was not run for this submission.
set -Eeuo pipefail
SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd "$SCRIPT_DIR/../../.." && pwd)
BINARY=$(mktemp "${TMPDIR:-/tmp}/seekdb-cuvs-worker.XXXXXX")
trap 'rm -f -- "$BINARY"' EXIT
"${CXX:-c++}" -std=c++20 -O2 -pthread -I"$ROOT/src/oblib" \
  "$SCRIPT_DIR/worker_contract.cpp" -o "$BINARY"
"$BINARY"
