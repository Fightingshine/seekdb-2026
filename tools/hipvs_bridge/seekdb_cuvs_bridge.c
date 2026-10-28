/* seekdb <-> hipVS bridge. FP32/L2 and the upstream graph/search parameters
 * are deliberately unchanged. Only resource ownership and transfers differ. */
#include "seekdb_cuvs_bridge.h"
#include <cuvs/core/c_api.h>
#include <cuvs/neighbors/cagra.h>
#include <dlpack/dlpack.h>
#ifdef __HIP_PLATFORM_AMD__
#include <cuvs/cuda_runtime.h>
#define SK_GPU_BACKEND "hipvs"
#else
#include <cuda_runtime.h>
#define SK_GPU_BACKEND "cuvs"
#endif
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
  cuvsResources_t res;
  cuvsCagraIndexParams_t ip;
  cuvsCagraSearchParams_t sp;
  cuvsCagraIndex_t idx;
  cudaStream_t stream;
  int owns_stream;
  int device;
  pthread_mutex_t mutex;
  float *query_device;
  unsigned int *ids_device;
  float *distances_device;
  size_t query_capacity;
  size_t ids_capacity;
  size_t distances_capacity;
  long n, dim;
} sk_cuvs_index;

static double sk_now_ms(void)
{
  struct timespec now;
  if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) { return 0.0; }
  return (double)now.tv_sec * 1000.0 + (double)now.tv_nsec / 1000000.0;
}

static int sk_matrix_bytes(long rows, long columns, size_t item, size_t *bytes)
{
  if (rows <= 0 || columns <= 0 || item == 0 ||
      (uint64_t)rows > (uint64_t)(SIZE_MAX / item) ||
      (uint64_t)columns > (uint64_t)(SIZE_MAX / ((size_t)rows * item))) {
    return 0;
  }
  *bytes = (size_t)rows * (size_t)columns * item;
  return 1;
}

static void sk_tensor(DLManagedTensor *tensor, void *data, int64_t *shape,
                      int device_type, int device_id, uint8_t code)
{
  // Initializing the whole DLPack object also initializes manager_ctx/deleter.
  memset(tensor, 0, sizeof(*tensor));
  tensor->dl_tensor.data = data;
  tensor->dl_tensor.device.device_type = (DLDeviceType)device_type;
  tensor->dl_tensor.device.device_id = device_id;
  tensor->dl_tensor.ndim = 2;
  tensor->dl_tensor.dtype.code = code;
  tensor->dl_tensor.dtype.bits = 32;
  tensor->dl_tensor.dtype.lanes = 1;
  tensor->dl_tensor.shape = shape;
}

static void sk_last_error(char *message, size_t capacity)
{
  const char *error = cuvsGetLastErrorText();
  const cudaError_t runtime_error = cudaPeekAtLastError();
  snprintf(message, capacity, "library=%s; runtime=%s",
           error ? error : "no library error text", cudaGetErrorString(runtime_error));
}

// Buffers belong to this index, not to a process-wide pool or benchmark round.
// Reuse only capacity, never input/query contents or computed results.
static int sk_reserve(sk_cuvs_index *h, void **buffer, size_t *capacity, size_t bytes)
{
  void *replacement = NULL;
  if (*capacity >= bytes) { return 0; }
  if (cuvsRMMAlloc(h->res, &replacement, bytes) != CUVS_SUCCESS) { return 1; }
  if (*buffer && cuvsRMMFree(h->res, *buffer, *capacity) != CUVS_SUCCESS) {
    cuvsRMMFree(h->res, replacement, bytes);
    return 1;
  }
  *buffer = replacement;
  *capacity = bytes;
  return 0;
}

static void sk_destroy(sk_cuvs_index *h)
{
  if (!h) { return; }
  if (h->res) { cuvsStreamSync(h->res); }
  if (h->idx) { cuvsCagraIndexDestroy(h->idx); }
  if (h->sp) { cuvsCagraSearchParamsDestroy(h->sp); }
  if (h->ip) { cuvsCagraIndexParamsDestroy(h->ip); }
  if (h->res) {
    if (h->query_device) { cuvsRMMFree(h->res, h->query_device, h->query_capacity); }
    if (h->ids_device) { cuvsRMMFree(h->res, h->ids_device, h->ids_capacity); }
    if (h->distances_device) {
      cuvsRMMFree(h->res, h->distances_device, h->distances_capacity);
    }
    cuvsStreamSync(h->res);
    cuvsResourcesDestroy(h->res);
  }
  if (h->owns_stream) { cudaStreamDestroy(h->stream); }
  pthread_mutex_destroy(&h->mutex);
  free(h);
}

void *seekdb_cuvs_build(const float *base, long n, long dim)
{
  const double start = sk_now_ms();
  size_t bytes = 0;
  int pinned = 0, used_pinned = 0;
  const char *operation = "arguments";
  char error[512] = {0};
  DLManagedTensor dataset;
  int64_t shape[2] = {n, dim};
  sk_cuvs_index *h = NULL;
  if (!base || (uint64_t)n > UINT32_MAX || !sk_matrix_bytes(n, dim, sizeof(float), &bytes)) {
    fprintf(stderr, "[seekdb_cuvs] cagra_build status=error stage=arguments n=%ld dim=%ld\n", n, dim);
    return NULL;
  }
  h = (sk_cuvs_index *)calloc(1, sizeof(*h));
  if (!h) { return NULL; }
  if (pthread_mutex_init(&h->mutex, NULL) != 0) { free(h); return NULL; }
  operation = "device";
  if (cudaGetDevice(&h->device) != cudaSuccess) { goto fail; }
  operation = "resources";
  if (cuvsResourcesCreate(&h->res) != CUVS_SUCCESS) { goto fail; }
  operation = "stream_create";
  if (cudaStreamCreateWithFlags(&h->stream, cudaStreamNonBlocking) != cudaSuccess) { goto fail; }
  h->owns_stream = 1;
  operation = "stream_bind";
  if (cuvsStreamSet(h->res, h->stream) != CUVS_SUCCESS) { goto fail; }
  operation = "index_parameters";
  if (cuvsCagraIndexParamsCreate(&h->ip) != CUVS_SUCCESS) { goto fail; }
  operation = "search_parameters";
  if (cuvsCagraSearchParamsCreate(&h->sp) != CUVS_SUCCESS) { goto fail; }
  operation = "index_create";
  if (cuvsCagraIndexCreate(&h->idx) != CUVS_SUCCESS) { goto fail; }

  // Pin the existing contiguous input without an extra host/device matrix.
  // Bound page locking to 256 MiB; unsupported registration does not change
  // the backend or input: cuVS still builds on the GPU from pageable FP32.
  if (bytes >= 1024UL * 1024 && bytes <= 256UL * 1024 * 1024) {
    if (cudaHostRegister((void *)base, bytes, cudaHostRegisterDefault) == cudaSuccess) {
      pinned = 1;
      used_pinned = 1;
    } else {
      (void)cudaGetLastError();
    }
  }
  sk_tensor(&dataset, (void *)base, shape, kDLCPU, 0, kDLFloat);
  operation = "cagra_build";
  if (cuvsCagraBuild(h->res, h->ip, &dataset, h->idx) != CUVS_SUCCESS) { goto fail; }
  operation = "build_sync";
  if (cuvsStreamSync(h->res) != CUVS_SUCCESS) { goto fail; }
  if (pinned) {
    if (cudaHostUnregister((void *)base) != cudaSuccess) {
      operation = "host_unregister";
      goto fail;
    }
    pinned = 0;
  }
  h->n = n;
  h->dim = dim;
  fprintf(stderr, "[seekdb_cuvs] cagra_build status=ok backend=%s device=%d n=%ld dim=%ld dtype=fp32 host_pinned=%d bridge_ms=%.3f\n",
          SK_GPU_BACKEND, h->device, n, dim, used_pinned,
          sk_now_ms() - start);
  return h;

fail:
  // Preserve the diagnostic before cleanup calls overwrite thread-local errors.
  sk_last_error(error, sizeof(error));
  if (h->res) { cuvsStreamSync(h->res); }
  if (pinned) { cudaHostUnregister((void *)base); }
  fprintf(stderr, "[seekdb_cuvs] cagra_build status=error stage=%s n=%ld dim=%ld error=%s\n",
          operation, n, dim, error);
  sk_destroy(h);
  return NULL;
}

int seekdb_cuvs_search(void *handle, const float *query, long nq, long topk,
                       unsigned int *out_ids, float *out_dist)
{
  sk_cuvs_index *h = (sk_cuvs_index *)handle;
  size_t query_bytes = 0, ids_bytes = 0, distances_bytes = 0;
  int rc = 0, previous_device = 0, restore_device = 0;
  char error[512] = {0};
  DLManagedTensor queries, neighbors, distances;
  int64_t query_shape[2] = {nq, h ? h->dim : 0};
  int64_t result_shape[2] = {nq, topk};
  cuvsFilter filter;
  if (!h || !query || !out_ids || topk > h->n ||
      !sk_matrix_bytes(nq, h->dim, sizeof(float), &query_bytes) ||
      !sk_matrix_bytes(nq, topk, sizeof(unsigned int), &ids_bytes) ||
      !sk_matrix_bytes(nq, topk, sizeof(float), &distances_bytes)) {
    return 1;
  }
  if (pthread_mutex_lock(&h->mutex) != 0) { return 2; }
  if (cudaGetDevice(&previous_device) != cudaSuccess) { rc = 3; goto done; }
  if (previous_device != h->device) {
    if (cudaSetDevice(h->device) != cudaSuccess) { rc = 4; goto done; }
    restore_device = 1;
  }
  if (sk_reserve(h, (void **)&h->query_device, &h->query_capacity, query_bytes)) { rc = 10; goto done; }
  if (sk_reserve(h, (void **)&h->ids_device, &h->ids_capacity, ids_bytes)) { rc = 11; goto done; }
  if (sk_reserve(h, (void **)&h->distances_device, &h->distances_capacity, distances_bytes)) { rc = 12; goto done; }
  if (cudaMemcpyAsync(h->query_device, query, query_bytes, cudaMemcpyHostToDevice,
                       h->stream) != cudaSuccess) { rc = 13; goto done; }
  sk_tensor(&queries, h->query_device, query_shape, kDLCUDA, h->device, kDLFloat);
  sk_tensor(&neighbors, h->ids_device, result_shape, kDLCUDA, h->device, kDLUInt);
  sk_tensor(&distances, h->distances_device, result_shape, kDLCUDA, h->device, kDLFloat);
  // Clear row offsets so a partially filled search can never replay a previous
  // query from the reused workspace. Missing neighbors remain UINT32_MAX.
  if (cudaMemsetAsync(h->ids_device, 0xff, ids_bytes, h->stream) != cudaSuccess) {
    rc = 14; goto done;
  }
  filter.type = NO_FILTER;
  filter.addr = (uintptr_t)0;
  if (cuvsCagraSearch(h->res, h->sp, h->idx, &queries, &neighbors, &distances,
                      filter) != CUVS_SUCCESS) { rc = 15; goto done; }
  if (cudaMemcpyAsync(out_ids, h->ids_device, ids_bytes, cudaMemcpyDeviceToHost,
                       h->stream) != cudaSuccess) { rc = 16; goto done; }
  if (out_dist && cudaMemcpyAsync(out_dist, h->distances_device, distances_bytes,
                       cudaMemcpyDeviceToHost, h->stream) != cudaSuccess) { rc = 17; goto done; }
  if (cuvsStreamSync(h->res) != CUVS_SUCCESS) { rc = 18; goto done; }
  // A success code must never publish uninitialized/sentinel neighbor IDs.
  for (size_t i = 0; i < (size_t)nq * (size_t)topk; ++i) {
    if ((uint64_t)out_ids[i] >= (uint64_t)h->n || (out_dist && !isfinite(out_dist[i]))) {
      rc = 19;
      break;
    }
  }

done:
  if (rc) {
    sk_last_error(error, sizeof(error));
    // The caller can release/reuse its host buffers as soon as we return, even
    // after a partial enqueue or copy error. Drain the stream on ALL exits.
    cuvsStreamSync(h->res);
    fprintf(stderr, "[seekdb_cuvs] cagra_search status=error rc=%d error=%s\n", rc, error);
  }
  if (restore_device && cudaSetDevice(previous_device) != cudaSuccess) { rc = rc ? rc : 20; }
  pthread_mutex_unlock(&h->mutex);
  return rc;
}

void seekdb_cuvs_free(void *handle)
{
  sk_cuvs_index *h = (sk_cuvs_index *)handle;
  int previous_device = 0;
  if (!h) { return; }
  if (cudaGetDevice(&previous_device) != cudaSuccess ||
      (previous_device != h->device && cudaSetDevice(h->device) != cudaSuccess)) {
    fprintf(stderr, "[seekdb_cuvs] release status=error stage=device\n");
    return;
  }
  const int restore = previous_device != h->device;
  sk_destroy(h);
  if (restore) { cudaSetDevice(previous_device); }
}

int seekdb_cuvs_cagra_knn(const float *base, long n, long dim,
                          const float *query, long nq, long topk,
                          unsigned int *out_ids)
{
  void *h = seekdb_cuvs_build(base, n, dim);
  if (!h) { return 10; }
  int rc = seekdb_cuvs_search(h, query, nq, topk, out_ids, NULL);
  seekdb_cuvs_free(h);
  return rc;
}
