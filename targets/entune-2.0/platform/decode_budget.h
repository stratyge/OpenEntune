#pragma once

#include <stdint.h>

/*
 * Whether the video thread may run ahead of the lowest stock priority.
 *
 * Ahead of it, endless decoding could starve the stock threads there, so that
 * is allowed for half of the time only: CPU time is earned at half the speed of
 * the clock and spent by the thread, whatever its priority was.  With none left
 * it takes turns with those threads.
 */
class DecodeBudget {
 public:
  /* Before each frame: clock and the thread's own CPU time, both in ns. */
  bool mayGoAhead(uint64_t wallNs, uint64_t cpuNs) {
    if (started_) {
      if (wallNs > wall_) left_ += (int64_t)((wallNs - wall_) / 2);
      if (cpuNs > cpu_) left_ -= (int64_t)(cpuNs - cpu_);
      if (left_ > kCreditNs) left_ = kCreditNs;
      if (left_ < -kMostNs) left_ = -kMostNs;
    }
    started_ = true;
    wall_ = wallNs;
    cpu_ = cpuNs;
    return left_ > 0;
  }

 private:
  /* Saved up at most.  More gives hardly more frames, but lets the video hold
   * those threads off for longer at a time: in a simulation with the stock
   * threads above at 45 %, up to 2 s with 100 ms, 0.3 s with 10. */
  static constexpr int64_t kCreditNs = 10 * 1000 * 1000;
  static constexpr int64_t kMostNs = 100 * 1000 * 1000; /* owed at most */
  bool started_ = false;
  uint64_t wall_ = 0;
  uint64_t cpu_ = 0;
  int64_t left_ = kCreditNs;
};
