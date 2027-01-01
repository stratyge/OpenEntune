/* cp-app host test: H.264 Annex-B adaptation, audio format bits and the
 * microphone RTP/ChaCha20-Poly1305 packetizer.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "core/Compat.h"
#include "crypto/Crypto.h"
#include "media/audio/AudioFormat.h"
#include "media/audio/HqResample.h"
#include "media/audio/Level.hpp"
#include "media/mic/MicSender.hpp"
#include "media/video/H264.hpp"
#include "net/Net.h"
#include "openentune/PictureLayout.h"

using namespace openentune::carplay;

static int g_failed, g_checks;
static void check(bool ok, const char *what) {
  ++g_checks;
  std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok) g_failed = 1;
}

int main() {
  cpCompatInit();
  cp_random_init();
  net_init();

  // avcC with one SPS and one PPS, 4-byte NAL lengths.
  const uint8_t avcc[] = {0x01, 0x42, 0x00, 0x1f, 0xff, 0xe1, 0x00, 0x02,
                          0x67, 0x42, 0x01, 0x00, 0x02, 0x68, 0xce};
  AvcConfig cfg;
  check(parseAvcConfig(avcc, sizeof(avcc), &cfg), "avcC parse");
  check(cfg.nalLengthSize == 4 && cfg.annexB.size() == 12,
        "avcC SPS/PPS Annex-B");
  check(cfg.annexB[0] == 0 && cfg.annexB[3] == 1 && cfg.annexB[4] == 0x67 &&
            cfg.annexB[6] == 0 && cfg.annexB[9] == 1 && cfg.annexB[10] == 0x68,
        "avcC start codes");

  // The stream header of an iPhone on the DA01, 800x480 (log of 2026-12-31).
  const uint8_t sps[] = {0, 0, 0, 1, 0x27, 0x64, 0x00, 0x1e, 0xac, 0x13, 0x14,
                         0x50, 0x32, 0x0f, 0x69, 0xb8, 0x08, 0x68, 0x30, 0x36,
                         0x82, 0x21, 0x19, 0x60, 0, 0, 0, 1, 0x28, 0xee, 0x3c,
                         0xb0};
  int pw = 0, ph = 0;
  check(pictureSize(sps, sizeof(sps), &pw, &ph) && pw == 800 && ph == 480,
        "picture size from the iPhone's SPS");
  check(!pictureSize(sps, 9, &pw, &ph) && pw == 800, "cut-off SPS is refused");

  openentune_picture full = openentune_place_picture(800, 480, 800, 480);
  int tx = 799, ty = 479;
  check(openentune_touch_picture(&full, 800, 480, &tx, &ty) && tx == 799 &&
            ty == 479,
        "full picture: touch unchanged");
  openentune_picture small = openentune_place_picture(800, 480, 640, 384);
  check(small.x == 80 && small.y == 48 && small.w == 640 && small.h == 384,
        "small picture is centred");
  tx = 80, ty = 48;
  bool in = openentune_touch_picture(&small, 640, 384, &tx, &ty) != 0;
  check(in && tx == 0 && ty == 0, "small picture: top left corner");
  tx = 719, ty = 431;
  in = openentune_touch_picture(&small, 640, 384, &tx, &ty) != 0;
  check(in && tx == 639 && ty == 383, "small picture: bottom right corner");
  tx = 20, ty = 470;
  in = openentune_touch_picture(&small, 640, 384, &tx, &ty) != 0;
  check(!in && tx == 0 && ty == 383, "touch in the border is told apart");
  // The iPhone ignored the request and sends 800x480: range stays as declared.
  tx = 400, ty = 240;
  in = openentune_touch_picture(&full, 640, 384, &tx, &ty) != 0;
  check(in && tx == 320 && ty == 192, "full picture, small touch range");

  const uint8_t frame[] = {0x00, 0x00, 0x00, 0x02, 0x65, 0x88,
                           0x00, 0x00, 0x00, 0x02, 0x41, 0xee};
  std::vector<uint8_t> annexb;
  bool isKey = false;
  const size_t n =
      convertFrameToAnnexB(frame, sizeof(frame), 4, &annexb, &isKey);
  check(n == 12 && isKey, "IDR frame conversion and key detection");
  check(annexb[0] == 0 && annexb[3] == 1 && annexb[4] == 0x65 &&
            annexb[6] == 0 && annexb[9] == 1 && annexb[10] == 0x41,
        "Annex-B NAL start codes");

  int codec = 0, rate = 0, ch = 0;
  check(audio_format_lpcm(0x800ULL, &codec, &rate, &ch) == 0 &&
            codec == CP_CODEC_LPCM && rate == 44100 && ch == 2,
        "44.1 kHz stereo LPCM format");
  check(audio_format_lpcm(0x8000ULL, &codec, &rate, &ch) == 0 &&
            codec == CP_CODEC_LPCM && rate == 48000 && ch == 2,
        "48 kHz stereo LPCM format");
  check(audio_format_lpcm(0x4ULL, &codec, &rate, &ch) == 0 &&
            rate == 8000 && ch == 1,
        "8 kHz mono LPCM format");
  check(audio_format_lpcm(0x400000ULL, &codec, &rate, &ch) != 0,
        "wireless AAC-LC rejected on wired path");

  // Call audio: a 400 Hz tone from 16 kHz to 44.1 kHz.
  hqrs hq{};
  check(hqrs_init(&hq, 16000, 44100) == 0, "16 to 44.1 kHz table");
  check(hqrs_init(&hq, 48000, 44100) == 0, "48 to 44.1 kHz table");
  hqrs_init(&hq, 16000, 44100);
  std::vector<int16_t> tone;
  Level level;
  for (int i = 0; i < 16000; ++i) {
    const int v = (int)(10000 * std::sin(2 * M_PI * 400 * i / 16000));
    hqrs_push(&hq, v, v,
              [](void *ctx, int l, int) {
                static_cast<std::vector<int16_t> *>(ctx)->push_back(
                    (int16_t)l);
              },
              &tone);
  }
  level.add(tone.data(), tone.size());
  int rising = 0;
  /* The filter rings around zero for the first 5 ms. */
  for (size_t i = 220; i < tone.size(); ++i)
    if (tone[i - 1] < 0 && tone[i] >= 0) ++rising;
  check(tone.size() >= 44095 && tone.size() <= 44105 && rising >= 397 &&
            rising <= 399,
        "call audio keeps its length and pitch");
  check(level.text().find("peak 99") != std::string::npos ||
            level.text().find("peak 100") != std::string::npos,
        "call audio keeps its level");

  // Microphone packetizer: send one 20 ms packet to a loopback UDP port.
  unsigned short rxPort = 0;
  int rx = net_udp(0, &rxPort);
  check(rx >= 0, "UDP receive socket");
  net_addr to;
  net_addr_v4(&to, (const unsigned char *)"\x7f\x00\x00\x01", rxPort);
  unsigned char key[32];
  for (int i = 0; i < 32; ++i) key[i] = (unsigned char)(i + 3);
  MicSender mic;
  check(mic.start(to, key, CP_CODEC_LPCM, 16000, 1, 100, 320),
        "MicSender starts");
  int16_t pcm[320];
  for (int i = 0; i < 320; ++i) pcm[i] = (int16_t)(i * 100 - 16000);
  mic.feed(reinterpret_cast<const uint8_t *>(pcm), sizeof(pcm));
  unsigned char pkt[1024];
  net_addr from;
  const int got = net_recvfrom(rx, pkt, sizeof(pkt), 1000, &from);
  check(got == 12 + 640 + 16 + 8, "mic RTP packet size");
  if (got == 12 + 640 + 16 + 8) {
    check(pkt[0] == 0x80 && (pkt[1] & 0x7f) == 100, "mic RTP header");
    unsigned char nonce[12];
    std::memset(nonce, 0, 4);
    std::memcpy(nonce + 4, pkt + got - 8, 8);
    unsigned char plain[640];
    check(aead_open(key, nonce, pkt + 4, 8, pkt + 12, 640 + 16, plain) == 0,
          "mic RTP AEAD open");
    bool same = true;
    for (int i = 0; i < 320; ++i) {
      const int16_t be = (int16_t)(((unsigned)plain[2 * i] << 8) |
                                   plain[2 * i + 1]);
      if (be != pcm[i]) same = false;
    }
    check(same, "mic PCM is big-endian RTP payload");
  }
  mic.stop();
  net_close(rx);

  std::printf("%s (%d checks)\n",
              g_failed ? "test_media: FAILED" : "test_media: OK", g_checks);
  return g_failed;
}
