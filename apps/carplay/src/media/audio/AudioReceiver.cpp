/* cp-app: AirPlay audio stream receiver (streams 100/101/102) -> PlatformBridge PCM.
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * Wired CarPlay uses LPCM in RTP: 12-byte header, payload encrypted with
 * ChaCha20-Poly1305 (AAD = header bytes 4..11, nonce = 4 zero bytes + last 8
 * bytes of the packet) and a 64-bit little-endian counter after the tag.
 * Samples are big-endian S16.  Every stream is converted to 44.1 kHz stereo,
 * the format DA01's output is known to play, with the GPLv3 reference's
 * polyphase resampler (HqResample.h) and sent to openentuned as
 * AudioStreamMedia or AudioStreamGuidance.
 */
#include "media/audio/AudioReceiver.hpp"

#include <algorithm>
#include <cstring>
#include <vector>

#include "core/Compat.h"
#include "crypto/Crypto.h"
#include "media/audio/AudioFormat.h"
#include "media/audio/HqResample.h"
#include "media/audio/Swap16.h"
#include "media/audio/Level.hpp"
#include "net/Net.h"
#include "openentune/IpcProtocol.hpp"
#include "platform/PlatformBridge.hpp"
#include "util/Log.hpp"
#include "util/Profile.hpp"

namespace openentune {
namespace carplay {

static constexpr int kOutRate = 44100;

struct AudioReceiver::Stream {
  int type = 0;
  int dataFd = -1;
  int controlFd = -1;
  unsigned short peerControl = 0;
  unsigned char key[32] = {};
  int inRate = 48000;
  int channels = 2;
  int outRate = kOutRate;
  Level level;
  uint32_t stream = openentune::ipc::AudioStreamMedia;
  std::thread thread;
  std::atomic<bool> stop{false};
  hqrs resampler{};
  bool useResampler = false;
  int16_t prevL = 0, prevR = 0;
  bool havePrev = false;
  uint64_t packets = 0, bad = 0;
  unsigned char packet[8192];
  std::vector<int16_t> out;
  std::vector<int16_t> swapped;
  bool prof = false;
  uint64_t profPackets = 0, profBytes = 0;
  uint64_t profAeadNs = 0, profProcNs = 0, profSendNs = 0;
  int64_t profLastMs = 0;

  ~Stream() {
    stop.store(true);
    if (thread.joinable()) thread.join();
    if (packets != 0)
      cpLogv("audio %d: ended after %llu packets, %s", type,
             (unsigned long long)packets, level.text().c_str());
    if (dataFd >= 0) net_close(dataFd);
    if (controlFd >= 0) net_close(controlFd);
  }
};

namespace {

struct EmitCtx {
  std::vector<int16_t> *out;
};

void emitStereo(void *ctx, int l, int r) {
  auto *e = static_cast<EmitCtx *>(ctx);
  e->out->push_back((int16_t)std::max(-32768, std::min(32767, l)));
  e->out->push_back((int16_t)std::max(-32768, std::min(32767, r)));
}

/* Making the 16 kHz table takes a while on the target: do it before a call. */
void prepareResamplers() {
  static std::atomic<bool> done{false};
  if (done.exchange(true)) return;
  std::thread([]() {
    hqrs_table(16000, kOutRate);
    hqrs_table(48000, kOutRate);
  }).detach();
}

}  // namespace

AudioReceiver::AudioReceiver(PlatformBridge &platform) : platform_(platform) {
  prepareResamplers();
}

AudioReceiver::~AudioReceiver() { close(-1); }

bool AudioReceiver::open(int type, const char *audioType,
                         unsigned long long format, unsigned char connection,
                         const unsigned char key[32], unsigned short *dataPort,
                         unsigned short *controlPort) {
  (void)connection;
  if (type < 100 || type > 102) return false;
  std::lock_guard<std::mutex> lock(mutex_);
  closeLocked(type);
  int codec = 0, rate = 0, channels = 0;
  if (audio_format_lpcm(format, &codec, &rate, &channels) != 0 ||
      codec != CP_CODEC_LPCM) {
    cpLog("audio %d: unsupported format 0x%llx", type, format);
    return false;
  }
  auto *s = new Stream();
  s->type = type;
  s->inRate = rate;
  s->channels = channels;
  s->prof = cpProfileEnabled();
  std::memcpy(s->key, key, 32);
  const std::string at = audioType ? audioType : "default";
  s->stream = (type == 101 || at != "media")
                  ? openentune::ipc::AudioStreamGuidance
                  : openentune::ipc::AudioStreamMedia;
  if (s->inRate != kOutRate) {
    s->useResampler =
        hqrs_init(&s->resampler, (unsigned)s->inRate, kOutRate) == 0;
    if (!s->useResampler) s->outRate = s->inRate;
  }
  unsigned short dp = 0, cp = 0;
  s->dataFd = net_udp(0, &dp);
  s->controlFd = net_udp(0, &cp);
  if (s->dataFd < 0 || s->controlFd < 0) {
    cpLog("audio %d: no UDP ports", type);
    delete s;
    return false;
  }
  if (dataPort) *dataPort = dp;
  if (controlPort) *controlPort = cp;
  streams_[type - 100] = s;
  s->thread = std::thread([this, s]() { run(s); });
  cpLogv("audio %d (%s): LPCM %u Hz %d ch -> %d Hz 2 ch, ports %u/%u", type,
        at.c_str(), (unsigned)s->inRate, s->channels, s->outRate, dp, cp);
  return true;
}

void AudioReceiver::setControlPort(int type, unsigned short peerControlPort) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (type >= 100 && type <= 102 && streams_[type - 100])
    streams_[type - 100]->peerControl = peerControlPort;
}

void AudioReceiver::close(int type) {
  std::lock_guard<std::mutex> lock(mutex_);
  closeLocked(type);
}

void AudioReceiver::closeLocked(int type) {
  for (int i = 0; i < 3; ++i) {
    if (type >= 0 && streams_[i] && streams_[i]->type != type) continue;
    if (!streams_[i]) continue;
    const uint32_t ipcStream = streams_[i]->stream;
    delete streams_[i];
    streams_[i] = nullptr;
    platform_.resetAudio(ipcStream);
  }
}

void AudioReceiver::process(Stream *s, const unsigned char *pkt, unsigned n) {
  if (n < 12 + 16 + 8) return;
  const unsigned m = n - 12 - 8;
  unsigned char nonce[12];
  std::memset(nonce, 0, 4);
  std::memcpy(nonce + 4, pkt + n - 8, 8);
  unsigned char plain[8192];
  uint64_t t0 = s->prof ? cpThreadCpuNs() : 0;
  if (m > sizeof(plain) || aead_open(s->key, nonce, pkt + 4, 8, pkt + 12, m,
                                     plain) != 0) {
    if (!s->bad++) cpLog("audio %d: packet not authentic", s->type);
    return;
  }
  uint64_t t1 = s->prof ? cpThreadCpuNs() : 0;
  const unsigned pcmBytes = m - 16;
  const unsigned frameBytes = 2u * (unsigned)s->channels;
  const unsigned frames = pcmBytes / frameBytes;
  if (!frames) return;
  ++s->packets;
  if (s->packets == 1)
    cpLogv("audio %d: first packet, %u bytes, %u frames, RTP payload type %u",
          s->type, pcmBytes, frames, pkt[1] & 0x7f);
  auto finishProfile = [&](uint64_t tProcEnd, uint64_t tSendEnd) {
    if (!s->prof) return;
    s->profPackets++;
    s->profBytes += pcmBytes;
    s->profAeadNs += t1 - t0;
    s->profProcNs += tProcEnd - t1;
    s->profSendNs += tSendEnd - tProcEnd;
    int64_t nowMs = ms_now();
    if (s->profLastMs == 0) s->profLastMs = nowMs;
    if (nowMs - s->profLastMs >= 5000) {
      cpLog("cp-profile: audio %d pkts=%llu bytes=%llu aead=%.2fms "
            "proc=%.2fms send=%.2fms",
            s->type, (unsigned long long)s->profPackets,
            (unsigned long long)s->profBytes,
            cpNsToMs(s->profAeadNs) / s->profPackets,
            cpNsToMs(s->profProcNs) / s->profPackets,
            cpNsToMs(s->profSendNs) / s->profPackets);
      cpProfileFlush();
      s->profPackets = s->profBytes = 0;
      s->profAeadNs = s->profProcNs = s->profSendNs = 0;
      s->profLastMs = nowMs;
    }
  };

  std::vector<int16_t> &out = s->out;
  out.clear();
  if (!s->useResampler && s->channels == 2) {
    /* No rate conversion: the payload is already the output sample stream,
     * only big-endian instead of host little-endian. */
    out.resize((size_t)pcmBytes / 2u);
    if (!out.empty())
      cp_swap16(plain, reinterpret_cast<uint8_t *>(out.data()), pcmBytes);
    s->level.add(out.data(), out.size());
    uint64_t t2 = s->prof ? cpThreadCpuNs() : 0;
    if (!out.empty()) {
      platform_.sendAudio(s->stream, (uint32_t)s->outRate,
                          (uint32_t)s->channels,
                          reinterpret_cast<const uint8_t *>(out.data()),
                          out.size() * sizeof(int16_t));
    }
    finishProfile(t2, s->prof ? cpThreadCpuNs() : 0);
    return;
  }

  s->swapped.resize(pcmBytes / 2u);
  cp_swap16(plain, reinterpret_cast<uint8_t *>(s->swapped.data()), pcmBytes);
  const int16_t *pcm = s->swapped.data();
  s->level.add(pcm, s->swapped.size());
  /* Rate ratio at most 5.5 (8 to 44.1 kHz), two channels. */
  out.reserve((size_t)frames * 12u + 8u);
  EmitCtx ctx{&out};
  for (unsigned i = 0; i < frames; ++i) {
    const int16_t *f = pcm + i * (unsigned)s->channels;
    int l = f[0];
    int r = s->channels > 1 ? f[1] : l;
    if (s->useResampler)
      hqrs_push(&s->resampler, l, r, emitStereo, &ctx);
    else
      emitStereo(&ctx, l, r);
  }
  uint64_t t2 = s->prof ? cpThreadCpuNs() : 0;
  if (!out.empty()) {
    platform_.sendAudio(s->stream, (uint32_t)s->outRate, 2u,
                        reinterpret_cast<const uint8_t *>(out.data()),
                        out.size() * sizeof(int16_t));
  }
  finishProfile(t2, s->prof ? cpThreadCpuNs() : 0);
}

void AudioReceiver::run(Stream *s) {
  while (!s->stop.load()) {
    struct net_addr from;
    const int n = net_recvfrom(s->dataFd, s->packet, sizeof(s->packet), 50,
                               &from);
    if (n > 0) process(s, s->packet, (unsigned)n);
  }
}

}  // namespace carplay
}  // namespace openentune
