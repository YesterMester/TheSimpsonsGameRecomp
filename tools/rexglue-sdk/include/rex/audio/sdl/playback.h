// Helpers used only by the SDL playback callback, with no locks or allocation.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>

namespace rex::audio::sdl {

class Playback {
 public:
  // The producer runs at the playback rate. Starting on the very first
  // submission would leave no reserve even with a long queue. Leave room for
  // the producer, and bound the wait if a client submits only a short sound.
  void Start(size_t capacity) {
    reserve_ = std::clamp<size_t>(capacity / 2, 1, 8);
    waiting_ = 0;
    playing_ = false;
  }

  // Decide once for the whole SDL request. Several blocks requested together
  // have no playback time between them for the producer to build a reserve.
  bool Ready(size_t queued, size_t requested_blocks = 1) {
    if (!queued) {
      return false;
    }
    if (queued < reserve_ && waiting_ < reserve_ - 1) {
      waiting_ += std::min(requested_blocks, reserve_);
      return false;
    }
    reserve_ = 1;
    return true;
  }

  // Join the last sample to silence and ramp the first samples back in on
  // recovery. Never stretch, repeat, or change the cadence of valid frames.
  void Smooth(float* data, size_t samples, size_t channels, bool available, bool muted) {
    if (muted) {
      playing_ = false;
      return;
    }
    if (available != playing_) {
      const size_t count = std::min<size_t>(64, samples);
      for (size_t i = 0; i < count; ++i) {
        const float gain = float(i + 1) / float(count);
        for (size_t ch = 0; ch < channels; ++ch) {
          float& value = data[i * channels + ch];
          value = available ? value * gain : last_[ch] * (1.0f - gain);
        }
      }
    }
    if (available) {
      std::copy_n(data + (samples - 1) * channels, channels, last_.begin());
    }
    playing_ = available;
  }

 private:
  size_t reserve_ = 1;
  size_t waiting_ = 0;
  bool playing_ = false;
  std::array<float, 6> last_{};
};

}  // namespace rex::audio::sdl
