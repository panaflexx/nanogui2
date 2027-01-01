/*
 * fourty-two/page_view.h — Live HTML/CSS/Forms renderer widget backed by
 * DomDocument + Stylesheet + NanoGUI widgets.
 */
#pragma once

#include "css.h"
#include "dom.h"

#include <nanogui/widget.h>
#include <nanogui/document.h>

#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace ft {

struct ImageInfo {
    int   id = 0;
    float w  = 0.0f;
    float h  = 0.0f;
};

struct VideoInfo {
    int    id = 0;
    float  w  = 0.0f;
    float  h  = 0.0f;
    bool   playing = false;
    bool   has_frame = false;
    bool   muted = false;
    double current_time = 0.0;
    double duration = 0.0;
};

struct FormSubmission {
    std::string action_url;
    std::string method; // "GET" or "POST"
    std::vector<std::pair<std::string, std::string>> fields;
};

struct ContextHit {
    std::string       image_url;
    std::string       link_url;
    nanogui::Vector2i screen_pos{0, 0};
};

struct IframeSpec {
    DomNode    *node = nullptr;
    std::string src;     // resolved absolute URL (empty if unset)
    std::string srcdoc;  // inline HTML from srcdoc attribute
    int         width = 300;
    int         height = 150;
    bool        full_width = false;
};

struct FloatingOverlay {
    nanogui::Widget *widget = nullptr;
    DomNode         *dom = nullptr;
    int              z_index = 0;
    float            x = 0.0f;
    float            y = 0.0f;
    bool             has_x = false;
    bool             has_y = false;
    bool             has_right = false;
    float            right = 0.0f;
    bool             has_bottom = false;
    float            bottom = 0.0f;
    bool             full_height = false;
    bool             full_viewport = false;
    bool             fixed_width = false;
    float            explicit_w = 0.0f;
};

class PageView : public nanogui::Widget {
public:
    explicit PageView(nanogui::Widget *parent);

    /* Rebuild the widget tree from `doc` + `sheet` (call on page load,
     * external CSS arrival, or batched JS DOM mutations). */
    void render(DomDocument *doc, const Stylesheet &sheet,
                float viewport_w, bool dark_mode);

    void clear();

    /* Re-query image_resolver for unloaded <img> placeholders and bind textures
     * in place without rebuilding the DOM widget tree. Returns count bound. */
    int bind_loaded_images();

    void set_base_colors(NVGcolor text, NVGcolor meta, NVGcolor bg) {
        m_text_color = text;
        m_meta_color = meta;
        m_base_bg = bg;
    }

    // Host callbacks
    std::function<ImageInfo(const std::string &abs_url)> image_resolver;
    std::function<void(const std::string &abs_url, int w, int h, bool ok)> on_image_ready;
    std::function<VideoInfo(DomNode *video_node)>        video_resolver;
    std::function<void(DomNode *video_node, const std::string &cmd, double num)> on_video_control;
    std::function<void(const std::string &url)>          on_link_hover;
    std::function<void(const std::string &url, bool new_tab)> on_link_click;
    std::function<bool(DomNode *node, const std::string &event_type)> on_dom_event;
    std::function<bool(DomNode *node, const std::string &type,
                       float client_x, float client_y,
                       int button, int buttons, int detail,
                       bool shift, bool ctrl, bool meta, bool alt)> on_pointer_event;
    std::function<bool(DomNode *node, const std::string &type,
                       const std::string &key, bool shift,
                       bool ctrl, bool meta, bool alt)> on_key_event;
    std::function<void()> on_layout_rects_updated;
    std::function<void(const FormSubmission &sub)>       on_form_submit;
    std::function<void(const ContextHit &hit)>           on_context_menu;
    std::function<void(DomNode *node, bool focused)>     on_focus_change;
    std::function<nanogui::Widget *(nanogui::Widget *parent,
                                    const IframeSpec &spec)> iframe_factory;

    // Internal hooks for child leaves/blocks
    void notify_hover(const std::string &url);
    void handle_link_click(DomNode *anchor_node, const std::string &url, bool new_tab);
    bool dispatch_dom_event(DomNode *node, const std::string &type);
    bool dispatch_pointer_event(DomNode *node, const std::string &type,
                                float client_x, float client_y,
                                int button = 0, int buttons = 0, int detail = 1,
                                bool shift = false, bool ctrl = false,
                                bool meta = false, bool alt = false);
    bool dispatch_key_event(DomNode *node, const std::string &type,
                            const std::string &key, bool shift = false,
                            bool ctrl = false, bool meta = false, bool alt = false);
    void submit_form(DomNode *form_node);
    void notify_context_menu(const ContextHit &hit);
    void request_reflow();
    void add_floating_overlay(const FloatingOverlay &ov);
    bool has_floating_overlays() const { return !m_overlays.empty(); }
    bool focus_dom_node(DomNode *node);
    bool is_rebuilding() const { return m_rebuilding; }
    DomDocument *document() const { return m_doc; }
    nanogui::Vector2f to_viewport_coords(const nanogui::Widget *w,
                                         const nanogui::Vector2i &p_in_parent) const;

    // Widget overrides
    bool mouse_enter_event(const nanogui::Vector2i &p, bool enter) override;
    bool mouse_motion_event(const nanogui::Vector2i &p, const nanogui::Vector2i &rel,
                            int button, int modifiers) override;
    bool mouse_button_event(const nanogui::Vector2i &p, int button, bool down, int mods) override;
    bool focus_event(bool focused) override { (void)focused; return false; }
    void perform_layout(NVGcontext *ctx) override;
    void draw(NVGcontext *ctx) override;
    nanogui::Vector2i preferred_size(NVGcontext *ctx) const override;
    nanogui::Vector2i preferred_size_for_width(NVGcontext *ctx, int avail_w) const override;

    std::string debug_summary() const;
    int last_style_calls() const { return m_last_style_calls; }
    int last_style_cache_hits() const { return m_last_style_cache_hits; }
    double last_clear_ms() const { return m_last_clear_ms; }
    double last_style_ms() const { return m_last_style_ms; }
    double last_svg_ms() const { return m_last_svg_ms; }
    nanogui::Theme *get_ce_theme(NVGcontext *ctx, NVGcolor fg);

private:
    void position_overlays(NVGcontext *ctx);
    void sync_layout_rects();

    DomDocument *m_doc = nullptr;
    nanogui::Widget *m_flow_root = nullptr;
    std::vector<FloatingOverlay> m_overlays;
    NVGcolor     m_text_color = nvgRGB(20, 20, 25);
    NVGcolor     m_meta_color = nvgRGB(100, 110, 125);
    NVGcolor     m_base_bg    = nvgRGB(255, 255, 255);
    NVGcolor     m_page_bg    = nvgRGB(255, 255, 255);
    std::string  m_last_hover_url;
    bool         m_reflow_pending = false;
    int          m_reflow_budget = 6;
    int          m_reflow_last_w = -1;
    int          m_last_style_calls = 0;
    int          m_last_style_cache_hits = 0;
    double       m_last_clear_ms = 0.0;
    double       m_last_style_ms = 0.0;
    double       m_last_svg_ms = 0.0;
    nanogui::ref<nanogui::Theme> m_ce_theme;
    NVGcolor     m_ce_theme_fg = nvgRGBA(0, 0, 0, 0);
    DomNode     *m_pending_focus_dom = nullptr;
    bool         m_rebuilding = false;
};

// Serialize an inline <svg> DOM subtree into standalone SVG XML (expanding
// <use href="#id"> symbol/element references against doc and resolving currentColor).
std::string serialize_inline_svg(const DomDocument &doc, const DomNode *svg_node,
                                 const ComputedStyle &cs, const Stylesheet *sheet,
                                 float viewport_w, bool dark);

} // namespace ft
