// System display brightness and output volume behind Control Center's sliders.
// Brightness goes through WMI for the built-in panel and DDC/CI for external monitors. Both take tens of ms per call,
// so a worker thread applies only the newest requested level. A WMI event watcher keeps the cached level current,
// so the laptop's brightness keys (and Windows' own slider) move ours.
#include "common.h"
#include <atomic>
#include <mutex>
#include <thread>
#include <mmreg.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <initguid.h>  // defines PKEY_Device_FriendlyName here (selectany)
#include <functiondiscoverykeys_devpkey.h>
#include <wbemidl.h>
#include <physicalmonitorenumerationapi.h>
#include <highlevelmonitorconfigurationapi.h>
#pragma comment(lib, "wbemuuid.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "dxva2.lib")

// ---------- Volume (UI thread) ----------
static IAudioEndpointVolume* s_vol = nullptr;  // leaked on purpose: no COM teardown at process exit
static IMMDeviceEnumerator* s_enum = nullptr;
static std::atomic<bool> s_volStale{true};

// Re-resolve the endpoint when the default output changes (headphones, Bluetooth, docks), or the slider drives a dead device.
struct DefaultDeviceWatch : IMMNotificationClient {
  ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
  ULONG STDMETHODCALLTYPE Release() override { return 1; }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** pp) override {
    if (iid == __uuidof(IUnknown) || iid == __uuidof(IMMNotificationClient)) { *pp = this; return S_OK; }
    *pp = nullptr; return E_NOINTERFACE;
  }
  HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
    if (flow == eRender && role == eConsole) s_volStale = true;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { s_volStale = true; return S_OK; }
  HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { s_volStale = true; return S_OK; }
  HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }
};
static DefaultDeviceWatch s_devWatch;

static IAudioEndpointVolume* Endpoint() {
  if (s_vol && !s_volStale) return s_vol;
  if (!s_enum) {
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&s_enum)))) return nullptr;
    s_enum->RegisterEndpointNotificationCallback(&s_devWatch);
  }
  s_volStale = false;
  if (s_vol) { s_vol->Release(); s_vol = nullptr; }
  Com<IMMDevice> dev;
  if (SUCCEEDED(s_enum->GetDefaultAudioEndpoint(eRender, eConsole, &dev)))
    dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, (void**)&s_vol);
  return s_vol;
}

bool VolumeGet(float* level, bool* muted) {
  auto* v = Endpoint();
  if (!v) return false;
  BOOL m = FALSE;
  if (FAILED(v->GetMasterVolumeLevelScalar(level))) { s_volStale = true; return false; }
  v->GetMute(&m);
  *muted = m != FALSE;
  return true;
}

void VolumeSet(float level) {
  auto* v = Endpoint();
  if (!v) return;
  if (FAILED(v->SetMasterVolumeLevelScalar(level, nullptr))) { s_volStale = true; return; }
  if (level > 0) v->SetMute(FALSE, nullptr);  // like macOS: dragging the slider up unmutes
}

bool VolumeStep(int dir, float* level, bool* muted) {
  auto* v = Endpoint();
  if (!v || !VolumeGet(level, muted)) return false;
  if (dir == 0) {
    *muted = !*muted;
    if (FAILED(v->SetMute(*muted, nullptr))) { s_volStale = true; return false; }
    return true;
  }
  // macOS snaps to sixteen steps; a level set elsewhere between steps moves to the next step in that direction.
  float steps = *level * 16.f;
  int at = dir > 0 ? (int)floorf(steps + 0.01f) + 1 : (int)ceilf(steps - 0.01f) - 1;
  *level = std::clamp(at, 0, 16) / 16.f;
  if (FAILED(v->SetMasterVolumeLevelScalar(*level, nullptr))) { s_volStale = true; return false; }
  *muted = *level <= 0.f;
  v->SetMute(*muted, nullptr);  // up or down from mute unmutes, as on macOS; reaching zero shows muted
  return true;
}

// ---------- Sound output (UI thread) ----------
std::vector<AudioOutput> AudioOutputs() {
  std::vector<AudioOutput> out;
  if (!Endpoint() && !s_enum) return out;  // creates s_enum
  std::wstring def;
  Com<IMMDevice> d;
  if (SUCCEEDED(s_enum->GetDefaultAudioEndpoint(eRender, eConsole, &d))) {
    LPWSTR id = nullptr;
    if (SUCCEEDED(d->GetId(&id))) { def = id; CoTaskMemFree(id); }
  }
  Com<IMMDeviceCollection> all;
  UINT n = 0;
  if (FAILED(s_enum->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &all)) || FAILED(all->GetCount(&n))) return out;
  for (UINT i = 0; i < n; i++) {
    Com<IMMDevice> dev; Com<IPropertyStore> ps; LPWSTR id = nullptr;
    if (FAILED(all->Item(i, &dev)) || FAILED(dev->GetId(&id))) continue;
    AudioOutput o; o.id = id; CoTaskMemFree(id);
    o.isDefault = o.id == def;
    PROPVARIANT pv; PropVariantInit(&pv);
    if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &ps)) && SUCCEEDED(ps->GetValue(PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR)
      o.name = pv.pwszVal;
    PropVariantClear(&pv);
    if (o.name.empty()) o.name = L"Unknown device";
    out.push_back(std::move(o));
  }
  std::sort(out.begin(), out.end(), [](const AudioOutput& a, const AudioOutput& b) { return _wcsicmp(a.name.c_str(), b.name.c_str()) < 0; });
  return out;
}

// Windows has no public API for choosing the default playback device. IPolicyConfig is the interface its own sound
// flyout and Settings use (stable since Windows 7, checked on 26200); only SetDefaultEndpoint is called, so only its
// vtable slot has to be right. If an update breaks it, the call fails and Control Center opens Sound settings.
MIDL_INTERFACE("f8679f50-850a-41cf-9c72-430f290290c8") IPolicyConfig : IUnknown {
  virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, WAVEFORMATEX**) = 0;
  virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, WAVEFORMATEX**) = 0;
  virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, WAVEFORMATEX*, WAVEFORMATEX*) = 0;
  virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, PINT64, PINT64) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, PINT64) = 0;
  virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, void*) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, void*) = 0;
  virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR, ERole) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, INT) = 0;
};
static const CLSID CLSID_PolicyConfigClient = {0x870af99c, 0x171d, 0x4f9e, {0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9}};

bool AudioSetOutput(const std::wstring& id) {
  Com<IPolicyConfig> pc;
  if (FAILED(CoCreateInstance(CLSID_PolicyConfigClient, nullptr, CLSCTX_ALL, __uuidof(IPolicyConfig), (void**)&pc))) return false;
  bool ok = true;
  for (ERole r : {eConsole, eMultimedia, eCommunications}) ok &= SUCCEEDED(pc->SetDefaultEndpoint(id.c_str(), r));
  s_volStale = true;  // the Sound slider now drives the new device
  return ok;
}

// ---------- Brightness (worker threads) ----------
static std::atomic<int> s_bright{-1};       // last known level 0..100
static std::atomic<int> s_brightTarget{-1};  // newest level requested by the slider, -1 none
static std::atomic<int> s_brightSupport{0};  // 0 not known yet, 1 available, 2 no WMI panel and no DDC/CI monitor
static std::atomic<bool> s_brightReread{false};
static HANDLE s_brightWake = nullptr;

struct Bstr {
  BSTR b;
  explicit Bstr(const wchar_t* s) : b(SysAllocString(s)) {}
  ~Bstr() { SysFreeString(b); }
  operator BSTR() const { return b; }
};

static bool ConnectWmi(Com<IWbemServices>& svc) {
  Com<IWbemLocator> loc;
  if (FAILED(CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&loc)))) return false;
  if (FAILED(loc->ConnectServer(Bstr(L"ROOT\\WMI"), nullptr, nullptr, nullptr, 0, nullptr, nullptr, &svc))) return false;
  // The process never calls CoInitializeSecurity, so raise impersonation per proxy; WMI refuses the default "identify".
  CoSetProxyBlanket(svc, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr, RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);
  return true;
}

static int VariantInt(const VARIANT& v) {
  switch (v.vt) {
    case VT_UI1: return v.bVal;
    case VT_I4: return v.lVal;
    case VT_UI4: return (int)v.ulVal;
    case VT_I2: return v.iVal;
    default: return -1;
  }
}

static int WmiRead(IWbemServices* svc) {
  Com<IEnumWbemClassObject> en;
  if (FAILED(svc->ExecQuery(Bstr(L"WQL"), Bstr(L"SELECT CurrentBrightness FROM WmiMonitorBrightness WHERE Active=TRUE"),
                            WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr, &en))) return -1;
  CoSetProxyBlanket(en, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr, RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);
  Com<IWbemClassObject> obj; ULONG n = 0;
  if (en->Next(5000, 1, &obj, &n) != S_OK || !n) return -1;
  VARIANT v; VariantInit(&v);
  int r = SUCCEEDED(obj->Get(L"CurrentBrightness", 0, &v, nullptr, nullptr)) ? VariantInt(v) : -1;
  VariantClear(&v);
  return r;
}

struct WmiSetter {
  std::vector<std::wstring> paths;  // WmiMonitorBrightnessMethods instances of active panels
  Com<IWbemClassObject> inDef;
  bool Init(IWbemServices* svc) {
    Com<IEnumWbemClassObject> en;
    if (FAILED(svc->ExecQuery(Bstr(L"WQL"), Bstr(L"SELECT __PATH FROM WmiMonitorBrightnessMethods WHERE Active=TRUE"),
                              WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr, &en))) return false;
    CoSetProxyBlanket(en, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr, RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);
    for (;;) {
      Com<IWbemClassObject> obj; ULONG n = 0;
      if (en->Next(5000, 1, &obj, &n) != S_OK || !n) break;
      VARIANT p; VariantInit(&p);
      if (SUCCEEDED(obj->Get(L"__PATH", 0, &p, nullptr, nullptr)) && p.vt == VT_BSTR) paths.push_back(p.bstrVal);
      VariantClear(&p);
    }
    Com<IWbemClassObject> cls;
    if (paths.empty() || FAILED(svc->GetObject(Bstr(L"WmiMonitorBrightnessMethods"), 0, nullptr, &cls, nullptr))) return false;
    return SUCCEEDED(cls->GetMethod(L"WmiSetBrightness", 0, &inDef, nullptr)) && inDef;
  }
  void Set(IWbemServices* svc, int pct) {
    for (auto& path : paths) {
      Com<IWbemClassObject> in;
      if (FAILED(inDef->SpawnInstance(0, &in))) return;
      VARIANT t; VariantInit(&t); t.vt = VT_I4; t.lVal = 0;  // uint32 Timeout: 0 = keep this level
      VARIANT b; VariantInit(&b); b.vt = VT_UI1; b.bVal = (BYTE)pct;
      in->Put(L"Timeout", 0, &t, 0);
      in->Put(L"Brightness", 0, &b, 0);
      svc->ExecMethod(Bstr(path.c_str()), Bstr(L"WmiSetBrightness"), 0, nullptr, in, nullptr, nullptr);
    }
  }
};

// Calls fn for every DDC/CI-capable monitor with its brightness range. Internal panels fail GetMonitorBrightness and are skipped.
template <class F> static int ForEachDdcMonitor(F fn) {
  struct Ctx { F* fn; int count; } ctx{&fn, 0};
  EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR m, HDC, LPRECT, LPARAM lp) -> BOOL {
    auto* c = (Ctx*)lp;
    DWORD n = 0;
    if (!GetNumberOfPhysicalMonitorsFromHMONITOR(m, &n) || !n) return TRUE;
    std::vector<PHYSICAL_MONITOR> pm(n);
    if (!GetPhysicalMonitorsFromHMONITOR(m, n, pm.data())) return TRUE;
    MONITORINFOEXW mi{}; mi.cbSize = sizeof(mi); GetMonitorInfoW(m, &mi);
    for (auto& p : pm) {
      DWORD lo = 0, cur = 0, hi = 0;
      if (GetMonitorBrightness(p.hPhysicalMonitor, &lo, &cur, &hi) && hi > lo) { (*c->fn)(p.hPhysicalMonitor, lo, cur, hi, mi.szDevice); c->count++; }
    }
    DestroyPhysicalMonitors(n, pm.data());
    return TRUE;
  }, (LPARAM)&ctx);
  return ctx.count;
}

// The monitor's own name from its EDID ("HP E242"); dxva2 only reports "Generic PnP Monitor".
static std::wstring MonitorName(const wchar_t* gdiDevice) {
  UINT32 np = 0, nm = 0;
  if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) == ERROR_SUCCESS) {
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(np);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(nm);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths.data(), &nm, modes.data(), nullptr) == ERROR_SUCCESS) {
      for (UINT32 i = 0; i < np; i++) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME src{};
        src.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(src), paths[i].sourceInfo.adapterId, paths[i].sourceInfo.id};
        if (DisplayConfigGetDeviceInfo(&src.header) != ERROR_SUCCESS || wcscmp(src.viewGdiDeviceName, gdiDevice)) continue;
        DISPLAYCONFIG_TARGET_DEVICE_NAME tgt{};
        tgt.header = {DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME, sizeof(tgt), paths[i].targetInfo.adapterId, paths[i].targetInfo.id};
        if (DisplayConfigGetDeviceInfo(&tgt.header) == ERROR_SUCCESS && tgt.monitorFriendlyDeviceName[0]) return tgt.monitorFriendlyDeviceName;
      }
    }
  }
  return L"External Display";
}

// With a built-in panel, Control Center's Display slider drives only the panel and each DDC/CI monitor gets its
// own slider, as on macOS. Without one (desktop PCs), the single slider drives every DDC/CI monitor.
struct ExtDisplay { std::wstring device, name; int level = -1, target = -1; };
// Leaked on purpose (same rationale as s_vol above): SysControlsStart detaches both brightness threads and they
// can be touching these when CRT static destruction runs at process exit — a destroyed mutex/vector under a live
// thread is an AV on quit, exactly like the notify-worker teardown race.
static auto& s_extMu = *new std::mutex;
static auto& s_ext = *new std::vector<ExtDisplay>;
static std::atomic<unsigned> s_extGen{0};

static void BrightnessWorker() {
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  Com<IWbemServices> svc;
  WmiSetter wmi;
  bool hasWmi = ConnectWmi(svc) && wmi.Init(svc);
  int ddcLevel = -1;
  bool hasDdc = false;
  // DDC/CI monitors send no change events, and monitors come and go, so this runs again each time Control Center opens.
  auto scanDdc = [&] {
    ddcLevel = -1;
    std::vector<ExtDisplay> found;
    hasDdc = ForEachDdcMonitor([&](HANDLE, DWORD lo, DWORD cur, DWORD hi, const wchar_t* dev) {
      int pct = int((cur - lo) * 100 / (hi - lo));
      if (ddcLevel < 0) ddcLevel = pct;
      if (hasWmi) { ExtDisplay e; e.device = dev; e.name = MonitorName(dev); e.level = pct; found.push_back(e); }
    }) > 0;
    std::lock_guard<std::mutex> lk(s_extMu);
    bool same = found.size() == s_ext.size();
    for (size_t i = 0; same && i < found.size(); i++) same = found[i].device == s_ext[i].device && found[i].level == s_ext[i].level;
    if (!same) { s_ext = found; s_extGen++; }
  };
  scanDdc();
  int level = hasWmi ? WmiRead(svc) : ddcLevel;
  if (level >= 0) s_bright = level;
  s_brightSupport = hasWmi || hasDdc ? 1 : 2;
  for (;;) {
    WaitForSingleObject(s_brightWake, INFINITE);
    if (s_brightReread.exchange(false)) {
      scanDdc();
      if (!hasWmi && ddcLevel >= 0) s_bright = ddcLevel;
      s_brightSupport = hasWmi || hasDdc ? 1 : 2;
    }
    std::vector<std::pair<std::wstring, int>> extSet;
    {
      std::lock_guard<std::mutex> lk(s_extMu);
      for (auto& e : s_ext) if (e.target >= 0) { extSet.push_back({e.device, e.target}); e.level = e.target; e.target = -1; }
    }
    for (auto& [dev, pct] : extSet)
      ForEachDdcMonitor([&](HANDLE h, DWORD lo, DWORD, DWORD hi, const wchar_t* d) { if (dev == d) SetMonitorBrightness(h, lo + (hi - lo) * pct / 100); });
    int pct = s_brightTarget.exchange(-1);
    if (pct < 0) continue;
    if (hasWmi) wmi.Set(svc, pct);
    else if (hasDdc) ForEachDdcMonitor([&](HANDLE h, DWORD lo, DWORD, DWORD hi, const wchar_t*) { SetMonitorBrightness(h, lo + (hi - lo) * pct / 100); });
    s_bright = pct;  // the watcher overwrites this if the panel settled on a different level
  }
}

// Blocks on WmiMonitorBrightnessEvent, which fires for brightness keys, Windows' Quick Settings slider and ours.
static void BrightnessWatcher() {
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  Com<IWbemServices> svc;
  if (!ConnectWmi(svc)) return;
  Com<IEnumWbemClassObject> en;
  if (FAILED(svc->ExecNotificationQuery(Bstr(L"WQL"), Bstr(L"SELECT * FROM WmiMonitorBrightnessEvent"),
                                        WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr, &en))) return;
  CoSetProxyBlanket(en, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr, RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);
  for (;;) {
    Com<IWbemClassObject> ev; ULONG n = 0;
    HRESULT hr = en->Next(WBEM_INFINITE, 1, &ev, &n);
    if (FAILED(hr)) return;
    if (!n) continue;
    VARIANT v; VariantInit(&v);
    if (SUCCEEDED(ev->Get(L"Brightness", 0, &v, nullptr, nullptr))) {
      int b = VariantInt(v);
      if (b >= 0) { s_bright = b; UiBrightnessChanged(b); }  // brightness keys, Quick Settings and ours
    }
    VariantClear(&v);
  }
}

void SysControlsStart() {
  if (s_brightWake) return;
  s_brightWake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  std::thread(BrightnessWorker).detach();
  std::thread(BrightnessWatcher).detach();
}

int BrightnessGet() { return s_bright; }
bool BrightnessUnavailable() { return s_brightSupport == 2; }
void BrightnessSet(int pct) {
  s_brightTarget = std::clamp(pct, 0, 100);
  if (s_brightWake) SetEvent(s_brightWake);
}
void BrightnessRefresh() {
  s_brightReread = true;
  if (s_brightWake) SetEvent(s_brightWake);
}
unsigned ExternalDisplaysGeneration() { return s_extGen; }
std::vector<std::pair<std::wstring, int>> ExternalDisplays() {
  std::lock_guard<std::mutex> lk(s_extMu);
  std::vector<std::pair<std::wstring, int>> r;
  for (auto& e : s_ext) r.push_back({e.name, e.target >= 0 ? e.target : e.level});
  return r;
}
void ExternalBrightnessSet(int i, int pct) {
  {
    std::lock_guard<std::mutex> lk(s_extMu);
    if (i < 0 || i >= (int)s_ext.size()) return;
    s_ext[i].target = std::clamp(pct, 0, 100);
  }
  if (s_brightWake) SetEvent(s_brightWake);
}
