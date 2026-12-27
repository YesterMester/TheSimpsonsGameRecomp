/**
 * Temporal upscaling (FSR 2, thirdparty/fsr2): what every renderer shares.
 *
 * The game's frames don't come with motion vectors or a jittered projection,
 * so the command processor makes them:
 *  - The depth-tested draws of the main surface are offset by a sub-pixel
 *    jitter (FSR 2's Halton sequence) through the viewport transform.
 *  - The camera's view-projection comes from the constants of a draw whose
 *    vertex shader computes both the clip and the world position (the skinned
 *    characters and most props, smooth_tessellation.h): clip rows times the
 *    inverse of the world rows. It is the same, to five decimals, in every such
 *    draw of a frame.
 *  - Just before the game clears depth for its HUD, the renderer copies the
 *    scene's color and depth. At the swap, the camera motion between the two
 *    frames' view-projections, applied to that depth, gives exact motion vectors
 *    for everything that moves with the camera.
 * FSR 2 then upscales the HUD-less scene, and the HUD (where the final frame
 * differs from the scene copy) is put back on top, so it never enters the
 * history.
 */

#pragma once

#include <cstdint>
#include <string_view>

namespace rex::graphics::temporal_upscale {

enum class Mode : uint32_t {
  kOff,
  kFsr2,
};

// temporal_upscaling.
Mode GetMode();
// The output size as a multiple of the render size (temporal_upscaling_quality):
// native 1.0 (anti-aliasing only), quality 1.5, balanced 1.7, performance 2.0,
// ultra_performance 3.0.
float GetOutputRatio();
// RCAS sharpening, 0 (off) to 1.
float GetSharpness();
// temporal_upscaling_debug.
enum DebugView : int32_t {
  kDebugOff,
  kDebugMotionVectors,
  kDebugHudMask,
  kDebugDepth,
  // The scene drawn without jitter.
  kDebugNoJitter,
  // FSR 2 without history (every frame a reset).
  kDebugNoHistory,
};
int32_t GetDebugView();

// FSR 2's jitter sequence: Halton (2, 3), in render pixels within [-0.5, 0.5).
int32_t GetJitterPhaseCount(uint32_t render_width, uint32_t display_width);
void GetJitterOffset(int32_t index, int32_t phase_count, float& x_out, float& y_out);

// The camera of a frame.
struct Camera {
  bool valid = false;
  // clip = view_projection * (world, 1), rows.
  double view_projection[16] = {};
  // The guest viewport transform from normalized device coordinates to guest
  // pixels and device depth (PA_CL_VPORT_*SCALE and *OFFSET).
  float viewport_scale[3] = {};
  float viewport_offset[3] = {};
};

// The view-projection of a draw computing the clip position from the rows
// c[clip...clip+3] (world-view-projection) and the world position from the
// rows c[world...world+2]: clip rows times the inverse of the world rows.
// False if the world rows can't be inverted.
bool ViewProjectionFromDraw(const float clip_rows[16], const float world_rows[12],
                            double view_projection_out[16]);
// Whether two view-projections are the same camera.
bool SameViewProjection(const double a[16], const double b[16]);
// Whether the camera moved too far between two frames for the history to be
// of use (a cut).
bool IsCameraCut(const Camera& current, const Camera& previous);

// Maps (x, y, depth, 1) of the current frame, in guest pixels and guest device
// depth, to the homogeneous (x, y, depth, w) of the same world point in the
// previous frame. Rows. False without both cameras.
bool BuildReprojection(const Camera& current, const Camera& previous, float matrix_out[16]);

// The camera as FSR 2 needs it for its depth heuristics.
struct Lens {
  // FSR 2's fDeviceToViewDepth.
  float device_to_view_depth[4] = {};
  float tan_half_fov_horizontal = 1.0f;
  // Nearer is a greater device depth.
  bool inverted_depth = false;
};
Lens GetLens(const Camera& camera, uint32_t width, uint32_t height);

// FSR 2's constant buffers (ffx_fsr2_private.h, ffx_fsr2.cpp), std140.
struct Fsr2Constants {
  int32_t render_size[2];
  int32_t max_render_size[2];
  int32_t display_size[2];
  int32_t input_color_resource_dimensions[2];
  int32_t luma_mip_dimensions[2];
  int32_t luma_mip_level_to_use;
  int32_t frame_index;
  float device_to_view_depth[4];
  float jitter_offset[2];
  float motion_vector_scale[2];
  float downscale_factor[2];
  float motion_vector_jitter_cancellation[2];
  float pre_exposure;
  float previous_frame_pre_exposure;
  float tan_half_fov;
  float jitter_phase_count;
  float delta_time;
  float dynamic_res_change_factor;
  float view_space_to_meters_factor;
};
struct Fsr2SpdConstants {
  uint32_t mips;
  uint32_t num_work_groups;
  uint32_t work_group_offset[2];
  uint32_t render_size[2];
};
struct Fsr2RcasConstants {
  uint32_t rcas_config[4];
};

// The luminance mip FSR 2 detects shading changes in (FFX_FSR2_SHADING_CHANGE_MIP_LEVEL).
constexpr uint32_t kFsr2ShadingChangeMipLevel = 4;

// SpdSetup (ffx_spd.h) for the luminance pyramid of the render size.
void SetupFsr2Spd(uint32_t render_width, uint32_t render_height, Fsr2SpdConstants& constants_out,
                  uint32_t& dispatch_x_out, uint32_t& dispatch_y_out);
// FsrRcasCon (ffx_fsr1.h) for a sharpness from 0 to 1.
void SetupFsr2Rcas(float sharpness, Fsr2RcasConstants& constants_out);
// FSR 2's lookup tables, as R16_SNORM: the lanczos 2 weights (128x1) and the
// maximum upsampling bias (16x16).
constexpr uint32_t kFsr2LanczosLutWidth = 128;
constexpr uint32_t kFsr2MaximumBiasLutSize = 16;
void GetFsr2LanczosLut(int16_t out[kFsr2LanczosLutWidth]);
void GetFsr2MaximumBiasLut(int16_t out[kFsr2MaximumBiasLutSize * kFsr2MaximumBiasLutSize]);

// The text of a file in thirdparty/fsr2 (for #include), or a string_view with
// a null data().
std::string_view GetFsr2SourceFile(std::string_view name);

}  // namespace rex::graphics::temporal_upscale
