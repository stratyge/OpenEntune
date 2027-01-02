/*
 * mic_test - can Toyota's own software hold the microphone on for us while the
 * music plays on?
 *
 * Records through the same path as a CarPlay call (MicCaptureService) and
 * writes only the loudness, never the sound itself.
 *
 *   mic_test <log file>         the test, 80 s
 *   mic_test <log file> close   only puts the memory back and ends the voice
 *                               session (after a crash)
 *
 * PARKED ONLY.  Once, at 52 s: it changes 8 bytes in the memory of the running
 * kingdom.exe, so that its "start voice" message does not silence the music,
 * asks it to start the sound part of its voice command, puts the 8 bytes back
 * when the session is on (2 s at the latest) and ends the session after 20 s.
 * It sends nothing on the vehicle network itself.  stock_log, started just
 * before, records the answers.  See "mictest7" in docs/da01-notes.md.
 *
 * Before that it compares kingdom's code, the number of the voice sound and
 * the 8 bytes with the expected ones; if anything differs nothing is changed
 * or sent.  Every way out puts the bytes back and ends the session.
 *
 * MIC_TEST_SCALE divides the times for tests.
 */
#include "mic_capture.h"

#include <dlfcn.h>
#ifdef __QNX__
#include <devctl.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/procfs.h>
#endif
#include <signal.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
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

/* The memory of kingdom.exe.  Only setOverride() writes. */
#ifdef __QNX__
static int g_kingdomPid = -1;
static int openKingdom() {
  DIR *dir = opendir("/proc");
  if (dir == nullptr) return -1;
  int found = -1;
  while (struct dirent *e = readdir(dir)) {
    const int pid = atoi(e->d_name);
    if (pid <= 1) continue;
    char path[32];
    snprintf(path, sizeof path, "/proc/%d/as", pid);
    const int fd = open(path, O_RDONLY);
    if (fd < 0) continue;
    union {
      procfs_debuginfo info;
      char room[sizeof(procfs_debuginfo) + 256];
    } map;
    memset(&map, 0, sizeof map);
    if (devctl(fd, DCMD_PROC_MAPDEBUG_BASE, &map, sizeof map - 1, nullptr) ==
        0) {
      const char *slash = strrchr(map.info.path, '/');
      if (strcmp(slash ? slash + 1 : map.info.path, "kingdom.exe") == 0) {
        found = fd;
        g_kingdomPid = pid;
        break;
      }
    }
    close(fd);
  }
  closedir(dir);
  return found;
}

static bool kingdomWord(uint32_t address, uint32_t *value) {
  static const int fd = openKingdom();
  return fd >= 0 && lseek(fd, (off_t)address, SEEK_SET) != (off_t)-1 &&
         read(fd, value, sizeof *value) == (ssize_t)sizeof *value;
}

/* Open for writing only for the moment of the write. */
static bool kingdomWrite(uint32_t address, uint32_t value) {
  uint32_t probe;
  if (!kingdomWord(address, &probe)) return false; /* also finds the pid */
  char path[32];
  snprintf(path, sizeof path, "/proc/%d/as", g_kingdomPid);
  const int fd = open(path, O_RDWR);
  if (fd < 0) return false;
  const bool ok = lseek(fd, (off_t)address, SEEK_SET) != (off_t)-1 &&
                  write(fd, &value, sizeof value) == (ssize_t)sizeof value;
  close(fd);
  return ok;
}
#else
bool kingdomWord(uint32_t address, uint32_t *value); /* in the host test */
bool kingdomWrite(uint32_t address, uint32_t value);
#endif

namespace {

using Clock = std::chrono::steady_clock;

volatile sig_atomic_t g_quit = 0;
void onSignal(int) { g_quit = 1; }

/* FRM_apl_sndmsg (0x10b870) from one part of kingdom to another. */
struct KingdomMessage {
  uint8_t header[8];
  uint16_t kind, length;
  uint32_t zero;
  uint16_t from, to;
  uint32_t event, zero2[3];
  uint16_t from2, zero3;
  uint32_t view, sound;
  uint8_t flag, rest[0x1df];
};
static_assert(sizeof(KingdomMessage) == 0x210, "what kingdom receives");
static_assert(offsetof(KingdomMessage, from2) == 0x24 &&
                  offsetof(KingdomMessage, view) == 0x28,
              "places in FRM_apl_sndmsg");

constexpr uint32_t kVoiceSound = 0x82330000;
constexpr uint32_t kVoiceUnit = 0x118c204; /* -1: no voice session */
constexpr uint32_t kPendingUnit = 0x118c200; /* asked for, not started yet */
constexpr uint32_t kNoUnit = 0xffffffff;

/* The program these addresses and numbers were read from? */
const char *checkKingdom() {
  static const struct {
    uint32_t address, value;
  } expected[] = {
      {0x8800e0, 0xe92d41f0}, {0x8800e4, 0xe24ddb02}, /* PUG_invokeFeature */
      {0x87fe34, 0xe92d41f0}, {0x87fe38, 0xe24ddb02}, /* ..terminateFeature */
      {0x10bb10, 0xe92d4070}, {0x10bb14, 0xe24ddf86}, /* receives messages */
      {0xff5f68, 0xfb360},    {0xff5f70, 0x87d8b8},   /* event, handler */
      {0xff5f88, 0xfb32e},    {0xff5f90, 0x87d894},
      {0x8a264c, 0xe5903070}, {0x8a265c, 0xe1530001}, /* uses the override */
      {0x8a26d4, 0xe5d03074}, {0x8a26dc, 0xe5d03075},
      {0x8a26e4, 0xe5d03076}, {0x8a26ec, 0xe5d03077},
      {0x1492568, 0x1001168},                         /* its object */
  };
  uint32_t v;
  for (const auto &e : expected) {
    if (!kingdomWord(e.address, &v)) return "kingdom.exe could not be read";
    if (v != e.value) return "another version of kingdom.exe";
  }
  /* Where the voice recogniser keeps the number of its sound. */
  if (!kingdomWord(0x1366a08, &v) || v != kVoiceSound)
    return "the voice sound has another number";
  return nullptr;
}

/* For one unit kingdom takes four bytes of "start voice" (C6) from here and not
 * from its table: volume, silencing, kind, last.  Set once when it starts, for
 * unit 0x1e, to what the table says as well. */
constexpr uint32_t kOverrideUnit = 0x14925d8, kOverrideBytes = 0x14925dc;
constexpr uint32_t kTheirUnit = 0x1e, kTheirBytes = 0x00107f03; /* 03 7F 10 00 */
constexpr uint32_t kOurUnit = 0x39, kOurBytes = 0x00400003;     /* 03 00 40 00 */

bool overrideIs(uint32_t unit, uint32_t bytes) {
  uint32_t u, b;
  return kingdomWord(kOverrideUnit, &u) && kingdomWord(kOverrideBytes, &b) &&
         u == unit && b == bytes;
}

/* No unit in between: kingdom must never see one unit with the other's bytes. */
bool setOverride(uint32_t unit, uint32_t bytes) {
  return kingdomWrite(kOverrideUnit, kNoUnit) &&
         kingdomWrite(kOverrideBytes, bytes) &&
         kingdomWrite(kOverrideUnit, unit) && overrideIs(unit, bytes);
}

/* Only over values this program can have left there. */
bool restoreOverride() {
  for (int i = 0; i < 5; ++i) {
    if (i != 0) usleep(20000);
    uint32_t u, b;
    if (!kingdomWord(kOverrideUnit, &u) || !kingdomWord(kOverrideBytes, &b))
      continue;
    if (u == kTheirUnit && b == kTheirBytes) return true;
    if ((u != kTheirUnit && u != kOurUnit && u != kNoUnit) ||
        (b != kTheirBytes && b != kOurBytes))
      return false;
    if (setOverride(kTheirUnit, kTheirBytes)) return true;
  }
  return false;
}

enum Request { kNothing, kHold, kEnd };

/* Once the microphone has been opened the library is loaded and repaired. */
int transmit(Request what) {
  void *lib = dlopen("/fs/sd0/libacua.so", RTLD_NOW | RTLD_GLOBAL);
  if (lib == nullptr) return -100;
  typedef int (*fn_post)(unsigned short pno, unsigned short size, void *message,
                         int zero);
  fn_post post = reinterpret_cast<fn_post>(dlsym(lib, "_sys_SndMsg"));
  if (post == nullptr) return -100;
  KingdomMessage m;
  memset(&m, 0, sizeof m);
  m.kind = 0xff00;
  m.length = 0x200;
  m.from = m.from2 = 0xa9; /* the voice recogniser */
  m.to = 0x34;
  m.event = what == kHold ? 0xfb360 : 0xfb32e;
  m.sound = kVoiceSound; /* view 0: no screen */
  m.flag = what == kHold ? 0x01 : 0xff;
  return post(0x1f0, sizeof m, &m, 0);
}

/* Changes of kingdom's voice session, kept in memory: a slow stick must not hide
 * any.  Only the main thread uses this. */
struct Session {
  Clock::time_point at;
  uint32_t pending, unit;
};
constexpr unsigned kMaxSessions = 400;
Session g_sessions[kMaxSessions];
unsigned g_sessionCount = 0;
void watchSession() {
  static uint32_t unit = kNoUnit, pending = kNoUnit;
  uint32_t u, p;
  if (!kingdomWord(kPendingUnit, &p) || !kingdomWord(kVoiceUnit, &u)) return;
  if (u == unit && p == pending) return;
  unit = u;
  pending = p;
  if (g_sessionCount < kMaxSessions)
    g_sessions[g_sessionCount++] = {Clock::now(), p, u};
}

/* The recording's thread is the one registered with the message system, so it
 * sends, between two frames.  If no frames come the caller's thread does. */
std::atomic<int> g_request{kNothing};
std::atomic<int> g_result{0};
std::atomic<bool> g_sent{false};

void serveRequest() {
  const int r = g_request.exchange(kNothing);
  if (r == kNothing) return;
  g_result = transmit(static_cast<Request>(r));
  g_sent = true;
}

int sendRequest(Request what) {
  g_sent = false;
  g_request = what;
  for (int i = 0; i < 60 && !g_sent; ++i) {
    watchSession();
    usleep(5000);
  }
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
Clock::time_point g_lastFrame;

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
  g_lastFrame = Clock::now();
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

/* Kept in memory and written now and then: writing to the stick holds up the
 * sound.  The stick may be pulled at any time; the test goes on without it. */
std::string g_text;
void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...) {
  char line[256];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  g_text += line;
  g_text += '\n';
}

void writeNotes() {
  if (g_out != nullptr && !g_text.empty()) {
    fwrite(g_text.data(), 1, g_text.size(), g_out);
    fflush(g_out);
    fsync(fileno(g_out));
  }
  g_text.clear();
}

/* false: asked to stop */
bool waitUntil(Clock::time_point t) {
  while (Clock::now() < t) {
    if (g_quit) return false;
    watchSession();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return !g_quit;
}

/* false also if the recording stands still: then only kingdom can tell. */
bool soundNow() {
  std::lock_guard<std::mutex> lock(g_levelMutex);
  return g_sound && Clock::now() - g_lastFrame < std::chrono::seconds(1);
}

/* Ends the session and looks whether kingdom did.  Ending twice is harmless:
 * kingdom itself ends features that are not running. */
bool endSession() {
  bool sent = false;
  for (int attempt = 0; attempt < 2; ++attempt) {
    const int r = sendRequest(kEnd);
    uint32_t unit = 0;
    bool over = false;
    for (int i = 0; i < 30 && !over; ++i) {
      usleep(100000);
      watchSession();
      over = kingdomWord(kVoiceUnit, &unit) && unit == kNoUnit && !soundNow();
    }
    note("== end sent, result %d; voice unit %d, microphone %s", r, (int)unit,
         soundNow() ? "STILL ON" : "off");
    if (r == 0 && over) return true;
    sent = sent || r == 0;
  }
  return sent && !soundNow();
}

constexpr int kFrom = 44, kFirstAt = 52, kHoldFor = 20, kTo = 80;
constexpr int kLastAt = 58; /* no attempt after this */
constexpr int kMaxOpen = 12; /* recordings */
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
  /* First of all, and also if the recording does not open. */
  const bool back =
      !closeOnly || (checkKingdom() == nullptr && restoreOverride());
  if (g_quit || !mic.start(onFrame, &status)) {
    note("== %.1f s: the recording did not open (status %d), nothing sent",
         now(), status);
    writeNotes();
    return closeOnly ? 3 : 1;
  }
  if (closeOnly) {
    const char *differs = checkKingdom();
    note("== close: %s", differs ? differs : "ending the session");
    const bool over = differs == nullptr && endSession();
    mic.stop();
    if (!back) note("== close: THE 8 BYTES ARE NOT BACK");
    writeNotes();
    return over && back ? 0 : 3;
  }
  note("== %.1f s: recording, number %u", now(), mic.recordingId());

  unsigned shown = 0, sessionsShown = 0;
  int still = 0;
  bool sent = false, heard = false, ended = true, restored = true;
  int opened = 1;
  Clock::time_point endAt, readyAt = Clock::now(), writeAt;
  uint32_t unit = kNoUnit;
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
    for (; sessionsShown < g_sessionCount; ++sessionsShown) {
      const Session &c = g_sessions[sessionsShown];
      note("   %.2f s: kingdom: asked for %d, active %d", seconds(c.at),
           (int)c.pending, (int)c.unit);
    }
    const Level l = takeLevel();
    if (!kingdomWord(kVoiceUnit, &unit)) unit = 0xeeeeeeee;
    note("%6.1f s  frames %3u  peak %5d  rms %7.1f  not zero %3u %%  unit %d",
         now(), l.frames, l.peak,
         l.samples ? __builtin_sqrt(l.squares / l.samples) : 0.0,
         l.samples ? 100 * l.nonzero / l.samples : 0, (int)unit);
    still = l.frames == 0 ? still + 1 : 0;
    if (mic.lost() || still >= 4) {
      /* A busy unit does this: all buffers are used up at once. */
      note("== %.1f s: the recording ended", now());
      if (!ended) {
        note("== %.2f s: ending the session", now());
        ended = endSession();
        if (!ended) break;
      }
      mic.stop();
      bool open = false;
      while (!open && !g_quit && opened < kMaxOpen && Clock::now() < at(kTo)) {
        waitUntil(Clock::now() + tick);
        ++opened;
        open = mic.start(onFrame, &status);
      }
      if (!open) {
        why = "the recording does not stay open";
        break;
      }
      note("== %.1f s: recording, number %u", now(), mic.recordingId());
      still = 0;
      next = Clock::now();
      readyAt = next + 4 * tick;
      continue;
    }
    const auto t = Clock::now();
    /* Not in the seconds that matter most. */
    if (t >= writeAt && (ended || t >= endAt - 10 * tick)) {
      writeNotes();
      writeAt = t + 4 * tick;
    }
    if (!sent && l.frames != 0 && t >= readyAt && t >= at(kFirstAt) &&
        t < at(kLastAt)) {
      const char *differs = checkKingdom();
      if (differs == nullptr && soundNow())
        differs = "the microphone was on already";
      uint32_t pending = 0;
      if (differs == nullptr &&
          (unit != kNoUnit || !kingdomWord(kPendingUnit, &pending) ||
           pending != kNoUnit))
        differs = "Toyota has a voice session of its own";
      if (differs == nullptr && !overrideIs(kTheirUnit, kTheirBytes)) {
        uint32_t u = 0, b = 0;
        kingdomWord(kOverrideUnit, &u);
        kingdomWord(kOverrideBytes, &b);
        note("== the 8 bytes are %08x %08x", (unsigned)u, (unsigned)b);
        differs = "the 8 bytes are not the expected ones";
      }
      if (differs != nullptr) {
        why = differs;
        note("== nothing changed, nothing sent");
        break;
      }
      note("== %.2f s: changing the 8 bytes", now());
      writeNotes();
      const double s = now();
      const bool changed = setOverride(kOurUnit, kOurBytes);
      if (!changed || g_quit) {
        restored = restoreOverride();
        note("== %.2f s: %s; nothing sent", s,
             changed ? "changed" : "the 8 bytes could not be changed");
        why = changed ? "stopped by a signal" : "no write access";
        break;
      }
      sent = true; /* before sending: every way out must end the session */
      ended = false;
      const auto start = Clock::now();
      endAt = start + std::chrono::milliseconds(kHoldFor * 1000 / scale);
      const double s2 = now();
      const int r = sendRequest(kHold);
      /* Kingdom reads the bytes when it sends; the session follows that. */
      uint32_t active = kNoUnit;
      while (r == 0 && active != kOurUnit && !g_quit &&
             Clock::now() < start + std::chrono::seconds(2)) {
        usleep(5000);
        watchSession();
        if (!kingdomWord(kVoiceUnit, &active)) active = kNoUnit;
      }
      const double s3 = now();
      restored = restoreOverride();
      note("== %.2f s: changed; %.2f s: asked kingdom to start, result %d", s,
           s2, r);
      note("== %.2f s: session %s; the 8 bytes are %s", s3,
           active == kOurUnit ? "ON" : "not on",
           restored ? "back" : "NOT BACK");
      if (r != 0 || !restored) {
        why = r != 0 ? "the request could not be sent"
                     : "the 8 bytes could not be put back";
        break;
      }
      next = Clock::now();
    } else if (!ended && t >= endAt) {
      note("== %.2f s: ending the session", now());
      ended = endSession();
      if (!ended) break;
      next = Clock::now(); /* that may have taken seconds */
    }
  }
  if (!ended) {
    note("== %.2f s: ending the session", now());
    ended = endSession();
  }
  mic.stop();
  if (!restored) restored = restoreOverride();
  note("== %.1f s: %s; sound heard: %s%s%s", now(), why, heard ? "YES" : "no",
       ended ? "" : "; THE SESSION DID NOT END",
       restored ? "" : "; THE 8 BYTES ARE NOT BACK");
  writeNotes();
  if (g_out != nullptr) fclose(g_out);
  return !ended || !restored ? 3 : sent ? 0 : 1;
}
