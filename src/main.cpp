#include "common.h"
#include "dockpush.h"
#include <shellscalingapi.h>
#include <dwmapi.h>

HINSTANCE g_inst;
bool g_snapshot = false;
extern ID2D1DCRenderTarget* g_dcrt;
static bool s_hideTaskbar = true, s_taskbarHidden = false;
// Other displays get LarpOS's menu bar (shell.cpp), so their taskbars hide too; --keep-secondary-taskbar keeps them.
static bool s_hideSecondaryTaskbars = true;
static const UINT HK_SPOTLIGHT = 1;
static const UINT HK_MISSION = 2;  // Ctrl+Up, Mission Control

static HWND s_main = nullptr, s_trayWnd = nullptr;
static bool s_peeking = false;
static int s_peekIdle = 0;
static const UINT_PTR TIMER_PEEK = 1, TIMER_WATCH = 2;
static const wchar_t* kRegKey = L"Software\\LarpOS";
static const wchar_t* kAutoHideMark = L"TaskbarAutoHideRestore";  // present while LarpOS owns the auto-hide setting

// With --keep-secondary-taskbar only the main display's taskbar is hidden (see TaskbarSpace below).
static void SetTaskbarVisible(bool show) {
  for (const wchar_t* cls : {L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd"}) {
    if (!show && cls[6] == L'S' && !s_hideSecondaryTaskbars) continue;
    HWND h = nullptr;
    while ((h = FindWindowExW(nullptr, h, cls, nullptr)) != nullptr) ShowWindow(h, show ? SW_SHOW : SW_HIDE);
  }
}

// Auto-hide is one setting for every taskbar, and LarpOS turns it on for the main display's. A secondary taskbar
// whose bottom edge touches another monitor (Theo's HP sits above the laptop) never slides away, yet with auto-hide
// it stops reserving its strip, so maximized windows ran under it. An invisible appbar reserves that strip again.
// Full-screen windows ignore the work area, and Windows drops the taskbar behind them on its own monitor.
struct TaskbarSpace { HWND h; RECT mon; int thick; bool hidTaskbar; HWND full; };
static std::vector<TaskbarSpace> s_space;
static HWND SecondaryTaskbarOn(const RECT& mon) {
  HWND tb = nullptr;
  while ((tb = FindWindowExW(nullptr, tb, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) {
    MONITORINFO mi{sizeof(mi)};
    if (GetMonitorInfoW(MonitorFromWindow(tb, MONITOR_DEFAULTTONEAREST), &mi) && EqualRect(&mi.rcMonitor, &mon)) return tb;
  }
  return nullptr;
}
static bool IsShellUi(HWND h);
// Explorer sends ABN_FULLSCREENAPP only for the main display here (tested with the HP above the laptop), and it keeps
// the HP's taskbar on top of a full-screen window. Even on the main display its notice missed F11 windows, so LarpOS
// checks the foreground window itself: on foreground, move/size and minimize events (FullscreenEvents below), on the
// 2 s watchdog, and every 250 ms while a secondary strip is reserved.
static const UINT_PTR TIMER_FULLSCREEN = 3;
// The maximize button is full screen on every display, like macOS's green button (off with --keep-maximize).
// Windows keeps maximized windows inside the work area (it ignores SetWindowPos on them, tested 2026-12-17), so when
// the front window goes from normal to maximized LarpOS restores it at the size of the whole screen, title bar and
// borders kept, and the menu bar and Dock hide (the Dock peeks back at the bottom edge, shell.cpp). The maximize button
// pressed again, F11 or View > Exit Full Screen puts the window back at its old size. Windows that open maximized, or
// were maximized before they came to the front, stay ordinary maximized windows.
static bool s_maximizeFullScreen = true;
static HWND s_maxLast = nullptr;
static bool s_maxWasZoomed = false;
// The window that just came to the front, as the foreground event names it (see FullscreenEvent): a maximize that
// follows is then seen as a press even if the check ran while GetForegroundWindow() still reported the old window.
static void MaximizeNoteFront(HWND h) { s_maxLast = h; s_maxWasZoomed = IsZoomed(h) != 0; }
static void MaximizeButtonCheck(HWND fg, bool ok) {
  HWND& last = s_maxLast; bool& wasZoomed = s_maxWasZoomed;
  bool zoomed = ok && IsZoomed(fg);
  bool pressed = fg == last && zoomed && !wasZoomed;
  last = fg; wasZoomed = zoomed;
  if (!pressed || !s_maximizeFullScreen) return;
  DWORD pid = 0; GetWindowThreadProcessId(fg, &pid);
  if (pid == GetCurrentProcessId()) return;
  if (AppFullScreen(fg)) { SetAppFullScreen(fg, false); wasZoomed = false; return; }  // pressed again: leave
  // Every display: the other displays have LarpOS's menu bar too, and the Dock can be there.
  if (SetAppFullScreen(fg, true, true)) wasZoomed = false;
}
static bool CoversRect(HWND h, const RECT& m) {
  RECT r{};
  return GetWindowRect(h, &r) && r.left <= m.left && r.top <= m.top && r.right >= m.right && r.bottom >= m.bottom;
}
// Clicking a window on another monitor makes it the foreground window, but a full-screen window still fills its own
// screen, so that screen's bars stay hidden while the window is still the frontmost ordinary window there (QA found
// the menu bar and Dock coming back over it, 2026-12-17). Topmost and tool windows are skipped: they sit above anyway.
static bool StillFullOn(HWND w, const RECT& mon) {
  if (!w || !IsWindow(w) || !IsWindowVisible(w) || IsIconic(w) || !CoversRect(w, mon)) return false;
  BOOL ck = FALSE; DwmGetWindowAttribute(w, DWMWA_CLOAKED, &ck, sizeof(ck));  // another virtual desktop
  if (ck) return false;
  for (HWND h = GetWindow(w, GW_HWNDPREV); h; h = GetWindow(h, GW_HWNDPREV)) {
    if (!IsWindowVisible(h) || IsIconic(h) || (GetWindowLongW(h, GWL_EXSTYLE) & (WS_EX_TOPMOST | WS_EX_TOOLWINDOW))) continue;
    ck = FALSE; DwmGetWindowAttribute(h, DWMWA_CLOAKED, &ck, sizeof(ck));
    RECT r{}, i{};
    if (!ck && GetWindowRect(h, &r) && IntersectRect(&i, &r, &mon)) return false;
  }
  return true;
}
// Only a foreground window that sits on another monitor (or the desktop, e.g. a click on the HP's wallpaper) leaves
// the remembered window in charge; a window brought up on the same screen still brings the bars back.
static bool FgElsewhere(HWND fg, bool ignored, const RECT& mon) {
  if (ignored) return true;
  MONITORINFO mi{sizeof(mi)};
  return GetMonitorInfoW(MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST), &mi) && !EqualRect(&mi.rcMonitor, &mon);
}
static void FullscreenTick() {
  static HWND lastFg = nullptr; static bool lastIgnored = true, lastKeep = false;
  static HWND mainFull = nullptr;  // the window that last covered the main display while in front
  HWND fg = GetForegroundWindow();
  if (fg != lastFg) {  // IsShellUi opens the process, so only ask when the foreground window changes
    wchar_t cls[32] = L""; GetClassNameW(fg, cls, 32);
    DWORD pid = 0; GetWindowThreadProcessId(fg, &pid);
    lastFg = fg;
    // LarpOS's topmost popups (Spotlight, the power alert) and Start or a flyout over a full-screen app leave the main
    // display as it was; LarpOS's Finder, the desktop or no window at all count as nothing full screen.
    bool ownPopup = pid == GetCurrentProcessId() && (GetWindowLongW(fg, GWL_EXSTYLE) & WS_EX_TOPMOST);
    lastKeep = fg && (ownPopup || IsShellUi(fg));
    lastIgnored = lastKeep || !fg || fg == GetShellWindow() || !wcscmp(cls, L"WorkerW") || !wcscmp(cls, L"Progman") ||
                  IsDesktopSurface(fg);  // LarpOS's own desktop, focused for its icons, covers the screen but isn't an app
  }
  if (!lastKeep) MaximizeButtonCheck(fg, !lastIgnored && !IsIconic(fg));
  RECT r{};
  bool ok = !lastIgnored && !IsIconic(fg) && GetWindowRect(fg, &r);
  MONITORINFO pm{sizeof(pm)};
  if (!lastKeep && GetMonitorInfoW(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY), &pm)) {
    bool covers = ok && r.left <= pm.rcMonitor.left && r.top <= pm.rcMonitor.top && r.right >= pm.rcMonitor.right &&
                  r.bottom >= pm.rcMonitor.bottom;
    HWND w = fg;
    if (covers) mainFull = fg;
    else if (mainFull && FgElsewhere(fg, lastIgnored, pm.rcMonitor) && StillFullOn(mainFull, pm.rcMonitor)) covers = true, w = mainFull;
    else mainFull = nullptr;
    bool ours = covers && AppFullScreen(w);
    ShellFullscreen(covers, ours, ours && !AppFullScreenFramed(w));
  }
  for (auto& s : s_space) {
    bool full = ok && r.left <= s.mon.left && r.top <= s.mon.top && r.right >= s.mon.right && r.bottom >= s.mon.bottom;
    if (full) s.full = fg;
    else if (s.full && FgElsewhere(fg, lastIgnored, s.mon) && StillFullOn(s.full, s.mon)) full = true;
    else s.full = nullptr;
    if (!full && !s.hidTaskbar) continue;
    if (HWND tb = SecondaryTaskbarOn(s.mon)) {
      if (!full) ShowWindow(tb, SW_SHOWNOACTIVATE);
      else if (IsWindowVisible(tb)) ShowWindow(tb, SW_HIDE);  // also if Explorer showed it again
    }
    s.hidTaskbar = full;
  }
  // Other displays' LarpOS menu bars hide under a full-screen window on their monitor, with the same rules.
  struct SecMon { RECT mon; HWND full; };
  static std::vector<SecMon> sec;
  std::vector<SecMon> now;
  EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR hm, HDC, LPRECT, LPARAM p) -> BOOL {
    MONITORINFO mi{sizeof(mi)};
    if (GetMonitorInfoW(hm, &mi) && !(mi.dwFlags & MONITORINFOF_PRIMARY)) ((std::vector<SecMon>*)p)->push_back({mi.rcMonitor, nullptr});
    return TRUE;
  }, (LPARAM)&now);
  for (auto& m : now)
    for (auto& o : sec) if (EqualRect(&o.mon, &m.mon)) m.full = o.full;
  sec = std::move(now);
  if (lastKeep) return;
  for (auto& m : sec) {
    bool full = ok && r.left <= m.mon.left && r.top <= m.mon.top && r.right >= m.mon.right && r.bottom >= m.mon.bottom;
    if (full) m.full = fg;
    else if (m.full && FgElsewhere(fg, lastIgnored, m.mon) && StillFullOn(m.full, m.mon)) full = true;
    else m.full = nullptr;
    ShellSecondaryFullscreen(m.mon, full, full && AppFullScreen(m.full));
  }
}
void FullscreenCheck() { FullscreenTick(); }
// Out-of-context WinEvent hooks run on the main thread's message loop. Location changes are hooked only for the
// foreground window's process (F11, a window resized to cover the screen, or dragged), so other apps cost nothing.
static HWINEVENTHOOK s_evHooks[3]{}, s_locHook = nullptr;
static DWORD s_locPid = 0;
static void CALLBACK FullscreenEvent(HWINEVENTHOOK, DWORD ev, HWND h, LONG obj, LONG child, DWORD, DWORD) {
  if (obj != OBJID_WINDOW || child != CHILDID_SELF) return;
  if (ev == EVENT_OBJECT_LOCATIONCHANGE && h != GetForegroundWindow()) return;
  // The foreground event can be handled while GetForegroundWindow() still reports the previous window (traced
  // 2026-12-17: Notepad's event with Edge still in front), so the event's own window picks the process to hook.
  HWND front = ev == EVENT_SYSTEM_FOREGROUND && h && IsWindow(h) ? h : nullptr;
  if (ev == EVENT_SYSTEM_FOREGROUND) {
    DWORD pid = 0; GetWindowThreadProcessId(front ? front : GetForegroundWindow(), &pid);
    if (pid == GetCurrentProcessId()) pid = 0;
    if (pid != s_locPid) {
      if (s_locHook) UnhookWinEvent(s_locHook);
      s_locHook = pid ? SetWinEventHook(EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE, nullptr, FullscreenEvent,
                                        pid, 0, WINEVENT_OUTOFCONTEXT) : nullptr;
      s_locPid = s_locHook ? pid : 0;
    }
  }
  FullscreenTick();
  if (front && front != GetForegroundWindow()) MaximizeNoteFront(front);
  ShellKeepOnTop();
  ShellActiveDisplayCheck();
  GenieNoteFrame(GetForegroundWindow());
}
static void FullscreenEvents(bool on) {
  for (auto& hk : s_evHooks) if (hk) { UnhookWinEvent(hk); hk = nullptr; }
  if (s_locHook) { UnhookWinEvent(s_locHook); s_locHook = nullptr; s_locPid = 0; }
  if (!on) return;
  const DWORD f = WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS;
  s_evHooks[0] = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr, FullscreenEvent, 0, 0, f);
  s_evHooks[1] = SetWinEventHook(EVENT_SYSTEM_MOVESIZESTART, EVENT_SYSTEM_MOVESIZEEND, nullptr, FullscreenEvent, 0, 0, f);
  s_evHooks[2] = SetWinEventHook(EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND, nullptr, FullscreenEvent, 0, 0, f);
  FullscreenEvent(nullptr, EVENT_SYSTEM_FOREGROUND, GetForegroundWindow(), OBJID_WINDOW, CHILDID_SELF, 0, 0);
}
static void SpaceSetPos(const TaskbarSpace& s) {
  APPBARDATA ab{sizeof(ab)}; ab.hWnd = s.h; ab.uEdge = ABE_BOTTOM;
  ab.rc = {s.mon.left, s.mon.bottom - s.thick, s.mon.right, s.mon.bottom};
  SHAppBarMessage(ABM_QUERYPOS, &ab);
  ab.rc.top = ab.rc.bottom - s.thick;
  SHAppBarMessage(ABM_SETPOS, &ab);
}
static LRESULT CALLBACK SpaceProc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
  if (m == WM_APP + 1 && wp == ABN_POSCHANGED)
    for (auto& s : s_space) if (s.h == h) SpaceSetPos(s);
  return DefWindowProcW(h, m, wp, lp);
}
static void RemoveTaskbarSpace() {
  for (auto& s : s_space) {
    if (HWND tb = s.hidTaskbar ? SecondaryTaskbarOn(s.mon) : nullptr) ShowWindow(tb, SW_SHOWNOACTIVATE);
    APPBARDATA ab{sizeof(ab)}; ab.hWnd = s.h; SHAppBarMessage(ABM_REMOVE, &ab); DestroyWindow(s.h);
  }
  s_space.clear();
}
static bool BottomEdgeShared(const RECT& mon) {
  struct Q { RECT mon; bool hit; } q{mon, false};
  EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR, HDC, LPRECT r, LPARAM p) -> BOOL {
    auto* q = (Q*)p;
    if (r->top == q->mon.bottom && r->left < q->mon.right && r->right > q->mon.left) q->hit = true;
    return TRUE;
  }, (LPARAM)&q);
  return q.hit;
}
static void SyncTaskbarSpace(bool force) {
  std::vector<TaskbarSpace> want;
  if (s_taskbarHidden && !s_hideSecondaryTaskbars) {
    HWND tb = nullptr;
    while ((tb = FindWindowExW(nullptr, tb, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) {
      MONITORINFO mi{sizeof(mi)};
      HMONITOR hm = MonitorFromWindow(tb, MONITOR_DEFAULTTONULL);
      if (!hm || !GetMonitorInfoW(hm, &mi) || (mi.dwFlags & MONITORINFOF_PRIMARY) || !BottomEdgeShared(mi.rcMonitor)) continue;
      UINT dx = 96, dy = 96; GetDpiForMonitor(hm, MDT_EFFECTIVE_DPI, &dx, &dy);
      want.push_back({nullptr, mi.rcMonitor, MulDiv(48, dx, 96), false});  // Windows 11's taskbar is 48 DIPs tall
    }
  }
  bool same = !force && want.size() == s_space.size();
  for (size_t i = 0; same && i < want.size(); i++)
    same = EqualRect(&want[i].mon, &s_space[i].mon) && want[i].thick == s_space[i].thick;
  if (same) return;
  RemoveTaskbarSpace();
  static bool reg = false;
  if (!reg) {
    WNDCLASSEXW wc{sizeof(wc)}; wc.lpfnWndProc = SpaceProc; wc.hInstance = g_inst; wc.lpszClassName = L"LarpOSTaskbarSpace";
    RegisterClassExW(&wc); reg = true;
  }
  for (auto& s : want) {
    // Never shown: an appbar reserves its strip whether or not its window is visible.
    s.h = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"LarpOSTaskbarSpace", L"", WS_POPUP, 0, 0, 0, 0,
                          nullptr, nullptr, g_inst, nullptr);
    APPBARDATA ab{sizeof(ab)}; ab.hWnd = s.h; ab.uCallbackMessage = WM_APP + 1;
    if (!s.h || !SHAppBarMessage(ABM_NEW, &ab)) { if (s.h) DestroyWindow(s.h); continue; }
    SpaceSetPos(s);
    s_space.push_back(s);
  }
  if (!s_main) return;
  if (s_space.empty()) KillTimer(s_main, TIMER_FULLSCREEN);
  else { SetTimer(s_main, TIMER_FULLSCREEN, 250, nullptr); FullscreenTick(); }
}
// A hidden taskbar still reserves its 48 px of the work area, so maximized windows stopped above it and under the Dock.
// Auto-hide releases that reservation. The mark in HKCU records that the user's setting was "off" so a later start or
// `--quit` can put it back even if this process was killed.
static void SetTaskbarAutoHide(bool on) {
  HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
  if (!tray) return;
  APPBARDATA ab{sizeof(ab)}; ab.hWnd = tray;
  UINT st = (UINT)SHAppBarMessage(ABM_GETSTATE, &ab);
  DWORD mark = 0, sz = sizeof(mark);
  // Builds named iPear or iWindows kept the mark under their own key; carry it over so a killed old run still gets repaired.
  for (const wchar_t* legacy : {L"Software\\iPear", L"Software\\iWindows"}) {
    sz = sizeof(mark);
    if (RegGetValueW(HKEY_CURRENT_USER, legacy, kAutoHideMark, RRF_RT_REG_DWORD, nullptr, &mark, &sz) == ERROR_SUCCESS) {
      RegSetKeyValueW(HKEY_CURRENT_USER, kRegKey, kAutoHideMark, REG_DWORD, &mark, sizeof(mark));
      RegDeleteTreeW(HKEY_CURRENT_USER, legacy);
    }
  }
  sz = sizeof(mark);
  bool owned = RegGetValueW(HKEY_CURRENT_USER, kRegKey, kAutoHideMark, RRF_RT_REG_DWORD, nullptr, &mark, &sz) == ERROR_SUCCESS;
  if (on) {
    if (st & ABS_AUTOHIDE) return;  // already auto-hide (the user's choice, or ours from a killed run with the mark kept)
    DWORD one = 1;
    RegSetKeyValueW(HKEY_CURRENT_USER, kRegKey, kAutoHideMark, REG_DWORD, &one, sizeof(one));
    ab.lParam = st | ABS_AUTOHIDE;
  } else {
    if (!owned) return;
    RegDeleteKeyValueW(HKEY_CURRENT_USER, kRegKey, kAutoHideMark);
    ab.lParam = st & ~ABS_AUTOHIDE;
  }
  SHAppBarMessage(ABM_SETSTATE, &ab);
}
static void RestoreTaskbar() {
  if (!s_taskbarHidden) return;
  RemoveTaskbarSpace();
  SetTaskbarAutoHide(false);
  SetTaskbarVisible(true);
  s_taskbarHidden = false;
}

// Windows' own minimize/maximize animation (DWM zooming the window toward the taskbar) would play under the genie
// (genie.cpp), so LarpOS turns it off for this session only: no SPIF_UPDATEINIFILE, so the saved setting in WindowMetrics
// stays the user's choice and signing out resets it. No broadcast either; nothing else caches it (tested 2026-12-17).
// Restoring re-applies the saved setting. The mark in HKCU lets a later start or `--quit` do that after a crash or kill.
static bool s_genie = true;  // --keep-minimize: Windows' animation, no genie
static const wchar_t* kMinAnimMark = L"MinAnimateRestore";
static void SetMinimizeAnimationOff(bool off) {
  ANIMATIONINFO ai{sizeof(ai)};
  if (!SystemParametersInfoW(SPI_GETANIMATION, sizeof(ai), &ai, 0)) return;
  DWORD mark = 0, sz = sizeof(mark);
  bool owned = RegGetValueW(HKEY_CURRENT_USER, kRegKey, kMinAnimMark, RRF_RT_REG_DWORD, nullptr, &mark, &sz) == ERROR_SUCCESS;
  if (off) {
    if (!ai.iMinAnimate) return;  // already off: the user's choice, or ours from a killed run (its mark is kept)
    DWORD one = 1;
    RegSetKeyValueW(HKEY_CURRENT_USER, kRegKey, kMinAnimMark, REG_DWORD, &one, sizeof(one));
    ai.iMinAnimate = 0;
  } else {
    if (!owned) return;
    RegDeleteKeyValueW(HKEY_CURRENT_USER, kRegKey, kMinAnimMark);
    wchar_t saved[8] = L""; sz = sizeof(saved);
    bool read = RegGetValueW(HKEY_CURRENT_USER, L"Control Panel\\Desktop\\WindowMetrics", L"MinAnimate", RRF_RT_REG_SZ,
                             nullptr, saved, &sz) == ERROR_SUCCESS;
    ai.iMinAnimate = !read || _wtoi(saved) != 0;  // missing value: Windows' default is on
  }
  SystemParametersInfoW(SPI_SETANIMATION, sizeof(ai), &ai, 0);
}

static bool IsShellUi(HWND h) {  // taskbar, tray overflow, Start, Search, Quick Settings and notification flyouts
  if (!h) return false;
  wchar_t cls[64] = L""; GetClassNameW(h, cls, 64);
  if (!wcscmp(cls, L"CabinetWClass")) return false;  // a File Explorer window is a normal app
  DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
  std::wstring exe;
  if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
    wchar_t b[MAX_PATH]; DWORD n = MAX_PATH;
    if (QueryFullProcessImageNameW(p, 0, b, &n)) exe = b;
    CloseHandle(p);
  }
  exe = exe.substr(exe.find_last_of(L'\\') + 1);
  for (const wchar_t* e : {L"explorer.exe", L"StartMenuExperienceHost.exe", L"SearchHost.exe", L"ShellExperienceHost.exe", L"ShellHost.exe"})
    if (!_wcsicmp(exe.c_str(), e)) return true;
  return false;
}
void PeekTaskbar() {
  HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
  if (!tray) return;
  s_peeking = true; s_peekIdle = 0;
  ShowWindow(tray, SW_SHOW);
  SetForegroundWindow(tray);  // allowed: the click on the menu bar was the last input; it also slides an auto-hide taskbar up
  if (s_main) SetTimer(s_main, TIMER_PEEK, 200, nullptr);
}
static void PeekTick() {
  HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
  RECT r{}; POINT p{};
  if (tray) { GetWindowRect(tray, &r); GetCursorPos(&p); }
  bool inUse = tray && (PtInRect(&r, p) || IsShellUi(GetForegroundWindow()));
  s_peekIdle = inUse ? 0 : s_peekIdle + 1;
  if (!tray || s_peekIdle >= 4) {  // ~0.8 s after the pointer and focus have left the taskbar and its flyouts
    if (tray && s_taskbarHidden) ShowWindow(tray, SW_HIDE);
    s_peeking = false;
    KillTimer(s_main, TIMER_PEEK);
  }
}
static void HideSecondaryTaskbars() {
  HWND tb = nullptr;
  while (s_taskbarHidden && s_hideSecondaryTaskbars && (tb = FindWindowExW(nullptr, tb, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr)
    if (IsWindowVisible(tb)) ShowWindow(tb, SW_HIDE);
}
// Explorer re-shows secondary taskbars for several seconds after auto-hide is switched on and the menu-bar appbars
// register (QA saw the HP's still up 6 s after start), so check every 250 ms for the first 10 s.
static const UINT_PTR TIMER_SECONDARY = 5;
static int s_secondaryTicks = 0;
static void StartSecondaryHide() {
  if (!s_main || !s_taskbarHidden || !s_hideSecondaryTaskbars) return;
  s_secondaryTicks = 40;
  SetTimer(s_main, TIMER_SECONDARY, 250, nullptr);
}
static void SecondaryHideTick() {
  if (--s_secondaryTicks <= 0) KillTimer(s_main, TIMER_SECONDARY);
  if (!s_peeking) HideSecondaryTaskbars();
}
// Explorer shows a new taskbar (and forgets appbars) when it restarts; hide it again unless the user is in Start or a flyout.
static void WatchTick() {
  HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
  if (!tray) return;
  if (tray != s_trayWnd) {
    // Explorer restarted, or LarpOS started at sign-in (Run on Startup) before the taskbar existed, when auto-hide
    // and the appbars could not be set. The main window is message-only, so it never gets the TaskbarCreated broadcast.
    bool first = s_trayWnd == nullptr;
    s_trayWnd = tray;
    if (s_taskbarHidden) SetTaskbarAutoHide(true);
    ReRegisterAppBars(); StartSecondaryHide();
    SyncTaskbarSpace(true);
    if (first) SetTimer(s_main, TIMER_WATCH, 2000, nullptr);  // back from the 250 ms wait for Explorer
  } else {
    SyncTaskbarSpace(false);  // a monitor plugged in, removed or moved
  }
  FullscreenTick();  // catches a full-screen window closing with no foreground window left to send an event
  ShellKeepOnTop();
  if (!s_taskbarHidden || s_peeking || IsShellUi(GetForegroundWindow())) return;
  if (IsWindowVisible(tray)) ShowWindow(tray, SW_HIDE);
  HideSecondaryTaskbars();  // Explorer shows them again after a display change
}

// Start menu replacement: the Windows key pressed alone and Ctrl+Esc open Spotlight's Applications view (off with
// --keep-start-menu). The low-level hooks run on their own thread so painting on the main thread never delays input,
// and Windows removes them when the process ends for any reason, so Start can't stay broken after a kill.
struct StartKeyFilter {  // pure decision logic, fed every keyboard event that LarpOS didn't inject itself
  enum Act { Pass, Swallow, Toggle, MaskWinUp, MaskOnly };
  DWORD winVk = 0, lastWin = 0;
  bool dirty = false, clicked = false;  // another key / a mouse click while Win was down
  bool escHeld = false;  // another key / a mouse click while Win was down
  Act Key(DWORD vk, bool down, DWORD t, bool ctrl, bool shift, bool alt) {
    if (vk == VK_LWIN || vk == VK_RWIN) {
      if (down) {
        if (winVk == vk && t - lastWin < 1500) { lastWin = t; return Pass; }  // auto-repeat
        if (winVk && winVk != vk) { dirty = true; return Pass; }             // the other Win key as well
        // A fresh press. Also after a key-up Windows never delivered (Win+L locks before the key-up arrives).
        winVk = vk; lastWin = t; dirty = ctrl || shift || alt; clicked = false;
        return Pass;
      }
      if (vk != winVk) return Pass;
      winVk = 0;
      // Windows still opens Start after Win+click, so that key-up is masked too, without opening Spotlight.
      return dirty ? Pass : clicked ? MaskOnly : MaskWinUp;
    }
    if (vk == VK_ESCAPE && (escHeld || (down && ctrl && !shift && !alt && !winVk))) {  // Ctrl+Shift+Esc = Task Manager
      bool first = down && !escHeld;
      escHeld = down;
      return first ? Toggle : Swallow;  // its repeats and key-up are swallowed too
    }
    if (down && winVk) dirty = true;
    return Pass;
  }
  void Mouse() { if (winVk) clicked = true; }
};
static StartKeyFilter s_startKeys;
static bool s_replaceStart = true;
static HHOOK s_kbHook = nullptr, s_msHook = nullptr;
static HANDLE s_hookThread = nullptr;
static DWORD s_hookTid = 0;
static const ULONG_PTR kOwnInput = 0x69506561;  // dwExtraInfo of the keys LarpOS injects
static const UINT WM_LARPOS_STARTKEY = WM_APP + 9;
static LRESULT CALLBACK StartMouseProc(int code, WPARAM wp, LPARAM lp) {
  if (code == HC_ACTION && wp != WM_MOUSEMOVE) s_startKeys.Mouse();
  return CallNextHookEx(nullptr, code, wp, lp);
}
static const UINT WM_LARPOS_FULLSCREEN = WM_APP + 11;
static const UINT WM_LARPOS_NOTIFY = WM_APP + 13;     // UiNotificationsChanged; wParam = arrived id
static const UINT WM_LARPOS_VOLUMEKEY = WM_APP + 14;  // StartKeyProc; wParam = +1, -1, or 0 for mute
static const UINT WM_LARPOS_BRIGHTNESS = WM_APP + 15; // UiBrightnessChanged; wParam = 0..100
static bool s_volumeKeys = true;  // --keep-volume-keys
static LRESULT CALLBACK StartKeyProc(int code, WPARAM wp, LPARAM lp) {
  auto* k = (KBDLLHOOKSTRUCT*)lp;
  if (code != HC_ACTION || k->dwExtraInfo == kOwnInput) return CallNextHookEx(nullptr, code, wp, lp);
  // Volume keys: LarpOS steps the volume and shows its own pop-up, so Windows' flyout never sees the key. Only a post
  // here, so the hook adds no latency; a hung main thread leaves the keys to Windows.
  if (s_volumeKeys && (k->vkCode == VK_VOLUME_UP || k->vkCode == VK_VOLUME_DOWN || k->vkCode == VK_VOLUME_MUTE) &&
      !IsHungAppWindow(s_main)) {
    static bool muteHeld = false;  // mute doesn't auto-repeat, as on macOS
    bool down = !(k->flags & LLKHF_UP);
    if (k->vkCode == VK_VOLUME_MUTE) {
      if (down && !muteHeld) PostMessageW(s_main, WM_LARPOS_VOLUMEKEY, 0, 0);
      muteHeld = down;
    } else if (down) {
      PostMessageW(s_main, WM_LARPOS_VOLUMEKEY, k->vkCode == VK_VOLUME_UP ? 1 : (WPARAM)-1, 0);
    }
    return 1;
  }
  auto held = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
  if (k->vkCode == VK_F11) {  // F11 leaves LarpOS's own full screen; the app never sees it, so it can't toggle twice
    static bool f11Held = false;
    bool down = !(k->flags & LLKHF_UP);
    if (f11Held) { if (!down) f11Held = false; return 1; }  // its repeats and key-up
    if (down && !s_startKeys.winVk && !held(VK_CONTROL) && !held(VK_SHIFT) && !held(VK_MENU) &&
        AppFullScreen(GetForegroundWindow()) && !IsHungAppWindow(s_main)) {
      f11Held = true;
      PostMessageW(s_main, WM_LARPOS_FULLSCREEN, 0, 0);
      return 1;
    }
  }
  if (!s_replaceStart) return CallNextHookEx(nullptr, code, wp, lp);
  auto act = s_startKeys.Key(k->vkCode, !(k->flags & LLKHF_UP), k->time, held(VK_CONTROL), held(VK_SHIFT), held(VK_MENU));
  // Mouse hook only while a Win key is down, so ordinary mouse input never passes through LarpOS.
  if (s_startKeys.winVk && !s_msHook) s_msHook = SetWindowsHookExW(WH_MOUSE_LL, StartMouseProc, g_inst, 0);
  else if (!s_startKeys.winVk && s_msHook) { UnhookWindowsHookEx(s_msHook); s_msHook = nullptr; }
  // A hung main thread couldn't show Spotlight: leave the key to Windows so Start still works.
  if (act == StartKeyFilter::Pass || IsHungAppWindow(s_main)) return CallNextHookEx(nullptr, code, wp, lp);
  if (act == StartKeyFilter::MaskWinUp || act == StartKeyFilter::MaskOnly) {
    // Start opens on a Win key-up with nothing since its key-down. Hold this key-up back and replay it after an
    // unassigned key (0xE8) in one SendInput, so Windows sees a Win+key combination and ignores it.
    INPUT in[3]{};
    for (auto& i : in) { i.type = INPUT_KEYBOARD; i.ki.dwExtraInfo = kOwnInput; }
    in[0].ki.wVk = 0xE8;
    in[1].ki.wVk = 0xE8; in[1].ki.dwFlags = KEYEVENTF_KEYUP;
    in[2].ki.wVk = (WORD)k->vkCode; in[2].ki.wScan = (WORD)k->scanCode; in[2].ki.dwFlags = KEYEVENTF_KEYUP | KEYEVENTF_EXTENDEDKEY;
    if (SendInput(3, in, sizeof(INPUT)) != 3) return CallNextHookEx(nullptr, code, wp, lp);
  }
  if (act == StartKeyFilter::Toggle || act == StartKeyFilter::MaskWinUp) PostMessageW(s_main, WM_LARPOS_STARTKEY, 0, 0);
  return 1;
}
// ---------- The Dock follows the pointer ----------
// macOS moves the Dock to the display whose bottom edge you push the pointer against. The laptop's bottom edge is free,
// so the pointer stops there by itself: resting on its last row summons the Dock. The HP sits above the laptop, so its
// bottom edge leads into the laptop and the pointer would just cross. There LarpOS holds the pointer at the edge for a
// short push: stop at the edge and the Dock comes over; keep pushing and the pointer crosses as usual. The same hold
// lets the Dock peek at the HP's bottom edge over a full-screen window. Dragging (a button down) is never held.
// The timing rules are DockPush (dockpush.h).
static bool s_dockFollow = true;  // --keep-dock-on-main
static SRWLOCK s_dfLock = SRWLOCK_INIT;
static RECT s_dfDockMon{};
static bool s_dfDockHidden = false;
void DockFollowSetState(const RECT& dockMon, bool dockHidden) {
  AcquireSRWLockExclusive(&s_dfLock);
  s_dfDockMon = dockMon; s_dfDockHidden = dockHidden;
  ReleaseSRWLockExclusive(&s_dfLock);
}
static const UINT WM_LARPOS_DOCKTO = WM_APP + 12;
// Input-thread state: the display whose shared bottom edge holds the pointer while s_edgeHook is installed.
static DockPush s_dockPush;
static HHOOK s_edgeHook = nullptr;
static RECT s_edgeMon{}, s_pollMon{};
static bool s_pollShared = false;
static UINT_PTR s_dfTimer = 0;
static UINT s_dfInterval = 0;
static bool ButtonsDown() {
  return (GetAsyncKeyState(VK_LBUTTON) | GetAsyncKeyState(VK_RBUTTON) | GetAsyncKeyState(VK_MBUTTON)) & 0x8000;
}
static LRESULT CALLBACK DockEdgeProc(int code, WPARAM wp, LPARAM lp) {
  if (code == HC_ACTION && wp == WM_MOUSEMOVE) {
    auto* m = (MSLLHOOKSTRUCT*)lp;
    POINT cur{};
    if (m->pt.y >= s_edgeMon.bottom && m->pt.x >= s_edgeMon.left && m->pt.x < s_edgeMon.right && GetCursorPos(&cur) &&
        PtInRect(&s_edgeMon, cur) && !ButtonsDown() && s_dockPush.Cross(m->pt.y - (s_edgeMon.bottom - 1), m->time)) {
      SetCursorPos(m->pt.x, s_edgeMon.bottom - 1);  // keep the sideways part of the move
      return 1;
    }
  }
  return CallNextHookEx(nullptr, code, wp, lp);
}
static void DockFollowPoll() {
  POINT p{};
  MONITORINFO mi{sizeof(mi)};
  bool multi = s_dockFollow && GetSystemMetrics(SM_CMONITORS) > 1 && GetCursorPos(&p) &&
               GetMonitorInfoW(MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST), &mi);
  bool hook = false, nearEdge = false;
  if (multi) {
    if (!EqualRect(&mi.rcMonitor, &s_pollMon)) {
      s_pollMon = mi.rcMonitor; s_pollShared = BottomEdgeShared(mi.rcMonitor); s_dockPush.Reset();
    }
    AcquireSRWLockShared(&s_dfLock);
    RECT dock = s_dfDockMon; bool hidden = s_dfDockHidden;
    ReleaseSRWLockShared(&s_dfLock);
    bool onDock = EqualRect(&dock, &mi.rcMonitor) != 0;
    bool buttons = ButtonsDown();
    int fromBottom = mi.rcMonitor.bottom - 1 - p.y;
    nearEdge = fromBottom < 240;
    // Hold the pointer at a shared edge to summon the Dock, or to let it peek over a full-screen window.
    hook = s_pollShared && (!onDock || hidden) && nearEdge && !buttons;
    if (hook) s_edgeMon = mi.rcMonitor;
    if (!onDock) {
      if (s_dockPush.Poll(fromBottom, s_pollShared, buttons, GetTickCount()))
        PostMessageW(s_main, WM_LARPOS_DOCKTO, 0, MAKELPARAM((short)p.x, (short)p.y));
    } else if (!(s_pollShared && hidden)) {
      s_dockPush.Reset();
    }
  }
  if (hook && !s_edgeHook) s_edgeHook = SetWindowsHookExW(WH_MOUSE_LL, DockEdgeProc, g_inst, 0);
  else if (!hook && s_edgeHook) { UnhookWindowsHookEx(s_edgeHook); s_edgeHook = nullptr; s_dockPush.push = 0; }
  // 50 ms near a bottom edge, 150 ms elsewhere, once a second with one display.
  UINT want = !multi ? 1000 : nearEdge ? 50 : 150;
  if (want != s_dfInterval) { s_dfTimer = SetTimer(nullptr, s_dfTimer, want, nullptr); s_dfInterval = want; }
}
static DWORD WINAPI StartKeysThread(void* ready) {
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
  MSG m;
  PeekMessageW(&m, nullptr, 0, 0, PM_NOREMOVE);  // create the queue before StartKeysStop can post WM_QUIT
  s_kbHook = SetWindowsHookExW(WH_KEYBOARD_LL, StartKeyProc, g_inst, 0);
  SetEvent((HANDLE)ready);
  if (s_dockFollow) DockFollowPoll();
  while (GetMessageW(&m, nullptr, 0, 0) > 0)
    if (m.message == WM_TIMER && !m.hwnd && m.wParam == s_dfTimer) DockFollowPoll();
  if (s_dfTimer) KillTimer(nullptr, s_dfTimer);
  if (s_edgeHook) UnhookWindowsHookEx(s_edgeHook);
  if (s_msHook) UnhookWindowsHookEx(s_msHook);
  if (s_kbHook) UnhookWindowsHookEx(s_kbHook);
  s_msHook = s_kbHook = s_edgeHook = nullptr;
  s_dfTimer = 0; s_dfInterval = 0;
  return 0;
}
static void StartKeysStart() {
  HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  s_hookThread = CreateThread(nullptr, 0, StartKeysThread, ready, 0, &s_hookTid);
  if (s_hookThread) WaitForSingleObject(ready, 2000);
  CloseHandle(ready);
}
static void StartKeysStop(DWORD waitMs) {
  if (!s_hookThread) return;
  PostThreadMessageW(s_hookTid, WM_QUIT, 0, 0);
  WaitForSingleObject(s_hookThread, waitMs);
  CloseHandle(s_hookThread);
  s_hookThread = nullptr;
}

// Wallpaper slideshow and Windows Spotlight change the picture without any WM_SETTINGCHANGE; Explorer only rewrites
// %APPDATA%\Microsoft\Windows\Themes\TranscodedWallpaper (seen with AdvanceSlideshow on 26200). Watch that folder and
// let the main thread reload once the writes settle.
static const UINT WM_LARPOS_WALLPAPER = WM_APP + 10;
static const UINT_PTR TIMER_WALLPAPER = 4;
static HANDLE s_wpThread = nullptr, s_wpStop = nullptr;
static int s_wpRetries = 0;
static DWORD WINAPI WallpaperWatchThread(void* change) {
  HANDLE waits[2] = {s_wpStop, (HANDLE)change};
  while (WaitForMultipleObjects(2, waits, FALSE, INFINITE) == WAIT_OBJECT_0 + 1) {
    PostMessageW(s_main, WM_LARPOS_WALLPAPER, 0, 0);
    if (!FindNextChangeNotification((HANDLE)change)) break;
  }
  FindCloseChangeNotification((HANDLE)change);
  return 0;
}
static void WallpaperWatchStart() {
  wchar_t dir[MAX_PATH];
  if (!ExpandEnvironmentStringsW(L"%APPDATA%\\Microsoft\\Windows\\Themes", dir, MAX_PATH)) return;
  HANDLE change = FindFirstChangeNotificationW(dir, FALSE, FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_FILE_NAME);
  if (change == INVALID_HANDLE_VALUE) return;
  s_wpStop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  s_wpThread = CreateThread(nullptr, 0, WallpaperWatchThread, change, 0, nullptr);
  if (!s_wpThread) { FindCloseChangeNotification(change); CloseHandle(s_wpStop); s_wpStop = nullptr; }
}
static void WallpaperWatchStop() {
  if (!s_wpThread) return;
  SetEvent(s_wpStop);
  WaitForSingleObject(s_wpThread, 1000);
  CloseHandle(s_wpThread); CloseHandle(s_wpStop);
  s_wpThread = s_wpStop = nullptr;
}
static void WallpaperTick(HWND h) {
  KillTimer(h, TIMER_WALLPAPER);
  if (RegenerateWallpaper()) RenderAll();
  if (WallpaperRetryNeeded() && ++s_wpRetries <= 5) SetTimer(h, TIMER_WALLPAPER, 1000, nullptr);
  else s_wpRetries = 0;
}

// A crashed process can sit in Windows Error Reporting for a while; unhook first so the Win key reaches Start again.
// Each stage flag below is set only after that stage completed, so a fault during startup never runs restore code
// against half-initialised state (which turned the original crash into a cascade of second-chance crashes in WER).
static bool s_keysStarted = false, s_genieStarted = false, s_shellCreated = false;
static LONG WINAPI CrashFilter(EXCEPTION_POINTERS*) {
  try {
    if (s_keysStarted) StartKeysStop(200);
    if (s_genieStarted) GenieStop();
    SetMinimizeAnimationOff(false);
    RestoreTaskbar();
    RestoreAppFullScreens();
    if (s_shellCreated) DestroyShell();
  } catch (...) {}
  return EXCEPTION_CONTINUE_SEARCH;
}

static bool SystemUsesDark() {
  DWORD v = 1, sz = sizeof(v);
  RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
               L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &v, &sz);
  return v == 0;
}

void UiNotificationsChanged(unsigned arrived) { if (s_main) PostMessageW(s_main, WM_LARPOS_NOTIFY, arrived, 0); }
void UiBrightnessChanged(int pct) { if (s_main) PostMessageW(s_main, WM_LARPOS_BRIGHTNESS, (WPARAM)pct, 0); }
// Windows dims the panel after a minute or more without input ("Dim display after") and brightens it again on the next
// input; macOS shows no pop-up for either. Brightness keys need not count as input (the firmware may handle them), so
// only a long idle marks a change as Windows' own, plus the one change that follows it.
static bool BrightnessChangeIsUser() {
  static bool afterIdleDim = false;
  LASTINPUTINFO li{sizeof(li)};
  DWORD idle = GetLastInputInfo(&li) ? GetTickCount() - li.dwTime : 0;
  if (idle >= 55000) { afterIdleDim = true; return false; }
  if (afterIdleDim) { afterIdleDim = false; return idle > 3000; }  // the restore lands right after the waking input
  return true;
}
static LRESULT CALLBACK MainProc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
  switch (m) {
    case WM_HOTKEY:
      if (wp == HK_SPOTLIGHT) ShowSpotlight(!SpotlightVisible());
      if (wp == HK_MISSION) ToggleMissionControl();
      return 0;
    case WM_TIMER:
      if (wp == TIMER_PEEK) PeekTick();
      else if (wp == TIMER_WATCH) WatchTick();
      else if (wp == TIMER_FULLSCREEN) FullscreenTick();
      else if (wp == TIMER_SECONDARY) SecondaryHideTick();
      else if (wp == TIMER_WALLPAPER) WallpaperTick(h);
      return 0;
    // One wallpaper change is several writes over ~0.5 s: restart the timer on each and reload after the last.
    case WM_LARPOS_WALLPAPER: s_wpRetries = 0; SetTimer(h, TIMER_WALLPAPER, 400, nullptr); return 0;
    case WM_APP + 7: CaptureOnFrame(); return 0;  // capture.cpp: new screen frame behind the glass
    case WM_LARPOS_STARTKEY: ToggleSpotlightApps(); return 0;  // Win alone or Ctrl+Esc (StartKeyProc)
    case WM_LARPOS_FULLSCREEN: SetAppFullScreen(GetForegroundWindow(), false); return 0;  // F11 (StartKeyProc)
    case WM_LARPOS_DOCKTO:  // DockFollowPoll: the pointer pushed against this display's bottom edge
      ShellDockToMonitor(MonitorFromPoint(POINT{(short)LOWORD(lp), (short)HIWORD(lp)}, MONITOR_DEFAULTTONULL));
      return 0;
    case WM_LARPOS_NOTIFY: ShellNotificationsChanged((unsigned)wp); return 0;
    case WM_LARPOS_VOLUMEKEY: {
      float level = 0; bool muted = false;
      // A failed call marks the endpoint stale (output device changed), so one retry reaches the new device.
      if (VolumeStep((int)(INT_PTR)wp, &level, &muted) || VolumeStep((int)(INT_PTR)wp, &level, &muted))
        ShowLevelHud(0, level, muted);
      return 0;
    }
    case WM_LARPOS_BRIGHTNESS:
      if (BrightnessChangeIsUser()) ShowLevelHud(1, (int)wp / 100.f);
      return 0;
    case WM_ENDSESSION:
      StartKeysStop(500); GenieStop(); SetMinimizeAnimationOff(false); RestoreTaskbar(); RestoreAppFullScreens(); DestroyShell();
      return 0;
    case WM_CLOSE: DestroyWindow(h); return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
  }
  return DefWindowProcW(h, m, wp, lp);
}

static bool SavePng(IWICBitmap* bmp, const wchar_t* path) {
  Com<IWICStream> st; Com<IWICBitmapEncoder> enc; Com<IWICBitmapFrameEncode> fr;
  if (FAILED(G.wic->CreateStream(&st)) || FAILED(st->InitializeFromFilename(path, GENERIC_WRITE))) return false;
  G.wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc);
  enc->Initialize(st, WICBitmapEncoderNoCache);
  enc->CreateNewFrame(&fr, nullptr);
  fr->Initialize(nullptr);
  UINT w, hh; bmp->GetSize(&w, &hh);
  fr->SetSize(w, hh);
  WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
  fr->SetPixelFormat(&fmt);
  fr->WriteSource(bmp, nullptr);
  fr->Commit();
  return SUCCEEDED(enc->Commit());
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
  g_inst = inst;
  int argc; wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  std::wstring snapPath, benchPath, iconPath; int scene = 0, forceTheme = -1, snapW = 0, snapH = 0, iconSize = 256;
  for (int i = 1; i < argc; i++) {
    std::wstring a = argv[i];
    if (a == L"--snapshot" && i + 1 < argc) { snapPath = argv[++i]; g_snapshot = true; }
    else if (a == L"--scene" && i + 1 < argc) scene = _wtoi(argv[++i]);
    else if (a == L"--size" && i + 2 < argc) { snapW = _wtoi(argv[++i]); snapH = _wtoi(argv[++i]); }
    else if (a == L"--dark") forceTheme = 1;
    else if (a == L"--light") forceTheme = 0;
    else if (a == L"--keep-taskbar") s_hideTaskbar = false;
    else if (a == L"--keep-start-menu") s_replaceStart = false;
    else if (a == L"--keep-maximize") s_maximizeFullScreen = false;
    else if (a == L"--keep-secondary-taskbar") s_hideSecondaryTaskbars = false;
    else if (a == L"--keep-minimize") s_genie = false;
    else if (a == L"--keep-dock-on-main") s_dockFollow = false;
    else if (a == L"--keep-volume-keys") s_volumeKeys = false;
    else if (a == L"--legacy-glass") g_legacyGlass = true;
    else if (a == L"--no-refraction") g_refraction = false;
    else if (a == L"--no-chroma") g_chroma = 0;
    else if (a == L"--no-capture-glass") g_captureGlass = false;
    else if (a == L"--finder-scroll" && i + 1 < argc) { extern float g_finderSnapScroll; g_finderSnapScroll = (float)_wtof(argv[++i]); }
    else if (a == L"--finder-view" && i + 1 < argc) { extern int g_finderSnapView; g_finderSnapView = _wtoi(argv[++i]); }
    else if (a == L"--desktop-icons") { extern bool g_deskSnap; g_deskSnap = true; }  // snapshots: sample desktop icons
    else if (a == L"--wallpaper-file" && i + 1 < argc) g_wallpaperFile = argv[i++];
    else if (a == L"--battery" && i + 1 < argc) {  // snapshots: fake the menu bar battery
      extern int g_battSimPct, g_battSimState;
      g_battSimPct = _wtoi(argv[++i]);
      std::wstring st = argv[++i];
      g_battSimState = st == L"charging" ? 1 : st == L"plugged" ? 2 : st == L"saver" ? 3 : st == L"saver-charging" ? 4 : 0;
    }
    else if (a == L"--bench" && i + 1 < argc) { benchPath = argv[++i]; g_snapshot = true; }
    else if (a == L"--icon" && i + 2 < argc) { iconPath = argv[++i]; iconSize = _wtoi(argv[++i]); g_snapshot = true; }
    else if (a == L"--quit") {
      bool found = false;
      for (const wchar_t* cls : {L"LarpOSMain", L"iPearMain"})  // iPearMain = a build from before the rename
        if (HWND h = FindWindowExW(HWND_MESSAGE, nullptr, cls, nullptr)) { PostMessageW(h, WM_CLOSE, 0, 0); found = true; }
      if (!found) {  // shell already gone (killed): put the taskbar and the minimize animation back anyway
        s_taskbarHidden = true; RestoreTaskbar();
        SetMinimizeAnimationOff(false);
      }
      return 0;
    }
  }
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) {
    MessageBoxW(nullptr, L"COM failed to initialise.", L"LarpOS", MB_ICONERROR);
    return 1;
  }
  OleInitialize(nullptr);  // drag and drop (dragdrop.cpp); joins the apartment opened above

  HANDLE mutex = nullptr;
  if (!g_snapshot) {
    mutex = CreateMutexW(nullptr, TRUE, L"LarpOS.Shell");
    if (GetLastError() == ERROR_ALREADY_EXISTS) return 0;
    // A build from before the rename would fight this one for the taskbar, Dock and Win key: quit it and wait for it.
    if (HWND old = FindWindowExW(HWND_MESSAGE, nullptr, L"iPearMain", nullptr)) {
      DWORD pid = 0; GetWindowThreadProcessId(old, &pid);
      HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, pid);
      PostMessageW(old, WM_CLOSE, 0, 0);
      if (p) { WaitForSingleObject(p, 8000); CloseHandle(p); }
    }
  }
  G.scale = PrimaryDpi() / 96.f;
  G.screenW = snapW ? snapW : GetSystemMetrics(SM_CXSCREEN);
  G.screenH = snapH ? snapH : GetSystemMetrics(SM_CYSCREEN);
  if (snapW) G.scale = 1.f;
  ApplyTheme(forceTheme >= 0 ? forceTheme == 1 : SystemUsesDark());
  if (!GfxInit()) { MessageBoxW(nullptr, L"Direct2D/DirectWrite failed to initialise.", L"LarpOS", MB_ICONERROR); return 1; }
  if (!iconPath.empty()) {
    // App icon (squircle emblem on transparent) for build-installer.ps1 to pack into LarpOS.ico.
    Com<IWICBitmap> bmp; Com<ID2D1RenderTarget> rt;
    G.wic->CreateBitmap(iconSize, iconSize, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp);
    auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.f, 96.f);
    if (FAILED(G.d2d->CreateWicBitmapRenderTarget(bmp, props, &rt))) return 2;
    GfxBindTarget(rt);
    float m = iconSize * 0.04f;
    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));
    DrawIcon(rt, Icon::Emblem, RF(m, m, iconSize - m, iconSize - m));
    HRESULT hr = rt->EndDraw();
    return SUCCEEDED(hr) && SavePng(bmp, iconPath.c_str()) ? 0 : 3;
  }
  RegenerateWallpaper();

  if (!benchPath.empty()) {
    // Offscreen frame timing on the same hardware DC render target the live shell paints with (no windows shown).
    auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.f * G.scale, 96.f * G.scale);
    if (FAILED(G.d2d->CreateDCRenderTarget(&props, &g_dcrt))) return 2;
    GfxBindTarget(g_dcrt);
    CreateShell();
    extern Surface* BenchDock();
    extern Surface* BenchFinder();
    LARGE_INTEGER f; QueryPerformanceFrequency(&f);
    FILE* out = nullptr;
    if (_wfopen_s(&out, benchPath.c_str(), L"w") || !out) return 4;
    fprintf(out, "surface,size_px,glass,median_ms_per_frame\n");
    extern Surface* BenchSpotlight();
    extern bool g_edgeRim;
    // spotlight: new-flat = old gradient rim, new-refract = macOS 27 edge rim (it has no lens over other apps)
    std::pair<const char*, Surface*> cases[] = {{"dock", BenchDock()}, {"finder", BenchFinder()}, {"spotlight", BenchSpotlight()}};
    for (auto [name, s] : cases) {
      s->Layout();
      int pw = (int)std::ceil(s->w * G.scale), ph = (int)std::ceil(s->h * G.scale);
      HDC dc = CreateCompatibleDC(nullptr);
      BITMAPINFO bi{};
      bi.bmiHeader = {sizeof(BITMAPINFOHEADER), pw, -ph, 1, 32, BI_RGB};
      void* bits = nullptr;
      HBITMAP dib = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
      HGDIOBJ old = SelectObject(dc, dib);
      RECT rc{0, 0, pw, ph};
      std::vector<double> v1, flat, nw;
      for (int round = 0; round < 15; round++) {  // rotate modes so clock/thermal drift hits all equally
        int mode = round % 3;  // 0 v1 wallpaper glass, 1 new glass without refraction, 2 new glass with refraction
        bool legacy = mode == 0;
        g_legacyGlass = legacy; g_benchDwm = !legacy; g_refraction = mode == 2; g_edgeRim = mode == 2;
        const int warm = 10, n = 200;
        LARGE_INTEGER t0{}, t1{};
        for (int k = 0; k < warm + n; k++) {
          if (k == warm) QueryPerformanceCounter(&t0);
          g_dcrt->BindDC(dc, &rc);
          g_dcrt->BeginDraw();
          g_dcrt->SetTransform(D2D1::Matrix3x2F::Identity());
          g_dcrt->Clear(D2D1::ColorF(0, 0, 0, 0));
          g_painting = s; s->glass.clear();
          s->Paint(g_dcrt);
          g_painting = nullptr;
          g_dcrt->EndDraw();  // includes the GPU flush and readback into the DIB, as in Surface::Render
        }
        QueryPerformanceCounter(&t1);
        (mode == 0 ? v1 : mode == 1 ? flat : nw).push_back((t1.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart / n);
      }
      for (auto* vec : {&v1, &flat, &nw}) {
        std::sort(vec->begin(), vec->end());
        fprintf(out, "%s,%dx%d,%s,%.3f\n", name, pw, ph, vec == &v1 ? "v1-wallpaper" : vec == &flat ? "new-flat" : "new-refract",
                (*vec)[vec->size() / 2]);
      }
      SelectObject(dc, old); DeleteObject(dib); DeleteDC(dc);
    }
    extern void BenchLens(FILE* out);
    g_legacyGlass = false; g_refraction = true;
    BenchLens(out);
    fclose(out);
    G.wallpaper.reset(); G.wallpaperBlur.reset();
    return 0;
  }

  if (g_snapshot) {
    Com<IWICBitmap> bmp; Com<ID2D1RenderTarget> rt;
    G.wic->CreateBitmap(G.screenW, G.screenH, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp);
    auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.f * G.scale, 96.f * G.scale);
    if (FAILED(G.d2d->CreateWicBitmapRenderTarget(bmp, props, &rt))) return 2;
    GfxBindTarget(rt);
    CreateShell();
    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(0, 0, 0, 1));
    SnapshotScene(rt, scene);
    HRESULT hr = rt->EndDraw();
    G.wallpaper.reset(); G.wallpaperBlur.reset();
    return SUCCEEDED(hr) && SavePng(bmp, snapPath.c_str()) ? 0 : 3;
  }

  auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
      D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.f * G.scale, 96.f * G.scale);
  if (FAILED(G.d2d->CreateDCRenderTarget(&props, &g_dcrt))) return 2;
  GfxBindTarget(g_dcrt);

  WNDCLASSEXW wc{sizeof(wc)};
  wc.lpfnWndProc = MainProc; wc.hInstance = inst; wc.lpszClassName = L"LarpOSMain";
  RegisterClassExW(&wc);
  HWND main = CreateWindowExW(0, L"LarpOSMain", L"LarpOS", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, inst, nullptr);
  if (!main) {  // without the message window nobody can restore the taskbar: fail before hiding anything
    MessageBoxW(nullptr, L"LarpOS could not create its message window.", L"LarpOS", MB_ICONERROR);
    return 1;
  }
  SetUnhandledExceptionFilter(CrashFilter);
  s_main = main;
  if (s_hideTaskbar) { SetTaskbarAutoHide(true); SetTaskbarVisible(false); s_taskbarHidden = true; }
  s_trayWnd = FindWindowW(L"Shell_TrayWnd", nullptr);
  SyncTaskbarSpace(true);
  RestoreAppFullScreens();  // windows a crashed or killed run left without their frame
  SetMinimizeAnimationOff(s_genie);  // with --keep-minimize this only repairs a killed run's change
  // Set before CreateShell so a crash part-way still unwinds it: DestroyShell only undoes the steps that ran.
  s_shellCreated = true;
  try {
    CreateShell();
  } catch (...) {
    // A throwing init (WinRT/DirectX) must not leave the taskbar hidden, nor the menu bar and Dock appbars that
    // Explorer keeps reserving screen space for, nor the surfaces' windows and GDI bitmaps.
    try { DestroyShell(); DestroySurfaces(); } catch (...) {}
    s_shellCreated = false;
    RestoreAppFullScreens();
    SetMinimizeAnimationOff(false);
    RestoreTaskbar();
    RemoveTaskbarSpace();
    MessageBoxW(nullptr, L"LarpOS failed to initialise its shell and has quit.", L"LarpOS", MB_ICONERROR);
    return 1;
  }
  if (s_genie) {
    try { GenieStart(); s_genieStarted = true; } catch (...) {}  // genie is optional; the shell works without it
  }
  FullscreenEvents(true);
  CaptureStart(main);
  SetTimer(main, TIMER_WATCH, s_trayWnd ? 2000 : 250, nullptr);  // no taskbar yet: catch Explorer's start quickly
  StartSecondaryHide();
  WallpaperWatchStart();
  // Alt+Space opens Spotlight (Win+Space is reserved by Windows for input switching).
  RegisterHotKey(main, HK_SPOTLIGHT, MOD_ALT | MOD_NOREPEAT, VK_SPACE);
  RegisterHotKey(main, HK_MISSION, MOD_CONTROL | MOD_NOREPEAT, VK_UP);  // macOS's Mission Control shortcut
  StartKeysStart();  // also for F11 out of full screen; with --keep-start-menu it leaves the Win key alone
  s_keysStarted = true;

  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }
  UnregisterHotKey(main, HK_SPOTLIGHT);
  UnregisterHotKey(main, HK_MISSION);
  StartKeysStop(1000);
  RestoreAppFullScreens();
  WallpaperWatchStop();
  FullscreenEvents(false);
  CaptureStop();
  GenieStop();
  SetMinimizeAnimationOff(false);
  DestroyShell();
  RestoreTaskbar();
  if (mutex) CloseHandle(mutex);
  return 0;
}
