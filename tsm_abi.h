// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// tsm_abi.h - our own declaration of the binary interface TesmioLoader uses to
// load and talk to a plugin.
//
// This file exists so the stats plugin can be built with no reference at all to
// the TesmioLoader source tree. It is an interface description: entry-point
// signatures, the host function-pointer table's layout, and the two version
// constants the loader checks. It deliberately contains no implementations.
//
// Field order, field types and the version constant below MUST stay in step
// with the loader that is actually installed, because the loader hands the
// plugin a pointer to a struct it allocated - get the layout wrong and the
// plugin reads the wrong slot rather than failing cleanly. TSM_API_VERSION is
// the guard: the loader refuses any plugin that reports a number other than its
// own, so a shape change on either side turns into a clean refusal at load time.
//
// Only what this plugin needs is declared. The loader also publishes optional
// inter-plugin services (a deposit registry and a mod-resource registry); this
// plugin consumes neither, so neither appears here.
//
// Everything that crosses the DLL boundary is a POD or a C string. The loader
// and every plugin are built /MT, so each has a private CRT: nothing allocated
// on one side may be freed on the other.

#ifndef TSM_ABI_H
#define TSM_ABI_H

#include <stddef.h>

// The loader compares this against its own and refuses a mismatch.
#define TSM_API_VERSION 3u

#ifdef __cplusplus
extern "C" {
#endif

// The table of host services. The loader passes a pointer to its own instance
// into TsmPluginInit; every pointer in it stays valid for the life of the
// process. Do not reorder, insert or remove anything without bumping
// TSM_API_VERSION.
typedef struct TsmHost
{
    unsigned    apiVersion;      // TSM_API_VERSION the host was built with
    unsigned    structSize;      // sizeof(TsmHost) as the host sees it

    // --- process layout ---------------------------------------------------
    void*          exeModule;    // HMODULE of SOVIET64.exe
    unsigned char* exeBase;      // ASLR-adjusted image base; add an RVA to it
    size_t         exeSize;
    void*          engineModule; // HMODULE of C3DDLL64.dll
    const char*    baseDir;      // folder holding tesmioloader.dll
    const char*    pluginDir;    // baseDir\plugins

    // --- logging ----------------------------------------------------------
    // Appends a timestamped line to tesmioloader.log.
    void (*log)(const char* fmt, ...);

    // --- patching ---------------------------------------------------------

    // Locates an import-address-table slot in a module. Null when absent.
    void** (*findIatSlot)(void* module, const char* dll, const char* fn);

    // Replaces an IAT slot, storing the previous value in *original.
    // Non-zero on success.
    int (*patchIat)(void* module, const char* dll, const char* fn,
                    void* detour, void** original, const char* label);

    // Splices an absolute jump over `stolen` bytes of the target's prologue,
    // relocating them into a trampoline. `expect` must match the bytes at the
    // site exactly; on mismatch nothing is written and this returns 0.
    int (*installInlineHook)(void* target, void* detour, void** trampoline,
                             const unsigned char* expect, size_t stolen,
                             const char* label);

    // Executable memory within +/-2GB of `anchor`. Never freed.
    unsigned char* (*allocNear)(unsigned char* anchor, size_t size);

    // Non-zero when every byte of [p, p+n) is committed and readable.
    int (*readablePtr)(const void* p, size_t n);

    // Intended for the filter expression of a __try guarding reads of game
    // memory. Pass GetExceptionInformation(); returns EXCEPTION_EXECUTE_HANDLER.
    long (*faultFilter)(const char* what, void* exceptionPointers);

    // --- configuration ----------------------------------------------------
    // `iniName` is a bare file name resolved against baseDir. Values go through
    // the ANSI profile API, so keep them ASCII.
    int (*configInt)(const char* iniName, const char* section,
                     const char* key, int fallback);
    int (*configString)(const char* iniName, const char* section,
                        const char* key, char* out, int outSize,
                        const char* fallback);

    // --- inter-plugin services -------------------------------------------
    // A noticeboard the host neither interprets nor validates. Publish from
    // Init, look up from Start. This plugin uses neither, but both must stay
    // declared so the struct's size and layout match the host's.
    int         (*provide)(const char* service, unsigned version, const void* iface);
    const void* (*consume)(const char* service, unsigned version);

} TsmHost;

// Filled in by the plugin during Init. Both strings must outlive the call;
// string literals are the obvious choice.
typedef struct TsmPluginInfo
{
    const char* name;
    const char* version;
} TsmPluginInfo;

// The three entry points a plugin may export, by name:
//
//   TsmPluginApiVersion  required, called first, must do nothing but return
//                        TSM_API_VERSION.
//   TsmPluginInit        required. Read configuration; publish services. Do not
//                        hook anything here.
//   TsmPluginStart       optional, runs after every plugin's Init has returned.
//                        Look up services and install hooks here.
//
// A non-zero return from Init or Start means "I hooked nothing, unload me", and
// it has to be true: a plugin that spliced code can never be safely unloaded.
typedef unsigned (*TsmPluginApiVersionFn)(void);
typedef int      (*TsmPluginInitFn)(const TsmHost* host, TsmPluginInfo* info);
typedef int      (*TsmPluginStartFn)(void);

#define TSM_EXPORT_APIVERSION "TsmPluginApiVersion"
#define TSM_EXPORT_INIT       "TsmPluginInit"
#define TSM_EXPORT_START      "TsmPluginStart"

#ifdef __cplusplus
}
#endif

#endif // TSM_ABI_H
