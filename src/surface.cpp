#include "common.h"
#include <shellscalingapi.h>
#pragma comment(lib, "shcore.lib")

std::vector<Surface*> g_surfaces;
Surface* g_painting = nullptr;
ID2D1DCRenderTarget* g_dcrt = nullptr;
static bool s_selfMove = false;
float g_inputScale = 0;
namespace {
struct InputScope {  // nests: a message sent from inside another surface's handler restores the outer scale
  float old;
  explicit InputScope(float s) : old(g_inputScale) { g_inputScale = s; }
  ~InputScope() { g_inputScale = old; }
};
}

float MonitorScale(HMONITOR m) {
  MONITORINFO mi{sizeof(mi)};
  if (!m || !GetMonitorInfoW(m, &mi) || (mi.dwFlags & MONITORINFOF_PRIMARY)) return G.scale;
  UINT dx = 0, dy = 0;
  return SUCCEEDED(GetDpiForMonitor(m, MDT_EFFECTIVE_DPI, &dx, &dy)) && dx ? dx / 96.f : G.scale;
}
float RectScale(const RECT& r) { return IsRectEmpty(&r) ? G.scale : MonitorScale(MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST)); }

// A DCRenderTarget that reports D2DERR_RECREATE_TARGET is dead (GPU driver reset). Painting on against a
// lost device is what AV'd inside the first CreateShell paint on affected systems, so rebuild the target
// once here; surfaces simply skip painting until it is back.
static bool EnsureDcTarget() {
  if (g_dcrt) return true;
  if (!G.d2d) return false;
  auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
      D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.f * G.scale, 96.f * G.scale);
  if (FAILED(G.d2d->CreateDCRenderTarget(&props, &g_dcrt))) return false;
  GfxBindTarget(g_dcrt);
  return true;
}

// HTTRANSPARENT only hands the mouse to windows on this thread. Over another app's window, a surface's shadow margin
// would still take the click, so while the pointer is in the margin the whole window is made click-through
// (WS_EX_TRANSPARENT) and a short timer turns that off once the pointer is back over the body or gone.
static const UINT_PTR kPassTimer = 0x7A55;
static const wchar_t kPassProp[] = L"LarpOS.PassThrough";
static void PassEnd(HWND h) {
  KillTimer(h, kPassTimer);
  if (RemovePropW(h, kPassProp)) SetWindowLongW(h, GWL_EXSTYLE, GetWindowLongW(h, GWL_EXSTYLE) & ~WS_EX_TRANSPARENT);
}
static void CALLBACK PassTick(HWND h, UINT, UINT_PTR, DWORD) {
  auto* s = (Surface*)GetWindowLongPtrW(h, GWLP_USERDATA);
  POINT p; RECT r;
  if (!s || !IsWindowVisible(h) || !GetCursorPos(&p) || !GetWindowRect(h, &r) || !PtInRect(&r, p)) { PassEnd(h); return; }
  if (s->OnNcHit(p.x / s->Sc() - s->x, p.y / s->Sc() - s->y) != HTTRANSPARENT) PassEnd(h);
}
static void PassBegin(HWND h) {
  LONG ex = GetWindowLongW(h, GWL_EXSTYLE);
  if ((ex & WS_EX_TRANSPARENT) || GetCapture() == h) return;  // always click-through already, or mid-drag
  SetPropW(h, kPassProp, (HANDLE)1);
  SetWindowLongW(h, GWL_EXSTYLE, ex | WS_EX_TRANSPARENT);
  SetTimer(h, kPassTimer, 16, PassTick);
}

static LRESULT CALLBACK SurfaceProc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
  auto* s = (Surface*)GetWindowLongPtrW(h, GWLP_USERDATA);
  if (m == WM_NCCREATE) {
    SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)((CREATESTRUCTW*)lp)->lpCreateParams);
    return DefWindowProcW(h, m, wp, lp);
  }
  if (!s) return DefWindowProcW(h, m, wp, lp);
  static const UINT kTestQuery = RegisterWindowMessageW(L"LarpOS.TestQuery");
  if (m == kTestQuery) return s->OnTestQuery(wp, lp);
  // Glass tests: wp 0 = displays with a captured frame | 0x100 when this surface's glass is lensed now;
  // wp 1 = rebuild the capture sessions as a display change does (exercises hot-plug without a monitor).
  static const UINT kGlassTest = RegisterWindowMessageW(L"LarpOS.GlassTest");
  if (m == kGlassTest) {
    if (wp == 1) { CaptureDisplaysChanged(true); return 1; }
    return CaptureDisplaysWithFrames() | (BackdropLensOn(s) ? 0x100 : 0);
  }
  float sc = s->Sc();
  InputScope scope(s->dpiScale);
  switch (m) {
    case WM_MOUSEACTIVATE:
      if (GetWindowLongW(h, GWL_EXSTYLE) & WS_EX_NOACTIVATE) return MA_NOACTIVATE;
      break;
    case WM_NCHITTEST: {
      POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
      LRESULT hit = s->OnNcHit(p.x / sc - s->x, p.y / sc - s->y);
      if (hit == HTTRANSPARENT) PassBegin(h);
      return hit;
    }
    case WM_DESTROY: PassEnd(h); break;
    case WM_MOUSEMOVE:
      if (!s->hovering) {
        TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, h, 0};
        TrackMouseEvent(&t);
        s->hovering = true;
      }
      [[fallthrough]];
    case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK: case WM_RBUTTONUP:
      s->OnMouse(m, GET_X_LPARAM(lp) / sc, GET_Y_LPARAM(lp) / sc, wp);
      return 0;
    case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL: {
      POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
      s->OnMouse(m, p.x / sc - s->x, p.y / sc - s->y, wp);
      return 0;
    }
    case WM_MOUSELEAVE:
      s->hovering = false;
      s->OnMouse(m, -1, -1, 0);
      return 0;
    case WM_KEYDOWN: case WM_CHAR: case WM_SYSKEYDOWN:
      s->OnKey(m, wp, lp);
      return 0;
    case WM_TIMER: s->OnTimer(wp); return 0;
    case WM_ACTIVATE: s->OnActivate(LOWORD(wp) != WA_INACTIVE); break;
    case WM_WINDOWPOSCHANGING:
      if (s->pinBottom) ((WINDOWPOS*)lp)->hwndInsertAfter = HWND_BOTTOM;
      break;
    case WM_WINDOWPOSCHANGED: {
      auto* wpos = (WINDOWPOS*)lp;
      if (!s_selfMove && !(wpos->flags & SWP_NOSIZE) && s->visible) {
        s->x = wpos->x / sc; s->y = wpos->y / sc; s->w = wpos->cx / sc; s->h = wpos->cy / sc;
        s->Layout();
        s->Render();
      } else if (!s_selfMove && !(wpos->flags & SWP_NOMOVE)) {
        s->x = wpos->x / sc; s->y = wpos->y / sc;
      }
      if (!s_selfMove) BackdropFollow(s);  // dragged or raised by the system: keep the glass backdrop underneath
      break;
    }
    case WM_CLOSE: s->Show(false); return 0;
    case WM_APP + 1: AppBarCallback(h, wp, lp); return 0;
    // Surfaces have no menus; a lone Alt (e.g. the Alt up after Alt+Space) must not start a modal menu loop.
    case WM_SYSCOMMAND: if ((wp & 0xFFF0) == SC_KEYMENU) return 0; break;
    case WM_SETTINGCHANGE:
      // Every surface gets this broadcast; RegenerateWallpaper skips the reload when nothing changed.
      if ((wp == SPI_SETDESKWALLPAPER || wp == SPI_SETDESKPATTERN) && RegenerateWallpaper()) RenderAll();
      if (wp == SPI_SETWORKAREA && s->pinBottom && s->visible) { s->Layout(); s->Render(); }  // desktop icons refit
      break;
    case WM_SYSCOLORCHANGE: if (RegenerateWallpaper()) RenderAll(); break;  // solid-colour background changed
    case WM_DISPLAYCHANGE: ShellDisplayChanged(); break;
    case WM_DPICHANGED:
      // A window dragged onto a display with another scale: keep its size in DIPs at the new scale. Windows'
      // suggested rect does that around the pointer; WM_WINDOWPOSCHANGED below re-reads x/y/w/h at the new scale.
      // Windows also sends it after LarpOS's own moves, which already laid the window out at the new display's scale.
      if (s->followDpi && s->visible && std::fabs(LOWORD(wp) / 96.f - s->Sc()) > 0.001f) {
        float ns = LOWORD(wp) / 96.f;
        HMONITOR mon = MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{sizeof(mi)};
        bool main = GetMonitorInfoW(mon, &mi) && (mi.dwFlags & MONITORINFOF_PRIMARY);
        s->dpiScale = main ? 0 : ns;
        const RECT* r = (const RECT*)lp;
        SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        float k = s->Sc();
        s->x = r->left / k; s->y = r->top / k; s->w = (r->right - r->left) / k; s->h = (r->bottom - r->top) / k;
        s->Layout();
        s->Render();
      }
      ShellDisplayChanged();  // the shell re-lays out its own surfaces at the new scale
      return 0;
  }
  return DefWindowProcW(h, m, wp, lp);
}

void Surface::Create(DWORD ex, bool activatable) {
  if (g_snapshot) return;
  static bool reg = false;
  if (!reg) {
    WNDCLASSEXW wc{sizeof(wc)};
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = SurfaceProc;
    wc.hInstance = g_inst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    // LarpOS app icon from LarpOS.rc, so Finder and About show it in Alt+Tab and the taskbar.
    wc.hIcon = (HICON)LoadImageW(g_inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0);
    wc.hIconSm = (HICON)LoadImageW(g_inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    wc.lpszClassName = L"LarpOSSurface";
    RegisterClassExW(&wc);
    reg = true;
  }
  DWORD exs = WS_EX_LAYERED | ex | (activatable ? 0 : (WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW));
  float sc = Sc();
  hwnd = CreateWindowExW(exs, L"LarpOSSurface", L"LarpOS", WS_POPUP, int(x * sc), int(y * sc),
                         std::max(1, int(w * sc)), std::max(1, int(h * sc)), nullptr, nullptr, g_inst, this);
  g_surfaces.push_back(this);
}

void Surface::Show(bool show) {
  visible = show;
  if (!hwnd) return;
  if (show) {
    Layout();
    Render();
    CaptureExclude(this);  // while still hidden, so the newest captured frame never contains this glass
    ShowWindow(hwnd, (GetWindowLongW(hwnd, GWL_EXSTYLE) & WS_EX_NOACTIVATE) ? SW_SHOWNOACTIVATE : SW_SHOW);
    BackdropFollow(this);
  } else {
    ShowWindow(hwnd, SW_HIDE);
    BackdropHide(this);
  }
}

void Surface::Move(float nx, float ny, float nw, float nh) {
  x = nx; y = ny; w = nw; h = nh;
  Layout();
  if (visible) Render();
}

void Surface::Render() {
  if (!hwnd || !visible) return;
  if (!EnsureDcTarget()) return;
  float sc = Sc();
  g_dcrt->SetDpi(96.f * sc, 96.f * sc);  // one shared target; each surface paints at its own display's DPI
  int pw = std::max(1, (int)std::ceil(w * sc)), ph = std::max(1, (int)std::ceil(h * sc));
  if (!memdc) memdc = CreateCompatibleDC(nullptr);
  if (pw != dibW || ph != dibH) {
    if (dib) DeleteObject(dib);
    BITMAPINFO bi{};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), pw, -ph, 1, 32, BI_RGB};
    void* bits = nullptr;
    dib = CreateDIBSection(memdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!dib) { dibW = dibH = 0; return; }  // GDI memory pressure: skip this frame rather than SelectObject(NULL)
    SelectObject(memdc, dib);
    dibW = pw; dibH = ph;
  }
  RECT rc{0, 0, pw, ph};
  if (FAILED(g_dcrt->BindDC(memdc, &rc))) return;
  g_dcrt->BeginDraw();
  g_dcrt->SetTransform(D2D1::Matrix3x2F::Identity());
  g_dcrt->Clear(D2D1::ColorF(0, 0, 0, 0));
  g_painting = this;
  glass.clear();
  capGlass = false;
  Paint(g_dcrt);
  g_painting = nullptr;
  HRESULT hr = g_dcrt->EndDraw();
  if (hr == D2DERR_RECREATE_TARGET) { g_dcrt->Release(); g_dcrt = nullptr; return; }  // EnsureDcTarget rebuilds it
  POINT dst{int(std::lround(x * sc)), int(std::lround(y * sc))}, src{0, 0};
  SIZE sz{pw, ph};
  BLENDFUNCTION bf{AC_SRC_OVER, 0, alpha, AC_SRC_ALPHA};
  // Glass backdrop first and committed, so DWM gets it and the layered window in the same frame (#12).
  BackdropSync(this, dst.x, dst.y, pw, ph);
  BackdropCommit();
  s_selfMove = true;
  UpdateLayeredWindow(hwnd, nullptr, &dst, &sz, memdc, &src, 0, &bf, ULW_ALPHA);
  s_selfMove = false;
  BackdropAfterUlw();
}

void RenderAll() {
  for (auto* s : g_surfaces) if (s->visible) { s->Layout(); s->Render(); }
}

void Surface::Destroy() {
  if (hwnd) { BackdropHide(this); DestroyWindow(hwnd); hwnd = nullptr; }
  visible = false;
  if (dib) { DeleteObject(dib); dib = nullptr; }
  if (memdc) { DeleteDC(memdc); memdc = nullptr; }
  dibW = dibH = 0;
}
void DestroySurfaces() {
  for (auto* s : g_surfaces) s->Destroy();
  g_surfaces.clear();
}
