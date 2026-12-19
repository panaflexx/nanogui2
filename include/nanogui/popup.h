/*
    nanogui/popup.h -- Simple popup widget which is attached to another given
    window (can be nested)

    NanoGUI was developed by Wenzel Jakob <wenzel.jakob@epfl.ch>.
    The widget drawing code is based on the NanoVG demo application
    by Mikko Mononen.

    All rights reserved. Use of this source code is governed by a
    BSD-style license that can be found in the LICENSE.txt file.
*/
/** \file */

#pragma once

#include <nanogui/window.h>

NAMESPACE_BEGIN(nanogui)

/**
 * \class Popup popup.h nanogui/popup.h
 *
 * \brief Popup window for combo boxes, popup buttons, nested dialogs etc.
 *
 * Usually the Popup instance is constructed by another widget (e.g. \ref PopupButton)
 * and does not need to be created by hand.
 */
    class NANOGUI_EXPORT Popup : public Window {
    friend class PopupButton;
    public:
        enum Side { Left = 0, Right, Bottom };

        /// Create a new popup parented to a screen (first argument) and a parent window (if applicable)
        Popup(Widget* parent, Window* parent_window = nullptr, PopupButton* parent_button = nullptr);
        ~Popup() override;

        /// The anchor window is being destroyed. Hide every popup that still
        /// points at it so the next draw does not follow a dead pointer.
        static void detach_anchored_to(Window *anchor);

        /// Popups are highly interactive; keep display-list caching off even if a layout is set.
        Widget& set_layout(Layout* layout) override {
            Widget::set_layout(layout);
            set_cached(false);
            return *this;
        }

        /// Return the anchor position in the parent window; the placement of the popup is relative to it
        void set_anchor_pos(const Vector2i& anchor_pos) { m_anchor_pos = anchor_pos; }
        /// Set the anchor position in the parent window; the placement of the popup is relative to it
        const Vector2i& anchor_pos() const { return m_anchor_pos; }

        /// Set the anchor height; this determines the vertical shift relative to the anchor position
        void set_anchor_offset(int anchor_offset) { m_anchor_offset = anchor_offset; }
        /// Return the anchor height; this determines the vertical shift relative to the anchor position
        int anchor_offset() const { return m_anchor_offset; }

        /// Set the anchor width
        void set_anchor_size(int anchor_size) { m_anchor_size = anchor_size; }
        /// Return the anchor width
        int anchor_size() const { return m_anchor_size; }

        /// Return the parent button of the popup
        PopupButton* parent_button() { return m_parent_button; }
        /// Return the parent button of the popup
        const PopupButton* parent_button() const { return m_parent_button; }

        /// Return the parent window of the popup
        Window* parent_window() { return m_parent_window; }
        /// Return the parent window of the popup
        const Window* parent_window() const { return m_parent_window; }
        /// Anchor to another window: the button that opens it moved there
        /// (a tool panel dragged into another tab window). A popup whose
        /// window is gone never shows again otherwise.
        void set_parent_window(Window *window) { m_parent_window = window; }

        /// Invoke the associated layout generator to properly place child widgets, if any
        virtual void perform_layout(NVGcontext* ctx) override;

        /// Draw the popup window
        virtual void draw(NVGcontext* ctx) override;
        /// For a PopupButton's popup: Escape closes it and gives focus back to
        /// the button; Down (with the popup itself focused) moves into it.
        virtual bool keyboard_event(int key, int scancode, int action, int modifiers) override;
    protected:
        // make these thwo protected in order to force the user to access them from the parent popupButton only.
        /// Set the side of the parent window at which popup will appear
        void set_side(Side popup_side) { m_side = popup_side; }
        /// Return the side of the parent window at which popup will appear
        Side side() const { return m_side; }


        /// Internal helper function to maintain nested window position values
        virtual void refresh_relative_placement() override;

    protected:
        Window* m_parent_window;
        PopupButton* m_parent_button;
        Vector2i m_anchor_pos;
        int m_anchor_offset, m_anchor_size;
        Side m_side;
};

NAMESPACE_END(nanogui)
