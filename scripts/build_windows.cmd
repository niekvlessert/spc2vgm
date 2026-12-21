@echo off
setlocal

rem Build spc2vgm on Windows using vcpkg's x64-windows-static triplet.
rem Requires a standalone vcpkg checkout (the Visual Studio-bundled vcpkg is
rem manifest-mode only and cannot install packages in classic mode).

set "TRIPLET=x64-windows-static"
set "BUILD_TYPE=Release"

rem Locate a standalone vcpkg installation.
set "VCPKG_ROOT_DETECTED="
if defined VCPKG_ROOT if exist "%VCPKG_ROOT%\scripts\buildsystems\vcpkg.cmake" set "VCPKG_ROOT_DETECTED=%VCPKG_ROOT%"
if not defined VCPKG_ROOT_DETECTED if exist "%USERPROFILE%\vcpkg\scripts\buildsystems\vcpkg.cmake" set "VCPKG_ROOT_DETECTED=%USERPROFILE%\vcpkg"
if not defined VCPKG_ROOT_DETECTED if exist "C:\vcpkg\scripts\buildsystems\vcpkg.cmake" set "VCPKG_ROOT_DETECTED=C:\vcpkg"
if not defined VCPKG_ROOT_DETECTED if exist "D:\vcpkg\scripts\buildsystems\vcpkg.cmake" set "VCPKG_ROOT_DETECTED=D:\vcpkg"

if not defined VCPKG_ROOT_DETECTED (
    echo vcpkg was not found. 1>&2
    echo Install a standalone vcpkg checkout, then run this script again: 1>&2
    echo   git clone https://github.com/microsoft/vcpkg.git C:\vcpkg 1>&2
    echo   C:\vcpkg\bootstrap-vcpkg.bat -disableMetrics 1>&2
    exit /b 1
)

set "VCPKG_EXE=%VCPKG_ROOT_DETECTED%\vcpkg.exe"

rem Install zlib for the static triplet if it is not already present.
"%VCPKG_EXE%" list | findstr /c:"zlib:%TRIPLET%" >nul 2>nul
if errorlevel 1 (
    echo Installing zlib:%TRIPLET% ...
    "%VCPKG_EXE%" install "zlib:%TRIPLET%"
    if errorlevel 1 exit /b 1
)

cd /d "%~dp0.."

rem Remove a stale build tree that was configured without vcpkg.
if exist "build\CMakeCache.txt" (
    findstr /c:"CMAKE_TOOLCHAIN_FILE" "build\CMakeCache.txt" >nul 2>nul
    if errorlevel 1 (
        echo Removing stale build tree configured without vcpkg ...
        rmdir /s /q "build"
    )
)

cmake -S . -B build ^
    --no-warn-unused-cli ^
    -DCMAKE_BUILD_TYPE=%BUILD_TYPE% ^
    -DCMAKE_TOOLCHAIN_FILE="%VCPKG_ROOT_DETECTED%\scripts\buildsystems\vcpkg.cmake" ^
    -DVCPKG_TARGET_TRIPLET=%TRIPLET%
if errorlevel 1 exit /b 1

cmake --build build --config %BUILD_TYPE% --parallel
exit /b %errorlevel%
