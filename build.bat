@echo off
rem ===========================================================================
rem  build.bat - one-click build for wt_snow (MSVC, /MT static CRT)
rem  Output : wt_snow.exe  (no extra DLL dependency)
rem  NOTE   : keep this file pure ASCII. cmd.exe parses .bat with the OEM code
rem           page (936 on zh-CN), so UTF-8 CJK comments can swallow newlines.
rem ===========================================================================
setlocal enabledelayedexpansion
cd /d "%~dp0"

set "VCVARS="

rem --- 1. probe common install paths ---
for %%e in (Community Professional Enterprise BuildTools) do (
    if not defined VCVARS if exist "%ProgramFiles%\Microsoft Visual Studio\2022\%%e\VC\Auxiliary\Build\vcvars64.bat" (
        set "VCVARS=%ProgramFiles%\Microsoft Visual Studio\2022\%%e\VC\Auxiliary\Build\vcvars64.bat"
    )
    if not defined VCVARS if exist "%ProgramFiles%\Microsoft Visual Studio\2019\%%e\VC\Auxiliary\Build\vcvars64.bat" (
        set "VCVARS=%ProgramFiles%\Microsoft Visual Studio\2019\%%e\VC\Auxiliary\Build\vcvars64.bat"
    )
)

rem --- 2. vswhere fallback ---
if not defined VCVARS (
    set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
    if exist "!VSWHERE!" (
        for /f "usebackq delims=" %%i in (`"!VSWHERE!" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
            set "VCVARS=%%i\VC\Auxiliary\Build\vcvars64.bat"
        )
    )
)

if not defined VCVARS (
    echo [ERROR] vcvars64.bat not found.
    echo         Install Visual Studio 2022 with the "Desktop development with C++" workload,
    echo         or run vcvars64.bat manually and then call the cl command below.
    exit /b 1
)

echo [INFO] toolchain: %VCVARS%
call "%VCVARS%" >nul
if errorlevel 1 (
    echo [ERROR] vcvars64.bat failed.
    exit /b 1
)

rem --- 3. compile resources (application icon) ---
rem  app.rc only holds the ICON entry; the DPI manifest is embedded by the
rem  linker via /MANIFESTINPUT below, not by rc.
rc /nologo /fo app.res app.rc
if errorlevel 1 (
    echo.
    echo [FAILED] resource compile error
    exit /b 1
)

rem --- 4. compile ---
rem  /utf-8  source is UTF-8; without it cl assumes GBK and CJK comments break
rem  /MT    static CRT, no vcruntime140.dll dependency
rem  /O2    optimize for speed, /W3 warning level
rem  /MANIFESTINPUT embeds the Per-Monitor V2 DPI manifest. It CANNOT be passed
rem  through #pragma comment(linker,...) - that yields LNK4229 and no manifest.
cl /nologo /utf-8 /std:c++17 /EHsc /O2 /W3 /MT /DUNICODE /D_UNICODE ^
   /I"third_party\imgui" ^
   wt_snow.cpp ^
   third_party\imgui\imgui.cpp ^
   third_party\imgui\imgui_draw.cpp ^
   third_party\imgui\imgui_tables.cpp ^
   third_party\imgui\imgui_widgets.cpp ^
   third_party\imgui\imgui_impl_win32.cpp ^
   third_party\imgui\imgui_impl_dx11.cpp ^
   app.res ^
   /link /SUBSYSTEM:WINDOWS /OUT:wt_snow.exe /MANIFEST:EMBED ^
   /MANIFESTINPUT:wt_snow.manifest ^
   user32.lib gdi32.lib shell32.lib d3d11.lib dxgi.lib advapi32.lib winmm.lib

if errorlevel 1 (
    echo.
    echo [FAILED] build error
    exit /b 1
)

echo.
echo [OK] wt_snow.exe generated.
echo      Runs in the tray. Tray icon: left click opens the panel, right click menu.
echo      F12 toggles the snow; Ctrl+Alt+F12 toggles the panel.
