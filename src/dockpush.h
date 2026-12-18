#pragma once
#include <windows.h>
// When the pointer summons the Dock to a display (main.cpp's DockFollowPoll), as pure logic for tests/unit.cpp.
// Free bottom edge (nothing below, e.g. the laptop): resting on the last row for kDwell summons the Dock.
// Shared bottom edge (the HP above the laptop): the pointer is held at the edge for up to kPass px of push.
// Stopping there for kDwell summons the Dock; pushing on crosses to the other display as usual.
struct DockPush {
  static const int kPass = 48;                     // px of push against a shared edge before the pointer crosses
  static const DWORD kDwell = 250, kForget = 700;  // ms at the edge that summon the Dock; ms that end a push
  int push = 0;
  DWORD lastPush = 0, edgeSince = 0;
  bool fired = false;
  void Reset() { push = 0; lastPush = edgeSince = 0; fired = false; }
  // The pointer, on a shared bottom edge, tries to move overBy px past it. True: hold it at the edge.
  bool Cross(int overBy, DWORD t) {
    if (fired) return false;
    if (push && t - lastPush > kForget) push = 0;
    push += overBy; lastPush = t;
    if (push < kPass) return true;
    push = 0;  // travelling to the other display
    return false;
  }
  // Polled. fromBottom: pointer rows above its display's last row (0 = on it). True once: summon the Dock there.
  bool Poll(int fromBottom, bool shared, bool buttons, DWORD t) {
    if (buttons || fromBottom > 3) { Reset(); return false; }
    if (fired) return false;
    if (shared) {
      if (!push || t - lastPush < kDwell) return false;  // never pushed, or still pushing
      fired = true;
      return true;
    }
    if (fromBottom != 0) { edgeSince = 0; return false; }
    if (!edgeSince) edgeSince = t;
    if (t - edgeSince < kDwell) return false;
    fired = true;
    return true;
  }
};
