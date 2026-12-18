// Live probe for Dock-follow / HP full screen. Injects pointer moves; run only while the user is idle.
#include <windows.h>
#include <dwmapi.h>
#include <cstdio>
#include <vector>
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "dwmapi.lib")

static int pass = 0, fail = 0;
static void Check(bool ok, const char* n, const char* d = "") { (ok ? pass : fail)++; printf("%s  %s %s\n", ok ? "PASS" : "FAIL", n, d); }
static void Pump(int ms) {
  DWORD end = GetTickCount() + ms;
  while ((int)(end - GetTickCount()) > 0) {
    MSG m; while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); }
    Sleep(5);
  }
}
static void Move(int dx, int dy) {
  INPUT in{}; in.type = INPUT_MOUSE; in.mi.dx = dx; in.mi.dy = dy; in.mi.dwFlags = MOUSEEVENTF_MOVE;
  SendInput(1, &in, sizeof in);
}
struct Surf { HWND h; RECT r; bool vis; };
static std::vector<Surf> Surfaces() {
  std::vector<Surf> v;
  EnumWindows([](HWND h, LPARAM p) -> BOOL {
    wchar_t c[64]; GetClassNameW(h, c, 64);
    if (!wcscmp(c, L"LarpOSSurface")) { RECT r; GetWindowRect(h, &r); ((std::vector<Surf>*)p)->push_back({h, r, !!IsWindowVisible(h)}); }
    return TRUE;
  }, (LPARAM)&v);
  return v;
}
static RECT hp{}, lap{};
static bool DockRect(RECT* out, bool* vis) {  // the Dock: 140 px tall, full monitor width, at a monitor's bottom
  for (auto& s : Surfaces()) {
    int w = s.r.right - s.r.left, h = s.r.bottom - s.r.top;
    if (h == 140 && w >= 1900 && (s.r.bottom == hp.bottom || s.r.bottom == lap.bottom)) { *out = s.r; *vis = s.vis; return true; }
  }
  return false;
}
static bool HpBarVisible() {
  for (auto& s : Surfaces()) if (s.r.left == hp.left && s.r.top == hp.top && s.r.bottom - s.r.top == 26) return s.vis;
  return false;
}
static RECT Work(const RECT& mon) {
  MONITORINFO mi{sizeof mi}; POINT c{(mon.left + mon.right) / 2, (mon.top + mon.bottom) / 2};
  GetMonitorInfoW(MonitorFromPoint(c, MONITOR_DEFAULTTONEAREST), &mi); return mi.rcWork;
}
static const char* Where() {
  RECT d; bool v;
  if (!DockRect(&d, &v)) return "none";
  return d.bottom == hp.bottom ? (v ? "hp" : "hp-hidden") : (v ? "laptop" : "laptop-hidden");
}
static char buf[256];

int main(int argc, char** argv) {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR m, HDC, LPRECT, LPARAM) -> BOOL {
    MONITORINFO mi{sizeof mi}; GetMonitorInfoW(m, &mi);
    if (mi.dwFlags & MONITORINFOF_PRIMARY) lap = mi.rcMonitor; else hp = mi.rcMonitor;
    return TRUE;
  }, 0);
  printf("laptop %ld,%ld-%ld,%ld  hp %ld,%ld-%ld,%ld\n", lap.left, lap.top, lap.right, lap.bottom, hp.left, hp.top, hp.right, hp.bottom);
  if (IsRectEmpty(&hp)) { printf("no second monitor\n"); return 2; }
  POINT saved; GetCursorPos(&saved);
  int x = hp.left + 600;
  printf("start: dock=%s\n", Where());

  // A: travel. Push straight through the HP's bottom edge: the pointer crosses, the Dock stays on the laptop.
  SetCursorPos(x, hp.bottom - 20); Pump(250);
  for (int i = 0; i < 8; i++) { Move(0, 20); Pump(10); }
  Pump(600);
  POINT p; GetCursorPos(&p);
  sprintf_s(buf, "cursor y=%ld dock=%s", p.y, Where());
  Check(p.y >= lap.top && !strcmp(Where(), "laptop"), "A.push_through_crosses_dock_stays", buf);

  // B: summon. A short push, then stop at the edge: the Dock moves to the HP.
  SetCursorPos(x, hp.bottom - 20); Pump(250);
  Move(0, 20); Pump(15); Move(0, 15); Pump(15);
  GetCursorPos(&p);
  int heldY = p.y;
  Pump(600);
  RECT d{}; bool vis = false; DockRect(&d, &vis);
  RECT hw = Work(hp), lw = Work(lap);
  sprintf_s(buf, "held y=%ld dock=%s %ld,%ld %ldx%ld hpWork.bottom=%ld lapWork.bottom=%ld", (long)heldY, Where(), d.left, d.top,
            d.right - d.left, d.bottom - d.top, hw.bottom, lw.bottom);
  Check(heldY == hp.bottom - 1 && !strcmp(Where(), "hp"), "B.short_push_and_stop_summons_dock_to_hp", buf);
  Check(hw.bottom < hp.bottom && lw.bottom == lap.bottom, "B.reserved_strip_moved_to_hp", buf);

  // C: with the Dock on the HP, the edge no longer holds the pointer.
  SetCursorPos(x, hp.bottom - 20); Pump(250);
  Move(0, 20); Pump(15); Move(0, 15); Pump(100);
  GetCursorPos(&p);
  sprintf_s(buf, "cursor y=%ld", p.y);
  Check(p.y >= lap.top, "C.dock_on_hp_no_hold", buf);

  // D: HP maximize = full screen; the HP bar and the Dock (on the HP) hide.
  WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"DockProbeWin";
  wc.hbrBackground = (HBRUSH)GetStockObject(WHITE_BRUSH); RegisterClassW(&wc);
  HWND w = CreateWindowExW(0, wc.lpszClassName, L"Dock probe", WS_OVERLAPPEDWINDOW, hp.left + 300, hp.top + 200, 900, 600,
                           nullptr, nullptr, wc.hInstance, nullptr);
  ShowWindow(w, SW_SHOWNORMAL); Pump(300);
  SetForegroundWindow(w); Pump(300);
  bool fg = GetForegroundWindow() == w;
  ShowWindow(w, SW_MAXIMIZE); Pump(700);
  RECT fb{}; DwmGetWindowAttribute(w, DWMWA_EXTENDED_FRAME_BOUNDS, &fb, sizeof fb);
  bool barVis = HpBarVisible();
  sprintf_s(buf, "fg=%d frame=%ld,%ld %ldx%ld zoomed=%d hpBar=%d dock=%s", fg, fb.left, fb.top, fb.right - fb.left, fb.bottom - fb.top,
            !!IsZoomed(w), barVis, Where());
  Check(EqualRect(&fb, &hp) && !barVis && !strcmp(Where(), "hp-hidden"), "D.hp_maximize_is_full_screen", buf);

  // E: the Dock peeks at the HP's bottom edge over that full-screen window (pointer held at the edge).
  SetCursorPos(x, hp.bottom - 20); Pump(250);
  Move(0, 20); Pump(15); Move(0, 10); Pump(500);
  GetCursorPos(&p);
  sprintf_s(buf, "cursor y=%ld dock=%s", p.y, Where());
  Check(!strcmp(Where(), "hp"), "E.dock_peeks_on_hp_over_full_screen", buf);
  SetCursorPos(x, hp.top + 500); Pump(700);
  sprintf_s(buf, "dock=%s", Where());
  Check(!strcmp(Where(), "hp-hidden"), "E.peek_hides_after_leaving", buf);

  // F: maximize again leaves full screen; the HP bar and the Dock come back.
  ShowWindow(w, SW_MAXIMIZE); Pump(700);
  DwmGetWindowAttribute(w, DWMWA_EXTENDED_FRAME_BOUNDS, &fb, sizeof fb);
  sprintf_s(buf, "frame=%ld,%ld %ldx%ld hpBar=%d dock=%s", fb.left, fb.top, fb.right - fb.left, fb.bottom - fb.top, HpBarVisible(), Where());
  Check(HpBarVisible() && !strcmp(Where(), "hp") && fb.right - fb.left < 1000, "F.second_maximize_leaves", buf);

  // G: genie on the HP: minimize the probe window and watch for genie's host window over the HP.
  RECT gr{}; bool seen = false;
  ShowWindow(w, SW_MINIMIZE);
  for (int i = 0; i < 60 && !seen; i++) {
    EnumWindows([](HWND h, LPARAM p) -> BOOL {
      wchar_t c[64]; GetClassNameW(h, c, 64);
      if (wcsstr(c, L"Genie") && IsWindowVisible(h)) { GetWindowRect(h, (RECT*)p); return FALSE; }
      return TRUE;
    }, (LPARAM)&gr);
    seen = !IsRectEmpty(&gr) && gr.right - gr.left > 1;
    Pump(10);
  }
  Pump(700);
  sprintf_s(buf, "seen=%d host=%ld,%ld %ldx%ld", seen, gr.left, gr.top, gr.right - gr.left, gr.bottom - gr.top);
  Check(seen && gr.top >= hp.top && gr.bottom <= hp.bottom + 1, "G.genie_plays_on_hp", buf);
  DestroyWindow(w);

  // G2: a laptop window minimized while the Dock is on the HP funnels up across the screens into it.
  w = CreateWindowExW(0, wc.lpszClassName, L"Dock probe laptop", WS_OVERLAPPEDWINDOW, lap.left + 300, lap.top + 200, 900, 600,
                      nullptr, nullptr, wc.hInstance, nullptr);
  ShowWindow(w, SW_SHOWNORMAL); Pump(300);
  SetForegroundWindow(w); Pump(300);
  gr = {}; seen = false;
  ShowWindow(w, SW_MINIMIZE);
  for (int i = 0; i < 60 && !seen; i++) {
    EnumWindows([](HWND h, LPARAM p) -> BOOL {
      wchar_t c[64]; GetClassNameW(h, c, 64);
      if (wcsstr(c, L"Genie") && IsWindowVisible(h)) { GetWindowRect(h, (RECT*)p); return FALSE; }
      return TRUE;
    }, (LPARAM)&gr);
    seen = !IsRectEmpty(&gr) && gr.right - gr.left > 1;
    Pump(10);
  }
  RECT host2 = gr;  // the capture window first sits over the laptop window; the mesh host then spans both screens
  for (int i = 0; i < 40; i++) {
    RECT g{};
    EnumWindows([](HWND h, LPARAM p) -> BOOL {
      wchar_t c[64]; GetClassNameW(h, c, 64);
      RECT r; if (wcsstr(c, L"Genie") && IsWindowVisible(h) && GetWindowRect(h, &r) && r.top < 0) { *(RECT*)p = r; return FALSE; }
      return TRUE;
    }, (LPARAM)&g);
    if (!IsRectEmpty(&g)) { host2 = g; break; }
    Pump(10);
  }
  Pump(700);
  sprintf_s(buf, "seen=%d host=%ld,%ld %ldx%ld iconic=%d", seen, host2.left, host2.top, host2.right - host2.left, host2.bottom - host2.top, !!IsIconic(w));
  Check(seen && host2.top < lap.top && host2.top > hp.bottom - 200 && host2.bottom >= lap.top + 790 && IsIconic(w), "G2.laptop_window_genies_up_into_hp_dock", buf);
  DestroyWindow(w);

  // H: back to the laptop by resting on its bottom row.
  SetCursorPos(lap.left + 600, lap.bottom - 1); Pump(700);
  hw = Work(hp); lw = Work(lap);
  sprintf_s(buf, "dock=%s hpWork.bottom=%ld lapWork.bottom=%ld", Where(), hw.bottom, lw.bottom);
  Check(!strcmp(Where(), "laptop") && hw.bottom == hp.bottom && lw.bottom < lap.bottom, "H.rest_on_laptop_bottom_brings_dock_back", buf);

  SetCursorPos(saved.x, saved.y);
  printf("\n%d passed, %d failed\n", pass, fail);
  return fail;
}
