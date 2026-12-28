/*
    src/screen.cpp -- Top-level widget and interface between NanoGUI and GLFW

    A significant redesign of this code was contributed by Christian Schueller.

    NanoGUI was developed by Wenzel Jakob <wenzel.jakob@epfl.ch>.
    The widget drawing code is based on the NanoVG demo application
    by Mikko Mononen.

    All rights reserved. Use of this source code is governed by a
    BSD-style license that can be found in the LICENSE.txt file.
*/

#include <mutex>
#include <nanogui/screen.h>
#include <chrono>
#include <nanogui/theme.h>
#include <nanogui/opengl.h>
#include <nanogui/window.h>
#include <nanogui/popup.h>
#include <nanogui/menu.h>
#include <nanogui/popupbutton.h>
#include <nanogui/metal.h>
#include <nanogui/textbox.h>
#include <nanogui/textarea.h>
#include <nanogui/checkbox.h>
#include <nanogui/combobox.h>
#include <nanogui/scrollpanel.h>
#include <nanogui/zoomscrollpanel.h>

#include <algorithm>
#include <map>
#include <iostream>
#include <cstring>
#include <cstdint>

#if defined(EMSCRIPTEN)
#  include <emscripten/emscripten.h>
#  include <emscripten/html5.h>
#endif

#if defined(_WIN32)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  undef APIENTRY

#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
# endif
#  include <windows.h>

#  define GLFW_EXPOSE_NATIVE_WGL
#  define GLFW_EXPOSE_NATIVE_WIN32
#  include <GLFW/glfw3native.h>
#endif

/* Allow enforcing the GL2 implementation of NanoVG */

#if defined(NANOGUI_USE_OPENGL) || defined(NANOGUI_USE_GLES)
#  if defined(NANOGUI_USE_OPENGL)
#    define NANOVG_GL3_IMPLEMENTATION
#  elif defined(NANOGUI_USE_GLES)
#    define NANOVG_GLES2_IMPLEMENTATION
#  endif
#  include <nanovg_gl.h>
#  include "opengl_check.h"
#elif defined(NANOGUI_USE_METAL)
#  include <nanovg_mtl.h>
#endif

#if defined(__APPLE__)
#  define GLFW_EXPOSE_NATIVE_COCOA 1
#  include <GLFW/glfw3native.h>
#elif defined(NANOGUI_WAYLAND)
#  define GLFW_EXPOSE_NATIVE_WAYLAND 1
#  include <GLFW/glfw3native.h>
#endif

#include <nanogui/gestures.h>

#if !defined(GL_RGBA_FLOAT_MODE)
#  define GL_RGBA_FLOAT_MODE 0x8820
#endif

NAMESPACE_BEGIN(nanogui)

/* Window coordinates to logical pixels (defined with the cursor callback) */
static Vector2i logical_cursor(double x, double y, float pixel_ratio);

std::map<GLFWwindow*, Screen*> __nanogui_screens;

#if defined(NANOGUI_GLAD)
static bool glad_initialized = false;
#endif

/* Calculate pixel ratio for hi-dpi devices. */
static float get_pixel_ratio(GLFWwindow* window) {
#if defined(EMSCRIPTEN)
    return emscripten_get_device_pixel_ratio();
#elif defined(NANOGUI_WAYLAND)
    // Prefer GLFW's logical vs physical size (works for Wayland and others).
    Vector2i fb_size, size;
    glfwGetFramebufferSize(window, &fb_size[0], &fb_size[1]);
    glfwGetWindowSize(window, &size[0], &size[1]);
    if (size.x() <= 0)
        return 1.f;
    float r = (float)fb_size.x() / (float)size.x();
    return r >= 1.f ? r : 1.f;
#elif defined(_WIN32)
    HWND hwnd = glfwGetWin32Window(window);
    HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    /* The following function only exists on Windows 8.1+, but we don't want to make that a dependency */
    static HRESULT(WINAPI * GetDpiForMonitor_)(HMONITOR, UINT, UINT*, UINT*) = nullptr;
    static bool GetDpiForMonitor_tried = false;

    if (!GetDpiForMonitor_tried) {
        auto shcore = LoadLibrary(TEXT("shcore"));
        if (shcore)
            GetDpiForMonitor_ = (decltype(GetDpiForMonitor_))GetProcAddress(shcore, "GetDpiForMonitor");
        GetDpiForMonitor_tried = true;
    }

    if (GetDpiForMonitor_) {
        uint32_t dpi_x, dpi_y;
        if (GetDpiForMonitor_(monitor, 0 /* effective DPI */, &dpi_x, &dpi_y) == S_OK)
            return dpi_x / 96.0;
    }
    return 1.f;
#elif defined(__linux__)
    (void)window;

    float ratio = 1.0f;
    FILE* fp;
    /* Try to read the pixel ratio from KDEs config */
    auto currentDesktop = std::getenv("XDG_CURRENT_DESKTOP");
    if (currentDesktop && currentDesktop == std::string("KDE")) {
        fp = popen("kreadconfig5 --group KScreen --key ScaleFactor", "r");
        if (!fp)
            return 1;

        if (fscanf(fp, "%f", &ratio) != 1)
            return 1;
    }
    else {
        /* Try to read the pixel ratio from GTK */
        fp = popen("gsettings get org.gnome.desktop.interface scaling-factor", "r");
        if (!fp)
            return 1;

        int ratioInt = 1;
        if (fscanf(fp, "uint32 %i", &ratioInt) != 1)
            return 1;
        ratio = ratioInt;
    }
    if (pclose(fp) != 0)
        return 1;
    return ratio >= 1 ? ratio : 1;
#else
    Vector2i fb_size, size;
    glfwGetFramebufferSize(window, &fb_size[0], &fb_size[1]);
    glfwGetWindowSize(window, &size[0], &size[1]);
    return (float)fb_size[0] / (float)size[0];
#endif
}

#if defined(EMSCRIPTEN)
static EM_BOOL nanogui_emscripten_resize_callback(int eventType, const EmscriptenUiEvent*, void*) {
    double ratio = emscripten_get_device_pixel_ratio();

    int w1, h1;
    emscripten_get_canvas_element_size("#canvas", &w1, &h1);

    double w2, h2;
    emscripten_get_element_css_size("#canvas", &w2, &h2);

    double w3 = w2 * ratio, h3 = h2 * ratio;

    if (w1 != (int)w3 || h1 != (int)h3)
        emscripten_set_canvas_element_size("#canvas", w3, h3);

    for (auto it : __nanogui_screens) {
        Screen* screen = it.second;
        screen->resize_event(Vector2i((int)w2, (int)h2));
        screen->redraw();
    }

    return true;
}
#endif

Screen::Screen()
    : WidgetCRTP<Screen>(nullptr), m_glfw_window(nullptr), m_nvg_context(nullptr),
    m_cursor(Cursor::Arrow), m_background(0.3f, 0.3f, 0.32f, 1.f),
    m_shutdown_glfw(false), m_fullscreen(false), m_depth_buffer(false),
    m_stencil_buffer(false), m_float_buffer(false), m_redraw(false) {
    DebugName = "Screen";
    memset(m_cursors, 0, sizeof(GLFWcursor*) * (size_t)Cursor::CursorCount);
#if defined(NANOGUI_USE_OPENGL)
    GLint n_stencil_bits = 0, n_depth_bits = 0;
    GLboolean float_mode;
    CHK(glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,
        GL_DEPTH, GL_FRAMEBUFFER_ATTACHMENT_DEPTH_SIZE, &n_depth_bits));
    CHK(glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,
        GL_STENCIL, GL_FRAMEBUFFER_ATTACHMENT_STENCIL_SIZE, &n_stencil_bits));
    CHK(glGetBooleanv(GL_RGBA_FLOAT_MODE, &float_mode));
    m_depth_buffer = n_depth_bits > 0;
    m_stencil_buffer = n_stencil_bits > 0;
    m_float_buffer = (bool)float_mode;
#endif
}

Screen::Screen(const Vector2i& size, const std::string& caption, bool resizable,
    bool fullscreen, bool depth_buffer, bool stencil_buffer,
    bool float_buffer, unsigned int gl_major, unsigned int gl_minor)
    : WidgetCRTP<Screen>(nullptr), m_glfw_window(nullptr), m_nvg_context(nullptr),
    m_cursor(Cursor::Arrow), m_background(0.3f, 0.3f, 0.32f, 1.f), m_caption(caption),
    m_shutdown_glfw(false), m_fullscreen(fullscreen), m_depth_buffer(depth_buffer),
    m_stencil_buffer(stencil_buffer), m_float_buffer(float_buffer), m_redraw(false) {
    memset(m_cursors, 0, sizeof(GLFWcursor*) * (int)Cursor::CursorCount);

#if defined(NANOGUI_USE_OPENGL)
    glfwWindowHint(GLFW_CLIENT_API, GLFW_OPENGL_API);

    /* Request a forward compatible OpenGL gl_major.gl_minor core profile context.
       Default value is an OpenGL 3.3 core profile context. */
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, gl_major);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, gl_minor);
    glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, GL_TRUE);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
#elif defined(NANOGUI_USE_GLES)
    glfwWindowHint(GLFW_CLIENT_API, GLFW_OPENGL_ES_API);
    glfwWindowHint(GLFW_CONTEXT_CREATION_API, GLFW_EGL_CONTEXT_API);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, NANOGUI_GLES_VERSION);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 0);
#elif defined(NANOGUI_USE_METAL)
    glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
    m_stencil_buffer = stencil_buffer = false;
#else
#  error Did not select a graphics API!
#endif

    int color_bits = 8, depth_bits = 0, stencil_bits = 0;

    if (stencil_buffer && !depth_buffer)
        throw std::runtime_error(
            "Screen::Screen(): stencil_buffer = True requires depth_buffer = True");
    if (depth_buffer)
        depth_bits = 32;
    if (stencil_buffer) {
        depth_bits = 24;
        stencil_bits = 8;
    }
    if (m_float_buffer)
        color_bits = 16;

    glfwWindowHint(GLFW_RED_BITS, color_bits);
    glfwWindowHint(GLFW_GREEN_BITS, color_bits);
    glfwWindowHint(GLFW_BLUE_BITS, color_bits);
    glfwWindowHint(GLFW_ALPHA_BITS, color_bits);
    glfwWindowHint(GLFW_STENCIL_BITS, stencil_bits);
    glfwWindowHint(GLFW_DEPTH_BITS, depth_bits);

#if (defined(NANOGUI_USE_OPENGL) || defined(NANOGUI_USE_METAL)) && defined(GLFW_FLOATBUFFER)
    glfwWindowHint(GLFW_FLOATBUFFER, m_float_buffer ? GL_TRUE : GL_FALSE);
#else
    m_float_buffer = false;
#endif
#if defined(__APPLE__)
    // macOS live-resize: avoid Cocoa clearing the NSView to black while the
    // GLFW window is being dragged (CoreAnimation fills before next display).
    // Needs to be set BEFORE glfwCreateWindow creates the NSWindow.
    glfwWindowHint(GLFW_COCOA_GRAPHICS_SWITCHING, GLFW_FALSE);
#endif

    glfwWindowHint(GLFW_VISIBLE, GL_FALSE);
    glfwWindowHint(GLFW_RESIZABLE, resizable ? GL_TRUE : GL_FALSE);
#if defined(NANOGUI_WAYLAND)
    // Avoid glfwShowWindow -> focus errors on Wayland; compositor handles focus.
    glfwWindowHint(GLFW_FOCUS_ON_SHOW, GLFW_FALSE);
#endif

    for (int i = 0; i < 2; ++i) {
        if (fullscreen) {
            GLFWmonitor* monitor = glfwGetPrimaryMonitor();
            const GLFWvidmode* mode = glfwGetVideoMode(monitor);
            m_glfw_window = glfwCreateWindow(mode->width, mode->height,
                caption.c_str(), monitor, nullptr);
        }
        else {
            m_glfw_window = glfwCreateWindow(size.x(), size.y(),
                caption.c_str(), nullptr, nullptr);
        }

        if (m_glfw_window == nullptr && m_float_buffer) {
            m_float_buffer = false;
#if defined(GLFW_FLOATBUFFER)
            glfwWindowHint(GLFW_FLOATBUFFER, GL_FALSE);
#endif
            fprintf(stderr, "Could not allocate floating point framebuffer, retrying without..\n");
        }
        else {
            break;
        }
    }

#if defined(NANOGUI_USE_OPENGL)
    if (m_float_buffer) {
        GLboolean float_mode;
        CHK(glGetBooleanv(GL_RGBA_FLOAT_MODE, &float_mode));
        if (!float_mode) {
            fprintf(stderr, "Could not allocate floating point framebuffer.\n");
            m_float_buffer = false;
        }
    }
#endif

    if (!m_glfw_window) {
        (void)gl_major; (void)gl_minor;
#if defined(NANOGUI_USE_OPENGL)
        throw std::runtime_error("Could not create an OpenGL " +
            std::to_string(gl_major) + "." +
            std::to_string(gl_minor) + " context!");
#elif defined(NANOGUI_USE_GLES)
        throw std::runtime_error("Could not create a GLES 2 context!");
#elif defined(NANOGUI_USE_METAL)
        throw std::runtime_error(
            "Could not create a GLFW window for rendering using Metal!");
#endif
    }

#if defined(NANOGUI_USE_OPENGL) || defined(NANOGUI_USE_GLES)
    glfwMakeContextCurrent(m_glfw_window);
#endif

    glfwSetInputMode(m_glfw_window, GLFW_CURSOR, GLFW_CURSOR_NORMAL);

#if defined(NANOGUI_GLAD)
    if (!glad_initialized) {
        glad_initialized = true;
        if (!gladLoadGLLoader((GLADloadproc)glfwGetProcAddress))
            throw std::runtime_error("Could not initialize GLAD!");
        glGetError(); // pull and ignore unhandled errors like GL_INVALID_ENUM
    }
#endif

    glfwGetFramebufferSize(m_glfw_window, &m_fbsize[0], &m_fbsize[1]);

#if defined(NANOGUI_USE_OPENGL) || defined(NANOGUI_USE_GLES)
    CHK(glViewport(0, 0, m_fbsize[0], m_fbsize[1]));
    CHK(glClearColor(m_background[0], m_background[1],
        m_background[2], m_background[3]));
    CHK(glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT |
        GL_STENCIL_BUFFER_BIT));

    glfwSwapInterval(0);
#if !defined(NANOGUI_WAYLAND)
    // On Wayland, swapping a still-hidden surface is either illegal or hangs
    // waiting for a frame callback. First present is after set_visible(true).
    glfwSwapBuffers(m_glfw_window);
#endif
#endif

#if defined(__APPLE__)
    /* Poll for events once before starting a potentially
       lengthy loading process. This is needed to be
       classified as "interactive" by other software such
       as iTerm2 */

    glfwPollEvents();
#endif

    /* Propagate GLFW events to the appropriate Screen instance */
    glfwSetCursorPosCallback(m_glfw_window,
        [](GLFWwindow* w, double x, double y) {
            auto it = __nanogui_screens.find(w);
            if (it == __nanogui_screens.end())
                return;
            Screen* s = it->second;
            if (!s->m_process_events || input_blocked())
                return;
            s->cursor_pos_callback_event(x, y);
        }
    );

    glfwSetMouseButtonCallback(m_glfw_window,
        [](GLFWwindow* w, int button, int action, int modifiers) {
            auto it = __nanogui_screens.find(w);
            if (it == __nanogui_screens.end())
                return;
            Screen* s = it->second;
            if (!s->m_process_events || input_blocked())
                return;
            s->mouse_button_callback_event(button, action, modifiers);
        }
    );

    glfwSetKeyCallback(m_glfw_window,
        [](GLFWwindow* w, int key, int scancode, int action, int mods) {
            auto it = __nanogui_screens.find(w);
            if (it == __nanogui_screens.end())
                return;
            Screen* s = it->second;
            if (!s->m_process_events || input_blocked())
                return;
            s->key_callback_event(key, scancode, action, mods);
        }
    );

    glfwSetCharCallback(m_glfw_window,
        [](GLFWwindow* w, unsigned int codepoint) {
            auto it = __nanogui_screens.find(w);
            if (it == __nanogui_screens.end())
                return;
            Screen* s = it->second;
            if (!s->m_process_events || input_blocked())
                return;
            s->char_callback_event(codepoint);
        }
    );

    glfwSetDropCallback(m_glfw_window,
        [](GLFWwindow* w, int count, const char** filenames) {
            auto it = __nanogui_screens.find(w);
            if (it == __nanogui_screens.end())
                return;
            Screen* s = it->second;
            if (!s->m_process_events || input_blocked())
                return;
            s->drop_callback_event(count, filenames);
        }
    );

    glfwSetScrollCallback(m_glfw_window,
        [](GLFWwindow* w, double x, double y) {
            auto it = __nanogui_screens.find(w);
            if (it == __nanogui_screens.end())
                return;
            Screen* s = it->second;
            if (!s->m_process_events || input_blocked())
                return;
            s->scroll_callback_event(x, y);
        }
    );

    /* Touchpad pinch on X11 (XInput 2.4, a nanogui2 GLFW addition): the
     * zoom path Wayland's and macOS's pinch use. GLFW gives the spread's
     * ratio since the last event; zoom_event takes a change (macOS's
     * magnification, 0 = none) that ZoomScrollPanel applies as
     * 1 + 5 * change, so (ratio - 1) / 5 zooms with the fingers. */
    glfwSetPinchCallback(m_glfw_window,
        [](GLFWwindow* w, int phase, double scale, double, double x, double y) {
            auto it = __nanogui_screens.find(w);
            if (it == __nanogui_screens.end())
                return;
            Screen* s = it->second;
            if (!s->m_process_events || input_blocked())
                return;
            if (phase != GLFW_GESTURE_UPDATE || !(scale > 0.0) || !std::isfinite(scale) ||
                std::fabs(scale - 1.0) < 1e-6)
                return;
            s->zoom_callback_event((std::clamp(scale, 0.5, 2.0) - 1.0) / 5.0,
                                   logical_cursor(x, y, s->m_pixel_ratio));
        }
    );

    /* React to framebuffer size events -- includes window
       size events and also catches things like dragging
       a window from a Retina-capable screen to a normal
       screen on Mac OS X */
    glfwSetFramebufferSizeCallback(m_glfw_window,
        [](GLFWwindow* w, int width, int height) {
            auto it = __nanogui_screens.find(w);
            if (it == __nanogui_screens.end())
                return;
            Screen* s = it->second;

            if (!s->m_process_events)
                return;

            s->resize_callback_event(width, height);
#if defined(_WIN32)
            /* Win32: WM_SIZE is delivered from inside the nested
               sizing modal loop, so glfwWaitEvents has not returned.
               Layout + swap here or the GL contents stay frozen until
               the drag ends. */
#if defined(NANOGUI_USE_OPENGL) || defined(NANOGUI_USE_GLES)
            glfwMakeContextCurrent(w);
#endif
            s->draw_all();
#endif
        }
    );
#if defined(_WIN32)
    /* Win32 live-resize: dragging a border/corner runs a nested modal
       loop (WM_ENTERSIZEMOVE).  glfwWaitEvents is blocked until the
       drag ends, so the mainloop cannot paint.  GLFW still delivers
       WM_SIZE (windowSize) and WM_PAINT (windowRefresh) on this
       thread — redraw immediately so the contents track the frame. */
    glfwSetWindowRefreshCallback(m_glfw_window,
        [](GLFWwindow* w) {
            auto it = __nanogui_screens.find(w);
            if (it == __nanogui_screens.end())
                return;
            Screen* s = it->second;
            if (!s->m_process_events)
                return;
#if defined(NANOGUI_USE_OPENGL) || defined(NANOGUI_USE_GLES)
            glfwMakeContextCurrent(w);
#endif
            s->redraw();
            s->draw_all();
        }
    );
    glfwSetWindowSizeCallback(m_glfw_window,
        [](GLFWwindow* w, int ww, int wh) {
            auto it = __nanogui_screens.find(w);
            if (it == __nanogui_screens.end())
                return;
            Screen* s = it->second;
            if (!s->m_process_events)
                return;
            s->resize_callback_event(ww, wh);
#if defined(NANOGUI_USE_OPENGL) || defined(NANOGUI_USE_GLES)
            glfwMakeContextCurrent(w);
#endif
            s->draw_all();
        }
    );
#endif
#if defined(__APPLE__)
    /* macOS: live-resize drags the GLFW window while Cocoa runs a nested
       modal NSRunLoop — the nanogui mainloop's glfwWaitEvents is blocked.
       Two things make the contents go black:
         1) CoreAnimation clears the NSView to black before the next draw.
         2) glfwWaitEvents is not pumping, so resize_callback_event is never
            reached and no draw occurs until the drag ends (framebuffer/size
            also lag behind).
       Fix: GLFW can install an NSWindow live-resize delegate that fires
       GLFW's windowRefresh path synchronously from inside the modal loop.
       Re-layout + repaint immediately, macOS-only. Linux is untouched. */
    glfwSetWindowContentScaleCallback(m_glfw_window,
        [](GLFWwindow* w, float, float) {
            auto it = __nanogui_screens.find(w);
            if (it == __nanogui_screens.end())
                return;
            Screen* s = it->second;
            if (!s->m_process_events)
                return;
            /* Retina drag to a different scale — sync size from scratch. */
            s->resize_callback_event(0, 0);
#if defined(NANOGUI_USE_OPENGL) || defined(NANOGUI_USE_GLES)
            glfwMakeContextCurrent(w);
#endif
            s->draw_all();
        }
    );
    glfwSetWindowRefreshCallback(m_glfw_window,
        [](GLFWwindow* w) {
            auto it = __nanogui_screens.find(w);
            if (it == __nanogui_screens.end())
                return;
            Screen* s = it->second;
            if (!s->m_process_events)
                return;
#if defined(NANOGUI_USE_OPENGL) || defined(NANOGUI_USE_GLES)
            glfwMakeContextCurrent(w);
#endif
            s->draw_all();
        }
    );
    // In-window live drag (GLFW ≥ 3.4): called every live-resize step on
    // macOS when the window delegate is bridged, before framebuffer callback.
    // Forces layout+draw so the view tracks the frame, instead of clearing.
    glfwSetWindowSizeCallback(m_glfw_window,
        [](GLFWwindow* w, int ww, int wh) {
            auto it = __nanogui_screens.find(w);
            if (it == __nanogui_screens.end())
                return;
            Screen* s = it->second;
            if (!s->m_process_events)
                return;
            // Sync framebuffer even though size callback only gives window size.
            s->resize_callback_event(ww, wh);
#if defined(NANOGUI_USE_OPENGL) || defined(NANOGUI_USE_GLES)
            glfwMakeContextCurrent(w);
#endif
            s->draw_all();
        }
    );
#endif

    // notify when the screen has lost focus (e.g. application switch)
    glfwSetWindowFocusCallback(m_glfw_window,
        [](GLFWwindow* w, int focused) {
            auto it = __nanogui_screens.find(w);
            if (it == __nanogui_screens.end())
                return;

            Screen* s = it->second;
            // focus_event: 0 when false, 1 when true
            s->focus_event(focused != 0);
        }
    );
    initialize(m_glfw_window, true);

    /* Pinch handlers installed in set_visible(true) on Wayland so the first
       buffer maps cleanly. macOS can attach immediately. */
#if defined(__APPLE__)
    {
        void* nswin = glfwGetCocoaWindow(m_glfw_window);
        enable_macos_pinch_zoom(nswin);
        set_macos_zoom_callback(
            [this](double mag, int x, int y) {
                this->zoom_callback_event(mag, Vector2i(x, y));
            });
    }
#endif

#if defined(NANOGUI_USE_METAL)
    if (depth_buffer) {
        m_depth_stencil_texture = new Texture(
            stencil_buffer ? Texture::PixelFormat::DepthStencil
            : Texture::PixelFormat::Depth,
            Texture::ComponentFormat::Float32,
            framebuffer_size(),
            Texture::InterpolationMode::Bilinear,
            Texture::InterpolationMode::Bilinear,
            Texture::WrapMode::ClampToEdge,
            1,
            Texture::TextureFlags::RenderTarget
        );
    }
#endif
}

void Screen::initialize(GLFWwindow* window, bool shutdown_glfw) {
    m_glfw_window = window;
    m_shutdown_glfw = shutdown_glfw;
    glfwGetWindowSize(m_glfw_window, &m_size[0], &m_size[1]);
    glfwGetFramebufferSize(m_glfw_window, &m_fbsize[0], &m_fbsize[1]);

    m_pixel_ratio = get_pixel_ratio(window);

#if defined(EMSCRIPTEN)
    double w, h;
    emscripten_get_element_css_size("#canvas", &w, &h);
    double ratio = emscripten_get_device_pixel_ratio(),
        w2 = w * ratio, h2 = h * ratio;

    if (w != m_size[0] || h != m_size[1]) {
        /* The canvas element is configured as width/height: auto, expand to
           the available space instead of using the specified window resolution */
        nanogui_emscripten_resize_callback(0, nullptr, nullptr);
        emscripten_set_resize_callback(nullptr, nullptr, false,
            nanogui_emscripten_resize_callback);
    }
    else if (w != w2 || h != h2) {
        /* Configure for rendering on a high-DPI display */
        emscripten_set_canvas_element_size("#canvas", (int)w2, (int)h2);
        emscripten_set_element_css_size("#canvas", w, h);
    }
    m_fbsize = Vector2i((int)w2, (int)h2);
    m_size = Vector2i((int)w, (int)h);
#elif defined(NANOGUI_WAYLAND)
    // Wayland window size is already logical; compositor applies scale.
#elif defined(_WIN32) || defined(__linux__)
    if (m_pixel_ratio != 1 && !m_fullscreen)
        glfwSetWindowSize(window, m_size.x() * m_pixel_ratio,
            m_size.y() * m_pixel_ratio);
#endif

#if defined(NANOGUI_GLAD)
    if (!glad_initialized) {
        glad_initialized = true;
        if (!gladLoadGLLoader((GLADloadproc)glfwGetProcAddress))
            throw std::runtime_error("Could not initialize GLAD!");
        glGetError(); // pull and ignore unhandled errors like GL_INVALID_ENUM
    }
#endif

    int flags = NVG_ANTIALIAS;
    if (m_stencil_buffer)
        flags |= NVG_STENCIL_STROKES;
#if !defined(NDEBUG)
    flags |= NVG_DEBUG;
#endif

#if defined(NANOGUI_USE_OPENGL)
    m_nvg_context = nvgCreateGL3(flags);
#elif defined(NANOGUI_USE_GLES)
    m_nvg_context = nvgCreateGLES2(flags);
#elif defined(NANOGUI_USE_METAL)
    void* nswin = glfwGetCocoaWindow(window);
    metal_window_init(nswin, m_float_buffer);
    metal_window_set_size(nswin, m_fbsize);
    m_nvg_context = nvgCreateMTL(metal_layer(),
        metal_command_queue(),
        flags | NVG_TRIPLE_BUFFER);
#endif

    if (!m_nvg_context)
        throw std::runtime_error("Could not initialize NanoVG!");

    m_visible = glfwGetWindowAttrib(window, GLFW_VISIBLE) != 0;
    set_theme(new Theme(m_nvg_context, ThemeMode::Dark));
    m_mouse_pos = Vector2i(0);
    m_mouse_state = m_modifiers = 0;
    m_drag_active = false;
    m_last_interaction = glfwGetTime();
    m_process_events = true;
    m_redraw = true;
    __nanogui_screens[m_glfw_window] = this;

    // Map NanoGUI Cursor enum -> GLFW standard shapes. Values are not a dense
    // offset after Arrow (diagonal resize is a separate constant). On Wayland
    // themes often lack nwse-resize; fall back to a custom pixel cursor.
    {
        GLFWerrorfun prev_err = glfwSetErrorCallback(nullptr);

        const int shapes[(size_t)Cursor::CursorCount] = {
            GLFW_ARROW_CURSOR,        // Arrow
            GLFW_IBEAM_CURSOR,        // IBeam
            GLFW_CROSSHAIR_CURSOR,    // Crosshair
            GLFW_POINTING_HAND_CURSOR,// Hand
            GLFW_RESIZE_EW_CURSOR,    // HResize
            GLFW_RESIZE_NS_CURSOR,    // VResize
#if defined(GLFW_RESIZE_NWSE_CURSOR)
            GLFW_RESIZE_NWSE_CURSOR,  // HVResize (bottom-right / top-left)
#else
            GLFW_ARROW_CURSOR,
#endif
#if defined(GLFW_NOT_ALLOWED_CURSOR)
            GLFW_NOT_ALLOWED_CURSOR,  // NotAllowed
#else
            GLFW_ARROW_CURSOR,
#endif
        };

        GLFWcursor* arrow = glfwCreateStandardCursor(GLFW_ARROW_CURSOR);
        for (size_t i = 0; i < (size_t)Cursor::CursorCount; ++i) {
            m_cursors[i] = glfwCreateStandardCursor(shapes[i]);

            if (!m_cursors[i] && (Cursor)i == Cursor::HVResize) {
                // 16x16 NW–SE diagonal resize cursor: thick white interior + black outline
                constexpr int S = 16;
                unsigned char px[S * S * 4] = {0};

                auto put = [&](int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) {
                    if (x < 0 || y < 0 || x >= S || y >= S) return;
                    int o = (y * S + x) * 4;
                    px[o + 0] = r;
                    px[o + 1] = g;
                    px[o + 2] = b;
                    px[o + 3] = a;
                };

                // === Black outline (thick) ===
                for (int i2 = 0; i2 <= 14; ++i2) {
                    // Main diagonal - thick black outline
                    put(i2,     i2,     0,0,0);
                    put(i2 + 1, i2,     0,0,0);
                    put(i2,     i2 + 1, 0,0,0);
                    put(i2 - 1, i2,     0,0,0);
                    put(i2,     i2 - 1, 0,0,0);
                }

                // NW arrow head outline
                for (int j = 0; j <= 5; ++j) {
                    put(j, 0, 0,0,0);
                    put(0, j, 0,0,0);
                }
                // SE arrow head outline
                for (int j = 0; j <= 5; ++j) {
                    put(15 - j, 15, 0,0,0);
                    put(15, 15 - j, 0,0,0);
                }

                // === White interior (thicker) ===
                for (int i2 = 2; i2 <= 12; ++i2) {
                    // Thick white stem
                    put(i2,     i2,     255,255,255);
                    put(i2 + 1, i2,     255,255,255);
                    put(i2,     i2 + 1, 255,255,255);
                }

                // NW white arrow head (thicker)
                for (int j = 1; j <= 4; ++j) {
                    put(j, 1, 255,255,255);
                    put(1, j, 255,255,255);
                }

                // SE white arrow head (thicker)
                for (int j = 1; j <= 4; ++j) {
                    put(14 - j, 14, 255,255,255);
                    put(14, 14 - j, 255,255,255);
                }

                GLFWimage img{ S, S, px };
                m_cursors[i] = glfwCreateCursor(&img, 8, 8);
            }

            if (!m_cursors[i])
                m_cursors[i] = arrow;   // your fallback arrow cursor
        }
        glfwSetErrorCallback(prev_err);
    }

    /// Fixes retina display-related font rendering issue (#185)
    nvgBeginFrame(m_nvg_context, m_size[0], m_size[1], m_pixel_ratio);
    nvgEndFrame(m_nvg_context);
}

Screen::~Screen() {
    /* Tear the widget tree down while the Screen is still whole. Widget
       destructors call back into it (a Dropdown disposes its popup through
       dispose_window, which reads m_focus_path), but by the time the base
       Widget destructor would release the children, Screen's own members and
       the NanoVG context are gone. Popups removed during this pass are queued
       and released by do_widget_cleanup() below. */
    std::vector<Widget *> children;
    children.swap(m_children);
    for (Widget *child : children) {
        if (child) {
            child->set_parent(nullptr);
            child->dec_ref();
        }
    }
    do_widget_cleanup();
    __nanogui_screens.erase(m_glfw_window);
    for (size_t i = 0; i < (size_t)Cursor::CursorCount; ++i) {
        if (m_cursors[i])
            glfwDestroyCursor(m_cursors[i]);
    }

    if (m_nvg_context) {
#if defined(NANOGUI_USE_OPENGL)
        nvgDeleteGL3(m_nvg_context);
#elif defined(NANOGUI_USE_GLES)
        nvgDeleteGLES2(m_nvg_context);
#elif defined(NANOGUI_USE_METAL)
        nvgDeleteMTL(m_nvg_context);
#endif
    }

    if (m_glfw_window && m_shutdown_glfw)
        glfwDestroyWindow(m_glfw_window);
}

void Screen::set_visible(bool visible) {
    if (m_visible != visible) {
        m_visible = visible;

        if (visible) {
            glfwShowWindow(m_glfw_window);

#if defined(NANOGUI_WAYLAND)
            // Pump until the shell objects configure and sizes are real.
            double t0 = glfwGetTime();
            while (glfwGetTime() - t0 < 0.5) {
                glfwWaitEventsTimeout(0.01);
                int w = 0, h = 0, ww = 0, wh = 0;
                glfwGetFramebufferSize(m_glfw_window, &w, &h);
                glfwGetWindowSize(m_glfw_window, &ww, &wh);
                if (w > 0 && h > 0 && ww > 0 && wh > 0)
                    break;
            }
#endif
            m_redraw = true;
            draw_all();

#if defined(NANOGUI_WAYLAND)
            // Install pinch after first present. Only when actually on Wayland.
            if (glfwGetPlatform() == GLFW_PLATFORM_WAYLAND) {
                struct wl_display* dpy = glfwGetWaylandDisplay();
                struct wl_surface* srf = glfwGetWaylandWindow(m_glfw_window);
                if (dpy && srf) {
                    enable_wayland_pinch_zoom(dpy, srf);
                    /* zoom_event takes a change (macOS's magnification, 0 =
                     * none) that ZoomScrollPanel applies as 1 + 5 * change;
                     * Wayland reports the spread's ratio */
                    set_wayland_zoom_callback([this](double factor, int x, int y) {
                        this->zoom_callback_event((factor - 1.0) / 5.0, Vector2i(x, y));
                    });
                }
            }
#endif
        } else {
            glfwHideWindow(m_glfw_window);
        }
    }
}

void Screen::set_caption(const std::string& caption) {
    if (caption != m_caption) {
        glfwSetWindowTitle(m_glfw_window, caption.c_str());
        m_caption = caption;
    }
}

void Screen::set_theme(Theme* theme) {
    Widget::set_theme(theme);
    if (theme)
        m_background = theme->m_screen_background;
    redraw();
}

namespace {

/* The topmost modal window, ignoring popups (a popup is a window parented
 * to the screen, and it must stay clickable while a dialog is up). */
Window *front_modal(const std::vector<Widget *> &children) {
    Window *modal = nullptr;
    for (Widget *child : children) {
        auto *win = dynamic_cast<Window *>(child);
        if (!win || dynamic_cast<Popup *>(child))
            continue;
        if (win->modal() && win->visible())
            modal = win;
    }
    return modal;
}

bool over_open_popup(const std::vector<Widget *> &children, const Vector2i &p) {
    for (Widget *child : children) {
        auto *pop = dynamic_cast<Popup *>(child);
        if (pop && pop->visible() && pop->contains(p))
            return true;
    }
    return false;
}

bool any_open_popup(const std::vector<Widget *> &children) {
    for (Widget *child : children) {
        auto *pop = dynamic_cast<Popup *>(child);
        if (pop && pop->visible())
            return true;
    }
    return false;
}

/// Mark retained display lists dirty for a subtree so a palette change paints.
void dirty_theme_caches(Widget* w) {
    if (!w)
        return;
    if (w->cached())
        w->cache_dirty();
    for (auto* child : w->children())
        dirty_theme_caches(child);
}
} // namespace

void Screen::set_theme_mode(ThemeMode mode) {
    if (!m_theme) {
        set_theme(new Theme(m_nvg_context, mode));
        return;
    }

    // Keep the Theme object alive for the whole refresh. Never clear Screen's
    // m_theme before children release — otherwise the last ref drops, the Theme
    // is freed, and re-assign is a use-after-free (corrupt header metrics,
    // “missing” title bars, broken theme switch).
    ref<Theme> keep = m_theme;
    keep->set_mode(mode);
    m_background = keep->m_screen_background;

    // Force re-apply past Widget::set_theme's pointer-equality early-out.
    // Screen still holds `keep`, so clearing children is safe. MenuBar::set_theme
    // intercepts and rebuilds its own skin from the source palette.
    for (auto* child : m_children) {
        child->set_theme(nullptr);
        child->set_theme(keep.get());
    }

    dirty_theme_caches(this);
    redraw();
}

ThemeMode Screen::theme_mode() const {
    return m_theme ? m_theme->mode() : ThemeMode::Dark;
}

void Screen::set_size(const Vector2i& size) {
    Widget::set_size(size);

#if defined(NANOGUI_WAYLAND) || defined(__APPLE__)
    glfwSetWindowSize(m_glfw_window, size.x(), size.y());
#elif defined(_WIN32) || defined(__linux__) || defined(EMSCRIPTEN)
    glfwSetWindowSize(m_glfw_window, size.x() * m_pixel_ratio,
        size.y() * m_pixel_ratio);
#else
    glfwSetWindowSize(m_glfw_window, size.x(), size.y());
#endif
}

void Screen::clear() {
#if defined(NANOGUI_USE_OPENGL) || defined(NANOGUI_USE_GLES)
    CHK(glClearColor(m_background[0], m_background[1], m_background[2], m_background[3]));
    CHK(glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT));
#elif defined(NANOGUI_USE_METAL)
    mnvgClearWithColor(m_nvg_context, m_background);
#endif
}

void Screen::draw_setup() {
#if defined(NANOGUI_USE_OPENGL) || defined(NANOGUI_USE_GLES)
    glfwMakeContextCurrent(m_glfw_window);
#elif defined(NANOGUI_USE_METAL)
    void* nswin = glfwGetCocoaWindow(m_glfw_window);
    metal_window_set_size(nswin, m_fbsize);
    m_metal_drawable = metal_window_next_drawable(nswin);
    m_metal_texture = metal_drawable_texture(m_metal_drawable);
    mnvgSetColorTexture(m_nvg_context, m_metal_texture);
#endif

#if !defined(EMSCRIPTEN)
#if defined(NANOGUI_WAYLAND)
    /* Must stay ahead of any GL in this frame. On Wayland the query applies
       a deferred wl_egl_window_resize, so the back buffer drawn below is the
       size whose commit carries ack_configure. X11 does not take that path. */
#endif
    glfwGetFramebufferSize(m_glfw_window, &m_fbsize[0], &m_fbsize[1]);
    glfwGetWindowSize(m_glfw_window, &m_size[0], &m_size[1]);
#else
    emscripten_get_canvas_element_size("#canvas", &m_size[0], &m_size[1]);
    m_fbsize = m_size;
#endif

#if defined(NANOGUI_WAYLAND) || defined(__APPLE__)
    /* Wayland / macOS: window size is logical, framebuffer is physical. */
    if (m_size[0] > 0)
        m_pixel_ratio = (float)m_fbsize[0] / (float)m_size[0];
#elif defined(_WIN32) || defined(__linux__) || defined(EMSCRIPTEN)
    /* Historical X11-style path: window size was inflated by m_pixel_ratio. */
    m_fbsize = m_size;
    m_size = Vector2i(Vector2f(m_size) / m_pixel_ratio);
#endif

#if defined(NANOGUI_USE_OPENGL) || defined(NANOGUI_USE_GLES)
    CHK(glViewport(0, 0, m_fbsize[0], m_fbsize[1]));
#endif
}

void Screen::draw_teardown() {
#if defined(NANOGUI_USE_OPENGL) || defined(NANOGUI_USE_GLES)
#if defined(NANOGUI_WAYLAND)
    // Never present while unmapped — eglSwapBuffers can hang or protocol-error.
    if (!m_visible || glfwGetWindowAttrib(m_glfw_window, GLFW_VISIBLE) == 0)
        return;
#endif
    glfwSwapBuffers(m_glfw_window);
#elif defined(NANOGUI_USE_METAL)
    mnvgSetColorTexture(m_nvg_context, nullptr);
    metal_present_and_release_drawable(m_metal_drawable);
    m_metal_texture = nullptr;
    m_metal_drawable = nullptr;
#endif
}

void Screen::draw_all() {
    if (m_redraw) {
        m_redraw = false;

        if (m_resize_layout_pending && m_nvg_context) {
            m_resize_layout_pending = false;
            for (Widget *child : m_children) {
                Window *w = dynamic_cast<Window *>(child);
                if (w && w->is_root())
                    w->perform_layout(m_nvg_context);
            }
        }

#if defined(_DEBUG) || !defined(NDEBUG)
        auto _t0 = std::chrono::high_resolution_clock::now();
#endif
        draw_setup();
        draw_contents();
        draw_widgets();
        draw_teardown();
#if defined(_DEBUG) || !defined(NDEBUG)
        auto _t1 = std::chrono::high_resolution_clock::now();
        m_last_redraw_ms = std::chrono::duration<float, std::milli>(_t1 - _t0).count();
        m_redraw_accum_ms += m_last_redraw_ms;
        m_redraw_count++;
        m_redraw_min_ms = std::min(m_redraw_min_ms, m_last_redraw_ms);
        m_redraw_max_ms = std::max(m_redraw_max_ms, m_last_redraw_ms);
#endif
        if (m_resize_settle_frames > 0) {
            --m_resize_settle_frames;
            redraw();
        }
    }
}

void Screen::draw_contents() {
    clear();
}

void Screen::nvg_flush() {
    NVGparams* params = nvgInternalParams(m_nvg_context);
    params->renderFlush(params->userPtr);
    params->renderViewport(params->userPtr, m_size[0], m_size[1], m_pixel_ratio);
}

void Screen::draw_widgets() {
    if (m_dnd && m_dnd->autoscroll)
        drag_motion(m_mouse_pos);

    // A popup item takes focus on click; the popup then closes. If that item
    // is still focused, the ring below is stroked at its last position after
    // the popup has already been omitted from this frame. Drop it first so a
    // cache rebuild does not record the ring either.
    if (!m_focus_path.empty()) {
        Widget* leaf = m_focus_path.front();
        if (!leaf || !leaf->visible_recursive())
            update_focus(nullptr);
    }

    // Rebuild dirty display-list caches BEFORE the screen frame begins so
    // recording does not disturb ancestor NanoVG transform/scissor state.
    Widget::process_pending_cache_updates(m_nvg_context);

    nvgBeginFrame(m_nvg_context, m_size[0], m_size[1], m_pixel_ratio);

    draw(m_nvg_context);

	// Draw light cyan border around focused widget. Visibility is final
    // here: PopupButton::draw may have hidden the popup during draw().
    if (!m_focus_path.empty() && m_focus_path.front() &&
        m_focus_path.front()->visible_recursive()) {
        Widget* focused_widget = m_focus_path.front();
        Vector2i pos = focused_widget->absolute_position();
        Vector2i size = focused_widget->size();

        // Don't draw focus on windows
        if (focused_widget->enabled() && dynamic_cast<Window*>(focused_widget) == nullptr) {
            // Check if the focused widget is inside a (Zoom)ScrollPanel
            Widget* parent = focused_widget->parent();
            ScrollPanel* scroll_panel = nullptr;
            ZoomScrollPanel* zoom_panel = nullptr;
            while (parent && !scroll_panel && !zoom_panel) {
                zoom_panel = dynamic_cast<ZoomScrollPanel*>(parent);
                if (!zoom_panel)
                    scroll_panel = dynamic_cast<ScrollPanel*>(parent);
                parent = parent->parent();
            }

            // For ZoomScrollPanel: re-project pos/size through the zoom transform
            // (absolute_position() walks logical positions and doesn't know about zoom).
            if (zoom_panel && zoom_panel->child_fills_view() &&
                focused_widget->parent() == zoom_panel) {
                pos = zoom_panel->absolute_position();
                size = zoom_panel->size();
            } else if (zoom_panel) {
                Vector2i panel_abs = zoom_panel->absolute_position();
                Vector2i rel = pos - panel_abs;                  // logical offset within child
                double z = zoom_panel->zoom();
                auto pan = zoom_panel->pan_offset();
                pos.x() = panel_abs.x() + (int)std::lround(pan.x() + rel.x() * z);
                pos.y() = panel_abs.y() + (int)std::lround(pan.y() + rel.y() * z);
                size.x() = (int)std::lround(size.x() * z);
                size.y() = (int)std::lround(size.y() * z);
            }

            if (zoom_panel || scroll_panel) {
                Widget* clip_panel = zoom_panel
                    ? static_cast<Widget*>(zoom_panel)
                    : static_cast<Widget*>(scroll_panel);
                // Get the scroll panel's absolute position and size
                Vector2i panel_pos = clip_panel->absolute_position();
                Vector2i panel_size = clip_panel->size();

                // Compute the visible bounds of the focused widget within the scroll panel
                int x_min = std::max(pos.x(), panel_pos.x());
                int y_min = std::max(pos.y(), panel_pos.y());
                int x_max = std::min(pos.x() + size.x(), panel_pos.x() + panel_size.x());
                int y_max = std::min(pos.y() + size.y(), panel_pos.y() + panel_size.y());

                // Adjust position and size for the focus border
                pos.x() = x_min - 2;
                pos.y() = y_min - 2;
                size.x() = x_max - x_min + 4;
                size.y() = y_max - y_min + 4;

                // Only draw if the adjusted size is positive
                if (size.x() > 0 && size.y() > 0) {
                    nvgBeginPath(m_nvg_context);
                    nvgRect(m_nvg_context, pos.x(), pos.y(), size.x(), size.y());
                    nvgStrokeColor(m_nvg_context, nvgRGBA(0, 255, 255, 128)); // Light cyan
                    nvgStrokeWidth(m_nvg_context, 2.0f);
                    nvgStroke(m_nvg_context);
                }
            } else {
                // Draw the border as usual if not in a scroll panel
                nvgBeginPath(m_nvg_context);
                nvgRect(m_nvg_context, pos.x() - 2, pos.y() - 2, size.x() + 4, size.y() + 4);
                nvgStrokeColor(m_nvg_context, nvgRGBA(0, 255, 255, 128)); // Light cyan
                nvgStrokeWidth(m_nvg_context, 2.0f);
                nvgStroke(m_nvg_context);
            }
        }
    }



    double elapsed = glfwGetTime() - m_last_interaction;

    if (m_dnd) {
        draw_drag_preview(m_nvg_context);
    } else if (!m_tab_drag_ghost.empty()) {
        draw_tab_drag_ghost(m_nvg_context);
    } else if (elapsed > 0.5f) {
        /* Draw tooltips */
        const Widget* widget = find_widget(m_mouse_pos);
        if (widget && !widget->tooltip().empty()) {
            int tooltip_width = 150;

            float bounds[4];
            nvgFontFace(m_nvg_context, "sans");
            nvgFontSize(m_nvg_context, 15.0f);
            nvgTextAlign(m_nvg_context, NVG_ALIGN_LEFT | NVG_ALIGN_TOP);
            nvgTextLineHeight(m_nvg_context, 1.1f);
            Vector2i pos = widget->absolute_position() +
                Vector2i(widget->width() / 2, widget->height() + 10);

            nvgTextBounds(m_nvg_context, pos.x(), pos.y(),
                widget->tooltip().c_str(), nullptr, bounds);

            int h = (bounds[2] - bounds[0]) / 2;
            if (h > tooltip_width / 2) {
                nvgTextAlign(m_nvg_context, NVG_ALIGN_CENTER | NVG_ALIGN_TOP);
                nvgTextBoxBounds(m_nvg_context, pos.x(), pos.y(), tooltip_width,
                    widget->tooltip().c_str(), nullptr, bounds);

                h = (bounds[2] - bounds[0]) / 2;
            }
            int shift = 0;

            if (pos.x() - h - 8 < 0) {
                /* Keep tooltips on screen */
                shift = pos.x() - h - 8;
                pos.x() -= shift;
                bounds[0] -= shift;
                bounds[2] -= shift;
            }

            nvgGlobalAlpha(m_nvg_context,
                std::min(1.0, 2 * (elapsed - 0.5f)) * 0.8);

            nvgBeginPath(m_nvg_context);
            nvgFillColor(m_nvg_context, Color(0, 255));
            nvgRoundedRect(m_nvg_context, bounds[0] - 4 - h, bounds[1] - 4,
                (int)(bounds[2] - bounds[0]) + 8,
                (int)(bounds[3] - bounds[1]) + 8, 3);

            int px = (int)((bounds[2] + bounds[0]) / 2) - h + shift;
            nvgMoveTo(m_nvg_context, px, bounds[1] - 10);
            nvgLineTo(m_nvg_context, px + 7, bounds[1] + 1);
            nvgLineTo(m_nvg_context, px - 7, bounds[1] + 1);
            nvgFill(m_nvg_context);

            nvgFillColor(m_nvg_context, Color(255, 255));
            nvgFontBlur(m_nvg_context, 0.0f);
            nvgTextBox(m_nvg_context, pos.x() - h, pos.y(), tooltip_width,
                widget->tooltip().c_str(), nullptr);
        }
    }

    nvgEndFrame(m_nvg_context);
}

/*bool Screen::keyboard_event(int key, int scancode, int action, int modifiers) {
    if (m_focus_path.size() > 0) {
        for (int Cnt = m_focus_path.size() - 2; Cnt >= 0; Cnt--)// Don't use iterators because we might change focus during key event
            if (m_focus_path[Cnt]->focused() && m_focus_path[Cnt]->keyboard_event(key, scancode, action, modifiers))
                return true;
    }

    return false;
}*/

// Helper function to collect focusable widgets (TextBox, CheckBox, ComboBox, Dropdown)
void Screen::collect_focusable_widgets(Widget* root, std::vector<Widget*>& focusable, Widget* stop_at) {
    if (!root || !root->visible() || !root->enabled()) return;

    // Check if the widget is focusable.  The deprecated ComboBox is a
    // PopupButton, so the Button test still covers it.
    if (dynamic_cast<TextBox*>(root) || dynamic_cast<CheckBox*>(root) ||
        dynamic_cast<Dropdown*>(root) ||
		dynamic_cast<TextArea*>(root) || dynamic_cast<Button*>(root)) {
        focusable.push_back(root);
    }

    // Stop recursion if we hit the stop_at widget (e.g., a different window)
    if (root == stop_at) return;

    // Recurse through children
    for (Widget* child : root->children()) {
        collect_focusable_widgets(child, focusable, stop_at);
    }
}

bool Screen::keyboard_event(int key, int scancode, int action, int modifiers) {
    if (m_focus_path.size() > 0) {
#if defined(_DEBUG) || !defined(NDEBUG)
        if (key == GLFW_KEY_D && (modifiers & GLFW_MOD_CONTROL) && (modifiers & GLFW_MOD_SHIFT) && action == GLFW_PRESS) {
            printf("=== Window draw times ===\n");
            for (Widget* w : m_children) {
                if (auto* win = dynamic_cast<Window*>(w)) {
                    printf("  %s: %.3f ms\n", win->title().c_str(), win->m_last_drawtime_ms);
                }
            }
            double now = glfwGetTime();
            double wall_secs = (m_redraw_epoch > 0.0) ? (now - m_redraw_epoch) : 0.0;
            printf("=== Screen redraw stats (%d frames in %.1f s) ===\n", m_redraw_count, wall_secs);
            if (m_redraw_count > 0 && wall_secs > 0.0) {
                float avg = (float)(m_redraw_accum_ms / m_redraw_count);
                float fps = (float)(m_redraw_count / wall_secs); // wall-clock fps
                printf("  last=%.2f ms  avg=%.2f ms  min=%.2f ms  max=%.2f ms  ~%.1f fps\n",
                       m_last_redraw_ms, avg, m_redraw_min_ms, m_redraw_max_ms, fps);
            }
            // Reset accumulators; record wall time so next dump can compute fps.
            m_redraw_accum_ms = 0.0;
            m_redraw_count    = 0;
            m_redraw_min_ms   = 1e9f;
            m_redraw_max_ms   = 0.0f;
            m_redraw_epoch    = now;
            return true;
        }
#endif
        // First, try to handle the key event in the current focus path
        for (int Cnt = m_focus_path.size() - 2; Cnt >= 0; Cnt--) {
            if (m_focus_path[Cnt]->focused() && m_focus_path[Cnt]->keyboard_event(key, scancode, action, modifiers))
                return true;
        }

        // Handle Tab key for focus navigation
        if (key == GLFW_KEY_TAB && action == GLFW_PRESS) {
            // Find the current window or popup in the focus path
            Widget* current_container = nullptr;
            for (auto it = m_focus_path.rbegin(); it != m_focus_path.rend(); ++it) {
                if (dynamic_cast<Window*>(*it) || dynamic_cast<Popup*>(*it)) {
                    current_container = *it;
                    break;
                }
            }

            // If no container found, use the screen itself
            if (!current_container) {
                current_container = this;
            }

            // Collect all focusable widgets in the current container
            std::vector<Widget*> focusable_widgets;
            collect_focusable_widgets(current_container, focusable_widgets, nullptr);
            //printf("Found %lu focusable widgets in container: %s\n", focusable_widgets.size(), current_container->id().c_str());

            // If no focusable widgets, return false
            if (focusable_widgets.empty()) {
                //printf("No focusable widgets found\n");
                return false;
            }

            // Find the next or previous focusable widget based on Shift modifier
            Widget* current_focused = m_focus_path.empty() ? nullptr : m_focus_path.front();
            Widget* next_focused = nullptr;
            bool is_shift_tab = modifiers & GLFW_MOD_SHIFT;

            if (!current_focused) {
                // No current focus, select the first (Tab) or last (Shift+Tab) focusable widget
                next_focused = is_shift_tab ? focusable_widgets.back() : focusable_widgets.front();
                //printf("No current focus, selecting %s widget: %s\n", is_shift_tab ? "last" : "first", next_focused->id().c_str());
            } else {
                //printf("Current focused widget: %s\n", current_focused->id().c_str());
                // Find the current focused widget in the list
                auto it = std::find(focusable_widgets.begin(), focusable_widgets.end(), current_focused);
                if (it != focusable_widgets.end()) {
                    if (is_shift_tab) {
                        // Shift+Tab: Move to the previous widget, wrapping to the last if at the beginning
                        if (it != focusable_widgets.begin()) {
                            next_focused = *(it - 1);
                            //printf("Found previous widget: %s\n", next_focused->id().c_str());
                        } else {
                            next_focused = focusable_widgets.back();
                            //printf("At beginning, wrapping to last widget: %s\n", next_focused->id().c_str());
                        }
                    } else {
                        // Tab: Move to the next widget, wrapping to the first if at the end
                        if (it + 1 != focusable_widgets.end()) {
                            next_focused = *(it + 1);
                            //printf("Found next widget: %s\n", next_focused->id().c_str());
                        } else {
                            next_focused = focusable_widgets.front();
                            //printf("At end, wrapping to first widget: %s\n", next_focused->id().c_str());
                        }
                    }
                } else {
                    // Current focused widget not found (e.g., not focusable), select first (Tab) or last (Shift+Tab)
                    next_focused = is_shift_tab ? focusable_widgets.back() : focusable_widgets.front();
                    //printf("Current widget not focusable, selecting %s widget: %s\n", is_shift_tab ? "last" : "first", next_focused->id().c_str());
                }
            }

            // Update focus to the next or previous widget
            if (next_focused) {
                update_focus(next_focused);
                m_redraw = true;
                //printf("Focus set to: %s\n", next_focused->id().c_str());
                return true;
            }
        }
    }

    return false;
}

bool Screen::keyboard_character_event(unsigned int codepoint) {
    if (m_focus_path.size() > 0) {
        for (int Cnt = m_focus_path.size() - 2; Cnt >= 0; Cnt--)// Don't use iterators because we might change focus during key event
            if (m_focus_path[Cnt]->focused() && m_focus_path[Cnt]->keyboard_character_event(codepoint))
                return true;
    }
    return false;
}

bool Screen::resize_event(const Vector2i& size) {
    // Keep root content windows pinned to the full client area.
    for (Widget *child : m_children) {
        Window *w = dynamic_cast<Window *>(child);
        if (w && w->is_root())
            w->sync_root_geometry();
    }

    if (m_resize_callback)
        m_resize_callback(size);
    /* Do not perform_layout or draw_all here: Wayland/X11 fire a burst of
     * configure events per drag, and a full HTML reflow+swap on each one
     * stalls the event loop.  Geometry is updated; layout+draw run once
     * from draw_all() after the queue is drained. */
    m_resize_layout_pending = true;
    m_resize_settle_frames = 1;
    redraw();
    return true;
}

void Screen::redraw() {
    if (!m_redraw) {
        m_redraw = true;
#if !defined(EMSCRIPTEN)
        glfwPostEmptyEvent();
#endif
    }
}

void Screen::reset_input_state() {
    if (!m_glfw_window)
        return;
    if (m_dnd)
        end_drag(false);
    m_suppress_drag_release = false;

    m_mouse_state = 0;
    for (int b = 0; b <= GLFW_MOUSE_BUTTON_LAST && b < 31; ++b)
        if (glfwGetMouseButton(m_glfw_window, b) == GLFW_PRESS)
            m_mouse_state |= 1 << b;
    /* The release was swallowed; don't deliver it now, since the widget
       would take it for a click where the press was. */
    if (!(m_mouse_state & 1)) {
        m_drag_active = false;
        m_drag_widget = nullptr;
    }

    auto down = [&](int a, int b) {
        return glfwGetKey(m_glfw_window, a) == GLFW_PRESS ||
               glfwGetKey(m_glfw_window, b) == GLFW_PRESS;
    };
    m_modifiers = 0;
    if (down(GLFW_KEY_LEFT_SHIFT, GLFW_KEY_RIGHT_SHIFT))     m_modifiers |= GLFW_MOD_SHIFT;
    if (down(GLFW_KEY_LEFT_CONTROL, GLFW_KEY_RIGHT_CONTROL)) m_modifiers |= GLFW_MOD_CONTROL;
    if (down(GLFW_KEY_LEFT_ALT, GLFW_KEY_RIGHT_ALT))         m_modifiers |= GLFW_MOD_ALT;
    if (down(GLFW_KEY_LEFT_SUPER, GLFW_KEY_RIGHT_SUPER))     m_modifiers |= GLFW_MOD_SUPER;

    /* Hover and the cursor shape follow wherever the pointer went */
    double x, y;
    glfwGetCursorPos(m_glfw_window, &x, &y);
    cursor_pos_callback_event(x, y);
    redraw();
}

/* GLFW cursor coordinates -> logical screen pixels */
static Vector2i logical_cursor(double x, double y, float pixel_ratio) {
    Vector2i p((int)x, (int)y);
#if defined(NANOGUI_WAYLAND) || defined(__APPLE__)
    // Coordinates already in logical pixels.
    (void) pixel_ratio;
#elif defined(_WIN32) || defined(__linux__) || defined(EMSCRIPTEN)
    p = Vector2i(Vector2f(p) / pixel_ratio);
#endif
    return p - Vector2i(1, 2);
}

void Screen::cursor_pos_callback_event(double x, double y) {
    Vector2i p = logical_cursor(x, y, m_pixel_ratio);

    m_last_interaction = glfwGetTime();
    try {
        if (m_dnd) {
            m_mouse_pos = p;    /* before dispatch: targets read mouse_pos() */
            drag_motion(p);
            return;
        }

        /* Motion behind a modal dialog used to reach the page (hover,
         * cursor, anything a move handler changes). Clicks and the wheel
         * are already swallowed below. A drag that started on the dialog
         * still follows the pointer outside it. */
        if (Window *modal = front_modal(m_children)) {
            if (!m_drag_active && !modal->contains(p) && !over_open_popup(m_children, p)) {
                m_mouse_pos = p;
                if (m_cursor != Cursor::Arrow) {
                    m_cursor = Cursor::Arrow;
                    glfwSetCursor(m_glfw_window, m_cursors[(int) m_cursor]);
                }
                return;
            }
        }

        bool ret = false;
        if (!m_drag_active) {
            Widget* widget = find_widget(p);
            if (widget != nullptr && widget->cursor() != m_cursor) {
                m_cursor = widget->cursor();
                glfwSetCursor(m_glfw_window, m_cursors[(int)m_cursor]);
            }
        } else {
            if (!m_drag_widget ||
                (!m_drag_widget->parent() && m_drag_widget != this)) {
                m_drag_active = false;
                m_drag_widget = nullptr;
            } else {
                ret = m_drag_widget->mouse_drag_event(
                    p - m_drag_widget->parent()->absolute_position(), p - m_mouse_pos,
                    m_mouse_state, m_modifiers);
            }
        }

        if (!ret)
            ret = mouse_motion_event(p, p - m_mouse_pos, m_mouse_state, m_modifiers);
        // After dispatch HtmlText may have set Hand; refresh GLFW cursor if it changed.
        if (!m_drag_active) {
            Widget* widget2 = find_widget(p);
            if (widget2 != nullptr && widget2->cursor() != m_cursor) {
                m_cursor = widget2->cursor();
                glfwSetCursor(m_glfw_window, m_cursors[(int)m_cursor]);
            }
        }

        m_mouse_pos = p;
        m_redraw |= ret;
    }
    catch (const std::exception& e) {
        std::cerr << "Screen::cursor_pos_callback_event: Caught exception in event handler: " << e.what() << std::endl;
    }
}

void Screen::mouse_button_callback_event(int button, int action, int modifiers) {
    m_modifiers = modifiers;
    m_last_interaction = glfwGetTime();

#if defined(__APPLE__)
    if (button == GLFW_MOUSE_BUTTON_1 && modifiers == GLFW_MOD_CONTROL)
        button = GLFW_MOUSE_BUTTON_2;
#endif

    try {
        /* A click opens and closes popups, and focusing one raises its
           window. Hold those raises until this function returns so the
           child walk below is not iterating a vector that is being reordered. */
        MouseDispatch dispatch(this);

        if (action == GLFW_PRESS)
            m_mouse_state |= 1 << button;
        else
            m_mouse_state &= ~(1 << button);

        if (m_dnd) {
            /* The drag owns the pointer: releasing drops, another press cancels */
            if (action == GLFW_RELEASE && button == GLFW_MOUSE_BUTTON_1)
                end_drag(true);
            else if (action == GLFW_PRESS)
                end_drag(false);
            return;
        }

        if (action == GLFW_RELEASE && m_suppress_drag_release) {
            m_suppress_drag_release = false;
            m_drag_active = false;
            m_drag_widget = nullptr;
            return;
        }

        auto drop_widget = find_widget(m_mouse_pos);
        if (m_drag_active && action == GLFW_RELEASE && drop_widget != m_drag_widget) {
            // Check if m_drag_widget is still valid
            if (m_drag_widget && (m_drag_widget->parent() != nullptr || m_drag_widget == this)) {
                const bool swallow = m_drag_widget->consumes_external_drag_release();
                m_redraw |= m_drag_widget->mouse_button_event(
                    m_mouse_pos - m_drag_widget->parent()->absolute_position(), button,
                    false, m_modifiers);
                if (swallow) {
                    m_drag_active = false;
                    m_drag_widget = nullptr;
                    return;
                }
            } else {
                m_drag_active = false;
                m_drag_widget = nullptr;
            }
        }

        if (drop_widget != nullptr && drop_widget->cursor() != m_cursor) {
            m_cursor = drop_widget->cursor();
            glfwSetCursor(m_glfw_window, m_cursors[(int)m_cursor]);
        }

        bool btn12 = button == GLFW_MOUSE_BUTTON_1 || button == GLFW_MOUSE_BUTTON_2;

        // Dismiss any open Dropdown/PopupButton popup when clicking outside
        // both the popup panel and the button that opened it. Clicks on the
        // button itself are left to its own click handler (which toggles it
        // closed), and clicks inside the panel are left to the popup's own
        // widgets — only genuinely-outside clicks land here.
        //
        // Scan children() directly rather than the m_popup_visible
        // bookkeeping list: Popup/PopupMenu are always added as direct
        // Screen children (see Widget::Widget()), so this reliably finds
        // every open popup regardless of whether whatever opened it
        // remembered to register/unregister correctly.
        if (action == GLFW_PRESS && btn12) {
            std::vector<Popup*> to_close;
            for (Widget* child : children()) {
                Popup* popup = dynamic_cast<Popup*>(child);
                if (!popup || !popup->visible() || popup->contains(m_mouse_pos))
                    continue;
                Widget* owner = popup->parent_button();
                if (!owner) {
                    if (auto* pm = dynamic_cast<PopupMenu*>(popup))
                        owner = pm->parent_item();
                }
                if (owner && owner->visible() && owner->parent() &&
                    owner->contains(m_mouse_pos - owner->parent()->absolute_position()))
                    continue;
                to_close.push_back(popup);
            }
            for (Popup* popup : to_close) {
                if (auto* pm = dynamic_cast<PopupMenu*>(popup)) {
                    if (auto* dd = dynamic_cast<Dropdown*>(pm->parent_item()))
                        dd->set_pushed(false);
                    else
                        popup->set_visible(false);
                } else if (auto* pb = popup->parent_button()) {
                    pb->set_pushed(false);
                } else {
                    popup->set_visible(false);
                }
            }
            if (!to_close.empty())
                m_redraw = true;
        }

        /* A modal dialog owns clicks that miss it. An open menu is a screen
           child, so it is outside the dialog's rectangle; those clicks still
           belong to the menu. Anything else is swallowed, after the menu has
           been closed above, and focus goes back to the dialog. */
        if (Window *modal = front_modal(m_children)) {
            if (!m_drag_active && !modal->contains(m_mouse_pos) &&
                !over_open_popup(m_children, m_mouse_pos)) {
                modal->request_focus();
                m_redraw = true;
                return;
            }
        }

        if (!m_drag_active && action == GLFW_PRESS && btn12) {
            m_drag_widget = find_widget(m_mouse_pos);
            if (m_drag_widget == this)
                m_drag_widget = nullptr;
            m_drag_active = m_drag_widget != nullptr;
            if (!m_drag_active)
                update_focus(nullptr);
        } else if (m_drag_active && action == GLFW_RELEASE && btn12) {
            m_drag_active = false;
            m_drag_widget = nullptr;
        }
        m_redraw |= mouse_button_event(m_mouse_pos, button, action == GLFW_PRESS, m_modifiers);
        /* Choosing a menu row hides the popup and leaves focus on that row.
           The row is about to be dropped, which used to clear focus entirely
           so the next click reached the window behind the dialog. */
        if (Window *modal = front_modal(m_children)) {
            if (!any_open_popup(m_children) &&
                std::find(m_focus_path.begin(), m_focus_path.end(), modal) == m_focus_path.end())
                modal->request_focus();
        }
        /* Dropping a popup sets m_close_popups. A menu opened by this same
           click is already in the list and still visible; leave it there.
           Wiping the whole list used to forget that menu. */
        if (m_close_popups)
            m_popup_visible.remove_if([](Popup *p) { return !p || !p->visible(); });
        if ((!m_redraw || m_close_popups) && !m_popup_visible.empty())
            m_redraw = true;
        m_close_popups = false;
    } catch (const std::exception& e) {
        std::cerr << "Screen::mouse_button_callback_event: Caught exception in event handler: " << e.what() << std::endl;
    }
}


void Screen::key_callback_event(int key, int scancode, int action, int mods) {
    m_last_interaction = glfwGetTime();
    try {
        if (m_dnd) {
            /* Keys don't reach widgets mid-drag; Escape cancels, and a
               modifier change may change the action a target picks */
            if (key == GLFW_KEY_ESCAPE && action == GLFW_PRESS) {
                end_drag(false);
            } else {
                m_modifiers = mods;
                drag_motion(m_mouse_pos);
            }
            return;
        }
        /* A tab dragged off its strip (and any other widget that says the
         * release belongs to the drag). The mouse button is still down;
         * that release must not click the widget it lands on. */
        if (key == GLFW_KEY_ESCAPE && action == GLFW_PRESS && m_drag_active && m_drag_widget
            && m_drag_widget->consumes_external_drag_release()) {
            m_drag_widget->drag_cancel_event();
            m_drag_active = false;
            m_drag_widget = nullptr;
            m_suppress_drag_release = true;
            m_redraw = true;
            return;
        }
        m_redraw |= keyboard_event(key, scancode, action, mods);
    }
    catch (const std::exception& e) {
        std::cerr << "Screen::key_callback_event: Caught exception in event handler: " << e.what() << std::endl;
    }
}

void Screen::char_callback_event(unsigned int codepoint) {
    m_last_interaction = glfwGetTime();
    try {
        m_redraw |= keyboard_character_event(codepoint);
    }
    catch (const std::exception& e) {
        std::cerr << "Screen::char_callback_event: Caught exception in event handler: " << e.what() << std::endl;
    }
}

void Screen::drop_callback_event(int count, const char** filenames) {
    std::vector<std::string> arg(count);
    for (int i = 0; i < count; ++i)
        arg[i] = filenames[i];
    try {
        double x, y;
        glfwGetCursorPos(m_glfw_window, &x, &y);
        m_mouse_pos = logical_cursor(x, y, m_pixel_ratio);
        /* A drop on the page while a dialog is up would open or place a
         * file on the UI thread, under the export worker. */
        if (Window *modal = front_modal(m_children)) {
            if (!modal->contains(m_mouse_pos) && !over_open_popup(m_children, m_mouse_pos)) {
                m_redraw = true;
                return;
            }
        }
        if (drop_event(arg)) {
            m_redraw = true;
            return;
        }
        /* Not taken by the screen: offer the files to the widget under the
           cursor as a drag from outside the application */
        DragData data;
        data.set("text/uri-list", DragData::uri_list(arg));
        DragEvent e(data, DropCopy | DropLink, m_modifiers, nullptr);
        if (drag_dispatch(m_mouse_pos, e, false) && e.target) {
            DragEvent drop(data, DropCopy | DropLink, m_modifiers, nullptr);
            drag_dispatch(m_mouse_pos, drop, true);
        }
        m_redraw = true;
    } catch (const std::exception& e) {
        std::cerr << "Screen::drop_callback_event: Caught exception in event handler: " << e.what() << std::endl;
    }
}

/* ---- Drag and drop ------------------------------------------------------ */

bool Screen::start_drag(Widget* source, DragData data, DragPreview preview, int allowed) {
    if (m_dnd || allowed == DropNone)
        return false;
    m_dnd = std::make_unique<DragSession>();
    m_dnd->source = source;
    m_dnd->data = std::move(data);
    m_dnd->preview = std::move(preview);
    m_dnd->allowed = allowed;
    /* The press that began the drag no longer belongs to the source */
    m_drag_active = false;
    m_drag_widget = nullptr;
    drag_motion(m_mouse_pos);
    return true;
}

/* Route a drag point down the tree, as a motion event would go: into the
   front modal dialog only, if there is one. */
bool Screen::drag_dispatch(const Vector2i& p, DragEvent& e, bool drop) {
    if (Window* modal = front_modal(m_children)) {
        if (!modal->contains(p))
            return false;
        return drop ? modal->drag_drop_event(p, e) : modal->drag_motion_event(p, e);
    }
    return drop ? Widget::drag_drop_event(p, e) : Widget::drag_motion_event(p, e);
}

void Screen::drag_motion(const Vector2i& p) {
    DragEvent e(m_dnd->data, m_dnd->allowed, m_modifiers, m_dnd->source);
    drag_dispatch(p, e, false);
    if (m_dnd->target && m_dnd->target != e.target)
        m_dnd->target->drag_leave_event();
    m_dnd->target = e.target;
    m_dnd->action = e.target ? e.action : DropNone;
    m_dnd->autoscroll = e.autoscroll;
    set_screen_cursor(m_dnd->action != DropNone ? Cursor::Arrow : Cursor::NotAllowed);
    redraw();
}

void Screen::end_drag(bool drop) {
    if (!m_dnd)
        return;
    /* Dispatch while the session is still registered, so a widget destroyed
       by a handler is cleared from it (notify_widget_destroyed) */
    DropAction result = DropNone;
    if (drop && m_dnd->target) {
        DragEvent e(m_dnd->data, m_dnd->allowed, m_modifiers, m_dnd->source);
        if (drag_dispatch(m_mouse_pos, e, true) && e.target)
            result = e.action;
    }
    std::unique_ptr<DragSession> s = std::move(m_dnd);
    if (s->target && result == DropNone)
        s->target->drag_leave_event();
    if (s->source)
        s->source->drag_finished(result);
    if (s->image)
        nvgDeleteImage(m_nvg_context, s->image);

    Widget* w = find_widget(m_mouse_pos);
    set_screen_cursor(w ? w->cursor() : Cursor::Arrow);
    redraw();
}

void Screen::set_tab_drag_ghost(const std::string &caption) {
    if (m_tab_drag_ghost == caption)
        return;
    m_tab_drag_ghost = caption;
    redraw();
}

void Screen::draw_tab_drag_ghost(NVGcontext *ctx) {
    if (m_tab_drag_ghost.empty())
        return;
    nvgSave(ctx);
    nvgResetScissor(ctx);
    nvgFontFace(ctx, "sans-bold");
    nvgFontSize(ctx, 14.f);
    nvgTextAlign(ctx, NVG_ALIGN_LEFT | NVG_ALIGN_TOP);
    float bounds[4];
    const float x = (float) m_mouse_pos.x() + 14.f;
    const float y = (float) m_mouse_pos.y() + 16.f;
    nvgTextBounds(ctx, x, y, m_tab_drag_ghost.c_str(), nullptr, bounds);
    nvgBeginPath(ctx);
    nvgRoundedRect(ctx, bounds[0] - 8.f, bounds[1] - 4.f,
                   bounds[2] - bounds[0] + 16.f, bounds[3] - bounds[1] + 8.f, 5.f);
    nvgFillColor(ctx, nvgRGBA(48, 168, 72, 230));
    nvgFill(ctx);
    nvgFillColor(ctx, nvgRGBA(255, 255, 255, 255));
    nvgText(ctx, x, y, m_tab_drag_ghost.c_str(), nullptr);
    nvgRestore(ctx);
}

void Screen::set_screen_cursor(Cursor cursor) {
    if (cursor == m_cursor)
        return;
    m_cursor = cursor;
    glfwSetCursor(m_glfw_window, m_cursors[(int) cursor]);
}

/* The preview card under the cursor: image, then label; faded where it
   can't be dropped. */
void Screen::draw_drag_preview(NVGcontext* ctx) {
    DragPreview& pv = m_dnd->preview;
    if (m_dnd->image == 0 && !pv.rgba.empty() && pv.w > 0 && pv.h > 0)
        m_dnd->image = nvgCreateImageRGBA(ctx, pv.w, pv.h, 0, pv.rgba.data());

    const float max_edge = 160.0f;
    float scale = std::min(1.0f, max_edge / (float) std::max(1, std::max(pv.w, pv.h)));
    float w = m_dnd->image ? pv.w * scale : 0.0f;
    float h = m_dnd->image ? pv.h * scale : 0.0f;
    float x = m_mouse_pos.x() - pv.hotspot.x() * scale;
    float y = m_mouse_pos.y() - pv.hotspot.y() * scale;

    nvgSave(ctx);
    nvgResetScissor(ctx);
    nvgGlobalAlpha(ctx, m_dnd->action != DropNone ? 0.85f : 0.45f);

    if (m_dnd->image) {
        NVGpaint paint = nvgImagePattern(ctx, x, y, w, h, 0.0f, m_dnd->image, 1.0f);
        nvgBeginPath(ctx);
        nvgRoundedRect(ctx, x, y, w, h, 3.0f);
        nvgFillPaint(ctx, paint);
        nvgFill(ctx);
        nvgStrokeColor(ctx, nvgRGBA(255, 255, 255, 160));
        nvgStrokeWidth(ctx, 1.0f);
        nvgStroke(ctx);
    }

    if (!pv.label.empty()) {
        nvgFontFace(ctx, "sans");
        nvgFontSize(ctx, 14.0f);
        nvgTextAlign(ctx, NVG_ALIGN_CENTER | NVG_ALIGN_TOP);
        float bounds[4];
        float cx = m_dnd->image ? x + w * 0.5f : (float) m_mouse_pos.x() + 12.0f;
        float ty = m_dnd->image ? y + h + 4.0f : (float) m_mouse_pos.y() + 16.0f;
        nvgTextBounds(ctx, cx, ty, pv.label.c_str(), nullptr, bounds);
        nvgBeginPath(ctx);
        nvgRoundedRect(ctx, bounds[0] - 6.0f, bounds[1] - 2.0f,
                       bounds[2] - bounds[0] + 12.0f, bounds[3] - bounds[1] + 4.0f, 4.0f);
        nvgFillColor(ctx, nvgRGBA(0, 0, 0, 200));
        nvgFill(ctx);
        nvgFillColor(ctx, nvgRGBA(255, 255, 255, 255));
        nvgText(ctx, cx, ty, pv.label.c_str(), nullptr);
    }
    nvgRestore(ctx);
}

void Screen::scroll_callback_event(double x, double y) {
    m_last_interaction = glfwGetTime();
    try {
        if (Window *modal = front_modal(m_children)) {
            if (!modal->contains(m_mouse_pos) && !over_open_popup(m_children, m_mouse_pos))
                return;
        }
        m_redraw |= scroll_event(m_mouse_pos, Vector2f(x, y));
    }
    catch (const std::exception& e) {
        std::cerr << "Caught exception in event handler: " << e.what() << std::endl;
    }
}

void Screen::resize_callback_event(int, int) {
#if defined(EMSCRIPTEN)
    return;
#endif
    Vector2i fb_size, size;
    glfwGetFramebufferSize(m_glfw_window, &fb_size[0], &fb_size[1]);
    glfwGetWindowSize(m_glfw_window, &size[0], &size[1]);
    if (fb_size == Vector2i(0, 0) || size == Vector2i(0, 0))
        return;
    m_fbsize = fb_size; m_size = size;

#if defined(NANOGUI_WAYLAND) || defined(__APPLE__)
    // Logical size already correct.
#elif defined(_WIN32) || defined(__linux__) || defined(EMSCRIPTEN)
    m_size = Vector2i(Vector2f(m_size) / m_pixel_ratio);
#endif

    m_last_interaction = glfwGetTime();

#if defined(NANOGUI_USE_METAL)
    if (m_depth_stencil_texture)
        m_depth_stencil_texture->resize(fb_size);
#endif

    try {
        resize_event(m_size);
    }
    catch (const std::exception& e) {
        std::cerr << "Caught exception in event handler: " << e.what() << std::endl;
    }
    redraw();
}

/*
void Screen::update_focus(Widget* widget) {
    // First, notify all previously focused widgets that they're losing focus
    for (auto w : m_focus_path) {
        if (w != nullptr && w->focused())
            w->focus_event(false);
    }

    // Now clear the path and build the new one
    m_focus_path.clear();
    Widget* window = nullptr;
    while (widget) {
        m_focus_path.push_back(widget);
        if (dynamic_cast<Window*>(widget))
            window = widget;
        widget = widget->parent();
    }

    // Set focus to the new widgets
    for (auto it = m_focus_path.rbegin(); it != m_focus_path.rend(); ++it)
        (*it)->focus_event(true);

    if (window)
        move_window_to_front((Window*)window);
}
*/

/*
void Screen::update_focus(Widget* widget) {
    m_focus_path.clear();
    Widget* window = nullptr;
    while (widget) {
        m_focus_path.push_back(widget);
        if (dynamic_cast<Window*>(widget))
            window = widget;
        widget = widget->parent();
    }
    for (auto it = m_focus_path.rbegin(); it != m_focus_path.rend(); ++it)
        (*it)->focus_event(true);
    if (window)
        move_window_to_front((Window*)window);
}
*/

void Screen::update_focus(Widget* widget) {
	// Clear focus. Also clear m_focused — dropping the path alone left the
	// widget drawing its own focus ring (combo-box items after the popup
	// closed). Leave the Screen itself alone; GLFW drives that flag.
	if(!widget) {
        std::vector<Widget*> prev;
        prev.swap(m_focus_path);
        for (Widget* w : prev) {
            if (w == nullptr || !w->focused())
                continue;
            if (dynamic_cast<Screen*>(w))
                continue;
            w->focus_event(false);
        }
		return;
	}

    /* A widget whose parents don't reach this screen is detached (its
     * window was just disposed, say from its own button). Focusing it
     * would hold pointers to widgets about to be freed: clear focus. */
    {
        const Widget* top = widget;
        while (top->parent())
            top = top->parent();
        if (top != this) {
            update_focus(nullptr);
            return;
        }
    }

    for (auto w : m_focus_path) {
        if (w == nullptr || !w->focused())
            continue;
        w->focus_event(false);
    }
    m_focus_path.clear();
    Widget* window = nullptr;
    while (widget) {
        m_focus_path.push_back(widget);
        if (dynamic_cast<Window*>(widget))
            window = widget;
        widget = widget->parent();
    }
    for (auto it = m_focus_path.rbegin(); it != m_focus_path.rend(); ++it)
        (*it)->focus_event(true);

    if (window)
        move_window_to_front((Window*)window);
}

bool Screen::zoom_callback_event(double magnification, const Vector2i& pos) {
    // First try the focused widget / path
    bool handled = false;
    if (!m_focus_path.empty()) {
        for (auto it = m_focus_path.rbegin(); it != m_focus_path.rend(); ++it) {
            if ((*it)->zoom_event(magnification, pos)) {
                handled = true;
                break;
            }
        }
    }
    // Fall back to normal widget traversal
    if (!handled)
        handled = Widget::zoom_event(magnification, pos);
    /* Pinch is not a GLFW scroll callback, so nothing else sets m_redraw.
     * redraw() also posts an empty event, which wakes glfwWaitEvents. */
    if (handled)
        redraw();
    return handled;
}

void Screen::dispose_window(Window* window) {
    if (std::find(m_focus_path.begin(), m_focus_path.end(), window) != m_focus_path.end())
        m_focus_path.clear();
    if (m_drag_widget == window)
        m_drag_widget = nullptr;
    remove_child(window);
}

void Screen::center_window(Window* window) {
    if (window->size() == 0) {
        window->set_size(window->preferred_size(m_nvg_context));
        window->perform_layout(m_nvg_context);
    }
    const int margin = 16;
    Vector2i pos = (m_size - window->size()) / 2;
    /* A window taller than the screen used to sit on the vertical center,
     * so the bottom (and sometimes the top) landed outside the window. */
    if (pos.x() < margin)
        pos.x() = margin;
    if (pos.y() < margin)
        pos.y() = margin;
    if (pos.x() + window->width() > m_size.x() - margin)
        pos.x() = std::max(margin, m_size.x() - window->width() - margin);
    if (pos.y() + window->height() > m_size.y() - margin)
        pos.y() = std::max(margin, m_size.y() - window->height() - margin);
    window->set_position(pos);
}

void Screen::end_mouse_dispatch() {
    if (m_mouse_dispatch > 0)
        --m_mouse_dispatch;
    if (m_mouse_dispatch > 0)
        return;
    std::vector<Window*> raise;
    raise.swap(m_raise_after_mouse);
    for (Window *w : raise)
        move_window_to_front(w);
}

void Screen::move_window_to_front(Window* window) {
    /* A root window is the backdrop the other windows sit on.  Raising it --
       which update_focus() does for whatever window you click -- buries every
       open dialog behind it, so clicking the app "loses" the Preferences or
       compose window.  Leave the z-order alone for roots; they are created
       first and so already sit at the bottom. */
    if (!window || window->is_root())
        return;

    /* The click that opens a menu is still walking m_children. Reordering
       now invalidates that walk. Remember the window and raise it when the
       click returns. Last request stays last, so the menu ends up in front. */
    if (m_mouse_dispatch > 0) {
        auto at = std::find(m_raise_after_mouse.begin(), m_raise_after_mouse.end(), window);
        if (at != m_raise_after_mouse.end())
            m_raise_after_mouse.erase(at);
        m_raise_after_mouse.push_back(window);
        return;
    }

    /* Reorder only. A window that isn't ours any more (disposed: its entry
     * and reference went to the cleanup queue) must not be pushed back:
     * do_widget_cleanup sees no parent, frees it, and the list keeps a
     * dangling pointer for the next draw to walk (an nmail crash in
     * dynamic_cast over children()). */
    auto at = std::find(m_children.begin(), m_children.end(), window);
    if (at == m_children.end())
        return;
    m_children.erase(at);
    m_children.push_back(window);
    /* Brute force topological sort (no problem for a few windows..) */
    bool changed = false;
    do {
        size_t base_index = 0;
        for (size_t index = 0; index < m_children.size(); ++index)
            if (m_children[index] == window)
                base_index = index;
        changed = false;
        for (size_t index = 0; index < m_children.size(); ++index) {
            Popup* pw = dynamic_cast<Popup*>(m_children[index]);
            if (pw && pw->parent_window() == window && index < base_index) {
                move_window_to_front(pw);
                changed = true;
                break;
            }
        }
    } while (changed);
}

void Screen::do_widget_cleanup() {
    /* Destroy outside the lock. A Dropdown's destructor disposes its
     * screen-level menu, and that remove_child takes this same mutex.
     * Holding it across dec_ref deadlocks — New Document's OK, and any
     * window that owns a menu, froze on the next frame. Destructors queue
     * those menus; drain them on the following pass. */
    for (;;) {
        std::vector<Widget*> batch;
        {
            std::lock_guard<std::mutex> lock(g_widgets_to_cleanup_mutex);
            if (g_widgets_to_cleanup.empty())
                return;
            batch.swap(g_widgets_to_cleanup);
        }
        for (Widget* w : batch) {
            if (!w)
                continue;
            if (Widget* p = w->parent()) {
                auto& ch = p->m_children;
                ch.erase(std::remove(ch.begin(), ch.end(), w), ch.end());
                w->set_parent(nullptr);
            } else {
                /* Released, so not ours; a stray entry (put back without a
                 * reference) must not outlive it. */
                m_children.erase(std::remove(m_children.begin(), m_children.end(), w),
                                 m_children.end());
            }
            w->dec_ref();
        }
    }
}

void Screen::register_animation(Widget* w) {
    m_active_animations.insert(w);
}

void Screen::unregister_animation(Widget* w) {
    m_active_animations.erase(w);
}

bool Screen::animation_in_progress() const {
    return !m_active_animations.empty();
}

bool Screen::tooltip_fade_in_progress() const {
    double elapsed = glfwGetTime() - m_last_interaction;
    if (elapsed < 0.25f || elapsed > 1.25f)
        return false;
    /* Temporarily increase the frame rate to fade in the tooltip */
    const Widget* widget = find_widget(m_mouse_pos);
    return widget && !widget->tooltip().empty();
}

Texture::PixelFormat Screen::pixel_format() const {
#if defined(NANOGUI_USE_METAL)
    if (!m_float_buffer)
        return Texture::PixelFormat::BGRA;
#endif
    return Texture::PixelFormat::RGBA;
}

Texture::ComponentFormat Screen::component_format() const {
    if (m_float_buffer)
        return Texture::ComponentFormat::Float16;
    else
        return Texture::ComponentFormat::UInt8;
}

#if defined(NANOGUI_USE_METAL)
void* Screen::metal_layer() const {
    return metal_window_layer(glfwGetCocoaWindow(m_glfw_window));
}
#endif

NAMESPACE_END(nanogui)
