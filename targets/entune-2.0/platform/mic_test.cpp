/*
 * mic_test - does the microphone reach Sound.exe while nothing of OpenEntune
 * is projecting?
 *
 * Records through the same path as a CarPlay call (MicCaptureService) and
 * writes only the loudness of each second, never the sound itself.  It sends
 * nothing on the vehicle buses.
 *
 *   mic_test <log file>
 *
 * Steps (seconds since the start; MIC_TEST_SCALE divides them for tests):
 *     5 - 120  Sound without echo cancelling
 *   120 - 180  Sound with echo cancelling
 *   180 - 300  closed, so that Toyota's voice command can have the microphone
 *   300 - 390  Sound without echo cancelling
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

struct Step {
  const char *name;
  const char *ecnr; /* nullptr: microphone closed */
  int from, to;
};
const Step kSteps[] = {
    {"plain, before the voice command", "0", 5, 120},
    {"echo cancelling", "1", 120, 180},
    {"closed", nullptr, 180, 300},
    {"plain, after the voice command", "0", 300, 390},
};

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
  const auto tick = std::chrono::milliseconds(1000 / scale);
  const auto now = [&]() {
    return std::chrono::duration<double>(Clock::now() - start).count() * scale;
  };

  openentune::MicCaptureService mic;
  for (const Step &step : kSteps) {
    if (!waitUntil(at(step.from))) break;
    note("== %.0f s: %s", now(), step.name);
    if (step.ecnr == nullptr) continue;
    setenv("AA_MIC_ECNR", step.ecnr, 1);
    takeLevel();
    int status = 1;
    if (!mic.start(onFrame, &status)) {
      note("   did not open (status %d)", status);
      continue;
    }
    Level all;
    for (auto next = Clock::now() + tick; next <= at(step.to); next += tick) {
      if (!waitUntil(next)) break;
      const Level l = takeLevel();
      note("%5.0f s  frames %3u  peak %5d  rms %7.1f  not zero %3u %%", now(),
           l.frames, l.peak,
           l.samples ? __builtin_sqrt(l.squares / l.samples) : 0.0,
           l.samples ? 100 * l.nonzero / l.samples : 0);
      all.frames += l.frames;
      all.samples += l.samples;
      all.nonzero += l.nonzero;
      if (l.peak > all.peak) all.peak = l.peak;
    }
    mic.stop();
    note("   total: frames %u, peak %d, samples not zero %u of %u", all.frames,
         all.peak, all.nonzero, all.samples);
  }
  mic.stop();
  note("== %.0f s: %s", now(), g_quit ? "stopped by a signal" : "finished");
  if (g_out != nullptr) fclose(g_out);
  return 0;
}
