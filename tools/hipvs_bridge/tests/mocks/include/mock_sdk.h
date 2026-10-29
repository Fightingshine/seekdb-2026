/* TEST DOUBLE ONLY: CPU memory/NN calculations, never a production backend. */
#ifndef SEEKDB_TEST_MOCK_SDK_H
#define SEEKDB_TEST_MOCK_SDK_H
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef enum { kDLCPU=1, kDLCUDA=2 } DLDeviceType;
typedef enum { kDLInt=0, kDLUInt=1, kDLFloat=2 } DLDataTypeCode;
typedef struct { DLDeviceType device_type; int device_id; } DLDevice;
typedef struct { uint8_t code, bits; uint16_t lanes; } DLDataType;
typedef struct { void *data; DLDevice device; int ndim; DLDataType dtype;
  int64_t *shape; int64_t *strides; uint64_t byte_offset; } DLTensor;
typedef struct DLManagedTensor { DLTensor dl_tensor; void *manager_ctx;
  void (*deleter)(struct DLManagedTensor *); } DLManagedTensor;
typedef enum { CUVS_SUCCESS=1, CUVS_ERROR=0 } cuvsError_t;
typedef uintptr_t cuvsResources_t;
typedef void *cudaStream_t;
typedef enum { L2Expanded=0 } cuvsDistanceType;
typedef enum { AUTO_SELECT=0, IVF_PQ=1, NN_DESCENT=2, ITERATIVE_CAGRA_SEARCH=3 } cuvsCagraGraphBuildAlgo;
typedef struct { cuvsDistanceType metric; size_t intermediate_graph_degree, graph_degree;
  cuvsCagraGraphBuildAlgo build_algo; size_t nn_descent_niter; } *cuvsCagraIndexParams_t;
enum { SINGLE_CTA=1, MULTI_CTA=2 };
typedef struct { size_t itopk_size, search_width; int algo; } *cuvsCagraSearchParams_t;
typedef struct mock_index *cuvsCagraIndex_t;
typedef enum { NO_FILTER=0 } cuvsFilterType;
typedef struct { uintptr_t addr; cuvsFilterType type; } cuvsFilter;
const char *cuvsGetLastErrorText(void);
cuvsError_t cuvsResourcesCreate(cuvsResources_t *);
cuvsError_t cuvsResourcesDestroy(cuvsResources_t);
cuvsError_t cuvsStreamSync(cuvsResources_t);
cuvsError_t cuvsStreamGet(cuvsResources_t,cudaStream_t *);
cuvsError_t cuvsRMMAlloc(cuvsResources_t, void **, size_t);
cuvsError_t cuvsRMMFree(cuvsResources_t, void *, size_t);
cuvsError_t cuvsCagraIndexParamsCreate(cuvsCagraIndexParams_t *);
cuvsError_t cuvsCagraIndexParamsDestroy(cuvsCagraIndexParams_t);
cuvsError_t cuvsCagraSearchParamsCreate(cuvsCagraSearchParams_t *);
cuvsError_t cuvsCagraSearchParamsDestroy(cuvsCagraSearchParams_t);
cuvsError_t cuvsCagraIndexCreate(cuvsCagraIndex_t *);
cuvsError_t cuvsCagraIndexDestroy(cuvsCagraIndex_t);
cuvsError_t cuvsCagraBuild(cuvsResources_t,cuvsCagraIndexParams_t,DLManagedTensor*,cuvsCagraIndex_t);
cuvsError_t cuvsCagraSearch(cuvsResources_t,cuvsCagraSearchParams_t,cuvsCagraIndex_t,DLManagedTensor*,DLManagedTensor*,DLManagedTensor*,cuvsFilter);
cuvsError_t cuvsCagraIndexGetSize(cuvsCagraIndex_t,int64_t *);
cuvsError_t cuvsCagraIndexGetDims(cuvsCagraIndex_t,int64_t *);
cuvsError_t cuvsCagraIndexGetGraphDegree(cuvsCagraIndex_t,int64_t *);
cuvsError_t cuvsCagraIndexGetGraph(cuvsCagraIndex_t,DLManagedTensor *);
cuvsError_t cuvsCagraIndexFromArgs(cuvsResources_t,cuvsDistanceType,DLManagedTensor *,DLManagedTensor *,cuvsCagraIndex_t);
cuvsError_t cuvsCagraSerialize(cuvsResources_t,const char *,cuvsCagraIndex_t,bool);
cuvsError_t cuvsCagraDeserialize(cuvsResources_t,const char *,cuvsCagraIndex_t);
typedef int cudaError_t;
enum { cudaSuccess=0, cudaMemcpyDefault=4 };
cudaError_t cudaGetDevice(int *);
cudaError_t cudaSetDevice(int);
cudaError_t cudaMemcpy(void *,const void *,size_t,int);
cudaError_t cudaMemset(void *,int,size_t);
cudaError_t cudaMemsetAsync(void *,int,size_t,cudaStream_t);
typedef struct { long resources,indexes,index_params,search_params,views,buffers;
  long allocs,builds,searches,imports,syncs; size_t last_itopk; int last_build_omp_threads; } mock_stats_t;
int omp_get_max_threads(void);
void omp_set_num_threads(int);
mock_stats_t mock_stats(void);
void mock_fail_once(const char *operation);
#ifdef __cplusplus
}
#endif
#endif
