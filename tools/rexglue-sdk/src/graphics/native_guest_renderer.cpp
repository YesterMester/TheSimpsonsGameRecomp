/**
 * @file        graphics/native_guest_renderer.cpp
 * @brief       Lets a game draw its own scene in place of the emulated picture
 *
 * By matas234 (TheSimpsonsGameRecomp fork).
 */

#include <rex/graphics/native_guest_renderer.h>

#include <atomic>
#include <mutex>

#include <rex/logging.h>

namespace rex::graphics {

namespace {

// Held while the renderer draws, so that it can't be removed halfway.
std::mutex g_mutex;
std::atomic<NativeGuestRenderer*> g_renderer{nullptr};
std::atomic<bool> g_failed{false};

// The renderer's state on the GPU thread (under g_mutex).
NativeGuestRenderer* g_initialized_renderer = nullptr;
nrhi::Device* g_initialized_device = nullptr;
uint32_t g_width = 0;
uint32_t g_height = 0;

void ShutdownInitialized() {
  if (g_initialized_renderer) {
    g_initialized_renderer->Shutdown();
  }
  g_initialized_renderer = nullptr;
  g_initialized_device = nullptr;
  g_width = g_height = 0;
}

}  // namespace

void RegisterNativeGuestRenderer(NativeGuestRenderer* renderer) {
  std::lock_guard lock(g_mutex);
  if (g_initialized_renderer != renderer) {
    ShutdownInitialized();
  }
  g_failed.store(false, std::memory_order_relaxed);
  g_renderer.store(renderer, std::memory_order_release);
  if (renderer) {
    REXGPU_INFO("Scene renderer: {}", renderer->name());
  }
}

bool IsNativeRenderActive() {
  return g_renderer.load(std::memory_order_acquire) != nullptr &&
         !g_failed.load(std::memory_order_relaxed);
}

bool TryRenderNativeGuestOutput(const NativeGuestFrameInfo& frame) {
  std::lock_guard lock(g_mutex);
  if (!IsNativeRenderActive()) {
    return false;
  }
  NativeGuestRenderer* const renderer = g_renderer.load(std::memory_order_acquire);
  if (g_initialized_renderer != renderer || g_initialized_device != frame.device) {
    ShutdownInitialized();
    if (!renderer->Initialize(frame.device)) {
      ReportNativeRenderError("it could not be set up on this graphics card");
      return false;
    }
    g_initialized_renderer = renderer;
    g_initialized_device = frame.device;
  }
  if (frame.output_width != g_width || frame.output_height != g_height) {
    g_width = frame.output_width;
    g_height = frame.output_height;
    renderer->OnResize(g_width, g_height);
  }
  return renderer->RenderFrame(frame) && IsNativeRenderActive();
}

void NotifyNativeGuestRendererDeviceShutdown(nrhi::Device* device) {
  std::lock_guard lock(g_mutex);
  if (g_initialized_device == device) {
    ShutdownInitialized();
  }
}

void ReportNativeRenderError(std::string_view reason) {
  if (!g_failed.exchange(true, std::memory_order_relaxed)) {
    NativeGuestRenderer* const renderer = g_renderer.load(std::memory_order_acquire);
    REXGPU_ERROR("Scene renderer {} stopped, using the normal one: {}",
                 renderer ? renderer->name() : "(none)", reason);
  }
}

}  // namespace rex::graphics
