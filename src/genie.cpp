// LarpOS - macOS genie minimize.
// A window being minimized is sucked into its app's Dock icon, and one restored from the Dock pours back out of it.
// Windows has no way to warp another app's window, so genie takes one picture of it and warps that on the GPU: a DWM
// thumbnail (the API behind the taskbar's previews; DWM keeps a minimized window's last picture) is shown on a
// window of ours, Windows.Graphics.Capture grabs that window once (a minimized window can't be captured directly),
// and Direct3D draws the picture as a fine mesh bent along the genie funnel, 4x antialiased and mipmapped, one frame
// per display refresh, on a click-through window kept just below the Dock so the window disappears into the icon.
// If any of that is unavailable it falls back to moving DWM thumbnail strips (stepped edges, DWM-limited frame rate).
// Windows' own minimize animation is off while this runs (main.cpp), so the two don't play together.
#include "common.h"
#include <dwmapi.h>
#include <d3d11.h>
#include <dxgi1_3.h>
#include <dcomp.h>
#include <d3dcompiler.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <atomic>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dcomp.lib")
#pragma comment(lib, "d3dcompiler.lib")

static float Clamp01(float x) { return x < 0 ? 0 : x > 1 ? 1 : x; }
static float Smooth(float x) { x = Clamp01(x); return x * x * (3 - 2 * x); }

// The funnel runs from the window's top edge down to the icon's top. First the bottom of the window pinches in toward
// the icon (squeeze, 0-40% of the time), then the rows slide down the funnel, the bottom row leading, and are squashed
// into the icon (slide, 20-100%). A row narrows with how far down the funnel it is, so the sides form macOS's S-curve.
static GenieRow GenieMeshDown(RectF win, RectF icon, float p, float v) {
  float squeeze = Smooth(p / 0.4f);
  float slide = Smooth((p - 0.2f) / 0.8f);
  float s = Clamp01(slide * 2 - (1 - v));  // this row's way into the icon; the top row starts halfway through
  float y0 = win.top + v * (win.bottom - win.top), y1 = icon.top + v * (icon.bottom - icon.top);
  float y = y0 + (y1 - y0) * s;
  float f = Smooth((y - win.top) / std::max(1.f, icon.top - win.top));
  float k = std::max(f * squeeze, s);
  return {y, win.left + (icon.left - win.left) * k, win.right + (icon.right - win.right) * k};
}

// v is always the row's place in the picture from its top. When the icon sits higher than the window (the Dock on
// the display above this one), the same funnel runs upward: mirrored top to bottom, so the top row leads into the icon.
GenieRow GenieMesh(RectF win, RectF icon, float p, float v) {
  if (icon.top > win.top) return GenieMeshDown(win, icon, p, v);
  GenieRow r = GenieMeshDown(RF(win.left, -win.bottom, win.right, -win.top), RF(icon.left, -icon.bottom, icon.right, -icon.top), p, 1 - v);
  return {-r.y, r.l, r.r};
}

// DWM keeps up with only ~20 moving thumbnails at 60 Hz (win-compat measured 51 fps at 20, 27-30 at 48 on Theo's
// laptop), and each strip is a rectangle, so the curved sides come out as steps. Spending the strips where the sides
// bend most keeps every step about the same small size: boundaries at equal shares of edge travel plus some height.
void GenieStrips(RectF win, RectF icon, float p, int n, float* v) {
  const int S = 160;
  float cum[S + 1];
  cum[0] = 0;
  GenieRow prev = GenieMesh(win, icon, p, 0);
  for (int i = 1; i <= S; i++) {
    GenieRow r = GenieMesh(win, icon, p, float(i) / S);
    cum[i] = cum[i - 1] + std::abs(r.l - prev.l) + std::abs(r.r - prev.r) + 0.35f * std::abs(r.y - prev.y);
    prev = r;
  }
  v[0] = 0; v[n] = 1;
  for (int k = 1, j = 1; k < n; k++) {
    if (cum[S] < 1e-3f) { v[k] = float(k) / n; continue; }
    float target = cum[S] * k / n;
    while (j < S && cum[j] < target) j++;
    float a = cum[j - 1], b = cum[j];
    v[k] = (j - 1 + (b > a ? (target - a) / (b - a) : 0)) / S;
  }
}

namespace {
// cap/th/size: the minimize stand-in made by ShowStandIn on the hook's thread (null when there is none).
struct Job {
  HWND src; RECT frame, icon; bool restore; float seconds; LONGLONG queued = 0;
  HWND cap = nullptr; HTHUMBNAIL th = nullptr; SIZE size{};
};

HWINEVENTHOOK s_hook = nullptr;
std::atomic<bool> s_on{false}, s_stop{false};
std::atomic<int> s_running{0};
// Leaked on purpose: detached animation/shader threads (Launch, GenieStart) can still be running when CRT static
// destruction starts at process exit; a destroyed mutex/set under a live thread is an AV on quit.
auto& s_mx = *new std::mutex;
auto& s_busy = *new std::set<HWND>;  // windows with an animation playing
const int kStrips = 20;     // see GenieStrips
const int kMaxAtOnce = 2;   // DWM's budget (Win+M minimizes everything): the rest just vanish

// A window that would have a taskbar button (the Dock previews' rules), LarpOS's own Finder windows included.
bool Animatable(HWND h) {
  if (!IsWindow(h) || !IsWindowVisible(h) || GetWindow(h, GW_OWNER)) return false;
  LONG ex = GetWindowLongW(h, GWL_EXSTYLE);
  if (!(ex & WS_EX_APPWINDOW) && (ex & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE))) return false;
  BOOL ck = FALSE; DwmGetWindowAttribute(h, DWMWA_CLOAKED, &ck, sizeof(ck));
  DWORD aff = WDA_NONE;  // hidden from capture: DWM would show a stand-in
  return !ck && GetWindowTextLengthW(h) > 0 && !(GetWindowDisplayAffinity(h, &aff) && aff != WDA_NONE);
}

// Last on-screen visible frame of windows that were in front (main.cpp reports the front window's moves). A snapped
// window (Win+arrow, drag to an edge, Snap layouts) is minimized and restored at its snapped spot, but its placement
// only holds the spot from before the snap, so FrameOf needs this record to know where it really was.
std::mutex s_frameMx;
std::unordered_map<HWND, RECT> s_lastFrame;

bool LastFrame(HWND h, RECT* r) {
  std::lock_guard<std::mutex> l(s_frameMx);
  auto it = s_lastFrame.find(h);
  if (it == s_lastFrame.end()) return false;
  *r = it->second;
  return true;
}

// Visible frame (no invisible resize borders), in physical screen pixels, that a minimized window had and restores to
// (win-compat, tested on normal, tool, borderless, maximized, LarpOS full-screen and Store windows). A thumbnail of h
// makes the size exact: its source size is the visible size the window restores to (File Explorer's minimized caption
// reports no bottom border). The window's last recorded frame wins when its size agrees with the thumbnail (or there
// is no thumbnail to check against): that is the snapped spot for a snapped window and the same spot otherwise.
bool FrameOf(HWND h, RECT* r, HTHUMBNAIL th = nullptr) {
  if (!h || !r || !IsWindow(h)) return false;
  if (!IsIconic(h))
    return SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS, r, sizeof *r)) || GetWindowRect(h, r);
  WINDOWPLACEMENT wp{sizeof wp};
  if (!GetWindowPlacement(h, &wp)) return false;
  RECT n = wp.rcNormalPosition;
  MONITORINFO mi{sizeof mi};
  SIZE ss{};
  bool haveSize = th && SUCCEEDED(DwmQueryThumbnailSourceSize(th, &ss)) && ss.cx > 0 && ss.cy > 0;
  RECT last{};
  if (!(wp.flags & WPF_RESTORETOMAXIMIZED) && LastFrame(h, &last) &&
      (!haveSize || (last.right - last.left == ss.cx && last.bottom - last.top == ss.cy))) {
    *r = last;
    return true;
  }
  // Workspace coordinates (every window but tool windows): screen coordinates shifted by what appbars take off the
  // top/left of the window's monitor. On the main display that is LarpOS's menu bar.
  if (!(GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) && GetMonitorInfoW(MonitorFromRect(&n, MONITOR_DEFAULTTONEAREST), &mi))
    OffsetRect(&n, mi.rcWork.left - mi.rcMonitor.left, mi.rcWork.top - mi.rcMonitor.top);
  if (!GetMonitorInfoW(MonitorFromRect(&n, MONITOR_DEFAULTTONEAREST), &mi)) return false;
  if (wp.flags & WPF_RESTORETOMAXIMIZED) { *r = mi.rcWork; return true; }  // a maximized frame is the work area
  // The minimized caption at -32000 keeps the frame style's side and top invisible borders; its bottom one can be 0.
  RECT wr{}, fb{};
  if (GetWindowRect(h, &wr) && SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS, &fb, sizeof fb)) &&
      fb.left >= wr.left && fb.top >= wr.top && fb.right <= wr.right && fb.bottom <= wr.bottom) {
    LONG l = fb.left - wr.left, t = fb.top - wr.top, rr = wr.right - fb.right, b = wr.bottom - fb.bottom;
    if (b < l && (GetWindowLongPtrW(h, GWL_STYLE) & WS_THICKFRAME)) b = l;
    n.left += l; n.top += t; n.right -= rr; n.bottom -= b;
  }
  if (haveSize) { n.right = n.left + ss.cx; n.bottom = n.top + ss.cy; }
  *r = n;
  return r->right > r->left && r->bottom > r->top;
}

void BringForward(HWND h) {
  HWND t = GetLastActivePopup(h);
  if (!t || !IsWindowVisible(t)) t = h;
  if (SetForegroundWindow(t)) return;
  DWORD fgT = GetWindowThreadProcessId(GetForegroundWindow(), nullptr), me = GetCurrentThreadId();
  if (fgT && fgT != me && AttachThreadInput(me, fgT, TRUE)) { SetForegroundWindow(t); AttachThreadInput(me, fgT, FALSE); }
}

const wchar_t kHostClass[] = L"LarpOSGenieHost";

HWND NewHost() {
  // Same window kind as the Dock previews' thumbnail host: no surface of its own, so only what we put on it shows.
  return CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TRANSPARENT,
                         kHostClass, L"", WS_POPUP | WS_DISABLED, 0, 0, 1, 1, nullptr, nullptr, g_inst, nullptr);
}

// Just below the Dock, so the window goes into the icon instead of over it.
void ShowBelowDock(HWND h, const RECT* at) {
  HWND dock = DockWindow();
  UINT f = SWP_NOACTIVATE | SWP_SHOWWINDOW | (at ? 0 : SWP_NOMOVE | SWP_NOSIZE);
  SetWindowPos(h, dock ? dock : HWND_TOPMOST, at ? at->left : 0, at ? at->top : 0, at ? at->right - at->left : 0,
               at ? at->bottom - at->top : 0, f);
}

void Pump() { MSG m; while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m); }

// Windows hides a window the moment it minimizes (its own animation is off, see main.cpp), so unless the window's
// picture is back on screen in the same composed frame, the window blinks out and back before genie starts. Made on
// the genie thread, after its GPU setup, the picture came 28-74 ms late (2-4 frames). So it's put up here, on the
// hook's thread, before anything slow. The window belongs to this thread: DropStandIn takes the thumbnail off at once
// (from any thread) and posts WM_CLOSE so this thread destroys it.
void ShowStandIn(Job& j) {
  j.cap = NewHost();
  if (!j.cap) return;
  if (FAILED(DwmRegisterThumbnail(j.cap, j.src, &j.th)) || FAILED(DwmQueryThumbnailSourceSize(j.th, &j.size)) ||
      j.size.cx < 32 || j.size.cy < 32 || j.size.cx > 16384 || j.size.cy > 16384) {
    if (j.th) DwmUnregisterThumbnail(j.th);
    DestroyWindow(j.cap);
    j.cap = nullptr; j.th = nullptr; j.size = {};
    return;
  }
  FrameOf(j.src, &j.frame, j.th);
  DWM_THUMBNAIL_PROPERTIES tp{};
  tp.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_VISIBLE | DWM_TNP_OPACITY | DWM_TNP_SOURCECLIENTAREAONLY;
  tp.rcDestination = {0, 0, j.size.cx, j.size.cy};
  tp.fVisible = TRUE;
  tp.opacity = 255;
  tp.fSourceClientAreaOnly = FALSE;
  DwmUpdateThumbnailProperties(j.th, &tp);
  RECT at{j.frame.left, j.frame.top, j.frame.left + j.size.cx, j.frame.top + j.size.cy};
  ShowBelowDock(j.cap, &at);
}

void DropStandIn(Job& j) {
  if (j.th) { DwmUnregisterThumbnail(j.th); j.th = nullptr; }
  if (j.cap) { PostMessageW(j.cap, WM_CLOSE, 0, 0); j.cap = nullptr; }
}

// ---- GPU path ----
using winrt::com_ptr;
namespace wgc = winrt::Windows::Graphics::Capture;

// One device for every animation, made on first use and released after kGpuIdleMs without genie: after a minimize the
// device and driver hold ~35 MB of process memory and ~35 MB of GPU memory. Making it again delays that minimize's
// start by ~50 ms; the shaders stay compiled.
// Its immediate context isn't safe to share, so animations draw under s_gpuMx (two at most, see kMaxAtOnce).
const DWORD kGpuIdleMs = 20000;
struct Gpu {
  com_ptr<ID3D11Device> dev;
  com_ptr<ID3D11DeviceContext> ctx;
  com_ptr<IDXGIFactory2> factory;
  com_ptr<IDCompositionDevice> dcomp;
  com_ptr<ID3D11VertexShader> vs;
  com_ptr<ID3D11PixelShader> ps;
  com_ptr<ID3D11InputLayout> layout;
  com_ptr<ID3D11SamplerState> sampler;
  com_ptr<ID3D11RasterizerState> raster;
  com_ptr<ID3D11BlendState> blend;
  com_ptr<ID3D11Buffer> indices;
  winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice wdev{nullptr};
  UINT msaa = 1;
};
auto& s_gpuMx = *new std::mutex;  // leaked: see s_mx above
std::shared_ptr<Gpu> s_gpu;
bool s_gpuFailed = false;

const int kRows = 128, kCols = 8;  // rows ~4-8 px apart on a laptop-sized window: the sides come out as smooth curves
struct Vtx { float x, y, u, v, a; };

const char kShader[] = R"(
struct V { float2 p : POSITION; float2 uv : TEXCOORD; float a : ALPHA; };
struct P { float4 p : SV_Position; float2 uv : TEXCOORD; float a : ALPHA; };
P vs(V i) { P o; o.p = float4(i.p, 0, 1); o.uv = i.uv; o.a = i.a; return o; }
Texture2D t : register(t0);
SamplerState s : register(s0);
float4 ps(P i) : SV_Target { return t.Sample(s, i.uv) * i.a; }
)";

com_ptr<ID3DBlob> s_vsb, s_psb;  // compiled once (GenieStart), kept across device releases

bool CompileShaders() {
  if (s_vsb && s_psb) return true;
  com_ptr<ID3DBlob> vsb, psb;
  if (FAILED(D3DCompile(kShader, sizeof kShader - 1, nullptr, nullptr, nullptr, "vs", "vs_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, vsb.put(), nullptr)) ||
      FAILED(D3DCompile(kShader, sizeof kShader - 1, nullptr, nullptr, nullptr, "ps", "ps_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, psb.put(), nullptr)))
    return false;
  s_vsb = vsb; s_psb = psb;
  return true;
}

std::shared_ptr<Gpu> MakeGpu() {
  if (!CompileShaders()) return nullptr;
  auto g = std::make_shared<Gpu>();
  D3D_FEATURE_LEVEL want[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
  if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, want,
                               ARRAYSIZE(want), D3D11_SDK_VERSION, g->dev.put(), nullptr, g->ctx.put())))
    return nullptr;
  auto dxgi = g->dev.try_as<IDXGIDevice>();
  com_ptr<IDXGIAdapter> ad;
  if (!dxgi || FAILED(dxgi->GetAdapter(ad.put())) || FAILED(ad->GetParent(IID_PPV_ARGS(g->factory.put())))) return nullptr;
  if (FAILED(DCompositionCreateDevice(dxgi.get(), IID_PPV_ARGS(g->dcomp.put())))) return nullptr;
  com_ptr<::IInspectable> insp;
  if (FAILED(CreateDirect3D11DeviceFromDXGIDevice(dxgi.get(), insp.put()))) return nullptr;
  g->wdev = insp.as<winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice>();
  ID3DBlob *vsb = s_vsb.get(), *psb = s_psb.get();
  if (FAILED(g->dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, g->vs.put())) ||
      FAILED(g->dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, g->ps.put())))
    return nullptr;
  D3D11_INPUT_ELEMENT_DESC il[] = {
      {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
      {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
      {"ALPHA", 0, DXGI_FORMAT_R32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0}};
  if (FAILED(g->dev->CreateInputLayout(il, 3, vsb->GetBufferPointer(), vsb->GetBufferSize(), g->layout.put()))) return nullptr;
  // Trilinear + anisotropic: rows squashed into the icon shrink smoothly instead of shimmering.
  D3D11_SAMPLER_DESC sd{};
  sd.Filter = D3D11_FILTER_ANISOTROPIC;
  sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  sd.MaxAnisotropy = 8;
  sd.MaxLOD = D3D11_FLOAT32_MAX;
  if (FAILED(g->dev->CreateSamplerState(&sd, g->sampler.put()))) return nullptr;
  UINT q = 0;
  if (SUCCEEDED(g->dev->CheckMultisampleQualityLevels(DXGI_FORMAT_B8G8R8A8_UNORM, 4, &q)) && q > 0) g->msaa = 4;
  D3D11_RASTERIZER_DESC rd{};
  rd.FillMode = D3D11_FILL_SOLID;
  rd.CullMode = D3D11_CULL_NONE;
  rd.MultisampleEnable = g->msaa > 1;
  rd.AntialiasedLineEnable = FALSE;
  rd.DepthClipEnable = TRUE;
  if (FAILED(g->dev->CreateRasterizerState(&rd, g->raster.put()))) return nullptr;
  D3D11_BLEND_DESC bd{};  // premultiplied "over"
  bd.RenderTarget[0] = {TRUE, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD,
                        D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL};
  if (FAILED(g->dev->CreateBlendState(&bd, g->blend.put()))) return nullptr;
  std::vector<uint16_t> idx;
  for (int r = 0; r < kRows; r++)
    for (int c = 0; c < kCols; c++) {
      uint16_t a = uint16_t(r * (kCols + 1) + c), b = uint16_t(a + 1), d = uint16_t(a + kCols + 1), e = uint16_t(d + 1);
      idx.insert(idx.end(), {a, b, d, b, e, d});
    }
  D3D11_BUFFER_DESC ib{UINT(idx.size() * 2), D3D11_USAGE_IMMUTABLE, D3D11_BIND_INDEX_BUFFER, 0, 0, 0};
  D3D11_SUBRESOURCE_DATA id{idx.data()};
  if (FAILED(g->dev->CreateBuffer(&ib, &id, g->indices.put()))) return nullptr;
  return g;
}

std::shared_ptr<Gpu> GetGpu() {
  std::lock_guard<std::mutex> l(s_gpuMx);
  if (!s_gpu && !s_gpuFailed) {
    try { s_gpu = MakeGpu(); } catch (...) { s_gpu = nullptr; }
    s_gpuFailed = !s_gpu;
  }
  return s_gpu;
}

void DropGpu(const std::shared_ptr<Gpu>& g) {  // device lost (driver update, GPU reset): make a new one next time
  std::lock_guard<std::mutex> l(s_gpuMx);
  if (s_gpu == g) s_gpu = nullptr;
}

// D3D11 destroys released resources only once the context lets go of them and flushes: without this an idle device
// keeps the last animation's window picture (bound as a shader input) and buffers alive. Call under s_gpuMx.
void Unbind(Gpu& g) {
  g.ctx->ClearState();
  g.ctx->Flush();
}

PTP_TIMER s_idleTimer = nullptr;  // under s_mx

void CALLBACK OnGpuIdle(PTP_CALLBACK_INSTANCE, void*, PTP_TIMER) {
  std::lock_guard<std::mutex> l(s_gpuMx);
  if (s_running > 0 || !s_gpu) return;
  Unbind(*s_gpu);
  s_gpu = nullptr;
}

void ArmGpuIdle() {
  std::lock_guard<std::mutex> l(s_mx);
  if (!s_on) return;
  if (!s_idleTimer) s_idleTimer = CreateThreadpoolTimer(OnGpuIdle, nullptr, nullptr);
  if (!s_idleTimer) return;
  ULARGE_INTEGER due;
  due.QuadPart = ULONGLONG(-LONGLONG(kGpuIdleMs) * 10000);  // relative, 100 ns units
  FILETIME ft{due.LowPart, due.HighPart};
  SetThreadpoolTimer(s_idleTimer, &ft, 0, 1000);  // re-arming pushes the release back
}

// The window's picture as a mipmapped texture: a DWM thumbnail of it at 1:1 on `cap` (placed over the window's frame),
// grabbed once with Windows.Graphics.Capture. Waits up to ~300 ms for a frame that actually has the thumbnail in it.
thread_local std::string s_snapInfo;  // stats: capture timing
double MsSince(LONGLONG q) { LARGE_INTEGER f, n; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&n); return (n.QuadPart - q) * 1000.0 / f.QuadPart; }

// prep runs while the first frame is on its way; the session and pool are handed back to be closed after the animation
// (closing takes ~10-20 ms, which would otherwise delay the start).
com_ptr<ID3D11ShaderResourceView> Snap(Gpu& g, HWND cap, SIZE size, LONGLONG t0, const std::function<bool()>& prep,
                                       wgc::GraphicsCaptureSession& keepSession, wgc::Direct3D11CaptureFramePool& keepPool) {
  char tb[48];
  s_snapInfo.clear();
  auto interop = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
  wgc::GraphicsCaptureItem item{nullptr};
  snprintf(tb, sizeof tb, "fac@%.0f,", MsSince(t0)); s_snapInfo += tb;
  if (FAILED(interop->CreateForWindow(cap, winrt::guid_of<wgc::GraphicsCaptureItem>(), winrt::put_abi(item))) || !item) return nullptr;
  snprintf(tb, sizeof tb, "item@%.0f,", MsSince(t0)); s_snapInfo += tb;
  auto pool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
      g.wdev, winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, item.Size());
  snprintf(tb, sizeof tb, "pool@%.0f,", MsSince(t0)); s_snapInfo += tb;
  auto session = pool.CreateCaptureSession(item);
  snprintf(tb, sizeof tb, "sess@%.0f,", MsSince(t0)); s_snapInfo += tb;
  try { session.IsBorderRequired(false); } catch (...) {}
  try { session.IsCursorCaptureEnabled(false); } catch (...) {}
  session.StartCapture();
  snprintf(tb, sizeof tb, "start@%.0f", MsSince(t0)); s_snapInfo += tb;
  keepSession = session;
  keepPool = pool;
  if (!prep()) return nullptr;
  snprintf(tb, sizeof tb, ",prep@%.0f", MsSince(t0)); s_snapInfo += tb;
  com_ptr<ID3D11Texture2D> tex;
  com_ptr<ID3D11ShaderResourceView> srv;
  D3D11_TEXTURE2D_DESC td{UINT(size.cx), UINT(size.cy), 0, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                          D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, 0, D3D11_RESOURCE_MISC_GENERATE_MIPS};
  D3D11_TEXTURE2D_DESC pd{1, 1, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0};
  com_ptr<ID3D11Texture2D> probe;
  if (FAILED(g.dev->CreateTexture2D(&td, nullptr, tex.put())) || FAILED(g.dev->CreateTexture2D(&pd, nullptr, probe.put()))) return nullptr;
  ULONGLONG until = GetTickCount64() + 300;
  bool got = false;
  while (!got && !s_stop && GetTickCount64() < until) {
    auto frame = pool.TryGetNextFrame();
    if (!frame) { Sleep(1); continue; }
    auto cs = frame.ContentSize();
    snprintf(tb, sizeof tb, ",f%dx%d@%.0f", cs.Width, cs.Height, MsSince(t0)); s_snapInfo += tb;
    if (cs.Width < size.cx || cs.Height < size.cy) { frame.Close(); continue; }
    auto access = frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
    com_ptr<ID3D11Texture2D> ft;
    if (FAILED(access->GetInterface(IID_PPV_ARGS(ft.put())))) break;
    std::lock_guard<std::mutex> l(s_gpuMx);
    D3D11_BOX all{0, 0, 0, UINT(size.cx), UINT(size.cy), 1};
    g.ctx->CopySubresourceRegion(tex.get(), 0, 0, 0, 0, ft.get(), 0, &all);
    // A frame grabbed before DWM drew the thumbnail is see-through in the middle: wait for the next one.
    D3D11_BOX mid{UINT(size.cx / 2), UINT(size.cy / 2), 0, UINT(size.cx / 2 + 1), UINT(size.cy / 2 + 1), 1};
    g.ctx->CopySubresourceRegion(probe.get(), 0, 0, 0, 0, ft.get(), 0, &mid);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (SUCCEEDED(g.ctx->Map(probe.get(), 0, D3D11_MAP_READ, 0, &m))) {
      got = (*(DWORD*)m.pData >> 24) != 0 || GetTickCount64() + 150 > until;
      g.ctx->Unmap(probe.get(), 0);
    }
    frame.Close();
  }
  if (!got) return nullptr;
  std::lock_guard<std::mutex> l(s_gpuMx);
  if (FAILED(g.dev->CreateShaderResourceView(tex.get(), nullptr, srv.put()))) return nullptr;
  g.ctx->GenerateMips(srv.get());
  return srv;
}

// Returns false, having shown nothing, when the GPU path can't run; Play then uses the thumbnail strips.
bool PlayMesh(Job& j) {
  auto gp = GetGpu();
  if (!gp) return false;
  Gpu& g = *gp;
  // Going down, the capture window is the stand-in ShowStandIn already put up where the window was. If it failed
  // (or coming back up) a capture window is made here; coming back up it stays hidden (still capturable when cloaked),
  // as the window isn't on screen yet. A failed run leaves the stand-in for PlayStrips.
  const bool ownCap = !j.cap;
  HWND cap = j.cap;
  HTHUMBNAIL th = j.th;
  SIZE src = j.size;
  auto cleanupCap = [&] {
    if (ownCap) {
      if (th) DwmUnregisterThumbnail(th);
      if (cap) DestroyWindow(cap);
    } else {
      DropStandIn(j);
    }
    th = nullptr; cap = nullptr;
  };
  if (ownCap) {
    cap = NewHost();
    if (!cap || FAILED(DwmRegisterThumbnail(cap, j.src, &th)) || FAILED(DwmQueryThumbnailSourceSize(th, &src)) ||
        src.cx < 32 || src.cy < 32 || src.cx > 16384 || src.cy > 16384) {
      cleanupCap();
      return false;
    }
    FrameOf(j.src, &j.frame, th);
    DWM_THUMBNAIL_PROPERTIES tp{};
    tp.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_VISIBLE | DWM_TNP_OPACITY | DWM_TNP_SOURCECLIENTAREAONLY;
    tp.rcDestination = {0, 0, src.cx, src.cy};
    tp.fVisible = TRUE;
    tp.opacity = 255;
    tp.fSourceClientAreaOnly = FALSE;
    DwmUpdateThumbnailProperties(th, &tp);
    RECT capAt{j.frame.left, j.frame.top, j.frame.left + src.cx, j.frame.top + src.cy};
    if (j.restore) { BOOL ck = TRUE; DwmSetWindowAttribute(cap, DWMWA_CLOAK, &ck, sizeof ck); }
    ShowBelowDock(cap, &capAt);
  }

  RECT bb;
  UnionRect(&bb, &j.frame, &j.icon);
  InflateRect(&bb, 2, 2);
  const UINT W = UINT(bb.right - bb.left), H = UINT(bb.bottom - bb.top);
  RectF win = RF((float)j.frame.left - bb.left, (float)j.frame.top - bb.top, (float)j.frame.right - bb.left, (float)j.frame.bottom - bb.top);
  RectF ic = RF((float)j.icon.left - bb.left, (float)j.icon.top - bb.top, (float)j.icon.right - bb.left, (float)j.icon.bottom - bb.top);

  HWND host = NewHost();
  com_ptr<IDXGISwapChain1> sc;
  com_ptr<ID3D11Texture2D> ms;
  com_ptr<ID3D11RenderTargetView> rtv;
  com_ptr<ID3D11Buffer> vb;
  com_ptr<IDCompositionTarget> target;
  com_ptr<IDCompositionVisual> visual;
  HANDLE wait = nullptr;
  auto setup = [&]() -> bool {
    bool ok = host != nullptr;
    std::lock_guard<std::mutex> l(s_gpuMx);
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = W; sd.Height = H;
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc = {1, 0};
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    sd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    D3D11_TEXTURE2D_DESC md{W, H, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {g.msaa, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0};
    D3D11_BUFFER_DESC vd{UINT(sizeof(Vtx) * (kRows + 1) * (kCols + 1)), D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
    ok = ok && SUCCEEDED(g.factory->CreateSwapChainForComposition(g.dev.get(), &sd, nullptr, sc.put())) &&
         SUCCEEDED(g.dev->CreateTexture2D(&md, nullptr, ms.put())) && SUCCEEDED(g.dev->CreateRenderTargetView(ms.get(), nullptr, rtv.put())) &&
         SUCCEEDED(g.dev->CreateBuffer(&vd, nullptr, vb.put())) &&
         SUCCEEDED(g.dcomp->CreateTargetForHwnd(host, TRUE, target.put())) && SUCCEEDED(g.dcomp->CreateVisual(visual.put())) &&
         SUCCEEDED(visual->SetContent(sc.get())) && SUCCEEDED(target->SetRoot(visual.get())) && SUCCEEDED(g.dcomp->Commit());
    if (ok)
      if (auto sc2 = sc.try_as<IDXGISwapChain2>()) { sc2->SetMaximumFrameLatency(1); wait = sc2->GetFrameLatencyWaitableObject(); }
    if (ok) SetWindowPos(host, nullptr, bb.left, bb.top, W, H, SWP_NOZORDER | SWP_NOACTIVATE);
    // A swap chain's first Present costs a couple of refreshes: get it done (blank, window still hidden) while the
    // capture is on its way.
    com_ptr<ID3D11Texture2D> back;
    if (ok && SUCCEEDED(sc->GetBuffer(0, IID_PPV_ARGS(back.put())))) {
      com_ptr<ID3D11RenderTargetView> brt;
      const float clear[4] = {0, 0, 0, 0};
      if (SUCCEEDED(g.dev->CreateRenderTargetView(back.get(), nullptr, brt.put()))) g.ctx->ClearRenderTargetView(brt.get(), clear);
      ok = SUCCEEDED(sc->Present(0, 0));
    }
    return ok;
  };
  wgc::GraphicsCaptureSession session{nullptr};
  wgc::Direct3D11CaptureFramePool pool{nullptr};
  auto closeCapture = [&] {
    try { if (session) session.Close(); if (pool) pool.Close(); } catch (...) {}
    session = nullptr;
    pool = nullptr;
  };
  com_ptr<ID3D11ShaderResourceView> pic;
  auto releaseGpu = [&] {  // this animation's picture, mesh, MSAA target and swap chain (~15 MB for a large window)
    std::lock_guard<std::mutex> l(s_gpuMx);
    pic = nullptr; vb = nullptr; rtv = nullptr; ms = nullptr; visual = nullptr; target = nullptr; sc = nullptr;
    Unbind(g);
  };
  {
    char tb[32];
    snprintf(tb, sizeof tb, "shown@%.0f,", MsSince(j.queued));
    try { pic = Snap(g, cap, src, j.queued, setup, session, pool); } catch (...) { pic = nullptr; }
    s_snapInfo = tb + s_snapInfo;
  }
  if (!pic) {
    closeCapture();
    if (host) DestroyWindow(host);
    if (wait) CloseHandle(wait);
    if (ownCap) cleanupCap();
    releaseGpu();
    return false;
  }

  LARGE_INTEGER f, t0{}, now;
  QueryPerformanceFrequency(&f);
  DWM_TIMING_INFO ti{sizeof ti};
  LONGLONG period = SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &ti)) && ti.qpcRefreshPeriod > 0 ? (LONGLONG)ti.qpcRefreshPeriod : f.QuadPart / 60;
  std::vector<float> vs(kRows + 1);
  int frame = 0;
  bool done = false;
  // LARPOS_GENIE_STATS=<file>: one line per animation (tests and tuning); px0 is read back from our own first frame.
  wchar_t statsPath[MAX_PATH] = L"";
  bool stats = GetEnvironmentVariableW(L"LARPOS_GENIE_STATS", statsPath, MAX_PATH) > 0;
  LARGE_INTEGER capDone;
  QueryPerformanceCounter(&capDone);
  LONGLONG prevFrame = 0, firstFrame = 0, maxGap = 0;
  int missed = 0;
  std::string gapAt;
  DWORD px0 = 0;
  while (!done) {
    if (wait) WaitForSingleObjectEx(wait, 100, FALSE);
    QueryPerformanceCounter(&now);
    if (frame == 0) firstFrame = now.QuadPart;
    if (prevFrame) {
      LONGLONG gap = now.QuadPart - prevFrame;
      maxGap = std::max(maxGap, gap);
      if (gap > period * 3 / 2) { missed += int((gap + period / 2) / period) - 1; if (gapAt.size() < 120) gapAt += std::to_string(frame) + ":" + std::to_string(int(gap * 1000 / f.QuadPart)) + " "; }
    }
    prevFrame = now.QuadPart;
    // Each frame is timed for when it reaches the screen, one refresh after it's drawn.
    // Frame 0 is the untouched window; the clock starts once it is on screen (setting up the first Present takes a
    // few refreshes, which would otherwise skip the first steps of the animation).
    if (frame == 1) t0.QuadPart = now.QuadPart;
    float t = frame == 0 ? 0.f : Clamp01(float(now.QuadPart + period - t0.QuadPart) / f.QuadPart / j.seconds);
    float p = j.restore ? 1 - t : t;
    // Fade over the last stretch into the icon, where the Dock's icon covers most of it anyway.
    float alpha = 1 - Smooth((p - 0.8f) / 0.2f);
    GenieStrips(win, ic, p, kRows, vs.data());
    HRESULT hr;
    {
      std::lock_guard<std::mutex> l(s_gpuMx);
      D3D11_MAPPED_SUBRESOURCE m{};
      hr = g.ctx->Map(vb.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m);
      if (SUCCEEDED(hr)) {
        Vtx* v = (Vtx*)m.pData;
        for (int r = 0; r <= kRows; r++) {
          GenieRow row = GenieMesh(win, ic, p, vs[r]);
          for (int c = 0; c <= kCols; c++) {
            float u = float(c) / kCols, x = row.l + (row.r - row.l) * u;
            *v++ = {x / W * 2 - 1, 1 - row.y / H * 2, u, vs[r], alpha};
          }
        }
        g.ctx->Unmap(vb.get(), 0);
        const float clear[4] = {0, 0, 0, 0};
        g.ctx->ClearRenderTargetView(rtv.get(), clear);
        ID3D11RenderTargetView* rt = rtv.get();
        g.ctx->OMSetRenderTargets(1, &rt, nullptr);
        g.ctx->OMSetBlendState(g.blend.get(), nullptr, 0xffffffff);
        D3D11_VIEWPORT vp{0, 0, float(W), float(H), 0, 1};
        g.ctx->RSSetViewports(1, &vp);
        g.ctx->RSSetState(g.raster.get());
        UINT stride = sizeof(Vtx), off = 0;
        ID3D11Buffer* b = vb.get();
        g.ctx->IASetVertexBuffers(0, 1, &b, &stride, &off);
        g.ctx->IASetIndexBuffer(g.indices.get(), DXGI_FORMAT_R16_UINT, 0);
        g.ctx->IASetInputLayout(g.layout.get());
        g.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        g.ctx->VSSetShader(g.vs.get(), nullptr, 0);
        g.ctx->PSSetShader(g.ps.get(), nullptr, 0);
        ID3D11ShaderResourceView* sv = pic.get();
        g.ctx->PSSetShaderResources(0, 1, &sv);
        ID3D11SamplerState* ss = g.sampler.get();
        g.ctx->PSSetSamplers(0, 1, &ss);
        g.ctx->DrawIndexed(kRows * kCols * 6, 0, 0);
        com_ptr<ID3D11Texture2D> back;
        hr = sc->GetBuffer(0, IID_PPV_ARGS(back.put()));
        if (SUCCEEDED(hr)) {
          if (g.msaa > 1) g.ctx->ResolveSubresource(back.get(), 0, ms.get(), 0, DXGI_FORMAT_B8G8R8A8_UNORM);
          else g.ctx->CopyResource(back.get(), ms.get());
          if (stats && p == 0.f) {  // the frame showing the whole window: a quarter of the way down it, centred
            D3D11_TEXTURE2D_DESC pd{1, 1, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0};
            com_ptr<ID3D11Texture2D> probe;
            UINT px = UINT((win.left + win.right) / 2), py = UINT(win.top + (win.bottom - win.top) / 4);
            D3D11_BOX b1{px, py, 0, px + 1, py + 1, 1};
            D3D11_MAPPED_SUBRESOURCE pm{};
            if (SUCCEEDED(g.dev->CreateTexture2D(&pd, nullptr, probe.put()))) {
              g.ctx->CopySubresourceRegion(probe.get(), 0, 0, 0, 0, back.get(), 0, &b1);
              if (SUCCEEDED(g.ctx->Map(probe.get(), 0, D3D11_MAP_READ, 0, &pm))) { px0 = *(DWORD*)pm.pData; g.ctx->Unmap(probe.get(), 0); }
            }
          }
          ID3D11RenderTargetView* none = nullptr;
          g.ctx->OMSetRenderTargets(1, &none, nullptr);
          hr = sc->Present(1, 0);
        }
      }
    }
    if (FAILED(hr)) {
      if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) DropGpu(gp);
      break;
    }
    if (frame == 0) ShowBelowDock(host, nullptr);         // above the capture window, which still shows the same picture
    if (frame == 2) cleanupCap();                          // by now the mesh is on screen in its place
    frame++;
    Pump();
    // The window was restored (Alt+Tab) or closed while it was going down: stop and let it show.
    done = t >= 1 || s_stop || !IsWindow(j.src) || (!j.restore && !IsIconic(j.src));
  }
  cleanupCap();
  closeCapture();
  if (stats) {
    FILE* sf = nullptr;
    if (!_wfopen_s(&sf, statsPath, L"a") && sf) {
      auto ms_ = [&](LONGLONG d) { return d * 1000.0 / f.QuadPart; };
      fprintf(sf, "path=mesh restore=%d frame=%ld,%ld,%ldx%ld icon=%ld,%ld capture_ms=%.1f first_frame_ms=%.1f frames=%d run_ms=%.1f "
                  "refresh_ms=%.2f max_gap_ms=%.1f missed=%d msaa=%u px0=%08lx snap=%s gaps=%s\n",
              (int)j.restore, j.frame.left, j.frame.top, j.frame.right - j.frame.left, j.frame.bottom - j.frame.top, j.icon.left, j.icon.top,
              j.queued ? ms_(capDone.QuadPart - j.queued) : -1.0, j.queued ? ms_(firstFrame - j.queued) : -1.0, frame,
              ms_(prevFrame - firstFrame), ms_(period), ms_(maxGap), missed, g.msaa, px0, s_snapInfo.c_str(), gapAt.c_str());
      fclose(sf);
    }
  }
  if (j.restore && IsWindow(j.src)) {
    ShowWindowAsync(j.src, SW_RESTORE);  // async: a hung app can't hold this thread
    BringForward(j.src);
    // Keep the last frame up until the window has had a moment to draw itself in the same place.
    for (int i = 0; i < 4 && !s_stop; i++) if (FAILED(DwmFlush())) Sleep(16);
  }
  {
    std::lock_guard<std::mutex> l(s_gpuMx);
    if (target) target->SetRoot(nullptr);
    g.dcomp->Commit();
  }
  if (wait) CloseHandle(wait);
  DestroyWindow(host);
  releaseGpu();
  return true;
}

void PlayStrips(Job& j) {
  // Placed and shown on the first frame, once the exact frame is known.
  HWND host = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TRANSPARENT,
                              kHostClass, L"", WS_POPUP | WS_DISABLED, 0, 0, 1, 1, nullptr, nullptr, g_inst, nullptr);
  std::vector<HTHUMBNAIL> th;
  SIZE src{};
  HTHUMBNAIL first = nullptr;
  if (host && SUCCEEDED(DwmRegisterThumbnail(host, j.src, &first)) && SUCCEEDED(DwmQueryThumbnailSourceSize(first, &src)) &&
      src.cx >= 32 && src.cy >= 32) {
    th.push_back(first);
    FrameOf(j.src, &j.frame, first);
    for (int i = 1; i < kStrips; i++) {
      HTHUMBNAIL t = nullptr;
      if (FAILED(DwmRegisterThumbnail(host, j.src, &t))) break;
      th.push_back(t);
    }
  } else if (first) {
    DwmUnregisterThumbnail(first);
  }
  const int n = (int)th.size();
  RECT bb;
  UnionRect(&bb, &j.frame, &j.icon);
  InflateRect(&bb, 2, 2);
  RectF win = RF((float)j.frame.left - bb.left, (float)j.frame.top - bb.top, (float)j.frame.right - bb.left, (float)j.frame.bottom - bb.top);
  RectF ic = RF((float)j.icon.left - bb.left, (float)j.icon.top - bb.top, (float)j.icon.right - bb.left, (float)j.icon.bottom - bb.top);
  std::vector<float> vs(n + 1);
  std::vector<std::pair<RECT, RECT>> last(n);  // destination and source last sent, per strip
  LARGE_INTEGER f, t0, now;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&t0);
  bool shown = false, done = n == 0;
  BYTE lastAlpha = 0;
  while (!done) {
    QueryPerformanceCounter(&now);
    float t = Clamp01(float(now.QuadPart - t0.QuadPart) / f.QuadPart / j.seconds);
    float p = j.restore ? 1 - t : t;
    // Fade over the last stretch into the icon, where the Dock's icon covers most of it anyway.
    BYTE alpha = (BYTE)std::lround(255 * (1 - Smooth((p - 0.8f) / 0.2f)));
    GenieStrips(win, ic, p, n, vs.data());
    for (int i = 0; i < n; i++) {
      float v0 = vs[i], v1 = vs[i + 1];
      GenieRow a = GenieMesh(win, ic, p, v0), b = GenieMesh(win, ic, p, v1), m = GenieMesh(win, ic, p, (v0 + v1) / 2);
      DWM_THUMBNAIL_PROPERTIES tp{};
      tp.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_RECTSOURCE | DWM_TNP_VISIBLE | DWM_TNP_OPACITY | DWM_TNP_SOURCECLIENTAREAONLY;
      // Neighbouring strips overlap by a pixel so no seams show between them.
      tp.rcDestination = {(LONG)std::floor(m.l), (LONG)std::floor(a.y), (LONG)std::ceil(m.r), (LONG)std::ceil(b.y) + 1};
      tp.rcSource = {0, LONG(std::lround(src.cy * v0)), src.cx, LONG(std::lround(src.cy * v1))};
      tp.fVisible = tp.rcDestination.right > tp.rcDestination.left && tp.rcSource.bottom > tp.rcSource.top;
      tp.opacity = alpha;
      tp.fSourceClientAreaOnly = FALSE;
      // Each update costs DWM work (win-compat: ~0.15 ms blocked per call), so strips that didn't change are skipped.
      if (shown && alpha == lastAlpha && EqualRect(&tp.rcDestination, &last[i].first) && EqualRect(&tp.rcSource, &last[i].second)) continue;
      last[i] = {tp.rcDestination, tp.rcSource};
      DwmUpdateThumbnailProperties(th[i], &tp);
    }
    lastAlpha = alpha;
    if (!shown) SetWindowPos(host, nullptr, bb.left, bb.top, bb.right - bb.left, bb.bottom - bb.top, SWP_NOZORDER | SWP_NOACTIVATE);
    if (!shown) {
      // Just below the Dock, so the window goes into the icon instead of over it.
      HWND dock = DockWindow();
      SetWindowPos(host, dock ? dock : HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
      shown = true;
    } else if (j.cap) {
      DropStandIn(j);  // the strips have been on screen above it for a frame
    }
    if (FAILED(DwmFlush())) Sleep(8);  // paced by DWM's composition
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
    // The window was restored (Alt+Tab) or closed while it was going down: stop and let it show.
    done = t >= 1 || s_stop || !IsWindow(j.src) || (!j.restore && !IsIconic(j.src));
  }
  if (j.restore && IsWindow(j.src)) {
    ShowWindowAsync(j.src, SW_RESTORE);  // async: a hung app can't hold this thread
    BringForward(j.src);
    // Keep the last frame up until the window has had a moment to draw itself in the same place.
    for (int i = 0; i < 4 && !s_stop; i++) if (FAILED(DwmFlush())) Sleep(16);
  }
  for (HTHUMBNAIL t : th) DwmUnregisterThumbnail(t);
  if (host) DestroyWindow(host);
}

void Play(Job j) {
  winrt::init_apartment(winrt::apartment_type::multi_threaded);
  bool meshed = false;
  // LARPOS_GENIE_STRIPS=1 forces the old thumbnail strips (comparisons, GPU trouble).
  if (!GetEnvironmentVariableW(L"LARPOS_GENIE_STRIPS", nullptr, 0))
    try { meshed = PlayMesh(j); } catch (...) { meshed = false; }
  if (!meshed) {
    wchar_t sp[MAX_PATH];
    FILE* sf = nullptr;
    if (GetEnvironmentVariableW(L"LARPOS_GENIE_STATS", sp, MAX_PATH) && !_wfopen_s(&sf, sp, L"a") && sf) {
      fprintf(sf, "path=strips restore=%d\n", (int)j.restore);
      fclose(sf);
    }
    PlayStrips(j);
  }
  DropStandIn(j);  // no-op unless both paths gave up early
  winrt::uninit_apartment();
  { std::lock_guard<std::mutex> l(s_mx); s_busy.erase(j.src); }
  s_running--;
  if (meshed) ArmGpuIdle();
}

bool Launch(HWND h, bool restore) {
  if (!s_on || g_snapshot || !Animatable(h)) return false;
  Job j{h, {}, {}, restore, 0.5f};
  if (!FrameOf(h, &j.frame) || !DockIconRectFor(h, &j.icon)) return false;
  // A window below the icon (the Dock on the display above) funnels up; one level with the icon has nowhere to go.
  if (j.frame.top >= j.icon.top && j.frame.bottom <= j.icon.bottom) return false;
  if (GetAsyncKeyState(VK_SHIFT) < 0) j.seconds *= 5;  // macOS: hold Shift for slow motion
  { LARGE_INTEGER q; QueryPerformanceCounter(&q); j.queued = q.QuadPart; }
  {
    std::lock_guard<std::mutex> l(s_mx);
    if (s_busy.count(h) || (int)s_busy.size() >= kMaxAtOnce) return false;
    s_busy.insert(h);
  }
  if (!restore) ShowStandIn(j);
  s_running++;
  std::thread(Play, j).detach();
  return true;
}

// Out of context: runs on the main thread's message loop, where the Dock's layout lives.
void CALLBACK OnMinimize(HWINEVENTHOOK, DWORD ev, HWND h, LONG obj, LONG child, DWORD, DWORD) {
  if (ev != EVENT_SYSTEM_MINIMIZESTART || obj != OBJID_WINDOW || child != CHILDID_SELF) return;
  wchar_t cls[32] = L"";
  GetClassNameW(h, cls, 32);
  if (!wcscmp(cls, kHostClass)) return;
  Launch(h, false);
}
}  // namespace

void GenieStart() {
  if (s_on || g_snapshot) return;
  WNDCLASSEXW wc{sizeof(wc)};
  wc.lpfnWndProc = [](HWND h, UINT m, WPARAM wp, LPARAM lp) -> LRESULT {
    if (m == WM_NCHITTEST) return HTTRANSPARENT;
    if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    return DefWindowProcW(h, m, wp, lp);
  };
  wc.hInstance = g_inst;
  wc.lpszClassName = kHostClass;
  RegisterClassExW(&wc);
  s_stop = false;
  s_hook = SetWinEventHook(EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZESTART, nullptr, OnMinimize, 0, 0, WINEVENT_OUTOFCONTEXT);
  s_on = s_hook != nullptr;
  if (s_on && !GetEnvironmentVariableW(L"LARPOS_GENIE_STRIPS", nullptr, 0))
    std::thread([] {  // compile the shaders now; the device itself is made on the first minimize
      winrt::init_apartment(winrt::apartment_type::multi_threaded);
      try { wgc::GraphicsCaptureAccess::RequestAccessAsync(wgc::GraphicsCaptureAccessKind::Borderless).get(); } catch (...) {}
      { std::lock_guard<std::mutex> l(s_gpuMx); CompileShaders(); }
      winrt::uninit_apartment();
    }).detach();
}

void GenieStop() {
  if (s_hook) { UnhookWinEvent(s_hook); s_hook = nullptr; }
  PTP_TIMER t;
  {
    std::lock_guard<std::mutex> l(s_mx);
    s_on = false;
    t = s_idleTimer;
    s_idleTimer = nullptr;
  }
  if (t) { SetThreadpoolTimer(t, nullptr, 0, 0); WaitForThreadpoolTimerCallbacks(t, TRUE); CloseThreadpoolTimer(t); }
  s_stop = true;
  // Animations end within a frame of s_stop; a window being restored still gets its SW_RESTORE.
  for (int i = 0; i < 50 && s_running > 0; i++) Sleep(10);
}

bool GenieRestore(HWND h) { return IsIconic(h) && Launch(h, true); }

void GenieNoteFrame(HWND h) {
  if (!s_on || !h || !IsWindowVisible(h) || IsIconic(h) || GetWindow(h, GW_OWNER)) return;
  RECT r{};
  if (FAILED(DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof r)) || r.right <= r.left || r.bottom <= r.top) return;
  std::lock_guard<std::mutex> l(s_frameMx);
  if (s_lastFrame.size() >= 512)  // closed windows' entries; HWNDs get reused, so drop them now and then
    for (auto it = s_lastFrame.begin(); it != s_lastFrame.end();) it = IsWindow(it->first) ? std::next(it) : s_lastFrame.erase(it);
  s_lastFrame[h] = r;
}
