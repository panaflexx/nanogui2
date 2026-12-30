/*
    src/textbox.cpp -- Fancy text box with builtin regular
    expression-based validation

    The text box widget was contributed by Christian Schueller.

    NanoGUI was developed by Wenzel Jakob <wenzel.jakob@epfl.ch>.
    The widget drawing code is based on the NanoVG demo application
    by Mikko Mononen.

    All rights reserved. Use of this source code is governed by a
    BSD-style license that can be found in the LICENSE.txt file.
*/

#include <nanogui/window.h>
#include <nanogui/screen.h>
#include <nanogui/textbox.h>
#include <nanogui/opengl.h>
#include <nanogui/theme.h>
#include <regex>
#include <iostream>
#include <algorithm>

NAMESPACE_BEGIN(nanogui)

TextBox::TextBox(Widget *parent, const std::string &value,
                 const std::string &placeholder)
    : WidgetCRTP<TextBox>(parent),
      m_editable(true),
      m_spinnable(false),
      m_committed(true),
      m_password_mode(false),
      m_value(value),
      m_default_value(""),
      m_alignment(Alignment::Left),
      m_units(""),
      m_format(""),
      m_units_image(-1),
      m_valid_format(true),
      m_value_temp(value),
      m_placeholder(placeholder),
      m_cursor_pos(kNoCursor),
      m_selection_pos(kNoCursor),
      m_mouse_pos(Vector2i(-1,-1)),
      m_mouse_down_pos(Vector2i(-1,-1)),
      m_mouse_drag_pos(Vector2i(-1,-1)),
      m_mouse_down_modifier(0),
      m_text_offset(0),
      m_last_click(0) {
    if (m_theme) m_font_size = m_theme->m_text_box_font_size;
    m_icon_extra_scale = .8f;
    set_cursor(Cursor::IBeam);
}

void TextBox::set_editable(bool editable) {
    m_editable = editable;
    set_cursor(editable ? Cursor::IBeam : Cursor::Arrow);
}

void TextBox::set_theme(Theme *theme) {
    Widget::set_theme(theme);
    if (m_theme)
        m_font_size = m_theme->m_text_box_font_size;
}

Vector2i TextBox::preferred_size(NVGcontext *ctx) const {
    int control_h = m_theme ? m_theme->m_control_height : (int)(font_size() * 1.8f);
    int pad_x     = m_theme ? m_theme->m_control_padding_x : 10;

    // Height: honor an explicit min height (e.g. fixed_size), else theme control height.
    if (m_min_size.y() > 0)
        control_h = std::max(control_h, m_min_size.y());

    const std::string measured_value = m_password_mode
        ? std::string(m_value.size(), '*') : m_value;

    // Every input below feeds the measured result, so all of them are in the key.
    TextSizeCache::Key key{measured_value + '\x1f' + m_placeholder + '\x1f' + m_units,
                           font_size(), m_units_image, m_theme.get(),
                           m_theme ? m_theme->generation() : 0,
                           m_spinnable ? 1 : 0, m_min_size};
    if (m_size_cache.hit(key))
        return m_size_cache.size;

    nvgFontSize(ctx, font_size());
    nvgFontFace(ctx, "sans");

    float uw = 0;
    if (m_units_image > 0) {
        int w, h;
        nvgImageSize(ctx, m_units_image, &w, &h);
        float uh = control_h * 0.4f;
        uw = w * uh / h;
    } else if (!m_units.empty()) {
        uw = nvgTextBounds(ctx, 0, 0, m_units.c_str(), nullptr, nullptr);
    }
    float sw = m_spinnable ? 14.f : 0.f;

    float ts = nvgTextBounds(ctx, 0, 0, measured_value.c_str(), nullptr, nullptr);
    if (!m_placeholder.empty()) {
        float ps = nvgTextBounds(ctx, 0, 0, m_placeholder.c_str(), nullptr, nullptr);
        ts = std::max(ts, ps);
    }

    int content_w = (int)(ts + uw + sw) + pad_x * 2;
    int width = content_w;
    if (m_min_size.x() > 0) {
        // Explicit min/fixed width: do not force the theme field floor on top.
        width = std::max(content_w, m_min_size.x());
    } else if (m_theme) {
        // Unconstrained fields get a usable empty-field floor (forms, etc.).
        width = std::max(content_w, m_theme->m_control_min_width);
    }
    return m_size_cache.store(key, Vector2i(width, control_h));
}

void TextBox::draw(NVGcontext* ctx) {
    Widget::draw(ctx);

    Color bg_top = m_theme ? m_theme->m_text_box_bg_top : Color(255, 32);
    Color bg_bot = m_theme ? m_theme->m_text_box_bg_bot : Color(32, 32);
    Color fg_top = m_theme ? m_theme->m_text_box_focused_bg_top : Color(150, 32);
    Color fg_bot = m_theme ? m_theme->m_text_box_focused_bg_bot : Color(32, 32);

    float fx = m_pos.x() + 0.5f, fy = m_pos.y() + 0.5f;
    float fw = m_size.x() - 1.f, fh = m_size.y() - 1.f;
    float cr = std::min(8.f, fh * 0.5f);

    NVGpaint bg = nvgLinearGradient(ctx, fx, fy, fx, fy + fh, bg_top, bg_bot);
    NVGpaint fg1 = nvgLinearGradient(ctx, fx, fy, fx, fy + fh, fg_top, fg_bot);
    NVGpaint fg2 = nvgLinearGradient(ctx, fx, fy, fx, fy + fh,
        nvgRGBA(255, 59, 48, 80), nvgRGBA(255, 59, 48, 40));

    nvgBeginPath(ctx);
    nvgRoundedRect(ctx, fx, fy, fw, fh, cr);

    if (m_editable && focused())
        m_valid_format ? nvgFillPaint(ctx, fg1) : nvgFillPaint(ctx, fg2);
    else if (m_spinnable && m_mouse_down_pos.x() != -1)
        nvgFillPaint(ctx, fg1);
    else
        nvgFillPaint(ctx, bg);
    nvgFill(ctx);

    // Glass hairline
    nvgBeginPath(ctx);
    nvgRoundedRect(ctx, fx, fy, fw, fh, cr);
    nvgStrokeWidth(ctx, 1.f);
    nvgStrokeColor(ctx, m_theme ? m_theme->m_glass_border : Color(255, 40));
    nvgStroke(ctx);
    nvgBeginPath(ctx);
    nvgRoundedRect(ctx, fx + 0.5f, fy + 0.5f, fw - 1.f, fh - 1.f, std::max(0.f, cr - 0.5f));
    nvgStrokeWidth(ctx, 0.5f);
    nvgStrokeColor(ctx, m_theme ? m_theme->m_border_dark : Color(0, 40));
    nvgStroke(ctx);

    // macOS focus ring when editing
    if (m_editable && focused() && m_valid_format && m_theme && visible_recursive())
        m_theme->draw_focus_ring(ctx, fx, fy, fw, fh, cr);

    nvgFontSize(ctx, font_size());
    nvgFontFace(ctx, "sans");
    Vector2i draw_pos(m_pos.x(), m_pos.y() + m_size.y() * 0.5f + 1);

    float x_spacing = m_size.y() * 0.3f;

    float unit_width = 0;

    if (m_units_image > 0) {
        int w, h;
        nvgImageSize(ctx, m_units_image, &w, &h);
        float unit_height = m_size.y() * 0.4f;
        unit_width = w * unit_height / h;
        NVGpaint img_paint = nvgImagePattern(
            ctx, m_pos.x() + m_size.x() - x_spacing - unit_width,
            draw_pos.y() - unit_height * 0.5f, unit_width, unit_height, 0,
            m_units_image, m_enabled ? 0.7f : 0.35f);
        nvgBeginPath(ctx);
        nvgRect(ctx, m_pos.x() + m_size.x() - x_spacing - unit_width,
                draw_pos.y() - unit_height * 0.5f, unit_width, unit_height);
        nvgFillPaint(ctx, img_paint);
        nvgFill(ctx);
        unit_width += 2;
    } else if (!m_units.empty()) {
        unit_width = nvgTextBounds(ctx, 0, 0, m_units.c_str(), nullptr, nullptr);
        /* Muted, from the theme: a fixed translucent white vanished on
           light themes. */
        Color units_color = m_theme->m_disabled_text_color;
        if (!m_enabled)
            units_color.a() *= 0.5f;
        nvgFillColor(ctx, units_color);
        nvgTextAlign(ctx, NVG_ALIGN_RIGHT | NVG_ALIGN_MIDDLE);
        nvgText(ctx, m_pos.x() + m_size.x() - x_spacing, draw_pos.y(),
                m_units.c_str(), nullptr);
        unit_width += 2;
    }

    float spin_arrows_width = 0.f;

    if (m_spinnable && !focused()) {
        spin_arrows_width = 14.f;

        nvgFontFace(ctx, "icons");
        nvgFontSize(ctx, ((m_font_size < 0) ? m_theme->m_button_font_size : m_font_size) * icon_scale());

        bool spinning = m_mouse_down_pos.x() != -1;

        /* up button */ {
            bool hover = m_mouse_focus && spin_area(m_mouse_pos) == SpinArea::Top;
            nvgFillColor(ctx, (m_enabled && (hover || spinning)) ? m_theme->m_text_color : m_theme->m_disabled_text_color);
            auto icon = utf8(m_theme->m_text_box_up_icon);
            nvgTextAlign(ctx, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
            Vector2f icon_pos(m_pos.x() + 4.f,
                             m_pos.y() + m_size.y()/2.f - x_spacing/2.f);
            nvgText(ctx, icon_pos.x(), icon_pos.y(), icon.data(), nullptr);
        }

        /* down button */ {
            bool hover = m_mouse_focus && spin_area(m_mouse_pos) == SpinArea::Bottom;
            nvgFillColor(ctx, (m_enabled && (hover || spinning)) ? m_theme->m_text_color : m_theme->m_disabled_text_color);
            auto icon = utf8(m_theme->m_text_box_down_icon);
            nvgTextAlign(ctx, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
            Vector2f icon_pos(m_pos.x() + 4.f,
                             m_pos.y() + m_size.y()/2.f + x_spacing/2.f + 1.5f);
            nvgText(ctx, icon_pos.x(), icon_pos.y(), icon.data(), nullptr);
        }

        nvgFontSize(ctx, font_size());
        nvgFontFace(ctx, "sans");
    }

    switch (m_alignment) {
        case Alignment::Left:
            nvgTextAlign(ctx, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
            draw_pos.x() += x_spacing + spin_arrows_width;
            break;
        case Alignment::Right:
            nvgTextAlign(ctx, NVG_ALIGN_RIGHT | NVG_ALIGN_MIDDLE);
            draw_pos.x() += m_size.x() - unit_width - x_spacing;
            break;
        case Alignment::Center:
            nvgTextAlign(ctx, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
            draw_pos.x() += m_size.x() * 0.5f;
            break;
    }

    nvgFontSize(ctx, font_size());
    Color text_color = m_enabled && (!m_committed || !m_value.empty()) ?
        m_theme->m_text_color :
        m_theme->m_disabled_text_color;
    nvgFillColor(ctx, text_color);

    // clip visible text area
    float clip_x = m_pos.x() + x_spacing + spin_arrows_width - 1.0f;
    float clip_y = m_pos.y() + 1.0f;
    float clip_width = m_size.x() - unit_width - spin_arrows_width - 2 * x_spacing + 2.0f;
    float clip_height = m_size.y() - 3.0f;

    nvgSave(ctx);
    nvgIntersectScissor(ctx, clip_x, clip_y, clip_width, clip_height);

    Vector2i old_draw_pos(draw_pos);
    draw_pos.x() += m_text_offset;

    const std::string display_value = m_password_mode
        ? std::string(m_value.size(), '*') : m_value;
    const std::string display_temp = m_password_mode
        ? std::string(m_value_temp.size(), '*') : m_value_temp;

    if (m_committed) {
        nvgText(ctx, draw_pos.x(), draw_pos.y(), display_value.empty() ? m_placeholder.c_str() : display_value.c_str(), nullptr);
    } else {
        const int max_glyphs = 1024;
        NVGglyphPosition glyphs[max_glyphs];
        float text_bound[4];
        nvgTextBounds(ctx, draw_pos.x(), draw_pos.y(), display_temp.c_str(),
                      nullptr, text_bound);
        float lineh = text_bound[3] - text_bound[1];

        // find cursor positions
        int nglyphs =
            nvgTextGlyphPositions(ctx, draw_pos.x(), draw_pos.y(),
                                  display_temp.c_str(), nullptr, glyphs, max_glyphs);
        update_cursor(ctx, text_bound[2], glyphs, nglyphs);

        // compute text offset
        int prev_cpos = m_cursor_pos > 0 ? m_cursor_pos - 1 : 0;
        int next_cpos = m_cursor_pos < nglyphs ? m_cursor_pos + 1 : nglyphs;
        float prev_cx = cursor_index_to_position(prev_cpos, text_bound[2], glyphs, nglyphs);
        float next_cx = cursor_index_to_position(next_cpos, text_bound[2], glyphs, nglyphs);

        if (next_cx > clip_x + clip_width)
            m_text_offset -= next_cx - (clip_x + clip_width) + 1;
        if (prev_cx < clip_x)
            m_text_offset += clip_x - prev_cx + 1;

        draw_pos.x() = old_draw_pos.x() + m_text_offset;

        nvgTextBounds(ctx, draw_pos.x(), draw_pos.y(), display_temp.c_str(),
                      nullptr, text_bound);

        // recompute cursor positions
        nglyphs = nvgTextGlyphPositions(ctx, draw_pos.x(), draw_pos.y(),
                display_temp.c_str(), nullptr, glyphs, max_glyphs);

        // draw selection behind text so selected characters remain crisp
        if (m_cursor_pos > kNoCursor && m_selection_pos > kNoCursor) {
            float caretx = cursor_index_to_position(m_cursor_pos, text_bound[2],
                                                glyphs, nglyphs);
            float selx = cursor_index_to_position(m_selection_pos, text_bound[2],
                                              glyphs, nglyphs);

            if (caretx > selx)
                std::swap(caretx, selx);

            nvgBeginPath(ctx);
            nvgFillColor(ctx, m_theme ? m_theme->m_text_selection_color
                                      : Color(0, 122, 255, 90));
            nvgRoundedRect(ctx, caretx, draw_pos.y() - lineh * 0.5f, selx - caretx,
                           lineh, 2.0f);
            nvgFill(ctx);
        }

        // draw text with offset
        nvgFillColor(ctx, text_color);
        nvgText(ctx, draw_pos.x(), draw_pos.y(), display_temp.c_str(), nullptr);

        if (m_cursor_pos > kNoCursor) {
            float caretx = cursor_index_to_position(m_cursor_pos, text_bound[2], glyphs, nglyphs);

            // draw cursor
            nvgBeginPath(ctx);
            nvgMoveTo(ctx, caretx, draw_pos.y() - lineh * 0.5f);
            nvgLineTo(ctx, caretx, draw_pos.y() + lineh * 0.5f);
            nvgStrokeColor(ctx, m_theme ? m_theme->m_text_caret_color
                                        : Color(0, 122, 255, 255));
            nvgStrokeWidth(ctx, 1.5f);
            nvgStroke(ctx);
        }
    }
    nvgRestore(ctx);
}

bool TextBox::mouse_enter_event(const Vector2i &p, bool enter) {
    Widget::mouse_enter_event(p, enter);
    return true;
}

bool TextBox::mouse_button_event(const Vector2i &p, int button, bool down,
                                 int modifiers) {

    if (button == GLFW_MOUSE_BUTTON_1 && down && !m_focused) {
        if (!m_spinnable || spin_area(p) == SpinArea::None) /* not on scrolling arrows */
            request_focus();
    }

    if (m_editable && focused()) {
        if (down) {
            m_mouse_down_pos = p;
            m_mouse_down_modifier = modifiers;

            double time = glfwGetTime();
            if (time - m_last_click < 0.25) {
                /* Double-click: select all text */
                m_selection_pos = 0;
                m_cursor_pos = (int) m_value_temp.size();
                m_mouse_down_pos = Vector2i(-1, -1);
            }
            m_last_click = time;
        } else {
            /* Keep m_mouse_down_pos for update_cursor() (called from draw):
               press and release are often processed in the same event batch
               before the next draw, and update_cursor() is what converts the
               click x position into a cursor index.  Clearing it here would
               leave the cursor at position 0 after every click. */
            m_mouse_drag_pos = Vector2i(-1, -1);
        }
        propagate_cache_dirty();
        return true;
    } else if (m_spinnable && !focused()) {
        if (down) {
            if (spin_area(p) == SpinArea::None) {
                m_mouse_down_pos = p;
                m_mouse_down_modifier = modifiers;

                double time = glfwGetTime();
                if (time - m_last_click < 0.25) {
                    /* Double-click: reset to default value */
                    m_value = m_default_value;
                    if (m_callback)
                        m_callback(m_value);

                    m_mouse_down_pos = Vector2i(-1, -1);
                }
                m_last_click = time;
            } else {
                m_mouse_down_pos = Vector2i(-1, -1);
                m_mouse_drag_pos = Vector2i(-1, -1);
            }
        } else {
            m_mouse_down_pos = Vector2i(-1, -1);
            m_mouse_drag_pos = Vector2i(-1, -1);
        }
        return true;
    }

    return false;
}

bool TextBox::mouse_motion_event(const Vector2i &p, const Vector2i & /* rel */,
                                 int /* button */, int /* modifiers */) {
    m_mouse_pos = p;

    if (!m_editable)
        set_cursor(Cursor::Arrow);
    else if (m_spinnable && !focused() && spin_area(m_mouse_pos) != SpinArea::None) /* scrolling arrows */
        set_cursor(Cursor::Hand);
    else
        set_cursor(Cursor::IBeam);

    return m_editable;
}

bool TextBox::mouse_drag_event(const Vector2i &p, const Vector2i &/* rel */,
                               int /* button */, int /* modifiers */) {
    m_mouse_pos = p;
    m_mouse_drag_pos = p;

    if (m_editable && focused()) {
        propagate_cache_dirty();
        return true;
    }
    return false;
}

bool TextBox::focus_event(bool focused) {
    Widget::focus_event(focused);

    std::string backup = m_value;

    if (m_editable) {
        if (focused) {
            m_value_temp = m_value;
            m_committed = false;
            /* -2 = "end of text" sentinel consumed by update_cursor(), so
               tabbing into the box places the cursor after the last
               character.  A mouse press overrides this via m_mouse_down_pos
               before the next draw, so clicks still position the cursor at
               the click point. */
            m_cursor_pos = kCursorEnd;
        } else {
            if (m_valid_format) {
                if (m_value_temp == "")
                    m_value = m_default_value;
                else
                    m_value = m_value_temp;
            }

            /* Blur used to commit even when the text was unchanged. Closing
               the paragraph pane then reapplied the style and reloaded the
               Type dialog under the click that opened its font menu. */
            if (m_value != backup && m_callback && !m_callback(m_value))
                m_value = backup;

            m_valid_format = true;
            m_committed = true;
            m_cursor_pos = kNoCursor;
            m_selection_pos = kNoCursor;
            m_text_offset = 0;
            m_mouse_down_pos = Vector2i(-1, -1);
        }

        m_valid_format = (m_value_temp == "") || check_format(m_value_temp, m_format);
    }

    return true;
}

void TextBox::resolve_cursor() {
    const int n = (int) m_value_temp.size();
    /* kNoCursor means "not editing" and must survive. */
    if (m_cursor_pos == kCursorEnd || m_cursor_pos > n)
        m_cursor_pos = n;
    if (m_selection_pos == kCursorEnd || m_selection_pos > n)
        m_selection_pos = n;
}

bool TextBox::keyboard_event(int key, int /* scancode */, int action, int modifiers) {
    if (m_editable && focused()) {
        resolve_cursor();
        if (action == GLFW_PRESS || action == GLFW_REPEAT) {
            if (key == GLFW_KEY_LEFT) {
                if (modifiers == GLFW_MOD_SHIFT) {
                    if (m_selection_pos == kNoCursor)
                        m_selection_pos = m_cursor_pos;
                } else {
                    m_selection_pos = kNoCursor;
                }

                if (m_cursor_pos > 0)
                    m_cursor_pos--;
            } else if (key == GLFW_KEY_RIGHT) {
                if (modifiers == GLFW_MOD_SHIFT) {
                    if (m_selection_pos == kNoCursor)
                        m_selection_pos = m_cursor_pos;
                } else {
                    m_selection_pos = kNoCursor;
                }

                if (m_cursor_pos < (int) m_value_temp.length())
                    m_cursor_pos++;
            } else if (key == GLFW_KEY_HOME) {
                if (modifiers == GLFW_MOD_SHIFT) {
                    if (m_selection_pos == kNoCursor)
                        m_selection_pos = m_cursor_pos;
                } else {
                    m_selection_pos = kNoCursor;
                }

                m_cursor_pos = 0;
            } else if (key == GLFW_KEY_END) {
                if (modifiers == GLFW_MOD_SHIFT) {
                    if (m_selection_pos == kNoCursor)
                        m_selection_pos = m_cursor_pos;
                } else {
                    m_selection_pos = kNoCursor;
                }

                m_cursor_pos = (int) m_value_temp.size();
            } else if (key == GLFW_KEY_BACKSPACE) {
                if (!delete_selection()) {
                    if (m_cursor_pos > 0) {
                        m_value_temp.erase(m_value_temp.begin() + m_cursor_pos - 1);
                        m_cursor_pos--;
                    }
                }
            } else if (key == GLFW_KEY_DELETE) {
                if (!delete_selection()) {
                    if (m_cursor_pos < (int) m_value_temp.length())
                        m_value_temp.erase(m_value_temp.begin() + m_cursor_pos);
                }
            } else if (key == GLFW_KEY_ENTER || key == GLFW_KEY_KP_ENTER) {
                if (!m_committed)
                    focus_event(false);
            } else if (key == GLFW_KEY_ESCAPE) {
                focus_event(false);
            } else if (key == GLFW_KEY_A && modifiers == SYSTEM_COMMAND_MOD) {
                m_cursor_pos = (int) m_value_temp.length();
                m_selection_pos = 0;
            } else if (key == GLFW_KEY_X && modifiers == SYSTEM_COMMAND_MOD) {
                copy_selection();
                delete_selection();
            } else if (key == GLFW_KEY_C && modifiers == SYSTEM_COMMAND_MOD) {
                copy_selection();
            } else if (key == GLFW_KEY_V && modifiers == SYSTEM_COMMAND_MOD) {
                delete_selection();
                paste_from_clipboard();
            } else if (key == GLFW_KEY_TAB) {
				// Allow parent to move focus
				return false;
			}

            m_valid_format =
                (m_value_temp == "") || check_format(m_value_temp, m_format);
            propagate_cache_dirty();
        }

        return true;
    }

    return false;
}

bool TextBox::keyboard_character_event(unsigned int codepoint) {
    if (m_editable && focused()) {
        resolve_cursor();
        std::ostringstream convert;
        convert << (char) codepoint;

        delete_selection();
        m_value_temp.insert(m_cursor_pos, convert.str());
        m_cursor_pos++;

        m_valid_format = (m_value_temp == "") || check_format(m_value_temp, m_format);
        propagate_cache_dirty();

        return true;
    }

    return false;
}

bool TextBox::check_format(const std::string &input, const std::string &format) {
    if (format.empty())
        return true;
    try {
        std::regex regex(format);
        return regex_match(input, regex);
    } catch (const std::regex_error &) {
#if __GNUC__ < 4 || (__GNUC__ == 4 && __GNUC_MINOR__ < 9)
        std::cerr << "Warning: cannot validate text field due to lacking regular expression support. please compile with GCC >= 4.9" << std::endl;
        return true;
#else
        throw;
#endif
    }
}

bool TextBox::copy_selection() {
    if (m_selection_pos > kNoCursor) {
        Screen *sc = screen();
        if (!sc)
            return false;

        int begin = m_cursor_pos;
        int end = m_selection_pos;

        if (begin > end)
            std::swap(begin, end);

        glfwSetClipboardString(sc->glfw_window(),
                               m_value_temp.substr(begin, end).c_str());
        return true;
    }

    return false;
}

void TextBox::paste_from_clipboard() {
    Screen *sc = screen();
    if (!sc)
        return;
    const char* cbstr = glfwGetClipboardString(sc->glfw_window());
    if (cbstr)
        m_value_temp.insert(m_cursor_pos, std::string(cbstr));
}

bool TextBox::delete_selection() {
    if (m_selection_pos > kNoCursor) {
        int begin = m_cursor_pos;
        int end = m_selection_pos;

        if (begin > end)
            std::swap(begin, end);

        m_value_temp.erase(m_value_temp.begin() + begin,
                           m_value_temp.begin() + end);

        m_cursor_pos = begin;
        m_selection_pos = kNoCursor;
        return true;
    }

    return false;
}


void TextBox::update_cursor(NVGcontext *, float lastx,
                           const NVGglyphPosition *glyphs, int size) {
    // handle mouse cursor events
    if (m_mouse_down_pos.x() != -1) {
        if (m_mouse_down_modifier == GLFW_MOD_SHIFT) {
            if (m_selection_pos == kNoCursor)
                m_selection_pos = m_cursor_pos;
        } else
            m_selection_pos = kNoCursor;

        m_cursor_pos =
            position_to_cursor_index(m_mouse_down_pos.x(), lastx, glyphs, size);

        m_mouse_down_pos = Vector2i(-1, -1);
    } else if (m_mouse_drag_pos.x() != -1) {
        if (m_selection_pos == kNoCursor)
            m_selection_pos = m_cursor_pos;

        m_cursor_pos =
            position_to_cursor_index(m_mouse_drag_pos.x(), lastx, glyphs, size);
    } else {
        // set cursor to last character
        if (m_cursor_pos == kCursorEnd)
            m_cursor_pos = size;
    }

    if (m_cursor_pos == m_selection_pos)
        m_selection_pos = kNoCursor;
}

float TextBox::cursor_index_to_position(int index, float lastx,
                                        const NVGglyphPosition *glyphs, int size) {
    float pos = 0;
    if (index == size)
        pos = lastx; // last character
    else
        pos = glyphs[index].x;

    return pos;
}

int TextBox::position_to_cursor_index(float posx, float lastx,
                                      const NVGglyphPosition *glyphs, int size) {
    int m_cursor_id = 0;
    float caretx = glyphs[m_cursor_id].x;
    for (int j = 1; j < size; j++) {
        if (std::abs(caretx - posx) > std::abs(glyphs[j].x - posx)) {
            m_cursor_id = j;
            caretx = glyphs[m_cursor_id].x;
        }
    }
    if (std::abs(caretx - posx) > std::abs(lastx - posx))
        m_cursor_id = size;

    return m_cursor_id;
}

TextBox::SpinArea TextBox::spin_area(const Vector2i & pos) {
    if (0 <= pos.x() - m_pos.x() && pos.x() - m_pos.x() < 14.f) { /* on scrolling arrows */
        if (m_size.y() >= pos.y() - m_pos.y() && pos.y() - m_pos.y() <= m_size.y() / 2.f) { /* top part */
            return SpinArea::Top;
        } else if (0.f <= pos.y() - m_pos.y() && pos.y() - m_pos.y() > m_size.y() / 2.f) { /* bottom part */
            return SpinArea::Bottom;
        }
    }
    return SpinArea::None;
}

NAMESPACE_END(nanogui)
