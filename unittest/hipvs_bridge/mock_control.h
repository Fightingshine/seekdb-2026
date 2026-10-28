#pragma once
#include <cstddef>

enum class Failure {
  None, Resources, IndexParams, Index, Build, Allocate, SearchParams, Search, Free,
  ResourcesAfterCreate, IndexParamsAfterCreate, IndexAfterCreate, SearchParamsAfterCreate,
  AllocateAfterCreate, Serialize, Deserialize, DeserializeAfterLoad, GetSize, GetDims,
  DuplicateNeighbor, OutOfRangeNeighbor, NanDistance,
  GetGraph, GraphViewAfterCreate, BadGraphShape, NonContiguousGraph, FromGraph, FromGraphAfterLoad
};
struct MockStats {
  int resources = 0, index_params = 0, indexes = 0, search_params = 0;
  int allocations = 0, frees = 0, search_param_creates = 0, builds = 0, searches = 0;
  int live_allocations = 0, peak_allocations = 0;
  std::size_t live_bytes = 0, peak_bytes = 0;
  int serializes = 0, deserializes = 0;
  int graph_views = 0, graph_copies = 0, graph_restores = 0;
  std::size_t graph_copy_bytes = 0;
  std::size_t last_itopk_size = 0, last_search_width = 0;
  int last_search_algo = -1;
  int last_build_algo = -1;
  std::size_t last_graph_degree = 0, last_intermediate_graph_degree = 0;
  std::size_t last_nn_descent_niter = 0;
};
void mock_reset();
void mock_fail_next(Failure failure);
void mock_fail_copy(int ordinal);
void mock_fail_frees(int count);
void mock_default_itopk(std::size_t value);
MockStats mock_stats();
