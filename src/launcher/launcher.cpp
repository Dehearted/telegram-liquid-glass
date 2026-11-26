// Telegram Liquid Glass - setup app and background helper (TelegramLiquidGlass.exe)
//
//   TelegramLiquidGlass.exe            setup window (install / uninstall / settings)
//   TelegramLiquidGlass.exe --watch [--startup]   background helper (--startup: run at sign-in)
//   TelegramLiquidGlass.exe --uninstall
//
// The helper waits for Telegram.exe to start and loads the glass engine
// (TelegramLiquidGlass.dll) into it. Telegram needs about two seconds before it
// creates the window surface the engine replaces, so loading right after start is
// in time. If the helper is not running, Telegram simply starts without glass:
// nothing is registered with Windows that could stop Telegram from opening.

#include <initguid.h>
#include <windows.h>
#include <commctrl.h>
#include <shlobj.h>
#include <knownfolders.h>
#include <shobjidl.h>
#include <shellapi.h>
#include <appmodel.h>
#include <tlhelp32.h>
#include <winhttp.h>
#include <string>
#include <vector>
#include <set>
#include "../common/inject.h"
#include "resource.h"

#define APP_NAME      L"Telegram Liquid Glass"
#define APP_VERSION   L"1.1.0"
#define APP_PUBLISHER L"Dehearted"
#define APP_URL       L"https://github.com/Dehearted/telegram-liquid-glass"
static const wchar_t kStoreFamily[] = L"TelegramMessengerLLP.TelegramDesktop_t4vj0pshhgkwm";
static const wchar_t kStoreAppId[] = L"TelegramMessengerLLP.TelegramDesktop_t4vj0pshhgkwm!Telegram.TelegramDesktop.Store";
static const wchar_t kUninstallKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\TelegramLiquidGlass";
static const wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static const wchar_t kRunValue[] = L"TelegramLiquidGlass";
static const wchar_t kWatcherMutex[] = L"Local\\TelegramLiquidGlassWatcher";
static const wchar_t kWatcherExit[] = L"Local\\TelegramLiquidGlassWatcherExit";
static const wchar_t kEngineName[] = L"TelegramLiquidGlass.dll";

// ---------------------------------------------------------------- paths / helpers
static std::wstring InstallDir() {
    wchar_t* p = nullptr;
    std::wstring r;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_UserProgramFiles, KF_FLAG_CREATE, nullptr, &p))) r = p;   // %LOCALAPPDATA%\Programs
    CoTaskMemFree(p);
    return r + L"\\TelegramLiquidGlass";
}
static std::wstring SelfPath() { wchar_t b[MAX_PATH]; GetModuleFileNameW(nullptr, b, MAX_PATH); return b; }
static std::wstring InstalledExe() { return InstallDir() + L"\\TelegramLiquidGlass.exe"; }
static std::wstring EngineDll() { return InstallDir() + L"\\" + kEngineName; }
static std::wstring SettingsIni() { return InstallDir() + L"\\settings.ini"; }
static std::wstring ThemeFile() { return InstallDir() + L"\\LiquidGlass.tdesktop-theme"; }
static std::wstring LogFile() { return InstallDir() + L"\\setup.log"; }
static bool FileExists(const std::wstring& p) { DWORD a = GetFileAttributesW(p.c_str()); return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY); }
static bool IsInstalled() { return FileExists(InstalledExe()) && FileExists(EngineDll()); }

static SRWLOCK g_logLock = SRWLOCK_INIT;
static void Log(const wchar_t* fmt, ...) {
    AcquireSRWLockExclusive(&g_logLock);
    FILE* f = _wfopen(LogFile().c_str(), L"a, ccs=UTF-8");
    if (!f) { ReleaseSRWLockExclusive(&g_logLock); return; }
    SYSTEMTIME t; GetLocalTime(&t);
    fwprintf(f, L"%04u-%02u-%02u %02u:%02u:%02u ", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    va_list ap; va_start(ap, fmt); vfwprintf(f, fmt, ap); va_end(ap);
    fputwc(L'\n', f);
    fclose(f);
    ReleaseSRWLockExclusive(&g_logLock);
}

static void TrimLog() {
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (GetFileAttributesExW(LogFile().c_str(), GetFileExInfoStandard, &a) && a.nFileSizeLow > 256 * 1024) DeleteFileW(LogFile().c_str());
}

// Files replaced while in use are renamed to *.old; remove the ones no longer locked.
static void CleanupOldFiles() {
    for (const wchar_t* n : {L"\\TelegramLiquidGlass.dll.old", L"\\TelegramLiquidGlass.exe.old"}) DeleteFileW((InstallDir() + n).c_str());
}

// Engine DLL and theme are embedded as RCDATA resources.
static bool GetPayload(int id, const unsigned char** data, size_t* size) {
    HRSRC r = FindResourceW(nullptr, MAKEINTRESOURCEW(id), (LPCWSTR)RT_RCDATA);
    HGLOBAL g = r ? LoadResource(nullptr, r) : nullptr;
    *data = g ? (const unsigned char*)LockResource(g) : nullptr;
    *size = r ? SizeofResource(nullptr, r) : 0;
    return *data && *size;
}

static bool WriteFileBytes(const std::wstring& path, const unsigned char* data, size_t size) {
    // A loaded DLL can't be overwritten but can be renamed: move the old one aside.
    if (FileExists(path) && !DeleteFileW(path.c_str())) {
        std::wstring old = path + L".old";
        DeleteFileW(old.c_str());
        MoveFileExW(path.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD w = 0;
    bool ok = WriteFile(h, data, (DWORD)size, &w, nullptr) && w == size;
    CloseHandle(h);
    return ok;
}

static void RegString(HKEY k, const wchar_t* name, const std::wstring& v) {
    RegSetValueExW(k, name, 0, REG_SZ, (const BYTE*)v.c_str(), (DWORD)(v.size() + 1) * sizeof(wchar_t));
}

// ---------------------------------------------------------------- Telegram detection
static bool StoreTelegramInstalled() {
    UINT32 count = 0, len = 0;
    return GetPackagesByPackageFamily(kStoreFamily, &count, nullptr, &len, nullptr) == ERROR_INSUFFICIENT_BUFFER && count > 0;
}

static std::wstring ProcessPath(DWORD pid) {
    std::wstring r;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    wchar_t b[MAX_PATH]; DWORD n = MAX_PATH;
    if (h && QueryFullProcessImageNameW(h, 0, b, &n)) r = b;
    if (h) CloseHandle(h);
    return r;
}

static bool IsTelegramPath(const std::wstring& p) {
    size_t s = p.find_last_of(L'\\');
    return s != std::wstring::npos && !_wcsicmp(p.c_str() + s + 1, L"Telegram.exe");
}

static std::vector<DWORD> TelegramPids() {
    std::vector<DWORD> r;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W pe = {sizeof pe};
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
        if (!_wcsicmp(pe.szExeFile, L"Telegram.exe")) r.push_back(pe.th32ProcessID);
    CloseHandle(snap);
    return r;
}

// Telegram from telegram.org installs per user into %APPDATA%\Telegram Desktop.
static std::wstring ClassicTelegramExe() {
    wchar_t* p = nullptr;
    std::wstring r;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &p))) r = std::wstring(p) + L"\\Telegram Desktop\\Telegram.exe";
    CoTaskMemFree(p);
    if (FileExists(r)) return r;
    for (DWORD pid : TelegramPids()) {   // portable / custom location
        std::wstring path = ProcessPath(pid);
        if (!path.empty() && path.find(L"\\WindowsApps\\") == std::wstring::npos) return path;
    }
    return L"";
}

static bool HasEngine(DWORD pid) {
    HANDLE snap = INVALID_HANDLE_VALUE;
    for (int i = 0; i < 5 && snap == INVALID_HANDLE_VALUE; i++) {
        snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, pid);
        if (snap == INVALID_HANDLE_VALUE && GetLastError() == ERROR_BAD_LENGTH) Sleep(20); else break;
    }
    if (snap == INVALID_HANDLE_VALUE) return false;
    MODULEENTRY32W me = {sizeof me};
    bool found = false;
    for (BOOL ok = Module32FirstW(snap, &me); ok && !found; ok = Module32NextW(snap, &me))
        found = !_wcsicmp(me.szModule, kEngineName);
    CloseHandle(snap);
    return found;
}

static FILETIME ProcessStartTime(DWORD pid) {
    FILETIME c = {}, e, k, u;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (h) { GetProcessTimes(h, &c, &e, &k, &u); CloseHandle(h); }
    return c;
}
static double SecondsSince(FILETIME t) {
    FILETIME now; GetSystemTimeAsFileTime(&now);
    ULARGE_INTEGER a, b;
    a.LowPart = t.dwLowDateTime; a.HighPart = t.dwHighDateTime;
    b.LowPart = now.dwLowDateTime; b.HighPart = now.dwHighDateTime;
    return (double)(b.QuadPart - a.QuadPart) / 1e7;
}

// ---------------------------------------------------------------- Telegram control
// Asks Telegram to quit cleanly ("Telegram.exe -quit"); force-closes it only if it
// is still running after 8 seconds. Returns the exe paths that were running.
static std::vector<std::wstring> QuitTelegram() {
    std::vector<std::wstring> paths;
    for (DWORD pid : TelegramPids()) {
        std::wstring p = ProcessPath(pid);
        bool dup = false;
        for (auto& x : paths) dup |= !_wcsicmp(x.c_str(), p.c_str());
        if (!p.empty() && !dup) paths.push_back(p);
    }
    for (auto& p : paths) {
        std::wstring cmd = L"\"" + p + L"\" -quit";
        STARTUPINFOW si = {sizeof si};
        PROCESS_INFORMATION pi;
        if (CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
            CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        }
    }
    for (int i = 0; i < 80 && !TelegramPids().empty(); i++) Sleep(100);
    for (DWORD pid : TelegramPids()) {
        HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, pid);
        if (h) { TerminateProcess(h, 0); CloseHandle(h); }
    }
    for (int i = 0; i < 30 && !TelegramPids().empty(); i++) Sleep(100);
    return paths;
}

static void StartTelegram(const std::vector<std::wstring>& wasRunning) {
    bool storeWas = false, started = false;
    for (auto& p : wasRunning) {
        if (p.find(L"\\WindowsApps\\") != std::wstring::npos) { storeWas = true; continue; }
        ShellExecuteW(nullptr, L"open", p.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        started = true;
    }
    if (storeWas || (!started && StoreTelegramInstalled())) {
        std::wstring target = std::wstring(L"shell:AppsFolder\\") + kStoreAppId;
        ShellExecuteW(nullptr, L"open", target.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    } else if (!started) {
        std::wstring c = ClassicTelegramExe();
        if (!c.empty()) ShellExecuteW(nullptr, L"open", c.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
}

static void RestartTelegram() { StartTelegram(QuitTelegram()); }

// ---------------------------------------------------------------- background helper
static std::set<DWORD> g_seen;

// Runs on its own thread per Telegram process, so a slow or short-lived process
// (e.g. "Telegram.exe -quit") never delays another one.
static DWORD WINAPI InjectThread(LPVOID param) {
    DWORD pid = (DWORD)(UINT_PTR)param;
    if (HasEngine(pid)) return 0;
    HANDLE proc = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ | SYNCHRONIZE, FALSE, pid);
    if (!proc) { Log(L"watch: cannot open Telegram %lu (%lu)", pid, GetLastError()); return 0; }
    double age = SecondsSince(ProcessStartTime(pid));
    bool ok = TlgInjectAndResume(proc, pid, nullptr, EngineDll().c_str());
    bool exited = WaitForSingleObject(proc, 0) == WAIT_OBJECT_0;
    CloseHandle(proc);
    Log(L"watch: Telegram %lu (found %.2fs after start): %ls", pid, age,
        ok ? L"glass loaded" : exited ? L"exited (short-lived instance)" : L"engine did not start");
    return 0;
}

static void HandleProcess(DWORD pid) {
    if (!pid || g_seen.count(pid)) return;
    std::wstring path = ProcessPath(pid);
    if (path.empty()) return;                 // not accessible (yet); try again later
    g_seen.insert(pid);
    if (!IsTelegramPath(path) || !FileExists(EngineDll())) return;
    HANDLE t = CreateThread(nullptr, 0, InjectThread, (LPVOID)(UINT_PTR)pid, 0, nullptr);
    if (t) CloseHandle(t);
}

static void ScanProcesses() {
    std::set<DWORD> alive;
    for (DWORD pid : TelegramPids()) { alive.insert(pid); HandleProcess(pid); }
    // Forget exited processes (pids get reused).
    for (auto it = g_seen.begin(); it != g_seen.end();) {
        bool keep = alive.count(*it) != 0;
        if (!keep) { HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, *it); keep = h && WaitForSingleObject(h, 0) == WAIT_TIMEOUT; if (h) CloseHandle(h); }
        it = keep ? std::next(it) : g_seen.erase(it);
    }
}

// Window creation is the earliest cheap signal that a new Telegram has started.
static void CALLBACK WinEventProc(HWINEVENTHOOK, DWORD, HWND hwnd, LONG idObject, LONG idChild, DWORD, DWORD) {
    if (idObject != OBJID_WINDOW || idChild != CHILDID_SELF || !hwnd) return;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid && !g_seen.count(pid)) HandleProcess(pid);
}

static int RunWatcher(bool atSignIn) {
    HANDLE mtx = CreateMutexW(nullptr, TRUE, kWatcherMutex);
    if (GetLastError() == ERROR_ALREADY_EXISTS) return 0;
    HANDLE exitEvent = CreateEventW(nullptr, TRUE, FALSE, kWatcherExit);
    if (exitEvent) ResetEvent(exitEvent);   // we own the mutex: any old stop request is stale
    TrimLog();
    CleanupOldFiles();
    Log(L"watch: started %ls", APP_VERSION);

    // Telegram may have been started before us (both run at sign-in). If it started
    // moments ago without glass, restart it once so it gets the glass.
    bool restart = false;
    for (DWORD pid : TelegramPids()) {
        g_seen.insert(pid);
        if (atSignIn && !HasEngine(pid) && SecondsSince(ProcessStartTime(pid)) < 120) restart = true;
    }
    if (restart) { Log(L"watch: Telegram started before the helper, restarting it"); g_seen.clear(); RestartTelegram(); }

    HWINEVENTHOOK hook = SetWinEventHook(EVENT_OBJECT_CREATE, EVENT_OBJECT_CREATE, nullptr, WinEventProc, 0, 0,
                                         WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    for (;;) {
        DWORD r = MsgWaitForMultipleObjects(1, &exitEvent, FALSE, 5000, QS_ALLINPUT);
        if (r == WAIT_OBJECT_0) break;
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        if (r == WAIT_TIMEOUT) ScanProcesses();   // fallback in case no window event arrived
    }
    if (hook) UnhookWinEvent(hook);
    Log(L"watch: stopped");
    CloseHandle(exitEvent);
    ReleaseMutex(mtx); CloseHandle(mtx);
    return 0;
}

static bool WatcherRunning() {
    HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, kWatcherMutex);
    if (m) CloseHandle(m);
    return m != nullptr;
}
static void StopWatcher() {
    HANDLE e = OpenEventW(EVENT_MODIFY_STATE, FALSE, kWatcherExit);
    if (e) { SetEvent(e); CloseHandle(e); }
    for (int i = 0; i < 50 && WatcherRunning(); i++) Sleep(100);
}
static void StartWatcher() {
    std::wstring cmd = L"\"" + InstalledExe() + L"\" --watch";
    STARTUPINFOW si = {sizeof si};
    PROCESS_INFORMATION pi;
    if (CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, DETACHED_PROCESS, nullptr, InstallDir().c_str(), &si, &pi)) {
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    }
    for (int i = 0; i < 30 && !WatcherRunning(); i++) Sleep(100);
}

// ---------------------------------------------------------------- settings
static std::wstring GetSetting(const wchar_t* name, const wchar_t* def) {
    wchar_t b[64];
    GetPrivateProfileStringW(L"glass", name, def, b, 64, SettingsIni().c_str());
    return b;
}
static void SetSetting(const wchar_t* name, const std::wstring& v) { WritePrivateProfileStringW(L"glass", name, v.c_str(), SettingsIni().c_str()); }

static bool TransparencyEffectsOn() {
    DWORD v = 1, n = sizeof v;
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"EnableTransparency", RRF_RT_REG_DWORD, nullptr, &v, &n);
    return v != 0;
}
static void TurnOnTransparencyEffects() {
    DWORD one = 1;
    RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"EnableTransparency", REG_DWORD, &one, sizeof one);
    DWORD_PTR r;
    SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0, (LPARAM)L"ImmersiveColorSet", SMTO_ABORTIFHUNG, 2000, &r);
}

// ---------------------------------------------------------------- install / uninstall
static std::wstring ShortcutPath() {
    wchar_t* p = nullptr;
    std::wstring r;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Programs, 0, nullptr, &p))) r = std::wstring(p) + L"\\Telegram Liquid Glass.lnk";
    CoTaskMemFree(p);
    return r;
}
static void CreateShortcut() {
    IShellLinkW* sl = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&sl)))) return;
    sl->SetPath(InstalledExe().c_str());
    sl->SetDescription(L"Telegram Liquid Glass settings");
    IPersistFile* pf = nullptr;
    if (SUCCEEDED(sl->QueryInterface(IID_PPV_ARGS(&pf)))) { pf->Save(ShortcutPath().c_str(), TRUE); pf->Release(); }
    sl->Release();
}

static std::wstring Install() {
    std::wstring dir = InstallDir();
    SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    Log(L"install %ls", APP_VERSION);
    if (!StoreTelegramInstalled() && ClassicTelegramExe().empty())
        return L"Telegram Desktop was not found.\n\nInstall Telegram (Microsoft Store or telegram.org), start it once, then run this again.";

    StopWatcher();   // releases the installed exe
    std::wstring self = SelfPath();
    if (_wcsicmp(self.c_str(), InstalledExe().c_str())) {
        std::wstring dst = InstalledExe();
        if (FileExists(dst) && !DeleteFileW(dst.c_str())) { std::wstring old = dst + L".old"; DeleteFileW(old.c_str()); MoveFileExW(dst.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING); }
        if (!CopyFileW(self.c_str(), dst.c_str(), FALSE)) return L"Could not copy the program to\n" + dir;
    }
    const unsigned char* data; size_t size;
    if (!GetPayload(IDR_ENGINE, &data, &size) || !WriteFileBytes(EngineDll(), data, size)) return L"Could not write the glass engine to\n" + dir;
    if (GetPayload(IDR_THEME, &data, &size)) WriteFileBytes(ThemeFile(), data, size);
    if (!FileExists(SettingsIni())) { SetSetting(L"backdrop", L"acrylic"); SetSetting(L"transparency", L"100"); }

    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) == ERROR_SUCCESS) {
        RegString(k, kRunValue, L"\"" + InstalledExe() + L"\" --watch --startup");
        RegCloseKey(k);
    }
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kUninstallKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) == ERROR_SUCCESS) {
        RegString(k, L"DisplayName", APP_NAME);
        RegString(k, L"DisplayVersion", APP_VERSION);
        RegString(k, L"Publisher", APP_PUBLISHER);
        RegString(k, L"URLInfoAbout", APP_URL);
        RegString(k, L"HelpLink", APP_URL);
        RegString(k, L"InstallLocation", dir);
        RegString(k, L"DisplayIcon", InstalledExe());
        RegString(k, L"UninstallString", L"\"" + InstalledExe() + L"\" --uninstall");
        DWORD one = 1, kb = 1300;
        RegSetValueExW(k, L"NoModify", 0, REG_DWORD, (BYTE*)&one, sizeof one);
        RegSetValueExW(k, L"NoRepair", 0, REG_DWORD, (BYTE*)&one, sizeof one);
        RegSetValueExW(k, L"EstimatedSize", 0, REG_DWORD, (BYTE*)&kb, sizeof kb);
        RegCloseKey(k);
    }
    CreateShortcut();
    StartWatcher();
    Log(L"install done (helper %ls)", WatcherRunning() ? L"running" : L"NOT running");
    return WatcherRunning() ? L"" : L"Installed, but the background helper did not start. Your antivirus may have blocked it.";
}

static void ScheduleFolderDelete(const std::wstring& dir) {
    std::wstring cmd = L"cmd.exe /d /c ping 127.0.0.1 -n 3 > nul & rmdir /s /q \"" + dir + L"\"";
    STARTUPINFOW si = {sizeof si};
    PROCESS_INFORMATION pi;
    if (CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    }
}

static bool Uninstall(HWND owner) {
    if (MessageBoxW(owner, L"Remove Telegram Liquid Glass?\n\nTelegram will restart without the glass. Afterwards pick a normal theme again in Telegram (Settings > Chat Settings).",
                    APP_NAME, MB_OKCANCEL | MB_ICONQUESTION) != IDOK) return false;
    StopWatcher();
    RegDeleteKeyValueW(HKEY_CURRENT_USER, kRunKey, kRunValue);
    RegDeleteTreeW(HKEY_CURRENT_USER, kUninstallKey);
    DeleteFileW(ShortcutPath().c_str());
    bool engineLoaded = false;
    for (DWORD pid : TelegramPids()) engineLoaded |= HasEngine(pid);
    if (engineLoaded) RestartTelegram();   // unloads the engine
    Log(L"uninstalled");
    ScheduleFolderDelete(InstallDir());
    MessageBoxW(owner, L"Telegram Liquid Glass was removed.", APP_NAME, MB_OK | MB_ICONINFORMATION);
    return true;
}

// ---------------------------------------------------------------- update check
// Only the setup window checks (one request to the GitHub releases API when it
// opens); the background helper never goes online.
#define WM_APP_UPDATE (WM_APP + 1)
static std::wstring g_latestTag;

static std::vector<int> ParseVersion(const std::wstring& s) {
    std::vector<int> v;
    size_t i = (!s.empty() && (s[0] == L'v' || s[0] == L'V')) ? 1 : 0;
    while (i < s.size() && iswdigit(s[i])) {
        int n = 0;
        while (i < s.size() && iswdigit(s[i])) n = n * 10 + (s[i++] - L'0');
        v.push_back(n);
        if (i < s.size() && s[i] == L'.') i++; else break;
    }
    return v;
}
static bool IsNewer(const std::wstring& latest, const std::wstring& current) {
    std::vector<int> a = ParseVersion(latest), b = ParseVersion(current);
    if (a.empty()) return false;
    while (a.size() < b.size()) a.push_back(0);
    while (b.size() < a.size()) b.push_back(0);
    return a > b;
}

static std::string FetchLatestRelease(HINTERNET c) {
    std::string body;
    HINTERNET r = WinHttpOpenRequest(c, L"GET", L"/repos/Dehearted/telegram-liquid-glass/releases/latest", nullptr,
                                     WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!r) return body;
    WinHttpSetTimeouts(r, 10000, 10000, 10000, 15000);
    DWORD status = 0, n = sizeof status;
    if (WinHttpSendRequest(r, L"Accept: application/vnd.github+json\r\n", (DWORD)-1, nullptr, 0, 0, 0) &&
        WinHttpReceiveResponse(r, nullptr) &&
        WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &n, nullptr) && status == 200) {
        char buf[4096];
        DWORD got = 0;
        while (body.size() < 256 * 1024 && WinHttpReadData(r, buf, sizeof buf, &got) && got) body.append(buf, got);
    }
    WinHttpCloseHandle(r);
    return body;
}

static DWORD WINAPI UpdateCheckThread(LPVOID wnd) {
    std::string body;
    HINTERNET s = WinHttpOpen(L"TelegramLiquidGlass/" APP_VERSION, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0);
    HINTERNET c = s ? WinHttpConnect(s, L"api.github.com", INTERNET_DEFAULT_HTTPS_PORT, 0) : nullptr;
    for (int attempt = 0; c && attempt < 2 && body.empty(); attempt++) body = FetchLatestRelease(c);   // the first try can time out on a cold network
    if (c) WinHttpCloseHandle(c);
    if (s) WinHttpCloseHandle(s);
    size_t p = body.find("\"tag_name\"");
    if (p == std::string::npos) return 0;
    p = body.find('"', body.find(':', p));
    size_t e = p == std::string::npos ? p : body.find('"', p + 1);
    if (e == std::string::npos || e - p > 40) return 0;
    std::wstring tag(body.begin() + p + 1, body.begin() + e);
    if (!IsNewer(tag, APP_VERSION)) return 0;
    g_latestTag = tag;
    PostMessageW((HWND)wnd, WM_APP_UPDATE, 0, 0);
    return 0;
}

// ---------------------------------------------------------------- window
enum { ID_STATUS = 100, ID_INSTALL, ID_UNINSTALL, ID_BLUR, ID_TRANS, ID_TRANSLBL, ID_RESTART, ID_THEME, ID_FIXTRANS, ID_HELP, ID_UPDATE };
static HFONT g_font, g_bold;
static HWND g_wnd;

static void SetText(int id, const std::wstring& s) { SetWindowTextW(GetDlgItem(g_wnd, id), s.c_str()); }

static void RefreshStatus() {
    bool installed = IsInstalled();
    bool store = StoreTelegramInstalled(), classic = !ClassicTelegramExe().empty();
    std::wstring tg = store && classic ? L"Microsoft Store + telegram.org" : store ? L"Microsoft Store version" : classic ? L"telegram.org version" : L"not found";
    std::wstring s;
    s += tg + L"\r\n";
    s += std::wstring(!installed ? L"not installed" : WatcherRunning() ? L"installed, running" : L"installed, helper NOT running") + L"\r\n";
    s += std::wstring(TransparencyEffectsOn() ? L"on" : L"OFF (the glass needs this)");
    SetText(ID_STATUS, s);
    SetText(ID_INSTALL, installed ? L"Reinstall / Update" : L"Install");
    EnableWindow(GetDlgItem(g_wnd, ID_UNINSTALL), installed);
    for (int id : {ID_BLUR, ID_TRANS, ID_RESTART, ID_THEME}) EnableWindow(GetDlgItem(g_wnd, id), installed);
    ShowWindow(GetDlgItem(g_wnd, ID_FIXTRANS), TransparencyEffectsOn() ? SW_HIDE : SW_SHOW);
}

static void LoadSettingsIntoUi() {
    std::wstring b = GetSetting(L"backdrop", L"acrylic");
    SendDlgItemMessageW(g_wnd, ID_BLUR, CB_SETCURSEL, b == L"blur" ? 1 : b == L"clear" ? 2 : 0, 0);
    int t = _wtoi(GetSetting(L"transparency", L"100").c_str());
    SendDlgItemMessageW(g_wnd, ID_TRANS, TBM_SETPOS, TRUE, t);
    SetText(ID_TRANSLBL, L"Transparency: " + std::to_wstring(t) + L"%");
}

static HWND Ctl(const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id) {
    UINT dpi = GetDpiForWindow(g_wnd);
    auto S = [dpi](int v) { return MulDiv(v, dpi, 96); };
    HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, S(x), S(y), S(w), S(h), g_wnd, (HMENU)(INT_PTR)id, nullptr, nullptr);
    SendMessageW(c, WM_SETFONT, (WPARAM)g_font, TRUE);
    return c;
}

static const wchar_t kHelp[] =
    L"After installing, in Telegram:\r\n"
    L"1.  Settings > Advanced > ANGLE graphics backend: Direct3D 11 (Auto also works). Telegram restarts.\r\n"
    L"2.  Send LiquidGlass.tdesktop-theme to your Saved Messages (\"Show theme file\" opens its folder), "
    L"click it, press \"Apply this theme\", then \"Keep changes\". Updating from 1.0? Apply the new theme again.";

static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_CREATE: {
        g_wnd = h;
        UINT dpi = GetDpiForWindow(h);
        NONCLIENTMETRICSW ncm = {sizeof ncm};
        SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0, dpi);
        g_font = CreateFontIndirectW(&ncm.lfMessageFont);
        ncm.lfMessageFont.lfWeight = FW_SEMIBOLD;
        ncm.lfMessageFont.lfHeight = MulDiv(ncm.lfMessageFont.lfHeight, 14, 10);
        g_bold = CreateFontIndirectW(&ncm.lfMessageFont);
        HWND title = Ctl(L"STATIC", APP_NAME, 0, 20, 14, 270, 30, 0);
        SendMessageW(title, WM_SETFONT, (WPARAM)g_bold, TRUE);
        Ctl(L"STATIC", L"See-through frosted glass for Telegram Desktop.", 0, 20, 46, 440, 20, 0);
        Ctl(L"STATIC", L"Telegram:\r\nLiquid Glass:\r\nTransparency effects:", SS_LEFT, 20, 78, 170, 60, 0);
        Ctl(L"STATIC", L"", SS_LEFT, 190, 78, 270, 60, ID_STATUS);
        Ctl(L"BUTTON", L"Turn on transparency effects", BS_PUSHBUTTON, 20, 144, 220, 28, ID_FIXTRANS);
        Ctl(L"BUTTON", L"Install", BS_DEFPUSHBUTTON, 20, 184, 140, 32, ID_INSTALL);
        Ctl(L"BUTTON", L"Uninstall", BS_PUSHBUTTON, 170, 184, 110, 32, ID_UNINSTALL);
        Ctl(L"BUTTON", L"Restart Telegram", BS_PUSHBUTTON, 290, 184, 170, 32, ID_RESTART);
        Ctl(L"STATIC", L"Background blur:", 0, 20, 236, 120, 20, 0);
        HWND cb = Ctl(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 150, 232, 200, 200, ID_BLUR);
        for (const wchar_t* s : {L"Acrylic (strong blur)", L"Light blur", L"No blur (clear)"}) SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)s);
        Ctl(L"STATIC", L"Transparency: 100%", 0, 20, 272, 130, 20, ID_TRANSLBL);
        HWND tb = Ctl(TRACKBAR_CLASSW, L"", TBS_HORZ | TBS_NOTICKS, 150, 268, 310, 30, ID_TRANS);
        SendMessageW(tb, TBM_SETRANGE, TRUE, MAKELPARAM(0, 200));
        Ctl(L"BUTTON", L"Show theme file", BS_PUSHBUTTON, 20, 308, 160, 28, ID_THEME);
        Ctl(L"BUTTON", L"Help / project page", BS_PUSHBUTTON, 190, 308, 170, 28, ID_HELP);
        Ctl(L"STATIC", kHelp, SS_LEFT, 20, 352, 440, 130, 0);
        ShowWindow(Ctl(L"BUTTON", L"", BS_PUSHBUTTON, 300, 16, 160, 28, ID_UPDATE), SW_HIDE);
        LoadSettingsIntoUi();
        RefreshStatus();
        if (HANDLE t = CreateThread(nullptr, 0, UpdateCheckThread, h, 0, nullptr)) CloseHandle(t);
        return 0;
    }
    case WM_APP_UPDATE:
        SetText(ID_UPDATE, L"Update: " + g_latestTag);
        ShowWindow(GetDlgItem(h, ID_UPDATE), SW_SHOW);
        return 0;
    case WM_CTLCOLORSTATIC:
        SetBkMode((HDC)w, TRANSPARENT);
        return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
    case WM_HSCROLL:
        if ((HWND)l == GetDlgItem(h, ID_TRANS)) {
            int t = (int)SendDlgItemMessageW(h, ID_TRANS, TBM_GETPOS, 0, 0);
            SetText(ID_TRANSLBL, L"Transparency: " + std::to_wstring(t) + L"%");
            if (LOWORD(w) == TB_ENDTRACK || LOWORD(w) == TB_THUMBPOSITION) SetSetting(L"transparency", std::to_wstring(t));
        }
        return 0;
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case ID_INSTALL: {
            SetCursor(LoadCursorW(nullptr, IDC_WAIT));
            std::wstring err = Install();
            RefreshStatus();
            LoadSettingsIntoUi();
            if (!IsInstalled()) { MessageBoxW(h, err.c_str(), APP_NAME, MB_OK | MB_ICONERROR); break; }
            std::wstring msg = err.empty() ? L"Installed.\n\n" : err + L"\n\n";
            msg += TelegramPids().empty() ? L"Start Telegram, then follow the two steps at the bottom of this window."
                                          : L"Telegram has to restart to get the glass. Restart it now?";
            if (TelegramPids().empty()) MessageBoxW(h, msg.c_str(), APP_NAME, MB_OK | MB_ICONINFORMATION);
            else if (MessageBoxW(h, msg.c_str(), APP_NAME, MB_YESNO | MB_ICONINFORMATION) == IDYES) RestartTelegram();
            break;
        }
        case ID_UNINSTALL:
            if (Uninstall(h)) DestroyWindow(h);
            break;
        case ID_RESTART:
            RestartTelegram();
            break;
        case ID_THEME: {
            std::wstring arg = L"/select,\"" + ThemeFile() + L"\"";
            ShellExecuteW(h, L"open", L"explorer.exe", arg.c_str(), nullptr, SW_SHOWNORMAL);
            break;
        }
        case ID_HELP:
            ShellExecuteW(h, L"open", APP_URL, nullptr, nullptr, SW_SHOWNORMAL);
            break;
        case ID_UPDATE:
            ShellExecuteW(h, L"open", APP_URL L"/releases/latest", nullptr, nullptr, SW_SHOWNORMAL);
            break;
        case ID_FIXTRANS:
            TurnOnTransparencyEffects();
            RefreshStatus();
            break;
        case ID_BLUR:
            if (HIWORD(w) == CBN_SELCHANGE) {
                int i = (int)SendDlgItemMessageW(h, ID_BLUR, CB_GETCURSEL, 0, 0);
                SetSetting(L"backdrop", i == 1 ? L"blur" : i == 2 ? L"clear" : L"acrylic");
            }
            break;
        }
        return 0;
    case WM_ACTIVATE:
        if (LOWORD(w) != WA_INACTIVE && g_wnd) RefreshStatus();
        break;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

static int RunUi(HINSTANCE inst) {
    INITCOMMONCONTROLSEX icc = {sizeof icc, ICC_BAR_CLASSES | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);
    WNDCLASSEXW wc = {sizeof wc};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
    wc.lpszClassName = L"TelegramLiquidGlassSetup";
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(IDI_APP));
    RegisterClassExW(&wc);
    UINT dpi = GetDpiForSystem();
    RECT r = {0, 0, MulDiv(480, dpi, 96), MulDiv(490, dpi, 96)};
    AdjustWindowRectExForDpi(&r, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE, 0, dpi);
    HWND h = CreateWindowExW(0, wc.lpszClassName, APP_NAME, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                             CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, nullptr, nullptr, inst, nullptr);
    ShowWindow(h, SW_SHOWNORMAL);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        if (!IsDialogMessageW(h, &msg)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    }
    return 0;
}

// ---------------------------------------------------------------- entry
int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int) {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argc >= 2 && !wcscmp(argv[1], L"--watch")) return RunWatcher(argc >= 3 && !wcscmp(argv[2], L"--startup"));

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (argc >= 2 && !wcscmp(argv[1], L"--uninstall")) { Uninstall(nullptr); return 0; }

    HANDLE mtx = CreateMutexW(nullptr, TRUE, L"Local\\TelegramLiquidGlassSetup");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND other = FindWindowW(L"TelegramLiquidGlassSetup", nullptr);
        if (other) { ShowWindow(other, SW_RESTORE); SetForegroundWindow(other); }
        return 0;
    }
    int r = RunUi(inst);
    if (mtx) CloseHandle(mtx);
    return r;
}
