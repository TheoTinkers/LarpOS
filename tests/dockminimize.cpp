// Live probe: clicking the Dock icon of the app in front minimizes its front window; the next click restores it.
// Opens Calculator, clicks its Dock icon with real clicks (the cursor is put back), and closes Calculator.
// Stops early if the user touches the mouse or keyboard. Build and run against the running bin\LarpOS.exe:
//   cl /nologo /std:c++20 /EHsc tests\dockminimize.cpp /Fe%TEMP%\dockminimize.exe && %TEMP%\dockminimize.exe
#include <windows.h>
#include <cstdio>
#include <vector>
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "shell32.lib")

static int pass = 0, fail = 0;
static void Check(bool ok, const char* n, const char* d = "") { (ok ? pass : fail)++; printf("%s  %s %s\n", ok ? "PASS" : "FAIL", n, d); }
static DWORD LastInput() { LASTINPUTINFO l{sizeof l}; GetLastInputInfo(&l); return l.dwTime; }
static DWORD s_input0;
static bool UserBack() { return LastInput() != s_input0; }

static const UINT kQ = RegisterWindowMessageW(L"LarpOS.TestQuery");
static HWND FindDock() {
  struct C { HWND h = nullptr; } c;
  EnumWindows([](HWND h, LPARAM lp) -> BOOL {
    wchar_t cls[32]; GetClassNameW(h, cls, 32);
    if (wcscmp(cls, L"LarpOSSurface") || !IsWindowVisible(h)) return TRUE;
    RECT r; GetWindowRect(h, &r);
    MONITORINFO mi{sizeof mi}; GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi);
    // The Dock: full monitor width, sitting on the monitor's bottom edge, 100-200 px tall.
    if (r.left == mi.rcMonitor.left && r.right == mi.rcMonitor.right && r.bottom == mi.rcMonitor.bottom &&
        r.bottom - r.top >= 100 && r.bottom - r.top <= 200) { ((C*)lp)->h = h; return FALSE; }
    return TRUE;
  }, (LPARAM)&c);
  return c.h;
}
static int TileX(HWND dock, int builtin) {  // Dock::OnTestQuery packing, as in tests\live.cpp
  for (WPARAM i = 0; i < 128; i++) {
    DWORD_PTR r = 0;
    if (!SendMessageTimeoutW(dock, kQ, i, 0, SMTO_ABORTIFHUNG, 1000, &r) || (LRESULT)r == -1) break;
    if (int(r >> 8 & 0xF) == 0 && int(r & 0xFF) == builtin) return int(r >> 16 & 0xFFFF);
  }
  return -1;
}
static HWND FindCalc() {
  HWND h = nullptr;
  while ((h = FindWindowExW(nullptr, h, L"ApplicationFrameWindow", nullptr)) != nullptr) {
    wchar_t t[64] = L""; GetWindowTextW(h, t, 64);
    if (IsWindowVisible(h) && wcsstr(t, L"Calculator")) return h;
  }
  return nullptr;
}
// Real input: only a process that got the last input may bring a window forward, as the Dock does on restore.
// The cursor goes back where it was; injected input counts as input, so the user-back baseline moves with it.
static void Click(HWND dock, int x, int y) {
  RECT dr; GetWindowRect(dock, &dr);
  POINT was; GetCursorPos(&was);
  SetCursorPos(dr.left + x, dr.top + y); Sleep(150);
  INPUT in[2] = {{INPUT_MOUSE}, {INPUT_MOUSE}};
  in[0].mi.dwFlags = MOUSEEVENTF_LEFTDOWN; in[1].mi.dwFlags = MOUSEEVENTF_LEFTUP;
  SendInput(1, &in[0], sizeof(INPUT)); Sleep(60); SendInput(1, &in[1], sizeof(INPUT)); Sleep(60);
  SetCursorPos(was.x, was.y);
  s_input0 = LastInput();
}
static void Front(HWND h) {
  if (GetForegroundWindow() == h) return;
  if (UserBack()) return;
  keybd_event(VK_MENU, 0, 0, 0); SetForegroundWindow(h); keybd_event(VK_MENU, 0, KEYEVENTF_KEYUP, 0);  // foreground-lock nudge
  s_input0 = LastInput();  // that injected Alt counts as input
  Sleep(300);
}

int main() {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  s_input0 = LastInput();
  HWND dock = FindDock();
  Check(dock != nullptr, "dock.found");
  if (!dock) return 1;
  bool hadCalc = FindCalc() != nullptr;
  if (!hadCalc) ShellExecuteW(nullptr, L"open", L"calc.exe", nullptr, nullptr, SW_SHOWNORMAL);
  HWND calc = nullptr;
  for (int i = 0; i < 50 && !(calc = FindCalc()); i++) Sleep(100);
  Check(calc != nullptr, "calc.opened");
  if (!calc) return 1;
  Sleep(1200);  // the Dock's running-app scan picks Calculator up
  RECT dr; GetWindowRect(dock, &dr);
  int x = TileX(dock, 11), y = dr.bottom - dr.top - 40;  // 11 = Calculator in s_apps
  char d[96]; sprintf_s(d, "x=%d y=%d", x, y);
  Check(x > 0, "dock.calculator_tile", d);
  if (x > 0 && !UserBack()) {
    Front(calc);
    Check(GetForegroundWindow() == calc, "calc.in_front");
    Click(dock, x, y);
    Sleep(900);
    Check(IsIconic(calc) != FALSE, "dock.click_front_app_minimizes");
    if (!UserBack()) {
      Click(dock, x, y);
      Sleep(1500);  // genie pours it back out (0.5 s) before it comes forward
      Check(!IsIconic(calc) && IsWindowVisible(calc), "dock.second_click_restores");
      Check(GetForegroundWindow() == calc, "dock.restored_window_in_front");
    }
    if (!UserBack()) {  // Calculator in front again: one more click minimizes, a click with it behind brings it forward
      Click(dock, x, y);
      Sleep(900);
      Check(IsIconic(calc) != FALSE, "dock.minimizes_again");
      ShowWindow(calc, SW_RESTORE); Sleep(600);
      HWND other = GetShellWindow();  // the desktop: Calculator is no longer the front app
      SetForegroundWindow(other); Sleep(300);
      if (GetForegroundWindow() != calc) {
        Click(dock, x, y);
        Sleep(900);
        Check(!IsIconic(calc) && GetForegroundWindow() == calc, "dock.click_when_behind_brings_forward");
      } else printf("SKIP  dock.click_when_behind_brings_forward (could not move focus off Calculator)\n");
    }
  }
  if (UserBack()) printf("STOP  user input detected; remaining checks skipped\n");
  if (!hadCalc) PostMessageW(calc, WM_CLOSE, 0, 0);
  printf("\n%d passed, %d failed\n", pass, fail);
  return fail;
}
