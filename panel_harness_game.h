// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// What the panel harnesses (wave2_panel_harness.cpp, wave3_harness.cpp) put in the place of the
// game: a window, the text queue, the line primitive, the expand control and the mouse. Include
// it inside an unnamed namespace, after stats_render.cpp and <stdarg.h>.
#include "stats_font_bounds.h"

int g_failures;
void Check(const char* name, bool ok)
{
    // A diagnostic with %ls can stop before its newline in the C locale.
    // Keep a failed CHECK on its own line for the test runner.
    if (!ok) putchar('\n');
    printf("CHECK %s=%d\n", name, ok ? 1 : 0);
    if (!ok) ++g_failures;
}

// --- the game, as far as a panel can see it --------------------------------------------------

unsigned char* g_image;
char g_font[2][64];
const char* g_language = "en";
FILE* g_dump;

struct DrawnText { float x, y, width, height; unsigned long colour; bool tooltip, small; wchar_t text[320]; };
DrawnText g_texts[512];
int g_textCount;
struct Line { float x0, y0, x1, y1, thickness; };
Line g_lines[8192];
int g_lineCount;
struct Control { float x, y; };
Control g_controls[256];
int g_controlCount;
int g_boxLine; // how many lines there were when the tooltip's text began; the last four are its border
float g_clickX = -1.0f, g_clickY = -1.0f, g_mouseX = -1.0f, g_mouseY = -1.0f;
float g_dpiNow = 1.0f;

template <typename T> T& At(void* object, size_t offset) { return *(T*)((unsigned char*)object + offset); }

// --- how wide the game's text is ---------------------------------------------------------------
// Both fonts are the game's arial.fnt, drawn for 64 pixels, at 17 and 22 times the scale. The file is
// read when there is a copy beside the plugins folder (the tests put one there if the game is
// installed). Without it these stand in: advances in its units of ' ' to '~', of the Russian A to ya, and
// of the other signs and narrow letters a text may have, none smaller than the shipped one with the
// widest kerning it has. test_wave3.py holds them against the file.
short g_kerning[0x500][0x500];
short g_advance[0x500];
bool g_shippedFont;

void LoadFont(const char* directory)
{
    using namespace StatsFontBounds;
    for (int i = 0; i < 0x500; ++i) g_advance[i] = 64; // whatever else: as wide as they come
    for (int i = 0; i < 95; ++i) g_advance[0x20 + i] = (short)kLatinAdvance[i];
    for (int i = 0; i < 64; ++i) g_advance[0x410 + i] = (short)kCyrillicAdvance[i];
    for (const auto& other : kOtherAdvance) g_advance[other[0]] = (short)other[1];
    for (const auto& pair : kPairAdvance) g_kerning[pair[0]][pair[1]] = (short)pair[2];
    char path[MAX_PATH];
    sprintf_s(path, "%s\\arial.fnt", directory);
    FILE* file = NULL;
    fopen_s(&file, path, "rb");
    if (file)
    {
        // BMFont, binary, version 3. Block 4 is characters of 20 bytes, block 5 pairs of 10.
        unsigned char magic[4] = {}, type = 0, record[20];
        int size = 0;
        g_shippedFont = fread(magic, 1, 4, file) == 4 && !memcmp(magic, "BMF\3", 4);
        while (g_shippedFont && fread(&type, 1, 1, file) == 1 && fread(&size, 4, 1, file) == 1)
        {
            const int step = type == 4 ? 20 : type == 5 ? 10 : 0;
            if (!step) { fseek(file, size, SEEK_CUR); continue; }
            for (int at = 0; at + step <= size && fread(record, 1, step, file) == (size_t)step; at += step)
                if (type == 4 && *(unsigned*)record < 0x500) g_advance[*(unsigned*)record] = *(short*)(record + 16);
                else if (type == 5 && *(unsigned*)record < 0x500 && *(unsigned*)(record + 4) < 0x500)
                    g_kerning[*(unsigned*)record][*(unsigned*)(record + 4)] = *(short*)(record + 8);
        }
        fclose(file);
    }
    printf("FONT %s\n", g_shippedFont ? "shipped" : "bounds");
}

// C3D_BITMAP_FONT rounds its size to whole pixels (C3DDLL64 0x1E046) and scales every advance by it.
float TextWidth(void* font, const wchar_t* text)
{
    int units = 0;
    for (int i = 0; text[i]; ++i)
    {
        units += text[i] < 0x500 ? g_advance[text[i]] : 64;
        if (text[i] < 0x500 && text[i + 1] < 0x500) units += g_kerning[text[i]][text[i + 1]];
    }
    return (float)units * floorf((font == g_font[1] ? 17.0f : 22.0f) * g_dpiNow + 0.5f) / 64.0f;
}
C3DRECT* FakeCalcRect(void* font, C3DRECT* out, float x, float y, const wchar_t* text)
{
    out->left = (int)x; out->top = (int)y;
    out->right = (int)(x + TextWidth(font, text) + 0.5f);
    out->bottom = (int)(y + (font == g_font[1] ? 17.0f : 22.0f) * g_dpiNow + 0.5f);
    return out;
}
// Whether the plugin can ask the font, as in the supported build, or has to estimate.
void Measure(bool on) { g_calcRectNoArg = on ? FakeCalcRect : NULL; InterlockedExchange(&g_tooltipMeasure, on ? 1 : -1); }

void AddText(void* font, float x, float y, unsigned long colour, const wchar_t* text, bool tooltip)
{
    if (g_textCount >= 512) return;
    DrawnText* out = &g_texts[g_textCount++];
    if (tooltip && !(g_textCount > 1 && g_texts[g_textCount - 2].tooltip)) g_boxLine = g_lineCount;
    out->x = x; out->y = y; out->colour = colour; out->tooltip = tooltip;
    out->small = font == g_font[1];
    out->width = TextWidth(font, text);
    out->height = g_dpiNow * (out->small ? 15.0f : 19.0f);
    wcsncpy_s(out->text, 320, text, _TRUNCATE);
}
void FakePrint(void*, void* font, float x, float y, unsigned long colour, const wchar_t* format, ...)
{
    wchar_t text[1024];
    va_list arguments;
    va_start(arguments, format);
    _vsnwprintf_s(text, 1024, _TRUNCATE, format, arguments);
    va_end(arguments);
    AddText(font, x, y, colour, text, false);
}
// Simulate a fault in the game's text queue, after subject lookup succeeded.
void FaultingPrint(void*, void*, float, float, unsigned long, const wchar_t*, ...)
{
    *(volatile int*)8 = 1;
}
void FakePrintNoArg(void*, void* font, float x, float y, unsigned long colour, const wchar_t* text)
{ AddText(font, x, y, colour, text, true); }
void FakeSegment(void*, const GraphSegmentCommand* command)
{
    if (g_lineCount < 8192)
        g_lines[g_lineCount++] = { (float)command->x0, (float)command->y0, (float)command->x1,
                                   (float)command->y1, command->thickness };
}
bool FakeExpand(void*, void*, float x, float y, bool collapsed, float)
{
    if (g_controlCount < 256) g_controls[g_controlCount++] = { x, y };
    bool hit = g_clickX >= x - 13.0f * g_dpiNow && g_clickX <= x + 13.0f * g_dpiNow &&
               g_clickY >= y - 13.0f * g_dpiNow && g_clickY <= y + 13.0f * g_dpiNow;
    return hit ? !collapsed : collapsed;
}
void* FakeMouse(void*, void* result)
{
    float* position = (float*)result;
    position[0] = g_mouseX; position[1] = g_mouseY; position[2] = 0.0f;
    return result;
}
void FakeBind() {}
int Readable_(const void* pointer, size_t size) { return pointer && size ? 1 : 0; }
long Filter(const char* where, void*) { printf("FAULT %s\n", where); ++g_failures; return EXCEPTION_EXECUTE_HANDLER; }
void Log(const char*, ...) {}
int ConfigString(const char*, const char*, const char* key, char* out, int size, const char* fallback)
{
    strncpy_s(out, (size_t)size, strcmp(key, "language") == 0 ? g_language : fallback ? fallback : "", _TRUNCATE);
    return (int)strlen(out);
}

unsigned char g_window[0x800];
unsigned char g_building[0x1400], g_type[0xE98];

// A building's window as the game makes it: mode 2, DPI*665 wide with its middle at +0x04, the content
// from DPI*305 left of that (0x724C69, 0x726313, C3DDLL64 0xBB450). At 1500 on a screen of 1920 it has
// all its width at DPI 1, and hangs over the right edge at 1.5 and 2.
void PlaceWindow()
{
    memset(g_window, 0, sizeof(g_window));
    At<float>(g_window, W_X) = 1500.0f;
    At<float>(g_window, W_Y) = 50.0f;
    At<float>(g_window, W_OFFX) = -305.0f * g_dpiNow;
    At<float>(g_window, W_WIDTH) = 665.0f * g_dpiNow;
    At<int>(g_window, W_WINDOW_MODE) = 2;
    At<int>(g_image, P_SCREEN_WIDTH) = 1920;
}
float FrameLeft() { return At<float>(g_window, W_X) - At<float>(g_window, W_WIDTH) * 0.5f; }
float FrameRight() { return At<float>(g_window, W_X) + At<float>(g_window, W_WIDTH) * 0.5f; }
// The left side of the scrollbar: DPI*20 wide, its middle DPI*29.5 inside the frame.
float TextRight() { return FrameRight() - 39.5f * g_dpiNow; }

void OpenWindow(int type)
{
    PlaceWindow();
    At<float>(g_window, W_BOTTOM) = 600.0f;
    At<float>(g_window, W_FRAME_HEIGHT) = 3000.0f;
    At<float>(g_window, W_FRAME_MAX) = 3000.0f;
    At<void*>(g_window, W_BUILDING) = g_building;
    At<void*>(g_building, B_TYPEDESC) = g_type;
    At<int>(g_type, T_BUILDING_TYPE) = type;
}

void SetDpi(float dpi) { g_dpiNow = dpi; At<float>(g_image, P_DPI) = dpi; }

void Begin()
{
    g_textCount = g_lineCount = g_controlCount = 0;
    At<float>(g_window, W_BOTTOM) = 600.0f;
}

void Dump(const char* scene)
{
    if (!g_dump) return;
    fprintf(g_dump, "SCENE %s\n", scene);
    for (int i = 0; i < g_lineCount; ++i)
        fprintf(g_dump, "L %g %g %g %g\n", g_lines[i].x0, g_lines[i].y0, g_lines[i].x1, g_lines[i].y1);
    for (int i = 0; i < g_controlCount; ++i) fprintf(g_dump, "C %g %g\n", g_controls[i].x, g_controls[i].y);
    for (int i = 0; i < g_textCount; ++i)
    {
        char utf8[1200] = {};
        WideCharToMultiByte(CP_UTF8, 0, g_texts[i].text, -1, utf8, sizeof(utf8) - 1, NULL, NULL);
        fprintf(g_dump, "T %g %g %d %08lX %d %s\n", g_texts[i].x, g_texts[i].y,
                (int)(g_texts[i].height / g_dpiNow), g_texts[i].colour, g_texts[i].tooltip ? 1 : 0, utf8);
    }
}

// What is not the tooltip begins in the frame and ends before the scrollbar.
bool InsideTheFrame(const char* scene)
{
    bool inside = true;
    for (int i = 0; i < g_textCount; ++i)
    {
        const DrawnText* a = &g_texts[i];
        if (a->tooltip || (a->x >= FrameLeft() && a->x + a->width <= TextRight())) continue;
        printf("  %s: %.1f to %.1f of %.1f to %.1f: %ls\n", scene, a->x, a->x + a->width, FrameLeft(), TextRight(), a->text);
        inside = false;
    }
    return inside;
}

// The tooltip's box within `left` to `right`, and its text within the box. False without a tooltip.
bool BoxInside(const char* scene, float left, float right)
{
    if (!g_textCount || !g_texts[g_textCount - 1].tooltip || g_boxLine < 4) return false;
    float from = 1e9f, to = -1e9f;
    for (int i = g_boxLine - 4; i < g_boxLine; ++i)
    {
        if (g_lines[i].x0 < from) from = g_lines[i].x0;
        if (g_lines[i].x1 > to) to = g_lines[i].x1;
    }
    bool inside = from >= left && to <= right;
    if (!inside) printf("  %s: box %.1f to %.1f of %.1f to %.1f\n", scene, from, to, left, right);
    for (int i = 0; i < g_textCount; ++i)
        if (g_texts[i].tooltip && (g_texts[i].x < from || g_texts[i].x + g_texts[i].width > to))
        {
            printf("  %s: out of its box, %.1f to %.1f: %ls\n", scene, g_texts[i].x, g_texts[i].x + g_texts[i].width, g_texts[i].text);
            inside = false;
        }
    return inside;
}

// The tooltip box covers what is under it. Everything else has to have a place of its own.
bool NothingOverlaps(const char* scene)
{
    bool clear = InsideTheFrame(scene);
    for (int i = 0; i < g_textCount; ++i)
    {
        const DrawnText* a = &g_texts[i];
        if (a->tooltip) continue;
        for (int j = i + 1; j < g_textCount; ++j)
        {
            const DrawnText* b = &g_texts[j];
            if (b->tooltip || a->x + a->width <= b->x || b->x + b->width <= a->x ||
                a->y + a->height * 0.8f <= b->y || b->y + b->height * 0.8f <= a->y) continue;
            printf("  %s: (%.0f,%.0f) '%ls' over (%.0f,%.0f) '%ls'\n", scene, a->x, a->y, a->text,
                   b->x, b->y, b->text);
            clear = false;
        }
    }
    return clear;
}

const DrawnText* Find(const wchar_t* part, bool tooltip = false)
{
    for (int i = 0; i < g_textCount; ++i)
        if (g_texts[i].tooltip == tooltip && wcsstr(g_texts[i].text, part)) return &g_texts[i];
    return NULL;
}
bool Shown(const wchar_t* part) { return Find(part) != NULL; }
// Tooltips are wrapped, so their lines are joined before looking.
bool Told(const wchar_t* part)
{
    static wchar_t all[4096];
    all[0] = 0;
    for (int i = 0; i < g_textCount; ++i)
        if (g_texts[i].tooltip) { wcscat_s(all, 4096, g_texts[i].text); wcscat_s(all, 4096, L" "); }
    return wcsstr(all, part) != NULL;
}
// Of a ticket in the dashboard, by its figures: the route on the same row, or on the one above, is whole or
// has at least 280 at DPI 1. A name cut to a few letters says nothing.
bool RouteCanBeRead(const DrawnText* figures)
{
    for (int i = 0; i < g_textCount; ++i)
    {
        const DrawnText* route = &g_texts[i];
        if (route == figures || route->tooltip || route->x > figures->x && route->y == figures->y || figures->y - route->y < -0.5f ||
            figures->y - route->y > 23.5f * g_dpiNow || wcschr(route->text, L'%')) continue;
        const size_t length = wcslen(route->text);
        return length > 3 && (wcscmp(route->text + length - 3, L"...") != 0 || route->width >= 280.0f * g_dpiNow);
    }
    return false;
}
void PointAt(float x, float y) { g_mouseX = x; g_mouseY = y; }
void Away() { g_mouseX = g_mouseY = -1000.0f; }
