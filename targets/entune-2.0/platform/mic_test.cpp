/*
 * mic_test - does Toyota's "start voice" message switch the microphone on?
 *
 * Records through the same path as a CarPlay call (MicCaptureService) and
 * writes only the loudness, never the sound itself.
 *
 *   mic_test <log file>         the test, 58 s
 *   mic_test <log file> close   only sends "stop voice" (after a crash)
 *
 * THIS SENDS ON THE VEHICLE NETWORK (AVC-LAN): at most two times 85 A4 C6, the
 * message kingdom.exe sends when the voice button is pressed, each followed by
 * 85 A4 C7, the one it sends at the end.  Parked only.  See "mictest3" in
 * docs/da01-notes.md.  The first goes out only if the microphone was silent
 * until then, the second only if the first one brought sound.  Every way out
 * sends the stop message if a start was sent.
 *
 * MIC_TEST_SCALE divides the times for tests.
 */
#include "mic_capture.h"

#include <dlfcn.h>
#include <signal.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdarg>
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

/* As kingdom.exe fills it in (0x8889e8): from, to, operation, data. */
struct LanMessage {
  uint8_t from, to, op, unused;
  uint16_t length, unused2;
  uint8_t data[0xfc];
};
static_assert(sizeof(LanMessage) == 0x104, "layout of AvcLan_Transmission");

/* Once the microphone has been opened the library is loaded and repaired. */
int transmit(bool start) {
  typedef int (*fn_send)(int mode, const LanMessage *message, int cycle);
  static const uint8_t volume[] = {0x03, 0x7f, 0x40, 0x03, 0x01, 0x00};
  void *lib = dlopen("/fs/sd0/libacua.so", RTLD_NOW | RTLD_GLOBAL);
  fn_send send =
      lib != nullptr
          ? reinterpret_cast<fn_send>(dlsym(lib, "AvcLan_Transmission"))
          : nullptr;
  if (send == nullptr) return -100;
  LanMessage m;
  memset(&m, 0, sizeof m);
  m.from = 0x85;
  m.to = 0xa4;
  m.op = start ? 0xc6 : 0xc7;
  if (start) {
    m.length = sizeof volume;
    memcpy(m.data, volume, sizeof volume);
  }
  return send(0, &m, 0);
}

/* The recording's thread is the one registered with the message system, so it
 * sends, between two frames.  If no frames come the caller's thread does. */
enum { kNothing, kStart, kStop };
std::atomic<int> g_request{kNothing};
std::atomic<int> g_result{0};
std::atomic<bool> g_sent{false};

void serveRequest() {
  const int r = g_request.exchange(kNothing);
  if (r == kNothing) return;
  g_result = transmit(r == kStart);
  g_sent = true;
}

int sendVoice(bool start) {
  g_sent = false;
  g_request = start ? kStart : kStop;
  for (int i = 0; i < 30 && !g_sent; ++i) usleep(10000);
  serveRequest();
  while (!g_sent) usleep(1000); /* taken by the other thread just now */
  return g_result;
}

/* Changes between digital zero and sound, to 20 ms. */
struct Change {
  Clock::time_point at;
  bool sound;
};
constexpr unsigned kMaxChanges = 200;
Change g_changes[kMaxChanges];
unsigned g_changeCount = 0; /* under g_levelMutex, like g_changes */
bool g_sound = false;

struct Level {
  unsigned frames = 0, samples = 0, nonzero = 0;
  int peak = 0;
  double squares = 0;
};
std::mutex g_levelMutex;
Level g_level;

void onFrame(const uint8_t *data, size_t bytes) {
  serveRequest();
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
  if ((l.nonzero != 0) != g_sound) {
    g_sound = l.nonzero != 0;
    if (g_changeCount < kMaxChanges)
      g_changes[g_changeCount++] = {Clock::now(), g_sound};
  }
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

constexpr int kFrom = 5, kTo = 58;
constexpr int kStartAt[] = {15, 38}, kStopAt[] = {30, 50};

}  // namespace

int main(int argc, char **argv) {
  const bool closeOnly = argc == 3 && strcmp(argv[2], "close") == 0;
  if (argc != 2 && !closeOnly) {
    fprintf(stderr, "usage: mic_test <log file> [close]\n");
    return 2;
  }
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_handler = onSignal;
  sigaction(SIGTERM, &sa, nullptr);
  sigaction(SIGINT, &sa, nullptr);
  sigaction(SIGHUP, &sa, nullptr);
  signal(SIGPIPE, SIG_IGN);

  g_out = fopen(argv[1], closeOnly ? "a" : "w");
  const char *env = getenv("MIC_TEST_SCALE");
  const int scale = env != nullptr && atoi(env) > 0 ? atoi(env) : 1;
  const auto begin = Clock::now();
  const auto at = [&](int s) {
    return begin + std::chrono::milliseconds(s * 1000 / scale);
  };
  const auto tick = std::chrono::milliseconds(500 / scale);
  const auto seconds = [&](Clock::time_point t) {
    return std::chrono::duration<double>(t - begin).count() * scale;
  };
  const auto now = [&]() { return seconds(Clock::now()); };

  openentune::MicCaptureService mic;
  setenv("AA_MIC_ECNR", "0", 1);
  if (!closeOnly) waitUntil(at(kFrom));
  int status = 1;
  if (g_quit || !mic.start(onFrame, &status)) {
    note("== %.1f s: the recording did not open (status %d), nothing sent",
         now(), status);
    return closeOnly ? 3 : 1;
  }
  if (closeOnly) {
    const int r = sendVoice(false);
    note("== close: \"stop voice\" sent, result %d", r);
    mic.stop();
    return r == 0 ? 0 : 3;
  }
  note("== %.1f s: recording, number %u", now(), mic.recordingId());

  bool started = false, heard = false;
  int stopResult = 0;
  const auto stopVoice = [&]() {
    if (!started) return;
    const double t = now();
    stopResult = sendVoice(false);
    if (stopResult != 0) stopResult = sendVoice(false);
    started = false;
    note("== %.2f s: \"stop voice\" sent, result %d", t, stopResult);
  };

  unsigned shown = 0;
  int round = 0, still = 0;
  const char *why = "finished";
  for (auto next = Clock::now() + tick; next <= at(kTo); next += tick) {
    if (!waitUntil(next)) {
      why = "stopped by a signal";
      break;
    }
    Change changes[kMaxChanges];
    unsigned count;
    {
      std::lock_guard<std::mutex> lock(g_levelMutex);
      count = g_changeCount;
      memcpy(changes, g_changes, count * sizeof changes[0]);
    }
    for (; shown < count; ++shown) {
      note("   %.2f s: %s", seconds(changes[shown].at),
           changes[shown].sound ? "SOUND" : "silent");
      if (changes[shown].sound) heard = true;
    }
    const Level l = takeLevel();
    note("%6.1f s  frames %3u  peak %5d  rms %7.1f  not zero %3u %%", now(),
         l.frames, l.peak,
         l.samples ? __builtin_sqrt(l.squares / l.samples) : 0.0,
         l.samples ? 100 * l.nonzero / l.samples : 0);
    still = l.frames == 0 ? still + 1 : 0;
    if (mic.lost() || still >= 4) {
      why = "the recording was ended from outside";
      break;
    }
    if (round < 2 && !started && Clock::now() >= at(kStartAt[round])) {
      if (round == 0 && heard) {
        why = "the microphone was on already, nothing sent";
        break;
      }
      if (round == 1 && !heard) {
        why = "no sound after the first message, no second one sent";
        break;
      }
      started = true; /* before sending: every way out must send the stop */
      const double t = now();
      const int r = sendVoice(true);
      note("== %.2f s: \"start voice\" sent, result %d", t, r);
    } else if (started && Clock::now() >= at(kStopAt[round])) {
      stopVoice();
      ++round;
    }
  }
  stopVoice();
  mic.stop();
  note("== %.1f s: %s; sound heard: %s", now(), why, heard ? "YES" : "no");
  if (g_out != nullptr) fclose(g_out);
  return stopResult == 0 ? 0 : 3;
}
