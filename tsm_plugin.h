// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// tsm_plugin.h - the plugin-side glue over the loader ABI.
//
// tsm_abi.h describes the wire format. This header is the convenience layer on
// top of it: it caches the fields of the host table that get used constantly in
// file-scope variables, and wraps the host's function pointers in ordinary
// free functions so call sites read like calls rather than like table lookups.
//
// Include this instead of tsm_abi.h from the translation unit that owns the
// plugin's entry points:
//
//   #include "tsm_plugin.h"
//
//   extern "C" __declspec(dllexport) unsigned TsmPluginApiVersion(void)
//   { return TSM_API_VERSION; }
//
//   extern "C" __declspec(dllexport) int TsmPluginInit(const TsmHost* host,
//                                                      TsmPluginInfo* info)
//   { TsmBind(host); ... }
//
// Everything here is header-only and static, so each translation unit that
// includes it gets a private copy of the cached state. Only one TU in this
// plugin does; the rest include tsm_abi.h and keep their own pointers.

#ifndef TSM_PLUGIN_H
#define TSM_PLUGIN_H

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <intrin.h>

#include "tsm_abi.h"
#include "tsm_util.h"

// Module names used when resolving imports.
#define DLL_ENGINE "C3DDLL64.dll"
#define DLL_STDIO  "api-ms-win-crt-stdio-l1-1-0.dll"

// Cached from the host table by TsmBind. Valid from TsmPluginInit onward.
static const TsmHost*   H;
static HMODULE          g_exe;        // SOVIET64.exe
static BYTE*            g_exeBase;    // ASLR-adjusted; add an RVA
static SIZE_T           g_exeSize;
static HMODULE          g_engine;     // C3DDLL64.dll, may be null
static const char*      g_baseDir;
static CRITICAL_SECTION g_lock;

// Logging shorthand.
#define Logf (H->log)

// Caches the host table. Call this first, from TsmPluginInit, before anything
// else in this header is used.
static void TsmBind(const TsmHost* host)
{
    H         = host;
    g_exe     = (HMODULE)host->exeModule;
    g_exeBase = host->exeBase;
    g_exeSize = host->exeSize;
    g_engine  = (HMODULE)host->engineModule;
    g_baseDir = host->baseDir;
    InitializeCriticalSection(&g_lock);
}

static void** FindIatSlot(HMODULE mod, const char* dll, const char* fn)
{
    return H->findIatSlot((void*)mod, dll, fn);
}

static bool PatchIat(HMODULE mod, const char* dll, const char* fn,
                     void* detour, void** original, const char* label)
{
    return H->patchIat((void*)mod, dll, fn, detour, original, label) != 0;
}

static bool InstallInlineHook(void* target, void* detour, void** trampoline,
                              const BYTE* expect, size_t stolen, const char* label)
{
    return H->installInlineHook(target, detour, trampoline, expect, stolen, label) != 0;
}

static BYTE* AllocNear(BYTE* anchor, SIZE_T size)
{
    return H->allocNear(anchor, size);
}

static bool ReadablePtr(const void* p, size_t n)
{
    return H->readablePtr(p, n) != 0;
}

// Intended for a __try filter expression; pass GetExceptionInformation().
static LONG FaultFilter(const char* what, PEXCEPTION_POINTERS ep)
{
    return H->faultFilter(what, (void*)ep);
}

// Opens a plugin-private log next to the loader's own. The sharing flags matter:
// the game keeps these handles open, so without them nothing else can read the
// file while the game runs.
static HANDLE TsmOpenLog(const char* name)
{
    char path[MAX_PATH];
    if (_snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\%s", g_baseDir, name) < 0)
        return INVALID_HANDLE_VALUE;

    return CreateFileA(path, GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
}

static void TsmWrite(HANDLE h, const char* s, int len)
{
    if (h == INVALID_HANDLE_VALUE || h == NULL || len <= 0) return;
    DWORD written = 0;
    WriteFile(h, s, (DWORD)len, &written, NULL);
}

#endif // TSM_PLUGIN_H
