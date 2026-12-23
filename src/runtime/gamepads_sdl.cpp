// Game controllers on SDL3 (Linux): every controller SDL knows, in XInput's layout (gamepads.h).
// The slots follow the order the controllers were connected in.
#include "runtime/gamepads.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "runtime/log.h"

namespace rt::pads {
namespace {

using Clock = std::chrono::steady_clock;

struct Pad {
  SDL_Gamepad* gamepad = nullptr;
  std::string name;
  XINPUT_GAMEPAD first{};  // the state when it was found
  XINPUT_GAMEPAD last{};
  DWORD packet = 0;        // state changes, as XInput's packet number
  bool active = false;     // changed since it was found
};

std::mutex g_mu;
std::map<SDL_JoystickID, Pad> g_pads;  // ordered by instance id: the connection order
std::vector<XINPUT_STATE> g_snap;
std::vector<const Pad*> g_snap_pads;
Clock::time_point g_snap_at;
std::string g_in_use;  // the controllers in use, as last logged

// SDL's axes as XInput's: X right, Y up, -32768 to 32767; triggers 0 to 255.
SHORT axis_x(Sint16 v) { return SHORT(v); }
SHORT axis_y(Sint16 v) { return SHORT(std::min(32767, -int(v))); }
BYTE trigger(Sint16 v) { return BYTE(std::max(0, int(v)) >> 7); }

XINPUT_GAMEPAD read(SDL_Gamepad* g) {
  static const struct {
    SDL_GamepadButton button;
    WORD xinput;
  } kButtons[] = {
      {SDL_GAMEPAD_BUTTON_SOUTH, XINPUT_GAMEPAD_A},
      {SDL_GAMEPAD_BUTTON_EAST, XINPUT_GAMEPAD_B},
      {SDL_GAMEPAD_BUTTON_WEST, XINPUT_GAMEPAD_X},
      {SDL_GAMEPAD_BUTTON_NORTH, XINPUT_GAMEPAD_Y},
      {SDL_GAMEPAD_BUTTON_BACK, XINPUT_GAMEPAD_BACK},
      {SDL_GAMEPAD_BUTTON_TOUCHPAD, XINPUT_GAMEPAD_BACK},  // as gamepads.cpp: the PS3's SELECT
      {SDL_GAMEPAD_BUTTON_START, XINPUT_GAMEPAD_START},
      {SDL_GAMEPAD_BUTTON_LEFT_STICK, XINPUT_GAMEPAD_LEFT_THUMB},
      {SDL_GAMEPAD_BUTTON_RIGHT_STICK, XINPUT_GAMEPAD_RIGHT_THUMB},
      {SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, XINPUT_GAMEPAD_LEFT_SHOULDER},
      {SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, XINPUT_GAMEPAD_RIGHT_SHOULDER},
      {SDL_GAMEPAD_BUTTON_DPAD_UP, XINPUT_GAMEPAD_DPAD_UP},
      {SDL_GAMEPAD_BUTTON_DPAD_DOWN, XINPUT_GAMEPAD_DPAD_DOWN},
      {SDL_GAMEPAD_BUTTON_DPAD_LEFT, XINPUT_GAMEPAD_DPAD_LEFT},
      {SDL_GAMEPAD_BUTTON_DPAD_RIGHT, XINPUT_GAMEPAD_DPAD_RIGHT},
  };
  XINPUT_GAMEPAD p{};
  for (const auto& b : kButtons)
    if (SDL_GetGamepadButton(g, b.button)) p.wButtons |= b.xinput;
  p.bLeftTrigger = trigger(SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFT_TRIGGER));
  p.bRightTrigger = trigger(SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER));
  p.sThumbLX = axis_x(SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFTX));
  p.sThumbLY = axis_y(SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFTY));
  p.sThumbRX = axis_x(SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHTX));
  p.sThumbRY = axis_y(SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHTY));
  return p;
}

// Opens new controllers and closes gone ones.
void update_list() {
  int n = 0;
  SDL_JoystickID* ids = SDL_GetGamepads(&n);
  std::vector<SDL_JoystickID> now(ids, ids + n);
  SDL_free(ids);
  for (auto it = g_pads.begin(); it != g_pads.end();) {
    if (std::find(now.begin(), now.end(), it->first) != now.end()) {
      ++it;
      continue;
    }
    LOG_I("pad", "%s disconnected", it->second.name.c_str());
    SDL_CloseGamepad(it->second.gamepad);
    it = g_pads.erase(it);
  }
  for (SDL_JoystickID id : now) {
    if (g_pads.count(id)) continue;
    SDL_Gamepad* g = SDL_OpenGamepad(id);
    if (!g) {
      LOG_W("pad", "controller %u could not be opened: %s", unsigned(id), SDL_GetError());
      continue;
    }
    Pad& p = g_pads[id];
    p.gamepad = g;
    const char* name = SDL_GetGamepadName(g);
    p.name = name ? name : "controller";
    p.first = p.last = read(g);
    LOG_I("pad", "%s connected", p.name.c_str());
  }
}

// The controllers now: one snapshot serves every reader within 2 ms. SDL reads the devices while
// the window thread pumps its events.
void refresh() {
  auto now = Clock::now();
  if (g_snap_at != Clock::time_point{} && now - g_snap_at < std::chrono::milliseconds(2)) return;
  g_snap_at = now;
  g_snap.clear();
  g_snap_pads.clear();
  if (!SDL_WasInit(SDL_INIT_GAMEPAD)) return;
  update_list();
  for (auto& [id, p] : g_pads) {
    XINPUT_GAMEPAD s = read(p.gamepad);
    if (std::memcmp(&s, &p.last, sizeof s) != 0) ++p.packet;
    if (!p.active && std::memcmp(&s, &p.first, sizeof s) != 0) p.active = true;
    p.last = s;
    XINPUT_STATE st{};
    st.dwPacketNumber = p.packet;
    st.Gamepad = s;
    g_snap.push_back(st);
    g_snap_pads.push_back(&p);
  }
}

}  // namespace

bool get(int slot, XINPUT_STATE* out) {
  std::lock_guard lk(g_mu);
  refresh();
  if (slot < 0 || slot >= int(g_snap.size())) return false;
  *out = g_snap[size_t(slot)];
  return true;
}

void vibrate(int slot, WORD left, WORD right) {
  std::lock_guard lk(g_mu);
  refresh();
  if (slot < 0 || slot >= int(g_snap_pads.size())) return;
  // XInput's motors keep their speed until set again; SDL's longest rumble is 65535 ms.
  SDL_RumbleGamepad(g_snap_pads[size_t(slot)]->gamepad, left, right, 0xFFFF);
}

bool get_merged(XINPUT_STATE* out) {
  std::lock_guard lk(g_mu);
  refresh();
  if (g_snap.empty()) return false;
  XINPUT_STATE m{};
  std::string in_use;
  for (size_t i = 0; i < g_snap.size(); ++i) {
    if (!g_snap_pads[i]->active) continue;
    merge(&m, g_snap[i]);
    in_use += (in_use.empty() ? "" : ", ") + g_snap_pads[i]->name;
  }
  if (in_use != g_in_use) {
    g_in_use = in_use;
    LOG_I("pad", "controllers driving the game: %s", in_use.empty() ? "none yet (each counts from its first input)" : in_use.c_str());
  }
  *out = m;
  return true;
}

}  // namespace rt::pads
