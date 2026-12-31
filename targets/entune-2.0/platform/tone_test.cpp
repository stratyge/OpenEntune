/*
 * tone_test - which stock audio source lets which sound card be heard?
 *
 * Plays, over and over: one long low tone on card 1 (the output of USB/iPod
 * music and of projection audio), then three short high tones on card 3 (the
 * output of navigation prompts).  Run it with the stock UI on screen, step
 * through the audio sources and listen.
 *
 *   tone_test [seconds]
 */
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <vector>

#include "audio_output.h"

namespace {

const int kRate = 44100; /* native rate of both cards on 13TDANNA-DA01 */

void tone(AudioOutput &out, double hz, int ms) {
  const int frames = kRate * ms / 1000;
  const int ramp = kRate / 100;
  std::vector<int16_t> pcm((size_t)frames * 2);
  for (int i = 0; i < frames; ++i) {
    double gain = 4000.0; /* about -18 dB */
    if (i < ramp) gain *= (double)i / ramp;
    if (frames - i < ramp) gain *= (double)(frames - i) / ramp;
    pcm[(size_t)i * 2] = pcm[(size_t)i * 2 + 1] =
        (int16_t)(gain * std::sin(6.283185307179586 * hz * i / kRate));
  }
  out.enqueue(pcm.data(), pcm.size() * sizeof(int16_t));
}

void rest(int ms) {
  std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

}  // namespace

int main(int argc, char **argv) {
  const int seconds = argc > 1 ? atoi(argv[1]) : 60;
  const time_t end = time(nullptr) + seconds;
  setenv("AA_AUDIO_DEVICE", "1,1", 1);
  AudioOutput music("tone-card1", AudioFormat{kRate, 2});
  setenv("AA_AUDIO_DEVICE", "3,1", 1);
  AudioOutput prompt("tone-card3", AudioFormat{kRate, 2});
  int round = 0;
  while (time(nullptr) < end) {
    logf("tone: round %d", ++round);
    tone(music, 330.0, 1000);
    tone(music, 0.0, 300); /* push the tail out of the driver's buffer */
    rest(1800);
    for (int i = 0; i < 3; ++i) {
      tone(prompt, 880.0, 200);
      tone(prompt, 0.0, 150);
    }
    tone(prompt, 0.0, 300);
    rest(2700);
  }
  logf("tone: done");
  return 0;
}
