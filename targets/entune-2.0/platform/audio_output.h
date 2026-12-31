#pragma once

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <sys/asoundlib.h>
#include <sys/select.h>
#include <thread>
#include <vector>

#include "platform_log.h"

struct AudioFormat {
  int rate;
  int channels;
};

/*
 * ALSA playback queue for one Android Auto audio stream.
 *
 * consume() runs on the asio strand and must return immediately so acks keep
 * flowing to the phone.  Blocking writes to the target's audio buffer therefore
 * happen on a dedicated writer thread, fed through a bounded ring buffer.  If
 * the device falls behind, the oldest audio is dropped instead of stalling the
 * protocol path.
 *
 * Default device is card 1, device 1 (SW MIX PCM).  This is the stock
 * mcasp_card PCM 3 output path used by VGuide BASIC_F/BASIC_R guidance and
 * backed by the same hardware PCM as VoiceTransfer's HFP downlink (card 1,
 * dev 0), so AA media/guidance is on the speaker path included in the stock
 * microphone/ECNR reference.  The SW mixer also lets media and guidance play
 * concurrently on separate subchannels.  Card 0 (mcasp=2) is the RX-only
 * microphone/reference capture port and cannot clock playback; pcmPreferredp
 * points to card 0 dev 1 and is not usable on this unit.
 * AA_AUDIO_DEVICE=card,dev overrides the pair.  AA_AUDIO_DEVICE=preferred is
 * accepted for compatibility but falls back to the known-good card 1/dev 1.
 */
class AudioOutput {
 public:
  AudioOutput(const char *tag, AudioFormat initial)
      : tag_(tag),
        rate_(initial.rate),
        channels_(initial.channels),
        frameBytes_(initial.channels * 2),
        card_(1),
        dev_(1),
        pcm_(nullptr),
        fd_(-1),
        fragBytes_(0),
        openedRate_(0),
        openedChannels_(0),
        formatEpoch_(1),
        openEpoch_(0),
        stop_(false),
        droppedBytes_(0),
        underruns_(0),
        writeErrors_(0) {
    parseDevice();
    thread_ = std::thread([this]() { writerLoop(); });
  }

  ~AudioOutput() { stop(); }

  void stop() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stop_.store(true);
    }
    cv_.notify_all();
    if (thread_.joinable() &&
        thread_.get_id() != std::this_thread::get_id()) {
      thread_.join();
    }
    closePcm();
  }

  void configure(int rate, int channels) {
    if (rate <= 0 || channels <= 0) {
      return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (rate == rate_ && channels == channels_) {
      return;
    }
    vlogf("%s: format %d Hz/%d ch -> %d Hz/%d ch", tag_, rate_, channels_,
         rate, channels);
    rate_ = rate;
    channels_ = channels;
    frameBytes_ = channels * 2;
    head_ = count_ = 0;
    ++formatEpoch_;
    cv_.notify_all();
  }

  void enqueue(const void *data, size_t bytes) {
    if (data == nullptr || bytes == 0) {
      return;
    }

    size_t dropped = 0;
    unsigned long long droppedTotal = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (ring_.empty()) {
        ring_.resize(kRingBytes);
      }
      const size_t fb = frameBytes_ > 0 ? static_cast<size_t>(frameBytes_) : 2;
      size_t usable = bytes - (bytes % fb);
      if (usable == 0) {
        return;
      }
      const uint8_t *src = static_cast<const uint8_t *>(data);

      /* A single packet larger than the ring: keep its newest samples. */
      if (usable > ring_.size()) {
        size_t keep = (ring_.size() / fb) * fb;
        src += usable - keep;
        dropped += usable - keep;
        usable = keep;
      }

      if (count_ + usable > ring_.size()) {
        size_t need = count_ + usable - ring_.size();
        size_t drop = ((need + fb - 1) / fb) * fb;
        if (drop > count_) {
          drop = (count_ / fb) * fb;
        }
        head_ = (head_ + drop) % ring_.size();
        count_ -= drop;
        dropped += drop;
      }

      size_t pos = (head_ + count_) % ring_.size();
      size_t first = std::min(usable, ring_.size() - pos);
      memcpy(ring_.data() + pos, src, first);
      if (usable > first) {
        memcpy(ring_.data(), src + first, usable - first);
      }
      count_ += usable;
      droppedBytes_ += dropped;
      droppedTotal = droppedBytes_;
      cv_.notify_one();
    }

    if (dropped > 0 && (droppedTotal <= 20000 || droppedTotal % 100000 < dropped)) {
      logf("%s: output queue full, dropped %zu bytes (total %llu bytes)",
           tag_, dropped, droppedTotal);
    }
  }

 private:
  static constexpr size_t kRingBytes = 256u << 10; /* ~1.3 s at 48 kHz stereo */

  void parseDevice() {
    const char *env = getenv("AA_AUDIO_DEVICE");
    if (env == nullptr || *env == '\0') {
      return;
    }
    if (strcmp(env, "preferred") == 0) {
      /* QNX's pcmPreferredp aliases card 0 dev 1 (RX-only MCASP2).  Its SW
       * MIX accepts writes but never reaches the speaker/reference path. */
      vlogf("%s: AA_AUDIO_DEVICE=preferred points to RX-only card 0 dev 1; "
           "using card 1 dev 1", tag_);
      return;
    }
    int card = 0;
    int dev = 0;
    if (sscanf(env, "%d,%d", &card, &dev) == 2 && card >= 0 && dev >= 0) {
      card_ = card;
      dev_ = dev;
    } else {
      logf("%s: bad AA_AUDIO_DEVICE='%s' (expected preferred or card,dev)",
           tag_, env);
    }
  }

  void closePcm() {
    if (pcm_ != nullptr) {
      const auto start = std::chrono::steady_clock::now();
      snd_pcm_plugin_flush(pcm_, SND_PCM_CHANNEL_PLAYBACK);
      snd_pcm_close(pcm_);
      vlogf("%s: closed in %d ms, %llu underrun(s)", tag_,
            (int)std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start).count(),
            underruns_);
      pcm_ = nullptr;
      fd_ = -1;
    }
  }

  bool openPcm(int rate, int channels, int epoch) {
    snd_pcm_t *pcm = nullptr;
    int card = card_;
    int dev = dev_;
    int r = snd_pcm_open(&pcm, card, dev, SND_PCM_OPEN_PLAYBACK);
    if (r < 0) {
      logf("%s: open card=%d dev=%d failed: %s (%d)", tag_, card, dev,
           snd_strerror(r), r);
      return false;
    }

    snd_pcm_plugin_set_disable(pcm, PLUGIN_DISABLE_MMAP);

    snd_pcm_channel_info_t info;
    memset(&info, 0, sizeof(info));
    info.channel = SND_PCM_CHANNEL_PLAYBACK;
    r = snd_pcm_plugin_info(pcm, &info);
    if (r < 0) {
      logf("%s: plugin_info failed: %s (%d)", tag_, snd_strerror(r), r);
      snd_pcm_close(pcm);
      return false;
    }

    const int frameBytes = channels * 2;
    int frag = rate * frameBytes * 20 / 1000;  /* ~20 ms */
    if (info.min_fragment_size > 0 && frag < info.min_fragment_size) {
      frag = info.min_fragment_size;
    }
    if (info.max_fragment_size > 0 && frag > info.max_fragment_size) {
      frag = info.max_fragment_size;
    }
    if (frag < frameBytes) {
      frag = frameBytes;
    }
    frag -= frag % frameBytes;
    if (frag < frameBytes) {
      frag = frameBytes;
    }

    snd_pcm_channel_params_t params;
    memset(&params, 0, sizeof(params));
    params.channel = SND_PCM_CHANNEL_PLAYBACK;
    params.mode = SND_PCM_MODE_BLOCK;
    params.start_mode = SND_PCM_START_FULL;
    params.stop_mode = SND_PCM_STOP_STOP;
    params.format.interleave = 1;
    params.format.format = SND_PCM_SFMT_S16_LE;
    params.format.rate = rate;
    params.format.voices = channels;
    params.buf.block.frag_size = frag;
    params.buf.block.frags_min = 2;
    params.buf.block.frags_max = 4;
    snprintf(params.sw_mixer_subchn_name,
             sizeof(params.sw_mixer_subchn_name), "%s", tag_);

    r = snd_pcm_plugin_params(pcm, &params);
    if (r < 0) {
      logf("%s: params failed: %s (%d) why_failed=%u", tag_, snd_strerror(r),
           r, (unsigned)params.why_failed);
      snd_pcm_close(pcm);
      return false;
    }

    snd_pcm_channel_setup_t setup;
    memset(&setup, 0, sizeof(setup));
    setup.channel = SND_PCM_CHANNEL_PLAYBACK;
    r = snd_pcm_plugin_setup(pcm, &setup);
    if (r < 0) {
      logf("%s: setup failed: %s (%d)", tag_, snd_strerror(r), r);
      snd_pcm_close(pcm);
      return false;
    }

    r = snd_pcm_plugin_prepare(pcm, SND_PCM_CHANNEL_PLAYBACK);
    if (r < 0) {
      logf("%s: prepare failed: %s (%d)", tag_, snd_strerror(r), r);
      snd_pcm_close(pcm);
      return false;
    }

    int fd = snd_pcm_file_descriptor(pcm, SND_PCM_CHANNEL_PLAYBACK);
    if (fd < 0) {
      logf("%s: file_descriptor failed: %s (%d)", tag_, snd_strerror(fd), fd);
      snd_pcm_close(pcm);
      return false;
    }

    pcm_ = pcm;
    fd_ = fd;
    fragBytes_ = setup.buf.block.frag_size > 0 ? setup.buf.block.frag_size
                                               : frag;
    openedRate_ = setup.format.rate > 0 ? setup.format.rate : rate;
    openedChannels_ = setup.format.voices > 0 ? setup.format.voices : channels;
    openEpoch_ = epoch;
    vlogf("%s: opened card %d dev %d %d Hz %d ch frag %d frags %d",
         tag_, card, dev, openedRate_, openedChannels_, fragBytes_,
         setup.buf.block.frags);
    return true;
  }

  void recoverIfNeeded() {
    if (pcm_ == nullptr) {
      return;
    }
    snd_pcm_channel_status_t status;
    memset(&status, 0, sizeof(status));
    status.channel = SND_PCM_CHANNEL_PLAYBACK;
    int r = snd_pcm_plugin_status(pcm_, &status);
    if (r < 0) {
      return;
    }
    if (status.status == SND_PCM_STATUS_UNDERRUN ||
        status.status == SND_PCM_STATUS_ERROR ||
        status.status == SND_PCM_STATUS_READY) {
      ++underruns_;
      if (underruns_ <= 50 || underruns_ % 100 == 0) {
        logf("%s: underrun/error status %d, preparing (count %llu)", tag_,
             status.status, (unsigned long long)underruns_);
      }
      r = snd_pcm_plugin_prepare(pcm_, SND_PCM_CHANNEL_PLAYBACK);
      if (r < 0) {
        logf("%s: recover prepare failed: %s (%d)", tag_, snd_strerror(r), r);
      }
    }
  }

  bool popLocked(uint8_t *dest, size_t bytes) {
    if (bytes > count_) {
      return false;
    }
    size_t first = std::min(bytes, ring_.size() - head_);
    memcpy(dest, ring_.data() + head_, first);
    if (bytes > first) {
      memcpy(dest + first, ring_.data(), bytes - first);
    }
    head_ = (head_ + bytes) % ring_.size();
    count_ -= bytes;
    return true;
  }

  void writerLoop() {
    std::vector<uint8_t> chunk;
    int fails = 0;

    while (!stop_.load()) {
      int rate;
      int channels;
      int epoch;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [this]() { return stop_.load() || count_ > 0; });
        if (stop_.load()) {
          break;
        }
        rate = rate_;
        channels = channels_;
        epoch = formatEpoch_;
      }

      if (pcm_ != nullptr &&
          (epoch != openEpoch_ || rate != openedRate_ ||
           channels != openedChannels_)) {
        closePcm();
      }
      if (pcm_ == nullptr) {
        if (!openPcm(rate, channels, epoch)) {
          ++fails;
          if (fails <= 3 || fails % 100 == 0) {
            logf("%s: retrying playback open (attempt %d)", tag_, fails);
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(100));
          continue;
        }
        fails = 0;
      }

      size_t want = 0;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stop_.load() || count_ == 0) {
          continue;
        }
        if (formatEpoch_ != epoch || rate_ != rate || channels_ != channels) {
          continue;
        }
        const size_t fb = frameBytes_ > 0 ? static_cast<size_t>(frameBytes_) : 2;
        const size_t maxChunk = fragBytes_ > 0
                                    ? static_cast<size_t>(fragBytes_)
                                    : 4096;
        want = std::min(count_, maxChunk);
        want -= want % fb;
        if (want == 0) {
          continue;
        }
        chunk.resize(want);
        popLocked(chunk.data(), want);
      }

      size_t offset = 0;
      int stalls = 0;
      while (offset < want && !stop_.load()) {
        {
          std::lock_guard<std::mutex> lock(mutex_);
          if (formatEpoch_ != epoch) {
            offset = want;  /* format changed; discard old chunk */
            break;
          }
        }

        fd_set writeSet;
        FD_ZERO(&writeSet);
        FD_SET(fd_, &writeSet);
        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = 50000;
        int sel = select(fd_ + 1, nullptr, &writeSet, nullptr, &tv);
        if (sel < 0) {
          if (errno == EINTR) {
            continue;
          }
          logf("%s: select failed errno=%d (%s)", tag_, errno,
               strerror(errno));
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
          continue;
        }
        if (sel == 0) {
          recoverIfNeeded();
          continue;
        }

        errno = 0;
        ssize_t written =
            snd_pcm_plugin_write(pcm_, chunk.data() + offset, want - offset);
        if (written > 0) {
          offset += static_cast<size_t>(written);
          stalls = 0;
          continue;
        }

        int err = errno;
        if (written == 0 || err == EAGAIN || err == EINTR) {
          recoverIfNeeded();
          ++stalls;
          if (stalls == 1 || stalls % 500 == 0) {
            logf("%s: playback buffer full (attempt %d)", tag_, stalls);
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(2));
          continue;
        }

        ++writeErrors_;
        if (writeErrors_ <= 3 || writeErrors_ % 100 == 0) {
          logf("%s: write error %zd errno=%d (%s)", tag_, written, err,
               strerror(err));
        }
        recoverIfNeeded();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
    }
  }

  const char *tag_;
  std::mutex mutex_;
  std::condition_variable cv_;
  std::vector<uint8_t> ring_;
  size_t head_ = 0;
  size_t count_ = 0;
  int rate_;
  int channels_;
  int frameBytes_;

  int card_;
  int dev_;

  snd_pcm_t *pcm_;
  int fd_;
  int fragBytes_;
  int openedRate_;
  int openedChannels_;
  int formatEpoch_;
  int openEpoch_;

  std::atomic<bool> stop_;
  std::thread thread_;

  unsigned long long droppedBytes_;
  unsigned long long underruns_;
  unsigned long long writeErrors_;
};

/*
 * Media/guidance audio sink channel.
 *
 * PCM frames are copied into the AudioOutput queue and acked immediately so
 * the phone's flow control keeps running without being tied to the audio
 * device's write pacing.  The Start indication selects the stream format from
 * the configuration indices advertised in the setup response.
 */
