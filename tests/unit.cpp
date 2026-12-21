// Offscreen unit tests. shell.cpp and finder.cpp are compiled into this file so their file-local types
// (Finder, Spotlight, EvalExpr, ...) can be driven directly. g_snapshot = true means no windows are created.
#include "../src/shell.cpp"
#include "../src/finder.cpp"
#include <cstdio>
#include <filesystem>
#include <physicalmonitorenumerationapi.h>
#include <highlevelmonitorconfigurationapi.h>
#pragma comment(lib, "dxva2.lib")

HINSTANCE g_inst;
bool g_snapshot = true;
void PeekTaskbar() {}  // lives in main.cpp, which this harness replaces
void FullscreenCheck() {}
void DockFollowSetState(const RECT&, bool) {}
static std::atomic<int> s_uiBright{-1}, s_uiNotify{0};  // main.cpp posts these to the UI thread; here they're recorded
void UiNotificationsChanged(unsigned) { s_uiNotify++; }
void UiBrightnessChanged(int pct) { s_uiBright = pct; }
#include "../src/dockpush.h"

static int s_fail = 0, s_pass = 0;
static void Check(bool ok, const char* name, const std::wstring& detail = L"") {
  if (ok) s_pass++; else s_fail++;
  wprintf(L"%s  %S%s%s\n", ok ? L"PASS" : L"FAIL", name, detail.empty() ? L"" : L"  -- ", detail.c_str());
}

static void FinderAt(Finder& f) { f.x = 0; f.y = 0; f.w = 940 + f.M * 2; f.h = 600 + f.M * 2; f.visible = true; }

// Used only until QA fix 1 adds the real IsQuitTarget to shell.cpp; overload resolution prefers the real one.
static bool s_noQuitTarget = false;
template <class = void> static bool IsQuitTarget(size_t, HWND) { s_noQuitTarget = true; return false; }

int wmain() {
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  G.screenW = 1920; G.screenH = 1080; G.scale = 1.f;
  ApplyTheme(false);
  if (!GfxInit()) { wprintf(L"FAIL  GfxInit\n"); return 1; }

  // ---- Spotlight calculator ----
  struct { const wchar_t* in; bool ok; double v; } calc[] = {
      {L"2+3*4", true, 14}, {L"(1+2)*3", true, 9}, {L"10 x 5", true, 50}, {L"8/2-1", true, 3},
      {L"5", false, 0}, {L"abc", false, 0}, {L"2+", false, 0}, {L"(2+3", false, 0}};
  for (auto& c : calc) {
    double v = 0; bool ok = EvalExpr(c.in, v);
    Check(ok == c.ok && (!ok || std::abs(v - c.v) < 1e-9), "spotlight.calc", std::wstring(c.in) + L" -> " + (ok ? std::to_wstring(v) : L"(no result)"));
  }

  // ---- Spotlight search and keys ----
  BuildIndex();
  Check(s_index.size() > 20, "spotlight.index_has_start_menu_apps", std::to_wstring(s_index.size()) + L" entries");
  s_spot.q = L"calc"; s_spot.Search();
  Check(!s_spot.res.empty() && s_spot.res[0]->name == L"Calculator", "spotlight.search_calc_top_hit",
        s_spot.res.empty() ? L"no results" : s_spot.res[0]->name);
  s_spot.q.clear(); s_spot.Search();
  for (auto c : std::wstring(L"2+2")) s_spot.OnKey(WM_CHAR, c, 0);
  s_spot.OnKey(WM_KEYDOWN, VK_RETURN, 0);
  Check(s_spot.q == L"4", "spotlight.enter_on_calc_row_replaces_query", L"q=" + s_spot.q);
  {  // Enter on an empty query should do nothing; stub every action so nothing really launches.
    bool fired = false; std::wstring what;
    for (auto& e : s_index) { auto n = e.name; e.act = [&fired, &what, n] { fired = true; what = n; }; }
    s_spot.q.clear(); s_spot.Search();
    s_spot.OnKey(WM_KEYDOWN, VK_RETURN, 0);
    Check(!fired, "spotlight.enter_on_empty_query_does_nothing", fired ? L"launched \"" + what + L"\"" : L"");
  }

  // ---- Finder ----
  wchar_t win[MAX_PATH]; GetWindowsDirectoryW(win, MAX_PATH);
  std::wstring winDir = win, root = winDir.substr(0, 3);
  {
    Finder f; FinderAt(f);
    f.Navigate(winDir, false);
    Check(f.items.size() > 10, "finder.lists_real_folder", std::to_wstring(f.items.size()) + L" items in " + winDir);
    bool dirsFirst = true; bool seenFile = false;
    for (auto& i : f.items) { if (!i.dir) seenFile = true; else if (seenFile) dirsFirst = false; }
    Check(dirsFirst, "finder.folders_sorted_first");
    f.OnKey(WM_KEYDOWN, VK_BACK, 0);
    Check(f.path == root, "finder.backspace_goes_to_parent", L"path=" + f.path);
    f.Navigate(winDir);
    RectF r = f.Win(), c = f.Content();
    f.OnMouse(WM_LBUTTONDOWN, c.left + 18, r.top + 26, 0);  // back button
    Check(f.path == root, "finder.back_button", L"path=" + f.path);
    f.OnMouse(WM_LBUTTONDOWN, c.left + 54, r.top + 26, 0);  // forward button
    Check(f.path == winDir, "finder.forward_button", L"path=" + f.path);
  }
  {  // Search field: typing filters, Backspace deletes a character (Windows sends WM_KEYDOWN then WM_CHAR).
    Finder f; FinderAt(f);
    f.Navigate(winDir, false);
    RectF r = f.Win();
    f.OnMouse(WM_LBUTTONDOWN, r.right - 100, r.top + 26, 0);
    Check(f.searchFocus, "finder.click_search_focuses");
    for (auto ch : std::wstring(L"notepad")) f.OnKey(WM_CHAR, ch, 0);
    bool found = false; for (auto& i : f.shown) if (_wcsicmp(i.name.c_str(), L"notepad.exe") == 0) found = true;
    Check(found && f.shown.size() < f.items.size(), "finder.search_filters", std::to_wstring(f.shown.size()) + L" shown");
    f.OnKey(WM_KEYDOWN, VK_BACK, 0); f.OnKey(WM_CHAR, 8, 0);
    Check(f.filter == L"notepa" && f.path == winDir, "finder.backspace_in_search_deletes_char",
          L"after Backspace: filter=\"" + f.filter + L"\" path=" + f.path);
  }
  {  // Traffic lights: only the red dot should close.
    Finder f; FinderAt(f);
    f.Navigate(winDir, false);
    RectF r = f.Win();
    float cy = r.top + 8 + 12 + 7;  // sidebar inset + DrawTrafficLights offset
    f.OnMouse(WM_LBUTTONDOWN, r.left + 37, cy, 0);  // gap between red (ends +33.5) and yellow (starts +40.5)
    Check(f.visible, "finder.click_between_red_and_yellow_does_not_close", f.visible ? L"" : L"window closed");
    f.visible = true;
    f.OnMouse(WM_LBUTTONDOWN, r.left + 27, cy, 0);
    Check(!f.visible, "finder.red_dot_closes");
  }
  {  // Sidebar hit-test lines up with what is drawn.
    Finder f; FinderAt(f);
    RectF r = f.Win();
    float yy = r.top + 8 + 40; bool ok = true; std::wstring bad;
    for (int i = 0; i < (int)f.side.size(); i++) {
      if (f.side[i].header) { yy += 30; continue; }
      if (f.SideAt(r.left + 60, yy + 13) != i) { ok = false; bad += f.side[i].label + L" "; }
      yy += 28;
    }
    Check(ok, "finder.sidebar_hit_test_matches_drawing", bad);
  }
  {  // Arrow-key selection should scroll the selected icon into view.
    Finder f; FinderAt(f);
    f.Navigate(winDir + L"\\System32", false);
    for (int i = 0; i < 20; i++) f.OnKey(WM_KEYDOWN, VK_DOWN, 0);
    RectF c = f.Content();
    float rowTop = c.top + 6 + (f.sel / f.Cols()) * 98.f - f.scroll;
    Check(rowTop >= c.top && rowTop + 98 <= c.bottom, "finder.arrow_keys_scroll_selection_into_view",
          L"sel row top at y=" + std::to_wstring((int)rowTop) + L", visible " + std::to_wstring((int)c.top) + L"-" + std::to_wstring((int)c.bottom));
  }
  {  // Column view: Ctrl+3 switches; selecting a folder opens a column; Right enters it, Left steps back.
    Finder f; FinderAt(f);
    f.Navigate(winDir, false);
    BYTE ks[256]; GetKeyboardState(ks);
    ks[VK_CONTROL] = 0x80; SetKeyboardState(ks);
    f.OnKey(WM_KEYDOWN, '3', 0);
    ks[VK_CONTROL] = 0; SetKeyboardState(ks);
    Check(f.view == 2 && f.cols.size() == 1, "finder.ctrl3_switches_to_columns",
          L"view=" + std::to_wstring(f.view) + L" cols=" + std::to_wstring(f.cols.size()));
    auto rowY = [&](int k, int i) { return f.Content().top + 4 + i * f.RH + f.RH / 2 - f.CScroll(k); };
    auto colX = [&](int k) { RectF cr = f.ColRect(k); return (cr.left + cr.right) / 2; };
    int s32 = -1;
    for (int i = 0; i < (int)f.shown.size(); i++) if (!_wcsicmp(f.shown[i].name.c_str(), L"System32")) s32 = i;
    f.sel = s32; f.EnsureVisible(); f.sel = -1;  // scroll the row into view, then click it
    f.OnMouse(WM_LBUTTONDOWN, colX(0), rowY(0, s32), 0);
    Check(s32 >= 0 && f.sel == s32 && f.cols.size() == 2 && !_wcsicmp(f.cols[1].path.c_str(), (winDir + L"\\System32").c_str()),
          "finder.columns_click_folder_opens_column", L"cols=" + std::to_wstring(f.cols.size()) + (f.cols.size() > 1 ? L" next=" + f.cols[1].path : L""));
    f.OnKey(WM_KEYDOWN, VK_RIGHT, 0);
    Check(f.colAct == 1 && f.sel == 0 && !_wcsicmp(f.path.c_str(), (winDir + L"\\System32").c_str()), "finder.columns_right_enters_folder",
          L"active=" + std::to_wstring(f.colAct) + L" sel=" + std::to_wstring(f.sel) + L" path=" + f.path);
    bool firstIsDir = !f.shown.empty() && f.shown[0].dir;
    size_t deep = f.cols.size();
    f.OnKey(WM_KEYDOWN, VK_LEFT, 0);
    Check(f.colAct == 0 && f.path == winDir && f.sel == s32 && f.cols.size() == 2 && f.cols[1].sel == -1 && (!firstIsDir || deep == 3),
          "finder.columns_left_returns_to_parent", L"active=" + std::to_wstring(f.colAct) + L" cols " + std::to_wstring(deep) + L"->" +
          std::to_wstring(f.cols.size()) + L" path=" + f.path);
    int np = -1;
    for (int i = 0; i < (int)f.shown.size(); i++) if (!_wcsicmp(f.shown[i].name.c_str(), L"notepad.exe")) np = i;
    f.sel = np; f.EnsureVisible(); f.sel = -1;
    f.OnMouse(WM_LBUTTONDOWN, colX(0), rowY(0, np), 0);
    const FItem* pv = f.PreviewItem();
    Check(np >= 0 && f.cols.size() == 1 && pv && pv->name == f.shown[np].name, "finder.columns_file_shows_preview",
          L"cols=" + std::to_wstring(f.cols.size()) + L" preview=" + (pv ? pv->name : L"(none)"));
    f.sel = s32; f.SyncCols(); f.OnKey(WM_KEYDOWN, VK_RIGHT, 0);
    f.OnMouse(WM_LBUTTONDOWN, (f.ViewBtn(0).left + f.ViewBtn(0).right) / 2, (f.ViewBtn(0).top + f.ViewBtn(0).bottom) / 2, 0);
    Check(f.view == 0 && f.cols.empty() && !_wcsicmp(f.path.c_str(), (winDir + L"\\System32").c_str()), "finder.columns_to_icons_keeps_active_folder",
          L"view=" + std::to_wstring(f.view) + L" path=" + f.path);
  }

  // ---- Dock "Quit" on Finder: which windows would CloseAppWindows(0) send WM_CLOSE to? (read-only) ----
  {
    static std::vector<std::wstring> hits;
    EnumWindows([](HWND h, LPARAM) -> BOOL {
      wchar_t cls[64]; GetClassNameW(h, cls, 64);
      if (IsQuitTarget(0, h) && wcscmp(cls, L"CabinetWClass") != 0) hits.push_back(cls);
      return TRUE;
    }, 0);
    std::wstring list; for (auto& s : hits) list += s + L" ";
    Check(!s_noQuitTarget && hits.empty(), "dock.finder_quit_only_targets_explorer_windows", s_noQuitTarget ? L"fix 1 not applied: Quit still closes every explorer.exe window" : L"would also WM_CLOSE: " + list);
  }

  // ---- Control Center sliders follow changes made outside them (volume keys, Windows flyouts) ----
  {
    Com<IMMDeviceEnumerator> en; Com<IMMDevice> dev; Com<IAudioEndpointVolume> ev;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) &&
        SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)))
      dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, (void**)&ev);
    if (ev) {
      float v0 = 0; BOOL mute0 = FALSE; ev->GetMasterVolumeLevelScalar(&v0); ev->GetMute(&mute0);
      s_cc.Poll();
      float target = v0 > 0.5f ? v0 - 0.1f : v0 + 0.1f;
      ev->SetMasterVolumeLevelScalar(target, nullptr);  // stands in for a volume key press
      bool changed = s_cc.Poll();
      Check(changed && std::abs(s_cc.vol - target) < 0.01f, "controlcenter.sound_slider_follows_system_volume",
            L"system " + std::to_wstring(int(std::lround(target * 100))) + L"%, slider " + std::to_wstring(int(std::lround(s_cc.vol * 100))) + L"%");
      ev->SetMasterVolumeLevelScalar(v0, nullptr); ev->SetMute(mute0, nullptr);
    } else Check(false, "controlcenter.sound_slider_follows_system_volume", L"no audio endpoint");
    SysControlsStart();
    for (int i = 0; i < 50 && BrightnessGet() < 0 && !BrightnessUnavailable(); i++) Sleep(100);
    s_cc.Poll();
    int b = BrightnessGet();
    Check(BrightnessUnavailable() || (b >= 0 && std::abs(s_cc.bright - b / 100.f) < 0.001f), "controlcenter.display_slider_shows_system_brightness",
          BrightnessUnavailable() ? L"no WMI panel or DDC/CI monitor on this machine" : L"system " + std::to_wstring(b) + L"%, slider " + std::to_wstring(int(std::lround(s_cc.bright * 100))) + L"%");
  }

  // ---- Volume keys and the brightness pop-up (main.cpp's hook / syscontrols.cpp) ----
  {
    float v0 = 0, lv = 0, lv2 = 0; bool m0 = false, mu = false, mu2 = false;
    if (VolumeGet(&v0, &m0)) {
      bool up = VolumeStep(+1, &lv, &mu);
      float sys = 0; bool sysMute = false; VolumeGet(&sys, &sysMute);
      float grid = lv * 16.f;
      Check(up && std::abs(grid - std::round(grid)) < 0.001f && (lv > v0 || lv == 1.f) && !mu && std::abs(sys - lv) < 0.001f,
            "volume.key_up_steps_one_sixteenth", L"from " + std::to_wstring(v0) + L" to " + std::to_wstring(lv) + L", system " + std::to_wstring(sys));
      bool down = VolumeStep(-1, &lv2, &mu2);
      Check(down && std::abs(lv2 - (lv - 1.f / 16)) < 0.001f, "volume.key_down_steps_back", L"to " + std::to_wstring(lv2));
      bool t1 = VolumeStep(0, &lv, &mu), t2 = VolumeStep(0, &lv2, &mu2);
      VolumeGet(&sys, &sysMute);
      Check(t1 && t2 && mu == !m0 && mu2 == m0 && sysMute == m0, "volume.mute_key_toggles");
      VolumeSet(v0);  // put the user's level and mute back
      Com<IMMDeviceEnumerator> en; Com<IMMDevice> dev; Com<IAudioEndpointVolume> ev;
      if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) &&
          SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) &&
          SUCCEEDED(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, (void**)&ev)))
        ev->SetMute(m0, nullptr);
    } else Check(false, "volume.key_up_steps_one_sixteenth", L"no audio endpoint");

    // The WMI watcher reports built-in panel changes for the pop-up; the brightness keys arrive the same way.
    int b0 = BrightnessGet();
    if (b0 >= 0 && !BrightnessUnavailable()) {
      int target = b0 > 50 ? b0 - 10 : b0 + 10;
      s_uiBright = -1;
      BrightnessSet(target);
      for (int i = 0; i < 40 && s_uiBright != target; i++) Sleep(100);
      int got = s_uiBright;
      BrightnessSet(b0);
      for (int i = 0; i < 40 && BrightnessGet() != b0; i++) Sleep(100);
      Check(got == target, "brightness.change_reaches_level_hud", L"set " + std::to_wstring(target) + L"%, reported " + std::to_wstring(got) + L"%, restored to " + std::to_wstring(BrightnessGet()) + L"%");
    }

    // Notification access: available, or a reason the shell can show.
    s_uiNotify = 0;
    NotifyStart();
    for (int i = 0; i < 50 && !s_uiNotify && !NotificationsAvailable(); i++) Sleep(100);
    int reason = NotificationsBlockedReason();
    DWORD pol = 0, cb = sizeof(pol);
    bool policyDeny = RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Windows\\AppPrivacy", L"LetAppsAccessNotifications",
                                   RRF_RT_REG_DWORD, nullptr, &pol, &cb) == ERROR_SUCCESS && pol == 2;
    Check(policyDeny ? (!NotificationsAvailable() && reason == 2) : (NotificationsAvailable() || reason != 0),
          "notify.access_state_reported",
          NotificationsAvailable() ? L"available, " + std::to_wstring(Notifications().size()) + L" notifications"
                                   : L"blocked, reason " + std::to_wstring(reason) + (policyDeny ? L" (Group Policy denies notification access)" : L""));
    NotifyStop();
  }

  // ---- Keep in Dock from the Applications view (right-click menu and drag onto the Dock) ----
  {
    // Pins are saved to a scratch %APPDATA%, never the user's real dock-pins.txt.
    wchar_t tmp[MAX_PATH]; GetTempPathW(MAX_PATH, tmp);
    std::wstring appdata = std::wstring(tmp) + L"larpos-unit-appdata";
    wchar_t realAppdata[MAX_PATH]; GetEnvironmentVariableW(L"APPDATA", realAppdata, MAX_PATH);
    CreateDirectoryW(appdata.c_str(), nullptr);
    SetEnvironmentVariableW(L"APPDATA", appdata.c_str());
    DeleteFileW(PinFile().c_str());
    LoadPins();  // snapshot mode: the 15 built-ins
    s_dock.w = 1920; s_dock.h = s_dock.H(); s_dock.x = 0; s_dock.y = 1080 - s_dock.h; s_dock.visible = true;
    s_dock.Rebuild(); s_dock.Compute();
    size_t pins0 = s_pins.size();

    int store = 0, desktop = 0; std::wstring storeName, desktopName, desktopExe;
    for (auto* e : s_appList) {
      if (e->builtin) continue;
      Pin p = PinForEntry(*e);
      if (!p.app.empty() && !PinAumid(p).empty() && PinAumid(p).find(L'!') != std::wstring::npos) { if (!store++) storeName = e->name; }
      else if (!p.exe.empty()) { if (!desktop++) { desktopName = e->name; desktopExe = p.exe; } }
    }
    Check(store > 0, "apps.store_apps_pin_by_appsfolder_id", std::to_wstring(store) + L" e.g. " + storeName);
    Check(desktop > 0, "apps.desktop_apps_pin_by_exe", std::to_wstring(desktop) + L" e.g. " + desktopName + L" -> " + desktopExe);

    s_spot.apps = true; s_spot.q.clear(); s_spot.BuildGrid();
    s_spot.x = 590; s_spot.y = 1080 * 0.22f - s_spot.M; s_spot.w = s_spot.BW + s_spot.M * 2; s_spot.h = s_spot.WHA();
    int ti = -1;
    for (int i = s_spot.nRecent; i < (int)s_spot.grid.size() && ti < 0; i++)
      if (!s_spot.grid[i]->builtin && PinIndex(PinForEntry(*s_spot.grid[i])) < 0) ti = i;
    if (ti < 0) Check(false, "apps.right_click_keep_in_dock", L"no unpinned app tile");
    else {
      Entry* e = s_spot.grid[ti];
      RectF tr = s_spot.TileRect(ti);
      float cx = (tr.left + tr.right) / 2, cy = tr.top + 38;
      s_spot.OnMouse(WM_RBUTTONUP, cx, cy, 0);
      bool menu = MenuOpen() && s_menu.items.size() == 3 && s_menu.items[2].label == L"Keep in Dock" && !s_menu.items[2].checked;
      Check(menu, "apps.right_click_shows_keep_in_dock", e->name);
      if (menu) s_menu.items[2].action();
      CloseMenu();
      Check(s_pins.size() == pins0 + 1 && SamePin(s_pins.back(), PinForEntry(*e)), "apps.keep_in_dock_adds_to_dock_end",
            std::to_wstring(s_pins.size()) + L" pins, last = " + (s_pins.empty() ? L"" : s_pins.back().name));
      {  // what was saved loads back the same
        std::vector<Pin> before = s_pins;
        g_snapshot = false; LoadPins(); g_snapshot = true;
        bool same = before.size() == s_pins.size();
        for (size_t i = 0; same && i < before.size(); i++) same = SamePin(before[i], s_pins[i]) && before[i].name == s_pins[i].name;
        Check(same, "apps.pins_file_round_trips", std::to_wstring(s_pins.size()) + L" pins reloaded");
      }
      s_spot.OnMouse(WM_RBUTTONUP, cx, cy, 0);
      bool checked = MenuOpen() && s_menu.items.size() == 3 && s_menu.items[2].checked;
      Check(checked, "apps.keep_in_dock_shows_checked_when_pinned");
      if (checked) s_menu.items[2].action();
      CloseMenu();
      Check(s_pins.size() == pins0 && PinIndex(PinForEntry(*e)) < 0, "apps.keep_in_dock_again_removes");

      // Drag the same tile onto the Dock between its 3rd and 4th icons: the gap opens there and the app lands there.
      s_dock.mouseX = -1; s_dock.dropAt = -1; s_dock.Rebuild(); s_dock.Compute();
      float dropX = (s_dock.slots[2].cx + s_dock.slots[3].cx) / 2, dropY = s_dock.y + s_dock.h - 30;
      float before4 = s_dock.slots[3].cx;
      s_spot.OnMouse(WM_LBUTTONDOWN, cx, cy, MK_LBUTTON);
      for (int k = 1; k <= 10; k++)
        s_spot.OnMouse(WM_MOUSEMOVE, cx + (dropX - s_spot.x - cx) * k / 10, cy + (dropY - s_spot.y - cy) * k / 10, MK_LBUTTON);
      bool gap = s_spot.dragging && s_ghost.visible && s_dock.dropAt == 3;
      float sm = s_dock.mouseX; s_dock.mouseX = -1; s_dock.Compute();
      float shift = s_dock.slots[3].cx - before4;
      s_dock.mouseX = sm;
      Check(gap && std::abs(shift - (s_dock.BASE + s_dock.GAP) / 2) < 1, "apps.drag_over_dock_opens_gap",
            L"dropAt=" + std::to_wstring(s_dock.dropAt) + L" ghost=" + std::to_wstring(s_ghost.visible) + L" 4th icon moved " + std::to_wstring(shift));
      s_spot.OnMouse(WM_LBUTTONUP, dropX - s_spot.x, dropY - s_spot.y, 0);
      Check(s_pins.size() == pins0 + 1 && PinIndex(PinForEntry(*e)) == 3 && !s_ghost.visible && s_dock.dropAt < 0 && !s_spot.dragging,
            "apps.drop_on_dock_pins_at_gap", L"index " + std::to_wstring(PinIndex(PinForEntry(*e))));
      // A drag released away from the Dock pins nothing and launches nothing.
      bool launched = false; auto act = e->act; e->act = [&launched] { launched = true; };
      size_t n = s_pins.size();
      s_spot.OnMouse(WM_LBUTTONDOWN, cx, cy, MK_LBUTTON);
      s_spot.OnMouse(WM_MOUSEMOVE, cx + 200, cy + 40, MK_LBUTTON);
      s_spot.OnMouse(WM_LBUTTONUP, cx + 200, cy + 40, 0);
      Check(s_pins.size() == n && !launched && !s_ghost.visible, "apps.drag_released_elsewhere_does_nothing");
      e->act = act;
    }
    s_spot.apps = false; s_spot.grid.clear();
    DeleteFileW(PinFile().c_str());
    RemoveDirectoryW((appdata + L"\\LarpOS").c_str()); RemoveDirectoryW(appdata.c_str());
    SetEnvironmentVariableW(L"APPDATA", realAppdata);
  }

  // Dock window previews: the panel sits centred over the hovered icon, clear of the magnified icons, and stays on screen.
  {
    LoadPins(); s_dock.Rebuild(); s_dock.mouseX = -1; s_dock.Compute();
    float ax = s_dock.x + s_dock.slots[2].cx;
    s_preview.Demo(ax, {L"One", L"Two", L"Three"});
    float wantW = 3 * s_preview.CW + 2 * s_preview.CG + 2 * s_preview.P + 2 * s_preview.M;
    float panelBottom = s_preview.y + s_preview.h - s_preview.M;
    Check(std::abs(s_preview.w - wantW) < 0.5f && std::abs(s_preview.x + s_preview.w / 2 - ax) < 1 &&
          std::abs(panelBottom - (DockPillTop() - 30)) < 0.5f &&
          panelBottom < s_dock.y + s_dock.h - 6 - s_dock.PAD - 1 - s_dock.BASE * s_dock.MAG - 4,  // top of a fully magnified icon
          "dock.preview_panel_above_icon", L"w " + std::to_wstring(s_preview.w) + L" bottom " + std::to_wstring(panelBottom));
    s_preview.Demo(4, {L"One", L"Two", L"Three", L"Four"});
    Check(s_preview.x + s_preview.M >= 12 - 0.5f, "dock.preview_panel_stays_on_screen", L"x " + std::to_wstring(s_preview.x));
    s_preview.cards.clear(); s_preview.demo = false;
    // The first preview waits out a hover delay, and only for a running app (never Trash or a closed app).
    s_dock.tiles[2].running = true;
    int trash = (int)s_dock.tiles.size() - 1, closed = -1;
    for (int i = 3; i < trash; i++) if (s_dock.tiles[i].kind == Dock::AppTile && !s_dock.tiles[i].running) { closed = i; break; }
    s_dock.PreviewHover(2);
    bool waits = s_dock.previewWait == 2 && !s_preview.visible;
    s_dock.PreviewHover(trash);
    bool noTrash = s_dock.previewWait == -1;
    if (closed >= 0) s_dock.PreviewHover(closed);
    Check(waits && noTrash && s_dock.previewWait == -1, "dock.preview_waits_for_hover_on_running_apps");
  }

  // Mission Control layout: windows never overlap, stay inside the area, keep their shape and their left/right and
  // top/bottom order, and a lone window is not blown up past 80%.
  {
    RECT area{48, 72, 1872, 940};
    std::vector<RECT> wins = {{180, 120, 1080, 680}, {520, 200, 1620, 900}, {1250, 90, 1670, 610}, {120, 560, 760, 960},
                              {900, 420, 1720, 980}, {0, 0, 1920, 1080}, {300, 300, 700, 500}};
    bool ok = true; std::wstring why;
    for (size_t n = 1; n <= wins.size(); n++) {
      std::vector<RECT> in(wins.begin(), wins.begin() + n), out = McLayout(in, area, 40, 0.8f);
      for (size_t i = 0; i < n; i++) {
        const RECT& r = out[i];
        if (r.left < area.left || r.top < area.top || r.right > area.right || r.bottom > area.bottom) { ok = false; why = L"outside, n=" + std::to_wstring(n); }
        float a0 = float(in[i].right - in[i].left) / (in[i].bottom - in[i].top), a1 = float(r.right - r.left) / (r.bottom - r.top);
        if (std::abs(a0 - a1) > 0.02f * a0) { ok = false; why = L"aspect, n=" + std::to_wstring(n); }
        for (size_t j = 0; j < i; j++) {
          RECT x; if (IntersectRect(&x, &r, &out[j])) { ok = false; why = L"overlap, n=" + std::to_wstring(n); }
        }
      }
    }
    Check(ok, "missioncontrol.layout_fits_without_overlap", why);
    std::vector<RECT> one = McLayout({{0, 0, 1920, 1080}}, area, 40, 0.8f);
    Check(one[0].right - one[0].left <= 1536 + 1 && (one[0].left + one[0].right) / 2 == (area.left + area.right) / 2,
          "missioncontrol.single_window_capped_and_centred", L"w " + std::to_wstring(one[0].right - one[0].left));
    std::vector<RECT> pair = McLayout({{1000, 100, 1800, 700}, {50, 120, 850, 720}}, area, 40, 0.8f);
    std::vector<RECT> stack = McLayout({{100, 600, 1700, 1000}, {120, 50, 1720, 450}}, area, 40, 0.8f);
    Check(pair[1].right <= pair[0].left && stack[1].bottom <= stack[0].top, "missioncontrol.layout_keeps_window_order");
  }

  // Notification Center widgets: a removed widget stays removed after a restart, and adding it back clears the file.
  {
    wchar_t tmp[MAX_PATH]; GetTempPathW(MAX_PATH, tmp);
    std::wstring appdata = std::wstring(tmp) + L"larpos-unit-appdata";
    wchar_t realAppdata[MAX_PATH]; GetEnvironmentVariableW(L"APPDATA", realAppdata, MAX_PATH);
    CreateDirectoryW(appdata.c_str(), nullptr);
    SetEnvironmentVariableW(L"APPDATA", appdata.c_str());
    g_snapshot = false;
    NotificationCenter a;
    DeleteFileW(a.WidgetFile().c_str());
    a.LoadWidgets();
    a.SetWidget(1, false);  // Remove Widget on Calendar
    NotificationCenter b; b.LoadWidgets();
    bool kept = b.hiddenW[1] && !b.hiddenW[0] && !b.hiddenW[2] && !b.hiddenW[3];
    b.SetWidget(1, true);   // Edit Widgets > Calendar on
    NotificationCenter c; c.LoadWidgets();
    bool back = !c.hiddenW[1];
    g_snapshot = true;
    DeleteFileW(a.WidgetFile().c_str());
    RemoveDirectoryW((appdata + L"\\LarpOS").c_str()); RemoveDirectoryW(appdata.c_str());
    SetEnvironmentVariableW(L"APPDATA", realAppdata);
    Check(kept && back, "nc.widget_removal_persists", L"kept " + std::to_wstring(kept) + L" back " + std::to_wstring(back));
  }

  // Wallpaper reload, as when a slideshow rewrites TranscodedWallpaper in place: a half-written file keeps the old
  // picture and asks for a retry; the finished file then replaces it.
  {
    wchar_t tmp[MAX_PATH]; GetTempPathW(MAX_PATH, tmp);
    std::wstring file = std::wstring(tmp) + L"larpos-unit-wallpaper.bmp";
    auto bmp = [](uint8_t v) {  // 8x8 24-bit grey BMP
      std::vector<uint8_t> b(54 + 8 * 8 * 3, v);
      uint32_t hdr[] = {uint32_t(b.size()), 0, 54, 40, 8, 8, 0x00180001u, 0, 8 * 8 * 3, 2835, 2835, 0, 0};
      b[0] = 'B'; b[1] = 'M'; memcpy(&b[2], hdr, sizeof hdr);
      return b;
    };
    auto put = [&](const std::vector<uint8_t>& b, size_t n) {
      HANDLE f = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
      DWORD wr = 0; WriteFile(f, b.data(), DWORD(n), &wr, nullptr); CloseHandle(f);
    };
    std::wstring saved = g_wallpaperFile;
    g_wallpaperFile = file;
    put(bmp(0), bmp(0).size());
    bool first = RegenerateWallpaper() && WallpaperTopLuma() < 0.05f && !WallpaperRetryNeeded();
    Check(first, "wallpaper.loads_picture", L"luma " + std::to_wstring(WallpaperTopLuma()));
    put(bmp(255), 20);  // Explorer mid-write: header only
    bool partial = !RegenerateWallpaper() && WallpaperTopLuma() < 0.05f && WallpaperRetryNeeded();
    Check(partial, "wallpaper.half_written_keeps_old_picture_and_retries", L"luma " + std::to_wstring(WallpaperTopLuma()));
    put(bmp(255), bmp(255).size());
    bool done = RegenerateWallpaper() && WallpaperTopLuma() > 0.95f && !WallpaperRetryNeeded();
    Check(done, "wallpaper.rewritten_file_reloads", L"luma " + std::to_wstring(WallpaperTopLuma()));
    Check(!RegenerateWallpaper(), "wallpaper.unchanged_file_skips_reload");
    DeleteFileW(file.c_str());
    g_wallpaperFile = saved;
  }

  // Full screen for apps that ignore F11: frame off and over the whole monitor, then back exactly as it was. The test
  // window is fully transparent and click-through, so a run on a machine in use shows nothing and takes no input.
  {
    WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"LarpOSUnitFs";
    RegisterClassW(&wc);
    HWND w = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, L"LarpOSUnitFs", L"fs",
                             WS_OVERLAPPEDWINDOW, 100, 120, 600, 400, nullptr, nullptr, wc.hInstance, nullptr);
    SetLayeredWindowAttributes(w, 0, 0, LWA_ALPHA);
    ShowWindow(w, SW_SHOWNOACTIVATE);
    // This thread pumps no messages; after 5 s of earlier tests Windows calls it hung and SetAppFullScreen skips hung windows.
    for (MSG msg; PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE);) DispatchMessageW(&msg);
    MONITORINFO mi{sizeof(mi)}; GetMonitorInfoW(MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST), &mi);
    auto rectIs = [](HWND h, const RECT& e) { RECT r{}; GetWindowRect(h, &r); return EqualRect(&r, &e) != 0; };
    auto framed = [](HWND h) { return (GetWindowLongPtrW(h, GWL_STYLE) & (WS_CAPTION | WS_THICKFRAME)) == (WS_CAPTION | WS_THICKFRAME); };
    RECT before{}; GetWindowRect(w, &before);
    bool on = !CoversMonitor(w) && SetAppFullScreen(w, true) && AppFullScreen(w) && rectIs(w, mi.rcMonitor) && !framed(w) && CoversMonitor(w);
    Check(on, "fullscreen.any_app_covers_monitor_without_frame");
    Check(!SetAppFullScreen(w, true), "fullscreen.enter_twice_is_a_no_op");
    bool off = SetAppFullScreen(w, false) && !AppFullScreen(w) && framed(w) && rectIs(w, before) && IsWindowVisible(w);
    Check(off, "fullscreen.exit_restores_frame_and_position");
    ShowWindow(w, SW_SHOWMAXIMIZED);
    bool zoomedOn = IsZoomed(w) && SetAppFullScreen(w, true) && !IsZoomed(w) && rectIs(w, mi.rcMonitor);
    bool zoomedOff = SetAppFullScreen(w, false) && IsZoomed(w) && framed(w);
    ShowWindow(w, SW_SHOWNOACTIVATE);
    Check(zoomedOn && zoomedOff && rectIs(w, before), "fullscreen.maximized_window_comes_back_maximized");
    SetAppFullScreen(w, true);
    RestoreAppFullScreens();
    Check(!AppFullScreen(w) && framed(w) && rectIs(w, before), "fullscreen.restore_all_on_quit");
    // The maximize button's full screen (main.cpp MaximizeButtonCheck): frame kept, visible frame on the monitor's edges,
    // and leaving goes back to the old normal size, not to maximized.
    ShowWindow(w, SW_SHOWMAXIMIZED);
    RECT fb{};
    bool maxOn = IsZoomed(w) && SetAppFullScreen(w, true, true) && !IsZoomed(w) && framed(w) && AppFullScreenFramed(w) &&
                 CoversMonitor(w) && SUCCEEDED(DwmGetWindowAttribute(w, DWMWA_EXTENDED_FRAME_BOUNDS, &fb, sizeof(fb)));
    // DWM reports the invisible resize border inside the monitor edges (about +-11 px at 144 DPI), so the
    // extended frame bounds needn't equal rcMonitor exactly — allow that inset (or overhang).
    if (maxOn) {
      // DWM's extended frame bounds are physical pixels, while GetMonitorInfo, GetSystemMetrics and even
      // GetDeviceCaps are virtualized for this DPI-unaware test process — on a scaled display that mismatch
      // fails by ~1000 px. EnumDisplaySettings is documented as not DPI aware: it returns the real device
      // pixels; the scale follows by comparison with the virtualized GetSystemMetrics (primary monitor only,
      // which is all this test uses).
      DEVMODEW dm{sizeof(dm)};
      bool haveDm = EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm) && dm.dmPelsWidth > 0;
      int vw = GetSystemMetrics(SM_CXSCREEN);
      double scale = haveDm && vw > 0 ? double(dm.dmPelsWidth) / vw : 1.0;
      RECT mon{0, 0, haveDm ? (LONG)dm.dmPelsWidth : mi.rcMonitor.right, haveDm ? (LONG)dm.dmPelsHeight : mi.rcMonitor.bottom};
      int border = int((GetSystemMetrics(SM_CXSIZEFRAME) + GetSystemMetrics(SM_CXPADDEDBORDER)) * scale + 0.5);
      maxOn = std::abs(fb.left - mon.left) <= border && std::abs(fb.right - mon.right) <= border &&
              std::abs(fb.top - mon.top) <= border && std::abs(fb.bottom - mon.bottom) <= border;
    }
    Check(maxOn, "fullscreen.maximize_button_keeps_frame_over_monitor",
          L"frame " + std::to_wstring(fb.left) + L"," + std::to_wstring(fb.top) + L"," + std::to_wstring(fb.right) + L"," + std::to_wstring(fb.bottom));
    bool maxOff = SetAppFullScreen(w, false) && !AppFullScreen(w) && !IsZoomed(w) && framed(w) && rectIs(w, before);
    Check(maxOff, "fullscreen.maximize_button_leaves_to_normal_size");
    DestroyWindow(w);
  }

  // ---- Genie minimize (genie.cpp mesh, shell.cpp Dock target) ----
  {
    RectF win = RF(300, 120, 1100, 720), icon = RF(1400, 1000, 1450, 1050);
    bool start = true, end = true, folds = false, narrows = true;
    for (int i = 0; i <= 20; i++) {
      float v = i / 20.f;
      GenieRow a = GenieMesh(win, icon, 0, v), b = GenieMesh(win, icon, 1, v);
      start = start && std::abs(a.y - (win.top + v * 600)) < 0.01f && std::abs(a.l - win.left) < 0.01f && std::abs(a.r - win.right) < 0.01f;
      end = end && b.y >= icon.top - 0.01f && b.y <= icon.bottom + 0.01f && std::abs(b.l - icon.left) < 0.01f && std::abs(b.r - icon.right) < 0.01f;
    }
    Check(start, "genie.starts_as_the_window");
    Check(end, "genie.ends_inside_the_icon");
    // Mid-way: rows stay in order top to bottom (the picture never folds over itself) and get narrower going down.
    for (float p : {0.2f, 0.4f, 0.6f, 0.8f}) {
      GenieRow prev = GenieMesh(win, icon, p, 0);
      for (int i = 1; i <= 40; i++) {
        GenieRow r = GenieMesh(win, icon, p, i / 40.f);
        folds = folds || r.y < prev.y - 0.01f;
        narrows = narrows && r.r - r.l <= prev.r - prev.l + 0.01f;
        prev = r;
      }
    }
    Check(!folds && narrows, "genie.funnel_keeps_rows_in_order_and_narrows");
    // 20 strips (DWM's budget): boundaries run 0..1 in order, even while nothing bends, and pack where the sides bend.
    float vs[21], flat[21];
    GenieStrips(win, icon, 0.5f, 20, vs);
    GenieStrips(win, icon, 0, 20, flat);
    bool ordered = vs[0] == 0 && vs[20] == 1 && std::abs(flat[10] - 0.5f) < 0.02f;
    float maxStep = 0, uniStep = 0;
    for (int i = 0; i < 20; i++) {
      ordered = ordered && vs[i + 1] >= vs[i];
      GenieRow m0 = GenieMesh(win, icon, 0.5f, (vs[i] + vs[i + 1]) / 2), m1 = GenieMesh(win, icon, 0.5f, i < 19 ? (vs[i + 1] + vs[i + 2]) / 2 : 1);
      GenieRow u0 = GenieMesh(win, icon, 0.5f, (i + 0.5f) / 20), u1 = GenieMesh(win, icon, 0.5f, i < 19 ? (i + 1.5f) / 20 : 1);
      maxStep = std::max(maxStep, std::abs(m1.l - m0.l));
      uniStep = std::max(uniStep, std::abs(u1.l - u0.l));
    }
    Check(ordered && maxStep < uniStep, "genie.strips_pack_where_sides_bend",
          L"largest side step " + std::to_wstring(maxStep) + L" px vs " + std::to_wstring(uniStep) + L" with even strips");
    GenieRow top = GenieMesh(win, icon, 0.45f, 0), bot = GenieMesh(win, icon, 0.45f, 1);
    Check(bot.y - win.bottom > 2 * (top.y - win.top) && top.r - top.l > bot.r - bot.l,
          "genie.bottom_leads_into_the_icon", L"top moved " + std::to_wstring(top.y - win.top) + L", bottom " + std::to_wstring(bot.y - win.bottom));

    // Dock on the display above (HP over the laptop): a laptop window funnels up into the icon, top row first.
    {
      RectF uw = RF(300, 200, 1100, 800), ui = RF(1400, -90, 1450, -40);
      bool ustart = true, uend = true, ufolds = false, uwidens = true;
      for (int i = 0; i <= 20; i++) {
        float v = i / 20.f;
        GenieRow a = GenieMesh(uw, ui, 0, v), b = GenieMesh(uw, ui, 1, v);
        ustart = ustart && std::abs(a.y - (uw.top + v * 600)) < 0.01f && std::abs(a.l - uw.left) < 0.01f && std::abs(a.r - uw.right) < 0.01f;
        uend = uend && b.y >= ui.top - 0.01f && b.y <= ui.bottom + 0.01f && std::abs(b.l - ui.left) < 0.01f && std::abs(b.r - ui.right) < 0.01f;
      }
      for (float p : {0.2f, 0.4f, 0.6f, 0.8f}) {
        GenieRow prev = GenieMesh(uw, ui, p, 0);
        for (int i = 1; i <= 40; i++) {
          GenieRow r = GenieMesh(uw, ui, p, i / 40.f);
          ufolds = ufolds || r.y < prev.y - 0.01f;
          uwidens = uwidens && r.r - r.l >= prev.r - prev.l - 0.01f;
          prev = r;
        }
      }
      Check(ustart && uend, "genie.up_starts_as_the_window_and_ends_in_the_icon");
      Check(!ufolds && uwidens, "genie.up_funnel_keeps_rows_in_order_and_narrows_upward");
      GenieRow ut = GenieMesh(uw, ui, 0.45f, 0), ub = GenieMesh(uw, ui, 0.45f, 1);
      Check(uw.top - ut.y > 2 * (uw.bottom - ub.y) && ub.r - ub.l > ut.r - ut.l, "genie.up_top_leads_into_the_icon",
            L"top moved " + std::to_wstring(uw.top - ut.y) + L", bottom " + std::to_wstring(uw.bottom - ub.y));
      float uv[21];
      GenieStrips(uw, ui, 0.5f, 20, uv);
      bool uord = uv[0] == 0 && uv[20] == 1;
      for (int i = 0; i < 20; i++) uord = uord && uv[i + 1] >= uv[i];
      Check(uord, "genie.up_strips_in_order");
    }

    // A window goes into its own app's icon; one whose app has no tile goes to the Trash end, as on macOS.
    s_dock.w = 1920; s_dock.h = s_dock.H(); s_dock.x = 0; s_dock.y = 1080 - s_dock.h; s_dock.mouseX = -1; s_dock.dropAt = -1;
    wchar_t me[MAX_PATH]; GetModuleFileNameW(nullptr, me, MAX_PATH);
    s_others.push_back({me, L"unit"});
    s_dock.Rebuild(); s_dock.Compute();
    HWND w = CreateWindowExW(WS_EX_NOACTIVATE, L"STATIC", L"genie test", WS_POPUP | WS_VISIBLE, -4000, -4000, 300, 200, nullptr, nullptr, nullptr, nullptr);
    int mine = -1, trash = -1;
    for (int i = 0; i < (int)s_dock.tiles.size(); i++) {
      if (s_dock.tiles[i].kind == Dock::TrashTile) trash = i;
      if (s_dock.tiles[i].kind == Dock::AppTile && !_wcsicmp(s_dock.tiles[i].exe.c_str(), me)) mine = i;
    }
    auto centreOf = [](int i) { return s_dock.x + s_dock.slots[i].cx; };
    RECT r{};
    bool own = mine >= 0 && DockIconRectFor(w, &r) && std::abs((r.left + r.right) / 2.f - centreOf(mine)) < 1.5f &&
               r.bottom <= 1080 && r.bottom > 1080 - s_dock.ReservedH() && r.right - r.left > 40;
    Check(own, "dock.genie_targets_the_apps_icon", L"tile " + std::to_wstring(mine) + L" rect " + std::to_wstring(r.left) + L"," + std::to_wstring(r.top) + L"," + std::to_wstring(r.right) + L"," + std::to_wstring(r.bottom));
    s_others.pop_back();
    s_dock.Rebuild(); s_dock.Compute();
    trash = -1;
    for (int i = 0; i < (int)s_dock.tiles.size(); i++) if (s_dock.tiles[i].kind == Dock::TrashTile) trash = i;
    bool toTrash = trash >= 0 && DockIconRectFor(w, &r) && std::abs((r.left + r.right) / 2.f - centreOf(trash)) < 1.5f;
    Check(toTrash, "dock.genie_without_a_tile_goes_to_trash_end");
    DestroyWindow(w);
  }

  // ---- The Dock follows the pointer (main.cpp DockFollowPoll, rules in dockpush.h) ----
  {
    DockPush d;  // laptop: free bottom edge, rest on the last row
    bool early = d.Poll(0, false, false, 1000) || d.Poll(0, false, false, 1200);
    bool fired = d.Poll(0, false, false, 1260);
    bool once = !d.Poll(0, false, false, 1400);
    Check(!early && fired && once, "dockfollow.free_edge_rest_summons_once");
    d.Reset();
    bool lifted = d.Poll(0, false, false, 1000) || d.Poll(2, false, false, 1200) || d.Poll(0, false, false, 1300);
    Check(!lifted && d.Poll(0, false, false, 1560), "dockfollow.free_edge_leaving_the_row_restarts_the_wait");
    d.Reset();
    Check(!d.Poll(0, false, true, 1000) && !d.Poll(0, false, true, 2000), "dockfollow.never_while_a_button_is_down");
    d.Reset();  // HP: shared bottom edge
    bool held = d.Cross(10, 1000) && d.Cross(10, 1050);
    bool stillPushing = d.Poll(0, true, false, 1200);
    bool summon = d.Poll(0, true, false, 1310);
    Check(held && !stillPushing && summon && !d.Cross(5, 1350), "dockfollow.shared_edge_push_then_stop_summons");
    d.Reset();
    bool travel = d.Cross(30, 1000) && !d.Cross(30, 1020);
    Check(travel && !d.Poll(0, true, false, 1500), "dockfollow.shared_edge_long_push_crosses_without_summoning");
    d.Reset();
    Check(!d.Cross(60, 1000), "dockfollow.shared_edge_fast_flick_crosses");
    d.Reset();
    d.Cross(30, 1000);
    Check(d.Cross(30, 1000 + DockPush::kForget + 1), "dockfollow.shared_edge_old_push_is_forgotten");
    d.Reset();
    Check(!d.Poll(0, true, false, 5000), "dockfollow.shared_edge_needs_a_push");
    d.Reset();
    d.Cross(10, 1000);
    Check(!d.Poll(10, true, false, 1300) && d.push == 0, "dockfollow.moving_away_from_the_edge_cancels");
  }

  // ---- Run on Startup (pear menu switch), against a scratch key so the real Run list is never touched ----
  {
    const wchar_t* scratch = L"Software\\LarpOS\\UnitTest";
    const wchar_t *realRun = kRunKey, *realApproved = kStartupApprovedKey;
    kRunKey = L"Software\\LarpOS\\UnitTest\\Run";
    kStartupApprovedKey = L"Software\\LarpOS\\UnitTest\\StartupApproved";
    RegDeleteTreeW(HKEY_CURRENT_USER, scratch);
    auto runValue = [] {
      wchar_t v[1024] = L""; DWORD cb = sizeof v;
      return RegGetValueW(HKEY_CURRENT_USER, kRunKey, kRunValue, RRF_RT_REG_SZ, nullptr, v, &cb) == ERROR_SUCCESS ? std::wstring(v) : L"";
    };
    auto approvedSet = [] { return RegGetValueW(HKEY_CURRENT_USER, kStartupApprovedKey, kRunValue, RRF_RT_REG_BINARY, nullptr, nullptr, nullptr) == ERROR_SUCCESS; };
    wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring want = L"\"" + std::wstring(exe) + L"\"";
    Check(!RunAtStartup(), "startup.off_without_run_value");
    Check(SetRunAtStartup(true) && RunAtStartup() && runValue() == want, "startup.on_writes_quoted_exe", runValue());
    BYTE mark[12] = {3};  // what Settings > Apps > Startup and Task Manager write to turn an entry off
    RegSetKeyValueW(HKEY_CURRENT_USER, kStartupApprovedKey, kRunValue, REG_BINARY, mark, sizeof mark);
    Check(!RunAtStartup(), "startup.disabled_in_settings_shows_off");
    Check(SetRunAtStartup(true) && RunAtStartup() && !approvedSet(), "startup.switch_on_clears_settings_disable");
    mark[0] = 2;  // Settings' "on" mark
    RegSetKeyValueW(HKEY_CURRENT_USER, kStartupApprovedKey, kRunValue, REG_BINARY, mark, sizeof mark);
    Check(RunAtStartup(), "startup.enabled_mark_shows_on");
    Check(SetRunAtStartup(false) && !RunAtStartup() && runValue().empty() && !approvedSet(), "startup.off_removes_both_values");
    std::wstring stale = L"\"C:\\Users\\thchang\\iPear\\no-such-dir\\LarpOS.exe\"";
    RegSetKeyValueW(HKEY_CURRENT_USER, kRunKey, kRunValue, REG_SZ, stale.c_str(), DWORD((stale.size() + 1) * sizeof(wchar_t)));
    RepairRunAtStartup();
    Check(runValue() == want, "startup.repair_repoints_missing_exe", runValue());
    RepairRunAtStartup();
    Check(runValue() == want, "startup.repair_leaves_good_path");
    RegDeleteTreeW(HKEY_CURRENT_USER, scratch);
    kRunKey = realRun; kStartupApprovedKey = realApproved;
  }

  // ---- Control Center: sound output list and Playing From ----
  {
    auto outs = AudioOutputs();
    int defs = 0; std::wstring def, names;
    for (auto& o : outs) { if (o.isDefault) { defs++; def = o.id; } names += o.name + L"; "; }
    Check(!outs.empty() && defs == 1, "sound.outputs_list_has_one_default", names);
    // Re-selecting the current default goes through IPolicyConfig without moving anyone's audio.
    Check(!def.empty() && AudioSetOutput(def), "sound.set_output_policyconfig_works");
    Check([&] { for (auto& o : AudioOutputs()) if (o.isDefault) return o.id == def; return false; }(), "sound.default_unchanged_after_reselect");

    auto waitGen = [](unsigned g) { for (int i = 0; i < 100 && MediaGeneration() == g; i++) Sleep(50); };
    unsigned g = MediaGeneration();
    MediaRefresh(); waitGen(g);
    auto src = MediaSources();
    std::wstring list;
    for (auto& s : src) list += s.app + L" (" + s.id + L"); ";
    bool unique = true;
    for (size_t i = 0; i < src.size(); i++) for (size_t j = i + 1; j < src.size(); j++) unique &= src[i].id != src[j].id;
    Check(unique, "media.sources_one_row_per_app", list.empty() ? L"no sessions" : list);
    if (src.size() >= 2) {
      std::wstring cur = MediaState().source, other;
      for (auto& s : src) if (s.id != cur) { other = s.id; break; }
      g = MediaGeneration(); MediaPick(other); waitGen(g);
      Check(MediaState().source == other, "media.pick_drives_chosen_app", MediaState().source + L" vs " + other);
      g = MediaGeneration(); MediaPick(L""); waitGen(g);
      Check(MediaState().source == cur, "media.empty_pick_follows_windows", MediaState().source);
    } else wprintf(L"SKIP  media.pick_* (needs two apps with media sessions, found %d)\n", (int)src.size());
    g = MediaGeneration(); MediaPick(L"NoSuchApp!Gone"); waitGen(g);
    Check(MediaState().source != L"NoSuchApp!Gone", "media.closed_pick_falls_back");
  }

  // ---- Bluetooth device kinds (BtClassify): Class of Device / LE Appearance values as Windows reports them ----
  {
    struct { const wchar_t* name; int maj, min, app, pid; bool audio; BtKind want; const char* tag; } kinds[] = {
        {L"R3 Mouse", -1, -1, 962, 0, false, BtKind::Mouse, "bt.kind.le_mouse_appearance"},
        {L"Logi M650 L", -1, -1, 962, 0, false, BtKind::Mouse, "bt.kind.le_mouse_unhelpful_name"},
        {L"Lenovo Go WL ANC Headset", 4, 6, -1, 0, true, BtKind::Headphones, "bt.kind.cod_headphones"},
        {L"Ken\u2019s AirPods Pro", 4, 6, -1, 0, true, BtKind::AirPodsPro, "bt.kind.airpods_pro_by_name"},
        {L"Theo's buds", 4, 6, -1, 0x2014, true, BtKind::AirPodsPro, "bt.kind.renamed_airpods_pro_by_pid"},
        {L"AirPods Max", 4, 6, -1, 0, true, BtKind::AirPodsMax, "bt.kind.airpods_max"},
        {L"AirPods", 4, 6, -1, 0, true, BtKind::AirPods, "bt.kind.airpods"},
        {L"onn. Party Speaker L", 4, 7, -1, 0, true, BtKind::Speaker, "bt.kind.cod_portable_audio_speaker"},
        {L"Yeti", 4, 4, -1, 0, true, BtKind::Microphone, "bt.kind.cod_microphone"},
        {L"Mic", -1, -1, 0x0881, 0, true, BtKind::Microphone, "bt.kind.le_microphone"},
        {L"Magic Keyboard", 5, 0x10, -1, 0, false, BtKind::Keyboard, "bt.kind.cod_keyboard"},
        {L"Magic Trackpad", 5, 0x20, -1, 0, false, BtKind::Trackpad, "bt.kind.trackpad_by_name"},
        {L"Xbox Wireless Controller", 5, 0x02, -1, 0, false, BtKind::Gamepad, "bt.kind.cod_gamepad"},
        {L"Theo's iPhone", 2, 3, -1, 0, false, BtKind::Phone, "bt.kind.cod_phone"},
        {L"Pixel 9", -1, -1, 0x0040, 0, false, BtKind::Phone, "bt.kind.le_phone"},
        {L"Galaxy Buds2", -1, -1, 0x0941, 0, true, BtKind::Earbuds, "bt.kind.le_earbud"},
        {L"Microsoft Wireless Display Adapter", -1, -1, -1, 0, false, BtKind::Other, "bt.kind.microsoft_is_not_a_mic"},
        {L"Sony WH-1000XM5", -1, -1, -1, 0, true, BtKind::Headphones, "bt.kind.audio_fallback"},
    };
    for (auto& k : kinds) {
      BtKind got = BtClassify(k.name, k.maj, k.min, k.app, k.pid, k.audio);
      Check(got == k.want, k.tag, std::wstring(k.name) + L" -> " + std::to_wstring((int)got));
    }
  }

  // ---- Shadow margins pass the mouse through (GitHub #10): body = HTCLIENT, margin = HTTRANSPARENT ----
  {
    auto hit = [](Surface& s, float mx, float my) { return s.OnNcHit(mx, my); };
    s_cc.w = 330 + s_cc.M * 2; s_cc.h = 500;
    Check(hit(s_cc, s_cc.M + 20, s_cc.M + 20) == HTCLIENT, "hit.cc_body");
    Check(hit(s_cc, 4, 100) == HTTRANSPARENT && hit(s_cc, 100, s_cc.h - 4) == HTTRANSPARENT, "hit.cc_shadow_margin");
    s_nc.w = s_nc.CW + s_nc.M * 2; s_nc.h = 1040; s_nc.contentBottom = 600;
    Check(hit(s_nc, s_nc.M + 40, 300) == HTCLIENT, "hit.nc_widgets");
    Check(hit(s_nc, s_nc.M + 2, s_nc.M - 8) == HTCLIENT, "hit.nc_close_dot_corner");
    Check(hit(s_nc, s_nc.M + 40, 900) == HTTRANSPARENT, "hit.nc_below_last_widget");
    s_nc.contentBottom = 0;
    Check(hit(s_nc, s_nc.M + 40, 900) == HTCLIENT, "hit.nc_unpainted_keeps_window");
    s_banner.w = 360 + s_banner.M * 2; s_banner.h = 80 + s_banner.M * 2;
    Check(hit(s_banner, s_banner.M + 50, s_banner.M + 30) == HTCLIENT && hit(s_banner, s_banner.M - 6, s_banner.M - 6) == HTCLIENT, "hit.banner_card_and_dot");
    Check(hit(s_banner, s_banner.w - 4, s_banner.h - 4) == HTTRANSPARENT, "hit.banner_shadow");
    s_spot.w = s_spot.BW + s_spot.M * 2; s_spot.h = s_spot.WH; s_spot.q.clear(); s_spot.res.clear(); s_spot.apps = false; s_spot.hasCalc = false;
    Check(hit(s_spot, s_spot.M + 100, s_spot.M + 20) == HTCLIENT, "hit.spotlight_bar");
    Check(hit(s_spot, s_spot.M + 100, s_spot.PT() + 40) == HTTRANSPARENT, "hit.spotlight_empty_below_bar");
    s_spot.apps = true;
    Check(hit(s_spot, s_spot.M + 100, s_spot.PT() + 40) == HTCLIENT, "hit.spotlight_apps_panel");
    s_spot.apps = false;
    s_preview.w = 400; s_preview.h = 220;
    Check(hit(s_preview, 200, 100) == HTCLIENT && hit(s_preview, 200, 212) == HTTRANSPARENT, "hit.preview_panel_vs_shadow");
  }

  // ---- Jumbo-list icons that are a small picture in a 256 px canvas fall back to 48 px (GitHub #11) ----
  {
    auto cornerOnly = [](HICON hi) {
      ICONINFO ii{}; BITMAP bm{};
      if (!GetIconInfo(hi, &ii)) return false;
      bool corner = false;
      if (GetObject(ii.hbmColor, sizeof(bm), &bm) && bm.bmWidth >= 96) {
        BITMAPINFO bi{}; bi.bmiHeader = {sizeof(BITMAPINFOHEADER), bm.bmWidth, -bm.bmHeight, 1, 32, BI_RGB};
        std::vector<DWORD> px(size_t(bm.bmWidth) * bm.bmHeight);
        HDC dc = GetDC(nullptr); GetDIBits(dc, ii.hbmColor, 0, bm.bmHeight, px.data(), &bi, DIB_RGB_COLORS); ReleaseDC(nullptr, dc);
        corner = true;
        for (int y = 0; y < bm.bmHeight && corner; y++)
          for (int x = y < 48 ? 48 : 0; x < bm.bmWidth; x++) if (px[size_t(y) * bm.bmWidth + x]) { corner = false; break; }
      }
      DeleteObject(ii.hbmColor); DeleteObject(ii.hbmMask);
      return corner;
    };
    int total = 0, cornered = 0, bad = 0;
    std::wstring badName;
    for (KNOWNFOLDERID id : {FOLDERID_CommonPrograms, FOLDERID_Programs}) {
      PWSTR root = nullptr;
      if (FAILED(SHGetKnownFolderPath(id, 0, nullptr, &root))) continue;
      std::error_code ec;
      for (auto it = std::filesystem::recursive_directory_iterator(root, ec); !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
        if (it->path().extension() != L".lnk") continue;
        SHFILEINFOW fi{};
        if (!SHGetFileInfoW(it->path().c_str(), 0, &fi, sizeof(fi), SHGFI_SYSICONINDEX)) continue;
        total++;
        IImageList* il = nullptr; HICON raw = nullptr;
        if (SUCCEEDED(SHGetImageList(SHIL_JUMBO, IID_IImageList, (void**)&il))) { il->GetIcon(fi.iIcon, ILD_TRANSPARENT, &raw); il->Release(); }
        if (raw) { cornered += cornerOnly(raw); DestroyIcon(raw); }
        if (HICON hi = SysIconLarge(fi.iIcon)) { if (cornerOnly(hi)) { bad++; badName = it->path().filename(); } DestroyIcon(hi); }
      }
      CoTaskMemFree(root);
    }
    Check(total > 0 && bad == 0, "icons.jumbo_never_corner_only",
          std::to_wstring(total) + L" shortcuts, " + std::to_wstring(cornered) + L" corner-only in the jumbo list" + (bad ? L", still small: " + badName : L""));
  }

  // ---- External monitor brightness over DDC/CI (GitHub #9): LarpOS's worker writes, the monitor itself confirms ----
  {
    // Level of the first DDC/CI monitor read straight from the monitor through dxva2, independent of syscontrols.cpp.
    auto monitorLevel = [] {
      int level = -1;
      EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR m, HDC, LPRECT, LPARAM lp) -> BOOL {
        int& out = *(int*)lp;
        DWORD n = 0;
        if (out >= 0 || !GetNumberOfPhysicalMonitorsFromHMONITOR(m, &n) || !n) return TRUE;
        std::vector<PHYSICAL_MONITOR> pm(n);
        if (!GetPhysicalMonitorsFromHMONITOR(m, n, pm.data())) return TRUE;
        for (auto& p : pm) {
          DWORD lo = 0, cur = 0, hi = 0;
          if (out < 0 && GetMonitorBrightness(p.hPhysicalMonitor, &lo, &cur, &hi) && hi > lo) out = int((cur - lo) * 100 / (hi - lo));
        }
        DestroyPhysicalMonitors(n, pm.data());
        return TRUE;
      }, (LPARAM)&level);
      return level;
    };
    BrightnessRefresh();
    std::vector<std::pair<std::wstring, int>> ext;
    for (int i = 0; i < 40 && (ext = ExternalDisplays()).empty(); i++) Sleep(100);
    if (ext.empty()) wprintf(L"SKIP  ddc.* (no DDC/CI monitor beside a built-in panel)\n");
    else {
      int l0 = ext[0].second, target = l0 > 50 ? l0 - 10 : l0 + 10, got = -1, back = -1;
      ULONGLONG t0 = GetTickCount64();
      ExternalBrightnessSet(0, target);
      for (int i = 0; i < 40 && (got = monitorLevel()) != target; i++) Sleep(100);
      ULONGLONG ms = GetTickCount64() - t0;
      ExternalBrightnessSet(0, l0);
      for (int i = 0; i < 40 && (back = monitorLevel()) != l0; i++) Sleep(100);
      Check(got == target, "ddc.external_slider_sets_monitor",
            ext[0].first + L": " + std::to_wstring(l0) + L"% -> " + std::to_wstring(got) + L"% (wanted " + std::to_wstring(target) + L"%) in " + std::to_wstring(ms) + L" ms");
      Check(back == l0, "ddc.external_level_restored", std::to_wstring(back) + L"%");
      BrightnessRefresh();
      for (int i = 0; i < 20; i++) { ext = ExternalDisplays(); if (!ext.empty() && ext[0].second == l0) break; Sleep(100); }
      Check(!ext.empty() && ext[0].second == l0, "ddc.rescan_reads_monitor_level", ext.empty() ? L"monitor gone" : std::to_wstring(ext[0].second) + L"%");
    }
  }

  // ---- Desktop icons (#3) and drag and drop (#5) ----
  {
    RectF a = RF(0, 24, 1600, 900);
    RectF c00 = DeskCell(a, 0, 0), c01 = DeskCell(a, 0, 1), c10 = DeskCell(a, 1, 0);
    Check(c00.right > 1580 && c00.top < 40 && c01.top > c00.top && c01.left == c00.left && c10.right <= c00.left + 0.5f,
          "desktop.grid_fills_down_from_top_right");
    Check(DeskRowsIn(a) == 8, "desktop.rows_fit_work_area", std::to_wstring(DeskRowsIn(a)) + L" rows");
    DeskIcons d; d.fake = true; d.persist = false;
    d.items = d.Scan();  // Projects, Q4 Roadmap.pdf, Screenshot..., Budget.xlsx, Notes.txt
    d.saved[DeskIcons::Key(d.items[3].path)] = POINT{2, 4};
    d.Place();
    Check(d.items[3].col == 2 && d.items[3].row == 4, "desktop.saved_slot_kept");
    Check(d.items[0].col == 0 && d.items[0].row == 0 && d.items[1].row == 1 && d.items[4].col == 0 && d.items[4].row == 3,
          "desktop.new_items_take_next_free_slots");
    d.MoveTo(4, POINT{0, 0});  // Projects sits there: Notes goes to the nearest free slot
    Check(d.items[4].col == 1 && d.items[4].row == 0, "desktop.drop_on_taken_slot_snaps_to_nearest_free", std::to_wstring(d.items[4].col) + L"," + std::to_wstring(d.items[4].row));
    d.MoveTo(4, POINT{5, 2});
    Check(d.items[4].col == 5 && d.items[4].row == 2, "desktop.drop_on_free_slot_lands_there");
    d.saved[DeskIcons::Key(d.items[2].path)] = POINT{0, 40};  // below today's grid (Dock took the space)
    d.Place();
    Check(d.items[2].col >= 0 && d.saved[DeskIcons::Key(d.items[2].path)].y == 40, "desktop.offscreen_slot_remembered");
    d.CleanUp(1);
    bool packed = true;
    for (int i = 0; i < (int)d.items.size(); i++) packed &= d.items[i].col == 0 && d.items[i].row == i;
    Check(packed && d.items[0].label == L"Budget.xlsx", "desktop.clean_up_by_name_repacks", d.items[0].label);
    d.sel = 0; d.Step(0, 1);
    Check(d.sel == 1, "desktop.arrow_down_walks_column");
    Check(DeskIconsShownPref(-1, -1) && DeskIconsShownPref(-1, 0) && !DeskIconsShownPref(-1, 1),
          "desktop.hidden_by_default_when_windows_hides_icons");
    Check(DeskIconsShownPref(1, 1) && !DeskIconsShownPref(0, 0), "desktop.own_choice_beats_windows_setting");
    RectF hit = d.IconRect(d.items[0], d.Area());
    float hx = (hit.left + hit.right) / 2, hy = (hit.top + hit.bottom) / 2;
    bool hitShown = d.HitTest(hx, hy) == 0;
    d.SetShown(false);
    Check(hitShown && d.HitTest(hx, hy) == -1 && d.sel == -1 && !d.Drop(hx, hy, nullptr).path.size(),
          "desktop.hidden_icons_take_no_clicks_or_drops");
    d.SetShown(true);
    Check(d.HitTest(hx, hy) == 0 && d.items.size() == 5, "desktop.shown_again_keeps_items_and_slots");
  }
  {
    wchar_t tmp[MAX_PATH]; GetTempPathW(MAX_PATH, tmp);
    std::wstring dd = std::wstring(tmp) + L"larpos-unit-drop";
    CreateDirectoryW(dd.c_str(), nullptr); CreateDirectoryW((dd + L"\\Sub").c_str(), nullptr);
    if (HANDLE fh = CreateFileW((dd + L"\\a.txt").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr); fh != INVALID_HANDLE_VALUE) CloseHandle(fh);
    Finder f; FinderAt(f);
    f.Navigate(dd, false);
    RectF c = f.Content();
    int cols = f.Cols();
    float cellW = (c.right - c.left - 20) / cols;
    DropSpot onFolder = f.DropAt(f.x + c.left + 10 + cellW / 2, f.y + c.top + 6 + 30);
    Check(!f.shown.empty() && f.shown[0].dir && onFolder.path == f.shown[0].path && f.dropHot == 0,
          "finder.drop_on_folder_targets_it", onFolder.path);
    DropSpot onEmpty = f.DropAt(f.x + c.right - 12, f.y + c.bottom - 8);
    Check(onEmpty.path == dd && f.dropHot == -1, "finder.drop_on_empty_targets_open_folder", onEmpty.path);
    DropSpot onFile = f.DropAt(f.x + c.left + 10 + cellW * 1.5f, f.y + c.top + 6 + 30);
    Check(onFile.path == dd && f.dropHot == -1, "finder.drop_on_document_targets_open_folder", onFile.path);
    f.dragPath = f.shown[0].path;
    DropSpot onSelf = f.DropAt(f.x + c.left + 10 + cellW / 2, f.y + c.top + 6 + 30);
    Check(onSelf.path == dd, "finder.drop_on_itself_targets_open_folder", onSelf.path);
    f.dragPath.clear();
    DropSpot outside = f.DropAt(f.x + 2, f.y + 2);
    Check(outside.path.empty() && !outside.recycle, "finder.no_drop_in_shadow_margin");
    DeleteFileW((dd + L"\\a.txt").c_str()); RemoveDirectoryW((dd + L"\\Sub").c_str()); RemoveDirectoryW(dd.c_str());
  }

  // ---- Per-display scale: laptop at 175%, HP above it at 100% (the mixed setup from the #8 test) ----
  {
    float savedScale = G.scale;
    G.scale = 1.75f;
    Surface* probe = &s_about;
    float savedDpi = probe->dpiScale;
    probe->dpiScale = 0;
    bool follows = probe->Sc() == 1.75f;
    probe->dpiScale = 1.f;
    bool own = probe->Sc() == 1.f;
    G.scale = 1.25f;
    Check(follows && own && probe->Sc() == 1.f, "scale.surface_follows_main_unless_set");
    probe->dpiScale = savedDpi;
    G.scale = 1.75f;

    g_inputScale = 0;
    bool inputMain = InputScale() == 1.75f;
    g_inputScale = 1.f;
    Check(inputMain && InputScale() == 1.f, "scale.input_scale_defaults_to_main");
    g_inputScale = 0;

    // Bars: the main one in DIPs at 1.75, the HP's in DIPs at 1.0 at its own place above.
    float bx = s_bar.x, by = s_bar.y, bw = s_bar.w, bd = s_bar.dpiScale;
    ExtraDisplay& e = s_extra[0];
    bool savedUsed = e.used;
    float sx = e.bar.x, sy = e.bar.y, sw = e.bar.w, sd = e.bar.dpiScale;
    s_bar.x = 0; s_bar.y = 0; s_bar.w = 1920 / 1.75f; s_bar.dpiScale = 0;
    e.used = true; e.bar.dpiScale = 1.f; e.bar.x = 3; e.bar.y = -1200; e.bar.w = 1920;
    bool hpBar = InAnyBar(POINT{100, -1190});      // 10 px down the HP's 26 px bar
    bool hpBelow = !InAnyBar(POINT{100, -1160});   // 40 px down: below the HP's bar
    bool mainBar = InAnyBar(POINT{100, 40});       // 26 DIPs at 175% = 45.5 px
    bool mainBelow = !InAnyBar(POINT{100, 50});
    Check(hpBar && hpBelow && mainBar && mainBelow, "scale.menu_bar_hit_uses_each_bars_scale",
          std::to_wstring(hpBar) + std::to_wstring(hpBelow) + std::to_wstring(mainBar) + std::to_wstring(mainBelow));
    e.used = savedUsed; e.bar.x = sx; e.bar.y = sy; e.bar.w = sw; e.bar.dpiScale = sd;
    s_bar.x = bx; s_bar.y = by; s_bar.w = bw; s_bar.dpiScale = bd;

    // A menu opened from a click on a 100% surface lays out at 100%, clamped to the display in those DIPs.
    std::vector<MenuItem> items = {{L"New Folder", L"", nullptr}, {L"Get Info", L"", nullptr}};
    g_inputScale = 1.f;
    ShowMenu(100, 30, items);
    bool at100 = s_menu.dpiScale == 1.f && std::abs(s_menu.x - (100 - s_menu.M)) < 0.01f;
    ShowMenu(1900, 30, items);
    float right100 = s_menu.x + s_menu.w - s_menu.M;  // the main display is 1920 px = 1920 DIPs at 100%
    g_inputScale = 0;
    ShowMenu(1900, 30, items);
    float right175 = s_menu.x + s_menu.w - s_menu.M;   // 1920 px = 1097 DIPs at 175%
    bool mainMenu = s_menu.dpiScale == 0;
    CloseMenu();
    Check(at100 && mainMenu && right100 <= 1920 + 0.5f && right100 > 1900 && right175 <= 1920 / 1.75f + 0.5f,
          "scale.menu_takes_the_clicked_surfaces_scale", std::to_wstring(right100) + L" / " + std::to_wstring(right175));

    // The main display always reports the shell's own scale, so appbars there never disagree with the bar.
    RECT primary{0, 0, 1920, 1080};
    Check(RectScale(RECT{}) == 1.75f && RectScale(primary) == 1.75f, "scale.main_display_reports_shell_scale",
          std::to_wstring(RectScale(primary)));
    G.scale = savedScale;
  }
  wprintf(L"\n%d passed, %d failed\n", s_pass, s_fail);
  return s_fail;
}
