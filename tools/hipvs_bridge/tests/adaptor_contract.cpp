// Includes the actual GPU block extracted from ob_vsag_adaptor.cpp by the runner.
// This validates integration control flow with a MOCK SDK, not a live database.
#include <algorithm>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <vector>
#include <unistd.h>
#include "lib/vector/cuvs_worker.h"
#ifdef OB_BUILD_CUVS
#include "seekdb_cuvs_bridge.h"
#include <mock_sdk.h>
#endif
#define LOG_INFO(...) ((void)0)
#define LOG_WARN(...) ((void)0)
static constexpr int OB_SUCCESS=0,OB_ERR_UNEXPECTED=-4000,OB_ERR_VSAG_RETURN_ERROR=-4001;
namespace vsag { struct Allocator {
 void *Allocate(size_t n){return std::malloc(n);}void Deallocate(void *p){std::free(p);}
}; }
struct FilterInterface { virtual bool test(int64_t) const=0;virtual ~FilterInterface()=default; };
struct ObTimeUtility { static int64_t current_time(){return std::chrono::duration_cast<std::chrono::microseconds>(
 std::chrono::system_clock::now().time_since_epoch()).count();} };
#include "adaptor_gpu.inc"
using namespace oceanbase::common::obvsag;
int main(){
#ifndef OB_BUILD_CUVS
 assert(!ob_cuvs_enabled());assert(!seekdb_cuvs_build(nullptr,1,1));
 std::cout<<"PASS adaptor_contract: GPU-disabled stubs compile and remain inert\n";
#else
 const int n=512,dim=8;int key=1,key2=2,key3=3;std::vector<float> base(n*dim);
 std::vector<int64_t> vids(n);for(int i=0;i<n;++i){vids[i]=90000000-i*17;for(int j=0;j<dim;++j)base[i*dim+j]=i+j*.01f;}
 auto assert_clean=[](){auto st=mock_stats();assert(!st.resources&&!st.indexes&&!st.buffers&&!st.views);};
 ob_cuvs_register(&key,base.data(),vids.data(),dim,n);
 auto search=[&](void *k,int at){const float *dist=nullptr;const int64_t *ids=nullptr;int64_t count=0;
  assert(ob_cuvs_try_search(k,nullptr,base.data()+at*dim,dim,10,dist,ids,count,nullptr,false));
  assert(count==10&&ids[0]==vids[at]&&dist[0]==0);std::free((void *)ids);std::free((void *)dist);};
 search(&key,10);
 std::vector<int64_t> batch_ids(300);std::vector<float> batch_dist(300);
 assert(cuvs_knn_search_batch(&key,base.data()+10*dim,3,100,batch_ids.data(),batch_dist.data())==3);
 for(int row=0;row<3;++row)assert(batch_ids[row*100]==vids[10+row]&&batch_dist[row*100]==0);
 assert(cuvs_knn_search_batch(&key,base.data(),std::numeric_limits<long>::max(),100,batch_ids.data(),batch_dist.data())==0);
 unsigned raw_ids[10];float raw_dist[10];
 assert(cuvs_batch_knn(base.data(),n,dim,base.data(),1,10,raw_ids,raw_dist)==1);
 assert(raw_ids[0]==0&&raw_dist[0]==0);
 std::stringstream snapshot;int rc=-1;assert(ob_cuvs_serialize(&key,snapshot,rc)&&rc==OB_SUCCESS);
 auto bytes=snapshot.str();assert(bytes.substr(0,8)=="OBCUVS03");
 // 32-byte outer header + external IDs + exactly one FP32 payload + compact graph.
 assert(bytes.size()==32+n*8+n*dim*4+40+n*32*4);
 // A graph streamed directly into the outer snapshot stays readable by the
 // pre-combination file API: no incompatible OBCUVS03 schema was introduced.
 ObCuvsSnapshotFile compat;
 const size_t graph_start=32+n*8+n*dim*4;
 assert(std::fwrite(bytes.data()+graph_start,1,bytes.size()-graph_start,compat.file_)==bytes.size()-graph_start);
 assert(std::fflush(compat.file_)==0);
 void *old_reader=seekdb_cuvs_deserialize_graph(compat.path_,base.data(),n,dim);assert(old_reader);
 seekdb_cuvs_free(old_reader);
 auto builds=mock_stats().builds;ob_cuvs_erase(&key);assert_clean();
 snapshot.seekg(8);assert(ob_cuvs_deserialize(&key2,dim,snapshot,true)==OB_SUCCESS);
 assert(mock_stats().builds==builds);search(&key2,12);
 std::stringstream truncated(bytes.substr(8,bytes.size()-17));assert(ob_cuvs_deserialize(&key3,dim,truncated,true)!=OB_SUCCESS);
 assert(g_ob_cuvs_reg.find(&key3)==g_ob_cuvs_reg.end());
 for(int mode=0;mode<4;++mode) {
  std::string bad=bytes.substr(8);
  const size_t graph_start_after_magic=24+n*8+n*dim*4;
  if(mode==0)bad[graph_start_after_magic]='X';
  if(mode==1)std::memset(&bad[graph_start_after_magic+24],0xff,8);
  if(mode==2)std::memset(&bad[graph_start_after_magic+40],0xff,4);
  if(mode==3)bad[graph_start_after_magic+36]=1;
  std::stringstream damaged(bad);assert(ob_cuvs_deserialize(&key3,dim,damaged,true)!=OB_SUCCESS);
  assert(g_ob_cuvs_reg.find(&key3)==g_ob_cuvs_reg.end());
 }
 // Legacy OBCUVS02 payload from the original bridge API stays readable.
 ObCuvsSnapshotFile legacy;auto ent=g_ob_cuvs_reg[&key2];assert(!seekdb_cuvs_serialize(ent->bridge_.get(),legacy.path_));
 std::fseek(legacy.file_,0,SEEK_END);uint64_t graph_bytes=std::ftell(legacy.file_);std::rewind(legacy.file_);
 std::string graph(graph_bytes,'\0');assert(std::fread(&graph[0],1,graph.size(),legacy.file_)==graph.size());
 std::stringstream old;int32_t d=dim,reserved=0;int64_t count=n;
 old.write((char *)&graph_bytes,8);old.write((char *)&d,4);old.write((char *)&reserved,4);old.write((char *)&count,8);
 old.write((char *)vids.data(),vids.size()*8);old.write((char *)base.data(),base.size()*4);old.write(graph.data(),graph.size());
 assert(ob_cuvs_deserialize(&key3,dim,old,false)==OB_SUCCESS);search(&key3,14);ob_cuvs_erase(&key3);
 // An appended row must not be answered using the stale, previously built graph.
 int64_t extra_id=123;ob_cuvs_add(&key2,base.data(),&extra_id,dim,1);
 const float *dist=nullptr;const int64_t *ids=nullptr;int64_t result_size=0;
 assert(!ob_cuvs_try_search(&key2,nullptr,base.data(),dim,10,dist,ids,result_size,nullptr,false));
 assert(!ob_cuvs_try_search(&key2,nullptr,base.data(),dim+1,10,dist,ids,result_size,nullptr,false));
 // All finite half bit patterns round-trip, including signed zero/subnormals.
 for(unsigned h=0;h<65536;++h) {
  if((h&0x7c00U)==0x7c00U)continue;
  assert(f32_to_f16_bits(f16_bits_to_f32(static_cast<uint16_t>(h)))==h);
 }
 std::vector<float> exact(base.size());for(size_t i=0;i<exact.size();++i)exact[i]=static_cast<float>(i%128);
 exact[0]=-0.0f;assert(ob_cuvs_lossless_half(exact));
 ob_cuvs_register(&key3,exact.data(),vids.data(),dim,n);
 std::stringstream half_snapshot;assert(ob_cuvs_serialize(&key3,half_snapshot,rc)&&rc==OB_SUCCESS);
 auto half_bytes=half_snapshot.str();assert(half_bytes.substr(0,8)=="OBCUVS05");
 assert(half_bytes.size()==32+n*8+n*dim*2+40+n*32*4);ob_cuvs_erase(&key3);
 half_snapshot.seekg(8);assert(ob_cuvs_deserialize(&key3,dim,half_snapshot,true,true)==OB_SUCCESS);
 assert(std::memcmp(g_ob_cuvs_reg[&key3]->buf_vecs_.data(),exact.data(),exact.size()*sizeof(float))==0);
 ob_cuvs_erase(&key3);
 exact[1]=0.1f;assert(!ob_cuvs_lossless_half(exact));exact[1]=70000;assert(!ob_cuvs_lossless_half(exact));
 exact[1]=1e-9f;assert(!ob_cuvs_lossless_half(exact));exact[1]=std::numeric_limits<float>::infinity();assert(!ob_cuvs_lossless_half(exact));
 ob_cuvs_erase(&key2);assert_clean();
 std::cout<<"PASS adaptor_contract: ID mapping, compact persistence, legacy reload, stale/invalid inputs (MOCK ONLY)\n";
#endif
}
