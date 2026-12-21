#include "common.h"
#include <psapi.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <map>
#include <powrprof.h>
#include <timeapi.h>
#include <commoncontrols.h>
#include <wlanapi.h>
#include <dwmapi.h>
#include <appmodel.h>
#include <thread>
#include <mutex>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Devices.Radios.h>
#include <winrt/Windows.Networking.Connectivity.h>
#pragma comment(lib, "wlanapi.lib")
#include <shellscalingapi.h>
#pragma comment(lib, "shcore.lib")
extern ID2D1DCRenderTarget* g_dcrt;

static const float MBH = 26.f;  // Tahoe menu bar height (pt)
float MenuBarHeight() { return MBH; }
static void ToggleStatusMenu(int kind, float anchorX);  // Wi-Fi (0) / Battery (1) / Bluetooth (2) menus, defined after Control Center
static bool InAnyBar(POINT p);                          // over any display's menu bar (device pixels)
static RectF s_popBar{};  // menu bar (its DIPs) that opened Control Center or a status menu; empty = the main display's
static float s_popScale = 0;  // that bar's dpiScale: the popups under it lay out in the same DIPs
static RectF PopBar() { return s_popBar.right > s_popBar.left ? s_popBar : RF(0, 0, G.sw(), MBH); }
static float PopScale() { return s_popBar.right > s_popBar.left ? s_popScale : 0; }
static RectF MonitorDipsAt(float px, float py, float sc) {  // the monitor under a point, both in DIPs at scale sc
  MONITORINFO mi{sizeof(mi)};
  POINT p{LONG(std::lround(px * sc)), LONG(std::lround(py * sc))};
  if (!GetMonitorInfoW(MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST), &mi) || g_snapshot) return RF(0, 0, G.screenW / sc, G.screenH / sc);
  return RF(mi.rcMonitor.left / sc, mi.rcMonitor.top / sc, mi.rcMonitor.right / sc, mi.rcMonitor.bottom / sc);
}
static void OpenCcDetail(int kind);                     // Control Center's Wi-Fi / Bluetooth row: that menu in Control Center's place
static void CcWifiInfo(bool* on, std::wstring* network);
static void SetWifiRadio(bool on);
static void ConfirmPower(bool restart);  // Restart… / Shut Down… alert, defined after About
bool StatusMenuOpen();
void CloseStatusMenu();
static void CloseNotificationCenter();  // slides Notification Center away; defined after About

void Launch(const std::wstring& target, const std::wstring& args) {
  ShellExecuteW(nullptr, L"open", target.c_str(), args.empty() ? nullptr : args.c_str(), nullptr, SW_SHOWNORMAL);
}

static std::wstring ExeOf(HWND h) {
  DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
  HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!p) return L"";
  wchar_t buf[MAX_PATH]; DWORD n = MAX_PATH;
  std::wstring r = QueryFullProcessImageNameW(p, 0, buf, &n) ? buf : L"";
  CloseHandle(p);
  return r;
}
static std::wstring Lower(std::wstring s) { for (auto& c : s) c = towlower(c); return s; }
static std::wstring ExeDisplayName(const std::wstring& exe);  // FileDescription, else the file name

std::wstring ActiveAppName() {
  HWND fg = GetForegroundWindow();
  if (!fg) return L"Finder";
  DWORD pid = 0; GetWindowThreadProcessId(fg, &pid);
  if (pid == GetCurrentProcessId()) return L"Finder";
  std::wstring exe = ExeOf(fg);
  std::wstring low = Lower(exe);
  if (low.empty() || low.ends_with(L"\\explorer.exe")) return L"Finder";
  if (low.ends_with(L"applicationframehost.exe")) {
    wchar_t t[128]; GetWindowTextW(fg, t, 128);
    std::wstring s = t; auto d = s.rfind(L" - ");
    return d != std::wstring::npos ? s.substr(d + 3) : (s.empty() ? L"App" : s);
  }
  return ExeDisplayName(exe);
}
static std::wstring ExeDisplayName(const std::wstring& exe) {
  DWORD hnd; DWORD sz = GetFileVersionInfoSizeW(exe.c_str(), &hnd);
  if (sz) {
    std::vector<BYTE> data(sz);
    if (GetFileVersionInfoW(exe.c_str(), 0, sz, data.data())) {
      struct LC { WORD l, c; } *lc; UINT len;
      if (VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation", (void**)&lc, &len) && len) {
        wchar_t q[128]; wchar_t* v; UINT vl;
        swprintf_s(q, L"\\StringFileInfo\\%04x%04x\\FileDescription", lc->l, lc->c);
        if (VerQueryValueW(data.data(), q, (void**)&v, &vl) && vl > 1) {
          std::wstring s = v;
          if (s.size() < 28) return s;
        }
      }
    }
  }
  std::wstring name = exe.substr(exe.find_last_of(L'\\') + 1);
  name = name.substr(0, name.find_last_of(L'.'));
  if (!name.empty()) name[0] = towupper(name[0]);
  return name;
}

// ---------- App catalogue ----------
struct App { Icon icon; const wchar_t* name; const wchar_t* target; const wchar_t* fallback; std::vector<std::wstring> match; };
static std::vector<App> s_apps = {
    {Icon::Finder, L"Finder", L"", L"", {L"explorer.exe"}},
    {Icon::Apps, L"Apps", L"", L"", {}},
    {Icon::Browser, L"Safari", L"microsoft-edge:", L"https://www.bing.com", {L"msedge.exe"}},
    {Icon::Messages, L"Messages", L"msteams:", L"https://teams.microsoft.com", {L"ms-teams.exe"}},
    {Icon::Mail, L"Mail", L"outlookmail:", L"https://outlook.office.com/mail", {L"olk.exe", L"outlook.exe"}},
    {Icon::Maps, L"Maps", L"https://www.bing.com/maps", L"", {}},
    {Icon::Photos, L"Photos", L"ms-photos:", L"", {L"photos.exe", L"#Photos"}},
    {Icon::Calendar, L"Calendar", L"outlookcal:", L"https://outlook.office.com/calendar", {}},
    {Icon::Reminders, L"Reminders", L"ms-todo:", L"https://to-do.office.com", {L"#Microsoft To Do"}},
    {Icon::Notes, L"Notes", L"notepad.exe", L"", {L"notepad.exe"}},
    {Icon::Music, L"Music", L"mswindowsmusic:", L"", {L"microsoft.media.player.exe", L"#Media Player"}},
    {Icon::Calculator, L"Calculator", L"calc.exe", L"", {L"calculatorapp.exe", L"#Calculator"}},
    {Icon::Terminal, L"Terminal", L"wt.exe", L"cmd.exe", {L"windowsterminal.exe"}},
    {Icon::Store, L"App Store", L"ms-windows-store:", L"", {L"winstore.app.exe", L"#Microsoft Store"}},
    {Icon::Settings, L"System Settings", L"ms-settings:", L"", {L"systemsettings.exe", L"#Settings"}},
};
static std::map<int, bool> s_running;

void LaunchApp(Icon ic) {
  for (auto& a : s_apps) {
    if (a.icon != ic) continue;
    if (ic == Icon::Finder) { OpenFinder(); return; }
    if (ic == Icon::Apps) { ToggleSpotlightApps(); return; }
    if ((INT_PTR)ShellExecuteW(nullptr, L"open", a.target, nullptr, nullptr, SW_SHOWNORMAL) <= 32 && *a.fallback)
      Launch(a.fallback);
    return;
  }
  if (ic == Icon::Trash) Launch(L"shell:RecycleBinFolder");
}

// Store apps draw inside ApplicationFrameHost; the hosted app's window is the child from another process.
static HWND HostedAppWindow(HWND h) {
  if (!Lower(ExeOf(h)).ends_with(L"\\applicationframehost.exe")) return h;
  struct Ctx { DWORD host; HWND found; } c{0, nullptr};
  GetWindowThreadProcessId(h, &c.host);
  EnumChildWindows(h, [](HWND ch, LPARAM lp) -> BOOL {
    auto* c = (Ctx*)lp; DWORD p = 0; GetWindowThreadProcessId(ch, &p);
    if (p != c->host) { c->found = ch; return FALSE; }
    return TRUE;
  }, (LPARAM)&c);
  return c.found ? c.found : h;
}
static std::wstring AppExeOf(HWND h) { return ExeOf(HostedAppWindow(h)); }
// AppUserModelID of a window: its own (as the taskbar groups by), else its packaged process's. Compare lower-cased.
static std::wstring WindowAumid(HWND h) {
  static const PROPERTYKEY kAumid = {{0x9F4C2855, 0x9F79, 0x4B39, {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}}, 5};
  std::wstring r;
  Com<IPropertyStore> ps;
  if (SUCCEEDED(SHGetPropertyStoreForWindow(h, IID_PPV_ARGS(&ps)))) {
    PROPVARIANT pv; PropVariantInit(&pv);
    if (SUCCEEDED(ps->GetValue(kAumid, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) r = pv.pwszVal;
    PropVariantClear(&pv);
  }
  if (r.empty()) {
    DWORD pid = 0; GetWindowThreadProcessId(HostedAppWindow(h), &pid);
    if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
      wchar_t id[APPLICATION_USER_MODEL_ID_MAX_LENGTH]; UINT32 n = ARRAYSIZE(id);
      if (GetApplicationUserModelId(p, &n, id) == ERROR_SUCCESS) r = id;
      CloseHandle(p);
    }
  }
  return r;
}
// Pinned apps ("Keep in Dock") persist in %APPDATA%\LarpOS\dock-pins.txt, one per line: "builtin:<Name>",
// "<exe path>[\t<name>]", or "app:<shell path>\t<name>" for apps with no launchable exe (Store apps, by AppsFolder ID).
struct Pin { int builtin = -1; std::wstring exe, name, app; };
static std::vector<Pin> s_pins;
static std::wstring PinAumid(const Pin& p) {
  return Lower(p.app).starts_with(L"shell:appsfolder\\") ? Lower(p.app.substr(17)) : L"";
}
struct OtherApp { std::wstring exe, name, aumid; };  // a running app with no built-in Dock icon
static std::vector<OtherApp> s_others;
static std::vector<std::wstring> s_runningAumids;  // only gathered while an "app:" pin needs it
static void RefreshRunning() {
  s_running.clear();
  s_others.clear();
  s_runningAumids.clear();
  EnumWindows([](HWND h, LPARAM) -> BOOL {
    if (!IsWindowVisible(h) || GetWindow(h, GW_OWNER) || (GetWindowLongW(h, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)) return TRUE;
    wchar_t title[160]; if (!GetWindowTextW(h, title, 160)) return TRUE;
    wchar_t cls[64]; GetClassNameW(h, cls, 64);
    std::wstring exe = Lower(ExeOf(h)), t = title;
    if (std::any_of(s_pins.begin(), s_pins.end(), [](const Pin& p) { return !PinAumid(p).empty(); })) {
      // Before the built-in matching below: Store Notepad pinned from Applications also counts as Notes.
      BOOL ck = FALSE; DwmGetWindowAttribute(h, DWMWA_CLOAKED, &ck, sizeof(ck));
      DWORD wp = 0; GetWindowThreadProcessId(h, &wp);
      if (!ck && wp != GetCurrentProcessId()) { std::wstring a = Lower(WindowAumid(h)); if (!a.empty()) s_runningAumids.push_back(a); }
    }
    bool builtin = false;
    for (size_t i = 0; i < s_apps.size(); i++)
      for (auto& m : s_apps[i].match) {
        if (m[0] == L'#') { if (t.find(m.substr(1)) != std::wstring::npos) s_running[(int)i] = builtin = true; }
        else if (exe.ends_with(L"\\" + m) && (m != L"explorer.exe" || wcscmp(cls, L"CabinetWClass") == 0)) s_running[(int)i] = builtin = true;
      }
    if (builtin || exe.ends_with(L"\\explorer.exe")) return TRUE;
    DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
    BOOL cloaked = FALSE;  // suspended Store apps and windows on other virtual desktops
    DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
    if (cloaked || pid == GetCurrentProcessId()) return TRUE;
    std::wstring app = AppExeOf(h), low = Lower(app);
    if (app.empty() || low.ends_with(L"\\applicationframehost.exe")) return TRUE;
    for (size_t i = 0; i < s_apps.size(); i++)
      for (auto& m : s_apps[i].match) if (m[0] != L'#' && low.ends_with(L"\\" + m)) { s_running[(int)i] = true; return TRUE; }
    for (auto& o : s_others) if (Lower(o.exe) == low) return TRUE;
    static std::map<std::wstring, std::wstring> names;  // version-info lookups are slow; this runs every 2.5 s
    if (!names.count(low)) names[low] = ExeDisplayName(app);
    s_others.push_back({app, names[low], WindowAumid(h)});
    return TRUE;
  }, 0);
}

// True if h is a top-level window that Dock "Quit" should close for app idx.
static bool IsQuitTarget(size_t idx, HWND h) {
  if (!IsWindowVisible(h) || GetWindow(h, GW_OWNER)) return false;
  std::wstring exe = Lower(ExeOf(h));
  wchar_t cls[64] = L"", title[160] = L"";
  GetClassNameW(h, cls, 64); GetWindowTextW(h, title, 160);
  for (auto& m : s_apps[idx].match) {
    // explorer.exe also owns the desktop (Progman) and taskbar, where WM_CLOSE opens "Shut Down Windows";
    // Store apps live in ApplicationFrameHost windows, so match those by title.
    bool hit = m[0] == L'#' ? wcscmp(cls, L"ApplicationFrameWindow") == 0 && wcsstr(title, m.c_str() + 1)
                            : exe.ends_with(L"\\" + m) && (m != L"explorer.exe" || wcscmp(cls, L"CabinetWClass") == 0);
    if (hit) return true;
  }
  return false;
}
static void CloseAppWindows(size_t idx) {
  EnumWindows([](HWND h, LPARAM idx) -> BOOL {
    if (IsQuitTarget((size_t)idx, h)) PostMessageW(h, WM_CLOSE, 0, 0);
    return TRUE;
  }, (LPARAM)idx);
}

// ---------- Simple input helpers ----------
static void SendKeys(std::initializer_list<WORD> keys) {
  std::vector<INPUT> in;
  for (WORD k : keys) { INPUT i{INPUT_KEYBOARD}; i.ki.wVk = k; in.push_back(i); }
  for (auto it = std::rbegin(keys); it != std::rend(keys); ++it) { INPUT i{INPUT_KEYBOARD}; i.ki.wVk = *it; i.ki.dwFlags = KEYEVENTF_KEYUP; in.push_back(i); }
  SendInput((UINT)in.size(), in.data(), sizeof(INPUT));
}
static HWND s_lastApp = nullptr;  // foreground app when a menu opened
static void ToApp(std::function<void()> f) {
  if (s_lastApp && IsWindow(s_lastApp)) SetForegroundWindow(s_lastApp);
  f();
}
static void EnterFullScreen(HWND h);

// ---------- Desktop (wallpaper) ----------
struct Desktop : Surface {
  bool secondary = false;  // another display: G.wallpaper is fitted to the main one, so cover-fit it to this one
  Desktop() { pinBottom = true; }  // the main one takes focus for its icons, yet stays under every window
  void Paint(D2DRT* rt) override {
    if (!secondary) { Wallpaper(rt, Origin(), RF(0, 0, w, h)); DeskIconsPaint(rt); return; }
    if (!G.wallpaper) return;
    D2D1_SIZE_F s = G.wallpaper->GetSize();
    if (s.width <= 0 || s.height <= 0) return;
    float k = std::max(w / s.width, h / s.height), dw = s.width * k, dh = s.height * k;
    rt->DrawBitmap(G.wallpaper, RF((w - dw) / 2, (h - dh) / 2, (w + dw) / 2, (h + dh) / 2), 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
  }
  // The main display's desktop shows the Desktop folder (finder.cpp), which handles its own clicks and keys.
  void Layout() override { if (!secondary) DeskIconsLayout(); }
  void OnKey(UINT m, WPARAM wp, LPARAM) override { if (!secondary) DeskIconsKey(m, wp); }
  void OnTimer(UINT_PTR id) override { if (!secondary) DeskIconsTimer(id); }
  void OnActivate(bool a) override { if (!secondary) DeskIconsActivate(a); }
  LRESULT OnTestQuery(WPARAM wp, LPARAM lp) override {
    extern int DeskIconsCount();
    if (wp == 40) return secondary ? -1 : DeskIconsCount();  // tests: desktop icons shown on the main display
    return Surface::OnTestQuery(wp, lp);
  }
  void OnMouse(UINT m, float mx, float my, WPARAM wp) override {
    if (!secondary && DeskIconsMouse(m, mx, my, wp)) return;
    if (m == WM_RBUTTONUP)
      ShowMenu(x + mx, y + my, {
        {L"New Finder Window", L"", [] { OpenFinder(); }},
        {L"", L"", nullptr, true},
        {T.dark ? L"Use Light Appearance" : L"Use Dark Appearance", L"", [] { ApplyTheme(!T.dark); RegenerateWallpaper(); RenderAll(); }},
        {L"Change Wallpaper\u2026", L"", [] { Launch(L"ms-settings:personalization-background"); }},
        {L"", L"", nullptr, true},
        {L"About This PC", L"", [] { ShowAbout(); }},
      });
    if (m == WM_LBUTTONDOWN) CloseMenu();
  }
};
static Desktop s_desktop;
static bool IsExtraDesktop(HWND h);
bool IsDesktopSurface(HWND h) { return h && (h == s_desktop.hwnd || IsExtraDesktop(h)); }

// ---------- Menu popup (glass dropdown) ----------
struct Menu : Surface {
  std::vector<MenuItem> items;
  int hot = -1;
  const float M = 18, PAD = 5, IH = 22, SH = 11, RAD = 12;
  float ItemY(int i) { float yy = M + PAD; for (int k = 0; k < i; k++) yy += items[k].separator ? SH : IH; return yy; }
  void Paint(D2DRT* rt) override {
    RectF r = RF(M, M, w - M, h - M);
    Shadow(rt, r, RAD, 14, 0.28f, 4);
    Glass(rt, r, RAD, D2D1::Point2F(x, y), {.strong = true, .sheen = 0.35f});
    for (int i = 0; i < (int)items.size(); i++) {
      float yy = ItemY(i);
      auto& it = items[i];
      if (it.separator) { rt->FillRectangle(RF(M + 12, yy + SH / 2, w - M - 12, yy + SH / 2 + 1), Brush(rt, T.separator)); continue; }
      bool sel = i == hot && it.enabled;
      if (sel) FillRound(rt, RF(M + PAD, yy, w - M - PAD, yy + IH), 6, T.menuSel);
      D2D1_COLOR_F c = !it.enabled ? T.text3 : sel ? D2D1::ColorF(1, 1, 1) : T.text;
      if (it.checked) Text(rt, L"✓", RF(M + 8, yy, M + 22, yy + IH), 12, c, W::Semibold);
      if (it.toggle) {  // small macOS switch at the trailing edge
        bool on = it.toggle();
        float cy = yy + IH / 2, rgt = w - M - 14;
        RectF s = RF(rgt - 26, cy - 7.5f, rgt, cy + 7.5f);
        D2D1_COLOR_F track = on ? (sel ? D2D1::ColorF(1, 1, 1, 0.45f) : T.accent)
                                : (sel ? D2D1::ColorF(1, 1, 1, 0.25f) : T.dark ? D2D1::ColorF(1, 1, 1, 0.2f) : D2D1::ColorF(0, 0, 0, 0.14f));
        FillRound(rt, s, 7.5f, track);
        auto knob = D2D1::Ellipse(D2D1::Point2F(on ? s.right - 7.5f : s.left + 7.5f, cy), 6.f, 6.f);
        rt->FillEllipse(knob, Brush(rt, D2D1::ColorF(1, 1, 1)));
        if (!on && !T.dark && !sel) rt->DrawEllipse(knob, Brush(rt, D2D1::ColorF(0, 0, 0, 0.12f)), 0.6f);
      }
      float kw = it.shortcut.empty() ? (it.toggle ? 26 : 0) : TextWidth(it.shortcut, 13) + 2;
      Text(rt, it.label, RF(M + 24, yy, w - M - 14 - kw - (kw ? 16 : 0), yy + IH), 13, c);
      if (!it.shortcut.empty()) Text(rt, it.shortcut, RF(w - M - 14 - kw, yy, w - M - 14, yy + IH), 13, sel ? c : T.text3, W::Regular, DWRITE_TEXT_ALIGNMENT_TRAILING);
    }
  }
  int HitItem(float mx, float my) {
    if (mx < M || mx > w - M) return -1;
    for (int i = 0; i < (int)items.size(); i++) { float yy = ItemY(i); if (my >= yy && my < yy + (items[i].separator ? SH : IH)) return items[i].separator ? -1 : i; }
    return -1;
  }
  void OnMouse(UINT m, float mx, float my, WPARAM) override {
    int nh = HitItem(mx, my);
    if (nh != hot) { hot = nh; Render(); }
    if (m == WM_LBUTTONUP && hot >= 0 && items[hot].enabled && items[hot].toggle) {
      if (items[hot].action) items[hot].action();
      Render();
      return;
    }
    if (m == WM_LBUTTONUP && hot >= 0 && items[hot].enabled) {
      auto act = items[hot].action;
      Show(false);
      KillTimer(hwnd, 1);
      if (act) act();
    }
  }
  // The shadow margin must not swallow clicks or hovers meant for the menu bar titles it overlaps.
  LRESULT OnNcHit(float mx, float my) override {
    return InRect(RF(M, M, w - M, h - M), mx, my) ? HTCLIENT : HTTRANSPARENT;
  }
  bool lWas = false, rWas = false;  // button state on the previous tick
  void OnTimer(UINT_PTR) override {
    // The menu never takes focus, so poll for clicks outside it. React only to a NEW press:
    // the press that opened a menu-bar menu is still held when the menu appears.
    bool l = GetAsyncKeyState(VK_LBUTTON) & 0x8000, r = GetAsyncKeyState(VK_RBUTTON) & 0x8000;
    bool lPress = l && !lWas, rPress = r && !rWas, lRelease = !l && lWas;
    lWas = l; rWas = r;
    POINT p; GetCursorPos(&p);
    float px = p.x / Sc(), py = p.y / Sc();
    bool inMenu = InRect(RF(x + M, y + M, x + w - M, y + h - M), px, py);
    bool inBar = InAnyBar(p);  // the menu bar handles its own clicks (switch, toggle, close)
    bool close = GetAsyncKeyState(VK_ESCAPE) & 0x8000;
    if ((lPress && !inMenu && !inBar) || (rPress && !inMenu)) close = true;
    // Press-drag-release from a title: releasing outside the menu and the bar dismisses, as on macOS.
    if (lRelease && !inMenu && !inBar) close = true;
    if (close) { Show(false); KillTimer(hwnd, 1); }
  }
};
static Menu s_menu;
bool MenuOpen() { return s_menu.visible; }
void CloseMenu() { if (s_menu.visible) { s_menu.Show(false); if (s_menu.hwnd) KillTimer(s_menu.hwnd, 1); } }
// The window that menu commands act on: the app in front, or LarpOS's own Finder window.
// Null for the Windows desktop and LarpOS's other surfaces, so Close/Quit/Minimize never hit a stale app.
static HWND MenuTarget() {
  HWND fg = GetForegroundWindow();
  DWORD pid = 0; GetWindowThreadProcessId(fg, &pid);
  wchar_t cls[32] = L""; GetClassNameW(fg, cls, 32);
  bool shellWnd = !wcscmp(cls, L"Progman") || !wcscmp(cls, L"WorkerW") || !wcscmp(cls, L"Shell_TrayWnd");
  if (shellWnd) return nullptr;
  if (pid == GetCurrentProcessId()) return IsFinderWindow(fg) ? fg : nullptr;
  return fg;
}
void ShowMenu(float mx, float my, std::vector<MenuItem> items, float minW) {
  CloseStatusMenu();
  CloseNotificationCenter();
  s_lastApp = MenuTarget();
  s_menu.items = std::move(items);
  s_menu.hot = -1;
  float wmax = minW;
  for (auto& it : s_menu.items)
    wmax = std::max(wmax, TextWidth(it.label, 13) + (it.shortcut.empty() ? (it.toggle ? 56 : 0) : TextWidth(it.shortcut, 13) + 30) + 50);
  float hh = s_menu.PAD * 2;
  for (auto& it : s_menu.items) hh += it.separator ? s_menu.SH : s_menu.IH;
  float W2 = wmax + s_menu.M * 2, H2 = hh + s_menu.M * 2;
  // mx/my are DIPs of the surface whose click opened the menu, which may be on a display with another scale.
  s_menu.dpiScale = g_inputScale;
  float nx = std::min(mx - s_menu.M, MonitorDipsAt(mx, my, s_menu.Sc()).right - W2), ny = my - s_menu.M;
  s_menu.Move(nx, ny, W2, H2);
  s_menu.lWas = GetAsyncKeyState(VK_LBUTTON) & 0x8000;
  s_menu.rWas = GetAsyncKeyState(VK_RBUTTON) & 0x8000;
  s_menu.Show(true);
  if (s_menu.hwnd) { SetWindowPos(s_menu.hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE); SetTimer(s_menu.hwnd, 1, 30, nullptr); }
}

// ---------- Run on Startup (pear menu switch) ----------
// The per-user Run value: the list Settings > Apps > Startup and Task Manager's Startup tab show. Those turn an entry
// off with a StartupApproved\Run mark (first byte odd) and leave the Run value, so both decide whether it's on.
static const wchar_t* kRunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static const wchar_t* kStartupApprovedKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";
static const wchar_t* kRunValue = L"LarpOS";
static bool RunAtStartup() {
  if (RegGetValueW(HKEY_CURRENT_USER, kRunKey, kRunValue, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND,
                   nullptr, nullptr, nullptr) != ERROR_SUCCESS)
    return false;
  BYTE mark[32]{}; DWORD cb = sizeof mark;
  return !(RegGetValueW(HKEY_CURRENT_USER, kStartupApprovedKey, kRunValue, RRF_RT_REG_BINARY, nullptr, mark, &cb) ==
               ERROR_SUCCESS && cb > 0 && (mark[0] & 1));
}
// Command line for the Run value: this exe plus the opt-out switches this copy was started with.
static std::wstring StartupCommand() {
  wchar_t exe[MAX_PATH]; DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
  if (!n || n >= MAX_PATH) return L"";
  std::wstring cmd = L"\"" + std::wstring(exe) + L"\"";
  int argc = 0;
  if (wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc)) {
    for (int i = 1; i < argc; i++) {
      std::wstring a = argv[i];
      if (a.starts_with(L"--keep-") || a.starts_with(L"--no-") || a == L"--legacy-glass") cmd += L" " + a;
    }
    LocalFree(argv);
  }
  return cmd;
}
static bool SetRunAtStartup(bool on) {
  if (!on) {
    LSTATUS e = RegDeleteKeyValueW(HKEY_CURRENT_USER, kRunKey, kRunValue);
    RegDeleteKeyValueW(HKEY_CURRENT_USER, kStartupApprovedKey, kRunValue);
    return e == ERROR_SUCCESS || e == ERROR_FILE_NOT_FOUND;
  }
  std::wstring cmd = StartupCommand();
  if (cmd.empty()) return false;
  LSTATUS e = RegSetKeyValueW(HKEY_CURRENT_USER, kRunKey, kRunValue, REG_SZ, cmd.c_str(), (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
  // Without this, an entry once turned off in Settings or Task Manager would stay off.
  RegDeleteKeyValueW(HKEY_CURRENT_USER, kStartupApprovedKey, kRunValue);
  return e == ERROR_SUCCESS;
}
// Folder renames (WacOS -> iWindows -> iPear -> LarpOS) leave a Run value pointing at an exe that's gone: repoint it.
static void RepairRunAtStartup() {
  wchar_t v[1024]; DWORD cb = sizeof v;
  if (RegGetValueW(HKEY_CURRENT_USER, kRunKey, kRunValue, RRF_RT_REG_SZ, nullptr, v, &cb) != ERROR_SUCCESS) return;
  std::wstring s = v, path = s;
  if (!s.empty() && s[0] == L'"') { size_t q = s.find(L'"', 1); path = q == std::wstring::npos ? L"" : s.substr(1, q - 1); }
  if (!path.empty() && GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
    std::wstring cmd = StartupCommand();
    if (!cmd.empty()) RegSetKeyValueW(HKEY_CURRENT_USER, kRunKey, kRunValue, REG_SZ, cmd.c_str(), (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
  }
}

// ---------- Menu bar ----------
// ---------- Menu bar battery ----------
// --battery <percent> <battery|charging|plugged|saver|saver-charging> fakes the status for snapshots; -1 = real status.
int g_battSimPct = -1, g_battSimState = 0;
struct BatteryState { bool present = false, ac = false, charging = false, saver = false; int pct = 0; };
static BatteryState ReadBattery() {
  BatteryState b;
  if (g_battSimPct >= 0) {
    b.present = true; b.pct = std::min(g_battSimPct, 100);
    b.charging = g_battSimState == 1 || g_battSimState == 4;
    b.ac = b.charging || g_battSimState == 2;
    b.saver = g_battSimState >= 3;
    return b;
  }
  SYSTEM_POWER_STATUS ps{};
  if (!GetSystemPowerStatus(&ps) || ps.BatteryFlag == 128 || ps.BatteryLifePercent > 100) return b;
  b.present = true; b.pct = ps.BatteryLifePercent;
  b.ac = ps.ACLineStatus == 1;
  b.charging = (ps.BatteryFlag & 8) != 0;
  b.saver = ps.SystemStatusFlag == 1;  // Windows Energy Saver / Battery Saver = macOS Low Power Mode
  return b;
}
// macOS menu-bar battery: dim outline and nub, level fill in the label colour, yellow in Low Power Mode, red at 20% or
// less on battery. Charging adds a bolt; on power but not charging (full or held) adds a plug. Like macOS, the glyph
// is knocked out of the outline and fill with a thin gap so it reads over any level.
static void DrawBatteryIcon(D2DRT* rt, float cx, float cy, const BatteryState& s) {
  D2D1_COLOR_F dim = D2D1::ColorF(T.text.r, T.text.g, T.text.b, 0.5f);
  D2D1_COLOR_F fill = s.saver ? RGBAf(T.dark ? 0xFFD60A : 0xFFCC00) : !s.ac && s.pct <= 20 ? RGBAf(0xFF3B30) : T.text;
  RectF b = RF(cx - 12, cy - 5.5f, cx + 9, cy + 5.5f);
  float gx = (b.left + b.right) / 2;
  Com<ID2D1PathGeometry> glyph;
  if (s.ac && SUCCEEDED(G.d2d->CreatePathGeometry(&glyph))) {
    Com<ID2D1GeometrySink> sk;
    glyph->Open(&sk);
    sk->SetFillMode(D2D1_FILL_MODE_WINDING);
    auto poly = [&](std::initializer_list<D2D1_POINT_2F> pts) {
      auto p = pts.begin();
      sk->BeginFigure(D2D1::Point2F(gx + p->x, cy + p->y), D2D1_FIGURE_BEGIN_FILLED);
      for (++p; p != pts.end(); ++p) sk->AddLine(D2D1::Point2F(gx + p->x, cy + p->y));
      sk->EndFigure(D2D1_FIGURE_END_CLOSED);
    };
    auto box = [&](float l, float t, float r, float bt) { poly({{l, t}, {r, t}, {r, bt}, {l, bt}}); };
    if (s.charging) {
      poly({{1.6f, -6.5f}, {-3.6f, 1.f}, {-0.3f, 1.f}, {-1.6f, 6.5f}, {3.6f, -1.f}, {0.3f, -1.f}});
    } else {  // plug pointing right: cord, body with a rounded back, two prongs
      box(-6.f, -0.65f, -3.f, 0.65f);
      poly({{-3.5f, -2.f}, {-2.5f, -3.2f}, {1.5f, -3.2f}, {1.5f, 3.2f}, {-2.5f, 3.2f}, {-3.5f, 2.f}});
      box(1.5f, -2.3f, 4.5f, -1.1f);
      box(1.5f, 1.1f, 4.5f, 2.3f);
    }
    sk->Close();
  }
  Com<ID2D1PathGeometry> mask;
  Com<ID2D1Layer> layer;
  if (glyph) {
    Com<ID2D1PathGeometry> ring, halo;
    Com<ID2D1RectangleGeometry> area;
    Com<ID2D1GeometrySink> s1, s2, s3;
    if (SUCCEEDED(G.d2d->CreatePathGeometry(&ring)) && SUCCEEDED(ring->Open(&s1))) { glyph->Widen(2.4f, nullptr, nullptr, s1); s1->Close(); }
    if (SUCCEEDED(G.d2d->CreatePathGeometry(&halo)) && SUCCEEDED(halo->Open(&s2))) {
      ring->CombineWithGeometry(glyph, D2D1_COMBINE_MODE_UNION, nullptr, s2); s2->Close();
    }
    G.d2d->CreateRectangleGeometry(RF(b.left - 3, b.top - 3, b.right + 6, b.bottom + 3), &area);
    if (area && SUCCEEDED(G.d2d->CreatePathGeometry(&mask)) && SUCCEEDED(mask->Open(&s3))) {
      area->CombineWithGeometry(halo, D2D1_COMBINE_MODE_EXCLUDE, nullptr, s3); s3->Close();
    }
    if (mask && SUCCEEDED(rt->CreateLayer(&layer))) rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), mask), layer);
  }
  StrokeRound(rt, b, 3, dim, 1);
  if (s.pct > 0) FillRound(rt, RF(b.left + 2, b.top + 2, b.left + 2 + (b.right - b.left - 4) * s.pct / 100.f, b.bottom - 2), 1.5f, fill);
  FillRound(rt, RF(cx + 10, cy - 2, cx + 11.5f, cy + 2), 0.75f, dim);
  if (layer) rt->PopLayer();
  if (glyph) rt->FillGeometry(glyph, Brush(rt, T.text));
}

static HMONITOR s_activeMon = nullptr;  // display with the front window; null while only one display has a menu bar
struct MenuBar : Surface {
  struct Hot { RectF r; int id; };
  std::vector<Hot> hots;
  int hover = -1, open = -1;
  bool secondary = false;  // on another display (SyncSecondaryDisplays)
  std::wstring app = L"Finder";
  void Paint(D2DRT* rt) override {
    // macOS dims the menu bar of displays without the front window; the faint wash below stays as it is.
    struct Dim {
      D2DRT* rt; Com<ID2D1Layer> layer;
      ~Dim() { if (layer) rt->PopLayer(); }
    } dim{rt};
    bool inactive = s_activeMon && hwnd && MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST) != s_activeMon;
    // Like macOS, the transparent bar's text follows the wallpaper behind it (white over dark pictures, black over
    // light ones), whatever the system appearance; dropdown menus keep the system appearance.
    struct BarTheme {
      Theme saved = T;
      BarTheme() { bool dark = WallpaperTopLuma() < 0.55f; if (dark != T.dark) ApplyTheme(dark); }
      ~BarTheme() { T = saved; }
    } barTheme;
    hots.clear();
    // Tahoe: transparent bar; a faint wash keeps text legible and the bar clickable.
    Com<ID2D1LinearGradientBrush> g;
    D2D1_GRADIENT_STOP st[2] = {{0, D2D1::ColorF(T.dark ? 0.f : 1.f, T.dark ? 0.f : 1.f, T.dark ? 0.f : 1.f, 0.16f)}, {1, D2D1::ColorF(0, 0, 0, 0.004f)}};
    Com<ID2D1GradientStopCollection> sc; rt->CreateGradientStopCollection(st, 2, &sc);
    rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(0, h)), sc, &g);
    rt->FillRectangle(RF(0, 0, w, h), g);
    if (inactive && SUCCEEDED(rt->CreateLayer(&dim.layer)))
      rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                          D2D1::IdentityMatrix(), 0.5f), dim.layer);
    float xx = 10;
    auto item = [&](int id, const std::wstring& s, W wt, float pad = 9) {
      float tw = TextWidth(s, 13, wt);
      RectF r = RF(xx, 3, xx + tw + pad * 2, h - 3);
      if (id == open || id == hover) FillRound(rt, r, (r.bottom - r.top) / 2, open == id ? T.sidebarSel : T.hover);
      Text(rt, s, RF(r.left + pad, 0, r.right, h), 13, T.text, wt);
      hots.push_back({r, id});
      xx = r.right;
    };
    {  // emblem
      RectF r = RF(xx, 3, xx + 34, h - 3);
      if (open == 0 || hover == 0) FillRound(rt, r, (r.bottom - r.top) / 2, open == 0 ? T.sidebarSel : T.hover);
      DrawEmblem(rt, RF(r.left + 9, h / 2 - 8.5f, r.left + 26, h / 2 + 8.5f), T.text);
      hots.push_back({r, 0}); xx = r.right;
    }
    item(1, app, W::Bold);
    const wchar_t* menus[] = {L"File", L"Edit", L"View", L"Go", L"Window", L"Help"};
    for (int i = 0; i < 6; i++) item(2 + i, menus[i], W::Regular);

    // Right side, laid out from the right edge.
    float rx = w - 12;
    SYSTEMTIME s; GetLocalTime(&s);
    wchar_t clock[64], date[32], tm[32];
    GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &s, L"ddd MMM d", date, 32, nullptr);
    GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, &s, nullptr, tm, 32);
    swprintf_s(clock, L"%s  %s", date, tm);
    float cw = TextWidth(clock, 13);
    RectF cr = RF(rx - cw - 16, 3, rx, h - 3);
    if (hover == 20) FillRound(rt, cr, (cr.bottom - cr.top) / 2, T.hover);
    Text(rt, clock, RF(cr.left + 8, 0, cr.right, h), 13, T.text);
    hots.push_back({cr, 20}); rx = cr.left;
    auto icon = [&](int id, std::function<void(RectF)> draw, float iw = 30) {
      RectF r = RF(rx - iw, 3, rx, h - 3);
      if (hover == id || open == id) FillRound(rt, r, (r.bottom - r.top) / 2, open == id ? T.sidebarSel : T.hover);
      draw(r);
      hots.push_back({r, id}); rx = r.left;
    };
    icon(21, [&](RectF r) {  // Control Center: two toggle pills
      float cx = (r.left + r.right) / 2, cy = h / 2;
      StrokeRound(rt, RF(cx - 7, cy - 6, cx + 7, cy - 1), 2.5f, T.text, 1.2f);
      rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx - 4.5f, cy - 3.5f), 2.5f, 2.5f), Brush(rt, T.text));
      StrokeRound(rt, RF(cx - 7, cy + 1, cx + 7, cy + 6), 2.5f, T.text, 1.2f);
      rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 4.5f, cy + 3.5f), 2.5f, 2.5f), Brush(rt, T.text));
    });
    icon(22, [&](RectF r) { DrawMagnifier(rt, (r.left + r.right) / 2, h / 2, 14, T.text); });
    icon(23, [&](RectF r) { DrawWifi(rt, (r.left + r.right) / 2, h / 2, 14, T.text); });
    BatteryState batt = ReadBattery();
    if (batt.present) icon(24, [&](RectF r) { DrawBatteryIcon(rt, (r.left + r.right) / 2, h / 2, batt); }, 36);
    icon(25, [&](RectF r) {  // Windows tray icons: same chevron as the taskbar's "Show hidden icons"
      float cx = (r.left + r.right) / 2, cy = h / 2 + 1.5f;
      auto b = Brush(rt, T.text);
      rt->DrawLine(D2D1::Point2F(cx - 5, cy), D2D1::Point2F(cx, cy - 5), b, 1.5f);
      rt->DrawLine(D2D1::Point2F(cx, cy - 5), D2D1::Point2F(cx + 5, cy), b, 1.5f);
    }, 26);
  }
  int Hit(float mx, float my) { for (auto& hh : hots) if (InRect(hh.r, mx, my)) return hh.id; return -1; }
  // Test hook (LarpOS.TestQuery): centre x in DIPs of menu-bar item `wp` (20 clock ... 25 tray), or -1.
  // wp = 100: 1 when this bar is dimmed because the front window is on another display.
  LRESULT OnTestQuery(WPARAM wp, LPARAM lp) override {
    if (wp == 100) return s_activeMon && hwnd && MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST) != s_activeMon;
    for (auto& hh : hots) if (hh.id == (int)wp) return (LRESULT)((hh.r.left + hh.r.right) / 2);
    return Surface::OnTestQuery(wp, lp);
  }
  void OpenMenu(int id, RectF r) {
    open = id; Render();
    float mx = x + r.left, my = y + MBH + 2;
    std::vector<MenuItem> it;
    // Shortcut labels name keys a Windows keyboard has, and each one works where it's shown:
    // Finder's are handled by finder.cpp, the rest by Windows or by the app in front.
    HWND tgt = MenuTarget();
    bool has = tgt != nullptr, finder = has && IsFinderWindow(tgt);
    auto fcmd = [](FinderCmd c) { return [c] { FinderCommand(s_lastApp, c); }; };
    switch (id) {
      case 0: it = {{L"About This PC", L"", [] { ShowAbout(); }}, {L"", L"", nullptr, true},
                    {L"System Settings…", L"Win+I", [] { LaunchApp(Icon::Settings); }}, {L"App Store…", L"", [] { LaunchApp(Icon::Store); }},
                    {L"", L"", nullptr, true}, {L"Force Quit…", L"Ctrl+Shift+Esc", [] { Launch(L"taskmgr.exe"); }},
                    {L"", L"", nullptr, true}, {L"Sleep", L"", [] { SetSuspendState(FALSE, FALSE, FALSE); }},
                    {L"Restart…", L"", [] { ConfirmPower(true); }},
                    {L"Shut Down…", L"", [] { ConfirmPower(false); }},
                    {L"", L"", nullptr, true}, {L"Lock Screen", L"Win+L", [] { LockWorkStation(); }},
                    {L"", L"", nullptr, true},
                    {L"Show Desktop Icons", L"", [] { SetDeskIconsShown(!DeskIconsShown()); }, false, true, false, [] { return DeskIconsShown(); }},
                    {L"Run on Startup", L"", [] { if (!SetRunAtStartup(!RunAtStartup())) MessageBeep(MB_ICONWARNING); },
                     false, true, false, [] { return RunAtStartup(); }},
                    {L"Quit LarpOS", L"", [] { PostQuitMessage(0); }}};
        break;
      case 1: it = {{L"About " + app, L"", [] { ShowAbout(); }}, {L"", L"", nullptr, true},
                    {L"Settings…", L"", [] { LaunchApp(Icon::Settings); }}, {L"", L"", nullptr, true},
                    {L"Hide " + app, L"", [] { if (s_lastApp) ShowWindow(s_lastApp, SW_MINIMIZE); }, false, has},
                    {L"Quit " + app, finder ? L"" : L"Alt+F4", [] {
                       if (!FinderCommand(s_lastApp, FinderCmd::Quit) && s_lastApp) PostMessageW(s_lastApp, WM_CLOSE, 0, 0);
                     }, false, has}};
        break;
      case 2:
        if (finder) it = {{L"New Finder Window", L"Ctrl+N", [] { OpenFinder(L"home"); }},
                          {L"New Folder", L"Ctrl+Shift+N", fcmd(FinderCmd::NewFolder)}, {L"", L"", nullptr, true},
                          {L"Get Info", L"Alt+Enter", fcmd(FinderCmd::Info)}, {L"Rename", L"F2", fcmd(FinderCmd::Rename)},
                          {L"Move to Trash", L"Delete", fcmd(FinderCmd::Trash)}, {L"", L"", nullptr, true},
                          {L"Close Window", L"Ctrl+W", fcmd(FinderCmd::Close)}};
        else it = {{L"New Finder Window", L"", [] { OpenFinder(L"home"); }},
                   {L"New Window", L"Ctrl+N", [] { ToApp([] { SendKeys({VK_CONTROL, 'N'}); }); }, false, has},
                   {L"Open…", L"Ctrl+O", [] { ToApp([] { SendKeys({VK_CONTROL, 'O'}); }); }, false, has}, {L"", L"", nullptr, true},
                   {L"Save", L"Ctrl+S", [] { ToApp([] { SendKeys({VK_CONTROL, 'S'}); }); }, false, has},
                   {L"Close Window", L"Alt+F4", [] { if (s_lastApp) PostMessageW(s_lastApp, WM_CLOSE, 0, 0); }, false, has}};
        break;
      case 3:
        if (finder) it = {{L"Undo", L"", nullptr, false, false}, {L"Redo", L"", nullptr, false, false}, {L"", L"", nullptr, true},
                          {L"Cut", L"", nullptr, false, false}, {L"Copy", L"Ctrl+C", fcmd(FinderCmd::Copy)},
                          {L"Paste", L"Ctrl+V", fcmd(FinderCmd::Paste)}, {L"Select All", L"", nullptr, false, false}};
        else it = {{L"Undo", L"Ctrl+Z", [] { ToApp([] { SendKeys({VK_CONTROL, 'Z'}); }); }, false, has},
                   {L"Redo", L"Ctrl+Y", [] { ToApp([] { SendKeys({VK_CONTROL, 'Y'}); }); }, false, has},
                   {L"", L"", nullptr, true}, {L"Cut", L"Ctrl+X", [] { ToApp([] { SendKeys({VK_CONTROL, 'X'}); }); }, false, has},
                   {L"Copy", L"Ctrl+C", [] { ToApp([] { SendKeys({VK_CONTROL, 'C'}); }); }, false, has},
                   {L"Paste", L"Ctrl+V", [] { ToApp([] { SendKeys({VK_CONTROL, 'V'}); }); }, false, has},
                   {L"Select All", L"Ctrl+A", [] { ToApp([] { SendKeys({VK_CONTROL, 'A'}); }); }, false, has}};
        break;
      case 4:
        if (finder) it = {{L"as Icons", L"Ctrl+1", fcmd(FinderCmd::Icons), false, true, FinderViewMode(tgt) == 0},
                          {L"as List", L"Ctrl+2", fcmd(FinderCmd::List), false, true, FinderViewMode(tgt) == 1},
                          {L"as Columns", L"Ctrl+3", fcmd(FinderCmd::Columns), false, true, FinderViewMode(tgt) == 2}, {L"", L"", nullptr, true}};
        it.push_back({T.dark ? L"Light Appearance" : L"Dark Appearance", L"", [] { ApplyTheme(!T.dark); RegenerateWallpaper(); RenderAll(); }});
        if (!finder) it.push_back({AppFullScreen(s_lastApp) ? L"Exit Full Screen" : L"Enter Full Screen", L"F11", [] {
                                     if (!SetAppFullScreen(s_lastApp, false)) EnterFullScreen(s_lastApp);
                                   }, false, has});
        break;
      case 5:  // Finder handles these keys only while it's in front, so the labels appear only then
        it = {{L"Home", finder ? L"Ctrl+Shift+H" : L"", [] { if (!FinderGo(s_lastApp, L"home")) OpenFinder(L"home"); }},
              {L"Desktop", finder ? L"Ctrl+Shift+D" : L"", [] { if (!FinderGo(s_lastApp, L"desktop")) OpenFinder(L"desktop"); }},
              {L"Documents", finder ? L"Ctrl+Shift+O" : L"", [] { if (!FinderGo(s_lastApp, L"documents")) OpenFinder(L"documents"); }},
              {L"Downloads", finder ? L"Ctrl+Shift+L" : L"", [] { if (!FinderGo(s_lastApp, L"downloads")) OpenFinder(L"downloads"); }},
              {L"Applications", finder ? L"Ctrl+Shift+A" : L"", [] { ToggleSpotlightApps(); }}};
        break;
      case 6: it = {{L"Minimize", L"", [] { if (!FinderCommand(s_lastApp, FinderCmd::Minimize) && s_lastApp) ShowWindow(s_lastApp, SW_MINIMIZE); }, false, has},
                    {L"Zoom", L"", [] {
                       if (!FinderCommand(s_lastApp, FinderCmd::Zoom) && s_lastApp) ShowWindow(s_lastApp, IsZoomed(s_lastApp) ? SW_RESTORE : SW_MAXIMIZE);
                     }, false, has},
                    {L"", L"", nullptr, true}, {L"Show Desktop", L"Win+D", [] { SendKeys({VK_LWIN, 'D'}); }}};
        break;
      case 7: it = {{L"Search", L"Alt+Space", [] { ShowSpotlight(true); }}, {L"LarpOS Help", L"", [] { wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH); std::wstring d(exe); d = d.substr(0, d.find_last_of(L'\\')); Launch(L"notepad.exe", L"\"" + d + L"\\..\\README.md\""); }}};
        break;
    }
    ShowMenu(mx, my, it, 200);
    SetTimer(hwnd, 2, 50, nullptr);
  }
  void OnMouse(UINT m, float mx, float my, WPARAM) override {
    int hh = Hit(mx, my);
    if (m == WM_MOUSEMOVE || m == WM_MOUSELEAVE) {
      if (hh != hover) {
        hover = hh;
        if (open >= 0 && open < 20 && hh >= 0 && hh < 20 && hh != open) for (auto& q : hots) if (q.id == hh) { OpenMenu(hh, q.r); break; }
        Render();
      }
      return;
    }
    // CS_DBLCLKS turns a quick second press into WM_LBUTTONDBLCLK; treat it as a press so fast re-clicks still toggle.
    if (m != WM_LBUTTONDOWN && m != WM_LBUTTONDBLCLK) return;
    // The open menu leaves menu-bar clicks to us, so close it for anything that isn't a menu title.
    if (hh < 0 || hh >= 20) {
      if (MenuOpen()) { CloseMenu(); open = -1; Render(); }
      if (hh != 23 && hh != 24 && StatusMenuOpen()) { CloseStatusMenu(); open = -1; Render(); }
      if (hh < 0) return;
    }
    RectF r{}; for (auto& q : hots) if (q.id == hh) r = q.r;
    if (hh >= 20) { s_popBar = RF(x, y, x + w, y + h); s_popScale = dpiScale; }  // Control Center and status menus open under this bar
    if (hh < 20) { if (open == hh && MenuOpen()) { CloseMenu(); open = -1; Render(); } else OpenMenu(hh, r); }
    else if (hh == 20) ToggleNotificationCenter();
    else if (hh == 21) ToggleControlCenter();
    else if (hh == 22) ShowSpotlight(true);
    else if (hh == 25) PeekTaskbar();
    else if (hh == 23 || hh == 24) {  // Wi-Fi and Battery get macOS-style menus; their "Settings…" item opens Windows Settings
      ToggleStatusMenu(hh == 23 ? 0 : 1, x + r.left);
      open = StatusMenuOpen() ? hh : -1;
      Render();
      if (open >= 0) SetTimer(hwnd, 2, 50, nullptr);
    }
  }
  void OnTimer(UINT_PTR id) override {
    if (id == 2) { if (!MenuOpen() && !StatusMenuOpen()) { open = -1; KillTimer(hwnd, 2); Render(); } return; }
    std::wstring a = ActiveAppName();
    if (a != app) app = a;
    if (!secondary) ShellActiveDisplayCheck();
    Render();
  }
};
static MenuBar s_bar;

// ---------- Dock ----------
// %APPDATA%\LarpOS. Builds named iPear or iWindows kept pins and recents in their own folder: move it over once.
static std::wstring DataDir() {
  wchar_t d[MAX_PATH];
  ExpandEnvironmentStringsW(L"%APPDATA%\\LarpOS", d, MAX_PATH);
  for (const wchar_t* legacy : {L"%APPDATA%\\iPear", L"%APPDATA%\\iWindows"}) {
    if (GetFileAttributesW(d) != INVALID_FILE_ATTRIBUTES) break;
    wchar_t old[MAX_PATH];
    ExpandEnvironmentStringsW(legacy, old, MAX_PATH);
    MoveFileW(old, d);
  }
  CreateDirectoryW(d, nullptr);
  return d;
}
static std::wstring PinFile() { return DataDir() + L"\\dock-pins.txt"; }
static void SavePins() {
  FILE* f = nullptr;
  if (_wfopen_s(&f, PinFile().c_str(), L"w, ccs=UTF-8") || !f) return;
  for (auto& p : s_pins) {
    std::wstring s = p.builtin >= 0 ? std::wstring(L"builtin:") + s_apps[p.builtin].name
                   : !p.app.empty() ? L"app:" + p.app + L"\t" + p.name
                   : p.name.empty() || p.name == ExeDisplayName(p.exe) ? p.exe : p.exe + L"\t" + p.name;
    fwprintf(f, L"%s\n", s.c_str());
  }
  fclose(f);
}
static bool SamePin(const Pin& a, const Pin& b) {
  if (a.builtin >= 0 || b.builtin >= 0) return a.builtin == b.builtin;
  if (!a.app.empty() || !b.app.empty()) return !_wcsicmp(a.app.c_str(), b.app.c_str());
  return !_wcsicmp(a.exe.c_str(), b.exe.c_str());
}
static int PinIndex(const Pin& p) {
  for (int i = 0; i < (int)s_pins.size(); i++) if (SamePin(s_pins[i], p)) return i;
  return -1;
}
static void LoadPins() {
  s_pins.clear();
  FILE* f = nullptr;
  if (!g_snapshot && !_wfopen_s(&f, PinFile().c_str(), L"r, ccs=UTF-8") && f) {
    wchar_t line[1024];
    while (fgetws(line, 1024, f)) {
      std::wstring s = line;
      while (!s.empty() && (s.back() == L'\n' || s.back() == L'\r')) s.pop_back();
      size_t tab = s.find(L'\t');
      std::wstring path = s.substr(0, tab), name = tab == std::wstring::npos ? L"" : s.substr(tab + 1);
      if (s.starts_with(L"builtin:")) {
        for (int i = 0; i < (int)s_apps.size(); i++) if (s.substr(8) == s_apps[i].name) s_pins.push_back({i});
      } else if (path.starts_with(L"app:") && path.size() > 4) {
        s_pins.push_back({-1, L"", name.empty() ? path.substr(4) : name, path.substr(4)});
      } else if (!path.empty() && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
        s_pins.push_back({-1, path, name.empty() ? ExeDisplayName(path) : name});
      }
    }
    fclose(f);
  } else {
    for (int i = 0; i < (int)s_apps.size(); i++) s_pins.push_back({i});
  }
  // Finder always leads the Dock, as on macOS.
  std::erase_if(s_pins, [](const Pin& p) { return p.builtin == 0; });
  s_pins.insert(s_pins.begin(), Pin{0});
}
// key = lower-case exe path, or "aumid:<id>" for apps pinned by AppsFolder ID.
static bool IsExeWindow(const std::wstring& key, HWND h) {
  if (!IsWindowVisible(h) || GetWindow(h, GW_OWNER) || (GetWindowLongW(h, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)) return false;
  if (!key.starts_with(L"aumid:")) return Lower(AppExeOf(h)) == key;
  BOOL ck = FALSE; DwmGetWindowAttribute(h, DWMWA_CLOAKED, &ck, sizeof(ck));
  return !ck && Lower(WindowAumid(h)) == key.substr(6);
}
static std::wstring WindowKey(const std::wstring& exe, const std::wstring& aumid) {
  return aumid.empty() ? Lower(exe) : L"aumid:" + Lower(aumid);
}
static HWND FindAppWindow(int builtin, const std::wstring& key) {
  struct Ctx { int b; std::wstring e; HWND found; } c{builtin, key, nullptr};
  EnumWindows([](HWND h, LPARAM lp) -> BOOL {  // top of the Z-order first
    auto* c = (Ctx*)lp;
    if (c->b >= 0 ? IsQuitTarget((size_t)c->b, h) : IsExeWindow(c->e, h)) { c->found = h; return FALSE; }
    return TRUE;
  }, (LPARAM)&c);
  return c.found;
}
static void CloseExeWindows(const std::wstring& key) {
  std::wstring e = key;
  EnumWindows([](HWND h, LPARAM lp) -> BOOL {
    if (IsExeWindow(*(std::wstring*)lp, h)) PostMessageW(h, WM_CLOSE, 0, 0);
    return TRUE;
  }, (LPARAM)&e);
}
// Forward declarations: the Applications view's icon and launch helpers are defined with Spotlight below.
static HBITMAP ShellIconHb(const std::wstring& path, int px);
static ID2D1Bitmap* HBitmapBitmap(D2DRT* rt, HBITMAP hb);
static void LaunchAppPath(const std::wstring& p);

// ---------- Dock window previews ----------
// Hovering a running app's Dock icon shows its open windows as live thumbnails, as the Windows taskbar does (macOS
// lists the same windows in the icon's menu and in App Exposé). Click a card to bring that window forward.
// The windows the Windows taskbar would list (win-compat checked this filter against its buttons through UI Automation).
static bool PreviewableWindow(HWND h) {
  LONG ex = GetWindowLongW(h, GWL_EXSTYLE);
  if (!IsWindowVisible(h) || GetWindow(h, GW_OWNER) || (!(ex & WS_EX_APPWINDOW) && (ex & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)))) return false;
  BOOL ck = FALSE; DwmGetWindowAttribute(h, DWMWA_CLOAKED, &ck, sizeof(ck));  // other virtual desktops, suspended apps
  DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
  return !ck && !GetPropW(h, L"ITaskList_Deleted") && pid != GetCurrentProcessId() && GetWindowTextLengthW(h) > 0;
}
static std::vector<HWND> AppWindows(int builtin, const std::wstring& key) {  // top of the Z-order first
  struct Ctx { int b; std::wstring k; std::vector<HWND> v; } c{builtin, key, {}};
  EnumWindows([](HWND h, LPARAM lp) -> BOOL {
    auto* c = (Ctx*)lp;
    if ((c->b >= 0 ? IsQuitTarget((size_t)c->b, h) : IsExeWindow(c->k, h)) && PreviewableWindow(h)) c->v.push_back(h);
    return TRUE;
  }, (LPARAM)&c);
  return c.v;
}
static void BringWindowForward(HWND h) {
  HWND t = GetLastActivePopup(h);  // the app's open dialog, if it has one
  if (!t || !IsWindowVisible(t)) t = h;
  if (GenieRestore(h)) return;  // pours out of its Dock icon, then comes forward
  if (IsIconic(h)) ShowWindowAsync(h, SW_RESTORE);  // async: a hung app can't freeze the Dock
  if (SetForegroundWindow(t)) return;
  // Refused: join the foreground thread's input queue for one call, as Spotlight does.
  DWORD fgT = GetWindowThreadProcessId(GetForegroundWindow(), nullptr), me = GetCurrentThreadId();
  if (fgT && fgT != me && AttachThreadInput(me, fgT, TRUE)) { SetForegroundWindow(t); AttachThreadInput(me, fgT, FALSE); }
}
static int DockTileUnderCursor();  // defined after Dock
static void CloseMissionControlNow();  // defined after Dock
static float DockPillTop();        // screen DIPs
static void DockSpan(float* l, float* r);  // left and right of the Dock's display, screen DIPs
static float DockDpiScale();               // the Dock's dpiScale; its previews share its display and DIPs

struct WindowPreview : Surface {
  struct Card { HWND h = nullptr; std::wstring title; HTHUMBNAIL th = nullptr; RectF img{}; bool thumb = false; };
  std::vector<Card> cards;
  int tile = -1, hot = -1, builtin = -1;  // tile: the Dock tile it belongs to
  bool hotClose = false, demo = false;    // demo: --snapshot draws stand-in windows (no DWM there)
  std::wstring key;
  float anchorX = 0, cw = 0;
  // DWM draws the thumbnails into this plain (non-layered) click-through window kept just above the panel's glass.
  HWND host = nullptr;
  ULONGLONG outSince = 0, refreshAt = 0;
  static constexpr float M = 20, P = 8, CG = 6, CW = 232, TH = 30, IH = 136;
  int N() const { return (int)cards.size(); }
  float PanelW() const { return P * 2 + N() * cw + std::max(0, N() - 1) * CG; }
  float PanelH() const { return P * 2 + TH + IH + 8; }
  RectF Panel() const { return RF(M, M, w - M, h - M); }
  LRESULT OnNcHit(float mx, float my) override { return InRect(Panel(), mx, my) ? HTCLIENT : HTTRANSPARENT; }
  RectF CardRect(int i) const { float l = M + P + i * (cw + CG); return RF(l, M + P, l + cw, M + P + TH + IH + 8); }
  RectF ThumbArea(int i) const { RectF c = CardRect(i); return RF(c.left + 8, c.top + TH, c.right - 8, c.top + TH + IH); }
  RectF CloseRect(int i) const { RectF c = CardRect(i); return RF(c.right - 28, c.top + 6, c.right - 8, c.top + 26); }
  void Init() {
    Create(WS_EX_TOPMOST, false);
    if (!hwnd) return;
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = [](HWND h, UINT m, WPARAM wp, LPARAM lp) -> LRESULT {
      if (m == WM_NCHITTEST) return HTTRANSPARENT;  // the panel underneath (same thread) gets the mouse
      if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
      return DefWindowProcW(h, m, wp, lp);
    };
    wc.hInstance = g_inst;
    wc.lpszClassName = L"LarpOSThumbHost";
    RegisterClassExW(&wc);
    host = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST, L"LarpOSThumbHost", L"",
                           WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, g_inst, nullptr);
  }
  void Unthumb() { for (auto& c : cards) if (c.th) { DwmUnregisterThumbnail(c.th); c.th = nullptr; } }
  void Close() {
    Unthumb();
    cards.clear(); tile = -1; hot = -1; hotClose = false;
    if (host) ShowWindow(host, SW_HIDE);
    if (hwnd) KillTimer(hwnd, 1);
    if (visible) Show(false);
  }
  void Open(int tileIdx, int b, const std::wstring& k, float ax) {
    std::vector<HWND> wins = AppWindows(b, k);
    if (wins.empty()) { Close(); return; }
    if (tileIdx != tile) { Unthumb(); cards.clear(); }
    tile = tileIdx; builtin = b; key = k; anchorX = ax; outSince = 0; refreshAt = GetTickCount64() + 1000;
    SetCards(wins);
  }
  void SetCards(const std::vector<HWND>& wins) {
    // Cards keep their order while the panel is open; new windows join at the end.
    std::vector<Card> next;
    for (auto& c : cards)
      if (std::find(wins.begin(), wins.end(), c.h) != wins.end()) next.push_back(c);
      else if (c.th) DwmUnregisterThumbnail(c.th);
    for (HWND h : wins)
      if (std::none_of(next.begin(), next.end(), [h](const Card& c) { return c.h == h; })) next.push_back({h});
    cards = std::move(next);
    for (auto& c : cards) { wchar_t t[256] = L""; GetWindowTextW(c.h, t, 256); c.title = t; }
    cw = CW;
    dpiScale = DockDpiScale();
    float dl, dr;  // the Dock's display, which may be the HP
    DockSpan(&dl, &dr);
    float maxW = dr - dl - 24;
    if (PanelW() > maxW) cw = std::max(120.f, (maxW - P * 2 - (N() - 1) * CG) / N());
    float W2 = PanelW() + M * 2, H2 = PanelH() + M * 2;
    float px = std::clamp(anchorX - W2 / 2, dl + 12 - M, std::max(dl + 12 - M, dr - 12 + M - W2));
    for (int i = 0; i < N(); i++) FitThumb(i);
    // The panel's bottom sits 30 DIPs above the Dock's glass, clear of the magnified icons.
    Move(px, DockPillTop() - 30 - PanelH() - M, W2, H2);
    if (!visible) {
      Show(true);
      if (hwnd) SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
      if (hwnd) SetTimer(hwnd, 1, 50, nullptr);
    }
    PlaceThumbs();
  }
  // Registers the window's thumbnail and fits its visible frame (no invisible resize borders) into the card.
  void FitThumb(int i) {
    Card& c = cards[i];
    RectF a = ThumbArea(i);
    c.thumb = false;
    if (!host || !c.h) return;
    if (!c.th && FAILED(DwmRegisterThumbnail(host, c.h, &c.th))) { c.th = nullptr; return; }
    SIZE src{};
    if (FAILED(DwmQueryThumbnailSourceSize(c.th, &src))) return;
    RECT s{0, 0, src.cx, src.cy}, wr{}, fr{};
    if (GetWindowRect(c.h, &wr) && wr.right - wr.left == src.cx && wr.bottom - wr.top == src.cy &&
        SUCCEEDED(DwmGetWindowAttribute(c.h, DWMWA_EXTENDED_FRAME_BOUNDS, &fr, sizeof(fr))))
      s = {std::max(0L, fr.left - wr.left), std::max(0L, fr.top - wr.top), std::min(src.cx, fr.right - wr.left), std::min(src.cy, fr.bottom - wr.top)};
    float sw = float(s.right - s.left), sh = float(s.bottom - s.top);
    // Minimized windows keep their last picture at the restored size. Windows hidden from capture (WDA_*) give a
    // stand-in, and leftover Store frames are tiny: those cards say "No preview".
    DWORD aff = WDA_NONE;
    if (sw < 48 || sh < 48 || (GetWindowDisplayAffinity(c.h, &aff) && aff != WDA_NONE)) return;
    float k = std::min({(a.right - a.left) * Sc() / sw, (a.bottom - a.top) * Sc() / sh, 1.f}) / Sc();
    float iw = sw * k, ih = sh * k, cx = (a.left + a.right) / 2, cy = (a.top + a.bottom) / 2;
    c.img = RF(cx - iw / 2, cy - ih / 2, cx + iw / 2, cy + ih / 2);
    c.thumb = true;
    DWM_THUMBNAIL_PROPERTIES tp{};
    tp.dwFlags = DWM_TNP_RECTSOURCE | DWM_TNP_OPACITY | DWM_TNP_SOURCECLIENTAREAONLY;
    tp.rcSource = s; tp.opacity = 255; tp.fSourceClientAreaOnly = FALSE;
    DwmUpdateThumbnailProperties(c.th, &tp);
  }
  void PlaceThumbs() {
    if (!host || !visible) return;
    RectF p = Panel();
    float sc = Sc();
    auto px = [sc](float v) { return (int)std::lround(v * sc); };
    SetWindowPos(host, HWND_TOPMOST, px(x + p.left), px(y + p.top), px(p.right - p.left), px(p.bottom - p.top),
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    for (auto& c : cards) {
      if (!c.th) continue;
      DWM_THUMBNAIL_PROPERTIES tp{};
      tp.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_VISIBLE;
      tp.rcDestination = {px(c.img.left - p.left), px(c.img.top - p.top), px(c.img.right - p.left), px(c.img.bottom - p.top)};
      tp.fVisible = c.thumb;
      DwmUpdateThumbnailProperties(c.th, &tp);
    }
  }
  void Demo(float ax, std::vector<std::wstring> titles) {  // --snapshot
    demo = true; anchorX = ax; cards.clear();
    for (auto& t : titles) cards.push_back({nullptr, t});
    cw = CW;
    float W2 = PanelW() + M * 2;
    for (int i = 0; i < N(); i++) {
      RectF a = ThumbArea(i);
      float iw = (a.bottom - a.top) * 1.6f, cx = (a.left + a.right) / 2;
      cards[i].img = RF(cx - iw / 2, a.top, cx + iw / 2, a.bottom);
      cards[i].thumb = true;
    }
    Move(std::clamp(ax - W2 / 2, 12 - M, G.sw() - 12 + M - W2), DockPillTop() - 30 - PanelH() - M, W2, PanelH() + M * 2);
  }
  void Paint(D2DRT* rt) override {
    RectF p = Panel();
    Shadow(rt, p, 18, 14, 0.24f, 4);
    Glass(rt, p, 18, D2D1::Point2F(x, y), {.strong = true, .sheen = 0.5f});
    for (int i = 0; i < N(); i++) {
      RectF c = CardRect(i), a = ThumbArea(i);
      const Card& cd = cards[i];
      if (i == hot) FillRound(rt, c, 12, T.hover);
      float tr = i == hot ? CloseRect(i).left - 4 : c.right - 10;
      Text(rt, cd.title, RF(c.left + 10, c.top, tr, c.top + TH), 12.5f, T.text, W::Medium);
      if (i == hot) {  // close button, red like the window's own close control while pointed at
        RectF x0 = CloseRect(i);
        float cx = (x0.left + x0.right) / 2, cy = (x0.top + x0.bottom) / 2;
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 9, 9),
                        Brush(rt, hotClose ? RGBAf(0xFF5F57) : T.dark ? D2D1::ColorF(1, 1, 1, 0.16f) : D2D1::ColorF(0, 0, 0, 0.09f)));
        auto* b = Brush(rt, hotClose ? D2D1::ColorF(1, 1, 1) : T.text2);
        rt->DrawLine(D2D1::Point2F(cx - 3.5f, cy - 3.5f), D2D1::Point2F(cx + 3.5f, cy + 3.5f), b, 1.6f);
        rt->DrawLine(D2D1::Point2F(cx + 3.5f, cy - 3.5f), D2D1::Point2F(cx - 3.5f, cy + 3.5f), b, 1.6f);
      }
      if (!cd.thumb) {
        FillRound(rt, a, 10, T.dark ? D2D1::ColorF(1, 1, 1, 0.06f) : D2D1::ColorF(0, 0, 0, 0.05f));
        Text(rt, L"No preview", a, 12, T.text2, W::Regular, DWRITE_TEXT_ALIGNMENT_CENTER);
      } else if (demo) {  // stand-in window: title bar with traffic lights over a content area
        RectF r = cd.img;
        Shadow(rt, r, 8, 6, 0.18f, 2);
        FillRound(rt, r, 8, T.dark ? RGBAf(0x2B2B2E) : RGBAf(0xFFFFFF));
        FillRound(rt, RF(r.left, r.top, r.left + 52, r.bottom), 8, T.dark ? RGBAf(0x333336) : RGBAf(0xF2F2F5));
        for (int k = 0; k < 3; k++)
          rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(r.left + 10 + k * 9.f, r.top + 9), 3, 3), Brush(rt, RGBAf(k == 0 ? 0xFF5F57 : k == 1 ? 0xFEBC2E : 0x28C840)));
        for (int k = 0; k < 4; k++)
          FillRound(rt, RF(r.left + 64, r.top + 26 + k * 22.f, r.right - 14 - (k % 2) * 40.f, r.top + 34 + k * 22.f), 3, T.dark ? D2D1::ColorF(1, 1, 1, 0.12f) : D2D1::ColorF(0, 0, 0, 0.08f));
      }
    }
  }
  void OnMouse(UINT m, float mx, float my, WPARAM) override {
    if (m == WM_MOUSELEAVE) { if (hot >= 0) { hot = -1; hotClose = false; Render(); } return; }
    int nh = -1;
    for (int i = 0; i < N(); i++) {
      RectF c = CardRect(i);
      if (mx >= c.left && mx < c.right && my >= c.top && my < c.bottom) nh = i;
    }
    RectF cr = nh >= 0 ? CloseRect(nh) : RectF{};
    bool nc = nh >= 0 && mx >= cr.left - 2 && mx <= cr.right + 2 && my >= cr.top - 2 && my <= cr.bottom + 2;
    if (nh != hot || nc != hotClose) { hot = nh; hotClose = nc; Render(); }
    if (m != WM_LBUTTONUP || nh < 0) return;
    HWND target = cards[nh].h;
    if (nc) {
      // The taskbar's "Close window". The card goes at once; the 1 s refresh brings it back if the app keeps the window
      // open (unsaved changes). An elevated window refuses messages from LarpOS (UIPI), so its card stays.
      if (!PostMessageW(target, WM_SYSCOMMAND, SC_CLOSE, 0)) { MessageBeep(MB_ICONWARNING); return; }
      std::vector<HWND> rest;
      for (auto& c : cards) if (c.h != target) rest.push_back(c.h);
      hot = -1; hotClose = false;
      refreshAt = GetTickCount64() + 700;
      if (rest.empty()) Close(); else SetCards(rest);
      return;
    }
    Close();
    BringWindowForward(target);
  }
  void OnTimer(UINT_PTR id) override {
    if (id != 1) return;
    POINT pt; GetCursorPos(&pt);
    float sx = pt.x / Sc(), sy = pt.y / Sc();
    RectF p = Panel();
    float l = x + p.left, t = y + p.top, r = x + p.right, b = y + p.bottom;
    bool inPanel = sx >= l - 6 && sx <= r + 6 && sy >= t - 6 && sy <= b + 6;
    // The strip between the panel and the Dock, so moving up from the icon doesn't close it on the way.
    bool bridge = sy > b && sy <= DockPillTop() + 8 && sx >= std::min(l, anchorX - 40) && sx <= std::max(r, anchorX + 40);
    ULONGLONG now = GetTickCount64();
    if (inPanel || bridge || DockTileUnderCursor() == tile) outSince = 0;
    else if (!outSince) outSince = now;
    else if (now - outSince > 350) { Close(); return; }
    if (now < refreshAt) return;
    refreshAt = now + 1000;  // windows opened, closed or retitled while the panel is up
    std::vector<HWND> wins = AppWindows(builtin, key);
    if (wins.empty()) { Close(); return; }
    bool same = wins.size() == cards.size();
    for (auto& c : cards) {
      wchar_t tt[256] = L""; GetWindowTextW(c.h, tt, 256);
      same = same && std::find(wins.begin(), wins.end(), c.h) != wins.end() && c.title == tt;
    }
    if (!same) SetCards(wins);
  }
};
static WindowPreview s_preview;

struct Dock : Surface {
  const float BASE = 54, PAD = 8, GAP = 5, MAG = 1.55f, RAD = 24;
  float mouseX = -1;
  int hot = -1, bounce = -1; DWORD bounceStart = 0;
  struct Slot { float cx, size; };
  enum Kind { AppTile, Divider, TrashTile };
  // app: AppsFolder/shortcut path of an "app:" pin; aumid: its AppUserModelID (also set on running Store apps).
  struct Tile { Kind kind; int pin = -1, builtin = -1; std::wstring exe, name; bool running = false; std::wstring app, aumid; };
  std::vector<Tile> tiles;  // pinned apps | divider | running apps not in the Dock | divider | Trash
  std::vector<Slot> slots;
  std::map<std::wstring, ID2D1Bitmap*> exeIcons;
  float pillL = 0, pillR = 0;
  int dropAt = -1;  // while an app is dragged in from Applications: the pin index where the Dock opens a gap
  int previewWait = -1, previewMute = -1;  // tile waiting out the hover delay; tile just clicked (no preview until left)
  float H() const { return BASE * MAG + PAD * 2 + 40; }
  float ReservedH() const { return 6 + BASE + PAD * 2; }  // the glass pill drawn in Paint, from the screen bottom up
  static bool ExeRunning(const std::wstring& exe) {
    for (auto& o : s_others) if (!_wcsicmp(o.exe.c_str(), exe.c_str())) return true;
    return false;
  }
  static bool AumidRunning(const std::wstring& a) {
    return !a.empty() && std::find(s_runningAumids.begin(), s_runningAumids.end(), a) != s_runningAumids.end();
  }
  void Rebuild() {
    tiles.clear();
    for (int i = 0; i < (int)s_pins.size(); i++) {
      auto& p = s_pins[i];
      std::wstring aumid = PinAumid(p);
      bool run = p.builtin >= 0 ? s_running[p.builtin] : !p.app.empty() ? AumidRunning(aumid) : ExeRunning(p.exe);
      tiles.push_back({AppTile, i, p.builtin, p.exe, p.builtin >= 0 ? std::wstring(s_apps[p.builtin].name) : p.name, run, p.app, aumid});
    }
    size_t pinnedEnd = tiles.size();
    auto pinned = [](int b, const std::wstring& e, const std::wstring& aumid = L"") {
      for (auto& p : s_pins)
        if (b >= 0 ? p.builtin == b : (!e.empty() && !_wcsicmp(p.exe.c_str(), e.c_str())) || (!aumid.empty() && PinAumid(p) == Lower(aumid))) return true;
      return false;
    };
    for (int i = 0; i < (int)s_apps.size(); i++)
      if (s_running[i] && !pinned(i, L"")) tiles.push_back({AppTile, -1, i, L"", s_apps[i].name, true});
    for (auto& o : s_others)
      if (!pinned(-1, o.exe, o.aumid)) tiles.push_back({AppTile, -1, -1, o.exe, o.name, true, L"", o.aumid});
    if (tiles.size() > pinnedEnd) tiles.insert(tiles.begin() + pinnedEnd, Tile{Divider});
    tiles.push_back({Divider});
    tiles.push_back({TrashTile, -1, -1, L"", L"Trash"});
    if (hot >= (int)tiles.size()) hot = -1;
    if (bounce >= (int)tiles.size()) bounce = -1;
    previewWait = -1;
    if (s_preview.visible) {  // tiles may have moved: follow the app the panel belongs to
      int f = -1;
      for (int i = 0; i < (int)tiles.size() && f < 0; i++)
        if (tiles[i].kind == AppTile && tiles[i].running && tiles[i].builtin == s_preview.builtin &&
            (tiles[i].builtin >= 0 || PreviewKey(tiles[i]) == s_preview.key)) f = i;
      if (f < 0) s_preview.Close(); else s_preview.tile = f;
    }
  }
  static std::wstring PreviewKey(const Tile& t) { return t.builtin >= 0 ? L"" : WindowKey(t.exe, t.app.empty() ? L"" : t.aumid); }
  bool Previewable(int i) const {
    return i >= 0 && i < (int)tiles.size() && tiles[i].kind == AppTile && tiles[i].running && tiles[i].builtin != 1;
  }
  void ShowPreview(int i) {
    s_preview.Open(i, tiles[i].builtin, PreviewKey(tiles[i]), x + slots[i].cx);
    Render();  // the name label gives way to the panel
  }
  // Windows-taskbar timing: the first preview waits out a short hover; once one is up, others follow the pointer.
  void PreviewHover(int nh) {
    if (nh != previewMute) previewMute = -1;
    if (nh >= 0 && nh == previewMute) return;
    if (s_preview.visible) {
      if (nh < 0 || nh == s_preview.tile) return;  // gaps, and the way up to the panel, are the panel's own timer
      if (Previewable(nh)) ShowPreview(nh); else { s_preview.Close(); Render(); }
      return;
    }
    if (!Previewable(nh)) { previewWait = -1; KillTimer(hwnd, 4); return; }
    if (nh != previewWait) { previewWait = nh; SetTimer(hwnd, 4, 450, nullptr); }
  }
  ID2D1Bitmap* ExeIcon(D2DRT* rt, const std::wstring& exe) {
    auto it = exeIcons.find(exe);
    if (it != exeIcons.end()) return it->second;
    HICON hi = nullptr;
    // PrivateExtractIcons scales the best icon in the file to 128 px; jumbo shell icons pad small ones instead.
    ID2D1Bitmap* b = nullptr;
    if (PrivateExtractIconsW(exe.c_str(), 0, 128, 128, &hi, nullptr, 1, LR_DEFAULTCOLOR) == 1 && hi) { b = HIconBitmap(rt, hi); DestroyIcon(hi); }
    exeIcons[exe] = b;
    return b;
  }
  // Icon of an "app:" pin (Store apps have no exe icon), from the same shell source as the Applications view.
  ID2D1Bitmap* PinAppIcon(D2DRT* rt, const std::wstring& path) {
    std::wstring key = L"app:" + path;
    auto it = exeIcons.find(key);
    if (it != exeIcons.end()) return it->second;
    HBITMAP hb = ShellIconHb(path, (int)std::ceil(BASE * MAG * G.scale));
    ID2D1Bitmap* b = HBitmapBitmap(rt, hb);
    if (hb) DeleteObject(hb);
    exeIcons[key] = b;
    return b;
  }
  void Compute() {
    slots.clear();
    std::vector<float> sizes;
    float base = 0, gapW = dropAt >= 0 ? BASE + GAP : 0;
    for (auto& t : tiles) { float s = t.kind == Divider ? 1 : BASE; sizes.push_back(s); base += s + GAP; }
    base += gapW;
    // Magnify icons near the cursor with a cosine falloff over ~3 icons.
    float baseL = w / 2 - (base - GAP) / 2, cur = baseL;
    std::vector<float> centers;
    for (size_t i = 0; i < sizes.size(); i++) { if ((int)i == dropAt) cur += gapW; centers.push_back(cur + sizes[i] / 2); cur += sizes[i] + GAP; }
    float total = gapW;
    for (size_t i = 0; i < sizes.size(); i++) {
      if (tiles[i].kind != Divider && mouseX >= 0) {
        float d = std::abs(mouseX - centers[i]) / (BASE * 2.6f);
        if (d < 1) sizes[i] = BASE * (1 + (MAG - 1) * (0.5f + 0.5f * std::cos(d * 3.14159f)));
      }
      total += sizes[i] + (tiles[i].kind == Divider ? GAP * 2 : GAP);
    }
    total -= GAP;
    float L = w / 2 - total / 2;
    cur = L;
    for (size_t i = 0; i < sizes.size(); i++) {
      if ((int)i == dropAt) cur += gapW;
      float g = tiles[i].kind == Divider ? GAP * 2 : GAP;
      if (tiles[i].kind == Divider) { slots.push_back({cur + g / 2, sizes[i]}); cur += sizes[i] + g; continue; }
      slots.push_back({cur + sizes[i] / 2, sizes[i]});
      cur += sizes[i] + g;
    }
    pillL = L - PAD; pillR = L + total + PAD;
  }
  void Paint(D2DRT* rt) override {
    Compute();
    float bottom = h - 6, top = bottom - BASE - PAD * 2;
    RectF pill = RF(pillL, top, pillR, bottom);
    Shadow(rt, pill, RAD, 12, 0.22f, 3);
    Glass(rt, pill, RAD, D2D1::Point2F(x, y), {.blur = 6});
    for (size_t i = 0; i < tiles.size(); i++) {
      auto& sl = slots[i];
      auto& t = tiles[i];
      if (t.kind == Divider) { rt->FillRectangle(RF(sl.cx - 0.5f, top + 12, sl.cx + 0.5f, bottom - 12), Brush(rt, T.separator)); continue; }
      float s = sl.size, by = bottom - PAD - 1;
      if ((int)i == bounce) {
        float tt = (GetTickCount() - bounceStart) / 1000.f;
        if (tt < 1.2f) by -= std::abs(std::sin(tt * 3.14159f * 2.5f)) * 22 * (1 - tt / 1.2f); else bounce = -1;
      }
      RectF r = RF(sl.cx - s / 2, by - s, sl.cx + s / 2, by);
      // macOS icon artwork fills ~88% of its Dock tile; the rest is the gap between neighbours.
      float ins = s * 0.06f;
      RectF ir = RF(r.left + ins, r.top + ins, r.right - ins, r.bottom - ins);
      if (t.kind == TrashTile) DrawIcon(rt, Icon::Trash, ir);
      else if (t.builtin >= 0) DrawIcon(rt, s_apps[t.builtin].icon, ir);
      else if (auto* b = t.app.empty() ? ExeIcon(rt, t.exe) : PinAppIcon(rt, t.app)) rt->DrawBitmap(b, ir, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
      else DrawIcon(rt, Icon::Apps, ir);
      if (t.running) rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(sl.cx, bottom - 4.5f), 2, 2), Brush(rt, T.text));
      if ((int)i == hot && !(s_preview.visible && s_preview.tile == (int)i)) {
        float tw = TextWidth(t.name, 13) + 24;
        RectF tr = RF(sl.cx - tw / 2, r.top - 38, sl.cx + tw / 2, r.top - 12);
        Glass(rt, tr, 13, D2D1::Point2F(x, y), {.strong = true, .sheen = 0.5f});
        Text(rt, t.name, tr, 13, T.text, W::Regular, DWRITE_TEXT_ALIGNMENT_CENTER);
      }
    }
  }
  // Files dragged onto the Dock (dragdrop.cpp): an app opens them, the Trash recycles them, as on macOS.
  static std::wstring DropExe(const Tile& t) {
    std::wstring exe = t.exe;
    if (exe.empty() && t.builtin > 0) {
      if (t.running) if (HWND w = FindAppWindow(t.builtin, L"")) exe = ExeOf(w);
      const wchar_t* tg = s_apps[t.builtin].target;
      wchar_t found[MAX_PATH];
      if (exe.empty() && Lower(tg).ends_with(L".exe") && SearchPathW(nullptr, tg, nullptr, MAX_PATH, found, nullptr)) exe = found;
    }
    // Store apps can't be started from their exe under WindowsApps; Finder's tile is File Explorer itself.
    if (t.builtin == 0 || Lower(exe).find(L"\\windowsapps\\") != std::wstring::npos) return L"";
    return exe;
  }
  DropSpot DropAt(float sx, float sy) {
    float lx = sx - x, ly = sy - y;
    bool inPill = lx >= pillL && lx <= pillR && ly >= h - 6 - BASE - PAD * 2 - 30;
    float mx = inPill ? lx : -1;
    int nh = inPill ? HitIcon(lx, ly) : -1;
    if (mx != mouseX || nh != hot) { mouseX = mx; hot = nh; Render(); }  // magnify and name the icon under the files
    if (nh < 0) return {};
    if (tiles[nh].kind == TrashTile) return {L"", true};
    return {DropExe(tiles[nh])};
  }
  void InitDrop() {
    DropRegister(hwnd, [this](float sx, float sy, HWND) { return DropAt(sx, sy); },
                 [this] { if (mouseX >= 0 || hot >= 0) { mouseX = -1; hot = -1; Render(); } });
  }
  int HitIcon(float mx, float my) {
    if (my < h - 6 - BASE * MAG - PAD * 2) return -1;
    for (size_t i = 0; i < slots.size(); i++)
      if (tiles[i].kind != Divider && std::abs(mx - slots[i].cx) <= slots[i].size / 2 + GAP / 2) return (int)i;
    return -1;
  }
  // The front window when the button went down on tile downTile (the Dock never takes focus, so it's the user's app).
  HWND downFg = nullptr;
  int downTile = -1;
  // As on the Windows taskbar: clicking the icon of the app in front minimizes its front window (genie plays from the
  // minimize event). Sent as SC_MINIMIZE so players and games get the minimize they expect. Windows of an elevated app
  // refuse it (UIPI), so the Dock beeps.
  HWND clickMin = nullptr;  // the window an icon click last minimized: the next click on that icon restores it
  static bool TileOwns(const Tile& t, HWND w) {
    std::wstring key = WindowKey(t.exe, t.app.empty() ? L"" : t.aumid);
    return t.builtin >= 0 ? IsQuitTarget((size_t)t.builtin, w) : IsExeWindow(key, w);
  }
  bool MinimizeIfFront(const Tile& t, HWND fg) {
    if (!fg || !IsWindow(fg)) return false;
    HWND w = GetAncestor(fg, GA_ROOTOWNER);  // a dialog in front: minimize the window that owns it
    if (!w || IsIconic(w) || !PreviewableWindow(w) || !TileOwns(t, w)) return false;
    if (!(GetWindowLongW(w, GWL_STYLE) & (WS_MINIMIZEBOX | WS_SYSMENU))) return false;
    if (!PostMessageW(w, WM_SYSCOMMAND, SC_MINIMIZE, 0) && !ShowWindowAsync(w, SW_MINIMIZE)) { MessageBeep(MB_ICONWARNING); return true; }
    clickMin = w;
    return true;
  }
  // macOS: clicking a running app brings its window forward; only a launch bounces.
  void Open(const Tile& t, int idx) {
    if (t.kind == TrashTile) { LaunchApp(Icon::Trash); return; }
    HWND fg = idx >= 0 && idx == downTile ? downFg : nullptr;  // only a real click minimizes, not the menu's Show
    downFg = nullptr; downTile = -1;
    if (t.running && t.builtin != 1 && MinimizeIfFront(t, fg)) return;
    if (t.running && t.builtin != 1) {
      // Windows moves a minimized window to the bottom of the Z-order, so in an app with several windows the top one
      // would come forward instead of the one the last click minimized.
      HWND wnd = clickMin && IsWindow(clickMin) && IsIconic(clickMin) && TileOwns(t, clickMin) ? clickMin : nullptr;
      if (wnd) clickMin = nullptr;
      if (!wnd) wnd = FindAppWindow(t.builtin, WindowKey(t.exe, t.app.empty() ? L"" : t.aumid));
      if (wnd) {
        if (GenieRestore(wnd)) return;
        if (IsIconic(wnd)) ShowWindow(wnd, SW_RESTORE);
        SetForegroundWindow(wnd);
        return;
      }
    }
    if (idx >= 0 && !t.running) { bounce = idx; bounceStart = GetTickCount(); SetTimer(hwnd, 3, 16, nullptr); }
    // The Dock's Finder is a shortcut to File Explorer; menus and Spotlight still open LarpOS's own Finder.
    if (t.builtin == 0) Launch(L"explorer.exe");
    else if (t.builtin >= 0) LaunchApp(s_apps[t.builtin].icon);
    else if (!t.app.empty()) LaunchAppPath(t.app);
    else Launch(t.exe);
  }
  void PinsChanged() { SavePins(); RefreshRunning(); Rebuild(); Render(); }
  // Pin p at index at (end of the pinned apps if out of range); an app already in the Dock moves there instead.
  void AddPin(Pin p, int at = -1) {
    int cur = PinIndex(p);
    if (cur == 0) return;  // Finder stays first
    if (cur > 0) { s_pins.erase(s_pins.begin() + cur); if (at > cur) at--; }
    if (at < 1 || at > (int)s_pins.size()) at = (int)s_pins.size();
    s_pins.insert(s_pins.begin() + at, std::move(p));
    PinsChanged();
  }
  void RemovePin(const Pin& p) {
    int i = PinIndex(p);
    if (i > 0) { s_pins.erase(s_pins.begin() + i); PinsChanged(); }
  }
  void TogglePin(const Tile& t) {
    if (t.pin >= 0) { s_pins.erase(s_pins.begin() + t.pin); PinsChanged(); return; }
    // Store apps can't be started from their exe under WindowsApps: keep them by AppsFolder ID.
    if (t.builtin < 0 && !t.aumid.empty() && Lower(t.exe).find(L"\\windowsapps\\") != std::wstring::npos)
      AddPin({-1, L"", t.name, L"shell:AppsFolder\\" + t.aumid});
    else AddPin({t.builtin, t.exe, t.name});
  }
  // Drag from the Applications view: open a gap at the drop position while the pointer is over the Dock.
  // sx, sy in screen DIPs; returns whether a drop there would pin.
  bool DragHover(float sx, float sy) {
    float lx = sx - x, ly = sy - y;
    bool over = ly >= h - 6 - BASE - PAD * 2 - 40 && ly <= h + 8 && lx >= pillL - 60 && lx <= pillR + 60;
    int at = -1;
    if (over) {  // insertion point among the pinned apps, from their resting (unmagnified, gapless) centres
      float sm = mouseX; int sd = dropAt;
      mouseX = -1; dropAt = -1; Compute();
      at = 1;
      for (int i = 1; i < (int)s_pins.size() && i < (int)slots.size(); i++) if (slots[i].cx < lx) at = i + 1;
      mouseX = sm; dropAt = sd;
    }
    float mx = over ? lx : -1;
    if (at != dropAt || mx != mouseX) { dropAt = at; mouseX = mx; hot = -1; Render(); }
    return over;
  }
  int DragEnd() {  // the pin index to drop at, or -1 when the pointer left the Dock
    int at = dropAt;
    dropAt = -1; mouseX = -1;
    Render();
    return at;
  }
  void OnMouse(UINT m, float mx, float my, WPARAM) override {
    if (m == WM_MOUSELEAVE) { mouseX = -1; hot = -1; previewWait = previewMute = -1; KillTimer(hwnd, 4); Render(); return; }
    bool inPill = mx >= pillL && mx <= pillR && my >= h - 6 - BASE - PAD * 2 - 30;
    mouseX = inPill ? mx : -1;
    int nh = inPill ? HitIcon(mx, my) : -1;
    hot = nh;
    if (m == WM_MOUSEMOVE) PreviewHover(nh);
    if (m == WM_LBUTTONDOWN || m == WM_LBUTTONUP || m == WM_RBUTTONUP) {
      s_preview.Close();
      previewWait = -1; KillTimer(hwnd, 4);
      previewMute = nh;  // as on the taskbar: no preview again until the pointer leaves this icon
    }
    if (m == WM_LBUTTONDOWN) { downFg = GetForegroundWindow(); downTile = nh; }
    if (m == WM_LBUTTONUP && nh >= 0) { CloseMissionControlNow(); Open(tiles[nh], nh); }  // as on macOS, a Dock click leaves Mission Control
    if (m == WM_RBUTTONUP && nh >= 0 && tiles[nh].kind == AppTile) {
      Tile t = tiles[nh];
      std::vector<MenuItem> items;
      // macOS lists the app's open windows at the top of its Dock menu.
      float mw = 140;
      if (Previewable(nh)) {
        std::vector<HWND> wins = AppWindows(t.builtin, PreviewKey(t));
        HWND fg = GetForegroundWindow();
        for (size_t k = 0; k < wins.size() && k < 12; k++) {
          wchar_t tt[256] = L""; GetWindowTextW(wins[k], tt, 256);
          std::wstring s = tt;
          if (s.size() > 48) s = s.substr(0, 47) + L"\u2026";
          mw = std::max(mw, std::min(320.f, TextWidth(s, 13) + 56));
          HWND wh = wins[k];
          items.push_back({s, L"", [wh] { BringWindowForward(wh); }, false, true, wh == fg});
        }
        if (!items.empty()) items.push_back({L"", L"", nullptr, true});
      }
      items.push_back({t.running ? L"Show" : L"Open", L"", [this, t] { Open(t, -1); }});
      if (t.builtin != 0) {  // Finder can't leave the Dock
        items.push_back({L"", L"", nullptr, true});
        items.push_back({L"Keep in Dock", L"", [this, t] { TogglePin(t); }, false, true, t.pin >= 0});
      }
      items.push_back({L"", L"", nullptr, true});
      items.push_back({L"Quit", L"", [t] { if (t.builtin >= 0) CloseAppWindows(t.builtin); else CloseExeWindows(WindowKey(t.exe, t.app.empty() ? L"" : t.aumid)); }, false, t.running});
      float mh = 10;
      for (auto& it : items) mh += it.separator ? 11 : 22;
      ShowMenu(x + slots[nh].cx - mw / 2 + 10, y + h - 6 - BASE - PAD * 2 - 8 - mh, items, mw);
    }
    Render();
  }
  // Tile wp for tests\live.cpp: bits 0-7 built-in app index (0xFF = other exe), bit 8-11 kind, bit 12 pinned,
  // bit 13 running, bits 16-31 centre x in DIPs within the Dock window with no magnification. tests\live.cpp
  // posts these back as input, and Windows auto-converts posted input to the window's DPI space, so DIPs (not
  // physical px) are the right unit here.
  LRESULT OnTestQuery(WPARAM wp, LPARAM lp) override {
    if (wp == 98 || wp == 99) return Surface::OnTestQuery(wp, lp);  // scales
    if (wp >= tiles.size()) return -1;
    float saved = mouseX; mouseX = -1; Compute();
    float cx = slots[wp].cx;
    mouseX = saved; Compute();
    auto& t = tiles[wp];
    return LRESULT(t.builtin >= 0 ? t.builtin & 0xFF : 0xFF) | LRESULT(t.kind) << 8 | LRESULT(t.pin >= 0) << 12 |
           LRESULT(t.running) << 13 | LRESULT(std::lround(cx) & 0xFFFF) << 16;
  }
  void OnTimer(UINT_PTR id) override {
    if (id == 3) { if (bounce < 0) KillTimer(hwnd, 3); Render(); return; }
    if (id == 4) {
      KillTimer(hwnd, 4);
      if (previewWait >= 0 && previewWait == hot && Previewable(hot)) ShowPreview(hot);
      previewWait = -1;
      return;
    }
    RefreshRunning(); Rebuild(); Render();
  }
};
static Dock s_dock;
static int DockTileUnderCursor() {
  if (!s_dock.visible) return -1;
  POINT p; GetCursorPos(&p);
  float mx = p.x / s_dock.Sc() - s_dock.x, my = p.y / s_dock.Sc() - s_dock.y;
  if (mx < s_dock.pillL || mx > s_dock.pillR || my > s_dock.h) return -1;
  return s_dock.HitIcon(mx, my);
}
static float DockDpiScale() { return s_dock.dpiScale; }
static float DockPillTop() { return s_dock.y + s_dock.h - 6 - s_dock.BASE - s_dock.PAD * 2; }
static void DockSpan(float* l, float* r) {
  if (s_dock.w > 0) { *l = s_dock.x; *r = s_dock.x + s_dock.w; } else { *l = 0; *r = G.sw(); }
}
HWND DockWindow() { return s_dock.hwnd; }
// For the genie (genie.cpp): h's app icon at rest (no magnification), or the Trash end of the Dock, as macOS puts
// minimized windows there when their app has no icon. Also while the Dock is hidden for a full-screen app.
bool DockIconRectFor(HWND h, RECT* r) {
  Dock& d = s_dock;
  if (d.tiles.empty()) return false;
  float saved = d.mouseX;
  d.mouseX = -1; d.Compute();
  int at = -1, trash = -1;
  for (int i = 0; i < (int)d.tiles.size() && at < 0; i++) {
    const Dock::Tile& t = d.tiles[i];
    if (t.kind == Dock::TrashTile) trash = i;
    if (t.kind == Dock::AppTile && t.running && (t.builtin >= 0 ? IsQuitTarget((size_t)t.builtin, h) : IsExeWindow(Dock::PreviewKey(t), h))) at = i;
  }
  if (at < 0) at = trash >= 0 ? trash : (int)d.tiles.size() - 1;
  float s = d.BASE, ins = s * 0.06f, cx = d.x + d.slots[at].cx, bottom = d.y + d.h - 6 - d.PAD - 1;
  d.mouseX = saved; d.Compute();
  float sc = d.Sc();
  auto px = [sc](float v) { return (LONG)std::lround(v * sc); };
  *r = {px(cx - s / 2 + ins), px(bottom - s + ins), px(cx + s / 2 - ins), px(bottom - ins)};
  return true;
}

// ---------- Mission Control ----------
// Ctrl+Up (macOS's shortcut) or "Mission Control" in Spotlight: every window on the pointer's display flies out of its
// place into a non-overlapping layout over the wallpaper. Click a window to bring it forward; click the wallpaper, press
// Esc or Ctrl+Up again to put everything back. Minimized windows stay in the Dock, as on macOS.

// One scale for every window (so their relative sizes stay readable), as large as fits; rows keep the windows' top-to-
// bottom order and each row their left-to-right order. Returns the slots in the order of wins.
std::vector<RECT> McLayout(const std::vector<RECT>& wins, RECT area, int gap, float maxScale) {
  int n = (int)wins.size();
  std::vector<RECT> out(n);
  if (!n) return out;
  float W = float(area.right - area.left), H = float(area.bottom - area.top);
  auto cy = [&](int i) { return (wins[i].top + wins[i].bottom) / 2.f; };
  auto cx = [&](int i) { return (wins[i].left + wins[i].right) / 2.f; };
  std::vector<int> byY(n);
  for (int i = 0; i < n; i++) byY[i] = i;
  std::stable_sort(byY.begin(), byY.end(), [&](int a, int b) { return cy(a) < cy(b); });
  float bestS = -1;
  std::vector<std::vector<int>> best;
  for (int rows = 1; rows <= n; rows++) {
    int per = (n + rows - 1) / rows;
    if ((n + per - 1) / per != rows) continue;  // same split as a smaller row count
    std::vector<std::vector<int>> rs;
    for (int k = 0; k < n; k += per) {
      std::vector<int> r(byY.begin() + k, byY.begin() + std::min(n, k + per));
      std::stable_sort(r.begin(), r.end(), [&](int a, int b) { return cx(a) < cx(b); });
      rs.push_back(r);
    }
    float s = maxScale, sumH = 0;
    for (auto& r : rs) {
      float sumW = 0, mh = 0;
      for (int i : r) { sumW += float(wins[i].right - wins[i].left); mh = std::max(mh, float(wins[i].bottom - wins[i].top)); }
      if (sumW > 0) s = std::min(s, (W - gap * (r.size() - 1.f)) / sumW);
      sumH += mh;
    }
    if (sumH > 0) s = std::min(s, (H - gap * (rs.size() - 1.f)) / sumH);
    if (s > bestS * 1.02f) { bestS = s; best = rs; }  // a clearly bigger picture is worth another row
  }
  float s = std::max(bestS, 0.01f), total = gap * (best.size() - 1.f);
  for (auto& r : best) { float mh = 0; for (int i : r) mh = std::max(mh, float(wins[i].bottom - wins[i].top)); total += mh * s; }
  float y = area.top + (H - total) / 2;
  for (auto& r : best) {
    float mh = 0, rw = gap * (r.size() - 1.f);
    for (int i : r) { mh = std::max(mh, float(wins[i].bottom - wins[i].top) * s); rw += float(wins[i].right - wins[i].left) * s; }
    float x = area.left + (W - rw) / 2;
    for (int i : r) {
      float ww = float(wins[i].right - wins[i].left) * s, hh = float(wins[i].bottom - wins[i].top) * s;
      float t = y + (mh - hh) / 2;
      out[i] = {std::lround(x), std::lround(t), std::lround(x + ww), std::lround(t + hh)};
      x += ww + gap;
    }
    y += mh + gap;
  }
  return out;
}
// The windows Mission Control shows: the taskbar's, plus LarpOS's own Finder and About windows.
static bool McWindow(HWND h) {
  if (IsIconic(h)) return false;
  if (PreviewableWindow(h)) return true;
  DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
  if (pid != GetCurrentProcessId() || !IsWindowVisible(h) || GetWindow(h, GW_OWNER)) return false;
  wchar_t cls[32] = L""; GetClassNameW(h, cls, 32);
  LONG ex = GetWindowLongW(h, GWL_EXSTYLE);
  return !wcscmp(cls, L"LarpOSSurface") && !(ex & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) && GetWindowTextLengthW(h) > 0;
}
static auto& s_mcIcons = *new std::map<std::wstring, HBITMAP>;  // app icons by exe, kept between openings

struct MissionControl : Surface {
  struct Card { HWND h = nullptr; std::wstring title, exe; HTHUMBNAIL th = nullptr; RECT src{}, from{}, to{}; };  // from/to: px in the display
  std::vector<Card> cards;
  HWND host = nullptr;  // DWM draws the thumbnails into this click-through window above the wallpaper
  RECT mon{};
  int hot = -1, pick = -1;
  bool closing = false, demo = false;
  float prog = 0, from = 0;  // 0 = windows in place, 1 = laid out
  ULONGLONG t0 = 0;
  static constexpr float kOpenMs = 280, kCloseMs = 230;
  static constexpr float LBL = 40;  // room under each window for its app icon and, when pointed at, its title (DIPs)
  void Init() {
    Create(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, true);  // takes the keyboard (Esc, arrows) but stays out of Alt+Tab
    if (!hwnd) return;
    sysBackdrop = false;
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = [](HWND h, UINT m, WPARAM wp, LPARAM lp) -> LRESULT {
      if (m == WM_NCHITTEST) return HTTRANSPARENT;
      if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
      return DefWindowProcW(h, m, wp, lp);
    };
    wc.hInstance = g_inst;
    wc.lpszClassName = L"LarpOSThumbHost";
    RegisterClassExW(&wc);  // already registered by the Dock's window previews: fine
    // Owned by the wallpaper window, so activating that (focus, a click) can never raise it over the thumbnails.
    host = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST, L"LarpOSThumbHost", L"",
                           WS_POPUP, 0, 0, 1, 1, hwnd, nullptr, g_inst, nullptr);
  }
  void SetAlpha(float a) {
    alpha = (BYTE)std::clamp(std::lround(a * 255), 0L, 255L);
    if (!hwnd || !visible) return;
    BLENDFUNCTION bf{AC_SRC_OVER, 0, alpha, AC_SRC_ALPHA};
    UpdateLayeredWindow(hwnd, nullptr, nullptr, nullptr, nullptr, nullptr, 0, &bf, ULW_ALPHA);
  }
  RectF Dip(const RECT& r) const { float s = Sc(); return RF(r.left / s, r.top / s, r.right / s, r.bottom / s); }
  RECT AreaPx() const {
    float s = Sc();
    LONG W = mon.right - mon.left, H = mon.bottom - mon.top;
    LONG bottom = H - LONG(48 * s);
    float dockTop = DockPillTop() * s_dock.Sc() - mon.top;  // the Dock stays up, as on macOS; keep the windows clear of it
    if (s_dock.visible && dockTop > 0 && dockTop < H) bottom = std::min(bottom, LONG(dockTop - 16 * s));
    return {LONG(48 * s), LONG((MBH + 28) * s), W - LONG(48 * s), bottom - LONG(LBL * s)};
  }
  void Gather(HMONITOR hm) {
    struct Ctx { HMONITOR m; std::vector<HWND> v; } c{hm, {}};
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
      auto* c = (Ctx*)lp;
      if (h != GetAncestor(h, GA_ROOT) || !McWindow(h)) return TRUE;
      if (MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST) == c->m) c->v.push_back(h);
      return TRUE;
    }, (LPARAM)&c);
    std::reverse(c.v.begin(), c.v.end());  // bottom of the Z-order first: DWM draws later thumbnails on top
    for (HWND h : c.v) {
      if (h == hwnd) continue;
      Card cd; cd.h = h;
      RECT wr{}, fr{};
      GetWindowRect(h, &wr);
      if (FAILED(DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS, &fr, sizeof(fr)))) fr = wr;
      if (FAILED(DwmRegisterThumbnail(host, h, &cd.th))) continue;
      SIZE sz{};
      DwmQueryThumbnailSourceSize(cd.th, &sz);
      // The visible frame, without the invisible resize borders, in the thumbnail's source pixels.
      cd.src = {std::max(0L, fr.left - wr.left), std::max(0L, fr.top - wr.top), std::min(sz.cx, fr.right - wr.left), std::min(sz.cy, fr.bottom - wr.top)};
      if (cd.src.right - cd.src.left < 16 || cd.src.bottom - cd.src.top < 16) { DwmUnregisterThumbnail(cd.th); continue; }
      cd.from = {fr.left - mon.left, fr.top - mon.top, fr.left - mon.left + (cd.src.right - cd.src.left), fr.top - mon.top + (cd.src.bottom - cd.src.top)};
      wchar_t t[256] = L""; GetWindowTextW(h, t, 256); cd.title = t;
      cd.exe = AppExeOf(h);
      if (!cd.exe.empty() && !s_mcIcons.count(cd.exe)) s_mcIcons[cd.exe] = ShellIconHb(cd.exe, (int)std::ceil(28 * G.scale));
      cards.push_back(cd);
    }
  }
  void Arrange() {
    std::vector<RECT> r;
    for (auto& c : cards) r.push_back(c.from);
    std::vector<RECT> to = McLayout(r, AreaPx(), (int)std::lround(LBL * Sc()), 0.8f);
    for (size_t i = 0; i < cards.size(); i++) cards[i].to = to[i];
  }
  void Open() {
    if (!hwnd || !host || visible) return;
    POINT pt; GetCursorPos(&pt);
    HMONITOR hm = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{sizeof(mi)};
    if (!GetMonitorInfoW(hm, &mi)) return;
    mon = mi.rcMonitor;
    dpiScale = (mi.dwFlags & MONITORINFOF_PRIMARY) ? 0 : MonitorScale(hm);  // lay out at the pointer display's scale
    CloseMenu(); CloseStatusMenu(); s_preview.Close();
    if (SpotlightVisible()) ShowSpotlight(false);
    CloseNotificationCenter();
    cards.clear(); hot = pick = -1; closing = false; demo = false;
    Gather(hm);
    Arrange();
    float s = Sc();
    alpha = 0;
    Move(mon.left / s, mon.top / s, (mon.right - mon.left) / s, (mon.bottom - mon.top) / s);
    Show(true);
    if (!SetForegroundWindow(hwnd)) {
      DWORD fgT = GetWindowThreadProcessId(GetForegroundWindow(), nullptr), me = GetCurrentThreadId();
      if (fgT && fgT != me && AttachThreadInput(me, fgT, TRUE)) { SetForegroundWindow(hwnd); AttachThreadInput(me, fgT, FALSE); }
    }
    SetFocus(hwnd);
    // Stacking after activation (which raises this window): wallpaper, then the thumbnails, then the Dock on top.
    SetWindowPos(host, HWND_TOPMOST, mon.left, mon.top, mon.right - mon.left, mon.bottom - mon.top, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    if (s_dock.visible) SetWindowPos(s_dock.hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    from = 0; prog = 0; t0 = GetTickCount64();
    Apply(0);
    SetTimer(hwnd, 1, 8, nullptr);
  }
  static float Ease(float p) { return 1 - (1 - p) * (1 - p) * (1 - p); }
  void Apply(float p) {
    prog = p;
    float e = Ease(p);
    SetAlpha(e);
    for (auto& c : cards) {
      if (!c.th) continue;
      DWM_THUMBNAIL_PROPERTIES tp{};
      tp.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_RECTSOURCE | DWM_TNP_VISIBLE | DWM_TNP_OPACITY | DWM_TNP_SOURCECLIENTAREAONLY;
      auto lerp = [e](LONG a, LONG b) { return (LONG)std::lround(a + (b - a) * e); };
      tp.rcDestination = {lerp(c.from.left, c.to.left), lerp(c.from.top, c.to.top), lerp(c.from.right, c.to.right), lerp(c.from.bottom, c.to.bottom)};
      tp.rcSource = c.src; tp.fVisible = TRUE; tp.opacity = 255; tp.fSourceClientAreaOnly = FALSE;
      DwmUpdateThumbnailProperties(c.th, &tp);
    }
  }
  void Dismiss(int i) {
    if (!visible || closing) return;
    closing = true; pick = i; hot = -1;
    from = prog; t0 = GetTickCount64();
    Render();  // drop the hover ring and title before the windows fly back
    if (pick >= 0 && pick < (int)cards.size()) {
      Card& c = cards[pick];
      // Re-registered last, so it flies back above the others while the real window comes forward underneath.
      if (c.th) { DwmUnregisterThumbnail(c.th); c.th = nullptr; DwmRegisterThumbnail(host, c.h, &c.th); }
      BringWindowForward(c.h);
    }
    if (s_dock.visible) SetWindowPos(s_dock.hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);  // a click raised this window
    Apply(prog);
    SetTimer(hwnd, 1, 8, nullptr);
  }
  void Finish() {
    if (hwnd) KillTimer(hwnd, 1);
    for (auto& c : cards) if (c.th) DwmUnregisterThumbnail(c.th);
    cards.clear(); hot = pick = -1; closing = false;
    if (host) ShowWindow(host, SW_HIDE);
    if (visible) Show(false);
    alpha = 255;
  }
  void OnTimer(UINT_PTR id) override {
    if (id != 1) return;
    float el = float(GetTickCount64() - t0);
    if (!closing) {
      float p = std::min(1.f, el / kOpenMs);
      Apply(p);
      if (p >= 1) KillTimer(hwnd, 1);
    } else {
      float p = std::max(0.f, from - el / kCloseMs);
      Apply(p);
      if (p <= 0) Finish();
    }
  }
  int HitCard(float mx, float my) const {
    for (int i = (int)cards.size() - 1; i >= 0; i--) {
      RectF r = Dip(cards[i].to);
      if (mx >= r.left - 6 && mx <= r.right + 6 && my >= r.top - 6 && my <= r.bottom + LBL - 6) return i;
    }
    return -1;
  }
  void OnMouse(UINT m, float mx, float my, WPARAM) override {
    if (closing) return;
    int nh = m == WM_MOUSELEAVE ? -1 : HitCard(mx, my);
    if (nh != hot) { hot = nh; Render(); }
    if (m == WM_LBUTTONUP) Dismiss(nh);
  }
  void OnKey(UINT m, WPARAM wp, LPARAM) override {
    if (m != WM_KEYDOWN || closing) return;
    if (wp == VK_ESCAPE) { Dismiss(-1); return; }
    if (wp == VK_RETURN || wp == VK_SPACE) { Dismiss(hot); return; }
    if (wp != VK_LEFT && wp != VK_RIGHT && wp != VK_UP && wp != VK_DOWN) return;
    if (cards.empty()) return;
    if (hot < 0) { hot = 0; Render(); return; }
    // The nearest window in the arrow's direction, by centre.
    RectF a = Dip(cards[hot].to);
    float ax = (a.left + a.right) / 2, ay = (a.top + a.bottom) / 2, bestD = 1e9f;
    int best = hot;
    for (int i = 0; i < (int)cards.size(); i++) {
      if (i == hot) continue;
      RectF b = Dip(cards[i].to);
      float dx = (b.left + b.right) / 2 - ax, dy = (b.top + b.bottom) / 2 - ay;
      bool ok = wp == VK_LEFT ? dx < -1 : wp == VK_RIGHT ? dx > 1 : wp == VK_UP ? dy < -1 : dy > 1;
      float along = (wp == VK_LEFT || wp == VK_RIGHT) ? std::fabs(dx) : std::fabs(dy);
      float across = (wp == VK_LEFT || wp == VK_RIGHT) ? std::fabs(dy) : std::fabs(dx);
      float d = along + across * 2;
      if (ok && d < bestD) { bestD = d; best = i; }
    }
    if (best != hot) { hot = best; Render(); }
  }
  void OnActivate(bool active) override { if (!active && visible && !closing) Dismiss(-1); }  // Alt+Tab, Win key
  // tests: wp 1 = windows shown, 2 = 1 when the thumbnails sit above the wallpaper window and the Dock above both.
  LRESULT OnTestQuery(WPARAM wp, LPARAM lp) override {
    if (wp == 1) return (LRESULT)cards.size();
    if (wp == 2) {
      int me = -1, th = -1, dk = -1, i = 0;
      for (HWND h = GetTopWindow(nullptr); h; h = GetWindow(h, GW_HWNDNEXT), i++) {
        if (h == hwnd) me = i; else if (h == host) th = i; else if (h == s_dock.hwnd) dk = i;
      }
      return me >= 0 && th >= 0 && th < me && (!s_dock.visible || dk < th);
    }
    return Surface::OnTestQuery(wp, lp);
  }
  void Demo() {  // --snapshot: stand-in windows (no DWM there)
    demo = true; cards.clear(); hot = 1;
    mon = {0, 0, G.screenW, G.screenH};
    float s = G.scale;
    struct D { const wchar_t* t; float l, tp, w, h; } d[] = {
        {L"Finder \u2013 Documents", 180, 120, 900, 560}, {L"LarpOS \u2013 GitHub", 520, 200, 1100, 700},
        {L"Notes", 1250, 90, 420, 520}, {L"Terminal", 120, 560, 640, 400}, {L"Mail \u2013 Inbox", 900, 420, 820, 560}};
    for (auto& x : d) {
      Card c; c.title = x.t;
      c.from = {LONG(x.l * s), LONG(x.tp * s), LONG((x.l + x.w) * s), LONG((x.tp + x.h) * s)};
      cards.push_back(c);
    }
    Arrange();
    Move(0, 0, G.sw(), G.sh());
  }
  void Paint(D2DRT* rt) override {
    RectF all = RF(0, 0, w, h);
    Wallpaper(rt, Origin(), all);
    rt->FillRectangle(all, Brush(rt, D2D1::ColorF(0, 0, 0, T.dark ? 0.28f : 0.16f)));
    for (int i = 0; i < (int)cards.size(); i++) {
      const Card& c = cards[i];
      RectF r = Dip(c.to);
      if (demo) {
        Shadow(rt, r, 10, 14, 0.30f, 6);
        FillRound(rt, r, 10, T.dark ? RGBAf(0x2B2B2E) : RGBAf(0xFFFFFF));
        FillRound(rt, RF(r.left, r.top, r.right, r.top + 26), 10, T.dark ? RGBAf(0x333336) : RGBAf(0xF2F2F5));
        for (int k = 0; k < 3; k++)
          rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(r.left + 14 + k * 12.f, r.top + 13), 4, 4), Brush(rt, RGBAf(k == 0 ? 0xFF5F57 : k == 1 ? 0xFEBC2E : 0x28C840)));
        for (int k = 0; k < 5; k++)
          FillRound(rt, RF(r.left + 16, r.top + 44 + k * 22.f, r.right - 16 - (k % 3) * 40.f, r.top + 52 + k * 22.f), 3, T.dark ? D2D1::ColorF(1, 1, 1, 0.12f) : D2D1::ColorF(0, 0, 0, 0.08f));
      }
      if (i == hot) StrokeRound(rt, RF(r.left - 4, r.top - 4, r.right + 4, r.bottom + 4), 12, T.accent, 3.5f);
      // App icon under the window; pointed at, a glass label with the window's title.
      Com<ID2D1Bitmap> ic;
      auto it = s_mcIcons.find(c.exe);
      if (it != s_mcIcons.end() && it->second) ic.p = HBitmapBitmap(rt, it->second);
      float cxm = (r.left + r.right) / 2, top = r.bottom + 8, isz = 24;
      if (i == hot) {
        std::wstring t = c.title;
        float tw = std::min(TextWidth(t, 13, W::Medium), std::max(60.f, (r.right - r.left) + 80) - 44);
        float pw = tw + (ic ? isz + 26 : 24);
        RectF pill = RF(cxm - pw / 2, top - 2, cxm + pw / 2, top + isz + 6);
        FillRound(rt, pill, (pill.bottom - pill.top) / 2, T.dark ? D2D1::ColorF(0.12f, 0.12f, 0.13f, 0.82f) : D2D1::ColorF(1, 1, 1, 0.88f));
        float tx = pill.left + 12;
        if (ic) { rt->DrawBitmap(ic, RF(tx, top + 1, tx + isz, top + 1 + isz)); tx += isz + 6; }
        Text(rt, t, RF(tx, pill.top, pill.right - 10, pill.bottom), 13, T.text, W::Medium);
      } else if (ic) {
        rt->DrawBitmap(ic, RF(cxm - isz / 2, top, cxm + isz / 2, top + isz));
      }
    }
  }
};
static MissionControl s_mc;
void ToggleMissionControl() { if (s_mc.visible) s_mc.Dismiss(-1); else s_mc.Open(); }
static void CloseMissionControlNow() { if (s_mc.visible) s_mc.Finish(); }

// ---------- Spotlight ----------
// app = shows in the Applications view (the Start-menu replacement); commands like Toggle Dark Mode are search-only.
struct Entry { std::wstring name, path; Icon icon = Icon::Document; bool builtin = false; std::function<void()> act; bool app = true; };
static std::vector<Entry> s_index;
static std::vector<Entry*> s_appList;  // A-Z, one per name, points into s_index
static ULONGLONG s_indexAt = 0;
static void LaunchAppPath(const std::wstring& p) {
  // Store and packaged apps launch through their AppsFolder ID; desktop apps listed by path launch directly.
  if ((INT_PTR)ShellExecuteW(nullptr, L"open", p.c_str(), nullptr, nullptr, SW_SHOWNORMAL) <= 32)
    ShellExecuteW(nullptr, L"open", L"explorer.exe", p.c_str(), nullptr, SW_SHOWNORMAL);
}
// The .exe behind an Applications entry (a path, a shortcut, or a desktop app's AppsFolder item), or "" for Store apps.
static std::wstring ResolveExe(const std::wstring& path) {
  auto isExe = [](const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return Lower(p).ends_with(L".exe") && a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
  };
  std::wstring low = Lower(path);
  if (isExe(path)) return path;
  if (low.ends_with(L".lnk")) {
    Com<IShellLinkW> sl;
    Com<IPersistFile> pf;
    wchar_t t[MAX_PATH] = L"";
    if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&sl))) &&
        SUCCEEDED(sl->QueryInterface(IID_PPV_ARGS(&pf))) && SUCCEEDED(pf->Load(path.c_str(), STGM_READ)) &&
        SUCCEEDED(sl->GetPath(t, MAX_PATH, nullptr, 0)) && isExe(t))
      return t;
    return L"";
  }
  if (!low.starts_with(L"shell:appsfolder\\")) return L"";
  std::wstring id = path.substr(17);
  // Desktop apps under a known folder are listed as "{FOLDERID}\rel\app.exe".
  if (id.size() > 39 && id[0] == L'{' && id[37] == L'}' && id[38] == L'\\') {
    KNOWNFOLDERID kf; PWSTR base = nullptr; std::wstring full;
    if (SUCCEEDED(CLSIDFromString(id.substr(0, 38).c_str(), &kf)) && SUCCEEDED(SHGetKnownFolderPath(kf, 0, nullptr, &base)))
      full = std::wstring(base) + id.substr(38);
    CoTaskMemFree(base);
    if (isExe(full)) return full;
  }
  static const PROPERTYKEY kTarget = {{0xB9B4B3FC, 0x2B51, 0x4A42, {0xB5, 0xD8, 0x32, 0x41, 0x46, 0xAF, 0xCF, 0x25}}, 2};  // System.Link.TargetParsingPath
  Com<IShellItem2> it;
  PWSTR t = nullptr; std::wstring r;
  if (SUCCEEDED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&it))) && SUCCEEDED(it->GetString(kTarget, &t)) && t) r = t;
  CoTaskMemFree(t);
  return isExe(r) ? r : L"";
}
// Start's "All apps" list, Store apps included. False if the shell folder is unavailable.
static bool IndexAppsFolder() {
  Com<IShellItem> folder;
  Com<IEnumShellItems> en;
  if (FAILED(SHCreateItemFromParsingName(L"shell:AppsFolder", nullptr, IID_PPV_ARGS(&folder))) ||
      FAILED(folder->BindToHandler(nullptr, BHID_EnumItems, IID_PPV_ARGS(&en))))
    return false;
  size_t before = s_index.size();
  IShellItem* it = nullptr;
  while (en->Next(1, &it, nullptr) == S_OK) {
    PWSTR name = nullptr, id = nullptr;
    if (SUCCEEDED(it->GetDisplayName(SIGDN_NORMALDISPLAY, &name)) && SUCCEEDED(it->GetDisplayName(SIGDN_PARENTRELATIVEPARSING, &id))) {
      std::wstring nm = name, sid = id, low = Lower(nm);
      std::wstring p = sid.find(L":\\") != std::wstring::npos || Lower(sid).starts_with(L"shell:") ? sid : L"shell:AppsFolder\\" + sid;
      if (!nm.empty() && low.find(L"uninstall") == std::wstring::npos) s_index.push_back({nm, p, Icon::Document, false, [p] { LaunchAppPath(p); }});
    }
    CoTaskMemFree(name); CoTaskMemFree(id); it->Release();
  }
  return s_index.size() > before;
}
// Recently opened apps (names), newest first: the top row of the Applications view.
static std::vector<std::wstring> s_recent;
static std::wstring RecentFile() { return DataDir() + L"\\recent-apps.txt"; }
static void LoadRecents() {
  s_recent.clear();
  if (g_snapshot) { s_recent = {L"Finder", L"Safari", L"Notes", L"Calculator", L"Terminal", L"System Settings"}; return; }
  FILE* f = nullptr;
  if (_wfopen_s(&f, RecentFile().c_str(), L"r, ccs=UTF-8") || !f) return;
  wchar_t line[512];
  while (fgetws(line, 512, f) && s_recent.size() < 6) { std::wstring s = line; while (!s.empty() && (s.back() == L'\n' || s.back() == L'\r')) s.pop_back(); if (!s.empty()) s_recent.push_back(s); }
  fclose(f);
}
static void NoteRecent(const Entry& e) {
  if (!e.app || g_snapshot) return;
  std::erase_if(s_recent, [&](auto& s) { return Lower(s) == Lower(e.name); });
  s_recent.insert(s_recent.begin(), e.name);
  if (s_recent.size() > 6) s_recent.resize(6);
  FILE* f = nullptr;
  if (_wfopen_s(&f, RecentFile().c_str(), L"w, ccs=UTF-8") || !f) return;
  for (auto& s : s_recent) fwprintf(f, L"%s\n", s.c_str());
  fclose(f);
}
// App icons come from the shell (Store apps have no .exe icon). A low-priority thread renders them after the index is
// built so the first Win press shows a full grid; anything it hasn't reached yet loads on first paint.
// Leaked on purpose: the icon loader below runs on a detached thread that can outlive main(); a destroyed mutex/map
// during CRT static destruction is an AV on quit (same teardown-race class as notify.cpp).
static auto& s_iconMx = *new std::mutex;
static auto& s_iconHb = *new std::map<std::wstring, HBITMAP>;  // nullptr = taken by the painter or no icon
// Asked for more than a legacy icon's largest size, the shell draws it inside a faint grey frame (corner alpha ~34).
static bool ShellFramed(HBITMAP hb) {
  BITMAP bm{};
  if (!GetObject(hb, sizeof(bm), &bm) || bm.bmBitsPixel != 32 || bm.bmWidth <= 0) return false;
  BITMAPINFO bi{};
  bi.bmiHeader = {sizeof(BITMAPINFOHEADER), bm.bmWidth, -bm.bmHeight, 1, 32, BI_RGB};
  std::vector<DWORD> row(bm.bmWidth);
  HDC dc = GetDC(nullptr);
  int ok = GetDIBits(dc, hb, 0, 1, row.data(), &bi, DIB_RGB_COLORS);
  ReleaseDC(nullptr, dc);
  BYTE a = BYTE(row[0] >> 24);
  return ok && a > 0 && a < 128;
}
static HBITMAP ShellIconHb(const std::wstring& path, int px) {
  Com<IShellItemImageFactory> f;
  HBITMAP hb = nullptr;
  if (FAILED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&f)))) return nullptr;
  f->GetImage({px, px}, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, &hb);
  if (hb && px > 48 && ShellFramed(hb)) { DeleteObject(hb); hb = nullptr; f->GetImage({48, 48}, SIIGBF_ICONONLY, &hb); }
  return hb;
}
static int AppIconPx() { return (int)std::ceil(56 * G.scale); }
static void WarmAppIcons() {
  if (g_snapshot) return;
  std::vector<std::wstring> paths;
  for (auto* e : s_appList) if (!e->builtin) paths.push_back(e->path);
  std::thread([paths, px = AppIconPx()] {
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    for (auto& p : paths) {
      { std::lock_guard l(s_iconMx); if (s_iconHb.count(p)) continue; }
      HBITMAP hb = ShellIconHb(p, px);
      std::lock_guard l(s_iconMx);
      if (!s_iconHb.count(p)) s_iconHb[p] = hb; else if (hb) DeleteObject(hb);
    }
    CoUninitialize();
  }).detach();
}
// The shell hands back straight (non-premultiplied) alpha; reading it as premultiplied leaves white fringes and boxes.
static ID2D1Bitmap* HBitmapBitmap(D2DRT* rt, HBITMAP hb) {
  Com<IWICBitmap> wb;
  Com<IWICFormatConverter> conv;
  ID2D1Bitmap* bmp = nullptr;
  if (hb && SUCCEEDED(G.wic->CreateBitmapFromHBITMAP(hb, nullptr, WICBitmapUseAlpha, &wb)) &&
      SUCCEEDED(G.wic->CreateFormatConverter(&conv)) &&
      SUCCEEDED(conv->Initialize(wb, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
    rt->CreateBitmapFromWicBitmap(conv, nullptr, &bmp);
  return bmp;
}
static void BuildIndex() {
  s_index.clear(); s_appList.clear();
  s_indexAt = GetTickCount64();
  for (auto& a : s_apps) { Icon ic = a.icon; s_index.push_back({a.name, L"", ic, true, [ic] { LaunchApp(ic); }, ic != Icon::Apps}); }
  s_index.push_back({L"Control Center", L"", Icon::Settings, true, [] { ToggleControlCenter(); }, false});
  s_index.push_back({L"About This PC", L"", Icon::Emblem, true, [] { ShowAbout(); }, false});
  s_index.push_back({L"Mission Control", L"", Icon::Apps, true, [] { ToggleMissionControl(); }, false});
  s_index.push_back({L"Toggle Dark Mode", L"", Icon::Settings, true, [] { ApplyTheme(!T.dark); RegenerateWallpaper(); RenderAll(); }, false});
  if (!IndexAppsFolder())
  for (int csidl : {CSIDL_COMMON_PROGRAMS, CSIDL_PROGRAMS}) {
    wchar_t base[MAX_PATH]; if (FAILED(SHGetFolderPathW(nullptr, csidl, nullptr, 0, base))) continue;
    std::vector<std::wstring> stack{base};
    while (!stack.empty()) {
      std::wstring d = stack.back(); stack.pop_back();
      WIN32_FIND_DATAW fd; HANDLE h = FindFirstFileW((d + L"\\*").c_str(), &fd);
      if (h == INVALID_HANDLE_VALUE) continue;
      do {
        std::wstring n = fd.cFileName;
        if (n == L"." || n == L"..") continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) stack.push_back(d + L"\\" + n);
        else if (Lower(n).ends_with(L".lnk")) {
          std::wstring nm = n.substr(0, n.size() - 4), low = Lower(nm);
          if (low.find(L"uninstall") != std::wstring::npos) continue;
          std::wstring p = d + L"\\" + n;
          s_index.push_back({nm, p, Icon::Document, false, [p] { Launch(p); }});
        }
      } while (FindNextFileW(h, &fd));
      FindClose(h);
    }
  }
  std::map<std::wstring, bool> seen;  // built-ins first, so their drawn icons win over same-named shortcuts
  for (auto& e : s_index) if (e.app && !seen[Lower(e.name)]) { seen[Lower(e.name)] = true; s_appList.push_back(&e); }
  std::stable_sort(s_appList.begin(), s_appList.end(), [](Entry* a, Entry* b) { return CompareStringEx(LOCALE_NAME_USER_DEFAULT, LINGUISTIC_IGNORECASE, a->name.c_str(), -1, b->name.c_str(), -1, nullptr, nullptr, 0) == CSTR_LESS_THAN; });
  LoadRecents();
  WarmAppIcons();
}
// What "Keep in Dock" stores for an Applications entry: a built-in, its exe (so the Dock can tell it's running), or,
// for Store apps, its AppsFolder ID.
static Pin PinForEntry(const Entry& e) {
  if (e.builtin) {
    for (int i = 0; i < (int)s_apps.size(); i++) if (e.name == s_apps[i].name) return {i};
    return {};
  }
  std::wstring exe = ResolveExe(e.path);
  if (!exe.empty()) return {-1, exe, e.name};
  return {-1, L"", e.name, e.path};
}
extern ID2D1DCRenderTarget* g_dcrt;  // surface.cpp's shared target; icon bitmaps made on it draw in every surface
// The icon under the pointer while an app is dragged from the Applications view to the Dock.
struct DragGhost : Surface {
  ID2D1Bitmap* bmp = nullptr;  // owned by Spotlight's icon cache
  Icon icon = Icon::Apps;
  static constexpr float S = 64, M = 10;
  void Paint(D2DRT* rt) override {
    RectF r = RF(M, M, M + S, M + S);
    if (bmp) rt->DrawBitmap(bmp, r, 0.9f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR); else DrawIcon(rt, icon, r);
  }
  LRESULT OnNcHit(float, float) override { return HTTRANSPARENT; }
  void At(float sx, float sy) {
    Move(sx - M - S / 2, sy - M - S / 2, S + M * 2, S + M * 2);
    if (!visible) {
      Show(true);
      if (hwnd) SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
  }
};
static DragGhost s_ghost;
static bool EvalExpr(const std::wstring& s, double& out) {
  size_t i = 0;
  std::function<double()> expr, term, factor;
  bool ok = true, sawOp = false;
  auto skip = [&] { while (i < s.size() && s[i] == L' ') i++; };
  factor = [&]() -> double {
    skip();
    if (i < s.size() && s[i] == L'(') { i++; double v = expr(); skip(); if (i < s.size() && s[i] == L')') i++; else ok = false; return v; }
    if (i < s.size() && s[i] == L'-') { i++; sawOp = true; return -factor(); }
    size_t st = i; while (i < s.size() && (iswdigit(s[i]) || s[i] == L'.')) i++;
    if (st == i) { ok = false; return 0; }
    return _wtof(s.substr(st, i - st).c_str());
  };
  term = [&]() -> double {
    double v = factor();
    for (;;) { skip(); if (i < s.size() && (s[i] == L'*' || s[i] == L'/' || s[i] == L'x')) { wchar_t o = s[i++]; sawOp = true; double r = factor(); v = o == L'/' ? v / r : v * r; } else return v; }
  };
  expr = [&]() -> double {
    double v = term();
    for (;;) { skip(); if (i < s.size() && (s[i] == L'+' || s[i] == L'-')) { wchar_t o = s[i++]; sawOp = true; double r = term(); v = o == L'+' ? v + r : v - r; } else return v; }
  };
  out = expr(); skip();
  return ok && sawOp && i == s.size();
}

struct Spotlight : Surface {
  std::wstring q;
  std::vector<Entry*> res;
  int sel = 0;
  bool caret = true;
  std::map<std::wstring, ID2D1Bitmap*> icons;
  const float BW = 680, BH = 56, M = 30, WH = 600;  // WH: window height, room for 9 result rows plus the shadow
  double calc = 0; bool hasCalc = false;
  // Applications view (macOS 26/27 Spotlight's app browser, which replaced Launchpad; here it also replaces Start):
  // a glass panel under the bar with a header, a Recents row, then every app A-Z. Typing filters it.
  bool apps = false;
  std::vector<Entry*> grid;
  int nRecent = 0, hot = -1;
  bool hotBtn = false;
  float scroll = 0, lastMx = -1, lastMy = -1;
  int press = -1; float pressX = 0, pressY = 0; bool dragging = false;  // tile pressed in the Applications view
  ULONGLONG hiddenAt = 0; bool hiddenApps = false;
  static constexpr int COLS = 6;
  const float AH = 520, HDR = 52, TH = 100, DV = 13;  // panel height, header, tile row, Recents divider
  float WHA() const { return M + BH + 8 + AH + 40; }   // window height in the Applications view
  float PT() const { return M + BH + 8; }
  float TW() const { return (BW - 24) / COLS; }
  float ViewTop() const { return PT() + HDR + 1; }
  float ViewBottom() const { return PT() + AH - 8; }
  bool RecentRow() const { return nRecent > 0; }
  void TilePos(int i, int& row, int& col) const {
    if (i < nRecent) { row = 0; col = i; return; }
    int j = i - nRecent; row = j / COLS + (RecentRow() ? 1 : 0); col = j % COLS;
  }
  float RowY(int row) const { return row * TH + (RecentRow() && row >= 1 ? DV : 0); }
  RectF TileRect(int i) const {
    int r, c; TilePos(i, r, c);
    float l = M + 12 + c * TW(), t = ViewTop() + 6 + RowY(r) - scroll;
    return RF(l, t, l + TW(), t + TH);
  }
  float MaxScroll() const {
    if (grid.empty()) return 0;
    int r, c; TilePos((int)grid.size() - 1, r, c);
    return std::max(0.f, RowY(r) + TH + 12 - (ViewBottom() - ViewTop()));
  }
  void BuildGrid() {
    grid.clear(); nRecent = 0; scroll = 0; hot = -1;
    if (q.empty()) {
      for (auto& n : s_recent)
        for (auto* e : s_appList) if (Lower(e->name) == Lower(n)) { grid.push_back(e); nRecent++; break; }
      if (nRecent > COLS) { grid.resize(COLS); nRecent = COLS; }
      grid.insert(grid.end(), s_appList.begin(), s_appList.end());
    } else {
      std::wstring lq = Lower(q);
      std::vector<std::pair<int, Entry*>> scored;
      for (auto* e : s_appList) {
        std::wstring ln = Lower(e->name);
        int sc = ln.starts_with(lq) ? 100 : ln.find(L" " + lq) != std::wstring::npos ? 80 : ln.find(lq) != std::wstring::npos ? 50 : 0;
        if (sc) scored.push_back({sc, e});
      }
      std::stable_sort(scored.begin(), scored.end(), [](auto& a, auto& b) { return a.first > b.first; });
      for (auto& [s, e] : scored) grid.push_back(e);
    }
    sel = grid.empty() ? -1 : 0;
  }
  void EnsureVisible() {
    if (sel < 0) return;
    int r, c; TilePos(sel, r, c);
    float top = RowY(r), viewH = ViewBottom() - ViewTop() - 12;
    if (r == 0) scroll = 0;
    else if (top < scroll) scroll = top;
    else if (top + TH > scroll + viewH) scroll = top + TH - viewH;
    scroll = std::clamp(scroll, 0.f, MaxScroll());
  }
  // Up/Down: the tile in the next row nearest the same column (the Recents row can be shorter).
  void MoveRow(int dir) {
    if (sel < 0) return;
    int r, c; TilePos(sel, r, c);
    int best = -1, bestD = 1 << 30;
    for (int i = 0; i < (int)grid.size(); i++) {
      int ri, ci; TilePos(i, ri, ci);
      if (ri == r + dir && std::abs(ci - c) < bestD) { best = i; bestD = std::abs(ci - c); }
    }
    if (best >= 0) sel = best;
  }
  int TileAt(float mx, float my) const {
    if (my < ViewTop() || my > ViewBottom() || mx < M + 12 || mx > M + BW - 12) return -1;
    for (int i = 0; i < (int)grid.size(); i++) {
      RectF t = TileRect(i);
      if (t.top > my) break;
      if (mx >= t.left && mx < t.right && my >= t.top && my < t.bottom) return i;
    }
    return -1;
  }
  D2D1_POINT_2F BtnCenter() const { return D2D1::Point2F(M + BW - 32, M + BH / 2); }
  bool OnBtn(float mx, float my) const { auto c = BtnCenter(); return (mx - c.x) * (mx - c.x) + (my - c.y) * (my - c.y) <= 19 * 19; }
  // The Applications symbol (App Store-style "A" of three rounded strokes).
  static void DrawAppsGlyph(D2DRT* rt, float cx, float cy, float s, D2D1_COLOR_F c) {
    static Com<ID2D1StrokeStyle> round;
    if (!round) G.d2d->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND), nullptr, 0, &round);
    auto* b = Brush(rt, c);
    float w = s * 0.13f;
    rt->DrawLine(D2D1::Point2F(cx + s * 0.04f, cy - s * 0.42f), D2D1::Point2F(cx - s * 0.30f, cy + s * 0.40f), b, w, round);
    rt->DrawLine(D2D1::Point2F(cx - s * 0.04f, cy - s * 0.42f), D2D1::Point2F(cx + s * 0.30f, cy + s * 0.40f), b, w, round);
    rt->DrawLine(D2D1::Point2F(cx - s * 0.44f, cy + s * 0.14f), D2D1::Point2F(cx + s * 0.44f, cy + s * 0.14f), b, w, round);
  }
  ID2D1Bitmap* AppIcon(D2DRT* rt, const std::wstring& path) {
    auto it = icons.find(path);
    if (it != icons.end()) return it->second;
    HBITMAP hb = nullptr; bool have = false;
    { std::lock_guard l(s_iconMx); auto f = s_iconHb.find(path); if (f != s_iconHb.end()) { have = true; hb = f->second; f->second = nullptr; } else s_iconHb[path] = nullptr; }
    if (!have) hb = ShellIconHb(path, AppIconPx());
    ID2D1Bitmap* b = HBitmapBitmap(rt, hb);
    if (hb) DeleteObject(hb);
    if (!b) { icons.erase(path); return IconFor(rt, path); }  // .lnk fallback through the system image list
    icons[path] = b;
    return b;
  }
  void PaintApps(D2DRT* rt, float sh) {
    RectF bar = RF(M, M, M + BW, M + BH), panel = RF(M, PT(), M + BW, PT() + AH);
    ShadowBeside(rt, bar, BH / 2, panel, 28, 26, sh, 10);
    ShadowBeside(rt, panel, 28, bar, BH / 2, 26, sh, 10);
    Glass(rt, bar, BH / 2, D2D1::Point2F(x, y), {.tint = T.dark ? 0.36f : 0.30f, .sheen = 0.35f, .edge = true});
    Glass(rt, panel, 28, D2D1::Point2F(x, y), {.tint = 0.52f, .sheen = 0.35f, .edge = true});
    D2D1_COLOR_F sep = T.dark ? D2D1::ColorF(1, 1, 1, 0.12f) : D2D1::ColorF(0, 0, 0, 0.10f);
    DrawAppsGlyph(rt, M + 36, PT() + HDR / 2, 20, T.text2);
    Text(rt, L"Applications", RF(M + 58, PT(), M + BW - 140, PT() + HDR), 20, T.text, W::Semibold);
    wchar_t cnt[32]; swprintf_s(cnt, q.empty() ? L"%d apps" : L"%d found", (int)(grid.size() - nRecent));
    Text(rt, cnt, RF(M + BW - 160, PT(), M + BW - 26, PT() + HDR), 12, T.text2, W::Regular, DWRITE_TEXT_ALIGNMENT_TRAILING);
    rt->FillRectangle(RF(M + 22, PT() + HDR - 0.5f, M + BW - 22, PT() + HDR + 0.5f), Brush(rt, sep));
    if (grid.empty()) {
      Text(rt, L"No Results", RF(M, ViewTop(), M + BW, ViewBottom()), 17, T.text2, W::Medium, DWRITE_TEXT_ALIGNMENT_CENTER);
      return;
    }
    // Tiles fade out under the header (once scrolled) and at the bottom edge, where macOS lists fade under glass.
    Com<ID2D1GradientStopCollection> stops;
    Com<ID2D1LinearGradientBrush> fade;
    Com<ID2D1Layer> layer;
    float vt = ViewTop(), vb = ViewBottom(), vh = vb - vt;
    D2D1_GRADIENT_STOP gs[] = {{0, D2D1::ColorF(0, 0, 0, scroll > 0 ? 0.f : 1.f)}, {14 / vh, D2D1::ColorF(0, 0, 0, 1)},
                               {1 - 22 / vh, D2D1::ColorF(0, 0, 0, 1)}, {1, D2D1::ColorF(0, 0, 0, scroll < MaxScroll() ? 0.f : 1.f)}};
    bool faded = SUCCEEDED(rt->CreateGradientStopCollection(gs, 4, &stops)) &&
                 SUCCEEDED(rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, vt), D2D1::Point2F(0, vb)), stops, &fade)) &&
                 SUCCEEDED(rt->CreateLayer(&layer));
    if (faded) rt->PushLayer(D2D1::LayerParameters(RF(M, vt, M + BW, vb), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix(), 1.f, fade), layer);
    else rt->PushAxisAlignedClip(RF(M, vt, M + BW, vb), D2D1_ANTIALIAS_MODE_ALIASED);
    if (RecentRow()) {
      float dy = ViewTop() + 6 + RowY(1) - DV / 2 - scroll;
      rt->FillRectangle(RF(M + 22, dy - 0.5f, M + BW - 22, dy + 0.5f), Brush(rt, sep));
    }
    for (int i = 0; i < (int)grid.size(); i++) {
      RectF t = TileRect(i);
      if (t.bottom < ViewTop()) continue;
      if (t.top > ViewBottom()) break;
      Entry* e = grid[i];
      if (i == sel || i == hot) {
        float a = i == sel ? (T.dark ? 0.16f : 0.09f) : (T.dark ? 0.09f : 0.05f);
        FillRound(rt, RF(t.left + 5, t.top + 2, t.right - 5, t.bottom - 2), 18, T.dark ? D2D1::ColorF(1, 1, 1, a) : D2D1::ColorF(0, 0, 0, a));
      }
      float cx = (t.left + t.right) / 2;
      RectF ir = RXYWH(cx - 28, t.top + 10, 56, 56);
      ID2D1Bitmap* bm = e->builtin ? nullptr : AppIcon(rt, e->path);
      if (bm) rt->DrawBitmap(bm, ir, 1, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR); else DrawIcon(rt, e->icon, ir);
      Text(rt, e->name, RF(t.left + 8, t.top + 70, t.right - 8, t.top + 90), 12, T.text, W::Regular, DWRITE_TEXT_ALIGNMENT_CENTER);
    }
    if (faded) rt->PopLayer(); else rt->PopAxisAlignedClip();
    float ms = MaxScroll();
    if (ms > 0) {  // scroll position, so the long list reads as scrollable
      float vh = ViewBottom() - ViewTop(), th = std::max(36.f, vh * vh / (vh + ms)), ty = ViewTop() + (vh - th) * (scroll / ms);
      FillRound(rt, RF(M + BW - 9, ty + 4, M + BW - 5, ty + th - 4), 2, T.dark ? D2D1::ColorF(1, 1, 1, 0.28f) : D2D1::ColorF(0, 0, 0, 0.22f));
    }
  }
  void LaunchTile(int i) {
    if (i < 0 || i >= (int)grid.size()) return;
    Entry* e = grid[i];
    NoteRecent(*e);
    auto act = e->act; ShowSpotlight(false); act();
  }
  // Right-click on an app: Open, and Keep in Dock (checked while pinned; choosing it again removes it), as in the
  // Dock's own menu. Spotlight stays open so the new Dock icon can be seen arriving.
  void EntryMenu(const Entry& e, float mx, float my) {
    Pin p = PinForEntry(e);
    if (p.builtin < 0 && p.exe.empty() && p.app.empty()) return;
    bool pinned = PinIndex(p) >= 0, finder = p.builtin == 0;
    std::vector<MenuItem> items = {
        {L"Open", L"", [e] { NoteRecent(e); auto act = e.act; ShowSpotlight(false); act(); }},
        {L"", L"", nullptr, true},
        {L"Keep in Dock", L"", [p, pinned] { if (pinned) s_dock.RemovePin(p); else s_dock.AddPin(p); }, false, !finder, pinned},
    };
    ShowMenu(x + mx, y + my, std::move(items), 150);
  }
  void CancelDrag() {
    if (dragging) { s_ghost.Show(false); s_dock.DragEnd(); }
    press = -1; dragging = false;
    if (hwnd && GetCapture() == hwnd) ReleaseCapture();
  }
  void SetView(bool a) {
    apps = a; hot = -1; scroll = 0;
    if (apps) BuildGrid(); else Search();
    Move(x, y, w, apps ? WHA() : WH);
  }
  void Search() {
    res.clear(); sel = 0;
    hasCalc = EvalExpr(q, calc);
    std::wstring lq = Lower(q);
    std::vector<std::pair<int, Entry*>> scored;
    for (auto& e : s_index) {
      std::wstring ln = Lower(e.name);
      int sc = 0;
      if (lq.empty()) sc = e.builtin ? 10 : 0;
      else if (ln.starts_with(lq)) sc = 100;
      else if (ln.find(L" " + lq) != std::wstring::npos) sc = 80;
      else if (ln.find(lq) != std::wstring::npos) sc = 50;
      if (sc > 0) scored.push_back({sc + (e.builtin ? 5 : 0) - (int)ln.size() / 8, &e});
    }
    std::stable_sort(scored.begin(), scored.end(), [](auto& a, auto& b) { return a.first > b.first; });
    std::map<std::wstring, bool> seen;
    for (auto& [s, e] : scored) { if (seen[Lower(e->name)]) continue; seen[Lower(e->name)] = true; res.push_back(e); if (res.size() >= 8) break; }
  }
  ID2D1Bitmap* IconFor(D2DRT* rt, const std::wstring& path) {
    auto it = icons.find(path);
    if (it != icons.end()) return it->second;
    SHFILEINFOW fi{};
    ID2D1Bitmap* b = nullptr;
    if (SHGetFileInfoW(path.c_str(), 0, &fi, sizeof(fi), SHGFI_SYSICONINDEX))
      if (HICON hi = SysIconLarge(fi.iIcon)) { b = HIconBitmap(rt, hi); DestroyIcon(hi); }
    icons[path] = b;
    return b;
  }
  // Shadow of a that leaves glass shape b untouched: both bodies are translucent, so shadow under b would show.
  static void ShadowBeside(D2DRT* rt, RectF a, float ra, RectF b, float rb, float spread, float alpha, float dy) {
    Com<ID2D1RectangleGeometry> outer;
    Com<ID2D1PathGeometry> ring;
    Com<ID2D1GeometrySink> sink;
    Com<ID2D1Layer> layer;
    ID2D1Geometry* inner = RoundGeomNew(b, rb);
    bool ok = inner && SUCCEEDED(G.d2d->CreateRectangleGeometry(RF(-1e4f, -1e4f, 1e4f, 1e4f), &outer)) &&
              SUCCEEDED(G.d2d->CreatePathGeometry(&ring)) && SUCCEEDED(ring->Open(&sink)) &&
              SUCCEEDED(outer->CombineWithGeometry(inner, D2D1_COMBINE_MODE_EXCLUDE, nullptr, sink)) &&
              SUCCEEDED(sink->Close()) && SUCCEEDED(rt->CreateLayer(&layer));
    if (inner) inner->Release();
    if (ok) rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), ring, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE), layer);
    Shadow(rt, a, ra, spread, alpha, dy);
    if (ok) rt->PopLayer();
  }
  // The search bar and whichever panel is showing; the rest of the tall window is shadow or empty.
  LRESULT OnNcHit(float mx, float my) override {
    if (InRect(RF(M, M, M + BW, M + BH), mx, my)) return HTCLIENT;
    float rows = (float)res.size() + (hasCalc ? 1 : 0);
    float bottom = apps ? PT() + AH : (!q.empty() && rows > 0) ? PT() + 34 + rows * 44 + 10 : 0;
    return bottom > 0 && InRect(RF(M, PT(), M + BW, bottom), mx, my) ? HTCLIENT : HTTRANSPARENT;
  }
  void Paint(D2DRT* rt) override {
    // macOS 27 Spotlight: a clear capsule bar and, once there are results, a separate glass panel 8 px below it.
    // Spotlight is one of the clearest glass surfaces, so it takes the light tint (more under the result rows for
    // contrast), never the menus' strong one; the edge rim carries the lit, bent look.
    RectF bar = RF(M, M, M + BW, M + BH);
    float rows = (float)res.size() + (hasCalc ? 1 : 0);
    float sh = T.dark ? 0.35f : 0.18f;
    if (apps) PaintApps(rt, sh);
    else if (!q.empty() && rows > 0) {
      const float PT = M + BH + 8;
      RectF panel = RF(M, PT, M + BW, PT + 34 + rows * 44 + 10);
      ShadowBeside(rt, bar, BH / 2, panel, 24, 26, sh, 10);
      ShadowBeside(rt, panel, 24, bar, BH / 2, 26, sh, 10);
      Glass(rt, bar, BH / 2, D2D1::Point2F(x, y), {.tint = T.dark ? 0.36f : 0.30f, .sheen = 0.35f, .edge = true});
      Glass(rt, panel, 24, D2D1::Point2F(x, y), {.tint = 0.52f, .sheen = 0.35f, .edge = true});
      float yy = PT + 8;
      Text(rt, L"Top Hits", RF(M + 22, yy, M + BW, yy + 24), 11, T.text2, W::Semibold);
      yy += 26;
      int row = 0;
      D2D1_COLOR_F selC = T.menuSel; selC.a = 0.85f;
      if (hasCalc) {
        if (sel == 0) FillRound(rt, RF(M + 8, yy, M + BW - 8, yy + 44), 22, selC);
        D2D1_COLOR_F c = sel == 0 ? D2D1::ColorF(1, 1, 1) : T.text;
        DrawIcon(rt, Icon::Calculator, RXYWH(M + 22, yy + 7, 30, 30));
        wchar_t buf[64]; swprintf_s(buf, L"= %.10g", calc);
        Text(rt, buf, RF(M + 64, yy, M + BW - 20, yy + 44), 16, c, W::Medium);
        yy += 44; row++;
      }
      for (auto* e : res) {
        bool s = row == sel;
        if (s) FillRound(rt, RF(M + 8, yy, M + BW - 8, yy + 44), 22, selC);
        D2D1_COLOR_F c = s ? D2D1::ColorF(1, 1, 1) : T.text;
        RectF ir = RXYWH(M + 22, yy + 7, 30, 30);
        ID2D1Bitmap* bm = e->builtin ? nullptr : AppIcon(rt, e->path);
        if (bm) rt->DrawBitmap(bm, ir, 1, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR); else DrawIcon(rt, e->icon, ir);
        Text(rt, e->name, RF(M + 64, yy, M + BW - 120, yy + 44), 14, c);
        Text(rt, e->builtin ? L"LarpOS" : L"Application", RF(M + BW - 140, yy, M + BW - 24, yy + 44), 12, s ? c : T.text2, W::Regular, DWRITE_TEXT_ALIGNMENT_TRAILING);
        yy += 44; row++;
      }
    } else {
      Shadow(rt, bar, BH / 2, 26, sh, 10);
      Glass(rt, bar, BH / 2, D2D1::Point2F(x, y), {.tint = T.dark ? 0.36f : 0.30f, .sheen = 0.35f, .edge = true});
    }
    DrawMagnifier(rt, M + 28, M + BH / 2, 20, T.text2);
    D2D1_COLOR_F hint = T.dark ? D2D1::ColorF(1, 1, 1, 0.50f) : D2D1::ColorF(0, 0, 0, 0.45f);
    if (q.empty()) Text(rt, apps ? L"Search Applications" : L"Spotlight Search", RF(M + 50, M, M + BW - 60, M + BH), 22, hint, W::Regular);
    else Text(rt, q, RF(M + 50, M, M + BW - 60, M + BH), 22, T.text, W::Regular);
    // Applications button (Ctrl+1), like the mode buttons at the right of macOS 26/27's Spotlight bar.
    auto bc = BtnCenter();
    if (apps || hotBtn)
      rt->FillEllipse(D2D1::Ellipse(bc, 17, 17), Brush(rt, apps ? T.accent : (T.dark ? D2D1::ColorF(1, 1, 1, 0.14f) : D2D1::ColorF(0, 0, 0, 0.07f))));
    DrawAppsGlyph(rt, bc.x, bc.y, 17, apps ? D2D1::ColorF(1, 1, 1) : T.text2);
    if (caret && visible) {
      float cx = M + 50 + (q.empty() ? 0 : TextWidth(q, 22)) + 1;
      rt->FillRectangle(RF(cx, M + 15, cx + 2, M + BH - 15), Brush(rt, T.accent));
    }
  }
  void Activate(int row) {
    if (q.empty()) return;
    if (hasCalc) {
      if (row == 0) { wchar_t buf[64]; swprintf_s(buf, L"%.10g", calc); q = buf; Search(); Render(); return; }
      row--;
    }
    if (row >= 0 && row < (int)res.size()) { Entry* e = res[row]; NoteRecent(*e); auto act = e->act; ShowSpotlight(false); act(); }
  }
  void AppsKey(UINT m, WPARAM wp) {
    int n = (int)grid.size();
    if (m == WM_KEYDOWN) {
      int old = sel;
      switch (wp) {
        case VK_ESCAPE: if (q.empty()) ShowSpotlight(false); else { q.clear(); BuildGrid(); Render(); } return;
        case VK_RETURN: LaunchTile(sel); return;
        case VK_LEFT: if (sel > 0) sel--; break;
        case VK_RIGHT: if (sel >= 0 && sel + 1 < n) sel++; break;
        case VK_UP: MoveRow(-1); break;
        case VK_DOWN: MoveRow(1); break;
        case VK_PRIOR: for (int k = 0; k < 4; k++) MoveRow(-1); break;
        case VK_NEXT: for (int k = 0; k < 4; k++) MoveRow(1); break;
        case VK_HOME: if (n) sel = 0; break;
        case VK_END: if (n) sel = n - 1; break;
        default: return;
      }
      if (sel != old) { hot = -1; EnsureVisible(); Render(); }
      return;
    }
    if (m == WM_CHAR) {
      // Backspace in an empty field leaves the Applications view, as removing the mode token does on macOS.
      if (wp == 8) { if (q.empty()) { SetView(false); return; } q.pop_back(); }
      else if (wp >= 32) q.push_back((wchar_t)wp);
      else return;
      BuildGrid(); caret = true; Render();
    }
  }
  void OnKey(UINT m, WPARAM wp, LPARAM) override {
    // Esc first dismisses a right-click menu or a drag, and only then the query or Spotlight itself.
    if (m == WM_KEYDOWN && wp == VK_ESCAPE && (MenuOpen() || dragging)) { CloseMenu(); CancelDrag(); return; }
    if (m == WM_KEYDOWN && wp == '1' && GetKeyState(VK_CONTROL) < 0) { SetView(!apps); return; }
    if (apps) { AppsKey(m, wp); return; }
    int rows = (int)res.size() + (hasCalc ? 1 : 0);
    if (m == WM_KEYDOWN) {
      if (wp == VK_ESCAPE) { if (q.empty()) ShowSpotlight(false); else { q.clear(); Search(); Render(); } return; }
      if (wp == VK_DOWN && rows) { sel = (sel + 1) % rows; Render(); }
      if (wp == VK_UP && rows) { sel = (sel + rows - 1) % rows; Render(); }
      if (wp == VK_RETURN) Activate(sel);
      return;
    }
    if (m == WM_CHAR) {
      if (wp == 8) { if (!q.empty()) q.pop_back(); }
      else if (wp >= 32) q.push_back((wchar_t)wp);
      else return;
      Search(); caret = true; Render();
    }
  }
  void AppsMouse(UINT m, float mx, float my, WPARAM wp) {
    if (m == WM_MOUSEWHEEL) {
      float ns = std::clamp(scroll - GET_WHEEL_DELTA_WPARAM(wp) / 120.f * 60, 0.f, MaxScroll());
      if (ns != scroll) { scroll = ns; hot = TileAt(mx, my); Render(); }
      return;
    }
    int t = TileAt(mx, my);
    // Press on a tile and drag it onto the Dock to keep it there, as from macOS's Applications folder or Launchpad.
    if (m == WM_LBUTTONDOWN) {
      CloseMenu();
      press = t; pressX = mx; pressY = my; dragging = false;
      if (t >= 0 && hwnd) SetCapture(hwnd);  // keep receiving the pointer once it leaves Spotlight for the Dock
      return;
    }
    if (m == WM_MOUSEMOVE && press >= 0 && press < (int)grid.size()) {
      if (!(wp & MK_LBUTTON)) { CancelDrag(); return; }  // the release went elsewhere (capture lost)
      if (!dragging && std::hypot(mx - pressX, my - pressY) > 6) {
        dragging = true; hot = -1;
        Entry* e = grid[press];
        s_ghost.bmp = e->builtin || !g_dcrt ? nullptr : AppIcon(g_dcrt, e->path);
        s_ghost.icon = e->icon;
        Render();
      }
      // The Dock may be on a display with another scale: hand it the point in its own DIPs.
      if (dragging) { float k = Sc() / s_dock.Sc(); s_ghost.At(x + mx, y + my); s_dock.DragHover((x + mx) * k, (y + my) * k); return; }
    }
    if (m == WM_MOUSEMOVE) {
      // Only a real pointer move changes the selection, so scrolling under a resting pointer keeps the keyboard's pick.
      bool moved = mx != lastMx || my != lastMy;
      lastMx = mx; lastMy = my;
      if (moved && t != hot) { hot = t; if (t >= 0) sel = t; Render(); }
    }
    if (m == WM_LBUTTONUP) {
      int p = press; bool dragged = dragging;
      if (dragged) {
        float k = Sc() / s_dock.Sc();
        bool over = s_dock.DragHover((x + mx) * k, (y + my) * k);
        s_ghost.Show(false);
        int at = s_dock.DragEnd();
        dragging = false;
        if (over && at >= 0 && p < (int)grid.size()) s_dock.AddPin(PinForEntry(*grid[p]), at);
      }
      press = -1;
      if (hwnd && GetCapture() == hwnd) ReleaseCapture();
      if (!dragged && t >= 0 && t == p) LaunchTile(t);
      return;
    }
    if (m == WM_RBUTTONUP && t >= 0) { sel = t; hot = t; Render(); EntryMenu(*grid[t], mx, my); }
  }
  void OnMouse(UINT m, float mx, float my, WPARAM wp) override {
    if (m == WM_MOUSELEAVE) { if (hot >= 0 || hotBtn) { hot = -1; hotBtn = false; Render(); } return; }
    bool onBtn = OnBtn(mx, my);
    if (m == WM_MOUSEMOVE && onBtn != hotBtn) { hotBtn = onBtn; Render(); }
    if (m == WM_LBUTTONUP && onBtn) { SetView(!apps); return; }
    if (apps) { AppsMouse(m, mx, my, wp); return; }
    if (m != WM_LBUTTONUP && m != WM_MOUSEMOVE && m != WM_RBUTTONUP) return;
    float yy = M + BH + 8 + 34;  // first result row: panel top, padding, "Top Hits"
    if (my < yy || q.empty()) return;
    int row = int((my - yy) / 44);
    if (row >= 0 && row < (int)res.size() + (hasCalc ? 1 : 0)) {
      if (m == WM_MOUSEMOVE && row != sel) { sel = row; Render(); }
      if (m == WM_LBUTTONUP) Activate(row);
      int r = row - (hasCalc ? 1 : 0);
      if (m == WM_RBUTTONUP && r >= 0 && res[r]->app) { sel = row; Render(); EntryMenu(*res[r], mx, my); }
    }
  }
  void OnTimer(UINT_PTR id) override {
    // 2: build the index (first use), or rebuild it while hidden so newly installed apps show up.
    if (id == 2) { KillTimer(hwnd, 2); if (s_index.empty() || (!visible && GetTickCount64() - s_indexAt > 5 * 60 * 1000)) BuildIndex(); return; }
    caret = !caret; Render();
  }
  void OnActivate(bool a) override {
    if (!a && visible) { bool wasApps = apps; ShowSpotlight(false); hiddenApps = wasApps; hiddenAt = GetTickCount64(); }
  }
};
static Spotlight s_spot;
bool SpotlightVisible() { return s_spot.visible; }
static void OpenSpotlight(bool apps) {
  CloseMenu();
  CloseNotificationCenter();
  auto& s = s_spot;
  // Take the foreground before any slow work: the right to SetForegroundWindow that Alt+Space grants lasts only until
  // the next input event (the Space/Alt key-ups), which otherwise lands in the app that was in front.
  // The layered window still holds the empty search bar rendered when it was last hidden, so show it and take the
  // foreground first, then render.
  s.q.clear(); s.res.clear(); s.hasCalc = false; s.sel = 0;
  s.apps = apps; s.hot = -1; s.hotBtn = false; s.scroll = 0;
  if (apps) s.BuildGrid();
  float W2 = s.BW + s.M * 2, H2 = apps ? s.WHA() : s.WH;
  s.Move(G.sw() / 2 - W2 / 2, G.sh() * 0.22f - s.M, W2, H2);
  if (s.hwnd) {
    SetWindowPos(s.hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    SetForegroundWindow(s.hwnd);
    if (GetForegroundWindow() != s.hwnd) {
      // Refused (the key-ups already reached the app in front). Join its input queue for one call; the user asked
      // for Spotlight with its hotkey, so this is the focus change they expect.
      DWORD fgT = GetWindowThreadProcessId(GetForegroundWindow(), nullptr), me = GetCurrentThreadId();
      if (fgT && fgT != me && AttachThreadInput(me, fgT, TRUE)) { SetForegroundWindow(s.hwnd); AttachThreadInput(me, fgT, FALSE); }
    }
  }
  s.Show(true);
  if (s.hwnd) { SetFocus(s.hwnd); SetTimer(s.hwnd, 1, 530, nullptr); }
  if (s_index.empty()) { BuildIndex(); if (apps) { s.BuildGrid(); s.Render(); } }
}
void ShowSpotlight(bool show) {
  if (show) { OpenSpotlight(false); return; }
  CloseMenu();
  auto& s = s_spot;
  s.CancelDrag();
  if (s.hwnd) KillTimer(s.hwnd, 1);
  if (s.visible) {
    // Leave the empty search bar in the hidden layered window: it is the first frame of the next open.
    s.q.clear(); s.res.clear(); s.grid.clear(); s.nRecent = 0; s.hasCalc = false; s.caret = false; s.apps = false; s.hotBtn = false;
    s.Render();
    if (s.hwnd && GetTickCount64() - s_indexAt > 5 * 60 * 1000) SetTimer(s.hwnd, 2, 2000, nullptr);
  }
  s.Show(false);
}
void ToggleSpotlightApps() {
  if (s_spot.visible) { if (s_spot.apps) ShowSpotlight(false); else s_spot.SetView(true); return; }
  // A click on the Dock's Apps icon first deactivates (and so hides) Spotlight; don't reopen what that click closed.
  if (s_spot.hiddenApps && GetTickCount64() - s_spot.hiddenAt < 400) return;
  OpenSpotlight(true);
}
// ---------- Control Center ----------
// Album artwork as a px-square bitmap, centre-cropped like macOS (video thumbnails are 16:9). Clears art on bad data.
static void DecodeArtwork(D2DRT* rt, std::vector<unsigned char>& art, UINT px, Com<ID2D1Bitmap>& bm) {
  bm.reset();
  if (art.empty()) return;
  Com<IWICStream> st; Com<IWICBitmapDecoder> dec; Com<IWICBitmapFrameDecode> fr; Com<IWICBitmapScaler> sc;
  Com<IWICBitmapClipper> cl; Com<IWICFormatConverter> cv;
  UINT iw = 0, ih = 0;
  if (FAILED(G.wic->CreateStream(&st)) || FAILED(st->InitializeFromMemory(art.data(), (DWORD)art.size())) ||
      FAILED(G.wic->CreateDecoderFromStream(st, nullptr, WICDecodeMetadataCacheOnLoad, &dec)) || FAILED(dec->GetFrame(0, &fr)) ||
      FAILED(fr->GetSize(&iw, &ih)) || !iw || !ih) { art.clear(); return; }
  double k = double(px) / std::min(iw, ih);
  UINT sw = std::max<UINT>(px, UINT(iw * k + 0.5)), sh = std::max<UINT>(px, UINT(ih * k + 0.5));
  WICRect crop{INT((sw - px) / 2), INT((sh - px) / 2), INT(px), INT(px)};
  if (FAILED(G.wic->CreateBitmapScaler(&sc)) || FAILED(sc->Initialize(fr, sw, sh, WICBitmapInterpolationModeFant)) ||
      FAILED(G.wic->CreateBitmapClipper(&cl)) || FAILED(cl->Initialize(sc, &crop)) || FAILED(G.wic->CreateFormatConverter(&cv)) ||
      FAILED(cv->Initialize(cl, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeMedianCut))) {
    art.clear(); return;
  }
  rt->CreateBitmapFromWicBitmap(cv, nullptr, &bm);
}
// Clicking the artwork: bring the playing app forward, as macOS does. Beeps when there's no app to show.
static void OpenMediaSource(const MediaInfo& m) {
  if (!m.has || m.source.empty() || !MediaOpenSource(m.source, m.title)) MessageBeep(MB_ICONWARNING);
}

struct ControlCenter : Surface {
  const float M = 24, CW = 330, RAD = 26;
  float vol = 0.5f, bright = 0.8f;
  bool muted = false;
  int drag = 0;
  bool focus = false, wifiOn = false;
  std::wstring wifiName;
  BtState bt;
  unsigned btGen = ~0u;
  MediaInfo media;
  unsigned mediaGen = ~0u;
  Com<ID2D1Bitmap> artBmp;  // decoded from media.art on first paint after a track change
  // Album artwork scaled to 2x the 40 pt tile so it stays sharp; null when the player gives none.
  ID2D1Bitmap* Artwork(D2DRT* rt) {
    if (!artBmp) DecodeArtwork(rt, media.art, 80, artBmp);
    return artBmp;
  }
  // After our own change, ignore the system's old value until it catches up (brightness and the radios apply async).
  ULONGLONG brightHold = 0, focusHold = 0, wifiHold = 0, btHold = 0, extHold = 0;
  // External monitors with DDC/CI brightness, each with its own row in the Display module.
  std::vector<std::wstring> extNames;
  std::vector<float> extBright;
  std::vector<RectF> extR;
  unsigned extGen = ~0u;
  float ExtRowsH() const { return 50.f * extNames.size(); }
  // Picks up changes made outside Control Center (volume/brightness keys, Windows' own flyouts). True when a repaint is due.
  bool Poll() {
    if (drag) return false;
    ULONGLONG now = GetTickCount64();
    bool extChanged = false;
    if (ExternalDisplaysGeneration() != extGen && now > extHold) {
      extGen = ExternalDisplaysGeneration();
      size_t n0 = extNames.size();
      extNames.clear(); extBright.clear();
      for (auto& [name, lvl] : ExternalDisplays()) { extNames.push_back(name); extBright.push_back(std::max(lvl, 0) / 100.f); }
      extChanged = true;
      if (extNames.size() != n0) Move(x, y, w, H());  // a monitor came or went, possibly while Control Center is open
    }
    float v = vol; bool mu = muted;
    VolumeGet(&v, &mu);
    int b = BrightnessGet();
    float nb = b >= 0 && now > brightHold ? b / 100.f : bright;
    bool f = now > focusHold ? FocusOn() : focus;
    bool changed = extChanged || std::abs(v - vol) > 0.001f || mu != muted || std::abs(nb - bright) > 0.001f || f != focus;
    vol = v; muted = mu; bright = nb; focus = f;
    if (MediaGeneration() != mediaGen) { mediaGen = MediaGeneration(); media = MediaState(); artBmp.reset(); changed = true; }
    if (BluetoothGeneration() != btGen && now > btHold) { btGen = BluetoothGeneration(); bt = BluetoothState(); changed = true; }
    return changed;
  }
  bool PollWifi() {  // WLAN queries cost more, so they run every ~1.5 s
    if (GetTickCount64() < wifiHold) return false;
    bool on = false; std::wstring name;
    CcWifiInfo(&on, &name);
    bool changed = on != wifiOn || name != wifiName;
    wifiOn = on; wifiName = name;
    return changed;
  }
  struct Btn { RectF r; int id; };
  std::vector<Btn> btns;
  RectF volR{}, briR{}, volM{}, briM{};
  void Module(D2DRT* rt, RectF r, float rad) { FillRound(rt, r, rad, T.dark ? D2D1::ColorF(1, 1, 1, 0.08f) : D2D1::ColorF(1, 1, 1, 0.42f)); }
  void Toggle(D2DRT* rt, float cx, float cy, wchar_t gl, bool on, int id) {
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 17, 17), Brush(rt, on ? T.accent : (T.dark ? D2D1::ColorF(1, 1, 1, 0.14f) : D2D1::ColorF(0, 0, 0, 0.08f))));
    if (gl == 0xE701) DrawWifi(rt, cx, cy, 15, on ? D2D1::ColorF(1, 1, 1) : T.text);  // Segoe's Wi-Fi glyph reads as Windows
    else Glyph(rt, gl, RF(cx - 17, cy - 17, cx + 17, cy + 17), 15, on ? D2D1::ColorF(1, 1, 1) : T.text);
    btns.push_back({RF(cx - 17, cy - 17, cx + 17, cy + 17), id});
  }
  void Slider(D2DRT* rt, RectF r, float v, wchar_t gl, const wchar_t* label) {
    Text(rt, label, RF(r.left, r.top - 24, r.right, r.top - 4), 13, T.text, W::Semibold);
    FillRound(rt, r, (r.bottom - r.top) / 2, T.dark ? D2D1::ColorF(1, 1, 1, 0.14f) : D2D1::ColorF(0, 0, 0, 0.08f));
    float k = r.left + (r.right - r.left) * v;
    FillRound(rt, RF(r.left, r.top, std::max(k, r.left + (r.bottom - r.top)), r.bottom), (r.bottom - r.top) / 2, D2D1::ColorF(1, 1, 1, 0.95f));
    Glyph(rt, gl, RF(r.left + 4, r.top, r.left + 28, r.bottom), 12, RGBAf(0x3A3A3C));
  }
  LRESULT OnNcHit(float mx, float my) override { return InRect(RF(M, M, w - M, h - M), mx, my) ? HTCLIENT : HTTRANSPARENT; }
  void Paint(D2DRT* rt) override {
    btns.clear();
    RectF r = RF(M, M, w - M, h - M);
    Shadow(rt, r, RAD, 18, 0.28f, 6);
    Glass(rt, r, RAD, D2D1::Point2F(x, y), {.tint = T.dark ? 0.38f : 0.30f});
    float L = M + 14, R = w - M - 14, top = M + 14, mid = (L + R) / 2;
    RectF conn = RF(L, top, mid - 6, top + 150);
    Module(rt, conn, 20);
    const wchar_t* names[3] = {L"Wi-Fi", L"Bluetooth", L"Nearby Share"};
    bool btOn = bt.hw && bt.on;
    std::wstring subs[3] = {wifiOn ? (wifiName.empty() ? L"Not Connected" : wifiName) : L"Off",
                            !bt.known ? L"" : !bt.hw ? L"Unavailable" : btOn ? L"On" : L"Off", L"Contacts Only"};
    wchar_t gls[3] = {0xE701, 0xE702, 0xE7F5};
    bool ons[3] = {wifiOn, btOn, true};
    for (int i = 0; i < 3; i++) {
      float cy = top + 28 + i * 47;
      // As on macOS: the circle switches the radio, the rest of the row opens its menu (ids 20/21; pushed after the circle).
      Toggle(rt, conn.left + 28, cy, gls[i], ons[i], 10 + i);
      if (i < 2) btns.push_back({RF(conn.left + 46, cy - 22, conn.right, cy + 22), 20 + i});
      Text(rt, names[i], RF(conn.left + 52, cy - 16, conn.right - 6, cy + 1), 13, T.text, W::Semibold);
      Text(rt, subs[i], RF(conn.left + 52, cy, conn.right - 6, cy + 16), 11, T.text2);
    }
    RectF f1 = RF(mid + 6, top, R, top + 69), f2 = RF(mid + 6, top + 81, R, top + 150);
    Module(rt, f1, 20); Module(rt, f2, 20);
    float fcy = (f1.top + f1.bottom) / 2;
    Toggle(rt, f1.left + 28, fcy, 0xE708, focus, 13);
    if (focus && TextWidth(L"Do Not Disturb", 13, W::Semibold) <= f1.right - 6 - (f1.left + 52)) {
      Text(rt, L"Do Not Disturb", RF(f1.left + 52, fcy - 16, f1.right - 6, fcy + 1), 13, T.text, W::Semibold);
      Text(rt, L"On", RF(f1.left + 52, fcy, f1.right - 6, fcy + 16), 11, T.text2);
    } else if (focus) {  // the half-width tile wraps the name, as macOS does
      Text(rt, L"Do Not", RF(f1.left + 52, fcy - 17, f1.right - 6, fcy), 13, T.text, W::Semibold);
      Text(rt, L"Disturb", RF(f1.left + 52, fcy - 1, f1.right - 6, fcy + 16), 13, T.text, W::Semibold);
    } else Text(rt, L"Focus", RF(f1.left + 52, f1.top, f1.right - 6, f1.bottom), 13, T.text, W::Semibold);
    btns.push_back({f1, 13});
    Toggle(rt, f2.left + 28, (f2.top + f2.bottom) / 2, 0xE793, T.dark, 14);
    Text(rt, L"Dark Mode", RF(f2.left + 52, f2.top, f2.right - 6, f2.bottom), 13, T.text, W::Semibold);
    btns.push_back({f2, 14});
    float sy = top + 162;
    RectF dm = RF(L, sy, R, sy + 70 + ExtRowsH()); Module(rt, dm, 20);
    briM = dm;
    briR = RF(L + 14, sy + 36, R - 14, sy + 58);
    Slider(rt, briR, bright, 0xE706, extNames.empty() ? L"Display" : L"Built-in Display");
    extR.clear();
    for (size_t i = 0; i < extNames.size(); i++) {
      extR.push_back(RF(L + 14, sy + 86 + 50.f * i, R - 14, sy + 108 + 50.f * i));
      Slider(rt, extR.back(), extBright[i], 0xE706, extNames[i].c_str());
    }
    sy += 82 + ExtRowsH();
    RectF sm = RF(L, sy, R, sy + 70); Module(rt, sm, 20);
    volM = sm;
    volR = RF(L + 14, sy + 36, R - 14, sy + 58);
    Slider(rt, volR, vol, muted ? 0xE74F : 0xE767, L"Sound");
    // Output picker at the end of the Sound label row, where macOS puts its AirPlay button.
    RectF outB = RF(R - 14 - 26, sy + 8, R - 14, sy + 34);
    Glyph(rt, 0xE7F5, outB, 14, T.text2);
    btns.push_back({RF(outB.left - 6, outB.top - 4, outB.right + 6, volR.top - 7), 23});  // stops above the slider's grab zone
    sy += 82;
    RectF np = RF(L, sy, R, sy + 64); Module(rt, np, 20);
    RectF art = RXYWH(np.left + 12, np.top + 12, 40, 40);
    if (auto* bm = Artwork(rt)) {
      PushClipRound(rt, art, 8);
      rt->DrawBitmap(bm, art, 1, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
      PopClipRound(rt);
    } else DrawIcon(rt, Icon::Music, art);
    // Previous / play-pause / next, each its own button; greyed when the player doesn't offer it.
    RectF tb = RF(np.left + 64, np.top, np.right - 112, np.bottom);
    if (media.has && !media.title.empty()) {
      Text(rt, media.title, RF(tb.left, tb.top + 14, tb.right, tb.top + 32), 13, T.text, W::Semibold);
      Text(rt, media.artist.empty() ? media.app : media.artist, RF(tb.left, tb.top + 32, tb.right, tb.top + 50), 11, T.text2);
    } else Text(rt, L"Not Playing", tb, 13, T.text, W::Semibold);
    bool any = media.has;
    D2D1_COLOR_F off = T.text3;
    Glyph(rt, 0xE892, RF(np.right - 108, np.top, np.right - 76, np.bottom), 14, any && media.canPrev ? T.text : off);
    Glyph(rt, media.playing ? 0xE769 : 0xE768, RF(np.right - 76, np.top, np.right - 44, np.bottom), 18, T.text);
    Glyph(rt, 0xE893, RF(np.right - 44, np.top, np.right - 12, np.bottom), 14, any && media.canNext ? T.text : off);
    if (any && media.canPrev) btns.push_back({RF(np.right - 108, np.top + 12, np.right - 76, np.bottom - 12), 16});
    btns.push_back({RF(np.right - 76, np.top + 12, np.right - 44, np.bottom - 12), 15});
    if (any && media.canNext) btns.push_back({RF(np.right - 44, np.top + 12, np.right - 12, np.bottom - 12), 17});
    // Artwork opens the playing app; the title opens Playing From / Output (pushed after the transport buttons, so those win).
    if (media.has) btns.push_back({RF(art.left - 4, art.top - 4, art.right + 4, art.bottom + 4), 24});
    btns.push_back({RF(np.left, np.top, np.right - 112, np.bottom), 22});
  }
  float H() const { return M * 2 + 14 + 150 + 12 + 70 + 12 + 70 + 12 + 64 + 14 + ExtRowsH(); }
  void SetExt(size_t i, float v) {
    extBright[i] = v; ExternalBrightnessSet((int)i, int(std::lround(v * 100))); extHold = GetTickCount64() + 1500;
  }
  void SetSlider(float mx) {
    size_t e = drag >= 3 ? size_t(drag - 3) : 0;
    if (drag >= 3 && e >= extR.size()) return;
    RectF r = drag == 1 ? volR : drag == 2 ? briR : extR[e];
    float v = std::clamp((mx - r.left) / (r.right - r.left), 0.f, 1.f);
    if (drag == 1) { vol = v; VolumeSet(v); if (v > 0) muted = false; }
    else if (drag == 2) { bright = v; BrightnessSet(int(std::lround(v * 100))); }
    else SetExt(e, v);
    Render();
  }
  void OnMouse(UINT m, float mx, float my, WPARAM wp) override {
    if ((m == WM_MOUSEWHEEL || m == WM_MOUSEHWHEEL) && !drag) {
      // Anywhere over the Display or Sound module: wheel up / swipe right raises it, 5% per notch.
      // Precision touchpads send fractions of a notch, which gives smooth steps.
      int which = InRect(volM, mx, my) ? 1 : InRect(briM, mx, my) ? 2 : 0;
      if (!which) return;
      float d = GET_WHEEL_DELTA_WPARAM(wp) / float(WHEEL_DELTA) * 0.05f;
      // Windows 11's "reverse scroll direction" mouse setting flips every wheel message. Undo it so the value follows
      // the wheel's physical direction, as macOS sliders do with natural scrolling on.
      DWORD rev = 0, sz = sizeof(rev);
      if (RegGetValueW(HKEY_CURRENT_USER, L"Control Panel\\Mouse", L"ReverseMouseWheelDirection", RRF_RT_REG_DWORD, nullptr, &rev, &sz) == ERROR_SUCCESS && rev) d = -d;
      for (size_t i = 0; which == 2 && i < extR.size(); i++) if (my >= extR[i].top - 26) which = 3 + (int)i;  // row under the pointer
      if (which == 1) { vol = std::clamp(vol + d, 0.f, 1.f); VolumeSet(vol); if (vol > 0) muted = false; }
      else if (which == 2) { bright = std::clamp(bright + d, 0.f, 1.f); BrightnessSet(int(std::lround(bright * 100))); brightHold = GetTickCount64() + 800; }
      else SetExt(which - 3, std::clamp(extBright[which - 3] + d, 0.f, 1.f));
      Render();
      return;
    }
    if (m == WM_LBUTTONDOWN) {
      if (InRect(RF(volR.left, volR.top - 6, volR.right, volR.bottom + 6), mx, my)) { drag = 1; SetCapture(hwnd); SetSlider(mx); return; }
      if (InRect(RF(briR.left, briR.top - 6, briR.right, briR.bottom + 6), mx, my)) { drag = 2; SetCapture(hwnd); SetSlider(mx); return; }
      for (size_t i = 0; i < extR.size(); i++)
        if (InRect(RF(extR[i].left, extR[i].top - 6, extR[i].right, extR[i].bottom + 6), mx, my)) { drag = 3 + (int)i; SetCapture(hwnd); SetSlider(mx); return; }
    }
    if (m == WM_MOUSEMOVE && drag) { SetSlider(mx); return; }
    if (m == WM_LBUTTONUP && drag) {
      if (drag == 2 && BrightnessUnavailable()) Launch(L"ms-settings:display");  // e.g. a desktop monitor without DDC/CI
      drag = 0; ReleaseCapture(); return;
    }
    if (m != WM_LBUTTONUP) return;
    for (auto& b : btns) if (InRect(b.r, mx, my)) {
      switch (b.id) {
        case 10: wifiOn = !wifiOn; wifiHold = GetTickCount64() + 3000; SetWifiRadio(wifiOn); Render(); break;
        case 11:
          if (!bt.hw) { Launch(L"ms-settings:bluetooth"); break; }
          bt.on = !bt.on; btHold = GetTickCount64() + 3000; BluetoothSetRadio(bt.on); Render(); break;
        case 20: OpenCcDetail(0); break;
        case 21: OpenCcDetail(2); break;
        case 22: case 23: OpenCcDetail(3); break;
        case 24: Show(false); KillTimer(hwnd, 1); OpenMediaSource(media); break;
        case 12: Launch(L"ms-settings:crossdevice"); break;
        case 13: focus = !focus; focusHold = GetTickCount64() + 1500; FocusSet(focus); Render(); break;
        case 14: ApplyTheme(!T.dark); RegenerateWallpaper(); RenderAll(); break;
        case 15: media.playing = !media.playing; Render(); MediaCommand(1); break;  // flip now; the real state follows
        case 16: MediaCommand(0); break;
        case 17: MediaCommand(2); break;
      }
      return;
    }
  }
  int ticks = 0;
  void OnTimer(UINT_PTR) override {
    if (drag) return;
    ++ticks;
    bool dirty = ticks % 3 == 0 && Poll();  // ~90 ms: hardware keys move the sliders while Control Center is open
    if (ticks % 50 == 0) dirty |= PollWifi();
    if (ticks % 67 == 0) BluetoothRefresh();  // Poll() picks up the result
    if (ticks % 33 == 0) MediaRefresh();      // ~1 s: track changes and play/pause from other apps
    if (dirty) Render();
    if (GetAsyncKeyState(VK_LBUTTON) & 0x8000 || GetAsyncKeyState(VK_ESCAPE) & 0x8000) {
      POINT p; GetCursorPos(&p);
      float px = p.x / Sc(), py = p.y / Sc();
      RectF b = PopBar();
      bool onBarIcon = InRect(RF(b.right - 260, b.top, b.right, b.top + MBH), px, py);
      if (!onBarIcon && !InRect(RF(x + M, y + M, x + w - M, y + h - M), px, py)) { Show(false); KillTimer(hwnd, 1); }
    }
  }
};
static ControlCenter s_cc;
void ToggleControlCenter() {
  CloseMenu();
  if (s_cc.visible) { s_cc.Show(false); if (s_cc.hwnd) KillTimer(s_cc.hwnd, 1); return; }
  CloseNotificationCenter();
  float W2 = s_cc.CW + s_cc.M * 2;
  RectF b = PopBar();
  s_cc.dpiScale = PopScale();
  s_cc.Move(b.right - W2 + s_cc.M - 8, b.top + MBH + 6 - s_cc.M, W2, s_cc.H());
  BrightnessRefresh();
  BluetoothRefresh();
  s_cc.bt = BluetoothState(); s_cc.btGen = BluetoothGeneration();
  MediaRefresh();
  s_cc.brightHold = s_cc.focusHold = s_cc.wifiHold = s_cc.btHold = 0;
  s_cc.Poll();
  s_cc.PollWifi();
  s_cc.Show(true);
  if (s_cc.hwnd) { SetWindowPos(s_cc.hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE); SetTimer(s_cc.hwnd, 1, 30, nullptr); }
}

// ---------- Window chrome helpers (shared with Finder) ----------
void DrawTrafficLights(D2DRT* rt, float x0, float y0, bool hover, bool active) {
  unsigned cols[3] = {0xFF5F57, 0xFEBC2E, 0x28C840}, rims[3] = {0xE0443E, 0xDEA123, 0x1AAB29};
  for (int i = 0; i < 3; i++) {
    float cx = x0 + 7 + i * 20, cy = y0 + 7;
    auto c = active || hover ? RGBAf(cols[i]) : (T.dark ? RGBAf(0x5A5A5E) : RGBAf(0xD1D1D6));
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 6.5f, 6.5f), Brush(rt, c));
    rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 6.25f, 6.25f), Brush(rt, active || hover ? RGBAf(rims[i], 0.8f) : D2D1::ColorF(0, 0, 0, 0.08f)), 0.5f);
    if (hover) {
      auto ink = Brush(rt, D2D1::ColorF(0, 0, 0, 0.55f));
      if (i == 0) { rt->DrawLine(D2D1::Point2F(cx - 2.5f, cy - 2.5f), D2D1::Point2F(cx + 2.5f, cy + 2.5f), ink, 1.2f); rt->DrawLine(D2D1::Point2F(cx + 2.5f, cy - 2.5f), D2D1::Point2F(cx - 2.5f, cy + 2.5f), ink, 1.2f); }
      if (i == 1) rt->DrawLine(D2D1::Point2F(cx - 3, cy), D2D1::Point2F(cx + 3, cy), ink, 1.2f);
      if (i == 2) { rt->FillRectangle(RF(cx - 2.5f, cy - 2.5f, cx + 0.5f, cy + 0.5f), ink); rt->FillRectangle(RF(cx - 0.5f, cy - 0.5f, cx + 2.5f, cy + 2.5f), ink); }
    }
  }
}

// ---------- Wi-Fi and Battery menus (menu bar status items) ----------
struct WifiNet { std::wstring ssid, profile; int signal = 0; bool secure = false, known = false, connected = false; };
struct WifiState { bool hw = false, on = false, needsLocation = false; GUID iface{}; std::vector<WifiNet> nets; };
static HANDLE Wlan() {
  static HANDLE h = nullptr;
  DWORD ver = 0;
  if (!h && WlanOpenHandle(2, nullptr, &ver, &h) != ERROR_SUCCESS) h = nullptr;
  return h;
}
static WifiState QueryWifi(bool scan) {
  WifiState st;
  HANDLE h = Wlan();
  PWLAN_INTERFACE_INFO_LIST il = nullptr;
  if (!h || WlanEnumInterfaces(h, nullptr, &il) != ERROR_SUCCESS || !il) return st;
  if (il->dwNumberOfItems) { st.hw = true; st.iface = il->InterfaceInfo[0].InterfaceGuid; }
  WlanFreeMemory(il);
  if (!st.hw) return st;
  DWORD sz = 0; PWLAN_RADIO_STATE rs = nullptr; WLAN_OPCODE_VALUE_TYPE vt{};
  st.on = true;
  if (WlanQueryInterface(h, &st.iface, wlan_intf_opcode_radio_state, nullptr, &sz, (PVOID*)&rs, &vt) == ERROR_SUCCESS && rs) {
    st.on = false;
    for (DWORD i = 0; i < rs->dwNumberOfPhys; i++)
      if (rs->PhyRadioState[i].dot11SoftwareRadioState == dot11_radio_state_on && rs->PhyRadioState[i].dot11HardwareRadioState == dot11_radio_state_on) st.on = true;
    WlanFreeMemory(rs);
  }
  if (!st.on) return st;
  if (scan) WlanScan(h, &st.iface, nullptr, nullptr, nullptr);  // async; the refresh timer picks up the results
  PWLAN_AVAILABLE_NETWORK_LIST nl = nullptr;
  DWORD lr = WlanGetAvailableNetworkList(h, &st.iface, 0, nullptr, &nl);
  if (lr == ERROR_SUCCESS && nl) {
    for (DWORD i = 0; i < nl->dwNumberOfItems; i++) {
      auto& n = nl->Network[i];
      if (!n.dot11Ssid.uSSIDLength) continue;  // hidden network
      wchar_t name[64] = L"";
      MultiByteToWideChar(CP_UTF8, 0, (const char*)n.dot11Ssid.ucSSID, (int)n.dot11Ssid.uSSIDLength, name, 63);
      WifiNet w{name, n.strProfileName, (int)n.wlanSignalQuality, n.bSecurityEnabled != FALSE,
                (n.dwFlags & WLAN_AVAILABLE_NETWORK_HAS_PROFILE) != 0, (n.dwFlags & WLAN_AVAILABLE_NETWORK_CONNECTED) != 0};
      // Windows lists an SSID once per profile; merge them into one row.
      auto it = std::find_if(st.nets.begin(), st.nets.end(), [&](const WifiNet& o) { return o.ssid == w.ssid; });
      if (it == st.nets.end()) { st.nets.push_back(w); continue; }
      it->connected |= w.connected; it->signal = std::max(it->signal, w.signal);
      if (w.known && !it->known) { it->known = true; it->profile = w.profile; }
    }
    WlanFreeMemory(nl);
  }
  if (st.nets.empty()) {
    // Windows 11 hides WLAN scan results from desktop apps while Location access is off.
    // The connection profile still names the current network.
    st.needsLocation = true;
    try {
      using namespace winrt::Windows::Networking::Connectivity;
      auto p = NetworkInformation::GetInternetConnectionProfile();
      if (p && p.IsWlanConnectionProfile()) {
        auto bars = p.GetSignalBars();
        st.nets.push_back({std::wstring(p.ProfileName()), L"", bars ? bars.Value() * 20 : 0, false, true, true});
      }
    } catch (...) {}
  }
  std::stable_sort(st.nets.begin(), st.nets.end(), [](const WifiNet& a, const WifiNet& b) {
    return a.connected != b.connected ? a.connected : a.signal > b.signal;
  });
  return st;
}
static void SetWifiRadio(bool on) {
  // Windows.Devices.Radios needs no admin rights, but its calls block, so run them off the UI thread.
  std::thread([on] {
    try {
      winrt::init_apartment(winrt::apartment_type::multi_threaded);
      using namespace winrt::Windows::Devices::Radios;
      if (Radio::RequestAccessAsync().get() != RadioAccessStatus::Allowed) throw 0;
      for (auto r : Radio::GetRadiosAsync().get())
        if (r.Kind() == RadioKind::WiFi) r.SetStateAsync(on ? RadioState::On : RadioState::Off).get();
    } catch (...) { Launch(L"ms-settings:network-wifi"); }
  }).detach();
}
// Windows power mode (Settings > Power) stands in for macOS Energy Mode. These powrprof exports have no SDK header.
static const GUID kLowPowerMode = {0x961cc777, 0x2547, 0x4f9d, {0x81, 0x74, 0x7d, 0x86, 0x18, 0x1b, 0x8a, 0x7a}};
static const GUID kHighPowerMode = {0xded574b5, 0x45a0, 0x4f42, {0x87, 0x37, 0x46, 0x34, 0x5c, 0x09, 0xc2, 0x38}};
static FARPROC PowrProc(const char* name) {
  HMODULE m = GetModuleHandleW(L"powrprof.dll");
  if (!m) m = LoadLibraryW(L"powrprof.dll");
  return m ? GetProcAddress(m, name) : nullptr;
}
static int EnergyMode() {  // 0 low, 1 automatic, 2 high, -1 unavailable
  auto get = (DWORD(WINAPI*)(GUID*))PowrProc("PowerGetEffectiveOverlayScheme");
  GUID g{};
  if (!get || get(&g) != ERROR_SUCCESS) return -1;
  return g == kLowPowerMode ? 0 : g == kHighPowerMode ? 2 : 1;
}
static void SetEnergyMode(int mode) {
  auto set = (DWORD(WINAPI*)(GUID))PowrProc("PowerSetActiveOverlayScheme");
  GUID g = mode == 0 ? kLowPowerMode : mode == 2 ? kHighPowerMode : GUID{};
  if (!set || set(g) != ERROR_SUCCESS) Launch(L"ms-settings:powersleep");  // e.g. a non-Balanced power plan
}

struct StatusMenu : Surface {
  enum Kind { Header, Section, Net, Info, Sep, Action, Dev, Src, Out };
  struct Item { Kind k; std::wstring text, aux; int id = -1; bool checkable = false, checked = false; };
  const float M = 18, PAD = 6, RAD = 12, MW = 280;
  int kind = 0, hot = -1;  // kind: 0 Wi-Fi, 1 Battery, 2 Bluetooth, 3 Now Playing (Playing From and Output)
  std::vector<MediaSource> sources;
  std::wstring mediaSource;  // AUMID the music controls drive now
  unsigned mediaGen = ~0u;
  std::vector<AudioOutput> outputs;
  bool lWas = false, rWas = false;
  WifiState wifi;
  BtState bt;
  unsigned btGen = ~0u;
  std::wstring btPending;  // container of the device being connected or disconnected
  bool btPendingConnect = false;
  ULONGLONG btPendingUntil = 0, btRadioHold = 0;
  std::vector<Item> items;
  static float ItemH(Kind k) {
    return k == Header ? 32.f : k == Src ? 40.f : k == Net || k == Dev || k == Out ? 34.f : k == Sep ? 11.f : k == Section ? 22.f : 24.f;
  }
  float ItemY(int i) { float yy = M + PAD; for (int k = 0; k < i; k++) yy += ItemH(items[k].k); return yy; }
  float ContentH() { float hh = PAD * 2; for (auto& it : items) hh += ItemH(it.k); return hh; }
  void Build() {
    items.clear();
    if (kind == 0) {
      items.push_back({Header, L"Wi-Fi", L"", wifi.hw ? 1 : -1, false, wifi.on});
      if (!wifi.hw) items.push_back({Info, L"No Wi-Fi hardware found"});
      for (int pass = 0; pass < 2 && wifi.on; pass++) {  // pass 0: known networks, pass 1: other networks
        int shown = 0;
        for (int i = 0; i < (int)wifi.nets.size() && shown < (pass ? 8 : 5); i++) {
          if ((wifi.nets[i].known || wifi.nets[i].connected) == (pass == 1)) continue;
          if (!shown++) items.push_back({Section, pass ? L"Other Networks" : wifi.nets[i].connected ? L"Known Network" : L"Known Networks"});
          items.push_back({Net, L"", L"", 100 + i});
        }
      }
      if (wifi.on && wifi.needsLocation) {
        items.push_back({Section, L"Other Networks"});
        items.push_back({Info, L"Windows shows them with Location on"});
        items.push_back({Action, L"Turn On Location…", L"", 4});
      }
      items.push_back({Sep});
      items.push_back({Action, L"Wi-Fi Settings…", L"", 2});
    } else if (kind == 2) {
      items.push_back({Header, L"Bluetooth", L"", bt.hw ? 1 : -1, false, bt.on});
      if (!bt.known) items.push_back({Info, L"Checking…"});
      else if (!bt.hw) items.push_back({Info, L"No Bluetooth hardware found"});
      else if (bt.on) {
        items.push_back({Section, L"Devices"});
        for (int i = 0; i < (int)bt.devices.size() && i < 10; i++) items.push_back({Dev, L"", L"", 200 + i});
        if (bt.devices.empty()) items.push_back({Info, L"No paired devices"});
      }
      items.push_back({Sep});
      items.push_back({Action, L"Bluetooth Settings…", L"", 5});  // pairing new devices lives in Windows Settings
    } else if (kind == 3) {
      items.push_back({Header, L"Now Playing"});
      items.push_back({Section, L"Playing From"});
      for (int i = 0; i < (int)sources.size() && i < 8; i++)
        items.push_back({Src, sources[i].app, sources[i].title, 300 + i, true, sources[i].id == mediaSource});
      if (sources.empty()) items.push_back({Info, L"No apps are playing media"});
      items.push_back({Sep});
      items.push_back({Section, L"Output"});
      for (int i = 0; i < (int)outputs.size() && i < 8; i++) items.push_back({Out, outputs[i].name, L"", 400 + i, true, outputs[i].isDefault});
      if (outputs.empty()) items.push_back({Info, L"No output devices"});
      items.push_back({Sep});
      items.push_back({Action, L"Sound Settings…", L"", 6});
    } else {
      SYSTEM_POWER_STATUS ps{}; GetSystemPowerStatus(&ps);
      bool batt = ps.BatteryFlag != 128 && ps.BatteryLifePercent <= 100;
      items.push_back({Header, L"Battery", batt ? std::to_wstring(ps.BatteryLifePercent) + L"%" : L""});
      items.push_back({Info, ps.ACLineStatus == 1 ? L"Power Source: Power Adapter" : L"Power Source: Battery"});
      if (batt) {
        std::wstring s;
        if (ps.BatteryFlag & 8) s = L"Charging";
        else if (ps.ACLineStatus == 1) s = ps.BatteryLifePercent >= 100 ? L"Fully Charged" : L"Not Charging";
        else if (ps.BatteryLifeTime != (DWORD)-1) {
          wchar_t b[32]; swprintf_s(b, L"%u:%02u remaining", ps.BatteryLifeTime / 3600, ps.BatteryLifeTime / 60 % 60); s = b;
        }
        if (!s.empty()) items.push_back({Info, s});
      }
      if (ps.SystemStatusFlag == 1) items.push_back({Info, L"Energy Saver is on"});
      int mode = EnergyMode();
      if (mode >= 0) {
        items.push_back({Sep});
        items.push_back({Section, L"Energy Mode"});
        const wchar_t* names[3] = {L"Low Power", L"Automatic", L"High Power"};
        for (int i = 0; i < 3; i++) items.push_back({Action, names[i], L"", 10 + i, true, mode == i});
      }
      items.push_back({Sep});
      items.push_back({Action, L"Battery Settings…", L"", 3});
    }
  }
  void Relayout() {
    Build();
    Move(x, y, MW + M * 2, ContentH() + M * 2);
    POINT p; GetCursorPos(&p);
    hot = HitItem(p.x / Sc() - x, p.y / Sc() - y);
    Render();
  }
  void Switch(D2DRT* rt, float cx, float cy, bool on) {
    RectF s = RF(cx - 15, cy - 9, cx + 15, cy + 9);
    FillRound(rt, s, 9, on ? T.accent : (T.dark ? D2D1::ColorF(1, 1, 1, 0.2f) : D2D1::ColorF(0, 0, 0, 0.12f)));
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(on ? s.right - 9 : s.left + 9, cy), 7.5f, 7.5f), Brush(rt, D2D1::ColorF(1, 1, 1)));
  }
  void Lock(D2DRT* rt, float cx, float cy, D2D1_COLOR_F c) {
    StrokeRound(rt, RF(cx - 2.6f, cy - 6, cx + 2.6f, cy + 1), 2.6f, c, 1.3f);
    FillRound(rt, RF(cx - 4.5f, cy - 1.5f, cx + 4.5f, cy + 5), 1.5f, c);
  }
  void Paint(D2DRT* rt) override {
    RectF r = RF(M, M, w - M, h - M);
    Shadow(rt, r, RAD, 14, 0.28f, 4);
    Glass(rt, r, RAD, D2D1::Point2F(x, y), {.strong = true, .sheen = 0.35f});
    float L = M + PAD + 8, R = w - M - PAD - 8;
    for (int i = 0; i < (int)items.size(); i++) {
      auto& it = items[i];
      float yy = ItemY(i), ih = ItemH(it.k), cy = yy + ih / 2;
      bool sel = i == hot;
      switch (it.k) {
        case Header:
          Text(rt, it.text, RF(L, yy, R, yy + ih), 13, T.text, W::Bold);
          if ((kind == 0 && wifi.hw) || (kind == 2 && bt.hw)) Switch(rt, R - 15, cy, it.checked);
          else Text(rt, it.aux, RF(L, yy, R, yy + ih), 13, T.text2, W::Regular, DWRITE_TEXT_ALIGNMENT_TRAILING);
          break;
        case Section: Text(rt, it.text, RF(L, yy + 4, R, yy + ih), 11, T.text2, W::Semibold); break;
        case Info: Text(rt, it.text, RF(L, yy, R, yy + ih), 13, T.text2); break;
        case Sep: rt->FillRectangle(RF(M + 12, cy, w - M - 12, cy + 1), Brush(rt, T.separator)); break;
        case Net: {
          auto& n = wifi.nets[it.id - 100];
          if (sel && !n.connected) FillRound(rt, RF(M + PAD, yy + 1, w - M - PAD, yy + ih - 1), 8, T.hover);
          float cx = L + 13;
          rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 13, 13),
                          Brush(rt, n.connected ? T.accent : (T.dark ? D2D1::ColorF(1, 1, 1, 0.16f) : D2D1::ColorF(0, 0, 0, 0.09f))));
          DrawWifi(rt, cx, cy, 13, n.connected ? D2D1::ColorF(1, 1, 1) : T.text);
          Text(rt, n.ssid, RF(L + 36, yy, R - 20, yy + ih), 13, T.text);
          if (n.secure) Lock(rt, R - 6, cy, T.text2);
          break;
        }
        case Dev: {
          auto& d = bt.devices[it.id - 200];
          if (sel) FillRound(rt, RF(M + PAD, yy + 1, w - M - PAD, yy + ih - 1), 8, T.hover);
          float cx = L + 13;
          rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 13, 13),
                          Brush(rt, d.connected ? T.accent : (T.dark ? D2D1::ColorF(1, 1, 1, 0.16f) : D2D1::ColorF(0, 0, 0, 0.09f))));
          DrawDeviceIcon(rt, d.kind, cx, cy, 16, d.connected ? D2D1::ColorF(1, 1, 1) : T.text);
          bool pending = btPending == d.container && GetTickCount64() < btPendingUntil;
          // macOS shows a connected device's charge as "77%" and a battery glyph at the row's end; pending text wins.
          bool showBatt = !pending && d.connected && d.battery >= 0;
          std::wstring status = pending ? (btPendingConnect ? L"Connecting…" : L"Disconnecting…") :
                                showBatt ? std::to_wstring(d.battery) + L"%" : d.connected ? L"Connected" : L"";
          float gw = showBatt ? 28.f : 0.f;  // the menu bar's battery glyph is 23 wide, plus a gap after the number
          float sw = status.empty() ? 0 : TextWidth(status, 12) + 8 + gw;
          Text(rt, d.name, RF(L + 36, yy, R - sw, yy + ih), 13, T.text);
          if (!status.empty()) Text(rt, status, RF(R - sw, yy, R - gw, yy + ih), 12, T.text2, W::Regular, DWRITE_TEXT_ALIGNMENT_TRAILING);
          if (showBatt) {
            BatteryState bs; bs.present = true; bs.pct = d.battery;
            DrawBatteryIcon(rt, R - 11, cy, bs);
          }
          break;
        }
        case Src: case Out: {  // the picked app / the device playing, filled like macOS's chosen output
          if (sel && !it.checked) FillRound(rt, RF(M + PAD, yy + 1, w - M - PAD, yy + ih - 1), 8, T.hover);
          float cx = L + 13;
          rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 13, 13),
                          Brush(rt, it.checked ? T.accent : (T.dark ? D2D1::ColorF(1, 1, 1, 0.16f) : D2D1::ColorF(0, 0, 0, 0.09f))));
          std::wstring low = Lower(it.text);
          bool phones = low.find(L"headphone") != std::wstring::npos || low.find(L"headset") != std::wstring::npos ||
                        low.find(L"airpods") != std::wstring::npos || low.find(L"buds") != std::wstring::npos;
          wchar_t gl = it.k == Src ? 0xEC4F : phones ? 0xE7F6 : 0xE7F5;
          Glyph(rt, gl, RF(cx - 13, cy - 13, cx + 13, cy + 13), 12, it.checked ? D2D1::ColorF(1, 1, 1) : T.text);
          if (it.k == Src && !it.aux.empty()) {
            Text(rt, it.text, RF(L + 36, yy + 3, R, yy + 21), 13, T.text);
            Text(rt, it.aux, RF(L + 36, yy + 20, R, yy + 36), 11, T.text2);
          } else Text(rt, it.text, RF(L + 36, yy, R, yy + ih), 13, T.text);
          break;
        }
        case Action: {
          if (sel) FillRound(rt, RF(M + PAD, yy, w - M - PAD, yy + ih), 6, T.menuSel);
          D2D1_COLOR_F c = sel ? D2D1::ColorF(1, 1, 1) : T.text;
          if (it.checked) Text(rt, L"✓", RF(L - 2, yy, L + 14, yy + ih), 12, c, W::Semibold);
          Text(rt, it.text, RF(it.checkable ? L + 16 : L, yy, R, yy + ih), 13, c);
          break;
        }
      }
    }
  }
  LRESULT OnNcHit(float mx, float my) override { return InRect(RF(M, M, w - M, h - M), mx, my) ? HTCLIENT : HTTRANSPARENT; }
  int HitItem(float mx, float my) {
    if (mx < M || mx > w - M) return -1;
    for (int i = 0; i < (int)items.size(); i++) {
      float yy = ItemY(i);
      if (my < yy || my >= yy + ItemH(items[i].k) || items[i].id < 0) continue;
      if (items[i].k == Header && mx < w - M - PAD - 8 - 36) return -1;  // only the switch is clickable
      if (items[i].k == Dev && !bt.devices[items[i].id - 200].audio) return -1;  // Windows only exposes connect/disconnect for audio
      return i;
    }
    return -1;
  }
  void Close() { Show(false); if (hwnd) { KillTimer(hwnd, 1); KillTimer(hwnd, 2); } }
  void OnMouse(UINT m, float mx, float my, WPARAM) override {
    int nh = HitItem(mx, my);
    if (nh != hot) { hot = nh; Render(); }
    if (m != WM_LBUTTONUP || hot < 0) return;
    int id = items[hot].id;
    if (id == 1 && kind == 2) {  // Bluetooth switch, same pattern as Wi-Fi
      bt.on = !bt.on;
      if (!bt.on) bt.devices.clear();
      btRadioHold = GetTickCount64() + 3000;
      BluetoothSetRadio(bt.on);
      Relayout();
      return;
    }
    if (id >= 300 && id < 400) {  // Playing From: stays open, like macOS's lists; Control Center shows the pick next time
      mediaSource = sources[id - 300].id;
      MediaPick(mediaSource);
      Relayout();
      return;
    }
    if (id >= 400) {  // Output: the new default for every app; Windows refusing it opens Sound settings
      if (!AudioSetOutput(outputs[id - 400].id)) { MessageBeep(MB_ICONWARNING); Close(); Launch(L"ms-settings:sound"); return; }
      outputs = AudioOutputs();
      Relayout();
      return;
    }
    if (id >= 200) {  // stays open so the row can show Connecting… and then Connected, as on macOS
      auto& d = bt.devices[id - 200];
      btPending = d.container; btPendingConnect = !d.connected; btPendingUntil = GetTickCount64() + 8000;
      BluetoothConnect(d.container, btPendingConnect);
      Render();
      return;
    }
    if (id == 1) {  // Wi-Fi switch: flip now, the refresh timer confirms the real state
      wifi.on = !wifi.on;
      SetWifiRadio(wifi.on);
      if (!wifi.on) wifi.nets.clear();
      Relayout();
      return;
    }
    if (id >= 100 && wifi.nets[id - 100].connected) return;  // clicking the current network does nothing, as on macOS
    WifiNet net = id >= 100 ? wifi.nets[id - 100] : WifiNet{};
    Close();
    if (id == 2) Launch(L"ms-settings:network-wifi");
    else if (id == 3) Launch(L"ms-settings:batterysaver");
    else if (id == 4) Launch(L"ms-settings:privacy-location");
    else if (id == 5) Launch(L"ms-settings:bluetooth");
    else if (id == 6) Launch(L"ms-settings:sound");
    else if (id >= 10 && id <= 12) SetEnergyMode(id - 10);
    else if (id >= 100 && net.known) {
      WLAN_CONNECTION_PARAMETERS cp{};
      cp.wlanConnectionMode = wlan_connection_mode_profile;
      cp.strProfile = net.profile.c_str();
      cp.dot11BssType = dot11_BSS_type_any;
      WlanConnect(Wlan(), &wifi.iface, &cp, nullptr);
    } else if (id >= 100) Launch(L"ms-availablenetworks:");  // new network: Windows asks for the password
  }
  void OnTimer(UINT_PTR id) override {
    if (id == 2) {
      if (kind == 2) { BluetoothRefresh(); return; }  // the result arrives through the generation check below
      if (kind == 3) {  // media arrives through the generation check below; devices come and go (headphones, HDMI)
        MediaRefresh();
        auto o = AudioOutputs();
        bool same = o.size() == outputs.size();
        for (size_t i = 0; same && i < o.size(); i++) same = o[i].id == outputs[i].id && o[i].isDefault == outputs[i].isDefault;
        if (!same) { outputs = std::move(o); Relayout(); }
        return;
      }
      if (kind == 0) wifi = QueryWifi(false);
      Relayout();
      return;
    }
    if (kind == 2 && BluetoothGeneration() != btGen && GetTickCount64() > btRadioHold) {
      btGen = BluetoothGeneration(); bt = BluetoothState();
      for (auto& d : bt.devices) if (d.container == btPending && d.connected == btPendingConnect) btPending.clear();
      Relayout();
    } else if (kind == 2 && !btPending.empty() && GetTickCount64() > btPendingUntil) { btPending.clear(); Render(); }
    if (kind == 3 && MediaGeneration() != mediaGen) {
      mediaGen = MediaGeneration(); sources = MediaSources(); mediaSource = MediaState().source;
      Relayout();
    }
    // Same outside-click rule as the dropdown menus: only a new press dismisses.
    bool l = GetAsyncKeyState(VK_LBUTTON) & 0x8000, r = GetAsyncKeyState(VK_RBUTTON) & 0x8000;
    bool lPress = l && !lWas, rPress = r && !rWas;
    lWas = l; rWas = r;
    POINT p; GetCursorPos(&p);
    float px = p.x / Sc(), py = p.y / Sc();
    bool inPanel = InRect(RF(x + M, y + M, x + w - M, y + h - M), px, py), inBar = InAnyBar(p);
    if ((GetAsyncKeyState(VK_ESCAPE) & 0x8000) || (lPress && !inPanel && !inBar) || (rPress && !inPanel)) Close();
  }
};
static StatusMenu s_status;
bool StatusMenuOpen() { return s_status.visible; }
void CloseStatusMenu() { if (s_status.visible) s_status.Close(); }
static void PlaceStatusMenu(int kind, float anchorX) {
  s_status.kind = kind;
  if (kind == 0) s_status.wifi = QueryWifi(!g_snapshot);
  if (kind == 2) {
    BluetoothRefresh();
    s_status.bt = BluetoothState(); s_status.btGen = BluetoothGeneration();
    s_status.btPending.clear(); s_status.btRadioHold = 0;
  }
  if (kind == 3) {
    MediaRefresh();
    s_status.mediaGen = MediaGeneration();
    s_status.sources = MediaSources(); s_status.mediaSource = MediaState().source;
    s_status.outputs = AudioOutputs();
  }
  s_status.Build();
  s_status.hot = -1;
  float W2 = s_status.MW + s_status.M * 2;
  RectF b = PopBar();
  s_status.dpiScale = PopScale();
  s_status.Move(std::min(anchorX - s_status.M, b.right - W2 + s_status.M - 6), b.top + MBH + 2 - s_status.M, W2, s_status.ContentH() + s_status.M * 2);
}
static void ToggleStatusMenu(int kind, float anchorX) {
  if (s_status.visible && s_status.kind == kind) { s_status.Close(); return; }
  CloseMenu();
  CloseNotificationCenter();
  if (s_cc.visible) ToggleControlCenter();
  PlaceStatusMenu(kind, anchorX);
  s_status.lWas = GetAsyncKeyState(VK_LBUTTON) & 0x8000;
  s_status.rWas = GetAsyncKeyState(VK_RBUTTON) & 0x8000;
  s_status.Show(true);
  if (s_status.hwnd) {
    SetWindowPos(s_status.hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetTimer(s_status.hwnd, 1, 30, nullptr);
    SetTimer(s_status.hwnd, 2, 2500, nullptr);
  }
}
// macOS swaps Control Center for the module's detail view in the same spot; the right-aligned menu sits where Control Center was.
static void OpenCcDetail(int kind) {
  if (s_status.visible) s_status.Close();
  ToggleStatusMenu(kind, 1e6f);
}
static void CcWifiInfo(bool* on, std::wstring* network) {
  WifiState st = QueryWifi(false);
  *on = st.hw && st.on;
  network->clear();
  for (auto& n : st.nets) if (n.connected) { *network = n.ssid; break; }
}

// ---------- About This PC ----------
struct About : Surface {
  const float M = 30, WW = 290, WH = 380;
  bool lightsHover = false;
  std::wstring cpu, mem, disp, os;
  void Gather() {
    wchar_t buf[256]; DWORD sz = sizeof(buf);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"ProcessorNameString", RRF_RT_REG_SZ, nullptr, buf, &sz) == ERROR_SUCCESS) cpu = buf;
    while (!cpu.empty() && cpu.back() == L' ') cpu.pop_back();
    MEMORYSTATUSEX ms{sizeof(ms)}; GlobalMemoryStatusEx(&ms);
    mem = std::to_wstring((ms.ullTotalPhys + (512ull << 20)) >> 30) + L" GB";
    disp = std::to_wstring(G.screenW) + L" × " + std::to_wstring(G.screenH);
    if (int n = GetSystemMetrics(SM_CMONITORS); n > 1) disp += L" + " + std::to_wstring(n - 1) + L" more";
    sz = sizeof(buf);
    std::wstring build;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"CurrentBuild", RRF_RT_REG_SZ, nullptr, buf, &sz) == ERROR_SUCCESS) build = buf;
    sz = sizeof(buf);
    std::wstring ver = L"Windows 11";
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"DisplayVersion", RRF_RT_REG_SZ, nullptr, buf, &sz) == ERROR_SUCCESS) ver += L" " + std::wstring(buf);
    os = ver + (build.empty() ? L"" : L" (" + build + L")");
  }
  void Paint(D2DRT* rt) override {
    RectF r = RF(M, M, w - M, h - M);
    Shadow(rt, r, 18, 24, 0.35f, 10);
    Glass(rt, r, 18, D2D1::Point2F(x, y), {.tint = T.dark ? 0.54f : 0.50f, .strong = true, .sheen = 0.5f, .blur = 11});
    DrawTrafficLights(rt, r.left + 14, r.top + 14, lightsHover, true);
    DrawIcon(rt, Icon::Emblem, RXYWH((w - 96) / 2, r.top + 44, 96, 96));
    Text(rt, L"LarpOS", RF(r.left, r.top + 150, r.right, r.top + 182), 24, T.text, W::Bold, DWRITE_TEXT_ALIGNMENT_CENTER);
    Text(rt, L"Version 1.0 · Golden Gate style", RF(r.left, r.top + 182, r.right, r.top + 200), 11, T.text2, W::Regular, DWRITE_TEXT_ALIGNMENT_CENTER);
    const wchar_t* keys[] = {L"Chip", L"Memory", L"Display", L"System"};
    std::wstring vals[] = {cpu, mem, disp, os};
    for (int i = 0; i < 4; i++) {
      float yy = r.top + 216 + i * 20;
      Text(rt, keys[i], RF(r.left + 14, yy, r.left + 100, yy + 20), 11, T.text, W::Semibold, DWRITE_TEXT_ALIGNMENT_TRAILING);
      Text(rt, vals[i], RF(r.left + 108, yy, r.right - 12, yy + 20), 11, T.text2);
    }
    RectF b = RF((w - 110) / 2, r.bottom - 46, (w + 110) / 2, r.bottom - 22);
    FillRound(rt, b, 12, T.dark ? D2D1::ColorF(1, 1, 1, 0.14f) : D2D1::ColorF(0, 0, 0, 0.07f));
    Text(rt, L"More Info…", b, 13, T.text, W::Regular, DWRITE_TEXT_ALIGNMENT_CENTER);
  }
  LRESULT OnNcHit(float mx, float my) override {
    if (mx < M || my < M || mx > w - M || my > h - M) return HTTRANSPARENT;
    if (my < M + 34 && mx > M + 70) return HTCAPTION;
    return HTCLIENT;
  }
  void OnMouse(UINT m, float mx, float my, WPARAM) override {
    bool lh = InRect(RF(M + 10, M + 10, M + 74, M + 30), mx, my);
    if (lh != lightsHover) { lightsHover = lh; Render(); }
    if (m == WM_LBUTTONUP && lh && mx < M + 30) Show(false);
    if (m == WM_LBUTTONUP && InRect(RF((w - 110) / 2, h - M - 46, (w + 110) / 2, h - M - 22), mx, my)) Launch(L"ms-settings:about");
  }
};
static About s_about;
void ShowAbout() {
  CloseMenu();
  if (s_about.cpu.empty()) s_about.Gather();
  float W2 = s_about.WW + s_about.M * 2, H2 = s_about.WH + s_about.M * 2;
  s_about.Move(G.sw() / 2 - W2 / 2, G.sh() * 0.2f, W2, H2);
  s_about.Show(true);
  if (s_about.hwnd) SetForegroundWindow(s_about.hwnd);
}

// ---------- Restart / Shut Down confirmation (macOS-style alert with a 60 s countdown) ----------
// Centered text that wraps onto as many lines as it needs (the shared Text() trims to one line).
static void WrappedText(D2DRT* rt, const std::wstring& s, RectF r, float size, D2D1_COLOR_F c, W wt) {
  Com<IDWriteTextLayout> lay;
  if (FAILED(G.dw->CreateTextLayout(s.c_str(), (UINT32)s.size(), Font(size, wt), r.right - r.left, r.bottom - r.top, &lay))) return;
  lay->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
  lay->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
  lay->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
  rt->DrawTextLayout(D2D1::Point2F(r.left, r.top), lay, Brush(rt, c));
}
struct PowerAlert : Surface {
  const float M = 30, WW = 272, WH = 236;
  bool restart = false;
  int left = 60, hot = -1;  // seconds until it goes ahead; hovered button (0 Cancel, 1 confirm)
  RectF Btn(int i) const { float bw = (WW - 16 * 2 - 8) / 2, bx = M + 16 + i * (bw + 8); return RXYWH(bx, h - M - 16 - 28, bw, 28); }
  void Paint(D2DRT* rt) override {
    RectF r = RF(M, M, w - M, h - M);
    Shadow(rt, r, 22, 24, 0.35f, 10);
    Glass(rt, r, 22, D2D1::Point2F(x, y), {.tint = T.dark ? 0.54f : 0.50f, .strong = true, .sheen = 0.5f, .blur = 11});
    DrawIcon(rt, Icon::Emblem, RXYWH((w - 64) / 2, r.top + 20, 64, 64));
    WrappedText(rt, restart ? L"Are you sure you want to restart your computer now?" : L"Are you sure you want to shut down your computer now?",
                RF(r.left + 18, r.top + 96, r.right - 18, r.top + 134), 13, T.text, W::Bold);
    std::wstring msg = L"If you do nothing, the computer will " + std::wstring(restart ? L"restart" : L"shut down") +
                       L" automatically in " + std::to_wstring(left) + (left == 1 ? L" second." : L" seconds.");
    WrappedText(rt, msg, RF(r.left + 18, r.top + 138, r.right - 18, r.top + 170), 11, T.text2, W::Regular);
    for (int i = 0; i < 2; i++) {
      RectF b = Btn(i);
      D2D1_COLOR_F fill = i ? T.accent : (T.dark ? D2D1::ColorF(1, 1, 1, 0.16f) : D2D1::ColorF(0, 0, 0, 0.08f));
      if (hot == i) { if (i) fill = D2D1::ColorF(fill.r * 0.88f, fill.g * 0.88f, fill.b * 0.88f); else fill.a += 0.06f; }
      FillRound(rt, b, 14, fill);
      Text(rt, i ? (restart ? L"Restart" : L"Shut Down") : L"Cancel", b, 13, i ? D2D1::ColorF(1, 1, 1) : T.text,
           i ? W::Semibold : W::Regular, DWRITE_TEXT_ALIGNMENT_CENTER);
    }
  }
  LRESULT OnNcHit(float mx, float my) override {
    if (mx < M || my < M || mx > w - M || my > h - M) return HTTRANSPARENT;
    return my < M + 90 ? HTCAPTION : HTCLIENT;
  }
  void Finish(bool go) {
    if (hwnd) KillTimer(hwnd, 1);
    Show(false);
    if (go) Launch(L"shutdown.exe", restart ? L"/r /t 0" : L"/s /t 0");
  }
  void OnMouse(UINT m, float mx, float my, WPARAM) override {
    int hh = InRect(Btn(0), mx, my) ? 0 : InRect(Btn(1), mx, my) ? 1 : -1;
    if (hh != hot) { hot = hh; Render(); }
    if (m == WM_LBUTTONUP && hh >= 0) Finish(hh == 1);
  }
  void OnKey(UINT m, WPARAM wp, LPARAM) override {
    if (m != WM_KEYDOWN) return;
    if (wp == VK_ESCAPE) Finish(false);
    else if (wp == VK_RETURN) Finish(true);
  }
  void OnTimer(UINT_PTR) override { if (--left <= 0) Finish(true); else Render(); }
};
static PowerAlert s_power;
static void ConfirmPower(bool restart) {
  CloseMenu();
  if (!s_power.hwnd) s_power.Create(WS_EX_TOPMOST, true);
  s_power.restart = restart; s_power.left = 60; s_power.hot = -1;
  float W2 = s_power.WW + s_power.M * 2, H2 = s_power.WH + s_power.M * 2;
  s_power.Move(G.sw() / 2 - W2 / 2, G.sh() * 0.28f, W2, H2);
  s_power.Show(true);
  if (s_power.hwnd) { SetForegroundWindow(s_power.hwnd); SetTimer(s_power.hwnd, 1, 1000, nullptr); }
}

// ---------- Notification Center, banners and the level pop-up ----------
#pragma comment(lib, "winmm.lib")
static const float kCardW = 344, kCardRad = 22;
static D2D1_COLOR_F CalRed() { return T.dark ? RGBAf(0xFF453A) : RGBAf(0xFF3B30); }
// Darker than Control Center in dark mode: notification text sits over any wallpaper and must stay legible.
static float CardTint() { return T.dark ? 0.56f : 0.32f; }
static double NowSecs() {
  static LARGE_INTEGER f{}; if (!f.QuadPart) QueryPerformanceFrequency(&f);
  LARGE_INTEGER t; QueryPerformanceCounter(&t);
  return double(t.QuadPart) / double(f.QuadPart);
}
// Horizontal slide of a whole surface: the window moves, it is not re-rendered, so the glass backdrop follows it.
struct Slide {
  double t0 = 0; float from = 0, to = 0, dur = 0; bool on = false, easeIn = false;
  static inline int s_periods = 0;  // 1 ms timer resolution while any slide runs, so 8 ms ticks stay even
  void Start(HWND h, float f, float t, float d, bool in) {
    if (!on && h && s_periods++ == 0) timeBeginPeriod(1);
    t0 = NowSecs(); from = f; to = t; dur = d; on = true; easeIn = in;
    if (h) SetTimer(h, 7, 8, nullptr);
  }
  void Stop(HWND h) {
    if (!on) return;
    on = false;
    if (h) { KillTimer(h, 7); if (--s_periods == 0) timeEndPeriod(1); }
  }
  float Value(bool* done) const {
    float p = dur > 0 ? std::clamp(float((NowSecs() - t0) / dur), 0.f, 1.f) : 1.f;
    *done = p >= 1;
    float e = easeIn ? p * p * p : 1 - (1 - p) * (1 - p) * (1 - p);
    return from + (to - from) * e;
  }
};
static void MoveSurfaceX(Surface& s, float nx) {
  if (!s.hwnd) { s.x = nx; return; }
  SetWindowPos(s.hwnd, nullptr, int(std::lround(nx * s.Sc())), int(std::lround(s.y * s.Sc())), 0, 0,
               SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
  s.x = nx;
}

// App logos decoded once per notification id at 2x the 32 pt tile.
static D2DRT* s_logoRt = nullptr;
static std::map<unsigned, ID2D1Bitmap*> s_logos;
static ID2D1Bitmap* NotifLogo(D2DRT* rt, const Notif& n) {
  if (n.icon.empty()) return nullptr;
  if (rt != s_logoRt) { for (auto& [k, b] : s_logos) if (b) b->Release(); s_logos.clear(); s_logoRt = rt; }
  auto it = s_logos.find(n.id);
  if (it != s_logos.end()) return it->second;
  ID2D1Bitmap* bmp = nullptr;
  Com<IWICStream> st; Com<IWICBitmapDecoder> dec; Com<IWICBitmapFrameDecode> fr; Com<IWICBitmapScaler> sc; Com<IWICFormatConverter> cv;
  UINT px = (UINT)std::ceil(64 * std::max(1.f, G.scale / 2));
  if (SUCCEEDED(G.wic->CreateStream(&st)) && SUCCEEDED(st->InitializeFromMemory((BYTE*)n.icon.data(), (DWORD)n.icon.size())) &&
      SUCCEEDED(G.wic->CreateDecoderFromStream(st, nullptr, WICDecodeMetadataCacheOnLoad, &dec)) && SUCCEEDED(dec->GetFrame(0, &fr)) &&
      SUCCEEDED(G.wic->CreateBitmapScaler(&sc)) && SUCCEEDED(sc->Initialize(fr, px, px, WICBitmapInterpolationModeFant)) &&
      SUCCEEDED(G.wic->CreateFormatConverter(&cv)) &&
      SUCCEEDED(cv->Initialize(sc, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeMedianCut)))
    rt->CreateBitmapFromWicBitmap(cv, nullptr, &bmp);
  s_logos[n.id] = bmp;  // null too, so a bad image isn't decoded again
  return bmp;
}
static void ForgetLogos(const std::vector<Notif>& keep) {
  for (auto it = s_logos.begin(); it != s_logos.end();) {
    bool used = std::any_of(keep.begin(), keep.end(), [&](const Notif& n) { return n.id == it->first; });
    if (used) { ++it; continue; }
    if (it->second) it->second->Release();
    it = s_logos.erase(it);
  }
}
static std::wstring NotifTime(const FILETIME& ft) {
  FILETIME now; GetSystemTimeAsFileTime(&now);
  long long d = (long long)((ULARGE_INTEGER{{now.dwLowDateTime, now.dwHighDateTime}}.QuadPart -
                             ULARGE_INTEGER{{ft.dwLowDateTime, ft.dwHighDateTime}}.QuadPart) / 10000000ULL);
  if (ULARGE_INTEGER{{ft.dwLowDateTime, ft.dwHighDateTime}}.QuadPart > ULARGE_INTEGER{{now.dwLowDateTime, now.dwHighDateTime}}.QuadPart) d = 0;
  if (d < 60) return L"now";
  if (d < 3600) return std::to_wstring(d / 60) + L"m ago";
  FILETIME lf; SYSTEMTIME t, today; FileTimeToLocalFileTime(&ft, &lf); FileTimeToSystemTime(&lf, &t); GetLocalTime(&today);
  auto dayNo = [](SYSTEMTIME s) { s.wHour = s.wMinute = s.wSecond = s.wMilliseconds = 0; FILETIME f; SystemTimeToFileTime(&s, &f);
                                  return (long long)(ULARGE_INTEGER{{f.dwLowDateTime, f.dwHighDateTime}}.QuadPart / 864000000000ULL); };
  long long days = dayNo(today) - dayNo(t);
  wchar_t buf[64];
  if (days <= 0) { GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, &t, nullptr, buf, 64); return buf; }
  if (days == 1) return L"Yesterday";
  GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, DATE_SHORTDATE, &t, nullptr, buf, 64, nullptr);
  return buf;
}
// Wrapping text clipped to r's height, the last visible line ending in an ellipsis.
static IDWriteTextLayout* LinesLayout(const std::wstring& s, float wdt, float hgt, float size, W wt) {
  IDWriteTextLayout* tl = nullptr;
  if (FAILED(G.dw->CreateTextLayout(s.c_str(), (UINT32)s.size(), Font(size, wt), wdt, hgt, &tl))) return nullptr;
  tl->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
  tl->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
  tl->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
  Com<IDWriteInlineObject> ell;
  DWRITE_TRIMMING tr{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
  if (SUCCEEDED(G.dw->CreateEllipsisTrimmingSign(tl, &ell))) tl->SetTrimming(&tr, ell);
  return tl;
}
static int BodyLines(const std::wstring& s, float wdt) {
  if (s.empty()) return 0;
  Com<IDWriteTextLayout> tl; tl.p = LinesLayout(s, wdt, 1000, 13, W::Regular);
  if (!tl) return 1;
  DWRITE_TEXT_METRICS m; tl->GetMetrics(&m);
  return std::clamp((int)m.lineCount, 1, 2);
}
static const float kLine = 17;
static float NotifCardH(const Notif& n) {
  float tw = kCardW - 14 - 32 - 10 - 14;
  return std::max(60.f, 14 + 18 + kLine * BodyLines(n.body, tw) + 13);
}
static void SquircleLetter(D2DRT* rt, RectF r, const std::wstring& app) {
  FillRound(rt, r, (r.right - r.left) * 0.225f, T.accent);
  std::wstring ch = app.empty() ? L"?" : std::wstring(1, (wchar_t)towupper(app[0]));
  Text(rt, ch, r, 16, D2D1::ColorF(1, 1, 1), W::Semibold, DWRITE_TEXT_ALIGNMENT_CENTER);
}
static void CardGlass(D2DRT* rt, RectF r, D2D1_POINT_2F origin, float soft = 1) {
  Shadow(rt, r, kCardRad, 14, 0.16f * soft, 4);
  Glass(rt, r, kCardRad, origin, {.tint = CardTint()});
}
// One notification card's content (the glass is drawn by the caller).
static void NotifContent(D2DRT* rt, RectF r, const Notif& n) {
  RectF ic = RXYWH(r.left + 14, r.top + 14, 32, 32);
  if (auto* bm = NotifLogo(rt, n)) rt->DrawBitmap(bm, ic, 1, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
  else SquircleLetter(rt, ic, n.app);
  float tx = ic.right + 10, tr = r.right - 14;
  std::wstring when = NotifTime(n.time);
  float ww = TextWidth(when, 11);
  Text(rt, when, RF(tr - ww - 1, r.top + 14, tr, r.top + 32), 11, T.text2, W::Regular, DWRITE_TEXT_ALIGNMENT_TRAILING);
  Text(rt, n.title.empty() ? n.app : n.title, RF(tx, r.top + 14, tr - ww - 8, r.top + 32), 13, T.text, W::Semibold);
  if (!n.body.empty()) {
    Com<IDWriteTextLayout> tl; tl.p = LinesLayout(n.body, tr - tx, kLine * 2 + 1, 13, W::Regular);
    if (tl) {
      DWRITE_LINE_SPACING_METHOD m = DWRITE_LINE_SPACING_METHOD_UNIFORM;
      tl->SetLineSpacing(m, kLine, kLine * 0.8f);
      rt->DrawTextLayout(D2D1::Point2F(tx, r.top + 32), tl, Brush(rt, T.text), D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }
  }
}
// The 18 pt close button macOS shows over a hovered card's top-left corner.
static RectF CloseDotRect(RectF card) { return RXYWH(card.left - 5, card.top - 5, 18, 18); }
static void CloseDot(D2DRT* rt, RectF r, D2D1_POINT_2F origin) {
  Shadow(rt, r, 9, 6, 0.18f, 1);
  Glass(rt, r, 9, origin, {.tint = T.dark ? 0.5f : 0.6f, .sheen = 0.5f});
  float cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2, k = 3.2f;
  auto b = Brush(rt, T.text2);
  rt->DrawLine(D2D1::Point2F(cx - k, cy - k), D2D1::Point2F(cx + k, cy + k), b, 1.4f);
  rt->DrawLine(D2D1::Point2F(cx + k, cy - k), D2D1::Point2F(cx - k, cy + k), b, 1.4f);
}
static ID2D1StrokeStyle* RoundCaps() {
  static ID2D1StrokeStyle* s = nullptr;
  if (!s) G.d2d->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND), nullptr, 0, &s);
  return s;
}
static std::vector<Notif> DemoNotifications() {  // --snapshot has no Windows notifications
  FILETIME now; GetSystemTimeAsFileTime(&now);
  auto ago = [&](int sec) { ULARGE_INTEGER u{{now.dwLowDateTime, now.dwHighDateTime}}; u.QuadPart -= sec * 10000000ULL; return FILETIME{u.LowPart, u.HighPart}; };
  std::vector<Notif> v(4);
  v[0] = {101, L"Microsoft Teams", L"MSTeams_8wekyb3d8bbwe!MSTeams", L"Priya Raman", L"Can you take a look at the deck before the 3 pm review? I left comments on slides 4 and 7.", ago(20)};
  v[1] = {102, L"Outlook", L"Microsoft.OutlookForWindows_8wekyb3d8bbwe!Microsoft.OutlookforWindows", L"Quarterly planning", L"Daniel Kim: Agenda attached for Thursday.", ago(6 * 60)};
  v[2] = {103, L"Microsoft Teams", L"MSTeams_8wekyb3d8bbwe!MSTeams", L"Design sync", L"Marco: shipped the new icons", ago(14 * 60)};
  v[3] = {104, L"Windows Security", L"Windows.Defender", L"Virus & threat protection", L"No current threats. Last scan: today.", ago(3 * 3600)};
  return v;
}

struct NotificationCenter : Surface {
  const float M = 24, CW = kCardW;
  std::vector<Notif> list;
  std::wstring expanded;  // aumid of the stack shown open
  struct Card { RectF r; unsigned id; std::wstring aumid; bool stack; };
  struct Btn { RectF r; int kind; unsigned id; std::wstring aumid; };  // 1 dismiss, 2 clear app, 3 show less
  std::vector<Card> cards;
  std::vector<Btn> btns;
  int hover = -1;
  float baseX = 0, contentBottom = 0;
  Slide slide;
  bool closing = false;
  int lastSec = -1;
  BtState btSt;  // for the Batteries widget; snapshots fill it with demo devices
  unsigned btStGen = ~0u;
  // Widgets can be removed (right-click > Remove Widget) and added back (Edit Widgets), as on macOS. The removed ones
  // are saved by name in %APPDATA%\LarpOS\widgets.txt.
  static constexpr const wchar_t* kWidgetNames[4] = {L"Now Playing", L"Calendar", L"Clock", L"Batteries"};
  bool hiddenW[4] = {}, widgetsLoaded = false;
  std::vector<std::pair<RectF, int>> wrects;  // drawn widgets and their index into kWidgetNames
  RectF editBtn{};
  static std::wstring WidgetFile() { return DataDir() + L"\\widgets.txt"; }
  void LoadWidgets() {
    if (widgetsLoaded) return;
    widgetsLoaded = true;
    FILE* f = nullptr;
    if (g_snapshot || _wfopen_s(&f, WidgetFile().c_str(), L"r, ccs=UTF-8") || !f) return;
    wchar_t line[128];
    while (fgetws(line, 128, f)) {
      std::wstring s = line;
      while (!s.empty() && (s.back() == L'\n' || s.back() == L'\r')) s.pop_back();
      for (int k = 0; k < 4; k++) if (s == kWidgetNames[k]) hiddenW[k] = true;
    }
    fclose(f);
  }
  void SaveWidgets() {
    FILE* f = nullptr;
    if (g_snapshot || _wfopen_s(&f, WidgetFile().c_str(), L"w, ccs=UTF-8") || !f) return;
    for (int k = 0; k < 4; k++) if (hiddenW[k]) fwprintf(f, L"%s\n", kWidgetNames[k]);
    fclose(f);
  }
  void SetWidget(int k, bool shown) { hiddenW[k] = !shown; SaveWidgets(); hover = -1; Render(); }
  void EditWidgetsMenu() {
    std::vector<MenuItem> items;
    for (int k = 0; k < 4; k++)
      items.push_back({kWidgetNames[k], L"", [this, k] { SetWidget(k, hiddenW[k]); }, false, true, false, [this, k] { return !hiddenW[k]; }});
    float mh = 10 + 22.f * items.size(), mw = 200;
    ShowMenu(x + (editBtn.left + editBtn.right) / 2 - mw / 2, y + editBtn.top - 6 - mh, std::move(items), mw);
  }
  void PollBluetooth() {
    if (g_snapshot || BluetoothGeneration() == btStGen) return;
    btStGen = BluetoothGeneration(); btSt = BluetoothState();
  }
  struct Group { std::wstring aumid, app; std::vector<const Notif*> items; };
  std::vector<Group> Groups() const {
    std::vector<Group> g;
    for (auto& n : list) {
      auto it = std::find_if(g.begin(), g.end(), [&](const Group& x) { return x.aumid == n.aumid; });
      if (it == g.end()) { g.push_back({n.aumid, n.app, {}}); it = g.end() - 1; }
      it->items.push_back(&n);
    }
    return g;
  }
  void Refresh() {
    if (g_snapshot) return;
    list = Notifications();
    ForgetLogos(list);
    if (hover >= (int)cards.size()) hover = -1;
  }
  void Calendar(D2DRT* rt, RectF r) {
    SYSTEMTIME t; GetLocalTime(&t);
    wchar_t wd[32], mon[32];
    GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &t, L"dddd", wd, 32, nullptr);
    GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &t, L"MMMM", mon, 32, nullptr);
    std::wstring wdU = wd, monU = mon;
    for (auto& c : wdU) c = towupper(c);
    for (auto& c : monU) c = towupper(c);
    float L = r.left + 16, top = r.top + 14;
    Text(rt, wdU, RF(L, top, r.left + 170, top + 16), 11, CalRed(), W::Semibold);
    Text(rt, std::to_wstring(t.wDay), RF(L - 2, top + 16, r.left + 170, top + 66), 40, T.text, W::Regular,
         DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    // LarpOS reads no calendar yet; where Group Policy denies apps the calendar (AppPrivacy\LetAppsAccessCalendar = 2,
    // as on Tesla laptops), say so, as the empty notification list does.
    static const bool calDenied = [] {
      DWORD v = 0, n = sizeof(v);
      return RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Windows\\AppPrivacy", L"LetAppsAccessCalendar",
                          RRF_RT_REG_DWORD, nullptr, &v, &n) == ERROR_SUCCESS && v == 2;
    }();
    if (calDenied) {
      Text(rt, L"Events managed by", RF(L, r.bottom - 50, r.left + 170, r.bottom - 34), 12, T.text2);
      Text(rt, L"your organization", RF(L, r.bottom - 34, r.left + 170, r.bottom - 16), 12, T.text2);
    } else
      Text(rt, L"No calendar connected", RF(L, r.bottom - 34, r.left + 170, r.bottom - 16), 12, T.text2);
    // Month grid on the right.
    wchar_t fd[4] = L"6"; GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, LOCALE_IFIRSTDAYOFWEEK, fd, 4);
    int first = (_wtoi(fd) + 1) % 7;  // 0 = Sunday, like wDayOfWeek
    SYSTEMTIME d1 = t; d1.wDay = 1; d1.wHour = 12; FILETIME f; SystemTimeToFileTime(&d1, &f); FileTimeToSystemTime(&f, &d1);
    static const int mdays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int nd = mdays[t.wMonth - 1] + (t.wMonth == 2 && ((t.wYear % 4 == 0 && t.wYear % 100) || t.wYear % 400 == 0));
    float gl = r.left + 186, gr = r.right - 12, cw = (gr - gl) / 7;
    Text(rt, monU, RF(gl + 4, top, gr, top + 16), 11, CalRed(), W::Semibold);
    for (int i = 0; i < 7; i++) {
      wchar_t nm[16]; int dow = (first + i) % 7;  // LOCALE_SSHORTESTDAYNAME1 is Monday
      GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, LOCALE_SSHORTESTDAYNAME1 + (dow + 6) % 7, nm, 16);
      std::wstring s(1, (wchar_t)towupper(nm[0]));
      Text(rt, s, RF(gl + cw * i, top + 20, gl + cw * (i + 1), top + 34), 10, T.text2, W::Semibold, DWRITE_TEXT_ALIGNMENT_CENTER);
    }
    int col = (d1.wDayOfWeek - first + 7) % 7, row = 0;
    float gy = top + 38, rh = 17.5f;
    for (int dd = 1; dd <= nd; dd++) {
      RectF c = RF(gl + cw * col, gy + rh * row, gl + cw * (col + 1), gy + rh * (row + 1));
      bool today = dd == t.wDay;
      if (today) rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F((c.left + c.right) / 2, (c.top + c.bottom) / 2), 8.5f, 8.5f), Brush(rt, CalRed()));
      Text(rt, std::to_wstring(dd), c, 11, today ? D2D1::ColorF(1, 1, 1) : T.text, today ? W::Semibold : W::Regular, DWRITE_TEXT_ALIGNMENT_CENTER);
      if (++col == 7) { col = 0; row++; }
    }
  }
  static std::wstring ZoneCity() {
    DYNAMIC_TIME_ZONE_INFORMATION z{};
    if (GetDynamicTimeZoneInformation(&z) == TIME_ZONE_ID_INVALID) return L"Local";
    std::wstring s = z.StandardName;
    size_t p = s.find(L" Standard Time");
    if (p == std::wstring::npos) p = s.find(L" Time");
    if (p != std::wstring::npos && p > 0) s = s.substr(0, p);
    return s.empty() || s.size() > 18 ? L"Local" : s;
  }
  void Clock(D2DRT* rt, RectF r) {
    SYSTEMTIME t; GetLocalTime(&t);
    float cx = (r.left + r.right) / 2, cy = r.top + 70, R = 54;
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), R, R), Brush(rt, T.dark ? RGBAf(0x1C1C1E) : D2D1::ColorF(1, 1, 1)));
    if (!T.dark) rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), R, R), Brush(rt, D2D1::ColorF(0, 0, 0, 0.06f)), 1);
    D2D1_COLOR_F ink = T.dark ? D2D1::ColorF(1, 1, 1) : RGBAf(0x1C1C1E);
    const float PI = 3.14159265f;
    for (int i = 1; i <= 12; i++) {
      float a = i * PI / 6, nx = cx + std::sin(a) * (R - 11), ny = cy - std::cos(a) * (R - 11);
      Text(rt, std::to_wstring(i), RF(nx - 10, ny - 8, nx + 10, ny + 8), 11, ink, W::Medium, DWRITE_TEXT_ALIGNMENT_CENTER);
    }
    auto hand = [&](float a, float len, float wdt, D2D1_COLOR_F c, float tail = 0) {
      rt->DrawLine(D2D1::Point2F(cx - std::sin(a) * tail, cy + std::cos(a) * tail), D2D1::Point2F(cx + std::sin(a) * len, cy - std::cos(a) * len),
                   Brush(rt, c), wdt, RoundCaps());
    };
    float sec = t.wSecond, mn = t.wMinute + sec / 60, hr = (t.wHour % 12) + mn / 60;
    hand(hr * PI / 6, R * 0.5f, 3.5f, ink);
    hand(mn * PI / 30, R * 0.76f, 2.5f, ink);
    hand(sec * PI / 30, R * 0.84f, 1.1f, RGBAf(0xFF9500), 9);
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 3, 3), Brush(rt, ink));
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 1.6f, 1.6f), Brush(rt, RGBAf(0xFF9500)));
    Text(rt, ZoneCity(), RF(r.left + 10, r.bottom - 32, r.right - 10, r.bottom - 14), 11, T.text, W::Semibold, DWRITE_TEXT_ALIGNMENT_CENTER);
  }
  // Charge ring: a faint full track with the level arc from 12 o'clock, clockwise.
  static void LevelRing(D2DRT* rt, float cx, float cy, float R, float th, int pct, D2D1_COLOR_F c) {
    rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), R, R), Brush(rt, D2D1::ColorF(T.text.r, T.text.g, T.text.b, 0.12f)), th);
    float p = std::clamp(pct / 100.f, 0.f, 1.f);
    if (p >= 0.999f) rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), R, R), Brush(rt, c), th);
    else if (p > 0) {
      const float PI = 3.14159265f;
      float a = p * 2 * PI;
      Com<ID2D1PathGeometry> pg; Com<ID2D1GeometrySink> sk;
      if (SUCCEEDED(G.d2d->CreatePathGeometry(&pg)) && SUCCEEDED(pg->Open(&sk))) {
        sk->BeginFigure(D2D1::Point2F(cx, cy - R), D2D1_FIGURE_BEGIN_HOLLOW);
        sk->AddArc(D2D1::ArcSegment(D2D1::Point2F(cx + std::sin(a) * R, cy - std::cos(a) * R), D2D1::SizeF(R, R), 0,
                                    D2D1_SWEEP_DIRECTION_CLOCKWISE, a > PI ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL));
        sk->EndFigure(D2D1_FIGURE_END_OPEN);
        sk->Close();
        rt->DrawGeometry(pg, Brush(rt, c), th, RoundCaps());
      }
    }
  }
  static D2D1_COLOR_F LaptopRingColor(const BatteryState& b) {
    return b.pct <= 20 && !b.charging ? RGBAf(0xFF453A) : b.saver ? RGBAf(0xFFD60A) : RGBAf(0x30D158);
  }
  // Laptop: lid outline over a base slab; k scales it for the small rings.
  static void LaptopGlyph(D2DRT* rt, float cx, float cy, float k) {
    auto ink = Brush(rt, T.text);
    rt->DrawRoundedRectangle(D2D1::RoundedRect(RF(cx - 11 * k, cy - 9 * k, cx + 11 * k, cy + 5 * k), 2 * k, 2 * k), ink, 1.6f * std::max(k, 0.8f));
    rt->FillRoundedRectangle(D2D1::RoundedRect(RF(cx - 15 * k, cy + 6.5f * k, cx + 15 * k, cy + 9 * k), 1.2f * k, 1.2f * k), ink);
  }
  // macOS's small Batteries widget with accessories: a 2x2 grid of rings, this PC first, each with the device's glyph
  // inside. LarpOS adds the percentage under each ring, since there's no larger Batteries widget to read it from.
  void Batteries(D2DRT* rt, RectF r, const BatteryState& b, const std::vector<const BtDevice*>& devs) {
    float cw = (r.right - r.left - 20) / 2, ch = (r.bottom - r.top - 20) / 2;
    int slot = 0;
    auto cell = [&](int pct, D2D1_COLOR_F c, auto&& glyph, bool bolt) {
      float cx = r.left + 10 + cw * (slot % 2 + 0.5f), top = r.top + 10 + ch * float(slot / 2), cy = top + 27;
      slot++;
      LevelRing(rt, cx, cy, 21, 4.5f, pct, c);
      glyph(cx, cy);
      if (pct < 0) return;
      std::wstring t = std::to_wstring(pct) + L"%";
      float tw = TextWidth(t, 11, W::Semibold), bw = bolt ? 9.f : 0.f, x0 = cx - (tw + bw) / 2;
      if (bolt) Glyph(rt, 0xE945, RF(x0 - 2, top + 53, x0 + 9, top + 67), 9, T.text);
      Text(rt, t, RF(x0 + bw, top + 53, x0 + bw + tw + 2, top + 67), 11, T.text, W::Semibold);
    };
    if (b.present) cell(b.pct, LaptopRingColor(b), [&](float x, float y) { LaptopGlyph(rt, x, y, 0.62f); }, b.charging);
    for (auto* d : devs)
      cell(d->battery, d->battery <= 20 ? RGBAf(0xFF453A) : RGBAf(0x30D158),
           [&](float x, float y) { DrawDeviceIcon(rt, d->kind, x, y, 21, T.text); }, false);
    while (slot < 4) cell(-1, T.text, [](float, float) {}, false);  // empty slots keep the track, as macOS does
  }
  void Battery(D2DRT* rt, RectF r, const BatteryState& b) {
    float cx = (r.left + r.right) / 2, cy = r.top + 66;
    LevelRing(rt, cx, cy, 38, 5, b.pct, LaptopRingColor(b));
    LaptopGlyph(rt, cx, cy, 1);
    auto ink = Brush(rt, T.text);
    std::wstring pct = std::to_wstring(b.pct) + L"%";
    float pw = TextWidth(pct, 13, W::Semibold), bx = cx - pw / 2;
    if (b.charging) {  // bolt before the number
      bx += 6;
      float x0 = bx - 13, y0 = r.bottom - 38;
      Com<ID2D1PathGeometry> pg; Com<ID2D1GeometrySink> sk;
      if (SUCCEEDED(G.d2d->CreatePathGeometry(&pg)) && SUCCEEDED(pg->Open(&sk))) {
        D2D1_POINT_2F pts[] = {{x0 + 6.5f, y0 + 2}, {x0 + 1.5f, y0 + 10}, {x0 + 5, y0 + 10}, {x0 + 4, y0 + 16}, {x0 + 9.5f, y0 + 7.5f}, {x0 + 6, y0 + 7.5f}};
        sk->BeginFigure(pts[0], D2D1_FIGURE_BEGIN_FILLED);
        sk->AddLines(pts + 1, 5);
        sk->EndFigure(D2D1_FIGURE_END_CLOSED);
        sk->Close();
        rt->FillGeometry(pg, ink);
      }
    }
    Text(rt, pct, RF(bx, r.bottom - 38, bx + pw + 2, r.bottom - 20), 13, T.text, W::Semibold);
  }
  void UpNext(D2DRT* rt, RectF r) {
    SYSTEMTIME t; GetLocalTime(&t);
    Text(rt, L"UP NEXT", RF(r.left + 16, r.top + 14, r.right - 14, r.top + 30), 11, CalRed(), W::Semibold);
    Text(rt, L"No more events", RF(r.left + 16, r.top + 34, r.right - 14, r.top + 52), 13, T.text, W::Semibold);
    Text(rt, L"today", RF(r.left + 16, r.top + 51, r.right - 14, r.top + 69), 13, T.text, W::Semibold);
    DrawIcon(rt, Icon::Calendar, RXYWH(r.left + 16, r.bottom - 52, 36, 36));
  }
  // ---- Now Playing widget (macOS's medium music widget): artwork left, track, timeline and controls right ----
  MediaInfo media;
  unsigned mediaGen = ~0u;
  Com<ID2D1Bitmap> artBmp;
  std::vector<unsigned char> artSrc;  // the bytes artBmp was decoded from
  RectF seekR{};
  int ticks = 0;
  static D2D1_COLOR_F MusicPink() { return T.dark ? RGBAf(0xFF375F) : RGBAf(0xFF2D55); }
  static std::wstring TimeText(double t) {
    int s = int(t + 0.5), h = s / 3600, m = s / 60 % 60;
    wchar_t b[24];
    if (h) swprintf_s(b, L"%d:%02d:%02d", h, m, s % 60); else swprintf_s(b, L"%d:%02d", m, s % 60);
    return b;
  }
  void PollMedia() {
    if (MediaGeneration() == mediaGen) return;
    mediaGen = MediaGeneration(); media = MediaState();
    if (media.art != artSrc) { artBmp.reset(); artSrc = media.art; }
  }
  void NowPlaying(D2DRT* rt, RectF r) {
    RectF art = RXYWH(r.left + 16, r.top + 16, r.bottom - r.top - 32, r.bottom - r.top - 32);
    if (!artBmp && !artSrc.empty()) DecodeArtwork(rt, artSrc, UINT(std::ceil((art.right - art.left) * std::max(2.f, G.scale))), artBmp);
    if (artBmp) {
      Shadow(rt, art, 10, 10, T.dark ? 0.45f : 0.22f, 3);
      PushClipRound(rt, art, 10);
      rt->DrawBitmap(artBmp, art, 1, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
      PopClipRound(rt);
      StrokeRound(rt, art, 10, D2D1::ColorF(T.dark ? 1.f : 0.f, T.dark ? 1.f : 0.f, T.dark ? 1.f : 0.f, 0.10f), 0.75f);
    } else {  // no artwork: the music note on a soft tile, as macOS shows for untagged tracks
      FillRound(rt, art, 10, T.dark ? D2D1::ColorF(1, 1, 1, 0.10f) : D2D1::ColorF(0, 0, 0, 0.06f));
      float c = (art.left + art.right) / 2, m = (art.top + art.bottom) / 2, k = (art.right - art.left) * 0.2f;
      DrawIcon(rt, Icon::Music, RF(c - k, m - k, c + k, m + k));
    }
    if (media.has) btns.push_back({art, 10, 0, L""});
    float cl = art.right + 16, cr = r.right - 16, top = r.top + 16;
    bool has = media.has && !media.title.empty();
    std::wstring app = media.has && !media.app.empty() ? media.app : L"Music";
    for (auto& ch : app) ch = towupper(ch);
    Text(rt, app, RF(cl, top, cr, top + 16), 11, MusicPink(), W::Semibold);
    Text(rt, has ? media.title : L"Not Playing", RF(cl, top + 18, cr, top + 38), 15, T.text, W::Semibold);
    if (has) Text(rt, media.artist, RF(cl, top + 38, cr, top + 56), 13, T.text2);
    // Timeline: a thin capsule with elapsed and remaining time under it.
    seekR = {};
    if (has && media.dur > 0) {
      double p = MediaPosition(media);
      RectF bar = RF(cl, top + 72, cr, top + 77);
      FillRound(rt, bar, 2.5f, T.dark ? D2D1::ColorF(1, 1, 1, 0.18f) : D2D1::ColorF(0, 0, 0, 0.10f));
      float k = bar.left + (bar.right - bar.left) * float(p / media.dur);
      if (k > bar.left + 1) FillRound(rt, RF(bar.left, bar.top, k, bar.bottom), 2.5f, T.dark ? D2D1::ColorF(1, 1, 1, 0.85f) : D2D1::ColorF(0, 0, 0, 0.55f));
      Text(rt, TimeText(p), RF(cl, bar.bottom + 3, cr, bar.bottom + 17), 10, T.text2, W::Medium);
      Text(rt, L"-" + TimeText(media.dur - p), RF(cl, bar.bottom + 3, cr, bar.bottom + 17), 10, T.text2, W::Medium, DWRITE_TEXT_ALIGNMENT_TRAILING);
      if (media.canSeek) seekR = RF(bar.left, bar.top - 8, bar.right, bar.bottom + 8);
    }
    // Back / play-pause / forward, centred under the text; greyed when the player doesn't offer them.
    float cy = r.bottom - 32, cx = (cl + cr) / 2, step = 46;
    D2D1_COLOR_F on = T.text, off = T.text3;
    // Same glyphs as Control Center's Now Playing module, a little larger for the bigger card.
    Glyph(rt, 0xE892, RF(cx - step - 20, cy - 18, cx - step + 20, cy + 18), 17, has && media.canPrev ? on : off);
    Glyph(rt, media.playing ? 0xE769 : 0xE768, RF(cx - 22, cy - 20, cx + 22, cy + 20), 22, on);
    Glyph(rt, 0xE893, RF(cx + step - 20, cy - 18, cx + step + 20, cy + 18), 17, has && media.canNext ? on : off);
    if (has && media.canPrev) btns.push_back({RF(cx - step - 20, cy - 18, cx - step + 20, cy + 18), 11, 0, L""});
    btns.push_back({RF(cx - 22, cy - 20, cx + 22, cy + 20), 12, 0, L""});
    if (has && media.canNext) btns.push_back({RF(cx + step - 20, cy - 18, cx + step + 20, cy + 18), 13, 0, L""});
  }
  // Cards, widgets and the gaps between, plus the close dots over the cards' top-left corners. The window runs to
  // the bottom of the screen, so everything below the last widget passes clicks through.
  LRESULT OnNcHit(float mx, float my) override {
    if (contentBottom <= 0) return HTCLIENT;
    return InRect(RF(M - 12, M - 12, M + CW + 6, contentBottom + 6), mx, my) ? HTCLIENT : HTTRANSPARENT;
  }
  void Paint(D2DRT* rt) override {
    cards.clear(); btns.clear();
    D2D1_POINT_2F o = D2D1::Point2F(x, y);
    float L = M, R = M + CW, yy = M;
    float tint = CardTint();
    for (auto& g : Groups()) {
      bool stack = g.items.size() > 1;
      if (stack && g.aumid == expanded) {
        Text(rt, g.app, RF(L + 6, yy, R - 150, yy + 28), 15, T.text, W::Semibold);
        RectF xb = RF(R - 28, yy + 2, R - 4, yy + 26);
        float tw = TextWidth(L"Show Less", 12, W::Semibold) + 24;
        RectF sb = RF(xb.left - 8 - tw, yy + 2, xb.left - 8, yy + 26);
        for (RectF b : {sb, xb}) { Shadow(rt, b, 12, 8, 0.12f, 2); Glass(rt, b, 12, o, {.tint = tint, .sheen = 0.6f}); }
        Text(rt, L"Show Less", sb, 12, T.text, W::Semibold, DWRITE_TEXT_ALIGNMENT_CENTER);
        float cx = (xb.left + xb.right) / 2, cy = (xb.top + xb.bottom) / 2, k = 3.6f;
        rt->DrawLine(D2D1::Point2F(cx - k, cy - k), D2D1::Point2F(cx + k, cy + k), Brush(rt, T.text), 1.5f);
        rt->DrawLine(D2D1::Point2F(cx + k, cy - k), D2D1::Point2F(cx - k, cy + k), Brush(rt, T.text), 1.5f);
        btns.push_back({sb, 3, 0, g.aumid});
        btns.push_back({xb, 2, 0, g.aumid});
        yy += 36;
        for (auto* n : g.items) {
          RectF r = RF(L, yy, R, yy + NotifCardH(*n));
          CardGlass(rt, r, o);
          NotifContent(rt, r, *n);
          cards.push_back({r, n->id, g.aumid, false});
          yy = r.bottom + 8;
        }
        continue;
      }
      const Notif& n = *g.items[0];
      float ch = NotifCardH(n);
      RectF r = RF(L, yy, R, yy + ch);
      int peeks = std::min<int>((int)g.items.size() - 1, 2);
      for (int k = peeks; k >= 1; k--) {  // deeper cards: narrower, fainter edges under the top one
        RectF pr = RF(L + 10.f * k, r.bottom - 40 + 8.f * k, R - 10.f * k, r.bottom + 8.f * k);
        Shadow(rt, pr, kCardRad, 10, 0.14f, 3);
        Glass(rt, pr, kCardRad, o, {.tint = tint, .sheen = 0.4f});
        FillRound(rt, pr, kCardRad, T.dark ? D2D1::ColorF(0.24f, 0.24f, 0.26f, 0.78f - 0.18f * k) : D2D1::ColorF(0.86f, 0.86f, 0.89f, 0.80f - 0.2f * k));
        StrokeRound(rt, pr, kCardRad, T.dark ? D2D1::ColorF(1, 1, 1, 0.16f) : D2D1::ColorF(0, 0, 0, 0.14f), 0.75f);
      }
      if (peeks) Shadow(rt, r, kCardRad, 5, T.dark ? 0.35f : 0.22f, 2);  // tight contact shadow separates it from the cards below
      CardGlass(rt, r, o);
      NotifContent(rt, r, n);
      cards.push_back({RF(r.left, r.top, r.right, r.bottom + 8.f * peeks), n.id, g.aumid, stack});
      yy = r.bottom + 8.f * peeks + 8;
    }
    // macOS shows nothing when empty; here say why the list can never fill (Windows access off, or a policy).
    int why = list.empty() && !g_snapshot ? NotificationsBlockedReason() : 0;
    if (why == 1 || why == 2) {
      RectF r = RF(L, yy, R, yy + 44);
      CardGlass(rt, r, o);
      Text(rt, L"No Notifications", RF(r.left + 16, r.top, r.right - 16, r.bottom), 13, T.text, W::Semibold);
      Text(rt, why == 2 ? L"Managed by your organization" : L"Turn on in Settings", RF(r.left + 16, r.top, r.right - 16, r.bottom),
           11, T.text2, W::Regular, DWRITE_TEXT_ALIGNMENT_TRAILING);
      if (why == 1) btns.push_back({r, 4, 0, L""});
      yy = r.bottom + 8;
    }
    if (!list.empty()) yy += 8;
    LoadWidgets();
    wrects.clear();
    if (!hiddenW[0]) {
      RectF np = RF(L, yy, R, yy + 164);
      CardGlass(rt, np, o);
      NowPlaying(rt, np);
      wrects.push_back({np, 0});
      yy = np.bottom + 12;
    }
    if (!hiddenW[1]) {
      RectF cal = RF(L, yy, R, yy + 164);
      CardGlass(rt, cal, o);
      Calendar(rt, cal);
      wrects.push_back({cal, 1});
      yy = cal.bottom + 12;
    }
    int col = 0;  // small widgets fill a row left to right
    for (int k : {2, 3}) {
      if (hiddenW[k]) continue;
      RectF r = col == 0 ? RF(L, yy, L + 164, yy + 164) : RF(R - 164, yy, R, yy + 164);
      CardGlass(rt, r, o);
      if (k == 2) Clock(rt, r);
      else {
        BatteryState b = ReadBattery();
        std::vector<const BtDevice*> devs;
        for (auto& d : btSt.devices)
          if (d.connected && d.battery >= 0 && devs.size() < (b.present ? 3u : 4u)) devs.push_back(&d);
        if (!devs.empty()) Batteries(rt, r, b, devs);
        else if (b.present) Battery(rt, r, b);
        else UpNext(rt, r);
      }
      wrects.push_back({r, k});
      col++;
    }
    if (col) yy += 164 + 12;
    // macOS's Edit Widgets button under the last widget.
    float ew = TextWidth(L"Edit Widgets", 12, W::Semibold) + 30;
    editBtn = RF((L + R) / 2 - ew / 2, yy, (L + R) / 2 + ew / 2, yy + 28);
    Shadow(rt, editBtn, 14, 8, 0.12f, 2);
    Glass(rt, editBtn, 14, o, {.tint = tint, .sheen = 0.6f});
    Text(rt, L"Edit Widgets", editBtn, 12, T.text, W::Semibold, DWRITE_TEXT_ALIGNMENT_CENTER);
    contentBottom = editBtn.bottom;
    if (hover >= 0 && hover < (int)cards.size()) {
      RectF d = CloseDotRect(cards[hover].r);
      CloseDot(rt, d, o);
      btns.insert(btns.begin(), Btn{RF(d.left - 2, d.top - 2, d.right + 2, d.bottom + 2), cards[hover].stack ? 2 : 1, cards[hover].id, cards[hover].aumid});
    }
  }
  int CardAt(float mx, float my) {
    for (size_t i = 0; i < cards.size(); i++) {
      RectF d = CloseDotRect(cards[i].r);
      if (InRect(cards[i].r, mx, my) || ((int)i == hover && InRect(d, mx, my))) return (int)i;
    }
    return -1;
  }
  void OnMouse(UINT m, float mx, float my, WPARAM) override {
    if (closing) return;
    if (m == WM_MOUSEMOVE || m == WM_MOUSELEAVE) {
      int hh = m == WM_MOUSELEAVE ? -1 : CardAt(mx, my);
      if (hh != hover) { hover = hh; Render(); }
      return;
    }
    if (m == WM_RBUTTONUP) {
      for (auto& [r, k] : wrects)
        if (InRect(r, mx, my)) {
          ShowMenu(x + mx, y + my, {{L"Remove Widget", L"", [this, k = k] { SetWidget(k, false); }},
                                    {L"", L"", nullptr, true},
                                    {L"Edit Widgets\u2026", L"", [this] { EditWidgetsMenu(); }}}, 170);
          return;
        }
      return;
    }
    if (m != WM_LBUTTONUP) return;
    if (InRect(editBtn, mx, my)) { EditWidgetsMenu(); return; }
    if (seekR.right > seekR.left && InRect(seekR, mx, my)) {  // click on the timeline jumps there
      double t = std::clamp((mx - seekR.left) / (seekR.right - seekR.left), 0.f, 1.f) * media.dur;
      media.pos = t; media.posAt = GetTickCount64();
      MediaSeek(t); Render();
      return;
    }
    for (auto& b : btns) if (InRect(b.r, mx, my)) {
      if (b.kind == 1) { NotificationDismiss(b.id); std::erase_if(list, [&](const Notif& n) { return n.id == b.id; }); }
      else if (b.kind == 2) { NotificationsClear(b.aumid); std::erase_if(list, [&](const Notif& n) { return n.aumid == b.aumid; }); expanded.clear(); }
      else if (b.kind == 3) expanded.clear();
      else if (b.kind == 4) { Close(); Launch(L"ms-settings:privacy-notifications"); return; }
      else if (b.kind == 10) { Close(); OpenMediaSource(media); return; }
      else if (b.kind >= 11 && b.kind <= 13) {
        if (b.kind == 12) {  // flip now, freezing or restarting the timeline where it is; the real state follows
          media.pos = MediaPosition(media); media.posAt = GetTickCount64(); media.playing = !media.playing;
        }
        MediaCommand(b.kind - 11);
      }
      hover = -1; Render();
      return;
    }
    int c = CardAt(mx, my);
    if (c < 0) return;
    if (cards[c].stack) { expanded = cards[c].aumid; hover = -1; Render(); return; }
    unsigned id = cards[c].id;
    Close();
    NotificationActivate(id);
  }
  void Open() {
    RectF b = PopBar();
    dpiScale = PopScale();
    RectF mon = MonitorDipsAt(b.left + 1, b.top + 1, Sc());
    float W2 = CW + M * 2, top = b.top + MBH + 8 - M;
    baseX = b.right - 10 - CW - M;
    float off = CW + M + 10;
    Refresh();
    MediaRefresh();
    PollMedia();
    BluetoothRefresh();  // accessory charges for the Batteries widget; the result arrives through PollBluetooth
    PollBluetooth();
    expanded.clear(); hover = -1; closing = false;
    Move(baseX + off, top, W2, std::max(200.f, mon.bottom - top));
    Show(true);
    if (!hwnd) return;
    SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetTimer(hwnd, 1, 30, nullptr);
    slide.Start(hwnd, off, 0, 0.28f, false);
  }
  void Close() {
    if (!visible || closing) return;
    closing = true; hover = -1;
    if (!hwnd) { Show(false); return; }
    KillTimer(hwnd, 1);
    slide.Stop(hwnd);
    slide.Start(hwnd, x - baseX, CW + M + 10, 0.2f, true);
  }
  void OnTimer(UINT_PTR id) override {
    if (id == 7) {
      bool done = false;
      float v = slide.Value(&done);
      MoveSurfaceX(*this, baseX + v);
      if (!done) return;
      slide.Stop(hwnd);
      if (closing) { closing = false; Show(false); }
      else Render();  // wallpaper-sampled glass (no DWM backdrop) depends on the final position
      return;
    }
    if (++ticks % 33 == 0) MediaRefresh();  // ~1 s: track changes and play/pause from the player
    if (ticks % 2000 == 0) BluetoothRefresh();  // ~1 min: accessory charges while it stays open
    unsigned g = mediaGen, bg = btStGen;
    PollMedia();
    PollBluetooth();
    SYSTEMTIME t; GetLocalTime(&t);
    // Once a second for the clock's second hand and the music timeline; at once when the track or a charge changes.
    if (t.wSecond != lastSec || g != mediaGen || bg != btStGen) { lastSec = t.wSecond; Render(); }
    if (GetAsyncKeyState(VK_LBUTTON) & 0x8000 || GetAsyncKeyState(VK_ESCAPE) & 0x8000) {
      POINT p; GetCursorPos(&p);
      float px = p.x / Sc(), py = p.y / Sc();
      RectF b = PopBar();
      bool onBarIcon = InRect(RF(b.right - 260, b.top, b.right, b.top + MBH), px, py);
      bool esc = GetAsyncKeyState(VK_ESCAPE) & 0x8000;
      bool inside = InRect(RF(x + M - 6, y + M - 6, x + M + CW, y + contentBottom), px, py);  // cards, widgets and the gaps between
      if (!MenuOpen() && (esc || (!onBarIcon && !inside))) Close();  // its widget menus handle their own outside clicks
    }
  }
};
static NotificationCenter s_nc;
static void CloseNotificationCenter() { s_nc.Close(); }

struct Banner : Surface {
  const float M = 24;
  Notif n;
  float baseX = 0, left = 0;  // left: ms until it slides away, counted only while not hovered
  Slide slide;
  bool closing = false, drawnHover = false;
  void Paint(D2DRT* rt) override {
    RectF r = RF(M, M, w - M, h - M);
    CardGlass(rt, r, D2D1::Point2F(x, y));
    NotifContent(rt, r, n);
    if (hovering && !closing) CloseDot(rt, CloseDotRect(r), D2D1::Point2F(x, y));
  }
  void OnMouse(UINT m, float mx, float my, WPARAM) override {
    if (closing) return;
    if (m == WM_MOUSEMOVE || m == WM_MOUSELEAVE) { if (drawnHover != hovering) { drawnHover = hovering; Render(); } return; }
    if (m != WM_LBUTTONUP) return;
    RectF r = RF(M, M, w - M, h - M), d = CloseDotRect(r);
    if (InRect(RF(d.left - 2, d.top - 2, d.right + 2, d.bottom + 2), mx, my)) { NotificationDismiss(n.id); Hide(); }
    else if (InRect(r, mx, my)) { unsigned id = n.id; Hide(); NotificationActivate(id); }
  }
  // The card plus its close dot, which sits over the top-left corner.
  LRESULT OnNcHit(float mx, float my) override { return InRect(RF(M - 12, M - 12, w - M, h - M), mx, my) ? HTCLIENT : HTTRANSPARENT; }
  void Present(const Notif& nn) {
    bool again = visible && !closing;
    n = nn;
    float ch = NotifCardH(n);
    baseX = G.sw() - 10 - kCardW - M;
    float off = kCardW + M + 10;
    left = 5000;
    if (again) { Move(x, MBH + 8 - M, kCardW + M * 2, ch + M * 2); return; }  // replaces the shown one in place
    closing = false;
    slide.Stop(hwnd);
    Move(baseX + (hwnd ? off : 0), MBH + 8 - M, kCardW + M * 2, ch + M * 2);
    Show(true);
    if (!hwnd) return;
    SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetTimer(hwnd, 8, 100, nullptr);
    slide.Start(hwnd, off, 0, 0.3f, false);
  }
  void Hide() {
    if (!visible || closing) return;
    closing = true;
    if (!hwnd) { Show(false); return; }
    KillTimer(hwnd, 8);
    slide.Stop(hwnd);
    slide.Start(hwnd, x - baseX, kCardW + M + 10, 0.22f, true);
    Render();
  }
  void OnTimer(UINT_PTR id) override {
    if (id == 7) {
      bool done = false;
      float v = slide.Value(&done);
      MoveSurfaceX(*this, baseX + v);
      if (!done) return;
      slide.Stop(hwnd);
      if (closing) { closing = false; Show(false); } else Render();
      return;
    }
    if (id == 8 && !hovering && (left -= 100) <= 0) Hide();
  }
};
static Banner s_banner;
void ToggleNotificationCenter() {
  if (s_nc.visible && !s_nc.closing) { s_nc.Close(); return; }
  CloseMenu();
  if (s_cc.visible) ToggleControlCenter();
  CloseStatusMenu();
  s_banner.Hide();  // its notification is in the list now
  s_nc.Open();
}

void ShellNotificationsChanged(unsigned arrived) {
  if (s_nc.visible && !s_nc.closing) { s_nc.Refresh(); s_nc.Render(); }
  if (!arrived || (s_nc.visible && !s_nc.closing) || FocusOn()) return;
  for (auto& n : Notifications()) if (n.id == arrived) { s_banner.Present(n); break; }
}

struct LevelHud : Surface {
  const float M = 24, HW = 300, HH = 68, RAD = 20;
  int kind = 0;
  float level = 0;
  bool muted = false, closing = false;
  std::wstring device;
  float baseX = 0;
  Slide slide;
  void Paint(D2DRT* rt) override {
    RectF r = RF(M, M, w - M, h - M);
    Shadow(rt, r, RAD, 14, 0.18f, 4);
    Glass(rt, r, RAD, D2D1::Point2F(x, y), {.tint = CardTint()});
    float L = r.left + 14, R = r.right - 14;
    const wchar_t* label = kind == 0 ? L"Sound" : L"Display";
    float lw = TextWidth(label, 13, W::Semibold);
    Text(rt, label, RF(L, r.top + 10, L + lw + 2, r.top + 30), 13, T.text, W::Semibold);
    if (kind == 0 && !device.empty())
      Text(rt, device, RF(L + lw + 12, r.top + 10, R, r.top + 30), 11, T.text2, W::Regular, DWRITE_TEXT_ALIGNMENT_TRAILING);
    RectF s = RF(L, r.top + 34, R, r.top + 56);
    float v = kind == 0 && muted ? 0.f : std::clamp(level, 0.f, 1.f);
    FillRound(rt, s, (s.bottom - s.top) / 2, T.dark ? D2D1::ColorF(1, 1, 1, 0.14f) : D2D1::ColorF(0, 0, 0, 0.08f));
    float k = s.left + (s.right - s.left) * v;
    FillRound(rt, RF(s.left, s.top, std::max(k, s.left + (s.bottom - s.top)), s.bottom), (s.bottom - s.top) / 2, D2D1::ColorF(1, 1, 1, 0.95f));
    wchar_t gl = kind == 1 ? 0xE706 : muted || v <= 0 ? 0xE74F : 0xE767;
    Glyph(rt, gl, RF(s.left + 4, s.top, s.left + 28, s.bottom), 12, RGBAf(0x3A3A3C));
  }
  LRESULT OnNcHit(float, float) override { return HTTRANSPARENT; }
  void Present(int k, float lv, bool mu) {
    bool shown = visible && !closing;
    kind = k; level = lv; muted = mu;
    if (!shown && kind == 0) {  // the output name is read once per appearance
      device.clear();
      if (!g_snapshot) for (auto& a : AudioOutputs()) if (a.isDefault) device = a.name;
    }
    if (hwnd) SetTimer(hwnd, 8, 1500, nullptr);
    if (shown) { Render(); return; }
    baseX = G.sw() - 10 - HW - M;
    float off = HW + M + 10;
    closing = false;
    slide.Stop(hwnd);
    Move(baseX + (hwnd ? off : 0), MBH + 8 - M, HW + M * 2, HH + M * 2);
    Show(true);
    if (!hwnd) return;
    SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    slide.Start(hwnd, off, 0, 0.24f, false);
  }
  void OnTimer(UINT_PTR id) override {
    if (id == 7) {
      bool done = false;
      float v = slide.Value(&done);
      MoveSurfaceX(*this, baseX + v);
      if (!done) return;
      slide.Stop(hwnd);
      if (closing) { closing = false; Show(false); } else Render();
      return;
    }
    if (id == 8) {
      KillTimer(hwnd, 8);
      if (!visible || closing) return;
      closing = true;
      slide.Stop(hwnd);
      slide.Start(hwnd, x - baseX, HW + M + 10, 0.2f, true);
    }
  }
};
static LevelHud s_hud;
void ShowLevelHud(int kind, float level, bool muted) {
  if (s_cc.visible) return;
  s_hud.Present(kind, level, muted);
}

// ---------- Shell lifecycle ----------
// The menu bar reserves the top edge and the Dock reserves its glass (not its magnification headroom) at the bottom,
// so maximized windows fit between them. The hidden taskbar is set to auto-hide (main.cpp) so it reserves nothing.
// Other displays' menu bars reserve the top of their own monitor (mon); an empty mon is the main display.
// retry: ABM_NEW failed because Explorer's taskbar didn't exist yet (a Run on Startup launch at sign-in).
struct AppBar { HWND h; UINT edge; float thick; bool on; RECT mon; bool retry; };
static const int kExtraDisplays = 4;
static AppBar s_appbars[2 + kExtraDisplays]{};  // [0] menu bar, [1] Dock, [2..] other displays' menu bars
// Other displays (see SyncSecondaryDisplays). peekDock: the full-screen window there is LarpOS's, so the Dock peeks.
struct ExtraDisplay { MenuBar bar; Desktop desk; RECT mon{}; float scale = 0; bool used = false, full = false, peekDock = false; };
static ExtraDisplay s_extra[kExtraDisplays];
static bool IsExtraDesktop(HWND h) { for (auto& e : s_extra) if (e.used && e.desk.hwnd == h) return true; return false; }
static bool s_fullscreenApp = false;              // a full-screen window covers the main display
static bool s_mainPeekDock = false, s_mainPeekBar = false;
// The Dock follows the pointer to another display, as on macOS (main.cpp's DockFollow decides when).
static RECT s_dockMon{};        // monitor the Dock is on, physical pixels; empty = the main display
static bool s_dockFull = false;  // a full-screen window covers the Dock's monitor, so the Dock is hidden
static RECT DockMonRect() { return IsRectEmpty(&s_dockMon) ? RECT{0, 0, G.screenW, G.screenH} : s_dockMon; }
static void AppBarSetPos(AppBar& a) {
  APPBARDATA ab{sizeof(ab)}; ab.hWnd = a.h; ab.uEdge = a.edge;
  LONG t = (LONG)std::lround(a.thick * RectScale(a.mon));  // thick is DIPs of the appbar's own display
  RECT m = IsRectEmpty(&a.mon) ? RECT{0, 0, G.screenW, G.screenH} : a.mon;
  ab.rc = m;
  if (a.edge == ABE_TOP) ab.rc.bottom = m.top + t; else ab.rc.top = m.bottom - t;
  SHAppBarMessage(ABM_QUERYPOS, &ab);
  if (a.edge == ABE_TOP) ab.rc.bottom = ab.rc.top + t; else ab.rc.top = ab.rc.bottom - t;
  SHAppBarMessage(ABM_SETPOS, &ab);
}
static void RegisterAppBar(AppBar& a, HWND h, UINT edge, float thick, const RECT* mon = nullptr) {
  if (!h) return;
  a = {h, edge, thick, false, mon ? *mon : RECT{}};
  APPBARDATA ab{sizeof(ab)}; ab.hWnd = h; ab.uCallbackMessage = WM_APP + 1;
  if (!SHAppBarMessage(ABM_NEW, &ab)) { a.retry = true; return; }
  a.on = true;
  AppBarSetPos(a);
}
void AppBarCallback(HWND h, WPARAM wp, LPARAM lp) {
  if (wp == ABN_POSCHANGED) { for (auto& a : s_appbars) if (a.on && a.h == h) AppBarSetPos(a); return; }
  // Explorer's notice comes late or not at all (F11 in a browser, a window resized to cover the screen), so it only
  // triggers main.cpp's own check of the foreground window, which decides.
  if (wp == ABN_FULLSCREENAPP && h == s_appbars[0].h) FullscreenCheck();
}
// Full-screen video, games, slideshows and F11 windows get the whole main display, as on macOS. The appbars stay
// registered while hidden, so maximized windows don't jump when the bars come back.
// Over LarpOS full screen the bars slide back while the pointer rests on the edge, as in macOS full screen: the Dock
// after 0.2 s at the bottom, and the menu bar after 0.4 s at the top, but only for a window without its own title bar,
// so the caption buttons of a maximize-button full screen stay clickable. Video, games and F11 windows get no peek.
// Polled only while a peek is allowed.
static bool s_peekDockOk = false, s_peekBarOk = false, s_barPeek = false, s_dockPeek = false;
static UINT_PTR s_peekTimer = 0;
static int s_atTop = 0, s_atBottom = 0, s_barAway = 0, s_dockAway = 0;
static void PeekSurface(Surface& s, bool show) {
  s.Show(show);
  if (show) SetWindowPos(s.hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}
static void CALLBACK EdgePeekTick(HWND, UINT, UINT_PTR, DWORD) {
  POINT p{};
  if (!GetCursorPos(&p)) return;
  bool onMain = p.x >= 0 && p.x < G.screenW && p.y >= 0 && p.y < G.screenH;  // the main display starts at 0,0
  RECT dm = DockMonRect();
  bool onDock = PtInRect(&dm, p) != 0;
  bool popup = MenuOpen() || s_status.visible || s_cc.visible;
  s_atTop = onMain && p.y <= 1 ? s_atTop + 1 : 0;
  // On the HP the bottom edge leads into the laptop; main.cpp's DockFollow holds the pointer there for a moment.
  s_atBottom = onDock && p.y >= dm.bottom - 2 ? s_atBottom + 1 : 0;
  if (!s_barPeek && s_peekBarOk && s_atTop >= 4) { s_barPeek = true; s_barAway = 0; PeekSurface(s_bar, true); }
  if (!s_dockPeek && s_peekDockOk && s_atBottom >= 2) { s_dockPeek = true; s_dockAway = 0; PeekSurface(s_dock, true); }
  if (s_barPeek) {
    s_barAway = !popup && p.y > (LONG)std::lround((MBH + 6) * G.scale) ? s_barAway + 1 : 0;
    if (s_barAway >= 4) { s_barPeek = false; s_bar.Show(false); }
  }
  if (s_dockPeek) {
    bool away = !popup && !s_preview.visible && (!onDock || p.y < dm.bottom - (LONG)std::lround(s_dock.H() * s_dock.Sc()));
    s_dockAway = away ? s_dockAway + 1 : 0;
    if (s_dockAway >= 4) { s_dockPeek = false; s_dock.Show(false); }
  }
}
static void SetEdgePeek(bool dock, bool bar) {
  if (dock == s_peekDockOk && bar == s_peekBarOk) return;
  s_peekDockOk = dock; s_peekBarOk = bar;
  if (s_fullscreenApp && s_barPeek && !bar) { s_barPeek = false; s_bar.Show(false); }
  if (s_dockFull && s_dockPeek && !dock) { s_dockPeek = false; s_dock.Show(false); }
  if ((dock || bar) && !s_peekTimer) s_peekTimer = SetTimer(nullptr, 0, 100, EdgePeekTick);
  if (!dock && !bar && s_peekTimer) { KillTimer(nullptr, s_peekTimer); s_peekTimer = 0; }
  s_atTop = s_atBottom = 0;
}
static void PublishDock() { DockFollowSetState(DockMonRect(), s_dockFull); }
// The Dock hides under a full-screen window on its own monitor, whichever monitor that is.
static void DockFullPeek(bool* full, bool* peek) {
  *full = s_fullscreenApp; *peek = s_mainPeekDock;
  if (IsRectEmpty(&s_dockMon)) return;
  *full = *peek = false;
  for (auto& e : s_extra)
    if (e.used && EqualRect(&e.mon, &s_dockMon)) { *full = e.full; *peek = e.peekDock; }
}
static void UpdateDockFull() {
  if (!s_dock.hwnd) return;
  bool full, peek;
  DockFullPeek(&full, &peek);
  if (full != s_dockFull) {
    s_dockFull = full; s_dockPeek = false;
    if (full) s_preview.Close();
    s_dock.Show(!full);
    if (!full) ShellKeepOnTop(true);
    PublishDock();
  }
  SetEdgePeek(full && peek, s_fullscreenApp && s_mainPeekBar);
}
void ShellFullscreen(bool full, bool peekDock, bool peekBar) {
  if (!s_bar.hwnd) return;
  s_mainPeekDock = peekDock; s_mainPeekBar = peekBar;
  if (full != s_fullscreenApp) {
    s_barPeek = false;  // the bar is shown or hidden below either way
    s_fullscreenApp = full;
    if (full) {
      CloseMenu(); CloseStatusMenu();
      if (s_cc.visible) { s_cc.Show(false); KillTimer(s_cc.hwnd, 1); }
    }
    s_bar.Show(!full);
    if (!full) ShellKeepOnTop(true);
  }
  UpdateDockFull();
}
// Windows sometimes leaves the menu bar and Dock below ordinary app windows although they keep WS_EX_TOPMOST
// (found 2026-12-17 on Theo's laptop: Edge, Teams and Nova above the Dock), so windows dragged down covered the Dock.
// A visible window without WS_EX_TOPMOST above a surface means it was dropped out of the topmost group. Start, Search
// and the notification flyouts (CoreWindow) live in a higher z-order band that no SetWindowPos reaches, so skip them.
static bool BelowAnApp(HWND h) {
  for (HWND w = GetTopWindow(nullptr); w && w != h; w = GetWindow(w, GW_HWNDNEXT)) {
    if (!IsWindowVisible(w) || (GetWindowLongW(w, GWL_EXSTYLE) & WS_EX_TOPMOST)) continue;
    BOOL cloaked = FALSE;
    DwmGetWindowAttribute(w, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
    wchar_t cls[40] = L"";
    GetClassNameW(w, cls, 40);
    if (!cloaked && wcscmp(cls, L"Windows.UI.Core.CoreWindow")) return true;
  }
  return false;
}
// ---------- Other displays ----------
// macOS (with "Displays have separate Spaces", its default) puts a menu bar and the wallpaper on every display, and
// the Dock only on a display whose bottom edge is free; Theo's HP sits above the laptop, so the Dock stays on the
// laptop. Each extra display gets a menu bar (an appbar on that monitor's top edge) and a desktop. main.cpp hides that
// display's Windows taskbar (unless --keep-secondary-taskbar) and reports full-screen windows there.
static bool InAnyBar(POINT p) {  // each bar in its own DIPs, since the displays may differ in scale
  auto in = [&p](const MenuBar& b) {
    float s = b.Sc();
    return InRect(RF(b.x, b.y, b.x + b.w, b.y + MBH), p.x / s, p.y / s);
  };
  if (in(s_bar)) return true;
  for (auto& e : s_extra)
    if (e.used && in(e.bar)) return true;
  return false;
}
static void SyncSecondaryDisplays() {
  if (g_snapshot || !s_bar.hwnd) return;
  std::vector<RECT> mons;
  EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR hm, HDC, LPRECT, LPARAM p) -> BOOL {
    MONITORINFO mi{sizeof(mi)};
    if (GetMonitorInfoW(hm, &mi) && !(mi.dwFlags & MONITORINFOF_PRIMARY)) ((std::vector<RECT>*)p)->push_back(mi.rcMonitor);
    return TRUE;
  }, (LPARAM)&mons);
  bool any = false;
  for (int i = 0; i < kExtraDisplays; i++) {
    ExtraDisplay& e = s_extra[i];
    AppBar& a = s_appbars[2 + i];
    bool want = i < (int)mons.size();
    float ms = want ? RectScale(mons[i]) : 0;
    if (want && e.used && EqualRect(&e.mon, &mons[i]) && e.scale == ms) { any = true; continue; }
    if (a.on) { APPBARDATA ab{sizeof(ab)}; ab.hWnd = a.h; SHAppBarMessage(ABM_REMOVE, &ab); a.on = false; }
    if (!want) {
      a.retry = false;
      if (e.used) { e.bar.Show(false); e.desk.Show(false); e.used = e.full = false; }
      continue;
    }
    any = true;
    e.mon = mons[i]; e.scale = ms; e.used = true; e.full = false;
    // This display's bar and desktop lay out in DIPs at its own scale, so the bar keeps macOS's size on each display.
    e.bar.dpiScale = e.desk.dpiScale = ms;
    float x = e.mon.left / ms, y = e.mon.top / ms, w = (e.mon.right - e.mon.left) / ms, h = (e.mon.bottom - e.mon.top) / ms;
    e.desk.secondary = e.bar.secondary = true;
    if (!e.desk.hwnd) { e.desk.x = x; e.desk.y = y; e.desk.w = w; e.desk.h = h; e.desk.Create(0, false); }
    else e.desk.Move(x, y, w, h);
    if (!e.bar.hwnd) {
      e.bar.x = x; e.bar.y = y; e.bar.w = w; e.bar.h = MBH;
      e.bar.Create(WS_EX_TOPMOST, false);
      if (e.bar.hwnd) SetTimer(e.bar.hwnd, 1, 1000, nullptr);
    } else e.bar.Move(x, y, w, MBH);
    e.desk.Show(true);
    if (e.desk.hwnd) SetWindowPos(e.desk.hwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    e.bar.Show(true);
    RegisterAppBar(a, e.bar.hwnd, ABE_TOP, MBH, &e.mon);
  }
  if (!any) s_activeMon = nullptr;
  s_popBar = {};
}
void ShellSecondaryFullscreen(const RECT& mon, bool full, bool peekDock) {
  for (auto& e : s_extra) {
    if (!e.used || !EqualRect(&e.mon, &mon)) continue;
    e.peekDock = full && peekDock;
    if (e.full == full) continue;
    e.full = full;
    if (full && e.bar.open >= 0) { CloseMenu(); CloseStatusMenu(); }
    e.bar.Show(!full);
    if (!full && e.bar.hwnd) SetWindowPos(e.bar.hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  }
  UpdateDockFull();
}
// Puts the Dock (and its reserved strip) at the bottom of s_dockMon. Windows re-fits maximized windows on both
// monitors when the strip moves.
static void PlaceDock() {
  if (!s_dock.hwnd) return;
  RECT m = DockMonRect();
  float dh = s_dock.H();
  s_preview.Close();
  s_dock.mouseX = -1; s_dock.hot = -1;
  s_dock.dpiScale = IsRectEmpty(&s_dockMon) ? 0 : RectScale(s_dockMon);  // the Dock's size follows its display's scale
  float sc = s_dock.Sc();
  s_dock.Move(m.left / sc, m.bottom / sc - dh, (m.right - m.left) / sc, dh);
  AppBar& a = s_appbars[1];
  if (a.on) { APPBARDATA ab{sizeof(ab)}; ab.hWnd = a.h; SHAppBarMessage(ABM_REMOVE, &ab); a.on = false; }
  RegisterAppBar(a, s_dock.hwnd, ABE_BOTTOM, s_dock.ReservedH(), IsRectEmpty(&s_dockMon) ? nullptr : &s_dockMon);
  s_dock.Render();
  s_dockFull = !s_dockFull;  // makes UpdateDockFull re-apply the new monitor's state
  UpdateDockFull();
  PublishDock();
}
// main.cpp: the pointer pushed against the bottom of hm. Only displays with LarpOS's menu bar take the Dock, and not
// one whose full-screen window would hide it with no way to peek.
void ShellDockToMonitor(HMONITOR hm) {
  MONITORINFO mi{sizeof(mi)};
  if (!s_dock.hwnd || !hm || !GetMonitorInfoW(hm, &mi)) return;
  RECT want = (mi.dwFlags & MONITORINFOF_PRIMARY) ? RECT{} : mi.rcMonitor;
  if (EqualRect(&want, &s_dockMon)) return;
  bool full = s_fullscreenApp, peek = s_mainPeekDock, known = IsRectEmpty(&want);
  for (auto& e : s_extra)
    if (e.used && EqualRect(&e.mon, &want)) { known = true; full = e.full; peek = e.peekDock; }
  if (!known || (full && !peek)) return;
  s_dockMon = want;
  PlaceDock();
  if (s_dockFull && s_peekDockOk) { s_dockPeek = true; s_dockAway = 0; PeekSurface(s_dock, true); }
}
RECT ShellDockMonitor() { return DockMonRect(); }
void ShellActiveDisplayCheck() {
  bool multi = false;
  for (auto& e : s_extra) multi |= e.used;
  HMONITOR m = nullptr;
  if (multi) {
    // LarpOS's popups, the desktop and the taskbar keep the current display; Finder windows count like any app.
    HWND fg = GetForegroundWindow();
    DWORD pid = 0; GetWindowThreadProcessId(fg, &pid);
    wchar_t cls[40] = L""; GetClassNameW(fg, cls, 40);
    bool keep = !fg || (pid == GetCurrentProcessId() && !IsFinderWindow(fg)) || !wcscmp(cls, L"Progman") ||
                !wcscmp(cls, L"WorkerW") || !wcscmp(cls, L"Shell_TrayWnd") || !wcscmp(cls, L"Shell_SecondaryTrayWnd");
    m = keep ? s_activeMon : MonitorFromWindow(fg, MONITOR_DEFAULTTOPRIMARY);
    if (!m) m = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
  }
  if (m == s_activeMon) return;
  s_activeMon = m;
  s_bar.Render();
  for (auto& e : s_extra) if (e.used) e.bar.Render();
}

void ShellKeepOnTop(bool force) {
  // A full-screen window hides only the bars on its own monitor; the Dock may be on another one.
  if (!s_dock.hwnd || (!s_dock.visible && !s_bar.visible)) return;
  bool below = force || (s_dock.visible && BelowAnApp(s_dock.hwnd)) || (s_bar.visible && BelowAnApp(s_bar.hwnd));
  for (auto& e : s_extra) if (!below && e.used && e.bar.visible && e.bar.hwnd) below = BelowAnApp(e.bar.hwnd);
  if (!below) return;
  // Bars first, then the popups that open over them. Each surface's WM_WINDOWPOSCHANGED re-stacks its glass backdrop.
  std::vector<Surface*> order = {&s_bar};
  for (auto& e : s_extra) if (e.used) order.push_back(&e.bar);
  for (Surface* s : {(Surface*)&s_dock, (Surface*)&s_menu, (Surface*)&s_status, (Surface*)&s_cc, (Surface*)&s_spot,
                     (Surface*)&s_ghost, (Surface*)&s_power}) order.push_back(s);
  for (Surface* s : order)
    if (s->hwnd && s->visible)
      SetWindowPos(s->hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}

// ---------- Full screen for any app ----------
// View > Enter Full Screen sends F11 (Win+Shift+Enter to Store app frames). Teams, Nova, Outlook and many other apps
// ignore both, and Windows' maximize stops at the menu bar and Dock, so when the window still doesn't cover its monitor
// LarpOS takes off its frame and stretches it over the monitor. The old style and placement live in window properties,
// so F11 (main.cpp's key hook), quitting, or the next LarpOS start after a crash can put the window back.
static const wchar_t kFsStyle[] = L"LarpOS.FullScreenStyle", kFsLT[] = L"LarpOS.FullScreenLT", kFsRB[] = L"LarpOS.FullScreenRB";
static HANDLE FsPack(LONG a, LONG b) { return (HANDLE)(((uintptr_t)(uint32_t)a << 32) | (uint32_t)b); }
static LONG FsHi(HANDLE v) { return (LONG)(uint32_t)((uintptr_t)v >> 32); }
static LONG FsLo(HANDLE v) { return (LONG)(uint32_t)(uintptr_t)v; }
bool AppFullScreen(HWND h) { return h && GetPropW(h, kFsStyle); }
static bool CoversMonitor(HWND h) {
  RECT r{}; MONITORINFO mi{sizeof(mi)};
  return GetWindowRect(h, &r) && GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi) &&
         r.left <= mi.rcMonitor.left && r.top <= mi.rcMonitor.top && r.right >= mi.rcMonitor.right && r.bottom >= mi.rcMonitor.bottom;
}
bool AppFullScreenFramed(HWND h) { return ((uintptr_t)GetPropW(h, kFsStyle) >> 34) & 1; }
bool SetAppFullScreen(HWND h, bool on, bool keepFrame) {
  if (!h || !IsWindow(h) || on == AppFullScreen(h) || IsHungAppWindow(h)) return false;
  WINDOWPLACEMENT wp{sizeof(wp)};
  if (!GetWindowPlacement(h, &wp)) return false;
  if (on) {
    bool zoomed = IsZoomed(h);
    MONITORINFO mi{sizeof(mi)};
    if (!GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi)) return false;
    const RECT& m = mi.rcMonitor;
    // Windows keeps a maximized window inside the work area (SetWindowPos on it is ignored), so restore it first.
    // With the frame kept, restore straight to the monitor's size so it doesn't flash back to its old size on the way.
    if (zoomed && keepFrame) {
      WINDOWPLACEMENT np = wp;  // rcNormalPosition is in work-area coordinates
      np.flags = 0; np.showCmd = SW_SHOWNOACTIVATE;
      np.rcNormalPosition = {m.left - mi.rcWork.left, m.top - mi.rcWork.top, m.right - mi.rcWork.left, m.bottom - mi.rcWork.top};
      if (!SetWindowPlacement(h, &np)) return false;  // elevated app (UIPI)
    } else if (zoomed) {
      ShowWindow(h, SW_SHOWNOACTIVATE);
    }
    LONG_PTR st = GetWindowLongPtrW(h, GWL_STYLE);
    SetLastError(0);
    if (!keepFrame && !SetWindowLongPtrW(h, GWL_STYLE, st & ~(WS_CAPTION | WS_THICKFRAME)) && GetLastError()) {  // elevated app (UIPI)
      if (zoomed) ShowWindow(h, SW_MAXIMIZE);
      return false;
    }
    // Bit 32 keeps the property non-zero; bit 33 remembers that the window was maximized; bit 34 that the frame stayed.
    // A window that came in through its maximize button leaves to its old normal size (bit 33 off), as on macOS.
    SetPropW(h, kFsStyle, (HANDLE)((uintptr_t)(uint32_t)st | (1ull << 32) | (zoomed && !keepFrame ? 1ull << 33 : 0) |
                                   (keepFrame ? 1ull << 34 : 0)));
    SetPropW(h, kFsLT, FsPack(wp.rcNormalPosition.left, wp.rcNormalPosition.top));
    SetPropW(h, kFsRB, FsPack(wp.rcNormalPosition.right, wp.rcNormalPosition.bottom));
    RECT t = m;
    RECT r{}, fb{};  // keep the invisible resize borders off screen, so the visible frame lines up with the monitor
    if (keepFrame && GetWindowRect(h, &r) &&
        SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS, &fb, sizeof(fb))) &&
        fb.left >= r.left && fb.top >= r.top && fb.right <= r.right && fb.bottom <= r.bottom)
      t = {m.left - (fb.left - r.left), m.top - (fb.top - r.top), m.right + (r.right - fb.right), m.bottom + (r.bottom - fb.bottom)};
    SetWindowPos(h, nullptr, t.left, t.top, t.right - t.left, t.bottom - t.top,
                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    return true;
  }
  uintptr_t saved = (uintptr_t)GetPropW(h, kFsStyle);
  HANDLE lt = GetPropW(h, kFsLT), rb = GetPropW(h, kFsRB);
  RemovePropW(h, kFsStyle); RemovePropW(h, kFsLT); RemovePropW(h, kFsRB);
  const LONG_PTR live = WS_VISIBLE | WS_MINIMIZE | WS_MAXIMIZE | WS_DISABLED;  // states that may have changed meanwhile
  SetWindowLongPtrW(h, GWL_STYLE, ((LONG_PTR)(uint32_t)saved & ~live) | (GetWindowLongPtrW(h, GWL_STYLE) & live));
  SetWindowPos(h, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
  wp.flags = 0;
  wp.rcNormalPosition = {FsHi(lt), FsLo(lt), FsHi(rb), FsLo(rb)};
  if (!IsWindowVisible(h)) wp.showCmd = SW_HIDE;
  else if (!IsIconic(h)) wp.showCmd = (saved & (1ull << 33)) ? SW_SHOWMAXIMIZED : SW_SHOWNOACTIVATE;
  SetWindowPlacement(h, &wp);
  // Some apps keep their own restore size from the moment they were maximized (WinForms does: live test 2026-12-17)
  // and put the window back over the whole screen right after. Check once the app has reacted.
  static HWND s_settle = nullptr; static WINDOWPLACEMENT s_settleWp{};
  if (wp.showCmd == SW_SHOWNOACTIVATE && !g_snapshot) {
    s_settle = h; s_settleWp = wp;
    SetTimer(nullptr, 0, 200, [](HWND, UINT, UINT_PTR id, DWORD) {
      KillTimer(nullptr, id);
      HWND w = s_settle; s_settle = nullptr;
      WINDOWPLACEMENT now{sizeof(now)};
      if (!w || !IsWindow(w) || AppFullScreen(w) || IsZoomed(w) || IsIconic(w) || !GetWindowPlacement(w, &now)) return;
      if (!EqualRect(&now.rcNormalPosition, &s_settleWp.rcNormalPosition) && CoversMonitor(w)) SetWindowPlacement(w, &s_settleWp);
    });
  }
  return true;
}
void RestoreAppFullScreens() {
  EnumWindows([](HWND h, LPARAM) -> BOOL { if (AppFullScreen(h)) SetAppFullScreen(h, false); return TRUE; }, 0);
}
static HWND s_fsPending = nullptr;
static void EnterFullScreen(HWND h) {
  if (!h || !IsWindow(h)) return;
  wchar_t cls[32] = L""; GetClassNameW(h, cls, 32);
  ToApp([&] { if (!wcscmp(cls, L"ApplicationFrameWindow")) SendKeys({VK_LWIN, VK_SHIFT, VK_RETURN}); else SendKeys({VK_F11}); });
  // The app's own full screen (Edge, Chrome, File Explorer, video players) lands well within 600 ms.
  s_fsPending = h;
  SetTimer(nullptr, 0, 600, [](HWND, UINT, UINT_PTR id, DWORD) {
    KillTimer(nullptr, id);
    HWND w = s_fsPending; s_fsPending = nullptr;
    if (w && IsWindow(w) && IsWindowVisible(w) && !IsIconic(w) && !CoversMonitor(w)) SetAppFullScreen(w, true);
  });
}
void ReRegisterAppBars() {  // Explorer forgets appbars when it restarts, and refuses them before it has started
  for (auto& a : s_appbars)
    if (a.on || a.retry) {
      APPBARDATA ab{sizeof(ab)}; ab.hWnd = a.h;
      if (a.on) SHAppBarMessage(ABM_REMOVE, &ab);
      RECT mon = a.mon;
      RegisterAppBar(a, a.h, a.edge, a.thick, &mon);
    }
}

// ---------- Displays ----------
// The shell lives on the main display. GetDpiForSystem() is fixed at sign-in and lies on mixed-DPI systems (it
// returns the logon system DPI, not the primary's current one), so it must NOT be the fallback: a transient
// GetDpiForMonitor failure or a display-topology flicker would otherwise flip G.scale mid-session (observed: a
// secondary 4K TV whose topology flickers made the shell oscillate between 1.5 and 2.25, re-laying out and
// recreating every surface each time). Keep the last good value instead.
UINT PrimaryDpi() {
  static UINT lastGood = 0;
  UINT dx = 0, dy = 0;
  HMONITOR m = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
  if (SUCCEEDED(GetDpiForMonitor(m, MDT_EFFECTIVE_DPI, &dx, &dy)) && dx) { lastGood = dx; return dx; }
  return lastGood ? lastGood : 144;
}
// A monitor plugged in or removed, "Make this my main display", or a new resolution or scale on the main display.
// Every surface gets WM_DISPLAYCHANGE / WM_DPICHANGED, so coalesce them and re-lay out once the change settles.
static UINT_PTR s_displayTimer = 0;
// App icons are cached in device pixels at the scale they were first drawn at; after a scale change they would draw
// blurry (scale went up) or needlessly large (scale went down) until a restart.
static void ResetIconCaches() {
  s_ghost.bmp = nullptr;  // points into s_spot.icons
  for (auto* m : {&s_dock.exeIcons, &s_spot.icons}) { for (auto& [k, b] : *m) if (b) b->Release(); m->clear(); }
  { std::lock_guard l(s_iconMx); for (auto& [k, hb] : s_iconHb) if (hb) DeleteObject(hb); s_iconHb.clear(); }
  WarmAppIcons();
}
static void ApplyDisplayChange() {
  int w = GetSystemMetrics(SM_CXSCREEN), h = GetSystemMetrics(SM_CYSCREEN);
  float sc = PrimaryDpi() / 96.f;
  if (w != G.screenW || h != G.screenH || sc != G.scale) {
    bool rescaled = sc != G.scale;
    G.screenW = w; G.screenH = h; G.scale = sc;
    if (rescaled) ResetIconCaches();  // after G.scale, so the warm-up renders at the new size
    if (g_dcrt) g_dcrt->SetDpi(96.f * sc, 96.f * sc);
    CloseMenu(); CloseStatusMenu(); s_preview.Close();
    if (s_cc.visible) { s_cc.Show(false); if (s_cc.hwnd) KillTimer(s_cc.hwnd, 1); }
    if (SpotlightVisible()) ShowSpotlight(false);
    RegenerateWallpaper();
    s_desktop.Move(0, 0, G.sw(), G.sh());
    s_bar.Move(0, 0, G.sw(), MBH);
    RenderAll();
  }
  SyncSecondaryDisplays();  // a display plugged in, removed or moved
  // The Dock's display unplugged or moved: back to the main display, as macOS does.
  bool dockMonOk = IsRectEmpty(&s_dockMon);
  for (auto& e : s_extra) dockMonOk |= e.used && EqualRect(&e.mon, &s_dockMon);
  if (!dockMonOk) s_dockMon = {};
  RECT dm = DockMonRect();
  float dh = s_dock.H();
  float dsc = IsRectEmpty(&s_dockMon) ? 0 : RectScale(s_dockMon), ds = dsc > 0 ? dsc : G.scale;
  if (!dockMonOk || s_dock.dpiScale != dsc || s_dock.x != dm.left / ds || s_dock.y != dm.bottom / ds - dh || s_dock.w != (dm.right - dm.left) / ds)
    PlaceDock();
  for (auto& a : s_appbars) if (a.on) AppBarSetPos(a);
  CaptureDisplaysChanged();  // lensed glass on every display, including one just plugged in
}
static void CALLBACK DisplayTimer(HWND, UINT, UINT_PTR, DWORD) {
  KillTimer(nullptr, s_displayTimer); s_displayTimer = 0;
  ApplyDisplayChange();
}
void ShellDisplayChanged() {
  if (g_snapshot) return;
  if (s_displayTimer) KillTimer(nullptr, s_displayTimer);
  s_displayTimer = SetTimer(nullptr, 0, 500, DisplayTimer);
}

void CreateShell() {
  s_desktop.x = 0; s_desktop.y = 0; s_desktop.w = G.sw(); s_desktop.h = G.sh();
  s_desktop.Create(0, false);
  s_bar.x = 0; s_bar.y = 0; s_bar.w = G.sw(); s_bar.h = MBH;
  s_bar.Create(WS_EX_TOPMOST, false);
  float dh = s_dock.H();
  s_dock.x = 0; s_dock.y = G.sh() - dh; s_dock.w = G.sw(); s_dock.h = dh;
  s_dock.Create(WS_EX_TOPMOST, false);
  s_menu.Create(WS_EX_TOPMOST, false);
  s_spot.Create(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, true);  // focusable, but kept out of Alt+Tab and Task View
  s_ghost.Create(WS_EX_TOPMOST | WS_EX_TRANSPARENT, false);
  s_preview.Init();
  s_mc.Init();
  s_cc.Create(WS_EX_TOPMOST, false);
  if (s_cc.hwnd) SysControlsStart();  // no windows (and no system calls) in --snapshot/--bench
  s_status.Create(WS_EX_TOPMOST, false);
  s_about.Create(0, true);
  s_nc.Create(WS_EX_TOPMOST, false);
  s_banner.Create(WS_EX_TOPMOST, false);
  s_hud.Create(WS_EX_TOPMOST | WS_EX_TRANSPARENT, false);
  RefreshRunning();
  LoadPins();
  s_dock.Rebuild();
  DeskIconsAttach(&s_desktop);
  s_dock.InitDrop();
  if (g_snapshot) { s_desktop.visible = s_bar.visible = s_dock.visible = true; return; }
  RepairRunAtStartup();
  s_desktop.Show(true);
  SetWindowPos(s_desktop.hwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  s_bar.Show(true);
  s_dock.Show(true);
  RegisterAppBar(s_appbars[0], s_bar.hwnd, ABE_TOP, MBH);
  RegisterAppBar(s_appbars[1], s_dock.hwnd, ABE_BOTTOM, s_dock.ReservedH());
  s_desktop.Layout(); s_desktop.Render();  // icons fit the work area the menu bar and Dock just reserved
  SyncSecondaryDisplays();
  ShellActiveDisplayCheck();
  PublishDock();
  SetTimer(s_spot.hwnd, 2, 1500, nullptr);  // build the Spotlight index before the first Alt+Space
  SetTimer(s_bar.hwnd, 1, 1000, nullptr);
  SetTimer(s_dock.hwnd, 1, 2500, nullptr);
  NotifyStart();
}

void DestroyShell() {
  NotifyStop();
  for (auto& a : s_appbars) if (a.on) { APPBARDATA ab{sizeof(ab)}; ab.hWnd = a.h; SHAppBarMessage(ABM_REMOVE, &ab); a.on = false; }
}

Surface* BenchSpotlight() {
  if (s_index.empty()) BuildIndex();
  s_spot.q = L"Ca"; s_spot.Search(); s_spot.caret = true;
  s_spot.Move(G.sw() / 2 - (s_spot.BW + s_spot.M * 2) / 2, G.sh() * 0.22f - s_spot.M, s_spot.BW + s_spot.M * 2, s_spot.WH);
  return &s_spot;
}
Surface* BenchDock() { if (s_dock.tiles.empty()) { LoadPins(); s_dock.Rebuild(); } s_dock.mouseX = s_dock.w / 2 + 40; s_dock.hot = -1; return &s_dock; }

// Offscreen composition used by --snapshot so the look can be reviewed without capturing the screen.
extern void FinderSnapshot(D2DRT* rt, float x, float y, float w, float h, bool listView = false);
void SnapshotScene(D2DRT* rt, int scene) {
  auto draw = [&](Surface& s) {
    rt->SetTransform(D2D1::Matrix3x2F::Translation(s.x, s.y));
    g_snapSysGlass = s.sysBackdrop;
    s.Paint(rt);
    g_snapSysGlass = false;
  };
  draw(s_desktop);
  if (scene == 1 || scene == 4 || scene == 11 || scene == 12 || (scene >= 16 && scene <= 18)) FinderSnapshot(rt, G.sw() * 0.14f, 90, 900, 560);
  if (scene == 5) FinderSnapshot(rt, G.sw() * 0.5f - 450, G.sh() - 470, 900, 560);  // Dock floating over a window
  if (scene == 9 || scene == 10) FinderSnapshot(rt, G.sw() * 0.14f, 90, 900, 560, true);  // list view
  if (scene == 10) {  // Shut Down… confirmation over the desktop
    s_power.restart = false; s_power.left = 60; s_power.hot = 1;
    s_power.Move(G.sw() / 2 - s_power.WW / 2 - s_power.M, G.sh() * 0.28f, s_power.WW + s_power.M * 2, s_power.WH + s_power.M * 2);
    draw(s_power);
  }
  if (scene == 4) { s_about.Gather(); s_about.Move(G.sw() * 0.62f, 130, s_about.WW + s_about.M * 2, s_about.WH + s_about.M * 2); draw(s_about); }
  if (scene == 14 || scene == 15) {  // genie minimize of a Finder window into Safari's Dock icon, 30% / 60% of the way
    s_dock.mouseX = -1; s_dock.Compute(); s_dock.tiles[2].running = true;
    Com<ID2D1BitmapRenderTarget> brt; Com<ID2D1Bitmap> bmp;
    if (SUCCEEDED(rt->CreateCompatibleRenderTarget(D2D1::SizeF(900, 560), &brt))) {
      brt->BeginDraw(); brt->Clear(D2D1::ColorF(0, 0, 0, 0));
      FinderSnapshot(brt, 0, 0, 900, 560);
      brt->EndDraw(); brt->GetBitmap(&bmp);
    }
    float s = s_dock.BASE, ins = s * 0.06f, cx = s_dock.x + s_dock.slots[2].cx, bottom = s_dock.y + s_dock.h - 6 - s_dock.PAD - 1;
    RectF win = RXYWH(G.sw() * 0.14f, 90, 900, 560), icon = RF(cx - s / 2 + ins, bottom - s + ins, cx + s / 2 - ins, bottom - ins);
    float p = scene == 14 ? 0.3f : 0.6f;
    rt->SetTransform(D2D1::Matrix3x2F::Identity());
    const int n = 20;
    float vs[n + 1];
    GenieStrips(win, icon, p, n, vs);
    for (int i = 0; bmp && i < n; i++) {  // the same strips genie.cpp hands to DWM
      float v0 = vs[i], v1 = vs[i + 1];
      GenieRow a = GenieMesh(win, icon, p, v0), b = GenieMesh(win, icon, p, v1), m = GenieMesh(win, icon, p, (v0 + v1) / 2);
      rt->DrawBitmap(bmp, RF(m.l, a.y, m.r, b.y + 1), 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, RF(0, 560.f * v0, 900, 560.f * v1));
    }
  }
  draw(s_bar);
  if (scene == 0 || scene == 1) { s_dock.mouseX = s_dock.w / 2 + 40; s_dock.hot = -1; }
  if (scene == 13) {  // window previews over Safari's Dock icon
    s_dock.mouseX = -1; s_dock.Compute();
    s_dock.mouseX = s_dock.slots[2].cx; s_dock.hot = 2; s_dock.tiles[2].running = true;
    s_preview.visible = true; s_preview.tile = 2;
  }
  draw(s_dock);
  if (scene == 13) {
    s_preview.Demo(s_dock.x + s_dock.slots[2].cx, {L"Start page", L"LarpOS \u2013 GitHub", L"macOS Golden Gate \u2013 Apple"});
    s_preview.hot = 1;
    draw(s_preview);
    s_preview.visible = false;
  }
  if (scene == 2 || scene == 11) {  // 11: empty search bar over a window
    if (s_index.empty()) BuildIndex();
    s_spot.q = scene == 2 ? L"Ca" : L""; s_spot.Search();
    s_spot.Move(G.sw() / 2 - (s_spot.BW + s_spot.M * 2) / 2, G.sh() * 0.22f - s_spot.M, s_spot.BW + s_spot.M * 2, s_spot.WH);
    draw(s_spot);
  }
  if (scene == 12) {  // Applications view (Win key / Dock Apps icon)
    if (s_index.empty()) BuildIndex();
    s_spot.q.clear(); s_spot.apps = true; s_spot.BuildGrid(); s_spot.sel = 2; s_spot.hot = -1;
    s_spot.Move(G.sw() / 2 - (s_spot.BW + s_spot.M * 2) / 2, G.sh() * 0.22f - s_spot.M, s_spot.BW + s_spot.M * 2, s_spot.WHA());
    draw(s_spot);
    s_spot.apps = false;
  }
  // Control Center and the Bluetooth menu show this PC's real radios; the Bluetooth query is async, so wait for it.
  auto waitBluetooth = [] {
    unsigned g = BluetoothGeneration();
    BluetoothRefresh();
    for (int i = 0; i < 100 && BluetoothGeneration() == g; i++) Sleep(50);
  };
  auto demoBluetooth = [] {  // scenes 16 and 19: accessories reporting charge, one low, plus disconnected ones
    BtState s; s.known = s.hw = s.on = true;
    s.devices = {{L"R3 Mouse", L"demo-mouse", true, false, 77}, {L"AirPods Pro", L"demo-airpods", true, true, 15},
                 {L"Magic Keyboard", L"demo-keyboard", true, false, 54}, {L"WH-1000XM5", L"demo-sony", false, true},
                 {L"Xbox Wireless Controller", L"demo-pad", false, false}, {L"Theo's iPhone", L"demo-phone", false, false},
                 {L"Yeti Nano Microphone", L"demo-mic", false, true}, {L"onn. Party Speaker", L"demo-spk", false, true}};
    for (auto& d : s.devices) d.kind = BtClassify(d.name, -1, -1, -1, 0, d.audio);
    return s;
  };
  if (scene == 3) {
    float W2 = s_cc.CW + s_cc.M * 2;
    s_cc.Move(G.sw() - W2 + s_cc.M - 8, MBH + 6 - s_cc.M, W2, s_cc.H());
    waitBluetooth();
    s_cc.bt = BluetoothState(); s_cc.focus = FocusOn();
    MediaRefresh();  // Now Playing shows this PC's real media session
    for (int i = 0; i < 60 && MediaGeneration() == 0; i++) Sleep(50);
    s_cc.media = MediaState();
    s_cc.PollWifi();
    draw(s_cc);
    s_menu.items = {{L"About This PC"}, {L"", L"", nullptr, true}, {L"System Settings…", L"Win+I"}, {L"App Store…"}, {L"", L"", nullptr, true},
                    {L"Force Quit…", L"Ctrl+Shift+Esc"}, {L"", L"", nullptr, true}, {L"Sleep"}, {L"Restart…"}, {L"Shut Down…"}, {L"", L"", nullptr, true},
                    {L"Lock Screen", L"Win+L"}, {L"", L"", nullptr, true},
                    {L"Show Desktop Icons", L"", nullptr, false, true, false, [] { return true; }},
                    {L"Run on Startup", L"", nullptr, false, true, false, [] { return true; }}, {L"Quit LarpOS"}};
    s_menu.hot = 2;
    float hh = s_menu.PAD * 2; for (auto& it : s_menu.items) hh += it.separator ? s_menu.SH : s_menu.IH;
    s_menu.Move(10 - s_menu.M, MBH + 2 - s_menu.M, 250 + s_menu.M * 2, hh + s_menu.M * 2);
    draw(s_menu);
  }
  if (scene == 6 || scene == 7) {  // Wi-Fi / Battery menu under their menu bar icons
    s_bar.open = scene == 6 ? 23 : 24;
    draw(s_bar);
    for (auto& q : s_bar.hots) if (q.id == s_bar.open) PlaceStatusMenu(scene - 6, q.r.left);
    s_bar.open = -1;
    draw(s_status);
  }
  if (scene == 8) {  // Bluetooth menu opened from Control Center's Bluetooth row
    waitBluetooth();
    PlaceStatusMenu(2, 1e6f);
    draw(s_status);
  }
  if (scene == 19) {  // Bluetooth menu with demo accessories: charges (one low) and a headset connecting
    PlaceStatusMenu(2, 1e6f);
    s_status.bt = demoBluetooth();
    s_status.btPending = L"demo-sony"; s_status.btPendingConnect = true; s_status.btPendingUntil = GetTickCount64() + 60000;
    s_status.Build();
    s_status.Move(s_status.x, s_status.y, s_status.w, s_status.ContentH() + s_status.M * 2);
    draw(s_status);
  }
  if (scene == 14) {  // Playing From / Output, opened from Control Center's Now Playing or Sound output button
    unsigned g = MediaGeneration();
    PlaceStatusMenu(3, 1e6f);
    for (int i = 0; i < 60 && MediaGeneration() == g; i++) Sleep(50);
    PlaceStatusMenu(3, 1e6f);  // again with the media query's result
    draw(s_status);
  }
  if (scene == 16 || scene == 18) {  // Notification Center with demo notifications; 18: the Teams stack opened
    s_nc.list = DemoNotifications();
    if (scene == 18) s_nc.expanded = s_nc.list[0].aumid;
    MediaRefresh();  // the music widget shows this PC's real media session
    for (int i = 0; i < 60 && MediaGeneration() == 0; i++) Sleep(50);
    s_nc.PollMedia();
    s_nc.btSt = scene == 16 ? demoBluetooth() : BtState{};  // 16: Batteries grid; 18: the single ring
    s_nc.baseX = G.sw() - 10 - s_nc.CW - s_nc.M;
    s_nc.Move(s_nc.baseX, MBH + 8 - s_nc.M, s_nc.CW + s_nc.M * 2, G.sh() - MBH - 8 + s_nc.M);
    s_nc.hover = scene == 16 ? 1 : -1;  // cards: Teams stack, Outlook, Windows Security; the pointer is on Outlook's
    draw(s_nc);
    s_nc.hover = -1; s_nc.expanded.clear();
  }
  if (scene == 20) {  // Mission Control with stand-in windows; the pointer on the GitHub window
    s_mc.Demo();
    draw(s_mc);
    draw(s_dock);
    s_mc.cards.clear(); s_mc.demo = false;
  }
  if (scene == 17) {  // volume pop-up and a banner
    s_hud.Present(0, 0.62f, false);
    s_hud.device = L"Speakers (Realtek(R) Audio)";
    draw(s_hud);
    auto demo = DemoNotifications();
    s_banner.Present(demo[1]);
    s_banner.Move(s_banner.baseX, s_hud.y + s_hud.HH + 10, s_banner.w, s_banner.h);
    s_banner.hovering = true;
    draw(s_banner);
    s_banner.hovering = false;
  }
  rt->SetTransform(D2D1::Matrix3x2F::Identity());
}
