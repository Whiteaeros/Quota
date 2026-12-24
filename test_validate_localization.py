# Copyright (C) 2026 Kaleb Rounsevel
# SPDX-License-Identifier: GPL-3.0-or-later

import configparser
import os
import pathlib
import re
import shutil
import struct
import tempfile
import unittest

import native_toolchain


ROOT = pathlib.Path(__file__).resolve().parent
MEDIA = pathlib.Path(os.environ.get("STATS_MEDIA_SOVIET") or pathlib.Path.home() /
                     ".local/share/Steam/steamapps/common/SovietRepublic/media_soviet")
SHIPPED = ("en", "ru", "pl", "de", "zh_cn")
BTF = {
    "en": "English", "ru": "Russian", "pl": "Polish", "de": "German",
    "zh_cn": "Chinese", "zh_tw": "ChineseTraditional", "cs": "Czech", "sk": "Slovak",
    "fr": "French", "es": "Spanish", "it": "Italian", "pt_br": "PortugueseBrazil",
    "hu": "Hungarian", "tr": "Turkish", "uk": "Ukrainian", "bg": "Bulgarian",
    "ro": "Romanian", "sr": "Serbian", "ja": "Japanese", "ko": "Korean",
}


def btf_probe(path):
    # Header and 10-byte index records are big endian. Offsets and lengths count
    # UTF-16 code units relative to the data block, excluding the trailing NUL.
    data = path.read_bytes()
    count, size, units = struct.unpack_from(">III", data)
    start = 12 + count * 10
    if size != len(data) or start + units * 2 != size:
        raise ValueError(f"Unexpected BTF header in {path}")
    (offset, length), = [(pos, n) for key, pos, n in struct.iter_unpack(">IIH", data[12:start])
                         if key == 301]
    left = start + 2 * offset
    right = left + 2 * length
    if data[right:right + 2] != b"\0\0":
        raise ValueError(f"Missing 301 terminator in {path}")
    return data[left:right].decode("utf-16-be")


class StatsLocalizationSourceContract(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source = (ROOT / "stats_localization.cpp").read_text(encoding="utf-8")
        cls.render = (ROOT / "stats_render.cpp").read_text(encoding="utf-8")
        cls.ini = (ROOT / "stats.ini").read_text(encoding="utf-8")
        cls.strings = (ROOT / "stats_strings.ini").read_text(encoding="utf-8")

    def test_table_contains_required_english_and_russian_h1_copy(self):
        for value in (
            "heat_generated = Heat generated",
            "heat_generated = Выработка тепла",
            "heating_history = История работы",
            "throughput = Выпуск и расход",
            "fuel_storage = Хранение топлива",
            "staffing_factor = Персонал и выпуск",
            "gj_per_workday = ГДж/день",
            "tonnes_per_workday = т/день",
        ):
            self.assertIn(value, self.strings)

    def test_player_copy_uses_plain_units_and_groups_jobs_by_destination_and_good(self):
        english = self.strings.split("[en]")[1].split("[ru]")[0]
        for line in english.splitlines():
            if " = " in line:
                key, value = line.split(" = ", 1)
                self.assertNotRegex(value.lower(), r"\b(stockouts?|workdays?|exposure|factor|ticks?)\b", key)
        self.assertIn("lowest fill: {1} ({2}, {3}%, {4} trips)", english)
        self.assertIn("dash_route = Destination", english)
        self.assertIn("job_sources = {0} sources", english)

    def probes(self):
        return re.findall(r'\{ "([a-z_]+)", L"([^"]+)" \}', self.source)

    def test_probe_table_is_complete_and_unique(self):
        rows = self.probes()
        self.assertCountEqual([key for key, _ in rows], BTF.keys())
        self.assertEqual(len(set(text for _, text in rows)), 20)

    @unittest.skipUnless(MEDIA.is_dir(), "set STATS_MEDIA_SOVIET to check shipped language files")
    def test_all_shipped_probes_match_exactly(self):
        actual = {code: btf_probe(MEDIA / f"soviet{name}.btf") for code, name in BTF.items()}
        self.assertEqual(len(set(actual.values())), 20)
        self.assertEqual(actual, dict(self.probes()))

    @unittest.skipUnless((MEDIA / "fontsbitmap").is_dir(), "game bitmap fonts not installed")
    def test_arial_and_chinese_bitmap_coverage(self):
        fonts = MEDIA / "fontsbitmap"

        def advances(name):
            data = (fonts / "data" / name).read_bytes()
            self.assertEqual(data[:4], b"BMF\x03")
            pos = 4
            while pos < len(data):
                kind, size = struct.unpack_from("<BI", data, pos)
                pos += 5
                if kind == 4:  # BMFont character records, 20 bytes each
                    return {key: advance for key, width, height, advance in
                            struct.iter_unpack("<I4xHH4xh2x", data[pos:pos + size]) if width and height}
                pos += size
            self.fail(f"{name} has no glyph block")

        for suffix, filename in (("", "arial.fnt"), ("_ch", "chinese.fnt")):
            config = (fonts / f"font_config{suffix}.ini").read_text(encoding="ascii")
            self.assertRegex(config, rf'face\s+"Arial"[^}}]+binary\s+"{re.escape(filename)}"')
        arial = advances("arial.fnt")
        for letter in "ąćęłńóśźżĄĆĘŁŃÓŚŹŻäöüßÄÖÜ":
            self.assertGreater(arial.get(ord(letter), 0), 0, letter)
        chinese = advances("chinese.fnt")
        data = (MEDIA / "sovietChinese.btf").read_bytes()
        start = 12 + struct.unpack_from(">I", data)[0] * 10
        han = {ord(c) for c in data[start:].decode("utf-16-be") if "\u4e00" <= c <= "\u9fff"}
        self.assertTrue(han)
        self.assertTrue(han.isdisjoint(arial))
        self.assertEqual({chinese.get(code) for code in han}, {38})

        for code in SHIPPED:
            strings = self.language(code)
            chars = {ch for value in strings.values() for ch in value if not ch.isspace()}
            # The game's Chinese font also renders the non-Chinese languages.
            for font in ([chinese] if code == "zh_cn" else [arial, chinese]):
                self.assertEqual([], sorted(ch for ch in chars if font.get(ord(ch), 0) <= 0), code)

    def read_table(self, path):
        data = path.read_bytes()
        self.assertFalse(data.startswith(b"\xef\xbb\xbf"), path)
        self.assertNotRegex(data.replace(b"\r\n", b""), rb"[\r\n]", path)
        table = configparser.ConfigParser(interpolation=None, delimiters=("=",))
        table.optionxform = str  # The native key lookup is case-sensitive.
        table.read_string(data.decode("utf-8"))
        return table

    def language(self, code):
        table = self.read_table(ROOT / "lang" / f"{code}.ini")
        self.assertEqual(table.sections(), [code])
        return dict(table[code])

    def test_language_files_match_legacy_and_preserve_arguments(self):
        legacy = self.read_table(ROOT / "stats_strings.ini")
        self.assertEqual(legacy.sections(), ["en", "ru"])
        english = legacy["en"]
        keys = self.source.split("kKeys[STATS_TEXT_COUNT] = {", 1)[1].split("};", 1)[0]
        self.assertCountEqual(re.findall(r'"([^"]+)"', keys), english)
        for code in SHIPPED:
            with self.subTest(code=code):
                strings = self.language(code)
                if code in legacy:
                    self.assertEqual(strings, dict(legacy[code]))
                self.assertEqual(set(strings), set(english))
                for key, text in strings.items():
                    self.assertTrue(text, key)
                    self.assertNotRegex(re.sub(r"\{[0-5]\}", "", text), r"[{}]", key)
                    self.assertCountEqual(re.findall(r"\{\d\}", text),
                                          re.findall(r"\{\d\}", english[key]), key)

    def test_dashboard_labels(self):
        for code, expected in {
            "en": {"waiting": "Waiting", "served": "Served / d", "abandoned": "Gave up %",
                   "bus_fill": "Bus fill %", "missing_workers": "Missing workers %"},
            "de": {"tab_logistics": "Logistik", "jobs": "Touren", "type_technical": "Technik",
                   "col_building": "Geb."},
            "pl": {"line_loads": "Peł/cz/pu"},
            "zh_cn": {"tab_logistics": "物流", "jobs": "运单", "restored": "已恢复默认设置，阈值已生效。",
                      "alert_gone": "目标缺货占全天 {0}%", "fill": "装载%", "full": "满载%"},
        }.items():
            strings = self.language(code)
            for key, value in expected.items():
                self.assertEqual(strings[f"dash_{key}"], value, code)

    def test_auto_detection_uses_native_lookup_without_a_hook(self):
        self.assertIn("g_getString(g_exeBase + STATS_LANGUAGE_OBJECT_RVA, 301)", self.source)
        self.assertIn("Следующая страница", self.source)
        self.assertNotIn("PatchIat", self.source)
        self.assertIn("language = en", self.ini)

    def test_heat_renderer_uses_translated_keys_and_fuel_generic_labels(self):
        for key in (
            "STATS_TEXT_HEAT_GENERATED",
            "STATS_TEXT_HEATING_HISTORY",
            "STATS_TEXT_THROUGHPUT",
            "STATS_TEXT_FUEL_CONSUMED",
            "STATS_TEXT_FUEL_STORAGE",
            "STATS_TEXT_FUEL_STOCK",
            "STATS_TEXT_STAFFING_FACTOR",
            "STATS_TEXT_WORKERS_PRESENT",
        ):
            self.assertIn(key, self.render)
        self.assertNotIn('L"%ls consumed"', self.render)
        self.assertNotIn('L"%ls stock"', self.render)

    def test_factory_truncation_warning_is_fully_removed(self):
        header = (ROOT / "stats_localization.h").read_text(encoding="utf-8")
        for source in (self.render, self.source, self.strings, header):
            self.assertNotIn("history_truncated", source.lower())
            self.assertNotIn("STATS_TEXT_HISTORY_TRUNCATED", source)
            self.assertNotIn("archiveTruncated", source)


class NativeLocalization(unittest.TestCase):
    def test_language_selection_reload_and_per_key_fallback(self):
        tmp = tempfile.TemporaryDirectory(prefix="localization-", ignore_cleanup_errors=True)
        self.addCleanup(tmp.cleanup)
        workspace = pathlib.Path(tmp.name)
        tools = native_toolchain.find(workspace)
        if not tools:
            self.skipTest("needs MSVC, or zig and wine")
        self.addCleanup(tools.close)
        plugins = workspace / "plugins"
        lang = plugins / "lang"
        lang.mkdir(parents=True)
        for code in ("en", "ru"):
            shutil.copyfile(ROOT / "lang" / f"{code}.ini", lang / f"{code}.ini")
        (plugins / "stats_strings.ini").write_bytes(b"[en]\nfuel=legacy EN\n[ru]\nfuel=legacy RU\n")
        (lang / "pl.ini").write_bytes(
            b"# no section\nheat_generated=bad\xff\nbad line\nfuture_key=ignored\n"
            b"fuel_storage=" + b"x" * 512 + b"\nfuel_stock=a\nfuel_stock=b\n"
            b"point_missing={1}\npoint_value = {1} = {0}\n" + "fuel=Węgiel".encode())
        (lang / "zh_cn.ini").write_bytes("[ZH_CN]\r\nfuel=燃料\r\n".encode())
        (lang / "de.ini").write_bytes(b"\xef\xbb\xbffuel=broken\n")
        (lang / "fr.ini").write_bytes(b"[es]\nfuel=wrong\n")
        source = workspace / "localization_test.cpp"
        source.write_text(HARNESS, encoding="ascii")
        obj = source.with_suffix(tools.object_suffix)
        exe = source.with_suffix(".exe")
        tools.compile(source, obj, ROOT)
        tools.link([obj], exe)
        result = tools.run(exe, workspace)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


HARNESS = r'''
// Exercise the actual Windows decoder and file API, not a Python port.
#include "stats_localization.cpp"
#include <stdarg.h>
#define CHECK(expr) do { if (!(expr)) { printf("line %d: %s\n", __LINE__, #expr); return 1; } } while (0)
static const char* setting = "Auto";
static const wchar_t* probe;
static int probes, logs;
static char summary[256];
static unsigned char image[STATS_LANGUAGE_OBJECT_RVA + 8];
static int Config(const char*, const char*, const char*, char* out, int n, const char*)
{ return snprintf(out, n, "%s", setting); }
static void Log(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    vsnprintf(summary, sizeof(summary), fmt, args);
    va_end(args);
    ++logs;
}
static int Readable(const void* address, size_t) { return address != NULL; }
static wchar_t* Probe(void* obj, int id)
{
    ++probes;
    return obj == image + STATS_LANGUAGE_OBJECT_RVA && id == 301 ? (wchar_t*)probe : NULL;
}
static bool Text(StatsTextId id, const wchar_t* expected) { return !wcscmp(StatsText(id), expected); }
static bool Code(const char* expected) { return !strcmp(StatsLanguageCode(), expected); }
static HANDLE borrowed, switched;
static DWORD WINAPI ReadAcrossSwitch(void*)
{
    const wchar_t* fuel = StatsText(STATS_TEXT_FUEL);
    SetEvent(borrowed);
    CHECK(WaitForSingleObject(switched, 5000) == WAIT_OBJECT_0);
    wchar_t formatted[64];
    StatsFormat(formatted, 64, STATS_TEXT_POINT_VALUE, fuel, L"Y");
    CHECK(!wcscmp(formatted, L"W\u0119giel: Y"));
    CHECK(Text(STATS_TEXT_FUEL, L"Fuel"));
    return 0;
}
int main(int argc, char** argv)
{
    TsmHost host = {};
    host.configString = Config; host.readablePtr = Readable; host.log = Log; host.baseDir = argv[1];
    CHECK(SetCurrentDirectoryA(host.baseDir));
    for (int i = 1; i < _countof(kLanguages); ++i)
    {
        probes = logs = 0;
        StatsLocalizationInit(&host, image, Probe);
        CHECK(!probes && !logs);
        probe = kLanguages[i].probe;
        CHECK(Code(kLanguages[i].code) && Code(kLanguages[i].code));
        CHECK(probes == 1 && logs == 1);
    }
    probe = L"unknown";
    CHECK(StatsSetLanguageOverride("AUTO") && Code("en"));
    CHECK(Text(STATS_TEXT_HEAT_GENERATED, L"Heat generated") && strstr(summary, "fallback_en=0"));
    for (int id = 0; id < STATS_TEXT_COUNT; ++id)
        CHECK(Text((StatsTextId)id, kEnglish[id]));
    CHECK(StatsSetLanguageOverride("RU") && Code("ru") && strstr(summary, "fallback_en=0"));
    CHECK(Text(STATS_TEXT_HEAT_GENERATED, L"\u0412\u044b\u0440\u0430\u0431\u043e\u0442\u043a\u0430 \u0442\u0435\u043f\u043b\u0430"));
    CHECK(!StatsSetLanguageOverride("../en") && !StatsSetLanguageOverride(NULL) && Code("ru"));
    CHECK(StatsSetLanguageOverride("PT") && Code("pt_br"));
    CHECK(StatsSetLanguageOverride("zh") && Code("zh_cn") && Text(STATS_TEXT_FUEL, L"\u71c3\u6599"));
    setting = " PL ";
    StatsLocalizationInit(&host, image, Probe);
    CHECK(Code("pl") && strstr(summary, "loaded=2 "));
    CHECK(Text(STATS_TEXT_FUEL, L"W\u0119giel"));
    CHECK(Text(STATS_TEXT_THROUGHPUT, L"Output")); // omitted
    CHECK(Text(STATS_TEXT_HEAT_GENERATED, L"Heat generated")); // invalid UTF-8
    CHECK(Text(STATS_TEXT_FUEL_STORAGE, L"Fuel storage")); // too long
    CHECK(Text(STATS_TEXT_FUEL_STOCK, L"Fuel stock")); // duplicate
    CHECK(Text(STATS_TEXT_POINT_MISSING, L"{0}: no full day data")); // wrong arguments
    wchar_t formatted[64];
    StatsFormat(formatted, 64, STATS_TEXT_POINT_VALUE, L"X", L"Y");
    CHECK(!wcscmp(formatted, L"Y = X"));
    borrowed = CreateEventA(NULL, TRUE, FALSE, NULL);
    switched = CreateEventA(NULL, TRUE, FALSE, NULL);
    HANDLE reader = CreateThread(NULL, 0, ReadAcrossSwitch, NULL, 0, NULL);
    CHECK(reader && WaitForSingleObject(borrowed, 5000) == WAIT_OBJECT_0);
    CHECK(DeleteFileA("plugins\\lang\\pl.ini"));
    CHECK(StatsSetLanguageOverride("pl") && Text(STATS_TEXT_FUEL, L"Fuel"));
    SetEvent(switched);
    DWORD result;
    CHECK(WaitForSingleObject(reader, 5000) == WAIT_OBJECT_0);
    CHECK(GetExitCodeThread(reader, &result) && result == 0);
    CloseHandle(reader); CloseHandle(borrowed); CloseHandle(switched);
    CHECK(StatsSetLanguageOverride("de") && Text(STATS_TEXT_FUEL, L"Fuel")); // BOM
    CHECK(StatsSetLanguageOverride("fr") && Text(STATS_TEXT_FUEL, L"Fuel")); // wrong section
    CHECK(MoveFileA("plugins\\lang", "plugins\\backup"));
    CHECK(StatsSetLanguageOverride("ru") && Text(STATS_TEXT_FUEL, L"legacy RU"));
    CHECK(StatsSetLanguageOverride("en") && Text(STATS_TEXT_FUEL, L"legacy EN"));
    setting = "unknown";
    StatsLocalizationInit(&host, image, Probe);
    CHECK(Code("en"));
    // Host folders now empty; only the module directory has the tables.
    CHECK(MoveFileA("plugins\\backup", "lang"));
    CHECK(MoveFileA("plugins\\stats_strings.ini", "stats_strings.ini"));
    CHECK(SetCurrentDirectoryA("plugins"));
    host.pluginDir = ".";
    CHECK(StatsSetLanguageOverride("ru") && strstr(summary, "source=lang") && strstr(summary, "fallback_en=0"));
    CHECK(DeleteFileA("..\\lang\\en.ini"));
    CHECK(StatsSetLanguageOverride("en") && Text(STATS_TEXT_FUEL, L"legacy EN"));
    return 0;
}
'''


if __name__ == "__main__":
    unittest.main()
