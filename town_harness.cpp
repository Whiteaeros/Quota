// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "stats_render.h"

#include "stats_town.h"

static int failures;
static void Check(const char* claim, bool ok)
{
    printf("CHECK %s=%d\n", claim, ok ? 1 : 0);
    if (!ok) ++failures;
}

int main()
{
    static_assert(sizeof(wchar_t) == 2 && sizeof(void*) == 8, "Nov 24 x64 layout");
    unsigned char building[0x214] = {};
    unsigned char city[0x1C0] = {};
    const unsigned char* town = city;
    wchar_t name[128] = { 0x0413, 0x0430, L'%', 0xD83C, 0xDFD9 };
    memcpy(city + 0x10, name, sizeof(name));
    memcpy(building + 0x114, L"Mill", sizeof(L"Mill"));
    wchar_t out[128] = { L'?' };
    Check("outside", !StatsBuildingTown(building, out, 128) && !out[0]);
    memcpy(building + 0x108, &town, sizeof(town));
    Check("assigned", StatsBuildingTown(building, out, 6) && !memcmp(out, name, 6 * sizeof(wchar_t)));
    out[5] = L'!';
    Check("short_buffer", !StatsBuildingTown(building, out, 5) && !out[0] && out[5] == L'!');
    out[0] = L'!';
    Check("no_space", !StatsBuildingTown(building, out, 0) && out[0] == L'!' &&
          !StatsBuildingTown(building, NULL, 128) && !StatsBuildingTown(NULL, out, 128) && !out[0]);
    for (auto& c : name) c = L'X';
    memcpy(city + 0x10, name, sizeof(name));
    Check("unterminated", !StatsBuildingTown(building, out, 128) && !out[0]);
    name[127] = 0;
    memcpy(city + 0x10, name, sizeof(name));
    Check("renamed", StatsBuildingTown(building, out, 128) && !memcmp(out, name, sizeof(name)));
    name[126] = 0xD800;
    memcpy(city + 0x10, name, sizeof(name));
    Check("split_pair", !StatsBuildingTown(building, out, 128) && !out[0]);
    memcpy(city + 0x10, L"A\nB", sizeof(L"A\nB"));
    Check("line_break", !StatsBuildingTown(building, out, 128) && !out[0]);
    memcpy(city + 0x10, L"  ", sizeof(L"  "));
    Check("blank", !StatsBuildingTown(building, out, 128) && !out[0]);
    memcpy(city + 0x10, L"Town", sizeof(L"Town"));
    void* denied = VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_NOACCESS);
    memcpy(building + 0x108, &denied, sizeof(denied));
    Check("unreadable_name", denied && !StatsBuildingTown(building, out, 128) && !out[0]);
    Check("unreadable_slot", denied && !StatsBuildingTown(denied, out, 128) && !out[0]);
    VirtualFree(denied, 0, MEM_RELEASE);
    town = (const unsigned char*)8;
    memcpy(building + 0x108, &town, sizeof(town));
    out[0] = L'?';
    Check("fault", !StatsBuildingTown(building, out, 128) && !out[0]);
    return failures ? 1 : 0;
}
