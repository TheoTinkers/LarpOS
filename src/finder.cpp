#include "common.h"
#include <commoncontrols.h>
#include <map>

void DrawTrafficLights(D2DRT* rt, float x0, float y0, bool hover, bool active);

static std::wstring KnownPath(const std::wstring& key) {
  int csidl = key == L"desktop" ? CSIDL_DESKTOPDIRECTORY : key == L"documents" ? CSIDL_PERSONAL
            : key == L"applications" ? CSIDL_COMMON_PROGRAMS : CSIDL_PROFILE;
  if (key == L"downloads") {
    PWSTR p = nullptr; std::wstring r;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, 0, nullptr, &p))) r = p;
    CoTaskMemFree(p);
    return r;
  }
  wchar_t buf[MAX_PATH] = L"";
  SHGetFolderPathW(nullptr, csidl, nullptr, 0, buf);
  return buf;
}

// Explorer-style drive name: "Windows (C:)", or "Local Disk (C:)" when the volume has no label.
static std::wstring DriveName(const std::wstring& root) {
  wchar_t label[MAX_PATH + 1] = L"";
  if (!g_snapshot) GetVolumeInformationW(root.c_str(), label, MAX_PATH + 1, nullptr, nullptr, nullptr, nullptr, 0);
  std::wstring l = label[0] ? label : (GetDriveTypeW(root.c_str()) == DRIVE_REMOVABLE ? L"USB Drive" : L"Local Disk");
  return l + L" (" + root.substr(0, 2) + L")";
}

// macOS list-view formats: "Today at 5:52 PM", "Dec 15, 2026 at 5:52 PM"; sizes in decimal units.
static std::wstring FormatDate(FILETIME ft) {
  if (!ft.dwHighDateTime && !ft.dwLowDateTime) return L"--";
  FILETIME lt; SYSTEMTIME s, now; FileTimeToLocalFileTime(&ft, &lt); FileTimeToSystemTime(&lt, &s); GetLocalTime(&now);
  wchar_t d[64] = L"", t[32] = L"";
  GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, &s, nullptr, t, 32);
  auto day = [](const SYSTEMTIME& x) { FILETIME f; SystemTimeToFileTime(&x, &f); return ((ULONGLONG)f.dwHighDateTime << 32 | f.dwLowDateTime) / 864000000000ull; };
  long long diff = (long long)day(now) - (long long)day(s);
  if (diff == 0) return std::wstring(L"Today at ") + t;
  if (diff == 1) return std::wstring(L"Yesterday at ") + t;
  GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &s, L"MMM d, yyyy", d, 64, nullptr);
  return std::wstring(d) + L" at " + t;
}
static std::wstring FormatSize(ULONGLONG b) {
  wchar_t s[32];
  if (b < 1000) swprintf_s(s, L"%llu bytes", b);
  else if (b < 1000000) swprintf_s(s, L"%.0f KB", b / 1e3);
  else if (b < 1000000000) swprintf_s(s, L"%.1f MB", b / 1e6);
  else swprintf_s(s, L"%.2f GB", b / 1e9);
  return s;
}

// Clipboard in Explorer's format, so copies and pastes work both ways with File Explorer.
static void SetClipboardFiles(HWND h, const std::vector<std::wstring>& files) {
  size_t chars = 1;
  for (auto& f : files) chars += f.size() + 1;
  HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DROPFILES) + chars * sizeof(wchar_t));
  HGLOBAL e = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD));
  if (!g || !e) { if (g) GlobalFree(g); if (e) GlobalFree(e); return; }
  auto* df = (DROPFILES*)GlobalLock(g);
  df->pFiles = sizeof(DROPFILES); df->fWide = TRUE;
  wchar_t* p = (wchar_t*)(df + 1);
  for (auto& f : files) { memcpy(p, f.c_str(), f.size() * sizeof(wchar_t)); p += f.size() + 1; }
  GlobalUnlock(g);
  *(DWORD*)GlobalLock(e) = DROPEFFECT_COPY; GlobalUnlock(e);
  if (!OpenClipboard(h)) { GlobalFree(g); GlobalFree(e); return; }
  EmptyClipboard();
  SetClipboardData(CF_HDROP, g);
  SetClipboardData(RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT), e);
  CloseClipboard();
}

struct FItem { std::wstring name, path; bool dir; FILETIME mtime{}; ULONGLONG size = 0; };

struct Finder : Surface {
  const float M = 26, RAD = 16, SBW = 200, TBH = 52, HDR = 26, RH = 24;
  std::wstring path;
  std::vector<std::wstring> back, fwd;
  std::vector<FItem> items, shown;
  std::wstring filter;
  bool searchFocus = false, active = true, lightsHover = false, zoomed = false, fake = false, list = false;
  float scroll = 0;
  int sel = -1, sideHot = -1, sideSel = 0;
  // Inline rename: index into shown, edited text, caret, and whether the base name is still selected (macOS style).
  int renaming = -1, rcur = 0;
  std::wstring rtext;
  bool rfresh = false;
  RECT restore{};
  struct Side { std::wstring label; wchar_t glyph; std::wstring key; bool header = false; };
  std::vector<Side> side;
  std::map<std::wstring, ID2D1Bitmap*> icons;
  std::map<std::wstring, std::wstring> kinds;
  D2DRT* iconRT = nullptr;

  Finder() {
    sysBackdrop = false;  // its glass floats over its own content
    side = {{L"Favorites", 0, L"", true}, {L"Applications", 0xE71D, L"applications"}, {L"Desktop", 0xE7F4, L"desktop"},
            {L"Documents", 0xE8A5, L"documents"}, {L"Downloads", 0xE896, L"downloads"}, {L"Home", 0xE80F, L"home"},
            {L"Locations", 0, L"", true}};
    if (g_snapshot) side.push_back({L"Local Disk (C:)", 0xEDA2, L"C:\\"});
    else {
      DWORD drives = GetLogicalDrives();
      for (int i = 0; i < 26; i++) if (drives & (1 << i)) {
        std::wstring root = std::wstring(1, wchar_t(L'A' + i)) + L":\\";
        UINT t = GetDriveTypeW(root.c_str());
        if (t == DRIVE_FIXED || t == DRIVE_REMOVABLE) side.push_back({DriveName(root), 0xEDA2, root});
      }
    }
  }
  std::wstring Title() {
    if (path.size() <= 3) return path.size() == 3 ? DriveName(path) : path;
    for (auto& s : side) if (!s.key.empty() && s.key.size() > 3 && KnownPath(s.key) == path) return s.label;
    return path.substr(path.find_last_of(L'\\') + 1);
  }
  std::wstring Join(const std::wstring& n) const { return path + (path.back() == L'\\' ? L"" : L"\\") + n; }
  void Load() {
    items.clear(); sel = -1; scroll = 0; renaming = -1;
    if (fake) {
      FILETIME now; GetSystemTimeAsFileTime(&now);
      for (auto* n : {L"Applications", L"Desktop", L"Documents", L"Downloads", L"Movies", L"Music", L"Pictures", L"Public"}) items.push_back({n, L"", true, now});
      ULONGLONG sz[] = {2400000, 5800000, 3200, 48000};
      int k = 0;
      for (auto* n : {L"Project Plan.pdf", L"Wallpaper.png", L"Notes.txt", L"Budget.xlsx"}) items.push_back({n, L"", false, now, sz[k++]});
    } else {
      WIN32_FIND_DATAW fd;
      HANDLE h = FindFirstFileW((path + (path.back() == L'\\' ? L"*" : L"\\*")).c_str(), &fd);
      if (h != INVALID_HANDLE_VALUE) {
        do {
          std::wstring n = fd.cFileName;
          if (n == L"." || n == L".." || (fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM))) continue;
          if (n == L"desktop.ini") continue;
          items.push_back({n, Join(n), (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0, fd.ftLastWriteTime,
                           (ULONGLONG)fd.nFileSizeHigh << 32 | fd.nFileSizeLow});
        } while (FindNextFileW(h, &fd) && items.size() < 3000);
        FindClose(h);
      }
      std::sort(items.begin(), items.end(), [](const FItem& a, const FItem& b) {
        if (a.dir != b.dir) return a.dir;
        return _wcsicmp(a.name.c_str(), b.name.c_str()) < 0;
      });
    }
    ApplyFilter();
  }
  // Re-reads the folder after a file action or when the window comes forward, keeping the selection and scroll.
  void Reload(const std::wstring& select = L"") {
    if (fake || path.empty()) return;
    std::wstring keep = !select.empty() ? select : sel >= 0 && sel < (int)shown.size() ? shown[sel].name : L"";
    float sc = scroll;
    Load();
    scroll = std::min(sc, MaxScroll());
    for (int i = 0; i < (int)shown.size(); i++) if (!_wcsicmp(shown[i].name.c_str(), keep.c_str())) sel = i;
    if (!select.empty()) EnsureVisible();
    Render();
  }
  void ApplyFilter() {
    shown.clear();
    std::wstring b = filter;
    for (auto& c : b) c = towlower(c);
    for (auto& i : items) {
      if (!b.empty()) {
        std::wstring a = i.name;
        for (auto& c : a) c = towlower(c);
        if (a.find(b) == std::wstring::npos) continue;
      }
      shown.push_back(i);
    }
  }
  void Navigate(const std::wstring& p, bool record = true) {
    if (p.empty()) return;
    if (renaming >= 0) CommitRename();
    if (record && !path.empty()) { back.push_back(path); fwd.clear(); }
    path = p; filter.clear(); searchFocus = false;
    sideSel = -1;
    for (int i = 0; i < (int)side.size(); i++) if (!side[i].key.empty() && (side[i].key.size() <= 3 ? side[i].key : KnownPath(side[i].key)) == p) sideSel = i;
    Load();
    Render();
  }
  RectF Win() const { return RF(M, M, w - M, h - M); }
  RectF Content() const { RectF r = Win(); return RF(r.left + SBW + 16, r.top + TBH, r.right, r.bottom); }
  RectF Rows() const { RectF c = Content(); return list ? RF(c.left, c.top + HDR, c.right, c.bottom) : c; }
  RectF ViewBtn(int i) const { RectF r = Win(); return RXYWH(r.right - 290 + 4 + i * 36, r.top + 10, 36, 32); }
  int Cols() const { RectF c = Content(); return std::max(1, int((c.right - c.left - 20) / 100)); }
  float ItemTop(int i) const { return list ? i * RH : (i / Cols()) * 98.f; }
  float ItemH() const { return list ? RH : 98.f; }
  float MaxScroll() const {
    RectF v = Rows();
    float content = list ? shown.size() * RH + 10 : ((int)shown.size() + Cols() - 1) / Cols() * 98.f + 20;
    return std::max(0.f, content - (v.bottom - v.top));
  }
  void EnsureVisible() {
    if (sel < 0) return;
    RectF v = Rows();
    float top = ItemTop(sel), viewH = v.bottom - v.top, pad = list ? 4.f : 6.f;
    if (top < scroll) scroll = top;
    else if (top + pad + ItemH() > scroll + viewH) scroll = top + pad + ItemH() - viewH;
  }
  ID2D1Bitmap* FileIcon(D2DRT* rt, const FItem& it, bool mini = false) {
    if (iconRT != rt) { icons.clear(); iconRT = rt; }
    std::wstring ext = it.name.substr(std::min(it.name.size(), it.name.find_last_of(L'.')));
    for (auto& c : ext) c = towlower(c);
    bool perFile = ext == L".exe" || ext == L".lnk" || ext == L".ico" || ext == L".url";
    std::wstring key = (mini ? L"s|" : L"l|") + (perFile ? it.path : ext);
    auto f = icons.find(key);
    if (f != icons.end()) return f->second;
    SHFILEINFOW fi{};
    ID2D1Bitmap* b = nullptr;
    DWORD flags = SHGFI_SYSICONINDEX | (perFile ? 0 : SHGFI_USEFILEATTRIBUTES);
    if (!it.path.empty() && SHGetFileInfoW(perFile ? it.path.c_str() : (L"x" + ext).c_str(), FILE_ATTRIBUTE_NORMAL, &fi, sizeof(fi), flags)) {
      IImageList* il = nullptr;
      // List rows use the 32 px icon (crisp at 2x); the grid uses the jumbo one.
      if (SUCCEEDED(SHGetImageList(mini ? SHIL_LARGE : SHIL_JUMBO, IID_IImageList, (void**)&il))) {
        HICON hi = nullptr;
        if (SUCCEEDED(il->GetIcon(fi.iIcon, ILD_TRANSPARENT, &hi)) && hi) { b = HIconBitmap(rt, hi); DestroyIcon(hi); }
        il->Release();
      }
    }
    icons[key] = b;
    return b;
  }
  std::wstring Kind(const FItem& it) {
    if (it.dir) return L"Folder";
    std::wstring ext = it.name.substr(std::min(it.name.size(), it.name.find_last_of(L'.')));
    for (auto& c : ext) c = towlower(c);
    auto f = kinds.find(ext);
    if (f != kinds.end()) return f->second;
    SHFILEINFOW fi{};
    std::wstring k;
    if (!fake && SHGetFileInfoW((L"x" + ext).c_str(), FILE_ATTRIBUTE_NORMAL, &fi, sizeof(fi), SHGFI_TYPENAME | SHGFI_USEFILEATTRIBUTES)) k = fi.szTypeName;
    if (k.empty()) k = ext.size() > 1 ? ext.substr(1) + L" file" : L"Document";
    if (fake) k = ext == L".pdf" ? L"PDF document" : ext == L".png" ? L"PNG image" : ext == L".txt" ? L"Plain Text" : L"Spreadsheet";
    return kinds[ext] = k;
  }
  // The rename field: white box with an accent ring, base name highlighted until the first keystroke, caret after rcur.
  void PaintRename(D2DRT* rt, RectF box, bool center) {
    float tw = TextWidth(rtext, 12) + 8;
    float l = center ? (box.left + box.right) / 2 - tw / 2 : box.left;
    RectF f = RF(std::max(box.left, l - 2), box.top, std::min(box.right, l + tw + 2), box.bottom);
    FillRound(rt, f, 4, T.dark ? RGBAf(0x1E1E1E) : D2D1::ColorF(1, 1, 1));
    StrokeRound(rt, f, 4, T.accent, 2);
    float tx = f.left + 4;
    if (rfresh) {
      size_t dot = rtext.find_last_of(L'.');
      std::wstring base = rtext.substr(0, dot == std::wstring::npos || dot == 0 ? rtext.size() : dot);
      FillRect2(rt, RF(tx, f.top + 2, tx + TextWidth(base, 12), f.bottom - 2), D2D1::ColorF(T.accent.r, T.accent.g, T.accent.b, 0.35f));
    }
    Text(rt, rtext, RF(tx, f.top, f.right + 40, f.bottom), 12, T.text);
    if (!rfresh) {
      float cx = tx + TextWidth(rtext.substr(0, rcur), 12);
      rt->FillRectangle(RF(cx, f.top + 3, cx + 1, f.bottom - 3), Brush(rt, T.text));
    }
  }
  static void FillRect2(D2DRT* rt, RectF r, D2D1_COLOR_F c) { rt->FillRectangle(r, Brush(rt, c)); }
  void PaintIcons(D2DRT* rt, RectF c) {
    int cols = Cols();
    float cellW = (c.right - c.left - 20) / cols, cellH = 98;
    for (int i = 0; i < (int)shown.size(); i++) {
      float cx = c.left + 10 + (i % cols) * cellW, cy = c.top + 6 + (i / cols) * cellH - scroll;
      if (cy > c.bottom || cy + cellH < c.top - TBH) continue;
      RectF ir = RXYWH(cx + cellW / 2 - 32, cy + 4, 64, 64);
      if (i == sel) FillRound(rt, RF(ir.left - 6, ir.top - 4, ir.right + 6, ir.bottom + 4), 8, T.sidebarSel);
      if (shown[i].dir) DrawFolder(rt, ir);
      else if (auto* bm = FileIcon(rt, shown[i])) rt->DrawBitmap(bm, RF(ir.left + 4, ir.top + 4, ir.right - 4, ir.bottom - 4), 1, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
      else DrawIcon(rt, Icon::Document, ir);
      RectF tr = RF(cx + 4, cy + 72, cx + cellW - 4, cy + 90);
      if (i == renaming) { PaintRename(rt, tr, true); continue; }
      if (i == sel) {
        float tw = std::min(TextWidth(shown[i].name, 12) + 12, cellW - 8);
        FillRound(rt, RF(cx + cellW / 2 - tw / 2, tr.top, cx + cellW / 2 + tw / 2, tr.bottom), 5, T.accent);
      }
      Text(rt, shown[i].name, tr, 12, i == sel ? D2D1::ColorF(1, 1, 1) : T.text, W::Regular, DWRITE_TEXT_ALIGNMENT_CENTER);
    }
  }
  // Column x positions for list view: Name | Date Modified | Size | Kind.
  void ListCols(RectF c, float* x) const {
    float kindW = 130, sizeW = 76, dateW = std::min(190.f, (c.right - c.left) * 0.3f);
    x[0] = c.left + 12; x[3] = c.right - 12 - kindW; x[2] = x[3] - sizeW; x[1] = x[2] - dateW - 10;
  }
  void PaintList(D2DRT* rt, RectF c) {
    float cx[4]; ListCols(c, cx);
    RectF v = Rows();
    rt->PushAxisAlignedClip(v, D2D1_ANTIALIAS_MODE_ALIASED);
    auto stripe = T.dark ? D2D1::ColorF(1, 1, 1, 0.035f) : D2D1::ColorF(0, 0, 0, 0.03f);
    int n = (int)shown.size();
    for (int i = 0; ; i++) {  // alternating stripes run to the bottom of the window, as in macOS list view
      float y0 = v.top + 4 + i * RH - scroll;
      if (y0 > v.bottom) break;
      if (y0 + RH < v.top) continue;
      RectF row = RF(c.left + 6, y0, c.right - 6, y0 + RH);
      if (i == sel && i < n) FillRound(rt, row, 6, T.accent);
      else if (i % 2) FillRound(rt, row, 6, stripe);
      if (i >= n) continue;
      auto& it = shown[i];
      bool s = i == sel;
      D2D1_COLOR_F fg = s ? D2D1::ColorF(1, 1, 1) : T.text, fg2 = s ? D2D1::ColorF(1, 1, 1, 0.85f) : T.text2;
      RectF ir = RXYWH(cx[0], y0 + 3, 18, 18);
      if (it.dir) DrawFolder(rt, ir);
      else if (auto* bm = FileIcon(rt, it, true)) rt->DrawBitmap(bm, ir, 1, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
      else DrawIcon(rt, Icon::Document, ir);
      RectF nr = RF(cx[0] + 26, y0, cx[1] - 10, y0 + RH);
      if (i == renaming) PaintRename(rt, RF(nr.left - 4, y0 + 2, nr.right, y0 + RH - 2), false);
      else Text(rt, it.name, nr, 13, fg);
      Text(rt, FormatDate(it.mtime), RF(cx[1], y0, cx[2] - 8, y0 + RH), 13, fg2);
      Text(rt, it.dir ? L"--" : FormatSize(it.size), RF(cx[2], y0, cx[3] - 14, y0 + RH), 13, fg2, W::Regular, DWRITE_TEXT_ALIGNMENT_TRAILING);
      Text(rt, Kind(it), RF(cx[3], y0, c.right - 12, y0 + RH), 13, fg2);
    }
    rt->PopAxisAlignedClip();
    // Column header
    float hy = c.top;
    const wchar_t* hn[4] = {L"Name", L"Date Modified", L"Size", L"Kind"};
    for (int k = 0; k < 4; k++) {
      Text(rt, hn[k], RF(cx[k] + (k == 0 ? 26 : 0), hy, (k < 3 ? cx[k + 1] : c.right) - (k == 2 ? 14 : 8), hy + HDR), 11, T.text2, W::Semibold,
           k == 2 ? DWRITE_TEXT_ALIGNMENT_TRAILING : DWRITE_TEXT_ALIGNMENT_LEADING);
      if (k) rt->FillRectangle(RF(cx[k] - 6, hy + 6, cx[k] - 5, hy + HDR - 6), Brush(rt, T.separator));
    }
    rt->FillRectangle(RF(c.left, hy + HDR - 1, c.right, hy + HDR), Brush(rt, T.separator));
  }
  void Paint(D2DRT* rt) override {
    RectF r = Win();
    Shadow(rt, r, RAD, 26, active ? 0.42f : 0.25f, 12);
    FillRound(rt, r, RAD, T.content);
    PushClipRound(rt, r, RAD);
    // Content
    RectF c = Content();
    // Grid content scrolls up under the glass toolbar, as in macOS 26/27, so the toolbar capsules bend what passes
    // beneath them. List view keeps its column header pinned, so its rows stop at the header.
    rt->PushAxisAlignedClip(RF(c.left, list ? c.top : r.top, c.right, c.bottom), D2D1_ANTIALIAS_MODE_ALIASED);
    if (list) PaintList(rt, c); else PaintIcons(rt, c);
    if (shown.empty()) Text(rt, filter.empty() ? L"This folder is empty" : L"No results", c, 13, T.text3, W::Regular, DWRITE_TEXT_ALIGNMENT_CENTER);
    rt->PopAxisAlignedClip();
    // Toolbar (floats over content in Tahoe; here a soft fade keeps it legible)
    Com<ID2D1LinearGradientBrush> g;
    // Grid view: a partial scroll-edge wash keeps the title legible while scrolled icons still show through the glass.
    auto cc = [&](float a) { return D2D1::ColorF(T.content.r, T.content.g, T.content.b, a); };
    D2D1_GRADIENT_STOP st[3] = {{0, cc(list ? 1.f : 0.80f)}, {0.6f, cc(list ? 0.4f : 0.62f)}, {1, cc(0)}};
    Com<ID2D1GradientStopCollection> sc; rt->CreateGradientStopCollection(st, 3, &sc);
    float g0 = list ? r.top + TBH - 8 : r.top;
    rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, g0), D2D1::Point2F(0, r.top + TBH + 8)), sc, &g);
    rt->FillRectangle(RF(c.left, r.top, r.right, r.top + (list ? TBH : TBH + 8)), g);
    float tx = c.left;
    RectF nav = RXYWH(tx, r.top + 10, 72, 32);
    Glass(rt, nav, 16, D2D1::Point2F(x, y), {.tint = T.dark ? 0.5f : 0.75f, .sheen = 0.6f});
    Glyph(rt, 0xE76B, RXYWH(nav.left, nav.top, 36, 32), 12, back.empty() ? T.text3 : T.text);
    Glyph(rt, 0xE76C, RXYWH(nav.left + 36, nav.top, 36, 32), 12, fwd.empty() ? T.text3 : T.text);
    Text(rt, Title(), RF(nav.right + 14, r.top + 10, r.right - 300, r.top + 42), 15, T.text, W::Bold);
    RectF views = RXYWH(r.right - 290, r.top + 10, 80, 32);
    Glass(rt, views, 16, D2D1::Point2F(x, y), {.tint = T.dark ? 0.5f : 0.75f, .sheen = 0.6f});
    RectF on = ViewBtn(list ? 1 : 0);
    FillRound(rt, RF(on.left, on.top + 4, on.right, on.bottom - 4), 12, T.sidebarSel);
    Glyph(rt, 0xF0E2, ViewBtn(0), 13, list ? T.text2 : T.text);
    Glyph(rt, 0xE8FD, ViewBtn(1), 13, list ? T.text : T.text2);
    RectF sr = RXYWH(r.right - 200, r.top + 10, 186, 32);
    Glass(rt, sr, 16, D2D1::Point2F(x, y), {.tint = T.dark ? 0.5f : 0.75f, .sheen = 0.6f});
    if (searchFocus) StrokeRound(rt, sr, 16, T.accent, 2.5f);
    DrawMagnifier(rt, sr.left + 19, sr.top + 16, 13, T.text2);
    Text(rt, filter.empty() && !searchFocus ? L"Search" : filter, RF(sr.left + 32, sr.top, sr.right - 10, sr.bottom), 13, filter.empty() ? T.text3 : T.text);
    // macOS 27: edge-to-edge glass sidebar, flush with the window's left, top and bottom edges.
    // sb keeps the old inset layout box so rows, hit-testing and the traffic lights stay where they were.
    RectF sb = RF(r.left + 8, r.top + 8, r.left + 8 + SBW, r.bottom - 8);
    RectF pane = RF(r.left, r.top, sb.right, r.bottom);
    Glass(rt, pane, 0, D2D1::Point2F(x, y), {.tint = T.dark ? 0.62f : 0.70f, .rim = false, .sheen = 0, .refract = 0});
    FillRound(rt, pane, 0, T.dark ? D2D1::ColorF(1, 1, 1, 0.03f) : D2D1::ColorF(0, 0, 0, 0.035f));
    rt->FillRectangle(RF(pane.right - 1, pane.top, pane.right, pane.bottom), Brush(rt, T.separator));
    DrawTrafficLights(rt, sb.left + 12, sb.top + 12, lightsHover, active);
    float yy = sb.top + 40;
    for (int i = 0; i < (int)side.size(); i++) {
      auto& s = side[i];
      if (s.header) { yy += 8; Text(rt, s.label, RF(sb.left + 14, yy, sb.right, yy + 20), 11, T.text2, W::Semibold); yy += 22; continue; }
      RectF row = RF(sb.left + 8, yy, sb.right - 8, yy + 26);
      if (i == sideSel) FillRound(rt, row, 7, T.sidebarSel);
      else if (i == sideHot) FillRound(rt, row, 7, T.hover);
      Glyph(rt, s.glyph, RXYWH(row.left + 4, yy, 24, 26), 14, T.accent);
      Text(rt, s.label, RF(row.left + 32, yy, row.right - 4, yy + 26), 13, T.text);
      yy += 28;
    }
    PopClipRound(rt);
    StrokeRound(rt, RF(r.left - 0.5f, r.top - 0.5f, r.right + 0.5f, r.bottom + 0.5f), RAD + 0.5f, D2D1::ColorF(0, 0, 0, T.dark ? 0.6f : 0.12f));
    if (T.dark) StrokeRound(rt, RF(r.left + 0.5f, r.top + 0.5f, r.right - 0.5f, r.bottom - 0.5f), RAD - 0.5f, D2D1::ColorF(1, 1, 1, 0.12f));
  }
  int SideAt(float mx, float my) {
    RectF r = Win();
    if (mx < r.left + 8 || mx > r.left + 8 + SBW) return -1;
    float yy = r.top + 48;
    for (int i = 0; i < (int)side.size(); i++) {
      if (side[i].header) { yy += 30; continue; }
      if (my >= yy && my < yy + 28) return i;
      yy += 28;
    }
    return -1;
  }
  int ItemAt(float mx, float my) {
    RectF v = Rows();
    if (!InRect(v, mx, my)) return -1;
    if (list) {
      int i = (int)std::floor((my - v.top - 4 + scroll) / RH);
      return i >= 0 && i < (int)shown.size() ? i : -1;
    }
    int cols = Cols();
    float cellW = (v.right - v.left - 20) / cols;
    int col = int((mx - v.left - 10) / cellW), row = int((my - v.top - 6 + scroll) / 98);
    int i = row * cols + col;
    return col >= 0 && col < cols && i >= 0 && i < (int)shown.size() ? i : -1;
  }
  void Open(int i) {
    if (i < 0 || i >= (int)shown.size() || fake) return;
    if (shown[i].dir) Navigate(shown[i].path); else Launch(shown[i].path);
  }
  void SetList(bool l) { if (list != l) { list = l; scroll = 0; EnsureVisible(); Render(); } }
  bool HasSel() const { return sel >= 0 && sel < (int)shown.size() && !fake; }

  // ---------- File actions ----------
  void NewFolder() {
    if (fake) return;
    std::wstring name = L"untitled folder";
    for (int k = 2; GetFileAttributesW(Join(name).c_str()) != INVALID_FILE_ATTRIBUTES && k < 1000; k++) name = L"untitled folder " + std::to_wstring(k);
    if (!CreateDirectoryW(Join(name).c_str(), nullptr)) { MessageBeep(MB_ICONWARNING); return; }
    filter.clear();
    Reload(name);
    StartRename();
  }
  void Trash() {
    if (!HasSel()) return;
    std::wstring from = shown[sel].path; from.push_back(0);
    // Recycle Bin, no prompt (as macOS's Move to Trash); Windows still warns if an item is too big to recycle.
    SHFILEOPSTRUCTW op{hwnd, FO_DELETE, from.c_str(), nullptr, FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_WANTNUKEWARNING};
    int next = sel;
    if (SHFileOperationW(&op) == 0 && !op.fAnyOperationsAborted) {
      Reload();
      sel = std::min(next, (int)shown.size() - 1);
      Render();
    }
  }
  void Copy() { if (HasSel()) SetClipboardFiles(hwnd, {shown[sel].path}); }
  bool CanPaste() const { return !fake && IsClipboardFormatAvailable(CF_HDROP); }
  void Paste() {
    if (!CanPaste() || !OpenClipboard(hwnd)) return;
    std::wstring from, first;
    if (HDROP hd = (HDROP)GetClipboardData(CF_HDROP)) {
      UINT n = DragQueryFileW(hd, 0xFFFFFFFF, nullptr, 0);
      for (UINT i = 0; i < n; i++) {
        wchar_t f[MAX_PATH * 4]; if (!DragQueryFileW(hd, i, f, MAX_PATH * 4)) continue;
        if (first.empty()) { first = f; first = first.substr(first.find_last_of(L'\\') + 1); }
        from += f; from.push_back(0);
      }
    }
    DWORD eff = DROPEFFECT_COPY;
    if (HANDLE e = GetClipboardData(RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT))) {
      if (auto* p = (DWORD*)GlobalLock(e)) { eff = *p; GlobalUnlock(e); }
    }
    CloseClipboard();
    if (from.empty()) return;
    std::wstring to = path; to.push_back(0);
    SHFILEOPSTRUCTW op{hwnd, UINT((eff & DROPEFFECT_MOVE) ? FO_MOVE : FO_COPY), from.c_str(), to.c_str(), FOF_ALLOWUNDO | FOF_RENAMEONCOLLISION};
    SHFileOperationW(&op);
    Reload(first);
  }
  void Info() {
    if (fake) return;
    SHObjectProperties(hwnd, SHOP_FILEPATH, (HasSel() ? shown[sel].path : path).c_str(), nullptr);
  }
  void ShowInExplorer() {
    if (fake) return;
    if (HasSel()) Launch(L"explorer.exe", L"/select,\"" + shown[sel].path + L"\"");
    else Launch(L"explorer.exe", L"\"" + path + L"\"");
  }
  void StartRename() {
    if (!HasSel()) return;
    renaming = sel; rtext = shown[sel].name; rcur = (int)rtext.size(); rfresh = true; searchFocus = false;
    EnsureVisible();
    Render();
  }
  void CommitRename() {
    int i = renaming;
    renaming = -1;
    if (i < 0 || i >= (int)shown.size()) { Render(); return; }
    std::wstring nn = rtext;
    while (!nn.empty() && nn.back() == L' ') nn.pop_back();
    if (nn.empty() || nn == shown[i].name || nn.find_first_of(L"\\/:*?\"<>|") != std::wstring::npos) {
      if (!nn.empty() && nn != shown[i].name) MessageBeep(MB_ICONWARNING);
      Render(); return;
    }
    if (!MoveFileW(shown[i].path.c_str(), Join(nn).c_str())) { MessageBeep(MB_ICONWARNING); Render(); return; }
    Reload(nn);
  }
  void RenameKey(UINT m, WPARAM wp) {
    size_t dot = rtext.find_last_of(L'.');
    std::wstring ext = dot == std::wstring::npos || dot == 0 ? L"" : rtext.substr(dot);
    if (m == WM_KEYDOWN) {
      if (wp == VK_LEFT || wp == VK_RIGHT || wp == VK_HOME || wp == VK_END || wp == VK_DELETE) {
        if (rfresh) { rcur = int(rtext.size() - ext.size()); rfresh = false; if (wp == VK_LEFT || wp == VK_RIGHT) { Render(); return; } }
        if (wp == VK_LEFT) rcur = std::max(0, rcur - 1);
        if (wp == VK_RIGHT) rcur = std::min((int)rtext.size(), rcur + 1);
        if (wp == VK_HOME) rcur = 0;
        if (wp == VK_END) rcur = (int)rtext.size();
        if (wp == VK_DELETE && rcur < (int)rtext.size()) rtext.erase(rcur, 1);
        Render();
      }
      return;
    }
    if (m != WM_CHAR) return;
    if (wp == 13) { CommitRename(); return; }
    if (wp == 27) { renaming = -1; Render(); return; }
    if (rfresh && (wp == 8 || wp >= 32)) { rtext = ext; rcur = 0; rfresh = false; if (wp == 8) { Render(); return; } }
    if (wp == 8) { if (rcur > 0) rtext.erase(--rcur, 1); }
    else if (wp >= 32) rtext.insert(rtext.begin() + rcur++, (wchar_t)wp);
    Render();
  }
  void ContextMenu(float mx, float my) {
    if (renaming >= 0) CommitRename();
    int i = ItemAt(mx, my);
    if (i != sel) { sel = i; Render(); }
    float sx = x + mx, sy = y + my;
    std::vector<MenuItem> m;
    if (i >= 0) {
      m = {{L"Open", L"Enter", [this] { Open(sel); }},
           {L"Show in File Explorer", L"", [this] { ShowInExplorer(); }}, {L"", L"", nullptr, true},
           {L"Get Info", L"Alt+Enter", [this] { Info(); }}, {L"Rename", L"F2", [this] { StartRename(); }},
           {L"Copy", L"Ctrl+C", [this] { Copy(); }}, {L"", L"", nullptr, true},
           {L"Move to Trash", L"Delete", [this] { Trash(); }}};
    } else {
      m = {{L"New Folder", L"Ctrl+Shift+N", [this] { NewFolder(); }}, {L"Paste", L"Ctrl+V", [this] { Paste(); }, false, CanPaste()},
           {L"", L"", nullptr, true}, {L"Get Info", L"Alt+Enter", [this] { Info(); }},
           {L"Open in File Explorer", L"", [this] { ShowInExplorer(); }}, {L"", L"", nullptr, true},
           {L"as Icons", L"Ctrl+1", [this] { SetList(false); }, false, true, !list}, {L"as List", L"Ctrl+2", [this] { SetList(true); }, false, true, list}};
    }
    ShowMenu(sx, sy, m, 190);
  }

  LRESULT OnNcHit(float mx, float my) override {
    RectF r = Win();
    const float E = 6;
    bool L = mx < r.left + E && mx > r.left - E, R = mx > r.right - E && mx < r.right + E;
    bool Tp = my < r.top + E && my > r.top - E, B = my > r.bottom - E && my < r.bottom + E;
    if (Tp && L) return HTTOPLEFT; if (Tp && R) return HTTOPRIGHT; if (B && L) return HTBOTTOMLEFT; if (B && R) return HTBOTTOMRIGHT;
    if (L) return HTLEFT; if (R) return HTRIGHT; if (Tp) return HTTOP; if (B) return HTBOTTOM;
    if (!InRect(r, mx, my)) return HTTRANSPARENT;
    RectF c = Content();
    bool inToolbar = my < r.top + TBH && mx > c.left + 80 && mx < r.right - 300;
    bool inSideTop = my < r.top + 40 && mx > r.left + 80 && mx < r.left + SBW;
    return inToolbar || inSideTop ? HTCAPTION : HTCLIENT;
  }
  void OnMouse(UINT m, float mx, float my, WPARAM wp) override {
    RectF r = Win(), c = Content();
    bool lh = InRect(RF(r.left + 16, r.top + 16, r.left + 84, r.top + 36), mx, my);
    int sh = SideAt(mx, my);
    if (lh != lightsHover || sh != sideHot) { lightsHover = lh; sideHot = sh; Render(); }
    if (m == WM_MOUSEWHEEL) {
      scroll = std::clamp(scroll - GET_WHEEL_DELTA_WPARAM(wp) / 120.f * 60, 0.f, MaxScroll());
      Render(); return;
    }
    if (m == WM_RBUTTONUP) { if (InRect(c, mx, my) && my > c.top + (list ? HDR : 0)) ContextMenu(mx, my); return; }
    if (m == WM_LBUTTONDOWN) {
      if (renaming >= 0) {
        int i = ItemAt(mx, my);
        if (i == renaming) return;  // clicks inside the field keep editing
        CommitRename();
      }
      if (lh) {
        // Dots are drawn at r.left + 27/47/67, r.top + 27 with radius 6.5; clicks between them do nothing.
        int b = -1;
        for (int k = 0; k < 3; k++) if (std::hypot(mx - (r.left + 27 + k * 20), my - (r.top + 27)) <= 7.5f) b = k;
        if (b == 0) Show(false);
        else if (b == 1) ShowWindow(hwnd, SW_MINIMIZE);
        else if (b == 2) Zoom();
        return;
      }
      if (sh >= 0 && !side[sh].key.empty()) { Navigate(side[sh].key.size() <= 3 ? side[sh].key : KnownPath(side[sh].key)); return; }
      if (InRect(RXYWH(c.left, r.top + 10, 36, 32), mx, my) && !back.empty()) { fwd.push_back(path); std::wstring p = back.back(); back.pop_back(); Navigate(p, false); return; }
      if (InRect(RXYWH(c.left + 36, r.top + 10, 36, 32), mx, my) && !fwd.empty()) { back.push_back(path); std::wstring p = fwd.back(); fwd.pop_back(); Navigate(p, false); return; }
      if (InRect(ViewBtn(0), mx, my)) { SetList(false); return; }
      if (InRect(ViewBtn(1), mx, my)) { SetList(true); return; }
      bool sf = InRect(RXYWH(r.right - 200, r.top + 10, 186, 32), mx, my);
      if (sf != searchFocus) { searchFocus = sf; Render(); }
      int i = ItemAt(mx, my);
      if (InRect(Rows(), mx, my) && i != sel) { sel = i; Render(); }
    }
    if (m == WM_LBUTTONDBLCLK && renaming < 0) Open(ItemAt(mx, my));
  }
  void Zoom() {
    if (!zoomed) {
      GetWindowRect(hwnd, &restore);
      // Fill the work area of the monitor Finder is on; on the main display the menu bar and Dock reserve theirs.
      MONITORINFO mi{sizeof(mi)};
      GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi);
      float l = mi.rcWork.left / G.scale, t = mi.rcWork.top / G.scale, r = mi.rcWork.right / G.scale, b = mi.rcWork.bottom / G.scale;
      Move(l - M, t + 4 - M, r - l + M * 2, b - t - 24 + M * 2);
      zoomed = true;
    } else {
      Move(restore.left / G.scale, restore.top / G.scale, (restore.right - restore.left) / G.scale, (restore.bottom - restore.top) / G.scale);
      zoomed = false;
    }
  }
  // Windows-keyboard shortcuts; the menu bar shows the same keys while Finder is in front.
  bool Shortcut(UINT m, WPARAM wp) {
    bool ctrl = GetKeyState(VK_CONTROL) & 0x8000, shift = GetKeyState(VK_SHIFT) & 0x8000;
    if (m == WM_SYSKEYDOWN) {
      if (wp == VK_F4) { Show(false); return true; }
      if (wp == VK_RETURN) { Info(); return true; }
      return false;
    }
    if (m != WM_KEYDOWN) return false;
    if (ctrl && shift) {
      const wchar_t* go = wp == 'H' ? L"home" : wp == 'D' ? L"desktop" : wp == 'O' ? L"documents" : wp == 'L' ? L"downloads" : nullptr;
      if (go) { Navigate(KnownPath(go)); return true; }
      if (wp == 'A') { ToggleSpotlightApps(); return true; }
      if (wp == 'N') { NewFolder(); return true; }
      return false;
    }
    if (ctrl) {
      switch (wp) {
        case 'N': OpenFinder(L"home"); return true;
        case 'W': Show(false); return true;
        case 'F': searchFocus = true; Render(); return true;
        case '1': SetList(false); return true;
        case '2': SetList(true); return true;
        case 'C': if (!searchFocus) { Copy(); return true; } return false;
        case 'V': if (!searchFocus) { Paste(); return true; } return false;
      }
      return false;
    }
    if (searchFocus) return false;
    if (wp == VK_F2) { StartRename(); return true; }
    if (wp == VK_DELETE) { Trash(); return true; }
    if (wp == VK_F5) { Reload(); return true; }
    return false;
  }
  void OnKey(UINT m, WPARAM wp, LPARAM) override {
    if (renaming >= 0) { RenameKey(m, wp); return; }
    if (Shortcut(m, wp)) { swallowChar = m == WM_KEYDOWN || m == WM_SYSKEYDOWN; return; }
    if (m == WM_CHAR && swallowChar) { swallowChar = false; return; }  // the control character a handled Ctrl+key produces
    if (m == WM_KEYDOWN) swallowChar = false;
    if (searchFocus && m == WM_KEYDOWN && wp == VK_BACK) return;  // the WM_CHAR that follows edits the field
    if (searchFocus && m == WM_CHAR) {
      if (wp == 8) { if (!filter.empty()) filter.pop_back(); }
      else if (wp == 27) { filter.clear(); searchFocus = false; }
      else if (wp >= 32) filter.push_back((wchar_t)wp);
      ApplyFilter(); sel = -1; Render(); return;
    }
    if (m != WM_KEYDOWN) return;
    int cols = list ? 1 : Cols(), n = (int)shown.size();
    if (wp == VK_RETURN) Open(sel);
    else if (wp == VK_BACK || (wp == VK_UP && (GetKeyState(VK_CONTROL) & 0x8000))) {
      size_t p = path.find_last_of(L'\\', path.size() - 2);
      if (p != std::wstring::npos) Navigate(path.substr(0, p + (p == 2 ? 1 : 0)));
    }
    else if (n) {
      if (!list && wp == VK_RIGHT) sel = std::min(n - 1, sel + 1);
      if (!list && wp == VK_LEFT) sel = std::max(0, sel - 1);
      if (wp == VK_DOWN) sel = std::min(n - 1, sel < 0 ? 0 : sel + cols);
      if (wp == VK_UP) sel = std::max(0, sel - cols);
      EnsureVisible();
      Render();
    }
  }
  bool swallowChar = false;
  void OnActivate(bool a) override {
    active = a;
    if (a && !fake && renaming < 0 && !path.empty()) Reload();  // pick up changes made in other apps
    else Render();
  }
};

static std::vector<std::unique_ptr<Finder>> s_finders;
int FinderCount() { int n = 0; for (auto& f : s_finders) if (f->visible) n++; return n; }

void OpenFinder(const std::wstring& where) {
  CloseMenu();
  if (where.empty()) {
    for (auto& f : s_finders) if (f->visible) {
      if (IsIconic(f->hwnd)) ShowWindow(f->hwnd, SW_RESTORE);
      SetForegroundWindow(f->hwnd);
      return;
    }
  }
  Finder* f = nullptr;
  for (auto& e : s_finders) if (!e->visible) { f = e.get(); break; }
  if (!f) { s_finders.push_back(std::make_unique<Finder>()); f = s_finders.back().get(); f->Create(0, true); }
  float n = (float)FinderCount();
  f->x = G.sw() * 0.16f + n * 26; f->y = 90 + n * 26; f->w = 940; f->h = 600;
  f->back.clear(); f->fwd.clear(); f->path.clear();
  f->Navigate(where.empty() ? KnownPath(L"home") : (where.size() > 3 ? KnownPath(where) : where), false);
  f->Show(true);
  if (f->hwnd) { SetWindowTextW(f->hwnd, L"Finder"); SetForegroundWindow(f->hwnd); }
}

static Finder* FinderOf(HWND h) {
  for (auto& f : s_finders) if (f->visible && f->hwnd == h) return f.get();
  return nullptr;
}
bool IsFinderWindow(HWND h) { return h && FinderOf(h); }
bool FinderListView(HWND h) { Finder* f = FinderOf(h); return f && f->list; }
bool FinderGo(HWND h, const std::wstring& key) {
  Finder* f = FinderOf(h);
  if (!f) return false;
  f->Navigate(KnownPath(key));
  return true;
}
bool FinderCommand(HWND h, FinderCmd cmd) {
  if (cmd == FinderCmd::Quit) {
    bool any = false;
    for (auto& f : s_finders) if (f->visible) { f->Show(false); any = true; }
    return any;
  }
  Finder* f = FinderOf(h);
  if (!f) return false;
  switch (cmd) {
    case FinderCmd::Close: f->Show(false); break;
    case FinderCmd::Minimize: ShowWindow(h, SW_MINIMIZE); break;
    case FinderCmd::Zoom: if (IsIconic(h)) ShowWindow(h, SW_RESTORE); f->Zoom(); break;
    case FinderCmd::Icons: f->SetList(false); break;
    case FinderCmd::List: f->SetList(true); break;
    case FinderCmd::NewFolder: f->NewFolder(); break;
    case FinderCmd::Info: f->Info(); break;
    case FinderCmd::Rename: f->StartRename(); break;
    case FinderCmd::Trash: f->Trash(); break;
    case FinderCmd::Copy: f->Copy(); break;
    case FinderCmd::Paste: f->Paste(); break;
    default: break;
  }
  return true;
}

Surface* BenchFinder() {
  static Finder f;
  if (f.path.empty()) {
    f.fake = true;
    f.x = 0; f.y = 0; f.w = 900 + f.M * 2; f.h = 560 + f.M * 2;
    f.path = L"C:\\Users\\You";
    f.Load();
  }
  return &f;
}

// listView: the snapshot's Finder in list view (snapshot --scene 9).
float g_finderSnapScroll = 0;  // --finder-scroll: review the toolbar glass with content scrolled under it

void FinderSnapshot(D2DRT* rt, float x, float y, float w, float h, bool listView) {
  Finder f;
  f.fake = true;
  f.list = listView;
  f.x = x - f.M; f.y = y - f.M; f.w = w + f.M * 2; f.h = h + f.M * 2;
  f.path = L"C:\\Users\\You";
  f.Load();
  f.sideSel = 5; f.sel = listView ? 9 : 2; f.sideHot = -1;
  f.side[5].label = L"You";
  f.scroll = g_finderSnapScroll;
  rt->SetTransform(D2D1::Matrix3x2F::Translation(f.x, f.y));
  f.Paint(rt);
  rt->SetTransform(D2D1::Matrix3x2F::Identity());
}
