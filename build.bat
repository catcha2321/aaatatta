@echo off
rem Multiplay - build Multiplay.asi with MSVC. (Based on Friendzone/Kerosene's build.bat.)
rem
rem   Double-click this file. That's it.
rem
rem You need Visual Studio 2022 or newer (Community is free) or the Build Tools, with the
rem "Desktop development with C++" workload. The ViceHook SDK ships in sdk\vicehook, so nothing
rem else has to be downloaded. To build against a different ViceHook SDK, set VICEHOOK_SDK to the
rem folder that contains inc\natives.h (and optionally ViceHook.lib).
rem
rem ViceHook.dll itself is NOT built here and is NOT in this repository: see README.md for the
rem pinned official Kerosene release it is taken from.
setlocal EnableExtensions
cd /d "%~dp0"

rem A double-clicked .bat is launched with cmd /c, which closes the window the moment we exit.
echo %CMDCMDLINE% | findstr /I /C:"/c " >nul && set "PAUSE_AT_END=1"

if "%VICEHOOK_SDK%"=="" set "VICEHOOK_SDK=%~dp0sdk\vicehook"

rem ---- 1. The compiler -------------------------------------------------------------------------
where cl >nul 2>&1
if not errorlevel 1 goto have_cl
set "VCVARS="
rem vswhere finds any Visual Studio 2017 or newer, including the Build Tools. Delayed expansion
rem (!VSWHERE!) keeps the "Program Files (x86)" path from breaking the command line.
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" goto no_vswhere
setlocal EnableDelayedExpansion
for /f "usebackq delims=" %%I in (`""!VSWHERE!" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath"`) do if exist "%%I\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%%I\VC\Auxiliary\Build\vcvars64.bat"
endlocal & set "VCVARS=%VCVARS%"
:no_vswhere
if not defined VCVARS for %%E in (Community Professional Enterprise BuildTools) do (
  if exist "%ProgramFiles%\Microsoft Visual Studio\2022\%%E\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%ProgramFiles%\Microsoft Visual Studio\2022\%%E\VC\Auxiliary\Build\vcvars64.bat"
)
if not defined VCVARS (
  echo Visual Studio's C++ compiler was not found.
  echo.
  echo Install Visual Studio Community ^(free^) from https://visualstudio.microsoft.com
  echo and tick "Desktop development with C++", then run this again.
  goto fail
)
echo Loading the Visual Studio x64 compiler...
call "%VCVARS%" >nul
where cl >nul 2>&1
if errorlevel 1 (
  echo The Visual Studio tools loaded, but cl.exe is still not available.
  goto fail
)
:have_cl

rem ---- 2. The ViceHook SDK ---------------------------------------------------------------------
if not exist "%VICEHOOK_SDK%\inc\natives.h" (
  echo Can't find the ViceHook SDK.
  echo.
  echo Looked for:
  echo   %VICEHOOK_SDK%\inc\natives.h
  echo.
  echo The SDK ships with this repository in sdk\vicehook. If you set VICEHOOK_SDK yourself, point it at
  echo the folder that contains inc\natives.h, then run this again.
  goto fail
)
if not exist build mkdir build

rem ViceHook.lib: use the SDK's own if it has one, otherwise make it from the export list.
set "VHLIBDIR="
if exist "%VICEHOOK_SDK%\ViceHook.lib" set "VHLIBDIR=%VICEHOOK_SDK%"
if exist "%VICEHOOK_SDK%\lib\ViceHook.lib" set "VHLIBDIR=%VICEHOOK_SDK%\lib"
if defined VHLIBDIR goto have_lib
if not exist "%VICEHOOK_SDK%\ViceHook.def" (
  echo The ViceHook SDK has neither ViceHook.lib nor ViceHook.def.
  goto fail
)
lib /nologo /machine:x64 /def:"%VICEHOOK_SDK%\ViceHook.def" /out:build\ViceHook.lib >nul
if errorlevel 1 (
  echo Could not make ViceHook.lib from %VICEHOOK_SDK%\ViceHook.def.
  goto fail
)
set "VHLIBDIR=%~dp0build"
:have_lib

rem ---- 3. Multiplay.asi ------------------------------------------------------------------------
echo Building Multiplay.asi...
cl /nologo /std:c++17 /O2 /EHsc /MT /LD /utf-8 /W3 /D_CRT_SECURE_NO_WARNINGS /I"%VICEHOOK_SDK%\inc" /Isrc /Fobuild\ src\*.cpp /link /LIBPATH:"%VHLIBDIR%" ViceHook.lib user32.lib gdi32.lib ws2_32.lib /OUT:build\Multiplay.asi
if errorlevel 1 goto fail

echo.
echo Built build\Multiplay.asi
echo.
echo To play it: copy build\Multiplay.asi, and the contents of data\ as a folder named Kerosene,
echo into your mods folder next to ViceHook.dll. See README.md for the full layout.
goto done

:fail
echo.
echo Build stopped.
set "BUILD_FAILED=1"

:done
if defined PAUSE_AT_END (
  echo.
  pause
)
if defined BUILD_FAILED exit /b 1
exit /b 0
