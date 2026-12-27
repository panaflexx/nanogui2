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
    std::function<void(const std::string &url)>          on_link_hover;
    std::function<void(const std::string &url, bool new_tab)> on_link_click;
    std::function<bool(DomNode *node, const std::string &event_type)> on_dom_event;
    std::function<void(const FormSubmission &sub)>       on_form_submit;
    std::function<void(const ContextHit &hit)>           on_context_menu;
    std::function<nanogui::Widget *(nanogui::Widget *parent,
                                    const IframeSpec &spec)> iframe_factory;

    // Internal hooks for child leaves/blocks
    void notify_hover(const std::string &url);
    void handle_link_click(DomNode *anchor_node, const std::string &url, bool new_tab);
    bool dispatch_dom_event(DomNode *node, const std::string &type);
    void submit_form(DomNode *form_node);
    void notify_context_menu(const ContextHit &hit);
    void request_reflow();

    // Widget overrides
    bool mouse_enter_event(const nanogui::Vector2i &p, bool enter) override;
    bool mouse_button_event(const nanogui::Vector2i &p, int button, bool down, int mods) override;
    bool focus_event(bool focused) override { (void)focused; return false; }
    void draw(NVGcontext *ctx) override;
    nanogui::Vector2i preferred_size(NVGcontext *ctx) const override;
    nanogui::Vector2i preferred_size_for_width(NVGcontext *ctx, int avail_w) const override;

    std::string debug_summary() const;

private:
    DomDocument *m_doc = nullptr;
    NVGcolor     m_text_color = nvgRGB(20, 20, 25);
    NVGcolor     m_meta_color = nvgRGB(100, 110, 125);
    NVGcolor     m_base_bg    = nvgRGB(255, 255, 255);
    NVGcolor     m_page_bg    = nvgRGB(255, 255, 255);
    std::string  m_last_hover_url;
    bool         m_reflow_pending = false;
    int          m_reflow_budget = 6;
    int          m_reflow_last_w = -1;
};

} // namespace ft
