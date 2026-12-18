// Scratch memory bench for src\genie.cpp (optimizer). Stages: idle, device warmed, after 1 and 10 minimizes, and
// (when the source has it) after the idle release. Animations only run while the user has been idle >= 8 s.
#include "..\src\genie.cpp"
#define GENIE_IDLE_RELEASE_MS kGpuIdleMs
#include <cstdio>
#include <psapi.h>
#include <dxgi1_4.h>
#include <pdh.h>
#pragma comment(lib, "pdh.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "windowsapp.lib")
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "psapi.lib")
HINSTANCE g_inst;
bool g_snapshot = false;
HWND DockWindow() { return nullptr; }
bool DockIconRectFor(HWND, RECT* r) { *r = {1331, 1014, 1331 + 48, 1014 + 48}; return true; }

LRESULT CALLBACK WP(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (m == WM_PAINT) {
    PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps); RECT r; GetClientRect(h, &r);
    HBRUSH b = CreateSolidBrush(RGB(60, 90, 160)); FillRect(dc, &r, b); DeleteObject(b);
    EndPaint(h, &ps); return 0;
  }
  return DefWindowProcW(h, m, w, l);
}
void PumpMs(int ms) { ULONGLONG e = GetTickCount64() + ms; MSG m; while (GetTickCount64() < e) { while (PeekMessageW(&m, 0, 0, 0, PM_REMOVE)) DispatchMessageW(&m); Sleep(5); } }
DWORD IdleMs() { LASTINPUTINFO l{sizeof l}; GetLastInputInfo(&l); return GetTickCount() - l.dwTime; }

com_ptr<IDXGIAdapter3> s_ad;
double Pdh(const wchar_t* what) {
  PDH_HQUERY q; PdhOpenQueryW(nullptr, 0, &q); PDH_HCOUNTER c;
  std::wstring p = L"\\GPU Process Memory(pid_" + std::to_wstring(GetCurrentProcessId()) + L"*)\\" + what;
  PdhAddEnglishCounterW(q, p.c_str(), 0, &c); PdhCollectQueryData(q);
  DWORD sz = 0, n = 0; PdhGetFormattedCounterArrayW(c, PDH_FMT_DOUBLE, &sz, &n, nullptr);
  std::string buf(sz, 0); double sum = 0;
  if (PdhGetFormattedCounterArrayW(c, PDH_FMT_DOUBLE, &sz, &n, (PPDH_FMT_COUNTERVALUE_ITEM_W)buf.data()) == ERROR_SUCCESS)
    for (DWORD i = 0; i < n; i++) sum += ((PPDH_FMT_COUNTERVALUE_ITEM_W)buf.data())[i].FmtValue.doubleValue;
  PdhCloseQuery(q); return sum / 1048576.0;
}
void Mem(const char* stage) {
  PROCESS_MEMORY_COUNTERS_EX pm{}; pm.cb = sizeof pm;
  GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm, sizeof pm);
  DXGI_QUERY_VIDEO_MEMORY_INFO lo{}, nl{};
  s_ad->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &lo);
  s_ad->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &nl);
  printf("%-22s private %7.1f MB  gpu-local %7.1f MB  gpu-shared %7.1f MB  pdh-ded %6.1f pdh-shared %6.1f\n", stage, pm.PrivateUsage / 1048576.0,
         lo.CurrentUsage / 1048576.0, nl.CurrentUsage / 1048576.0, Pdh(L"Dedicated Usage"), Pdh(L"Shared Usage"));
  fflush(stdout);
}

bool WaitIdle(int ms, int giveUpS) {
  ULONGLONG until = GetTickCount64() + giveUpS * 1000ull;
  while (IdleMs() < (DWORD)ms) { if (GetTickCount64() > until) return false; PumpMs(500); }
  return true;
}

bool Anim(int w_, int h_) {
  if (IdleMs() < 3000) return false;
  HWND w = CreateWindowExW(0, L"GenieMemWnd", L"", WS_OVERLAPPEDWINDOW, 150, 80, w_, h_, 0, 0, g_inst, 0);
  ShowWindow(w, SW_SHOWNOACTIVATE); UpdateWindow(w); PumpMs(300);
  ShowWindow(w, SW_SHOWMINNOACTIVE); PumpMs(5);
  Job j{w, {}, {}, false, 0.5f};
  FrameOf(w, &j.frame); DockIconRectFor(w, &j.icon);
  LARGE_INTEGER q; QueryPerformanceCounter(&q); j.queued = q.QuadPart;
  s_running++;
  { std::lock_guard<std::mutex> l(s_mx); s_busy.insert(w); }
  std::thread t(Play, j);
  while (s_running > 0) PumpMs(10);
  t.join();
  DestroyWindow(w);
  PumpMs(300);
  return true;
}

int main(int argc, char** argv) {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  g_inst = GetModuleHandleW(0);
  WNDCLASSW wc{}; wc.lpfnWndProc = WP; wc.hInstance = g_inst; wc.lpszClassName = L"GenieMemWnd"; RegisterClassW(&wc);
  WNDCLASSEXW hc{sizeof hc};
  hc.lpfnWndProc = [](HWND h, UINT m, WPARAM wp, LPARAM lp) -> LRESULT { return m == WM_NCHITTEST ? HTTRANSPARENT : DefWindowProcW(h, m, wp, lp); };
  hc.hInstance = g_inst; hc.lpszClassName = kHostClass; RegisterClassExW(&hc);
  com_ptr<IDXGIFactory4> f; CreateDXGIFactory2(0, IID_PPV_ARGS(f.put()));
  com_ptr<IDXGIAdapter1> a1; f->EnumAdapters1(0, a1.put()); s_ad = a1.as<IDXGIAdapter3>();
  DXGI_ADAPTER_DESC1 ad; a1->GetDesc1(&ad); printf("adapter: %ls\n", ad.Description);
  winrt::init_apartment(winrt::apartment_type::multi_threaded);
  s_on = true;
  PumpMs(500);
  Mem("start (no device)");
  LARGE_INTEGER fq, t0, t1; QueryPerformanceFrequency(&fq);
  QueryPerformanceCounter(&t0);
  { std::thread([] { winrt::init_apartment(winrt::apartment_type::multi_threaded); GetGpu(); }).join(); }
  QueryPerformanceCounter(&t1);
  printf("device warm-up took %.1f ms\n", (t1.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart);
  PumpMs(500);
  Mem("device warmed");
  int n = argc > 1 ? atoi(argv[1]) : 10;
  if (!WaitIdle(8000, 900)) { printf("abort: user never idle\n"); return 2; }
  if (!Anim(1500, 860)) { printf("abort: user active\n"); return 2; }
  Mem("after 1 minimize");
  for (int i = 1; i < n; i++) {
    if (!Anim(i % 2 ? 600 : 1500, i % 2 ? 400 : 860)) { if (!WaitIdle(8000, 600) || !Anim(1500, 860)) { printf("abort: user active\n"); return 2; } }
  }
  Mem("after 10 minimizes");
  PumpMs(2000);
  Mem("idle 2 s later");
#ifdef GENIE_IDLE_RELEASE_MS
  PumpMs(GENIE_IDLE_RELEASE_MS + 1000);
  Mem("after idle release");
  if (WaitIdle(8000, 600) && Anim(1500, 860)) Mem("1 minimize after release");
  PumpMs(GENIE_IDLE_RELEASE_MS + 1000);
  Mem("released again");
  for (int b = 0; b < 3; b++) {
    for (int i = 0; i < 5; i++) if (!WaitIdle(8000, 600) || !Anim(i % 2 ? 600 : 1500, i % 2 ? 400 : 860)) { printf("abort\n"); return 2; }
    Mem("burst of 5 done");
    PumpMs(GENIE_IDLE_RELEASE_MS + 1500);
    Mem("released");
  }
#endif
  return 0;
}


