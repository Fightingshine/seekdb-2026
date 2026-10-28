#!/usr/bin/env python3
"""Compile the real GPU adaptor helpers without the rest of seekdb.

Only logging, allocator, filter and time interfaces are host test doubles.
The anonymous helper section and batch entry points are extracted verbatim.
The production C bridge is linked to the explicit CPU-only cuVS test double.
This is not SQL/seekdb integration or GPU validation.
"""
import argparse
from pathlib import Path

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--source', type=Path, required=True)
parser.add_argument('--output', type=Path, required=True)
parser.add_argument('--driver', default='test_adaptor.inc', choices=('test_adaptor.inc', 'benchmark_adaptor.inc'))
args = parser.parse_args()
source = args.source.read_text()
start = source.index('namespace {\nstruct ObCuvsEntry')
end = source.index('}  // anonymous namespace', start) + len('}  // anonymous namespace')
batch_start = source.index('long cuvs_knn_search_batch(')
batch_end = source.index('// [hipVS/cuVS] Per-index opt-in hooks', batch_start)
prefix = r'''
#include "seekdb_cuvs_bridge.h"
#include "mock_control.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <vector>
#include <pthread.h>
#include <unistd.h>
#include <fstream>
#include <sys/wait.h>
static std::atomic<int> adaptor_thread_creations{0};
[[maybe_unused]] static int adaptor_create_thread(pthread_t *thread, const pthread_attr_t *attr,
                                 void *(*entry)(void *), void *arg) {
  int rc = ::pthread_create(thread, attr, entry, arg);
  if (!rc) ++adaptor_thread_creations;
  return rc;
}
// Instrument the real worker's pthread creation without replacing its behavior.
#define pthread_create adaptor_create_thread
#include "cuvs_worker.h"
using oceanbase::common::obvsag::CuvsWorker;
namespace vsag {
class Allocator {
public:
  int live = 0;
  int fail_after = -1;
  void *Allocate(std::size_t bytes) {
    if (fail_after == 0) return nullptr;
    if (fail_after > 0) --fail_after;
    void *result = std::malloc(bytes);
    if (result) ++live;
    return result;
  }
  void Deallocate(void *pointer) { if (pointer) { --live; std::free(pointer); } }
};
}
class FilterInterface { public: virtual ~FilterInterface() = default; virtual bool test(int64_t) = 0; };
class ObTimeUtility {
public: static int64_t current_time() {
 return std::chrono::duration_cast<std::chrono::microseconds>(
  std::chrono::steady_clock::now().time_since_epoch()).count();
}
};
template <typename... Args> void host_log(Args&&...) {}
#define K(x) (x)
#define KP(x) (x)
#define LOG_WARN(...) host_log(__VA_ARGS__)
#define LOG_INFO(...) host_log(__VA_ARGS__)
constexpr int OB_SUCCESS = 0;
constexpr int OB_ERR_VSAG_RETURN_ERROR = -1;
constexpr int OB_ERR_UNEXPECTED = -2;
'''
# No code rewriting: any changed helper body must be compiled by this harness.
args.output.parent.mkdir(parents=True, exist_ok=True)
args.output.write_text(prefix + '\n' + source[start:end] + '\n' + source[batch_start:batch_end]
                       + '\n#include "' + args.driver + '"\n')
