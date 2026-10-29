/* TEST ONLY: executable OpenMP exports must not shadow the SDK's runtime. */
#include "seekdb_cuvs_bridge.h"
#include <mock_sdk.h>
#include <cassert>
#include <dlfcn.h>
#include <vector>
int main()
{
  void *runtime = dlopen("libomp.so", RTLD_NOW | RTLD_LOCAL);
  assert(runtime != nullptr);
  auto runtime_get = reinterpret_cast<int (*)()>(dlsym(runtime, "omp_get_max_threads"));
  auto runtime_set = reinterpret_cast<void (*)(int)>(dlsym(runtime, "omp_set_num_threads"));
  assert(runtime_get && runtime_set);
  runtime_set(128); omp_set_num_threads(64);
  std::vector<float> base(512 * 8, 0.0f);
  void *handle = seekdb_cuvs_build(base.data(), 512, 8);
  assert(handle != nullptr);
  assert(mock_stats().last_build_omp_threads <= 12);
  assert(runtime_get() == 128 && omp_get_max_threads() == 64);
  seekdb_cuvs_free(handle);
  mock_fail_once("build");
  assert(seekdb_cuvs_build(base.data(), 512, 8) == nullptr);
  assert(runtime_get() == 128 && omp_get_max_threads() == 64);
  auto stats = mock_stats();
  assert(!stats.resources && !stats.indexes && !stats.index_params);
  assert(!stats.search_params && !stats.views && !stats.buffers);
  dlclose(runtime);
}
