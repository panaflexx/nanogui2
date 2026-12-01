/*
 * pagemade/dialogs.h — modal dialogs: the save-changes prompt, Save
 * Publication (with the option to embed assets), replace confirmation and
 * alerts.
 *
 * A dialog dims the window behind it and is modal: clicks outside it are
 * ignored and it holds the keyboard. Return presses the default button and
 * Escape cancels; the save prompt also takes Cmd/Ctrl+D for Don't Save, as
 * on the Mac. Answers come back through callbacks that run after the dialog
 * has closed, so a callback may open the next dialog.
 *
 * New Document is the page setup for File > New Document: size, orientation,
 * facing pages, page count, margins and columns.
 */
#pragma once

#include <nanogui/window.h>

#include "tool_tabs.h"
#include "page.h"
#include "setup_adjust.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace nanogui {
class Button;
class Screen;
class TextBox;
}

class ModalDialog : public nanogui::Window {
public:
    /* Default answers Return, Cancel answers Escape; DefaultCancel answers
     * both (the safe choice in Replace? and alerts). */
    enum class Role { Normal, Default, Cancel, DefaultCancel };

    ModalDialog(nanogui::Screen *screen, const std::string &title);
    ~ModalDialog() override;

    /* Where the dialog's content goes, above the buttons. */
    nanogui::Widget *body() { return m_body; }
    /* Buttons line up on the right in the order added. The action runs
     * after the dialog closes; with `closes` false the dialog stays up and
     * the action runs at once (a Cancel that has to wait for work to stop). */
    nanogui::Button *add_button(const std::string &caption, std::function<void()> action,
                                Role role = Role::Normal, bool closes = true);
    /* Cmd/Ctrl + key presses `button`. */
    void add_shortcut(int key, nanogui::Button *button);
    /* Lay out, center over the window, take the keyboard. */
    void open();
    /* Close without pressing a button: the work it waited on is done. */
    void close();

    /* True while any dialog is up: the app ignores its own shortcuts. */
    static bool any_open();

    void draw(NVGcontext *ctx) override;
    bool keyboard_event(int key, int scancode, int action, int modifiers) override;

private:
    struct Action { nanogui::Button *button; std::function<void()> fn; bool closes; };
    void press(nanogui::Button *button);
    void commit_text_boxes(nanogui::Widget *w);

    nanogui::Widget *m_body = nullptr;
    nanogui::Widget *m_buttons = nullptr;
    std::vector<Action> m_actions;
    std::vector<std::pair<int, nanogui::Button *>> m_shortcuts;
    nanogui::Button *m_default = nullptr;
    nanogui::Button *m_cancel = nullptr;
    bool m_closing = false;
};

enum class SaveChoice { Save, DontSave, Cancel };

/* "Save changes to “name” before closing it?" — Save, Don't Save, Cancel. */
void ask_save_changes(nanogui::Screen *screen, const std::string &doc_name,
                      std::function<void(SaveChoice)> done);

/* PageMaker's Save Publication dialog: the file name, the folder (Browse…
 * opens the system file chooser) and "Embed assets (images, SVGs, fonts)".
 * Asks before replacing a file other than `current_path`. `done` gets the
 * full path (with the .pagemade extension) and the embed choice; it isn't
 * called if the user cancels. */
void ask_save_as(nanogui::Screen *screen, const std::string &current_path, bool embed_assets,
                 std::function<void(const std::string &path, bool embed_assets)> done);

/* "“name” already exists. Do you want to replace it?" */
void ask_replace(nanogui::Screen *screen, const std::string &path, std::function<void(bool)> done);

void show_alert(nanogui::Screen *screen, const std::string &title, const std::string &message);
/* A warning with `action` (which runs `done`) and Cancel, the default */
void ask_confirm(nanogui::Screen *screen, const std::string &title, const std::string &message,
                 const std::string &action, std::function<void()> done);

/* A one-field prompt ("New Style", "Name:"). `done` gets the trimmed text;
 * it isn't called on Cancel or when the text is empty. */
void ask_text(nanogui::Screen *screen, const std::string &title, const std::string &label,
              const std::string &initial, const std::string &hint,
              std::function<void(const std::string &)> done);

/* Placing a file with pages (a PDF): which page. `done` gets it, from 0;
 * Cancel runs nothing. */
void ask_place_page(nanogui::Screen *screen, const std::string &name, int count,
                    std::function<void(int)> done);

/* File > New Document. `done` runs after OK, with the page setup and how
 * many blank pages to create. Cancel runs nothing. */
struct NewDocument {
    pagemade::PageSetup setup;
    int pages = 1;
};
void ask_new_document(nanogui::Screen *screen, std::function<void(const NewDocument &)> done);

/* File > Document Setup: the same page, margin, column and bleed fields for
 * the open publication, and what happens to the items already placed
 * (adjust them to the new margins and columns, scale them, or leave them).
 * `done` runs on OK with the new setup. */
void ask_document_setup(nanogui::Screen *screen, const pagemade::PageSetup &current,
                        size_t page_count,
                        std::function<void(const pagemade::PageSetup &, pagemade::SetupAdjust,
                                           const pagemade::SetupAdjustOptions &)> done);

/* Master Options (and New Master, `creating`): name, prefix, based on (one
 * of `parents`: id and label; 0 is none), single page or spread (only when
 * creating, with facing pages), and margins and columns of its own (else
 * Document Setup's). `done` gets the form back as a MasterPage (no pages)
 * and the spread choice. */
void ask_master_options(nanogui::Screen *screen, bool creating, const pagemade::MasterPage &initial,
                        bool spread, bool facing,
                        const std::vector<std::pair<pagemade::MasterId, std::string>> &parents,
                        std::function<void(const pagemade::MasterPage &, bool spread)> done);

/* Layout > Numbering & Section Options for page `label`: start a section
 * there, its numbering style, first number, prefix and name. */
void ask_section_options(nanogui::Screen *screen, const std::string &label, bool start,
                         const pagemade::Section &initial,
                         std::function<void(bool start, const pagemade::Section &)> done);

namespace pagemade {
class FontLibrary;
class FontMenuModel;
struct CharStyle;
}

/* Floating Type panel: the same character fields as PageMaker's Type
 * Specifications, with a preview. It is not modal — the page stays live,
 * and the panel can be dragged by its title bar or docked beside the pages.
 * It resizes down to 150 px wide: narrower, the fields stack under their
 * labels, and a docked panel scrolls. Floating, its height fits the fields.
 * Each edit goes onto the selection at once: `apply` receives the style
 * before the edit and after it, and `merge` (the field being spun, else
 * null) folds a spin's steps into one undo step. Reset puts back the style
 * the selection had when it was chosen. */
class TypeSpecsPanel : public ToolPanel {
public:
    bool story_safe() const override { return true; }   // edits the text
    TypeSpecsPanel(nanogui::Widget *parent, pagemade::FontLibrary &fonts,
                   pagemade::FontMenuModel &fonts_menu,
                   std::function<void(const pagemade::CharStyle &before,
                                      const pagemade::CharStyle &after,
                                      const void *merge)> apply);
    ~TypeSpecsPanel() override;

    std::string title() const override { return "Type"; }
    nanogui::Vector2i floor_size() const override { return nanogui::Vector2i(150, 160); }
    /* A Type-only window is disposed on close. Shared with a panel that
     * persists, the window hides and this panel stays. */
    bool persist_on_close() const override { return false; }

    /* Show `style`. A mixed selection leaves the font caption blank until
       the user picks one, and says that an edit changes only that field. */
    void load(const pagemade::CharStyle &style, bool mixed,
              const std::vector<std::string> &document_fonts);
    /* False while there is no text to restyle: the fields are disabled. */
    void set_apply_enabled(bool enabled);
    /* The size may be Auto (0, unset): for a character style that leaves
     * the text's size alone. Off by default. */
    void set_size_auto(bool on);

    void perform_layout(NVGcontext *ctx) override;
    int preferred_content_height(NVGcontext *ctx, int width) override;

    /* Alone and floating, the frame grows to the fields. Otherwise the
     * page lays out in the size the frame gave it. */
    void relayout();

private:
    struct State;
    std::shared_ptr<State> m_state;
    std::function<void()> m_refresh;
    /* Arrange the fields for a width (wide, two columns, or stacked). */
    void fit_width();
};

/* Element > Text Frame Options, as a tool panel beside the Type panel: the
 * selected text blocks' insets and vertical alignment. Not modal; each edit
 * goes onto the selection at once (`apply` as in TypeSpecsPanel: before,
 * after, and the spun field to merge undo steps on). Default sets no
 * insets and top alignment. */
class TextFramePanel : public ToolPanel {
public:
    TextFramePanel(nanogui::Widget *parent,
                   std::function<void(const pagemade::TextFrame &before,
                                      const pagemade::TextFrame &after,
                                      const void *merge)> apply);
    ~TextFramePanel() override;

    std::string title() const override { return "Text Frame"; }
    nanogui::Vector2i floor_size() const override { return nanogui::Vector2i(200, 250); }
    bool persist_on_close() const override { return false; }
    int preferred_content_height(NVGcontext *ctx, int width) override;

    /* The first selected block's options; null when no text block is
     * selected (the fields are disabled). */
    void load(const pagemade::TextFrame *frame);

private:
    struct State;
    std::shared_ptr<State> m_state;
};
