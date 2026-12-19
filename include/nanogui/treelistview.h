/*
    nanogui/treelistview.h -- Virtualized tree / list view

    NanoGUI was developed by Wenzel Jakob <wenzel.jakob@epfl.ch>.
    The widget drawing code is based on the NanoVG demo application
    by Mikko Mononen.

    All rights reserved. Use of this source code is governed by a
    BSD-style license that can be found in the LICENSE.txt file.
*/
/**
 * \file nanogui/treelistview.h
 *
 * \brief A virtualized, keyboard-driven tree view that is also a flat list.
 *
 * TreeListView draws its rows itself.  It creates no child widgets, so
 * drawing costs the same for 20 rows or 200,000.  A list is a tree whose
 * items have no children, and then the view leaves no room for expander
 * arrows.
 *
 * Features:
 *  - Expand and collapse, with lazy children (TreeItem::lazy plus the
 *    expand callback).
 *  - Section headers: unindented group titles that collapse when clicked,
 *    like a sidebar.
 *  - Selection modes None, Single and Multiple (Ctrl/Cmd-click,
 *    Shift-click, Shift+arrows, Ctrl/Cmd+A).
 *  - Keyboard:
 *     - Up/Down, Home/End, PageUp/PageDown to move.
 *     - Left/Right to collapse and expand, or go to the parent or first child.
 *     - Enter to activate, Space to toggle, '*' to expand a whole subtree.
 *     - Type-ahead search.
 *  - Filtering: matching items and their ancestors stay visible, with the
 *    match highlighted.
 *  - Each item can have an icon or emoji, a second detail line (that row
 *    is taller), a
 *    right-aligned badge, and bold text.
 *  - Long text ends in an ellipsis.  Optional indent guides and alternating
 *    row shading.
 *  - Inertial scrolling and a draggable overlay scrollbar.
 *  - Colors come from the Theme, so light and dark mode are automatic.
 *  - A custom item-drawing hook.
 *  - Optional checkboxes, two- or tri-state (a branch shows Partial when its
 *    children differ, and checking it checks the subtree).
 *  - Images of your own (PNG, JPEG, ...) as row icons, optionally round.
 *  - Optional drag and drop through Screen::start_drag: reordering and
 *    re-parenting within the view (with a validator), dragging rows out to
 *    other widgets, and accepting drops from them or from the desktop.
 *
 * \code
 *     auto *tree = new TreeListView(parent);
 *     TreeItem *sec = tree->add_section("Customers");
 *     TreeItem *grp = tree->add_item(sec, "Active", FA_USERS);
 *     tree->add_item(grp, "Jane Doe", FA_USER)->detail = "2024 Accord";
 *     tree->set_selection_callback([](TreeItem *it) { ... });
 * \endcode
 */

#pragma once

#include <nanogui/widget.h>
#include <nanogui/dragdrop.h>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

NAMESPACE_BEGIN(nanogui)

class TreeListView;

/// Checkbox state of a TreeItem (see TreeListView::set_checkable).
enum class CheckState { Unchecked, Checked, Partial };

/**
 * \class TreeItem treelistview.h nanogui/treelistview.h
 *
 * \brief One node of a TreeListView.  The view owns its items.
 *
 * The content fields are public; after changing them on an item that is
 * already in the view, call TreeListView::refresh().  Structure (children,
 * expansion, selection) changes only through TreeListView methods.
 */
class NANOGUI_EXPORT TreeItem {
public:
    /* ---- content ---- */
    std::string text;           ///< Main label
    std::string detail;         ///< Optional second line (muted); makes rows two lines tall
    std::string badge;          ///< Optional right-aligned pill (a count, a status)
    int icon = 0;               ///< FontAwesome codepoint (0 = none)
    std::string glyph;          ///< UTF-8 emoji / symbol, drawn when icon == 0
    Color icon_color = Color(0, 0, 0, 0);  ///< Alpha 0 = the theme's muted text color
    int image = 0;              ///< NanoVG image handle, drawn instead of icon/glyph
                                ///< (TreeListView::load_image makes one the view owns)
    bool image_circle = false;  ///< Clip the image to a circle (avatars)
    bool bold = false;          ///< Draw the label in bold
    bool selectable = true;     ///< Clicks and keys skip unselectable items
    bool lazy = false;          ///< Show an expander before children exist (fill them
                                ///< from the expand callback; clear this if none come)
    bool checkable = true;      ///< Has a checkbox when the view is checkable
    bool draggable = true;      ///< Can be dragged when the view allows dragging
    bool accepts_drops = false; ///< Rows can be dropped into it even when it has
                                ///< no children (branches always accept)

    /* ---- application data ---- */
    int64_t id = 0;             ///< Free for the application (see TreeListView::find_item)
    void *user_data = nullptr;  ///< Free for the application; never owned

    /* ---- structure (read only) ---- */
    TreeItem *parent() const { return m_parent; }
    size_t child_count() const { return m_children.size(); }
    TreeItem *child(size_t i) const { return m_children[i].get(); }
    int index_in_parent() const;
    bool has_children() const { return !m_children.empty() || lazy; }
    bool expanded() const { return m_expanded; }
    bool selected() const { return m_selected; }
    CheckState check_state() const { return m_check; }
    bool checked() const { return m_check == CheckState::Checked; }
    bool is_section() const { return m_section; }
    /// Number of non-section ancestors (indent level); top-level items are 0.
    int depth() const;
    /// True if \p ancestor is this item or one of its ancestors.
    bool is_descendant_of(const TreeItem *ancestor) const;

private:
    friend class TreeListView;
    TreeItem *m_parent = nullptr;
    std::vector<std::unique_ptr<TreeItem>> m_children;
    bool m_expanded = false;
    bool m_selected = false;
    bool m_section = false;
    CheckState m_check = CheckState::Unchecked;
};

/**
 * \class TreeListView treelistview.h nanogui/treelistview.h
 *
 * \brief Virtualized tree / list view.  See the file documentation.
 */
class NANOGUI_EXPORT TreeListView : public WidgetCRTP<TreeListView> {
public:
    enum class SelectionMode { None, Single, Multiple };
    /// Where a drop lands relative to the row under the pointer.
    enum class DropPosition { Before, After, Into };

    /// MIME type of rows dragged out of a TreeListView.  DragData::object
    /// holds a std::vector<TreeItem *> of them (top-most only, tree order),
    /// and "text/plain" their labels, one per line.
    static constexpr const char *DragMimeType = "application/x-nanogui-treeitems";

    /// Geometry and state of one row, handed to a custom item drawer.
    struct RowInfo {
        float x, y, w, h;       ///< Content rect: after the expander and icon
        bool selected;
        bool focused;           ///< The view has keyboard focus
        bool hovered;
        bool current;           ///< The keyboard cursor row
        Color text_color;       ///< What the default drawer would use
    };
    /// Draws the content of a row (label, detail, badge).  Return false to
    /// let the default drawing run as well.
    using ItemDrawer = std::function<bool(NVGcontext *, const TreeItem &, const RowInfo &)>;

    TreeListView(Widget *parent);
    ~TreeListView() override;

    /* ------------------------------------------------------------------ */
    /* Structure                                                          */
    /* ------------------------------------------------------------------ */

    /// The invisible root; its children are the top-level rows.
    TreeItem *root() { return &m_root; }
    /// Append a child to \p parent (nullptr = top level).
    TreeItem *add_item(TreeItem *parent, const std::string &text, int icon = 0);
    /// Insert a child of \p parent at \p index (clamped).
    TreeItem *insert_item(TreeItem *parent, size_t index, const std::string &text, int icon = 0);
    /// Append a section header: a title row whose children are not indented.
    /// Sections start expanded; clicking one collapses it.  nullptr = top level.
    TreeItem *add_section(const std::string &title, TreeItem *parent = nullptr);
    /// Delete \p item and its subtree.  If the current item goes with it,
    /// the row that takes its place becomes current (no callback).
    void remove_item(TreeItem *item);
    /// Delete every child of \p item (nullptr = everything).
    void clear_children(TreeItem *item);
    /// Delete every item.
    void clear() { clear_children(nullptr); }
    /// Move \p item under \p new_parent (nullptr = top level) at \p index
    /// (-1 = at the end).  Ignored if it would put an item inside itself.
    void move_item(TreeItem *item, TreeItem *new_parent, int index = -1);
    /// Stable-sort the children of \p parent (nullptr = top level).
    void sort_children(TreeItem *parent,
                       const std::function<bool(const TreeItem &, const TreeItem &)> &less,
                       bool recursive = false);
    /// Call after changing an item's content fields (text, detail, lazy, ...).
    void refresh();

    /// First item with this id, in tree order (depth-first).
    TreeItem *find_item(int64_t id) const;
    /// First item for which \p pred is true, in tree order.
    TreeItem *find_item(const std::function<bool(const TreeItem &)> &pred) const;
    /// Calls \p fn on every item in tree order; return false from it to stop.
    void for_each(const std::function<bool(TreeItem &)> &fn) const;

    /* ------------------------------------------------------------------ */
    /* Expansion                                                          */
    /* ------------------------------------------------------------------ */

    void set_expanded(TreeItem *item, bool expanded);
    void toggle_expanded(TreeItem *item) { set_expanded(item, !item->expanded()); }
    /// Expand \p item and everything below it (nullptr = the whole tree).
    void expand_all(TreeItem *item = nullptr);
    /// Collapse \p item and everything below it (nullptr = the whole tree).
    /// Sections stay open.
    void collapse_all(TreeItem *item = nullptr);
    /// Expand every ancestor of \p item and scroll it into view.
    void ensure_visible(TreeItem *item);

    /* ------------------------------------------------------------------ */
    /* Selection                                                          */
    /* ------------------------------------------------------------------ */

    SelectionMode selection_mode() const { return m_selection_mode; }
    void set_selection_mode(SelectionMode mode);

    /// The keyboard cursor; in Single mode, the selected item.
    TreeItem *current_item() const { return m_current; }
    /// Selected items in tree order.
    std::vector<TreeItem *> selected_items() const;
    size_t selection_count() const { return m_selection_count; }
    /// Make \p item the only selected item (nullptr = clear the selection) and
    /// show it.  Fires the selection callback only if \p notify is true.
    void select(TreeItem *item, bool notify = false);
    /// Add or remove \p item from the selection (Multiple mode).
    void set_selected(TreeItem *item, bool selected, bool notify = false);
    void clear_selection(bool notify = false);
    void select_all(bool notify = false);

    /* ------------------------------------------------------------------ */
    /* Checkboxes                                                         */
    /* ------------------------------------------------------------------ */

    /// Draw a checkbox on every checkable item (sections never have one).
    void set_checkable(bool v) { m_checkable = v; redraw(); }
    bool checkable() const { return m_checkable; }
    /// Tri-state (the default): setting a branch sets its whole subtree, and
    /// a branch is Checked, Unchecked or Partial from its children.  Off,
    /// every checkbox is independent.
    void set_tristate(bool v) { m_tristate = v; }
    bool tristate() const { return m_tristate; }
    /// Set a state (Partial is only meaningful without tri-state).
    void set_check_state(TreeItem *item, CheckState state, bool notify = false);
    void set_checked(TreeItem *item, bool checked, bool notify = false) {
        set_check_state(item, checked ? CheckState::Checked : CheckState::Unchecked, notify);
    }
    /// Checked items in tree order (Partial ones too if asked).
    std::vector<TreeItem *> checked_items(bool include_partial = false) const;
    /// The user toggled a checkbox (click or Space).  Fires once per toggled
    /// item, after tri-state propagation.
    void set_check_callback(std::function<void(TreeItem *, CheckState)> cb) { m_on_check = std::move(cb); }

    /* ------------------------------------------------------------------ */
    /* Images                                                             */
    /* ------------------------------------------------------------------ */

    /// Load an image file for TreeItem::image.  Cached by path and freed with
    /// the view.  0 if it cannot be loaded.
    int load_image(const std::string &path);
    /// Same, from encoded bytes (PNG, JPEG, ...) in memory.  Not cached.
    int load_image_memory(const unsigned char *data, size_t size);

    /* ------------------------------------------------------------------ */
    /* Drag and drop                                                      */
    /* ------------------------------------------------------------------ */

    /// Rows can be dragged out (to other widgets that accept DragMimeType or
    /// "text/plain").  Off by default.
    void set_drag_enabled(bool v) { m_drag_enabled = v; }
    bool drag_enabled() const { return m_drag_enabled; }
    /// Rows can be dragged to a new place in this view: between rows, or
    /// into a branch (or an item with accepts_drops).  Implies dragging.
    void set_reorderable(bool v) { m_reorderable = v; if (v) m_drag_enabled = true; }
    bool reorderable() const { return m_reorderable; }
    /// Veto a move: \p items would go under \p parent (root() for the top
    /// level) at child \p index.
    void set_move_validator(std::function<bool(const std::vector<TreeItem *> &items,
                                               TreeItem *parent, int index)> fn) {
        m_can_move = std::move(fn);
    }
    /// Rows were moved by drag and drop.
    void set_move_callback(std::function<void(const std::vector<TreeItem *> &items,
                                              TreeItem *parent)> cb) {
        m_on_move = std::move(cb);
    }
    /// Add formats to (or veto, by returning false) a drag of \p items.
    void set_drag_data_callback(std::function<bool(const std::vector<TreeItem *> &items,
                                                   DragData &data)> cb) {
        m_on_drag_data = std::move(cb);
    }
    /// Accept a drop from another widget or the desktop.  \p target is the
    /// row under the pointer (nullptr below the last row).
    void set_drop_validator(std::function<bool(const DragEvent &e, TreeItem *target,
                                               DropPosition pos)> fn) {
        m_can_drop = std::move(fn);
    }
    /// Perform a drop the validator accepted.
    void set_drop_callback(std::function<void(const DragEvent &e, TreeItem *target,
                                              DropPosition pos)> cb) {
        m_on_drop = std::move(cb);
    }

    /* ------------------------------------------------------------------ */
    /* Filtering                                                          */
    /* ------------------------------------------------------------------ */

    /// Show only items that match \p text (case-insensitive substring of
    /// text or detail), plus their ancestors.  Empty shows everything.
    void set_filter(const std::string &text);
    const std::string &filter() const { return m_filter; }
    /// Replace the default matching rule.  \p needle is the filter, lowercased.
    void set_filter_function(std::function<bool(const TreeItem &, const std::string &needle)> fn);

    /* ------------------------------------------------------------------ */
    /* Appearance                                                         */
    /* ------------------------------------------------------------------ */

    /// Row height in pixels for every row; 0 (the default) derives it from
    /// the font size, taller for items with a detail line.
    void set_row_height(int h) { m_row_height = h; refresh(); }
    int row_height() const;
    /// Indent per level in pixels; 0 = derived from the font size.
    void set_indent(int px) { m_indent = px; }
    void set_show_guides(bool v) { m_show_guides = v; }
    bool show_guides() const { return m_show_guides; }
    void set_alternating_rows(bool v) { m_alternating = v; }
    bool alternating_rows() const { return m_alternating; }
    /// Fill behind the rows; alpha 0 (the default) draws nothing.
    void set_background_color(const Color &c) { m_background = c; }
    const Color &background_color() const { return m_background; }
    /// Shown centered when there are no rows.
    void set_empty_text(const std::string &s) { m_empty_text = s; }
    /// Shown instead of empty_text when a filter hides every row.
    void set_no_match_text(const std::string &s) { m_no_match_text = s; }
    /// Rows to ask for in preferred_size(); 0 = every row.
    void set_visible_rows(int n) { m_visible_rows = n; }
    void set_item_drawer(ItemDrawer d) { m_item_drawer = std::move(d); }

    /* ------------------------------------------------------------------ */
    /* Callbacks                                                          */
    /* ------------------------------------------------------------------ */

    /// The user changed the selection or moved the cursor.  The argument is
    /// the current item (nullptr when the selection was cleared).
    void set_selection_callback(std::function<void(TreeItem *)> cb) { m_on_select = std::move(cb); }
    /// Enter, or a double-click on a leaf.
    void set_activate_callback(std::function<void(TreeItem *)> cb) { m_on_activate = std::move(cb); }
    /// An item was expanded or collapsed through set_expanded() (clicks and
    /// keys included; expand_all/collapse_all do not report).  A lazy item
    /// can add its children here.
    void set_expand_callback(std::function<void(TreeItem *, bool)> cb) { m_on_expand = std::move(cb); }
    /// Right-click.  The row is selected first unless it is already part of
    /// a multiple selection.  \p item is nullptr on empty space; the point is
    /// in screen coordinates.
    void set_context_menu_callback(std::function<void(TreeItem *, const Vector2i &)> cb) {
        m_on_context_menu = std::move(cb);
    }

    /* ------------------------------------------------------------------ */
    /* Rows and scrolling                                                 */
    /* ------------------------------------------------------------------ */

    /// Number of visible (laid out) rows.
    int row_count() const;
    /// Item at visible row \p row, or nullptr.
    TreeItem *item_at_row(int row) const;
    /// Visible row of \p item, or -1.
    int row_of(const TreeItem *item) const;
    /// Item under a point in parent coordinates (as mouse events get them).
    TreeItem *item_at(const Vector2i &p) const;
    float scroll_offset() const { return m_scroll; }
    void set_scroll_offset(float px);
    void scroll_to_item(const TreeItem *item);

    /* ------------------------------------------------------------------ */
    /* Widget                                                             */
    /* ------------------------------------------------------------------ */

    Vector2i preferred_size(NVGcontext *ctx) const override;
    void draw(NVGcontext *ctx) override;
    bool mouse_button_event(const Vector2i &p, int button, bool down, int modifiers) override;
    bool mouse_motion_event(const Vector2i &p, const Vector2i &rel, int button, int modifiers) override;
    bool mouse_drag_event(const Vector2i &p, const Vector2i &rel, int button, int modifiers) override;
    bool mouse_enter_event(const Vector2i &p, bool enter) override;
    bool scroll_event(const Vector2i &p, const Vector2f &rel) override;
    bool keyboard_event(int key, int scancode, int action, int modifiers) override;
    bool keyboard_character_event(unsigned int codepoint) override;
    bool focus_event(bool focused) override;
    bool drag_motion_event(const Vector2i &p, DragEvent &e) override;
    void drag_leave_event() override;
    void drag_finished(DropAction action) override;
    bool drag_drop_event(const Vector2i &p, DragEvent &e) override;

protected:
    struct Row {
        TreeItem *item;
        int depth;
        bool open;      ///< The following rows are its children
        int match;      ///< Byte offset of the filter match in text, or -1
        int detail_match; ///< ... in detail, or -1
        float y;        ///< Top, in content coordinates
    };

    void invalidate_rows() { m_rows_dirty = true; redraw(); }
    void ensure_rows() const;
    void redraw();

    float row_h() const { return (float) row_height(); }
    int detail_row_height() const;
    int section_height() const;
    float item_height(const TreeItem *it) const;
    float row_top(int row) const;
    float row_h_of(int row) const;
    float content_h() const;
    float max_scroll() const { return std::max(0.0f, content_h() - (float) m_size.y()); }
    int row_at_local(float y) const;      ///< y in content coordinates
    int row_at_y(int y) const;            ///< y in parent coordinates
    bool scrollable() const { return content_h() > (float) m_size.y(); }
    float indent_px() const;
    float expander_w() const;
    float row_x(int depth) const;          ///< x of a row's expander, local
    bool on_expander(const Row &r, int local_x) const;
    float checkbox_w() const;
    bool has_checkbox(const TreeItem *it) const;
    bool on_checkbox(const Row &r, int local_x) const;

    /* checkboxes */
    void toggle_check(TreeItem *it);
    void set_subtree_check(TreeItem *it, CheckState s);
    void update_ancestor_checks(TreeItem *it);
    void draw_checkbox(NVGcontext *ctx, float x, float cy, float s, CheckState st, bool strong) const;

    /* drag and drop */
    struct DropTarget {
        bool valid = false;
        TreeItem *target = nullptr;   ///< row under the pointer
        DropPosition pos = DropPosition::After;
        TreeItem *parent = nullptr;   ///< resolved insertion point
        int index = 0;
    };
    DropTarget drop_target_at(const Vector2i &p) const;
    void begin_row_drag();
    std::vector<TreeItem *> drag_items() const;
    bool can_move_here(const std::vector<TreeItem *> &items, const DropTarget &t) const;
    void drag_autoscroll(const Vector2i &p, DragEvent &e);
    void draw_drop_indicator(NVGcontext *ctx);

    /* scrollbar */
    float thumb_h() const;
    void thumb_rect(float &x, float &y, float &w, float &h) const;
    bool over_scrollbar(const Vector2i &p) const;

    /* selection internals */
    void set_sel(TreeItem *it, bool s);
    void clear_sel();
    void select_only(TreeItem *it);
    void select_range(int from_row, int to_row);
    void move_cursor(int row, int modifiers);
    void notify_selection();
    void activate(TreeItem *it);
    int next_selectable(int row, int dir) const;
    void detach_state(TreeItem *subtree);
    void reveal_current();
    void update_hover(const Vector2i &p);

    void draw_row(NVGcontext *ctx, int idx, float y);
    void draw_match(NVGcontext *ctx, const std::string &shown, int at, float x, float cy,
                    float size, bool strong, const Color &fg) const;
    void draw_expander(NVGcontext *ctx, float cx, float cy, float s, bool open, const Color &c) const;
    void draw_scrollbar(NVGcontext *ctx);

    /* ---- data ---- */
    TreeItem m_root;
    mutable std::vector<Row> m_rows;
    mutable bool m_rows_dirty = true;
    mutable bool m_has_branches = false;
    mutable float m_total_h = 0.0f;
    mutable int m_layout_key = -1;        ///< Font size / row height the offsets were built for
    std::string m_filter, m_filter_lc;
    std::function<bool(const TreeItem &, const std::string &)> m_filter_fn;

    /* ---- selection ---- */
    SelectionMode m_selection_mode = SelectionMode::Single;
    TreeItem *m_current = nullptr;
    TreeItem *m_anchor = nullptr;
    size_t m_selection_count = 0;

    /* ---- interaction ---- */
    int m_hover_row = -1;
    Vector2i m_mouse = Vector2i(0, 0);
    bool m_mouse_inside = false;
    bool m_hover_expander = false;
    TreeItem *m_press_item = nullptr;
    Vector2i m_press_pos = Vector2i(0, 0);
    bool m_press_deferred = false;     ///< Select-only on release, if no drag starts
    double m_last_click_time = 0.0;
    TreeItem *m_last_click_item = nullptr;
    std::string m_typeahead;
    double m_typeahead_time = 0.0;
    const TreeItem *m_pending_show = nullptr;

    /* ---- scrolling ---- */
    float m_scroll = 0.0f;
    float m_vel = 0.0f;
    double m_last_t = 0.0;
    bool m_sb_drag = false;
    float m_sb_drag_start = 0.0f;
    float m_sb_drag_origin = 0.0f;
    bool m_sb_hover = false;

    /* ---- appearance ---- */
    int m_row_height = 0;
    int m_indent = 0;
    int m_visible_rows = 10;
    bool m_show_guides = true;
    bool m_alternating = false;
    Color m_background = Color(0, 0, 0, 0);
    std::string m_empty_text;
    std::string m_no_match_text = "No matches";
    ItemDrawer m_item_drawer;

    /* ---- checkboxes, images, drag and drop ---- */
    bool m_checkable = false;
    bool m_tristate = true;
    bool m_drag_enabled = false;
    bool m_reorderable = false;
    bool m_dragging_rows = false;      ///< A drag started here is running
    DropTarget m_drop;                 ///< Indicator while something is dragged over
    double m_autoscroll_t = 0.0;
    NVGcontext *m_image_ctx = nullptr;
    std::vector<std::pair<std::string, int>> m_images;   ///< Owned; path ("" = memory)

    /* ---- callbacks ---- */
    std::function<void(TreeItem *)> m_on_select;
    std::function<void(TreeItem *)> m_on_activate;
    std::function<void(TreeItem *, bool)> m_on_expand;
    std::function<void(TreeItem *, const Vector2i &)> m_on_context_menu;
    std::function<void(TreeItem *, CheckState)> m_on_check;
    std::function<bool(const std::vector<TreeItem *> &, TreeItem *, int)> m_can_move;
    std::function<void(const std::vector<TreeItem *> &, TreeItem *)> m_on_move;
    std::function<bool(const std::vector<TreeItem *> &, DragData &)> m_on_drag_data;
    std::function<bool(const DragEvent &, TreeItem *, DropPosition)> m_can_drop;
    std::function<void(const DragEvent &, TreeItem *, DropPosition)> m_on_drop;
};

NAMESPACE_END(nanogui)
