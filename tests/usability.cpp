// Usability checks for LarpOS (run-tests.ps1 -Usability). Starts bin\LarpOS.exe (hides the taskbar ~15 s), opens
// Finder through Spotlight (real Alt+Space), and fires menu items only while LarpOS's own Finder is the foreground window,
// so nothing is sent to the user's apps. Checks: Dock vs maximized-window work area, Window > Minimize and File > Close
// Window on Finder. Also lists the unpinned running apps the Dock adds and how many desktop items the wallpaper hides.
#include <windows.h>
#include <dwmapi.h>
#include <shlobj.h>
#include <tlhelp32.h>
#include <cstdio>
#include <string>
#include <vector>
#include <functional>
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "user32.lib")

static std::wstring Lower(std::wstring s) { for (auto& c : s) c = towlower(c); return s; }
static std::wstring ExeOfPid(DWORD pid) {
  std::wstring r; HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (p) { wchar_t b[MAX_PATH]; DWORD n = MAX_PATH; if (QueryFullProcessImageNameW(p, 0, b, &n)) r = b; CloseHandle(p); }
  return r;
}
static std::wstring ExeOf(HWND h) { DWORD pid = 0; GetWindowThreadProcessId(h, &pid); return ExeOfPid(pid); }
static std::wstring AppExeOf(HWND h) {
  std::wstring exe = ExeOf(h);
  if (Lower(exe).ends_with(L"\\applicationframehost.exe")) {
    struct Ctx { DWORD host; HWND found; } c{0, nullptr};
    GetWindowThreadProcessId(h, &c.host);
    EnumChildWindows(h, [](HWND ch, LPARAM lp) -> BOOL { auto* c = (Ctx*)lp; DWORD p = 0; GetWindowThreadProcessId(ch, &p); if (p != c->host) { c->found = ch; return FALSE; } return TRUE; }, (LPARAM)&c);
    if (c.found) exe = ExeOf(c.found);
  }
  return exe;
}
// Mirrors s_apps[].match in src/shell.cpp
static const std::vector<std::vector<std::wstring>> kMatch = {
  {L"explorer.exe"}, {}, {L"msedge.exe"}, {L"ms-teams.exe"}, {L"olk.exe", L"outlook.exe"}, {}, {L"photos.exe", L"#Photos"}, {},
  {L"#Microsoft To Do"}, {L"notepad.exe"}, {L"microsoft.media.player.exe", L"#Media Player"}, {L"calculatorapp.exe", L"#Calculator"},
  {L"windowsterminal.exe"}, {L"winstore.app.exe", L"#Microsoft Store"}, {L"systemsettings.exe", L"#Settings"}};
// Mirrors RefreshRunning(): running apps that get their own Dock tile after the pinned ones.
static std::vector<std::wstring> OtherApps(DWORD shellPid) {
  struct Ctx { DWORD pid; std::vector<std::wstring> out; } c{shellPid};
  EnumWindows([](HWND h, LPARAM lp) -> BOOL {
    auto* c = (Ctx*)lp;
    if (!IsWindowVisible(h) || GetWindow(h, GW_OWNER) || (GetWindowLongW(h, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)) return TRUE;
    wchar_t title[160]; if (!GetWindowTextW(h, title, 160)) return TRUE;
    wchar_t cls[64]; GetClassNameW(h, cls, 64);
    std::wstring exe = Lower(ExeOf(h)), t = title;
    bool builtin = false;
    for (auto& ms : kMatch) for (auto& m : ms) {
      if (m[0] == L'#') { if (t.find(m.substr(1)) != std::wstring::npos) builtin = true; }
      else if (exe.ends_with(L"\\" + m) && (m != L"explorer.exe" || wcscmp(cls, L"CabinetWClass") == 0)) builtin = true;
    }
    if (builtin || exe.ends_with(L"\\explorer.exe")) return TRUE;
    DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
    BOOL cloaked = FALSE; DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
    if (cloaked || pid == c->pid) return TRUE;
    std::wstring app = Lower(AppExeOf(h));
    if (app.empty() || app.ends_with(L"\\applicationframehost.exe")) return TRUE;
    for (auto& ms : kMatch) for (auto& m : ms) if (m[0] != L'#' && app.ends_with(L"\\" + m)) return TRUE;
    for (auto& o : c->out) if (o == app) return TRUE;
    c->out.push_back(app);
    return TRUE;
  }, (LPARAM)&c);
  return c.out;
}

struct Win { HWND h = nullptr; RECT r{}; DWORD ex = 0; std::wstring title; bool vis = false; int w() const { return r.right - r.left; } int hgt() const { return r.bottom - r.top; } };
static std::vector<Win> Surfaces() {
  std::vector<Win> out; HWND h = nullptr;
  while ((h = FindWindowExW(nullptr, h, L"LarpOSSurface", nullptr))) {
    Win w{h}; GetWindowRect(h, &w.r); w.ex = GetWindowLongW(h, GWL_EXSTYLE); w.vis = IsWindowVisible(h);
    wchar_t t[64] = L""; GetWindowTextW(h, t, 64); w.title = t; out.push_back(w);
  }
  return out;
}
static const int SW = GetSystemMetrics(SM_CXSCREEN), SH = GetSystemMetrics(SM_CYSCREEN);
static Win Find(std::function<bool(const Win&)> p) { for (auto& w : Surfaces()) if (p(w)) return w; return {}; }
static Win Bar() { return Find([](const Win& w) { return w.vis && w.r.top == 0 && w.w() == SW && w.hgt() < 40; }); }
static Win DockW() { return Find([](const Win& w) { return w.vis && w.r.bottom == SH && w.w() == SW && w.hgt() < 200; }); }
static Win MenuW() { return Find([](const Win& w) { return w.vis && (w.ex & WS_EX_NOACTIVATE) && (w.ex & WS_EX_TOPMOST) && w.w() < 500 && w.w() != 378; }); }
static Win SpotW() { return Find([](const Win& w) { return w.vis && !(w.ex & WS_EX_NOACTIVATE) && w.w() == 740; }); }  // Spotlight: 680 bar + 2 x 30 shadow margin
static Win FinderW() { return Find([](const Win& w) { return w.vis && !(w.ex & WS_EX_NOACTIVATE) && w.title == L"Finder"; }); }
static void Post(HWND h, UINT m, int x, int y, WPARAM wp = 0) { PostMessageW(h, m, wp, MAKELPARAM(x, y)); Sleep(250); }
static void Click(HWND h, int x, int y) { Post(h, WM_MOUSEMOVE, x, y); Post(h, WM_LBUTTONDOWN, x, y, MK_LBUTTON); }
static PROCESS_INFORMATION pi{};
static int s_fail = 0;
static void Report(bool ok, const char* name, const std::wstring& d = L"") { if (!ok) s_fail++; wprintf(L"%s  %S  -- %s\n", ok ? L"PASS" : L"FAIL", name, d.c_str()); }
// Opens the menu-bar menu whose popup is `height` px tall, sweeping right from the emblem.
static Win OpenMenuByHeight(HWND bar, int height) {
  Click(bar, 27, 13);
  for (int x = 60; x < 330; x += 6) { Post(bar, WM_MOUSEMOVE, x, 13); Win m = MenuW(); if (m.h && m.hgt() == height) return m; }
  return {};
}
static void CloseMenus(HWND bar) { if (MenuW().h) Click(bar, 27, 13); if (MenuW().h) Click(bar, 27, 13); }
// Opens menu-bar menu `id` (2 File ... 6 Window) at the x the shell reports through LarpOS.TestQuery.
// Sweeping by height alone is ambiguous: Finder's View menu is also 123 px tall and sits left of Window.
static std::wstring s_menuInfo;
static Win OpenMenuById(HWND bar, int id, int height) {
  static const UINT kTestQuery = RegisterWindowMessageW(L"LarpOS.TestQuery");
  // The bar picks up a new foreground app on its 1 s timer (MenuBar::OnTimer), so wait one full period first.
  Sleep(1100);
  LRESULT x = SendMessageW(bar, kTestQuery, id, 0);
  if (x < 0) return OpenMenuByHeight(bar, height);
  CloseMenus(bar);
  Click(bar, (int)x, 13);
  Win m = MenuW();
  s_menuInfo = L"clicked x=" + std::to_wstring(x) + L", " + (m.h ? L"menu height " + std::to_wstring(m.hgt()) : L"no menu") +
               L", foreground '" + [] { wchar_t t[64] = L""; GetWindowTextW(GetForegroundWindow(), t, 64); return std::wstring(t); }() + L"'";
  return m.h && m.hgt() == height ? m : Win{};
}

int wmain(int argc, wchar_t** argv) {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  auto others = OtherApps(0);
  wprintf(L"Unpinned running apps the Dock would add (%zu):\n", others.size());
  for (auto& o : others) wprintf(L"  %s\n", o.c_str());
  int desk = 0;
  for (int csidl : {CSIDL_DESKTOPDIRECTORY, CSIDL_COMMON_DESKTOPDIRECTORY}) {
    wchar_t p[MAX_PATH]; if (FAILED(SHGetFolderPathW(nullptr, csidl, nullptr, 0, p))) continue;
    WIN32_FIND_DATAW fd; HANDLE f = FindFirstFileW((std::wstring(p) + L"\\*").c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE) continue;
    do { std::wstring n = fd.cFileName; if (n != L"." && n != L".." && !(fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN)) desk++; } while (FindNextFileW(f, &fd));
    FindClose(f);
  }
  wprintf(L"Visible items on the Windows desktop: %d\n\n", desk);
  if (argc < 2) return 0;
  if (FindWindowW(L"LarpOSMain", nullptr)) { wprintf(L"LarpOS is already running; quit it first (LarpOS.exe --quit)\n"); return 2; }

  RECT wa0; SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa0, 0);
  std::wstring cmd = L"\"" + std::wstring(argv[1]) + L"\"";
  STARTUPINFOW si{sizeof(si)};
  if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) { wprintf(L"start failed\n"); return 1; }
  Win bar; for (int i = 0; i < 40 && !(bar = Bar()).h; i++) Sleep(150);
  Sleep(800);
  Win dock = DockW();
  RECT wa; SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
  int pillTop = SH - 6 - 54 - 16;
  Report(wa.bottom <= pillTop, "dock.maximized_windows_stay_above_dock",
         L"work area " + std::to_wstring(wa.top) + L"-" + std::to_wstring(wa.bottom) + L", Dock glass starts at y=" + std::to_wstring(pillTop) +
         L", so a maximized window's bottom " + std::to_wstring(std::max(0, (int)wa.bottom - pillTop)) + L" px sit under the Dock");

  // Finder via Spotlight (gives LarpOS the foreground legitimately through its own hotkey).
  INPUT in[4]{}; for (auto& i : in) i.type = INPUT_KEYBOARD;
  in[0].ki.wVk = VK_MENU; in[1].ki.wVk = VK_SPACE; in[2].ki.wVk = VK_SPACE; in[2].ki.dwFlags = KEYEVENTF_KEYUP; in[3].ki.wVk = VK_MENU; in[3].ki.dwFlags = KEYEVENTF_KEYUP;
  Sleep(1500);
  UINT sent = SendInput(4, in, sizeof(INPUT)); Sleep(800);
  Win sp = SpotW();
  wprintf(L"SendInput sent %u, Spotlight %s, foreground is Spotlight: %s\n", sent, sp.h ? L"open" : L"NOT open", sp.h && GetForegroundWindow() == sp.h ? L"yes" : L"no");
  if (sp.h) {
    for (auto c : std::wstring(L"Finder")) PostMessageW(sp.h, WM_CHAR, c, 0);
    Sleep(300); PostMessageW(sp.h, WM_KEYDOWN, VK_RETURN, 0); Sleep(700);
  }
  Win f = FinderW();
  // The first Finder launch can take ~1.2 s to come to the front.
  for (int i = 0; i < 18 && !(f.h && GetForegroundWindow() == f.h); i++) { Sleep(100); f = FinderW(); }
  bool front = f.h && GetForegroundWindow() == f.h;
  wprintf(L"Finder %s, foreground=%s\n", f.h ? L"open" : L"NOT open", front ? L"Finder" : L"other");
  if (front) {
    // Window > Minimize (Window menu: 3 items + separator = 123 px tall)
    Win m = OpenMenuById(bar.h, 6, 123);
    if (m.h) { Post(m.h, WM_MOUSEMOVE, 60, 34); Post(m.h, WM_LBUTTONUP, 60, 34); Sleep(400); }
    Report(m.h && (IsIconic(f.h) || !IsWindowVisible(f.h)), "menubar.window_minimize_works_on_finder", m.h ? (IsIconic(f.h) ? L"minimized" : L"Finder unchanged") : L"Window menu not found: " + s_menuInfo);
    if (IsIconic(f.h)) { ShowWindow(f.h, SW_RESTORE); Sleep(300); }
    CloseMenus(bar.h);
    SetForegroundWindow(f.h); Sleep(200);
    if (GetForegroundWindow() == f.h) {
      // File > Close Window (Finder's File menu: 6 items + 2 separators = 200 px; Close Window is the last item)
      m = OpenMenuById(bar.h, 2, 200);
      int y = 18 + 5 + 5 * 22 + 2 * 11 + 11;
      if (m.h) { Post(m.h, WM_MOUSEMOVE, 60, y); Post(m.h, WM_LBUTTONUP, 60, y); Sleep(400); }
      Report(m.h && !IsWindowVisible(f.h), "menubar.file_close_window_closes_finder", m.h ? (IsWindowVisible(f.h) ? L"Finder still open" : L"closed") : L"File menu not found: " + s_menuInfo);
      CloseMenus(bar.h);
    } else wprintf(L"skip  file_close_window (Finder lost foreground; won't risk closing another app)\n");
  } else wprintf(L"skip  menu checks: Finder not in front\n");
  if (FinderW().h) { Win ff = FinderW(); Click(ff.h, 53, 53); Sleep(200); }

  wchar_t q[MAX_PATH * 2]; swprintf_s(q, L"\"%s\" --quit", argv[1]);
  STARTUPINFOW s2{sizeof(s2)}; PROCESS_INFORMATION p2{};
  CreateProcessW(nullptr, q, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &s2, &p2); WaitForSingleObject(p2.hProcess, 5000);
  DWORD w = WaitForSingleObject(pi.hProcess, 6000);
  HWND tb = FindWindowW(L"Shell_TrayWnd", nullptr);
  RECT wa2; SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa2, 0);
  wprintf(L"\nquit: %s, taskbar %s, work area bottom %ld (was %ld)\n", w == WAIT_OBJECT_0 ? L"exited" : L"STILL RUNNING", tb && IsWindowVisible(tb) ? L"visible" : L"HIDDEN", wa2.bottom, wa0.bottom);
  if (tb && !IsWindowVisible(tb)) ShowWindow(tb, SW_SHOW);
  return s_fail;
}
