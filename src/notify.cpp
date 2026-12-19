// Windows notifications for Notification Center and the banners (see common.h), read with UserNotificationListener on
// a worker thread in the MTA: blocking on WinRT async calls is not allowed on the UI thread's STA. Changes reach the
// shell through UiNotificationsChanged, which posts to the main window.
// Windows grants the listener only when "Notification access" is on in Settings > Privacy & security > Notifications,
// and a Group Policy (AppPrivacy\LetAppsAccessNotifications = 2) denies it outright; NotificationsBlockedReason tells
// the two apart. The NotificationChanged event may be refused to an exe without package identity, so the list is
// also polled.
#include "common.h"
#include <algorithm>
#include <atomic>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <appmodel.h>
#include <shellapi.h>
#include <initguid.h>  // defines PKEY_AppUserModel_ID here (selectany)
#include <propkey.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.UI.Notifications.h>
#include <winrt/Windows.UI.Notifications.Management.h>

using namespace winrt::Windows::UI::Notifications;
using namespace winrt::Windows::UI::Notifications::Management;
namespace wf = winrt::Windows::Foundation;
namespace wss = winrt::Windows::Storage::Streams;

// Leaked on purpose: NotifyStop detaches the worker when a WinRT call is stuck, and the thread can outlive main()
// and touch these during CRT static destruction (AV in Logo() at process exit). Leaking them makes teardown harmless.
static auto& s_mx = *new std::mutex;
static auto& s_list = *new std::vector<Notif>;              // newest first
static auto& s_logos = *new std::map<std::wstring, std::vector<unsigned char>>;  // by AUMID, worker thread only
static auto& s_jobs = *new std::deque<std::function<void(UserNotificationListener&)>>;
static std::atomic<unsigned> s_gen{0};
static std::atomic<bool> s_available{false}, s_running{false};
static std::atomic<int> s_reason{0};
static std::atomic<bool> s_dirty{false};
static HANDLE s_wake = nullptr;
static std::thread s_thread;

// Denied by Settings or by Group Policy? The policy value 2 is Force Deny unless LarpOS is on its allow list, which
// takes package family names, so an unpackaged exe can't be listed.
static int DeniedReason() {
  DWORD v = 0, cb = sizeof(v);
  if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Windows\\AppPrivacy", L"LetAppsAccessNotifications",
                   RRF_RT_REG_DWORD, nullptr, &v, &cb) == ERROR_SUCCESS && v == 2)
    return 2;
  return 1;
}

static std::vector<unsigned char> Logo(const winrt::Windows::UI::Notifications::UserNotification& n, const std::wstring& aumid) {
  if (auto it = s_logos.find(aumid); it != s_logos.end()) return it->second;
  std::vector<unsigned char> bytes;
  try {
    auto info = n.AppInfo();
    if (!info) return s_logos[aumid] = bytes;  // stale toast from a removed app: no AppInfo to read
    auto ref = info.DisplayInfo().GetLogo(wf::Size{64, 64});
    if (!ref) return s_logos[aumid] = bytes;   // app without a logo
    auto st = ref.OpenReadAsync().get();
    if (!st) return s_logos[aumid] = bytes;
    auto size = (uint32_t)std::min<uint64_t>(st.Size(), 4u << 20);
    if (!size) return s_logos[aumid] = bytes;
    wss::Buffer buf(size);
    auto got = st.ReadAsync(buf, size, wss::InputStreamOptions::None).get();
    if (got && got.Length()) bytes.assign(got.data(), got.data() + got.Length());
  } catch (...) {}
  return s_logos[aumid] = bytes;
}

static std::wstring Joined(std::wstring a, const std::wstring& b) { return a.empty() ? b : a + L"\n" + b; }

// Re-reads Windows' list; returns the newest id that wasn't there before (0 for none).
static unsigned Reload(UserNotificationListener& l) {
  std::vector<Notif> list;
  for (auto const& n : l.GetNotificationsAsync(NotificationKinds::Toast).get()) {
    Notif x;
    x.id = n.Id();
    try {
      auto info = n.AppInfo();
      if (info) {
        x.aumid = info.AppUserModelId();
        x.app = info.DisplayInfo().DisplayName();
      }
    } catch (...) {}
    try {
      auto b = n.Notification().Visual().GetBinding(KnownNotificationBindings::ToastGeneric());
      if (b) {
        bool first = true;
        for (auto const& t : b.GetTextElements()) {
          std::wstring s{t.Text()};
          if (first) x.title = s; else x.body = Joined(x.body, s);
          first = false;
        }
      }
    } catch (...) {}
    auto dt = n.CreationTime();  // 100 ns ticks since 1601, the same base as FILETIME
    ULARGE_INTEGER u; u.QuadPart = (ULONGLONG)dt.time_since_epoch().count();
    x.time.dwLowDateTime = u.LowPart; x.time.dwHighDateTime = u.HighPart;
    x.icon = Logo(n, x.aumid);
    list.push_back(std::move(x));
  }
  auto key = [](const Notif& n) { ULARGE_INTEGER u{n.time.dwLowDateTime, n.time.dwHighDateTime}; return u.QuadPart; };
  std::stable_sort(list.begin(), list.end(), [&](const Notif& a, const Notif& b) { return key(a) > key(b); });
  unsigned arrived = 0;
  bool changed;
  {
    std::lock_guard lk(s_mx);
    std::set<unsigned> old;
    for (auto& n : s_list) old.insert(n.id);
    for (auto& n : list) if (!old.count(n.id)) { arrived = n.id; break; }  // list is newest first
    changed = list.size() != s_list.size() || arrived;
    if (!changed)
      for (size_t i = 0; i < list.size(); i++) if (list[i].id != s_list[i].id) { changed = true; break; }
    if (changed) s_list = std::move(list);
  }
  if (changed) { s_gen++; UiNotificationsChanged(arrived); }
  return arrived;
}

static void Worker() {
  winrt::init_apartment(winrt::apartment_type::multi_threaded);
  UserNotificationListener l{nullptr};
  winrt::event_token tok{};
  bool subscribed = false;
  bool firstPass = true;
  while (s_running) {
    DWORD wait = 2000;  // poll interval while access is granted
    try {
      if (!l) l = UserNotificationListener::Current();
      auto st = l.GetAccessStatus();
      if (st == UserNotificationListenerAccessStatus::Unspecified) st = l.RequestAccessAsync().get();
      bool ok = st == UserNotificationListenerAccessStatus::Allowed;
      if (ok != s_available.exchange(ok)) {
        s_reason = ok ? 0 : DeniedReason();
        if (!ok) { { std::lock_guard lk(s_mx); s_list.clear(); } s_gen++; }
        UiNotificationsChanged(0);
      } else if (!ok && firstPass) {
        s_reason = DeniedReason();
        UiNotificationsChanged(0);
      }
      firstPass = false;
      if (ok) {
        if (!subscribed) {
          subscribed = true;  // try once; without package identity Windows may refuse it, and polling covers that
          try {
            tok = l.NotificationChanged([](auto&&, auto&&) { s_dirty = true; if (s_wake) SetEvent(s_wake); });
            wait = 10000;
          } catch (...) { tok = {}; }
        } else if (tok.value) wait = 10000;
        for (;;) {  // commands from the UI thread
          std::function<void(UserNotificationListener&)> job;
          { std::lock_guard lk(s_mx); if (s_jobs.empty()) break; job = std::move(s_jobs.front()); s_jobs.pop_front(); }
          try { job(l); } catch (...) {}
          s_dirty = true;
        }
        s_dirty = false;
        Reload(l);
      } else {
        wait = 30000;  // Settings can turn access on while LarpOS runs; the policy can't, but checking is cheap
        std::lock_guard lk(s_mx);
        s_jobs.clear();
      }
    } catch (...) {
      if (s_reason != 3) { s_reason = 3; UiNotificationsChanged(0); }
      s_available = false;
      wait = 30000;
    }
    WaitForSingleObject(s_wake, wait);
  }
  if (l && tok.value) try { l.NotificationChanged(tok); } catch (...) {}
}

static void Post(std::function<void(UserNotificationListener&)> job) {
  if (!s_running || !s_available) return;
  { std::lock_guard lk(s_mx); s_jobs.push_back(std::move(job)); }
  SetEvent(s_wake);
}

void NotifyStart() {
  if (s_running) return;
  s_running = true;
  if (!s_wake) s_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  s_thread = std::thread(Worker);
}
void NotifyStop() {
  if (!s_running) return;
  s_running = false;
  SetEvent(s_wake);
  // A WinRT call stuck in Windows' notification service must not hold up quitting.
  if (s_thread.joinable()) {
    HANDLE h = s_thread.native_handle();
    if (WaitForSingleObject(h, 1500) == WAIT_OBJECT_0) s_thread.join(); else s_thread.detach();
  }
}
bool NotificationsAvailable() { return s_available; }
int NotificationsBlockedReason() { return s_available ? 0 : s_reason.load(); }
std::vector<Notif> Notifications() { std::lock_guard lk(s_mx); return s_list; }
unsigned NotificationsGeneration() { return s_gen; }

void NotificationDismiss(unsigned id) {
  {
    std::lock_guard lk(s_mx);  // drop it from the snapshot now so the UI doesn't wait for the worker
    auto n = s_list.size();
    s_list.erase(std::remove_if(s_list.begin(), s_list.end(), [&](const Notif& x) { return x.id == id; }), s_list.end());
    if (s_list.size() != n) s_gen++;
  }
  Post([id](UserNotificationListener& l) { l.RemoveNotification(id); });
}

void NotificationsClear(const std::wstring& aumid) {
  std::vector<unsigned> ids;
  {
    std::lock_guard lk(s_mx);
    for (auto& n : s_list) if (aumid.empty() || n.aumid == aumid) ids.push_back(n.id);
    s_list.erase(std::remove_if(s_list.begin(), s_list.end(), [&](const Notif& x) { return aumid.empty() || x.aumid == aumid; }), s_list.end());
    if (!ids.empty()) s_gen++;
  }
  if (aumid.empty()) Post([](UserNotificationListener& l) { l.ClearNotifications(); });
  else Post([ids](UserNotificationListener& l) { for (auto id : ids) l.RemoveNotification(id); });
}

// A visible top-level window whose app id is aumid: its explicit per-window id, or its package's id.
struct AumidFind { std::wstring aumid; HWND found = nullptr; };
static BOOL CALLBACK FindAumidWindow(HWND h, LPARAM lp) {
  auto* f = (AumidFind*)lp;
  if (!IsWindowVisible(h) || GetWindow(h, GW_OWNER)) return TRUE;
  std::wstring id;
  IPropertyStore* ps = nullptr;
  if (SUCCEEDED(SHGetPropertyStoreForWindow(h, IID_PPV_ARGS(&ps)))) {
    PROPVARIANT v; PropVariantInit(&v);
    if (SUCCEEDED(ps->GetValue(PKEY_AppUserModel_ID, &v)) && v.vt == VT_LPWSTR && v.pwszVal) id = v.pwszVal;
    PropVariantClear(&v);
    ps->Release();
  }
  if (id.empty()) {
    DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
    if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
      wchar_t buf[APPLICATION_USER_MODEL_ID_MAX_LENGTH]; UINT32 n = ARRAYSIZE(buf);
      if (GetApplicationUserModelId(p, &n, buf) == ERROR_SUCCESS) id = buf;
      CloseHandle(p);
    }
  }
  if (!id.empty() && !_wcsicmp(id.c_str(), f->aumid.c_str())) { f->found = h; return FALSE; }
  return TRUE;
}

void NotificationActivate(unsigned id) {
  std::wstring aumid;
  {
    std::lock_guard lk(s_mx);
    for (auto& n : s_list) if (n.id == id) { aumid = n.aumid; break; }
  }
  // The toast's own launch arguments aren't readable through the listener, so this opens the app, as a click on a
  // macOS notification from an app without a handler does.
  if (!aumid.empty()) {
    AumidFind f{aumid};
    EnumWindows(FindAumidWindow, (LPARAM)&f);
    if (f.found) {
      if (IsIconic(f.found)) ShowWindow(f.found, SW_RESTORE);
      SetForegroundWindow(f.found);
    } else {
      ShellExecuteW(nullptr, L"open", (L"shell:AppsFolder\\" + aumid).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
  }
  NotificationDismiss(id);
}
