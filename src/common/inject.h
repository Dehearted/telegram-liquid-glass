// Loads TelegramLiquidGlass.dll into a process that was created suspended, waits
// until the engine has installed its hooks, then lets the process run.
// Shared by the launcher (TelegramLiquidGlass.exe) and the engine (for Telegram
// restarting itself).
#pragma once
#include <windows.h>
#include <wchar.h>

// Returns true if the engine reported ready. The thread is resumed in every case
// when resumeThread is non-null, so Telegram can never be left hanging.
static bool TlgInjectAndResume(HANDLE process, DWORD pid, HANDLE resumeThread, const wchar_t* dllPath) {
    bool ok = false;
    wchar_t evName[64];
    swprintf(evName, 64, L"Local\\TelegramLiquidGlassReady_%lu", pid);
    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, evName);
    size_t bytes = (wcslen(dllPath) + 1) * sizeof(wchar_t);
    void* remote = VirtualAllocEx(process, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (remote && WriteProcessMemory(process, remote, dllPath, bytes, nullptr)) {
        auto loadLibrary = (LPTHREAD_START_ROUTINE)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW");
        HANDLE t = CreateRemoteThread(process, nullptr, 0, loadLibrary, remote, 0, nullptr);
        if (t) {
            // LoadLibrary itself, then the engine's init (hooks) signals `ready`.
            if (WaitForSingleObject(t, 10000) == WAIT_OBJECT_0) {
                DWORD module = 0;
                GetExitCodeThread(t, &module);
                ok = module != 0 && ready && WaitForSingleObject(ready, 8000) == WAIT_OBJECT_0;
            }
            CloseHandle(t);
        }
    }
    if (remote) VirtualFreeEx(process, remote, 0, MEM_RELEASE);
    if (ready) CloseHandle(ready);
    if (resumeThread) ResumeThread(resumeThread);
    return ok;
}
