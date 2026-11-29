@echo off
setlocal
if /i "%VSCMD_ARG_TGT_ARCH%"=="x64" goto ready
set "QD_VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%QD_VSWHERE%" goto missing
set "QD_VSROOT="
for /f "usebackq delims=" %%v in (`"%QD_VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "QD_VSROOT=%%v"
if not defined QD_VSROOT goto missing
call "%QD_VSROOT%\Common7\Tools\VsDevCmd.bat" -arch=x64 -host_arch=x64 -no_logo
if errorlevel 1 exit /b 1
:ready
pushd "%~dp0" || exit /b 1
if not exist build mkdir build
pushd build || exit /b 1
rc /nologo /c 65001 /i ".." /fo QuickDrawer.res "..\QuickDrawer.rc"
if errorlevel 1 goto failed
cl /nologo /std:c++17 /utf-8 /O1 /GL /Gy /Gw /MT /EHsc /guard:cf /W4 /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN /DNOMINMAX /DWINVER=0x0A00 /D_WIN32_WINNT=0x0A00 /D_WIN32_IE=0x0A00 "..\host.cpp" "..\settings.cpp" "..\shortcuts.cpp" "..\drawer.cpp" "..\icon_cache.cpp" QuickDrawer.res /Fe:QuickDrawer.exe /link /SUBSYSTEM:WINDOWS,10.00 /MANIFEST:NO /LTCG /OPT:REF /OPT:ICF /INCREMENTAL:NO /DYNAMICBASE /HIGHENTROPYVA /NXCOMPAT user32.lib gdi32.lib advapi32.lib gdiplus.lib shell32.lib comctl32.lib ole32.lib uuid.lib shlwapi.lib delayimp.lib /DELAYLOAD:shell32.dll /DELAYLOAD:comctl32.dll /DELAYLOAD:ole32.dll /DELAYLOAD:gdi32.dll /DELAYLOAD:shlwapi.dll /DELAYLOAD:gdiplus.dll
if errorlevel 1 goto failed
echo Built build\QuickDrawer.exe
popd
popd
exit /b 0
:failed
popd
popd
exit /b 1
:missing
echo Install Visual Studio 2022 or newer with Desktop development with C++ and the Windows SDK.
exit /b 1
