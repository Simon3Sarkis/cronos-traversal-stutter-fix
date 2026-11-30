@echo off
rem Builds dist\version.dll (x64) - Glidepath. Needs Visual Studio (or the
rem Build Tools) with the "Desktop development with C++" workload; run from
rem anywhere. Based on Ishimura Patch's build.bat.
setlocal
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (echo Visual Studio with C++ tools not found & exit /b 1)
set "PATH=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer;%PATH%"
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
if not exist dist mkdir dist
if not exist dist\obj mkdir dist\obj
rem The build stamp in the log's first line: the commit built from, and
rem whether the working copy had uncommitted changes.
set "BUILD_ID=no git"
for /f %%h in ('git rev-parse --short HEAD 2^>nul') do set "BUILD_ID=%%h"
git diff --quiet HEAD -- 2>nul
if errorlevel 1 if not "%BUILD_ID%"=="no git" set "BUILD_ID=%BUILD_ID% + local changes"
> dist\build_id.h echo #define BUILD_ID "%BUILD_ID%"
cl /nologo /LD /O2 /MT /EHsc /W3 /std:c++17 /Idist /Fodist\obj\ /Fedist\version.dll ^
   glidepath.cpp ue5.cpp proxy.cpp vtindex.c ^
   third_party\minhook\src\hook.c third_party\minhook\src\buffer.c ^
   third_party\minhook\src\trampoline.c third_party\minhook\src\hde\hde64.c ^
   /link /DEF:version.def || exit /b 1
del /q dist\version.exp dist\version.lib 2>nul
echo Built dist\version.dll
