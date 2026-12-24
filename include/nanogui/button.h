/*
    NanoGUI was developed by Wenzel Jakob <wenzel.jakob@epfl.ch>.
    The widget drawing code is based on the NanoVG demo application
    by Mikko Mononen.

    All rights reserved. Use of this source code is governed by a
    BSD-style license that can be found in the LICENSE.txt file.
*/
/**
 * \file nanogui/button.h
 *
 * \brief Defines the [Normal/Toggle/Radio/Popup] \ref nanogui::Button widget.
 */

#pragma once

#include <nanogui/widget.h>

NAMESPACE_BEGIN(nanogui)
/**
 * \class Button button.h nanogui/button.h
 *
 * \brief [Normal/Toggle/Radio/Popup] Button widget.
 */
    class NANOGUI_EXPORT Button : public WidgetCRTP<Button> {
    public:
        /// Flags to specify the button behavior (can be combined with binary OR)
        enum Flags {
            NormalButton = (1 << 0), ///< A normal button.
            RadioButton = (1 << 1), ///< A radio button.
            ToggleButton = (1 << 2), ///< A toggle button.
            PopupButton = (1 << 3), ///< A popup button.
            MenuButton = (1 << 4)  ///< A menu button.
        };

        /// The available icon positions.
        enum class IconPosition {
            Left,         ///< Button icon on the far left.
            LeftCentered, ///< Button icon on the left, centered (depends on caption text length).
            RightCentered,///< Button icon on the right, centered (depends on caption text length).
            Right         ///< Button icon on the far right.
        };

        /**
         * \brief Creates a button attached to the specified parent.
         *
         * \param parent
         *     The \ref nanogui::Widget this Button will be attached to.
         *
         * \param caption
         *     The name of the button (default ``"Untitled"``).
         *
         * \param icon
         *     The icon to display with this Button.  See \ref nanogui::Button::mIcon.
         */
        Button(Widget* parent, const std::string& caption = "Untitled", int icon = 0);

        /// Returns the caption of this Button.
        const std::string& caption() const { return m_caption; }

        /// Sets the caption of this Button.
        /* Visual setters mark cached ancestors' display lists stale, as
         * Label::set_caption does: a Dropdown's new caption inside a cached
         * container otherwise showed only once the pointer moved over it. */
        void set_caption(const std::string& caption) {
            if (m_caption == caption) return;
            m_caption = caption;
            propagate_cache_dirty();
        }

        /// Returns the background color of this Button.
        const Color& background_color() const { return m_background_color; }
        /// Sets the background color of this Button.
        void set_background_color(const Color& background_color) {
            if (m_background_color == background_color) return;
            m_background_color = background_color;
            propagate_cache_dirty();
        }

        /// Returns the transparency boolean
        const bool& transparent() const { return m_make_transparent; }
        /// Sets the transprency boolean. used to override the unfocused color with the window fill.
        void set_transparent(const bool& make_transparent) {
            if (m_make_transparent == make_transparent) return;
            m_make_transparent = make_transparent;
            propagate_cache_dirty();
        }

        /// Returns the text color of the caption of this Button.
        const Color& text_color() const { return m_text_color; }
        /// Sets the text color of the caption of this Button.
        void set_text_color(const Color& text_color) {
            if (m_text_color == text_color) return;
            m_text_color = text_color;
            propagate_cache_dirty();
        }

        /// Returns the icon of this Button.  See \ref nanogui::Button::m_icon.
        int icon() const { return m_icon; }
        /// Sets the icon of this Button.  See \ref nanogui::Button::m_icon.
        void set_icon(int icon) {
            if (m_icon == icon) return;
            m_icon = icon;
            propagate_cache_dirty();
        }

        /// The current flags of this Button (see \ref nanogui::Button::Flags for options).
        int flags() const { return m_flags; }
        /// Sets the flags of this Button (see \ref nanogui::Button::Flags for options).
        void set_flags(int button_flags) { m_flags = button_flags; }

        /// The position of the icon for this Button.
        IconPosition icon_position() const { return m_icon_position; }
        /// Sets the position of the icon for this Button.
        void set_icon_position(IconPosition icon_position) {
            if (m_icon_position == icon_position) return;
            m_icon_position = icon_position;
            propagate_cache_dirty();
        }

        /// Whether or not this Button is currently pushed.
        bool pushed() const { return m_pushed; }
        /// Sets whether or not this Button is currently pushed.
        virtual void set_pushed(bool pushed) {
            if (m_pushed == pushed) return;
            m_pushed = pushed;
            propagate_cache_dirty();
        }

        /// Return the push callback (for any type of button)
        std::function<void()> callback() const { return m_callback; }
        /// Set the push callback (for any type of button).
        void set_callback(const std::function<void()>& callback) { m_callback = callback; }

        /// Return the change callback (for toggle buttons)
        std::function<void(bool)> change_callback() const { return m_change_callback; }
        /// Set the change callback (for toggle buttons).
        void set_change_callback(const std::function<void(bool)>& callback) { m_change_callback = callback; }

        /// Return the button group (for radio buttons)
        const std::vector<Button*>& button_group() const { return m_button_group; }
        /// Set the button group (for radio buttons)
        void set_button_group(const std::vector<Button*>& button_group) { m_button_group = button_group; }

        /// The preferred size of this Button.
        virtual Vector2i preferred_size(NVGcontext* ctx) const override;
        /// The callback that is called when any type of mouse or keyboard event is issued to this Button.
        virtual bool mouse_enter_event(const Vector2i& p, bool enter) override;
        virtual bool mouse_button_event(const Vector2i& p, int button, bool down, int modifiers) override;
		virtual bool keyboard_event(int key, int scancode, int action, int modifiers) override;
        /// Responsible for drawing the Button.
        virtual void draw(NVGcontext* ctx) override;
    protected:
		bool handle_event(bool active, bool contains_point);
        /// The caption of this Button.
        std::string m_caption;

        /**
         * \brief The icon of this Button (``0`` means no icon).
         *
         * \rst
         * The icon to display with this Button.  If not ``0``, may either be a
         * picture icon, or one of the icons enumerated in
         * :ref:`file_nanogui_entypo.h`.  The kind of icon (image or Entypo)
         * is determined by the functions :func:`nanogui::nvgIsImageIcon` and its
         * reciprocal counterpart :func:`nanogui::nvgIsFontIcon`.
         * \endrst
         */
        int m_icon;

        /// The position to draw the icon at.
        IconPosition m_icon_position;

        /// Whether or not this Button is currently pushed.
        bool m_pushed;

        /// Whether the mouse/key press that started the current click is
        /// still down.  Tracked separately from m_pushed because a
        /// ToggleButton flips m_pushed immediately on press (for visual
        /// feedback while held) -- gating the release/callback on m_pushed
        /// would then silently skip the callback every other click.
        bool m_pressed = false;

        /// Memoized preferred_size() text measurement (see TextSizeCache).
        mutable TextSizeCache m_size_cache;

        /// The current flags of this button (see \ref nanogui::Button::Flags for options).
        int m_flags;

        /// The background color of this Button.
        Color m_background_color;

        /// override button color with the window fill
        bool m_make_transparent;

        /// The color of the caption text of this Button.
        Color m_text_color;

        /// The callback issued for all types of buttons.
        std::function<void()> m_callback;

        /// The callback issued for toggle buttons.
        std::function<void(bool)> m_change_callback;

        /// The button group for radio buttons.
        std::vector<Button*> m_button_group;
};

NAMESPACE_END(nanogui)
