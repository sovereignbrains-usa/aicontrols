@echo off
rem Build helper: the VS dev environment, then a CMake preset (dev, dist, analyze).
rem Usage: tools\build.cmd <preset>
set "VSDEV=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\Common7\Tools\VsDevCmd.bat"
if not exist "%VSDEV%" set "VSDEV=A:\VS\BuildTools\Common7\Tools\VsDevCmd.bat"
call "%VSDEV%" -arch=x64 -host_arch=x64 >nul
set VSLANG=1033
cd /d "%~dp0.."
rem The configure output is only shown when it fails; the log is not left in %TEMP%.
set "LOG=%TEMP%\aic-configure-%1.log"
rem vcpkg: the presets name C:\vcpkg, as on GitHub's runners; this PC keeps it in A:\vcpkg (no C:\vcpkg since 05.12.2026).
set "TOOLCHAIN="
if not exist "C:\vcpkg\scripts\buildsystems\vcpkg.cmake" if exist "A:\vcpkg\scripts\buildsystems\vcpkg.cmake" set "TOOLCHAIN=-DCMAKE_TOOLCHAIN_FILE=A:/vcpkg/scripts/buildsystems/vcpkg.cmake"
cmake --preset %1 %TOOLCHAIN% >"%LOG%" 2>&1
if errorlevel 1 (
    type "%LOG%"
    del "%LOG%" 2>nul
    exit /b 1
)
del "%LOG%" 2>nul
cmake --build --preset %1 2>&1
