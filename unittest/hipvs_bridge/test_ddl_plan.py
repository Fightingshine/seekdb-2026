#!/usr/bin/env python3
"""Compile the actual DDL-plan function with explicit host API doubles."""
from pathlib import Path
import argparse
import subprocess
p=argparse.ArgumentParser()
p.add_argument('--repo',type=Path,default=Path(__file__).resolve().parents[2])
p.add_argument('--cxx',default='c++')
p.add_argument('--build-dir',type=Path,default=Path('/tmp'))
p.add_argument('--sanitizers',action='store_true')
args=p.parse_args();repo=args.repo
s=(repo/'src/sql/optimizer/ob_del_upd_log_plan.cpp').read_text()
body=s[s.index('int ObDelUpdLogPlan::create_online_ddl_plan('):s.index('int ObDelUpdLogPlan::get_ddl_sample_sort_column_count(')]
source=(repo/'src/sql/optimizer/ob_log_del_upd.cpp').read_text()
slice_body=source[source.index('int ObLogDelUpd::generate_ddl_slice_id_expr()'):source.index('int ObLogDelUpd::find_pdml_part_id_producer(')]
prefix=r'''
#include <cassert>
#include <cstdint>
#include <iostream>
#include <vector>
#define OB_SUCCESS 0
#define OB_ERR_UNEXPECTED -1
#define OB_ISNULL(x) ((x)==nullptr)
#define OB_UNLIKELY(x) (x)
#define OB_FAIL(x) ((ret=(x))!=0)
#define OB_SUCC(x) ((x)==0)
#define LOG_WARN(...) ((void)0)
#define LOG_INFO(...) ((void)0)
#define K(x) x
struct OrderItem {};
struct ObRawExpr {};
int expr_failure=0;
struct ObRawExprUtils {static int build_pseudo_ddl_slice_id(int&,int&,ObRawExpr*& p){static ObRawExpr expr;p=&expr;return expr_failure;}};
namespace common {template<class T>struct ObIArray:std::vector<T>{int assign(const ObIArray& a){*this=a;return 0;}};}
using common::ObIArray;
struct ObString {};
enum {VIAL_CUVS,VIAL_VSAG,VIDA_L2,VIDA_COS,VIAT_HNSW,VIAT_HGRAPH,VIAT_HNSW_SQ,VIT_HNSW_INDEX,LOG_EXCHANGE};
struct ObVectorIndexParam {int lib_=VIAL_CUVS,dist_algorithm_=VIDA_L2,type_=VIAT_HNSW;};
struct ObTableSchema {bool snapshot=true,partitioned=false;bool is_vec_index_snapshot_data_type()const{return snapshot;}bool is_partitioned_table()const{return partitioned;}} schema;
struct SchemaGuard {bool fail=false;int get_table_schema(uint64_t,const ObTableSchema*& s){s=&schema;return fail?-2:0;}} guard;
namespace data_plane {int resolve_vector_index_build_schema(SchemaGuard&,const ObTableSchema&,const ObTableSchema*&,ObString&,int64_t&){return 0;}}
ObVectorIndexParam param;
struct ObVectorIndexUtil {static int parser_params_from_string(ObString&,int,ObVectorIndexParam& p){p=param;return 0;}};
struct Context {int factory=0,session=0;int& get_expr_factory(){return factory;}int* get_session_info(){return &session;}int parallel=1;bool heap=false,has_guard=true;int64_t get_parallel(){return parallel;}SchemaGuard* get_schema_guard(){return has_guard?&guard:nullptr;}bool is_heap_table_ddl(){return heap;}};
enum {NOT_INIT_SAMPLE_TYPE};
struct ObPQDistributeMethod {enum{RANDOM};};
struct KeyArray {void reset(){}};
struct ObExchangeInfo {int dist_method_=0,sample_type_=0;bool is_merge_sort_=false,is_sort_local_order_=false,is_task_order_=false;KeyArray sort_keys_;int assign(const ObExchangeInfo&){return 0;}};
namespace log_op_def {constexpr int LOG_SORT=42,LOG_EXCHANGE=::LOG_EXCHANGE;}
struct ObLogicalOperator {enum {first_child=0};int kind=LOG_EXCHANGE;ObLogicalOperator* child=nullptr;virtual ~ObLogicalOperator()=default;int get_type(){return kind;}ObLogicalOperator* get_child(int){return child;}};
struct ObLogExchange:ObLogicalOperator {bool producer=false;ObRawExpr* slice=nullptr;bool is_producer(){return producer;}void set_ddl_slice_id_expr(ObRawExpr* e){slice=e;}ObIArray<OrderItem> keys;ObIArray<OrderItem>& get_sort_keys(){return keys;}};
struct ObTablePartitionInfo {int get_part_level(){return 0;}};
struct IndexDMLInfo {uint64_t ref_table_id_=1;};
struct ObStatCollectorType {enum{SAMPLE_SORT};};
struct ObDelUpdLogPlan {
 Context context;int sorts=0,collectors=0,exchanges=0,inserts=0;ObLogExchange exchange;
 Context& get_optimizer_context(){return context;}
 int allocate_exchange_as_top(ObLogicalOperator*& p,const ObExchangeInfo&){p=&exchange;++exchanges;return 0;}
 int allocate_pdml_insert_as_top(ObLogicalOperator*&,bool,bool,bool,bool,ObTablePartitionInfo*,IndexDMLInfo*){++inserts;return 0;}
 int allocate_stat_collector_as_top(ObLogicalOperator*&,int,const ObIArray<OrderItem>&,int){++collectors;return 0;}
 int allocate_sort_as_top(ObLogicalOperator*&,const ObIArray<OrderItem>&){++sorts;return 0;}
 int create_online_ddl_plan(ObLogicalOperator*&,const ObExchangeInfo&,ObTablePartitionInfo*,const ObIArray<OrderItem>&,const ObIArray<OrderItem>&,const ObIArray<OrderItem>&,bool,bool,bool,bool,IndexDMLInfo*);
};
struct PlanWrapper {Context context;Context& get_optimizer_context(){return context;}};
using ObOptimizerContext=Context;
struct ObLogDelUpd {PlanWrapper plan;ObLogicalOperator* child=nullptr;ObRawExpr* ddl_slice_id_expr_=nullptr;PlanWrapper* get_plan(){return &plan;}ObLogicalOperator* get_child(int){return child;}int generate_ddl_slice_id_expr();};
'''
main=r'''
int main(){
 for(int test=0;test<10;++test){schema=ObTableSchema{};param=ObVectorIndexParam{};guard=SchemaGuard{};ObDelUpdLogPlan plan;
  if(test==1)plan.context.parallel=2;
  if(test==2)schema.partitioned=true;
  if(test==3)param.lib_=VIAL_VSAG;
  if(test==4)param.dist_algorithm_=VIDA_COS;
  if(test==5)schema.snapshot=false;
  if(test==6)param.type_=VIAT_HNSW_SQ;
  if(test==7)plan.context.has_guard=false;
  if(test==8)guard.fail=true;
  if(test==9)param.type_=VIAT_HGRAPH;
  ObLogicalOperator base;ObLogicalOperator* top=&base;ObExchangeInfo e;ObTablePartitionInfo parts;ObIArray<OrderItem> keys;IndexDMLInfo info;
  assert(plan.create_online_ddl_plan(top,e,&parts,keys,keys,keys,false,true,false,false,&info)==0);
  assert(plan.sorts==((test==0||test==9)?0:1));assert(plan.exchanges==2&&plan.inserts==1&&plan.collectors==1);
 }
 for(int test=0;test<6;++test){
  ObLogExchange producer,consumer;producer.producer=true;consumer.child=&producer;
  ObLogicalOperator sort;sort.kind=log_op_def::LOG_SORT;sort.child=&consumer;
  ObLogDelUpd insert;insert.child=test==0?&sort:&consumer;expr_failure=0;
  if(test==2)consumer.kind=99;
  if(test==3)producer.kind=99;
  if(test==4)producer.producer=false;
  if(test==5)expr_failure=-22;
  int rc=insert.generate_ddl_slice_id_expr();
  assert(rc==((test<2)?0:(test==5?-22:-1)));
  assert((test<2)==(insert.ddl_slice_id_expr_!=nullptr));
  if(test<2)assert(producer.slice==insert.ddl_slice_id_expr_);
 }
 std::cout<<"PASS: actual slice-ID producer lookup with/without Sort and malformed-chain/error handling\n";
 std::cout<<"PASS: actual DDL plan function; dense GPU HNSW/HGRAPH bypass only; DOP, partition, CPU, cosine, other index, quantized index and schema failure retain sort; sampling/exchange/insert retained\n";
}
'''
args.build_dir.mkdir(parents=True,exist_ok=True)
cpp=args.build_dir/'amd-ddl-plan-harness.cpp';cpp.write_text(prefix+body+slice_body+main)
binary=args.build_dir/'amd-ddl-plan-harness'
# Standalone host harness only: avoid ASan/PIE address collisions on WSL.
# This does not change production bridge or official seekdb build flags.
subprocess.run([args.cxx,'-std=c++17','-Wall','-Wextra','-Werror']+(['-fsanitize=address,undefined','-fno-omit-frame-pointer','-fno-pie','-no-pie'] if args.sanitizers else [])+[str(cpp),'-o',str(binary)],check=True)
subprocess.run([str(binary)],check=True)
