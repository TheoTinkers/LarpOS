// Second-display LarpOS surfaces (menu bar + desktop on the HP, HP taskbar hidden) against the RUNNING LarpOS.
// qa-tester, 2026-12-17. Not part of run-tests.ps1. Needs Theo's HP above the laptop. Build with build.ps1's env:
//   cl /nologo /std:c++20 /utf-8 /EHsc /O2 /DUNICODE /D_UNICODE tests\secondary.cpp /link /SUBSYSTEM:CONSOLE
// Injects mouse clicks on the HP menu bar and its popups, so run only while nobody uses the laptop; it aborts on real
// input. Own test windows only; menu items are never clicked.
#include <windows.h>
#include <dwmapi.h>
#include <tlhelp32.h>
#include <string>
#include <vector>
#include <atomic>
#include <thread>
#include <cstdio>
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "gdi32.lib")

static int s_fail = 0, s_pass = 0;
static void Check(bool ok, const char* name, const std::wstring& d = L"") {
  ok ? s_pass++ : s_fail++;
  wprintf(L"%s  %S%s%s\n", ok ? L"PASS" : L"FAIL", name, d.empty() ? L"" : L"  -- ", d.c_str()); fflush(stdout);
}
static void Note(const std::wstring& s) { wprintf(L"      %s\n", s.c_str()); fflush(stdout); }
static std::wstring R(const RECT& r) {
  wchar_t b[96]; swprintf(b, 96, L"%ld,%ld %ldx%ld", r.left, r.top, r.right - r.left, r.bottom - r.top); return b;
}
static bool Near(const RECT& a, const RECT& b, int tol = 2) {
  return abs(a.left - b.left) <= tol && abs(a.top - b.top) <= tol && abs(a.right - b.right) <= tol && abs(a.bottom - b.bottom) <= tol;
}
static bool Inside(const RECT& in, const RECT& out) { return in.left >= out.left && in.top >= out.top && in.right <= out.right && in.bottom <= out.bottom; }

static std::atomic<bool> s_human{false};
static LRESULT CALLBACK KbHook(int c, WPARAM w, LPARAM l) {
  if (c == HC_ACTION && !(((KBDLLHOOKSTRUCT*)l)->flags & LLKHF_INJECTED)) s_human = true;
  return CallNextHookEx(nullptr, c, w, l);
}
static LRESULT CALLBACK MsHook(int c, WPARAM w, LPARAM l) {
  if (c == HC_ACTION && !(((MSLLHOOKSTRUCT*)l)->flags & LLMHF_INJECTED)) s_human = true;
  return CallNextHookEx(nullptr, c, w, l);
}
static void HookThread() {
  SetWindowsHookExW(WH_KEYBOARD_LL, KbHook, GetModuleHandleW(nullptr), 0);
  SetWindowsHookExW(WH_MOUSE_LL, MsHook, GetModuleHandleW(nullptr), 0);
  MSG m; while (GetMessageW(&m, nullptr, 0, 0)) DispatchMessageW(&m);
}
static bool Abort() { if (s_human) { wprintf(L"ABORT: real keyboard/mouse input seen\n"); fflush(stdout); return true; } return false; }

static void Pump(int ms) {
  DWORD t0 = GetTickCount();
  do { MSG m; while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); } Sleep(5); }
  while ((int)(GetTickCount() - t0) < ms);
}
template <class F> static DWORD WaitFor(F f, int ms) { DWORD t0 = GetTickCount(); while (!f() && (int)(GetTickCount() - t0) < ms) Pump(15); return GetTickCount() - t0; }
static RECT Frame(HWND h) { RECT r{}; if (FAILED(DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof r))) GetWindowRect(h, &r); return r; }
static RECT WR(HWND h) { RECT r{}; GetWindowRect(h, &r); return r; }

// ---- LarpOS surfaces ----
static DWORD s_pid = 0;
static HWND s_bar, s_dock, s_hpBar, s_hpDesk;
static RECT s_hpMon, s_lapMon;
static std::vector<HWND> Surfaces(bool visibleOnly) {
  std::vector<HWND> v;
  struct C { std::vector<HWND>* v; bool vis; } c{&v, visibleOnly};
  EnumWindows([](HWND h, LPARAM lp) -> BOOL {
    auto* c = (C*)lp; wchar_t cls[64]; GetClassNameW(h, cls, 64); DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
    if (pid == s_pid && !wcscmp(cls, L"LarpOSSurface") && (!c->vis || IsWindowVisible(h))) c->v->push_back(h);
    return TRUE;
  }, (LPARAM)&c);
  return v;
}
static void FindSurfaces() {
  HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0); PROCESSENTRY32W e{sizeof e};
  for (BOOL ok = Process32FirstW(s, &e); ok; ok = Process32NextW(s, &e)) if (!_wcsicmp(e.szExeFile, L"LarpOS.exe")) s_pid = e.th32ProcessID;
  CloseHandle(s);
  s_bar = s_dock = s_hpBar = s_hpDesk = nullptr;
  for (HWND h : Surfaces(false)) {  // include hidden ones: the HP bar hides for full screen
    RECT r = WR(h); int w = r.right - r.left, hh = r.bottom - r.top;
    if (r.top == 0 && w == 1920 && hh < 40 && r.left == 0) s_bar = h;
    else if (r.bottom == 1080 && w == 1920 && hh < 200) s_dock = h;
    else if (r.top == s_hpMon.top && r.left == s_hpMon.left && w == s_hpMon.right - s_hpMon.left && hh < 40) s_hpBar = h;
    else if (EqualRect(&r, &s_hpMon)) s_hpDesk = h;
  }
}
static bool Known(HWND h) {
  if (h == s_bar || h == s_dock || h == s_hpBar || h == s_hpDesk) return true;
  RECT r = WR(h); return EqualRect(&r, &s_lapMon);  // the main display's desktop
}
// Visible LarpOS popups (menus, Control Center, status menus) that aren't bars/desktops/Dock.
static std::vector<HWND> Popups() { std::vector<HWND> v; for (HWND h : Surfaces(true)) if (!Known(h)) v.push_back(h); return v; }
static HWND OnePopup() { auto v = Popups(); return v.size() == 1 ? v[0] : nullptr; }
static std::wstring PopList() { std::wstring s; for (HWND h : Popups()) s += L"[" + R(WR(h)) + L"] "; return s.empty() ? L"none" : s; }

// ---- input ----
static void MoveTo(int x, int y) {
  int vl = GetSystemMetrics(SM_XVIRTUALSCREEN), vt = GetSystemMetrics(SM_YVIRTUALSCREEN);
  int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
  INPUT i{INPUT_MOUSE};
  i.mi.dx = LONG((x - vl) * 65535.0 / (vw - 1) + .5); i.mi.dy = LONG((y - vt) * 65535.0 / (vh - 1) + .5);
  i.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
  SendInput(1, &i, sizeof i);
}
static void Click(int x, int y) {
  MoveTo(x, y); Pump(120);
  INPUT c{INPUT_MOUSE}; c.mi.dwFlags = MOUSEEVENTF_LEFTDOWN; SendInput(1, &c, sizeof c); Pump(60);
  c.mi.dwFlags = MOUSEEVENTF_LEFTUP; SendInput(1, &c, sizeof c); Pump(80);
}
static bool Front(HWND h) {
  for (int i = 0; i < 3 && GetForegroundWindow() != h; i++) {
    if (!SetForegroundWindow(h)) {
      DWORD ft = GetWindowThreadProcessId(GetForegroundWindow(), nullptr), me = GetCurrentThreadId();
      if (ft && ft != me && AttachThreadInput(me, ft, TRUE)) { BringWindowToTop(h); SetForegroundWindow(h); AttachThreadInput(me, ft, FALSE); }
    }
    Pump(300);
  }
  return GetForegroundWindow() == h;
}
static HWND Make(const wchar_t* title, int x, int y, int w, int h) {
  HWND hw = CreateWindowExW(0, L"QASecWin", title, WS_OVERLAPPEDWINDOW | WS_VISIBLE, x, y, w, h, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
  Pump(400); return hw;
}
static RECT Work(POINT p) { MONITORINFO mi{sizeof mi}; GetMonitorInfoW(MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST), &mi); return mi.rcWork; }
static LRESULT BarItemX(HWND bar, int id) {
  static const UINT kQ = RegisterWindowMessageW(L"LarpOS.TestQuery");
  DWORD_PTR r = (DWORD_PTR)-1; SendMessageTimeoutW(bar, kQ, id, 0, SMTO_ABORTIFHUNG, 1000, &r); return (LRESULT)r;
}
static bool AnyHpTaskbarVisible() {
  HWND tb = nullptr;
  while ((tb = FindWindowExW(nullptr, tb, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) if (IsWindowVisible(tb)) return true;
  return false;
}

int wmain(int argc, wchar_t** argv) {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  std::wstring phase = argc > 1 ? argv[1] : L"all";
  WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"QASecWin";
  wc.hbrBackground = (HBRUSH)GetStockObject(WHITE_BRUSH); wc.hCursor = LoadCursor(nullptr, IDC_ARROW); RegisterClassW(&wc);
  std::thread(HookThread).detach();
  Sleep(200);
  { LASTINPUTINFO li{sizeof li}; GetLastInputInfo(&li); DWORD idle = GetTickCount() - li.dwTime;
    Note(L"user idle " + std::to_wstring(idle / 1000) + L" s");
    if (idle < 45000) { wprintf(L"SKIP: user active in the last 45 s\n"); return 4; } }

  MONITORINFO hp{sizeof hp}, lap{sizeof lap};
  GetMonitorInfoW(MonitorFromPoint({300, -600}, MONITOR_DEFAULTTONULL), &hp);
  GetMonitorInfoW(MonitorFromPoint({100, 100}, MONITOR_DEFAULTTONULL), &lap);
  if (hp.rcMonitor.right == 0) { wprintf(L"no monitor above the laptop\n"); return 2; }
  s_hpMon = hp.rcMonitor; s_lapMon = lap.rcMonitor;
  FindSurfaces();
  Note(L"LarpOS pid " + std::to_wstring(s_pid) + L"; HP " + R(s_hpMon) + L"; laptop " + R(s_lapMon));
  // The Dock follows the pointer to the HP (dock-follow); every check here expects it on the laptop.
  if (!s_dock) { wprintf(L"SKIP: the Dock is not on the laptop (rest the pointer on the laptop's bottom edge to bring it back)\n"); return 5; }
  POINT saved; GetCursorPos(&saved);
  int barY = s_hpMon.top + 13;

  // ===== 1. surfaces and work areas =====
  if (phase == L"all" || phase == L"layout") {
    Check(s_hpBar && IsWindowVisible(s_hpBar) && Near(WR(s_hpBar), RECT{s_hpMon.left, s_hpMon.top, s_hpMon.right, s_hpMon.top + 26}, 0),
          "1.hp_menu_bar", s_hpBar ? R(WR(s_hpBar)) + (IsWindowVisible(s_hpBar) ? L" visible" : L" hidden") : L"missing");
    Check(s_hpDesk && IsWindowVisible(s_hpDesk), "1.hp_desktop", s_hpDesk ? R(WR(s_hpDesk)) : L"missing");
    if (s_hpBar) { LONG_PTR ex = GetWindowLongPtrW(s_hpBar, GWL_EXSTYLE); Check(ex & WS_EX_TOPMOST, "1.hp_bar_topmost"); }
    if (s_hpDesk) {  // bottom of the z-order: nothing visible below it but other bottom windows (Progman/WorkerW)
      int below = 0; std::wstring names;
      for (HWND n = GetWindow(s_hpDesk, GW_HWNDNEXT); n; n = GetWindow(n, GW_HWNDNEXT)) if (IsWindowVisible(n)) {
        wchar_t cls[64]; GetClassNameW(n, cls, 64); RECT r = WR(n); RECT x; if (!IntersectRect(&x, &r, &s_hpMon)) continue;
        below++; if (names.size() < 200) names += std::wstring(cls) + L" ";
      }
      Check(below <= 2, "1.hp_desktop_at_bottom", std::to_wstring(below) + L" visible window(s) on the HP below it: " + names);
    }
    Check(!AnyHpTaskbarVisible(), "1.hp_taskbar_hidden");
    RECT hw = Work({300, -600}), lw = Work({100, 100});
    Check(Near(hw, RECT{9, -1174, 1929, 0}, 0), "1.hp_work_area", R(hw));
    Check(Near(lw, RECT{0, 26, 1920, 1004}, 0), "1.laptop_work_area", R(lw));
    Check(s_bar && IsWindowVisible(s_bar) && s_dock && IsWindowVisible(s_dock), "1.laptop_bar_and_dock_visible");
    // the Dock stays on the laptop only
    int docks = 0; for (HWND h : Surfaces(true)) { RECT r = WR(h); if (r.top < 0 && r.bottom - r.top > 60 && r.bottom - r.top < 200) docks++; }
    Check(docks == 0, "1.no_dock_on_hp");
  }
  if (Abort()) return 3;

  // ===== 2/3. HP menu bar: menus, Control Center, status menus =====
  if ((phase == L"all" || phase == L"menus") && s_hpBar) {
    HWND a = Make(L"QA Sec HP", s_hpMon.left + 400, s_hpMon.top + 400, 800, 500);
    Front(a); Pump(1200);  // let the bars re-render so hit rects exist
    RECT af = Frame(a);
    POINT outside{(af.left + af.right) / 2, (af.top + af.bottom) / 2 + 60};  // client area of my own window
    Note(L"popups before: " + PopList());
    LRESULT fileX = BarItemX(s_hpBar, 2), editX = BarItemX(s_hpBar, 3), ccX = BarItemX(s_hpBar, 21), wifiX = BarItemX(s_hpBar, 23), battX = BarItemX(s_hpBar, 24);
    Note(L"HP bar item x (DIPs): File " + std::to_wstring(fileX) + L", Edit " + std::to_wstring(editX) + L", CC " + std::to_wstring(ccX) +
         L", Wi-Fi " + std::to_wstring(wifiX) + L", Battery " + std::to_wstring(battX));
    Check(fileX > 0 && editX > fileX && ccX > 1000, "2.hp_bar_test_hook_answers");
    // File
    Click(s_hpMon.left + (int)fileX, barY);
    HWND m1 = nullptr; DWORD t = WaitFor([&] { return (m1 = OnePopup()) != nullptr; }, 1500);
    RECT r1 = m1 ? WR(m1) : RECT{};
    Check(m1 && abs(r1.top - (s_hpMon.top + 28 - 18)) <= 2, "2.file_menu_under_hp_bar", m1 ? R(r1) + L" after " + std::to_wstring(t) + L" ms" : L"no popup; " + PopList());
    Check(m1 && Inside(r1, s_hpMon), "2.file_menu_on_hp", m1 ? R(r1) : L"");
    Check(m1 && abs(r1.left + 18 - (s_hpMon.left + (int)fileX)) < 40, "2.file_menu_x_under_title", m1 ? L"menu content left " + std::to_wstring(r1.left + 18) + L", title centre " + std::to_wstring(s_hpMon.left + fileX) : L"");
    if (Abort()) return 3;
    // Edit: sliding onto it switches (macOS); clicking the now-open title closes it, as on the laptop bar
    MoveTo(s_hpMon.left + (int)editX, barY); Pump(300);
    HWND m2 = OnePopup(); RECT r2 = m2 ? WR(m2) : RECT{};
    Check(m2 && r2.left > r1.left && abs(r2.top - r1.top) <= 2 && Inside(r2, s_hpMon), "2.hover_edit_switches_menu", m2 ? R(r2) : L"popups: " + PopList());
    // clicking the open title (Edit, after the slide) closes it
    Click(s_hpMon.left + (int)editX, barY); Pump(300);
    Check(Popups().empty(), "2.click_open_title_closes", L"popups " + PopList());
    // same sequence on the laptop bar for comparison
    LRESULT lf = BarItemX(s_bar, 2), le = BarItemX(s_bar, 3);
    Click((int)lf, 13); Pump(300); bool lo = OnePopup() != nullptr;
    MoveTo((int)le, 13); Pump(300); HWND lm = OnePopup(); RECT lr = lm ? WR(lm) : RECT{};
    Click((int)le, 13); Pump(300); bool lc = Popups().empty();
    Note(L"laptop bar: File opened " + std::to_wstring(lo) + L", slide to Edit " + (lm ? R(lr) : L"none") + L", click Edit closes " + std::to_wstring(lc));
    if (!lc) Click(outside.x, outside.y);
    Front(a); Pump(300);
    Click(s_hpMon.left + (int)fileX, barY); Pump(300);
    // outside closes
    Click(outside.x, outside.y);
    t = WaitFor([&] { return Popups().empty(); }, 1500);
    Check(Popups().empty(), "2.click_outside_closes_menu", std::to_wstring(t) + L" ms; popups " + PopList());
    if (Abort()) return 3;
    // Control Center
    Front(a); Pump(300);
    Click(s_hpMon.left + (int)ccX, barY);
    HWND cc = nullptr; t = WaitFor([&] { return (cc = OnePopup()) != nullptr; }, 1500);
    RECT rc = cc ? WR(cc) : RECT{};
    Check(cc && Inside(RECT{rc.left + 24, rc.top + 24, rc.right - 24, rc.bottom - 24}, s_hpMon), "3.control_center_on_hp", cc ? R(rc) + L" after " + std::to_wstring(t) + L" ms" : L"none; " + PopList());
    Check(cc && abs((rc.right - 24) - (s_hpMon.right - 8)) <= 2 && abs((rc.top + 24) - (s_hpMon.top + 32)) <= 2, "3.control_center_at_hp_bar_right_edge",
          cc ? L"visible right " + std::to_wstring(rc.right - 24) + L" top " + std::to_wstring(rc.top + 24) : L"");
    Click(outside.x, outside.y);
    t = WaitFor([&] { return Popups().empty(); }, 1500);
    Check(Popups().empty(), "3.click_outside_closes_control_center", std::to_wstring(t) + L" ms; popups " + PopList());
    if (Abort()) return 3;
    for (int k = 0; k < 2; k++) {
      LRESULT ix = k ? battX : wifiX; if (ix <= 0) { Check(false, k ? "3.battery_menu" : "3.wifi_menu", L"no item"); continue; }
      std::string nm = k ? "3.battery_menu" : "3.wifi_menu";
      Front(a); Pump(300);
      Click(s_hpMon.left + (int)ix, barY);
      HWND sm = nullptr; t = WaitFor([&] { return (sm = OnePopup()) != nullptr; }, 1500);
      RECT rs = sm ? WR(sm) : RECT{};
      Check(sm && Inside(RECT{rs.left + 18, rs.top + 18, rs.right - 18, rs.bottom - 18}, s_hpMon) && rs.top + 18 >= s_hpMon.top + 26 && rs.top + 18 <= s_hpMon.top + 40, (nm + "_under_hp_bar_on_hp").c_str(),
            sm ? R(rs) + L" after " + std::to_wstring(t) + L" ms" : L"none; " + PopList());
      Click(outside.x, outside.y);
      t = WaitFor([&] { return Popups().empty(); }, 1500);
      Check(Popups().empty(), (nm + "_closes_on_outside_click").c_str(), std::to_wstring(t) + L" ms; popups " + PopList());
      if (Abort()) return 3;
    }
    SetCursorPos(saved.x, saved.y);
    DestroyWindow(a); Pump(300);
  }

  // ===== 4/5/6. maximize + full screen =====
  if ((phase == L"all" || phase == L"full") && s_hpBar) {
    HWND a = Make(L"QA Sec HP Max", s_hpMon.left + 300, s_hpMon.top + 300, 800, 600);
    Front(a); Pump(400);
    RECT n0 = Frame(a);
    // Since win-compat's dock-follow change (2026-12-17 ~5:40 PM) the maximize button is LarpOS full screen on the HP
    // too: the window is un-maximized and sized to the whole HP, the HP bar hides; pressing maximize again leaves.
    ShowWindow(a, SW_MAXIMIZE);
    DWORD t4 = WaitFor([&] { return Near(Frame(a), s_hpMon) && !IsWindowVisible(s_hpBar); }, 2500);
    RECT m = Frame(a);
    Check(Near(m, s_hpMon) && !IsZoomed(a), "4.hp_maximize_is_fullscreen", R(m) + L" zoomed=" + std::to_wstring(IsZoomed(a)) + L" after " + std::to_wstring(t4) + L" ms");
    Check(!IsWindowVisible(s_hpBar), "4.hp_maximize_hides_hp_bar");
    Check(IsWindowVisible(s_bar) && IsWindowVisible(s_dock), "4.hp_maximize_keeps_laptop_bar_and_dock");
    Check(!AnyHpTaskbarVisible(), "4.hp_maximize_no_hp_taskbar");
    ShowWindow(a, SW_MAXIMIZE);
    t4 = WaitFor([&] { return Near(Frame(a), n0) && IsWindowVisible(s_hpBar); }, 2500);
    Check(Near(Frame(a), n0) && !IsZoomed(a), "4.hp_second_maximize_restores", R(Frame(a)) + L" vs " + R(n0) + L" after " + std::to_wstring(t4) + L" ms");
    Check(IsWindowVisible(s_hpBar), "4.hp_second_maximize_brings_hp_bar_back");
    // Leaving arms a 200 ms settle check (shell.cpp SetAppFullScreen) that puts a window covering the monitor back at
    // its old size; step 5 makes this window cover the HP on purpose, so let that check pass first.
    Pump(400);
    if (Abort()) return 3;

    // borderless full screen on the HP
    LONG_PTR st = GetWindowLongPtrW(a, GWL_STYLE);
    auto goFull = [&] {
      SetWindowLongPtrW(a, GWL_STYLE, st & ~(WS_CAPTION | WS_THICKFRAME));
      SetWindowPos(a, nullptr, s_hpMon.left, s_hpMon.top, s_hpMon.right - s_hpMon.left, s_hpMon.bottom - s_hpMon.top, SWP_NOZORDER | SWP_FRAMECHANGED);
    };
    auto leaveFull = [&] { SetWindowLongPtrW(a, GWL_STYLE, st); SetWindowPos(a, nullptr, n0.left, n0.top, 800, 600, SWP_NOZORDER | SWP_FRAMECHANGED); };
    Front(a); goFull();
    DWORD t = WaitFor([&] { return !IsWindowVisible(s_hpBar); }, 2500);
    Check(!IsWindowVisible(s_hpBar), "5.hp_fullscreen_hides_hp_bar", std::to_wstring(t) + L" ms");
    Check(IsWindowVisible(s_bar) && IsWindowVisible(s_dock), "5.hp_fullscreen_keeps_laptop_bars");
    Check(!AnyHpTaskbarVisible(), "5.hp_fullscreen_no_hp_taskbar");
    HWND b = Make(L"QA Sec Laptop", 300, 200, 700, 500);
    Front(b); Pump(1200);
    Check(!IsWindowVisible(s_hpBar), "5.focus_laptop_keeps_hp_bar_hidden", IsWindowVisible(s_hpBar) ? L"HP bar came back" : L"");
    Front(a); Pump(600);
    ShowWindow(a, SW_MINIMIZE);
    t = WaitFor([&] { return IsWindowVisible(s_hpBar) != 0; }, 3000);
    Check(IsWindowVisible(s_hpBar), "5.minimize_fullscreen_brings_hp_bar_back", std::to_wstring(t) + L" ms");
    ShowWindow(a, SW_RESTORE); Front(a);
    t = WaitFor([&] { return !IsWindowVisible(s_hpBar); }, 2500);
    Check(!IsWindowVisible(s_hpBar), "5.restore_fullscreen_hides_hp_bar_again", std::to_wstring(t) + L" ms");
    leaveFull();
    t = WaitFor([&] { return IsWindowVisible(s_hpBar) != 0; }, 3000);
    Check(IsWindowVisible(s_hpBar), "5.leave_fullscreen_brings_hp_bar_back", std::to_wstring(t) + L" ms");
    Front(a); goFull();
    WaitFor([&] { return !IsWindowVisible(s_hpBar); }, 2500);
    DestroyWindow(a); a = nullptr;
    t = WaitFor([&] { return IsWindowVisible(s_hpBar) != 0; }, 3000);
    Check(IsWindowVisible(s_hpBar), "5.close_fullscreen_brings_hp_bar_back", std::to_wstring(t) + L" ms");
    Check(Near(WR(s_hpBar), RECT{s_hpMon.left, s_hpMon.top, s_hpMon.right, s_hpMon.top + 26}, 0) && (GetWindowLongPtrW(s_hpBar, GWL_EXSTYLE) & WS_EX_TOPMOST),
          "5.hp_bar_back_in_place_topmost", R(WR(s_hpBar)));
    if (Abort()) return 3;

    // 6. laptop full screen (maximize button = LarpOS full screen on the main display)
    Front(b); Pump(500);
    RECT b0 = Frame(b);
    ShowWindow(b, SW_MAXIMIZE);
    t = WaitFor([&] { return !IsWindowVisible(s_bar) && !IsWindowVisible(s_dock); }, 2500);
    Check(Near(Frame(b), s_lapMon) && !IsWindowVisible(s_bar) && !IsWindowVisible(s_dock), "6.laptop_fullscreen_hides_laptop_bar_and_dock", R(Frame(b)) + L" " + std::to_wstring(t) + L" ms");
    Check(IsWindowVisible(s_hpBar), "6.laptop_fullscreen_keeps_hp_bar");
    HWND c = Make(L"QA Sec HP 2", s_hpMon.left + 500, s_hpMon.top + 300, 600, 400);
    Front(c); Pump(1200);
    Check(!IsWindowVisible(s_bar) && !IsWindowVisible(s_dock), "6.focus_hp_keeps_laptop_bars_hidden");
    Check(IsWindowVisible(s_hpBar), "6.focus_hp_hp_bar_visible");
    DestroyWindow(c); Pump(300);
    Front(b); Pump(400);
    ShowWindow(b, SW_MAXIMIZE);
    t = WaitFor([&] { return IsWindowVisible(s_bar) && IsWindowVisible(s_dock); }, 2500);
    Check(Near(Frame(b), b0) && IsWindowVisible(s_bar) && IsWindowVisible(s_dock), "6.leave_laptop_fullscreen_restores", R(Frame(b)) + L" " + std::to_wstring(t) + L" ms");
    DestroyWindow(b); Pump(500);
    Check(IsWindowVisible(s_hpBar) && IsWindowVisible(s_bar) && IsWindowVisible(s_dock) && !AnyHpTaskbarVisible(), "6.all_bars_back_after_cleanup");
  }
  SetCursorPos(saved.x, saved.y);
  wprintf(L"\n%d passed, %d failed\n", s_pass, s_fail);
  return s_fail ? 1 : 0;
}
