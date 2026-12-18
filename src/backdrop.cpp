// Liquid Glass backdrop for shell surfaces that float over other apps (Dock, menus, Spotlight, Control Center,
// About). DWM blurs whatever is really behind the surface through a Windows.UI.Composition host backdrop brush.
// The brush lives in a click-through companion window kept directly below the surface's layered window, with one
// rounded sprite per Glass() call; the layered window on top adds tint, sheen and the specular rim.
#include "common.h"
#include <dwmapi.h>
#include <DispatcherQueue.h>
#include <windows.ui.composition.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Numerics.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.Composition.h>
#include <winrt/Windows.UI.Composition.Desktop.h>
#include <unordered_map>

namespace wuc = winrt::Windows::UI::Composition;

namespace {
struct Backdrop {
  HWND hwnd = nullptr;
  wuc::Desktop::DesktopWindowTarget target{nullptr};
  wuc::ContainerVisual root{nullptr};
  std::vector<wuc::SpriteVisual> sprites;
  std::vector<GlassShape> shapes;
  RECT rc{};
  // Lensed glass from captured screen pixels (capture.cpp), drawn by Direct2D into one surface covering every shape.
  bool lens = false, stale = false;
  bool offCapture = false;  // on a display the capture doesn't cover (only the main one is captured): DWM glass
  wuc::SpriteVisual lensSprite{nullptr};
  wuc::CompositionDrawingSurface lensSurf{nullptr};
  RECT box{};  // window pixels covered by lensSurf
  unsigned selfUntil = 0;  // CaptureFrameSeq() up to which dirty rects inside box are our own redraw
};

winrt::Windows::System::DispatcherQueueController s_queue{nullptr};
wuc::Compositor s_comp{nullptr};
wuc::CompositionBrush s_brush{nullptr};
wuc::CompositionGraphicsDevice s_gd{nullptr};
int s_state = 0;  // 0 not tried, 1 ready, -1 unavailable (glass falls back to the blurred wallpaper)
std::unordered_map<Surface*, Backdrop> s_bd;

LRESULT CALLBACK BackdropProc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
  switch (m) {
    case WM_NCHITTEST: return HTTRANSPARENT;
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
  }
  return DefWindowProcW(h, m, wp, lp);
}

bool TransparencyEnabled() {
  DWORD v = 1, sz = sizeof(v);
  RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
               L"EnableTransparency", RRF_RT_REG_DWORD, nullptr, &v, &sz);
  return v != 0;
}

bool Init() {
  if (!TransparencyEnabled()) return false;
  try {
    DispatcherQueueOptions o{sizeof(o), DQTYPE_THREAD_CURRENT, DQTAT_COM_STA};
    if (FAILED(CreateDispatcherQueueController(
            o, reinterpret_cast<ABI::Windows::System::IDispatcherQueueController**>(winrt::put_abi(s_queue)))))
      return false;
    s_comp = wuc::Compositor();
    s_brush = s_comp.CreateHostBackdropBrush();
  } catch (...) {
    return false;
  }
  WNDCLASSEXW wc{sizeof(wc)};
  wc.lpfnWndProc = BackdropProc;
  wc.hInstance = g_inst;
  wc.lpszClassName = L"LarpOSBackdrop";
  return RegisterClassExW(&wc) != 0;
}

bool CreateBackdrop(Surface* s, Backdrop& b) {
  DWORD top = GetWindowLongW(s->hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST;
  b.hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | top, L"LarpOSBackdrop",
                           L"LarpOS Glass", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, g_inst, nullptr);
  if (!b.hwnd) return false;
  BOOL on = TRUE;  // Windows 11 22000+: lets a Win32 window use Compositor.CreateHostBackdropBrush
  if (FAILED(DwmSetWindowAttribute(b.hwnd, DWMWA_USE_HOSTBACKDROPBRUSH, &on, sizeof(on)))) return false;
  CaptureExcludeWindow(b.hwnd);  // it draws the captured pixels itself, so it must not be captured
  try {
    auto interop = s_comp.as<ABI::Windows::UI::Composition::Desktop::ICompositorDesktopInterop>();
    winrt::check_hresult(interop->CreateDesktopWindowTarget(
        b.hwnd, FALSE,
        reinterpret_cast<ABI::Windows::UI::Composition::Desktop::IDesktopWindowTarget**>(winrt::put_abi(b.target))));
    b.root = s_comp.CreateContainerVisual();
    b.target.Root(b.root);
  } catch (...) {
    return false;
  }
  return true;
}

void Drop(Surface* s) {
  auto it = s_bd.find(s);
  if (it == s_bd.end()) return;
  if (it->second.hwnd) DestroyWindow(it->second.hwnd);
  s_bd.erase(it);
}

bool EnsureGraphicsDevice() {
  if (s_gd) return true;
  ID2D1Device* d = CaptureD2DDevice();
  if (!d) return false;
  try {
    auto interop = s_comp.as<ABI::Windows::UI::Composition::ICompositorInterop>();
    winrt::check_hresult(interop->CreateGraphicsDevice(
        d, reinterpret_cast<ABI::Windows::UI::Composition::ICompositionGraphicsDevice**>(winrt::put_abi(s_gd))));
  } catch (...) {
    return false;
  }
  return true;
}

// Bends and frosts the captured pixels behind each shape into the lens surface; wx, wy = window origin on screen.
void DrawLens(Backdrop& b, int wx, int wy) {
  if (!b.lens || !b.lensSurf) return;
  LARGE_INTEGER f, t0, t1;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&t0);
  auto interop = b.lensSurf.as<ABI::Windows::UI::Composition::ICompositionDrawingSurfaceInterop>();
  Com<ID2D1DeviceContext> dc;
  POINT off{};
  if (FAILED(interop->BeginDraw(nullptr, __uuidof(ID2D1DeviceContext), (void**)&dc, &off))) return;
  int w = b.box.right - b.box.left, h = b.box.bottom - b.box.top;
  dc->SetDpi(96.f, 96.f);  // everything here is in pixels
  dc->SetTransform(D2D1::Matrix3x2F::Identity());
  dc->PushAxisAlignedClip(RF((float)off.x, (float)off.y, (float)(off.x + w), (float)(off.y + h)), D2D1_ANTIALIAS_MODE_ALIASED);
  dc->Clear(D2D1::ColorF(0, 0, 0, 0));
  ID2D1Bitmap1* scr = CaptureScreenBitmap(dc);
  RECT mon = CaptureMonitor();
  float sx = float(wx - mon.left), sy = float(wy - mon.top);           // window origin in screen-bitmap pixels
  float ox = float(off.x - b.box.left), oy = float(off.y - b.box.top);  // window pixels -> surface pixels
  for (auto& g : b.shapes) {
    if (!scr) break;
    Com<ID2D1Effect> fx, rim;
    D2D1_POINT_2F at;
    D2D1_RECT_F shape = RF(g.l + sx, g.t + sy, g.r + sx, g.b + sy);
    if (!LensedBackdrop(dc, scr, shape, g.rad, g.band, g.disp, g.sigma, fx, &at, &rim)) continue;
    Com<ID2D1RoundedRectangleGeometry> geo;
    G.d2d->CreateRoundedRectangleGeometry(D2D1::RoundedRect(RF(g.l + ox, g.t + oy, g.r + ox, g.b + oy), g.rad, g.rad), &geo);
    dc->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), geo), nullptr);
    dc->DrawImage(fx, D2D1::Point2F(at.x - sx + ox, at.y - sy + oy));
    if (rim) {  // chroma split over the rim band only; both images are opaque, so the strips replace the base
      D2D1_RECT_F st[4];
      LensRimStrips(shape, g.rad, g.band, st);
      for (auto& r : st) {
        if (r.right <= r.left || r.bottom <= r.top) continue;
        D2D1_RECT_F img = RF(r.left - at.x, r.top - at.y, r.right - at.x, r.bottom - at.y);
        dc->DrawImage(rim, D2D1::Point2F(r.left - sx + ox, r.top - sy + oy), img);
      }
    }
    dc->PopLayer();
  }
  dc->PopAxisAlignedClip();
  interop->EndDraw();
  b.selfUntil = CaptureFrameSeq() + 2;
  QueryPerformanceCounter(&t1);
  CaptureNoteDraw((t1.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart);
}

void SetLensMode(Backdrop& b, const std::vector<GlassShape>& shapes) {
  auto kids = b.root.Children();
  for (auto& sp : b.sprites) kids.Remove(sp);
  b.sprites.clear();
  RECT box{LONG_MAX, LONG_MAX, LONG_MIN, LONG_MIN};
  for (auto& g : shapes) {
    box.left = std::min(box.left, (LONG)std::floor(g.l)); box.top = std::min(box.top, (LONG)std::floor(g.t));
    box.right = std::max(box.right, (LONG)std::ceil(g.r)); box.bottom = std::max(box.bottom, (LONG)std::ceil(g.b));
  }
  winrt::Windows::Graphics::SizeInt32 sz{std::max(1L, box.right - box.left), std::max(1L, box.bottom - box.top)};
  if (!b.lensSurf) {
    b.lensSurf = s_gd.CreateDrawingSurface2(sz, winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized,
                                            winrt::Windows::Graphics::DirectX::DirectXAlphaMode::Premultiplied);
    b.lensSprite = s_comp.CreateSpriteVisual();
    auto brush = s_comp.CreateSurfaceBrush(b.lensSurf);
    brush.Stretch(wuc::CompositionStretch::None);
    brush.HorizontalAlignmentRatio(0); brush.VerticalAlignmentRatio(0);
    b.lensSprite.Brush(brush);
    kids.InsertAtTop(b.lensSprite);
  } else if (sz.Width != b.box.right - b.box.left || sz.Height != b.box.bottom - b.box.top) {
    b.lensSurf.as<ABI::Windows::UI::Composition::ICompositionDrawingSurfaceInterop>()->Resize({sz.Width, sz.Height});
  }
  b.box = {box.left, box.top, box.left + sz.Width, box.top + sz.Height};
  b.lensSprite.Offset({(float)box.left, (float)box.top, 0.f});
  b.lensSprite.Size({(float)sz.Width, (float)sz.Height});
  b.lens = true;
}

void UpdateShapes(Backdrop& b, const std::vector<GlassShape>& shapes) {
  auto kids = b.root.Children();
  bool lens = !shapes.empty() && shapes[0].disp > 0 && !b.offCapture && EnsureGraphicsDevice();
  if (lens) {
    try { SetLensMode(b, shapes); } catch (...) { lens = false; }
  }
  if (!lens && b.lensSprite) {
    kids.Remove(b.lensSprite);
    b.lensSprite = nullptr; b.lensSurf = nullptr; b.box = {};
  }
  b.lens = lens;
  while (!lens && b.sprites.size() < shapes.size()) {
    auto sp = s_comp.CreateSpriteVisual();
    sp.Brush(s_brush);
    sp.Clip(s_comp.CreateGeometricClip(s_comp.CreateRoundedRectangleGeometry()));
    kids.InsertAtTop(sp);
    b.sprites.push_back(sp);
  }
  while (b.sprites.size() > shapes.size()) {
    kids.Remove(b.sprites.back());
    b.sprites.pop_back();
  }
  HRGN rgn = CreateRectRgn(0, 0, 0, 0);
  for (size_t i = 0; i < shapes.size(); i++) {
    const GlassShape& g = shapes[i];
    float w = g.r - g.l, h = g.b - g.t;
    if (!lens) {
      auto& sp = b.sprites[i];
      sp.Offset({g.l, g.t, 0.f});
      sp.Size({w, h});
      auto geo = sp.Clip().as<wuc::CompositionGeometricClip>().Geometry().as<wuc::CompositionRoundedRectangleGeometry>();
      geo.Size({w, h});
      geo.CornerRadius({g.rad, g.rad});
    }
    // The window region keeps clicks outside the glass going to whatever is below; it is 1px wider than the
    // antialiased composition clip so the clip, not the aliased region, forms the visible edge.
    int d = int(std::ceil(g.rad * 2)) + 2;
    HRGN one = CreateRoundRectRgn(int(std::floor(g.l)) - 1, int(std::floor(g.t)) - 1, int(std::ceil(g.r)) + 2,
                                  int(std::ceil(g.b)) + 2, d, d);
    CombineRgn(rgn, rgn, one, RGN_OR);
    DeleteObject(one);
  }
  SetWindowRgn(b.hwnd, rgn, FALSE);  // the system owns rgn now
  b.shapes = shapes;
}
}  // namespace

bool g_benchDwm = false;

bool BackdropAvailable() {
  if (g_legacyGlass) return false;
  if (g_benchDwm) return true;
  if (g_snapshot) return false;
  if (s_state == 0) s_state = Init() ? 1 : -1;
  return s_state == 1;
}

void BackdropSync(Surface* s, int px, int py, int pw, int ph) {
  if (s_state != 1) return;
  if (s->glass.empty()) { BackdropHide(s); return; }
  Backdrop& b = s_bd[s];
  if (!b.hwnd && !CreateBackdrop(s, b)) {
    // DWM refused the host backdrop: switch every surface back to the wallpaper-sampled glass.
    Drop(s);
    for (auto& [o, ob] : s_bd) if (ob.hwnd) DestroyWindow(ob.hwnd);
    s_bd.clear();
    s_state = -1;
    RenderAll();
    return;
  }
  RECT cap = CaptureMonitor();
  POINT mid{px + pw / 2, py + ph / 2};
  bool off = !IsRectEmpty(&cap) && !PtInRect(&cap, mid);
  bool changed = b.shapes != s->glass || off != b.offCapture;
  b.offCapture = off;
  if (changed) UpdateShapes(b, s->glass);
  RECT rc{px, py, px + pw, py + ph};
  bool moved = !EqualRect(&rc, &b.rc);
  bool shown = IsWindowVisible(b.hwnd) != 0;
  if (!IsWindowVisible(s->hwnd)) { b.stale |= changed; return; }  // Show() calls BackdropFollow once on screen
  if (b.lens && (changed || moved || !shown || b.stale)) { DrawLens(b, px, py); b.stale = false; }
  if (moved || !shown || GetWindow(s->hwnd, GW_HWNDNEXT) != b.hwnd) {
    SetWindowPos(b.hwnd, s->hwnd, px, py, pw, ph, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    b.rc = rc;
  }
}

// capture.cpp, after each new frame: redraw lensed glass whose backdrop (shapes plus blur reach) was touched.
void BackdropCaptureFrame(const std::vector<RECT>& dirtyIn, bool all) {
  // Windows still reports an excluded window's updates as dirty even though its pixels are left out, so each lens
  // redraw would trigger the next frame forever. Drop rects that lie inside glass we redrew in the last two frames;
  // real changes behind it extend past the glass or arrive again a frame later.
  unsigned seq = CaptureFrameSeq();
  std::vector<RECT> self, dirty;
  for (auto& [s, b] : s_bd)
    if (b.lens && b.selfUntil >= seq)
      self.push_back({b.rc.left + b.box.left - 2, b.rc.top + b.box.top - 2, b.rc.left + b.box.right + 2, b.rc.top + b.box.bottom + 2});
  for (auto& d : dirtyIn) {
    bool mine = false;
    for (auto& r : self)
      if (d.left >= r.left && d.top >= r.top && d.right <= r.right && d.bottom <= r.bottom) { mine = true; break; }
    if (!mine) dirty.push_back(d);
  }
  for (auto& [s, b] : s_bd) {
    if (!b.lens || !b.hwnd || !IsWindowVisible(b.hwnd)) continue;
    float reach = 0;
    for (auto& g : b.shapes) reach = std::max(reach, 3.f * g.sigma + 2.f);
    RECT r{b.rc.left + b.box.left - (LONG)reach, b.rc.top + b.box.top - (LONG)reach,
           b.rc.left + b.box.right + (LONG)reach, b.rc.top + b.box.bottom + (LONG)reach};
    bool hit = all;
    for (size_t i = 0; !hit && i < dirty.size(); i++) { RECT x; hit = IntersectRect(&x, &r, &dirty[i]) != 0; }
    if (hit) DrawLens(b, b.rc.left, b.rc.top);
    else CaptureNoteSkip();
  }
}

void BackdropFollow(Surface* s) {
  auto it = s_bd.find(s);
  if (it == s_bd.end() || !it->second.hwnd || it->second.shapes.empty() || !IsWindowVisible(s->hwnd)) return;
  RECT wr;
  GetWindowRect(s->hwnd, &wr);
  if (EqualRect(&wr, &it->second.rc) && IsWindowVisible(it->second.hwnd) && GetWindow(s->hwnd, GW_HWNDNEXT) == it->second.hwnd)
    return;
  bool wasShown = IsWindowVisible(it->second.hwnd) != 0;
  if (it->second.lens && (!wasShown || !EqualRect(&wr, &it->second.rc) || it->second.stale)) {
    DrawLens(it->second, wr.left, wr.top);  // what is behind may have changed while it was hidden or elsewhere
    it->second.stale = false;
  }
  it->second.rc = wr;
  SetWindowPos(it->second.hwnd, s->hwnd, wr.left, wr.top, wr.right - wr.left, wr.bottom - wr.top,
               SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

void BackdropHide(Surface* s) {
  auto it = s_bd.find(s);
  if (it != s_bd.end() && it->second.hwnd) ShowWindow(it->second.hwnd, SW_HIDE);
}
