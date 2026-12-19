// Focus (Windows Do Not Disturb) and Bluetooth behind Control Center's tiles and the Bluetooth menu.
// Everything that blocks (out-of-process COM, WinRT async calls) runs on short-lived worker threads.
#include "common.h"
#include <atomic>
#include <mutex>
#include <thread>
#include <set>
#include <mmdeviceapi.h>
#include <devicetopology.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Devices.Radios.h>
#include <winrt/Windows.Devices.Bluetooth.h>
#include <winrt/Windows.Devices.Enumeration.h>

// ---------- Focus = Windows Do Not Disturb ----------
// Windows 11's Do Not Disturb is the "PriorityOnly" Quiet Hours profile. Settings and Quick Settings switch it through
// this COM server in the notification service; it has no SDK header. Checked on Windows 11 build 26200.
static const CLSID kQuietHoursSettings = {0xf53321fa, 0x34f8, 0x4b7f, {0xb9, 0xa3, 0x36, 0x18, 0x77, 0xcb, 0x94, 0xcf}};
struct __declspec(uuid("6bff4732-81ec-4ffb-ae67-b6c1bc29631f")) IQuietHoursSettings : IUnknown {
  virtual HRESULT STDMETHODCALLTYPE get_UserSelectedProfile(LPWSTR* id) = 0;
  virtual HRESULT STDMETHODCALLTYPE put_UserSelectedProfile(LPCWSTR id) = 0;
};
// Every profile change is also published on this WNF state (0 = off), which is cheap enough to poll.
static const ULONG64 kWnfQuietHoursProfile = 0x0D83063EA3BF1C75ull;
using NtQueryWnf = LONG(NTAPI*)(const ULONG64*, const void*, const void*, ULONG*, void*, ULONG*);

bool FocusOn() {
  static auto q = (NtQueryWnf)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryWnfStateData");
  ULONG stamp = 0, sz = sizeof(DWORD);
  DWORD profile = 0;
  return q && q(&kWnfQuietHoursProfile, nullptr, nullptr, &stamp, &profile, &sz) >= 0 && sz >= sizeof(DWORD) && profile != 0;
}

void FocusSet(bool on) {
  std::thread([on] {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool ok = false;
    {
      Com<IQuietHoursSettings> qh;
      if (SUCCEEDED(CoCreateInstance(kQuietHoursSettings, nullptr, CLSCTX_LOCAL_SERVER, __uuidof(IQuietHoursSettings), (void**)&qh)))
        ok = SUCCEEDED(qh->put_UserSelectedProfile(on ? L"Microsoft.QuietHoursProfile.PriorityOnly" : L"Microsoft.QuietHoursProfile.Unrestricted"));
    }
    CoUninitialize();
    if (!ok) Launch(L"ms-settings:notifications");  // e.g. Windows 10, where Focus Assist has no such server
  }).detach();
}

// ---------- Bluetooth ----------
// Leaked on purpose: the Bluetooth queries below run on detached threads that can outlive main(); a destroyed
// mutex/BtState during CRT static destruction is an AV on quit (same teardown-race class as notify.cpp).
static auto& s_btMu = *new std::mutex;
static auto& s_bt = *new BtState;
static std::atomic<unsigned> s_btGen{0};
static std::atomic<bool> s_btBusy{false}, s_btAgain{false};

static std::wstring GuidText(const GUID& g) {
  wchar_t b[40] = L"";
  StringFromGUID2(g, b, 40);
  return b;
}

// Bluetooth audio endpoints sit on a KS filter that accepts one-shot connect/disconnect requests (KSPROPSETID_BtAudio).
// Declared here because ks.h/ksproxy.h drag in DirectShow headers.
static const GUID kKsPropSetBtAudio = {0x7fa06c40, 0xb8f6, 0x4c7e, {0x85, 0x56, 0xe8, 0xc3, 0x3a, 0x12, 0xe5, 0x4d}};
struct KsProp { GUID set; ULONG id, flags; };
struct __declspec(uuid("28F54685-06FD-11D2-B27A-00A0C9223196")) IKsCtl : IUnknown {
  virtual HRESULT STDMETHODCALLTYPE KsProperty(KsProp* p, ULONG pLen, void* data, ULONG dataLen, ULONG* ret) = 0;
};
static const PROPERTYKEY kPkeyContainerId = {{0x8c7ed206, 0x3f8a, 0x4827, {0xb3, 0xab, 0xae, 0x9e, 0x1f, 0xae, 0xfc, 0x6c}}, 2};

// Calls fn(containerId, ksFilter) once per KS filter behind an audio endpoint. Needs COM on the calling thread.
template <class F> static void ForEachAudioFilter(F fn) {
  Com<IMMDeviceEnumerator> en;
  if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) return;
  Com<IMMDeviceCollection> col;
  if (FAILED(en->EnumAudioEndpoints(eAll, DEVICE_STATE_ACTIVE | DEVICE_STATE_UNPLUGGED, &col))) return;
  UINT n = 0; col->GetCount(&n);
  std::set<std::wstring> seen;
  for (UINT i = 0; i < n; i++) {
    Com<IMMDevice> dev; Com<IPropertyStore> ps;
    if (FAILED(col->Item(i, &dev)) || FAILED(dev->OpenPropertyStore(STGM_READ, &ps))) continue;
    PROPVARIANT v; PropVariantInit(&v);
    std::wstring container;
    if (SUCCEEDED(ps->GetValue(kPkeyContainerId, &v)) && v.vt == VT_CLSID && v.puuid) container = GuidText(*v.puuid);
    PropVariantClear(&v);
    Com<IDeviceTopology> topo; Com<IConnector> c, to; Com<IPart> part; Com<IDeviceTopology> ftopo;
    if (container.empty() || FAILED(dev->Activate(__uuidof(IDeviceTopology), CLSCTX_ALL, nullptr, (void**)&topo)) ||
        FAILED(topo->GetConnector(0, &c)) || FAILED(c->GetConnectedTo(&to)) ||
        FAILED(to->QueryInterface(__uuidof(IPart), (void**)&part)) || FAILED(part->GetTopologyObject(&ftopo))) continue;
    LPWSTR fid = nullptr;
    if (FAILED(ftopo->GetDeviceId(&fid))) continue;
    std::wstring id = fid;
    CoTaskMemFree(fid);
    if (!seen.insert(id).second) continue;
    Com<IMMDevice> filter;
    if (SUCCEEDED(en->GetDevice(id.c_str(), &filter))) fn(container, filter.p);
  }
}

// Battery as Settings > Bluetooth shows it: Windows stores it on the device nodes of the container (the Hands-Free
// node for headsets, the BTHLE node for mice and keyboards). About 20 ms per query. Windows keeps the last value
// after a device disconnects, so callers only ask for connected devices. GATT reads would wake the device and take
// ~8 s to time out when it's out of range.
// The same query also reads the hardware IDs: Apple accessories carry VID&0001004C (Bluetooth SIG id) or
// VID&000205AC (USB id) plus a product id, which tells AirPods models apart when they've been renamed.
static int ContainerBattery(const std::wstring& container, int* applePid) {
  using namespace winrt::Windows::Devices::Enumeration;
  static const wchar_t* kBattery = L"{104EA319-6EE2-4701-BD47-8DDBF425BBE5} 2";
  int best = -1;
  try {
    auto props = winrt::single_threaded_vector<winrt::hstring>({kBattery, L"System.Devices.HardwareIds"});
    auto aqs = L"System.Devices.ContainerId:=\"" + container + L"\"";
    for (auto n : DeviceInformation::FindAllAsync(aqs, props, DeviceInformationKind::Device).get()) {
      if (auto v = n.Properties().TryLookup(kBattery)) {
        int b = winrt::unbox_value_or<uint8_t>(v, 255);
        if (b <= 100 && b > best) best = b;
      }
      auto h = n.Properties().TryLookup(L"System.Devices.HardwareIds");
      auto pv = h ? h.try_as<winrt::Windows::Foundation::IPropertyValue>() : nullptr;
      if (!applePid || *applePid || !pv || pv.Type() != winrt::Windows::Foundation::PropertyType::StringArray) continue;
      winrt::com_array<winrt::hstring> ids;
      pv.GetStringArray(ids);
      for (auto& id : ids) {
        std::wstring s = id.c_str();
        for (auto& ch : s) ch = towupper(ch);
        size_t v = s.find(L"VID&0001004C_PID&");
        if (v == std::wstring::npos) v = s.find(L"VID&000205AC_PID&");
        if (v != std::wstring::npos) { *applePid = (int)wcstol(s.c_str() + v + 17, nullptr, 16); if (*applePid) break; }
      }
    }
  } catch (...) {}
  return best;
}

// Order: Apple models by name or product id (Windows reports AirPods as plain headphones), then the Class of Device or
// LE Appearance Windows read from the device, then words in the name, then whether it plays audio.
BtKind BtClassify(const std::wstring& name, int codMajor, int codMinor, int leAppearance, int applePid, bool audio) {
  std::wstring n = name;
  for (auto& ch : n) ch = towlower(ch);
  auto has = [&](const wchar_t* s) { return n.find(s) != std::wstring::npos; };
  // Apple Bluetooth product ids from public device lists; names are checked first, so these only matter after a rename.
  switch (applePid) {
    case 0x200A: case 0x201F: return BtKind::AirPodsMax;
    case 0x200E: case 0x2014: case 0x2024: return BtKind::AirPodsPro;
    case 0x2002: case 0x200F: case 0x2013: case 0x2019: case 0x201B: return BtKind::AirPods;
    case 0x030E: case 0x0265: return BtKind::Trackpad;
  }
  if (has(L"airpods")) return has(L"max") ? BtKind::AirPodsMax : has(L"pro") ? BtKind::AirPodsPro : BtKind::AirPods;
  if (has(L"trackpad")) return BtKind::Trackpad;
  if (has(L"iphone")) return BtKind::Phone;
  if (has(L"ipad")) return BtKind::Tablet;
  if (has(L"apple watch")) return BtKind::Watch;
  if (codMajor == 5) {  // Peripheral: bits 4-5 of the minor say keyboard/pointer, bits 0-3 the device type
    int t = codMinor & 0x0F;
    if (t == 1 || t == 2) return BtKind::Gamepad;
    if (t == 5) return BtKind::Pen;
    if ((codMinor & 0x30) == 0x20) return BtKind::Mouse;
    if (codMinor & 0x10) return BtKind::Keyboard;
  } else if (codMajor == 4) {  // Audio/Video
    switch (codMinor) {
      case 4: return BtKind::Microphone;
      case 5: case 7: case 10: return BtKind::Speaker;
      case 1: case 2: case 6: return has(L"buds") ? BtKind::Earbuds : BtKind::Headphones;
    }
  } else if (codMajor == 2) return BtKind::Phone;
  else if (codMajor == 7 && codMinor == 1) return BtKind::Watch;
  else if (codMajor == 1) return codMinor == 7 ? BtKind::Tablet : BtKind::Computer;
  if (leAppearance > 0) {
    int cat = leAppearance >> 6, sub = leAppearance & 0x3F;
    if (cat == 15) {  // HID
      if (sub == 1) return BtKind::Keyboard;
      if (sub == 2) return BtKind::Mouse;
      if (sub == 3 || sub == 4) return BtKind::Gamepad;
      if (sub == 7) return BtKind::Pen;
      if (sub == 9) return BtKind::Trackpad;
    }
    if (cat == 1) return BtKind::Phone;
    if (cat == 2) return BtKind::Computer;
    if (cat == 3) return BtKind::Watch;
    if (cat == 33) return BtKind::Speaker;
    if (cat == 34 && sub == 1) return BtKind::Microphone;
    if (cat == 37) return sub == 1 ? BtKind::Earbuds : BtKind::Headphones;
  }
  if (has(L"keyboard") || has(L"keys")) return BtKind::Keyboard;
  if (has(L"mouse") || has(L"trackball")) return BtKind::Mouse;
  if (has(L"controller") || has(L"gamepad")) return BtKind::Gamepad;
  if (has(L"stylus") || has(L" pen")) return BtKind::Pen;
  if (has(L"microphone") || has(L" mic") || n.rfind(L"mic ", 0) == 0) return BtKind::Microphone;
  if (has(L"speaker") || has(L"soundbar") || has(L"homepod")) return BtKind::Speaker;
  if (has(L"buds")) return BtKind::Earbuds;
  if (has(L"phone") && !has(L"headphone") && !has(L"earphone")) return BtKind::Phone;
  if (has(L"watch")) return BtKind::Watch;
  if (audio || has(L"headphone") || has(L"headset")) return BtKind::Headphones;
  return BtKind::Other;
}

static BtState QueryBluetooth() {
  using namespace winrt::Windows::Devices;
  BtState st;
  st.known = true;
  try {
    for (auto r : Radios::Radio::GetRadiosAsync().get())
      if (r.Kind() == Radios::RadioKind::Bluetooth) { st.hw = true; st.on |= r.State() == Radios::RadioState::On; }
  } catch (...) {}
  if (!st.hw || !st.on) return st;
  // Windows' own selectors disable the inquiry scan (a hand-written AQS without that clause hung for 30+ s).
  // The LE one also returns cached unpaired devices, so filter on IsPaired. A dual-mode headset shows up once per
  // protocol and an LE device once per random address, so merge by container and by name.
  winrt::hstring selectors[2] = {Bluetooth::BluetoothDevice::GetDeviceSelectorFromPairingState(true),
                                 Bluetooth::BluetoothLEDevice::GetDeviceSelectorFromPairingState(true)};
  struct Hints { int major = -1, minor = -1, appearance = -1, applePid = 0; };  // parallel to st.devices, for BtClassify
  std::vector<Hints> hints;
  auto intProp = [](const winrt::Windows::Foundation::Collections::IMapView<winrt::hstring, winrt::Windows::Foundation::IInspectable>& p,
                    const wchar_t* key) -> int {
    auto v = p.TryLookup(key);
    auto pv = v ? v.try_as<winrt::Windows::Foundation::IPropertyValue>() : nullptr;
    if (!pv) return -1;
    switch (pv.Type()) {
      case winrt::Windows::Foundation::PropertyType::UInt32: return (int)pv.GetUInt32();
      case winrt::Windows::Foundation::PropertyType::UInt16: return pv.GetUInt16();
      case winrt::Windows::Foundation::PropertyType::UInt8: return pv.GetUInt8();
      case winrt::Windows::Foundation::PropertyType::Int32: return pv.GetInt32();
      default: return -1;
    }
  };
  for (auto& sel : selectors) try {
    auto props = winrt::single_threaded_vector<winrt::hstring>(
        {L"System.Devices.Aep.IsConnected", L"System.Devices.Aep.ContainerId", L"System.Devices.Aep.IsPaired",
         L"System.Devices.Aep.Bluetooth.Cod.Major", L"System.Devices.Aep.Bluetooth.Cod.Minor", L"System.Devices.Aep.Bluetooth.Le.Appearance"});
    for (auto d : Enumeration::DeviceInformation::FindAllAsync(sel, props).get()) {
      BtDevice b;
      b.name = d.Name();
      while (!b.name.empty() && b.name.back() == L' ') b.name.pop_back();
      if (b.name.empty()) continue;
      auto p = d.Properties();
      auto paired = p.TryLookup(L"System.Devices.Aep.IsPaired");
      if (paired && !winrt::unbox_value_or<bool>(paired, false)) continue;
      if (auto v = p.TryLookup(L"System.Devices.Aep.IsConnected")) b.connected = winrt::unbox_value_or<bool>(v, false);
      if (auto v = p.TryLookup(L"System.Devices.Aep.ContainerId")) {
        auto g = winrt::unbox_value_or<winrt::guid>(v, winrt::guid{});
        b.container = GuidText(reinterpret_cast<const GUID&>(g));
      }
      // Per entry, before merging: an LE device merged by name has one container per old random address,
      // and only the connected one has a current battery.
      Hints hn{intProp(p, L"System.Devices.Aep.Bluetooth.Cod.Major"), intProp(p, L"System.Devices.Aep.Bluetooth.Cod.Minor"),
               intProp(p, L"System.Devices.Aep.Bluetooth.Le.Appearance")};
      if (b.connected && !b.container.empty()) b.battery = ContainerBattery(b.container, &hn.applePid);
      auto same = std::find_if(st.devices.begin(), st.devices.end(), [&](const BtDevice& o) {
        return o.name == b.name || (!b.container.empty() && o.container == b.container);
      });
      if (same == st.devices.end()) { st.devices.push_back(b); hints.push_back(hn); }
      else {  // container holds every merged container id, so audio matching and connecting see all of them
        same->connected |= b.connected;
        if (b.battery >= 0) same->battery = b.battery;
        if (!b.container.empty() && same->container.find(b.container) == std::wstring::npos) same->container += b.container;
        auto& h = hints[same - st.devices.begin()];
        if (h.major < 0) { h.major = hn.major; h.minor = hn.minor; }
        if (h.appearance < 0) h.appearance = hn.appearance;
        if (!h.applePid) h.applePid = hn.applePid;
      }
    }
  } catch (...) {}
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);  // already initialised by winrt; balances the call below
  ForEachAudioFilter([&](const std::wstring& container, IMMDevice*) {
    for (auto& d : st.devices) if (d.container.find(container) != std::wstring::npos) d.audio = true;
  });
  CoUninitialize();
  for (size_t i = 0; i < st.devices.size(); i++) {
    auto& d = st.devices[i];
    d.kind = BtClassify(d.name, hints[i].major, hints[i].minor, hints[i].appearance, hints[i].applePid, d.audio);
  }
  std::stable_sort(st.devices.begin(), st.devices.end(), [](const BtDevice& a, const BtDevice& b) {
    return a.connected != b.connected ? a.connected : _wcsicmp(a.name.c_str(), b.name.c_str()) < 0;
  });
  return st;
}

static bool SameState(const BtState& a, const BtState& b) {
  if (a.known != b.known || a.hw != b.hw || a.on != b.on || a.devices.size() != b.devices.size()) return false;
  for (size_t i = 0; i < a.devices.size(); i++) {
    auto &x = a.devices[i], &y = b.devices[i];
    if (x.name != y.name || x.container != y.container || x.connected != y.connected || x.audio != y.audio || x.battery != y.battery || x.kind != y.kind) return false;
  }
  return true;
}

BtState BluetoothState() { std::lock_guard<std::mutex> l(s_btMu); return s_bt; }
unsigned BluetoothGeneration() { return s_btGen; }

void BluetoothRefresh() {
  if (s_btBusy.exchange(true)) { s_btAgain = true; return; }
  std::thread([] {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    do {
      s_btAgain = false;
      BtState st = QueryBluetooth();
      std::lock_guard<std::mutex> l(s_btMu);
      if (!SameState(st, s_bt)) { s_bt = std::move(st); s_btGen++; }
    } while (s_btAgain);
    winrt::uninit_apartment();
    s_btBusy = false;
  }).detach();
}

void BluetoothSetRadio(bool on) {
  std::thread([on] {
    try {
      winrt::init_apartment(winrt::apartment_type::multi_threaded);
      using namespace winrt::Windows::Devices::Radios;
      if (Radio::RequestAccessAsync().get() != RadioAccessStatus::Allowed) throw 0;
      for (auto r : Radio::GetRadiosAsync().get())
        if (r.Kind() == RadioKind::Bluetooth) r.SetStateAsync(on ? RadioState::On : RadioState::Off).get();
    } catch (...) { Launch(L"ms-settings:bluetooth"); }
    BluetoothRefresh();
  }).detach();
}

void BluetoothConnect(const std::wstring& container, bool connect) {
  std::thread([container, connect] {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ForEachAudioFilter([&](const std::wstring& c, IMMDevice* filter) {
      if (container.find(c) == std::wstring::npos) return;
      Com<IKsCtl> ks;
      if (FAILED(filter->Activate(__uuidof(IKsCtl), CLSCTX_ALL, nullptr, (void**)&ks))) return;
      KsProp p{kKsPropSetBtAudio, connect ? 0u : 1u, 1 /* KSPROPERTY_TYPE_GET */};  // ONESHOT_RECONNECT / ONESHOT_DISCONNECT
      ULONG ret = 0;
      ks->KsProperty(&p, sizeof(p), nullptr, 0, &ret);
    });
    CoUninitialize();
    for (int i = 0; i < 4; i++) { Sleep(1500); BluetoothRefresh(); }  // the link takes a few seconds to come up or drop
  }).detach();
}
