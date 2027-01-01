/*
 * openentuned -- OpenEntune platform daemon for Entune 2.0.
 *
 * Owns the single-owner head-unit resources:
 *   - ACUA touch takeover/restore and the persistent physical key listener
 *   - physical focus switching (HOME single/double) and the APPS selector
 *   - the shared QNX Screen H.264 decode/convert/post pipeline
 *   - ALSA playback (media/guidance) and Sound.exe VoiceIn/ECNR microphone
 *   - USB phone arbitration and projection-app child lifecycle
 *
 * Projection apps (aa-app and cp-app) are separate processes
 * that connect over /tmp/openentune-platform.sock and use the shared
 * services instead of touching vendor libraries directly.
 */
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <spawn.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include <libusb.h>

#include "openentune/IpcProtocol.hpp"
#include "openentune/Logging.h"
#include "acua_input.h"
#include "audio_output.h"
#include "cpu_top.h"
#include "log_mirror.h"
#include "mic_capture.h"
#include "platform_log.h"
#include "selector.h"
#include "video_service.h"

using namespace openentune;
using namespace openentune::ipc;

extern char **environ;

namespace {

std::atomic<bool> g_running(true);
std::atomic<bool> g_rebootRequested(false);
void onSignal(int) { g_running.store(false); }

/* Stock peripheral.exe keeps only two iPod slots.  Its USB monitor inserts a
 * slot when a phone enumerates in configuration 1 and selects configuration 2
 * (the native setup cp-app relies on before its 0x52 switch).  After cp-app
 * resumes stock and the iPhone re-enumerates in configuration 1, stock would
 * normally insert a second slot and then ignore the config-6 unplug, leaking
 * that slot and its HID handle (and holding io-usb endpoints).  Disable only
 * stock's insertion callback during the cp-app handoff/session and restore it
 * when cp-app ends, so stock still owns the initial config-2 setup but never
 * allocates a slot for the post-0x52 config-1 re-enumeration.  Both fields are
 * writable runtime data in the live stock process; no stock files are
 * modified. */
struct IpodStockLayout {
  unsigned connPtrAddr;
  uint32_t insertCb;
  uint32_t removeCb;
};

/* Known stock peripheral.exe layouts.  The connection pointer lives in
 * writable .bss and the callback table at conn+0x58.  Firmware 0167
 * (13TDANNA-DA11_0167) rebuilt peripheral.exe with shifted addresses, so
 * probe the known layouts at runtime instead of pinning one firmware. */
constexpr IpodStockLayout kIpodStockLayouts[] = {
    {0x117ca0u, 0x0010d700u, 0x0010d678u},  /* pre-0167 */
    {0x118300u, 0x0010d9d4u, 0x0010d94cu},  /* 13TDANNA-DA11_0167 */
    {0x1173bcu, 0x0010d298u, 0x0010d210u},  /* 13TDANNA-DA01 01014E */
};
constexpr unsigned kIpodStockFuncsOffset = 0x58u;
constexpr int kHandlerTermGraceTicks = 1;   /* 1 x 20 ms */
constexpr int kHandlerTermStepMs = 20;

pid_t g_peripheralPid = -1;

pid_t findEntunePeripheralPid() {
  if (g_peripheralPid > 0 && g_peripheralPid != getpid() &&
      kill(g_peripheralPid, 0) == 0) {
    return g_peripheralPid;
  }
  g_peripheralPid = -1;
  FILE *f = popen("pidin arg", "r");
  if (f == nullptr) return -1;
  char line[1024];
  pid_t found = -1;
  while (fgets(line, sizeof(line), f) != nullptr) {
    unsigned pid = 0;
    if (strstr(line, "peripheral.exe") == nullptr) continue;
    if (sscanf(line, "%u", &pid) != 1 || (pid_t)pid == getpid()) continue;
    found = (pid_t)pid;
    break;
  }
  pclose(f);
  if (found > 0) g_peripheralPid = found;
  return found;
}

/* Returns true only when the callback is verified to be in the requested
 * state.  Callers must not freeze peripheral.exe for a CarPlay handoff when
 * disabling fails: stock would then mishandle the re-enumeration, which can
 * end in a hard reset of the unit. */
bool setEntuneIpodInsertEnabled(bool enabled) {
  pid_t pid = findEntunePeripheralPid();
  if (pid <= 0) {
    logf("usb: stock peripheral.exe not found; cannot %s iPod insert callback",
         enabled ? "enable" : "disable");
    return false;
  }
  char path[64];
  snprintf(path, sizeof(path), "/proc/%d/as", (int)pid);
  int fd = open(path, O_RDWR);
  if (fd < 0) {
    logf("usb: cannot open %s to %s stock iPod insert callback: %s", path,
         enabled ? "enable" : "disable", strerror(errno));
    return false;
  }

  const IpodStockLayout *layout = nullptr;
  off_t funcs_addr = 0;
  uint32_t funcs[4] = {0};
  for (const IpodStockLayout &cand : kIpodStockLayouts) {
    uint32_t conn = 0;
    uint32_t probe[4] = {0};
    if (lseek(fd, (off_t)cand.connPtrAddr, SEEK_SET) == (off_t)-1 ||
        read(fd, &conn, sizeof(conn)) != (ssize_t)sizeof(conn) || conn == 0) {
      continue;
    }
    const off_t cand_funcs = (off_t)conn + (off_t)kIpodStockFuncsOffset;
    if (lseek(fd, cand_funcs, SEEK_SET) == (off_t)-1 ||
        read(fd, probe, sizeof(probe)) != (ssize_t)sizeof(probe)) {
      continue;
    }
    if (probe[0] != 3 || probe[2] != cand.removeCb || probe[3] != 0 ||
        (probe[1] != cand.insertCb && probe[1] != 0)) {
      continue;
    }
    layout = &cand;
    funcs_addr = cand_funcs;
    memcpy(funcs, probe, sizeof(funcs));
    break;
  }
  if (layout == nullptr) {
    logf("usb: stock USB callback table not found (peripheral pid %d); not changing",
         (int)pid);
    close(fd);
    return false;
  }

  uint32_t desired = enabled ? layout->insertCb : 0;
  if (funcs[1] == desired) {
    close(fd);
    return true;
  }
  const off_t insert_addr = funcs_addr + 4;
  bool ok = false;
  if (lseek(fd, insert_addr, SEEK_SET) != (off_t)-1 &&
      write(fd, &desired, sizeof(desired)) == (ssize_t)sizeof(desired)) {
    uint32_t verify = 0;
    if (lseek(fd, insert_addr, SEEK_SET) != (off_t)-1 &&
        read(fd, &verify, sizeof(verify)) == (ssize_t)sizeof(verify) &&
        verify == desired) {
      ok = true;
    }
  }
  close(fd);
  if (ok) {
    vlogf("usb: %s stock iPod insert callback (peripheral pid %d, layout %08x)",
         enabled ? "enabled" : "disabled", (int)pid, layout->connPtrAddr);
  } else {
    logf("usb: failed to %s stock iPod insert callback (peripheral pid %d): %s",
         enabled ? "enable" : "disable", (int)pid, strerror(errno));
  }
  return ok;
}

/* Release a stock peripheral.exe that a previous cp-app paused for the
 * 0x52 switch but did not resume (for example after an abnormal exit).
 * SIGCONT to a running process is harmless. */
void resumeEntunePeripheral() {
  pid_t pid = findEntunePeripheralPid();
  if (pid > 0) kill(pid, SIGCONT);
}

/* Freeze the stock iPod manager for cp-app's 0x52/config-6 handoff.  It is
 * allowed to finish its own config-2/io-audio setup first; cp-app keeps the
 * freeze through the request and config-6 selection, and every cp-app
 * exit/stop path in the daemon resumes it defensively. */
void freezeEntunePeripheral() {
  pid_t pid = findEntunePeripheralPid();
  if (pid > 0 && kill(pid, SIGSTOP) == 0) {
    vlogf("usb: freezing stock peripheral.exe pid %d for CarPlay handoff",
         (int)pid);
  }
}

/* Stop the per-device stock io-audio handler before starting cp-app.  Doing
 * this once here avoids cp-app scanning the process table again after it has
 * already been started with the stock USB manager pre-frozen. */
void releaseEntuneIpodAudioHandlers() {
  FILE *f = popen("pidin arg", "r");
  if (f == nullptr) return;
  char line[1024];
  pid_t pids[8];
  int n = 0;
  while (fgets(line, sizeof(line), f) != nullptr && n < 8) {
    if (strstr(line, "io-audio") == nullptr ||
        strstr(line, "-d usb") == nullptr ||
        strstr(line, "ipod") == nullptr) {
      continue;
    }
    unsigned pid = 0;
    if (sscanf(line, "%u", &pid) != 1 || (pid_t)pid == getpid()) continue;
    line[strcspn(line, "\n")] = 0;
    vlogf("usb: releasing Entune per-device handler: %.160s", line);
    pids[n++] = (pid_t)pid;
    kill((pid_t)pid, SIGTERM);
  }
  pclose(f);
  for (int t = 0; t < kHandlerTermGraceTicks && n; ++t) {
    int alive = 0;
    for (int i = 0; i < n; ++i) alive |= kill(pids[i], 0) == 0;
    if (!alive) break;
    usleep(kHandlerTermStepMs * 1000);
  }
  for (int i = 0; i < n; ++i) {
    if (kill(pids[i], 0) == 0) {
      logi("usb: handler %d still present after %d ms: SIGKILL", (int)pids[i],
           kHandlerTermGraceTicks * kHandlerTermStepMs);
      kill(pids[i], SIGKILL);
    } else {
      vlogf("usb: handler %d exited cleanly", (int)pids[i]);
    }
  }
}

/* Stock peripheral.exe completes its iPod config-2 setup by spawning a
 * per-device io-audio handler, which creates /dev/snd/ipod-BB-DD. */
bool stockIpodSetupReady(unsigned bus, unsigned addr) {
  char path[64];
  struct stat st;
  snprintf(path, sizeof(path), "/dev/snd/ipod-%02x-%02x", bus & 0xffu,
           addr & 0xffu);
  return stat(path, &st) == 0;
}

template <typename T>
bool payloadAs(const uint8_t *data, uint32_t len, T &out) {
  if (data == nullptr || len < sizeof(T)) return false;
  memcpy(&out, data, sizeof(T));
  return true;
}

bool writeAll(int fd, const uint8_t *data, size_t len) {
  size_t off = 0;
  while (off < len) {
    ssize_t n = ::send(fd, data + off, len - off, 0);
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (n == 0) return false;
    off += (size_t)n;
  }
  return true;
}

bool readAll(int fd, uint8_t *data, size_t len) {
  size_t off = 0;
  while (off < len) {
    ssize_t n = ::recv(fd, data + off, len - off, 0);
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (n == 0) return false;
    off += (size_t)n;
  }
  return true;
}

struct OutFrame {
  std::vector<uint8_t> bytes;
};

class Connection : public std::enable_shared_from_this<Connection> {
 public:
  std::function<void(std::shared_ptr<Connection>, uint16_t, uint32_t,
                     const uint8_t *, uint32_t)>
      onMessage;
  std::function<void(std::shared_ptr<Connection>)> onClosed;
  std::string appId;

  explicit Connection(int fd) : fd_(fd) {}
  ~Connection() { closeSocket(); }

  void start() {
    auto self = shared_from_this();
    writer_ = std::thread([self]() { self->writerLoop(); });
    reader_ = std::thread([self]() { self->readerLoop(); });
  }

  bool send(uint16_t type, uint32_t seq, const void *data, size_t len) {
    if (closed_.load()) return false;
    std::vector<uint8_t> frame(sizeof(Header) + len);
    Header h;
    h.magic = kMagic;
    h.type = type;
    h.flags = 0;
    h.length = (uint32_t)len;
    h.seq = seq;
    memcpy(frame.data(), &h, sizeof(h));
    if (len > 0 && data != nullptr) {
      memcpy(frame.data() + sizeof(h), data, len);
    }
    std::lock_guard<std::mutex> lock(outMutex_);
    if (closed_.load()) return false;
    outQueue_.push_back(OutFrame{std::move(frame)});
    outCv_.notify_one();
    return true;
  }

  void shutdown() {
    closed_.store(true);
    int fd = fd_;
    if (fd >= 0) {
      ::shutdown(fd, SHUT_RDWR);
      ::close(fd);
      fd_ = -1;
    }
    outCv_.notify_all();
  }

  bool closed() const { return closed_.load(); }

 private:
  void closeSocket() {
    shutdown();
    if (writer_.joinable()) {
      if (writer_.get_id() == std::this_thread::get_id()) {
        writer_.detach();
      } else {
        writer_.join();
      }
    }
    if (reader_.joinable()) {
      if (reader_.get_id() == std::this_thread::get_id()) {
        reader_.detach();
      } else {
        reader_.join();
      }
    }
  }

  void writerLoop() {
    for (;;) {
      OutFrame frame;
      {
        std::unique_lock<std::mutex> lock(outMutex_);
        outCv_.wait(lock, [this]() {
          return closed_.load() || !outQueue_.empty();
        });
        if (closed_.load()) break;
        frame = std::move(outQueue_.front());
        outQueue_.pop_front();
      }
      int fd = fd_;
      if (fd < 0 || !writeAll(fd, frame.bytes.data(), frame.bytes.size())) {
        shutdown();
        break;
      }
    }
  }

  void readerLoop() {
    auto self = shared_from_this();
    for (;;) {
      if (closed_.load()) break;
      int fd = fd_;
      if (fd < 0) break;
      Header h;
      if (!readAll(fd, (uint8_t *)&h, sizeof(h))) {
        break;
      }
      if (h.magic != kMagic || h.length > kMaxPayload) {
        break;
      }
      std::vector<uint8_t> payload(h.length);
      if (h.length > 0 && !readAll(fd, payload.data(), h.length)) {
        break;
      }
      if (onMessage) {
        onMessage(self, h.type, h.seq, payload.data(), h.length);
      }
    }
    shutdown();
    if (onClosed) {
      onClosed(self);
    }
  }

  int fd_ = -1;
  std::atomic<bool> closed_{false};
  std::thread reader_;
  std::thread writer_;
  std::mutex outMutex_;
  std::condition_variable outCv_;
  std::deque<OutFrame> outQueue_;
};

bool isAndroidVendor(uint16_t vid) {
  static const uint16_t kVendors[] = {
      0x18d1, /* Google / AOAP */
      0x04e8, /* Samsung */
      0x2717, /* Xiaomi */
      0x2a70, /* OnePlus / OPPO */
      0x22d9, /* OPPO */
      0x2d95, /* vivo */
      0x22b8, /* Motorola */
      0x12d1, /* Huawei */
      0x0bb4, /* HTC */
      0x1004, /* LG */
      0x0fce, /* Sony */
      0x19d2, /* ZTE */
      0x1949, /* Amazon */
      0x1bbb, /* TCL / Alcatel */
      0x2e17, /* Nothing / other */
      0x0b05, /* ASUS */
  };
  for (uint16_t v : kVendors) {
    if (v == vid) return true;
  }
  return false;
}

bool isAccessoryAndroid(uint16_t vid, uint16_t pid) {
  return vid == 0x18d1 && (pid == 0x2d00 || pid == 0x2d01);
}

struct UsbDev {
  uint8_t bus;
  uint8_t addr;
  uint16_t vid;
  uint16_t pid;
  uint8_t dclass;
  std::string key;
};

struct DevRef {
  UsbDev dev;
  libusb_device *raw;
};

std::string devKey(uint8_t bus, uint8_t addr, uint16_t vid, uint16_t pid) {
  char buf[64];
  snprintf(buf, sizeof(buf), "%u:%u:%04x:%04x", bus, addr, vid, pid);
  return buf;
}

class AppHost {
 public:
  AppHost() {
    const char *envAA = getenv("OPENENTUNE_AA_APP");
    if (envAA != nullptr && *envAA != '\0') {
      aaPath_ = envAA;
    } else {
      static const char *candidates[] = {
          "/fs/sd0/p6/openentune/aa-app",
          "/map/aa-app",
      };
      for (const char *p : candidates) {
        if (access(p, X_OK) == 0) {
          aaPath_ = p;
          break;
        }
      }
      if (aaPath_.empty()) aaPath_ = "/map/aa-app";
    }
    const char *envCP = getenv("OPENENTUNE_CP_APP");
    if (envCP != nullptr && *envCP != '\0') {
      cpPath_ = envCP;
    } else {
      static const char *candidates[] = {
          "/fs/sd0/p6/openentune/cp-app",
          "/map/cp-app",
      };
      for (const char *p : candidates) {
        if (access(p, X_OK) == 0) {
          cpPath_ = p;
          break;
        }
      }
      if (cpPath_.empty()) cpPath_ = "/map/cp-app";
    }
    const char *envDiag = getenv("OPENENTUNE_TOUCH_DIAG");
    if (envDiag != nullptr && *envDiag != '\0') {
      touchDiagPath_ = envDiag;
    } else {
      static const char *candidates[] = {
          "/fs/sd0/p6/openentune/touch_diag",
          "/map/touch_diag",
      };
      for (const char *p : candidates) {
        if (access(p, X_OK) == 0) {
          touchDiagPath_ = p;
          break;
        }
      }
      if (touchDiagPath_.empty()) touchDiagPath_ = "/map/touch_diag";
    }
  }

  ~AppHost() { stop(); }

  bool init() {
    int r = libusb_init(&ctx_);
    if (r != 0) {
      logf("usb: libusb_init failed: %d", r);
      return false;
    }
    lastPoll_ = std::chrono::steady_clock::now() -
                std::chrono::seconds(10);
    return true;
  }

  void stop() {
    if (stopChild()) {
      logi("app: stopped child for daemon shutdown");
    }
    if (touchDiagPid_ > 0) {
      kill(touchDiagPid_, SIGTERM);
      waitpid(touchDiagPid_, nullptr, 0);
      touchDiagPid_ = -1;
    }
    if (ctx_ != nullptr) {
      libusb_exit(ctx_);
      ctx_ = nullptr;
    }
  }

  enum ChildKind { ChildNone = 0, ChildAA = 1, ChildCP = 2 };

  pid_t childPid() const { return child_; }
  ChildKind childKind() const { return childKind_; }
  bool childIsAa() const { return child_ > 0 && childKind_ == ChildAA; }
  bool childIsCp() const { return child_ > 0 && childKind_ == ChildCP; }
  bool wantsFastPoll() const { return stockWaitActive_; }
  pid_t touchDiagPid() const { return touchDiagPid_; }
  bool touchDiagRunning() const { return touchDiagPid_ > 0; }

  bool selectAndroidAuto() {
    if (childIsAa()) return true;
    if (child_ > 0) stopChild();
    launchAa();
    return child_ > 0;
  }

  bool selectCarPlay() {
    if (childIsCp()) return true;
    if (cpDead_) {
      logf("selector: CarPlay stopped by a fatal error; unplug the iPhone to try again");
      return false;
    }
    if (child_ > 0) stopChild();
    cpFailures_ = 0;
    cpBlocked_ = false;
    if (needRestart_ && restartKind_ == ChildCP) {
      needRestart_ = false;
      restartKind_ = ChildNone;
    }
    launchCp();
    return child_ > 0;
  }

  bool launchTouchDiag() {
    if (touchDiagPid_ > 0) return true;
    if (access(touchDiagPath_.c_str(), X_OK) != 0) {
      logf("selector: touch_diag not found at %s", touchDiagPath_.c_str());
      return false;
    }
    pid_t pid = -1;
    /* -k: do not register a second key listener.  vehicle.exe cannot
     * unregister group-0x80000041 listeners, so a touch_diag key entry on
     * pno 0x7f04 would stay behind after exit and its undrained ACUA queue
     * overflows after enough key events (hard reset).  openentuned already
     * owns the persistent key listener on 0x7f02. */
    char *argv[] = { (char *)touchDiagPath_.c_str(), (char *)"120",
                     (char *)"0x7f04", (char *)"2000000", (char *)"-k",
                     (char *)nullptr };
    int rc = posix_spawn(&pid, touchDiagPath_.c_str(), nullptr, nullptr, argv,
                         environ);
    if (rc != 0) {
      logf("selector: posix_spawn touch_diag failed: %d", rc);
      return false;
    }
    touchDiagPid_ = pid;
    vlogf("selector: launched touch_diag pid %d", (int)pid);
    return true;
  }

  void killTouchDiag() {
    if (touchDiagPid_ > 0) {
      vlogf("selector: stopping touch_diag pid %d", (int)touchDiagPid_);
      kill(touchDiagPid_, SIGTERM);
    }
  }

  void poll() {
    if (ctx_ == nullptr) return;
    auto now = std::chrono::steady_clock::now();
    const auto pollInterval = stockWaitActive_ ? std::chrono::milliseconds(25)
                                                : std::chrono::milliseconds(100);
    if (now - lastPoll_ < pollInterval) {
      reapChildren();
      return;
    }
    lastPoll_ = now;
    reapChildren();

    libusb_device **list = nullptr;
    ssize_t count = libusb_get_device_list(ctx_, &list);
    std::vector<UsbDev> current;
    std::vector<DevRef> refs;

    if (count > 0) {
      for (ssize_t i = 0; i < count; ++i) {
        struct libusb_device_descriptor desc;
        if (libusb_get_device_descriptor(list[i], &desc) != 0) continue;
        if (desc.bDeviceClass == 0x09) continue; /* hub */
        bool accessory = isAccessoryAndroid(desc.idVendor, desc.idProduct);
        bool androidNormal = isAndroidVendor(desc.idVendor) && !accessory;
        if (!accessory && !androidNormal && desc.idVendor != 0x05ac) {
          continue;
        }
        /* Ignore hubs and known non-phone USB gadgets like the ASIX NIC. */
        if (desc.idVendor == 0x0b95) continue;
        UsbDev d;
        d.bus = libusb_get_bus_number(list[i]);
        d.addr = libusb_get_device_address(list[i]);
        d.vid = desc.idVendor;
        d.pid = desc.idProduct;
        d.dclass = desc.bDeviceClass;
        d.key = devKey(d.bus, d.addr, d.vid, d.pid);
        current.push_back(d);
        refs.push_back(DevRef{d, list[i]});
      }
    }

    std::set<std::string> currentKeys;
    for (const auto &d : current) {
      currentKeys.insert(d.key);
    }

    for (const auto &d : current) {
      if (seen_.count(d.key)) continue;
      seen_.insert(d.key);
      if (d.vid == 0x05ac) {
        /* A failed cp-app resets the iPhone over USB; the resulting
         * re-enumeration is not a fresh plug and must keep the retry delay.
         * After six early failures leave the phone alone until it is
         * genuinely unplugged (see appleAbsent handling below). */
        if (cpBlocked_) {
          activeKey_ = d.key;
          logf("usb: iPhone %04x:%04x ignored until unplug (CarPlay retries exhausted)",
               d.vid, d.pid);
          continue;
        }
        if (needRestart_ && restartKind_ == ChildCP) {
          activeKey_ = d.key;
          auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        restartAt_ - now)
                        .count();
          if (ms < 0) ms = 0;
          vlogf("usb: Apple device %04x:%04x re-enumerated during CarPlay retry; %lld ms left",
               d.vid, d.pid, (long long)ms);
          continue;
        }
        /* After 0x52 the iPhone re-enumerates with extra configurations.
         * Keep the running cp-app alive and let it own the USB session;
         * only a genuinely new Apple device (different bus, or no cp-app)
         * preempts the current projection app. */
        bool sameBus = false;
        if (!activeKey_.empty()) {
          unsigned oldBus = 0, newBus = 0;
          if (sscanf(activeKey_.c_str(), "%u:", &oldBus) == 1 &&
              sscanf(d.key.c_str(), "%u:", &newBus) == 1) {
            sameBus = (oldBus == newBus);
          }
        }
        if (childIsCp() && (activeKey_.empty() || sameBus)) {
          activeKey_ = d.key;
          vlogf("usb: Apple device %04x:%04x re-enumerated; keeping cp-app pid %d",
               d.vid, d.pid, (int)child_);
          continue;
        }
        vlogf("usb: new Apple phone %04x:%04x at %u:%u -> preempting active session",
             d.vid, d.pid, d.bus, d.addr);
        const bool stoppedChild = stopChild();
        cpFailures_ = 0;
        cpBlocked_ = false;
        if (stoppedChild) usleep(150000);
        resetOtherAccessories(d.key, d.key);
        ignoreNormalUntil_ = now + std::chrono::seconds(3);
        activeKey_ = d.key;
        expectAccessory_ = false;
        /* Let stock peripheral.exe finish its native config-2 setup (and
         * spawn its io-audio handler) before freezing it and starting
         * cp-app's direct 0x52/config-6 handoff. */
        stockWaitActive_ = true;
        stockWaitKey_ = d.key;
        stockWaitBus_ = d.bus;
        stockWaitAddr_ = d.addr;
        stockWaitReadyAt_ = {};
        stockWaitDeadline_ =
            std::chrono::steady_clock::now() + std::chrono::seconds(3);
        vlogf("usb: waiting for stock Entune iPod setup on %u:%u",
             d.bus, d.addr);
        continue;
      }
      if (expectAccessory_ && isAccessoryAndroid(d.vid, d.pid)) {
        expectAccessory_ = false;
        activeKey_ = d.key;
        vlogf("usb: selected accessory phone %s", d.key.c_str());
        launchAa();
        continue;
      }
      if (now < ignoreNormalUntil_ && !isAccessoryAndroid(d.vid, d.pid)) {
        vlogf("usb: ignoring normal phone %04x:%04x during preempt settle",
             d.vid, d.pid);
        continue;
      }
      if (!isAccessoryAndroid(d.vid, d.pid) &&
          d.key == lastFailedKey_ &&
          now - lastFailedAt_ < std::chrono::seconds(2)) {
        continue;
      }
      /* A newly attached phone always preempts the current session. */
      vlogf("usb: new phone %04x:%04x at %u:%u -> preempting active session",
           d.vid, d.pid, d.bus, d.addr);
      stopChild();
      usleep(150000);
      if (isAccessoryAndroid(d.vid, d.pid)) {
        resetOtherAccessories("", d.key);
        ignoreNormalUntil_ = now + std::chrono::seconds(3);
        activeKey_ = d.key;
        expectAccessory_ = false;
        vlogf("usb: selected accessory phone %s", d.key.c_str());
        launchAa();
      } else {
        resetOtherAccessories(d.key, d.key); /* all old accessories */
        ignoreNormalUntil_ = now + std::chrono::seconds(3);
        bool ok = handshakeAoap(deviceByKey(refs, d.key));
        if (ok) {
          expectAccessory_ = true;
          activeKey_.clear();
          vlogf("usb: AOAP handshake sent to %04x:%04x; waiting for accessory mode",
               d.vid, d.pid);
        } else {
          logf("usb: AOAP handshake failed for %04x:%04x", d.vid, d.pid);
          lastFailedKey_ = d.key;
          lastFailedAt_ = now;
          seen_.erase(d.key);
        }
      }
    }

    for (auto it = seen_.begin(); it != seen_.end();) {
      if (currentKeys.count(*it) == 0) {
        if (stockWaitActive_ && *it == stockWaitKey_) {
          vlogf("usb: phone removed while waiting for stock Entune iPod setup");
          stockWaitActive_ = false;
        }
        if (*it == activeKey_) {
          vlogf("usb: active phone removed");
          activeKey_.clear();
        }
        it = seen_.erase(it);
      } else {
        ++it;
      }
    }

    if (stockWaitActive_) {
      const auto stockNow = std::chrono::steady_clock::now();
      if (!currentKeys.count(stockWaitKey_)) {
        stockWaitActive_ = false;
        stockWaitReadyAt_ = {};
      } else if (stockIpodSetupReady(stockWaitBus_, stockWaitAddr_)) {
        char path[64];
        snprintf(path, sizeof(path), "/dev/snd/ipod-%02x-%02x",
                 stockWaitBus_ & 0xffu, stockWaitAddr_ & 0xffu);
        if (stockWaitReadyAt_.time_since_epoch().count() == 0) {
          stockWaitReadyAt_ = stockNow;
          vlogf("usb: stock Entune iPod setup ready (%s); letting handler finish",
               path);
        }
        if (stockNow - stockWaitReadyAt_ >= std::chrono::milliseconds(75)) {
          stockWaitActive_ = false;
          stockWaitReadyAt_ = {};
          vlogf("usb: freezing for CarPlay handoff after stock iPod setup");
          launchCpPreFrozen();
        }
      } else if (stockNow >= stockWaitDeadline_) {
        stockWaitActive_ = false;
        stockWaitReadyAt_ = {};
        logf("usb: stock Entune iPod setup timed out; launching cp-app fallback");
        launchCpPreFrozen();
      } else {
        stockWaitReadyAt_ = {};
      }
    }

    bool anyApple = false;
    for (const auto &d : current) {
      if (d.vid == 0x05ac) {
        anyApple = true;
        break;
      }
    }
    if (anyApple) {
      appleAbsent_ = false;
    } else {
      if (!appleAbsent_) {
        appleAbsent_ = true;
        appleAbsentSince_ = now;
      } else if (now >= cpIgnoreRemovalUntil_ &&
                 now - appleAbsentSince_ >= std::chrono::seconds(1)) {
        clearCpRetry("iPhone unplugged");
      }
    }

    /* If the active phone dropped back to normal mode (or was left there
     * after an unclean app session), recover it once the preemption settle
     * window has passed.  This also retries a phone whose first accessory
     * session failed right after launch. */
    if (!expectAccessory_ && activeKey_.empty() &&
        now >= ignoreNormalUntil_) {
      for (const auto &d : current) {
        if (isAccessoryAndroid(d.vid, d.pid) || d.vid == 0x05ac) continue;
        if (d.key == lastFailedKey_ &&
            now - lastFailedAt_ < std::chrono::seconds(2)) {
          continue;
        }
        vlogf("usb: handshaking normal phone %04x:%04x at %u:%u",
             d.vid, d.pid, d.bus, d.addr);
        stopChild();
        usleep(150000);
        resetOtherAccessories(d.key, d.key);
        ignoreNormalUntil_ = now + std::chrono::seconds(3);
        if (handshakeAoap(deviceByKey(refs, d.key))) {
          expectAccessory_ = true;
          activeKey_.clear();
          vlogf("usb: AOAP handshake sent; waiting for accessory mode");
        } else {
          lastFailedKey_ = d.key;
          lastFailedAt_ = now;
        }
        break;
      }
    }

    if (list != nullptr) {
      libusb_free_device_list(list, 1);
    }
    if (needRestart_ && !expectAccessory_ && !activeKey_.empty() &&
        !cpBlocked_ && now >= restartAt_) {
      const ChildKind kind = restartKind_;
      needRestart_ = false;
      restartKind_ = ChildNone;
      if (child_ <= 0) {
        if (kind == ChildCP) {
          launchCp();
        } else {
          launchAa();
        }
      }
    }
  }

 private:
  libusb_device *deviceByKey(const std::vector<DevRef> &refs,
                             const std::string &key) {
    for (const auto &r : refs) {
      if (r.dev.key == key) return r.raw;
    }
    return nullptr;
  }

  static int cpRetrySeconds(int failures) {
    const int s = 2 << (failures > 1 ? failures - 1 : 0);
    return s > 30 ? 30 : s;
  }

  void clearCpRetry(const char* why) {
    cpDead_ = false;
    if (cpFailures_ != 0 || cpBlocked_ ||
        (needRestart_ && restartKind_ == ChildCP)) {
      vlogf("usb: %s: clearing CarPlay retry state", why);
    }
    cpFailures_ = 0;
    cpBlocked_ = false;
    if (needRestart_ && restartKind_ == ChildCP) {
      needRestart_ = false;
      restartKind_ = ChildNone;
    }
  }

  void reapChildren() {
    if (touchDiagPid_ > 0) {
      int status = 0;
      pid_t r = waitpid(touchDiagPid_, &status, WNOHANG);
      if (r == touchDiagPid_) {
        touchDiagPid_ = -1;
        vlogf("selector: touch_diag exited (status 0x%x)", status);
        if (onTouchDiagExit) {
          onTouchDiagExit();
        }
      }
    }
    if (child_ > 0) {
      int status = 0;
      pid_t r = waitpid(child_, &status, WNOHANG);
      if (r == child_) {
        const ChildKind kind = childKind_;
        const auto now = std::chrono::steady_clock::now();
        const auto runtime = now - childStartedAt_;
        vlogf("app: %s exited (status 0x%x)",
             kind == ChildCP ? "cp-app" : "aa-app", status);
        child_ = -1;
        childKind_ = ChildNone;
        if (kind == ChildCP) {
          resumeEntunePeripheral();
          setEntuneIpodInsertEnabled(true);
        }
        const bool lockedWait =
            kind == ChildCP && WIFEXITED(status) && WEXITSTATUS(status) == 2;
        const bool cleanExit = WIFEXITED(status) && WEXITSTATUS(status) == 0;
        if (lockedWait) {
          logf("app: cp-app reports locked iPhone; waiting for unlock/reconnect");
        } else if (kind == ChildCP) {
          if (cleanExit) {
            /* Unplug ends the session cleanly; if the phone is still here,
             * try again shortly without counting a failure or resetting it. */
            if (!activeKey_.empty() && !expectAccessory_) {
              needRestart_ = true;
              restartKind_ = ChildCP;
              restartAt_ = now + std::chrono::milliseconds(1200);
            }
          } else {
            const bool stable = runtime >= std::chrono::seconds(60);
            if (stable)
              cpFailures_ = 0;
            else
              ++cpFailures_;
            /* Don't mistake a brief USB re-enumeration after a failed
             * cp-app run for a real unplug. */
            cpIgnoreRemovalUntil_ = now + std::chrono::seconds(5);
            if (WIFSIGNALED(status)) {
              /* A crash repeats, and each one risks taking io-usb and the
               * head unit down: one attempt per plug-in. */
              cpBlocked_ = true;
              cpDead_ = true;
              needRestart_ = false;
              logf("app: cp-app crashed (signal %d): leaving iPhone alone until unplug",
                   WTERMSIG(status));
            } else if (WEXITSTATUS(status) == 3 && cpFailures_ >= 4) {
              cpBlocked_ = true;
              cpDead_ = true;
              needRestart_ = false;
              logf("app: cp-app could not use the MFi chip %d times: leaving iPhone alone until unplug",
                   cpFailures_);
            } else if (cpFailures_ >= 6) {
              cpBlocked_ = true;
              needRestart_ = false;
              logf("app: cp-app failed early %d times: leaving iPhone alone until unplug",
                   cpFailures_);
            } else if (!stable) {
              const int waitS = cpRetrySeconds(cpFailures_);
              needRestart_ = true;
              restartKind_ = ChildCP;
              restartAt_ = now + std::chrono::seconds(waitS);
              logf("app: cp-app failed early (%d of 6): retry in %d s",
                   cpFailures_, waitS);
            } else if (!activeKey_.empty() && !expectAccessory_) {
              needRestart_ = true;
              restartKind_ = ChildCP;
              restartAt_ = now + std::chrono::milliseconds(1200);
            }
          }
        } else if (!activeKey_.empty() && !expectAccessory_) {
          needRestart_ = true;
          restartKind_ = kind;
          restartAt_ = now + std::chrono::milliseconds(1200);
        }
      }
    }
  }

  void resetOtherAccessories(const std::string &excludeKey,
                             const std::string &targetKey) {
    libusb_device **list = nullptr;
    ssize_t count = libusb_get_device_list(ctx_, &list);
    if (count <= 0) return;
    for (ssize_t i = 0; i < count; ++i) {
      struct libusb_device_descriptor desc;
      if (libusb_get_device_descriptor(list[i], &desc) != 0) continue;
      if (!isAccessoryAndroid(desc.idVendor, desc.idProduct)) continue;
      std::string key = devKey(libusb_get_bus_number(list[i]),
                               libusb_get_device_address(list[i]),
                               desc.idVendor, desc.idProduct);
      if (key == excludeKey || key == targetKey) continue;
      libusb_device_handle *h = nullptr;
      if (libusb_open(list[i], &h) == 0 && h != nullptr) {
        int r = libusb_reset_device(h);
        vlogf("usb: reset old accessory %s -> %d", key.c_str(), r);
        libusb_close(h);
      }
    }
    libusb_free_device_list(list, 1);
  }

  bool handshakeAoap(libusb_device *dev) {
    if (dev == nullptr) return false;
    libusb_device_handle *h = nullptr;
    if (libusb_open(dev, &h) != 0 || h == nullptr) {
      logf("usb: cannot open phone for AOAP handshake");
      return false;
    }
    bool ok = false;
    unsigned char buf[256];
    memset(buf, 0, sizeof(buf));
    int r = libusb_control_transfer(h, 0xC0, 51, 0, 0, buf, 2, 1000);
    if (r == 2) {
      uint16_t ver = (uint16_t)(buf[0] | (buf[1] << 8));
      if (ver == 1 || ver == 2) {
        static const struct {
          uint16_t index;
          const char *value;
        } strings[] = {
            {0, "Android"},
            {1, "Android Auto"},
            {2, "Android Auto"},
            {3, "2.0.1"},
            {4, "https://f1xstudio.com"},
            {5, "HU-AAAAAA001"},
        };
        bool stringsOk = true;
        for (const auto &s : strings) {
          size_t n = strlen(s.value) + 1;
          r = libusb_control_transfer(h, 0x40, 52, 0, s.index,
                                      (unsigned char *)s.value, (uint16_t)n,
                                      1000);
          if (r < 0) {
            stringsOk = false;
            break;
          }
        }
        if (stringsOk) {
          r = libusb_control_transfer(h, 0x40, 53, 0, 0, nullptr, 0, 1000);
          ok = (r >= 0);
        }
      }
    }
    if (!ok) {
      logf("usb: AOAP control handshake failed (r=%d)", r);
    }
    libusb_close(h);
    return ok;
  }

  bool stopChild() {
    if (child_ <= 0) return false;
    const bool wasCp = childKind_ == ChildCP;
    pid_t pid = child_;
    kill(pid, SIGTERM);
    for (int i = 0; i < 40; ++i) {
      int status = 0;
      pid_t r = waitpid(pid, &status, WNOHANG);
      if (r == pid) {
        child_ = -1;
        childKind_ = ChildNone;
        needRestart_ = false;
        if (wasCp) {
          resumeEntunePeripheral();
          setEntuneIpodInsertEnabled(true);
          cpFailures_ = 0;
          cpBlocked_ = false;
        }
        return true;
      }
      usleep(25000);
    }
    kill(pid, SIGKILL);
    waitpid(pid, nullptr, 0);
    child_ = -1;
    childKind_ = ChildNone;
    needRestart_ = false;
    if (wasCp) {
      resumeEntunePeripheral();
      setEntuneIpodInsertEnabled(true);
      cpFailures_ = 0;
      cpBlocked_ = false;
    }
    return true;
  }

  void launchApp(const std::string &path, const char *appId, ChildKind kind,
                 bool usbOnlyAoap,
                 const std::vector<std::string> &extraEnv = {}) {
    if (child_ > 0) return;
    if (access(path.c_str(), X_OK) != 0) {
      logf("app: %s not found at %s", appId, path.c_str());
      return;
    }
    std::vector<char *> env;
    for (char **e = environ; e != nullptr && *e != nullptr; ++e) {
      env.push_back(*e);
    }
    if (usbOnlyAoap) env.push_back((char *)"OPENENTUNE_USB_ONLY_AOAP=1");
    for (const auto &entry : extraEnv) {
      env.push_back(const_cast<char *>(entry.c_str()));
    }
    env.push_back(nullptr);
    pid_t pid = -1;
    char *argv[] = { (char *)path.c_str(), nullptr };
    int rc = posix_spawn(&pid, path.c_str(), nullptr, nullptr, argv,
                         env.data());
    if (rc != 0) {
      logf("app: posix_spawn %s failed: %d", appId, rc);
      return;
    }
    child_ = pid;
    childKind_ = kind;
    childStartedAt_ = std::chrono::steady_clock::now();
    needRestart_ = false;
    restartKind_ = ChildNone;
    vlogf("app: launched %s pid %d", appId, (int)pid);
  }

  void launchAa() {
    launchApp(aaPath_, "aa-app", ChildAA, true);
  }

  void launchCpPreFrozen() {
    if (!setEntuneIpodInsertEnabled(false)) {
      logf("usb: not launching cp-app: stock iPod insert callback is still active");
      return;
    }
    freezeEntunePeripheral();
    launchCp(true);
  }

  void launchCp(bool preFrozen = false) {
    if (child_ > 0) return;
    if (!preFrozen) {
      /* Non-prefrozen launches come from the selector while stock is still
       * running; clear the callback while /proc/<pid>/as is readable. */
      resumeEntunePeripheral();
      if (!setEntuneIpodInsertEnabled(false)) {
        logf("usb: not launching cp-app: stock iPod insert callback is still active");
        return;
      }
    }
    std::vector<std::string> extraEnv;
    if (preFrozen) {
      releaseEntuneIpodAudioHandlers();
      pid_t pid = findEntunePeripheralPid();
      if (pid > 0) {
        extraEnv.push_back("OPENENTUNE_STOCK_PID=" +
                           std::to_string((int)pid));
        extraEnv.push_back("OPENENTUNE_STOCK_PREFROZEN=1");
        extraEnv.push_back("OPENENTUNE_STOCK_IOAUDIO_RELEASED=1");
      }
    }
    launchApp(cpPath_, "cp-app", ChildCP, false, extraEnv);
    if (child_ <= 0) {
      resumeEntunePeripheral();
      setEntuneIpodInsertEnabled(true);
    }
  }

 public:
  std::function<void()> onTouchDiagExit;

 private:
  libusb_context *ctx_ = nullptr;
  std::string aaPath_;
  std::string cpPath_;
  std::string touchDiagPath_;
  pid_t child_ = -1;
  ChildKind childKind_ = ChildNone;
  pid_t touchDiagPid_ = -1;
  std::chrono::steady_clock::time_point lastPoll_;
  std::chrono::steady_clock::time_point ignoreNormalUntil_;
  std::chrono::steady_clock::time_point lastFailedAt_;
  std::string lastFailedKey_;
  std::chrono::steady_clock::time_point restartAt_;
  std::chrono::steady_clock::time_point childStartedAt_;
  std::chrono::steady_clock::time_point cpIgnoreRemovalUntil_;
  std::chrono::steady_clock::time_point appleAbsentSince_;
  std::chrono::steady_clock::time_point stockWaitDeadline_;
  std::chrono::steady_clock::time_point stockWaitReadyAt_;
  std::string stockWaitKey_;
  unsigned stockWaitBus_ = 0;
  unsigned stockWaitAddr_ = 0;
  bool stockWaitActive_ = false;
  bool needRestart_ = false;
  ChildKind restartKind_ = ChildNone;
  int cpFailures_ = 0;
  bool cpBlocked_ = false;
  bool cpDead_ = false; /* crash or MFi chip failing: not even a manual retry */
  bool appleAbsent_ = false;
  bool expectAccessory_ = false;
  std::string activeKey_;
  std::set<std::string> seen_;
};

class Server {
 public:
  Server() = default;
  ~Server() { shutdown(); }

  bool init() {
    loadParkedMode();
    if (!acua_.startTouch()) {
      logf("touch: failed to start ACUA service");
    }
    if (!acua_.startKeys([this](int bit) { onKeyBit(bit); })) {
      logf("keys: failed to start ACUA key service");
    }
    video_.start(nullptr);
    app_.onTouchDiagExit = [this]() { updateTouchRoute(); };
#ifdef OPENENTUNE_TEST_HOME_HOOK
    if (const char *homeFile = getenv("OPENENTUNE_TEST_HOME_FILE");
        homeFile != nullptr && *homeFile != '\0') {
      startTestHomeHook(std::string(homeFile));
    }
#endif

    if (pipe(wakePipe_) != 0) {
      wakePipe_[0] = wakePipe_[1] = -1;
    } else {
      for (int i = 0; i < 2; ++i) {
        fcntl(wakePipe_[i], F_SETFL, fcntl(wakePipe_[i], F_GETFL, 0) | O_NONBLOCK);
      }
    }

    const char *env = getenv("OPENENTUNE_SOCKET");
    sockPath_ = (env != nullptr && *env != '\0') ? env
                                                  : "/tmp/openentune-platform.sock";
    unlink(sockPath_.c_str());
    listenFd_ = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listenFd_ < 0) {
      logf("ipc: socket failed: errno %d", errno);
      return false;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sockPath_.c_str());
    if (bind(listenFd_, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
      logf("ipc: bind %s failed: errno %d", sockPath_.c_str(), errno);
      return false;
    }
    if (listen(listenFd_, 4) != 0) {
      logf("ipc: listen failed: errno %d", errno);
      return false;
    }
    if (!app_.init()) {
      return false;
    }
    bootMaintStart_ = std::chrono::steady_clock::now();
    logi("platform daemon ready at %s", sockPath_.c_str());
    return true;
  }

  void setPersistentLaunch(bool persistent) { persistentLaunch_ = persistent; }

  std::string readBootMaintLine() {
    FILE *f = fopen("/tmp/openentuned-bootslot.log", "rb");
    char line[512];
    char best[512] = {0};
    if (f == nullptr) return std::string();
    while (fgets(line, sizeof(line), f) != nullptr) {
      size_t n = strlen(line);
      while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
        line[--n] = '\0';
      if (n > 0) snprintf(best, sizeof(best), "%s", line);
    }
    fclose(f);
    return std::string(best);
  }

  void finishBootMaint(int status) {
    std::string line = readBootMaintLine();
    bool okexit = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    if (okexit && line.compare(0, 9, "result=ok") == 0) {
      logi("bootslot: auto-maintenance reset: %s", line.c_str());
    } else if (okexit && line.compare(0, 11, "result=skip") == 0) {
      logi("bootslot: auto-maintenance skipped: %s", line.c_str());
    } else if (!line.empty()) {
      logf("bootslot: auto-maintenance failed: %s", line.c_str());
    } else {
      logf("bootslot: auto-maintenance failed (status 0x%x)", status);
    }
  }

  void startBootMaint() {
    const char *helper = "/fs/sd0/p6/openentune/entune-bootslot";
    char helper_path[256];
    char arg0[256];
    char arg1[] = "auto-maintain";
    if (access(helper, X_OK) != 0) {
      logi("bootslot: auto-maintenance helper missing at %s", helper);
      return;
    }
    snprintf(helper_path, sizeof(helper_path), "%s", helper);
    snprintf(arg0, sizeof(arg0), "%s", helper);
    char *argv[] = {arg0, arg1, nullptr};
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(
        &fa, STDOUT_FILENO, "/tmp/openentuned-bootslot.log",
        O_WRONLY | O_CREAT | O_TRUNC, 0644);
    posix_spawn_file_actions_addopen(
        &fa, STDERR_FILENO, "/tmp/openentuned-bootslot.log",
        O_WRONLY | O_CREAT | O_APPEND, 0644);
    posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null",
                                     O_RDONLY, 0);
    pid_t pid = -1;
    int rc = posix_spawn(&pid, helper_path, &fa, nullptr, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    if (rc != 0 || pid <= 0) {
      logf("bootslot: auto-maintenance spawn failed: %d", rc);
      return;
    }
    bootMaintPid_ = pid;
    logi("bootslot: auto-maintenance started");
  }

  void pollBootMaint() {
    if (!persistentLaunch_) return;
    if (!bootMaintStarted_) {
      if (selector_.isVisible() || selector_.isBusy()) return;
      if (std::chrono::steady_clock::now() - bootMaintStart_ <
          std::chrono::seconds(180))
        return;
      bootMaintStarted_ = true;
      startBootMaint();
      return;
    }
    if (bootMaintPid_ > 0) {
      int status = 0;
      pid_t r = waitpid(bootMaintPid_, &status, WNOHANG);
      if (r == bootMaintPid_) {
        finishBootMaint(status);
        bootMaintPid_ = -1;
      }
    }
  }

  void reapBootMaintBlocking() {
    if (bootMaintPid_ <= 0) return;
    int status = 0;
    pid_t r;
    do {
      r = waitpid(bootMaintPid_, &status, 0);
    } while (r < 0 && errno == EINTR);
    if (r == bootMaintPid_) {
      finishBootMaint(status);
      bootMaintPid_ = -1;
    }
  }

  void run() {
    auto nextAppPoll = std::chrono::steady_clock::now();
    while (g_running.load()) {
      processActions();
      pollBootMaint();
      if (selector_.isVisible()) selector_.tick();
      if (std::chrono::steady_clock::now() >= nextAppPoll) {
        app_.poll();
        if (touchDiagActive_ != app_.touchDiagRunning()) {
          touchDiagActive_ = app_.touchDiagRunning();
          updateTouchRoute();
        }
        nextAppPoll = std::chrono::steady_clock::now() +
                      std::chrono::milliseconds(app_.wantsFastPoll() ? 25 : 100);
      }

      fd_set rfds;
      FD_ZERO(&rfds);
      FD_SET(listenFd_, &rfds);
      if (wakePipe_[0] >= 0) FD_SET(wakePipe_[0], &rfds);
      int maxFd = std::max(listenFd_, wakePipe_[0]);
      struct timeval tv;
      tv.tv_sec = 0;
      tv.tv_usec = 20000;
      int sel = select(maxFd + 1, &rfds, nullptr, nullptr, &tv);
      if (sel < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (wakePipe_[0] >= 0 && FD_ISSET(wakePipe_[0], &rfds)) {
        char buf[64];
        while (read(wakePipe_[0], buf, sizeof(buf)) > 0) {
        }
        processActions();
      }
      if (FD_ISSET(listenFd_, &rfds)) {
        int cfd = accept(listenFd_, nullptr, nullptr);
        if (cfd >= 0) {
          acceptClient(cfd);
        }
      }
    }
  }

  void shutdown() {
    if (shuttingDown_) return;
    shuttingDown_ = true;
    reapBootMaintBlocking();
    if (listenFd_ >= 0) {
      close(listenFd_);
      listenFd_ = -1;
      unlink(sockPath_.c_str());
    }
    {
      std::lock_guard<std::mutex> lock(stateMutex_);
      if (activeConn_) {
        activeConn_->send(MsgServerShutdown, 0, nullptr, 0);
        auto old = activeConn_;
        activeConn_.reset();
        if (old) old->shutdown();
      }
      selectorOpen_ = false;
      appTouchAttached_ = false;
    }
    selector_.hide();
    updateTouchRoute();
    video_.stop();
    {
      std::lock_guard<std::mutex> lock(audioMutex_);
      audioMedia_.reset();
      audioGuidance_.reset();
    }
    {
      std::lock_guard<std::mutex> lock(micMutex_);
      mic_.stop();
    }
    app_.stop();
    acua_.stop();
    if (wakePipe_[0] >= 0) close(wakePipe_[0]);
    if (wakePipe_[1] >= 0) close(wakePipe_[1]);
    wakePipe_[0] = wakePipe_[1] = -1;
  }

 private:
  void acceptClient(int fd) {
    auto conn = std::make_shared<Connection>(fd);
    conn->onMessage = [this](std::shared_ptr<Connection> c, uint16_t type,
                             uint32_t seq, const uint8_t *data,
                             uint32_t len) {
      onMessage(c, type, seq, data, len);
    };
    conn->onClosed = [this](std::shared_ptr<Connection> c) {
      onConnectionClosed(c);
    };
    conn->start();
  }

  bool isActive(const std::shared_ptr<Connection> &conn) {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return activeConn_ == conn;
  }

  void sendToActive(uint16_t type, uint32_t seq, const void *data,
                    size_t len) {
    std::shared_ptr<Connection> conn;
    {
      std::lock_guard<std::mutex> lock(stateMutex_);
      conn = activeConn_;
    }
    if (conn) conn->send(type, seq, data, len);
  }

  void resetPlatformForClient() {
    video_.reset();
    {
      std::lock_guard<std::mutex> lock(audioMutex_);
      audioMedia_.reset();
      audioGuidance_.reset();
    }
    {
      std::lock_guard<std::mutex> lock(micMutex_);
      mic_.stop();
    }
  }

  void onMessage(std::shared_ptr<Connection> conn, uint16_t type,
                 uint32_t seq, const uint8_t *data, uint32_t len) {
    switch (type) {
      case MsgHello: {
        Hello hello;
        if (!payloadAs(data, len, hello)) return;
        hello.app[sizeof(hello.app) - 1] = '\0';
        std::shared_ptr<Connection> old;
        {
          std::lock_guard<std::mutex> lock(stateMutex_);
          if (activeConn_ != conn) {
            old = activeConn_;
            activeConn_ = conn;
            conn->appId = hello.app;
            appTouchAttached_ = false;
            projecting_ = false;
          }
        }
        if (old) {
          vlogf("app: preempting previous app connection");
          old->shutdown();
        }
        if (old) {
          resetPlatformForClient();
        }
        vlogf("app: client connected: %s (pid %u)", hello.app, hello.pid);
        ParkedMode parked;
        {
          std::lock_guard<std::mutex> lock(stateMutex_);
          parked.enabled = parkedMode_ ? 1u : 0u;
        }
        /* Send before HelloAck so PlatformClient::connect() cannot return
         * before the app has the persisted setting. */
        conn->send(MsgParkedMode, 0, &parked, sizeof(parked));
        conn->send(MsgHelloAck, seq, nullptr, 0);
        updateTouchRoute();
        break;
      }
      case MsgProjectionState: {
        ProjectionState st;
        if (!payloadAs(data, len, st)) return;
        bool was;
        {
          std::lock_guard<std::mutex> lock(stateMutex_);
          if (activeConn_ != conn) return;
          was = projecting_;
          projecting_ = st.active != 0;
        }
        if (was != projecting_) {
          vlogf("session: projection %s",
               projecting_ ? "active" : "suspended");
        }
        break;
      }
      case MsgTouchAttach: {
        {
          std::lock_guard<std::mutex> lock(stateMutex_);
          if (activeConn_ != conn) return;
          appTouchAttached_ = true;
        }
        updateTouchRoute();
        if (seq != 0) {
          TouchAck ack{seq};
          conn->send(MsgTouchAck, seq, &ack, sizeof(ack));
        }
        break;
      }
      case MsgTouchDetach: {
        {
          std::lock_guard<std::mutex> lock(stateMutex_);
          if (activeConn_ != conn) return;
          appTouchAttached_ = false;
        }
        updateTouchRoute();
        TouchAck ack{seq};
        conn->send(MsgTouchAck, seq, &ack, sizeof(ack));
        break;
      }
      case MsgVideoPacket: {
        if (!isActive(conn)) return;
        VideoPacket pkt;
        if (!payloadAs(data, len, pkt)) return;
        const uint8_t *payload = data + sizeof(pkt);
        size_t payloadLen = len - sizeof(pkt);
        video_.submitPacket(pkt.id, pkt.kind, payload, payloadLen,
                            [conn](uint32_t id) {
                              VideoDone done{id};
                              conn->send(MsgVideoDone, 0, &done, sizeof(done));
                            });
        break;
      }
      case MsgVideoCtrl: {
        if (!isActive(conn)) return;
        VideoCtrl ctrl;
        if (!payloadAs(data, len, ctrl)) return;
        const char *why = "client control";
        video_.control(ctrl.kind, why);
        VideoDone done{seq};
        conn->send(MsgVideoCtrlDone, seq, &done, sizeof(done));
        break;
      }
      case MsgAudioData: {
        if (!isActive(conn)) return;
        AudioData hdr;
        if (!payloadAs(data, len, hdr)) return;
        const uint8_t *pcm = data + sizeof(hdr);
        size_t pcmLen = len - sizeof(hdr);
        std::lock_guard<std::mutex> lock(audioMutex_);
        std::unique_ptr<AudioOutput> *slot =
            hdr.stream == AudioStreamGuidance ? &audioGuidance_
                                              : &audioMedia_;
        if (!*slot) {
          const char *tag =
              hdr.stream == AudioStreamGuidance ? "guidance" : "audio";
          *slot = std::make_unique<AudioOutput>(
              tag, AudioFormat{(int)hdr.rate, (int)hdr.channels});
        }
        (*slot)->configure((int)hdr.rate, (int)hdr.channels);
        (*slot)->enqueue(pcm, pcmLen);
        break;
      }
      case MsgAudioReset: {
        if (!isActive(conn)) return;
        AudioReset hdr;
        if (!payloadAs(data, len, hdr)) return;
        std::unique_ptr<AudioOutput> old;
        {
          std::lock_guard<std::mutex> lock(audioMutex_);
          old = std::move(hdr.stream == AudioStreamGuidance ? audioGuidance_
                                                            : audioMedia_);
        }
        /* Closing waits until the device has played what it holds.  This thread
         * also delivers the other stream, whose buffer lasts about 0.1 s: music
         * skipped at the end of every navigation prompt. */
        if (old) {
          std::thread([out = std::move(old)]() mutable { out.reset(); })
              .detach();
        }
        break;
      }
      case MsgMicOpen: {
        if (!isActive(conn)) return;
        int status = 1;
        std::weak_ptr<Connection> weak = conn;
        {
          std::lock_guard<std::mutex> lock(micMutex_);
          mic_.start(
              [weak](const uint8_t *pcm, size_t bytes) {
                auto c = weak.lock();
                if (c) {
                  c->send(MsgMicData, 0, pcm, bytes);
                }
              },
              &status);
        }
        MicOpenResponse resp{status};
        conn->send(MsgMicOpenResponse, seq, &resp, sizeof(resp));
        break;
      }
      case MsgMicClose: {
        if (!isActive(conn)) return;
        std::lock_guard<std::mutex> lock(micMutex_);
        mic_.stop();
        break;
      }
      default:
        break;
    }
  }

  void onConnectionClosed(std::shared_ptr<Connection> conn) {
    bool wasActive = false;
    {
      std::lock_guard<std::mutex> lock(stateMutex_);
      if (activeConn_ == conn) {
        activeConn_.reset();
        appTouchAttached_ = false;
        projecting_ = false;
        wasActive = true;
      }
    }
    if (wasActive) {
      vlogf("app: client disconnected");
      resetPlatformForClient();
      updateTouchRoute();
    }
  }

  void updateTouchRoute() {
    std::lock_guard<std::mutex> routeLock(routeMutex_);
    bool desired = false;
    {
      std::lock_guard<std::mutex> lock(stateMutex_);
      desired = selectorOpen_ || appTouchAttached_;
    }
    if (touchDiagActive_ || app_.touchDiagRunning()) {
      desired = false;
    }
    if (desired == touchAttached_) return;
    if (desired) {
      acua_.attachTouch([this](int x, int y, int action) {
        handleTouch(x, y, action);
      });
      touchAttached_ = true;
      vlogf("touch: listener attached (%s)",
           selectorOpen_ ? "selector" : "projection");
    } else {
      acua_.detachTouch();
      touchAttached_ = false;
      vlogf("touch: listener detached; native touch restored");
    }
  }

  void handleTouch(int x, int y, int action) {
    bool selectorOpen;
    std::shared_ptr<Connection> conn;
    {
      std::lock_guard<std::mutex> lock(stateMutex_);
      selectorOpen = selectorOpen_;
      conn = activeConn_;
    }
    if (selectorOpen) {
      int row = selector_.handleTouch(x, y, action);
      if (row >= 0) {
        if (row == 0) {
          queueAction(ActionSelectAA);
        } else if (row == 1) {
          queueAction(ActionSelectCarplay);
        } else if (row == 2) {
          queueAction(ActionSelectTouchDiag);
        } else if (row == 3) {
          queueAction(ActionToggleParkedMode);
        } else if (row == 5) {
          queueAction(ActionReboot);
        }
      }
      return;
    }
    if (conn) {
      TouchEvent ev{x, y, action};
      conn->send(MsgTouchEvent, 0, &ev, sizeof(ev));
    }
  }

  void onKeyBit(int bit) {
    auto now = std::chrono::steady_clock::now();
    if (bit == 35) { /* HOME */
      bool doublePress = false;
      {
        std::lock_guard<std::mutex> lock(keyMutex_);
        if (haveHome_ && now - lastHome_ <= std::chrono::milliseconds(500)) {
          doublePress = true;
          haveHome_ = false;
        } else {
          haveHome_ = true;
          lastHome_ = now;
        }
      }
      if (app_.touchDiagRunning()) {
        if (doublePress) {
          vlogf("keys: HOME double press -> stopping touch_diag");
          app_.killTouchDiag();
        } else {
          vlogf("keys: HOME press ignored (touch_diag active)");
        }
        return;
      }
      /* HOME dismisses the menu, then continues its normal native/projected
       * focus behavior.  Do not dismiss while a boot-slot operation runs. */
      if (isSelectorOpen() && selector_.isBusy()) return;
      closeSelectorIfOpen();
      if (doublePress) {
        vlogf("keys: HOME double press -> requesting projected focus");
        sendToActive(MsgFocusProjected, 0, nullptr, 0);
      } else {
        bool haveApp = false;
        {
          std::lock_guard<std::mutex> lock(stateMutex_);
          haveApp = activeConn_ != nullptr;
        }
        if (haveApp) {
          vlogf("keys: HOME press -> requesting native focus");
          sendToActive(MsgFocusNative, 0, nullptr, 0);
        } else {
          vlogf("keys: HOME press ignored (no active app)");
        }
      }
      return;
    }
    if (bit == 36) { /* APPS */
      if (isSelectorOpen()) {
        /* Single or double APPS dismisses the menu; consume the double-press
         * state so the second press cannot immediately reopen it. */
        {
          std::lock_guard<std::mutex> lock(keyMutex_);
          haveApps_ = false;
        }
        closeSelectorIfOpen();
        return;
      }
      bool doublePress = false;
      {
        std::lock_guard<std::mutex> lock(keyMutex_);
        if (haveApps_ && now - lastApps_ <= std::chrono::milliseconds(500)) {
          doublePress = true;
          haveApps_ = false;
        } else {
          haveApps_ = true;
          lastApps_ = now;
        }
      }
      if (doublePress) {
        if (app_.touchDiagRunning()) {
          app_.killTouchDiag();
        } else {
          toggleSelector();
        }
      }
      return;
    }
  }

#ifdef OPENENTUNE_TEST_HOME_HOOK
  /* Diagnostic-only synthetic HOME source for focus/latency testing.
   * Compiled in only when OPENENTUNE_TEST_HOOKS=1 is passed to
   * scripts/build-platform.sh, and still inert unless
   * OPENENTUNE_TEST_HOME_FILE names a readable file at daemon start.
   * Each distinct non-empty line written to that file triggers one HOME;
   * a line beginning with "double" triggers the two-press sequence. */
  void startTestHomeHook(const std::string &path) {
    std::thread([this, path]() {
      char last[64] = {0};
      while (g_running.load()) {
        char buf[64] = {0};
        FILE *f = fopen(path.c_str(), "r");
        if (f != nullptr) {
          if (fgets(buf, sizeof(buf), f) == nullptr) buf[0] = '\0';
          fclose(f);
        }
        for (char *p = buf; *p != '\0'; ++p) {
          if (*p == '\r' || *p == '\n') {
            *p = '\0';
            break;
          }
        }
        if (buf[0] != '\0' && strcmp(buf, last) != 0) {
          strncpy(last, buf, sizeof(last) - 1);
          last[sizeof(last) - 1] = '\0';
          vlogf("test: synthetic HOME '%s'", buf);
          onKeyBit(35);
          if (strncmp(buf, "double", 6) == 0) {
            usleep(100000);
            onKeyBit(35);
          }
        }
        usleep(2000);
      }
    }).detach();
  }
#endif

  bool isSelectorOpen() {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return selectorOpen_;
  }

  bool closeSelectorIfOpen() {
    bool wasOpen = false;
    {
      std::lock_guard<std::mutex> lock(stateMutex_);
      if (selectorOpen_ && selector_.isBusy()) return false;
      wasOpen = selectorOpen_;
      selectorOpen_ = false;
    }
    if (wasOpen) {
      selector_.hide();
      updateTouchRoute();
    }
    return wasOpen;
  }

  std::string selectorStatus() {
    std::lock_guard<std::mutex> lock(stateMutex_);
    if (activeConn_ && !activeConn_->appId.empty()) {
      return "ACTIVE: " + activeConn_->appId;
    }
    return "NO ACTIVE APPS";
  }

  void toggleSelector() {
    bool open = false;
    bool parked = false;
    {
      std::lock_guard<std::mutex> lock(stateMutex_);
      if (selectorOpen_ && selector_.isBusy()) return;
      open = !selectorOpen_;
      selectorOpen_ = open;
      parked = parkedMode_;
    }
    if (open) {
      selector_.show(selectorStatus(), parked);
    } else {
      selector_.hide();
    }
    updateTouchRoute();
  }

  void queueAction(int action) {
    if (action < 0) return;
    {
      std::lock_guard<std::mutex> lock(actionMutex_);
      actions_.push_back(action);
    }
    if (wakePipe_[1] >= 0) {
      char c = 'x';
      ssize_t unused = write(wakePipe_[1], &c, 1);
      (void)unused;
    }
  }

  void processActions() {
    std::deque<int> local;
    {
      std::lock_guard<std::mutex> lock(actionMutex_);
      local.swap(actions_);
    }
    for (int action : local) {
      if (action == ActionSelectAA) {
        bool wasOpen = closeSelectorIfOpen();
        (void)wasOpen;
        if (app_.childIsAa() || !app_.childIsCp()) {
          sendToActive(MsgFocusProjected, 0, nullptr, 0);
          vlogf("selector: selected Android Auto");
        } else if (app_.selectAndroidAuto()) {
          vlogf("selector: selected Android Auto");
        } else {
          logf("selector: aa-app not available");
        }
      } else if (action == ActionSelectCarplay) {
        bool wasOpen = closeSelectorIfOpen();
        (void)wasOpen;
        if (app_.childIsCp()) {
          sendToActive(MsgFocusProjected, 0, nullptr, 0);
        } else if (app_.selectCarPlay()) {
          vlogf("selector: selected CarPlay");
        } else {
          logf("selector: cp-app not available");
        }
      } else if (action == ActionSelectTouchDiag) {
        bool wasOpen = closeSelectorIfOpen();
        (void)wasOpen;
        if (app_.launchTouchDiag()) {
          touchDiagActive_ = true;
          updateTouchRoute();
        }
      } else if (action == ActionToggleParkedMode) {
        bool enabled = false;
        {
          std::lock_guard<std::mutex> lock(stateMutex_);
          parkedMode_ = !parkedMode_;
          enabled = parkedMode_;
        }
        saveParkedMode(enabled);
        ParkedMode msg;
        msg.enabled = enabled ? 1u : 0u;
        sendToActive(MsgParkedMode, 0, &msg, sizeof(msg));
        vlogf("selector: parked mode %s", enabled ? "on" : "off");
        if (isSelectorOpen()) {
          selector_.show(selectorStatus(), enabled);
        }
      } else if (action == ActionReboot) {
        vlogf("selector: reboot requested");
        closeSelectorIfOpen();
        g_rebootRequested.store(true);
        g_running.store(false);
      }
    }
  }

  enum { ActionNone = -1, ActionSelectAA = 0, ActionSelectCarplay = 1,
         ActionSelectTouchDiag = 2, ActionToggleParkedMode = 3,
         ActionReboot = 4 };

  std::string settingsPath() const {
    const char *env = getenv("OPENENTUNE_CONFIG");
    if (env != nullptr && *env != '\0') return env;
    return "/fs/sd0/p6/openentune/openentune.conf";
  }

  void loadParkedMode() {
    bool enabled = false;
    const std::string path = settingsPath();
    FILE *f = fopen(path.c_str(), "rb");
    if (f != nullptr) {
      char line[128];
      while (fgets(line, sizeof(line), f) != nullptr) {
        int value = 0;
        if (sscanf(line, "parked_mode=%d", &value) == 1) {
          enabled = value != 0;
        }
      }
      fclose(f);
    }
    {
      std::lock_guard<std::mutex> lock(stateMutex_);
      parkedMode_ = enabled;
    }
    vlogf("settings: parked mode %s (%s)", enabled ? "on" : "off", path.c_str());
  }

  void saveParkedMode(bool enabled) {
    const std::string path = settingsPath();
    FILE *f = fopen(path.c_str(), "wb");
    if (f == nullptr) {
      logf("settings: cannot write %s: errno %d", path.c_str(), errno);
      return;
    }
    bool ok = fprintf(f, "parked_mode=%d\n", enabled ? 1 : 0) > 0;
    ok = (fflush(f) == 0) && ok;
    if (fclose(f) != 0) ok = false;
    vlogf("settings: %s parked_mode=%d", ok ? "saved" : "write failed",
         enabled ? 1 : 0);
  }

  AcuaInputService acua_;
  VideoService video_;
  SelectorOverlay selector_;
  MicCaptureService mic_;
  AppHost app_;
  int listenFd_ = -1;
  int wakePipe_[2] = {-1, -1};
  std::string sockPath_;
  bool shuttingDown_ = false;
  bool persistentLaunch_ = false;
  std::chrono::steady_clock::time_point bootMaintStart_;
  bool bootMaintStarted_ = false;
  pid_t bootMaintPid_ = -1;

  std::mutex stateMutex_;
  std::shared_ptr<Connection> activeConn_;
  bool appTouchAttached_ = false;
  bool selectorOpen_ = false;
  bool parkedMode_ = false;
  bool projecting_ = false;
  bool touchAttached_ = false;
  bool touchDiagActive_ = false;
  std::mutex routeMutex_;

  std::mutex keyMutex_;
  bool haveHome_ = false;
  std::chrono::steady_clock::time_point lastHome_;
  bool haveApps_ = false;
  std::chrono::steady_clock::time_point lastApps_;

  std::mutex actionMutex_;
  std::deque<int> actions_;

  std::mutex audioMutex_;
  std::unique_ptr<AudioOutput> audioMedia_;
  std::unique_ptr<AudioOutput> audioGuidance_;

  std::mutex micMutex_;
};

Server *g_server = nullptr;

}  // namespace

int main(int argc, char **argv) {
  openentune_log_init(0);
  signal(SIGINT, onSignal);
  signal(SIGTERM, onSignal);
  signal(SIGPIPE, SIG_IGN);

  Server server;
  {
    const char prefix[] = "/fs/sd0/p6/openentune/";
    const char *self = (argc > 0 && argv[0] != nullptr) ? argv[0] : "";
    server.setPersistentLaunch(strncmp(self, prefix, strlen(prefix)) == 0);
  }
  g_server = &server;
  if (!server.init()) {
    logf("platform daemon initialization failed");
    server.shutdown();
    return 1;
  }
  findEntunePeripheralPid();
  if (getenv("AA_PROFILE") != nullptr) CpuTop::start();
  LogMirror::start();
  server.run();
  logi("platform daemon shutting down");
  server.shutdown();
  logi("platform daemon stopped");
  if (g_rebootRequested.load()) {
    logi("rebooting via /proc/boot/shutdown");
    sync();
    execl("/proc/boot/shutdown", "shutdown", (char *)nullptr);
    execlp("shutdown", "shutdown", (char *)nullptr);
    logf("reboot exec failed: %s", strerror(errno));
  }
  return 0;
}
