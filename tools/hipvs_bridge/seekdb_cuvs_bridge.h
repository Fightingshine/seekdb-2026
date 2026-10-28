#ifndef SEEKDB_CUVS_BRIDGE_H
#define SEEKDB_CUVS_BRIDGE_H
#ifdef __cplusplus
extern "C" {
#endif
/* One-shot: build a CAGRA index over base (n x dim, row-major f32) on the GPU and
 * search queries (nq x dim), writing top-k uint32 neighbor ids to out_ids
 * (length nq*topk). Returns 0 on success, non-zero on error. */
int seekdb_cuvs_cagra_knn(const float* base, long n, long dim,
                          const float* query, long nq, long topk,
                          unsigned int* out_ids);

/* Build-once / search-many (used by seekdb's ob_vsag_adaptor GPU path).
 *  - seekdb_cuvs_build: builds a CAGRA index on the GPU from base (n x dim,
 *    row-major f32) and returns an opaque handle (NULL on error). cuVS copies
 *    the dataset to the device, so `base` may be freed after this returns.
 *  - seekdb_cuvs_search: runs top-k search for nq queries (row-major f32, dim
 *    cols), writing uint32 row offsets to out_ids[nq*topk] and (if non-NULL) L2
 *    distances to out_dist[nq*topk]. Returns 0 on success.
 *    Scratch allocations up to 8 MiB and dimension-aware search parameters are
 *    cached per handle. Larger scratch allocations are released after the
 *    request; failed releases are retried before further searches. Calls
 *    sharing a handle, including serialize/free, must be serialized as in the
 *    vector adaptor.
 *  - seekdb_cuvs_free: releases the handle.
 * All ROCm/cuVS state lives inside the .so; seekdb only ever sees these C symbols. */
void* seekdb_cuvs_build(const float* base, long n, long dim);
int   seekdb_cuvs_search(void* handle, const float* query, long nq, long topk,
                         unsigned int* out_ids, float* out_dist);
void  seekdb_cuvs_free(void* handle);
/* V5 snapshot APIs retain the GPU graph and original FP32 dataset. A reloaded
 * handle starts with no search scratch; n/dim must match the stored snapshot. */
int seekdb_cuvs_serialize(void* handle, const char* filename);
void* seekdb_cuvs_deserialize(const char* filename, long n, long dim);
/* Compact snapshots store one FP32 dataset plus the unchanged uint32 GPU graph.
 * copy_graph(NULL output) obtains the degree. Otherwise *degree must match and
 * output holds rows*degree values starting at first_row. The handle is borrowed.
 * from_graph copies both host arrays into a new GPU index without building one;
 * inputs may be freed on return. These APIs always use FP32 and L2Expanded. */
int seekdb_cuvs_copy_graph(void* handle, unsigned int* output, long first_row,
                           long rows, long* degree);
void* seekdb_cuvs_from_graph(const float* base, const unsigned int* graph,
                              long n, long dim, long degree);
#ifdef __cplusplus
}
#endif
#endif
