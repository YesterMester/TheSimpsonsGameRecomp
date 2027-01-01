#pragma once
/**
 * @file        graphics/native_guest_renderer.h
 * @brief       Lets a game draw its own scene in place of the emulated picture
 *
 * By matas234 (TheSimpsonsGameRecomp fork). A game registers a renderer, which
 * then gets each frame's guest output to draw into. Whatever it leaves out or
 * fails at, the emulated picture is shown instead.
 */

#include <cstdint>
#include <string_view>

#include <rex/graphics/native_rhi.h>

namespace rex::graphics {

struct NativeGuestFrameInfo {
  uint64_t frame_index = 0;
  uint32_t output_width = 0;
  uint32_t output_height = 0;
  uint32_t display_width = 0;
  uint32_t display_height = 0;
  float aspect_ratio = 16.0f / 9.0f;

  // Owned by the active command processor. `cmd` and `guest_output` are valid
  // only during RenderFrame. `guest_output` arrives in ResourceState::kGuestOutput
  // (kCommon if `guest_output_is_new`) and must be back in kGuestOutput before
  // RenderFrame returns true.
  nrhi::Device* device = nullptr;
  nrhi::Cmd* cmd = nullptr;
  nrhi::Texture* guest_output = nullptr;
  bool guest_output_is_new = false;
  // The display gamma ramp the emulated output goes through, for each 10-bit
  // input: 10-bit red | green << 10 | blue << 20.
  const uint32_t* gamma_ramp = nullptr;
};

class NativeGuestRenderer {
 public:
  virtual ~NativeGuestRenderer() = default;
  virtual const char* name() const = 0;
  virtual bool Initialize(nrhi::Device* device) = 0;
  virtual void Shutdown() = 0;
  virtual void OnResize(uint32_t width, uint32_t height) = 0;
  // True if the frame is in `frame.guest_output`. False shows the emulated
  // frame, for videos, loading screens and the like.
  virtual bool RenderFrame(const NativeGuestFrameInfo& frame) = 0;
};

// Registers the game's renderer, or removes it (nullptr). Any thread.
void RegisterNativeGuestRenderer(NativeGuestRenderer* renderer);

// Whether a renderer is registered and has not failed.
bool IsNativeRenderActive();

// For the command processors, in IssueSwap: sets the renderer up on first use
// and draws the frame with it.
bool TryRenderNativeGuestOutput(const NativeGuestFrameInfo& frame);

// For the command processors, before `device` goes away.
void NotifyNativeGuestRendererDeviceShutdown(nrhi::Device* device);

// Shows the emulated picture for the rest of the session.
void ReportNativeRenderError(std::string_view reason);

}  // namespace rex::graphics
