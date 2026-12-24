# Copyright (C) 2026 Kaleb Rounsevel
# SPDX-License-Identifier: GPL-3.0-or-later

"""Build and run a Windows x64 test harness from Windows or from Linux.

On Windows this is MSVC through vcvars64.bat, as in the other native tests.  On Linux it
is zig's clang, with the flags build-linux.sh ships the plugin with, and any 64-bit wine;
Steam's Proton will do.  Nothing is installed: set ZIG or WINE to point somewhere specific,
VCVARS likewise on Windows.  `find()` returns None when a tool is missing.
"""

import glob
import os
import pathlib
import shutil
import subprocess
import tempfile


ROOT = pathlib.Path(__file__).resolve().parent

# -fasync-exceptions matters: without it clang drops every __try/__except around a plain
# memory read, and the harness would test a plugin nobody ships.
ZIG_FLAGS = (
    "-target", "x86_64-windows-gnu", "-O2", "-std=c++17", "-fms-extensions",
    "-Xclang", "-fasync-exceptions", "-fno-sanitize=all", "-fno-strict-aliasing",
    "-Wno-everything",
)
CL_FLAGS = ("/nologo", "/std:c++17", "/EHsc", "/MT", "/W3")


def _first(*candidates):
    for candidate in candidates:
        if candidate and os.path.isfile(candidate):
            return str(candidate)
    return None


def _checked(arguments, label, **options):
    completed = subprocess.run(arguments, capture_output=True, text=True, timeout=900, **options)
    if completed.returncode:
        raise RuntimeError(f"{label} failed\n{completed.stdout}\n{completed.stderr}")
    return completed


class ZigWine:
    object_suffix = ".o"

    def __init__(self, zig, wine, workspace):
        self.zig = zig
        self.wine = wine
        self.environment = {
            **os.environ, "WINEDEBUG": "-all", "WINEDLLOVERRIDES": "mscoree,mshtml=",
            "WINEPREFIX": str(pathlib.Path(workspace) / "wineprefix"), "DISPLAY": "",
        }

    def compile(self, source, output, include):
        _checked([self.zig, "c++", *ZIG_FLAGS, f"-I{include}", "-c", str(source),
                  "-o", str(output)], f"compile {source}")

    def link(self, objects, executable):
        _checked([self.zig, "c++", "-target", "x86_64-windows-gnu", "-o", str(executable),
                  *map(str, objects), "-lkernel32", "-luser32"], f"link {executable}")

    def run(self, executable, *arguments, timeout=600):
        windows = ["Z:" + str(value).replace("/", "\\") if isinstance(value, pathlib.Path)
                   else value for value in arguments]
        # Not pipes: the first program in a prefix starts wine's services, which inherit its output
        # and hold a pipe open for as long as any other program runs there. Reading to the end of it
        # then takes as long as the whole suite, and runs into the timeout.
        with tempfile.TemporaryFile() as out, tempfile.TemporaryFile() as err:
            completed = subprocess.run([self.wine, str(executable), *windows], env=self.environment,
                                       stdin=subprocess.DEVNULL, stdout=out, stderr=err, timeout=timeout)
            for stream in (out, err):
                stream.seek(0)
            completed.stdout, completed.stderr = (
                stream.read().decode("utf-8", "replace").replace("\r\n", "\n") for stream in (out, err))
        return completed

    def close(self):
        server = os.path.join(os.path.dirname(self.wine), "wineserver")
        if os.path.isfile(server):
            subprocess.run([server, "-k"], env=self.environment, capture_output=True)


class Msvc:
    object_suffix = ".obj"

    def __init__(self, vcvars, workspace):
        self.vcvars = vcvars
        self.workspace = pathlib.Path(workspace)

    def _cl(self, arguments, output, label):
        script = pathlib.Path(f"{output}.cmd")
        script.write_text(
            f'@echo off\ncall "{self.vcvars}" >nul\nif errorlevel 1 exit /b 1\n'
            f"{subprocess.list2cmdline(['cl.exe', *CL_FLAGS, *arguments])}\n", encoding="ascii")
        _checked(["cmd.exe", "/d", "/c", str(script)], label, cwd=self.workspace)

    def compile(self, source, output, include):
        self._cl(["/c", f"/I{include}", f"/Fo{output}", str(source)], output, f"compile {source}")

    def link(self, objects, executable):
        self._cl([f"/Fe{executable}", *map(str, objects), "/link", "kernel32.lib",
                  "user32.lib"],
                 executable, f"link {executable}")

    def run(self, executable, *arguments, timeout=600):
        return subprocess.run([str(executable), *map(str, arguments)], capture_output=True,
                              text=True, timeout=timeout)

    def close(self):
        pass


def find(workspace):
    if os.name == "nt":
        studio = r"C:\Program Files\Microsoft Visual Studio\2022"
        vcvars = _first(os.environ.get("VCVARS"), *(
            os.path.join(studio, edition, r"VC\Auxiliary\Build\vcvars64.bat")
            for edition in ("Community", "BuildTools", "Professional", "Enterprise")))
        return Msvc(vcvars, workspace) if vcvars else None
    zig = _first(os.environ.get("ZIG"), shutil.which("zig"),
                 *sorted(glob.glob("/nix/store/*-zig-0.16.0/bin/zig")))
    steam = os.path.expanduser("~/.local/share/Steam/steamapps/common")
    wine = _first(os.environ.get("WINE"), shutil.which("wine64"), shutil.which("wine"),
                  *sorted(glob.glob(f"{steam}/Proton*/files/bin/wine"), reverse=True))
    return ZigWine(zig, wine, workspace) if zig and wine else None
