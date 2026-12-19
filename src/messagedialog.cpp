/*
    src/messagedialog.cpp -- Simple "OK" or "Yes/No"-style modal dialogs

    NanoGUI was developed by Wenzel Jakob <wenzel.jakob@epfl.ch>.
    The widget drawing code is based on the NanoVG demo application
    by Mikko Mononen.

    All rights reserved. Use of this source code is governed by a
    BSD-style license that can be found in the LICENSE.txt file.
*/

#include <nanogui/messagedialog.h>
#include <nanogui/layout.h>
#include <nanogui/button.h>
#include <nanogui/label.h>
#include <nanogui/screen.h>
#include <GLFW/glfw3.h>

NAMESPACE_BEGIN(nanogui)

MessageDialog::MessageDialog(Widget *parent, Type type, const std::string &title,
              const std::string &message,
              const std::string &button_text,
              const std::string &alt_button_text, bool alt_button) : Window(parent, title) {
    set_layout(new BoxLayout(Orientation::Vertical,
                            Alignment::Middle, 10, 10));
    set_modal(false);

    Widget *panel1 = new Widget(this);
    panel1->set_layout(new BoxLayout(Orientation::Horizontal,
                                     Alignment::Middle, 10, 15));
    int icon = 0;
    switch (type) {
        case Type::Information: icon = m_theme->m_message_information_icon; break;
        case Type::Question: icon = m_theme->m_message_question_icon; break;
        case Type::Warning: icon = m_theme->m_message_warning_icon; break;
    }
    Label *icon_label = new Label(panel1, std::string(utf8(icon).data()), "icons");
    icon_label->set_font_size(50);
    m_message_label = new Label(panel1, message);
    m_message_label->set_min_width(200);
    Widget *panel2 = new Widget(this);
    panel2->set_layout(new BoxLayout(Orientation::Horizontal,
                                     Alignment::Middle, 0, 15));

    if (alt_button) {
        m_alt_button = new Button(panel2, alt_button_text, m_theme->m_message_alt_button_icon);
        m_alt_button->set_callback([this] { finish(1); });
    }
    m_primary_button = new Button(panel2, button_text, m_theme->m_message_primary_button_icon);
    m_primary_button->set_callback([this] { finish(0); });
    center();
    /* Start on the default button: Enter, Space and Tab work at once */
    m_primary_button->request_focus();
}

void MessageDialog::finish(int result) {
    ref<MessageDialog> self = this;   // the callback may drop the last reference
    if (m_callback)
        m_callback(result);
    dispose();
}

bool MessageDialog::keyboard_event(int key, int scancode, int action, int modifiers) {
    if (action != GLFW_PRESS)
        return Window::keyboard_event(key, scancode, action, modifiers);
    if (key == GLFW_KEY_ESCAPE) {
        finish(m_alt_button ? 1 : 0);
        return true;
    }
    if (key == GLFW_KEY_ENTER || key == GLFW_KEY_KP_ENTER) {
        /* A focused button answers Enter itself (keys reach this window
           before the button) */
        Screen *scr = screen();
        Widget *leaf = scr && !scr->m_focus_path.empty() ? scr->m_focus_path.front() : nullptr;
        if (leaf && leaf != this && dynamic_cast<Button *>(leaf) && key == GLFW_KEY_ENTER)
            return Window::keyboard_event(key, scancode, action, modifiers);
        finish(0);
        return true;
    }
    return Window::keyboard_event(key, scancode, action, modifiers);
}

NAMESPACE_END(nanogui)
