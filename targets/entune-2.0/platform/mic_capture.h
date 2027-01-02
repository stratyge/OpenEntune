#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>

namespace openentune {

// Platform microphone capture.  Uses Sound.exe VoiceIn/ECNR by default and
// inherits the historical AA_MIC_* switches.
class MicCaptureService {
 public:
  using FrameCallback = std::function<void(const uint8_t *data, size_t bytes)>;

  MicCaptureService();
  ~MicCaptureService();
  MicCaptureService(const MicCaptureService &) = delete;
  MicCaptureService &operator=(const MicCaptureService &) = delete;

  // status follows the microphone open response: 0 success, 1 failure.
  bool start(FrameCallback callback, int *status);
  void stop();

  // Recording through Sound.exe only: ended by another program or a stall, and
  // the number Sound.exe gave it (it counts all recordings).
  bool lost() const;
  unsigned recordingId() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace openentune
