/* cp-app: headless wired CarPlay transport/protocol bench.
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * Bring-up mode for the target without connecting to openentuned: brings up
 * raw USB/NCM/lwIP, AirPlay listener with UDP drain sockets, lockdown/carkit
 * TLS, and iAP2 (MFi authentication + CarPlayStartSession).  Media frames are
 * accepted into UDP sockets but not decoded/rendered here.
 */
#include "session/WiredBench.hpp"

#include <atomic>
#include <chrono>
#include <cstring>
#include <string>
#include <thread>

#include "airplay/AirPlay.h"
#include "core/Compat.h"
#include "iap2/Iap2.h"
#include "lockdown/Lockdown.h"
#include "mfi/MfiChip.h"
#include "net/Net.h"
#include "transport/UsbLink.hpp"

namespace openentune {
namespace carplay {

namespace {

int iap2WriteThunk(void *ctx, const unsigned char *b, unsigned n) {
  return stream_write(static_cast<struct stream *>(ctx), b, n);
}

int iap2ReadThunk(void *ctx, unsigned char *b, unsigned n, unsigned ms) {
  return stream_read_some(static_cast<struct stream *>(ctx), b, n, ms);
}

struct BenchMedia {
  int video = -1;
  int audio[3] = {-1, -1, -1};
  std::atomic<bool> videoStop{false};
  std::thread videoThread;
  unsigned long long videoBytes = 0;
  unsigned videoReads = 0;
};

int benchStreamOpen(void *ctx, int type, const char *audioType,
                    unsigned long long format, unsigned long long connection,
                    const unsigned char key[32], unsigned short *dataPort,
                    unsigned short *controlPort) {
  (void)key;
  auto *m = static_cast<BenchMedia *>(ctx);
  unsigned short dp = 0;
  int s;
  if (type == 110)
    s = net_tcp_listen(0, &dp);
  else
    s = net_udp(0, &dp);
  if (s < 0) {
    say("bench: no %s port for stream %d", type == 110 ? "TCP" : "UDP", type);
    return -1;
  }
  *dataPort = dp;
  if (type == 110) {
    if (m->videoThread.joinable()) m->videoThread.join();
    m->video = s;
    m->videoStop.store(false);
    m->videoBytes = 0;
    m->videoReads = 0;
    m->videoThread = std::thread([m, s]() {
      int c = -1;
      unsigned char buf[4096];
      while (!m->videoStop.load()) {
        if (c < 0) {
          struct net_addr peer;
          c = net_accept(s, &peer, 500);
          if (c == -2) continue;
          if (c < 0) {
            sleep_ms(100);
            continue;
          }
          char txt[80];
          say("bench: screen TCP connection from %s",
              net_text(&peer, txt, sizeof(txt)));
          continue;
        }
        const int r = net_recv(c, buf, sizeof(buf), 500);
        if (r == -2) continue;
        if (r <= 0) {
          net_close(c);
          c = -1;
          say("bench: screen TCP closed after %u reads/%llu bytes",
              m->videoReads, m->videoBytes);
          continue;
        }
        m->videoBytes += (unsigned)r;
        ++m->videoReads;
        if (m->videoReads <= 3 || m->videoReads % 100 == 0)
          say("bench: screen data read %u bytes (total %llu, reads %u)", r,
              m->videoBytes, m->videoReads);
      }
      if (c >= 0) net_close(c);
    });
  } else if (type >= 100 && type <= 102) {
    m->audio[type - 100] = s;
  }
  unsigned short cp = 0;
  if (controlPort != nullptr) {
    int cs = net_udp(0, &cp);
    if (cs >= 0) {
      *controlPort = cp;
      net_close(cs);
    }
  }
  say("bench: stream open type=%d audioType=%s format=0x%llx conn=%llu port=%u ctrl=%u",
      type, audioType ? audioType : "-", format, connection, dp, cp);
  return 0;
}

void benchStreamControl(void *ctx, int type, unsigned short controlPort) {
  (void)ctx;
  say("bench: stream control type=%d port=%u", type, controlPort);
}

void benchStreamClose(void *ctx, int type) {
  auto *m = static_cast<BenchMedia *>(ctx);
  if (type == -1) {
    say("bench: close all streams");
    m->videoStop.store(true);
    if (m->videoThread.joinable()) m->videoThread.join();
    if (m->video >= 0) net_close(m->video);
    m->video = -1;
    for (int i = 0; i < 3; ++i) {
      if (m->audio[i] >= 0) net_close(m->audio[i]);
      m->audio[i] = -1;
    }
    return;
  }
  say("bench: close stream type=%d", type);
  if (type == 110 && m->video >= 0) {
    m->videoStop.store(true);
    if (m->videoThread.joinable()) m->videoThread.join();
    net_close(m->video);
    m->video = -1;
  } else if (type >= 100 && type <= 102 && m->audio[type - 100] >= 0) {
    net_close(m->audio[type - 100]);
    m->audio[type - 100] = -1;
  }
}

int benchMicStart(void *ctx, const net_addr *to, const unsigned char key[32],
                  int codec, int rate, int channels, int payloadType,
                  int framesPerPacket) {
  (void)ctx;
  (void)key;
  say("bench: mic start port=%u codec=%d rate=%d ch=%d pt=%d fpp=%d",
      to ? to->port : 0, codec, rate, channels, payloadType, framesPerPacket);
  return 0;
}

void benchMicStop(void *ctx) {
  (void)ctx;
  say("bench: mic stop");
}

}  // namespace

int runWiredBench(const WiredBenchOptions &opts) {
  cpCompatInit();
  g_stop = 0;
  if (cp_random_init() != 0) {
    say("bench: no random generator");
    return 1;
  }
  if (airplay_identity() != 0) {
    say("bench: no AirPlay identity");
    return 1;
  }

  UsbLink link;
  if (!link.open(opts.waitSeconds)) {
    say("bench: USB open failed");
    return 1;
  }
  if (!link.startNcm()) {
    say("bench: NCM/lwIP start failed");
    link.close();
    return 1;
  }

  BenchMedia media;
  struct airplay_hooks hooks{};
  hooks.ctx = &media;
  hooks.stream_open = &benchStreamOpen;
  hooks.stream_control = &benchStreamControl;
  hooks.stream_close = &benchStreamClose;
  hooks.mic_start = &benchMicStart;
  hooks.mic_stop = &benchMicStop;
  if (airplay_start(AIRPLAY_PORT, &hooks) != 0) {
    say("bench: airplay_start failed");
    link.close();
    return 1;
  }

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
  say("bench: USB ready mux_packet=%u ncm_if=%u MAC=%s address=%s",
      link.muxPacketSize(), link.ncmInterface(), mac.c_str(),
      cp.address ? cp.address : "?");

  std::thread watchdog([opts]() {
    for (unsigned i = 0; i < opts.runSeconds * 10 && !g_stop; ++i)
      sleep_ms(100);
    if (!g_stop) {
      say("bench: run time reached; stopping");
      cp_request_stop();
    }
  });

  struct mux_io io = link.muxIo();
  struct stream *carkit = nullptr;
  int rc = 0;
  cp_step(STEP_PAIRING, "CarPlay: connecting to the iPhone");
  if (carkit_connect(&io, &carkit) != 0 || carkit == nullptr) {
    say("bench: carkit connect failed");
    rc = 1;
  } else {
    say("bench: carkit connected; starting wired iAP2");
    struct iap2_io iap2io{};
    iap2io.write = &iap2WriteThunk;
    iap2io.read = &iap2ReadThunk;
    iap2io.ctx = carkit;
    const int linkRc = iap2_run(&iap2io, &cp, IAP2_WIRED);
    say("bench: iAP2 ended rc=%d authenticated=%d carplay_started=%d",
        linkRc, iap2_authenticated(), iap2_carplay_started());
    if (linkRc != 0) rc = 1;
  }

  cp_request_stop();
  carkit_close();
  airplay_stop();
  mfi_shutdown();
  watchdog.join();
  link.close();
  say("bench: done rc=%d", rc);
  return rc;
}

}  // namespace carplay
}  // namespace openentune
