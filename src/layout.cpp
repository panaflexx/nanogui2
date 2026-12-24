#include <nanogui/layout.h>
#include <nanogui/widget.h>
#include <nanogui/window.h>
#include <nanogui/menu.h>
#include <nanogui/theme.h>
#include <nanogui/label.h>
#include <nanogui/scrollpanel.h>
#include <nanogui/opengl.h>
#include <numeric>
#include <cmath>

namespace {
/// Whether FlexLayout should use a half-container placeholder size instead of
/// querying preferred_size (avoids recursion for some ScrollPanel/Window trees).
/// MenuBar is a Window but must stay a thin strip — never expand it.
bool flex_use_placeholder_size(const nanogui::Widget* child) {
    if (dynamic_cast<const nanogui::ScrollPanel*>(child))
        return true;
    if (dynamic_cast<const nanogui::MenuBar*>(child))
        return false;
    return dynamic_cast<const nanogui::Window*>(child) != nullptr;
}
} // namespace

NAMESPACE_BEGIN(nanogui)

BoxLayout::BoxLayout(Orientation orientation, Alignment alignment,
    int margin, int spacing)
    : m_orientation(orientation), m_alignment(alignment), m_margin(margin),
    m_spacing(spacing) {
}

Vector2i BoxLayout::preferred_size(NVGcontext* ctx, const Widget* widget) const {
    Vector2i size(2 * m_margin);

    int y_offset = 0;
    const Window* window = dynamic_cast<const Window*>(widget);
    int header_adjust = 0;
    if (window && !window->title().empty()) {
        header_adjust = window->theme()->m_window_header_height - m_margin / 2;
        if (m_orientation == Orientation::Vertical)
            size[1] += header_adjust;
        else
            y_offset = header_adjust;
    }

    bool first = true;
    int axis1 = (int)m_orientation, axis2 = ((int)m_orientation + 1) % 2;
    for (auto w : widget->children()) {
        if (!w->visible())
            continue;
        if (first)
            first = false;
        else
            size[axis1] += m_spacing;

        Vector2i ps = w->preferred_size(ctx);
        Vector2i min_s = w->min_size();
        Vector2i max_s = w->max_size();

        // Intrinsic preferred only — never clamp down to current container size
        // (that ratchets children smaller after every layout pass).
        Vector2i clamped_pref = max(ps, min_s);
        if (max_s.x() > 0) clamped_pref.x() = std::min(clamped_pref.x(), max_s.x());
        if (max_s.y() > 0) clamped_pref.y() = std::min(clamped_pref.y(), max_s.y());

        size[axis1] += clamped_pref[axis1];
        size[axis2] = std::max(size[axis2], clamped_pref[axis2] + 2 * m_margin);
    }
    return size + Vector2i(0, y_offset);
}

void BoxLayout::perform_layout(NVGcontext* ctx, Widget* widget) const {
    Vector2i container_size = widget->size();
    Vector2i default_container = widget->parent() && widget->parent()->size() != Vector2i(0, 0)
        ? widget->parent()->size() : Vector2i(1000, 1000);
    if (container_size == Vector2i(0, 0)) container_size = default_container;

    int axis1 = (int)m_orientation, axis2 = ((int)m_orientation + 1) % 2;
    int position = m_margin;
    int y_offset = 0;

    const Window* window = dynamic_cast<const Window*>(widget);
    int header_adjust = 0;
    if (window && !window->title().empty()) {
        header_adjust = window->theme()->m_window_header_height - m_margin / 2;
        container_size.y() -= header_adjust;
        if (m_orientation == Orientation::Vertical) {
            position += header_adjust;
        } else {
            y_offset = header_adjust;
        }
    }

    // Collect visible children and compute total pref, min, max on axis1
    std::vector<Widget*> visible_children;
    float total_pref = 0.f;
    float total_min = 0.f;
    float total_max = 0.f;
    for (auto w : widget->children()) {
        if (w->visible()) {
            visible_children.push_back(w);
            // layout_*_size honors animation overrides (SlideUp/SlideDown)
            Vector2i ps = w->layout_preferred_size(ctx);
            Vector2i min_s = w->layout_min_size();
            Vector2i max_s = w->max_size();

            int axis_min = min_s[axis1];
            int axis_max = max_s[axis1] > 0 ? max_s[axis1] : (container_size[axis1] - 2 * m_margin);
            // What the child will actually ask for: a max_size caps a wide
            // preferred size (a combo box's theme minimum, say), and leaving
            // it uncapped here would shrink every sibling to make room.
            int axis_pref = std::max(axis_min, std::min(ps[axis1], axis_max));

            total_pref += axis_pref;
            total_min += axis_min;
            total_max += axis_max;
        }
    }

    if (visible_children.empty()) return;

    float available_axis1 = container_size[axis1] - 2 * m_margin;
    int num_visible = (int)visible_children.size();
    available_axis1 -= std::max(0, num_visible - 1) * m_spacing;

    // If total_min > available, use min for each, overflow will be clipped
    bool overflow = total_min > available_axis1;
    float scale_factor = 1.0f;
    if (!overflow && total_pref > available_axis1) {
        scale_factor = available_axis1 / total_pref;
    }

    for (auto w : visible_children) {
        // layout_*_size honors animation overrides (SlideUp/SlideDown)
        Vector2i ps = w->layout_preferred_size(ctx);
        Vector2i min_s = w->layout_min_size();
        Vector2i max_s = w->max_size();

        int axis_min = min_s[axis1];
        int axis_max = max_s[axis1] > 0 ? max_s[axis1] : (container_size[axis1] - 2 * m_margin);
        int axis_pref = std::max(axis_min, std::min(ps[axis1], axis_max));

        int target_axis1 = axis_pref;
        if (overflow) {
            target_axis1 = axis_min;
        } else if (scale_factor < 1.0f) {
            target_axis1 = (int)(axis_pref * scale_factor);
        }
        target_axis1 = std::max(axis_min, std::min(target_axis1, axis_max));

        Vector2i pos(0, y_offset);
        pos[axis1] = position;

        // For axis2. Resolve min/max before aligning: set_fixed_size() is
        // stored as a minimum, so a scroll panel is wider than its content's
        // preferred width. Centering the preferred width and then growing
        // the widget leaves it shifted toward the far edge.
        int available_axis2 = container_size[axis2] - 2 * m_margin;
        int target_axis2 = ps[axis2];
        int axis2_min = min_s[axis2];
        int axis2_max = max_s[axis2] > 0 ? max_s[axis2] : available_axis2;
        if (m_alignment == Alignment::Fill)
            target_axis2 = available_axis2;
        target_axis2 = std::max(axis2_min, std::min(target_axis2, axis2_max));

        switch (m_alignment) {
            case Alignment::Minimum:
                pos[axis2] += m_margin;
                break;
            case Alignment::Middle:
                /* Center in the container. available_axis2 already removed
                   both margins, so add one back. */
                pos[axis2] += m_margin + (available_axis2 - target_axis2) / 2;
                break;
            case Alignment::Maximum:
                /* Right (or bottom) edge sits on the far margin. available
                   already excludes both margins; subtracting them again
                   shoved the row off the near edge and left a gap on the far
                   one. */
                pos[axis2] += m_margin + (available_axis2 - target_axis2);
                break;
            case Alignment::Fill:
                pos[axis2] += m_margin;
                break;
        }

        Vector2i target_size;
        target_size[axis1] = target_axis1;
        target_size[axis2] = target_axis2;

        w->set_position(pos);
        w->set_size(target_size);
        w->perform_layout(ctx);

        position += target_axis1 + m_spacing;
    }
}


Vector2i GroupLayout::preferred_size(NVGcontext* ctx, const Widget* widget) const {
    int height = m_margin, width = 2 * m_margin;

    const Window* window = dynamic_cast<const Window*>(widget);
    if (window && !window->title().empty())
        height += window->theme()->m_window_header_height - m_margin / 2;

    bool first = true, indent = false;
    for (auto c : widget->children()) {
        if (!c->visible())
            continue;
        const Label* label = dynamic_cast<const Label*>(c);
        if (!first)
            height += (label == nullptr) ? m_spacing : m_group_spacing;
        first = false;

        Vector2i ps = c->preferred_size(ctx);
        Vector2i min_s = c->min_size();
        Vector2i max_s = c->max_size();

        // Intrinsic preferred only — do NOT clamp down to the widget's current
        // size. That created a one-way shrink ratchet on every perform_layout
        // (e.g. Misc. widgets + TabWidget while resize-dragging).
        Vector2i clamped_pref = max(ps, min_s);
        if (max_s.x() > 0) clamped_pref.x() = std::min(clamped_pref.x(), max_s.x());
        if (max_s.y() > 0) clamped_pref.y() = std::min(clamped_pref.y(), max_s.y());

        bool indent_cur = indent && label == nullptr;
        height += clamped_pref.y();
        width = std::max(width, clamped_pref.x() + 2 * m_margin + (indent_cur ? m_group_indent : 0));

        if (label)
            indent = !label->caption().empty();
    }
    height += m_margin;

    return Vector2i(width, height);
}

void GroupLayout::perform_layout(NVGcontext* ctx, Widget* widget) const {
    int height = m_margin;
    int available_width = widget->width() - 2 * m_margin;
    if (available_width <= 0) {
        available_width = widget->parent() && widget->parent()->size().x() != 0
            ? widget->parent()->size().x() - 2 * m_margin : 1000 - 2 * m_margin;
    }

    const Window* window = dynamic_cast<const Window*>(widget);
    if (window && !window->title().empty())
        height += window->theme()->m_window_header_height - m_margin / 2;

    bool first = true, indent = false;
    for (auto c : widget->children()) {
        if (!c->visible())
            continue;
        const Label* label = dynamic_cast<const Label*>(c);
        if (!first)
            height += (label == nullptr) ? m_spacing : m_group_spacing;
        first = false;

        bool indent_cur = indent && label == nullptr;
        int child_w = available_width - (indent_cur ? m_group_indent : 0);
        Vector2i ps = Vector2i(child_w, c->preferred_size(ctx).y());
        Vector2i min_s = c->min_size();
        Vector2i max_s = c->max_size();

        Vector2i clamped_pref = max(ps, min_s);
        // Width always tracks the container (stretch). Height uses preferred,
        // capped only by an explicit max_size — never by current container
        // height (that reintroduced the shrink ratchet for nested layouts).
        clamped_pref.x() = child_w;
        if (max_s.x() > 0) clamped_pref.x() = std::min(clamped_pref.x(), max_s.x());
        if (max_s.y() > 0) clamped_pref.y() = std::min(clamped_pref.y(), max_s.y());

        c->set_position(Vector2i(m_margin + (indent_cur ? m_group_indent : 0), height));
        c->set_size(clamped_pref);
        c->perform_layout(ctx);

        height += clamped_pref.y();

        if (label)
            indent = !label->caption().empty();
    }
}

/*
Vector2i GridLayout::preferred_size(NVGcontext* ctx, const Widget* widget) const {
    std::vector<int> grid[2];
    compute_layout(ctx, widget, grid);

    Vector2i size(
        2 * m_margin + std::accumulate(grid[0].begin(), grid[0].end(), 0)
        + std::max((int)grid[0].size() - 1, 0) * m_spacing[0],
        2 * m_margin + std::accumulate(grid[1].begin(), grid[1].end(), 0)
        + std::max((int)grid[1].size() - 1, 0) * m_spacing[1]
    );

	//printf("Grid computed size: %d, %d\n", size[0], size[1]);

    const Window* window = dynamic_cast<const Window*>(widget);
    if (window && !window->title().empty())
        size[1] += window->theme()->m_window_header_height - m_margin / 2;

    return size;
}

void GridLayout::compute_layout(NVGcontext* ctx, const Widget* widget, std::vector<int>* grid) const {
    int axis1 = (int)m_orientation, axis2 = (axis1 + 1) % 2;
    size_t num_children = widget->children().size(), visible_children = 0;
    for (auto w : widget->children())
        visible_children += w->visible() ? 1 : 0;

	if (visible_children == 0 || m_resolution == 0)
        return;

    Vector2i dim;
    dim[axis1] = m_resolution;
    dim[axis2] = (int)((visible_children + m_resolution - 1) / m_resolution);

    grid[axis1].clear(); grid[axis1].resize(dim[axis1], 0);
    grid[axis2].clear(); grid[axis2].resize(dim[axis2], 0);

    Vector2i default_size = widget->parent() && widget->parent()->size() != Vector2i(0, 0)
        ? widget->parent()->size() : Vector2i(1000, 1000);
    Vector2i parent_size = widget->size();
    if (parent_size == Vector2i(0, 0)) parent_size = default_size;

    size_t child = 0;
    for (int i2 = 0; i2 < dim[axis2]; i2++) {
        for (int i1 = 0; i1 < dim[axis1]; i1++) {
            Widget* w = nullptr;
            do {
                if (child >= num_children)
                    return;
                w = widget->children()[child++];
            } while (!w->visible());

            Vector2i ps = w->preferred_size(ctx);
            Vector2i min_s = w->min_size();
            Vector2i max_s = w->max_size();

            Vector2i clamped_pref = ps;
            clamped_pref = max(clamped_pref, min_s);
            if (max_s.x() == 0) clamped_pref.x() = std::min(clamped_pref.x(), parent_size.x() - 2 * m_margin);
            if (max_s.y() == 0) clamped_pref.y() = std::min(clamped_pref.y(), parent_size.y() - 2 * m_margin);

            grid[axis1][i1] = std::max(grid[axis1][i1], clamped_pref[axis1]);
            grid[axis2][i2] = std::max(grid[axis2][i2], clamped_pref[axis2]);
        }
    }
}
*/
Vector2i GridLayout::preferred_size(NVGcontext* ctx, const Widget* widget) const {
    // Compute the grid sizes based on child widgets' preferred sizes
    std::vector<int> grid[2];
    compute_layout(ctx, widget, grid);

    // Calculate total size including margins and spacing
    Vector2i size(
        2 * m_margin + std::accumulate(grid[0].begin(), grid[0].end(), 0) +
        std::max((int)grid[0].size() - 1, 0) * m_spacing[0],
        2 * m_margin + std::accumulate(grid[1].begin(), grid[1].end(), 0) +
        std::max((int)grid[1].size() - 1, 0) * m_spacing[1]
    );

    // Adjust for window header if present
    const Window* window = dynamic_cast<const Window*>(widget);
    if (window && !window->title().empty()) {
        size[1] += window->theme()->m_window_header_height;
    }

    // Ensure the size is sufficient to hold all children
    Vector2i widget_size = widget->size();
    if (widget_size == Vector2i(0, 0)) {
        // If widget size is (0,0), use the computed size directly
        return size;
    }

    // Otherwise, respect the widget's fixed size or constraints
    Vector2i fs = widget->fixed_size();
    if (fs.x() > 0) size.x() = fs.x();
    if (fs.y() > 0) size.y() = fs.y();
    return size;
}

void GridLayout::compute_layout(NVGcontext* ctx, const Widget* widget, std::vector<int>* _grid) const {
    int axis1 = (int)m_orientation, axis2 = (axis1 + 1) % 2;
    size_t num_children = widget->children().size(), visible_children = 0;
    for (auto w : widget->children())
        visible_children += w->visible() ? 1 : 0;

    if (visible_children == 0 || m_resolution == 0)
        return;

    // Determine grid dimensions
    Vector2i dim;
    dim[axis1] = m_resolution;
    dim[axis2] = (visible_children + m_resolution - 1) / m_resolution;

    // Initialize grid arrays
    _grid[axis1].clear(); _grid[axis1].resize(dim[axis1], 0);
    _grid[axis2].clear(); _grid[axis2].resize(dim[axis2], 0);

    // Compute maximum preferred sizes for each cell
    size_t child = 0;
    for (int i2 = 0; i2 < dim[axis2]; i2++) {
        for (int i1 = 0; i1 < dim[axis1]; i1++) {
            if (child >= num_children)
                break;

            Widget* w = widget->children()[child++];
            while (!w->visible() && child < num_children)
                w = widget->children()[child++];

            if (!w->visible())
                continue;

            Vector2i ps = w->preferred_size(ctx);
            Vector2i min_s = w->min_size();
            Vector2i max_s = w->max_size();

            // Clamp preferred size to min/max constraints
            Vector2i clamped_pref = max(ps, min_s);
            if (max_s.x() > 0) clamped_pref.x() = std::min(clamped_pref.x(), max_s.x());
            if (max_s.y() > 0) clamped_pref.y() = std::min(clamped_pref.y(), max_s.y());

            // Update grid sizes
            _grid[axis1][i1] = std::max(_grid[axis1][i1], clamped_pref[axis1]);
            _grid[axis2][i2] = std::max(_grid[axis2][i2], clamped_pref[axis2]);
        }
    }
}

void GridLayout::perform_layout(NVGcontext* ctx, Widget* widget) const {
    Vector2i default_container = widget->parent() && widget->parent()->size() != Vector2i(0, 0)
        ? widget->parent()->size() : Vector2i(1000, 1000);
    Vector2i container_size = widget->size();
    if (container_size == Vector2i(0, 0)) container_size = default_container;

    std::vector<int> grid[2];
    compute_layout(ctx, widget, grid);
    int dim[2] = { (int)grid[0].size(), (int)grid[1].size() };

    Vector2i extra(0);
    const Window* window = dynamic_cast<const Window*>(widget);
    if (window && !window->title().empty())
        extra[1] += window->theme()->m_window_header_height - m_margin / 2;

    size_t num_children = widget->children().size();
    size_t child = 0;

	if (num_children == 0 || m_resolution == 0)
        return;

    for (int i = 0; i < 2; i++) {
        int grid_size = 2 * m_margin + extra[i];
        for (int s : grid[i]) {
            grid_size += s;
            if (i + 1 < dim[i])
                grid_size += m_spacing[i];
        }

        if (grid_size < container_size[i]) {
            // Expand cells to fill extra space (window grew).
            int gap = container_size[i] - grid_size;
            int g = gap / dim[i];
            int rest = gap - g * dim[i];
            for (int j = 0; j < dim[i]; ++j)
                grid[i][j] += g;
            for (int j = 0; rest > 0 && j < dim[i]; --rest, ++j)
                grid[i][j] += 1;
        } else if (grid_size > container_size[i] && dim[i] > 0) {
            // Shrink cells when the container is smaller (window shrank).
            // Without this, preferred-sized cells (and Fill children) only grow.
            int excess = grid_size - container_size[i];
            int g = excess / dim[i];
            int rest = excess - g * dim[i];
            for (int j = 0; j < dim[i]; ++j) {
                int reduce = g + (rest > 0 ? 1 : 0);
                if (rest > 0) --rest;
                grid[i][j] = std::max(0, grid[i][j] - reduce);
            }
        }
    }

    int axis1 = (int)m_orientation, axis2 = (axis1 + 1) % 2;
    Vector2i start = m_margin + extra;

    Vector2i pos = start;
    for (int i2 = 0; i2 < dim[axis2]; i2++) {
        pos[axis1] = start[axis1];
        for (int i1 = 0; i1 < dim[axis1]; i1++) {
            Widget* w = nullptr;
            do {
                if (child >= num_children)
                    return;
                w = widget->children()[child++];
            } while (!w->visible());

            Vector2i ps = w->preferred_size(ctx);
            Vector2i min_s = w->min_size();
            Vector2i max_s = w->max_size();

            Vector2i clamped_pref = ps;
            clamped_pref = max(clamped_pref, min_s);
            if (max_s.x() == 0) clamped_pref.x() = std::min(clamped_pref.x(), grid[axis1][i1]);
            if (max_s.y() == 0) clamped_pref.y() = std::min(clamped_pref.y(), grid[axis2][i2]);

            Vector2i target_size = clamped_pref;

            Vector2i item_pos(pos);
            for (int j = 0; j < 2; j++) {
                int axis = (axis1 + j) % 2;
                int item = j == 0 ? i1 : i2;
                Alignment align = alignment(axis, item);
                int available = grid[axis][item];
                int axis_min = min_s[axis];
                int axis_max = max_s[axis] > 0 ? max_s[axis] : available;

                target_size[axis] = std::max(axis_min, std::min(target_size[axis], axis_max));
                target_size[axis] = std::min(target_size[axis], available);

                switch (align) {
                    case Alignment::Minimum:
                        break;
                    case Alignment::Middle:
                        item_pos[axis] += (grid[axis][item] - target_size[axis]) / 2;
                        break;
                    case Alignment::Maximum:
                        item_pos[axis] += grid[axis][item] - target_size[axis];
                        break;
                    case Alignment::Fill:
                        target_size[axis] = std::max(axis_min, std::min(available, axis_max));
                        break;
                }
            }
            w->set_position(item_pos);
            w->set_size(target_size);
            w->perform_layout(ctx);
            pos[axis1] += grid[axis1][i1] + m_spacing[axis1];
        }
        pos[axis2] += grid[axis2][i2] + m_spacing[axis2];
    }
}

/*
void GridLayout::draw_table(NVGcontext *ctx, const Widget *widget) {
    if (!m_draw_table) return;

	if(widget->id().size()) {
		nvgFontFace(ctx, "sans-bold");
		nvgFontSize(ctx, 18.0f);
		nvgText(ctx, 0, 18, widget->id(), nullptr);
	}

    std::vector<Widget*> visible_children;
    for (auto w : widget->children()) {
        if (w->visible()) visible_children.push_back(w);
    }
    int num_visible = (int)visible_children.size();
    if (num_visible == 0) return;

    int num_cols, num_rows;
    if (m_orientation == Orientation::Horizontal) {
        num_cols = m_resolution;
        num_rows = (num_visible + num_cols - 1) / num_cols;
    } else {
        num_rows = m_resolution;
        num_cols = (num_visible + num_rows - 1) / num_rows;
    }

	// Draw table outline
	Vector2i t_pos = Vector2i(0,0);
	nvgBeginPath(ctx);
	nvgRect(ctx, (float)t_pos.x(), (float)t_pos.y(),
				 (float)widget->width(), (float)widget->height());
	nvgStrokeColor(ctx, m_table_theme.border_color);
	nvgStrokeWidth(ctx, m_table_theme.border_width);
	nvgStroke(ctx);

    int child_idx = 0;
    for (int row = 0; row < num_rows; ++row) {
        for (int col = 0; col < num_cols; ++col) {
            if (child_idx >= num_visible) break;
            Widget *child = visible_children[child_idx++];

            bool is_header = (m_table_theme.first_row_is_header && row == 0) ||
                             (m_table_theme.first_column_is_header && col == 0);

            Color bg;
            if (is_header) {
                bg = m_table_theme.header_background;
            } else {
                Color row_bg = (row % 2 == 0) ? m_table_theme.even_row_background : m_table_theme.odd_row_background;
                Color col_bg = (col % 2 == 0) ? m_table_theme.even_column_background : m_table_theme.odd_column_background;
                if (m_table_theme.shade_rows && m_table_theme.shade_columns) {
                    bg = Color((row_bg.r() + col_bg.r()) / 2.f, (row_bg.g() + col_bg.g()) / 2.f,
                               (row_bg.b() + col_bg.b()) / 2.f, (row_bg.a() + col_bg.a()) / 2.f);
                } else if (m_table_theme.shade_rows) {
                    bg = row_bg;
                } else if (m_table_theme.shade_columns) {
                    bg = col_bg;
                } else {
                    bg = Color(255, 255, 255, 0); // transparent
                }
            }

            Vector2i abs_pos = child->position();// + child->position();

            //nvgSave(ctx);
            nvgBeginPath(ctx);
            nvgRect(ctx, (float)abs_pos.x(), (float)abs_pos.y(), (float)child->width(), (float)child->height());
            nvgFillColor(ctx, bg);
            nvgFill(ctx);

            if (m_table_theme.draw_borders) {
                nvgStrokeColor(ctx, m_table_theme.border_color);
                nvgStrokeWidth(ctx, m_table_theme.border_width);
                nvgStroke(ctx);
            }
            //nvgRestore(ctx);
        }
    }
}
*/
void GridLayout::draw_table(NVGcontext *ctx, const Widget *widget) {
    if (!m_draw_table) return;

    std::vector<Widget*> visible_children;
    for (auto w : widget->children()) {
        if (w->visible()) visible_children.push_back(w);
    }
    int num_visible = (int)visible_children.size();
    if (num_visible == 0) return;

    int num_cols, num_rows;
    if (m_orientation == Orientation::Horizontal) {
        num_cols = m_resolution;
        num_rows = (num_visible + num_cols - 1) / num_cols;
    } else {
        num_rows = m_resolution;
        num_cols = (num_visible + num_rows - 1) / num_rows;
    }

    // Get widget dimensions
    Vector2i widget_size = widget->size();
    Vector2i t_pos = Vector2i(0, 0);
    Vector2i offset = Vector2i(m_margin, m_margin);
    const Window* window = dynamic_cast<const Window*>(widget);
    if (window && !window->title().empty()) {
        offset.y() += window->theme()->m_window_header_height;
    }

    // Compute grid cell positions based on actual child widget positions
    std::vector<float> col_positions(num_cols + 1, 0.0f);
    std::vector<float> row_positions(num_rows + 1, 0.0f);
    col_positions[0] = offset.x();
    row_positions[0] = offset.y();

    // Initialize grid sizes from compute_layout for reference
    std::vector<int> grid[2];
    compute_layout(ctx, widget, grid);

    // Override with actual child positions
    int child_idx = 0;
    for (int row = 0; row < num_rows; ++row) {
        for (int col = 0; col < num_cols; ++col) {
            if (child_idx >= num_visible) break;
            Widget* child = visible_children[child_idx++];
            Vector2i pos = child->position();
            Vector2i size = child->size();

            // Update column and row positions based on actual widget bounds
            if (col < num_cols) {
				float vcol = pos.x() + size.x() + (col < num_cols - 1 ? m_spacing[0] : 0);
                col_positions[col + 1] = std::max(col_positions[col + 1], vcol);
            }
            if (row < num_rows) {
				float vrow = pos.y() + size.y() + (row < num_rows - 1 ? m_spacing[1] : 0);
                row_positions[row + 1] = std::max(row_positions[row + 1], vrow);
            }
        }
    }

    // Extend table to widget's full size if larger
    col_positions[num_cols] = std::max(col_positions[num_cols], (float)widget_size.x() - m_margin);
    row_positions[num_rows] = std::max(row_positions[num_rows], (float)widget_size.y() - m_margin);

    // Draw row backgrounds
    nvgSave(ctx);
    for (int row = 0; row < num_rows; ++row) {
        bool is_header = m_table_theme.first_row_is_header && row == 0;
        Color bg = is_header ? m_table_theme.header_background :
                   (m_table_theme.shade_rows ?
                    (row % 2 == 0 ? m_table_theme.even_row_background : m_table_theme.odd_row_background) :
                    Color(255, 255, 255, 0));

        if (bg.a() > 0) {
            nvgBeginPath(ctx);
            nvgRect(ctx, t_pos.x() + col_positions[0], t_pos.y() + row_positions[row],
                    col_positions[num_cols] - col_positions[0], row_positions[row + 1] - row_positions[row]);
            nvgFillColor(ctx, bg);
            nvgFill(ctx);
        }
    }

    // Draw column backgrounds (if enabled)
    if (m_table_theme.shade_columns) {
        for (int col = 0; col < num_cols; ++col) {
            bool is_header = m_table_theme.first_column_is_header && col == 0;
            if (is_header && m_table_theme.first_row_is_header) continue; // Skip if already drawn as row header
            Color bg = is_header ? m_table_theme.header_background :
                       (col % 2 == 0 ? m_table_theme.even_column_background : m_table_theme.odd_column_background);

            if (bg.a() > 0) {
                nvgBeginPath(ctx);
                nvgRect(ctx, t_pos.x() + col_positions[col], t_pos.y() + row_positions[0],
                        col_positions[col + 1] - col_positions[col], row_positions[num_rows] - row_positions[0]);
                nvgFillColor(ctx, bg);
                nvgFill(ctx);
            }
        }
    }

    // Draw gridlines
    if (m_table_theme.draw_borders) {
        nvgStrokeColor(ctx, m_table_theme.border_color);
        nvgStrokeWidth(ctx, m_table_theme.border_width);

        // Vertical gridlines (halfway between columns)
        for (int col = 1; col < num_cols; ++col) {
            float x = t_pos.x() + col_positions[col] - m_spacing[0] / 2.0f;
            nvgBeginPath(ctx);
            nvgMoveTo(ctx, x, t_pos.y() + row_positions[0]);
            nvgLineTo(ctx, x, t_pos.y() + row_positions[num_rows]);
            nvgStroke(ctx);
        }

        // Horizontal gridlines (halfway between rows)
        for (int row = 1; row < num_rows; ++row) {
            float y = t_pos.y() + row_positions[row] - m_spacing[1] / 2.0f;
            nvgBeginPath(ctx);
            nvgMoveTo(ctx, t_pos.x() + col_positions[0], y);
            nvgLineTo(ctx, t_pos.x() + col_positions[num_cols], y);
            nvgStroke(ctx);
        }

        // Draw table outline
        nvgBeginPath(ctx);
        nvgRect(ctx, t_pos.x() + col_positions[0], t_pos.y() + row_positions[0],
                col_positions[num_cols] - col_positions[0], row_positions[num_rows] - row_positions[0]);
        nvgStroke(ctx);
    }

    nvgRestore(ctx);
}

AdvancedGridLayout::AdvancedGridLayout(const std::vector<int>& cols, const std::vector<int>& rows, int margin)
    : m_cols(cols), m_rows(rows), m_margin(margin) {
    m_col_stretch.resize(m_cols.size(), 0);
    m_row_stretch.resize(m_rows.size(), 0);
}

Vector2i AdvancedGridLayout::preferred_size(NVGcontext* ctx, const Widget* widget) const {
    std::vector<int> grid[2];
    compute_layout(ctx, widget, grid);

    Vector2i size(
        std::accumulate(grid[0].begin(), grid[0].end(), 0),
        std::accumulate(grid[1].begin(), grid[1].end(), 0));

    Vector2i extra(2 * m_margin);
    const Window* window = dynamic_cast<const Window*>(widget);
    if (window && !window->title().empty())
        extra[1] += widget->theme()->m_window_header_height - m_margin / 2;

    return size + extra;
}

void AdvancedGridLayout::perform_layout(NVGcontext* ctx, Widget* widget) const {
    Vector2i default_container = widget->parent() && widget->parent()->size() != Vector2i(0, 0)
        ? widget->parent()->size() : Vector2i(1000, 1000);
    Vector2i container_size = widget->size();
    if (container_size == Vector2i(0, 0)) container_size = default_container;

    std::vector<int> grid[2];
    std::vector<int> min_grid[2];
    compute_layout(ctx, widget, grid, min_grid);

    // Redistribute any slack between the natural (intrinsic) grid size and
    // the widget's *actual* on-screen size among the stretchy cells. This
    // must happen here, using the real widget size already assigned by the
    // parent layout — not inside compute_layout(), which is also used by
    // preferred_size() and must stay purely intrinsic (otherwise a resizable
    // top-level window's preferred size would depend on whatever size it
    // currently happens to be, inflating/collapsing it on every pass).
    {
        Vector2i extra(2 * m_margin);
        const Window* hdr_window = dynamic_cast<const Window*>(widget);
        if (hdr_window && !hdr_window->title().empty())
            extra[1] += widget->theme()->m_window_header_height - m_margin / 2;
        Vector2i avail = container_size - extra;

        for (int axis = 0; axis < 2; ++axis) {
            std::vector<int>& g = grid[axis];
            const std::vector<int>& g_min = min_grid[axis];
            const std::vector<float>& stretch = axis == 0 ? m_col_stretch : m_row_stretch;

            int current_size = std::accumulate(g.begin(), g.end(), 0);
            float total_stretch = std::accumulate(stretch.begin(), stretch.end(), 0.0f);
            if (current_size < avail[axis] && total_stretch > 0) {
                // Window grew: give the extra space to the stretchy cells.
                float amt = (avail[axis] - current_size) / total_stretch;
                for (size_t i = 0; i < g.size(); ++i)
                    g[i] += (int)std::round(amt * stretch[i]);
            } else if (current_size > avail[axis]) {
                // Window shrank below the natural content size: shrink the
                // stretchy cells first, but never below the hard floor a
                // contained widget's own min_size() demands (otherwise the
                // widget refuses to shrink that far while its row/column
                // does, and later widgets get positioned on top of it).
                // If still too big after that, shrink every remaining cell
                // proportionally, respecting the same floor; anything left
                // over is genuine overflow that gets clipped, not collapsed.
                int deficit = current_size - avail[axis];
                if (total_stretch > 0) {
                    for (size_t i = 0; i < g.size() && deficit > 0; ++i) {
                        if (stretch[i] <= 0) continue;
                        int slack = g[i] - g_min[i];
                        if (slack <= 0) continue;
                        int amt = std::min(slack,
                            (int)std::round(deficit * (stretch[i] / total_stretch)));
                        g[i] -= amt;
                        deficit -= amt;
                    }
                }
                if (deficit > 0) {
                    int total_slack = 0;
                    for (size_t i = 0; i < g.size(); ++i)
                        total_slack += std::max(0, g[i] - g_min[i]);
                    if (total_slack > 0) {
                        for (size_t i = 0; i < g.size() && deficit > 0; ++i) {
                            int slack = g[i] - g_min[i];
                            if (slack <= 0) continue;
                            int amt = std::min(slack, (int)std::round(
                                deficit * ((float)slack / total_slack)));
                            g[i] -= amt;
                            deficit -= amt;
                        }
                    }
                }
            }
        }
    }

    grid[0].insert(grid[0].begin(), m_margin);
    const Window* window = dynamic_cast<const Window*>(widget);
    if (window && !window->title().empty())
        grid[1].insert(grid[1].begin(), window->theme()->m_window_header_height + m_margin / 2);
    else
        grid[1].insert(grid[1].begin(), m_margin);

    for (int axis = 0; axis < 2; ++axis) {
        for (size_t i = 1; i < grid[axis].size(); ++i)
            grid[axis][i] += grid[axis][i - 1];

        for (Widget* w : widget->children()) {
            if (!w->visible() || dynamic_cast<const Window*>(w) != nullptr)
                continue;
            Anchor anchor = this->anchor(w);

            int item_pos = grid[axis][anchor.pos[axis]];
            int cell_size = grid[axis][anchor.pos[axis] + anchor.size[axis]] - item_pos;
            int ps = w->preferred_size(ctx)[axis];
            int min_s = w->min_size()[axis];
            int max_s = w->max_size()[axis];
            int axis_max = max_s > 0 ? max_s : cell_size;
            int target_size;
            int offset = 0;
            switch (anchor.align[axis]) {
                case Alignment::Fill:
                    target_size = std::max(min_s, std::min(cell_size, axis_max));
                    break;
                case Alignment::Middle:
                    target_size = std::max(min_s, std::min(std::min(ps, axis_max), cell_size));
                    offset = (cell_size - target_size) / 2;
                    break;
                case Alignment::Maximum:
                    target_size = std::max(min_s, std::min(std::min(ps, axis_max), cell_size));
                    offset = cell_size - target_size;
                    break;
                case Alignment::Minimum:
                default:
                    target_size = std::max(min_s, std::min(std::min(ps, axis_max), cell_size));
                    break;
            }

            Vector2i pos = w->position();
            Vector2i size = w->size();
            pos[axis] = item_pos + offset;
            size[axis] = target_size;
            w->set_position(pos);
            w->set_size(size);
            w->perform_layout(ctx);
        }
    }
}

void AdvancedGridLayout::compute_layout(NVGcontext* ctx, const Widget* widget, std::vector<int>* _grid,
                                        std::vector<int>* _min_grid) const {
    Vector2i default_container = widget->parent() && widget->parent()->size() != Vector2i(0, 0)
        ? widget->parent()->size() : Vector2i(1000, 1000);
    Vector2i container_size = widget->size();
    if (container_size == Vector2i(0, 0)) container_size = default_container;

    Vector2i extra(2 * m_margin);
    const Window* window = dynamic_cast<const Window*>(widget);
    if (window && !window->title().empty())
        extra[1] += widget->theme()->m_window_header_height - m_margin / 2;

    container_size -= extra;

    for (int axis = 0; axis < 2; ++axis) {
        std::vector<int>& grid = _grid[axis];
        const std::vector<int>& sizes = axis == 0 ? m_cols : m_rows;
        const std::vector<float>& stretch = axis == 0 ? m_col_stretch : m_row_stretch;
        grid = sizes;
        std::vector<int>* min_grid = _min_grid ? &_min_grid[axis] : nullptr;
        if (min_grid) *min_grid = sizes;

        for (int phase = 0; phase < 2; ++phase) {
            for (auto pair : m_anchor) {
                const Widget* w = pair.first;
                if (!w->visible() || dynamic_cast<const Window*>(w) != nullptr)
                    continue;
                const Anchor& anchor = pair.second;
                if ((anchor.size[axis] == 1) != (phase == 0))
                    continue;

                int ps = w->preferred_size(ctx)[axis];
                int min_s = w->min_size()[axis];
                int max_s = w->max_size()[axis];
                int target_size = ps;
                if (max_s == 0) max_s = container_size[axis];
                target_size = std::max(min_s, std::min(target_size, max_s));
	struct TableTheme {
        Color header_background = Color(180, 180, 180, 255);
        Color header_text_color = Color(0, 0, 0, 255);
        std::string header_font = "sans-bold";
        int header_font_size = -1; // -1 means use default
        Color even_row_background = Color(250, 250, 250, 255);
        Color odd_row_background = Color(245, 245, 245, 255);
        Color even_column_background = Color(250, 250, 250, 255);
        Color odd_column_background = Color(245, 245, 245, 255);
        Color border_color = Color(200, 200, 200, 255);
        float border_width = 1.0f;
        bool shade_rows = true;
        bool shade_columns = false;
        bool draw_borders = true;
        bool first_row_is_header = true;
        bool first_column_is_header = false;
    };
                if (anchor.pos[axis] + anchor.size[axis] > (int)grid.size())
                    throw std::runtime_error(
                        "Advanced grid layout: widget is out of bounds: " +
                        (std::string) anchor);

                int current_size = 0;
                float total_stretch = 0;
                for (int i = anchor.pos[axis];
                    i < anchor.pos[axis] + anchor.size[axis]; ++i) {
                    if (sizes[i] == 0 && anchor.size[axis] == 1) {
                        grid[i] = std::max(grid[i], target_size);
                        // A widget with no explicit min_size() is assumed
                        // unshrinkable — its floor is its own natural size,
                        // not zero — so e.g. a fixed toolbar/button row never
                        // gets squished away to make room for a flexible
                        // sibling (like the message body) to shrink.
                        if (min_grid) (*min_grid)[i] = std::max((*min_grid)[i],
                            min_s > 0 ? min_s : target_size);
                    }
                    current_size += grid[i];
                    total_stretch += stretch[i];
                }
                if (target_size <= current_size)
                    continue;
                if (total_stretch == 0)
                    throw std::runtime_error(
                        "Advanced grid layout: no space to place widget: " +
                        (std::string) anchor);
                float amt = (target_size - current_size) / total_stretch;
                for (int i = anchor.pos[axis];
                    i < anchor.pos[axis] + anchor.size[axis]; ++i)
                    grid[i] += (int)std::round(amt * stretch[i]);
            }
        }

    }
}

/*
void AdvancedGridLayout::draw_table(NVGcontext *ctx, const Widget *widget) {
    if (!m_draw_table) return;

    std::vector<Widget*> visible_children;
    for (auto w : widget->children()) {
        if (w->visible()) visible_children.push_back(w);
    }
    if (visible_children.empty()) return;

    for (auto w : visible_children) {
        auto it = m_anchor.find(w);
        if (it == m_anchor.end()) continue;
        const Anchor &a = it->second;
        int row = a.pos[1], col = a.pos[0];

        bool is_header = (m_table_theme.first_row_is_header && row == 0) ||
                         (m_table_theme.first_column_is_header && col == 0);

        Color bg;
        if (is_header) {
            bg = m_table_theme.header_background;
        } else {
            Color row_bg = (row % 2 == 0) ? m_table_theme.even_row_background : m_table_theme.odd_row_background;
            Color col_bg = (col % 2 == 0) ? m_table_theme.even_column_background : m_table_theme.odd_column_background;
            if (m_table_theme.shade_rows && m_table_theme.shade_columns) {
                bg = Color((row_bg.r() + col_bg.r()) / 2.f, (row_bg.g() + col_bg.g()) / 2.f,
                           (row_bg.b() + col_bg.b()) / 2.f, (row_bg.a() + col_bg.a()) / 2.f);
            } else if (m_table_theme.shade_rows) {
                bg = row_bg;
            } else if (m_table_theme.shade_columns) {
                bg = col_bg;
            } else {
                bg = Color(255, 255, 255, 0); // transparent
            }
        }

        Vector2i abs_pos = widget->absolute_position() + w->position();

        nvgSave(ctx);
        nvgBeginPath(ctx);
        nvgRect(ctx, (float)abs_pos.x(), (float)abs_pos.y(), (float)w->width(), (float)w->height());
        nvgFillColor(ctx, bg);
        nvgFill(ctx);

        if (m_table_theme.draw_borders) {
            nvgStrokeColor(ctx, m_table_theme.border_color);
            nvgStrokeWidth(ctx, m_table_theme.border_width);
            nvgStroke(ctx);
        }
        nvgRestore(ctx);
    }
}
*/
void AdvancedGridLayout::draw_table(NVGcontext *ctx, const Widget *widget) {
    if (!m_draw_table) return;

    std::vector<Widget*> visible_children;
    for (auto w : widget->children()) {
        if (w->visible()) visible_children.push_back(w);
    }
    if (visible_children.empty()) return;

    int num_cols = (int)m_cols.size();
    int num_rows = (int)m_rows.size();

    // Get widget dimensions
    Vector2i widget_size = widget->size();
    Vector2i t_pos = Vector2i(0, 0);
    Vector2i offset = Vector2i(m_margin, m_margin);
    const Window* window = dynamic_cast<const Window*>(widget);
    if (window && !window->title().empty()) {
        offset.y() += window->theme()->m_window_header_height;
    }

    // Compute grid cell positions based on actual child widget positions
    std::vector<float> col_positions(num_cols + 1, 0.0f);
    std::vector<float> row_positions(num_rows + 1, 0.0f);
    col_positions[0] = offset.x();
    row_positions[0] = offset.y();

    // Initialize grid sizes from compute_layout for reference
    std::vector<int> grid[2];
    compute_layout(ctx, widget, grid);

    // Override with actual child positions
    for (auto w : visible_children) {
        auto it = m_anchor.find(w);
        if (it == m_anchor.end()) continue;
        const Anchor& a = it->second;
        int col = a.pos[0];
        int row = a.pos[1];
        Vector2i pos = w->position();
        Vector2i size = w->size();

        // Update column and row positions based on actual widget bounds
        if (col < num_cols) {
			float vcol = pos.x() + size.x() + (col < num_cols - 1 ? 1 : 0);
            col_positions[col + 1] = std::max(col_positions[col + 1], vcol);
        }
        if (row < num_rows) {
			float vrow = pos.y() + size.y() + (row < num_rows - 1 ? 1 : 0);
            row_positions[row + 1] = std::max(row_positions[row + 1], vrow);
        }
    }

    // Extend table to widget's full size if larger
    col_positions[num_cols] = std::max(col_positions[num_cols], (float)widget_size.x() - m_margin);
    row_positions[num_rows] = std::max(row_positions[num_rows], (float)widget_size.y() - m_margin);

    // Draw row backgrounds
    nvgSave(ctx);
    for (int row = 0; row < num_rows; ++row) {
        bool is_header = m_table_theme.first_row_is_header && row == 0;
        Color bg = is_header ? m_table_theme.header_background :
                   (m_table_theme.shade_rows ?
                    (row % 2 == 0 ? m_table_theme.even_row_background : m_table_theme.odd_row_background) :
                    Color(255, 255, 255, 0));

        if (bg.a() > 0) {
            nvgBeginPath(ctx);
            nvgRect(ctx, t_pos.x() + col_positions[0], t_pos.y() + row_positions[row],
                    col_positions[num_cols] - col_positions[0], row_positions[row + 1] - row_positions[row]);
            nvgFillColor(ctx, bg);
            nvgFill(ctx);
        }
    }

    // Draw column backgrounds (if enabled)
    if (m_table_theme.shade_columns) {
        for (int col = 0; col < num_cols; ++col) {
            bool is_header = m_table_theme.first_column_is_header && col == 0;
            if (is_header && m_table_theme.first_row_is_header) continue; // Skip if already drawn as row header
            Color bg = is_header ? m_table_theme.header_background :
                       (col % 2 == 0 ? m_table_theme.even_column_background : m_table_theme.odd_column_background);

            if (bg.a() > 0) {
                nvgBeginPath(ctx);
                nvgRect(ctx, t_pos.x() + col_positions[col], t_pos.y() + row_positions[0],
                        col_positions[col + 1] - col_positions[col], row_positions[num_rows] - row_positions[0]);
                nvgFillColor(ctx, bg);
                nvgFill(ctx);
            }
        }
    }

    // Draw gridlines
    if (m_table_theme.draw_borders) {
        nvgStrokeColor(ctx, m_table_theme.border_color);
        nvgStrokeWidth(ctx, m_table_theme.border_width);

        // Vertical gridlines (halfway between columns)
        for (int col = 1; col < num_cols; ++col) {
            float x = t_pos.x() + col_positions[col] - 0.5f;
            nvgBeginPath(ctx);
            nvgMoveTo(ctx, x, t_pos.y() + row_positions[0]);
            nvgLineTo(ctx, x, t_pos.y() + row_positions[num_rows]);
            nvgStroke(ctx);
        }

        // Horizontal gridlines (halfway between rows)
        for (int row = 1; row < num_rows; ++row) {
            float y = t_pos.y() + row_positions[row] - 0.5f;
            nvgBeginPath(ctx);
            nvgMoveTo(ctx, t_pos.x() + col_positions[0], y);
            nvgLineTo(ctx, t_pos.x() + col_positions[num_cols], y);
            nvgStroke(ctx);
        }

        // Draw table outline
        nvgBeginPath(ctx);
        nvgRect(ctx, t_pos.x() + col_positions[0], t_pos.y() + row_positions[0],
                col_positions[num_cols] - col_positions[0], row_positions[num_rows] - row_positions[0]);
        nvgStroke(ctx);
    }

    nvgRestore(ctx);
}

namespace {

struct FlexLineItem {
    Widget *widget = nullptr;
    FlexLayout::FlexItem flex;
    Vector2i pref = Vector2i(0, 0);
    Vector2i min_s = Vector2i(0, 0);
    Vector2i max_s = Vector2i(0, 0);
    int base = 0;
    int min_main = 0;
    int max_main = INT_MAX;
    int final_main = 0;
};

static inline AlignItems resolve_align_items(AlignItems self_align,
                                             AlignItems container_align) {
    AlignItems a = (self_align != AlignItems::Auto) ? self_align : container_align;
    return (a == AlignItems::Auto) ? AlignItems::Stretch : a;
}

/// CSS Flexbox §9.7 freeze-and-redistribute solver for a single flex line,
/// with fractional pixel remainder carry so multi-column rows don't drop
/// 1–2px on the trailing edge.
static void solve_flex_line(std::vector<FlexLineItem> &items, int avail_main,
                            int gap, bool allow_grow) {
    const int n = (int) items.size();
    if (n == 0)
        return;

    const int total_gaps = std::max(0, n - 1) * gap;
    const int avail = avail_main - total_gaps;

    int sum_base = 0;
    for (const auto &it : items)
        sum_base += it.base;

    const bool growing = (avail > sum_base);
    if (avail == sum_base || (growing && !allow_grow)) {
        for (auto &it : items)
            it.final_main = std::max(it.min_main, std::min(it.base, it.max_main));
        return;
    }

    std::vector<float> sz(n);
    std::vector<bool> frozen(n, false);
    for (int i = 0; i < n; ++i) {
        sz[i] = (float) items[i].base;
        if (growing) {
            if (items[i].flex.flex_grow <= 0.f || items[i].base >= items[i].max_main)
                frozen[i] = true;
        } else {
            if (items[i].flex.flex_shrink <= 0.f || items[i].base <= items[i].min_main)
                frozen[i] = true;
        }
    }

    std::vector<float> target(n);
    std::vector<float> clamped(n);
    for (int iter = 0; iter < n; ++iter) {
        float used_frozen = 0.f;
        float unfrozen_base = 0.f;
        float sum_grow = 0.f;
        float sum_shrink_scaled = 0.f;
        int unfrozen_count = 0;

        for (int i = 0; i < n; ++i) {
            if (frozen[i]) {
                used_frozen += sz[i];
            } else {
                ++unfrozen_count;
                unfrozen_base += (float) items[i].base;
                sum_grow += items[i].flex.flex_grow;
                sum_shrink_scaled += items[i].flex.flex_shrink *
                                     (float) std::max(1, items[i].base);
            }
        }
        if (unfrozen_count == 0)
            break;

        const float remaining = (float) avail - used_frozen - unfrozen_base;
        if ((growing && (remaining <= 0.f || sum_grow <= 0.f)) ||
            (!growing && (remaining >= 0.f || sum_shrink_scaled <= 0.f))) {
            for (int i = 0; i < n; ++i) {
                if (!frozen[i])
                    sz[i] = std::max((float) items[i].min_main,
                                     std::min((float) items[i].base,
                                              (float) items[i].max_main));
            }
            break;
        }

        float total_viol = 0.f;
        for (int i = 0; i < n; ++i) {
            if (frozen[i])
                continue;
            if (growing) {
                target[i] = (float) items[i].base +
                            remaining * (items[i].flex.flex_grow / sum_grow);
            } else {
                float weight = items[i].flex.flex_shrink *
                               (float) std::max(1, items[i].base);
                target[i] = (float) items[i].base +
                            remaining * (weight / sum_shrink_scaled);
            }
            float lo = (float) items[i].min_main;
            float hi = (float) items[i].max_main;
            clamped[i] = std::max(lo, std::min(target[i], hi));
            total_viol += clamped[i] - target[i];
        }

        if (std::fabs(total_viol) < 1e-3f) {
            for (int i = 0; i < n; ++i) {
                if (!frozen[i])
                    sz[i] = clamped[i];
            }
            break;
        }

        bool froze_any = false;
        for (int i = 0; i < n; ++i) {
            if (frozen[i])
                continue;
            if (total_viol > 0.f && clamped[i] > target[i] + 1e-4f) {
                sz[i] = (float) items[i].min_main;
                frozen[i] = true;
                froze_any = true;
            } else if (total_viol < 0.f && clamped[i] < target[i] - 1e-4f) {
                sz[i] = (float) items[i].max_main;
                frozen[i] = true;
                froze_any = true;
            }
        }
        if (!froze_any) {
            for (int i = 0; i < n; ++i) {
                if (!frozen[i])
                    sz[i] = clamped[i];
            }
            break;
        }
    }

    float accum = 0.f;
    for (int i = 0; i < n; ++i) {
        float exact = sz[i] + accum;
        int rounded = (int) std::floor(exact + 0.5f);
        rounded = std::max(items[i].min_main, std::min(rounded, items[i].max_main));
        accum = exact - (float) rounded;
        items[i].final_main = rounded;
    }
}

static std::vector<int> justify_flex_line(const std::vector<FlexLineItem> &items,
                                          int inset_main, int avail_main,
                                          int gap, JustifyContent justify) {
    const size_t n = items.size();
    std::vector<int> positions;
    positions.reserve(n);
    if (n == 0)
        return positions;

    const int total_gaps = std::max(0, (int) n - 1) * gap;
    int total_item_size = 0;
    for (const auto &it : items)
        total_item_size += it.final_main;
    const int total_used = total_item_size + total_gaps;

    int current_pos = inset_main;
    switch (justify) {
        case JustifyContent::FlexStart:
            for (size_t i = 0; i < n; ++i) {
                positions.push_back(current_pos);
                current_pos += items[i].final_main + (i + 1 < n ? gap : 0);
            }
            break;
        case JustifyContent::FlexEnd:
            current_pos = std::max(inset_main, avail_main + inset_main - total_used);
            for (size_t i = 0; i < n; ++i) {
                positions.push_back(current_pos);
                current_pos += items[i].final_main + (i + 1 < n ? gap : 0);
            }
            break;
        case JustifyContent::Center:
            current_pos = std::max(inset_main, inset_main + (avail_main - total_used) / 2);
            for (size_t i = 0; i < n; ++i) {
                positions.push_back(current_pos);
                current_pos += items[i].final_main + (i + 1 < n ? gap : 0);
            }
            break;
        case JustifyContent::SpaceBetween:
            if (n == 1) {
                positions.push_back(inset_main);
            } else {
                int extra = std::max(0, avail_main - total_item_size);
                int space_between = extra / ((int) n - 1);
                current_pos = inset_main;
                for (size_t i = 0; i < n; ++i) {
                    positions.push_back(current_pos);
                    current_pos += items[i].final_main + space_between;
                }
            }
            break;
        case JustifyContent::SpaceAround: {
            int extra = std::max(0, avail_main - total_item_size);
            int space_around = extra / (2 * (int) n);
            current_pos = inset_main + space_around;
            for (size_t i = 0; i < n; ++i) {
                positions.push_back(current_pos);
                current_pos += items[i].final_main + 2 * space_around;
            }
            break;
        }
        case JustifyContent::SpaceEvenly: {
            int extra = std::max(0, avail_main - total_item_size);
            int space_evenly = extra / ((int) n + 1);
            current_pos = inset_main + space_evenly;
            for (size_t i = 0; i < n; ++i) {
                positions.push_back(current_pos);
                current_pos += items[i].final_main + space_evenly;
            }
            break;
        }
    }
    return positions;
}

} // namespace

FlexLayout::FlexLayout(FlexDirection direction, JustifyContent justify_content,
                      AlignItems align_items, int margin, int gap)
    : m_direction(direction), m_justify_content(justify_content),
      m_align_items(align_items), m_flex_wrap(FlexWrap::NoWrap),
      m_margin(margin), m_padding_x(0), m_padding_y(0), m_gap(gap) {
}

Vector2i FlexLayout::preferred_size(NVGcontext *ctx, const Widget *widget) const {
    Vector2i size(pad_start(0) + pad_end(0), pad_start(1) + pad_end(1));

    int y_offset = 0;
    const Window *window = dynamic_cast<const Window*>(widget);
    if (window && !window->title().empty()) {
        if (!is_row_direction())
            size[1] += widget->theme()->m_window_header_height;
        else
            y_offset = widget->theme()->m_window_header_height;
    }

    std::vector<Widget*> visible_children;
    for (auto child : widget->children()) {
        if (child->visible())
            visible_children.push_back(child);
    }

    if (visible_children.empty())
        return size + Vector2i(0, y_offset);

    int main_axis_idx = main_axis();
    int cross_axis_idx = cross_axis();

    int total_main_size = 0;
    int max_cross_size = 0;

    Vector2i default_size = widget->parent() && widget->parent()->size() != Vector2i(0, 0)
        ? widget->parent()->size() : Vector2i(1000, 1000);
    Vector2i default_child_size = default_size / 2;

    for (size_t i = 0; i < visible_children.size(); ++i) {
        Widget *child = visible_children[i];
        Vector2i child_pref = flex_use_placeholder_size(child)
            ? default_child_size
            : child->preferred_size(ctx);
        Vector2i min_s = child->min_size();
        Vector2i max_s = child->max_size();

        int eff_main_min = min_s[main_axis_idx] > 0 ? min_s[main_axis_idx] : child_pref[main_axis_idx];
        int eff_cross_min = min_s[cross_axis_idx] > 0 ? min_s[cross_axis_idx] : child_pref[cross_axis_idx];

        // NOTE: Do NOT clamp preferred size DOWN to current parent size; doing so creates a one-way
        // ratchet where children stay shrunk after the container grows back. Preferred = intrinsic.
        Vector2i clamped_pref = max(child_pref, min_s);

        FlexItem flex_item = resolved_item(child);

        int main_size = flex_item.flex_basis >= 0 ? flex_item.flex_basis : clamped_pref[main_axis_idx];
        main_size = std::max(eff_main_min, std::min(main_size, max_s[main_axis_idx] > 0 ? max_s[main_axis_idx] : main_size));
        total_main_size += main_size;

        int cross_size = clamped_pref[cross_axis_idx];
        cross_size = std::max(eff_cross_min, std::min(cross_size, max_s[cross_axis_idx] > 0 ? max_s[cross_axis_idx] : cross_size));
        max_cross_size = std::max(max_cross_size, cross_size);

        if (i < visible_children.size() - 1)
            total_main_size += m_gap;
    }

    size[main_axis_idx] += total_main_size;
    size[cross_axis_idx] += max_cross_size;

    return size + Vector2i(0, y_offset);
}

Vector2i FlexLayout::preferred_size_for_width(NVGcontext *ctx, const Widget *widget,
                                              int avail_w) const {
    if (avail_w <= 0)
        return preferred_size(ctx, widget);

    Vector2i size(pad_start(0) + pad_end(0), pad_start(1) + pad_end(1));

    int y_offset = 0;
    const Window *window = dynamic_cast<const Window*>(widget);
    if (window && !window->title().empty()) {
        if (!is_row_direction())
            size[1] += widget->theme()->m_window_header_height;
        else
            y_offset = widget->theme()->m_window_header_height;
    }

    std::vector<Widget*> visible_children;
    for (auto child : widget->children()) {
        if (child->visible())
            visible_children.push_back(child);
    }
    if (visible_children.empty())
        return size + Vector2i(0, y_offset);

    const int inner_w = std::max(0, avail_w - pad_start(0) - pad_end(0));
    Vector2i default_size = widget->parent() && widget->parent()->size() != Vector2i(0, 0)
        ? widget->parent()->size() : Vector2i(1000, 1000);
    Vector2i default_child_size = default_size / 2;

    if (!is_row_direction()) {
        // Column: width is the cross axis, known up front — measure each child
        // at its constrained width so wrapping content reports exact height.
        int total_h = 0;
        int max_w = 0;
        for (size_t i = 0; i < visible_children.size(); ++i) {
            Widget *child = visible_children[i];
            Vector2i min_s = child->min_size();
            Vector2i max_s = child->max_size();
            int child_avail_w = inner_w;
            if (max_s.x() > 0)
                child_avail_w = child_avail_w > 0 ? std::min(child_avail_w, max_s.x()) : max_s.x();
            if (min_s.x() > 0 && child_avail_w > 0 && min_s.x() > child_avail_w)
                child_avail_w = min_s.x();

            Vector2i child_pref = flex_use_placeholder_size(child)
                ? default_child_size
                : child->preferred_size_for_width(ctx, child_avail_w);

            FlexItem flex_item = resolved_item(child);
            AlignItems align = resolve_align_items(flex_item.align_self, m_align_items);
            if (align != AlignItems::Stretch && !flex_use_placeholder_size(child) &&
                child_avail_w > 0) {
                int actual_w = std::max(min_s.x(), std::min(child_pref.x(), child_avail_w));
                if (actual_w > 0 && actual_w < child_avail_w)
                    child_pref = child->preferred_size_for_width(ctx, actual_w);
            }

            Vector2i clamped_pref = max(child_pref, min_s);

            int eff_h_min = min_s.y() > 0 ? min_s.y() : child_pref.y();
            int eff_w_min = min_s.x() > 0 ? min_s.x() : child_pref.x();

            int h = flex_item.flex_basis >= 0 ? flex_item.flex_basis : clamped_pref.y();
            h = std::max(eff_h_min, std::min(h, max_s.y() > 0 ? max_s.y() : h));
            total_h += h;

            int w = clamped_pref.x();
            w = std::max(eff_w_min, std::min(w, max_s.x() > 0 ? max_s.x() : w));
            max_w = std::max(max_w, w);

            if (i + 1 < visible_children.size())
                total_h += m_gap;
        }
        size.x() += max_w;
        size.y() += total_h;
        return size + Vector2i(0, y_offset);
    }

    // Row: solve horizontal widths (with optional wrapping) against `inner_w`,
    // then query each child's wrapped height at its solved column width.
    std::vector<FlexLineItem> all_items;
    all_items.reserve(visible_children.size());
    bool any_explicit_basis_grow = false;

    for (Widget *child : visible_children) {
        FlexLineItem it;
        it.widget = child;
        it.flex = resolved_item(child);
        it.min_s = child->min_size();
        it.max_s = child->max_size();
        it.pref = flex_use_placeholder_size(child)
            ? default_child_size
            : child->preferred_size(ctx);

        const bool has_basis = it.flex.flex_basis >= 0 || it.flex.flex_basis_pct >= 0.f;
        const bool flexible = it.flex.flex_grow > 0.f || has_basis;
        if (has_basis && it.flex.flex_grow > 0.f)
            any_explicit_basis_grow = true;

        int eff_min = it.min_s.x();
        if (!flexible)
            eff_min = it.min_s.x() > 0 ? it.min_s.x() : it.pref.x();

        Vector2i clamped_pref = max(it.pref, it.min_s);
        int base_w;
        if (it.flex.flex_basis_pct >= 0.f && inner_w > 0)
            base_w = (int) std::lround((float) inner_w * (it.flex.flex_basis_pct / 100.0f));
        else if (it.flex.flex_basis >= 0)
            base_w = it.flex.flex_basis;
        else
            base_w = clamped_pref.x();

        int max_w = it.max_s.x() > 0 ? it.max_s.x() : INT_MAX;
        if (max_w < eff_min)
            max_w = eff_min;
        base_w = std::max(eff_min, std::min(base_w, max_w));

        it.base = base_w;
        it.min_main = flexible ? it.min_s.x() : eff_min;
        it.max_main = std::max(max_w, it.min_main);
        all_items.push_back(std::move(it));
    }

    std::vector<std::vector<FlexLineItem>> lines;
    if (m_flex_wrap != FlexWrap::NoWrap && inner_w > 0) {
        int cur_w = 0;
        for (auto &it : all_items) {
            if (it.min_s.x() <= 0 && it.flex.flex_shrink > 0.f && it.base > inner_w)
                it.min_main = 0;
            int hyp = std::min(it.base, inner_w);
            int need = (lines.empty() || lines.back().empty()) ? hyp : cur_w + m_gap + hyp;
            if (!lines.empty() && !lines.back().empty() && need > inner_w) {
                lines.emplace_back();
                cur_w = 0;
            }
            if (lines.empty())
                lines.emplace_back();
            cur_w = lines.back().empty() ? hyp : cur_w + m_gap + hyp;
            lines.back().push_back(std::move(it));
        }
    } else {
        lines.push_back(std::move(all_items));
    }

    const int cgap = effective_cross_gap();
    int max_line_w = 0;
    int total_h = 0;

    for (size_t li = 0; li < lines.size(); ++li) {
        auto &line = lines[li];
        int intrinsic_line_w = std::max(0, (int) line.size() - 1) * m_gap;
        for (const auto &it : line)
            intrinsic_line_w += it.base;

        solve_flex_line(line, inner_w, m_gap, any_explicit_basis_grow);

        int line_w = std::max(0, (int) line.size() - 1) * m_gap;
        int line_h = 0;
        for (auto &it : line) {
            line_w += it.final_main;
            if (!flex_use_placeholder_size(it.widget) && it.final_main > 0) {
                Vector2i fitted = it.widget->preferred_size_for_width(ctx, it.final_main);
                it.pref.y() = fitted.y();
            }
            int h = std::max(it.pref.y(), it.min_s.y());
            if (it.max_s.y() > 0)
                h = std::min(h, std::max(it.max_s.y(), it.min_s.y()));
            line_h = std::max(line_h, h);
        }
        /* Never let flex_grow inflate a Row's reported preferred width up to
         * inner_w — an AlignItems::Center ancestor (like a centered email
         * card table) needs the Row's intrinsic width so it stays centered
         * instead of expanding to full pane width. */
        max_line_w = std::max(max_line_w, std::min(intrinsic_line_w, line_w));
        total_h += line_h;
        if (li + 1 < lines.size())
            total_h += cgap;
    }

    size.x() += max_line_w;
    size.y() += total_h;
    return size + Vector2i(0, y_offset);
}

void FlexLayout::perform_layout(NVGcontext *ctx, Widget *widget) const {
    Vector2i default_container = widget->parent() && widget->parent()->size() != Vector2i(0, 0)
        ? widget->parent()->size() : Vector2i(1000, 1000);
    Vector2i container_size = widget->size();
    if (container_size == Vector2i(0, 0)) container_size = default_container;

    int y_offset = 0;
    const Window *window = dynamic_cast<const Window*>(widget);
    if (window && !window->title().empty()) {
        y_offset = widget->theme()->m_window_header_height;
        container_size.y() -= y_offset;
    }

    std::vector<Widget*> visible_children;
    for (auto child : widget->children()) {
        if (child->visible())
            visible_children.push_back(child);
    }

    if (visible_children.empty())
        return;

    const int main_axis_idx = main_axis();
    const int cross_axis_idx = cross_axis();
    const int inset_main = pad_start(main_axis_idx);
    const int inset_cross = pad_start(cross_axis_idx);
    const int inset_cross_end = pad_end(cross_axis_idx);

    const int available_main_space = container_size[main_axis_idx] - inset_main - pad_end(main_axis_idx);
    const int available_cross_space = container_size[cross_axis_idx] - inset_cross - inset_cross_end;

    Vector2i default_child_size = default_container / 2; // Default for ScrollPanel/Window

    std::vector<FlexLineItem> all_items;
    all_items.reserve(visible_children.size());

    for (Widget *child : visible_children) {
        FlexLineItem it;
        it.widget = child;
        it.flex = resolved_item(child);
        // layout_min_size drops the height floor to 0 during SlideUp/SlideDown
        it.min_s = child->layout_min_size();
        it.max_s = child->max_size();

        if (flex_use_placeholder_size(child)) {
            it.pref = default_child_size;
        } else if (!is_row_direction() && available_cross_space > 0) {
            // Column: cross axis is width, already known — measure child at its
            // constrained width so wrapping content reports exact height.
            int child_avail_w = available_cross_space;
            if (it.max_s.x() > 0)
                child_avail_w = std::min(child_avail_w, it.max_s.x());
            if (it.min_s.x() > 0 && it.min_s.x() > child_avail_w)
                child_avail_w = it.min_s.x();
            it.pref = child->layout_preferred_size_for_width(ctx, child_avail_w);
            AlignItems align = resolve_align_items(it.flex.align_self, m_align_items);
            if (align != AlignItems::Stretch) {
                int actual_w = std::max(it.min_s.x(), std::min(it.pref.x(), child_avail_w));
                if (actual_w > 0 && actual_w < child_avail_w)
                    it.pref = child->layout_preferred_size_for_width(ctx, actual_w);
            }
        } else {
            // layout_preferred_size honors animation overrides (SlideUp/SlideDown)
            it.pref = child->layout_preferred_size(ctx);
        }

        // Flexible items (grow > 0 or explicit flex-basis) use only the user min as
        // floor — like CSS `min-height: 0` on flex children. Using preferred as a
        // floor (CSS min:auto) ratchets: widgets whose preferred_size() returns
        // current m_size (EmailListView, empty panes, Split aggregates) can never
        // shrink, so resizes push sibling panes out of view / leave empty strips.
        const bool has_basis = it.flex.flex_basis >= 0 || it.flex.flex_basis_pct >= 0.f;
        const bool flexible = it.flex.flex_grow > 0.f || has_basis;
        int eff_main_min = it.min_s[main_axis_idx];
        if (!flexible && !child->animation_overrides_layout_size())
            eff_main_min = it.min_s[main_axis_idx] > 0 ? it.min_s[main_axis_idx]
                                                        : it.pref[main_axis_idx];

        // NOTE: Do NOT clamp preferred DOWN to available container space.
        Vector2i clamped_pref = max(it.pref, it.min_s);

        int base_size;
        if (it.flex.flex_basis_pct >= 0.f && available_main_space > 0)
            base_size = (int) std::lround((float) available_main_space *
                                          (it.flex.flex_basis_pct / 100.0f));
        else if (it.flex.flex_basis >= 0)
            base_size = it.flex.flex_basis;
        else
            base_size = clamped_pref[main_axis_idx];

        int axis_max = it.max_s[main_axis_idx] > 0 ? it.max_s[main_axis_idx] : INT_MAX;
        if (axis_max < eff_main_min)
            axis_max = eff_main_min;
        base_size = std::max(eff_main_min, std::min(base_size, axis_max));

        int axis_min;
        if (child->animation_overrides_layout_size() || flexible)
            axis_min = it.min_s[main_axis_idx];
        else
            axis_min = it.min_s[main_axis_idx] > 0 ? it.min_s[main_axis_idx]
                                                   : it.pref[main_axis_idx];

        it.base = base_size;
        it.min_main = axis_min;
        it.max_main = std::max(axis_max, axis_min);
        all_items.push_back(std::move(it));
    }

    const bool wrapping = (m_flex_wrap != FlexWrap::NoWrap && available_main_space > 0);
    std::vector<std::vector<FlexLineItem>> lines;
    if (wrapping) {
        int cur_main = 0;
        for (auto &it : all_items) {
            // In a wrapping container, a single item without an explicit min
            // should shrink to fit the line rather than overflow.
            if (it.min_s[main_axis_idx] <= 0 && it.flex.flex_shrink > 0.f &&
                it.base > available_main_space)
                it.min_main = 0;
            int hyp = std::min(it.base, available_main_space);
            int need = (lines.empty() || lines.back().empty())
                           ? hyp : cur_main + m_gap + hyp;
            if (!lines.empty() && !lines.back().empty() && need > available_main_space) {
                lines.emplace_back();
                cur_main = 0;
            }
            if (lines.empty())
                lines.emplace_back();
            cur_main = lines.back().empty() ? hyp : cur_main + m_gap + hyp;
            lines.back().push_back(std::move(it));
        }
    } else {
        lines.push_back(std::move(all_items));
    }

    // Solve each line's main sizes and (for Row) re-measure wrapped child heights.
    std::vector<int> line_cross_sizes(lines.size(), 0);
    for (size_t li = 0; li < lines.size(); ++li) {
        auto &line = lines[li];
        solve_flex_line(line, available_main_space, m_gap, true);

        int lc = 0;
        for (auto &it : line) {
            if (is_row_direction() && !flex_use_placeholder_size(it.widget) &&
                it.final_main > 0) {
                Vector2i fitted = it.widget->layout_preferred_size_for_width(ctx, it.final_main);
                it.pref.y() = fitted.y();
            }
            int csz = std::max(it.pref[cross_axis_idx], it.min_s[cross_axis_idx]);
            if (it.max_s[cross_axis_idx] > 0)
                csz = std::min(csz, std::max(it.max_s[cross_axis_idx], it.min_s[cross_axis_idx]));
            lc = std::max(lc, csz);
        }
        line_cross_sizes[li] = lc;
    }

    if (wrapping && m_flex_wrap == FlexWrap::WrapReverse) {
        std::reverse(lines.begin(), lines.end());
        std::reverse(line_cross_sizes.begin(), line_cross_sizes.end());
    }

    const int cgap = effective_cross_gap();
    int cross_cursor = inset_cross;

    for (size_t li = 0; li < lines.size(); ++li) {
        auto &line = lines[li];
        std::vector<int> positions =
            justify_flex_line(line, inset_main, available_main_space, m_gap, m_justify_content);

        if (is_reverse_direction()) {
            std::reverse(positions.begin(), positions.end());
            std::reverse(line.begin(), line.end());
            for (size_t i = 0; i < positions.size(); ++i)
                positions[i] = container_size[main_axis_idx] - positions[i] - line[i].final_main;
        }

        const int slot_cross_start = wrapping ? cross_cursor : inset_cross;
        const int slot_cross_space = wrapping ? line_cross_sizes[li] : available_cross_space;
        const int slot_cross_end = wrapping
            ? (cross_cursor + line_cross_sizes[li])
            : (container_size[cross_axis_idx] - inset_cross_end);

        for (size_t i = 0; i < line.size(); ++i) {
            const auto &it = line[i];
            Widget *child = it.widget;
            Vector2i child_pos = child->position();
            Vector2i child_size = child->size();

            child_pos[main_axis_idx] = positions[i];
            child_size[main_axis_idx] = it.final_main;

            AlignItems align = resolve_align_items(it.flex.align_self, m_align_items);

            int cross_size = it.pref[cross_axis_idx];
            // Non-stretch: preferred as soft min when user min unset (min:auto).
            // Stretch: only explicit min — must track container, not last-frame size.
            int cross_min = it.min_s[cross_axis_idx];
            if (align != AlignItems::Stretch &&
                !child->animation_overrides_layout_size() &&
                cross_min <= 0)
                cross_min = it.pref[cross_axis_idx];
            int cross_max = it.max_s[cross_axis_idx] > 0 ? it.max_s[cross_axis_idx]
                                                         : slot_cross_space;
            /* Never overflow the container — max-width:600px in a 400px pane
             * must shrink, or HTML email paints over sibling split panes. */
            if (slot_cross_space > 0)
                cross_max = std::min(cross_max, slot_cross_space);
            cross_size = std::max(cross_min, std::min(cross_size, cross_max));

            switch (align) {
                case AlignItems::FlexStart:
                case AlignItems::Baseline:
                    child_pos[cross_axis_idx] = slot_cross_start;
                    child_size[cross_axis_idx] = cross_size;
                    break;
                case AlignItems::FlexEnd:
                    child_pos[cross_axis_idx] = slot_cross_end - cross_size;
                    child_size[cross_axis_idx] = cross_size;
                    break;
                case AlignItems::Center:
                    /* An explicit min==max width (a fixed-width card) can
                     * still exceed slot_cross_space despite the "never
                     * overflow" clamp above, since min wins over max when
                     * min > max. Floor at slot_cross_start so worst case
                     * matches FlexStart instead of clipping off the left. */
                    child_pos[cross_axis_idx] = std::max(
                        slot_cross_start,
                        slot_cross_start + (slot_cross_space - cross_size) / 2);
                    child_size[cross_axis_idx] = cross_size;
                    break;
                case AlignItems::Stretch:
                case AlignItems::Auto: {
                    int floor = it.min_s[cross_axis_idx] > 0 ? it.min_s[cross_axis_idx] : 0;
                    int ceil = it.max_s[cross_axis_idx] > 0 ? it.max_s[cross_axis_idx]
                                                            : slot_cross_space;
                    child_pos[cross_axis_idx] = slot_cross_start;
                    child_size[cross_axis_idx] =
                        std::max(floor, std::min(slot_cross_space, ceil));
                    break;
                }
            }

            if (y_offset > 0)
                child_pos.y() += y_offset;

            child->set_position(child_pos);
            child->set_size(child_size);
            child->perform_layout(ctx);
        }

        if (wrapping)
            cross_cursor += line_cross_sizes[li] + cgap;
    }
}

NAMESPACE_END(nanogui)
