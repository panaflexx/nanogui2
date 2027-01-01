/*
 * fourty-two/browser_app.h — Top-level NanoGUI tabbed browser window with
 * address bar, history buttons, TabWidget, and collapsible JS DevTools drawer.
 */
#pragma once

#include "browser_tab.h"
#include "media_player.h"
#include "net.h"

#ifdef FT_HAVE_FFMPEG
#include "../safewatch/video_renderer.h"
#endif

#include <nanogui/button.h>
#include <nanogui/label.h>
#include <nanogui/menu.h>
#include <nanogui/screen.h>
#include <nanogui/tabwidget.h>
#include <nanogui/textarea.h>
#include <nanogui/textbox.h>
#include <nanogui/window.h>

#include <memory>
#include <string>
#include <unordered_map>

namespace ft {

class BrowserApp : public nanogui::Screen {
public:
    explicit BrowserApp(const std::string &initial_url = "about:home",
                        int init_w = 1240, int init_h = 860, bool resizable = true);
    ~BrowserApp() override;

    int open_tab(const std::string &url, bool activate = true);
    void close_tab(int tab_id);
    BrowserTab *active_tab() const;

    void set_screenshot_path(const std::string &path);
    void set_screenshot_click(const std::string &selector) { m_screenshot_click = selector; }
    void set_perf_prompt(const std::string &prompt);

    bool keyboard_event(int key, int scancode, int action, int modifiers) override;
    void draw_contents() override;
    void draw(NVGcontext *ctx) override;

private:
    void sync_chrome();
    void refresh_console_view();
    void append_console_line(const ConsoleEntry &e);
    void apply_theme(nanogui::ThemeMode mode);
    void toggle_devtools();
    void show_context_menu(const ContextHit &hit);
    void save_image_dialog(const std::string &img_url);
    bool save_screenshot(const std::string &path);
    void maybe_finish_screenshot();
    void step_perf_benchmark();

    NetClient m_net;
    bool      m_dark = false;
    bool      m_devtools_open = false;

    nanogui::RootWindow *m_root_window = nullptr;
    nanogui::PopupMenu  *m_ctx_menu = nullptr;
    nanogui::Button     *m_back_btn = nullptr;
    nanogui::Button    *m_fwd_btn = nullptr;
    nanogui::Button    *m_reload_btn = nullptr;
    nanogui::Button    *m_theme_btn = nullptr;
    nanogui::Button    *m_devtools_btn = nullptr;
    nanogui::TextBox   *m_url_bar = nullptr;
    nanogui::TabWidget *m_tabs = nullptr;
    nanogui::Widget    *m_devtools_pane = nullptr;
    nanogui::TextArea  *m_console_out = nullptr;
    nanogui::TextBox   *m_console_in = nullptr;
    std::string         m_console_text;
    nanogui::Label     *m_status_lbl = nullptr;
    nanogui::Label     *m_zoom_lbl = nullptr;

    std::unordered_map<int, std::unique_ptr<BrowserTab>> m_tab_map;
#ifdef FT_HAVE_FFMPEG
    safewatch::VideoTextureRenderer m_video_renderer;
#endif

    // CLI --screenshot support
    std::string m_screenshot_path;
    std::string m_screenshot_click;
    bool        m_screenshot_clicked = false;
    bool        m_screenshot_done = false;
    double      m_screenshot_deadline = 0.0;
    double      m_screenshot_grace = -1.0;

    // CLI --perf-prompt support
    std::string m_perf_prompt;
    bool        m_perf_submitted = false;
    bool        m_perf_done = false;
    double      m_perf_start_time = 0.0;
    double      m_perf_ready_at = -1.0;
    double      m_perf_last_frame = 0.0;
    double      m_perf_last_log = 0.0;
    double      m_perf_deadline = 0.0;
    double      m_perf_finish_grace = -1.0;
};

} // namespace ft
