# QA fixes for WacOS Rebuild v1

Six small fixes, verified on a copy of the v1 source (`shots\WacOS-Rebuild-v1-src.zip`): unit tests 25/25 and live tests 35/35 with the fixes, against 20/25 and 34/35 without them.
They are written as find/replace edits so they can be applied on top of the Liquid Glass changes. `tests\unit.cpp` calls `IsQuitTarget` from fix 1, so it builds only once fix 1 is in.

## src/shell.cpp

### 1. Dock "Quit" on Finder closes the desktop and taskbar; "Quit" does nothing for Store apps

Replace the whole `CloseAppWindows` function with:

```cpp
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
```

### 2. Menu actions hit a stale app when WacOS or the desktop is in front

In `ShowMenu`, replace

```cpp
  if (pid != GetCurrentProcessId()) s_lastApp = fg;
```

with

```cpp
  wchar_t cls[32] = L""; GetClassNameW(fg, cls, 32);
  bool shellWnd = !wcscmp(cls, L"Progman") || !wcscmp(cls, L"WorkerW") || !wcscmp(cls, L"Shell_TrayWnd");
  // Clear it when WacOS or the Windows desktop is in front so Close/Quit/Minimize never hit a stale app.
  s_lastApp = pid == GetCurrentProcessId() || shellWnd ? nullptr : fg;
```

### 3. Enter in an empty Spotlight launches Finder

In `Spotlight::Activate`, add as the first line:

```cpp
    if (q.empty()) return;
```

## src/finder.cpp

### 4. Backspace in the search field goes up a folder

In `Finder::OnKey`, add as the first line:

```cpp
    if (searchFocus && m == WM_KEYDOWN && wp == VK_BACK) return;  // the WM_CHAR that follows edits the field
```

### 5. Clicking between the traffic-light dots closes the window

In `Finder::OnMouse`, replace the `if (lh) { int b = int((mx - r.left - 20) / 20); ... }` block with:

```cpp
      if (lh) {
        // Dots are drawn at r.left + 27/47/67, r.top + 27 with radius 6.5; clicks between them do nothing.
        int b = -1;
        for (int k = 0; k < 3; k++) if (std::hypot(mx - (r.left + 27 + k * 20), my - (r.top + 27)) <= 7.5f) b = k;
        if (b == 0) Show(false);
        else if (b == 1) ShowWindow(hwnd, SW_MINIMIZE);
        else if (b == 2) Zoom();
        return;
      }
```

### 6. Arrow keys move the selection off screen

In `Finder::OnKey`, after `if (wp == VK_UP) sel = std::max(0, sel - cols);` and before `Render();`, add:

```cpp
      RectF c = Content();
      float top = (sel / cols) * 98.f, viewH = c.bottom - c.top;
      if (top < scroll) scroll = top;
      else if (top + 6 + 98 > scroll + viewH) scroll = top + 6 + 98 - viewH;
```
