#include "video_service.h"

#include <sched.h>
#include <sys/syspage.h>
#include <time.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include "decode_budget.h"
#include "platform_log.h"

namespace openentune {

VideoService::VideoService() = default;
VideoService::~VideoService() { stop(); }

void VideoService::start(DoneCallback callback) {
  (void)callback;
  std::lock_guard<std::mutex> lock(mutex_);
  if (started_) {
    return;
  }
  quit_ = false;
  started_ = true;
  thread_ = std::thread([this]() { workerLoop(); });
}

void VideoService::stop() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!started_) {
      return;
    }
    quit_ = true;
    cv_.notify_all();
  }
  if (thread_.joinable()) {
    thread_.join();
  }
  std::lock_guard<std::mutex> lock(mutex_);
  started_ = false;
  queue_.clear();
}

void VideoService::ensureVideo() {
  if (videoStarted_) {
    return;
  }
  videoStarted_ = true;
  if (!video_.init(800, 480, wantVisible_)) {
    videoVisible_ = false;
    logf("video: display init failed; frames will be dropped");
  } else {
    videoVisible_ = wantVisible_;
  }
}

void VideoService::submitPacket(uint32_t id, uint32_t kind, const uint8_t *data,
                                size_t size, DoneCallback done) {
  Job job;
  job.kind = JobKind::Frame;
  job.id = id;
  job.done = std::move(done);
  job.videoKind = kind;
  if (size > 0 && data != nullptr) {
    job.data.assign(data, data + size);
  }
  std::lock_guard<std::mutex> lock(mutex_);
  if (!started_ || quit_) {
    return;
  }
  queue_.push_back(std::move(job));
  cv_.notify_one();
}

void VideoService::control(uint32_t kind, const char *why) {
  auto doneMutex = std::make_shared<std::mutex>();
  auto doneCv = std::make_shared<std::condition_variable>();
  auto doneFlag = std::make_shared<bool>(false);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!started_ || quit_) {
      return;
    }
    Job job;
    if (kind == 0) {
      job.kind = JobKind::Show;
    } else if (kind == 1) {
      job.kind = JobKind::Hide;
    } else {
      job.kind = JobKind::Teardown;
      queue_.clear();
    }
    job.data.assign(reinterpret_cast<const uint8_t *>(why),
                    reinterpret_cast<const uint8_t *>(why) +
                        (why != nullptr ? strlen(why) : 0));
    job.doneMutex = doneMutex;
    job.doneCv = doneCv;
    job.doneFlag = doneFlag;
    /* Keep show/hide/reset controls ahead of queued video frames so focus
     * changes take effect promptly even if decoding has a backlog.  Preserve
     * ordering among control jobs themselves. */
    auto pos = queue_.begin();
    while (pos != queue_.end() && pos->kind != JobKind::Frame) ++pos;
    queue_.insert(pos, std::move(job));
    cv_.notify_all();
  }
  std::unique_lock<std::mutex> lock(*doneMutex);
  doneCv->wait_for(lock, std::chrono::seconds(3),
                   [&]() { return *doneFlag; });
}

void VideoService::reset() { control(2, "client reset"); }

/* On a single core, decoding must not take CPU time from the stock processes:
 * if they fall behind, the unit resets itself.  The stock USB hook starts us at
 * priority 150, far above the stock UI, so set an absolute priority.
 *
 * 21 is the lowest the stock processes use.  A navigation thread works at it for
 * up to a minute after the start and at times later; at 9 no frame was decoded
 * meanwhile (phonetest16).  At the same priority the two take turns, which left
 * the video a quarter of the CPU (phonetest19).  So decode one step above it, as
 * long as DecodeBudget allows. */
static const int kSingleCoreDecodePriority = 21;
static const int kAheadPriority = 22;
static bool gSingleCore = false; /* video thread only */

static uint64_t clockNs(clockid_t clock) {
  struct timespec ts;
  if (clock_gettime(clock, &ts) != 0) return 0;
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* Before each frame, on the video thread. */
static void choosePriority() {
  if (!gSingleCore) return;
  static DecodeBudget budget;
  static const bool profile = getenv("AA_PROFILE") != nullptr;
  static bool isAhead = false;
  static int frames = 0, aheadFrames = 0;

  const uint64_t cpu = clockNs(CLOCK_THREAD_CPUTIME_ID);
  /* Without the thread's CPU time there is no limit, so stay at 21. */
  const bool ahead =
      cpu != 0 && budget.mayGoAhead(clockNs(CLOCK_MONOTONIC), cpu);
  if (ahead != isAhead) {
    struct sched_param param;
    memset(&param, 0, sizeof(param));
    param.sched_priority = ahead ? kAheadPriority : kSingleCoreDecodePriority;
    const int rc = pthread_setschedparam(pthread_self(), SCHED_RR, &param);
    if (rc == 0) {
      isAhead = ahead;
    } else {
      logf("video: could not change the decoding priority: %s", strerror(rc));
      if (!isAhead) gSingleCore = false; /* stay at 21, do not ask again */
    }
  }
  if (isAhead) ++aheadFrames;
  if (++frames == 100) {
    if (profile)
      logf("video: %d of 100 frames decoded at priority %d", aheadFrames,
           kAheadPriority);
    frames = aheadFrames = 0;
  }
}

static void lowerPriorityOnSingleCore() {
  if (_syspage_ptr->num_cpu >= 2) return;
  int policy = 0;
  struct sched_param param;
  int rc = pthread_getschedparam(pthread_self(), &policy, &param);
  if (rc == 0) {
    const int was = param.sched_priority;
    param.sched_priority = kSingleCoreDecodePriority;
    rc = pthread_setschedparam(pthread_self(), SCHED_RR, &param);
    if (rc == 0) {
      gSingleCore = true;
      logf("video: single core, decoding at priority %d (was %d), thread t%d",
           param.sched_priority, was, (int)pthread_self());
      return;
    }
  }
  logf("video: could not lower the decoding priority: %s", strerror(rc));
}

void VideoService::workerLoop() {
  lowerPriorityOnSingleCore();
  for (;;) {
    Job job;
    int waiting = 0;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      cv_.wait(lock, [this]() { return quit_ || !queue_.empty(); });
      if (quit_) {
        break;
      }
      job = std::move(queue_.front());
      queue_.pop_front();
      waiting = (int)queue_.size();
    }
    if (job.kind == JobKind::Frame) {
      processFrame(job, waiting);
    } else if (job.kind == JobKind::Show) {
      doShow(job.data.empty() ? "" : (const char *)job.data.data());
    } else if (job.kind == JobKind::Hide) {
      doHide(job.data.empty() ? "" : (const char *)job.data.data());
    } else {
      doTeardown(job.data.empty() ? "" : (const char *)job.data.data());
    }
    if (job.doneFlag) {
      {
        std::lock_guard<std::mutex> lock(*job.doneMutex);
        *job.doneFlag = true;
      }
      job.doneCv->notify_all();
    }
  }
  if (videoStarted_ || video_.ready()) {
    video_.shutdown();
  }
  videoStarted_ = false;
  videoVisible_ = false;
  wantVisible_ = true;
}

void VideoService::processFrame(Job &job, int waiting) {
  choosePriority();
  ensureVideo();
  if (!job.data.empty()) {
    video_.feed(job.data.data(), job.data.size(), waiting);
  }
  if (job.done) {
    job.done(job.id);
  }
}

void VideoService::doShow(const char *why) {
  wantVisible_ = true;
  if (videoStarted_ && video_.ready() && !videoVisible_) {
    vlogf("video: showing projection window (%s)", why);
    if (video_.setVisible(true)) {
      videoVisible_ = true;
    }
  }
}

void VideoService::doHide(const char *why) {
  wantVisible_ = false;
  if (videoStarted_ && video_.ready() && videoVisible_) {
    vlogf("video: hiding projection window (%s)", why);
    if (video_.setVisible(false)) {
      videoVisible_ = false;
    }
  }
}

void VideoService::doTeardown(const char *why) {
  if (videoStarted_ || video_.ready()) {
    vlogf("video: resetting projection pipeline (%s)", why);
    video_.shutdown();
  }
  videoStarted_ = false;
  videoVisible_ = false;
  wantVisible_ = true;
}

}  // namespace openentune
