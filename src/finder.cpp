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

// Programs and shortcuts take a drop as "open these files with me", as on macOS and in Explorer.
static bool IsAppFile(const std::wstring& name) {
  std::wstring e = name.substr(std::min(name.size(), name.find_last_of(L'.')));
  for (auto& c : e) c = towlower(c);
  return e == L".exe" || e == L".lnk" || e == L".bat" || e == L".cmd";
}
struct FItem { std::wstring name, path; bool dir; FILETIME mtime{}; ULONGLONG size = 0; };

struct Finder : Surface {
  const float M = 26, RAD = 16, SBW = 200, TBH = 52, HDR = 26, RH = 24;
  std::wstring path;
  std::vector<std::wstring> back, fwd;
  std::vector<FItem> items, shown;
  std::wstring filter;
  bool searchFocus = false, active = true, lightsHover = false, zoomed = false, fake = false;
  int view = 0;  // 0 icons, 1 list, 2 columns
  float scroll = 0;
  // Column view. The active column's live state is path/items/shown/sel/scroll; cols[colAct] is only refreshed by Stash().
  struct Col { std::wstring path; std::vector<FItem> items; int sel = -1; float scroll = 0; };
  std::vector<Col> cols;
  int colAct = 0;
  float hscroll = 0;
  const float CW = 220, PMIN = 240;
  int sel = -1, sideHot = -1, sideSel = 0;
  // Drag and drop: the item pressed (a drag starts once the pointer passes the threshold), the path being dragged
  // out of this window, and the row or icon a drop would go into (in shown, icon and list views).
  int press = -1, dropHot = -1;
  float pressX = 0, pressY = 0;
  std::wstring dragPath;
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
  static std::wstring JoinTo(const std::wstring& d, const std::wstring& n) { return d + (d.back() == L'\\' ? L"" : L"\\") + n; }
  std::wstring Join(const std::wstring& n) const { return JoinTo(path, n); }
  // Fake (snapshot/bench) items have no path; column view still needs one to name the next column.
  static std::wstring ItemPath(const std::wstring& dir, const FItem& it) { return it.path.empty() ? JoinTo(dir, it.name) : it.path; }
  // One folder's visible entries, folders first then by name.
  std::vector<FItem> List(const std::wstring& dir) const {
    std::vector<FItem> v;
    if (fake) {
      FILETIME now; GetSystemTimeAsFileTime(&now);
      if (dir.size() > 13 && !_wcsnicmp(dir.c_str(), L"C:\\Users\\You\\", 13)) {  // fake subfolders for column view
        for (auto* n : {L"Archive", L"Projects"}) v.push_back({n, L"", true, now});
        ULONGLONG sz[] = {1840000, 712000, 950};
        int k = 0;
        for (auto* n : {L"Q3 Report.pdf", L"Screenshot.png", L"To Do.txt"}) v.push_back({n, L"", false, now, sz[k++]});
        return v;
      }
      for (auto* n : {L"Applications", L"Desktop", L"Documents", L"Downloads", L"Movies", L"Music", L"Pictures", L"Public"}) v.push_back({n, L"", true, now});
      ULONGLONG sz[] = {2400000, 5800000, 3200, 48000};
      int k = 0;
      for (auto* n : {L"Project Plan.pdf", L"Wallpaper.png", L"Notes.txt", L"Budget.xlsx"}) v.push_back({n, L"", false, now, sz[k++]});
      return v;
    }
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + (dir.back() == L'\\' ? L"*" : L"\\*")).c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
      do {
        std::wstring n = fd.cFileName;
        if (n == L"." || n == L".." || (fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM))) continue;
        if (n == L"desktop.ini") continue;
        v.push_back({n, JoinTo(dir, n), (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0, fd.ftLastWriteTime,
                     (ULONGLONG)fd.nFileSizeHigh << 32 | fd.nFileSizeLow});
      } while (FindNextFileW(h, &fd) && v.size() < 3000);
      FindClose(h);
    }
    std::sort(v.begin(), v.end(), [](const FItem& a, const FItem& b) {
      if (a.dir != b.dir) return a.dir;
      return _wcsicmp(a.name.c_str(), b.name.c_str()) < 0;
    });
    return v;
  }
  void Load() {
    sel = -1; scroll = 0; renaming = -1;
    items = List(path);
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
    SyncCols();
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
    if (view == 2) ResetCols();
    Render();
  }
  // ---------- Column view state ----------
  const std::vector<FItem>& CItems(int k) const { return k == colAct ? shown : cols[k].items; }
  int CSel(int k) const { return k == colAct ? sel : cols[k].sel; }
  float& CScroll(int k) { return k == colAct ? scroll : cols[k].scroll; }
  float ColMaxScroll(int k) const {
    RectF c = Content();
    return std::max(0.f, CItems(k).size() * RH + 10 - (c.bottom - c.top));
  }
  // Writes the live state back into cols[colAct], unfiltered, so another column can become active.
  void Stash() {
    if (colAct >= (int)cols.size()) return;
    Col& c = cols[colAct];
    int s = -1;
    if (sel >= 0 && sel < (int)shown.size())
      for (int i = 0; i < (int)items.size(); i++) if (items[i].name == shown[sel].name) { s = i; break; }
    c.path = path; c.items = items; c.sel = s; c.scroll = filter.empty() ? scroll : 0;
  }
  void Focus(int k) {
    if (k == colAct || k < 0 || k >= (int)cols.size()) return;
    if (renaming >= 0) CommitRename();
    Stash();
    colAct = k;
    Col& c = cols[k];
    path = c.path; items = c.items; filter.clear(); searchFocus = false; ApplyFilter();
    sel = c.sel; scroll = c.scroll;
  }
  void ResetCols() { cols.assign(1, Col{path}); colAct = 0; hscroll = 0; SyncCols(); }
  // Keeps the column right of the active one in step with its selection (dropping any further columns).
  void SyncCols() {
    if (view != 2) return;
    if ((int)cols.size() <= colAct) cols.resize(colAct + 1);
    std::wstring want = sel >= 0 && sel < (int)shown.size() && shown[sel].dir ? ItemPath(path, shown[sel]) : L"";
    if (want.empty() || (int)cols.size() <= colAct + 1 || _wcsicmp(cols[colAct + 1].path.c_str(), want.c_str())) {
      cols.resize(colAct + 1);
      if (!want.empty()) cols.push_back({want, List(want)});
    }
    RevealCols();
  }
  // The file selected in the last column, shown in the preview column.
  const FItem* PreviewItem() const {
    if (cols.empty()) return nullptr;
    int k = (int)cols.size() - 1, s = CSel(k);
    auto& its = CItems(k);
    return s >= 0 && s < (int)its.size() && !its[s].dir ? &its[s] : nullptr;
  }
  float StripW() const {
    RectF c = Content();
    float w = cols.size() * CW;
    return PreviewItem() ? w + std::max(PMIN, c.right - c.left - w) : w;
  }
  // Scrolls the strip so the newest column (or the preview) is in view, without hiding the active column.
  void RevealCols() {
    RectF c = Content();
    float vw = c.right - c.left, end = cols.size() * CW + (PreviewItem() ? PMIN : 0);
    hscroll = std::max(0.f, end - vw);
    hscroll = std::min(hscroll, colAct * CW);
  }
  RectF ColRect(int k) const { RectF c = Content(); float x0 = c.left - hscroll + k * CW; return RF(x0, c.top, x0 + CW, c.bottom); }
  int ColAt(float mx, float my) const {
    RectF c = Content();
    if (!InRect(c, mx, my)) return -1;
    int k = (int)std::floor((mx - c.left + hscroll) / CW);
    return k >= 0 && k < (int)cols.size() ? k : -1;
  }
  int RowAt(int k, float my) {
    RectF c = Content();
    int i = (int)std::floor((my - c.top - 4 + CScroll(k)) / RH);
    return i >= 0 && i < (int)CItems(k).size() ? i : -1;
  }
  // A click in column k: it becomes active and row i (or nothing) is selected there.
  void ColClick(float mx, float my) {
    int k = ColAt(mx, my);
    if (k < 0) return;
    int i = RowAt(k, my);
    if (k != colAct) Focus(k);
    sel = i;
    SyncCols();
    Render();
  }
  void ColKey(WPARAM wp) {
    int n = (int)shown.size();
    if (wp == VK_RIGHT) {
      if (sel < 0 || sel >= n || !shown[sel].dir || (int)cols.size() <= colAct + 1) return;
      Focus(colAct + 1);
      if (sel < 0 && !shown.empty()) sel = 0;
    } else if (wp == VK_LEFT) {
      if (colAct == 0) return;
      Focus(colAct - 1);
      cols.resize(colAct + 2);  // the column just left stays visible, deselected; deeper ones go
      cols[colAct + 1].sel = -1;
    } else if (n && wp == VK_DOWN) sel = std::min(n - 1, sel < 0 ? 0 : sel + 1);
    else if (n && wp == VK_UP) sel = std::max(0, sel - 1);
    else return;
    EnsureVisible();
    SyncCols();
    Render();
  }
  RectF Win() const { return RF(M, M, w - M, h - M); }
  RectF Content() const { RectF r = Win(); return RF(r.left + SBW + 16, r.top + TBH, r.right, r.bottom); }
  // List and column views share row metrics (RH rows, 4 DIP top pad); only list view has a column header.
  RectF Rows() const { RectF c = Content(); return view == 1 ? RF(c.left, c.top + HDR, c.right, c.bottom) : c; }
  RectF ViewBtn(int i) const { RectF r = Win(); return RXYWH(r.right - 326 + 4 + i * 36, r.top + 10, 36, 32); }
  int Cols() const { RectF c = Content(); return std::max(1, int((c.right - c.left - 20) / 100)); }
  float ItemTop(int i) const { return view ? i * RH : (i / Cols()) * 98.f; }
  float ItemH() const { return view ? RH : 98.f; }
  float MaxScroll() const {
    RectF v = Rows();
    float content = view ? shown.size() * RH + 10 : ((int)shown.size() + Cols() - 1) / Cols() * 98.f + 20;
    return std::max(0.f, content - (v.bottom - v.top));
  }
  void EnsureVisible() {
    if (sel < 0) return;
    RectF v = Rows();
    float top = ItemTop(sel), viewH = v.bottom - v.top, pad = view ? 4.f : 6.f;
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
      // List rows use the 32 px icon (crisp at 2x); the grid uses the jumbo one.
      HICON hi = nullptr;
      IImageList* il = nullptr;
      if (!mini) hi = SysIconLarge(fi.iIcon);
      else if (SUCCEEDED(SHGetImageList(SHIL_LARGE, IID_IImageList, (void**)&il))) { il->GetIcon(fi.iIcon, ILD_TRANSPARENT, &hi); il->Release(); }
      if (hi) { b = HIconBitmap(rt, hi); DestroyIcon(hi); }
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
      if (i == sel || i == dropHot) FillRound(rt, RF(ir.left - 6, ir.top - 4, ir.right + 6, ir.bottom + 4), 8, T.sidebarSel);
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
      else if (i == dropHot && i < n) FillRound(rt, row, 6, T.sidebarSel);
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
  static std::wstring Fit(const std::wstring& s, float w, float size, W wt = W::Regular) {
    if (TextWidth(s, size, wt) <= w) return s;
    std::wstring t = s;
    while (!t.empty() && TextWidth(t + L"\u2026", size, wt) > w) t.pop_back();
    return t + L"\u2026";
  }
  // Column view: fixed-width columns left to right, then a preview of the selected file.
  void PaintColumns(D2DRT* rt, RectF c) {
    int n = (int)cols.size();
    for (int k = 0; k < n; k++) {
      RectF cr = ColRect(k);
      if (cr.right < c.left || cr.left > c.right) continue;
      auto& its = CItems(k);
      int s = CSel(k);
      float sc = CScroll(k);
      bool act = k == colAct;
      rt->PushAxisAlignedClip(RF(std::max(cr.left, c.left), c.top, std::min(cr.right, c.right), c.bottom), D2D1_ANTIALIAS_MODE_ALIASED);
      for (int i = (int)std::max(0.f, (sc - 4) / RH); i < (int)its.size(); i++) {
        float y0 = c.top + 4 + i * RH - sc;
        if (y0 > c.bottom) break;
        auto& it = its[i];
        bool on = i == s, hi = on && act;
        if (on) FillRound(rt, RF(cr.left + 6, y0, cr.right - 6, y0 + RH), 6, act ? T.accent : T.sidebarSel);
        D2D1_COLOR_F fg = hi ? D2D1::ColorF(1, 1, 1) : T.text;
        RectF ir = RXYWH(cr.left + 12, y0 + 3, 18, 18);
        if (it.dir) DrawFolder(rt, ir);
        else if (auto* bm = FileIcon(rt, it, true)) rt->DrawBitmap(bm, ir, 1, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        else DrawIcon(rt, Icon::Document, ir);
        RectF nr = RF(cr.left + 36, y0, cr.right - (it.dir ? 26 : 12), y0 + RH);
        if (act && i == renaming) PaintRename(rt, RF(nr.left - 4, y0 + 2, nr.right, y0 + RH - 2), false);
        else Text(rt, Fit(it.name, nr.right - nr.left, 13), nr, 13, fg);
        if (it.dir) Glyph(rt, 0xE76C, RXYWH(cr.right - 26, y0, 16, RH), 9, hi ? D2D1::ColorF(1, 1, 1) : T.text2);
      }
      rt->PopAxisAlignedClip();
      rt->FillRectangle(RF(cr.right - 1, c.top, cr.right, c.bottom), Brush(rt, T.separator));
    }
    const FItem* p = PreviewItem();
    if (!p) return;
    float px = c.left - hscroll + n * CW, pw = StripW() - n * CW;
    RectF pr = RF(px, c.top, px + pw, c.bottom);
    float mid = (pr.left + pr.right) / 2, top = c.top + 36;
    RectF ir = RXYWH(mid - 64, top, 128, 128);
    if (auto* bm = FileIcon(rt, *p)) rt->DrawBitmap(bm, ir, 1, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    else DrawIcon(rt, Icon::Document, ir);
    float y = ir.bottom + 14;
    Text(rt, Fit(p->name, pw - 32, 15, W::Semibold), RF(pr.left + 16, y, pr.right - 16, y + 22), 15, T.text, W::Semibold, DWRITE_TEXT_ALIGNMENT_CENTER);
    Text(rt, Kind(*p) + L" \u2013 " + FormatSize(p->size), RF(pr.left + 16, y + 22, pr.right - 16, y + 40), 12, T.text2, W::Regular, DWRITE_TEXT_ALIGNMENT_CENTER);
    y += 58;
    Text(rt, L"Information", RF(pr.left + 20, y, pr.right - 20, y + 20), 13, T.text, W::Semibold);
    y += 24;
    rt->FillRectangle(RF(pr.left + 20, y, pr.right - 20, y + 1), Brush(rt, T.separator));
    y += 6;
    std::pair<const wchar_t*, std::wstring> rows[] = {{L"Kind", Kind(*p)}, {L"Size", FormatSize(p->size)}, {L"Modified", FormatDate(p->mtime)}};
    float lx = pr.left + 20 + std::min(90.f, (pw - 40) * 0.35f);
    for (auto& [label, val] : rows) {
      Text(rt, label, RF(pr.left + 20, y, lx - 8, y + 20), 12, T.text2, W::Regular, DWRITE_TEXT_ALIGNMENT_TRAILING);
      Text(rt, Fit(val, pr.right - 20 - lx, 12), RF(lx, y, pr.right - 20, y + 20), 12, T.text);
      y += 20;
    }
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
    bool list = view != 0;  // list and column views keep their rows below the toolbar
    rt->PushAxisAlignedClip(RF(c.left, list ? c.top : r.top, c.right, c.bottom), D2D1_ANTIALIAS_MODE_ALIASED);
    if (view == 2) PaintColumns(rt, c); else if (list) PaintList(rt, c); else PaintIcons(rt, c);
    if (shown.empty() && view != 2) Text(rt, filter.empty() ? L"This folder is empty" : L"No results", c, 13, T.text3, W::Regular, DWRITE_TEXT_ALIGNMENT_CENTER);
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
    Text(rt, Title(), RF(nav.right + 14, r.top + 10, r.right - 336, r.top + 42), 15, T.text, W::Bold);
    RectF views = RXYWH(r.right - 326, r.top + 10, 116, 32);
    Glass(rt, views, 16, D2D1::Point2F(x, y), {.tint = T.dark ? 0.5f : 0.75f, .sheen = 0.6f});
    RectF on = ViewBtn(view);
    FillRound(rt, RF(on.left, on.top + 4, on.right, on.bottom - 4), 12, T.sidebarSel);
    const wchar_t vg[3] = {0xF0E2, 0xE8FD, 0xE8C0};  // grid, list, columns
    for (int i = 0; i < 3; i++) Glyph(rt, vg[i], ViewBtn(i), 13, view == i ? T.text : T.text2);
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
    if (view == 2) return ColAt(mx, my) == colAct ? RowAt(colAct, my) : -1;  // rows of the active column only
    if (view == 1) {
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
  void SetView(int v) {
    if (view == v) return;
    if (renaming >= 0) CommitRename();
    if (view == 2) { cols.clear(); colAct = 0; hscroll = 0; }  // the active column's folder stays open
    view = v; scroll = 0;
    if (v == 2) ResetCols();
    EnsureVisible();
    Render();
  }
  void SetList(bool l) { SetView(l ? 1 : 0); }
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
      SyncCols();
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
    if (view == 2 && ColAt(mx, my) != colAct) ColClick(mx, my);
    int i = ItemAt(mx, my);
    if (i != sel) { sel = i; SyncCols(); Render(); }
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
           {L"as Icons", L"Ctrl+1", [this] { SetView(0); }, false, true, view == 0}, {L"as List", L"Ctrl+2", [this] { SetView(1); }, false, true, view == 1},
           {L"as Columns", L"Ctrl+3", [this] { SetView(2); }, false, true, view == 2}};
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
    bool inToolbar = my < r.top + TBH && mx > c.left + 80 && mx < r.right - 336;
    bool inSideTop = my < r.top + 40 && mx > r.left + 80 && mx < r.left + SBW;
    return inToolbar || inSideTop ? HTCAPTION : HTCLIENT;
  }
  void OnMouse(UINT m, float mx, float my, WPARAM wp) override {
    RectF r = Win(), c = Content();
    bool lh = InRect(RF(r.left + 16, r.top + 16, r.left + 84, r.top + 36), mx, my);
    int sh = SideAt(mx, my);
    if (lh != lightsHover || sh != sideHot) { lightsHover = lh; sideHot = sh; Render(); }
    if (m == WM_MOUSEWHEEL && view == 2) {  // the column under the cursor scrolls; Shift+wheel pans the strip
      float d = GET_WHEEL_DELTA_WPARAM(wp) / 120.f * 60;
      int k = ColAt(mx, my);
      if (GET_KEYSTATE_WPARAM(wp) & MK_SHIFT) hscroll = std::clamp(hscroll - d, 0.f, std::max(0.f, StripW() - (c.right - c.left)));
      else if (k >= 0) CScroll(k) = std::clamp(CScroll(k) - d, 0.f, ColMaxScroll(k));
      Render(); return;
    }
    if (m == WM_MOUSEWHEEL) {
      scroll = std::clamp(scroll - GET_WHEEL_DELTA_WPARAM(wp) / 120.f * 60, 0.f, MaxScroll());
      Render(); return;
    }
    if (m == WM_RBUTTONUP) { if (InRect(c, mx, my) && my > c.top + (view == 1 ? HDR : 0)) ContextMenu(mx, my); return; }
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
      for (int k = 0; k < 3; k++) if (InRect(ViewBtn(k), mx, my)) { SetView(k); return; }
      bool sf = InRect(RXYWH(r.right - 200, r.top + 10, 186, 32), mx, my);
      if (sf != searchFocus) { searchFocus = sf; Render(); }
      if (view == 2) { if (InRect(c, mx, my)) { ColClick(mx, my); PressAt(mx, my, sel); } return; }
      int i = ItemAt(mx, my);
      if (InRect(Rows(), mx, my) && i != sel) { sel = i; Render(); }
      PressAt(mx, my, i);
    }
    if (m == WM_LBUTTONUP) press = -1;
    if (m == WM_MOUSEMOVE && press >= 0 && (wp & MK_LBUTTON) && renaming < 0 && DragBeyondThreshold(mx - pressX, my - pressY)) {
      int i = press;
      press = -1;
      if (i >= 0 && i < (int)shown.size() && !fake) {
        dragPath = shown[i].path;
        DragFiles(hwnd, {dragPath});
        dragPath.clear();
        Reload();
      }
      return;
    }
    if (m == WM_LBUTTONDBLCLK && renaming < 0) Open(ItemAt(mx, my));
  }
  void PressAt(float mx, float my, int i) { press = i; pressX = mx; pressY = my; }
  // Drop target under a screen point: a folder or program row/icon, a sidebar location, else the folder on show.
  DropSpot DropAt(float sx, float sy) {
    float mx = sx - x, my = sy - y;
    int hot = -1, sb = SideAt(mx, my);
    DropSpot d;
    if (!InRect(Win(), mx, my) || fake) d = {};
    else if (sb >= 0 && !side[sb].key.empty()) d = {side[sb].key.size() <= 3 ? side[sb].key : KnownPath(side[sb].key)};
    else {
      std::wstring folder = path;
      const FItem* it = nullptr;
      if (view == 2) {
        int k = ColAt(mx, my);
        if (k >= 0) { folder = k == colAct ? path : cols[k].path; int r = RowAt(k, my); if (r >= 0) it = &CItems(k)[r]; }
      } else if (InRect(Rows(), mx, my)) {
        hot = ItemAt(mx, my);
        if (hot >= 0) it = &shown[hot];
      }
      bool into = it && (it->dir || IsAppFile(it->name)) && _wcsicmp(it->path.c_str(), dragPath.c_str());
      if (!into) hot = -1;
      d = {into ? it->path : folder};
      d.dropped = [this] { SetTimer(hwnd, 7, 500, nullptr); };  // the shell may still be copying: look again shortly
    }
    if (hot != dropHot || sb != sideHot) { dropHot = hot; sideHot = sb; Render(); }
    return d;
  }
  void DropLeave() { if (dropHot >= 0 || sideHot >= 0) { dropHot = sideHot = -1; Render(); } }
  void OnTimer(UINT_PTR id) override { if (id == 7) { KillTimer(hwnd, 7); Reload(); } }
  void Zoom() {
    if (!zoomed) {
      GetWindowRect(hwnd, &restore);
      // Fill the work area of the monitor Finder is on; on the main display the menu bar and Dock reserve theirs.
      MONITORINFO mi{sizeof(mi)};
      GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi);
      float sc = Sc(), l = mi.rcWork.left / sc, t = mi.rcWork.top / sc, r = mi.rcWork.right / sc, b = mi.rcWork.bottom / sc;
      Move(l - M, t + 4 - M, r - l + M * 2, b - t - 24 + M * 2);
      zoomed = true;
    } else {
      float sc = Sc();
      Move(restore.left / sc, restore.top / sc, (restore.right - restore.left) / sc, (restore.bottom - restore.top) / sc);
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
        case '1': SetView(0); return true;
        case '2': SetView(1); return true;
        case '3': SetView(2); return true;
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
      ApplyFilter(); sel = -1; SyncCols(); Render(); return;
    }
    if (m != WM_KEYDOWN) return;
    int step = view ? 1 : Cols(), n = (int)shown.size();
    if (wp == VK_RETURN) Open(sel);
    else if (wp == VK_BACK || (wp == VK_UP && (GetKeyState(VK_CONTROL) & 0x8000))) {
      size_t p = path.find_last_of(L'\\', path.size() - 2);
      if (p != std::wstring::npos) Navigate(path.substr(0, p + (p == 2 ? 1 : 0)));
    }
    else if (view == 2) ColKey(wp);
    else if (n) {
      if (!view && wp == VK_RIGHT) sel = std::min(n - 1, sel + 1);
      if (!view && wp == VK_LEFT) sel = std::max(0, sel - 1);
      if (wp == VK_DOWN) sel = std::min(n - 1, sel < 0 ? 0 : sel + step);
      if (wp == VK_UP) sel = std::max(0, sel - step);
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
  if (!f) {
    s_finders.push_back(std::make_unique<Finder>());
    f = s_finders.back().get();
    f->followDpi = true;  // dragged between displays, it takes each display's scale
    f->Create(0, true);
    DropRegister(f->hwnd, [f](float sx, float sy, HWND) { return f->DropAt(sx, sy); }, [f] { f->DropLeave(); });
  }
  float n = (float)FinderCount();
  f->dpiScale = 0;  // new windows open on the main display, also a hidden one last used on another display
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
bool FinderListView(HWND h) { Finder* f = FinderOf(h); return f && f->view == 1; }
int FinderViewMode(HWND h) { Finder* f = FinderOf(h); return f ? f->view : -1; }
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
    case FinderCmd::Columns: f->SetView(2); break;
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

// ---------- Desktop icons ----------
// macOS: the Desktop folder's items sit on the main display's wallpaper in a grid that fills from the top right,
// down each column, then leftwards. Every item keeps the slot it was put in (saved by name), new items take the next
// free slot, and Clean Up re-packs them. Windows merges the Public desktop in, so its items show too.
static const float kDeskCellW = 100, kDeskCellH = 104, kDeskTop = 10, kDeskRight = 12, kDeskIcon = 64;
RectF DeskCell(RectF a, int col, int row) {
  float r = a.right - kDeskRight - col * kDeskCellW, t = a.top + kDeskTop + row * kDeskCellH;
  return RF(r - kDeskCellW, t, r, t + kDeskCellH);
}
int DeskRowsIn(RectF a) { return std::max(1, int((a.bottom - a.top - kDeskTop) / kDeskCellH)); }
static int DeskColsIn(RectF a) { return std::max(1, int((a.right - a.left - kDeskRight) / kDeskCellW)); }
bool g_deskSnap = false;  // --desktop-icons: snapshots draw sample desktop icons (never the real Desktop folder)
// Show Desktop Icons: LarpOS's own choice once made (HKCU\Software\LarpOS\ShowDesktopIcons), else Windows' desktop
// View > Show desktop icons (Explorer\Advanced\HideIcons), so a clean Windows desktop stays clean. -1 = value missing.
bool DeskIconsShownPref(int own, int winHideIcons) { return own >= 0 ? own != 0 : winHideIcons != 1; }
static int RegDword(const wchar_t* key, const wchar_t* name) {
  DWORD v = 0, sz = sizeof(v);
  return RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_REG_DWORD, nullptr, &v, &sz) == ERROR_SUCCESS ? (int)v : -1;
}


struct DeskIcons {
  struct Item : FItem { std::wstring label; int col = -1, row = -1; };
  Surface* s = nullptr;
  std::vector<Item> items;
  std::wstring dirs[2];             // the user's Desktop (new folders and drops go here) and the Public one
  HANDLE watch[2] = {};
  std::map<std::wstring, POINT> saved;  // lower-case path -> slot (x = column from the right, y = row)
  int sel = -1, dropHot = -1, press = -1, dragItem = -1;
  float pressX = 0, pressY = 0;
  bool active = false, fake = false, persist = true;
  bool shown = true, stale = false;  // stale: the folders changed while the icons were hidden
  POINT pending{-1, -1};            // slot for the next items that arrive from a drop on empty desktop
  ULONGLONG pendingAt = 0;
  int renaming = -1, rcur = 0;
  std::wstring rtext;
  bool rfresh = false, swallowChar = false;
  std::map<std::wstring, ID2D1Bitmap*> icons;
  D2DRT* iconRT = nullptr;

  RectF Area() const {
    float sw = s ? s->w : G.sw(), sh = s ? s->h : G.sh();
    float top = MenuBarHeight(), bottom = sh - 90;
    MONITORINFO mi{sizeof(mi)};
    if (!g_snapshot && GetMonitorInfoW(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi)) {
      top = std::max(top, (mi.rcWork.top - mi.rcMonitor.top) / G.scale);
      bottom = (mi.rcWork.bottom - mi.rcMonitor.top) / G.scale;
    }
    return RF(0, top, sw, bottom);
  }
  static std::wstring Key(const std::wstring& p) { std::wstring k = p; for (auto& c : k) c = towlower(c); return k; }
  static std::wstring File() {
    wchar_t d[MAX_PATH]; ExpandEnvironmentStringsW(L"%APPDATA%\\LarpOS", d, MAX_PATH);
    CreateDirectoryW(d, nullptr);
    return std::wstring(d) + L"\\desktop-icons.txt";
  }
  void LoadSaved() {
    saved.clear();
    if (!persist) return;
    FILE* f = nullptr;
    if (_wfopen_s(&f, File().c_str(), L"rt, ccs=UTF-8") || !f) return;
    wchar_t line[MAX_PATH * 2];
    while (fgetws(line, MAX_PATH * 2, f)) {
      int c = 0, r = 0, n = 0;
      if (swscanf_s(line, L"%d\t%d\t%n", &c, &r, &n) < 2 || !n) continue;
      std::wstring p = line + n;
      while (!p.empty() && (p.back() == L'\n' || p.back() == L'\r')) p.pop_back();
      if (!p.empty()) saved[Key(p)] = POINT{c, r};
    }
    fclose(f);
  }
  void Save() {
    if (!persist) return;
    FILE* f = nullptr;
    if (_wfopen_s(&f, File().c_str(), L"wt, ccs=UTF-8") || !f) return;
    for (auto& it : items) {
      auto k = saved.find(Key(it.path));
      if (k != saved.end()) fwprintf(f, L"%d\t%d\t%s\n", (int)k->second.x, (int)k->second.y, it.path.c_str());
    }
    fclose(f);
  }
  std::vector<Item> Scan() const {
    std::vector<Item> v;
    if (fake) {
      FILETIME now; GetSystemTimeAsFileTime(&now);
      const wchar_t* n[] = {L"Projects", L"Q4 Roadmap.pdf", L"Screenshot 2026-12-20 at 3.02 PM.png", L"Budget.xlsx", L"Notes.txt"};
      for (int i = 0; i < 5; i++) { Item it; it.name = it.label = n[i]; it.path = L"C:\\Users\\You\\Desktop\\" + it.name; it.dir = i == 0; it.mtime = now; v.push_back(it); }
      return v;
    }
    for (auto& d : dirs) {
      if (d.empty()) continue;
      WIN32_FIND_DATAW fd;
      HANDLE h = FindFirstFileW((d + L"\\*").c_str(), &fd);
      if (h == INVALID_HANDLE_VALUE) continue;
      do {
        std::wstring n = fd.cFileName;
        if (n == L"." || n == L".." || (fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM))) continue;
        if (!_wcsicmp(n.c_str(), L"desktop.ini")) continue;
        Item it;
        it.name = n; it.path = d + L"\\" + n; it.dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        it.mtime = fd.ftLastWriteTime; it.size = (ULONGLONG)fd.nFileSizeHigh << 32 | fd.nFileSizeLow;
        // Explorer hides the extension of shortcuts even with extensions shown; macOS aliases show only the name.
        size_t dot = n.find_last_of(L'.');
        std::wstring ext = dot == std::wstring::npos ? L"" : Key(n.substr(dot));
        it.label = !it.dir && (ext == L".lnk" || ext == L".url") ? n.substr(0, dot) : n;
        v.push_back(it);
      } while (FindNextFileW(h, &fd) && v.size() < 500);
      FindClose(h);
    }
    std::sort(v.begin(), v.end(), [](const Item& a, const Item& b) { return _wcsicmp(a.label.c_str(), b.label.c_str()) < 0; });
    return v;
  }
  // Gives every item a slot: its saved one if still on screen and free, else the next free slot (column by column
  // from the right), starting at the pending drop slot for items that just arrived.
  void Place() {
    RectF a = Area();
    int rows = DeskRowsIn(a), cols = DeskColsIn(a);
    std::vector<char> used((size_t)rows * cols, 0);
    auto at = [&](int c, int r) -> char& { return used[(size_t)c * rows + r]; };
    // A saved slot outside today's grid (the Dock or a smaller screen took the space) is kept for when it returns.
    std::map<std::wstring, POINT> offGrid;
    for (auto& it : items) {
      it.col = it.row = -1;
      auto f = saved.find(Key(it.path));
      if (f == saved.end()) continue;
      int c = f->second.x, r = f->second.y;
      if (c >= 0 && r >= 0 && c < cols && r < rows) { if (!at(c, r)) { it.col = c; it.row = r; at(c, r) = 1; } }
      else offGrid[Key(it.path)] = f->second;
    }
    bool usePending = pending.x >= 0 && GetTickCount64() - pendingAt < 15000;
    for (auto& it : items) {
      if (it.col >= 0) continue;
      bool fresh = !saved.count(Key(it.path));
      int start = usePending && fresh && pending.x < cols && pending.y < rows ? pending.x * rows + pending.y : 0;
      for (int k = 0; k < rows * cols; k++) {
        int idx = (start + k) % (rows * cols), c = idx / rows, r = idx % rows;
        if (!at(c, r)) { it.col = c; it.row = r; at(c, r) = 1; break; }
      }
    }
    std::map<std::wstring, POINT> now;
    for (auto& it : items) if (it.col >= 0) now[Key(it.path)] = POINT{it.col, it.row};
    for (auto& [k, p] : offGrid) now[k] = p;
    bool changed = now.size() != saved.size();
    for (auto& [k, p] : now) { auto f = saved.find(k); if (f == saved.end() || f->second.x != p.x || f->second.y != p.y) changed = true; }
    saved = std::move(now);
    if (changed) Save();
  }
  void Reload() {
    std::wstring keep = sel >= 0 && sel < (int)items.size() ? items[sel].path : L"";
    if (renaming >= 0) return;  // the field stays; the watcher fires again after the rename
    items = Scan();
    Place();
    sel = -1;
    for (int i = 0; i < (int)items.size(); i++) if (!_wcsicmp(items[i].path.c_str(), keep.c_str())) sel = i;
    dropHot = -1;
    Redraw();
  }
  RectF IconRect(const Item& it, RectF a) const {
    RectF c = DeskCell(a, it.col, it.row);
    float cx = (c.left + c.right) / 2;
    return RXYWH(cx - kDeskIcon / 2, c.top + 6, kDeskIcon, kDeskIcon);
  }
  // The label as macOS draws it: up to two centred lines, ellipsis after that.
  void Label(const std::wstring& t, float maxW, Com<IDWriteTextLayout>& l) const {
    IDWriteTextFormat* f = Font(12, W::Medium);
    if (!f || FAILED(G.dw->CreateTextLayout(t.c_str(), (UINT32)t.size(), f, maxW, 34, &l))) return;
    l->SetWordWrapping(DWRITE_WORD_WRAPPING_EMERGENCY_BREAK);
    l->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    l->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
  }
  RectF LabelBox(const Item& it, RectF a, IDWriteTextLayout* l) const {
    RectF ir = IconRect(it, a);
    float cx = (ir.left + ir.right) / 2, tw = kDeskCellW - 8, th = 16;
    if (l) { DWRITE_TEXT_METRICS m{}; l->GetMetrics(&m); tw = std::min(kDeskCellW - 4, m.width + 10); th = std::min(34.f, m.height) + 2; }
    return RF(cx - tw / 2, ir.bottom + 4, cx + tw / 2, ir.bottom + 4 + th);
  }
  int HitTest(float mx, float my) {
    if (!shown) return -1;
    RectF a = Area();
    for (int i = 0; i < (int)items.size(); i++) {
      if (items[i].col < 0) continue;
      RectF ir = IconRect(items[i], a);
      if (InRect(RF(ir.left - 4, ir.top - 4, ir.right + 4, ir.bottom + 4), mx, my)) return i;
      Com<IDWriteTextLayout> l; Label(items[i].label, kDeskCellW - 8, l);
      if (InRect(LabelBox(items[i], a, l), mx, my)) return i;
    }
    return -1;
  }
  POINT SlotAt(float mx, float my) const {
    RectF a = Area();
    int rows = DeskRowsIn(a), cols = DeskColsIn(a);
    int c = (int)std::floor((a.right - kDeskRight - mx) / kDeskCellW), r = (int)std::floor((my - a.top - kDeskTop) / kDeskCellH);
    return POINT{std::clamp(c, 0, cols - 1), std::clamp(r, 0, rows - 1)};
  }
  // Puts item i in slot p, or the free slot nearest to it when another item sits there (snap to grid).
  void MoveTo(int i, POINT p) {
    if (i < 0 || i >= (int)items.size()) return;
    RectF a = Area();
    int rows = DeskRowsIn(a), cols = DeskColsIn(a);
    auto taken = [&](int c, int r) { for (int k = 0; k < (int)items.size(); k++) if (k != i && items[k].col == c && items[k].row == r) return true; return false; };
    POINT best = p;
    if (taken(p.x, p.y)) {
      float bd = 1e9f;
      for (int c = 0; c < cols; c++) for (int r = 0; r < rows; r++) {
        if (taken(c, r)) continue;
        float d = std::hypot((c - p.x) * kDeskCellW, (r - p.y) * kDeskCellH);
        if (d < bd) { bd = d; best = POINT{c, r}; }
      }
      if (bd == 1e9f) return;
    }
    items[i].col = best.x; items[i].row = best.y;
    saved[Key(items[i].path)] = best;
    Save();
    sel = i;
    Redraw();
  }
  // Clean Up: re-pack every item into the grid in the given order (0 = current order, 1 name, 2 kind, 3 date).
  void CleanUp(int by) {
    std::vector<int> order(items.size());
    for (int i = 0; i < (int)order.size(); i++) order[i] = i;
    auto ext = [&](int i) { auto& n = items[i].name; return items[i].dir ? std::wstring() : Key(n.substr(std::min(n.size(), n.find_last_of(L'.')))); };
    std::stable_sort(order.begin(), order.end(), [&](int x, int y) {
      auto& A = items[x]; auto& B = items[y];
      if (by == 1) return _wcsicmp(A.label.c_str(), B.label.c_str()) < 0;
      if (by == 2) { if (A.dir != B.dir) return A.dir; int c = ext(x).compare(ext(y)); return c ? c < 0 : _wcsicmp(A.label.c_str(), B.label.c_str()) < 0; }
      if (by == 3) return CompareFileTime(&A.mtime, &B.mtime) > 0;
      return A.col != B.col ? A.col < B.col : A.row < B.row;
    });
    std::wstring keep = sel >= 0 && sel < (int)items.size() ? items[sel].path : L"";
    std::vector<Item> v;
    for (int i : order) v.push_back(items[i]);
    items = std::move(v);
    saved.clear();
    pending = POINT{-1, -1};
    Place();
    sel = -1;
    for (int i = 0; i < (int)items.size(); i++) if (items[i].path == keep) sel = i;
    Redraw();
  }
  ID2D1Bitmap* IconFor(D2DRT* rt, const Item& it) {
    if (iconRT != rt) { icons.clear(); iconRT = rt; }
    std::wstring ext = Key(it.name.substr(std::min(it.name.size(), it.name.find_last_of(L'.'))));
    bool perFile = ext == L".exe" || ext == L".lnk" || ext == L".ico" || ext == L".url";
    std::wstring key = perFile ? it.path : ext;
    auto f = icons.find(key);
    if (f != icons.end()) return f->second;
    ID2D1Bitmap* b = nullptr;
    SHFILEINFOW fi{};
    if (!fake && SHGetFileInfoW(perFile ? it.path.c_str() : (L"x" + ext).c_str(), FILE_ATTRIBUTE_NORMAL, &fi, sizeof(fi),
                                SHGFI_SYSICONINDEX | (perFile ? 0 : SHGFI_USEFILEATTRIBUTES)))
      if (HICON hi = SysIconLarge(fi.iIcon)) { b = HIconBitmap(rt, hi); DestroyIcon(hi); }
    icons[key] = b;
    return b;
  }
  void Paint(D2DRT* rt) {
    if (!shown) return;
    RectF a = Area();
    for (int i = 0; i < (int)items.size(); i++) {
      auto& it = items[i];
      if (it.col < 0) continue;
      RectF ir = IconRect(it, a);
      bool hi = i == sel || i == dropHot;
      if (hi) FillRound(rt, RF(ir.left - 5, ir.top - 5, ir.right + 5, ir.bottom + 5), 8, D2D1::ColorF(0, 0, 0, 0.30f));
      if (it.dir) DrawFolder(rt, ir);
      else if (auto* bm = IconFor(rt, it)) rt->DrawBitmap(bm, RF(ir.left + 2, ir.top + 2, ir.right - 2, ir.bottom - 2), 1, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
      else DrawIcon(rt, Icon::Document, ir);
      if (i == renaming) { PaintRename(rt, RF(ir.left - 14, ir.bottom + 4, ir.right + 14, ir.bottom + 22)); continue; }
      Com<IDWriteTextLayout> l; Label(it.label, kDeskCellW - 8, l);
      if (!l) continue;
      RectF lb = LabelBox(it, a, l);
      // Selected: white on the accent colour (grey while LarpOS's Finder isn't in front), as on macOS.
      if (hi) FillRound(rt, lb, 5, i == sel && active ? T.accent : D2D1::ColorF(0.45f, 0.45f, 0.47f, 0.85f));
      D2D1_POINT_2F o = D2D1::Point2F((lb.left + lb.right) / 2 - (kDeskCellW - 8) / 2, lb.top + 1);
      // macOS's soft dark halo keeps white labels legible on bright wallpaper; a few offset passes stand in for a blur.
      if (!hi) for (auto d : {D2D1::Point2F(0, 1.5f), D2D1::Point2F(-0.8f, 0.8f), D2D1::Point2F(0.8f, 0.8f), D2D1::Point2F(0, 0)})
        rt->DrawTextLayout(D2D1::Point2F(o.x + d.x, o.y + d.y), l, Brush(rt, D2D1::ColorF(0, 0, 0, 0.42f)));
      rt->DrawTextLayout(o, l, Brush(rt, D2D1::ColorF(1, 1, 1)));
    }
  }
  void PaintRename(D2DRT* rt, RectF box) {
    float tw = std::min(box.right - box.left, TextWidth(rtext, 12) + 10);
    float cx = (box.left + box.right) / 2;
    RectF f = RF(cx - tw / 2, box.top, cx + tw / 2, box.bottom);
    FillRound(rt, f, 4, T.dark ? RGBAf(0x1E1E1E) : D2D1::ColorF(1, 1, 1));
    StrokeRound(rt, f, 4, T.accent, 2);
    float tx = f.left + 5;
    if (rfresh) {
      size_t dot = rtext.find_last_of(L'.');
      std::wstring base = rtext.substr(0, dot == std::wstring::npos || dot == 0 ? rtext.size() : dot);
      rt->FillRectangle(RF(tx, f.top + 2, tx + TextWidth(base, 12), f.bottom - 2), Brush(rt, D2D1::ColorF(T.accent.r, T.accent.g, T.accent.b, 0.35f)));
    }
    Text(rt, rtext, RF(tx, f.top, f.right + 40, f.bottom), 12, T.text);
    if (!rfresh) {
      float x0 = tx + TextWidth(rtext.substr(0, rcur), 12);
      rt->FillRectangle(RF(x0, f.top + 3, x0 + 1, f.bottom - 3), Brush(rt, T.text));
    }
  }
  // Hidden icons keep their files, slots and folder watch; the desktop becomes plain wallpaper that takes no drops.
  void SetShown(bool v) {
    if (v == shown) return;
    if (!v && renaming >= 0) CommitRename();
    shown = v;
    sel = dropHot = press = -1;
    if (persist) {
      DWORD d = v ? 1 : 0;
      RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\LarpOS", L"ShowDesktopIcons", REG_DWORD, &d, sizeof(d));
    }
    if (v && (stale || items.empty()) && !fake) { stale = false; Reload(); return; }
    Redraw();
  }
  bool HasSel() const { return sel >= 0 && sel < (int)items.size() && !fake; }
  HWND Hwnd() const { return s ? s->hwnd : nullptr; }
  void Redraw() { if (s) s->Render(); }
  void Open(int i) { if (i >= 0 && i < (int)items.size() && !fake) { if (items[i].dir) OpenFinder(items[i].path); else Launch(items[i].path); } }
  void Trash() {
    if (!HasSel()) return;
    std::wstring from = items[sel].path; from.push_back(0);
    SHFILEOPSTRUCTW op{Hwnd(), FO_DELETE, from.c_str(), nullptr, FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_WANTNUKEWARNING};
    if (SHFileOperationW(&op) == 0 && !op.fAnyOperationsAborted) { sel = -1; Reload(); }
  }
  void Copy() { if (HasSel()) SetClipboardFiles(Hwnd(), {items[sel].path}); }
  void Paste() {
    if (fake || dirs[0].empty() || !IsClipboardFormatAvailable(CF_HDROP) || !OpenClipboard(Hwnd())) return;
    std::wstring from;
    if (HDROP hd = (HDROP)GetClipboardData(CF_HDROP)) {
      UINT n = DragQueryFileW(hd, 0xFFFFFFFF, nullptr, 0);
      for (UINT i = 0; i < n; i++) { wchar_t f[MAX_PATH * 4]; if (DragQueryFileW(hd, i, f, MAX_PATH * 4)) { from += f; from.push_back(0); } }
    }
    DWORD eff = DROPEFFECT_COPY;
    if (HANDLE e = GetClipboardData(RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT)))
      if (auto* p = (DWORD*)GlobalLock(e)) { eff = *p; GlobalUnlock(e); }
    CloseClipboard();
    if (from.empty()) return;
    std::wstring to = dirs[0]; to.push_back(0);
    SHFILEOPSTRUCTW op{Hwnd(), UINT((eff & DROPEFFECT_MOVE) ? FO_MOVE : FO_COPY), from.c_str(), to.c_str(), FOF_ALLOWUNDO | FOF_RENAMEONCOLLISION};
    SHFileOperationW(&op);
    Reload();
  }
  void NewFolder() {
    if (fake || dirs[0].empty()) return;
    std::wstring name = L"untitled folder";
    for (int k = 2; GetFileAttributesW((dirs[0] + L"\\" + name).c_str()) != INVALID_FILE_ATTRIBUTES && k < 1000; k++) name = L"untitled folder " + std::to_wstring(k);
    if (!CreateDirectoryW((dirs[0] + L"\\" + name).c_str(), nullptr)) { MessageBeep(MB_ICONWARNING); return; }
    Reload();
    for (int i = 0; i < (int)items.size(); i++) if (items[i].path == dirs[0] + L"\\" + name) sel = i;
    StartRename();
  }
  void Info() { if (!fake) SHObjectProperties(Hwnd(), SHOP_FILEPATH, (HasSel() ? items[sel].path : dirs[0]).c_str(), nullptr); }
  void StartRename() {
    if (!HasSel()) return;
    renaming = sel; rtext = items[sel].label; rcur = (int)rtext.size(); rfresh = true;
    Redraw();
  }
  void CommitRename() {
    int i = renaming;
    renaming = -1;
    if (i < 0 || i >= (int)items.size()) { Redraw(); return; }
    std::wstring nn = rtext;
    while (!nn.empty() && nn.back() == L' ') nn.pop_back();
    if (nn.empty() || nn == items[i].label || nn.find_first_of(L"\\/:*?\"<>|") != std::wstring::npos) {
      if (!nn.empty() && nn != items[i].label) MessageBeep(MB_ICONWARNING);
      Redraw();
      return;
    }
    std::wstring hidden = items[i].name.substr(items[i].label.size());  // ".lnk" / ".url" kept off the label
    std::wstring dir = items[i].path.substr(0, items[i].path.find_last_of(L'\\'));
    std::wstring to = dir + L"\\" + nn + hidden;
    if (!MoveFileW(items[i].path.c_str(), to.c_str())) { MessageBeep(MB_ICONWARNING); Redraw(); return; }
    POINT slot{items[i].col, items[i].row};
    saved.erase(Key(items[i].path));
    saved[Key(to)] = slot;  // the renamed item stays where it was
    items[i].path = to;
    Save();
    Reload();
  }
  void RenameKey(UINT m, WPARAM wp) {
    size_t dot = rtext.find_last_of(L'.');
    std::wstring ext = dot == std::wstring::npos || dot == 0 ? L"" : rtext.substr(dot);
    if (m == WM_KEYDOWN) {
      if (wp == VK_LEFT || wp == VK_RIGHT || wp == VK_HOME || wp == VK_END || wp == VK_DELETE) {
        if (rfresh) { rcur = int(rtext.size() - ext.size()); rfresh = false; if (wp == VK_LEFT || wp == VK_RIGHT) { Redraw(); return; } }
        if (wp == VK_LEFT) rcur = std::max(0, rcur - 1);
        if (wp == VK_RIGHT) rcur = std::min((int)rtext.size(), rcur + 1);
        if (wp == VK_HOME) rcur = 0;
        if (wp == VK_END) rcur = (int)rtext.size();
        if (wp == VK_DELETE && rcur < (int)rtext.size()) rtext.erase(rcur, 1);
        Redraw();
      }
      return;
    }
    if (m != WM_CHAR) return;
    if (wp == 13) { CommitRename(); return; }
    if (wp == 27) { renaming = -1; Redraw(); return; }
    if (rfresh && (wp == 8 || wp >= 32)) { rtext = ext; rcur = 0; rfresh = false; if (wp == 8) { Redraw(); return; } }
    if (wp == 8) { if (rcur > 0) rtext.erase(--rcur, 1); }
    else if (wp >= 32) rtext.insert(rtext.begin() + rcur++, (wchar_t)wp);
    Redraw();
  }
  void ContextMenu(float mx, float my) {
    int i = HitTest(mx, my);
    if (i != sel) { sel = i; Redraw(); }
    float sx = s->x + mx, sy = s->y + my;
    std::vector<MenuItem> m;
    MenuItem show{L"Show Desktop Icons", L"", [this] { SetShown(!shown); }, false, true, shown};
    if (!shown) {  // nothing to arrange or paste onto: only the wallpaper items and the way back
      m = {show, {L"", L"", nullptr, true},
           {L"New Finder Window", L"", [] { OpenFinder(); }},
           {T.dark ? L"Use Light Appearance" : L"Use Dark Appearance", L"", [] { ApplyTheme(!T.dark); RegenerateWallpaper(); RenderAll(); }},
           {L"Change Wallpaper\u2026", L"", [] { Launch(L"ms-settings:personalization-background"); }},
           {L"", L"", nullptr, true},
           {L"About This PC", L"", [] { ShowAbout(); }}};
    } else if (i >= 0) {
      m = {{L"Open", L"Enter", [this] { Open(sel); }},
           {L"Show in File Explorer", L"", [this] { if (HasSel()) Launch(L"explorer.exe", L"/select,\"" + items[sel].path + L"\""); }},
           {L"", L"", nullptr, true},
           {L"Get Info", L"Alt+Enter", [this] { Info(); }}, {L"Rename", L"F2", [this] { StartRename(); }},
           {L"Copy", L"Ctrl+C", [this] { Copy(); }}, {L"", L"", nullptr, true},
           {L"Move to Trash", L"Delete", [this] { Trash(); }}};
    } else {
      m = {{L"New Folder", L"Ctrl+Shift+N", [this] { NewFolder(); }},
           {L"Paste", L"Ctrl+V", [this] { Paste(); }, false, !fake && IsClipboardFormatAvailable(CF_HDROP)},
           {L"", L"", nullptr, true},
           {L"Get Info", L"Alt+Enter", [this] { Info(); }},
           {L"Change Wallpaper\u2026", L"", [] { Launch(L"ms-settings:personalization-background"); }},
           {L"", L"", nullptr, true},
           {L"Clean Up", L"", [this] { CleanUp(0); }},
           {L"Clean Up by Name", L"", [this] { CleanUp(1); }},
           {L"Clean Up by Kind", L"", [this] { CleanUp(2); }},
           {L"Clean Up by Date Modified", L"", [this] { CleanUp(3); }},
           show,
           {L"", L"", nullptr, true},
           {L"New Finder Window", L"", [] { OpenFinder(); }},
           {T.dark ? L"Use Light Appearance" : L"Use Dark Appearance", L"", [] { ApplyTheme(!T.dark); RegenerateWallpaper(); RenderAll(); }},
           {L"About This PC", L"", [] { ShowAbout(); }}};
    }
    ShowMenu(sx, sy, m, 200);
  }
  // Clicking the desktop brings LarpOS's Finder forward, as on macOS, so the icons get the keyboard.
  void TakeFocus() {
    if (!g_snapshot && s && s->hwnd && GetForegroundWindow() != s->hwnd) SetForegroundWindow(s->hwnd);
  }
  bool Mouse(UINT m, float mx, float my, WPARAM wp) {
    if (!shown) {  // no icons to key or select, so a click leaves the app in front where it is
      if (m == WM_LBUTTONDOWN) CloseMenu();
      if (m == WM_RBUTTONUP) { CloseMenu(); ContextMenu(mx, my); }
      return true;
    }
    if (m == WM_LBUTTONDOWN) {
      CloseMenu();
      int i = HitTest(mx, my);
      if (renaming >= 0 && i != renaming) CommitRename();
      TakeFocus();
      if (i != sel) { sel = i; Redraw(); }
      press = i; pressX = mx; pressY = my;
      return true;
    }
    if (m == WM_MOUSEMOVE && press >= 0 && (wp & MK_LBUTTON) && renaming < 0 && DragBeyondThreshold(mx - pressX, my - pressY)) {
      int i = press;
      press = -1;
      dragItem = i;
      std::wstring path = items[i].path;
      DragFiles(s->hwnd, {path});
      dragItem = -1;
      Reload();  // the watcher would catch a move too; this repaints the icon that left at once
      return true;
    }
    if (m == WM_LBUTTONUP) { press = -1; return true; }
    if (m == WM_LBUTTONDBLCLK) { int i = HitTest(mx, my); if (i >= 0 && renaming < 0) Open(i); return true; }
    if (m == WM_RBUTTONUP) { CloseMenu(); if (renaming >= 0) CommitRename(); TakeFocus(); ContextMenu(mx, my); return true; }
    return false;
  }
  // Arrow keys walk the grid: up/down within a column, left/right to the neighbouring column's same row.
  void Step(int dc, int dr) {
    if (items.empty()) return;
    if (sel < 0) { sel = 0; for (int i = 0; i < (int)items.size(); i++) if (items[i].col < items[sel].col || (items[i].col == items[sel].col && items[i].row < items[sel].row)) sel = i; Redraw(); return; }
    int c0 = items[sel].col, r0 = items[sel].row, best = -1;
    float bd = 1e9f;
    for (int i = 0; i < (int)items.size(); i++) {
      if (i == sel || items[i].col < 0) continue;
      int dcol = items[i].col - c0, drow = items[i].row - r0;
      if (dc && (dcol * dc <= 0)) continue;
      if (dr && (dcol != 0 || drow * dr <= 0)) continue;
      float d = std::abs(dcol) * 3.f + std::abs(drow);
      if (d < bd) { bd = d; best = i; }
    }
    if (best >= 0) { sel = best; Redraw(); }
  }
  void OnKey(UINT m, WPARAM wp) {
    if (!shown) return;
    if (renaming >= 0) { RenameKey(m, wp); return; }
    bool ctrl = GetKeyState(VK_CONTROL) & 0x8000, shift = GetKeyState(VK_SHIFT) & 0x8000;
    if (m == WM_CHAR) { if (swallowChar) swallowChar = false; return; }
    if (m == WM_SYSKEYDOWN) { if (wp == VK_RETURN) Info(); return; }
    if (m != WM_KEYDOWN) return;
    swallowChar = ctrl;
    if (ctrl && shift && wp == 'N') { NewFolder(); return; }
    if (ctrl && wp == 'C') { Copy(); return; }
    if (ctrl && wp == 'V') { Paste(); return; }
    if (ctrl && wp == 'N') { OpenFinder(); return; }
    if (ctrl) return;
    switch (wp) {
      case VK_RETURN: Open(sel); break;
      case VK_F2: StartRename(); break;
      case VK_DELETE: Trash(); break;
      case VK_F5: Reload(); break;
      case VK_ESCAPE: if (sel >= 0) { sel = -1; Redraw(); } break;
      case VK_UP: Step(0, -1); break;
      case VK_DOWN: Step(0, 1); break;
      case VK_LEFT: Step(1, 0); break;   // columns count from the right edge
      case VK_RIGHT: Step(-1, 0); break;
    }
  }
  void SetDropHot(int i) { if (i != dropHot) { dropHot = i; Redraw(); } }
  DropSpot Drop(float sx, float sy, HWND src) {
    if (!shown) return {};  // files dropped here would vanish into a folder nobody can see
    float mx = sx - s->x, my = sy - s->y;
    int i = HitTest(mx, my);
    int self = src && src == s->hwnd ? dragItem : -1;
    if (i >= 0 && i != self && (items[i].dir || IsAppFile(items[i].name))) { SetDropHot(i); return {items[i].path}; }
    SetDropHot(-1);
    POINT slot = SlotAt(mx, my);
    if (self >= 0) return {L"", false, [this, self, slot] { MoveTo(self, slot); }};
    DropSpot d{dirs[0]};
    d.dropped = [this, slot] { pending = slot; pendingAt = GetTickCount64(); };
    return d;
  }
  void Watch() {
    for (int k = 0; k < 2; k++) {
      if (watch[k] && watch[k] != INVALID_HANDLE_VALUE) FindCloseChangeNotification(watch[k]);
      watch[k] = dirs[k].empty() ? nullptr : FindFirstChangeNotificationW(dirs[k].c_str(), FALSE, FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME);
    }
  }
  void Tick() {
    bool changed = false;
    for (auto& w : watch)
      if (w && w != INVALID_HANDLE_VALUE && WaitForSingleObject(w, 0) == WAIT_OBJECT_0) { changed = true; FindNextChangeNotification(w); }
    if (changed && !shown) stale = true;
    else if (changed && press < 0 && dragItem < 0) Reload();
  }
};
static DeskIcons s_deskIcons;
static const UINT_PTR kDeskWatchTimer = 0xD35C;

void DeskIconsAttach(Surface* desk) {
  auto& d = s_deskIcons;
  d.s = desk;
  d.fake = g_snapshot;
  d.persist = !g_snapshot;
  if (g_snapshot) { if (g_deskSnap) { d.items = d.Scan(); d.Place(); d.sel = 1; d.active = true; } return; }
  d.shown = DeskIconsShownPref(RegDword(L"Software\\LarpOS", L"ShowDesktopIcons"),
                               RegDword(L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced", L"HideIcons"));
  d.dirs[0] = KnownPath(L"desktop");
  wchar_t pub[MAX_PATH] = L"";
  if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_COMMON_DESKTOPDIRECTORY, nullptr, 0, pub)) && _wcsicmp(pub, d.dirs[0].c_str())) d.dirs[1] = pub;
  d.LoadSaved();
  d.items = d.Scan();
  d.Place();
  d.Watch();
  if (desk->hwnd) {
    SetTimer(desk->hwnd, kDeskWatchTimer, 700, nullptr);
    DropRegister(desk->hwnd, [](float sx, float sy, HWND src) { return s_deskIcons.Drop(sx, sy, src); },
                 [] { s_deskIcons.SetDropHot(-1); });
  }
}
void DeskIconsPaint(D2DRT* rt) { if (s_deskIcons.s) s_deskIcons.Paint(rt); }
bool DeskIconsMouse(UINT m, float mx, float my, WPARAM wp) { return s_deskIcons.s && s_deskIcons.Mouse(m, mx, my, wp); }
void DeskIconsKey(UINT m, WPARAM wp) { if (s_deskIcons.s) s_deskIcons.OnKey(m, wp); }
void DeskIconsTimer(UINT_PTR id) { if (id == kDeskWatchTimer) s_deskIcons.Tick(); }
void DeskIconsActivate(bool a) {
  auto& d = s_deskIcons;
  if (!d.s || d.active == a) return;
  d.active = a;
  if (!a && d.renaming >= 0) d.CommitRename();
  d.s->Render();
}
void DeskIconsLayout() { if (s_deskIcons.s && !s_deskIcons.items.empty()) s_deskIcons.Place(); }
int DeskIconsCount() { return s_deskIcons.shown ? (int)s_deskIcons.items.size() : 0; }
bool DeskIconsShown() { return s_deskIcons.shown; }
void SetDeskIconsShown(bool v) { s_deskIcons.SetShown(v); }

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
int g_finderSnapView = -1;     // --finder-view: >= 0 forces icons (0), list (1) or columns (2) in every Finder snapshot

void FinderSnapshot(D2DRT* rt, float x, float y, float w, float h, bool listView) {
  Finder f;
  f.fake = true;
  int v = g_finderSnapView >= 0 ? std::min(g_finderSnapView, 2) : listView ? 1 : 0;
  f.x = x - f.M; f.y = y - f.M; f.w = w + f.M * 2; f.h = h + f.M * 2;
  f.path = L"C:\\Users\\You";
  f.Load();
  f.sideSel = 5; f.sel = v == 1 ? 9 : 2; f.sideHot = -1;
  f.side[5].label = L"You";
  f.SetView(v);
  if (v == 2) {  // Documents open in a second column, a file selected there and previewed at the end
    f.Focus(1);
    f.sel = 2;
    f.SyncCols();
  }
  f.scroll = g_finderSnapScroll;
  rt->SetTransform(D2D1::Matrix3x2F::Translation(f.x, f.y));
  f.Paint(rt);
  rt->SetTransform(D2D1::Matrix3x2F::Identity());
}
