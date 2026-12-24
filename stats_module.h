// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <windows.h>
#include <string.h>

// Workshop loaders keep pluginDir pointed at the game, not our installed DLL.
inline bool StatsModuleDirectory(char (&dir)[MAX_PATH])
{
    HMODULE mod;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)&StatsModuleDirectory, &mod)) return false;
    DWORD n = GetModuleFileNameA(mod, dir, MAX_PATH);
    if (!n || n >= MAX_PATH) return false;
    char* slash = strrchr(dir, '\\');
    if (!slash) return false;
    *slash = 0;
    return true;
}
