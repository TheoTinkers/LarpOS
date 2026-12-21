// Drag and drop through OLE, so LarpOS's Finder, desktop and Dock trade files with File Explorer and every other app.
// Drops are handed to the shell's own drop target for the folder, app or Recycle Bin under the pointer, so moves,
// copies (Ctrl), shortcuts (Alt), progress, conflicts and undo behave exactly as they do in Explorer.
#include "common.h"
#include <shlobj.h>

static HWND s_dragSrc = nullptr;  // surface a DragFiles drag started from, while it runs
HWND DragSourceWindow() { return s_dragSrc; }

static PIDLIST_ABSOLUTE PidlFor(const DropSpot& s) {
  PIDLIST_ABSOLUTE p = nullptr;
  if (s.recycle) SHGetKnownFolderIDList(FOLDERID_RecycleBinFolder, 0, nullptr, &p);
  else if (!s.path.empty()) SHParseDisplayName(s.path.c_str(), nullptr, &p, 0, nullptr);
  return p;
}
// The shell's IDropTarget for a folder, drive, program or the Recycle Bin.
static IDropTarget* ShellDropTarget(HWND h, const DropSpot& s) {
  PIDLIST_ABSOLUTE p = PidlFor(s);
  if (!p) return nullptr;
  IDropTarget* dt = nullptr;
  IShellFolder* parent = nullptr;
  PCUITEMID_CHILD child = nullptr;
  if (SUCCEEDED(SHBindToParent(p, IID_IShellFolder, (void**)&parent, &child))) {
    parent->GetUIObjectOf(h, 1, &child, IID_IDropTarget, nullptr, (void**)&dt);
    parent->Release();
  }
  CoTaskMemFree(p);
  return dt;
}

struct DropHost : IDropTarget {
  LONG refs = 1;
  HWND hwnd;
  DropResolve resolve;
  std::function<void()> leave;
  IDataObject* data = nullptr;
  IDropTarget* inner = nullptr;
  IDropTargetHelper* helper = nullptr;
  DropSpot cur;
  bool curSelf = false;
  DWORD lastEffect = DROPEFFECT_NONE;
  DropHost(HWND h, DropResolve r, std::function<void()> l) : hwnd(h), resolve(std::move(r)), leave(std::move(l)) {
    CoCreateInstance(CLSID_DragDropHelper, nullptr, CLSCTX_INPROC_SERVER, IID_IDropTargetHelper, (void**)&helper);
  }
  ~DropHost() { if (helper) helper->Release(); }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
    if (id == IID_IUnknown || id == IID_IDropTarget) { *out = static_cast<IDropTarget*>(this); AddRef(); return S_OK; }
    *out = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs); }
  ULONG STDMETHODCALLTYPE Release() override { LONG n = InterlockedDecrement(&refs); if (!n) delete this; return n; }

  static bool Same(const DropSpot& a, bool aSelf, const DropSpot& b, bool bSelf) {
    return aSelf == bSelf && a.recycle == b.recycle && !_wcsicmp(a.path.c_str(), b.path.c_str());
  }
  float TargetScale() const {
    wchar_t cls[32] = L"";
    GetClassNameW(hwnd, cls, 32);
    auto* s = wcscmp(cls, L"LarpOSSurface") ? nullptr : (Surface*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    return s ? s->Sc() : G.scale;
  }
  void DropInner() { if (inner) { inner->DragLeave(); inner->Release(); inner = nullptr; } }
  // Picks the target under pt; enters the shell's drop target for it when it changed. Returns the effect to show.
  DWORD Track(DWORD keys, POINTL pt, DWORD allowed, bool enter) {
    float sc = TargetScale();  // the target surface's DIPs, which follow its own display's scale
    DropSpot s = resolve ? resolve(pt.x / sc, pt.y / sc, s_dragSrc) : DropSpot{};
    bool self = (bool)s.self;
    bool changed = enter || !Same(s, self, cur, curSelf);
    DWORD eff = DROPEFFECT_NONE;
    if (changed) {
      DropInner();
      cur = s; curSelf = self;
      if (!self && (s.recycle || !s.path.empty()) && (inner = ShellDropTarget(hwnd, s))) {
        eff = allowed;
        if (FAILED(inner->DragEnter(data, keys, pt, &eff))) { inner->Release(); inner = nullptr; eff = DROPEFFECT_NONE; }
      }
    } else {
      cur.self = s.self;  // the latest closures carry the latest drop position
      cur.dropped = s.dropped;
      if (inner) { eff = allowed; if (FAILED(inner->DragOver(keys, pt, &eff))) eff = DROPEFFECT_NONE; }
    }
    if (self) eff = allowed & DROPEFFECT_MOVE;
    return eff;
  }
  HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* d, DWORD keys, POINTL pt, DWORD* eff) override {
    if (data) data->Release();
    data = d; data->AddRef();
    DWORD allowed = *eff;
    *eff = lastEffect = Track(keys, pt, allowed, true);
    POINT p{pt.x, pt.y};
    if (helper) helper->DragEnter(hwnd, d, &p, *eff);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE DragOver(DWORD keys, POINTL pt, DWORD* eff) override {
    *eff = lastEffect = Track(keys, pt, *eff, false);
    POINT p{pt.x, pt.y};
    if (helper) helper->DragOver(&p, *eff);
    return S_OK;
  }
  void End() {
    DropInner();
    cur = {}; curSelf = false;
    if (data) { data->Release(); data = nullptr; }
    if (leave) leave();
  }
  HRESULT STDMETHODCALLTYPE DragLeave() override {
    if (helper) helper->DragLeave();
    End();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE Drop(IDataObject* d, DWORD keys, POINTL pt, DWORD* eff) override {
    DWORD allowed = *eff;
    DWORD shown = Track(keys, pt, allowed, false);
    POINT p{pt.x, pt.y};
    if (helper) helper->Drop(d, &p, shown);
    *eff = DROPEFFECT_NONE;
    if (curSelf && cur.self) cur.self();  // LarpOS moved the icon itself; the source must not delete anything
    else if (inner && shown != DROPEFFECT_NONE) {
      *eff = allowed;
      if (FAILED(inner->Drop(d, keys, pt, eff))) *eff = DROPEFFECT_NONE;
      inner->Release(); inner = nullptr;
      if (*eff != DROPEFFECT_NONE && cur.dropped) cur.dropped();
    }
    End();
    return S_OK;
  }
};

void DropRegister(HWND h, DropResolve resolve, std::function<void()> leave) {
  if (!h) return;
  auto* host = new DropHost(h, std::move(resolve), std::move(leave));
  if (FAILED(RegisterDragDrop(h, host))) { /* OLE not initialised (tests) or already registered */ }
  host->Release();  // RegisterDragDrop keeps its own reference
}
void DropRevoke(HWND h) { if (h) RevokeDragDrop(h); }

// Drag picture: the file's jumbo icon, as Finder's translucent icon follows the pointer on macOS.
static HBITMAP DragPicture(const std::wstring& path, int px) {
  SHFILEINFOW fi{};
  if (!SHGetFileInfoW(path.c_str(), 0, &fi, sizeof(fi), SHGFI_SYSICONINDEX)) return nullptr;
  HICON ic = SysIconLarge(fi.iIcon);
  if (!ic) return nullptr;
  BITMAPINFO bi{};
  bi.bmiHeader = {sizeof(BITMAPINFOHEADER), px, -px, 1, 32, BI_RGB};
  void* bits = nullptr;
  HDC dc = CreateCompatibleDC(nullptr);
  HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
  if (bmp) {
    HGDIOBJ old = SelectObject(dc, bmp);
    DrawIconEx(dc, 0, 0, ic, px, px, 0, nullptr, DI_NORMAL);
    SelectObject(dc, old);
  }
  DeleteDC(dc);
  DestroyIcon(ic);
  return bmp;
}

DWORD DragFiles(HWND h, const std::vector<std::wstring>& paths) {
  if (paths.empty() || g_snapshot) return DROPEFFECT_NONE;
  std::vector<PIDLIST_ABSOLUTE> abs;
  for (auto& p : paths) {
    PIDLIST_ABSOLUTE a = nullptr;
    if (SUCCEEDED(SHParseDisplayName(p.c_str(), nullptr, &a, 0, nullptr))) abs.push_back(a);
  }
  DWORD eff = DROPEFFECT_NONE;
  IShellFolder* parent = nullptr;
  if (!abs.empty() && SUCCEEDED(SHBindToParent(abs[0], IID_IShellFolder, (void**)&parent, nullptr))) {
    std::vector<PCUITEMID_CHILD> kids;
    for (auto a : abs) kids.push_back(ILFindLastID(a));
    IDataObject* data = nullptr;
    if (SUCCEEDED(parent->GetUIObjectOf(h, (UINT)kids.size(), kids.data(), IID_IDataObject, nullptr, (void**)&data))) {
      IDragSourceHelper* dsh = nullptr;
      if (SUCCEEDED(CoCreateInstance(CLSID_DragDropHelper, nullptr, CLSCTX_INPROC_SERVER, IID_IDragSourceHelper, (void**)&dsh))) {
        int px = (int)std::lround(64 * InputScale());
        SHDRAGIMAGE img{{px, px}, {px / 2, px / 2}, DragPicture(paths[0], px), CLR_NONE};
        if (img.hbmpDragImage && FAILED(dsh->InitializeFromBitmap(&img, data))) DeleteObject(img.hbmpDragImage);
        dsh->Release();
      }
      s_dragSrc = h;
      SHDoDragDrop(h, data, nullptr, DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK, &eff);
      s_dragSrc = nullptr;
      data->Release();
    }
    parent->Release();
  }
  for (auto a : abs) CoTaskMemFree(a);
  return eff;
}

bool DragBeyondThreshold(float dx, float dy) {
  float sc = InputScale();  // called from the dragging surface's mouse handler
  return std::abs(dx * sc) > GetSystemMetrics(SM_CXDRAG) || std::abs(dy * sc) > GetSystemMetrics(SM_CYDRAG);
}
