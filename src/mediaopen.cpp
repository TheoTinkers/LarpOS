// Brings the app behind a media session forward, as clicking the artwork in macOS's Now Playing does (Control
// Center's Now Playing and Notification Center's music widget). The session only names its app by AUMID: a packaged
// app's full ID, or a short one a Win32 app picked ("MSEdge", "Chrome", "Spotify.exe").
#include "common.h"
#include <appmodel.h>
#include <dwmapi.h>
#include <tlhelp32.h>

namespace {

std::wstring Low(std::wstring s) { for (auto& c : s) c = towlower(c); return s; }
std::wstring BaseName(const std::wstring& p) { size_t i = p.find_last_of(L"\\/"); return i == std::wstring::npos ? p : p.substr(i + 1); }

std::wstring ProcessPath(DWORD pid) {
  std::wstring r;
  if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
    wchar_t buf[MAX_PATH * 2]; DWORD n = ARRAYSIZE(buf);
    if (QueryFullProcessImageNameW(p, 0, buf, &n)) r.assign(buf, n);
    CloseHandle(p);
  }
  return r;
}

// Store apps draw inside ApplicationFrameHost; the app's own window is the child from another process.
HWND Hosted(HWND h) {
  if (Low(BaseName(ProcessPath([&] { DWORD p = 0; GetWindowThreadProcessId(h, &p); return p; }()))) != L"applicationframehost.exe") return h;
  struct Ctx { DWORD host; HWND found; } c{0, nullptr};
  GetWindowThreadProcessId(h, &c.host);
  EnumChildWindows(h, [](HWND ch, LPARAM lp) -> BOOL {
    auto* c = (Ctx*)lp; DWORD p = 0; GetWindowThreadProcessId(ch, &p);
    if (p != c->host) { c->found = ch; return FALSE; }
    return TRUE;
  }, (LPARAM)&c);
  return c.found;  // null: a suspended app's empty frame
}

DWORD PidOf(HWND h) { DWORD p = 0; GetWindowThreadProcessId(h, &p); return p; }

// The window's own AUMID (what the taskbar groups by), else its packaged process's. Same rule as the Dock.
std::wstring WindowAumid(HWND h, HWND app) {
  static const PROPERTYKEY kAumid = {{0x9F4C2855, 0x9F79, 0x4B39, {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}}, 5};
  std::wstring r;
  IPropertyStore* ps = nullptr;
  if (SUCCEEDED(SHGetPropertyStoreForWindow(h, IID_PPV_ARGS(&ps)))) {
    PROPVARIANT pv; PropVariantInit(&pv);
    if (SUCCEEDED(ps->GetValue(kAumid, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) r = pv.pwszVal;
    PropVariantClear(&pv);
    ps->Release();
  }
  if (r.empty()) {
    if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, PidOf(app))) {
      wchar_t id[APPLICATION_USER_MODEL_ID_MAX_LENGTH]; UINT32 n = ARRAYSIZE(id);
      if (GetApplicationUserModelId(p, &n, id) == ERROR_SUCCESS) r = id;
      CloseHandle(p);
    }
  }
  return Low(r);
}

// The exe a short Win32 AUMID stands for; empty for a packaged app ("Publisher.App_hash!App"), which matches by AUMID.
std::wstring ExeFor(const std::wstring& id) {
  if (id.find(L'!') != std::wstring::npos) return L"";
  if (id == L"msedge" || id.starts_with(L"msedge.")) return L"msedge.exe";  // profiles: "MSEdge.UserData.Profile 1"
  if (id == L"chrome" || id.starts_with(L"chrome.")) return L"chrome.exe";
  std::wstring b = BaseName(id);  // "Spotify.exe", or a known-folder path "{GUID}\VideoLAN\VLC\vlc.exe"
  return b.ends_with(L".exe") ? b : L"";
}
bool IsBrowser(const std::wstring& exe) {
  return exe == L"msedge.exe" || exe == L"chrome.exe" || exe == L"firefox.exe" || exe == L"brave.exe" || exe == L"opera.exe";
}

struct Find {
  std::wstring id, exe, title;  // lower-case
  HWND best = nullptr;
  int score = 0;
};

// Higher is better: title holds the playing track (the browser window whose tab plays), then an exact AUMID match,
// then the exe; a window on another virtual desktop ranks last. Ties keep the higher one in the Z-order.
int Score(const Find& f, HWND h) {
  LONG ex = GetWindowLongW(h, GWL_EXSTYLE);
  if (!IsWindowVisible(h) || GetWindow(h, GW_OWNER) || (!(ex & WS_EX_APPWINDOW) && (ex & WS_EX_TOOLWINDOW))) return 0;
  if (PidOf(h) == GetCurrentProcessId() || GetPropW(h, L"ITaskList_Deleted")) return 0;
  wchar_t t[512]; int tn = GetWindowTextW(h, t, ARRAYSIZE(t));
  if (tn <= 0) return 0;
  HWND app = Hosted(h);
  if (!app) return 0;
  std::wstring aumid = WindowAumid(h, app);
  int s = 0;
  if (aumid == f.id) s = 4;
  else if (!f.exe.empty() && Low(BaseName(ProcessPath(PidOf(app)))) == f.exe) s = 2;
  else if (f.exe.empty() && !aumid.empty() && aumid.starts_with(f.id + L".")) s = 2;
  if (!s) return 0;
  if (f.title.size() >= 2 && Low(t).find(f.title) != std::wstring::npos) s += 8;
  BOOL ck = FALSE; DwmGetWindowAttribute(h, DWMWA_CLOAKED, &ck, sizeof(ck));
  if (!ck) s += 1;  // cloaked: another virtual desktop (activating it switches there), or a suspended app
  return s;
}

// True when h runs above LarpOS's integrity level (an elevated app): UIPI drops our restore and refuses foreground.
bool AboveUs(HWND h) {
  auto level = [](HANDLE proc) -> DWORD {
    DWORD rid = 0; HANDLE tok = nullptr;
    if (!OpenProcessToken(proc, TOKEN_QUERY, &tok)) return MAXDWORD;  // can't even look: treat as above us
    BYTE buf[64]; DWORD n = 0;
    if (GetTokenInformation(tok, TokenIntegrityLevel, buf, sizeof(buf), &n)) {
      PSID sid = ((TOKEN_MANDATORY_LABEL*)buf)->Label.Sid;
      rid = *GetSidSubAuthority(sid, *GetSidSubAuthorityCount(sid) - 1);
    }
    CloseHandle(tok);
    return rid;
  };
  HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, PidOf(h));
  if (!p) return true;
  DWORD theirs = level(p), ours = level(GetCurrentProcess());
  CloseHandle(p);
  return theirs > ours;
}

void Foreground(HWND h) {
  HWND t = GetLastActivePopup(h);  // the app's open dialog, if it has one
  if (!t || !IsWindowVisible(t)) t = h;
  if (SetForegroundWindow(t)) return;
  // Refused: join the foreground thread's input queue for one call, as the Dock and Spotlight do.
  DWORD fgT = GetWindowThreadProcessId(GetForegroundWindow(), nullptr), me = GetCurrentThreadId();
  if (fgT && fgT != me && AttachThreadInput(me, fgT, TRUE)) { SetForegroundWindow(t); AttachThreadInput(me, fgT, FALSE); }
}

bool Open(const std::wstring& target) {
  SHELLEXECUTEINFOW sei{sizeof(sei)};
  sei.fMask = SEE_MASK_FLAG_NO_UI;  // no "Windows can't find" dialog over the shell
  sei.lpVerb = L"open";
  sei.lpFile = target.c_str();
  sei.nShow = SW_SHOWNORMAL;
  return ShellExecuteExW(&sei) != FALSE;
}

// A running process's exe, for Win32 apps whose AUMID isn't in the Applications folder (Spotify reports
// "Spotify.exe"). Starting it again makes a single-instance app show its window (Spotify hidden in the tray).
std::wstring RunningExePath(const std::wstring& exe) {
  std::wstring r;
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) return r;
  PROCESSENTRY32W pe{sizeof(pe)};
  for (BOOL ok = Process32FirstW(snap, &pe); ok && r.empty(); ok = Process32NextW(snap, &pe))
    if (Low(pe.szExeFile) == exe) r = ProcessPath(pe.th32ProcessID);
  CloseHandle(snap);
  return r;
}

}  // namespace

// The window MediaOpenSource would bring forward; null when the app has none. Split out so tests can check the pick
// without taking the foreground.
HWND MediaSourceWindow(const std::wstring& aumid, const std::wstring& title) {
  Find f{Low(aumid), ExeFor(Low(aumid)), Low(title)};
  if (f.id.empty()) return nullptr;
  EnumWindows([](HWND h, LPARAM lp) -> BOOL {  // top of the Z-order first
    auto* f = (Find*)lp;
    int s = Score(*f, h);
    if (s > f->score) { f->score = s; f->best = h; }
    return TRUE;
  }, (LPARAM)&f);
  return f.best;
}

bool MediaOpenSource(const std::wstring& aumid, const std::wstring& title) {
  if (aumid.empty()) return false;
  if (HWND h = MediaSourceWindow(aumid, title)) {
    if (AboveUs(h)) return false;
    if (IsIconic(h)) {
      if (GenieRestore(h)) return true;  // pours out of its Dock icon, then comes forward (as a Dock click does)
      // No Dock icon to pour from: SC_RESTORE so the app sees a normal restore, then take the foreground while the
      // click still grants it.
      if (!PostMessageW(h, WM_SYSCOMMAND, SC_RESTORE, 0)) return false;
    }
    Foreground(h);
    return true;
  }
  // No window: start it. A browser only gets here with no window at all, so this never adds a second one.
  std::wstring id = Low(aumid), exe = ExeFor(id), apps = L"shell:AppsFolder\\" + aumid;
  IShellItem* item = nullptr;
  bool listed = SUCCEEDED(SHCreateItemFromParsingName(apps.c_str(), nullptr, IID_PPV_ARGS(&item)));
  if (item) item->Release();
  if (listed && Open(apps)) return true;
  if (!exe.empty() && !IsBrowser(exe)) {
    std::wstring path = RunningExePath(exe);
    if (!path.empty() && Open(path)) return true;
  }
  return false;
}
