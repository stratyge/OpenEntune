#pragma once

/*
 * Which processes used the CPU since the last call, for the video profile line.
 * Uses the kernel's CPU-time clocks only (ClockId/ClockTime): it does not open
 * any stock process or resource manager.  Processes are given by pid, as in
 * "pidin ar"; threads of this process as tN.
 */

#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/neutrino.h>
#include <unistd.h>

#include <algorithm>
#include <map>
#include <string>
#include <utility>
#include <vector>

class CpuTop {
 public:
  /* "pid 123 40%, pid 456 12%; own threads t9 30%, t4 2%" */
  std::string sample(uint64_t nowNs) {
    std::map<int, uint64_t> procs;
    std::map<int, uint64_t> threads;
    if (DIR *dir = opendir("/proc")) {
      while (struct dirent *e = readdir(dir)) {
        const int pid = atoi(e->d_name);
        /* Process 1 is the kernel; its idle thread would count as use. */
        if (pid > 1) read(pid, 0, pid, procs);
      }
      closedir(dir);
    }
    for (int tid = 1; tid <= kMaxThreads; ++tid) read(0, tid, tid, threads);

    std::string out;
    if (lastNs_ != 0 && nowNs > lastNs_) {
      const uint64_t wall = nowNs - lastNs_;
      out = list("pid ", procs, procs_, wall, 8) + "; own threads " +
            list("t", threads, threads_, wall, 5);
    }
    procs_.swap(procs);
    threads_.swap(threads);
    lastNs_ = nowNs;
    return out;
  }

 private:
  static constexpr int kMaxThreads = 40;
  using Times = std::map<int, uint64_t>;

  static void read(int pid, int tid, int key, Times &out) {
    const int id = ClockId(pid, tid);
    uint64_t ns = 0;
    if (id != -1 && ClockTime(id, nullptr, &ns) != -1) out[key] = ns;
  }

  static std::string list(const char *prefix, const Times &now,
                          const Times &before, uint64_t wall, size_t most) {
    std::vector<std::pair<uint64_t, int>> used;
    for (const auto &entry : now) {
      const auto old = before.find(entry.first);
      const uint64_t start = old == before.end() ? 0 : old->second;
      if (entry.second > start)
        used.emplace_back(entry.second - start, entry.first);
    }
    std::sort(used.rbegin(), used.rend());
    if (used.size() > most) used.resize(most);
    std::string out;
    for (const auto &u : used) {
      char part[48];
      snprintf(part, sizeof(part), "%s%s%d %.1f%%", out.empty() ? "" : ", ",
               prefix, u.second, 100.0 * (double)u.first / (double)wall);
      out += part;
    }
    return out;
  }

  uint64_t lastNs_ = 0;
  Times procs_;
  Times threads_;
};
