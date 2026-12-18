// Second-monitor + snapped-window checks against the RUNNING LarpOS (qa-tester, 2026-12-17). Not part of run-tests.ps1.
// Needs a monitor ABOVE the laptop (Theo's HP). Build with the toolchain env from build.ps1:
//   cl /nologo /std:c++20 /EHsc /O2 /DUNICODE /D_UNICODE tests\multimon_snap.cpp /link /SUBSYSTEM:CONSOLE
// Run: multimon_snap.exe hp | snap | preview   (snap and preview inject keys/mouse: run only while nobody uses the laptop;
// it aborts on real input). Expects the Dock on the laptop (dock-follow can move it to the HP).
// QA probe: second monitor + snapped windows against the running LarpOS. Own test windows only.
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
  wchar_t b[96]; swprintf(b, 96, L"(%ld,%ld)-(%ld,%ld) %ldx%ld", r.left, r.top, r.right, r.bottom, r.right - r.left, r.bottom - r.top); return b;
}
static bool Near(const RECT& a, const RECT& b, int tol = 2) {
  return abs(a.left - b.left) <= tol && abs(a.top - b.top) <= tol && abs(a.right - b.right) <= tol && abs(a.bottom - b.bottom) <= tol;
}

// ---- human input guard ----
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

static void Pump(int ms) {
  DWORD t0 = GetTickCount();
  do { MSG m; while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); } Sleep(5); }
  while ((int)(GetTickCount() - t0) < ms);
}
static RECT Frame(HWND h) { RECT r{}; if (FAILED(DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof r))) GetWindowRect(h, &r); return r; }

// ---- LarpOS surfaces ----
static DWORD s_larpPid = 0;
static HWND s_bar = nullptr, s_dock = nullptr, s_hpBar = nullptr;
static void FindBars() {
  HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0); PROCESSENTRY32W e{sizeof e};
  for (BOOL ok = Process32FirstW(s, &e); ok; ok = Process32NextW(s, &e)) if (!_wcsicmp(e.szExeFile, L"LarpOS.exe")) s_larpPid = e.th32ProcessID;
  CloseHandle(s);
  EnumWindows([](HWND h, LPARAM) -> BOOL {
    wchar_t cls[64]; GetClassNameW(h, cls, 64); DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
    if (pid != s_larpPid || wcscmp(cls, L"LarpOSSurface")) return TRUE;
    RECT r; GetWindowRect(h, &r);
    if (r.top < 0 && r.bottom - r.top == 26 && r.right - r.left >= 1900) s_hpBar = h;  // HP menu bar (hidden in full screen)
    if (!IsWindowVisible(h)) return TRUE;
    if (r.top == 0 && r.right - r.left == 1920 && r.bottom - r.top < 40) s_bar = h;
    if (r.bottom == 1080 && r.right - r.left == 1920 && r.bottom - r.top < 200) s_dock = h;
    return TRUE;
  }, 0);
}
static bool BarsVisible() { return IsWindowVisible(s_bar) && IsWindowVisible(s_dock); }
static bool BarsHidden() { return !IsWindowVisible(s_bar) && !IsWindowVisible(s_dock); }
static bool HpBarVisible() { return s_hpBar && IsWindowVisible(s_hpBar); }
static HWND HpTaskbar() {
  HWND tb = nullptr;
  while ((tb = FindWindowExW(nullptr, tb, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) { RECT r; GetWindowRect(tb, &r); if (r.top < 0) return tb; }
  return nullptr;
}

// ---- genie: watch for LarpOS's own genie host window (LarpOSGenieHost) while a probe window minimizes ----
// genie.cpp's FrameOf now reads an in-process cache (LastFrame), so a copy here can't predict its frame any more.
static bool s_genieHost = false; static RECT s_genieHostRect{};
static HWND GenieHost() {
  HWND f = nullptr;
  while ((f = FindWindowExW(nullptr, f, L"LarpOSGenieHost", nullptr)) != nullptr) {
    DWORD pid = 0; GetWindowThreadProcessId(f, &pid); RECT r{}; GetWindowRect(f, &r);
    if (pid == s_larpPid && IsWindowVisible(f) && r.right - r.left > 1) return f;
  }
  return nullptr;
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
static void Keys(std::vector<std::pair<WORD, bool>> ks) {
  std::vector<INPUT> in;
  for (auto& k : ks) {
    INPUT i{INPUT_KEYBOARD}; i.ki.wVk = k.first; i.ki.dwFlags = k.second ? 0 : KEYEVENTF_KEYUP;
    if (k.first == VK_LEFT || k.first == VK_RIGHT || k.first == VK_UP || k.first == VK_DOWN || k.first == VK_LWIN) i.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
    in.push_back(i);
  }
  SendInput((UINT)in.size(), in.data(), sizeof(INPUT));
}
static void WinArrow(WORD vk) { Keys({{VK_LWIN, true}, {vk, true}, {vk, false}, {VK_LWIN, false}}); }
static bool Abort() { if (s_human) { wprintf(L"ABORT: real keyboard/mouse input seen, stopping so I don't fight the user\n"); return true; } return false; }

static HWND Make(const wchar_t* title, int x, int y, int w, int h) {
  HWND hw = CreateWindowExW(0, L"QAProbeWin", title, WS_OVERLAPPEDWINDOW | WS_VISIBLE, x, y, w, h, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
  Pump(400); return hw;
}
static void Minimize(HWND h) {
  s_genieHost = false; s_genieHostRect = {};
  ShowWindow(h, SW_MINIMIZE);
  DWORD t0 = GetTickCount();
  while (GetTickCount() - t0 < 900) {
    if (HWND g = GenieHost()) { if (!s_genieHost) GetWindowRect(g, &s_genieHostRect); s_genieHost = true; }
    Pump(10);
  }
}

static MONITORINFO Mon(POINT p) { MONITORINFO mi{sizeof mi}; GetMonitorInfoW(MonitorFromPoint(p, MONITOR_DEFAULTTONULL), &mi); return mi; }

int wmain(int argc, wchar_t** argv) {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  std::wstring phase = argc > 1 ? argv[1] : L"all";
  WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"QAProbeWin";
  wc.hbrBackground = (HBRUSH)GetStockObject(WHITE_BRUSH); wc.hCursor = LoadCursor(nullptr, IDC_ARROW); RegisterClassW(&wc);
  std::thread(HookThread).detach();
  Sleep(200);

  FindBars();
  MONITORINFO P = Mon({100, 100}), H = Mon({300, -600});
  Note(L"LarpOS pid " + std::to_wstring(s_larpPid) + L", bar " + (s_bar ? L"found" : L"MISSING") + L", dock " + (s_dock ? L"found" : L"MISSING"));
  Note(L"primary " + R(P.rcMonitor) + L" work " + R(P.rcWork));
  if (!H.cbSize || H.rcMonitor.right == 0) { wprintf(L"no monitor above the laptop\n"); return 2; }
  Note(L"HP      " + R(H.rcMonitor) + L" work " + R(H.rcWork));
  if (!s_bar || !s_dock) return 2;

  // ===================== Second monitor =====================
  if (phase == L"all" || phase == L"hp") {
    // Since win-compat's second-display change (5:00 PM) the HP has a LarpOS menu bar and no Windows taskbar strip.
    HWND tb = HpTaskbar();
    Check(H.rcWork.top == H.rcMonitor.top + 26 && H.rcWork.bottom == H.rcMonitor.bottom && !(tb && IsWindowVisible(tb)), "hp.menu_bar_strip_no_taskbar_strip",
          L"HP work " + R(H.rcWork) + L", HP taskbar " + (tb && IsWindowVisible(tb) ? L"visible" : L"hidden"));

    HWND a = Make(L"QA Probe HP", H.rcMonitor.left + 300, H.rcMonitor.top + 300, 800, 600);
    bool fg = Front(a); Pump(400);
    Check(fg, "hp.probe_window_foreground");
    RECT n0 = Frame(a);
    // maximize on the HP = LarpOS full screen (since dock-follow, ~5:40 PM): whole HP, HP bar hides, laptop bars stay
    ShowWindow(a, SW_MAXIMIZE);
    DWORD t0 = GetTickCount(); while (!(Near(Frame(a), H.rcMonitor) && !HpBarVisible()) && GetTickCount() - t0 < 2500) Pump(20);
    RECT m = Frame(a);
    Check(Near(m, H.rcMonitor) && !IsZoomed(a), "hp.maximize_is_fullscreen", R(m) + L" zoomed=" + std::to_wstring(IsZoomed(a)) + L" after " + std::to_wstring(GetTickCount() - t0) + L" ms");
    Check(!HpBarVisible(), "hp.maximize_hides_hp_bar");
    Check(BarsVisible(), "hp.maximize_leaves_laptop_bars", BarsVisible() ? L"menu bar + Dock visible" : L"bars hidden");
    // minimize the full-screen window: genie plays, HP bar comes back; restore: full screen again
    Minimize(a);
    t0 = GetTickCount(); while (!HpBarVisible() && GetTickCount() - t0 < 3000) Pump(20);
    Check(s_genieHost, "hp.genie_plays_from_fullscreen", s_genieHost ? L"host " + R(s_genieHostRect) : L"no LarpOSGenieHost seen");
    Check(HpBarVisible(), "hp.minimize_fullscreen_brings_hp_bar_back", std::to_wstring(GetTickCount() - t0) + L" ms");
    ShowWindow(a, SW_RESTORE); Front(a);
    t0 = GetTickCount(); while (!(Near(Frame(a), H.rcMonitor) && !HpBarVisible()) && GetTickCount() - t0 < 2500) Pump(20);
    Check(Near(Frame(a), H.rcMonitor) && !HpBarVisible(), "hp.restore_from_minimized_is_fullscreen_again", R(Frame(a)));
    // maximize again leaves full screen
    ShowWindow(a, SW_MAXIMIZE);
    t0 = GetTickCount(); while (!(Near(Frame(a), n0) && HpBarVisible()) && GetTickCount() - t0 < 2500) Pump(20);
    Check(Near(Frame(a), n0) && !IsZoomed(a) && HpBarVisible(), "hp.second_maximize_back_to_old_rect", R(Frame(a)) + L" vs " + R(n0));
    // genie for a normal window on the HP (frame accuracy lives in genie.cpp's LastFrame cache, which a probe can't copy)
    RECT before = Frame(a);
    Minimize(a);
    Check(s_genieHost, "hp.genie_plays_normal", s_genieHost ? L"host " + R(s_genieHostRect) : L"no LarpOSGenieHost seen");
    ShowWindow(a, SW_RESTORE); Pump(900);
    Check(Near(Frame(a), before), "hp.restore_normal_same_spot", R(Frame(a)));
    if (Abort()) return 3;

    // borderless full screen on the HP (an app's own, like a game or F11): HP bar hides, laptop bars stay
    Front(a); Pump(300);
    LONG_PTR st = GetWindowLongPtrW(a, GWL_STYLE);
    SetWindowLongPtrW(a, GWL_STYLE, st & ~(WS_CAPTION | WS_THICKFRAME));
    SetWindowPos(a, nullptr, H.rcMonitor.left, H.rcMonitor.top, H.rcMonitor.right - H.rcMonitor.left, H.rcMonitor.bottom - H.rcMonitor.top, SWP_NOZORDER | SWP_FRAMECHANGED);
    t0 = GetTickCount(); while (HpBarVisible() && GetTickCount() - t0 < 2000) Pump(20);
    Check(!HpBarVisible(), "hp.fullscreen_hides_hp_bar", std::to_wstring(GetTickCount() - t0) + L" ms");
    Check(BarsVisible(), "hp.fullscreen_leaves_laptop_bars");
    SetWindowLongPtrW(a, GWL_STYLE, st);
    SetWindowPos(a, nullptr, before.left, before.top, 800, 600, SWP_NOZORDER | SWP_FRAMECHANGED);
    t0 = GetTickCount(); while (!HpBarVisible() && GetTickCount() - t0 < 2000) Pump(20);
    Check(HpBarVisible(), "hp.leave_fullscreen_shows_hp_bar", std::to_wstring(GetTickCount() - t0) + L" ms");
    Check(!(tb && IsWindowVisible(tb)), "hp.taskbar_stays_hidden");
    if (Abort()) return 3;

    // laptop window in LarpOS full screen (maximize button), then the user clicks a window on the HP
    HWND b = Make(L"QA Probe Laptop", 300, 200, 900, 600);
    Front(b); Pump(500);
    RECT b0 = Frame(b);
    ShowWindow(b, SW_MAXIMIZE); Pump(900);
    Check(Near(Frame(b), P.rcMonitor) && BarsHidden(), "laptop.maximize_is_fullscreen", R(Frame(b)) + (BarsHidden() ? L" bars hidden" : L" bars VISIBLE"));
    Front(a); Pump(900);
    Note(L"after focusing the HP window: laptop window " + R(Frame(b)) + L", bars " + (BarsVisible() ? L"VISIBLE" : BarsHidden() ? L"hidden" : L"mixed"));
    Check(BarsHidden(), "mm.fullscreen_on_laptop_survives_focus_on_hp", BarsHidden() ? L"bars stay hidden" : L"menu bar/Dock came back over the full-screen window");
    Front(b); Pump(900);
    Check(BarsHidden(), "mm.refocus_fullscreen_hides_bars_again");
    ShowWindow(b, SW_MAXIMIZE); Pump(900);
    Check(Near(Frame(b), b0) && BarsVisible(), "laptop.second_maximize_restores", R(Frame(b)) + L" vs " + R(b0));
    // a window maximized on the laptop, then moved to the HP with the same placement API apps use
    DestroyWindow(b); Pump(300);
    DestroyWindow(a); Pump(600);
    Check(BarsVisible(), "mm.bars_back_after_cleanup");
    if (Abort()) return 3;
  }

  // ===================== Snapped windows =====================
  if (phase == L"all" || phase == L"snap") {
    DWORD idle = 0; { LASTINPUTINFO li{sizeof li}; GetLastInputInfo(&li); idle = GetTickCount() - li.dwTime; }
    Note(L"user idle " + std::to_wstring(idle / 1000) + L" s");
    if (idle < 20000) { wprintf(L"SKIP snap phase: user active in the last 20 s\n"); goto done; }
    for (int mon = 0; mon < 2; mon++) {
      MONITORINFO& M = mon ? H : P;
      const char* tag = mon ? "hp" : "laptop";
      std::string pre = std::string("snap.") + tag + ".";
      HWND w = Make(mon ? L"QA Snap HP" : L"QA Snap Laptop", M.rcMonitor.left + 250, M.rcMonitor.top + 200, 900, 600);
      if (!Front(w)) { Check(false, (pre + "foreground").c_str()); DestroyWindow(w); continue; }
      RECT pre0 = Frame(w);
      WinArrow(VK_LEFT); Pump(900);
      Keys({{VK_ESCAPE, true}, {VK_ESCAPE, false}}); Pump(500);  // dismiss Snap Assist
      if (Abort()) return 3;
      RECT s = Frame(w);
      LONG midX = (M.rcWork.left + M.rcWork.right) / 2;
      bool left = abs(s.left - M.rcWork.left) <= 2 && abs(s.top - M.rcWork.top) <= 2 && abs(s.bottom - M.rcWork.bottom) <= 2 && abs(s.right - midX) <= 4;
      Check(left, (pre + "win_left_fills_left_half_of_work_area").c_str(), R(s) + L" work " + R(M.rcWork));
      Check(BarsVisible(), (pre + "snap_keeps_bars").c_str(), BarsVisible() ? L"" : L"bars hidden");
      WINDOWPLACEMENT wp{sizeof wp}; GetWindowPlacement(w, &wp);
      Note(L"snapped: IsZoomed=" + std::to_wstring(IsZoomed(w)) + L" rcNormalPosition " + R(wp.rcNormalPosition));
      // genie frame of a snapped window being minimized
      Front(w); Minimize(w);
      Check(s_genieHost, (pre + "genie_plays_snapped").c_str(), s_genieHost ? L"host " + R(s_genieHostRect) : L"no LarpOSGenieHost seen");
      ShowWindow(w, SW_RESTORE); Pump(700);
      Note(L"restored from minimized to " + R(Frame(w)) + (Near(Frame(w), s) ? L" (snapped spot)" : Near(Frame(w), pre0) ? L" (pre-snap spot)" : L""));
      // quarter snap
      Front(w); WinArrow(VK_UP); Pump(900);
      Keys({{VK_ESCAPE, true}, {VK_ESCAPE, false}}); Pump(400);
      RECT q = Frame(w);
      LONG midY = (M.rcWork.top + M.rcWork.bottom) / 2;
      Check(abs(q.top - M.rcWork.top) <= 2 && abs(q.bottom - midY) <= 4 && abs(q.left - M.rcWork.left) <= 2, (pre + "win_up_top_left_quarter").c_str(), R(q));
      Check(BarsVisible(), (pre + "quarter_keeps_bars").c_str());
      if (Abort()) return 3;
      // maximize a snapped window, then maximize again
      Front(w); Pump(300);
      ShowWindow(w, SW_MAXIMIZE); Pump(900);
      RECT mx = Frame(w);
      Note(L"maximize from snapped: " + R(mx) + L" zoomed=" + std::to_wstring(IsZoomed(w)) + L" bars " + (BarsVisible() ? L"visible" : BarsHidden() ? L"hidden" : L"mixed"));
      if (mon == 0) Check(Near(mx, P.rcMonitor) && BarsHidden(), (pre + "maximize_from_snapped_is_fullscreen").c_str(), R(mx));
      else Check(Near(mx, H.rcMonitor) && !HpBarVisible() && BarsVisible(), (pre + "maximize_from_snapped_is_fullscreen").c_str(), R(mx));
      ShowWindow(w, SW_MAXIMIZE);  // pressed again: leaves full screen on both displays
      Pump(900);
      RECT back = Frame(w);
      Note(L"leave maximize: " + R(back) + (Near(back, q) ? L" = snapped quarter" : Near(back, pre0) ? L" = pre-snap rect" : L" = neither"));
      Check(BarsVisible(), (pre + "bars_back_after_unmaximize").c_str());
      // full screen covering monitor -> snapped spot again? (record only)
      DestroyWindow(w); Pump(500);
      if (Abort()) return 3;
    }
  }
  // ===================== Dock preview of a window on the HP =====================
  if (phase == L"preview") {
    static const UINT kQ = RegisterWindowMessageW(L"LarpOS.TestQuery");
    auto tiles = [&] {
      std::vector<std::pair<int, DWORD_PTR>> v;
      for (WPARAM i = 0; i < 128; i++) { DWORD_PTR r = 0; if (!SendMessageTimeoutW(s_dock, kQ, i, 0, SMTO_ABORTIFHUNG, 1000, &r) || (LRESULT)r == -1) break; v.push_back({(int)i, r}); }
      return v;
    };
    auto t0v = tiles();
    HWND w = Make(L"QA Preview HP", H.rcMonitor.left + 400, H.rcMonitor.top + 300, 800, 600);
    Front(w); Pump(2500);
    auto t1v = tiles();
    Note(L"Dock tiles before " + std::to_wstring(t0v.size()) + L", after " + std::to_wstring(t1v.size()));
    int tx = -1;
    if (t1v.size() == t0v.size() + 1) {  // the new running tile is the probe
      for (size_t i = 0; i < t1v.size(); i++) if (i >= t0v.size() || ((t1v[i].second >> 16) & 0xFFFF) != ((t0v[i].second >> 16) & 0xFFFF) || (t1v[i].second & 0xFFF) != (t0v[i].second & 0xFFF)) {
        // first tile that differs; the probe tile is running and unpinned
        for (size_t j = i; j < t1v.size(); j++) { auto r = t1v[j].second; if (((r >> 8) & 0xF) == 0 && ((r >> 13) & 1) && !((r >> 12) & 1)) { tx = int((r >> 16) & 0xFFFF); break; } }
        break;
      }
    }
    RECT dr; GetWindowRect(s_dock, &dr);
    Note(L"Dock window " + R(dr) + L", probe tile x " + std::to_wstring(tx));
    Check(tx >= 0, "preview.probe_has_dock_tile");
    RECT before = Frame(w);
    Minimize(w);
    POINT saved; GetCursorPos(&saved);
    auto move = [](int x, int y) { INPUT i{INPUT_MOUSE}; i.mi.dx = LONG(x * 65535.0 / 1919 + .5); i.mi.dy = LONG(y * 65535.0 / 1079 + .5); i.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE; SendInput(1, &i, sizeof i); };
    HWND panel = nullptr; RECT pr{};
    if (tx >= 0 && !Abort()) {
      int iy = dr.bottom - 45;
      move(dr.left + tx - 6, iy); Pump(80); move(dr.left + tx, iy);
      DWORD t0 = GetTickCount();
      while (!panel && GetTickCount() - t0 < 2500) {
        Pump(50);
        EnumWindows([](HWND h, LPARAM lp) -> BOOL {
          wchar_t cls[64]; GetClassNameW(h, cls, 64); DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
          if (pid == s_larpPid && !wcscmp(cls, L"LarpOSSurface") && IsWindowVisible(h) && h != s_bar && h != s_dock) {
            RECT r; GetWindowRect(h, &r);
            if (r.bottom <= 1080 && r.top > 500 && r.right - r.left < 1000 && r.bottom - r.top > 150 && r.bottom - r.top < 300) { *(HWND*)lp = h; return FALSE; }
          }
          return TRUE;
        }, (LPARAM)&panel);
      }
      if (panel) GetWindowRect(panel, &pr);
      Check(panel != nullptr, "preview.hover_opens_panel_for_hp_window", panel ? R(pr) + L" after " + std::to_wstring(GetTickCount() - t0) + L" ms" : L"no panel in 2.5 s");
      if (panel) {
        int cards = int(((pr.right - pr.left) - 40 - 16 + 6) / (232 + 6));
        Note(L"panel width suggests " + std::to_wstring(cards) + L" card(s)");
        int cx = pr.left + 20 + 8 + 116, cy = pr.top + 20 + 8 + 30 + 68;  // first card's thumbnail
        move(dr.left + tx, iy - 60); Pump(60); move(cx, cy); Pump(300);
        if (!Abort()) {
          INPUT c[2]{}; c[0].type = c[1].type = INPUT_MOUSE; c[0].mi.dwFlags = MOUSEEVENTF_LEFTDOWN; c[1].mi.dwFlags = MOUSEEVENTF_LEFTUP;
          SendInput(1, &c[0], sizeof(INPUT)); Pump(120); SendInput(1, &c[1], sizeof(INPUT)); Pump(900);
          Check(!IsIconic(w) && Near(Frame(w), before), "preview.card_click_restores_hp_window_in_place", R(Frame(w)) + L" iconic=" + std::to_wstring(IsIconic(w)));
          Check(GetForegroundWindow() == w, "preview.card_click_brings_hp_window_forward");
          Check(!IsWindowVisible(panel), "preview.panel_closes_after_click");
        }
      }
    }
    SetCursorPos(saved.x, saved.y);
    DestroyWindow(w); Pump(400);
  }
done:
  Pump(300);
  wprintf(L"\n%d passed, %d failed\n", s_pass, s_fail);
  return s_fail ? 1 : 0;
}
