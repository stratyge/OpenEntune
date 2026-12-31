/* cp-app: small logging helper shared by the CarPlay projection client.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#include "util/Log.hpp"

#include <cstdarg>
#include <cstdio>
#include <ctime>

#include "openentune/Logging.h"

namespace openentune {
namespace carplay {

namespace {
const char *g_tag = "cp";
}

void logInit(const char *tag) {
  openentune_log_init(1);
  if (tag != nullptr && *tag != '\0') g_tag = tag;
  /* Verbose runs are for finding crashes: a full buffer would die with us. */
  std::setvbuf(stdout, nullptr, openentune_verbose() ? _IOLBF : _IOFBF, 8192);
}

static void cpLogWrite(const char *fmt, va_list ap) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  std::fprintf(stdout, "%5ld.%03ld [%s] ", (long)(ts.tv_sec % 100000),
               (long)(ts.tv_nsec / 1000000), g_tag);
  std::vfprintf(stdout, fmt, ap);
  std::fputc('\n', stdout);
}

void cpLog(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  cpLogWrite(fmt, ap);
  va_end(ap);
}

void cpLogi(const char *fmt, ...) {
  if (!openentune_log_enabled(OPENENTUNE_LOG_INFO)) return;
  va_list ap;
  va_start(ap, fmt);
  cpLogWrite(fmt, ap);
  va_end(ap);
}

void cpLogv(const char *fmt, ...) {
  if (!openentune_verbose()) return;
  va_list ap;
  va_start(ap, fmt);
  cpLogWrite(fmt, ap);
  va_end(ap);
}

}  // namespace carplay
}  // namespace openentune
