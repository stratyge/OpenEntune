/*
 * mic_test - is the microphone live while Toyota's voice command uses it?
 *
 * Records through the same path as a CarPlay call (MicCaptureService) and
 * writes only the loudness of each half second, never the sound itself.  It
 * sends nothing on the vehicle buses.
 *
 *   mic_test <log file>
 *
 * Sound.exe has one recording at a time; opening one ends the other's.  So when
 * the voice command opens the microphone, our recording ends.  Half a second
 * later this takes it back, with the voice command still on, and goes on
 * recording.  The voice command hears nothing from then on.  That happens at
 * most kMaxRecordings times, from 5 to 170 s after the start (MIC_TEST_SCALE
 * divides the times for tests).
 */
#include "mic_capture.h"

#include <signal.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

#include "acua_input.h"
#include "platform_log.h"

extern "C" {
#include "acua_gotfix.h"
}

namespace openentune {
/* As in acua_input.cpp, without the touch and key listeners. */
std::mutex g_acuaBootstrapMutex;

bool acuaGotfixApply(void *handle, unsigned base) {
  static unsigned done = 0;
  if (base != done) {
    if (acua_gotfix_apply(handle, base) < 0) return false;
    done = base;
  }
  return true;
}
}  // namespace openentune

namespace {

using Clock = std::chrono::steady_clock;

volatile sig_atomic_t g_quit = 0;
void onSignal(int) { g_quit = 1; }

struct Level {
  unsigned frames = 0, samples = 0, nonzero = 0;
  int peak = 0;
  double squares = 0;
};
std::mutex g_levelMutex;
Level g_level;

void onFrame(const uint8_t *data, size_t bytes) {
  Level l;
  l.frames = 1;
  for (size_t i = 0; i + 1 < bytes; i += 2) {
    int16_t v;
    memcpy(&v, data + i, sizeof v);
    const int a = v < 0 ? -(int)v : v;
    if (a > l.peak) l.peak = a;
    if (v != 0) ++l.nonzero;
    l.squares += (double)v * v;
    ++l.samples;
  }
  std::lock_guard<std::mutex> lock(g_levelMutex);
  g_level.frames += l.frames;
  g_level.samples += l.samples;
  g_level.nonzero += l.nonzero;
  g_level.squares += l.squares;
  if (l.peak > g_level.peak) g_level.peak = l.peak;
}

Level takeLevel() {
  std::lock_guard<std::mutex> lock(g_levelMutex);
  Level l = g_level;
  g_level = Level();
  return l;
}

FILE *g_out = nullptr;

/* The stick may be pulled at any time: the test goes on without it. */
void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  if (g_out != nullptr) {
    vfprintf(g_out, fmt, ap);
    fputc('\n', g_out);
    fflush(g_out);
    fsync(fileno(g_out));
  }
  va_end(ap);
}

/* false: asked to stop */
bool waitUntil(Clock::time_point t) {
  while (Clock::now() < t) {
    if (g_quit) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return !g_quit;
}

constexpr int kFrom = 5, kTo = 170, kMaxRecordings = 9;

}  // namespace

int main(int argc, char **argv) {
  if (argc != 2) {
    fprintf(stderr, "usage: mic_test <log file>\n");
    return 2;
  }
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_handler = onSignal;
  sigaction(SIGTERM, &sa, nullptr);
  sigaction(SIGINT, &sa, nullptr);
  sigaction(SIGHUP, &sa, nullptr);

  g_out = fopen(argv[1], "w");
  const char *env = getenv("MIC_TEST_SCALE");
  const int scale = env != nullptr && atoi(env) > 0 ? atoi(env) : 1;
  const auto start = Clock::now();
  const auto at = [&](int s) {
    return start + std::chrono::milliseconds(s * 1000 / scale);
  };
  const auto tick = std::chrono::milliseconds(500 / scale);
  const auto pause = std::chrono::milliseconds(500 / scale);
  const auto now = [&]() {
    return std::chrono::duration<double>(Clock::now() - start).count() * scale;
  };

  openentune::MicCaptureService mic;
  setenv("AA_MIC_ECNR", "0", 1);
  waitUntil(at(kFrom));
  unsigned lastId = 0;
  for (int n = 1; n <= kMaxRecordings && !g_quit && Clock::now() < at(kTo);
       ++n) {
    takeLevel();
    int status = 1;
    if (!mic.start(onFrame, &status)) {
      note("== %.1f s: recording %d did not open (status %d)", now(), n,
           status);
      waitUntil(Clock::now() + pause);
      continue;
    }
    const unsigned id = mic.recordingId();
    note("== %.1f s: recording %d, number %u%s", now(), n, id,
         lastId != 0 && id != lastId + 1 ? ", ANOTHER PROGRAM RECORDED BEFORE"
                                         : "");
    Level all;
    int still = 0; /* half seconds without any frame */
    for (auto next = Clock::now() + tick;
         next <= at(kTo) && waitUntil(next) && !mic.lost() && still < 8;
         next += tick) {
      const Level l = takeLevel();
      still = l.frames == 0 ? still + 1 : 0;
      note("%6.1f s  frames %3u  peak %5d  rms %7.1f  not zero %3u %%", now(),
           l.frames, l.peak,
           l.samples ? __builtin_sqrt(l.squares / l.samples) : 0.0,
           l.samples ? 100 * l.nonzero / l.samples : 0);
      all.frames += l.frames;
      all.samples += l.samples;
      all.nonzero += l.nonzero;
      if (l.peak > all.peak) all.peak = l.peak;
    }
    lastId = mic.recordingId(); /* it may have started again by itself */
    const bool lost = mic.lost() || still >= 8;
    mic.stop();
    note("   %.1f s: %s; frames %u, peak %d, samples not zero %u of %u", now(),
         lost ? "ended from outside" : "closed", all.frames, all.peak,
         all.nonzero, all.samples);
    if (!lost) break; /* time is up */
    waitUntil(Clock::now() + pause);
  }
  mic.stop();
  note("== %.0f s: %s", now(), g_quit ? "stopped by a signal" : "finished");
  if (g_out != nullptr) fclose(g_out);
  return 0;
}
