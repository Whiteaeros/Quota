# Copyright (C) 2026 Kaleb Rounsevel
# SPDX-License-Identifier: GPL-3.0-or-later

import os
import pathlib
import subprocess
import tempfile
import unittest


ROOT = pathlib.Path(__file__).resolve().parent


def find_vcvars():
    candidates = []
    if os.environ.get("VCVARS"):
        candidates.append(pathlib.Path(os.environ["VCVARS"]))
    visual_studio = pathlib.Path(r"C:\Program Files\Microsoft Visual Studio\2022")
    candidates.extend(
        visual_studio / edition / "VC" / "Auxiliary" / "Build" / "vcvars64.bat"
        for edition in ("Community", "BuildTools", "Professional", "Enterprise")
    )
    return next((candidate for candidate in candidates if candidate.is_file()), None)


class HeatHistoryColdStartIntegrationTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if os.name != "nt":
            raise unittest.SkipTest("the native heat-history implementation is Windows-only")
        vcvars = find_vcvars()
        if vcvars is None:
            raise RuntimeError("MSVC vcvars64.bat was not found; set VCVARS to its path")

        cls._build_directory = tempfile.TemporaryDirectory(
            prefix="heat-cold-start-build-"
        )
        build_directory = pathlib.Path(cls._build_directory.name)
        cls.harness = build_directory / "heat_history_cold_start_harness.exe"
        compiler_arguments = [
            "cl",
            "/nologo",
            "/std:c++17",
            "/EHsc",
            "/MT",
            "/W3",
            f"/I{ROOT}",
            f"/Fe:{cls.harness}",
            str(ROOT / "heat_history_cold_start_harness.cpp"),
            str(ROOT / "heat_history.cpp"),
            # The span ring inside heat_history.cpp plans its bucket widths and
            # averages through the SHARED binning arithmetic; without this
            # translation unit the harness fails to link, which is the honest
            # signal that the lane now depends on it.
            str(ROOT / "history_binning.cpp"),
            str(ROOT / "history_persistence.cpp"),
            "/link",
            "kernel32.lib",
        ]
        build_script = build_directory / "build_harness.cmd"
        build_script.write_text(
            "@echo off\n"
            f'call "{vcvars}" >nul\n'
            "if errorlevel 1 exit /b 1\n"
            f"{subprocess.list2cmdline(compiler_arguments)}\n",
            encoding="ascii",
        )
        completed = subprocess.run(
            ["cmd.exe", "/d", "/c", str(build_script)],
            cwd=build_directory,
            capture_output=True,
            text=True,
            timeout=120,
        )
        if completed.returncode:
            cls._build_directory.cleanup()
            raise RuntimeError(
                "native heat cold-start harness compilation failed\n"
                f"stdout:\n{completed.stdout}\nstderr:\n{completed.stderr}"
            )

    @classmethod
    def tearDownClass(cls):
        if hasattr(cls, "_build_directory"):
            cls._build_directory.cleanup()

    def run_harness(self, mode, base_directory):
        completed = subprocess.run(
            [str(self.harness), mode, str(base_directory)],
            capture_output=True,
            text=True,
            timeout=30,
        )
        self.assertEqual(
            0,
            completed.returncode,
            f"{mode} process failed\nstdout:\n{completed.stdout}\n"
            f"stderr:\n{completed.stderr}",
        )

    def test_empty_cold_start_persists_and_restart_seeds_visible_heat_day(self):
        with tempfile.TemporaryDirectory(prefix="heat-cold-start-data-") as temporary:
            base_directory = pathlib.Path(temporary)
            self.assertEqual([], list(base_directory.iterdir()))
            self.assertFalse((base_directory / "stats").exists())

            self.run_harness("collect", base_directory)

            heat_directory = (
                base_directory / "stats" / "ColdStartSave" / "heat"
            )
            self.assertTrue((heat_directory / "identities.v1").is_file())
            archives = list(heat_directory.glob("*.jsonl"))
            self.assertEqual(1, len(archives))
            self.assertEqual(1, len(archives[0].read_text(encoding="utf-8").splitlines()))

            self.run_harness("verify", base_directory)

    def test_archive_overflow_retains_newest_visible_history(self):
        with tempfile.TemporaryDirectory(prefix="heat-overflow-data-") as temporary:
            base_directory = pathlib.Path(temporary)
            self.run_harness("collect", base_directory)
            heat_directory = base_directory / "stats" / "ColdStartSave" / "heat"
            original = heat_directory / "ColdStartEpoch.jsonl"
            for index in range(1024):
                stale = heat_directory / f"stale-{index:04d}.jsonl"
                stale.touch()
                os.utime(stale, (1, 1))
            self.assertEqual(1025, len(list(heat_directory.glob("*.jsonl"))))
            self.assertGreater(original.stat().st_mtime, 1)
            self.run_harness("overflow", base_directory)
            self.run_harness("verify", base_directory)


if __name__ == "__main__":
    unittest.main()
