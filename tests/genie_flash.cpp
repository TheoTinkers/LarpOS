// Genie "flash" probe (win-compat, 2026-12-20) against the RUNNING LarpOS. Not part of run-tests.ps1.
// Windows hides a window the moment it minimizes (LarpOS turns the system minimize animation off), so until genie's
// stand-in (a LarpOSGenieHost showing a DWM thumbnail of the window) is on screen, the window has blinked out.
// This measures that gap on its own test window: minimize -> first visible LarpOSGenieHost, in ms and in display refreshes.
// Build with the toolchain env from build.ps1:
//   cl /nologo /std:c++20 /EHsc /O2 /DUNICODE /D_UNICODE tests\genie_flash.cpp /link /SUBSYSTEM:CONSOLE user32.lib gdi32.lib dwmapi.lib
// Run: genie_flash.exe [runs=4] [coldWaitSec=0]   (coldWaitSec>20 lets genie's GPU device go idle first)
#include <windows.h>
#include <dwmapi.h>
#include <tlhelp32.h>
#include <cstdio>
#include <cstdlib>

static DWORD s_larpPid = 0;

static DWORD FindLarp() {
  HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  PROCESSENTRY32W e{sizeof e};
  DWORD pid = 0;
  for (BOOL ok = Process32FirstW(s, &e); ok; ok = Process32NextW(s, &e))
    if (!_wcsicmp(e.szExeFile, L"LarpOS.exe")) { pid = e.th32ProcessID; break; }
  CloseHandle(s);
  return pid;
}

static HWND GenieHost() {
  HWND f = nullptr;
  while ((f = FindWindowExW(nullptr, f, L"LarpOSGenieHost", nullptr)) != nullptr) {
    DWORD pid = 0; GetWindowThreadProcessId(f, &pid); RECT r{}; GetWindowRect(f, &r);
    if (pid == s_larpPid && IsWindowVisible(f) && r.right - r.left > 1) return f;
  }
  return nullptr;
}

static void Pump() { MSG m; while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m); }
static void PumpFor(DWORD ms) { ULONGLONG until = GetTickCount64() + ms; while (GetTickCount64() < until) { Pump(); Sleep(5); } }
static ULONGLONG Refresh() { DWM_TIMING_INFO ti{sizeof ti}; return SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &ti)) ? ti.cRefresh : 0; }

int wmain(int argc, wchar_t** argv) {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  int runs = argc > 1 ? _wtoi(argv[1]) : 4;
  int cold = argc > 2 ? _wtoi(argv[2]) : 0;
  s_larpPid = FindLarp();
  if (!s_larpPid) { printf("LarpOS is not running\n"); return 2; }
  WNDCLASSW wc{};
  wc.lpfnWndProc = DefWindowProcW;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.lpszClassName = L"LarpOSGenieFlashProbe";
  wc.hbrBackground = CreateSolidBrush(RGB(40, 120, 220));
  wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
  RegisterClassW(&wc);
  HWND w = CreateWindowExW(0, wc.lpszClassName, L"genie flash probe", WS_OVERLAPPEDWINDOW, 300, 200, 640, 420, nullptr, nullptr,
                           wc.hInstance, nullptr);
  ShowWindow(w, SW_SHOWNORMAL);
  SetForegroundWindow(w);
  PumpFor(cold > 0 ? cold * 1000 : 800);
  LARGE_INTEGER f; QueryPerformanceFrequency(&f);
  int flashed = 0;
  for (int i = 0; i < runs; i++) {
    LARGE_INTEGER t0, t1;
    ULONGLONG r0 = Refresh();
    QueryPerformanceCounter(&t0);
    ShowWindow(w, SW_MINIMIZE);  // returns with the window already iconic, i.e. gone from the next composed frame
    HWND host = nullptr;
    double ms = -1;
    ULONGLONG r1 = 0;
    for (;;) {
      host = GenieHost();
      QueryPerformanceCounter(&t1);
      ms = (t1.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart;
      if (host || ms > 1000) break;
      Pump();
    }
    r1 = Refresh();
    RECT hr{}; if (host) GetWindowRect(host, &hr);
    int refreshes = int(r1 - r0);
    // More than one 60 Hz refresh with neither the window nor its stand-in on screen is a visible blink. (DWM's refresh
    // counter isn't usable for this: it barely moves while the desktop is idle.)
    if (!host || ms > 16.7) flashed++;
    // Visible genie hosts over time: 2 while the stand-in and the mesh overlap, then 1 (mesh only), then 0.
    int maxHosts = 0, at300 = -1;
    ULONGLONG start = GetTickCount64();
    while (GetTickCount64() - start < 1200) {
      int n = 0;
      for (HWND x = nullptr; (x = FindWindowExW(nullptr, x, L"LarpOSGenieHost", nullptr)) != nullptr;) {
        DWORD pid = 0; GetWindowThreadProcessId(x, &pid); RECT r{}; GetWindowRect(x, &r);
        if (pid == s_larpPid && IsWindowVisible(x) && r.right - r.left > 1) n++;
      }
      if (n > maxHosts) maxHosts = n;
      if (at300 < 0 && GetTickCount64() - start >= 300) at300 = n;
      Pump();
      Sleep(2);
    }
    int left = 0;
    for (HWND x = nullptr; (x = FindWindowExW(nullptr, x, L"LarpOSGenieHost", nullptr)) != nullptr;) {
      DWORD pid = 0; GetWindowThreadProcessId(x, &pid);
      if (pid == s_larpPid && IsWindowVisible(x)) left++;
    }
    if (at300 > 1 || left) flashed++;
    printf("run %d: %s gap_ms=%.1f refreshes=%d host=%ld,%ld %ldx%ld max_hosts=%d hosts@300ms=%d hosts_after=%d\n", i + 1,
           host ? "host" : "NO HOST", ms, refreshes, hr.left, hr.top, hr.right - hr.left, hr.bottom - hr.top, maxHosts, at300, left);
    ShowWindow(w, SW_RESTORE);
    SetForegroundWindow(w);
    PumpFor(900);
  }
  DestroyWindow(w);
  printf("blinked %d of %d\n", flashed, runs);
  return flashed ? 1 : 0;
}
