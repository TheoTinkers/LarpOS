// Now Playing for Control Center: the current Windows media session (the one the volume flyout shows), or the app
// picked under Playing From, read and controlled through GlobalSystemMediaTransportControls on worker threads.
#include "common.h"
#include <atomic>
#include <map>
#include <mutex>
#include <thread>
#include <shobjidl_core.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Media.Control.h>
#include <winrt/Windows.Storage.Streams.h>

using namespace winrt::Windows::Media::Control;
namespace wss = winrt::Windows::Storage::Streams;

// Leaked on purpose: every media operation runs on a detached thread that can outlive main(); touching a destroyed
// mutex/vector/wstring during CRT static destruction is an AV on quit (same teardown-race class as notify.cpp).
static auto& s_mx = *new std::mutex;
static auto& s_info = *new MediaInfo;
static auto& s_sources = *new std::vector<MediaSource>;
// The app picked under Playing From (its AUMID). Windows changes its current session whenever another app starts
// playing, so the pick holds until that app's session closes, then the controls follow Windows again.
static auto& s_pick = *new std::wstring;
static std::atomic<unsigned> s_gen{0};
static std::atomic<bool> s_busy{false};
static GlobalSystemMediaTransportControlsSessionManager s_mgr{nullptr};

// "Spotify.exe" -> "Spotify", "Microsoft.ZuneMusic_8wekyb3d8bbwe!Microsoft.ZuneMusic" -> "ZuneMusic", "MSEdge" -> "MSEdge".
static std::wstring AppName(std::wstring id) {
  id = id.substr(0, id.find(L'!'));
  id = id.substr(0, id.find(L'_'));
  if (id.size() > 4 && !_wcsicmp(id.c_str() + id.size() - 4, L".exe")) id.resize(id.size() - 4);
  size_t dot = id.find_last_of(L'.');
  if (dot != std::wstring::npos && dot + 1 < id.size()) id = id.substr(dot + 1);
  if (!id.empty()) id[0] = towupper(id[0]);
  return id;
}
// The name the Start menu shows ("Apple Music", "Microsoft Edge"), from the Applications folder; AppName() when the
// AUMID isn't listed there (Chrome reports plain "Chrome"). Cached: the shell lookup costs a few ms.
static std::wstring DisplayName(const std::wstring& id) {
  static std::mutex mx;
  static std::map<std::wstring, std::wstring> cache;
  std::lock_guard l(mx);
  if (auto it = cache.find(id); it != cache.end()) return it->second;
  std::wstring name;
  IShellItem* item = nullptr;
  if (SUCCEEDED(SHCreateItemFromParsingName((L"shell:AppsFolder\\" + id).c_str(), nullptr, IID_PPV_ARGS(&item)))) {
    PWSTR s = nullptr;
    if (SUCCEEDED(item->GetDisplayName(SIGDN_NORMALDISPLAY, &s))) { name = s; CoTaskMemFree(s); }
    item->Release();
  }
  if (name.empty() || name == id) name = AppName(id);
  return cache[id] = name;
}

static GlobalSystemMediaTransportControlsSession Session() {
  if (!s_mgr) s_mgr = GlobalSystemMediaTransportControlsSessionManager::RequestAsync().get();
  std::wstring pick;
  { std::lock_guard l(s_mx); pick = s_pick; }
  if (!pick.empty()) {
    for (auto s : s_mgr.GetSessions())
      if (s.SourceAppUserModelId() == pick) return s;
    std::lock_guard l(s_mx);
    if (s_pick == pick) s_pick.clear();  // that app's session closed: back to Windows' choice
  }
  return s_mgr.GetCurrentSession();
}

static void Query() {
  MediaInfo mi;
  mi.known = true;
  std::vector<MediaSource> src;
  try {
    if (auto s = Session()) {
      auto pb = s.GetPlaybackInfo();
      mi.has = true;
      mi.playing = pb.PlaybackStatus() == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
      auto c = pb.Controls();
      mi.canPrev = c.IsPreviousEnabled();
      mi.canNext = c.IsNextEnabled();
      mi.canSeek = c.IsPlaybackPositionEnabled();
      try {
        auto tl = s.GetTimelineProperties();
        auto secs = [](winrt::Windows::Foundation::TimeSpan t) { return std::chrono::duration<double>(t).count(); };
        mi.dur = std::max(0.0, secs(tl.EndTime() - tl.StartTime()));
        mi.pos = secs(tl.Position() - tl.StartTime());
        // Players report the position at their last update; move it on to now while playing.
        auto upd = tl.LastUpdatedTime();
        if (mi.playing && upd.time_since_epoch().count() > 0) {
          double ago = std::chrono::duration<double>(winrt::clock::now() - upd).count();
          if (ago > 0 && ago < 6 * 3600) mi.pos += ago * pb.PlaybackRate().GetDouble();
        }
        if (mi.dur <= 0) mi.pos = 0, mi.canSeek = false;
        mi.pos = std::clamp(mi.pos, 0.0, mi.dur);
      } catch (...) { mi.dur = mi.pos = 0; mi.canSeek = false; }
      mi.posAt = GetTickCount64();
      mi.source = s.SourceAppUserModelId().c_str();
      mi.app = DisplayName(mi.source);
      auto p = s.TryGetMediaPropertiesAsync().get();
      mi.title = p.Title().c_str();
      mi.artist = p.Artist().c_str();
      bool sameTrack;
      { std::lock_guard l(s_mx); sameTrack = s_info.has && s_info.title == mi.title && s_info.artist == mi.artist; if (sameTrack) mi.art = s_info.art; }
      if (!sameTrack) {  // artwork costs a stream read, so fetch it once per track
        if (auto th = p.Thumbnail()) {
          auto st = th.OpenReadAsync().get();
          uint32_t n = (uint32_t)std::min<uint64_t>(st.Size(), 8u << 20);
          wss::DataReader rd(st);
          rd.LoadAsync(n).get();
          mi.art.resize(n);
          rd.ReadBytes(mi.art);
        }
      }
    }
    // Every app with a session, for Playing From. One row per app: a browser can hold a session per tab, and the
    // pick is by app, so the row shows the tab that's playing.
    if (s_mgr) for (auto s : s_mgr.GetSessions()) {
      MediaSource m;
      m.id = s.SourceAppUserModelId().c_str();
      try {
        m.playing = s.GetPlaybackInfo().PlaybackStatus() == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
        m.title = s.TryGetMediaPropertiesAsync().get().Title().c_str();
      } catch (...) {}
      auto dup = std::find_if(src.begin(), src.end(), [&](const MediaSource& o) { return o.id == m.id; });
      if (dup != src.end()) { if (m.playing && !dup->playing) { dup->playing = true; dup->title = m.title; } continue; }
      m.app = DisplayName(m.id);
      src.push_back(std::move(m));
    }
  } catch (...) {
    // No media service, or the session went away mid-query: show Not Playing.
  }
  std::lock_guard l(s_mx);
  bool changed = mi.known != s_info.known || mi.has != s_info.has || mi.playing != s_info.playing || mi.canPrev != s_info.canPrev ||
                 mi.canNext != s_info.canNext || mi.title != s_info.title || mi.artist != s_info.artist || mi.app != s_info.app ||
                 mi.source != s_info.source || mi.art.size() != s_info.art.size() || src.size() != s_sources.size();
  for (size_t i = 0; !changed && i < src.size(); i++)
    changed = src[i].id != s_sources[i].id || src[i].title != s_sources[i].title || src[i].playing != s_sources[i].playing;
  // Readers extrapolate the position themselves, so only a jump (a seek, a stalled stream) counts as a change.
  changed = changed || std::abs(mi.dur - s_info.dur) > 0.5 || mi.canSeek != s_info.canSeek ||
            std::abs(mi.pos - MediaPosition(s_info)) > 1.5;
  if (changed) { s_info = std::move(mi); s_sources = std::move(src); ++s_gen; }
}

double MediaPosition(const MediaInfo& m) {
  double p = m.pos;
  if (m.playing && m.posAt) p += (GetTickCount64() - m.posAt) / 1000.0;
  return std::clamp(p, 0.0, m.dur);
}

MediaInfo MediaState() { std::lock_guard l(s_mx); return s_info; }
std::vector<MediaSource> MediaSources() { std::lock_guard l(s_mx); return s_sources; }
unsigned MediaGeneration() { return s_gen; }

void MediaRefresh() {
  if (s_busy.exchange(true)) return;
  std::thread([] {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    Query();
    s_busy = false;
    winrt::uninit_apartment();
  }).detach();
}

void MediaPick(const std::wstring& id) {
  { std::lock_guard l(s_mx); s_pick = id; }
  std::thread([] {  // not MediaRefresh(): one already running would read the old pick and skip this query
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    Query();
    ++s_gen;
    winrt::uninit_apartment();
  }).detach();
}

void MediaSeek(double sec) {
  std::thread([sec] {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    try {
      if (auto s = Session()) {
        auto start = s.GetTimelineProperties().StartTime();
        s.TryChangePlaybackPositionAsync((start + std::chrono::duration_cast<winrt::Windows::Foundation::TimeSpan>(
                                                      std::chrono::duration<double>(std::max(0.0, sec)))).count()).get();
      }
    } catch (...) {}
    Sleep(250);
    Query();
    ++s_gen;
    winrt::uninit_apartment();
  }).detach();
}

void MediaCommand(int cmd) {
  std::thread([cmd] {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    bool done = false;
    try {
      if (auto s = Session()) {
        done = cmd == 0 ? s.TrySkipPreviousAsync().get() : cmd == 2 ? s.TrySkipNextAsync().get() : s.TryTogglePlayPauseAsync().get();
      }
    } catch (...) {}
    if (!done) {  // no session (nothing has played yet): the media key lets Windows wake the last player
      WORD vk = cmd == 0 ? VK_MEDIA_PREV_TRACK : cmd == 2 ? VK_MEDIA_NEXT_TRACK : VK_MEDIA_PLAY_PAUSE;
      INPUT in[2] = {{INPUT_KEYBOARD}, {INPUT_KEYBOARD}};
      in[0].ki.wVk = in[1].ki.wVk = vk;
      in[1].ki.dwFlags = KEYEVENTF_KEYUP;
      SendInput(2, in, sizeof(INPUT));
    }
    Sleep(250);  // let the player update its state before reading it back
    Query();
    ++s_gen;  // Control Center flipped play/pause ahead of time; make it re-read even if nothing changed
    winrt::uninit_apartment();
  }).detach();
}
