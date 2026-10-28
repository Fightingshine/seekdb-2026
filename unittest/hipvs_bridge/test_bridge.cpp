#include "mock_control.h"
#include "seekdb_cuvs_bridge.h"
#include <cuvs/neighbors/cagra.h>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <stdexcept>
#include <vector>
#include <unistd.h>

#define CHECK(condition) do { if (!(condition)) { \
  std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #condition); std::exit(1); \
} } while (false)

namespace {
const float base[] = {0,0,0, 10,0,0, 0,10,0, 0,0,10, 20,0,0};
const float query[] = {9,0,0};
struct Index {
  void* handle = seekdb_cuvs_build(base, 5, 3);
  Index() { CHECK(handle); }
  ~Index() { seekdb_cuvs_free(handle); }
  Index(const Index&) = delete;
  Index& operator=(const Index&) = delete;
};
void no_leaks()
{
  const auto s = mock_stats();
  CHECK(!s.resources && !s.index_params && !s.indexes && !s.search_params
        && !s.live_allocations && !s.live_bytes && !s.graph_views);
}
void search(void* handle, long nq = 1, long k = 2, bool distances = true, int rotation = 0)
{
  std::vector<float> queries;
  for (long q = 0; q < nq; ++q) {
    const int axis = (rotation + q) % 3;
    for (int col = 0; col < 3; ++col) queries.push_back(col == axis ? 9.0f : 0.0f);
  }
  std::vector<unsigned> ids(nq * k, UINT_MAX);
  std::vector<float> output(nq * k, -1);
  CHECK(seekdb_cuvs_search(handle, queries.data(), nq, k, ids.data(),
                          distances ? output.data() : nullptr) == 0);
  // Known exact L2 order for this fixture, used only to test bridge byte layout.
  const unsigned expected_ids[3][5] = {{1,0,4,2,3}, {2,0,1,3,4}, {3,0,1,2,4}};
  const float expected_distance[3][5] = {{1,81,121,181,181}, {1,81,181,181,481}, {1,81,181,181,481}};
  for (long q = 0; q < nq; ++q) for (long rank = 0; rank < k; ++rank) {
    const int axis = (rotation + q) % 3;
    CHECK(ids[q * k + rank] == expected_ids[axis][rank]);
    CHECK(!distances || output[q * k + rank] == expected_distance[axis][rank]);
  }
}
void reuse_and_resize()
{
  mock_reset();
  {
    Index index;
    for (int n = 0; n < 100; ++n) search(index.handle);
    auto s = mock_stats();
    CHECK(s.allocations == 1 && s.frees == 0 && s.search_param_creates == 1);
    CHECK(s.searches == 100 && s.builds == 1);
    search(index.handle, 17, 3);
    s = mock_stats();
    CHECK(s.allocations == 2 && s.frees == 1 && s.peak_allocations == 1);
    search(index.handle, 1, 1);
    search(index.handle, 2, 2, false);
    CHECK(mock_stats().allocations == 2 && mock_stats().search_param_creates == 1);
  }
  no_leaks();
  CHECK(mock_stats().frees == 2);
}
void independent_handles_and_oneshot()
{
  mock_reset();
  {
    Index first;
    {
      Index second;
      search(first.handle); search(second.handle, 2, 5);
      CHECK(mock_stats().live_allocations == 2);
    }
    search(first.handle);
    CHECK(mock_stats().live_allocations == 1);
  }
  no_leaks(); mock_reset();
  unsigned ids[2] = {UINT_MAX, UINT_MAX};
  CHECK(seekdb_cuvs_cagra_knn(base, 5, 3, query, 1, 2, ids) == 0);
  CHECK(ids[0] == 1 && ids[1] == 0);
  CHECK(mock_stats().allocations == 1 && mock_stats().frees == 1);
  no_leaks();
  seekdb_cuvs_free(nullptr);
}
void failed_build_cleanup()
{
  for (auto stage : {Failure::Resources, Failure::IndexParams, Failure::Index, Failure::Build,
                     Failure::ResourcesAfterCreate, Failure::IndexParamsAfterCreate, Failure::IndexAfterCreate}) {
    mock_reset(); mock_fail_next(stage);
    CHECK(!seekdb_cuvs_build(base, 5, 3)); no_leaks();
  }
}
void failed_search_retry()
{
  for (auto stage : {Failure::Allocate, Failure::SearchParams, Failure::Search,
                     Failure::SearchParamsAfterCreate, Failure::AllocateAfterCreate}) {
    mock_reset();
    {
      Index index;
      unsigned ids[2]; float distance[2];
      mock_fail_next(stage);
      CHECK(seekdb_cuvs_search(index.handle, query, 1, 2, ids, distance) != 0);
      CHECK(!mock_stats().live_allocations && !mock_stats().search_params);
      search(index.handle);
      CHECK(mock_stats().builds == 1);
    }
    no_leaks();
  }
  // Query upload, ID download and distance download must all propagate errors.
  for (int copy = 1; copy <= 3; ++copy) {
    mock_reset();
    {
      Index index; search(index.handle);
      unsigned ids[2]; float distance[2];
      mock_fail_copy(copy);
      CHECK(seekdb_cuvs_search(index.handle, query, 1, 2, ids, distance) != 0);
      CHECK(!mock_stats().live_allocations && !mock_stats().search_params);
      search(index.handle);
    }
    no_leaks();
  }
  mock_reset();
  {
    Index index; search(index.handle);
    std::vector<float> queries(300, 0); std::vector<unsigned> ids(200); std::vector<float> d(200);
    mock_fail_next(Failure::Allocate);
    CHECK(seekdb_cuvs_search(index.handle, queries.data(), 100, 2, ids.data(), d.data()) != 0);
    CHECK(!mock_stats().live_allocations);
    search(index.handle, 100, 2);
    CHECK(mock_stats().peak_allocations == 1 && mock_stats().builds == 1);
  }
  no_leaks();
}
void mixed_shapes_and_release_retry()
{
  mock_reset();
  {
    Index index;
    std::mt19937 random(20261028);
    for (int trial = 0; trial < 500; ++trial) {
      search(index.handle, 1 + random() % 32, 1 + random() % 5, random() % 2, trial % 3);
    }
    CHECK(mock_stats().builds == 1 && mock_stats().peak_allocations == 1);
  }
  no_leaks(); mock_reset();
  {
    Index index; search(index.handle);
    std::vector<float> queries(300, 0); std::vector<unsigned> ids(200); std::vector<float> d(200);
    mock_fail_next(Failure::Free);
    CHECK(seekdb_cuvs_search(index.handle, queries.data(), 100, 2, ids.data(), d.data()) != 0);
    CHECK(!mock_stats().live_allocations);
    search(index.handle, 2, 3);
  }
  no_leaks();
  mock_reset();
  {
    Index index; search(index.handle);
    std::vector<float> queries(300, 0); std::vector<unsigned> ids(200);
    mock_fail_frees(3);
    CHECK(seekdb_cuvs_search(index.handle, queries.data(), 100, 2, ids.data(), nullptr) != 0);
    CHECK(mock_stats().live_allocations == 1 && mock_stats().allocations == 1);
    CHECK(seekdb_cuvs_search(index.handle, query, 1, 2, ids.data(), nullptr) != 0);
    CHECK(!mock_stats().live_allocations && mock_stats().allocations == 1);
    search(index.handle);
  }
  no_leaks();
#ifdef SEEKDB_CUVS_MAX_CACHED_SCRATCH_BYTES
  // A separate target lowers only the cache bound, avoiding huge test arrays.
  mock_reset();
  {
    Index index; search(index.handle);
    CHECK(mock_stats().live_allocations == 1);
    search(index.handle, 100, 2);
    CHECK(mock_stats().live_allocations == 0 && mock_stats().search_params == 1);
    const int before = mock_stats().allocations;
    search(index.handle, 100, 2);
    CHECK(mock_stats().allocations == before + 1 && !mock_stats().live_allocations);
    search(index.handle);
    CHECK(mock_stats().live_allocations == 1 && mock_stats().peak_allocations == 1);
  }
  no_leaks();
#endif
}
void adaptive_search_parameters()
{
  for (const long dim : {3L, 128L, 129L, 256L})
  for (std::size_t initial : {std::size_t(64), std::size_t(1024), std::size_t(32768)}) {
    mock_reset(); mock_default_itopk(initial);
    const long rows = dim > 128 ? 5000 : 200;
    std::vector<float> vectors(rows * dim, 0);
    for (int row = 0; row < rows; ++row) vectors[row * dim] = float(row);
    void* handle = seekdb_cuvs_build(vectors.data(), rows, dim);
    CHECK(handle);
    std::vector<float> value(dim, 0); value[0] = 120.25f;
    std::vector<unsigned> ids(rows); std::vector<float> distances(rows);
    for (long k : {rows, 2L, rows, 1L}) {
      CHECK(seekdb_cuvs_search(handle, value.data(), 1, k, ids.data(), distances.data()) == 0);
      const std::size_t floor = dim <= 128 ? 512 : 16384;
      const std::size_t requested = std::max(floor, std::size_t(k) * 4);
      CHECK(mock_stats().last_itopk_size == (initial > requested ? initial : requested));
      CHECK(mock_stats().last_search_width == 4 && ids[0] == 120);
      CHECK(mock_stats().last_search_algo == MULTI_CTA);
    }
    CHECK(mock_stats().search_param_creates == 1);
    seekdb_cuvs_free(handle); no_leaks();
  }
}

void snapshot_roundtrip_and_failures()
{
  char path[] = "/tmp/seekdb-bridge-host-XXXXXX";
  int fd = mkstemp(path); CHECK(fd >= 0); CHECK(close(fd) == 0);
  mock_reset();
  {
    Index index; search(index.handle);
    CHECK(seekdb_cuvs_serialize(nullptr, path) != 0);
    CHECK(seekdb_cuvs_serialize(index.handle, nullptr) != 0);
    CHECK(seekdb_cuvs_serialize(index.handle, "") != 0);
    mock_fail_next(Failure::Serialize);
    CHECK(seekdb_cuvs_serialize(index.handle, path) != 0);
    search(index.handle);
    CHECK(seekdb_cuvs_serialize(index.handle, path) == 0);
    CHECK(mock_stats().serializes == 1);
  }
  no_leaks(); mock_reset();
  CHECK(!seekdb_cuvs_deserialize(nullptr, 5, 3));
  CHECK(!seekdb_cuvs_deserialize("", 5, 3));
  CHECK(!seekdb_cuvs_deserialize(path, 0, 3));
  CHECK(!seekdb_cuvs_deserialize(path, 5, -1));
  CHECK(!seekdb_cuvs_deserialize(path, LONG_MAX, 3));
  CHECK(!seekdb_cuvs_deserialize(path, 4, 3)); no_leaks();
  CHECK(!seekdb_cuvs_deserialize(path, 5, 4)); no_leaks();
  for (auto stage : {Failure::Resources, Failure::ResourcesAfterCreate,
                     Failure::IndexParams, Failure::IndexParamsAfterCreate,
                     Failure::Index, Failure::IndexAfterCreate, Failure::Deserialize,
                     Failure::DeserializeAfterLoad, Failure::GetSize, Failure::GetDims}) {
    mock_reset(); mock_fail_next(stage);
    CHECK(!seekdb_cuvs_deserialize(path, 5, 3)); no_leaks();
  }
  mock_reset();
  void* loaded = seekdb_cuvs_deserialize(path, 5, 3);
  CHECK(loaded && mock_stats().deserializes == 1 && !mock_stats().builds);
  CHECK(!mock_stats().live_allocations && !mock_stats().search_params);
  for (int trial = 0; trial < 20; ++trial) search(loaded, 1 + trial % 8, 1 + trial % 5, true, trial % 3);
  CHECK(mock_stats().peak_allocations == 1 && mock_stats().builds == 0);
  seekdb_cuvs_free(loaded); no_leaks();
  // A truncated snapshot must not produce a searchable handle or leak resources.
  FILE* file = std::fopen(path, "wb"); CHECK(file);
  CHECK(std::fputs("HOST", file) >= 0); CHECK(std::fclose(file) == 0);
  CHECK(!seekdb_cuvs_deserialize(path, 5, 3)); no_leaks();
  CHECK(unlink(path) == 0);
  CHECK(!seekdb_cuvs_deserialize(path, 5, 3)); no_leaks();
}

void invalid_shapes()
{
  mock_reset();
  CHECK(!seekdb_cuvs_build(nullptr, 5, 3));
  CHECK(!seekdb_cuvs_build(base, 0, 3));
  CHECK(!seekdb_cuvs_build(base, -1, 3));
  CHECK(!seekdb_cuvs_build(base, LONG_MAX, 3));
  CHECK(!seekdb_cuvs_build(base, LONG_MAX, 1)); // element count fits; byte count overflows
  no_leaks();
  {
    Index index;
    unsigned ids[2]; float distance[2];
    CHECK(seekdb_cuvs_search(nullptr, query, 1, 2, ids, distance) != 0);
    CHECK(seekdb_cuvs_search(index.handle, nullptr, 1, 2, ids, distance) != 0);
    CHECK(seekdb_cuvs_search(index.handle, query, 1, 2, nullptr, distance) != 0);
    CHECK(seekdb_cuvs_search(index.handle, query, 0, 2, ids, distance) != 0);
    CHECK(seekdb_cuvs_search(index.handle, query, -1, 2, ids, distance) != 0);
    CHECK(seekdb_cuvs_search(index.handle, query, 1, 0, ids, distance) != 0);
    CHECK(seekdb_cuvs_search(index.handle, query, 1, 6, ids, distance) != 0);
    CHECK(seekdb_cuvs_search(index.handle, query, LONG_MAX, 2, ids, distance) != 0);
    CHECK(seekdb_cuvs_search(index.handle, query, LONG_MAX / 8, 2, ids, distance) != 0);
    CHECK(seekdb_cuvs_search(index.handle, query, LONG_MAX / 10, 2, ids, distance) != 0);
    CHECK(!mock_stats().allocations && !mock_stats().search_param_creates);
    search(index.handle);
  }
  no_leaks();
  mock_reset();
  unsigned ids[2];
  CHECK(seekdb_cuvs_cagra_knn(base, 5, 3, nullptr, 1, 2, ids) != 0);
  CHECK(seekdb_cuvs_cagra_knn(base, 5, 3, query, 0, 2, ids) != 0);
  CHECK(seekdb_cuvs_cagra_knn(base, 5, 3, query, 1, 6, ids) != 0);
  CHECK(seekdb_cuvs_cagra_knn(base, 5, 3, query, LONG_MAX, 2, ids) != 0);
  CHECK(!mock_stats().builds && !mock_stats().allocations);
  no_leaks();
}

#ifndef SEEKDB_TEST_LEGACY_BRIDGE
void graph_snapshot_contract()
{
  mock_reset();
  long degree = 0;
  std::vector<unsigned> graph;
  {
    Index index;
    CHECK(seekdb_cuvs_copy_graph(index.handle, nullptr, 0, 0, &degree) == 0 && degree == 4);
    graph.resize(5 * degree);
    for (long row = 0; row < 5; ++row)
      CHECK(seekdb_cuvs_copy_graph(index.handle, graph.data() + row * degree, row, 1, &degree) == 0);
    for (long row = 0; row < 5; ++row) for (long col = 0; col < degree; ++col)
      CHECK(graph[row * degree + col] == unsigned((row + col + 1) % 5));
    CHECK(mock_stats().graph_copies == 5 && mock_stats().graph_copy_bytes == graph.size() * 4);
    for (auto failure : {Failure::GetGraph, Failure::GraphViewAfterCreate,
                         Failure::BadGraphShape, Failure::NonContiguousGraph}) {
      mock_fail_next(failure);
      CHECK(seekdb_cuvs_copy_graph(index.handle, graph.data(), 0, 5, &degree) != 0);
      CHECK(!mock_stats().graph_views);
    }
    mock_fail_copy(1);
    CHECK(seekdb_cuvs_copy_graph(index.handle, graph.data(), 0, 5, &degree) != 0);
    CHECK(!mock_stats().graph_views);
    long wrong_degree = 3;
    CHECK(seekdb_cuvs_copy_graph(index.handle, graph.data(), 0, 5, &wrong_degree) != 0);
    CHECK(seekdb_cuvs_copy_graph(index.handle, graph.data(), 4, 2, &degree) != 0);
    CHECK(seekdb_cuvs_copy_graph(index.handle, graph.data(), -1, 1, &degree) != 0);
    CHECK(seekdb_cuvs_copy_graph(index.handle, graph.data(), 0, 0, &degree) != 0);
  }
  no_leaks();
  for (auto stage : {Failure::Resources, Failure::ResourcesAfterCreate, Failure::IndexParams,
                     Failure::IndexParamsAfterCreate, Failure::Index, Failure::IndexAfterCreate,
                     Failure::FromGraph, Failure::FromGraphAfterLoad}) {
    mock_reset(); mock_fail_next(stage);
    CHECK(!seekdb_cuvs_from_graph(base, graph.data(), 5, 3, degree)); no_leaks();
  }
  mock_reset();
  auto vectors = std::vector<float>(base, base + 15);
  void* loaded = seekdb_cuvs_from_graph(vectors.data(), graph.data(), 5, 3, degree);
  CHECK(loaded && !mock_stats().builds && mock_stats().graph_restores == 1);
  std::fill(vectors.begin(), vectors.end(), 999.0f);
  std::vector<unsigned> exported(graph.size());
  CHECK(seekdb_cuvs_copy_graph(loaded, exported.data(), 0, 5, &degree) == 0 && exported == graph);
  std::fill(graph.begin(), graph.end(), UINT_MAX); // the restored index must own its data
  search(loaded); seekdb_cuvs_free(loaded); no_leaks();
  CHECK(!seekdb_cuvs_from_graph(base, graph.data(), 5, 3, degree));
  CHECK(!seekdb_cuvs_from_graph(base, exported.data(), LONG_MAX, 3, degree));
  CHECK(!seekdb_cuvs_from_graph(base, exported.data(), 5, 3, 5));
  CHECK(!seekdb_cuvs_from_graph(base, exported.data(), 5, 3, 0));
  no_leaks();
}
#endif

void build_profile_by_dimension()
{
  for (const long dim : {128L, 129L, 256L}) {
    mock_reset();
    std::vector<float> data(16 * dim, 0.0f);
    for (long row = 0; row < 16; ++row) data[row * dim + row % dim] = 1.0f;
    void* handle = seekdb_cuvs_build(data.data(), 16, dim);
    CHECK(handle);
    const auto s = mock_stats();
    const bool high = dim > 128;
    CHECK(s.builds == 1);
    CHECK(s.last_build_algo == NN_DESCENT);
    CHECK(s.last_graph_degree == (high ? 64u : 32u));
    CHECK(s.last_intermediate_graph_degree == 64u);
    CHECK(s.last_nn_descent_niter == (high ? 3u : 5u));
    seekdb_cuvs_free(handle); no_leaks();
  }
}
}

int main(int argc, char** argv)
{
  if (argc == 2 && std::strcmp(argv[1], "--allocation-counts") == 0) {
    mock_reset();
    { Index index; for (int i = 0; i < 100; ++i) search(index.handle); }
    no_leaks();
    const auto s = mock_stats();
    std::printf("{\"queries\":100,\"allocations\":%d,\"frees\":%d,"
                "\"search_param_creates\":%d,\"index_builds\":%d,"
                "\"gpu_execution\":false}\n",
                s.allocations, s.frees, s.search_param_creates, s.builds);
    return 0;
  }
  reuse_and_resize(); std::puts("PASS reuse_and_resize");
  independent_handles_and_oneshot(); std::puts("PASS independent_handles_and_oneshot");
  failed_build_cleanup(); std::puts("PASS failed_build_cleanup");
  failed_search_retry(); std::puts("PASS failed_search_retry");
  mixed_shapes_and_release_retry(); std::puts("PASS mixed_shapes_and_release_retry");
  invalid_shapes(); std::puts("PASS invalid_shapes");
  build_profile_by_dimension(); std::puts("PASS build_profile_by_dimension");
  adaptive_search_parameters(); std::puts("PASS adaptive_search_parameters");
  snapshot_roundtrip_and_failures(); std::puts("PASS snapshot_roundtrip_and_failures");
#ifndef SEEKDB_TEST_LEGACY_BRIDGE
  graph_snapshot_contract(); std::puts("PASS graph_snapshot_contract");
#endif
  std::puts("Host API contract checks passed; GPU execution and Recall remain untested.");
}
