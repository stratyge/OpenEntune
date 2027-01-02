#include "mic_capture.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/asoundlib.h>
#include <sys/select.h>
#include <unistd.h>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <thread>
#include <atomic>
#include <vector>

#include "acua_input.h"
#include "platform_log.h"

extern "C" {
#include "acua_gotfix.h"
}

namespace {
constexpr size_t kFrameBytes = 640; /* 20 ms at 16 kHz mono s16 */
}
class SoundVoiceIn {
 public:
  using FrameCallback = std::function<void(const uint8_t *, size_t)>;

  SoundVoiceIn() = default;
  ~SoundVoiceIn();
  SoundVoiceIn(const SoundVoiceIn &) = delete;
  SoundVoiceIn &operator=(const SoundVoiceIn &) = delete;

  bool startCapture(FrameCallback callback, bool ecnr = true);
  void stopCapture();
  void shutdown();
  /* Sound.exe has one recording at a time: who opens one ends the other's.
   * After that no frames come until the next startCapture(). */
  bool lost() const { return lost_; }
  /* Sound.exe counts up for each recording, whoever starts it. */
  unsigned recordingId() const { return recordingId_; }

 private:
  static constexpr unsigned short kPno = 0x7f10;
  /* DA01 target value; see docs/da01-notes.md. DA11 reference: 0x6a584u. */
  static constexpr unsigned kOffGetPno = 0x68608u;
  static constexpr size_t kRingBytes = 0x410;
  static constexpr size_t kBufBytes = 640;  /* 20 ms at 16 kHz mono s16 */
  static constexpr int kBufCount = 20;      /* same count as libVBTAudioStream */
  static constexpr unsigned kRate = 16000;
  /* VoiceIn_AddBuffer format word: high16=bits, low16=channels. */
  static constexpr unsigned kFmtPacked = (16u << 16) | 1u;

  struct VinDesc {
    unsigned int type;      /* 0 = create input list, 1 = add buffer */
    unsigned int reserved;  /* must be 0 */
    void *buffer;
    unsigned int size;
  };

  typedef int (*fn_setup)(void);
  typedef unsigned short (*fn_getpno)(void);
  typedef int (*fn_setinfo)(unsigned short, unsigned, unsigned, unsigned);
  typedef int (*fn_regnode)(unsigned, int, int);
  typedef int (*fn_rcv)(unsigned short, unsigned short, void *, int);
  typedef int (*fn_vin_getdev)(unsigned, unsigned *);
  typedef int (*fn_vin_add)(unsigned, VinDesc *, unsigned short *,
                            unsigned short *, unsigned, unsigned, unsigned,
                            unsigned, unsigned);
  typedef int (*fn_vin_start)(unsigned, unsigned, unsigned, unsigned,
                              unsigned);
  typedef int (*fn_vin_stop)(unsigned, unsigned, unsigned, unsigned);
  typedef int (*fn_ecnr_issup)(unsigned *);
  typedef int (*fn_ecnr_isen)(unsigned *, unsigned *);
  typedef int (*fn_ecnr_enable)(int, int);
  typedef int (*fn_ecnr_disable)(void);
  typedef int (*fn_ecnr_get)(void *);

  bool ensureBootstrapped();
  void workerLoop();
  bool doStartCapture();
  void doStopCapture();
  void pollMessages(const FrameCallback &callback);
  void drainRx();
  void enableEcnrIfNeeded();
  void disableEcnrIfOurs();

  void *handle_ = nullptr;
  fn_setup setup_ = nullptr;
  fn_getpno getpno_ = nullptr;
  fn_setinfo setinfo_ = nullptr;
  fn_regnode regnode_ = nullptr;
  fn_rcv rcv_ = nullptr;
  fn_vin_getdev getDev_ = nullptr;
  fn_vin_add add_ = nullptr;
  fn_vin_start vinStart_ = nullptr;
  fn_vin_stop vinStop_ = nullptr;
  fn_ecnr_issup ecnrIsSupported_ = nullptr;
  fn_ecnr_isen ecnrIsEnabled_ = nullptr;
  fn_ecnr_enable ecnrEnable_ = nullptr;
  fn_ecnr_disable ecnrDisable_ = nullptr;
  fn_ecnr_get ecnrGetMute_ = nullptr;
  fn_ecnr_get ecnrGetGain_ = nullptr;

  std::mutex mu_;
  std::condition_variable cv_;
  std::thread thread_;
  bool threadStarted_ = false;
  bool bootstrapDone_ = false;
  bool bootOk_ = false;
  bool quitting_ = false;
  bool startPending_ = false;
  bool startDone_ = false;
  bool startOk_ = false;
  bool stopPending_ = false;
  bool stopDone_ = false;
  bool capturingWorker_ = false;
  bool captureActive_ = false;
  FrameCallback frameCb_;
  bool wantEcnr_ = true; /* set before startPending_, under mu_ */

  /* Worker-thread-only state. */
  uint8_t *buffers_[kBufCount] = {};
  unsigned short bufIds_[kBufCount] = {};
  unsigned short listId_ = 0;
  unsigned devId_ = 0;
  int curIndex_ = 0;
  bool ecnrEnabledByUs_ = false;
  int mismatchLogs_ = 0;
  unsigned long frames_ = 0;
  std::chrono::steady_clock::time_point lastFrameAt_;
  std::atomic<bool> lost_{false};
  std::atomic<unsigned> recordingId_{0};
  std::chrono::steady_clock::time_point startedAt_;
  int silentRestarts_ = 0;
};

SoundVoiceIn::~SoundVoiceIn() { shutdown(); }

bool SoundVoiceIn::ensureBootstrapped() {
  std::lock_guard<std::mutex> libLock(openentune::g_acuaBootstrapMutex);
  if (!dlopen("/fs/sd0/libcpp.so.4", RTLD_NOW | RTLD_GLOBAL)) {
    logf("microphone: SoundVoiceIn libcpp preload failed: %s", dlerror());
  }
  handle_ = dlopen("/fs/sd0/libacua.so", RTLD_NOW | RTLD_GLOBAL);
  if (!handle_) {
    logf("microphone: SoundVoiceIn dlopen libacua failed: %s", dlerror());
    return false;
  }
  unsigned base = (unsigned)dlsym(handle_, "_sys_GetPno") - kOffGetPno;
  if (!openentune::acuaGotfixApply(handle_, base)) {
    logf("microphone: SoundVoiceIn GOT repair failed (base 0x%08x)", base);
    return false;
  }

  setup_ = reinterpret_cast<fn_setup>(dlsym(handle_, "_sys_SetupMM21API"));
  getpno_ = reinterpret_cast<fn_getpno>(dlsym(handle_, "_sys_GetPno"));
  setinfo_ = reinterpret_cast<fn_setinfo>(dlsym(handle_, "_sys_SetThreadInfo"));
  regnode_ = reinterpret_cast<fn_regnode>(
      dlsym(handle_, "ArtMsg_RegisterNode_mm21"));
  rcv_ = reinterpret_cast<fn_rcv>(dlsym(handle_, "_sys_RcvMsg"));
  getDev_ = reinterpret_cast<fn_vin_getdev>(
      dlsym(handle_, "VoiceIn_GetDevID"));
  add_ = reinterpret_cast<fn_vin_add>(dlsym(handle_, "VoiceIn_AddBuffer"));
  vinStart_ = reinterpret_cast<fn_vin_start>(dlsym(handle_, "VoiceIn_Start"));
  vinStop_ = reinterpret_cast<fn_vin_stop>(dlsym(handle_, "VoiceIn_Stop"));
  ecnrIsSupported_ = reinterpret_cast<fn_ecnr_issup>(
      dlsym(handle_, "ECNR_IsSupported"));
  ecnrIsEnabled_ = reinterpret_cast<fn_ecnr_isen>(
      dlsym(handle_, "ECNR_IsEnabled"));
  ecnrEnable_ = reinterpret_cast<fn_ecnr_enable>(
      dlsym(handle_, "ECNR_Enable"));
  ecnrDisable_ = reinterpret_cast<fn_ecnr_disable>(
      dlsym(handle_, "ECNR_Disable"));
  ecnrGetMute_ = reinterpret_cast<fn_ecnr_get>(
      dlsym(handle_, "ECNR_GetMicOutMute"));
  ecnrGetGain_ = reinterpret_cast<fn_ecnr_get>(
      dlsym(handle_, "ECNR_GetMicOutGain"));

  if (!setup_ || !getpno_ || !setinfo_ || !regnode_ || !rcv_ || !getDev_ ||
      !add_ || !vinStart_ || !vinStop_) {
    logf("microphone: SoundVoiceIn missing libacua symbols");
    return false;
  }

  int r = setup_();
  if (r != 0) {
    logf("microphone: SoundVoiceIn SetupMM21API failed: %d", r);
    return false;
  }
  r = setinfo_(kPno, (unsigned)getpid(), (unsigned)pthread_self(), 0);
  if (r != 0) {
    logf("microphone: SoundVoiceIn SetThreadInfo failed: %d", r);
    return false;
  }
  unsigned short pno = getpno_();
  if (pno != kPno) {
    vlogf("microphone: SoundVoiceIn GetPno got 0x%04x (wanted 0x%04x)",
         pno, kPno);
    return false;
  }
  r = regnode_(kPno, (int)getpid(), (int)pthread_self());
  if (r != 0) {
    logf("microphone: SoundVoiceIn ArtMsg node register failed: %d", r);
    return false;
  }
  vlogf("microphone: Sound VoiceIn ready (pno 0x%04x)", kPno);
  return true;
}

bool SoundVoiceIn::startCapture(FrameCallback callback, bool ecnr) {
  std::unique_lock<std::mutex> lock(mu_);
  if (quitting_) {
    return false;
  }
  if (!threadStarted_) {
    threadStarted_ = true;
    bootstrapDone_ = false;
    bootOk_ = false;
    thread_ = std::thread([this]() { workerLoop(); });
    cv_.wait(lock, [this]() { return bootstrapDone_ || quitting_; });
    if (!bootOk_) {
      return false;
    }
  } else if (!bootstrapDone_ || !bootOk_) {
    return false;
  }
  if (capturingWorker_ || startPending_) {
    logi("microphone: SoundVoiceIn already capturing");
    return false;
  }
  frameCb_ = std::move(callback);
  wantEcnr_ = ecnr;
  startPending_ = true;
  startDone_ = false;
  startOk_ = false;
  cv_.notify_all();
  while (!startDone_ && !quitting_) {
    cv_.wait_for(lock, std::chrono::milliseconds(100));
  }
  if (!startDone_) {
    return false;
  }
  captureActive_ = startOk_;
  return startOk_;
}

void SoundVoiceIn::stopCapture() {
  std::unique_lock<std::mutex> lock(mu_);
  if (!threadStarted_ || !bootOk_) {
    return;
  }
  if (!capturingWorker_ && !startPending_) {
    captureActive_ = false;
    frameCb_ = nullptr;
    return;
  }
  stopPending_ = true;
  stopDone_ = false;
  cv_.notify_all();
  while (!stopDone_ && !quitting_) {
    cv_.wait_for(lock, std::chrono::milliseconds(50));
  }
  captureActive_ = false;
  frameCb_ = nullptr;
}

void SoundVoiceIn::shutdown() {
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (!threadStarted_) {
      return;
    }
    quitting_ = true;
  }
  cv_.notify_all();
  if (thread_.joinable()) {
    thread_.join();
  }
  threadStarted_ = false;
  for (int i = 0; i < kBufCount; ++i) {
    if (buffers_[i] != nullptr) {
      free(buffers_[i]);
      buffers_[i] = nullptr;
    }
  }
}

void SoundVoiceIn::workerLoop() {
  bool ok = ensureBootstrapped();
  {
    std::lock_guard<std::mutex> lock(mu_);
    bootstrapDone_ = true;
    bootOk_ = ok;
  }
  cv_.notify_all();
  if (!ok) {
    return;
  }

  FrameCallback callback;
  for (;;) {
    bool doStart = false;
    bool doStop = false;
    bool doPoll = false;
    {
      std::unique_lock<std::mutex> lock(mu_);
      if (quitting_) {
        if (capturingWorker_) {
          doStop = true;
        } else {
          break;
        }
      } else if (startPending_) {
        startPending_ = false;
        doStart = true;
        callback = frameCb_;
      } else if (stopPending_) {
        stopPending_ = false;
        doStop = true;
      } else if (capturingWorker_) {
        cv_.wait_for(lock, std::chrono::milliseconds(2));
        if (quitting_) {
          if (capturingWorker_) {
            doStop = true;
          } else {
            break;
          }
        } else if (startPending_ || stopPending_) {
          continue;
        } else {
          doPoll = true;
        }
      } else {
        cv_.wait(lock, [this]() {
          return quitting_ || startPending_ || stopPending_;
        });
        continue;
      }
    }

    if (doStart) {
      silentRestarts_ = 0;
      bool started = doStartCapture();
      {
        std::lock_guard<std::mutex> lock(mu_);
        capturingWorker_ = started;
        startOk_ = started;
        startDone_ = true;
      }
      cv_.notify_all();
    } else if (doStop) {
      doStopCapture();
      bool quitNow = false;
      {
        std::lock_guard<std::mutex> lock(mu_);
        capturingWorker_ = false;
        stopDone_ = true;
        quitNow = quitting_;
      }
      cv_.notify_all();
      if (quitNow) {
        break;
      }
    } else if (doPoll) {
      pollMessages(callback);
      /* Seen on DA01: the first capture after enabling ECNR started without an
       * error but never delivered a buffer; the next one worked. */
      if (frames_ == 0 && silentRestarts_ < 3 &&
          std::chrono::steady_clock::now() - startedAt_ >
              std::chrono::milliseconds(1500)) {
        ++silentRestarts_;
        logf("microphone: no audio after 1.5 s, starting again (%d)",
             silentRestarts_);
        doStopCapture();
        if (!doStartCapture()) {
          std::lock_guard<std::mutex> lock(mu_);
          capturingWorker_ = false;
        }
      }
    }
  }
}

void SoundVoiceIn::drainRx() {
  if (!rcv_) {
    return;
  }
  uint8_t tmp[kRingBytes];
  while (rcv_(kPno, (unsigned short)sizeof(tmp), tmp, 1) == 1) {
  }
}

void SoundVoiceIn::enableEcnrIfNeeded() {
  ecnrEnabledByUs_ = false;
  if (!wantEcnr_) {
    return;
  }
  const char *env = getenv("AA_MIC_ECNR");
  if (env != nullptr && *env != '\0' && strcmp(env, "0") == 0) {
    logi("microphone: Sound ECNR disabled by AA_MIC_ECNR=0");
    return;
  }
  if (!ecnrEnable_ || !ecnrIsEnabled_) {
    logf("microphone: Sound ECNR API unavailable; continuing without ECNR");
    return;
  }
  unsigned supported = 3;
  if (ecnrIsSupported_ && ecnrIsSupported_(&supported) == 0) {
    vlogf("microphone: Sound ECNR supported=%u", supported);
    if (supported == 3) {
      logf("microphone: Sound ECNR reports unsupported; continuing raw");
      return;
    }
  }
  unsigned mode = 3, param = 3;
  if (ecnrIsEnabled_(&mode, &param) == 0 && mode <= 2 && param <= 2) {
    vlogf("microphone: Sound ECNR already enabled (mode=%u param=%u)",
         mode, param);
    return;
  }
  int r = ecnrEnable_(1, 0);
  if (r != 0) {
    logf("microphone: Sound ECNR enable failed: %d", r);
    return;
  }
  for (int i = 0; i < 60; ++i) {
    usleep(10000);
    mode = 3;
    param = 3;
    if (ecnrIsEnabled_(&mode, &param) == 0 && mode <= 2 && param <= 2) {
      ecnrEnabledByUs_ = true;
      vlogf("microphone: Sound ECNR active (mode=%u param=%u)", mode, param);
      /* Both only copy Sound.exe's shared memory (1 and 2 bytes). */
      uint8_t mute[4] = {0xff, 0, 0, 0};
      int16_t gain[2] = {0, 0};
      if (ecnrGetMute_ && ecnrGetGain_ && ecnrGetMute_(mute) == 0 &&
          ecnrGetGain_(gain) == 0) {
        vlogf("microphone: Sound call-mode mute=%u gain=%d", mute[0], gain[0]);
      }
      return;
    }
  }
  logf("microphone: Sound ECNR enable timed out; using no-effect filter");
}

void SoundVoiceIn::disableEcnrIfOurs() {
  if (!ecnrEnabledByUs_) {
    return;
  }
  ecnrEnabledByUs_ = false;
  if (!ecnrDisable_) {
    return;
  }
  int r = ecnrDisable_();
  vlogf("microphone: Sound ECNR disable -> %d", r);
  if (ecnrIsEnabled_) {
    for (int i = 0; i < 40; ++i) {
      usleep(10000);
      unsigned mode = 0, param = 0;
      if (ecnrIsEnabled_(&mode, &param) == 0 && mode > 2 && param > 2) {
        break;
      }
    }
  }
}

bool SoundVoiceIn::doStartCapture() {
  drainRx();
  enableEcnrIfNeeded();

  if (buffers_[0] == nullptr) {
    for (int i = 0; i < kBufCount; ++i) {
      buffers_[i] = static_cast<uint8_t *>(malloc(kBufBytes));
      if (buffers_[i] == nullptr) {
        logf("microphone: SoundVoiceIn buffer allocation failed");
        disableEcnrIfOurs();
        return false;
      }
      memset(buffers_[i], 0, kBufBytes);
    }
  }

  unsigned dev = 0;
  int r = getDev_(1, &dev);
  if (r != 0) {
    logf("microphone: Sound VoiceIn_GetDevID(1) failed: %d", r);
    disableEcnrIfOurs();
    return false;
  }
  devId_ = dev;
  listId_ = 0;
  curIndex_ = 0;
  frames_ = 0;
  mismatchLogs_ = 0;
  lost_ = false;

  for (int i = 0; i < kBufCount; ++i) {
    VinDesc desc;
    desc.type = (i == 0) ? 0u : 1u;
    desc.reserved = 0;
    desc.buffer = buffers_[i];
    desc.size = (unsigned)kBufBytes;
    bufIds_[i] = 0xffff;
    int rr = add_(kPno, &desc, &listId_, &bufIds_[i], devId_, kRate,
                  kFmtPacked, 0, 0);
    if (rr != 0) {
      logf("microphone: Sound VoiceIn_AddBuffer[%d] failed: %d", i, rr);
      if (listId_ != 0) {
        vinStop_(listId_, devId_, 0, 0);
      }
      listId_ = 0;
      disableEcnrIfOurs();
      return false;
    }
  }

  unsigned packed = (static_cast<unsigned>(listId_) << 16) | kPno;
  r = vinStart_(packed, 0, devId_, 0, 0);
  if (r != 0) {
    logf("microphone: Sound VoiceIn_Start failed: %d", r);
    if (listId_ != 0) {
      vinStop_(listId_, devId_, 0, 0);
    }
    listId_ = 0;
    disableEcnrIfOurs();
    return false;
  }

  recordingId_ = listId_;
  startedAt_ = std::chrono::steady_clock::now();
  logi("microphone: Sound VoiceIn capture started (list=%u dev=%u, "
       "16 kHz mono s16, %dx%zu B, ECNR %s)",
       (unsigned)listId_, devId_, kBufCount, kBufBytes,
       ecnrEnabledByUs_ ? "on" : "off");
  return true;
}

void SoundVoiceIn::doStopCapture() {
  if (listId_ != 0) {
    int r = vinStop_(listId_, devId_, 0, 0);
    vlogf("microphone: Sound VoiceIn_Stop -> %d", r);
    listId_ = 0;
  }
  vlogf("microphone: Sound VoiceIn captured %lu frames", frames_);
  frames_ = 0;
  disableEcnrIfOurs();
  drainRx();
}

void SoundVoiceIn::pollMessages(const FrameCallback &callback) {
  uint8_t rbuf[kRingBytes];
  for (int n = 0; n < 64; ++n) {
    int rr = rcv_(kPno, (unsigned short)sizeof(rbuf), rbuf, 1);
    if (rr != 1) {
      break;
    }
    unsigned short cmd = (unsigned short)(rbuf[8] | (rbuf[9] << 8));
    if (cmd != 0xbe01u || lost_) {
      /* 0xbe02 / ECNR notices (0xdf01/0xdf02) are not PCM. */
      continue;
    }
    unsigned short lid = (unsigned short)(rbuf[0x10] | (rbuf[0x11] << 8));
    unsigned short bid = (unsigned short)(rbuf[0x12] | (rbuf[0x13] << 8));
    if (curIndex_ < 0 || curIndex_ >= kBufCount || lid != listId_ ||
        bid != bufIds_[curIndex_]) {
      if (mismatchLogs_++ < 3) {
        logf("microphone: Sound VoiceIn mismatch list=0x%04x/0x%04x "
             "buf=0x%04x idx=%d expect=0x%04x",
             lid, (unsigned)listId_, bid, curIndex_,
             (curIndex_ >= 0 && curIndex_ < kBufCount)
                 ? (unsigned)bufIds_[curIndex_]
                 : 0xffffu);
      }
      continue;
    }
    int idx = curIndex_;
    /* All buffers hold 0.4 s.  After a longer gap they were full, or another
     * program has opened a recording and they came back unused.  Either way the
     * recording is over, and a buffer added now would go into the other's. */
    const auto now = std::chrono::steady_clock::now();
    if (frames_ > 0 &&
        now - lastFrameAt_ > std::chrono::milliseconds(20 * kBufCount)) {
      logf("microphone: Sound VoiceIn recording %u ended after a gap",
           (unsigned)listId_);
      lost_ = true;
      continue;
    }
    lastFrameAt_ = now;
    if (callback) {
      callback(buffers_[idx], kBufBytes);
    }
    if (++frames_ == 1) {
      vlogf("microphone: Sound VoiceIn first frame (%zu bytes)", kBufBytes);
    }
    VinDesc desc;
    desc.type = 1;
    desc.reserved = 0;
    desc.buffer = buffers_[idx];
    desc.size = (unsigned)kBufBytes;
    /* Not into listId_: it must stay ours, VoiceIn_Stop would end the other. */
    unsigned short list = listId_;
    int r = add_(kPno, &desc, &list, &bufIds_[idx], devId_, kRate, kFmtPacked,
                 0, 0);
    if (r != 0 || list != listId_) {
      logf("microphone: Sound VoiceIn recording %u ended (re-add[%d] -> %d, "
           "list %u)",
           (unsigned)listId_, idx, r, (unsigned)list);
      lost_ = true;
    }
    curIndex_ = (idx + 1) % kBufCount;
  }
}

namespace openentune {

/*
 * Microphone capture (platform side).  The Android Auto / CarPlay app asks
 * the daemon to open a 16 kHz mono S16LE capture stream; frames are delivered
 * as 20 ms chunks to the active connection.  Source selection mirrors the
 * historical aa-app switches:
 *   default              Sound.exe VoiceIn/ECNR capture (Sound service)
 *   AA_MIC_RAW=1         bypass Sound and read ALSA capture directly
 *   AA_MIC_ECNR=0        keep Sound VoiceIn but do not enable ECNR
 *   AA_MIC_FILE=<path>   stream raw 16 kHz mono S16LE PCM from a file
 *   AA_MIC_FILE_LOOP=1   loop the file instead of silence after EOF
 *   AA_MIC_DEVICE=...    ALSA device: "preferred" or "card,dev"
 *
 * With none of these set, a source that delivers only silence is replaced by
 * the next one of kSources (see watchLoop); the log has the level of each.
 */
class MicCapture {
 public:
  using FrameCallback = std::function<void(const uint8_t *, size_t)>;

  MicCapture() = default;
  ~MicCapture() {
    stop();
    delete voiceIn_;
    voiceIn_ = nullptr;
  }

  const SoundVoiceIn *voiceIn() const { return voiceIn_; }

  bool start(FrameCallback callback, int *status) {
    stop();
    callback_ = std::move(callback);
    useVoiceIn_ = false;
    useFile_ = false;
    loopFile_ = false;
    fileFd_ = -1;
    pcm_ = nullptr;
    pcmFd_ = -1;

    if (!envSet("AA_MIC_FILE") && !envSet("AA_MIC_RAW") &&
        !envSet("AA_MIC_ECNR") && !envSet("AA_MIC_DEVICE")) {
      return startWatched(status);
    }

    const char *filePath = getenv("AA_MIC_FILE");
    if ((filePath == nullptr || *filePath == '\0') &&
        getenv("AA_MIC_RAW") == nullptr) {
      if (voiceIn_->startCapture([this](const uint8_t *data, size_t bytes) {
            deliver(data, bytes);
          })) {
        useVoiceIn_ = true;
        if (status != nullptr) *status = 0;
        return true;
      }
      logf("microphone: Sound VoiceIn unavailable; falling back to raw ALSA");
    }

    if (filePath != nullptr && *filePath != '\0') {
      fileFd_ = ::open(filePath, O_RDONLY);
      if (fileFd_ < 0) {
        logf("microphone: cannot open AA_MIC_FILE '%s': errno %d", filePath,
             errno);
        if (status != nullptr) *status = 1;
        return false;
      }
      useFile_ = true;
      loopFile_ = getenv("AA_MIC_FILE_LOOP") != nullptr;
      vlogf("microphone: capture source file '%s'%s", filePath,
           loopFile_ ? " (loop)" : "");
    } else {
      card_ = 0;
      dev_ = 0;
      usePreferred_ = false;
      if (!parseDevice() || !openAlsa()) {
        if (status != nullptr) *status = 1;
        return false;
      }
    }

    captureStop_.store(false);
    try {
      captureThread_ = std::thread([this]() { captureLoop(); });
    } catch (const std::exception &e) {
      logf("microphone: capture thread failed: %s", e.what());
      closeResources();
      if (status != nullptr) *status = 1;
      return false;
    }
    if (status != nullptr) *status = 0;
    return true;
  }

  void stop() {
    {
      std::lock_guard<std::mutex> lock(watchMutex_);
      watchStop_ = true;
    }
    watchCv_.notify_all();
    if (watchThread_.joinable()) watchThread_.join();
    stopSource();
    callback_ = nullptr;
  }

 private:
  struct Source {
    const char *name;
    bool voiceIn;
    bool ecnr;
    int card, dev;
  };
  static constexpr int kSourceCount = 4;
  static const Source &source(int i) {
    static const Source kSources[kSourceCount] = {
        {"Sound with echo cancelling", true, true, 0, 0},
        {"Sound without echo cancelling", true, false, 0, 0},
        {"card 0 dev 0", false, false, 0, 0},
        {"card 0 dev 1", false, false, 0, 1},
    };
    return kSources[i];
  }
  /* A live microphone is above this even in a quiet car, unless noise
   * reduction removes it; silence on DA01 was at most 1. */
  static constexpr int kSilentPeak = 32;
  static constexpr unsigned kFirstWindow = 200; /* frames of 20 ms */
  static constexpr unsigned kNextWindow = 150;
  static constexpr int kNoFramesMs = 7000; /* after SoundVoiceIn's restarts */

  static bool envSet(const char *name) {
    const char *v = getenv(name);
    return v != nullptr && *v != '\0';
  }

  void stopSource() {
    if (useVoiceIn_) {
      useVoiceIn_ = false;
      voiceIn_->stopCapture();
    }
    captureStop_.store(true);
    if (captureThread_.joinable()) captureThread_.join();
    closeResources();
  }

  bool startSource(const Source &src) {
    frameCount_.store(0);
    peak_.store(0);
    if (src.voiceIn) {
      useVoiceIn_ = voiceIn_->startCapture(
          [this](const uint8_t *data, size_t bytes) { deliver(data, bytes); },
          src.ecnr);
      return useVoiceIn_;
    }
    card_ = src.card;
    dev_ = src.dev;
    usePreferred_ = false;
    if (!openAlsa()) return false;
    captureStop_.store(false);
    try {
      captureThread_ = std::thread([this]() { captureLoop(); });
    } catch (const std::exception &e) {
      logf("microphone: capture thread failed: %s", e.what());
      closeResources();
      return false;
    }
    return true;
  }

  bool startWatched(int *status) {
    int at = sourceIndex_;
    bool ok = false;
    for (int i = 0; i < kSourceCount && !ok; ++i) {
      at = (sourceIndex_ + i) % kSourceCount;
      ok = startSource(source(at));
      if (!ok) logf("microphone: %s: not available", source(at).name);
    }
    if (status != nullptr) *status = ok ? 0 : 1;
    if (!ok) return false;
    watchStop_ = false;
    try {
      watchThread_ = std::thread([this, at]() { watchLoop(at); });
    } catch (const std::exception &e) {
      logf("microphone: watch thread failed: %s", e.what()); /* unwatched */
    }
    return true;
  }

  /* true: stop() was called */
  bool watchWait(int ms) {
    std::unique_lock<std::mutex> lock(watchMutex_);
    return watchCv_.wait_for(lock, std::chrono::milliseconds(ms),
                             [this]() { return watchStop_; });
  }

  /* Stay with the first source that is not silent and begin with it next
   * time.  If all are, go back to the one of the start until the next call. */
  void watchLoop(const int first) {
    for (int i = 0; i < kSourceCount; ++i) {
      const int at = (first + i) % kSourceCount;
      if (i > 0) {
        stopSource();
        if (!startSource(source(at))) {
          logf("microphone: %s: not available", source(at).name);
          if (watchWait(1)) return;
          continue;
        }
      }
      const unsigned window = i == 0 ? kFirstWindow : kNextWindow;
      const auto began = std::chrono::steady_clock::now();
      bool heard = false;
      for (;;) {
        if (watchWait(100)) return;
        const unsigned frames = frameCount_.load();
        heard = peak_.load() > kSilentPeak;
        if (heard || frames >= window) break;
        if (frames == 0 && std::chrono::steady_clock::now() - began >
                               std::chrono::milliseconds(kNoFramesMs)) {
          break;
        }
        if (std::chrono::steady_clock::now() - began >
            std::chrono::milliseconds(2 * kNoFramesMs)) {
          break;
        }
      }
      logf("microphone: %s: %s (peak %d after %u frames)", source(at).name,
           heard ? "sound" : "silent", peak_.load(), frameCount_.load());
      if (heard) {
        sourceIndex_ = at;
        return;
      }
    }
    logf("microphone: every source is silent; back to %s", source(first).name);
    stopSource();
    if (!startSource(source(first)))
      logf("microphone: %s: not available", source(first).name);
  }

  bool parseDevice() {
    const char *env = getenv("AA_MIC_DEVICE");
    if (env == nullptr || *env == '\0') {
      return true;
    }
    if (strcmp(env, "preferred") == 0) {
      usePreferred_ = true;
      return true;
    }
    int card = 0, dev = 0;
    if (sscanf(env, "%d,%d", &card, &dev) == 2 && card >= 0 && dev >= 0) {
      card_ = card;
      dev_ = dev;
      return true;
    }
    logf("microphone: bad AA_MIC_DEVICE='%s' (expected preferred or card,dev)",
         env);
    return false;
  }

  bool openAlsa() {
    snd_pcm_t *pcm = nullptr;
    int card = card_;
    int dev = dev_;
    errno = 0;
    int r = usePreferred_
                ? snd_pcm_open_preferred(&pcm, &card, &dev,
                                         SND_PCM_OPEN_CAPTURE)
                : snd_pcm_open(&pcm, card, dev, SND_PCM_OPEN_CAPTURE);
    if (r < 0) {
      logf("microphone: capture open card=%d dev=%d failed: %s (%d)", card,
           dev, snd_strerror(r), r);
      return false;
    }
    snd_pcm_plugin_set_disable(pcm, PLUGIN_DISABLE_MMAP);
    snd_pcm_channel_info_t ci;
    memset(&ci, 0, sizeof(ci));
    ci.channel = SND_PCM_CHANNEL_CAPTURE;
    r = snd_pcm_plugin_info(pcm, &ci);
    if (r < 0) {
      logf("microphone: plugin_info failed: %s (%d)", snd_strerror(r), r);
      snd_pcm_close(pcm);
      return false;
    }
    vlogf("microphone: card %d dev %d: %d to %d Hz, %d to %d channels", card,
         dev, ci.min_rate, ci.max_rate, ci.min_voices, ci.max_voices);
    const int rate = 16000;
    /* The microphone can be on either channel; alsaLoop takes the louder. */
    const int voices = ci.max_voices >= 2 ? 2 : 1;
    const int frameBytes = voices * 2;
    int frag = rate * frameBytes * 20 / 1000;
    if (ci.min_fragment_size > 0 && frag < ci.min_fragment_size) {
      frag = ci.min_fragment_size;
    }
    if (ci.max_fragment_size > 0 && frag > ci.max_fragment_size) {
      frag = ci.max_fragment_size;
    }
    if (frag < frameBytes) frag = frameBytes;
    frag -= frag % frameBytes;
    if (frag < frameBytes) frag = frameBytes;
    snd_pcm_channel_params_t params;
    memset(&params, 0, sizeof(params));
    params.channel = SND_PCM_CHANNEL_CAPTURE;
    params.mode = SND_PCM_MODE_BLOCK;
    params.start_mode = SND_PCM_START_DATA;
    params.stop_mode = SND_PCM_STOP_STOP;
    params.format.interleave = 1;
    params.format.format = SND_PCM_SFMT_S16_LE;
    params.format.rate = rate;
    params.format.voices = voices;
    params.buf.block.frag_size = frag;
    params.buf.block.frags_min = 2;
    params.buf.block.frags_max = 4;
    snprintf(params.sw_mixer_subchn_name,
             sizeof(params.sw_mixer_subchn_name), "openentune-mic");
    r = snd_pcm_plugin_params(pcm, &params);
    if (r < 0) {
      logf("microphone: params failed: %s (%d) why_failed=%u", snd_strerror(r),
           r, (unsigned)params.why_failed);
      snd_pcm_close(pcm);
      return false;
    }
    snd_pcm_channel_setup_t setup;
    memset(&setup, 0, sizeof(setup));
    setup.channel = SND_PCM_CHANNEL_CAPTURE;
    r = snd_pcm_plugin_setup(pcm, &setup);
    if (r < 0) {
      logf("microphone: setup failed: %s (%d)", snd_strerror(r), r);
      snd_pcm_close(pcm);
      return false;
    }
    r = snd_pcm_plugin_prepare(pcm, SND_PCM_CHANNEL_CAPTURE);
    if (r < 0) {
      logf("microphone: prepare failed: %s (%d)", snd_strerror(r), r);
      snd_pcm_close(pcm);
      return false;
    }
    int fd = snd_pcm_file_descriptor(pcm, SND_PCM_CHANNEL_CAPTURE);
    if (fd < 0) {
      logf("microphone: file_descriptor failed: %s (%d)", snd_strerror(fd),
           fd);
      snd_pcm_close(pcm);
      return false;
    }
    pcm_ = pcm;
    pcmFd_ = fd;
    /* Reads must be whole fragments. */
    alsaVoices_ = setup.format.voices == 2 ? 2 : 1;
    alsaFrag_ = setup.buf.block.frag_size > 0 ? setup.buf.block.frag_size : frag;
    card_ = card;
    dev_ = dev;
    vlogf("microphone: opened capture card %d dev %d%s %d Hz %d ch frag %d",
         card, dev, usePreferred_ ? " (preferred)" : "",
         setup.format.rate > 0 ? setup.format.rate : rate,
         setup.format.voices > 0 ? setup.format.voices : voices,
         setup.buf.block.frag_size > 0 ? setup.buf.block.frag_size : frag);
    return true;
  }

  void closeResources() {
    if (pcm_ != nullptr) {
      snd_pcm_plugin_flush(pcm_, SND_PCM_CHANNEL_CAPTURE);
      snd_pcm_close(pcm_);
      pcm_ = nullptr;
      pcmFd_ = -1;
    }
    if (fileFd_ >= 0) {
      ::close(fileFd_);
      fileFd_ = -1;
    }
  }

  void deliver(const uint8_t *data, size_t bytes) {
    auto callback = callback_;
    if (!callback) return;
    const int16_t *samples = reinterpret_cast<const int16_t *>(data);
    int peak = peak_.load();
    for (size_t i = 0; i < bytes / 2; ++i) {
      const int v = samples[i] < 0 ? -(int)samples[i] : samples[i];
      if (v > peak) peak = v;
    }
    peak_.store(peak);
    frameCount_.fetch_add((unsigned)(bytes / kFrameBytes));
    size_t off = 0;
    while (off + kFrameBytes <= bytes) {
      callback(data + off, kFrameBytes);
      off += kFrameBytes;
    }
  }

  void captureLoop() {
    if (useFile_) {
      fileLoop();
    } else {
      alsaLoop();
    }
  }

  void fileLoop() {
    uint8_t frame[kFrameBytes];
    auto next = std::chrono::steady_clock::now();
    while (!captureStop_.load()) {
      memset(frame, 0, sizeof(frame));
      if (fileFd_ >= 0) {
        ssize_t n = ::read(fileFd_, frame, kFrameBytes);
        if (n == 0 && loopFile_) {
          ::lseek(fileFd_, 0, SEEK_SET);
          n = ::read(fileFd_, frame, kFrameBytes);
        }
        if (n < 0 && errno != EINTR) {
          logf("microphone: file read failed: errno %d", errno);
          break;
        }
      }
      deliver(frame, kFrameBytes);
      next += std::chrono::milliseconds(20);
      auto now = std::chrono::steady_clock::now();
      if (next < now) next = now;
      while (!captureStop_.load()) {
        auto now = std::chrono::steady_clock::now();
        if (now >= next) break;
        auto remaining = next - now;
        if (remaining > std::chrono::milliseconds(5)) {
          remaining = std::chrono::milliseconds(5);
        }
        std::this_thread::sleep_for(remaining);
      }
    }
  }

  void alsaLoop() {
    std::vector<uint8_t> raw((size_t)alsaFrag_);
    std::vector<int16_t> mono;
    int peaks[2] = {0, 0};
    while (!captureStop_.load()) {
      fd_set rfds;
      FD_ZERO(&rfds);
      FD_SET(pcmFd_, &rfds);
      struct timeval tv;
      tv.tv_sec = 0;
      tv.tv_usec = 20000;
      int sel = select(pcmFd_ + 1, &rfds, nullptr, nullptr, &tv);
      if (sel < 0) {
        if (errno == EINTR) continue;
        logf("microphone: capture select failed: errno %d", errno);
        break;
      }
      if (sel == 0) continue;
      ssize_t n = snd_pcm_plugin_read(pcm_, raw.data(), raw.size());
      if (n > 0) {
        const int16_t *in = reinterpret_cast<const int16_t *>(raw.data());
        const size_t count = (size_t)n / 2 / (size_t)alsaVoices_;
        for (size_t i = 0; i < count * (size_t)alsaVoices_; ++i) {
          const int v = in[i] < 0 ? -(int)in[i] : in[i];
          int &p = peaks[i % (size_t)alsaVoices_];
          if (v > p) p = v;
        }
        const size_t ch = alsaVoices_ == 2 && peaks[1] > peaks[0] ? 1 : 0;
        for (size_t i = 0; i < count; ++i)
          mono.push_back(in[i * (size_t)alsaVoices_ + ch]);
        const size_t whole = mono.size() * 2 / kFrameBytes * kFrameBytes;
        if (whole > 0) {
          deliver(reinterpret_cast<const uint8_t *>(mono.data()), whole);
          mono.erase(mono.begin(), mono.begin() + (ptrdiff_t)(whole / 2));
        }
      } else if (n < 0 && errno != EAGAIN && errno != EINTR) {
        const int err = errno;
        snd_pcm_channel_status_t status;
        memset(&status, 0, sizeof(status));
        status.channel = SND_PCM_CHANNEL_CAPTURE;
        snd_pcm_plugin_status(pcm_, &status);
        logf("microphone: capture read failed: errno %d status %d overrun %d",
             err, status.status, status.overrun);
        break;
      }
    }
    vlogf("microphone: card %d dev %d: channel peaks %d %d", card_, dev_,
         peaks[0], peaks[1]);
  }

  FrameCallback callback_;
  SoundVoiceIn *voiceIn_ = new SoundVoiceIn();
  bool useFile_ = false;
  bool loopFile_ = false;
  bool useVoiceIn_ = false;
  bool usePreferred_ = false;
  int card_ = 0;
  int dev_ = 0;
  int fileFd_ = -1;
  snd_pcm_t *pcm_ = nullptr;
  int pcmFd_ = -1;
  std::thread captureThread_;
  std::atomic<bool> captureStop_{false};
  int alsaVoices_ = 1;
  int alsaFrag_ = (int)kFrameBytes;
  std::atomic<unsigned> frameCount_{0};
  std::atomic<int> peak_{0}; /* since the source was started */
  /* stop() joins the watch thread before it touches the source itself. */
  std::thread watchThread_;
  std::mutex watchMutex_;
  std::condition_variable watchCv_;
  bool watchStop_ = false;
  int sourceIndex_ = 0; /* begin with this one */
};

struct MicCaptureService::Impl {
  MicCapture mic;
};

MicCaptureService::MicCaptureService() : impl_(new Impl()) {}
MicCaptureService::~MicCaptureService() { stop(); }

bool MicCaptureService::start(FrameCallback callback, int *status) {
  return impl_->mic.start(std::move(callback), status);
}

bool MicCaptureService::lost() const { return impl_->mic.voiceIn()->lost(); }
unsigned MicCaptureService::recordingId() const {
  return impl_->mic.voiceIn()->recordingId();
}

void MicCaptureService::stop() { impl_->mic.stop(); }

}  // namespace openentune
