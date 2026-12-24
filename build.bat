@echo off
rem Copyright (C) 2026 Kaleb Rounsevel
rem SPDX-License-Identifier: GPL-3.0-or-later

rem Builds stats.dll, the TesmioLoader plugin in this repository.
rem
rem Output:  build\stats.dll, stats.rml.json, stats.ini, stats_strings.ini and the lang\ folder.
rem          Copy these together into the plugins\ folder of your
rem          TesmioLoader installation.
rem
rem Nothing here reads or writes the TesmioLoader source tree; the loader is a
rem runtime dependency only.

setlocal

rem Override by setting VCVARS before calling, e.g. for a non-Community edition.
if not defined VCVARS set VCVARS=C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat
if not exist "%VCVARS%" (
    echo [build] vcvars64.bat not found at "%VCVARS%"
    echo [build] set VCVARS to your Visual Studio 2022 vcvars64.bat and retry
    exit /b 1
)
call "%VCVARS%" >nul
if errorlevel 1 ( echo [build] vcvars failed & exit /b 1 )

cd /d "%~dp0" || exit /b 1
rem stats_dashboard.cpp includes the native texture bindings.
for %%F in (dashboard_native.h stats.rml.json stats.ini stats_strings.ini lang\en.ini lang\ru.ini) do (
    if not exist "%%F" ( echo [build] missing %%F & exit /b 1 )
    if "%%~zF"=="0" ( echo [build] empty %%F & exit /b 1 )
)
if not exist build mkdir build

rem The water sources compile only when the compile-time flag is on, matching
rem the #if guards inside stats.cpp.
set WATER_SOURCES=
findstr /R /C:"#define STATS_FEAT_WATER 1" stats_features.h >nul && set WATER_SOURCES=water_history.cpp water_probe.cpp

echo [build] stats.dll
cl /nologo /std:c++17 /utf-8 /O2 /MT /W3 /EHsc /LD ^
   /Fo"build\\" /Fd"build\\" /Fe"build\stats.dll" ^
   stats.cpp stats_render.cpp stats_localization.cpp electricity_probe.cpp ^
   electricity_calibration.cpp history_persistence.cpp history_binning.cpp ^
   storage_history.cpp storage_span_ring.cpp storage_render.cpp ^
   station_history.cpp station_render.cpp vehicle_registry_probe.cpp ^
   mine_probe.cpp heat_probe.cpp heat_transaction_probe.cpp heat_history.cpp ^
   mine_history.cpp mine_render.cpp station_served_flow.cpp tsm_util.cpp ^
   building_lane.cpp panel_families.cpp do_job_tickets.cpp stats_dashboard.cpp ^
   %WATER_SOURCES% /link kernel32.lib user32.lib
if errorlevel 1 ( echo [build] stats.dll FAILED & exit /b 1 )

copy /y /b stats.rml.json build\stats.rml.json >nul
if errorlevel 1 ( echo [build] copy stats.rml.json FAILED & exit /b 1 )
copy /y /b stats.ini build\stats.ini >nul
if errorlevel 1 ( echo [build] copy stats.ini FAILED & exit /b 1 )
copy /y /b stats_strings.ini build\stats_strings.ini >nul
if errorlevel 1 ( echo [build] copy stats_strings.ini FAILED & exit /b 1 )

if not exist build\lang mkdir build\lang
copy /y /b lang\*.ini build\lang\ >nul
if errorlevel 1 ( echo [build] copy lang FAILED & exit /b 1 )
rem Remove retired translations, leaving unrelated build outputs alone.
for %%F in (build\lang\*.ini) do if not exist "lang\%%~nxF" (
    del /q "%%F"
    if exist "%%F" ( echo [build] could not remove %%F & exit /b 1 )
)

echo [build] ok -^> build\stats.dll
endlocal
