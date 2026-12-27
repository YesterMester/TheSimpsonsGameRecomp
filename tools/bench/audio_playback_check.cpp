// Build with -std=c++17 -Itools/rexglue-sdk/include.
#include <rex/audio/sdl/playback.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdio>

using rex::audio::sdl::Playback;

int main() {
  Playback playback;
  for (size_t capacity : {2, 4, 8, 16, 32, 64}) {
    const size_t reserve = std::min<size_t>(capacity / 2, 8);
    playback.Start(capacity);
    for (int i = 0; i < 24; ++i) assert(!playback.Ready(0));
    for (size_t i = 1; i < reserve; ++i) assert(!playback.Ready(i));
    assert(playback.Ready(reserve));
    assert(playback.Ready(1));
    assert(!playback.Ready(0));
    assert(playback.Ready(1));

    playback.Start(capacity);
    for (size_t i = 1; i < reserve; ++i) assert(!playback.Ready(1));
    assert(playback.Ready(1));  // short clip, no more submissions
  }
  // Multi-block callbacks consume one wait interval in real audio time.
  // The short clip must start on a request boundary, never midway through it.
  for (size_t blocks : {2, 3, 4, 8, 16}) {
    playback.Start(32);
    for (size_t waited = 0; waited < 7; waited += blocks) {
      assert(!playback.Ready(1, blocks));
    }
    assert(playback.Ready(1, blocks));
    playback.Start(32);
    assert(!playback.Ready(1, blocks));
    assert(playback.Ready(8, blocks));
    assert(playback.Ready(1, blocks));
  }
  for (size_t channels : {2, 6}) {
    playback.Start(8);
    std::array<float, 6 * 256> data{};
    const auto fill = [&]() {
      for (size_t i = 0; i < 256 * channels; ++i) data[i] = (i % channels + 1) / 8.0f;
    };
    fill();
    const auto continuous = data;
    playback.Smooth(data.data(), 256, channels, true, false);
    for (size_t i = 0; i < channels * 256; ++i) {
      assert(data[i] == continuous[i] * (std::min<size_t>(64, i / channels + 1) / 64.0f));
    }
    fill();
    playback.Smooth(data.data(), 256, channels, true, false);
    assert(data == continuous);
    data.fill(0);
    playback.Smooth(data.data(), 256, channels, false, false);
    for (size_t i = 0; i < channels * 256; ++i) {
      assert(data[i] == continuous[i] * (1.0f - std::min<size_t>(64, i / channels + 1) / 64.0f));
    }
    data.fill(0);
    playback.Smooth(data.data(), 256, channels, false, false);
    assert(std::all_of(data.begin(), data.end(), [](float x) { return x == 0; }));
    fill();
    playback.Smooth(data.data(), 256, channels, true, false);
    assert(data[0] == continuous[0] / 64);
    data.fill(0);
    playback.Smooth(data.data(), 256, channels, false, true);
    assert(std::all_of(data.begin(), data.end(), [](float x) { return x == 0; }));
  }
  std::puts("Playback reserve, short clips, continuity, mute and recovery passed.");
}
