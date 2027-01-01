/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#pragma once

#include <cstdio>
#include <mutex>
#include <queue>
#include <stack>

#include <rex/audio/audio_driver.h>
#include <rex/audio/sdl/playback.h>
#include <rex/thread.h>

#include <SDL3/SDL.h>

namespace rex::audio::sdl {

class SDLAudioDriver : public AudioDriver {
 public:
  SDLAudioDriver(memory::Memory* memory, rex::thread::Semaphore* semaphore);
  ~SDLAudioDriver() override;

  bool Initialize(size_t queue_capacity);
  void SubmitFrame(uint32_t frame_ptr) override;
  void Shutdown();

 protected:
  static void SDLCallback(void* userdata, SDL_AudioStream* stream, int additional_amount,
                          int total_amount);

  rex::thread::Semaphore* semaphore_ = nullptr;

  Playback playback_;
  SDL_AudioStream* sdl_stream_ = nullptr;
  bool sdl_initialized_ = false;
  // Optional raw audio diagnostics belong to this driver and close on shutdown.
  std::FILE* dump_ = nullptr;
  std::FILE* dump_timestamps_ = nullptr;
  uint8_t sdl_device_channels_ = 0;
  // Centre (dialogue) gain for the stereo downmix, from audio_dialogue_level.
  float stereo_center_gain_ = 0.0f;

  static const uint32_t frame_frequency_ = 48000;
  static const uint32_t frame_channels_ = 6;
  static const uint32_t channel_samples_ = 256;
  static const uint32_t frame_samples_ = frame_channels_ * channel_samples_;
  static const uint32_t frame_size_ = sizeof(float) * frame_samples_;
  std::queue<float*> frames_queued_ = {};
  std::stack<float*> frames_unused_ = {};
  std::mutex frames_mutex_ = {};

  // audio_log_underruns diagnostics, protected by frames_mutex_.
  uint32_t diag_played_frames_ = 0;
  uint32_t diag_underrun_frames_ = 0;
  uint32_t diag_submitted_frames_ = 0;
  uint32_t diag_silent_submitted_frames_ = 0;
  // Queue depth after each submission (sum and minimum).
  uint64_t diag_queue_sum_ = 0;
  uint32_t diag_queue_min_ = UINT32_MAX;
};

}  // namespace rex::audio::sdl
