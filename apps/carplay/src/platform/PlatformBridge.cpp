/* cp-app: PlatformClient bridge for the Entune 2.0 shared platform daemon.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#include "platform/PlatformBridge.hpp"

#include <chrono>

#include "openentune/IpcProtocol.hpp"

namespace openentune {
namespace carplay {

using namespace openentune::ipc;

PlatformBridge::~PlatformBridge() { close(); }

bool PlatformBridge::connect(int timeoutMs) {
  platform_.setVideoDoneCallback([this](uint32_t id) {
    std::lock_guard<std::mutex> lock(videoMutex_);
    videoDone_ = id;
    videoCv_.notify_all();
  });
  return platform_.connect("cp-app", timeoutMs);
}

void PlatformBridge::close() { platform_.close(); }

void PlatformBridge::setTouchCallback(TouchCallback cb) {
  platform_.setTouchCallback(std::move(cb));
}

void PlatformBridge::setFocusCallback(FocusCallback cb) {
  platform_.setFocusCallback(std::move(cb));
}

void PlatformBridge::setParkedModeCallback(ParkedModeCallback cb) {
  platform_.setParkedModeCallback(std::move(cb));
}

void PlatformBridge::setDisconnectCallback(DisconnectCallback cb) {
  platform_.setDisconnectCallback(std::move(cb));
}

void PlatformBridge::setMicCallback(
    openentune::PlatformClient::MicDataCallback cb) {
  platform_.setMicCallback(std::move(cb));
}

uint32_t PlatformBridge::sendVideoConfig(const uint8_t *data, size_t size) {
  return noteVideoSent(platform_.sendVideoPacket(VideoConfig, 0, data, size));
}

uint32_t PlatformBridge::noteVideoSent(uint32_t id) {
  if (id != 0) {
    std::lock_guard<std::mutex> lock(videoMutex_);
    videoSent_ = id;
  }
  return id;
}

bool PlatformBridge::waitVideoDecoded(uint32_t maxWaiting, int timeoutMs) {
  std::unique_lock<std::mutex> lock(videoMutex_);
  // Signed: the reply for a packet can arrive before its id is noted here.
  return videoCv_.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&]() {
    return !platform_.connected() ||
           (int32_t)(videoSent_ - videoDone_) <= (int32_t)maxWaiting;
  });
}

uint32_t PlatformBridge::sendVideoFrame(const uint8_t *data, size_t size,
                                        uint64_t timestamp) {
  return noteVideoSent(
      platform_.sendVideoPacket(VideoFrame, timestamp, data, size));
}

uint32_t PlatformBridge::videoControl(uint32_t kind) {
  return platform_.videoControl(kind);
}

bool PlatformBridge::waitVideoControl(uint32_t seq, int timeoutMs) {
  return platform_.waitVideoControl(seq, timeoutMs);
}

void PlatformBridge::sendAudio(uint32_t stream, uint32_t rate,
                               uint32_t channels, const uint8_t *data,
                               size_t size) {
  platform_.sendAudio(stream, rate, channels, data, size);
}

void PlatformBridge::resetAudio(uint32_t stream) {
  platform_.resetAudio(stream);
}

int PlatformBridge::micOpen(int timeoutMs) {
  return platform_.micOpen(timeoutMs);
}

void PlatformBridge::micClose() { platform_.micClose(); }

uint32_t PlatformBridge::touchAttach(bool wait, int timeoutMs) {
  return platform_.touchAttach(wait, timeoutMs);
}

bool PlatformBridge::touchDetach(int timeoutMs) {
  return platform_.touchDetach(timeoutMs);
}

void PlatformBridge::sendProjectionState(bool active) {
  platform_.sendProjectionState(active);
}

}  // namespace carplay
}  // namespace openentune
