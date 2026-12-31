/* cp-app: AirPlay screen stream receiver (stream 110) -> PlatformBridge H.264.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "media/video/H264.hpp"

namespace openentune {
namespace carplay {

class PlatformBridge;

class VideoReceiver {
 public:
  explicit VideoReceiver(PlatformBridge &platform);
  ~VideoReceiver();

  VideoReceiver(const VideoReceiver &) = delete;
  VideoReceiver &operator=(const VideoReceiver &) = delete;

  // Callback asks the iPhone for a key frame (idle screen / focus return).
  void setKeyFrameRequest(std::function<void()> cb) {
    keyFrameRequest_ = std::move(cb);
  }
  void setKey(const unsigned char key[32]);

  bool start(unsigned short *port);
  void stop();

 private:
  void run();
  bool handleMessage(unsigned char *body, unsigned size, unsigned opcode);
  void requestKeyFrame();

  PlatformBridge &platform_;
  std::mutex mutex_;
  int listen_ = -1;
  std::thread thread_;
  std::atomic<bool> stop_{false};
  std::function<void()> keyFrameRequest_;
  unsigned char key_[32] = {};
  bool hasKey_ = false;
  AvcConfig config_;
  uint64_t counter_ = 0;
  int64_t lastFrameMs_ = 0;
  int64_t lastKeyRequestMs_ = 0;
  unsigned char header_[128];
  std::vector<unsigned char> body_;
  std::vector<uint8_t> plain_;
  std::vector<uint8_t> annexb_;
  bool stalled_ = false;  // logged once
  bool prof_ = false;
  uint64_t profFrames_ = 0, profBytes_ = 0;
  uint64_t profAeadNs_ = 0, profConvertNs_ = 0, profSendNs_ = 0;
  int64_t profLastReportMs_ = 0;
};

}  // namespace carplay
}  // namespace openentune
