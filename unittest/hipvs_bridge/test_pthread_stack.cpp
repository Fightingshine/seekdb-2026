// Real Linux pthread/TLS regression; no GPU or seekdb test double is involved.
#include "lib/thread/pthread_stack_retry.h"
#include <cstdio>
#include <cstdlib>
#include <set>
#include <unistd.h>

#define CHECK(value) do { if (!(value)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #value); std::exit(1); } } while (false)

// Static TLS larger than the original 228352-byte OB thread stack reproduces
// libc's EINVAL independently of any profiler. The entry must really touch it.
static thread_local volatile unsigned char tls_padding[256 * 1024];
static void *job(void *arg)
{
  tls_padding[0] = 7;
  tls_padding[sizeof(tls_padding) - 1] = 11;
  *static_cast<int *>(arg) = tls_padding[0] + tls_padding[sizeof(tls_padding) - 1];
  return nullptr;
}
struct Allocator {
  std::set<void *> live;
  bool fail = false;
  int grows = 0;
  void *alloc(int64_t bytes)
  {
    if (fail) { return nullptr; }
    void *p = nullptr;
    if (posix_memalign(&p, static_cast<size_t>(sysconf(_SC_PAGESIZE)), static_cast<size_t>(bytes)) != 0) { return nullptr; }
    CHECK(live.insert(p).second);
    ++grows;
    return p;
  }
  void dealloc(void *p) { CHECK(live.erase(p) == 1); std::free(p); }
  ~Allocator() { CHECK(live.empty()); }
};
static int create_calls = 0;
static int fail_eagain(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *)
{ ++create_calls; return EAGAIN; }
static int fail_einval(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *)
{ ++create_calls; return EINVAL; }

int main()
{
  using oceanbase::lib::create_pthread_with_stack_retry;
  pthread_attr_t attr;
  CHECK(pthread_attr_init(&attr) == 0);
  Allocator allocator;
  pthread_t thread{};
  int result = 0;
  int64_t bytes = 228352;
  void *stack = allocator.alloc(bytes);
  CHECK(pthread_attr_setstack(&attr, stack, static_cast<size_t>(bytes)) == 0);
  CHECK(pthread_create(&thread, &attr, job, &result) == EINVAL);
  CHECK(create_pthread_with_stack_retry(&thread, &attr, job, &result, stack, bytes, allocator) == 0);
  CHECK(pthread_join(thread, nullptr) == 0 && result == 18);
  CHECK(bytes > 228352 && allocator.live.size() == 1);
  allocator.dealloc(stack);

  // A sufficient stack is retained; resource exhaustion must not trigger growth.
  bytes = 2 * 1024 * 1024;
  stack = allocator.alloc(bytes);
  const int before = allocator.grows;
  result = 0;
  CHECK(create_pthread_with_stack_retry(&thread, &attr, job, &result, stack, bytes, allocator) == 0);
  CHECK(pthread_join(thread, nullptr) == 0 && result == 18 && allocator.grows == before);
  create_calls = 0;
  CHECK(create_pthread_with_stack_retry(&thread, &attr, job, &result, stack, bytes, allocator, fail_eagain) == EAGAIN);
  CHECK(create_calls == 1 && allocator.grows == before);
  allocator.fail = true;
  void *unchanged = stack;
  CHECK(create_pthread_with_stack_retry(&thread, &attr, job, &result, stack, bytes, allocator, fail_einval) == ENOMEM);
  CHECK(stack == unchanged && bytes == 2 * 1024 * 1024 && allocator.live.size() == 1);
  allocator.fail = false;
  create_calls = 0;
  CHECK(create_pthread_with_stack_retry(&thread, &attr, job, &result, stack, bytes, allocator, fail_einval) == EINVAL);
  CHECK(bytes == 8 * 1024 * 1024 && create_calls == 3 && allocator.live.size() == 1);
  allocator.dealloc(stack);
  CHECK(pthread_attr_destroy(&attr) == 0);
  std::puts("PASS real TLS EINVAL recovery, unchanged normal stack, bounded retry, EAGAIN and allocation failure");
}
