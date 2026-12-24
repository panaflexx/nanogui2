/*
 * safewatch/video_renderer.h -- GPU YUV (NV12 / YUV420P) -> RGBA converter
 * and true zero-copy hardware surface importer targeting OpenGL textures
 * wrapped for NanoVG.
 *
 * Zero-copy paths (automatic fallback to NV12 CPU upload if unavailable):
 *   Windows 11 : D3D11VA -> ID3D11VideoProcessor -> pooled WGL_NV_DX_interop2
 *   Linux      : VAAPI -> DMA-BUF -> EGLImage -> GL shader
 *                CUDA  -> cuGraphicsGLRegisterImage -> device-to-array -> GL shader
 *
 * Designed to be invoked on the main OpenGL thread during Screen::draw_contents()
 * (before nvgBeginFrame) so NanoVG's own GL state is never disturbed.
 */
#pragma once

#include "video_stream.h"

#include <nanogui/opengl.h>

#include <cstdint>
#include <memory>

namespace safewatch {

/// Opaque per-slot platform zero-copy interop state (WGL/D3D11 or CUDA-GL handles).
struct ZeroCopySlotState;

/// Per-stream GPU texture set (planar Y/UV or Y/U/V -> RGBA FBO -> NanoVG image).
struct VideoTextureSlot {
    VideoTextureSlot();
    ~VideoTextureSlot();
    VideoTextureSlot(VideoTextureSlot &&) noexcept;
    VideoTextureSlot &operator=(VideoTextureSlot &&) noexcept;
    VideoTextureSlot(const VideoTextureSlot &) = delete;
    VideoTextureSlot &operator=(const VideoTextureSlot &) = delete;

    int width = 0;
    int height = 0;
    VideoPixelFormat format = VideoPixelFormat::None;
    uint64_t uploaded_gen = 0;

    GLuint tex_y = 0;
    GLuint tex_u = 0;
    GLuint tex_v = 0;
    GLuint tex_rgba = 0;
    GLuint fbo = 0;

    int nvg_image = 0;
    NVGcontext *nvg_ctx = nullptr;

    std::unique_ptr<ZeroCopySlotState> zc;
};

/// Shared OpenGL 3.3 shader program + zero-copy interop coordinator that turns
/// decoded VideoFrames (HW zero-copy or planar NV12/YUV420P) into RGBA8 textures
/// directly usable by nvgImagePattern().
class VideoTextureRenderer {
public:
    VideoTextureRenderer();
    ~VideoTextureRenderer();

    VideoTextureRenderer(const VideoTextureRenderer &) = delete;
    VideoTextureRenderer &operator=(const VideoTextureRenderer &) = delete;

    /// Upload `frame` (zero-copy GPU-to-GPU if possible, else NV12/YUV420P shader)
    /// into `slot.tex_rgba`. Releases `frame.hw_frame` before returning so the
    /// decoder's DPB pool never stalls.
    /// `used_zero_copy` is set to true when rendered without a CPU pixel copy.
    /// `zc_permanently_failed` is set to true if interop failed on this GL context
    /// so the caller can tell the decoder thread to transfer off the UI thread.
    bool upload_frame(NVGcontext *ctx, VideoTextureSlot &slot, VideoFrame &frame,
                      bool *used_zero_copy = nullptr,
                      bool *zc_permanently_failed = nullptr);

    /// Release all GL, NanoVG, and zero-copy interop resources owned by `slot`.
    void destroy_slot(VideoTextureSlot &slot);

    /// Release shared shader program, VAO, and interop device handle (call while GL context is current).
    void shutdown();

private:
    struct InteropContext;

    bool ensure_program();
    bool ensure_rgba_target(NVGcontext *ctx, VideoTextureSlot &slot, int w, int h);
    bool ensure_yuv_storage(NVGcontext *ctx, VideoTextureSlot &slot,
                            int w, int h, VideoPixelFormat fmt);
    void run_yuv_shader(const VideoTextureSlot &slot, int w, int h,
                        bool is_nv12, bool full_range, bool bt709);

    bool upload_zero_copy(NVGcontext *ctx, VideoTextureSlot &slot, const VideoFrame &frame);
    void destroy_slot_zc(VideoTextureSlot &slot);

    GLuint m_program = 0;
    GLuint m_vao = 0;
    GLint m_loc_tex_y = -1;
    GLint m_loc_tex_u = -1;
    GLint m_loc_tex_v = -1;
    GLint m_loc_is_nv12 = -1;
    GLint m_loc_full_range = -1;
    GLint m_loc_bt709 = -1;
    bool m_init_tried = false;

    std::unique_ptr<InteropContext> m_interop;
};

} // namespace safewatch
