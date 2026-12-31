#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <condition_variable>
#include <string>
#include <thread>
#include <vector>

#include "screen_video.h"

namespace openentune {

// Single shared video pipeline for the head unit.  Compressed H.264 access
// units from the active projection app are decoded, converted to the panel's
// packed B,G,R,A format and posted to the one QNX Screen overlay window on a
// dedicated worker thread.  The app is notified after each packet is handled
// so it can preserve its protocol credit pacing.
class VideoService {
 public:
  using DoneCallback = std::function<void(uint32_t id)>;

  VideoService();
  ~VideoService();
  VideoService(const VideoService &) = delete;
  VideoService &operator=(const VideoService &) = delete;

  void start(DoneCallback callback);
  void stop();

  void submitPacket(uint32_t id, uint32_t kind, const uint8_t *data,
                    size_t size, DoneCallback done);

  // Synchronous controls are ordered against queued frames.
  void control(uint32_t kind, const char *why);
  void reset();

 private:
  enum class JobKind { Frame, Show, Hide, Teardown };
  struct Job {
    JobKind kind = JobKind::Frame;
    uint32_t id = 0;
    uint32_t videoKind = 0;
    std::vector<uint8_t> data;
    DoneCallback done;
    std::shared_ptr<std::mutex> doneMutex;
    std::shared_ptr<std::condition_variable> doneCv;
    std::shared_ptr<bool> doneFlag;
  };

  void workerLoop();
  void processFrame(Job &job, int waiting);
  void doShow(const char *why);
  void doHide(const char *why);
  void doTeardown(const char *why);
  void ensureVideo();

  std::mutex mutex_;
  std::condition_variable cv_;
  std::thread thread_;
  bool started_ = false;
  bool quit_ = false;
  std::deque<Job> queue_;
  aa::ScreenVideo video_;
  bool videoStarted_ = false;
  bool videoVisible_ = false;
  bool wantVisible_ = true;
};

}  // namespace openentune
