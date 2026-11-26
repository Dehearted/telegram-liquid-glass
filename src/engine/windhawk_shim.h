// Minimal stand-ins for the Windhawk mod API, so the standalone engine compiles
// the exact same source as the Windhawk mod (mod/telegram-liquid-glass.wh.cpp).
// Hooks are installed with MinHook; settings come from settings.ini next to the DLL.
#pragma once
#include <windows.h>
#include <stdarg.h>
#include <stdio.h>
#include <wchar.h>
#include "MinHook.h"

void Wh_Log(const wchar_t* fmt, ...);
PCWSTR Wh_GetStringSetting(PCWSTR name);
void Wh_FreeStringSetting(PCWSTR s);
int Wh_GetIntSetting(PCWSTR name);
BOOL Wh_SetFunctionHook(void* target, void* hook, void** original);
