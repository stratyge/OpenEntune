#pragma once

/*
 * Which processes and threads used the CPU, logged every 10 s (AA_PROFILE).
 *
 * Times come from the kernel's CPU-time clocks (ClockId/ClockTime), which does
 * not involve the processes themselves.  Only the name of a process that ranks
 * high is read, once, from /proc/<pid>/as.  This replaces "pidin ar" in test
 * launchers: that takes a minute on a busy single-core unit.
 */

#include <devctl.h>
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/neutrino.h>
#include <sys/procfs.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "platform_log.h"

class CpuTop {
 public:
  /* Starts a thread that lives as long as the process. */
  static void start() {
    pthread_t thread;
    if (pthread_create(&thread, nullptr, &CpuTop::run, nullptr) == 0)
      pthread_detach(thread);
  }

 private:
  static constexpr int kMaxThreads = 150;
  static constexpr size_t kMostProcs = 8;
  static constexpr size_t kMostThreads = 3;
  using Times = std::map<int, uint64_t>;
  using Ranked = std::vector<std::pair<uint64_t, int>>;

  static void *run(void *) {
    CpuTop top;
    for (;;) {
      const std::string line = top.sample();
      if (!line.empty()) logf("cpu use: %s", line.c_str());
      sleep(10);
    }
    return nullptr;
  }

  /* "total 97%: navicore.exe/123 30.1% (t9 28.0, t4 1.0), ..." */
  std::string sample() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const uint64_t now =
        (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;

    Times procs;
    if (DIR *dir = opendir("/proc")) {
      while (struct dirent *e = readdir(dir)) {
        const int pid = atoi(e->d_name);
        /* Process 1 is the kernel; its idle thread would count as use. */
        if (pid > 1) read(pid, 0, pid, procs);
      }
      closedir(dir);
    }
    /* Threads only of the processes that ranked high last time. */
    std::map<int, Times> threads;
    for (int pid : watched_)
      for (int tid = 1; tid <= kMaxThreads; ++tid)
        read(pid, tid, tid, threads[pid]);

    std::string out;
    std::set<int> watch;
    watch.insert(getpid());
    if (lastNs_ != 0 && now > lastNs_) {
      const double wall = (double)(now - lastNs_);
      uint64_t total = 0;
      Ranked used = rank(procs, procs_, &total);
      if (used.size() > kMostProcs) used.resize(kMostProcs);
      char part[96];
      snprintf(part, sizeof(part), "total %.0f%%:", 100.0 * total / wall);
      out = part;
      for (const auto &u : used) {
        watch.insert(u.second);
        snprintf(part, sizeof(part), " %s/%d %.1f%%", name(u.second).c_str(),
                 u.second, 100.0 * u.first / wall);
        out += part;
        const auto before = threads_.find(u.second);
        const auto after = threads.find(u.second);
        if (before == threads_.end() || after == threads.end()) continue;
        Ranked busy = rank(after->second, before->second, nullptr);
        if (busy.size() > kMostThreads) busy.resize(kMostThreads);
        out += " (";
        for (size_t i = 0; i < busy.size(); ++i) {
          snprintf(part, sizeof(part), "%st%d %.1f", i ? ", " : "",
                   busy[i].second, 100.0 * busy[i].first / wall);
          out += part;
        }
        out += ")";
      }
    }
    procs_.swap(procs);
    threads_.swap(threads);
    watched_.swap(watch);
    lastNs_ = now;
    return out;
  }

  static void read(int pid, int tid, int key, Times &out) {
    const int id = ClockId(pid, tid);
    uint64_t ns = 0;
    if (id != -1 && ClockTime(id, nullptr, &ns) != -1) out[key] = ns;
  }

  static Ranked rank(const Times &now, const Times &before, uint64_t *total) {
    Ranked used;
    for (const auto &entry : now) {
      const auto old = before.find(entry.first);
      const uint64_t start = old == before.end() ? 0 : old->second;
      if (entry.second <= start) continue;
      used.emplace_back(entry.second - start, entry.first);
      if (total) *total += entry.second - start;
    }
    std::sort(used.rbegin(), used.rend());
    return used;
  }

  const std::string &name(int pid) {
    std::string &known = names_[pid];
    if (!known.empty()) return known;
    known = "?";
    char path[32];
    snprintf(path, sizeof(path), "/proc/%d/as", pid);
    const int fd = open(path, O_RDONLY);
    if (fd < 0) return known;
    union {
      procfs_debuginfo info;
      char room[sizeof(procfs_debuginfo) + 256];
    } map;
    memset(&map, 0, sizeof(map));
    if (devctl(fd, DCMD_PROC_MAPDEBUG_BASE, &map, sizeof(map) - 1, nullptr) ==
            0 &&
        map.info.path[0] != '\0') {
      const char *slash = strrchr(map.info.path, '/');
      known.assign(slash ? slash + 1 : map.info.path, 0, 24);
    }
    close(fd);
    return known;
  }

  uint64_t lastNs_ = 0;
  Times procs_;
  std::map<int, Times> threads_;
  std::set<int> watched_;
  std::map<int, std::string> names_;
};
