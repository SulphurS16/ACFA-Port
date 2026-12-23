#include <algorithm>
#include <cstdlib>

#include "runtime/gamepads.h"

namespace rt::pads {

void merge(XINPUT_STATE* merged, const XINPUT_STATE& one) {
  auto stick = [](SHORT* x, SHORT* y, SHORT nx, SHORT ny) {  // the farther of the two
    if (std::abs(int(nx)) + std::abs(int(ny)) > std::abs(int(*x)) + std::abs(int(*y))) *x = nx, *y = ny;
  };
  XINPUT_GAMEPAD& m = merged->Gamepad;
  const XINPUT_GAMEPAD& g = one.Gamepad;
  m.wButtons |= g.wButtons;
  m.bLeftTrigger = std::max(m.bLeftTrigger, g.bLeftTrigger);
  m.bRightTrigger = std::max(m.bRightTrigger, g.bRightTrigger);
  stick(&m.sThumbLX, &m.sThumbLY, g.sThumbLX, g.sThumbLY);
  stick(&m.sThumbRX, &m.sThumbRY, g.sThumbRX, g.sThumbRY);
  merged->dwPacketNumber += one.dwPacketNumber;
}

}  // namespace rt::pads
