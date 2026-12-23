// Host window on SDL3 (Linux): the same behaviour as window.cpp, with keys reported as Windows
// virtual-key codes (the bindings' vocabulary).
#include "runtime/gpu/window.h"

#include <SDL3/SDL.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <mutex>
#include <thread>

#include "runtime/config.h"
#include "runtime/game/menu_mouse.h"
#include "runtime/gpu/d3d11_device.h"
#include "runtime/gpu/input_hooks.h"
#include "runtime/gpu/menu_cursor.h"
#include "runtime/input.h"
#include "runtime/log.h"
#include "runtime/settings.h"
#include "runtime/sysdialog.h"
#include "runtime/ui/overlay.h"

namespace rt::gpu {
namespace {

// Letters and digits follow the keyboard layout (as Windows' virtual keys do); every other key
// is taken by its position on a US keyboard. 0: a key the game has no name for.
u32 virtual_key(SDL_Scancode sc, SDL_Keycode key) {
  if (key >= 'a' && key <= 'z') return u32(key - 'a' + 'A');
  if (key >= '0' && key <= '9') return u32(key);
  if (sc >= SDL_SCANCODE_F1 && sc <= SDL_SCANCODE_F12) return VK_F1 + u32(sc - SDL_SCANCODE_F1);
  if (sc >= SDL_SCANCODE_F13 && sc <= SDL_SCANCODE_F24) return VK_F1 + 12 + u32(sc - SDL_SCANCODE_F13);
  if (sc >= SDL_SCANCODE_KP_1 && sc <= SDL_SCANCODE_KP_9) return VK_NUMPAD0 + 1 + u32(sc - SDL_SCANCODE_KP_1);
  switch (sc) {
    case SDL_SCANCODE_BACKSPACE: return VK_BACK;
    case SDL_SCANCODE_TAB: return VK_TAB;
    case SDL_SCANCODE_RETURN: case SDL_SCANCODE_KP_ENTER: return VK_RETURN;
    case SDL_SCANCODE_LSHIFT: case SDL_SCANCODE_RSHIFT: return VK_SHIFT;
    case SDL_SCANCODE_LCTRL: case SDL_SCANCODE_RCTRL: return VK_CONTROL;
    case SDL_SCANCODE_LALT: case SDL_SCANCODE_RALT: return VK_MENU;
    case SDL_SCANCODE_CAPSLOCK: return VK_CAPITAL;
    case SDL_SCANCODE_ESCAPE: return VK_ESCAPE;
    case SDL_SCANCODE_SPACE: return VK_SPACE;
    case SDL_SCANCODE_PAGEUP: return VK_PRIOR;
    case SDL_SCANCODE_PAGEDOWN: return VK_NEXT;
    case SDL_SCANCODE_END: return VK_END;
    case SDL_SCANCODE_HOME: return VK_HOME;
    case SDL_SCANCODE_LEFT: return VK_LEFT;
    case SDL_SCANCODE_UP: return VK_UP;
    case SDL_SCANCODE_RIGHT: return VK_RIGHT;
    case SDL_SCANCODE_DOWN: return VK_DOWN;
    case SDL_SCANCODE_INSERT: return VK_INSERT;
    case SDL_SCANCODE_DELETE: return VK_DELETE;
    case SDL_SCANCODE_KP_0: return VK_NUMPAD0;
    case SDL_SCANCODE_KP_MULTIPLY: return VK_MULTIPLY;
    case SDL_SCANCODE_KP_PLUS: return VK_ADD;
    case SDL_SCANCODE_KP_MINUS: return VK_SUBTRACT;
    case SDL_SCANCODE_KP_PERIOD: return VK_DECIMAL;
    case SDL_SCANCODE_KP_DIVIDE: return VK_DIVIDE;
    case SDL_SCANCODE_SEMICOLON: return VK_OEM_1;
    case SDL_SCANCODE_EQUALS: return VK_OEM_PLUS;
    case SDL_SCANCODE_COMMA: return VK_OEM_COMMA;
    case SDL_SCANCODE_MINUS: return VK_OEM_MINUS;
    case SDL_SCANCODE_PERIOD: return VK_OEM_PERIOD;
    case SDL_SCANCODE_SLASH: return VK_OEM_2;
    case SDL_SCANCODE_GRAVE: return VK_OEM_3;
    case SDL_SCANCODE_LEFTBRACKET: return VK_OEM_4;
    case SDL_SCANCODE_BACKSLASH: return VK_OEM_5;
    case SDL_SCANCODE_RIGHTBRACKET: return VK_OEM_6;
    case SDL_SCANCODE_APOSTROPHE: return VK_OEM_7;
    default: return 0;
  }
}

// RAWMOUSE usButtonFlags (input_mouse_raw): bit 2i is button i down, bit 2i + 1 button i up.
constexpr u16 kRawWheel = 0x0400;
u16 raw_button_flag(int button, bool down) { return u16((down ? 1u : 2u) << (2 * button)); }

// SDL's buttons (1 left, 2 middle, 3 right, 4 back, 5 forward) as the runtime's (0 left, 1 right,
// 2 middle, 3 back, 4 forward); -1 for others.
int mouse_button(u8 sdl_button) {
  switch (sdl_button) {
    case SDL_BUTTON_LEFT: return 0;
    case SDL_BUTTON_RIGHT: return 1;
    case SDL_BUTTON_MIDDLE: return 2;
    case SDL_BUTTON_X1: return 3;
    case SDL_BUTTON_X2: return 4;
    default: return -1;
  }
}

SDL_Window* g_window = nullptr;
std::atomic<bool> g_close{false};
bool g_alive = false;
std::thread::id g_thread;
std::atomic<bool> g_mouse_captured{false};
std::atomic<bool> g_fullscreen{false};
// F1 gave the mouse back in gameplay: mouse look waits for a click into the game, F1 again or the
// next stretch of gameplay (window thread).
bool g_user_released = false;
bool g_focused = false;
bool g_text_input = false;
float g_pointer_x = -1, g_pointer_y = -1;
float g_rest_x = 0, g_rest_y = 0;  // fractions of a count left from relative motion
std::atomic<bool> g_want_capture_change{false}, g_want_capture{false}, g_want_cursor{false}, g_exclusive_left{false};
SDL_Cursor* g_menu_cursor = nullptr;
float g_menu_cursor_scale = 0;
SDL_Cursor* g_arrow = nullptr;

float pixel_density() { return g_window ? SDL_GetWindowPixelDensity(g_window) : 1.0f; }

void set_mouse_capture(bool on) {
  if (on == g_mouse_captured) return;
  g_mouse_captured = on;
  if (!input_isolated()) SDL_SetWindowRelativeMouseMode(g_window, on);
  g_rest_x = g_rest_y = 0;
  input_mouse_capture(on);
}

SDL_Cursor* make_menu_cursor(float scale) {
  const int n = int(std::lround(32 * scale));
  std::vector<u32> image = menu_cursor_image(n);
  for (u32& p : image) {  // SDL takes straight alpha
    u32 a = p >> 24;
    if (!a) continue;
    auto c = [&](int shift) { return std::min(255u, (((p >> shift) & 0xff) * 255 + a / 2) / a) << shift; };
    p = (a << 24) | c(16) | c(8) | c(0);
  }
  SDL_Surface* s = SDL_CreateSurfaceFrom(n, n, SDL_PIXELFORMAT_ARGB8888, image.data(), n * 4);
  if (!s) return nullptr;
  int hot = std::max(0, int(std::lround(scale)));
  SDL_Cursor* c = SDL_CreateColorCursor(s, hot, hot);
  SDL_DestroySurface(s);
  return c;
}

// The cursor over the client area, as client_cursor() in window.cpp: the menu cursor, the arrow
// in gameplay after F1, none otherwise.
void refresh_cursor() {
  if (g_mouse_captured && !input_isolated()) return;  // relative mode hides it
  bool menu = sysdlg::shown() ? sysdlg::cursor_wanted() : game::menu_cursor_visible() || ui::is_open();
  if (menu) {
    float scale = SDL_GetWindowDisplayScale(g_window);
    if (!g_menu_cursor || scale != g_menu_cursor_scale) {
      if (g_menu_cursor) SDL_DestroyCursor(g_menu_cursor);
      g_menu_cursor = make_menu_cursor(scale > 0 ? scale : 1);
      g_menu_cursor_scale = scale;
    }
    SDL_SetCursor(g_menu_cursor ? g_menu_cursor : g_arrow);
    SDL_ShowCursor();
  } else if (g_user_released && game::input_context() == game::InputContext::Gameplay) {
    SDL_SetCursor(g_arrow);
    SDL_ShowCursor();
  } else {
    SDL_HideCursor();
  }
}

void set_fullscreen(bool on) {
  if (on == g_fullscreen || !g_window) return;
  SDL_SetWindowFullscreenMode(g_window, nullptr);  // borderless on the desktop's own mode
  if (!SDL_SetWindowFullscreen(g_window, on)) {
    LOG_W("gpu", "window: fullscreen change failed (%s)", SDL_GetError());
    return;
  }
  g_fullscreen = on;
  LOG_I("gpu", "window: %s", on ? "borderless fullscreen" : "windowed");
}

std::vector<Monitor> list_monitors() {
  std::vector<Monitor> out;
  int n = 0;
  SDL_DisplayID* ids = SDL_GetDisplays(&n);
  SDL_DisplayID primary = SDL_GetPrimaryDisplay();
  for (int i = 0; i < n; ++i) {
    SDL_Rect r{};
    if (!SDL_GetDisplayBounds(ids[i], &r)) continue;
    const char* name = SDL_GetDisplayName(ids[i]);
    Monitor m;
    m.device = name ? name : "";
    m.x = r.x;
    m.y = r.y;
    m.w = r.w;
    m.h = r.h;
    m.primary = ids[i] == primary;
    out.push_back(m);
  }
  SDL_free(ids);
  return out;
}

SDL_DisplayID display_of_window() {
  SDL_DisplayID d = g_window ? SDL_GetDisplayForWindow(g_window) : 0;
  return d ? d : SDL_GetPrimaryDisplay();
}

void set_client_size(int w, int h);
void move_to_monitor(const std::string& device) {
  if (!g_window || exclusive_active()) return;
  int n = 0;
  SDL_DisplayID* ids = SDL_GetDisplays(&n);
  SDL_DisplayID target = SDL_GetPrimaryDisplay();
  for (int i = 0; i < n; ++i) {
    const char* name = SDL_GetDisplayName(ids[i]);
    if (name && device == name) target = ids[i];
  }
  SDL_free(ids);
  if (!target || target == display_of_window()) return;
  SDL_Rect r{};
  SDL_GetDisplayBounds(target, &r);
  if (g_fullscreen) {
    SDL_SetWindowFullscreen(g_window, false);
    SDL_SetWindowPosition(g_window, SDL_WINDOWPOS_CENTERED_DISPLAY(target), SDL_WINDOWPOS_CENTERED_DISPLAY(target));
    SDL_SetWindowFullscreen(g_window, true);
  } else {
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(g_window, &w, &h);
    SDL_SetWindowPosition(g_window, SDL_WINDOWPOS_CENTERED_DISPLAY(target), SDL_WINDOWPOS_CENTERED_DISPLAY(target));
    set_client_size(w, h);
  }
  LOG_I("gpu", "window moved to monitor %s (%dx%d)", device.c_str(), r.w, r.h);
}

// The usable area of the window's monitor, in pixels.
void work_area(int* w, int* h) {
  SDL_Rect r{};
  SDL_GetDisplayUsableBounds(display_of_window(), &r);
  float scale = pixel_density();
  *w = int(float(r.w) * scale);
  *h = int(float(r.h) * scale);
}

// Windowed: the client area at w x h pixels (or the largest size with that aspect ratio that
// fits the usable area), centred on the monitor.
void set_client_size(int w, int h) {
  if (!g_window || exclusive_active()) return;
  int aw = 0, ah = 0;
  work_area(&aw, &ah);
  int top = 0, left = 0, bottom = 0, right = 0;
  SDL_GetWindowBordersSize(g_window, &top, &left, &bottom, &right);
  aw -= left + right;
  ah -= top + bottom;
  if (aw > 0 && ah > 0 && (w > aw || h > ah)) {
    double s = std::min(double(aw) / w, double(ah) / h);
    w = int(w * s);
    h = int(h * s);
  }
  if (g_fullscreen) return;  // SDL restores the windowed size when leaving fullscreen
  float scale = pixel_density();
  SDL_RestoreWindow(g_window);
  SDL_SetWindowSize(g_window, int(std::lround(w / scale)), int(std::lround(h / scale)));
  SDL_DisplayID d = display_of_window();
  SDL_SetWindowPosition(g_window, SDL_WINDOWPOS_CENTERED_DISPLAY(d), SDL_WINDOWPOS_CENTERED_DISPLAY(d));
}

void capture_for_gameplay() {
  if (g_mouse_captured || g_user_released || ui::is_open() || sysdlg::shown() || game::input_context() != game::InputContext::Gameplay ||
      game::controller_used_last())
    return;
  if (input_isolated() || g_focused) set_mouse_capture(true);
}

void on_focus(bool focused) {
  LOG_I("input", "window focus %s", focused ? "back" : "lost");
  g_focused = focused;
  if (focused) {
    input_focus(true);
    capture_for_gameplay();
  } else {
    set_mouse_capture(false);
    input_focus(false);
  }
}

void on_key(const SDL_KeyboardEvent& e, bool dialog, bool overlay) {
  const u32 vk = virtual_key(e.scancode, e.key);
  if (!e.down) {
    if (!vk) return;
    input_key(vk, false);  // releases always reach the key state (no stuck keys)
    if (overlay && !dialog) ui::on_key(vk, false, false);
    return;
  }
  const bool repeat = e.repeat;
  if (!repeat && (e.scancode == SDL_SCANCODE_F11 || (e.scancode == SDL_SCANCODE_RETURN && (e.mod & SDL_KMOD_ALT)))) {
    settings::toggle_fullscreen();
    return;  // not passed to the game's key bindings
  }
  if (vk == VK_F1 && !input_isolated()) {  // releases (or takes) the mouse
    if (!repeat && !overlay) {
      g_user_released = g_mouse_captured;
      set_mouse_capture(!g_mouse_captured);
      refresh_cursor();
    }
    return;
  }
  if (!vk) return;
  if (dialog) {
    sysdlg::on_key(vk, true, repeat);
    return;  // keys pressed in a system dialog never reach the game
  }
  if (overlay) {
    ui::on_key(vk, true, repeat);
    return;  // keys pressed in PC SETTINGS never reach the game
  }
  input_key(vk, true);
}

// Typed text for the dialogs' text entry, as UTF-16 code units (WM_CHAR).
void on_text(const char* utf8) {
  for (char16_t c : std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(utf8))).u16string()) sysdlg::on_char(c);
}

// Captured, the mouse is mouse look (relative device counts, as raw input); the dialogs, PC
// SETTINGS and the game's menus take the pointer's events as window.cpp does.
void on_mouse_button(const SDL_MouseButtonEvent& e, bool dialog, bool overlay) {
  const int button = mouse_button(e.button);
  if (button < 0) return;
  if (g_mouse_captured) input_mouse_raw(0, 0, 0, raw_button_flag(button, e.down), 0);
  const float scale = pixel_density();
  const int x = int(e.x * scale), y = int(e.y * scale);
  if (dialog) {
    sysdlg::on_mouse_button(button, e.down, x, y);
    return;
  }
  if (overlay) {
    ui::on_mouse_button(button, e.down, x, y);  // SDL keeps the pointer's events while a button is held
    return;
  }
  if (g_mouse_captured || input_isolated()) return;
  // In the game's menus and on its other screens the mouse stays free (cursor, clicks); in
  // gameplay a click takes it for mouse look.
  if (game::input_context() != game::InputContext::Gameplay) {
    if (button <= 1) game::menu_mouse_button(button, e.down);
    if (e.down) refresh_cursor();
    return;
  }
  if (button == 0 && e.down) {
    g_user_released = false;
    set_mouse_capture(true);
  }
}

void on_mouse_motion(const SDL_MouseMotionEvent& e, bool dialog, bool overlay) {
  if (g_mouse_captured) {
    // Unaccelerated device counts (SDL's default for relative mode), fractions carried over.
    g_rest_x += e.xrel;
    g_rest_y += e.yrel;
    float dx = std::trunc(g_rest_x), dy = std::trunc(g_rest_y);
    g_rest_x -= dx;
    g_rest_y -= dy;
    if (dx != 0 || dy != 0) input_mouse_raw(0, s32(dx), s32(dy), 0, 0);
  }
  const float scale = pixel_density();
  const int x = int(e.x * scale), y = int(e.y * scale);
  if (dialog) sysdlg::on_mouse_move(x, y);
  else if (overlay) ui::on_mouse_move(x, y);
  bool moved = e.x != g_pointer_x || e.y != g_pointer_y;
  g_pointer_x = e.x;
  g_pointer_y = e.y;
  if (!overlay && !g_mouse_captured && moved && !input_isolated()) {
    game::menu_mouse_moved();  // in a menu the cursor appears at once
    capture_for_gameplay();    // the mouse moved in gameplay after a controller: mouse look takes it
  }
  if (!g_mouse_captured) refresh_cursor();  // as WM_SETCURSOR on every move over the window
}

void on_wheel(const SDL_MouseWheelEvent& e, bool dialog, bool overlay) {
  static float rest = 0;  // smooth-scrolling devices: WHEEL_DELTA (120) per notch as on Windows
  rest += e.y * 120;
  int delta = int(rest);
  rest -= float(delta);
  if (!delta) return;
  if (g_mouse_captured) input_mouse_raw(0, 0, 0, kRawWheel, u16(s16(delta)));
  if (dialog) {
    sysdlg::on_wheel(delta);
    return;
  }
  if (overlay) {
    ui::on_wheel(delta);
    return;
  }
  if (!g_mouse_captured && game::input_context() == game::InputContext::Menu) {
    static int notch_rest = 0;
    notch_rest += delta;
    int notches = notch_rest / 120;
    notch_rest -= notches * 120;
    if (notches) game::menu_mouse_wheel(notches);
  }
}

void on_event(const SDL_Event& e) {
  const bool dialog = sysdlg::shown();  // a system dialog takes the input first, then PC SETTINGS
  const bool overlay = dialog || ui::is_open();
  switch (e.type) {
    case SDL_EVENT_QUIT:
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
      if (dialog) sysdlg::abort();  // answered as "back", so the game can go on to its exit
      g_close = true;
      break;
    case SDL_EVENT_WINDOW_DESTROYED:
      g_alive = false;
      break;
    case SDL_EVENT_WINDOW_FOCUS_GAINED:
    case SDL_EVENT_WINDOW_FOCUS_LOST:
      if (!input_isolated()) on_focus(e.type == SDL_EVENT_WINDOW_FOCUS_GAINED);
      break;
    case SDL_EVENT_WINDOW_RESIZED: {  // kept for the next start
      SDL_WindowFlags f = SDL_GetWindowFlags(g_window);
      if (!g_fullscreen && !exclusive_active() && !(f & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_MAXIMIZED | SDL_WINDOW_FULLSCREEN))) {
        int w = 0, h = 0;
        SDL_GetWindowSizeInPixels(g_window, &w, &h);
        if (w >= 320 && h >= 180) settings::note_window_size(w, h);
      }
      break;
    }
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP:
      on_key(e.key, dialog, overlay);
      break;
    case SDL_EVENT_TEXT_INPUT:
      if (dialog) on_text(e.text.text);
      break;
    case SDL_EVENT_MOUSE_MOTION:
      on_mouse_motion(e.motion, dialog, overlay);
      break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
      on_mouse_button(e.button, dialog, overlay);
      break;
    case SDL_EVENT_MOUSE_WHEEL:
      on_wheel(e.wheel, dialog, overlay);
      break;
    default:
      break;
  }
}

struct Call {
  const std::function<void()>* fn;
  bool done = false;
};
std::mutex g_call_mu;
std::condition_variable g_call_cv;
std::deque<Call*> g_calls;

}  // namespace

void window_dpi_aware() {}  // SDL reports sizes in pixels (SDL_WINDOW_HIGH_PIXEL_DENSITY)

bool window_create(const std::string& title, int w, int h, bool visible) {
  SDL_SetHint(SDL_HINT_APP_ID, "acfa");
  if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_GAMEPAD)) {
    LOG_E("gpu", "SDL_Init failed: %s", SDL_GetError());
    return false;
  }
  SDL_WindowFlags flags = SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
  if (!visible) flags |= SDL_WINDOW_HIDDEN;
  g_window = SDL_CreateWindow(title.c_str(), w, h, flags);
  if (!g_window) {
    LOG_E("gpu", "SDL_CreateWindow failed: %s", SDL_GetError());
    return false;
  }
  g_alive = true;
  g_thread = std::this_thread::get_id();
  g_arrow = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_DEFAULT);
  SDL_GetMouseState(&g_pointer_x, &g_pointer_y);  // where the pointer rests: no move yet
  set_client_size(w, h);
  if (visible && !input_isolated() && !cfg().no_activate) SDL_RaiseWindow(g_window);
  return true;
}

void window_set_fullscreen(bool on) {
  run_on_window_thread([on] { set_fullscreen(on); });
}
bool window_is_fullscreen() { return g_fullscreen.load(); }

void window_set_client_size(int w, int h) {
  run_on_window_thread([w, h] { set_client_size(w, h); });
}
void window_client_size(int* w, int* h) {
  *w = *h = 0;
  if (g_window) SDL_GetWindowSizeInPixels(g_window, w, h);
}
void window_work_area(int* w, int* h) {
  *w = *h = 0;
  if (g_window) work_area(w, h);
}
void window_monitor_size(int* w, int* h) {
  *w = *h = 0;
  if (!g_window) return;
  if (const SDL_DisplayMode* m = SDL_GetDesktopDisplayMode(display_of_window())) {
    *w = int(float(m->w) * m->pixel_density);
    *h = int(float(m->h) * m->pixel_density);
  }
}

std::vector<Monitor> window_monitors() { return list_monitors(); }
void window_move_to_monitor(const std::string& device) {
  run_on_window_thread([device] { move_to_monitor(device); });
}

void window_request_mouse_capture(bool on) {
  g_want_capture = on;
  g_want_capture_change = true;
}
void window_refresh_cursor() { g_want_cursor = true; }

void window_set_mouse_capture(bool on) {
  run_on_window_thread([on] {
    if (!on || !input_isolated()) set_mouse_capture(on);
  });
}
bool window_mouse_captured() { return g_mouse_captured.load(); }

bool window_in_front() { return g_window && (SDL_GetWindowFlags(g_window) & SDL_WINDOW_INPUT_FOCUS); }
void window_exclusive_left() { g_exclusive_left = true; }

bool window_cursor_pos(int* x, int* y) {
  if (!g_window) return false;
  float fx = 0, fy = 0;
  SDL_GetMouseState(&fx, &fy);  // relative to the window with the mouse focus
  const float scale = pixel_density();
  *x = int(fx * scale);
  *y = int(fy * scale);
  return true;
}

void* window_handle() { return g_window; }

bool window_pump() {
  SDL_Event e;
  while (SDL_PollEvent(&e)) on_event(e);
  if (g_want_capture_change.exchange(false)) {  // window_request_mouse_capture
    if (g_want_capture) {
      g_user_released = false;  // a new stretch of gameplay (a mission starts, the pause menu closes)
      capture_for_gameplay();
    } else {
      set_mouse_capture(false);
    }
    g_want_cursor = true;
  }
  if (g_want_cursor.exchange(false)) refresh_cursor();
  if (g_exclusive_left.exchange(false)) settings::apply_window_mode();
  const bool text = sysdlg::shown();
  if (text != g_text_input) {
    g_text_input = text;
    if (text) SDL_StartTextInput(g_window);
    else SDL_StopTextInput(g_window);
  }
  for (;;) {
    Call* c;
    {
      std::lock_guard lk(g_call_mu);
      if (g_calls.empty()) break;
      c = g_calls.front();
      g_calls.pop_front();
    }
    (*c->fn)();
    {
      std::lock_guard lk(g_call_mu);
      c->done = true;
    }
    g_call_cv.notify_all();
  }
  ui::tick();
  sysdlg::tick();
  return g_alive;
}

bool run_on_window_thread(const std::function<void()>& fn) {
  if (!g_window || !g_alive) return false;
  if (std::this_thread::get_id() == g_thread) {
    fn();
    return true;
  }
  Call c{&fn};
  std::unique_lock lk(g_call_mu);
  g_calls.push_back(&c);
  g_call_cv.wait(lk, [&] { return c.done; });
  return true;
}

bool window_close_requested() { return g_close.load(); }

void window_set_title(const std::string& title) {
  if (g_window) SDL_SetWindowTitle(g_window, title.c_str());
}

}  // namespace rt::gpu
