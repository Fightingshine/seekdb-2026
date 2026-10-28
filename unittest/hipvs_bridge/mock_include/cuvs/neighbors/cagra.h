#pragma once
#include <cuvs/core/c_api.h>
#include <dlpack/dlpack.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif
enum cuvsCagraGraphBuildAlgo { AUTO_SELECT, IVF_PQ, NN_DESCENT, ITERATIVE_CAGRA_SEARCH };
typedef struct {
  size_t intermediate_graph_degree, graph_degree;
  enum cuvsCagraGraphBuildAlgo build_algo;
  size_t nn_descent_niter;
} MockIndexParams;
typedef MockIndexParams* cuvsCagraIndexParams_t;
typedef struct { size_t itopk_size, search_width, initial_itopk_size; int algo; } MockSearchParams;
enum { SINGLE_CTA = 0, MULTI_CTA, MULTI_KERNEL, AUTO };
typedef MockSearchParams* cuvsCagraSearchParams_t;
typedef struct MockIndex* cuvsCagraIndex_t;
enum { NO_FILTER = 0 };
typedef struct { int type; uintptr_t addr; } cuvsFilter;
typedef enum { L2Expanded = 0 } cuvsDistanceType;
cuvsError_t cuvsCagraIndexParamsCreate(cuvsCagraIndexParams_t* params);
cuvsError_t cuvsCagraIndexParamsDestroy(cuvsCagraIndexParams_t params);
cuvsError_t cuvsCagraIndexCreate(cuvsCagraIndex_t* index);
cuvsError_t cuvsCagraIndexDestroy(cuvsCagraIndex_t index);
cuvsError_t cuvsCagraBuild(cuvsResources_t resources, cuvsCagraIndexParams_t params,
                         DLManagedTensor* dataset, cuvsCagraIndex_t index);
cuvsError_t cuvsCagraSearchParamsCreate(cuvsCagraSearchParams_t* params);
cuvsError_t cuvsCagraSearchParamsDestroy(cuvsCagraSearchParams_t params);
cuvsError_t cuvsCagraSearch(cuvsResources_t resources, cuvsCagraSearchParams_t params,
                          cuvsCagraIndex_t index, DLManagedTensor* queries,
                          DLManagedTensor* neighbors, DLManagedTensor* distances,
                          cuvsFilter filter);
cuvsError_t cuvsCagraSerialize(cuvsResources_t resources, const char* filename,
                             cuvsCagraIndex_t index, bool include_dataset);
cuvsError_t cuvsCagraDeserialize(cuvsResources_t resources, const char* filename,
                               cuvsCagraIndex_t index);
cuvsError_t cuvsCagraIndexGetSize(cuvsCagraIndex_t index, int64_t* size);
cuvsError_t cuvsCagraIndexGetDims(cuvsCagraIndex_t index, int64_t* dim);
cuvsError_t cuvsCagraIndexGetGraph(cuvsCagraIndex_t index, DLManagedTensor* graph);
cuvsError_t cuvsCagraIndexFromArgs(cuvsResources_t resources, cuvsDistanceType metric,
                                DLManagedTensor* graph, DLManagedTensor* dataset,
                                cuvsCagraIndex_t index);
#ifdef __cplusplus
}
#endif
