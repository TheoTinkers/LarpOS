// Liquid Glass over other apps with real lensing. Windows Composition refuses to transform the DWM host backdrop,
// so glass that floats over other apps (Dock, menus, Spotlight, Control Center, flyouts, About, alerts) reads the
// screen behind it through Windows Graphics Capture. backdrop.cpp bends and frosts those pixels on the GPU into a
// composition surface in the click-through window under each surface, so a change behind the glass never repaints
// the surface itself. LarpOS's glass windows and their backdrop windows are excluded from capture
// (WDA_EXCLUDEFROMCAPTURE) so the glass never sees itself. Pixels stay in GPU memory and are never saved.
// When capture is unavailable the DWM host backdrop (flat, no lensing) is used.
#include "common.h"
#include <d3d11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Graphics.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <winrt/Windows.Security.Authorization.AppCapabilityAccess.h>
#include <atomic>
#include <mutex>
#include <memory>
#include <thread>
#include <unordered_map>
#pragma comment(lib, "d3d11.lib")

namespace wgc = winrt::Windows::Graphics::Capture;
namespace wgd = winrt::Windows::Graphics::DirectX;

bool g_captureGlass = true;  // --no-capture-glass: DWM blur without lensing over other apps (A/B, screen sharing)
void BackdropCaptureFrame(const std::vector<RECT>& dirty, bool all);  // backdrop.cpp
void BackdropWriteStats(FILE* f);                                      // backdrop.cpp

namespace {
// One capture per display. The Dock and menus can sit on any display; glass on a display without a capture falls
// back to the flat DWM blur, which can trail the Dock's magnification by a frame (#12).
struct Cap {
  HMONITOR mon = nullptr;
  RECT rc{};                                     // the display in screen pixels; bitmap pixel (0,0) is its top-left
  wgc::Direct3D11CaptureFrame pending{nullptr};  // s_mx
  std::vector<RECT> pendDirty;                   // s_mx
  bool pendAll = false;                          // s_mx
  Com<ID3D11Texture2D> last;  // newest composed frame without LarpOS's glass, shader-readable for Direct2D
  Com<ID2D1Bitmap1> lastBmp;
  UINT w = 0, h = 0;
  bool haveFrame = false;
  unsigned frames = 0;
};
std::mutex s_mx;  // guards each Cap's pending frame and dirty rects (frame-pool thread vs. main thread)
std::vector<std::unique_ptr<Cap>> s_caps;  // replaced only while the capture thread is stopped

Com<ID3D11Device> s_dev;
Com<ID3D11DeviceContext> s_ctx;  // main thread only
Com<ID2D1Device> s_d2d;
std::atomic<int> s_state{0};  // 0 off, 1 starting, 2 running, -1 unavailable
std::atomic<bool> s_posted{false};
std::atomic<unsigned> s_frames{0};
HWND s_notify = nullptr;
HANDLE s_quit = nullptr;
std::thread s_thread;
int s_access = -1;  // AppCapabilityAccessStatus for borderless capture (4 = allowed)
unsigned s_restarts = 0;

struct Excl { bool excluded = false, failed = false; unsigned readyAfter = 0; };
std::unordered_map<HWND, Excl> s_excl;

struct Stats { unsigned msgs = 0, draws = 0, skipped = 0, allFrames = 0, rects = 0; double copyMs = 0, drawMs = 0, maxDrawMs = 0; RECT lastRect{}; } s_st;
double Ms(LARGE_INTEGER a, LARGE_INTEGER b) { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return (b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart; }

BOOL CALLBACK AddMonitor(HMONITOR m, HDC, LPRECT, LPARAM lp) {
  MONITORINFO mi{sizeof(mi)};
  if (GetMonitorInfoW(m, &mi)) {
    auto c = std::make_unique<Cap>();
    c->mon = m; c->rc = mi.rcMonitor;
    reinterpret_cast<std::vector<std::unique_ptr<Cap>>*>(lp)->push_back(std::move(c));
  }
  return TRUE;
}

Cap* CapAt(POINT p) {
  HMONITOR m = MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST);
  for (auto& c : s_caps) if (c->mon == m) return c.get();
  return nullptr;
}

void OnFrame(const wgc::Direct3D11CaptureFramePool& pool, Cap* c) {
  try {  // every throwing accessor here would otherwise std::terminate the process from this callback thread
  auto frame = pool.TryGetNextFrame();
  if (!frame) return;
  std::vector<RECT> dirty;
  bool all = false;
  try {
    for (auto r : frame.DirtyRegions()) dirty.push_back({r.X, r.Y, r.X + r.Width, r.Y + r.Height});
  } catch (...) { all = true; }  // before Windows 11 24H2: treat every frame as fully dirty
  auto cs = frame.ContentSize();
  auto ds = frame.Surface().Description();
  if (cs.Width != ds.Width || cs.Height != ds.Height) {  // resolution changed
    try { pool.Recreate(nullptr, wgd::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, cs); } catch (...) {}
    all = true;
  }
  {
    std::lock_guard<std::mutex> l(s_mx);
    if (c->pending) c->pending.Close();  // the main thread hasn't taken the last one: keep only the newest
    c->pending = frame;
    c->pendDirty.insert(c->pendDirty.end(), dirty.begin(), dirty.end());
    c->pendAll |= all;
  }
  s_frames++;
  if (!s_posted.exchange(true)) PostMessageW(s_notify, WM_APP + 7, 0, 0);
  } catch (...) {}
}

void CaptureThread(std::vector<Cap*> caps) {
  try { winrt::init_apartment(winrt::apartment_type::multi_threaded); }
  catch (...) { s_state = -1; PostMessageW(s_notify, WM_APP + 7, 0, 0); return; }
  std::vector<wgc::Direct3D11CaptureFramePool> pools;
  std::vector<wgc::GraphicsCaptureSession> sessions;
  try {
    if (!wgc::GraphicsCaptureSession::IsSupported()) throw winrt::hresult_error(E_NOTIMPL);
    Com<IDXGIDevice> dxgi;
    winrt::check_hresult(s_dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgi));
    winrt::com_ptr<::IInspectable> insp;
    winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dxgi, insp.put()));
    auto device = insp.as<wgd::Direct3D11::IDirect3DDevice>();
    auto interop = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
    // Unpackaged apps are granted borderless capture on request; without it Windows draws a yellow capture border.
    if (s_access < 0)
      try { s_access = (int)wgc::GraphicsCaptureAccess::RequestAccessAsync(wgc::GraphicsCaptureAccessKind::Borderless).get(); } catch (...) {}
    for (Cap* c : caps) {
      try {  // a display that refuses capture keeps the DWM glass; the others still lens
        wgc::GraphicsCaptureItem item{nullptr};
        winrt::check_hresult(interop->CreateForMonitor(c->mon, winrt::guid_of<wgc::GraphicsCaptureItem>(), winrt::put_abi(item)));
        auto pool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(device, wgd::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, item.Size());
        auto session = pool.CreateCaptureSession(item);
        pools.push_back(pool);
        session.IsCursorCaptureEnabled(false);
        try { session.IsBorderRequired(false); } catch (...) {}
        try { session.DirtyRegionMode(wgc::GraphicsCaptureDirtyRegionMode::ReportOnly); } catch (...) {}
        // Every captured frame costs DWM a composition pass of that display; 30 fps keeps that to a few percent of the
        // GPU while the heavily blurred backdrop still follows windows moving behind the glass.
        try { session.MinUpdateInterval(winrt::Windows::Foundation::TimeSpan(std::chrono::milliseconds(33))); } catch (...) {}
        pool.FrameArrived([c](const wgc::Direct3D11CaptureFramePool& p, const winrt::Windows::Foundation::IInspectable&) { OnFrame(p, c); });
        session.StartCapture();
        sessions.push_back(session);
      } catch (...) {}
    }
    if (sessions.empty()) throw winrt::hresult_error(E_FAIL);
    s_state = 2;
  } catch (...) {
    for (auto& p : pools) try { p.Close(); } catch (...) {}
    s_state = -1;
    PostMessageW(s_notify, WM_APP + 7, 0, 0);  // main thread puts the DWM backdrop back
    return;
  }
  WaitForSingleObject(s_quit, INFINITE);
  for (auto& s : sessions) try { s.Close(); } catch (...) {}
  for (auto& p : pools) try { p.Close(); } catch (...) {}
}

void StartThread() {
  std::vector<Cap*> caps;
  for (auto& c : s_caps) caps.push_back(c.get());
  ResetEvent(s_quit);
  s_state = 1;
  try {
    s_thread = std::thread(CaptureThread, caps);
  } catch (...) {  // thread-creation failure must not throw out of startup
    s_state = -1;
  }
}

void StopThread() {
  if (s_quit) SetEvent(s_quit);
  if (s_thread.joinable()) s_thread.join();
  std::lock_guard<std::mutex> l(s_mx);
  for (auto& c : s_caps) {
    if (c->pending) { c->pending.Close(); c->pending = nullptr; }
    c->lastBmp.reset(); c->last.reset();
    c->haveFrame = false;
  }
}
}  // namespace

bool CaptureGlassExpected() { return g_captureGlass && !g_legacyGlass; }

void CaptureStart(HWND notify) {
  if (!CaptureGlassExpected() || s_state != 0) return;
  s_notify = notify;
  if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                               D3D11_SDK_VERSION, &s_dev, nullptr, &s_ctx))) { s_state = -1; return; }
  Com<ID3D10Multithread> mt;  // the frame pool uses the device from its own threads
  if (SUCCEEDED(s_ctx->QueryInterface(__uuidof(ID3D10Multithread), (void**)&mt))) mt->SetMultithreadProtected(TRUE);
  Com<IDXGIDevice> dxgi;
  if (!G.d2d || FAILED(s_dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgi)) || FAILED(G.d2d->CreateDevice(dxgi, &s_d2d))) {
    s_state = -1; return;
  }
  EnumDisplayMonitors(nullptr, nullptr, AddMonitor, (LPARAM)&s_caps);
  s_quit = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!s_quit || s_caps.empty()) { s_state = -1; return; }
  StartThread();
}

// ApplyDisplayChange: a display plugged in, removed, moved or resized. Same device (backdrop.cpp's DirectComposition
// device is built on it), new sessions. Glass on a display goes to the DWM blur until its first new frame.
void CaptureDisplaysChanged(bool force) {
  if (s_state != 2) return;
  std::vector<std::unique_ptr<Cap>> now;
  EnumDisplayMonitors(nullptr, nullptr, AddMonitor, (LPARAM)&now);
  bool same = now.size() == s_caps.size();
  for (size_t i = 0; same && i < now.size(); i++) same = now[i]->mon == s_caps[i]->mon && EqualRect(&now[i]->rc, &s_caps[i]->rc);
  if ((same && !force) || now.empty()) return;
  StopThread();
  s_caps = std::move(now);
  s_restarts++;
  StartThread();
  RenderAll();
}

void CaptureStop() {
  StopThread();
  if (s_quit) { CloseHandle(s_quit); s_quit = nullptr; }
  wchar_t path[MAX_PATH];
  if (GetEnvironmentVariableW(L"LARPOS_GLASS_STATS", path, MAX_PATH)) {
    FILE* f = nullptr;
    if (!_wfopen_s(&f, path, L"w") && f) {
      int ex = 0, fail = 0;
      for (auto& [h, e] : s_excl) { ex += e.excluded; fail += e.failed; }
      fprintf(f, "state,%d\naccess_borderless,%d\nframes,%u\nframe_msgs,%u\navg_copy_ms,%.3f\nlens_draws,%u\nframes_skipped_not_under_glass,%u\n"
                 "avg_lens_draw_ms,%.3f\nmax_lens_draw_ms,%.3f\nexcluded_windows,%d\nexclude_failed,%d\n",
              s_state.load(), s_access, s_frames.load(), s_st.msgs, s_st.msgs ? s_st.copyMs / s_st.msgs : 0.0, s_st.draws,
              s_st.skipped, s_st.draws ? s_st.drawMs / s_st.draws : 0.0, s_st.maxDrawMs, ex, fail);
      fprintf(f, "frames_all_dirty,%u\ndirty_rects,%u\nlast_dirty_rect,%ld,%ld,%ld,%ld\n", s_st.allFrames, s_st.rects,
              s_st.lastRect.left, s_st.lastRect.top, s_st.lastRect.right, s_st.lastRect.bottom);
      fprintf(f, "displays_captured,%zu\ncapture_restarts,%u\n", s_caps.size(), s_restarts);
      for (size_t i = 0; i < s_caps.size(); i++) {
        auto& c = *s_caps[i];
        fprintf(f, "display%zu,%ld,%ld,%ld,%ld,frames=%u\n", i, c.rc.left, c.rc.top, c.rc.right, c.rc.bottom, c.frames);
      }
      BackdropWriteStats(f);
      fclose(f);
    }
  }
}

// Keeps a window out of the capture so the glass never refracts itself. A window that is already on screen may
// still be in the newest frame, so its captured backdrop is used only from the second frame (per display) after.
void CaptureExcludeWindow(HWND h) {
  if (!CaptureGlassExpected() || s_state < 0 || !h) return;
  Excl& e = s_excl[h];
  if (e.excluded || e.failed) return;
  if (SetWindowDisplayAffinity(h, WDA_EXCLUDEFROMCAPTURE)) {
    e.excluded = true;
    e.readyAfter = IsWindowVisible(h) ? s_frames.load() + 2 * (unsigned)std::max<size_t>(1, s_caps.size()) : 0;
  } else {
    e.failed = true;  // pre-2004 Windows: this surface keeps the DWM backdrop
  }
}
void CaptureExclude(Surface* s) {
  if (s->hwnd && s->sysBackdrop && !s->glass.empty()) CaptureExcludeWindow(s->hwnd);
}

int CaptureDisplaysWithFrames() {
  int n = 0;
  if (s_state == 2) for (auto& c : s_caps) n += c->haveFrame;
  return n;
}

bool CaptureCovers(POINT p) {
  if (s_state != 2) return false;
  Cap* c = CapAt(p);
  return c && c->haveFrame;
}

// Decided from where Render() is about to put the surface, which may be a different display than its window now.
bool CaptureUsable(Surface* s) {
  if (s_state != 2 || !s->hwnd) return false;
  auto it = s_excl.find(s->hwnd);
  if (it == s_excl.end() || !it->second.excluded || s_frames.load() < it->second.readyAfter) return false;
  return CaptureCovers({(LONG)std::lround((s->x + s->w / 2) * s->Sc()), (LONG)std::lround((s->y + s->h / 2) * s->Sc())});
}

ID2D1Device* CaptureD2DDevice() { return s_d2d; }

ID2D1Bitmap1* CaptureScreenBitmap(ID2D1DeviceContext* dc, POINT p, RECT* mon) {
  Cap* c = CapAt(p);
  if (!c || !c->last) return nullptr;
  if (!c->lastBmp) {
    Com<IDXGISurface> surf;
    if (FAILED(c->last->QueryInterface(__uuidof(IDXGISurface), (void**)&surf))) return nullptr;
    auto bp = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE,
                                      D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.f, 96.f);
    if (FAILED(dc->CreateBitmapFromDxgiSurface(surf, &bp, &c->lastBmp))) return nullptr;
  }
  *mon = c->rc;
  return c->lastBmp;
}

unsigned CaptureFrameSeq() { return s_st.msgs; }
void CaptureNoteDraw(double ms) { s_st.draws++; s_st.drawMs += ms; s_st.maxDrawMs = std::max(s_st.maxDrawMs, ms); }
void CaptureNoteSkip() { s_st.skipped++; }

// Main window, WM_APP + 7: new frames arrived (or capture failed).
void CaptureOnFrame() {
  s_posted = false;
  s_st.msgs++;
  if (s_state < 0) {
    for (auto& [h, e] : s_excl) if (e.excluded) { SetWindowDisplayAffinity(h, WDA_NONE); e.excluded = false; }
    RenderAll();
    return;
  }
  std::vector<RECT> dirty;  // screen pixels; a fully dirty frame adds its whole display
  bool first = false;
  for (auto& cp : s_caps) {
    Cap& c = *cp;
    wgc::Direct3D11CaptureFrame frame{nullptr};
    std::vector<RECT> d;
    bool all;
    {
      std::lock_guard<std::mutex> l(s_mx);
      frame = c.pending;
      c.pending = nullptr;
      d.swap(c.pendDirty);
      all = c.pendAll;
      c.pendAll = false;
    }
    if (!frame) continue;
    LARGE_INTEGER t0, t1;
    QueryPerformanceCounter(&t0);
    Com<ID3D11Texture2D> tex;
    // try_as (not as): .as<>() throws on a raced/closed frame surface, and a throw escaping MainProc terminates the app.
    auto access = frame.Surface().try_as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
    if (!access || FAILED(access->GetInterface(__uuidof(ID3D11Texture2D), (void**)&tex))) { frame.Close(); continue; }
    D3D11_TEXTURE2D_DESC td;
    tex->GetDesc(&td);
    if (!c.last || td.Width != c.w || td.Height != c.h) {
      c.lastBmp.reset(); c.last.reset();
      D3D11_TEXTURE2D_DESC cd = td;
      cd.Usage = D3D11_USAGE_DEFAULT; cd.BindFlags = D3D11_BIND_SHADER_RESOURCE; cd.CPUAccessFlags = 0; cd.MiscFlags = 0;
      if (FAILED(s_dev->CreateTexture2D(&cd, nullptr, &c.last))) { frame.Close(); continue; }
      c.w = td.Width; c.h = td.Height;
      all = true;
    }
    s_ctx->CopyResource(c.last, tex);  // GPU-side; the frame goes straight back to the pool
    frame.Close();
    QueryPerformanceCounter(&t1);
    s_st.copyMs += Ms(t0, t1);
    c.frames++;
    for (auto& r : d) OffsetRect(&r, c.rc.left, c.rc.top);
    s_st.allFrames += all; s_st.rects += (unsigned)d.size();
    if (!d.empty()) s_st.lastRect = d.back();
    if (all) d.assign(1, c.rc);
    dirty.insert(dirty.end(), d.begin(), d.end());
    if (!c.haveFrame) { c.haveFrame = true; first = true; }
  }
  if (first) RenderAll();  // Glass() switches surfaces on that display to lensed shapes
  // Surfaces still on the DWM fallback (just excluded) switch over once their exclusion has reached the capture.
  for (auto* s : g_surfaces)
    if (s->visible && s->sysBackdrop && !s->glass.empty() && !s->capGlass && CaptureUsable(s)) s->Render();
  BackdropCaptureFrame(dirty, false);
}

// --bench: per-frame cost of the capture-glass lens (LensedBackdrop, as DrawLens runs it each frame) on a busy
// 1920x1080 frame. "before" = the old frost (sigma 14) without chroma; then the new frost without and with chroma.
// Each batch ends in a  1-pixel readback, so the time covers CPU effect setup and the GPU work.
void BenchLens(FILE* out) {
  Com<ID3D11Device> dev; Com<ID3D11DeviceContext> ctx; Com<IDXGIDevice> dxgi; Com<ID2D1Device> d2; Com<ID2D1DeviceContext> dc;
  if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                               D3D11_SDK_VERSION, &dev, nullptr, &ctx)) ||
      FAILED(dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgi)) || FAILED(G.d2d->CreateDevice(dxgi, &d2)) ||
      FAILED(d2->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc)))
    return;
  const UINT W = 1920, H = 1080;
  std::vector<uint32_t> px(size_t(W) * H);
  for (UINT y = 0; y < H; y++)
    for (UINT x = 0; x < W; x++) px[size_t(y) * W + x] = ((x / 24 + y / 24) & 1) ? 0xFFF0F0F0u : 0xFF202020u;  // hard edges
  auto pf = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
  Com<ID2D1Bitmap1> scr, target, stage;
  if (FAILED(dc->CreateBitmap(D2D1::SizeU(W, H), px.data(), W * 4, D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, pf), &scr)) ||
      FAILED(dc->CreateBitmap(D2D1::SizeU(W, H), nullptr, 0, D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, pf), &target)) ||
      FAILED(dc->CreateBitmap(D2D1::SizeU(1, 1), nullptr, 0,
                              D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, pf), &stage)))
    return;
  dc->SetTarget(target);
  dc->SetDpi(96.f, 96.f);
  int failed = 0;
  struct Case { const char* name; D2D1_RECT_F r; float rad, sigma; } cases[] = {
      {"lens-dock", {300, 950, 1620, 1060}, 24, 6}, {"lens-menu", {10, 30, 290, 360}, 10, 9}, {"lens-about", {1000, 130, 1310, 560}, 18, 11}};
  LARGE_INTEGER f; QueryPerformanceFrequency(&f);
  float keep = g_chroma;
  for (auto& c : cases) {
    float m = std::min(c.r.right - c.r.left, c.r.bottom - c.r.top);
    float band = std::min(std::clamp(c.rad * 0.6f + 2.5f, 6.f, 16.f), m * 0.3f), disp = band * 0.45f;
    struct Mode { const char* name; float sigma, chroma; } modes[] = {{"before", 14, 0}, {"new-no-chroma", c.sigma, 0}, {"new", c.sigma, keep}};
    std::vector<double> t[3];
    for (int round = 0; round < 15; round++) {
      int mi = round % 3;
      g_chroma = modes[mi].chroma;
      const int warm = 5, n = 60;
      LARGE_INTEGER t0{}, t1{};
      for (int k = 0; k < warm + n; k++) {
        if (k == warm) QueryPerformanceCounter(&t0);
        ID2D1DeviceContext* d = dc;
        d->BeginDraw();
        d->Clear(D2D1::ColorF(0, 0, 0, 0));
        Com<ID2D1Effect> fx, rim; D2D1_POINT_2F at;
        if (LensedBackdrop(d, scr, c.r, c.rad, band, disp, modes[mi].sigma, fx, &at, &rim)) {
          d->DrawImage(fx, at);
          if (rim) {  // as DrawLens: chroma split over the rim strips only
            D2D1_RECT_F st[4];
            LensRimStrips(c.r, c.rad, band, st);
            for (auto& r : st)
              if (r.right > r.left && r.bottom > r.top)
                d->DrawImage(rim, D2D1::Point2F(r.left, r.top), D2D1::RectF(r.left - at.x, r.top - at.y, r.right - at.x, r.bottom - at.y));
          }
        } else failed++;
        if (FAILED(d->EndDraw())) failed++;
        if (k == warm - 1 || k == warm + n - 1) {  // drain the GPU queue at the start and end of the timed batch
          D2D1_POINT_2U z{0, 0}; D2D1_RECT_U one{(UINT)c.r.left + 20, (UINT)c.r.top + 4, (UINT)c.r.left + 21, (UINT)c.r.top + 5};
          D2D1_MAPPED_RECT mr;
          stage->CopyFromBitmap(&z, target, &one);
          if (SUCCEEDED(stage->Map(D2D1_MAP_OPTIONS_READ, &mr))) stage->Unmap();
          if (k == warm - 1) QueryPerformanceCounter(&t0);
        }
      }
      QueryPerformanceCounter(&t1);
      t[mi].push_back((t1.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart / n);
    }
    for (int i = 0; i < 3; i++) {
      std::sort(t[i].begin(), t[i].end());
      fprintf(out, "%s,%dx%d,%s,%.3f\n", c.name, (int)(c.r.right - c.r.left), (int)(c.r.bottom - c.r.top), modes[i].name, t[i][t[i].size() / 2]);
    }
  }
  if (failed) fprintf(out, "lens-errors,%d\n", failed);
  // LARPOS_BENCH_DUMP=<file>: raw BGRA of the last frame (About case, chroma on), for checking the rim by eye.
  wchar_t dump[MAX_PATH];
  if (GetEnvironmentVariableW(L"LARPOS_BENCH_DUMP", dump, MAX_PATH)) {
    Com<ID2D1Bitmap1> all;
    D2D1_MAPPED_RECT mr;
    if (SUCCEEDED(dc->CreateBitmap(D2D1::SizeU(W, H), nullptr, 0,
                                   D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, pf), &all)) &&
        SUCCEEDED(all->CopyFromBitmap(nullptr, target, nullptr)) && SUCCEEDED(all->Map(D2D1_MAP_OPTIONS_READ, &mr))) {
      FILE* f2 = nullptr;
      if (!_wfopen_s(&f2, dump, L"wb") && f2) {
        for (UINT y = 0; y < H; y++) fwrite(mr.bits + size_t(y) * mr.pitch, 4, W, f2);
        fclose(f2);
      }
      all->Unmap();
    }
  }
  g_chroma = keep;
}
