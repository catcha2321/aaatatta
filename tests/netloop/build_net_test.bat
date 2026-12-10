@echo off
rem Build and run the net layer loopback test. Run from anywhere; needs VS2022 Build Tools
rem (this .bat finds vcvars64 the same way build.bat does).
setlocal EnableExtensions
cd /d "%~dp0..\.."

where cl >nul 2>&1
if not errorlevel 1 goto have_cl
set "VCVARS="
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" goto no_vswhere
setlocal EnableDelayedExpansion
for /f "usebackq delims=" %%I in (`""!VSWHERE!" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath"`) do if exist "%%I\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%%I\VC\Auxiliary\Build\vcvars64.bat"
endlocal & set "VCVARS=%VCVARS%"
:no_vswhere
if not defined VCVARS for %%E in (Community Professional Enterprise BuildTools) do (
  if exist "%ProgramFiles%\Microsoft Visual Studio\2022\%%E\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%ProgramFiles%\Microsoft Visual Studio\2022\%%E\VC\Auxiliary\Build\vcvars64.bat"
)
if not defined VCVARS (echo Visual Studio C++ tools not found & exit /b 1)
call "%VCVARS%" >nul
:have_cl

if not exist build mkdir build
cl /nologo /std:c++17 /EHsc /MT /utf-8 /W3 /D_CRT_SECURE_NO_WARNINGS /Isrc tests\netloop\net_test.cpp src\net.cpp src\bot.cpp /link ws2_32.lib /OUT:build\net_test.exe
if errorlevel 1 exit /b 1
build\net_test.exe
exit /b %errorlevel%
