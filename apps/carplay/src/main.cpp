/* cp-app: OpenEntune CarPlay projection client for Entune 2.0.
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * Normal mode mirrors aa-app: connect to openentuned over the shared platform
 * IPC and use its video/audio/mic/touch/focus services.
 *
 * Phase 1 bench modes (no iPhone required for MFi and no-device USB checks):
 *   cp-app --probe mfi [--out DIR] [--no-sign]
 *   cp-app --probe usb [--seconds N] [--carplay] [--ncm] [--ncm-seconds N]
 *   cp-app --probe all [options]
 */
#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "core/Compat.h"
#include "core/Crash.h"
#include "mfi/MfiProbe.hpp"
#include "platform/PlatformBridge.hpp"
#include "session/Session.hpp"
#include "session/WiredBench.hpp"
#include "usb/UsbProbe.hpp"
#include "util/Log.hpp"

namespace {

std::atomic<bool> g_stopSignal(false);

void onSignal(int) {
  g_stopSignal.store(true);
  cp_request_stop();
}

void usage(const char *argv0) {
  std::fprintf(
      stderr,
      "usage:\n"
      "  %s                         run cp-app projection client\n"
      "  %s --probe mfi [--out DIR] [--no-sign]\n"
      "  %s --probe usb [--seconds N] [--carplay] [--ncm] "
      "[--ncm-seconds N] [--out DIR]\n"
      "  %s --probe all [usb/mfi options]\n"
      "  %s --probe wired [--seconds N] [--run-seconds N]\n",
      argv0, argv0, argv0, argv0, argv0);
}

}  // namespace

int main(int argc, char **argv) {
  openentune::carplay::logInit("cp-app");
  signal(SIGINT, onSignal);
  signal(SIGTERM, onSignal);
  signal(SIGPIPE, SIG_IGN);
  cp_crash_install();

  std::string probe;
  openentune::carplay::UsbProbeOptions usb;
  openentune::carplay::MfiProbeOptions mfi;
  openentune::carplay::WiredBenchOptions bench;
  for (int i = 1; i < argc; ++i) {
    const char *a = argv[i];
    if (!std::strcmp(a, "--probe") && i + 1 < argc) {
      probe = argv[++i];
    } else if (!std::strcmp(a, "--seconds") && i + 1 < argc) {
      usb.waitSeconds = (unsigned)std::strtoul(argv[++i], nullptr, 0);
      bench.waitSeconds = usb.waitSeconds;
    } else if (!std::strcmp(a, "--run-seconds") && i + 1 < argc) {
      bench.runSeconds = (unsigned)std::strtoul(argv[++i], nullptr, 0);
    } else if (!std::strcmp(a, "--carplay")) {
      usb.requestCarplay = true;
    } else if (!std::strcmp(a, "--ncm")) {
      usb.setupNcm = true;
    } else if (!std::strcmp(a, "--ncm-seconds") && i + 1 < argc) {
      usb.ncmSeconds = (unsigned)std::strtoul(argv[++i], nullptr, 0);
      if (usb.ncmSeconds > 0) usb.setupNcm = true;
    } else if (!std::strcmp(a, "--out") && i + 1 < argc) {
      usb.outDir = argv[++i];
      mfi.outDir = usb.outDir;
    } else if (!std::strcmp(a, "--no-sign")) {
      mfi.doSign = false;
    } else if (!std::strcmp(a, "--help") || !std::strcmp(a, "-h")) {
      usage(argv[0]);
      return 0;
    } else {
      usage(argv[0]);
      return 2;
    }
  }

  if (!probe.empty()) {
    int rc = 0;
    if (probe == "usb") {
      rc = openentune::carplay::runUsbProbe(usb);
    } else if (probe == "mfi") {
      rc = openentune::carplay::runMfiProbe(mfi);
    } else if (probe == "all") {
      rc = openentune::carplay::runMfiProbe(mfi);
      if (rc == 0) rc = openentune::carplay::runUsbProbe(usb);
    } else if (probe == "wired") {
      rc = openentune::carplay::runWiredBench(bench);
    } else {
      usage(argv[0]);
      return 2;
    }
    return rc == 0 ? 0 : 1;
  }

  openentune::carplay::PlatformBridge platform;
  openentune::carplay::Session session(platform);
  return session.run(g_stopSignal);
}
