@echo off
rem Gera bin\MuStart.exe (x64, sem dependencias). Requer Visual Studio com C++.
rem Uso: build.bat        -> 64 bits
rem      build.bat x86    -> 32 bits
setlocal
cd /d "%~dp0"

set ARCH=%1
if "%ARCH%"=="" set ARCH=x64

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS=%%i"
if not defined VS (
    echo Visual Studio com ferramentas C++ nao encontrado.
    exit /b 1
)
call "%VS%\VC\Auxiliary\Build\vcvarsall.bat" %ARCH% >nul 2>&1 || exit /b 1

if not exist bin mkdir bin
if not exist obj mkdir obj

rc /nologo /fo obj\MuStart.res res\MuStart.rc || exit /b 1
cl /nologo /std:c++17 /utf-8 /W4 /O1 /MT /EHsc /GL /DUNICODE /D_UNICODE ^
   src\main.cpp src\config.cpp src\log.cpp obj\MuStart.res /Fo:obj\ /Fe:bin\MuStart.exe ^
   /link /LTCG /SUBSYSTEM:WINDOWS /MANIFEST:NO ^
   user32.lib gdi32.lib comctl32.lib comdlg32.lib shell32.lib advapi32.lib ole32.lib uxtheme.lib || exit /b 1

echo.
echo OK: bin\MuStart.exe
