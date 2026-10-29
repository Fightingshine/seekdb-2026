// CPU test double contract, not GPU correctness/performance evidence.
#include "seekdb_cuvs_bridge.h"
#include <mock_sdk.h>
#include <cassert>
#include <cmath>
#include <climits>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>
#include <iostream>
static void clean() {
 auto s=mock_stats();assert(!s.resources&&!s.indexes&&!s.index_params&&!s.search_params&&!s.views&&!s.buffers);
}
int main(int argc,char **argv) {
 assert(argc==2);std::string dir=argv[1];const long n=512,dim=8;
 std::vector<float> base(n*dim);for(long i=0;i<n;++i)for(long j=0;j<dim;++j)base[i*dim+j]=float(i)+j*.01f;
 std::vector<unsigned> ids(4096);std::vector<float> dist(4096);
 assert(!seekdb_cuvs_build(nullptr,n,dim));assert(!seekdb_cuvs_build(base.data(),0,dim));
 assert(!seekdb_cuvs_build(base.data(),n,-1));assert(!seekdb_cuvs_build(base.data(),LONG_MAX,dim));
 omp_set_num_threads(64);
 for(auto stage:{"device","resources","stream","index_params","search_params","index","build","sync"}){
  mock_fail_once(stage);assert(!seekdb_cuvs_build(base.data(),n,dim));
  assert(omp_get_max_threads()==64);clean();
 }
 for(int threads:{1,4,12,64,128}) {
  omp_set_num_threads(threads);
  void *limited=seekdb_cuvs_build(base.data(),n,dim);assert(limited);
  assert(mock_stats().last_build_omp_threads>0);
  assert(mock_stats().last_build_omp_threads<=std::min(threads,12));
  assert(omp_get_max_threads()==threads);
  seekdb_cuvs_free(limited);clean();
 }
 omp_set_num_threads(64);
 std::thread isolated([&] {
  omp_set_num_threads(4);void *local=seekdb_cuvs_build(base.data(),n,dim);assert(local);
  assert(omp_get_max_threads()==4);seekdb_cuvs_free(local);
 });isolated.join();assert(omp_get_max_threads()==64);clean();
 void *h=seekdb_cuvs_build(base.data(),n,dim);assert(h);
 assert(mock_stats().last_build_omp_threads<=12&&omp_get_max_threads()==64);
 auto check=[&](long row,long k,long nq){assert(seekdb_cuvs_search(h,base.data()+row*dim,nq,k,ids.data(),dist.data())==0);
  assert(ids[0]==(unsigned)row&&dist[0]==0);for(long q=0;q<nq;++q){for(long j=0;j<k;++j){assert(ids[q*k+j]<(unsigned)n);assert(std::isfinite(dist[q*k+j]));for(long l=0;l<j;++l)assert(ids[q*k+j]!=ids[q*k+l]);}}};
 check(0,10,1);auto first=mock_stats();for(int i=0;i<8;++i)check(300,10,1);
 assert(mock_stats().allocs==first.allocs);check(10,100,4);auto grown=mock_stats();check(20,100,4);
 assert(mock_stats().allocs==grown.allocs);check(0,10,1);assert(mock_stats().last_itopk==8192);
 assert(seekdb_cuvs_search(h,base.data(),1,n+1,ids.data(),dist.data())!=0);
 assert(seekdb_cuvs_search(h,base.data(),LONG_MAX,100,ids.data(),dist.data())!=0);
 assert(seekdb_cuvs_search(h,base.data(),1,0,ids.data(),dist.data())!=0);
 assert(seekdb_cuvs_search(h,base.data(),1,10,nullptr,dist.data())!=0);
 for(auto stage:{"copy","memset","search","duplicate","invalid_id","partial","nan","sync"}){
  mock_fail_once(stage);auto syncs=mock_stats().syncs;
  assert(seekdb_cuvs_search(h,base.data(),1,10,ids.data(),dist.data())!=0);
  assert(mock_stats().syncs>syncs);check(0,10,1);
 }
 // A failed growth must leave the previous workspace live and reusable.
 mock_fail_once("alloc");assert(seekdb_cuvs_search(h,base.data(),8,100,ids.data(),dist.data())!=0);check(0,10,1);
 mock_fail_once("free");assert(seekdb_cuvs_search(h,base.data(),8,100,ids.data(),dist.data())!=0);check(0,10,1);
 assert(cudaSetDevice(1)==cudaSuccess);check(0,10,1);int current=-1;cudaGetDevice(&current);assert(current==1);cudaSetDevice(0);
 std::vector<std::thread> clients;for(int c=0;c<4;++c)clients.emplace_back([&,c]{
  unsigned out[10];float ds[10];for(int i=0;i<16;++i){assert(!seekdb_cuvs_search(h,base.data()+c*dim,1,10,out,ds));assert(out[0]==(unsigned)c);}});
 for(auto &t:clients)t.join();
 // Bounded row views and direct import share the original index ownership rules.
 long degree=0;assert(!seekdb_cuvs_copy_graph(h,nullptr,0,0,&degree));assert(degree==32);
 std::vector<unsigned> edges(n*degree);assert(!seekdb_cuvs_copy_graph(h,edges.data(),0,n,&degree));
 assert(!mock_stats().views);long wrong_degree=degree+1;
 assert(seekdb_cuvs_copy_graph(h,edges.data(),0,1,&wrong_degree));
 assert(seekdb_cuvs_copy_graph(h,edges.data(),n,1,&degree));
 for(auto stage:{"graph_view","copy","sync"}) {mock_fail_once(stage);
  assert(seekdb_cuvs_copy_graph(h,edges.data(),0,1,&degree));assert(!mock_stats().views);}
 auto before_import=mock_stats().builds;
 void *direct=seekdb_cuvs_from_graph(base.data(),edges.data(),n,dim,degree);assert(direct);
 assert(mock_stats().builds==before_import);assert(!seekdb_cuvs_search(direct,base.data(),1,10,ids.data(),dist.data()));
 assert(ids[0]==0);seekdb_cuvs_free(direct);
 unsigned old_edge=edges[0];edges[0]=n;assert(!seekdb_cuvs_from_graph(base.data(),edges.data(),n,dim,degree));
 edges[0]=old_edge;assert(!seekdb_cuvs_from_graph(nullptr,edges.data(),n,dim,degree));
 for(auto stage:{"import","sync"}) {mock_fail_once(stage);
  assert(!seekdb_cuvs_from_graph(base.data(),edges.data(),n,dim,degree));}
 auto native=dir+"/native.cagra",compact=dir+"/compact.cagra";
 assert(!seekdb_cuvs_serialize(h,native.c_str()));assert(!seekdb_cuvs_serialize_graph(h,compact.c_str()));assert(!mock_stats().views);
 std::ifstream file(compact,std::ios::binary);std::string bytes{std::istreambuf_iterator<char>(file),{}};
 assert(bytes.size()==40+n*32*4);assert(!std::memcmp(bytes.data(),"SKCGR001",8));
 auto builds=mock_stats().builds;void *loaded=seekdb_cuvs_deserialize_graph(compact.c_str(),base.data(),n,dim);assert(loaded);
 assert(mock_stats().builds==builds&&mock_stats().imports>0);
 // Imported graph/dataset are owned by hipVS; the original input can disappear.
 std::vector<float> original=base;base.assign(base.size(),-999);assert(!seekdb_cuvs_search(loaded,original.data(),1,10,ids.data(),dist.data()));assert(ids[0]==0&&dist[0]==0);base=original;
 seekdb_cuvs_free(loaded);loaded=seekdb_cuvs_deserialize(native.c_str(),n,dim);assert(loaded);seekdb_cuvs_free(loaded);
 assert(!seekdb_cuvs_deserialize(native.c_str(),n,dim+1));
 for(auto stage:{"graph_view","copy"}){mock_fail_once(stage);assert(seekdb_cuvs_serialize_graph(h,compact.c_str())!=0);assert(!mock_stats().views);}
 assert(!seekdb_cuvs_serialize_graph(h,compact.c_str()));
 assert(!seekdb_cuvs_deserialize_graph(compact.c_str(),base.data(),n,dim+1));
 mock_fail_once("import");assert(!seekdb_cuvs_deserialize_graph(compact.c_str(),base.data(),n,dim));
 for(int mode=0;mode<6;++mode){auto damaged=bytes;
  if(mode==0)damaged[0]='X';if(mode==1)damaged.resize(20);if(mode==2)damaged.resize(damaged.size()-1);
  if(mode==3)damaged.push_back('X');if(mode==4)damaged[36]=1;if(mode==5)std::memset(&damaged[24],0xff,8);
  std::ofstream bad(compact,std::ios::binary|std::ios::trunc);bad.write(damaged.data(),damaged.size());bad.close();
  assert(!seekdb_cuvs_deserialize_graph(compact.c_str(),base.data(),n,dim));
 }
 seekdb_cuvs_free(h);seekdb_cuvs_free(nullptr);clean();
 std::cout<<"PASS bridge_contract: scoped OpenMP/restoration/TLS, workspace, shapes, faults, IDs, concurrency, device, native/compact snapshots (MOCK ONLY)\n";
}
