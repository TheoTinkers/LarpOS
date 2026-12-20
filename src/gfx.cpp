#include "common.h"
#include <d2d1effects_2.h>
#include <commoncontrols.h>
#include <map>
#include <tuple>

Gfx G;
Theme T;
std::wstring g_uiFont = L"Segoe UI", g_iconFont = L"Segoe MDL2 Assets";

void ApplyTheme(bool dark) {
  T.dark = dark;
  if (!dark) {
    T.text = RGBAf(0x000000, 0.85f); T.text2 = RGBAf(0x000000, 0.55f); T.text3 = RGBAf(0x000000, 0.28f);
    T.accent = RGBAf(0x007AFF); T.separator = RGBAf(0x000000, 0.10f);
    T.glassTint = RGBAf(0xFFFFFF, 0.20f); T.glassTintStrong = RGBAf(0xFAFAFA, 0.46f);
    T.panel = RGBAf(0xF5F5F7, 0.92f); T.content = RGBAf(0xFFFFFF); T.sidebarSel = RGBAf(0x000000, 0.08f);
    T.hover = RGBAf(0x000000, 0.06f); T.menuSel = RGBAf(0x007AFF);
  } else {
    T.text = RGBAf(0xFFFFFF, 0.88f); T.text2 = RGBAf(0xFFFFFF, 0.55f); T.text3 = RGBAf(0xFFFFFF, 0.25f);
    T.accent = RGBAf(0x0A84FF); T.separator = RGBAf(0xFFFFFF, 0.12f);
    T.glassTint = RGBAf(0x1C1C1E, 0.24f); T.glassTintStrong = RGBAf(0x1E1E20, 0.50f);
    T.panel = RGBAf(0x2A2A2C, 0.94f); T.content = RGBAf(0x1E1E1E); T.sidebarSel = RGBAf(0xFFFFFF, 0.10f);
    T.hover = RGBAf(0xFFFFFF, 0.08f); T.menuSel = RGBAf(0x0A84FF);
  }
}

static bool HasFamily(const wchar_t* name) {
  UINT32 idx; BOOL exists = FALSE;
  return G.fonts && SUCCEEDED(G.fonts->FindFamilyName(name, &idx, &exists)) && exists;
}

bool GfxInit() {
  if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), nullptr, (void**)&G.d2d))) return false;
  if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory5), (IUnknown**)&G.dw))) return false;
  if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&G.wic)))) return false;

  // System fonts plus any freely licensed fonts shipped in assets\fonts (e.g. Inter, OFL).
  Com<IDWriteFontSetBuilder1> b;
  Com<IDWriteFontSet> sys;
  if (SUCCEEDED(G.dw->CreateFontSetBuilder(&b)) && SUCCEEDED(G.dw->GetSystemFontSet(&sys))) {
    b->AddFontSet(sys);
    wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dir(exe); dir = dir.substr(0, dir.find_last_of(L'\\'));
    for (std::wstring base : {dir + L"\\assets\\fonts\\", dir + L"\\..\\assets\\fonts\\"}) {
      WIN32_FIND_DATAW fd; HANDLE h = FindFirstFileW((base + L"*.ttf").c_str(), &fd);
      if (h == INVALID_HANDLE_VALUE) continue;
      do {
        Com<IDWriteFontFile> f;
        if (SUCCEEDED(G.dw->CreateFontFileReference((base + fd.cFileName).c_str(), nullptr, &f))) b->AddFontFile(f);
      } while (FindNextFileW(h, &fd));
      FindClose(h);
      break;
    }
    Com<IDWriteFontSet> set;
    if (SUCCEEDED(b->CreateFontSet(&set))) G.dw->CreateFontCollectionFromFontSet(set, &G.fonts);
  }
  for (const wchar_t* f : {L"Inter", L"Inter Variable", L"Segoe UI Variable Text", L"Segoe UI"})
    if (HasFamily(f)) { g_uiFont = f; break; }
  for (const wchar_t* f : {L"Segoe Fluent Icons", L"Segoe MDL2 Assets"})
    if (HasFamily(f)) { g_iconFont = f; break; }
  return true;
}

// ---------- Brushes / text ----------
static D2DRT* s_brushRT = nullptr;
static Com<ID2D1SolidColorBrush> s_brush;
ID2D1SolidColorBrush* Brush(D2DRT* rt, D2D1_COLOR_F c) {
  if (!rt) return nullptr;
  if (rt != s_brushRT || !s_brush) {
    s_brush.reset(); s_brushRT = nullptr;
    if (FAILED(rt->CreateSolidColorBrush(c, &s_brush))) return nullptr;  // a lost device must not AV on SetColor
    s_brushRT = rt;
  }
  s_brush->SetColor(c);
  return s_brush;
}

IDWriteTextFormat* Font(float size, W weight, bool icon, const wchar_t* family) {
  static std::map<std::tuple<int, int, std::wstring>, IDWriteTextFormat*> cache;
  std::wstring fam = family ? family : (icon ? g_iconFont : g_uiFont);
  auto key = std::make_tuple(int(size * 10), int(weight), fam);
  auto it = cache.find(key);
  if (it != cache.end()) return it->second;
  IDWriteTextFormat* f = nullptr;
  G.dw->CreateTextFormat(fam.c_str(), G.fonts, (DWRITE_FONT_WEIGHT)weight, DWRITE_FONT_STYLE_NORMAL,
                         DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", &f);
  if (f) {
    f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    Com<IDWriteInlineObject> trim;
    DWRITE_TRIMMING tr{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
    if (SUCCEEDED(G.dw->CreateEllipsisTrimmingSign(f, &trim))) f->SetTrimming(&tr, trim);
  }
  cache[key] = f;
  return f;
}

void Text(D2DRT* rt, const std::wstring& s, RectF r, float size, D2D1_COLOR_F c, W w, DWRITE_TEXT_ALIGNMENT a,
          DWRITE_PARAGRAPH_ALIGNMENT va, const wchar_t* family) {
  IDWriteTextFormat* f = Font(size, w, false, family);
  if (!f || s.empty()) return;
  f->SetTextAlignment(a);
  f->SetParagraphAlignment(va);
  rt->DrawTextW(s.c_str(), (UINT32)s.size(), f, r, Brush(rt, c), D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

float TextWidth(const std::wstring& s, float size, W w, const wchar_t* family) {
  Com<IDWriteTextLayout> l;
  if (FAILED(G.dw->CreateTextLayout(s.c_str(), (UINT32)s.size(), Font(size, w, false, family), 10000, 100, &l))) return 0;
  DWRITE_TEXT_METRICS m; l->GetMetrics(&m);
  return m.widthIncludingTrailingWhitespace;
}

void Glyph(D2DRT* rt, wchar_t ch, RectF r, float size, D2D1_COLOR_F c) {
  IDWriteTextFormat* f = Font(size, W::Regular, true);
  if (!f) return;
  f->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
  f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  rt->DrawTextW(&ch, 1, f, r, Brush(rt, c));
}

// ---------- Shapes ----------
ID2D1Geometry* RoundGeomNew(RectF r, float rad) {
  ID2D1RoundedRectangleGeometry* g = nullptr;
  G.d2d->CreateRoundedRectangleGeometry(D2D1::RoundedRect(r, rad, rad), &g);
  return g;
}
static std::vector<std::pair<ID2D1Layer*, ID2D1Geometry*>> s_layers;
static std::vector<D2D1_MATRIX_3X2_F> s_layerXf;  // transform at each push, so Glass() can re-push after a copy
void PushClipRound(D2DRT* rt, RectF r, float rad) {
  ID2D1Layer* layer = nullptr;
  rt->CreateLayer(&layer);
  ID2D1Geometry* g = RoundGeomNew(r, rad);
  rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), g, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE), layer);
  s_layers.push_back({layer, g});
  D2D1_MATRIX_3X2_F m; rt->GetTransform(&m);
  s_layerXf.push_back(m);
}
void PopClipRound(D2DRT* rt) {
  if (s_layers.empty()) return;  // a failed push must not unbalance the stack
  rt->PopLayer();
  auto [l, g] = s_layers.back();
  s_layers.pop_back();
  s_layerXf.pop_back();
  if (l) l->Release();  // CreateLayer can fail: D2D then manages the layer internally, so only release what we own
  if (g) g->Release();
}
void FillRound(D2DRT* rt, RectF r, float rad, D2D1_COLOR_F c) {
  rt->FillRoundedRectangle(D2D1::RoundedRect(r, rad, rad), Brush(rt, c));
}
void StrokeRound(D2DRT* rt, RectF r, float rad, D2D1_COLOR_F c, float w) {
  rt->DrawRoundedRectangle(D2D1::RoundedRect(r, rad, rad), Brush(rt, c), w);
}
void Shadow(D2DRT* rt, RectF r, float rad, float spread, float alpha, float dy) {
  // Shadows fall outside the shape only: glass bodies are translucent, so shadow under them would darken the glass.
  Com<ID2D1RectangleGeometry> outer;
  Com<ID2D1PathGeometry> ring;
  Com<ID2D1GeometrySink> sink;
  float e = spread + std::fabs(dy) + 2;
  ID2D1Geometry* inner = RoundGeomNew(r, rad);
  bool masked = inner && SUCCEEDED(G.d2d->CreateRectangleGeometry(RF(r.left - e, r.top - e, r.right + e, r.bottom + e), &outer)) &&
                SUCCEEDED(G.d2d->CreatePathGeometry(&ring)) && SUCCEEDED(ring->Open(&sink)) &&
                SUCCEEDED(outer->CombineWithGeometry(inner, D2D1_COMBINE_MODE_EXCLUDE, nullptr, sink)) && SUCCEEDED(sink->Close());
  if (inner) inner->Release();
  Com<ID2D1Layer> layer;
  if (masked) masked = SUCCEEDED(rt->CreateLayer(&layer));
  if (masked) rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), ring, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE), layer);
  const int N = 10;
  for (int i = N; i >= 1; i--) {
    float e = spread * i / N;
    RectF q = RF(r.left - e, r.top - e + dy, r.right + e, r.bottom + e + dy);
    float a = alpha * (1.f - float(i) / (N + 1)) / N * 1.6f;
    FillRound(rt, q, rad + e, D2D1::ColorF(0, 0, 0, a));
  }
  if (masked) rt->PopLayer();
}

static void NewGradient(D2DRT* rt, D2D1_POINT_2F a, D2D1_POINT_2F b, std::initializer_list<D2D1_GRADIENT_STOP> stops,
                        Com<ID2D1LinearGradientBrush>& out) {
  Com<ID2D1GradientStopCollection> sc;
  std::vector<D2D1_GRADIENT_STOP> v(stops);
  rt->CreateGradientStopCollection(v.data(), (UINT32)v.size(), &sc);
  rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(a, b), sc, &out);
}

void Wallpaper(D2DRT* rt, D2D1_POINT_2F o, RectF r) {
  if (!G.wallpaper) return;
  rt->DrawBitmap(G.wallpaper, RF(-o.x, -o.y, -o.x + G.sw(), -o.y + G.sh()), 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
}

bool g_legacyGlass = false;

// Device-pixel bounds of r under the current transform (translations and scales only in this codebase).
static D2D1_RECT_F DeviceRect(D2DRT* rt, RectF r, float* dpiScale) {
  D2D1_MATRIX_3X2_F m; rt->GetTransform(&m);
  float dx, dy; rt->GetDpi(&dx, &dy);
  float s = dx / 96.f;
  float x0 = (r.left * m._11 + r.top * m._21 + m._31) * s, y0 = (r.left * m._12 + r.top * m._22 + m._32) * s;
  float x1 = (r.right * m._11 + r.bottom * m._21 + m._31) * s, y1 = (r.right * m._12 + r.bottom * m._22 + m._32) * s;
  if (dpiScale) *dpiScale = s * std::sqrt(std::fabs(m._11 * m._22 - m._12 * m._21));
  return RF(std::min(x0, x1), std::min(y0, y1), std::max(x0, x1), std::max(y0, y1));
}

// ---------- Edge refraction ----------
// Liquid Glass edges act as a convex lens: each rim pixel samples the backdrop from closer to the centre, so content
// is magnified and bends as it nears the edge; the middle stays flat. Numbers follow ui-design's macOS 27 reference:
// band ~0.6-0.8x the corner radius (max 16 px at 1x, max 30% of the short side), rim displacement ~0.45x the band.
bool g_refraction = true;
bool g_snapSysGlass = false;

static float LensProfile(float s) { return s * s; }  // convex bezel: bending concentrated toward the outer edge

static void RefractSize(RectF r, float rad, float strength, float* band, float* disp) {
  float m = std::min(r.right - r.left, r.bottom - r.top);
  *band = std::min(std::clamp(rad * 0.6f + 2.5f, 6.f, 16.f), m * 0.3f);
  *disp = (g_refraction && strength > 0 && *band >= 3.f) ? *band * 0.45f * strength : 0.f;
}

// Lens in device pixels of the captured bitmap: shape bounds, corner radius, rim band and rim displacement.
struct Lens { D2D1_RECT_F dev; float rad, band, disp; };
struct LensKey {
  int w, h;
  float x0, y0, x1, y1, rad, band, disp;
  bool operator==(const LensKey&) const = default;
};
// Displacement map for D2D's DisplacementMap effect (R = x, G = y, 0x80 = none) plus a rim mask (premultiplied
// white, 1 at the edge .. 0 at the band's inner edge), cached since Finder repaints the same shapes on every hover.
struct LensMaps { std::vector<uint32_t> disp, rim; };
static const LensMaps& LensMap(const LensKey& k, float range) {
  static std::vector<std::pair<LensKey, LensMaps>> cache;
  for (auto& e : cache) if (e.first == k) return e.second;
  if (cache.size() >= 12) cache.erase(cache.begin());
  std::vector<uint32_t> px(size_t(k.w) * k.h, 0xFF808000u);  // BGRA: R = G = 0x80
  std::vector<uint32_t> rim(size_t(k.w) * k.h, 0);
  float rad = std::min(k.rad, std::min(k.x1 - k.x0, k.y1 - k.y0) / 2);
  float cx = (k.x0 + k.x1) / 2, cy = (k.y0 + k.y1) / 2;
  float hx = (k.x1 - k.x0) / 2 - rad, hy = (k.y1 - k.y0) / 2 - rad;
  int xa = std::max(0, (int)std::floor(k.x0)), xb = std::min(k.w, (int)std::ceil(k.x1));
  int ya = std::max(0, (int)std::floor(k.y0)), yb = std::min(k.h, (int)std::ceil(k.y1));
  for (int y = ya; y < yb; y++) {
    for (int x = xa; x < xb; x++) {
      float px0 = x + 0.5f - cx, py0 = y + 0.5f - cy;
      float qx = std::fabs(px0) - hx, qy = std::fabs(py0) - hy;
      float ox = std::max(qx, 0.f), oy = std::max(qy, 0.f), ol = std::sqrt(ox * ox + oy * oy);
      float depth = rad - ol - std::min(std::max(qx, qy), 0.f);  // distance inside the rounded rect
      if (depth <= 0 || depth >= k.band) continue;
      float nx, ny;  // outward normal of the nearest edge
      if (qx > 0 && qy > 0) { nx = ox / ol; ny = oy / ol; }
      else if (qx > qy) { nx = 1; ny = 0; }
      else { nx = 0; ny = 1; }
      nx = std::copysign(nx, px0); ny = std::copysign(ny, py0);
      float sd = 1.f - depth / k.band, m = k.disp * LensProfile(sd);
      auto enc = [&](float d) { return (uint32_t)std::clamp((int)std::lround(127.5f + d / range * 255.f), 0, 255); };
      px[size_t(y) * k.w + x] = 0xFF000000u | enc(-nx * m) << 16 | enc(-ny * m) << 8;
      uint32_t a = (uint32_t)std::lround(255.f * sd * sd * (3.f - 2.f * sd));
      rim[size_t(y) * k.w + x] = a << 24 | a << 16 | a << 8 | a;
    }
  }
  cache.push_back({k, {std::move(px), std::move(rim)}});
  return cache.back().second;
}

// Rim bend with chromatic aberration: blue bends a little more than red, as in real glass, so high-contrast edges
// behind the rim pick up thin colour fringes (+-g_chroma of the rim displacement, ~1 px on menus at 1x). The
// displacement map is neutral inside the band, so the interior is unchanged. Each channel is bent separately and
// the three are summed with PLUS; STRAIGHT mode applies the channel masks to the premultiplied values as they are.
float g_chroma = 0.35f;
static ID2D1Effect* Bend(ID2D1DeviceContext* dc, ID2D1Effect* src, ID2D1Bitmap* map, float scale, Com<ID2D1Effect> (&k)[7]) {
  auto disp = [&](Com<ID2D1Effect>& e, float sc) {
    if (FAILED(dc->CreateEffect(CLSID_D2D1DisplacementMap, &e))) return false;
    e->SetInputEffect(0, src);
    e->SetInput(1, map);
    e->SetValue(D2D1_DISPLACEMENTMAP_PROP_SCALE, sc);
    e->SetValue(D2D1_DISPLACEMENTMAP_PROP_X_CHANNEL_SELECT, D2D1_CHANNEL_SELECTOR_R);
    e->SetValue(D2D1_DISPLACEMENTMAP_PROP_Y_CHANNEL_SELECT, D2D1_CHANNEL_SELECTOR_G);
    return true;
  };
  if (!disp(k[0], scale)) return nullptr;
  if (g_chroma <= 0 || !disp(k[1], scale * (1.f - g_chroma)) || !disp(k[2], scale * (1.f + g_chroma))) return k[0];
  // k[0] keeps green and alpha, k[1] gives red, k[2] blue.
  const int ch[3] = {1, 0, 2};
  for (int i = 0; i < 3; i++) {
    if (FAILED(dc->CreateEffect(CLSID_D2D1ColorMatrix, &k[3 + i]))) return k[0];
    D2D1_MATRIX_5X4_F m{};
    m.m[ch[i]][ch[i]] = 1.f;
    if (i == 0) m.m[3][3] = 1.f;
    k[3 + i]->SetInputEffect(0, k[i]);
    k[3 + i]->SetValue(D2D1_COLORMATRIX_PROP_COLOR_MATRIX, m);
    k[3 + i]->SetValue(D2D1_COLORMATRIX_PROP_ALPHA_MODE, D2D1_COLORMATRIX_ALPHA_MODE_STRAIGHT);
  }
  if (FAILED(dc->CreateEffect(CLSID_D2D1Composite, &k[6])) || FAILED(k[6]->SetInputCount(3))) return k[0];
  for (int i = 0; i < 3; i++) k[6]->SetInputEffect(i, k[3 + i]);
  k[6]->SetValue(D2D1_COMPOSITE_PROP_MODE, D2D1_COMPOSITE_MODE_PLUS);
  return k[6];
}

// In-window backdrop: a blurred, saturated copy of what is already drawn under r in this render target, bent at
// the rim by the lens when one is given.
struct Behind { Com<ID2D1DeviceContext> dc; Com<ID2D1Effect> fx; D2D1_POINT_2F at{}; };
static bool CaptureBehind(D2DRT* rt, RectF r, float sigma, Behind& out, const Lens* lens = nullptr) {
  if (FAILED(rt->QueryInterface(__uuidof(ID2D1DeviceContext), (void**)&out.dc))) return false;
  float s;
  D2D1_RECT_F d = DeviceRect(rt, r, nullptr);
  float dpx, dpy; rt->GetDpi(&dpx, &dpy);
  s = dpx / 96.f;
  D2D1_SIZE_U ps = rt->GetPixelSize();
  float pad = std::ceil(3.f * sigma * s);
  UINT32 l = (UINT32)std::clamp(std::floor(d.left - pad), 0.f, (float)ps.width);
  UINT32 t = (UINT32)std::clamp(std::floor(d.top - pad), 0.f, (float)ps.height);
  UINT32 rr = (UINT32)std::clamp(std::ceil(d.right + pad), 0.f, (float)ps.width);
  UINT32 b = (UINT32)std::clamp(std::ceil(d.bottom + pad), 0.f, (float)ps.height);
  if (rr <= l || b <= t) return false;
  Com<ID2D1Bitmap1> bmp;
  auto bp = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, out.dc->GetPixelFormat(), dpx, dpy);
  if (FAILED(out.dc->CreateBitmap(D2D1::SizeU(rr - l, b - t), nullptr, 0, bp, &bmp))) return false;
  D2D1_POINT_2U zero{0, 0};
  D2D1_RECT_U src{l, t, rr, b};
  // Direct2D refuses the copy while a layer is pushed, so lift our rounded clips around it and restore them.
  // Untracked axis-aligned clips still make it fail; the caller then falls back to the wallpaper.
  D2D1_MATRIX_3X2_F cur; rt->GetTransform(&cur);
  for (size_t i = s_layers.size(); i-- > 0;) rt->PopLayer();
  HRESULT hr = bmp->CopyFromRenderTarget(&zero, rt, &src);
  for (size_t i = 0; i < s_layers.size(); i++) {
    rt->SetTransform(s_layerXf[i]);
    rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), s_layers[i].second, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE), s_layers[i].first);
  }
  rt->SetTransform(cur);
  if (FAILED(hr)) return false;
  Com<ID2D1Effect> border, blur, sat;
  if (FAILED(out.dc->CreateEffect(CLSID_D2D1Border, &border)) || FAILED(out.dc->CreateEffect(CLSID_D2D1GaussianBlur, &blur)) ||
      FAILED(out.dc->CreateEffect(CLSID_D2D1Saturation, &sat)))
    return false;
  border->SetInput(0, bmp);
  border->SetValue(D2D1_BORDER_PROP_EDGE_MODE_X, D2D1_BORDER_EDGE_MODE_CLAMP);
  border->SetValue(D2D1_BORDER_PROP_EDGE_MODE_Y, D2D1_BORDER_EDGE_MODE_CLAMP);
  blur->SetInputEffect(0, border);
  blur->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, sigma);
  blur->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
  blur->SetValue(D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION, D2D1_GAUSSIANBLUR_OPTIMIZATION_SPEED);
  sat->SetInputEffect(0, blur);
  Com<ID2D1Effect> bend, clear, mask, mix;
  Com<ID2D1Bitmap1> map, rimMap;
  if (lens && lens->disp > 0.25f) {
    // The rim is clearer glass (light blur fading into the full frost) and is bent after blurring, so the lensing
    // shows; bending the fully frosted image alone leaves nothing visible to bend.
    float range = 2.f * lens->disp + 2.f;
    LensKey key{(int)(rr - l), (int)(b - t), lens->dev.left - l, lens->dev.top - t, lens->dev.right - l,
                lens->dev.bottom - t, lens->rad, lens->band, lens->disp};
    const auto& lm = LensMap(key, range);
    auto mp = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE,
                                      D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dpx, dpy);
    ID2D1Effect* src = blur;
    if (SUCCEEDED(out.dc->CreateBitmap(D2D1::SizeU(key.w, key.h), lm.rim.data(), key.w * 4, mp, &rimMap)) &&
        SUCCEEDED(out.dc->CreateEffect(CLSID_D2D1GaussianBlur, &clear)) &&
        SUCCEEDED(out.dc->CreateEffect(CLSID_D2D1Composite, &mask)) && SUCCEEDED(out.dc->CreateEffect(CLSID_D2D1Composite, &mix))) {
      clear->SetInputEffect(0, border);
      clear->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, sigma * 0.12f);
      clear->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
      mask->SetInputEffect(0, clear);  // destination-in: keep the clear image where the rim mask is opaque
      mask->SetInput(1, rimMap);
      mask->SetValue(D2D1_COMPOSITE_PROP_MODE, D2D1_COMPOSITE_MODE_DESTINATION_IN);
      mix->SetInputEffect(0, blur);
      mix->SetInputEffect(1, mask);  // source-over: clear rim on top of the frost
      src = mix;
    }
    Com<ID2D1Effect> k[7];
    if (SUCCEEDED(out.dc->CreateBitmap(D2D1::SizeU(key.w, key.h), lm.disp.data(), key.w * 4, mp, &map)))
      if (ID2D1Effect* bent = Bend(out.dc, src, map, range / s, k)) sat->SetInputEffect(0, bent);  // effect space is DIPs
  }
  sat->SetValue(D2D1_SATURATION_PROP_SATURATION, 1.6f);  // macOS vibrancy lifts colour through glass
  std::swap(out.fx.p, sat.p);
  out.at = D2D1::Point2F(l / s, t / s);
  return true;
}

// Glass over other apps (backdrop.cpp): the same frost and rim lens as CaptureBehind, fed by the captured screen
// texture and kept on the GPU. Everything is in screen-bitmap pixels; the lens maps are uploaded once per shape and
// device and reused for every frame, since only the pixels behind change.
struct LensBmps { LensKey key; ID2D1Device* dev = nullptr; ID2D1Bitmap1* disp = nullptr; ID2D1Bitmap1* rim = nullptr; };
void LensRimStrips(D2D1_RECT_F s, float rad, float band, D2D1_RECT_F strip[4]) {
  // Deep enough to hold the band where it follows a corner arc (it reaches ~0.3 rad further in on the diagonal).
  float w = std::min(band + 0.3f * rad + 1.f, std::min(s.right - s.left, s.bottom - s.top) / 2);
  strip[0] = {s.left, s.top, s.right, s.top + w};
  strip[1] = {s.left, s.bottom - w, s.right, s.bottom};
  strip[2] = {s.left, s.top + w, s.left + w, s.bottom - w};
  strip[3] = {s.right - w, s.top + w, s.right, s.bottom - w};
}

bool LensedBackdrop(ID2D1DeviceContext* dc, ID2D1Bitmap1* screen, D2D1_RECT_F shape, float rad, float band, float disp,
                    float sigma, Com<ID2D1Effect>& out, D2D1_POINT_2F* at, ID2D1Effect** rimOut) {
  D2D1_SIZE_U ss = screen->GetPixelSize();
  float pad = std::ceil(3.f * sigma) + 2.f;
  float l = std::clamp(std::floor(shape.left - pad), 0.f, (float)ss.width);
  float t = std::clamp(std::floor(shape.top - pad), 0.f, (float)ss.height);
  float rr = std::clamp(std::ceil(shape.right + pad), 0.f, (float)ss.width);
  float b = std::clamp(std::ceil(shape.bottom + pad), 0.f, (float)ss.height);
  if (rr <= l || b <= t) return false;
  Com<ID2D1Effect> crop, move, border, blur, sat;
  if (FAILED(dc->CreateEffect(CLSID_D2D1Crop, &crop)) || FAILED(dc->CreateEffect(CLSID_D2D12DAffineTransform, &move)) ||
      FAILED(dc->CreateEffect(CLSID_D2D1Border, &border)) || FAILED(dc->CreateEffect(CLSID_D2D1GaussianBlur, &blur)) ||
      FAILED(dc->CreateEffect(CLSID_D2D1Saturation, &sat)))
    return false;
  crop->SetInput(0, screen);
  crop->SetValue(D2D1_CROP_PROP_RECT, D2D1::Vector4F(l, t, rr, b));
  move->SetInputEffect(0, crop);  // to local space, so the cached lens maps line up at (0,0)
  move->SetValue(D2D1_2DAFFINETRANSFORM_PROP_TRANSFORM_MATRIX, D2D1::Matrix3x2F::Translation(-l, -t));
  border->SetInputEffect(0, move);
  border->SetValue(D2D1_BORDER_PROP_EDGE_MODE_X, D2D1_BORDER_EDGE_MODE_CLAMP);
  border->SetValue(D2D1_BORDER_PROP_EDGE_MODE_Y, D2D1_BORDER_EDGE_MODE_CLAMP);
  blur->SetInputEffect(0, border);
  blur->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, sigma);
  blur->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
  blur->SetValue(D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION, D2D1_GAUSSIANBLUR_OPTIMIZATION_SPEED);
  sat->SetInputEffect(0, blur);
  if (disp > 0.25f) {
    float range = 2.f * disp + 2.f;
    LensKey key{(int)(rr - l), (int)(b - t), shape.left - l, shape.top - t, shape.right - l, shape.bottom - t, rad, band, disp};
    static std::vector<LensBmps> cache;
    Com<ID2D1Device> dev;
    dc->GetDevice(&dev);
    LensBmps* e = nullptr;
    for (auto& c : cache) if (c.key == key && c.dev == dev.p) e = &c;
    if (!e) {
      if (cache.size() >= 12) { if (cache.front().disp) cache.front().disp->Release(); if (cache.front().rim) cache.front().rim->Release(); cache.erase(cache.begin()); }
      const auto& lm = LensMap(key, range);
      auto mp = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE,
                                        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.f, 96.f);
      LensBmps n{key, dev.p};
      if (FAILED(dc->CreateBitmap(D2D1::SizeU(key.w, key.h), lm.disp.data(), key.w * 4, mp, &n.disp)) ||
          FAILED(dc->CreateBitmap(D2D1::SizeU(key.w, key.h), lm.rim.data(), key.w * 4, mp, &n.rim))) {
        if (n.disp) n.disp->Release();
        return false;
      }
      cache.push_back(n);
      e = &cache.back();
    }
    Com<ID2D1Effect> clear, mask, mix, bend;
    ID2D1Effect* src = blur;
    if (SUCCEEDED(dc->CreateEffect(CLSID_D2D1GaussianBlur, &clear)) && SUCCEEDED(dc->CreateEffect(CLSID_D2D1Composite, &mask)) &&
        SUCCEEDED(dc->CreateEffect(CLSID_D2D1Composite, &mix))) {
      clear->SetInputEffect(0, border);  // clearer glass at the rim so the bend shows through the frost
      clear->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, sigma * 0.12f);
      clear->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
      mask->SetInputEffect(0, clear);
      mask->SetInput(1, e->rim);
      mask->SetValue(D2D1_COMPOSITE_PROP_MODE, D2D1_COMPOSITE_MODE_DESTINATION_IN);
      mix->SetInputEffect(0, blur);
      mix->SetInputEffect(1, mask);
      src = mix;
    }
    Com<ID2D1Effect> k[7];
    if (ID2D1Effect* bent = Bend(dc, src, e->disp, range, k)) {
      // With rimOut the chroma split (3 bends) is handed back separately for the caller to draw over the rim strips
      // only (LensRimStrips); the interior, where all three bends agree, takes the single bend.
      Com<ID2D1Effect> sat2;
      if (rimOut && bent != k[0].p && SUCCEEDED(dc->CreateEffect(CLSID_D2D1Saturation, &sat2))) {
        sat2->SetInputEffect(0, bent);
        sat2->SetValue(D2D1_SATURATION_PROP_SATURATION, 1.6f);
        std::swap(*rimOut, sat2.p);
        bent = k[0];
      }
      sat->SetInputEffect(0, bent);
    }
  }
  sat->SetValue(D2D1_SATURATION_PROP_SATURATION, 1.6f);
  std::swap(out.p, sat.p);
  *at = D2D1::Point2F(l, t);
  return true;
}

// macOS 27 rim (ui-design's reference): a ~1 px specular line whose brightness follows the edge normal against a
// top-left light (full on top/left, about half on bottom/right from internal reflection, ~0.2 where the edge is at
// right angles to the light), plus a soft inner edge-light band (3 px, 5 px on top) that carries the "light bending"
// look where the DWM backdrop cannot be lensed. Premultiplied white, cached per shape like the lens maps.
struct RimKey {
  int w, h;
  float x0, y0, x1, y1, rad, band, line, edge;
  bool operator==(const RimKey&) const = default;
};
// The uploaded bitmap is kept too (the live shell paints every surface through one DC render target), so a caret
// blink or keystroke doesn't re-upload a panel-sized map.
struct RimEntry { RimKey key; std::vector<uint32_t> px; D2DRT* rt = nullptr; ID2D1Bitmap* bmp = nullptr; };
bool g_edgeRim = true;  // --bench A/B only
static RimEntry& RimMap(const RimKey& k) {
  static std::vector<RimEntry> cache;
  for (auto& e : cache) if (e.key == k) return e;
  if (cache.size() >= 12) { if (cache.front().bmp) cache.front().bmp->Release(); cache.erase(cache.begin()); }
  std::vector<uint32_t> px(size_t(k.w) * k.h, 0);
  float rad = std::min(k.rad, std::min(k.x1 - k.x0, k.y1 - k.y0) / 2);
  float cx = (k.x0 + k.x1) / 2, cy = (k.y0 + k.y1) / 2;
  float hx = (k.x1 - k.x0) / 2 - rad, hy = (k.y1 - k.y0) / 2 - rad;
  const float L = 0.70710678f;  // light from the top-left, screen y down
  float reach = k.band * 1.67f + 2.f;
  for (int y = 0; y < k.h; y++) {
    for (int x = 0; x < k.w; x++) {
      float px0 = x + 0.5f - cx, py0 = y + 0.5f - cy;
      float qx = std::fabs(px0) - hx, qy = std::fabs(py0) - hy;
      float ox = std::max(qx, 0.f), oy = std::max(qy, 0.f), ol = std::sqrt(ox * ox + oy * oy);
      float depth = rad - ol - std::min(std::max(qx, qy), 0.f);
      if (depth <= -0.5f || depth >= reach) continue;
      float nx, ny;
      if (qx > 0 && qy > 0) { nx = ox / ol; ny = oy / ol; }
      else if (qx > qy) { nx = 1; ny = 0; }
      else { nx = 0; ny = 1; }
      nx = std::copysign(nx, px0); ny = std::copysign(ny, py0);
      float nl = -(nx + ny) * L, lit = std::max(nl, 0.f), back = std::max(-nl, 0.f);
      float spec = k.line * std::min(1.f, 0.2f + 1.6f * lit * lit + std::min(0.4f, 0.8f * back * back));
      float cov = std::clamp(depth + 0.5f, 0.f, 1.f) * std::clamp(1.6f - depth, 0.f, 1.f);
      float top = std::max(-ny, 0.f), bw = k.band * (1.f + 0.67f * top);
      float t = depth > 0 ? std::max(0.f, 1.f - depth / bw) : 0.f;
      float glow = k.edge * (0.6f + 0.4f * top) * t * t;
      float a = 1.f - (1.f - spec * cov) * (1.f - glow);
      uint32_t v = (uint32_t)std::clamp((int)std::lround(a * 255.f), 0, 255);
      px[size_t(y) * k.w + x] = v << 24 | v << 16 | v << 8 | v;
    }
  }
  cache.push_back({k, std::move(px)});
  return cache.back();
}

static void EdgeRim(D2DRT* rt, RectF r, float rad) {
  float k;
  D2D1_RECT_F d = DeviceRect(rt, r, &k);
  float dpx, dpy; rt->GetDpi(&dpx, &dpy);
  float s = dpx / 96.f;
  float xa = std::floor(d.left), ya = std::floor(d.top);
  int w = (int)std::ceil(d.right) - (int)xa, h = (int)std::ceil(d.bottom) - (int)ya;
  if (w <= 2 || h <= 2) return;
  RimKey key{w, h, d.left - xa, d.top - ya, d.right - xa, d.bottom - ya, rad * k, 3.f * k,
             T.dark ? 0.34f : 0.58f, T.dark ? 0.10f : 0.14f};
  RimEntry& e = RimMap(key);
  if (e.rt != rt || !e.bmp) {
    if (e.bmp) { e.bmp->Release(); e.bmp = nullptr; }
    auto bp = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dpx, dpy);
    if (FAILED(rt->CreateBitmap(D2D1::SizeU(w, h), e.px.data(), w * 4, bp, &e.bmp))) { e.bmp = nullptr; return; }
    e.rt = rt;
  }
  D2D1_MATRIX_3X2_F m; rt->GetTransform(&m);
  rt->SetTransform(D2D1::Matrix3x2F::Identity());
  rt->DrawBitmap(e.bmp, RF(xa / s, ya / s, (xa + w) / s, (ya + h) / s), 1.f, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
  rt->SetTransform(m);
  // Outer hairline so clear glass still separates from busy windows behind it.
  StrokeRound(rt, RF(r.left - 0.5f, r.top - 0.5f, r.right + 0.5f, r.bottom + 0.5f), rad + 0.5f,
              T.dark ? D2D1::ColorF(1, 1, 1, 0.10f) : D2D1::ColorF(0, 0, 0, 0.08f), 1.f);
}

void Glass(D2DRT* rt, RectF r, float rad, D2D1_POINT_2F o, GlassOpts opt) {
  // Three backdrops, best first: DWM blur of other windows behind this surface; a blur of what this render target
  // already holds under r (Finder toolbar over its icons, every surface in --snapshot); the v1 blurred wallpaper.
  Surface* s = g_painting;
  // Lensing needs the backdrop's pixels. Glass over other apps gets them from Windows Graphics Capture
  // (capture.cpp); Composition refuses to transform the DWM host backdrop brush ("Backdrop brushes cannot be
  // transformed"), so the DWM fallback stays flat, and snapshots draw flat only when capture glass is turned off.
  // Menus and small panels use a lighter frost so what is behind stays recognisable (macOS 27: sigma ~8-10 at 1x).
  const float sigma = opt.blur > 0 ? opt.blur : opt.strong ? 9.f : 14.f;
  bool system = !g_legacyGlass && s && s->sysBackdrop && BackdropAvailable();
  // Over other apps the backdrop window bends captured screen pixels on the GPU once this surface is excluded from
  // the capture; until then (or without capture) it is the flat DWM blur.
  bool captured = system && CaptureUsable(s->hwnd);
  Behind behind;
  bool inWindow = false;
  bool dwmLive = s ? s->sysBackdrop && !captured : g_snapSysGlass && !CaptureGlassExpected();
  float band, disp;
  RefractSize(r, rad, g_legacyGlass || dwmLive ? 0.f : opt.refract, &band, &disp);
  if (system) {
    float k;
    D2D1_RECT_F d = DeviceRect(rt, r, &k);
    GlassShape g{d.left, d.top, d.right, d.bottom, rad * k};
    if (captured) { g.band = band * k; g.disp = std::max(disp * k, 0.01f); g.sigma = sigma * k; s->capGlass = true; }
    s->glass.push_back(g);
  } else if (!g_legacyGlass && !(s && s->sysBackdrop)) {
    float k;
    Lens lens{DeviceRect(rt, r, &k), 0, 0, 0};
    lens.rad = rad * k; lens.band = band * k; lens.disp = disp * k;
    inWindow = CaptureBehind(rt, r, sigma, behind, disp > 0 ? &lens : nullptr);
  }
  PushClipRound(rt, r, rad);
  if (inWindow) {
    D2D1_MATRIX_3X2_F m; rt->GetTransform(&m);
    rt->SetTransform(D2D1::Matrix3x2F::Identity());
    behind.dc->DrawImage(behind.fx, behind.at);
    rt->SetTransform(m);
  } else if (!system && G.wallpaperBlur) {
    rt->DrawBitmap(G.wallpaperBlur, RF(-o.x, -o.y, -o.x + G.sw(), -o.y + G.sh()), 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
  }
  D2D1_COLOR_F tint = opt.strong ? T.glassTintStrong : T.glassTint;
  if (opt.tint >= 0) tint.a = opt.tint;
  if (disp > 0 && tint.a > 0 && tint.a < 1) {
    // Lighter frost over the rim so the bend shows through even the strong menu tint; full tint (and full
    // contrast for text) from the band's inner edge in. Stacked 1 px insets ramp the alpha without visible steps.
    const int K = std::clamp((int)std::ceil(band), 2, 16);
    float edge = tint.a * 0.55f, step = 1.f - std::pow((1.f - tint.a) / (1.f - edge), 1.f / K);
    rt->FillRectangle(r, Brush(rt, D2D1::ColorF(tint.r, tint.g, tint.b, edge)));
    for (int i = 1; i <= K; i++) {
      float in = band * i / K;
      FillRound(rt, RF(r.left + in, r.top + in, r.right - in, r.bottom - in), std::max(rad - in, 0.f),
                D2D1::ColorF(tint.r, tint.g, tint.b, step));
    }
  } else {
    rt->FillRectangle(r, Brush(rt, tint));
  }
  if (opt.sheen > 0) {
    // Lensing sheen: bright top band that fades out, like light bending through the glass slab.
    Com<ID2D1LinearGradientBrush> g;
    float h = r.bottom - r.top;
    NewGradient(rt, D2D1::Point2F(0, r.top), D2D1::Point2F(0, r.top + std::min(h, 60.f)),
                {{0.f, D2D1::ColorF(1, 1, 1, (T.dark ? 0.10f : 0.22f) * opt.sheen)}, {1.f, D2D1::ColorF(1, 1, 1, 0)}}, g);
    if (g) rt->FillRectangle(r, g);
  }
  PopClipRound(rt);
  if (opt.edge && g_edgeRim) {
    EdgeRim(rt, r, rad);
  } else if (opt.rim) {
    // Specular rim: light catches the top-left edge and the bottom-right edge, dimmer on the sides.
    Com<ID2D1LinearGradientBrush> g;
    float hi = T.dark ? 0.34f : 0.75f;
    NewGradient(rt, D2D1::Point2F(r.left, r.top), D2D1::Point2F(r.right, r.bottom),
                {{0.f, D2D1::ColorF(1, 1, 1, hi)}, {0.35f, D2D1::ColorF(1, 1, 1, hi * 0.25f)},
                 {0.65f, D2D1::ColorF(1, 1, 1, hi * 0.15f)}, {1.f, D2D1::ColorF(1, 1, 1, hi * 0.6f)}}, g);
    RectF in = RF(r.left + 0.75f, r.top + 0.75f, r.right - 0.75f, r.bottom - 0.75f);
    if (g) rt->DrawRoundedRectangle(D2D1::RoundedRect(in, rad - 0.75f, rad - 0.75f), g, 1.3f);
    StrokeRound(rt, RF(r.left - 0.5f, r.top - 0.5f, r.right + 0.5f, r.bottom + 0.5f), rad + 0.5f,
                D2D1::ColorF(0, 0, 0, T.dark ? 0.55f : 0.10f), 1.f);
  }
}

// ---------- Wallpaper: the user's own Windows desktop background ----------
// LarpOS ships no wallpapers. It shows the picture set in Settings > Personalization > Background with the same
// fit mode, and picks up changes through WM_SETTINGCHANGE (surface.cpp) and a watch on the Themes folder (main.cpp),
// because slideshow and Spotlight changes only rewrite TranscodedWallpaper. Solid-colour backgrounds use that colour.
std::wstring g_wallpaperFile;  // --wallpaper-file override for snapshots and tests; empty = follow Windows
extern bool g_snapshot;

static std::vector<uint32_t> s_wp, s_wpBlur;
static int s_wpW = 0, s_wpH = 0, s_blW = 0, s_blH = 0;
static std::wstring s_wpKey;  // what s_wp currently shows, so repeated change notifications don't re-decode
static float s_topLuma = 0.5f;
float WallpaperTopLuma() { return s_topLuma; }
bool WallpaperRetryNeeded() { return s_wpKey.empty() && !s_wp.empty(); }

enum class Fit { Fill, Fit, Stretch, Center, Tile };

static std::wstring RegSz(HKEY root, const wchar_t* key, const wchar_t* name) {
  wchar_t buf[MAX_PATH * 2]; DWORD sz = sizeof(buf);
  if (RegGetValueW(root, key, name, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, nullptr, buf, &sz) != ERROR_SUCCESS) return L"";
  return buf;
}

static Fit WindowsFit() {
  int style = _wtoi(RegSz(HKEY_CURRENT_USER, L"Control Panel\\Desktop", L"WallpaperStyle").c_str());
  bool tile = _wtoi(RegSz(HKEY_CURRENT_USER, L"Control Panel\\Desktop", L"TileWallpaper").c_str()) != 0;
  if (style == 0) return tile ? Fit::Tile : Fit::Center;
  return style == 6 ? Fit::Fit : style == 2 ? Fit::Stretch : Fit::Fill;  // 10 Fill, 22 Span (one monitor here: Fill)
}

static bool FileExists(const std::wstring& p) { return !p.empty() && GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

// Empty result = solid colour background.
static std::wstring WindowsWallpaperPath() {
  wchar_t p[MAX_PATH * 2] = {};
  if (SystemParametersInfoW(SPI_GETDESKWALLPAPER, ARRAYSIZE(p), p, 0) && FileExists(p)) return p;
  DWORD type = 0, sz = sizeof(type);
  RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Wallpapers", L"BackgroundType",
               RRF_RT_REG_DWORD, nullptr, &type, &sz);
  if (type == 1) return L"";  // Solid colour
  // Slideshow and Windows Spotlight: Windows keeps the image on screen here.
  wchar_t t[MAX_PATH * 2];
  if (ExpandEnvironmentStringsW(L"%APPDATA%\\Microsoft\\Windows\\Themes\\TranscodedWallpaper", t, ARRAYSIZE(t)) && FileExists(t)) return t;
  return L"";
}

// Decodes path into out (w*h BGRA) placed like Windows does for fit; bg fills any uncovered area.
static bool LoadPicture(const std::wstring& path, int w, int h, Fit fit, uint32_t bg, std::vector<uint32_t>& out) {
  try {  // vector allocations are sized from WIC-reported dimensions: a hostile image throws, and that must not crash
  if (path.empty() || !G.wic) return false;
  Com<IWICBitmapDecoder> dec;
  Com<IWICBitmapFrameDecode> frame;
  Com<IWICFormatConverter> conv;
  if (FAILED(G.wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) ||
      FAILED(dec->GetFrame(0, &frame)) || FAILED(G.wic->CreateFormatConverter(&conv)) ||
      FAILED(conv->Initialize(frame, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
    return false;
  UINT iw = 0, ih = 0;
  if (FAILED(conv->GetSize(&iw, &ih)) || !iw || !ih) return false;
  std::vector<uint32_t> px(size_t(w) * h, bg);
  if (fit == Fit::Tile) {
    std::vector<uint32_t> src(size_t(iw) * ih);
    if (FAILED(conv->CopyPixels(nullptr, iw * 4, UINT(src.size() * 4), (BYTE*)src.data()))) return false;
    for (int y = 0; y < h; y++)
      for (int x = 0; x < w; x++) px[size_t(y) * w + x] = src[size_t(y % ih) * iw + x % iw];
  } else {
    double sx = 1, sy = 1;
    if (fit == Fit::Fill) sx = sy = std::max(double(w) / iw, double(h) / ih);
    if (fit == Fit::Fit) sx = sy = std::min(double(w) / iw, double(h) / ih);
    if (fit == Fit::Stretch) { sx = double(w) / iw; sy = double(h) / ih; }
    double dw = iw * sx, dh = ih * sy, ox = (w - dw) / 2, oy = (h - dh) / 2;
    // Part of the picture that lands on screen, in picture pixels, and where it goes.
    WICRect cr{};
    cr.X = std::clamp(int(std::floor(std::max(0.0, -ox) / sx)), 0, int(iw) - 1);
    cr.Y = std::clamp(int(std::floor(std::max(0.0, -oy) / sy)), 0, int(ih) - 1);
    cr.Width = std::clamp(int(std::lround(std::min(dw, double(w)) / sx)), 1, int(iw) - cr.X);
    cr.Height = std::clamp(int(std::lround(std::min(dh, double(h)) / sy)), 1, int(ih) - cr.Y);
    int vw = std::clamp(int(std::lround(std::min(dw, double(w)))), 1, w), vh = std::clamp(int(std::lround(std::min(dh, double(h)))), 1, h);
    int dx = std::max(0, int(std::lround(ox))), dy = std::max(0, int(std::lround(oy)));
    Com<IWICBitmapClipper> clip;
    Com<IWICBitmapScaler> scaler;
    if (FAILED(G.wic->CreateBitmapClipper(&clip)) || FAILED(clip->Initialize(conv, &cr)) || FAILED(G.wic->CreateBitmapScaler(&scaler)) ||
        FAILED(scaler->Initialize(clip, vw, vh, WICBitmapInterpolationModeHighQualityCubic)))
      return false;
    std::vector<uint32_t> part(size_t(vw) * vh);
    if (FAILED(scaler->CopyPixels(nullptr, vw * 4, UINT(part.size() * 4), (BYTE*)part.data()))) return false;
    for (int y = 0; y < vh && dy + y < h; y++)
      std::copy_n(&part[size_t(y) * vw], std::min(vw, w - dx), &px[size_t(dy + y) * w + dx]);
  }
  for (auto& p : px) p |= 0xFF000000u;  // the desktop is opaque
  out.swap(px);
  return true;
  } catch (...) { return false; }
}

bool RegenerateWallpaper() {
  try {  // same as LoadPicture: a pathological image must degrade to the solid colour, never terminate the process
  int w = std::max(64, G.screenW), h = std::max(64, G.screenH);
  std::wstring path = g_wallpaperFile.empty() ? WindowsWallpaperPath() : g_wallpaperFile;
  Fit fit = g_wallpaperFile.empty() ? WindowsFit() : Fit::Fill;
  COLORREF cr = GetSysColor(COLOR_DESKTOP);
  uint32_t bg = 0xFF000000u | (GetRValue(cr) << 16) | (GetGValue(cr) << 8) | GetBValue(cr);
  WIN32_FILE_ATTRIBUTE_DATA fa{};
  if (!path.empty()) GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa);
  wchar_t key[128];  // size too: Explorer's truncate-then-write can land inside one timestamp tick
  swprintf_s(key, L"|%dx%d|%d|%08X|%08X%08X|%u", w, h, int(fit), bg, fa.ftLastWriteTime.dwHighDateTime,
             fa.ftLastWriteTime.dwLowDateTime, fa.nFileSizeLow);
  if (!s_wp.empty() && s_wpKey == path + key) return false;  // unchanged (theme toggles, one notification per surface)
  std::vector<uint32_t> px;
  if (!LoadPicture(path, w, h, fit, bg, px)) {
    // Explorer may still be writing TranscodedWallpaper: keep the current picture and retry on the next change.
    if (!path.empty() && !s_wp.empty() && s_wpW == w && s_wpH == h) { s_wpKey.clear(); return false; }
    px.assign(size_t(w) * h, bg);
  }
  s_wpKey = path + key;
  s_wpW = w; s_wpH = h;
  s_wp.swap(px);
  {  // brightness of the strip under the menu bar (top 3%), so its text can contrast like macOS
    int rows = std::max(1, h * 3 / 100); double sum = 0;
    for (int y = 0; y < rows; y++)
      for (int x = 0; x < w; x += 4) { uint32_t p = s_wp[size_t(y) * w + x]; sum += 0.2126 * ((p >> 16) & 255) + 0.7152 * ((p >> 8) & 255) + 0.0722 * (p & 255); }
    s_topLuma = float(sum / (rows * ((w + 3) / 4)) / 255.0);
  }
  // Blurred + saturated copy for glass backdrops: downsample 8x, then 3 box-blur passes.
  const int f = 8;
  s_blW = s_wpW / f; s_blH = s_wpH / f;
  std::vector<float> r(s_blW * s_blH), g(s_blW * s_blH), b(s_blW * s_blH);
  for (int y = 0; y < s_blH; y++)
    for (int x = 0; x < s_blW; x++) {
      float sr = 0, sg = 0, sb = 0;
      for (int j = 0; j < f; j++)
        for (int i = 0; i < f; i++) {
          uint32_t p = s_wp[size_t(y * f + j) * s_wpW + x * f + i];
          sr += (p >> 16) & 255; sg += (p >> 8) & 255; sb += p & 255;
        }
      r[y * s_blW + x] = sr / (f * f); g[y * s_blW + x] = sg / (f * f); b[y * s_blW + x] = sb / (f * f);
    }
  auto blur = [&](std::vector<float>& ch) {
    std::vector<float> tmp(ch.size());
    const int R = 3;
    for (int pass = 0; pass < 3; pass++) {
      for (int y = 0; y < s_blH; y++)
        for (int x = 0; x < s_blW; x++) {
          float s = 0; int n = 0;
          for (int k = -R; k <= R; k++) { int xx = std::clamp(x + k, 0, s_blW - 1); s += ch[y * s_blW + xx]; n++; }
          tmp[y * s_blW + x] = s / n;
        }
      for (int y = 0; y < s_blH; y++)
        for (int x = 0; x < s_blW; x++) {
          float s = 0; int n = 0;
          for (int k = -R; k <= R; k++) { int yy = std::clamp(y + k, 0, s_blH - 1); s += tmp[yy * s_blW + x]; n++; }
          ch[y * s_blW + x] = s / n;
        }
    }
  };
  blur(r); blur(g); blur(b);
  s_wpBlur.assign(size_t(s_blW) * s_blH, 0);
  for (int i = 0; i < s_blW * s_blH; i++) {
    float l = 0.3f * r[i] + 0.59f * g[i] + 0.11f * b[i], sat = 1.35f;
    auto px = [&](float c) { return (uint32_t)std::clamp(l + (c - l) * sat, 0.f, 255.f); };
    s_wpBlur[i] = 0xFF000000u | (px(r[i]) << 16) | (px(g[i]) << 8) | px(b[i]);
  }
  if (G.rt) GfxBindTarget(G.rt);
  return true;
  } catch (...) { return false; }
}

void GfxBindTarget(D2DRT* rt) {
  G.rt = rt;
  G.wallpaper.reset(); G.wallpaperBlur.reset();
  D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
  if (!s_wp.empty()) rt->CreateBitmap(D2D1::SizeU(s_wpW, s_wpH), s_wp.data(), s_wpW * 4, bp, &G.wallpaper);
  if (!s_wpBlur.empty()) rt->CreateBitmap(D2D1::SizeU(s_blW, s_blH), s_wpBlur.data(), s_blW * 4, bp, &G.wallpaperBlur);
}

ID2D1Bitmap* HIconBitmap(D2DRT* rt, HICON icon) {
  Com<IWICBitmap> wb;
  if (!icon || FAILED(G.wic->CreateBitmapFromHICON(icon, &wb))) return nullptr;
  Com<IWICFormatConverter> conv;
  G.wic->CreateFormatConverter(&conv);
  if (FAILED(conv->Initialize(wb, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))) return nullptr;
  ID2D1Bitmap* bmp = nullptr;
  rt->CreateBitmapFromWicBitmap(conv, nullptr, &bmp);
  return bmp;
}

// The jumbo (256 px) system image list stores a legacy icon that has no 256 px image as a 32-48 px picture in the
// top-left corner of a blank 256 px canvas, which draws tiny once scaled into an icon slot (7-Zip, Office tools).
static bool CornerOnly(HICON hi) {
  ICONINFO ii{};
  if (!GetIconInfo(hi, &ii)) return false;
  bool corner = false;
  BITMAP bm{};
  if (ii.hbmColor && GetObject(ii.hbmColor, sizeof(bm), &bm) && bm.bmWidth >= 96 && bm.bmHeight >= 96) {
    int w = bm.bmWidth, h = bm.bmHeight;
    BITMAPINFO bi{};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB};
    std::vector<DWORD> px(size_t(w) * h);
    HDC dc = GetDC(nullptr);
    int ok = GetDIBits(dc, ii.hbmColor, 0, h, px.data(), &bi, DIB_RGB_COLORS);
    ReleaseDC(nullptr, dc);
    if (ok) {
      corner = true;
      for (int y = 0; y < h && corner; y++)
        for (int x = (y < 48 ? 48 : 0); x < w; x++) if (px[size_t(y) * w + x]) { corner = false; break; }
    }
  }
  if (ii.hbmColor) DeleteObject(ii.hbmColor);
  if (ii.hbmMask) DeleteObject(ii.hbmMask);
  return corner;
}
HICON SysIconLarge(int index) {
  HICON hi = nullptr;
  IImageList* il = nullptr;
  if (SUCCEEDED(SHGetImageList(SHIL_JUMBO, IID_IImageList, (void**)&il))) { il->GetIcon(index, ILD_TRANSPARENT, &hi); il->Release(); }
  if (hi && CornerOnly(hi)) {
    DestroyIcon(hi); hi = nullptr;
    if (SUCCEEDED(SHGetImageList(SHIL_EXTRALARGE, IID_IImageList, (void**)&il))) { il->GetIcon(index, ILD_TRANSPARENT, &hi); il->Release(); }
  }
  return hi;
}

// ---------- Icons (original drawings in the macOS app-icon style) ----------
// macOS app icons use a continuous-curvature squircle; a circular-arc rounded rect shows visible corner "kinks".
// A superellipse with n = 5 matches its silhouette. Built once in unit space and scaled per icon.
static ID2D1Geometry* SquircleGeomNew(RectF r) {
  static Com<ID2D1PathGeometry> unit;
  if (!unit) {
    Com<ID2D1GeometrySink> sk;
    if (FAILED(G.d2d->CreatePathGeometry(&unit)) || FAILED(unit->Open(&sk))) return RoundGeomNew(r, (r.right - r.left) * 0.225f);
    const int N = 160;
    for (int i = 0; i < N; i++) {
      float t = i * 6.2831853f / N, c = std::cos(t), s = std::sin(t);
      float px = 0.5f + 0.5f * std::copysign(std::pow(std::fabs(c), 0.4f), c);
      float py = 0.5f + 0.5f * std::copysign(std::pow(std::fabs(s), 0.4f), s);
      if (i == 0) sk->BeginFigure(D2D1::Point2F(px, py), D2D1_FIGURE_BEGIN_FILLED); else sk->AddLine(D2D1::Point2F(px, py));
    }
    sk->EndFigure(D2D1_FIGURE_END_CLOSED);
    sk->Close();
  }
  ID2D1TransformedGeometry* g = nullptr;
  G.d2d->CreateTransformedGeometry(unit, D2D1::Matrix3x2F::Scale(r.right - r.left, r.bottom - r.top) * D2D1::Matrix3x2F::Translation(r.left, r.top), &g);
  return g;
}
static void PushClipSquircle(D2DRT* rt, RectF r) {
  ID2D1Layer* layer = nullptr;
  rt->CreateLayer(&layer);
  ID2D1Geometry* g = SquircleGeomNew(r);
  rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), g, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE), layer);
  s_layers.push_back({layer, g});
  D2D1_MATRIX_3X2_F m; rt->GetTransform(&m);
  s_layerXf.push_back(m);
}
static void Squircle(D2DRT* rt, RectF r, unsigned c1, unsigned c2) {
  Com<ID2D1LinearGradientBrush> g;
  NewGradient(rt, D2D1::Point2F(0, r.top), D2D1::Point2F(0, r.bottom), {{0.f, RGBAf(c1)}, {1.f, RGBAf(c2)}}, g);
  ID2D1Geometry* sq = SquircleGeomNew(r);
  if (sq) { if (g) rt->FillGeometry(sq, g); sq->Release(); }
}
static void IconGloss(D2DRT* rt, RectF r) {
  float s = r.right - r.left;
  Com<ID2D1LinearGradientBrush> g;
  NewGradient(rt, D2D1::Point2F(r.left, r.top), D2D1::Point2F(r.right, r.bottom),
              {{0.f, D2D1::ColorF(1, 1, 1, 0.55f)}, {0.4f, D2D1::ColorF(1, 1, 1, 0.08f)}, {1.f, D2D1::ColorF(1, 1, 1, 0.30f)}}, g);
  float in = std::max(0.5f, s / 128.f);
  ID2D1Geometry* sq = SquircleGeomNew(RF(r.left + in, r.top + in, r.right - in, r.bottom - in));
  // Hairline outer edge keeps white icons (Calendar, Notes, Reminders) defined on light glass, as macOS 27 does.
  ID2D1Geometry* edge = SquircleGeomNew(r);
  if (edge) { rt->DrawGeometry(edge, Brush(rt, D2D1::ColorF(0, 0, 0, 0.10f)), std::max(0.75f, s / 96.f)); edge->Release(); }
  if (sq) { if (g) rt->DrawGeometry(sq, g, std::max(1.f, s / 64.f)); sq->Release(); }
}
static D2D1_POINT_2F P(float x, float y) { return D2D1::Point2F(x, y); }
static void Poly(D2DRT* rt, std::initializer_list<D2D1_POINT_2F> pts, D2D1_COLOR_F c) {
  Com<ID2D1PathGeometry> pg;
  Com<ID2D1GeometrySink> sk;
  if (FAILED(G.d2d->CreatePathGeometry(&pg)) || FAILED(pg->Open(&sk))) return;  // allocation failure: skip, never deref null
  auto it = pts.begin();
  sk->BeginFigure(*it, D2D1_FIGURE_BEGIN_FILLED);
  for (++it; it != pts.end(); ++it) sk->AddLine(*it);
  sk->EndFigure(D2D1_FIGURE_END_CLOSED); sk->Close();
  rt->FillGeometry(pg, Brush(rt, c));
}

void DrawFolder(D2DRT* rt, RectF r) {
  float s = r.right - r.left, x = r.left, y = r.top + s * 0.14f, h = s * 0.74f;
  FillRound(rt, RXYWH(x + s * 0.04f, y, s * 0.40f, s * 0.2f), s * 0.05f, RGBAf(0x3D9BE9));
  FillRound(rt, RXYWH(x + s * 0.04f, y + s * 0.07f, s * 0.92f, h - s * 0.07f), s * 0.06f, RGBAf(0x3D9BE9));
  Com<ID2D1LinearGradientBrush> g;
  RectF front = RXYWH(x + s * 0.04f, y + s * 0.15f, s * 0.92f, h - s * 0.15f);
  NewGradient(rt, P(0, front.top), P(0, front.bottom), {{0.f, RGBAf(0x8CCBFF)}, {1.f, RGBAf(0x5AB0F5)}}, g);
  if (g) rt->FillRoundedRectangle(D2D1::RoundedRect(front, s * 0.06f, s * 0.06f), g);
  rt->DrawLine(P(front.left + s * 0.04f, front.top + 1), P(front.right - s * 0.04f, front.top + 1), Brush(rt, D2D1::ColorF(1, 1, 1, 0.6f)), 1.f);
}

static ID2D1StrokeStyle* RoundCaps() {
  static Com<ID2D1StrokeStyle> ss;
  if (!ss) G.d2d->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                                                                 D2D1_LINE_JOIN_ROUND), nullptr, 0, &ss);
  return ss;
}
void DrawWifi(D2DRT* rt, float cx, float cy, float size, D2D1_COLOR_F c) {
  // SF-style Wi-Fi fan: a dot and two arcs spanning 90 degrees, opening upward. size = overall height.
  float by = cy + size * 0.40f, lw = std::max(1.3f, size * 0.11f);
  rt->FillEllipse(D2D1::Ellipse(P(cx, by - lw * 0.6f), lw * 0.9f, lw * 0.9f), Brush(rt, c));
  for (float R : {size * 0.47f, size * 0.84f}) {
    Com<ID2D1PathGeometry> pg;
    Com<ID2D1GeometrySink> sk;
    if (FAILED(G.d2d->CreatePathGeometry(&pg)) || FAILED(pg->Open(&sk))) return;
    sk->BeginFigure(P(cx - R * 0.7071f, by - R * 0.7071f), D2D1_FIGURE_BEGIN_HOLLOW);
    sk->AddArc(D2D1::ArcSegment(P(cx + R * 0.7071f, by - R * 0.7071f), D2D1::SizeF(R, R), 0, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
    sk->EndFigure(D2D1_FIGURE_END_OPEN); sk->Close();
    rt->DrawGeometry(pg, Brush(rt, c), lw, RoundCaps());
  }
}
void DrawMagnifier(D2DRT* rt, float cx, float cy, float size, D2D1_COLOR_F c) {
  // SF-style magnifying glass: open ring with a short round-capped handle to the lower right.
  float lw = std::max(1.3f, size * 0.12f), R = size * 0.32f, ox = cx - size * 0.08f, oy = cy - size * 0.08f;
  rt->DrawEllipse(D2D1::Ellipse(P(ox, oy), R, R), Brush(rt, c), lw);
  float a = R + lw * 0.3f;
  rt->DrawLine(P(ox + a * 0.7071f, oy + a * 0.7071f), P(cx + size * 0.4f, cy + size * 0.4f), Brush(rt, c), lw * 1.15f, RoundCaps());
}

void DrawEmblem(D2DRT* rt, RectF r, D2D1_COLOR_F c) {
  // LarpOS "LarpOS" emblem: a bitten pear with a leaf, single colour. Authored in a 380 x 640 box,
  // scaled to fit r and centred in it.
  const float BW = 380, BH = 640;
  float sc = std::min((r.right - r.left) / BW, (r.bottom - r.top) / BH);
  float ox = (r.left + r.right) / 2 - BW * sc / 2, oy = (r.top + r.bottom) / 2 - BH * sc / 2;
  auto Q = [&](float x, float y) { return P(ox + x * sc, oy + y * sc); };
  Com<ID2D1PathGeometry> pg;
  Com<ID2D1GeometrySink> sk;
  if (FAILED(G.d2d->CreatePathGeometry(&pg)) || FAILED(pg->Open(&sk))) return;
  auto C = [&](float x1, float y1, float x2, float y2, float x, float y) {
    sk->AddBezier(D2D1::BezierSegment(Q(x1, y1), Q(x2, y2), Q(x, y)));
  };
  sk->BeginFigure(Q(205, 120), D2D1_FIGURE_BEGIN_FILLED);  // stem dip, then clockwise
  C(215, 112, 225, 110, 235, 112);
  C(255, 113, 262, 128, 268, 150);
  C(275, 180, 280, 225, 300, 260);
  C(318, 290, 345, 315, 358, 336);
  C(325, 350, 306, 385, 306, 420);  // bite
  C(306, 465, 335, 505, 372, 512);
  C(378, 550, 360, 595, 330, 612);
  C(300, 635, 230, 618, 190, 622);
  C(150, 628, 100, 640, 60, 625);
  C(25, 612, 5, 570, 5, 520);
  C(5, 440, 30, 375, 60, 330);
  C(95, 280, 110, 250, 120, 215);
  C(128, 180, 128, 140, 140, 128);
  C(150, 116, 160, 112, 172, 112);
  C(185, 112, 198, 116, 205, 120);
  sk->EndFigure(D2D1_FIGURE_END_CLOSED);
  sk->BeginFigure(Q(190, 98), D2D1_FIGURE_BEGIN_FILLED);  // leaf
  C(186, 52, 225, 15, 275, 2);
  C(275, 45, 250, 90, 190, 98);
  sk->EndFigure(D2D1_FIGURE_END_CLOSED);
  sk->Close();
  rt->FillGeometry(pg, Brush(rt, c));
}

void DrawIcon(D2DRT* rt, Icon ic, RectF r) {
  float s = r.right - r.left, cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
  auto white = D2D1::ColorF(1, 1, 1, 1);
  switch (ic) {
    case Icon::Finder: {
      Squircle(rt, r, 0x6FD3FF, 0x2B8BF2);
      PushClipSquircle(rt, r);
      Poly(rt, {P(cx + s * 0.06f, r.top), P(r.right, r.top), P(r.right, r.bottom), P(cx - s * 0.02f, r.bottom), P(cx - s * 0.08f, cy + s * 0.12f), P(cx + s * 0.02f, cy + s * 0.12f)}, RGBAf(0x1667D9));
      PopClipRound(rt);
      auto ink = RGBAf(0x0B2B5C);
      FillRound(rt, RXYWH(cx - s * 0.2f, cy - s * 0.2f, s * 0.05f, s * 0.14f), s * 0.025f, ink);
      FillRound(rt, RXYWH(cx + s * 0.16f, cy - s * 0.2f, s * 0.05f, s * 0.14f), s * 0.025f, ink);
      Com<ID2D1PathGeometry> pg;
      Com<ID2D1GeometrySink> sk;
      if (SUCCEEDED(G.d2d->CreatePathGeometry(&pg)) && SUCCEEDED(pg->Open(&sk))) {
        sk->BeginFigure(P(cx - s * 0.26f, cy + s * 0.14f), D2D1_FIGURE_BEGIN_HOLLOW);
        sk->AddQuadraticBezier(D2D1::QuadraticBezierSegment(P(cx, cy + s * 0.32f), P(cx + s * 0.26f, cy + s * 0.14f)));
        sk->EndFigure(D2D1_FIGURE_END_OPEN); sk->Close();
        rt->DrawGeometry(pg, Brush(rt, ink), s * 0.04f);
      }
      break;
    }
    case Icon::Apps: {
      Squircle(rt, r, 0xE9E9EE, 0xB9B9C3);
      unsigned cols[9] = {0xFF453A, 0xFF9F0A, 0xFFD60A, 0x32D74B, 0x64D2FF, 0x0A84FF, 0x5E5CE6, 0xBF5AF2, 0xFF375F};
      for (int i = 0; i < 9; i++) {
        float gx = r.left + s * (0.22f + (i % 3) * 0.28f), gy = r.top + s * (0.22f + (i / 3) * 0.28f);
        FillRound(rt, RXYWH(gx - s * 0.09f, gy - s * 0.09f, s * 0.18f, s * 0.18f), s * 0.05f, RGBAf(cols[i]));
      }
      break;
    }
    case Icon::Browser: {
      Squircle(rt, r, 0xFFFFFF, 0xE3E8EF);
      float R = s * 0.38f;
      Com<ID2D1LinearGradientBrush> g;
      NewGradient(rt, P(0, cy - R), P(0, cy + R), {{0.f, RGBAf(0x2AC4FF)}, {1.f, RGBAf(0x1C5FE8)}}, g);
      if (g) rt->FillEllipse(D2D1::Ellipse(P(cx, cy), R, R), g);
      for (int i = 0; i < 24; i++) {
        float a = i * 6.2832f / 24, r1 = R * (i % 2 ? 0.86 : 0.8);
        rt->DrawLine(P(cx + std::cos(a) * r1, cy + std::sin(a) * r1), P(cx + std::cos(a) * R * 0.93f, cy + std::sin(a) * R * 0.93f), Brush(rt, D2D1::ColorF(1, 1, 1, 0.8f)), std::max(0.6f, s / 80));
      }
      float n = R * 0.72f, w = R * 0.14f;
      Poly(rt, {P(cx + n * 0.7f, cy - n * 0.7f), P(cx + w * 0.7f, cy + w * 0.7f), P(cx - w * 0.7f, cy - w * 0.7f)}, RGBAf(0xFF3B30));
      Poly(rt, {P(cx - n * 0.7f, cy + n * 0.7f), P(cx - w * 0.7f, cy - w * 0.7f), P(cx + w * 0.7f, cy + w * 0.7f)}, white);
      break;
    }
    case Icon::Mail: {
      Squircle(rt, r, 0x3DB2FF, 0x1460F0);
      RectF e = RXYWH(cx - s * 0.3f, cy - s * 0.2f, s * 0.6f, s * 0.4f);
      FillRound(rt, e, s * 0.04f, white);
      auto b = Brush(rt, RGBAf(0x1A6AF0, 0.55f));
      rt->DrawLine(P(e.left + 1, e.top + 1), P(cx, cy + s * 0.04f), b, s / 40);
      rt->DrawLine(P(e.right - 1, e.top + 1), P(cx, cy + s * 0.04f), b, s / 40);
      break;
    }
    case Icon::Messages: {
      Squircle(rt, r, 0x6BF27F, 0x15BE34);
      rt->FillEllipse(D2D1::Ellipse(P(cx, cy - s * 0.02f), s * 0.32f, s * 0.26f), Brush(rt, white));
      Poly(rt, {P(cx - s * 0.2f, cy + s * 0.12f), P(cx - s * 0.28f, cy + s * 0.3f), P(cx - s * 0.04f, cy + s * 0.2f)}, white);
      break;
    }
    case Icon::Maps: {
      Squircle(rt, r, 0xB8EBA0, 0x7FD36B);
      PushClipSquircle(rt, r);
      Poly(rt, {P(r.left, r.top + s * 0.62f), P(r.right, r.top + s * 0.30f), P(r.right, r.top + s * 0.44f), P(r.left, r.top + s * 0.76f)}, RGBAf(0xFFFFFF, 0.95f));
      Poly(rt, {P(r.left + s * 0.55f, r.top), P(r.left + s * 0.66f, r.top), P(r.left + s * 0.42f, r.bottom), P(r.left + s * 0.31f, r.bottom)}, RGBAf(0xFFD60A));
      rt->FillRectangle(RXYWH(r.left, r.top, s, s * 0.18f), Brush(rt, RGBAf(0x8FD3FF)));
      PopClipRound(rt);
      rt->FillEllipse(D2D1::Ellipse(P(cx + s * 0.12f, cy - s * 0.04f), s * 0.11f, s * 0.11f), Brush(rt, RGBAf(0xFF3B30)));
      rt->FillEllipse(D2D1::Ellipse(P(cx + s * 0.12f, cy - s * 0.04f), s * 0.04f, s * 0.04f), Brush(rt, white));
      break;
    }
    case Icon::Photos: {
      Squircle(rt, r, 0xFFFFFF, 0xF2F2F5);
      unsigned cols[8] = {0xFF9F0A, 0xFFD60A, 0x32D74B, 0x30B0C7, 0x0A84FF, 0x5E5CE6, 0xBF5AF2, 0xFF375F};
      D2D1_MATRIX_3X2_F base; rt->GetTransform(&base);
      for (int i = 0; i < 8; i++) {
        rt->SetTransform(D2D1::Matrix3x2F::Rotation(i * 45.f, P(cx, cy)) * *D2D1::Matrix3x2F::ReinterpretBaseType(&base));
        rt->FillEllipse(D2D1::Ellipse(P(cx, cy - s * 0.17f), s * 0.09f, s * 0.17f), Brush(rt, RGBAf(cols[i], 0.78f)));
      }
      rt->SetTransform(base);
      break;
    }
    case Icon::Music: Squircle(rt, r, 0xFF6680, 0xFA233B); Glyph(rt, 0xEC4F, r, s * 0.5f, white); break;
    case Icon::Notes: {
      Squircle(rt, r, 0xFFFFFF, 0xF4F4F4);
      PushClipSquircle(rt, r);
      Com<ID2D1LinearGradientBrush> g;
      NewGradient(rt, P(0, r.top), P(0, r.top + s * 0.26f), {{0.f, RGBAf(0xFFE066)}, {1.f, RGBAf(0xFFCC00)}}, g);
      if (g) rt->FillRectangle(RXYWH(r.left, r.top, s, s * 0.26f), g);
      PopClipRound(rt);
      for (int i = 0; i < 4; i++) rt->DrawLine(P(r.left + s * 0.14f, r.top + s * (0.42f + i * 0.13f)), P(r.right - s * 0.14f, r.top + s * (0.42f + i * 0.13f)), Brush(rt, RGBAf(0xC7C7CC)), std::max(1.f, s / 60));
      break;
    }
    case Icon::Calendar: {
      Squircle(rt, r, 0xFFFFFF, 0xF5F5F5);
      SYSTEMTIME st; GetLocalTime(&st);
      const wchar_t* days[] = {L"SUN", L"MON", L"TUE", L"WED", L"THU", L"FRI", L"SAT"};
      Text(rt, days[st.wDayOfWeek], RXYWH(r.left, r.top + s * 0.08f, s, s * 0.2f), s * 0.16f, RGBAf(0xFF3B30), W::Semibold, DWRITE_TEXT_ALIGNMENT_CENTER);
      Text(rt, std::to_wstring(st.wDay), RXYWH(r.left, r.top + s * 0.24f, s, s * 0.66f), s * 0.52f, RGBAf(0x1C1C1E), W::Regular, DWRITE_TEXT_ALIGNMENT_CENTER);
      break;
    }
    case Icon::Reminders: {
      Squircle(rt, r, 0xFFFFFF, 0xF4F4F4);
      unsigned cols[3] = {0x0A84FF, 0xFF453A, 0xFF9F0A};
      for (int i = 0; i < 3; i++) {
        float yy = r.top + s * (0.28f + i * 0.22f);
        rt->FillEllipse(D2D1::Ellipse(P(r.left + s * 0.26f, yy), s * 0.07f, s * 0.07f), Brush(rt, RGBAf(cols[i])));
        rt->DrawLine(P(r.left + s * 0.42f, yy), P(r.right - s * 0.16f, yy), Brush(rt, RGBAf(0xD1D1D6)), std::max(1.f, s / 50));
      }
      break;
    }
    case Icon::Calculator: {
      Squircle(rt, r, 0x3A3A3C, 0x1C1C1E);
      for (int i = 0; i < 12; i++) {
        int cxi = i % 3, cyi = i / 3;
        unsigned col = cxi == 2 ? 0xFF9F0A : (cyi == 0 ? 0xA5A5AA : 0x5A5A5E);
        rt->FillEllipse(D2D1::Ellipse(P(r.left + s * (0.27f + cxi * 0.23f), r.top + s * (0.2f + cyi * 0.2f)), s * 0.08f, s * 0.08f), Brush(rt, RGBAf(col)));
      }
      break;
    }
    case Icon::Terminal: {
      Squircle(rt, r, 0x3A3A3C, 0x111113);
      FillRound(rt, RXYWH(r.left + s * 0.1f, r.top + s * 0.12f, s * 0.8f, s * 0.76f), s * 0.08f, RGBAf(0x000000, 0.85f));
      Text(rt, L">_", RXYWH(r.left + s * 0.18f, r.top + s * 0.14f, s * 0.7f, s * 0.4f), s * 0.26f, RGBAf(0xF2F2F7), W::Bold, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, L"Consolas");
      break;
    }
    case Icon::Settings: {
      Squircle(rt, r, 0xE5E5EA, 0x8E8E93);
      Glyph(rt, 0xE713, r, s * 0.66f, RGBAf(0x3A3A3C));
      rt->FillEllipse(D2D1::Ellipse(P(cx, cy), s * 0.1f, s * 0.1f), Brush(rt, RGBAf(0xC7C7CC)));
      break;
    }
    case Icon::Store: {
      Squircle(rt, r, 0x34C2FF, 0x1A63F5);
      auto b = Brush(rt, white);
      float lw = s * 0.07f;
      Com<ID2D1StrokeStyle> ss;
      G.d2d->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND), nullptr, 0, &ss);
      rt->DrawLine(P(cx - s * 0.2f, cy + s * 0.22f), P(cx + s * 0.04f, cy - s * 0.24f), b, lw, ss);
      rt->DrawLine(P(cx + s * 0.2f, cy + s * 0.22f), P(cx - s * 0.04f, cy - s * 0.24f), b, lw, ss);
      rt->DrawLine(P(cx - s * 0.26f, cy + s * 0.06f), P(cx + s * 0.26f, cy + s * 0.06f), b, lw, ss);
      break;
    }
    case Icon::Trash: {
      RectF body = RXYWH(cx - s * 0.27f, r.top + s * 0.2f, s * 0.54f, s * 0.7f);
      FillRound(rt, body, s * 0.08f, D2D1::ColorF(1, 1, 1, 0.55f));
      StrokeRound(rt, body, s * 0.08f, D2D1::ColorF(1, 1, 1, 0.85f), std::max(1.f, s / 48));
      for (int i = 1; i < 5; i++) {
        float xx = body.left + (body.right - body.left) * i / 5;
        rt->DrawLine(P(xx, body.top + s * 0.08f), P(xx, body.bottom - s * 0.08f), Brush(rt, RGBAf(0x8E8E93, 0.55f)), std::max(1.f, s / 64));
      }
      FillRound(rt, RXYWH(cx - s * 0.31f, r.top + s * 0.13f, s * 0.62f, s * 0.08f), s * 0.04f, D2D1::ColorF(1, 1, 1, 0.8f));
      break;
    }
    case Icon::Folder: DrawFolder(rt, r); return;
    case Icon::Document: {
      RectF p = RXYWH(cx - s * 0.32f, r.top + s * 0.08f, s * 0.64f, s * 0.84f);
      FillRound(rt, p, s * 0.04f, white);
      StrokeRound(rt, p, s * 0.04f, RGBAf(0x000000, 0.15f));
      Poly(rt, {P(p.right - s * 0.18f, p.top), P(p.right, p.top + s * 0.18f), P(p.right - s * 0.18f, p.top + s * 0.18f)}, RGBAf(0xD8D8DE));
      return;
    }
    case Icon::Drive: {
      Squircle(rt, RXYWH(r.left + s * 0.06f, r.top + s * 0.24f, s * 0.88f, s * 0.52f), 0xE5E5EA, 0xAEAEB2);
      rt->FillEllipse(D2D1::Ellipse(P(r.right - s * 0.22f, cy + s * 0.1f), s * 0.035f, s * 0.035f), Brush(rt, RGBAf(0x32D74B)));
      return;
    }
    case Icon::Emblem: Squircle(rt, r, 0x5E5CE6, 0x0A84FF); DrawEmblem(rt, RXYWH(cx - s * 0.3f, cy - s * 0.3f, s * 0.6f, s * 0.6f), white); break;
  }
  if (ic != Icon::Trash) IconGloss(rt, r);
}
