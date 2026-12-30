#include "acua_input.h"

#include <dirent.h>
#include <dlfcn.h>
#include <setjmp.h>
#include <signal.h>
#include <ucontext.h>
#include <unistd.h>
#include <fcntl.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <condition_variable>
#include <mutex>

#include "platform_log.h"

extern "C" {
#include "acua_gotfix.h"
}

namespace openentune {

using TouchCallback = std::function<void(int x, int y, int action)>;

std::mutex g_acuaBootstrapMutex;

namespace {

constexpr int kDisplayWidth = 800;
constexpr int kDisplayHeight = 480;
constexpr unsigned kAcuaCmdTouch = 0x80000040u;
constexpr unsigned kAcuaCmdKey = 0x80000041u;
constexpr unsigned short kAcuaMsgTouch = 0x210;
constexpr unsigned short kAcuaRcvSize = 0x410;
constexpr unsigned short kAcuaPno = 0x7f03;
/* DA01 target values; see docs/da01-notes.md. DA11 reference had
 * 0x14a7a4/0x14a7a8/0x6a584u. */
constexpr unsigned kAcuaRegCount = 0x14560cu;
constexpr unsigned kAcuaRegBase = 0x145610u;
constexpr int kAcuaRegStride = 0x18;
constexpr int kAcuaRegMax = 30;
constexpr unsigned kAcuaOffGetPno = 0x68608u;
constexpr const char *kAcuaSnapPath = "/tmp/touch_regs.bak";

struct AcuaRegEntry {
  unsigned group;
  unsigned short pno;
  unsigned short interval;
  unsigned short hres;
  unsigned short vres;
  unsigned char flag;
  unsigned char op;
  unsigned char dispatch;
  unsigned char removed;
};

sigjmp_buf g_acuaJmp;
unsigned g_acuaGotfixBase = 0;
std::mutex g_vehiclePidMutex;
int g_vehiclePid = 0;
volatile sig_atomic_t g_acuaGuard = 0;
volatile sig_atomic_t g_acuaGuardThread = 0;
volatile sig_atomic_t g_acuaFaulted = 0;

/* Separate fault guard for the persistent physical-key listener thread. */
sigjmp_buf g_keyAcuaJmp;
volatile sig_atomic_t g_keyAcuaGuard = 0;
volatile sig_atomic_t g_keyAcuaGuardThread = 0;

void acuaWakeHandler(int) {}

void acuaFaultHandler(int sig, siginfo_t *, void *) {
  const int self = (int)pthread_self();

  if (g_keyAcuaGuard && self == (int)g_keyAcuaGuardThread) {
    g_keyAcuaGuard = 0;
    siglongjmp(g_keyAcuaJmp, 1);
  }
  if (!g_acuaGuard || self != (int)g_acuaGuardThread) {
    struct sigaction dfl;
    memset(&dfl, 0, sizeof(dfl));
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    sigaction(sig, &dfl, nullptr);
    raise(sig);
    return;
  }
  g_acuaFaulted = 1;
  siglongjmp(g_acuaJmp, 1);
}

/* vehicle.exe listener-table helpers shared by the touch and key threads.
 * The table lives in vehicle.exe's address space; /proc/<pid>/as gives us
 * read-only access without touching its ACUA transport. */
int acuaAsOpen(int pid) {
  char path[64];
  snprintf(path, sizeof(path), "/proc/%d/as", pid);
  return open(path, O_RDONLY);
}

bool acuaAsRead(int fd, unsigned addr, void *buf, int len) {
  unsigned char *p = static_cast<unsigned char *>(buf);
  int got = 0;
  if (lseek(fd, (off_t)addr, SEEK_SET) == (off_t)-1) {
    return false;
  }
  while (got < len) {
    int n = (int)read(fd, p + got, (size_t)(len - got));
    if (n <= 0) {
      return false;
    }
    got += n;
  }
  return true;
}

int acuaReadRegs(int pid, AcuaRegEntry *out, int max) {
  unsigned char b[kAcuaRegMax * kAcuaRegStride];
  unsigned char c[4];
  unsigned cnt;
  int fd, i, n;

  fd = acuaAsOpen(pid);
  if (fd < 0) {
    return -1;
  }
  if (!acuaAsRead(fd, kAcuaRegCount, c, 4)) {
    close(fd);
    return -1;
  }
  memcpy(&cnt, c, 4);
  if (cnt > (unsigned)kAcuaRegMax) {
    cnt = (unsigned)kAcuaRegMax;
  }
  if (cnt > (unsigned)max) {
    cnt = (unsigned)max;
  }
  n = (int)cnt * kAcuaRegStride;
  if (n && !acuaAsRead(fd, kAcuaRegBase, b, n)) {
    close(fd);
    return -1;
  }
  close(fd);

  for (i = 0; i < (int)cnt; ++i) {
    const unsigned char *p = b + i * kAcuaRegStride;
    memcpy(&out[i].group, p, 4);
    memcpy(&out[i].pno, p + 4, 2);
    out[i].flag = p[6];
    out[i].op = p[7];
    memcpy(&out[i].interval, p + 8, 2);
    memcpy(&out[i].hres, p + 10, 2);
    memcpy(&out[i].vres, p + 12, 2);
    out[i].dispatch = p[0x10];
    out[i].removed = 0;
  }
  return (int)cnt;
}

bool acuaPidLooksLikeVehicle(int pid) {
  int fd = acuaAsOpen(pid);
  if (fd < 0) {
    return false;
  }
  unsigned char c[4];
  unsigned char b[8];
  bool ok = false;
  if (acuaAsRead(fd, kAcuaRegCount, c, 4)) {
    unsigned cnt;
    memcpy(&cnt, c, 4);
    if (cnt > 0 && cnt <= (unsigned)kAcuaRegMax &&
        acuaAsRead(fd, kAcuaRegBase, b, 8)) {
      unsigned group;
      unsigned short pno;
      memcpy(&group, b, 4);
      memcpy(&pno, b + 4, 2);
      ok = (group == kAcuaCmdTouch || group == kAcuaCmdKey ||
            group == 0x80000042u) &&
           pno != 0;
    }
  }
  close(fd);
  return ok;
}

bool acuaRegsLookLikeVehicle(int pid) {
  AcuaRegEntry e[kAcuaRegMax];
  int n = acuaReadRegs(pid, e, kAcuaRegMax);
  if (n <= 0) {
    return false;
  }
  if (e[0].group != kAcuaCmdTouch && e[0].group != kAcuaCmdKey &&
      e[0].group != 0x80000042u) {
    return false;
  }
  return e[0].pno != 0;
}

int acuaFindVehiclePid() {
  std::lock_guard<std::mutex> lock(g_vehiclePidMutex);
  int pid = 0;

  /* vehicle.exe never restarts on this head unit, so after the first lookup
   * the PID can be reused.  Validate it cheaply in case the process went
   * away, then rescan /proc directly.  Spawning "pidin ar" via popen blocked
   * the touch/key listener threads for tens of milliseconds on every
   * projection re-entry. */
  if (g_vehiclePid > 0) {
    if (acuaRegsLookLikeVehicle(g_vehiclePid)) {
      return g_vehiclePid;
    }
    g_vehiclePid = 0;
  }

  DIR *d = opendir("/proc");
  if (d) {
    struct dirent *de;
    while ((de = readdir(d)) != nullptr) {
      int p = atoi(de->d_name);
      if (p <= 0) {
        continue;
      }
      if (acuaPidLooksLikeVehicle(p)) {
        pid = p;
        break;
      }
    }
    closedir(d);
  }
  if (pid <= 0) {
    FILE *f = popen("pidin ar 2>/dev/null", "r");
    if (f) {
      char line[256];
      while (fgets(line, sizeof(line), f)) {
        if (strstr(line, "vehicle.exe")) {
          pid = atoi(line);
          break;
        }
      }
      pclose(f);
    }
  }
  if (pid > 0) {
    g_vehiclePid = pid;
  }
  return pid;
}

bool acuaKeyEntryPresent(int pid, unsigned short pno) {
  AcuaRegEntry e[kAcuaRegMax];
  int n = acuaReadRegs(pid, e, kAcuaRegMax);
  for (int i = 0; i < n; ++i) {
    if (e[i].group == kAcuaCmdKey && e[i].pno == pno) {
      return true;
    }
  }
  return false;
}

}  // namespace

class AcuaTouchSource
    : public std::enable_shared_from_this<AcuaTouchSource> {
 public:
  typedef int (*fn_setup)(void);
  typedef unsigned short (*fn_getpno)(void);
  typedef int (*fn_setinfo)(unsigned short, unsigned, unsigned, unsigned);
  typedef int (*fn_reg)(unsigned short, unsigned, unsigned short,
                        unsigned short);
  typedef void (*fn_unreg)(unsigned short);
  typedef int (*fn_delivery)(unsigned short, unsigned, unsigned char,
                             unsigned char, unsigned short, unsigned short,
                             unsigned short);
  typedef int (*fn_delivery_local)(unsigned short, unsigned, unsigned char,
                                   unsigned char);
  typedef int (*fn_rcv)(unsigned short, unsigned short, void *, int);
  typedef int (*fn_regnode)(unsigned, int, int);

  AcuaTouchSource() = default;

  ~AcuaTouchSource() { stop(); }

  /*
   * The ACUA listener thread is persistent for the process lifetime.
   * Attach/detach bracket each Android Auto session: detach unregisters our
   * pno and restores vehicle.exe's native touch listeners, then the same
   * thread (same ACUA pno, same libacua bootstrap) waits for the next phone.
   * This avoids re-running _sys_SetupMM21API/_sys_SetThreadInfo and keeps
   * native touch alive whenever no phone is projecting.
   */
  bool start() {
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (started_) {
        return true;
      }
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = acuaFaultHandler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);

    struct sigaction wake;
    memset(&wake, 0, sizeof(wake));
    wake.sa_handler = acuaWakeHandler;
    wake.sa_flags = 0;  /* no SA_RESTART: must interrupt _sys_RcvMsg */
    sigemptyset(&wake.sa_mask);
    sigaction(SIGUSR1, &wake, nullptr);

    g_acuaFaulted = 0;
    quit_.store(false);
    detach_.store(false);
    done_.store(false);
    int rc = pthread_create(&thread_, nullptr, &AcuaTouchSource::threadMain,
                            this);
    if (rc != 0) {
      logf("touch: pthread_create failed: %d", rc);
      thread_ = 0;
      return false;
    }
    std::lock_guard<std::mutex> lock(mu_);
    started_ = true;
    return true;
  }

  /* Hand a new session's touch callback to the listener thread. */
  void attach(TouchCallback callback) {
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (!started_ || failed_) {
        logf("touch: ACUA service unavailable; input not attached");
        return;
      }
      callback_ = std::move(callback);
      detach_.store(false);
      wantAttach_ = true;
    }
    vlogf("touch: arming ACUA listener");
    cv_.notify_all();
  }

  /*
   * Stop listening, unregister 0x7f03 and restore the native listeners
   * before returning.  The ACUA thread stays alive for the next session.
   */
  void detach() {
    if (!started_) {
      return;
    }
    std::unique_lock<std::mutex> lock(mu_);
    wantAttach_ = false;
    detach_.store(true);
    cv_.notify_all();
    while (busy_) {
      lock.unlock();
      pthread_kill(thread_, SIGUSR1);
      usleep(5000);
      lock.lock();
      if (busy_) {
        cv_.wait_for(lock, std::chrono::milliseconds(20));
      }
    }
    callback_ = nullptr;
    detach_.store(false);
  }

  void stop() {
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (!started_) {
        return;
      }
      quit_.store(true);
      wantAttach_ = false;
      detach_.store(true);
    }
    cv_.notify_all();
    for (int i = 0; i < 1000 && !done_.load(); ++i) {
      pthread_kill(thread_, SIGUSR1);
      usleep(5000);
    }
    pthread_join(thread_, nullptr);
    thread_ = 0;
    started_ = false;
    logi("touch: ACUA listener stopped");
  }

 private:
  static void *threadMain(void *arg) {
    AcuaTouchSource *self = static_cast<AcuaTouchSource *>(arg);
    self->threadLoop();
    self->done_.store(true);
    return nullptr;
  }

  template <typename Fn>
  bool guarded(const char *what, Fn fn) {
    g_acuaGuardThread = (sig_atomic_t)pthread_self();
    g_acuaGuard = 1;
    if (sigsetjmp(g_acuaJmp, 1) != 0) {
      g_acuaGuard = 0;
      g_acuaFaulted = 1;
      logf("touch: fault in libacua during %s", what);
      return false;
    }
    fn();
    g_acuaGuard = 0;
    return true;
  }

  void threadLoop() {
    vlogf("touch: starting ACUA listener service");

    bool ok = guarded("bootstrap", [this]() { bootstrap(); });
    if (!ok || !ready_) {
      {
        std::lock_guard<std::mutex> lock(mu_);
        failed_ = true;
      }
      logf("touch: ACUA service unavailable; native touch left alone");
      cv_.notify_all();
      return;
    }
    drainStale();
    if (g_acuaFaulted) {
      std::lock_guard<std::mutex> lock(mu_);
      failed_ = true;
      cv_.notify_all();
      return;
    }

    for (;;) {
      {
        std::unique_lock<std::mutex> lock(mu_);
        cv_.wait(lock, [this]() {
          return quit_.load() || (wantAttach_ && !busy_);
        });
        if (quit_.load()) {
          break;
        }
        wantAttach_ = false;
        if (detach_.load() || !callback_) {
          continue;
        }
        busy_ = true;
      }
      runSession();
      {
        std::lock_guard<std::mutex> lock(mu_);
        busy_ = false;
      }
      cv_.notify_all();
    }
  }

  void runSession() {
    vlogf("touch: starting ACUA listener on pno 0x%04x", kAcuaPno);
    registered_ = false;
    haveSnap_ = false;
    snapCount_ = 0;
    vehiclePid_ = 0;
    down_ = false;
    lastX_ = lastY_ = -1;
    badMessages_ = 0;

    if (detach_.load()) {
      return;
    }

    takeoverNative();
    if (g_acuaFaulted) {
      cleanup(true);
      return;
    }
    if (detach_.load()) {
      cleanup(true);
      return;
    }

    int rc = -1;
    if (!guarded("register", [this, &rc]() {
          rc = reg_(kAcuaPno, 20, 800, 480);
        })) {
      cleanup(true);
      return;
    }
    vlogf("touch: register(0x%04x, 20, 800, 480) -> %d", kAcuaPno, rc);
    if (rc != 0) {
      if (rc == -5) {
        logf("touch: registration table full (-5); restoring native touch");
      } else if (rc == -4) {
        logf("touch: registration bad arguments (-4)");
      } else {
        logf("touch: registration failed with 0x%08x", (unsigned)rc);
      }
      cleanup(true);
      return;
    }
    registered_ = true;
    vlogf("touch: registered; listening for panel touches");

    unsigned char buf[kAcuaRcvSize];
    /* ACUA pno queues outlive listener detach/process restarts.  Discard
     * queued messages from an earlier session before routing live touches. */
    int drained = 0;
    for (int k = 0; k < 256 && !detach_.load() && !quit_.load(); ++k) {
      int dr = -1;
      if (!guarded("drain messages", [&]() {
            dr = rcv_(kAcuaPno, kAcuaRcvSize, buf, 1);
          })) {
        break;
      }
      if (dr != 1) {
        break;
      }
      ++drained;
    }
    if (drained > 0) {
      vlogf("touch: drained %d stale queued message(s)", drained);
    }
    while (!detach_.load() && !quit_.load()) {
      int r = 0;
      if (!guarded("receive", [&]() {
            r = rcv_(kAcuaPno, kAcuaRcvSize, buf, 0);
          })) {
        break;
      }
      if (r == 1) {
        decode(buf);
      } else if (r != 4) {
        /* Interrupted, spurious empty, or unexpected status. */
        usleep(1000);
      }
    }

    if (g_acuaFaulted) {
      logf("touch: stopping after libacua fault");
    } else {
      logi("touch: stopping listener");
    }
    bool hadFault = g_acuaFaulted != 0;
    cleanup(true);
    if (hadFault || g_acuaFaulted) {
      logf("touch: exiting after libacua fault without teardown");
      _exit(9);
    }
  }

  void bootstrap() {
    std::lock_guard<std::mutex> libLock(g_acuaBootstrapMutex);
    if (!dlopen("/fs/sd0/libcpp.so.4", RTLD_NOW | RTLD_GLOBAL)) {
      logf("touch: libcpp preload failed: %s", dlerror());
    }
    H_ = dlopen("/fs/sd0/libacua.so", RTLD_NOW | RTLD_GLOBAL);
    if (!H_) {
      logf("touch: dlopen libacua failed: %s", dlerror());
      return;
    }

    base_ = (unsigned)dlsym(H_, "_sys_GetPno") - kAcuaOffGetPno;
    if (base_ != g_acuaGotfixBase) {
      if (acua_gotfix_apply(H_, base_) < 0) {
        logf("touch: GOT repair failed (base 0x%08x)", base_);
        return;
      }
      g_acuaGotfixBase = base_;
    }

    setup_ = reinterpret_cast<fn_setup>(dlsym(H_, "_sys_SetupMM21API"));
    getpno_ = reinterpret_cast<fn_getpno>(dlsym(H_, "_sys_GetPno"));
    setinfo_ = reinterpret_cast<fn_setinfo>(dlsym(H_, "_sys_SetThreadInfo"));
    reg_ = reinterpret_cast<fn_reg>(
        dlsym(H_, "Sw_Manager_registerListener_Touch"));
    unreg_ = reinterpret_cast<fn_unreg>(
        dlsym(H_, "Sw_Manager_unregisterListener_Touch"));
    delivery_ = reinterpret_cast<fn_delivery>(
        dlsym(H_, "_Z24Sw_Manager_DeliveryEntrytjhhttt"));
    deliveryLocal_ = reinterpret_cast<fn_delivery_local>(
        dlsym(H_, "Sw_Manager_DeliveryEntry_Local"));
    rcv_ = reinterpret_cast<fn_rcv>(dlsym(H_, "_sys_RcvMsg"));
    regnode_ = reinterpret_cast<fn_regnode>(
        dlsym(H_, "ArtMsg_RegisterNode_mm21"));

    if (!setup_ || !getpno_ || !setinfo_ || !reg_ || !rcv_) {
      logf("touch: missing libacua symbols");
      return;
    }

    int r = setup_();
    vlogf("touch: SetupMM21API -> %d", r);
    r = setinfo_(kAcuaPno, (unsigned)getpid(),
                 (unsigned)pthread_self(), 0);
    vlogf("touch: SetThreadInfo -> %d", r);
    unsigned short pno = getpno_();
    vlogf("touch: GetPno -> 0x%04x (requested 0x%04x)", pno, kAcuaPno);
    if (pno != kAcuaPno) {
      logf("touch: _sys_GetPno did not accept 0x%04x; stopping", kAcuaPno);
      return;
    }
    pno_ = pno;

    if (regnode_) {
      r = regnode_(pno_, (int)getpid(), (int)pthread_self());
      vlogf("touch: ArtMsg_RegisterNode_mm21 -> %d", r);
    } else {
      logf("touch: ArtMsg_RegisterNode_mm21 unavailable");
    }

    ready_ = true;
  }

  void drainStale() {
    if (!delivery_) {
      return;
    }
    /* vehicle.exe's unregister path (FUN_00124570) only matches group
     * 0x80000040; non-touch groups cannot be removed through this API. */
    const unsigned short stale[] = {0x7f01, 0x0000, kAcuaPno};
    for (size_t k = 0; k < sizeof(stale) / sizeof(stale[0]); ++k) {
      unsigned short op = stale[k];
      int removed = 0;
      int r = 0;
      for (int it = 0; it < 40; ++it) {
        if (!guarded("drain", [&]() {
              r = delivery_(op, kAcuaCmdTouch, 2, 1, 0, 0, 0);
            })) {
          return;
        }
        if ((unsigned)r == 0xfffffffc) {
          break;
        }
        if (r == 0) {
          ++removed;
          continue;
        }
        break;
      }
      if (removed > 0) {
        vlogf("touch: drained %d stale entry(ies) for pno 0x%04x", removed,
             op);
      }
    }
  }

  void takeoverNative() {
    if (getenv("AA_TOUCH_NO_TAKEOVER") != nullptr) {
      logi("touch: native takeover disabled; passive listen only");
      return;
    }
    if (!delivery_) {
      logf("touch: DeliveryEntry unavailable; no takeover");
      return;
    }

    int pid = acuaFindVehiclePid();
    if (pid <= 0) {
      logf("touch: vehicle.exe not found; passive listen only");
      return;
    }

    int n = acuaReadRegs(pid, snap_, kAcuaRegMax);
    if (n <= 0) {
      logf("touch: cannot read listener table of pid %d", pid);
      return;
    }
    vehiclePid_ = pid;
    snapCount_ = n;
    haveSnap_ = true;

    vlogf("touch: takeover: vehicle.exe pid %d, %d listener entries", pid, n);
    if (snapWrite(pid, snap_, n) != 0) {
      logf("touch: WARNING cannot write %s", kAcuaSnapPath);
    } else {
      vlogf("touch: snapshot saved to %s", kAcuaSnapPath);
    }

    unsigned short done[kAcuaRegMax];
    int ndone = 0;
    for (int i = 0; i < n; ++i) {
      if (snap_[i].group != kAcuaCmdTouch || snap_[i].pno == kAcuaPno) {
        continue;
      }
      int j;
      for (j = 0; j < ndone; ++j) {
        if (done[j] == snap_[i].pno) {
          break;
        }
      }
      if (j < ndone) {
        continue;
      }
      done[ndone++] = snap_[i].pno;

      unsigned short op = snap_[i].pno;
      int r = -1;
      if (!guarded("takeover unregister", [&]() {
            r = delivery_(op, kAcuaCmdTouch, 2, 1, 0, 0, 0);
          })) {
        return;
      }
      vlogf("touch: takeover unregister 0x%04x -> %d", op, r);
      if (r == 0) {
        for (int k = 0; k < n; ++k) {
          if (snap_[k].pno == op && snap_[k].group == kAcuaCmdTouch) {
            snap_[k].removed = 1;
          }
        }
      }
    }

    AcuaRegEntry cur[kAcuaRegMax];
    int nc = acuaReadRegs(pid, cur, kAcuaRegMax);
    if (nc >= 0) {
      int left = 0;
      for (int i = 0; i < nc; ++i) {
        if (cur[i].group == kAcuaCmdTouch && cur[i].pno != kAcuaPno) {
          ++left;
        }
      }
      vlogf("touch: %d native touch listener(s) left", left);
    }
    vlogf("touch: native UI touch is OFF while phone projects");
  }

  void cleanup(bool restore) {
    if (registered_) {
      if (guarded("unregister", [this]() {
            if (unreg_) {
              unreg_(pno_);
            }
          })) {
        vlogf("touch: unregistered 0x%04x", pno_);
      }
      registered_ = false;
    }

    if (restore && haveSnap_ && delivery_ && vehiclePid_ > 0) {
      if (guarded("restore", [this]() { restoreEntries(); })) {
      }
    }
  }

  void decode(const unsigned char *buf) {
    unsigned short cmd = *(const unsigned short *)(buf + 0x08);
    unsigned short len = *(const unsigned short *)(buf + 0x0a);
    const unsigned char *p = buf + 0x10;

    if (cmd != kAcuaMsgTouch) {
      if (badMessages_ < 5) {
        logf("touch: unexpected ACUA cmd 0x%04x len 0x%04x", cmd, len);
      }
      ++badMessages_;
      return;
    }
    if (len < 0x10) {
      if (badMessages_ < 5) {
        logf("touch: short ACUA 0x210 len 0x%04x", len);
      }
      ++badMessages_;
      return;
    }

    int state = p[4];
    int x = p[8] | (p[9] << 8);
    int y = p[10] | (p[11] << 8);
    if (x >= kDisplayWidth) {
      x = kDisplayWidth - 1;
    }
    if (y >= kDisplayHeight) {
      y = kDisplayHeight - 1;
    }
    if (x < 0) {
      x = 0;
    }
    if (y < 0) {
      y = 0;
    }

    if (state == 2) {  /* press */
      down_ = true;
      lastX_ = x;
      lastY_ = y;
      postTouch(x, y, 0);
    } else if (state == 1) {  /* move */
      if (!down_) {
        down_ = true;
        lastX_ = x;
        lastY_ = y;
        postTouch(x, y, 0);
      } else if (x != lastX_ || y != lastY_) {
        lastX_ = x;
        lastY_ = y;
        postTouch(x, y, 2);
      }
    } else if (state == 4) {  /* release */
      if (down_) {
        down_ = false;
        lastX_ = x;
        lastY_ = y;
        postTouch(x, y, 1);
      }
    }
  }

  void postTouch(int x, int y, int action) {
    /* detach() waits for busy_ to clear before releasing callback_. */
    auto callback = callback_;
    if (!callback) {
      return;
    }
    callback(x, y, action);
  }

  static int snapWrite(int pid, const AcuaRegEntry *e, int n) {
    FILE *f = fopen(kAcuaSnapPath, "w");
    if (!f) {
      return -1;
    }
    fprintf(f, "# touch_overlay listener snapshot, vehicle.exe pid %d\n", pid);
    fprintf(f, "# idx group      pno  interval hres vres flag op disp\n");
    for (int i = 0; i < n; ++i) {
      fprintf(f, "%d %08x %04x %u %u %u %u %u %u\n", i, e[i].group,
              e[i].pno, e[i].interval, e[i].hres, e[i].vres, e[i].flag,
              e[i].op, e[i].dispatch);
    }
    fclose(f);
    return 0;
  }

  void restoreEntries() {
    AcuaRegEntry cur[kAcuaRegMax];
    int nc = acuaReadRegs(vehiclePid_, cur, kAcuaRegMax);
    if (nc < 0) {
      logf("touch: restore cannot read listener table");
      return;
    }

    int ok = 0, skip = 0, bad = 0;
    for (int i = 0; i < snapCount_; ++i) {
      if (snap_[i].group != kAcuaCmdTouch || snap_[i].pno == kAcuaPno) {
        continue;
      }
      bool dup = false;
      for (int j = 0; j < nc; ++j) {
        if (cur[j].group == snap_[i].group && cur[j].pno == snap_[i].pno &&
            cur[j].interval == snap_[i].interval &&
            cur[j].hres == snap_[i].hres &&
            cur[j].vres == snap_[i].vres &&
            cur[j].dispatch == snap_[i].dispatch) {
          dup = true;
          break;
        }
      }
      if (dup) {
        ++skip;
        continue;
      }

      int r;
      if (snap_[i].dispatch) {
        if (!deliveryLocal_) {
          ++bad;
          logf("touch: restore 0x%04x local, DeliveryEntry_Local missing",
               snap_[i].pno);
          continue;
        }
        r = deliveryLocal_(snap_[i].pno, snap_[i].group, 1, snap_[i].flag);
      } else {
        r = delivery_(snap_[i].pno, snap_[i].group, 1, snap_[i].flag,
                      snap_[i].interval, snap_[i].hres, snap_[i].vres);
      }
      if (r == 0) {
        ++ok;
      } else {
        ++bad;
        vlogf("touch: restore 0x%04x group 0x%08x -> %d", snap_[i].pno,
             snap_[i].group, r);
      }
    }
    logi("touch: restore %d re-registered, %d already present, %d failed", ok,
         skip, bad);
  }

  std::mutex mu_;
  std::condition_variable cv_;
  bool wantAttach_ = false;
  bool busy_ = false;
  bool failed_ = false;
  TouchCallback callback_;
  pthread_t thread_ = 0;
  bool started_ = false;
  std::atomic<bool> quit_{false};
  std::atomic<bool> detach_{false};
  std::atomic<bool> done_{false};

  void *H_ = nullptr;
  unsigned base_ = 0;
  fn_setup setup_ = nullptr;
  fn_getpno getpno_ = nullptr;
  fn_setinfo setinfo_ = nullptr;
  fn_reg reg_ = nullptr;
  fn_unreg unreg_ = nullptr;
  fn_delivery delivery_ = nullptr;
  fn_delivery_local deliveryLocal_ = nullptr;
  fn_rcv rcv_ = nullptr;
  fn_regnode regnode_ = nullptr;
  unsigned short pno_ = 0;
  bool ready_ = false;
  bool registered_ = false;

  AcuaRegEntry snap_[kAcuaRegMax];
  int snapCount_ = 0;
  bool haveSnap_ = false;
  int vehiclePid_ = 0;

  bool down_ = false;
  int lastX_ = -1;
  int lastY_ = -1;
  int badMessages_ = 0;
};

/*
 * Physical faceplate key listener (ACUA group 0x80000041, cmd 0x0211).
 *
 * Key listening is additive: the stock UI keeps receiving the same button
 * events, so HOME both navigates the stock UI and lets aa-app switch its
 * own projection/window state.  Key entries cannot be unregistered, so
 * registration is idempotent and a previous run's entry is reused.
 *
 * Uses its own ACUA pno (0x7f02, the established safe key node) and its own
 * persistent thread because libacua binds pno/thread state per pthread.
 */
class AcuaKeySource {
 public:
  typedef int (*fn_setup)(void);
  typedef unsigned short (*fn_getpno)(void);
  typedef int (*fn_setinfo)(unsigned short, unsigned, unsigned, unsigned);
  typedef int (*fn_delivery)(unsigned short, unsigned, unsigned char,
                             unsigned char, unsigned short, unsigned short,
                             unsigned short);
  typedef int (*fn_rcv)(unsigned short, unsigned short, void *, int);
  typedef int (*fn_regnode)(unsigned, int, int);

  explicit AcuaKeySource(std::function<void(int)> onKeyPress)
      : onKeyPress_(std::move(onKeyPress)) {}

  ~AcuaKeySource() { stop(); }

  bool start() {
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (started_) {
        return true;
      }
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = acuaFaultHandler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);

    struct sigaction wake;
    memset(&wake, 0, sizeof(wake));
    wake.sa_handler = acuaWakeHandler;
    wake.sa_flags = 0;  /* no SA_RESTART: must interrupt _sys_RcvMsg */
    sigemptyset(&wake.sa_mask);
    sigaction(SIGUSR1, &wake, nullptr);

    quit_.store(false);
    done_.store(false);
    int rc = pthread_create(&thread_, nullptr, &AcuaKeySource::threadMain,
                            this);
    if (rc != 0) {
      logf("keys: pthread_create failed: %d", rc);
      thread_ = 0;
      return false;
    }
    {
      std::lock_guard<std::mutex> lock(mu_);
      started_ = true;
    }
    return true;
  }

  void stop() {
    if (!started_) {
      return;
    }
    quit_.store(true);
    for (int i = 0; i < 1000 && !done_.load(); ++i) {
      pthread_kill(thread_, SIGUSR1);
      usleep(5000);
    }
    pthread_join(thread_, nullptr);
    thread_ = 0;
    started_ = false;
    logi("keys: ACUA key listener stopped");
  }

 private:
  static constexpr unsigned short kPno = 0x7f02;
  static constexpr unsigned short kMsgKey = 0x211;
  static constexpr unsigned short kRcvSize = 0x410;
  static constexpr int kHomeBit = 35;
  static constexpr int kAppsBit = 36;

  static void *threadMain(void *arg) {
    AcuaKeySource *self = static_cast<AcuaKeySource *>(arg);
    self->threadLoop();
    self->done_.store(true);
    return nullptr;
  }

  template <typename Fn>
  bool guarded(const char *what, Fn fn) {
    g_keyAcuaGuardThread = (sig_atomic_t)pthread_self();
    g_keyAcuaGuard = 1;
    if (sigsetjmp(g_keyAcuaJmp, 1) != 0) {
      g_keyAcuaGuard = 0;
      logf("keys: fault in libacua during %s", what);
      return false;
    }
    fn();
    g_keyAcuaGuard = 0;
    return true;
  }

  void threadLoop() {
    vlogf("keys: starting ACUA key listener service on pno 0x%04x", kPno);
    if (!guarded("bootstrap", [this]() { bootstrap(); }) || !ready_) {
      logf("keys: ACUA key service unavailable; HOME key disabled");
      return;
    }
    if (quit_.load()) {
      return;
    }
    if (!registerKey()) {
      logf("keys: HOME key disabled");
      return;
    }

    unsigned char buf[kRcvSize];
    for (int k = 0; k < 256 && !quit_.load(); ++k) {
      int r = -1;
      if (!guarded("drain", [&]() {
            r = rcv_(pno_, kRcvSize, buf, 1);
          })) {
        return;
      }
      if (r != 1) {
        break;
      }
    }

    while (!quit_.load()) {
      int r = 0;
      if (!guarded("receive", [&]() {
            r = rcv_(pno_, kRcvSize, buf, 0);
          })) {
        break;
      }
      if (r == 1) {
        decode(buf);
      } else if (r != 4) {
        usleep(1000);
      }
    }
    logi("keys: listener stopped");
  }

  void bootstrap() {
    std::lock_guard<std::mutex> libLock(g_acuaBootstrapMutex);
    if (!dlopen("/fs/sd0/libcpp.so.4", RTLD_NOW | RTLD_GLOBAL)) {
      logf("keys: libcpp preload failed: %s", dlerror());
    }
    H_ = dlopen("/fs/sd0/libacua.so", RTLD_NOW | RTLD_GLOBAL);
    if (!H_) {
      logf("keys: dlopen libacua failed: %s", dlerror());
      return;
    }

    base_ = (unsigned)dlsym(H_, "_sys_GetPno") - kAcuaOffGetPno;
    if (base_ != g_acuaGotfixBase) {
      if (acua_gotfix_apply(H_, base_) < 0) {
        logf("keys: GOT repair failed (base 0x%08x)", base_);
        return;
      }
      g_acuaGotfixBase = base_;
    }

    setup_ = reinterpret_cast<fn_setup>(dlsym(H_, "_sys_SetupMM21API"));
    getpno_ = reinterpret_cast<fn_getpno>(dlsym(H_, "_sys_GetPno"));
    setinfo_ = reinterpret_cast<fn_setinfo>(dlsym(H_, "_sys_SetThreadInfo"));
    delivery_ = reinterpret_cast<fn_delivery>(
        dlsym(H_, "_Z24Sw_Manager_DeliveryEntrytjhhttt"));
    rcv_ = reinterpret_cast<fn_rcv>(dlsym(H_, "_sys_RcvMsg"));
    regnode_ = reinterpret_cast<fn_regnode>(
        dlsym(H_, "ArtMsg_RegisterNode_mm21"));

    if (!setup_ || !getpno_ || !setinfo_ || !delivery_ || !rcv_) {
      logf("keys: missing libacua symbols");
      return;
    }

    int r = setup_();
    vlogf("keys: SetupMM21API -> %d", r);
    r = setinfo_(kPno, (unsigned)getpid(), (unsigned)pthread_self(), 0);
    vlogf("keys: SetThreadInfo -> %d", r);
    unsigned short pno = getpno_();
    vlogf("keys: GetPno -> 0x%04x (requested 0x%04x)", pno, kPno);
    if (pno != kPno) {
      logf("keys: _sys_GetPno did not accept 0x%04x; stopping", kPno);
      return;
    }
    pno_ = pno;

    if (regnode_) {
      r = regnode_(pno_, (int)getpid(), (int)pthread_self());
      vlogf("keys: ArtMsg_RegisterNode_mm21 -> %d", r);
    } else {
      logf("keys: ArtMsg_RegisterNode_mm21 unavailable");
    }
    ready_ = true;
  }

  bool registerKey() {
    int pid = acuaFindVehiclePid();
    if (pid <= 0) {
      logf("keys: cannot locate vehicle.exe");
      return false;
    }

    if (acuaKeyEntryPresent(pid, pno_)) {
      logi("keys: 0x%04x already on group 0x%08x; reusing", pno_,
           kAcuaCmdKey);
      return true;
    }

    int r = -1;
    if (!guarded("register", [&]() {
          r = delivery_(pno_, kAcuaCmdKey, 1, 1, 0, 0, 0);
        })) {
      return false;
    }
    vlogf("keys: register 0x%04x -> %d", pno_, r);
    if (r == 0) {
      return true;
    }
    if (r == -5) {
      logf("keys: listener table full (-5); not looping");
    } else if ((unsigned)r == 0xfffffffc) {
      logf("keys: bad arguments (-4)");
    } else {
      logf("keys: registration failed with 0x%08x", (unsigned)r);
    }
    return false;
  }

  void decode(const unsigned char *buf) {
    unsigned short cmd = 0;
    unsigned short len = 0;
    memcpy(&cmd, buf + 0x08, sizeof(cmd));
    memcpy(&len, buf + 0x0a, sizeof(len));
    if (cmd != kMsgKey) {
      if (bad_ < 5) {
        logf("keys: unexpected ACUA cmd 0x%04x len 0x%04x", cmd, len);
      }
      ++bad_;
      return;
    }
    if (len < 12) {
      if (bad_ < 5) {
        logf("keys: short 0x211 len 0x%04x", len);
      }
      ++bad_;
      return;
    }

    const unsigned char *p = buf + 0x10;
    unsigned long long mask = 0;
    for (int j = 0; j < 8; ++j) {
      mask |= static_cast<unsigned long long>(p[4 + j]) << (8 * j);
    }
    if (mask == 0) {
      return;  /* release */
    }
    for (int bit = 0; bit < 64; ++bit) {
      if (mask & (1ULL << bit)) {
        if (bit == kHomeBit) {
          vlogf("keys: HOME press");
        } else if (bit == kAppsBit) {
          vlogf("keys: APPS press");
        }
        if (onKeyPress_) {
          onKeyPress_(bit);
        }
      }
    }
  }

  std::function<void(int)> onKeyPress_;
  std::mutex mu_;
  pthread_t thread_ = 0;
  bool started_ = false;
  std::atomic<bool> quit_{false};
  std::atomic<bool> done_{false};

  void *H_ = nullptr;
  unsigned base_ = 0;
  fn_setup setup_ = nullptr;
  fn_getpno getpno_ = nullptr;
  fn_setinfo setinfo_ = nullptr;
  fn_delivery delivery_ = nullptr;
  fn_rcv rcv_ = nullptr;
  fn_regnode regnode_ = nullptr;
  unsigned short pno_ = 0;
  bool ready_ = false;
  int bad_ = 0;
};

/*
 * Sound.exe VoiceIn/ECNR microphone capture backend.
 *
 * The stock Sound service owns the mic ADC and the QNX Acoustics SSE
 * front end (CECNRFilter).  Its VoiceIn API (exported by /fs/sd0/libacua.so)
 * is the same path libVBTAudioStream/vrmanager use for the onboard voice
 * recogniser: the client registers 20 containers, Sound fills them with
 * processed 16 kHz mono S16LE PCM, and a small inner notification
 * (cmd 0xbe01, payload {list_id, buf_id}) tells us which container is
 * ready; the container is re-registered after we consume it.
 *
 * For the VoiceIn device (device id 2) Sound selects its ECNR writer filter
 * only when ECNR_EnableInfo_ShareMem says mode == 1.  libacua's
 * ECNR_Enable(1, 0) maps to the VoiceIn/VR ECNR configuration under
 * /fs/backup/sound/sse (AEC + mic analysis).  The HF (0/2) ECNR profiles
 * are the 8 kHz hands-free/VoiceTransfer path and are not used here.
 *
 * All libacua/VoiceIn calls run on one persistent worker thread because
 * libacua caches the ACUA pno per pthread and Sound's SoundAgent callback
 * thread forwards notifications to the pno supplied in VoiceIn_AddBuffer.
 * The worker bootstraps libacua with the same GOT-repair trick as touch.
 */



bool acuaGotfixApply(void *handle, unsigned base) {
  if (base != g_acuaGotfixBase) {
    if (acua_gotfix_apply(handle, base) < 0) {
      return false;
    }
    g_acuaGotfixBase = base;
  }
  return true;
}

struct AcuaInputService::Impl {
  AcuaTouchSource touch;
  AcuaKeySource *keys = nullptr;
};

AcuaInputService::AcuaInputService() : impl_(new Impl()) {}
AcuaInputService::~AcuaInputService() { stop(); }

bool AcuaInputService::startKeys(KeyCallback callback) {
  if (impl_->keys != nullptr) {
    return true;
  }
  impl_->keys = new AcuaKeySource(std::move(callback));
  if (!impl_->keys->start()) {
    delete impl_->keys;
    impl_->keys = nullptr;
    return false;
  }
  return true;
}

bool AcuaInputService::startTouch() { return impl_->touch.start(); }

void AcuaInputService::attachTouch(TouchCallback callback) {
  impl_->touch.attach(std::move(callback));
}

void AcuaInputService::detachTouch() { impl_->touch.detach(); }

void AcuaInputService::stop() {
  if (impl_->keys != nullptr) {
    impl_->keys->stop();
    delete impl_->keys;
    impl_->keys = nullptr;
  }
  impl_->touch.stop();
}

}  // namespace openentune
