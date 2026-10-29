/* TEST DOUBLE ONLY: the bridge must still work without any OpenMP symbols. */
#include "seekdb_cuvs_bridge.h"
#include <mock_sdk.h>
#include <cassert>
#include <vector>
int main()
{
  std::vector<float> base(512 * 8, 0.0f);
  void *handle = seekdb_cuvs_build(base.data(), 512, 8);
  assert(handle != nullptr);
  assert(mock_stats().last_build_omp_threads == 128);
  seekdb_cuvs_free(handle);
  auto stats = mock_stats();
  assert(!stats.resources && !stats.indexes && !stats.index_params);
  assert(!stats.search_params && !stats.views && !stats.buffers);
}
