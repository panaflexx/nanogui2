/*
 * fourty-two/browser_app.cpp — Tabbed browser UI, shortcuts, and DevTools console.
 */
#include "browser_app.h"
#include "url.h"

#include <nanogui/icons.h>
#include <nanogui/layout.h>
#include <nanogui/nanogui.h>
#include <nanogui/opengl.h>
#include <nanogui/scrollpanel.h>
#include <nanogui/window.h>
#include <GLFW/glfw3.h>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "../ext/glfw/deps/stb_image_write.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace ft {

using namespace nanogui;

static std::string truncate_tab_title(const std::string &s) {
    if (s.empty()) return "New Tab";
    if (s.size() <= 26) return s;
    return s.substr(0, 24) + "...";
}

BrowserApp::BrowserApp(const std::string &initial_url, int init_w, int init_h, bool resizable)
    : Screen(Vector2i(init_w, init_h), "Fourty-Two", resizable), m_net(10) {
    MediaPlayer::global_init();
    inc_ref();
    set_theme_mode(ThemeMode::Light);

    auto *root_flex = new FlexLayout(FlexDirection::Column,
                                     JustifyContent::FlexStart,
                                     AlignItems::Stretch, 0, 0);
    m_root_window = new RootWindow(this, root_flex);
    auto *window = m_root_window;

    // ---- Top navigation toolbar ----
    Widget *toolbar = new Widget(window);
    toolbar->set_min_height(46);
    toolbar->set_height(46);
    toolbar->set_height_flex(SizeMode::Fixed);
    auto *tb_fl = new FlexLayout(FlexDirection::Row, JustifyContent::FlexStart,
                                 AlignItems::Center, 6, 6);
    toolbar->set_layout(tb_fl);

    auto make_icon_btn = [&](int icon, const std::string &tip) {
        auto *b = new Button(toolbar, "", icon);
        b->set_font_size(18);
        b->set_fixed_size(Vector2i(32, 32));
        b->set_tooltip(tip);
        return b;
    };

    m_back_btn = make_icon_btn(FA_ARROW_LEFT, "Back (Alt+Left)");
    m_back_btn->set_callback([this]() {
        if (auto *t = active_tab()) t->go_back();
    });

    m_fwd_btn = make_icon_btn(FA_ARROW_RIGHT, "Forward (Alt+Right)");
    m_fwd_btn->set_callback([this]() {
        if (auto *t = active_tab()) t->go_forward();
    });

    m_reload_btn = make_icon_btn(FA_SYNC_ALT, "Reload (Ctrl+R)");
    m_reload_btn->set_callback([this]() {
        if (auto *t = active_tab()) {
            if (t->loading()) t->stop();
            else t->reload();
        }
    });

    auto *home_btn = make_icon_btn(FA_HOME, "Home (about:home)");
    home_btn->set_callback([this]() {
        if (auto *t = active_tab()) t->navigate("about:home", true);
    });

    m_url_bar = new TextBox(toolbar, initial_url, "Enter URL or search...");
    m_url_bar->set_editable(true);
    m_url_bar->set_alignment(TextBox::Alignment::Left);
    m_url_bar->set_font_size(16);
    m_url_bar->set_min_height(32);
    m_url_bar->set_max_height(32);
    m_url_bar->set_height(32);
    tb_fl->set_flex_item(m_url_bar, FlexLayout::FlexItem(1.0f));
    m_url_bar->set_callback([this](const std::string &val) {
        if (auto *t = active_tab())
            t->navigate(val, true);
        return true;
    });

    auto *new_tab_btn = make_icon_btn(FA_PLUS, "New Tab (Ctrl+T)");
    new_tab_btn->set_callback([this]() {
        open_tab("about:home", true);
        if (m_url_bar) m_url_bar->request_focus();
    });

    m_devtools_btn = make_icon_btn(FA_TERMINAL, "DevTools Console (F12)");
    m_devtools_btn->set_callback([this]() { toggle_devtools(); });

    m_theme_btn = make_icon_btn(FA_MOON, "Toggle Light / Dark (Ctrl+Shift+T)");
    m_theme_btn->set_callback([this]() {
        apply_theme(m_dark ? ThemeMode::Light : ThemeMode::Dark);
    });

    // ---- Tab strip + page content ----
    m_tabs = new TabWidget(window);
    m_tabs->set_tabs_closeable(true);
    m_tabs->set_tabs_draggable(true);
    m_tabs->set_padding(0);
    m_tabs->set_height_flex(SizeMode::Expanding);
    root_flex->set_flex_item(m_tabs, FlexLayout::FlexItem(1.0f));
    m_tabs->set_callback([this](int) {
        sync_chrome();
        refresh_console_view();
        perform_layout();
        redraw();
    });
    m_tabs->set_close_callback([this](int id) {
        close_tab(id);
    });

    // ---- Collapsible DevTools Console Drawer ----
    m_devtools_pane = new Widget(window);
    m_devtools_pane->set_min_height(210);
    m_devtools_pane->set_max_height(210);
    m_devtools_pane->set_height(210);
    m_devtools_pane->set_height_flex(SizeMode::Fixed);
    m_devtools_pane->set_visible(false);
    auto *dt_fl = new FlexLayout(FlexDirection::Column, JustifyContent::FlexStart,
                                 AlignItems::Stretch, 6, 4);
    m_devtools_pane->set_layout(dt_fl);

    Widget *dt_hdr = new Widget(m_devtools_pane);
    dt_hdr->set_min_height(24);
    dt_hdr->set_max_height(24);
    dt_hdr->set_height(24);
    dt_hdr->set_layout(new FlexLayout(FlexDirection::Row, JustifyContent::SpaceBetween,
                                      AlignItems::Center, 0, 8));
    new Label(dt_hdr, "DevTools Console (QuickJS-NG)", "sans-bold", 14);
    auto *dt_btns = new Widget(dt_hdr);
    dt_btns->set_layout(new FlexLayout(FlexDirection::Row, JustifyContent::FlexEnd,
                                       AlignItems::Center, 0, 6));
    auto *net_btn = new Button(dt_btns, "Net Log");
    net_btn->set_font_size(13);
    net_btn->set_min_height(22);
    net_btn->set_height(22);
    net_btn->set_callback([this]() {
        if (auto *t = active_tab()) {
            for (const auto &n : t->net_log()) {
                char hdr[128];
                std::snprintf(hdr, sizeof(hdr), "[%s] %d (%.0fms, %zuB) ",
                              n.kind.c_str(), n.status, n.ms, n.bytes);
                append_console_line(ConsoleEntry{ n.ok ? ConsoleLevel::Info : ConsoleLevel::Error,
                                                  std::string(hdr) + n.url });
            }
            redraw();
        }
    });
    auto *copy_btn = new Button(dt_btns, "Copy");
    copy_btn->set_font_size(13);
    copy_btn->set_min_height(22);
    copy_btn->set_height(22);
    copy_btn->set_tooltip("Copy all console output to clipboard");
    copy_btn->set_callback([this]() {
        glfwSetClipboardString(glfw_window(), m_console_text.c_str());
        if (m_status_lbl) {
            m_status_lbl->set_caption(m_console_text.empty()
                ? "Console is empty"
                : "Copied console output to clipboard");
        }
        redraw();
    });
    auto *clear_btn = new Button(dt_btns, "Clear");
    clear_btn->set_font_size(13);
    clear_btn->set_min_height(22);
    clear_btn->set_height(22);
    clear_btn->set_callback([this]() {
        if (auto *t = active_tab()) t->clear_console();
        if (m_console_out) m_console_out->clear();
        m_console_text.clear();
        redraw();
    });

    auto *con_scroll = new ScrollPanel(m_devtools_pane, ScrollPanel::ScrollTypes::Vertical);
    dt_fl->set_flex_item(con_scroll, FlexLayout::FlexItem(1.0f));
    m_console_out = new TextArea(con_scroll);
    m_console_out->set_font("mono");
    m_console_out->set_font_size(14);
    m_console_out->set_padding(6);
    m_console_out->set_selectable(true);

    m_console_in = new TextBox(m_devtools_pane, "", "Run JS in current tab (e.g. document.title)...");
    m_console_in->set_editable(true);
    m_console_in->set_alignment(TextBox::Alignment::Left);
    m_console_in->set_font_size(14);
    m_console_in->set_min_height(28);
    m_console_in->set_max_height(28);
    m_console_in->set_height(28);
    m_console_in->set_callback([this](const std::string &code) {
        if (auto *t = active_tab()) {
            t->eval_console(code);
            m_console_in->set_value("");
        }
        return true;
    });

    // ---- Status bar ----
    Widget *status_bar = new Widget(window);
    status_bar->set_min_height(24);
    status_bar->set_max_height(24);
    status_bar->set_height(24);
    status_bar->set_height_flex(SizeMode::Fixed);
    auto *sb_fl = new FlexLayout(FlexDirection::Row, JustifyContent::SpaceBetween,
                                 AlignItems::Center, 4, 10);
    sb_fl->set_padding(8, 0, 8, 0);
    status_bar->set_layout(sb_fl);

    m_status_lbl = new Label(status_bar, "Ready", "sans", 13);
    sb_fl->set_flex_item(m_status_lbl, FlexLayout::FlexItem(1.0f));
    m_zoom_lbl = new Label(status_bar, "100%", "sans", 13);

    open_tab(initial_url.empty() ? "about:home" : initial_url, true);
    perform_layout();
}

BrowserApp::~BrowserApp() {
    m_tab_map.clear();
#ifdef FT_HAVE_FFMPEG
    m_video_renderer.shutdown();
#endif
    MediaPlayer::global_shutdown();
}

int BrowserApp::open_tab(const std::string &url, bool activate) {
    auto tab = std::make_unique<BrowserTab>(m_tabs, &m_net, nvg_context(), m_dark);
#ifdef FT_HAVE_FFMPEG
    tab->set_video_renderer(&m_video_renderer);
#endif
    int id = m_tabs->append_tab("Loading...", tab->root_widget());
    BrowserTab *raw = tab.get();
    raw->set_foreground(activate);

    raw->on_state_changed = [this, id, raw]() {
        if (m_tabs) {
            try { m_tabs->set_tab_caption(id, truncate_tab_title(raw->title())); }
            catch (...) {}
        }
        if (active_tab() == raw) sync_chrome();
        redraw();
    };
    raw->on_hover_changed = [this, raw](const std::string &hover) {
        if (active_tab() != raw || !m_status_lbl) return;
        m_status_lbl->set_caption(hover.empty() ? raw->status_text() : hover);
        redraw();
    };
    raw->on_open_new_tab = [this](const std::string &u) {
        open_tab(u, true);
    };
    raw->on_context_menu = [this](const ContextHit &hit) {
        show_context_menu(hit);
    };
    raw->on_console_added = [this, raw](const ConsoleEntry &e) {
#ifdef FT_DEBUG_EVENTS
        if (true) {
#else
        if (!m_screenshot_path.empty() || !m_perf_prompt.empty()) {
#endif
            const char *lvl = e.level == ConsoleLevel::Error ? "ERR"
                            : e.level == ConsoleLevel::Warn  ? "WARN" : "LOG";
            fprintf(stderr, "[console:%s] %s\n", lvl, e.text.c_str());
        }
        if (active_tab() == raw) append_console_line(e);
    };
    raw->on_request_layout = [this]() {
        perform_layout();
        redraw();
    };

    m_tab_map[id] = std::move(tab);
    if (activate) m_tabs->set_selected_id(id);
    perform_layout();
    raw->navigate(url, true);
    sync_chrome();
    redraw();
    return id;
}

void BrowserApp::close_tab(int tab_id) {
    auto it = m_tab_map.find(tab_id);
    if (it == m_tab_map.end()) return;
    m_tab_map.erase(it);
    if (m_tab_map.empty()) {
        open_tab("about:home", true);
    } else {
        sync_chrome();
        refresh_console_view();
    }
    perform_layout();
    redraw();
}

BrowserTab *BrowserApp::active_tab() const {
    if (!m_tabs || m_tabs->tab_count() == 0) return nullptr;
    int id = m_tabs->selected_id();
    auto it = m_tab_map.find(id);
    return it == m_tab_map.end() ? nullptr : it->second.get();
}

void BrowserApp::sync_chrome() {
    BrowserTab *t = active_tab();
    if (!t) return;
    if (m_url_bar && !m_url_bar->focused())
        m_url_bar->set_value(t->url());
    if (m_back_btn) m_back_btn->set_enabled(t->can_back());
    if (m_fwd_btn)  m_fwd_btn->set_enabled(t->can_forward());
    if (m_reload_btn) m_reload_btn->set_icon(t->loading() ? FA_TIMES : FA_SYNC_ALT);
    if (m_status_lbl) m_status_lbl->set_caption(t->status_text());
    if (m_zoom_lbl) {
        char zb[32];
        std::snprintf(zb, sizeof(zb), "%d%%", (int)std::lround(t->zoom() * 100.0));
        m_zoom_lbl->set_caption(zb);
    }
    std::string win_title = t->title().empty() ? "Fourty-Two" : (t->title() + " — Fourty-Two");
    glfwSetWindowTitle(glfw_window(), win_title.c_str());
}

void BrowserApp::append_console_line(const ConsoleEntry &e) {
    if (!m_console_out) return;
    Color col(220, 225, 235, 255);
    if (!m_dark) col = Color(25, 30, 40, 255);
    if (e.level == ConsoleLevel::Warn)  col = Color(217, 119, 6, 255);
    if (e.level == ConsoleLevel::Error) col = Color(220, 38, 38, 255);
    if (e.level == ConsoleLevel::Info)  col = Color(37, 99, 235, 255);
    m_console_out->set_foreground_color(col);
    m_console_out->append_line(e.text);
    m_console_text += e.text;
    m_console_text.push_back('\n');
}

void BrowserApp::refresh_console_view() {
    if (!m_console_out) return;
    m_console_out->clear();
    m_console_text.clear();
    if (auto *t = active_tab()) {
        for (const auto &e : t->console_entries())
            append_console_line(e);
    }
}

void BrowserApp::apply_theme(ThemeMode mode) {
    m_dark = (mode == ThemeMode::Dark);
    set_theme_mode(mode);
    if (m_theme_btn) m_theme_btn->set_icon(m_dark ? FA_SUN : FA_MOON);
    for (auto &kv : m_tab_map)
        kv.second->set_dark_mode(m_dark);
    refresh_console_view();
    perform_layout();
    redraw();
}

void BrowserApp::toggle_devtools() {
    m_devtools_open = !m_devtools_open;
    if (m_devtools_pane) m_devtools_pane->set_visible(m_devtools_open);
    if (m_devtools_open) refresh_console_view();
    perform_layout();
    redraw();
}

static std::string infer_image_ext(const std::string &url) {
    if (url.rfind("data:image/", 0) == 0) {
        size_t s = 11;
        size_t e = url.find_first_of(";,", s);
        std::string sub = (e == std::string::npos) ? "" : url.substr(s, e - s);
        if (sub == "jpeg") return "jpg";
        if (sub == "svg+xml") return "svg";
        if (!sub.empty()) return sub;
    }
    Url u;
    std::string path = parse_url(url, u) ? u.path : url;
    size_t slash = path.rfind('/');
    std::string base = (slash == std::string::npos) ? path : path.substr(slash + 1);
    size_t dot = base.rfind('.');
    if (dot != std::string::npos && dot + 1 < base.size()) {
        std::string ext = base.substr(dot + 1);
        for (char &c : ext) c = (char)std::tolower((unsigned char)c);
        if (ext == "png" || ext == "jpg" || ext == "jpeg" || ext == "gif" ||
            ext == "webp" || ext == "svg" || ext == "bmp" || ext == "avif")
            return ext;
    }
    return "png";
}

void BrowserApp::save_image_dialog(const std::string &img_url) {
    BrowserTab *tab = active_tab();
    if (!tab || img_url.empty()) return;
    std::string ext = infer_image_ext(img_url);
    auto paths = file_dialog({ { ext, "Image (*." + ext + ")" } }, true, false, "");
    if (paths.empty() || paths[0].empty()) return;
    std::string dest = paths[0];
    // Append inferred extension if user omitted one
    size_t slash = dest.rfind('/');
    std::string fname = (slash == std::string::npos) ? dest : dest.substr(slash + 1);
    if (fname.find('.') == std::string::npos)
        dest += "." + ext;
    tab->save_image_to_file(img_url, dest);
}

void BrowserApp::show_context_menu(const ContextHit &hit) {
    if (!m_root_window) return;
    if (!m_ctx_menu)
        m_ctx_menu = new PopupMenu(this, m_root_window, nullptr, false);
    while (m_ctx_menu->child_count() > 0)
        m_ctx_menu->remove_child_at(m_ctx_menu->child_count() - 1);

    auto hide_menu = [this]() {
        if (m_ctx_menu) m_ctx_menu->set_visible(false);
    };

    if (!hit.image_url.empty()) {
        auto *save_img = new MenuItem(m_ctx_menu, "Save Image As\u2026");
        std::string img_url = hit.image_url;
        save_img->set_callback([this, hide_menu, img_url]() {
            hide_menu();
            save_image_dialog(img_url);
        });

        auto *open_img = new MenuItem(m_ctx_menu, "Open Image in New Tab");
        open_img->set_callback([this, hide_menu, img_url]() {
            hide_menu();
            open_tab(img_url, true);
        });

        auto *copy_img = new MenuItem(m_ctx_menu, "Copy Image Address");
        copy_img->set_callback([this, hide_menu, img_url]() {
            hide_menu();
            glfwSetClipboardString(glfw_window(), img_url.c_str());
        });

        new Separator(m_ctx_menu);
    }

    if (!hit.link_url.empty()) {
        std::string link_url = hit.link_url;
        auto *open_link = new MenuItem(m_ctx_menu, "Open Link in New Tab");
        open_link->set_callback([this, hide_menu, link_url]() {
            hide_menu();
            open_tab(link_url, true);
        });

        auto *copy_link = new MenuItem(m_ctx_menu, "Copy Link Address");
        copy_link->set_callback([this, hide_menu, link_url]() {
            hide_menu();
            glfwSetClipboardString(glfw_window(), link_url.c_str());
        });

        new Separator(m_ctx_menu);
    }

    BrowserTab *tab = active_tab();
    auto *back_item = new MenuItem(m_ctx_menu, "Back");
    back_item->set_enabled(tab && tab->can_back());
    back_item->set_callback([this, hide_menu]() {
        hide_menu();
        if (auto *t = active_tab()) t->go_back();
    });

    auto *fwd_item = new MenuItem(m_ctx_menu, "Forward");
    fwd_item->set_enabled(tab && tab->can_forward());
    fwd_item->set_callback([this, hide_menu]() {
        hide_menu();
        if (auto *t = active_tab()) t->go_forward();
    });

    auto *reload_item = new MenuItem(m_ctx_menu, "Reload");
    reload_item->set_callback([this, hide_menu]() {
        hide_menu();
        if (auto *t = active_tab()) t->reload();
    });

    new Separator(m_ctx_menu);

    auto *dt_item = new MenuItem(m_ctx_menu, m_devtools_open ? "Close DevTools" : "DevTools Console");
    dt_item->set_callback([this, hide_menu]() {
        hide_menu();
        toggle_devtools();
    });

    NVGcontext *ctx = nvg_context();
    Vector2i pref = m_ctx_menu->preferred_size(ctx);
    m_ctx_menu->set_size(pref);
    m_ctx_menu->perform_layout(ctx);

    Vector2i pos = hit.screen_pos;
    pos.x() = std::clamp(pos.x(), 0, std::max(0, width() - pref.x()));
    if (pos.y() + pref.y() > height())
        pos.y() = std::max(0, pos.y() - pref.y());
    m_ctx_menu->set_position(pos);
    m_ctx_menu->set_visible(true);
    set_popup_visible(m_ctx_menu);

    for (int i = 0; i < m_ctx_menu->child_count(); ++i) {
        if (auto *mi = m_ctx_menu->item(i)) {
            if (mi->visible() && mi->enabled()) {
                m_ctx_menu->set_highlighted_index(i);
                break;
            }
        }
    }
    m_ctx_menu->request_focus();
    redraw();
}

bool BrowserApp::keyboard_event(int key, int scancode, int action, int mods) {
    if (action == GLFW_PRESS) {
        if (key == GLFW_KEY_F12) {
            toggle_devtools();
            return true;
        }
        if ((mods & SYSTEM_COMMAND_MOD) && key == GLFW_KEY_L) {
            if (m_url_bar) m_url_bar->request_focus();
            return true;
        }
        if ((mods & SYSTEM_COMMAND_MOD) && (mods & GLFW_MOD_SHIFT) && key == GLFW_KEY_T) {
            apply_theme(m_dark ? ThemeMode::Light : ThemeMode::Dark);
            return true;
        }
        if ((mods & SYSTEM_COMMAND_MOD) && !(mods & GLFW_MOD_SHIFT) && key == GLFW_KEY_T) {
            open_tab("about:home", true);
            if (m_url_bar) m_url_bar->request_focus();
            return true;
        }
        if ((mods & SYSTEM_COMMAND_MOD) && key == GLFW_KEY_W) {
            if (m_tabs && m_tabs->tab_count() > 0) {
                int id = m_tabs->selected_id();
                if (id >= 0) m_tabs->remove_tab(id);
            }
            return true;
        }
        if ((mods & GLFW_MOD_CONTROL) && key == GLFW_KEY_TAB) {
            if (m_tabs && m_tabs->tab_count() > 1) {
                int n = m_tabs->tab_count();
                int dir = (mods & GLFW_MOD_SHIFT) ? -1 : 1;
                int next = ((m_tabs->selected_index() + dir) % n + n) % n;
                m_tabs->set_selected_index(next);
                sync_chrome();
                refresh_console_view();
                perform_layout();
                redraw();
            }
            return true;
        }
        if ((mods & SYSTEM_COMMAND_MOD) && key == GLFW_KEY_R) {
            if (auto *t = active_tab()) t->reload();
            return true;
        }
        if ((mods & GLFW_MOD_ALT) && key == GLFW_KEY_LEFT) {
            if (auto *t = active_tab()) t->go_back();
            return true;
        }
        if ((mods & GLFW_MOD_ALT) && key == GLFW_KEY_RIGHT) {
            if (auto *t = active_tab()) t->go_forward();
            return true;
        }
        if (mods & SYSTEM_COMMAND_MOD) {
            if (key == GLFW_KEY_EQUAL || key == GLFW_KEY_KP_ADD) {
                if (auto *t = active_tab()) { t->zoom_by(1.15); sync_chrome(); redraw(); }
                return true;
            }
            if (key == GLFW_KEY_MINUS || key == GLFW_KEY_KP_SUBTRACT) {
                if (auto *t = active_tab()) { t->zoom_by(1.0 / 1.15); sync_chrome(); redraw(); }
                return true;
            }
            if (key == GLFW_KEY_0 || key == GLFW_KEY_KP_0) {
                if (auto *t = active_tab()) { t->reset_zoom(); sync_chrome(); redraw(); }
                return true;
            }
        }
    }
    if (Screen::keyboard_event(key, scancode, action, mods))
        return true;

    // Forward navigation/dismiss keys (Escape, Arrow keys, Enter, Space) to page JS
    // when no native input/popup consumed them (e.g. closing an open floating menu).
    if (action == GLFW_PRESS && (!m_url_bar || !m_url_bar->focused()) &&
        (!m_console_in || !m_console_in->focused())) {
        if (BrowserTab *t = active_tab()) {
            std::string js_key;
            if (key == GLFW_KEY_ESCAPE) js_key = "Escape";
            else if (t->has_floating_overlays()) {
                if (key == GLFW_KEY_DOWN) js_key = "ArrowDown";
                else if (key == GLFW_KEY_UP) js_key = "ArrowUp";
                else if (key == GLFW_KEY_ENTER || key == GLFW_KEY_KP_ENTER) js_key = "Enter";
                else if (key == GLFW_KEY_SPACE) js_key = " ";
                else if (key == GLFW_KEY_TAB) js_key = "Tab";
            }
            if (!js_key.empty()) {
                bool shift = (mods & GLFW_MOD_SHIFT) != 0;
                bool ctrl  = (mods & GLFW_MOD_CONTROL) != 0;
                bool meta  = (mods & GLFW_MOD_SUPER) != 0;
                bool alt   = (mods & GLFW_MOD_ALT) != 0;
                t->dispatch_key_event("keydown", js_key, shift, ctrl, meta, alt);
                return true;
            }
        }
    }
    return false;
}

void BrowserApp::set_screenshot_path(const std::string &path) {
    m_screenshot_path = path;
    m_screenshot_done = false;
    m_screenshot_deadline = glfwGetTime() + 15.0;
    m_screenshot_grace = -1.0;
}

void BrowserApp::set_perf_prompt(const std::string &prompt) {
    m_perf_prompt = prompt;
    m_perf_submitted = false;
    m_perf_done = false;
    m_perf_deadline = glfwGetTime() + 240.0;
    m_perf_ready_at = -1.0;
    m_perf_finish_grace = -1.0;
    m_perf_last_frame = 0.0;
    m_perf_last_log = 0.0;
}

void BrowserApp::step_perf_benchmark() {
    if (m_perf_prompt.empty() || m_perf_done) return;
    BrowserTab *t = active_tab();
    if (!t) return;
    double now = glfwGetTime();

    if (!m_perf_submitted) {
        if (!t->has_selector("[contenteditable='true']") || t->has_pending_work()) {
            m_perf_ready_at = -1.0;
            redraw();
            return;
        }
        if (m_perf_ready_at < 0.0) m_perf_ready_at = now + 0.8;
        if (now < m_perf_ready_at) {
            redraw();
            return;
        }
        t->perf() = PerfCounters{};
        t->set_perf_enabled(true);
        m_perf_submitted = true;
        m_perf_start_time = now;
        m_perf_last_frame = now;
        m_perf_last_log = now;
        m_perf_deadline = now + 240.0;
        fprintf(stderr, "[PERF] Submitting prompt: %s\n", m_perf_prompt.c_str());
        t->submit_chat_prompt(m_perf_prompt);
        redraw();
        return;
    }

    double gap_ms = (now - m_perf_last_frame) * 1000.0;
    m_perf_last_frame = now;
    if (gap_ms > t->perf().max_frame_gap_ms)
        t->perf().max_frame_gap_ms = gap_ms;
    if (gap_ms > 50.0)  ++t->perf().gaps_over_50;
    if (gap_ms > 100.0) ++t->perf().gaps_over_100;
    if (gap_ms > 200.0) ++t->perf().gaps_over_200;
    if (gap_ms > 100.0)
        fprintf(stderr, "[PERF] UI STALL gap=%.1fms (t=%.2fs, dom=%zu, renders=%d, chunks=%d)\n",
                gap_ms, now - m_perf_start_time, t->perf().peak_dom_nodes,
                t->perf().renders, t->perf().chunks);

    if (now - m_perf_last_log >= 15.0) {
        m_perf_last_log = now;
        const auto &p = t->perf();
        fprintf(stderr, "[PERF t=%.0fs] renders=%d (max_pv=%.1fms max_lay=%.1fms) chunks=%d (max=%.1fms) dom=%zu widgets=%zu max_gap=%.1fms (>100:%d >200:%d)\n",
                now - m_perf_start_time, p.renders, p.page_render_max_ms, p.layout_max_ms,
                p.chunks, p.js_chunk_max_ms, p.peak_dom_nodes, p.peak_widgets,
                p.max_frame_gap_ms, p.gaps_over_100, p.gaps_over_200);
    }

    bool timed_out = now >= m_perf_deadline;
    bool finished_stream = t->perf().completions_finished > 0 && !t->has_pending_work();
    if (finished_stream) {
        if (m_perf_finish_grace < 0.0) m_perf_finish_grace = now + 0.6;
    } else {
        m_perf_finish_grace = -1.0;
    }
    if ((m_perf_finish_grace > 0.0 && now >= m_perf_finish_grace) || timed_out) {
        m_perf_done = true;
        const auto &p = t->perf();
        const auto &s = t->stylesheet();
        JsPerfStats jp = t->js_perf_stats();
        double wall_s = now - m_perf_start_time;
        printf("\n========== PERFORMANCE SUMMARY (wall=%.2fs, timed_out=%d) ==========\n",
               wall_s, timed_out ? 1 : 0);
        printf("  Max UI frame gap (freeze): %.1f ms (gaps >50ms: %d, >100ms: %d, >200ms: %d)\n",
               p.max_frame_gap_ms, p.gaps_over_50, p.gaps_over_100, p.gaps_over_200);
        printf("  Renders:    %4d | CSS parse: total=%.1fms max=%.1fms | PageView::render: total=%.1fms max=%.1fms (clear=%.1fms style=%.1fms svg=%.1fms) | Layout: total=%.1fms max=%.1fms\n",
               p.renders, p.css_parse_ms, p.css_parse_max_ms,
               p.page_render_ms, p.page_render_max_ms,
               p.render_clear_ms, p.render_style_ms, p.render_svg_ms,
               p.layout_ms, p.layout_max_ms);
        printf("  Style cache: calls=%d hits=%d (%.1f%% hit rate) | sheet flags: mask=%d(uncls=%d) float=%d order=%d\n",
               p.total_style_calls, p.total_style_cache_hits,
               (p.total_style_calls + p.total_style_cache_hits) > 0
                   ? 100.0 * p.total_style_cache_hits / (p.total_style_calls + p.total_style_cache_hits)
                   : 0.0,
               s.has_mask_image_rules ? 1 : 0, s.has_unclassed_mask_rules ? 1 : 0,
               s.has_float_rules ? 1 : 0, s.has_contents_or_order_rules ? 1 : 0);
        printf("  JS chunks:  %4d | total=%.1fms max=%.1fms\n", p.chunks, p.js_chunk_ms, p.js_chunk_max_ms);
        printf("  JS ticks:   %4d | total=%.1fms max=%.1fms (task_max=%.1fms timer_max=%.1fms raf_max=%.1fms)\n",
               p.ticks, p.js_tick_ms, p.js_tick_max_ms,
               jp.task_max_ms, jp.timer_max_ms, jp.raf_max_ms);
        printf("  JS DOM ops: innerHTML=%d (total=%.1fms max=%.1fms) | querySel=%d (total=%.1fms max=%.1fms) | wrappers=%zu\n",
               jp.inner_html_calls, jp.inner_html_ms, jp.inner_html_max_ms,
               jp.qs_calls, jp.qs_ms, jp.qs_max_ms, jp.node_wrappers);
        printf("  Draws:      %4d | total=%.1fms max=%.1fms\n", p.draws, p.draw_ms, p.draw_max_ms);
        printf("  Peak DOM nodes: %zu | Peak NanoGUI widgets: %zu | completions=%d\n",
               p.peak_dom_nodes, p.peak_widgets, p.completions_finished);
        printf("  Stylesheet index: rules=%zu universal=%zu by_class=%zu by_tag=%zu by_attr=%zu by_id=%zu\n",
               s.rules.size(), s.universal_rules.size(),
               s.by_class.size(), s.by_tag.size(), s.by_attr.size(), s.by_id.size());
        printf("===================================================================\n");
        fflush(stdout);
        nanogui::async([]() { nanogui::leave(); glfwPostEmptyEvent(); });
        glfwPostEmptyEvent();
    } else {
        redraw();
    }
}

bool BrowserApp::save_screenshot(const std::string &path) {
    for (int k = 0; k < 2; ++k) perform_layout();
    // Draw twice so both front and back buffers hold the finalized frame before glReadPixels(GL_BACK)
    draw_all();
    draw_all();
    int W = framebuffer_size().x(), H = framebuffer_size().y();
    std::vector<unsigned char> buf((size_t)W * (size_t)H * 4);
    glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, buf.data());
    stbi_flip_vertically_on_write(1);
    bool ok = stbi_write_png(path.c_str(), W, H, 4, buf.data(), W * 4) != 0;
    printf("viewport logical=%dx%d fb=%dx%d\n", size().x(), size().y(), W, H);
    return ok;
}

void BrowserApp::maybe_finish_screenshot() {
    if (m_screenshot_path.empty() || m_screenshot_done) return;
    double now = glfwGetTime();
    BrowserTab *t = active_tab();
    bool pending = t && t->has_pending_work();
    bool timed_out = now >= m_screenshot_deadline;
    if (!pending || timed_out) {
        if (!pending) {
            if (m_screenshot_grace < 0.0) m_screenshot_grace = now + 0.4;
            if (now < m_screenshot_grace && !timed_out) {
                redraw();
                return;
            }
            if (!m_screenshot_click.empty() && !m_screenshot_clicked && !timed_out && t) {
                m_screenshot_clicked = true;
                t->click_selector(m_screenshot_click);
                m_screenshot_grace = now + 0.6;
                redraw();
                return;
            }
        }
        m_screenshot_done = true;
        std::string out_path = m_screenshot_path;
        nanogui::async([this, out_path]() {
            bool ok = save_screenshot(out_path);
            printf("screenshot %s %s\n", ok ? "saved" : "FAILED", out_path.c_str());
            nanogui::leave();
            glfwPostEmptyEvent();
        });
        glfwPostEmptyEvent();
    } else {
        redraw();
    }
}

void BrowserApp::draw_contents() {
    Screen::draw_contents();
#ifdef FT_HAVE_FFMPEG
    bool any_uploaded = false;
    bool any_playing = false;
    for (auto &kv : m_tab_map) {
        if (kv.second->upload_video_frames(m_video_renderer))
            any_uploaded = true;
        if (kv.second->has_active_video())
            any_playing = true;
    }
    if (any_uploaded || any_playing)
        redraw();
#endif
}

void BrowserApp::draw(NVGcontext *ctx) {
    BrowserTab *t = active_tab();
    for (auto &kv : m_tab_map) {
        kv.second->set_foreground(kv.second.get() == t);
        if (!kv.second->consume_async_tick_flag())
            kv.second->tick();
    }
    double t0 = (t && t->perf().enabled) ? glfwGetTime() : 0.0;
    Screen::draw(ctx);
    if (t && t->perf().enabled) {
        double ms = (glfwGetTime() - t0) * 1000.0;
        ++t->perf().draws;
        t->perf().draw_ms += ms;
        if (ms > t->perf().draw_max_ms) t->perf().draw_max_ms = ms;
    }
    maybe_finish_screenshot();
    step_perf_benchmark();
}

} // namespace ft
