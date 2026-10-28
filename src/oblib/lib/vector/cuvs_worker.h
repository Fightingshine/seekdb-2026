/* Copyright (c) 2026 OceanBase. Licensed under the Apache License, Version 2.0. */
#pragma once

#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <new>
#include <pthread.h>
#include <unistd.h>

namespace oceanbase {
namespace common {
namespace obvsag {

// Synchronous dispatch keeps callers' stack-owned jobs alive until completion.
// Only the execution thread/stack is retained; no index, query or result is kept.
// Jobs must not throw. Calls may be concurrent, but jobs execute one at a time.
class CuvsWorker {
public:
  using Job = void *(*)(void *);
  using CreateThread = int (*)(pthread_t *, const pthread_attr_t *, Job, void *);
  static constexpr std::size_t STACK_BYTES = 32UL * 1024 * 1024;

  explicit CuvsWorker(CreateThread create = &pthread_create,
                      std::size_t stack_bytes = STACK_BYTES)
      : owner_pid_(::getpid()), create_(create), stack_bytes_(stack_bytes),
        state_(new (std::nothrow) State()) {}

  ~CuvsWorker()
  {
    // A fork child has no copy of the parent's worker thread. Do not touch or
    // destroy inherited mutex/condition-variable state, which may be locked.
    if (::getpid() != owner_pid_ || state_ == nullptr) { return; }
    {
      std::lock_guard<std::mutex> submit(state_->submit_mutex);
      {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->stop = true;
        state_->ready.notify_one();
      }
      if (state_->started) { pthread_join(state_->thread, nullptr); }
    }
    delete state_;
  }

  bool run(Job job, void *arg)
  {
    if (job == nullptr || create_ == nullptr || state_ == nullptr) { return false; }
    // Preserve the old per-call large-stack behavior after fork, without ever
    // taking a potentially orphaned parent mutex. Normal processes reuse one
    // worker, created lazily inside the first actual GPU operation.
    if (::getpid() != owner_pid_) { return run_once(job, arg); }
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      if (state_->started && pthread_equal(state_->thread, pthread_self())) {
        return false; // Reentrant dispatch would wait for the current job itself.
      }
    }
    std::lock_guard<std::mutex> submit(state_->submit_mutex);
    std::unique_lock<std::mutex> lock(state_->mutex);
    if (!state_->started) {
      pthread_attr_t attr;
      if (pthread_attr_init(&attr) != 0) { return false; }
      int rc = pthread_attr_setstacksize(&attr, stack_bytes_);
      if (rc == 0) { rc = create_(&state_->thread, &attr, &loop, state_); }
      pthread_attr_destroy(&attr);
      if (rc != 0) { return false; }
      state_->started = true;
    }
    state_->job = job;
    state_->arg = arg;
    state_->done = false;
    state_->pending = true;
    state_->ready.notify_one();
    state_->completed.wait(lock, [this] { return state_->done; });
    return true;
  }

  CuvsWorker(const CuvsWorker &) = delete;
  CuvsWorker &operator=(const CuvsWorker &) = delete;

private:
  struct State {
    std::mutex submit_mutex;
    std::mutex mutex;
    std::condition_variable ready;
    std::condition_variable completed;
    pthread_t thread{};
    Job job = nullptr;
    void *arg = nullptr;
    bool started = false;
    bool pending = false;
    bool done = false;
    bool stop = false;
  };

  static void *loop(void *data)
  {
    State *state = static_cast<State *>(data);
    std::unique_lock<std::mutex> lock(state->mutex);
    for (;;) {
      state->ready.wait(lock, [state] { return state->pending || state->stop; });
      if (state->stop) { return nullptr; }
      Job job = state->job;
      void *arg = state->arg;
      lock.unlock();
      job(arg);
      lock.lock();
      state->job = nullptr;
      state->arg = nullptr;
      state->pending = false;
      state->done = true;
      state->completed.notify_one();
    }
  }

  bool run_once(Job job, void *arg)
  {
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) { return false; }
    pthread_t thread;
    int rc = pthread_attr_setstacksize(&attr, stack_bytes_);
    if (rc == 0) { rc = create_(&thread, &attr, job, arg); }
    pthread_attr_destroy(&attr);
    return rc == 0 && pthread_join(thread, nullptr) == 0;
  }

  const pid_t owner_pid_;
  const CreateThread create_;
  const std::size_t stack_bytes_;
  State *state_;
};

} // namespace obvsag
} // namespace common
} // namespace oceanbase
