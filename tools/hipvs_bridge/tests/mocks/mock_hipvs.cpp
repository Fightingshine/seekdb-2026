/* TEST DOUBLE ONLY. This file must never be linked into seekdb/real bridge. */
#include <mock_sdk.h>
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>
struct mock_index { int64_t n=0,dim=0,degree=0; std::vector<float> base;
  std::vector<uint32_t> graph; };
namespace {
std::recursive_mutex mutex;
mock_stats_t stats{};
std::map<void *,size_t> allocations;
std::string fault;
thread_local int device=0;
thread_local int omp_threads=128;
thread_local cudaStream_t initialized_on=nullptr;
bool fail(const char *operation) { if(fault==operation){fault.clear();return true;}return false; }
void release_view(DLManagedTensor *t) { std::lock_guard<std::recursive_mutex> g(mutex);
  delete[] t->dl_tensor.shape; t->dl_tensor.shape=nullptr; t->deleter=nullptr; --stats.views; }
}
extern "C" {
#ifdef MOCK_OMP_DSO_FIXTURE
int fixture_omp_threads(void);
#endif
#ifndef MOCK_NO_OMP
int omp_get_max_threads(void) { return omp_threads; }
void omp_set_num_threads(int value) { assert(value>0); omp_threads=value; }
#endif
mock_stats_t mock_stats(void) { std::lock_guard<std::recursive_mutex> g(mutex); return stats; }
void mock_fail_once(const char *op) { std::lock_guard<std::recursive_mutex> g(mutex); fault=op; }
const char *cuvsGetLastErrorText(void) { return "mock fault injection (not a GPU result)"; }
cuvsError_t cuvsResourcesCreate(cuvsResources_t *r) { std::lock_guard<std::recursive_mutex> g(mutex);
 if(fail("resources"))return CUVS_ERROR; *r=++stats.resources;return CUVS_SUCCESS; }
cuvsError_t cuvsResourcesDestroy(cuvsResources_t) { std::lock_guard<std::recursive_mutex> g(mutex);--stats.resources;return CUVS_SUCCESS; }
cuvsError_t cuvsStreamGet(cuvsResources_t r,cudaStream_t *s) { std::lock_guard<std::recursive_mutex> g(mutex);if(fail("stream"))return CUVS_ERROR;*s=(void *)r;return CUVS_SUCCESS; }
cuvsError_t cuvsStreamSync(cuvsResources_t) { std::lock_guard<std::recursive_mutex> g(mutex);++stats.syncs;return fail("sync")?CUVS_ERROR:CUVS_SUCCESS; }
cuvsError_t cuvsRMMAlloc(cuvsResources_t,void **p,size_t n) { std::lock_guard<std::recursive_mutex> g(mutex);
 if(fail("alloc"))return CUVS_ERROR; *p=std::malloc(n);if(!*p)return CUVS_ERROR;
 allocations[*p]=n;++stats.buffers;++stats.allocs;return CUVS_SUCCESS; }
cuvsError_t cuvsRMMFree(cuvsResources_t,void *p,size_t n) { std::lock_guard<std::recursive_mutex> g(mutex);
 assert(allocations.count(p)&&allocations[p]==n); if(fail("free"))return CUVS_ERROR;
 allocations.erase(p);std::free(p);--stats.buffers;return CUVS_SUCCESS; }
cuvsError_t cuvsCagraIndexParamsCreate(cuvsCagraIndexParams_t *p) {
 std::lock_guard<std::recursive_mutex> g(mutex);if(fail("index_params"))return CUVS_ERROR;
 *p=(cuvsCagraIndexParams_t)std::calloc(1,sizeof(**p));++stats.index_params;return CUVS_SUCCESS; }
cuvsError_t cuvsCagraIndexParamsDestroy(cuvsCagraIndexParams_t p) {
 std::lock_guard<std::recursive_mutex> g(mutex);std::free(p);--stats.index_params;return CUVS_SUCCESS; }
cuvsError_t cuvsCagraSearchParamsCreate(cuvsCagraSearchParams_t *p) {
 std::lock_guard<std::recursive_mutex> g(mutex);if(fail("search_params"))return CUVS_ERROR;
 *p=(cuvsCagraSearchParams_t)std::calloc(1,sizeof(**p));(*p)->itopk_size=64;++stats.search_params;return CUVS_SUCCESS; }
cuvsError_t cuvsCagraSearchParamsDestroy(cuvsCagraSearchParams_t p) {
 std::lock_guard<std::recursive_mutex> g(mutex);std::free(p);--stats.search_params;return CUVS_SUCCESS; }
cuvsError_t cuvsCagraIndexCreate(cuvsCagraIndex_t *p) { std::lock_guard<std::recursive_mutex> g(mutex);
 if(fail("index"))return CUVS_ERROR;*p=new mock_index();++stats.indexes;return CUVS_SUCCESS; }
cuvsError_t cuvsCagraIndexDestroy(cuvsCagraIndex_t p) { std::lock_guard<std::recursive_mutex> g(mutex);
 delete p;--stats.indexes;return CUVS_SUCCESS; }
cuvsError_t cuvsCagraBuild(cuvsResources_t,cuvsCagraIndexParams_t p,DLManagedTensor *b,cuvsCagraIndex_t x) {
 std::lock_guard<std::recursive_mutex> g(mutex);
#ifdef MOCK_OMP_DSO_FIXTURE
 stats.last_build_omp_threads=fixture_omp_threads();
#else
 stats.last_build_omp_threads=omp_threads;
#endif
 if(fail("build"))return CUVS_ERROR;
 assert(p->build_algo==NN_DESCENT&&p->graph_degree==(b->dl_tensor.shape[1]>128?64U:32U)&&p->intermediate_graph_degree==64&&p->nn_descent_niter==(b->dl_tensor.shape[1]>128?3U:5U));
 assert(b->dl_tensor.device.device_type==kDLCPU&&b->dl_tensor.dtype.bits==32);
 x->n=b->dl_tensor.shape[0];x->dim=b->dl_tensor.shape[1];x->degree=p->graph_degree;
 const float *f=(float *)b->dl_tensor.data;x->base.assign(f,f+x->n*x->dim);
 x->graph.resize(x->n*x->degree);for(size_t i=0;i<x->graph.size();++i)x->graph[i]=i%x->n;
 ++stats.builds;return CUVS_SUCCESS;
}
cuvsError_t cuvsCagraSearch(cuvsResources_t res,cuvsCagraSearchParams_t p,cuvsCagraIndex_t x,
 DLManagedTensor *q,DLManagedTensor *n,DLManagedTensor *d,cuvsFilter) {
 std::lock_guard<std::recursive_mutex> g(mutex);++stats.searches;stats.last_itopk=p->itopk_size;
 if(fail("search"))return CUVS_ERROR;
 int64_t nq=q->dl_tensor.shape[0],k=n->dl_tensor.shape[1];
 assert(p->itopk_size>=(x->dim>128?16384U:8192U)&&p->itopk_size>=(size_t)k*4&&p->search_width==4&&p->algo==MULTI_CTA);
 assert(q->dl_tensor.device.device_id==device);assert(initialized_on==(void *)res);
 auto *query=(float *)q->dl_tensor.data;auto *ids=(uint32_t *)n->dl_tensor.data;auto *dist=(float *)d->dl_tensor.data;
 std::vector<std::pair<float,uint32_t>> ordered(x->n);
 for(int64_t row=0;row<nq;++row){
  for(int64_t i=0;i<x->n;++i){float distance=0;for(int64_t j=0;j<x->dim;++j){float v=query[row*x->dim+j]-x->base[i*x->dim+j];distance+=v*v;}ordered[i]={distance,(uint32_t)i};}
  std::partial_sort(ordered.begin(),ordered.begin()+k,ordered.end());
  for(int64_t j=0;j<k;++j){ids[row*k+j]=ordered[j].second;dist[row*k+j]=ordered[j].first;}
 }
 if(fail("duplicate")&&k>1)ids[1]=ids[0];
 if(fail("invalid_id"))ids[0]=x->n;
 if(fail("partial"))ids[0]=UINT32_MAX;
 if(fail("nan"))dist[0]=NAN;
 return CUVS_SUCCESS;
}
cuvsError_t cuvsCagraIndexGetSize(cuvsCagraIndex_t x,int64_t *v){*v=x->n;return CUVS_SUCCESS;}
cuvsError_t cuvsCagraIndexGetDims(cuvsCagraIndex_t x,int64_t *v){*v=x->dim;return CUVS_SUCCESS;}
cuvsError_t cuvsCagraIndexGetGraphDegree(cuvsCagraIndex_t x,int64_t *v){*v=x->degree;return CUVS_SUCCESS;}
cuvsError_t cuvsCagraIndexGetGraph(cuvsCagraIndex_t x,DLManagedTensor *t){
 std::lock_guard<std::recursive_mutex> g(mutex);if(fail("graph_view"))return CUVS_ERROR;
 std::memset(t,0,sizeof(*t));t->dl_tensor.data=x->graph.data();t->dl_tensor.device={kDLCUDA,device};
 t->dl_tensor.ndim=2;t->dl_tensor.dtype={kDLUInt,32,1};t->dl_tensor.shape=new int64_t[2]{x->n,x->degree};
 t->deleter=release_view;++stats.views;return CUVS_SUCCESS;
}
cuvsError_t cuvsCagraIndexFromArgs(cuvsResources_t,cuvsDistanceType,DLManagedTensor *g,DLManagedTensor *b,cuvsCagraIndex_t x){
 std::lock_guard<std::recursive_mutex> lock(mutex);if(fail("import"))return CUVS_ERROR;
 assert(g->dl_tensor.device.device_type==kDLCPU&&b->dl_tensor.device.device_type==kDLCPU);
 x->n=b->dl_tensor.shape[0];x->dim=b->dl_tensor.shape[1];x->degree=g->dl_tensor.shape[1];
 auto *f=(float *)b->dl_tensor.data;auto *edges=(uint32_t *)g->dl_tensor.data;
 x->base.assign(f,f+x->n*x->dim);x->graph.assign(edges,edges+x->n*x->degree);++stats.imports;return CUVS_SUCCESS;
}
cuvsError_t cuvsCagraSerialize(cuvsResources_t,const char *name,cuvsCagraIndex_t x,bool include){
 std::lock_guard<std::recursive_mutex> g(mutex);if(fail("serialize"))return CUVS_ERROR;assert(include);
 FILE *f=std::fopen(name,"wb");if(!f)return CUVS_ERROR;int64_t shape[3]={x->n,x->dim,x->degree};
 bool ok=std::fwrite("NATIVE00",1,8,f)==8&&std::fwrite(shape,8,3,f)==3&&
  std::fwrite(x->base.data(),4,x->base.size(),f)==x->base.size()&&std::fwrite(x->graph.data(),4,x->graph.size(),f)==x->graph.size();
 if(std::fclose(f))ok=false;return ok?CUVS_SUCCESS:CUVS_ERROR;
}
cuvsError_t cuvsCagraDeserialize(cuvsResources_t,const char *name,cuvsCagraIndex_t x){
 std::lock_guard<std::recursive_mutex> g(mutex);if(fail("deserialize"))return CUVS_ERROR;
 FILE *f=std::fopen(name,"rb");if(!f)return CUVS_ERROR;char magic[8];int64_t shape[3];
 bool ok=std::fread(magic,1,8,f)==8&&!std::memcmp(magic,"NATIVE00",8)&&std::fread(shape,8,3,f)==3;
 if(ok){x->n=shape[0];x->dim=shape[1];x->degree=shape[2];x->base.resize(x->n*x->dim);x->graph.resize(x->n*x->degree);
  ok=std::fread(x->base.data(),4,x->base.size(),f)==x->base.size()&&std::fread(x->graph.data(),4,x->graph.size(),f)==x->graph.size();}
 std::fclose(f);return ok?CUVS_SUCCESS:CUVS_ERROR;
}
cudaError_t cudaGetDevice(int *v){std::lock_guard<std::recursive_mutex> g(mutex);if(fail("device"))return 1;*v=device;return cudaSuccess;}
cudaError_t cudaSetDevice(int v){device=v;return cudaSuccess;}
cudaError_t cudaMemcpy(void *to,const void *from,size_t n,int){std::lock_guard<std::recursive_mutex> g(mutex);if(fail("copy"))return 1;std::memcpy(to,from,n);return cudaSuccess;}
cudaError_t cudaMemsetAsync(void *to,int value,size_t n,cudaStream_t stream){initialized_on=stream;return cudaMemset(to,value,n);}
cudaError_t cudaMemset(void *to,int value,size_t n){std::lock_guard<std::recursive_mutex> g(mutex);if(fail("memset"))return 1;std::memset(to,value,n);return cudaSuccess;}
}
