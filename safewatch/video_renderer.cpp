/*
 * safewatch/video_renderer.cpp -- OpenGL 3.3 GPU YUV (NV12/YUV420P) -> RGBA
 * converter + cross-platform zero-copy HW surface interop:
 *   - Windows 11 : D3D11VA -> ID3D11VideoProcessor -> pooled WGL_NV_DX_interop2
 *   - Linux      : VAAPI -> DMA-BUF -> EGL_EXT_image_dma_buf_import -> GL shader
 *                  CUDA  -> cuGraphicsGLRegisterImage -> device-to-array -> GL shader
 */
#include "video_renderer.h"

#include <cstdio>
#include <cstring>

#ifdef SAFEWATCH_HAS_FFMPEG
extern "C" {
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixfmt.h>
}
#endif

#if defined(_WIN32)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <d3d11.h>
#  ifdef SAFEWATCH_HAS_FFMPEG
extern "C" {
#    include <libavutil/hwcontext_d3d11va.h>
}
#  endif
#elif defined(__linux__)
#  include <dlfcn.h>
#  include <unistd.h>
#endif

namespace safewatch {

namespace {

#if defined(NANOGUI_USE_OPENGL)

const char *kVertexShaderSrc = R"GLSL(
#version 330 core
out vec2 v_uv;
void main() {
    // Fullscreen triangle covering [-1, 1]^2; maps FBO bottom (row 0) -> uv.y = 0
    // so VideoFrame row 0 (top) lands at rgba_tex v=0 for right-side-up NanoVG sampling.
    vec2 pos = vec2((gl_VertexID == 1) ? 3.0 : -1.0,
                    (gl_VertexID == 2) ? 3.0 : -1.0);
    v_uv = pos * 0.5 + 0.5;
    gl_Position = vec4(pos, 0.0, 1.0);
}
)GLSL";

const char *kFragmentShaderSrc = R"GLSL(
#version 330 core
in vec2 v_uv;
out vec4 frag_color;

uniform sampler2D u_tex_y;
uniform sampler2D u_tex_u;
uniform sampler2D u_tex_v;
uniform int u_is_nv12;
uniform int u_full_range;
uniform int u_bt709;

void main() {
    float y_raw = texture(u_tex_y, v_uv).r;
    float u_raw;
    float v_raw;
    if (u_is_nv12 != 0) {
        vec2 uv = texture(u_tex_u, v_uv).rg;
        u_raw = uv.x;
        v_raw = uv.y;
    } else {
        u_raw = texture(u_tex_u, v_uv).r;
        v_raw = texture(u_tex_v, v_uv).r;
    }

    float y, cb, cr;
    if (u_full_range != 0) {
        y  = y_raw;
        cb = u_raw - 0.5;
        cr = v_raw - 0.5;
    } else {
        y  = (y_raw - 16.0 / 255.0) * (255.0 / 219.0);
        cb = (u_raw - 128.0 / 255.0) * (255.0 / 224.0);
        cr = (v_raw - 128.0 / 255.0) * (255.0 / 224.0);
    }

    vec3 rgb;
    if (u_bt709 != 0) {
        rgb.r = y + 1.5748 * cr;
        rgb.g = y - 0.187324 * cb - 0.468124 * cr;
        rgb.b = y + 1.8556 * cb;
    } else {
        rgb.r = y + 1.402 * cr;
        rgb.g = y - 0.344136 * cb - 0.714136 * cr;
        rgb.b = y + 1.772 * cb;
    }

    frag_color = vec4(clamp(rgb, 0.0, 1.0), 1.0);
}
)GLSL";

GLuint compile_shader(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512] = {};
        glGetShaderInfoLog(s, sizeof(log), nullptr, log);
        std::fprintf(stderr, "SafeWatch video shader compile error: %s\n", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

GLuint create_linear_tex_2d() {
    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return tex;
}

#endif // NANOGUI_USE_OPENGL

// ============================================================================
// Platform-specific Zero-Copy Dynamic ABI Definitions (no extra build SDKs)
// ============================================================================

#if defined(_WIN32) && defined(NANOGUI_USE_OPENGL) && defined(SAFEWATCH_HAS_FFMPEG)

#ifndef WGL_ACCESS_READ_ONLY_NV
#  define WGL_ACCESS_READ_ONLY_NV 0x0000
#endif

typedef HANDLE (WINAPI *PFNWGLDXOPENDEVICENVPROC)(void *dxDevice);
typedef BOOL   (WINAPI *PFNWGLDXCLOSEDEVICENVPROC)(HANDLE hDevice);
typedef HANDLE (WINAPI *PFNWGLDXREGISTEROBJECTNVPROC)(HANDLE hDevice, void *dxObject,
                                                      GLuint name, GLenum type, GLenum access);
typedef BOOL   (WINAPI *PFNWGLDXUNREGISTEROBJECTNVPROC)(HANDLE hDevice, HANDLE hObject);
typedef BOOL   (WINAPI *PFNWGLDXLOCKOBJECTSNVPROC)(HANDLE hDevice, GLint count, HANDLE *hObjects);
typedef BOOL   (WINAPI *PFNWGLDXUNLOCKOBJECTSNVPROC)(HANDLE hDevice, GLint count, HANDLE *hObjects);

struct WglDxApi {
    bool tried = false;
    bool ok = false;
    PFNWGLDXOPENDEVICENVPROC       open_device = nullptr;
    PFNWGLDXCLOSEDEVICENVPROC      close_device = nullptr;
    PFNWGLDXREGISTEROBJECTNVPROC   register_obj = nullptr;
    PFNWGLDXUNREGISTEROBJECTNVPROC unregister_obj = nullptr;
    PFNWGLDXLOCKOBJECTSNVPROC      lock_objs = nullptr;
    PFNWGLDXUNLOCKOBJECTSNVPROC    unlock_objs = nullptr;

    bool ensure_loaded() {
        if (tried) return ok;
        tried = true;
        auto load = [](const char *name) { return reinterpret_cast<void *>(wglGetProcAddress(name)); };
        open_device    = reinterpret_cast<PFNWGLDXOPENDEVICENVPROC>(load("wglDXOpenDeviceNV"));
        close_device   = reinterpret_cast<PFNWGLDXCLOSEDEVICENVPROC>(load("wglDXCloseDeviceNV"));
        register_obj   = reinterpret_cast<PFNWGLDXREGISTEROBJECTNVPROC>(load("wglDXRegisterObjectNV"));
        unregister_obj = reinterpret_cast<PFNWGLDXUNREGISTEROBJECTNVPROC>(load("wglDXUnregisterObjectNV"));
        lock_objs      = reinterpret_cast<PFNWGLDXLOCKOBJECTSNVPROC>(load("wglDXLockObjectsNV"));
        unlock_objs    = reinterpret_cast<PFNWGLDXUNLOCKOBJECTSNVPROC>(load("wglDXUnlockObjectsNV"));
        ok = (open_device && close_device && register_obj && unregister_obj && lock_objs && unlock_objs);
        return ok;
    }
};

#endif // _WIN32

#if defined(__linux__) && defined(NANOGUI_USE_OPENGL) && defined(SAFEWATCH_HAS_FFMPEG)

// ---- VAAPI DRM PRIME + EGL DMA-BUF ABI ----
constexpr uint32_t kVaExportReadOnly       = 0x0001u;
constexpr uint32_t kVaExportSeparateLayers = 0x0004u;
constexpr uint32_t kVaMemTypeDrmPrime2     = 0x40000000u;

constexpr uint32_t kDrmFourccR8   = ('R') | ('8' << 8) | (' ' << 16) | (' ' << 24);
constexpr uint32_t kDrmFourccGR88 = ('G') | ('R' << 8) | ('8' << 16) | ('8' << 24);
constexpr uint64_t kDrmModInvalid = 0x00ffffffffffffffULL;

constexpr int kEglNone                   = 0x3038;
constexpr int kEglWidth                  = 0x3057;
constexpr int kEglHeight                 = 0x3056;
constexpr int kEglLinuxDmaBufExt         = 0x3270;
constexpr int kEglLinuxDrmFourccExt      = 0x3271;
constexpr int kEglDmaBufPlane0FdExt      = 0x3272;
constexpr int kEglDmaBufPlane0OffsetExt  = 0x3273;
constexpr int kEglDmaBufPlane0PitchExt   = 0x3274;
constexpr int kEglDmaBufPlane0ModLoExt   = 0x3443;
constexpr int kEglDmaBufPlane0ModHiExt   = 0x3444;

struct VaDrmPrimeDesc {
    uint32_t fourcc;
    uint32_t width;
    uint32_t height;
    uint32_t num_objects;
    struct {
        int fd;
        uint32_t size;
        uint64_t drm_format_modifier;
    } objects[4];
    uint32_t num_layers;
    struct {
        uint32_t drm_format;
        uint32_t num_planes;
        uint32_t object_index[4];
        uint32_t offset[4];
        uint32_t pitch[4];
    } layers[4];
};

struct VaEglApi {
    bool tried = false;
    bool ok = false;

    int (*va_export_surface)(void *dpy, uint32_t surface, uint32_t mem_type,
                             uint32_t flags, void *descriptor) = nullptr;
    void *(*egl_get_current_display)() = nullptr;
    const char *(*egl_query_string)(void *dpy, int name) = nullptr;
    void *(*egl_create_image_khr)(void *dpy, void *ctx, unsigned target,
                                  void *buf, const int *attribs) = nullptr;
    unsigned (*egl_destroy_image_khr)(void *dpy, void *img) = nullptr;
    void (*gl_egl_image_target_tex2d)(GLenum target, void *img) = nullptr;

    bool ensure_loaded() {
        if (tried) return ok;
        tried = true;

        void *libva = dlopen("libva.so.2", RTLD_LAZY | RTLD_LOCAL);
        void *libegl = dlopen("libEGL.so.1", RTLD_LAZY | RTLD_LOCAL);
        if (!libva || !libegl)
            return false;

        va_export_surface = reinterpret_cast<decltype(va_export_surface)>(
            dlsym(libva, "vaExportSurfaceHandle"));
        egl_get_current_display = reinterpret_cast<decltype(egl_get_current_display)>(
            dlsym(libegl, "eglGetCurrentDisplay"));
        egl_query_string = reinterpret_cast<decltype(egl_query_string)>(
            dlsym(libegl, "eglQueryString"));

        auto egl_get_proc = reinterpret_cast<void *(*)(const char *)>(
            dlsym(libegl, "eglGetProcAddress"));
        if (egl_get_proc) {
            egl_create_image_khr = reinterpret_cast<decltype(egl_create_image_khr)>(
                egl_get_proc("eglCreateImageKHR"));
            egl_destroy_image_khr = reinterpret_cast<decltype(egl_destroy_image_khr)>(
                egl_get_proc("eglDestroyImageKHR"));
            gl_egl_image_target_tex2d = reinterpret_cast<decltype(gl_egl_image_target_tex2d)>(
                egl_get_proc("glEGLImageTargetTexture2DOES"));
        }
        if (!gl_egl_image_target_tex2d) {
            gl_egl_image_target_tex2d = reinterpret_cast<decltype(gl_egl_image_target_tex2d)>(
                glfwGetProcAddress("glEGLImageTargetTexture2DOES"));
        }

        if (!va_export_surface || !egl_get_current_display || !egl_create_image_khr ||
            !egl_destroy_image_khr || !gl_egl_image_target_tex2d)
            return false;

        void *dpy = egl_get_current_display();
        if (!dpy)
            return false; // X11/GLX context: fall back cleanly to NV12 upload

        if (egl_query_string) {
            const char *exts = egl_query_string(dpy, 0x3055 /* EGL_EXTENSIONS */);
            if (!exts || std::strstr(exts, "EGL_EXT_image_dma_buf_import") == nullptr)
                return false;
        }

        ok = true;
        return true;
    }
};

// ---- CUDA Driver + OpenGL Interop ABI (64-bit Linux) ----
constexpr int kCuMemTypeDevice = 2;
constexpr int kCuMemTypeArray  = 3;
constexpr unsigned kCuGraphicsWriteDiscard = 2;

struct CuMemcpy2DAbi {
    size_t srcXInBytes;
    size_t srcY;
    int srcMemoryType;
    const void *srcHost;
    uintptr_t srcDevice;
    void *srcArray;
    size_t srcPitch;

    size_t dstXInBytes;
    size_t dstY;
    int dstMemoryType;
    void *dstHost;
    uintptr_t dstDevice;
    void *dstArray;
    size_t dstPitch;

    size_t WidthInBytes;
    size_t Height;
};

struct CudaGlApi {
    bool tried = false;
    bool ok = false;

    int (*ctx_push)(void *ctx) = nullptr;
    int (*ctx_pop)(void **pctx) = nullptr;
    int (*gl_register_image)(void **res, GLuint image, GLenum target, unsigned flags) = nullptr;
    int (*unregister_res)(void *res) = nullptr;
    int (*map_res)(unsigned count, void **res, void *stream) = nullptr;
    int (*unmap_res)(unsigned count, void **res, void *stream) = nullptr;
    int (*subres_array)(void **arr, void *res, unsigned array_idx, unsigned mip_lvl) = nullptr;
    int (*memcpy_2d)(const CuMemcpy2DAbi *copy) = nullptr;

    bool ensure_loaded() {
        if (tried) return ok;
        tried = true;
        void *lib = dlopen("libcuda.so.1", RTLD_LAZY | RTLD_LOCAL);
        if (!lib)
            return false;
        ctx_push          = reinterpret_cast<decltype(ctx_push)>(dlsym(lib, "cuCtxPushCurrent_v2"));
        ctx_pop           = reinterpret_cast<decltype(ctx_pop)>(dlsym(lib, "cuCtxPopCurrent_v2"));
        gl_register_image = reinterpret_cast<decltype(gl_register_image)>(dlsym(lib, "cuGraphicsGLRegisterImage"));
        unregister_res    = reinterpret_cast<decltype(unregister_res)>(dlsym(lib, "cuGraphicsUnregisterResource"));
        map_res           = reinterpret_cast<decltype(map_res)>(dlsym(lib, "cuGraphicsMapResources"));
        unmap_res         = reinterpret_cast<decltype(unmap_res)>(dlsym(lib, "cuGraphicsUnmapResources"));
        subres_array      = reinterpret_cast<decltype(subres_array)>(dlsym(lib, "cuGraphicsSubResourceGetMappedArray"));
        memcpy_2d         = reinterpret_cast<decltype(memcpy_2d)>(dlsym(lib, "cuMemcpy2D_v2"));
        ok = (ctx_push && ctx_pop && gl_register_image && unregister_res &&
              map_res && unmap_res && subres_array && memcpy_2d);
        return ok;
    }
};

#endif // __linux__

} // namespace

// ============================================================================
// Interop State Definitions
// ============================================================================

struct ZeroCopySlotState {
#if defined(_WIN32) && defined(NANOGUI_USE_OPENGL) && defined(SAFEWATCH_HAS_FFMPEG)
    ID3D11Texture2D *d3d_rgba = nullptr;
    ID3D11VideoProcessorEnumerator *vp_enum = nullptr;
    ID3D11VideoProcessor *vp = nullptr;
    ID3D11VideoProcessorOutputView *vp_out = nullptr;
    GLuint gl_interop_tex = 0;
    GLuint gl_interop_fbo = 0;
    HANDLE wgl_handle = nullptr;
    int d3d_w = 0;
    int d3d_h = 0;
#elif defined(__linux__) && defined(NANOGUI_USE_OPENGL) && defined(SAFEWATCH_HAS_FFMPEG)
    void *cuda_ctx = nullptr;
    void *cuda_res_y = nullptr;
    void *cuda_res_u = nullptr;
    int cuda_w = 0;
    int cuda_h = 0;
#endif
};

struct VideoTextureRenderer::InteropContext {
#if defined(_WIN32) && defined(NANOGUI_USE_OPENGL) && defined(SAFEWATCH_HAS_FFMPEG)
    WglDxApi wgl;
    ID3D11Device *d3d_dev = nullptr;
    HANDLE wgl_device = nullptr;
    bool d3d_failed = false;
#elif defined(__linux__) && defined(NANOGUI_USE_OPENGL) && defined(SAFEWATCH_HAS_FFMPEG)
    VaEglApi va_egl;
    CudaGlApi cuda_gl;
#endif
};

VideoTextureSlot::VideoTextureSlot() = default;
VideoTextureSlot::~VideoTextureSlot() = default;
VideoTextureSlot::VideoTextureSlot(VideoTextureSlot &&) noexcept = default;
VideoTextureSlot &VideoTextureSlot::operator=(VideoTextureSlot &&) noexcept = default;

VideoTextureRenderer::VideoTextureRenderer()
    : m_interop(std::make_unique<InteropContext>()) {}

VideoTextureRenderer::~VideoTextureRenderer() {
    shutdown();
}

void VideoTextureRenderer::shutdown() {
#if defined(_WIN32) && defined(NANOGUI_USE_OPENGL) && defined(SAFEWATCH_HAS_FFMPEG)
    if (m_interop && m_interop->wgl_device && m_interop->wgl.close_device) {
        m_interop->wgl.close_device(m_interop->wgl_device);
        m_interop->wgl_device = nullptr;
        m_interop->d3d_dev = nullptr;
    }
#endif
#if defined(NANOGUI_USE_OPENGL)
    if (m_program) {
        glDeleteProgram(m_program);
        m_program = 0;
    }
    if (m_vao) {
        glDeleteVertexArrays(1, &m_vao);
        m_vao = 0;
    }
#endif
    m_init_tried = false;
}

bool VideoTextureRenderer::ensure_program() {
#if !defined(NANOGUI_USE_OPENGL)
    return false;
#else
    if (m_program)
        return true;
    if (m_init_tried)
        return false;
    m_init_tried = true;

    GLuint vs = compile_shader(GL_VERTEX_SHADER, kVertexShaderSrc);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, kFragmentShaderSrc);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        return false;
    }

    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);

    GLint linked = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &linked);
    if (!linked) {
        char log[512] = {};
        glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
        std::fprintf(stderr, "SafeWatch video shader link error: %s\n", log);
        glDeleteProgram(prog);
        return false;
    }

    m_program = prog;
    m_loc_tex_y      = glGetUniformLocation(prog, "u_tex_y");
    m_loc_tex_u      = glGetUniformLocation(prog, "u_tex_u");
    m_loc_tex_v      = glGetUniformLocation(prog, "u_tex_v");
    m_loc_is_nv12    = glGetUniformLocation(prog, "u_is_nv12");
    m_loc_full_range = glGetUniformLocation(prog, "u_full_range");
    m_loc_bt709      = glGetUniformLocation(prog, "u_bt709");

    glGenVertexArrays(1, &m_vao);
    return true;
#endif
}

void VideoTextureRenderer::destroy_slot_zc(VideoTextureSlot &slot) {
    if (!slot.zc)
        return;
#if defined(_WIN32) && defined(NANOGUI_USE_OPENGL) && defined(SAFEWATCH_HAS_FFMPEG)
    auto &z = *slot.zc;
    if (z.wgl_handle && m_interop && m_interop->wgl_device && m_interop->wgl.unregister_obj) {
        m_interop->wgl.unregister_obj(m_interop->wgl_device, z.wgl_handle);
        z.wgl_handle = nullptr;
    }
    if (z.gl_interop_fbo) { glDeleteFramebuffers(1, &z.gl_interop_fbo); z.gl_interop_fbo = 0; }
    if (z.gl_interop_tex) { glDeleteTextures(1, &z.gl_interop_tex); z.gl_interop_tex = 0; }
    if (z.vp_out)   { z.vp_out->Release();   z.vp_out = nullptr; }
    if (z.vp)       { z.vp->Release();       z.vp = nullptr; }
    if (z.vp_enum)  { z.vp_enum->Release();  z.vp_enum = nullptr; }
    if (z.d3d_rgba) { z.d3d_rgba->Release(); z.d3d_rgba = nullptr; }
    z.d3d_w = z.d3d_h = 0;
#elif defined(__linux__) && defined(NANOGUI_USE_OPENGL) && defined(SAFEWATCH_HAS_FFMPEG)
    auto &z = *slot.zc;
    if (z.cuda_ctx && m_interop && m_interop->cuda_gl.ok) {
        void *prev = nullptr;
        if (m_interop->cuda_gl.ctx_push(z.cuda_ctx) == 0) {
            if (z.cuda_res_y) { m_interop->cuda_gl.unregister_res(z.cuda_res_y); z.cuda_res_y = nullptr; }
            if (z.cuda_res_u) { m_interop->cuda_gl.unregister_res(z.cuda_res_u); z.cuda_res_u = nullptr; }
            m_interop->cuda_gl.ctx_pop(&prev);
        }
    }
    z.cuda_ctx = nullptr;
    z.cuda_w = z.cuda_h = 0;
#endif
    slot.zc.reset();
}

void VideoTextureRenderer::destroy_slot(VideoTextureSlot &slot) {
    destroy_slot_zc(slot);
    if (slot.nvg_image > 0 && slot.nvg_ctx) {
        nvgDeleteImage(slot.nvg_ctx, slot.nvg_image);
        slot.nvg_image = 0;
    }
#if defined(NANOGUI_USE_OPENGL)
    if (slot.fbo)      { glDeleteFramebuffers(1, &slot.fbo); slot.fbo = 0; }
    if (slot.tex_rgba) { glDeleteTextures(1, &slot.tex_rgba); slot.tex_rgba = 0; }
    if (slot.tex_y)    { glDeleteTextures(1, &slot.tex_y); slot.tex_y = 0; }
    if (slot.tex_u)    { glDeleteTextures(1, &slot.tex_u); slot.tex_u = 0; }
    if (slot.tex_v)    { glDeleteTextures(1, &slot.tex_v); slot.tex_v = 0; }
#endif
    slot.width = 0;
    slot.height = 0;
    slot.format = VideoPixelFormat::None;
    slot.uploaded_gen = 0;
    slot.nvg_ctx = nullptr;
}

bool VideoTextureRenderer::ensure_rgba_target(NVGcontext *ctx, VideoTextureSlot &slot, int w, int h) {
#if !defined(NANOGUI_USE_OPENGL)
    (void)ctx; (void)slot; (void)w; (void)h;
    return false;
#else
    if (slot.width == w && slot.height == h &&
        slot.tex_rgba != 0 && slot.fbo != 0 && slot.nvg_image > 0) {
        return true;
    }

    // Recreate RGBA target & NanoVG handle when dimensions change.
    if (slot.nvg_image > 0 && slot.nvg_ctx) {
        nvgDeleteImage(slot.nvg_ctx, slot.nvg_image);
        slot.nvg_image = 0;
    }
    if (slot.fbo)      { glDeleteFramebuffers(1, &slot.fbo); slot.fbo = 0; }
    if (slot.tex_rgba) { glDeleteTextures(1, &slot.tex_rgba); slot.tex_rgba = 0; }

    slot.tex_rgba = create_linear_tex_2d();
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);

    glGenFramebuffers(1, &slot.fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, slot.fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, slot.tex_rgba, 0);
    GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        std::fprintf(stderr, "SafeWatch video FBO incomplete: 0x%x\n", status);
        destroy_slot(slot);
        return false;
    }

    slot.nvg_ctx = ctx;
    slot.nvg_image = nvglCreateImageFromHandleGL3(ctx, slot.tex_rgba, w, h, NVG_IMAGE_NODELETE);
    if (slot.nvg_image <= 0) {
        destroy_slot(slot);
        return false;
    }

    slot.width = w;
    slot.height = h;
    return true;
#endif
}

bool VideoTextureRenderer::ensure_yuv_storage(NVGcontext *ctx, VideoTextureSlot &slot,
                                              int w, int h, VideoPixelFormat fmt) {
#if !defined(NANOGUI_USE_OPENGL)
    (void)ctx; (void)slot; (void)w; (void)h; (void)fmt;
    return false;
#else
    if (!ensure_rgba_target(ctx, slot, w, h))
        return false;

    if (slot.format == fmt && slot.tex_y != 0 && slot.tex_u != 0 &&
        (fmt != VideoPixelFormat::YUV420P || slot.tex_v != 0)) {
        return true;
    }

    destroy_slot_zc(slot);
    if (slot.tex_y) { glDeleteTextures(1, &slot.tex_y); slot.tex_y = 0; }
    if (slot.tex_u) { glDeleteTextures(1, &slot.tex_u); slot.tex_u = 0; }
    if (slot.tex_v) { glDeleteTextures(1, &slot.tex_v); slot.tex_v = 0; }

    const int cw = (w + 1) / 2;
    const int ch = (h + 1) / 2;

    slot.tex_y = create_linear_tex_2d();
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, w, h, 0, GL_RED, GL_UNSIGNED_BYTE, nullptr);

    if (fmt == VideoPixelFormat::NV12 || fmt == VideoPixelFormat::HwCUDA || fmt == VideoPixelFormat::HwVAAPI) {
        slot.tex_u = create_linear_tex_2d();
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RG8, cw, ch, 0, GL_RG, GL_UNSIGNED_BYTE, nullptr);
    } else {
        slot.tex_u = create_linear_tex_2d();
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, cw, ch, 0, GL_RED, GL_UNSIGNED_BYTE, nullptr);
        slot.tex_v = create_linear_tex_2d();
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, cw, ch, 0, GL_RED, GL_UNSIGNED_BYTE, nullptr);
    }

    slot.format = fmt;
    return true;
#endif
}

void VideoTextureRenderer::run_yuv_shader(const VideoTextureSlot &slot, int w, int h,
                                          bool is_nv12, bool full_range, bool bt709) {
#if defined(NANOGUI_USE_OPENGL)
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, slot.tex_y);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, slot.tex_u);
    if (!is_nv12 && slot.tex_v) {
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D, slot.tex_v);
    }

    glBindFramebuffer(GL_FRAMEBUFFER, slot.fbo);
    glViewport(0, 0, w, h);

    glUseProgram(m_program);
    glUniform1i(m_loc_tex_y, 0);
    glUniform1i(m_loc_tex_u, 1);
    glUniform1i(m_loc_tex_v, 2);
    glUniform1i(m_loc_is_nv12, is_nv12 ? 1 : 0);
    glUniform1i(m_loc_full_range, full_range ? 1 : 0);
    glUniform1i(m_loc_bt709, bt709 ? 1 : 0);

    glBindVertexArray(m_vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
#else
    (void)slot; (void)w; (void)h; (void)is_nv12; (void)full_range; (void)bt709;
#endif
}

bool VideoTextureRenderer::upload_zero_copy(NVGcontext *ctx, VideoTextureSlot &slot,
                                            const VideoFrame &frame) {
#if !defined(NANOGUI_USE_OPENGL) || !defined(SAFEWATCH_HAS_FFMPEG)
    (void)ctx; (void)slot; (void)frame;
    return false;
#else
    const AVFrame *avf = frame.hw_frame.get();
    if (!avf || !avf->hw_frames_ctx)
        return false;

    auto *frames_ctx = reinterpret_cast<AVHWFramesContext *>(avf->hw_frames_ctx->data);
    if (!frames_ctx || !frames_ctx->device_ctx)
        return false;

    const int w = frame.width;
    const int h = frame.height;

#if defined(_WIN32)
    // ========================================================================
    // Windows 11 Zero-Copy: D3D11VA -> ID3D11VideoProcessor -> WGL_NV_DX_interop2
    // ========================================================================
    if (frame.format == VideoPixelFormat::HwD3D11 && avf->format == AV_PIX_FMT_D3D11) {
        if (m_interop->d3d_failed || !m_interop->wgl.ensure_loaded())
            return false;

        auto *d3d11 = reinterpret_cast<AVD3D11VADeviceContext *>(frames_ctx->device_ctx->hwctx);
        auto *src_tex = reinterpret_cast<ID3D11Texture2D *>(avf->data[0]);
        UINT slice = static_cast<UINT>(reinterpret_cast<intptr_t>(avf->data[1]));
        if (!d3d11 || !d3d11->device || !d3d11->video_device || !d3d11->video_context || !src_tex)
            return false;

        if (!m_interop->wgl_device) {
            m_interop->wgl_device = m_interop->wgl.open_device(d3d11->device);
            if (!m_interop->wgl_device) {
                m_interop->d3d_failed = true;
                return false;
            }
            m_interop->d3d_dev = d3d11->device;
        } else if (m_interop->d3d_dev != d3d11->device) {
            return false;
        }

        if (!ensure_rgba_target(ctx, slot, w, h))
            return false;

        // Allocate & register the static per-stream D3D11 RGBA8 texture ONCE
        // (avoids per-frame register/unregister leaks in AMD Windows GL drivers).
        if (!slot.zc || slot.zc->d3d_w != w || slot.zc->d3d_h != h || !slot.zc->wgl_handle) {
            destroy_slot_zc(slot);
            slot.zc = std::make_unique<ZeroCopySlotState>();
            auto &z = *slot.zc;

            D3D11_TEXTURE2D_DESC td{};
            td.Width = static_cast<UINT>(w);
            td.Height = static_cast<UINT>(h);
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(d3d11->device->CreateTexture2D(&td, nullptr, &z.d3d_rgba)) || !z.d3d_rgba) {
                destroy_slot_zc(slot);
                return false;
            }

            D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
            cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
            cd.InputWidth = static_cast<UINT>(w);
            cd.InputHeight = static_cast<UINT>(h);
            cd.OutputWidth = static_cast<UINT>(w);
            cd.OutputHeight = static_cast<UINT>(h);
            cd.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

            if (FAILED(d3d11->video_device->CreateVideoProcessorEnumerator(&cd, &z.vp_enum)) ||
                FAILED(d3d11->video_device->CreateVideoProcessor(z.vp_enum, 0, &z.vp))) {
                destroy_slot_zc(slot);
                return false;
            }

            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
            ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
            ovd.Texture2D.MipSlice = 0;
            if (FAILED(d3d11->video_device->CreateVideoProcessorOutputView(
                    z.d3d_rgba, z.vp_enum, &ovd, &z.vp_out))) {
                destroy_slot_zc(slot);
                return false;
            }

            z.gl_interop_tex = create_linear_tex_2d();
            z.wgl_handle = m_interop->wgl.register_obj(
                m_interop->wgl_device, z.d3d_rgba, z.gl_interop_tex,
                GL_TEXTURE_2D, WGL_ACCESS_READ_ONLY_NV);
            if (!z.wgl_handle) {
                destroy_slot_zc(slot);
                m_interop->d3d_failed = true;
                return false;
            }

            glGenFramebuffers(1, &z.gl_interop_fbo);
            z.d3d_w = w;
            z.d3d_h = h;
            slot.format = VideoPixelFormat::HwD3D11;
        }

        auto &z = *slot.zc;
        ID3D11VideoProcessorInputView *vp_in = nullptr;
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
        ivd.FourCC = 0;
        ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        ivd.Texture2D.MipSlice = 0;
        ivd.Texture2D.ArraySlice = slice;

        if (FAILED(d3d11->video_device->CreateVideoProcessorInputView(
                src_tex, z.vp_enum, &ivd, &vp_in)) || !vp_in) {
            return false;
        }

        // Serialize D3D11 immediate context with FFmpeg decoder threads.
        if (d3d11->lock)
            d3d11->lock(d3d11->lock_ctx);

        D3D11_VIDEO_PROCESSOR_COLOR_SPACE cs{};
        cs.Usage = 0; // Playback
        cs.RGB_Range = 0; // Full 0-255 RGB output
        cs.YCbCr_Matrix = frame.bt709 ? 1u : 0u;
        cs.YCbCr_xvYCC = 0;
        cs.Nominal_Range = frame.full_range ? 1u : 0u; // 1 = 0..255, 0 = 16..235
        d3d11->video_context->VideoProcessorSetStreamColorSpace(z.vp, 0, &cs);

        RECT rect{0, 0, w, h};
        d3d11->video_context->VideoProcessorSetStreamSourceRect(z.vp, 0, TRUE, &rect);
        d3d11->video_context->VideoProcessorSetStreamDestRect(z.vp, 0, TRUE, &rect);
        d3d11->video_context->VideoProcessorSetOutputTargetRect(z.vp, TRUE, &rect);

        D3D11_VIDEO_PROCESSOR_STREAM stream_desc{};
        stream_desc.Enable = TRUE;
        stream_desc.pInputSurface = vp_in;
        HRESULT hr = d3d11->video_context->VideoProcessorBlt(z.vp, z.vp_out, 0, 1, &stream_desc);

        if (d3d11->unlock)
            d3d11->unlock(d3d11->lock_ctx);
        vp_in->Release();

        if (FAILED(hr))
            return false;

        // GPU-to-GPU blit from locked D3D11 interop texture into slot.tex_rgba
        // so NanoVG always samples a plain GL texture without holding WGL locks.
        if (!m_interop->wgl.lock_objs(m_interop->wgl_device, 1, &z.wgl_handle))
            return false;

        glDisable(GL_SCISSOR_TEST);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, z.gl_interop_fbo);
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, z.gl_interop_tex, 0);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, slot.fbo);
        glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);

        m_interop->wgl.unlock_objs(m_interop->wgl_device, 1, &z.wgl_handle);
        return true;
    }

#elif defined(__linux__)
    // ========================================================================
    // Linux Intel/AMD Zero-Copy: VAAPI -> DMA-BUF -> EGLImage -> GL shader
    // ========================================================================
    if (frame.format == VideoPixelFormat::HwVAAPI && avf->format == AV_PIX_FMT_VAAPI) {
        if (!m_interop->va_egl.ensure_loaded())
            return false;

        // AVVAAPIDeviceContext's first member is `VADisplay display` (void*).
        void *va_dpy = *reinterpret_cast<void *const *>(frames_ctx->device_ctx->hwctx);
        uint32_t surface_id = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(avf->data[3]));
        if (!va_dpy || surface_id == 0xFFFFFFFFu)
            return false;

        VaDrmPrimeDesc desc{};
        int va_rc = m_interop->va_egl.va_export_surface(
            va_dpy, surface_id, kVaMemTypeDrmPrime2,
            kVaExportReadOnly | kVaExportSeparateLayers, &desc);
        if (va_rc != 0)
            return false;

        auto close_fds = [&]() {
            for (uint32_t i = 0; i < desc.num_objects && i < 4; ++i) {
                if (desc.objects[i].fd >= 0) {
                    ::close(desc.objects[i].fd);
                    desc.objects[i].fd = -1;
                }
            }
        };

        // Expect 2-layer NV12 (layer 0 = R8 Y, layer 1 = GR88 UV).
        if (desc.num_layers < 2 ||
            desc.layers[0].drm_format != kDrmFourccR8 ||
            desc.layers[1].drm_format != kDrmFourccGR88) {
            close_fds();
            return false;
        }

        if (!slot.tex_y) slot.tex_y = create_linear_tex_2d();
        if (!slot.tex_u) slot.tex_u = create_linear_tex_2d();

        void *egl_dpy = m_interop->va_egl.egl_get_current_display();
        auto make_plane_image = [&](int layer_idx, int pw, int ph) -> void * {
            const auto &layer = desc.layers[layer_idx];
            uint32_t obj_idx = layer.object_index[0];
            if (obj_idx >= desc.num_objects)
                return nullptr;
            const auto &obj = desc.objects[obj_idx];
            int attribs[24];
            int k = 0;
            attribs[k++] = kEglWidth;                 attribs[k++] = pw;
            attribs[k++] = kEglHeight;                attribs[k++] = ph;
            attribs[k++] = kEglLinuxDrmFourccExt;     attribs[k++] = static_cast<int>(layer.drm_format);
            attribs[k++] = kEglDmaBufPlane0FdExt;     attribs[k++] = obj.fd;
            attribs[k++] = kEglDmaBufPlane0OffsetExt; attribs[k++] = static_cast<int>(layer.offset[0]);
            attribs[k++] = kEglDmaBufPlane0PitchExt;  attribs[k++] = static_cast<int>(layer.pitch[0]);
            if (obj.drm_format_modifier != kDrmModInvalid) {
                attribs[k++] = kEglDmaBufPlane0ModLoExt;
                attribs[k++] = static_cast<int>(obj.drm_format_modifier & 0xffffffffULL);
                attribs[k++] = kEglDmaBufPlane0ModHiExt;
                attribs[k++] = static_cast<int>((obj.drm_format_modifier >> 32) & 0xffffffffULL);
            }
            attribs[k++] = kEglNone;
            return m_interop->va_egl.egl_create_image_khr(
                egl_dpy, nullptr, kEglLinuxDmaBufExt, nullptr, attribs);
        };

        void *img_y = make_plane_image(0, w, h);
        void *img_u = make_plane_image(1, (w + 1) / 2, (h + 1) / 2);
        if (!img_y || !img_u) {
            if (img_y) m_interop->va_egl.egl_destroy_image_khr(egl_dpy, img_y);
            if (img_u) m_interop->va_egl.egl_destroy_image_khr(egl_dpy, img_u);
            close_fds();
            return false;
        }

        while (glGetError() != GL_NO_ERROR) {}
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, slot.tex_y);
        m_interop->va_egl.gl_egl_image_target_tex2d(GL_TEXTURE_2D, img_y);
        GLenum err_y = glGetError();

        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, slot.tex_u);
        m_interop->va_egl.gl_egl_image_target_tex2d(GL_TEXTURE_2D, img_u);
        GLenum err_u = glGetError();

        if (err_y != GL_NO_ERROR || err_u != GL_NO_ERROR ||
            !ensure_rgba_target(ctx, slot, w, h)) {
            m_interop->va_egl.egl_destroy_image_khr(egl_dpy, img_y);
            m_interop->va_egl.egl_destroy_image_khr(egl_dpy, img_u);
            close_fds();
            return false;
        }

        run_yuv_shader(slot, w, h, true, frame.full_range, frame.bt709);
        glFlush();
        slot.format = VideoPixelFormat::HwVAAPI;

        m_interop->va_egl.egl_destroy_image_khr(egl_dpy, img_y);
        m_interop->va_egl.egl_destroy_image_khr(egl_dpy, img_u);
        close_fds();
        return true;
    }

    // ========================================================================
    // Linux NVIDIA Zero-Copy: CUDA (NVDEC) -> cuGraphicsGLRegisterImage -> GL
    // ========================================================================
    if (frame.format == VideoPixelFormat::HwCUDA && avf->format == AV_PIX_FMT_CUDA) {
        if (frames_ctx->sw_format != AV_PIX_FMT_NV12)
            return false; // Let P010 fall back to 10->8 bit path
        if (!m_interop->cuda_gl.ensure_loaded())
            return false;

        // AVCUDADeviceContext's first two members are `CUcontext cuda_ctx` and `CUstream stream`.
        void *const *cu_hw = reinterpret_cast<void *const *>(frames_ctx->device_ctx->hwctx);
        void *cu_ctx = cu_hw ? cu_hw[0] : nullptr;
        void *cu_stream = cu_hw ? cu_hw[1] : nullptr;
        if (!cu_ctx)
            return false;

        if (!ensure_yuv_storage(ctx, slot, w, h, VideoPixelFormat::HwCUDA))
            return false;

        void *prev_cu_ctx = nullptr;
        if (m_interop->cuda_gl.ctx_push(cu_ctx) != 0)
            return false;

        auto pop_ctx = [&]() { m_interop->cuda_gl.ctx_pop(&prev_cu_ctx); };

        // Register slot.tex_y and slot.tex_u ONCE per resolution.
        if (!slot.zc || slot.zc->cuda_w != w || slot.zc->cuda_h != h ||
            !slot.zc->cuda_res_y || !slot.zc->cuda_res_u) {
            pop_ctx();
            destroy_slot_zc(slot);
            if (m_interop->cuda_gl.ctx_push(cu_ctx) != 0)
                return false;

            slot.zc = std::make_unique<ZeroCopySlotState>();
            slot.zc->cuda_ctx = cu_ctx;
            if (m_interop->cuda_gl.gl_register_image(
                    &slot.zc->cuda_res_y, slot.tex_y, GL_TEXTURE_2D, kCuGraphicsWriteDiscard) != 0 ||
                m_interop->cuda_gl.gl_register_image(
                    &slot.zc->cuda_res_u, slot.tex_u, GL_TEXTURE_2D, kCuGraphicsWriteDiscard) != 0) {
                pop_ctx();
                destroy_slot_zc(slot);
                return false;
            }
            slot.zc->cuda_w = w;
            slot.zc->cuda_h = h;
        }

        void *resources[2] = {slot.zc->cuda_res_y, slot.zc->cuda_res_u};
        if (m_interop->cuda_gl.map_res(2, resources, cu_stream) != 0) {
            pop_ctx();
            return false;
        }

        void *arr_y = nullptr;
        void *arr_u = nullptr;
        bool copied = false;
        if (m_interop->cuda_gl.subres_array(&arr_y, resources[0], 0, 0) == 0 &&
            m_interop->cuda_gl.subres_array(&arr_u, resources[1], 0, 0) == 0 &&
            arr_y && arr_u) {
            const int cw = (w + 1) / 2;
            const int ch = (h + 1) / 2;

            CuMemcpy2DAbi cp_y{};
            cp_y.srcMemoryType = kCuMemTypeDevice;
            cp_y.srcDevice     = reinterpret_cast<uintptr_t>(avf->data[0]);
            cp_y.srcPitch      = static_cast<size_t>(avf->linesize[0]);
            cp_y.dstMemoryType = kCuMemTypeArray;
            cp_y.dstArray      = arr_y;
            cp_y.WidthInBytes  = static_cast<size_t>(w);
            cp_y.Height        = static_cast<size_t>(h);

            CuMemcpy2DAbi cp_u{};
            cp_u.srcMemoryType = kCuMemTypeDevice;
            cp_u.srcDevice     = reinterpret_cast<uintptr_t>(avf->data[1]);
            cp_u.srcPitch      = static_cast<size_t>(avf->linesize[1]);
            cp_u.dstMemoryType = kCuMemTypeArray;
            cp_u.dstArray      = arr_u;
            cp_u.WidthInBytes  = static_cast<size_t>(cw * 2);
            cp_u.Height        = static_cast<size_t>(ch);

            copied = (m_interop->cuda_gl.memcpy_2d(&cp_y) == 0 &&
                      m_interop->cuda_gl.memcpy_2d(&cp_u) == 0);
        }

        m_interop->cuda_gl.unmap_res(2, resources, cu_stream);
        pop_ctx();

        if (!copied)
            return false;

        run_yuv_shader(slot, w, h, true, frame.full_range, frame.bt709);
        return true;
    }
#endif // _WIN32 / __linux__

    return false;
#endif
}

bool VideoTextureRenderer::upload_frame(NVGcontext *ctx, VideoTextureSlot &slot,
                                        VideoFrame &frame,
                                        bool *used_zero_copy,
                                        bool *zc_permanently_failed) {
    if (used_zero_copy) *used_zero_copy = false;
    if (zc_permanently_failed) *zc_permanently_failed = false;

#if !defined(NANOGUI_USE_OPENGL)
    (void)ctx; (void)slot;
    frame.release_hw_frame();
    return false;
#else
    if (!ctx || !frame.valid()) {
        frame.release_hw_frame();
        return false;
    }
    if (!ensure_program()) {
        frame.release_hw_frame();
        return false;
    }

    // Save GL state we touch so NanoGUI / NanoVG sees an untouched context.
    GLint prev_fbo = 0, prev_read_fbo = 0, prev_prog = 0, prev_vao = 0, prev_active = 0;
    GLint prev_align = 4, prev_row_len = 0;
    GLint prev_vp[4] = {};
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prev_fbo);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prev_read_fbo);
    glGetIntegerv(GL_CURRENT_PROGRAM, &prev_prog);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &prev_vao);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prev_active);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &prev_align);
    glGetIntegerv(GL_UNPACK_ROW_LENGTH, &prev_row_len);
    glGetIntegerv(GL_VIEWPORT, prev_vp);
    GLboolean prev_scissor = glIsEnabled(GL_SCISSOR_TEST);
    GLboolean prev_blend   = glIsEnabled(GL_BLEND);
    GLboolean prev_depth   = glIsEnabled(GL_DEPTH_TEST);
    GLboolean prev_cull    = glIsEnabled(GL_CULL_FACE);

    bool ok = false;

    // 1. Try true GPU-to-GPU zero-copy path first when we have a HW AVFrame.
    if (frame.is_hw_zero_copy()) {
        if (upload_zero_copy(ctx, slot, frame)) {
            ok = true;
            slot.uploaded_gen = frame.generation;
            if (used_zero_copy) *used_zero_copy = true;
        } else {
            // Interop unavailable on this GL context/driver: transfer this frame
            // immediately and signal the decoder thread to stage off the UI thread.
            if (zc_permanently_failed) *zc_permanently_failed = true;
            transfer_hw_frame_to_sw(frame);
        }
    }

    // 2. Standard GPU-accelerated planar NV12 / YUV420P upload + GL shader.
    if (!ok && !frame.is_hw_zero_copy() && frame.valid()) {
        if (ensure_yuv_storage(ctx, slot, frame.width, frame.height, frame.format)) {
            const int w = frame.width;
            const int h = frame.height;
            const int cw = (w + 1) / 2;
            const int ch = (h + 1) / 2;

            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);

            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, slot.tex_y);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RED, GL_UNSIGNED_BYTE,
                            frame.plane_y.data());

            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, slot.tex_u);
            if (frame.format == VideoPixelFormat::NV12) {
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, cw, ch, GL_RG, GL_UNSIGNED_BYTE,
                                frame.plane_u.data());
            } else {
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, cw, ch, GL_RED, GL_UNSIGNED_BYTE,
                                frame.plane_u.data());
                glActiveTexture(GL_TEXTURE2);
                glBindTexture(GL_TEXTURE_2D, slot.tex_v);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, cw, ch, GL_RED, GL_UNSIGNED_BYTE,
                                frame.plane_v.data());
            }

            run_yuv_shader(slot, w, h, frame.format == VideoPixelFormat::NV12,
                           frame.full_range, frame.bt709);
            slot.uploaded_gen = frame.generation;
            ok = true;
        }
    }

    // Always drop the ref-counted HW AVFrame immediately so the decoder DPB never backs up.
    frame.release_hw_frame();

    // Restore GL state
    if (prev_scissor) glEnable(GL_SCISSOR_TEST);
    if (prev_blend)   glEnable(GL_BLEND);
    if (prev_depth)   glEnable(GL_DEPTH_TEST);
    if (prev_cull)    glEnable(GL_CULL_FACE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, prev_align);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, prev_row_len);
    glBindVertexArray(prev_vao);
    glUseProgram(prev_prog);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, prev_fbo);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, prev_read_fbo);
    glViewport(prev_vp[0], prev_vp[1], prev_vp[2], prev_vp[3]);
    glActiveTexture(prev_active);

    return ok;
#endif
}

} // namespace safewatch
