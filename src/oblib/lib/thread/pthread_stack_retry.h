/* Copyright (c) 2026 OceanBase. Licensed under the Apache License, Version 2.0. */
#pragma once

#include <cerrno>
#include <cstdint>
#include <pthread.h>

namespace oceanbase {
namespace lib {

// A caller-provided stack also holds libc's static TLS. Libraries loaded at
// process startup can make an otherwise valid small stack too small for
// pthread_create, which returns EINVAL before starting the thread. Keep the
// original size when it works; retry only that error with bounded growth.
// No library names, environment variables or execution phases are inspected.
template <typename Allocator>
int create_pthread_with_stack_retry(
    pthread_t *thread, pthread_attr_t *attr, void *(*entry)(void *), void *arg,
    void *&stack, int64_t &bytes, Allocator &allocator,
    int (*create)(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *) = &pthread_create)
{
  constexpr int64_t MAX_RETRY_STACK = 8L * 1024 * 1024;
  if (thread == nullptr || attr == nullptr || entry == nullptr || create == nullptr ||
      stack == nullptr || bytes <= 0) {
    return EINVAL;
  }
  int rc = pthread_attr_setstack(attr, stack, static_cast<size_t>(bytes));
  while (rc == 0) {
    rc = create(thread, attr, entry, arg);
    if (rc != EINVAL || bytes >= MAX_RETRY_STACK) {
      break;
    }
    const int64_t next = bytes > MAX_RETRY_STACK / 2 ? MAX_RETRY_STACK : bytes * 2;
    void *larger = allocator.alloc(next);
    if (larger == nullptr) {
      return ENOMEM;  // Caller still owns the existing stack.
    }
    void *previous = stack;
    stack = larger;
    bytes = next;
    allocator.dealloc(previous);
    rc = pthread_attr_setstack(attr, stack, static_cast<size_t>(bytes));
  }
  return rc;
}

}  // namespace lib
}  // namespace oceanbase
