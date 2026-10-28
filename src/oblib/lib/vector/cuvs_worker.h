/* Copyright (c) 2026 OceanBase. Licensed under the Apache License, Version 2.0. */
#ifndef OCEANBASE_LIB_VECTOR_CUVS_WORKER_H_
#define OCEANBASE_LIB_VECTOR_CUVS_WORKER_H_

#include <cerrno>
#include <condition_variable>
#include <mutex>
#include <pthread.h>

namespace oceanbase {
namespace common {
namespace obvsag {

// GPU library calls need more stack than an OB worker has. Keep one synchronous
// executor instead of creating/destroying a 32 MiB pthread for every probe.
// It owns no vectors, graph, results, or cross-index cache. Job arguments remain
// owned by the submitting thread until run() has observed completion.
class CuvsWorker {
public:
  typedef void *(*Job)(void *);

  static CuvsWorker &instance()
  {
    static CuvsWorker worker;
    return worker;
  }

  bool run(Job job, void *argument)
  {
    if (job == nullptr) { return false; }
    if (active_worker() == this) {
      try { job(argument); return true; } catch (...) { return false; }
    }
    std::lock_guard<std::mutex> dispatch(dispatch_mutex_);
    std::unique_lock<std::mutex> state(state_mutex_);
    if (stopping_ || (!started_ && !start_locked())) { return false; }
    job_ = job;
    argument_ = argument;
    completed_ = false;
    successful_ = false;
    pending_ = true;
    ready_.notify_one();
    finished_.wait(state, [this] { return completed_; });
    return successful_;
  }

  ~CuvsWorker()
  {
    std::lock_guard<std::mutex> dispatch(dispatch_mutex_);
    {
      std::lock_guard<std::mutex> state(state_mutex_);
      stopping_ = true;
      ready_.notify_one();
    }
    if (started_) { pthread_join(thread_, nullptr); }
  }

private:
  CuvsWorker() = default;
  CuvsWorker(const CuvsWorker &) = delete;
  CuvsWorker &operator=(const CuvsWorker &) = delete;

  bool start_locked()
  {
    pthread_attr_t attributes;
    if (pthread_attr_init(&attributes) != 0) { return false; }
    int error = pthread_attr_setstacksize(&attributes, 32UL * 1024 * 1024);
    if (error == 0) { error = pthread_create(&thread_, &attributes, &entry, this); }
    pthread_attr_destroy(&attributes);
    started_ = (error == 0);
    return started_;
  }

  static void *entry(void *argument)
  {
    static_cast<CuvsWorker *>(argument)->loop();
    return nullptr;
  }

  static CuvsWorker *&active_worker()
  {
    static thread_local CuvsWorker *current = nullptr;
    return current;
  }

  void loop()
  {
    active_worker() = this;
    std::unique_lock<std::mutex> state(state_mutex_);
    for (;;) {
      ready_.wait(state, [this] { return pending_ || stopping_; });
      if (stopping_) { return; }
      Job job = job_;
      void *argument = argument_;
      pending_ = false;
      state.unlock();
      bool successful = true;
      try {
        job(argument);
      } catch (...) {
        // Do not unwind through pthread's C ABI or strand the submitting thread.
        successful = false;
      }
      state.lock();
      job_ = nullptr;
      argument_ = nullptr;
      successful_ = successful;
      completed_ = true;
      finished_.notify_one();
    }
  }

  std::mutex dispatch_mutex_;
  std::mutex state_mutex_;
  std::condition_variable ready_;
  std::condition_variable finished_;
  pthread_t thread_{};
  Job job_ = nullptr;
  void *argument_ = nullptr;
  bool started_ = false;
  bool stopping_ = false;
  bool pending_ = false;
  bool completed_ = true;
  bool successful_ = false;
};

} // namespace obvsag
} // namespace common
} // namespace oceanbase
#endif
