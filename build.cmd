@echo off
rem Builds build\farsight-agent.exe and build\farsight.exe (agent embedded).
rem Needs the MSVC C++ build tools, 14.52 or later (VS 2026 or its Build Tools), and the Windows SDK, 10.0.28000 or later.
rem   build.cmd          build everything
rem   build.cmd agent    build only the agent
rem   build.cmd dev      build the viewer as farsight-dev.exe (leaves a running farsight.exe alone)
rem   build.cmd dev x.exe   the same, as build\x.exe
setlocal
cd /d "%~dp0"

if defined VSCMD_VER goto :build
set "VCVARS="
set "VSINST=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
if not exist "%VSINST%\vswhere.exe" goto :novswhere
pushd "%VSINST%"
for /f "usebackq delims=" %%i in (`.\vswhere.exe -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2^>nul`) do set "VCVARS=%%i\VC\Auxiliary\Build\vcvars64.bat"
popd
:novswhere
if not defined VCVARS set "VCVARS=%ProgramFiles(x86)%\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%VCVARS%" goto :notools
call "%VCVARS%" >nul 2>&1 || exit /b 1
goto :build

:notools
echo Could not find vcvars64.bat - install the MSVC C++ build tools.
exit /b 1

:oldtools
echo This needs MSVC 14.52 and the Windows SDK 10.0.28000, or later. Found: %TOOLS%
exit /b 1

:build
rem An older compiler only warns that it doesn't know /std:c++23, and then fails on the code.
set "TOOLS=MSVC %VCToolsVersion%, Windows SDK %WindowsSDKVersion:\=%"
if "%VCToolsVersion%" LSS "14.52" goto :oldtools
if "%WindowsSDKVersion%" LSS "10.0.28000" goto :oldtools
echo == %TOOLS%
if not exist build mkdir build
set CFLAGS=/nologo /std:c++23 /utf-8 /EHsc /O2 /MT /W3 /DUNICODE /D_UNICODE /D_CRT_SECURE_NO_WARNINGS /Fobuild\ /Fdbuild\

echo == agent
cl %CFLAGS% src\agent.cpp src\collector.cpp src\iotrace.cpp src\health.cpp /Fe:build\farsight-agent.exe ^
  /link /SUBSYSTEM:CONSOLE ntdll.lib dxgi.lib gdi32.lib advapi32.lib iphlpapi.lib psapi.lib tdh.lib user32.lib ^
  cfgmgr32.lib wevtapi.lib powrprof.lib || exit /b 1

if "%1"=="agent" exit /b 0
if not exist src\app.cpp exit /b 0

rem "build.cmd dev" writes build\farsight-dev.exe, so a running farsight.exe is left alone.
set OUT=build\farsight.exe
if "%1"=="dev" set OUT=build\farsight-dev.exe
if "%1"=="dev" if not "%2"=="" set OUT=build\%2

echo == viewer
rc /nologo /fo build\farsight.res src\farsight.rc || exit /b 1
cl %CFLAGS% src\app.cpp src\collector.cpp src\iotrace.cpp src\health.cpp src\telemetry.cpp src\update.cpp src\usage.cpp build\farsight.res /Fe:%OUT% ^
  /link /SUBSYSTEM:WINDOWS /MANIFEST:NO ntdll.lib dxgi.lib d3d11.lib d2d1.lib dwrite.lib dwmapi.lib dxguid.lib gdi32.lib user32.lib ^
  advapi32.lib iphlpapi.lib psapi.lib shell32.lib ole32.lib credui.lib crypt32.lib tdh.lib cfgmgr32.lib wevtapi.lib powrprof.lib ^
  winhttp.lib bcrypt.lib version.lib wtsapi32.lib || exit /b 1

rem A release carries farsight.exe and this checksum. A copy of Farsight that updates
rem itself downloads both and will not install a farsight.exe that does not match.
if not "%1"=="dev" powershell -NoProfile -Command "$h = (Get-FileHash -Algorithm SHA256 -LiteralPath 'build\farsight.exe').Hash.ToLower(); [IO.File]::WriteAllText('build\farsight.exe.sha256', $h + '  farsight.exe' + [char]10)" || exit /b 1
echo == done: %OUT%
