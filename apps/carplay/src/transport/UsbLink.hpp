/* cp-app: persistent wired CarPlay USB/NCM transport.
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * Owns the raw QNX usbdi device/pipes (CpUsb.c), starts in-process lwIP on
 * the iPhone's CDC-NCM link, pumps NCM receive blocks, and exposes the
 * multiplexor as a lockdown mux_io transport.  Nothing here talks to the
 * Entune network stack.
 */
#pragma once

#include <atomic>
#include <string>
#include <thread>
#include <vector>

#include "lockdown/Lockdown.h"
#include "usb/CpUsb.h"

namespace openentune {
namespace carplay {

class UsbLink {
 public:
  UsbLink() = default;
  ~UsbLink();

  UsbLink(const UsbLink &) = delete;
  UsbLink &operator=(const UsbLink &) = delete;

  bool open(unsigned waitSeconds);
  int openResult() const { return lastOpenResult_; }
  bool startNcm();
  void close();

  mux_io muxIo();
  bool gone() const;
  std::string macString() const;
  unsigned ncmInterface() const { return usb_.ncm_ctrl; }
  unsigned muxPacketSize() const { return usb_.mux_out.packet; }

 private:
  static int muxXferThunk(void *ctx, int out, void *data, unsigned n,
                          unsigned ms, unsigned *actual);
  static int goneThunk(void *ctx);
  static int ncmSendThunk(void *ctx, const unsigned char *block, unsigned n);

  int muxXfer(int out, void *data, unsigned n, unsigned ms, unsigned *actual);
  int ncmSend(const unsigned char *block, unsigned n);
  void ncmReceiveLoop();
  void ncmStatusLoop();

  usb usb_{};
  std::atomic<bool> closing_{false};
  std::atomic<bool> opened_{false};
  std::atomic<int> sending_{0}; /* threads in ncmSend() */
  std::thread ncmRx_;
  std::thread ncmStatus_;
  std::vector<unsigned char> rxBuf_;
  int lastOpenResult_ = 0;
  unsigned sendFailures_ = 0; /* sender thread only */
};

}  // namespace carplay
}  // namespace openentune
