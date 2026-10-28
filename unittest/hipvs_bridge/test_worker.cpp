#include "cuvs_worker.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <thread>
#include <vector>
#include <sys/wait.h>

using oceanbase::common::obvsag::CuvsWorker;
#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); std::exit(1); } } while (false)
namespace {
std::atomic<int> attempts{0}, created{0}, failures{0};
int create_thread(pthread_t *thread, const pthread_attr_t *attr, CuvsWorker::Job job, void *arg)
{
  ++attempts;
  if (failures.load() > 0) { --failures; return EAGAIN; }
  int rc = pthread_create(thread, attr, job, arg);
  if (!rc) ++created;
  return rc;
}
void reset() { attempts = 0; created = 0; failures = 0; }
struct Job {
  int value = 0;
  std::size_t stack = 0;
  std::atomic<int> *active = nullptr;
};
void *execute(void *arg)
{
  auto &job = *static_cast<Job *>(arg);
  if (job.active) CHECK(job.active->fetch_add(1) == 0);
#ifdef __APPLE__
  job.stack = pthread_get_stacksize_np(pthread_self());
#else
  pthread_attr_t attr;
  CHECK(pthread_getattr_np(pthread_self(), &attr) == 0);
  CHECK(pthread_attr_getstacksize(&attr, &job.stack) == 0);
  CHECK(pthread_attr_destroy(&attr) == 0);
#endif
  job.value += 7;
  if (job.active) CHECK(job.active->fetch_sub(1) == 1);
  return nullptr;
}
void reuse_and_stack()
{
  reset();
  {
    CuvsWorker worker(create_thread);
    CHECK(created == 0); // No eager thread creation before a real job.
    for (int i = 0; i < 500; ++i) {
      Job job; CHECK(worker.run(execute, &job));
      CHECK(job.value == 7 && job.stack >= CuvsWorker::STACK_BYTES);
    }
    CHECK(created == 1 && attempts == 1);
    CHECK(!worker.run(nullptr, nullptr));
  }
}
void create_failures()
{
  reset();
  {
    CuvsWorker invalid_stack(create_thread, 1);
    Job job; CHECK(!invalid_stack.run(execute, &job));
    CHECK(job.value == 0 && created == 0 && attempts == 0);
  }
  {
    CuvsWorker worker(create_thread);
    failures = 1;
    Job job; CHECK(!worker.run(execute, &job)); CHECK(job.value == 0);
    CHECK(worker.run(execute, &job)); CHECK(job.value == 7);
    CHECK(attempts == 2 && created == 1);
  }
}
void concurrent_jobs()
{
  reset();
  CuvsWorker worker(create_thread);
  std::atomic<int> active{0}, finished{0};
  std::vector<std::thread> callers;
  for (int t = 0; t < 8; ++t) callers.emplace_back([&] {
    for (int i = 0; i < 100; ++i) {
      Job job; job.active = &active;
      CHECK(worker.run(execute, &job)); CHECK(job.value == 7); ++finished;
    }
  });
  for (auto &caller : callers) caller.join();
  CHECK(finished == 800 && active == 0 && created == 1);
}
struct Reentrant { CuvsWorker *worker; bool rejected = false; };
void *reenter(void *arg)
{
  auto &job = *static_cast<Reentrant *>(arg);
  Job nested; job.rejected = !job.worker->run(execute, &nested);
  CHECK(nested.value == 0);
  return nullptr;
}
void reentrant_is_rejected()
{
  CuvsWorker worker;
  Reentrant job{&worker, false};
  CHECK(worker.run(reenter, &job) && job.rejected);
}
void fork_keeps_parent_usable()
{
  CuvsWorker worker;
  Job before; CHECK(worker.run(execute, &before));
  int descriptors[2]; CHECK(pipe(descriptors) == 0);
  const pid_t child = fork(); CHECK(child >= 0);
  if (child == 0) {
    close(descriptors[0]);
    Job job;
    const char success = worker.run(execute, &job) && job.value == 7 ? '1' : '0';
    const bool sent = write(descriptors[1], &success, 1) == 1;
    close(descriptors[1]);
    _exit(sent && success == '1' ? 0 : 9);
  }
  close(descriptors[1]);
  char value = 0; CHECK(read(descriptors[0], &value, 1) == 1 && value == '1');
  close(descriptors[0]);
  int status; CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
  Job after; CHECK(worker.run(execute, &after) && after.value == 7);
}
void *tiny_job(void *arg) { ++*static_cast<int *>(arg); return nullptr; }
void benchmark()
{
  constexpr int jobs = 4096;
  auto seconds = [](auto start) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  };
  reset(); int baseline = 0;
  auto begin = std::chrono::steady_clock::now();
  for (int i = 0; i < jobs; ++i) {
    pthread_attr_t attr; pthread_t thread;
    CHECK(pthread_attr_init(&attr) == 0);
    CHECK(pthread_attr_setstacksize(&attr, CuvsWorker::STACK_BYTES) == 0);
    CHECK(create_thread(&thread, &attr, tiny_job, &baseline) == 0);
    CHECK(pthread_attr_destroy(&attr) == 0 && pthread_join(thread, nullptr) == 0);
  }
  const double fresh_seconds = seconds(begin);
  CHECK(baseline == jobs && created == jobs);
  reset(); int candidate = 0;
  begin = std::chrono::steady_clock::now();
  {
    CuvsWorker worker(create_thread);
    for (int i = 0; i < jobs; ++i) CHECK(worker.run(tiny_job, &candidate));
  }
  const double reusable_seconds = seconds(begin);
  CHECK(candidate == jobs && created == 1);
  std::printf("{\"scope\":\"host_dispatch_only\",\"jobs\":%d,\"baseline_thread_creations\":%d,"
              "\"candidate_thread_creations\":1,\"baseline_seconds\":%.9f,\"candidate_seconds\":%.9f,"
              "\"gpu_execution\":false,\"competition_speedup_measured\":false}\n",
              jobs, jobs, fresh_seconds, reusable_seconds);
}
}
int main(int argc, char **argv)
{
  if (argc == 2 && std::strcmp(argv[1], "--dispatch-benchmark") == 0) { benchmark(); return 0; }
  const bool thread_only = argc == 2 && std::strcmp(argv[1], "--thread-only") == 0;
  if (argc > 1 && !thread_only) return 2;
  reuse_and_stack(); std::puts("PASS worker_reuse_and_stack");
  create_failures(); std::puts("PASS worker_create_failure_retry");
  concurrent_jobs(); std::puts("PASS worker_concurrent_jobs");
  reentrant_is_rejected(); std::puts("PASS worker_reentrant_guard");
  if (!thread_only) { fork_keeps_parent_usable(); std::puts("PASS worker_fork_safety"); }
  else { std::puts("Fork checked separately: this run covers thread concurrency only."); }
  std::puts("Host worker tests only; no GPU execution or contest performance established.");
}
