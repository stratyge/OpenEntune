/* cp-app: PlatformClient bridge for the Entune 2.0 shared platform daemon.
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * cp-app is a projection client like aa-app: video, audio, microphone and
 * touch/focus are owned by openentuned.  This module is the only place in
 * cp-app that talks the OpenEntune AF_UNIX IPC protocol.
 */
#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>

#include "openentune/PlatformClient.hpp"

namespace openentune {
namespace carplay {

class PlatformBridge {
 public:
  using TouchCallback = std::function<void(int x, int y, int action)>;
  using FocusCallback = std::function<void(bool projected)>;
  using ParkedModeCallback = std::function<void(bool enabled)>;
  using DisconnectCallback = std::function<void()>;

  PlatformBridge() = default;
  ~PlatformBridge();

  PlatformBridge(const PlatformBridge &) = delete;
  PlatformBridge &operator=(const PlatformBridge &) = delete;

  bool connect(int timeoutMs = 3000);
  void close();
  bool connected() const { return platform_.connected(); }

  void setTouchCallback(TouchCallback cb);
  void setFocusCallback(FocusCallback cb);
  void setParkedModeCallback(ParkedModeCallback cb);
  void setDisconnectCallback(DisconnectCallback cb);
  void setMicCallback(openentune::PlatformClient::MicDataCallback cb);

  // Platform menu "parked mode" setting, owned by openentuned and persisted
  // under /fs/sd0/p6/openentune/openentune.conf.  Available for CarPlay parked
  // behavior later.
  bool parkedMode() const { return platform_.parkedMode(); }

  // Video: compressed H.264 access units / configuration, decoded and
  // presented by openentuned's shared QNX Screen pipeline.
  uint32_t sendVideoConfig(const uint8_t *data, size_t size);
  uint32_t sendVideoFrame(const uint8_t *data, size_t size,
                          uint64_t timestamp);
  // Wait until openentuned has decoded all but maxWaiting of the packets sent.
  // False on timeout.
  bool waitVideoDecoded(uint32_t maxWaiting, int timeoutMs);
  uint32_t videoControl(uint32_t kind);
  bool waitVideoControl(uint32_t seq, int timeoutMs = 2000);

  // Audio: interleaved little-endian S16 PCM to the shared ALSA path.
  void sendAudio(uint32_t stream, uint32_t rate, uint32_t channels,
                 const uint8_t *data, size_t size);
  void resetAudio(uint32_t stream);

  // Microphone: shared Sound.exe/ECNR capture path.
  int micOpen(int timeoutMs = 3000);
  void micClose();

  // Touch/focus: physical touch takeover/restore and key focus stay in the
  // daemon; cp-app only requests touch and translates events to AirPlay.
  uint32_t touchAttach(bool wait = false, int timeoutMs = 1000);
  bool touchDetach(int timeoutMs = 1000);
  void sendProjectionState(bool active);

 private:
  uint32_t noteVideoSent(uint32_t id);

  std::mutex videoMutex_;
  std::condition_variable videoCv_;
  uint32_t videoSent_ = 0;
  uint32_t videoDone_ = 0;
  openentune::PlatformClient platform_;
};

}  // namespace carplay
}  // namespace openentune
