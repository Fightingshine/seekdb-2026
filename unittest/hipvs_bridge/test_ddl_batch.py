from pathlib import Path
import subprocess
import argparse
parser=argparse.ArgumentParser()
parser.add_argument('--repo',type=Path,default=Path(__file__).resolve().parents[2])
parser.add_argument('--cxx',default='c++')
parser.add_argument('--build-dir',type=Path,default=Path('/tmp'))
parser.add_argument('--sanitizers',action='store_true')
args=parser.parse_args()
repo=args.repo
s=(repo/'src/storage/ddl/ob_ddl_pipeline.cpp').read_text()
func=s[s.index('int ObHNSWIndexAppendBufferOperator::append_gpu_batch('):s.index('int ObHNSWIndexAppendBufferOperator::append_row_file(')]
prefix=r'''
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>
#define OB_SUCCESS 0
#define OB_ERR_UNEXPECTED -1
#define OB_ISNULL(x) ((x)==nullptr)
#define OB_FAIL(x) ((ret=(x))!=0)
#define OB_SUCC(x) ((x)==0)
#define LOG_WARN(...) ((void)0)
#define K(x) x
#define MEMCPY std::memcpy
constexpr int ObLongTextType=0, CS_TYPE_BINARY=0;
struct ObString { std::string bytes; bool empty() const{return bytes.empty();} int64_t length() const{return bytes.size();} char* ptr(){return bytes.data();}};
struct Alloc {void reuse(){}};
int read_full_lob_string(Alloc&,int,int,bool,ObString& s){return s.bytes=="LOB_ERROR"?-12:0;}
struct Vector {std::vector<bool> nulls;std::vector<std::string> data;std::vector<int64_t> ids;bool is_null(int64_t r)const{return nulls[r];}ObString get_string(int64_t r)const{return {data[r]};}int64_t get_int(int64_t r)const{return ids[r];}};
struct Vectors {std::vector<Vector*> data;int64_t count()const{return data.size();}Vector* at(int64_t r)const{return data[r];}};
struct ObBatchDatumRows {Vectors vectors_;int64_t row_count_;};
struct Adapter {int dim=3;int fail_call=-1;int calls=0;int max_rows=0;std::vector<float> values;std::vector<int64_t> ids;int add_snap_index(float* v,int64_t* i,void*,int,int n){++calls;if(calls==fail_call)return -13;max_rows=std::max(max_rows,n);values.insert(values.end(),v,v+n*dim);ids.insert(ids.end(),i,i+n);return 0;}} adapter;
struct ObPluginVectorIndexAdapterGuard {Adapter* get_adatper(){return &adapter;}};
struct ObIVectorIndexRuntime {int acquire_adapter_guard(int,int,ObPluginVectorIndexAdapterGuard&,std::string*,int64_t){return 0;}} runtime;
namespace oceanbase {namespace storage {using ::ObIVectorIndexRuntime;}namespace share {template<class T>T* server_service(){return &runtime;}}}
struct ObIndexType {enum{INDEX_TYPE_VEC_INDEX_SNAPSHOT_DATA_LOCAL};};
struct Ctx {std::string vec_idx_param_;};
struct ObDDLTabletContext {Ctx* vector_index_ctx_;};
struct ObHNSWIndexAppendBufferOperator {int64_t vec_dim_=3;int vector_vid_col_idx_=0,vector_col_idx_=1,tablet_id_=1;Alloc row_allocator_;int append_gpu_batch(const ObBatchDatumRows&,ObDDLTabletContext*);};
'''
main=r'''
int main(){
 Ctx vc;ObDDLTabletContext ctx{&vc};ObHNSWIndexAppendBufferOperator op;Vector ids,vec;ObBatchDatumRows b{{{&ids,&vec}},2055};
 for(int r=0;r<b.row_count_;++r){ids.nulls.push_back(false);ids.ids.push_back(100000-r*7);vec.nulls.push_back(r%17==0);float v[3]={float(r),float(-r),0.1f};vec.data.emplace_back(reinterpret_cast<char*>(v),sizeof(v));}
 vec.data[1].clear();assert(op.append_gpu_batch(b,&ctx)==0);
 size_t out=0;for(int r=0;r<b.row_count_;++r)if(r%17!=0&&r!=1){assert(adapter.ids[out]==ids.ids[r]);assert(adapter.values[out*3]==float(r));++out;}assert(out==adapter.ids.size());assert(adapter.calls==2&&adapter.max_rows==1024);
 adapter=Adapter{};vec.data[2]="bad";assert(op.append_gpu_batch(b,&ctx)==-1);assert(adapter.ids.empty());
 vec.data[2]="LOB_ERROR";assert(op.append_gpu_batch(b,&ctx)==-12);assert(adapter.ids.empty());
 float v[3]={2,-2,0.1f};vec.data[2].assign(reinterpret_cast<char*>(v),sizeof(v));ids.nulls[2]=true;assert(op.append_gpu_batch(b,&ctx)==-1);ids.nulls[2]=false;
 adapter=Adapter{};adapter.fail_call=2;assert(op.append_gpu_batch(b,&ctx)==-13);assert(adapter.ids.size()==1024);
 adapter=Adapter{};std::fill(vec.nulls.begin(),vec.nulls.end(),true);assert(op.append_gpu_batch(b,&ctx)==0&&adapter.calls==0);
 op.vec_dim_=4096;adapter.dim=4096;b.row_count_=300;vec.nulls.assign(300,false);ids.nulls.assign(300,false);ids.ids.resize(300);std::vector<float> large(4096,0.1f);vec.data.assign(300,std::string(reinterpret_cast<char*>(large.data()),large.size()*4));assert(op.append_gpu_batch(b,&ctx)==0);assert(adapter.max_rows==64&&adapter.ids.size()==300);
 std::cout<<"PASS: original production batch function; null/empty rows, VID mapping, partial tail, invalid length, LOB error, null VID, failed flush, all-null input and 1MiB scratch bound\n";
}
'''
args.build_dir.mkdir(parents=True,exist_ok=True)
out=args.build_dir/'amd-ddl-batch-harness.cpp';out.write_text(prefix+func+main)
binary=args.build_dir/'amd-ddl-batch-harness'
# Standalone host harness only: avoid ASan/PIE address collisions on WSL.
# This does not change production bridge or official seekdb build flags.
subprocess.run([args.cxx,'-std=c++17','-Wall','-Wextra','-Werror']+(['-fsanitize=address,undefined','-fno-omit-frame-pointer','-fno-pie','-no-pie'] if args.sanitizers else [])+[str(out),'-o',str(binary)],check=True)
subprocess.run([str(binary)],check=True)
