// LarpOS - accessory icons for the Bluetooth menu and the Batteries widget, drawn in the style of the SF Symbols
// macOS uses there (magicmouse, keyboard, airpods, headphones, mic, iphone, ...). Coordinates are in a 24-unit box.
#include "common.h"

namespace {
struct Pen {
  D2DRT* rt; float cx, cy, k; D2D1_COLOR_F c;
  float X(float x) const { return cx + x * k; }
  float Y(float y) const { return cy + y * k; }
  D2D1_POINT_2F P(float x, float y) const { return D2D1::Point2F(X(x), Y(y)); }
  RectF R(float l, float t, float r, float b) const { return RF(X(l), Y(t), X(r), Y(b)); }
  float lw() const { return std::max(1.2f, 1.6f * k); }
  void Box(float l, float t, float r, float b, float rad) const { StrokeRound(rt, R(l, t, r, b), rad * k, c, lw()); }
  void Fill(float l, float t, float r, float b, float rad) const { FillRound(rt, R(l, t, r, b), rad * k, c); }
  void Dot(float x, float y, float rx, float ry) const { rt->FillEllipse(D2D1::Ellipse(P(x, y), rx * k, ry * k), Brush(rt, c)); }
  void Ring(float x, float y, float r) const { rt->DrawEllipse(D2D1::Ellipse(P(x, y), r * k, r * k), Brush(rt, c), lw()); }
  void Line(float x0, float y0, float x1, float y1, float w = 0) const {
    Com<ID2D1StrokeStyle> ss;
    D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND);
    G.d2d->CreateStrokeStyle(sp, nullptr, 0, &ss);
    rt->DrawLine(P(x0, y0), P(x1, y1), Brush(rt, c), w > 0 ? w : lw(), ss);
  }
  // Half circle of radius r from (x - r, y) to (x + r, y), over the top (up) or under the bottom.
  void Arc(float x, float y, float r, bool up, float w = 0) const {
    Com<ID2D1PathGeometry> pg; Com<ID2D1GeometrySink> sk; Com<ID2D1StrokeStyle> ss;
    if (FAILED(G.d2d->CreatePathGeometry(&pg)) || FAILED(pg->Open(&sk))) return;
    sk->BeginFigure(P(x - r, y), D2D1_FIGURE_BEGIN_HOLLOW);
    sk->AddArc(D2D1::ArcSegment(P(x + r, y), D2D1::SizeF(r * k, r * k), 0,
                                up ? D2D1_SWEEP_DIRECTION_CLOCKWISE : D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
    sk->EndFigure(D2D1_FIGURE_END_OPEN);
    sk->Close();
    D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND);
    G.d2d->CreateStrokeStyle(sp, nullptr, 0, &ss);
    rt->DrawGeometry(pg, Brush(rt, c), w > 0 ? w : lw(), ss);
  }
  // One AirPod: head toward the outside, stem down the inside. side = -1 left, +1 right; stem 0 = earbud with no stem.
  void Bud(float side, float headY, float stem, bool tip) const {
    if (stem <= 0) {  // stemless earbuds, offset diagonally with the tips facing each other
      float y = headY + side * 3.f;
      Dot(side * 5.4f, y, 4.2f, 3.9f);
      Dot(side * 1.5f, y - side * 1.2f, 1.5f, 1.8f);
      return;
    }
    float hx = side * 5.2f;
    {
      float sx = side * 3.2f;
      Fill(sx - 1.15f, headY, sx + 1.15f, headY + stem, 1.15f);
    }
    Dot(hx, headY, 3.4f, 3.1f);
    if (tip) Dot(hx + side * 3.0f, headY - 0.6f, 1.5f, 1.9f);  // silicone ear tip
  }
};
}  // namespace

void DrawDeviceIcon(D2DRT* rt, BtKind kind, float cx, float cy, float size, D2D1_COLOR_F c) {
  Pen p{rt, cx, cy, size / 24.f, c};
  auto glyph = [&](wchar_t ch) { Glyph(rt, ch, RF(cx - size / 2, cy - size / 2, cx + size / 2, cy + size / 2), size * 0.72f, c); };
  switch (kind) {
    case BtKind::Mouse:  // Magic Mouse from above: a long pill with the split between the buttons
      p.Box(-6, -10.5f, 6, 10.5f, 6);
      p.Line(0, -9, 0, -4.5f);
      break;
    case BtKind::Trackpad:
      p.Box(-10.5f, -7.5f, 10.5f, 7.5f, 2.5f);
      break;
    case BtKind::Keyboard:
      p.Box(-11.5f, -7, 11.5f, 7, 2);
      for (int row = 0; row < 2; row++)
        for (int i = 0; i < 6; i++) p.Fill(-8.4f + i * 3.2f - 0.9f, -3.9f + row * 3.1f - 0.9f, -8.4f + i * 3.2f + 0.9f, -3.9f + row * 3.1f + 0.9f, 0.4f);
      p.Fill(-5, 2.7f, 5, 4.4f, 0.6f);  // space bar
      break;
    case BtKind::Headphones:
      p.Arc(0, 1, 8.5f, true);
      p.Line(-8.5f, 1, -8.5f, 3); p.Line(8.5f, 1, 8.5f, 3);
      p.Fill(-11, 1.5f, -6, 10.5f, 2.2f);
      p.Fill(6, 1.5f, 11, 10.5f, 2.2f);
      break;
    case BtKind::AirPodsMax:  // flat mesh canopy over tall rounded cups
      p.Arc(0, 0, 8.8f, true, std::max(2.f, 2.6f * p.k));
      p.Line(-8.8f, 0, -8.8f, 1.5f); p.Line(8.8f, 0, 8.8f, 1.5f);
      p.Fill(-11.5f, -0.5f, -5.5f, 11, 3);
      p.Fill(5.5f, -0.5f, 11.5f, 11, 3);
      break;
    case BtKind::AirPods:
      p.Bud(-1, -6.5f, 15.5f, false); p.Bud(1, -6.5f, 15.5f, false);
      break;
    case BtKind::AirPodsPro:
      p.Bud(-1, -4.5f, 11, true); p.Bud(1, -4.5f, 11, true);
      break;
    case BtKind::Earbuds:
      p.Bud(-1, 0, 0, true); p.Bud(1, 0, 0, true);
      break;
    case BtKind::Speaker:
      p.Box(-7, -10.5f, 7, 10.5f, 2.5f);
      p.Ring(0, 3.6f, 3.6f);
      p.Dot(0, -5.2f, 1.6f, 1.6f);
      break;
    case BtKind::Microphone:
      p.Fill(-3.2f, -11, 3.2f, 2, 3.2f);
      p.Arc(0, -2.5f, 6.2f, false);
      p.Line(0, 3.7f, 0, 9.5f);
      p.Line(-4, 10.2f, 4, 10.2f);
      break;
    case BtKind::Phone:  // iPhone with the Dynamic Island
      p.Box(-6.3f, -11.2f, 6.3f, 11.2f, 3.2f);
      p.Fill(-2.4f, -9.1f, 2.4f, -7.5f, 0.8f);
      break;
    case BtKind::Tablet:
      p.Box(-8.8f, -11.2f, 8.8f, 11.2f, 2.4f);
      p.Dot(0, -9.3f, 0.6f, 0.6f);
      break;
    case BtKind::Watch:
      p.Fill(-4, -11.2f, 4, -5, 1.2f);
      p.Fill(-4, 5, 4, 11.2f, 1.2f);
      p.Box(-6.2f, -6.8f, 6.2f, 6.8f, 3);
      p.Fill(6.4f, -2.2f, 7.8f, 1.2f, 0.6f);  // crown
      break;
    case BtKind::Gamepad: glyph(0xE7FC); break;
    case BtKind::Pen: glyph(0xEDC6); break;
    case BtKind::Computer: glyph(0xE7F8); break;
    default: glyph(0xE702); break;  // Bluetooth
  }
}
