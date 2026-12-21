// LarpOS - shared declarations.
#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <windowsx.h>
#include <d2d1_1.h>
#include <d2d1_1helper.h>
#include <dwrite_3.h>
#include <wincodec.h>
#include <shellapi.h>
#include <shlobj.h>
#include <string>
#include <vector>
#include <functional>
#include <memory>
#include <algorithm>
#include <cmath>

template <class T> struct Com {
  T* p = nullptr;
  Com() = default;
  ~Com() { if (p) p->Release(); }
  Com(const Com&) = delete;
  Com& operator=(const Com&) = delete;
  T** operator&() { if (p) { p->Release(); p = nullptr; } return &p; }
  T* operator->() const { return p; }
  operator T*() const { return p; }
  void reset() { if (p) p->Release(); p = nullptr; }
};

using D2DRT = ID2D1RenderTarget;
using RectF = D2D1_RECT_F;
inline RectF RF(float l, float t, float r, float b) { return D2D1::RectF(l, t, r, b); }
inline RectF RXYWH(float x, float y, float w, float h) { return D2D1::RectF(x, y, x + w, y + h); }
inline bool InRect(const RectF& r, float x, float y) { return x >= r.left && x < r.right && y >= r.top && y < r.bottom; }
inline D2D1_COLOR_F RGBAf(unsigned rgb, float a = 1.f) {
  return D2D1::ColorF(((rgb >> 16) & 255) / 255.f, ((rgb >> 8) & 255) / 255.f, (rgb & 255) / 255.f, a);
}

// ---------- Theme (macOS Tahoe-style tokens) ----------
struct Theme {
  bool dark = false;
  D2D1_COLOR_F text, text2, text3, accent, separator, glassTint, glassTintStrong, panel, content, sidebarSel, hover, menuSel;
};
extern Theme T;
void ApplyTheme(bool dark);

// ---------- Fonts / icon glyph families ----------
enum class W { Regular = 400, Medium = 500, Semibold = 600, Bold = 700 };
extern std::wstring g_uiFont, g_iconFont;

// ---------- Global graphics state ----------
struct Gfx {
  Com<ID2D1Factory1> d2d;
  Com<IDWriteFactory5> dw;
  Com<IWICImagingFactory> wic;
  Com<IDWriteFontCollection1> fonts;  // system + bundled assets/fonts
  float scale = 1.f;                  // DPI scale of primary monitor
  int screenW = 0, screenH = 0;       // physical pixels
  float sw() const { return screenW / scale; }
  float sh() const { return screenH / scale; }
  // Render-target-bound resources (rebuilt when the target changes)
  D2DRT* rt = nullptr;
  Com<ID2D1Bitmap> wallpaper, wallpaperBlur;
};
extern Gfx G;

bool GfxInit();
void GfxBindTarget(D2DRT* rt);  // (re)creates bitmaps for this render target
bool RegenerateWallpaper();      // reloads the Windows desktop background; false (no-op) when nothing changed
bool WallpaperRetryNeeded();     // last reload couldn't decode the file (still being written); old picture kept
extern std::wstring g_wallpaperFile;  // --wallpaper-file override (snapshots/tests); empty = Windows' background
float WallpaperTopLuma();        // 0..1 brightness of the wallpaper under the menu bar
ID2D1SolidColorBrush* Brush(D2DRT* rt, D2D1_COLOR_F c);
IDWriteTextFormat* Font(float size, W weight = W::Regular, bool icon = false, const wchar_t* family = nullptr);
void Text(D2DRT* rt, const std::wstring& s, RectF r, float size, D2D1_COLOR_F c, W w = W::Regular,
          DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING,
          DWRITE_PARAGRAPH_ALIGNMENT valign = DWRITE_PARAGRAPH_ALIGNMENT_CENTER, const wchar_t* family = nullptr);
float TextWidth(const std::wstring& s, float size, W w = W::Regular, const wchar_t* family = nullptr);
void Glyph(D2DRT* rt, wchar_t ch, RectF r, float size, D2D1_COLOR_F c);
ID2D1Geometry* RoundGeomNew(RectF r, float radius);  // caller releases
void PushClipRound(D2DRT* rt, RectF r, float rad);    // pair with PopClipRound
void PopClipRound(D2DRT* rt);
void FillRound(D2DRT* rt, RectF r, float rad, D2D1_COLOR_F c);
void StrokeRound(D2DRT* rt, RectF r, float rad, D2D1_COLOR_F c, float w = 1.f);
void Shadow(D2DRT* rt, RectF r, float rad, float spread, float alpha, float dy = 0);
// Liquid Glass: blurred backdrop at screen origin + tint + lensing sheen + specular rim.
// refract: strength of the edge lensing (0 = flat glass, 1 = default).
// edge: macOS 27 rim lit per edge normal (top-left light) with an inner edge-light band; replaces the gradient rim.
// blur: frost sigma in DIPs; <= 0 picks the default (9 for strong/menu glass, 14 otherwise).
struct GlassOpts { float tint = -1; bool strong = false; bool rim = true; float sheen = 1.f; float refract = 1.f; bool edge = false; float blur = 0; };
void Glass(D2DRT* rt, RectF r, float rad, D2D1_POINT_2F screenOrigin, GlassOpts o = {});
// A glass shape in device pixels relative to its surface's window, handed to the DWM backdrop (backdrop.cpp).
struct GlassShape {
  float l, t, r, b, rad;
  float band = 0, disp = 0;  // > 0: the backdrop draws captured screen pixels bent at the rim (capture.cpp)
  float sigma = 0;           // frost blur, device pixels
  bool operator==(const GlassShape&) const = default;
};
extern bool g_refraction;   // --no-refraction turns the edge lensing off (A/B and benchmarks)
extern float g_chroma;      // rim chromatic aberration, fraction of the rim displacement; --no-chroma sets 0
extern bool g_snapSysGlass; // --snapshot: the surface being drawn uses DWM glass live, so it is drawn without lensing
extern bool g_legacyGlass;  // --legacy-glass: v1 behaviour (blurred wallpaper only), kept for A/B and benchmarks
extern bool g_benchDwm;     // --bench: paint as if the DWM backdrop were active (shapes recorded, nothing drawn under)
void Wallpaper(D2DRT* rt, D2D1_POINT_2F screenOrigin, RectF r);

// ---------- Icons ----------
enum class Icon { Finder, Apps, Browser, Mail, Messages, Maps, Photos, Music, Notes, Calendar, Reminders,
                  Calculator, Terminal, Settings, Store, Trash, Folder, Document, Drive, Emblem };
void DrawIcon(D2DRT* rt, Icon ic, RectF r);
void DrawFolder(D2DRT* rt, RectF r);
void DrawEmblem(D2DRT* rt, RectF r, D2D1_COLOR_F c);
void DrawWifi(D2DRT* rt, float cx, float cy, float size, D2D1_COLOR_F c);       // SF-style menu bar symbol
void DrawMagnifier(D2DRT* rt, float cx, float cy, float size, D2D1_COLOR_F c);  // SF-style search symbol
ID2D1Bitmap* HIconBitmap(D2DRT* rt, HICON icon);
HICON SysIconLarge(int index);  // system image list icon at up to 256 px, never a small picture in a big canvas

// ---------- Layered surfaces ----------
struct Surface {
  HWND hwnd = nullptr;
  float x = 0, y = 0, w = 0, h = 0;  // DIPs at Sc(), screen space: device pixels = DIPs * Sc()
  bool visible = false;
  // Scale of the display this surface is on; 0 = the main display's (G.scale, which follows its changes). Surfaces
  // placed on another display set it to that display's scale before Move(), so they lay out and paint at its DPI.
  float dpiScale = 0;
  float Sc() const { return dpiScale > 0 ? dpiScale : G.scale; }
  bool followDpi = false;  // moved between displays by the user (Finder): WM_DPICHANGED adopts the new display's scale
  virtual ~Surface() {}
  virtual void Paint(D2DRT* rt) = 0;  // local DIPs
  virtual void Layout() {}
  virtual void OnMouse(UINT msg, float mx, float my, WPARAM wp) {}
  virtual void OnKey(UINT msg, WPARAM wp, LPARAM lp) {}
  virtual LRESULT OnNcHit(float mx, float my) { return HTCLIENT; }
  virtual void OnTimer(UINT_PTR id) {}
  virtual void OnActivate(bool active) {}
  // Read-only layout query used by tests\live.cpp (registered message "LarpOS.TestQuery"); -1 = not supported.
  // wp = 99: G.scale * 100 from the shell itself — the only DPI source immune to cross-monitor virtualization
  // (an unaware test process sees windows at each window's own scale but GetSystemMetrics at the logon system
  // DPI; on mixed-DPI setups the two differ, and only the shell's own scale converts DIPs correctly).
  virtual LRESULT OnTestQuery(WPARAM wp, LPARAM lp) {
    if (wp == 99) return (LRESULT)(int)std::lround(G.scale * 100);
    if (wp == 98) return (LRESULT)(int)std::lround(Sc() * 100);  // this surface's own scale
    return -1;
  }
  void Create(DWORD exStyle, bool activatable);
  void Show(bool show);
  void Move(float nx, float ny, float nw, float nh);
  void Render();
  D2D1_POINT_2F Origin() const { return D2D1::Point2F(x, y); }
  bool hovering = false;
  // true: glass shows what is behind this window (other apps, the desktop) through DWM.
  // false: glass blurs what this surface already drew under it (Finder toolbar and sidebar over its content).
  bool sysBackdrop = true;
  std::vector<GlassShape> glass;  // filled by Glass() during Render()
  bool capGlass = false;          // this Render() asked the backdrop for captured, lensed glass (capture.cpp)
  BYTE alpha = 255;               // whole-window opacity Render() hands to UpdateLayeredWindow (Mission Control's fade)
  bool pinBottom = false;         // stays under every window even when clicked and activated (the desktop)
  void Destroy();                 // window, backdrop and bitmap; only for unwinding a failed CreateShell
 private:
  HDC memdc = nullptr;
  HBITMAP dib = nullptr;
  int dibW = 0, dibH = 0;
};
void RenderAll();
void DestroySurfaces();  // every Surface::Destroy(); main.cpp's CreateShell failure path
// Per-display scale (surface.cpp). The main display always reports G.scale, so it never disagrees with PrimaryDpi().
float MonitorScale(HMONITOR m);
float RectScale(const RECT& r);  // display under r (device pixels); an empty r = the main display
// dpiScale of the surface whose window message is being handled (0 = main display). Popups opened from a click
// (ShowMenu) take it, so their DIPs line up with the surface that opened them on any display.
extern float g_inputScale;
inline float InputScale() { return g_inputScale > 0 ? g_inputScale : G.scale; }
extern std::vector<Surface*> g_surfaces;
extern Surface* g_painting;  // surface whose Paint() is running, null in --snapshot/--bench
bool BackdropAvailable();
void BackdropSync(Surface* s, int px, int py, int pw, int ph);
void BackdropCommit();
void BackdropAfterUlw();
void BackdropFollow(Surface* s);
void BackdropHide(Surface* s);
// Lensed glass over other apps from Windows Graphics Capture (capture.cpp); the DWM backdrop is the fallback.
extern bool g_captureGlass;       // --no-capture-glass turns it off
bool CaptureGlassExpected();      // on unless --no-capture-glass / --legacy-glass (snapshots draw lensed glass then)
void CaptureStart(HWND notify);   // live shell only; frames arrive as WM_APP + 7 on notify
void CaptureStop();
void CaptureOnFrame();
void CaptureExclude(Surface* s);        // Surface::Show, before the window appears
void CaptureExcludeWindow(HWND h);
bool CaptureUsable(Surface* s);         // its exclusion has reached the capture of the display it is drawn on
void CaptureDisplaysChanged(bool force = false);  // a display added, removed or moved: capture the new set
int CaptureDisplaysWithFrames();
bool BackdropLensOn(Surface* s);        // its backdrop window currently draws lensed (captured) glass
ID2D1Device* CaptureD2DDevice();
bool CaptureCovers(POINT screenPx);     // a captured frame of the display under this point is ready
// The newest frame of the display under screenPx; *mon = that display's rect (bitmap pixel 0,0 = mon top-left).
ID2D1Bitmap1* CaptureScreenBitmap(ID2D1DeviceContext* dc, POINT screenPx, RECT* mon);
unsigned CaptureFrameSeq();             // frames handled so far on the main thread
void CaptureNoteDraw(double ms);
void CaptureNoteSkip();
// GPU-only lensed frost of a screen bitmap for one shape (all in that bitmap's pixels); at = where out's (0,0) goes.
// rimOut: when given and chroma is on, out is the single-bend lens and *rimOut the chroma-split lens (same image
// space), to be drawn over the LensRimStrips of the shape only.
bool LensedBackdrop(ID2D1DeviceContext* dc, ID2D1Bitmap1* screen, D2D1_RECT_F shape, float rad, float band, float disp,
                    float sigmaPx, Com<ID2D1Effect>& out, D2D1_POINT_2F* at, ID2D1Effect** rimOut = nullptr);
void LensRimStrips(D2D1_RECT_F shape, float rad, float band, D2D1_RECT_F strip[4]);

// ---------- Shell components ----------
struct MenuItem {
  std::wstring label, shortcut;
  std::function<void()> action;
  bool separator = false, enabled = true, checked = false;
  // When set, the item is drawn as a switch showing toggle()'s value; choosing it runs action and keeps the menu open.
  std::function<bool()> toggle;
};
void ShowMenu(float x, float y, std::vector<MenuItem> items, float minWidth = 0);
void CloseMenu();
bool MenuOpen();

void ShowSpotlight(bool show);
void ToggleMissionControl();  // Ctrl+Up
bool SpotlightVisible();
// Start-menu replacement: opens Spotlight in its Applications view, or closes Spotlight if that view is showing.
void ToggleSpotlightApps();
void ToggleControlCenter();
// System brightness and volume for Control Center (syscontrols.cpp).
void SysControlsStart();          // brightness worker + WMI change watcher; live shell only
int BrightnessGet();              // last known level 0..100, -1 until read
bool BrightnessUnavailable();     // no WMI panel and no DDC/CI monitor
void BrightnessSet(int pct);      // applied asynchronously, newest request wins
void BrightnessRefresh();         // re-detect DDC/CI monitors and re-read their level
// DDC/CI monitors that get their own Control Center slider (only when a built-in panel owns the main one).
std::vector<std::pair<std::wstring, int>> ExternalDisplays();  // name ("HP E242") and level 0..100
unsigned ExternalDisplaysGeneration();                       // bumps when the list or a level read from a monitor changes
void ExternalBrightnessSet(int i, int pct);                  // asynchronous, newest request wins
// Displays (shell.cpp): re-lay out after monitors, the main display, its resolution or its scale change.
void ShellDisplayChanged();
UINT PrimaryDpi();
bool VolumeGet(float* level, bool* muted);
void VolumeSet(float level);      // also unmutes when level > 0
// Focus and Bluetooth for Control Center and the Bluetooth menu (quickcontrols.cpp).
bool FocusOn();                   // Windows Do Not Disturb (any Quiet Hours profile) is on
void FocusSet(bool on);           // async; opens Notifications settings if Windows refuses
enum class BtKind : unsigned char { Other, Mouse, Trackpad, Keyboard, Headphones, AirPods, AirPodsPro, AirPodsMax, Earbuds,
                                    Speaker, Microphone, Phone, Tablet, Watch, Gamepad, Pen, Computer };
struct BtDevice { std::wstring name, container; bool connected = false, audio = false; int battery = -1; BtKind kind = BtKind::Other; };  // battery 0..100, -1 unknown or not connected
// Device type from Windows' Bluetooth Class of Device (codMajor/codMinor, -1 if absent), LE Appearance (-1 if absent),
// the Apple product ID from the device's hardware IDs (0 if not Apple) and the name.
BtKind BtClassify(const std::wstring& name, int codMajor, int codMinor, int leAppearance, int applePid, bool audio);
void DrawDeviceIcon(D2DRT* rt, BtKind k, float cx, float cy, float size, D2D1_COLOR_F c);  // devicons.cpp; size = box side in DIPs
struct BtState { bool known = false, hw = false, on = false; std::vector<BtDevice> devices; };
BtState BluetoothState();         // last snapshot; known stays false until the first refresh finishes
unsigned BluetoothGeneration();   // changes whenever the snapshot does
void BluetoothRefresh();          // async re-query of the radio and paired devices
void BluetoothSetRadio(bool on);  // async; opens Bluetooth settings if Windows refuses
void BluetoothConnect(const std::wstring& container, bool connect);  // audio devices only
// Playback devices for Control Center's sound output list (syscontrols.cpp, UI thread).
struct AudioOutput { std::wstring id, name; bool isDefault = false; };
std::vector<AudioOutput> AudioOutputs();       // active playback devices, by name
bool AudioSetOutput(const std::wstring& id);   // the default for every role; false if Windows refused
// Now Playing for Control Center (media.cpp): the current Windows media session, or the app picked in Playing From.
struct MediaInfo {
  bool known = false, has = false, playing = false, canPrev = false, canNext = false;
  std::wstring title, artist, app;
  std::wstring source;             // AUMID of the app the controls drive
  std::vector<unsigned char> art;  // encoded artwork (PNG/JPEG), empty if none
  // Timeline in seconds; dur = 0 when the player reports none. pos was true at GetTickCount64() == posAt.
  double pos = 0, dur = 0;
  ULONGLONG posAt = 0;
  bool canSeek = false;
};
double MediaPosition(const MediaInfo& m);  // pos advanced to now while playing, clamped to dur
struct MediaSource { std::wstring id, app, title; bool playing = false; };  // id: the app's AUMID
MediaInfo MediaState();
std::vector<MediaSource> MediaSources();  // every app with a media session, from the last refresh
unsigned MediaGeneration();       // changes whenever the state does
void MediaRefresh();              // async re-query
void MediaPick(const std::wstring& id);  // drive this app's session ("" = Windows' current one); async
void MediaCommand(int cmd);       // 0 previous, 1 play/pause, 2 next; async
void MediaSeek(double sec);       // jump the current track to sec; async
bool MediaOpenSource(const std::wstring& aumid, const std::wstring& title);  // bring the playing app forward; UI thread; false = nothing found or launched (caller beeps)
// ---------- Notification Center, banners and the volume / brightness pop-up ----------
// Windows notifications (notify.cpp): Windows' own notification list, newest first. Live shell only.
struct Notif {
  unsigned id = 0;                  // Windows' notification id
  std::wstring app, aumid;          // display name ("Microsoft Teams") and app id
  std::wstring title, body;         // first toast text line, the rest joined with '\n'
  FILETIME time{};                  // when it arrived (UTC)
  std::vector<unsigned char> icon;  // app logo, encoded PNG/JPEG; empty if none
};
void NotifyStart();                           // CreateShell; calls ShellNotificationsChanged on the UI thread
void NotifyStop();                            // DestroyShell
bool NotificationsAvailable();                // false until Windows grants access, or when it refuses
std::vector<Notif> Notifications();           // snapshot, newest first
unsigned NotificationsGeneration();           // changes whenever the list does
void NotificationDismiss(unsigned id);        // also removes it from Windows' list
void NotificationsClear(const std::wstring& aumid = L"");  // one app's, or all with ""
void NotificationActivate(unsigned id);       // brings forward / opens the app that sent it, then dismisses it
// shell.cpp, UI thread only: the list changed; arrived != 0 is a new notification to show as a banner.
void ShellNotificationsChanged(unsigned arrived);
// shell.cpp, UI thread only: macOS 27 pop-up under the menu bar's right end. kind 0 sound, 1 built-in display
// brightness; level 0..1. Ignored while Control Center is open, whose own slider already moves.
void ShowLevelHud(int kind, float level, bool muted = false);
void ToggleNotificationCenter();
void ShowAbout();
void OpenFinder(const std::wstring& path = L"");
// Menu bar commands aimed at LarpOS's own Finder windows; false when h isn't one (Quit closes every Finder window).
enum class FinderCmd { Close, Minimize, Zoom, Quit, Icons, List, NewFolder, Info, Rename, Trash, Copy, Paste, Columns };
bool IsFinderWindow(HWND h);
bool FinderCommand(HWND h, FinderCmd cmd);
bool FinderGo(HWND h, const std::wstring& key);  // "home", "desktop", "documents", "downloads"
bool FinderListView(HWND h);
int FinderViewMode(HWND h);  // 0 icons, 1 list, 2 columns; -1 when h isn't a Finder window
// Drag and drop (dragdrop.cpp) through OLE, so Finder, the desktop and the Dock trade files with every other app.
struct DropSpot {
  std::wstring path;            // folder, drive or program the shell drops into; empty (and no recycle/self) = no drop
  bool recycle = false;         // the Recycle Bin (Dock Trash)
  std::function<void()> self;   // LarpOS handles the drop itself (rearranging desktop icons)
  std::function<void()> dropped;  // after the shell accepted a drop on path
};
// Target under the pointer (screen DIPs); src = the LarpOS surface a drag started from, null for other apps.
using DropResolve = std::function<DropSpot(float sx, float sy, HWND src)>;
void DropRegister(HWND h, DropResolve resolve, std::function<void()> leave = nullptr);  // live shell only
void DropRevoke(HWND h);
DWORD DragFiles(HWND h, const std::vector<std::wstring>& paths);  // modal OLE drag of files from h; the drop effect
HWND DragSourceWindow();                      // surface a DragFiles drag runs from, else null
bool DragBeyondThreshold(float dx, float dy); // DIPs moved since the press passed Windows' drag threshold
// Desktop icons (finder.cpp): the Desktop folders' items on the main display, laid out like macOS from the top right.
void DeskIconsAttach(Surface* desk);          // CreateShell, once the desktop window exists
void DeskIconsPaint(D2DRT* rt);               // in the desktop's local DIPs, over the wallpaper
bool DeskIconsMouse(UINT m, float mx, float my, WPARAM wp);  // false: nothing for the icons (the desktop menu shows)
void DeskIconsKey(UINT m, WPARAM wp);
void DeskIconsTimer(UINT_PTR id);
void DeskIconsActivate(bool active);
void DeskIconsLayout();                       // the menu bar, Dock or screen size changed
bool DeskIconsShown();                        // Show Desktop Icons (desktop right-click menu and the Pear menu)
void SetDeskIconsShown(bool shown);           // saved in HKCU\Software\LarpOS\ShowDesktopIcons
bool DeskIconsShownPref(int own, int winHideIcons);  // pure, for tests: -1 = registry value missing
bool IsDesktopSurface(HWND h);                // shell.cpp: LarpOS's wallpaper window on any display
// Desktop grid (pure, for tests): cell of slot (col counted from the right edge, row from the top) in area.
RectF DeskCell(RectF area, int col, int row);
int DeskRowsIn(RectF area);
void LaunchApp(Icon ic);
void Launch(const std::wstring& target, const std::wstring& args = L"");
std::wstring ActiveAppName();
float MenuBarHeight();

void CreateShell();
void DestroyShell();
// Appbar reservations (menu bar at the top, Dock at the bottom) and their Explorer callback (WM_APP + 1).
void AppBarCallback(HWND h, WPARAM wp, LPARAM lp);
void ReRegisterAppBars();
// Hides the menu bar and Dock while a full-screen app is in front of the main display (shell.cpp). peekDock / peekBar:
// the window is in LarpOS full screen, so the Dock / menu bar slide back while the pointer rests on that screen edge.
void ShellFullscreen(bool full, bool peekDock = false, bool peekBar = false);
// Puts the menu bar, Dock and open popups back above app windows if Windows dropped them; force = always re-raise.
void ShellKeepOnTop(bool force = false);
// Every other display gets its own menu bar and desktop (shell.cpp), as with macOS's "Displays have separate Spaces".
// full: a full-screen window covers monitor `mon`, so its menu bar (and the Dock, when it is there) hides.
// peekDock: that window is in LarpOS full screen, so the Dock peeks at the bottom edge.
void ShellSecondaryFullscreen(const RECT& mon, bool full, bool peekDock = false);
// The Dock follows the pointer between displays, as on macOS: main.cpp's input thread sees the push against a
// display's bottom edge and the main thread moves the Dock there (shell.cpp). Off with --keep-dock-on-main.
void ShellDockToMonitor(HMONITOR hm);
RECT ShellDockMonitor();                                // physical px
void DockFollowSetState(const RECT& dockMon, bool dockHidden);  // shell.cpp -> main.cpp's input thread
// The display with the front window changed: the other displays' menu bars dim, as on macOS.
void ShellActiveDisplayCheck();
// Re-checks the foreground window for full screen now (main.cpp).
void FullscreenCheck();
// LarpOS's own full screen for apps that ignore F11 (shell.cpp): frame off, window over its whole monitor.
bool AppFullScreen(HWND h);
// keepFrame: the maximize button's full screen (main.cpp): title bar and borders stay, the window leaves to its normal size.
bool SetAppFullScreen(HWND h, bool on, bool keepFrame = false);
bool AppFullScreenFramed(HWND h);
void RestoreAppFullScreens();  // every window LarpOS put in full screen, also ones left over from a crashed run
// macOS genie minimize (genie.cpp): windows minimizing are sucked into their Dock icon, and restoring one from the Dock
// pours it back out. Live shell only; GenieStop before DestroyShell.
void GenieStart();
void GenieStop();
// Restores a minimized window from the Dock with the reverse genie, then brings it forward; false: restore it yourself.
bool GenieRestore(HWND h);
// Records h's on-screen frame while it is in front (main.cpp, on its move and foreground events), so a snapped
// window's genie starts and ends at its snapped spot.
void GenieNoteFrame(HWND h);
// Dock side (shell.cpp): the screen rect (physical px) of h's app icon in the Dock, or of the Dock's right end
// when its app has no tile. False when the Dock is hidden or unknown.
bool DockIconRectFor(HWND h, RECT* r);
HWND DockWindow();
// One row of the genie mesh (genie.cpp, pure for tests): the window's frame win and the icon rect icon (any units,
// y down, Dock below the window), progress p 0..1 and the row's place v 0 (top) .. 1 (bottom) in the window.
// Gives the destination row's y and its left and right edges.
struct GenieRow { float y, l, r; };
GenieRow GenieMesh(RectF win, RectF icon, float p, float v);
// The n strips' row boundaries v[0] = 0 .. v[n] = 1 for progress p, packed where the sides bend most.
void GenieStrips(RectF win, RectF icon, float p, int n, float* v);
// Shows the hidden Windows taskbar until the user is done with it, so tray icons stay reachable (main.cpp).
void PeekTaskbar();
// Windows side of Notification Center and the level pop-up (win-compat). Ui*: any thread, posted to the main window.
void UiNotificationsChanged(unsigned arrived);  // -> ShellNotificationsChanged(arrived) on the UI thread
void UiBrightnessChanged(int pct);              // built-in panel changed (syscontrols.cpp watcher) -> ShowLevelHud(1, ...)
// Why NotificationsAvailable() is false (notify.cpp): 0 available or still asking, 1 "Notification access" is off in
// Settings > Privacy & security > Notifications, 2 blocked by the organization's Group Policy, 3 Windows' API failed.
int NotificationsBlockedReason();
// Volume keys (syscontrols.cpp, UI thread): dir +1 / -1 moves one 1/16 step like macOS (and unmutes), 0 toggles mute.
// False without an output device.
bool VolumeStep(int dir, float* level, bool* muted);
void SnapshotScene(D2DRT* rt, int scene);
extern HINSTANCE g_inst;
extern bool g_snapshot;
