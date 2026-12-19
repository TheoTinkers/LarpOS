// Live smoke test for bin\LarpOS.exe. Drives the shell mostly by posting mouse/key messages straight to its own
// windows, so nothing is typed into other apps. The menubar.real_* block uses real mouse input on the shell's own
// menu bar (the cursor moves for ~5 s and is put back); don't touch the mouse while it runs. Never triggers menu items that
// act on the foreground app (Close Window, Quit <app>, Edit, ...) because those would hit the user's real window.
// Usage: live.exe <path-to-LarpOS.exe>
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <tlhelp32.h>
#include <string>
#include <vector>
#include <functional>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cmath>

static int s_fail = 0, s_pass = 0;
static void Check(bool ok, const char* name, const std::wstring& detail = L"") {
  if (ok) s_pass++; else s_fail++;
  wprintf(L"%s  %S%s%s\n", ok ? L"PASS" : L"FAIL", name, detail.empty() ? L"" : L"  -- ", detail.c_str());
  fflush(stdout);
}

static std::wstring s_exe;
static PROCESS_INFORMATION s_pi{};

struct Win { HWND h; RECT r; DWORD ex; bool vis; std::wstring title; int w() const { return r.right - r.left; } int hgt() const { return r.bottom - r.top; } };
static std::vector<Win> Surfaces() {
  static std::vector<Win> out; out.clear();
  EnumWindows([](HWND h, LPARAM) -> BOOL {
    wchar_t cls[64]; GetClassNameW(h, cls, 64);
    DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
    if (wcscmp(cls, L"LarpOSSurface") || pid != s_pi.dwProcessId) return TRUE;
    Win w{h}; GetWindowRect(h, &w.r); w.ex = (DWORD)GetWindowLongW(h, GWL_EXSTYLE); w.vis = IsWindowVisible(h);
    wchar_t t[64]; GetWindowTextW(h, t, 64); w.title = t;
    out.push_back(w);
    return TRUE;
  }, 0);
  return out;
}
static const int SW = GetSystemMetrics(SM_CXSCREEN), SH = GetSystemMetrics(SM_CYSCREEN);
static Win Find(std::function<bool(const Win&)> pred) { for (auto& w : Surfaces()) if (pred(w)) return w; return Win{}; }
static Win Bar() { return Find([](const Win& w) { return w.vis && w.r.top == 0 && w.w() == SW && w.hgt() < 40; }); }
static Win Dock() { return Find([](const Win& w) { return w.vis && w.r.bottom == SH && w.w() == SW && w.hgt() < 200; }); }
static Win Desktop() { return Find([](const Win& w) { return w.vis && w.w() == SW && w.hgt() == SH; }); }
static bool NoAct(const Win& w) { return (w.ex & WS_EX_NOACTIVATE) != 0; }
// A notification banner is also topmost + NOACTIVATE and under 500 wide; the real menu is
// ~280 DIP wide (menu text), a banner ~390. Keep this tighter than the CC (378) and banners.
static Win Menu() { return Find([](const Win& w) { return w.vis && NoAct(w) && (w.ex & WS_EX_TOPMOST) && w.w() < 350 && w.hgt() >= 100; }); }
static Win CC() { return Find([](const Win& w) { return w.vis && NoAct(w) && w.w() == 378; }); }
static Win Spot() { return Find([](const Win& w) { return w.vis && !NoAct(w) && w.w() == 740; }); }  // Spotlight: 680 bar + 2 x 30 shadow margin
static Win About() { return Find([](const Win& w) { return w.vis && !NoAct(w) && w.w() == 350; }); }
static Win FinderWin() { return Find([](const Win& w) { return w.vis && !NoAct(w) && w.title == L"Finder"; }); }
static std::vector<HWND> ExplorerWindows() {  // visible File Explorer windows (class CabinetWClass)
  std::vector<HWND> v;
  EnumWindows([](HWND h, LPARAM lp) -> BOOL {
    wchar_t cls[32]; GetClassNameW(h, cls, 32);
    if (!wcscmp(cls, L"CabinetWClass") && IsWindowVisible(h)) ((std::vector<HWND>*)lp)->push_back(h);
    return TRUE;
  }, (LPARAM)&v);
  return v;
}

static void Post(HWND h, UINT m, int x, int y, WPARAM wp = 0) { PostMessageW(h, m, wp, MAKELPARAM(x, y)); Sleep(250); }
static void Click(HWND h, int x, int y, UINT down = WM_LBUTTONDOWN) { Post(h, WM_MOUSEMOVE, x, y); Post(h, down, x, y, MK_LBUTTON); }
// Move+button back-to-back with NO gap between them: the suite's Post() gap let a REAL mouse move land between
// the synthetic move and the button message, re-hitting the surface and retargeting which item/magnification the
// button lands on. Post them atomically so real input can only arrive before the pair or after it.
static void PostPair(HWND h, UINT m, int x, int y, WPARAM wp = 0) {
  PostMessageW(h, WM_MOUSEMOVE, 0, MAKELPARAM(x, y));
  PostMessageW(h, m, wp, MAKELPARAM(x, y));
  Sleep(300);
}
// Full click (move+down+up) posted as one atomic burst.
static void PostClick(HWND h, int x, int y) {
  PostMessageW(h, WM_MOUSEMOVE, 0, MAKELPARAM(x, y));
  PostMessageW(h, WM_LBUTTONDOWN, (WPARAM)MK_LBUTTON, MAKELPARAM(x, y));
  PostMessageW(h, WM_LBUTTONUP, 0, MAKELPARAM(x, y));
  Sleep(300);
}

static bool Alive() { return s_pi.hProcess && WaitForSingleObject(s_pi.hProcess, 0) == WAIT_TIMEOUT; }
static bool Start(const wchar_t* args) {
  std::wstring cmd = L"\"" + s_exe + L"\" " + args;
  STARTUPINFOW si{sizeof(si)};
  if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &s_pi)) return false;
  for (int i = 0; i < 40 && !Bar().h; i++) Sleep(100);
  Sleep(600);
  return Alive();
}
static DWORD RunQuick(const wchar_t* args) {
  std::wstring cmd = L"\"" + s_exe + L"\" " + args;
  STARTUPINFOW si{sizeof(si)}; PROCESS_INFORMATION pi{};
  if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) return 9999;
  DWORD r = WaitForSingleObject(pi.hProcess, 5000), code = 0;
  GetExitCodeProcess(pi.hProcess, &code);
  CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
  return r == WAIT_OBJECT_0 ? code : 9998;
}
static bool TaskbarVisible() { HWND t = FindWindowW(L"Shell_TrayWnd", nullptr); return t && IsWindowVisible(t); }
static RECT WorkArea() { RECT r; SystemParametersInfoW(SPI_GETWORKAREA, 0, &r, 0); return r; }
static int CountProcs(const wchar_t* name) {
  int n = 0; HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0); PROCESSENTRY32W e{sizeof(e)};
  for (BOOL ok = Process32FirstW(s, &e); ok; ok = Process32NextW(s, &e)) if (!_wcsicmp(e.szExeFile, name)) n++;
  CloseHandle(s); return n;
}
static bool QuitAndWait(const char* name, bool viaFlag) {
  DWORD t0 = GetTickCount();
  if (viaFlag) RunQuick(L"--quit");
  bool exited = WaitForSingleObject(s_pi.hProcess, 6000) == WAIT_OBJECT_0;
  Check(exited, name, exited ? L"exited in " + std::to_wstring(GetTickCount() - t0) + L" ms" : L"still running after 6 s");
  if (exited) { CloseHandle(s_pi.hProcess); CloseHandle(s_pi.hThread); s_pi = {}; }
  return exited;
}
static HWND CalcWindow() { return FindWindowW(L"ApplicationFrameWindow", L"Calculator"); }
// Built-in panel brightness 0..100 read independently of the shell, -1 when the display has no WMI brightness.
static int PanelBrightness() {
  FILE* p = _wpopen(L"powershell -NoProfile -Command \"(Get-CimInstance -Namespace root/wmi WmiMonitorBrightness -ea 0 | ? Active | select -First 1).CurrentBrightness\"", L"r");
  if (!p) return -1;
  char buf[32] = {}; fgets(buf, sizeof(buf), p); _pclose(p);
  return buf[0] >= '0' && buf[0] <= '9' ? atoi(buf) : -1;
}

static IAudioEndpointVolume* Volume() {
  IMMDeviceEnumerator* en = nullptr; IMMDevice* dev = nullptr; IAudioEndpointVolume* v = nullptr;
  if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) return nullptr;
  if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev))) { dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, (void**)&v); dev->Release(); }
  en->Release();
  return v;
}

// The Dock's tiles depend on the user's pins (dock-pins.txt) and on which other apps are open, so ask the shell
// for its layout (Dock::OnTestQuery) instead of assuming the 15 default pins.
static const UINT kTestQuery = RegisterWindowMessageW(L"LarpOS.TestQuery");
// Menu-bar item `wp`'s centre x as PHYSICAL client px for posting to a DPI-aware shell window (Phys is defined
// below; the query itself answers in DIPs, and at 96 DPI the two coincide, which is how the DIP leak survived).
static int BarItemX(HWND bar, int id);
// Client-coordinate DIP -> physical px for posting to a DPI-aware shell window.
// Neither GetDpiForWindow nor GetDeviceCaps can be trusted here: this suite is deliberately DPI-unaware, so both
// report VIRTUALIZED 96-DPI values (the old GetDpiForWindow version made this helper a no-op, and every converted
// posted click landed at 1/scale of its target). EnumDisplaySettings is documented as not DPI aware: it returns
// the real device pixels, from which the scale follows by comparison with the virtualized GetSystemMetrics.
static int Phys(HWND, int dip) {
  static const double scale = [] {
    DEVMODEW dm{sizeof(dm)};
    if (!EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm) || !dm.dmPelsWidth) return 1.0;
    int vw = GetSystemMetrics(SM_CXSCREEN);
    return vw > 0 ? double(dm.dmPelsWidth) / vw : 1.0;
  }();
  return int(dip * scale + 0.5);
}
static int BarItemX(HWND bar, int id) {
  DWORD_PTR r = 0;
  if (SendMessageTimeoutW(bar, kTestQuery, id, 0, SMTO_ABORTIFHUNG, 3000, &r) && (LRESULT)r != -1) return Phys(bar, (int)r);
  return -1;
}
enum { kAppTile = 0, kDivider = 1, kTrash = 2 };
static const int kFinder = 0, kCalculator = 11;  // built-in app indexes (s_apps in shell.cpp)
struct DockTile { int builtin, kind, x; bool pinned, running; };
static std::vector<DockTile> DockTiles(HWND dock) {
  std::vector<DockTile> out;
  for (WPARAM i = 0; i < 128; i++) {
    DWORD_PTR r = 0;
    if (!SendMessageTimeoutW(dock, kTestQuery, i, 0, SMTO_ABORTIFHUNG, 3000, &r) || (LRESULT)r == -1) break;
    out.push_back({int(r & 0xFF), int(r >> 8 & 0xF), int(r >> 16 & 0xFFFF), (r >> 12 & 1) != 0, (r >> 13 & 1) != 0});
  }
  return out;
}
// x (window px) of a built-in app's Dock icon, or -1 when it has no tile (for example the user unpinned it).
static int DockIconX(HWND dock, int builtin) {
  for (auto& t : DockTiles(dock)) if (t.kind == kAppTile && t.builtin == builtin && t.builtin != 0xFF) return t.x;
  return -1;
}

// Real mouse input. Posted messages skip the shell's GetAsyncKeyState polling of the button, which is how the
// "menu closes ~30 ms after a click" bug got past this test. This moves the real cursor and clicks only on the
// shell's own topmost menu bar and menus (checked with WindowFromPoint first); the cursor is put back afterwards.
static void RealMove(int x, int y) {
  INPUT i{INPUT_MOUSE};
  i.mi.dx = LONG(x * 65535.0 / (SW - 1) + 0.5); i.mi.dy = LONG(y * 65535.0 / (SH - 1) + 0.5);
  i.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE;
  SendInput(1, &i, sizeof(i)); Sleep(120);
}
static void RealButton(bool down) {
  INPUT i{INPUT_MOUSE}; i.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
  SendInput(1, &i, sizeof(i));
}
// Holds the button like a person does (~150 ms); the old bug only showed while the button was still down.
static void RealClick(int x, int y) { RealMove(x, y); RealButton(true); Sleep(150); RealButton(false); Sleep(150); }
static bool InputDesktopOk() { HDESK d = OpenInputDesktop(0, FALSE, GENERIC_READ); if (d) CloseDesktop(d); return d != nullptr; }
static bool OwnsPoint(HWND h, int x, int y) { HWND w = WindowFromPoint({x, y}); return w && GetAncestor(w, GA_ROOT) == h; }

int wmain(int argc, wchar_t** argv) {
  if (argc < 2) { wprintf(L"usage: live.exe <LarpOS.exe>\n"); return 2; }
  s_exe = argv[1];
  // Run DPI-unaware so all metrics and window rects stay in the 96-DPI logical
  // units this suite's expectations use (SW/SH are static-initialized before
  // wmain, so promoting awareness here would leave them virtualized while
  // GetWindowRect returns physical px — every surface lookup then misses).
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_UNAWARE);
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  if (GetDpiForSystem() != 96) wprintf(L"note: DPI %u, coordinates below assume 96\n", GetDpiForSystem());
  if (CountProcs(L"LarpOS.exe")) { wprintf(L"LarpOS is already running; quit it first (LarpOS.exe --quit)\n"); return 2; }
  RECT wa0 = WorkArea();
  bool taskbar0 = TaskbarVisible();
  bool hotkeyFree = RegisterHotKey(nullptr, 0xB0B, MOD_ALT | MOD_NOREPEAT, VK_SPACE);
  if (hotkeyFree) UnregisterHotKey(nullptr, 0xB0B);
  wprintf(L"before: taskbar %s, work area top=%ld bottom=%ld, Alt+Space %s\n\n", taskbar0 ? L"visible" : L"HIDDEN", wa0.top, wa0.bottom, hotkeyFree ? L"free" : L"already taken");

  // ===== Session 1: --keep-taskbar =====
  DWORD t0 = GetTickCount();
  Check(Start(L"--keep-taskbar"), "start.keep_taskbar", L"menu bar up in " + std::to_wstring(GetTickCount() - t0) + L" ms");
  Win bar = Bar(), dock = Dock(), desk = Desktop();
  Check(bar.h && (bar.ex & WS_EX_TOPMOST), "menubar.visible_topmost_full_width", bar.h ? std::to_wstring(bar.w()) + L"x" + std::to_wstring(bar.hgt()) : L"not found");
  Check(dock.h && (dock.ex & WS_EX_TOPMOST), "dock.visible_topmost_bottom", dock.h ? std::to_wstring(dock.w()) + L"x" + std::to_wstring(dock.hgt()) : L"not found");
  Check(desk.h != nullptr, "desktop.wallpaper_window_full_screen");
  Check(TaskbarVisible(), "start.keep_taskbar_leaves_taskbar");
  RECT wa = WorkArea();
  Check(wa.top == 26, "menubar.appbar_reserves_work_area", L"work area top=" + std::to_wstring(wa.top));
  Check(RunQuick(L"--keep-taskbar") == 0 && CountProcs(L"LarpOS.exe") == 1, "start.second_instance_exits", std::to_wstring(CountProcs(L"LarpOS.exe")) + L" LarpOS process(es)");

  // Menu bar: emblem menu, hover-switch to File, click again to close.
  int emX = BarItemX(bar.h, 0);
  Click(bar.h, emX > 0 ? emX : 27, 13);
  Win m = Menu();
  // 10 items + 5 separators at IH 22 / SH 11 plus M 18 and PAD 5 (see Menu in shell.cpp).
  Check(m.h && m.hgt() >= 315 && m.hgt() <= 327, "menubar.emblem_click_opens_menu", m.h ? L"menu height " + std::to_wstring(m.hgt()) : L"no menu");
  int fileX = 0;
  // Item x positions depend on font metrics and on the bold name of the foreground app before File;
  // sweep right (physical px; posted coordinates are not DPI-virtualized) until the open menu
  // changes to a 5-item File menu.
  bool switched = false;
  for (int x = 60; x < 1350 && !switched; x += 9) { Post(bar.h, WM_MOUSEMOVE, x, 13); Win m2 = Menu(); if (m2.h && m2.hgt() == 167) { switched = true; fileX = x; } }
  Check(switched, "menubar.hover_switches_open_menu", switched ? L"File menu opened at x=" + std::to_wstring(fileX) : L"menu never became File");
  if (switched) { Click(bar.h, fileX, 13); Sleep(200); Check(!Menu().h, "menubar.click_open_item_closes_menu"); }
  Click(bar.h, emX > 0 ? emX : 27, 13);
  m = Menu();
  if (m.h) { PostPair(m.h, WM_LBUTTONUP, Phys(m.h, 60), Phys(m.h, 34)); }
  Sleep(300);
  Win ab = About();
  Check(ab.h && !Menu().h, "menubar.about_this_pc_opens", ab.h ? L"About " + std::to_wstring(ab.w()) + L"x" + std::to_wstring(ab.hgt()) : L"no About window");
  if (ab.h) { PostPair(ab.h, WM_LBUTTONUP, Phys(ab.h, 51), Phys(ab.h, 51)); Sleep(200); Check(!About().h, "about.red_dot_closes"); }

  // Menu bar with real mouse input (see RealMove).
  {
    POINT saved; GetCursorPos(&saved);
    int ex = bar.r.left + 27, ey = bar.r.top + 13, emptyX = bar.r.left + bar.w() / 2;
    if (Menu().h || !OwnsPoint(bar.h, ex, ey) || !OwnsPoint(bar.h, emptyX, ey)) {
      wprintf(L"skip  menubar.real_*  -- a menu is still open or another window covers the menu bar\n");
    } else {
      RealMove(ex, ey);
      POINT at; GetCursorPos(&at);
      RealButton(true); Sleep(150);
      bool openedWhileHeld = Menu().h != nullptr;
      RealButton(false);
      Sleep(1200);
      Win rm = Menu();
      Check(rm.h != nullptr, "menubar.real_click_menu_stays_open",
            rm.h ? L"still open 1.2 s after the click"
                 : std::wstring(openedWhileHeld ? L"opened, then closed after the click" : L"never opened") + L"; cursor was at " +
                   std::to_wstring(at.x) + L"," + std::to_wstring(at.y) + L", input desktop " + (InputDesktopOk() ? L"ok" : L"locked/unavailable"));
      if (rm.h && fileX) {
        RealMove(bar.r.left + fileX, ey); Sleep(250);
        Win m2 = Menu();
        Check(m2.h && m2.hgt() == 167, "menubar.real_hover_switches_open_menu", m2.h ? L"menu height " + std::to_wstring(m2.hgt()) : L"no menu");
        RealMove(ex, ey); Sleep(250);
      }
      // Close and reopen with two quick clicks (~170 ms apart, inside the double-click time), so the second press
      // arrives as WM_LBUTTONDBLCLK.
      if (Menu().h) {
        Sleep(GetDoubleClickTime());
        RealButton(true); Sleep(80); RealButton(false); Sleep(80);
        Check(!Menu().h, "menubar.real_click_same_title_closes");
        RealButton(true); Sleep(80); RealButton(false); Sleep(200);
        Check(Menu().h != nullptr, "menubar.real_fast_second_click_reopens");
      }
      bool reopened = Menu().h != nullptr;
      if (!reopened) { Sleep(GetDoubleClickTime()); RealClick(ex, ey); Sleep(200); }
      bool openNow = Menu().h != nullptr;
      if (openNow) RealClick(emptyX, ey);
      Sleep(250);
      Check(openNow && !Menu().h, "menubar.real_click_empty_bar_closes", openNow ? L"" : L"menu did not open");
      Sleep(GetDoubleClickTime());
      // Press on the title, drag to About This PC, release there: macOS picks the item.
      RealMove(ex, ey); RealButton(true); Sleep(300);
      Win dm = Menu();
      if (dm.h) { RealMove(dm.r.left + 58, dm.r.top + 34); RealMove(dm.r.left + 60, dm.r.top + 34); }
      RealButton(false); Sleep(500);
      Win ab2 = About();
      Check(dm.h && ab2.h && !Menu().h, "menubar.real_press_drag_release_picks_item",
            !dm.h ? L"no menu while the button was held" : ab2.h ? L"" : L"About did not open");
      if (ab2.h) { PostPair(ab2.h, WM_LBUTTONUP, Phys(ab2.h, 51), Phys(ab2.h, 51)); Sleep(200); }
      if (Menu().h) RealClick(emptyX, ey);
    }
    RealMove(saved.x, saved.y);
  }

  // Control Center via the clock, Sound slider sets real volume, Dark Mode toggles without crashing.
  int ccX = BarItemX(bar.h, 21);
  Click(bar.h, ccX > 0 ? ccX : Phys(bar.h, SW - 20), 13);
  Sleep(800);  // each external DDC/CI monitor adds a 50 px brightness row once the brightness worker has scanned them
  Win cc = CC();
  int extH = cc.h ? cc.hgt() - 466 : 0;
  Check(cc.h && extH >= 0 && extH % 50 == 0 && extH <= 150, "controlcenter.opens_from_menubar", cc.h ? std::to_wstring(cc.w()) + L"x" + std::to_wstring(cc.hgt()) : L"not shown");
  if (cc.h) {
    IAudioEndpointVolume* v = Volume();
    float v0 = 0; BOOL mute0 = FALSE;
    if (v) { v->GetMasterVolumeLevelScalar(&v0); v->GetMute(&mute0); }
    float target = v0 > 0.5f ? v0 - 0.15f : v0 + 0.15f;
    int sx = int(52 + 274 * target), sy = 329 + extH;
    PostPair(cc.h, WM_LBUTTONDOWN, Phys(cc.h, sx), Phys(cc.h, sy), MK_LBUTTON); Post(cc.h, WM_LBUTTONUP, Phys(cc.h, sx), Phys(cc.h, sy));
    float v1 = -1; if (v) v->GetMasterVolumeLevelScalar(&v1);
    Check(v && std::abs(v1 - target) < 0.02f, "controlcenter.sound_slider_sets_system_volume",
          L"was " + std::to_wstring(int(v0 * 100)) + L"%, clicked " + std::to_wstring(int(target * 100)) + L"%, now " + std::to_wstring(int(v1 * 100)) + L"%");
    if (v) { v->SetMasterVolumeLevelScalar(v0, nullptr); v->SetMute(mute0, nullptr); v->Release(); }
    // Display slider: sets the built-in panel's real brightness (read back through WMI) and no longer opens Settings.
    // With a built-in panel, external DDC/CI monitors have their own rows and this slider leaves them alone.
    int b0 = _wgetenv(L"LARPOS_SKIP_BRIGHTNESS") ? -2 : PanelBrightness();
    if (b0 == -2) wprintf(L"skip  controlcenter.display_slider_*  -- LARPOS_SKIP_BRIGHTNESS is set\n");
    else if (b0 >= 0) {
      int settings0 = CountProcs(L"SystemSettings.exe");
      int bt = b0 > 50 ? b0 - 20 : b0 + 20;
      int bx = int(52 + 274 * (bt / 100.f));
      PostPair(cc.h, WM_LBUTTONDOWN, Phys(cc.h, bx), Phys(cc.h, 247), MK_LBUTTON); Post(cc.h, WM_LBUTTONUP, Phys(cc.h, bx), Phys(cc.h, 247));
      Sleep(1200);  // applied on a worker thread
      int b1 = PanelBrightness();
      Check(std::abs(b1 - bt) <= 2 && CountProcs(L"SystemSettings.exe") <= settings0, "controlcenter.display_slider_sets_brightness",
            L"was " + std::to_wstring(b0) + L"%, clicked " + std::to_wstring(bt) + L"%, now " + std::to_wstring(b1) + L"%" +
            (CountProcs(L"SystemSettings.exe") > settings0 ? L", Settings opened" : L""));
      int rx = std::min(325, int(52 + 274 * (b0 / 100.f)));  // the track's hit area ends just before x=326
      PostPair(cc.h, WM_LBUTTONDOWN, Phys(cc.h, rx), Phys(cc.h, 247), MK_LBUTTON); Post(cc.h, WM_LBUTTONUP, Phys(cc.h, rx), Phys(cc.h, 247));
      Sleep(1200);
      Check(std::abs(PanelBrightness() - b0) <= 2, "controlcenter.display_slider_restores_brightness", L"back to " + std::to_wstring(PanelBrightness()) + L"%");
    } else wprintf(L"skip  controlcenter.display_slider_sets_brightness  -- no WMI brightness on this display\n");
    PostPair(cc.h, WM_LBUTTONUP, Phys(cc.h, 267), Phys(cc.h, 153));
    PostPair(cc.h, WM_LBUTTONUP, Phys(cc.h, 267), Phys(cc.h, 153));
    Check(Alive() && CC().h, "controlcenter.dark_mode_toggle_twice");
    Click(bar.h, ccX > 0 ? ccX : Phys(bar.h, SW - 20), 13);
    Check(!CC().h, "controlcenter.second_click_closes");
  }

  // Spotlight via Alt+Space (real hotkey path) only if LarpOS now owns it; typing is posted to Spotlight itself.
  bool ownsHotkey = hotkeyFree && !RegisterHotKey(nullptr, 0xB0C, MOD_ALT | MOD_NOREPEAT, VK_SPACE);
  if (!ownsHotkey) UnregisterHotKey(nullptr, 0xB0C);
  Check(ownsHotkey, "spotlight.alt_space_registered");
  if (ownsHotkey) {
    INPUT in[4]{}; for (auto& i : in) i.type = INPUT_KEYBOARD;
    in[0].ki.wVk = VK_MENU; in[1].ki.wVk = VK_SPACE; in[2].ki.wVk = VK_SPACE; in[2].ki.dwFlags = KEYEVENTF_KEYUP; in[3].ki.wVk = VK_MENU; in[3].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(4, in, sizeof(INPUT)); Sleep(500);
    Win sp = Spot();
    Check(sp.h != nullptr, "spotlight.alt_space_opens");
    if (sp.h) {
      Check(GetForegroundWindow() == sp.h, "spotlight.gets_keyboard_focus");
      for (auto c : std::wstring(L"zzqq")) PostMessageW(sp.h, WM_CHAR, c, 0);
      Sleep(200);
      PostMessageW(sp.h, WM_KEYDOWN, VK_ESCAPE, 0); Sleep(200);
      Check(Spot().h != nullptr, "spotlight.first_escape_clears_query");
      PostMessageW(sp.h, WM_KEYDOWN, VK_ESCAPE, 0); Sleep(300);
      Check(!Spot().h, "spotlight.second_escape_closes");
    }
  }

  // Dock layout: Finder first, pinned apps, then (if any) a divider and open apps that aren't pinned, divider, Trash.
  auto tiles = DockTiles(dock.h);
  int nPinned = 0, nOther = 0, nDiv = 0;
  bool order = !tiles.empty() && tiles[0].kind == kAppTile && tiles[0].builtin == kFinder && tiles.back().kind == kTrash;
  for (size_t i = 0; i < tiles.size(); i++) {
    auto& t = tiles[i];
    if (t.kind == kDivider) nDiv++;
    else if (t.kind == kAppTile && t.pinned) { nPinned++; if (nDiv) order = false; }  // pins come before any divider
    else if (t.kind == kAppTile) { nOther++; if (!t.running || nDiv != 1) order = false; }
    if (i && tiles[i].x <= tiles[i - 1].x) order = false;
  }
  order = order && nDiv == (nOther ? 2 : 1);
  Check(order, "dock.layout_pins_divider_open_apps_trash",
        std::to_wstring(nPinned) + L" pinned, " + std::to_wstring(nOther) + L" open but not pinned, " + std::to_wstring(nDiv) + L" divider(s)");

  // Dock: the Finder icon is a shortcut to File Explorer (opens one, or brings an open one forward).
  const int fy = Phys(dock.h, dock.hgt() - 40);  // dock icon row, in physical client px
  {
    std::vector<HWND> before = ExplorerWindows();
    int fx = DockIconX(dock.h, kFinder);
    PostClick(dock.h, fx, fy);
    HWND opened = nullptr;
    for (int i = 0; i < 40 && !opened; i++) {
      for (HWND h : ExplorerWindows()) if (std::find(before.begin(), before.end(), h) == before.end()) opened = h;
      if (!opened) Sleep(125);
    }
    if (!before.empty() && !opened) {
      // The shell raises an existing Explorer window instead of opening a new one; give that a moment too.
      bool front = false;
      for (int i = 0; i < 40 && !front; i++) {
        HWND fgnow = GetForegroundWindow();
        front = std::find(before.begin(), before.end(), fgnow) != before.end();
        if (!front) Sleep(125);
      }
      Check(front, "dock.finder_icon_shows_file_explorer", front ? L"brought an open Explorer window forward" : L"no Explorer window in front");
    } else {
      Check(opened != nullptr, "dock.finder_icon_opens_file_explorer", opened ? L"" : L"no new File Explorer window within 5 s");
      Check(!FinderWin().h, "dock.finder_icon_skips_larpos_finder");
      if (opened) { PostMessageW(opened, WM_CLOSE, 0, 0); Sleep(500); }
    }
  }

  // Dock: Calculator launch + right-click Quit (only when Calculator is not already open and is in the Dock).
  int cx = DockIconX(dock.h, kCalculator);
  if (CalcWindow()) wprintf(L"skip  dock.calculator_* (Calculator already open)\n");
  else if (cx < 0) wprintf(L"skip  dock.calculator_* (Calculator is not pinned in the Dock)\n");
  else {
    PostPair(dock.h, WM_LBUTTONUP, cx, fy);
    HWND calc = nullptr; for (int i = 0; i < 40 && !(calc = CalcWindow()); i++) Sleep(250);
    Check(calc != nullptr, "dock.calculator_icon_launches_calculator");
    if (calc) {
      Sleep(3000);  // Dock refreshes running apps every 2.5 s
      cx = DockIconX(dock.h, kCalculator);  // other apps may have opened or closed meanwhile
      bool calcRunning = false;
      for (auto& t : DockTiles(dock.h)) if (t.kind == kAppTile && t.builtin == kCalculator) calcRunning = t.running;
      Check(calcRunning, "dock.calculator_shows_running_dot");
      Post(dock.h, WM_MOUSEMOVE, cx, fy); Post(dock.h, WM_RBUTTONUP, cx, fy);
      Win dm = Menu();
      // Show | Keep in Dock | Quit: 5 rows with separators, 134 px including the shadow margin.
      Check(dm.h && dm.hgt() == 134, "dock.right_click_shows_menu", dm.h ? L"menu height " + std::to_wstring(dm.hgt()) : L"no menu");
      // Quit is the last row. Never click Keep in Dock here: it would rewrite the user's dock-pins.txt.
      if (dm.h && dm.hgt() == 134) { int qy = dm.hgt() - 34; PostPair(dm.h, WM_LBUTTONUP, Phys(dm.h, 60), Phys(dm.h, qy)); }
      else if (dm.h) PostMessageW(dm.h, WM_CLOSE, 0, 0);
      Sleep(2000);
      Check(!CalcWindow(), "dock.right_click_quit_closes_calculator", CalcWindow() ? L"Calculator still open after Quit" : L"");
      if (HWND c2 = CalcWindow()) { PostMessageW(c2, WM_CLOSE, 0, 0); Sleep(800); }
    }
  }

  Check(Alive(), "shell.still_running_after_session");
  QuitAndWait("quit.flag_exits_process", true);
  Sleep(300);
  RECT wa2 = WorkArea();
  Check(wa2.top == wa0.top && wa2.bottom == wa0.bottom, "quit.work_area_restored", L"top=" + std::to_wstring(wa2.top) + L" bottom=" + std::to_wstring(wa2.bottom));
  Check(RunQuick(L"--quit") == 0, "quit.flag_when_not_running_is_harmless");

  // ===== Session 2: default (hides taskbar), quit from the emblem menu =====
  Check(Start(L""), "start.default");
  // Turning on auto-hide makes Explorer re-show the taskbar for up to ~2 s; the shell's watch timer hides it again.
  DWORD th = GetTickCount();
  while (TaskbarVisible() && GetTickCount() - th < 3000) Sleep(100);
  Check(!TaskbarVisible(), "start.default_hides_taskbar", L"hidden after " + std::to_wstring(GetTickCount() - th) + L" ms");
  bar = Bar();
  int emX2 = BarItemX(bar.h, 0);
  Click(bar.h, emX2 > 0 ? emX2 : 27, 13);
  m = Menu();
  if (m.h) { int qy = m.hgt() - 34; PostPair(m.h, WM_LBUTTONUP, Phys(m.h, 60), Phys(m.h, qy)); }
  QuitAndWait("quit.emblem_menu_quit_larpos_exits", false);
  Sleep(500);
  Check(TaskbarVisible(), "quit.taskbar_restored");
  RECT wa3 = WorkArea();
  Check(wa3.top == wa0.top && wa3.bottom == wa0.bottom, "quit.work_area_restored_after_menu_quit", L"top=" + std::to_wstring(wa3.top) + L" bottom=" + std::to_wstring(wa3.bottom));

  // Safety net: never leave the shell running or the taskbar hidden.
  if (Alive()) { RunQuick(L"--quit"); WaitForSingleObject(s_pi.hProcess, 6000); }
  if (taskbar0 && !TaskbarVisible()) { ShowWindow(FindWindowW(L"Shell_TrayWnd", nullptr), SW_SHOW); wprintf(L"note: had to re-show the taskbar\n"); }
  wprintf(L"\n%d passed, %d failed\n", s_pass, s_fail);
  return s_fail;
}
