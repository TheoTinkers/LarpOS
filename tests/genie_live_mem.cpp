// Live genie memory probe (optimizer): minimizes a titled test window N times so the running LarpOS plays genie on it,
// sampling LarpOS's private bytes and GPU memory (PDH) after 1, after N, and 25 s after the last one.
// Only runs while the user has been idle >= 8 s. "genie_live_mem.exe 10 nomin" opens and closes the windows without
// minimizing (control). Build: cl /nologo /O2 /EHsc /DUNICODE /D_UNICODE genie_live_mem.cpp
#include <windows.h>
#include <psapi.h>
#include <pdh.h>
#include <tlhelp32.h>
#include <cstdio>
#include <string>
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "pdh.lib")
#pragma comment(lib, "psapi.lib")
DWORD IdleMs() { LASTINPUTINFO l{sizeof l}; GetLastInputInfo(&l); return GetTickCount() - l.dwTime; }
void PumpMs(int ms) { ULONGLONG e = GetTickCount64() + ms; MSG m; while (GetTickCount64() < e) { while (PeekMessageW(&m, 0, 0, 0, PM_REMOVE)) DispatchMessageW(&m); Sleep(5); } }
DWORD Pid() {
  HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0); PROCESSENTRY32W e{sizeof e}; DWORD pid = 0;
  for (BOOL ok = Process32FirstW(s, &e); ok; ok = Process32NextW(s, &e)) if (!_wcsicmp(e.szExeFile, L"LarpOS.exe")) pid = e.th32ProcessID;
  CloseHandle(s); return pid;
}
double Gpu(DWORD pid, const wchar_t* what) {
  PDH_HQUERY q; PdhOpenQueryW(nullptr, 0, &q); PDH_HCOUNTER c;
  std::wstring p = L"\\GPU Process Memory(pid_" + std::to_wstring(pid) + L"*)\\" + what;
  PdhAddEnglishCounterW(q, p.c_str(), 0, &c); PdhCollectQueryData(q);
  DWORD sz = 0, n = 0; PdhGetFormattedCounterArrayW(c, PDH_FMT_DOUBLE, &sz, &n, nullptr);
  std::string buf(sz, 0); double sum = 0;
  if (PdhGetFormattedCounterArrayW(c, PDH_FMT_DOUBLE, &sz, &n, (PPDH_FMT_COUNTERVALUE_ITEM_W)buf.data()) == ERROR_SUCCESS)
    for (DWORD i = 0; i < n; i++) sum += ((PPDH_FMT_COUNTERVALUE_ITEM_W)buf.data())[i].FmtValue.doubleValue;
  PdhCloseQuery(q); return sum / 1048576.0;
}
void Mem(DWORD pid, const char* stage) {
  HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  PROCESS_MEMORY_COUNTERS_EX pm{}; pm.cb = sizeof pm; GetProcessMemoryInfo(h, (PROCESS_MEMORY_COUNTERS*)&pm, sizeof pm); CloseHandle(h);
  printf("%-24s private %6.1f MB  gpu-dedicated %6.1f MB  gpu-shared %6.1f MB\n", stage, pm.PrivateUsage / 1048576.0,
         Gpu(pid, L"Dedicated Usage"), Gpu(pid, L"Shared Usage"));
  fflush(stdout);
}
LRESULT CALLBACK WP(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (m == WM_PAINT) { PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps); RECT r; GetClientRect(h, &r); HBRUSH b = CreateSolidBrush(RGB(70, 110, 170)); FillRect(dc, &r, b); DeleteObject(b); EndPaint(h, &ps); return 0; }
  return DefWindowProcW(h, m, w, l);
}
int main(int argc, char** argv) {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  int n = argc > 1 ? atoi(argv[1]) : 10; bool nomin = argc > 2;
  DWORD pid = Pid(); if (!pid) { printf("LarpOS not running\n"); return 1; }
  printf("LarpOS pid %lu\n", pid);
  WNDCLASSW wc{}; wc.lpfnWndProc = WP; wc.hInstance = GetModuleHandleW(0); wc.lpszClassName = L"OptimizerProbeWnd"; wc.hCursor = LoadCursor(0, IDC_ARROW); RegisterClassW(&wc);
  Mem(pid, "idle before");
  for (int i = 0; i < n; i++) {
    ULONGLONG until = GetTickCount64() + 900000;
    while (IdleMs() < 8000) { if (GetTickCount64() > until) { printf("abort: user never idle\n"); return 2; } Sleep(500); }
    int w = i % 2 ? 600 : 1400, hgt = i % 2 ? 400 : 820;
    HWND h = CreateWindowExW(0, L"OptimizerProbeWnd", L"LarpOS optimizer probe", WS_OVERLAPPEDWINDOW, 160, 90, w, hgt, 0, 0, wc.hInstance, 0);
    ShowWindow(h, SW_SHOWNOACTIVATE); UpdateWindow(h); PumpMs(500);
    if (!nomin) ShowWindow(h, SW_SHOWMINNOACTIVE); PumpMs(1200);
    DestroyWindow(h); PumpMs(300);
    if (i == 0) Mem(pid, "after 1 minimize");
  }
  Mem(pid, "after all minimizes");
  PumpMs(25000);
  Mem(pid, "25 s after last");
  return 0;
}


