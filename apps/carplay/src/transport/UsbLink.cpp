/* cp-app: persistent wired CarPlay USB/NCM transport.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#include "transport/UsbLink.hpp"

#include <cstdio>
#include <cstring>

#include "core/Compat.h"
#include "net/Net.h"
#include "util/Log.hpp"
#include "util/Profile.hpp"

namespace openentune {
namespace carplay {

UsbLink::~UsbLink() { close(); }

bool UsbLink::open(unsigned waitSeconds) {
  close();
  closing_.store(false);
  std::memset(&usb_, 0, sizeof(usb_));
  lastOpenResult_ = usb_open(&usb_, waitSeconds);
  if (lastOpenResult_ != 0) {
    cpLog("usb: could not start wired CarPlay transport (result %d)",
          lastOpenResult_);
    usb_close(&usb_);
    std::memset(&usb_, 0, sizeof(usb_));
    return false;
  }
  opened_.store(true);
  cpLogi("usb: CarPlay link ready: mux if=%u out_packet=%u, NCM if=%u/%u, MAC %s",
        usb_.mux_ifc, usb_.mux_out.packet, usb_.ncm_ctrl, usb_.ncm_data,
        macString().c_str());
  return true;
}

bool UsbLink::startNcm() {
  if (!opened_.load()) return false;
  if (net_init() != 0) {
    cpLog("ncm: net_init failed");
    return false;
  }
  /* First: the iPhone seems to open the link only once these are read. */
  if (usb_.have_int)
    ncmStatus_ = std::thread([this]() { ncmStatusLoop(); });
  else
    cpLog("ncm: no notification endpoint; the iPhone may not open the link");
  if (ncm_start(usb_.mac, usb_.ncm_out.packet, &UsbLink::ncmSendThunk, this) !=
      0) {
    cpLog("ncm: start failed");
    return false;
  }
  rxBuf_.resize(65536 + 2048);
  ncmRx_ = std::thread([this]() { ncmReceiveLoop(); });
  return true;
}

void UsbLink::close() {
  closing_.store(true);
  if (ncmRx_.joinable()) ncmRx_.join();
  if (ncmStatus_.joinable()) ncmStatus_.join();
  /* ncm's sender thread is not ours to join.  closing_ keeps it from starting
   * another transfer; the one it is in must end before usb_ is cleared.
   * (Found by saadarzoo, ColtB45/OpenEntune pull request 6.) */
  for (int i = 0; i < 350 && sending_.load() > 0; ++i) sleep_ms(10);
  if (sending_.load() > 0) cpLog("ncm: a send is still running at close");
  if (opened_.load() || usb_.conn != nullptr) {
    usb_close(&usb_);
    std::memset(&usb_, 0, sizeof(usb_));
  }
  opened_.store(false);
}

mux_io UsbLink::muxIo() {
  mux_io io{};
  io.ctx = this;
  io.out_packet = usb_.mux_out.packet;
  io.xfer = &UsbLink::muxXferThunk;
  io.gone = &UsbLink::goneThunk;
  return io;
}

bool UsbLink::gone() const { return usb_gone() != 0; }

std::string UsbLink::macString() const {
  char b[24];
  std::snprintf(b, sizeof(b), "%02x:%02x:%02x:%02x:%02x:%02x",
                usb_.mac[0], usb_.mac[1], usb_.mac[2], usb_.mac[3],
                usb_.mac[4], usb_.mac[5]);
  return b;
}

int UsbLink::muxXferThunk(void *ctx, int out, void *data, unsigned n,
                          unsigned ms, unsigned *actual) {
  return static_cast<UsbLink *>(ctx)->muxXfer(out, data, n, ms, actual);
}

int UsbLink::goneThunk(void *ctx) {
  return static_cast<UsbLink *>(ctx)->gone() ? 1 : 0;
}

int UsbLink::muxXfer(int out, void *data, unsigned n, unsigned ms,
                     unsigned *actual) {
  return usb_xfer(out ? &usb_.mux_out : &usb_.mux_in, data, n, ms, actual);
}

int UsbLink::ncmSendThunk(void *ctx, const unsigned char *block, unsigned n) {
  return static_cast<UsbLink *>(ctx)->ncmSend(block, n);
}

int UsbLink::ncmSend(const unsigned char *block, unsigned n) {
  struct Busy {
    std::atomic<int> &n;
    explicit Busy(std::atomic<int> &c) : n(c) { ++n; }
    ~Busy() { --n; }
  } busy(sending_);
  if (closing_.load()) return -1; /* after the count: see close() */
  unsigned actual = 0;
  const int rc = usb_xfer(&usb_.ncm_out, const_cast<unsigned char *>(block), n,
                          1000, &actual);
  if (rc != 0 || actual != n) {
    if (++sendFailures_ <= 3 || sendFailures_ % 10 == 0)
      cpLog("ncm: send of %u bytes failed: rc=%d status=0x%08x sent=%u (%u so far)",
            n, rc, usb_.ncm_out.status, actual, sendFailures_);
    return -1;
  }
  return 0;
}

/* CDC notifications (request type, code, 16-bit value, ...). A read is always
 * pending, as with Linux cdc_ncm: the controller only polls while one is. */
void UsbLink::ncmStatusLoop() {
  unsigned char b[64];
  unsigned count = 0, empty = 0;
  cpLogv("ncm: reading notifications: endpoint 0x%02x, %u bytes",
         usb_.ncm_int.ep, usb_.ncm_int.size);
  while (!closing_.load() && !g_stop && !usb_gone()) {
    unsigned actual = 0;
    const int rc =
        usb_xfer(&usb_.ncm_int, b, usb_.ncm_int.size, 500, &actual);
    if (actual > 0) {
      if (++count <= 12)
        cpLogv("ncm: notification %u: %u bytes, code 0x%02x value %u", count,
               actual, actual > 1 ? b[1] : 0,
               actual > 3 ? b[2] | b[3] << 8 : 0);
    } else if (!usb_.ncm_int.pending) { /* it ended, and with nothing */
      if (++empty <= 3)
        cpLog("ncm: notification read ended: rc=%d status=0x%08x", rc,
              usb_.ncm_int.status);
      sleep_ms(500);
    }
  }
}

void UsbLink::ncmReceiveLoop() {
  unsigned lastStatus = 0, logged = 0;
  const bool prof = cpProfileEnabled();
  uint64_t pBlocks = 0, pBytes = 0, pInputNs = 0;
  int64_t pLastMs = 0;
  while (!closing_.load() && !g_stop && !usb_gone()) {
    unsigned actual = 0;
    const int rc = usb_xfer(&usb_.ncm_in, rxBuf_.data(), usb_.ntb_in + 2048,
                            1000, &actual);
    if (actual > 0) {
      uint64_t t0 = prof ? cpThreadCpuNs() : 0;
      ncm_input(rxBuf_.data(), actual);
      if (prof) {
        uint64_t t1 = cpThreadCpuNs();
        pBlocks++;
        pBytes += actual;
        pInputNs += t1 - t0;
        int64_t nowMs = ms_now();
        if (pLastMs == 0) pLastMs = nowMs;
        if (nowMs - pLastMs >= 5000) {
          cpLog("cp-profile: ncm rx blocks=%llu bytes=%llu input=%.1fms",
                (unsigned long long)pBlocks,
                (unsigned long long)pBytes, cpNsToMs(pInputNs));
          cpProfileFlush();
          pBlocks = pBytes = 0;
          pInputNs = 0;
          pLastMs = nowMs;
        }
      }
    } else {
      if (usb_.ncm_in.status != lastStatus && logged < 8) {
        ++logged;
        cpLog("ncm: read ended without data: rc=%d status=0x%08x", rc,
              usb_.ncm_in.status);
      }
      lastStatus = usb_.ncm_in.status;
      if (rc != 0 && rc != ETIMEDOUT) sleep_ms(100);
    }
  }
}

}  // namespace carplay
}  // namespace openentune
