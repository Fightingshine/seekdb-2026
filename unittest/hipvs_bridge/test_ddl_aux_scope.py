from pathlib import Path
import argparse,subprocess
parser=argparse.ArgumentParser(description='编译实际 GPU 辅助表并发路径门控表达式，不代替完整 SQL DDL 回归')
parser.add_argument('--repo',type=Path,default=Path(__file__).resolve().parents[2]);parser.add_argument('--build-dir',type=Path,required=True);parser.add_argument('--cxx',default='c++');parser.add_argument('--sanitizers',action='store_true');args=parser.parse_args()
s=(args.repo/'src/rootserver/ddl_task/ob_vec_index_build_task.cpp').read_text()
a=s.index('      ObVectorIndexParam gpu_param;');b=s.index('      if (!parallel_gpu_aux)',a);body=s[a:b]
assert 'prepare_all_aux_tables()' in s[b:b+230] and 'prepare_rowkey_vid_table()' in s[b:b+230]
prefix=r'''
#include <cassert>
#include <iostream>
enum { OB_SUCCESS=0, VIT_HNSW_INDEX=1, VIAL_CUVS=2, VIAL_VSAG=3, VIDA_L2=4, VIDA_COS=5, VIAT_HNSW=6, VIAT_HGRAPH=7, VIAT_OTHER=8 };
struct ObVectorIndexParam { int lib_=VIAL_CUVS,dist_algorithm_=VIDA_L2,type_=VIAT_HNSW; };
struct Params { int rc=0;ObVectorIndexParam value; };
struct Schema { bool partitioned=false;Params p;bool is_partitioned_table()const{return partitioned;} const Params&get_index_params()const{return p;} };
struct Arg { Schema index_schema_; };
struct ObVectorIndexUtil { static int parser_params_from_string(const Params&p,int,ObVectorIndexParam&v){v=p.value;return p.rc;} };
bool enabled(bool is_rebuild_index_,bool is_post_create_hybrid_vector_,const Arg&create_index_arg_) {
'''
main=r'''
 return parallel_gpu_aux;
}
int main(){
 Arg a;assert(enabled(false,false,a));
 a.index_schema_.p.value.type_=VIAT_HGRAPH;assert(enabled(false,false,a));
 assert(!enabled(true,false,a));assert(!enabled(false,true,a));
 a.index_schema_.partitioned=true;assert(!enabled(false,false,a));a.index_schema_.partitioned=false;
 a.index_schema_.p.rc=1;assert(!enabled(false,false,a));a.index_schema_.p.rc=0;
 a.index_schema_.p.value.lib_=VIAL_VSAG;assert(!enabled(false,false,a));a.index_schema_.p.value.lib_=VIAL_CUVS;
 a.index_schema_.p.value.dist_algorithm_=VIDA_COS;assert(!enabled(false,false,a));a.index_schema_.p.value.dist_algorithm_=VIDA_L2;
 a.index_schema_.p.value.type_=VIAT_OTHER;assert(!enabled(false,false,a));
 std::cout<<"PASS GPU auxiliary DDL gate: CPU, rebuild, hybrid, partition, invalid parameters and unsupported metrics/types retain serial path\n";
}
'''
args.build_dir.mkdir(parents=True,exist_ok=True);cpp=args.build_dir/'aux-scope.cpp';cpp.write_text(prefix+body+main);out=args.build_dir/'aux-scope'
flags=['-fsanitize=address,undefined','-fno-omit-frame-pointer','-fno-pie','-no-pie'] if args.sanitizers else []
subprocess.run([args.cxx,'-std=c++17','-Wall','-Wextra','-Werror',*flags,str(cpp),'-o',str(out)],check=True);subprocess.run([str(out)],check=True)
