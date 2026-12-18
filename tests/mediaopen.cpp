// Checks which window MediaOpenSource (src\mediaopen.cpp) would bring forward for each live media session, without
// activating anything, so it is safe while Theo works. Also checks the elevation test against this process.
//   mediaopen.exe            list sessions, the picked window and whether it's minimized
// Build alone with tests\run-tests.ps1's flags and libs: it #includes src\mediaopen.cpp and stubs GenieRestore.
#include "../src/mediaopen.cpp"  // for the unnamed-namespace helpers
#include <cstdio>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Media.Control.h>

bool GenieRestore(HWND) { return false; }  // never called here; satisfies mediaopen.cpp's reference

using namespace winrt::Windows::Media::Control;
static int s_fail = 0;
static void Check(bool ok, const char* name) { printf("%s %s\n", ok ? "PASS" : "FAIL", name); if (!ok) s_fail++; }

int wmain() {
  winrt::init_apartment(winrt::apartment_type::single_threaded);
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  auto mgr = GlobalSystemMediaTransportControlsSessionManager::RequestAsync().get();
  int sessions = 0;
  for (auto s : mgr.GetSessions()) {
    sessions++;
    std::wstring id = s.SourceAppUserModelId().c_str(), title;
    try { title = s.TryGetMediaPropertiesAsync().get().Title().c_str(); } catch (...) {}
    HWND h = MediaSourceWindow(id, title);
    wchar_t t[256] = L""; if (h) GetWindowTextW(h, t, 256);
    DWORD pid = 0; if (h) GetWindowThreadProcessId(h, &pid);
    wprintf(L"session %ls  track \"%ls\"\n  -> hwnd %p pid %lu iconic %d title \"%ls\"\n", id.c_str(), title.c_str(), h, pid,
            h ? (int)IsIconic(h) : 0, t);
    Check(h != nullptr, "session has a window to bring forward");
  }
  wprintf(L"%d session(s)\n", sessions);
  // Selection rules on synthetic IDs.
  Check(MediaSourceWindow(L"", L"") == nullptr, "empty id picks nothing");
  Check(MediaSourceWindow(L"NoSuch.App_0000000000000!App", L"") == nullptr, "unknown packaged id picks nothing");
  if (HWND e = MediaSourceWindow(L"MSEdge", L"")) {
    wchar_t p[MAX_PATH]; DWORD n = MAX_PATH, pid = 0; GetWindowThreadProcessId(e, &pid);
    HANDLE ph = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    bool edge = ph && QueryFullProcessImageNameW(ph, 0, p, &n) && std::wstring(p).ends_with(L"msedge.exe");
    if (ph) CloseHandle(ph);
    Check(edge, "MSEdge picks an msedge.exe window");
  }
  Check(!AboveUs(FindWindowW(L"Shell_TrayWnd", nullptr)), "Explorer (same integrity) is not above us");
  if (HWND e = MediaSourceWindow(L"MSEdge", L"")) Check(!AboveUs(e), "Edge (same integrity) is not above us");
  return s_fail;
}
