/* cp-app: projection session orchestration for wired CarPlay.
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * The session connects to openentuned as a PlatformClient, starts the
 * AirPlay receiver with media/input hooks, and keeps the platform session
 * alive until signalled or disconnected.  USB enumeration / lockdown / iAP2
 * start-up will call into the same stack once the raw usbdi transport is
 * attached.
 */
#include "session/Session.hpp"

#include <chrono>
#include <thread>

#include "core/Compat.h"
#include "iap2/Iap2.h"
#include "input/TouchInput.hpp"
#include "lockdown/Lockdown.h"
#include "media/audio/AudioReceiver.hpp"
#include "media/mic/MicSender.hpp"
#include "media/video/VideoReceiver.hpp"
#include "mfi/MfiChip.h"
#include "openentune/IpcProtocol.hpp"
#include "platform/PlatformBridge.hpp"
#include "transport/UsbLink.hpp"
#include "util/Log.hpp"

namespace openentune {
namespace carplay {

namespace {

int iap2WriteThunk(void *ctx, const unsigned char *b, unsigned n) {
  return stream_write(static_cast<struct stream *>(ctx), b, n);
}

int iap2ReadThunk(void *ctx, unsigned char *b, unsigned n, unsigned ms) {
  return stream_read_some(static_cast<struct stream *>(ctx), b, n, ms);
}

}  // namespace

Session::Session(PlatformBridge &platform)
    : platform_(platform),
      video_(new VideoReceiver(platform)),
      audio_(new AudioReceiver(platform)),
      mic_(new MicSender()),
      touch_(new TouchInput(platform)) {}

Session::~Session() = default;

int Session::hookStreamOpen(void *ctx, int type, const char *audioType,
                            unsigned long long format,
                            unsigned long long connection,
                            const unsigned char key[32],
                            unsigned short *dataPort,
                            unsigned short *controlPort) {
  auto *self = static_cast<Session *>(ctx);
  if (type == 110) {
    self->video_->setKey(key);
    if (!self->video_->start(dataPort)) return -1;
    self->streamActive_.store(true);
    self->activateProjectionVideo();
    return 0;
  }
  if (type >= 100 && type <= 102) {
    return self->audio_->open(type, audioType, format,
                              (unsigned char)connection, key, dataPort,
                              controlPort)
               ? 0
               : -1;
  }
  return -1;
}

void Session::hookStreamControl(void *ctx, int type,
                                unsigned short controlPort) {
  static_cast<Session *>(ctx)->audio_->setControlPort(type, controlPort);
}

void Session::hookStreamClose(void *ctx, int type) {
  auto *self = static_cast<Session *>(ctx);
  if (type == -1) {
    self->video_->stop();
    self->audio_->close(-1);
    self->deactivateProjectionVideo();
  } else if (type == 110) {
    self->video_->stop();
    self->deactivateProjectionVideo();
  } else if (type >= 100 && type <= 102) {
    self->audio_->close(type);
  }
}

int Session::hookMicStart(void *ctx, const net_addr *to,
                          const unsigned char key[32], int codec, int rate,
                          int channels, int payloadType, int framesPerPacket) {
  auto *self = static_cast<Session *>(ctx);
  if (!self->mic_->start(*to, key, codec, rate, channels, payloadType,
                         framesPerPacket))
    return -1;
  // Platform Sound.exe/ECNR capture supplies 16 kHz mono PCM via the callback.
  if (self->platform_.micOpen(3000) != 0) {
    cpLog("mic: platform microphone open failed");
    self->mic_->stop();
    return -1;
  }
  return 0;
}

void Session::hookMicStop(void *ctx) {
  auto *self = static_cast<Session *>(ctx);
  self->mic_->stop();
  self->platform_.micClose();
}

void Session::activateProjectionVideo() {
  bool projected = true;
  {
    std::lock_guard<std::mutex> lock(focusMutex_);
    projected = focusProjected_;
  }
  if (!projected || !platform_.connected()) return;
  platform_.sendProjectionState(true);
  platform_.touchAttach(false, 1000);
}

void Session::deactivateProjectionVideo() {
  if (!streamActive_.exchange(false)) return;
  if (platform_.connected()) {
    platform_.sendProjectionState(false);
    platform_.touchDetach(1000);
  }
}

void Session::focusLoop() {
  for (;;) {
    bool projected = true;
    {
      std::unique_lock<std::mutex> lock(focusMutex_);
      focusCv_.wait(lock, [this]() { return focusQuit_ || focusHave_; });
      if (focusQuit_) break;
      focusHave_ = false;
      projected = focusProjected_;
    }
    if (!platform_.connected()) break;
    cpLogv("focus: %s", projected ? "projected" : "native");
    if (projected) {
      if (!streamActive_.load()) {
        cpLogv("focus: projected before video stream; deferring touch");
        continue;
      }
      const uint32_t seq =
          platform_.videoControl(openentune::ipc::VideoCtrlShow);
      platform_.waitVideoControl(seq, 1500);
      platform_.sendProjectionState(true);
      platform_.touchAttach(false, 1000);
      airplay_key_frame();
    } else {
      /* Restore native touch immediately; hiding the projection window can
       * wait behind queued video frames on the daemon's video worker. */
      platform_.sendProjectionState(false);
      platform_.touchDetach(1000);
      const uint32_t seq =
          platform_.videoControl(openentune::ipc::VideoCtrlHide);
      platform_.waitVideoControl(seq, 1500);
    }
  }
}

int Session::run(std::atomic<bool> &stop) {
  if (stop.load()) return 0;
  if (!platform_.connect(3000)) {
    cpLog("could not connect to openentuned");
    return 1;
  }
  cpLogv("connected to openentuned as cp-app");
  cpCompatInit();
  g_stop = 0;
  if (stop.load()) g_stop = 1;
  if (cp_random_init() != 0) {
    cpLog("could not initialize random generator");
    platform_.close();
    return 1;
  }

  hooks_.ctx = this;
  hooks_.stream_open = &Session::hookStreamOpen;
  hooks_.stream_control = &Session::hookStreamControl;
  hooks_.stream_close = &Session::hookStreamClose;
  hooks_.mic_start = &Session::hookMicStart;
  hooks_.mic_stop = &Session::hookMicStop;

  platform_.setMicCallback(
      [this](const uint8_t *data, size_t size) { mic_->feed(data, size); });
  touch_->setFocusHandler([this](bool projected) {
    {
      std::lock_guard<std::mutex> lock(focusMutex_);
      focusProjected_ = projected;
      focusHave_ = true;
    }
    focusCv_.notify_one();
  });
  touch_->bind();
  focusThread_ = std::thread([this]() { focusLoop(); });
  video_->setKeyFrameRequest([]() { airplay_key_frame(); });
  platform_.setDisconnectCallback([]() {
    cpLog("platform daemon disconnected");
    cp_request_stop();
  });

  /* Keep native touch active while USB handoff / pairing is still pending.
   * Touch is attached from hookStreamOpen() once the AirPlay screen stream
   * actually starts. */

  UsbLink link;
  struct stream *carkit = nullptr;
  bool airplayStarted = false;
  int rc = 0;

  do {
    if (airplay_identity() != 0) {
      cpLog("airplay identity could not be initialized");
      rc = 1;
      break;
    }

    cp_step(STEP_USB, "CarPlay: waiting for the iPhone on USB");
    if (!link.open(60)) {
      if (link.openResult() == -2) {
        cpLog("iPhone is locked; unlock it and reconnect USB");
        rc = 2;
      } else {
        cpLog("wired USB startup failed");
        rc = 1;
      }
      break;
    }
    if (!link.startNcm()) {
      cpLog("NCM/lwIP startup failed");
      rc = 1;
      break;
    }
    if (airplay_start(AIRPLAY_PORT, &hooks_) != 0) {
      cpLog("airplay receiver could not start");
      rc = 1;
      break;
    }
    airplayStarted = true;

    std::string mac = link.macString();
    struct iap2_carplay cp{};
    cp.address = ncm_address();
    cp.port = AIRPLAY_PORT;
    cp.mac = mac.c_str();
    cp.public_key = airplay_public_hex();
    cp.source_version = AIRPLAY_SOURCE_VERSION;
    cp.ncm_interface = link.ncmInterface();
    cp.right_hand_drive = g_opt.right_hand_drive;
    cp.touch_screen = 1;
    cp.start_again = &ncm_start_again;
    cpLogv("CarPlay USB session: address=%s mux_packet=%u ncm_if=%u",
          cp.address ? cp.address : "?", link.muxPacketSize(),
          link.ncmInterface());

    struct mux_io io = link.muxIo();
    cp_step(STEP_PAIRING, "CarPlay: connecting to the iPhone");
    if (carkit_connect(&io, &carkit) != 0 || carkit == nullptr) {
      cpLog("carkit connection failed");
      rc = 1;
      break;
    }
    cpLogv("carkit connected; starting wired iAP2");
    struct iap2_io iap2io{};
    iap2io.write = &iap2WriteThunk;
    iap2io.read = &iap2ReadThunk;
    iap2io.ctx = carkit;
    const int linkRc = iap2_run(&iap2io, &cp, IAP2_WIRED);
    cpLogv("iAP2 link ended (rc=%d, authenticated=%d, carplay_started=%d)",
          linkRc, iap2_authenticated(), iap2_carplay_started());
    if (linkRc != 0 && !g_stop && platform_.connected()) rc = 1;
  } while (false);

  cp_request_stop();
  {
    std::lock_guard<std::mutex> lock(focusMutex_);
    focusQuit_ = true;
  }
  focusCv_.notify_all();
  if (focusThread_.joinable()) focusThread_.join();
  carkit_close();
  if (airplayStarted) airplay_stop();
  mic_->stop();
  platform_.micClose();
  touch_->unbind();
  video_->stop();
  audio_->close(-1);
  if (mfi_failed()) {
    cpLog("MFi chip failed; CarPlay cannot authenticate");
    rc = 3;
  }
  mfi_shutdown();
  link.close();
  streamActive_.store(false);
  platform_.touchDetach();
  platform_.sendProjectionState(false);
  platform_.close();
  if (rc == 0)
    cpLogi("session stopped (rc=%d)", rc);
  else
    cpLog("session stopped (rc=%d)", rc);
  return rc;
}

}  // namespace carplay
}  // namespace openentune
