/*
    nanogui/toolpalette.h -- Photoshop/Illustrator-style tool palette

    A ToolPalette is a small floating window of tool slots. Each slot shows
    one tool; a slot can hold several variants ("extended tools", e.g. the
    brush / pencil / eraser family). A small triangle in the slot's corner
    marks one that has variants. To pick a variant:

      * press and hold the slot (or right-click it) to open the flyout, then
        release over a variant, or click one;
      * Alt+click the slot to cycle to its next variant;
      * press the tool's shortcut key, or Shift+key to cycle variants that
        share it (forward keys from Screen::keyboard_event via
        handle_shortcut()).

        auto *pal = new ToolPalette(screen);
        int sel   = pal->add_tool(ID_SELECT, "Select", FA_MOUSE_POINTER, 'V');
        int brush = pal->add_tool(ID_BRUSH,  "Brush",  FA_PAINT_BRUSH,   'B');
        pal->add_tool(ID_PENCIL, "Pencil", FA_PENCIL_ALT, 'B', brush);   // variant
        pal->add_separator();
        pal->add_image_tool(ID_STAMP, "Stamp", "icons/stamp.png", 'S');
        pal->set_tool_callback([](int id) { ... });

    Icons are FontAwesome glyphs or images (PNG paths loaded lazily and
    owned by the palette, drawn in their own colours or as theme-tinted
    templates -- see ToolbarButton::ImageMode).

    The palette sizes itself from its content; it is not resizable. The
    grip strip at the top drags it; its chevron toggles one/two columns.
    Dropped near the left or right edge of the dock area (the screen, minus
    set_dock_insets()) it docks there, flush to the edge, and follows the
    edge when the screen resizes. Dragging it away floats it again.

    All rights reserved. Use of this source code is governed by a
    BSD-style license that can be found in the LICENSE.txt file.
*/
#pragma once

#include <nanogui/toolbar.h>
#include <nanogui/window.h>

#include <functional>
#include <string>
#include <vector>

NAMESPACE_BEGIN(nanogui)

class ToolFlyout;

class NANOGUI_EXPORT ToolPalette : public Window {
public:
    using ImageMode = ToolbarButton::ImageMode;

    enum class Dock { Floating, Left, Right };

    struct Tool {
        int id = 0;
        std::string name;
        int glyph = 0;              ///< FontAwesome codepoint, or 0
        std::string image_path;     ///< PNG path, or empty
        int image = 0;              ///< loaded NVG image (owned by the palette)
        ImageMode mode = ImageMode::Original;
        int shortcut = 0;           ///< uppercase letter / GLFW key, or 0
        bool enabled = true;
    };

    explicit ToolPalette(Widget *parent, const std::string &title = "Tools");
    ~ToolPalette();

    /// Adds a glyph tool. With \p slot < 0 it starts a new slot; otherwise it
    /// becomes another variant of that slot. Returns the slot index.
    int add_tool(int id, const std::string &name, int glyph, int shortcut = 0, int slot = -1);
    /// As add_tool(), with an image file for the icon.
    int add_image_tool(int id, const std::string &name, const std::string &image_path,
                       int shortcut = 0, int slot = -1,
                       ImageMode mode = ImageMode::Original);
    /// Starts a new row after a thin rule.
    void add_separator();
    /// Removes every tool.
    void clear();

    /// The selected tool's id (0 before anything is selected).
    int current_tool() const { return m_current; }
    /// Selects the tool and shows it in its slot. Fires the callback when
    /// \p notify is set. Returns false for an unknown or disabled id.
    bool select_tool(int id, bool notify = true);
    /// Fired with the tool id whenever the selection changes by user action.
    void set_tool_callback(const std::function<void(int)> &cb) { m_callback = cb; }

    void set_tool_enabled(int id, bool enabled);
    const Tool *tool(int id) const;

    /// Handles a tool shortcut (key = GLFW key code, letters are 'A'..'Z').
    /// Call from Screen::keyboard_event when no text field has focus.
    bool handle_shortcut(int key, int modifiers);

    /// Columns of slots: 1 (default) or 2.
    void set_columns(int columns);
    int columns() const { return m_columns; }
    /// Edge of a slot in pixels (default 34); icons are about half of it.
    void set_cell_size(int px);
    int cell_size() const { return m_cell; }
    /// Seconds a press must be held to open the flyout (default 0.35).
    void set_hold_delay(double seconds) { m_hold_delay = seconds; }

    /// Docking: margins between the screen edges and the dock area, e.g.
    /// the width of a side panel or the height of a toolbar.
    void set_dock_insets(int left, int top, int right, int bottom);
    void set_dock(Dock dock);
    Dock dock() const { return m_dock; }
    /// Turn edge docking on or off (default on).
    void set_dockable(bool dockable) { m_dockable = dockable; }
    /// Fired after the palette docks, undocks or changes sides.
    void set_dock_callback(const std::function<void(Dock)> &cb) { m_dock_callback = cb; }

    Vector2i preferred_size(NVGcontext *ctx) const override;
    void perform_layout(NVGcontext *ctx) override;
    void draw(NVGcontext *ctx) override;
    bool mouse_button_event(const Vector2i &p, int button, bool down, int modifiers) override;
    bool mouse_drag_event(const Vector2i &p, const Vector2i &rel, int button, int modifiers) override;
    bool mouse_motion_event(const Vector2i &p, const Vector2i &rel, int button, int modifiers) override;
    bool mouse_enter_event(const Vector2i &p, bool enter) override;
    bool keyboard_event(int key, int scancode, int action, int modifiers) override;
    bool consumes_external_drag_release() const override { return true; }

private:
    friend class ToolFlyout;

    struct Slot {
        std::vector<Tool> tools;
        int shown = 0;          ///< variant drawn in the slot
    };
    struct Cell {
        int slot;               ///< -1 for a separator
        Vector2i pos, size;     ///< relative to the palette
    };

    void relayout();
    int header_height() const;
    int slot_at(const Vector2i &local) const;
    bool over_chevron(const Vector2i &local) const;
    void find(int id, int &slot, int &variant) const;
    void choose(int slot, int variant, bool notify);
    void open_flyout(int slot);
    void close_flyout();
    void load_images(NVGcontext *ctx);
    void draw_icon(NVGcontext *ctx, const Tool &t, float cx, float cy, float size,
                   const Color &tint) const;
    void update_tooltip(int slot);
    Vector2i dock_area_pos() const;
    Vector2i dock_area_size() const;
    Dock dock_candidate() const;
    Vector2i docked_position(Dock d) const;

    std::vector<Slot> m_slots;
    std::vector<int> m_breaks;          ///< slot indices preceded by a separator
    std::vector<Cell> m_cells;
    Vector2i m_content_size{0, 0};

    int m_current = 0;
    int m_columns = 1;
    int m_cell = 34;
    int m_hover = -1;
    bool m_hover_chevron = false;

    /* Press state */
    int m_press_slot = -1;
    double m_press_time = 0;
    bool m_hold_pending = false;
    bool m_moving = false;
    Vector2i m_move_offset{0, 0};
    double m_hold_delay = 0.35;

    ToolFlyout *m_flyout = nullptr;
    int m_flyout_slot = -1;

    /* Docking */
    bool m_dockable = true;
    Dock m_dock = Dock::Floating;
    int m_inset_l = 0, m_inset_t = 0, m_inset_r = 0, m_inset_b = 0;
    std::function<void(Dock)> m_dock_callback;

    NVGcontext *m_image_ctx = nullptr;
    std::function<void(int)> m_callback;
};

NAMESPACE_END(nanogui)
