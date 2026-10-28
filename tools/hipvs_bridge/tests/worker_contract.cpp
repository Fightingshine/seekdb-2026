// Standalone, CPU-only contract checks for the GPU job executor.
// Runs without a GPU and makes no GPU performance claim.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "lib/vector/cuvs_worker.h"
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>

using oceanbase::common::obvsag::CuvsWorker;
namespace {
struct Probe {
  unsigned sequence = 0;
  size_t stack_bytes = 0;
};
void require(bool value, const char *message)
{
  if (!value) { std::cerr << message << '\n'; std::exit(1); }
}
void *probe_job(void *argument)
{
  // pthread_t may be recycled, so check persistent TLS instead of thread ID.
  static thread_local unsigned sequence = 0;
  Probe *probe = static_cast<Probe *>(argument);
  probe->sequence = ++sequence;
#ifdef __linux__
  pthread_attr_t attributes;
  if (pthread_getattr_np(pthread_self(), &attributes) == 0) {
    pthread_attr_getstacksize(&attributes, &probe->stack_bytes);
    pthread_attr_destroy(&attributes);
  }
#endif
  return nullptr;
}
void *nested_job(void *argument) {
  if (!CuvsWorker::instance().run(probe_job, argument)) { throw std::runtime_error("nested dispatch failed"); }
  return nullptr;
}
void *throwing_job(void *) { throw std::runtime_error("contract fault injection"); }
}
int main()
{
  CuvsWorker &worker = CuvsWorker::instance();
  require(!worker.run(nullptr, nullptr), "null job must fail");
  for (unsigned i = 1; i <= 128; ++i) {
    Probe probe;
    require(worker.run(probe_job, &probe), "synchronous job failed");
    require(probe.sequence == i, "worker TLS was recreated between jobs");
#ifdef __linux__
    require(probe.stack_bytes >= 32UL * 1024 * 1024, "worker stack is too small");
#endif
  }
  require(!worker.run(throwing_job, nullptr), "job exception must be reported");
  std::atomic<bool> ok{true};
  std::vector<std::thread> clients;
  for (int client = 0; client < 4; ++client) {
    clients.emplace_back([&] {
      for (int i = 0; i < 64; ++i) {
        Probe probe;
        if (!worker.run(probe_job, &probe) || probe.sequence == 0) { ok.store(false); }
      }
    });
  }
  for (auto &client : clients) { client.join(); }
  require(ok.load(), "concurrent submitter contract failed");
  Probe last;
  require(worker.run(probe_job, &last), "worker did not recover after an exception");
  require(last.sequence == 128 + 4 * 64 + 1, "jobs were lost or run twice");
  Probe nested;
  require(worker.run(nested_job, &nested), "reentrant dispatch deadlocked/failed");
  require(nested.sequence == last.sequence + 1, "nested dispatch changed worker TLS");
  std::cout << "PASS worker_contract: persistent TLS, 32MiB stack, exceptions, concurrency, reentrancy\n";
}
