#pragma once

/*
 * Test builds: saves the log to the USB stick as it grows, so that a reset of
 * the unit loses at most kSeconds of it.  OPENENTUNE_LOG_MIRROR names the folder.
 *
 * Only new bytes are written.  Copying the whole log every 10 s took longer
 * the longer the run was.  Each part is closed and flushed after every write,
 * and a new one is begun after 32 KB: a reset during a write can damage only
 * the last part.
 *
 * The USB stick's driver uses 10 to 18 % of the core on the DA01, with a write
 * every 2 s as with one every 20 s.  "log to stick:" shows how much of that
 * falls into our writes and how much in between.
 */

#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/neutrino.h>
#include <time.h>
#include <unistd.h>

#include <string>

#include "platform_log.h"

class LogMirror {
 public:
  static void start() {
    const char *dir = getenv("OPENENTUNE_LOG_MIRROR");
    if (dir == nullptr || *dir == '\0') return;
    /* Lets the launcher notice that this process has ended. */
    if (FILE *f = fopen("/tmp/openentuned.pid", "w")) {
      fprintf(f, "%d\n", (int)getpid());
      fclose(f);
    }
    LogMirror *mirror = new LogMirror("/tmp/openentuned.log", dir);
    pthread_t thread;
    if (pthread_create(&thread, nullptr, &LogMirror::run, mirror) == 0)
      pthread_detach(thread);
    else
      delete mirror;
  }

  LogMirror(const char *source, const char *dir) : source_(source), dir_(dir) {}

  /* Copies what is new, at most one buffer.  True if there may be more. */
  bool step() {
    char buf[8192];
    const int in = open(source_.c_str(), O_RDONLY);
    if (in < 0) return false;
    ssize_t n = -1;
    if (lseek(in, offset_, SEEK_SET) == offset_) n = read(in, buf, sizeof(buf));
    close(in);
    if (n <= 0) return false;

    char name[40];
    snprintf(name, sizeof(name), "/openentuned.%04d.log", part_);
    const int out =
        open((dir_ + name).c_str(), O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (out < 0) return false;
    struct _server_info info;
    if (driver_ <= 0 && ConnectServerInfo(0, out, &info) != -1)
      driver_ = info.pid;
    const ssize_t put = write(out, buf, (size_t)n);
    fsync(out);
    close(out);
    if (put <= 0) return false;
    offset_ += put;
    partBytes_ += put;
    if (partBytes_ >= 32768) {
      ++part_;
      partBytes_ = 0;
    }
    return put == (ssize_t)sizeof(buf);
  }

 private:
  static void *run(void *arg) {
    /* The lowest priority of the stock processes, as video decoding. */
    struct sched_param param;
    int policy = 0;
    if (pthread_getschedparam(pthread_self(), &policy, &param) == 0) {
      param.sched_priority = 21;
      pthread_setschedparam(pthread_self(), SCHED_RR, &param);
    }
    LogMirror *mirror = static_cast<LogMirror *>(arg);
    for (;;) {
      const uint64_t cpu0 = mirror->driverCpu(), t0 = now();
      const off_t at = mirror->offset_;
      while (mirror->step()) {
      }
      const uint64_t cpu1 = mirror->driverCpu(), t1 = now();
      if (cpu0 != 0 && mirror->cpu_ != 0)
        logf("log to stick: %d bytes in %d ms, driver pid %d used %d ms; "
             "in the %d ms before %d ms",
             (int)(mirror->offset_ - at), ms(t1 - t0), mirror->driver_,
             ms(cpu1 - cpu0), ms(t0 - mirror->time_), ms(cpu0 - mirror->cpu_));
      mirror->cpu_ = cpu1;
      mirror->time_ = t1;
      sleep(kSeconds);
    }
    return nullptr;
  }

  static uint64_t now() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
  }
  static int ms(uint64_t ns) { return (int)(ns / 1000000); }
  /* CPU time of the process that serves the stick; 0 if not known. */
  uint64_t driverCpu() const {
    if (driver_ <= 0) return 0;
    const int id = ClockId(driver_, 0);
    uint64_t ns = 0;
    return id != -1 && ClockTime(id, nullptr, &ns) != -1 ? ns : 0;
  }

  static const unsigned kSeconds = 20;
  int driver_ = 0;
  uint64_t cpu_ = 0;
  uint64_t time_ = 0;
  std::string source_;
  std::string dir_;
  off_t offset_ = 0;
  off_t partBytes_ = 0;
  int part_ = 0;
};
