/*
 * nmail/mail_widgets.h — custom NanoGUI widgets for the mail client:
 * the folder sidebar (FolderView / FolderItem, one collapsible section per
 * account) and the virtual-scrolling message list (EmailListView).  Pure
 * GUI code; the only mail dependency is the MailFolder struct used by
 * FolderView::update_account.
 */
#pragma once

#include <nanogui/widget.h>
#include <nanogui/scrollpanel.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <string>
#include <utility>
#include <vector>
#include <unordered_set>

#include <cstdint>
#include <unordered_map>
#include "imap_client.h"   // MailFolder

class FolderItem;

class FolderChildrenContainer : public nanogui::Widget {
public:
    FolderChildrenContainer(nanogui::Widget *parent) : nanogui::Widget(parent) {}

    nanogui::Vector2i preferred_size(NVGcontext *ctx) const override;
};

class FolderContainer : public nanogui::Widget {
public:
    FolderContainer(nanogui::Widget *parent) : nanogui::Widget(parent) {}

    void perform_layout(NVGcontext *ctx) override;
};

// ---------------------------------------------------------------------------
// FolderItem — a single row in the sidebar
// ---------------------------------------------------------------------------
class FolderItem : public nanogui::Widget {
public:
    FolderItem(nanogui::Widget *parent, const std::string &caption, int icon,
               int indent = 0, int badge = 0, bool expandable = false);

    /* ---- Accessors ---- */
    const std::string &caption() const { return m_caption; }
    void set_caption(const std::string &c) { m_caption = c; }

    int badge() const { return m_badge; }
    void set_badge(int b) {
        if (m_badge == b) return;
        m_badge = b;
        propagate_cache_dirty();
    }

    bool selected() const;

    bool expanded() const { return m_expanded; }

    void set_select_callback(std::function<void(FolderItem *)> cb) {
        m_select_callback = cb;
    }

    /* An account header row: expands/collapses like any other expandable
     * item, but never becomes "the selected folder" (no blue highlight, no
     * select callback) -- clicking it toggles its children, nothing else. */
    void set_header(bool h) { m_header = h; }
    bool header() const { return m_header; }

    /* ---- Children container for expandable items ---- */
    nanogui::Widget *children_container() const { return m_children_container; }
    nanogui::Widget *ensure_children_container();

    nanogui::Vector2i preferred_size(NVGcontext *) const override {
        int row_h = (int)(font_size() * 1.8f);
        return nanogui::Vector2i(m_min_size.x() > 0 ? m_min_size.x() : 100, row_h);
    }

    /* ---- Events ---- */
    bool mouse_enter_event(const nanogui::Vector2i &p, bool enter) override;
    bool mouse_button_event(const nanogui::Vector2i &p, int button,
                            bool down, int modifiers) override;
    void toggle_expand();

    /* ---- Drawing ---- */
    void draw(NVGcontext *ctx) override;

private:
    std::string m_caption;
    int m_icon;
    int m_indent;
    int m_badge;
    bool m_expandable;
    bool m_expanded;
    bool m_hovered;
    bool m_header = false;
    nanogui::Widget *m_children_container;
    std::function<void(FolderItem *)> m_select_callback;
};

// ---------------------------------------------------------------------------
// FolderView — the sidebar widget: one collapsible section per account, each
// holding that account's flat folder list, all populated independently as
// each account's IMAP connection reports in.
// ---------------------------------------------------------------------------
class FolderView : public nanogui::Widget {
public:
    /* `on_select(account_id, item)` -- account_id identifies which
     * account's MailWorker should service the click; `item` is the
     * FolderItem the user clicked (its tooltip() carries the full IMAP
     * folder name, as before). */
    FolderView(nanogui::Widget *parent,
              std::function<void(const std::string &, FolderItem *)> on_select);

    void draw(NVGcontext *ctx) override;

    /* Create an account's section (header + empty children container), in
     * the order accounts are added -- call once per configured account at
     * startup so sidebar ordering stays stable regardless of which
     * account's IMAP connection answers first. */
    void add_account(const std::string &account_id, const std::string &label);

    /* Repopulate one account's folder list in place, leaving every other
     * account's section untouched. `selected_name` (full IMAP name) is
     * re-highlighted without firing the select callback, so a LIST/refresh
     * does not drop the current folder selection. */
    void update_account(const std::string &account_id, const std::string &label,
                        const std::vector<MailFolder> &folders,
                        const std::string &selected_name = "");

    /* Set one folder's unread badge and recompute the account header total.
     * `folder` is the full IMAP name (FolderItem tooltip). */
    void set_folder_unseen(const std::string &account_id, const std::string &folder,
                           int unseen);

    /* Drop an account's section entirely (account removed in Preferences). */
    void remove_account(const std::string &account_id);

private:
    struct AccountSection {
        FolderItem *header = nullptr;
        nanogui::Widget *children = nullptr;
    };

    nanogui::ScrollPanel *m_scroll;
    nanogui::Widget *m_container;
    std::function<void(const std::string &, FolderItem *)> m_on_select;
    std::unordered_map<std::string, AccountSection> m_sections;
    std::vector<std::string> m_account_order;

    /* Leaf name after the last hierarchy delimiter for display. */
    static std::string display_name(const std::string &name);
    static int folder_icon(const std::string &name);
};

// ---------------------------------------------------------------------------
// EmailData — plain struct describing one message in the list
// ---------------------------------------------------------------------------
struct EmailData {
    uint32_t    uid = 0;
    uint64_t    modseq = 0;        // MODSEQ when CONDSTORE available
    std::string sender;
    std::string subject;
    std::string preview;
    std::string date;
    int64_t     date_utc = 0;
    size_t      bytes = 0;
    bool        has_attachment = false;
    bool        seen = true;
};

// ---------------------------------------------------------------------------
// EmailListView — virtual-scroll list: O(visible) draw cost, no child widgets
// ---------------------------------------------------------------------------
class EmailListView : public nanogui::Widget {
public:
    static constexpr float ROW_SCALE = 4.6f;
    static constexpr float SB_W      = 6.0f;
    static constexpr float SB_MARGIN = 3.0f;

    /* Status indicators drawn at the top-right of a row, just left of the
     * date, stacking leftward in table order.  A new flag (starred,
     * has_attachment, ...) only needs a bool on EmailData and a row here.
     * `show_when` is the flag value that displays the glyph, so "unread"
     * is `seen == false`.  Glyphs come from the monochrome FontAwesome
     * "icons" face, so the fill color tints them -- pick per-row colors
     * freely (unread green, starred amber, ...). */
    struct Indicator {
        bool EmailData::*flag;
        bool        show_when;
        const char *glyph;   // UTF-8 literal, drawn with the "icons" (FontAwesome) face
        nanogui::Color color;
    };
    inline static const Indicator kIndicators[] = {
        { &EmailData::seen, false, "\xEF\x84\x91" /* FA_CIRCLE */, nanogui::Color(60, 180, 75, 255) },
        { &EmailData::has_attachment, true, "\xEF\x83\x86" /* FA_PAPERCLIP */, nanogui::Color(120, 120, 120, 255) },
    };
    static constexpr float IND_FONT_SCALE = 0.45f;  // of the sender font size
    static constexpr float IND_GAP        = 5.0f;

    EmailListView(nanogui::Widget *parent,
                  std::function<void(int, const EmailData &)> on_select = nullptr)
        : nanogui::Widget(parent), m_on_select(std::move(on_select)) {
        /* Virtual-scroll + inertia + spinner: repaint every frame instead of
           being baked into a retained parent display list. */
        set_live(true);
    }

    /* ---- geometry helpers ---- */
    float row_h()      const { return std::floor(font_size() * ROW_SCALE); }
    float total_h()    const { return row_h() * (float)m_emails.size(); }
    float max_scroll() const { return std::max(0.0f, total_h() - (float)m_size.y()); }

    /* ---- events ---- */
    std::function<void()> on_viewport_changed; // MailApp hooks scroll/paging prefetch
    /* More than one row is selected now (Ctrl/Cmd-click, Shift-click,
     * Shift+arrows, Ctrl/Cmd+A): how many. on_select fires instead
     * whenever the selection is back to one row. */
    std::function<void(size_t count)> on_multi_select;
    /* Right-click on a row. The row is selected first, unless it is part
     * of a multiple selection, which stays. The point is in screen
     * coordinates. */
    std::function<void(const nanogui::Vector2i &screen_pos)> on_context_menu;
    void notify_viewport() { if (on_viewport_changed) on_viewport_changed(); }

    bool mouse_motion_event(const nanogui::Vector2i &p, const nanogui::Vector2i &,
                            int, int) override;
    bool mouse_enter_event(const nanogui::Vector2i &p, bool enter) override;
    bool mouse_button_event(const nanogui::Vector2i &p, int button,
                            bool down, int mods) override;
    bool mouse_drag_event(const nanogui::Vector2i &p, const nanogui::Vector2i &,
                          int, int) override;
    bool scroll_event(const nanogui::Vector2i &, const nanogui::Vector2f &rel) override;
    bool keyboard_event(int key, int scancode, int action, int modifiers) override;

    /* ---- draw (also drives the inertia animation) ---- */
    void draw(NVGcontext *ctx) override;

    /* Update the preview text for an already-listed row in place. */
    void update_preview(uint32_t uid, const std::string &preview);

    // viewport helpers — used by MailApp to prioritize prefetch
    std::pair<int,int> visible_range() const {
        if (m_emails.empty() || m_size.y() <= 0) return {0,0};
        int first = std::max(0, (int)(m_scroll / row_h()));
        int last  = std::min((int)m_emails.size(), (int)((m_scroll + (float)m_size.y()) / row_h()) + 2);
        return {first, last};
    }
    std::vector<uint32_t> visible_uids(int pad = 6) const {
        auto [first,last] = visible_range();
        int a = std::max(0, first - pad);
        int b = std::min((int)m_emails.size(), last + pad);
        std::vector<uint32_t> out; out.reserve(b-a);
        for (int i=a;i<b;++i) out.push_back(m_emails[i].uid);
        return out;
    }
    const std::vector<EmailData>& emails() const { return m_emails; }

    /* ---- data ---- */
    /* keep_place: retain scroll and re-select the same uid/seq when it
     * is still in the new rows (filter/sort). Otherwise jump to the top. */
    void set_emails(std::vector<EmailData> emails, bool keep_place = false);

    /* Append older rows (from a "load more" fetch) without resetting
       scroll or selection. */
    void append_emails(std::vector<EmailData> more); // UNUSED

    /* Splice newly-arrived mail in at the top (background auto-check)
       without disturbing the user's current place: the rows already on
       screen stay on screen (scroll advances by exactly the inserted
       height) and the selected message stays selected (re-resolved by
       seq, since prepending shifts every existing row's index). */
    void prepend_emails(std::vector<EmailData> newer); // UNUSED

    /* Spinner strip at the bottom while older messages are fetched. */
    void set_loading_more(bool v);

    /* Asks for older mail when the user reaches the bottom: once each time
     * a scrolling list arrives there, and again on a wheel-down or Page
     * Down at the bottom (also how a list too short to scroll asks). Never
     * on its own just because the bottom is in view. */
    void set_on_hit_bottom(std::function<void()> cb) {
        m_on_hit_bottom = std::move(cb);
    }

    /* ---- appearance ---- */
    void set_dark(bool dark);

    int selected_index() const { return m_selected; }
    uint32_t selected_uid() const {
        if (m_selected >= 0 && m_selected < (int)m_emails.size())
            return m_emails[m_selected].uid;
        return 0;
    }
    const EmailData* selected_data() const {
        if (m_selected >= 0 && m_selected < (int)m_emails.size())
            return &m_emails[m_selected];
        return nullptr;
    }
    /* Flip a row's read state in place. Returns false when the UID
     * is not in the current view. */
    bool set_seen(uint32_t uid, bool seen) {
        if (uid == 0) return false;
        for (EmailData &e : m_emails)
            if (e.uid == uid) {
                if (e.seen == seen) return true;
                e.seen = seen;
                return true;
            }
        return false;
    }

    /* Remove a row. Selects the message below it, or the last if at the end.
     * Other rows are not renumbered: UID is the identity. */
    bool remove(uint32_t uid);

    void clear_selection(); // UNUSED

    /* Every selected row's UID, in list order (the one selected row when
     * there's a single selection; empty when none). */
    std::vector<uint32_t> selected_uids() const;
    size_t selection_count() const { return m_marked.size(); }
    void select_all();

private:
    /* ---- scrollbar geometry ---- */
    float thumb_h() const;
    // Returns {abs_x, abs_y, w, h} of the scrollbar thumb
    std::array<float, 4> thumb_rect() const;
    void draw_scrollbar(NVGcontext *ctx) const;

    /* Overlay strip with a spinner + caption shown while older messages
       are being fetched. */
    void draw_loading_strip(NVGcontext *ctx);

    int idx_at(int abs_y) const;

    /* ---- selection ---- */
    bool is_marked(int idx) const {
        return idx >= 0 && idx < (int)m_emails.size() && m_marked.count(m_emails[idx].uid);
    }
    void select_one(int idx);                 // just this row, the anchor
    void select_range(int from, int to);      // anchor kept, `to` primary
    void notify_selection();                  // on_select or on_multi_select
    void ask_older();                         // the bottom callback, if not paging

    /* ---- row drawing ---- */
    void draw_row(NVGcontext *ctx, int idx, float x, float y, float w) const;

    /* ---- scroll-to-show (used by keyboard nav) ---- */
    void scroll_to_show(int idx);

    /* ---- state ---- */
    std::vector<EmailData> m_emails;
    int    m_selected = -1;   // primary: the row the reading pane follows
    int    m_anchor   = -1;   // Shift extends from here
    std::unordered_set<uint32_t> m_marked;   // every selected row's UID
    bool   m_at_bottom = false;              // the bottom already asked for
    int    m_hovered  = -1;
    float  m_scroll   = 0.0f;
    float  m_vel      = 0.0f;   // inertia velocity (px/s)
    double m_last_t   = 0.0;    // timestamp of last draw (for dt)

    bool  m_sb_drag        = false;
    float m_sb_drag_start  = 0.0f;
    float m_sb_drag_origin = 0.0f;
    bool  m_dark           = false;
    bool  m_loading_more   = false;   // spinner strip while paging older mail

    std::function<void(int, const EmailData &)> m_on_select;
    std::function<void()> m_on_hit_bottom;
};
