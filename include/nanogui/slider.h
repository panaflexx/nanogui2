/*
    nanogui/slider.h -- Fractional slider widget with mouse control

    NanoGUI was developed by Wenzel Jakob <wenzel.jakob@epfl.ch>.
    The widget drawing code is based on the NanoVG demo application
    by Mikko Mononen.

    All rights reserved. Use of this source code is governed by a
    BSD-style license that can be found in the LICENSE.txt file.
*/
/** \file */

#pragma once

#include <nanogui/widget.h>

NAMESPACE_BEGIN(nanogui)

/**
 * \class Slider slider.h nanogui/slider.h
 *
 * \brief Fractional slider widget with mouse and keyboard control.
 *
 * Keyboard (once focused by a click): Left/Down and Right/Up step, Page
 * Down/Up move a tenth of the range, Home/End go to the ends.  Each key
 * fires the callback and then the final callback.
 */
class NANOGUI_EXPORT Slider : public WidgetCRTP<Slider> {
public:
    Slider(Widget *parent);

    float value() const { return m_value; }
    void set_value(float value) { m_value = value; }

    const Color &highlight_color() const { return m_highlight_color; }
    void set_highlight_color(const Color &highlight_color) { m_highlight_color = highlight_color; }

    std::pair<float, float> range() const { return m_range; }
    void set_range(std::pair<float, float> range) { m_range = range; }

    std::pair<float, float> highlighted_range() const { return m_highlighted_range; }
    void set_highlighted_range(std::pair<float, float> highlighted_range) { m_highlighted_range = highlighted_range; }

    std::function<void(float)> callback() const { return m_callback; }
    void set_callback(const std::function<void(float)> &callback) { m_callback = callback; }

    std::function<void(float)> final_callback() const { return m_final_callback; }
    void set_final_callback(const std::function<void(float)> &callback) { m_final_callback = callback; }

    /// Snap values to multiples of \p step from the range start (0 = continuous).
    void set_step(float step) { m_step = step; }
    float step() const { return m_step; }
    /// Distance one arrow key moves; 0 (the default) uses the step, or a
    /// hundredth of the range when there is no step.
    void set_key_step(float step) { m_key_step = step; }
    float key_step() const { return m_key_step; }

    virtual Vector2i preferred_size(NVGcontext *ctx) const override;
    virtual bool mouse_drag_event(const Vector2i &p, const Vector2i &rel, int button, int modifiers) override;
    virtual bool mouse_button_event(const Vector2i &p, int button, bool down, int modifiers) override;
    virtual bool keyboard_event(int key, int scancode, int action, int modifiers) override;
    virtual bool focus_event(bool focused) override;
    virtual void draw(NVGcontext* ctx) override;

protected:
    /// Clamp and snap \p v, store it and fire the callback if it changed.
    /// Returns whether it changed.
    bool update_value(float v);
    float value_at(const Vector2i &p) const;
    float m_step = 0.0f;
    float m_key_step = 0.0f;
    float m_value;
    std::function<void(float)> m_callback;
    std::function<void(float)> m_final_callback;
    std::pair<float, float> m_range;
    std::pair<float, float> m_highlighted_range;
    Color m_highlight_color;
};

NAMESPACE_END(nanogui)
