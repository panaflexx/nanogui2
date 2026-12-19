/*
    src/treelistview.cpp -- Virtualized tree / list view

    NanoGUI was developed by Wenzel Jakob <wenzel.jakob@epfl.ch>.
    The widget drawing code is based on the NanoVG demo application
    by Mikko Mononen.

    All rights reserved. Use of this source code is governed by a
    BSD-style license that can be found in the LICENSE.txt file.
*/

#include <nanogui/treelistview.h>
#include <nanogui/screen.h>
#include <nanogui/theme.h>
#include <nanogui/opengl.h>
#include <GLFW/glfw3.h>
#include <algorithm>
#include <cmath>

NAMESPACE_BEGIN(nanogui)

namespace {

constexpr float SB_W        = 5.0f;    // overlay scrollbar, idle
constexpr float SB_W_HOVER  = 8.0f;    // ... under the pointer / dragged
constexpr float SB_MARGIN   = 3.0f;
constexpr float SB_MIN      = 28.0f;
constexpr float SB_HIT      = 14.0f;   // grab zone from the right edge
constexpr double DOUBLE_CLICK_S = 0.35;
constexpr double TYPEAHEAD_S    = 1.0;
const char *ELLIPSIS = "\xE2\x80\xA6";

Color with_alpha(const Color &c, float a) { return Color(c.r(), c.g(), c.b(), c.a() * a); }

std::string lower_ascii(const std::string &s) {
    std::string out(s);
    for (char &ch : out)
        if (ch >= 'A' && ch <= 'Z') ch = (char) (ch - 'A' + 'a');
    return out;
}

/* Byte offset of needle (already lowercase) in hay, ASCII case folded. */
int find_ci(const std::string &hay, const std::string &needle) {
    if (needle.empty() || hay.size() < needle.size()) return -1;
    size_t at = lower_ascii(hay).find(needle);
    return at == std::string::npos ? -1 : (int) at;
}

float text_w(NVGcontext *ctx, const char *b, const char *e = nullptr) {
    float bounds[4];
    return nvgTextBounds(ctx, 0, 0, b, e, bounds);
}

/* s cut to fit maxw with a trailing ellipsis (font already set). */
std::string fit_text(NVGcontext *ctx, const std::string &s, float maxw) {
    if (s.empty() || maxw <= 0.0f) return {};
    if (text_w(ctx, s.c_str()) <= maxw) return s;
    const float avail = maxw - text_w(ctx, ELLIPSIS);
    if (avail <= 0.0f) return {};
    thread_local std::vector<NVGglyphPosition> pos;
    pos.resize(s.size());
    const int n = nvgTextGlyphPositions(ctx, 0, 0, s.c_str(), nullptr, pos.data(), (int) pos.size());
    size_t cut = 0;
    for (int i = 0; i < n; ++i) {
        if (pos[i].maxx > avail) break;
        cut = (i + 1 < n) ? (size_t) (pos[i + 1].str - s.c_str()) : s.size();
    }
    while (cut > 0 && s[cut - 1] == ' ') --cut;
    return s.substr(0, cut) + ELLIPSIS;
}

void visit_all(TreeItem *it, const std::function<bool(TreeItem &)> &fn, bool &stop) {
    for (size_t i = 0; i < it->child_count() && !stop; ++i) {
        TreeItem *c = it->child(i);
        if (!fn(*c)) { stop = true; return; }
        visit_all(c, fn, stop);
    }
}

} // namespace

/* ------------------------------------------------------------------------ */
/* TreeItem                                                                 */
/* ------------------------------------------------------------------------ */

int TreeItem::index_in_parent() const {
    if (!m_parent) return -1;
    for (size_t i = 0; i < m_parent->m_children.size(); ++i)
        if (m_parent->m_children[i].get() == this) return (int) i;
    return -1;
}

int TreeItem::depth() const {
    int d = 0;
    for (const TreeItem *p = m_parent; p && p->m_parent; p = p->m_parent)
        if (!p->m_section) ++d;
    return d;
}

bool TreeItem::is_descendant_of(const TreeItem *ancestor) const {
    for (const TreeItem *p = this; p; p = p->m_parent)
        if (p == ancestor) return true;
    return false;
}

/* ------------------------------------------------------------------------ */
/* Construction and structure                                               */
/* ------------------------------------------------------------------------ */

TreeListView::TreeListView(Widget *parent) : WidgetCRTP<TreeListView>(parent) {
    DebugName = (m_parent ? m_parent->DebugName : std::string()) + ",TreeList";
    m_root.m_expanded = true;
    /* Scroll, hover and inertia change every frame: paint in the live pass
       rather than in an ancestor's retained display list. */
    set_live(true);
}

TreeListView::~TreeListView() {
    if (m_image_ctx)
        for (auto &im : m_images)
            if (im.second) nvgDeleteImage(m_image_ctx, im.second);
}

/* ------------------------------------------------------------------------ */
/* Images                                                                   */
/* ------------------------------------------------------------------------ */

int TreeListView::load_image(const std::string &path) {
    for (auto &im : m_images)
        if (!im.first.empty() && im.first == path) return im.second;
    Screen *s = screen();
    if (!s || !s->nvg_context()) return 0;
    m_image_ctx = s->nvg_context();
    /* Mipmaps: row icons are usually a large image shown small. */
    const int img = nvgCreateImage(m_image_ctx, path.c_str(), NVG_IMAGE_GENERATE_MIPMAPS);
    if (img) m_images.emplace_back(path, img);
    return img;
}

int TreeListView::load_image_memory(const unsigned char *data, size_t size) {
    Screen *s = screen();
    if (!s || !s->nvg_context() || !data || size == 0) return 0;
    m_image_ctx = s->nvg_context();
    const int img = nvgCreateImageMem(m_image_ctx, NVG_IMAGE_GENERATE_MIPMAPS,
                                      const_cast<unsigned char *>(data), (int) size);
    if (img) m_images.emplace_back(std::string(), img);
    return img;
}

void TreeListView::redraw() {
    if (Screen *s = screen()) s->redraw();
}

TreeItem *TreeListView::insert_item(TreeItem *parent, size_t index, const std::string &text, int icon) {
    if (!parent) parent = &m_root;
    auto item = std::make_unique<TreeItem>();
    item->text = text;
    item->icon = icon;
    item->m_parent = parent;
    TreeItem *raw = item.get();
    index = std::min(index, parent->m_children.size());
    parent->m_children.insert(parent->m_children.begin() + (ptrdiff_t) index, std::move(item));
    invalidate_rows();
    return raw;
}

TreeItem *TreeListView::add_item(TreeItem *parent, const std::string &text, int icon) {
    return insert_item(parent, (size_t) -1, text, icon);
}

TreeItem *TreeListView::add_section(const std::string &title, TreeItem *parent) {
    TreeItem *s = add_item(parent, title);
    s->m_section = true;
    s->m_expanded = true;
    s->selectable = false;
    return s;
}

void TreeListView::detach_state(TreeItem *subtree) {
    auto inside = [subtree](const TreeItem *it) { return it && it->is_descendant_of(subtree); };
    if (subtree->m_selected) --m_selection_count;
    bool stop = false;
    visit_all(subtree, [this](TreeItem &it) {
        if (it.m_selected) --m_selection_count;
        return true;
    }, stop);
    if (inside(m_current)) m_current = nullptr;
    if (inside(m_anchor)) m_anchor = nullptr;
    if (inside(m_press_item)) m_press_item = nullptr;
    if (inside(m_last_click_item)) m_last_click_item = nullptr;
    if (inside(m_pending_show)) m_pending_show = nullptr;
    m_hover_row = -1;
}

void TreeListView::remove_item(TreeItem *item) {
    if (!item || item == &m_root || !item->m_parent) return;
    const bool lose_current = m_current && m_current->is_descendant_of(item);
    const int row = row_of(item);
    detach_state(item);

    auto &sib = item->m_parent->m_children;
    sib.erase(std::remove_if(sib.begin(), sib.end(),
                             [item](const std::unique_ptr<TreeItem> &p) { return p.get() == item; }),
              sib.end());
    invalidate_rows();

    /* The row that slides into the removed one's place takes over. */
    if (lose_current && row >= 0) {
        const int n = row_count();
        int r = next_selectable(std::min(row, n) - 1, +1);
        if (r < 0) r = next_selectable(std::min(row, n), -1);
        if (r >= 0) {
            m_current = m_anchor = m_rows[r].item;
            if (m_selection_mode != SelectionMode::None && m_selection_count == 0)
                set_sel(m_current, true);
        }
    }
}

void TreeListView::clear_children(TreeItem *item) {
    if (!item) item = &m_root;
    while (!item->m_children.empty()) {
        TreeItem *c = item->m_children.back().get();
        detach_state(c);
        item->m_children.pop_back();
    }
    if (item == &m_root) {
        m_scroll = 0.0f;
        m_vel = 0.0f;
    }
    invalidate_rows();
}

void TreeListView::move_item(TreeItem *item, TreeItem *new_parent, int index) {
    if (!item || item == &m_root || !item->m_parent) return;
    if (!new_parent) new_parent = &m_root;
    if (new_parent->is_descendant_of(item)) return;
    auto &old_sib = item->m_parent->m_children;
    auto it = std::find_if(old_sib.begin(), old_sib.end(),
                           [item](const std::unique_ptr<TreeItem> &p) { return p.get() == item; });
    if (it == old_sib.end()) return;
    std::unique_ptr<TreeItem> owned = std::move(*it);
    old_sib.erase(it);
    auto &sib = new_parent->m_children;
    size_t at = index < 0 ? sib.size() : std::min((size_t) index, sib.size());
    owned->m_parent = new_parent;
    sib.insert(sib.begin() + (ptrdiff_t) at, std::move(owned));
    invalidate_rows();
}

void TreeListView::sort_children(TreeItem *parent,
                                 const std::function<bool(const TreeItem &, const TreeItem &)> &less,
                                 bool recursive) {
    if (!parent) parent = &m_root;
    std::stable_sort(parent->m_children.begin(), parent->m_children.end(),
                     [&less](const std::unique_ptr<TreeItem> &a, const std::unique_ptr<TreeItem> &b) {
                         return less(*a, *b);
                     });
    if (recursive)
        for (auto &c : parent->m_children)
            sort_children(c.get(), less, true);
    invalidate_rows();
}

void TreeListView::refresh() { invalidate_rows(); }

void TreeListView::for_each(const std::function<bool(TreeItem &)> &fn) const {
    bool stop = false;
    visit_all(const_cast<TreeItem *>(&m_root), fn, stop);
}

TreeItem *TreeListView::find_item(const std::function<bool(const TreeItem &)> &pred) const {
    TreeItem *found = nullptr;
    for_each([&](TreeItem &it) {
        if (pred(it)) { found = &it; return false; }
        return true;
    });
    return found;
}

TreeItem *TreeListView::find_item(int64_t id) const {
    return find_item([id](const TreeItem &it) { return it.id == id; });
}

/* ------------------------------------------------------------------------ */
/* Rows                                                                     */
/* ------------------------------------------------------------------------ */

int TreeListView::row_height() const {
    if (m_row_height > 0) return m_row_height;
    return (int) std::round((float) font_size() * 1.8f);
}

int TreeListView::detail_row_height() const {
    if (m_row_height > 0) return m_row_height;
    return (int) std::round((float) font_size() * 2.9f);
}

int TreeListView::section_height() const {
    return std::max(row_height(), (int) std::round((float) font_size() * 2.0f));
}

float TreeListView::item_height(const TreeItem *it) const {
    if (it->m_section) return (float) section_height();
    return (float) (it->detail.empty() ? row_height() : detail_row_height());
}

void TreeListView::ensure_rows() const {
    if (m_rows_dirty) {
        m_rows_dirty = false;
        m_rows.clear();
        const bool filtering = !m_filter_lc.empty();

        /* Pre-order walk.  While filtering every subtree is searched; an item
           stays when it matches or a descendant does. */
        std::function<bool(TreeItem *, int)> visit = [&](TreeItem *it, int depth) -> bool {
            const size_t mark = m_rows.size();
            int match = -1, dmatch = -1;
            bool self = true;
            if (filtering) {
                if (it->m_section) {
                    self = false;
                } else {
                    match = find_ci(it->text, m_filter_lc);
                    dmatch = find_ci(it->detail, m_filter_lc);
                    self = m_filter_fn ? m_filter_fn(*it, m_filter_lc)
                                       : (match >= 0 || dmatch >= 0);
                }
            }
            m_rows.push_back(Row{ it, depth, false, match, dmatch, 0.0f });
            bool any = false;
            if (filtering || it->m_expanded) {
                const int cd = it->m_section ? depth : depth + 1;
                for (auto &c : it->m_children)
                    any |= visit(c.get(), cd);
            }
            if (filtering && !self && !any) {
                m_rows.resize(mark);
                return false;
            }
            m_rows[mark].open = filtering ? any : it->m_expanded;
            return true;
        };
        for (auto &c : m_root.m_children)
            visit(c.get(), 0);

        /* Over the whole tree, so heights and the expander gutter do not
           jump as branches open. */
        m_has_branches = false;
        for_each([this](TreeItem &it) {
            if (!it.m_section && it.has_children()) { m_has_branches = true; return false; }
            return true;
        });
        m_layout_key = -1;   // offsets below
    }

    /* Row offsets depend on the font size and row-height override too. */
    const int key = font_size() * 4096 + m_row_height;
    if (key != m_layout_key) {
        m_layout_key = key;
        float y = 0.0f;
        for (Row &r : m_rows) {
            r.y = y;
            y += item_height(r.item);
        }
        m_total_h = y;
    }
}

int TreeListView::row_count() const {
    ensure_rows();
    return (int) m_rows.size();
}

TreeItem *TreeListView::item_at_row(int row) const {
    ensure_rows();
    return (row >= 0 && row < (int) m_rows.size()) ? m_rows[row].item : nullptr;
}

int TreeListView::row_of(const TreeItem *item) const {
    if (!item) return -1;
    ensure_rows();
    for (size_t i = 0; i < m_rows.size(); ++i)
        if (m_rows[i].item == item) return (int) i;
    return -1;
}

float TreeListView::row_top(int row) const { ensure_rows(); return m_rows[row].y; }

float TreeListView::row_h_of(int row) const { return item_height(m_rows[row].item); }

float TreeListView::content_h() const {
    ensure_rows();
    return m_total_h;
}

int TreeListView::row_at_local(float y) const {
    ensure_rows();
    if (m_rows.empty() || y < 0.0f || y >= m_total_h) return -1;
    auto it = std::upper_bound(m_rows.begin(), m_rows.end(), y,
                               [](float v, const Row &r) { return v < r.y; });
    return (int) (it - m_rows.begin()) - 1;
}

int TreeListView::row_at_y(int y) const {
    return row_at_local((float) (y - m_pos.y()) + m_scroll);
}

TreeItem *TreeListView::item_at(const Vector2i &p) const {
    return item_at_row(row_at_y(p.y()));
}

float TreeListView::indent_px() const {
    return m_indent > 0 ? (float) m_indent : std::round((float) font_size() * 1.15f);
}

float TreeListView::expander_w() const {
    ensure_rows();
    return m_has_branches ? std::round((float) font_size() * 1.15f) : 0.0f;
}

float TreeListView::row_x(int depth) const { return 8.0f + (float) depth * indent_px(); }

float TreeListView::checkbox_w() const {
    return m_checkable ? std::round((float) font_size() * 1.4f) : 0.0f;
}

bool TreeListView::has_checkbox(const TreeItem *it) const {
    return m_checkable && !it->m_section && it->checkable;
}

bool TreeListView::on_checkbox(const Row &r, int local_x) const {
    if (!has_checkbox(r.item)) return false;
    const float x = row_x(r.depth) + expander_w();
    return local_x >= x - 2.0f && local_x < x + checkbox_w();
}

bool TreeListView::on_expander(const Row &r, int local_x) const {
    if (!m_has_branches || r.item->m_section || !r.item->has_children()) return false;
    const float x = row_x(r.depth);
    return local_x >= x - 4.0f && local_x < x + expander_w() + 2.0f;
}

/* ------------------------------------------------------------------------ */
/* Expansion                                                                */
/* ------------------------------------------------------------------------ */

void TreeListView::reveal_current() {
    /* The cursor must not sit inside a collapsed branch: move it to the
       outermost collapsed ancestor (sections excepted -- a closed section
       just hides it). */
    if (!m_current || !m_filter_lc.empty()) return;
    TreeItem *vis = m_current;
    for (TreeItem *p = m_current->m_parent; p && p != &m_root; p = p->m_parent)
        if (!p->m_expanded) vis = p;
    if (vis != m_current && !vis->m_section) {
        select_only(vis);
        notify_selection();
    }
}

void TreeListView::set_expanded(TreeItem *item, bool expanded) {
    if (!item || item == &m_root || item->m_expanded == expanded) return;
    item->m_expanded = expanded;
    invalidate_rows();
    if (!expanded) reveal_current();
    if (m_on_expand) m_on_expand(item, expanded);
}

void TreeListView::expand_all(TreeItem *item) {
    if (!item) item = &m_root;
    if (!item->m_children.empty()) item->m_expanded = true;
    for_each([item](TreeItem &it) {
        if (it.is_descendant_of(item) && !it.m_children.empty()) it.m_expanded = true;
        return true;
    });
    invalidate_rows();
}

void TreeListView::collapse_all(TreeItem *item) {
    if (!item) item = &m_root;
    auto fold = [](TreeItem &it) { if (!it.m_section) it.m_expanded = false; };
    if (item != &m_root) fold(*item);
    for_each([&](TreeItem &it) {
        if (it.is_descendant_of(item)) fold(it);
        return true;
    });
    invalidate_rows();
    reveal_current();
}

void TreeListView::ensure_visible(TreeItem *item) {
    if (!item) return;
    bool changed = false;
    for (TreeItem *p = item->m_parent; p && p != &m_root; p = p->m_parent)
        if (!p->m_expanded) { p->m_expanded = true; changed = true; }
    if (changed) invalidate_rows();
    scroll_to_item(item);
}

/* ------------------------------------------------------------------------ */
/* Selection                                                                */
/* ------------------------------------------------------------------------ */

void TreeListView::set_sel(TreeItem *it, bool s) {
    if (!it || it->m_selected == s) return;
    it->m_selected = s;
    if (s) ++m_selection_count; else --m_selection_count;
}

void TreeListView::clear_sel() {
    if (m_selection_count == 0) return;
    for_each([](TreeItem &it) { it.m_selected = false; return true; });
    m_selection_count = 0;
}

void TreeListView::select_only(TreeItem *it) {
    clear_sel();
    if (it && m_selection_mode != SelectionMode::None) set_sel(it, true);
    m_current = m_anchor = it;
    redraw();
}

void TreeListView::select_range(int from, int to) {
    clear_sel();
    if (from > to) std::swap(from, to);
    from = std::max(from, 0);
    to = std::min(to, (int) m_rows.size() - 1);
    for (int i = from; i <= to; ++i) {
        TreeItem *it = m_rows[i].item;
        if (!it->m_section && it->selectable) set_sel(it, true);
    }
    redraw();
}

void TreeListView::notify_selection() {
    if (m_on_select) m_on_select(m_current);
}

void TreeListView::activate(TreeItem *it) {
    if (it && m_on_activate) m_on_activate(it);
}

int TreeListView::next_selectable(int row, int dir) const {
    ensure_rows();
    for (int i = row + dir; i >= 0 && i < (int) m_rows.size(); i += dir) {
        const TreeItem *it = m_rows[i].item;
        if (!it->m_section && it->selectable) return i;
    }
    return -1;
}

void TreeListView::move_cursor(int row, int modifiers) {
    if (row < 0 || row >= (int) m_rows.size()) return;
    TreeItem *it = m_rows[row].item;
    if (m_selection_mode == SelectionMode::Multiple && (modifiers & GLFW_MOD_SHIFT)) {
        if (!m_anchor || row_of(m_anchor) < 0) m_anchor = m_current ? m_current : it;
        select_range(row_of(m_anchor), row);
        m_current = it;
    } else if (m_selection_mode == SelectionMode::Multiple && (modifiers & SYSTEM_COMMAND_MOD)) {
        m_current = it;            // move the cursor only; Space toggles
    } else {
        select_only(it);
    }
    scroll_to_item(it);
    notify_selection();
    redraw();
}

void TreeListView::set_selection_mode(SelectionMode mode) {
    m_selection_mode = mode;
    if (mode == SelectionMode::None) clear_sel();
    else if (mode == SelectionMode::Single && m_selection_count > 1) select_only(m_current);
    redraw();
}

std::vector<TreeItem *> TreeListView::selected_items() const {
    std::vector<TreeItem *> out;
    if (m_selection_count == 0) return out;
    out.reserve(m_selection_count);
    for_each([&out](TreeItem &it) { if (it.m_selected) out.push_back(&it); return true; });
    return out;
}

void TreeListView::select(TreeItem *item, bool notify) {
    if (!item) {
        clear_sel();
        m_current = m_anchor = nullptr;
    } else {
        select_only(item);
        ensure_visible(item);
    }
    if (notify) notify_selection();
    redraw();
}

void TreeListView::set_selected(TreeItem *item, bool selected, bool notify) {
    if (!item || item->m_section) return;
    if (m_selection_mode == SelectionMode::Multiple) {
        set_sel(item, selected);
        if (selected) m_current = m_anchor = item;
    } else if (m_selection_mode == SelectionMode::Single) {
        if (selected) select_only(item);
        else if (item->m_selected) { clear_sel(); }
    }
    if (notify) notify_selection();
    redraw();
}

void TreeListView::clear_selection(bool notify) {
    clear_sel();
    if (notify) notify_selection();
    redraw();
}

void TreeListView::select_all(bool notify) {
    if (m_selection_mode != SelectionMode::Multiple) return;
    ensure_rows();
    clear_sel();
    for (const Row &r : m_rows)
        if (!r.item->m_section && r.item->selectable) set_sel(r.item, true);
    if (notify) notify_selection();
    redraw();
}

/* ------------------------------------------------------------------------ */
/* Checkboxes                                                               */
/* ------------------------------------------------------------------------ */

void TreeListView::set_subtree_check(TreeItem *it, CheckState s) {
    if (!it->m_section && it->checkable) it->m_check = s;
    for (auto &c : it->m_children)
        set_subtree_check(c.get(), s);
}

namespace {
/* Bit 1: some checkable item below is unchecked; bit 2: some is checked.
   Sections are transparent: their children count for the parent. */
int check_mask(const TreeItem *p) {
    int m = 0;
    for (size_t i = 0; i < p->child_count(); ++i) {
        const TreeItem *c = p->child(i);
        if (c->is_section()) { m |= check_mask(c); continue; }
        if (!c->checkable) continue;
        switch (c->check_state()) {
            case CheckState::Unchecked: m |= 1; break;
            case CheckState::Checked:   m |= 2; break;
            case CheckState::Partial:   m |= 3; break;
        }
    }
    return m;
}
} // namespace

void TreeListView::update_ancestor_checks(TreeItem *from) {
    for (TreeItem *p = from; p && p != &m_root; p = p->m_parent) {
        if (p->m_section || !p->checkable) continue;
        const int m = check_mask(p);
        if (m == 1) p->m_check = CheckState::Unchecked;
        else if (m == 2) p->m_check = CheckState::Checked;
        else if (m == 3) p->m_check = CheckState::Partial;
        /* m == 0: no checkable children, the item keeps its own state */
    }
}

void TreeListView::set_check_state(TreeItem *item, CheckState state, bool notify) {
    if (!item || item == &m_root || item->m_section) return;
    if (m_tristate) {
        if (state == CheckState::Partial) item->m_check = state;
        else set_subtree_check(item, state);
        update_ancestor_checks(item->m_parent);
    } else {
        item->m_check = state;
    }
    if (notify && m_on_check) m_on_check(item, item->m_check);
    redraw();
}

void TreeListView::toggle_check(TreeItem *it) {
    set_check_state(it, it->m_check == CheckState::Checked ? CheckState::Unchecked
                                                            : CheckState::Checked, true);
}

std::vector<TreeItem *> TreeListView::checked_items(bool include_partial) const {
    std::vector<TreeItem *> out;
    for_each([&](TreeItem &it) {
        if (!it.m_section && (it.m_check == CheckState::Checked ||
                              (include_partial && it.m_check == CheckState::Partial)))
            out.push_back(&it);
        return true;
    });
    return out;
}

/* ------------------------------------------------------------------------ */
/* Drag and drop                                                            */
/* ------------------------------------------------------------------------ */

std::vector<TreeItem *> TreeListView::drag_items() const {
    std::vector<TreeItem *> out;
    for_each([&](TreeItem &it) {
        if (!it.m_selected || it.m_section || !it.draggable) return true;
        for (const TreeItem *p = it.m_parent; p; p = p->m_parent)
            if (p->m_selected) return true;   // goes along with its ancestor
        out.push_back(&it);
        return true;
    });
    return out;
}

void TreeListView::begin_row_drag() {
    TreeItem *it = m_press_item;
    m_press_item = nullptr;
    m_press_deferred = false;
    Screen *scr = screen();
    if (!it || !scr || it->m_section || !it->draggable) return;
    if (!it->m_selected) {
        select_only(it);
        notify_selection();
    }
    std::vector<TreeItem *> items = drag_items();
    if (items.empty()) items.push_back(it);   // SelectionMode::None

    DragData data;
    std::string text;
    for (TreeItem *x : items) {
        if (!text.empty()) text += "\n";
        text += x->text;
    }
    data.set("text/plain", text);
    data.set(DragMimeType, std::string());
    data.object = items;
    if (m_on_drag_data && !m_on_drag_data(items, data)) return;

    DragPreview pv;
    pv.label = items.size() == 1 ? items[0]->text : std::to_string(items.size()) + " items";
    m_drop = DropTarget();
    m_dragging_rows = scr->start_drag(this, std::move(data), std::move(pv), DropCopy | DropMove);
}

void TreeListView::drag_finished(DropAction) {
    m_dragging_rows = false;
    m_drop = DropTarget();
    m_autoscroll_t = 0.0;
    redraw();
}

TreeListView::DropTarget TreeListView::drop_target_at(const Vector2i &p) const {
    DropTarget t;
    ensure_rows();
    const float ly = (float) (p.y() - m_pos.y()) + m_scroll;
    if (ly < 0.0f) return t;
    const int row = row_at_local(ly);
    if (row < 0) {                                  // below the last row
        t.valid = true;
        t.pos = DropPosition::After;
        t.parent = const_cast<TreeItem *>(&m_root);
        t.index = (int) m_root.m_children.size();
        return t;
    }
    const Row &r = m_rows[row];
    TreeItem *it = r.item;
    const float f = (ly - r.y) / row_h_of(row);
    if (it->m_section)
        t.pos = (f < 0.3f && row > 0) ? DropPosition::Before : DropPosition::Into;
    else if (!it->m_children.empty() || it->lazy || it->accepts_drops)
        t.pos = f < 0.25f ? DropPosition::Before : f > 0.75f ? DropPosition::After : DropPosition::Into;
    else
        t.pos = f < 0.5f ? DropPosition::Before : DropPosition::After;

    t.target = it;
    switch (t.pos) {
        case DropPosition::Before:
            t.parent = it->m_parent;
            t.index = it->index_in_parent();
            break;
        case DropPosition::After:
            if (r.open && !it->m_children.empty()) { t.parent = it; t.index = 0; }
            else { t.parent = it->m_parent; t.index = it->index_in_parent() + 1; }
            break;
        case DropPosition::Into:
            t.parent = it;
            t.index = (int) it->m_children.size();
            break;
    }
    t.valid = t.parent != nullptr;
    return t;
}

bool TreeListView::can_move_here(const std::vector<TreeItem *> &items, const DropTarget &t) const {
    if (!t.valid || !t.parent) return false;
    for (TreeItem *it : items)
        if (t.parent->is_descendant_of(it)) return false;   // into itself
    return !m_can_move || m_can_move(items, t.parent, t.index);
}

void TreeListView::drag_autoscroll(const Vector2i &p, DragEvent &e) {
    const float h = (float) m_size.y();
    const float edge = std::min(32.0f, h * 0.25f);
    const float y = (float) (p.y() - m_pos.y());
    float depth = 0.0f;
    int dir = 0;
    if (y < edge) { dir = -1; depth = (edge - y) / edge; }
    else if (y > h - edge) { dir = 1; depth = (y - (h - edge)) / edge; }
    if (dir == 0 || (dir < 0 && m_scroll <= 0.0f) || (dir > 0 && m_scroll >= max_scroll())) {
        m_autoscroll_t = 0.0;
        return;
    }
    const double now = glfwGetTime();
    const float dt = m_autoscroll_t > 0.0 ? std::min((float) (now - m_autoscroll_t), 0.05f) : 0.0f;
    m_autoscroll_t = now;
    const float speed = 150.0f + 1100.0f * std::clamp(depth, 0.0f, 1.0f);   // px/s
    m_scroll = std::clamp(m_scroll + (float) dir * speed * dt, 0.0f, max_scroll());
    m_vel = 0.0f;
    e.autoscroll = true;
}

bool TreeListView::drag_motion_event(const Vector2i &p, DragEvent &e) {
    drag_autoscroll(p, e);
    const DropTarget t = drop_target_at(p);
    bool ok = false;
    DropAction action = DropCopy;
    if (e.source == this && e.data.has(DragMimeType)) {
        const auto *items = any_cast<std::vector<TreeItem *>>(&e.data.object);
        ok = m_reorderable && m_filter_lc.empty() && items && can_move_here(*items, t);
        action = DropMove;
    } else if (m_can_drop && t.valid) {
        ok = m_can_drop(e, t.target, t.pos);
    }
    ok = ok && e.accept(this, action);
    m_drop = ok ? t : DropTarget();
    redraw();
    return ok;
}

void TreeListView::drag_leave_event() {
    m_drop = DropTarget();
    m_autoscroll_t = 0.0;
    redraw();
}

bool TreeListView::drag_drop_event(const Vector2i &p, DragEvent &e) {
    const DropTarget t = drop_target_at(p);
    m_drop = DropTarget();
    m_autoscroll_t = 0.0;
    redraw();

    if (e.source == this && e.data.has(DragMimeType)) {
        const auto *held = any_cast<std::vector<TreeItem *>>(&e.data.object);
        if (!held || !m_reorderable || !m_filter_lc.empty() || !can_move_here(*held, t) ||
            !e.accept(this, DropMove))
            return false;
        const std::vector<TreeItem *> items = *held;
        std::vector<TreeItem *> old_parents;
        TreeItem *parent = t.parent;
        int index = t.index;
        for (TreeItem *it : items) {
            old_parents.push_back(it->m_parent);
            const int cur = it->index_in_parent();
            if (it->m_parent == parent && cur < index) --index;
            move_item(it, parent, index);
            ++index;
        }
        if (m_checkable && m_tristate) {
            for (TreeItem *op : old_parents) update_ancestor_checks(op);
            update_ancestor_checks(parent);
        }
        if (parent != &m_root && !parent->m_expanded) set_expanded(parent, true);
        ensure_rows();
        scroll_to_item(items.front());
        if (m_on_move) m_on_move(items, parent);
        redraw();
        return true;
    }

    if (!m_can_drop || !t.valid || !m_can_drop(e, t.target, t.pos) || !e.accept(this, DropCopy))
        return false;
    if (m_on_drop) m_on_drop(e, t.target, t.pos);
    redraw();
    return true;
}

void TreeListView::draw_drop_indicator(NVGcontext *ctx) {
    if (!m_drop.valid) return;
    const Theme *th = m_theme.get();
    const float x0 = (float) m_pos.x(), y0 = (float) m_pos.y(), w = (float) m_size.x();
    const Color accent = th->m_accent_color;
    const int row = row_of(m_drop.target);

    if (m_drop.pos == DropPosition::Into && row >= 0) {
        const float ry = y0 + m_rows[row].y - m_scroll;
        const float rh = row_h_of(row);
        nvgBeginPath(ctx);
        nvgRoundedRect(ctx, x0 + 4.0f, ry + 1.0f, w - 8.0f, rh - 2.0f, std::min(6.0f, rh * 0.5f));
        nvgFillColor(ctx, with_alpha(accent, 0.14f));
        nvgFill(ctx);
        nvgStrokeColor(ctx, accent);
        nvgStrokeWidth(ctx, 2.0f);
        nvgStroke(ctx);
        return;
    }

    float ly;
    int depth;
    if (row < 0) {                                  // after everything
        ly = m_total_h;
        depth = 0;
    } else {
        const Row &r = m_rows[row];
        const bool before = m_drop.pos == DropPosition::Before;
        ly = before ? r.y : r.y + row_h_of(row);
        depth = r.depth + (m_drop.parent == m_drop.target ? 1 : 0);
    }
    const float y = std::round(y0 + ly - m_scroll);
    const float lx = x0 + row_x(depth) + expander_w() * 0.5f;
    const float rx = x0 + w - 8.0f;
    nvgBeginPath(ctx);
    nvgMoveTo(ctx, lx + 4.0f, y);
    nvgLineTo(ctx, rx, y);
    nvgStrokeColor(ctx, accent);
    nvgStrokeWidth(ctx, 2.0f);
    nvgStroke(ctx);
    nvgBeginPath(ctx);
    nvgCircle(ctx, lx, y, 3.5f);
    nvgStrokeWidth(ctx, 1.75f);
    nvgStroke(ctx);
}

/* ------------------------------------------------------------------------ */
/* Filtering                                                                */
/* ------------------------------------------------------------------------ */

void TreeListView::set_filter(const std::string &text) {
    if (text == m_filter) return;
    m_filter = text;
    m_filter_lc = lower_ascii(text);
    m_scroll = 0.0f;
    m_vel = 0.0f;
    invalidate_rows();
    if (m_current && row_of(m_current) >= 0) scroll_to_item(m_current);
}

void TreeListView::set_filter_function(std::function<bool(const TreeItem &, const std::string &)> fn) {
    m_filter_fn = std::move(fn);
    invalidate_rows();
}

/* ------------------------------------------------------------------------ */
/* Scrolling                                                                */
/* ------------------------------------------------------------------------ */

void TreeListView::set_scroll_offset(float px) {
    m_scroll = std::clamp(px, 0.0f, max_scroll());
    m_vel = 0.0f;
    redraw();
}

void TreeListView::scroll_to_item(const TreeItem *item) {
    const int row = row_of(item);
    if (row < 0) return;
    if (m_size.y() <= 0) { m_pending_show = item; return; }
    const float top = row_top(row);
    float bot = top + row_h_of(row);
    /* A section's first child brings the header with it. */
    float want_top = top;
    if (row > 0 && m_rows[row - 1].item->m_section && m_rows[row - 1].item == item->parent())
        want_top = row_top(row - 1);
    m_vel = 0.0f;
    if (want_top < m_scroll)
        m_scroll = want_top;
    else if (bot > m_scroll + (float) m_size.y())
        m_scroll = bot - (float) m_size.y();
    m_scroll = std::clamp(m_scroll, 0.0f, max_scroll());
    redraw();
}

float TreeListView::thumb_h() const {
    const float total = content_h();
    if (total <= 0.0f) return (float) m_size.y();
    return std::max(SB_MIN, (float) m_size.y() * std::min(1.0f, (float) m_size.y() / total));
}

void TreeListView::thumb_rect(float &x, float &y, float &w, float &h) const {
    h = thumb_h();
    const float track = (float) m_size.y() - h;
    const float ms = max_scroll();
    y = (float) m_pos.y() + (ms > 0.0f ? m_scroll / ms * track : 0.0f);
    w = (m_sb_hover || m_sb_drag) ? SB_W_HOVER : SB_W;
    x = (float) (m_pos.x() + m_size.x()) - w - SB_MARGIN;
}

bool TreeListView::over_scrollbar(const Vector2i &p) const {
    return scrollable() && (float) p.x() >= (float) (m_pos.x() + m_size.x()) - SB_HIT;
}

/* ------------------------------------------------------------------------ */
/* Events                                                                   */
/* ------------------------------------------------------------------------ */

bool TreeListView::mouse_button_event(const Vector2i &p, int button, bool down, int modifiers) {
    ensure_rows();
    if (button == GLFW_MOUSE_BUTTON_1) {
        if (!down) {
            if (m_sb_drag) { m_sb_drag = false; redraw(); }
            /* A press on part of a multiple selection waited to see whether
               it was a drag; it was a click. */
            if (m_press_deferred && m_press_item) {
                select_only(m_press_item);
                notify_selection();
            }
            m_press_item = nullptr;
            m_press_deferred = false;
            return true;
        }
        if (!m_focused) request_focus();

        if (over_scrollbar(p)) {
            float tx, ty, tw, th;
            thumb_rect(tx, ty, tw, th);
            if ((float) p.y() < ty || (float) p.y() > ty + th) {
                /* Click on the track: centre the thumb there, then drag. */
                const float track = (float) m_size.y() - th;
                const float f = track > 0.0f
                    ? ((float) (p.y() - m_pos.y()) - th * 0.5f) / track : 0.0f;
                m_scroll = std::clamp(f, 0.0f, 1.0f) * max_scroll();
            }
            m_vel = 0.0f;
            m_sb_drag = true;
            m_sb_drag_start = (float) p.y();
            m_sb_drag_origin = m_scroll;
            redraw();
            return true;
        }

        const int row = row_at_y(p.y());
        if (row < 0) {
            if (m_selection_mode != SelectionMode::None &&
                !(modifiers & (GLFW_MOD_SHIFT | SYSTEM_COMMAND_MOD)) && m_selection_count > 0) {
                clear_sel();
                notify_selection();
                redraw();
            }
            return true;
        }
        const Row &r = m_rows[row];
        TreeItem *it = r.item;
        m_press_item = it;
        m_press_pos = p;
        m_press_deferred = false;

        if (it->m_section) {
            if (m_filter_lc.empty()) toggle_expanded(it);
            return true;
        }
        if (on_expander(r, p.x() - m_pos.x())) {
            m_press_item = nullptr;
            toggle_expanded(it);
            return true;
        }
        if (on_checkbox(r, p.x() - m_pos.x())) {
            m_press_item = nullptr;
            toggle_check(it);
            return true;
        }

        const double now = glfwGetTime();
        const bool dbl = it == m_last_click_item && now - m_last_click_time < DOUBLE_CLICK_S &&
                         !(modifiers & (GLFW_MOD_SHIFT | SYSTEM_COMMAND_MOD));
        m_last_click_item = it;
        m_last_click_time = dbl ? 0.0 : now;
        if (dbl) {
            if (it->has_children() && m_filter_lc.empty()) toggle_expanded(it);
            else activate(it);
            return true;
        }
        if (!it->selectable) return true;

        if (m_drag_enabled && it->m_selected && m_selection_count > 1 &&
            !(modifiers & (GLFW_MOD_SHIFT | SYSTEM_COMMAND_MOD))) {
            /* Keep the selection until we know this is not a drag of it */
            m_press_deferred = true;
            m_current = it;
            redraw();
            return true;
        }
        if (m_selection_mode == SelectionMode::Multiple && (modifiers & GLFW_MOD_SHIFT)) {
            if (!m_anchor || row_of(m_anchor) < 0) m_anchor = m_current ? m_current : it;
            select_range(row_of(m_anchor), row);
            m_current = it;
        } else if (m_selection_mode == SelectionMode::Multiple && (modifiers & SYSTEM_COMMAND_MOD)) {
            set_sel(it, !it->m_selected);
            m_current = m_anchor = it;
        } else {
            select_only(it);
        }
        notify_selection();
        redraw();
        return true;
    }

    if (button == GLFW_MOUSE_BUTTON_2) {
        if (!down) return true;
        if (!m_focused) request_focus();
        const int row = row_at_y(p.y());
        TreeItem *it = row >= 0 ? m_rows[row].item : nullptr;
        if (it && (it->m_section || !it->selectable)) it = nullptr;
        if (it && !(it->m_selected && m_selection_count > 1)) {
            select_only(it);
            notify_selection();
        }
        if (m_on_context_menu)
            m_on_context_menu(it, absolute_position() + (p - m_pos));
        redraw();
        return true;
    }
    return Widget::mouse_button_event(p, button, down, modifiers);
}

bool TreeListView::mouse_drag_event(const Vector2i &p, const Vector2i &, int, int) {
    if (!m_sb_drag) {
        if (m_drag_enabled && m_press_item && !m_dragging_rows) {
            const int dx = p.x() - m_press_pos.x(), dy = p.y() - m_press_pos.y();
            if (dx * dx + dy * dy >= 25) begin_row_drag();
            return true;
        }
        return false;
    }
    const float track = (float) m_size.y() - thumb_h();
    const float delta = ((float) p.y() - m_sb_drag_start) / (track > 0.0f ? track : 1.0f);
    m_scroll = std::clamp(m_sb_drag_origin + delta * max_scroll(), 0.0f, max_scroll());
    m_vel = 0.0f;
    redraw();
    return true;
}

void TreeListView::update_hover(const Vector2i &p) {
    ensure_rows();
    const int row = m_sb_drag ? -1 : row_at_y(p.y());
    const bool exp = row >= 0 && on_expander(m_rows[row], p.x() - m_pos.x());
    const bool sb = over_scrollbar(p);
    if (row != m_hover_row || exp != m_hover_expander || sb != m_sb_hover) {
        m_hover_row = row;
        m_hover_expander = exp;
        m_sb_hover = sb;
        redraw();
    }
}

bool TreeListView::mouse_motion_event(const Vector2i &p, const Vector2i &rel, int button, int modifiers) {
    m_mouse = p;
    m_mouse_inside = true;
    update_hover(p);
    return Widget::mouse_motion_event(p, rel, button, modifiers);
}

bool TreeListView::mouse_enter_event(const Vector2i &p, bool enter) {
    m_mouse_inside = enter;
    if (!enter && (m_hover_row != -1 || m_sb_hover)) {
        m_hover_row = -1;
        m_hover_expander = false;
        m_sb_hover = false;
        redraw();
    }
    return Widget::mouse_enter_event(p, enter);
}

bool TreeListView::scroll_event(const Vector2i &p, const Vector2f &rel) {
    if (!scrollable() || rel.y() == 0.0f) return Widget::scroll_event(p, rel);
    /* Same feel as ScrollPanel: the wheel feeds a decaying velocity. */
    m_vel = std::clamp(m_vel - rel.y() * (float) m_size.y() * 0.6f, -3500.0f, 3500.0f);
    redraw();
    return true;
}

bool TreeListView::focus_event(bool focused) {
    redraw();   // selection turns from grey to accent
    if (!focused) m_typeahead.clear();
    return Widget::focus_event(focused);
}

bool TreeListView::keyboard_event(int key, int scancode, int action, int modifiers) {
    if (action != GLFW_PRESS && action != GLFW_REPEAT)
        return Widget::keyboard_event(key, scancode, action, modifiers);
    ensure_rows();
    const int n = (int) m_rows.size();
    const int cur = row_of(m_current);
    const bool filtering = !m_filter_lc.empty();
    const int nav_mods = modifiers & (GLFW_MOD_SHIFT | SYSTEM_COMMAND_MOD);

    switch (key) {
        case GLFW_KEY_UP:
        case GLFW_KEY_DOWN: {
            if (modifiers & GLFW_MOD_ALT) return false;
            const int dir = key == GLFW_KEY_DOWN ? 1 : -1;
            int t = cur < 0 ? next_selectable(dir > 0 ? -1 : n, dir) : next_selectable(cur, dir);
            if (t < 0) t = cur;
            if (t >= 0) move_cursor(t, nav_mods);
            m_typeahead.clear();
            return true;
        }
        case GLFW_KEY_HOME:
        case GLFW_KEY_END: {
            const int t = key == GLFW_KEY_HOME ? next_selectable(-1, 1) : next_selectable(n, -1);
            if (t >= 0) move_cursor(t, nav_mods);
            return true;
        }
        case GLFW_KEY_PAGE_UP:
        case GLFW_KEY_PAGE_DOWN: {
            if (n == 0) return true;
            const int dir = key == GLFW_KEY_PAGE_DOWN ? 1 : -1;
            const int page = std::max(1, (int) ((float) m_size.y() / row_h()) - 1);
            int t = std::clamp((cur < 0 ? 0 : cur) + dir * page, 0, n - 1);
            const TreeItem *ti = m_rows[t].item;
            if (ti->m_section || !ti->selectable) {
                int a = next_selectable(t, dir);
                t = a >= 0 ? a : next_selectable(t, -dir);
            }
            if (t >= 0) move_cursor(t, nav_mods);
            return true;
        }
        case GLFW_KEY_LEFT: {
            if (!m_current || cur < 0) return true;
            if (!filtering && m_current->has_children() && m_current->m_expanded) {
                set_expanded(m_current, false);
            } else {
                TreeItem *p = m_current->m_parent;
                if (p && p != &m_root && !p->m_section && p->selectable) {
                    const int pr = row_of(p);
                    if (pr >= 0) move_cursor(pr, 0);
                }
            }
            return true;
        }
        case GLFW_KEY_RIGHT: {
            if (!m_current || cur < 0 || !m_current->has_children()) return true;
            if (!filtering && !m_current->m_expanded) {
                set_expanded(m_current, true);
            } else if (cur + 1 < (int) m_rows.size() &&
                       m_rows[cur + 1].item->m_parent == m_current &&
                       m_rows[cur + 1].item->selectable) {
                move_cursor(cur + 1, 0);
            }
            return true;
        }
        case GLFW_KEY_ENTER:
        case GLFW_KEY_KP_ENTER:
            if (!m_current) return false;
            activate(m_current);
            return true;
        case GLFW_KEY_SPACE:
            if (!m_current) return false;
            if (!m_typeahead.empty() && glfwGetTime() - m_typeahead_time < TYPEAHEAD_S)
                return true;   // part of a type-ahead word; the char event takes it
            if (has_checkbox(m_current) && !(modifiers & SYSTEM_COMMAND_MOD)) {
                /* Space checks the whole selection when the cursor is in it */
                const CheckState to = m_current->m_check == CheckState::Checked
                                    ? CheckState::Unchecked : CheckState::Checked;
                if (m_current->m_selected && m_selection_count > 1) {
                    for (TreeItem *x : selected_items())
                        if (has_checkbox(x)) set_check_state(x, to, true);
                } else {
                    set_check_state(m_current, to, true);
                }
            } else if (m_selection_mode == SelectionMode::Multiple && (modifiers & SYSTEM_COMMAND_MOD)) {
                set_sel(m_current, !m_current->m_selected);
                m_anchor = m_current;
                notify_selection();
                redraw();
            } else if (m_current->has_children() && !filtering) {
                toggle_expanded(m_current);
            }
            return true;
        case GLFW_KEY_A:
            if ((modifiers & SYSTEM_COMMAND_MOD) && m_selection_mode == SelectionMode::Multiple) {
                select_all(true);
                return true;
            }
            break;
        case GLFW_KEY_KP_MULTIPLY:
            if (m_current) expand_all(m_current);
            return true;
        default:
            break;
    }
    return Widget::keyboard_event(key, scancode, action, modifiers);
}

bool TreeListView::keyboard_character_event(unsigned int codepoint) {
    if (codepoint < 32 || codepoint == 127) return false;
    ensure_rows();
    if (codepoint == '*') {
        if (m_current) expand_all(m_current);
        return true;
    }
    const double now = glfwGetTime();
    if (now - m_typeahead_time > TYPEAHEAD_S) m_typeahead.clear();
    m_typeahead_time = now;
    if (codepoint == ' ' && m_typeahead.empty()) return true;   // Space is a key command
    m_typeahead += lower_ascii(utf8(codepoint));

    const int n = (int) m_rows.size();
    if (n == 0) return true;
    const int cur = std::max(0, row_of(m_current));

    auto search = [&](const std::string &prefix, int start) -> int {
        for (int i = 0; i < n; ++i) {
            const int r = (start + i) % n;
            const TreeItem *it = m_rows[r].item;
            if (it->m_section || !it->selectable) continue;
            if (lower_ascii(it->text).compare(0, prefix.size(), prefix) == 0) return r;
        }
        return -1;
    };
    /* A fresh first letter moves on from the cursor; a longer prefix may
       stay on it.  "aaa" cycles through the a's. */
    int r = search(m_typeahead, m_typeahead.size() == 1 ? cur + 1 : cur);
    if (r < 0 && m_typeahead.size() > 1 &&
        std::all_of(m_typeahead.begin(), m_typeahead.end(),
                    [&](char c) { return c == m_typeahead[0]; }))
        r = search(m_typeahead.substr(0, 1), cur + 1);
    if (r >= 0) move_cursor(r, 0);
    return true;
}

/* ------------------------------------------------------------------------ */
/* Layout and drawing                                                       */
/* ------------------------------------------------------------------------ */

Vector2i TreeListView::preferred_size(NVGcontext *ctx) const {
    ensure_rows();
    const float fs = (float) font_size();
    float w = 160.0f;
    if (ctx) {
        nvgFontSize(ctx, fs);
        nvgFontFace(ctx, "sans");
        const size_t limit = std::min<size_t>(m_rows.size(), 400);
        for (size_t i = 0; i < limit; ++i) {
            const Row &r = m_rows[i];
            float x = row_x(r.depth) + expander_w() + checkbox_w();
            if (r.item->image || r.item->icon || !r.item->glyph.empty()) x += fs * 1.55f;
            x += text_w(ctx, r.item->text.c_str()) + 24.0f;
            w = std::max(w, x);
        }
    }
    w = std::min(w, 360.0f);
    float h = content_h();
    if (m_visible_rows > 0) h = std::min(h, (float) (m_visible_rows * row_height()));
    h = std::max(h, (float) row_height() * 3.0f);
    return Vector2i((int) std::ceil(w), (int) std::ceil(h));
}

void TreeListView::draw_expander(NVGcontext *ctx, float cx, float cy, float s, bool open,
                                 const Color &c) const {
    nvgSave(ctx);
    nvgTranslate(ctx, cx, cy);
    if (open) nvgRotate(ctx, NVG_PI * 0.5f);
    nvgBeginPath(ctx);
    nvgMoveTo(ctx, -s * 0.45f, -s);
    nvgLineTo(ctx, s * 0.55f, 0.0f);
    nvgLineTo(ctx, -s * 0.45f, s);
    nvgStrokeColor(ctx, c);
    nvgStrokeWidth(ctx, std::max(1.4f, s * 0.32f));
    nvgLineCap(ctx, NVG_ROUND);
    nvgLineJoin(ctx, NVG_ROUND);
    nvgStroke(ctx);
    nvgRestore(ctx);
}

void TreeListView::draw_match(NVGcontext *ctx, const std::string &shown, int at, float x,
                              float cy, float size, bool strong, const Color &fg) const {
    if (at < 0 || (size_t) at >= shown.size()) return;
    const size_t end = std::min(shown.size(), (size_t) at + m_filter_lc.size());
    const float mx = x + text_w(ctx, shown.c_str(), shown.c_str() + at);
    const float mw = text_w(ctx, shown.c_str() + at, shown.c_str() + end);
    nvgBeginPath(ctx);
    nvgRoundedRect(ctx, mx - 1.0f, cy - size * 0.62f, mw + 2.0f, size * 1.24f, 3.0f);
    nvgFillColor(ctx, strong ? with_alpha(fg, 0.28f) : with_alpha(m_theme->m_warning_color, 0.38f));
    nvgFill(ctx);
}

void TreeListView::draw_checkbox(NVGcontext *ctx, float x, float cy, float s, CheckState st,
                                 bool strong) const {
    const Theme *th = m_theme.get();
    const float y = std::round(cy - s * 0.5f);
    x = std::round(x);
    const bool on = st != CheckState::Unchecked;
    nvgBeginPath(ctx);
    nvgRoundedRect(ctx, x + 0.5f, y + 0.5f, s - 1.0f, s - 1.0f, std::min(4.0f, s * 0.25f));
    if (on) {
        nvgFillColor(ctx, strong ? th->m_menu_item_highlight_text : th->m_accent_color);
        nvgFill(ctx);
    } else {
        nvgFillColor(ctx, th->m_checkbox_bg);
        nvgFill(ctx);
        nvgStrokeColor(ctx, strong ? with_alpha(th->m_menu_item_highlight_text, 0.9f)
                                   : th->m_checkbox_border);
        nvgStrokeWidth(ctx, 1.0f);
        nvgStroke(ctx);
        return;
    }
    const Color mark = strong ? th->m_accent_color : Color(255, 255, 255, 255);
    nvgBeginPath(ctx);
    if (st == CheckState::Checked) {
        nvgMoveTo(ctx, x + s * 0.25f, y + s * 0.52f);
        nvgLineTo(ctx, x + s * 0.43f, y + s * 0.70f);
        nvgLineTo(ctx, x + s * 0.76f, y + s * 0.32f);
    } else {
        nvgMoveTo(ctx, x + s * 0.27f, y + s * 0.5f);
        nvgLineTo(ctx, x + s * 0.73f, y + s * 0.5f);
    }
    nvgStrokeColor(ctx, mark);
    nvgStrokeWidth(ctx, std::max(1.6f, s * 0.13f));
    nvgLineCap(ctx, NVG_ROUND);
    nvgLineJoin(ctx, NVG_ROUND);
    nvgStroke(ctx);
}

void TreeListView::draw_row(NVGcontext *ctx, int idx, float y) {
    const Row &r = m_rows[idx];
    const TreeItem *it = r.item;
    const Theme *th = m_theme.get();
    const float fs = (float) font_size();
    const float x0 = (float) m_pos.x();
    const float w = (float) m_size.x();
    const float h = row_h_of(idx);
    const float right_pad = 8.0f + (scrollable() ? SB_W_HOVER + SB_MARGIN : 0.0f);
    const bool hovered = idx == m_hover_row && !m_sb_drag;

    if (m_alternating && (idx & 1) && !it->m_section) {
        nvgBeginPath(ctx);
        nvgRect(ctx, x0, y, w, h);
        nvgFillColor(ctx, with_alpha(th->m_text_color, 0.035f));
        nvgFill(ctx);
    }

    /* ---- section header ---- */
    if (it->m_section) {
        const float tx = x0 + row_x(r.depth) + 2.0f;
        const float ty = y + h * 0.62f;
        const Color c = hovered ? th->m_text_secondary : th->m_text_muted;
        nvgFontSize(ctx, fs * 0.8f);
        nvgFontFace(ctx, "sans-bold");
        nvgTextAlign(ctx, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
        nvgFillColor(ctx, c);
        const float cw = 14.0f;
        const std::string t = fit_text(ctx, it->text, x0 + w - right_pad - cw - tx);
        nvgText(ctx, tx, ty, t.c_str(), nullptr);
        if ((hovered || !r.open) && m_filter_lc.empty())
            draw_expander(ctx, x0 + w - right_pad - cw * 0.5f, ty, fs * 0.25f, r.open, c);
        return;
    }

    /* ---- background ---- */
    const bool sel = it->m_selected && m_selection_mode != SelectionMode::None;
    const bool strong = sel && m_focused;
    const float hx = x0 + 4.0f, hw = w - 8.0f, hy = y + 1.0f, hh = h - 2.0f;
    const float rad = std::min(6.0f, hh * 0.5f);
    if (sel || hovered) {
        nvgBeginPath(ctx);
        nvgRoundedRect(ctx, hx, hy, hw, hh, rad);
        nvgFillColor(ctx, strong ? th->m_accent_color
                         : sel   ? with_alpha(th->m_text_color, 0.13f)
                                 : with_alpha(th->m_text_color, 0.06f));
        nvgFill(ctx);
    }
    if (it == m_current && m_focused && !sel) {
        nvgBeginPath(ctx);
        nvgRoundedRect(ctx, hx + 0.75f, hy + 0.75f, hw - 1.5f, hh - 1.5f, rad);
        nvgStrokeColor(ctx, th->m_focus_ring);
        nvgStrokeWidth(ctx, 1.5f);
        nvgStroke(ctx);
    }

    const Color fg = strong ? th->m_menu_item_highlight_text : th->m_text_color;
    const Color muted = strong ? with_alpha(th->m_menu_item_highlight_text, 0.8f)
                               : th->m_text_secondary;

    /* ---- indent guides ---- */
    const float ew = expander_w();
    if (m_show_guides && m_has_branches && r.depth > 0) {
        nvgBeginPath(ctx);
        for (int d = 0; d < r.depth; ++d) {
            const float gx = std::round(x0 + row_x(d) + ew * 0.5f) + 0.5f;
            nvgMoveTo(ctx, gx, y);
            nvgLineTo(ctx, gx, y + h);
        }
        nvgStrokeColor(ctx, with_alpha(th->m_text_color, strong ? 0.0f : 0.10f));
        nvgStrokeWidth(ctx, 1.0f);
        nvgStroke(ctx);
    }

    float x = x0 + row_x(r.depth);
    const float cy = y + h * 0.5f;
    const bool two_line = !it->detail.empty();
    const float line1 = two_line ? y + h * 0.35f : cy;
    const float line2 = y + h * 0.69f;

    /* ---- expander ---- */
    if (m_has_branches) {
        if (it->has_children()) {
            const Color ec = strong ? fg : (hovered && m_hover_expander ? th->m_text_color : muted);
            draw_expander(ctx, x + ew * 0.5f, cy, fs * 0.26f, r.open, ec);
        }
        x += ew;
    }

    /* ---- checkbox ---- */
    if (m_checkable) {
        if (has_checkbox(it))
            draw_checkbox(ctx, x + 1.0f, cy, std::round(fs * 0.95f), it->m_check, strong);
        x += checkbox_w();
    }

    /* ---- icon ---- */
    if (it->image) {
        const float iw = fs * (two_line ? 1.9f : 1.55f);
        const float box = std::round(fs * (two_line ? 1.75f : 1.3f));
        const float icx = x + iw * 0.45f;
        int pw = 0, ph = 0;
        nvgImageSize(ctx, it->image, &pw, &ph);
        if (pw > 0 && ph > 0) {
            /* A round image fills its circle; a square one fits its box. */
            const float k = it->image_circle ? std::max(box / pw, box / ph)
                                             : std::min(box / pw, box / ph);
            const float dw = pw * k, dh = ph * k;
            const float ix = icx - dw * 0.5f, iy = cy - dh * 0.5f;
            NVGpaint paint = nvgImagePattern(ctx, ix, iy, dw, dh, 0.0f, it->image, 1.0f);
            nvgBeginPath(ctx);
            if (it->image_circle) nvgCircle(ctx, icx, cy, box * 0.5f);
            else nvgRoundedRect(ctx, ix, iy, dw, dh, std::min(3.0f, std::min(dw, dh) * 0.2f));
            nvgFillPaint(ctx, paint);
            nvgFill(ctx);
            if (it->image_circle && strong) {
                nvgStrokeColor(ctx, with_alpha(fg, 0.85f));
                nvgStrokeWidth(ctx, 1.25f);
                nvgStroke(ctx);
            }
        }
        x += iw;
    } else if (it->icon || !it->glyph.empty()) {
        const float iw = fs * (two_line ? 1.9f : 1.55f);
        const Color ic = strong ? fg : (it->icon_color.a() > 0.0f ? it->icon_color : muted);
        nvgTextAlign(ctx, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
        nvgFillColor(ctx, ic);
        if (it->icon) {
            nvgFontFace(ctx, "icons");
            nvgFontSize(ctx, fs * (two_line ? 1.25f : 0.95f));
            nvgText(ctx, x + iw * 0.45f, cy, utf8(it->icon).c_str(), nullptr);
        } else {
            nvgFontFace(ctx, "emoji");
            nvgFontSize(ctx, fs * (two_line ? 1.45f : 1.05f));
            nvgText(ctx, x + iw * 0.45f, cy, it->glyph.c_str(), nullptr);
        }
        x += iw;
    }

    const float right = x0 + w - right_pad;
    if (m_item_drawer) {
        RowInfo info{ x, y, right - x, h, sel, m_focused, hovered, it == m_current, fg };
        nvgSave(ctx);
        if (m_item_drawer(ctx, *it, info)) {
            nvgRestore(ctx);
            return;
        }
        nvgRestore(ctx);
    }

    /* ---- badge ---- */
    float text_right = right;
    if (!it->badge.empty()) {
        nvgFontSize(ctx, fs * 0.78f);
        nvgFontFace(ctx, "sans-bold");
        const float bw = text_w(ctx, it->badge.c_str()) + fs * 0.9f;
        const float bh = std::round(fs * 1.2f);
        const float bx = right - bw;
        nvgBeginPath(ctx);
        nvgRoundedRect(ctx, bx, line1 - bh * 0.5f, bw, bh, bh * 0.5f);
        nvgFillColor(ctx, strong ? with_alpha(fg, 0.25f) : with_alpha(th->m_text_color, 0.09f));
        nvgFill(ctx);
        nvgFillColor(ctx, strong ? fg : th->m_text_secondary);
        nvgTextAlign(ctx, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
        nvgText(ctx, bx + bw * 0.5f, line1, it->badge.c_str(), nullptr);
        text_right = bx - 6.0f;
    }

    /* ---- label ---- */
    nvgFontSize(ctx, fs);
    nvgFontFace(ctx, it->bold ? "sans-bold" : "sans");
    nvgTextAlign(ctx, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
    const std::string label = fit_text(ctx, it->text, text_right - x);
    draw_match(ctx, label, r.match, x, line1, fs, strong, fg);
    nvgFillColor(ctx, fg);
    nvgText(ctx, x, line1, label.c_str(), nullptr);

    /* ---- detail ---- */
    if (two_line && !it->detail.empty()) {
        nvgFontSize(ctx, fs * 0.85f);
        nvgFontFace(ctx, "sans");
        nvgFillColor(ctx, muted);
        const std::string d = fit_text(ctx, it->detail, right - x);
        draw_match(ctx, d, r.detail_match, x, line2, fs * 0.85f, strong, fg);
        nvgFillColor(ctx, muted);
        nvgText(ctx, x, line2, d.c_str(), nullptr);
    }
}

void TreeListView::draw_scrollbar(NVGcontext *ctx) {
    if (!scrollable()) return;
    float x, y, w, h;
    thumb_rect(x, y, w, h);
    const Theme *th = m_theme.get();
    nvgBeginPath(ctx);
    nvgRoundedRect(ctx, x, y + 3.0f, w, h - 6.0f, w * 0.5f);
    nvgFillColor(ctx, (m_sb_drag || m_sb_hover) ? th->m_scrollbar_thumb_active : th->m_scrollbar_thumb);
    nvgFill(ctx);
}

void TreeListView::draw(NVGcontext *ctx) {
    if (!m_visible) return;
    ensure_rows();

    if (m_pending_show && m_size.y() > 0) {
        const TreeItem *it = m_pending_show;
        m_pending_show = nullptr;
        scroll_to_item(it);
    }

    /* ---- inertia ---- */
    {
        const double now = glfwGetTime();
        const float dt = m_last_t > 0.0 ? std::min((float) (now - m_last_t), 0.05f) : 0.0f;
        m_last_t = now;
        if (std::abs(m_vel) > 0.5f) {
            m_scroll = std::clamp(m_scroll + m_vel * dt, 0.0f, max_scroll());
            if (m_scroll <= 0.0f || m_scroll >= max_scroll()) {
                m_vel = 0.0f;
            } else {
                m_vel *= std::exp(-8.0f * dt);
                if (std::abs(m_vel) < 0.5f) m_vel = 0.0f;
            }
            if (m_mouse_inside) update_hover(m_mouse);
            redraw();
        }
    }
    m_scroll = std::clamp(m_scroll, 0.0f, max_scroll());

    const float x0 = (float) m_pos.x(), y0 = (float) m_pos.y();
    const float w = (float) m_size.x(), h = (float) m_size.y();

    if (m_background.a() > 0.0f) {
        nvgBeginPath(ctx);
        nvgRect(ctx, x0, y0, w, h);
        nvgFillColor(ctx, m_background);
        nvgFill(ctx);
    }

    nvgSave(ctx);
    nvgIntersectScissor(ctx, x0, y0, w, h);
    if (m_rows.empty()) {
        const std::string &msg = m_filter_lc.empty() ? m_empty_text : m_no_match_text;
        if (!msg.empty()) {
            nvgFontSize(ctx, (float) font_size());
            nvgFontFace(ctx, "sans");
            nvgFillColor(ctx, m_theme->m_text_muted);
            nvgTextAlign(ctx, NVG_ALIGN_CENTER | NVG_ALIGN_TOP);
            nvgTextBox(ctx, x0 + 12.0f, y0 + 18.0f, std::max(0.0f, w - 24.0f), msg.c_str(), nullptr);
        }
    } else {
        int i = std::max(0, row_at_local(m_scroll));
        for (; i < (int) m_rows.size(); ++i) {
            const float ry = y0 + m_rows[i].y - m_scroll;
            if (ry >= y0 + h) break;
            draw_row(ctx, i, ry);
        }
    }
    draw_drop_indicator(ctx);
    nvgRestore(ctx);

    draw_scrollbar(ctx);
}

NAMESPACE_END(nanogui)
