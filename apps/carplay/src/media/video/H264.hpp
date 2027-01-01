/* cp-app: H.264 avcC -> Annex-B helpers for the AirPlay screen stream.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace openentune {
namespace carplay {

struct AvcConfig {
  uint8_t nalLengthSize = 4;
  std::vector<uint8_t> annexB;  // SPS/PPS with 4-byte start codes
};

// Finds an "avcC" record in the AirPlay configuration message (or treats the
// body itself as avcC) and extracts SPS/PPS as Annex-B.
bool parseAvcConfig(const uint8_t *data, size_t size, AvcConfig *out);

// Reads the picture size from the first SPS in Annex-B data.
bool pictureSize(const uint8_t *annexB, size_t size, int *width, int *height);

// Converts a length-prefixed access unit to Annex-B. Sets *key when a NAL
// unit of type 5 (IDR slice) is present.
size_t convertFrameToAnnexB(const uint8_t *in, size_t size,
                            unsigned nalLengthSize, std::vector<uint8_t> *out,
                            bool *key);

}  // namespace carplay
}  // namespace openentune
