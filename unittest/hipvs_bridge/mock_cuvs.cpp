// Host test double: resource/copy checks and exact CPU L2, never a GPU emulator.
#include "mock_control.h"
#include <cuvs/neighbors/cagra.h>
#include <cuda_runtime.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <limits>
#include <set>
#include <vector>

struct MockIndex {
  std::vector<float> base;
  std::vector<unsigned> graph;
  long n = 0, dim = 0, degree = 0;
};

namespace {
MockStats stats;
Failure failure = Failure::None;
int copy_failure = 0;
int free_failures = 0;
std::size_t default_itopk = 64;
std::set<cuvsResources_t> resources;
std::set<MockIndex*> indexes;
struct Allocation { std::size_t bytes; cuvsResources_t owner; };
std::map<void*, Allocation> allocations;

void require(bool condition)
{
  if (!condition) { std::fprintf(stderr, "mock API contract violation\n"); std::abort(); }
}
bool fail(Failure stage)
{
  if (failure != stage) return false;
  failure = Failure::None;
  return true;
}
bool device_region(const void* pointer, std::size_t bytes)
{
  const auto address = reinterpret_cast<uintptr_t>(pointer);
  for (const auto& item : allocations) {
    const auto start = reinterpret_cast<uintptr_t>(item.first);
    if (address >= start && address - start <= item.second.bytes
        && bytes <= item.second.bytes - (address - start)) return true;
  }
  for (const auto* index : indexes) {
    const auto start = reinterpret_cast<uintptr_t>(index->graph.data());
    const auto length = index->graph.size() * sizeof(unsigned);
    if (length && address >= start && address - start <= length
        && bytes <= length - (address - start)) return true;
  }
  return false;
}
void make_graph(MockIndex* index)
{
  index->degree = std::min(128L, index->n - 1);
  index->graph.resize(index->n * index->degree);
  for (long row = 0; row < index->n; ++row) for (long col = 0; col < index->degree; ++col)
    index->graph[row * index->degree + col] = unsigned((row + col + 1) % index->n);
}
void tensor(const DLManagedTensor* value, int type, int code)
{
  require(value->dl_tensor.ndim == 2 && value->dl_tensor.dtype.code == code
          && value->dl_tensor.dtype.bits == 32 && value->dl_tensor.dtype.lanes == 1
          && value->dl_tensor.device.device_type == type
          && value->dl_tensor.device.device_id == 0 && !value->dl_tensor.strides
          && value->dl_tensor.byte_offset == 0);
  if (type == kDLCUDA) {
    require(reinterpret_cast<uintptr_t>(value->dl_tensor.data) % 256 == 0);
    require(device_region(value->dl_tensor.data,
                          value->dl_tensor.shape[0] * value->dl_tensor.shape[1] * 4));
  }
}
}

void mock_reset()
{
  require(!stats.resources && !stats.index_params && !stats.indexes
          && !stats.search_params && !stats.graph_views && allocations.empty() && indexes.empty());
  stats = MockStats{};
  failure = Failure::None;
  copy_failure = 0;
  free_failures = 0;
  default_itopk = 64;
}
void mock_fail_next(Failure stage) { failure = stage; }
void mock_fail_copy(int ordinal) { copy_failure = ordinal; }
void mock_fail_frees(int count) { free_failures = count; }
void mock_default_itopk(std::size_t value) { default_itopk = value; }
MockStats mock_stats() { return stats; }

extern "C" {
cuvsError_t cuvsResourcesCreate(cuvsResources_t* value)
{
  if (fail(Failure::Resources)) return CUVS_ERROR;
  *value = reinterpret_cast<uintptr_t>(new int(1));
  resources.insert(*value); ++stats.resources;
  if (fail(Failure::ResourcesAfterCreate)) return CUVS_ERROR;
  return CUVS_SUCCESS;
}
cuvsError_t cuvsResourcesDestroy(cuvsResources_t value)
{
  require(resources.erase(value) == 1);
  for (const auto& item : allocations) require(item.second.owner != value);
  delete reinterpret_cast<int*>(value); --stats.resources;
  return CUVS_SUCCESS;
}
cuvsError_t cuvsRMMAlloc(cuvsResources_t owner, void** pointer, size_t bytes)
{
  require(resources.count(owner) && bytes > 0);
  ++stats.allocations;
  if (fail(Failure::Allocate)) return CUVS_ERROR;
  require(posix_memalign(pointer, 256, bytes) == 0);
  allocations.emplace(*pointer, Allocation{bytes, owner});
  ++stats.live_allocations; stats.live_bytes += bytes;
  stats.peak_allocations = std::max(stats.peak_allocations, stats.live_allocations);
  stats.peak_bytes = std::max(stats.peak_bytes, stats.live_bytes);
  return fail(Failure::AllocateAfterCreate) ? CUVS_ERROR : CUVS_SUCCESS;
}
cuvsError_t cuvsRMMFree(cuvsResources_t owner, void* pointer, size_t bytes)
{
  auto found = allocations.find(pointer);
  require(found != allocations.end() && found->second.bytes == bytes
          && found->second.owner == owner && resources.count(owner));
  if (fail(Failure::Free)) return CUVS_ERROR;
  if (free_failures > 0) { --free_failures; return CUVS_ERROR; }
  allocations.erase(found); std::free(pointer);
  ++stats.frees; --stats.live_allocations; stats.live_bytes -= bytes;
  return CUVS_SUCCESS;
}
const char* cuvsGetLastErrorText() { return "injected host-test failure"; }
cuvsError_t cuvsCagraIndexParamsCreate(cuvsCagraIndexParams_t* value)
{
  if (fail(Failure::IndexParams)) return CUVS_ERROR;
  *value = new MockIndexParams{}; ++stats.index_params;
  return fail(Failure::IndexParamsAfterCreate) ? CUVS_ERROR : CUVS_SUCCESS;
}
cuvsError_t cuvsCagraIndexParamsDestroy(cuvsCagraIndexParams_t value)
{ require(value); delete value; --stats.index_params; return CUVS_SUCCESS; }
cuvsError_t cuvsCagraIndexCreate(cuvsCagraIndex_t* value)
{
  if (fail(Failure::Index)) return CUVS_ERROR;
  *value = new MockIndex; indexes.insert(*value); ++stats.indexes;
  return fail(Failure::IndexAfterCreate) ? CUVS_ERROR : CUVS_SUCCESS;
}
cuvsError_t cuvsCagraIndexDestroy(cuvsCagraIndex_t value)
{ require(value && indexes.erase(value) == 1); delete value; --stats.indexes; return CUVS_SUCCESS; }
cuvsError_t cuvsCagraBuild(cuvsResources_t owner, cuvsCagraIndexParams_t params,
                          DLManagedTensor* dataset, cuvsCagraIndex_t index)
{
  require(resources.count(owner) && params && index);
  tensor(dataset, kDLCPU, kDLFloat);
  const std::size_t dim = dataset->dl_tensor.shape[1];
  const std::size_t degree = dim > 128 ? 144 : 128;
  require(params->build_algo == NN_DESCENT && params->graph_degree == degree
          && params->intermediate_graph_degree == 2 * degree
          && params->nn_descent_niter == (dim > 128 ? 20 : 5));
  if (fail(Failure::Build)) return CUVS_ERROR;
  stats.last_build_algo = (int)params->build_algo;
  stats.last_graph_degree = params->graph_degree;
  stats.last_intermediate_graph_degree = params->intermediate_graph_degree;
  stats.last_nn_descent_niter = params->nn_descent_niter;
  index->n = dataset->dl_tensor.shape[0]; index->dim = dataset->dl_tensor.shape[1];
  const auto* base = static_cast<float*>(dataset->dl_tensor.data);
  index->base.assign(base, base + index->n * index->dim);
  make_graph(index);
  ++stats.builds; return CUVS_SUCCESS;
}
cuvsError_t cuvsCagraSearchParamsCreate(cuvsCagraSearchParams_t* value)
{
  ++stats.search_param_creates;
  if (fail(Failure::SearchParams)) return CUVS_ERROR;
  *value = new MockSearchParams{default_itopk, 1, default_itopk, 0}; ++stats.search_params;
  return fail(Failure::SearchParamsAfterCreate) ? CUVS_ERROR : CUVS_SUCCESS;
}
cuvsError_t cuvsCagraSearchParamsDestroy(cuvsCagraSearchParams_t value)
{ require(value); delete value; --stats.search_params; return CUVS_SUCCESS; }
cuvsError_t cuvsCagraSearch(cuvsResources_t owner, cuvsCagraSearchParams_t params,
                           cuvsCagraIndex_t index, DLManagedTensor* queries,
                           DLManagedTensor* neighbors, DLManagedTensor* distances,
                           cuvsFilter filter)
{
  require(resources.count(owner) && params && index && filter.type == NO_FILTER && !filter.addr);
  if (fail(Failure::Search)) return CUVS_ERROR;
  tensor(queries, kDLCUDA, kDLFloat); tensor(neighbors, kDLCUDA, kDLUInt);
  tensor(distances, kDLCUDA, kDLFloat);
  const long nq = queries->dl_tensor.shape[0], k = neighbors->dl_tensor.shape[1];
  const std::size_t itopk_floor = index->dim <= 128 ? 256 : 512;
  const auto expected_itopk = std::max(params->initial_itopk_size,
                                     std::max(itopk_floor, std::size_t(k) * 4));
  require(params->itopk_size == expected_itopk && params->search_width == 4
          && params->algo == MULTI_CTA);
  stats.last_itopk_size = params->itopk_size; stats.last_search_width = params->search_width;
  stats.last_search_algo = params->algo;
  require(queries->dl_tensor.shape[1] == index->dim && neighbors->dl_tensor.shape[0] == nq
          && distances->dl_tensor.shape[0] == nq && distances->dl_tensor.shape[1] == k
          && k <= index->n);
  const auto* query = static_cast<float*>(queries->dl_tensor.data);
  auto* ids = static_cast<unsigned*>(neighbors->dl_tensor.data);
  auto* distance = static_cast<float*>(distances->dl_tensor.data);
  for (long q = 0; q < nq; ++q) {
    std::vector<std::pair<float, unsigned>> sorted;
    for (long row = 0; row < index->n; ++row) {
      float sum = 0;
      for (long col = 0; col < index->dim; ++col) {
        const float delta = query[q * index->dim + col] - index->base[row * index->dim + col];
        sum += delta * delta;
      }
      sorted.emplace_back(sum, row);
    }
    std::sort(sorted.begin(), sorted.end());
    for (long rank = 0; rank < k; ++rank) {
      ids[q * k + rank] = sorted[rank].second;
      distance[q * k + rank] = sorted[rank].first;
    }
  }
  // Corrupt the final query, exercising validation before a batch publishes rows.
  const long last = (nq - 1) * k;
  if (fail(Failure::DuplicateNeighbor) && k > 1) ids[last + 1] = ids[last];
  if (fail(Failure::OutOfRangeNeighbor)) ids[last] = static_cast<unsigned>(index->n);
  if (fail(Failure::NanDistance)) distance[last] = std::numeric_limits<float>::quiet_NaN();
  ++stats.searches; return CUVS_SUCCESS;
}

// Deliberately a HOSTMOCK file format. This is not a real cuVS snapshot.
cuvsError_t cuvsCagraSerialize(cuvsResources_t owner, const char* filename,
                              cuvsCagraIndex_t index, bool include_dataset)
{
  require(resources.count(owner) && index && filename && include_dataset);
  if (fail(Failure::Serialize)) return CUVS_ERROR;
  FILE* file = std::fopen(filename, "wb");
  if (!file) return CUVS_ERROR;
  const uint64_t header[] = {0x484f53544d4f434bULL, uint64_t(index->n), uint64_t(index->dim)};
  const bool ok = std::fwrite(header, sizeof(header), 1, file) == 1
    && std::fwrite(index->base.data(), sizeof(float), index->base.size(), file) == index->base.size();
  const bool closed = std::fclose(file) == 0;
  if (!ok || !closed) return CUVS_ERROR;
  ++stats.serializes;
  return CUVS_SUCCESS;
}
cuvsError_t cuvsCagraDeserialize(cuvsResources_t owner, const char* filename, cuvsCagraIndex_t index)
{
  require(resources.count(owner) && index && filename);
  if (fail(Failure::Deserialize)) return CUVS_ERROR;
  FILE* file = std::fopen(filename, "rb");
  if (!file) return CUVS_ERROR;
  uint64_t header[3] = {};
  bool ok = std::fread(header, sizeof(header), 1, file) == 1
    && header[0] == 0x484f53544d4f434bULL && header[1] > 0 && header[1] < (1UL << 24)
    && header[2] > 0 && header[2] <= (1UL << 24) / header[1];
  if (ok) {
    index->n = header[1]; index->dim = header[2];
    index->base.resize(index->n * index->dim);
    ok = std::fread(index->base.data(), sizeof(float), index->base.size(), file) == index->base.size();
    make_graph(index);
  }
  std::fclose(file);
  if (!ok || fail(Failure::DeserializeAfterLoad)) return CUVS_ERROR;
  ++stats.deserializes;
  return CUVS_SUCCESS;
}
cuvsError_t cuvsCagraIndexGetSize(cuvsCagraIndex_t index, int64_t* size)
{
  require(index && size);
  if (fail(Failure::GetSize)) return CUVS_ERROR;
  *size = index->n; return CUVS_SUCCESS;
}
cuvsError_t cuvsCagraIndexGetDims(cuvsCagraIndex_t index, int64_t* dim)
{
  require(index && dim);
  if (fail(Failure::GetDims)) return CUVS_ERROR;
  *dim = index->dim; return CUVS_SUCCESS;
}
cuvsError_t cuvsCagraIndexGetGraph(cuvsCagraIndex_t index, DLManagedTensor* graph)
{
  require(index && graph && !index->graph.empty());
  if (fail(Failure::GetGraph)) return CUVS_ERROR;
  *graph = DLManagedTensor{};
  graph->dl_tensor.data = index->graph.data();
  graph->dl_tensor.device = {kDLCUDA, 0};
  graph->dl_tensor.ndim = 2;
  graph->dl_tensor.dtype = {kDLUInt, 32, 1};
  graph->dl_tensor.shape = new int64_t[4]{index->n, index->degree, index->degree, 1};
  graph->dl_tensor.strides = graph->dl_tensor.shape + 2;
  graph->deleter = [](DLManagedTensor* view) {
    delete[] view->dl_tensor.shape;
    --stats.graph_views;
  };
  ++stats.graph_views;
  if (fail(Failure::GraphViewAfterCreate)) return CUVS_ERROR;
  if (fail(Failure::BadGraphShape)) ++graph->dl_tensor.shape[0];
  if (fail(Failure::NonContiguousGraph)) ++graph->dl_tensor.strides[0];
  return CUVS_SUCCESS;
}
cuvsError_t cuvsCagraIndexFromArgs(cuvsResources_t owner, cuvsDistanceType metric,
                                 DLManagedTensor* graph, DLManagedTensor* dataset,
                                 cuvsCagraIndex_t index)
{
  require(resources.count(owner) && index && metric == L2Expanded);
  if (fail(Failure::FromGraph)) return CUVS_ERROR;
  tensor(dataset, kDLCPU, kDLFloat); tensor(graph, kDLCPU, kDLUInt);
  index->n = dataset->dl_tensor.shape[0]; index->dim = dataset->dl_tensor.shape[1];
  index->degree = graph->dl_tensor.shape[1];
  require(index->n == graph->dl_tensor.shape[0]);
  const auto* base = static_cast<float*>(dataset->dl_tensor.data);
  const auto* edges = static_cast<unsigned*>(graph->dl_tensor.data);
  index->base.assign(base, base + index->n * index->dim);
  index->graph.assign(edges, edges + index->n * index->degree);
  if (fail(Failure::FromGraphAfterLoad)) return CUVS_ERROR;
  ++stats.graph_restores;
  return CUVS_SUCCESS;
}
cudaError_t cudaMemcpy(void* destination, const void* source, size_t bytes, cudaMemcpyKind kind)
{
  require(destination && source && kind == cudaMemcpyDefault);
  if (copy_failure && --copy_failure == 0) return cudaErrorUnknown;
  require(device_region(source, bytes) || device_region(destination, bytes));
  for (const auto* index : indexes) {
    const auto address = reinterpret_cast<uintptr_t>(source);
    const auto start = reinterpret_cast<uintptr_t>(index->graph.data());
    if (!index->graph.empty() && address >= start && address - start < index->graph.size() * sizeof(unsigned)) {
      ++stats.graph_copies; stats.graph_copy_bytes += bytes;
    }
  }
  std::memcpy(destination, source, bytes); return cudaSuccess;
}
}
