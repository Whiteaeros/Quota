// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// Included inside Dash, after Readable(). Render thread only, between StatsDrawBarrier and
// FrameEndHook's StatsDrawRestore. No texture load, ownership, hook or retained game pointer.
// ../verify_rvas.py checks the Nov 24 build and follows the two names to these bindings.
#pragma once

namespace NativePanel
{
enum : DWORD
{
    Big = 0xAFE0, CloseButton = 0xB050, // in DB_GAME
    Panel = 0xA08070, Middle = 0xA34D90, Shaders = 0xA34DC8, DrawSlot = 0x8B1900,
    TextureTable = 0x188C58, ShaderTable = 0x188EE0, Bind = 0x18B70, Draw = 0xBB3C0 // DLL
};

template<size_t N>
bool Matches(const unsigned char* at, const char (&bytes)[N])
{
    return Readable(at, N - 1) && !memcmp(at, bytes, N - 1);
}

bool Compatible(unsigned char* dll)
{
    // Both calls pass (texture, stage zero, current shaders). The second also shows the
    // full UVs, depth zero and final bool for Draw. Reject other backends or moved exports.
    const HMODULE module = (HMODULE)dll;
    return (void*)GetProcAddress(module, "??_7C3DAPI_D3D11_TEXTURE@@6B@") == dll + TextureTable &&
           (void*)GetProcAddress(module, "??_7C3DAPI_D3D11_SHADERS@@6B@") == dll + ShaderTable &&
           (void*)GetProcAddress(module, "?SetTexture@C3DAPI_D3D11_TEXTURE@@UEAAXIPEAVC3DAPI_SHADERS@@@Z") == dll + Bind &&
           (void*)GetProcAddress(module, "?Draw@C3D_PANEL2D@@QEAAXMMMMM_N@Z") == dll + Draw &&
           Matches(g_exeBase + 0x726CC0,
                             "\x49\x8B\x8F\xE0\xAF\x00\x00\x33\xD2\x4C\x8B\x05\xF8\xE0\x30\x00"
                             "\x48\x8B\x01\xFF\x50\x70") &&
           Matches(g_exeBase + 0x728B95,
                             "\x49\x8B\x8F\x50\xB0\x00\x00\x33\xD2\x4C\x8B\x05\x23\xC2\x30\x00"
                             "\x48\x8B\x01\xFF\x50\x70\xC6\x44\x24\x30\x01\x48\x8D\x0D\xB9\xF4"
                             "\x2D\x00\xF3\x0F\x11\x7C\x24\x28\x41\x0F\x28\xD9\x0F\x28\xD7\xF3"
                             "\x44\x0F\x11\x4C\x24\x20\x0F\x28\xCF\xFF\x15\x2C\x8D\x18\x00") &&
           Matches(dll + 0x14250,
                             "\x48\x8D\x41\x26\xC3") &&
           Matches(dll + 0x18B70,
                             "\x4D\x85\xC0\x0F\x84\xAF\x00\x00\x00\x48\x89\x5C\x24\x10\x48\x89"
                             "\x74\x24\x18\x57\x48\x83\xEC\x20\x83\x79\x08\x01") &&
           Matches(dll + 0xBB3C0,
                             "\x48\x8B\xC4\x48\x89\x58\x10\x48\x89\x70\x18\x48\x89\x78\x20\x55"
                             "\x41\x54\x41\x55\x41\x56\x41\x57") &&
           Matches(dll + 0xBC950,
                             "\x48\x8B\x03\x48\x8B\x8B\x78\x02\x00\x00\x48\x89\x48\x38");
}

bool ResourceReady(void* pointer)
{
    if (!StatsSampleRange(pointer, sizeof(void*))) return false;
    (void)*(const volatile ULONG_PTR*)pointer; // under NativeWindowQuad's SEH, before mutation
    return true;
}

struct Quad
{
    typedef void (*SetTexture)(void*, unsigned, void*);
    typedef void (*DrawPanel)(void*, float, float, float, float, float, bool);
    unsigned char *texture, *shaders, *panel;
    SetTexture bind;
    DrawPanel draw;

    __declspec(noinline) bool Ready(bool closeButton)
    {
        static int compatible; // only the immutable code checks, never the live resources
        if (!g_host || !g_host->engineModule || !g_exeBase || g_host->exeSize < Shaders + sizeof(void*)) return false;
        unsigned char* dll = (unsigned char*)g_host->engineModule;
        if (!compatible) compatible = Compatible(dll) ? 1 : -1;
        if (compatible < 0) return false;

        unsigned char* slot = g_exeBase + DB_GAME + (closeButton ? CloseButton : Big);
        panel = g_exeBase + Panel;
        if (!StatsSampleRange(slot, sizeof(void*)) || !StatsSampleRange(g_exeBase + Shaders, sizeof(void*)) ||
            !StatsSampleRange(g_exeBase + DrawSlot, sizeof(void*)) || !StatsSampleRange(panel, 0x6761)) return false;
        texture = *(unsigned char**)slot;
        shaders = *(unsigned char**)(g_exeBase + Shaders);
        // Only our normal BeginDraw(NULL, false): panel's shader active, not accumulating a vertex batch.
        if (*(void**)panel != g_exeBase + Middle || *(void**)(panel + 0x278) != shaders || panel[0x30D] ||
            !shaders || !StatsSampleRange(shaders, 0x1B0) || *(void**)shaders != dll + ShaderTable ||
            !ResourceReady(*(void**)(shaders + 0x1A8))) return false;
        // GetTextureFileName: +26h. Load2DFromFileInMemory sets type 1 and creates the
        // shader resource view at +138h. Never bind a missing, recycled or lost texture.
        if (!texture || !StatsSampleRange(texture, 0x140) || *(void**)texture != dll + TextureTable ||
            *(unsigned*)(texture + 8) != 1 || !ResourceReady(*(void**)(texture + 0x138))) return false;
        static const char big[] = "editor/window_big.png", close[] = "editor/window_close.png";
        if (memcmp(texture + 0x26, closeButton ? close : big, closeButton ? sizeof(close) : sizeof(big))) return false;

        if (!StatsSampleRange(dll + TextureTable + 0x70, sizeof(void*))) return false;
        bind = *(SetTexture*)(dll + TextureTable + 0x70);
        draw = *(DrawPanel*)(g_exeBase + DrawSlot);
        return (void*)bind == dll + Bind && (void*)draw == dll + Draw;
    }

    void Paint(float x, float y, float width, float height) const
    {
        // As in the graph quad at 32836A: full size, centre XYZ, Z rotation, RGBA. Leave the
        // pivot alone. From the first mutation on, faults belong to FrameEndHook, not a retry.
        bind(texture, 0, shaders);
        float* p = (float*)(panel + 0x288);
        p[0] = width;
        p[1] = height;
        p[2] = x + width * 0.5f;
        p[3] = y + height * 0.5f;
        p[4] = p[8] = 0.0f;
        p[9] = p[10] = p[11] = p[12] = 1.0f;
        draw(panel, 0.0f, 0.0f, 1.0f, 1.0f, 0.0f, true);
    }
};
} // namespace NativePanel

__declspec(noinline) bool NativeWindowQuad(bool closeButton, float x, float y, float width, float height)
{
    if (g_drawThread != GetCurrentThreadId() || !StatsDrawBatchIsOpen() ||
        !(width > 0 && height > 0) || !_finite(x) || !_finite(y) || !_finite(x + width) || !_finite(y + height)) return false;
    NativePanel::Quad quad;
    __try { if (!quad.Ready(closeButton)) return false; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }

    quad.Paint(x, y, width, height);
    return true;
}
