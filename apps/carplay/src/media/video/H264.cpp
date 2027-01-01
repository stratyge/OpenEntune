/* cp-app: H.264 avcC -> Annex-B helpers for the AirPlay screen stream.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#include "media/video/H264.hpp"

#include <cstring>

namespace openentune {
namespace carplay {

bool parseAvcConfig(const uint8_t *data, size_t size, AvcConfig *out) {
  if (!data || !out) return false;
  const uint8_t *c = nullptr;
  size_t cn = 0;
  for (size_t i = 0; i + 4 <= size; ++i) {
    if (std::memcmp(data + i, "avcC", 4) == 0) {
      c = data + i + 4;
      cn = size - i - 4;
      break;
    }
  }
  if (!c) {
    c = data;
    cn = size;
  }
  if (cn < 7 || c[0] != 1) return false;
  AvcConfig cfg;
  cfg.nalLengthSize = (uint8_t)((c[4] & 3u) + 1u);
  if (cfg.nalLengthSize > 4) return false;
  size_t at = 5;
  for (int list = 0; list < 2 && at < cn; ++list) {
    unsigned count = (list == 0) ? (c[at] & 0x1fu) : c[at];
    ++at;
    for (unsigned i = 0; i < count && at + 2 <= cn; ++i) {
      const unsigned len = ((unsigned)c[at] << 8) | c[at + 1];
      at += 2;
      if (at + len > cn) return false;
      cfg.annexB.push_back(0);
      cfg.annexB.push_back(0);
      cfg.annexB.push_back(0);
      cfg.annexB.push_back(1);
      cfg.annexB.insert(cfg.annexB.end(), c + at, c + at + len);
      at += len;
    }
  }
  if (cfg.annexB.empty()) return false;
  *out = std::move(cfg);
  return true;
}

namespace {

// Bits of a NAL unit without its emulation prevention bytes.
class Bits {
 public:
  Bits(const uint8_t *p, size_t n) {
    for (size_t i = 0, zeros = 0; i < n; ++i) {
      if (zeros >= 2 && p[i] == 3) {
        zeros = 0;
        continue;
      }
      zeros = p[i] ? 0 : zeros + 1;
      d_.push_back(p[i]);
    }
  }
  unsigned get(unsigned n) {
    unsigned v = 0;
    while (n--) {
      if (at_ >= d_.size() * 8) {
        bad_ = true;
        return 0;
      }
      v = (v << 1) | ((d_[at_ / 8] >> (7 - at_ % 8)) & 1u);
      ++at_;
    }
    return v;
  }
  unsigned ue() {
    unsigned zeros = 0;
    while (!bad_ && zeros < 31 && !get(1)) ++zeros;
    return bad_ ? 0 : (1u << zeros) - 1 + get(zeros);
  }
  int se() {
    const unsigned v = ue();
    return (v & 1) ? (int)((v + 1) / 2) : -(int)(v / 2);
  }
  bool bad() const { return bad_; }

 private:
  std::vector<uint8_t> d_;
  size_t at_ = 0;
  bool bad_ = false;
};

}  // namespace

bool pictureSize(const uint8_t *in, size_t size, int *width, int *height) {
  size_t at = 0;
  while (at + 4 < size && !(in[at] == 0 && in[at + 1] == 0 &&
                            in[at + 2] == 1 && (in[at + 3] & 0x1f) == 7))
    ++at;
  if (at + 4 >= size) return false;
  size_t end = at + 4;
  while (end < size && !(end + 2 < size && in[end] == 0 && in[end + 1] == 0 &&
                         in[end + 2] <= 1))
    ++end;
  Bits b(in + at + 4, end - at - 4);
  const unsigned profile = b.get(8);
  b.get(16);
  b.ue();
  unsigned chroma = 1;
  if (profile == 100 || profile == 110 || profile == 122 || profile == 244 ||
      profile == 44 || profile == 83 || profile == 86 || profile == 118 ||
      profile == 128) {
    chroma = b.ue();
    if (chroma == 3) b.get(1);
    b.ue();
    b.ue();
    b.get(1);
    if (b.get(1)) return false;  // scaling lists: not sent by the iPhone
  }
  b.ue();
  const unsigned order = b.ue();
  if (order == 0) {
    b.ue();
  } else if (order == 1) {
    b.get(1);
    b.se();
    b.se();
    const unsigned n = b.ue();
    for (unsigned i = 0; i < n && !b.bad(); ++i) b.se();
  }
  b.ue();
  b.get(1);
  const unsigned mbW = b.ue() + 1, mapH = b.ue() + 1;
  const unsigned frameOnly = b.get(1);
  if (!frameOnly) b.get(1);
  b.get(1);
  unsigned crop[4] = {0, 0, 0, 0};
  if (b.get(1))
    for (unsigned &c : crop) c = b.ue();
  if (b.bad() || mbW > 512 || mapH > 512) return false;
  const int unitX = chroma == 1 || chroma == 2 ? 2 : 1;
  const int unitY = (chroma == 1 ? 2 : 1) * (frameOnly ? 1 : 2);
  const int w = (int)(mbW * 16) - unitX * (int)(crop[0] + crop[1]);
  const int h = (int)(mapH * 16 * (frameOnly ? 1 : 2)) -
                unitY * (int)(crop[2] + crop[3]);
  if (w <= 0 || h <= 0) return false;
  *width = w;
  *height = h;
  return true;
}

size_t convertFrameToAnnexB(const uint8_t *in, size_t size,
                            unsigned nalLengthSize, std::vector<uint8_t> *out,
                            bool *key) {
  if (key) *key = false;
  if (!in || !out || nalLengthSize < 1 || nalLengthSize > 4) return 0;
  out->clear();
  out->reserve(size * 2 + 16);
  size_t at = 0;
  while (nalLengthSize <= size - at) {
    unsigned len = 0;
    for (unsigned i = 0; i < nalLengthSize; ++i)
      len = (len << 8) | in[at + i];
    at += nalLengthSize;
    if (!len || len > size - at) break;
    if (key && (in[at] & 0x1f) == 5) *key = true;
    out->push_back(0);
    out->push_back(0);
    out->push_back(0);
    out->push_back(1);
    out->insert(out->end(), in + at, in + at + len);
    at += len;
  }
  return out->size();
}

}  // namespace carplay
}  // namespace openentune
