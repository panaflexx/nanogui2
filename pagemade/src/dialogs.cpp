/*
 * pagemade/dialogs.cpp — see dialogs.h.
 */
#include "dialogs.h"

#include "composer/composer.h"
#include "composer/font.h"
#include "font_menu_ui.h"
#include "paragraph_panel.h"
#include "render_nvg.h"
#include "spinbox.h"

#include <nanogui/button.h>
#include <nanogui/checkbox.h>
#include <nanogui/icons.h>
#include <nanogui/label.h>
#include <nanogui/menu.h>
#include <nanogui/layout.h>
#include <nanogui/screen.h>
#include <nanogui/scrollpanel.h>
#include <nanogui/textbox.h>
#include <nanovg.h>
#include <GLFW/glfw3.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <nanogui/fscompat.h>
#include <memory>

using namespace nanogui;
namespace fs = nanogui::fs;

namespace {

int s_open_dialogs = 0;

const Color kDefaultButton(56, 116, 226, 255);
const Color kHintText(110, 110, 110, 255);

std::string folder_of(const std::string &path) {
    return fs::parent_path(path);
}

std::string file_name_of(const std::string &path) {
    return fs::filename(path);
}

std::string default_folder() {
    if (const char *home = std::getenv("HOME")) {
        const std::string docs = fs::join(home, "Documents");
        if (fs::is_directory(docs))
            return docs;
        return home;
    }
    return fs::current_path();
}

std::string ellipsize_left(const std::string &s, size_t max) {
    if (s.size() <= max)
        return s;
    return "…" + s.substr(s.size() - (max - 1));
}

/* Warning or information icon, then a bold headline and a gray note. */
void message_body(ModalDialog *d, int icon, const std::string &headline, const std::string &note,
                  int width) {
    Widget *row = new Widget(d->body());
    row->set_layout(new BoxLayout(Orientation::Horizontal, Alignment::Minimum, 0, 14));
    Label *glyph = new Label(row, std::string(utf8(icon).data()), "icons");
    glyph->set_font_size(44);
    Widget *text = new Widget(row);
    text->set_layout(new BoxLayout(Orientation::Vertical, Alignment::Minimum, 0, 6));
    Label *head = new Label(text, headline, "sans-bold", 18);
    head->set_fixed_size(Vector2i(width, 0));
    if (!note.empty()) {
        Label *small = new Label(text, note, "sans", 15);
        small->set_fixed_size(Vector2i(width, 0));
        small->set_color(kHintText);
    }
}

void open_save_as(Screen *screen, const std::string &current_path, const std::string &folder,
                  const std::string &name, bool embed,
                  std::function<void(const std::string &, bool)> done);

} // namespace

/* ---- ModalDialog ----------------------------------------------------------- */

ModalDialog::ModalDialog(Screen *screen, const std::string &title) : Window(screen, title) {
    ++s_open_dialogs;
    set_modal(true);
    /* Everything right-aligned: the body has a fixed width, so only the
     * button row visibly moves to the right edge. */
    set_layout(new BoxLayout(Orientation::Vertical, Alignment::Maximum, 18, 16));
    m_body = new Widget(this);
    m_body->set_layout(new BoxLayout(Orientation::Vertical, Alignment::Minimum, 0, 10));
    m_buttons = new Widget(this);
    m_buttons->set_layout(new BoxLayout(Orientation::Horizontal, Alignment::Middle, 0, 8));
}

ModalDialog::~ModalDialog() {
    if (!m_closing)
        --s_open_dialogs;
}

bool ModalDialog::any_open() {
    return s_open_dialogs > 0;
}

Button *ModalDialog::add_button(const std::string &caption, std::function<void()> action, Role role,
                                bool closes) {
    Button *b = new Button(m_buttons, caption);
    b->set_fixed_size(Vector2i(std::max(96, (int) caption.size() * 9 + 24), 30));
    b->set_callback([this, b] { press(b); });
    m_actions.push_back({b, std::move(action), closes});
    if (role == Role::Default || role == Role::DefaultCancel) {
        m_default = b;
        b->set_background_color(kDefaultButton);
        b->set_text_color(Color(255, 255, 255, 255));
    }
    if (role == Role::Cancel || role == Role::DefaultCancel)
        m_cancel = b;
    return b;
}

void ModalDialog::add_shortcut(int key, Button *button) {
    m_shortcuts.push_back({key, button});
}

void ModalDialog::open() {
    center();                            // sizes and lays out a new window
    request_focus();
}

void ModalDialog::close() {
    if (m_closing)
        return;
    m_closing = true;
    --s_open_dialogs;
    dispose();
}

void ModalDialog::commit_text_boxes(Widget *w) {
    for (Widget *child : w->children()) {
        if (auto *tb = dynamic_cast<TextBox *>(child))
            if (tb->focused())
                tb->focus_event(false);  // a box commits its text when it loses focus
        commit_text_boxes(child);
    }
}

void ModalDialog::press(Button *button) {
    if (m_closing || !button || !button->enabled())
        return;
    commit_text_boxes(this);
    std::function<void()> fn;
    bool closes = true;
    for (const Action &a : m_actions)
        if (a.button == button) {
            fn = a.fn;
            closes = a.closes;
        }
    if (!closes) {
        if (fn)
            fn();
        return;
    }
    m_closing = true;
    --s_open_dialogs;
    dispose();
    if (fn)
        fn();                            // may open the next dialog
}

bool ModalDialog::keyboard_event(int key, int scancode, int action, int modifiers) {
    if (action == GLFW_PRESS) {
        if (key == GLFW_KEY_ESCAPE && m_cancel) {
            press(m_cancel);
            return true;
        }
        if ((key == GLFW_KEY_ENTER || key == GLFW_KEY_KP_ENTER) && m_default) {
            press(m_default);
            return true;
        }
        if (modifiers & SYSTEM_COMMAND_MOD)
            for (const auto &sc : m_shortcuts)
                if (sc.first == key) {
                    press(sc.second);
                    return true;
                }
    }
    return Window::keyboard_event(key, scancode, action, modifiers);
}

void ModalDialog::draw(NVGcontext *ctx) {
    /* Dim the window behind: a modal dialog should look like one. */
    if (const Screen *s = screen()) {
        nvgSave(ctx);
        nvgResetScissor(ctx);
        nvgBeginPath(ctx);
        nvgRect(ctx, 0, 0, (float) s->width(), (float) s->height());
        nvgFillColor(ctx, nvgRGBA(0, 0, 0, 70));
        nvgFill(ctx);
        nvgRestore(ctx);
    }
    Window::draw(ctx);
}

/* ---- The dialogs -------------------------------------------------------------- */

void ask_save_changes(Screen *screen, const std::string &doc_name,
                      std::function<void(SaveChoice)> done) {
    auto *d = new ModalDialog(screen, "");
    message_body(d, d->theme()->m_message_warning_icon,
                 "Save changes to “" + doc_name + "” before closing it?",
                 "Your changes will be lost if you don't save them.", 330);
    Button *dont = d->add_button("Don't Save", [done] { done(SaveChoice::DontSave); });
    d->add_button("Cancel", [done] { done(SaveChoice::Cancel); }, ModalDialog::Role::Cancel);
    d->add_button("Save", [done] { done(SaveChoice::Save); }, ModalDialog::Role::Default);
    d->add_shortcut(GLFW_KEY_D, dont);
    d->open();
}

void ask_replace(Screen *screen, const std::string &path, std::function<void(bool)> done) {
    auto *d = new ModalDialog(screen, "");
    message_body(d, d->theme()->m_message_warning_icon,
                 "“" + file_name_of(path) + "” already exists. Do you want to replace it?",
                 "Replacing it overwrites what is saved there now.", 330);
    d->add_button("Replace", [done] { done(true); });
    d->add_button("Cancel", [done] { done(false); }, ModalDialog::Role::DefaultCancel);
    d->open();
}

void ask_confirm(Screen *screen, const std::string &title, const std::string &message,
                 const std::string &action, std::function<void()> done) {
    auto *d = new ModalDialog(screen, "");
    message_body(d, d->theme()->m_message_warning_icon, title, message, 330);
    d->add_button(action, [done] { if (done) done(); });
    d->add_button("Cancel", {}, ModalDialog::Role::DefaultCancel);
    d->open();
}

void show_alert(Screen *screen, const std::string &title, const std::string &message) {
    auto *d = new ModalDialog(screen, "");
    message_body(d, d->theme()->m_message_information_icon, title, message, 330);
    d->add_button("OK", {}, ModalDialog::Role::DefaultCancel);
    d->open();
}

void ask_text(Screen *screen, const std::string &title, const std::string &label,
              const std::string &initial, const std::string &hint,
              std::function<void(const std::string &)> done) {
    auto text = std::make_shared<std::string>(initial);
    auto *d = new ModalDialog(screen, title);
    Widget *row = new Widget(d->body());
    row->set_layout(new BoxLayout(Orientation::Horizontal, Alignment::Middle, 0, 10));
    new Label(row, label, "sans-bold");
    TextBox *box = new TextBox(row, initial);
    box->set_editable(true);
    box->set_alignment(TextBox::Alignment::Left);
    box->set_fixed_size(Vector2i(260, 28));
    box->set_callback([text](const std::string &v) { *text = v; return true; });
    if (!hint.empty()) {
        Label *h = new Label(d->body(), hint, "sans", 14);
        h->set_fixed_size(Vector2i(320, 0));
        h->set_color(kHintText);
    }
    d->add_button("Cancel", {}, ModalDialog::Role::Cancel);
    d->add_button("OK", [text, done] {
        std::string t = *text;
        while (!t.empty() && std::isspace((unsigned char) t.back())) t.pop_back();
        while (!t.empty() && std::isspace((unsigned char) t.front())) t.erase(0, 1);
        if (!t.empty())
            done(t);
    }, ModalDialog::Role::Default);
    d->open();
    box->request_focus();
}

void ask_place_page(Screen *screen, const std::string &name, int count,
                    std::function<void(int)> done) {
    auto *d = new ModalDialog(screen, "Place Page");
    Label *what = new Label(d->body(), "\u201C" + name + "\u201D has " + std::to_string(count) +
                            " pages.", "sans", 16);
    what->set_fixed_size(Vector2i(320, 0));
    Widget *row = new Widget(d->body());
    row->set_layout(new BoxLayout(Orientation::Horizontal, Alignment::Middle, 0, 10));
    new Label(row, "Page:", "sans-bold");
    IntSpin *box = new IntSpin(row, 1, 1, 1, count);
    box->set_fixed_size(Vector2i(80, 28));
    new Label(row, "of " + std::to_string(count), "sans");
    d->add_button("Cancel", {}, ModalDialog::Role::Cancel);
    d->add_button("Place", [box, count, done] {
        if (done)
            done(std::clamp(box->value(), 1, count) - 1);
    }, ModalDialog::Role::Default);
    d->open();
    box->request_focus();
}

void ask_save_as(Screen *screen, const std::string &current_path, bool embed_assets,
                 std::function<void(const std::string &, bool)> done) {
    const bool untitled = current_path.empty();
    open_save_as(screen, current_path,
                 untitled ? default_folder() : folder_of(current_path),
                 untitled ? std::string("Untitled.pagemade") : file_name_of(current_path),
                 embed_assets, std::move(done));
}

namespace {

void open_save_as(Screen *screen, const std::string &current_path, const std::string &folder,
                  const std::string &name, bool embed,
                  std::function<void(const std::string &, bool)> done) {
    struct State {
        std::string folder, name;
        bool embed;
    };
    auto st = std::make_shared<State>(State{folder, name, embed});

    auto *d = new ModalDialog(screen, "Save Publication");
    Widget *grid = new Widget(d->body());
    auto *layout = new GridLayout(Orientation::Horizontal, 2, Alignment::Middle, 0, 10);
    layout->set_col_alignment({Alignment::Maximum, Alignment::Fill});
    grid->set_layout(layout);

    new Label(grid, "Save as:", "sans-bold");
    TextBox *name_box = new TextBox(grid, st->name);
    name_box->set_editable(true);
    name_box->set_alignment(TextBox::Alignment::Left);
    name_box->set_fixed_size(Vector2i(340, 28));
    name_box->set_callback([st](const std::string &v) { st->name = v; return true; });

    new Label(grid, "In:", "sans-bold");
    Widget *where = new Widget(grid);
    where->set_layout(new BoxLayout(Orientation::Horizontal, Alignment::Middle, 0, 8));
    Label *folder_label = new Label(where, ellipsize_left(st->folder, 34));
    folder_label->set_fixed_size(Vector2i(248, 0));
    folder_label->set_tooltip(st->folder);
    Button *browse = new Button(where, "Browse…");
    browse->set_fixed_size(Vector2i(84, 28));
    browse->set_callback([st, name_box, folder_label] {
        auto paths = file_dialog({{"pagemade", "pagemade publication"}}, true, false, st->folder);
        if (paths.empty() || paths[0].empty())
            return;
        st->folder = folder_of(paths[0]);
        st->name = file_name_of(paths[0]);
        name_box->set_value(st->name);
        folder_label->set_caption(ellipsize_left(st->folder, 34));
        folder_label->set_tooltip(st->folder);
    });

    CheckBox *embed_box = new CheckBox(d->body(), "Embed assets (images, SVGs, fonts)",
                                       [st](bool on) { st->embed = on; });
    embed_box->set_checked(st->embed);
    Label *hint = new Label(d->body(),
                            "Copies the fonts and pictures this publication uses into the "
                            "file, so it opens and prints the same on any computer. Without "
                            "it, the file links to them where they are.",
                            "sans", 14);
    hint->set_fixed_size(Vector2i(430, 0));
    hint->set_color(kHintText);

    d->add_button("Cancel", {}, ModalDialog::Role::Cancel);
    d->add_button("Save", [screen, current_path, st, done] {
        std::string n = st->name;
        while (!n.empty() && std::isspace((unsigned char) n.back())) n.pop_back();
        while (!n.empty() && std::isspace((unsigned char) n.front())) n.erase(0, 1);
        if (n.empty())
            n = "Untitled";
        const std::string ext = std::string(".") + "pagemade";
        if (n.size() < ext.size() || n.compare(n.size() - ext.size(), ext.size(), ext) != 0)
            n += ext;
        const std::string full = fs::join(st->folder, n);
        if (full != current_path && fs::exists(full)) {
            ask_replace(screen, full, [=](bool replace) {
                if (replace)
                    done(full, st->embed);
                else
                    open_save_as(screen, current_path, st->folder, n, st->embed, done);
            });
            return;
        }
        done(full, st->embed);
    }, ModalDialog::Role::Default);
    d->open();
    name_box->request_focus();
}

} // namespace

namespace {

constexpr float kPt = 72.f;

struct Paper { const char *name; float w, h; };   // points, portrait (w <= h)

float mm_pt(float mm) { return mm / 25.4f * kPt; }

const Paper kPapers[] = {
    {"Letter",      8.5f * kPt,  11.f * kPt},
    {"Legal",       8.5f * kPt,  14.f * kPt},
    {"Tabloid",     11.f * kPt,  17.f * kPt},
    {"Statement",   5.5f * kPt,  8.5f * kPt},
    {"Executive",   7.25f * kPt, 10.5f * kPt},
    {"A3",          mm_pt(297),  mm_pt(420)},
    {"A4",          mm_pt(210),  mm_pt(297)},
    {"A5",          mm_pt(148),  mm_pt(210)},
    {"A6",          mm_pt(105),  mm_pt(148)},
    {"4 \u00D7 6",  4.f * kPt,   6.f * kPt},
    {"5 \u00D7 7",  5.f * kPt,   7.f * kPt},
    {"8 \u00D7 10", 8.f * kPt,   10.f * kPt},
    {"6 \u00D7 6",  6.f * kPt,   6.f * kPt},
    {"8 \u00D7 8",  8.f * kPt,   8.f * kPt},
    {"10 \u00D7 10", 10.f * kPt, 10.f * kPt},
    {"12 \u00D7 12", 12.f * kPt, 12.f * kPt},
    {"Square 210 mm (8.3 in)", mm_pt(210), mm_pt(210)},
    {"Square 297 mm (11.7 in)", mm_pt(297), mm_pt(297)},
};
constexpr int kPaperCount = (int) (sizeof kPapers / sizeof kPapers[0]);

bool near_pt(float a, float b) { return std::fabs(a - b) < 0.75f; }

int match_paper(float w, float h) {
    for (int i = 0; i < kPaperCount; ++i) {
        const float pw = kPapers[i].w, ph = kPapers[i].h;
        if ((near_pt(w, pw) && near_pt(h, ph)) || (near_pt(w, ph) && near_pt(h, pw)))
            return i;
    }
    return kPaperCount;
}

Widget *form_row(Widget *parent) {
    Widget *r = new Widget(parent);
    r->set_layout(new BoxLayout(Orientation::Horizontal, Alignment::Middle, 0, 8));
    return r;
}

Label *form_label(Widget *parent, const std::string &text, int width) {
    Label *l = new Label(parent, text, "sans-bold");
    l->set_fixed_size(Vector2i(width, 0));
    return l;
}

FloatSpin *inch_box(Widget *parent, float inches, float step, float lo, float hi,
                    const std::function<void(float)> &fn) {
    auto *box = new FloatSpin(parent, inches, step, lo, hi);
    /* The constructor writes the value with FloatBox's default precision.
     * Set the display format, then write the value again. */
    box->number_format("%.2f");
    box->set_value(inches);
    box->set_units("in");
    box->set_fixed_size(Vector2i(108, 28));
    box->set_callback(fn);
    return box;
}

struct DocForm {
    float width = 8.5f * kPt, height = 11.f * kPt;
    bool landscape = false;
    bool facing = false;
    int pages = 1;
    float top = 0.5f * kPt, bottom = 0.5f * kPt;
    float inside = 0.5f * kPt, outside = 0.5f * kPt;
    int columns = 1;
    float gutter = 12.f;          // 0.167 in
    float bleed = 0.f;
    float grid_start = 0.f, grid_step = 12.f;   // the baseline grid, points
    pagemade::LeadingMethod leading_method = pagemade::LeadingMethod::Proportional;
    bool syncing = false;
    Dropdown *sizes = nullptr;
    FloatSpin *width_box = nullptr, *height_box = nullptr;
    Button *portrait_btn = nullptr, *landscape_btn = nullptr;
    Label *inside_label = nullptr, *outside_label = nullptr;
};

void refresh_size(const std::shared_ptr<DocForm> &st) {
    st->syncing = true;
    if (st->width_box)
        st->width_box->set_value(st->width / kPt);
    if (st->height_box)
        st->height_box->set_value(st->height / kPt);
    if (st->portrait_btn) {
        st->portrait_btn->set_pushed(!st->landscape);
        st->landscape_btn->set_pushed(st->landscape);
    }
    if (st->sizes) {
        const int i = match_paper(st->width, st->height);
        if (st->sizes->selected_index() != i)
            st->sizes->set_selected_index(i);
    }
    st->syncing = false;
}

void use_paper(const std::shared_ptr<DocForm> &st, int index) {
    if (index < 0 || index >= kPaperCount)
        return;
    float w = kPapers[index].w, h = kPapers[index].h;
    if (st->landscape && h > w)
        std::swap(w, h);
    st->width = w;
    st->height = h;
    refresh_size(st);
}

} // namespace

/* The fields New Document and Document Setup share: size, orientation,
 * facing pages, margins, columns and bleed, all from `st`. `count`, when
 * given, gets a page-count field. */
static void build_page_form(Widget *form, const std::shared_ptr<DocForm> &st, IntSpin **count) {
    Widget *size_row = form_row(form);
    form_label(size_row, "Size", 88);
    std::vector<std::string> names;
    for (const Paper &p : kPapers)
        names.emplace_back(p.name);
    names.emplace_back("Custom");
    st->sizes = new Dropdown(size_row, names, {}, Dropdown::ComboBox, names.front());
    st->sizes->set_fixed_size(Vector2i(280, 28));
    st->sizes->set_selected_callback([st](int index) {
        if (!st->syncing)
            use_paper(st, index);
    });

    Widget *wh = form_row(form);
    form_label(wh, "Width", 88);
    st->width_box = inch_box(wh, st->width / kPt, 0.125f, 1.f, 48.f, [st](float inches) {
        if (st->syncing)
            return;
        st->width = std::max(kPt, inches * kPt);
        st->landscape = st->width > st->height + 0.5f;
        refresh_size(st);
    });
    form_label(wh, "Height", 64);
    st->height_box = inch_box(wh, st->height / kPt, 0.125f, 1.f, 48.f, [st](float inches) {
        if (st->syncing)
            return;
        st->height = std::max(kPt, inches * kPt);
        st->landscape = st->width > st->height + 0.5f;
        refresh_size(st);
    });

    Widget *orient = form_row(form);
    form_label(orient, "Orientation", 88);
    st->portrait_btn = new Button(orient, "Portrait");
    st->landscape_btn = new Button(orient, "Landscape");
    for (Button *b : {st->portrait_btn, st->landscape_btn}) {
        b->set_flags(Button::RadioButton | Button::ToggleButton);
        b->set_fixed_size(Vector2i(104, 28));
    }
    st->portrait_btn->set_callback([st] {
        st->landscape = false;
        if (st->width > st->height)
            std::swap(st->width, st->height);
        refresh_size(st);
    });
    st->landscape_btn->set_callback([st] {
        st->landscape = true;
        if (st->height > st->width)
            std::swap(st->width, st->height);
        refresh_size(st);
    });

    Widget *face_row = form_row(form);
    form_label(face_row, "", 88);
    CheckBox *facing = new CheckBox(face_row, "Facing Pages");
    facing->set_checked(st->facing);
    if (count) {
        form_label(face_row, "Page Count", 92);
        IntSpin *pages = new IntSpin(face_row, st->pages, 1, 1, 999);
        pages->set_fixed_size(Vector2i(72, 28));
        pages->set_callback([st](int n) { st->pages = std::max(1, n); });
        *count = pages;
    }

    Label *margins = new Label(form, "Margin Guides", "sans-bold", 16);
    margins->set_fixed_size(Vector2i(200, 0));
    Widget *tb = form_row(form);
    form_label(tb, "Top", 88);
    inch_box(tb, st->top / kPt, 0.05f, 0.f, 20.f, [st](float v) { st->top = std::max(0.f, v * kPt); });
    form_label(tb, "Bottom", 64);
    inch_box(tb, st->bottom / kPt, 0.05f, 0.f, 20.f, [st](float v) { st->bottom = std::max(0.f, v * kPt); });
    Widget *lr = form_row(form);
    st->inside_label = form_label(lr, st->facing ? "Inside" : "Left", 88);
    inch_box(lr, st->inside / kPt, 0.05f, 0.f, 20.f, [st](float v) { st->inside = std::max(0.f, v * kPt); });
    st->outside_label = form_label(lr, st->facing ? "Outside" : "Right", 64);
    inch_box(lr, st->outside / kPt, 0.05f, 0.f, 20.f, [st](float v) { st->outside = std::max(0.f, v * kPt); });
    facing->set_callback([st](bool on) {
        st->facing = on;
        st->inside_label->set_caption(on ? "Inside" : "Left");
        st->outside_label->set_caption(on ? "Outside" : "Right");
    });

    Label *columns = new Label(form, "Column Guides", "sans-bold", 16);
    columns->set_fixed_size(Vector2i(200, 0));
    Widget *col = form_row(form);
    form_label(col, "Columns", 88);
    IntSpin *cols = new IntSpin(col, st->columns, 1, 1, 24);
    cols->set_fixed_size(Vector2i(72, 28));
    cols->set_callback([st](int n) { st->columns = std::max(1, n); });
    form_label(col, "Gutter", 64);
    inch_box(col, st->gutter / kPt, 0.01f, 0.f, 5.f, [st](float v) { st->gutter = std::max(0.f, v * kPt); });

    Label *bleed = new Label(form, "Bleed", "sans-bold", 16);
    bleed->set_fixed_size(Vector2i(200, 0));
    Widget *bl = form_row(form);
    form_label(bl, "All sides", 88);
    FloatSpin *bleed_box = inch_box(bl, st->bleed / kPt, 0.0625f, 0.f, 1.f,
                                    [st](float v) { st->bleed = std::clamp(v * kPt, 0.f, 72.f); });
    bleed_box->set_tooltip("How far pictures and fills that run off the page carry on past the "
                           "trim. Most printers want 0.125 in (3 mm); Prodigi wants none.");
    Label *hint = new Label(bl, "0 when nothing runs off the page", "sans", 14);
    hint->set_color(Color(110, 110, 110, 255));

    Label *gridl = new Label(form, "Baseline Grid", "sans-bold", 16);
    gridl->set_fixed_size(Vector2i(200, 0));
    Widget *gr = form_row(form);
    form_label(gr, "Start", 88);
    inch_box(gr, st->grid_start / kPt, 0.05f, 0.f, 20.f,
             [st](float v) { st->grid_start = std::max(0.f, v * kPt); });
    form_label(gr, "Every", 64);
    FloatSpin *step_box = inch_box(gr, st->grid_step / kPt, 0.01f, 0.f, 2.f,
                                   [st](float v) { st->grid_step = std::max(0.f, v * kPt); });
    step_box->set_tooltip("Paragraphs set to Align to Grid (Paragraph panel) put every\n"
                          "baseline on a grid line. 0 turns the grid off.");

    Label *textl = new Label(form, "New Text", "sans-bold", 16);
    textl->set_fixed_size(Vector2i(200, 0));
    Widget *lm = form_row(form);
    form_label(lm, "Leading", 88);
    auto *method = new Dropdown(lm, std::vector<std::string>(kLeadingMethodNames, kLeadingMethodNames + 3), {},
                                Dropdown::ComboBox, kLeadingMethodNames[(int) st->leading_method]);
    method->set_fixed_size(Vector2i(150, 28));
    method->set_selected_index((int) st->leading_method);
    method->set_tooltip("The leading method new text starts with: Proportional (PageMaker),\n"
                        "Baseline (InDesign) or Top of caps. Text already placed keeps its own.");
    method->set_selected_callback([st](int i) {
        if (i >= 0 && i < 3)
            st->leading_method = (pagemade::LeadingMethod) i;
    });
    refresh_size(st);
}

/* The setup the fields describe */
static pagemade::PageSetup form_setup(const DocForm &st) {
    pagemade::PageSetup s;
    s.width = std::max(kPt, st.width);
    s.height = std::max(kPt, st.height);
    s.margin_top = std::max(0.f, st.top);
    s.margin_bottom = std::max(0.f, st.bottom);
    s.margin_inside = std::max(0.f, st.inside);
    s.margin_outside = std::max(0.f, st.outside);
    s.columns = std::max(1, st.columns);
    s.gutter = std::max(0.f, st.gutter);
    s.facing = st.facing;
    s.bleed = std::clamp(st.bleed, 0.f, 72.f);
    s.grid_start = std::max(0.f, st.grid_start);
    s.grid_step = std::clamp(st.grid_step, 0.f, 288.f);
    s.leading_method = st.leading_method;
    return s;
}

void ask_new_document(Screen *screen, std::function<void(const NewDocument &)> done) {
    auto st = std::make_shared<DocForm>();
    auto *d = new ModalDialog(screen, "New Document");
    Widget *form = d->body();
    form->set_fixed_size(Vector2i(520, 0));
    IntSpin *count = nullptr;
    build_page_form(form, st, &count);

    d->add_button("Cancel", {}, ModalDialog::Role::Cancel);
    d->add_button("OK", [st, done] {
        NewDocument spec;
        spec.setup = form_setup(*st);
        spec.pages = std::max(1, st->pages);
        if (done)
            done(spec);
    }, ModalDialog::Role::Default);
    d->open();
}

void ask_document_setup(Screen *screen, const pagemade::PageSetup &current, size_t page_count,
                        std::function<void(const pagemade::PageSetup &, pagemade::SetupAdjust,
                                           const pagemade::SetupAdjustOptions &)> done) {
    auto st = std::make_shared<DocForm>();
    st->width = current.width;
    st->height = current.height;
    st->landscape = current.width > current.height + 0.5f;
    st->facing = current.facing;
    st->pages = (int) page_count;
    st->top = current.margin_top;
    st->bottom = current.margin_bottom;
    st->inside = current.margin_inside;
    st->outside = current.margin_outside;
    st->columns = current.columns;
    st->gutter = current.gutter;
    st->bleed = current.bleed;
    st->grid_start = current.grid_start;
    st->grid_step = current.grid_step;
    st->leading_method = current.leading_method;

    auto *d = new ModalDialog(screen, "Document Setup");
    Widget *form = d->body();
    form->set_fixed_size(Vector2i(520, 0));
    build_page_form(form, st, nullptr);

    Label *items = new Label(form, "Items Already Placed", "sans-bold", 16);
    items->set_fixed_size(Vector2i(300, 0));
    Widget *row = form_row(form);
    form_label(row, "Existing items", 88);
    auto *how = new Dropdown(row, {"Adjust layout", "Scale to the new page", "Leave in place",
                                   "Automagical"}, {},
                             Dropdown::ComboBox, "Adjust layout");
    how->set_fixed_size(Vector2i(280, 28));
    how->set_tooltip("Adjust layout: items follow the margins and columns; text reflows and "
                     "pictures keep their proportions.\n"
                     "Scale: everything, type included, scales with the page.\n"
                     "Leave in place: only the guides change.\n"
                     "Automagical: for photo pages; rows and columns of pictures stay lined "
                     "up, full-bleed pictures stay full bleed, and pictures are cropped "
                     "again to fill their frames.");
    auto choice = std::make_shared<int>(0);
    Widget *grow = form_row(form);
    form_label(grow, "", 88);
    auto fixed = std::make_shared<bool>(true);
    auto *gutters = new CheckBox(grow, "Keep gutter widths", [fixed](bool on) { *fixed = on; });
    gutters->set_checked(true);
    gutters->set_tooltip("On: the gaps between pictures and blocks stay as wide as they are.\n"
                         "Off: they grow or shrink with the page.");
    gutters->set_enabled(false);
    how->set_selected_callback([choice, gutters](int i) {
        *choice = i;
        gutters->set_enabled(i == 3);
    });
    Label *what = new Label(form,
                            "Adjust layout keeps blocks in their columns and on their margins. "
                            "Scale keeps the look at a new size. Leave in place moves nothing. "
                            "Automagical keeps a photo layout's edges, bleed and gutters, "
                            "cropping pictures to fit.",
                            "sans", 14);
    what->set_fixed_size(Vector2i(500, 0));
    what->set_color(Color(110, 110, 110, 255));

    d->add_button("Cancel", {}, ModalDialog::Role::Cancel);
    d->add_button("OK", [st, done, choice, fixed] {
        using pagemade::SetupAdjust;
        const SetupAdjust a = *choice == 1 ? SetupAdjust::Scale
                            : *choice == 2 ? SetupAdjust::Leave
                            : *choice == 3 ? SetupAdjust::Automagical : SetupAdjust::Adjust;
        pagemade::SetupAdjustOptions opt;
        opt.fixed_gutters = *fixed;
        if (done)
            done(form_setup(*st), a, opt);
    }, ModalDialog::Role::Default);
    d->open();
}

void commit_text_boxes(Widget *w) {
    for (Widget *child : w->children()) {
        if (auto *tb = dynamic_cast<TextBox *>(child))
            if (tb->focused())
                tb->focus_event(false);
        commit_text_boxes(child);
    }
}

/* Enable or disable every field under `w`. */
static void set_fields_enabled(Widget *w, bool on) {
    for (Widget *child : w->children()) {
        if (dynamic_cast<TextBox *>(child) || dynamic_cast<Button *>(child) ||
            dynamic_cast<CheckBox *>(child))
            child->set_enabled(on);
        set_fields_enabled(child, on);
    }
}

/* Element > Text Frame Options: the selected text blocks' insets and how
 * their text sits vertically. Inches, like the Document Setup margins. */
struct TextFramePanel::State {
    pagemade::TextFrame frame, before;
    FloatSpin *box[4] = {};              // left, top, right, bottom
    Dropdown *valign = nullptr;
    Widget *content = nullptr;
    Button *defaults = nullptr;
    bool enabled = false, loading = false;
    std::function<void(const pagemade::TextFrame &, const pagemade::TextFrame &, const void *)> apply;
};

static const pagemade::VAlign kVAligns[] = {pagemade::VAlign::Top, pagemade::VAlign::Center,
                                            pagemade::VAlign::Bottom, pagemade::VAlign::Justify};

TextFramePanel::TextFramePanel(
    Widget *parent,
    std::function<void(const pagemade::TextFrame &, const pagemade::TextFrame &, const void *)> apply)
    : ToolPanel(parent) {
    auto st = std::make_shared<State>();
    m_state = st;
    st->apply = std::move(apply);
    set_layout(new BoxLayout(Orientation::Vertical, Alignment::Minimum, 14, 0));
    Widget *form = new Widget(this);
    st->content = form;
    form->set_layout(new BoxLayout(Orientation::Vertical, Alignment::Minimum, 0, 8));

    /* Hand the edit on: before and after, and the box being spun */
    auto commit = [st](const void *merge) {
        if (st->loading || !st->enabled || !st->apply)
            return;
        const pagemade::TextFrame before = st->before, after = st->frame;
        st->before = after;
        st->apply(before, after, merge);
    };

    new Label(form, "Text Inset", "sans-bold", 16);
    Widget *grid = new Widget(form);
    auto *layout = new GridLayout(Orientation::Horizontal, 2, Alignment::Middle, 0, 8);
    layout->set_col_alignment({Alignment::Maximum, Alignment::Fill});
    grid->set_layout(layout);
    static const char *kSides[] = {"Left", "Top", "Right", "Bottom"};
    for (int i = 0; i < 4; ++i) {
        form_label(grid, kSides[i], 56);
        FloatSpin *box = inch_box(grid, 0.f, 0.01f, 0.f, 5.f, {});
        box->set_callback([st, commit, box, i](float v) {
            float *side[] = {&st->frame.inset_left, &st->frame.inset_top, &st->frame.inset_right,
                             &st->frame.inset_bottom};
            *side[i] = std::max(0.f, v * kPt);
            commit(box->spinning() ? box : nullptr);
        });
        st->box[i] = box;
    }

    new Label(form, "Vertical Alignment", "sans-bold", 16);
    st->valign = new Dropdown(form, {"Top", "Center", "Bottom", "Justified"}, {},
                              Dropdown::ComboBox, "Top");
    st->valign->set_fixed_size(Vector2i(172, 28));
    st->valign->set_tooltip("Where the text sits when it doesn't fill the block. Justified spreads\n"
                            "the lines so the first and last reach the block's edges.");
    st->valign->set_selected_callback([st, commit](int i) {
        if (i < 0 || i >= 4)
            return;
        st->frame.valign = kVAligns[i];
        commit(nullptr);
    });

    Widget *actions = new Widget(form);
    actions->set_layout(new BoxLayout(Orientation::Horizontal, Alignment::Middle, 0, 0));
    st->defaults = new Button(actions, "Default");
    st->defaults->set_fixed_size(Vector2i(88, 28));
    st->defaults->set_tooltip("No insets, text at the top");
    st->defaults->set_callback([this, commit] {
        commit_text_boxes(this);
        /* Every field, not only those that differ from the first block's:
         * a `before` unlike the defaults in each field */
        pagemade::TextFrame unlike{-1.f, -1.f, -1.f, -1.f, pagemade::VAlign::Center};
        m_state->before = unlike;
        m_state->frame = pagemade::TextFrame{};
        commit(nullptr);
    });
    load(nullptr);
}

TextFramePanel::~TextFramePanel() = default;

int TextFramePanel::preferred_content_height(NVGcontext *ctx, int) {
    return m_state ? m_state->content->preferred_size(ctx).y() + 2 * 14 : -1;
}

void TextFramePanel::load(const pagemade::TextFrame *frame) {
    State &st = *m_state;
    if (st.valign->popup() && st.valign->popup()->visible())
        return;
    st.loading = true;
    st.enabled = frame != nullptr;
    st.frame = st.before = frame ? *frame : pagemade::TextFrame{};
    const float sides[] = {st.frame.inset_left, st.frame.inset_top, st.frame.inset_right,
                           st.frame.inset_bottom};
    for (int i = 0; i < 4; ++i)
        if (!st.box[i]->focused() && !st.box[i]->spinning())
            st.box[i]->set_value(sides[i] / kPt);
    for (int i = 0; i < 4; ++i)
        if (kVAligns[i] == st.frame.valign)
            st.valign->set_selected_index(i);
    set_fields_enabled(st.content, st.enabled);
    st.valign->set_enabled(st.enabled);
    st.loading = false;
}

namespace {

using pagemade::Caps;
using pagemade::CharStyle;
using pagemade::FaceDesc;
using pagemade::FontLibrary;
using pagemade::FontMenuModel;
using pagemade::FontMenuView;
using pagemade::GlyphRun;
using pagemade::PlacedGlyph;
using pagemade::font_menu_query_edit;
using pagemade::refill_font_menu;

/* The sample sentence in the edited style. It wraps to the box and is set
 * as large as fits (up to about 34 px), so a narrow panel shows a few lines
 * of readable type instead of one shrunken line. Leading is always auto:
 * the box shows the face, not the line spacing. */
class TypePreview : public Widget {
public:
    TypePreview(Widget *parent, FontLibrary *fonts) : Widget(parent), m_fonts(fonts) {}

    void set_style(const CharStyle &cs) {
        m_style = cs;
        m_dirty = true;
    }

    void draw(NVGcontext *ctx) override {
        nvgBeginPath(ctx);
        nvgRoundedRect(ctx, (float) m_pos.x(), (float) m_pos.y(),
                       (float) m_size.x(), (float) m_size.y(), 4.f);
        nvgFillColor(ctx, nvgRGB(255, 255, 255));
        nvgFill(ctx);
        nvgStrokeColor(ctx, nvgRGB(186, 186, 186));
        nvgStrokeWidth(ctx, 1.f);
        nvgStroke(ctx);
        if ((m_dirty || m_laid_for != m_size) && m_fonts)
            lay_out();
        if (m_lines.empty())
            return;
        const float block = m_bottom - m_top;
        nvgSave(ctx);
        nvgIntersectScissor(ctx, (float) m_pos.x() + 1.f, (float) m_pos.y() + 1.f,
                            (float) m_size.x() - 2.f, (float) m_size.y() - 2.f);
        nvgTranslate(ctx, (float) m_pos.x() + kPadX,
                     (float) m_pos.y() + ((float) m_size.y() - block * m_scale) * 0.5f -
                         m_top * m_scale);
        nvgScale(ctx, m_scale, m_scale);
        for (const pagemade::ComposedLine &l : m_lines)
            for (const GlyphRun &r : l.runs)
                pagemade::draw_glyph_run(ctx, r);
        nvgRestore(ctx);
    }

private:
    static constexpr float kPadX = 10.f, kPadY = 8.f;
    static constexpr float kLargest = 34.f, kSmallest = 9.f;   // visual size, px

    /* The largest visual size whose wrapped lines fit the box. */
    void lay_out() {
        m_dirty = false;
        m_laid_for = m_size;
        m_lines.clear();
        CharStyle show = m_style;
        if (!(show.size > 0.f))
            show.size = 12.f;
        show.leading = 0.f;
        const float avail_w = std::max(1.f, (float) m_size.x() - 2.f * kPadX);
        const float avail_h = std::max(1.f, (float) m_size.y() - 2.f * kPadY);
        for (float px = kLargest; px >= kSmallest; px -= 1.f) {
            const float sc = px / show.size;
            pagemade::Story story;
            pagemade::Paragraph para;
            para.style.align = pagemade::Align::Center;
            para.runs.push_back({show, "The quick brown fox jumps over the lazy dog."});
            story.paragraphs.push_back(para);
            pagemade::Composition comp =
                pagemade::compose(story, {{0, 0, avail_w / sc, 1e5f}}, *m_fonts, nullptr);
            if (comp.lines.empty())
                return;
            const float top = comp.lines.front().top;
            const float bottom = comp.lines.back().top + comp.lines.back().leading;
            bool fits = !comp.overset && (bottom - top) * sc <= avail_h;
            for (const pagemade::ComposedLine &l : comp.lines)
                fits = fits && !l.tight;             // no word wider than the box
            if (fits || px - 1.f < kSmallest) {
                m_lines = std::move(comp.lines);
                m_scale = sc;
                m_top = top;
                m_bottom = bottom;
                return;
            }
        }
    }

    FontLibrary *m_fonts = nullptr;
    CharStyle m_style;
    std::vector<pagemade::ComposedLine> m_lines;
    float m_scale = 1.f, m_top = 0.f, m_bottom = 0.f;
    Vector2i m_laid_for{0, 0};
    bool m_dirty = true;
};

struct WeightRow {
    int weight = 400;
    std::string width, label, roman;
};

} // namespace

struct TypeSpecsPanel::State {
    CharStyle style, before;
    FontLibrary *fonts = nullptr;
    FontMenuModel *fonts_menu = nullptr;
    TypePreview *preview = nullptr;
    Label *hint = nullptr, *face_name = nullptr;
    Dropdown *family = nullptr, *weight = nullptr, *slant = nullptr, *caps = nullptr;
    FloatSpin *size_box = nullptr, *leading = nullptr;
    FloatSpin *hscale = nullptr, *tracking = nullptr, *baseline = nullptr;
    CheckBox *underline = nullptr, *strike = nullptr, *kerning = nullptr, *ligatures = nullptr;
    CheckBox *no_break = nullptr;
    Button *reset_btn = nullptr;
    /* The style when the selection was chosen (Reset), and the edit hook */
    CharStyle origin;
    std::function<void()> commit;
    bool enabled = true, loading = false, committing = false;
    /* The parts that rearrange with the width (fit_width). */
    ScrollPanel *scroll = nullptr;
    Widget *form = nullptr, *grid = nullptr, *ws = nullptr, *pair = nullptr;
    Widget *checks = nullptr, *actions = nullptr;
    int arranged_for = -1;                // inner width last arranged for
    std::function<void(const CharStyle &, const CharStyle &, const void *)> apply;
    std::vector<std::string> document, slants;
    std::string query;
    std::vector<WeightRow> rows;
    bool updating = false;
    bool family_unset = false;
    /* Size may be Auto (0): not set, the text's own size shows through
     * (a character style that leaves the size alone) */
    bool size_auto = false;
};

/* The Type window's margin and the gap above the Reset row. */
static const int kTypeMargin = 14, kTypeSpacing = 10;

TypeSpecsPanel::TypeSpecsPanel(Widget *parent, FontLibrary &fonts, FontMenuModel &fonts_menu,
                               std::function<void(const CharStyle &, const CharStyle &, const void *)> apply)
    : ToolPanel(parent) {
    auto st = std::make_shared<State>();
    m_state = st;
    st->fonts = &fonts;
    st->fonts_menu = &fonts_menu;
    st->apply = std::move(apply);

    /* The frame supplies the title, the close button and the dock arrows.
       The fields scroll inside the page when the frame is short. */
    set_layout(new BoxLayout(Orientation::Vertical, Alignment::Maximum, kTypeMargin, kTypeSpacing));
    st->scroll = new ScrollPanel(this, ScrollPanel::ScrollTypes::Vertical);
    /* The scroll panel stretches its child to its full width, under the
     * scroll bar. The holder takes that; the form keeps its own width. */
    Widget *holder = new Widget(st->scroll);
    holder->set_layout(new BoxLayout(Orientation::Horizontal, Alignment::Minimum, 0, 0));
    Widget *form = new Widget(holder);
    st->form = form;
    form->set_layout(new BoxLayout(Orientation::Vertical, Alignment::Fill, 0, 8));

    st->hint = new Label(form,
                         "The selection uses more than one style. An edit changes only that field.",
                         "sans", 14);
    st->hint->set_fixed_size(Vector2i(460, 0));
    st->hint->set_color(Color(110, 110, 110, 255));
    st->hint->set_visible(false);

    st->preview = new TypePreview(form, &fonts);
    st->preview->set_fixed_size(Vector2i(460, 86));
    st->face_name = new Label(form, "", "sans", 14);
    st->face_name->set_color(Color(110, 110, 110, 255));

    Widget *grid = new Widget(form);
    st->grid = grid;

    auto show_preview = [st] {
        std::string name = st->style.family;
        if (!st->style.face.empty())
            name += "   " + st->style.face;
        st->face_name->set_caption(name);
        st->preview->set_style(st->style);
    };
    /* An edit: the preview, then the selection */
    auto refresh_preview = [st, show_preview] {
        show_preview();
        if (st->commit)
            st->commit();
    };
    auto describe_now = [st](int &weight, bool &italic, std::string &width) {
        weight = st->style.bold ? 700 : 400;
        italic = st->style.italic;
        width.clear();
        if (!st->style.face.empty() &&
            st->fonts->describe(st->style.family, st->style.face, weight, italic))
            width = FontLibrary::width_of(st->style.face);
    };
    auto slant_prefer = [st] {
        if (!st->slant)
            return std::string();
        const int i = st->slant->selected_index();
        if (i < 0 || i >= (int) st->slants.size() || st->slants[(size_t) i] == "Roman")
            return std::string();
        return st->slants[(size_t) i];
    };
    auto take_face = [st](const std::string &face) {
        st->style.face = face;
        int w = 400;
        bool it = false;
        if (st->fonts->describe(st->style.family, face, w, it)) {
            st->style.bold = w >= 600;
            st->style.italic = it;
        }
    };
    auto apply_match = [st, take_face](int weight, bool italic, const std::string &width,
                                       const std::string &prefer) {
        std::string chosen;
        st->fonts->match(st->style.family, weight, italic, width, &chosen, prefer);
        if (!chosen.empty())
            take_face(chosen);
    };

    auto rebuild_weights = [st] {
        st->rows.clear();
        const std::vector<FaceDesc> faces = st->fonts->faces(st->style.family);
        for (const FaceDesc &f : faces) {
            if (f.italic)
                continue;
            WeightRow row;
            row.weight = f.weight;
            row.width = FontLibrary::width_of(f.style);
            row.label = f.style;
            row.roman = f.style;
            st->rows.push_back(row);
        }
        for (const FaceDesc &f : faces) {
            if (!f.italic)
                continue;
            const std::string width = FontLibrary::width_of(f.style);
            bool have = false;
            for (const WeightRow &r : st->rows)
                have |= r.weight == f.weight && r.width == width;
            if (have)
                continue;
            WeightRow row;
            row.weight = f.weight;
            row.width = width;
            row.label = f.style;
            st->rows.push_back(row);
        }
        if (st->rows.empty()) {
            WeightRow row;
            row.label = "Regular";
            row.roman = "Regular";
            st->rows.push_back(row);
        }
        std::vector<std::string> labels;
        for (const WeightRow &r : st->rows)
            labels.push_back(r.label);
        int cur_w = st->style.bold ? 700 : 400;
        bool cur_i = false;
        std::string cur_width;
        if (!st->style.face.empty())
            st->fonts->describe(st->style.family, st->style.face, cur_w, cur_i);
        if (!st->style.face.empty())
            cur_width = FontLibrary::width_of(st->style.face);
        int best = 0, best_score = 100000;
        for (int i = 0; i < (int) st->rows.size(); ++i) {
            if ((!st->rows[(size_t) i].roman.empty() && st->rows[(size_t) i].roman == st->style.face) ||
                st->rows[(size_t) i].label == st->style.face) {
                best = i;
                break;
            }
            int score = std::abs(st->rows[(size_t) i].weight - cur_w);
            if (st->rows[(size_t) i].width != cur_width)
                score += 80;
            if (score < best_score) {
                best_score = score;
                best = i;
            }
        }
        st->updating = true;
        st->weight->set_items(labels);
        st->weight->set_selected_index(best);
        st->updating = false;
    };
    auto rebuild_slants = [st] {
        const std::vector<FaceDesc> faces = st->fonts->faces(st->style.family);
        bool roman = faces.empty(), italic = false, oblique = false;
        for (const FaceDesc &f : faces) {
            if (!f.italic)
                roman = true;
            if (f.style.find("Oblique") != std::string::npos)
                oblique = true;
            else if (f.italic)
                italic = true;
        }
        st->slants.clear();
        if (roman)
            st->slants.push_back("Roman");
        if (italic)
            st->slants.push_back("Italic");
        if (oblique)
            st->slants.push_back("Oblique");
        if (st->slants.empty())
            st->slants.push_back("Roman");
        std::string want = "Roman";
        if (st->style.face.find("Oblique") != std::string::npos)
            want = "Oblique";
        else if (st->style.italic)
            want = "Italic";
        int idx = 0;
        for (int i = 0; i < (int) st->slants.size(); ++i)
            if (st->slants[(size_t) i] == want)
                idx = i;
        st->updating = true;
        st->slant->set_items(st->slants);
        st->slant->set_selected_index(idx);
        st->updating = false;
    };

    new Label(grid, "Font", "sans-bold");
    st->family = new Dropdown(grid, Dropdown::ComboBox, "Serif");
    st->family->set_min_size(Vector2i(220, 28));
    st->family->set_max_size(Vector2i(320, 36));
    st->family->set_tooltip("Font family. Type to search all fonts. Click the star to keep a favorite.");

    new Label(grid, "Weight", "sans-bold");
    Widget *ws = new Widget(grid);
    st->ws = ws;
    st->weight = new Dropdown(ws, {"Regular"}, {}, Dropdown::ComboBox, "Regular");
    st->weight->set_min_size(Vector2i(140, 28));
    st->weight->set_max_size(Vector2i(240, 36));
    new Label(ws, "Style", "sans-bold");
    st->slant = new Dropdown(ws, {"Roman"}, {}, Dropdown::ComboBox, "Roman");
    st->slant->set_min_size(Vector2i(100, 28));
    st->slant->set_max_size(Vector2i(150, 36));

    new Label(grid, "Caps", "sans-bold");
    st->caps = new Dropdown(grid, {"Normal", "Small Caps", "All Caps"}, {},
                            Dropdown::ComboBox, "Normal");
    st->caps->set_fixed_size(Vector2i(160, 28));
    st->caps->set_selected_index(st->style.caps == Caps::Small ? 1 : st->style.caps == Caps::All ? 2 : 0);

    /* The number fields spin (spinbox.h). */
    auto metric = [&](const char *label, float value, float step, float lo, float hi,
                      const char *tip, const std::function<void(float)> &set) {
        new Label(grid, label, "sans-bold");
        auto *box = new FloatSpin(grid, value, step, lo, hi);
        box->number_format("%.2f");
        box->set_fixed_size(Vector2i(120, 28));
        box->set_tooltip(tip);
        box->TextBox::set_callback([box, set](const std::string &s) {
            char *end = nullptr;
            const float v = std::strtof(s.c_str(), &end);
            if (end == s.c_str())
                return false;
            set(v);
            box->set_value(v);
            return true;
        });
        return box;
    };

    st->size_box = metric("Size", 12.f, 1.f, 1.f, 720.f, "Type size, in points",
                          [st, refresh_preview](float v) {
        st->style.size = std::clamp(v, 1.f, 720.f);
        refresh_preview();
    });
    /* With size_auto, "Auto" or 0 leaves the size unset */
    st->size_box->set_blank_value([] { return 12.f; });
    st->size_box->TextBox::set_callback([st, refresh_preview](const std::string &s) {
        FloatSpin *box = st->size_box;
        const bool word = s.empty() || s == "Auto" || s == "auto";
        float v = 0.f;
        if (!word) {
            char *end = nullptr;
            v = std::strtof(s.c_str(), &end);
            if (end == s.c_str())
                return false;
        }
        if (st->size_auto && (word || v <= 0.f)) {
            st->style.size = 0.f;
            box->TextBox::set_value("Auto");
            refresh_preview();
            return true;
        }
        if (word)
            return false;
        st->style.size = std::clamp(v, 1.f, 720.f);
        box->set_value(st->style.size);
        refresh_preview();
        return true;
    });
    new Label(grid, "Leading", "sans-bold");
    auto *leading = new FloatSpin(grid, 0.f, 1.f, 0.f, 1300.f);
    leading->set_blank_value([st] {
        return st->style.leading > 0.f ? st->style.leading
                                       : st->style.size * pagemade::ParaStyle().autoleading * 0.01f;
    });
    leading->number_format("%.2f");
    st->leading = leading;
    st->leading->set_format("([Aa]uto)|([-+]?[0-9]*\\.?[0-9]+)");
    st->leading->set_fixed_size(Vector2i(120, 28));
    st->leading->set_tooltip("Line height. Auto (or 0) is proportional leading.");
    st->leading->TextBox::set_value("Auto");
    st->leading->TextBox::set_callback([st, refresh_preview](const std::string &s) {
        FloatBox<float> *lead = st->leading;
        float v = 0;
        if (!s.empty() && s != "Auto" && s != "auto") {
            char *end = nullptr;
            v = std::strtof(s.c_str(), &end);
            if (end == s.c_str())
                return false;
        }
        v = std::max(0.f, v);
        st->style.leading = v;
        if (v <= 0.f)
            lead->TextBox::set_value("Auto");
        else
            lead->set_value(v);
        refresh_preview();
        return true;
    });

    Widget *pair = new Widget(form);
    st->pair = pair;
    auto small_metric = [&](const char *label, float value, float step, float lo, float hi,
                            const char *tip,
                            const std::function<void(float)> &set) -> FloatSpin * {
        new Label(pair, label, "sans-bold");
        auto *box = new FloatSpin(pair, value, step, lo, hi);
        box->number_format("%.2f");
        box->set_fixed_size(Vector2i(90, 28));
        box->set_tooltip(tip);
        box->TextBox::set_callback([box, set](const std::string &s) {
            char *end = nullptr;
            const float v = std::strtof(s.c_str(), &end);
            if (end == s.c_str())
                return false;
            set(v);
            box->set_value(v);
            return true;
        });
        return box;
    };
    st->hscale = small_metric("Set width", 100.f, 1.f, 1.f, 1000.f, "Horizontal scale, percent",
                              [st, refresh_preview](float v) {
        st->style.hscale = std::clamp(v, 1.f, 1000.f);
        refresh_preview();
    });
    st->tracking = small_metric("Track", 0.f, 10.f, -500.f, 1000.f, "Tracking, thousandths of an em",
                                [st, refresh_preview](float v) {
        st->style.tracking = std::clamp(v, -500.f, 1000.f);
        refresh_preview();
    });
    st->baseline = small_metric("Baseline", 0.f, 0.5f, -500.f, 500.f,
                                "Baseline shift. Positive raises the type.",
                                [st, refresh_preview](float v) {
        st->style.baseline_shift = std::clamp(v, -500.f, 500.f);
        refresh_preview();
    });

    Widget *checks = new Widget(form);
    st->checks = checks;
    auto check = [&](const char *caption, const std::function<void(bool)> &set) {
        auto *box = new CheckBox(checks, caption, [set, refresh_preview](bool v) {
            set(v);
            refresh_preview();
        });
        return box;
    };
    st->underline = check("Underline", [st](bool v) { st->style.underline = v; });
    st->strike = check("Strikethrough", [st](bool v) { st->style.strike = v; });
    st->kerning = check("Kerning", [st](bool v) { st->style.kerning = v; });
    st->ligatures = check("Ligatures", [st](bool v) { st->style.ligatures = v; });
    st->no_break = check("No break", [st](bool v) { st->style.no_break = v; });
    st->no_break->set_tooltip("Keep the text on one line: no line breaks or hyphens inside it");

    auto refill_holder = std::make_shared<std::function<void()>>();
    std::weak_ptr<std::function<void()>> refill_weak = refill_holder;
    *refill_holder = [st, refill_weak, apply_match, describe_now, rebuild_weights, rebuild_slants,
                      refresh_preview, slant_prefer] {
        FontMenuView view;
        view.model = st->fonts_menu;
        view.installed = st->fonts->families();
        if (view.installed.empty())
            view.installed.push_back(st->style.family.empty() ? "Serif" : st->style.family);
        view.document = st->document;
        view.query = st->query;
        view.current = st->family_unset ? std::string() : st->style.family;
        view.mixed = st->family_unset;
        refill_font_menu(
            st->family, view,
            [st, apply_match, describe_now, rebuild_weights, rebuild_slants, refresh_preview,
             slant_prefer](const std::string &fam) {
                if (st->updating || fam.empty())
                    return;
                st->family_unset = false;
                int weight = 400;
                bool italic = false;
                std::string width;
                describe_now(weight, italic, width);
                const std::string prefer = slant_prefer();
                st->style.family = fam;
                st->fonts_menu->note_use(fam);
                apply_match(weight, italic, width, prefer);
                rebuild_weights();
                rebuild_slants();
                refresh_preview();
            },
            [st, refill_weak](const std::string &fam) {
                st->fonts_menu->toggle_star(fam);
                if (st->family && st->family->popup() && st->family->popup()->visible())
                    if (auto again = refill_weak.lock())
                        (*again)();
            });
    };
    st->family->set_open_callback([st, refill_holder] {
        st->query.clear();
        (*refill_holder)();
    });
    st->family->set_close_callback([st] { st->query.clear(); });
    st->family->set_query_callback([st, refill_holder](unsigned codepoint) {
        if (!font_menu_query_edit(st->query, codepoint))
            return false;
        (*refill_holder)();
        return true;
    });
    st->weight->set_selected_callback([st, take_face, apply_match, refresh_preview](int i) {
        if (st->updating || i < 0 || i >= (int) st->rows.size())
            return;
        const WeightRow &row = st->rows[(size_t) i];
        const int si = st->slant->selected_index();
        const bool italic = si >= 0 && si < (int) st->slants.size() && st->slants[(size_t) si] != "Roman";
        const std::string prefer = italic ? st->slants[(size_t) si] : std::string();
        if (!italic && !row.roman.empty())
            take_face(row.roman);
        else
            apply_match(row.weight, italic, row.width, prefer);
        refresh_preview();
    });
    st->slant->set_selected_callback([st, take_face, apply_match, refresh_preview](int i) {
        if (st->updating || i < 0 || i >= (int) st->slants.size())
            return;
        const int wi = st->weight->selected_index();
        if (wi < 0 || wi >= (int) st->rows.size())
            return;
        const WeightRow &row = st->rows[(size_t) wi];
        const bool italic = st->slants[(size_t) i] != "Roman";
        const std::string prefer = italic ? st->slants[(size_t) i] : std::string();
        if (!italic && !row.roman.empty())
            take_face(row.roman);
        else
            apply_match(row.weight, italic, row.width, prefer);
        refresh_preview();
    });
    st->caps->set_selected_callback([st, refresh_preview](int i) {
        if (st->updating)
            return;
        st->style.caps = i == 1 ? Caps::Small : i == 2 ? Caps::All : Caps::Normal;
        refresh_preview();
    });

    m_refresh = [refill_holder, rebuild_weights, rebuild_slants, show_preview] {
        (*refill_holder)();
        rebuild_weights();
        rebuild_slants();
        show_preview();
    };

    st->commit = [st] {
        if (st->loading || !st->enabled || !st->apply || st->style == st->before)
            return;
        /* A spin's steps fold into one undo step */
        const void *merge = nullptr;
        for (FloatSpin *b : {st->size_box, st->leading, st->hscale, st->tracking, st->baseline})
            if (b && b->spinning())
                merge = b;
        /* Copy first: the edit restyles the selection, which reloads this panel. */
        const CharStyle before = st->before, after = st->style;
        st->before = after;
        st->committing = true;
        st->apply(before, after, merge);
        st->committing = false;
        if (st->reset_btn)
            st->reset_btn->set_enabled(st->enabled && !(st->style == st->origin));
    };

    Widget *actions = new Widget(this);
    st->actions = actions;
    actions->set_layout(new BoxLayout(Orientation::Horizontal, Alignment::Middle, 0, 0));
    st->reset_btn = new Button(actions, "Reset");
    st->reset_btn->set_fixed_size(Vector2i(88, 28));
    st->reset_btn->set_tooltip("Put back the type the selection had when you chose it");
    st->reset_btn->set_enabled(false);
    st->reset_btn->set_callback([this] {
        State &s = *m_state;
        s.style = s.origin;
        if (s.commit)
            s.commit();          // the selection reloads the panel
    });

    fit_width();
}

TypeSpecsPanel::~TypeSpecsPanel() = default;

void TypeSpecsPanel::set_apply_enabled(bool enabled) {
    if (!m_state || m_state->enabled == enabled)
        return;
    m_state->enabled = enabled;
    set_fields_enabled(m_state->form, enabled);
    for (Dropdown *d : {m_state->family, m_state->weight, m_state->slant, m_state->caps})
        d->set_enabled(enabled);
    m_state->reset_btn->set_enabled(enabled && !(m_state->style == m_state->origin));
}

/* The widths the fields are designed for. Below kTypeWide the fields keep
 * two columns but stack the pairs; below kTypeNarrow every field sits under
 * its label. Inner widths, without the margins and the scroll bar. */
static const int kTypeWide = 460, kTypeNarrow = 260, kTypeScrollBar = 12;

void TypeSpecsPanel::set_size_auto(bool on) {
    State &st = *m_state;
    st.size_auto = on;
    if (!st.size_box)
        return;
    st.size_box->set_format(on ? "([Aa]uto)|([-+]?[0-9]*\\.?[0-9]+)" : "[-+]?[0-9]*\\.?[0-9]+([e_e][-+]?[0-9]+)?");
    st.size_box->set_tooltip(on ? "Type size, in points. Auto (or 0): not set, the text keeps its own size."
                                : "Type size, in points");
}

void TypeSpecsPanel::fit_width() {
    State &st = *m_state;
    const int inner = width() > 0 ? width() - 2 * kTypeMargin - kTypeScrollBar : kTypeWide;
    if (inner == st.arranged_for)
        return;
    st.arranged_for = inner;
    const bool wide = inner >= kTypeWide, narrow = inner < kTypeNarrow;
    const int full = std::max(60, inner);

    st.hint->set_fixed_size(Vector2i(full, 0));
    /* Narrower, the sample wraps onto more lines: a taller box keeps it big. */
    st.preview->set_fixed_size(Vector2i(full, wide ? 86 : narrow ? 132 : 104));
    st.face_name->set_fixed_size(Vector2i(full, 0));

    /* Label | field in two columns, or each field under its label. */
    auto columns = [](Widget *w, int pairs, bool stacked) {
        if (stacked) {
            auto *g = new GridLayout(Orientation::Horizontal, 1, Alignment::Fill, 0, 4);
            w->set_layout(g);
            return;
        }
        auto *g = new GridLayout(Orientation::Horizontal, pairs * 2, Alignment::Middle, 0, 8);
        std::vector<Alignment> align;
        for (int i = 0; i < pairs; ++i) {
            align.push_back(Alignment::Maximum);
            align.push_back(Alignment::Fill);
        }
        g->set_col_alignment(align);
        w->set_layout(g);
    };
    columns(st.grid, 1, narrow);
    columns(st.pair, wide ? 2 : 1, narrow);
    /* Weight and Style share a row unless every field is stacked. */
    st.ws->set_layout(narrow ? new BoxLayout(Orientation::Vertical, Alignment::Fill, 0, 4)
                             : new BoxLayout(Orientation::Horizontal, Alignment::Middle, 0, 8));
    st.checks->set_layout(wide ? new BoxLayout(Orientation::Horizontal, Alignment::Middle, 0, 16)
                               : new BoxLayout(Orientation::Vertical, Alignment::Minimum, 0, 6));

    /* Wide, the fields keep their designed sizes. Otherwise they fill what
     * the label column leaves (a guess at the widest label, "Set width"). */
    const int field = narrow ? full : std::max(60, inner - 80);
    auto sized = [&](Widget *w, int design_w, int min_w, int max_w) {
        if (wide) {
            w->set_min_size(Vector2i(design_w ? design_w : min_w, 28));
            w->set_max_size(Vector2i(max_w, 36));
        } else {
            w->set_fixed_size(Vector2i(field, 28));   // the same member as min_size
            w->set_max_size(Vector2i(field, 36));
        }
    };
    sized(st.family, 0, 220, 320);
    sized(st.weight, 0, 140, 240);
    sized(st.slant, 0, 100, 150);
    if (!wide && !narrow) {
        /* Side by side, around the "Style" label */
        const int half = std::max(50, (field - 52) / 2);
        st.weight->set_fixed_size(Vector2i(half, 28));
        st.weight->set_max_size(Vector2i(half, 36));
        st.slant->set_fixed_size(Vector2i(half, 28));
        st.slant->set_max_size(Vector2i(half, 36));
    }
    sized(st.caps, 160, 160, 160);
    sized(st.size_box, 120, 120, 120);
    sized(st.leading, 120, 120, 120);
    for (Widget *w : {(Widget *) st.hscale, (Widget *) st.tracking, (Widget *) st.baseline})
        sized(w, 90, 90, 90);
}

void TypeSpecsPanel::perform_layout(NVGcontext *ctx) {
    fit_width();
    if (width() > 0 && height() > 0 && m_state->scroll) {
        /* The frame already took the title and the tab strip. The fields
         * take what the margins and the Apply row leave. */
        const int actions = m_state->actions->preferred_size(ctx).y();
        const int h = height() - 2 * kTypeMargin - kTypeSpacing - actions;
        m_state->scroll->set_fixed_size(Vector2i(std::max(40, width() - 2 * kTypeMargin),
                                                 std::max(40, h)));
    }
    Widget::perform_layout(ctx);
}

int TypeSpecsPanel::preferred_content_height(NVGcontext *ctx, int) {
    if (!m_state)
        return -1;
    fit_width();
    return 2 * kTypeMargin + kTypeSpacing
        + m_state->actions->preferred_size(ctx).y()
        + m_state->form->preferred_size(ctx).y();
}

void TypeSpecsPanel::relayout() {
    ToolTabsWindow *frame = ToolTabsWindow::host_of(this);
    if (frame && frame->panel_count() == 1 && frame->docked() == DockableWindow::Dock::None
        && !frame->split()) {
        frame->fit_floating();
        return;
    }
    if (Screen *s = screen())
        if (NVGcontext *ctx = s->nvg_context()) {
            perform_layout(ctx);
            s->redraw();
        }
}

void TypeSpecsPanel::load(const CharStyle &style, bool mixed,
                          const std::vector<std::string> &document_fonts) {
    if (!m_state)
        return;
    State &st = *m_state;
    auto popup_open = [](Dropdown *d) {
        return d && d->popup() && d->popup()->visible();
    };
    if (popup_open(st.family) || popup_open(st.weight) || popup_open(st.slant) ||
        popup_open(st.caps))
        return;

    st.updating = true;
    st.loading = true;
    st.before = style;
    st.style = style;
    if (!st.committing)
        st.origin = style;
    st.family_unset = mixed;
    st.document = document_fonts;
    st.query.clear();
    if (st.hint)
        st.hint->set_visible(mixed);
    if (st.size_box) {
        if (st.size_auto && style.size <= 0.f)
            st.size_box->TextBox::set_value("Auto");
        else
            st.size_box->set_value(style.size);
    }
    if (st.leading) {
        if (style.leading <= 0.f)
            st.leading->TextBox::set_value("Auto");
        else
            st.leading->set_value(style.leading);
    }
    if (st.hscale)
        st.hscale->set_value(style.hscale);
    if (st.tracking)
        st.tracking->set_value(style.tracking);
    if (st.baseline)
        st.baseline->set_value(style.baseline_shift);
    if (st.underline)
        st.underline->set_checked(style.underline);
    if (st.strike)
        st.strike->set_checked(style.strike);
    if (st.kerning)
        st.kerning->set_checked(style.kerning);
    if (st.ligatures)
        st.ligatures->set_checked(style.ligatures);
    if (st.no_break)
        st.no_break->set_checked(style.no_break);
    if (st.caps)
        st.caps->set_selected_index(style.caps == Caps::Small ? 1 :
                                    style.caps == Caps::All ? 2 : 0);
    st.updating = false;
    if (m_refresh)
        m_refresh();
    st.loading = false;
    if (st.reset_btn)
        st.reset_btn->set_enabled(st.enabled && !(st.style == st.origin));
    relayout();
}

/* ---- Master pages and sections -------------------------------------------- */

void ask_master_options(Screen *screen, bool creating, const pagemade::MasterPage &initial,
                        bool spread, bool facing,
                        const std::vector<std::pair<pagemade::MasterId, std::string>> &parents,
                        std::function<void(const pagemade::MasterPage &, bool)> done) {
    struct State {
        pagemade::MasterPage m;
        bool spread = false;
        std::vector<Widget *> margin_rows;
    };
    auto st = std::make_shared<State>();
    st->m = initial;
    st->m.pages.clear();
    st->spread = spread && facing;

    auto *d = new ModalDialog(screen, creating ? "New Master" : "Master Options");
    Widget *form = d->body();
    form->set_fixed_size(Vector2i(470, 0));

    Widget *r1 = form_row(form);
    form_label(r1, "Prefix", 88);
    TextBox *prefix = new TextBox(r1, st->m.prefix);
    prefix->set_editable(true);
    prefix->set_alignment(TextBox::Alignment::Left);
    prefix->set_fixed_size(Vector2i(60, 28));
    prefix->set_callback([st](const std::string &v) {
        std::string t = v;
        t.erase(std::remove_if(t.begin(), t.end(), [](char c) { return std::isspace((unsigned char) c); }),
                t.end());
        if (t.size() > 4)
            t.resize(4);
        st->m.prefix = t;
        return true;
    });
    form_label(r1, "Name", 52);
    TextBox *name = new TextBox(r1, st->m.name);
    name->set_editable(true);
    name->set_alignment(TextBox::Alignment::Left);
    name->set_fixed_size(Vector2i(200, 28));
    name->set_callback([st](const std::string &v) {
        st->m.name = v;
        return true;
    });

    Widget *r2 = form_row(form);
    form_label(r2, "Based on", 88);
    std::vector<std::string> names{"[None]"};
    int at = 0;
    for (size_t i = 0; i < parents.size(); ++i) {
        names.push_back(parents[i].second);
        if (parents[i].first == st->m.based_on)
            at = (int) i + 1;
    }
    auto *based = new Dropdown(r2, names, {}, Dropdown::ComboBox, names[(size_t) at]);
    based->set_fixed_size(Vector2i(270, 28));
    based->set_selected_index(at);
    based->set_tooltip("Show another master's items too: change that master and this one follows");
    based->set_selected_callback([st, parents](int i) {
        st->m.based_on = i > 0 && (size_t) i <= parents.size() ? parents[(size_t) i - 1].first : 0;
    });

    if (creating && facing) {
        Widget *r3 = form_row(form);
        form_label(r3, "Pages", 88);
        Button *one = new Button(r3, "Single Page");
        Button *two = new Button(r3, "Spread");
        for (Button *b : {one, two}) {
            b->set_flags(Button::RadioButton | Button::ToggleButton);
            b->set_fixed_size(Vector2i(120, 28));
        }
        one->set_pushed(!st->spread);
        two->set_pushed(st->spread);
        one->set_callback([st] { st->spread = false; });
        two->set_callback([st] { st->spread = true; });
    }

    CheckBox *own = new CheckBox(form, "Its own margins and columns");
    own->set_checked(st->m.own_margins);
    Widget *tb = form_row(form);
    form_label(tb, "Top", 88);
    inch_box(tb, st->m.margin_top / kPt, 0.05f, 0.f, 20.f,
             [st](float v) { st->m.margin_top = std::max(0.f, v * kPt); });
    form_label(tb, "Bottom", 64);
    inch_box(tb, st->m.margin_bottom / kPt, 0.05f, 0.f, 20.f,
             [st](float v) { st->m.margin_bottom = std::max(0.f, v * kPt); });
    Widget *lr = form_row(form);
    form_label(lr, facing ? "Inside" : "Left", 88);
    inch_box(lr, st->m.margin_inside / kPt, 0.05f, 0.f, 20.f,
             [st](float v) { st->m.margin_inside = std::max(0.f, v * kPt); });
    form_label(lr, facing ? "Outside" : "Right", 64);
    inch_box(lr, st->m.margin_outside / kPt, 0.05f, 0.f, 20.f,
             [st](float v) { st->m.margin_outside = std::max(0.f, v * kPt); });
    Widget *col = form_row(form);
    form_label(col, "Columns", 88);
    IntSpin *cols = new IntSpin(col, st->m.columns, 1, 1, 20);
    cols->set_fixed_size(Vector2i(72, 28));
    cols->set_callback([st](int n) { st->m.columns = std::max(1, n); });
    form_label(col, "Gutter", 64);
    inch_box(col, st->m.gutter / kPt, 0.01f, 0.f, 5.f,
             [st](float v) { st->m.gutter = std::max(0.f, v * kPt); });
    st->margin_rows = {tb, lr, col};
    auto enable = [st](bool on) {
        for (Widget *row : st->margin_rows)
            for (Widget *c : row->children())
                c->set_enabled(on);
    };
    enable(st->m.own_margins);
    own->set_callback([st, enable](bool on) {
        st->m.own_margins = on;
        enable(on);
    });
    Label *hint = new Label(form,
                            "Pages that use this master take its margins and column guides; "
                            "without its own, they use Document Setup's.",
                            "sans", 14);
    hint->set_fixed_size(Vector2i(440, 0));
    hint->set_color(kHintText);

    d->add_button("Cancel", {}, ModalDialog::Role::Cancel);
    d->add_button(creating ? "Create" : "OK", [st, done] {
        if (st->m.name.empty())
            st->m.name = "Master";
        if (done)
            done(st->m, st->spread);
    }, ModalDialog::Role::Default);
    d->open();
    name->request_focus();
}

void ask_section_options(Screen *screen, const std::string &label, bool start,
                         const pagemade::Section &initial,
                         std::function<void(bool, const pagemade::Section &)> done) {
    struct State {
        bool start = false;
        pagemade::Section s;
        std::vector<Widget *> rows;
    };
    auto st = std::make_shared<State>();
    st->start = start;
    st->s = initial;

    auto *d = new ModalDialog(screen, "Numbering & Section Options");
    Widget *form = d->body();
    form->set_fixed_size(Vector2i(440, 0));
    CheckBox *begin = new CheckBox(form, "Start a section at page " + label);
    begin->set_checked(st->start);

    Widget *r1 = form_row(form);
    form_label(r1, "Style", 96);
    const std::vector<std::string> styles{"1, 2, 3, 4", "i, ii, iii, iv", "I, II, III, IV",
                                          "a, b, c, d", "A, B, C, D"};
    auto *style = new Dropdown(r1, styles, {}, Dropdown::ComboBox, styles[(size_t) st->s.style]);
    style->set_fixed_size(Vector2i(200, 28));
    style->set_selected_index((int) st->s.style);
    style->set_selected_callback([st](int i) {
        st->s.style = (pagemade::PageNumbering) std::clamp(i, 0, 4);
    });

    Widget *r2 = form_row(form);
    form_label(r2, "Start at", 96);
    IntSpin *first = new IntSpin(r2, st->s.start, 1, 1, 9999);
    first->set_fixed_size(Vector2i(90, 28));
    first->set_callback([st](int n) { st->s.start = std::max(1, n); });

    Widget *r3 = form_row(form);
    form_label(r3, "Prefix", 96);
    TextBox *prefix = new TextBox(r3, st->s.prefix);
    prefix->set_editable(true);
    prefix->set_alignment(TextBox::Alignment::Left);
    prefix->set_fixed_size(Vector2i(90, 28));
    prefix->set_callback([st](const std::string &v) {
        st->s.prefix = v.size() > 8 ? v.substr(0, 8) : v;
        return true;
    });

    Widget *r4 = form_row(form);
    form_label(r4, "Section name", 96);
    TextBox *name = new TextBox(r4, st->s.name);
    name->set_editable(true);
    name->set_alignment(TextBox::Alignment::Left);
    name->set_fixed_size(Vector2i(300, 28));
    name->set_callback([st](const std::string &v) {
        st->s.name = v;
        return true;
    });
    st->rows = {r1, r2, r3, r4};
    auto enable = [st](bool on) {
        for (Widget *row : st->rows)
            for (Widget *c : row->children())
                c->set_enabled(on);
    };
    enable(st->start);
    begin->set_callback([st, enable](bool on) {
        st->start = on;
        enable(on);
    });
    Label *hint = new Label(form,
                            "The Page Number marker shows the prefix and the number in this "
                            "style (“A-iv”); the Section Name marker shows the name. "
                            "The section runs to the next one.",
                            "sans", 14);
    hint->set_fixed_size(Vector2i(420, 0));
    hint->set_color(kHintText);

    d->add_button("Cancel", {}, ModalDialog::Role::Cancel);
    d->add_button("OK", [st, done] {
        if (done)
            done(st->start, st->s);
    }, ModalDialog::Role::Default);
    d->open();
}
