#pragma once

#include <atomic>

namespace esphome::ai_on_the_edge {

/// Start the worker on the other core (ESP32: core 0, at the priority of the calling task). Only the
/// task that calls this one can use the second core afterwards; parallel() from any other task (and
/// without the worker, e.g. on the host) runs on the calling core alone.
void parallel_start();

/// Run fn(arg) on this core and at the same time on the other one; returns when both are done. fn
/// shares its work through a counter in arg (see parallel_for), so it must also work when it runs
/// only once.
void parallel(void (*fn)(void *), void *arg);

/// body(begin, end) for chunks of [0, n), taken by both cores until none is left.
template<typename F> void parallel_for(int n, int chunk, F &&body) {
  struct Job {
    std::atomic<int> next{0};
    int n, chunk;
    F *body;
  } job;
  job.n = n;
  job.chunk = chunk;
  job.body = &body;
  parallel(
      [](void *p) {
        auto &j = *static_cast<Job *>(p);
        for (;;) {
          const int begin = j.next.fetch_add(j.chunk, std::memory_order_relaxed);
          if (begin >= j.n)
            return;
          (*j.body)(begin, begin + j.chunk < j.n ? begin + j.chunk : j.n);
        }
      },
      &job);
}

}  // namespace esphome::ai_on_the_edge
