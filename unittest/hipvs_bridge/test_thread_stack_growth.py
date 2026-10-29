from pathlib import Path
import argparse,subprocess
p=argparse.ArgumentParser(description='提取真实 Thread::start 验证受保护栈扩容、错误传播和清理；不代替 native TLS/SQL profiler')
p.add_argument('--repo',type=Path,default=Path(__file__).resolve().parents[2]);p.add_argument('--build-dir',type=Path,required=True);p.add_argument('--cxx',default='c++');p.add_argument('--sanitizers',action='store_true');a=p.parse_args()
s=(a.repo/'src/oblib/lib/thread/thread.cpp').read_text();start=s.index('int Thread::start()');end=s.index('void Thread::stop()',start);body=s[start:end]
prefix=r'''
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <set>
#include <iostream>
#include <algorithm>
#define OB_ISNULL(x) ((x)==nullptr)
#define OB_FAIL(x) (0!=(ret=(x)))
template<class... T>void test_log(T&&...){ }
#define K(x) (x)
#define KP(x) (x)
#define K_(x) (x##_)
#define LOG_ERROR(...) test_log(__VA_ARGS__)
#define LOG_WARN(...) test_log(__VA_ARGS__)
#define LOG_INFO(...) test_log(__VA_ARGS__)
#define ATOMIC_LOAD(p) (*(p))
template<class T,class U>T test_faa(T*p,U n){T old=*p;*p+=n;return old;}
#define ATOMIC_FAA(p,n) test_faa(p,n)
constexpr int OB_SUCCESS=0,OB_SIZE_OVERFLOW=-1,OB_ERR_UNEXPECTED=-2,OB_ALLOCATE_MEMORY_FAILED=-3,OB_ERR_SYS=-4,OB_NOT_RUNNING=-5;
constexpr int OB_RESERVED_THREAD_NUM=8;
int get_max_thread_num(){return 4096;}
struct ObThreadQoS{enum{USER_INITIATED};};
struct Attr{void*stack=nullptr;size_t bytes=0;};
struct Thread;
static size_t required_bytes=0;static int create_calls=0,alloc_calls=0,setstack_calls=0,attr_destroy_calls=0;
static int fail_alloc=0,fail_setstack=0,create_error=0,init_error=0;
static std::map<void*,size_t> memory;static std::set<void*> active;
struct StackAllocator{
 void*alloc(size_t n){++alloc_calls;if(fail_alloc==alloc_calls)return nullptr;void*v=std::malloc(n);assert(v);memory[v]=n;return v;}
 void dealloc(void*v){assert(!active.count(v));assert(memory.erase(v)==1);std::free(v);}
}g_stack_allocer;
int attr_init(Attr*p){*p=Attr{};return init_error;}
int attr_setstack(Attr*p,void*v,size_t n){++setstack_calls;if(fail_setstack==setstack_calls)return EINVAL;assert(memory.at(v)==n);p->stack=v;p->bytes=n;return 0;}
int attr_destroy(Attr*){++attr_destroy_calls;return 0;}
int ob_pthread_attr_set_qos(Attr*,int){return 0;}
int create_thread(uintptr_t*,const Attr*,void*(*)(void*),void*);
#define pthread_attr_t Attr
#define pthread_attr_init attr_init
#define pthread_attr_setstack attr_setstack
#define pthread_attr_destroy attr_destroy
#define pthread_create create_thread
struct Thread{
 static int64_t total_thread_count_;
 void*stack_addr_=nullptr;int64_t stack_size_;uintptr_t pth_=0;bool stop_=true;int create_ret_=OB_NOT_RUNNING;
 explicit Thread(int64_t n):stack_size_(n){}
 static void*__th_start(void*){return nullptr;}
 int start();
 void destroy(){if(pth_){assert(active.erase(stack_addr_)==1);pth_=0;--total_thread_count_;}if(stack_addr_){g_stack_allocer.dealloc(stack_addr_);stack_addr_=nullptr;}}
};int64_t Thread::total_thread_count_=0;
int create_thread(uintptr_t*id,const Attr*p,void*(*)(void*),void*arg){
 ++create_calls;*id=999;assert(memory.count(p->stack));
 if(create_error)return create_error;
 if(p->bytes<required_bytes)return EINVAL;
 *id=1;active.insert(p->stack);static_cast<Thread*>(arg)->create_ret_=0;return 0;
}
void reset(){assert(memory.empty()&&active.empty()&&Thread::total_thread_count_==0);required_bytes=512*1024;create_calls=alloc_calls=setstack_calls=attr_destroy_calls=0;fail_alloc=fail_setstack=create_error=init_error=0;}
'''
main=r'''
int main(){
 // This case must fail before the production fix: the first protected stack
 // is too small, but a larger one must be retried without touching live stacks.
 reset();{Thread t(228352);assert(t.start()==OB_SUCCESS);assert(create_calls==3);assert(t.stack_size_>=static_cast<int64_t>(required_bytes));assert(memory.size()==1&&active.size()==1&&attr_destroy_calls==1);t.destroy();}
 reset();{required_bytes=64*1024;Thread t(228352);assert(t.start()==0);assert(create_calls==1&&alloc_calls==1);t.destroy();}
 reset();{create_error=EAGAIN;Thread t(228352);assert(t.start()==OB_ERR_SYS);assert(create_calls==1&&memory.empty()&&attr_destroy_calls==1);}
 reset();{fail_alloc=1;Thread t(228352);assert(t.start()==OB_ALLOCATE_MEMORY_FAILED);assert(create_calls==0&&memory.empty());}
 reset();{fail_alloc=2;Thread t(228352);assert(t.start()==OB_ERR_SYS);assert(create_calls==1&&memory.empty()&&attr_destroy_calls==1);}
 reset();{init_error=EINVAL;Thread t(228352);assert(t.start()==OB_ERR_SYS);assert(create_calls==0&&memory.empty()&&attr_destroy_calls==0);}
 reset();{fail_setstack=1;Thread t(228352);assert(t.start()==OB_ERR_SYS);assert(create_calls==0&&memory.empty()&&attr_destroy_calls==1);}
 reset();{fail_setstack=2;Thread t(228352);assert(t.start()==OB_ERR_SYS);assert(create_calls==1&&memory.empty()&&attr_destroy_calls==1);}
 reset();{required_bytes=16*1024*1024;Thread t(228352);assert(t.start()==OB_ERR_SYS);assert(create_calls<=8&&create_calls>1&&memory.empty());}
 reset();{required_bytes=512*1024;Thread t(1024*1024);assert(t.start()==0);assert(create_calls==1&&alloc_calls==1);t.destroy();}
 reset();std::cout<<"PASS production Thread::start: native-style EINVAL growth, unchanged fast path, bounded retry, non-EINVAL and allocation/attribute failure cleanup\n";
}
'''
a.build_dir.mkdir(parents=True,exist_ok=True);cpp=a.build_dir/'thread-stack.cpp';cpp.write_text(prefix+body+main);binary=a.build_dir/'thread-stack'
flags=['-fsanitize=address,undefined','-fno-omit-frame-pointer','-fno-pie','-no-pie'] if a.sanitizers else []
subprocess.run([a.cxx,'-std=c++17','-Wall','-Wextra','-Werror',*flags,str(cpp),'-o',str(binary)],check=True);subprocess.run([str(binary)],check=True)
