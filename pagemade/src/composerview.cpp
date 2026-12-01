/*
 * pagemade/composerview.cpp — see composerview.h.
 */
#include "composerview.h"
#include "layout_templates.h"
#include "plugin/svg_export.h"
#include "plugin/svg_place.h"
#include "render_nvg.h"
#include "uri.h"
#include "vector.h"

#include <nanogui/clipboard.h>
#include <nanogui/fscompat.h>
#include <nanogui/screen.h>
#include <nanogui/zoomscrollpanel.h>
#include <nanovg.h>
#include <GLFW/glfw3.h>

#include <algorithm>
#include <filesystem>
#include <cctype>
#include <chrono>
#include <map>
#include <system_error>
#include <thread>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include "bg_worker.h"

using namespace nanogui;
using namespace pagemade;

namespace {

constexpr float kPasteboard = 216.f;    // pasteboard margin around the pages, points
constexpr float kMinBlock   = 12.f;     // smallest item, points
constexpr float kMinDraw    = 2.f;      // a drawing drag shorter than this is a click
constexpr float kHandlePx   = 7.f;      // handle sizes are in screen pixels
constexpr float kTabWPx     = 18.f, kTabHPx = 9.f;
constexpr float kPickPx     = 4.f;      // how near an outline or line counts as on it
constexpr float kSnapPx     = 5.f;      // how near a guide snaps
/* selected_groups' key for the box around a selection of two or more
 * units (items or groups), resized as one */
constexpr uint32_t kSelectionBox = 0xFFFFFFFFu;
constexpr float kPi         = 3.14159265f;

const NVGcolor kPasteboardColor = nvgRGB(214, 214, 214);
const NVGcolor kMasterPasteboardColor = nvgRGB(228, 214, 188);
const NVGcolor kPreviewPasteboard = nvgRGB(118, 118, 122);   // Preview: neutral, darker
const NVGcolor kMasterAmber = nvgRGB(220, 140, 20);

size_t page_under(const std::vector<PageSlot> &slots, float x, float y,
                  float pw, float ph, size_t fallback) {
    for (const PageSlot &sl : slots)
        if (x >= sl.x && y >= sl.y && x <= sl.x + pw && y <= sl.y + ph)
            return sl.index;
    size_t best = fallback;
    float best_d = 1e30f;
    for (const PageSlot &sl : slots) {
        const float dx = x - (sl.x + pw * 0.5f);
        const float dy = y - (sl.y + ph * 0.5f);
        const float d = dx * dx + dy * dy;
        if (d < best_d) {
            best_d = d;
            best = sl.index;
        }
    }
    return best;
}

void arrangement(float gap, const PageDoc &doc, size_t current, PageView view,
                 std::vector<PageSlot> &slots, float &w, float &h) {
    if (doc.editing_master) {
        /* A master: its one page, or its spread side by side (meeting at
         * the spine with facing pages), whatever the view */
        slots.clear();
        const float pw = std::max(1.f, doc.setup.width), ph = std::max(1.f, doc.setup.height);
        const float split = doc.setup.facing ? 0.f : gap;
        slots.push_back({0, 0.f, 0.f});
        w = pw;
        h = ph;
        if (doc.pages.size() >= 2) {
            slots.push_back({1, pw + split, 0.f});
            w = pw * 2.f + split;
        }
        (void) current;
        (void) view;
        return;
    }
    arrange_pages(doc.setup, doc.pages.size(), current, view, slots, w, h, gap);
}

/* Styles of the runs that overlap [a, b). An empty paragraph contributes
 * its one run, which is what the next character typed there will use. */
void visit_styles(const Story &s, TextPos a, TextPos b,
                  const std::function<void(const CharStyle &)> &fn) {
    a = clamp(s, a);
    b = clamp(s, b);
    if (b < a)
        std::swap(a, b);
    for (size_t pi = a.para; pi <= b.para && pi < s.paragraphs.size(); ++pi) {
        const Paragraph &p = s.paragraphs[pi];
        uint32_t from = pi == a.para ? a.byte : 0;
        uint32_t to = pi == b.para ? b.byte : para_length(p);
        if (para_length(p) == 0) {
            if (!p.runs.empty())
                fn(p.runs.front().style);
            continue;
        }
        uint32_t acc = 0;
        for (const Run &r : p.runs) {
            uint32_t next = acc + (uint32_t) r.text.size();
            if (next > from && acc < to)
                fn(r.style);
            acc = next;
        }
    }
}
const NVGcolor kMarginGuide     = nvgRGB(230, 60, 200);    // magenta
const NVGcolor kColumnGuide     = nvgRGB(40, 110, 230);    // blue
const NVGcolor kBlockOutline    = nvgRGBA(0, 0, 0, 40);
const NVGcolor kOversetRed      = nvgRGB(220, 30, 30);

/* How much a transform scales lengths (1 for moves and turns). */
float item_scale(const Transform &t) {
    float s = std::sqrt(std::fabs(t.a * t.d - t.b * t.c));
    return s > 1e-6f ? s : 1.f;
}

float dist_to_segment(Point p, Point a, Point b) {
    const float vx = b.x - a.x, vy = b.y - a.y;
    const float len2 = vx * vx + vy * vy;
    float t = len2 > 0 ? ((p.x - a.x) * vx + (p.y - a.y) * vy) / len2 : 0.f;
    t = std::clamp(t, 0.f, 1.f);
    const float dx = p.x - (a.x + t * vx), dy = p.y - (a.y + t * vy);
    return std::sqrt(dx * dx + dy * dy);
}

bool is_line(const Item &it) {
    const Shape *sh = it.shape();
    return sh && sh->kind == Shape::Kind::Line;
}

bool is_path(const Item &it) {
    const Shape *sh = it.shape();
    return sh && sh->kind == Shape::Kind::Path;
}

float pdist(Point a, Point b) { return std::hypot(b.x - a.x, b.y - a.y); }

/* `p` turned onto the nearest 45 degree step from `from` */
Point constrain_45(Point from, Point p) {
    const float dx = p.x - from.x, dy = p.y - from.y;
    const float ang = std::round(std::atan2(dy, dx) / (kPi / 4)) * (kPi / 4);
    const float len = std::hypot(dx, dy);
    return {from.x + len * std::cos(ang), from.y + len * std::sin(ang)};
}


/* The handle's position in item space. */
Point handle_point(const Item &it, int h) {
    switch (h) {
    case 2: return {it.w, 0};              // TopRight
    case 3: return {0, it.h};              // BottomLeft
    case 4: return {it.w, it.h};           // BottomRight
    case 5: return {it.w * 0.5f, it.h};    // Windowshade
    case 6: return {it.w * 0.5f, 0};       // Top
    case 7: return {it.w * 0.5f, it.h};    // Bottom
    case 8: return {0, it.h * 0.5f};       // Left
    case 9: return {it.w, it.h * 0.5f};    // Right
    default: return {0, 0};                // TopLeft
    }
}

} // namespace

ComposerView::ComposerView(Widget *parent, const FontLibrary *fonts, const Hyphenator *hyphenator)
    : Widget(parent), m_fonts(fonts), m_hyphenator(hyphenator) {
    set_live(true);   // zoom-dependent hairlines; never bake into a parent's draw list
    m_blink_thread = std::thread([this] { blink_loop(); });
}

ComposerView::~ComposerView() {
    m_load_gate->open.store(false);      // results still on their way are dropped
    {
        std::lock_guard<std::mutex> lock(m_blink_mutex);
        m_blink_stop = true;
    }
    m_blink_cv.notify_all();
    if (m_blink_thread.joinable())
        m_blink_thread.join();
}

/* ---- The caret's blink ---------------------------------------------------- */

namespace {
constexpr double kBlinkIdle = 0.5;       // solid this long after a change
constexpr double kBlinkHalf = 0.53;      // then on and off this long each
constexpr double kBlinkStop = 30.0;      // and solid again after this long idle
} // namespace

bool ComposerView::caret_visible_now() {
    const double t = glfwGetTime() - m_caret_moved.load();
    if (t < kBlinkIdle || t > kBlinkStop)
        return true;
    /* Off first, so the blink starts by going out */
    return ((long long) ((t - kBlinkIdle) / kBlinkHalf)) % 2 == 1;
}

void ComposerView::note_caret_state() {
    CaretSeen now;
    now.version = m_version;
    now.story = m_edit_story;
    now.para = m_caret.para;
    now.byte = m_caret.byte;
    now.anchor_para = m_anchor.para;
    now.anchor_byte = m_anchor.byte;
    now.focused = focused();
    if (!(now == m_caret_seen)) {
        m_caret_seen = now;
        m_caret_moved.store(glfwGetTime());
    }
    m_blink_screen.store(screen());
}

void ComposerView::blink_loop() {
    std::unique_lock<std::mutex> lock(m_blink_mutex);
    bool shown = true;
    while (!m_blink_stop) {
        m_blink_cv.wait_for(lock, std::chrono::milliseconds(40));
        if (m_blink_stop)
            break;
        if (!m_blink_wanted.load())
            continue;
        const double t = glfwGetTime() - m_caret_moved.load();
        bool on = true;
        if (t >= kBlinkIdle && t <= kBlinkStop)
            on = ((long long) ((t - kBlinkIdle) / kBlinkHalf)) % 2 == 1;
        if (on != shown) {
            shown = on;
            if (nanogui::Screen *s = m_blink_screen.load())
                s->redraw();             // thread-safe: a flag and an empty event
        }
    }
}

BackgroundWorker &ComposerView::loader() {
    if (!m_loader)
        m_loader = std::make_unique<BackgroundWorker>();
    return *m_loader;
}

BackgroundWorker &ComposerView::importer() {
    if (!m_importer)
        m_importer = std::make_unique<BackgroundWorker>();
    return *m_importer;
}

void ComposerView::set_document(PageDoc doc) {
    if (m_story_mode) {                  // a new document: no draft of the old one
        m_story_mode = false;
        m_story_saved = PageDoc();
        m_story_comp = Composition();
        m_story_segs.clear();
        if (on_story_mode_change)
            on_story_mode_change();
    }
    /* Reads and imports asked for by the previous document are dropped when
       they come back: its picture ids mean other pictures now. */
    ++m_doc_epoch;
    if (NVGcontext *ctx = screen() ? screen()->nvg_context() : nullptr) {
        for (auto &kv : m_inline_tex)
            if (kv.second.id)
                nvgDeleteImage(ctx, kv.second.id);
    }
    m_inline_tex.clear();
    m_inline_want.clear();
    m_inline_ready.clear();
    if (m_loader)
        m_loader->drop_if([](const std::string &) { return true; });
    m_load_want.clear();
    m_load_failed.clear();
    m_probing.clear();
    m_last_live.clear();
    m_pen = PenDraw();
    m_pen_edit = PenEdit();
    m_doc = std::move(doc);
    m_doc.end_master_edit();             // never opened mid-edit
    m_doc.end_linked_edit();
    m_doc.sync_masters();
    m_shown_setup = m_doc.setup;
    m_shown_master = 0;
    m_shown_linked = false;
    m_mode_snapshot_valid = false;
    m_mode_snapshot = PageDoc();
    m_page = 0;
    m_sel.clear();
    m_edit_story = 0;
    m_selecting = false;
    m_undo.clear();
    m_redo.clear();
    m_burst_open = false;
    m_version = m_clean_version = ++m_next_version;   // as loaded: unmodified
    recompose();
    selection_changed();
    if (on_document_change)
        on_document_change();
}

void ComposerView::select(ItemId id) {
    m_sel.clear();
    if (id && m_doc.find_item(id))
        m_sel = with_groups({id});
    selection_changed();
}

std::vector<ItemId> ComposerView::with_groups(const std::vector<ItemId> &ids) const {
    std::vector<ItemId> out;
    for (ItemId id : ids)
        for (ItemId m : m_doc.group_members(id))
            if (std::find(out.begin(), out.end(), m) == out.end())
                out.push_back(m);
    return out;
}

void ComposerView::select_frame(size_t story, size_t frame) {
    if (story < m_doc.stories.size() && frame < m_doc.stories[story].thread.size())
        select(m_doc.stories[story].thread[frame]);
}

bool ComposerView::show_text(StoryId story, TextPos a, TextPos b) {
    const size_t si = m_doc.story_index(story);
    if (si == SIZE_MAX)
        return false;
    flush_deferred();
    const StoryEntry &se = m_doc.stories[si];
    a = clamp(se.story, a);
    b = clamp(se.story, b);
    if (m_story_mode) {
        /* Found in this story or another: the column shows that one, the
         * draft taking in its edits too */
        const bool other = story != m_edit_story;
        m_edit_story = story;
        m_anchor = a;
        m_caret = b;
        m_typing_on = false;
        m_goal_x = -1.f;
        m_burst_open = false;
        if (other) {
            layout_story_view();
            story_panel_relayout();
            if (on_story_mode_change)
                on_story_mode_change();      // the bar names the story
        }
        m_story_follow = true;
        selection_changed();
        if (screen())
            screen()->redraw();
        return true;
    }
    /* The frame the range starts in, and its page */
    ItemId frame = se.thread.empty() ? 0 : se.thread.front();
    Caret at;
    if (si < m_comp.size()) {
        at = caret_at(m_comp[si], se.story, a);
        if (at.valid() && m_comp[si].lines[at.line].frame < se.thread.size())
            frame = se.thread[m_comp[si].lines[at.line].frame];
    }
    size_t page = m_page;
    const Item *it = frame ? m_doc.find_item(frame, &page) : nullptr;
    if (it && page != m_page)
        show_page(page);
    set_tool(Tool::Text);
    m_edit_story = story;
    m_anchor = a;
    m_caret = b;
    m_typing_on = false;
    m_goal_x = -1.f;
    m_burst_open = false;
    /* Scroll it into view: centered when it isn't already on screen */
    if (it && at.valid()) {
        if (auto *panel = dynamic_cast<ZoomScrollPanel *>(parent())) {
            const Point p = it->xf.apply({at.x, (at.top + at.bottom) * 0.5f});
            const Vector2f slot = page_slot_offset(page);
            const Vector2f o = page_origin();
            const double z = panel->zoom();
            const double lx = (o.x() + slot.x() + p.x) * z, ly = (o.y() + slot.y() + p.y) * z;
            const ZoomScrollPanel::Vector2d pan = panel->pan_offset();
            const double sx = pan.x() + lx, sy = pan.y() + ly;
            const double mx = panel->width() * 0.1, my = panel->height() * 0.1;
            if (sx < mx || sx > panel->width() - mx || sy < my || sy > panel->height() - my)
                panel->set_pan_offset(ZoomScrollPanel::Vector2d(panel->width() * 0.5 - lx,
                                                                panel->height() * 0.5 - ly));
        }
    }
    selection_changed();
    if (screen())
        screen()->redraw();
    return true;
}

void ComposerView::story_text_changed(StoryId story) {
    if (const StoryEntry *se = m_doc.find_story(story); se && story == m_edit_story) {
        m_caret = clamp(se->story, m_caret);
        m_anchor = clamp(se->story, m_anchor);
    }
    m_burst_open = false;
    m_typing_on = false;
    recompose_story(story);
    if (screen())
        screen()->redraw();
}

bool ComposerView::is_selected(ItemId id) const {
    return std::find(m_sel.begin(), m_sel.end(), id) != m_sel.end();
}

void ComposerView::selection_changed() {
    m_pending_selection = false;
    if (m_doc.linked_editing() != m_shown_linked) {
        /* Edit Master Here began or ended under an operation (a page
         * change syncs the masters): the mode bar follows */
        m_shown_linked = m_doc.linked_editing();
        if (!m_shown_linked) {
            m_mode_snapshot_valid = m_doc.editing_master != 0 && m_mode_snapshot_valid;
            /* It put new items on the Master layer; ended by the way (a page
             * change, a master applied), the layer before comes back too */
            if (!m_doc.editing_master && m_doc.active_layer == m_doc.master_layer() &&
                m_doc.find_layer(m_layer_before_linked))
                m_doc.active_layer = m_layer_before_linked;
        }
        if (on_master_edit_change)
            on_master_edit_change();
    }
    if (on_selection_change)
        on_selection_change();
}

void ComposerView::defer_recompose(ItemId frame) {
    const StoryEntry *se = m_doc.story_of(frame);
    const size_t si = se ? m_doc.story_index(se->id) : SIZE_MAX;
    if (si == SIZE_MAX || m_comp.size() != m_doc.stories.size())
        m_pending_full = true;
    else
        m_pending_stories.insert(si);
}

void ComposerView::defer_selection_changed() {
    m_pending_selection = true;
}

void ComposerView::flush_deferred() {
    if (m_pending_full || m_comp.size() != m_doc.stories.size()) {
        if (m_pending_full || !m_pending_stories.empty())
            recompose();
    } else if (!m_pending_stories.empty()) {
        for (size_t si : m_pending_stories)
            if (si < m_doc.stories.size())
                m_comp[si] = compose_entry(m_doc.stories[si]);
        m_pending_stories.clear();
        if (m_story_mode)
            layout_story_view();
        if (on_recompose)
            on_recompose();
    }
    if (m_pending_selection)
        selection_changed();
}

Bounds ComposerView::selection_bounds() const {
    /* The selection can span pages: each item's box in the current page's
     * coordinates */
    Bounds b;
    for (ItemId id : m_sel) {
        size_t pg = 0;
        if (const Item *it = m_doc.find_item(id, &pg)) {
            const Bounds ib = item_bounds(*it);
            if (ib.empty())
                continue;
            const Point d = page_shift(pg, m_page);
            b.add(Point{ib.x0 + d.x, ib.y0 + d.y});
            b.add(Point{ib.x1 + d.x, ib.y1 + d.y});
        }
    }
    return b;
}

/* ---- Undo --------------------------------------------------------------- */

void ComposerView::bump_version() {
    m_version = ++m_next_version;
    if (on_document_change)
        on_document_change();
}

void ComposerView::push_snapshot(PageDoc doc, uint64_t version) {
    m_undo.push_back({std::move(doc), version});
    if (m_undo.size() > 100 && !m_story_mode)   // a story draft keeps its base
        m_undo.pop_front();
    m_redo.clear();
    bump_version();
}

void ComposerView::push_undo() {
    if (continues_run())
        bump_version();                  // same undo step, but a changed document
    else
        push_snapshot(m_doc, m_version);
    m_merged_key = m_merge_key;
    m_merged_version = m_version;
}

void ComposerView::will_edit(bool burst) {
    if (!burst || !m_burst_open)
        push_undo();
    else
        bump_version();                  // same undo step, but a changed document
    m_burst_open = burst;
}

void ComposerView::mark_clean() {
    m_clean_version = m_version;
    m_burst_open = false;                // the next keystroke starts a new step
    m_merged_key = nullptr;
    if (on_document_change)
        on_document_change();
}

void ComposerView::restore_snapshot() {
    m_pen = PenDraw();                   // an unfinished path goes with the undo
    m_pen_edit.grab = PenGrab::None;
    m_pen_edit.node = -1;
    m_burst_open = false;
    m_selecting = false;
    m_placing = false;
    m_rotating = false;
    m_marquee = false;
    m_creating = false;
    m_drag = Handle::None;
    if (m_doc.pages.empty())
        m_doc.pages.emplace_back();
    if (m_page >= m_doc.pages.size())
        m_page = m_doc.pages.size() - 1;
    /* Keep a selection whose items still exist. If they all sit on one
     * page, follow them — a cross-page move undoes back to that page. */
    m_sel.erase(std::remove_if(m_sel.begin(), m_sel.end(),
                               [&](ItemId id) { return !m_doc.find_item(id); }),
                m_sel.end());
    drop_uneditable();                   // nor ones on a layer hidden or locked since
    size_t home = SIZE_MAX;
    bool one_page = !m_sel.empty();
    for (ItemId id : m_sel) {
        size_t pg = 0;
        m_doc.find_item(id, &pg);
        if (home == SIZE_MAX)
            home = pg;
        else if (pg != home)
            one_page = false;
    }
    if (one_page && home != SIZE_MAX && home != m_page)
        m_page = home;
    if (m_edit_story && !m_doc.find_story(m_edit_story))
        m_edit_story = 0;
    if (Story *s = edit_story()) {
        m_caret = clamp(*s, m_caret);
        m_anchor = clamp(*s, m_anchor);
    } else {
        m_typing_on = false;
    }
    recompose();
    selection_changed();
    if (on_page_change)
        on_page_change();
    check_setup_change();                // undoing Document Setup resizes the pasteboard
    if (screen())
        screen()->redraw();
}

void ComposerView::check_setup_change() {
    const PageSetup &s = m_doc.setup, &o = m_shown_setup;
    const bool master_changed = m_doc.editing_master != m_shown_master;
    const bool changed = s.width != o.width || s.height != o.height || s.facing != o.facing ||
                         s.bleed != o.bleed || master_changed;
    m_shown_setup = s;
    m_shown_master = m_doc.editing_master;
    const bool linked_changed = m_doc.linked_editing() != m_shown_linked;
    m_shown_linked = m_doc.linked_editing();
    if ((master_changed || linked_changed) && on_master_edit_change)
        on_master_edit_change();
    if (!changed)
        return;
    if (on_setup_change)
        on_setup_change();
}

void ComposerView::change_setup(const PageSetup &setup, SetupAdjust how, const SetupAdjustOptions &opt) {
    push_undo();
    m_doc.end_linked_edit();
    m_mode_snapshot_valid = false;
    if (m_doc.editing_master) {          // Document Setup works on the publication
        m_doc.end_master_edit();
        m_page = std::min(m_page_before_master, m_doc.pages.size() - 1);
        if (m_doc.find_layer(m_layer_before_master))
            m_doc.active_layer = m_layer_before_master;
    }
    pagemade::change_setup(m_doc, setup, how, opt);
    m_doc.sync_masters();                // facing pages: sides may change
    recompose();
    selection_changed();
    check_setup_change();
    if (on_document_change)
        on_document_change();
    if (screen())
        screen()->redraw();
}

void ComposerView::set_pdf_settings(const PdfSettings &settings) {
    m_doc.pdf = settings;
    bump_version();                      // saved with the file: it needs saving
}

/* Undo and redo stay on the page they were on, wherever it now sits (a
 * page move undoes back to the moved page). */
void ComposerView::follow_page(uint32_t uid) {
    for (size_t i = 0; i < m_doc.pages.size(); ++i)
        if (m_doc.pages[i].uid == uid) {
            m_page = i;
            return;
        }
}

void ComposerView::undo() {
    if (m_undo.empty() || (m_story_mode && m_undo.size() <= m_story_undo_base))
        return;                          // a story draft undoes only its own edits
    const uint32_t uid = page_uid(m_page);
    m_redo.push_back({std::move(m_doc), m_version});
    m_doc = std::move(m_undo.back().doc);
    m_version = m_undo.back().version;
    m_undo.pop_back();
    follow_page(uid);
    restore_snapshot();
    if (on_document_change)
        on_document_change();
}

bool ComposerView::revert_run(const void *key) {
    if (!key || m_merged_key != key || m_version != m_merged_version || m_undo.empty() ||
        (m_story_mode && m_undo.size() <= m_story_undo_base))
        return false;
    const uint32_t uid = page_uid(m_page);
    m_doc = std::move(m_undo.back().doc);
    m_version = m_undo.back().version;
    m_undo.pop_back();
    m_merged_key = nullptr;
    follow_page(uid);
    restore_snapshot();
    if (on_document_change)
        on_document_change();
    return true;
}

void ComposerView::redo() {
    if (m_redo.empty())
        return;
    const uint32_t uid = page_uid(m_page);
    m_undo.push_back({std::move(m_doc), m_version});
    m_doc = std::move(m_redo.back().doc);
    m_version = m_redo.back().version;
    m_redo.pop_back();
    follow_page(uid);
    restore_snapshot();
    if (on_document_change)
        on_document_change();
}

void ComposerView::set_tool(Tool t) {
    if (m_story_mode && t != Tool::Text)
        return;                          // the story editor is all text
    if (m_tool == t)
        return;
    end_placement(false);
    if (m_creating)
        finish_creation();
    pen_commit(false);                   // a path being drawn is kept, open
    m_pen_edit = PenEdit();
    m_tool = t;
    if (m_hover_snap) {                  // the drawing tool's preview goes with it
        m_hover_snap = false;
        m_smart.clear();
    }
    m_burst_open = false;
    m_selecting = false;
    m_rotating = false;
    m_marquee = false;
    m_drag = Handle::None;
    if (t != Tool::Text)
        m_edit_story = 0;                // put the story down
    else
        m_sel.clear();                   // no item selection while editing text
    if (on_tool_change)
        on_tool_change(t);
    selection_changed();
    if (screen())
        screen()->redraw();
}

Composition ComposerView::compose_entry(const StoryEntry &s) const {
    /* A story none of whose frames is on these pages (a master's, while
     * the publication is shown, or the publication's while a master is)
     * composes to nothing rather than to an overset */
    bool here = false;
    for (ItemId f : s.thread)
        here = here || m_doc.find_item(f) != nullptr;
    if (!here)
        return Composition();
    return compose(s.story, m_doc.thread_frames(s), *m_fonts, m_hyphenator);
}

void ComposerView::recompose() {
    m_pending_stories.clear();           // all of them, now
    m_pending_full = false;
    m_comp.clear();
    for (const StoryEntry &s : m_doc.stories)
        m_comp.push_back(compose_entry(s));
    if (m_story_mode)
        layout_story_view();
    if (on_recompose)
        on_recompose();
}

const Composition *ComposerView::comp_of_frame(ItemId id, size_t *thread_index) const {
    const StoryEntry *se = m_doc.story_of(id, thread_index);
    if (!se)
        return nullptr;
    size_t i = m_doc.story_index(se->id);
    return i < m_comp.size() ? &m_comp[i] : nullptr;
}

Vector2f ComposerView::page_origin() const {
    /* ZoomScrollPanel centers our preferred size when it's smaller than the
     * viewport, so the pages sit a fixed pasteboard margin in. */
    return Vector2f(kPasteboard, kPasteboard);
}

Vector2i ComposerView::preferred_size(NVGcontext *) const {
    if (m_story_mode) {
        /* At least the viewport's height: a short story sits at the top,
         * not centered by the scroll panel */
        float h = m_story_h;
        if (const auto *zp = dynamic_cast<const nanogui::ZoomScrollPanel *>(parent()))
            h = std::max(h, (float) zp->height() / (float) std::max(1e-3, zp->zoom()));
        return Vector2i((int) std::ceil(m_story_w), (int) std::floor(h));
    }
    std::vector<PageSlot> slots;
    float w, h;
    arrangement(page_gap(), m_doc, m_page, m_page_view, slots, w, h);
    return Vector2i((int) std::ceil(w + 2 * kPasteboard),
                    (int) std::ceil(h + 2 * kPasteboard));
}

void ComposerView::set_page_view(PageView view) {
    if (m_page_view == view)
        return;
    m_page_view = view;
    /* Selected items on pages no longer in view leave the selection: an
     * edit must not reach what can't be seen */
    std::vector<PageSlot> slots;
    float aw, ah;
    arrangement(page_gap(), m_doc, m_page, m_page_view, slots, aw, ah);
    const size_t before = m_sel.size();
    m_sel.erase(std::remove_if(m_sel.begin(), m_sel.end(), [&](ItemId id) {
        size_t pg = 0;
        if (!m_doc.find_item(id, &pg))
            return true;
        for (const PageSlot &sl : slots)
            if (sl.index == pg)
                return false;
        return true;
    }), m_sel.end());
    if (m_sel.size() != before)
        selection_changed();
    if (screen()) {
        screen()->perform_layout();
        screen()->redraw();
    }
}

Vector2f ComposerView::page_slot_offset(size_t index) const {
    std::vector<PageSlot> slots;
    float w, h;
    arrangement(page_gap(), m_doc, m_page, m_page_view, slots, w, h);
    for (const PageSlot &sl : slots)
        if (sl.index == index)
            return {sl.x, sl.y};
    return {0.f, 0.f};
}

void ComposerView::fit_extent(float &width, float &height) const {
    if (m_page_view == PageView::Stack) {
        std::vector<PageSlot> slots;
        float aw, ah;
        arrangement(page_gap(), m_doc, m_page, m_page_view, slots, aw, ah);
        width = aw;              // a page, or a facing spread
        height = m_doc.setup.height > 1.f ? m_doc.setup.height : 1.f;
        return;
    }
    std::vector<PageSlot> slots;
    arrangement(page_gap(), m_doc, m_page, m_page_view, slots, width, height);
}

Vector2f ComposerView::fit_center() const {
    float w, h;
    fit_extent(w, h);
    if (m_page_view != PageView::Stack)
        return {w * 0.5f, h * 0.5f};
    /* The current page's row: the stack is one page or one spread wide. */
    return {w * 0.5f, page_slot_offset(m_page).y() + h * 0.5f};
}

float ComposerView::zoom() const {
    auto *zsp = dynamic_cast<const ZoomScrollPanel *>(parent());
    return zsp ? (float) zsp->zoom() : 1.f;
}

Vector2f ComposerView::local_from_screen(const Vector2i &screen_p) const {
    if (auto *zsp = dynamic_cast<const ZoomScrollPanel *>(parent())) {
        Vector2i in = screen_p - zsp->absolute_position();
        auto pan = zsp->pan_offset();
        double z = zsp->zoom() != 0.0 ? zsp->zoom() : 1.0;
        return Vector2f((float) ((in.x() - pan.x()) / z),
                        (float) ((in.y() - pan.y()) / z)) - Vector2f(m_pos);
    }
    return Vector2f(screen_p - absolute_position());
}

Point ComposerView::page_point_from_screen(const Vector2i &screen_p) const {
    return page_point_from_local(local_from_screen(screen_p));
}

Point ComposerView::page_point_from_local(const Vector2f &local_in) const {
    Vector2f local = local_in - page_origin();
    std::vector<PageSlot> slots;
    float aw, ah;
    arrangement(page_gap(), m_doc, m_page, m_page_view, slots, aw, ah);
    size_t page = m_page;
    if (m_pointer_down)
        page = m_gesture_page;
    else if (!m_placing)
        page = item_page_under(slots, local);
    if (!m_doc.pages.empty() && page >= m_doc.pages.size())
        page = m_doc.pages.size() - 1;
    m_point_page = page;
    float sx = 0.f, sy = 0.f;
    for (const PageSlot &sl : slots)
        if (sl.index == page) {
            sx = sl.x;
            sy = sl.y;
            break;
        }
    return {local.x() - sx, local.y() - sy};
}

/* The page an event at `local` (arrangement space) belongs to. An item can
 * hang off its page onto the pasteboard, even over another page: the item
 * under the pointer, topmost as drawn (later pages paint over earlier
 * ones), names its page. Otherwise the page under the pointer, or the
 * nearest. Tools that draw new items only use the paper. */
size_t ComposerView::item_page_under(const std::vector<PageSlot> &slots, const Vector2f &local) const {
    const size_t paper = page_under(slots, local.x(), local.y(), m_doc.setup.width, m_doc.setup.height, m_page);
    const bool picks = m_tool == Tool::Pointer || m_tool == Tool::Crop || m_tool == Tool::Rotate ||
                       m_tool == Tool::Text;
    if (!picks || slots.size() < 2)
        return paper;
    const float slack = (kHandlePx + kTabHPx) / zoom();
    for (auto sl = slots.rbegin(); sl != slots.rend(); ++sl) {
        if (sl->index >= m_doc.pages.size())
            continue;
        const Point pt{local.x() - sl->x, local.y() - sl->y};
        /* Cheap first: is the point near any item's box on that page? */
        bool near = false;
        for (const Item &it : m_doc.pages[sl->index].items) {
            const Bounds b = item_bounds(it);
            if (pt.x >= b.x0 - slack && pt.x <= b.x1 + slack && pt.y >= b.y0 - slack &&
                pt.y <= b.y1 + slack) {
                near = true;
                break;
            }
        }
        if (!near)
            continue;
        const bool hit = m_tool == Tool::Text ? text_frame_at(pt, sl->index) != 0
                                              : hit_test(pt, sl->index).item != 0;
        if (hit)
            return sl->index;
    }
    return paper;
}

/* Where page `from`'s origin sits in page `to`'s coordinates (0, 0 when
 * either is not in the arrangement). */
Point ComposerView::page_shift(size_t from, size_t to) const {
    if (from == to)
        return {0.f, 0.f};
    std::vector<PageSlot> slots;
    float aw, ah;
    arrangement(page_gap(), m_doc, m_page, m_page_view, slots, aw, ah);
    const PageSlot *a = nullptr, *b = nullptr;
    for (const PageSlot &sl : slots) {
        if (sl.index == from) a = &sl;
        if (sl.index == to) b = &sl;
    }
    if (!a || !b)
        return {0.f, 0.f};
    return {a->x - b->x, a->y - b->y};
}

void ComposerView::turn_page_keeping_selection(size_t i) {
    if (i >= m_doc.pages.size() || i == m_page)
        return;
    end_placement(false);
    if (m_creating)
        finish_creation();
    if (m_doc.linked_editing()) {
        finish_linked_edit();            // Edit Master Here stays on its page
        m_sel.clear();
    }
    m_page = i;
    m_edit_story = 0;
    m_typing_on = false;
    m_burst_open = false;
    m_selecting = false;
    if (on_page_change)
        on_page_change();
    if (screen())
        screen()->redraw();
}

/* ---- Snapping ----------------------------------------------------------- */

std::vector<float> ComposerView::guides_x(size_t page) const {
    std::vector<float> g = base_guides_x(page);
    auto add = [&](const std::vector<Guide> &gs) {
        for (const Guide &rg : gs)
            if (rg.vertical)
                g.push_back(rg.pos);
    };
    add(m_doc.guides);
    if (page < m_doc.pages.size())
        add(m_doc.pages[page].guides);
    return g;
}

std::vector<float> ComposerView::guides_y(size_t page) const {
    std::vector<float> g = base_guides_y(page);
    auto add = [&](const std::vector<Guide> &gs) {
        for (const Guide &rg : gs)
            if (!rg.vertical)
                g.push_back(rg.pos);
    };
    add(m_doc.guides);
    if (page < m_doc.pages.size())
        add(m_doc.pages[page].guides);
    return g;
}

std::vector<float> ComposerView::base_guides_x(size_t page) const {
    const PageSetup s = m_doc.setup_for(page);
    float left = 0.f, right = 0.f;
    page_side_margins(s, page, left, right);
    const float l = left, r = s.width - right;
    std::vector<float> g{0, s.width, l, r};
    if (s.columns > 1) {
        const float col = (r - l - s.gutter * (s.columns - 1)) / s.columns;
        for (int c = 1; c < s.columns; ++c) {
            const float x = l + c * col + (c - 1) * s.gutter;
            g.push_back(x);
            g.push_back(x + s.gutter);
        }
    }
    return g;
}

std::vector<float> ComposerView::base_guides_y(size_t page) const {
    const PageSetup s = m_doc.setup_for(page);
    return {0, s.height, s.margin_top, s.height - s.margin_bottom};
}

/* ---- Smart guides ------------------------------------------------------- *
 *
 * With Snap on, what moves or is drawn also snaps to the edges and centers
 * of the other items on the page, and a dotted purple line joins it to each
 * item it lines up with (left, center, right; top, middle, bottom). */

std::vector<Bounds> ComposerView::snap_objects() const {
    std::vector<Bounds> out;
    if (m_page >= m_doc.pages.size())
        return out;
    auto moving = [&](ItemId id) {
        if (m_creating && id == m_created)
            return true;
        if (!m_pointer_down || m_drag == Handle::None)
            return false;                // m_drag_items is the last drag's
        for (const Item &o : m_drag_items)
            if (o.id == id)
                return true;
        return false;
    };
    for (const Item &it : m_doc.pages[m_page].items) {
        if (moving(it.id) || !m_doc.item_visible(it))
            continue;
        const Bounds b = item_bounds(it);
        if (!b.empty())
            out.push_back(b);
    }
    return out;
}

std::vector<float> ComposerView::snap_lines(bool vertical) const {
    std::vector<float> g = vertical ? guides_x() : guides_y();
    for (const Bounds &b : snap_objects()) {
        const float a = vertical ? b.x0 : b.y0, c = vertical ? b.x1 : b.y1;
        g.insert(g.end(), {a, (a + c) * 0.5f, c});
    }
    return g;
}

void ComposerView::note_alignments(const Bounds &m) {
    m_smart.clear();
    if (!m_snap || m.empty())
        return;
    const float eps = 0.5f / zoom();
    auto add = [&](bool vertical, float pos, float a0, float a1) {
        for (SmartGuide &g : m_smart)
            if (g.vertical == vertical && std::fabs(g.pos - pos) < eps) {
                g.a0 = std::min(g.a0, a0);
                g.a1 = std::max(g.a1, a1);
                return;
            }
        m_smart.push_back({vertical, pos, a0, a1});
    };
    const float mx[] = {m.x0, (m.x0 + m.x1) * 0.5f, m.x1};
    const float my[] = {m.y0, (m.y0 + m.y1) * 0.5f, m.y1};
    for (const Bounds &t : snap_objects()) {
        const float tx[] = {t.x0, (t.x0 + t.x1) * 0.5f, t.x1};
        const float ty[] = {t.y0, (t.y0 + t.y1) * 0.5f, t.y1};
        for (float a : mx)
            for (float b : tx)
                if (std::fabs(a - b) < eps)
                    add(true, b, std::min(m.y0, t.y0), std::max(m.y1, t.y1));
        for (float a : my)
            for (float b : ty)
                if (std::fabs(a - b) < eps)
                    add(false, b, std::min(m.x0, t.x0), std::max(m.x1, t.x1));
    }
}

void ComposerView::note_point_alignments(const Point &p) {
    m_smart.clear();
    if (!m_snap)
        return;
    const float eps = 0.5f / zoom();
    auto add = [&](bool vertical, float pos, float a0, float a1) {
        for (SmartGuide &g : m_smart)
            if (g.vertical == vertical && std::fabs(g.pos - pos) < eps) {
                g.a0 = std::min(g.a0, a0);
                g.a1 = std::max(g.a1, a1);
                return;
            }
        m_smart.push_back({vertical, pos, a0, a1});
    };
    for (const Bounds &t : snap_objects()) {
        for (float x : {t.x0, (t.x0 + t.x1) * 0.5f, t.x1})
            if (std::fabs(p.x - x) < eps)
                add(true, x, std::min(p.y, t.y0), std::max(p.y, t.y1));
        for (float y : {t.y0, (t.y0 + t.y1) * 0.5f, t.y1})
            if (std::fabs(p.y - y) < eps)
                add(false, y, std::min(p.x, t.x0), std::max(p.x, t.x1));
    }
}

void ComposerView::hover_creation_point(const Point &pt, size_t page) {
    const bool had = m_hover_snap;
    const Point was = m_hover_pt;
    if (had)
        m_smart.clear();
    m_hover_snap = false;
    const bool draws = m_tool == Tool::Line || m_tool == Tool::Rect || m_tool == Tool::Ellipse ||
                       m_tool == Tool::Polygon || m_tool == Tool::Pen ||
                       (m_tool == Tool::Text && !text_frame_at(pt, page));
    if (draws && page == m_page && m_snap && !m_pointer_down && !m_placing) {
        m_hover_pt = snap_point(pt);
        note_point_alignments(m_hover_pt);
        m_hover_snap = !m_smart.empty();
    }
    if ((had || m_hover_snap) && screen() &&
        (had != m_hover_snap || was.x != m_hover_pt.x || was.y != m_hover_pt.y))
        screen()->redraw();
}

bool ComposerView::mouse_enter_event(const Vector2i &p, bool enter) {
    if (!enter && m_hover_snap) {        // the preview goes with the pointer
        m_hover_snap = false;
        m_smart.clear();
        if (screen())
            screen()->redraw();
    }
    return Widget::mouse_enter_event(p, enter);
}

void ComposerView::draw_smart_guides(NVGcontext *ctx, float px) const {
    if (m_smart.empty())
        return;
    const float dash = 3.f * px, step = 6.f * px, over = 4.f * px;
    nvgBeginPath(ctx);
    for (const SmartGuide &g : m_smart)
        for (float t = g.a0 - over; t < g.a1 + over; t += step) {
            const float e = std::min(t + dash, g.a1 + over);
            if (g.vertical) {
                nvgMoveTo(ctx, g.pos, t);
                nvgLineTo(ctx, g.pos, e);
            } else {
                nvgMoveTo(ctx, t, g.pos);
                nvgLineTo(ctx, e, g.pos);
            }
        }
    nvgStrokeWidth(ctx, px);
    nvgStrokeColor(ctx, nvgRGB(170, 60, 230));
    nvgStroke(ctx);
}

Point ComposerView::snap_point(Point p) const {
    if (!m_snap)
        return p;
    const float tol = kSnapPx / zoom();
    auto snap = [&](float v, const std::vector<float> &gs) {
        float best = v, d = tol;
        for (float g : gs)
            if (std::fabs(g - v) <= d) {
                d = std::fabs(g - v);
                best = g;
            }
        return best;
    };
    return {snap(p.x, snap_lines(true)), snap(p.y, snap_lines(false))};
}

Point ComposerView::snap_move(const Bounds &b, Point d) const {
    if (!m_snap || b.empty())
        return d;
    const float tol = kSnapPx / zoom();
    auto adjust = [&](std::initializer_list<float> edges, const std::vector<float> &gs, float dv) {
        float best = tol + 1;
        for (float e : edges)
            for (float g : gs)
                if (std::fabs(g - (e + dv)) < std::fabs(best))
                    best = g - (e + dv);
        return std::fabs(best) <= tol ? dv + best : dv;
    };
    return {adjust({b.x0, (b.x0 + b.x1) * 0.5f, b.x1}, snap_lines(true), d.x),
            adjust({b.y0, (b.y0 + b.y1) * 0.5f, b.y1}, snap_lines(false), d.y)};
}

/* ---- Ruler guides ------------------------------------------------------- */

namespace {

const NVGcolor kPageGuide = nvgRGB(0, 140, 255);      // this page: blue
const NVGcolor kAllPagesGuide = nvgRGB(150, 60, 220); // every page: purple

} // namespace

void ComposerView::set_show_guides(bool on) {
    m_show_guides = on;
    if (screen())
        screen()->redraw();
}

void ComposerView::set_preview(bool on) {
    if (m_preview == on)
        return;
    if (on) {
        /* Put down whatever was in hand: nothing is edited in Preview */
        end_placement(false);
        if (m_creating)
            finish_creation();
        pen_commit(false);
        if (editing())
            set_tool(Tool::Pointer);
        m_marquee = false;
        m_drag = Handle::None;
        m_hover_snap = false;
        m_smart.clear();
        if (!m_sel.empty()) {
            m_sel.clear();
            selection_changed();
        }
    }
    m_preview = on;
    m_pan_drag = false;
    if (on_view_mode_change)
        on_view_mode_change();
    if (screen())
        screen()->redraw();
}

void ComposerView::set_print_view(bool on) {
    if (m_print_view == on)
        return;
    m_print_view = on;
    if (on_view_mode_change)
        on_view_mode_change();
    if (screen()) {
        screen()->perform_layout();      // the pages spread apart, or close up
        screen()->redraw();
    }
}

/* Print View's sheet: the bleed, then room for the crop marks (3 pt off
 * the bleed, 15 pt long, as the PDF export draws them) and the slug */
float ComposerView::sheet_margin() const {
    return std::max(0.f, m_doc.setup.bleed) + 27.f;
}

float ComposerView::page_gap() const {
    return m_print_view ? 2.f * sheet_margin() + 18.f : kPageGap;
}

namespace {

/* Pages that meet (a facing spread) share one sheet */
struct SheetGroup {
    float x0, y0, x1, y1;                // the trim, view space
    std::vector<float> spines;           // where pages meet
    std::vector<size_t> pages;
};

std::vector<SheetGroup> sheet_groups(const std::vector<PageSlot> &slots, const Vector2f &o,
                                     float pw, float ph) {
    std::vector<PageSlot> sorted = slots;
    std::sort(sorted.begin(), sorted.end(), [](const PageSlot &a, const PageSlot &b) {
        return a.y != b.y ? a.y < b.y : a.x < b.x;
    });
    std::vector<SheetGroup> out;
    for (const PageSlot &sl : sorted) {
        const float x = o.x() + sl.x, y = o.y() + sl.y;
        if (!out.empty() && std::fabs(out.back().y0 - y) < 0.01f &&
            std::fabs(out.back().x1 - x) < 0.01f) {
            out.back().spines.push_back(x);
            out.back().x1 = x + pw;
            out.back().pages.push_back(sl.index);
            continue;
        }
        out.push_back({x, y, x + pw, y + ph, {}, {sl.index}});
    }
    return out;
}

/* A drop shadow to the right of and below a box, the PageMaker slab */
void shadow_strips(NVGcontext *ctx, float x0, float y0, float x1, float y1, float d) {
    nvgBeginPath(ctx);
    nvgRect(ctx, x1, y0 + d, d, y1 - y0);
    nvgRect(ctx, x0 + d, y1, x1 - x0 - d, d);
    nvgFillColor(ctx, nvgRGBA(0, 0, 0, 110));
    nvgFill(ctx);
}

std::string today_text() {
    const std::time_t t = std::time(nullptr);
    char buf[32] = {0};
    if (const std::tm *tm = std::localtime(&t))
        std::strftime(buf, sizeof buf, "%Y-%m-%d %H:%M", tm);
    return buf;
}

} // namespace

/* The sheets (marks false: drawn under the pages) or their printer's
 * marks (marks true: drawn over everything) */
void ComposerView::draw_print_sheets(NVGcontext *ctx, float px, const std::vector<PageSlot> &slots,
                                     const Vector2f &o, bool marks) {
    const PageSetup &s = m_doc.setup;
    const float bleed = std::max(0.f, s.bleed), m = sheet_margin();
    const std::vector<SheetGroup> groups = sheet_groups(slots, o, s.width, s.height);
    if (!marks) {
        for (const SheetGroup &g : groups) {
            nvgBeginPath(ctx);
            nvgRect(ctx, g.x0 - m + 4 * px, g.y0 - m + 4 * px, g.x1 - g.x0 + 2 * m, g.y1 - g.y0 + 2 * m);
            nvgFillColor(ctx, nvgRGBA(0, 0, 0, 110));
            nvgFill(ctx);
            nvgBeginPath(ctx);
            nvgRect(ctx, g.x0 - m, g.y0 - m, g.x1 - g.x0 + 2 * m, g.y1 - g.y0 + 2 * m);
            nvgFillColor(ctx, nvgRGB(255, 255, 255));
            nvgFill(ctx);
        }
        return;
    }
    const float lw = std::max(0.25f, px);          // a hairline, but always seen
    const float gap = bleed + 3.f, len = 15.f;
    const NVGcolor reg = nvgRGB(0, 0, 0);
    const std::string when = today_text();
    for (const SheetGroup &g : groups) {
        /* Crop marks at the trim's corners, outside the bleed */
        nvgBeginPath(ctx);
        for (const float x : {g.x0, g.x1})
            for (const float y : {g.y0, g.y1}) {
                const float dx = x == g.x0 ? -1.f : 1.f, dy = y == g.y0 ? -1.f : 1.f;
                nvgMoveTo(ctx, x + dx * gap, y);
                nvgLineTo(ctx, x + dx * (gap + len), y);
                nvgMoveTo(ctx, x, y + dy * gap);
                nvgLineTo(ctx, x, y + dy * (gap + len));
            }
        /* Bleed marks: short ticks where the bleed ends, when there is one */
        if (bleed > 0.f)
            for (const float x : {g.x0 - bleed, g.x1 + bleed})
                for (const float y : {g.y0 - bleed, g.y1 + bleed}) {
                    const float dx = x < g.x0 ? -1.f : 1.f, dy = y < g.y0 ? -1.f : 1.f;
                    nvgMoveTo(ctx, x + dx * 3.f, y);
                    nvgLineTo(ctx, x + dx * 9.f, y);
                    nvgMoveTo(ctx, x, y + dy * 3.f);
                    nvgLineTo(ctx, x, y + dy * 9.f);
                }
        nvgStrokeWidth(ctx, lw);
        nvgStrokeColor(ctx, reg);
        nvgStroke(ctx);

        /* Fold marks at the spine: dashes above and below the sheet's pages */
        if (!g.spines.empty()) {
            nvgBeginPath(ctx);
            for (const float x : g.spines)
                for (float t = 0.f; t < len; t += 4.f) {
                    nvgMoveTo(ctx, x, g.y0 - gap - t);
                    nvgLineTo(ctx, x, g.y0 - gap - std::min(len, t + 2.f));
                    nvgMoveTo(ctx, x, g.y1 + gap + t);
                    nvgLineTo(ctx, x, g.y1 + gap + std::min(len, t + 2.f));
                }
            nvgStrokeWidth(ctx, lw);
            nvgStrokeColor(ctx, reg);
            nvgStroke(ctx);
        }

        /* Registration targets centred on each side, in the marks' band */
        const float r = 4.5f, off = gap + len * 0.5f;
        const float cx = (g.x0 + g.x1) * 0.5f, cy = (g.y0 + g.y1) * 0.5f;
        /* On a spread the top and bottom targets sit on each page, clear of the fold */
        std::vector<float> xs;
        if (g.spines.empty())
            xs.push_back(cx);
        else
            for (size_t i = 0; i < g.pages.size(); ++i)
                xs.push_back(g.x0 + s.width * (i + 0.5f));
        std::vector<Point> targets = {{g.x0 - off, cy}, {g.x1 + off, cy}};
        for (const float x : xs) {
            targets.push_back({x, g.y0 - off});
            targets.push_back({x, g.y1 + off});
        }
        for (const Point &c : targets) {
            nvgBeginPath(ctx);
            nvgCircle(ctx, c.x, c.y, r);
            nvgCircle(ctx, c.x, c.y, r * 0.5f);
            nvgMoveTo(ctx, c.x - r - 2.5f, c.y);
            nvgLineTo(ctx, c.x + r + 2.5f, c.y);
            nvgMoveTo(ctx, c.x, c.y - r - 2.5f);
            nvgLineTo(ctx, c.x, c.y + r + 2.5f);
            nvgStrokeWidth(ctx, lw);
            nvgStrokeColor(ctx, reg);
            nvgStroke(ctx);
        }

        /* A color bar along the top, left of the first target */
        const NVGcolor bar[] = {nvgRGB(0, 174, 239), nvgRGB(236, 0, 140), nvgRGB(255, 242, 0),
                                nvgRGB(0, 0, 0), nvgRGB(237, 28, 36), nvgRGB(0, 166, 81),
                                nvgRGB(46, 49, 146), nvgRGB(64, 64, 64), nvgRGB(128, 128, 128),
                                nvgRGB(191, 191, 191)};
        const float cell = 7.f, bx = g.x0 + 20.f, by = g.y0 - off - cell * 0.5f;
        if (bx + cell * 10 < xs.front() - r - 6.f) {
            for (int i = 0; i < 10; ++i) {
                nvgBeginPath(ctx);
                nvgRect(ctx, bx + i * cell, by, cell, cell);
                nvgFillColor(ctx, bar[i]);
                nvgFill(ctx);
            }
            nvgBeginPath(ctx);
            nvgRect(ctx, bx, by, cell * 10, cell);
            nvgStrokeWidth(ctx, lw);
            nvgStrokeColor(ctx, reg);
            nvgStroke(ctx);
        }

        /* The slug: file, page, date, below the trim beside the corner mark */
        std::string slug = m_print_label.empty() ? std::string("Untitled") : m_print_label;
        for (size_t i = 0; i < g.pages.size(); ++i) {
            if (g.pages[i] >= m_doc.pages.size())
                continue;
            slug += (i == 0 ? "  —  Page " : ", ") + m_doc.page_label(g.pages[i]);
        }
        slug += "  —  " + when;
        nvgFontFace(ctx, "sans");
        nvgFontSize(ctx, 6.f);
        nvgTextAlign(ctx, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
        nvgFillColor(ctx, reg);
        nvgSave(ctx);
        nvgIntersectScissor(ctx, g.x0 + 6.f, g.y1 + gap, xs.front() - r - 10.f - g.x0, len + 6.f);
        nvgText(ctx, g.x0 + 8.f, g.y1 + off, slug.c_str(), nullptr);
        nvgRestore(ctx);
    }
}

/* Preview: the pasteboard over everything outside the trim, or with Print
 * View outside the sheets (white past the bleed), so what hangs off a
 * page is hidden as it is in print */
void ComposerView::draw_preview_mask(NVGcontext *ctx, float px, const std::vector<PageSlot> &slots,
                                     const Vector2f &o) {
    const PageSetup &s = m_doc.setup;
    const float bleed = std::max(0.f, s.bleed), m = m_print_view ? sheet_margin() : 0.f;
    const std::vector<SheetGroup> groups = sheet_groups(slots, o, s.width, s.height);
    nvgBeginPath(ctx);
    nvgRect(ctx, -1e5f, -1e5f, 2e5f, 2e5f);
    for (const SheetGroup &g : groups) {
        nvgRect(ctx, g.x0 - m, g.y0 - m, g.x1 - g.x0 + 2 * m, g.y1 - g.y0 + 2 * m);
        nvgPathWinding(ctx, NVG_HOLE);
    }
    nvgFillColor(ctx, kPreviewPasteboard);
    nvgFill(ctx);
    if (m_print_view) {
        nvgBeginPath(ctx);
        for (const SheetGroup &g : groups) {
            nvgRect(ctx, g.x0 - m, g.y0 - m, g.x1 - g.x0 + 2 * m, g.y1 - g.y0 + 2 * m);
            nvgRect(ctx, g.x0 - bleed, g.y0 - bleed, g.x1 - g.x0 + 2 * bleed, g.y1 - g.y0 + 2 * bleed);
            nvgPathWinding(ctx, NVG_HOLE);
        }
        nvgFillColor(ctx, nvgRGB(255, 255, 255));
        nvgFill(ctx);
    }
    for (const SheetGroup &g : groups)
        shadow_strips(ctx, g.x0 - m, g.y0 - m, g.x1 + m, g.y1 + m, 4.f * px);
}

Point ComposerView::point_on_page(const Vector2i &screen_p, size_t page) const {
    const Vector2f local = local_from_screen(screen_p) - page_origin();
    std::vector<PageSlot> slots;
    float aw, ah;
    arrangement(page_gap(), m_doc, m_page, m_page_view, slots, aw, ah);
    for (const PageSlot &sl : slots)
        if (sl.index == page)
            return {local.x() - sl.x, local.y() - sl.y};
    return {local.x(), local.y()};
}

bool ComposerView::screen_over_pages(const Vector2i &screen_p) const {
    const Widget *view = parent() ? parent() : this;
    const Vector2i a = view->absolute_position(), s = view->size();
    return screen_p.x() >= a.x() && screen_p.y() >= a.y() &&
           screen_p.x() < a.x() + s.x() && screen_p.y() < a.y() + s.y();
}

bool ComposerView::ruler_mapping(Vector2f &origin, float &scale) const {
    if (m_story_mode) {
        /* The column's left edge and the top of the text */
        const Vector2f local(132.f + 18.f, 22.f);
        if (auto *zsp = dynamic_cast<const ZoomScrollPanel *>(parent())) {
            const double z = zsp->zoom() != 0.0 ? zsp->zoom() : 1.0;
            const auto pan = zsp->pan_offset();
            origin = Vector2f(zsp->absolute_position()) + Vector2f((float) pan.x(), (float) pan.y()) +
                     (local + Vector2f(m_pos)) * (float) z;
            scale = (float) z;
        } else {
            origin = Vector2f(absolute_position()) + local;
            scale = 1.f;
        }
        return width() > 0 && height() > 0;
    }
    std::vector<PageSlot> slots;
    float aw, ah;
    arrangement(page_gap(), m_doc, m_page, m_page_view, slots, aw, ah);
    Vector2f local = page_origin();
    for (const PageSlot &sl : slots)
        if (sl.index == m_page)
            local += Vector2f(sl.x, sl.y);
    if (auto *zsp = dynamic_cast<const ZoomScrollPanel *>(parent())) {
        const double z = zsp->zoom() != 0.0 ? zsp->zoom() : 1.0;
        const auto pan = zsp->pan_offset();
        origin = Vector2f(zsp->absolute_position()) + Vector2f((float) pan.x(), (float) pan.y()) +
                 (local + Vector2f(m_pos)) * (float) z;
        scale = (float) z;
    } else {
        origin = Vector2f(absolute_position()) + local;
        scale = 1.f;
    }
    return width() > 0 && height() > 0;
}

int ComposerView::guide_at(const Point &pt, size_t page, bool &all_pages) const {
    const float tol = kPickPx / zoom();
    auto find = [&](const std::vector<Guide> &gs) {
        for (int i = (int) gs.size() - 1; i >= 0; --i)
            if (std::fabs((gs[i].vertical ? pt.x : pt.y) - gs[i].pos) <= tol)
                return i;
        return -1;
    };
    if (page < m_doc.pages.size()) {     // a page's own guides lie on top
        int i = find(m_doc.pages[page].guides);
        if (i >= 0) {
            all_pages = false;
            return i;
        }
    }
    all_pages = true;
    return find(m_doc.guides);
}

void ComposerView::begin_guide_drag(bool vertical) {
    m_guide_drag = GuideDrag();
    if (m_story_mode || m_preview)
        return;                          // no pages to put a guide on
    m_guide_drag.active = true;
    m_guide_drag.vertical = vertical;
}

void ComposerView::guide_drag_to(const Vector2i &screen_p, bool all_pages) {
    GuideDrag &g = m_guide_drag;
    if (!g.active)
        return;
    g.over = screen_over_pages(screen_p);
    if (g.index < 0) {                   // a new guide: the page under the pointer
        g.all_pages = all_pages;
        (void) page_point_from_screen(screen_p);
        g.page = m_point_page;
    }
    const Point pt = point_on_page(screen_p, g.page);
    float pos = g.vertical ? pt.x : pt.y;
    if (m_snap) {                        // onto the page edges, margins and columns
        const std::vector<float> base = g.vertical ? base_guides_x(g.page) : base_guides_y(g.page);
        const float tol = kSnapPx / zoom();
        float best = tol;
        for (float b : base)
            if (std::fabs(b - pos) <= best) {
                best = std::fabs(b - pos);
                pos = b;
            }
    }
    g.pos = pos;
    if (screen())
        screen()->redraw();
}

void ComposerView::end_guide_drag(const Vector2i &screen_p, bool all_pages) {
    if (!m_guide_drag.active)
        return;
    guide_drag_to(screen_p, all_pages);
    const GuideDrag g = m_guide_drag;
    m_guide_drag = GuideDrag();
    if (g.page >= m_doc.pages.size() || (g.index < 0 && !g.over)) {
        if (screen())
            screen()->redraw();          // a new guide dropped off the pages: nothing
        return;
    }
    push_undo();
    std::vector<Guide> &list = g.all_pages ? m_doc.guides : m_doc.pages[g.page].guides;
    if (g.index < 0)
        list.push_back({g.vertical, g.pos});
    else if (g.index < (int) list.size()) {
        if (g.over)
            list[(size_t) g.index].pos = g.pos;
        else
            list.erase(list.begin() + g.index);   // dragged back onto a ruler
    }
    if (screen())
        screen()->redraw();
}

void ComposerView::clear_guides(bool all_pages) {
    if (all_pages ? m_doc.guides.empty()
                  : (m_page >= m_doc.pages.size() || m_doc.pages[m_page].guides.empty()))
        return;
    push_undo();
    if (all_pages)
        m_doc.guides.clear();
    else
        m_doc.pages[m_page].guides.clear();
    if (screen())
        screen()->redraw();
}

/* Every-page guides, then the page's own, over the items. The one being
 * dragged is drawn where it is going instead. */
void ComposerView::draw_ruler_guides(NVGcontext *ctx, float px, size_t page) {
    if (page >= m_doc.pages.size())
        return;
    const PageSetup &s = m_doc.setup;
    const GuideDrag &d = m_guide_drag;
    auto line = [&](const Guide &g, NVGcolor color) {
        nvgBeginPath(ctx);
        if (g.vertical) {
            nvgMoveTo(ctx, g.pos, 0);
            nvgLineTo(ctx, g.pos, s.height);
        } else {
            nvgMoveTo(ctx, 0, g.pos);
            nvgLineTo(ctx, s.width, g.pos);
        }
        nvgStrokeColor(ctx, color);
        nvgStrokeWidth(ctx, px);
        nvgStroke(ctx);
    };
    auto list = [&](const std::vector<Guide> &gs, bool all_pages, NVGcolor color) {
        for (size_t i = 0; i < gs.size(); ++i) {
            const bool moving = d.active && d.index == (int) i && d.all_pages == all_pages &&
                                (all_pages || d.page == page);
            if (!moving)
                line(gs[i], color);
        }
    };
    nvgSave(ctx);
    if (m_show_guides) {
        list(m_doc.guides, true, kAllPagesGuide);
        list(m_doc.pages[page].guides, false, kPageGuide);
    }
    if (d.active && d.over && (d.all_pages || d.page == page))
        line({d.vertical, d.pos}, d.all_pages ? kAllPagesGuide : kPageGuide);
    nvgRestore(ctx);
}

/* ---- Hit testing (each item in its own space) ---------------------------- */

bool ComposerView::hits_item(const Item &it, const Point &pt) const {
    if (!m_doc.item_editable(it))
        return false;                    // hidden or locked layer
    const Point l = it.xf.inverse().apply(pt);
    const float tol = kPickPx / (zoom() * item_scale(it.xf));
    const bool inside = l.x >= 0 && l.x <= it.w && l.y >= 0 && l.y <= it.h;
    const Shape *sh = it.shape();
    if (!sh)
        return inside;                   // text frames: anywhere in the block
    const float half = sh->stroke.none() ? 0.f : sh->stroke.weight * 0.5f;
    switch (sh->kind) {
    case Shape::Kind::Line:
        return dist_to_segment(l, {0, 0}, {it.w, it.h}) <= tol + half;
    case Shape::Kind::Rect:
    case Shape::Kind::Polygon: {
        const float t = tol + half;
        const bool near = l.x >= -t && l.x <= it.w + t && l.y >= -t && l.y <= it.h + t;
        if (sh->filled())
            return near;
        const bool deep = l.x > t && l.x < it.w - t && l.y > t && l.y < it.h - t;
        return near && !deep;            // an unfilled shape is picked by its outline
    }
    case Shape::Kind::Ellipse: {
        const float rx = it.w * 0.5f, ry = it.h * 0.5f;
        if (rx <= 0 || ry <= 0)
            return false;
        const float nx = (l.x - rx) / rx, ny = (l.y - ry) / ry;
        const float d = std::sqrt(nx * nx + ny * ny);
        const float r = std::min(rx, ry);
        return sh->filled() ? d <= 1.f + (tol + half) / r
                                : std::fabs(d - 1.f) * r <= tol + half;
    }
    case Shape::Kind::Path: {
        /* Near the outline, or inside it when it is filled */
        bool in = false;
        for (const Polyline &pl : flatten(shape_path(it), std::max(tol * 0.25f, 0.01f))) {
            const size_t n = pl.pts.size();
            for (size_t i = 0; i + 1 < n; ++i)
                if (dist_to_segment(l, pl.pts[i], pl.pts[i + 1]) <= tol + half)
                    return true;
            if (pl.closed && n > 1 &&
                dist_to_segment(l, pl.pts[n - 1], pl.pts[0]) <= tol + half)
                return true;
            /* An open path fills as though closed */
            for (size_t i = 0, j = n - 1; i < n; j = i++) {
                const Point a = pl.pts[i], b = pl.pts[j];
                if ((a.y > l.y) != (b.y > l.y) &&
                    l.x < (b.x - a.x) * (l.y - a.y) / (b.y - a.y) + a.x)
                    in = !in;
            }
        }
        return in && sh->filled();
    }
    }
    return false;
}

std::map<uint32_t, Bounds> ComposerView::selected_groups(size_t page) const {
    std::map<uint32_t, Bounds> out;
    if (page >= m_doc.pages.size())
        return out;
    /* Units of the selection on this page: a whole group (by its outermost
     * group, so a group inside another resizes with it) or one item */
    std::map<uint32_t, bool> whole;
    Bounds all;
    size_t singles = 0;
    for (const Item &it : m_doc.pages[page].items) {
        const bool sel = is_selected(it.id);
        if (sel)
            all.add(item_bounds(it));
        if (!it.group) {
            singles += sel;
            continue;
        }
        const uint32_t r = it.root_group();
        auto w = whole.find(r);
        whole[r] = (w == whole.end() ? true : w->second) && sel;
        out[r].add(item_bounds(it));
    }
    for (const auto &w : whole)
        if (!w.second)
            out.erase(w.first);
    /* Two or more units: one box around them all */
    if (singles + out.size() >= 2 && !all.empty())
        return {{kSelectionBox, all}};
    return out;
}

ComposerView::Hit ComposerView::hit_test(const Point &pt, size_t page) const {
    const float px = 1.f / zoom();

    /* A selected group resizes from the corners of its box */
    {
        const float hs = kHandlePx * px;
        for (const auto &g : selected_groups(page)) {
            const Bounds &b = g.second;
            auto near = [&](float x, float y) {
                return std::fabs(pt.x - x) <= hs && std::fabs(pt.y - y) <= hs;
            };
            const float mx = (b.x0 + b.x1) * 0.5f, my = (b.y0 + b.y1) * 0.5f;
            Handle h = near(b.x0, b.y0) ? Handle::TopLeft : near(b.x1, b.y0) ? Handle::TopRight
                     : near(b.x0, b.y1) ? Handle::BottomLeft : near(b.x1, b.y1) ? Handle::BottomRight
                     : near(mx, b.y0) ? Handle::Top : near(mx, b.y1) ? Handle::Bottom
                     : near(b.x0, my) ? Handle::Left : near(b.x1, my) ? Handle::Right
                     : Handle::None;
            if (h != Handle::None)
                for (const Item &it : m_doc.pages[page].items)
                    if (g.first == kSelectionBox ? is_selected(it.id)
                                                 : it.group && it.root_group() == g.first)
                        return {it.id, h, g.first};
        }
    }

    const bool boxed = selected_groups(page).count(kSelectionBox) != 0;
    for (auto id = m_sel.rbegin(); id != m_sel.rend(); ++id) {
        size_t on = 0;
        const Item *it = m_doc.find_item(*id, &on);
        if (!it || on != page)           // the selection can span pages
            continue;
        const Handle h = item_handle_at(*it, pt, !it->group && !boxed);
        if (h != Handle::None)
            return {*id, h};
    }
    static const std::vector<Item> none;
    const std::vector<Item> &its =
        page < m_doc.pages.size() ? static_cast<const std::vector<Item> &>(m_doc.pages[page].items) : none;
    for (auto it = its.rbegin(); it != its.rend(); ++it)
        if (hits_item(*it, pt))
            return {it->id, Handle::Move};
    return {};
}

ComposerView::Handle ComposerView::item_handle_at(const Item &it, const Point &pt,
                                                  bool corners) const {
    const float px = 1.f / zoom();
    const Point l = it.xf.inverse().apply(pt);
    const float s = item_scale(it.xf);
    const float hs = kHandlePx * px / s;
    auto near = [&](float x, float y) {
        return std::fabs(l.x - x) <= hs && std::fabs(l.y - y) <= hs;
    };
    if (!corners) {
        /* Its group's box, or the selection's, has the corners */
    } else if (is_line(it)) {
        if (near(0, 0))            return Handle::TopLeft;
        if (near(it.w, it.h))      return Handle::BottomRight;
    } else {
        if (near(0, 0))            return Handle::TopLeft;
        if (near(it.w, 0))         return Handle::TopRight;
        if (near(0, it.h))         return Handle::BottomLeft;
        if (near(it.w, it.h))      return Handle::BottomRight;
        /* The middles of the edges move one side. A text block's top and
         * bottom middles are its tabs (checked below) */
        if (near(0, it.h * 0.5f))      return Handle::Left;
        if (near(it.w, it.h * 0.5f))   return Handle::Right;
        if (!it.is_text()) {
            if (near(it.w * 0.5f, 0))      return Handle::Top;
            if (near(it.w * 0.5f, it.h))   return Handle::Bottom;
        }
    }
    if (it.is_text()) {
        const float tw = kTabWPx * 0.5f * px / s, th = kTabHPx * px / s;
        if (std::fabs(l.x - it.w * 0.5f) <= tw && std::fabs(l.y - it.h) <= th)
            return Handle::Windowshade;
        if (std::fabs(l.x - it.w * 0.5f) <= tw && std::fabs(l.y) <= th)
            return Handle::TopTab;
    }
    return Handle::None;
}

bool ComposerView::text_handles_on(const Item &it) const {
    if (m_tool != Tool::Text || !m_edit_story || !it.is_text() || !m_doc.item_editable(it))
        return false;
    const StoryEntry *se = m_doc.story_of(it.id);
    return se && se->id == m_edit_story;
}

ComposerView::Hit ComposerView::text_handle_at(const Point &pt, size_t page) const {
    if (m_tool != Tool::Text || !m_edit_story || page >= m_doc.pages.size())
        return {};
    const std::vector<Item> &its = m_doc.pages[page].items;
    for (auto it = its.rbegin(); it != its.rend(); ++it) {
        if (!text_handles_on(*it))
            continue;
        const Handle h = item_handle_at(*it, pt, !it->group);
        /* The top tab threads, a pointer gesture; here it is just text */
        if (h != Handle::None && h != Handle::TopTab)
            return {it->id, h};
    }
    return {};
}

ItemId ComposerView::text_frame_at(const Point &pt, size_t page) const {
    static const std::vector<Item> none;
    const std::vector<Item> &its =
        page < m_doc.pages.size() ? static_cast<const std::vector<Item> &>(m_doc.pages[page].items) : none;
    for (auto it = its.rbegin(); it != its.rend(); ++it)
        if (it->is_text() && hits_item(*it, pt))
            return it->id;
    return 0;
}

/* ---- Mouse --------------------------------------------------------------- */

bool ComposerView::scroll_event(const Vector2i &, const Vector2f &rel) {
    if (m_story_mode || m_preview)
        return false;                    // the panel scrolls the column
    /* Ctrl + Shift: Alt + wheel is the desktop's (Ubuntu changes
     * workspace), and Ctrl alone zooms the view */
    if (m_tool != Tool::Crop || rel.y() == 0.f || editing() ||
        !key_held(0, GLFW_MOD_CONTROL, GLFW_KEY_LEFT_CONTROL, GLFW_KEY_RIGHT_CONTROL) ||
        !key_held(0, GLFW_MOD_SHIFT, GLFW_KEY_LEFT_SHIFT, GLFW_KEY_RIGHT_SHIFT))
        return false;
    std::vector<ItemId> targets;
    for (ItemId id : m_sel)
        if (const Item *it = m_doc.find_item(id))
            if (m_doc.item_editable(*it) && ((it->image() && it->image()->asset) || it->vector()))
                targets.push_back(id);
    if (targets.empty())
        return false;
    /* Turns less than a second apart are one gesture, one undo step */
    const double now = glfwGetTime();
    if (now - m_wheel_scale_time > 0.8)
        push_undo();
    m_wheel_scale_time = now;
    const float k = (float) std::pow(1.1, (double) rel.y());
    const Point at = page_point_from_screen(screen()->mouse_pos());
    for (ItemId id : targets) {
        Item *it = m_doc.find_item(id);
        if (!it)
            continue;
        Point a = it->xf.inverse().apply(at);
        if (a.x < 0.f || a.x > it->w || a.y < 0.f || a.y > it->h)
            a = {it->w * 0.5f, it->h * 0.5f};
        auto scale = [&](float &x, float &y, float &w, float &h) {
            if (std::fabs(w * k) < 1.f || std::fabs(h * k) < 1.f)
                return;                  // no smaller than a point
            x = a.x + (x - a.x) * k;
            y = a.y + (y - a.y) * k;
            w *= k;
            h *= k;
        };
        if (PlacedImage *im = it->image())
            scale(im->x, im->y, im->w, im->h);
        else if (PlacedVector *pv = it->vector())
            scale(pv->x, pv->y, pv->w, pv->h);
    }
    defer_selection_changed();
    if (on_document_change)
        on_document_change();
    if (screen())
        screen()->redraw();
    return true;
}

/* A modifier as it is now. The screen refreshes the modifiers it passes
 * along only on clicks, so one pressed mid-drag is read from the keyboard. */
bool ComposerView::key_held(int modifiers, int mod, int key_left, int key_right) const {
    if (modifiers & mod)
        return true;
    const Screen *s = screen();
    GLFWwindow *win = s ? s->glfw_window() : nullptr;
    return win && (glfwGetKey(win, key_left) == GLFW_PRESS ||
                   glfwGetKey(win, key_right) == GLFW_PRESS);
}

bool ComposerView::mouse_button_event(const Vector2i &p, int button, bool down, int modifiers) {
    if (m_story_mode)
        return story_mouse_button(button, down, modifiers);
    if (m_preview) {
        /* Nothing to pick up: a left drag pans, as the hand would */
        if (button == GLFW_MOUSE_BUTTON_1)
            m_pan_drag = down;
        request_focus();                 // so Escape reaches us
        return true;
    }
    if (m_placing) {
        if (down)
            end_placement(button == GLFW_MOUSE_BUTTON_1);
        return true;
    }
    if (button == GLFW_MOUSE_BUTTON_2) {
        /* The right-click menu: on what is under the pointer */
        if (!down || !on_context_menu)
            return true;
        if (m_point_page != m_page)
            turn_page_keeping_selection(m_point_page);
        const Point at = page_point_from_screen(screen()->mouse_pos());
        m_context_pt = at;
        if (!editing() && !m_pen.active) {   // a path being drawn keeps the pointer's job
            /* An unselected item under the pointer becomes the selection.
             * Empty space keeps it, so a click just beside the selection
             * still offers its commands. */
            const Hit hit = hit_test(at, m_page);
            if (hit.item && !is_selected(hit.item))
                m_sel = with_groups({hit.item});
            selection_changed();
            if (screen())
                screen()->redraw();
        }
        request_focus();
        on_context_menu(screen()->mouse_pos());
        return true;
    }
    if (button != GLFW_MOUSE_BUTTON_1)
        return Widget::mouse_button_event(p, button, down, modifiers);
    if (!down && m_margin_drag.active) {
        const bool saved = m_margin_drag.saved;
        m_margin_drag = MarginDrag();
        m_pointer_down = false;
        if (saved) {
            recompose();                 // fitted frames and columns follow
            if (on_document_change)
                on_document_change();
        }
        if (screen())
            screen()->redraw();
        return true;
    }
    if (!down && m_guide_drag.active) {
        /* A guide moved with the pointer tool (a ruler's own drag ends on
           the ruler, before this) */
        m_pointer_down = false;
        end_guide_drag(screen()->mouse_pos(), false);
        return true;
    }
    const Point pt = page_point_from_screen(screen()->mouse_pos());

    if (!down) {
        m_pointer_down = false;
        flush_deferred();                // the drag's last move, before it ends
        m_smart.clear();
        if (m_tool == Tool::Pen) {
            pen_release();
            return true;
        }
        if (m_creating) {
            finish_creation();
        } else if (m_marquee) {
            /* Select what the marquee encloses, as PageMaker does. */
            Bounds box;
            box.add(m_drag_start);
            box.add(m_marquee_end);
            if (!m_marquee_add)
                m_sel.clear();
            /* Every page in view: the marquee can cross onto the next */
            std::vector<PageSlot> slots;
            float aw, ah;
            arrangement(page_gap(), m_doc, m_page, m_page_view, slots, aw, ah);
            for (const PageSlot &sl : slots) {
                if (sl.index >= m_doc.pages.size())
                    continue;
                const Point d = page_shift(m_page, sl.index);
                Bounds there;
                there.add(Point{box.x0 + d.x, box.y0 + d.y});
                there.add(Point{box.x1 + d.x, box.y1 + d.y});
                for (const Item &it : m_doc.pages[sl.index].items)
                    if (there.contains(item_bounds(it)) && !is_selected(it.id) &&
                        m_doc.item_editable(it))
                        m_sel.push_back(it.id);
            }
            m_sel = with_groups(m_sel);  // a group comes whole
            m_marquee = false;
            selection_changed();
            if (screen())
                screen()->redraw();
        } else if (m_tool == Tool::Pointer && m_drag_target &&
                   (m_drag == Handle::Windowshade || m_drag == Handle::TopTab)) {
            /* A click (no drag) on a windowshade tab is a threading gesture:
             * the red overset arrow picks the story up, a child's top tab
             * merges it back into the parent. */
            float travel = std::fabs(pt.x - m_drag_start.x) + std::fabs(pt.y - m_drag_start.y);
            size_t ti = 0;
            const StoryEntry *se = m_doc.story_of(m_drag_target, &ti);
            if (travel <= 2.f && se) {
                const size_t si = m_doc.story_index(se->id);
                const bool last = ti + 1 == se->thread.size();
                if (m_drag == Handle::Windowshade && last && si < m_comp.size() &&
                    m_comp[si].overset) {
                    m_sel = {m_drag_target};
                    begin_placement(pt);
                } else if (m_drag == Handle::TopTab && ti > 0) {
                    push_undo();             // merge into the parent block
                    ItemId parent = se->thread[ti - 1];
                    m_doc.remove_item(m_drag_target);
                    m_sel = {parent};
                    recompose();
                    selection_changed();
                    if (screen())
                        screen()->redraw();
                }
            }
        }
        if (m_drag == Handle::Move && m_gesture_saved && m_tool != Tool::Crop)
            adopt_moved_items();
        m_drag = Handle::None;
        m_drag_target = 0;
        m_selecting = false;
        m_rotating = false;
        return true;
    }
    request_focus();
    m_gesture_page = m_point_page;
    m_pointer_down = true;
    m_smart.clear();
    m_hover_snap = false;
    if (m_gesture_page != m_page)
        turn_page_keeping_selection(m_gesture_page);   // a selection can span pages
    m_burst_open = false;                // any click ends a typing or nudging run
    m_merged_key = nullptr;              // ... or a palette spin
    const bool shift = (modifiers & GLFW_MOD_SHIFT) != 0;

    if (m_tool == Tool::Text) {
        if (const Hit th = text_handle_at(pt, m_page); th.item) {
            /* A handle of the block being edited: resize it as the pointer
             * does, the caret staying where it is */
            m_selecting = false;
            m_drag_start = pt;
            m_gesture_saved = false;
            m_drag = th.handle;
            m_drag_target = th.item;
            m_drag_group = 0;
            m_drag_items.clear();
            if (const Item *it = m_doc.find_item(th.item))
                m_drag_items.push_back(*it);
            m_drag_bounds = m_drag_items.empty() ? Bounds() : item_bounds(m_drag_items.front());
            m_burst_open = false;        // the resize is its own undo step
            return true;
        }
        double now = glfwGetTime();
        bool near = std::fabs(pt.x - m_down_pt.x) + std::fabs(pt.y - m_down_pt.y) <= 4.f;
        ItemId frame = text_frame_at(pt, m_page);
        const StoryEntry *se = frame ? m_doc.story_of(frame) : nullptr;
        const bool same_story = se && se->id == m_edit_story;
        if (!shift && m_last_click >= 0.0 && now - m_last_click < 0.4 && near && same_story)
            m_clicks = std::min(m_clicks + 1, 3);
        else
            m_clicks = 1;
        m_last_click = now;
        m_down_pt = pt;
        m_goal_x = -1.f;

        m_typing_on = false;
        if (!se) {
            begin_creation(pt);          // drag out a new text block (a click stops editing)
        } else {
            const bool extend = shift && same_story;
            m_edit_story = se->id;
            TextPos pos = text_pos_at(pt);
            if (extend || m_clicks <= 1) {
                place_caret(pos, extend);
                m_selecting = true;
            } else if (m_clicks == 2) {
                auto w = word_at(se->story, pos);
                m_anchor = w.first;
                m_caret = w.second;
            } else {
                m_anchor = {pos.para, 0};
                m_caret = {pos.para, para_length(se->story.paragraphs[pos.para])};
            }
        }
        selection_changed();
        if (screen())
            screen()->redraw();
        return true;
    }

    m_edit_story = 0;
    m_typing_on = false;
    m_drag_start = pt;
    m_gesture_saved = false;             // a new drag, not yet snapshotted
    m_press_time = glfwGetTime();
    m_drag = Handle::None;
    m_drag_target = 0;
    m_drag_group = 0;

    if (m_tool == Tool::Pen)
        return pen_press(pt, modifiers);
    if (m_tool == Tool::Line || m_tool == Tool::Rect || m_tool == Tool::Ellipse ||
        m_tool == Tool::Polygon) {
        begin_creation(pt);
        return true;
    }

    if (m_tool == Tool::Pointer && shift && (modifiers & SYSTEM_COMMAND_MOD) &&
        !m_doc.linked_editing()) {
        /* Cmd+Shift+click: take over the master item under the pointer
         * (with its group) for this page, and pick it up */
        if (const ItemId copy = master_copy_at(pt, m_page)) {
            push_undo();
            m_doc.override_master_items(m_page, {copy});
            m_sel.clear();
            recompose();
            if (on_document_change)
                on_document_change();
        }
    }
    Hit hit = hit_test(pt, m_page);
    if (m_tool == Tool::Pointer && hit.item && hit.handle == Handle::Move && !shift) {
        /* Double-click a path: the pen, to edit its points */
        const Item *h = m_doc.find_item(hit.item);
        const double now = glfwGetTime();
        if (h && is_path(*h) && hit.item == m_path_click && now - m_path_click_time < 0.4) {
            const ItemId id = hit.item;
            m_path_click = 0;
            m_pointer_down = false;
            set_tool(Tool::Pen);
            m_sel = {id};
            m_pen_edit = PenEdit{id};
            selection_changed();
            if (screen())
                screen()->redraw();
            return true;
        }
        m_path_click = h && is_path(*h) ? hit.item : 0;
        m_path_click_time = now;
    }
    if (m_tool == Tool::Pointer && !hit.item && !shift && !master_mode()) {
        /* Double-click a master item: Edit Master Here */
        const ItemId copy = master_copy_at(pt, m_page);
        const double now = glfwGetTime();
        if (copy && copy == m_copy_click && now - m_copy_click_time < 0.4) {
            m_copy_click = 0;
            m_pointer_down = false;
            edit_master_here(copy);
            if (screen())
                screen()->redraw();
            return true;
        }
        m_copy_click = copy;
        m_copy_click_time = now;
    }
    bool all_pages = false;
    const int guide = m_tool == Tool::Pointer && !hit.item && m_show_guides && !m_lock_guides
                      ? guide_at(pt, m_page, all_pages) : -1;
    if (guide < 0 && m_tool == Tool::Pointer && !hit.item && !shift && mode_master() &&
        m_show_guides && !m_lock_guides) {
        /* Editing a master: its margin guides move with the pointer */
        const int edge = margin_edge_at(pt, m_page);
        if (edge >= 0) {
            m_margin_drag = MarginDrag();
            m_margin_drag.active = true;
            m_margin_drag.edge = edge;
            m_margin_drag.page = m_page;
            return true;
        }
    }
    if (guide >= 0) {
        /* Pick up a ruler guide: it moves along its axis, and dropped off
           the pages it goes */
        const std::vector<Guide> &gs = all_pages ? m_doc.guides : m_doc.pages[m_page].guides;
        m_guide_drag = GuideDrag();
        m_guide_drag.active = true;
        m_guide_drag.vertical = gs[(size_t) guide].vertical;
        m_guide_drag.all_pages = all_pages;
        m_guide_drag.index = guide;
        m_guide_drag.page = m_page;
        m_guide_drag.pos = gs[(size_t) guide].pos;
        m_guide_drag.over = true;
        return true;
    }
    if (m_tool == Tool::Rotate) {
        if (hit.item && !is_selected(hit.item))
            m_sel = with_groups({hit.item});
        else if (!hit.item)
            m_sel.clear();
        m_rotating = hit.item != 0;
        m_drag_target = hit.item;
    } else if (!hit.item) {
        if (!shift)
            m_sel.clear();
        m_marquee = true;
        m_marquee_add = shift;
        m_marquee_end = pt;
    } else if (hit.handle != Handle::Move) {
        m_drag = hit.handle;             // a handle of a selected item (or group)
        m_drag_target = hit.item;
        m_drag_group = hit.group;
    } else if (shift) {
        /* Shift-click adds or takes away the item's whole group */
        const std::vector<ItemId> members = m_doc.group_members(hit.item);
        if (is_selected(hit.item)) {
            for (ItemId m : members)
                m_sel.erase(std::remove(m_sel.begin(), m_sel.end(), m), m_sel.end());
        } else {
            for (ItemId m : members)
                if (!is_selected(m))
                    m_sel.push_back(m);
            m_drag = Handle::Move;
        }
    } else {
        if (!is_selected(hit.item))
            m_sel = with_groups({hit.item});
        m_drag = Handle::Move;
    }

    m_drag_items.clear();
    for (ItemId id : m_sel)
        if (const Item *it = m_doc.find_item(id))
            m_drag_items.push_back(*it);
    m_drag_bounds = selection_bounds();
    selection_changed();
    if (screen())
        screen()->redraw();
    return true;
}

/* How long a press holds before dragging moves the selection, seconds. */
static constexpr double kMoveDelay = 0.15;

bool ComposerView::mouse_drag_event(const Vector2i &p, const Vector2i &rel, int, int modifiers) {
    if (m_story_mode) {
        if (m_selecting && editing()) {
            m_caret = story_pos_at(local_from_screen(p + parent()->absolute_position()));
            m_goal_x = -1.f;
            m_story_follow = true;
            if (screen())
                screen()->redraw();
        }
        return true;
    }
    if (m_preview) {
        if (m_pan_drag)
            if (auto *panel = dynamic_cast<ZoomScrollPanel *>(parent())) {
                const ZoomScrollPanel::Vector2d at = panel->pan_offset();
                panel->set_pan_offset(ZoomScrollPanel::Vector2d(at.x() + rel.x(), at.y() + rel.y()));
                panel->set_scroll(panel->scroll());   // lays out and redraws at the new offset
            }
        return true;
    }
    /* Screen hands drags to us relative to our parent and without the
     * panel's zoom. Its mouse_pos() still holds the previous event here, so
     * rebuild this event's screen point instead. */
    if (m_guide_drag.active) {
        guide_drag_to(p + parent()->absolute_position(), m_guide_drag.all_pages);
        return true;
    }
    const Point pt = page_point_from_screen(p + parent()->absolute_position());
    const bool shift = (modifiers & GLFW_MOD_SHIFT) != 0;
    if (m_margin_drag.active) {
        margin_drag_to(pt);
        return true;
    }
    if (m_tool == Tool::Pen) {
        pen_drag(pt, shift);
        return true;
    }
    if (m_selecting && editing()) {
        m_caret = text_pos_at(pt);
        m_goal_x = -1.f;
        if (screen())
            screen()->redraw();
        return true;
    }
    if (m_creating) {
        update_creation(pt, shift);
        return true;
    }
    if (m_marquee) {
        m_marquee_end = pt;
        return true;
    }
    if (!m_rotating && (m_drag == Handle::None || m_drag == Handle::TopTab))
        return true;
    /* A click that wobbles a hair doesn't move what it selects: a move
     * starts only once the button has been held a moment */
    if (m_drag == Handle::Move && !m_rotating && !m_gesture_saved &&
        glfwGetTime() - m_press_time < kMoveDelay)
        return true;
    if (!m_gesture_saved) {
        push_undo();                     // one undo step for the whole drag
        m_gesture_saved = true;
    }
    const Point d{pt.x - m_drag_start.x, pt.y - m_drag_start.y};

    if (m_rotating) {
        /* Turn the whole selection about the center of its bounds. */
        const Point c{(m_drag_bounds.x0 + m_drag_bounds.x1) * 0.5f,
                      (m_drag_bounds.y0 + m_drag_bounds.y1) * 0.5f};
        float delta = std::atan2(pt.y - c.y, pt.x - c.x) -
                      std::atan2(m_drag_start.y - c.y, m_drag_start.x - c.x);
        if (shift && !m_drag_items.empty()) {
            const float step = kPi / 12.f, r0 = m_drag_items.front().xf.rotation();
            delta = std::round((r0 + delta) / step) * step - r0;
        }
        for (const Item &o : m_drag_items)
            if (Item *it = m_doc.find_item(o.id))
                it->xf = Transform::rotate_about(o.xf, c, delta);
        defer_selection_changed();
        return true;                     // turning doesn't change the composition
    }

    if (m_drag == Handle::Move) {
        /* Crop slides the picture inside the frame. The frame stays. */
        if (m_tool == Tool::Crop) {
            bool panned = false;
            for (const Item &o : m_drag_items) {
                Item *it = m_doc.find_item(o.id);
                if (!it || !(o.image() || o.vector()))
                    continue;
                Point dl = o.xf.inverse().apply_vector(d);
                bool lock_x = false, lock_y = false;
                if (shift) {
                    if (std::fabs(dl.x) >= std::fabs(dl.y)) { dl.y = 0; lock_y = true; }
                    else { dl.x = 0; lock_x = true; }
                }
                /* With Snap on, an edge of the picture near an edge of the
                 * frame lands on it (the nearer pair, per axis, within the
                 * snap distance on screen). A locked axis stays put. */
                float px0, py0, pw, ph;
                if (o.image()) {
                    px0 = o.image()->x; py0 = o.image()->y; pw = o.image()->w; ph = o.image()->h;
                } else {
                    px0 = o.vector()->x; py0 = o.vector()->y; pw = o.vector()->w; ph = o.vector()->h;
                }
                if (m_snap) {
                    const float tol = kSnapPx / (zoom() * item_scale(o.xf));
                    auto snap_axis = [tol](float pos, float size, float frame) {
                        const float a = std::min(pos, pos + size), b = std::max(pos, pos + size);
                        float best = tol + 1.f;
                        for (float e : {a, b})
                            for (float f : {0.f, frame})
                                if (std::fabs(f - e) < std::fabs(best))
                                    best = f - e;
                        return std::fabs(best) <= tol ? best : 0.f;
                    };
                    if (!lock_x)
                        dl.x += snap_axis(px0 + dl.x, pw, o.w);
                    if (!lock_y)
                        dl.y += snap_axis(py0 + dl.y, ph, o.h);
                }
                if (o.image()) {
                    PlacedImage im = *o.image();
                    im.x += dl.x;
                    im.y += dl.y;
                    it->content = im;
                } else {
                    PlacedVector v = *o.vector();
                    v.x += dl.x;
                    v.y += dl.y;
                    it->content = v;
                }
                panned = true;
            }
            if (panned) {
                defer_selection_changed();
                return true;
            }
        }
        const Point sd = snap_move(m_drag_bounds, d);
        for (const Item &o : m_drag_items)
            if (Item *it = m_doc.find_item(o.id))
                it->xf = Transform::translate(sd.x, sd.y) * o.xf;
        Bounds now = m_drag_bounds;
        now.x0 += sd.x; now.x1 += sd.x; now.y0 += sd.y; now.y1 += sd.y;
        note_alignments(now);
        defer_selection_changed();
        return true;                     // nor does moving
    }

    if (m_drag_group) {
        resize_group(d, modifiers);
        return true;
    }

    /* Resize one item in its own space: snap the dragged handle, move edges
     * of (0, 0)-(w, h), then fold the new origin into the transform. */
    auto orig = std::find_if(m_drag_items.begin(), m_drag_items.end(),
                             [&](const Item &i) { return i.id == m_drag_target; });
    Item *it = m_doc.find_item(m_drag_target);
    if (orig == m_drag_items.end() || !it)
        return true;
    const Item &o = *orig;
    const int hidx = m_drag == Handle::TopLeft ? 1 : m_drag == Handle::TopRight ? 2 :
                     m_drag == Handle::BottomLeft ? 3 : m_drag == Handle::BottomRight ? 4 :
                     m_drag == Handle::Top ? 6 : m_drag == Handle::Bottom ? 7 :
                     m_drag == Handle::Left ? 8 : m_drag == Handle::Right ? 9 : 5;
    const Point h0 = o.xf.apply(handle_point(o, hidx));
    const Point h1 = snap_point({h0.x + d.x, h0.y + d.y});
    const Point dl = o.xf.inverse().apply_vector({h1.x - h0.x, h1.y - h0.y});
    float x0 = 0, y0 = 0, x1 = o.w, y1 = o.h;
    if (is_line(o)) {
        if (m_drag == Handle::TopLeft)          { x0 += dl.x; y0 += dl.y; }
        else if (m_drag == Handle::BottomRight) { x1 += dl.x; y1 += dl.y; }
    } else {
        switch (m_drag) {
        case Handle::TopLeft:     x0 = std::min(x0 + dl.x, x1 - kMinBlock); y0 = std::min(y0 + dl.y, y1 - kMinBlock); break;
        case Handle::TopRight:    x1 = std::max(x1 + dl.x, x0 + kMinBlock); y0 = std::min(y0 + dl.y, y1 - kMinBlock); break;
        case Handle::BottomLeft:  x0 = std::min(x0 + dl.x, x1 - kMinBlock); y1 = std::max(y1 + dl.y, y0 + kMinBlock); break;
        case Handle::BottomRight: x1 = std::max(x1 + dl.x, x0 + kMinBlock); y1 = std::max(y1 + dl.y, y0 + kMinBlock); break;
        case Handle::Windowshade:
        case Handle::Bottom:      y1 = std::max(y1 + dl.y, y0 + kMinBlock); break;
        case Handle::Top:         y0 = std::min(y0 + dl.y, y1 - kMinBlock); break;
        case Handle::Left:        x0 = std::min(x0 + dl.x, x1 - kMinBlock); break;
        case Handle::Right:       x1 = std::max(x1 + dl.x, x0 + kMinBlock); break;
        default: break;
        }
        /* A picture's corners keep its proportions, by whichever side moved
         * further, about the opposite corner; Ctrl resizes freely. */
        const bool corner = is_corner(m_drag);
        if ((o.image() || o.vector()) && m_tool == Tool::Pointer && corner && o.w > 0 && o.h > 0 &&
            !key_held(modifiers, GLFW_MOD_CONTROL, GLFW_KEY_LEFT_CONTROL, GLFW_KEY_RIGHT_CONTROL)) {
            const float s = std::max({(x1 - x0) / o.w, (y1 - y0) / o.h,
                                      kMinBlock / std::min(o.w, o.h)});
            const float w = o.w * s, h = o.h * s;
            const bool left = m_drag == Handle::TopLeft || m_drag == Handle::BottomLeft;
            const bool top = m_drag == Handle::TopLeft || m_drag == Handle::TopRight;
            if (left) x0 = x1 - w; else x1 = x0 + w;
            if (top)  y0 = y1 - h; else y1 = y0 + h;
        }
    }
    it->w = x1 - x0;
    it->h = y1 - y0;
    it->xf = o.xf * Transform::translate(x0, y0);
    /* Crop moves the frame and leaves the picture on the page; so does an
     * edge's middle handle (one side moving would squish it, as in InDesign
     * the frame crops). The pointer's corners scale the picture with it. */
    const bool crop = m_tool == Tool::Crop || is_side(m_drag);
    if (const PlacedImage *im = o.image()) {
        if (crop)
            it->content = crop_placement(*im, x0, y0);
        else
            it->content = scale_placement(*im, o.w, o.h, it->w, it->h);
    }
    if (const PlacedVector *pv = o.vector()) {
        if (crop)
            it->content = crop_placement(*pv, x0, y0);
        else
            it->content = scale_placement(*pv, o.w, o.h, it->w, it->h);
    }
    if (it->is_text())
        defer_recompose(it->id);
    note_alignments(item_bounds(*it));
    defer_selection_changed();
    return true;
}

/* `it` as `o` scaled by sx, sy (page axes) about `from`, which lands on
 * `to`. Its width and height scale by how much the scale stretches the
 * item's own axes, so a turned item keeps its angle; pictures scale with
 * their frames, never squished. The caller reflows text. */
static void scale_item_from(Item &it, const Item &o, Point from, Point to, float sx, float sy) {
    auto stretch = [&](Point v) {
        const float len = std::hypot(v.x, v.y);
        return len > 0.f ? std::hypot(v.x * sx, v.y * sy) / len : 1.f;
    };
    it.w = o.w * stretch(o.xf.apply_vector({1.f, 0.f}));
    it.h = o.h * stretch(o.xf.apply_vector({0.f, 1.f}));
    const Point p = o.xf.apply({0.f, 0.f});
    it.xf = o.xf;
    it.xf.e = to.x + (p.x - from.x) * sx;
    it.xf.f = to.y + (p.y - from.y) * sy;
    /* Pictures keep their proportions when the frame stretches unevenly */
    if (const PlacedImage *im = o.image())
        it.content = scale_placement_keep_aspect(*im, o.w, o.h, it.w, it.h);
    if (const PlacedVector *pv = o.vector())
        it.content = scale_placement_keep_aspect(*pv, o.w, o.h, it.w, it.h);
}

/* The group's box (or the box around a selection of several items), as it
 * was at the press, goes from its fixed corner to the dragged one. Every member's origin moves with the box; its width and
 * height scale by how much the box stretched along the item's own axes,
 * so a turned item keeps its angle. Pictures scale with their frames and
 * text reflows in its new frame (the type keeps its size). As with a
 * picture, the box keeps its proportions unless Ctrl is held. */
void ComposerView::resize_group(Point d, int modifiers) {
    /* The box's members: the group's (and the groups inside it), or every
     * selected item on this page for the selection's box */
    auto member = [&](const Item &o) {
        if (m_drag_group == kSelectionBox) {
            size_t pg = 0;
            return m_doc.find_item(o.id, &pg) != nullptr && pg == m_page;
        }
        return o.group && o.root_group() == m_drag_group;
    };
    std::vector<const Item *> members;
    Bounds b;
    for (const Item &o : m_drag_items)
        if (member(o)) {
            members.push_back(&o);
            b.add(item_bounds(o));
        }
    if (b.empty() || b.x1 - b.x0 <= 0.f || b.y1 - b.y0 <= 0.f)
        return;
    const bool left = m_drag == Handle::TopLeft || m_drag == Handle::BottomLeft || m_drag == Handle::Left;
    const bool top = m_drag == Handle::TopLeft || m_drag == Handle::TopRight || m_drag == Handle::Top;
    /* An edge's middle moves that side only: the other axis keeps its size */
    const bool only_x = m_drag == Handle::Left || m_drag == Handle::Right;
    const bool only_y = m_drag == Handle::Top || m_drag == Handle::Bottom;
    const Point c0{left ? b.x0 : b.x1, top ? b.y0 : b.y1};
    const Point c1 = snap_point({c0.x + d.x, c0.y + d.y});
    const float w0 = b.x1 - b.x0, h0 = b.y1 - b.y0;
    float sx = only_y ? 1.f
                      : (left ? b.x1 - std::min(c1.x, b.x1 - kMinBlock)
                              : std::max(c1.x, b.x0 + kMinBlock) - b.x0) / w0;
    float sy = only_x ? 1.f
                      : (top ? b.y1 - std::min(c1.y, b.y1 - kMinBlock)
                             : std::max(c1.y, b.y0 + kMinBlock) - b.y0) / h0;
    if (!only_x && !only_y &&
        !key_held(modifiers, GLFW_MOD_CONTROL, GLFW_KEY_LEFT_CONTROL, GLFW_KEY_RIGHT_CONTROL))
        sx = sy = std::max(sx, sy);
    /* The fixed corner stays put */
    const float nx0 = left ? b.x1 - w0 * sx : b.x0;
    const float ny0 = top ? b.y1 - h0 * sy : b.y0;
    Bounds now;
    for (const Item *op : members) {
        const Item &o = *op;
        Item *it = m_doc.find_item(o.id);
        if (!it)
            continue;
        scale_item_from(*it, o, {b.x0, b.y0}, {nx0, ny0}, sx, sy);
        now.add(item_bounds(*it));
        if (it->is_text())
            defer_recompose(it->id);
    }
    note_alignments(now);
    defer_selection_changed();
}

bool ComposerView::mouse_motion_event(const Vector2i &p, const Vector2i &rel, int button,
                                      int modifiers) {
    if (m_story_mode) {
        const float x = (float) p.x() - (float) m_pos.x();
        set_cursor(x < 132.f ? Cursor::Arrow : Cursor::IBeam);
        return true;
    }
    if (m_preview) {
        set_cursor(Cursor::Hand);
        return true;
    }
    if (m_placing) {
        /* The picked-up story follows the pointer, text flowed in live.
         * Use the event point (the panel already applied the zoom); the
         * screen's mouse_pos still holds the previous event's point. */
        const Point at = page_point_from_local(Vector2f((float) p.x(), (float) p.y()) - Vector2f(m_pos));
        if (!m_sel.empty())
            if (Item *it = m_doc.find_item(m_sel.front()))
                it->xf = Transform::translate(at.x - it->w * 0.5f, at.y + 8.f);
        set_cursor(Cursor::Crosshair);
        return true;
    }
    /* The panel already applied the zoom to the event point. */
    const Point pt = page_point_from_local(Vector2f((float) p.x(), (float) p.y()) - Vector2f(m_pos));
    const size_t page = m_point_page;
    hover_creation_point(pt, page);
    if (m_pen.active && !m_pen.dragging) {
        m_pen.hover = (modifiers & GLFW_MOD_SHIFT) && !m_pen.nodes.empty()
                          ? constrain_45(m_pen.nodes.back().p, pt) : pt;
        if (screen())
            screen()->redraw();
    }
    switch (m_tool) {
    case Tool::Text:
        switch (text_handle_at(pt, page).handle) {
        case Handle::TopLeft: case Handle::TopRight:
        case Handle::BottomLeft: case Handle::BottomRight:
            set_cursor(Cursor::HVResize); break;
        case Handle::Windowshade: set_cursor(Cursor::VResize); break;
        case Handle::Left: case Handle::Right: set_cursor(Cursor::HResize); break;
        default:
            set_cursor(text_frame_at(pt, page) ? Cursor::IBeam : Cursor::Crosshair);
        }
        break;
    case Tool::Pointer:
        switch (hit_test(pt, page).handle) {
        case Handle::TopLeft: case Handle::TopRight:
        case Handle::BottomLeft: case Handle::BottomRight:
            set_cursor(Cursor::HVResize); break;
        case Handle::Windowshade:
        case Handle::Top: case Handle::Bottom: set_cursor(Cursor::VResize); break;
        case Handle::Left: case Handle::Right: set_cursor(Cursor::HResize); break;
        case Handle::TopTab: set_cursor(Cursor::Hand); break;
        case Handle::None: {
            /* Over a ruler guide (and no item): it can be dragged */
            bool all_pages = false;
            const int g = m_show_guides && !m_lock_guides ? guide_at(pt, page, all_pages) : -1;
            if (g >= 0) {
                const std::vector<Guide> &gs = all_pages ? m_doc.guides : m_doc.pages[page].guides;
                set_cursor(gs[(size_t) g].vertical ? Cursor::HResize : Cursor::VResize);
            } else {
                set_cursor(Cursor::Arrow);
            }
            break;
        }
        default: set_cursor(Cursor::Arrow); break;
        }
        break;
    case Tool::Crop: {
        Hit hit = hit_test(pt, page);
        switch (hit.handle) {
        case Handle::TopLeft: case Handle::TopRight:
        case Handle::BottomLeft: case Handle::BottomRight:
            set_cursor(Cursor::HVResize); break;
        case Handle::Top: case Handle::Bottom: set_cursor(Cursor::VResize); break;
        case Handle::Left: case Handle::Right: set_cursor(Cursor::HResize); break;
        case Handle::Move:
            if (const Item *it = m_doc.find_item(hit.item))
                if (it->is_image() || it->is_vector()) { set_cursor(Cursor::Hand); break; }
            set_cursor(Cursor::Arrow); break;
        default:
            set_cursor(Cursor::Arrow); break;
        }
        break;
    }
    default:
        set_cursor(Cursor::Crosshair);   // rotate and the drawing tools
        break;
    }
    return Widget::mouse_motion_event(p, rel, button, modifiers);
}

bool ComposerView::focus_event(bool focused) {
    Widget::focus_event(focused);        // sets m_focused; the Screen gates on it
    if (screen())
        screen()->redraw();              // the caret comes and goes with focus
    return true;
}

/* ---- Drawing tools ------------------------------------------------------- */

bool ComposerView::check_active_layer() {
    if (m_doc.active_layer_editable())
        return true;
    const Layer *l = m_doc.find_layer(m_doc.active_layer);
    if (on_note)
        on_note("Layer \"" + (l ? l->name : std::string()) + "\" is " +
                (l && !l->visible ? "hidden" : "locked") + ": choose another layer to add to");
    return false;
}

void ComposerView::begin_creation(const Point &pt) {
    if (!check_active_layer())
        return;
    m_creation_saved = m_doc;            // the undo step, once something is drawn
    m_creation_version = m_version;
    const Point p = snap_point(pt);
    m_drag_start = p;
    m_hover_snap = false;
    note_point_alignments(p);            // shown until the drag draws the box
    if (m_tool == Tool::Text) {
        /* A new story: one empty "Body text" paragraph in the default type. */
        Paragraph para;
        para.style.name = "Body text";
        para.style.leading_method = m_doc.setup.leading_method;   // the document's default
        para.runs.push_back(Run{m_default_type, ""});
        Story s;
        s.paragraphs.push_back(para);
        StoryId sid = m_doc.add_story(std::move(s));
        m_created = m_doc.add_text_frame(m_page, sid, 0, 0, Transform::translate(p.x, p.y));
    } else {
        Item it;
        it.xf = Transform::translate(p.x, p.y);
        Shape sh = m_default_shape;
        sh.kind = m_tool == Tool::Line ? Shape::Kind::Line :
                  m_tool == Tool::Ellipse ? Shape::Kind::Ellipse :
                  m_tool == Tool::Polygon ? Shape::Kind::Polygon : Shape::Kind::Rect;
        it.content = sh;
        m_created = m_doc.add_item(m_page, it);
        m_sel = {m_created};
    }
    m_creating = true;
}

void ComposerView::update_creation(Point pt, bool constrain) {
    Item *it = m_doc.find_item(m_created);
    if (!it)
        return;
    const Point a = m_drag_start;
    Point b = snap_point(pt);
    float dx = b.x - a.x, dy = b.y - a.y;
    if (is_line(*it)) {
        if (constrain) {                 // 45 degree steps
            const float ang = std::round(std::atan2(dy, dx) / (kPi / 4)) * (kPi / 4);
            const float len = std::hypot(dx, dy);
            dx = len * std::cos(ang);
            dy = len * std::sin(ang);
        }
        it->xf = Transform::translate(a.x, a.y);
        it->w = dx;
        it->h = dy;
    } else {
        if (constrain) {                 // square, circle, regular polygon
            const float s = std::max(std::fabs(dx), std::fabs(dy));
            dx = std::copysign(s, dx);
            dy = std::copysign(s, dy);
        }
        it->xf = Transform::translate(std::min(a.x, a.x + dx), std::min(a.y, a.y + dy));
        it->w = std::fabs(dx);
        it->h = std::fabs(dy);
    }
    if (it->is_text())
        defer_recompose(it->id);
    note_alignments(item_bounds(*it));
    defer_selection_changed();
}

void ComposerView::finish_creation() {
    m_creating = false;
    Item *it = m_doc.find_item(m_created);
    const float extent = it ? std::hypot(it->w, it->h) : 0.f;
    if (!it || extent < kMinDraw) {
        /* A click, not a drag: nothing was drawn, nothing to undo. */
        m_doc = m_creation_saved;
        m_created = 0;
        if (m_tool == Tool::Text)
            m_edit_story = 0;            // a click outside the text stops editing
        else
            m_sel.clear();
        recompose();
        selection_changed();
        if (screen())
            screen()->redraw();
        return;
    }
    push_snapshot(std::move(m_creation_saved), m_creation_version);
    if (it->is_text()) {
        it->w = std::max(it->w, kMinBlock);
        it->h = std::max(it->h, kMinBlock);
        if (const StoryEntry *se = m_doc.story_of(it->id)) {
            m_edit_story = se->id;       // ready to type into the new block
            m_caret = m_anchor = {};
        }
        m_sel.clear();
    }
    m_created = 0;
    recompose();
    selection_changed();
    if (screen())
        screen()->redraw();
}

/* ---- The pen tool --------------------------------------------------------- */

namespace {

/* A point's neighbors along the path; an open path's end has itself. */
void node_neighbors(const std::vector<PathNode> &nodes, bool closed, size_t i, Point &prev,
                    Point &next) {
    const size_t n = nodes.size();
    prev = i > 0 ? nodes[i - 1].p : closed ? nodes[n - 1].p : nodes[i].p;
    next = i + 1 < n ? nodes[i + 1].p : closed ? nodes[0].p : nodes[i].p;
}

} // namespace

Item *ComposerView::pen_target() {
    if (m_sel.size() != 1)
        return nullptr;
    Item *it = m_doc.find_item(m_sel.front());
    if (!it || !is_path(*it) || !m_doc.item_editable(*it))
        return nullptr;
    if (m_pen_edit.item != it->id)
        m_pen_edit = PenEdit{it->id};
    return it;
}

ComposerView::PenGrab ComposerView::pen_grab_at(const Item &it, const Point &pt, int &node) const {
    const Point l = it.xf.inverse().apply(pt);
    const float tol = kHandlePx / (zoom() * item_scale(it.xf));
    const std::vector<PathNode> nodes = path_item_nodes(it);
    for (size_t i = 0; i < nodes.size(); ++i)
        if (pdist(l, nodes[i].p) <= tol) {
            node = (int) i;
            return PenGrab::Node;
        }
    for (size_t i = 0; i < nodes.size(); ++i) {
        if (!nodes[i].curve)
            continue;
        if (pdist(l, nodes[i].in) <= tol) {
            node = (int) i;
            return PenGrab::In;
        }
        if (pdist(l, nodes[i].out) <= tol) {
            node = (int) i;
            return PenGrab::Out;
        }
    }
    node = -1;
    return PenGrab::None;
}

bool ComposerView::pen_press(const Point &pt, int modifiers) {
    const bool shift = (modifiers & GLFW_MOD_SHIFT) != 0;
    /* Ctrl (Cmd on the Mac) converts points; Alt too where the window
     * manager lets it through (Linux takes Alt+drag to move windows) */
    const bool convert =
        (modifiers & (GLFW_MOD_CONTROL | SYSTEM_COMMAND_MOD | GLFW_MOD_ALT)) != 0;
    const float tol = kHandlePx / zoom();
    if (m_pen.active && m_pen.page != m_page)
        pen_commit(false);               // drawn on another page: keep it there
    auto redraw = [this] {
        if (screen())
            screen()->redraw();
    };

    if (m_pen.active) {
        /* On the first point: close the path. On the last: end it open. */
        if (m_pen.nodes.size() >= 2 && pdist(pt, m_pen.nodes.front().p) <= tol) {
            pen_commit(true);
            return true;
        }
        if (m_pen.nodes.size() >= 2 && pdist(pt, m_pen.nodes.back().p) <= tol) {
            /* A double-click (the point just put down, clicked again) closes
             * the path; a later click on the last point ends it open */
            const bool dbl = glfwGetTime() - m_pen.placed_at < 0.4;
            pen_commit(dbl && m_pen.nodes.size() >= 3);
            return true;
        }
        Point p = snap_point(pt);
        if (shift && !m_pen.nodes.empty())
            p = constrain_45(m_pen.nodes.back().p, p);
        PathNode n;
        n.p = p;
        corner_node(n);
        m_pen.nodes.push_back(n);
        m_pen.dragging = true;
        m_pen.down = m_pen.hover = p;
        m_pen.placed_at = glfwGetTime();
        redraw();
        return true;
    }

    /* The selected path: its points and handles, or a new point on it */
    if (Item *it = pen_target()) {
        int node = -1;
        const PenGrab grab = pen_grab_at(*it, pt, node);
        if (grab == PenGrab::Node && convert) {
            /* Ctrl+drag pulls curve handles out of the point; Ctrl+click
             * (no drag) switches it between corner and curve (on release) */
            m_pen_edit.node = node;
            m_pen_edit.grab = PenGrab::Pull;
            m_pen_edit.saved = false;
            m_drag_start = pt;
            redraw();
            return true;
        }
        if (grab != PenGrab::None) {
            m_pen_edit.node = node;
            m_pen_edit.grab = grab;
            m_pen_edit.saved = false;
            m_drag_start = pt;
            redraw();
            return true;
        }
        std::vector<PathNode> nodes = path_item_nodes(*it);
        const bool closed = it->shape()->closed;
        const Point l = it->xf.inverse().apply(pt);
        const float ltol = kPickPx / (zoom() * item_scale(it->xf));
        const size_t segs = closed ? nodes.size() : nodes.size() - 1;
        size_t best = SIZE_MAX;
        float best_d = 1e30f, best_t = 0.f;
        for (size_t i = 0; i < segs; ++i) {
            float t = 0.f;
            const float d = nearest_on_segment(nodes, i, l, t);
            if (d < best_d) {
                best_d = d;
                best = i;
                best_t = t;
            }
        }
        if (best != SIZE_MAX && best_d <= ltol + 1e-3f) {
            /* On the outline: a new point there, ready to drag */
            push_undo();
            const size_t at = split_segment(nodes, closed, best, best_t);
            set_path_item_nodes(*it, std::move(nodes));
            m_pen_edit.node = (int) at;
            m_pen_edit.grab = PenGrab::Node;
            m_pen_edit.saved = true;
            m_drag_start = pt;
            selection_changed();
            redraw();
            return true;
        }
    }

    /* A path under the pointer: pick it up for editing */
    const Hit hit = hit_test(pt, m_page);
    if (const Item *h = hit.item ? m_doc.find_item(hit.item) : nullptr; h && is_path(*h)) {
        m_sel = {h->id};
        m_pen_edit = PenEdit{h->id};
        selection_changed();
        redraw();
        return true;
    }

    /* Empty space: a new path's first point */
    if (!check_active_layer())
        return true;
    m_sel.clear();
    m_pen_edit = PenEdit();
    m_pen = PenDraw();
    m_pen.active = true;
    m_pen.page = m_page;
    PathNode n;
    n.p = snap_point(pt);
    corner_node(n);
    m_pen.nodes.push_back(n);
    m_pen.dragging = true;
    m_pen.down = m_pen.hover = n.p;
    m_pen.placed_at = glfwGetTime();
    selection_changed();
    redraw();
    return true;
}

void ComposerView::pen_drag(const Point &pt, bool shift) {
    if (m_pen.active) {
        m_pen.hover = pt;
        if (m_pen.dragging && !m_pen.nodes.empty()) {
            /* Dragging out of a new point pulls its handles: a curve */
            PathNode &n = m_pen.nodes.back();
            Point h = pt;
            if (shift)
                h = constrain_45(n.p, h);
            if (pdist(h, n.p) * zoom() > 3.f) {
                n.curve = true;
                n.out = h;
                n.in = {2 * n.p.x - h.x, 2 * n.p.y - h.y};
            } else {
                corner_node(n);
            }
        }
        if (screen())
            screen()->redraw();
        return;
    }
    if (m_pen_edit.grab == PenGrab::None || m_pen_edit.node < 0)
        return;
    Item *it = m_doc.find_item(m_pen_edit.item);
    if (!it || !is_path(*it))
        return;
    std::vector<PathNode> nodes = path_item_nodes(*it);
    if ((size_t) m_pen_edit.node >= nodes.size())
        return;
    if (!m_pen_edit.saved && m_pen_edit.grab != PenGrab::Pull) {
        push_undo();                     // one undo step for the drag
        m_pen_edit.saved = true;
    }
    PathNode &n = nodes[(size_t) m_pen_edit.node];
    const Transform inv = it->xf.inverse();
    if (m_pen_edit.grab == PenGrab::Pull) {
        /* Handles out of the point, mirrored: it becomes a smooth curve */
        Point h = pt;
        const Point onpage = it->xf.apply(n.p);
        if (pdist(h, onpage) * zoom() <= 3.f && !m_pen_edit.saved)
            return;                      // not a drag yet: maybe a click
        if (!m_pen_edit.saved) {
            push_undo();
            m_pen_edit.saved = true;
        }
        if (shift)
            h = constrain_45(onpage, h);
        const Point l = inv.apply(h);
        n.curve = true;
        n.out = l;
        n.in = {2 * n.p.x - l.x, 2 * n.p.y - l.y};
        set_path_item_nodes(*it, std::move(nodes));
        defer_selection_changed();
        if (screen())
            screen()->redraw();
        return;
    }
    if (m_pen_edit.grab == PenGrab::Node) {
        Point to = snap_point(pt);
        if (shift)                       // straight across or down from where it was
            to = constrain_45(m_drag_start, to);
        const Point l = inv.apply(to);
        const Point d{l.x - n.p.x, l.y - n.p.y};
        for (Point *q : {&n.p, &n.in, &n.out}) {
            q->x += d.x;
            q->y += d.y;
        }
    } else {
        const bool out = m_pen_edit.grab == PenGrab::Out;
        Point h = pt;
        const Point onpage = it->xf.apply(n.p);
        if (shift)
            h = constrain_45(onpage, h);
        const Point l = inv.apply(h);
        Point &mine = out ? n.out : n.in;
        Point &other = out ? n.in : n.out;
        mine = l;
        /* A curve point stays smooth: the other handle turns to stay in
         * line, keeping its length */
        const float len = pdist(n.p, other);
        const float dl = pdist(n.p, mine);
        if (dl > 1e-4f) {
            other = {n.p.x - (mine.x - n.p.x) / dl * len, n.p.y - (mine.y - n.p.y) / dl * len};
        }
    }
    set_path_item_nodes(*it, std::move(nodes));
    defer_selection_changed();           // the palette's X, Y, W, H
    if (screen())
        screen()->redraw();
}

void ComposerView::pen_release() {
    if (m_pen.active) {
        m_pen.dragging = false;
        return;
    }
    const bool saved = m_pen_edit.saved;
    if (m_pen_edit.grab == PenGrab::Pull && !saved) {
        /* Ctrl+click, no drag: a corner becomes a curve, a curve a corner */
        m_pen_edit.grab = PenGrab::None;
        Item *it = m_doc.find_item(m_pen_edit.item);
        if (it && is_path(*it) && m_pen_edit.node >= 0) {
            std::vector<PathNode> nodes = path_item_nodes(*it);
            if ((size_t) m_pen_edit.node < nodes.size()) {
                push_undo();
                PathNode &n = nodes[(size_t) m_pen_edit.node];
                if (n.curve) {
                    corner_node(n);
                } else {
                    Point prev, next;
                    node_neighbors(nodes, it->shape()->closed, (size_t) m_pen_edit.node, prev,
                                   next);
                    smooth_node(n, prev, next);
                }
                set_path_item_nodes(*it, std::move(nodes));
                selection_changed();
                if (on_document_change)
                    on_document_change();
            }
        }
        if (screen())
            screen()->redraw();
        return;
    }
    m_pen_edit.grab = PenGrab::None;
    m_pen_edit.saved = false;
    if (saved) {
        selection_changed();
        if (on_document_change)
            on_document_change();
    }
    if (screen())
        screen()->redraw();
}

bool ComposerView::pen_key(int key) {
    const bool del = key == GLFW_KEY_DELETE || key == GLFW_KEY_BACKSPACE;
    if (m_pen.active) {
        if (key == GLFW_KEY_ENTER || key == GLFW_KEY_KP_ENTER || key == GLFW_KEY_ESCAPE) {
            pen_commit(false);
            return true;
        }
        if (del) {
            /* Take back the last point */
            m_pen.nodes.pop_back();
            m_pen.dragging = false;
            if (m_pen.nodes.empty())
                pen_cancel();
            if (screen())
                screen()->redraw();
            return true;
        }
        return false;
    }
    Item *it = pen_target();
    if (!it || m_pen_edit.node < 0)
        return false;
    if (key == GLFW_KEY_ESCAPE) {
        m_pen_edit.node = -1;            // let go of the point, then (again) the path
        if (screen())
            screen()->redraw();
        return true;
    }
    if (del) {
        std::vector<PathNode> nodes = path_item_nodes(*it);
        if (nodes.size() <= 2 || (size_t) m_pen_edit.node >= nodes.size())
            return false;                // too few to keep: Delete takes the path
        push_undo();
        nodes.erase(nodes.begin() + m_pen_edit.node);
        set_path_item_nodes(*it, std::move(nodes));
        m_pen_edit.node = -1;
        selection_changed();
        if (on_document_change)
            on_document_change();
        if (screen())
            screen()->redraw();
        return true;
    }
    return false;
}

void ComposerView::pen_commit(bool close) {
    if (!m_pen.active)
        return;
    PenDraw pen = std::move(m_pen);
    m_pen = PenDraw();
    /* A last click on top of the one before adds nothing */
    while (pen.nodes.size() >= 2 &&
           pdist(pen.nodes.back().p, pen.nodes[pen.nodes.size() - 2].p) < 0.01f &&
           !pen.nodes.back().curve)
        pen.nodes.pop_back();
    if (pen.nodes.size() < 2 || pen.page >= m_doc.pages.size() || !check_active_layer()) {
        if (screen())
            screen()->redraw();
        return;
    }
    push_undo();
    Item it;
    Shape sh = m_default_shape;
    sh.kind = Shape::Kind::Path;
    sh.closed = close && pen.nodes.size() >= 3;
    it.content = sh;
    set_path_item_nodes(it, std::move(pen.nodes));
    const ItemId id = m_doc.add_item(pen.page, it);
    m_sel = {id};
    m_pen_edit = PenEdit{id};
    selection_changed();
    if (on_document_change)
        on_document_change();
    if (screen())
        screen()->redraw();
}

size_t ComposerView::pen_points() const {
    return m_pen.active ? m_pen.nodes.size() : 0;
}

void ComposerView::pen_finish(bool close) {
    pen_commit(close);
}

void ComposerView::pen_abandon() {
    pen_cancel();
}

const Item *ComposerView::selected_path() const {
    if (m_sel.size() != 1)
        return nullptr;
    const Item *it = m_doc.find_item(m_sel.front());
    return it && is_path(*it) && m_doc.item_editable(*it) ? it : nullptr;
}

void ComposerView::set_selected_path_closed(bool closed) {
    const Item *found = selected_path();
    if (!found || found->shape()->closed == closed)
        return;
    if (closed && found->shape()->nodes.size() < 3)
        return;
    push_undo();
    Item *it = m_doc.find_item(found->id);
    std::vector<PathNode> nodes = path_item_nodes(*it);
    it->shape()->closed = closed;
    set_path_item_nodes(*it, std::move(nodes));   // the box fits the new outline
    selection_changed();
    if (on_document_change)
        on_document_change();
    if (screen())
        screen()->redraw();
}

void ComposerView::pen_cancel() {
    m_pen = PenDraw();
    if (screen())
        screen()->redraw();
}

void ComposerView::draw_pen(NVGcontext *ctx, float px, size_t page) {
    const NVGcolor ink = nvgRGBA(40, 110, 255, 230);
    auto box = [&](Point p, float s, bool filled) {
        nvgBeginPath(ctx);
        nvgRect(ctx, p.x - s * 0.5f, p.y - s * 0.5f, s, s);
        nvgFillColor(ctx, filled ? ink : nvgRGB(255, 255, 255));
        nvgFill(ctx);
        nvgStrokeColor(ctx, ink);
        nvgStroke(ctx);
    };
    auto handle = [&](Point from, Point h, float r) {
        nvgBeginPath(ctx);
        nvgMoveTo(ctx, from.x, from.y);
        nvgLineTo(ctx, h.x, h.y);
        nvgStrokeColor(ctx, ink);
        nvgStroke(ctx);
        nvgBeginPath(ctx);
        nvgCircle(ctx, h.x, h.y, r);
        nvgFillColor(ctx, ink);
        nvgFill(ctx);
    };
    auto outline = [&](const Path &path) {
        nvgBeginPath(ctx);
        for (const PathCmd &c : path) {
            switch (c.kind) {
            case PathCmd::Move: nvgMoveTo(ctx, c.x, c.y); break;
            case PathCmd::Line: nvgLineTo(ctx, c.x, c.y); break;
            case PathCmd::Quad: nvgQuadTo(ctx, c.cx1, c.cy1, c.x, c.y); break;
            case PathCmd::Cubic: nvgBezierTo(ctx, c.cx1, c.cy1, c.cx2, c.cy2, c.x, c.y); break;
            case PathCmd::Close: nvgClosePath(ctx); break;
            }
        }
        nvgStrokeColor(ctx, ink);
        nvgStroke(ctx);
    };

    if (m_pen.active && m_pen.page == page && !m_pen.nodes.empty()) {
        nvgSave(ctx);
        nvgStrokeWidth(ctx, px);
        const std::vector<PathNode> &nodes = m_pen.nodes;
        outline(node_path(nodes, false));
        if (!m_pen.dragging) {
            /* The rubber band to where the next click would go */
            const PathNode &last = nodes.back();
            nvgBeginPath(ctx);
            nvgMoveTo(ctx, last.p.x, last.p.y);
            nvgBezierTo(ctx, last.out.x, last.out.y, m_pen.hover.x, m_pen.hover.y,
                        m_pen.hover.x, m_pen.hover.y);
            nvgStrokeColor(ctx, nvgRGBA(40, 110, 255, 120));
            nvgStroke(ctx);
        }
        const float hs = kHandlePx * px;
        const bool closing = nodes.size() >= 2 && !m_pen.dragging &&
                             pdist(m_pen.hover, nodes.front().p) <= hs;
        for (size_t i = 0; i < nodes.size(); ++i)
            box(nodes[i].p, i == 0 && closing ? hs * 1.6f : hs, i + 1 == nodes.size());
        const PathNode &last = nodes.back();
        if (last.curve) {
            handle(last.p, last.in, hs * 0.4f);
            handle(last.p, last.out, hs * 0.4f);
        }
        nvgRestore(ctx);
    }

    if (m_tool != Tool::Pen || m_sel.size() != 1)
        return;
    size_t on = 0;
    const Item *it = m_doc.find_item(m_sel.front(), &on);
    if (!it || on != page || !is_path(*it))
        return;
    nvgSave(ctx);
    apply_transform(ctx, it->xf);
    const float lpx = px / item_scale(it->xf);
    nvgStrokeWidth(ctx, lpx);
    outline(shape_path(*it));
    const std::vector<PathNode> nodes = path_item_nodes(*it);
    const float hs = kHandlePx * lpx;
    for (size_t i = 0; i < nodes.size(); ++i)
        if (nodes[i].curve) {
            handle(nodes[i].p, nodes[i].in, hs * 0.4f);
            handle(nodes[i].p, nodes[i].out, hs * 0.4f);
        }
    for (size_t i = 0; i < nodes.size(); ++i) {
        const bool chosen = m_pen_edit.item == it->id && (int) i == m_pen_edit.node;
        if (nodes[i].curve) {            // curve points round, corners square
            nvgBeginPath(ctx);
            nvgCircle(ctx, nodes[i].p.x, nodes[i].p.y, hs * 0.55f);
            nvgFillColor(ctx, chosen ? ink : nvgRGB(255, 255, 255));
            nvgFill(ctx);
            nvgStrokeColor(ctx, ink);
            nvgStroke(ctx);
        } else {
            box(nodes[i].p, hs, chosen);
        }
    }
    nvgRestore(ctx);
}

/* ---- Control palette ----------------------------------------------------- */

bool ComposerView::geometry(Geometry &g) const {
    if (m_sel.size() != 1)
        return false;
    const Item *it = m_doc.find_item(m_sel.front());
    if (!it)
        return false;
    const Point o = it->xf.apply({0, 0});
    g.x = o.x;
    g.y = o.y;
    g.w = it->w;
    g.h = it->h;
    float a = -it->xf.rotation() * 180.f / kPi;
    if (std::fabs(a) < 1e-4f)
        a = 0.f;                         // no "-0"
    g.angle = a;
    return true;
}

void ComposerView::set_geometry(const Geometry &g) {
    if (m_sel.size() != 1)
        return;
    Item *it = m_doc.find_item(m_sel.front());
    if (!it)
        return;
    push_undo();
    const float ow = it->w, oh = it->h;
    const float target = -g.angle * kPi / 180.f;
    const float delta = target - it->xf.rotation();
    if (std::fabs(delta) > 1e-6f)
        it->xf = Transform::rotate_about(it->xf, it->xf.apply({it->w * 0.5f, it->h * 0.5f}), delta);
    if (is_line(*it)) {
        it->w = g.w;
        it->h = g.h;
    } else {
        it->w = std::max(g.w, 1.f);
        it->h = std::max(g.h, 1.f);
    }
    if (const PlacedImage *im = it->image())
        it->content = scale_placement(*im, ow, oh, it->w, it->h);
    if (const PlacedVector *pv = it->vector())
        it->content = scale_placement(*pv, ow, oh, it->w, it->h);
    const Point o = it->xf.apply({0, 0});
    it->xf = Transform::translate(g.x - o.x, g.y - o.y) * it->xf;
    if (it->is_text())
        recompose();
    selection_changed();
    if (screen())
        screen()->redraw();
}

Shape ComposerView::shape_style() const {
    for (ItemId id : m_sel)
        if (const Item *it = m_doc.find_item(id)) {
            if (const Shape *sh = it->shape())
                return *sh;
            if (const PlacedImage *im = it->image()) {
                Shape look = m_default_shape;
                look.fill = {kNoPaint, im->opacity};
                look.stroke = im->stroke;
                return look;
            }
            if (const PlacedVector *pv = it->vector()) {
                Shape look = m_default_shape;
                look.fill = {kNoPaint, pv->opacity};
                look.stroke = pv->stroke;
                return look;
            }
        }
    return m_default_shape;
}

bool ComposerView::shapes_selected() const {
    for (ItemId id : m_sel)
        if (const Item *it = m_doc.find_item(id))
            if (it->shape())
                return true;
    return false;
}

bool ComposerView::pictures_selected() const {
    for (ItemId id : m_sel)
        if (const Item *it = m_doc.find_item(id))
            if (it->image() || it->vector())
                return true;
    return false;
}

void ComposerView::apply_shape_style(const std::function<void(Shape &)> &fn) {
    apply_item_style(fn, nullptr);
}

bool ComposerView::text_frame_options(TextFrame &out) const {
    for (ItemId id : m_sel)
        if (const Item *it = m_doc.find_item(id))
            if (const TextFrame *tf = it->text_frame()) {
                out = *tf;
                return true;
            }
    return false;
}

void ComposerView::apply_text_frame_options(const std::function<void(TextFrame &)> &fn) {
    bool any = false;
    for (ItemId id : m_sel)
        if (const Item *it = m_doc.find_item(id))
            if (it->text_frame())
                any = true;
    if (!any)
        return;
    push_undo();
    for (ItemId id : m_sel)
        if (Item *it = m_doc.find_item(id))
            if (TextFrame *tf = it->text_frame())
                fn(*tf);
    recompose();
    selection_changed();
    if (screen())
        screen()->redraw();
}

void ComposerView::apply_item_style(const std::function<void(Shape &)> &shape,
                                    const std::function<void(PlacedImage &)> &image) {
    const bool pictures = image && pictures_selected();
    if (shapes_selected() || pictures) {
        push_undo();
        for (ItemId id : m_sel)
            if (Item *it = m_doc.find_item(id)) {
                if (Shape *sh = it->shape())
                    shape(*sh);
                else if (PlacedImage *im = it->image(); im && image)
                    image(*im);
                else if (PlacedVector *pv = it->vector(); pv && image) {
                    /* The palette sets opacity and the frame border, which a
                     * placed SVG shares with a picture, so the callback stays
                     * a picture one. */
                    PlacedImage tmp;
                    tmp.opacity = pv->opacity;
                    tmp.stroke = pv->stroke;
                    image(tmp);
                    pv->opacity = tmp.opacity;
                    pv->stroke = tmp.stroke;
                }
            }
    } else if (!pictures_selected()) {
        shape(m_default_shape);          // nothing selected: set the defaults
    }
    selection_changed();
    if (screen())
        screen()->redraw();
}

bool ComposerView::type_style(TypeStyle &o) const {
    std::vector<CharStyle> styles;
    bool saw_frame = false;
    if (const Story *s = edit_story()) {
        if (has_selection())
            visit_styles(*s, m_anchor, m_caret, [&](const CharStyle &cs) { styles.push_back(cs); });
        else
            styles.push_back(m_typing_on ? m_typing : style_at(*s, m_caret));
    } else {
        for (ItemId id : m_sel) {
            size_t ti = 0;
            const StoryEntry *se = m_doc.story_of(id, &ti);
            const Item *it = m_doc.find_item(id);
            if (!se || !it || !it->is_text())
                continue;
            saw_frame = true;
            size_t si = m_doc.story_index(se->id);
            if (si >= m_comp.size())
                continue;
            for (const ComposedLine &l : m_comp[si].lines)
                if (l.frame == ti)
                    visit_styles(se->story, {l.para, l.byte_start}, {l.para, l.byte_end},
                                 [&](const CharStyle &cs) { styles.push_back(cs); });
        }
    }
    if (styles.empty()) {
        if (saw_frame)
            return false;
        styles.push_back(m_default_type);
    }
    const CharStyle &a = styles.front();
    o.family = a.family;
    o.face = a.face;
    o.bold = a.bold;
    o.italic = a.italic;
    o.caps = a.caps;
    o.underline = a.underline;
    o.strike = a.strike;
    o.kerning = a.kerning;
    o.ligatures = a.ligatures;
    o.no_break = a.no_break;
    o.size = a.size;
    o.leading = a.leading;
    o.baseline = a.baseline_shift;
    o.tracking = a.tracking;
    o.hscale = a.hscale;
    o.mix_family = o.mix_style = o.mix_size = o.mix_leading = o.mix_baseline = false;
    o.mix_caps = o.mix_deco = o.mix_track = o.mix_hscale = false;
    o.mix_kerning = o.mix_ligatures = o.mix_no_break = false;
    for (size_t i = 1; i < styles.size(); ++i) {
        const CharStyle &b = styles[i];
        o.mix_family |= b.family != a.family;
        o.mix_style |= b.face != a.face || b.bold != a.bold || b.italic != a.italic;
        o.mix_size |= b.size != a.size;
        o.mix_leading |= b.leading != a.leading;
        o.mix_baseline |= b.baseline_shift != a.baseline_shift;
        o.mix_caps |= b.caps != a.caps;
        o.mix_deco |= b.underline != a.underline || b.strike != a.strike;
        o.mix_track |= b.tracking != a.tracking;
        o.mix_hscale |= b.hscale != a.hscale;
        o.mix_kerning |= b.kerning != a.kerning;
        o.mix_ligatures |= b.ligatures != a.ligatures;
        o.mix_no_break |= b.no_break != a.no_break;
        o.mix_color |= b.swatch != a.swatch || !(b.color == a.color);
        o.mix_tint |= b.tint != a.tint;
        o.mix_char_style |= b.char_style != a.char_style;
    }
    o.swatch = a.swatch;
    o.tint = a.tint;
    o.rgb = a.color;
    o.char_style = a.char_style;
    o.char_overridden = false;
    if (!o.mix_char_style && !a.char_style.empty())
        if (const CharStyleDef *d = m_doc.find_char_style(a.char_style))
            for (const CharStyle &cs : styles)
                o.char_overridden |= char_style_overridden(cs, *d);
    return true;
}

bool ComposerView::selection_char_style(CharStyle &cs, CharStyle &base) const {
    const Paragraph *para = nullptr;
    if (const Story *s = edit_story()) {
        const TextPos a = m_anchor < m_caret ? m_anchor : m_caret;
        if (a.para >= s->paragraphs.size())
            return false;
        para = &s->paragraphs[a.para];
        if (has_selection()) {
            /* The first selected character: the run holding byte a. */
            uint32_t at = 0;
            cs = para->runs.empty() ? CharStyle() : para->runs.back().style;
            for (const Run &r : para->runs) {
                if (a.byte < at + (uint32_t) r.text.size()) {
                    cs = r.style;
                    break;
                }
                at += (uint32_t) r.text.size();
            }
        } else {
            cs = m_typing_on ? m_typing : style_at(*s, m_caret);
        }
    } else {
        for (ItemId id : m_sel) {
            size_t ti = 0;
            const StoryEntry *se = m_doc.story_of(id, &ti);
            const size_t si = se ? m_doc.story_index(se->id) : SIZE_MAX;
            if (si >= m_comp.size())
                continue;
            for (const ComposedLine &l : m_comp[si].lines)
                if (l.frame == ti && l.para < se->story.paragraphs.size()) {
                    para = &se->story.paragraphs[l.para];
                    cs = style_at(se->story, {l.para, l.byte_start + 1});
                    break;
                }
            if (para)
                break;
        }
        if (!para)
            return false;
    }
    const Run *b = base_run(*para);
    base = b ? b->style : cs;
    return true;
}

void ComposerView::apply_char_style(const std::string &name) {
    if (name.empty()) {
        apply_type([](CharStyle &cs) { cs.char_style.clear(); });
        return;
    }
    const CharStyleDef *def = m_doc.find_char_style(name);
    if (!def)
        return;
    const CharStyleDef d = *def;
    apply_type([d](CharStyle &cs) { pagemade::apply_char_style(cs, d); });
}

void ComposerView::define_char_style(const std::string &name) {
    CharStyle cs, base;
    if (name.empty() || !selection_char_style(cs, base))
        return;
    if (editing())
        will_edit(false);
    else
        push_undo();
    /* From the formatting without the old style's name in the way. */
    cs.char_style.clear();
    base.char_style.clear();
    const CharStyleDef d = char_style_from(name, cs, base);
    if (CharStyleDef *old = m_doc.find_char_style(name)) {
        const CharStyleDef before = *old;
        *old = d;
        for (StoryEntry &se : m_doc.stories)
            for (Paragraph &p : se.story.paragraphs)
                for (Run &r : p.runs)
                    if (r.style.char_style == name && !char_style_overridden(r.style, before))
                        pagemade::apply_char_style(r.style, d);
    } else {
        m_doc.char_styles.push_back(d);
    }
    apply_type([d](CharStyle &c) { pagemade::apply_char_style(c, d); }, false);
    recompose();
    selection_changed();
    if (screen())
        screen()->redraw();
}

void ComposerView::delete_char_style(const std::string &name) {
    auto it = std::find_if(m_doc.char_styles.begin(), m_doc.char_styles.end(),
                           [&](const CharStyleDef &s) { return s.name == name; });
    if (it == m_doc.char_styles.end())
        return;
    if (editing())
        will_edit(false);
    else
        push_undo();
    m_doc.char_styles.erase(it);
    for (StoryEntry &se : m_doc.stories)
        for (Paragraph &p : se.story.paragraphs) {
            for (Run &r : p.runs)
                if (r.style.char_style == name)
                    r.style.char_style.clear();
            normalize(p);
        }
    if (m_typing.char_style == name)
        m_typing.char_style.clear();
    recompose();
    selection_changed();
    if (screen())
        screen()->redraw();
}

void ComposerView::collect_align_hits(std::vector<AlignHit> &out) const {
    out.clear();
    auto add_line = [&](size_t si, const ComposedLine &l) {
        out.push_back({si, {l.para, l.byte_start}, {l.para, l.byte_end}});
    };
    /* Snap a story range out to the composed lines it touches, so a
     * selection in the middle of a line still aligns that whole line. */
    auto add_expanded = [&](size_t si, const Story &story, const Composition &comp,
                            TextPos a, TextPos b) {
        if (b < a)
            std::swap(a, b);
        if (a == b) {
            Caret at = caret_at(comp, story, a);
            if (at.valid() && at.line < comp.lines.size())
                add_line(si, comp.lines[at.line]);
            else if (a.para < story.paragraphs.size()) {
                const uint32_t n = para_length(story.paragraphs[a.para]);
                out.push_back({si, {a.para, 0}, {a.para, n}});
            }
            return;
        }
        for (size_t pi = a.para; pi <= b.para && pi < story.paragraphs.size(); ++pi) {
            const uint32_t len = para_length(story.paragraphs[pi]);
            uint32_t from = pi == a.para ? a.byte : 0;
            uint32_t to = pi == b.para ? std::min(b.byte, len) : len;
            for (const ComposedLine &l : comp.lines) {
                if (l.para != pi)
                    continue;
                const bool inside = l.byte_end > from && l.byte_start < to;
                const bool empty_inside = l.byte_start == l.byte_end &&
                                          from <= l.byte_start && l.byte_start <= to;
                if (!inside && !empty_inside)
                    continue;
                from = std::min(from, l.byte_start);
                to = std::max(to, l.byte_end);
            }
            if (len == 0 || from < to)
                out.push_back({si, {pi, from}, {pi, to}});
        }
    };

    if (const Story *s = edit_story()) {
        const size_t si = m_doc.story_index(m_edit_story);
        const Composition *c = edit_comp();
        if (!c || si == SIZE_MAX)
            return;
        add_expanded(si, *s, *c, m_anchor, m_caret);
        return;
    }
    for (ItemId id : m_sel) {
        size_t ti = 0;
        const StoryEntry *se = m_doc.story_of(id, &ti);
        const Item *it = m_doc.find_item(id);
        if (!se || !it || !it->is_text())
            continue;
        const size_t si = m_doc.story_index(se->id);
        if (si >= m_comp.size())
            continue;
        for (const ComposedLine &l : m_comp[si].lines)
            if (l.frame == ti)
                add_line(si, l);
    }
}

bool ComposerView::text_align(Align &align, bool &mixed) const {
    std::vector<AlignHit> hits;
    collect_align_hits(hits);
    mixed = false;
    bool any = false;
    for (const AlignHit &h : hits) {
        if (h.story >= m_doc.stories.size())
            continue;
        const Story &s = m_doc.stories[h.story].story;
        if (h.a.para >= s.paragraphs.size())
            continue;
        const Align al = s.paragraphs[h.a.para].style.align;
        if (!any)
            align = al;
        else if (al != align)
            mixed = true;
        any = true;
    }
    return any;
}

void ComposerView::apply_align(Align align) {
    Align current = Align::Left;
    bool mixed = false;
    if (!text_align(current, mixed) || (!mixed && current == align))
        return;
    std::vector<AlignHit> hits;
    collect_align_hits(hits);
    std::vector<std::vector<std::pair<TextPos, TextPos>>> by(m_doc.stories.size());
    for (const AlignHit &h : hits)
        if (h.story < by.size())
            by[h.story].push_back({h.a, h.b});
    if (editing())
        will_edit(false);
    else
        push_undo();
    for (size_t i = 0; i < by.size(); ++i) {
        if (by[i].empty())
            continue;
        TextPos *caret = nullptr, *anchor = nullptr;
        if (editing() && m_doc.stories[i].id == m_edit_story) {
            caret = &m_caret;
            anchor = &m_anchor;
        }
        set_align_ranges(m_doc.stories[i].story, by[i], align, caret, anchor);
    }
    recompose();
    selection_changed();
    if (screen())
        screen()->redraw();
}

std::vector<std::pair<size_t, size_t>> ComposerView::selected_para_indices() const {
    std::vector<AlignHit> hits;
    collect_align_hits(hits);
    std::vector<std::pair<size_t, size_t>> out;
    for (const AlignHit &h : hits) {
        if (h.story >= m_doc.stories.size())
            continue;
        const Story &s = m_doc.stories[h.story].story;
        const size_t last = std::max(h.a.para, h.b.para);
        for (size_t pi = std::min(h.a.para, h.b.para); pi <= last && pi < s.paragraphs.size(); ++pi)
            if (std::find(out.begin(), out.end(), std::make_pair(h.story, pi)) == out.end())
                out.push_back({h.story, pi});
    }
    return out;
}

std::vector<const Paragraph *> ComposerView::selected_paragraphs() const {
    std::vector<const Paragraph *> out;
    for (auto [si, pi] : selected_para_indices())
        out.push_back(&m_doc.stories[si].story.paragraphs[pi]);
    return out;
}

void ComposerView::apply_style(const std::string &name) {
    const StyleDef *def = m_doc.find_style(name);
    const auto paras = selected_para_indices();
    if (!def || paras.empty())
        return;
    const StyleDef d = *def;
    if (editing())
        will_edit(false);
    else
        push_undo();
    for (auto [si, pi] : paras)
        pagemade::apply_style(m_doc.stories[si].story.paragraphs[pi], d, m_doc.char_styles);
    if (editing())
        m_typing_on = false;         // type at the caret follows the new style
    recompose();
    selection_changed();
    if (screen())
        screen()->redraw();
}

void ComposerView::define_style(const std::string &name) {
    const auto paras = selected_para_indices();
    if (name.empty() || paras.empty())
        return;
    if (editing())
        will_edit(false);
    else
        push_undo();
    const auto [fs, fp] = paras.front();
    const StyleDef d = style_from(name, m_doc.stories[fs].story.paragraphs[fp]);
    if (StyleDef *old = m_doc.find_style(name)) {
        const StyleDef before = *old;
        *old = d;
        for (StoryEntry &se : m_doc.stories)
            for (Paragraph &p : se.story.paragraphs)
                if (p.style.name == name && !style_overridden(p, before))
                    pagemade::apply_style(p, d, m_doc.char_styles);
    } else {
        m_doc.styles.push_back(d);
    }
    for (auto [si, pi] : paras)
        m_doc.stories[si].story.paragraphs[pi].style.name = name;
    recompose();
    selection_changed();
    if (screen())
        screen()->redraw();
}

/* ---- Colors palette ------------------------------------------------------ */

GradientId ComposerView::add_doc_gradient(const std::string &name, const Gradient &g) {
    push_undo();
    const GradientId id = m_doc.add_gradient(name, g);
    const Gradient named = m_doc.find_gradient(id)->gradient;
    bool any = false;
    for (ItemId sid : m_sel)
        if (Item *it = m_doc.find_item(sid))
            if (Shape *sh = it->shape(); sh && m_doc.item_editable(*it)) {
                sh->gradient = named;
                any = true;
            }
    if (!any && !pictures_selected())
        m_default_shape.gradient = named;   // nothing selected: new shapes take it
    selection_changed();
    if (on_document_change)
        on_document_change();
    if (screen())
        screen()->redraw();
    return id;
}

void ComposerView::update_doc_gradient(GradientId id, const std::string &name, const Gradient &g) {
    if (!m_doc.find_gradient(id))
        return;
    push_undo();
    m_doc.set_gradient(id, name, g);
    if (m_default_shape.gradient.id == id)
        m_default_shape.gradient = m_doc.find_gradient(id)->gradient;
    selection_changed();
    if (on_document_change)
        on_document_change();
    if (screen())
        screen()->redraw();
}

void ComposerView::remove_doc_gradient(GradientId id) {
    if (!m_doc.find_gradient(id))
        return;
    push_undo();
    m_doc.remove_gradient(id);
    if (m_default_shape.gradient.id == id)
        m_default_shape.gradient.id = 0;
    selection_changed();
    if (on_document_change)
        on_document_change();
    if (screen())
        screen()->redraw();
}

SwatchId ComposerView::add_doc_swatch(const std::string &name, pagemade::Color rgb,
                                     pagemade::Cmyk cmyk) {
    if (editing())
        will_edit(false);
    else
        push_undo();
    Swatch s;
    s.id = kRegistration;
    for (const Swatch &have : m_doc.swatches)
        s.id = std::max(s.id, have.id);
    s.id += 1;
    s.name = name;
    s.rgb = rgb;
    s.cmyk = cmyk;
    m_doc.swatches.push_back(s);
    recompose();
    selection_changed();
    if (screen())
        screen()->redraw();
    return s.id;
}

bool ComposerView::update_doc_swatch(SwatchId id, const std::string &name, pagemade::Color rgb,
                                     pagemade::Cmyk cmyk) {
    if (id == kNoPaint || id == kPaper || id == kBlack || id == kRegistration || name.empty())
        return false;
    Swatch *found = nullptr;
    for (Swatch &s : m_doc.swatches)
        if (s.id == id)
            found = &s;
    if (!found)
        return false;
    for (const Swatch &s : m_doc.swatches)
        if (s.name == name && s.id != id)
            return false;   // another swatch already answers to it
    if (editing())
        will_edit(false);
    else
        push_undo();
    found->name = name;
    found->rgb = rgb;
    found->cmyk = cmyk;
    recompose();
    selection_changed();
    if (screen())
        screen()->redraw();
    return true;
}

bool ComposerView::remove_doc_swatch(SwatchId id) {
    if (id == kNoPaint || id == kPaper || id == kBlack || id == kRegistration)
        return false;
    auto it = m_doc.swatches.begin();
    while (it != m_doc.swatches.end() && it->id != id)
        ++it;
    if (it == m_doc.swatches.end())
        return false;
    if (editing())
        will_edit(false);
    else
        push_undo();
    m_doc.swatches.erase(it);
    /* Its users go black rather than transparent. */
    auto blacken = [id](Paint &p) {
        if (p.swatch == id)
            p.swatch = kBlack;
    };
    auto blacken_type = [id](CharStyle &cs) {
        if (cs.swatch == id)
            cs.swatch = kBlack;
    };
    for (StoryEntry &se : m_doc.stories)
        for (Paragraph &p : se.story.paragraphs)
            for (Run &r : p.runs)
                blacken_type(r.style);
    for (StyleDef &d : m_doc.styles)
        blacken_type(d.type);
    for (CharStyleDef &d : m_doc.char_styles)
        blacken_type(d.type);
    for (Page &page : m_doc.pages)
        for (Item &item : page.items) {
            if (Shape *sh = item.shape()) {
                blacken(sh->fill);
                blacken(sh->stroke.paint);
                for (GradientPoint &gp : sh->gradient.points)
                    blacken(gp.paint);
            } else if (PlacedImage *im = item.image()) {
                blacken(im->stroke.paint);
            } else if (PlacedVector *pv = item.vector()) {
                blacken(pv->stroke.paint);
            }
        }
    for (GradientSwatch &g : m_doc.gradients)
        for (GradientPoint &gp : g.gradient.points)
            blacken(gp.paint);
    blacken(m_default_shape.fill);
    for (GradientPoint &gp : m_default_shape.gradient.points)
        blacken(gp.paint);
    blacken(m_default_shape.stroke.paint);
    if (m_default_type.swatch == id)
        m_default_type.swatch = kBlack;
    if (m_typing.swatch == id)
        m_typing.swatch = kBlack;
    recompose();
    selection_changed();
    if (screen())
        screen()->redraw();
    return true;
}

void ComposerView::delete_style(const std::string &name) {
    auto it = std::find_if(m_doc.styles.begin(), m_doc.styles.end(),
                           [&](const StyleDef &s) { return s.name == name; });
    if (it == m_doc.styles.end())
        return;
    if (editing())
        will_edit(false);
    else
        push_undo();
    m_doc.styles.erase(it);
    for (StoryEntry &se : m_doc.stories)
        for (Paragraph &p : se.story.paragraphs)
            if (p.style.name == name)
                p.style.name.clear();
    selection_changed();
    if (screen())
        screen()->redraw();
}

/* ---- The Styles panel ---------------------------------------------------- */

namespace {

bool style_named(const std::vector<StyleDef> &v, const std::string &name) {
    return std::any_of(v.begin(), v.end(), [&](const StyleDef &d) { return d.name == name; });
}

} // namespace

bool ComposerView::update_style(const std::string &old_name, const StyleDef &def_in) {
    StyleDef *old = m_doc.find_style(old_name);
    if (!old || def_in.name.empty())
        return false;
    if (def_in.name != old_name && (m_doc.find_style(def_in.name) || old_name == "Normal"))
        return false;                    // taken, or renaming Normal
    StyleDef def = def_in;
    def.para.name = def.name;
    if (def.next == old_name || def.next == def.name)
        def.next.clear();                // itself: the same style
    else if (!def.next.empty() && !style_named(m_doc.styles, def.next))
        def.next.clear();
    if (def.name == old->name && same_style(def, *old))
        return false;
    if (editing())
        will_edit(false);
    else
        push_undo();
    const StyleDef before = *old;
    *old = def;
    for (StoryEntry &se : m_doc.stories)
        for (Paragraph &p : se.story.paragraphs) {
            if (p.style.name != old_name)
                continue;
            if (!style_overridden(p, before))
                pagemade::apply_style(p, def, m_doc.char_styles);
            else
                p.style.name = def.name;     // keeps its overrides, under the new name
        }
    if (def.name != old_name)
        for (StyleDef &d : m_doc.styles)
            if (d.next == old_name)
                d.next = def.name;
    if (editing())
        m_typing_on = false;
    recompose();
    selection_changed();
    if (screen())
        screen()->redraw();
    return true;
}

bool ComposerView::add_style(const StyleDef &def_in) {
    if (def_in.name.empty() || m_doc.find_style(def_in.name))
        return false;
    StyleDef def = def_in;
    def.para.name = def.name;
    if (!def.next.empty() && !m_doc.find_style(def.next))
        def.next.clear();
    if (editing())
        will_edit(false);
    else
        push_undo();
    m_doc.styles.push_back(def);
    selection_changed();
    if (screen())
        screen()->redraw();
    return true;
}

bool ComposerView::merge_style(const std::string &from, const std::string &into) {
    if (from == "Normal" || from == into || !m_doc.find_style(from))
        return false;
    if (into.empty()) {
        delete_style(from);
        for (StyleDef &d : m_doc.styles)
            if (d.next == from)
                d.next.clear();
        return true;
    }
    const StyleDef *target = m_doc.find_style(into);
    if (!target)
        return false;
    const StyleDef t = *target;
    if (editing())
        will_edit(false);
    else
        push_undo();
    for (StoryEntry &se : m_doc.stories)
        for (Paragraph &p : se.story.paragraphs)
            if (p.style.name == from)
                pagemade::apply_style(p, t, m_doc.char_styles);
    for (StyleDef &d : m_doc.styles)
        if (d.next == from)
            d.next = into == d.name ? std::string() : into;
    m_doc.styles.erase(std::remove_if(m_doc.styles.begin(), m_doc.styles.end(),
                                      [&](const StyleDef &d) { return d.name == from; }),
                       m_doc.styles.end());
    if (editing())
        m_typing_on = false;
    recompose();
    selection_changed();
    if (screen())
        screen()->redraw();
    return true;
}

bool ComposerView::update_char_style(const std::string &old_name, const CharStyleDef &def_in) {
    CharStyleDef *old = m_doc.find_char_style(old_name);
    if (!old || def_in.name.empty())
        return false;
    if (def_in.name != old_name && m_doc.find_char_style(def_in.name))
        return false;
    CharStyleDef def = def_in;
    def.type.char_style = def.name;
    if (def.name == old->name && same_char_style(def, *old))
        return false;
    if (editing())
        will_edit(false);
    else
        push_undo();
    const CharStyleDef before = *old;
    *old = def;
    for (StoryEntry &se : m_doc.stories)
        for (Paragraph &p : se.story.paragraphs) {
            for (Run &r : p.runs) {
                if (r.style.char_style != old_name)
                    continue;
                if (!char_style_overridden(r.style, before))
                    pagemade::apply_char_style(r.style, def);
                else
                    r.style.char_style = def.name;
            }
            normalize(p);
        }
    if (m_typing.char_style == old_name)
        m_typing.char_style = def.name;
    recompose();
    selection_changed();
    if (screen())
        screen()->redraw();
    return true;
}

bool ComposerView::add_char_style(const CharStyleDef &def_in) {
    if (def_in.name.empty() || m_doc.find_char_style(def_in.name))
        return false;
    CharStyleDef def = def_in;
    def.type.char_style = def.name;
    if (editing())
        will_edit(false);
    else
        push_undo();
    m_doc.char_styles.push_back(def);
    selection_changed();
    if (screen())
        screen()->redraw();
    return true;
}

bool ComposerView::merge_char_style(const std::string &from, const std::string &into) {
    if (from == into || !m_doc.find_char_style(from))
        return false;
    if (into.empty()) {
        delete_char_style(from);
        return true;
    }
    const CharStyleDef *target = m_doc.find_char_style(into);
    if (!target)
        return false;
    const CharStyleDef t = *target;
    if (editing())
        will_edit(false);
    else
        push_undo();
    for (StoryEntry &se : m_doc.stories)
        for (Paragraph &p : se.story.paragraphs) {
            for (Run &r : p.runs)
                if (r.style.char_style == from)
                    pagemade::apply_char_style(r.style, t);
            normalize(p);
        }
    if (m_typing.char_style == from)
        pagemade::apply_char_style(m_typing, t);
    m_doc.char_styles.erase(std::remove_if(m_doc.char_styles.begin(), m_doc.char_styles.end(),
                                           [&](const CharStyleDef &d) { return d.name == from; }),
                            m_doc.char_styles.end());
    recompose();
    selection_changed();
    if (screen())
        screen()->redraw();
    return true;
}

void ComposerView::apply_para(const std::function<void(ParaStyle &)> &fn) {
    if (!continues_run())
        m_run_paras = selected_para_indices();
    if (m_run_paras.empty())
        return;
    if (editing())
        will_edit(false);
    else
        push_undo();
    for (auto [si, pi] : m_run_paras)
        if (si < m_doc.stories.size() && pi < m_doc.stories[si].story.paragraphs.size())
            fn(m_doc.stories[si].story.paragraphs[pi].style);
    recompose();
    selection_changed();
    if (screen())
        screen()->redraw();
}

void ComposerView::apply_type(const std::function<void(CharStyle &)> &fn, bool undo) {
    if (Story *s = edit_story()) {
        if (has_selection()) {
            if (undo)
                will_edit(false);
            restyle(*s, m_anchor, m_caret, fn);
            recompose();
            selection_changed();
            if (screen())
                screen()->redraw();
            return;
        }
        if (!m_typing_on) {
            m_typing = style_at(*s, m_caret);
            m_typing_on = true;
        }
        fn(m_typing);
        selection_changed();
        return;
    }
    bool saw_frame = false;
    const bool run = continues_run();
    if (!run)
        m_run_type.clear();
    for (ItemId id : m_sel) {
        size_t ti = 0;
        StoryEntry *se = m_doc.story_of(id, &ti);
        const Item *it = m_doc.find_item(id);
        if (!se || !it || !it->is_text())
            continue;
        saw_frame = true;
        size_t si = m_doc.story_index(se->id);
        if (run || si >= m_comp.size())
            continue;
        for (const ComposedLine &l : m_comp[si].lines)
            if (l.frame == ti)
                m_run_type.push_back({si, {l.para, l.byte_start}, {l.para, l.byte_end}});
    }
    if (m_run_type.empty()) {
        if (saw_frame)
            return;
        fn(m_default_type);
        selection_changed();
        return;
    }
    if (undo)
        push_undo();
    for (const TypeRange &r : m_run_type)
        if (r.story < m_doc.stories.size())
            restyle(m_doc.stories[r.story].story, r.a, r.b, fn);
    recompose();
    selection_changed();
    if (screen())
        screen()->redraw();
}

/* ---- Threading --------------------------------------------------------- */

Frame ComposerView::measure_child_frame(const StoryEntry &s, size_t after, const Point &pt) const {
    const Item *parent = m_doc.find_item(s.thread[after]);
    const float w = parent ? parent->w : 200.f;
    /* Compose once with a very tall block after `after` and measure what
     * lands in it (every block starts at y = 0 in its own space). */
    std::vector<Frame> probe = m_doc.thread_frames(s);
    probe.insert(probe.begin() + (long) after + 1, Frame{0, 0, w, 1e6f});
    Composition c = compose(s.story, probe, *m_fonts, m_hyphenator);
    float h = kMinBlock;
    for (const ComposedLine &l : c.lines)
        if (l.frame == after + 1)
            h = std::max(h, l.top + l.leading);
    const PageSetup &ps = m_doc.setup;
    h = std::min(h, ps.height - ps.margin_top - ps.margin_bottom);
    return {pt.x - w * 0.5f, pt.y + 8.f, w, h};
}

void ComposerView::begin_placement(const Point &pt) {
    if (m_sel.size() != 1)
        return;
    size_t ti = 0;
    const StoryEntry *se = m_doc.story_of(m_sel.front(), &ti);
    if (!se)
        return;
    m_placement_saved = m_doc;           // becomes the undo step on commit
    m_placement_version = m_version;
    m_placement_parent = m_sel.front();
    const StoryId story = se->id;
    const Frame f = measure_child_frame(*se, ti, pt);
    size_t page = m_page;
    m_doc.find_item(m_placement_parent, &page);
    m_sel = {m_doc.add_text_frame(page, story, f.w, f.h, Transform::translate(f.x, f.y), ti + 1)};
    m_placing = true;
    recompose();
    selection_changed();
    if (screen())
        screen()->redraw();
}

void ComposerView::end_placement(bool commit) {
    if (!m_placing)
        return;
    m_placing = false;
    if (commit) {
        push_snapshot(std::move(m_placement_saved), m_placement_version);
    } else {
        m_doc = m_placement_saved;       // the text goes back where it was
        m_sel = {m_placement_parent};
    }
    recompose();
    selection_changed();
    if (screen())
        screen()->redraw();
}

/* ---- Pointer tool -------------------------------------------------------- */

void ComposerView::delete_selection_items() {
    if (m_sel.empty())
        return;
    /* A threaded block's text flows on into the rest of its thread; the
     * story goes only with its last block. */
    push_undo();
    for (ItemId id : m_sel)
        m_doc.remove_item(id);
    m_doc.tidy_groups();                 // a group left with one item ends
    m_sel.clear();
    recompose();
    selection_changed();
    if (screen())
        screen()->redraw();
}

/* ---- Layers ---------------------------------------------------------- */

void ComposerView::drop_uneditable() {
    m_sel.erase(std::remove_if(m_sel.begin(), m_sel.end(), [&](ItemId id) {
                    const Item *it = m_doc.find_item(id);
                    return !it || !m_doc.item_editable(*it);
                }),
                m_sel.end());
    if (const StoryEntry *se = m_edit_story ? m_doc.find_story(m_edit_story) : nullptr) {
        bool any = false;
        for (ItemId f : se->thread)
            if (const Item *it = m_doc.find_item(f))
                any = any || m_doc.item_editable(*it);
        if (!any)
            m_edit_story = 0;
    }
}

void ComposerView::set_active_layer(LayerId id) {
    if (!m_doc.find_layer(id) || m_doc.active_layer == id)
        return;
    m_doc.active_layer = id;
    if (on_document_change)
        on_document_change();
}

bool ComposerView::add_layer(const std::string &name) {
    if (m_doc.layers.size() >= kMaxLayers)
        return false;
    push_undo();
    m_doc.add_layer(name);
    if (on_document_change)
        on_document_change();
    return true;
}

void ComposerView::remove_layer(LayerId id) {
    if (!m_doc.find_layer(id) || m_doc.layers.size() <= 1)
        return;
    push_undo();
    m_doc.remove_layer(id);
    drop_uneditable();
    selection_changed();
    if (on_document_change)
        on_document_change();
    if (screen())
        screen()->redraw();
}

void ComposerView::move_layer(LayerId id, int dir) {
    const size_t i = m_doc.layer_index(id);
    if (i == SIZE_MAX || (dir < 0 && i == 0) || (dir > 0 && i + 1 >= m_doc.layers.size()))
        return;
    push_undo();
    m_doc.move_layer(id, dir);
    if (on_document_change)
        on_document_change();
    if (screen())
        screen()->redraw();
}

void ComposerView::rename_layer(LayerId id, const std::string &name) {
    Layer *l = m_doc.find_layer(id);
    if (!l || name.empty() || l->name == name)
        return;
    push_undo();
    m_doc.find_layer(id)->name = name;
    if (on_document_change)
        on_document_change();
}

void ComposerView::set_layer_visible(LayerId id, bool visible) {
    Layer *l = m_doc.find_layer(id);
    if (!l || l->visible == visible)
        return;
    push_undo();
    m_doc.find_layer(id)->visible = visible;
    drop_uneditable();
    selection_changed();
    if (on_document_change)
        on_document_change();
    if (screen())
        screen()->redraw();
}

void ComposerView::set_layer_locked(LayerId id, bool locked) {
    Layer *l = m_doc.find_layer(id);
    if (!l || l->locked == locked)
        return;
    push_undo();
    m_doc.find_layer(id)->locked = locked;
    drop_uneditable();
    selection_changed();
    if (on_document_change)
        on_document_change();
    if (screen())
        screen()->redraw();
}

void ComposerView::move_selection_to_layer(LayerId id) {
    const Layer *l = m_doc.find_layer(id);
    if (!l || m_sel.empty())
        return;
    push_undo();
    m_doc.set_items_layer(with_groups(m_sel), id);
    drop_uneditable();                   // onto a hidden or locked layer: gone from view
    selection_changed();
    if (on_document_change)
        on_document_change();
    if (screen())
        screen()->redraw();
}

size_t ComposerView::layer_item_count(LayerId id) const {
    size_t n = 0;
    for (const Page &p : m_doc.pages)
        for (const Item &it : p.items)
            n += m_doc.layer_of(it) == id;
    return n;
}

/* ---- Clipboard ------------------------------------------------------- */

bool ComposerView::can_copy() const {
    return editing() ? has_selection() : !m_sel.empty();
}

namespace {

/* The clipboard's SVG, or its text when it is not an SVG. Comparing this
 * with the snapshot taken at Copy tells a new SVG from the one we wrote. */
std::string clipboard_now(GLFWwindow *win) {
    std::string text;
    for (const auto &kv : nanogui::read_clipboard(win)) {
        const auto *bytes = reinterpret_cast<const uint8_t *>(kv.second.data());
        if (vector_loader().match(bytes, kv.second.size()))
            return kv.second;
        if (text.empty())
            text = kv.second;
    }
    return text;
}

bool clipboard_is_svg(const std::string &s) {
    return !s.empty() &&
           vector_loader().match(reinterpret_cast<const uint8_t *>(s.data()), s.size());
}

bool read_file_bytes(const std::string &path, std::vector<uint8_t> *out) {
    FILE *f = std::fopen(path.c_str(), "rb");
    if (!f)
        return false;
    if (std::fseek(f, 0, SEEK_END) != 0) { std::fclose(f); return false; }
    const long n = std::ftell(f);
    if (n < 0) { std::fclose(f); return false; }
    std::rewind(f);
    out->resize((size_t) n);
    const size_t got = n ? std::fread(out->data(), 1, (size_t) n, f) : 0;
    std::fclose(f);
    return (long) got == n;
}

/* Enough of the front of a file to tell a picture (magic at the start)
 * from an SVG (the root element may follow a declaration or a comment). */
std::vector<uint8_t> read_file_prefix(const std::string &path, size_t cap) {
    std::vector<uint8_t> out;
    FILE *f = std::fopen(path.c_str(), "rb");
    if (!f)
        return out;
    out.resize(cap);
    const size_t got = std::fread(out.data(), 1, cap, f);
    std::fclose(f);
    out.resize(got);
    return out;
}

} // namespace

/* The formats the clipboard offers, asked once for a burst of questions
 * (a menu asks several while it is built). Only the list: reading the
 * data can take a while, and a menu must not wait for it. */
const std::vector<std::string> &ComposerView::clipboard_types_cached() const {
    const double now = glfwGetTime();
    if (now - m_cb_cache_time > 0.5) {
        GLFWwindow *win = screen() ? screen()->glfw_window() : nullptr;
        m_cb_types = win ? nanogui::clipboard_types(win) : std::vector<std::string>();
        m_cb_cache_time = now;
    }
    return m_cb_types;
}

namespace {

bool svg_type(const std::string &t) {
    return t == "image/svg+xml" || t == "image/svg";
}

bool text_type(const std::string &t) {
    return t.rfind("text/plain", 0) == 0 || t == "UTF8_STRING" || t == "STRING" || t == "TEXT";
}

} // namespace

bool ComposerView::clipboard_has_svg() const {
    if (editing())
        return false;
    for (const std::string &t : clipboard_types_cached())
        if (svg_type(t))
            return true;
    return false;
}

namespace {

bool file_list_type(const std::string &t) {
    return t == "text/uri-list" || t == "x-special/gnome-copied-files";
}

/* Pictures the clipboard may carry as bytes, best first, with the name a
 * pasted one gets */
struct PictureType {
    const char *mime, *name;
};
const PictureType kPictureTypes[] = {
    {"image/png", "Pasted picture.png"},   {"image/jpeg", "Pasted picture.jpg"},
    {"image/jpg", "Pasted picture.jpg"},   {"image/heic", "Pasted picture.heic"},
    {"image/heif", "Pasted picture.heif"}, {"image/avif", "Pasted picture.avif"},
};

bool picture_type(const std::string &t) {
    for (const PictureType &p : kPictureTypes)
        if (t == p.mime)
            return true;
    return false;
}

/* The placeable local files a clipboard file list names (pictures, SVG,
 * PDF); `skipped` counts the entries that aren't */
std::vector<std::string> placeable_paths(const std::string &list, size_t *skipped) {
    std::vector<std::string> out;
    size_t skip = 0;
    for (const std::string &e : uri_list_entries(list)) {
        std::string path;
        if (!local_path_from_uri(e, path)) {
            ++skip;
            continue;
        }
        std::string ext = nanogui::fs::extension(path);
        if (!ext.empty() && ext[0] == '.')
            ext.erase(0, 1);
        for (char &c : ext)
            c = (char) std::tolower((unsigned char) c);
        bool ok = image_extension_supported(ext);
        for (const auto &t : vector_file_types())
            ok = ok || t.first == ext;
        if (ok)
            out.push_back(path);
        else
            ++skip;
    }
    if (skipped)
        *skipped = skip;
    return out;
}

/* Text that looks like nothing but file URIs or paths, one a line (a
 * program that copies a file as its URL). The caller still places it as
 * files only when every line is a file that exists. */
bool text_looks_like_file_list(const std::string &text) {
    const std::vector<std::string> entries = uri_list_entries(text);
    if (entries.empty() || entries.size() > 256)
        return false;
    for (const std::string &e : entries) {
        const size_t scheme = e.find("://");
        const bool uri = scheme != std::string::npos && scheme > 0 &&
                         e.find_first_of(" \t") > scheme;   // no space in the scheme
        if (!uri && e[0] != '/')
            return false;
    }
    return true;
}

/* A file in a temp folder (an attachment a mail program wrote out to put
 * on the clipboard): gone when that program quits, so not to be linked */
bool temp_path(const std::string &path) {
    std::vector<std::string> roots = {"/tmp/", "/var/tmp/"};
    if (const char *t = std::getenv("TMPDIR"))
        if (*t)
            roots.push_back(std::string(t) + (t[std::strlen(t) - 1] == '/' ? "" : "/"));
    std::error_code ec;
    const std::string sys = std::filesystem::temp_directory_path(ec).string();
    if (!ec && !sys.empty())
        roots.push_back(sys.back() == '/' ? sys : sys + "/");
    for (const std::string &r : roots)
        if (path.compare(0, r.size(), r) == 0)
            return true;
    return false;
}

} // namespace

bool ComposerView::clipboard_has_files_or_picture() const {
    if (editing())
        return false;
    for (const std::string &t : clipboard_types_cached())
        if (file_list_type(t) || picture_type(t))
            return true;
    return false;
}

bool ComposerView::paste_picture_bytes(std::string bytes, const std::string &name, const Point *at,
                                       std::string *error) {
    if (!check_active_layer())
        return false;
    if (!m_images) {
        if (error) *error = "pictures aren't available";
        return false;
    }
    const uint32_t id = m_images->take_id();
    const uint64_t hash = image_bytes_hash((const uint8_t *) bytes.data(), bytes.size());
    const size_t size = bytes.size();
    ImageMetadata meta;
    std::string err;
    if (!m_images->add(id, std::vector<uint8_t>(bytes.begin(), bytes.end()), &meta, &err)) {
        if (error) *error = err.empty() ? std::string("couldn't read the picture") : err;
        return false;
    }
    ImageAsset asset;
    asset.id = id;
    asset.name = name;
    asset.meta = meta;
    asset.source_size = size;
    asset.hash = hash;
    push_undo();
    m_doc.add_image(std::move(asset));
    place_frame(id, meta, m_page, at);
    m_item_paste = false;
    if (on_document_change)
        on_document_change();
    return true;
}

bool ComposerView::clipboard_has_text() const {
    if (editing())
        return false;
    for (const std::string &t : clipboard_types_cached())
        if (svg_type(t) || text_type(t))
            return true;
    return false;
}

bool ComposerView::can_paste() const {
    if (editing()) {
        GLFWwindow *win = screen() ? screen()->glfw_window() : nullptr;
        const char *cb = win ? glfwGetClipboardString(win) : nullptr;
        return cb && *cb;
    }
    if (!m_clip.items.empty())
        return true;
    return clipboard_has_text() || clipboard_has_files_or_picture();
}

void ComposerView::select_all() {
    if (Story *s = edit_story()) {       // the story's text
        m_anchor = {};
        m_caret = story_end(*s);
        m_burst_open = false;
        if (screen())
            screen()->redraw();
        return;
    }
    end_placement(false);
    if (m_creating)
        finish_creation();
    /* Every item that can be edited on the page, or the spread, on screen.
     * The all-pages view takes the current page's spread (or page). */
    std::vector<PageSlot> slots;
    float aw, ah;
    arrangement(page_gap(), m_doc, m_page, m_page_view == PageView::Stack ? PageView::Spread : m_page_view,
                slots, aw, ah);
    m_sel.clear();
    for (const PageSlot &sl : slots)
        if (sl.index < m_doc.pages.size())
            for (const Item &it : m_doc.pages[sl.index].items)
                if (m_doc.item_editable(it))
                    m_sel.push_back(it.id);
    m_sel = with_groups(m_sel);
    selection_changed();
    if (screen())
        screen()->redraw();
}

void ComposerView::deselect_all() {
    if (m_story_mode) {                  // the story stays: only the text selection goes
        m_anchor = m_caret;
        if (screen())
            screen()->redraw();
        return;
    }
    m_edit_story = 0;                    // ends text editing too
    m_typing_on = false;
    m_selecting = false;
    m_sel.clear();
    selection_changed();
    if (screen())
        screen()->redraw();
}

void ComposerView::edit_copy() {
    if (editing()) {
        text_clipboard(GLFW_KEY_C);
        return;
    }
    const std::vector<ItemId> ids = with_groups(m_sel);
    size_t page = 0;
    if (ids.empty() || !m_doc.find_item(ids.front(), &page))
        return;
    m_clip = ItemClip();
    m_clip.page = page;
    std::vector<StoryId> stories;
    auto copied = [&](ItemId id) { return std::find(ids.begin(), ids.end(), id) != ids.end(); };
    for (const Item &it : m_doc.pages[page].items) {
        if (!copied(it.id))
            continue;
        m_clip.items.push_back(it);
        m_clip.bounds.add(item_bounds(it));
        if (const StoryEntry *se = m_doc.story_of(it.id))
            if (std::find(stories.begin(), stories.end(), se->id) == stories.end())
                stories.push_back(se->id);
        if (const PlacedImage *im = it.image())
            if (const ImageAsset *a = m_doc.find_image(im->asset)) {
                bool have = false;
                for (const ImageAsset &k : m_clip.assets)
                    have = have || k.id == a->id;
                if (!have)
                    m_clip.assets.push_back(*a);
            }
        if (const PlacedVector *pv = it.vector())
            if (const VectorAsset *a = m_doc.find_vector(pv->asset)) {
                bool have = false;
                for (const ItemClip::VectorClip &k : m_clip.vectors)
                    have = have || k.asset.id == a->id;
                if (!have) {
                    ItemClip::VectorClip c;
                    c.asset = *a;
                    if (m_vectors)
                        c.bytes = m_vectors->source_of(a->id);
                    m_clip.vectors.push_back(std::move(c));
                }
            }
    }
    GLFWwindow *win = screen() ? screen()->glfw_window() : nullptr;
    m_item_paste = true;
    /* Other programs get the items as SVG (image/svg+xml): paths, pictures
     * and editable text, at their size (svg_export.h). One placed graphic
     * with parts this slice doesn't draw goes as its own file, so nothing
     * is lost. Many programs only read text/plain (arboard-based ones such
     * as VectorCraft and WordCraft, and anything behind a bridge that
     * carries only text), so that goes too, as those apps write it: the
     * text when only text blocks are copied, else the SVG markup unless it
     * is too large to be text. The snapshot is taken after, so the next
     * paste here still uses the items. */
    if (win) {
        std::string svg;
        if (m_clip.items.size() == 1 && m_clip.items[0].vector() && m_clip.vectors.size() == 1 &&
            m_clip.vectors[0].bytes && !m_clip.vectors[0].bytes->empty() &&
            !m_clip.vectors[0].asset.skipped.empty() &&
            [&] {                        // only an SVG goes out as its own file
                const auto &b = *m_clip.vectors[0].bytes;
                const VectorDecoder *d = vector_loader().match(b.data(), b.size());
                return d && std::string(d->id()) == "svg";
            }()) {
            const auto &b = *m_clip.vectors[0].bytes;
            svg.assign(b.begin(), b.end());
        } else {
            svg = items_svg(m_doc, page, ids, m_comp, m_images, m_vectors);
        }
        bool text_only = true;
        for (const Item &it : m_clip.items)
            text_only = text_only && it.is_text();
        constexpr size_t kMaxSvgAsText = (size_t) 3 << 19;   // ~1 MiB of pictures, base64
        std::string plain = text_only ? items_text(m_doc, page, ids, m_comp)
                          : svg.size() <= kMaxSvgAsText ? svg : std::string();
        std::vector<std::pair<std::string, std::string>> formats;
        if (!svg.empty())
            formats.emplace_back("image/svg+xml", std::move(svg));
        if (!plain.empty())
            formats.emplace_back("text/plain;charset=utf-8", std::move(plain));
        if (!formats.empty())
            nanogui::write_clipboard(win, formats);
    }
    m_cb_at_copy = clipboard_now(win);
    m_cb_cache_time = -1e9;              // the clipboard just changed
    /* Each story with only its copied blocks threaded, in reading order */
    for (StoryId sid : stories) {
        StoryEntry e = *m_doc.find_story(sid);
        std::vector<ItemId> thread;
        for (ItemId f : e.thread)
            if (copied(f))
                thread.push_back(f);
        e.thread = std::move(thread);
        m_clip.stories.push_back(std::move(e));
    }
}

void ComposerView::edit_cut() {
    if (editing()) {
        text_clipboard(GLFW_KEY_X);
        return;
    }
    if (m_sel.empty())
        return;
    edit_copy();
    m_sel = with_groups(m_sel);
    delete_selection_items();            // its own undo step
}

/* Paste as Text of plain text: a new text block in the type a new block
 * gets, a column wide, as deep as the text (to the bottom margin), at the
 * point asked for or the margin. One undo step, selected. */
bool ComposerView::paste_plain_text(const std::string &text, const Point *at) {
    std::string clean;
    for (char ch : text)
        if (ch != '\r')
            clean += ch;
    while (!clean.empty() && clean.back() == '\n')
        clean.pop_back();
    if (clean.empty() || m_page >= m_doc.pages.size() || !check_active_layer())
        return false;
    Paragraph base;
    base.style.name = "Body text";
    if (const StyleDef *def = m_doc.find_style("Body text")) {
        base.runs.push_back(Run{m_default_type, ""});
        pagemade::apply_style(base, *def, m_doc.char_styles);
    }
    const CharStyle type = base.runs.empty() ? m_default_type : base.runs.front().style;
    Story story;
    for (size_t at_ = 0;;) {
        const size_t nl = clean.find('\n', at_);
        Paragraph p;
        p.style = base.style;
        p.style.leading_method = m_doc.setup.leading_method;     // the document's default
        p.runs.push_back(Run{type, clean.substr(at_, nl == std::string::npos ? nl : nl - at_)});
        story.paragraphs.push_back(std::move(p));
        if (nl == std::string::npos)
            break;
        at_ = nl + 1;
    }
    const PageSetup s = m_doc.setup_for(m_page);
    float col_x, col_w;
    column_at(m_page, at ? &at->x : nullptr, col_x, col_w);
    const float x = at ? at->x : col_x;
    const float y = at ? at->y : s.margin_top;
    const float room = std::max(24.f, s.height - s.margin_bottom - y);
    float h = room;
    if (m_fonts) {
        const Composition comp = compose(story, {Frame{0.f, 0.f, col_w, 100000.f}}, *m_fonts, m_hyphenator);
        if (!comp.lines.empty())
            h = std::min(room, comp.lines.back().top + comp.lines.back().leading + 1.f);
    }
    push_undo();
    const StoryId sid = m_doc.add_story(std::move(story));
    const ItemId id = m_doc.add_text_frame(m_page, sid, col_w, h, Transform::translate(x, y));
    recompose();
    m_item_paste = false;
    m_sel = {id};
    m_edit_story = 0;
    if (m_tool != Tool::Pointer)
        set_tool(Tool::Pointer);
    else
        selection_changed();
    if (on_note)
        on_note("pasted the text as a new text block");
    if (on_document_change)
        on_document_change();
    if (screen())
        screen()->redraw();
    return true;
}

void ComposerView::edit_paste(const Point *at, PasteAs how) {
    if (editing()) {
        text_clipboard(GLFW_KEY_V);
        return;
    }
    GLFWwindow *win = screen() ? screen()->glfw_window() : nullptr;
    const std::string now = clipboard_now(win);
    const bool is_svg = clipboard_is_svg(now);
    m_cb_cache_time = -1e9;              // a menu asks again after a paste
    /* This publication's own items, only while the clipboard still holds
     * what was copied from them (Paste). Anything else on the clipboard is
     * pasted as what it is; the items copied before it are never a
     * stand-in for a clipboard that couldn't be read. */
    const bool own_items = how == PasteAs::Normal && m_item_paste && !m_clip.items.empty() &&
                           now == m_cb_at_copy;
    const bool as_text = how == PasteAs::Text;
    if (!own_items && how == PasteAs::Normal && win) {
        /* Files copied in a file manager come first: placed linked, as a
         * drop places them, so the pictures keep their files and quality.
         * A picture in a temp folder (a mail program's attachment) would
         * go when that program quits: it is embedded instead. */
        auto place_paths = [&](const std::vector<std::string> &paths) {
            std::vector<std::string> linked;
            for (const std::string &path : paths) {
                std::string ext = nanogui::fs::extension(path);
                if (!ext.empty() && ext[0] == '.')
                    ext.erase(0, 1);
                for (char &c : ext)
                    c = (char) std::tolower((unsigned char) c);
                std::vector<uint8_t> bytes;
                std::string err;
                if (temp_path(path) && image_extension_supported(ext) &&
                    read_file(path, &bytes, &err)) {
                    if (!paste_picture_bytes(std::string(bytes.begin(), bytes.end()),
                                             nanogui::fs::filename(path), at, &err) &&
                        !err.empty() && on_note)
                        on_note("the pasted picture couldn't be read: " + err);
                    continue;
                }
                linked.push_back(path);
            }
            if (!linked.empty() && on_paste_files)
                on_paste_files(linked, m_page, at);
            m_item_paste = false;
        };
        const std::vector<std::string> types = nanogui::clipboard_types(win, 300);
        for (const std::string &t : types) {
            if (!file_list_type(t))
                continue;
            size_t skipped = 0;
            const std::vector<std::string> paths =
                placeable_paths(nanogui::read_clipboard_type(win, t), &skipped);
            if (paths.empty())
                continue;
            place_paths(paths);
            if (skipped && on_note)
                on_note(std::to_string(skipped) + (skipped == 1 ? " file isn't" : " files aren't") +
                        " a picture or graphic pagemade can place");
            return;
        }
        /* A picture as bytes (a screenshot, Copy Image): embedded. An SVG
         * outranks it; drawing programs offer a PNG of the same thing. */
        if (!is_svg)
            for (const PictureType &pt : kPictureTypes) {
                if (std::find(types.begin(), types.end(), pt.mime) == types.end())
                    continue;
                std::string bytes = nanogui::read_clipboard_type(win, pt.mime);
                if (bytes.empty())
                    continue;
                std::string err;
                if (!paste_picture_bytes(std::move(bytes), pt.name, at, &err)) {
                    if (!err.empty() && on_note)
                        on_note("the pasted picture couldn't be read: " + err);
                }
                return;
            }
        /* Text that is only file URLs or paths, from programs that copy a
         * file as its location: placed as the files, when they all are */
        if (!is_svg && text_looks_like_file_list(now)) {
            size_t skipped = 0;
            const std::vector<std::string> paths = placeable_paths(now, &skipped);
            if (!paths.empty() && skipped == 0) {
                place_paths(paths);
                return;
            }
        }
    }
    if (!own_items && !is_svg) {
        if (now.empty()) {
            /* Nothing read. With nothing on the clipboard at all, Paste
             * still has the items copied here; an owner that didn't answer
             * in time is reported, not papered over. */
            const bool empty = !win || nanogui::clipboard_types(win, 300).empty();
            if (how == PasteAs::Normal && empty && m_item_paste && !m_clip.items.empty()) {
                paste_items(at);
                return;
            }
            if (on_note)
                on_note(empty ? std::string("the clipboard is empty")
                              : std::string("the clipboard couldn't be read (the program that copied "
                                            "didn't answer in time); try Paste again"));
            return;
        }
        if (how == PasteAs::Svg) {
            if (on_note)
                on_note("there is no SVG on the clipboard");
            return;
        }
        if (!paste_plain_text(now, at) && on_note)   // plain text: a new text block
            on_note("the clipboard's text couldn't be pasted");
        return;
    }
    if (!own_items && is_svg) {
        if (!check_active_layer())
            return;
        if (!m_vectors) {
            if (on_note)
                on_note("graphics aren't available");
            return;
        }
        std::vector<uint8_t> bytes(now.begin(), now.end());
        std::string err;
        VectorScene scene;
        if (!vector_loader().decode(bytes.data(), bytes.size(), &scene, &err)) {
            if (on_note)
                on_note(err.empty() ? std::string("couldn't read the SVG") : err);
            return;
        }
        push_undo();
        const VectorPlacement placed =
            place_svg_bytes(m_doc, *m_vectors, std::move(bytes), "graphic.svg", "", m_page, at, m_images,
                            as_text ? SvgPaste::Text : SvgPaste::Drawing, m_fonts, true);
        if (as_text)
            recompose();
        if (!placed.ok) {
            undo();
            if (on_note)
                on_note(placed.error.empty() ? std::string("couldn't place the SVG") : placed.error);
            return;
        }
        m_item_paste = false;
        if (m_page < m_doc.pages.size())
            show_page(m_page);
        m_sel = with_groups({placed.item});
        m_edit_story = 0;
        if (m_tool != Tool::Pointer)
            set_tool(Tool::Pointer);
        else
            selection_changed();
        if (on_note)
            on_note(placed.note);
        if (on_document_change)
            on_document_change();
        if (screen())
            screen()->redraw();
        return;
    }
    paste_items(at);
}

/* The items copied in this publication: new ids and groups, their stories
 * and assets, at `at` or a step from where they were. */
void ComposerView::paste_items(const Point *at) {
    if (m_clip.items.empty() || !check_active_layer())
        return;
    push_undo();
    /* At the point asked for; else a step down and right of the originals
     * (further with each paste), or where they were on another page */
    float dx = 0.f, dy = 0.f;
    if (at) {
        dx = at->x - m_clip.bounds.x0;
        dy = at->y - m_clip.bounds.y0;
    } else if (m_clip.page == m_page) {
        dx = dy = 12.f * (float) ++m_clip.pastes;
    }
    for (const ImageAsset &a : m_clip.assets)
        if (!m_doc.find_image(a.id))
            m_doc.add_image(a);          // pasted into another publication
    std::map<uint32_t, uint32_t> new_vector;
    for (const ItemClip::VectorClip &v : m_clip.vectors) {
        if (m_doc.find_vector(v.asset.id)) {
            new_vector[v.asset.id] = v.asset.id;
            continue;
        }
        uint32_t id = v.asset.id;
        if (m_vectors && v.bytes && !v.bytes->empty()) {
            const VectorStore::Bytes have = m_vectors->source_of(id);
            const bool same = have && *have == *v.bytes;
            if (!same) {
                if (have)
                    id = m_vectors->take_id();
                else
                    m_vectors->note_id(id);
                if (!m_vectors->add(id, std::vector<uint8_t>(*v.bytes), nullptr, v.asset.page))
                    continue;
            }
        }
        VectorAsset a = v.asset;
        a.id = id;
        if (m_doc.add_vector(std::move(a)))
            new_vector[v.asset.id] = id;
    }
    std::map<ItemId, ItemId> new_id;
    std::map<uint32_t, uint32_t> new_group;
    m_sel.clear();
    for (const Item &o : m_clip.items) {
        Item it = o;
        it.layer = 0;                    // the active layer
        it.master_item = 0;              // a pasted master item is the page's own
        it.overridden = false;
        if (Shape *sh = it.shape(); sh && sh->gradient.id) {
            /* Named here only if this publication's gradient of that id is
             * the same one (copied from another, it may not be) */
            const GradientSwatch *gs = m_doc.find_gradient(sh->gradient.id);
            Gradient a = sh->gradient, b = gs ? gs->gradient : Gradient();
            bool same = gs && a.kind == b.kind && a.angle == b.angle &&
                        a.points.size() == b.points.size();
            for (size_t k = 0; same && k < a.points.size(); ++k)
                same = a.points[k].paint.swatch == b.points[k].paint.swatch &&
                       a.points[k].paint.tint == b.points[k].paint.tint &&
                       a.points[k].pos == b.points[k].pos &&
                       a.points[k].opacity == b.points[k].opacity;
            if (!same)
                sh->gradient.id = 0;
        }
        auto remap_group = [&](uint32_t g) {
            if (!g)
                return 0u;
            auto found = new_group.find(g);
            if (found == new_group.end())
                found = new_group.emplace(g, m_doc.next_id++).first;
            return found->second;
        };
        it.group = remap_group(o.group);
        for (uint32_t &g : it.outer_groups)
            g = remap_group(g);
        it.xf = Transform::translate(dx, dy) * it.xf;
        if (PlacedVector *pv = it.vector())
            if (new_vector.count(pv->asset))
                pv->asset = new_vector[pv->asset];
        const ItemId id = m_doc.add_item(m_page, it);
        new_id[o.id] = id;
        m_sel.push_back(id);
    }
    for (const StoryEntry &e : m_clip.stories) {
        const StoryId sid = m_doc.add_story(e.story);
        if (StoryEntry *ne = m_doc.find_story(sid))
            for (ItemId f : e.thread)
                if (new_id.count(f))
                    ne->thread.push_back(new_id[f]);
    }
    recompose();
    selection_changed();
    if (on_document_change)
        on_document_change();
    if (screen())
        screen()->redraw();
}

/* ---- Align -------------------------------------------------------------- */

namespace {

/* The selection as units that move together: a whole group, or one item. */
struct AlignUnit {
    Bounds bounds;
    std::vector<ItemId> ids;
};

} // namespace

static std::vector<AlignUnit> align_units(const PageDoc &doc, const std::vector<ItemId> &sel,
                                          const std::function<Bounds(const Item &)> &bounds_of) {
    std::vector<AlignUnit> units;
    std::map<uint32_t, size_t> group_unit;
    for (ItemId id : sel) {
        const Item *it = doc.find_item(id);
        if (!it)
            continue;
        size_t u;
        const uint32_t root = it->root_group();   // a group inside another moves with it
        if (root && group_unit.count(root)) {
            u = group_unit[root];
        } else {
            u = units.size();
            units.emplace_back();
            if (root)
                group_unit[root] = u;
        }
        units[u].bounds.add(bounds_of(*it));
        units[u].ids.push_back(id);
    }
    return units;
}

bool ComposerView::can_align() const {
    if (editing())
        return false;
    return align_units(m_doc, m_sel, [this](const Item &it) { return item_bounds(it); }).size() >= 2;
}

void ComposerView::align_selection(AlignTo how) {
    const std::vector<AlignUnit> units =
        align_units(m_doc, with_groups(m_sel), [this](const Item &it) { return item_bounds(it); });
    if (units.size() < 2)
        return;
    Bounds all;
    for (const AlignUnit &u : units)
        all.add(u.bounds);
    push_undo();
    for (const AlignUnit &u : units) {
        const Bounds &b = u.bounds;
        float dx = 0.f, dy = 0.f;
        switch (how) {
        case AlignTo::Left:   dx = all.x0 - b.x0; break;
        case AlignTo::Right:  dx = all.x1 - b.x1; break;
        case AlignTo::Center: dx = (all.x0 + all.x1 - b.x0 - b.x1) * 0.5f; break;
        case AlignTo::Top:    dy = all.y0 - b.y0; break;
        case AlignTo::Bottom: dy = all.y1 - b.y1; break;
        case AlignTo::Middle: dy = (all.y0 + all.y1 - b.y0 - b.y1) * 0.5f; break;
        }
        for (ItemId id : u.ids)
            if (Item *it = m_doc.find_item(id))
                it->xf = Transform::translate(dx, dy) * it->xf;
    }
    selection_changed();
    if (screen())
        screen()->redraw();
}

/* Make the selection's units (a group, or an item) as wide and/or tall as
 * the first one picked. Each keeps its top-left corner; a group scales as a
 * whole, like a group resized by a corner. */
void ComposerView::match_size(MatchSize how) {
    const std::vector<AlignUnit> units =
        align_units(m_doc, with_groups(m_sel), [this](const Item &it) { return item_bounds(it); });
    if (units.size() < 2)
        return;
    const Bounds &ref = units.front().bounds;
    const float rw = ref.x1 - ref.x0, rh = ref.y1 - ref.y0;
    push_undo();
    for (size_t u = 1; u < units.size(); ++u) {
        const Bounds &b = units[u].bounds;
        const float w = b.x1 - b.x0, h = b.y1 - b.y0;
        /* A side with no extent (a straight line) keeps it */
        const float sx = how != MatchSize::Height && w > 0.01f && rw > 0.01f ? rw / w : 1.f;
        const float sy = how != MatchSize::Width && h > 0.01f && rh > 0.01f ? rh / h : 1.f;
        for (ItemId id : units[u].ids)
            if (Item *it = m_doc.find_item(id)) {
                const Item o = *it;
                scale_item_from(*it, o, {b.x0, b.y0}, {b.x0, b.y0}, sx, sy);
            }
    }
    recompose();
    selection_changed();
    if (screen())
        screen()->redraw();
}

/* ---- Pictures ------------------------------------------------------------ */

/* The file a picture is read from: the store's path, else its source URI. */
static std::string picture_path(const PageDoc &doc, const ImageStore *images, uint32_t asset) {
    std::string path = images ? images->path_of(asset) : std::string();
    if (path.empty())
        if (const ImageAsset *a = doc.find_image(asset))
            file_path_from_uri(a->source, path);
    return path;
}

bool ComposerView::can_reload_pictures() const {
    if (editing())
        return false;
    for (ItemId id : m_sel)
        if (const Item *it = m_doc.find_item(id))
            if (const PlacedImage *im = it->image())
                if (!picture_path(m_doc, m_images, im->asset).empty())
                    return true;
    return false;
}

void ComposerView::reload_pictures() {
    if (!m_images)
        return;
    std::vector<uint32_t> assets;
    for (ItemId id : m_sel)
        if (const Item *it = m_doc.find_item(id))
            if (const PlacedImage *im = it->image())
                if (std::find(assets.begin(), assets.end(), im->asset) == assets.end())
                    assets.push_back(im->asset);
    int done = 0;
    std::string failed;
    for (uint32_t id : assets) {
        const std::string path = picture_path(m_doc, m_images, id);
        if (path.empty())
            continue;
        ImageImport imported = read_image_import(path);
        ImageMetadata meta;
        std::string err;
        if (!imported.ok || !m_images->add(id, std::move(imported.bytes), &meta, &err)) {
            failed = path;
            continue;
        }
        m_images->set_path(id, path);
        if (ImageAsset *a = m_doc.find_image(id)) {
            a->meta = meta;
            a->source_size = imported.stamp.size;
            a->source_mtime = imported.stamp.mtime;
            a->hash = imported.stamp.hash;
        }
        m_load_want.erase(id);           // the screen asks for it afresh
        m_load_failed.erase(id);
        ++done;
    }
    if (on_note)
        on_note(!failed.empty() ? "couldn't read " + failed
                : done == 1 ? "reloaded the picture" : "reloaded " + std::to_string(done) + " pictures");
    if (done)
        bump_version();                  // the stamps changed: the file needs saving
    if (screen())
        screen()->redraw();
}

bool ComposerView::can_group() const {
    /* Two or more units (items, or whole groups) on one page; a group among
     * them goes inside the new one */
    size_t page = SIZE_MAX;
    std::set<uint32_t> roots;
    size_t loose = 0;
    for (ItemId id : m_sel) {
        size_t pg = 0;
        const Item *it = m_doc.find_item(id, &pg);
        if (!it)
            return false;
        if (page == SIZE_MAX)
            page = pg;
        else if (pg != page)
            return false;
        if (it->group)
            roots.insert(it->root_group());
        else
            ++loose;
    }
    return loose + roots.size() >= 2;
}

bool ComposerView::can_ungroup() const {
    for (ItemId id : m_sel)
        if (const Item *it = m_doc.find_item(id))
            if (it->group)
                return true;
    return false;
}

void ComposerView::group_selection() {
    if (!can_group())
        return;
    push_undo();
    m_doc.group_items(m_sel);
    m_sel = with_groups(m_sel);
    selection_changed();
    if (screen())
        screen()->redraw();
}

void ComposerView::ungroup_selection() {
    if (!can_ungroup())
        return;
    push_undo();
    m_doc.ungroup_items(m_sel);
    selection_changed();                 // the items stay selected, now apart
    if (screen())
        screen()->redraw();
}

void ComposerView::arrange(Stack how) {
    if (m_sel.empty())
        return;
    push_undo();
    /* Stacking order on the page, so a group keeps its own order. */
    std::vector<ItemId> order;
    for (const Page &pg : m_doc.pages)  // the selection can span pages
        for (const Item &it : pg.items)
            if (is_selected(it.id))
                order.push_back(it.id);
    switch (how) {
    case Stack::Front:
        for (ItemId id : order)
            m_doc.bring_to_front(id);
        break;
    case Stack::Back:
        for (auto id = order.rbegin(); id != order.rend(); ++id)
            m_doc.send_to_back(*id);
        break;
    case Stack::Forward:  m_doc.restack(order, +1); break;
    case Stack::Backward: m_doc.restack(order, -1); break;
    }
    if (how == Stack::Front && on_note) {
        /* Stacking stays inside a layer: say so when a higher one still
         * has items over it */
        for (ItemId id : order) {
            size_t pg = 0;
            const Item *it = m_doc.find_item(id, &pg);
            if (!it)
                continue;
            const size_t mine = m_doc.layer_index(m_doc.layer_of(*it));
            const Bounds b = item_bounds(*it);
            for (const Item &o : m_doc.pages[pg].items) {
                if (is_selected(o.id) || !m_doc.item_visible(o) ||
                    m_doc.layer_index(m_doc.layer_of(o)) <= mine)
                    continue;
                const Bounds ob = item_bounds(o);
                if (ob.x0 < b.x1 && ob.x1 > b.x0 && ob.y0 < b.y1 && ob.y1 > b.y0) {
                    const Layer *l = m_doc.find_layer(m_doc.layer_of(*it));
                    on_note("At the front of layer \"" + (l ? l->name : std::string()) +
                            "\": items on higher layers stay over it (Move to another layer "
                            "to bring it above them)");
                    id = 0;
                    break;
                }
            }
            if (!id)
                break;
        }
    }
    if (screen())
        screen()->redraw();
}

/* ---- Pages --------------------------------------------------------------- */

void ComposerView::page_changed() {
    m_sel.clear();
    m_edit_story = 0;
    m_typing_on = false;
    m_burst_open = false;
    m_selecting = false;
    selection_changed();
    if (on_page_change)
        on_page_change();
    if (screen())
        screen()->redraw();
}

void ComposerView::show_page(size_t i) {
    if (m_doc.pages.empty())
        return;
    if (i >= m_doc.pages.size())
        i = m_doc.pages.size() - 1;
    if (i == m_page)
        return;
    end_placement(false);
    if (m_creating)
        finish_creation();
    if (m_doc.linked_editing())
        finish_linked_edit();            // Edit Master Here stays on its page
    m_page = i;
    page_changed();
}

bool ComposerView::step_page(int dir) {
    if (m_doc.pages.empty() || dir == 0)
        return false;
    size_t lo = m_page, hi = m_page;
    if (m_page_view == PageView::Spread) {
        /* Past the pages now side by side, not onto the other half */
        std::vector<PageSlot> slots;
        float aw, ah;
        arrangement(page_gap(), m_doc, m_page, m_page_view, slots, aw, ah);
        for (const PageSlot &sl : slots) {
            lo = std::min(lo, sl.index);
            hi = std::max(hi, sl.index);
        }
    }
    if (dir < 0 && lo == 0)
        return false;
    if (dir > 0 && hi + 1 >= m_doc.pages.size())
        return false;
    show_page(dir < 0 ? lo - 1 : hi + 1);
    return true;
}

void ComposerView::insert_page(bool after) {
    end_placement(false);
    if (m_creating)
        finish_creation();
    if (m_doc.editing_master)
        return;                          // a master keeps its one page or two
    push_undo();
    size_t at = std::min(m_page + (after ? 1 : 0), m_doc.pages.size());
    m_page = m_doc.insert_page(at);
    m_doc.sync_masters();                // its master, and the sides after it
    recompose();                         // page numbers after it move up
    page_changed();
    if (m_page_view == PageView::Stack && screen())
        screen()->perform_layout();
}

/* The current page's facing spread: page 1 alone, then 2-3, 4-5, ... */
static void spread_of(const PageDoc &doc, size_t page, size_t &first, size_t &count) {
    const size_t n = doc.pages.size();
    if (!doc.setup.facing || page == 0 || page >= n) {
        first = page;
        count = 1;
        return;
    }
    first = 1 + ((page - 1) / 2) * 2;
    count = std::min<size_t>(2, n - first);
}

bool ComposerView::can_duplicate_spread() const {
    size_t first, count;
    spread_of(m_doc, m_page, first, count);
    return count == 2;
}

void ComposerView::duplicate_page(bool spread) {
    end_placement(false);
    if (m_creating)
        finish_creation();
    size_t first = m_page, count = 1;
    if (spread)
        spread_of(m_doc, m_page, first, count);
    if (first >= m_doc.pages.size() || m_doc.editing_master)
        return;
    push_undo();
    m_page = m_doc.duplicate_pages(first, count);
    m_doc.sync_masters();
    recompose();                         // page numbers after it move up
    page_changed();
    if (on_document_change)
        on_document_change();
    if (m_page_view == PageView::Stack && screen())
        screen()->perform_layout();
}

void ComposerView::remove_page() {
    if (m_doc.pages.size() <= 1 || m_doc.editing_master)
        return;
    end_placement(false);
    if (m_creating)
        finish_creation();
    push_undo();
    m_doc.remove_page(m_page);
    if (m_page >= m_doc.pages.size())
        m_page = m_doc.pages.size() - 1;
    m_doc.sync_masters();
    recompose();
    page_changed();
    if (m_page_view == PageView::Stack && screen())
        screen()->perform_layout();
}

void ComposerView::move_page_by(int delta) {
    if (delta == 0)
        return;
    long to = (long) m_page + delta;
    if (to < 0 || to >= (long) m_doc.pages.size())
        return;
    move_page_to((size_t) to, true);
}

void ComposerView::move_page_to(size_t index, bool record_undo) {
    if (index >= m_doc.pages.size() || index == m_page || m_doc.editing_master)
        return;
    if (record_undo)
        push_undo();
    m_doc.move_page(m_page, index);
    m_page = index;
    m_doc.sync_masters();                // a page that changed sides
    recompose();                         // page numbers follow the new order
    if (on_page_change)
        on_page_change();
    if (screen())
        screen()->redraw();
}

void ComposerView::set_page_hidden(bool hidden) {
    if (m_page >= m_doc.pages.size() || m_doc.pages[m_page].hidden == hidden)
        return;
    push_undo();
    m_doc.pages[m_page].hidden = hidden;
    if (on_page_change)
        on_page_change();
    if (screen())
        screen()->redraw();
}

/* ---- Master pages ---------------------------------------------------------- */

void ComposerView::sync_masters() {
    m_doc.sync_masters();
    /* Copies are made again: a selection can only hold overrides and the
     * page's own items, which keep their ids */
    m_sel.erase(std::remove_if(m_sel.begin(), m_sel.end(),
                               [&](ItemId id) { return !m_doc.find_item(id); }),
                m_sel.end());
    if (m_edit_story && !m_doc.find_story(m_edit_story))
        m_edit_story = 0;
}

ItemId ComposerView::master_copy_at(const Point &pt, size_t page) const {
    if (page >= m_doc.pages.size())
        return 0;
    const std::vector<Item> &items = m_doc.pages[page].items;
    for (auto i = items.rbegin(); i != items.rend(); ++i) {
        if (!i->master_copy() || !m_doc.item_visible(*i))
            continue;
        const Layer *l = m_doc.find_layer(m_doc.layer_of(*i));
        if (l && l->locked)
            continue;
        const Point lp = i->xf.inverse().apply(pt);
        const float tol = kPickPx / (zoom() * item_scale(i->xf));
        const float x0 = std::min(0.f, i->w), x1 = std::max(0.f, i->w);
        const float y0 = std::min(0.f, i->h), y1 = std::max(0.f, i->h);
        if (lp.x >= x0 - tol && lp.x <= x1 + tol && lp.y >= y0 - tol && lp.y <= y1 + tol)
            return i->id;
    }
    return 0;
}

bool ComposerView::frame_fillable(const Item &it) const {
    if (m_doc.item_editable(it))
        return true;
    if (m_doc.linked_editing())
        return false;                    // Edit Master Here: only the master's
    if (!it.master_copy() || !m_doc.item_visible(it))
        return false;
    const Layer *l = m_doc.find_layer(m_doc.layer_of(it));
    return !l || !l->locked;
}

void ComposerView::override_for_edit(ItemId frame) {
    size_t pg = 0;
    const Item *it = m_doc.find_item(frame, &pg);
    if (it && it->master_copy() && !it->linked)   // a linked one is the master's
        m_doc.override_master_items(pg, {frame});
}

const PageDoc &ComposerView::publication() const {
    if (!m_doc.editing_master && !m_doc.linked_editing())
        return m_doc;
    if (m_publication_version != m_version || !m_publication.pages.size()) {
        m_publication = m_doc;
        m_publication.end_master_edit();
        m_publication.end_linked_edit();
        m_publication_version = m_version;
    }
    return m_publication;
}

static void master_changed(ComposerView *v) {
    if (v->on_document_change)
        v->on_document_change();
    if (v->on_page_change)
        v->on_page_change();             // page icons show their masters
    if (v->screen())
        v->screen()->redraw();
}

MasterId ComposerView::new_master(const std::string &name, const std::string &prefix, bool spread,
                                  MasterId based_on) {
    if (!m_doc.master_layer() && m_doc.layers.size() >= kMaxLayers)
        return 0;                        // no room for the Master layer
    push_undo();
    const MasterId id = m_doc.add_master(name, prefix, spread, based_on);
    m_doc.sync_masters();                // a based-on master shows its parent
    recompose();
    master_changed(this);
    return id;
}

MasterId ComposerView::master_from_page(const std::string &name, const std::string &prefix,
                                        bool spread) {
    if (m_doc.editing_master || m_page >= m_doc.pages.size())
        return 0;
    if (!m_doc.master_layer() && m_doc.layers.size() >= kMaxLayers)
        return 0;
    size_t first = m_page, count = 1;
    if (spread && m_doc.setup.facing)
        spread_of(m_doc, m_page, first, count);
    end_placement(false);
    if (m_creating)
        finish_creation();
    push_undo();
    m_doc.end_linked_edit();
    const MasterId id = m_doc.add_master(name, prefix, count == 2);
    MasterPage *m = m_doc.find_master(id);
    const LayerId layer = m_doc.master_layer();
    if (!m)
        return 0;
    for (size_t k = 0; k < count; ++k) {
        Page &p = m_doc.pages[first + k];
        Page &side = m->pages[count == 2 ? k : 0];
        /* Everything on the page, its old master's copies too, as the
         * master's own items; the threads keep their ids */
        for (Item &it : p.items) {
            it.master_item = 0;
            it.overridden = false;
            it.layer = layer;
            side.items.push_back(std::move(it));
        }
        p.items.clear();
        p.master_hidden.clear();
        p.master = id;
    }
    m_doc.sync_masters();
    m_sel.clear();
    m_edit_story = 0;
    recompose();
    selection_changed();
    master_changed(this);
    return id;
}

void ComposerView::set_master_options(MasterId id, const MasterPage &opts) {
    MasterPage *m = m_doc.find_master(id);
    if (!m)
        return;
    push_undo();
    m = m_doc.find_master(id);
    m->name = opts.name.empty() ? m->name : opts.name;
    m->prefix = opts.prefix.empty() ? m->prefix : opts.prefix;
    /* Based on: not itself, nor one of its own descendants */
    MasterId parent = m_doc.find_master(opts.based_on) ? opts.based_on : 0;
    for (MasterId up = parent, steps = 0; up && steps < 64; ++steps) {
        if (up == id) {
            parent = 0;
            break;
        }
        const MasterPage *u = m_doc.find_master(up);
        up = u ? u->based_on : 0;
    }
    m->based_on = parent;
    m->own_margins = opts.own_margins;
    m->margin_top = opts.margin_top;
    m->margin_bottom = opts.margin_bottom;
    m->margin_inside = opts.margin_inside;
    m->margin_outside = opts.margin_outside;
    m->columns = std::clamp(opts.columns, 1, 20);
    m->gutter = std::max(0.f, opts.gutter);
    if (!m_doc.editing_master && !m_doc.linked_editing())
        sync_masters();                  // Edit Master Here syncs when it's done
    recompose();
    master_changed(this);
}

void ComposerView::delete_master(MasterId id, bool keep_items, MasterId replacement) {
    if (!m_doc.find_master(id))
        return;
    end_placement(false);
    if (m_creating)
        finish_creation();
    push_undo();
    if (m_doc.editing_master) {
        m_doc.end_master_edit();
        m_page = std::min(m_page_before_master, m_doc.pages.size() - 1);
        if (m_doc.find_layer(m_layer_before_master))
            m_doc.active_layer = m_layer_before_master;
    }
    m_doc.remove_master(id, keep_items, replacement);
    m_sel.clear();
    m_edit_story = 0;
    recompose();
    selection_changed();
    check_setup_change();
    master_changed(this);
}

void ComposerView::apply_master(MasterId id, const std::vector<size_t> &pages) {
    if (m_doc.editing_master || (id && !m_doc.find_master(id)))
        return;
    bool any = false;
    for (size_t i : pages)
        any = any || (i < m_doc.pages.size() && m_doc.pages[i].master != id);
    if (!any)
        return;
    push_undo();
    m_doc.end_linked_edit();             // its edits, into the master it had
    for (size_t i : pages)
        if (i < m_doc.pages.size() && m_doc.pages[i].master != id) {
            m_doc.pages[i].master = id;
            m_doc.pages[i].master_hidden.clear();
        }
    sync_masters();
    recompose();
    selection_changed();
    master_changed(this);
}

void ComposerView::set_default_master(MasterId id) {
    if ((id && !m_doc.find_master(id)) || m_doc.default_master == id)
        return;
    push_undo();
    m_doc.default_master = id;
    master_changed(this);
}

bool ComposerView::edit_master(MasterId id) {
    if (!m_doc.find_master(id))
        return false;
    if (m_doc.editing_master == id)
        return true;
    end_placement(false);
    if (m_creating)
        finish_creation();
    if (m_doc.linked_editing())
        finish_linked_edit();            // its own step: the master has its edits
    push_undo();
    if (!m_doc.editing_master) {
        m_page_before_master = m_page;
        m_layer_before_master = m_doc.active_layer;
    } else {
        m_doc.end_master_edit();
    }
    /* Revert goes back to here: this master's edits, not the last one's */
    m_mode_snapshot = m_doc;
    m_mode_snapshot_valid = true;
    m_mode_page = m_page_before_master;
    m_mode_layer = m_layer_before_master;
    m_doc.begin_master_edit(id);
    if (const LayerId ml = m_doc.ensure_master_layer())
        m_doc.active_layer = ml;         // a master's items live on the Master layer
    m_page = 0;
    m_sel.clear();
    m_edit_story = 0;
    recompose();
    page_changed();
    check_setup_change();                // the pasteboard: the master's pages
    master_changed(this);
    if (screen())
        screen()->perform_layout();
    return true;
}

void ComposerView::finish_master_edit() {
    if (m_doc.linked_editing())
        finish_linked_edit();
    if (!m_doc.editing_master)
        return;
    m_mode_snapshot_valid = false;
    end_placement(false);
    if (m_creating)
        finish_creation();
    push_undo();
    m_doc.end_master_edit();             // and every page that uses it follows
    if (m_doc.find_layer(m_layer_before_master))
        m_doc.active_layer = m_layer_before_master;
    m_page = std::min(m_page_before_master, m_doc.pages.size() - 1);
    m_sel.clear();
    m_edit_story = 0;
    recompose();
    page_changed();
    check_setup_change();
    master_changed(this);
    if (screen())
        screen()->perform_layout();
}

int ComposerView::margin_edge_at(const Point &pt, size_t page) const {
    if (page >= m_doc.pages.size())
        return -1;
    const PageSetup &s = m_doc.setup;
    const PageMargins pm = m_doc.page_margins(page);
    const float tol = kPickPx / zoom();
    const float l = pm.left, r = s.width - pm.right, t = pm.top, b = s.height - pm.bottom;
    const bool in_x = pt.x >= l - tol && pt.x <= r + tol;
    const bool in_y = pt.y >= t - tol && pt.y <= b + tol;
    if (in_x && std::fabs(pt.y - t) <= tol) return 0;
    if (in_x && std::fabs(pt.y - b) <= tol) return 1;
    if (in_y && std::fabs(pt.x - l) <= tol) return 2;
    if (in_y && std::fabs(pt.x - r) <= tol) return 3;
    return -1;
}

void ComposerView::margin_drag_to(const Point &pt) {
    MasterPage *m = m_doc.find_master(mode_master());
    if (!m)
        return;
    if (!m_margin_drag.saved) {
        push_undo();                     // one step for the whole drag
        m_margin_drag.saved = true;
        m = m_doc.find_master(mode_master());
        if (!m->own_margins) {           // start from Document Setup's
            const PageSetup &s = m_doc.setup;
            m->own_margins = true;
            m->margin_top = s.margin_top;
            m->margin_bottom = s.margin_bottom;
            m->margin_inside = s.margin_inside;
            m->margin_outside = s.margin_outside;
            m->columns = s.columns;
            m->gutter = s.gutter;
        }
    }
    const PageSetup &s = m_doc.setup;
    const PageMargins pm = m_doc.page_margins(m_margin_drag.page);
    const float kMin = 18.f;             // the live area keeps some room
    const bool verso = m_doc.is_verso(m_margin_drag.page);
    auto snap = [](float v) { return std::max(0.f, std::round(v)); };
    switch (m_margin_drag.edge) {
    case 0:
        m->margin_top = snap(std::min(pt.y, s.height - pm.bottom - kMin));
        break;
    case 1:
        m->margin_bottom = snap(std::min(s.height - pt.y, s.height - pm.top - kMin));
        break;
    case 2: {                            // left: outside on a left-hand page
        const float v = snap(std::min(pt.x, s.width - pm.right - kMin));
        (verso ? m->margin_outside : m->margin_inside) = v;
        break;
    }
    case 3: {
        const float v = snap(std::min(s.width - pt.x, s.width - pm.left - kMin));
        (verso ? m->margin_inside : m->margin_outside) = v;
        break;
    }
    default: break;
    }
    if (on_page_change)
        on_page_change();                // the status bar
    if (screen())
        screen()->redraw();
}

bool ComposerView::edit_master_here(ItemId pick) {
    if (m_doc.editing_master || m_page >= m_doc.pages.size() ||
        !m_doc.find_master(m_doc.pages[m_page].master))
        return false;
    end_placement(false);
    if (m_creating)
        finish_creation();
    if (m_doc.linked_editing() && m_doc.linked_page == m_page)
        return true;
    if (m_doc.linked_editing())
        finish_linked_edit();
    push_undo();
    m_mode_snapshot = m_doc;
    m_mode_snapshot_valid = true;
    m_mode_page = m_page;
    m_mode_layer = m_doc.active_layer;
    m_layer_before_linked = m_doc.active_layer;
    if (!m_doc.begin_linked_edit(m_page)) {
        m_mode_snapshot_valid = false;
        return false;
    }
    if (const LayerId ml = m_doc.ensure_master_layer())
        m_doc.active_layer = ml;         // new items join the master
    m_edit_story = 0;
    m_typing_on = false;
    m_sel.clear();
    if (const Item *it = pick ? m_doc.find_item(pick) : nullptr)
        if (m_doc.item_editable(*it))
            m_sel = with_groups({pick});
    recompose();
    selection_changed();                 // the mode bar
    master_changed(this);
    return true;
}

void ComposerView::finish_linked_edit() {
    if (!m_doc.linked_editing())
        return;
    end_placement(false);
    if (m_creating)
        finish_creation();
    push_undo();
    m_doc.end_linked_edit();             // into the master; every page follows
    if (m_doc.find_layer(m_layer_before_linked))
        m_doc.active_layer = m_layer_before_linked;
    m_mode_snapshot_valid = m_doc.editing_master != 0 && m_mode_snapshot_valid;
    m_sel.clear();
    m_edit_story = 0;
    m_typing_on = false;
    recompose();
    selection_changed();
    master_changed(this);
}

MasterId ComposerView::linked_master() const {
    if (!m_doc.linked_editing() || m_doc.linked_page >= m_doc.pages.size())
        return 0;
    return m_doc.pages[m_doc.linked_page].master;
}

MasterId ComposerView::mode_master() const {
    return m_doc.editing_master ? m_doc.editing_master : linked_master();
}

void ComposerView::revert_master_mode() {
    if (!can_revert_master_mode())
        return;
    end_placement(false);
    if (m_creating)
        finish_creation();
    push_undo();                         // Revert itself can be undone
    m_doc = m_mode_snapshot;
    m_mode_snapshot_valid = false;
    m_mode_snapshot = PageDoc();
    m_doc.end_master_edit();             // the snapshot predates the mode
    m_doc.end_linked_edit();
    m_page = std::min(m_mode_page, m_doc.pages.size() - 1);
    if (m_doc.find_layer(m_mode_layer))
        m_doc.active_layer = m_mode_layer;
    m_sel.clear();
    m_edit_story = 0;
    m_typing_on = false;
    recompose();
    page_changed();
    check_setup_change();
    master_changed(this);
    if (screen())
        screen()->perform_layout();
}

ItemId ComposerView::context_master_copy() const {
    if (m_doc.editing_master || m_doc.linked_editing())
        return 0;
    return master_copy_at(m_context_pt, m_page);
}

size_t ComposerView::master_use_count(MasterId id) const {
    const PageDoc &pub = publication();
    size_t n = 0;
    for (const Page &p : pub.pages)
        n += p.master == id;
    return n;
}

void ComposerView::replace_no_master(MasterId to, bool make_default) {
    if (m_doc.editing_master || !m_doc.find_master(to))
        return;
    bool any = make_default && m_doc.default_master != to;
    for (const Page &p : m_doc.pages)
        any = any || p.master == 0;
    if (!any)
        return;
    push_undo();
    m_doc.end_linked_edit();
    for (Page &p : m_doc.pages)
        if (p.master == 0) {
            p.master = to;
            p.master_hidden.clear();
        }
    if (make_default)
        m_doc.default_master = to;
    sync_masters();
    recompose();
    selection_changed();
    master_changed(this);
}

size_t ComposerView::master_pages_with_content(MasterId id) const {
    return publication().master_pages_with_content(id);
}

std::vector<size_t> ComposerView::parse_page_range(const std::string &text) const {
    std::vector<size_t> out;
    const size_t n = m_doc.pages.size();
    auto add = [&](size_t i) {
        if (i < n && std::find(out.begin(), out.end(), i) == out.end())
            out.push_back(i);
    };
    auto trim = [](std::string t) {
        while (!t.empty() && std::isspace((unsigned char) t.front())) t.erase(t.begin());
        while (!t.empty() && std::isspace((unsigned char) t.back())) t.pop_back();
        return t;
    };
    auto lower = [](std::string t) {
        for (char &c : t) c = (char) std::tolower((unsigned char) c);
        return t;
    };
    /* A page by its label ("iv", "A-3"), else by its position (1-based) */
    auto page_of = [&](const std::string &t, size_t &i) {
        for (size_t k = 0; k < n; ++k)
            if (m_doc.page_label(k) == t) {
                i = k;
                return true;
            }
        char *end = nullptr;
        const long v = std::strtol(t.c_str(), &end, 10);
        if (end && *end == 0 && v >= 1 && (size_t) v <= n) {
            i = (size_t) v - 1;
            return true;
        }
        return false;
    };
    size_t at = 0;
    while (at <= text.size()) {
        size_t comma = text.find(',', at);
        if (comma == std::string::npos)
            comma = text.size();
        const std::string tok = trim(text.substr(at, comma - at));
        at = comma + 1;
        if (tok.empty())
            continue;
        const std::string l = lower(tok);
        if (l == "all") {
            for (size_t i = 0; i < n; ++i) add(i);
        } else if (l == "even" || l == "odd") {
            for (size_t i = l == "even" ? 1 : 0; i < n; i += 2) add(i);
        } else {
            size_t a = 0, b = 0;
            const size_t dash = tok.find('-', 1);
            if (page_of(tok, a)) {
                add(a);
            } else if (dash != std::string::npos && page_of(trim(tok.substr(0, dash)), a) &&
                       page_of(trim(tok.substr(dash + 1)), b)) {
                if (a > b) std::swap(a, b);
                for (size_t i = a; i <= b; ++i) add(i);
            }
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

bool ComposerView::page_has_master_copies() const {
    for (const Item &it : items())
        if (it.master_copy())
            return true;
    return false;
}

bool ComposerView::page_has_overrides() const {
    if (m_page >= m_doc.pages.size() || m_doc.editing_master)
        return false;
    if (!m_doc.pages[m_page].master_hidden.empty())
        return true;
    for (const Item &it : items())
        if (it.master_item && it.overridden)
            return true;
    return false;
}

bool ComposerView::selection_has_overrides() const {
    for (ItemId id : m_sel)
        if (const Item *it = m_doc.find_item(id))
            if (it->master_item && it->overridden)
                return true;
    return false;
}

void ComposerView::override_all_master_items() {
    if (m_doc.linked_editing())
        return;                          // they're the master's, being edited
    if (!page_has_master_copies())
        return;
    push_undo();
    m_doc.override_master_items(m_page, {});
    recompose();
    master_changed(this);
}

void ComposerView::remove_local_overrides() {
    if (m_doc.editing_master)
        return;
    std::map<size_t, std::vector<ItemId>> by_page;
    for (ItemId id : m_sel) {
        size_t pg = 0;
        if (const Item *it = m_doc.find_item(id, &pg))
            if (it->master_item && it->overridden)
                by_page[pg].push_back(id);
    }
    if (by_page.empty()) {
        if (!page_has_overrides())
            return;
        by_page[m_page];                 // the whole page
    }
    push_undo();
    for (auto &kv : by_page)
        m_doc.remove_overrides(kv.first, kv.second);
    sync_masters();
    recompose();
    selection_changed();
    master_changed(this);
}

void ComposerView::detach_selection_from_master() {
    std::vector<ItemId> ids;
    for (ItemId id : m_sel)
        if (const Item *it = m_doc.find_item(id))
            if (it->master_item && it->overridden)
                ids.push_back(id);
    if (ids.empty())
        return;
    push_undo();
    m_doc.detach_master_items(ids);
    selection_changed();
    master_changed(this);
}

void ComposerView::set_section(size_t i, bool start, const Section &section) {
    if (m_doc.editing_master || i >= m_doc.pages.size())
        return;
    push_undo();
    m_doc.pages[i].section_start = start;
    m_doc.pages[i].section = section;
    recompose();                         // the markers show the new numbers
    master_changed(this);
}

/* ---- Text tool: model glue ---------------------------------------------- */

Story *ComposerView::edit_story() {
    StoryEntry *se = m_doc.find_story(m_edit_story);
    return se ? &se->story : nullptr;
}

const Story *ComposerView::edit_story() const {
    const StoryEntry *se = m_doc.find_story(m_edit_story);
    return se ? &se->story : nullptr;
}

const Composition *ComposerView::edit_comp() const {
    if (m_story_mode)
        return &m_story_comp;            // the caret moves through the column
    size_t i = m_doc.story_index(m_edit_story);
    return i < m_comp.size() ? &m_comp[i] : nullptr;
}

TextPos ComposerView::text_pos_at(const Point &pt) const {
    const StoryEntry *se = m_doc.find_story(m_edit_story);
    const Composition *c = edit_comp();
    if (!se || !c || se->thread.empty())
        return {};
    /* The block under the point, else the story's nearest block, measured
     * in each block's own space. */
    size_t best = 0;
    float best_d = INFINITY;
    Point best_l;
    for (size_t i = 0; i < se->thread.size(); ++i) {
        size_t ipage = 0;
        const Item *it = m_doc.find_item(se->thread[i], &ipage);
        if (!it)
            continue;
        const Point l = it->xf.inverse().apply(pt);
        const float dx = std::max({-l.x, 0.f, l.x - it->w});
        const float dy = std::max({-l.y, 0.f, l.y - it->h});
        /* A point is in one page's space. Frames on that page win. */
        const float d = dx * dx + dy * dy + (ipage == m_point_page ? 0.f : 1.0e6f);
        if (d < best_d) {
            best_d = d;
            best = i;
            best_l = l;
        }
    }
    return hit_test_frame(*c, se->story, best, best_l.x, best_l.y);
}

void ComposerView::place_caret(TextPos p, bool extend) {
    Story *s = edit_story();
    if (!s)
        return;
    m_caret = clamp(*s, p);
    if (!extend)
        m_anchor = m_caret;
    m_typing_on = false;
}

/* Typing changes one story's text. Its layout is all that moves: a story
 * depends only on its own frames, and its page markers on which pages
 * those are, which typing doesn't change. */
void ComposerView::after_edit() {
    Story *s = edit_story();
    if (s) {
        m_caret = clamp(*s, m_caret);
        m_anchor = clamp(*s, m_anchor);
    }
    m_goal_x = -1.f;
    if (s) {
        recompose_story(m_edit_story);
        if (m_story_mode) {
            m_story_follow = true;
            story_panel_relayout();      // the column may be longer
        } else {
            grow_to_fit(m_edit_story);
        }
    } else {
        recompose();
    }
    if (screen())
        screen()->redraw();
}

void ComposerView::grow_to_fit(StoryId story) {
    const size_t si = m_doc.story_index(story);
    if (si >= m_comp.size() || !m_comp[si].overset)
        return;
    const StoryEntry &se = m_doc.stories[si];
    if (se.thread.empty())
        return;
    size_t pg = 0;
    Item *it = m_doc.find_item(se.thread.back(), &pg);
    TextFrame *tf = it ? it->text_frame() : nullptr;
    if (!tf || !m_doc.item_editable(*it))
        return;
    /* How far down the page the block's foot can go, in its own space */
    const Point down = it->xf.apply_vector({0.f, 1.f});
    if (!(down.y > 1e-4f))
        return;                          // turned on its side or over: leave it
    const PageSetup ps = m_doc.setup_for(pg);
    const float top = it->xf.apply({0.f, 0.f}).y;
    const float foot = it->xf.apply({0.f, it->h}).y;
    const float margin = ps.height - ps.margin_bottom;
    const float limit_y = foot < margin - 0.01f ? margin : ps.height;
    const float limit_h = (limit_y - top) / down.y;
    if (!(limit_h > it->h + 0.01f))
        return;                          // already down to it: the overset shows
    const float was = it->h;
    it->h = limit_h;
    /* Measured set from the top, whatever the block's vertical alignment */
    const VAlign valign = tf->valign;
    tf->valign = VAlign::Top;
    recompose_story(story);
    tf->valign = valign;
    const Composition &c = m_comp[si];
    if (c.overset) {
        if (valign != VAlign::Top)
            recompose_story(story);
        defer_selection_changed();
        return;                          // as long as it goes; the rest is overset
    }
    /* Fits: down to the last line, its block's insets kept */
    const size_t last = se.thread.size() - 1;
    float first = 0, bottom = 0;
    bool any = false;
    for (const ComposedLine &ln : c.lines)
        if (ln.frame == last) {
            if (!any)
                first = ln.top;
            bottom = std::max(bottom, ln.top + ln.leading);
            any = true;
        }
    if (!any)
        return;
    const float need = tf->inset_top + (bottom - first) + tf->inset_bottom;
    it->h = std::min(limit_h, std::max(was, std::ceil(need * 4.f) / 4.f + 0.5f));
    recompose_story(story);
    if (m_comp[si].overset) {            // rounding: give it the room it had
        it->h = limit_h;
        recompose_story(story);
    }
    defer_selection_changed();           // the palette's H
}

void ComposerView::recompose_story(StoryId id) {
    const size_t si = m_doc.story_index(id);
    if (si == SIZE_MAX || m_comp.size() != m_doc.stories.size()) {
        recompose();
        return;
    }
    m_pending_stories.erase(si);
    const StoryEntry &se = m_doc.stories[si];
    m_comp[si] = compose_entry(se);
    if (m_story_mode)
        layout_story_view();
    if (on_recompose)
        on_recompose();
}

bool ComposerView::delete_selection(bool compose) {
    Story *s = edit_story();
    if (!s || !has_selection())
        return false;
    m_caret = erase(*s, m_anchor, m_caret);
    m_anchor = m_caret;
    if (compose)
        after_edit();
    return true;
}

void ComposerView::insert_string(const std::string &utf8, bool burst) {
    Story *s = edit_story();
    if (!s || utf8.empty())
        return;
    will_edit(burst);
    CharStyle st = m_typing_on ? m_typing : style_at(*s, m_caret);
    delete_selection(false);             // the insert composes, once
    m_caret = insert_text(*s, m_caret, utf8, st);
    m_anchor = m_caret;
    after_edit();
}

void ComposerView::move_caret_key(int key, int modifiers) {
    Story *s = edit_story();
    const Composition *c = edit_comp();
    if (!s || !c)
        return;
    bool extend = (modifiers & GLFW_MOD_SHIFT) != 0;
    bool cmd = (modifiers & SYSTEM_COMMAND_MOD) != 0;
    /* Option on the Mac, Ctrl elsewhere; either works on both. */
    bool word = (modifiers & (GLFW_MOD_ALT | GLFW_MOD_CONTROL)) != 0;
    TextPos p = m_caret;

    switch (key) {
    case GLFW_KEY_LEFT:  p = word ? prev_word(*s, p) : prev_grapheme(*s, p); break;
    case GLFW_KEY_RIGHT: p = word ? next_word(*s, p) : next_grapheme(*s, p); break;
    case GLFW_KEY_HOME:
    case GLFW_KEY_END: {
        if (cmd) {
            p = key == GLFW_KEY_HOME ? TextPos{} : story_end(*s);
            break;
        }
        Caret at = caret_at(*c, *s, m_caret);
        if (!at.valid())
            return;
        p = key == GLFW_KEY_HOME ? line_start(*c, at.line) : line_end(*c, *s, at.line);
        break;
    }
    case GLFW_KEY_UP:
    case GLFW_KEY_DOWN: {
        Caret at = caret_at(*c, *s, m_caret);
        if (!at.valid())
            return;
        if (m_goal_x < 0.f)
            m_goal_x = at.x;
        long target = (long) at.line + (key == GLFW_KEY_UP ? -1 : 1);
        if (target < 0 || target >= (long) c->lines.size())
            return;
        p = pos_at_x(*c, *s, (size_t) target, m_goal_x);
        break;
    }
    default: return;
    }
    if (key != GLFW_KEY_UP && key != GLFW_KEY_DOWN)
        m_goal_x = -1.f;
    m_caret = p;
    if (!extend)
        m_anchor = p;
    m_typing_on = false;
    m_burst_open = false;                // a caret move ends the typing run
    selection_changed();
    if (screen())
        screen()->redraw();
}

void ComposerView::toggle_style(int key) {
    Story *s = edit_story();
    if (!s || !has_selection())
        return;
    will_edit(false);                    // one step per restyle
    /* Like nmail: set when any part of the selection is unset, else clear. */
    if (key == GLFW_KEY_U) {
        bool all = true;
        restyle(*s, m_anchor, m_caret, [&](CharStyle &cs) { all &= cs.underline; });
        restyle(*s, m_anchor, m_caret, [want = !all](CharStyle &cs) { cs.underline = want; });
        recompose();
        selection_changed();
        if (screen())
            screen()->redraw();
        return;
    }
    auto on = key == GLFW_KEY_B ? +[](const CharStyle &cs) { return cs.bold; }
                               : +[](const CharStyle &cs) { return cs.italic; };
    bool all = true;
    restyle(*s, m_anchor, m_caret, [&](CharStyle &cs) { all &= on(cs); });
    const bool want = !all;
    restyle(*s, m_anchor, m_caret, [&](CharStyle &cs) {
        int weight = cs.bold ? 700 : 400;
        bool italic = cs.italic;
        std::string width;
        if (!cs.face.empty() && m_fonts->describe(cs.family, cs.face, weight, italic))
            width = FontLibrary::width_of(cs.face);
        if (key == GLFW_KEY_B)
            weight = want ? 700 : 400;
        else
            italic = want;
        std::string chosen;
        if (m_fonts->match(cs.family, weight, italic, width, &chosen)) {
            cs.face = chosen;
            int w = 400;
            bool it = false;
            if (m_fonts->describe(cs.family, chosen, w, it)) {
                cs.bold = w >= 600;
                cs.italic = it;
            }
        } else {
            if (key == GLFW_KEY_B) cs.bold = want; else cs.italic = want;
            cs.face.clear();
        }
    });
    recompose();
    selection_changed();
    if (screen())
        screen()->redraw();
}

/* ---- Keyboard ------------------------------------------------------------ */

void ComposerView::text_clipboard(int key) {
    Story *s = edit_story();
    GLFWwindow *win = screen() ? screen()->glfw_window() : nullptr;
    if (!s)
        return;
    switch (key) {
        case GLFW_KEY_C:
            if (has_selection() && win) {
                std::string t = copy_text(*s, m_anchor, m_caret);
                glfwSetClipboardString(win, t.c_str());
            }
            break;
        case GLFW_KEY_X:
            if (has_selection() && win) {
                will_edit(false);        // cut is its own step
                std::string t = copy_text(*s, m_anchor, m_caret);
                glfwSetClipboardString(win, t.c_str());
                delete_selection();
            }
            break;
        case GLFW_KEY_V:
            if (win)
                if (const char *cb = glfwGetClipboardString(win))
                    insert_string(cb, false);   // paste is its own step
            break;
    default: break;
    }
}

bool ComposerView::keyboard_event(int key, int, int action, int modifiers) {
    if (m_story_mode) {
        m_story_follow = true;           // the caret stays in view
        if (key == GLFW_KEY_ESCAPE) {    // lets go of the selection; Cancel is a button
            if (action == GLFW_PRESS && has_selection()) {
                m_caret = m_anchor = m_caret < m_anchor ? m_caret : m_anchor;
                if (screen())
                    screen()->redraw();
            }
            return true;
        }
        if ((key == GLFW_KEY_PAGE_UP || key == GLFW_KEY_PAGE_DOWN) &&
            (action == GLFW_PRESS || action == GLFW_REPEAT)) {
            /* A screenful up or down, the caret along */
            const Story *s = edit_story();
            const auto *panel = dynamic_cast<const ZoomScrollPanel *>(parent());
            const Caret at = s ? caret_at(m_story_comp, *s, m_caret) : Caret();
            const StorySeg *sg = at.valid() ? story_seg_of_line(at.line) : nullptr;
            if (s && panel && sg) {
                const float z = panel->zoom() > 0.0 ? (float) panel->zoom() : 1.f;
                const float step = (float) panel->height() / z * 0.9f;
                const Vector2f to(at.x + sg->x, (at.top + at.bottom) * 0.5f + sg->shift +
                                                    (key == GLFW_KEY_PAGE_UP ? -step : step));
                place_caret(story_pos_at(to), (modifiers & GLFW_MOD_SHIFT) != 0);
                m_burst_open = false;
                selection_changed();
                if (screen())
                    screen()->redraw();
            }
            return true;
        }
    }
    if (m_preview && !m_story_mode) {
        /* No edits; Escape leaves Preview. Menu shortcuts still work. */
        if (key != GLFW_KEY_ESCAPE)
            return false;
        if (action == GLFW_PRESS)
            set_preview(false);
        return true;
    }
    if (m_placing) {
        if (key == GLFW_KEY_ESCAPE) {
            if (action == GLFW_PRESS)
                end_placement(false);
            return true;
        }
        return false;
    }
    bool cmd = (modifiers & SYSTEM_COMMAND_MOD) != 0;
    if (!editing() && cmd && (key == GLFW_KEY_C || key == GLFW_KEY_X || key == GLFW_KEY_V)) {
        /* Items to and from the item clipboard */
        if (action == GLFW_PRESS) {
            if (key == GLFW_KEY_C) edit_copy();
            else if (key == GLFW_KEY_X) edit_cut();
            else if (modifiers & GLFW_MOD_ALT) replace_with_paste();   // Paste Into, as InDesign
            else edit_paste(nullptr, (modifiers & GLFW_MOD_SHIFT) ? PasteAs::Text : PasteAs::Normal);
        }
        return true;
    }
    if (!editing()) {
        if (m_tool == Tool::Pen && !cmd) {
            /* The pen's keys: Return or Esc ends a path, Delete takes back
             * a point (or removes the chosen one) */
            if ((action == GLFW_PRESS || action == GLFW_REPEAT) && pen_key(key))
                return true;
            if (action == GLFW_RELEASE && m_pen.active)
                return true;
        }
        if (key == GLFW_KEY_ESCAPE && master_mode() && !cmd) {
            /* Editing a master: Esc lets go of the selection, then is Done */
            if (action == GLFW_PRESS) {
                if (!m_sel.empty()) {
                    m_sel.clear();
                    selection_changed();
                    if (screen())
                        screen()->redraw();
                } else if (m_doc.linked_editing()) {
                    finish_linked_edit();
                } else {
                    finish_master_edit();
                }
            }
            return true;
        }
        /* Item tools: Delete, arrow-key nudges, PageMaker's Arrange keys. */
        if (m_tool == Tool::Text || m_sel.empty())
            return false;
        if (action != GLFW_PRESS && action != GLFW_REPEAT)
            return false;
        if (!cmd && (key == GLFW_KEY_DELETE || key == GLFW_KEY_BACKSPACE)) {
            delete_selection_items();
            return true;
        }
        if (cmd && (key == GLFW_KEY_B || key == GLFW_KEY_LEFT_BRACKET ||
                    key == GLFW_KEY_RIGHT_BRACKET)) {
            const bool shift = (modifiers & GLFW_MOD_SHIFT) != 0;
            Stack how = Stack::Front;
            if (key == GLFW_KEY_B || (key == GLFW_KEY_LEFT_BRACKET && shift))
                how = Stack::Back;
            else if (key == GLFW_KEY_LEFT_BRACKET)
                how = Stack::Backward;
            else if (key == GLFW_KEY_RIGHT_BRACKET && !shift)
                how = Stack::Forward;
            arrange(how);
            return true;
        }
        if (!cmd && (key == GLFW_KEY_LEFT || key == GLFW_KEY_RIGHT ||
                     key == GLFW_KEY_UP || key == GLFW_KEY_DOWN)) {
            /* A run of nudges is one undo step, like a run of typing. */
            const float step = (modifiers & GLFW_MOD_SHIFT) ? 10.f : 1.f;
            const float dx = key == GLFW_KEY_LEFT ? -step : key == GLFW_KEY_RIGHT ? step : 0.f;
            const float dy = key == GLFW_KEY_UP ? -step : key == GLFW_KEY_DOWN ? step : 0.f;
            will_edit(true);
            for (ItemId id : m_sel)
                if (Item *it = m_doc.find_item(id))
                    it->xf = Transform::translate(dx, dy) * it->xf;
            selection_changed();
            if (screen())
                screen()->redraw();
            return true;
        }
        return false;
    }
    /* Cmd/Ctrl with the arrows, Home and End is caret movement (by word,
     * to the story's ends), handled with the plain navigation keys. */
    const bool nav = key == GLFW_KEY_LEFT || key == GLFW_KEY_RIGHT ||
                     key == GLFW_KEY_HOME || key == GLFW_KEY_END;
    if (cmd && !nav) {
        switch (key) {
        case GLFW_KEY_A: case GLFW_KEY_C: case GLFW_KEY_X:
        case GLFW_KEY_V: case GLFW_KEY_B: case GLFW_KEY_I:
        case GLFW_KEY_ENTER: case GLFW_KEY_KP_ENTER:
            if (action != GLFW_PRESS)
                return true;             // swallow the release
            break;
        case GLFW_KEY_U:                 // underline; Snap to Guides outside
            if (!m_story_mode)
                return false;
            if (action != GLFW_PRESS)
                return true;             // swallow the release
            break;
        default:
            return false;                // app-level zoom shortcuts etc.
        }
        if (key == GLFW_KEY_C || key == GLFW_KEY_X || key == GLFW_KEY_V) {
            text_clipboard(key);
            return true;
        }
        Story *s = edit_story();
        switch (key) {
        case GLFW_KEY_A:
            if (modifiers & GLFW_MOD_SHIFT) {
                deselect_all();          // Cmd/Ctrl+Shift+A
                return true;
            }
            m_anchor = {};
            m_caret = story_end(*s);
            m_burst_open = false;
            if (screen()) screen()->redraw();
            return true;
        case GLFW_KEY_B: case GLFW_KEY_I: case GLFW_KEY_U:
            toggle_style(key);
            return true;
        case GLFW_KEY_ENTER: case GLFW_KEY_KP_ENTER:
            /* Cmd/Ctrl+Return: a frame break, the text goes on in the next
             * text block. */
            will_edit(true);
            delete_selection(false);
            insert_string("\x0C", true);
            return true;
        }
        return true;
    }

    switch (key) {
    case GLFW_KEY_BACKSPACE: case GLFW_KEY_DELETE:
    case GLFW_KEY_ENTER: case GLFW_KEY_KP_ENTER:
    case GLFW_KEY_TAB:
    case GLFW_KEY_LEFT: case GLFW_KEY_RIGHT:
    case GLFW_KEY_UP: case GLFW_KEY_DOWN:
    case GLFW_KEY_HOME: case GLFW_KEY_END:
    case GLFW_KEY_ESCAPE:
        break;
    default:
        return false;
    }
    if (action != GLFW_PRESS && action != GLFW_REPEAT)
        return true;                     // swallow the release of handled keys

    Story *s = edit_story();
    switch (key) {
    case GLFW_KEY_ESCAPE:
        m_burst_open = false;
        if (has_selection()) {
            m_caret = m_anchor = m_caret < m_anchor ? m_caret : m_anchor;
            if (screen()) screen()->redraw();
        } else {
            set_tool(Tool::Pointer);
        }
        return true;
    case GLFW_KEY_BACKSPACE:
        if (has_selection() || m_caret != TextPos{}) {
            will_edit(true);             // a run of deletes is one step
            if (!delete_selection()) {
                TextPos p = prev_grapheme(*s, m_caret);
                m_caret = erase(*s, p, m_caret);
                m_anchor = m_caret;
                after_edit();
            }
        }
        return true;
    case GLFW_KEY_DELETE:
        if (has_selection() || m_caret != story_end(*s)) {
            will_edit(true);
            if (!delete_selection()) {
                TextPos p = next_grapheme(*s, m_caret);
                erase(*s, m_caret, p);
                after_edit();
            }
        }
        return true;
    case GLFW_KEY_TAB:
        /* A tab; Shift+Tab a right-indent tab (to the right indent) */
        will_edit(true);
        delete_selection(false);
        insert_string((modifiers & GLFW_MOD_SHIFT) ? "\xEE\x80\x82" : "\t", true);
        return true;
    case GLFW_KEY_ENTER:
    case GLFW_KEY_KP_ENTER:
        will_edit(true);                 // Return joins the typing run
        delete_selection(false);         // the split composes
        if (modifiers & GLFW_MOD_SHIFT)
            insert_string("\xE2\x80\xA8", true);  // U+2028: break, same paragraph
        else {
            const size_t from = m_caret.para;
            const bool at_end = m_caret.byte >= para_length(s->paragraphs[from]);
            m_caret = split_paragraph(*s, m_caret);
            m_anchor = m_caret;
            /* Return at the end of a paragraph whose style names a next
             * style: the new paragraph is in that style */
            if (at_end)
                if (const StyleDef *d = m_doc.find_style(s->paragraphs[from].style.name);
                    d && !d->next.empty() && d->next != d->name)
                    if (const StyleDef *n = m_doc.find_style(d->next)) {
                        pagemade::apply_style(s->paragraphs[m_caret.para], *n, m_doc.char_styles);
                        m_typing_on = false;
                    }
            after_edit();
        }
        return true;
    default:
        move_caret_key(key, modifiers);
        return true;
    }
}

bool ComposerView::insert_at_caret(const std::string &utf8) {
    if (!editing())
        return false;
    insert_string(utf8, false);
    return true;
}

bool ComposerView::keyboard_character_event(unsigned int codepoint) {
    if (!editing() || codepoint < 32)
        return false;
    if (m_smart_quotes && (codepoint == '"' || codepoint == '\'')) {
        /* What precedes the text that replaces the selection. */
        const TextPos at = has_selection() ? (m_anchor < m_caret ? m_anchor : m_caret) : m_caret;
        codepoint = smart_quote(codepoint, char_before(*edit_story(), at));
    }
    char buf[5] = {0};
    if (codepoint < 0x80) {
        buf[0] = (char) codepoint;
    } else if (codepoint < 0x800) {
        buf[0] = (char) (0xC0 | (codepoint >> 6));
        buf[1] = (char) (0x80 | (codepoint & 0x3F));
    } else if (codepoint < 0x10000) {
        buf[0] = (char) (0xE0 | (codepoint >> 12));
        buf[1] = (char) (0x80 | ((codepoint >> 6) & 0x3F));
        buf[2] = (char) (0x80 | (codepoint & 0x3F));
    } else {
        buf[0] = (char) (0xF0 | (codepoint >> 18));
        buf[1] = (char) (0x80 | ((codepoint >> 12) & 0x3F));
        buf[2] = (char) (0x80 | ((codepoint >> 6) & 0x3F));
        buf[3] = (char) (0x80 | (codepoint & 0x3F));
    }
    insert_string(buf, true);            // typing coalesces into one step
    return true;
}

/* ---- Drawing ----------------------------------------------------------- */

void ComposerView::draw_page(NVGcontext *ctx, float px, size_t page) {
    const PageSetup &s = m_doc.setup;

    /* Classic PageMaker drop shadow: a solid offset slab. Print View's
     * sheet has its own; Preview's mask draws one round what shows. */
    if (!m_print_view && !m_preview) {
        nvgBeginPath(ctx);
        nvgRect(ctx, 4 * px, 4 * px, s.width, s.height);
        nvgFillColor(ctx, nvgRGBA(0, 0, 0, 110));
        nvgFill(ctx);
    }

    nvgBeginPath(ctx);
    nvgRect(ctx, 0, 0, s.width, s.height);
    nvgFillColor(ctx, nvgRGB(255, 255, 255));
    nvgFill(ctx);
    if (m_preview)
        return;                          // the paper alone, as it prints
    nvgStrokeWidth(ctx, px);
    nvgStrokeColor(ctx, nvgRGB(0, 0, 0));
    nvgStroke(ctx);

    if (!m_show_guides)
        return;
    /* Facing pages: a soft fold shade on the spine side (left of a
     * right-hand page, right of a left-hand page). Screen only. */
    const bool verso = m_doc.is_verso(page);
    if (s.facing) {
        const float fold = std::min(14.f, s.width * 0.04f);
        const float sx = verso ? s.width : 0.f;
        const float ex = verso ? s.width - fold : fold;
        nvgBeginPath(ctx);
        nvgRect(ctx, std::min(sx, ex), 0, fold, s.height);
        nvgFillPaint(ctx, nvgLinearGradient(ctx, sx, 0, ex, 0, nvgRGBA(0, 0, 0, 28),
                                            nvgRGBA(0, 0, 0, 0)));
        nvgFill(ctx);
    }
    /* The bleed: how far past the trim pictures and fills should run. A
     * facing spread has none at the spine, where the pages meet. */
    if (s.bleed > 0.f) {
        const float b = s.bleed, w = s.width, h = s.height;
        const bool spine = s.facing && m_page_view != PageView::One;
        nvgBeginPath(ctx);
        if (!spine) {
            nvgRect(ctx, -b, -b, w + 2 * b, h + 2 * b);
        } else if (verso) {      // open on the right
            nvgMoveTo(ctx, w, -b);
            nvgLineTo(ctx, -b, -b);
            nvgLineTo(ctx, -b, h + b);
            nvgLineTo(ctx, w, h + b);
        } else {                 // open on the left
            nvgMoveTo(ctx, 0, -b);
            nvgLineTo(ctx, w + b, -b);
            nvgLineTo(ctx, w + b, h + b);
            nvgLineTo(ctx, 0, h + b);
        }
        nvgStrokeWidth(ctx, px);
        nvgStrokeColor(ctx, nvgRGBA(220, 60, 60, 160));
        nvgStroke(ctx);
    }
    const PageMargins pm = m_doc.page_margins(page);   // the master's, or Document Setup's
    const float l = pm.left, t = pm.top;
    const float r = s.width - pm.right, b = s.height - pm.bottom;
    nvgBeginPath(ctx);
    nvgRect(ctx, l, t, r - l, b - t);
    nvgStrokeColor(ctx, kMarginGuide);
    nvgStroke(ctx);

    if (pm.columns > 1) {
        const float col = (r - l - pm.gutter * (pm.columns - 1)) / pm.columns;
        nvgBeginPath(ctx);
        for (int c = 1; c < pm.columns; ++c) {
            float x = l + c * col + (c - 1) * pm.gutter;
            nvgMoveTo(ctx, x, t);              nvgLineTo(ctx, x, b);
            nvgMoveTo(ctx, x + pm.gutter, t);  nvgLineTo(ctx, x + pm.gutter, b);
        }
        nvgStrokeColor(ctx, kColumnGuide);
        nvgStroke(ctx);
    }
}

void ComposerView::draw_text_overlays(NVGcontext *ctx, const Item &it, float px) {
    size_t ti = 0;
    const Composition *c = comp_of_frame(it.id, &ti);
    const StoryEntry *se = m_doc.story_of(it.id);
    if (!c || !se)
        return;
    const bool edited = se->id == m_edit_story;
    if (!m_show_loose_tight && !m_show_baselines && !edited)
        return;
    nvgSave(ctx);
    apply_transform(ctx, it.xf);
    const float lpx = px / item_scale(it.xf);

    for (const ComposedLine &l : c->lines) {
        const bool loose = m_strict_loose_tight ? l.word_loose : l.loose;
        const bool tight = m_strict_loose_tight ? l.word_tight : l.tight;
        if (l.frame != ti || !m_show_loose_tight || !(loose || tight))
            continue;
        nvgBeginPath(ctx);
        nvgRect(ctx, l.left, l.top, l.width, l.leading);
        nvgFillColor(ctx, tight ? nvgRGBA(255, 90, 90, 80) : nvgRGBA(255, 200, 0, 80));
        nvgFill(ctx);
    }
    if (m_show_baselines) {
        nvgBeginPath(ctx);
        for (const ComposedLine &l : c->lines)
            if (l.frame == ti) {
                nvgMoveTo(ctx, l.left, l.baseline);
                nvgLineTo(ctx, l.left + l.width, l.baseline);
            }
        nvgStrokeWidth(ctx, lpx);
        nvgStrokeColor(ctx, nvgRGBA(0, 170, 220, 160));
        nvgStroke(ctx);
    }

    /* The text selection is a translucent band over the type, so it shows
     * through shapes stacked above the block too. */
    if (edited && has_selection()) {
        TextPos lo = m_anchor, hi = m_caret;
        if (hi < lo)
            std::swap(lo, hi);
        /* One path, filled once: lines whose bands overlap (tight leading)
         * don't darken where they meet */
        nvgBeginPath(ctx);
        for (const ComposedLine &l : c->lines) {
            if (l.frame != ti || l.para < lo.para || l.para > hi.para)
                continue;
            uint32_t from = l.byte_start, to = l.byte_end;
            if (l.para == lo.para)
                from = std::max(from, lo.byte);
            if (l.para == hi.para)
                to = std::min(to, hi.byte);
            if (from > to)
                continue;
            const std::string t = paragraph_text(se->story.paragraphs[l.para]);
            float x0 = x_at(l, t, from);
            float x1 = x_at(l, t, to);
            if (from == to) {
                /* An empty line inside the selection still shows a stub. */
                if (l.para >= hi.para)
                    continue;
                x1 = x0 + 6.f;
            } else if (to == l.byte_end && l.para_end && l.para < hi.para) {
                x1 += 6.f;               // the paragraph mark is selected too
            }
            float top, bottom;
            line_band(l, top, bottom);
            nvgRect(ctx, x0, top, std::max(1.f, x1 - x0), bottom - top);
        }
        nvgFillColor(ctx, nvgRGBA(60, 120, 255, 90));
        nvgFill(ctx);
    } else if (edited && focused()) {
        Caret at = caret_at(*c, se->story, m_caret);   // invalid in overset text
        if (at.valid() && c->lines[at.line].frame == ti) {
            m_blink_wanted.store(true);
            if (caret_visible_now()) {
                const float w = std::max(lpx, 1.f / item_scale(it.xf));
                const float h = at.bottom - at.top;
                /* A faint dark halo, so it shows even over a middle grey */
                nvgBeginPath(ctx);
                nvgRect(ctx, at.x - lpx, at.top - lpx, lpx, h + 2.f * lpx);
                nvgRect(ctx, at.x + w, at.top - lpx, lpx, h + 2.f * lpx);
                nvgRect(ctx, at.x, at.top - lpx, w, lpx);
                nvgRect(ctx, at.x, at.bottom, w, lpx);
                nvgFillColor(ctx, nvgRGBA(0, 0, 0, 77));
                nvgFill(ctx);
                /* The bar inverts what is under it: white on dark, black
                 * on light. Edge pixels blend toward it by their coverage;
                 * the window's alpha is left alone. */
                nvgSave(ctx);
                nvgGlobalCompositeBlendFuncSeparate(ctx, NVG_ONE_MINUS_DST_COLOR, NVG_ONE_MINUS_SRC_ALPHA,
                                                    NVG_ZERO, NVG_ONE);
                nvgBeginPath(ctx);
                nvgRect(ctx, at.x, at.top, w, h);
                nvgFillColor(ctx, nvgRGB(255, 255, 255));
                nvgFill(ctx);
                nvgRestore(ctx);
            }
        }
    }
    nvgRestore(ctx);
}

namespace {

bool keep_item(const std::vector<ItemId> *which, bool only, ItemId id) {
    if (!which)
        return true;
    for (ItemId x : *which)
        if (x == id)
            return only;
    return !only;
}

} // namespace

void ComposerView::lifted_ids(std::vector<ItemId> &ids) const {
    ids.clear();
    if (m_placing) {
        ids = m_sel;
        return;
    }
    if (m_pointer_down && m_drag == Handle::Move && m_tool != Tool::Crop)
        for (const Item &it : m_drag_items)
            ids.push_back(it.id);
}

void ComposerView::adopt_moved_items() {
    std::vector<PageSlot> slots;
    float aw, ah;
    arrangement(page_gap(), m_doc, m_page, m_page_view, slots, aw, ah);
    if (slots.size() < 2)
        return;
    const float pw = m_doc.setup.width > 1.f ? m_doc.setup.width : 1.f;
    const float ph = m_doc.setup.height > 1.f ? m_doc.setup.height : 1.f;
    std::vector<ItemId> ids;
    for (const Item &o : m_drag_items)
        ids.push_back(o.id);
    /* A group changes page as one, by where its middle landed */
    std::map<uint32_t, Bounds> group_bounds;
    for (ItemId id : ids)
        if (const Item *it = m_doc.find_item(id))
            if (it->group)
                group_bounds[it->root_group()].add(item_bounds(*it));
    bool moved = false;
    for (ItemId id : ids) {
        size_t src = 0;
        Item *it = m_doc.find_item(id, &src);
        if (!it)
            continue;
        const Bounds b = it->group ? group_bounds[it->root_group()] : item_bounds(*it);
        if (b.empty())
            continue;
        float sx = 0.f, sy = 0.f;
        bool on_screen = false;
        for (const PageSlot &sl : slots)
            if (sl.index == src) {
                sx = sl.x;
                sy = sl.y;
                on_screen = true;
            }
        if (!on_screen)
            continue;
        const float cx = (b.x0 + b.x1) * 0.5f + sx;
        const float cy = (b.y0 + b.y1) * 0.5f + sy;
        size_t dest = src;
        float dx = 0.f, dy = 0.f;
        for (const PageSlot &sl : slots)
            if (cx >= sl.x && cy >= sl.y && cx <= sl.x + pw && cy <= sl.y + ph) {
                dest = sl.index;
                dx = sx - sl.x;
                dy = sy - sl.y;
                break;
            }
        if (dest == src)
            continue;
        const float e = it->xf.e, f = it->xf.f;
        it->xf.e = e + dx;
        it->xf.f = f + dy;
        if (m_doc.transfer_item(id, dest))
            moved = true;
        else {
            it->xf.e = e;
            it->xf.f = f;
        }
    }
    if (!moved)
        return;
    recompose();                         // a page number moved with its block
    if (m_drag_target) {
        size_t pg = m_page;
        if (m_doc.find_item(m_drag_target, &pg) && pg != m_page) {
            m_page = pg;
            if (on_page_change)
                on_page_change();
        }
    }
    selection_changed();
    if (screen())
        screen()->redraw();
}

void ComposerView::draw_linked_outlines(NVGcontext *ctx, float px, size_t page) {
    if (page >= m_doc.pages.size())
        return;
    nvgBeginPath(ctx);
    for (const Item &it : m_doc.pages[page].items) {
        if (!m_doc.item_editable(it) || !m_doc.item_visible(it) || is_selected(it.id))
            continue;
        const Point c[4] = {it.xf.apply(Point{0, 0}), it.xf.apply(Point{it.w, 0}),
                            it.xf.apply(Point{it.w, it.h}), it.xf.apply(Point{0, it.h})};
        nvgMoveTo(ctx, c[0].x, c[0].y);
        for (int k = 1; k < 4; ++k)
            nvgLineTo(ctx, c[k].x, c[k].y);
        nvgClosePath(ctx);
    }
    nvgStrokeColor(ctx, nvgRGBA(220, 140, 20, 200));
    nvgStrokeWidth(ctx, 1.f * px);
    nvgStroke(ctx);
}

void ComposerView::draw_chrome(NVGcontext *ctx, float px, size_t page,
                               const std::vector<ItemId> *which, bool only) {
    enum Tab { Empty, Plus, Overset };
    float lpx = px;
    auto tab = [&](float cx, float cy, Tab kind) {
        const float w = kTabWPx * lpx, h = kTabHPx * lpx;
        nvgBeginPath(ctx);
        nvgRoundedRect(ctx, cx - w * 0.5f, cy - h * 0.5f, w, h, 2 * lpx);
        nvgFillColor(ctx, nvgRGB(255, 255, 255));
        nvgFill(ctx);
        nvgStrokeWidth(ctx, lpx);
        nvgStrokeColor(ctx, nvgRGB(0, 0, 0));
        nvgStroke(ctx);
        if (kind == Plus) {
            nvgBeginPath(ctx);
            nvgMoveTo(ctx, cx - 3 * lpx, cy); nvgLineTo(ctx, cx + 3 * lpx, cy);
            nvgMoveTo(ctx, cx, cy - 3 * lpx); nvgLineTo(ctx, cx, cy + 3 * lpx);
            nvgStroke(ctx);
        } else if (kind == Overset) {
            nvgBeginPath(ctx);
            nvgMoveTo(ctx, cx - 4.5f * lpx, cy - 2.5f * lpx);
            nvgLineTo(ctx, cx + 4.5f * lpx, cy - 2.5f * lpx);
            nvgLineTo(ctx, cx, cy + 3 * lpx);
            nvgClosePath(ctx);
            nvgFillColor(ctx, kOversetRed);
            nvgFill(ctx);
        }
    };

    static const std::vector<Item> none;
    const std::vector<Item> &page_items =
        page < m_doc.pages.size() ? static_cast<const std::vector<Item> &>(m_doc.pages[page].items) : none;
    const bool boxed = selected_groups(page).count(kSelectionBox) != 0;
    for (const Item &it : page_items) {
        if (!keep_item(which, only, it.id) || !m_doc.item_visible(it))
            continue;
        const bool selected = is_selected(it.id) || text_handles_on(it);
        nvgSave(ctx);
        apply_transform(ctx, it.xf);
        lpx = px / item_scale(it.xf);
        nvgStrokeWidth(ctx, lpx);

        if (it.is_text()) {
            size_t ti = 0;
            const StoryEntry *se = m_doc.story_of(it.id, &ti);
            const size_t si = se ? m_doc.story_index(se->id) : SIZE_MAX;
            const bool overset = si < m_comp.size() && m_comp[si].overset;
            const bool last = se && ti + 1 == se->thread.size();

            nvgBeginPath(ctx);
            nvgRect(ctx, 0, 0, it.w, it.h);
            nvgStrokeColor(ctx, kBlockOutline);
            nvgStroke(ctx);

            /* PageMaker only shows windowshades on the selected block; the
             * overset arrow is shown regardless so a short story is obvious. */
            if (selected) {
                nvgBeginPath(ctx);
                nvgMoveTo(ctx, 0, 0);     nvgLineTo(ctx, it.w, 0);
                nvgMoveTo(ctx, 0, it.h);  nvgLineTo(ctx, it.w, it.h);
                nvgStrokeColor(ctx, nvgRGB(0, 0, 0));
                nvgStroke(ctx);
                tab(it.w * 0.5f, 0, ti == 0 ? Empty : Plus);
            }
            if (selected || (last && overset))
                tab(it.w * 0.5f, it.h, last ? (overset ? Overset : Empty) : Plus);
        }

        if (selected && !it.group && !boxed &&
            !(m_tool == Tool::Pen && is_path(it))) {   // a group's (or the selection's) box has corners; the pen shows points
            const float hs = kHandlePx * lpx;
            nvgBeginPath(ctx);
            std::vector<Point> corners;
            if (is_line(it))
                corners = {{0, 0}, {it.w, it.h}};
            else
                corners = {{0, 0}, {it.w, 0}, {0, it.h}, {it.w, it.h},
                           {0, it.h * 0.5f}, {it.w, it.h * 0.5f}};   // and the edges' middles
            if (!is_line(it) && !it.is_text()) {   // a text block's are its tabs
                corners.push_back({it.w * 0.5f, 0});
                corners.push_back({it.w * 0.5f, it.h});
            }
            for (const Point &c : corners)
                nvgRect(ctx, c.x - hs * 0.5f, c.y - hs * 0.5f, hs, hs);
            nvgFillColor(ctx, nvgRGB(0, 0, 0));
            nvgFill(ctx);
        }
        nvgRestore(ctx);
    }

    /* A selected group: its box, with the corner handles that resize it */
    if (!only) {
        for (const auto &g : selected_groups(page)) {
            const Bounds &b = g.second;
            nvgBeginPath(ctx);
            nvgRect(ctx, b.x0, b.y0, b.x1 - b.x0, b.y1 - b.y0);
            nvgStrokeWidth(ctx, px);
            nvgStrokeColor(ctx, nvgRGBA(60, 120, 255, 170));
            nvgStroke(ctx);
            const float hs = kHandlePx * px;
            nvgBeginPath(ctx);
            const float mx = (b.x0 + b.x1) * 0.5f, my = (b.y0 + b.y1) * 0.5f;
            for (const Point &c : {Point{b.x0, b.y0}, Point{b.x1, b.y0},
                                   Point{b.x0, b.y1}, Point{b.x1, b.y1},
                                   Point{mx, b.y0}, Point{mx, b.y1}, Point{b.x0, my}, Point{b.x1, my}})
                nvgRect(ctx, c.x - hs * 0.5f, c.y - hs * 0.5f, hs, hs);
            nvgFillColor(ctx, nvgRGB(0, 0, 0));
            nvgFill(ctx);
        }
    }

    if (!only)
        draw_pen(ctx, px, page);

    if (!only && m_marquee && page == m_page) {
        Bounds b;
        b.add(m_drag_start);
        b.add(m_marquee_end);
        nvgBeginPath(ctx);
        nvgRect(ctx, b.x0, b.y0, b.x1 - b.x0, b.y1 - b.y0);
        nvgFillColor(ctx, nvgRGBA(60, 120, 255, 30));
        nvgFill(ctx);
        nvgStrokeWidth(ctx, px);
        nvgStrokeColor(ctx, nvgRGBA(60, 120, 255, 200));
        nvgStroke(ctx);
    }
}

void ComposerView::set_image_store(ImageStore *images) {
    m_images = images;
    m_tex_gen = 0;                       // the next draw drops whatever was cached
}

void ComposerView::set_vector_store(VectorStore *vectors) {
    m_vectors = vectors;
}

void ComposerView::frame_size(const ImageMetadata &meta, size_t page, float &pw, float &ph) const {
    const PageSetup s = m_doc.setup_for(page);
    pw = image_print_points(meta.width_px, meta.ppi_x);
    ph = image_print_points(meta.height_px, meta.ppi_y);
    if (!(pw > 0.f)) pw = 36.f;
    if (!(ph > 0.f)) ph = 36.f;
    float left = 0.f, right = 0.f;
    page_side_margins(s, page, left, right);
    const float live_w = std::max(36.f, s.width - left - right);
    const float live_h = std::max(36.f, s.height - s.margin_top - s.margin_bottom);
    if (pw > live_w || ph > live_h) {
        const float scale = std::min(live_w / pw, live_h / ph);
        pw *= scale;
        ph *= scale;
    }
}

void ComposerView::place_frame(uint32_t asset, const ImageMetadata &meta,
                               size_t page, const Point *at) {
    if (page >= m_doc.pages.size())
        return;
    float pw, ph;
    frame_size(meta, page, pw, ph);
    const PageMargins pm = m_doc.page_margins(page);
    Item it;
    it.w = pw;
    it.h = ph;
    it.xf = at ? Transform::translate(at->x, at->y) : Transform::translate(pm.left, pm.top);
    m_last_column = false;
    if (m_fit_columns && pw > 0.f) {
        /* The column under the drop, as wide as it, and kept on the page
         * with its caption: moved up rather than past the bottom margin */
        const PageSetup &ps = m_doc.setup;
        float col_x, col_w, x;
        column_at(page, at ? &at->x : nullptr, col_x, col_w);
        fit_column(page, col_x, col_w, ph / pw, x, pw, ph);
        const float top = ps.margin_top;
        const float lowest = ps.height - ps.margin_bottom - ph - caption_depth();
        const float y = std::max(top, std::min(at ? at->y : top, lowest));
        it.w = pw;
        it.h = ph;
        it.xf = Transform::translate(x, y);
        m_last_column = true;
        m_last_col_x = col_x;
        m_last_col_w = col_w;
    }
    PlacedImage im;
    im.asset = asset;
    im.x = 0;
    im.y = 0;
    im.w = pw;
    im.h = ph;
    it.content = im;
    const ItemId id = m_doc.add_item(page, it);
    m_last_caption = 0;
    if (const Item *placed = m_doc.find_item(id))
        m_last_caption = add_caption(page, *placed);
    if (m_last_caption) {
        m_doc.group_items({id, m_last_caption});   // they move as one
        recompose();
    }
    if (page != m_page)
        show_page(page);
    m_sel = with_groups({id});
    m_edit_story = 0;
    if (m_tool != Tool::Pointer)
        set_tool(Tool::Pointer);
    else
        selection_changed();
    if (screen())
        screen()->redraw();
}

namespace {

std::string image_leaf_name(const std::string &path) {
    const size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

} // namespace

/* The space between a picture and its caption, points. */
static constexpr float kCaptionGap = 4.f;

/* A caption's own depth: two lines of the Caption style. */
float ComposerView::caption_block_height() const {
    float lead = 12.f;
    if (const StyleDef *def = m_doc.find_style("Caption"))
        lead = def->type.leading > 0.f ? def->type.leading : def->type.size * 1.2f;
    return std::ceil(lead * 2.f + 2.f);
}

float ComposerView::caption_depth() const {
    if (!m_caption_pictures)
        return 0.f;
    return kCaptionGap + caption_block_height();
}

void ComposerView::column_at(size_t page, const float *x, float &col_x, float &col_w) const {
    const PageSetup s = m_doc.setup_for(page);
    float left = 0.f, right = 0.f;
    page_side_margins(s, page, left, right);
    const int n = std::max(1, s.columns);
    const float live = std::max(1.f, s.width - left - right);
    const float gutter = n > 1 ? std::min(s.gutter, live / (float) (n - 1) * 0.5f) : 0.f;
    col_w = std::max(1.f, (live - gutter * (float) (n - 1)) / (float) n);
    int i = 0;
    if (x) {
        /* The column whose middle is nearest: a gutter or margin drop
         * goes to the column beside it */
        float best = INFINITY;
        for (int k = 0; k < n; ++k) {
            const float mid = left + (float) k * (col_w + gutter) + col_w * 0.5f;
            if (std::fabs(*x - mid) < best) {
                best = std::fabs(*x - mid);
                i = k;
            }
        }
    }
    col_x = left + (float) i * (col_w + gutter);
}

void ComposerView::fit_column(size_t page, float col_x, float col_w, float aspect,
                              float &x, float &w, float &h) const {
    const PageSetup s = m_doc.setup_for(page);
    const float live_h = std::max(36.f, s.height - s.margin_top - s.margin_bottom - caption_depth());
    w = col_w;
    h = col_w * aspect;
    if (h > live_h) {
        h = live_h;
        w = aspect > 0.f ? h / aspect : col_w;
    }
    x = col_x + (col_w - w) * 0.5f;
}

/* What a new caption says: the picture's file name without its extension,
 * something to type over; "Caption" for an empty frame. */
std::string ComposerView::caption_name(uint32_t asset) const {
    std::string text;
    if (const ImageAsset *a = m_doc.find_image(asset)) {
        text = a->name;
        const size_t dot = text.find_last_of('.');
        if (dot != std::string::npos && dot > 0)
            text.erase(dot);
    }
    return text.empty() ? "Caption" : text;
}

ItemId ComposerView::add_caption(size_t page, const Item &picture) {
    if (!m_caption_pictures)
        return 0;
    return make_caption(page, picture);
}

ItemId ComposerView::make_caption(size_t page, const Item &picture) {
    const PlacedImage *im = picture.image();
    if (!im || page >= m_doc.pages.size())
        return 0;
    const std::string text = caption_name(im->asset);
    Paragraph para;
    para.style.name = "Caption";
    para.runs.push_back(Run{m_default_type, text});
    if (const StyleDef *def = m_doc.find_style("Caption"))
        pagemade::apply_style(para, *def, m_doc.char_styles);
    para.style.leading_method = m_doc.setup.leading_method;      // the document's default
    Story story;
    story.paragraphs.push_back(std::move(para));
    const StoryId sid = m_doc.add_story(std::move(story));
    /* Two lines deep, the picture's width, just under it (in the
     * picture's own space, so a turned picture's caption turns with it) */
    return m_doc.add_text_frame(page, sid, picture.w, caption_block_height(),
                                picture.xf * Transform::translate(0.f, picture.h + kCaptionGap));
}

void ComposerView::fit_caption(ItemId caption, const Item &picture) {
    Item *c = caption ? m_doc.find_item(caption) : nullptr;
    if (!c || !c->is_text())
        return;
    c->w = picture.w;
    c->xf = picture.xf * Transform::translate(0.f, picture.h + kCaptionGap);
}

/* ---- Empty frames and replacing a frame's picture --------------------------- */

namespace {

/* `im` showing a picture of `meta`'s print proportions, filling a frame of
 * fw x fh: scaled to cover it, centered, the overflow cropped by the frame.
 * Opacity and border stay. */
PlacedImage fill_frame(PlacedImage im, uint32_t asset, float fw, float fh, const ImageMetadata &meta) {
    im.asset = asset;
    const float pw = image_print_points(meta.width_px, meta.ppi_x);
    const float ph = image_print_points(meta.height_px, meta.ppi_y);
    if (!(pw > 0.f) || !(ph > 0.f) || !(fw > 0.f) || !(fh > 0.f)) {
        im.x = im.y = 0.f;
        im.w = fw;
        im.h = fh;
        return im;
    }
    const float k = std::max(fw / pw, fh / ph);
    im.w = pw * k;
    im.h = ph * k;
    im.x = (fw - im.w) * 0.5f;
    im.y = (fh - im.h) * 0.5f;
    return im;
}

bool same_rect(const PlacedImage &a, const PlacedImage &b) {
    return std::fabs(a.x - b.x) < 1e-3f && std::fabs(a.y - b.y) < 1e-3f &&
           std::fabs(a.w - b.w) < 1e-3f && std::fabs(a.h - b.h) < 1e-3f;
}

} // namespace

void ComposerView::place_empty_frame() {
    if (m_preview || m_story_mode || m_page >= m_doc.pages.size() || !check_active_layer())
        return;
    /* 3 x 2.25 in, as a 72 ppi "picture": place_frame sizes it the way it
     * sizes a picture (a column wide with Fit to Columns) */
    ImageMetadata meta;
    meta.width_px = meta.stored_width_px = 216;
    meta.height_px = meta.stored_height_px = 162;
    meta.ppi_x = meta.ppi_y = 72.0;
    push_undo();
    place_frame(0, meta, m_page, nullptr);
    if (on_document_change)
        on_document_change();
}

bool ComposerView::place_layout(const LayoutTemplate &t, size_t page) {
    if (page >= m_doc.pages.size() || t.elements.empty() || !fit_layout(m_doc, t, page).ok() ||
        !check_active_layer())
        return false;
    push_undo();
    const LayoutPlacement placed = pagemade::place_layout(m_doc, m_vectors, t, page);
    if (placed.items.empty()) {
        undo();                          // nothing went down: no empty undo step
        if (on_note)
            on_note("the layout \"" + t.name + "\" has nothing that could be placed");
        return false;
    }
    recompose();
    if (page != m_page)
        show_page(page);
    std::vector<ItemId> here;
    for (ItemId id : placed.items) {
        size_t pg = 0;
        if (m_doc.find_item(id, &pg) && pg == m_page)
            here.push_back(id);
    }
    m_sel = with_groups(here);
    m_edit_story = 0;
    if (m_tool != Tool::Pointer)
        set_tool(Tool::Pointer);
    else
        selection_changed();
    if (on_note) {
        std::string note = "placed the layout \"" + t.name + "\"";
        if (placed.pages.size() > 1)
            note += " across the spread";
        if (!placed.skipped.empty())
            note += " (skipped " + placed.skipped.front() +
                    (placed.skipped.size() > 1 ? " and more" : "") + ")";
        on_note(note);
    }
    if (on_document_change)
        on_document_change();
    if (screen())
        screen()->redraw();
    return true;
}

ItemId ComposerView::picture_frame_at(size_t page, const Point &at) const {
    if (page >= m_doc.pages.size())
        return 0;
    const std::vector<Item> &items = m_doc.pages[page].items;
    for (auto i = items.rbegin(); i != items.rend(); ++i) {
        if (!i->is_image() || !frame_fillable(*i))
            continue;
        const Point l = i->xf.inverse().apply(at);
        if (l.x >= 0.f && l.x <= i->w && l.y >= 0.f && l.y <= i->h)
            return i->id;
    }
    return 0;
}

ItemId ComposerView::context_picture_frame() const {
    if (editing())
        return 0;
    const ItemId id = picture_frame_at(m_page, m_context_pt);
    return id && is_selected(id) ? id : 0;
}

/* The caption grouped with a picture frame, or 0. */
ItemId ComposerView::caption_of(ItemId frame) const {
    size_t page = 0;
    const Item *it = m_doc.find_item(frame, &page);
    if (!it || !it->group || page >= m_doc.pages.size())
        return 0;
    for (const Item &o : m_doc.pages[page].items)
        if (o.id != frame && o.group && o.root_group() == it->root_group() && o.is_text())
            return o.id;
    return 0;
}

/* The frame shows `asset` (of `meta`), filling it. A caption that still
 * reads as what the frame showed before takes the new picture's name; one
 * that was written over keeps its words. No undo step of its own. */
void ComposerView::refill_frame(ItemId frame, uint32_t asset, const ImageMetadata &meta) {
    Item *it = m_doc.find_item(frame);
    PlacedImage *im = it ? it->image() : nullptr;
    if (!im)
        return;
    const uint32_t old = im->asset;
    it->content = fill_frame(*im, asset, it->w, it->h, meta);
    const ItemId cap = caption_of(frame);
    StoryEntry *se = cap ? m_doc.story_of(cap) : nullptr;
    if (!se || se->story.paragraphs.size() != 1)
        return;
    Paragraph &para = se->story.paragraphs.front();
    std::string text;
    for (const Run &r : para.runs)
        text += r.text;
    if (!text.empty() && text != caption_name(old) && text != "Caption")
        return;
    CharStyle look = para.runs.empty() ? m_default_type : para.runs.front().style;
    para.runs.clear();
    para.runs.push_back(Run{look, caption_name(asset)});
    recompose();
}

/* ---- Add Caption ------------------------------------------------------- */

/* The shortest a picture may become to make room for its caption. */
static constexpr float kMinCaptionedPicture = 18.f;

ItemId ComposerView::add_caption_target() const {
    if (editing() || m_preview || m_story_mode)
        return 0;
    ItemId found = 0;
    for (ItemId id : m_sel) {
        const Item *it = m_doc.find_item(id);
        if (!it)
            continue;
        if (!it->image())
            return 0;                    // a caption already, or something else
        if (found)
            return 0;                    // two pictures: which one?
        found = id;
    }
    const Item *it = found ? m_doc.find_item(found) : nullptr;
    if (!it || !frame_fillable(*it) || caption_of(found) || !(it->w > 0.f) || !(it->h > 0.f))
        return 0;
    return found;
}

bool ComposerView::can_add_caption() const {
    const Item *it = m_doc.find_item(add_caption_target());
    return it && it->h - kCaptionGap - caption_block_height() >= kMinCaptionedPicture;
}

void ComposerView::add_picture_caption() {
    const ItemId target = add_caption_target();
    if (!target) {
        if (on_note)
            on_note("select one picture without a caption to add one");
        return;
    }
    if (!can_add_caption()) {
        if (on_note)
            on_note("the picture is too short to make room for a caption");
        return;
    }
    push_undo();
    override_for_edit(target);           // a master's picture becomes the page's
    size_t page = 0;
    Item *it = m_doc.find_item(target, &page);
    PlacedImage *im = it ? it->image() : nullptr;
    if (!im)
        return;
    /* The picture gives up the caption's depth at its bottom, so the two
     * fill the box the picture had */
    const float depth = kCaptionGap + caption_block_height();
    const float fw = it->w, oh = it->h, nh = oh - depth;
    const float tol = 0.01f;
    const bool covers = im->x <= tol && im->y <= tol && im->x + im->w >= fw - tol &&
                        im->y + im->h >= oh - tol;
    if (!im->asset) {
        im->x = im->y = 0.f;             // an empty frame: just its box
        im->w = fw;
        im->h = nh;
    } else if (covers) {
        /* Filled (cropped or not): the same scale, still filling, the crop
         * taken evenly from top and bottom */
        im->y = std::min(0.f, std::max(nh - im->h, im->y - depth * 0.5f));
    } else {
        /* Fitted inside: kept whole, smaller when it no longer fits */
        const float cx = im->x + im->w * 0.5f;
        if (im->h > nh) {
            const float k = nh / im->h;
            im->w *= k;
            im->h = nh;
            im->x = cx - im->w * 0.5f;
        }
        im->y = std::min(std::max(0.f, im->y - depth * 0.5f), nh - im->h);
    }
    it->h = nh;
    const LayerId layer = it->layer;
    const Item picture = *it;
    const ItemId cap = make_caption(page, picture);
    if (Item *c = cap ? m_doc.find_item(cap) : nullptr)
        c->layer = layer;                // with its picture, not the active layer
    if (cap)
        m_doc.group_items({target, cap});   // they move as one
    recompose();
    m_sel = with_groups({target});
    m_edit_story = 0;
    m_item_paste = false;
    selection_changed();
    if (on_document_change)
        on_document_change();
    if (on_note)
        on_note("added a caption below the picture");
    if (screen())
        screen()->redraw();
}

/* ---- Replace with Paste ------------------------------------------------ */

ItemId ComposerView::replace_paste_target() const {
    if (editing())
        return 0;
    ItemId found = 0;
    for (ItemId id : m_sel) {
        const Item *it = m_doc.find_item(id);
        if (!it || !(it->image() || it->vector()))
            continue;                    // a caption grouped with it, say
        if (found)
            return 0;                    // two graphics: which one?
        if (!frame_fillable(*it))
            return 0;
        found = id;
    }
    return found;
}

bool ComposerView::can_replace_with_paste() const {
    if (!replace_paste_target())
        return false;
    for (const Item &it : m_clip.items)
        if (m_item_paste && (it.image() || it.vector()))
            return true;
    for (const std::string &t : clipboard_types_cached())
        if (file_list_type(t) || picture_type(t) || svg_type(t))
            return true;
    return false;
}

void ComposerView::refill_with_picture(ItemId target, uint32_t asset, const ImageMetadata &meta) {
    Item *it = m_doc.find_item(target);
    if (!it)
        return;
    if (const PlacedVector *pv = it->vector()) {
        /* A drawing becomes a frame: same box, border and opacity */
        PlacedImage im;
        im.x = pv->x;
        im.y = pv->y;
        im.w = pv->w;
        im.h = pv->h;
        im.opacity = pv->opacity;
        im.stroke = pv->stroke;
        it->content = im;
    }
    m_load_failed.erase(asset);
    m_load_want.erase(asset);
    refill_frame(target, asset, meta);
}

void ComposerView::refill_with_drawing(ItemId target, const PlacedVector &pv) {
    Item *it = m_doc.find_item(target);
    if (!it)
        return;
    PlacedVector out = pv;
    if (const PlacedImage *im = it->image()) {
        out.opacity = im->opacity;
        out.stroke = im->stroke;
    } else if (const PlacedVector *old = it->vector()) {
        out.opacity = old->opacity;
        out.stroke = old->stroke;
    }
    /* Inside the box, whole, centered: a drawing is not cropped to fill */
    const float fw = std::fabs(it->w), fh = std::fabs(it->h);
    if (pv.w > 0.f && pv.h > 0.f && fw > 0.f && fh > 0.f) {
        const float k = std::min(fw / pv.w, fh / pv.h);
        out.w = pv.w * k;
        out.h = pv.h * k;
        out.x = (fw - out.w) * 0.5f;
        out.y = (fh - out.h) * 0.5f;
    } else {
        out.x = out.y = 0.f;
        out.w = fw;
        out.h = fh;
    }
    it->content = out;
}

void ComposerView::replace_done(ItemId target) {
    m_sel = with_groups({target});
    m_edit_story = 0;
    m_item_paste = false;
    selection_changed();
    if (on_document_change)
        on_document_change();
    if (screen())
        screen()->redraw();
}

bool ComposerView::replace_from_picture_bytes(ItemId target, std::string bytes, const std::string &name) {
    if (!m_images)
        return false;
    const uint32_t id = m_images->take_id();
    const uint64_t hash = image_bytes_hash((const uint8_t *) bytes.data(), bytes.size());
    const size_t size = bytes.size();
    ImageMetadata meta;
    std::string err;
    if (!m_images->add(id, std::vector<uint8_t>(bytes.begin(), bytes.end()), &meta, &err)) {
        if (on_note)
            on_note("the pasted picture couldn't be read" + (err.empty() ? std::string() : ": " + err));
        return false;
    }
    ImageAsset asset;
    asset.id = id;
    asset.name = name;
    asset.meta = meta;
    asset.source_size = size;
    asset.hash = hash;
    push_undo();
    override_for_edit(target);
    m_doc.add_image(std::move(asset));
    refill_with_picture(target, id, meta);
    replace_done(target);
    return true;
}

bool ComposerView::replace_from_graphic_bytes(ItemId target, std::vector<uint8_t> bytes,
                                              const std::string &name, const std::string &source,
                                              bool paste) {
    size_t page = 0;
    if (!m_vectors || !m_doc.find_item(target, &page))
        return false;
    /* Placed as a paste would place it, then moved into the target: one
     * undo step, taken back whole if it isn't one graphic */
    static const char run = 0;
    set_undo_merge(&run);
    push_undo();
    const VectorPlacement placed = place_svg_bytes(m_doc, *m_vectors, std::move(bytes), name, source, page,
                                                   nullptr, m_images, SvgPaste::Drawing, m_fonts, paste);
    std::string why;
    const Item *made = placed.ok && placed.items.size() == 1 ? m_doc.find_item(placed.items.front()) : nullptr;
    if (!placed.ok)
        why = placed.error.empty() ? std::string("couldn't read the graphic") : placed.error;
    else if (!made || !(made->image() || made->vector()))
        why = "the clipboard holds more than one graphic (paste it, then replace with one piece)";
    if (!why.empty()) {
        set_undo_merge(nullptr);
        revert_run(&run);
        if (on_note)
            on_note(why);
        return false;
    }
    const ItemId temp = made->id;
    if (const PlacedImage *im = made->image()) {
        const uint32_t asset = im->asset;
        const ImageAsset *a = m_doc.find_image(asset);
        const ImageMetadata meta = a ? a->meta : ImageMetadata();
        m_doc.remove_item(temp);
        override_for_edit(target);
        refill_with_picture(target, asset, meta);
    } else {
        const PlacedVector pv = *made->vector();
        m_doc.remove_item(temp);
        override_for_edit(target);
        refill_with_drawing(target, pv);
    }
    set_undo_merge(nullptr);
    break_undo_run();
    if (!placed.note.empty() && on_note)
        on_note(placed.note);
    replace_done(target);
    return true;
}

void ComposerView::replace_with_paste() {
    const ItemId target = replace_paste_target();
    GLFWwindow *win = screen() ? screen()->glfw_window() : nullptr;
    if (!target) {
        if (on_note)
            on_note("select one picture or drawing to replace");
        return;
    }
    if (!win)
        return;
    const std::string now = clipboard_now(win);
    m_cb_cache_time = -1e9;
    /* A picture or drawing copied here: its asset as it is */
    if (m_item_paste && !m_clip.items.empty() && now == m_cb_at_copy) {
        const Item *src = nullptr;
        for (const Item &it : m_clip.items)
            if (it.image() || it.vector()) {
                if (src) {
                    src = nullptr;       // two: not one to use
                    break;
                }
                src = &it;
            }
        if (src && src->image() && src->image()->asset) {
            const uint32_t asset = src->image()->asset;
            if (!m_doc.find_image(asset))
                for (const ImageAsset &a : m_clip.assets)
                    if (a.id == asset)
                        m_doc.add_image(a);   // copied from another publication
            if (const ImageAsset *a = m_doc.find_image(asset)) {
                const ImageMetadata meta = a->meta;
                push_undo();
                override_for_edit(target);
                refill_with_picture(target, asset, meta);
                replace_done(target);
                return;
            }
        } else if (src && src->vector() && m_doc.find_vector(src->vector()->asset)) {
            const PlacedVector pv = *src->vector();
            push_undo();
            override_for_edit(target);
            refill_with_drawing(target, pv);
            replace_done(target);
            return;
        }
    }
    const std::vector<std::string> types = nanogui::clipboard_types(win, 300);
    /* A copied file: the first one that is a picture or a graphic */
    for (const std::string &t : types) {
        if (!file_list_type(t))
            continue;
        const std::vector<std::string> paths = placeable_paths(nanogui::read_clipboard_type(win, t), nullptr);
        if (paths.empty())
            continue;
        const std::string &path = paths.front();
        const std::string name = nanogui::fs::filename(path);
        std::string ext = nanogui::fs::extension(path);
        if (!ext.empty() && ext[0] == '.')
            ext.erase(0, 1);
        for (char &c : ext)
            c = (char) std::tolower((unsigned char) c);
        std::vector<uint8_t> bytes;
        std::string err;
        if (image_extension_supported(ext)) {
            if (temp_path(path)) {       // gone when its program quits: embedded
                if (read_file(path, &bytes, &err))
                    replace_from_picture_bytes(target, std::string(bytes.begin(), bytes.end()), name);
                else if (on_note)
                    on_note("couldn't read " + name + ": " + err);
                return;
            }
            /* Linked, read off the UI thread. A drawing becomes an empty
             * frame first, in the same undo step. */
            static const char run = 0;
            set_undo_merge(&run);
            if (const Item *it = m_doc.find_item(target); it && it->vector()) {
                push_undo();
                override_for_edit(target);
                Item *w = m_doc.find_item(target);
                const PlacedVector pv = *w->vector();
                PlacedImage im;
                im.x = pv.x;
                im.y = pv.y;
                im.w = pv.w;
                im.h = pv.h;
                im.opacity = pv.opacity;
                im.stroke = pv.stroke;
                w->content = im;
            }
            replace_picture_file(target, path, [this, name](const std::string &error) {
                if (!on_note)
                    return;
                on_note(error.empty() ? "replaced with " + name : name + " couldn't be read: " + error);
            });
            set_undo_merge(nullptr);
            break_undo_run();
            return;
        }
        if (!read_file(path, &bytes, &err)) {
            if (on_note)
                on_note("couldn't read " + name + ": " + err);
            return;
        }
        replace_from_graphic_bytes(target, std::move(bytes), name, temp_path(path) ? "" : file_uri(path), false);
        return;
    }
    /* An SVG: a drawing, or the one picture it carries */
    for (const std::string &t : types) {
        if (!svg_type(t))
            continue;
        const std::string svg = nanogui::read_clipboard_type(win, t);
        if (svg.empty())
            continue;
        replace_from_graphic_bytes(target, std::vector<uint8_t>(svg.begin(), svg.end()), "graphic.svg", "",
                                   true);
        return;
    }
    /* A picture's bytes */
    for (const PictureType &pt : kPictureTypes) {
        if (std::find(types.begin(), types.end(), pt.mime) == types.end())
            continue;
        std::string bytes = nanogui::read_clipboard_type(win, pt.mime);
        if (bytes.empty())
            continue;
        replace_from_picture_bytes(target, std::move(bytes), pt.name);
        return;
    }
    if (on_note)
        on_note("the clipboard holds no picture or drawing to replace with");
}

bool ComposerView::replace_picture(ItemId frame, uint32_t asset) {
    const ImageAsset *a = m_doc.find_image(asset);
    const Item *it = m_doc.find_item(frame);
    if (!a || !it || !it->image() || !frame_fillable(*it))
        return false;
    const ImageMetadata meta = a->meta;
    m_load_failed.erase(asset);
    m_load_want.erase(asset);
    push_undo();
    override_for_edit(frame);            // a master's frame becomes the page's
    refill_frame(frame, asset, meta);
    m_sel = with_groups({frame});
    m_edit_story = 0;
    selection_changed();
    if (on_document_change)
        on_document_change();
    if (screen())
        screen()->redraw();
    return true;
}

void ComposerView::replace_picture_file(ItemId frame, const std::string &path,
                                        std::function<void(const std::string &error)> done,
                                        Vector2i px_hint) {
    const Item *it = m_doc.find_item(frame);
    if (!it || !it->image() || !frame_fillable(*it)) {
        if (done) done("that frame can't be changed");
        return;
    }
    if (!m_images) {
        if (done) done("pictures aren't available");
        return;
    }
    /* As place_image_file: the id is taken now and never given back; a
     * link at the hinted size goes in at once, and the header is read on
     * a background thread */
    const uint32_t id = m_images->take_id();
    ImageMetadata guess;
    const bool hinted = px_hint.x() > 0 && px_hint.y() > 0;
    guess.width_px = guess.stored_width_px = hinted ? px_hint.x() : 108;
    guess.height_px = guess.stored_height_px = hinted ? px_hint.y() : 108;
    m_images->add_link(id, path, guess);
    ImageAsset asset;
    asset.id = id;
    asset.name = image_leaf_name(path);
    asset.source = file_uri(path);
    asset.meta = guess;
    push_undo();
    override_for_edit(frame);
    m_doc.add_image(std::move(asset));
    refill_frame(frame, id, guess);
    Probing probing;
    probing.item = frame;
    probing.replace = true;
    if (const Item *now = m_doc.find_item(frame)) {
        probing.w = now->w;
        probing.h = now->h;
        probing.picture = *now->image();
    }
    m_probing[id] = probing;
    m_sel = with_groups({frame});
    m_edit_story = 0;
    selection_changed();
    if (on_document_change)
        on_document_change();
    if (screen())
        screen()->redraw();

    auto gate = m_load_gate;
    ComposerView *view = this;
    const uint64_t epoch = m_doc_epoch;
    importer().post([gate, view, epoch, path, id, done]() {
        auto held = std::make_shared<ImageImport>(probe_image_file(path));
        async([gate, view, epoch, id, done, held]() {
            if (!gate->open || epoch != view->m_doc_epoch)
                return;
            view->finish_probe(id, *held, done);
        });
    });
}

bool ComposerView::commit_import(uint32_t id, const std::string &path, ImageImport imported,
                                 size_t page, bool place, const Point *at, std::string *error) {
    if (!m_images) {
        if (error) *error = "pictures aren't available";
        return false;
    }
    if (!imported.ok) {
        if (error) *error = imported.error.empty() ? "couldn't read the picture" : imported.error;
        return false;
    }
    ImageMetadata meta = imported.meta;
    if (!imported.bytes.empty()) {
        if (!m_images->add(id, std::move(imported.bytes), &meta, error))
            return false;
        m_images->set_path(id, path);
    } else {
        m_images->add_link(id, path, meta);
    }
    ImageAsset asset;
    asset.id = id;
    asset.name = image_leaf_name(path);
    asset.source = file_uri(path);
    asset.meta = meta;
    asset.source_size = imported.stamp.size;
    asset.source_mtime = imported.stamp.mtime;
    asset.hash = imported.stamp.hash;
    push_undo();
    m_doc.add_image(std::move(asset));
    if (place)
        place_frame(id, meta, page, at);
    if (on_document_change)
        on_document_change();
    return true;
}

bool ComposerView::place_file(const std::string &path, std::string *error) {
    std::vector<uint8_t> bytes;
    if (!read_file_bytes(path, &bytes)) {
        if (error)
            *error = "couldn't read the file";
        return false;
    }
    if (image_loader().match(bytes.data(), bytes.size()))
        return place_image_file(path, error);
    if (!vector_loader().match(bytes.data(), bytes.size())) {
        if (error)
            *error = "the file isn't a picture or an SVG";
        return false;
    }
    if (!m_doc.active_layer_editable()) {
        if (error)
            *error = "the active layer is hidden or locked";
        return false;
    }
    if (!m_vectors) {
        if (error)
            *error = "graphics aren't available";
        return false;
    }
    std::string err;
    VectorScene scene;
    if (!vector_loader().decode(bytes.data(), bytes.size(), &scene, &err)) {
        if (error)
            *error = err.empty() ? "couldn't read the SVG" : err;
        return false;
    }
    push_undo();
    const VectorPlacement placed = place_svg_bytes(m_doc, *m_vectors, std::move(bytes),
                                                   image_leaf_name(path), file_uri(path),
                                                   m_page, nullptr, m_images);
    if (!placed.ok) {
        undo();
        if (error)
            *error = placed.error;
        return false;
    }
    m_sel = with_groups({placed.item});
    m_edit_story = 0;
    if (m_tool != Tool::Pointer)
        set_tool(Tool::Pointer);
    else
        selection_changed();
    if (on_note)
        on_note(placed.note);
    if (on_document_change)
        on_document_change();
    if (screen())
        screen()->redraw();
    return true;
}

void ComposerView::place_file(const std::string &path, size_t page, const Point *at,
                              std::function<void(const std::string &, const std::string &)> done) {
    if (!check_active_layer())
        return;
    if (page >= m_doc.pages.size())
        page = m_page;
    auto gate = m_load_gate;
    ComposerView *view = this;
    const uint64_t epoch = m_doc_epoch;
    const bool has_at = at != nullptr;
    const Point drop = at ? *at : Point{};
    importer().post([gate, view, epoch, path, page, has_at, drop, done]() {
        std::vector<uint8_t> prefix = read_file_prefix(path, 64 * 1024);
        bool image = image_loader().match(prefix.data(), prefix.size());
        bool svg = !image && vector_loader().match(prefix.data(), prefix.size());
        auto bytes = std::make_shared<std::vector<uint8_t>>();
        std::string err;
        int pages = 1;
        if (!image) {
            svg = false;
            if (!read_file_bytes(path, bytes.get()))
                err = "couldn't read the file";
            else if (image_loader().match(bytes->data(), bytes->size()))
                image = true;
            else if (vector_loader().match(bytes->data(), bytes->size()))
                svg = true;
            else
                err = "the file isn't a picture or an SVG";
            if (svg)
                pages = vector_loader().page_count(bytes->data(), bytes->size());
        }
        async([gate, view, epoch, path, page, has_at, drop, done, image, svg, bytes, err, pages]() {
            if (!gate->open || epoch != view->m_doc_epoch)
                return;
            if (image) {
                view->place_image_file(path, page, has_at ? &drop : nullptr,
                                       [done](const std::string &e) {
                    if (done)
                        done(e, std::string());
                });
                return;
            }
            if (!svg || !view->m_vectors) {
                if (done)
                    done(!view->m_vectors && err.empty() ? "graphics aren't available" : err, "");
                return;
            }
            /* Placed once the page is known; the document may have closed
             * while the page was being chosen */
            auto place = [gate, view, epoch, path, page, has_at, drop, done, bytes](int pdf_page) {
                if (!gate->open || epoch != view->m_doc_epoch || !view->m_vectors)
                    return;
                if (page >= view->m_doc.pages.size() || !view->check_active_layer())
                    return;
                view->place_vector_bytes(*bytes, path, page, has_at ? &drop : nullptr, pdf_page, done);
            };
            if (pages > 1 && view->on_choose_page)
                view->on_choose_page(image_leaf_name(path), pages, place);
            else
                place(0);
        });
    });
}

void ComposerView::place_vector_bytes(const std::vector<uint8_t> &bytes, const std::string &path,
                                      size_t page, const Point *at, int pdf_page,
                                      const std::function<void(const std::string &, const std::string &)> &done) {
    push_undo();
    const VectorPlacement placed =
        place_svg_bytes(m_doc, *m_vectors, std::vector<uint8_t>(bytes), image_leaf_name(path),
                        file_uri(path), page, at, m_images, SvgPaste::Drawing, nullptr, false, pdf_page);
    if (!placed.ok) {
        undo();
        if (done)
            done(placed.error, "");
        return;
    }
    if (page != m_page)
        show_page(page);
    m_sel = with_groups({placed.item});
    m_edit_story = 0;
    if (m_tool != Tool::Pointer)
        set_tool(Tool::Pointer);
    else
        selection_changed();
    if (on_document_change)
        on_document_change();
    if (screen())
        screen()->redraw();
    if (done)
        done("", placed.note);
}

bool ComposerView::place_image_file(const std::string &path, std::string *error) {
    if (!m_doc.active_layer_editable()) {
        if (error) *error = "the active layer is hidden or locked";
        return false;
    }
    if (!m_images) {
        if (error) *error = "pictures aren't available";
        return false;
    }
    /* Taken before the read, and not given back: undo must not hand this
     * id to a later picture while a redo still names it. */
    const uint32_t id = m_images->take_id();
    return commit_import(id, path, read_image_import(path), m_page, true, nullptr, error);
}

void ComposerView::place_image_file(const std::string &path, size_t page, const Point *at,
                                    std::function<void(const std::string &error)> done,
                                    Vector2i px_hint) {
    if (!check_active_layer()) {
        if (done) done(std::string());   // said already, in the status bar
        return;
    }
    if (!m_images) {
        if (done) done("pictures aren't available");
        return;
    }
    if (page >= m_doc.pages.size())
        page = m_page;
    /* Taken now and never given back (see the other form) */
    const uint32_t id = m_images->take_id();

    /* The stand-in: a link not yet read, at the hinted size (or an inch and
     * a half square), placed as one undo step */
    ImageMetadata guess;
    const bool hinted = px_hint.x() > 0 && px_hint.y() > 0;
    guess.width_px = guess.stored_width_px = hinted ? px_hint.x() : 108;
    guess.height_px = guess.stored_height_px = hinted ? px_hint.y() : 108;
    m_images->add_link(id, path, guess);
    ImageAsset asset;
    asset.id = id;
    asset.name = image_leaf_name(path);
    asset.source = file_uri(path);
    asset.meta = guess;
    push_undo();
    m_doc.add_image(std::move(asset));
    place_frame(id, guess, page, at);
    Probing probing;
    probing.caption = m_last_caption;
    probing.column = m_last_column;
    probing.col_x = m_last_col_x;
    probing.col_w = m_last_col_w;
    if (!m_sel.empty())
        if (const Item *it = m_doc.find_item(m_sel.front())) {
            probing.item = it->id;
            probing.w = it->w;
            probing.h = it->h;
        }
    m_probing[id] = probing;
    if (on_document_change)
        on_document_change();

    auto gate = m_load_gate;
    ComposerView *view = this;
    const uint64_t epoch = m_doc_epoch;
    importer().post([gate, view, epoch, path, id, done]() {
        auto held = std::make_shared<ImageImport>(probe_image_file(path));
        async([gate, view, epoch, id, done, held]() {
            if (!gate->open || epoch != view->m_doc_epoch)
                return;                  // the view, or its document, is gone
            view->finish_probe(id, *held, done);
        });
    });
}

void ComposerView::finish_probe(uint32_t id, const ImageImport &imported,
                                const std::function<void(const std::string &)> &done) {
    auto pending = m_probing.find(id);
    if (pending == m_probing.end())
        return;
    const Probing probing = pending->second;
    m_probing.erase(pending);
    ImageAsset *asset = m_doc.find_image(id);
    if (!asset) {                        // undone before the header came back
        if (done)
            done(std::string());
        return;
    }
    if (!imported.ok) {
        note_load_failed(id);            // the frame shows the missing picture
        if (screen())
            screen()->redraw();
        if (done)
            done(imported.error.empty() ? "couldn't read the picture" : imported.error);
        return;
    }

    /* The real metadata, part of the placement's undo step */
    asset->meta = imported.meta;
    asset->source_size = imported.stamp.size;
    asset->source_mtime = imported.stamp.mtime;
    if (!m_images->is_loaded(id))
        m_images->add_link(id, m_images->path_of(id), imported.meta);

    /* The frame takes the print size, unless it was resized meanwhile. A
     * replaced picture is refitted to its frame instead, unless it was
     * moved or the frame resized. */
    size_t page = 0;
    Item *it = probing.item ? m_doc.find_item(probing.item, &page) : nullptr;
    if (probing.replace) {
        if (it && it->image() && it->image()->asset == id && same_rect(*it->image(), probing.picture) &&
            std::fabs(it->w - probing.w) < 1e-3f && std::fabs(it->h - probing.h) < 1e-3f) {
            it->content = fill_frame(*it->image(), id, it->w, it->h, imported.meta);
            selection_changed();
        }
    } else if (it && it->image() && it->image()->asset == id &&
        std::fabs(it->w - probing.w) < 1e-3f && std::fabs(it->h - probing.h) < 1e-3f) {
        float w, h;
        frame_size(imported.meta, page, w, h);
        if (probing.column && w > 0.f) {
            /* Still the column's width, at the picture's real proportions */
            float x;
            fit_column(page, probing.col_x, probing.col_w, h / w, x, w, h);
            it->xf.e = x;
        }
        it->content = scale_placement(*it->image(), it->w, it->h, w, h);
        it->w = w;
        it->h = h;
        fit_caption(probing.caption, *it);
        if (probing.caption)
            recompose();
        selection_changed();
    }
    m_load_want.erase(id);               // ask again at the real size
    m_load_failed.erase(id);
    if (on_document_change)
        on_document_change();
    if (screen())
        screen()->redraw();
    if (done)
        done(std::string());
}

void ComposerView::import_asset(const std::string &path,
                                std::function<void(const std::string &error)> done) {
    if (!m_images) {
        if (done) done("pictures aren't available");
        return;
    }
    const uint32_t id = m_images->take_id();
    auto gate = m_load_gate;
    ComposerView *view = this;
    const uint64_t epoch = m_doc_epoch;
    importer().post([gate, view, epoch, path, id, done]() {
        ImageImport imported = read_image_import(path);
        imported.bytes.clear();          // a link: the file is read when placed
        auto held = std::make_shared<ImageImport>(std::move(imported));
        async([gate, view, epoch, path, id, done, held]() {
            if (!gate->open || epoch != view->m_doc_epoch)
                return;
            std::string err;
            view->commit_import(id, path, std::move(*held), view->m_page, false, nullptr, &err);
            if (done)
                done(err);
        });
    });
}

void ComposerView::add_asset(ImageAsset asset) {
    if (!asset.id || m_doc.find_image(asset.id))
        return;
    push_undo();
    m_doc.add_image(std::move(asset));
    if (on_document_change)
        on_document_change();
    if (screen())
        screen()->redraw();
}

void ComposerView::remove_unused_images() {
    bool any = false;
    for (const ImageAsset &a : m_doc.images)
        if (!m_doc.image_placed(a.id)) {
            any = true;
            break;
        }
    if (!any)
        return;
    push_undo();
    m_doc.remove_unused_images();
    if (on_document_change)
        on_document_change();
    if (screen())
        screen()->redraw();
}

void ComposerView::place_image(uint32_t asset) {
    if (!m_images || !check_active_layer())
        return;
    const ImageStore::Entry *e = m_images->find(asset);
    if (!e)
        return;
    const ImageMetadata meta = e->meta;
    push_undo();
    if (!m_doc.find_image(asset)) {
        ImageAsset a;
        a.id = asset;
        a.name = "image";
        a.meta = meta;
        m_doc.add_image(std::move(a));
    }
    place_frame(asset, meta, m_page);
    if (on_document_change)
        on_document_change();
}

void ComposerView::place_image(uint32_t asset, const Point &at) {
    place_image_at(asset, m_page, at);
}

void ComposerView::place_image_at(uint32_t asset, size_t page, const Point &at) {
    const ImageAsset *a = m_doc.find_image(asset);
    if (!a || page >= m_doc.pages.size() || !check_active_layer())
        return;
    m_load_failed.erase(asset);          // placing it again is a reason to try again
    m_load_want.erase(asset);
    const ImageMetadata meta = a->meta;
    push_undo();
    place_frame(asset, meta, page, &at);
    if (on_document_change)
        on_document_change();
}

/* ---- Picture loading ------------------------------------------------------
 *
 * A picture is live while a frame showing it is on screen. texture_for()
 * notes the live pictures as the view draws and asks for the display view it
 * needs; one background thread reads the file (a linked picture that isn't
 * loaded) and decodes it, so the UI thread never blocks on a share or a
 * decoder. Pictures that leave the screen stay loaded until the linked bytes
 * pass the budget; then the ones off screen longest go first.
 */

struct ComposerView::LoadResult {
    bool ok = false;
    bool shrink = false;                 // a smaller view in place of a larger one
    std::string error;
    ImageStore::Bytes bytes;             // what was read (or the loaded bytes)
    ImageMetadata meta;                  // probed, when read here
    std::vector<uint8_t> proxy;
    int proxy_w = 0, proxy_h = 0;
};

void ComposerView::request_display(uint32_t id, int want, bool shrink) {
    if (!m_images)
        return;
    /* One request per size: a finished or failed one is not asked again
     * (the file may be smaller than its metadata says). A shrink asks for
     * less on purpose, from bytes already loaded. */
    auto asked = m_load_want.find(id);
    if (!shrink && asked != m_load_want.end() && asked->second >= want)
        return;
    if (shrink && asked != m_load_want.end() && asked->second <= want)
        return;                          // that shrink is already on its way
    ImageStore::Bytes bytes = m_images->source_of(id);
    const std::string path = bytes ? std::string() : m_images->path_of(id);
    if (!bytes && (shrink || path.empty()))
        return;                          // nothing to read it from
    m_load_want[id] = want;

    auto gate = m_load_gate;
    ComposerView *view = this;
    const uint64_t epoch = m_doc_epoch;
    loader().post([gate, view, epoch, id, want, bytes, path, shrink]() {
        auto r = std::make_shared<LoadResult>();
        r->shrink = shrink;
        r->bytes = bytes;
        if (!r->bytes) {
            ImageImport imported = read_image_import(path);
            if (!imported.ok) {
                r->error = imported.error;
            } else {
                r->meta = imported.meta;
                r->bytes = std::make_shared<const std::vector<uint8_t>>(std::move(imported.bytes));
            }
        }
        if (r->bytes)
            r->ok = make_display(r->bytes->data(), r->bytes->size(), want, &r->proxy,
                                 &r->proxy_w, &r->proxy_h, &r->error);
        async([gate, view, epoch, id, path, r]() {
            if (!gate->open || epoch != view->m_doc_epoch)
                return;
            view->finish_display(id, path, *r);
        });
    }, std::to_string(id));
}

void ComposerView::finish_display(uint32_t id, const std::string &path, LoadResult &r) {
    if (!m_images)
        return;
    if (!r.ok) {
        note_load_failed(id);            // drawn as missing, tried again later
        if (screen())
            screen()->redraw();
        return;
    }
    m_load_failed.erase(id);
    if (r.shrink) {
        if (m_images->source_of(id) == r.bytes)
            m_images->shrink_proxy(id, std::move(r.proxy), r.proxy_w, r.proxy_h);
        if (screen())
            screen()->redraw();
        return;
    }
    if (!path.empty()) {
        /* Read here: install unless it was relinked, loaded another way
         * (Export), or left the screen while the file was read */
        if (m_images->path_of(id) != path || m_images->is_loaded(id) || !m_live.count(id)) {
            m_load_want.erase(id);
            return;
        }
        m_images->install(id, r.bytes, r.meta, std::move(r.proxy), r.proxy_w, r.proxy_h);
    } else {
        if (m_images->source_of(id) != r.bytes)
            return;                      // unloaded or replaced meanwhile
        m_images->set_proxy(id, std::move(r.proxy), r.proxy_w, r.proxy_h);
    }
    if (screen())
        screen()->redraw();
}

void ComposerView::note_load_failed(uint32_t id) {
    const double now = glfwGetTime();
    auto it = m_load_failed.find(id);
    LoadFailure f;
    if (it != m_load_failed.end())
        f.wait = std::min(300.0, it->second.wait * 2.0);
    f.retry_at = now + f.wait;
    m_load_failed[id] = f;
}

/* A redraw a little after the zoom stops, so oversized previews shrink
 * without waiting for the next input. One at a time. */
void ComposerView::book_settle_redraw() {
    if (m_settle_redraw)
        return;
    m_settle_redraw = true;
    auto gate = m_load_gate;
    ComposerView *view = this;
    try {
        std::thread([gate, view] {
            std::this_thread::sleep_for(std::chrono::milliseconds(1100));
            async([gate, view] {
                if (!gate->open)
                    return;
                view->m_settle_redraw = false;
                if (view->screen())
                    view->screen()->redraw();
            });
            glfwPostEmptyEvent();
        }).detach();
    } catch (const std::system_error &) {
        m_settle_redraw = false;         // no thread: it shrinks on the next input
    }
}

void ComposerView::drop_texture(uint32_t id) {
    auto it = m_tex.find(id);
    if (it == m_tex.end())
        return;
    if (it->second.id && screen() && screen()->nvg_context())
        nvgDeleteImage(screen()->nvg_context(), it->second.id);
    m_tex.erase(it);
}

/* After a draw: the pictures drawn on screen are the live set. Queued reads
 * for pictures that left are dropped, and linked bytes past the budget are
 * unloaded, longest off screen first. */
void ComposerView::update_live_images() {
    const uint64_t tick = ++m_live_tick;
    for (uint32_t id : m_live_frame)
        m_last_live[id] = tick;
    if (m_live_frame == m_live) {
        m_live_frame.clear();
        return;
    }
    m_live.swap(m_live_frame);
    m_live_frame.clear();

    if (m_loader)
        m_loader->drop_if([this](const std::string &key) {
            const uint32_t id = (uint32_t) std::strtoul(key.c_str(), nullptr, 10);
            if (m_live.count(id))
                return false;
            m_load_want.erase(id);       // never ran: ask again when it returns
            return true;
        });

    if (m_images && m_images->unloadable_bytes() > m_image_budget) {
        std::vector<std::pair<uint64_t, uint32_t>> idle;   // (last live tick, id)
        for (const ImageAsset &a : m_doc.images)
            if (!m_live.count(a.id) && m_images->is_loaded(a.id) && !m_images->path_of(a.id).empty())
                idle.emplace_back(m_last_live.count(a.id) ? m_last_live[a.id] : 0, a.id);
        std::sort(idle.begin(), idle.end());
        for (const auto &it : idle) {
            if (m_images->unloadable_bytes() <= m_image_budget)
                break;
            m_images->unload(it.second);
            drop_texture(it.second);
            m_load_want.erase(it.second);
        }
    }
    if (on_live_change)
        on_live_change();
}

/* Does the frame being drawn (current transform, clip_w x clip_h) touch the
 * scroll panel's window? */
bool ComposerView::frame_on_screen(NVGcontext *ctx, const DrawImage &im) const {
    float xf[6];
    nvgCurrentTransform(ctx, xf);
    float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
    const float cx[4] = {0.f, im.clip_w, 0.f, im.clip_w};
    const float cy[4] = {0.f, 0.f, im.clip_h, im.clip_h};
    for (int i = 0; i < 4; ++i) {
        const float sx = xf[0] * cx[i] + xf[2] * cy[i] + xf[4];
        const float sy = xf[1] * cx[i] + xf[3] * cy[i] + xf[5];
        x0 = std::min(x0, sx); x1 = std::max(x1, sx);
        y0 = std::min(y0, sy); y1 = std::max(y1, sy);
    }
    const Widget *view = parent() ? parent() : this;
    const Vector2i a = view->absolute_position(), s = view->size();
    return x1 >= a.x() && x0 <= a.x() + s.x() && y1 >= a.y() && y0 <= a.y() + s.y();
}

/* ---- Drag and drop ------------------------------------------------------- */

uint32_t ComposerView::dragged_asset(const DragData &data) const {
    const std::string *id = data.get(kImageAssetDragType);
    if (!id)
        return 0;
    uint32_t asset = (uint32_t) std::strtoul(id->c_str(), nullptr, 10);
    return m_doc.find_image(asset) ? asset : 0;
}

void ComposerView::drop_target(const DragData &data, Point &at, size_t &page,
                               float &w, float &h) const {
    /* The screen's pointer is current during a drag (full precision, zoom
       applied); event points are rounded */
    at = page_point_from_screen(screen()->mouse_pos());
    page = m_point_page;
    w = h = 0.f;
    const uint32_t asset = dragged_asset(data);
    if (asset) {
        frame_size(m_doc.find_image(asset)->meta, page, w, h);
    } else if (const std::string *px = data.get(kImagePixelsDragType)) {
        ImageMetadata guess;             // the outline of the stand-in it will place
        if (std::sscanf(px->c_str(), "%d %d", &guess.width_px, &guess.height_px) == 2)
            frame_size(guess, page, w, h);
    }
    if (!m_snap)
        return;

    /* Snap like a moved frame, to that page's guides: any edge or the
       center when the size is real (a publication picture), else the
       top-left (a file's frame takes its size once its header is read) */
    const float tol = kSnapPx / zoom();
    auto nudge = [&](std::initializer_list<float> edges, const std::vector<float> &gs) {
        float best = tol + 1.f;
        for (float e : edges)
            for (float g : gs)
                if (std::fabs(g - e) < std::fabs(best))
                    best = g - e;
        return std::fabs(best) <= tol ? best : 0.f;
    };
    const std::vector<float> gx = guides_x(page), gy = guides_y(page);
    if (asset && w > 0.f && h > 0.f) {
        at.x += nudge({at.x, at.x + w * 0.5f, at.x + w}, gx);
        at.y += nudge({at.y, at.y + h * 0.5f, at.y + h}, gy);
    } else {
        at.x += nudge({at.x}, gx);
        at.y += nudge({at.y}, gy);
    }
}

ItemId ComposerView::drop_replace_target(const DragEvent &e) {
    const bool ctrl =
        key_held(e.modifiers, GLFW_MOD_CONTROL, GLFW_KEY_LEFT_CONTROL, GLFW_KEY_RIGHT_CONTROL);
    if (!dragged_asset(e.data)) {
        if (!e.data.has("text/uri-list"))
            return 0;
        const std::vector<std::string> paths = e.data.file_paths();
        if (paths.empty())
            return 0;
        /* A picture file; an SVG is placed as a graphic, not into a frame */
        std::string ext = paths.front();
        const size_t dot = ext.find_last_of('.');
        ext = dot == std::string::npos ? std::string() : ext.substr(dot + 1);
        for (char &c : ext)
            c = (char) std::tolower((unsigned char) c);
        if (ext == "svg" || ext == "svgz")
            return 0;
    }
    const Point at = page_point_from_screen(screen()->mouse_pos());
    const ItemId frame = picture_frame_at(m_point_page, at);
    if (ctrl || !frame)
        return frame;
    /* Without Ctrl, only an empty frame (a template's, a master's) fills */
    const Item *it = m_doc.find_item(frame);
    const PlacedImage *im = it ? it->image() : nullptr;
    return im && im->asset == 0 ? frame : 0;
}

std::shared_ptr<const LayoutTemplate> ComposerView::dragged_layout(const DragData &data) const {
    if (!data.has(kLayoutTemplateDragType))
        return nullptr;
    const auto *t = nanogui::any_cast<std::shared_ptr<const LayoutTemplate>>(&data.object);
    return t ? *t : nullptr;
}

bool ComposerView::dragged_master(const DragData &data, MasterId &id) const {
    const std::string *bytes = data.get(kMasterPageDragType);
    if (!bytes)
        return false;
    id = (MasterId) std::strtoul(bytes->c_str(), nullptr, 10);
    return id == 0 || m_doc.find_master(id) != nullptr;
}

/* The page under the pointer, or with Shift its facing spread */
std::vector<size_t> ComposerView::master_drop_pages(int modifiers) const {
    std::vector<size_t> out;
    if (m_point_page >= m_doc.pages.size())
        return out;
    size_t first = m_point_page, count = 1;
    if (key_held(modifiers, GLFW_MOD_SHIFT, GLFW_KEY_LEFT_SHIFT, GLFW_KEY_RIGHT_SHIFT)) {
        if (m_doc.setup.facing)
            spread_of(m_doc, m_point_page, first, count);
        else {
            first = m_point_page - m_point_page % 2;
            count = std::min<size_t>(2, m_doc.pages.size() - first);
        }
    }
    for (size_t i = first; i < first + count; ++i)
        out.push_back(i);
    return out;
}

bool ComposerView::drag_motion_event(const Vector2i &, DragEvent &e) {
    if (m_story_mode || m_preview)
        return false;
    MasterId master = 0;
    if (dragged_master(e.data, master)) {
        if (m_placing || m_doc.editing_master || !e.accept(this, DropCopy)) {
            drag_leave_event();
            return false;
        }
        (void) page_point_from_screen(screen()->mouse_pos());
        m_drop_master = master;
        m_drop_master_none = master == 0;
        m_drop_master_pages = master_drop_pages(e.modifiers);
        m_drop_replace = 0;
        m_drop_layout.reset();
        m_drop_hover = true;
        screen()->redraw();
        return true;
    }
    if (std::shared_ptr<const LayoutTemplate> layout = dragged_layout(e.data)) {
        if (m_placing || !e.accept(this, DropCopy)) {
            drag_leave_event();
            return false;
        }
        (void) page_point_from_screen(screen()->mouse_pos());   // the page under the pointer
        m_drop_page = m_point_page;
        m_drop_layout = std::move(layout);
        m_drop_replace = 0;
        m_drop_hover = true;
        screen()->redraw();
        return true;
    }
    const uint32_t asset = dragged_asset(e.data);
    const bool files = !asset && on_drop_files && e.data.has("text/uri-list");
    if (!(asset || files) || m_placing || !e.accept(this, DropCopy)) {
        drag_leave_event();
        return false;
    }
    drop_target(e.data, m_drop_at, m_drop_page, m_drop_w, m_drop_h);
    m_drop_replace = drop_replace_target(e);
    m_drop_hover = true;
    screen()->redraw();
    return true;
}

void ComposerView::drag_leave_event() {
    if (!m_drop_hover)
        return;
    m_drop_hover = false;
    m_drop_replace = 0;
    m_drop_layout.reset();
    m_drop_master = 0;
    m_drop_master_none = false;
    m_drop_master_pages.clear();
    if (screen())
        screen()->redraw();
}

bool ComposerView::drag_drop_event(const Vector2i &, DragEvent &e) {
    drag_leave_event();
    if (m_story_mode || m_preview)
        return false;
    MasterId master = 0;
    if (dragged_master(e.data, master)) {
        if (m_placing || m_doc.editing_master)
            return false;
        (void) page_point_from_screen(screen()->mouse_pos());
        const std::vector<size_t> pages = master_drop_pages(e.modifiers);
        if (pages.empty())
            return false;
        apply_master(master, pages);
        request_focus();
        return e.accept(this, DropCopy);
    }
    if (std::shared_ptr<const LayoutTemplate> layout = dragged_layout(e.data)) {
        if (m_placing)
            return false;
        (void) page_point_from_screen(screen()->mouse_pos());
        if (!place_layout(*layout, m_point_page))
            return false;
        request_focus();
        return e.accept(this, DropCopy);
    }
    if (const ItemId frame = drop_replace_target(e)) {
        /* Ctrl over a picture frame: its picture is replaced */
        if (const uint32_t asset = dragged_asset(e.data)) {
            replace_picture(frame, asset);
        } else {
            const std::vector<std::string> paths = e.data.file_paths();
            Vector2i hint(0, 0);
            if (const std::string *px = e.data.get(kImagePixelsDragType))
                if (std::sscanf(px->c_str(), "%d %d", &hint.x(), &hint.y()) != 2)
                    hint = Vector2i(0, 0);
            replace_picture_file(frame, paths.front(), [this](const std::string &error) {
                if (!error.empty() && on_note)
                    on_note("couldn't replace the picture: " + error);
            }, hint);
        }
        request_focus();
        return e.accept(this, DropCopy);
    }
    Point at;
    size_t page = 0;
    float w, h;
    drop_target(e.data, at, page, w, h);   // where the outline showed it
    if (const uint32_t asset = dragged_asset(e.data)) {
        place_image_at(asset, page, at);
    } else if (on_drop_files && e.data.has("text/uri-list")) {
        std::vector<std::string> paths = e.data.file_paths();
        if (paths.empty())
            return false;
        Vector2i hint(0, 0);
        if (const std::string *px = e.data.get(kImagePixelsDragType))
            if (std::sscanf(px->c_str(), "%d %d", &hint.x(), &hint.y()) != 2)
                hint = Vector2i(0, 0);
        on_drop_files(paths, page, at, hint);
    } else {
        return false;
    }
    request_focus();
    return e.accept(this, DropCopy);
}

/* PAGEMADE_FRAME_STATS=1: every two seconds, stderr gets the view's frame
 * rate, the CPU time of its draw (average and worst), the pages it drew and
 * the pictures uploaded to the GPU. The draw time leaves out the GPU and
 * the rest of the window: a low rate with a short draw points there. */
namespace {
struct FrameStats {
    bool on = std::getenv("PAGEMADE_FRAME_STATS") != nullptr;
    double since = 0, draw = 0, worst = 0, upload_mb = 0;
    int frames = 0, pages = 0, uploads = 0;

    void frame(double t0, double t1, int drawn) {
        if (since == 0)
            since = t0;
        ++frames;
        draw += t1 - t0;
        worst = std::max(worst, t1 - t0);
        pages += drawn;
        if (t1 - since < 2.0)
            return;
        std::fprintf(stderr,
                     "pagemade view: %.1f fps, draw %.1f ms (worst %.1f), %.1f pages, "
                     "%d uploads (%.0f MB)\n",
                     frames / (t1 - since), 1000.0 * draw / frames, 1000.0 * worst,
                     (double) pages / frames, uploads, upload_mb);
        *this = FrameStats();
        since = t1;
    }
};
FrameStats g_frame_stats;
} // namespace

void ComposerView::sync_textures(NVGcontext *ctx) {
    const uint64_t gen = m_images ? m_images->generation() : 0;
    if (gen == m_tex_gen)
        return;
    for (auto &kv : m_tex)
        if (kv.second.id)
            nvgDeleteImage(ctx, kv.second.id);
    m_tex.clear();
    m_tex_gen = gen;
}

int ComposerView::texture_for(NVGcontext *ctx, const DrawImage &im, float px) {
    if (im.bytes && !im.bytes->empty()) {
        /* An SVG picture carried in the draw list. It is decoded on the
         * loader, as placed pictures are; the texture it had stays on
         * screen until the new size arrives. w, h are in the picture's own
         * space: the transform's scale makes them points. */
        const uint64_t key = im.bytes_key ? im.bytes_key : 1;
        const float k = std::sqrt(std::fabs(im.xf.a * im.xf.d - im.xf.b * im.xf.c));
        const float pts = std::max(std::fabs(im.w), std::fabs(im.h)) * (k > 0.f ? k : 1.f);
        const int want = px > 0.f ? (int) std::ceil(pts / px) : 256;
        int edge = 64;
        while (edge < want && edge < 4096)
            edge *= 2;
        auto ready = m_inline_ready.find(key);
        if (ready != m_inline_ready.end()) {
            InlinePixels &p = ready->second;
            auto old = m_inline_tex.find(key);
            if (old != m_inline_tex.end() && old->second.id)
                nvgDeleteImage(ctx, old->second.id);
            const int id = p.w > 0 && p.h > 0 ? nvgCreateImageRGBA(ctx, p.w, p.h, 0, p.rgba.data()) : 0;
            m_inline_tex[key] = {id, p.w, p.h, (uint64_t) p.edge};
            m_inline_ready.erase(ready);
        }
        auto it = m_inline_tex.find(key);
        const bool have = it != m_inline_tex.end() && it->second.id;
        auto asked = m_inline_want.find(key);
        if ((!have || (int) it->second.version != edge) &&
            (asked == m_inline_want.end() || asked->second != edge)) {
            m_inline_want[key] = edge;
            auto gate = m_load_gate;
            ComposerView *view = this;
            const uint64_t epoch = m_doc_epoch;
            const auto bytes = im.bytes;
            loader().post([gate, view, epoch, key, edge, bytes]() {
                auto px_out = std::make_shared<InlinePixels>();
                px_out->edge = edge;
                std::string err;
                if (!make_display(bytes->data(), bytes->size(), edge, &px_out->rgba, &px_out->w,
                                  &px_out->h, &err))
                    px_out->w = px_out->h = 0;
                async([gate, view, epoch, key, px_out]() {
                    if (!gate->open || epoch != view->m_doc_epoch)
                        return;
                    view->m_inline_ready[key] = std::move(*px_out);
                    if (view->screen())
                        view->screen()->redraw();
                });
            }, "inline:" + std::to_string(key));
        }
        return have ? it->second.id : -1;    // -1: a plain tile while it loads
    }
    if (!im.asset)
        return kEmptyFramePlaceholder;   // an empty frame: shown, not printed
    if (!m_images)
        return 0;
    const ImageStore::Entry *e = m_images->find(im.asset);
    if (!e)
        return 0;
    if (!frame_on_screen(ctx, im)) {     // off screen: not live, nothing to load
        auto it = m_tex.find(im.asset);
        return it != m_tex.end() && it->second.id ? it->second.id : -1;
    }
    m_live_frame.insert(im.asset);
    int src_long = std::max(e->meta.width_px, e->meta.height_px);
    if (src_long < 1)
        src_long = 1;
    const float pts = std::max(std::fabs(im.w), std::fabs(im.h));
    int want = px > 0.f ? (int) std::ceil(pts / px) : src_long;
    int q = 64;
    while (q < want && q < 8192)
        q *= 2;
    want = std::min(q, src_long);
    const uint8_t *rgba = nullptr;
    int w = 0, h = 0;
    if (m_probing.count(im.asset))
        return -1;                        // placed, its header still on the way
    bool failed = false;
    if (auto f = m_load_failed.find(im.asset); f != m_load_failed.end()) {
        failed = true;
        const double now = glfwGetTime();
        if (now >= f->second.retry_at) {
            /* Try the file again, in the background; until it answers, the
             * next try is booked as if this one failed too */
            f->second.retry_at = now + std::min(300.0, f->second.wait * 2.0);
            m_load_want.erase(im.asset);
            request_display(im.asset, want);
        }
    }
    const bool have = m_images->cached_display(im.asset, &rgba, &w, &h) && rgba && w > 0 && h > 0;
    if (!failed && (!have || std::max(w, h) < want))
        request_display(im.asset, want);  // a smaller view stands in meanwhile
    else if (!failed && have && std::max(w, h) > 2 * want && zoom_settled())
        request_display(im.asset, want, true);   // give back what a zoom-in took
    if (!have)
        return failed ? 0 : -1;           // 0 draws the missing cross, -1 a loading tile
    auto it = m_tex.find(im.asset);
    if (it != m_tex.end() && it->second.id && it->second.w == w && it->second.h == h &&
        it->second.version == e->version)
        return it->second.id;
    if (it != m_tex.end() && it->second.id)
        nvgDeleteImage(ctx, it->second.id);
    const int id = nvgCreateImageRGBA(ctx, w, h, 0, rgba);
    if (g_frame_stats.on) {
        ++g_frame_stats.uploads;
        g_frame_stats.upload_mb += (double) w * h * 4 / (1024.0 * 1024.0);
    }
    m_tex[im.asset] = {id, w, h, e->version};
    return id;
}

bool ComposerView::zoom_settled() const {
    return glfwGetTime() - m_zoom_changed > 1.0;
}

void ComposerView::draw(NVGcontext *ctx) {
    const double stats_t0 = g_frame_stats.on ? glfwGetTime() : 0.0;
    flush_deferred();                    // a drag's moves since the last frame, once
    note_caret_state();
    m_blink_wanted.store(false);         // set again if a caret is drawn
    if (zoom() != m_zoom_seen) {
        m_zoom_seen = zoom();
        m_zoom_changed = glfwGetTime();
        book_settle_redraw();
    }
    float xf[6];
    nvgCurrentTransform(ctx, xf);
    const float scale = std::sqrt(xf[0] * xf[0] + xf[1] * xf[1]);
    const float px = scale > 0 ? 1.f / scale : 1.f;   // one screen pixel, in points

    nvgSave(ctx);
    nvgTranslate(ctx, (float) m_pos.x(), (float) m_pos.y());
    if (m_story_mode) {
        draw_story_view(ctx, px);
        nvgRestore(ctx);
        return;
    }

    /* The panel scissors to its viewport, so an oversized fill covers it. */
    nvgBeginPath(ctx);
    nvgRect(ctx, -1e5f, -1e5f, 2e5f, 2e5f);
    /* Editing a master, either way: a warm pasteboard says so everywhere */
    nvgFillColor(ctx, m_preview ? kPreviewPasteboard
                                : master_mode() ? kMasterPasteboardColor : kPasteboardColor);
    nvgFill(ctx);

    std::vector<PageSlot> slots;
    float aw, ah;
    arrangement(page_gap(), m_doc, m_page, m_page_view, slots, aw, ah);
    const Vector2f o = page_origin();
    if (m_print_view)
        draw_print_sheets(ctx, px, slots, o, false);
    sync_textures(ctx);
    release_unused_ramps(ctx);
    std::vector<ItemId> lifted;
    lifted_ids(lifted);
    const std::vector<ItemId> *hand = lifted.empty() ? nullptr : &lifted;

    /* Pages the scroll panel doesn't show are not drawn at all: not their
     * paper, items or chrome. A page counts as shown when it, or any item
     * on it (one can hang onto the pasteboard), touches the window, with a
     * margin for the shadow, bleed, handles and tabs. */
    std::vector<char> shown(slots.size(), 1);
    {
        float cur[6], inv[6];
        nvgCurrentTransform(ctx, cur);
        if (nvgTransformInverse(inv, cur)) {
            const Widget *port = parent() ? parent() : this;
            const Vector2i pa = port->absolute_position(), ps = port->size();
            Bounds vis;
            for (int i = 0; i < 4; ++i) {
                const float sx = (float) pa.x() + ((i & 1) ? (float) ps.x() : 0.f);
                const float sy = (float) pa.y() + ((i & 2) ? (float) ps.y() : 0.f);
                vis.add(Point{inv[0] * sx + inv[2] * sy + inv[4], inv[1] * sx + inv[3] * sy + inv[5]});
            }
            const float margin = 32.f * px + std::max(0.f, m_doc.setup.bleed);
            for (size_t i = 0; i < slots.size(); ++i) {
                const PageSlot &sl = slots[i];
                Bounds b;
                b.add(Point{0, 0});
                b.add(Point{m_doc.setup.width, m_doc.setup.height});
                if (sl.index < m_doc.pages.size())
                    for (const Item &it : m_doc.pages[sl.index].items)
                        b.add(item_bounds(it));
                const float x0 = o.x() + sl.x + b.x0 - margin, x1 = o.x() + sl.x + b.x1 + margin;
                const float y0 = o.y() + sl.y + b.y0 - margin, y1 = o.y() + sl.y + b.y1 + margin;
                shown[i] = x1 >= vis.x0 && x0 <= vis.x1 && y1 >= vis.y0 && y0 <= vis.y1;
            }
        }
    }

    /* Paper for every page first. An item that crosses onto the next page
     * is then drawn over that page, not under its sheet. */
    for (size_t si = 0; si < slots.size(); ++si) {
        const PageSlot &sl = slots[si];
        if (!shown[si])
            continue;
        nvgSave(ctx);
        nvgTranslate(ctx, o.x() + sl.x, o.y() + sl.y);
        if (m_preview) {
            /* no labels or rings: the page alone */
        } else if (sl.index < m_doc.pages.size() && m_doc.pages[sl.index].hidden) {
            nvgFontFace(ctx, "sans");
            nvgFontSize(ctx, 11.f * px);
            nvgTextAlign(ctx, NVG_ALIGN_LEFT | NVG_ALIGN_BOTTOM);
            nvgFillColor(ctx, nvgRGB(140, 40, 40));
            nvgText(ctx, 0, -4.f * px, "Hidden \u2014 not printed", nullptr);
        }
        if (m_preview) {
        } else if (const MasterPage *em = m_doc.find_master(m_doc.editing_master)) {
            /* A master on the pasteboard: say so above it, and ring it */
            std::string what = "Master " + em->label();
            if (em->spread())
                what += sl.index == 0 ? " \u2014 left page" : " \u2014 right page";
            nvgFontFace(ctx, "sans-bold");
            nvgFontSize(ctx, 12.f * px);
            nvgTextAlign(ctx, NVG_ALIGN_LEFT | NVG_ALIGN_BOTTOM);
            nvgFillColor(ctx, nvgRGB(200, 120, 10));
            nvgText(ctx, 0, -5.f * px, what.c_str(), nullptr);
            nvgBeginPath(ctx);
            nvgRect(ctx, -3.f * px, -3.f * px, m_doc.setup.width + 6.f * px,
                    m_doc.setup.height + 6.f * px);
            nvgStrokeColor(ctx, kMasterAmber);
            nvgStrokeWidth(ctx, 2.f * px);
            nvgStroke(ctx);
        } else if (m_doc.linked_editing() && sl.index == m_doc.linked_page) {
            /* Edit Master Here: the page, ringed, says whose items are live */
            const MasterPage *lm = m_doc.find_master(linked_master());
            const std::string what = "Master " + (lm ? lm->label() : std::string()) +
                                     " \u2014 editing here";
            nvgFontFace(ctx, "sans-bold");
            nvgFontSize(ctx, 12.f * px);
            nvgTextAlign(ctx, NVG_ALIGN_LEFT | NVG_ALIGN_BOTTOM);
            nvgFillColor(ctx, nvgRGB(200, 120, 10));
            nvgText(ctx, 0, -5.f * px, what.c_str(), nullptr);
            nvgBeginPath(ctx);
            nvgRect(ctx, -3.f * px, -3.f * px, m_doc.setup.width + 6.f * px,
                    m_doc.setup.height + 6.f * px);
            nvgStrokeColor(ctx, kMasterAmber);
            nvgStrokeWidth(ctx, 2.f * px);
            nvgStroke(ctx);
        }
        draw_page(ctx, px, sl.index);
        nvgRestore(ctx);
    }

    if (m_vectors && m_fonts)
        m_vectors->realize(*m_fonts);
    auto paint_items = [&](bool only) {
        for (size_t si = 0; si < slots.size(); ++si) {
            const PageSlot &sl = slots[si];
            if (!only && !shown[si])
                continue;                // the item in hand is drawn wherever it is
            nvgSave(ctx);
            nvgTranslate(ctx, o.x() + sl.x, o.y() + sl.y);
            draw_list(ctx, build_page(m_doc, sl.index, m_comp, hand, only, m_vectors), px,
                      [&](const DrawImage &im) { return texture_for(ctx, im, px); });
            if (m_preview) {             // what prints, nothing more
                nvgRestore(ctx);
                continue;
            }
            if (sl.index < m_doc.pages.size())
                for (const Item &it : m_doc.pages[sl.index].items)
                    if (it.is_text() && keep_item(hand, only, it.id) && m_doc.item_visible(it))
                        draw_text_overlays(ctx, it, px);
            if (!only)
                draw_ruler_guides(ctx, px, sl.index);
            if (!only && m_doc.linked_editing() && sl.index == m_doc.linked_page)
                draw_linked_outlines(ctx, px, sl.index);
            draw_chrome(ctx, px, sl.index, hand, only);
            nvgRestore(ctx);
        }
    };
    paint_items(false);
    if (hand)
        paint_items(true);               // the item in hand, above both pages
    if (m_preview)
        draw_preview_mask(ctx, px, slots, o);
    if (m_print_view)
        draw_print_sheets(ctx, px, slots, o, true);
    if (m_preview) {
        nvgRestore(ctx);
        update_live_images();
        if (g_frame_stats.on)
            g_frame_stats.frame(stats_t0, glfwGetTime(), (int) std::count(shown.begin(), shown.end(), 1));
        return;
    }
    if ((m_pointer_down || m_hover_snap) && !m_smart.empty())
        for (const PageSlot &sl : slots)
            if (sl.index == m_page) {
                nvgSave(ctx);
                nvgTranslate(ctx, o.x() + sl.x, o.y() + sl.y);
                draw_smart_guides(ctx, px);
                if (m_hover_snap) {
                    /* Where the first click will start the new item */
                    const float r = 4.f * px;
                    nvgBeginPath(ctx);
                    nvgMoveTo(ctx, m_hover_pt.x - r, m_hover_pt.y - r);
                    nvgLineTo(ctx, m_hover_pt.x + r, m_hover_pt.y + r);
                    nvgMoveTo(ctx, m_hover_pt.x + r, m_hover_pt.y - r);
                    nvgLineTo(ctx, m_hover_pt.x - r, m_hover_pt.y + r);
                    nvgStrokeWidth(ctx, 1.5f * px);
                    nvgStrokeColor(ctx, nvgRGB(170, 60, 230));
                    nvgStroke(ctx);
                }
                nvgRestore(ctx);
            }

    /* A drag over the view: the frame it would place, or a place-gun mark
     * while its size isn't known yet */
    size_t replace_page = 0;
    const Item *replacing = m_drop_hover && m_drop_replace ? m_doc.find_item(m_drop_replace, &replace_page)
                                                           : nullptr;
    if (replacing) {
        /* Ctrl held over a picture frame: the frame the drop refills */
        for (const PageSlot &sl : slots) {
            if (sl.index != replace_page)
                continue;
            nvgSave(ctx);
            nvgTranslate(ctx, o.x() + sl.x, o.y() + sl.y);
            apply_transform(ctx, replacing->xf);
            const float lpx = px / item_scale(replacing->xf);
            nvgBeginPath(ctx);
            nvgRect(ctx, 0, 0, replacing->w, replacing->h);
            nvgFillColor(ctx, nvgRGBA(40, 200, 80, 40));
            nvgFill(ctx);
            nvgStrokeColor(ctx, nvgRGB(30, 170, 60));
            nvgStrokeWidth(ctx, 3.f * lpx);
            nvgStroke(ctx);
            nvgRestore(ctx);
        }
    } else if (m_drop_hover && (m_drop_master || m_drop_master_none)) {
        /* A master in hand: the pages it would go on */
        for (const PageSlot &sl : slots) {
            if (std::find(m_drop_master_pages.begin(), m_drop_master_pages.end(), sl.index) ==
                m_drop_master_pages.end())
                continue;
            nvgBeginPath(ctx);
            nvgRect(ctx, o.x() + sl.x, o.y() + sl.y, m_doc.setup.width, m_doc.setup.height);
            nvgFillColor(ctx, nvgRGBA(230, 160, 40, 30));
            nvgFill(ctx);
            nvgStrokeColor(ctx, nvgRGB(220, 140, 20));
            nvgStrokeWidth(ctx, 3.f * px);
            nvgStroke(ctx);
        }
    } else if (m_drop_hover && m_drop_layout) {
        /* A layout in hand: each frame it would make, on the pages it fits */
        const LayoutFit fit = fit_layout(m_doc, *m_drop_layout, m_drop_page);
        for (const LayoutFit::Part &part : fit.parts)
            for (const PageSlot &sl : slots) {
                if (sl.index != part.page)
                    continue;
                nvgSave(ctx);
                nvgTranslate(ctx, o.x() + sl.x, o.y() + sl.y);
                for (size_t ei : part.elements) {
                    const LayoutElement &el = m_drop_layout->elements[ei];
                    const LayoutRect r = layout_element_on_page(part, el);
                    nvgBeginPath(ctx);
                    if (el.kind == LayoutElement::Kind::Shape && el.shape == Shape::Kind::Line) {
                        nvgMoveTo(ctx, r.x, r.y);
                        nvgLineTo(ctx, r.x + r.w, r.y + r.h);
                    } else {
                        nvgRect(ctx, r.x, r.y, r.w, r.h);
                    }
                    if (el.kind == LayoutElement::Kind::Photo) {
                        nvgFillColor(ctx, nvgRGBA(70, 130, 255, 36));
                        nvgFill(ctx);
                    }
                    nvgStrokeColor(ctx, kColumnGuide);
                    nvgStrokeWidth(ctx, 1.5f * px);
                    nvgStroke(ctx);
                }
                nvgRestore(ctx);
            }
    } else if (m_drop_hover)
        for (const PageSlot &sl : slots) {
            if (sl.index != m_drop_page)
                continue;
            nvgSave(ctx);
            nvgTranslate(ctx, o.x() + sl.x + m_drop_at.x, o.y() + sl.y + m_drop_at.y);
            nvgBeginPath(ctx);
            if (m_drop_w > 0.f && m_drop_h > 0.f) {
                nvgRect(ctx, 0, 0, m_drop_w, m_drop_h);
            } else {
                nvgRect(ctx, 0, 0, 24.f * px, 18.f * px);
                nvgMoveTo(ctx, 0, 0);
                nvgLineTo(ctx, 24.f * px, 18.f * px);
            }
            nvgStrokeColor(ctx, kColumnGuide);
            nvgStrokeWidth(ctx, 1.5f * px);
            nvgStroke(ctx);
            nvgRestore(ctx);
        }

    nvgRestore(ctx);
    update_live_images();
    if (g_frame_stats.on)
        g_frame_stats.frame(stats_t0, glfwGetTime(), (int) std::count(shown.begin(), shown.end(), 1));
}
