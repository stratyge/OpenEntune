/* cp-app: AirPlay screen stream receiver (stream 110) -> PlatformBridge H.264.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#include "media/video/VideoReceiver.hpp"

#include <cstring>
#include <vector>

#include "core/Compat.h"
#include "crypto/Crypto.h"
#include "net/Net.h"
#include "platform/PlatformBridge.hpp"
#include "util/Log.hpp"
#include "util/Profile.hpp"

namespace openentune {
namespace carplay {

namespace {
// Packets openentuned may have unfinished before we stop reading from the
// iPhone: one being decoded, and the next is read meanwhile.  Every further one
// adds a frame of lag and does not make decoding faster.
constexpr uint32_t kMaxWaiting = 1;
// Bytes the iPhone may have on the way.  A frame is 3 to 5 KB, so the 64 KB of
// the stack held some 20 frames: over 2 s of lag at 8 frames/s.
constexpr int kWindow = 8 * 1024;
constexpr unsigned char kAud[] = {0, 0, 0, 1, 0x09, 0xf0};
}

VideoReceiver::VideoReceiver(PlatformBridge &platform)
    : platform_(platform), prof_(cpProfileEnabled()) {}
VideoReceiver::~VideoReceiver() { stop(); }

void VideoReceiver::setKey(const unsigned char key[32]) {
  std::lock_guard<std::mutex> lock(mutex_);
  std::memcpy(key_, key, 32);
  hasKey_ = true;
}

bool VideoReceiver::start(unsigned short *port) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (listen_ >= 0) return false;
  stop_.store(false);
  unsigned short bound = 0;
  listen_ = net_tcp_listen(0, &bound);
  if (listen_ < 0) {
    cpLog("video: no listen port");
    return false;
  }
  if (port) *port = bound;
  thread_ = std::thread([this]() { run(); });
  return true;
}

void VideoReceiver::stop() {
  std::lock_guard<std::mutex> lock(mutex_);
  stop_.store(true);
  if (thread_.joinable()) thread_.join();
  if (listen_ >= 0) {
    net_close(listen_);
    listen_ = -1;
  }
  config_ = AvcConfig{};
  counter_ = 0;
  lastFrameMs_ = 0;
}

void VideoReceiver::requestKeyFrame() {
  const int64_t now = ms_now();
  if (now - lastKeyRequestMs_ < 1000) return;
  lastKeyRequestMs_ = now;
  if (keyFrameRequest_) keyFrameRequest_();
}

bool VideoReceiver::handleMessage(unsigned char *body, unsigned size,
                                  unsigned opcode) {
  if (opcode == 1) {  // avcC configuration, not encrypted
    AvcConfig cfg;
    if (!parseAvcConfig(body, size, &cfg)) {
      cpLog("video: invalid avcC configuration (%u bytes)", size);
      return true;
    }
    config_ = std::move(cfg);
    int w = 0, h = 0;
    if (pictureSize(config_.annexB.data(), config_.annexB.size(), &w, &h)) {
      cpLogv("video: iPhone sends %dx%d, asked for %dx%d", w, h, g_opt.width,
             g_opt.height);
      g_picture_w = w;
      g_picture_h = h;
    }
    if (!config_.annexB.empty())
      platform_.sendVideoConfig(config_.annexB.data(), config_.annexB.size());
    return true;
  }
  if (opcode == 2) {  // keep-alive / empty message every second on a still screen
    if (lastFrameMs_ == 0 || ms_now() - lastFrameMs_ > 3000) requestKeyFrame();
    return true;
  }
  if (opcode != 0 || size < 16) return true;

  unsigned char nonce[12];
  nonce_counter(nonce, counter_++);
  if (!hasKey_) return true;
  plain_.resize(size - 16);
  uint64_t t0 = prof_ ? cpThreadCpuNs() : 0;
  if (aead_open(key_, nonce, header_, sizeof(header_), body, size,
                plain_.data()) != 0) {
    cpLog("video: frame not authentic, stopping stream");
    return false;
  }
  uint64_t t1 = prof_ ? cpThreadCpuNs() : 0;
  annexb_.clear();
  bool key = false;
  convertFrameToAnnexB(plain_.data(), plain_.size(), config_.nalLengthSize,
                       &annexb_, &key);
  uint64_t t2 = prof_ ? cpThreadCpuNs() : 0;
  if (key && !config_.annexB.empty())
    platform_.sendVideoConfig(config_.annexB.data(), config_.annexB.size());
  if (!annexb_.empty()) {
    annexb_.insert(annexb_.end(), std::begin(kAud), std::end(kAud));
    platform_.sendVideoFrame(annexb_.data(), annexb_.size(),
                             (uint64_t)ms_now());
  }
  if (prof_) {
    uint64_t t3 = cpThreadCpuNs();
    profFrames_++;
    profBytes_ += size;
    profAeadNs_ += t1 - t0;
    profConvertNs_ += t2 - t1;
    profSendNs_ += t3 - t2;
    int64_t nowMs = ms_now();
    if (profLastReportMs_ == 0) profLastReportMs_ = nowMs;
    if (nowMs - profLastReportMs_ >= 5000) {
      cpLog("cp-profile: video frames=%llu bytes=%llu aead=%.2fms "
            "convert=%.2fms send=%.2fms",
            (unsigned long long)profFrames_,
            (unsigned long long)profBytes_,
            cpNsToMs(profAeadNs_) / profFrames_,
            cpNsToMs(profConvertNs_) / profFrames_,
            cpNsToMs(profSendNs_) / profFrames_);
      cpProfileFlush();
      profFrames_ = profBytes_ = 0;
      profAeadNs_ = profConvertNs_ = profSendNs_ = 0;
      profLastReportMs_ = nowMs;
    }
  }
  lastFrameMs_ = ms_now();
  return true;
}

namespace {

// Read exactly n bytes while tolerating idle periods: net_recv() returns -2
// on a timeout, which is normal for a static CarPlay screen (the iPhone may
// send no frames or keepalives for several seconds).  Only a real error/EOF
// ends the stream.
int recvFull(int fd, unsigned char *b, unsigned n,
             const std::atomic<bool> &stopped) {
  while (n > 0 && !stopped.load()) {
    const int r = net_recv(fd, b, (int)n, 1000);
    if (r == -2) continue;
    if (r <= 0) return -1;
    b += r;
    n -= (unsigned)r;
  }
  return n == 0 ? 0 : -1;
}

}  // namespace

void VideoReceiver::run() {
  while (!stop_.load()) {
    struct net_addr peer;
    int c = net_accept(listen_, &peer, 1000);
    if (c == -2) continue;
    if (c < 0) {
      sleep_ms(100);
      continue;
    }
    counter_ = 0;
      lastFrameMs_ = 0;
    config_ = AvcConfig{};
    bool closed = false;
    while (!stop_.load() && !closed) {
      // A slow decoder must not let frames pile up (seen: 149, 5 s of lag).
      // Not reading fills the TCP window, so the iPhone has to hold back.
      // Give up after a second: a lost reply must not stop the picture.
      if (!platform_.waitVideoDecoded(kMaxWaiting, 1000) && !stalled_) {
        stalled_ = true;
        cpLog("video: the decoder has not caught up for 1 s");
      }
      if (recvFull(c, header_, sizeof(header_), stop_) != 0) break;
      const unsigned size = get32le(header_);
      const unsigned opcode = header_[4];
      if (size > 8u * 1024u * 1024u) {
        cpLog("video: oversized message %u bytes", size);
        break;
      }
      body_.resize(size ? size : 1);
      if (size && recvFull(c, body_.data(), size, stop_) != 0) break;
      net_limit_window(c, kWindow);
      if (!handleMessage(body_.data(), size, opcode)) closed = true;
    }
    net_close(c);
  }
}

}  // namespace carplay
}  // namespace openentune
