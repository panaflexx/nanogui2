/*
    examples/screentest.cpp -- several real top-level windows (Screens)

    Every nanogui::Screen is its own GLFW window (a separate xdg_toplevel on
    Wayland) with its own GL and NanoVG context; nanogui::mainloop() draws
    all of them. This test opens a second Screen from a button in the first,
    sends messages both ways, and frees a child window when it is closed.

    Run from the repo root:  ./screentest
*/

#include <nanogui/nanogui.h>
#include <nanogui/opengl.h>

#include <cstdio>
#include <iostream>
#include <string>
#include <vector>

using namespace nanogui;

class MainScreen;

/* A second top-level window. */
class ChildScreen : public Screen {
public:
    ChildScreen(MainScreen *owner, int number);

    int number() const { return m_number; }
    void ping_from_main(int count) {
        m_status->set_caption("Pings from main: " + std::to_string(count));
        redraw();
    }

    /* Closing the main window ends the app: children follow it out. */
    void draw_all() override;

private:
    MainScreen *m_owner;
    int m_number;
    Label *m_status = nullptr;
};

class MainScreen : public Screen {
public:
    MainScreen() : Screen(Vector2i(460, 320), "Screen test: main") {
        auto *win = new Window(this, "Main window");
        win->set_position(Vector2i(15, 15));
        win->set_layout(new GroupLayout());

        new Label(win, "Each button press opens a new top-level window", "sans-bold");

        auto *open = new Button(win, "Open a new window", FA_WINDOW_RESTORE);
        open->set_callback([this] { open_child(); });

        auto *ping = new Button(win, "Ping every child window", FA_BELL);
        ping->set_callback([this] {
            ++m_pings;
            for (auto &c : m_children_screens)
                c->ping_from_main(m_pings);
        });

        m_count = new Label(win, "");
        m_last = new Label(win, "No messages yet");
        update_count();

        perform_layout();
    }

    void open_child() {
        ref<ChildScreen> child = new ChildScreen(this, ++m_opened);
        m_children_screens.push_back(child);
        update_count();
        /* Creating a Screen made its GL context current; hand ours back so
           the rest of this frame draws into the main window. */
        glfwMakeContextCurrent(glfw_window());
        redraw();
    }

    void message_from_child(int number, const std::string &text) {
        m_last->set_caption("Window " + std::to_string(number) + ": " + text);
        perform_layout();
        redraw();
    }

    /* The main loop hides a Screen whose window was closed. Drop hidden
       children here, deferred so it never runs while the loop is walking
       the screen list, and with the child's context current for its GL
       cleanup. */
    void draw_all() override {
        Screen::draw_all();
        bool any_closed = false;
        for (auto &c : m_children_screens)
            any_closed |= !c->visible();
        if (!any_closed || m_reap_pending)
            return;
        m_reap_pending = true;
        async([this] {
            m_reap_pending = false;
            for (auto it = m_children_screens.begin(); it != m_children_screens.end();) {
                if (!(*it)->visible()) {
                    glfwMakeContextCurrent((*it)->glfw_window());
                    it = m_children_screens.erase(it);   // last ref: destroys window
                } else {
                    ++it;
                }
            }
            glfwMakeContextCurrent(glfw_window());
            update_count();
            redraw();
        });
    }

    bool keyboard_event(int key, int scancode, int action, int modifiers) override {
        if (Screen::keyboard_event(key, scancode, action, modifiers))
            return true;
        if (key == GLFW_KEY_N && action == GLFW_PRESS && (modifiers & GLFW_MOD_CONTROL)) {
            open_child();
            return true;
        }
        return false;
    }

private:
    void update_count() {
        m_count->set_caption("Open child windows: " + std::to_string(m_children_screens.size()));
        perform_layout();
    }

    std::vector<ref<ChildScreen>> m_children_screens;
    Label *m_count = nullptr, *m_last = nullptr;
    int m_opened = 0, m_pings = 0;
    bool m_reap_pending = false;
};

ChildScreen::ChildScreen(MainScreen *owner, int number)
    : Screen(Vector2i(380, 300), "Screen test: window " + std::to_string(number)),
      m_owner(owner), m_number(number) {
    /* Alternate themes so the windows are easy to tell apart. */
    if (number % 2 == 0) set_theme_mode(ThemeMode::Light);

    auto *win = new Window(this, "Window " + std::to_string(number));
    win->set_position(Vector2i(15, 15));
    win->set_layout(new GroupLayout());

    new Label(win, "A separate top-level window", "sans-bold");
    m_status = new Label(win, "Pings from main: 0");

    auto *slider_row = new Widget(win);
    slider_row->set_layout(new BoxLayout(Orientation::Horizontal, Alignment::Middle, 0, 8));
    auto *slider = new Slider(slider_row);
    slider->set_fixed_size(Vector2i(160, 25));
    slider->set_value(0.5f);
    auto *value = new Label(slider_row, "50%");
    slider->set_callback([value](float v) {
        value->set_caption(std::to_string((int)(v * 100)) + "%");
    });
    slider->set_final_callback([this](float v) {
        m_owner->message_from_child(m_number, "slider at " + std::to_string((int)(v * 100)) + "%");
    });

    auto *hello = new Button(win, "Say hello to main", FA_PAPER_PLANE);
    hello->set_callback([this] { m_owner->message_from_child(m_number, "hello!"); });

    auto *spawn = new Button(win, "Open another window", FA_CLONE);
    spawn->set_callback([this] { m_owner->open_child(); });

    auto *close = new Button(win, "Close this window", FA_TIMES);
    close->set_callback([this] { glfwSetWindowShouldClose(glfw_window(), GLFW_TRUE); });

    perform_layout();
    set_visible(true);
    draw_all();
}

void ChildScreen::draw_all() {
    if (!m_owner->visible()) {
        set_visible(false);
        return;
    }
    Screen::draw_all();
}

int main() {
    try {
        nanogui::init();
        {
            ref<MainScreen> app = new MainScreen();
            app->set_visible(true);
            app->draw_all();
            nanogui::mainloop();
        }
        nanogui::shutdown();
    } catch (const std::exception &e) {
        std::cerr << "Caught a fatal error: " << e.what() << std::endl;
        return -1;
    }
    return 0;
}
