/* cp-app: platform touch/focus events -> AirPlay touch HID reports.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#include "input/TouchInput.hpp"

#include "airplay/AirPlay.h"
#include "core/Compat.h"
#include "openentune/PictureLayout.h"
#include "platform/PlatformBridge.hpp"
#include "util/Log.hpp"

namespace openentune {
namespace carplay {

TouchInput::TouchInput(PlatformBridge &platform) : platform_(platform) {}
TouchInput::~TouchInput() { unbind(); }

void TouchInput::bind() {
  platform_.setTouchCallback(
      [this](int x, int y, int action) { onTouch(x, y, action); });
  platform_.setFocusCallback([this](bool projected) {
    onFocus(projected);
    if (focusHandler_) focusHandler_(projected);
  });
}

void TouchInput::unbind() {
  if (touching_) {
    airplay_touch(0, 0, 0);
    touching_ = false;
  }
}

void TouchInput::onTouch(int x, int y, int action) {
  // Platform action: 0 down, 1 up, 2 move.  AirPlay HID touch report.
  const bool down = action != 1;
  const bool known = g_picture_w > 0 && g_picture_h > 0;
  const openentune_picture place = openentune_place_picture(
      OPENENTUNE_PANEL_WIDTH, OPENENTUNE_PANEL_HEIGHT,
      known ? g_picture_w : g_opt.width, known ? g_picture_h : g_opt.height);
  const bool inside =
      openentune_touch_picture(&place, g_opt.width, g_opt.height, &x, &y) != 0;
  // A touch that begins in the border is not meant for the iPhone.
  if (down && !touching_ && !inside) return;
  if (down || touching_) airplay_touch(x, y, down ? 1 : 0);
  touching_ = down;
}

void TouchInput::onFocus(bool projected) {
  if (!projected && touching_) {
    airplay_touch(0, 0, 0);
    touching_ = false;
  } else if (projected) {
    // Returning from native focus: ask for a fresh key frame.
    airplay_key_frame();
  }
}

}  // namespace carplay
}  // namespace openentune
