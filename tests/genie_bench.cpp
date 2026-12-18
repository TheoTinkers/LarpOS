// Genie bench: plays src\genie.cpp's GPU animation (minimize and restore, 600x400 and 1500x860) on its own untitled
// windows, which the running shell ignores, and appends one stats line per run to %LARPOS_GENIE_STATS%. Stops if the
// user touches input. Restore cases bring the test window to the front. Build: from tests\, with build.ps1's
// INCLUDE/LIB set: cl /nologo /std:c++20 /EHsc /O2 /MT /DUNICODE /D_UNICODE /utf-8 genie_bench.cpp; run: genie_bench.exe [reps] [up]
#include "..\src\genie.cpp"
#include <cstdio>
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "windowsapp.lib")
#pragma comment(lib, "d2d1.lib")
HINSTANCE g_inst;
bool g_snapshot = false;
HWND DockWindow() { return FindWindowW(L"LarpOSSurface", nullptr) ? nullptr : nullptr; }
// "up": the icon where the Dock sits on Theo's HP (above the laptop), so laptop windows funnel up across displays.
RECT g_icon{1331, 1014, 1331 + 48, 1014 + 48};
bool DockIconRectFor(HWND, RECT* r) { *r = g_icon; return true; }

LRESULT CALLBACK WP(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (m == WM_PAINT) {
    PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps); RECT r; GetClientRect(h, &r);
    HBRUSH b = CreateSolidBrush(RGB(255, 0, 255)); FillRect(dc, &r, b); DeleteObject(b);
    r.top = r.bottom / 2; b = CreateSolidBrush(RGB(0, 200, 0)); FillRect(dc, &r, b); DeleteObject(b);
    EndPaint(h, &ps); return 0;
  }
  return DefWindowProcW(h, m, w, l);
}
void PumpMs(int ms) { DWORD e = GetTickCount() + ms; MSG m; while ((int)(e - GetTickCount()) > 0) { while (PeekMessageW(&m, 0, 0, 0, PM_REMOVE)) DispatchMessageW(&m); Sleep(5); } }
DWORD IdleMs() { LASTINPUTINFO l{sizeof l}; GetLastInputInfo(&l); return GetTickCount() - l.dwTime; }

int main(int argc, char** argv) {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  g_inst = GetModuleHandleW(0);
  WNDCLASSW wc{}; wc.lpfnWndProc = WP; wc.hInstance = g_inst; wc.lpszClassName = L"GenieHarnessWnd"; RegisterClassW(&wc);
  WNDCLASSEXW hc{sizeof hc};
  hc.lpfnWndProc = [](HWND h, UINT m, WPARAM wp, LPARAM lp) -> LRESULT { return m == WM_NCHITTEST ? HTTRANSPARENT : DefWindowProcW(h, m, wp, lp); };
  hc.hInstance = g_inst; hc.lpszClassName = kHostClass; RegisterClassExW(&hc);
  s_on = true;
  { std::thread([] { winrt::init_apartment(winrt::apartment_type::multi_threaded); GetGpu(); }).join(); }
  int reps = argc > 1 ? atoi(argv[1]) : 1;
  if (argc > 2 && !strcmp(argv[2], "up")) g_icon = {1331, -62, 1331 + 48, -14};
  struct { int x, y, w, h; } cases[] = {{300, 200, 600, 400}, {150, 80, 1500, 860}};
  for (int rep = 0; rep < reps; rep++)
    for (auto& c : cases)
      for (int restore = 0; restore < 2; restore++) {
        if (IdleMs() < 2000) { printf("abort: user active\n"); return 2; }
        HWND w = CreateWindowExW(0, L"GenieHarnessWnd", L"", WS_OVERLAPPEDWINDOW, c.x, c.y, c.w, c.h, 0, 0, g_inst, 0);
        ShowWindow(w, SW_SHOWNOACTIVATE); UpdateWindow(w); PumpMs(400);
        ShowWindow(w, SW_SHOWMINNOACTIVE); PumpMs(restore ? 300 : 5);
        Job j{w, {}, {}, restore != 0, 0.5f};
        FrameOf(w, &j.frame); DockIconRectFor(w, &j.icon);
        LARGE_INTEGER q; QueryPerformanceCounter(&q); j.queued = q.QuadPart;
        s_running++;
        { std::lock_guard<std::mutex> l(s_mx); s_busy.insert(w); }
        std::thread t(Play, j);
        while (s_running > 0) PumpMs(10);
        t.join();
        PumpMs(200);
        DestroyWindow(w);
      }
  return 0;
}
