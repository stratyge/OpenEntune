/* cp-app: how loud a PCM stream was, for the log: tells silence from sound
 * without keeping any of the audio.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>

namespace openentune {
namespace carplay {

class Level {
 public:
  void add(const int16_t *pcm, size_t n) {
    for (size_t i = 0; i < n; ++i) {
      const int v = pcm[i] < 0 ? -(int)pcm[i] : pcm[i];
      if (v > peak_) peak_ = v;
      sum_ += (unsigned)v;
    }
    count_ += n;
  }

  /* "level: peak 8123, mean 402 (of 32768)" */
  std::string text() const {
    char s[64];
    snprintf(s, sizeof(s), "level: peak %d, mean %d (of 32768)", peak_,
             count_ ? (int)(sum_ / count_) : 0);
    return s;
  }

 private:
  int peak_ = 0;
  uint64_t sum_ = 0;
  uint64_t count_ = 0;
};

}  // namespace carplay
}  // namespace openentune
