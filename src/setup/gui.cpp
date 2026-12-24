// Setup's window (FLTK, linked statically; on Linux into the X11 and the Wayland window modules, gui_linux.cpp): what to
// build for (this computer or Android), the game, the working folder and the game or APK folder, each starting at its
// default, and the build's progress below them. The build is main.cpp's, run on its own thread.
#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Double_Window.H>
#include <FL/fl_draw.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Progress.H>
#include <FL/Fl_RGB_Image.H>
#include <FL/Fl_Scrollbar.H>
#include <FL/Fl_Text_Buffer.H>
#include <FL/Fl_Text_Display.H>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#include <stb_image.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <FL/platform.H>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <FL/fl_config.h>
#ifdef __APPLE__
#include <objc/message.h>
#include <objc/runtime.h>
class FLWindow;
extern FLWindow* fl_mac_xid(const Fl_Window* win);  // FL/mac.H
#elif defined(FLTK_USE_WAYLAND)
#include <FL/platform.H>
#include <cairo/cairo.h>
#include <wayland-client.h>
#include "xdg-decoration-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#endif

#include "app/icon.h"
#include "setup.h"
#include "shortcut.h"
#include "version.h"

namespace fs = std::filesystem;

namespace setup {

#if defined(_WIN32) || defined(__APPLE__)
bool WindowAvailable() { return true; }  // Linux: gui_linux.cpp, which loads this file's window as a module
#endif

namespace {

// FLTK speaks UTF-8
fs::path ToPath(const char* s) { return fs::path(std::u8string(reinterpret_cast<const char8_t*>(s))); }
std::string ToUtf8(const fs::path& p) {
    std::u8string u = p.u8string();
    return std::string(u.begin(), u.end());
}

struct Row {
    Fl_Box* label = nullptr;
    Fl_Input* input = nullptr;
    Fl_Button* browse = nullptr;
    Fl_Button* browse_file = nullptr;  // the game: a file (package, image) or a folder
};

struct Window {
    Options opt;
    KitInfo kit;
    Fl_Double_Window* win = nullptr;
    Row source, work, game, out;  // game and out share a place: the one for the target is shown
    Fl_Box* status = nullptr;
    Fl_Check_Button* portable = nullptr;
    Fl_Check_Button* keep = nullptr;
    Fl_Check_Button* debug = nullptr;
    Fl_Check_Button* shortcut = nullptr;
    Fl_Check_Button* unsigned_apk = nullptr;
    Fl_Check_Button* no_obb = nullptr;
    Fl_Button* for_here = nullptr;
    Fl_Button* for_android = nullptr;
    Fl_Button* for_quest = nullptr;
    int checks_y = 0;  // where the check boxes start
    Fl_Box* stereo_label = nullptr;
    Fl_Choice* stereo = nullptr;
    Fl_Button* play = nullptr;  // the game that is there already, beside Update or Repair
    Fl_Button* install = nullptr;
    Fl_Button* close = nullptr;
    Fl_Group* form = nullptr;      // everything below the title
    Fl_Group* licenses = nullptr;  // shown in the form's place
    Fl_Group* options = nullptr;  // the choices; the log takes their place
    Fl_Button* left = nullptr;     // "Licenses", or "Back" from a finished build's log
    Fl_Progress* bar = nullptr;
    Fl_Text_Display* log = nullptr;
    Fl_Text_Buffer* text = nullptr;
    std::thread worker;
    bool running = false, close_when_done = false, overwrite = false;
    bool built = false;      // the last run finished: the button reads Play until something above it changes
    fs::path exe;            // the game this window built
    Existing existing;       // what the game folder holds: with a game in it the button reads Update or Repair
    bool auto_source = false;  // the game's source is not the player's choice: it follows the game folder
    fs::path found_source;     // what Setup found by itself, for a game folder without the game's files
    bool build_ok = false;   // set by the worker before it hands over to Finished
    std::mutex lock;
    std::string pending;  // what the build said and the window has not shown yet
    double progress = 0;  // the build's, for the bar
};

Window* g_ui = nullptr;

// the window's colors: dark grays and one blue
const Fl_Color kBackground = fl_rgb_color(0x22, 0x22, 0x22), kField = fl_rgb_color(0x2e, 0x2e, 0x2e),
               kButton = fl_rgb_color(0x3a, 0x3a, 0x3a), kText = fl_rgb_color(0xe8, 0xe8, 0xe8),
               kMuted = fl_rgb_color(0xa0, 0xa0, 0xa0), kLog = fl_rgb_color(0x1a, 0x1a, 0x1a),
               kAccent = fl_rgb_color(0x4c, 0x8d, 0xff), kOk = fl_rgb_color(0x6f, 0xcf, 0x8a),
               kBad = fl_rgb_color(0xff, 0x7b, 0x72);

// square boxes: the radius is kept in the signatures but no longer rounds anything
void FillRounded(int x, int y, int w, int h, int, Fl_Color c) {
    fl_color(c);
    fl_rectf(x, y, w, h);
}

void OutlineRounded(int x, int y, int w, int h, int, Fl_Color c) {
    fl_color(c);
    fl_rect(x, y, w, h);
}

// tools/art/setup_hero.png, the art behind the top of the window: twice as many pixels each way as it covers, for
// denser screens
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wc23-extensions"
const uchar kHeroPng[] = {
#embed "../../tools/art/setup_hero.png"
};
#pragma clang diagnostic pop

// the art, from the window's top down, and over it the window's gray as a flat sheet
class Backdrop : public Fl_Widget {
public:
    Backdrop(int w, int h, int sheet_y) : Fl_Widget(0, 0, w, h), sheet_h_(h - sheet_y) {
        int iw = 0, ih = 0, n = 0;
        // the art is opaque, and on Windows loaded without alpha: FLTK scales a picture with it through AlphaBlend,
        // which takes the nearest pixel
#ifdef _WIN32
        const int channels = 3;
#else
        const int channels = 4;
#endif
        pixels_.reset(stbi_load_from_memory(kHeroPng, int(sizeof kHeroPng), &iw, &ih, &n, channels));
        Fl_Image::scaling_algorithm(FL_RGB_SCALING_BILINEAR);
        if (pixels_) {
            art_ = std::make_unique<Fl_RGB_Image>(pixels_.get(), iw, ih, channels);
            art_->scale(w, ih * w / iw, 0, 1);
        }
    }

    void draw() override {
        Paint(x(), y(), w(), h());
    }

    // the part of the picture under a widget with no background of its own, before it draws itself again
    void Paint(int cx, int cy, int cw, int ch) {
        fl_push_clip(cx, cy, cw, ch);
        if (art_) art_->draw(x(), y());
        fl_rectf(x(), y() + h() - sheet_h_, w(), sheet_h_, kBackground);  // at the foot, over more or less of the art
        fl_pop_clip();
    }

private:
    std::unique_ptr<uchar, void (*)(void*)> pixels_{nullptr, stbi_image_free};
    std::unique_ptr<Fl_RGB_Image> art_;
    int sheet_h_;
};

Backdrop* g_backdrop = nullptr;

// The window goes without a title bar, with its own minimize and close buttons over the art, where the system lets a
// program decorate itself: Windows, macOS, X11 window managers and most Wayland compositors. The others (Hyprland)
// decide for themselves, and get an ordinary window.
#if defined(FLTK_USE_WAYLAND)
struct Decorations {
    wl_compositor* compositor = nullptr;
    xdg_wm_base* wm = nullptr;
    zxdg_decoration_manager_v1* manager = nullptr;
    uint32_t mode = 0;
};

// asks the compositor for client-side decorations on a window that is never mapped, and takes its answer
bool OwnTitleBar() {
    fl_open_display();
    wl_display* display = fl_wl_display();
    if (!display) return false;
    // a queue of its own, so that none of FLTK's events are dispatched from here
    wl_event_queue* queue = wl_display_create_queue(display);
    auto* wrapper = static_cast<wl_display*>(wl_proxy_create_wrapper(display));
    wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(wrapper), queue);
    wl_registry* registry = wl_display_get_registry(wrapper);
    wl_proxy_wrapper_destroy(wrapper);
    Decorations d;
    static const wl_registry_listener globals = {
        [](void* data, wl_registry* r, uint32_t name, const char* interface, uint32_t) {
            auto* d = static_cast<Decorations*>(data);
            auto bind = [&](const wl_interface& i) { return wl_registry_bind(r, name, &i, 1); };
            if (!strcmp(interface, wl_compositor_interface.name))
                d->compositor = static_cast<wl_compositor*>(bind(wl_compositor_interface));
            else if (!strcmp(interface, xdg_wm_base_interface.name))
                d->wm = static_cast<xdg_wm_base*>(bind(xdg_wm_base_interface));
            else if (!strcmp(interface, zxdg_decoration_manager_v1_interface.name))
                d->manager = static_cast<zxdg_decoration_manager_v1*>(bind(zxdg_decoration_manager_v1_interface));
        },
        [](void*, wl_registry*, uint32_t) {}};
    wl_registry_add_listener(registry, &globals, &d);
    wl_display_roundtrip_queue(display, queue);
    if (d.manager && d.compositor && d.wm) {
        wl_surface* surface = wl_compositor_create_surface(d.compositor);
        xdg_surface* shell = xdg_wm_base_get_xdg_surface(d.wm, surface);
        xdg_toplevel* toplevel = xdg_surface_get_toplevel(shell);
        zxdg_toplevel_decoration_v1* decoration = zxdg_decoration_manager_v1_get_toplevel_decoration(d.manager, toplevel);
        static const zxdg_toplevel_decoration_v1_listener answer = {
            [](void* data, zxdg_toplevel_decoration_v1*, uint32_t mode) { static_cast<Decorations*>(data)->mode = mode; }};
        zxdg_toplevel_decoration_v1_add_listener(decoration, &answer, &d);
        zxdg_toplevel_decoration_v1_set_mode(decoration, ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE);
        wl_surface_commit(surface);
        wl_display_roundtrip_queue(display, queue);
        zxdg_toplevel_decoration_v1_destroy(decoration);
        xdg_toplevel_destroy(toplevel);
        xdg_surface_destroy(shell);
        wl_surface_destroy(surface);
    }
    // without the protocol (GNOME), every program decorates itself
    const bool own = !d.manager || d.mode == ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE;
    if (d.manager) zxdg_decoration_manager_v1_destroy(d.manager);
    if (d.wm) xdg_wm_base_destroy(d.wm);
    if (d.compositor) wl_compositor_destroy(d.compositor);
    wl_registry_destroy(registry);
    wl_event_queue_destroy(queue);
    return own;
}
#else
bool OwnTitleBar() {
    return true;
}
#endif

#ifdef __APPLE__
template <class R = void, class... A>
R Send(void* to, const char* message, A... args) {
    return reinterpret_cast<R (*)(void*, SEL, A...)>(objc_msgSend)(to, sel_registerName(message), args...);
}
#endif

// A window without a title bar gets no frame either on Linux or Windows 10: it is drawn here, as macOS draws it, a
// dark line around a light one. (macOS and Windows 11 frame it themselves.)
bool g_frame = false;

// what the system's title bar would have done, or given the window
void HideTitleBar(Fl_Window* win, int min_h) {
#ifdef __APPLE__
    // the window stays a titled one, which keeps its corners, its shadow and minimizing: its bar is made clear, the
    // contents reach under it and its buttons are hidden
    void* w = fl_mac_xid(win);
    Send(w, "setStyleMask:", (unsigned long)(1 | 2 | 4 | 8 | 1 << 15));  // titled, closable, miniaturizable, resizable, full size
    Send(w, "setTitlebarAppearsTransparent:", (signed char)1);
    Send(w, "setTitleVisibility:", (long)1);  // hidden
    for (long button = 0; button < 3; ++button)
        Send(Send<void*>(w, "standardWindowButton:", button), "setHidden:", (signed char)1);
    struct Size {
        double w, h;
    };
    Send(w, "setContentSize:", Size{double(win->w()), double(win->h())});
    // FLTK's limits allow for a title bar, which the contents now reach under
    Send(w, "setContentMinSize:", Size{double(win->w()), double(min_h)});
    Send(w, "setContentMaxSize:", Size{double(win->w()), double(win->h())});
#elif defined(_WIN32)
    // Windows 11 rounds a bordered window's corners and shades around it, and a borderless one's when asked
    using SetAttribute = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
    if (HMODULE dwm = LoadLibraryW(L"dwmapi.dll")) {
        if (auto set = reinterpret_cast<SetAttribute>(GetProcAddress(dwm, "DwmSetWindowAttribute"))) {
            const int round = 2;
            // Windows 10 refuses, and keeps the frame drawn here
            if (SUCCEEDED(set(fl_win32_xid(win), 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &round, sizeof round)))
                g_frame = false;
        }
    }
#elif defined(FLTK_USE_WAYLAND)
    // FLTK declares a rectangular window opaque, and the compositor would show the cleared corners black
    wl_surface_set_opaque_region(fl_wl_surface(fl_wl_xid(win)), nullptr);  // takes effect with the first picture
#else
    (void)win;
#endif
#ifndef __APPLE__
    (void)min_h;
#endif
}


#if defined(FLTK_USE_WAYLAND)
const int kCorner = 12;

void RoundedRect(cairo_t* c, double x, double y, double w, double h, double r) {
    const double quarter = 3.14159265358979 / 2;
    cairo_new_sub_path(c);
    cairo_arc(c, x + w - r, y + r, r, -quarter, 0);
    cairo_arc(c, x + w - r, y + h - r, r, 0, quarter);
    cairo_arc(c, x + r, y + h - r, r, quarter, 2 * quarter);
    cairo_arc(c, x + r, y + r, r, 2 * quarter, 3 * quarter);
    cairo_close_path(c);
}

// Wayland also leaves the corners to the program (GNOME rounds only its own windows'): outside the frame is cleared to
// transparent. In the buffer's own pixels, w by h of them, scale to a unit.
void CairoFrame(cairo_t* c, double w, double h, double scale) {
    const double r = std::round(kCorner * scale), line = std::max(1.0, std::round(scale));
    cairo_set_antialias(c, CAIRO_ANTIALIAS_DEFAULT);
    cairo_set_fill_rule(c, CAIRO_FILL_RULE_EVEN_ODD);
    cairo_new_path(c);
    cairo_rectangle(c, 0, 0, w, h);
    RoundedRect(c, 0, 0, w, h, r);
    cairo_set_operator(c, CAIRO_OPERATOR_DEST_OUT);
    cairo_set_source_rgba(c, 0, 0, 0, 1);
    cairo_fill(c);
    cairo_set_operator(c, CAIRO_OPERATOR_OVER);
    cairo_set_line_width(c, line);
    RoundedRect(c, line / 2, line / 2, w - line, h - line, r - line / 2);
    cairo_set_source_rgba(c, 0, 0, 0, 0.55);
    cairo_stroke(c);
    RoundedRect(c, 1.5 * line, 1.5 * line, w - 3 * line, h - 3 * line, r - 1.5 * line);
    cairo_set_source_rgba(c, 1, 1, 1, 0.22);
    cairo_stroke(c);
}
#endif

// the frame where it crosses a part of the window, after anything that paints there; once each time, as the lines are
// translucent
void PaintFrame(const Fl_Window* win, int x, int y, int w, int h) {
    if (!g_frame) return;
    fl_push_clip(x, y, w, h);
#if defined(FLTK_USE_WAYLAND)
    cairo_t* c = fl_wl_gc();
    cairo_matrix_t m;
    cairo_get_matrix(c, &m);
    cairo_save(c);
    cairo_identity_matrix(c);  // FLTK draws half a pixel in
    CairoFrame(c, std::floor(win->w() * m.xx), std::floor(win->h() * m.xx), m.xx);
    cairo_restore(c);
#else
    // square: two lines along each side, as pictures, which FLTK blends
    static const uchar kDark[4] = {0, 0, 0, 140}, kLight[4] = {255, 255, 255, 56};
    auto line = [](const uchar* color, int x, int y, int w, int h) {
        std::vector<uchar> pixels;
        for (int i = 0; i < w * h; ++i) pixels.insert(pixels.end(), color, color + 4);
        Fl_RGB_Image(pixels.data(), w, h, 4).draw(x, y);
    };
    const int W = win->w(), H = win->h();
    for (int i = 0; i < 2; ++i) {
        const uchar* color = i ? kLight : kDark;
        line(color, i, i, W - 2 * i, 1);
        line(color, i, H - 1 - i, W - 2 * i, 1);
        line(color, i, i + 1, 1, H - 2 * i - 2);
        line(color, W - 1 - i, i + 1, 1, H - 2 * i - 2);
    }
#endif
    fl_pop_clip();
}

// the strip along the foot of a window without a title bar that resizes it
constexpr int kGrip = 8;

class SetupWindow : public Fl_Double_Window {
public:
    using Fl_Double_Window::Fl_Double_Window;
    bool grip = false;
    bool follows_foot = false;  // its height can change (its own title bar): the sheet moves with the foot

    // the pointer over the strip; asked of the window, as the group of controls takes the movement before the art
    int handle(int event) override {
        const int done = Fl_Double_Window::handle(event);
        if (grip && (event == FL_ENTER || event == FL_MOVE || event == FL_LEAVE)) {
            const bool over = event != FL_LEAVE && Fl::event_y() >= h() - kGrip;
            if (over != over_) cursor((over_ = over) ? FL_CURSOR_NS : FL_CURSOR_DEFAULT);
            return 1;
        }
        return done;
    }

    // the sheet and what is on it keep to the foot; the art and the caption buttons stay at the top
    void resize(int X, int Y, int W, int H) override {
        const int dy = H - h();
        Fl_Double_Window::resize(X, Y, W, H);
        if (!dy || !follows_foot) return;
        for (int i = 0; i < children(); ++i) {
            Fl_Widget* c = child(i);
            if (c == g_backdrop)
                c->size(W, H);
            else if (c->y() > 0)
                c->position(c->x(), c->y() + dy);
        }
        redraw();
    }

    void draw() override {
        Fl_Double_Window::draw();
        // a redraw of single widgets leaves the frame as it is; those on the edge draw their part of it again
        if (damage() & ~FL_DAMAGE_CHILD) PaintFrame(this, 0, 0, w(), h());
    }

private:
    bool over_ = false;
};

// the art behind the window, which also moves it when it has no title bar: a drag on anything that isn't a control
class DragArea : public Backdrop {
public:
    using Backdrop::Backdrop;
    bool drags = false;
    int min_h = 0, max_h = 0;  // the window's heights, which its foot drags between

    int handle(int event) override {
#ifndef __APPLE__
        // a window without a frame has no edge to take hold of: a strip along its foot resizes it. Its top stays where
        // it is, so the pointer's place in the window says the height, on every system
        if (drags && Fl::event_button() == FL_LEFT_MOUSE) {
            if (event == FL_PUSH) {
                sizing_ = Fl::event_y() >= window()->h() - kGrip;
                if (sizing_) {
                    from_y_ = window()->h() - Fl::event_y();
                    return 1;
                }
            } else if (event == FL_DRAG && sizing_) {
                window()->size(window()->w(), std::clamp(Fl::event_y() + from_y_, min_h, max_h));
                return 1;
            }
        }
#endif
        if (!drags || (event != FL_PUSH && event != FL_DRAG) || Fl::event_button() != FL_LEFT_MOUSE)
            return Backdrop::handle(event);
#ifdef __APPLE__
        if (event == FL_PUSH) {
            void* app = Send<void*>(objc_getClass("NSApplication"), "sharedApplication");
            Send(fl_mac_xid(window()), "performWindowDragWithEvent:", Send<void*>(app, "currentEvent"));
        }
#else
        if (event == FL_PUSH) {
            from_x_ = Fl::event_x(), from_y_ = Fl::event_y();
        } else {
            // on Wayland, where a program can't place its window, FLTK hands the drag to the compositor
            const int dx = Fl::event_x() - from_x_, dy = Fl::event_y() - from_y_;
            if (dx || dy) window()->position(window()->x() + dx, window()->y() + dy);
        }
#endif
        return 1;
    }

private:
    bool sizing_ = false;
    int from_x_ = 0, from_y_ = 0;
};

// the window's minimize and close buttons, on the art: only the glyph, until the pointer is over one
class CaptionButton : public Fl_Button {
public:
    CaptionButton(int x, int y, int w, int h, bool close) : Fl_Button(x, y, w, h), close_(close) {
        clear_visible_focus();
    }

    int handle(int event) override {
        if (event == FL_ENTER || event == FL_LEAVE) {
            hover_ = event == FL_ENTER;
            redraw();
        }
        return Fl_Button::handle(event);
    }

    void draw() override {
        g_backdrop->Paint(x(), y(), w(), h());
        if (hover_) {
            fl_color(close_ ? fl_rgb_color(0xc4, 0x2b, 0x1c) : FL_WHITE);
            fl_rectf(x(), y(), w(), h());
        }
        const int cx = x() + w() / 2, cy = y() + h() / 2;
        fl_color(close_ && hover_ ? FL_WHITE : kBackground);
        fl_line_style(FL_SOLID, 2);
        if (close_) {
            fl_line(cx - 6, cy - 6, cx + 6, cy + 6);
            fl_line(cx - 6, cy + 6, cx + 6, cy - 6);
        } else {
            fl_line(cx - 6, cy, cx + 6, cy);
        }
        fl_line_style(0);
        // (a redraw of the whole window frames it all afterwards)
        if (!(window()->damage() & ~FL_DAMAGE_CHILD)) PaintFrame(window(), x(), y(), w(), h());
    }

private:
    bool close_;
    bool hover_ = false;
};

// text straight on the picture that changes while the window is up
class ArtText : public Fl_Box {
public:
    using Fl_Box::Fl_Box;

    void draw() override {
        g_backdrop->Paint(x(), y(), w(), h());
        Fl_Box::draw();
    }
};

const int kRadius = 6;

// a list to pick from, flat like the rest: FLTK's own draws its scheme's raised box whatever box it is given
class FlatChoice : public Fl_Choice {
public:
    using Fl_Choice::Fl_Choice;
    void draw() override {
        draw_box(FL_FLAT_BOX, color());
        fl_font(textfont(), textsize());
        fl_color(textcolor());
        if (mvalue()) fl_draw(mvalue()->label(), x() + 8, y(), w() - 40, h(), FL_ALIGN_LEFT | FL_ALIGN_CLIP);
        const int cx = x() + w() - 18, cy = y() + h() / 2;
        fl_polygon(cx - 5, cy - 3, cx + 5, cy - 3, cx, cy + 3);
        if (Fl::focus() == this) draw_focus(FL_FLAT_BOX, x(), y(), w(), h());
    }
};

// a flat button with rounded corners that lightens under the pointer and darkens when pressed; grayed out when it
// can't be used
class FlatButton : public Fl_Button {
public:
    using Fl_Button::Fl_Button;

    int handle(int event) override {
        if (event == FL_ENTER || event == FL_LEAVE) {
            hover_ = event == FL_ENTER;
            redraw();
        }
        return Fl_Button::handle(event);
    }

    void draw() override {
        Fl_Color fill = color();
        if (!active()) fill = fl_color_average(kBackground, FL_WHITE, 0.93f);
        else if (value()) fill = fl_color_average(fill, FL_BLACK, 0.8f);
        else if (hover_) fill = fl_color_average(fill, FL_WHITE, 0.85f);
        FillRounded(x(), y(), w(), h(), kRadius, fill);
        Fl_Color text = labelcolor();
        if (!active()) text = fl_color_average(kMuted, fill, 0.5f);
        fl_color(text);
        fl_font(labelfont(), labelsize());
        fl_draw(label(), x(), y(), w(), h(), FL_ALIGN_CENTER);
    }

private:
    bool hover_ = false;
};

// a check box with a check mark in it when it is on, and an empty one when it is off
class CheckBox : public Fl_Check_Button {
public:
    using Fl_Check_Button::Fl_Check_Button;

    void draw() override {
        const int s = 20, bx = x(), by = y() + (h() - s) / 2;
        g_backdrop->Paint(x(), y(), w(), h());
        if (value()) {
            FillRounded(bx, by, s, s, 5, kAccent);
            fl_color(FL_WHITE);
            fl_line_style(FL_SOLID, 2, nullptr);
            fl_begin_line();
            fl_vertex(bx + 5, by + 10.5);
            fl_vertex(bx + 8.5, by + 14);
            fl_vertex(bx + 15, by + 6);
            fl_end_line();
            fl_line_style(FL_SOLID);
        } else {
            FillRounded(bx, by, s, s, 5, kField);
            OutlineRounded(bx, by, s, s, 5, kMuted);
        }
        fl_color(labelcolor());
        fl_font(labelfont(), labelsize());
        fl_draw(label(), x() + s + 10, y(), w() - s - 10, h(), FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    }
};

// one of a set of choices: a circle, filled when it is the one chosen
class RadioButton : public Fl_Button {
public:
    RadioButton(int x, int y, int w, int h, const char* label) : Fl_Button(x, y, w, h, label) { type(FL_RADIO_BUTTON); }

    void draw() override {
        const int s = 20, bx = x(), by = y() + (h() - s) / 2;
        g_backdrop->Paint(x(), y(), w(), h());
        fl_color(value() ? kAccent : kMuted);
        fl_pie(bx, by, s, s, 0, 360);
        fl_color(kField);
        fl_pie(bx + 2, by + 2, s - 4, s - 4, 0, 360);
        if (value()) {
            fl_color(kAccent);
            fl_pie(bx + 5, by + 5, s - 10, s - 10, 0, 360);
        }
        fl_color(active() ? labelcolor() : fl_color_average(kMuted, kBackground, 0.5f));
        fl_font(labelfont(), labelsize());
        fl_draw(label(), x() + s + 8, y(), w() - s - 8, h(), FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    }
};

// the progress bar: a rounded track with a rounded fill and the percentage across it
class ProgressBar : public Fl_Progress {
public:
    using Fl_Progress::Fl_Progress;

    void draw() override {
        FillRounded(x(), y(), w(), h(), kRadius, kField);
        double fraction = maximum() > minimum() ? (value() - minimum()) / (maximum() - minimum()) : 0;
        int filled = int(std::max(0.0, std::min(1.0, fraction)) * w());
        if (filled > 0) FillRounded(x(), y(), std::max(filled, 2 * kRadius), h(), kRadius, kAccent);
        fl_color(FL_WHITE);
        fl_font(labelfont(), labelsize());
        fl_draw(label(), x(), y(), w(), h(), FL_ALIGN_CENTER);
    }
};

// a scroll bar that is only a rounded thumb on the log's own background, brighter under the pointer and while dragged;
// it moves as FLTK's does (the same thumb size and position)
class FlatScrollbar : public Fl_Scrollbar {
public:
    FlatScrollbar() : Fl_Scrollbar(0, 0, 1, 1) {}

    int handle(int event) override {
        switch (event) {
            case FL_ENTER:
            case FL_LEAVE:
                hover_ = event == FL_ENTER;
                redraw();
                return 1;
            case FL_PUSH:
            case FL_DRAG:
            case FL_RELEASE: {
                int result = Fl_Slider::handle(event, x(), y(), w(), h());
                redraw();
                return result;
            }
            default: return Fl_Scrollbar::handle(event);
        }
    }

    void draw() override {
        fl_rectf(x(), y(), w(), h(), kLog);
        const int length = horizontal() ? w() : h(), thick = horizontal() ? h() : w();
        int thumb = length, offset = 0;
        if (minimum() != maximum()) {
            thumb = std::min(length, std::max(int(slider_size() * length + 0.5), thick / 2 + 1));
            double at = std::max(0.0, std::min(1.0, (value() - minimum()) / (maximum() - minimum())));
            offset = int(at * (length - thumb) + 0.5);
        }
        const int inset = 2, size = thick - 2 * inset;
        Fl_Color c = hover_ || Fl::pushed() == this ? fl_rgb_color(0x68, 0x68, 0x68) : fl_rgb_color(0x4c, 0x4c, 0x4c);
        if (horizontal()) FillRounded(x() + offset, y() + inset, thumb, size, size / 2, c);
        else FillRounded(x() + inset, y() + offset, size, thumb, size / 2, c);
    }

private:
    bool hover_ = false;
};

// the log, with that scroll bar in place of FLTK's
class LogView : public Fl_Text_Display {
public:
    LogView(int x, int y, int w, int h) : Fl_Text_Display(x, y, w, h) {
        begin();
        remove(mVScrollBar);
        delete mVScrollBar;
        mVScrollBar = new FlatScrollbar();
        mVScrollBar->callback(reinterpret_cast<Fl_Callback*>(v_scrollbar_cb), this);
        end();
        scrollbar_width(12);
    }
};

// a list to click in, drawn as the log is for its scroll bar (FLTK's browsers can't take another): a line for each
// section of the licences' text, which a click shows in that view, alone
class SectionList : public LogView {
public:
    using LogView::LogView;

    // the sections: this program's own, then every paragraph that opens with a name and its address, as
    // THIRD_PARTY.txt's do (the Trebuchet MS one has none)
    void Fill(const std::string& text, Fl_Text_Display* view) {
        view_ = view;
        text_ = text;
        std::string names;
        auto add = [&](const std::string& name, size_t at) {
            if (!names.empty()) names += '\n';
            names += name;
            starts_.push_back(int(at));
        };
        add("Live & Recompiled: GNU General Public License", 0);
        bool after_blank = true;
        for (size_t at = 0; at < text.size();) {
            size_t end = std::min(text.find('\n', at), text.size());
            const std::string line = text.substr(at, end - at);
            size_t url = line.find(" (https://");
            if (url == std::string::npos && line.starts_with("Trebuchet MS (")) url = line.find(" (");
            if (after_blank && url != std::string::npos) add(line.substr(0, url), at);
            after_blank = line.empty();
            at = end + 1;
        }
        buffer()->text(names.c_str());
        Show(0);
    }

    int handle(int event) override {
        if (Fl::event_inside(mVScrollBar) || event == FL_MOUSEWHEEL) return LogView::handle(event);
        switch (event) {
            case FL_ENTER:
            case FL_MOVE: window()->cursor(FL_CURSOR_DEFAULT); return 1;  // not the text's I-beam
            case FL_PUSH: Pick(); return 1;
            case FL_DRAG:
            case FL_RELEASE: return 1;
            default: return LogView::handle(event);
        }
    }

private:
    void Pick() {
        const int at = buffer()->line_start(xy_to_position(Fl::event_x(), Fl::event_y()));
        const size_t n = size_t(buffer()->count_lines(0, at));
        if (n < starts_.size()) Show(n);
    }

    // section n's line marked, and its text, from the top, in the view
    void Show(size_t n) {
        const int at = buffer()->skip_lines(0, int(n));
        buffer()->select(at, buffer()->line_end(at));

        const size_t from = starts_[n];
        size_t to = n + 1 < starts_.size() ? size_t(starts_[n + 1]) : text_.size();
        // the program's own licence ends at package.cmake's rule, before THIRD_PARTY.txt's title
        if (n == 0) to = std::min(to, text_.find("\n" + std::string(80, '-') + "\n"));
        // without the blank lines and rules before the next one
        while (to > from && (text_[to - 1] == '\n' || text_[to - 1] == '-')) to--;
        view_->buffer()->text(text_.substr(from, to - from).c_str());
        view_->scroll(1, 0);
    }

    Fl_Text_Display* view_ = nullptr;
    std::string text_;         // all the licences
    std::vector<int> starts_;  // where each line's section starts in it
};

// a rounded box with room before the text, for the inputs and the log
const Fl_Boxtype kInsetBox = FL_FREE_BOXTYPE;
void DrawInset(int x, int y, int w, int h, Fl_Color c) {
    FillRounded(x, y, w, h, kRadius, c);
    OutlineRounded(x, y, w, h, kRadius, fl_color_average(c, FL_WHITE, 0.88f));
}

// the build's text into the log, on the window's thread: \r goes back to the start of the line (progress counters)
void Flush(void*) {
    std::string text;
    {
        std::lock_guard<std::mutex> g(g_ui->lock);
        text.swap(g_ui->pending);
    }
    Window& u = *g_ui;
    for (char c : text) {
        if (c == '\r') {
            u.overwrite = true;
            continue;
        }
        if (u.overwrite) {
            int end = u.text->length();
            u.text->remove(u.text->line_start(end), end);
            u.overwrite = false;
        }
        u.text->append(std::string(1, c).c_str());
    }
    u.log->insert_position(u.text->length());
    u.log->show_insert_position();
}

void ShowProgress(void*) {
    double fraction;
    {
        std::lock_guard<std::mutex> g(g_ui->lock);
        fraction = g_ui->progress;
    }
    static char label[16];
    std::snprintf(label, sizeof(label), "%d%%", int(fraction * 100));
    g_ui->bar->value(float(fraction));
    g_ui->bar->label(label);
    g_ui->bar->redraw();
}

void Progressed(double fraction) {
    {
        std::lock_guard<std::mutex> g(g_ui->lock);
        g_ui->progress = fraction;
    }
    Fl::awake(ShowProgress, nullptr);
}

void Sink(const char* text) {
    {
        std::lock_guard<std::mutex> g(g_ui->lock);
        g_ui->pending += text;
    }
    Fl::awake(Flush, nullptr);
}

// an APK is built, for the phone or the headset
bool ForAndroid(const Window& u) { return u.for_android->value() || u.for_quest->value(); }

Options Read(Window& u) {
    Options o = u.opt;
    o.source = ToPath(u.source.input->value());
    o.work = ToPath(u.work.input->value());
    o.game_dir = ToPath(u.game.input->value());
    o.out_dir = ToPath(u.out.input->value());
    o.android = ForAndroid(u);
    o.quest = u.for_quest->value();
    o.no_obb = u.no_obb->value();
    o.sign = !u.unsigned_apk->value();
    o.portable = u.portable->value();
    o.keep = u.keep->value();
    o.debug_features = u.debug->value();
    o.shortcut = !o.android && u.shortcut->value();
    o.stereo = kStereo[std::max(u.stereo->value(), 0)].key;
    return o;
}

// the game folder chosen: whether it holds a game, and its own copy of the game's files as the source
void Target(Window& u) {
    u.existing = FindExisting(Read(u));
    const fs::path& own = u.existing.source;
    if (u.auto_source) u.source.input->value(ToUtf8(own.empty() ? u.found_source : own).c_str());
}

void Refresh(Window& u) {
    const bool android = ForAndroid(u);
    const char* action = !u.existing.game ? "Start" : u.existing.current ? "Repair" : "Update";
    if (!u.running) u.install->label(android ? u.built ? "Built" : "Build APK" : u.built ? "Play" : action);
    Probe p = CheckSource(Read(u));
    u.status->copy_label(p.text.c_str());
    u.status->labelcolor(p.ok ? kOk : kBad);
    u.status->redraw();
    u.install->activate();
    // once built, the button plays the game; there is nothing to do with an APK here
    if ((!p.ok && !u.built) || u.running || (android && u.built)) u.install->deactivate();
    if (!android && u.existing.game && !u.built && !u.running) u.play->show();
    else u.play->hide();
}

// the button at the left: "Back" while a log that is done with shows, "Licenses" otherwise
void LeftButton(Window& u) {
    const bool back = u.log->visible() && !u.running;
    u.left->label(back ? "Back" : "Licenses");
    if (back || !u.kit.licenses.empty()) u.left->activate();
    else u.left->deactivate();
    u.left->redraw();
}

// the log in the choices' place, and back
void ShowLog(Window& u, bool on) {
    if (on) {
        u.options->hide();
        u.log->show();
    } else {
        u.log->hide();
        u.options->show();
    }
    LeftButton(u);
    u.win->redraw();
}

void Lock(Window& u, bool busy) {
    for (Fl_Widget* w : {static_cast<Fl_Widget*>(u.source.input), static_cast<Fl_Widget*>(u.source.browse),
                         static_cast<Fl_Widget*>(u.source.browse_file), static_cast<Fl_Widget*>(u.work.input),
                         static_cast<Fl_Widget*>(u.work.browse), static_cast<Fl_Widget*>(u.game.input),
                         static_cast<Fl_Widget*>(u.game.browse),
                         static_cast<Fl_Widget*>(u.portable), static_cast<Fl_Widget*>(u.keep),
                         static_cast<Fl_Widget*>(u.debug), static_cast<Fl_Widget*>(u.shortcut),
                         static_cast<Fl_Widget*>(u.out.input), static_cast<Fl_Widget*>(u.out.browse),
                         static_cast<Fl_Widget*>(u.unsigned_apk), static_cast<Fl_Widget*>(u.no_obb),
                         static_cast<Fl_Widget*>(u.for_here), static_cast<Fl_Widget*>(u.for_android),
                         static_cast<Fl_Widget*>(u.for_quest)}) {
        if (busy) w->deactivate();
        else w->activate();
    }
    if (!u.kit.android) {
        u.for_android->deactivate();
        u.for_quest->deactivate();
    }
}

void Finished(void*) {
    Window& u = *g_ui;
    if (u.worker.joinable()) u.worker.join();
    u.running = false;
    u.built = u.build_ok;
    if (u.built && !ForAndroid(u)) u.exe = Read(u).game_dir / u.kit.game;
    Lock(u, false);
    u.existing = FindExisting(Read(u));
    u.close->label("Close");
    u.close->activate();
    Refresh(u);
    LeftButton(u);
    if (u.close_when_done) u.win->hide();
}

// the finished game, on its own: it keeps running after this window closes
void Launch(const fs::path& exe, const std::string& stereo) {
#ifdef _WIN32
    std::wstring cmd = L"\"" + exe.wstring() + L"\"", dir = exe.parent_path().wstring();
    if (!stereo.empty()) cmd += L" --stereo " + std::wstring(stereo.begin(), stereo.end());
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, dir.c_str(), &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
#else
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        if (chdir(exe.parent_path().c_str()) == 0) {
            if (stereo.empty()) execl(exe.c_str(), exe.c_str(), (char*)nullptr);
            else execl(exe.c_str(), exe.c_str(), "--stereo", stereo.c_str(), (char*)nullptr);
        }
        _exit(127);
    }
    if (pid > 0) {
        std::thread([pid]() { waitpid(pid, nullptr, 0); }).detach();  // no zombie when it quits
    }
#endif
}

void Start(Fl_Widget*, void*) {
    Window& u = *g_ui;
    if (u.running) return;
    if (u.built && !ForAndroid(u)) {
        Launch(u.exe, Read(u).stereo);
        u.win->hide();
        return;
    }
    u.running = true;
    Lock(u, true);
    u.install->label("Working ...");
    u.install->deactivate();
    u.text->text("");
    ShowLog(u, true);
    u.close->label("Cancel");
    Progressed(0);
    Options o = Read(u);
    u.worker = std::thread([o]() {
        g_ui->build_ok = Build(o);
        Fl::awake(Finished, nullptr);
    });
}

// the licences in the form's place, and back
void ToggleLicenses(Fl_Widget*, void*) {
    Window& u = *g_ui;
    const bool on = !u.licenses->visible();
    if (on) {
        u.form->hide();
        u.licenses->show();
    } else {
        u.licenses->hide();
        u.form->show();
    }
    u.win->redraw();
}

void LeftClicked(Fl_Widget* w, void* data) {
    Window& u = *g_ui;
    if (u.log->visible() && !u.running) ShowLog(u, false);
    else ToggleLicenses(w, data);
}

void Play(Fl_Widget*, void*) {
    const Options o = Read(*g_ui);
    Launch(o.game_dir / g_ui->kit.game, o.stereo);
    g_ui->win->hide();
}

// a folder or file into the input beside the button
void Browse(Row& row, bool file) {
    Fl_Native_File_Chooser chooser;
    chooser.type(file ? Fl_Native_File_Chooser::BROWSE_FILE : Fl_Native_File_Chooser::BROWSE_DIRECTORY);
    chooser.options(Fl_Native_File_Chooser::NEW_FOLDER);
    std::string current = row.input->value();
    if (!current.empty()) chooser.preset_file(current.c_str());
    if (chooser.show() != 0 || !chooser.filename()) return;
    row.input->value(chooser.filename());
    row.input->do_callback();
}

void Changed(Fl_Widget* w, void*) {
    Window& u = *g_ui;
    if (u.running) return;
    u.built = false;
    if (w == u.source.input) u.auto_source = !*u.source.input->value();
    else if (w == u.game.input) Target(u);
    Refresh(u);
}

// the folder row and the check boxes of the target chosen
void Layout(Window& u) {
    const bool android = ForAndroid(u);
    auto show = [](Fl_Widget* w, bool on) {
        if (on) w->show();
        else w->hide();
    };
    for (Fl_Widget* w : {static_cast<Fl_Widget*>(u.game.label), static_cast<Fl_Widget*>(u.game.input),
                         static_cast<Fl_Widget*>(u.game.browse)})
        show(w, !android);
    for (Fl_Widget* w : {static_cast<Fl_Widget*>(u.out.label), static_cast<Fl_Widget*>(u.out.input),
                         static_cast<Fl_Widget*>(u.out.browse)})
        show(w, android);
    show(u.shortcut, !android);
    show(u.portable, !android);
    show(u.unsigned_apk, android);
    show(u.no_obb, u.for_quest->value());
    u.out.label->label(u.for_quest->value()
                           ? "Output folder: for LiveAndRecompiled-quest.apk and its game file, to sideload with SideQuest"
                           : "Output folder: for LiveAndRecompiled.apk, to install on your device");
    show(u.stereo_label, !android);
    show(u.stereo, !android);
    // from the folder row as it stands: the window moves its widgets when its height changes, a fixed place would not follow
    int y = u.game.input->y() + u.game.input->h() + 20;
    if (!android) {
        u.stereo_label->position(u.stereo_label->x(), y);
        u.stereo->position(u.stereo->x(), y);
        y += u.stereo->h() + 8;
    }
    for (Fl_Widget* w : {static_cast<Fl_Widget*>(u.shortcut), static_cast<Fl_Widget*>(u.portable),
                         static_cast<Fl_Widget*>(u.keep), static_cast<Fl_Widget*>(u.debug),
                         static_cast<Fl_Widget*>(u.unsigned_apk), static_cast<Fl_Widget*>(u.no_obb)}) {
        if (!w->visible()) continue;
        w->position(w->x(), y);
        y += w->h();
    }
    u.win->redraw();
}

void Retarget(Fl_Widget*, void*) {
    Window& u = *g_ui;
    if (u.running) return;
    u.built = false;
    Layout(u);
    Refresh(u);
}

void OnClose(Fl_Widget*, void*) {
    Window& u = *g_ui;
    if (!u.running) {
        u.win->hide();
        return;
    }
    u.close_when_done = true;  // the build stops at its next step
    Cancel();
    u.close->label("Cancelling ...");
    u.close->deactivate();
}

}  // namespace

int RunWindow(const Options& defaults) {
    Window u;
    g_ui = &u;
    u.opt = defaults;
    u.kit = ReadKit();
    Fl::lock();
    Fl::scheme("gleam");
    Fl::background(0x22, 0x22, 0x22);
    Fl::background2(0x2e, 0x2e, 0x2e);
    Fl::foreground(0xe8, 0xe8, 0xe8);
    Fl::set_color(FL_SELECTION_COLOR, 0x4c, 0x8d, 0xff);
    Fl::set_boxtype(kInsetBox, DrawInset, 8, 4, 16, 8);

    const int W = 600, H = 967, M = 22, label_h = 22, row_h = 32, browse_w = 100;
    const int art_h = 335;  // where the sheet starts, over the art
    const int caption_w = 46, caption_h = 32;
    // the window shrinks until the sheet has covered all the art but the caption buttons' strip
    const int min_h = H - (art_h - caption_h);
    static const char* const kTitle = "Live & Recompiled Setup";
    auto* win = new SetupWindow(W, H, kTitle);
    u.win = win;
    u.win->color(kBackground);
    u.win->callback(OnClose);
    // the exe's own icon on Windows (app/icon/icon.rc), at the system's two sizes; the embedded picture elsewhere
#ifdef _WIN32
    HINSTANCE inst = GetModuleHandleW(nullptr);
    auto load = [&](int metric_x, int metric_y) {
        return (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(metric_x),
            GetSystemMetrics(metric_y), LR_DEFAULTCOLOR);
    };
    HICON big = load(SM_CXICON, SM_CYICON), small = load(SM_CXSMICON, SM_CYSMICON);
    if (big || small) u.win->icons(big, small);  // copied
    if (big) DestroyIcon(big);
    if (small) DestroyIcon(small);
#else
    Fl_RGB_Image icon(app::kIcon, app::kIconSize, app::kIconSize, 4);
    u.win->icon(&icon);  // copied
#endif
    auto* backdrop = new DragArea(W, H, art_h);
    g_backdrop = backdrop;
    const bool own_title_bar = OwnTitleBar();
    if (own_title_bar) {
        backdrop->drags = true;
#ifndef __APPLE__
        u.win->border(0);
#endif
#ifndef __APPLE__
        g_frame = true;
#endif
        backdrop->min_h = min_h, backdrop->max_h = H;
#ifndef __APPLE__
        win->grip = true;
#endif
        auto* minimize = new CaptionButton(W - 2 * caption_w, 0, caption_w, caption_h, false);
        minimize->callback([](Fl_Widget* w, void*) { w->window()->iconize(); });
        auto* close = new CaptionButton(W - caption_w, 0, caption_w, caption_h, true);
        close->callback(OnClose);
    }
    int y = art_h + M;
    auto* title = new Fl_Box(M - 3, y, W - 2 * M, 34, nullptr);
    title->label(kTitle);
    title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    title->labelfont(FL_HELVETICA_BOLD);
    title->labelsize(22);
    title->labelcolor(kText);
    // the build's version (git describe, cmake/version.cmake), as the release archives are named, at the title's right
    auto* version = new Fl_Box(M, y, W - 2 * M, 34, XBE_VERSION);
    version->align(FL_ALIGN_RIGHT | FL_ALIGN_INSIDE);
    version->labelcolor(kMuted);
    version->labelsize(13);
    y += 48;
    const int body_y = y;
    u.form = new Fl_Group(0, body_y, W, H - body_y);
    // room for the source, the folders and the most boxes a target shows (four), down to the buttons
    const int buttons_y = H - M - 24 - 20 - row_h;
    u.options = new Fl_Group(0, body_y, W, buttons_y - body_y);

    // what to build for, this computer by default
#ifdef _WIN32
    const char* here_label = "Windows";
#elif defined(__APPLE__)
    const char* here_label = "macOS";
#else
    const char* here_label = "Linux";
#endif
    auto* target = new Fl_Box(M - 3, y, 80, row_h, "Build for:");
    target->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    target->labelcolor(kMuted);
    target->labelsize(13);
    u.for_here = new RadioButton(M + 80, y, 110, row_h, here_label);
    u.for_android = new RadioButton(M + 206, y, 120, row_h, "Android");
    u.for_quest = new RadioButton(M + 332, y, 130, row_h, "Meta Quest");
    for (Fl_Button* b : {u.for_here, u.for_android, u.for_quest}) {
        b->labelcolor(kText);
        b->labelsize(13);
        b->callback(Retarget);
    }
    (defaults.quest ? u.for_quest : defaults.android ? u.for_android : u.for_here)->value(1);
    if (!u.kit.android) {
        u.for_android->deactivate();
        u.for_quest->deactivate();
    }
    y += row_h + 12;

    auto row = [&](Row& r, const char* name, const fs::path& value, bool two) {
        auto* l = new Fl_Box(M - 3, y, W - 2 * M, label_h, name);
        r.label = l;
        l->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        l->labelcolor(kMuted);
        l->labelsize(13);
        y += label_h;
        int buttons = two ? 2 * browse_w + 8 : browse_w;
        r.input = new Fl_Input(M, y, W - 2 * M - buttons - 8, row_h);
        r.input->value(ToUtf8(value).c_str());
        r.input->color(kField);
        r.input->textcolor(kText);
        r.input->cursor_color(kText);
        r.input->box(kInsetBox);
        r.input->when(FL_WHEN_CHANGED);
        r.input->callback(Changed);
        int x = W - M - buttons;
        if (two) {
            r.browse_file = new FlatButton(x, y, browse_w, row_h, "File ...");
            r.browse_file->color(kButton);
            r.browse_file->labelcolor(kText);
            r.browse_file->callback([](Fl_Widget*, void*) { Browse(g_ui->source, true); });
            x += browse_w + 8;
        }
        r.browse = new FlatButton(x, y, browse_w, row_h, two ? "Folder ..." : "Browse ...");
        r.browse->color(kButton);
        r.browse->labelcolor(kText);
        y += row_h;
    };

    row(u.source, "Your copy of the game: DefaultPackage, disc image (.iso) or extracted folder", defaults.source, true);
    u.source.browse->callback([](Fl_Widget*, void*) { Browse(g_ui->source, false); });
    u.status = new ArtText(M - 3, y + 2, W - 2 * M, label_h, "");
    u.status->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    u.status->labelsize(13);
    y += label_h + 18;

    row(u.work, "Working folder: for Setup's compiler (about 400 MB) and temporary files", defaults.work, false);
    u.work.browse->callback([](Fl_Widget*, void*) { Browse(g_ui->work, false); });
    y += 18;
    const int target_y = y;
    row(u.game, "Game folder: where Setup puts the finished game and its data files", defaults.game_dir, false);
    u.game.browse->callback([](Fl_Widget*, void*) { Browse(g_ui->game, false); });
    y = target_y;
    row(u.out, "Output folder: for LiveAndRecompiled.apk, to install on your device", defaults.out_dir, false);
    u.out.browse->callback([](Fl_Widget*, void*) { Browse(g_ui->out, false); });
    y += 20;
    u.checks_y = y;

    // what Play starts the game with; the game's own menu has the same choice, with the depth's settings
    u.stereo_label = new Fl_Box(M - 3, y, 150, row_h, "Stereoscopic 3D");
    u.stereo_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    u.stereo_label->labelcolor(kMuted);
    u.stereo_label->labelsize(13);
    u.stereo = new FlatChoice(M + 150, y, W - 2 * M - 150, row_h);
    for (const Stereo& o : kStereo) {
        u.stereo->add(o.label);
        if (defaults.stereo == o.key) u.stereo->value(u.stereo->size() - 2);  // size counts the list's end too
    }
    u.stereo->color(kField);
    u.stereo->textcolor(kText);
    u.stereo->labelcolor(kText);
    u.stereo->textsize(13);
    y += row_h + 8;

#ifdef _WIN32
    const char* shortcut_label = "Add a desktop icon";
#elif defined(__APPLE__)
    const char* shortcut_label = "Add the game to Applications";
#else
    const char* shortcut_label =
        shortcut::OnSteamDeck() ? "Add the game to Steam" : "Add the game to the applications menu";
#endif
    u.shortcut = new CheckBox(M, y, W - 2 * M, row_h, shortcut_label);
    u.shortcut->value(defaults.shortcut);
    u.shortcut->labelcolor(kMuted);
    u.shortcut->labelsize(13);
    y += row_h;

    u.portable = new CheckBox(M, y, W - 2 * M, row_h, "Keep settings and data in the game folder");
    u.portable->value(defaults.portable);
    u.portable->labelcolor(kMuted);
    u.portable->labelsize(13);
    y += row_h;

    u.keep = new CheckBox(M, y, W - 2 * M, row_h, "Keep temporary files (for troubleshooting)");
    u.keep->value(defaults.keep);
    u.keep->labelcolor(kMuted);
    u.keep->labelsize(13);
    y += row_h;

    u.debug = new CheckBox(M, y, W - 2 * M, row_h, "Include debug features");
    u.debug->value(defaults.debug_features);
    u.debug->labelcolor(kMuted);
    u.debug->labelsize(13);
    y += row_h;

    u.unsigned_apk = new CheckBox(M, y, W - 2 * M, row_h, "Don't sign the APK");
    u.unsigned_apk->value(!defaults.sign);
    u.unsigned_apk->labelcolor(kMuted);
    u.unsigned_apk->labelsize(13);
    u.unsigned_apk->callback(Changed);

    u.no_obb = new CheckBox(M, y + row_h, W - 2 * M, row_h, "Don't generate the .obb game file (make the APK only)");
    u.no_obb->value(defaults.no_obb);
    u.no_obb->labelcolor(kMuted);
    u.no_obb->labelsize(13);
    u.no_obb->callback(Changed);
    u.options->end();
    y = buttons_y;

    u.left = new FlatButton(M, y, browse_w, row_h, "Licenses");
    u.left->color(kButton);
    u.left->labelcolor(kText);
    u.left->callback(LeftClicked);
    u.play = new FlatButton(W - M - browse_w - 8 - 150 - 8 - 150, y, 150, row_h, "Play");
    u.play->callback(Play);
    u.play->color(kButton);
    u.play->labelcolor(kText);
    u.play->labelfont(FL_HELVETICA_BOLD);
    u.install = new FlatButton(W - M - browse_w - 8 - 150, y, 150, row_h, "Start");
    u.install->callback(Start);
    u.install->color(kAccent);
    u.install->labelcolor(FL_WHITE);
    u.install->labelfont(FL_HELVETICA_BOLD);
    u.close = new FlatButton(W - M - browse_w, y, browse_w, row_h, "Cancel");
    u.close->color(kButton);
    u.close->labelcolor(kText);
    u.close->callback(OnClose);
    y += row_h + 20;

    u.bar = new ProgressBar(M, y, W - 2 * M, 24);
    u.bar->minimum(0);
    u.bar->maximum(1);
    u.bar->value(0);

    u.text = new Fl_Text_Buffer();
    u.log = new LogView(M, body_y, W - 2 * M, buttons_y - 12 - body_y);
    u.log->buffer(u.text);
    u.log->box(kInsetBox);
    u.log->color(kLog);
    u.log->textcolor(kText);
    u.log->textfont(FL_COURIER);
    u.log->textsize(12);
    u.log->wrap_mode(Fl_Text_Display::WRAP_AT_BOUNDS, 0);
    u.log->hide();
    u.form->end();

    u.licenses = new Fl_Group(0, body_y, W, H - body_y);
    auto* license_text = new Fl_Text_Buffer();
    const int list_h = 180;
    auto* sections = new SectionList(M, body_y, W - 2 * M, list_h);
    sections->buffer(new Fl_Text_Buffer());
    sections->box(kInsetBox);
    sections->color(kField);
    sections->textcolor(kText);
    sections->textsize(13);
    sections->scrollbar_align(FL_ALIGN_RIGHT);  // no horizontal bar, which would be FLTK's own
    const int text_y = body_y + list_h + 12;
    auto* view = new LogView(M, text_y, W - 2 * M, H - text_y - M - row_h - 12);
    view->buffer(license_text);
    view->box(kInsetBox);
    view->color(kLog);
    view->textcolor(kText);
    view->textfont(FL_COURIER);
    view->textsize(12);
    view->wrap_mode(Fl_Text_Display::WRAP_AT_BOUNDS, 0);
    sections->Fill(u.kit.licenses, view);
    auto* back = new FlatButton(W - M - browse_w, H - M - row_h, browse_w, row_h, "Back");
    back->color(kButton);
    back->labelcolor(kText);
    back->callback(ToggleLicenses);
    u.licenses->end();
    u.licenses->hide();
    // a fixed size and its own app id: tiling window managers and compositors float such a window, and a rule can match
    // the id (WM_CLASS on X11, app_id on Wayland)
    // the height only moves with a title bar of its own; a window the system frames keeps the one it was laid out for
    win->follows_foot = own_title_bar;
    // a group stretches its children with itself unless told otherwise: nothing moves but what resize() above moves
    win->resizable(nullptr);
    u.win->size_range(W, own_title_bar ? min_h : H, W, H);
    u.win->xclass("conker-setup");
    u.win->end();
    Layout(u);

    if (!u.kit.error.empty()) {
        u.text->text((u.kit.error + "\n").c_str());
        u.install->deactivate();
        ShowLog(u, true);
    }
    LeftButton(u);
    SetSink(Sink);
    SetProgress(Progressed);
    u.auto_source = defaults.source.empty() || defaults.source_found;
    if (defaults.source_found) u.found_source = defaults.source;
    Target(u);
    Refresh(u);
#ifndef __APPLE__
    // a window without a frame is not placed by every system: centred (Wayland places it itself)
    if (own_title_bar) {
        int sx, sy, sw, sh;
        Fl::screen_work_area(sx, sy, sw, sh);
        u.win->position(sx + std::max(0, (sw - W) / 2), sy + std::max(0, (sh - H) / 2));
    }
#endif
    u.win->show();
    if (own_title_bar) HideTitleBar(u.win, min_h);
    int code = Fl::run();
    if (u.worker.joinable()) u.worker.join();
    SetSink(nullptr);
    SetProgress(nullptr);
    return code;
}

}  // namespace setup
