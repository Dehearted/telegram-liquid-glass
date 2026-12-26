// Telegram Liquid Glass - standalone engine (TelegramLiquidGlass.dll).
// Loaded into Telegram.exe by TelegramLiquidGlass.exe before Telegram creates its
// window. All of the glass logic lives in mod/telegram-liquid-glass.wh.cpp.
#include "windhawk_shim.h"

#include "../../mod/telegram-liquid-glass.wh.cpp"
#include "../common/inject.h"

static wchar_t g_dir[MAX_PATH];        // folder of this DLL
static wchar_t g_dllPath[MAX_PATH];
static wchar_t g_ini[MAX_PATH];
static wchar_t g_log[MAX_PATH];
static CRITICAL_SECTION g_logCs;

void Wh_Log(const wchar_t* fmt, ...) {
    EnterCriticalSection(&g_logCs);
    FILE* f = _wfopen(g_log, L"a, ccs=UTF-8");
    if (f) {
        SYSTEMTIME t; GetLocalTime(&t);
        fwprintf(f, L"%02u:%02u:%02u.%03u [%lu] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, GetCurrentProcessId());
        va_list ap; va_start(ap, fmt); vfwprintf(f, fmt, ap); va_end(ap);
        fputwc(L'\n', f);
        fclose(f);
    }
    LeaveCriticalSection(&g_logCs);
}

PCWSTR Wh_GetStringSetting(PCWSTR name) {
    wchar_t* buf = (wchar_t*)calloc(256, sizeof(wchar_t));
    GetPrivateProfileStringW(L"glass", name, L"", buf, 256, g_ini);
    return buf;
}
void Wh_FreeStringSetting(PCWSTR s) { free((void*)s); }
int Wh_GetIntSetting(PCWSTR name) {
    // Missing value -> the documented default (100 for "transparency", else 0).
    return (int)GetPrivateProfileIntW(L"glass", name, wcscmp(name, L"transparency") ? 0 : 100, g_ini);
}

BOOL Wh_SetFunctionHook(void* target, void* hook, void** original) {
    if (!target) return FALSE;
    MH_STATUS st = MH_CreateHook(target, hook, original);
    if (st != MH_OK) { Wh_Log(L"MH_CreateHook failed: %d", st); return FALSE; }
    return TRUE;
}

// Telegram restarts itself (after updates, some settings, "restart now") with
// CreateProcessW. Bring the engine along into the new Telegram process.
using CreateProcessW_t = decltype(&CreateProcessW);
static CreateProcessW_t CreateProcessW_orig;
static bool IsTelegramExe(LPCWSTR app, LPCWSTR cmd) {
    const wchar_t* s = app ? app : cmd;
    if (!s) return false;
    wchar_t buf[MAX_PATH * 2];
    wcsncpy(buf, s, MAX_PATH * 2 - 1); buf[MAX_PATH * 2 - 1] = 0;
    if (!app) {                         // first token of the command line
        wchar_t* p = buf;
        if (*p == L'"') { p++; wchar_t* q = wcschr(p, L'"'); if (q) *q = 0; memmove(buf, p, (wcslen(p) + 1) * sizeof(wchar_t)); }
        else { wchar_t* q = wcschr(p, L' '); if (q) *q = 0; }
    }
    const wchar_t* name = wcsrchr(buf, (wchar_t)92);
    name = name ? name + 1 : buf;
    return _wcsicmp(name, L"Telegram.exe") == 0;
}
static BOOL WINAPI CreateProcessW_hook(LPCWSTR app, LPWSTR cmd, LPSECURITY_ATTRIBUTES pa, LPSECURITY_ATTRIBUTES ta, BOOL inherit,
                                       DWORD flags, LPVOID env, LPCWSTR dir, LPSTARTUPINFOW si, LPPROCESS_INFORMATION pi) {
    if (g_unloading || !pi || (flags & (DEBUG_PROCESS | DEBUG_ONLY_THIS_PROCESS)) || !IsTelegramExe(app, cmd))
        return CreateProcessW_orig(app, cmd, pa, ta, inherit, flags, env, dir, si, pi);
    BOOL r = CreateProcessW_orig(app, cmd, pa, ta, inherit, flags | CREATE_SUSPENDED, env, dir, si, pi);
    if (r) {
        bool ok = TlgInjectAndResume(pi->hProcess, pi->dwProcessId, (flags & CREATE_SUSPENDED) ? nullptr : pi->hThread, g_dllPath);
        Wh_Log(L"child Telegram %lu: %ls", pi->dwProcessId, ok ? L"glass loaded" : L"glass not loaded");
    }
    return r;
}

// Telegram draws its window with the CPU when it finds no graphics card it can use
// (most virtual machines) or when that is set in its options. Then there is no
// surface that could become glass, and only this note in the log tells why.
// Returns 1 while a window is open like that, 0 while there is no window, -1 when
// Telegram does use the graphics card.
static int WindowWithoutSurface() {
    { std::lock_guard<std::mutex> l(g_gpuMx); if (!g_gpu.empty()) return -1; }
    bool open = false;
    EnumWindows([](HWND h, LPARAM p) -> BOOL {
        if (!IsWindowVisible(h) || IsIconic(h) || !IsMainWindow(h)) return TRUE;
        *(bool*)p = true;
        return FALSE;
    }, (LPARAM)&open);
    return open;
}

// Re-reads settings.ini when it changes.
static DWORD WINAPI SettingsWatcher(LPVOID) {
    FILETIME last = {};
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (GetFileAttributesExW(g_ini, GetFileExInfoStandard, &a)) last = a.ftLastWriteTime;
    int waited = 0;         // seconds a window has been open without a surface; -1: settled
    for (;;) {
        Sleep(1000);
        if (waited >= 0) {
            int w = WindowWithoutSurface();
            waited = w > 0 ? waited + 1 : w;
            if (waited == 15) {
                Wh_Log(L"no glass: Telegram draws its window without Direct3D 11 (no usable graphics card, or switched off in Telegram's settings)");
                waited = -1;
            }
        }
        if (!GetFileAttributesExW(g_ini, GetFileExInfoStandard, &a)) continue;
        if (CompareFileTime(&a.ftLastWriteTime, &last) == 0) continue;
        last = a.ftLastWriteTime;
        Wh_Log(L"settings changed");
        Wh_ModSettingsChanged();
    }
}

// Runs once, outside the loader lock. The launcher waits for the "ready" event
// before letting Telegram's main thread run, so the hooks are in place before
// Telegram creates its window.
static DWORD WINAPI InitThread(LPVOID) {
    wchar_t evName[64];
    swprintf(evName, 64, L"Local\\TelegramLiquidGlassReady_%lu", GetCurrentProcessId());
    HANDLE ready = OpenEventW(EVENT_MODIFY_STATE, FALSE, evName);
    bool ok = MH_Initialize() == MH_OK && Wh_ModInit();
    if (ok) Wh_SetFunctionHook((void*)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "CreateProcessW"), (void*)CreateProcessW_hook, (void**)&CreateProcessW_orig);
    ok = ok && MH_EnableHook(MH_ALL_HOOKS) == MH_OK;
    Wh_Log(ok ? L"engine started" : L"engine failed to start; Telegram runs unchanged");
    if (ready) { SetEvent(ready); CloseHandle(ready); }
    if (ok) CloseHandle(CreateThread(nullptr, 0, SettingsWatcher, nullptr, 0, nullptr));
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        InitializeCriticalSection(&g_logCs);
        GetModuleFileNameW(inst, g_dllPath, MAX_PATH);
        wcscpy(g_dir, g_dllPath);
        wchar_t* slash = wcsrchr(g_dir, L'\\');
        if (slash) slash[1] = 0;
        swprintf(g_ini, MAX_PATH, L"%lssettings.ini", g_dir);
        swprintf(g_log, MAX_PATH, L"%lsengine.log", g_dir);
        wcscpy(g_dumpDir, g_dir);
        // Keep the log small: start fresh when it grows past 256 KB.
        WIN32_FILE_ATTRIBUTE_DATA a;
        if (GetFileAttributesExW(g_log, GetFileExInfoStandard, &a) && a.nFileSizeLow > 256 * 1024) DeleteFileW(g_log);
        // Only ever run inside Telegram.exe.
        wchar_t host[MAX_PATH];
        GetModuleFileNameW(nullptr, host, MAX_PATH);
        const wchar_t* hostName = wcsrchr(host, L'\\');
        if (!hostName || _wcsicmp(hostName + 1, L"Telegram.exe")) return TRUE;
        HANDLE t = CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr);
        if (t) CloseHandle(t);
    }
    return TRUE;
}
