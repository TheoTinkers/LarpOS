// LarpOS-Setup.exe: per-user installer and uninstaller (no admin rights needed).
// The shell's files are embedded as RCDATA (see setup.rc). Layout mirrors the repo so the exe finds
// ..\assets\fonts and ..\README.md:  <dir>\bin\LarpOS.exe, <dir>\assets\fonts\*, <dir>\README.md, <dir>\uninstall.exe
//
//   LarpOS-Setup.exe              interactive install
//   LarpOS-Setup.exe /S [/run]    silent install (optionally start the shell afterwards)
//   uninstall.exe [/S]              uninstall (also reachable from Settings > Apps > Installed apps)
//
// Uninstall runs in two stages so uninstall.exe can be deleted without a cmd.exe self-delete trick: the installed
// uninstall.exe copies itself to %TEMP% and relaunches that copy with /stage2 /waitpid <pid>; the copy waits for the
// original to exit and removes everything. The copy left in %TEMP% is cleaned up by Storage Sense / Disk Cleanup.
#include <windows.h>
#include <commctrl.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <string>
#include <vector>

#define LARPOS_VERSION L"1.0.0"
static const wchar_t* kUninstallKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\LarpOS";
static const wchar_t* kTitle = L"LarpOS";

struct Payload { int id; const wchar_t* rel; };
static const Payload kFiles[] = {
    {101, L"bin\\LarpOS.exe"},
    {102, L"assets\\fonts\\InterVariable.ttf"},
    {103, L"assets\\fonts\\OFL.txt"},
    {104, L"README.md"},
};

static HINSTANCE g_inst;
static bool g_silent = false;

static std::wstring KnownFolder(REFKNOWNFOLDERID id) {
  PWSTR p = nullptr; std::wstring s;
  if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_CREATE, nullptr, &p))) s = p;
  CoTaskMemFree(p);
  return s;
}
static std::wstring InstallDir() { return KnownFolder(FOLDERID_UserProgramFiles) + L"\\LarpOS"; }
static std::wstring StartMenuLink() { return KnownFolder(FOLDERID_Programs) + L"\\LarpOS.lnk"; }
static std::wstring SelfPath() { wchar_t b[MAX_PATH]; GetModuleFileNameW(nullptr, b, MAX_PATH); return b; }
static bool InDir(const std::wstring& path, const std::wstring& dir) {
  std::wstring prefix = dir + L"\\";
  return _wcsnicmp(path.c_str(), prefix.c_str(), prefix.size()) == 0;
}

static DWORD WindowsBuild() {
  RTL_OSVERSIONINFOW v{sizeof(v)};
  auto rtl = (LONG(WINAPI*)(RTL_OSVERSIONINFOW*))GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
  if (rtl && rtl(&v) == 0) return v.dwMajorVersion >= 10 ? v.dwBuildNumber : 0;
  return 0;
}

static int Dialog(const wchar_t* instruction, const wchar_t* content, const wchar_t* okLabel, const wchar_t* verify = nullptr,
                  bool* verifyOut = nullptr, PCWSTR stockIcon = nullptr) {
  if (g_silent) return IDOK;
  TASKDIALOG_BUTTON buttons[] = {{IDOK, okLabel}};
  TASKDIALOGCONFIG c{sizeof(c)};
  c.hInstance = g_inst;
  c.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | (verify && verifyOut && *verifyOut ? TDF_VERIFICATION_FLAG_CHECKED : 0);
  if (stockIcon) c.pszMainIcon = stockIcon;
  else { c.dwFlags |= TDF_USE_HICON_MAIN; c.hMainIcon = (HICON)LoadImageW(g_inst, MAKEINTRESOURCEW(1), IMAGE_ICON, 64, 64, 0); }
  c.pszWindowTitle = kTitle;
  c.pszMainInstruction = instruction;
  c.pszContent = content;
  c.cButtons = okLabel ? 1 : 0;
  c.pButtons = buttons;
  c.dwCommonButtons = okLabel ? TDCBF_CANCEL_BUTTON : TDCBF_CLOSE_BUTTON;
  c.nDefaultButton = okLabel ? IDOK : IDCLOSE;
  c.pszVerificationText = verify;
  int pressed = IDCANCEL; BOOL checked = FALSE;
  TaskDialogIndirect(&c, &pressed, nullptr, &checked);
  if (verifyOut) *verifyOut = checked != FALSE;
  return pressed;
}
static void Notice(const wchar_t* instruction, const std::wstring& content, PCWSTR icon = nullptr) {
  Dialog(instruction, content.c_str(), nullptr, nullptr, nullptr, icon);
}

static void ShowTaskbars() {
  for (const wchar_t* cls : {L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd"}) {
    HWND h = nullptr;
    while ((h = FindWindowExW(nullptr, h, cls, nullptr)) != nullptr) ShowWindow(h, SW_SHOW);
  }
}

// Path of the running shell, or empty when none is running.
static std::wstring RunningShellPath(HWND* hwnd = nullptr, DWORD* pidOut = nullptr) {
  HWND h = FindWindowExW(HWND_MESSAGE, nullptr, L"LarpOSMain", nullptr);
  if (!h) return L"";
  DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
  HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  std::wstring path = L"?";
  if (proc) { wchar_t b[MAX_PATH]; DWORD n = MAX_PATH; if (QueryFullProcessImageNameW(proc, 0, b, &n)) path = b; CloseHandle(proc); }
  if (hwnd) *hwnd = h;
  if (pidOut) *pidOut = pid;
  return path;
}

// If the running shell is the installed copy, asks it to quit the way --quit does (it restores the taskbar and frees
// the menu-bar work area). A copy running from anywhere else (e.g. a dev build) is left alone. Returns false if the
// installed copy is still running and the user chose not to force it closed.
static bool QuitInstalledShell(const std::wstring& dir) {
  HWND h; DWORD pid;
  std::wstring path = RunningShellPath(&h, &pid);
  if (path.empty() || !InDir(path, dir)) return true;
  HANDLE proc = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, pid);
  if (!proc) return false;
  PostMessageW(h, WM_CLOSE, 0, 0);
  bool gone = WaitForSingleObject(proc, 8000) == WAIT_OBJECT_0;
  if (!gone && Dialog(L"LarpOS isn't responding", L"Force it to close? The Windows taskbar will be brought back.",
                      L"Force Close", nullptr, nullptr, TD_WARNING_ICON) == IDOK) {
    TerminateProcess(proc, 1);
    gone = WaitForSingleObject(proc, 5000) == WAIT_OBJECT_0;
    ShowTaskbars();  // a killed shell can't restore the taskbar itself
  }
  CloseHandle(proc);
  return gone;
}

static bool WriteResource(int id, const std::wstring& path) {
  HRSRC r = FindResourceW(g_inst, MAKEINTRESOURCEW(id), RT_RCDATA);
  if (!r) return false;
  DWORD size = SizeofResource(g_inst, r);
  const void* data = LockResource(LoadResource(g_inst, r));
  SHCreateDirectoryExW(nullptr, path.substr(0, path.find_last_of(L'\\')).c_str(), nullptr);
  for (int attempt = 0; attempt < 20; attempt++) {  // the old exe can stay locked briefly after it exits
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
      DWORD written = 0;
      BOOL ok = WriteFile(f, data, size, &written, nullptr) && written == size;
      CloseHandle(f);
      return ok != FALSE;
    }
    Sleep(250);
  }
  return false;
}

// Copies this exe and drops the Mark of the Web that CopyFile carries over from a downloaded setup.
static bool CopySelf(const std::wstring& to) {
  if (!CopyFileW(SelfPath().c_str(), to.c_str(), FALSE)) return false;
  DeleteFileW((to + L":Zone.Identifier").c_str());
  return true;
}

static bool CreateLink(const std::wstring& link, const std::wstring& target, const std::wstring& workDir) {
  IShellLinkW* sl = nullptr; IPersistFile* pf = nullptr; bool ok = false;
  if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&sl)))) {
    sl->SetPath(target.c_str());
    sl->SetWorkingDirectory(workDir.c_str());
    sl->SetDescription(L"macOS-style desktop shell for Windows");
    sl->SetIconLocation(target.c_str(), 0);
    if (SUCCEEDED(sl->QueryInterface(IID_PPV_ARGS(&pf)))) { ok = SUCCEEDED(pf->Save(link.c_str(), TRUE)); pf->Release(); }
    sl->Release();
  }
  return ok;
}

static void SetStr(HKEY k, const wchar_t* name, const std::wstring& v) {
  RegSetValueExW(k, name, 0, REG_SZ, (const BYTE*)v.c_str(), (DWORD)((v.size() + 1) * sizeof(wchar_t)));
}
static void SetDword(HKEY k, const wchar_t* name, DWORD v) { RegSetValueExW(k, name, 0, REG_DWORD, (const BYTE*)&v, sizeof(v)); }

static DWORD DirSizeKB(const std::wstring& dir) {
  ULONGLONG total = 0;
  WIN32_FIND_DATAW fd; HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return 0;
  do {
    if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) total += (ULONGLONG)DirSizeKB(dir + L"\\" + fd.cFileName) * 1024;
    else total += ((ULONGLONG)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  return (DWORD)(total / 1024);
}

static int Install(bool runAfter) {
  DWORD build = WindowsBuild();
  if (build && build < 16299) {
    Notice(L"LarpOS needs a newer version of Windows", L"LarpOS needs Windows 10 version 1709 or later. Windows 11 is recommended.", TD_ERROR_ICON);
    return 1;
  }
  std::wstring dir = InstallDir();
  bool existing = GetFileAttributesW((dir + L"\\bin\\LarpOS.exe").c_str()) != INVALID_FILE_ATTRIBUTES;
  std::wstring content =
      L"LarpOS is a macOS-style desktop shell: a menu bar, a Dock with Liquid Glass, Finder, Spotlight and Control Center.\n\n"
      L"It installs for you only, in:\n" + dir + L"\n\n"
      L"While it runs, the Windows taskbar is hidden. To get it back, choose Quit LarpOS from the logo menu at the top left.";
  if (build && build < 22000)
    content += L"\n\nOn this version of Windows, the glass blurs only the wallpaper, and LarpOS hasn't been tested with this taskbar.";
  bool start = true;
  if (Dialog(existing ? L"Reinstall LarpOS " LARPOS_VERSION : L"Install LarpOS " LARPOS_VERSION, content.c_str(),
             existing ? L"Reinstall" : L"Install", L"Open LarpOS when done", &start) != IDOK)
    return 1602;  // ERROR_INSTALL_USEREXIT
  if (g_silent) start = runAfter;

  if (!QuitInstalledShell(dir)) { Notice(L"LarpOS couldn't be installed", L"Quit LarpOS and try again.", TD_ERROR_ICON); return 1; }
  for (const Payload& p : kFiles)
    if (!WriteResource(p.id, dir + L"\\" + p.rel)) {
      Notice(L"LarpOS couldn't be installed", L"Couldn't write " + dir + L"\\" + p.rel + L".\n\nQuit LarpOS if it's running and try again.", TD_ERROR_ICON);
      return 1;
    }
  std::wstring uninst = dir + L"\\uninstall.exe";
  if (_wcsicmp(SelfPath().c_str(), uninst.c_str()) != 0 && !CopySelf(uninst)) {
    Notice(L"LarpOS couldn't be installed", L"Couldn't write " + uninst + L".", TD_ERROR_ICON); return 1;
  }
  std::wstring exe = dir + L"\\bin\\LarpOS.exe";
  bool linked = CreateLink(StartMenuLink(), exe, dir + L"\\bin");

  HKEY k;
  if (RegCreateKeyExW(HKEY_CURRENT_USER, kUninstallKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) == ERROR_SUCCESS) {
    SYSTEMTIME st; GetLocalTime(&st);
    wchar_t date[16]; swprintf_s(date, L"%04u%02u%02u", st.wYear, st.wMonth, st.wDay);
    SetStr(k, L"DisplayName", L"LarpOS");
    SetStr(k, L"DisplayVersion", LARPOS_VERSION);
    SetStr(k, L"Publisher", L"LarpOS");
    SetStr(k, L"DisplayIcon", exe + L",0");
    SetStr(k, L"InstallLocation", dir);
    SetStr(k, L"InstallDate", date);
    SetStr(k, L"UninstallString", L"\"" + uninst + L"\"");
    SetStr(k, L"QuietUninstallString", L"\"" + uninst + L"\" /S");
    SetDword(k, L"NoModify", 1);
    SetDword(k, L"NoRepair", 1);
    SetDword(k, L"EstimatedSize", DirSizeKB(dir));
    RegCloseKey(k);
  }
  std::wstring startNote = linked ? L"Open it any time from Start: search for LarpOS."
                                  : L"It couldn't be added to Start. Run it from:\n" + exe;
  std::wstring other = RunningShellPath();
  if (start && !other.empty()) {
    Notice(L"LarpOS is installed", L"Another copy of LarpOS is already running from:\n" + other +
           L"\n\nQuit that copy from its logo menu first. " + startNote);
  } else if (start) {
    if (!linked) Notice(L"LarpOS is installed", startNote);
    ShellExecuteW(nullptr, L"open", exe.c_str(), nullptr, (dir + L"\\bin").c_str(), SW_SHOWNORMAL);
  } else {
    Notice(L"LarpOS is installed", startNote);
  }
  return 0;
}

// Stage 1 (the installed uninstall.exe): confirm, then hand off to a copy in %TEMP% so this file can be deleted.
static int UninstallStage1() {
  if (Dialog(L"Uninstall LarpOS?", L"This quits LarpOS if it's running, brings back the Windows taskbar, "
             L"and removes LarpOS and its Start menu entry.", L"Uninstall") != IDOK)
    return 1602;
  wchar_t tmp[MAX_PATH]; GetTempPathW(MAX_PATH, tmp);
  std::wstring copy = std::wstring(tmp) + L"LarpOS-uninstall-" + std::to_wstring(GetCurrentProcessId()) + L".exe";
  if (!CopySelf(copy)) { Notice(L"LarpOS couldn't be uninstalled", L"Couldn't copy the uninstaller to " + copy + L".", TD_ERROR_ICON); return 1; }
  std::wstring cmd = L"\"" + copy + L"\" /stage2 /waitpid " + std::to_wstring(GetCurrentProcessId()) + (g_silent ? L" /S" : L"");
  STARTUPINFOW si{sizeof(si)}; PROCESS_INFORMATION pi{};
  if (!CreateProcessW(copy.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, tmp, &si, &pi)) {
    Notice(L"LarpOS couldn't be uninstalled", L"Couldn't start the uninstaller.", TD_ERROR_ICON); return 1;
  }
  CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
  return 0;
}

// Stage 2 (or a direct /uninstall from outside the install folder): remove everything.
static int UninstallStage2(DWORD waitPid) {
  if (waitPid) {
    HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, waitPid);
    if (p) { WaitForSingleObject(p, 15000); CloseHandle(p); }
  }
  std::wstring dir = InstallDir();
  if (!QuitInstalledShell(dir)) {
    Notice(L"LarpOS wasn't uninstalled", L"LarpOS is still running. Quit it from its logo menu and try again.", TD_ERROR_ICON);
    return 1;
  }
  DeleteFileW(StartMenuLink().c_str());
  RegDeleteTreeW(HKEY_CURRENT_USER, kUninstallKey);
  // Saved state (taskbar auto-hide / minimize-animation restore marks). A copy still running from elsewhere (a dev
  // build) needs those marks to put Windows back when it quits, so keep the key then.
  if (RunningShellPath().empty()) RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\LarpOS");
  {  // the pear menu's Run on Startup entry, when it starts this installed copy (a dev copy's entry stays)
    const wchar_t* run = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
    wchar_t v[1024]; DWORD cb = sizeof v;
    if (RegGetValueW(HKEY_CURRENT_USER, run, L"LarpOS", RRF_RT_REG_SZ, nullptr, v, &cb) == ERROR_SUCCESS &&
        StrStrIW(v, (dir + L"\\bin\\").c_str())) {
      RegDeleteKeyValueW(HKEY_CURRENT_USER, run, L"LarpOS");
      RegDeleteKeyValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run", L"LarpOS");
    }
  }
  for (const Payload& p : kFiles) DeleteFileW((dir + L"\\" + p.rel).c_str());
  DeleteFileW((dir + L"\\uninstall.exe").c_str());
  for (const wchar_t* sub : {L"\\assets\\fonts", L"\\assets", L"\\bin", L""}) RemoveDirectoryW((dir + sub).c_str());
  Notice(L"LarpOS is uninstalled", L"The Windows taskbar is back.");
  return 0;
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
  g_inst = inst;
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_STANDARD_CLASSES};
  InitCommonControlsEx(&icc);
  int argc; wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  bool uninstall = false, stage2 = false, run = false; DWORD waitPid = 0;
  for (int i = 1; i < argc; i++) {
    if (!_wcsicmp(argv[i], L"/S")) g_silent = true;
    else if (!_wcsicmp(argv[i], L"/uninstall")) uninstall = true;
    else if (!_wcsicmp(argv[i], L"/stage2")) stage2 = true;
    else if (!_wcsicmp(argv[i], L"/waitpid") && i + 1 < argc) waitPid = wcstoul(argv[++i], nullptr, 10);
    else if (!_wcsicmp(argv[i], L"/run")) run = true;
  }
  std::wstring self = SelfPath();
  // Running as <dir>\uninstall.exe means uninstall.
  if (!_wcsicmp(PathFindFileNameW(self.c_str()), L"uninstall.exe")) uninstall = true;
  int rc;
  if (stage2) rc = UninstallStage2(waitPid);
  else if (uninstall && InDir(self, InstallDir())) rc = UninstallStage1();
  else if (uninstall) rc = Dialog(L"Uninstall LarpOS?", L"This quits LarpOS if it's running, brings back the Windows taskbar, "
                                  L"and removes LarpOS and its Start menu entry.", L"Uninstall") == IDOK ? UninstallStage2(0) : 1602;
  else rc = Install(run);
  CoUninitialize();
  return rc;
}
