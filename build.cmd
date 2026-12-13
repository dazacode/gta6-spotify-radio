@echo off
rem Builds Spotify Radio with MSVC + the ScriptHook VI SDK (SHVI_SDK = the unpacked shvi-sdk-0.4.0).
setlocal
rem Default: a tools folder next to this checkout (..\tools\shvi-sdk-0.4.0).
if not defined SHVI_SDK set "SHVI_SDK=%~dp0..\tools\shvi-sdk-0.4.0"
rem BUILD_DIR: another build folder (parallel builds must not share one)
if not defined BUILD_DIR set "BUILD_DIR=%~dp0build"
if defined VSCMD_VER goto build
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`call "%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS=%%i"
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 3
:build
cmake -S "%~dp0." -B "%BUILD_DIR%" -G "NMake Makefiles" -DCMAKE_BUILD_TYPE=Release -DSHVI_SDK="%SHVI_SDK%" >nul || exit /b 3
cmake --build "%BUILD_DIR%" || exit /b 3
ctest --test-dir "%BUILD_DIR%" --output-on-failure || exit /b 4
