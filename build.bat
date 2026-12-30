@echo off
rem Needs Visual Studio 2022 (or its Build Tools) with C++ and a Windows SDK. Run get-sdk.bat first.
setlocal
cd /d "%~dp0"
if not exist sdk\dlss\nvsdk_ngx.h (echo Run get-sdk.bat first. & exit /b 1)
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS=%%i"
if not defined VS (echo Visual Studio C++ tools not found. & exit /b 1)
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>nul || exit /b 1
set OUT=build\DLSS5ForVegasPro.ofx.bundle\Contents
for %%d in (build\obj %OUT%\Win64\runtime) do if not exist %%d mkdir %%d
copy /y bundle\Info.plist %OUT%\ >nul
copy /y "bundle\PUT nvngx_dlssnr.dll HERE.txt" %OUT%\Win64\runtime\ >nul
set FX=fxc /nologo /T cs_5_0 /E main /O3
%FX% /D PREP=1 /Vn g_prep /Fh build\obj\prep.h src\shaders.hlsl >nul || exit /b 1
%FX% /D BETWEEN=1 /Vn g_between /Fh build\obj\between.h src\shaders.hlsl >nul || exit /b 1
%FX% /D MOTION=1 /Vn g_motion /Fh build\obj\motion.h src\shaders.hlsl >nul || exit /b 1
%FX% /D FINISH=1 /Vn g_finish /Fh build\obj\finish.h src\shaders.hlsl >nul || exit /b 1
set CF=/nologo /std:c++17 /O2 /MT /EHsc /W3 /DNOMINMAX /DWIN32_LEAN_AND_MEAN /D_CRT_SECURE_NO_WARNINGS /Ibuild\obj /Isdk\dlss /Isdk\nvof /Isdk\openfx /Fobuild\obj\
cl %CF% /LD src\engine.cpp src\plugin.cpp /Fe%OUT%\Win64\DLSS5ForVegasPro.ofx /link /IMPLIB:build\obj\plugin.lib d3d12.lib d3d11.lib dxgi.lib advapi32.lib version.lib || exit /b 1
cl %CF% tests\host\host.cpp /Fetests\host\host.exe || exit /b 1
echo BUILD OK
