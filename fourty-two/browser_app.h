/*
 * fourty-two/browser_app.h — Top-level NanoGUI tabbed browser window with
 * address bar, history buttons, TabWidget, and collapsible JS DevTools drawer.
 */
#pragma once

#include "browser_tab.h"
#include "net.h"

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
    explicit BrowserApp(const std::string &initial_url = "about:home");
    ~BrowserApp() override;

    int open_tab(const std::string &url, bool activate = true);
    void close_tab(int tab_id);
    BrowserTab *active_tab() const;

    void set_screenshot_path(const std::string &path);

    bool keyboard_event(int key, int scancode, int action, int modifiers) override;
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
    nanogui::Label     *m_status_lbl = nullptr;
    nanogui::Label     *m_zoom_lbl = nullptr;

    std::unordered_map<int, std::unique_ptr<BrowserTab>> m_tab_map;

    // CLI --screenshot support
    std::string m_screenshot_path;
    bool        m_screenshot_done = false;
    double      m_screenshot_deadline = 0.0;
    double      m_screenshot_grace = -1.0;
};

} // namespace ft
