/* seekdb <-> hipVS: FP32/L2, small GPU graph with a wider MULTI_CTA frontier.
 * Only an index's workspace is reused. No vectors, graph or answers are shared
 * between indexes/runs. The default resource stream intentionally matches V5. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "seekdb_cuvs_bridge.h"
#include <dlfcn.h>
#include <cuvs/core/c_api.h>
#include <cuvs/neighbors/cagra.h>
#include <dlpack/dlpack.h>
#ifdef __HIP_PLATFORM_AMD__
#include <cuvs/cuda_runtime.h>
#else
#include <cuda_runtime.h>
#endif
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  cuvsResources_t res;
  cudaStream_t stream;
  cuvsCagraIndexParams_t ip;
  cuvsCagraSearchParams_t sp;
  cuvsCagraIndex_t idx;
  pthread_mutex_t mutex;
  int device;
  float *queries;
  unsigned int *neighbors;
  float *distances;
  size_t query_bytes, neighbor_bytes, distance_bytes;
  uint32_t *seen;
  uint32_t generation;
  long n, dim;
} sk_cuvs_index;

static const unsigned char sk_graph_magic[8] = {'S','K','C','G','R','0','0','1'};

static int sk_bytes(long rows, long cols, size_t item, size_t *bytes)
{
  if (rows <= 0 || cols <= 0 || item == 0 ||
      (uint64_t)rows > SIZE_MAX / item ||
      (uint64_t)cols > SIZE_MAX / ((size_t)rows * item)) return 0;
  *bytes = (size_t)rows * (size_t)cols * item;
  return 1;
}

static void sk_tensor(DLManagedTensor *t, void *data, int64_t *shape,
                      DLDeviceType device, int device_id, uint8_t code)
{
  memset(t, 0, sizeof(*t));
  t->dl_tensor.data = data;
  t->dl_tensor.device.device_type = device;
  t->dl_tensor.device.device_id = device_id;
  t->dl_tensor.ndim = 2;
  t->dl_tensor.dtype.code = code;
  t->dl_tensor.dtype.bits = 32;
  t->dl_tensor.dtype.lanes = 1;
  t->dl_tensor.shape = shape;
}

static void sk_error(const char *stage, int rc)
{
  const char *message = cuvsGetLastErrorText();
  fprintf(stderr, "[seekdb_cuvs] status=error stage=%s rc=%d error=%s\n",
          stage, rc, message ? message : "unavailable");
}

static void sk_destroy(sk_cuvs_index *h)
{
  if (!h) return;
  if (h->res) cuvsStreamSync(h->res);
  if (h->idx) cuvsCagraIndexDestroy(h->idx);
  if (h->sp) cuvsCagraSearchParamsDestroy(h->sp);
  if (h->ip) cuvsCagraIndexParamsDestroy(h->ip);
  if (h->res) {
    if (h->queries) cuvsRMMFree(h->res, h->queries, h->query_bytes);
    if (h->neighbors) cuvsRMMFree(h->res, h->neighbors, h->neighbor_bytes);
    if (h->distances) cuvsRMMFree(h->res, h->distances, h->distance_bytes);
    cuvsStreamSync(h->res);
    cuvsResourcesDestroy(h->res);
  }
  free(h->seen);
  pthread_mutex_destroy(&h->mutex);
  free(h);
}

static sk_cuvs_index *sk_create(long n, long dim)
{
  size_t bytes = 0;
  sk_cuvs_index *h = NULL;
  if ((uint64_t)n > UINT32_MAX || !sk_bytes(n, dim, sizeof(float), &bytes)) return NULL;
  h = (sk_cuvs_index *)calloc(1, sizeof(*h));
  if (!h) return NULL;
  if (pthread_mutex_init(&h->mutex, NULL) != 0) { free(h); return NULL; }
  if (cudaGetDevice(&h->device) != cudaSuccess) goto fail;
  if (cuvsResourcesCreate(&h->res) != CUVS_SUCCESS) goto fail;
  if (cuvsStreamGet(h->res, &h->stream) != CUVS_SUCCESS) goto fail;
  if (cuvsCagraIndexParamsCreate(&h->ip) != CUVS_SUCCESS) goto fail;
  if (cuvsCagraSearchParamsCreate(&h->sp) != CUVS_SUCCESS) goto fail;
  if (cuvsCagraIndexCreate(&h->idx) != CUVS_SUCCESS) goto fail;
  /* These are the frozen V5 quality parameters, not a reduced-quality profile. */
  h->ip->build_algo = NN_DESCENT;
  // Shape-only policy. A cheap graph is paired with a deliberately wide
  // frontier; reducing build iterations without this fails recall regression.
  h->ip->graph_degree = dim > 128 ? 64 : 32;
  h->ip->intermediate_graph_degree = 64;
  h->ip->nn_descent_niter = dim > 128 ? 3 : 5;
  h->n = n;
  h->dim = dim;
  return h;
fail:
  sk_error("create", 1);
  sk_destroy(h);
  return NULL;
}

/* Serialize calls on a handle, and preserve the caller's thread-local device. */
static int sk_enter(sk_cuvs_index *h, int *previous)
{
  if (pthread_mutex_lock(&h->mutex) != 0) return 1;
  if (cudaGetDevice(previous) != cudaSuccess ||
      (*previous != h->device && cudaSetDevice(h->device) != cudaSuccess)) {
    pthread_mutex_unlock(&h->mutex);
    return 1;
  }
  return 0;
}

static int sk_leave(sk_cuvs_index *h, int previous, int rc)
{
  /* Also drain partial enqueues on failure before host buffers can be released. */
  if (cuvsStreamSync(h->res) != CUVS_SUCCESS && rc == 0) rc = 18;
  if (previous != h->device && cudaSetDevice(previous) != cudaSuccess && rc == 0) rc = 20;
  pthread_mutex_unlock(&h->mutex);
  return rc;
}

/* NN-descent has short host OpenMP regions between GPU kernels. CPU-quota
 * containers may expose the host's 128 CPUs. Bound the current SDK task's ICV
 * only, then restore it; do not change process environment or VSAG settings.
 * seekdb exports its own omp_* names, so ELF-global lookup can target the wrong
 * runtime. Prefer the SDK's already-loaded libomp, without loading a new one. */
#if defined(__GNUC__)
#ifdef __cplusplus
extern "C" {
#endif
extern int omp_get_max_threads(void) __attribute__((weak));
extern void omp_set_num_threads(int) __attribute__((weak));
#ifdef __cplusplus
}
#endif
#endif

typedef struct {
  void *runtime;
  int (*get_threads)(void);
  void (*set_threads)(int);
  int previous;
} sk_omp_scope;

static sk_omp_scope sk_omp_begin(void)
{
  sk_omp_scope scope = {NULL, NULL, NULL, 0};
  scope.runtime = dlopen("libomp.so", RTLD_LAZY | RTLD_LOCAL | RTLD_NOLOAD);
  if (scope.runtime) {
    scope.get_threads = (int (*)(void))dlsym(scope.runtime, "omp_get_max_threads");
    scope.set_threads = (void (*)(int))dlsym(scope.runtime, "omp_set_num_threads");
  }
#if defined(__GNUC__)
  else {
    scope.get_threads = omp_get_max_threads;
    scope.set_threads = omp_set_num_threads;
  }
#endif
  if (scope.get_threads && scope.set_threads) {
    int previous = scope.get_threads();
    if (previous > 12) {
      scope.set_threads(12);
      scope.previous = previous;
    }
  }
  return scope;
}

static void sk_omp_end(sk_omp_scope *scope)
{
  if (scope->previous > 0) scope->set_threads(scope->previous);
  if (scope->runtime) dlclose(scope->runtime);
}

static int sk_reserve(sk_cuvs_index *h, void **buffer, size_t *capacity, size_t bytes)
{
  void *replacement = NULL;
  if (*capacity >= bytes) return 0;
  if (cuvsRMMAlloc(h->res, &replacement, bytes) != CUVS_SUCCESS) return 1;
  if (*buffer && cuvsRMMFree(h->res, *buffer, *capacity) != CUVS_SUCCESS) {
    cuvsRMMFree(h->res, replacement, bytes);
    return 1;
  }
  *buffer = replacement;
  *capacity = bytes;
  return 0;
}

void *seekdb_cuvs_build(const float *base, long n, long dim)
{
  DLManagedTensor dataset;
  int64_t shape[2] = {n, dim};
  sk_cuvs_index *h = NULL;
  if (!base || !(h = sk_create(n, dim))) return NULL;
  sk_tensor(&dataset, (void *)base, shape, kDLCPU, 0, kDLFloat);
  sk_omp_scope omp_scope = sk_omp_begin();
  int built = cuvsCagraBuild(h->res, h->ip, &dataset, h->idx) == CUVS_SUCCESS &&
      cuvsStreamSync(h->res) == CUVS_SUCCESS;
  sk_omp_end(&omp_scope);
  if (!built) {
    sk_error("build", 1);
    sk_destroy(h);
    return NULL;
  }
  return h;
}

int seekdb_cuvs_search(void *handle, const float *query, long nq, long topk,
                       unsigned int *out_ids, float *out_dist)
{
  sk_cuvs_index *h = (sk_cuvs_index *)handle;
  size_t qb = 0, nb = 0, db = 0, sb = 0, required_itopk = 0;
  int previous = 0, rc = 0;
  int64_t qs[2] = {nq, h ? h->dim : 0}, rs[2] = {nq, topk};
  DLManagedTensor qt, nt, dt;
  cuvsFilter filter;
  if (!h || !query || !out_ids || topk > h->n ||
      !sk_bytes(nq, h->dim, sizeof(float), &qb) ||
      !sk_bytes(nq, topk, sizeof(unsigned int), &nb) ||
      !sk_bytes(nq, topk, sizeof(float), &db) ||
      !sk_bytes(h->n, 1, sizeof(uint32_t), &sb) ||
      (uint64_t)topk > (SIZE_MAX - 31) / 4) return 1;
  if (sk_enter(h, &previous)) return 2;
  if (!h->seen) {
    h->seen = (uint32_t *)calloc(1, sb);
    if (!h->seen) { rc = 9; goto done; }
  }
  if (sk_reserve(h, (void **)&h->queries, &h->query_bytes, qb)) { rc = 10; goto done; }
  if (sk_reserve(h, (void **)&h->neighbors, &h->neighbor_bytes, nb)) { rc = 11; goto done; }
  if (sk_reserve(h, (void **)&h->distances, &h->distance_bytes, db)) { rc = 12; goto done; }
  if (cudaMemcpy(h->queries, query, qb, cudaMemcpyDefault) != cudaSuccess) { rc = 13; goto done; }
  // Initialize on the resource stream, not an unrelated default stream.
  if (cudaMemsetAsync(h->neighbors, 0xff, nb, h->stream) != cudaSuccess) { rc = 14; goto done; }
  sk_tensor(&qt, h->queries, qs, kDLCUDA, h->device, kDLFloat);
  sk_tensor(&nt, h->neighbors, rs, kDLCUDA, h->device, kDLUInt);
  sk_tensor(&dt, h->distances, rs, kDLCUDA, h->device, kDLFloat);
  required_itopk = (size_t)topk * 4;
  if (required_itopk < (h->dim > 128 ? 16384UL : 8192UL))
    required_itopk = h->dim > 128 ? 16384 : 8192;
  h->sp->itopk_size = (required_itopk + 31) / 32 * 32;
  h->sp->search_width = 4;
  h->sp->algo = MULTI_CTA;
  filter.type = NO_FILTER;
  filter.addr = (uintptr_t)0;
  if (cuvsCagraSearch(h->res, h->sp, h->idx, &qt, &nt, &dt, filter) != CUVS_SUCCESS) { rc = 15; goto done; }
  if (cuvsStreamSync(h->res) != CUVS_SUCCESS) { rc = 18; goto done; }
  if (cudaMemcpy(out_ids, h->neighbors, nb, cudaMemcpyDefault) != cudaSuccess) { rc = 16; goto done; }
  if (out_dist && cudaMemcpy(out_dist, h->distances, db, cudaMemcpyDefault) != cudaSuccess) { rc = 17; goto done; }
  for (long row = 0; row < nq; ++row) {
    if (++h->generation == 0) { memset(h->seen, 0, sb); h->generation = 1; }
    for (long col = 0; col < topk; ++col) {
      size_t at = (size_t)row * (size_t)topk + (size_t)col;
      unsigned int id = out_ids[at];
      if ((uint64_t)id >= (uint64_t)h->n || h->seen[id] == h->generation ||
          (out_dist && !isfinite(out_dist[at]))) { rc = 19; goto done; }
      h->seen[id] = h->generation;
    }
  }
done:
  if (rc) sk_error("search", rc);
  return sk_leave(h, previous, rc);
}

void seekdb_cuvs_free(void *handle)
{
  sk_cuvs_index *h = (sk_cuvs_index *)handle;
  int previous = 0, restore = 0;
  if (!h) return;
  if (cudaGetDevice(&previous) != cudaSuccess ||
      (previous != h->device && cudaSetDevice(h->device) != cudaSuccess)) {
    sk_error("free_device", 1);
    return;
  }
  restore = previous != h->device;
  sk_destroy(h);
  if (restore) cudaSetDevice(previous);
}

/* Keep the original, self-contained V5 bridge API for existing clients. */
int seekdb_cuvs_serialize(void *handle, const char *filename)
{
  sk_cuvs_index *h = (sk_cuvs_index *)handle;
  int previous = 0, rc = 0;
  if (!h || !filename || sk_enter(h, &previous)) return 1;
  if (cuvsCagraSerialize(h->res, filename, h->idx, true) != CUVS_SUCCESS) rc = 1;
  if (rc) sk_error("serialize", rc);
  return sk_leave(h, previous, rc);
}

void *seekdb_cuvs_deserialize(const char *filename, long n, long dim)
{
  sk_cuvs_index *h = NULL;
  int64_t actual_n = 0, actual_dim = 0;
  if (!filename || !(h = sk_create(n, dim))) return NULL;
  if (cuvsCagraDeserialize(h->res, filename, h->idx) != CUVS_SUCCESS ||
      cuvsStreamSync(h->res) != CUVS_SUCCESS ||
      cuvsCagraIndexGetSize(h->idx, &actual_n) != CUVS_SUCCESS ||
      cuvsCagraIndexGetDims(h->idx, &actual_dim) != CUVS_SUCCESS ||
      actual_n != n || actual_dim != dim) {
    sk_error("deserialize", 1);
    sk_destroy(h);
    return NULL;
  }
  return h;
}

/* The OB snapshot already contains every original FP32 vector and external ID.
 * Export only the *actual GPU-built* graph, avoiding a second vector payload.
 * This uses the frozen library's public C API, not a modified hipVS library. */
int seekdb_cuvs_serialize_graph(void *handle, const char *filename)
{
  sk_cuvs_index *h = (sk_cuvs_index *)handle;
  DLManagedTensor graph;
  FILE *file = NULL;
  unsigned char *chunk = NULL;
  size_t bytes = 0, chunk_bytes = 0;
  uint64_t shape[3] = {0, 0, 0};
  uint32_t extra[2] = {0, 0};
  int previous = 0, rc = 1;
  memset(&graph, 0, sizeof(graph));
  if (!h || !filename || sk_enter(h, &previous)) return 1;
  if (cuvsCagraIndexGetGraph(h->idx, &graph) != CUVS_SUCCESS ||
      cuvsStreamSync(h->res) != CUVS_SUCCESS) goto done;
  if (graph.dl_tensor.ndim != 2 || !graph.dl_tensor.shape || !graph.dl_tensor.data ||
      graph.dl_tensor.dtype.code != kDLUInt || graph.dl_tensor.dtype.bits != 32 ||
      graph.dl_tensor.dtype.lanes != 1 || graph.dl_tensor.shape[0] != h->n ||
      graph.dl_tensor.shape[1] <= 0 || graph.dl_tensor.shape[1] > h->n ||
      (graph.dl_tensor.strides && (graph.dl_tensor.strides[1] != 1 ||
       graph.dl_tensor.strides[0] != graph.dl_tensor.shape[1])) ||
      !sk_bytes(h->n, (long)graph.dl_tensor.shape[1], sizeof(uint32_t), &bytes)) goto done;
  shape[0] = (uint64_t)h->n;
  shape[1] = (uint64_t)h->dim;
  shape[2] = (uint64_t)graph.dl_tensor.shape[1];
  extra[0] = (uint32_t)h->ip->metric;
  chunk_bytes = bytes < 8UL * 1024 * 1024 ? bytes : 8UL * 1024 * 1024;
  chunk = (unsigned char *)malloc(chunk_bytes);
  file = fopen(filename, "wb");
  if (!chunk || !file || fwrite(sk_graph_magic, 1, 8, file) != 8 ||
      fwrite(shape, sizeof(uint64_t), 3, file) != 3 ||
      fwrite(extra, sizeof(uint32_t), 2, file) != 2) goto done;
  for (size_t offset = 0; offset < bytes; ) {
    size_t count = bytes - offset < chunk_bytes ? bytes - offset : chunk_bytes;
    const unsigned char *source = (const unsigned char *)graph.dl_tensor.data +
        graph.dl_tensor.byte_offset + offset;
    if (cudaMemcpy(chunk, source, count, cudaMemcpyDefault) != cudaSuccess ||
        fwrite(chunk, 1, count, file) != count) goto done;
    offset += count;
  }
  if (fflush(file) != 0) goto done;
  rc = 0;
done:
  if (file && fclose(file) != 0) rc = 1;
  free(chunk);
  if (graph.deleter) graph.deleter(&graph);
  if (rc) sk_error("serialize_graph", rc);
  return sk_leave(h, previous, rc);
}

void *seekdb_cuvs_deserialize_graph(const char *filename, const float *base, long n, long dim)
{
  sk_cuvs_index *h = NULL;
  FILE *file = NULL;
  unsigned char magic[8];
  uint64_t shape[3] = {0, 0, 0};
  uint32_t extra[2] = {0, 0};
  uint32_t *host_graph = NULL;
  size_t bytes = 0, dataset_bytes = 0;
  DLManagedTensor graph, dataset;
  int64_t gs[2] = {0, 0}, ds[2] = {n, dim};
  int64_t actual_n = 0, actual_dim = 0, actual_degree = 0;
  if (!filename || !base || !sk_bytes(n, dim, sizeof(float), &dataset_bytes) ||
      (uint64_t)n > UINT32_MAX || !(file = fopen(filename, "rb"))) return NULL;
  if (fread(magic, 1, 8, file) != 8 || memcmp(magic, sk_graph_magic, 8) != 0 ||
      fread(shape, sizeof(uint64_t), 3, file) != 3 ||
      fread(extra, sizeof(uint32_t), 2, file) != 2 ||
      shape[0] != (uint64_t)n || shape[1] != (uint64_t)dim ||
      shape[2] == 0 || shape[2] > (uint64_t)n || shape[2] > LONG_MAX ||
      extra[0] != (uint32_t)L2Expanded || extra[1] != 0 ||
      !sk_bytes(n, (long)shape[2], sizeof(uint32_t), &bytes)) goto fail;
  host_graph = (uint32_t *)malloc(bytes);
  if (!host_graph || fread(host_graph, 1, bytes, file) != bytes ||
      fgetc(file) != EOF || ferror(file)) goto fail;
  if (fclose(file) != 0) { file = NULL; goto fail; }
  file = NULL;
  h = sk_create(n, dim);
  if (!h) goto fail;
  gs[0] = n; gs[1] = (int64_t)shape[2];
  sk_tensor(&graph, host_graph, gs, kDLCPU, 0, kDLUInt);
  sk_tensor(&dataset, (void *)base, ds, kDLCPU, 0, kDLFloat);
  /* Host views make hipVS own device copies. Drain before releasing host_graph.
   * FromArgs restores a graph; it does not rebuild or compute neighbors on CPU. */
  if (cuvsCagraIndexFromArgs(h->res, L2Expanded, &graph, &dataset, h->idx) != CUVS_SUCCESS ||
      cuvsStreamSync(h->res) != CUVS_SUCCESS ||
      cuvsCagraIndexGetSize(h->idx, &actual_n) != CUVS_SUCCESS ||
      cuvsCagraIndexGetDims(h->idx, &actual_dim) != CUVS_SUCCESS ||
      cuvsCagraIndexGetGraphDegree(h->idx, &actual_degree) != CUVS_SUCCESS ||
      actual_n != n || actual_dim != dim || actual_degree != (int64_t)shape[2]) goto fail;
  free(host_graph);
  return h;
fail:
  if (file) fclose(file);
  sk_error("deserialize_graph", 1);
  sk_destroy(h);
  free(host_graph);
  return NULL;
}


int seekdb_cuvs_copy_graph(void *handle, unsigned *output, long first_row,
                           long rows, long *degree)
{
  sk_cuvs_index *h = (sk_cuvs_index *)handle;
  DLManagedTensor graph;
  size_t bytes = 0;
  int previous = 0, rc = 1;
  memset(&graph, 0, sizeof(graph));
  if (!h || !degree || first_row < 0 || rows < 0 || first_row > h->n ||
      rows > h->n - first_row || sk_enter(h, &previous)) return 1;
  if (cuvsCagraIndexGetGraph(h->idx, &graph) != CUVS_SUCCESS ||
      cuvsStreamSync(h->res) != CUVS_SUCCESS) goto done;
  {
    const DLTensor *g = &graph.dl_tensor;
    if (g->ndim != 2 || !g->shape || !g->data || g->shape[0] != h->n ||
        g->shape[1] <= 0 || g->shape[1] > h->n ||
        g->dtype.code != kDLUInt || g->dtype.bits != 32 || g->dtype.lanes != 1 ||
        (g->strides && (g->strides[1] != 1 || g->strides[0] != g->shape[1])) ||
        !sk_bytes(h->n, (long)g->shape[1], sizeof(unsigned), &bytes)) goto done;
    if (!output) { *degree = (long)g->shape[1]; rc = 0; goto done; }
    if (*degree != g->shape[1] || rows == 0 ||
        !sk_bytes(rows, *degree, sizeof(unsigned), &bytes)) goto done;
    if (cudaMemcpy(output, (const unsigned char *)g->data + g->byte_offset +
                   (size_t)first_row * (size_t)*degree * sizeof(unsigned),
                   bytes, cudaMemcpyDefault) != cudaSuccess) goto done;
  }
  rc = 0;
done:
  if (graph.deleter) graph.deleter(&graph);
  if (rc) sk_error("copy_graph", rc);
  return sk_leave(h, previous, rc);
}

void *seekdb_cuvs_from_graph(const float *base, const unsigned *edges,
                              long n, long dim, long degree)
{
  size_t bytes = 0, dataset_bytes = 0;
  sk_cuvs_index *h = NULL;
  DLManagedTensor graph, dataset;
  int64_t gs[2] = {n, degree}, ds[2] = {n, dim};
  int64_t actual_n = 0, actual_dim = 0, actual_degree = 0;
  if (!base || !edges || degree <= 0 || degree > n || (uint64_t)n > UINT32_MAX ||
      !sk_bytes(n, dim, sizeof(float), &dataset_bytes) ||
      !sk_bytes(n, degree, sizeof(unsigned), &bytes)) return NULL;
  for (size_t i = 0; i < bytes / sizeof(unsigned); ++i) {
    if (edges[i] >= (uint64_t)n) return NULL;
  }
  if (!(h = sk_create(n, dim))) return NULL;
  sk_tensor(&graph, (void *)edges, gs, kDLCPU, 0, kDLUInt);
  sk_tensor(&dataset, (void *)base, ds, kDLCPU, 0, kDLFloat);
  if (cuvsCagraIndexFromArgs(h->res, L2Expanded, &graph, &dataset, h->idx) != CUVS_SUCCESS ||
      cuvsStreamSync(h->res) != CUVS_SUCCESS ||
      cuvsCagraIndexGetSize(h->idx, &actual_n) != CUVS_SUCCESS ||
      cuvsCagraIndexGetDims(h->idx, &actual_dim) != CUVS_SUCCESS ||
      cuvsCagraIndexGetGraphDegree(h->idx, &actual_degree) != CUVS_SUCCESS ||
      actual_n != n || actual_dim != dim || actual_degree != degree) {
    sk_error("from_graph", 1);
    sk_destroy(h);
    return NULL;
  }
  return h;
}

int seekdb_cuvs_cagra_knn(const float *base, long n, long dim,
                          const float *query, long nq, long topk, unsigned int *out_ids)
{
  void *h = seekdb_cuvs_build(base, n, dim);
  int rc = 0;
  if (!h) return 10;
  rc = seekdb_cuvs_search(h, query, nq, topk, out_ids, NULL);
  seekdb_cuvs_free(h);
  return rc;
}
