/*
 * safewatch/main.cpp -- SafeWatch multi-room patient monitoring console.
 *
 * Split-pane layout:
 *   Left pane  : Monitored rooms grouped by unit + editable Room Info card
 *                (Patient Name, Unit, Room No., Status, Notes, quick controls).
 *   Right pane : Responsive multi-room video feed grid with placeholder camera
 *                feeds, HUD overlays, selection sync, and Spotlight focus mode.
 */
#include "feed_grid.h"
#include "room.h"
#include "server_api.h"
#include "sip_client.h"
#include "video_stream.h"

#include <nanogui/button.h>
#include <nanogui/icons.h>
#include <nanogui/label.h>
#include <nanogui/layout.h>
#include <nanogui/menu.h>
#include <nanogui/nanogui.h>
#include <nanogui/opengl.h>
#include <nanogui/screen.h>
#include <nanogui/scrollpanel.h>
#include <nanogui/split.h>
#include <nanogui/textbox.h>
#include <nanogui/texteditor.h>
#include <nanogui/theme.h>
#include <nanogui/toolbar.h>
#include <nanogui/treelistview.h>
#include <nanogui/window.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

using namespace nanogui;
using namespace safewatch;

namespace {

std::string to_lower_copy(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s)
        out.push_back(static_cast<char>(std::tolower(c)));
    return out;
}

/// Simple themed card container with subtle rounded border + surface fill.
class CardPanel : public Widget {
public:
    explicit CardPanel(Widget *parent) : Widget(parent) { set_live(true); }

    void draw(NVGcontext *ctx) override {
        nvgSave(ctx);
        bool dark = !m_theme || m_theme->mode() == ThemeMode::Dark;
        Color fill = dark ? Color(36, 40, 48, 255) : Color(255, 255, 255, 240);
        Color border = m_theme ? m_theme->m_glass_border : Color(255, 255, 255, 36);
        nvgBeginPath(ctx);
        nvgRoundedRect(ctx, static_cast<float>(m_pos.x()), static_cast<float>(m_pos.y()),
                       static_cast<float>(m_size.x()), static_cast<float>(m_size.y()), 10.0f);
        nvgFillColor(ctx, fill);
        nvgFill(ctx);
        nvgStrokeWidth(ctx, 1.0f);
        nvgStrokeColor(ctx, border);
        nvgStroke(ctx);
        nvgRestore(ctx);
        Widget::draw(ctx);
    }
};

/// Compact themed bottom status bar.
class StatusBar : public Widget {
public:
    explicit StatusBar(Widget *parent) : Widget(parent) {
        set_live(true);
        set_fixed_size(Vector2i(0, 28));
    }

    void set_left(const std::string &s)  { m_left = s; }
    void set_right(const std::string &s) { m_right = s; }
    void set_alert_count(int n)          { m_alerts = n; }

    void draw(NVGcontext *ctx) override {
        nvgSave(ctx);
        float x = static_cast<float>(m_pos.x());
        float y = static_cast<float>(m_pos.y());
        float w = static_cast<float>(m_size.x());
        float h = static_cast<float>(m_size.y());

        Color bg = m_theme ? m_theme->m_menubar_fill : Color(26, 29, 36, 255);
        Color sep = m_theme ? m_theme->m_border_light : Color(255, 255, 255, 28);
        Color muted = m_theme ? m_theme->m_text_muted : Color(160, 165, 175, 255);

        nvgBeginPath(ctx);
        nvgRect(ctx, x, y, w, h);
        nvgFillColor(ctx, bg);
        nvgFill(ctx);

        nvgBeginPath(ctx);
        nvgMoveTo(ctx, x, y + 0.5f);
        nvgLineTo(ctx, x + w, y + 0.5f);
        nvgStrokeWidth(ctx, 1.0f);
        nvgStrokeColor(ctx, sep);
        nvgStroke(ctx);

        float cy = y + h * 0.5f;
        float lx = x + 12.0f;

        if (m_alerts > 0) {
            std::string ab = std::to_string(m_alerts) + (m_alerts == 1 ? " ALERT" : " ALERTS");
            nvgFontFace(ctx, "sans-bold");
            nvgFontSize(ctx, 11.5f);
            float aw = nvgTextBounds(ctx, 0, 0, ab.c_str(), nullptr, nullptr) + 14.0f;
            nvgBeginPath(ctx);
            nvgRoundedRect(ctx, lx, cy - 9.0f, aw, 18.0f, 9.0f);
            nvgFillColor(ctx, Color(255, 69, 58, 225));
            nvgFill(ctx);
            nvgTextAlign(ctx, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
            nvgFillColor(ctx, Color(255, 255, 255, 255));
            nvgText(ctx, lx + aw * 0.5f, cy, ab.c_str(), nullptr);
            lx += aw + 10.0f;
        }

        nvgFontFace(ctx, "sans");
        nvgFontSize(ctx, 12.0f);
        nvgTextAlign(ctx, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
        nvgFillColor(ctx, muted);
        nvgText(ctx, lx, cy, m_left.c_str(), nullptr);

        nvgTextAlign(ctx, NVG_ALIGN_RIGHT | NVG_ALIGN_MIDDLE);
        nvgText(ctx, x + w - 12.0f, cy, m_right.c_str(), nullptr);

        nvgRestore(ctx);
    }

private:
    std::string m_left;
    std::string m_right;
    int m_alerts = 0;
};

} // namespace

std::string trim_copy(const std::string &s) {
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b])))
        ++b;
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1])))
        --e;
    return s.substr(b, e - b);
}

bool load_rtsp_list_file(const std::string &path,
                         std::vector<std::pair<std::string, std::string>> &out_urls,
                         std::string &err_out) {
    std::ifstream ifs(path);
    if (!ifs.is_open()) {
        err_out = "Failed to open RTSP list file: " + path;
        return false;
    }
    out_urls.clear();
    std::string line;
    while (std::getline(ifs, line)) {
        std::string trimmed = trim_copy(line);
        if (trimmed.empty() || trimmed[0] == '#')
            continue;
        std::istringstream iss(trimmed);
        std::string main_url, sub_url;
        iss >> main_url;
        if (main_url.empty())
            continue;
        iss >> sub_url; // optional second whitespace-separated substream URL
        out_urls.emplace_back(std::move(main_url), std::move(sub_url));
    }
    if (out_urls.empty()) {
        err_out = "No RTSP URLs found in file: " + path;
        return false;
    }
    return true;
}

class SafeWatchApp : public Screen {
public:
    SafeWatchApp(ClientConfig config,
                 const std::string &override_url, const std::string &all_rooms_url,
                 const std::string &substream_url, int requested_rooms,
                 const std::vector<std::pair<std::string, std::string>> &test_rtsp_urls,
                 bool client_mode)
        : Screen(Vector2i(1380, 860), "SafeWatch — Patient Room Monitoring"),
          m_refresh_seconds(config.refresh_seconds),
          m_api(std::move(config)),
          m_client_mode(client_mode),
          m_test_rtsp_urls(test_rtsp_urls),
          m_override_url(override_url),
          m_all_rooms_url(all_rooms_url),
          m_substream_url(substream_url) {
        inc_ref();

        // Clinical monitoring consoles default to Dark mode to reduce eye strain
        set_theme_mode(ThemeMode::Dark);
        m_theme->m_split_divider_width = 2;

        auto *root_flex = new FlexLayout(FlexDirection::Column,
                                         JustifyContent::FlexStart,
                                         AlignItems::Stretch, 0, 0);
        RootWindow *window = new RootWindow(this, root_flex);

        build_toolbar(window);
        build_main_split(window, root_flex);

        m_status_bar = new StatusBar(window);
        root_flex->set_flex_item(m_status_bar, FlexLayout::FlexItem(0.0f, 0.0f, 28));

        if (m_client_mode) {
            populate_client_rooms(requested_rooms);
            m_break_btn->set_visible(false);
            m_logout_btn->set_visible(false);
        }

        rebuild_unit_filter_items();
        rebuild_room_views(m_rooms.empty() ? -1 : m_rooms.front().id);
        sync_theme_colors();
        perform_layout();
        build_session_windows();
        if (m_client_mode) {
            m_login_window->set_visible(false);
            m_break_window->set_visible(false);
        } else {
            show_login();
        }
    }

    ~SafeWatchApp() override {
        m_sip.stop();
        if (m_api.authenticated()) {
            try {
                sync_dirty_rooms();
                (void)m_api.logout();
            } catch (const std::exception &) {
            }
        }
        if (m_grid)
            m_grid->shutdown_streams();
    }

    void draw_contents() override {
        Screen::draw_contents();
        const auto now = std::chrono::steady_clock::now();
        RoomInfo *room = find_room(m_selected_id);
        if (room && room->talkback_active && !m_sip.active()) {
            room->talkback_active = false;
            sync_detail_actions(*room);
            m_grid->sync_audio();
        }
        const bool connecting = room && room->talkback_active;
        const bool talking = connecting && m_sip.ready();
        if (connecting) {
            const char *caption = talking ? "Talking..." : "Connecting...";
            if (m_talk_btn->caption() != caption)
                m_talk_btn->set_caption(caption);
        }
        if (talking) {
            const double seconds = std::chrono::duration<double>(now.time_since_epoch()).count();
            const float pulse = 0.5f + 0.5f * static_cast<float>(std::sin(seconds * 4.5));
            m_talk_btn->set_background_color(
                Color(35, 200, 95, 130 + static_cast<int>(100 * pulse)));
            m_talk_btn->set_text_color(Color(255, 255, 255, 255));
        } else {
            m_talk_btn->set_background_color(Color(0, 0));
            m_talk_btn->set_text_color(Color(0, 0));
        }
        if (m_api.authenticated() && now >= m_next_sync)
            sync_dirty_rooms();
        if (m_sync_indicator && m_sync_indicator->visible() && now >= m_sync_hide_at) {
            m_sync_indicator->set_visible(false);
            unregister_animation(this);
            perform_layout();
            redraw();
        }
        if (m_api.authenticated() && !m_on_break && now >= m_next_refresh) {
            m_next_refresh = now + std::chrono::seconds(m_refresh_seconds);
            refresh_assignments();
        }
        if (m_grid && m_nvg_context) {
            m_grid->upload_video_frames(m_nvg_context);
            int streaming = 0, hw = 0, zc = 0, configured = 0;
            m_grid->live_stream_summary(streaming, hw, zc, configured);
            if (streaming != m_last_streaming || hw != m_last_hw ||
                zc != m_last_zc || configured != m_last_configured) {
                m_last_streaming = streaming;
                m_last_hw = hw;
                m_last_zc = zc;
                m_last_configured = configured;
                update_status_summary(m_last_shown_count);
            }
        }
    }

    bool keyboard_event(int key, int scancode, int action, int modifiers) override {
        if (action == GLFW_PRESS) {
            bool cmd = (modifiers & SYSTEM_COMMAND_MOD) != 0;
            if (cmd && key == GLFW_KEY_T) {
                toggle_theme();
                return true;
            }
            if (cmd && key == GLFW_KEY_N) {
                add_new_room();
                return true;
            }
            if (key == GLFW_KEY_ESCAPE && m_grid && m_grid->grid_mode() == GridMode::Spotlight) {
                set_grid_mode(m_restore_grid_mode);
                return true;
            }
        }
        return Screen::keyboard_event(key, scancode, action, modifiers);
    }

private:
    void build_toolbar(Widget *window) {
        Toolbar *tb = new Toolbar(window, 50);
        tb->set_icon_size(18);
        tb->set_gap(12);
        tb->set_padding(12, 0);

        // Room management cluster
        ToolbarGroup *room_grp = tb->add_group();
        m_add_room_btn = room_grp->add_button(FA_PLUS, "Add monitored room (Ctrl+N)");
        m_add_room_btn->set_callback([this]() { add_new_room(); });
        m_add_room_btn->set_visible(false);

        m_remove_btn = room_grp->add_button(FA_TRASH, "Remove selected room");
        m_remove_btn->set_callback([this]() { remove_selected_room(); });
        m_remove_btn->set_visible(false);

        //tb->add_separator();

        // Grid layout selector cluster
        ToolbarGroup *grid_grp = tb->add_group();
        m_btn_grid_spot = grid_grp->add_button(FA_SQUARE, "Spotlight view (1x1)");
        m_btn_grid_2x2  = grid_grp->add_button(FA_TH_LARGE, "2x2 feed grid");
        m_btn_grid_3x3  = grid_grp->add_button(FA_TH, "3x3 feed grid");
        m_btn_grid_auto = grid_grp->add_button(FA_EXPAND_ARROWS_ALT, "Auto-fit grid");
        grid_grp->set_exclusive(true);
        m_btn_grid_auto->set_pushed(true);

        m_btn_grid_spot->set_change_callback([this](bool on) { if (on) set_grid_mode(GridMode::Spotlight); });
        m_btn_grid_2x2->set_change_callback([this](bool on)  { if (on) set_grid_mode(GridMode::Grid2x2); });
        m_btn_grid_3x3->set_change_callback([this](bool on)  { if (on) set_grid_mode(GridMode::Grid3x3); });
        m_btn_grid_auto->set_change_callback([this](bool on) { if (on) set_grid_mode(GridMode::Auto); });

        tb->add_separator();

        // Audio / Alert controls
        ToolbarGroup *ops_grp = tb->add_group();
        m_mute_all_btn = ops_grp->add_button(FA_VOLUME_MUTE, "Mute all room feeds");
        m_mute_all_btn->set_callback([this]() { mute_all_rooms(); });

        m_theme_btn = ops_grp->add_button(FA_SUN, "Toggle Light / Dark theme (Ctrl+T)");
        m_theme_btn->set_callback([this]() { toggle_theme(); });

        m_break_btn = ops_grp->add_button(FA_COFFEE, "Take a break");
        m_break_btn->set_callback([this]() { take_break(); });
        m_logout_btn = ops_grp->add_button(FA_SIGN_OUT_ALT, "Log out");
        m_logout_btn->set_callback([this]() { logout(); });

        tb->add_separator();

        m_roster_filter = new Dropdown(tb, {"My Roster"}, {}, Dropdown::ComboBox, "My Roster");
        m_roster_filter->set_min_width(150);
        m_roster_filter->set_visible(false);
        m_roster_filter->set_selected_callback([this](int idx) {
            if (m_suppress_callbacks) return;
            if (idx == 0) {
                m_roster_view = 0;
                m_selected_roster_user.clear();
            } else if (idx == 1) {
                m_roster_view = 1;
                m_selected_roster_user.clear();
            } else if (idx >= 2 && idx - 2 < static_cast<int>(m_roster_usernames.size())) {
                m_roster_view = 2;
                m_selected_roster_user = m_roster_usernames[idx - 2];
            }
            refresh_assignments();
        });

        // Unit filter dropdown
        m_unit_filter = new Dropdown(tb, {"All Units"}, {}, Dropdown::ComboBox, "All Units");
        m_unit_filter->set_min_width(150);
        m_unit_filter->set_selected_index(0);
        m_unit_filter->set_selected_callback([this](int idx) {
            if (idx >= 0 && idx < static_cast<int>(m_unit_options.size())) {
                m_filter_unit = (idx == 0) ? "" : m_unit_options[idx];
                rebuild_room_views(m_selected_id);
            }
        });

        tb->add_flex_spacer();

        // Live search box
        m_search_box = new TextBox(tb, "", "Search patient, unit, room, notes...");
        m_search_box->set_editable(true);
        m_search_box->set_min_width(240);
        m_search_box->set_callback([this](const std::string &val) {
            m_filter_query = val;
            rebuild_room_views(m_selected_id);
            return true;
        });
    }

    void build_main_split(Widget *window, FlexLayout *root_flex) {
        Split *split = new Split(window, Split::Orientation::Horizontal);
        split->set_min_size(Vector2i(280, 200));
        split->set_max_size(Vector2i(560, 4096));
        split->set_keep_size_on_resize(true);
        split->set_fixed_first_size(350);
        root_flex->set_flex_item(split, FlexLayout::FlexItem(1.0f, 1.0f, 0));

        build_left_sidebar(split);
        build_right_feeds(split);
    }

    void build_left_sidebar(Widget *parent) {
        ScrollPanel *left_scroll = new ScrollPanel(parent, ScrollPanel::ScrollTypes::Vertical);
        left_scroll->set_min_width(290);

        Widget *left = new Widget(left_scroll);
        left->set_min_width(276);
        auto *left_flex = new FlexLayout(FlexDirection::Column,
                                         JustifyContent::FlexStart,
                                         AlignItems::Stretch, 10, 10);
        left->set_layout(left_flex);

        // ---- Header for room roster ----
        Widget *roster_hdr = new Widget(left);
        roster_hdr->set_layout(new FlexLayout(FlexDirection::Row,
                                              JustifyContent::SpaceBetween,
                                              AlignItems::Center, 2, 6));
        Label *roster_title = new Label(roster_hdr, "Monitored Rooms", "sans-bold", 15);
        m_heading_labels.push_back(roster_title);
        m_room_count_lbl = new Label(roster_hdr, "", "sans", 12);
        m_muted_labels.push_back(m_room_count_lbl);

        // ---- Room roster list grouped by Unit ----
        CardPanel *list_card = new CardPanel(left);
        auto *list_card_flex = new FlexLayout(FlexDirection::Column,
                                              JustifyContent::FlexStart,
                                              AlignItems::Stretch, 4, 0);
        list_card->set_layout(list_card_flex);
        list_card->set_min_height(180);
        left_flex->set_flex_item(list_card, FlexLayout::FlexItem(1.0f, 1.0f, 180));

        m_room_tree = new TreeListView(list_card);
        m_room_tree->set_selection_mode(TreeListView::SelectionMode::Single);
        m_room_tree->set_empty_text("No monitored rooms");
        m_room_tree->set_no_match_text("No matching rooms");
        m_room_tree->set_selection_callback([this](TreeItem *item) {
            if (m_suppress_callbacks || !item || item->is_section())
                return;
            select_room(static_cast<int>(item->id), true);
        });
        m_room_tree->set_activate_callback([this](TreeItem *item) {
            if (!item || item->is_section())
                return;
            int rid = static_cast<int>(item->id);
            select_room(rid, false);
            bool entering = (m_grid->grid_mode() != GridMode::Spotlight);
            set_grid_mode(entering ? GridMode::Spotlight : m_restore_grid_mode);
        });
        list_card_flex->set_flex_item(m_room_tree, FlexLayout::FlexItem(1.0f, 1.0f, 0));

        // ---- Selected Room Monitoring Information Card ----
        CardPanel *detail_card = new CardPanel(left);
        auto *detail_flex = new FlexLayout(FlexDirection::Column,
                                           JustifyContent::FlexStart,
                                           AlignItems::Stretch, 12, 8);
        detail_card->set_layout(detail_flex);
        detail_card->set_min_height(415);
        left_flex->set_flex_item(detail_card, FlexLayout::FlexItem(0.0f, 0.0f, 425));

        Widget *det_hdr = new Widget(detail_card);
        det_hdr->set_layout(new FlexLayout(FlexDirection::Row,
                                           JustifyContent::SpaceBetween,
                                           AlignItems::Center, 0, 6));
        m_detail_title = new Label(det_hdr, "Room Monitoring Info", "sans-bold", 15);
        m_heading_labels.push_back(m_detail_title);
        m_detail_status_lbl = new Label(det_hdr, "", "sans-bold", 12);

        auto add_field_row = [&](const std::string &caption, Widget *&field_out,
                                 Widget **row_out = nullptr) -> TextBox * {
            Widget *row = new Widget(detail_card);
            if (row_out) *row_out = row;
            auto *rf = new FlexLayout(FlexDirection::Row,
                                      JustifyContent::FlexStart,
                                      AlignItems::Center, 0, 8);
            row->set_layout(rf);
            Label *lbl = new Label(row, caption, "sans", 13);
            lbl->set_fixed_size(Vector2i(72, 0));
            m_secondary_labels.push_back(lbl);
            rf->set_flex_item(lbl, FlexLayout::FlexItem(0.0f, 0.0f, 72));

            TextBox *tb = new TextBox(row, "");
            tb->set_editable(true);
            tb->set_alignment(TextBox::Alignment::Left);
            rf->set_flex_item(tb, FlexLayout::FlexItem(1.0f, 1.0f, 0));
            field_out = tb;
            return tb;
        };

        Widget *tmp = nullptr;
        m_name_box = add_field_row("Name", tmp);
        m_name_box->set_placeholder("Patient name");
        m_name_box->set_callback([this](const std::string &val) {
            if (RoomInfo *r = find_room(m_selected_id)) {
                r->patient_name = val;
                on_room_edited(false);
            }
            return true;
        });

        m_unit_box = add_field_row("Unit", tmp);
        m_unit_box->set_placeholder("e.g. ICU-North");
        m_unit_box->set_callback([this](const std::string &val) {
            if (RoomInfo *r = find_room(m_selected_id)) {
                r->unit = val;
                rebuild_unit_filter_items();
                on_room_edited(true);
            }
            return true;
        });

        m_room_no_box = add_field_row("Room No.", tmp);
        m_room_no_box->set_placeholder("e.g. 402");
        m_room_no_box->set_callback([this](const std::string &val) {
            if (RoomInfo *r = find_room(m_selected_id)) {
                r->room_number = val;
                on_room_edited(true);
            }
            return true;
        });

        // Status dropdown row
        {
            Widget *row = new Widget(detail_card);
            auto *rf = new FlexLayout(FlexDirection::Row,
                                      JustifyContent::FlexStart,
                                      AlignItems::Center, 0, 8);
            row->set_layout(rf);
            Label *lbl = new Label(row, "Status", "sans", 13);
            lbl->set_fixed_size(Vector2i(72, 0));
            m_secondary_labels.push_back(lbl);
            rf->set_flex_item(lbl, FlexLayout::FlexItem(0.0f, 0.0f, 72));

            m_status_drop = new Dropdown(row, {"Monitoring", "Alert", "Paused", "Offline"},
                                         {}, Dropdown::ComboBox, "Monitoring");
            m_status_drop->set_selected_callback([this](int idx) {
                if (m_suppress_callbacks) return;
                if (RoomInfo *r = find_room(m_selected_id)) {
                    r->status = static_cast<RoomStatus>(std::clamp(idx, 0, 3));
                    on_room_edited(false);
                }
            });
            rf->set_flex_item(m_status_drop, FlexLayout::FlexItem(1.0f, 1.0f, 0));
        }

        m_stream_url_box = add_field_row("Main URL", tmp, &m_main_url_row);
        m_stream_url_box->set_placeholder("rtsp://host:554/camera (Spotlight / default)");
        m_stream_url_box->set_callback([this](const std::string &val) {
            if (RoomInfo *r = find_room(m_selected_id)) {
                r->stream_url = val;
                m_grid->sync_streams();
                on_room_edited(false);
            }
            return true;
        });

        m_substream_url_box = add_field_row("Sub URL", tmp, &m_substream_url_row);
        m_substream_url_box->set_placeholder("optional low-res grid stream");
        m_substream_url_box->set_callback([this](const std::string &val) {
            if (RoomInfo *r = find_room(m_selected_id)) {
                r->substream_url = val;
                m_grid->sync_streams();
                on_room_edited(false);
            }
            return true;
        });

        // Notes label + multi-line TextEditor
        Label *notes_lbl = new Label(detail_card, "Notes", "sans", 13);
        m_secondary_labels.push_back(notes_lbl);

        m_notes_editor = new TextEditor(detail_card, TextEditor::Mode::RichText);
        m_notes_editor->set_show_line_numbers(false);
        m_notes_editor->set_padding(8);
        m_notes_editor->set_min_height(92);
        Style note_st = m_notes_editor->default_style();
        note_st.fontSize = 14.0f;
        m_notes_editor->set_default_style(note_st);
        m_notes_editor->change_callback = [this]() {
            if (m_suppress_callbacks) return;
            if (RoomInfo *r = find_room(m_selected_id)) {
                r->notes = m_notes_editor->plain_text();
                mark_room_dirty();
                sync_selected_tree_row();
                redraw();
            }
        };
        detail_flex->set_flex_item(m_notes_editor, FlexLayout::FlexItem(1.0f, 1.0f, 92));

        Widget *sync_row = new Widget(detail_card);
        auto *sync_layout = new FlexLayout(FlexDirection::Row, JustifyContent::FlexEnd,
                                           AlignItems::Center, 0, 0);
        sync_row->set_layout(sync_layout);
        m_sync_indicator = new Label(sync_row, "✓ Synced", "sans-bold", 12);
        m_sync_indicator->set_color(Color(52, 199, 89, 255));
        m_sync_indicator->set_visible(false);
        detail_flex->set_flex_item(sync_row, FlexLayout::FlexItem(0.0f, 0.0f, 20));

        // Quick room controls row
        Widget *actions = new Widget(detail_card);
        auto *af = new FlexLayout(FlexDirection::Row,
                                  JustifyContent::SpaceBetween,
                                  AlignItems::Center, 0, 6);
        actions->set_layout(af);

        m_audio_btn = new Button(actions, "Audio", FA_VOLUME_MUTE);
        m_audio_btn->set_flags(Button::ToggleButton);
        m_audio_btn->set_font_size(13);
        m_audio_btn->set_change_callback([this](bool on) {
            if (m_suppress_callbacks) return;
            if (RoomInfo *r = find_room(m_selected_id)) {
                if (on) {
                    for (RoomInfo &other : m_rooms) {
                        if (other.id != r->id)
                            other.audio_muted = true;
                    }
                    r->audio_muted = false;
                } else {
                    r->audio_muted = true;
                }
                sync_detail_actions(*r);
                m_grid->sync_audio();
                redraw();
            }
        });
        af->set_flex_item(m_audio_btn, FlexLayout::FlexItem(1.0f, 1.0f, 0));

        m_talk_btn = new Button(actions, "Talk", FA_MICROPHONE);
        m_talk_btn->set_flags(Button::ToggleButton);
        m_talk_btn->set_font_size(13);
        m_talk_btn->set_change_callback([this](bool on) {
            if (m_suppress_callbacks) return;
            if (RoomInfo *r = find_room(m_selected_id)) {
                try {
                    if (on) {
                        if (!m_api.authenticated())
                            throw std::runtime_error("talk requires a server session");
                        m_sip.start(m_api.speaker_config(1));
                        for (RoomInfo &other : m_rooms) {
                            if (other.id != r->id) {
                                other.audio_muted = true;
                                other.talkback_active = false;
                            }
                        }
                        r->audio_muted = false;
                        r->talkback_active = true;
                    } else {
                        m_sip.stop();
                        r->talkback_active = false;
                    }
                } catch (const std::exception &error) {
                    r->talkback_active = false;
                    m_connection_status = std::string("SIP call failed: ") + error.what();
                    update_status_summary(m_last_shown_count);
                }
                sync_detail_actions(*r);
                m_grid->sync_audio();
                redraw();
            }
        });
        af->set_flex_item(m_talk_btn, FlexLayout::FlexItem(1.0f, 1.0f, 0));

        m_ack_btn = new Button(actions, "Ack Alert", FA_CHECK);
        m_ack_btn->set_font_size(13);
        m_ack_btn->set_callback([this]() {
            if (RoomInfo *r = find_room(m_selected_id)) {
                r->status = RoomStatus::Monitoring;
                on_room_edited(false);
            }
        });
        af->set_flex_item(m_ack_btn, FlexLayout::FlexItem(1.0f, 1.0f, 0));
    }

    void build_right_feeds(Widget *parent) {
        m_grid = new FeedGridWidget(parent);
        m_grid->set_min_width(420);
        m_grid->on_select_room = [this](int room_id) {
            select_room(room_id, false);
        };
        m_grid->on_toggle_spotlight = [this](int room_id, bool spotlight) {
            select_room(room_id, false);
            set_grid_mode(spotlight ? GridMode::Spotlight : m_restore_grid_mode);
        };
        m_grid->on_toggle_mute = [this](int room_id) {
            if (RoomInfo *r = find_room(room_id)) {
                bool unmuting = r->audio_muted;
                if (unmuting) {
                    for (RoomInfo &other : m_rooms) {
                        if (other.id != r->id)
                            other.audio_muted = true;
                    }
                    r->audio_muted = false;
                } else {
                    r->audio_muted = true;
                }
                if (m_selected_id != room_id)
                    select_room(room_id, false, false);
                else
                    sync_detail_actions(*r);
                m_grid->sync_audio();
                redraw();
            }
        };
    }

    void build_session_windows() {
        auto *login_layout = new FlexLayout(FlexDirection::Column, JustifyContent::Center,
                                            AlignItems::Center, 12, 8);
        m_login_window = new Window(this, "SafeWatch Sign In", false);
        m_login_window->set_layout(login_layout);
        m_login_window->set_fixed_size(Vector2i(420, 285));
        m_login_window->set_modal(true);
        new Label(m_login_window, "Patient Monitoring Console", "sans-bold", 20);
        m_username_box = new TextBox(m_login_window, "admin", "Username");
        m_username_box->set_editable(true);
        m_username_box->set_fixed_size(Vector2i(340, 34));
        m_password_box = new TextBox(m_login_window, "", "Password");
        m_password_box->set_editable(true);
        m_password_box->set_password_mode(true);
        m_password_box->set_fixed_size(Vector2i(340, 34));
        m_login_error = new Label(m_login_window, "", "sans", 12);
        m_login_error->set_color(Color(255, 100, 100, 255));
        m_login_button = new Button(m_login_window, "Sign In", FA_SIGN_IN_ALT);
        m_login_button->set_fixed_size(Vector2i(340, 36));
        m_login_button->set_callback([this]() { submit_login(); });
        m_password_box->set_callback([this](const std::string &) {
            submit_login();
            return true;
        });

        auto *break_layout = new FlexLayout(FlexDirection::Column, JustifyContent::Center,
                                            AlignItems::Center, 14, 10);
        m_break_window = new Window(this, "SafeWatch — On Break", false);
        m_break_window->set_layout(break_layout);
        m_break_window->set_fixed_size(Vector2i(420, 210));
        m_break_window->set_modal(true);
        m_break_user_label = new Label(m_break_window, "", "sans-bold", 17);
        new Label(m_break_window, "Your patients are covered by the active sitters.", "sans", 13);
        Button *return_button = new Button(m_break_window, "Return to SafeWatch", FA_PLAY);
        return_button->set_fixed_size(Vector2i(340, 36));
        return_button->set_callback([this]() { return_from_break(); });
    }

    void show_login() {
        m_on_break = false;
        if (m_break_window) m_break_window->set_visible(false);
        if (!m_login_window) return;
        m_password_box->set_value("");
        m_login_error->set_caption("");
        m_login_window->set_visible(true);
        perform_layout();
        m_login_window->center();
        redraw();
    }

    void submit_login() {
        m_login_button->set_enabled(false);
        m_login_error->set_caption("");
        try {
            Dict session = m_api.login(m_username_box->value(), m_password_box->value());
            m_display_name = session.text("displayName");
            m_supervisor = session.boolean("supervisor", false);
            m_roster_view = 0;
            m_selected_roster_user.clear();
            m_dirty_admissions.clear();
            m_sync_indicator->set_visible(false);
            unregister_animation(this);
            m_roster_filter->set_visible(m_supervisor);
            apply_session(session);
            if (m_supervisor) refresh_roster_options();
            m_login_window->set_visible(false);
            m_next_refresh = std::chrono::steady_clock::now()
                + std::chrono::seconds(m_refresh_seconds);
        } catch (const std::exception &error) {
            m_login_error->set_caption(error.what());
        }
        m_login_button->set_enabled(true);
        perform_layout();
        m_login_window->center();
        redraw();
    }

    void take_break() {
        if (!m_api.authenticated()) return;
        try {
            auto session = (m_supervisor && m_roster_view == 2)
                ? m_api.break_user(m_selected_roster_user) : m_api.take_break();
            apply_session(session);
            if (m_supervisor && m_roster_view == 2) {
                refresh_roster_options();
                redraw();
                return;
            }
            m_sip.stop();
            m_on_break = true;
            m_break_user_label->set_caption(m_display_name);
            m_break_window->set_visible(true);
            perform_layout();
            m_break_window->center();
        } catch (const ApiError &error) {
            if (!handle_auth_failure(error)) {
                m_connection_status = std::string("Break failed: ") + error.what();
                update_status_summary(m_last_shown_count);
            }
        } catch (const std::exception &error) {
            m_connection_status = std::string("Break failed: ") + error.what();
            update_status_summary(m_last_shown_count);
        }
        redraw();
    }

    void return_from_break() {
        try {
            auto session = m_api.return_from_break();
            apply_session(session);
            m_on_break = false;
            m_break_window->set_visible(false);
            m_next_refresh = std::chrono::steady_clock::now()
                + std::chrono::seconds(m_refresh_seconds);
        } catch (const ApiError &error) {
            if (!handle_auth_failure(error)) {
                m_connection_status = std::string("Return failed: ") + error.what();
                update_status_summary(m_last_shown_count);
            }
        } catch (const std::exception &error) {
            m_connection_status = std::string("Return failed: ") + error.what();
            update_status_summary(m_last_shown_count);
        }
        redraw();
    }

    void clear_session_state(const std::string &message = "") {
        m_sip.stop();
        m_api.clear_credentials();
        if (m_grid)
            m_grid->shutdown_streams();
        m_rooms.clear();
        m_selected_id = -1;
        m_display_name.clear();
        m_supervisor = false;
        m_roster_view = 0;
        m_selected_roster_user.clear();
        m_dirty_admissions.clear();
        m_sync_indicator->set_visible(false);
        unregister_animation(this);
        m_roster_filter->set_visible(false);
        m_connection_status.clear();
        rebuild_unit_filter_items();
        rebuild_room_views(-1);
        show_login();
        if (!message.empty()) {
            m_login_error->set_caption(message);
            perform_layout();
            m_login_window->center();
        }
    }

    bool handle_auth_failure(const ApiError &error) {
        if (error.status_code != 401) return false;
        clear_session_state("Session expired. Please sign in again.");
        return true;
    }

    void logout() {
        if (!m_api.authenticated()) {
            show_login();
            return;
        }
        try {
            if (m_supervisor && m_roster_view == 2) {
                auto session = m_api.logout_user(m_selected_roster_user);
                apply_session(session);
                refresh_roster_options();
                redraw();
                return;
            }
            (void)m_api.logout();
            clear_session_state();
        } catch (const ApiError &error) {
            if (!handle_auth_failure(error)) {
                m_connection_status = std::string("Logout failed: ") + error.what();
                update_status_summary(m_last_shown_count);
            }
        } catch (const std::exception &error) {
            m_connection_status = std::string("Logout failed: ") + error.what();
            update_status_summary(m_last_shown_count);
        }
        redraw();
    }

    void refresh_assignments() {
        try {
            Dict session;
            if (m_supervisor && m_roster_view == 1) {
                Dict admission_doc = m_api.active_admissions();
                Dict admissions = admission_doc.get("admissions");
                session = Dict::object();
                Dict patients = Dict::array();
                if (admissions.is_array()) {
                    for (const Dict &admission : admissions) {
                        const std::string id = admission.text("id");
                        if (id.empty())
                            continue;
                        Dict row = Dict::object();
                        row.set("patientId", Dict::string(id));
                        patients.push(std::move(row));
                    }
                }
                session.set("patients", std::move(patients));
            } else if (m_supervisor && m_roster_view == 2) {
                session = m_api.session_for_user(m_selected_roster_user);
            } else {
                session = m_api.current_session();
            }
            apply_session(session);
            if (m_supervisor) refresh_roster_options();
        } catch (const ApiError &error) {
            if (!handle_auth_failure(error)) {
                m_connection_status = std::string("Refresh failed: ") + error.what();
                update_status_summary(m_last_shown_count);
            }
        } catch (const std::exception &error) {
            m_connection_status = std::string("Refresh failed: ") + error.what();
            update_status_summary(m_last_shown_count);
        }
    }

    void refresh_roster_options() {
        Dict session_doc = m_api.sessions();
        Dict sessions = session_doc.get("sessions");
        m_roster_usernames.clear();
        std::vector<std::string> items = {"My Roster", "All Active"};
        int selected = m_roster_view == 1 ? 1 : 0;
        if (sessions.is_array()) {
            for (const Dict &session : sessions) {
                if (session.text("status") != "active") continue;
                std::string username = session.text("username");
                m_roster_usernames.push_back(username);
                items.push_back(session.text("displayName") + " (" + username + ")");
                if (m_roster_view == 2 && username == m_selected_roster_user)
                    selected = static_cast<int>(items.size()) - 1;
            }
        }
        if (m_roster_view == 2 && selected == 0) {
            m_roster_view = 0;
            m_selected_roster_user.clear();
        }
        m_suppress_callbacks = true;
        m_roster_filter->set_items(items);
        m_roster_filter->set_selected_index(selected);
        m_suppress_callbacks = false;
        m_break_btn->set_enabled(m_roster_view != 1);
        m_logout_btn->set_enabled(m_roster_view != 1);
    }

    void apply_session(const Dict &session) {
        m_connection_status.clear();

        std::string selected_admission;
        if (const RoomInfo *selected = find_room(m_selected_id))
            selected_admission = selected->admission_id;
        const auto previous_rooms = m_rooms;
        std::vector<RoomInfo> updated_rooms;

        Dict camera_doc = m_api.cameras();
        Dict camera_list = camera_doc.get("cameras");
        int next_id = 1;
        int selected_id = -1;
        Dict patients = session.get("patients");
        if (patients.is_array()) {
            for (const Dict &assignment : patients) {
                const std::string admission_id = assignment.text("patientId");
                if (admission_id.empty()) continue;
                Dict admission = m_api.admission(admission_id);
                Dict patient = m_api.patient(admission.text("patientId"));

                RoomInfo room;
                room.id = next_id++;
                room.admission_id = admission_id;
                room.device_id = admission.text("DeviceId");
                room.patient_name = patient.text("First") + " " + patient.text("Last");
                room.unit = "Assigned Admissions";
                room.room_number = admission.text("Location");
                if (room.room_number.empty()) room.room_number = admission_id;
                room.notes = admission.text("Note");
                room.status = admission.boolean("Active", true) ? RoomStatus::Monitoring : RoomStatus::Paused;
                room.audio_muted = true;
                room.feed_variant = room.id;

                if (camera_list.is_array()) {
                    for (const Dict &camera : camera_list) {
                        std::string numeric_id;
                        if (camera.contains("id"))
                            numeric_id = std::to_string(camera.get("id").as_int());
                        if (!room.device_id.empty()
                            && (room.device_id == numeric_id
                                || room.device_id == camera.text("mac_address"))) {
                            room.stream_url = camera.text("rtsp_url");
                            break;
                        }
                    }
                }
                if (room.stream_url.empty() && !m_test_rtsp_urls.empty()) {
                    const auto &urls = m_test_rtsp_urls[(room.id - 1) % m_test_rtsp_urls.size()];
                    room.stream_url = urls.first;
                    room.substream_url = urls.second;
                }
                if (!m_substream_url.empty() && room.substream_url.empty())
                    room.substream_url = m_substream_url;
                if (!m_all_rooms_url.empty())
                    room.stream_url = m_all_rooms_url;
                else if (!m_override_url.empty() && room.id == 1)
                    room.stream_url = m_override_url;
                for (const auto &previous : previous_rooms) {
                    if (previous.admission_id == admission_id) {
                        room.audio_muted = previous.audio_muted;
                        room.talkback_active = previous.talkback_active;
                        if (m_dirty_admissions.count(admission_id)) {
                            room.patient_name = previous.patient_name;
                            room.unit = previous.unit;
                            room.room_number = previous.room_number;
                            room.notes = previous.notes;
                            room.status = previous.status;
                            room.device_id = previous.device_id;
                            room.stream_url = previous.stream_url;
                            room.substream_url = previous.substream_url;
                        }
                        break;
                    }
                }
                if (admission_id == selected_admission) selected_id = room.id;
                updated_rooms.push_back(std::move(room));
            }
        }
        m_rooms = std::move(updated_rooms);
        m_next_id = next_id;
        if (!selected_admission.empty() && selected_id < 0)
            m_selected_id = -1;
        if (selected_id < 0 && !m_rooms.empty()) selected_id = m_rooms.front().id;
        rebuild_unit_filter_items();
        m_refreshing_session = true;
        rebuild_room_views(selected_id);
        m_refreshing_session = false;
    }

    RoomInfo *find_room(int id) {
        for (RoomInfo &r : m_rooms)
            if (r.id == id) return &r;
        return nullptr;
    }

    void stop_talkback() {
        m_sip.stop();
        for (RoomInfo &room : m_rooms)
            room.talkback_active = false;
    }

    bool matches_filters(const RoomInfo &r) const {
        if (!m_filter_unit.empty() && r.unit != m_filter_unit)
            return false;
        if (!m_filter_query.empty()) {
            std::string q = to_lower_copy(m_filter_query);
            auto has = [&](const std::string &field) {
                return to_lower_copy(field).find(q) != std::string::npos;
            };
            if (!has(r.patient_name) && !has(r.unit) &&
                !has(r.room_number) && !has(r.notes))
                return false;
        }
        return true;
    }

    void rebuild_unit_filter_items() {
        std::vector<std::string> units;
        for (const RoomInfo &r : m_rooms) {
            if (!r.unit.empty() &&
                std::find(units.begin(), units.end(), r.unit) == units.end())
                units.push_back(r.unit);
        }
        std::sort(units.begin(), units.end());
        m_unit_options.clear();
        m_unit_options.push_back("All Units");
        for (const auto &u : units)
            m_unit_options.push_back(u);

        int sel = 0;
        for (size_t i = 1; i < m_unit_options.size(); ++i) {
            if (m_unit_options[i] == m_filter_unit) {
                sel = static_cast<int>(i);
                break;
            }
        }
        if (sel == 0)
            m_filter_unit.clear();
        m_unit_filter->set_items(m_unit_options);
        m_unit_filter->set_selected_index(sel);
    }

    void rebuild_room_views(int prefer_select_id) {
        m_suppress_callbacks = true;
        m_room_tree->clear();

        std::vector<const RoomInfo *> visible;
        std::map<std::string, std::vector<const RoomInfo *>> by_unit;
        for (const RoomInfo &r : m_rooms) {
            if (!matches_filters(r))
                continue;
            visible.push_back(&r);
            std::string u = r.unit.empty() ? "Unassigned Unit" : r.unit;
            by_unit[u].push_back(&r);
        }

        TreeItem *to_select = nullptr;
        TreeItem *first_leaf = nullptr;
        for (const auto &[unit_name, list] : by_unit) {
            TreeItem *sec = m_room_tree->add_section(unit_name);
            for (const RoomInfo *r : list) {
                std::string title = format_room_label(r->room_number, true) + "  —  " +
                    (r->patient_name.empty() ? "Unassigned" : r->patient_name);
                TreeItem *it = m_room_tree->add_item(sec, title, FA_VIDEO);
                it->id = r->id;
                it->detail = r->notes;
                it->badge = status_label(r->status);
                it->icon_color = status_color(r->status);
                it->bold = (r->status == RoomStatus::Alert);
                if (!first_leaf) first_leaf = it;
                if (r->id == prefer_select_id) to_select = it;
            }
        }

        if (!to_select)
            to_select = first_leaf;

        const int new_selected_id = to_select ? static_cast<int>(to_select->id) : -1;
        if (m_selected_id != new_selected_id)
            stop_talkback();
        m_selected_id = new_selected_id;
        if (to_select)
            m_room_tree->select(to_select, false);

        m_grid->set_rooms(visible);
        m_grid->set_selected_room_id(m_selected_id);

        m_suppress_callbacks = false;

        load_selected_into_form();
        update_status_summary(visible.size());
        redraw();
    }

    void sync_selected_tree_row() {
        const RoomInfo *r = find_room(m_selected_id);
        if (!r) return;
        if (TreeItem *it = m_room_tree->find_item(r->id)) {
            it->text = format_room_label(r->room_number, true) + "  —  " +
                (r->patient_name.empty() ? "Unassigned" : r->patient_name);
            it->detail = r->notes;
            it->badge = status_label(r->status);
            it->icon_color = status_color(r->status);
            it->bold = (r->status == RoomStatus::Alert);
            m_room_tree->refresh();
        }
    }

    void select_room(int room_id, bool scroll_grid, bool solo_audio = true) {
        if (m_selected_id != room_id)
            stop_talkback();
        m_selected_id = room_id;
        if (solo_audio) {
            // Mute every other stream and play audio only for the clicked room.
            for (RoomInfo &r : m_rooms) {
                if (r.id == room_id &&
                    (r.status == RoomStatus::Monitoring || r.status == RoomStatus::Alert)) {
                    r.audio_muted = false;
                } else {
                    r.audio_muted = true;
                    r.talkback_active = false;
                }
            }
        }
        m_suppress_callbacks = true;
        if (TreeItem *it = m_room_tree->find_item(room_id)) {
            m_room_tree->select(it, false);
            m_room_tree->ensure_visible(it);
        }
        m_suppress_callbacks = false;

        m_grid->set_selected_room_id(room_id);
        if (scroll_grid)
            m_grid->ensure_room_visible(room_id);
        m_grid->sync_audio();

        load_selected_into_form();
        redraw();
    }

    void load_selected_into_form() {
        m_suppress_callbacks = true;
        const RoomInfo *r = find_room(m_selected_id);
        const bool has = (r != nullptr);
        if (m_refreshing_session && r && m_dirty_admissions.count(r->admission_id)) {
            m_suppress_callbacks = false;
            return;
        }

        const bool local_editor = m_client_mode || m_supervisor;
        m_add_room_btn->set_visible(local_editor);
        m_remove_btn->set_visible(local_editor);
        m_remove_btn->set_enabled(has && local_editor);
        m_main_url_row->set_visible(local_editor);
        m_substream_url_row->set_visible(local_editor);
        m_name_box->set_enabled(has);
        m_unit_box->set_enabled(has);
        m_room_no_box->set_enabled(has);
        m_status_drop->set_enabled(has);
        m_stream_url_box->set_enabled(has && local_editor);
        m_substream_url_box->set_enabled(has && local_editor);
        m_notes_editor->set_read_only(!has);
        m_audio_btn->set_enabled(has);
        m_talk_btn->set_enabled(has);

        if (r) {
            m_detail_title->set_caption(format_room_label(r->room_number, false) + " Details");
            m_detail_status_lbl->set_caption(status_label(r->status));
            m_detail_status_lbl->set_color(status_color(r->status));
            m_name_box->set_value(r->patient_name);
            m_unit_box->set_value(r->unit);
            m_room_no_box->set_value(r->room_number);
            m_status_drop->set_selected_index(static_cast<int>(r->status));
            m_stream_url_box->set_value(r->stream_url);
            m_substream_url_box->set_value(r->substream_url);
            Style st = m_notes_editor->default_style();
            st.fgColor = m_theme->m_text_color;
            m_notes_editor->set_default_style(st);
            m_notes_editor->set_plain_text(r->notes, &st);
            sync_detail_actions(*r);
        } else {
            m_detail_title->set_caption("No Room Selected");
            m_detail_status_lbl->set_caption("");
            m_name_box->set_value("");
            m_unit_box->set_value("");
            m_room_no_box->set_value("");
            m_stream_url_box->set_value("");
            m_substream_url_box->set_value("");
            m_notes_editor->set_plain_text("");
            m_ack_btn->set_enabled(false);
        }
        m_suppress_callbacks = false;
    }

    void sync_detail_actions(const RoomInfo &r) {
        bool prev = m_suppress_callbacks;
        m_suppress_callbacks = true;
        m_audio_btn->set_pushed(!r.audio_muted);
        m_audio_btn->set_icon(r.audio_muted ? FA_VOLUME_MUTE : FA_VOLUME_UP);
        m_audio_btn->set_caption(r.audio_muted ? "Muted" : "Audio On");
        m_talk_btn->set_pushed(r.talkback_active);
        m_talk_btn->set_caption(!r.talkback_active ? "Talk"
            : m_sip.ready() ? "Talking..." : "Connecting...");
        m_ack_btn->set_enabled(r.status == RoomStatus::Alert);
        m_suppress_callbacks = prev;
    }

    void mark_room_dirty() {
        const RoomInfo *room = find_room(m_selected_id);
        if (!room || room->admission_id.empty()) return;
        m_dirty_admissions.insert(room->admission_id);
        m_next_sync = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        if (m_sync_indicator) {
            m_sync_indicator->set_visible(false);
            unregister_animation(this);
        }
    }

    void sync_dirty_rooms() {
        if (m_dirty_admissions.empty()) return;
        try {
            for (const std::string &admission_id : m_dirty_admissions) {
                RoomInfo *room = nullptr;
                for (RoomInfo &candidate : m_rooms) {
                    if (candidate.admission_id == admission_id) {
                        room = &candidate;
                        break;
                    }
                }
                if (!room) continue;
                Dict current = m_api.admission(admission_id);
                const std::string patient_id = current.text("patientId");

                std::string first = trim_copy(room->patient_name);
                std::string last;
                const size_t space = first.find(' ');
                if (space == std::string::npos) {
                    last = first;
                } else {
                    last = trim_copy(first.substr(space + 1));
                    first = trim_copy(first.substr(0, space));
                }
                if (last.empty()) last = first;
                Dict patient_changes = Dict::object();
                patient_changes.set("First", Dict::string(first));
                patient_changes.set("Last", Dict::string(last));
                m_api.update_patient(patient_id, patient_changes);

                std::string location = room->unit == "Assigned Admissions"
                    ? room->room_number : trim_copy(room->unit + " " + room->room_number);
                Dict admission_changes = Dict::object();
                admission_changes.set("Location", Dict::string(location));
                admission_changes.set("Note", Dict::string(room->notes));
                admission_changes.set("Active", Dict::boolean(
                    room->status != RoomStatus::Paused && room->status != RoomStatus::Offline));
                m_api.update_admission(admission_id, admission_changes);

                if (!room->device_id.empty() && !room->stream_url.empty()
                    && room->device_id.find_first_not_of("0123456789") == std::string::npos) {
                    Dict camera_changes = Dict::object();
                    camera_changes.set("rtsp_url", Dict::string(room->stream_url));
                    m_api.update_camera(room->device_id, camera_changes);
                }
            }
        } catch (const ApiError &error) {
            if (handle_auth_failure(error)) return;
            m_connection_status = std::string("Sync failed: ") + error.what();
            m_next_sync = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            update_status_summary(m_last_shown_count);
            return;
        } catch (const std::exception &error) {
            m_connection_status = std::string("Sync failed: ") + error.what();
            m_next_sync = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            update_status_summary(m_last_shown_count);
            return;
        }

        m_dirty_admissions.clear();
        m_connection_status.clear();
        m_sync_hide_at = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        m_sync_indicator->set_visible(true);
        register_animation(this);
        perform_layout();
        update_status_summary(m_last_shown_count);
        redraw();
    }

    void on_room_edited(bool regroup) {
        mark_room_dirty();
        if (regroup) {
            rebuild_room_views(m_selected_id);
        } else {
            sync_selected_tree_row();
            m_grid->sync_streams();
            load_selected_into_form();
            size_t vis = 0;
            for (const RoomInfo &r : m_rooms)
                if (matches_filters(r)) ++vis;
            update_status_summary(vis);
            redraw();
        }
    }

    void set_grid_mode(GridMode mode) {
        if (mode != GridMode::Spotlight)
            m_restore_grid_mode = mode;
        m_grid->set_grid_mode(mode);

        m_btn_grid_spot->set_pushed(mode == GridMode::Spotlight);
        m_btn_grid_2x2->set_pushed(mode == GridMode::Grid2x2);
        m_btn_grid_3x3->set_pushed(mode == GridMode::Grid3x3);
        m_btn_grid_auto->set_pushed(mode == GridMode::Auto);

        size_t vis = 0;
        for (const RoomInfo &r : m_rooms)
            if (matches_filters(r)) ++vis;
        update_status_summary(vis);
        redraw();
    }

    void populate_client_rooms(int requested_rooms) {
        if (!m_test_rtsp_urls.empty()) {
            const int total = std::max(requested_rooms, static_cast<int>(m_test_rtsp_urls.size()));
            m_rooms.clear();
            m_rooms.reserve(static_cast<size_t>(total));
            for (int idx = 1; idx <= total; ++idx) {
                const auto &pair = m_test_rtsp_urls[static_cast<size_t>((idx - 1) % m_test_rtsp_urls.size())];
                RoomInfo r;
                r.id = idx;
                r.patient_name = "Cam " + std::to_string(idx);
                r.room_number = "Room " + std::to_string(idx);
                r.status = RoomStatus::Monitoring;
                r.audio_muted = true;
                r.feed_variant = idx;
                r.stream_url = pair.first;
                r.substream_url = !pair.second.empty() ? pair.second : m_substream_url;
                m_rooms.push_back(std::move(r));
            }
        } else {
            m_rooms = make_sample_rooms();
            if (requested_rooms > static_cast<int>(m_rooms.size())) {
                int next_no = 420;
                int next_id = static_cast<int>(m_rooms.size()) + 1;
                while (static_cast<int>(m_rooms.size()) < requested_rooms) {
                    RoomInfo r;
                    r.id = next_id++;
                    r.patient_name = "Patient " + std::to_string(r.id);
                    r.unit = (r.id % 3 == 0) ? "ICU-North"
                                             : ((r.id % 3 == 1) ? "Med-Surg 4B" : "Neuro Step-Down");
                    r.room_number = std::to_string(next_no++);
                    r.notes = "Continuous video monitoring.";
                    r.status = RoomStatus::Monitoring;
                    r.audio_muted = true;
                    r.feed_variant = r.id;
                    m_rooms.push_back(std::move(r));
                }
            }
            if (!m_all_rooms_url.empty()) {
                for (RoomInfo &r : m_rooms) {
                    if (r.status == RoomStatus::Monitoring || r.status == RoomStatus::Alert) {
                        r.stream_url = m_all_rooms_url;
                        if (!m_substream_url.empty())
                            r.substream_url = m_substream_url;
                    }
                }
            } else if (!m_override_url.empty() && !m_rooms.empty()) {
                m_rooms.front().stream_url = m_override_url;
                if (!m_substream_url.empty())
                    m_rooms.front().substream_url = m_substream_url;
            } else if (!m_substream_url.empty() && !m_rooms.empty()) {
                m_rooms.front().substream_url = m_substream_url;
            }
        }
        m_next_id = 1;
        for (const RoomInfo &r : m_rooms)
            m_next_id = std::max(m_next_id, r.id + 1);
    }

    void add_new_room() {
        if (!m_client_mode && !m_supervisor) return;
        RoomInfo r;
        r.id = m_next_id++;
        r.patient_name = "New Patient";
        r.unit = m_filter_unit.empty() ? "ICU-North" : m_filter_unit;
        r.room_number = std::to_string(420 + (r.id % 80));
        r.notes = "Standard fall-risk visual monitoring.";
        r.status = RoomStatus::Monitoring;
        r.audio_muted = true;
        r.feed_variant = r.id;
        m_rooms.push_back(std::move(r));
        int new_id = m_rooms.back().id;
        rebuild_unit_filter_items();
        rebuild_room_views(new_id);
        m_grid->ensure_room_visible(new_id);
    }

    void remove_selected_room() {
        if ((!m_client_mode && !m_supervisor) || m_selected_id < 0)
            return;
        auto it = std::find_if(m_rooms.begin(), m_rooms.end(),
                               [&](const RoomInfo &r) { return r.id == m_selected_id; });
        if (it == m_rooms.end())
            return;
        size_t idx = static_cast<size_t>(std::distance(m_rooms.begin(), it));
        m_rooms.erase(it);
        int next_id = -1;
        if (!m_rooms.empty())
            next_id = m_rooms[std::min(idx, m_rooms.size() - 1)].id;
        rebuild_unit_filter_items();
        rebuild_room_views(next_id);
    }

    void mute_all_rooms() {
        for (RoomInfo &r : m_rooms)
            r.audio_muted = true;
        if (const RoomInfo *r = find_room(m_selected_id))
            sync_detail_actions(*r);
        m_grid->sync_audio();
        redraw();
    }

    void toggle_theme() {
        bool to_light = (m_theme->mode() == ThemeMode::Dark);
        set_theme_mode(to_light ? ThemeMode::Light : ThemeMode::Dark);
        m_theme->m_split_divider_width = 2;
        m_theme_btn->set_glyph(to_light ? FA_MOON : FA_SUN);
        sync_theme_colors();
        load_selected_into_form();
        redraw();
    }

    void sync_theme_colors() {
        bool dark = (m_theme->mode() == ThemeMode::Dark);
        for (Label *l : m_heading_labels)   l->set_color(m_theme->m_text_heading);
        for (Label *l : m_secondary_labels) l->set_color(m_theme->m_text_secondary);
        for (Label *l : m_muted_labels)     l->set_color(m_theme->m_text_muted);
        if (m_notes_editor) {
            m_notes_editor->set_background_color(
                dark ? Color(24, 28, 35, 255) : Color(244, 246, 250, 255));
            m_notes_editor->set_caret_color(m_theme->m_accent_color);
            Style st = m_notes_editor->default_style();
            st.fgColor = m_theme->m_text_color;
            m_notes_editor->set_default_style(st);
        }
    }

    void update_status_summary(size_t shown_count) {
        m_last_shown_count = shown_count;
        int alerts = 0;
        int live = 0;
        for (const RoomInfo &r : m_rooms) {
            if (r.status == RoomStatus::Alert) ++alerts;
            if (r.status == RoomStatus::Monitoring || r.status == RoomStatus::Alert) ++live;
        }
        m_room_count_lbl->set_caption(std::to_string(shown_count) + " / " +
                                      std::to_string(m_rooms.size()));

        const char *mode_name = "Auto";
        switch (m_grid->grid_mode()) {
        case GridMode::Auto:      mode_name = "Auto"; break;
        case GridMode::Grid2x2:   mode_name = "2x2"; break;
        case GridMode::Grid3x2:   mode_name = "3x2"; break;
        case GridMode::Grid3x3:   mode_name = "3x3"; break;
        case GridMode::Spotlight: mode_name = "Spotlight (Esc to return)"; break;
        }

        int streaming = 0, hw = 0, zc = 0, configured = 0;
        m_grid->live_stream_summary(streaming, hw, zc, configured);
        m_last_streaming = streaming;
        m_last_hw = hw;
        m_last_zc = zc;
        m_last_configured = configured;
        std::string rtsp_info;
        if (configured > 0) {
            std::string dec = (streaming > 0)
                ? (hw > 0 ? RtspStream::detected_hw_backend() : "SW")
                : RtspStream::detected_hw_backend();
            if (zc > 0)
                dec += "+ZC";
            rtsp_info = "  ·  RTSP: " + std::to_string(streaming) + "/" +
                        std::to_string(configured) + " (" + dec + ")";
        }

        m_status_bar->set_alert_count(alerts);
        m_status_bar->set_left(std::to_string(live) + " active feeds  ·  " +
                               std::to_string(shown_count) + " shown  ·  Layout: " + mode_name +
                               rtsp_info);
        std::string right = m_connection_status;
        if (right.empty() && m_client_mode) {
            right = "Client mode";
        } else if (right.empty() && !m_display_name.empty()) {
            right = m_display_name + (m_supervisor ? "  ·  Supervisor" : "");
            if (m_roster_view == 1) right += "  ·  All Active";
            else if (m_roster_view == 2) right += "  ·  Roster: " + m_selected_roster_user;
        }
        if (right.empty()) right = "Double-click any feed to spotlight  ·  Ctrl+T theme";
        m_status_bar->set_right(right);
    }

    int m_refresh_seconds = 10;
    ServerApi m_api;
    SipClient m_sip;
    bool m_client_mode = false;
    std::vector<std::pair<std::string, std::string>> m_test_rtsp_urls;
    std::string m_override_url;
    std::string m_all_rooms_url;
    std::string m_substream_url;
    std::chrono::steady_clock::time_point m_next_refresh;
    bool m_on_break = false;
    bool m_supervisor = false;
    std::string m_display_name;
    std::string m_connection_status;
    Window *m_login_window = nullptr;
    Window *m_break_window = nullptr;
    TextBox *m_username_box = nullptr;
    TextBox *m_password_box = nullptr;
    Label *m_login_error = nullptr;
    Label *m_break_user_label = nullptr;
    Button *m_login_button = nullptr;
    ToolbarButton *m_break_btn = nullptr;
    ToolbarButton *m_logout_btn = nullptr;

    std::vector<RoomInfo> m_rooms;
    std::unordered_set<std::string> m_dirty_admissions;
    std::chrono::steady_clock::time_point m_next_sync;
    std::chrono::steady_clock::time_point m_sync_hide_at;
    Label *m_sync_indicator = nullptr;
    bool m_refreshing_session = false;
    int m_next_id = 1;
    int m_selected_id = -1;
    bool m_suppress_callbacks = false;

    std::string m_filter_unit;
    std::string m_filter_query;
    std::vector<std::string> m_unit_options;
    GridMode m_restore_grid_mode = GridMode::Auto;

    ToolbarButton *m_add_room_btn = nullptr;
    ToolbarButton *m_remove_btn = nullptr;
    Widget *m_main_url_row = nullptr;
    Widget *m_substream_url_row = nullptr;
    ToolbarButton *m_btn_grid_spot = nullptr;
    ToolbarButton *m_btn_grid_2x2 = nullptr;
    ToolbarButton *m_btn_grid_3x3 = nullptr;
    ToolbarButton *m_btn_grid_auto = nullptr;
    ToolbarButton *m_mute_all_btn = nullptr;
    ToolbarButton *m_theme_btn = nullptr;
    Dropdown *m_roster_filter = nullptr;
    Dropdown *m_unit_filter = nullptr;
    int m_roster_view = 0;
    std::string m_selected_roster_user;
    std::vector<std::string> m_roster_usernames;
    TextBox *m_search_box = nullptr;

    Label *m_room_count_lbl = nullptr;
    TreeListView *m_room_tree = nullptr;
    Label *m_detail_title = nullptr;
    Label *m_detail_status_lbl = nullptr;
    TextBox *m_name_box = nullptr;
    TextBox *m_unit_box = nullptr;
    TextBox *m_room_no_box = nullptr;
    Dropdown *m_status_drop = nullptr;
    TextBox *m_stream_url_box = nullptr;
    TextBox *m_substream_url_box = nullptr;
    TextEditor *m_notes_editor = nullptr;
    Button *m_audio_btn = nullptr;
    Button *m_talk_btn = nullptr;
    Button *m_ack_btn = nullptr;

    FeedGridWidget *m_grid = nullptr;
    StatusBar *m_status_bar = nullptr;
    size_t m_last_shown_count = 0;
    int m_last_streaming = -1;
    int m_last_hw = -1;
    int m_last_zc = -1;
    int m_last_configured = -1;
    std::vector<Label *> m_heading_labels;
    std::vector<Label *> m_secondary_labels;
    std::vector<Label *> m_muted_labels;
};

int main(int argc, char **argv) {
    std::string override_url;
    std::string all_rooms_url;
    std::string substream_url;
    std::string test_rtsp_list_path;
    std::string config_path = SAFEWATCH_DEFAULT_CONFIG;
    std::string server_override;
    bool client_mode = false;
    int requested_rooms = 0;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if ((arg == "--url" || arg == "-u") && i + 1 < argc) {
            override_url = argv[++i];
        } else if (arg == "--all" && i + 1 < argc) {
            all_rooms_url = argv[++i];
        } else if (arg == "--substream" && i + 1 < argc) {
            substream_url = argv[++i];
        } else if (arg == "--rooms" && i + 1 < argc) {
            requested_rooms = std::atoi(argv[++i]);
        } else if (arg == "--client") {
            client_mode = true;
        } else if (arg == "--test-rtsp-list" && i + 1 < argc) {
            test_rtsp_list_path = argv[++i];
            client_mode = true;
        } else if (arg.rfind("--test-rtsp-list=", 0) == 0) {
            test_rtsp_list_path = arg.substr(std::string("--test-rtsp-list=").size());
            client_mode = true;
        } else if (arg == "--config" && i + 1 < argc) {
            config_path = argv[++i];
        } else if (arg.rfind("--config=", 0) == 0) {
            config_path = arg.substr(std::string("--config=").size());
        } else if (arg == "--server" && i + 1 < argc) {
            server_override = argv[++i];
        } else if (arg.rfind("--server=", 0) == 0) {
            server_override = arg.substr(std::string("--server=").size());
        } else if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: safewatch [options]\n"
                      << "  --config <file>               TOML server/client configuration\n"
                      << "  --server <url>                Override server.url from the TOML config\n"
                      << "  --client                      Local cameras only; skip server sign-in\n"
                      << "  --url, -u <rtsp_url>          Override stream URL for the first room\n"
                      << "  --all <rtsp_url>              Apply stream URL to all active rooms\n"
                      << "  --substream <rtsp_url>        Optional low-res grid substream URL\n"
                      << "  --rooms <N>                   Minimum number of rooms to populate\n"
                      << "  --test-rtsp-list <file>       Load RTSP URLs (one per line) as Cam X / Room X\n"
                      << "                                (implies --client)\n";
            return 0;
        }
    }

    ClientConfig config;
    try {
        config = ClientConfig::load(config_path);
    } catch (const std::exception &error) {
        std::cerr << "SafeWatch error: " << error.what() << std::endl;
        return 1;
    }
    if (!server_override.empty())
        config.server_url = server_override;
    // Server mode still uses the configured list as a fallback when a camera has no URL.
    // Client mode uses that same file to build local Cam / Room entries when no flag path is given.
    if (test_rtsp_list_path.empty())
        test_rtsp_list_path = config.rtsp_list_path;

    std::vector<std::pair<std::string, std::string>> test_rtsp_urls;
    if (!test_rtsp_list_path.empty()) {
        std::string err;
        if (!load_rtsp_list_file(test_rtsp_list_path, test_rtsp_urls, err)) {
            std::cerr << "SafeWatch error: " << err << std::endl;
            return 1;
        }
    }

    try {
        RtspStream::global_init();
        nanogui::init();
        {
            ref<SafeWatchApp> app = new SafeWatchApp(config, override_url, all_rooms_url,
                                                     substream_url, requested_rooms,
                                                     test_rtsp_urls, client_mode);
            app->dec_ref();
            app->set_visible(true);
            app->draw_all();
            // Refresh ~30 FPS so live RTSP camera feeds, timestamps, and alert pulse run smoothly.
            nanogui::mainloop(33);
        }
        nanogui::shutdown();
        RtspStream::global_shutdown();
    } catch (const std::exception &e) {
        std::cerr << "SafeWatch error: " << e.what() << std::endl;
        return -1;
    }
    return 0;
}
