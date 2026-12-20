/*
    nanogui/toolbar.h -- unified icon toolbar (FontAwesome glyphs or PNGs)

    A Toolbar is a fixed-height bar of icon buttons arranged in clusters:

        auto *tb = new Toolbar(window);              // 44 px tall
        auto *edit = tb->add_group();
        edit->add_button(FA_UNDO, "Undo")->set_callback(...);
        edit->add_button("resources/icons/redo.png", "Redo",
                         ToolbarButton::ImageMode::Template);
        tb->add_flex_spacer();                        // push the rest right
        new TextBox(tb);                              // any widget works

    Grouping reads from whitespace alone: buttons sit tight inside a
    ToolbarGroup and the bar puts a wider gap between groups. Buttons are
    transparent until hovered, pressed or toggled on.

    Icons are either FontAwesome codepoints (FA_* from nanogui/icons.h) or
    images. An image can be a PNG path (loaded lazily, with mipmaps, and
    owned by the button) or an NVG image handle the caller owns. Images draw
    in one of two modes:

      * Original  - full colour, as the file looks (dimmed when disabled).
      * Template  - only the shape is kept and it is painted in the theme's
                    icon colour (the accent colour when toggled on), so one
                    monochrome PNG works on light and dark themes, like a
                    font glyph.

    When the bar is too narrow, trailing groups move into an overflow menu
    behind a chevron (set_overflow_menu(false) clips them instead). Widgets
    that are not groups, such as a search box after a flex spacer, always
    stay on the bar.

    Labels under the icons (Toolbar::set_show_labels) use each button's
    label, falling back to its tooltip.

    All rights reserved. Use of this source code is governed by a
    BSD-style license that can be found in the LICENSE.txt file.
*/
#pragma once

#include <nanogui/button.h>
#include <nanogui/widget.h>

#include <string>
#include <vector>

NAMESPACE_BEGIN(nanogui)

class Toolbar;
class ToolbarGroup;
class ToolbarOverflow;

/// An icon button for toolbars: a FontAwesome glyph or an image, with an
/// optional label under it. It is a Button, so callbacks, the ToggleButton
/// and RadioButton flags, tooltips and keyboard activation all work as usual.
class NANOGUI_EXPORT ToolbarButton : public Button {
public:
    enum class ImageMode {
        Original, ///< Draw the image in its own colours.
        Template  ///< Keep only the shape; paint it in the icon colour.
    };

    /// A FontAwesome glyph button.
    ToolbarButton(Widget *parent, int icon, const std::string &tooltip = "");
    /// A button showing the PNG (or JPEG...) at \p path. The file is loaded
    /// on first draw and freed with the button.
    ToolbarButton(Widget *parent, const std::string &image_path,
               const std::string &tooltip = "",
               ImageMode mode = ImageMode::Original);
    ~ToolbarButton();

    /// Show the PNG at \p path (loaded lazily, owned by this button).
    void set_image_path(const std::string &path, ImageMode mode = ImageMode::Original);
    /// Show an NVG image the caller owns and keeps alive. For Template mode
    /// the image's RGB should be white, as load_template_image() produces.
    void set_image(int nvg_image, ImageMode mode = ImageMode::Original);
    /// Switch back to a FontAwesome glyph.
    void set_glyph(int icon);

    int image() const { return m_image; }
    ImageMode image_mode() const { return m_image_mode; }

    /// Icon edge in pixels; -1 (the default) uses the Toolbar's size.
    void set_icon_size(int px);
    int icon_size() const;

    /// Text under the icon when labels are shown. Empty uses the tooltip.
    void set_label(const std::string &label);
    const std::string &label() const { return m_label; }

    /// Override the icon colour (FontAwesome and Template images).
    /// A zero-alpha colour (the default) follows the theme.
    void set_icon_color(const Color &c);

    /// Loads an image for Template mode: RGB becomes white and the shape
    /// goes in alpha. Images without transparency use their darkness as the
    /// shape, so a black glyph on white works too. Returns 0 on failure.
    static int load_template_image(NVGcontext *ctx, const std::string &path);

    /// Clicks press the button without taking keyboard focus, so a text
    /// field keeps its caret (Tab still reaches the button).
    bool mouse_button_event(const Vector2i &p, int button, bool down, int modifiers) override;
    Vector2i preferred_size(NVGcontext *ctx) const override;
    void draw(NVGcontext *ctx) override;

protected:
    Toolbar *toolbar() const;
    bool labels_shown() const;
    std::string shown_label() const;
    void ensure_image(NVGcontext *ctx);
    void release_owned_image();

    int m_image = 0;                 ///< NVG image handle (0 = glyph button)
    bool m_owns_image = false;
    bool m_load_failed = false;
    NVGcontext *m_image_ctx = nullptr;
    std::string m_image_path;
    ImageMode m_image_mode = ImageMode::Original;
    int m_icon_size = -1;
    std::string m_label;
    Color m_icon_color{0, 0, 0, 0};
};

/// A cluster of related buttons with tight spacing and no chrome.
class NANOGUI_EXPORT ToolbarGroup : public Widget {
public:
    explicit ToolbarGroup(Widget *parent);

    /// Adds a FontAwesome glyph button.
    ToolbarButton *add_button(int icon, const std::string &tooltip);
    /// Adds an image button (a PNG path, loaded lazily).
    ToolbarButton *add_button(const std::string &image_path, const std::string &tooltip,
                           ToolbarButton::ImageMode mode = ToolbarButton::ImageMode::Original);
    /// Adds a button for an NVG image the caller owns.
    ToolbarButton *add_image_button(int nvg_image, const std::string &tooltip,
                                 ToolbarButton::ImageMode mode = ToolbarButton::ImageMode::Original);

    /// Makes the group's buttons a radio set: they all become toggles and
    /// pressing one releases the others. Call after adding the buttons.
    void set_exclusive(bool exclusive);
    bool exclusive() const { return m_exclusive; }

    /// Space between buttons inside the group (default 2).
    void set_spacing(int spacing);
    int spacing() const { return m_spacing; }

    Vector2i preferred_size(NVGcontext *ctx) const override;
    void perform_layout(NVGcontext *ctx) override;

private:
    int m_spacing = 2;
    bool m_exclusive = false;
};

/// The bar itself. Lays its children out in a row, centred vertically.
class NANOGUI_EXPORT Toolbar : public Widget {
public:
    explicit Toolbar(Widget *parent, int height = 44);

    /// Starts a new button cluster.
    ToolbarGroup *add_group();
    /// A fixed gap (in addition to the normal gap).
    Widget *add_spacer(int width = 12);
    /// A gap that takes a share of the free width, pushing what follows to
    /// the right. Several flex spacers share by \p grow.
    Widget *add_flex_spacer(float grow = 1.f);
    /// A thin vertical rule between groups.
    Widget *add_separator();

    /// Gap between items (groups, spacers, widgets). Default 12.
    void set_gap(int gap);
    int gap() const { return m_gap; }
    /// Inner padding. Default 10 horizontally, 0 vertically.
    void set_padding(int pad_x, int pad_y);

    /// Default icon edge for buttons in this bar. Default 20.
    void set_icon_size(int px);
    int icon_size() const { return m_icon_size; }

    /// Show text labels under the icons. Raise the bar height to fit
    /// (about 56 px for 20 px icons).
    void set_show_labels(bool show);
    bool show_labels() const { return m_show_labels; }

    /// Paint the menubar-coloured background. Default on.
    void set_draw_background(bool draw);
    /// Draw the hairline along the bottom edge. Default on.
    void set_draw_separator(bool draw);

    /// Move groups that do not fit into a chevron menu. Default on.
    /// Known limitation: hiding a group directly while it is
    /// overflow-hidden resurrects it on the next layout, because
    /// Widget::set_visible() is not virtual and the bar cannot tell a
    /// user hide from its own. Hide groups before they overflow.
    void set_overflow_menu(bool enabled);
    bool overflow_menu() const { return m_overflow_enabled; }

    /// Items currently hidden because the bar is too narrow (groups, plus
    /// any separator they would leave dangling).
    const std::vector<Widget *> &overflowed_items() const { return m_overflowed; }

    Vector2i preferred_size(NVGcontext *ctx) const override;
    void perform_layout(NVGcontext *ctx) override;
    void draw(NVGcontext *ctx) override;

private:
    friend class ToolbarOverflow;
    void rebuild_overflow_menu();

    int m_gap = 12;
    int m_pad_x = 10, m_pad_y = 0;
    int m_icon_size = 20;
    bool m_show_labels = false;
    bool m_draw_background = true;
    bool m_draw_separator = true;
    bool m_overflow_enabled = true;
    ToolbarOverflow *m_overflow = nullptr;
    std::vector<Widget *> m_overflowed;
};

NAMESPACE_END(nanogui)
