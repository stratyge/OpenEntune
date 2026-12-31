/* cp-app: platform microphone PCM -> AirPlay RTP/ChaCha20-Poly1305 to the iPhone.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#include "media/mic/MicSender.hpp"

#include <algorithm>
#include <cstring>

#include "crypto/Crypto.h"
#include "media/audio/Swap16.h"
#include "util/Log.hpp"
#include "util/Profile.hpp"

namespace openentune {
namespace carplay {

MicSender::~MicSender() { stop(); }

bool MicSender::start(const net_addr &to, const unsigned char key[32],
                      int codec, int rate, int channels, int payloadType,
                      int framesPerPacket) {
  std::lock_guard<std::mutex> lock(mu_);
  if (running_) return true;
  if (codec != 1 || channels < 1 || channels > 2 || rate < 8000 ||
      rate > 48000)
    return false;
  to_ = to;
  std::memcpy(key_, key, 32);
  codec_ = codec;
  rate_ = rate;
  channels_ = channels;
  payloadType_ = payloadType;
  perPacket_ = framesPerPacket > 0 ? (unsigned)framesPerPacket
                                   : (unsigned)(rate / 50);
  if (perPacket_ < 1 || perPacket_ > 2048) perPacket_ = (unsigned)(rate / 50);
  seq_ = 0;
  timestamp_ = 0;
  counter_ = 0;
  level_ = Level();
  pendingN_ = 0;
  prof_ = cpProfileEnabled();
  profFrames_ = profPackets_ = profBytes_ = 0;
  profFeedNs_ = profAeadNs_ = profSendNs_ = 0;
  profLastMs_ = 0;
  resample_ = rate_ != 16000 && hqrs_init(&hq_, 16000, (unsigned)rate_) == 0;
  fd_ = net_udp(0, 0);
  if (fd_ < 0) {
    cpLog("mic: no UDP socket");
    return false;
  }
  running_ = true;
  cpLogv("mic: sending %d Hz %d ch, payload type %d, %u frames/packet%s",
        rate_, channels_, payloadType_, perPacket_,
        resample_ ? ", resampled from 16 kHz" : "");
  return true;
}

void MicSender::stop() {
  std::lock_guard<std::mutex> lock(mu_);
  if (running_)
    cpLogv("mic: ended after %llu packets, %s", (unsigned long long)counter_,
           level_.text().c_str());
  running_ = false;
  if (fd_ >= 0) {
    net_close(fd_);
    fd_ = -1;
  }
  pendingN_ = 0;
}

void MicSender::emit(void *ctx, int l, int r) {
  (void)r;
  auto *e = static_cast<EmitCtx *>(ctx);
  e->self->packetizeSample(l);
}

void MicSender::packetizeSample(int sample) {
  if (!running_) return;
  const int16_t v = (int16_t)std::max(-32768, std::min(32767, sample));
  for (int c = 0; c < channels_; ++c) {
    if (pendingN_ < sizeof(pending_) / sizeof(pending_[0]))
      pending_[pendingN_++] = v;
  }
  if (pendingN_ >= perPacket_ * (unsigned)channels_) sendPacket();
}

void MicSender::sendPacket() {
  if (!running_ || pendingN_ < perPacket_ * (unsigned)channels_) return;
  unsigned char wire[12 + 2048 * 2 * 2 + 16 + 8];
  const unsigned bytes = perPacket_ * 2u * (unsigned)channels_;
  unsigned char *body = wire + 12;
  // Platform PCM is little-endian S16; CarPlay wants big-endian.
  cp_swap16(reinterpret_cast<const uint8_t *>(pending_), body, bytes);
  wire[0] = 0x80;
  wire[1] = (unsigned char)(payloadType_ & 0x7f);
  put16(wire + 2, seq_++ & 0xffff);
  put32(wire + 4, timestamp_);
  memset(wire + 8, 0, 4);
  unsigned char nonce[12];
  nonce_counter(nonce, counter_);
  uint64_t t0 = prof_ ? cpThreadCpuNs() : 0;
  aead_seal(key_, nonce, wire + 4, 8, body, bytes, body);
  uint64_t t1 = prof_ ? cpThreadCpuNs() : 0;
  put64le(wire + 12 + bytes + 16, counter_);
  net_sendto(fd_, wire, (int)(12 + bytes + 16 + 8), &to_);
  if (prof_) {
    uint64_t t2 = cpThreadCpuNs();
    profPackets_++;
    profBytes_ += bytes;
    profAeadNs_ += t1 - t0;
    profSendNs_ += t2 - t1;
  }
  ++counter_;
  timestamp_ += perPacket_;
  pendingN_ -= perPacket_ * (unsigned)channels_;
  if (pendingN_)
    memmove(pending_, pending_ + perPacket_ * (unsigned)channels_,
            pendingN_ * sizeof(pending_[0]));
}

void MicSender::feed(const uint8_t *data, size_t size) {
  std::lock_guard<std::mutex> lock(mu_);
  if (!running_ || !data || size < 2) return;
  const unsigned frames = (unsigned)(size / 2);
  const int16_t *samples = reinterpret_cast<const int16_t *>(data);
  level_.add(samples, frames);
  uint64_t t0 = prof_ ? cpThreadCpuNs() : 0;
  for (unsigned i = 0; i < frames; ++i) {
    if (resample_) {
      hqrs_push(&hq_, samples[i], samples[i], &MicSender::emit, &emitCtx_);
    } else {
      packetizeSample(samples[i]);
    }
  }
  if (prof_) {
    uint64_t t1 = cpThreadCpuNs();
    profFrames_ += frames;
    profFeedNs_ += t1 - t0;
    int64_t nowMs = ms_now();
    if (profLastMs_ == 0) profLastMs_ = nowMs;
    if (nowMs - profLastMs_ >= 5000) {
      cpLog("cp-profile: mic frames=%llu pkts=%llu bytes=%llu feed=%.1fms "
            "aead=%.1fms send=%.1fms",
            (unsigned long long)profFrames_,
            (unsigned long long)profPackets_,
            (unsigned long long)profBytes_,
            cpNsToMs(profFeedNs_), cpNsToMs(profAeadNs_),
            cpNsToMs(profSendNs_));
      cpProfileFlush();
      profFrames_ = profPackets_ = profBytes_ = 0;
      profFeedNs_ = profAeadNs_ = profSendNs_ = 0;
      profLastMs_ = nowMs;
    }
  }
}

}  // namespace carplay
}  // namespace openentune
