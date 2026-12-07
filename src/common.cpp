/*
    nanogui/nanogui.cpp -- Basic initialization and utility routines

    NanoGUI was developed by Wenzel Jakob <wenzel.jakob@epfl.ch>.
    The widget drawing code is based on the NanoVG demo application
    by Mikko Mononen.

    All rights reserved. Use of this source code is governed by a
    BSD-style license that can be found in the LICENSE.txt file.
*/

#include "nanogui/widget.h"
#include <nanogui/screen.h>
#include <vector>

#if defined(_WIN32)
#  ifndef NOMINMAX
#  define NOMINMAX 1
#  endif
#  include <windows.h>
#endif

#include <nanogui/opengl.h>
#include <nanogui/metal.h>
#include <map>
#include <thread>
#include <chrono>
#include <mutex>
#include <iostream>

#if !defined(_WIN32)
#  include <locale.h>
#  include <dirent.h>
#elif !defined(__linux__)
#  include <signal.h>
#endif

#if !defined(_WIN32)
#  include <poll.h>
#  include <unistd.h>
#  include <cerrno>
#  include <sys/wait.h>
#endif
#if !defined(_WIN32) && !defined(__APPLE__) && !defined(EMSCRIPTEN)
#  include <dlfcn.h>
#  include <cctype>
#  include <cstring>
#  include <cstdint>
#  include <type_traits>
#endif

#if defined(EMSCRIPTEN)
#  include <emscripten/emscripten.h>
#endif

NAMESPACE_BEGIN(nanogui)

extern std::map<GLFWwindow *, Screen *> __nanogui_screens;

#if defined(__APPLE__)
  extern void disable_saved_application_state_osx();
#endif

void init() {
    #if !defined(_WIN32)
        /* Avoid locale-related number parsing issues */
        setlocale(LC_NUMERIC, "C");
    #endif

    #if defined(__APPLE__)
        disable_saved_application_state_osx();
    #endif

    glfwSetErrorCallback(
        [](int error, const char *descr) {
            if (error == GLFW_NOT_INITIALIZED)
                return; /* Ignore */
            std::cerr << "GLFW error " << error << ": " << descr << std::endl;
        }
    );

    if (!glfwInit())
        throw std::runtime_error("Could not initialize GLFW!");

#if defined(NANOGUI_USE_METAL)
    metal_init();
#endif

    glfwSetTime(0);
}

static bool mainloop_active = false;

#if defined(EMSCRIPTEN)
static double emscripten_last = 0;
static float emscripten_refresh = 0;
#endif

std::mutex m_async_mutex;
std::vector<std::function<void()>> m_async_functions;
std::vector<Widget *> g_widgets_to_cleanup;
std::mutex g_widgets_to_cleanup_mutex;

void mainloop(float refresh, bool show_fps) {
    if (mainloop_active)
        throw std::runtime_error("Main loop is already running!");

    auto mainloop_iteration = []() {
        int num_screens = 0;

        #if defined(EMSCRIPTEN)
            double emscripten_now = glfwGetTime();
            bool emscripten_redraw = false;
            if (float((emscripten_now - emscripten_last) * 1000) > emscripten_refresh) {
                emscripten_redraw = true;
                emscripten_last = emscripten_now;
            }
        #endif

        /* Run async functions — swap out so callbacks can re-enqueue
           via nanogui::async() without dead-locking m_async_mutex. */
        std::vector<std::function<void()>> funcs;
        {
            std::lock_guard<std::mutex> guard(m_async_mutex);
            funcs.swap(m_async_functions);
        }
        for (auto &f : funcs)
            f();
        for(auto kv : __nanogui_screens)
            kv.second->do_widget_cleanup();

        for (auto kv : __nanogui_screens) {
            Screen *screen = kv.second;
            if (!screen->visible()) {
                continue;
            } else if (glfwWindowShouldClose(screen->glfw_window())) {
                screen->set_visible(false);
                continue;
            }
            #if defined(EMSCRIPTEN)
                if (emscripten_redraw || screen->tooltip_fade_in_progress())
                    screen->redraw();
            #endif
            screen->draw_all();
            num_screens++;
        }

        if (num_screens == 0) {
            /* Give up if there was nothing to draw */
            mainloop_active = false;
            return;
        }

        #if !defined(EMSCRIPTEN)
            /* Wait for mouse/keyboard or empty refresh events */
            glfwWaitEvents();
        #endif
    };

#if defined(EMSCRIPTEN)
    emscripten_refresh = refresh;
    /* The following will throw an exception and enter the main
       loop within Emscripten. This means that none of the code below
       (or in the caller, for that matter) will be executed */
    emscripten_set_main_loop(mainloop_iteration, 0, 1);
#endif

    mainloop_active = true;

    std::thread refresh_thread;
    std::chrono::microseconds quantum;
    size_t quantum_count = 1;
    if (refresh >= 0) {
        quantum = std::chrono::microseconds((int64_t)(refresh * 1'000));
        while (quantum.count() > 50'000) {
            quantum /= 2;
            quantum_count *= 2;
        }
    } else {
        quantum = std::chrono::microseconds(50'000);
        quantum_count = std::numeric_limits<size_t>::max();
    }

    /* Quantum used while an animation is running. We want a much higher
       refresh rate (~60 FPS) so animations look smooth, independent of
       the user-supplied `refresh` argument. */
    const std::chrono::microseconds animation_quantum(16'667);

    /* If there are no mouse/keyboard events, try to refresh the
       view roughly every 50 ms (default); this is to support animations
       such as progress bars while keeping the system load
       reasonably low. While a widget animation is in progress we tick
       faster so the animation runs smoothly. */
    refresh_thread = std::thread(
        [quantum, quantum_count, animation_quantum]() {
            while (true) {
                for (size_t i = 0; i < quantum_count; ++i) {
                    if (!mainloop_active)
                        return;

                    bool any_animating = false;
                    for (auto kv : __nanogui_screens) {
                        if (kv.second->animation_in_progress()) {
                            any_animating = true;
                            break;
                        }
                    }

                    /* Use a smaller sleep when animating so we wake up
                       often enough to drive ~60 FPS redraws. */
                    std::this_thread::sleep_for(
                        any_animating ? std::min(quantum, animation_quantum)
                                      : quantum);

                    for (auto kv : __nanogui_screens) {
                        Screen* s = kv.second;
                        if (s->tooltip_fade_in_progress() ||
                            s->animation_in_progress())
                            s->redraw();
                    }
                }
                for (auto kv : __nanogui_screens)
                    kv.second->redraw();
            }
        }
    );

    try {
		auto last_time = std::chrono::steady_clock::now();
		int frame_count = 0;
		double elapsed_total = 0.0;

		while (mainloop_active) {
			auto current_time = std::chrono::steady_clock::now();
			auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(current_time - last_time).count() / 1'000'000.0;
			last_time = current_time;
			frame_count++;
			elapsed_total += elapsed;

			mainloop_iteration();

			// Print FPS every second
			if (elapsed_total >= 1.0 && show_fps) {
				float fps = frame_count / elapsed_total;
				//std::cout << "FPS: " << fps << std::endl;
				printf("FPS: %0.1f     \r", fps);
				fflush(stdout);
				frame_count = 0;
				elapsed_total = 0.0;
			}

			/* Process events once more */
			glfwPollEvents();
		}
    } catch (const std::exception &e) {
        std::cerr << "Caught exception in main loop: " << e.what() << std::endl;
        leave();
    }

    refresh_thread.join();
}





void async(const std::function<void()> &func) {
    std::lock_guard<std::mutex> guard(m_async_mutex);
    m_async_functions.push_back(func);
}

void process_async() {
    std::vector<std::function<void()>> funcs;
    {
        std::lock_guard<std::mutex> guard(m_async_mutex);
        funcs.swap(m_async_functions);
    }
    for (auto &f : funcs)
        f();
}

void leave() {
    mainloop_active = false;
}

bool active() {
    return mainloop_active;
}

void shutdown() {
    glfwTerminate();

#if defined(NANOGUI_USE_METAL)
    metal_shutdown();
#endif
}

#if defined(__clang__)
#  define NANOGUI_FALLTHROUGH [[clang::fallthrough]];
#elif defined(__GNUG__)
#  define NANOGUI_FALLTHROUGH __attribute__ ((fallthrough));
#else
#  define NANOGUI_FALLTHROUGH
#endif

std::string utf8(uint32_t c) {
    char seq[8];
    int n = 0;
    if (c < 0x80) n = 1;
    else if (c < 0x800) n = 2;
    else if (c < 0x10000) n = 3;
    else if (c < 0x200000) n = 4;
    else if (c < 0x4000000) n = 5;
    else if (c <= 0x7fffffff) n = 6;
    seq[n] = '\0';
    switch (n) {
        case 6: seq[5] = 0x80 | (c & 0x3f); c = c >> 6; c |= 0x4000000; NANOGUI_FALLTHROUGH
        case 5: seq[4] = 0x80 | (c & 0x3f); c = c >> 6; c |= 0x200000;  NANOGUI_FALLTHROUGH
        case 4: seq[3] = 0x80 | (c & 0x3f); c = c >> 6; c |= 0x10000;   NANOGUI_FALLTHROUGH
        case 3: seq[2] = 0x80 | (c & 0x3f); c = c >> 6; c |= 0x800;     NANOGUI_FALLTHROUGH
        case 2: seq[1] = 0x80 | (c & 0x3f); c = c >> 6; c |= 0xc0;      NANOGUI_FALLTHROUGH
        case 1: seq[0] = c;
    }
    return std::string(seq, seq + n);
}

int __nanogui_get_image(NVGcontext *ctx, const std::string &name, uint8_t *data, uint32_t size) {
    static std::map<std::string, int> icon_cache;
    auto it = icon_cache.find(name);
    if (it != icon_cache.end())
        return it->second;
    int icon_id = nvgCreateImageMem(ctx, 0, data, size);
    if (icon_id == 0)
        throw std::runtime_error("Unable to load resource data.");
    icon_cache[name] = icon_id;
    return icon_id;
}

std::vector<std::pair<int, std::string>>
load_image_directory(NVGcontext *ctx, const std::string &path) {
    std::vector<std::pair<int, std::string> > result;
#if !defined(_WIN32)
    DIR *dp = opendir(path.c_str());
    if (!dp)
        throw std::runtime_error("Could not open image directory!");
    struct dirent *ep;
    while ((ep = readdir(dp))) {
        const char *fname = ep->d_name;
#else
    WIN32_FIND_DATA ffd;
    std::string search_path = path + "/*.*";
    HANDLE handle = FindFirstFileA(search_path.c_str(), &ffd);
    if (handle == INVALID_HANDLE_VALUE)
        throw std::runtime_error("Could not open image directory!");
    do {
        const char *fname = ffd.cFileName;
#endif
        if (strstr(fname, "png") == nullptr)
            continue;
        std::string full_name = path + "/" + std::string(fname);
        int img = nvgCreateImage(ctx, full_name.c_str(), 0);
        if (img == 0)
            throw std::runtime_error("Could not open image data!");
        result.push_back(
            std::make_pair(img, full_name.substr(0, full_name.length() - 4)));
#if !defined(_WIN32)
    }
    closedir(dp);
#else
    } while (FindNextFileA(handle, &ffd) != 0);
    FindClose(handle);
#endif
    return result;
}

static int g_input_blocked = 0;

bool input_blocked() { return g_input_blocked > 0; }

void begin_modal_work() { ++g_input_blocked; }

void end_modal_work() {
    if (g_input_blocked > 0 && --g_input_blocked == 0)
        for (auto kv : __nanogui_screens)
            kv.second->reset_input_state();
}

void pump_modal_work() {
#if !defined(EMSCRIPTEN)
    glfwPollEvents();
    for (auto kv : __nanogui_screens) {
        Screen *screen = kv.second;
        if (screen->visible() && !glfwWindowShouldClose(screen->glfw_window()))
            screen->draw_all();
    }
#endif
}

#if !defined(_WIN32) && !defined(EMSCRIPTEN)
std::string run_modal_command(const std::string &cmd, int *status) {
    FILE *pipe = popen(cmd.c_str(), "r");
    if (!pipe)
        throw std::runtime_error("popen() failed -- could not run \"" + cmd + "\"");
    const int fd = fileno(pipe);

    std::string out;
    {
        /* Input stays off until the command is gone, even if a draw throws */
        struct Block {
            Block() { begin_modal_work(); }
            ~Block() { end_modal_work(); }
        } block;

        char buf[4096];
        for (;;) {
            /* Wait a frame for output; between, answer the window system
               (Wayland pings, resizes, exposes) and repaint what changed. */
            pollfd pfd{fd, POLLIN, 0};
            const int r = ::poll(&pfd, 1, 16);
            if (r < 0 && errno != EINTR)
                break;
            if (r > 0) {
                const ssize_t n = ::read(fd, buf, sizeof buf);
                if (n > 0) {
                    out.append(buf, (size_t) n);
                    continue;
                }
                if (n == 0)
                    break;                     // the command closed its stdout
                if (errno != EINTR && errno != EAGAIN)
                    break;
            }
            pump_modal_work();
        }
    }
    const int rc = pclose(pipe);
    if (status)
        *status = rc;
    return out;
}
#endif

#if !defined(_WIN32) && !defined(__APPLE__) && !defined(EMSCRIPTEN)
/* ---------------------------------------------------------------------------
 * XDG Desktop Portal file chooser (org.freedesktop.portal.FileChooser).
 *
 * The desktop's own picker: GNOME's on Ubuntu, KDE's on Plasma, Folio on
 * Omarchy.  libdbus-1 is loaded with dlopen so it is not a link-time
 * dependency; when it, the session bus, or a FileChooser backend is missing,
 * file_dialog() falls back to zenity.
 *
 * Flow: subscribe to the Request.Response signal on the predicted request
 * path (from our handle_token), call OpenFile/SaveFile, then pump the UI
 * until the Response arrives with file:// URIs.
 * ------------------------------------------------------------------------ */
namespace {

/* libdbus ABI (dbus-errors.h / dbus-message.h, 64-bit and 32-bit). */
struct PDBusError {
    const char *name, *message;
    unsigned int d1 : 1, d2 : 1, d3 : 1, d4 : 1, d5 : 1;
    void *padding1;
};
struct PDBusIter {
    void *d1, *d2;
    uint32_t d3;
    int d4, d5, d6, d7, d8, d9, d10, d11;
    int pad1;
    void *pad2, *pad3;
};
enum : int {
    T_BYTE = 'y', T_BOOL = 'b', T_UINT32 = 'u', T_STRING = 's', T_PATH = 'o',
    T_ARRAY = 'a', T_VARIANT = 'v', T_STRUCT = 'r', T_DICT_ENTRY = 'e'
};

struct PDBus {
    bool ok = false;
    void (*error_init)(PDBusError *);
    void (*error_free)(PDBusError *);
    uint32_t (*error_is_set)(const PDBusError *);
    void *(*bus_get_private)(int, PDBusError *);
    const char *(*bus_get_unique_name)(void *);
    void (*bus_add_match)(void *, const char *, PDBusError *);
    void (*bus_remove_match)(void *, const char *, PDBusError *);
    void (*conn_close)(void *);
    void (*conn_unref)(void *);
    void (*conn_set_exit_on_disconnect)(void *, uint32_t);
    uint32_t (*conn_read_write)(void *, int);
    void *(*conn_pop_message)(void *);
    void *(*conn_send_block)(void *, void *, int, PDBusError *);
    void *(*msg_new_method_call)(const char *, const char *, const char *, const char *);
    void (*msg_unref)(void *);
    uint32_t (*msg_is_signal)(void *, const char *, const char *);
    const char *(*msg_get_path)(void *);
    void (*iter_init_append)(void *, PDBusIter *);
    uint32_t (*iter_append_basic)(PDBusIter *, int, const void *);
    uint32_t (*iter_open)(PDBusIter *, int, const char *, PDBusIter *);
    uint32_t (*iter_close)(PDBusIter *, PDBusIter *);
    uint32_t (*iter_init)(void *, PDBusIter *);
    int (*iter_type)(PDBusIter *);
    void (*iter_get_basic)(PDBusIter *, void *);
    void (*iter_recurse)(PDBusIter *, PDBusIter *);
    uint32_t (*iter_next)(PDBusIter *);

    PDBus() {
        void *lib = dlopen("libdbus-1.so.3", RTLD_NOW | RTLD_LOCAL);
        if (!lib) return;
        bool all = true;
        auto sym = [&](auto &fn, const char *name) {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(dlsym(lib, name));
            if (!fn) all = false;
        };
        sym(error_init, "dbus_error_init");
        sym(error_free, "dbus_error_free");
        sym(error_is_set, "dbus_error_is_set");
        sym(bus_get_private, "dbus_bus_get_private");
        sym(bus_get_unique_name, "dbus_bus_get_unique_name");
        sym(bus_add_match, "dbus_bus_add_match");
        sym(bus_remove_match, "dbus_bus_remove_match");
        sym(conn_close, "dbus_connection_close");
        sym(conn_unref, "dbus_connection_unref");
        sym(conn_set_exit_on_disconnect, "dbus_connection_set_exit_on_disconnect");
        sym(conn_read_write, "dbus_connection_read_write");
        sym(conn_pop_message, "dbus_connection_pop_message");
        sym(conn_send_block, "dbus_connection_send_with_reply_and_block");
        sym(msg_new_method_call, "dbus_message_new_method_call");
        sym(msg_unref, "dbus_message_unref");
        sym(msg_is_signal, "dbus_message_is_signal");
        sym(msg_get_path, "dbus_message_get_path");
        sym(iter_init_append, "dbus_message_iter_init_append");
        sym(iter_append_basic, "dbus_message_iter_append_basic");
        sym(iter_open, "dbus_message_iter_open_container");
        sym(iter_close, "dbus_message_iter_close_container");
        sym(iter_init, "dbus_message_iter_init");
        sym(iter_type, "dbus_message_iter_get_arg_type");
        sym(iter_get_basic, "dbus_message_iter_get_basic");
        sym(iter_recurse, "dbus_message_iter_recurse");
        sym(iter_next, "dbus_message_iter_next");
        ok = all;   // lib stays loaded for the life of the process
    }
};

PDBus &pdbus() {
    static PDBus api;
    return api;
}

/* file:///a%20b -> /a b.  Non-file URIs (remote mounts) are skipped. */
bool portal_uri_to_path(const std::string &uri, std::string &out) {
    const char *prefix = "file://";
    if (uri.compare(0, 7, prefix) != 0) return false;
    size_t i = 7;
    if (i < uri.size() && uri[i] != '/') {        // file://host/path
        i = uri.find('/', i);
        if (i == std::string::npos) return false;
    }
    out.clear();
    for (; i < uri.size(); ++i) {
        char c = uri[i];
        if (c == '%' && i + 2 < uri.size() &&
            std::isxdigit((unsigned char) uri[i + 1]) &&
            std::isxdigit((unsigned char) uri[i + 2])) {
            out += (char) std::stoi(uri.substr(i + 1, 2), nullptr, 16);
            i += 2;
        } else {
            out += c;
        }
    }
    return !out.empty();
}

/* Returns the chosen paths.  `available` is false when the portal could not
 * be asked at all (no libdbus, no bus, no FileChooser backend) so the caller
 * can try another chooser; a cancel leaves it true with an empty result. */
std::vector<std::string>
portal_file_dialog(const std::vector<std::pair<std::string, std::string>> &filetypes,
                   bool save, bool multiple, const std::string &initial_folder,
                   bool &available) {
    available = false;
    PDBus &d = pdbus();
    if (!d.ok) return {};

    PDBusError err;
    d.error_init(&err);
    void *conn = d.bus_get_private(0 /* DBUS_BUS_SESSION */, &err);
    if (!conn || d.error_is_set(&err)) { d.error_free(&err); return {}; }
    d.conn_set_exit_on_disconnect(conn, 0);
    struct ConnGuard {
        PDBus &d; void *c;
        ~ConnGuard() { d.conn_close(c); d.conn_unref(c); }
    } conn_guard{d, conn};

    /* Request path: /org/freedesktop/portal/desktop/request/SENDER/TOKEN,
     * SENDER being our unique name without ':' and with '.' -> '_'. */
    static int serial = 0;
    const std::string token = "nanogui" + std::to_string((long) getpid()) +
                              "_" + std::to_string(++serial);
    std::string sender = d.bus_get_unique_name(conn) ? d.bus_get_unique_name(conn) : "";
    if (!sender.empty() && sender[0] == ':') sender.erase(0, 1);
    for (char &c : sender) if (c == '.') c = '_';
    std::string handle = "/org/freedesktop/portal/desktop/request/" + sender + "/" + token;

    auto match_for = [](const std::string &path) {
        return "type='signal',interface='org.freedesktop.portal.Request',"
               "member='Response',path='" + path + "'";
    };
    std::string match = match_for(handle);
    d.bus_add_match(conn, match.c_str(), &err);
    if (d.error_is_set(&err)) { d.error_free(&err); return {}; }

    void *call = d.msg_new_method_call("org.freedesktop.portal.Desktop",
                                       "/org/freedesktop/portal/desktop",
                                       "org.freedesktop.portal.FileChooser",
                                       save ? "SaveFile" : "OpenFile");
    if (!call) return {};

    /* (parent_window s, title s, options a{sv}) */
    PDBusIter args, opts;
    d.iter_init_append(call, &args);
    const char *parent = "";
    const char *title = save ? "Save File" : (multiple ? "Open Files" : "Open File");
    d.iter_append_basic(&args, T_STRING, &parent);
    d.iter_append_basic(&args, T_STRING, &title);
    d.iter_open(&args, T_ARRAY, "{sv}", &opts);

    auto entry = [&](const char *key, const char *sig, auto &&fill) {
        PDBusIter e, v;
        d.iter_open(&opts, T_DICT_ENTRY, nullptr, &e);
        d.iter_append_basic(&e, T_STRING, &key);
        d.iter_open(&e, T_VARIANT, sig, &v);
        fill(v);
        d.iter_close(&e, &v);
        d.iter_close(&opts, &e);
    };
    auto put_bool = [&](const char *key, bool b) {
        entry(key, "b", [&](PDBusIter &v) {
            uint32_t val = b ? 1u : 0u;
            d.iter_append_basic(&v, T_BOOL, &val);
        });
    };
    entry("handle_token", "s", [&](PDBusIter &v) {
        const char *t = token.c_str();
        d.iter_append_basic(&v, T_STRING, &t);
    });
    put_bool("modal", true);
    if (!save) put_bool("multiple", multiple);

    /* filters a(sa(us)): (name, [(0 = glob, "*.ext")]).  Open with several
     * types first offers all of them together, as the zenity path does. */
    if (!filetypes.empty()) {
        std::vector<std::pair<std::string, std::vector<std::string>>> filters;
        if (!save && filetypes.size() > 1) {
            std::vector<std::string> all;
            for (auto &ft : filetypes) all.push_back("*." + ft.first);
            filters.push_back({"Supported file types", all});
        }
        for (auto &ft : filetypes)
            filters.push_back({ft.second, {"*." + ft.first}});
        entry("filters", "a(sa(us))", [&](PDBusIter &v) {
            PDBusIter list;
            d.iter_open(&v, T_ARRAY, "(sa(us))", &list);
            for (auto &f : filters) {
                PDBusIter st, pats;
                d.iter_open(&list, T_STRUCT, nullptr, &st);
                const char *name = f.first.c_str();
                d.iter_append_basic(&st, T_STRING, &name);
                d.iter_open(&st, T_ARRAY, "(us)", &pats);
                for (auto &g : f.second) {
                    PDBusIter pat;
                    d.iter_open(&pats, T_STRUCT, nullptr, &pat);
                    uint32_t kind = 0;
                    const char *glob = g.c_str();
                    d.iter_append_basic(&pat, T_UINT32, &kind);
                    d.iter_append_basic(&pat, T_STRING, &glob);
                    d.iter_close(&pats, &pat);
                }
                d.iter_close(&st, &pats);
                d.iter_close(&list, &st);
            }
            d.iter_close(&v, &list);
        });
    }

    /* current_folder ay: NUL-terminated bytes. */
    if (!initial_folder.empty()) {
        entry("current_folder", "ay", [&](PDBusIter &v) {
            PDBusIter bytes;
            d.iter_open(&v, T_ARRAY, "y", &bytes);
            for (size_t i = 0; i <= initial_folder.size(); ++i) {
                unsigned char b = i < initial_folder.size()
                                      ? (unsigned char) initial_folder[i] : 0;
                d.iter_append_basic(&bytes, T_BYTE, &b);
            }
            d.iter_close(&v, &bytes);
        });
    }
    d.iter_close(&args, &opts);

    void *reply = d.conn_send_block(conn, call, 25000, &err);
    d.msg_unref(call);
    if (!reply || d.error_is_set(&err)) {
        // No portal service or no FileChooser backend: let the caller fall back.
        d.error_free(&err);
        if (reply) d.msg_unref(reply);
        return {};
    }
    /* Old portals (before handle_token) return a different path; follow it. */
    {
        PDBusIter it;
        if (d.iter_init(reply, &it) && d.iter_type(&it) == T_PATH) {
            const char *path = nullptr;
            d.iter_get_basic(&it, &path);
            if (path && handle != path) {
                d.bus_remove_match(conn, match.c_str(), nullptr);
                handle = path;
                match = match_for(handle);
                d.bus_add_match(conn, match.c_str(), nullptr);
            }
        }
        d.msg_unref(reply);
    }
    available = true;

    /* Wait for Response(u code, a{sv} results), keeping the app drawn and
     * answering the compositor meanwhile (same as run_modal_command). */
    std::vector<std::string> result;
    uint32_t code = 2;
    bool done = false;
    {
        struct Block {
            Block() { begin_modal_work(); }
            ~Block() { end_modal_work(); }
        } block;
        while (!done) {
            if (!d.conn_read_write(conn, 16))
                break;                                  // bus went away
            while (void *msg = d.conn_pop_message(conn)) {
                const char *path = d.msg_get_path(msg);
                if (!done && path && handle == path &&
                    d.msg_is_signal(msg, "org.freedesktop.portal.Request", "Response")) {
                    done = true;
                    PDBusIter it;
                    if (d.iter_init(msg, &it) && d.iter_type(&it) == T_UINT32) {
                        d.iter_get_basic(&it, &code);
                        if (code == 0 && d.iter_next(&it) && d.iter_type(&it) == T_ARRAY) {
                            PDBusIter dict;
                            d.iter_recurse(&it, &dict);
                            for (; d.iter_type(&dict) == T_DICT_ENTRY; d.iter_next(&dict)) {
                                PDBusIter e, v;
                                d.iter_recurse(&dict, &e);
                                const char *key = nullptr;
                                d.iter_get_basic(&e, &key);
                                if (!key || std::strcmp(key, "uris") != 0 || !d.iter_next(&e))
                                    continue;
                                d.iter_recurse(&e, &v);
                                if (d.iter_type(&v) != T_ARRAY) continue;
                                PDBusIter uris;
                                d.iter_recurse(&v, &uris);
                                for (; d.iter_type(&uris) == T_STRING; d.iter_next(&uris)) {
                                    const char *u = nullptr;
                                    d.iter_get_basic(&uris, &u);
                                    std::string p;
                                    if (u && portal_uri_to_path(u, p))
                                        result.push_back(p);
                                }
                            }
                        }
                    }
                }
                d.msg_unref(msg);
            }
            if (!done)
                pump_modal_work();
        }
    }
    d.bus_remove_match(conn, match.c_str(), nullptr);
    /* 0 = chosen, 1 = cancelled, 2 = the backend failed: try another. */
    if (done && code == 2)
        available = false;
    return result;
}

} // namespace
#endif

std::vector<std::string> file_dialog(const std::vector<std::pair<std::string, std::string>> &filetypes, bool save, bool multiple, std::string initial_folder) {
    if (save && multiple) {
        throw std::invalid_argument("save and multiple must not both be true.");
    }

#if defined(__APPLE__)

    auto result = mac_file_dialog(filetypes, save, false);
    //return result.empty() ? "" : result.front();
    return result;

#elif defined(EMSCRIPTEN)
    throw std::runtime_error("Opening files is not supported when NanoGUI is compiled via Emscripten");
#elif defined(_WIN32)
    static const int FILE_DIALOG_MAX_BUFFER = 16384;
    OPENFILENAME ofn;
    ZeroMemory(&ofn, sizeof(OPENFILENAME));
    ofn.lStructSize = sizeof(OPENFILENAME);
    ofn.lpstrInitialDir = initial_folder.c_str();
    char tmp[FILE_DIALOG_MAX_BUFFER];
    ofn.lpstrFile = tmp;
    ZeroMemory(tmp, FILE_DIALOG_MAX_BUFFER);
    ofn.nMaxFile = FILE_DIALOG_MAX_BUFFER;
    ofn.nFilterIndex = 1;

    std::string filter;

    if (!save && filetypes.size() > 1) {
        filter.append("Supported file types (");
        for (size_t i = 0; i < filetypes.size(); ++i) {
            filter.append("*.");
            filter.append(filetypes[i].first);
            if (i + 1 < filetypes.size())
                filter.append(";");
        }
        filter.append(")");
        filter.push_back('\0');
        for (size_t i = 0; i < filetypes.size(); ++i) {
            filter.append("*.");
            filter.append(filetypes[i].first);
            if (i + 1 < filetypes.size())
                filter.append(";");
        }
        filter.push_back('\0');
    }
    for (auto pair : filetypes) {
        filter.append(pair.second);
        filter.append(" (*.");
        filter.append(pair.first);
        filter.append(")");
        filter.push_back('\0');
        filter.append("*.");
        filter.append(pair.first);
        filter.push_back('\0');
    }
    filter.push_back('\0');
    ofn.lpstrFilter = filter.data();

    /* The common dialog switches the process current directory to the
     * folder the user browsed, and OFN_NOCHANGEDIR does not put it back
     * for GetOpenFileName. A later relative load — a new menu theme
     * opening "resources/Roboto-Italic.ttf" — then fails. That throw
     * leaves the modal already on screen, so the window dims and no
     * dialog is drawn. */
    struct RestoreCwd {
        std::wstring path;
        RestoreCwd() {
            DWORD n = GetCurrentDirectoryW(0, nullptr);
            if (n == 0)
                return;
            path.resize(n);
            DWORD wrote = GetCurrentDirectoryW(n, &path[0]);
            if (wrote == 0 || wrote >= n)
                path.clear();
            else
                path.resize(wrote);
        }
        ~RestoreCwd() {
            if (!path.empty())
                SetCurrentDirectoryW(path.c_str());
        }
    } restore_cwd;

    if (save) {
        ofn.Flags = OFN_EXPLORER | OFN_PATHMUSTEXIST | OFN_OVERWRITEPROMPT;
        if (GetSaveFileNameA(&ofn) == FALSE)
            return {};
    } else {
        ofn.Flags = OFN_EXPLORER | OFN_PATHMUSTEXIST | OFN_FILEMUSTEXIST;
        if (multiple)
            ofn.Flags |= OFN_ALLOWMULTISELECT;
        if (GetOpenFileNameA(&ofn) == FALSE)
            return {};
    }

    size_t i = 0;
    std::vector<std::string> result;
    while (tmp[i] != '\0') {
        result.emplace_back(&tmp[i]);
        i += result.back().size() + 1;
    }

    if (result.size() > 1) {
        for (i = 1; i < result.size(); ++i) {
            result[i] = result[0] + "\\" + result[i];
        }
        result.erase(begin(result));
    }

    return result;
#else
    {
        bool available = false;
        auto chosen = portal_file_dialog(filetypes, save, multiple,
                                         initial_folder, available);
        if (available)
            return chosen;
    }
    /* No portal file chooser: zenity. */
    std::string cmd = "zenity --file-selection ";
    // The safest separator for multiple selected paths is /, since / can never occur
    // in file names. Only where two paths are concatenated will there be two / following
    // each other.
    if (multiple)
        cmd += "--multiple --separator=\"/\" ";
    if (save)
        cmd += "--save ";
    /* One --file-filter per type, "Name | *.ext": zenity shows each as its
     * own dropdown entry.  The old code passed a single flag whose pattern
     * was all extensions strung together, so the dropdown had ONE entry
     * with every type lumped in.  Double quotes in a name would break the
     * shell command; none are expected, but swap them out just in case. */
    auto shell_safe = [](std::string s) {
        for (char &c : s)
            if (c == '"' || c == '`')
                c = '\'';
        return s;
    };
    if (!save && filetypes.size() > 1) {
        cmd += "--file-filter=\"Supported file types |";
        for (auto pair : filetypes)
            cmd += " *." + pair.first;
        cmd += "\" ";
    }
    for (auto pair : filetypes)
        cmd += "--file-filter=\"" + shell_safe(pair.second) +
               " | *." + pair.first + "\" ";
    /* The dialog is its own process: keep drawing and answering the
       compositor while it is up, so the app isn't flagged as hung. */
    int zenity_status = 0;
    std::string paths = run_modal_command(cmd, &zenity_status);
    if (WIFEXITED(zenity_status) && WEXITSTATUS(zenity_status) == 127)
        fprintf(stderr, "nanogui: no file chooser available -- install "
                        "xdg-desktop-portal with a FileChooser backend "
                        "(e.g. xdg-desktop-portal-gtk), or zenity\n");
    paths.erase(std::remove(paths.begin(), paths.end(), '\n'), paths.end());

    std::vector<std::string> result;
    while (!paths.empty()) {
        size_t end = paths.find("//");
        if (end == std::string::npos) {
            result.emplace_back(paths);
            paths = "";
        } else {
            result.emplace_back(paths.substr(0, end));
            paths = paths.substr(end + 1);
        }
    }

    return result;
#endif
}

void Object::inc_ref() const {
    m_ref_count++;
}

void Object::dec_ref(bool dealloc) const noexcept {
    --m_ref_count;
    if (m_ref_count == 0 && dealloc) {
        delete this;
    } else if (m_ref_count < 0) {
		// Sometimes the def_ref on the main application causes a dec_ref on itself I think?
        fprintf(stderr, "Internal error: %p: object reference count < 0!\n", this);
        //abort();
    }
}

Object::~Object() { }

NAMESPACE_END(nanogui)
