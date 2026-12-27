// The command processor's part of temporal upscaling (temporal_upscale.h):
// which draws are jittered, the camera of the frame, and when the renderer
// copies the scene. The same for every renderer.
//
// The frames of The Simpsons Game (and of most games built the same way) go:
// shadow maps on surfaces of their own; a clear of the main surface (a depth
// clear without a test); the scene with depth tests on the main surface,
// interleaved with full-screen passes (ink outlines, shading) that don't test
// depth; another depth clear without a test; the HUD; the resolve to the
// frontbuffer. So the draws testing depth on the main surface (the pitch of the
// frontbuffer) are the scene, and the first depth clear after them starts the
// HUD.

#include <cmath>
#include <cstring>

#include <rex/graphics/command_processor.h>
#include <rex/graphics/pipeline/shader/shader.h>
#include <rex/graphics/registers.h>
#include <rex/logging.h>

namespace rex::graphics {

void CommandProcessor::TemporalBeforeDraw() {
  temporal_.draw_jittered = false;
  if (!temporal_.enabled || temporal_.scene_captured) {
    return;
  }
  const RegisterFile& regs = *register_file_;
  const xenos::EdramMode edram_mode = regs.Get<reg::RB_MODECONTROL>().edram_mode;
  if (edram_mode != xenos::EdramMode::kColorDepth && edram_mode != xenos::EdramMode::kDepthOnly) {
    return;
  }
  const auto depth_control = regs.Get<reg::RB_DEPTHCONTROL>();
  if (!depth_control.z_enable) {
    return;
  }
  const auto depth_info = regs.Get<reg::RB_DEPTH_INFO>();
  const uint32_t depth_base = depth_info.depth_base;
  if (depth_control.zfunc == xenos::CompareFunction::kAlways) {
    // A depth clear. Before the scene, the scene's own; after it, the HUD's.
    if (temporal_.scene_started && depth_control.z_write_enable &&
        depth_base == temporal_.scene_depth_base) {
      TemporalCaptureScene();
      temporal_.scene_captured = true;
    }
    return;
  }
  const auto surface = regs.Get<reg::RB_SURFACE_INFO>();
  // The main surface: single-sampled, the pitch of the frontbuffer (rounded up
  // to EDRAM tiles of 80 pixels).
  if (surface.msaa_samples != xenos::MsaaSamples::k1X || !temporal_.main_width ||
      surface.surface_pitch < temporal_.main_width ||
      surface.surface_pitch >= temporal_.main_width + xenos::kEdramTileWidthSamples) {
    return;
  }
  if (!temporal_.scene_started) {
    temporal_.scene_started = true;
    temporal_.scene_depth_base = depth_base;
    temporal_.scene_depth_format = depth_info.depth_format;
    temporal_.scene_pitch = surface.surface_pitch;
  } else if (depth_base != temporal_.scene_depth_base) {
    return;
  }
  if (!temporal_.scene_color_known && edram_mode == xenos::EdramMode::kColorDepth &&
      (regs.values[XE_GPU_REG_RB_COLOR_MASK] & 0xF)) {
    temporal_.scene_color_base = regs.Get<reg::RB_COLOR_INFO>().color_base;
    temporal_.scene_color_known = true;
  }
  temporal_.draw_jittered = true;

  // The camera, from the first two draws that agree.
  if (temporal_.camera.valid) {
    return;
  }
  const Shader* vertex_shader = active_vertex_shader_;
  if (!vertex_shader || !vertex_shader->is_ucode_analyzed()) {
    return;
  }
  auto layout_it = temporal_.layouts.find(vertex_shader->ucode_data_hash());
  if (layout_it == temporal_.layouts.end()) {
    SmoothTessellationLayout layout;
    const bool found = FindSmoothTessellationLayout(vertex_shader->ucode_disassembly(), layout);
    layout_it =
        temporal_.layouts.emplace(vertex_shader->ucode_data_hash(), std::make_pair(found, layout))
            .first;
  }
  if (!layout_it->second.first) {
    return;
  }
  const auto vte = regs.Get<reg::PA_CL_VTE_CNTL>();
  if (!vte.vport_x_scale_ena || !vte.vport_x_offset_ena || !vte.vport_y_scale_ena ||
      !vte.vport_y_offset_ena || !vte.vport_z_scale_ena || !vte.vport_z_offset_ena) {
    return;
  }
  const SmoothTessellationLayout& layout = layout_it->second.second;
  if (layout.clip_constant + 4 > 256 || layout.world_constant + 3 > 256) {
    return;
  }
  float clip_rows[16], world_rows[12];
  for (uint32_t i = 0; i < 16; ++i) {
    clip_rows[i] = regs.Get<float>(XE_GPU_REG_SHADER_CONSTANT_000_X + 4 * layout.clip_constant + i);
  }
  for (uint32_t i = 0; i < 12; ++i) {
    world_rows[i] =
        regs.Get<float>(XE_GPU_REG_SHADER_CONSTANT_000_X + 4 * layout.world_constant + i);
  }
  double view_projection[16];
  if (!temporal_upscale::ViewProjectionFromDraw(clip_rows, world_rows, view_projection)) {
    return;
  }
  if (!temporal_.candidate_valid ||
      !temporal_upscale::SameViewProjection(temporal_.candidate, view_projection)) {
    std::memcpy(temporal_.candidate, view_projection, sizeof(view_projection));
    temporal_.candidate_valid = true;
    return;
  }
  temporal_upscale::Camera& camera = temporal_.camera;
  std::memcpy(camera.view_projection, view_projection, sizeof(view_projection));
  camera.viewport_scale[0] = regs.Get<float>(XE_GPU_REG_PA_CL_VPORT_XSCALE);
  camera.viewport_offset[0] = regs.Get<float>(XE_GPU_REG_PA_CL_VPORT_XOFFSET);
  camera.viewport_scale[1] = regs.Get<float>(XE_GPU_REG_PA_CL_VPORT_YSCALE);
  camera.viewport_offset[1] = regs.Get<float>(XE_GPU_REG_PA_CL_VPORT_YOFFSET);
  camera.viewport_scale[2] = regs.Get<float>(XE_GPU_REG_PA_CL_VPORT_ZSCALE);
  camera.viewport_offset[2] = regs.Get<float>(XE_GPU_REG_PA_CL_VPORT_ZOFFSET);
  camera.valid = true;
}

void CommandProcessor::TemporalEndFrame(uint32_t frontbuffer_width, uint32_t frontbuffer_height) {
  temporal_.previous_camera = temporal_.camera;
  temporal_.camera = temporal_upscale::Camera();
  temporal_.candidate_valid = false;
  temporal_.scene_started = false;
  temporal_.scene_captured = false;
  temporal_.scene_color_known = false;
  temporal_.draw_jittered = false;
  temporal_.main_width = frontbuffer_width;
  temporal_.main_height = frontbuffer_height;
  temporal_.enabled = temporal_upscale::GetMode() != temporal_upscale::Mode::kOff &&
                      SupportsTemporalUpscaling() && frontbuffer_width && frontbuffer_height;
  if (!temporal_.enabled) {
    temporal_.jitter[0] = temporal_.jitter[1] = 0.0f;
    return;
  }
  // The output is wider than the render by the quality ratio.
  const uint32_t render_width = temporal_.render_width ? temporal_.render_width : frontbuffer_width;
  const uint32_t output_width =
      temporal_.output_width ? temporal_.output_width
                             : uint32_t(std::lround(render_width * temporal_upscale::GetOutputRatio()));
  temporal_.jitter_phase_count = temporal_upscale::GetJitterPhaseCount(render_width, output_width);
  temporal_.jitter_index = (temporal_.jitter_index + 1) % temporal_.jitter_phase_count;
  if (temporal_upscale::GetDebugView() == temporal_upscale::kDebugNoJitter) {
    temporal_.jitter[0] = temporal_.jitter[1] = 0.0f;
  } else {
    temporal_upscale::GetJitterOffset(temporal_.jitter_index, temporal_.jitter_phase_count,
                                      temporal_.jitter[0], temporal_.jitter[1]);
  }
}

}  // namespace rex::graphics
