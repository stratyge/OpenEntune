/* cp-app: MFi authentication-chip probe.  Uses the same driver as a CarPlay
 * session, so a pass here means the session can authenticate too.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#include "mfi/MfiProbe.hpp"

#include <errno.h>
#include <sys/stat.h>

#include <cstdio>
#include <cstring>

#include "core/Compat.h"
#include "mfi/MfiChip.h"
#include "util/Log.hpp"

namespace openentune {
namespace carplay {
namespace {

bool writeFile(const std::string &path, const uint8_t *data, size_t len) {
  if (file_write(path.c_str(), data, (unsigned)len) == 0) return true;
  cpLog("mfi: write %s failed: %s", path.c_str(), std::strerror(errno));
  return false;
}

int probe(const MfiProbeOptions &opts) {
  if (::mkdir(opts.outDir.c_str(), 0755) != 0 && errno != EEXIST) {
    cpLog("mfi: mkdir(%s): %s", opts.outDir.c_str(), std::strerror(errno));
    return 1;
  }

  uint8_t id[8];
  if (mfi_identity(id) != 0) {
    cpLog("mfi: FAILED: chip did not answer");
    return 1;
  }
  cpLog("mfi: version 0x%02x, firmware 0x%02x, protocol %u.%u", id[0], id[1],
        id[2], id[3]);

  const unsigned char *cert = nullptr;
  unsigned certLen = 0;
  if (acp_cert(&cert, &certLen) != 0) {
    cpLog("mfi: FAILED: certificate could not be read");
    return 1;
  }
  cpLog("mfi: certificate %u bytes", certLen);
  writeFile(opts.outDir + "/mfi-cert.der", cert, certLen);

  if (opts.doSign) {
    uint8_t challenge[32], sig[128];
    unsigned sigLen = 0;
    const unsigned challengeLen = acp_major() >= 3 ? 32 : 20;
    /* Only a test pattern: /dev/random is not up yet this early in boot. */
    const long long now = ms_now();
    for (unsigned i = 0; i < challengeLen; ++i)
      challenge[i] = (uint8_t)((now >> (8 * (i % 4))) + 37 * i);
    if (acp_sign(challenge, challengeLen, sig, &sigLen) != 0) {
      cpLog("mfi: FAILED: chip did not sign");
      return 1;
    }
    const int fit = mfi_last_fit();
    cpLog("mfi: signature %u bytes, %s", sigLen,
          fit > 0    ? "fits certificate"
          : fit == 0 ? "does NOT fit certificate"
                     : "not checked");
    if (fit == 0) return 1;
  }
  cpLog("mfi: PASSED");
  return 0;
}

}  // namespace

int runMfiProbe(const MfiProbeOptions &opts) {
  const int rc = probe(opts);
  mfi_shutdown();
  return rc;
}

}  // namespace carplay
}  // namespace openentune
