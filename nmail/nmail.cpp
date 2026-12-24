/**
 * nmail.cpp — nmail: a NanoGUI2 IMAP mail client
 *
 * Based on folderview.cpp.  Pulls folders and messages live from an IMAP
 * server (plain text, no SSL).  Nothing is cached: folders, message lists,
 * and message bodies are fetched on demand over a single connection driven
 * by a worker thread (the GUI never blocks).
 *
 * Account details are entered in the Preferences window and stored in
 * "amail.config" (JSON, via dict.h).
 *
 * This file holds the application shell (MailApp) and main().  Account
 * sessions (AccountSession, Accounts) and the Preferences dialog are
 * separate types in this file.  The pieces broken out of it:
 *   nmail_config.h/.cpp  — MailConfig, config file I/O, password encryption
 *   mail_worker.h/.cpp   — MailWorker, the IMAP worker thread
 *   mail_widgets.h/.cpp  — FolderView sidebar and EmailListView widgets
 *   mail_format.h/.cpp   — Markdown/Document/HTML conversion, header card
 *   outgoing_mail.h/.cpp — OutgoingMail, the message being composed
 *   mail_debug.h         — mail_dbg() logging macro
 */

#include "nanogui/widget.h"
#include <nanogui/nanogui.h>
#include <nanogui/opengl.h>
#include <nanogui/scrollpanel.h>
#include <nanogui/zoomscrollpanel.h>
#include <nanogui/split.h>
#include <nanogui/layout.h>
#include <nanogui/icons.h>
#include <nanogui/texteditor.h>
#include <nanogui/textbox.h>
#include <nanogui/menu.h>
#include <nanogui/label.h>
#include <nanogui/button.h>
#include <nanogui/messagedialog.h>
#include <nanogui/spinner.h>
#include <nanogui/autocomplete.h>
#include <GLFW/glfw3.h>
#include <iostream>
#include <fstream>
#include <functional>
#include <iterator>
#include <vector>
#include <string>
#include <sstream>
#include <array>
#include <initializer_list>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <set>
#include <algorithm>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <deque>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <csignal>

#include "imap_client.h"

#include "mail_debug.h"
#include "smtp_client.h"
#include "outgoing_mail.h"
#include "message_arena.h"
#include "http_fetch.h"
#include "htmldocument.h"
#include "attachment_widgets.h"
#include "contacts.h"
#include <memory>
#include <cstdlib>
#include <cerrno>
#include <cstdint>
#ifdef _WIN32
#include <direct.h>
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#endif
#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <libgen.h>
#endif
#include <stb_image.h>
#include "nmail_icon.h"
#include "heif_decode.h"
#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#endif
#include "../ext/glfw/deps/stb_image_write.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
#include "attachment_copy.h"
#include "nmail_config.h"
#include "mail_worker.h"
#include "mail_widgets.h"
#include <nanogui/toolbar.h>
#include "mail_format.h"

using namespace nanogui;

/* Give the window the nmail logo.  Works on Windows and X11; GLFW documents
   this as unsupported on macOS (the bundle icon is used) and on Wayland. */
static void set_window_icon(GLFWwindow *win) {
#if !defined(__APPLE__)
    std::vector<GLFWimage> images;
    std::vector<unsigned char *> pixels;
    for (const NmailIconBlob &blob : nmail_icon_pngs) {
        int w = 0, h = 0, ch = 0;
        unsigned char *px = stbi_load_from_memory(blob.data, (int)blob.size,
                                                  &w, &h, &ch, 4);
        if (!px) continue;
        pixels.push_back(px);
        GLFWimage img;
        img.width  = w;
        img.height = h;
        img.pixels = px;
        images.push_back(img);
    }
    if (!images.empty())
        glfwSetWindowIcon(win, (int)images.size(), images.data());
    for (unsigned char *px : pixels)
        stbi_image_free(px);
#else
    (void)win;
#endif
}

/* Launched from Finder a bundle gets "/" as its working directory, but
   theme.cpp loads "resources/NotoColorEmoji.ttf" relative to it.  Point the
   CWD at Contents/Resources, where the CMake bundle rules put the faces. */
static void chdir_to_bundle_resources() {
#ifdef __APPLE__
    char exe[4096];
    uint32_t len = sizeof(exe);
    if (_NSGetExecutablePath(exe, &len) != 0) return;
    /* <bundle>/Contents/MacOS/nmail -> <bundle>/Contents/Resources */
    std::string dir = dirname(exe);            /* .../Contents/MacOS   */
    std::string res = dir + "/../Resources";
    if (::chdir(res.c_str()) != 0)
        std::cerr << "[nmail] could not chdir to " << res << std::endl;
#endif
}

// ---------------------------------------------------------------------------
// Attachment helpers that stay with MailApp (position mapping).
// ---------------------------------------------------------------------------

/* Widget::absolute_position walks m_pos and does not see ZoomScrollPanel's
 * pan/zoom draw transform. Map a logical screen point to where it is drawn. */
static Vector2i visual_screen_pos(const Widget *w, const Vector2i &logical_abs) {
    const ZoomScrollPanel *zsp = nullptr;
    for (const Widget *p = w; p && !zsp; p = p->parent())
        zsp = dynamic_cast<const ZoomScrollPanel *>(p);
    if (!zsp)
        return logical_abs;
    Vector2i zsp_abs = zsp->absolute_position();
    Vector2i rel = logical_abs - zsp_abs;
    double z = zsp->zoom();
    auto pan = zsp->pan_offset();
    return zsp_abs + Vector2i(
        (int)std::lround(pan.x() + rel.x() * z),
        (int)std::lround(pan.y() + rel.y() * z));
}

// ---------------------------------------------------------------------------
// AccountSession — one IMAP/SMTP account and the connection that serves it.
// Every configured account has one, and they run concurrently (see Accounts).
// ---------------------------------------------------------------------------
class AccountSession {
public:
    MailAccount              config;
    std::unique_ptr<MailWorker> worker = std::make_unique<MailWorker>();
    std::vector<MailFolder>  folders;
    std::string              current_folder;   // folder whose list is on screen (meaningful only while active)
    std::string              wanted_folder;     // folder the user last clicked, for this account
    bool                     folder_loading = false;
    bool                     older_inflight = false;
    /* Folder whose oldest message is already in the list: hitting the
     * bottom must not ask again until the folder is reloaded. */
    std::string              older_exhausted;
    /* After a failed or abandoned older-page request, wait until this
     * glfwGetTime() before asking again (the list fires every frame). */
    double                   older_retry_at = 0.0;
    bool                     move_inflight  = false;
    int                      moves_left     = 0;   // a batch's MOVEs still to land
    /* UID of a message we just MOVE'd. The server's EXPUNGE echo of that
     * MOVE must not run on_expunged after we have already removed the row. */
    std::string              local_expunge_folder;
    uint32_t                 local_expunge_uid = 0;
    /* The one UI copy of each folder's message list. The on-screen list
     * is summary_cache[current_folder], not a second vector. Bodies live
     * in MailApp::m_body_cache. Dropped on Refresh or reconnect. */
    std::map<std::string, std::vector<MailSummary>> summary_cache;

    std::string id() const { return config.id(); }
    std::string display_name() const { return config.display_name(); }

    std::vector<MailSummary> &messages(const std::string &folder) {
        return summary_cache[folder];
    }

    /* Trash/Junk destination from this account's folder list. */
    std::string dest_folder(const std::string &kind) const;
    /* First folder whose name matches an entry of `names`, else fallback. */
    std::string mailbox_named(const std::vector<std::string> &names,
                              const std::string &fallback) const;
    /* Existing Sent mailbox by name, or "Sent Messages" when none matches. */
    std::string sent_mailbox() const;
    /* \Drafts when the server flagged one, else a familiar name. */
    std::string drafts_folder() const;
    /* \Sent when the server flagged one, else sent_mailbox(). */
    std::string sent_folder() const;

private:
    std::string folder_flagged(const std::string &use) const;
};

static std::string lower_copy(std::string s) {
    for (char &c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

std::string AccountSession::dest_folder(const std::string &kind) const {
    /* Before LIST has succeeded there is nothing to match against; do not
     * fabricate a mailbox name (TRYCREATE would then create it). */
    if (folders.empty()) return "";
    std::string want = lower_copy(kind);
    for (const auto &f : folders) {
        std::string low = lower_copy(f.name);
        size_t p = low.find_last_of("/.");
        std::string leaf = (p == std::string::npos) ? low : low.substr(p + 1);
        if (leaf == want) return f.name;
    }
    std::vector<std::string> keys;
    if (want == "trash") keys = {"trash","deleted","deleted messages","bin"};
    else if (want == "junk") keys = {"junk","spam","junk email","bulk mail"};
    else keys = {want};
    for (const std::string &k : keys) {
        for (const auto &f : folders) {
            std::string low = lower_copy(f.name);
            size_t p = low.find_last_of("/.");
            std::string leaf = (p == std::string::npos) ? low : low.substr(p + 1);
            if (leaf.find(k) != std::string::npos) return f.name;
            if (low.find(k) != std::string::npos) return f.name;
        }
    }
    return kind;
}

std::string AccountSession::mailbox_named(const std::vector<std::string> &names,
                                         const std::string &fallback) const {
    for (const std::string &want : names) {
        for (const MailFolder &f : folders)
            if (lower_copy(f.name) == want) return f.name;
    }
    return fallback;
}

std::string AccountSession::sent_mailbox() const {
    const MailFolder *exact = nullptr;
    const MailFolder *other = nullptr;
    for (const MailFolder &f : folders) {
        std::string n = lower_copy(f.name);
        if (n == "sent messages") { exact = &f; break; }
        if (!other && (n == "sent" || n == "sent mail" || n == "sent items"))
            other = &f;
    }
    if (exact) return exact->name;
    if (other) return other->name;
    return "Sent Messages";
}

std::string AccountSession::folder_flagged(const std::string &use) const {
    std::string want = lower_copy(use);
    if (want.empty()) return {};
    for (const MailFolder &f : folders)
        if (lower_copy(f.attrs).find(want) != std::string::npos)
            return f.name;
    return {};
}

std::string AccountSession::drafts_folder() const {
    std::string flagged = folder_flagged("\\Drafts");
    if (!flagged.empty()) return flagged;
    return mailbox_named({"drafts", "draft"}, "Drafts");
}

std::string AccountSession::sent_folder() const {
    std::string flagged = folder_flagged("\\Sent");
    if (!flagged.empty()) return flagged;
    return sent_mailbox();
}

/* The accounts this process is connected to, and which one's folder is on
 * screen. add() only constructs a session; the app starts the worker. */
class Accounts {
public:
    AccountSession *find(const std::string &id) {
        for (auto &a : m_sessions)
            if (a->id() == id) return a.get();
        return nullptr;
    }
    const AccountSession *find(const std::string &id) const {
        return const_cast<Accounts *>(this)->find(id);
    }

    /* Before any folder has been selected (or after the active account was
     * removed), returns a never-connected placeholder. Every field on it
     * reads as "nothing selected". */
    AccountSession &current() {
        if (AccountSession *a = find(m_current_id)) return *a;
        return m_none;
    }
    const AccountSession &current() const {
        return const_cast<Accounts *>(this)->current();
    }

    const std::string &current_id() const { return m_current_id; }
    void set_current_id(const std::string &id) { m_current_id = id; }

    bool empty() const { return m_sessions.empty(); }
    size_t size() const { return m_sessions.size(); }
    AccountSession *front() {
        return m_sessions.empty() ? nullptr : m_sessions.front().get();
    }
    AccountSession *operator[](size_t i) { return m_sessions.at(i).get(); }
    const AccountSession *operator[](size_t i) const { return m_sessions.at(i).get(); }

    AccountSession &add(const MailAccount &ma) {
        auto session = std::make_unique<AccountSession>();
        session->config = ma;
        AccountSession &acct = *session;
        m_sessions.push_back(std::move(session));
        return acct;
    }
    void remove(const std::string &id) {
        if (m_current_id == id) m_current_id.clear();
        m_sessions.erase(std::remove_if(m_sessions.begin(), m_sessions.end(),
            [&](const std::unique_ptr<AccountSession> &a) { return a->id() == id; }),
            m_sessions.end());
    }

    using iterator = std::vector<std::unique_ptr<AccountSession>>::iterator;
    using const_iterator = std::vector<std::unique_ptr<AccountSession>>::const_iterator;
    iterator begin() { return m_sessions.begin(); }
    iterator end() { return m_sessions.end(); }
    const_iterator begin() const { return m_sessions.begin(); }
    const_iterator end() const { return m_sessions.end(); }

private:
    std::vector<std::unique_ptr<AccountSession>> m_sessions;
    std::string m_current_id;
    AccountSession m_none;
};

/* Accounts dialog. Edits `config` and writes amail.config. On a successful
 * save it calls on_saved so the app can reconcile live sessions; it does
 * not start or stop workers itself. `close` disposes the window. */
class Preferences {
public:
    static void show(Widget *parent, MailConfig &config,
                     const std::string &contacts_path,
                     const std::function<void()> &on_saved,
                     const std::function<void(Window *)> &close);
};

// ---------------------------------------------------------------------------
// MailApp — the application
// ---------------------------------------------------------------------------
class MailApp : public Screen {
public:
    FolderView   *m_folder_view = nullptr;
    EmailListView *m_email_list = nullptr;
    ZoomScrollPanel *m_view_scroll = nullptr;
    HtmlDocument *m_view        = nullptr;
    Label        *m_status      = nullptr;
    Label        *m_compress_label = nullptr;
    IndeterminateBar *m_load_bar = nullptr;
    Button       *m_theme_btn   = nullptr;
    Button       *m_compose_btn = nullptr;
    Button       *m_reply_btn   = nullptr;
    Button       *m_fwd_btn     = nullptr;
    Button       *m_save_btn    = nullptr;
    Button       *m_images_btn  = nullptr;
    Button       *m_trash_btn   = nullptr;
    Button       *m_junk_btn    = nullptr;
    Button       *m_restore_btn = nullptr;
    /* Message-list filter bar. Date and Attachment are exclusive sort
     * keys; Unread composes with either. VIP is a placeholder. */
    Button       *m_sort_date_btn   = nullptr;
    Button       *m_sort_unread_btn = nullptr;
    Button       *m_sort_attach_btn = nullptr;
    Button       *m_sort_vip_btn    = nullptr;
    Button       *m_sort_dir_btn    = nullptr;
    bool         m_sort_by_size     = false;
    bool         m_filter_unread    = false;
    bool         m_filter_attach    = false;
    bool         m_sort_desc        = true;

    MailConfig  m_config;
    bool        m_config_loaded = false;
    bool        m_dark          = false;

    /* One session per configured account; all connect and poll at once.
     * current_id() names whichever account's folder is on screen
     * (shown() / m_email_list / m_view below are shared, singular UI --
     * only one account's message list is ever visible at a time). */
    Accounts m_accounts;
    /* Raw RFC822 bodies for every account, packed into one capped slab. */
    MessageArena m_body_cache;

    AccountSession *account(const std::string &id) { return m_accounts.find(id); }
    const AccountSession *account(const std::string &id) const { return m_accounts.find(id); }
    AccountSession &current_acct() { return m_accounts.current(); }
    const AccountSession &current_acct() const { return m_accounts.current(); }
    const std::string &current_id() const { return m_accounts.current_id(); }
    void set_current_id(const std::string &id) { m_accounts.set_current_id(id); }

    /* On-screen folder. Same vector as summary_cache[current_folder]. */
    std::vector<MailSummary> &shown() {
        AccountSession &acct = current_acct();
        return acct.messages(acct.current_folder);
    }
    const std::vector<MailSummary> &shown() const {
        return const_cast<MailApp*>(this)->shown();
    }

    std::string              m_filter;
    uint32_t                 m_loading_uid = 0;
    MailMessage              m_current_message;
    bool                     m_has_message = false;
    /* Preview is not built on GLFW_REPEAT: the list highlight moves
     * immediately, HTML parse / IMAP FETCH wait until the selected seq
     * has been idle for kPreviewSettleSec. */
    uint32_t                 m_pending_uid = 0;
    uint32_t                 m_rendered_uid = 0;
    /* Open the composer once this UID's body arrives. */
    uint32_t                 m_compose_after_uid = 0;
    /* Stay unread while this message remains the one on screen. */
    uint32_t                 m_hold_unread_uid = 0;
    double                   m_preview_settle_at = 0.0;
    EmailData                m_pending_email;
    static constexpr double  kPreviewSettleSec = 0.10;
    /* Dwell time before a viewed message is flagged \Seen on the server. */
    static constexpr double  kMarkReadSec = 2.0;

    /* ---- inline/remote images in the reading pane ---- */
    std::unordered_map<std::string, int>         m_img_tex;        // src -> nvg id
    std::unordered_map<std::string, std::string> m_remote_bytes;   // url -> bytes
    /* HTML bodies of open composers; re-bound when a remote image lands.
     * Each removes itself when its window goes (ComposeBodySlot). */
    std::vector<HtmlDocument *>                  m_compose_docs;
    std::unordered_set<std::string>              m_remote_pending;
    std::unordered_set<std::string>              m_remote_failed;
    std::unordered_set<std::string>              m_doc_remotes;
    std::deque<std::string>                      m_fetch_queue;
    int                                          m_fetch_inflight = 0;
    static const int                             kMaxInflight = 4;
    std::shared_ptr<bool>                        m_alive = std::make_shared<bool>(true);
    bool                     m_show_remote_images = false;  // user opt-in
    bool                     m_has_remote_images  = false;  // current msg refs

    /* One slab serves every account. Key is "<account>|<folder>|U<uid>". */
    static std::string acct_prefix(const AccountSession &a) {
        return a.config.id() + "|";
    }
    static std::string body_key(const AccountSession &a, const std::string &folder,
                                uint32_t uid) {
        return acct_prefix(a) + folder + "|U" + std::to_string(uid);
    }
    static std::string body_key(const AccountSession &a, const std::string &folder,
                                const MailSummary &s) {
        return body_key(a, folder, s.uid);
    }
    static std::string body_key(const AccountSession &a, const std::string &folder,
                                const EmailData &d) {
        return body_key(a, folder, d.uid);
    }
    /* Every cache helper below takes an explicit AccountSession& so callback
     * handlers (which may be reporting for a background, not-currently-
     * viewed account) always update *that* account's cache. Overloads
     * without an account default to current_acct() -- the account whose
     * folder is on screen -- for the UI-driven call sites (viewport
     * prefetch, render, selection) that only ever act on what's visible. */

    bool body_has(const AccountSession &acct, const std::string &folder, uint32_t uid) const {
        return uid && m_body_cache.contains(body_key(acct, folder, uid));
    }
    bool body_has(const std::string &folder, uint32_t uid) const {
        return body_has(current_acct(), folder, uid);
    }
    bool body_has(const std::string &folder, const EmailData &d) const { return body_has(folder, d.uid); }
    /* Hit copies the raw bytes out of the slab and parses them. The slab
     * stays the only long-lived copy; the returned message is the caller's. */
    bool body_get(const AccountSession &acct, const std::string &folder,
                  uint32_t uid, MailMessage &out) const {
        if (!uid) return false;
        std::string raw;
        if (!m_body_cache.get(body_key(acct, folder, uid), raw)) return false;
        MailMessage msg;
        if (!parse_rfc822_message(std::move(raw), msg)) return false;
        out = std::move(msg);
        return true;
    }
    void body_put(AccountSession &acct, const std::string &folder, uint32_t uid, const MailMessage &msg) {
        if (msg.raw.empty() || !uid) return;
        m_body_cache.put(body_key(acct, folder, uid), msg.raw);
    }
    void body_put(const std::string &folder, uint32_t uid, const MailMessage &msg) {
        body_put(current_acct(), folder, uid, msg);
    }
    void body_put(const std::string &folder, const EmailData &d, const MailMessage &msg) { body_put(folder, d.uid, msg); }

    void drop_expunged_bodies(AccountSession &acct, const std::string &folder, uint32_t uid) {
        if (uid) m_body_cache.erase(body_key(acct, folder, uid));
    }
    std::string m_status_base;

    ContactStore m_contacts;

    static const std::string &contacts_path() {
        static const std::string p = config_file("contacts.json");
        return p;
    }

    /* Every correspondent we see becomes a completion candidate. */
    void harvest(const std::vector<MailSummary> &sums) {
        for (const MailSummary &s : sums)
            m_contacts.observe(s.from, s.from_addr);
    }
    void harvest(const MailMessage &msg) {
        m_contacts.observe(msg.from, msg.from_addr);
        m_contacts.observe_header(msg.to);
    }
    std::string m_hover_url;
    /* Header recipients the user has clicked to reveal, lowercased.
     * Reset whenever a different message is rendered. */
    std::set<std::string> m_expanded_addrs;

    PopupMenu *m_att_popup = nullptr;
    PopupMenu *m_msg_popup = nullptr;
    struct AttTemp { std::string file; std::string dir; };
    std::vector<AttTemp> m_att_temps;
    bool     m_att_preview = false;
    Vector2f m_att_preview_scroll{0.f, 0.f};
    std::string m_att_preview_name;
    struct GalleryItem {
        size_t att_index = 0;
        bool   decodable = false;
    };
    std::vector<GalleryItem> m_gallery;
    int m_gallery_sel = -1;

    /* Taskbar: one button per open dialog, bottom-right of the root window.
     * Windows opt in by carrying one of the ids below. */
    Widget *m_taskbar = nullptr;
    std::vector<Window *> m_task_order;   // stable creation order

    static bool taskbar_kind(const std::string &id, int &icon,
                             std::string &tip) {
        if (id == "nmail-prefs")   { icon = FA_SLIDERS_H; tip = "Preferences";  return true; }
        if (id == "nmail-compose") { icon = FA_PEN;       tip = "New Message";  return true; }
        if (id == "nmail-reply")   { icon = FA_REPLY;     tip = "Reply";        return true; }
        if (id == "nmail-forward") { icon = FA_SHARE;     tip = "Forward";      return true; }
        return false;
    }

    /* Single exit for the dialogs the taskbar tracks.  Dispose once the event
     * stack has unwound, then refresh the buttons and ask for a frame: the
     * taskbar syncs during draw(), and closing a window does not by itself
     * request a redraw. */
    void close_dialog(Window *win) {
        if (!win) return;
        auto alive = m_alive;
        nanogui::async([this, win, alive] {
            if (!*alive) return;
            /* By pointer only: a second close of the same window may run
             * after the first was freed. */
            if (win && is_live_window(win)) win->dispose();
            sync_taskbar();
            redraw();
        });
        redraw();
        glfwPostEmptyEvent();
    }

    bool is_live_window(const Window *w) const {
        for (const Widget *c : children())
            if (c == w) return true;
        return false;
    }

    /* Rebuild the buttons when the set of open dialogs changes.  Driven off
     * the live child list rather than close callbacks, so a window disposed
     * by any route simply stops appearing. */
    void sync_taskbar() {
        if (!m_taskbar) return;

        std::vector<Window *> live;
        for (Widget *c : children()) {
            auto *w = dynamic_cast<Window *>(c);
            if (!w || w->is_root() || dynamic_cast<Popup *>(w) || !w->visible())
                continue;
            int icon; std::string tip;
            if (taskbar_kind(w->id(), icon, tip)) live.push_back(w);
        }

        /* children() gets reordered every time a window is raised, so keep
         * our own order: drop the closed, append the newly opened. */
        std::vector<Window *> order;
        for (Window *w : m_task_order)
            if (std::find(live.begin(), live.end(), w) != live.end())
                order.push_back(w);
        for (Window *w : live)
            if (std::find(order.begin(), order.end(), w) == order.end())
                order.push_back(w);

        if (order == m_task_order &&
            m_taskbar->child_count() == (int)order.size())
            return;                                  // nothing changed
        m_task_order = order;

        while (m_taskbar->child_count() > 0)
            m_taskbar->remove_child_at(m_taskbar->child_count() - 1);

        for (Window *w : m_task_order) {
            int icon = 0; std::string tip;
            taskbar_kind(w->id(), icon, tip);
            Button *b = new Button(m_taskbar, "", icon);
            b->set_tooltip(tip);
            b->set_fixed_size(Vector2i(30, 22));
            /* Hold a reference: a disposed window cannot be freed (and its
             * address reused by a new window) while this button exists. */
            ref<Window> wref(w);
            b->set_callback([this, wref]() mutable {
                Window *w = wref.get();
                /* The window may have been disposed between the rebuild that
                 * created this button and the click. */
                if (!is_live_window(w)) { sync_taskbar(); return; }
                w->set_visible(true);
                move_window_to_front(w);
                w->request_focus();
                sync_taskbar();
                redraw();
            });
        }
        perform_layout();
    }

    static std::string link_domain(const std::string &url) {
        std::string s = url;
        // trim whitespace
        size_t b = s.find_first_not_of(" \t\r\n");
        size_t e = s.find_last_not_of(" \t\r\n");
        if (b == std::string::npos) return "";
        s = s.substr(b, e - b + 1);
        std::string low; low.reserve(s.size());
        for (char c : s) low.push_back((char)std::tolower((unsigned char)c));
        std::string host;
        if (low.rfind("http://", 0) == 0) host = s.substr(7);
        else if (low.rfind("https://", 0) == 0) host = s.substr(8);
        else if (low.rfind("mailto:", 0) == 0) {
            size_t at = s.find('@');
            if (at != std::string::npos) {
                size_t end = s.find_first_of(" ?#", at);
                host = s.substr(at + 1, end == std::string::npos ? std::string::npos : end - at - 1);
                // strip trailing > etc
                while (!host.empty() && (host.back() == '>' || host.back() == '"' || host.back() == '\'')) host.pop_back();
                if (host.rfind("www.", 0) == 0) host = host.substr(4);
                return host;
            }
            return s.substr(7);
        } else {
            // unknown scheme - return as-is up to slash
            host = s;
        }
        // cut at / ? # first: an '@' in the path is not userinfo
        size_t end = host.find_first_of("/?#");
        if (end != std::string::npos) host = host.substr(0, end);
        // strip userinfo if present
        size_t at = host.rfind('@');
        if (at != std::string::npos) host = host.substr(at + 1);
        // strip port
        size_t colon = host.find(':');
        if (colon != std::string::npos) host = host.substr(0, colon);
        if (host.rfind("www.", 0) == 0) host = host.substr(4);
        return host;
    }
    void set_status(const std::string &s) {
        m_status_base = s;
        if (m_hover_url.empty() && m_status) m_status->set_caption(s);
    }
    std::string compressSuffix() const {
        return current_acct().worker->is_compressed() ? " \u00B7 DEFLATE" : "";
    }
    void update_compress_badge() {
        bool comp = current_acct().worker->is_compressed();
        if (m_compress_label) {
            m_compress_label->set_visible(comp);
            if (comp) {
                m_compress_label->set_caption("DEFLATE");
                m_compress_label->set_color(Color(40, 160, 60, 255));
            } else {
                m_compress_label->set_caption("");
            }
            // re-layout statusbar if visibility changed
            if (m_compress_label->parent()) perform_layout();
        }
    }
    /* Folder-open busy flag + optional status-bar indeterminate bar. */
    void set_folder_busy(bool busy, const std::string &msg = "") {
        current_acct().folder_loading = busy;
        if (m_load_bar) {
            if (busy) m_load_bar->start();
            else      m_load_bar->stop();
        }
        if (!msg.empty()) set_status(msg);
        redraw();
    }
    void handle_link_hover(const std::string &url) {
        if (url.empty()) {
            m_hover_url.clear();
            if (m_status) m_status->set_caption(m_status_base.empty() ? "Ready" : m_status_base);
            return;
        }
        if (url.compare(0, std::strlen(kAddrScheme), kAddrScheme) == 0) {
            const std::string addr = url.substr(std::strlen(kAddrScheme));
            std::string low_a = addr;
            for (char &c : low_a) c = (char)std::tolower((unsigned char)c);
            m_hover_url.clear();
            if (m_status)
                m_status->set_caption(m_expanded_addrs.count(low_a)
                                          ? "Click to show the display name"
                                          : "Click to show " + addr);
            return;
        }
        std::string low; low.reserve(url.size());
        for (char c : url) low.push_back((char)std::tolower((unsigned char)c));
        bool is_http = (low.rfind("http://", 0) == 0 || low.rfind("https://", 0) == 0);
        if (!is_http) {
            // non-HTTP links (e.g. mailto) keep normal status; don't show hover
            m_hover_url.clear();
            if (m_status) m_status->set_caption(m_status_base.empty() ? "Ready" : m_status_base);
            return;
        }
        std::string dom = link_domain(url);
        if (dom.empty()) dom = url;
        m_hover_url = url;
        if (m_status) m_status->set_caption("Open link to " + dom);
    }
    void update_move_buttons() {
        const std::string &cur_folder = current_acct().current_folder;
        bool has_sel = m_email_list && m_email_list->selected_uid() != 0
                       && !cur_folder.empty() && !current_acct().move_inflight;
        auto lower = [](std::string s) {
            for (char &c : s) c = (char)std::tolower((unsigned char)c);
            return s;
        };
        std::string curLow = lower(cur_folder);
        std::string trashDest = cur_folder.empty() ? "" : current_acct().dest_folder("Trash");
        std::string junkDest  = cur_folder.empty() ? "" : current_acct().dest_folder("Junk");
        bool trashSame = !trashDest.empty() && lower(trashDest) == curLow;
        bool junkSame  = !junkDest.empty() && lower(junkDest) == curLow;
        bool in_trash_or_junk = trashSame || junkSame;
        if (m_trash_btn) m_trash_btn->set_enabled(has_sel && !trashSame);
        if (m_junk_btn)  m_junk_btn->set_enabled(has_sel && !junkSame);
        if (m_restore_btn) m_restore_btn->set_enabled(has_sel && in_trash_or_junk);
        /* While viewing Trash/Junk, hide the trash/junk buttons and show
         * a single "restore to Inbox" button instead. */
        bool vis_changed = false;
        if (m_trash_btn && m_trash_btn->visible() == in_trash_or_junk) {
            m_trash_btn->set_visible(!in_trash_or_junk); vis_changed = true;
        }
        if (m_junk_btn && m_junk_btn->visible() == in_trash_or_junk) {
            m_junk_btn->set_visible(!in_trash_or_junk); vis_changed = true;
        }
        if (m_restore_btn && m_restore_btn->visible() != in_trash_or_junk) {
            m_restore_btn->set_visible(in_trash_or_junk); vis_changed = true;
        }
        if (vis_changed) perform_layout();
        // keep tooltips reflecting resolved destination
        if (m_trash_btn) m_trash_btn->set_tooltip(has_sel && !trashDest.empty()
            ? "Move to " + trashDest + " (Delete)" : "Move to Trash (Delete)");
        if (m_junk_btn)  m_junk_btn->set_tooltip(has_sel && !junkDest.empty()
            ? "Move to " + junkDest : "Move to Junk / Spam");
    }
    void move_selected_to(const std::string &kind) {
        AccountSession &acct = current_acct();
        if (acct.move_inflight) return;
        if (!m_email_list) return;
        const std::vector<uint32_t> uids = m_email_list->selected_uids();
        if (uids.empty()) { set_status("No message selected"); return; }
        if (acct.current_folder.empty()) return;
        std::string dest = current_acct().dest_folder(kind);
        if (dest.empty()) { set_status("No " + kind + " folder found"); return; }
        auto lower = [](std::string s){ for(char &c:s) c=(char)std::tolower((unsigned char)c); return s; };
        if (lower(dest) == lower(acct.current_folder)) {
            set_status("Already in " + dest);
            return;
        }
        acct.move_inflight = true;
        acct.moves_left = (int)uids.size();
        update_move_buttons();
        set_status(uids.size() == 1 ? "Moving to " + dest + "..."
                   : "Moving " + std::to_string(uids.size()) + " messages to " + dest + "...");
        acct.worker->cancel_seen();
        /* The worker runs them in order, one cb_moved each */
        for (uint32_t uid : uids)
            acct.worker->move_message(acct.current_folder, uid, dest);
    }
    void on_moved(const std::string &account_id, const std::string &folder, uint32_t uid,
                 const std::string &dest) {
        AccountSession *acct_ptr = account(account_id);
        if (!acct_ptr || !uid) return;
        AccountSession &acct = *acct_ptr;
        if (acct.moves_left > 0) --acct.moves_left;
        acct.move_inflight = acct.moves_left > 0;
        const bool batch_done = !acct.move_inflight;
        if (is_unseen(acct, folder, uid)) {
            bump_folder_unseen(acct, account_id, folder, -1);
            bump_folder_unseen(acct, account_id, dest, +1);
        }
        auto remove_uid = [&](std::vector<MailSummary> &vec) {
            vec.erase(std::remove_if(vec.begin(), vec.end(),
                [&](const MailSummary &s){ return s.uid == uid; }), vec.end());
        };
        const bool viewing_source =
            account_id == current_id() &&
            folder == acct.wanted_folder && folder == acct.current_folder;
        /* One list: the cache entry is the on-screen vector when this
         * folder is current, so remove it once. */
        auto it = acct.summary_cache.find(folder);
        if (it != acct.summary_cache.end())
            remove_uid(it->second);
        drop_expunged_bodies(acct, folder, uid);
        acct.local_expunge_folder = folder;
        acct.local_expunge_uid = uid;
        if (!viewing_source) {
            set_status("Moved to " + dest);
            update_move_buttons();
            redraw();
            return;
        }
        if (m_compose_after_uid == uid) m_compose_after_uid = 0;
        if (m_hold_unread_uid == uid) m_hold_unread_uid = 0;
        if (m_rendered_uid == uid) {
            m_has_message = false;
            m_rendered_uid = 0;
            m_reply_btn->set_enabled(false);
            if (m_fwd_btn) m_fwd_btn->set_enabled(false);
            if (m_save_btn) m_save_btn->set_enabled(false);
            m_images_btn->set_enabled(m_show_remote_images);
            Document doc;
            parse_markdown(doc, "*Message moved to " + dest + "*", view_text_color(), 18.f);
            m_view->set_document(std::move(doc));
            m_view_scroll->set_scroll(0.0f);
        }
        if (m_loading_uid == uid) m_loading_uid = 0;
        if (m_pending_uid == uid) { m_pending_uid = 0; m_preview_settle_at = 0; }
        bool removed = m_email_list && m_email_list->remove(uid);
        /* A batch: only once the last one lands does the list's selection
         * open in the reading pane */
        if (removed && m_email_list && batch_done) {
            if (m_email_list->selection_count() > 1) {
                on_multi_selected(m_email_list->selection_count());
            } else if (const EmailData* nd = m_email_list->selected_data()) {
                int nidx = m_email_list->selected_index();
                on_email_selected(nidx, *nd);
            }
        }
        if (m_email_list && m_email_list->emails().empty()) {
            m_has_message = false;
            m_rendered_uid = 0;
            m_pending_uid = 0;
            Document doc;
            parse_markdown(doc, "*No messages*", view_text_color(), 18.f);
            m_view->set_document(std::move(doc));
        }
        set_status(batch_done ? "Moved to " + dest
                              : "Moving to " + dest + ": " + std::to_string(acct.moves_left) + " left...");
        update_move_buttons();
        redraw();
    }

    /* Wire one account's worker callbacks (each closes over its own account
     * id, which is how every handler below learns which account a given
     * IMAP event came from without MailWorker itself knowing about
     * multi-account at all). */
    void wire_worker(AccountSession &acct) {
        const std::string id = acct.config.id();
        MailWorker &w = *acct.worker;
        w.cb_folders = [this, id](const std::vector<MailFolder> &folders) {
            on_folders(id, folders);
        };
        w.cb_summaries = [this, id](const std::string &folder,
                                    const std::vector<MailSummary> &sums) {
            on_summaries(id, folder, sums);
        };
        w.cb_auto_summaries = [this, id](const std::string &folder,
                                         const std::vector<MailSummary> &sums) {
            on_auto_summaries(id, folder, sums);
        };
        w.cb_unseen = [this, id](const std::string &folder, int unseen) {
            on_mailbox_unseen(id, folder, unseen);
        };
        w.cb_older = [this, id](const std::string &folder,
                                const std::vector<MailSummary> &sums) {
            on_older(id, folder, sums);
        };
        w.cb_body = [this, id](const std::string &folder, uint32_t uid,
                               const MailMessage &msg) {
            on_body(id, folder, uid, msg);
        };
        w.cb_prefetched = [this, id](const std::string &folder, uint32_t uid,
                                     const MailMessage &msg,
                                     const std::string &preview) {
            on_prefetched(id, folder, uid, msg, preview);
        };
        w.cb_error = [this, id](const std::string &title, const std::string &msg) {
            on_worker_error(id, title, msg);
        };
        w.cb_status = [this, id](const std::string &msg, const std::string &folder) {
            /* A late "Opening Trash..." must not overwrite Inbox after a
             * folder click.  While a folder is loading, ignore untagged
             * status (Connected/Ready) as well. */
            AccountSession *acct = account(id);
            if (!acct) return;
            if (!folder.empty() && folder != acct->wanted_folder) return;
            if (acct->folder_loading && folder.empty()) return;
            std::string out = m_accounts.size() > 1
                ? acct->config.display_name() + ": " + msg : msg;
            if (acct->worker->is_compressed() && msg.rfind("Connected",0)==0)
                out += " · DEFLATE";
            set_status(out);
            update_compress_badge();
        };
        w.cb_progress = [this, id](const std::string &folder, size_t done, size_t total) {
            /* The shared load bar/progress text stays tied to whichever
             * account is on screen -- a background account's fetch
             * progress would otherwise make the bar flicker between
             * unrelated accounts. */
            AccountSession *acct = account(id);
            if (!acct || id != current_id()) return;
            if (total == 0) {
                if (acct->older_inflight) {
                    acct->older_inflight = false;
                    /* Abandoned (folder not selected yet, stale
                     * connection): retry later, not on the next frame. */
                    acct->older_retry_at = glfwGetTime() + 2.0;
                    if (m_email_list) m_email_list->set_loading_more(false);
                }
                if (m_load_bar && !acct->folder_loading) m_load_bar->stop();
                return;
            }
            if (!folder.empty() && folder != acct->wanted_folder) return;
            const bool bytes = total >= (1u << 20);
            const bool counts = acct->folder_loading || acct->older_inflight;
            if (!bytes && !counts) return;
            /* A summary FETCH can contain a large literal. Don't let that
             * replace the message-count bar for an open or older page. */
            if (bytes && acct->folder_loading) return;
            if (m_load_bar)
                m_load_bar->set_progress(total ? (float)done / (float)total : 0.f);
            std::string prefix = m_accounts.size() > 1
                ? acct->config.display_name() + ": " : "";
            if (bytes) {
                auto mb = [](size_t n) {
                    char buf[32];
                    std::snprintf(buf, sizeof(buf), "%.1f MB", n / (1024.0 * 1024.0));
                    return std::string(buf);
                };
                set_status(prefix + "Loading message: " + mb(done) + " / " +
                           mb(total) + compressSuffix());
            } else if (acct->older_inflight && !acct->folder_loading) {
                set_status(prefix + "Loading older messages in " + folder + ": " +
                           std::to_string(done) + " / " + std::to_string(total) +
                           compressSuffix());
            } else {
                set_status(prefix + folder + ": " + std::to_string(done) + " / " +
                           std::to_string(total) + compressSuffix());
            }
            redraw();
        };
        w.cb_seen = [this, id](const std::string &folder, uint32_t uid) {
            on_seen(id, folder, uid);
        };
        w.cb_flag_seen = [this, id](const std::string &folder, uint32_t uid,
                                    bool seen) {
            on_remote_seen(id, folder, uid, seen);
        };
        w.cb_expunged = [this, id](const std::string &folder, uint32_t uid) {
            on_expunged(id, folder, uid);
        };
        w.cb_moved = [this, id](const std::string &folder, uint32_t uid,
                                const std::string &dest) {
            on_moved(id, folder, uid, dest);
        };
    }

    /* Create the runtime session for one configured account: sidebar
     * section, worker thread, callbacks -- then start connecting. Used both
     * at startup (one call per saved account) and when Preferences adds a
     * new account. */
    void apply_cache_limit(AccountSession &acct) {
        size_t bytes = (size_t)m_config.cache_limit_mb * 1024ull * 1024ull;
        m_body_cache.set_limit(bytes);
        if (acct.worker)
            acct.worker->set_max_body_bytes(bytes);
    }

    AccountSession &add_account_session(const MailAccount &ma) {
        AccountSession &acct = m_accounts.add(ma);
        m_folder_view->add_account(ma.id(), ma.display_name());
        wire_worker(acct);
        acct.worker->set_config(ma);
        acct.worker->set_check_interval_min(m_config.check_interval_min);
        apply_cache_limit(acct);
        acct.worker->start();
        acct.worker->connect();
        return acct;
    }

    /* Tear down one account's session: stop its worker thread and drop its
     * sidebar section (Preferences "remove account"). */
    void remove_account_session(const std::string &id) {
        AccountSession *acct = account(id);
        if (!acct) return;
        acct->worker->stop();
        m_body_cache.erase_prefix(acct_prefix(*acct));
        m_folder_view->remove_account(id);
        m_accounts.remove(id);
    }

    MailApp() : Screen(Vector2i(1100, 700), "nmail") {
        inc_ref();
        set_window_icon(glfw_window());
        // Theme — light background like macOS Mail (toggle with Ctrl/Cmd+T)
        set_theme_mode(ThemeMode::Light);
        m_theme->m_split_divider_width = 2;

        auto *root_flex = new FlexLayout(FlexDirection::Column,
                                         JustifyContent::FlexStart,
                                         AlignItems::Stretch, 0, 0);
        RootWindow *window = new RootWindow(this, root_flex);

        // ---- Toolbar ----
        // A macOS-Mail-style unified toolbar (nanogui::Toolbar): clusters
        // of related buttons grouped by whitespace; groups that do not fit
        // move into the overflow menu, the search box stays.
        Toolbar *toolbar = new Toolbar(window, 60);
        toolbar->set_icon_size(23);
        toolbar->set_gap(18);
        toolbar->set_padding(14, 0);

        ToolbarGroup *refresh_group = toolbar->add_group();
        Button *refresh_btn = refresh_group->add_button(FA_SYNC, "Refresh");
        refresh_btn->set_callback([this]() { do_refresh(); });

        ToolbarGroup *compose_group = toolbar->add_group();
        m_compose_btn = compose_group->add_button(FA_PEN, "Compose a new message");
        m_compose_btn->set_callback([this]() { show_compose(false); });

        ToolbarGroup *reply_group = toolbar->add_group();
        m_reply_btn = reply_group->add_button(FA_REPLY, "Reply to this message");
        m_reply_btn->set_enabled(false);
        m_reply_btn->set_callback([this]() { show_compose(true); });

        m_fwd_btn = reply_group->add_button(FA_SHARE, "Forward this message");
        m_fwd_btn->set_enabled(false);
        m_fwd_btn->set_callback([this]() { show_compose(false, true); });

        ToolbarGroup *message_group = toolbar->add_group();
        m_save_btn = message_group->add_button(FA_SAVE,
            "Save this email as .eml, or as .html to compare rendering\n"
            "against a browser (pick the format in the save dialog) (Ctrl+S)");
        m_save_btn->set_enabled(false);
        m_save_btn->set_callback([this]() { save_current_email(); });

        m_images_btn = message_group->add_button(FA_IMAGE,
            "Load remote images (off by default to block tracking pixels)");
        m_images_btn->set_flags(Button::ToggleButton);
        m_images_btn->set_enabled(false);
        /* change_callback, not callback: a ToggleButton only fires
         * callback() on the click that pushes it IN — the un-push click
         * would never reach us. */
        m_images_btn->set_change_callback([this](bool on) {
            m_show_remote_images = on;
            /* Toolbar toggles show their on state (accent tint). */
            m_images_btn->set_tooltip(on
                ? "Remote images on -- click to stop loading (cached stay)"
                : "Load remote images (off by default to block tracking pixels)");
            if (on) {
                /* Do not re-parse the HTML: bind_loaded_images() re-runs the
                 * resolver, which queues HTTP GETs and leaves placeholders
                 * until each texture arrives. */
                if (m_view)
                    m_view->bind_loaded_images();
                for (HtmlDocument *d : m_compose_docs)
                    d->bind_loaded_images();
                update_image_status();
            } else {
                /* Stop future loading: drop queued fetches that have not
                 * started.  In-flight ones still land in the cache, and
                 * everything already cached keeps showing — resolve_image()
                 * consults m_img_tex before the m_show_remote_images gate. */
                for (const std::string &u : m_fetch_queue)
                    m_remote_pending.erase(u);
                m_fetch_queue.clear();
            }
            redraw();
        });

        ToolbarGroup *move_group = toolbar->add_group();
        m_trash_btn = move_group->add_button(FA_TRASH, "Move to Trash (Delete)");
        m_trash_btn->set_enabled(false);
        m_trash_btn->set_callback([this]() { move_selected_to("Trash"); });

        m_junk_btn = move_group->add_button(FA_BROOM, "Move to Junk / Spam");
        m_junk_btn->set_enabled(false);
        m_junk_btn->set_callback([this]() { move_selected_to("Junk"); });

        /* Shown in place of trash/junk while viewing Trash or Junk. */
        m_restore_btn = move_group->add_button(FA_ARROW_UP, "Move back to Inbox");
        m_restore_btn->set_enabled(false);
        m_restore_btn->set_visible(false);
        m_restore_btn->set_callback([this]() { move_selected_to("Inbox"); });

        ToolbarGroup *settings_group = toolbar->add_group();
        Button *prefs_btn = settings_group->add_button(FA_COG, "Preferences");
        prefs_btn->set_callback([this]() { show_preferences(); });

        m_theme_btn = settings_group->add_button(FA_MOON, "Toggle dark mode (Ctrl+T)");
        m_theme_btn->set_callback([this]() {
            apply_theme_mode(m_dark ? ThemeMode::Light : ThemeMode::Dark);
        });

        // Flexible gap pushes the search box to the right edge of the bar.
        toolbar->add_flex_spacer();

        // Search box — press Enter to filter the message list
        TextBox *search_box = new TextBox(toolbar);
        search_box->set_min_width(200);
        search_box->set_placeholder("Search sender, address, or subject...");
        search_box->set_callback([this](const std::string &value) {
            m_filter = value;
            apply_filter(true);
            return true;
        });

        // ---- Horizontal split: sidebar | content ----
        Split *split = new Split(window, Split::Orientation::Horizontal);
        split->set_min_size(100);
        split->set_max_size({2048, 2048});
        split->set_keep_size_on_resize(true);
        root_flex->set_flex_item(split, FlexLayout::FlexItem(1.0f, 1.0f, 0));

        // ---- Left: FolderView sidebar ----
        m_folder_view = new FolderView(split, [this](const std::string &account_id, FolderItem *item) {
            on_folder_selected(account_id, item);
        });
        m_folder_view->set_min_width(250);

        // ---- Right side: inner Split  (email list | message pane) ----
        Split *inner_split = new Split(split, Split::Orientation::Horizontal);
        inner_split->set_min_size(100);
        inner_split->set_max_size({2048, 2048});
        inner_split->set_keep_size_on_resize(true);

        // ---- Middle: filter bar + email list ----
        Widget *list_pane = new Widget(inner_split);
        list_pane->set_min_width(280);
        auto *list_flex = new FlexLayout(FlexDirection::Column,
                                         JustifyContent::FlexStart,
                                         AlignItems::Stretch, 0, 0);
        list_pane->set_layout(list_flex);

        Toolbar *list_bar = new Toolbar(list_pane, 36);
        list_bar->set_icon_size(15);
        list_bar->set_gap(6);
        list_bar->set_padding(8, 0);

        ToolbarGroup *filter_group = list_bar->add_group();
        m_sort_date_btn = filter_group->add_button(FA_CLOCK, "Sort by date");
        m_sort_date_btn->set_flags(Button::ToggleButton);
        m_sort_date_btn->set_pushed(true);
        m_sort_date_btn->set_change_callback([this](bool on) {
            if (!on) { m_sort_date_btn->set_pushed(true); return; }
            m_sort_by_size = false;
            m_filter_attach = false;
            m_sort_attach_btn->set_pushed(false);
            sync_list_filter_bar();
            apply_filter(true);
            redraw();
        });

        m_sort_attach_btn = filter_group->add_button(FA_PAPERCLIP,
            "Attachments only, sorted by size");
        m_sort_attach_btn->set_flags(Button::ToggleButton);
        m_sort_attach_btn->set_change_callback([this](bool on) {
            if (!on) { m_sort_attach_btn->set_pushed(true); return; }
            m_sort_by_size = true;
            m_filter_attach = true;
            m_sort_date_btn->set_pushed(false);
            sync_list_filter_bar();
            apply_filter(true);
            redraw();
        });

        m_sort_unread_btn = filter_group->add_button(FA_ENVELOPE, "Show unread only");
        m_sort_unread_btn->set_flags(Button::ToggleButton);
        m_sort_unread_btn->set_change_callback([this](bool on) {
            m_filter_unread = on;
            sync_list_filter_bar();
            apply_filter(true);
            redraw();
        });

        m_sort_vip_btn = filter_group->add_button(FA_FLAG,
            "VIP contacts (coming soon)");
        m_sort_vip_btn->set_enabled(false);

        list_bar->add_flex_spacer();

        ToolbarGroup *dir_group = list_bar->add_group();
        m_sort_dir_btn = dir_group->add_button(FA_ARROW_DOWN, "Newest first");
        m_sort_dir_btn->set_callback([this]() {
            m_sort_desc = !m_sort_desc;
            sync_list_filter_bar();
            apply_filter(true);
            redraw();
        });
        sync_list_filter_bar();

        m_email_list = new EmailListView(list_pane,
            [this](int idx, const EmailData &d) { on_email_selected(idx, d); });
        m_email_list->set_height_flex(SizeMode::Expanding);
        list_flex->set_flex_item(m_email_list, FlexLayout::FlexItem(1.0f, 1.0f, 0));
        m_email_list->set_font_size(26);
        m_email_list->set_on_hit_bottom([this]() { maybe_fetch_older(); });
        m_email_list->on_multi_select = [this](size_t count) { on_multi_selected(count); };
        m_email_list->on_context_menu = [this](const Vector2i &screen_pos) {
            show_message_menu(screen_pos);
        };
        m_email_list->on_viewport_changed = [this]() {
            AccountSession &acct = current_acct();
            if (acct.current_folder.empty() || !m_email_list) return;
            static double last = 0; double now = glfwGetTime();
            if (now - last < 0.15 && m_email_list->visible_uids().size() < 30) return;
            last = now;
            std::vector<uint32_t> need = m_email_list->visible_uids();
            need.erase(std::remove_if(need.begin(), need.end(), [&](uint32_t u) {
                return !u || body_has(acct.current_folder, u);
            }), need.end());
            if (!need.empty())
                acct.worker->ensure_visible_cached(acct.current_folder, need);
        };

        // ---- Right: message area ----
        Widget *right = new Widget(inner_split);
        auto *rflex = new FlexLayout(FlexDirection::Column,
                                     JustifyContent::FlexStart,
                                     AlignItems::Stretch, 0, 0);
        right->set_layout(rflex);
        right->set_min_width(100);

        m_view_scroll = new ZoomScrollPanel(right, ZoomScrollPanel::ScrollTypes::Both);
        m_view_scroll->set_reflow_on_zoom(false);
        m_view_scroll->set_zoom_range(0.5, 3.0);
        m_view_scroll->set_zoom_enabled(true);
        m_view = new HtmlDocument(m_view_scroll);
        m_view->image_resolver = [this](const std::string &src) {
            return resolve_image(src);
        };
        m_view->on_link_click = [this](const std::string &url) -> bool {
            const size_t n = std::strlen(kAddrScheme);
            if (url.compare(0, n, kAddrScheme) != 0) return false;
            toggle_expanded_addr(url.substr(n));
            return true;                     // handled: do not open a browser
        };
        m_view->on_link_hover = [this](const std::string &url) {
            handle_link_hover(url);
        };
        m_view->embed_widget = [this](Widget *parent, const HtmlEmbedSpec &spec)
                -> Widget * {
            if (spec.id == "nmail-edit-send") {
                /* FlexEnd pins the button to the cell's right edge. The
                 * cell itself is the top-right of the parchment card. */
                auto *row = new Widget(parent);
                row->set_layout(new FlexLayout(FlexDirection::Row,
                                               JustifyContent::FlexEnd,
                                               AlignItems::Center, 0, 0));
                auto *b = new Button(row, "Edit for send", FA_EDIT);
                b->set_font_size(16);
                b->set_tooltip("Open this message to edit and send");
                b->set_callback([this]() { edit_for_send(); });
                return row;
            }
            if (spec.id == "nmail-att-preview-bar")
                return make_att_preview_bar(parent);
            if (spec.id == "nmail-att-gallery")
                return make_gallery_strip(parent);
            if (spec.id != "nmail-attachments" || m_att_preview)
                return nullptr;
            return make_attachment_strip(parent);
        };
        style_editor();
        m_view_scroll->set_height_flex(SizeMode::Expanding);
        rflex->set_flex_item(m_view_scroll, FlexLayout::FlexItem(1.0f));

        // ---- Status bar (left) + window taskbar (right) ----
        Widget *statusbar = new Widget(window);
        statusbar->set_min_height(26);
        statusbar->set_height(26);
        statusbar->set_height_flex(SizeMode::Fixed);
        statusbar->set_layout(new FlexLayout(FlexDirection::Row,
                                             JustifyContent::SpaceBetween,
                                             AlignItems::Center, 0, 6));
        Widget *status_left = new Widget(statusbar);
        status_left->set_layout(new BoxLayout(Orientation::Horizontal,
                                              Alignment::Middle, 0, 8));
        m_status = new Label(status_left, "Not connected", "sans", 16);
        m_load_bar = new IndeterminateBar(status_left);
        m_load_bar->set_fixed_size(Vector2i(180, 8));
        m_load_bar->set_visible(false);
        m_compress_label = new Label(status_left, "", "sans", 13);
        m_compress_label->set_color(Color(40, 160, 60, 255));
        m_compress_label->set_visible(false);
        m_taskbar = new Widget(statusbar);
        m_taskbar->set_layout(new BoxLayout(Orientation::Horizontal,
                                            Alignment::Middle, 0, 4));
        m_status_base = "Not connected";

        split->set_drag_position(0.22f);
        inner_split->set_drag_position(0.38f);

        show_welcome();

        perform_layout();

        // ---- Load saved accounts, or ask for one ----
        if (load_config(m_config)) {
            m_config_loaded = true;
            for (const MailAccount &ma : m_config.accounts)
                add_account_session(ma);
        } else {
            show_preferences();
        }
        /* Only touch contacts.json when the user has opted in. */
        if (m_config.save_contacts)
            m_contacts.load(contacts_path());
        apply_theme_mode(m_config.dark_mode ? ThemeMode::Dark
                                            : ThemeMode::Light);
    }

    virtual ~MailApp() override {
        *m_alive = false;
        clear_image_textures();
        cleanup_att_temps();
        for (auto &a : m_accounts) a->worker->stop();
        if (m_config.save_contacts && m_contacts.dirty())
            m_contacts.save(contacts_path());
    }

    /* ---- appearance ---- */

    NVGcolor text_color() const {
        return m_dark ? nvgRGBA(226, 227, 233, 255) : nvgRGBA(20, 20, 25, 255);
    }
    NVGcolor meta_color() const {
        return m_dark ? nvgRGBA(150, 152, 166, 255) : nvgRGBA(110, 110, 125, 255);
    }

    /* The message view always stays light: mail HTML is authored for a
     * light page, and we have no real dark-mode rendering for it.  Anything
     * drawn into m_view uses these, not text_color()/meta_color(). */
    static NVGcolor view_text_color() { return nvgRGBA(20, 20, 25, 255); }
    static NVGcolor view_meta_color() { return nvgRGBA(110, 110, 125, 255); }
    static NVGcolor view_bg_color()   { return nvgRGBA(250, 250, 252, 255); }

    void style_editor() {
        m_view->set_background(view_bg_color());
        m_view->set_colors(view_text_color(), view_meta_color());
    }

    void show_welcome() {
        Document doc;
        parse_markdown(doc,
            "# nmail\n\n"
            "Set up your IMAP account in **Preferences** (the gear icon) "
            "to begin.\n\n"
            "Messages and folders are pulled live from the server; "
            "nothing is cached locally.",
            view_text_color(), 18.0f);
        m_view->set_document(std::move(doc));
    }

    /* Switch light/dark appearance (mirrors example1's apply_theme_mode). */
    void apply_theme_mode(ThemeMode mode) {
        m_dark = (mode == ThemeMode::Dark);
        set_theme_mode(mode);
        m_theme->m_split_divider_width = 2;
        m_theme_btn->set_icon(m_dark ? FA_SUN : FA_MOON);
        m_email_list->set_dark(m_dark);
        /* The message view is theme-independent (see style_editor()), so
         * no re-render: that would also reset the scroll position. */
        perform_layout();
        redraw();
        /* Persist alongside the account settings (only once a config
         * exists, so a first-run toggle doesn't create an empty one). */
        if (m_config_loaded && m_config.dark_mode != m_dark) {
            m_config.dark_mode = m_dark;
            save_config(m_config);
        }
    }

    /* ---- GUI-side handlers ---- */

    void on_folders(const std::string &account_id, const std::vector<MailFolder> &folders) {
        AccountSession *acct_ptr = account(account_id);
        if (!acct_ptr) return;
        AccountSession &acct = *acct_ptr;
        acct.folders = folders;
        acct.move_inflight = false;
        acct.moves_left = 0;
        /* Fresh connection / explicit refresh: drop all cached state. */
        acct.summary_cache.clear();
        m_body_cache.erase_prefix(acct_prefix(acct));
        update_move_buttons();
        update_compress_badge();

        std::string label = acct.config.display_name();
        std::string highlight = !acct.wanted_folder.empty() ? acct.wanted_folder
                                                             : acct.current_folder;

        // Auto-open an INBOX only for the very first account to connect
        // app-wide (nothing shown yet). Accounts that connect afterwards
        // just populate their own sidebar section without stealing focus
        // from whatever the user is already looking at.
        if (highlight.empty() && current_id().empty()) {
            for (const auto &f : folders) {
                std::string lower = f.name;
                for (char &c : lower) c = (char)std::tolower((unsigned char)c);
                if (lower == "inbox") {
                    highlight = f.name;
                    acct.wanted_folder = f.name;
                    set_current_id(account_id);
                    set_folder_busy(true, "Opening " + f.name + "...");
                    m_folder_view->update_account(account_id, label, folders, highlight);
                    acct.worker->select_folder(f.name);
                    return;
                }
            }
        }

        m_folder_view->update_account(account_id, label, folders, highlight);
        /* Other accounts' INBOX lists arrive on their own: the worker's
         * first background check preloads the newest page, and
         * on_summaries files it in summary_cache (wanted_folder is empty,
         * so nothing on screen changes). */
    }

    void on_summaries(const std::string &account_id, const std::string &folder,
                      const std::vector<MailSummary> &sums) {
        AccountSession *acct_ptr = account(account_id);
        if (!acct_ptr) return;
        AccountSession &acct = *acct_ptr;
        const bool viewing_this_account = (account_id == current_id());
        mail_dbg("[mail] UI on_summaries folder='%s' wanted='%s' n=%zu loading=%d\n",
                folder.c_str(), acct.wanted_folder.c_str(), sums.size(),
                (int)acct.folder_loading);
        harvest(sums);
        if (folder != acct.wanted_folder) {
            /* Stale: INBOX headers arriving after a Trash click.  Keep the
             * cache for that folder unless the payload is empty and we
             * already have a better list.
             * For QRESYNC (Option A): MailWorker already patched
             * shown()_cache[folder] by removing vanished UIDs before
             * delivering cb_summaries — but MailApp's per-account
             * summary_cache is separate. So even stale deliveries honor the
             * patched list (vanished removed) when empty check would
             * otherwise mask it. The empty guard here only applies when we
             * already have a non-empty cache and the delivery is literally
             * empty (not a patched smaller list).
             */
            if (!sums.empty() || acct.summary_cache.find(folder) == acct.summary_cache.end())
                acct.summary_cache[folder] = sums;
            // Body cache for stale folder: evict vanished UIDs defensively
            {
                auto itc = acct.summary_cache.find(folder);
                if (itc != acct.summary_cache.end() && !itc->second.empty() && !sums.empty()) {
                    std::unordered_set<uint32_t> new_uids;
                    new_uids.reserve(sums.size());
                    bool any = false;
                    for (auto &s : sums) if (s.uid) { new_uids.insert(s.uid); any = true; }
                    if (any) {
                        for (auto &s : itc->second) {
                            if (s.uid && new_uids.find(s.uid)==new_uids.end()) {
                                m_body_cache.erase(body_key(acct, folder, s.uid));
                            }
                        }
                    }
                }
            }
            return;
        }

        /* A SELECT that missed EXISTS used to replace a good cached list
         * with nothing ("flash then clear").  Keep what we have and say so.
         * BUT: if MailWorker delivered a QRESYNC-patched list (vanished UIDs
         * removed), do not mask it — honor the smaller list and evict body
         * cache entries for the vanished UIDs (MailWorker already stripped
         * shown()_cache[folder]; MailApp must follow through on the
         * account's body_cache and selection).  When uid==0 (no
         * CONDSTORE/QRESYNC) this degenerates to the old behaviour.
         * Only meaningful while this account is the one on screen -- shown()
         * belongs to whichever account is currently viewed. */
        if (viewing_this_account && sums.empty() && !shown().empty() &&
            acct.current_folder == folder) {
            // Detect genuine vanished vs. empty-fetch: if the cache entry
            // was intentionally replaced with a smaller list by QRESYNC delta,
            // sums would not be what we would cache — but here sums IS empty so
            // it's not a QRESYNC delta delivery. Keep cached.
            set_folder_busy(false, folder + ": keeping " +
                std::to_string(shown().size()) +
                " cached (server sent none)" + compressSuffix());
            update_compress_badge();
            return;
        }
        // Vanished handling (Option B): evict Body cache for UIDs that disappeared
        // between the previous list and this delivery.  MailWorker already patched
        // shown()_cache[folder] by removing vanished UIDs before delivering
        // cb_summaries, but the account's body_cache still has stale UID keys. Also
        // covers direct server expunge without QRESYNC (seq-shift) when shown()
        // (this account's visible list) is not empty.
        if ((viewing_this_account && !shown().empty()) ||
            acct.summary_cache.find(folder) != acct.summary_cache.end()) {
            const std::vector<MailSummary> *prev_ptr = nullptr;
            if (viewing_this_account && !shown().empty() && acct.current_folder == folder)
                prev_ptr = &shown();
            else {
                auto itc = acct.summary_cache.find(folder);
                if (itc != acct.summary_cache.end()) prev_ptr = &itc->second;
            }
            if (prev_ptr) {
                const auto &prev = *prev_ptr;
                std::unordered_set<uint32_t> new_uids;
                new_uids.reserve(sums.size());
                std::unordered_set<int> new_seqs;
                new_seqs.reserve(sums.size());
                bool any_new_uid = false;
                for (auto &s : sums) { if (s.uid) { new_uids.insert(s.uid); any_new_uid = true; } new_seqs.insert(s.seq); }
                std::vector<std::string> body_evict_keys;
                for (auto &s : prev) {
                    bool gone = false;
                    if (s.uid && any_new_uid) gone = (new_uids.find(s.uid) == new_uids.end());
                    else if (!s.uid || !any_new_uid) gone = (new_seqs.find(s.seq) == new_seqs.end());
                    else gone = (new_uids.find(s.uid) == new_uids.end());
                    if (gone) {
                        body_evict_keys.push_back(body_key(acct, folder, s.uid));
                    }
                }
                for (auto &k : body_evict_keys) m_body_cache.erase(k);
            }
        }
        acct.summary_cache[folder] = sums;

        if (!viewing_this_account) {
            // Background account: cache is up to date, but don't touch the
            // shared UI (shown()/m_email_list/m_view) -- the user isn't
            // looking at this account right now.
            return;
        }

        acct.current_folder = folder;
        shown()      = sums;
        acct.older_inflight = false;
        acct.older_exhausted.clear();   // a fresh newest page: older ones exist again
        acct.older_retry_at = 0.0;
        acct.move_inflight = false;
        acct.moves_left = 0;
        m_email_list->set_loading_more(false);
        apply_filter();
        update_move_buttons();
        set_folder_busy(false,
            folder + ": " + std::to_string(sums.size()) +
            (sums.size() == 1 ? " message" : " messages") + compressSuffix());
        update_compress_badge();
        // after layout, kick viewport prefetch so rows actually on screen win
        redraw();
        nanogui::async([this, account_id, folder]() {
            AccountSession *acct = account(account_id);
            if (!acct || account_id != current_id() ||
                folder != acct->wanted_folder || folder != acct->current_folder ||
                !m_email_list)
                return;
            // UID-aware need check: prefer UID key when present, route via UID prefetch
            const auto &rows = m_email_list->emails();
            auto vr = m_email_list->visible_range();
            int a = std::max(0, vr.first - 6);
            int b = std::min((int)rows.size(), vr.second + 6);
            std::vector<uint32_t> need_uid; need_uid.reserve(b-a);
            for (int i=a;i<b;++i) {
                const EmailData &d = rows[i];
                if (!d.uid || body_has(*acct, folder, d.uid)) continue;
                need_uid.push_back(d.uid);
            }
            if (!need_uid.empty()) acct->worker->ensure_visible_cached(folder, need_uid);
        });
        glfwPostEmptyEvent();
    }

    /* Periodic background check (see MailWorker::Type::AutoRefresh):
       splice newly-arrived mail in at the top instead of replacing the
       list, so the user's scroll position and selection are undisturbed.
       Announces the count on the status bar rather than jumping the view
       to show it. */
    void on_auto_summaries(const std::string &account_id, const std::string &folder,
                           const std::vector<MailSummary> &sums) {
        if (sums.empty()) return;
        AccountSession *acct_ptr = account(account_id);
        if (!acct_ptr) return;
        AccountSession &acct = *acct_ptr;
        const bool viewing_this_account = (account_id == current_id());
        // Merge into the cache for *this* folder.  Never splice into
        // shown() unless the user is still looking at this account and
        // `folder` — otherwise an INBOX auto-check would pollute the Trash
        // list, or a background account's check would pollute whichever
        // account is actually on screen.
        auto merge_fresh = [](std::vector<MailSummary> &dst,
                              const std::vector<MailSummary> &incoming) {
            std::unordered_set<int> known_seq;
            std::unordered_set<uint32_t> known_uid;
            known_seq.reserve(dst.size());
            known_uid.reserve(dst.size());
            for (const MailSummary &s : dst) { known_seq.insert(s.seq); if (s.uid) known_uid.insert(s.uid); }
            std::vector<MailSummary> fresh;
            fresh.reserve(incoming.size());
            for (const MailSummary &s : incoming) {
                if (s.uid && known_uid.count(s.uid)) continue;
                if (!s.uid && known_seq.count(s.seq)) continue;
                // if uid present but seq zero (QRESYNC) treat uid as authoritative
                fresh.push_back(s);
            }
            if (!fresh.empty())
                dst.insert(dst.begin(), fresh.begin(), fresh.end());
            return fresh;
        };

        /* Unread badges come from STATUS (absolute UNSEEN), not from
         * counting the messages just spliced in. A delta added on top of
         * the previous badge drifts. */
        if (folder != acct.wanted_folder || !viewing_this_account) {
            auto &cache = acct.summary_cache[folder];
            auto fresh = merge_fresh(cache, sums);
            harvest(fresh);
            redraw();
            return;
        }

        auto fresh = merge_fresh(acct.messages(folder), sums);
        harvest(fresh);
        // Vanished on auto-refresh: MailWorker patched its per-folder cache but
        // MailApp may still hold stale body entries for vanished UIDs. When
        // on_auto_summaries is not used for QRESYNC delta (auto path fetches only
        // new messages), we still defensively handle stale body keys if the
        // background worker later delivers a QRESYNC-style delta via cb_auto_summaries
        // (or if another client expunged messages between auto checks).
        if (!fresh.empty()) update_compress_badge();
        if (fresh.empty()) return;
        if (folder != acct.current_folder) {   // not looking at this folder
            redraw();
            return;
        }

        /* Rebuild through the active filter and sort so new mail does not
         * always land at the top (oldest-first and size sort). */
        std::string needle = search_needle();
        int shown = 0;
        for (const MailSummary &s : fresh)
            if (summary_visible(s, needle)) ++shown;
        apply_filter(true, /*keep_shown=*/true);
        if (shown == 0) {
            update_compress_badge();
            redraw();
            glfwPostEmptyEvent();
            return;
        }
        set_status(std::to_string(shown) + " New email" +
                  (shown == 1 ? "" : "s") + compressSuffix());
        update_compress_badge();
        redraw();
        glfwPostEmptyEvent();
    }

    /* Ask the worker for the next older page when the list hits bottom. */
    void maybe_fetch_older() {
        AccountSession &acct = current_acct();
        if (acct.folder_loading || acct.older_inflight ||
            acct.wanted_folder.empty() || shown().empty())
            return;
        if (acct.wanted_folder != acct.current_folder)
            return;
        if (acct.older_exhausted == acct.wanted_folder ||
            glfwGetTime() < acct.older_retry_at)
            return;
        acct.older_inflight = true;
        m_email_list->set_loading_more(true);
        if (m_load_bar) m_load_bar->set_progress(0.f);
        set_status("Loading older messages in " + acct.wanted_folder + "...");
        acct.worker->fetch_older(acct.wanted_folder);
    }

    void on_older(const std::string &account_id, const std::string &folder,
                  const std::vector<MailSummary> &sums) {
        AccountSession *acct_ptr = account(account_id);
        if (!acct_ptr) return;
        AccountSession &acct = *acct_ptr;
        if (folder != acct.wanted_folder || folder != acct.current_folder) return;
        acct.older_inflight = false;
        if (m_load_bar && !acct.folder_loading) m_load_bar->stop();
        if (account_id != current_id()) return;   // not looking at this account
        m_email_list->set_loading_more(false);
        if (sums.empty()) {
            acct.older_exhausted = folder;   // reached the oldest message
            set_status(folder + ": no older messages");
            return;
        }

        shown().insert(shown().end(), sums.begin(), sums.end());
        harvest(sums);
        {
            std::vector<uint32_t> uids; uids.reserve(sums.size());
            for (auto &s : sums) if (s.uid) uids.push_back(s.uid);
            if (!uids.empty()) acct.worker->ensure_visible_cached(folder, uids);
        }

        /* Older pages join the same filter and sort as the rows already shown.
         * Messages already on screen stay, even if the unread filter would
         * now hide them because they were marked read. */
        apply_filter(true, /*keep_shown=*/true);
        set_status(folder + ": showing " +
                              std::to_string(shown().size()) +
                              " messages" + compressSuffix());
        update_compress_badge();
        redraw();
    }

    void on_body(const std::string &account_id, const std::string &folder, uint32_t uid,
                const MailMessage &msg) {
        AccountSession *acct_ptr = account(account_id);
        if (!acct_ptr || !uid) return;
        AccountSession &acct = *acct_ptr;
        const bool viewing_this_account = (account_id == current_id());
        harvest(msg);
        std::string key_folder = folder.empty() ? acct.wanted_folder : folder;
        std::string preview = message_preview(msg);
        if (!preview.empty() && viewing_this_account && key_folder == acct.current_folder) {
            for (auto &s : shown())
                if (s.uid == uid) {
                    if (s.preview != preview) s.preview = preview;
                    break;
                }
            if (m_email_list) m_email_list->update_preview(uid, preview);
        }
        if (!key_folder.empty())
            body_put(acct, key_folder, uid, msg);
        if (viewing_this_account && m_load_bar && m_load_bar->visible() && !acct.folder_loading)
            m_load_bar->stop();
        if (!viewing_this_account) return;
        if (key_folder != acct.wanted_folder) return;
        if (uid != m_loading_uid) return;
        if (m_pending_uid && uid != m_pending_uid) return;
        m_loading_uid = 0;
        m_current_message = msg;
        m_has_message     = true;
        m_rendered_uid    = uid;
        m_expanded_addrs.clear();
        arm_read_timer(uid);
        m_reply_btn->set_enabled(true);
        if (m_fwd_btn) m_fwd_btn->set_enabled(true);
        if (m_save_btn) m_save_btn->set_enabled(true);
        render_current();
        maybe_open_pending_compose(uid, msg);
    }

    void on_prefetched(const std::string &account_id, const std::string &folder, uint32_t uid,
                       const MailMessage &msg, const std::string &preview) {
        AccountSession *acct_ptr = account(account_id);
        if (!acct_ptr || !uid) return;
        AccountSession &acct = *acct_ptr;
        body_put(acct, folder, uid, msg);
        harvest(msg);
        if (account_id != current_id() ||
            folder != acct.wanted_folder || folder != acct.current_folder) {
            /* A list that isn't on screen (a background account's
             * preloaded INBOX): keep the preview so the rows are complete
             * when the user switches to it. */
            auto it = acct.summary_cache.find(folder);
            if (it != acct.summary_cache.end()) {
                for (auto &s : it->second) {
                    if (s.uid != uid) continue;
                    if (preview.size() > s.preview.size()) s.preview = preview;
                    break;
                }
            }
            return;
        }
        bool enriched = false;
        for (auto &s : shown()) {
            if (s.uid != uid) continue;
            if (preview.size() > s.preview.size()) { s.preview = preview; enriched = true; }
            break;
        }
        if (enriched && m_email_list)
            m_email_list->update_preview(uid, preview);
    }

    void on_worker_error(const std::string &account_id, const std::string &title,
                        const std::string &msg) {
        AccountSession *acct = account(account_id);
        if (acct) {
            if (acct->older_inflight)   // don't re-request every frame
                acct->older_retry_at = glfwGetTime() + 15.0;
            acct->older_inflight = false;
            acct->move_inflight = false;
            acct->moves_left = 0;
        }
        if (account_id == current_id()) {
            if (m_email_list) m_email_list->set_loading_more(false);
            set_folder_busy(false, title);
            update_move_buttons();
        }
        std::string shown_title = (acct && m_accounts.size() > 1)
            ? acct->config.display_name() + ": " + title : title;
        /* Auto-reconnect / periodic check can fail on every attempt.  One
         * dialog is enough; skip while the previous one is still open. */
        for (Widget *c : children())
            if (c->id() == "nmail-imap-error")
                return;
        auto *dlg = new MessageDialog(this, MessageDialog::Type::Warning,
                                      shown_title, msg, "OK", "", false);
        dlg->set_id("nmail-imap-error");
        dlg->center();
    }

    void on_folder_selected(const std::string &account_id, FolderItem *item) {
        AccountSession *acct_ptr = account(account_id);
        if (!acct_ptr) return;
        AccountSession &acct = *acct_ptr;
        // The tooltip carries the full folder name (caption is the leaf).
        std::string folder = item->tooltip();
        if (folder.empty()) folder = item->caption();
        const bool switching_account = (account_id != current_id());
        /* Already opening this folder — ignore the duplicate click. */
        if (!switching_account && folder == acct.wanted_folder && acct.folder_loading) return;
        /* Already showing this folder with a populated list. */
        if (!switching_account && folder == acct.wanted_folder && folder == acct.current_folder &&
            !acct.folder_loading && !shown().empty())
            return;
        /* A mark-read timer armed in the account/folder being left must not
         * fire here -- the message is no longer on screen (and seqs may
         * shift). Cancel on the outgoing account before repointing
         * current_id() below. */
        current_acct().worker->cancel_seen();
        m_loading_uid  = 0;
        m_pending_uid  = 0;
        m_rendered_uid = 0;
        m_compose_after_uid = 0;
        m_hold_unread_uid = 0;
        m_has_message  = false;
        acct.older_inflight = false;
        acct.older_exhausted.clear();
        acct.older_retry_at = 0.0;
        acct.move_inflight = false;
        acct.moves_left = 0;
        m_email_list->set_loading_more(false);
        m_reply_btn->set_enabled(false);
        if (m_save_btn) m_save_btn->set_enabled(false);

        /* Pin the wanted account+folder *before* any async IMAP callback can
         * land, so a late INBOX summary cannot hijack the Trash view -- or a
         * different account's delivery cannot hijack this one. */
        set_current_id(account_id);
        acct.wanted_folder  = folder;
        acct.current_folder = folder;

        /* Serve the last-known list instantly, then refresh from the
         * server in the background.  Do not clear the widget first —
         * that one-frame empty list was the "flash then clear". */
        auto cached = acct.summary_cache.find(folder);
        if (cached != acct.summary_cache.end()) {
            shown() = cached->second;
            apply_filter();
            set_folder_busy(true, folder + ": " +
                std::to_string(shown().size()) +
                " cached, fetching latest..." + compressSuffix());
        } else {
            shown().clear();
            m_email_list->set_emails({});
            Document doc;
            parse_markdown(doc, "*Loading " + folder + "...*", view_text_color(), 18.0f);
            m_view->set_document(std::move(doc));
            set_folder_busy(true, "Opening " + folder + "..." + compressSuffix());
        }
        update_compress_badge();
        update_move_buttons();
        redraw();
        acct.worker->select_folder(folder);
    }

    /* Several rows selected: the reading pane says how many and nothing is
     * opened or marked read until the selection is one row again. */
    void on_multi_selected(size_t count) {
        AccountSession &acct = current_acct();
        acct.worker->cancel_seen();
        m_pending_uid = 0;
        m_preview_settle_at = 0;
        m_rendered_uid = 0;
        m_has_message = false;
        m_hold_unread_uid = 0;
        m_compose_after_uid = 0;
        m_reply_btn->set_enabled(false);
        if (m_fwd_btn) m_fwd_btn->set_enabled(false);
        if (m_save_btn) m_save_btn->set_enabled(false);
        Document doc;
        parse_markdown(doc, "*" + std::to_string(count) + " messages selected*\n\n"
                       "Delete, Junk or Mark as Read/Unread acts on all of them.",
                       view_text_color(), 18.f);
        m_view->set_document(std::move(doc));
        m_view_scroll->set_scroll(0.0f);
        update_move_buttons();
        redraw();
    }

    void on_email_selected(int idx, const EmailData &d) {
        if (d.uid != m_hold_unread_uid) m_hold_unread_uid = 0;
        if (d.uid != m_compose_after_uid) m_compose_after_uid = 0;
        update_move_buttons();
        /* List highlight already moved.  Do not parse HTML or FETCH on
         * every GLFW_REPEAT — wait until this seq sits still. */
        if (d.uid == m_pending_uid)
            return;
        if (d.uid == m_rendered_uid && !m_pending_uid)
            return;
        AccountSession &acct = current_acct();
        if (m_email_list && idx >= 0) {
            std::vector<uint32_t> around_uid; around_uid.reserve(13);
            auto &rows = m_email_list->emails();
            for (int i = std::max(0, idx-6); i <= std::min((int)rows.size()-1, idx+6); ++i) {
                const EmailData &r = rows[i];
                if (!r.uid || r.uid == d.uid) continue;
                if (body_has(acct, acct.current_folder, r.uid)) continue;
                around_uid.push_back(r.uid);
            }
            if (!around_uid.empty())
                acct.worker->ensure_visible_cached(acct.current_folder, around_uid);
        }
        m_loading_uid = 0;
        if (d.uid != m_rendered_uid) acct.worker->cancel_seen();
        m_pending_uid       = d.uid;
        m_pending_email     = d;
        m_preview_settle_at = glfwGetTime() + kPreviewSettleSec;
        //if (switched)
        //    show_preview_stub(d);
        redraw();
    }

    /* Same parchment card as render_current() so the preview does not
     * jump when the full message arrives.  `loading` appends a subtle
     * "Loading…" row under the envelope snippet while FETCH is in flight. */
    void apply_preview_stub(const EmailData &d, bool loading) {
        MailMessage stub;
        stub.subject = d.subject.empty() ? "(no subject)" : d.subject;
        stub.from = d.sender;
        stub.date = d.date;
        std::string html = header_html(stub, m_expanded_addrs);
        if (!d.preview.empty())
            html += "<p>" + html_escape(d.preview) + "</p>";
        if (loading)
            html += "<p style=\"font-size:14px\"><em>Loading message\u2026</em></p>";
        m_view->set_html(html);
        m_has_message = false;
        m_att_preview = false;
        m_reply_btn->set_enabled(false);
        if (m_save_btn) m_save_btn->set_enabled(false);
        m_view_scroll->set_scroll(0.0f);
    }

    void show_preview_stub(const EmailData &d) {
        apply_preview_stub(d, false);
    }

    void show_preview_stub_with_loading(const EmailData &d) {
        apply_preview_stub(d, true);
    }

    /* Start the read clock for the message now on screen.  Already-read mail
     * needs no STORE, and a message with no folder cannot be addressed. */
    void arm_read_timer(uint32_t uid) {
        AccountSession &acct = current_acct();
        if (uid && uid == m_hold_unread_uid) {
            acct.worker->cancel_seen();
            return;
        }
        if (!uid || acct.current_folder.empty()) { acct.worker->cancel_seen(); return; }
        for (const MailSummary &s : shown()) if (s.uid == uid) {
            if (s.seen) { acct.worker->cancel_seen(); return; }
            acct.worker->schedule_seen(acct.current_folder, uid, s.modseq, kMarkReadSec);
            return;
        }
        acct.worker->cancel_seen();
    }

    bool is_unseen(const AccountSession &acct, const std::string &folder,
                   uint32_t uid) const {
        if (!uid) return false;
        auto it = acct.summary_cache.find(folder);
        if (it == acct.summary_cache.end()) return false;
        for (const MailSummary &s : it->second)
            if (s.uid == uid) return !s.seen;
        return false;
    }

    /* Replace the folder badge with the server's UNSEEN. `folder` may be
     * the IMAP name "INBOX" while the sidebar lists "Inbox". */
    void on_mailbox_unseen(const std::string &account_id, const std::string &folder,
                           int unseen) {
        AccountSession *acct = account(account_id);
        if (!acct || !m_folder_view) return;
        unseen = std::max(0, unseen);
        auto same = [](const std::string &a, const std::string &b) {
            if (a.size() != b.size()) return false;
            for (size_t i = 0; i < a.size(); ++i)
                if (std::tolower((unsigned char)a[i]) !=
                    std::tolower((unsigned char)b[i]))
                    return false;
            return true;
        };
        for (MailFolder &f : acct->folders) {
            if (!same(f.name, folder)) continue;
            f.unseen = unseen;
            m_folder_view->set_folder_unseen(account_id, f.name, unseen);
            redraw();
            return;
        }
    }

    void bump_folder_unseen(AccountSession &acct, const std::string &account_id,
                            const std::string &folder, int delta) {
        if (!delta) return;
        for (MailFolder &f : acct.folders) {
            if (f.name != folder) continue;
            f.unseen = std::max(0, f.unseen + delta);
            if (m_folder_view)
                m_folder_view->set_folder_unseen(account_id, folder, f.unseen);
            return;
        }
    }

    /* The server confirmed the flag: mirror it locally so the row stops
     * rendering as unread. */
    void on_seen(const std::string &account_id, const std::string &folder, uint32_t uid) {
        AccountSession *acct_ptr = account(account_id);
        if (!acct_ptr || !uid) return;
        AccountSession &acct = *acct_ptr;
        bool already = false;
        auto it = acct.summary_cache.find(folder);
        if (it != acct.summary_cache.end())
            for (MailSummary &s : it->second)
                if (s.uid == uid) { already = s.seen; s.seen = true; break; }
        if (!already) bump_folder_unseen(acct, account_id, folder, -1);
        const bool viewing = account_id == current_id() &&
            folder == acct.wanted_folder && folder == acct.current_folder;
        if (viewing && m_email_list) m_email_list->set_seen(uid, true);
        redraw();
    }

    /* IDLE push: another session (phone, webmail, ...) flipped a message's
     * \Seen flag.  Same bookkeeping as on_seen, but honors the pushed state
     * in both directions (read AND unread). */
    void on_remote_seen(const std::string &account_id, const std::string &folder,
                        uint32_t uid, bool seen) {
        AccountSession *acct_ptr = account(account_id);
        if (!acct_ptr || !uid) return;
        AccountSession &acct = *acct_ptr;
        bool found = false, was = false;
        auto it = acct.summary_cache.find(folder);
        if (it != acct.summary_cache.end())
            for (MailSummary &s : it->second)
                if (s.uid == uid) { found = true; was = s.seen; s.seen = seen; break; }
        if (found && was != seen)
            bump_folder_unseen(acct, account_id, folder, seen ? -1 : 1);
        const bool viewing = account_id == current_id() &&
            folder == acct.wanted_folder && folder == acct.current_folder;
        if (viewing && m_email_list) m_email_list->set_seen(uid, seen);
        redraw();
    }

    /* IDLE push: a message was expunged from the folder by another session.
     * Mirrors on_moved's removal path (uid-aware, seq renumber fallback). */
    void on_expunged(const std::string &account_id, const std::string &folder, uint32_t uid,
                     bool show_placeholder = true) {
        AccountSession *acct_ptr = account(account_id);
        if (!acct_ptr || !uid) return;
        AccountSession &acct = *acct_ptr;
        if (folder == acct.local_expunge_folder && uid == acct.local_expunge_uid) {
            acct.local_expunge_folder.clear();
            acct.local_expunge_uid = 0;
            redraw();
            return;
        }
        if (is_unseen(acct, folder, uid))
            bump_folder_unseen(acct, account_id, folder, -1);
        bool removed_any = false;
        auto it = acct.summary_cache.find(folder);
        if (it != acct.summary_cache.end()) {
            size_t before = it->second.size();
            it->second.erase(std::remove_if(it->second.begin(), it->second.end(),
                [&](const MailSummary &s){ return s.uid == uid; }), it->second.end());
            removed_any = it->second.size() != before;
        }
        drop_expunged_bodies(acct, folder, uid);
        const bool viewing =
            account_id == current_id() &&
            folder == acct.wanted_folder && folder == acct.current_folder;
        if (!viewing) {
            redraw();
            return;
        }
        bool removed = m_email_list && m_email_list->remove(uid);
        if (!removed_any && !removed) {
            redraw();
            return;
        }
        if (m_compose_after_uid == uid) m_compose_after_uid = 0;
        if (m_hold_unread_uid == uid) m_hold_unread_uid = 0;
        if (m_rendered_uid == uid) {
            m_has_message = false;
            m_rendered_uid = 0;
            m_reply_btn->set_enabled(false);
            if (m_fwd_btn) m_fwd_btn->set_enabled(false);
            if (m_save_btn) m_save_btn->set_enabled(false);
            if (show_placeholder) {
                Document doc;
                parse_markdown(doc, "*Message deleted*", view_text_color(), 18.f);
                m_view->set_document(std::move(doc));
                m_view_scroll->set_scroll(0.0f);
            }
        }
        if (m_loading_uid == uid) m_loading_uid = 0;
        if (m_pending_uid == uid) { m_pending_uid = 0; m_preview_settle_at = 0; }
        if (removed && m_email_list) {
            const EmailData* nd = m_email_list->selected_data();
            if (nd) {
                int nidx = m_email_list->selected_index();
                on_email_selected(nidx, *nd);
            }
        }
        if (m_email_list && m_email_list->emails().empty()) {
            m_has_message = false;
            m_rendered_uid = 0;
            m_pending_uid = 0;
            Document doc;
            parse_markdown(doc, "*No messages*", view_text_color(), 18.f);
            m_view->set_document(std::move(doc));
        }
        update_move_buttons();
        redraw();
    }

    void commit_pending_preview() {
        if (!m_pending_uid)
            return;
        AccountSession &acct = current_acct();
        const EmailData d = m_pending_email;
        const uint32_t uid = m_pending_uid;
        m_pending_uid = 0;
        MailMessage cached;
        if (body_get(acct, acct.current_folder, uid, cached)) {
            m_loading_uid     = 0;
            m_current_message = std::move(cached);
            m_has_message     = true;
            m_rendered_uid    = uid;
            m_expanded_addrs.clear();
            m_reply_btn->set_enabled(true);
            if (m_fwd_btn) m_fwd_btn->set_enabled(true);
            if (m_save_btn) m_save_btn->set_enabled(true);
            render_current();
            arm_read_timer(uid);
            maybe_open_pending_compose(uid, m_current_message);
            return;
        }
        m_loading_uid = uid;
        show_preview_stub_with_loading(d);
        acct.worker->fetch_body(acct.current_folder, uid);
        redraw();
    }

    void pump_preview() {
        if (!m_pending_uid)
            return;
        if (glfwGetTime() < m_preview_settle_at) {
            /* Need another frame after the settle deadline; WaitEvents
             * would otherwise sleep until the next key. */
            redraw();
            return;
        }
        commit_pending_preview();
    }

    void do_refresh() {
        if (m_config.accounts.empty()) {
            show_preferences();
            return;
        }
        /* Explicit refresh means "forget everything I know" -- for the
         * account currently on screen. */
        AccountSession &acct = current_acct();
        acct.summary_cache.clear();
        m_body_cache.erase_prefix(acct_prefix(acct));
        acct.worker->cancel_seen();   // seqs may renumber; don't flag a stranger
        if (!acct.wanted_folder.empty())
            set_folder_busy(true, "Refreshing " + acct.wanted_folder + "..." + compressSuffix());
        else
            set_folder_busy(true, "Refreshing folders..." + compressSuffix());
        acct.worker->refresh();
        update_compress_badge();
    }

    /* Active filter glyphs turn red. The arrow stays on the right and
     * only tracks direction. */
    void sync_list_filter_bar() {
        /* Active filters show as toggled-on toolbar buttons (accent tint). */
        auto tint = [](Button *b, bool on) {
            if (b && b->pushed() != on) b->set_pushed(on);
        };
        tint(m_sort_date_btn, !m_sort_by_size);
        tint(m_sort_unread_btn, m_filter_unread);
        tint(m_sort_attach_btn, m_sort_by_size);
        if (!m_sort_dir_btn) return;
        m_sort_dir_btn->set_icon(m_sort_desc ? FA_ARROW_DOWN : FA_ARROW_UP);
        if (m_sort_by_size)
            m_sort_dir_btn->set_tooltip(m_sort_desc ? "Largest first" : "Smallest first");
        else
            m_sort_dir_btn->set_tooltip(m_sort_desc ? "Newest first" : "Oldest first");
    }

    EmailData summary_row(const MailSummary &s) const {
        EmailData d;
        d.uid            = s.uid;
        d.modseq         = s.modseq;
        d.sender         = s.from;
        d.subject        = s.subject;
        d.preview        = s.preview;
        d.date           = s.date;
        d.date_utc       = s.date_utc;
        d.bytes          = s.bytes;
        d.has_attachment = s.has_attachment;
        d.seen           = s.seen;
        return d;
    }

    /* The active search term as matched: surrounding whitespace trimmed and
     * lowercased.  The trim matters — a pasted address with a stray leading
     * space would otherwise never match the haystack. */
    std::string search_needle() const {
        size_t b = m_filter.find_first_not_of(" \t\r\n");
        size_t e = m_filter.find_last_not_of(" \t\r\n");
        std::string s = (b == std::string::npos)
                          ? std::string() : m_filter.substr(b, e - b + 1);
        for (char &c : s) c = (char)std::tolower((unsigned char)c);
        return s;
    }

    /* needle comes from search_needle() — already trimmed and lowercased.
     * Empty needle matches everything. */
    bool summary_visible(const MailSummary &s, const std::string &needle) const {
        if (!needle.empty()) {
            /* from is the display name (or the bare address when the sender
             * gave none); from_addr is always the bare addr-spec, so a named
             * sender is still findable by their email address. */
            std::string hay = s.from + "\n" + s.from_addr + "\n" + s.subject;
            for (char &c : hay) c = (char)std::tolower((unsigned char)c);
            if (hay.find(needle) == std::string::npos) return false;
        }
        if (m_filter_unread && s.seen) return false;
        if (m_filter_attach && !s.has_attachment) return false;
        return true;
    }

    void sort_visible(std::vector<EmailData> &rows) const {
        const bool desc = m_sort_desc;
        const bool by_size = m_sort_by_size;
        std::stable_sort(rows.begin(), rows.end(),
            [&](const EmailData &a, const EmailData &b) {
                if (by_size) {
                    if (a.bytes != b.bytes)
                        return desc ? a.bytes > b.bytes : a.bytes < b.bytes;
                } else if (a.date_utc != b.date_utc && (a.date_utc || b.date_utc)) {
                    return desc ? a.date_utc > b.date_utc : a.date_utc < b.date_utc;
                }
                if (a.uid && b.uid && a.uid != b.uid)
                    return desc ? a.uid > b.uid : a.uid < b.uid;
                return false;
            });
    }

    /* Filter and sort the current folder's summaries into the list.
     * keep_place retains scroll and the selected message when it still
     * passes; folder changes pass false and jump back to the top.
     * keep_shown: while the unread filter is on, a message already in the
     * list stays after it is marked read. Rows removed by delete or junk
     * are gone from shown(), so they are not brought back. */
    void apply_filter(bool keep_place = false, bool keep_shown = false) {
        std::string needle = search_needle();

        std::unordered_set<uint32_t> shown_uid;
        if (keep_shown && m_filter_unread && m_email_list) {
            for (const EmailData &e : m_email_list->emails())
                if (e.uid) shown_uid.insert(e.uid);
        }

        std::vector<EmailData> rows;
        rows.reserve(shown().size());
        for (const MailSummary &s : shown()) {
            bool stay = s.uid && shown_uid.count(s.uid);
            if (summary_visible(s, needle) || stay)
                rows.push_back(summary_row(s));
        }
        sort_visible(rows);
        if (m_email_list)
            m_email_list->set_emails(std::move(rows), keep_place);
        update_move_buttons();
    }

    /* ---- inline / remote images in the reading pane ---- */

    void clear_image_textures() {
        for (auto &kv : m_img_tex)
            nvgDeleteImage(nvg_context(), kv.second);
        m_img_tex.clear();
    }

    HtmlImageInfo make_image_info(int id) {
        HtmlImageInfo ri;
        if (id <= 0)
            return ri;
        ri.id = id;
        int w = 0, h = 0;
        nvgImageSize(nvg_context(), id, &w, &h);
        ri.w = (float)w;
        ri.h = (float)h;
        return ri;
    }

    /* Decode image bytes to a new texture the caller owns (not cached). */
    int decode_texture(const std::string &bytes) {
        if (bytes.empty())
            return 0;
        int id = nvgCreateImageMem(nvg_context(), NVG_IMAGE_PREMULTIPLIED,
                                   (unsigned char *)bytes.data(),
                                   (int)bytes.size());
        if (id <= 0) {
            /* stb_image can't read HEIC/AVIF; decode via libheif when the
             * build has it (NMAIL_HAVE_HEIF). */
            std::vector<uint8_t> rgba;
            int w = 0, h = 0;
            if (nmail_heif_decode_rgba((const uint8_t *)bytes.data(),
                                       bytes.size(), rgba, w, h))
                id = nvgCreateImageRGBA(nvg_context(), w, h, 0, rgba.data());
        }
        return id > 0 ? id : 0;
    }

    int create_image_texture(const std::string &src, const std::string &bytes) {
        if (bytes.empty())
            return 0;
        auto cached = m_img_tex.find(src);
        if (cached != m_img_tex.end())
            return cached->second;
        int id = decode_texture(bytes);
        if (id <= 0)
            return 0;
        m_img_tex[src] = id;
        return id;
    }

    /* Gallery chips are ~40px, so decode straight to a small texture rather
     * than uploading the full-size image and scaling at draw time. */
    int create_thumb_texture(const std::string &key, const std::string &bytes) {
        auto cached = m_img_tex.find(key);
        if (cached != m_img_tex.end())
            return cached->second;
        if (bytes.size() < 16) return 0;
        int id = nvgCreateImageThumbMem(nvg_context(), 0,
                                        (unsigned char *)bytes.data(),
                                        (int)bytes.size(), 192);
        if (id <= 0) {
            /* HEIC/AVIF via libheif; full-size upload, scaled at draw time. */
            std::vector<uint8_t> rgba;
            int w = 0, h = 0;
            if (nmail_heif_decode_rgba((const uint8_t *)bytes.data(),
                                       bytes.size(), rgba, w, h))
                id = nvgCreateImageRGBA(nvg_context(), w, h, 0, rgba.data());
        }
        if (id <= 0) return 0;
        m_img_tex[key] = id;
        return id;
    }

    /* Resolve an <img> src to an NVG image, creating the texture on first
       use.  Remote URLs load only after the user opts in; a cache miss
       kicks an async fetch and resolves to id 0 (placeholder) this pass. */
    HtmlImageInfo resolve_image(const std::string &src) {
        auto cached = m_img_tex.find(src);
        if (cached != m_img_tex.end())
            return make_image_info(cached->second);

        if (src.rfind("cid:", 0) == 0) {
            std::string cid = src.substr(4);
            for (const MailAttachment &a : m_current_message.attachments) {
                if (a.cid == cid)
                    return make_image_info(create_image_texture(src, a.data));
            }
            return HtmlImageInfo{};
        }

        /* Gallery: att:<index> is a file attachment, not a cid part. */
        if (src.rfind("att:", 0) == 0) {
            size_t n = (size_t)std::atoi(src.c_str() + 4);
            const auto &atts = m_current_message.attachments;
            if (n < atts.size() && image_bytes_decodable(atts[n].data))
                return make_image_info(create_image_texture(src, atts[n].data));
            return HtmlImageInfo{};
        }

        if (src.rfind("http://", 0) == 0 || src.rfind("https://", 0) == 0) {
            m_has_remote_images = true;
            m_doc_remotes.insert(src);
            if (!m_show_remote_images)
                return HtmlImageInfo{};
            auto it = m_remote_bytes.find(src);
            if (it != m_remote_bytes.end()) {
                int id = create_image_texture(src, it->second);
                if (id <= 0)
                    m_remote_failed.insert(src);
                return make_image_info(id);
            }
            if (!m_remote_failed.count(src))
                queue_remote_fetch(src);
            return HtmlImageInfo{};
        }
        return HtmlImageInfo{};
    }

    void queue_remote_fetch(const std::string &url) {
        if (m_remote_pending.count(url) || m_remote_bytes.count(url) ||
            m_remote_failed.count(url))
            return;
        m_remote_pending.insert(url);
        m_fetch_queue.push_back(url);
        pump_fetches();
    }

    void pump_fetches() {
        while (m_fetch_inflight < kMaxInflight && !m_fetch_queue.empty()) {
            std::string url = m_fetch_queue.front();
            m_fetch_queue.pop_front();
            ++m_fetch_inflight;
            auto alive = m_alive;
            std::thread([this, url, alive]() {
                std::string bytes;
                bool ok = nmail_http_get(url, bytes);
                nanogui::async([this, url, ok, bytes = std::move(bytes),
                                alive]() mutable {
                    if (!alive || !*alive)
                        return;
                    on_fetch_done(url, ok, std::move(bytes));
                });
                glfwPostEmptyEvent();
            }).detach();
        }
    }

    void on_fetch_done(const std::string &url, bool ok, std::string &&bytes) {
        --m_fetch_inflight;
        m_remote_pending.erase(url);
        if (ok && !bytes.empty()) {
            m_remote_bytes[url] = std::move(bytes);
            if (!m_img_tex.count(url)) {
                int id = create_image_texture(url, m_remote_bytes[url]);
                if (id <= 0)
                    m_remote_failed.insert(url);
            }
        } else {
            m_remote_failed.insert(url);
        }

        if (m_has_message && m_view) {
            Vector2f sc = m_view_scroll ? m_view_scroll->scroll()
                                        : Vector2f(0.f, 0.f);
            m_view->bind_loaded_images();
            if (m_view_scroll)
                m_view_scroll->set_scroll(sc.y());
        }
        for (HtmlDocument *d : m_compose_docs)
            d->bind_loaded_images();
        update_image_status();
        pump_fetches();
    }

    void update_image_status() {
        if (m_doc_remotes.empty() || !m_show_remote_images)
            return;
        int have = 0, fail = 0;
        int n = (int)m_doc_remotes.size();
        for (const auto &u : m_doc_remotes) {
            if (m_img_tex.count(u))
                ++have;
            else if (m_remote_failed.count(u))
                ++fail;
        }
        char buf[256];
        if (have + fail >= n) {
            if (fail)
                std::snprintf(buf, sizeof(buf),
                              "Images %d/%d (%d failed)", have, n, fail);
            else
                std::snprintf(buf, sizeof(buf), "Images %d/%d", have, n);
        } else {
            std::snprintf(buf, sizeof(buf), "Loading images %d/%d", have, n);
        }
        set_status(buf);
    }

    /* (Re-)render the current message — on select, body arrival, theme
       change.  Image bytes bind in place via bind_loaded_images(). */
    /* Re-render the message with the current set of revealed addresses.
     * Cheap enough: this is the same path a message switch already takes. */
    void toggle_expanded_addr(const std::string &addr) {
        std::string low = addr;
        for (char &c : low) c = (char)std::tolower((unsigned char)c);
        if (!m_expanded_addrs.erase(low))
            m_expanded_addrs.insert(low);
        /* render_current() resets the scroll to the top; the user clicked a
         * name, they did not ask to be sent back to the start of the mail. */
        Vector2f keep = m_view_scroll ? m_view_scroll->scroll() : Vector2f(0.f, 0.f);
        render_current();
        if (m_view_scroll) m_view_scroll->set_scroll(keep);
    }

    void render_current() {
        if (!m_has_message) return;
        m_att_preview = false;
        m_gallery.clear();
        m_gallery_sel = -1;
        hide_att_popup();
        clear_image_textures();
        m_has_remote_images = false;
        m_doc_remotes.clear();
        const MailMessage &msg = m_current_message;
        /* HTML and plain/Markdown both go through HtmlDocument so the
         * parchment header card is the same chrome on every message. */
        std::string html = header_html(msg, m_expanded_addrs);
        /* Unrenderable markup falls back to the text part, keeping the card. */
        html += (!msg.html.empty() && html_is_parseable(msg.html))
                    ? msg.html : body_as_html(msg);
        m_view->set_html(with_attachment_slots(html, msg));
        m_has_remote_images = m_view->has_remote_images();
        /* Enabled when this message has remote images, or whenever loading
         * is on so it can always be switched back off.  The pushed state
         * follows the global opt-in, not the message. */
        m_images_btn->set_pushed(m_show_remote_images);
        m_images_btn->set_enabled(m_has_remote_images || m_show_remote_images);
        m_view_scroll->set_scroll(0.0f);
        redraw();
    }

    Widget *make_attachment_strip(Widget *parent) {
        return make_attachment_strip(parent, m_current_message);
    }

    Widget *make_attachment_strip(Widget *parent, const MailMessage &msg) {
        auto vis = visible_attachments(msg);
        if (vis.empty() || !parent) return nullptr;
        auto *strip = new AttachmentStrip(parent);
        for (size_t i = 0; i < vis.size(); ++i) {
            const MailAttachment &a = *vis[i];
            size_t idx = (size_t)(vis[i] - msg.attachments.data());
            int thumb = 0;
            if (attachment_is_photo(a) && image_bytes_decodable(a.data)) {
                std::string key = "attthumb:" + std::to_string(idx) + ":" + a.filename;
                thumb = create_image_texture(key, a.data);
            }
            auto *chip = new AttachmentChip(strip, a, thumb);
            auto alive = m_alive;
            chip->on_open = [this, idx, alive] {
                nanogui::async([this, idx, alive] {
                    if (*alive) open_photo_at(idx);
                });
            };
            if (attachment_is_photo(a))
                chip->on_activate = chip->on_open;
            chip->on_save = [this, chip] { save_attachment(chip->attachment()); };
            chip->on_menu = [this, chip](const Vector2i &p) {
                show_attachment_menu(chip, p);
            };
        }
        return strip;
    }

    void hide_att_popup() {
        if (!m_att_popup) return;
        m_att_popup->set_visible(false);
        if (Screen *s = screen()) {
            /* Leave it parented; next right-click rebuilds the rows. */
            (void)s;
        }
    }

    Window *root_window() {
        for (Widget *c : children())
            if (auto *w = dynamic_cast<Window *>(c))
                if (w->is_root()) return w;
        return nullptr;
    }

    void show_attachment_menu(AttachmentChip *chip, const Vector2i &screen_pos) {
        if (!chip) return;
        Screen *s = screen();
        /* Always hang the menu off the root window. A floating compose
         * dialog as PopupMenu's parent_window makes click-to-close call
         * move_window_to_front() while Screen is still iterating children. */
        Window *w = root_window();
        if (!w) w = chip->window();
        if (!s || !w) return;
        if (m_att_popup && m_att_popup->parent_window() != w) {
            m_att_popup->set_visible(false);
            m_att_popup->dispose();
            m_att_popup = nullptr;
        }
        if (!m_att_popup)
            m_att_popup = new PopupMenu(s, w, nullptr, false);
        while (m_att_popup->child_count() > 0)
            m_att_popup->remove_child_at(m_att_popup->child_count() - 1);

        const MailAttachment att = chip->attachment();
        const bool can_view = attachment_is_inpane_preview(att);
        const bool can_open = can_view ||
            (!attachment_is_exec(att) && !attachment_is_archive(att) &&
             is_open_allowlisted(attachment_ext(att)));
        auto alive = m_alive;
        auto *open_item = new MenuItem(m_att_popup, "Open");
        open_item->set_enabled(can_open);
        open_item->set_callback([this, att, alive] {
            hide_att_popup();
            nanogui::async([this, att, alive] {
                if (*alive) open_attachment(att);
            });
        });
        auto *browser_item = new MenuItem(m_att_popup, "Open in browser");
        browser_item->set_enabled(attachment_opens_in_browser(att));
        browser_item->set_callback([this, att, alive] {
            hide_att_popup();
            nanogui::async([this, att, alive] {
                if (*alive) open_attachment_in_browser(att);
            });
        });
        /* Image attachments only. The clipboard carries an SVG pagemade
         * pastes as a picture; other files keep the menu they had. */
        if (attachment_can_copy_image(att)) {
            auto *copy_item = new MenuItem(m_att_popup, "Copy");
            copy_item->set_callback([this, att, alive] {
                hide_att_popup();
                nanogui::async([this, att, alive] {
                    if (!*alive) return;
                    /* Written out as Open writes it, so the clipboard can
                     * name a file; without one the picture still goes */
                    std::string path, err;
                    if (!write_temp_attachment(att, path, err))
                        path.clear();
                    if (copy_attachment_image(glfw_window(), att, path))
                        set_status("Copied " + att_display_name(att));
                    else
                        set_status("Couldn't copy the image");
                    redraw();
                });
            });
        }
        auto *save_item = new MenuItem(m_att_popup, "Save As\u2026");
        save_item->set_callback([this, att, alive] {
            hide_att_popup();
            nanogui::async([this, att, alive] {
                if (*alive) save_attachment(att);
            });
        });
        auto *dl_item = new MenuItem(m_att_popup, "Save to Downloads");
        dl_item->set_enabled(!att.data.empty());
        dl_item->set_callback([this, att, alive] {
            hide_att_popup();
            nanogui::async([this, att, alive] {
                if (*alive) save_attachment_to_downloads(att);
            });
        });
        if (chip->on_remove) {
            auto rmfn = chip->on_remove;
            auto *rm = new MenuItem(m_att_popup, "Remove");
            rm->set_callback([this, rmfn, alive] {
                hide_att_popup();
                nanogui::async([rmfn, alive] {
                    if (*alive && rmfn) rmfn();
                });
            });
        }

        NVGcontext *ctx = s->nvg_context();
        Vector2i pref = m_att_popup->preferred_size(ctx);
        m_att_popup->set_size(pref);
        m_att_popup->perform_layout(ctx);
        Vector2i pos = visual_screen_pos(chip, screen_pos);
        pos.x() = std::min(pos.x(), std::max(0, s->width() - pref.x()));
        if (pos.y() + pref.y() > s->height())
            pos.y() = std::max(0, pos.y() - pref.y());
        m_att_popup->set_position(pos);
        m_att_popup->set_visible(true);
        s->set_popup_visible(m_att_popup);
        int first = 0;
        for (int i = 0; i < m_att_popup->child_count(); ++i) {
            if (auto *mi = m_att_popup->item(i))
                if (mi->visible() && mi->enabled()) { first = i; break; }
        }
        m_att_popup->set_highlighted_index(first);
        m_att_popup->request_focus();
        redraw();
    }

    void cleanup_att_temps() {
        for (const AttTemp &t : m_att_temps) {
#ifndef _WIN32
            ::unlink(t.file.c_str());
            if (!t.dir.empty()) ::rmdir(t.dir.c_str());
#else
            DeleteFileA(t.file.c_str());
            if (!t.dir.empty()) RemoveDirectoryA(t.dir.c_str());
#endif
        }
        m_att_temps.clear();
    }

    bool write_temp_attachment(const MailAttachment &att, std::string &path_out,
                               std::string &err) {
        const std::string ext = attachment_ext(att);
        const std::string name = sanitize_filename(att.filename, ext);
#ifdef _WIN32
        char tmp[MAX_PATH];
        if (!GetTempPathA(MAX_PATH, tmp)) {
            err = "no temp directory";
            return false;
        }
        char dir[MAX_PATH];
        std::snprintf(dir, sizeof(dir), "%snmail-att-%u", tmp, (unsigned)GetTickCount());
        if (!CreateDirectoryA(dir, nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
            err = "could not create temp folder";
            return false;
        }
        std::string path = std::string(dir) + "\\" + name;
#else
        char tmpl[] = "/tmp/nmail-att-XXXXXX";
        if (!mkdtemp(tmpl)) {
            err = "could not create temp folder";
            return false;
        }
        std::string path = std::string(tmpl) + "/" + name;
#endif
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out) {
            err = "could not write " + path;
            return false;
        }
        out.write(att.data.data(), (std::streamsize)att.data.size());
        out.close();
        if (!out) {
            err = "could not write " + path;
            return false;
        }
#ifndef _WIN32
        ::chmod(path.c_str(), S_IRUSR | S_IWUSR);
#endif
        m_att_temps.push_back({ path,
#ifdef _WIN32
            dir
#else
            tmpl
#endif
        });
        path_out = path;
        return true;
    }

    bool desktop_open_file(const std::string &path) {
        if (path.empty()) return false;
        for (unsigned char c : path)
            if (c < 32) return false;
#ifndef _WIN32
        if (path.front() != '/') return false;
        pid_t pid = fork();
        if (pid == 0) {
            setsid();
            int fd = open("/dev/null", O_RDWR);
            if (fd >= 0) { dup2(fd, 0); dup2(fd, 1); dup2(fd, 2); if (fd > 2) close(fd); }
#ifdef __APPLE__
            execlp("open", "open", path.c_str(), (char *)nullptr);
#else
            execlp("xdg-open", "xdg-open", path.c_str(), (char *)nullptr);
            execlp("gio", "gio", "open", path.c_str(), (char *)nullptr);
#endif
            _exit(127);
        }
        return pid > 0;
#else
        return (int)(intptr_t)ShellExecuteA(NULL, "open", path.c_str(),
                                            NULL, NULL, SW_SHOWNORMAL) > 32;
#endif
    }

    Widget *make_att_preview_bar(Widget *parent) {
        Widget *bar = new Widget(parent);
        auto *fl = new FlexLayout(FlexDirection::Row, JustifyContent::FlexStart,
                                  AlignItems::Center, 0, 10);
        fl->set_padding(2, 4);
        bar->set_layout(fl);
        bar->set_live(true);
        Button *back = new Button(bar, "Back", FA_ARROW_LEFT);
        back->set_callback([this] { close_attachment_preview(); });
        new Label(bar, m_att_preview_name, "sans-bold", 18);
        if (m_gallery_sel >= 0 && m_gallery_sel < (int)m_gallery.size() &&
            !m_gallery[(size_t)m_gallery_sel].decodable) {
            Button *ext = new Button(bar, "Open externally");
            ext->set_callback([this] { open_gallery_external(); });
        }
        return bar;
    }

    void close_attachment_preview() {
        Vector2f keep = m_att_preview_scroll;
        m_att_preview = false;
        m_gallery.clear();
        m_gallery_sel = -1;
        if (m_has_message)
            render_current();
        if (m_view_scroll)
            m_view_scroll->set_scroll(keep);
    }

    /* stb_image (via nvgCreateImageMem) decodes JPEG/PNG/GIF/BMP; with
     * libheif (NMAIL_HAVE_HEIF) HEIC/AVIF count as decodable too. */
    bool image_bytes_decodable(const std::string &data) const {
        if (data.size() < 16) return false;
        int w = 0, h = 0, n = 0;
        if (stbi_info_from_memory(
                (const unsigned char *)data.data(), (int)data.size(),
                &w, &h, &n) != 0)
            return true;
        return nmail_heif_sniff((const uint8_t *)data.data(), data.size());
    }

    /* Photos that are not already shown inline in the HTML. False when
     * none of them can be decoded — caller opens the file externally. */
    bool show_image_gallery(size_t att_index) {
        const auto &atts = m_current_message.attachments;
        if (att_index >= atts.size()) return false;
        /* Clicking another chip must not rebuild or re-decode the strip.
         * Textures stay in m_img_tex until the gallery is closed. */
        int sel = -1;
        if (m_att_preview) {
            for (int i = 0; i < (int)m_gallery.size(); ++i)
                if (m_gallery[(size_t)i].att_index == att_index) { sel = i; break; }
        }
        bool fresh = sel < 0;
        if (fresh) {
            auto vis = visible_attachments(m_current_message);
            std::vector<GalleryItem> items;
            bool any = false;
            for (const MailAttachment *p : vis) {
                if (!attachment_is_photo(*p)) continue;
                size_t idx = (size_t)(p - atts.data());
                bool dec = image_bytes_decodable(p->data);
                if (dec) any = true;
                if (idx == att_index) sel = (int)items.size();
                items.push_back({idx, dec});
            }
            if (!any || sel < 0) return false;
            m_gallery = std::move(items);
            clear_image_textures();
        }

        if (!m_att_preview) {
            m_att_preview_scroll = m_view_scroll ? m_view_scroll->scroll()
                                                 : Vector2f(0.f, 0.f);
        }
        m_gallery_sel = sel;
        m_att_preview = true;
        const MailAttachment &att = atts[m_gallery[(size_t)sel].att_index];
        m_att_preview_name = att_display_name(att);
        hide_att_popup();
        m_has_remote_images = false;
        m_doc_remotes.clear();

        std::string html =
            "<nmail-widget id=\"nmail-att-preview-bar\"></nmail-widget>";
        if (m_gallery[(size_t)sel].decodable) {
            html += "<img src=\"att:" + std::to_string(att_index) + "\" alt=\"\">";
        } else {
            std::string ext = attachment_ext(att);
            for (char &c : ext) c = (char)std::toupper((unsigned char)c);
            if (ext.empty()) ext = "This image";
            html += "<p>" + att_html_escape(ext) +
                    " can't be previewed in the app. "
                    "Use Open externally.</p>";
        }
        html += "<div style=\"height:12px\"></div>"
                "<nmail-widget id=\"nmail-att-gallery\"></nmail-widget>";
        m_view->set_html(html);
        m_images_btn->set_enabled(m_show_remote_images);
        m_images_btn->set_pushed(m_show_remote_images);
        if (m_view_scroll) m_view_scroll->set_scroll(0.0f);
        set_status(m_att_preview_name);
        redraw();
        return true;
    }

    void open_photo_at(size_t idx) {
        if (idx >= m_current_message.attachments.size()) return;
        const MailAttachment &att = m_current_message.attachments[idx];
        if (attachment_is_photo(att) && show_image_gallery(idx))
            return;
        open_attachment(att);
    }

    void open_gallery_external() {
        if (m_gallery_sel < 0 || m_gallery_sel >= (int)m_gallery.size()) return;
        size_t idx = m_gallery[(size_t)m_gallery_sel].att_index;
        if (idx >= m_current_message.attachments.size()) return;
        open_attachment_external(m_current_message.attachments[idx]);
    }

    Widget *make_gallery_strip(Widget *parent) {
        if (m_gallery.empty() || !parent) return nullptr;
        auto *strip = new AttachmentStrip(parent);
        const auto &atts = m_current_message.attachments;
        for (int i = 0; i < (int)m_gallery.size(); ++i) {
            const GalleryItem &g = m_gallery[(size_t)i];
            if (g.att_index >= atts.size()) continue;
            const MailAttachment &a = atts[g.att_index];
            int thumb = 0;
            if (g.decodable) {
                std::string full = "att:" + std::to_string(g.att_index);
                auto have = m_img_tex.find(full);
                if (have != m_img_tex.end())
                    thumb = have->second;
                else
                    thumb = create_thumb_texture(
                        "galthumb:" + std::to_string(g.att_index), a.data);
            }
            auto *chip = new AttachmentChip(strip, a, thumb, 0.55f);
            if (i == m_gallery_sel) chip->set_selected(true);
            auto alive = m_alive;
            size_t idx = g.att_index;
            chip->on_activate = [this, idx, alive] {
                nanogui::async([this, idx, alive] {
                    if (*alive) show_image_gallery(idx);
                });
            };
            chip->on_menu = [this, chip](const Vector2i &p) {
                show_attachment_menu(chip, p);
            };
        }
        return strip;
    }

    void show_attachment_preview(const MailAttachment &att) {
        hide_att_popup();
        m_gallery.clear();
        m_gallery_sel = -1;
        m_att_preview_scroll = m_view_scroll ? m_view_scroll->scroll()
                                             : Vector2f(0.f, 0.f);
        m_att_preview = true;
        m_att_preview_name = att_display_name(att);
        clear_image_textures();
        m_has_remote_images = false;
        m_doc_remotes.clear();
        std::string html = attachment_is_html(att)
                               ? with_preview_bar(att.data)
                               : text_attachment_html(att);
        m_view->set_html(html);
        m_has_remote_images = m_view->has_remote_images();
        m_images_btn->set_pushed(m_show_remote_images);
        m_images_btn->set_enabled(m_has_remote_images || m_show_remote_images);
        if (m_view_scroll)
            m_view_scroll->set_scroll(0.0f);
        set_status(m_att_preview_name);
        redraw();
    }

    std::string downloads_dir() {
#ifdef _WIN32
        const char *up = std::getenv("USERPROFILE");
        std::string d = (up && up[0]) ? std::string(up) + "\\Downloads"
                                      : std::string("Downloads");
        _mkdir(d.c_str());
        return d;
#else
        const char *home = std::getenv("HOME");
        std::string d = (home && home[0]) ? std::string(home) + "/Downloads"
                                          : std::string("Downloads");
        ::mkdir(d.c_str(), 0755);
        return d;
#endif
    }

    std::string unique_path_in(const std::string &dir, const std::string &name) {
#ifdef _WIN32
        const char sep = '\\';
#else
        const char sep = '/';
#endif
        auto exists = [](const std::string &p) {
            std::ifstream in(p, std::ios::binary);
            return (bool)in;
        };
        std::string path = dir + sep + name;
        if (!exists(path)) return path;
        std::string stem = name, ext;
        size_t dot = name.find_last_of('.');
        if (dot != std::string::npos && dot > 0) {
            stem = name.substr(0, dot);
            ext = name.substr(dot);
        }
        for (int i = 1; i < 1000; ++i) {
            path = dir + sep + stem + "-" + std::to_string(i) + ext;
            if (!exists(path)) return path;
        }
        return path;
    }

    void open_attachment_in_browser(const MailAttachment &att) {
        if (attachment_is_exec(att) || !attachment_opens_in_browser(att)) {
            auto *dlg = new MessageDialog(this, MessageDialog::Type::Warning,
                "Blocked",
                "This file cannot be opened in a browser.",
                "OK", "", false);
            dlg->center();
            return;
        }
        std::string path, err;
        if (!write_temp_attachment(att, path, err)) {
            auto *dlg = new MessageDialog(this, MessageDialog::Type::Warning,
                "Open failed", err, "OK", "", false);
            dlg->center();
            return;
        }
        if (!desktop_open_file(path)) {
            auto *dlg = new MessageDialog(this, MessageDialog::Type::Warning,
                "Open failed", "Could not open " + att_display_name(att),
                "OK", "", false);
            dlg->center();
        }
    }

    void save_attachment_to_downloads(const MailAttachment &att) {
        if (att.data.empty()) return;
        std::string ext = attachment_ext(att);
        std::string name = sanitize_filename(att.filename, ext);
        if (attachment_is_exec(att)) {
            if (name.size() < 9 ||
                name.compare(name.size() - 9, 9, ".download") != 0)
                name += ".download";
        }
        std::string path = unique_path_in(downloads_dir(), name);
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out) {
            auto *dlg = new MessageDialog(this, MessageDialog::Type::Warning,
                "Save failed", "Could not write " + path, "OK", "", false);
            dlg->center();
            return;
        }
        out.write(att.data.data(), (std::streamsize)att.data.size());
        if (!out) {
            auto *dlg = new MessageDialog(this, MessageDialog::Type::Warning,
                "Save failed", "Could not write " + path, "OK", "", false);
            dlg->center();
            return;
        }
        set_status("Saved " + path);
    }

    void open_attachment_external(const MailAttachment &att) {
        std::string path, err;
        if (!write_temp_attachment(att, path, err)) {
            auto *dlg = new MessageDialog(this, MessageDialog::Type::Warning,
                "Open failed", err, "OK", "", false);
            dlg->center();
            return;
        }
        if (!desktop_open_file(path)) {
            auto *dlg = new MessageDialog(this, MessageDialog::Type::Warning,
                "Open failed", "Could not open " + att_display_name(att),
                "OK", "", false);
            dlg->center();
        }
    }

    void open_attachment(const MailAttachment &att) {
        if (attachment_is_inpane_preview(att)) {
            show_attachment_preview(att);
            return;
        }
        if (attachment_is_photo(att)) {
            int idx = -1;
            const auto &atts = m_current_message.attachments;
            for (size_t i = 0; i < atts.size(); ++i) {
                if (atts[i].mime == att.mime && atts[i].filename == att.filename &&
                    atts[i].cid == att.cid && atts[i].data.size() == att.data.size()) {
                    idx = (int)i;
                    break;
                }
            }
            if (idx >= 0 && show_image_gallery((size_t)idx))
                return;
        }
        if (attachment_is_exec(att)) {
            auto *dlg = new MessageDialog(this, MessageDialog::Type::Warning,
                "Blocked",
                "This file looks like a program or script and will not be opened.",
                "OK", "", false);
            dlg->center();
            return;
        }
        if (attachment_is_archive(att)) {
            auto *dlg = new MessageDialog(this, MessageDialog::Type::Warning,
                "Archive",
                "Archive files are not opened automatically. Save it instead?",
                "Save As\u2026", "Cancel", true);
            dlg->set_callback([this, att](int i) {
                if (i == 0) save_attachment(att);
            });
            dlg->center();
            return;
        }
        const std::string ext = attachment_ext(att);
        if (!is_open_allowlisted(ext)) {
            auto *dlg = new MessageDialog(this, MessageDialog::Type::Warning,
                "Can't open",
                "This file type is not opened automatically. Save it instead?",
                "Save As\u2026", "Cancel", true);
            dlg->set_callback([this, att](int i) {
                if (i == 0) save_attachment(att);
            });
            dlg->center();
            return;
        }
        open_attachment_external(att);
    }

    void save_attachment(const MailAttachment &att) {
        const std::string ext = attachment_ext(att);
        std::string name = sanitize_filename(att.filename, ext);
        if (attachment_is_exec(att)) {
            if (name.size() < 9 || name.compare(name.size() - 9, 9, ".download") != 0)
                name += ".download";
            auto *dlg = new MessageDialog(this, MessageDialog::Type::Warning,
                "Executable",
                "This file looks like a program or script. It will be saved with a "
                ".download suffix so it is not run by accident.",
                "Save As\u2026", "Cancel", true);
            dlg->set_callback([this, att, name, ext](int i) {
                if (i == 0) save_attachment_to(att, name, ext.empty() ? "bin" : ext);
            });
            dlg->center();
            return;
        }
        if (attachment_is_archive(att)) {
            auto *dlg = new MessageDialog(this, MessageDialog::Type::Question,
                "Save archive",
                "Save " + att_display_name(att) + " to disk?",
                "Save As\u2026", "Cancel", true);
            dlg->set_callback([this, att, name, ext](int i) {
                if (i == 0) save_attachment_to(att, name, ext.empty() ? "zip" : ext);
            });
            dlg->center();
            return;
        }
        save_attachment_to(att, name, ext.empty() ? "dat" : ext);
    }

    void save_attachment_to(const MailAttachment &att, const std::string &name,
                            const std::string &ext) {
        auto paths = file_dialog(
            { { ext, att.mime.empty() ? ext : att.mime } },
            true, false, "");
        if (paths.empty() || paths[0].empty())
            return;
        std::string path = paths[0];
        std::string low = att_lower(path);
        std::string suffix = "." + att_lower(ext);
        if (low.size() < suffix.size() ||
            low.compare(low.size() - suffix.size(), suffix.size(), suffix) != 0)
            path += suffix;
        (void)name;
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out) {
            auto *dlg = new MessageDialog(this, MessageDialog::Type::Warning,
                "Save failed", "Could not write " + path, "OK", "", false);
            dlg->center();
            return;
        }
        out.write(att.data.data(), (std::streamsize)att.data.size());
        if (!out) {
            auto *dlg = new MessageDialog(this, MessageDialog::Type::Warning,
                "Save failed", "Could not write " + path, "OK", "", false);
            dlg->center();
        }
    }

    void save_current_email() {
        if (!m_has_message) return;
        const MailMessage &msg = m_current_message;
        if (msg.raw.empty()) {
            auto *dlg = new MessageDialog(this, MessageDialog::Type::Warning,
                "Save failed", "No original message data to save.",
                "OK", "", false);
            dlg->center();
            return;
        }
        auto paths = file_dialog(
            { {"eml", "Email message (RFC 822)"},
              {"html", "HTML body (browser view)"},
              {"msg", "Email message"} },
            true, false, "");
        if (paths.empty() || paths[0].empty())
            return;
        std::string path = paths[0];
        std::string low = att_lower(path);
        /* The dialog can't report which filter was picked, so the
         * extension decides: .html/.htm saves the message's HTML body
         * verbatim (handy for A/B rendering checks against a browser);
         * anything else is the RFC 822 original, defaulting to .eml. */
        bool as_html = low.size() >= 4 &&
            (low.rfind(".htm") == low.size() - 4 ||
             (low.size() >= 5 && low.rfind(".html") == low.size() - 5));
        if (!as_html) {
            bool has_ext = low.size() >= 4 &&
                (low.rfind(".eml") == low.size() - 4 ||
                 low.rfind(".msg") == low.size() - 4);
            if (!has_ext)
                path += ".eml";
        }

        std::string data;
        if (as_html) {
            data = !msg.html.empty()
                ? msg.html
                : "<!DOCTYPE html>\n<html><body>\n" + body_as_html(msg) +
                  "\n</body></html>\n";
        } else {
            data = msg.raw;
        }

        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out) {
            auto *dlg = new MessageDialog(this, MessageDialog::Type::Warning,
                "Save failed", "Could not write " + path, "OK", "", false);
            dlg->center();
            return;
        }
        out.write(data.data(), (std::streamsize)data.size());
        if (!out) {
            auto *dlg = new MessageDialog(this, MessageDialog::Type::Warning,
                "Save failed", "Could not write " + path, "OK", "", false);
            dlg->center();
            return;
        }
        set_status("Saved " + path);
    }

    /* ---- Preferences window ---- */
    void show_preferences() {
        Preferences::show(this, m_config, contacts_path(),
            [this] { apply_saved_accounts(); },
            [this](Window *win) { close_dialog(win); });
    }

    /* Live sessions follow the config Preferences just wrote. A host or
     * username edit changes MailAccount::id(), so that account reconnects
     * as a new session. An empty host is still being filled in. */
    void apply_saved_accounts() {
        m_config_loaded = true;
        /* Write straight away so enabling the option survives a crash. */
        if (m_config.save_contacts && m_contacts.dirty())
            m_contacts.save(contacts_path());
        for (auto &sess : m_accounts)
            apply_cache_limit(*sess);

        std::vector<std::string> new_ids;
        for (const MailAccount &ma : m_config.accounts)
            if (!ma.host.empty()) new_ids.push_back(ma.id());

        std::vector<std::string> to_remove;
        for (auto &sess : m_accounts)
            if (std::find(new_ids.begin(), new_ids.end(), sess->id()) == new_ids.end())
                to_remove.push_back(sess->id());
        for (const std::string &id : to_remove) remove_account_session(id);

        for (const MailAccount &ma : m_config.accounts) {
            if (ma.host.empty()) continue;
            AccountSession *acct = account(ma.id());
            if (acct) {
                acct->config = ma;
                m_folder_view->update_account(ma.id(), ma.display_name(),
                                              acct->folders, acct->current_folder);
                acct->worker->set_config(ma);
                acct->worker->set_check_interval_min(m_config.check_interval_min);
                acct->worker->connect();
            } else {
                add_account_session(ma);
            }
        }
    }



    /* Close of an unsent composer. Empty windows just go away. Anything
     * with a recipient, subject, body, or attachment is APPENDed to Drafts
     * before the window is destroyed, so a failed save leaves it open.
     * A composer opened from Drafts replaces that message. */
    void save_draft(Window *win, TextBox *to_box, TextBox *subj_box,
                    TextEditor *editor, std::shared_ptr<bool> busy,
                    const OutgoingMail &mail,
                    std::function<void()> unlock = {}) {
        const AccountSession *acct = account(mail.account_id);
        const MailAccount &ma = acct ? acct->config : current_acct().config;
        std::string imap_host = ma.host;
        int imap_port = ma.port;
        std::string user = ma.username;
        std::string pass = ma.password;
        std::string from = ma.from_address();
        if (from.empty()) from = ma.username;
        std::string draft_folder = acct ? acct->drafts_folder() : "Drafts";
        std::string raw = mail.rfc822(from);
        uint32_t replace_uid = mail.replace_uid;
        std::string replace_folder = mail.replace_folder;
        std::string replace_account = mail.replace_account_id;
        std::string replace_host, replace_user, replace_pass;
        int replace_port = 0;
        if (replace_uid) {
            AccountSession *src = account(replace_account);
            if (!src || replace_folder.empty()) {
                replace_uid = 0;
            } else {
                replace_host = src->config.host;
                replace_port = src->config.port;
                replace_user = src->config.username;
                replace_pass = src->config.password;
                /* The server's EXPUNGE echo must not paint "Message deleted"
                 * over the reading pane. The row is removed on success. */
                src->local_expunge_folder = replace_folder;
                src->local_expunge_uid = replace_uid;
            }
        }
        const bool same_login = replace_uid && replace_host == imap_host &&
                                replace_port == imap_port && replace_user == user;
        auto alive = m_alive;
        std::thread([this, win, to_box, subj_box, editor, busy, alive, unlock,
                     imap_host, imap_port, user, pass, draft_folder, raw,
                     replace_uid, replace_folder, replace_account,
                     replace_host, replace_port, replace_user, replace_pass,
                     same_login]() {
            std::string err, replace_err;
            bool ok = imap_upload(imap_host, imap_port, user, pass,
                                  draft_folder, "\\Draft \\Seen", raw, err,
                                  same_login ? replace_uid : 0, replace_folder,
                                  &replace_err);
            if (ok && replace_uid && !same_login) {
                std::string de;
                if (!imap_delete_uid(replace_host, replace_port, replace_user,
                                     replace_pass, replace_folder, replace_uid, de))
                    replace_err = de.empty() ? "could not remove the previous draft" : de;
            }
            nanogui::async(std::function<void()>(
                [this, win, to_box, subj_box, editor, busy, alive, unlock, ok, err,
                 draft_folder, replace_uid, replace_folder, replace_account, replace_err]() {
                    auto disarm = [&]() {
                        AccountSession *src = account(replace_account);
                        if (!src || !replace_uid) return;
                        if (src->local_expunge_folder == replace_folder &&
                            src->local_expunge_uid == replace_uid) {
                            src->local_expunge_folder.clear();
                            src->local_expunge_uid = 0;
                        }
                    };
                    if (!*alive) return;
                    if (ok) {
                        if (replace_uid && replace_err.empty()) {
                            disarm();
                            on_expunged(replace_account, replace_folder, replace_uid, false);
                            if (AccountSession *src = account(replace_account)) {
                                src->local_expunge_folder = replace_folder;
                                src->local_expunge_uid = replace_uid;
                            }
                            set_status("Draft saved to " + draft_folder);
                        } else if (replace_uid) {
                            disarm();
                            set_status("Draft saved; the previous copy is still in " +
                                       replace_folder);
                        } else {
                            set_status("Draft saved to " + draft_folder);
                        }
                        *busy = false;
                        close_dialog(win);
                        return;
                    }
                    disarm();
                    *busy = false;
                    if (to_box && to_box->parent()) to_box->set_editable(true);
                    if (subj_box && subj_box->parent()) subj_box->set_editable(true);
                    if (editor && editor->parent()) editor->set_read_only(false);
                    if (unlock) unlock();
                    set_status("Could not save draft");
                    auto *dlg = new MessageDialog(this, MessageDialog::Type::Warning,
                        "Draft not saved",
                        "The message is still open. Saving to " + draft_folder +
                        " failed.\n\n" + err, "OK", "", false);
                    dlg->center();
                    redraw();
                }));
            glfwPostEmptyEvent();
        }).detach();
    }

    void hide_msg_popup() {
        if (!m_msg_popup) return;
        m_msg_popup->set_visible(false);
    }

    /* Edit for send. A message already in Drafts is marked so a later
     * save overwrites it. */
    void open_existing(const MailMessage &msg, uint32_t uid) {
        AccountSession &acct = current_acct();
        OutgoingMail mail = OutgoingMail::again(msg, current_id());
        if (uid && lower_copy(acct.current_folder) == lower_copy(acct.drafts_folder())) {
            mail.replace_account_id = current_id();
            mail.replace_folder = acct.current_folder;
            mail.replace_uid = uid;
        }
        open_composer(std::move(mail), "Edit Message");
    }

    /* Body is already in hand: open it for editing. Otherwise remember the
     * UID and let the fetch that is already running (or one we start) call
     * back through maybe_open_pending_compose. */
    void edit_for_send() {
        if (!m_email_list) return;
        uint32_t uid = m_email_list->selected_uid();
        if (!uid) { set_status("No message selected"); return; }
        AccountSession &acct = current_acct();
        if (m_has_message && m_rendered_uid == uid) {
            m_compose_after_uid = 0;
            open_existing(m_current_message, uid);
            return;
        }
        MailMessage cached;
        if (body_get(acct, acct.current_folder, uid, cached)) {
            m_compose_after_uid = 0;
            open_existing(cached, uid);
            return;
        }
        m_compose_after_uid = uid;
        set_status("Loading message to edit...");
        if (m_loading_uid != uid)
            acct.worker->fetch_body(acct.current_folder, uid);
        m_loading_uid = uid;
    }

    void maybe_open_pending_compose(uint32_t uid, const MailMessage &msg) {
        if (!uid || uid != m_compose_after_uid) return;
        m_compose_after_uid = 0;
        open_existing(msg, uid);
    }

    void set_selected_seen(bool seen) {
        AccountSession &acct = current_acct();
        const std::vector<uint32_t> uids =
            m_email_list ? m_email_list->selected_uids() : std::vector<uint32_t>();
        if (uids.empty() || acct.current_folder.empty()) {
            set_status("No message selected");
            return;
        }
        acct.worker->cancel_seen();
        for (uint32_t uid : uids) {
            uint64_t modseq = 0;
            for (const MailSummary &s : shown())
                if (s.uid == uid) { modseq = s.modseq; break; }
            acct.worker->set_seen_flag(acct.current_folder, uid, modseq, seen);
        }
        /* Marked unread: the open message mustn't be marked read again */
        m_hold_unread_uid = !seen && uids.size() == 1 ? uids.front() : 0;
        const std::string what = uids.size() == 1 ? std::string()
                                 : " " + std::to_string(uids.size()) + " messages";
        set_status((seen ? "Marking" + what + " as read..." : "Marking" + what + " as unread..."));
    }

    void show_message_menu(const Vector2i &screen_pos) {
        uint32_t uid = m_email_list ? m_email_list->selected_uid() : 0;
        if (!uid) return;
        Screen *s = screen();
        Window *w = root_window();
        if (!s || !w) return;
        hide_att_popup();
        if (m_msg_popup && m_msg_popup->parent_window() != w) {
            m_msg_popup->set_visible(false);
            m_msg_popup->dispose();
            m_msg_popup = nullptr;
        }
        if (!m_msg_popup)
            m_msg_popup = new PopupMenu(s, w, nullptr, false);
        while (m_msg_popup->child_count() > 0)
            m_msg_popup->remove_child_at(m_msg_popup->child_count() - 1);

        AccountSession &acct = current_acct();
        auto lower = [](std::string t) {
            for (char &c : t) c = (char)std::tolower((unsigned char)c);
            return t;
        };
        std::string cur = lower(acct.current_folder);
        bool in_trash = !cur.empty() && lower(acct.dest_folder("Trash")) == cur;
        bool in_junk  = !cur.empty() && lower(acct.dest_folder("Junk")) == cur;
        auto alive = m_alive;
        auto item = [&](const std::string &caption, int icon, bool enabled,
                        std::function<void()> fn) {
            auto *mi = new MenuItem(m_msg_popup, caption, icon);
            mi->set_enabled(enabled);
            mi->set_callback([this, alive, fn]() {
                hide_msg_popup();
                nanogui::async([this, alive, fn]() {
                    if (*alive) fn();
                });
            });
        };
        const size_t count = m_email_list ? m_email_list->selection_count() : 1;
        const std::string n = count > 1 ? " " + std::to_string(count) + " Messages" : "";
        item("Send Message Again", FA_PAPER_PLANE, count <= 1, [this]() { edit_for_send(); });
        new Separator(m_msg_popup);
        item("Delete" + n, FA_TRASH, !in_trash, [this]() { move_selected_to("Trash"); });
        item("Junk" + n, FA_BROOM, !in_junk, [this]() { move_selected_to("Junk"); });
        new Separator(m_msg_popup);
        item(count > 1 ? "Mark" + n + " as Read" : "Mark as read", FA_ENVELOPE_OPEN, true,
             [this]() { set_selected_seen(true); });
        item(count > 1 ? "Mark" + n + " as Unread" : "Mark as unread", FA_ENVELOPE, true,
             [this]() { set_selected_seen(false); });

        NVGcontext *ctx = s->nvg_context();
        Vector2i pref = m_msg_popup->preferred_size(ctx);
        m_msg_popup->set_size(pref);
        m_msg_popup->perform_layout(ctx);
        Vector2i pos = screen_pos;
        pos.x() = std::min(pos.x(), std::max(0, s->width() - pref.x()));
        if (pos.y() + pref.y() > s->height())
            pos.y() = std::max(0, pos.y() - pref.y());
        m_msg_popup->set_position(pos);
        m_msg_popup->set_visible(true);
        s->set_popup_visible(m_msg_popup);
        m_msg_popup->set_highlighted_index(0);
        m_msg_popup->request_focus();
        redraw();
    }

    /* ---- Reply / Forward / New / Edit compose window ---- */
    /* reply: quote original, To = sender.  forward: quote original, empty To,
     * Fwd: subject, original attachments.  neither: blank new message.
     * Edit uses OutgoingMail::again and the same window. */
    void show_compose(bool reply = true, bool forward = false) {
        if ((reply || forward) && !m_has_message) return;
        std::string from_account_id = current_id();
        if (from_account_id.empty() && !m_accounts.empty())
            from_account_id = m_accounts.front()->config.id();
        OutgoingMail mail =
            forward ? OutgoingMail::forward(m_current_message, from_account_id)
          : reply   ? OutgoingMail::reply(m_current_message, from_account_id)
                    : OutgoingMail::fresh(from_account_id);
        const char *title = forward ? "Forward" : reply ? "Reply" : "New Message";
        open_composer(std::move(mail), title);
    }

    void open_composer(OutgoingMail mail, const std::string &title) {
        Window *win = new Window(this, title, true);
        win->set_id(title == "Forward" ? "nmail-forward"
                  : title == "Reply" ? "nmail-reply"
                  : title == "Edit Message" ? "nmail-edit"
                  : "nmail-compose");
        win->set_close_callback([this, win] { close_dialog(win); });
        /* A single-column AdvancedGridLayout instead of a Vertical BoxLayout:
         * BoxLayout never grows children past their preferred size on the
         * main axis, so the message body would stay a fixed height no
         * matter how tall the window got. Row 4 (the body) is the only row
         * with stretch, so it alone absorbs extra height on resize.  Row 6
         * is the attachment chip well.  Row 8 is the send-status row
         * (hidden until a send starts). */
        auto *win_layout = new AdvancedGridLayout(
            {0}, {0, 10, 0, 10, 0, 4, 0, 4, 0, 8, 0}, 12);
        win_layout->set_col_stretch(0, 1.0f);
        win_layout->set_row_stretch(4, 1.0f);
        win->set_layout(win_layout);
        /* Width only. No set_min_height(): an explicit height replaces the
         * content floor, and the body row is what gives space back when the
         * window is capped to the screen. The toolbar and Send / Cancel
         * stay at their own height. */
        win->set_min_width(760);

        /* Which account this message goes out under. `mail.account_id` is
         * the one on screen, or the first configured account when nothing
         * is open yet. The From dropdown can change it before send. */
        const bool multi_account = m_accounts.size() > 1;

        Widget *form = new Widget(win);
        win_layout->set_anchor(form, AdvancedGridLayout::Anchor(0, 0));
        /* Advanced grid so the entry column (stretch=1) absorbs all extra
         * width when the window is resized, while the label column stays
         * pinned to its natural width, flush left. */
        auto *form_layout = new AdvancedGridLayout({0, 8, 0}, {0, 8, 0}, 0);
        form_layout->set_col_stretch(2, 1.0f);
        if (multi_account) {
            // One extra content+gap row pair for the From: field below.
            form_layout->append_row(8);
            form_layout->append_row(0);
        }
        form->set_layout(form_layout);

        int form_row = 0;
        Dropdown *from_box = nullptr;
        if (multi_account) {
            Label *from_lbl = new Label(form, "From:", "sans-bold");
            from_box = new Dropdown(form, Dropdown::ComboBox, "From");
            int sel_idx = 0;
            for (size_t i = 0; i < m_accounts.size(); ++i) {
                const MailAccount &ma = m_accounts[i]->config;
                if (ma.id() == mail.account_id) sel_idx = (int)i;
                from_box->add_item({ma.display_name(), ma.id()}, FA_USER,
                                   [] {}, {{0, 0}}, true);
            }
            from_box->set_selected_index(sel_idx);
            form_layout->set_anchor(from_lbl,
                AdvancedGridLayout::Anchor(0, form_row, Alignment::Minimum, Alignment::Middle));
            form_layout->set_anchor(from_box,
                AdvancedGridLayout::Anchor(2, form_row, Alignment::Fill, Alignment::Middle));
            form_row += 2;
        }

        Label *to_lbl = new Label(form, "To:", "sans-bold");
        AutoCompleteBox *to = new AutoCompleteBox(form);
        to->set_value(mail.to);
        to->set_editable(true);
        /* Complete one recipient at a time so "a@x.com, ja" offers Jane. */
        to->set_token_separator(',');
        to->set_provider([this](const std::string &q) {
            std::vector<AutoCompleteBox::Item> out;
            for (const Contact &c : m_contacts.search(q, 8)) {
                AutoCompleteBox::Item it;
                it.label  = c.name.empty() ? c.address : c.name;
                it.detail = c.name.empty() ? "" : c.address;
                it.value  = format_address(c);
                out.push_back(it);
            }
            return out;
        });
        form_layout->set_anchor(to_lbl,
            AdvancedGridLayout::Anchor(0, form_row, Alignment::Minimum, Alignment::Middle));
        form_layout->set_anchor(to,
            AdvancedGridLayout::Anchor(2, form_row, Alignment::Fill, Alignment::Middle));
        form_row += 2;

        Label *subj_lbl = new Label(form, "Subject:", "sans-bold");
        TextBox *subj = new TextBox(form);
        subj->set_value(mail.subject);
        subj->set_editable(true);
        form_layout->set_anchor(subj_lbl,
            AdvancedGridLayout::Anchor(0, form_row, Alignment::Minimum, Alignment::Middle));
        form_layout->set_anchor(subj,
            AdvancedGridLayout::Anchor(2, form_row, Alignment::Fill, Alignment::Middle));

        /* Format toolbar: WYSIWYG style toggles (Ctrl+B/I/U also work).
         * One row. The window is measured after these buttons exist, so
         * showing or hiding them cannot leave Send / Cancel past the frame.
         * The row can shrink a few pixels when the screen cap needs it. */
        Widget *fmt = new Widget(win);
        fmt->set_layout(new BoxLayout(Orientation::Horizontal,
                                      Alignment::Middle, 0, 4));
        fmt->set_min_height(28);
        fmt->set_max_height(40);
        win_layout->set_anchor(fmt, AdvancedGridLayout::Anchor(0, 2));

        /* Preferred height is a comfortable editor. The minimum is lower
         * so this stretch row absorbs a short screen and the Send row stays
         * inside the window whether or not the formatting buttons are up. */
        /* The body is always light, like the reading pane: mail HTML is
         * authored for a light page. */
        struct ComposeBodySlot : Widget {
            TextEditor *editor = nullptr;
            ZoomScrollPanel *scroll = nullptr;
            HtmlDocument *doc = nullptr;
            NVGcontext *vg = nullptr;
            /* Images in the HTML body.  Owned here, not in m_img_tex, so
             * switching messages in the main window cannot free them while
             * this window still draws them. */
            std::vector<int> textures;
            Color bg = Color(250, 250, 252, 255);
            ComposeBodySlot(Widget *parent, NVGcontext *ctx)
                : Widget(parent), vg(ctx) {
                set_min_height(140);
                editor = new TextEditor(this, TextEditor::Mode::RichText);
                /* Pinch, Ctrl+wheel and Ctrl +/-/0 zoom the HTML body.
                 * Visual zoom like the reading pane (no re-wrap): zoomed
                 * in, the page is wider than the window and two-finger
                 * left/right pans it.  The caret pans the view to stay
                 * visible while typing (HtmlText::scroll_caret). */
                scroll = new ZoomScrollPanel(this, ZoomScrollPanel::ScrollTypes::Both);
                scroll->set_reflow_on_zoom(false);
                scroll->set_zoom_range(0.5, 3.0);
                scroll->set_zoom_enabled(true);
                doc = new HtmlDocument(scroll);
                doc->set_editable(true);
                scroll->set_visible(false);
            }
            std::function<void()> on_destroy;
            ~ComposeBodySlot() override {
                if (on_destroy) on_destroy();
                if (vg)
                    for (int id : textures) nvgDeleteImage(vg, id);
            }
            Vector2i preferred_size(NVGcontext *) const override {
                return Vector2i(640, 300);
            }
            void perform_layout(NVGcontext *ctx) override {
                for (Widget *c : m_children) {
                    if (!c->visible()) continue;
                    c->set_position(Vector2i(0, 0));
                    c->set_size(m_size);
                    c->perform_layout(ctx);
                }
            }
            void draw(NVGcontext *ctx) override {
                nvgBeginPath(ctx);
                nvgRect(ctx, (float)m_pos.x(), (float)m_pos.y(),
                        (float)m_size.x(), (float)m_size.y());
                nvgFillColor(ctx, bg);
                nvgFill(ctx);
                Widget::draw(ctx);
            }
        };
        auto *slot = new ComposeBodySlot(win, nvg_context());
        TextEditor *body = slot->editor;
        HtmlDocument *html_doc = slot->doc;
        auto html_view = std::make_shared<bool>(false);
        body->set_read_only(false);
        body->set_background_color(slot->bg);
        /* TextEditor defaults to a dark-page caret; the body is light. */
        body->set_caret_color(Color(20, 20, 25, 255));
        body->set_selection_color(Color(70, 110, 180, 90));
        Style bs;
        bs.fgColor = view_text_color();
        bs.fontSize = (float)m_config.compose_font_size;
        body->set_default_style(bs);
        body->set_padding(10);
        win_layout->set_anchor(slot, AdvancedGridLayout::Anchor(0, 4));

        /* Busy overlay shown over the body while a send is in flight:
         * same grid cell as the body, added after it so it draws on top
         * and gets input events first (children are hit-tested in reverse
         * order).  Hidden until Spinner::start(). */
        Spinner *spinner = new Spinner(win, "Sending...");
        win_layout->set_anchor(spinner, AdvancedGridLayout::Anchor(0, 4));

        /* Attachment well: compact chips + an Add tile.  Reply/Forward
         * start with the original's files (user can Remove). */
        auto compose_atts =
            std::make_shared<std::vector<MailAttachment>>(mail.attachments);
        auto *att_strip = new AttachmentStrip(win);
        /* A long chip list must not become a floor the body cannot absorb.
         * The 36..180 open range lives in the strip so it can also fold to
         * zero (status-bar paperclip toggle). */
        att_strip->set_open_height_range(36, 180);
        att_strip->set_max_height(180);
        /* Starts folded; the status-bar paperclip (or adding a file)
         * opens it. */
        att_strip->set_expanded(false, false);
        win_layout->set_anchor(att_strip, AdvancedGridLayout::Anchor(0, 6));
        auto rebuild_atts = std::make_shared<std::function<void()>>();
        *rebuild_atts = [this, att_strip, compose_atts, rebuild_atts, win]() {
            hide_att_popup();
            while (att_strip->child_count() > 0)
                att_strip->remove_child_at(att_strip->child_count() - 1);
            for (size_t i = 0; i < compose_atts->size(); ++i) {
                const MailAttachment &a = (*compose_atts)[i];
                int thumb = 0;
                if (a.mime.rfind("image/", 0) == 0 && !a.data.empty())
                    thumb = create_image_texture(
                        "compose-att:" + std::to_string(i) + ":" + a.filename,
                        a.data);
                auto *chip = new AttachmentChip(att_strip, a, thumb, 0.5f);
                chip->on_open = [this, chip] { open_attachment(chip->attachment()); };
                chip->on_save = [this, chip] { save_attachment(chip->attachment()); };
                chip->on_menu = [this, chip](const Vector2i &p) {
                    show_attachment_menu(chip, p);
                };
                chip->on_remove = [compose_atts, rebuild_atts, i]() {
                    if (i < compose_atts->size())
                        compose_atts->erase(compose_atts->begin() +
                                            (std::ptrdiff_t)i);
                    (*rebuild_atts)();
                };
            }
            auto *add = new AddAttachmentChip(att_strip, 0.5f);
            add->on_click = [this, compose_atts, rebuild_atts, att_strip]() {
                auto paths = file_dialog(
                    { {"pdf", "PDF"}, {"png", "PNG image"}, {"jpg", "JPEG image"},
                      {"txt", "Text"}, {"html", "HTML"}, {"zip", "Zip archive"},
                      {"*", "All files"} },
                    false, true, "");
                for (const std::string &path : paths) {
                    if (path.empty()) continue;
                    std::ifstream in(path, std::ios::binary);
                    if (!in) continue;
                    MailAttachment a;
                    size_t slash = path.find_last_of("/\\");
                    a.filename = slash == std::string::npos ? path
                                 : path.substr(slash + 1);
                    a.data.assign((std::istreambuf_iterator<char>(in)),
                                  std::istreambuf_iterator<char>());
                    std::string ext;
                    size_t dot = a.filename.find_last_of('.');
                    if (dot != std::string::npos)
                        ext = att_lower(a.filename.substr(dot + 1));
                    a.mime = mime_from_ext(ext);
                    if (!a.data.empty())
                        compose_atts->push_back(std::move(a));
                }
                (*rebuild_atts)();
                /* New files should be seen: unfold a collapsed well. */
                if (!paths.empty())
                    att_strip->set_expanded(true);
            };
            if (Screen *s = screen()) {
                s->perform_layout();
                s->redraw();
            }
            (void)win;
        };
        (*rebuild_atts)();

        /* Send-status row: label + indeterminate bar, hidden until needed. */
        Widget *status_row = new Widget(win);
        status_row->set_layout(new BoxLayout(Orientation::Horizontal,
                                             Alignment::Middle, 0, 8));
        win_layout->set_anchor(status_row,
                               AdvancedGridLayout::Anchor(0, 8));
        new Label(status_row, "Sending...", "sans", 14);
        IndeterminateBar *send_bar = new IndeterminateBar(status_row);
        send_bar->set_fixed_size(Vector2i(140, 10));
        status_row->set_visible(false);

        auto make_fmt = [&](int icon, TextEditor::StyleFlag f,
                            HtmlDocument::InlineStyle hs,
                            const std::string &tip) {
            Button *b = new Button(fmt, "", icon);
            b->set_flags(Button::Flags::ToggleButton);
            b->set_font_size(20);
            b->set_tooltip(tip);
            b->set_callback([body, html_doc, html_view, f, hs]() {
                /* The click focuses this button. Hand focus back so the
                 * caret stays live. */
                if (*html_view) {
                    html_doc->toggle_inline_style(hs);
                    html_doc->focus_editor();
                } else {
                    body->toggle_style(f);
                    body->request_focus();
                }
            });
            return b;
        };
        Button *fmt_b = make_fmt(FA_BOLD, TextEditor::StyleFlag::Bold,
                                 HtmlDocument::InlineStyle::Bold, "Bold (Ctrl+B)");
        Button *fmt_i = make_fmt(FA_ITALIC, TextEditor::StyleFlag::Italic,
                                 HtmlDocument::InlineStyle::Italic, "Italic (Ctrl+I)");
        Button *fmt_u = make_fmt(FA_UNDERLINE, TextEditor::StyleFlag::Underline,
                                 HtmlDocument::InlineStyle::Underline, "Underline (Ctrl+U)");

        /* Paragraph-level formatting: headings, code block, bullet list.
         * These restyle the whole caret paragraph (see TextEditor). */
        auto make_par = [&](const std::string &caption, int icon,
                            const std::string &tip,
                            std::function<void()> fn) {
            Button *b = icon ? new Button(fmt, "", icon)
                             : new Button(fmt, caption);
            b->set_flags(Button::Flags::ToggleButton);
            b->set_font_size(icon ? 20 : 15);
            b->set_tooltip(tip);
            b->set_callback([fn, body, html_doc, html_view]() {
                fn();
                if (*html_view) html_doc->focus_editor();
                else body->request_focus();
            });
            return b;
        };
        Button *fmt_h1 = make_par("H1", 0, "Heading 1",
                                  [body, html_doc, html_view]() {
            if (*html_view) html_doc->toggle_header(1);
            else body->set_paragraph_header(1);
        });
        Button *fmt_h2 = make_par("H2", 0, "Heading 2",
                                  [body, html_doc, html_view]() {
            if (*html_view) html_doc->toggle_header(2);
            else body->set_paragraph_header(2);
        });
        Button *fmt_h3 = make_par("H3", 0, "Heading 3",
                                  [body, html_doc, html_view]() {
            if (*html_view) html_doc->toggle_header(3);
            else body->set_paragraph_header(3);
        });
        Button *fmt_cb = make_par("</>", 0, "Code block",
                                  [body, html_doc, html_view]() {
            if (*html_view) html_doc->toggle_code();
            else body->toggle_paragraph_code();
        });
        Button *fmt_ls = make_par("", FA_LIST_UL, "Bullet list",
                                  [body, html_doc, html_view]() {
            if (*html_view) html_doc->toggle_bullet();
            else body->toggle_paragraph_bullet();
        });

        /* Base font size for the whole document.  Headings/code scale off
         * this (TextEditor::set_base_font_size), so raising it grows H1 etc.
         * too instead of leaving them frozen at whatever size they were
         * originally applied at. */
        Widget *fmt_spacer = new Widget(fmt);
        fmt_spacer->set_min_width(10);
        fmt_spacer->set_width(10);
        new Label(fmt, "Size:", "sans-bold");
        IntBox<int> *font_size = new IntBox<int>(fmt);
        font_size->set_editable(true);
        font_size->set_spinnable(true);
        font_size->set_min_max_values(8, 36);
        font_size->set_value_increment(1);
        font_size->set_fixed_size(Vector2i(56, 0));
        font_size->set_value(m_config.compose_font_size);
        auto apply_font_size = [this, body, font_size](int v) {
            font_size->set_value(v);   // clamps to [8, 36]
            v = font_size->value();
            m_config.compose_font_size = v;
            save_config(m_config);
            body->set_base_font_size((float)v);
            Style cs = body->code_style();
            cs.fontSize = (float)v;
            body->set_code_style(cs);
            if (body->mode() == TextEditor::Mode::Code) {
                for (auto &p : body->document()->paragraphs)
                    for (Text &r : p->runs)
                        r.style.fontSize = (float)v;
                body->document()->markLayoutDirty();
                if (Screen *s = body->screen()) s->redraw();
            }
        };
        font_size->set_callback(apply_font_size);

        /* Ctrl/Cmd +/- bumps the compose font size, mirroring the main
         * window's viewer zoom shortcut. key_filter runs before
         * TextEditor::keyboard_event's own handling and, if it returns
         * true, before MailApp::keyboard_event's fallback chain ever sees
         * the key -- so this keeps the reply window's +/- from being
         * stolen by the HTML viewer zoom behind it. */
        body->key_filter = [font_size, apply_font_size](int key, int /*scancode*/,
                                                        int action, int mods) {
            if (!(mods & SYSTEM_COMMAND_MOD) ||
                (action != GLFW_PRESS && action != GLFW_REPEAT))
                return false;
            if (key == GLFW_KEY_EQUAL || key == GLFW_KEY_KP_ADD) {
                apply_font_size(font_size->value() + 1);
                return true;
            }
            if (key == GLFW_KEY_MINUS || key == GLFW_KEY_KP_SUBTRACT) {
                apply_font_size(font_size->value() - 1);
                return true;
            }
            return false;
        };

        /* Toolbar state follows the caret. */
        std::function<void()> refresh_fmt =
            [body, html_doc, html_view, fmt_b, fmt_i, fmt_u,
             fmt_h1, fmt_h2, fmt_h3, fmt_cb, fmt_ls]() {
            Style st = *html_view ? html_doc->caret_style() : body->style_at_caret();
            fmt_b->set_pushed(st.bold);
            fmt_i->set_pushed(st.italic);
            fmt_u->set_pushed(st.underline);
            int h = *html_view ? html_doc->caret_header() : body->paragraph_header();
            fmt_h1->set_pushed(h == 1);
            fmt_h2->set_pushed(h == 2);
            fmt_h3->set_pushed(h == 3);
            fmt_cb->set_pushed(*html_view ? html_doc->caret_code()
                                          : body->paragraph_code());
            fmt_ls->set_pushed(*html_view ? html_doc->caret_bullet()
                                          : body->paragraph_bullet());
        };
        body->caret_callback = [refresh_fmt](TextEditor::Position) {
            refresh_fmt();
        };
        body->change_callback = refresh_fmt;
        html_doc->on_caret = refresh_fmt;

        /* A message opened for editing fills the body. Reply and forward
         * leave an empty paragraph, then the quoted original.
         * Plain and Markdown use the rich text editor. HTML uses
         * HtmlDocument so the user edits the formatted message. The
         * original HTML is kept until they type. */
        {
            Document *doc = body->document().get();
            const bool quoted = !mail.quote.preface.empty() || !mail.quote.lines.empty();
            if (!quoted && !mail.body.empty() && mail.format == MailFormat::Markdown) {
                parse_markdown(*doc, mail.body, view_text_color(),
                               (float)m_config.compose_font_size);
            } else if ((!quoted && !mail.body.empty() && mail.format == MailFormat::Html)
                       || !mail.quote.html.empty()) {
                /* HTML is edited in place.  A reply or forward of an HTML
                 * message is one document: an empty compose area, then the
                 * original in a <blockquote type="cite">.  Only the blocks
                 * the user changes are rewritten; the rest of the original
                 * markup (tables, CSS) is sent as it came. */
                *html_view = true;
                body->set_visible(false);
                slot->scroll->set_visible(true);
                html_doc->set_colors(view_text_color(), view_meta_color());
                html_doc->set_background(view_bg_color());
                auto inline_parts = std::make_shared<std::vector<MailAttachment>>();
                for (const MailAttachment &a : m_current_message.attachments)
                    if (!a.cid.empty() && !a.data.empty())
                        inline_parts->push_back(a);
                /* Inline cid: parts, and remote images when the user has
                 * opted in to loading them (the same switch as the reading
                 * pane): bytes already fetched for the message show at
                 * once; the rest are fetched and bound as they land. */
                html_doc->image_resolver = [this, slot, inline_parts](const std::string &src) {
                    auto own = [this, slot](const std::string &bytes) {
                        int id = decode_texture(bytes);
                        if (id <= 0) return HtmlImageInfo{};
                        slot->textures.push_back(id);
                        return make_image_info(id);
                    };
                    if (src.rfind("cid:", 0) == 0) {
                        const std::string cid = src.substr(4);
                        for (const MailAttachment &a : *inline_parts)
                            if (a.cid == cid) return own(a.data);
                        return HtmlImageInfo{};
                    }
                    if (src.rfind("http://", 0) == 0 || src.rfind("https://", 0) == 0) {
                        if (!m_show_remote_images) return HtmlImageInfo{};
                        auto it = m_remote_bytes.find(src);
                        if (it != m_remote_bytes.end()) return own(it->second);
                        queue_remote_fetch(src);
                    }
                    return HtmlImageInfo{};
                };
                m_compose_docs.push_back(html_doc);
                auto alive = m_alive;
                slot->on_destroy = [this, alive, html_doc] {
                    if (!*alive) return;
                    m_compose_docs.erase(std::remove(m_compose_docs.begin(),
                                                     m_compose_docs.end(), html_doc),
                                         m_compose_docs.end());
                };
                html_doc->set_editable(true);
                html_doc->set_html(quoted ? mail.reply_html() : mail.body);
            } else if (!quoted && !mail.body.empty()) {
                doc->paragraphs.clear();
                std::istringstream iss(mail.body);
                std::string line;
                while (std::getline(iss, line)) {
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    doc->addParagraph(line, bs);
                }
                if (doc->paragraphs.empty()) doc->addParagraph();
            } else {
                doc->paragraphs.clear();
                doc->addParagraph();
                if (quoted) {
                    doc->addParagraph();
                    Style meta_s = bs;
                    meta_s.fgColor = view_meta_color();
                    for (const std::string &line : mail.quote.preface) {
                        if (line.empty()) doc->addParagraph();
                        else doc->addParagraph(line, meta_s);
                    }
                    for (const std::string &qline : mail.quote.lines) {
                        Paragraph *qp = doc->addParagraph(qline, bs);
                        qp->leftIndent = 16.0f;
                    }
                }
            }
            doc->markLayoutDirty();
        }
        body->set_caret({0, 0});
        refresh_fmt();

        Widget *buttons = new Widget(win);
        /* Middle column has all the stretch, so it swallows the extra
         * width and pushes the action group flush against the right edge
         * of the window while the format group stays flush left. */
        auto *buttons_layout = new AdvancedGridLayout({0, 0, 0}, {0}, 0);
        buttons_layout->set_col_stretch(1, 1.0f);
        buttons->set_layout(buttons_layout);
        win_layout->set_anchor(buttons, AdvancedGridLayout::Anchor(0, 10));

        Widget *fmt_group = new Widget(buttons);
        fmt_group->set_layout(new BoxLayout(Orientation::Horizontal,
                                            Alignment::Middle, 0, 8));
        buttons_layout->set_anchor(fmt_group,
            AdvancedGridLayout::Anchor(0, 0, Alignment::Minimum, Alignment::Middle));

        /* Send format: plain text, Markdown (MailMate-style markup=
         * markdown), or a generated HTML body. */
        new Label(fmt_group, "Format:", "sans-bold");
        Dropdown *fmt_box = new Dropdown(fmt_group, Dropdown::ComboBox,
                                         "Format");
        /* NB: use the 5-arg add_item — the 2-arg overload installs no
         * callback, so clicking an item would never update the selection. */
        fmt_box->add_item({"Plain text", "fmt_plain"}, FA_FONT,
                          [] {}, {{0, 0}}, true);
        fmt_box->add_item({"Markdown", "fmt_markdown"}, FA_HASHTAG,
                          [] {}, {{0, 0}}, true);
        fmt_box->add_item({"HTML", "fmt_html"}, FA_CODE,
                          [] {}, {{0, 0}}, true);
        fmt_box->set_selected_index(mail.format == MailFormat::Plain ? 0
                                  : mail.format == MailFormat::Html ? 2
                                  : 1);
        /* The HTML view stays HTML. Another format would flatten it. */
        fmt_box->set_selected_callback([fmt_box, html_view](int idx) {
            if (*html_view && idx != 2)
                fmt_box->set_selected_index(2);
        });
        fmt_box->set_tooltip(
            "Plain: raw text.  Markdown: styled here, sent as markup=markdown.  "
            "HTML: formatted editing. Untouched HTML is kept; after you type, "
            "the saved body is paragraphs, headings, lists, links, and images.");

        /* Middle of the status bar: fold / unfold the attachment well. */
        auto *att_toggle = new AttachToggleButton(buttons, att_strip);
        buttons_layout->set_anchor(att_toggle,
            AdvancedGridLayout::Anchor(1, 0, Alignment::Middle, Alignment::Middle));

        Widget *action_group = new Widget(buttons);
        action_group->set_layout(new BoxLayout(Orientation::Horizontal,
                                               Alignment::Middle, 0, 8));
        buttons_layout->set_anchor(action_group,
            AdvancedGridLayout::Anchor(2, 0, Alignment::Maximum, Alignment::Middle));

        auto compose_busy = std::make_shared<bool>(false);
        /* Copy the form into the OutgoingMail that opened this window.
         * in_reply_to stays whatever reply() set. */
        auto snapshot = [this, mail, to, subj, body, fmt_box, compose_atts,
                         from_box, html_doc, html_view]() {
            OutgoingMail m = mail;
            int fmt = fmt_box->selected_index();
            if (fmt < 0) fmt = 1;
            m.format = fmt == 0 ? MailFormat::Plain
                     : fmt == 2 ? MailFormat::Html
                                : MailFormat::Markdown;
            /* Unedited HTML comes back as the string that was opened.
             * After a keystroke, edited_html() writes the paragraph view. */
            if (html_view && *html_view)
                m.body = html_doc->edited_html();
            else
                m.body = fmt == 0 ? body->plain_text()
                       : fmt == 2 ? document_to_html(*body->document())
                                  : document_to_markdown(*body->document());
            m.to = to->value();
            m.subject = subj->value();
            m.attachments = compose_atts ? *compose_atts
                                         : std::vector<MailAttachment>{};
            if (from_box) {
                int idx = from_box->selected_index();
                if (idx >= 0 && idx < (int)m_accounts.size())
                    m.account_id = m_accounts[idx]->config.id();
            }
            return m;
        };
        auto request_close = [this, win, to, subj, body, html_doc, snapshot, compose_busy]() {
            if (*compose_busy) return;
            OutgoingMail draft = snapshot();
            if (draft.blank()) {
                close_dialog(win);
                return;
            }
            *compose_busy = true;
            to->set_editable(false);
            subj->set_editable(false);
            body->set_read_only(true);
            html_doc->set_editable(false);
            set_status("Saving draft...");
            save_draft(win, to, subj, body, compose_busy, draft,
                       [html_doc]() { html_doc->set_editable(true); });
        };
        win->set_close_callback(request_close);

        Button *send = new Button(action_group, "Send", FA_PAPER_PLANE);
        send->set_callback([this, win, send, to, subj, body, html_doc, spinner,
                           status_row, send_bar, snapshot, compose_busy]() {
            if (*compose_busy) return;
            if (to->value().empty()) {
                auto *dlg = new MessageDialog(this,
                    MessageDialog::Type::Warning, "Missing recipient",
                    "Enter a recipient address first.", "OK", "", false);
                dlg->center();
                return;
            }
            {
                OutgoingMail outgoing = snapshot();
                const AccountSession *acct = account(outgoing.account_id);
                const MailAccount &ma = acct ? acct->config : current_acct().config;
                if (ma.from_address().empty()) {
                    std::string who = ma.display_name();
                    auto *dlg = new MessageDialog(this,
                        MessageDialog::Type::Warning, "From address",
                        (who.empty() ? "This account" : who) +
                        " has no email address. Set Email in Preferences. "
                        "The username is used when it is already an email address.",
                        "OK", "", false);
                    dlg->center();
                    return;
                }
            }
            *compose_busy = true;
            send->set_enabled(false);
            /* Lock the composer and show busy feedback while SMTP runs. */
            to->set_editable(false);
            subj->set_editable(false);
            body->set_read_only(true);
            html_doc->set_editable(false);
            status_row->set_visible(true);
            send_bar->start();
            perform_layout();
            spinner->start();
            send_reply(win, send, spinner, status_row, send_bar, to, subj, body,
                       snapshot(), compose_busy,
                       [html_doc]() { html_doc->set_editable(true); });
        });

        Button *cancel = new Button(action_group, "Cancel", FA_TIMES);
        /* Discard. The title-bar close still saves a draft. */
        cancel->set_callback([this, win, compose_busy]() {
            if (*compose_busy) return;
            close_dialog(win);
        });

        /* The attachment rebuild above laid the window out before this
         * toolbar and the Send row existed. Measure again now that the
         * formatting buttons are shown or hidden, then cap to the screen. */
        win->set_size(Vector2i(0, 0));
        win->center();
        win->request_focus();
        /* A reply or forward of HTML: caret in the compose area above the
         * quote (the first editable block). */
        if (*html_view && !mail.quote.html.empty())
            html_doc->focus_editor();
    }

    /* Send on a one-shot thread (SMTP is a separate connection from the
     * IMAP worker); the result is marshalled back with nanogui::async. */
    void send_reply(Window *win, Button *send_btn, Spinner *spinner,
                    Widget *status_row, IndeterminateBar *send_bar,
                    TextBox *to_box, TextBox *subj_box,
                    TextEditor *editor,
                    OutgoingMail mail,
                    std::shared_ptr<bool> compose_busy,
                    std::function<void()> unlock = {}) {
        const AccountSession *acct = account(mail.account_id);
        const MailAccount &ma = acct ? acct->config : current_acct().config;
        SmtpConfig sc;
        sc.host     = ma.smtp_host.empty() ? ma.host : ma.smtp_host;
        sc.port     = ma.smtp_port;
        sc.username = ma.username;
        sc.password = ma.password;
        std::string from = ma.from_address();
        std::string imap_host = ma.host;
        int imap_port = ma.port;
        /* Maddy does not file a copy. Prefer a \Sent mailbox, else a
         * familiar name; APPEND creates it when the server has neither. */
        std::string sent_folder = acct ? acct->sent_folder() : "Sent Messages";

        set_status("Sending...");
        auto alive = m_alive;
        std::thread([this, win, send_btn, spinner, status_row, send_bar, to_box,
                     subj_box, editor, sc, from, mail = std::move(mail),
                     imap_host, imap_port, sent_folder, compose_busy, alive,
                     unlock]() mutable {
            SmtpClient smtp;
            std::string err, raw, save_err;
            bool ok = smtp.send(sc, from, mail.to, mail.subject, mail.body,
                                mail.in_reply_to, mail.format,
                                err, mail.attachments, &raw);
            bool saved = false;
            if (ok) {
                saved = imap_upload(imap_host, imap_port, sc.username, sc.password,
                                    sent_folder, "\\Seen", raw, save_err);
                if (!saved && save_err.empty())
                    save_err = "could not save a copy";
            }
            nanogui::async(std::function<void()>(
                [this, win, send_btn, spinner, status_row, send_bar, to_box,
                 subj_box, editor, ok, err, saved, save_err, sent_folder,
                 compose_busy, alive, unlock]() {
                    if (!*alive) return;
                    if (ok) {
                        if (saved) {
                            set_status("Sent");
                        } else {
                            set_status("Sent, not saved to " + sent_folder);
                            auto *dlg = new MessageDialog(this,
                                MessageDialog::Type::Warning,
                                "Sent, but not saved",
                                "The message was delivered, but saving a copy to "
                                + sent_folder + " failed.\n\n" + save_err,
                                "OK", "", false);
                            dlg->center();
                        }
                        if (is_live_window(win))   // closed meanwhile: already gone
                            win->dispose();
                        sync_taskbar();     // drop its taskbar button
                        redraw();
                    } else {
                        set_status("Send failed");
                        if (compose_busy) *compose_busy = false;
                        /* Restore the composer so the user can retry. */
                        spinner->stop();
                        if (send_bar) send_bar->stop();
                        status_row->set_visible(false);
                        send_btn->set_enabled(true);
                        to_box->set_editable(true);
                        subj_box->set_editable(true);
                        editor->set_read_only(false);
                        if (unlock) unlock();
                        perform_layout();
                        auto *dlg = new MessageDialog(this,
                            MessageDialog::Type::Warning,
                            "Could not send message", err, "OK", "", false);
                        dlg->center();
                    }
                }));
            glfwPostEmptyEvent();
        }).detach();
    }

    /* The non-root window holding keyboard focus (a composer, Accounts),
     * or null when focus is in the main window. */
    Window *focused_dialog() const {
        for (Widget *w : m_focus_path)
            if (auto *win = dynamic_cast<Window *>(w))
                return win->is_root() ? nullptr : win;
        return nullptr;
    }

    static ZoomScrollPanel *find_zoom_panel(Widget *w) {
        if (!w || !w->visible()) return nullptr;
        if (auto *z = dynamic_cast<ZoomScrollPanel *>(w)) return z;
        for (Widget *c : w->children())
            if (ZoomScrollPanel *z = find_zoom_panel(c)) return z;
        return nullptr;
    }

    virtual bool keyboard_event(int key, int scancode,
                                int action, int modifiers) override {
        /* Quit before a focused text field can swallow the key. Command+Q
         * is the macOS system shortcut and never reaches us. */
        if (key == GLFW_KEY_Q && action == GLFW_PRESS &&
            (modifiers & GLFW_MOD_CONTROL)) {
            nanogui::leave();
            return true;
        }
        if (Screen::keyboard_event(key, scancode, action, modifiers))
            return true;
        // Ctrl/Cmd+T toggles light/dark theme at runtime
        if (key == GLFW_KEY_T && action == GLFW_PRESS &&
            (modifiers & SYSTEM_COMMAND_MOD)) {
            apply_theme_mode(m_dark ? ThemeMode::Light : ThemeMode::Dark);
            return true;
        }
        // Ctrl/Cmd+R refreshes from the server
        if (key == GLFW_KEY_R && action == GLFW_PRESS &&
            (modifiers & SYSTEM_COMMAND_MOD)) {
            do_refresh();
            return true;
        }
        if (key == GLFW_KEY_ESCAPE && action == GLFW_PRESS && m_att_preview) {
            close_attachment_preview();
            return true;
        }
        /* Delete moves the selected message to Trash. A focused text
         * field already consumed the key above. */
        if (key == GLFW_KEY_DELETE && action == GLFW_PRESS) {
            move_selected_to("Trash");
            return true;
        }
        // Ctrl/Cmd+S saves the current message as an .eml
        if (key == GLFW_KEY_S && action == GLFW_PRESS &&
            (modifiers & SYSTEM_COMMAND_MOD)) {
            save_current_email();
            return true;
        }
        // Ctrl/Cmd +/-/0 zoom (20% per step) whichever window has focus:
        // the reading pane, or a composer's HTML body.  A dialog with
        // nothing zoomable takes the key and does nothing, rather than
        // zooming the message behind it.
        if ((modifiers & SYSTEM_COMMAND_MOD) && action == GLFW_PRESS &&
            (key == GLFW_KEY_EQUAL || key == GLFW_KEY_KP_ADD ||
             key == GLFW_KEY_MINUS || key == GLFW_KEY_KP_SUBTRACT ||
             key == GLFW_KEY_0 || key == GLFW_KEY_KP_0)) {
            Window *dlg = focused_dialog();
            ZoomScrollPanel *zt = dlg ? find_zoom_panel(dlg) : m_view_scroll;
            if (!zt) return dlg != nullptr;
            Vector2i anchor = Vector2i(zt->width()/2, zt->height()/2);
            if (key == GLFW_KEY_0 || key == GLFW_KEY_KP_0)
                zt->reset_view();
            else
                zt->zoom_by(key == GLFW_KEY_EQUAL || key == GLFW_KEY_KP_ADD
                                ? 1.2 : 1.0/1.2, anchor);
            if (!dlg) {
                char buf[64];
                std::snprintf(buf, sizeof(buf), "Zoom %.0f%%", zt->zoom()*100.0);
                set_status(buf);
            }
            redraw();
            return true;
        }
        return false;
    }

    virtual void draw(NVGcontext *ctx) override {
        pump_preview();
        sync_taskbar();
        // Background gradient
        nvgSave(ctx);
        nvgBeginPath(ctx);
        nvgRect(ctx, 0, 0, m_size.x(), m_size.y());
        NVGpaint bg = m_dark
            ? nvgLinearGradient(ctx, 0, 0, 0, (float)m_size.y(),
                                nvgRGBA(42, 44, 52, 255),
                                nvgRGBA(30, 31, 38, 255))
            : nvgLinearGradient(ctx, 0, 0, 0, (float)m_size.y(),
                                nvgRGBA(235, 237, 242, 255),
                                nvgRGBA(225, 228, 235, 255));
        nvgFillPaint(ctx, bg);
        nvgFill(ctx);
        nvgRestore(ctx);
        Screen::draw(ctx);
    }
};

void Preferences::show(Widget *parent, MailConfig &config,
                       const std::string &contacts_file,
                       const std::function<void()> &on_saved,
                       const std::function<void(Window *)> &close) {
    Window *win = new Window(parent, "Accounts", false);
    win->set_id("nmail-prefs");
    win->set_close_callback([close, win] { close(win); });
    win->set_traffic_lights_mask(0x1);   // close (red) button only
    win->set_layout(new BoxLayout(Orientation::Vertical, Alignment::Fill,
                                  12, 10));
    win->set_min_width(680);

    // Working copy. Written back to `config` only after the file is saved.
    auto accounts = std::make_shared<std::vector<MailAccount>>(config.accounts);
    auto selected = std::make_shared<int>(accounts->empty() ? -1 : 0);

    Split *split = new Split(win, Split::Orientation::Horizontal);
    // Split::set_min_size floors EACH pane, not the widget.
    split->set_min_size(100);
    split->set_max_size({2048, 2048});
    split->set_keep_size_on_resize(true);
    split->set_fixed_first_size(200);
    split->set_min_width(200 + 6 + 380);

    // ---- Left: account list ----
    Widget *left = new Widget(split);
    left->set_layout(new BoxLayout(Orientation::Vertical, Alignment::Fill, 0, 6));
    left->set_min_width(170);

    Widget *list = new Widget(left);
    list->set_layout(new BoxLayout(Orientation::Vertical, Alignment::Fill, 0, 2));

    Button *add_btn = new Button(left, "Add Account", FA_PLUS);

    // ---- Right: settings form for the selected account ----
    Widget *right = new Widget(split);
    right->set_layout(new BoxLayout(Orientation::Vertical, Alignment::Fill, 0, 10));
    right->set_min_width(380);

    Widget *form = new Widget(right);
    auto *form_layout = new GridLayout(Orientation::Horizontal, 2,
                                       Alignment::Middle, 0, 8);
    form_layout->set_col_alignment(
        std::vector<Alignment>{Alignment::Middle, Alignment::Fill});
    form->set_layout(form_layout);

    new Label(form, "Name:", "sans-bold");
    TextBox *name = new TextBox(form);
    name->set_placeholder("e.g. iCloud, Work Gmail");
    name->set_editable(true);
    name->set_alignment(TextBox::Alignment::Right);

    new Label(form, "IMAP server:", "sans-bold");
    TextBox *host = new TextBox(form);
    host->set_placeholder("imap.example.com");
    host->set_editable(true);
    host->set_alignment(TextBox::Alignment::Right);

    new Label(form, "Port:", "sans-bold");
    IntBox<int> *port = new IntBox<int>(form);
    port->set_editable(true);

    new Label(form, "Username:", "sans-bold");
    TextBox *user = new TextBox(form);
    user->set_placeholder("you@example.com");
    user->set_editable(true);
    user->set_alignment(TextBox::Alignment::Right);

    new Label(form, "Email:", "sans-bold");
    TextBox *email = new TextBox(form);
    email->set_placeholder("name@example.com");
    email->set_editable(true);
    email->set_alignment(TextBox::Alignment::Right);
    email->set_tooltip(
        "Sent From when the username is not an email address. "
        "Leave blank when the username already contains @.");

    new Label(form, "Password:", "sans-bold");
    TextBox *pass = new TextBox(form);
    pass->set_editable(true);
    pass->set_alignment(TextBox::Alignment::Right);

    new Label(form, "SMTP server:", "sans-bold");
    TextBox *smtp_host = new TextBox(form);
    smtp_host->set_placeholder("(same as IMAP server)");
    smtp_host->set_editable(true);
    smtp_host->set_alignment(TextBox::Alignment::Right);

    new Label(form, "SMTP port:", "sans-bold");
    IntBox<int> *smtp_port = new IntBox<int>(form);
    smtp_port->set_editable(true);

    Widget *remove_row = new Widget(right);
    remove_row->set_layout(new BoxLayout(Orientation::Horizontal, Alignment::Middle, 0, 8));
    Button *remove_btn = new Button(remove_row, "Remove Account", FA_TRASH);

    /* Flush the visible form into the model for whichever account is
     * currently selected -- called right before switching rows and
     * right before Save, so in-progress edits are never lost. */
    auto commit_current = [=]() {
        if (*selected < 0 || *selected >= (int)accounts->size()) return;
        MailAccount &a = (*accounts)[*selected];
        a.name       = name->value();
        a.host       = host->value();
        a.port       = port->value();
        a.username   = user->value();
        a.email      = email->value();
        a.password   = pass->value();
        a.smtp_host  = smtp_host->value();
        a.smtp_port  = smtp_port->value();
    };

    /* Reflect account `idx` (or blank/disabled fields when idx < 0) in
     * the form. */
    auto populate_fields = [=](int idx) {
        bool have = idx >= 0 && idx < (int)accounts->size();
        MailAccount blank;
        const MailAccount &a = have ? (*accounts)[idx] : blank;
        name->set_value(a.name);
        host->set_value(a.host);
        port->set_value(a.port);
        user->set_value(a.username);
        email->set_value(a.email);
        pass->set_value(a.password);
        smtp_host->set_value(a.smtp_host);
        smtp_port->set_value(a.smtp_port);
        for (Widget *w : {(Widget*)name, (Widget*)host, (Widget*)port,
                         (Widget*)user, (Widget*)email, (Widget*)pass,
                         (Widget*)smtp_host, (Widget*)smtp_port})
            w->set_enabled(have);
        remove_btn->set_enabled(have);
    };

    /* Rebuild the row buttons from `*accounts` -- only needed when
     * accounts are added/removed, not on an ordinary selection click. */
    std::function<void()> rebuild_list = [=]() {
        while (!list->children().empty())
            list->remove_child_at(0);
        for (int i = 0; i < (int)accounts->size(); ++i) {
            const MailAccount &a = (*accounts)[i];
            Button *row = new Button(list, a.display_name(), FA_USER);
            row->set_flags(Button::RadioButton);
            row->set_pushed(i == *selected);
            row->set_callback([=]() {
                commit_current();
                *selected = i;
                populate_fields(i);
            });
        }
        if (Screen *s = win->screen()) s->perform_layout();
    };
    rebuild_list();
    populate_fields(*selected);

    add_btn->set_callback([=]() {
        commit_current();
        MailAccount a;
        a.name = "New Account";
        accounts->push_back(a);
        *selected = (int)accounts->size() - 1;
        rebuild_list();
        populate_fields(*selected);
    });

    remove_btn->set_callback([=]() {
        if (*selected < 0 || *selected >= (int)accounts->size()) return;
        accounts->erase(accounts->begin() + *selected);
        if (*selected >= (int)accounts->size()) *selected = (int)accounts->size() - 1;
        rebuild_list();
        populate_fields(*selected);
    });

    // ---- General (shared, app-wide) settings ----
    Widget *general = new Widget(win);
    auto *general_layout = new GridLayout(Orientation::Horizontal, 2,
                                          Alignment::Middle, 0, 8);
    general_layout->set_col_alignment(
        std::vector<Alignment>{Alignment::Middle, Alignment::Fill});
    general->set_layout(general_layout);

    new Label(general, "Check for mail:", "sans-bold");
    Dropdown *check_interval = new Dropdown(general, Dropdown::ComboBox,
                                            "Check for mail");
    static const int kIntervalMinutes[] = {5, 15, 30, 60};
    check_interval->add_item({"Every 5 minutes", "check_5"}, FA_CLOCK,
                             [] {}, {{0, 0}}, true);
    check_interval->add_item({"Every 15 minutes", "check_15"}, FA_CLOCK,
                             [] {}, {{0, 0}}, true);
    check_interval->add_item({"Every 30 minutes", "check_30"}, FA_CLOCK,
                             [] {}, {{0, 0}}, true);
    check_interval->add_item({"Hourly", "check_60"}, FA_CLOCK,
                             [] {}, {{0, 0}}, true);
    {
        int idx = 1;   // default: 15 minutes
        for (int i = 0; i < 4; ++i)
            if (kIntervalMinutes[i] == config.check_interval_min) idx = i;
        check_interval->set_selected_index(idx);
    }

    new Label(general, "Message cache:", "sans-bold");
    Dropdown *cache_limit = new Dropdown(general, Dropdown::ComboBox,
                                         "Message cache");
    static const int kCacheMb[] = {256, 512, 1024, 2048};
    cache_limit->add_item({"256 MB", "cache_256"}, FA_DATABASE,
                          [] {}, {{0, 0}}, true);
    cache_limit->add_item({"512 MB", "cache_512"}, FA_DATABASE,
                          [] {}, {{0, 0}}, true);
    cache_limit->add_item({"1 GB", "cache_1024"}, FA_DATABASE,
                          [] {}, {{0, 0}}, true);
    cache_limit->add_item({"2 GB", "cache_2048"}, FA_DATABASE,
                          [] {}, {{0, 0}}, true);
    cache_limit->set_tooltip(
        "Memory used to keep messages you have opened, shared by all "
        "accounts. A message larger than this is not downloaded.");
    {
        int idx = 1;
        for (int i = 0; i < 4; ++i)
            if (kCacheMb[i] == config.cache_limit_mb) idx = i;
        cache_limit->set_selected_index(idx);
    }

    new Label(general, "Contacts:", "sans-bold");
    CheckBox *save_contacts = new CheckBox(general, "Remember on disk");
    save_contacts->set_checked(config.save_contacts);
    save_contacts->set_tooltip(
        "Keep addresses harvested from your mail in " +
        contacts_file + " so completions survive a restart. "
        "When off they are kept only for this session.");

    Widget *buttons = new Widget(win);
    buttons->set_layout(new BoxLayout(Orientation::Horizontal,
                                      Alignment::Middle, 0, 8));

    Button *save = new Button(buttons, "Save && Connect", FA_CHECK);
    save->set_callback([parent, win, &config, accounts, commit_current,
                       check_interval, cache_limit, save_contacts,
                       on_saved, close]() {
        commit_current();
        std::string missing;
        for (const MailAccount &a : *accounts) {
            if (!a.from_address().empty()) continue;
            if (!missing.empty()) missing += "\n";
            std::string who = a.display_name();
            missing += who.empty() ? "An account" : who;
        }
        if (!missing.empty()) {
            auto *dlg = new MessageDialog(parent, MessageDialog::Type::Warning,
                "From address",
                "Set Email for:\n\n" + missing +
                "\n\nThe username is used when it is already an email address.",
                "OK", "", false);
            dlg->center();
            return;
        }
        MailConfig next = config;
        next.accounts = *accounts;
        int idx = check_interval->selected_index();
        next.check_interval_min =
            kIntervalMinutes[(idx >= 0 && idx < 4) ? idx : 1];
        int cidx = cache_limit->selected_index();
        next.cache_limit_mb = kCacheMb[(cidx >= 0 && cidx < 4) ? cidx : 1];
        next.save_contacts = save_contacts->checked();
        if (!save_config(next)) {
            auto *dlg = new MessageDialog(parent, MessageDialog::Type::Warning,
                "Save failed",
                "Could not write " + config_path(), "OK", "", false);
            dlg->center();
            return;
        }
        config = std::move(next);
        if (PopupMenu *pop = check_interval->popup())
            pop->set_visible(false);
        if (PopupMenu *pop = cache_limit->popup())
            pop->set_visible(false);
        if (on_saved) on_saved();
        /* Destroy the prefs window after this callback returns so we
           do not free the Save button while it is still running. */
        close(win);
        glfwPostEmptyEvent();
    });

    Button *cancel = new Button(buttons, "Cancel", FA_TIMES);
    cancel->set_callback([close, win]() { close(win); });

    win->center();
    win->request_focus();
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------
int main() {
    chdir_to_bundle_resources();
    try {
        /* The IMAP worker writes to a socket the server may have closed;
         * nanoproxy's socket_write handles EPIPE, but only if SIGPIPE
         * doesn't kill the process first.  Windows has no SIGPIPE. */
#ifndef _WIN32
        signal(SIGPIPE, SIG_IGN);
#endif
        nanogui::init();
        {
            ref<MailApp> app = new MailApp();
            app->dec_ref();
            app->set_visible(true);
            app->draw_all();
            nanogui::mainloop(-1);
        }
        nanogui::shutdown();
    } catch (const std::exception &e) {
        std::string error_msg =
            std::string("Caught a fatal error: ") + std::string(e.what());
        std::cerr << error_msg << std::endl;
#ifdef _WIN32
        /* /SUBSYSTEM:WINDOWS means stderr goes nowhere -- say it in a dialog. */
        MessageBoxA(NULL, error_msg.c_str(), "nmail",
                    MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
#endif
        return -1;
    }
    return 0;
}
