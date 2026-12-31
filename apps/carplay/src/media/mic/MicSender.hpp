/* cp-app: platform microphone PCM -> AirPlay RTP/ChaCha20-Poly1305 to the iPhone.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#pragma once

#include <cstdint>
#include <mutex>
#include <vector>

#include "core/Compat.h"
#include "media/audio/HqResample.h"
#include "media/audio/Level.hpp"
#include "net/Net.h"

namespace openentune {
namespace carplay {

class MicSender {
 public:
  MicSender() = default;
  ~MicSender();

  MicSender(const MicSender &) = delete;
  MicSender &operator=(const MicSender &) = delete;

  // input PCM from PlatformBridge is 16 kHz mono S16 LE.
  bool start(const net_addr &to, const unsigned char key[32], int codec,
             int rate, int channels, int payloadType, int framesPerPacket);
  void stop();

  // Called from PlatformBridge's microphone callback.
  void feed(const uint8_t *data, size_t size);

 private:
  void packetizeSample(int sample);
  void sendPacket();

  std::mutex mu_;
  int fd_ = -1;
  net_addr to_{};
  unsigned char key_[32] = {};
  int codec_ = 0;
  int rate_ = 16000;
  int channels_ = 1;
  int payloadType_ = 100;
  unsigned perPacket_ = 320;
  unsigned seq_ = 0;
  uint32_t timestamp_ = 0;
  uint64_t counter_ = 0;
  Level level_;
  int16_t pending_[4096] = {};
  unsigned pendingN_ = 0;
  bool resample_ = false;
  hqrs hq_{};
  bool running_ = false;
  bool prof_ = false;
  uint64_t profFrames_ = 0, profPackets_ = 0, profBytes_ = 0;
  uint64_t profFeedNs_ = 0, profAeadNs_ = 0, profSendNs_ = 0;
  int64_t profLastMs_ = 0;
  struct EmitCtx {
    MicSender *self;
  } emitCtx_{this};
  static void emit(void *ctx, int l, int r);
};

}  // namespace carplay
}  // namespace openentune
