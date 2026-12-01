/*
 * pagemade/composerview.h — ComposerView: pages on a pasteboard, items
 * drawn in stacking order, each story composed into its text blocks.
 * The pasteboard shows one page, a side-by-side spread, or every page
 * stacked. A click on a visible page turns to it.
 *
 * The view's logical units are points. Host it in a ZoomScrollPanel: the
 * panel's scale is the zoom, and the composer never sees it. Text is
 * composed once per change, not per zoom, and drawn as glyph outlines.
 * Page content goes through the draw list (drawlist.h), the same one PDF
 * and SVG output will use; text overlays and handles are drawn on top.
 * Every item is hit-tested and resized in its own space under its
 * transform, so rotated items behave like upright ones.
 *
 * Pointer tool: click an item to select it (Shift adds or removes), drag
 * on empty space for a marquee (selects what it encloses), drag selected
 * items to move them, drag a corner handle to resize (a line's handles are
 * its ends), or drag a text block's bottom windowshade to change its
 * depth. A move whose center lands on another page that is on screen
 * gives the item to that page. Delete removes the selection. Arrange:
 * Cmd/Ctrl+F brings the selection to the front, Cmd/Ctrl+B sends it to
 * the back, Cmd/Ctrl+] brings it forward one step and Cmd/Ctrl+[ sends it
 * backward one
 * (Shift with the brackets jumps to the front or the back). With snapping
 * on, moved edges and
 * dragged handles snap to the page edges, margins and column guides.
 *
 * Rotate tool: drag to turn the selection about its center; Shift snaps
 * the angle to 15 degree steps.
 *
 * Line, rectangle, ellipse and polygon tools: drag to draw (Shift draws a
 * square, circle or 45 degree line). New shapes take the default fill and
 * stroke, which the control palette sets while nothing is selected.
 *
 * Crop tool: drag a corner to trim the frame (the picture stays where it
 * is on the page) or drag inside a picture to slide it. Shift locks that
 * slide to the larger axis. The pointer tool scales the picture with the
 * frame. Place drops a picture at the margin, at its print size.
 *
 * Threading (PageMaker's manual text flow): click the red overset arrow
 * and the story is picked up — a new text block, sized to hold what
 * didn't fit, follows the pointer with its text already flowed in. Click
 * to drop it (Escape cancels and puts the text back). Click a threaded
 * block's top windowshade tab (the one with the plus) to merge its text
 * back into the parent block; the block goes away.
 *
 * Text tool (composer/edit.h does the model work): click inside a text
 * block to place the caret, or drag on empty space to draw a new block.
 * Drag to select, double-click for a word, triple-click for a paragraph.
 * Typing replaces the selection, Return splits the paragraph (Shift+Return
 * is a line break in the same paragraph), Cmd/Ctrl + A/C/X/V select all/
 * copy/cut/paste, B/I restyle the selection, Alt+arrows move by words.
 * Escape collapses the selection, then returns to the pointer tool.
 */
#pragma once

#include <nanogui/widget.h>

#include "composer/edit.h"
#include "drawlist.h"
#include "setup_adjust.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

namespace pagemade { class BackgroundWorker; struct LayoutTemplate; }

/* Drag and drop: a master page from the Masters panel. The bytes are its id
 * in decimal ("0" for [None]). Dropped on a page it goes on that page; with
 * Shift, on the page's spread. */
constexpr const char *kMasterPageDragType = "application/x-pagemade-master";

class ComposerView : public nanogui::Widget {
public:
    ComposerView(nanogui::Widget *parent, const pagemade::FontLibrary *fonts,
                 const pagemade::Hyphenator *hyphenator = nullptr);
    ~ComposerView() override;

    void set_document(pagemade::PageDoc doc);
    /* Drop every composition (they hold raw Font pointers). Call before
     * FontLibrary::clear_document_fonts(), which may free those fonts. */
    void invalidate_compositions() { m_comp.clear(); }
    /* Edit freely, then call recompose(). */
    pagemade::PageDoc &document() { return m_doc; }
    void recompose();
    /* One per story, in PageDoc::stories order. */
    const std::vector<pagemade::Composition> &compositions() const { return m_comp; }

    void set_show_baselines(bool on)   { m_show_baselines = on; }
    void set_show_loose_tight(bool on) { m_show_loose_tight = on; }
    bool show_loose_tight() const { return m_show_loose_tight; }
    /* Strict: a line is loose or tight by its word spacing alone, before
     * letter spacing takes up the difference. */
    void set_strict_loose_tight(bool on) { m_strict_loose_tight = on; }
    bool strict_loose_tight() const { return m_strict_loose_tight; }
    void set_show_guides(bool on);
    bool show_guides() const           { return m_show_guides; }
    /* Preview: the pages as they will print, nothing else. Guides, frame
     * outlines, handles, tabs and other screen marks are hidden, items off
     * the page are masked by the pasteboard, and the view takes no edits:
     * a drag pans, Escape leaves. Entering it puts down the selection and
     * any text being edited. */
    void set_preview(bool on);
    bool preview() const               { return m_preview; }
    /* Print View: each page (or facing spread) on a sheet with printer's
     * marks: crop marks, registration targets, a fold mark at the spine, a
     * color bar and a slug with the file, page and date. The pages spread
     * apart to make room. With Preview, the bleed shows and the rest of
     * the pasteboard is masked. */
    void set_print_view(bool on);
    bool print_view() const            { return m_print_view; }
    /* The file name the slug prints. */
    void set_print_label(const std::string &name) { m_print_label = name; }
    /* Preview or Print View turned on or off here (Escape leaves Preview). */
    std::function<void()> on_view_mode_change;
    /* Locked ruler guides stay put: the pointer tool no longer picks them
     * up. New ones still come off the rulers, and the Clear commands work. */
    void set_lock_guides(bool on)      { m_lock_guides = on; }
    bool lock_guides() const           { return m_lock_guides; }
    void set_snap(bool on)             { m_snap = on; }
    bool snap() const                  { return m_snap; }

    /* ---- Ruler guides ----------------------------------------------- *
     * Dragged off a ruler onto the pages: the guide lands on the page
     * under the pointer, or on every page with Shift (purple; a page's
     * own guides are blue). The pointer tool drags a guide to move it, and
     * back off the pages (onto a ruler) to remove it. Each is one undo
     * step. Points are on screen, as the rulers see them. */
    void begin_guide_drag(bool vertical);
    void guide_drag_to(const nanogui::Vector2i &screen_p, bool all_pages);
    void end_guide_drag(const nanogui::Vector2i &screen_p, bool all_pages);
    bool guide_dragging() const { return m_guide_drag.active; }
    /* Remove the current page's guides, or the every-page guides. */
    void clear_guides(bool all_pages);
    /* The current page's top-left on screen and pixels per point, for the
     * rulers. False before the view has a size. */
    bool ruler_mapping(nanogui::Vector2f &origin, float &scale) const;

    /* The toolbox. */
    /* Pen draws a path point by point (click a corner, drag a curve) and
     * edits a selected path's points. */
    enum class Tool { Pointer, Crop, Rotate, Text, Line, Rect, Ellipse, Polygon, Pen };
    void set_tool(Tool t);
    Tool tool() const { return m_tool; }
    bool editing() const { return edit_story() != nullptr; }
    /* Insert text at the caret as its own undo step (the Insert Character
     * menu). False when no text is being edited. */
    bool insert_at_caret(const std::string &utf8);
    /* Typographer's quotes as you type (on by default). */
    bool smart_quotes() const { return m_smart_quotes; }
    void set_smart_quotes(bool on) { m_smart_quotes = on; }

    /* Element > Caption Placed Pictures: a placed picture (dropped, or
     * File > Place) gets a text block below it in the Caption style,
     * holding the file name. Part of the placement's undo step. */
    bool caption_pictures() const { return m_caption_pictures; }
    void set_caption_pictures(bool on) { m_caption_pictures = on; }

    /* Element > Fit Placed Pictures to Columns: a placed picture takes the
     * width of the column it was dropped in (the first column for File >
     * Place), keeping its proportions; its caption takes the same width. */
    bool fit_to_columns() const { return m_fit_columns; }
    void set_fit_to_columns(bool on) { m_fit_columns = on; }

    /* Picture bytes live outside the document (undo snapshots stay small).
     * The view does not own the store. */
    void set_image_store(pagemade::ImageStore *images);
    /* SVG bytes live outside the document, the same way picture bytes do. */
    void set_vector_store(pagemade::VectorStore *vectors);
    /* Place a picture or an SVG. The synchronous form reads on the caller
     * (the command line). The other reads on a background thread: a picture
     * keeps the picture path, and an SVG is placed when the read finishes.
     * `done` gets the error (empty when it was placed) and the status note. */
    bool place_file(const std::string &path, std::string *error);
    void place_file(const std::string &path, size_t page, const pagemade::Point *at,
                    std::function<void(const std::string &error, const std::string &note)> done);
    /* Place a file: one undo step, selected, then back to the pointer.
     * The id is taken before the file is read, and a failure does not
     * reuse it. False leaves the document unchanged. This form reads on
     * the caller (the command line). The other reads on a background
     * thread and runs `done` on the UI thread; an empty error placed it.
     * A null point is the margin of `page`. */
    bool place_image_file(const std::string &path, std::string *error);
    /* The frame goes down at once, as a stand-in sized from `px_hint` (the
     * picture's pixel size, when the caller knows it); the file's header
     * is read on a background thread, then the frame takes the picture's
     * print size (unless it was resized meanwhile) and the picture loads
     * like any linked one. `done` reports a file that can't be read. */
    void place_image_file(const std::string &path, size_t page, const pagemade::Point *at,
                          std::function<void(const std::string &error)> done,
                          nanogui::Vector2i px_hint = nanogui::Vector2i(0, 0));
    /* One undo step that adds a picture the store already holds, without
     * placing it. */
    void add_asset(pagemade::ImageAsset asset);
    /* Read `path` off the UI thread and add_asset it. */
    void import_asset(const std::string &path, std::function<void(const std::string &error)> done);
    /* Another frame of a picture the publication already has, at the margin
     * or with its top-left at `at` on the current page. */
    void place_image(uint32_t asset);
    void place_image(uint32_t asset, const pagemade::Point &at);
    /* The same at a point: its top-left corner at `at` on `page`. */
    void place_image_at(uint32_t asset, size_t page, const pagemade::Point &at);
    /* Take out every picture that is not placed. One undo step, and a
     * no-op when every picture is placed. */
    void remove_unused_images();

    /* Empty picture frames, for templates: a picture frame with no picture
     * (asset 0). It prints nothing but its border; the screen shows a gray
     * cross. place_empty_frame puts one down the way a picture is placed:
     * at the margin of the current page, a column wide with Fit Placed
     * Pictures to Columns (else 3 in), 4:3, with a "Caption" caption when
     * Caption Placed Pictures is on. One undo step, then selected. */
    void place_empty_frame();
    /* Replace a frame's picture (or fill an empty frame). The frame keeps
     * its place, size, border, opacity and caption; the picture fills it,
     * centered and cropped to it. A caption still showing the old name (or
     * "Caption") takes the new one. One undo step. */
    bool replace_picture(pagemade::ItemId frame, uint32_t asset);
    /* The same from a file, read off the UI thread the way place_image_file
     * reads one; `done` gets an error, empty when it went in. */
    void replace_picture_file(pagemade::ItemId frame, const std::string &path,
                              std::function<void(const std::string &error)> done,
                              nanogui::Vector2i px_hint = nanogui::Vector2i(0, 0));
    /* The topmost editable picture frame (empty or not) under a page point. */
    pagemade::ItemId picture_frame_at(size_t page, const pagemade::Point &at) const;
    /* The picture frame the right-click menu is about: the one selection,
     * when it is a picture frame; else 0. */
    pagemade::ItemId context_picture_frame() const;
    /* ---- Replace with Paste (Ctrl+Alt+V) ------------------------------ *
     * The one picture frame or drawing selected (its caption may be
     * selected with it) takes what the clipboard holds, keeping its box,
     * place, layer, group and caption, as one undo step:
     *   a picture (a copied file, PNG/JPEG/HEIC bytes, or the one picture
     *   an SVG carries) fills it as Replace Picture does, centered and
     *   cropped; a drawing becomes a picture frame for it;
     *   a drawing (an SVG, or an SVG or PDF file) is fitted inside the box,
     *   uncropped; a picture frame becomes a drawing for it.
     * A picture or drawing copied in this publication is used as it is.
     * Files are linked, as Place links them, except pictures in a temp
     * folder, which are embedded. */
    pagemade::ItemId replace_paste_target() const;
    /* Add Caption (right-click): the one picture frame selected, without a
     * caption, gets one below it in the Caption style, two lines deep, the
     * picture's width, saying its name. The picture gives up that depth at
     * its bottom, so picture and caption take the box the picture had; a
     * filled picture keeps its scale and loses as much from top as from
     * bottom. The two are grouped. One undo step. */
    pagemade::ItemId add_caption_target() const;
    bool can_add_caption() const;        // a target tall enough to share
    void add_picture_caption();
    /* A target, and the clipboard has a picture, drawing or file to give it. */
    bool can_replace_with_paste() const;
    void replace_with_paste();

    /* ---- Layout templates (the Layouts tab) ---------------------------- *
     * A template fitted inside the margins of `page` (a spread across the
     * facing pages around it), its items grouped, as one undo step; the
     * items on `page` are then selected. False when nothing was placed.
     * Dragged in (kLayoutTemplateDragType), the frames it would make are
     * outlined on the page under the pointer, and it drops there. */
    bool place_layout(const pagemade::LayoutTemplate &t, size_t page);
    /* The SVG bytes placed graphics show (a layout made from the page). */
    const pagemade::VectorStore *vector_store() const { return m_vectors; }
    const pagemade::FontLibrary *fonts() const { return m_fonts; }

    /* Pictures in a frame on screen as of the last draw. Linked pictures
     * are read when they become live, on a background thread. */
    const std::set<uint32_t> &live_images() const { return m_live; }
    std::function<void()> on_live_change;
    /* Bytes of linked pictures kept loaded off screen before the ones off
     * screen longest are unloaded. */
    void set_image_budget(size_t bytes) { m_image_budget = bytes; }

    /* Drag and drop. A publication picture (kImageAssetDragType) is placed
     * where it drops. Files ("text/uri-list") go to on_drop_files with the
     * drop point and, from the asset window, the first file's pixel size
     * (kImagePixelsDragType; 0 x 0 if unknown). Holding Ctrl over a picture
     * frame outlines it in green, and the drop replaces its picture
     * (replace_picture) instead; let go of Ctrl and it drops as usual. */
    std::function<void(const std::vector<std::string> &paths, size_t page,
                       pagemade::Point at, nanogui::Vector2i px_hint)> on_drop_files;
    bool drag_motion_event(const nanogui::Vector2i &p, nanogui::DragEvent &e) override;
    void drag_leave_event() override;
    bool drag_drop_event(const nanogui::Vector2i &p, nanogui::DragEvent &e) override;

    /* The selection, in the order items were picked. */
    const std::vector<pagemade::ItemId> &selection() const { return m_sel; }
    void select(pagemade::ItemId id);   // 0 clears
    /* Edit > Select All: the story's text while editing it, else every
     * editable item on the page or spread on screen. Deselect All ends
     * editing and clears the selection. */
    void select_all();
    void deselect_all();
    /* Select a story's text block by position: story index, thread index. */
    void select_frame(size_t story, size_t frame);
    /* Find & Replace: edit `story` with [a, b) selected, turned to the
     * page that shows it and scrolled into view. Text in the overset stays
     * selected where it is. False when the story is gone. */
    bool show_text(pagemade::StoryId story, pagemade::TextPos a, pagemade::TextPos b);
    /* A story's text was changed from outside (Find & Replace): keep the
     * caret in it, end a typing run, recompose that story and redraw. Make
     * the undo step (push_undo) before changing it. */
    void story_text_changed(pagemade::StoryId story);

    /* ---- Pages ------------------------------------------------------ */
    /* Hidden pages can be shown and edited; printing skips them.
     * PageView chooses one page, the spread that holds the current page,
     * or a stack of every page. */
    size_t page_index() const { return m_page; }
    size_t page_count() const { return m_doc.pages.size(); }
    bool page_hidden(size_t i) const {
        return i < m_doc.pages.size() && m_doc.pages[i].hidden;
    }
    /* Page::uid of page `i` (0 past the end), for following pages. */
    uint32_t page_uid(size_t i) const {
        return i < m_doc.pages.size() ? m_doc.pages[i].uid : 0;
    }
    void set_page_view(pagemade::PageView view);
    pagemade::PageView page_view() const { return m_page_view; }
    /* Top-left of page `index` in the arrangement (0, 0 when it is off screen). */
    nanogui::Vector2f page_slot_offset(size_t index) const;
    /* The rectangle Fit Page should frame: one page, or the whole spread
     * (in a facing stack, the spread that holds the current page). */
    void fit_extent(float &width, float &height) const;
    /* The middle of that rectangle, in arrangement coordinates (add
     * page_origin() for view-local). */
    nanogui::Vector2f fit_center() const;
    void show_page(size_t i);
    /* Page Up / Page Down: the page (or spread, in Spread view) before or
     * after the one in view. False at the first or last. */
    bool step_page(int dir);
    void insert_page(bool after);          // one undo step
    /* Copy the current page, or with facing pages the two-page spread that
     * holds it, right after itself, and turn to the (first) copy. One undo
     * step. A spread keeps every later page on its own side. */
    void duplicate_page(bool spread);
    /* The facing spread holding the current page has two pages. */
    bool can_duplicate_spread() const;
    void remove_page();                    // keeps the last page
    void move_page_by(int delta);
    /* Dragging a page icon: `record_undo` on the first step of the gesture
     * so the whole drag is one undo step. */
    void move_page_to(size_t index, bool record_undo);
    void set_page_hidden(bool hidden);

    /* ---- Master pages (the Masters panel) ----------------------------- *
     * Each change is one undo step. A page shows its master's items as
     * locked copies on the Master layer (PageDoc::sync_masters); Cmd+Shift+
     * click overrides one (its whole group), and a picture dropped on an
     * empty master frame overrides that frame and fills it. */
    const std::vector<pagemade::MasterPage> &masters() const { return m_doc.masters; }
    pagemade::MasterId default_master() const { return m_doc.default_master; }
    /* The master being edited (its pages are on the pasteboard), or 0. */
    pagemade::MasterId editing_master() const { return m_doc.editing_master; }
    /* A blank master; returns its id (0 when the Master layer can't be made). */
    pagemade::MasterId new_master(const std::string &name, const std::string &prefix, bool spread,
                                  pagemade::MasterId based_on);
    /* The current page (with `spread` and facing pages, its spread) becomes
     * a new master: its items move onto the master, and the page uses it. */
    pagemade::MasterId master_from_page(const std::string &name, const std::string &prefix,
                                        bool spread);
    /* Name, prefix, based on, margins and columns from `opts` (its pages
     * and id are ignored). */
    void set_master_options(pagemade::MasterId id, const pagemade::MasterPage &opts);
    /* Pages that used it switch to `replacement` (0: none; see
     * PageDoc::remove_master). */
    void delete_master(pagemade::MasterId id, bool keep_items, pagemade::MasterId replacement = 0);
    /* "Delete [None]": every page without a master uses `to`, and, with
     * `make_default`, so do new pages. One undo step. */
    void replace_no_master(pagemade::MasterId to, bool make_default);
    /* Publication pages using `id` that have content of their own. */
    size_t master_pages_with_content(pagemade::MasterId id) const;
    /* `id` (0: none) for each page in `pages`. */
    void apply_master(pagemade::MasterId id, const std::vector<size_t> &pages);
    void set_default_master(pagemade::MasterId id);
    /* Put the master's pages on the pasteboard to edit (one undo step with
     * the edits that follow); finish puts the publication back and updates
     * every page that uses it. */
    bool edit_master(pagemade::MasterId id);
    /* Also ends Edit Master Here: everything that needs the publication
     * (save, export, print) calls this first. */
    void finish_master_edit();
    /* Edit Master Here: on the current page, its master's items become
     * editable in place (and nothing else there); `pick` (a copy) is
     * selected. Done writes the edits into the master and every page that
     * uses it follows. Ends on its own when the page turns or pages change. */
    bool edit_master_here(pagemade::ItemId pick = 0);
    void finish_linked_edit();
    bool linked_editing() const { return m_doc.linked_editing(); }
    size_t linked_page() const { return m_doc.linked_page; }
    /* The master Edit Master Here is editing, or 0. */
    pagemade::MasterId linked_master() const;
    /* Either way of editing a master is on: the mode bar shows. */
    bool master_mode() const { return m_doc.editing_master || m_doc.linked_editing(); }
    /* Leave either mode, putting back everything since it began. */
    void revert_master_mode();
    bool can_revert_master_mode() const { return master_mode() && m_mode_snapshot_valid; }
    /* The master copy under the last right-click (Edit Master Here), or 0. */
    pagemade::ItemId context_master_copy() const;
    /* The master being edited (either mode): its margins and columns,
     * directly on the canvas; one undo step per drag. */
    pagemade::MasterId mode_master() const;
    /* How many pages use the master. */
    size_t master_use_count(pagemade::MasterId id) const;
    /* Pages "1-5, 8, even, odd, all" (by page label or position) as indices. */
    std::vector<size_t> parse_page_range(const std::string &text) const;
    /* The current page has master copies (not overridden). */
    bool page_has_master_copies() const;
    /* The current page has overrides (or master items it let go of). */
    bool page_has_overrides() const;
    /* Some selected item is an overridden master copy. */
    bool selection_has_overrides() const;
    void override_all_master_items();
    /* The selected overridden copies go back to the master's; with none
     * selected, every override on the page. */
    void remove_local_overrides();
    /* The selected overridden copies become the page's own items. */
    void detach_selection_from_master();
    /* The page's label ("iv", "A-3"), as page markers show it. */
    std::string page_label(size_t i) const { return m_doc.page_label(i); }
    /* Numbering & Section Options for page `i` (start: a section begins there). */
    void set_section(size_t i, bool start, const pagemade::Section &section);
    /* The publication without a master being edited (what is saved,
     * printed and exported). */
    const pagemade::PageDoc &publication() const;
    /* The Masters panel follows these. */
    std::function<void()> on_master_edit_change;

    /* ---- Story edit mode ------------------------------------------------
     * The story takes over the view, set as in a word processor: one
     * column with its paragraph styles named down the left. Simple sets
     * it in one screen face at the window's width; Column in its own type
     * at its blocks' widths, so lines break as in the layout, with each
     * block marked and the overset text after them. Edits are a draft:
     * Update applies them as one undo step, Cancel puts the story back.
     * The caret, typing, clipboard and the type and paragraph panels work
     * as in the layout. */
    enum class StoryView { Simple, Column };
    /* The story at the caret, or of the first selected text block. False
     * when there is none. */
    bool begin_story_edit();
    /* `apply`: keep the edits (one undo step); else put them back */
    void end_story_edit(bool apply);
    /* Keep the edits so far as an undo step and go on editing (Save) */
    void commit_story_edit();
    bool story_mode() const { return m_story_mode; }
    /* Whether the draft differs from the story as it was */
    bool story_changed() const { return m_story_mode && m_version != m_story_saved_version; }
    StoryView story_view() const { return m_story_view; }
    void set_story_view(StoryView v);
    /* Simple view's face and size */
    void set_story_font(const std::string &family, float size);
    /* The story being edited's first words, for the mode bar */
    std::string story_title() const;
    std::function<void()> on_story_mode_change;
    /* What the rulers measure: the page, or in story mode the text column.
     * `horizontal` false: the vertical extent. */
    float ruler_extent(bool horizontal) const;
    /* Story mode: the caret's paragraph's indents and tab stops along the
     * top ruler, from the column's left edge. False outside story mode. */
    struct RulerIndents {
        float left = 0, first = 0, right = 0;   // right: the right indent's place
        std::vector<pagemade::TabStop> tabs;
    };
    bool ruler_indents(RulerIndents &out) const;

    /* ---- Arrange ---------------------------------------------------- */
    enum class Stack { Forward, Backward, Front, Back };
    void arrange(Stack how);

    /* ---- Layers (the Layers panel) ----------------------------------- *
     * Every change is one undo step except choosing the active layer.
     * Hiding or locking a layer drops its items from the selection. */
    const std::vector<pagemade::Layer> &layers() const { return m_doc.layers; }
    pagemade::LayerId active_layer() const { return m_doc.active_layer; }
    void set_active_layer(pagemade::LayerId id);
    /* False at kMaxLayers. */
    bool add_layer(const std::string &name);
    void remove_layer(pagemade::LayerId id);
    void move_layer(pagemade::LayerId id, int dir);
    void rename_layer(pagemade::LayerId id, const std::string &name);
    void set_layer_visible(pagemade::LayerId id, bool visible);
    void set_layer_locked(pagemade::LayerId id, bool locked);
    /* The selected items onto a layer (whole groups go together). */
    void move_selection_to_layer(pagemade::LayerId id);
    /* How many items a layer holds, on all pages. */
    size_t layer_item_count(pagemade::LayerId id) const;

    /* ---- Document Setup and PDF settings ---------------------------- */
    /* New page size, margins, columns, facing or bleed, with the placed
     * items adjusted, scaled or left (setup_adjust.h). One undo step. */
    void change_setup(const pagemade::PageSetup &setup, pagemade::SetupAdjust how,
                      const pagemade::SetupAdjustOptions &opt = {});
    /* How the publication exports (kept in the file; not an undo step). */
    void set_pdf_settings(const pagemade::PdfSettings &settings);
    /* The page size or facing pages changed (Document Setup, or undoing
     * it): the pasteboard is a new size. */
    std::function<void()> on_setup_change;

    /* ---- Right-click menu ------------------------------------------- *
     * A right-click first selects what is under the pointer (its whole
     * group), or clears the selection over empty space, then asks the app
     * for a menu at `screen_pos`. While text is being edited the selection
     * stays as it is, and text_context() is true. */
    std::function<void(const nanogui::Vector2i &screen_pos)> on_context_menu;
    bool text_context() const { return editing(); }
    /* The page point the menu was asked for (Paste puts things there). */
    pagemade::Point context_point() const { return m_context_pt; }

    /* ---- Clipboard ------------------------------------------------- *
     * While editing text these work on the text (and the system
     * clipboard). Otherwise on items: copies keep their text, pictures,
     * groups and the threading among them, and paste onto the current
     * page's active layer, selected. `at` puts the copies' top-left there;
     * without it they land a little below and right of the originals. */
    void edit_cut();
    void edit_copy();
    /* Delete the selected items (Remove), one undo step. */
    void remove_selection() { delete_selection_items(); }
    /* Normal pastes this publication's own copied items when the clipboard
     * still holds them, else an SVG on the clipboard as a drawing, else
     * plain text as a new text block. Text
     * places an SVG as editable text frames (pictures as pictures, paths
     * as a drawing), or plain text as a new text block. Svg places the
     * clipboard's SVG as a drawing even when it came from these items.
     * Neither Text nor Svg falls back to items copied earlier. */
    enum class PasteAs { Normal, Text, Svg };
    void edit_paste(const pagemade::Point *at = nullptr, PasteAs how = PasteAs::Normal);
    /* The clipboard is an SVG, and a text story is not being edited. */
    bool clipboard_has_svg() const;
    /* The clipboard holds text (or an SVG), and no story is being edited. */
    bool clipboard_has_text() const;
    /* The clipboard holds files (a file list) or a picture (PNG, JPEG,
     * HEIC), and no story is being edited. */
    bool clipboard_has_files_or_picture() const;
    /* Paste of files copied in a file manager (text/uri-list, GNOME's
     * x-special/gnome-copied-files, or text that is only file URIs or
     * paths): each is placed linked, as a drop places it, at `at` or where
     * a placed file goes. Network files are found through gvfs. */
    std::function<void(const std::vector<std::string> &paths, size_t page,
                       const pagemade::Point *at)> on_paste_files;
    /* A picture's bytes off the clipboard as an embedded picture (a
     * screenshot, a browser's Copy Image). False and `error` when it
     * can't be read. */
    bool paste_picture_bytes(std::string bytes, const std::string &name, const pagemade::Point *at,
                             std::string *error);
    bool can_copy() const;
    bool can_paste() const;
    /* Plain text from the clipboard as a new text block (Paste as Text). */
    bool paste_plain_text(const std::string &text, const pagemade::Point *at);
    /* The items copied in this publication (Paste of its own copy). */
    void paste_items(const pagemade::Point *at);

    /* ---- Align (the selection's items and groups, each as a unit) --- */
    enum class AlignTo { Left, Center, Right, Top, Middle, Bottom };
    /* Two or more units: items, or whole groups. */
    bool can_align() const;
    void align_selection(AlignTo how);
    /* Make Same Width / Height / Size: as the first item (or group) picked */
    enum class MatchSize { Width, Height, Both };
    void match_size(MatchSize how);

    /* ---- Pictures -------------------------------------------------- */
    /* Some selected picture has a file to read again. */
    bool can_reload_pictures() const;
    /* Read the selected pictures' files again (changed on disk). */
    void reload_pictures();

    /* ---- Groups (Element > Group / Ungroup) ------------------------- */
    /* Two or more items on one page, not already all one group. */
    bool can_group() const;
    /* Some selected item is grouped. */
    bool can_ungroup() const;
    void group_selection();
    void ungroup_selection();

    /* ---- Control palette ------------------------------------------- */
    /* X/Y are the item's origin (its box's top-left corner, turned with
     * it) from the page's top-left, W/H its size, angle in degrees
     * counterclockwise (PageMaker's convention). One selected item only. */
    struct Geometry {
        float x = 0, y = 0, w = 0, h = 0, angle = 0;
    };
    bool geometry(Geometry &g) const;
    void set_geometry(const Geometry &g);       // one undo step
    /* The fill/stroke the palette shows: the first selected shape or
     * picture, or the defaults for new shapes when neither is selected. A
     * picture shows as no fill at its opacity (the fill tint) and its border. */
    pagemade::Shape shape_style() const;
    bool shapes_selected() const;
    bool pictures_selected() const;
    /* Change the selected shapes (one undo step), or the defaults for new
     * shapes when none is selected, as PageMaker does. */
    void apply_shape_style(const std::function<void(pagemade::Shape &)> &fn);
    /* The same, also changing selected pictures with `image` (one undo step
     * for both). With neither selected, `shape` sets the shape defaults. */
    void apply_item_style(const std::function<void(pagemade::Shape &)> &shape,
                          const std::function<void(pagemade::PlacedImage &)> &image);
    /* The selected text blocks' options (TextFrame: insets, vertical
     * alignment). text_frame_options reads the first selected block's;
     * false when no text block is selected. apply_text_frame_options
     * changes every selected text block's, as one undo step. */
    bool text_frame_options(pagemade::TextFrame &out) const;
    void apply_text_frame_options(const std::function<void(pagemade::TextFrame &)> &fn);
    /* The Colors palette (PageDoc::swatches), each one undo step.
     * add_doc_swatch appends a swatch and returns its id. update_doc_swatch
     * renames and recolors one in place: everything painted with it follows.
     * remove_doc_swatch drops a custom swatch and repaints its users black;
     * built-ins are refused. */
    pagemade::SwatchId add_doc_swatch(const std::string &name, pagemade::Color rgb,
                                      pagemade::Cmyk cmyk);
    bool update_doc_swatch(pagemade::SwatchId id, const std::string &name,
                           pagemade::Color rgb, pagemade::Cmyk cmyk);
    bool remove_doc_swatch(pagemade::SwatchId id);
    /* The pen: a path being drawn (its points so far), finished closed or
     * open, or dropped. */
    bool pen_drawing() const { return m_pen.active; }
    size_t pen_points() const;
    void pen_finish(bool close);
    void pen_abandon();
    /* The one selected path (editable), or null; Close Path and Open Path
     * (one undo step; closing needs three points). */
    const pagemade::Item *selected_path() const;
    void set_selected_path_closed(bool closed);

    /* Named gradients (PageDoc::gradients), each one undo step. Adding one
     * also fills the selected shapes (or new shapes) with it; changing one
     * changes every shape filled with it; removing one leaves those shapes
     * their gradient, unnamed. */
    pagemade::GradientId add_doc_gradient(const std::string &name, const pagemade::Gradient &g);
    void update_doc_gradient(pagemade::GradientId id, const std::string &name,
                             const pagemade::Gradient &g);
    void remove_doc_gradient(pagemade::GradientId id);

    /* Character attributes for the control palette's type view. With a text
     * selection, the selection; at a caret, the style about to be typed;
     * with text blocks selected, the type in those blocks; otherwise the
     * defaults for a new text block. `mix_*` is set when the range disagrees
     * with itself. False only when selected blocks hold no text. */
    struct TypeStyle {
        std::string family, face;
        bool  bold = false, italic = false;
        pagemade::Caps caps = pagemade::Caps::Normal;
        bool  underline = false, strike = false;
        bool  kerning = true, ligatures = true, no_break = false;
        float size = 12.f, leading = 0.f, baseline = 0.f;
        float tracking = 0.f, hscale = 100.f;
        bool  mix_family = false, mix_style = false, mix_size = false;
        bool  mix_leading = false, mix_baseline = false;
        bool  mix_caps = false, mix_deco = false;
        bool  mix_track = false, mix_hscale = false;
        bool  mix_kerning = false, mix_ligatures = false, mix_no_break = false;
        /* Color (a swatch and tint; swatch 0 = the RGB) and the character
         * style; `char_overridden`: the text differs from that style. */
        uint32_t swatch = 0;
        float tint = 100.f;
        pagemade::Color rgb;
        std::string char_style;
        bool  mix_color = false, mix_tint = false, mix_char_style = false;
        bool  char_overridden = false;
    };
    bool type_style(TypeStyle &t) const;
    /* `undo` false: the caller has already made the undo step. */
    void apply_type(const std::function<void(pagemade::CharStyle &)> &fn, bool undo = true);

    /* Character styles (PageDoc::char_styles), each one undo step.
     * apply_char_style sets the text apply_type would change in a style;
     * an empty name drops the style and keeps the formatting.
     * define_char_style makes one from the selection: what its first
     * character changes from its paragraph's own type. Redefining a name
     * in use updates its runs (those without overrides). delete_char_style
     * drops a style; its runs keep their formatting. */
    void apply_char_style(const std::string &name);
    void define_char_style(const std::string &name);
    void delete_char_style(const std::string &name);

    /* Paragraph alignment of the selected lines. With the text tool, that
     * is the caret's line or the lines the selection touches, each whole
     * line. With text blocks selected, it is the lines in those blocks.
     * False when there is no such text. `mixed` when the lines disagree. */
    bool text_align(pagemade::Align &align, bool &mixed) const;
    /* Apply `align` there. A line that is only part of its paragraph is
     * split off, so the rest of the paragraph is left as it was. One undo
     * step. Does nothing when text_align would return false. */
    void apply_align(pagemade::Align align);

    /* The other paragraph attributes (spacing, indents) belong to whole
     * paragraphs: the ones the alignment lines touch. Empty when no text
     * is selected. apply_para changes them all, as one undo step. */
    std::vector<const pagemade::Paragraph *> selected_paragraphs() const;
    void apply_para(const std::function<void(pagemade::ParaStyle &)> &fn);

    /* Named paragraph styles (PageDoc::styles), each one undo step.
     * apply_style sets the selected paragraphs in a style. define_style
     * makes one from the first selected paragraph and tags the selection
     * with it; redefining a name in use updates the paragraphs that follow
     * it (those without overrides). delete_style drops a style; its
     * paragraphs keep their formatting. */
    void apply_style(const std::string &name);
    void define_style(const std::string &name);
    void delete_style(const std::string &name);

    /* The Styles panel's edits, each one undo step. False when nothing
     * was done (the name is taken, or there is no such style).
     * update_style puts `def` in place of the style `old_name`: renamed,
     * its paragraphs and the next-style links follow; paragraphs set in
     * the old definition (without overrides) take the new one.
     * add_style appends a new style. merge_style sets the paragraphs in
     * `from` in `into` and drops `from` (links to it go to `into`); an
     * empty `into` drops it and its paragraphs keep their formatting.
     * Normal can't be merged away. The character-style forms do the same
     * for runs. */
    bool update_style(const std::string &old_name, const pagemade::StyleDef &def);
    bool add_style(const pagemade::StyleDef &def);
    bool merge_style(const std::string &from, const std::string &into);
    bool update_char_style(const std::string &old_name, const pagemade::CharStyleDef &def);
    bool add_char_style(const pagemade::CharStyleDef &def);
    bool merge_char_style(const std::string &from, const std::string &into);

    /* Undo/redo: whole-document snapshots (the model is small), one per
     * action. A run of typing or deleting coalesces into a single step;
     * caret moves and other actions close the run. View state (zoom) is
     * not undoable. */
    void push_undo();                  // snapshot the document as it is now
    void will_edit(bool burst);        // call before mutating the story
    /* Palette spinners: while the change made with `key` set follows the
     * last one made with the same key, and nothing else happened between,
     * it joins that undo step. Set it around one change; nullptr after. */
    void set_undo_merge(const void *key) { m_merge_key = key; }
    /* The next change starts its own undo step even with the same merge
     * key (a new drag of the same ruler marker). */
    void break_undo_run() { m_merged_key = nullptr; }
    /* Take back the newest undo step if it was made under `key` and
     * nothing changed since (a live style edit cancelled), leaving no redo
     * for it. False, and nothing done, otherwise. */
    bool revert_run(const void *key);
    bool can_undo() const { return !m_undo.empty(); }
    bool can_redo() const { return !m_redo.empty(); }
    void undo();
    void redo();

    /* Changed since it was last saved (or loaded)? Every document state has
     * a version, and undo and redo carry it, so undoing back to the saved
     * state counts as unmodified again. */
    bool modified() const { return m_version != m_clean_version; }
    void mark_clean();                 // the document was just saved
    /* Called whenever the document changes, is saved or is replaced. */
    std::function<void()> on_document_change;
    /* Placing a file with more than one page (a PDF): ask which, then call
     * `chosen` with it (from 0). Unset places the first page. */
    std::function<void(const std::string &name, int count, std::function<void(int)> chosen)>
        on_choose_page;
    /* A short message for the status bar (a refused edit). */
    std::function<void(const std::string &)> on_note;

    /* Top-left of the arrangement in view units; the rest is pasteboard. */
    nanogui::Vector2f page_origin() const;

    /* Called after every recompose (status bars). */
    std::function<void()> on_recompose;
    /* Called when the tool changes (Escape back to the pointer tool). */
    std::function<void(Tool)> on_tool_change;
    /* Called when the selection or a selected item's geometry changes. */
    std::function<void()> on_selection_change;
    /* Called when the page on screen, or the page list, changes. */
    std::function<void()> on_page_change;

    nanogui::Vector2i preferred_size(NVGcontext *ctx) const override;
    void draw(NVGcontext *ctx) override;
    bool mouse_button_event(const nanogui::Vector2i &p, int button, bool down,
                            int modifiers) override;
    /* With the Crop tool, Ctrl + Shift + wheel scales the selected pictures (and
     * placed graphics) inside their frames, about the point under the
     * pointer (the frame's center when the pointer is outside it); the
     * frames stay. A burst of turns is one undo step. Anything else goes
     * back to the scroll panel (it calls this first: set_child_scroll_first). */
    bool scroll_event(const nanogui::Vector2i &p, const nanogui::Vector2f &rel) override;
    double m_wheel_scale_time = -1e9;    // the last scaling wheel step, glfwGetTime

    /* ---- The text caret ---------------------------------------------
     * It stays solid while the caret moves or text changes, then blinks
     * after half a second idle, as editors do; after half a minute idle
     * it stays on. It is drawn inverted over what is under it (white on
     * dark, black on light) with a faint dark halo, so it shows on any
     * background. A small thread wakes the screen when it flips. */
    bool caret_visible_now();
    void note_caret_state();             // in draw: restarts the blink on a change
    void blink_loop();
    struct CaretSeen {
        uint64_t version = 0;
        uint32_t story = 0;
        size_t para = 0, anchor_para = 0;
        uint32_t byte = 0, anchor_byte = 0;
        bool focused = false;
        bool operator==(const CaretSeen &o) const {
            return version == o.version && story == o.story && para == o.para &&
                   anchor_para == o.anchor_para && byte == o.byte && anchor_byte == o.anchor_byte &&
                   focused == o.focused;
        }
    };
    CaretSeen m_caret_seen;
    std::atomic<double> m_caret_moved{0.0};   // glfwGetTime of the last change
    std::atomic<bool> m_blink_wanted{false};  // a caret was drawn this frame
    std::atomic<nanogui::Screen *> m_blink_screen{nullptr};
    std::mutex m_blink_mutex;
    std::condition_variable m_blink_cv;
    bool m_blink_stop = false;           // under m_blink_mutex
    std::thread m_blink_thread;
    bool mouse_drag_event(const nanogui::Vector2i &p, const nanogui::Vector2i &rel,
                          int button, int modifiers) override;
    bool mouse_motion_event(const nanogui::Vector2i &p, const nanogui::Vector2i &rel,
                            int button, int modifiers) override;
    bool focus_event(bool focused) override;
    bool mouse_enter_event(const nanogui::Vector2i &p, bool enter) override;
    bool keyboard_event(int key, int scancode, int action, int modifiers) override;
    bool keyboard_character_event(unsigned int codepoint) override;

private:
    /* Corners, the middles of the edges (Top..Right: one side moves), and a
     * text block's tabs */
    enum class Handle { None, Move, TopLeft, TopRight, BottomLeft, BottomRight, Windowshade, TopTab,
                        Top, Bottom, Left, Right };
    static bool is_corner(Handle h) {
        return h == Handle::TopLeft || h == Handle::TopRight || h == Handle::BottomLeft ||
               h == Handle::BottomRight;
    }
    static bool is_side(Handle h) {
        return h == Handle::Top || h == Handle::Bottom || h == Handle::Left || h == Handle::Right;
    }
    struct Hit {
        pagemade::ItemId item = 0;
        Handle handle = Handle::None;
        uint32_t group = 0;              // a corner of this selected group's box
    };
    /* Page bounds of each group whose members are all selected, on `page`. */
    /* The boxes with corner handles on `page`: each whole selected group (by
     * its outermost group), or, when two or more units are selected there,
     * one box around them all (key kSelectionBox in composerview.cpp). */
    std::map<uint32_t, pagemade::Bounds> selected_groups(size_t page) const;
    /* Scale a group's members with its box, a corner dragged by `d`. */
    void resize_group(pagemade::Point d, int modifiers);

    /* Event points arrive rounded to whole points and, during drags, without
     * the panel's zoom applied. Both go through this instead, from the
     * screen's mouse position, at full precision. */
    pagemade::Point page_point_from_screen(const nanogui::Vector2i &screen_p) const;
    /* `local` is view space, origin at the widget's top-left. The point
     * comes back in the page under the cursor, or the page the gesture
     * started on while the button is down. */
    pagemade::Point page_point_from_local(const nanogui::Vector2f &local) const;
    float zoom() const;
    /* The page an event at `local` (arrangement space) belongs to: the page
     * of the item under it, topmost as drawn, else the page under it. */
    size_t item_page_under(const std::vector<pagemade::PageSlot> &slots,
                           const nanogui::Vector2f &local) const;
    /* Page `from`'s origin in page `to`'s coordinates. */
    pagemade::Point page_shift(size_t from, size_t to) const;
    /* Make page `i` current without clearing the selection (a click on
     * another page in a spread or the all-pages view). */
    void turn_page_keeping_selection(size_t i);
    /* Handles of selected items first, then items top to bottom. */
    Hit hit_test(const pagemade::Point &pt, size_t page) const;
    /* Topmost text block under pt (0 = none). */
    pagemade::ItemId text_frame_at(const pagemade::Point &pt, size_t page) const;
    /* A frame's handle under `pt` (page space): the corners and side
     * middles, and a text block's tabs. `corners` false: only the tabs
     * (a grouped or boxed item, whose box has the corners). */
    Handle item_handle_at(const pagemade::Item &it, const pagemade::Point &pt, bool corners) const;
    /* The Text tool: a handle of the story being edited, so its blocks
     * resize as with the pointer. */
    Hit text_handle_at(const pagemade::Point &pt, size_t page) const;
    /* Whether the Text tool shows `it`'s handles: a block of the story
     * being edited */
    bool text_handles_on(const pagemade::Item &it) const;
    /* Does pt (page) touch the item? Unfilled shapes only by their outline. */
    bool hits_item(const pagemade::Item &it, const pagemade::Point &pt) const;

    const std::vector<pagemade::Item> &items() const {
        if (m_page < m_doc.pages.size())
            return m_doc.pages[m_page].items;
        static const std::vector<pagemade::Item> none;
        return none;
    }
    void page_changed();               // clear the selection and tell the shell
    bool is_selected(pagemade::ItemId id) const;
    /* Items on a hidden or locked layer leave the selection; a story with
     * no editable block stops being edited. */
    void drop_uneditable();
    /* New items can go on the active layer; otherwise says why (on_note). */
    bool check_active_layer();
    /* Place SVG or PDF bytes read from `path` (`pdf_page` of a PDF) as
     * place_file does, on the UI thread */
    void place_vector_bytes(const std::vector<uint8_t> &bytes, const std::string &path, size_t page,
                            const pagemade::Point *at, int pdf_page,
                            const std::function<void(const std::string &, const std::string &)> &done);
    /* `ids` and everything grouped with them, without repeats. */
    std::vector<pagemade::ItemId> with_groups(const std::vector<pagemade::ItemId> &ids) const;
    void selection_changed();
    /* Mid-drag, a mouse event can come many times a frame: what it changes
     * is noted here and done once, at the next draw or when the drag ends.
     * defer_recompose(frame) recomposes only the story through that text
     * frame (a story's layout depends only on its own frames). */
    void defer_recompose(pagemade::ItemId frame);
    void defer_selection_changed();
    void flush_deferred();
    std::set<size_t> m_pending_stories;   // indices into m_doc.stories
    bool m_pending_full = false;
    bool m_pending_selection = false;
    pagemade::Bounds selection_bounds() const;
    /* The composition of the story threading text frame `id`, and the
     * frame's place in the thread. */
    const pagemade::Composition *comp_of_frame(pagemade::ItemId id, size_t *thread_index) const;

    /* ---- Snapping ---------------------------------------------------- */
    /* Margins, columns and ruler guides of the current page, or of `page` */
    std::vector<float> guides_x() const { return guides_x(m_page); }
    std::vector<float> guides_y() const { return guides_y(m_page); }
    std::vector<float> guides_x(size_t page) const;
    std::vector<float> guides_y(size_t page) const;
    /* Page edges, margins and columns of `page` (what a ruler guide snaps to) */
    std::vector<float> base_guides_x(size_t page) const;
    std::vector<float> base_guides_y(size_t page) const;

    /* ---- Ruler guides (see the public section) ----------------------- */
    struct GuideDrag {
        bool   active = false;
        bool   vertical = true;
        bool   all_pages = false;  // on every page (doc guides) or one page
        int    index = -1;         // the guide being moved; -1 for a new one
        size_t page = 0;           // the page its position is measured on
        float  pos = 0;
        bool   over = false;       // over the pages (else a drop cancels or removes)
    };
    /* View-space point (widget top-left origin) of a screen point */
    nanogui::Vector2f local_from_screen(const nanogui::Vector2i &screen_p) const;
    /* A screen point in `page`'s coordinates */
    pagemade::Point point_on_page(const nanogui::Vector2i &screen_p, size_t page) const;
    bool screen_over_pages(const nanogui::Vector2i &screen_p) const;
    /* The ruler guide under `pt` on `page`: its index, -1 if none */
    int guide_at(const pagemade::Point &pt, size_t page, bool &all_pages) const;
    void draw_ruler_guides(NVGcontext *ctx, float px, size_t page);
    /* Snap a page point to the guides, axis by axis. */
    pagemade::Point snap_point(pagemade::Point p) const;
    /* Smart guides: the boxes of the current page's items that aren't
     * moving, the lines a point or box snaps to (guides, then those boxes'
     * edges and centers), and the dotted lines shown for what lines up. */
    std::vector<pagemade::Bounds> snap_objects() const;
    std::vector<float> snap_lines(bool vertical) const;
    void note_alignments(const pagemade::Bounds &moving);
    /* The same for a single point: where a new item would start */
    void note_point_alignments(const pagemade::Point &p);
    /* Hovering with a drawing tool, before the first click: the snapped
     * start point and its smart guides, as InDesign shows them */
    void hover_creation_point(const pagemade::Point &pt, size_t page);
    bool m_hover_snap = false;           // m_smart shows the hover point's guides
    pagemade::Point m_hover_pt;
    void draw_smart_guides(NVGcontext *ctx, float px) const;
    struct SmartGuide {
        bool vertical = false;
        float pos = 0.f, a0 = 0.f, a1 = 0.f;   // the line, and its extent along it
    };
    std::vector<SmartGuide> m_smart;
    /* Adjust a move so one of the box's edges (or its center) lands on a guide. */
    pagemade::Point snap_move(const pagemade::Bounds &b, pagemade::Point d) const;

    void draw_page(NVGcontext *ctx, float px, size_t page);
    /* Loose/tight lines, baselines, the text selection and the caret. */
    void draw_text_overlays(NVGcontext *ctx, const pagemade::Item &it, float px);
    /* Outlines, handles, windowshades, marquee. `which` skips those items,
     * or draws only them when `only` is set. The marquee is part of the
     * full pass, not the "only these" pass. */
    void draw_chrome(NVGcontext *ctx, float px, size_t page,
                     const std::vector<pagemade::ItemId> *which = nullptr, bool only = false);
    /* Items in the hand: a move drag, or a story picked up to thread.
     * Drawn after every page so the next page's paper cannot cover them. */
    void lifted_ids(std::vector<pagemade::ItemId> &ids) const;
    /* A finished move whose center lies on another visible page. */
    void adopt_moved_items();

    /* ---- Threading ------------------------------------------------- */
    /* The red arrow was clicked: thread a new block after the selected
     * one and let it follow the pointer until end_placement(). */
    void begin_placement(const pagemade::Point &pt);
    void end_placement(bool commit);      // false: the text goes back
    /* The page rectangle of a block that holds the text which doesn't fit
     * after thread frame `after`, its top centered under pt (height capped
     * at the page's column height). */
    pagemade::Frame measure_child_frame(const pagemade::StoryEntry &s, size_t after,
                                        const pagemade::Point &pt) const;

    /* ---- Undo -------------------------------------------------------*/
    void restore_snapshot();           // common tail of undo()/redo()

    /* ---- Pointer and drawing tools ---------------------------------- */
    void delete_selection_items();
    /* Start drawing a shape (or a text block) at pt; update_creation()
     * stretches it to the pointer; finish_creation() keeps it or, for a
     * click without a drag, takes it back. */
    void begin_creation(const pagemade::Point &pt);
    void update_creation(pagemade::Point pt, bool constrain);
    void finish_creation();

    /* ---- The pen tool ---------------------------------------------- */
    /* A path being drawn: its points so far on the page (page space), not
     * yet in the document. pen_commit() adds it as one undo step (two
     * points or more), closed or open; pen_cancel() drops it. */
    struct PenDraw {
        bool active = false;
        size_t page = 0;
        std::vector<pagemade::PathNode> nodes;
        bool dragging = false;           // the press that put the last point down
        pagemade::Point down;            // ... and where it was
        pagemade::Point hover;           // the pointer, for the rubber band
        double placed_at = -1.0;         // when the last point went down
    };
    /* Editing a selected path's points with the pen: what the drag holds. */
    /* Pull: Ctrl on a point, which a drag gives handles and a click
     * switches between corner and curve */
    enum class PenGrab { None, Node, In, Out, Pull };
    struct PenEdit {
        pagemade::ItemId item = 0;
        int node = -1;                   // the chosen point, or -1
        PenGrab grab = PenGrab::None;
        bool saved = false;              // the drag's undo step is pushed
    };
    bool pen_press(const pagemade::Point &pt, int modifiers);
    void pen_drag(const pagemade::Point &pt, bool shift);
    void pen_release();
    bool pen_key(int key);
    void pen_commit(bool close);
    void pen_cancel();
    /* The path the pen edits: the single selected path item. */
    pagemade::Item *pen_target();
    /* Which point or handle of `it` is under `pt` (page space). */
    PenGrab pen_grab_at(const pagemade::Item &it, const pagemade::Point &pt, int &node) const;
    void draw_pen(NVGcontext *ctx, float px, size_t page);

    /* A new frame of `asset` at print size, at the margin. Caller recorded
     * the undo step and added the asset. */
    /* A picture's frame: at the margin of the current page, or with its
     * top-left at `at` on `page`. */
    void place_frame(uint32_t asset, const pagemade::ImageMetadata &meta,
                     size_t page, const pagemade::Point *at = nullptr);
    /* The caption block under `picture` (on `page`), or 0 when captions
     * are off. Its story is one Caption paragraph of the picture's name. */
    pagemade::ItemId add_caption(size_t page, const pagemade::Item &picture);
    std::string caption_name(uint32_t asset) const;
    pagemade::ItemId caption_of(pagemade::ItemId frame) const;
    void refill_frame(pagemade::ItemId frame, uint32_t asset, const pagemade::ImageMetadata &meta);
    /* The frame a drop would refill: Ctrl held over a picture frame, with
     * a publication picture or a picture file in hand; else 0. */
    pagemade::ItemId drop_replace_target(const nanogui::DragEvent &e);
    /* The depth a new caption takes below its picture (gap included), or 0
     * when captions are off. */
    float caption_depth() const;
    /* Two lines of the Caption style: a caption block's height. */
    float caption_block_height() const;
    /* add_caption, whether or not Caption Placed Pictures is on. */
    pagemade::ItemId make_caption(size_t page, const pagemade::Item &picture);
    /* A column of `page`: its left edge and width. `x` picks the column it
     * falls in (the nearest one from a gutter or margin); null, the first. */
    void column_at(size_t page, const float *x, float &col_x, float &col_w) const;
    /* A picture of `aspect` (height over width) fitted to a column: as wide
     * as the column, or narrower and centered when that would be taller
     * than the page's live area. */
    void fit_column(size_t page, float col_x, float col_w, float aspect,
                    float &x, float &w, float &h) const;
    /* Keep a caption under its picture after the picture's frame changed size. */
    void fit_caption(pagemade::ItemId caption, const pagemade::Item &picture);
    /* Store the bytes (or a link), stamp the asset, one undo step, and
     * optionally place it. */
    bool commit_import(uint32_t id, const std::string &path, pagemade::ImageImport imported,
                       size_t page, bool place, const pagemade::Point *at, std::string *error);
    bool key_held(int modifiers, int mod, int key_left, int key_right) const;

    /* Picture loading: see "Picture loading" in composerview.cpp */
    struct LoadResult;
    pagemade::BackgroundWorker &loader();     // display views (reads, decodes)
    pagemade::BackgroundWorker &importer();   // Place and import reads
    void request_display(uint32_t id, int long_edge, bool shrink = false);
    /* A file placed before its header was read (place_image_file) */
    struct Probing {
        pagemade::ItemId item = 0;
        pagemade::ItemId caption = 0;    // its caption, which follows the resize
        bool column = false;             // fitted to the column at col_x, col_w
        float col_x = 0, col_w = 0;
        float w = 0, h = 0;              // the stand-in frame's size
        /* A replace: the frame stays, and the picture is refitted to it
         * when its real size is known, unless moved in the frame meanwhile */
        bool replace = false;
        pagemade::PlacedImage picture;
    };
    pagemade::ItemId m_last_caption = 0; // set by place_frame
    pagemade::Point m_context_pt;         // where the last right-click was
    pagemade::PageSetup m_shown_setup;    // the setup the pasteboard was laid out for
    pagemade::MasterId m_shown_master = 0; // ... and the master being edited then
    bool m_shown_linked = false;           // ... and whether Edit Master Here was on
    /* The document as it was when a master mode began (Revert) */
    pagemade::PageDoc m_mode_snapshot;
    bool m_mode_snapshot_valid = false;
    size_t m_mode_page = 0;
    pagemade::LayerId m_mode_layer = 0;
    pagemade::LayerId m_layer_before_linked = 0;
    /* A pointer double-click on a master copy: Edit Master Here */
    double m_copy_click_time = -1.0;
    /* A double-click on a path with the pointer: edit its points (pen) */
    double m_path_click_time = -1.0;
    pagemade::ItemId m_path_click = 0;
    pagemade::ItemId m_copy_click = 0;
    /* Dragging a margin guide of the master being edited */
    struct MarginDrag {
        bool active = false;
        int edge = 0;                    // 0 top, 1 bottom, 2 left, 3 right (on screen)
        size_t page = 0;
        bool saved = false;              // the undo step is taken
    } m_margin_drag;
    /* The margin edge (MarginDrag::edge) near a page point, or -1. */
    int margin_edge_at(const pagemade::Point &pt, size_t page) const;
    /* Edit Master Here: a thin amber outline on each of the master's items */
    void draw_linked_outlines(NVGcontext *ctx, float px, size_t page);
    void margin_drag_to(const pagemade::Point &pt);
    mutable pagemade::PageDoc m_publication;   // publication() while editing a master
    mutable uint64_t m_publication_version = 0;
    /* After a change to pages or masters: copies made again, stories recomposed. */
    void sync_masters();
    /* The topmost master copy under a page point (visible, layer unlocked). */
    pagemade::ItemId master_copy_at(const pagemade::Point &pt, size_t page) const;
    /* A picture frame a drop can fill: editable, or a master copy to override. */
    bool frame_fillable(const pagemade::Item &it) const;
    /* Override `frame` (and its group) when it is a master copy. */
    void override_for_edit(pagemade::ItemId frame);
    /* Replace with Paste: `target` shows picture `asset` (filling it), or
     * drawing `pv` (fitted inside it), as that kind. No undo step. */
    void refill_with_picture(pagemade::ItemId target, uint32_t asset, const pagemade::ImageMetadata &meta);
    void refill_with_drawing(pagemade::ItemId target, const pagemade::PlacedVector &pv);
    /* Bytes of an SVG or PDF (a picture alone in one comes out as that
     * picture) put into `target`. False, the document as it was. */
    bool replace_from_graphic_bytes(pagemade::ItemId target, std::vector<uint8_t> bytes,
                                    const std::string &name, const std::string &source, bool paste);
    bool replace_from_picture_bytes(pagemade::ItemId target, std::string bytes, const std::string &name);
    void replace_done(pagemade::ItemId target);
    pagemade::LayerId m_layer_before_master = 0;   // active layer before master editing
    size_t m_page_before_master = 0;               // ... and the page on screen
    void check_setup_change();            // tell on_setup_change when it differs
    /* Items copied (Cut, Copy): their stories with only the copied blocks
     * threaded, the pictures they show, and where they were. */
    struct ItemClip {
        std::vector<pagemade::Item> items;           // stacking order
        std::vector<pagemade::StoryEntry> stories;   // threads name copied ids
        std::vector<pagemade::ImageAsset> assets;
        struct VectorClip {
            pagemade::VectorAsset asset;
            std::shared_ptr<const std::vector<uint8_t>> bytes;
        };
        std::vector<VectorClip> vectors;
        pagemade::Bounds bounds;
        size_t page = 0;
        int pastes = 0;                              // each Ctrl+V steps further
    };
    ItemClip m_clip;
    void text_clipboard(int key);         // Cut, Copy or Paste of edited text
    bool m_last_column = false;          // ... and the column it fitted, if any
    float m_last_col_x = 0, m_last_col_w = 0;
    void finish_probe(uint32_t id, const pagemade::ImageImport &imported,
                      const std::function<void(const std::string &)> &done);
    void finish_display(uint32_t id, const std::string &path, LoadResult &r);
    void update_live_images();
    void drop_texture(uint32_t id);
    bool frame_on_screen(NVGcontext *ctx, const pagemade::DrawImage &im) const;
    /* Print size of a picture on `page`, shrunk to fit inside the margins. */
    void frame_size(const pagemade::ImageMetadata &meta, size_t page, float &w, float &h) const;
    /* The asset id a drag offers, 0 if none. */
    uint32_t dragged_asset(const nanogui::DragData &data) const;
    /* The layout template a drag offers, null if none. */
    std::shared_ptr<const pagemade::LayoutTemplate> dragged_layout(const nanogui::DragData &data) const;
    /* Where a drag would place its frame: the page under the pointer, the
     * top-left there (snapped), and the frame's size (0 while unknown) */
    void drop_target(const nanogui::DragData &data, pagemade::Point &at, size_t &page,
                     float &w, float &h) const;

    /* Drop GPU copies when the store is replaced. Called from draw(). */
    void sync_textures(NVGcontext *ctx);
    /* Display view for one placement. 0 draws the stand-in. */
    int texture_for(NVGcontext *ctx, const pagemade::DrawImage &im, float px);

    /* ---- Text tool ------------------------------------------------- */
    /* Lines whose alignment the toolbar edits: the caret line, the
     * selected lines, or the lines inside the selected text blocks. */
    struct AlignHit {
        size_t story = 0;             // index into the document's stories
        pagemade::TextPos a, b;       // half-open range in that story
    };
    void collect_align_hits(std::vector<AlignHit> &out) const;
    /* The selection's first character and its paragraph's base type. */
    bool selection_char_style(pagemade::CharStyle &cs, pagemade::CharStyle &base) const;
    /* (story index, paragraph index) for selected_paragraphs. */
    std::vector<std::pair<size_t, size_t>> selected_para_indices() const;

    pagemade::Story *edit_story();
    const pagemade::Story *edit_story() const;
    const pagemade::Composition *edit_comp() const;
    /* The caret position nearest a page point, in the edit story: the
     * frame under the point, else the story's nearest frame. */
    pagemade::TextPos text_pos_at(const pagemade::Point &pt) const;
    bool has_selection() const { return editing() && m_caret != m_anchor; }
    /* extend: keep the anchor where it is (grow/shrink the selection). */
    void place_caret(pagemade::TextPos p, bool extend);
    void after_edit();                    // recompose and redraw
    /* Typing past the end of a story's last block lengthens it, down to
     * the bottom margin (the page's foot when it already hangs past it) */
    void grow_to_fit(pagemade::StoryId story);
    /* True when something was erased. `compose` false leaves the layout to
     * the edit that follows (an insert or a split composes once). */
    bool delete_selection(bool compose = true);
    /* One story's layout, now; the others are untouched. */
    void recompose_story(pagemade::StoryId id);
    pagemade::Composition compose_entry(const pagemade::StoryEntry &s) const;
    void insert_string(const std::string &utf8, bool burst);
    bool m_smart_quotes = true;
    bool m_caption_pictures = false;
    bool m_fit_columns = false;
    void move_caret_key(int key, int modifiers);
    void toggle_style(int key);           // B bold, I italic, U underline

    const pagemade::FontLibrary *m_fonts;
    const pagemade::Hyphenator *m_hyphenator;
    pagemade::PageDoc m_doc;
    size_t m_page = 0;                    // the page being edited
    pagemade::PageView m_page_view = pagemade::PageView::One;
    bool m_pointer_down = false;          // a drag stays on the page it started
    size_t m_gesture_page = 0;
    mutable size_t m_point_page = 0;      // page page_point_from_local resolved
    std::vector<pagemade::Composition> m_comp;

    Tool m_tool = Tool::Pointer;
    pagemade::StoryId m_edit_story = 0;   // story with the text caret
    pagemade::TextPos m_caret, m_anchor;  // selection is [anchor, caret)
    float m_goal_x = -1.f;                // remembered x for up/down
    bool m_selecting = false;             // drag-selecting with the text tool
    double m_last_click = -1.0;
    int m_clicks = 0;
    pagemade::Point m_down_pt;            // page point of the last press

    std::vector<pagemade::ItemId> m_sel;
    Handle m_drag = Handle::None;         // what the current drag does
    pagemade::ItemId m_drag_target = 0;   // the item whose handle is dragged
    uint32_t m_drag_group = 0;            // ... or the group whose box corner is
    bool m_rotating = false;              // rotate-tool drag in progress
    bool m_marquee = false;               // marquee drag in progress
    bool m_marquee_add = false;           // Shift: add to the selection
    pagemade::Point m_marquee_end;
    bool m_creating = false;              // a drawing tool's drag in progress
    pagemade::ItemId m_created = 0;
    pagemade::PageDoc m_creation_saved;   // pre-drawing state, pushed if something is drawn
    PenDraw m_pen;
    PenEdit m_pen_edit;
    pagemade::Shape m_default_shape;      // fill and stroke for new shapes
    pagemade::CharStyle m_default_type;   // type for a new text block
    bool m_typing_on = false;             // caret: the next insert uses m_typing
    pagemade::CharStyle m_typing;
    bool m_snap = true;
    bool m_placing = false;               // a picked-up story follows the pointer
    pagemade::ItemId m_placement_parent = 0;
    pagemade::PageDoc m_placement_saved;  // pre-placement state, pushed on commit

    struct Snapshot {
        pagemade::PageDoc doc;
        uint64_t version;
    };
    /* Push a state as an undo step; the current state gets a new version. */
    void push_snapshot(pagemade::PageDoc doc, uint64_t version);
    void follow_page(uint32_t uid);
    void bump_version();
    std::deque<Snapshot> m_undo, m_redo;

    /* Story edit mode (begin_story_edit). Segments are the column's runs
     * of lines, one per frame the draft view composes into: a display line
     * sits at (line x + x, line y + shift). */
    struct StorySeg {
        size_t frame = 0;
        float  x = 0, shift = 0;
        float  top = 0, bottom = 0;      // display extent of its lines
        std::string label;               // the divider above it; empty: none
        bool   overset = false;
        float  width = 0;                // the frame's measure
    };
    bool m_story_mode = false;
    StoryView m_story_view = StoryView::Simple;
    pagemade::PageDoc m_story_saved;
    uint64_t m_story_saved_version = 0;
    size_t m_story_undo_base = 0;
    double m_story_layout_zoom = 1.0;
    nanogui::Array<double, 2> m_story_layout_pan;
    Tool m_story_tool = Tool::Pointer;
    std::vector<pagemade::ItemId> m_story_sel;
    pagemade::Composition m_story_comp;
    std::vector<StorySeg> m_story_segs;
    float m_story_w = 0, m_story_h = 0;  // the content's extent
    float m_story_view_w = 0;            // the viewport width Simple set to
    float m_story_overset_y = -1.f;      // Simple: where the overset begins
    std::string m_story_family = "Sans";
    float m_story_size = 12.f;
    bool m_story_follow = false;         // scroll the caret into view
    void layout_story_view();
    pagemade::Story simple_story(const pagemade::Story &s) const;
    pagemade::TextPos story_pos_at(const nanogui::Vector2f &local) const;
    const StorySeg *story_seg_of_line(size_t line) const;
    void draw_story_view(NVGcontext *ctx, float px);
    void follow_story_caret();
    void story_panel_relayout();
    bool story_mouse_button(int button, bool down, int modifiers);
    nanogui::Vector2f m_story_down{0.f, 0.f};
    uint64_t m_version = 0, m_clean_version = 0, m_next_version = 0;
    uint64_t m_creation_version = 0, m_placement_version = 0;
    bool m_burst_open = false;            // typing/deleting run in progress
    const void *m_merge_key = nullptr;    // set_undo_merge
    const void *m_merged_key = nullptr;   // key of the newest undo step
    uint64_t m_merged_version = 0;        // the version that step left
    /* The next change continues a spin run (joins the last undo step). */
    bool continues_run() const {
        return m_merge_key && m_merge_key == m_merged_key && m_version == m_merged_version;
    }
    /* A spin run's targets, fixed at its first step: with a text block
     * selected, a step can push text out of the block (or pull more in),
     * and the rest of the run must change the same text. */
    struct TypeRange { size_t story; pagemade::TextPos a, b; };
    std::vector<TypeRange> m_run_type;
    std::vector<std::pair<size_t, size_t>> m_run_paras;
    bool m_gesture_saved = false;         // drag pushed its snapshot
    double m_press_time = 0.0;            // when the drag's button went down
    pagemade::Point m_drag_start;         // page point at press
    std::vector<pagemade::Item> m_drag_items;   // the selected items at press
    pagemade::Bounds m_drag_bounds;       // their page bounds at press

    bool m_show_baselines = false;
    bool m_show_loose_tight = false;
    bool m_strict_loose_tight = false;
    bool m_show_guides = true;
    bool m_preview = false;
    bool m_print_view = false;
    std::string m_print_label;
    bool m_pan_drag = false;             // Preview: a left drag pans the view
    float page_gap() const;              // between pages; wider in Print View
    float sheet_margin() const;          // Print View: the sheet past the trim
    void draw_print_sheets(NVGcontext *ctx, float px, const std::vector<pagemade::PageSlot> &slots,
                           const nanogui::Vector2f &o, bool marks);
    void draw_preview_mask(NVGcontext *ctx, float px, const std::vector<pagemade::PageSlot> &slots,
                           const nanogui::Vector2f &o);
    GuideDrag m_guide_drag;
    bool m_lock_guides = false;

    pagemade::ImageStore *m_images = nullptr;
    pagemade::VectorStore *m_vectors = nullptr;
    /* The system clipboard as it was when items were copied. Paste places an
     * SVG from the clipboard only when those bytes have changed since, so a
     * copy inside the publication is not replaced by a stale SVG. */
    std::string m_cb_at_copy;
    /* One list of the clipboard's formats serves a burst of questions */
    const std::vector<std::string> &clipboard_types_cached() const;
    mutable std::vector<std::string> m_cb_types;
    mutable double m_cb_cache_time = -1e9;
    bool m_item_paste = false;
    /* Cleared in the destructor so a load still in flight does not touch
     * the view after it is gone; m_doc_epoch drops one meant for a
     * document that has since been replaced. */
    struct LoadGate { std::atomic<bool> open{true}; };
    std::shared_ptr<LoadGate> m_load_gate = std::make_shared<LoadGate>();
    std::unique_ptr<pagemade::BackgroundWorker> m_loader, m_importer;
    uint64_t m_doc_epoch = 0;
    std::map<uint32_t, int> m_load_want;      // display edge asked for, per picture
    /* Pictures that couldn't be read: drawn as missing, and read again in
     * the background after `retry_at` (glfwGetTime), the wait doubling to
     * five minutes, so a share that comes back or a file that is fixed
     * shows up. Placing, replacing or reloading it clears this at once. */
    struct LoadFailure { double retry_at = 0, wait = 15.0; };
    std::map<uint32_t, LoadFailure> m_load_failed;
    void note_load_failed(uint32_t id);
    /* A preview more than one size step above what the screen wants is
     * read again smaller once the zoom has settled (a second unchanged). */
    double m_zoom_seen = 0, m_zoom_changed = 0;
    bool m_settle_redraw = false;          // a redraw is booked for when it settles
    void book_settle_redraw();
    bool zoom_settled() const;
    std::map<uint32_t, Probing> m_probing;    // placed, header still being read
    std::set<uint32_t> m_live, m_live_frame;  // on screen: last draw, this draw
    std::map<uint32_t, uint64_t> m_last_live; // draw tick each was last on screen
    uint64_t m_live_tick = 0;
    size_t m_image_budget = (size_t) 512 << 20;

    /* A drag over the view: where it would land, and the frame's size (0
     * while unknown: files are only probed on drop) */
    bool m_drop_hover = false;
    pagemade::ItemId m_drop_replace = 0;  // the frame a Ctrl-drop would refill
    std::shared_ptr<const pagemade::LayoutTemplate> m_drop_layout;   // a layout in hand
    pagemade::MasterId m_drop_master = 0;        // a master in hand (0: none) ...
    bool m_drop_master_none = false;             // ... or [None]
    std::vector<size_t> m_drop_master_pages;     // ... and the pages it would go on
    bool dragged_master(const nanogui::DragData &data, pagemade::MasterId &id) const;
    std::vector<size_t> master_drop_pages(int modifiers) const;
    size_t m_drop_page = 0;
    pagemade::Point m_drop_at;
    float m_drop_w = 0.f, m_drop_h = 0.f;
    /* Screen copies of display views. Freed when the store's generation
     * changes, not from the destructor: the screen may already be gone. */
    struct Tex { int id = 0; int w = 0, h = 0; uint64_t version = 0; };
    std::map<uint32_t, Tex> m_tex;
    /* SVG pictures carried in the draw list, keyed by DrawImage::bytes_key.
     * `version` is the long edge asked for. */
    std::map<uint64_t, Tex> m_inline_tex;
    /* Decoded off the UI thread, waiting for the next draw to upload */
    struct InlinePixels { int edge = 0, w = 0, h = 0; std::vector<uint8_t> rgba; };
    std::map<uint64_t, InlinePixels> m_inline_ready;
    std::map<uint64_t, int> m_inline_want;        // the edge asked for, per picture
    uint64_t m_tex_gen = 0;
};
