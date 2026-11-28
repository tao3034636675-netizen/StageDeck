@echo off
setlocal enabledelayedexpansion

set "VCVARS="
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%VSWHERE%" (
    for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
        if exist "%%i\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%%i\VC\Auxiliary\Build\vcvars64.bat"
        if exist "%%i\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe" set "CMAKE_EXE=%%i\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
    )
)
if not defined VCVARS (
    if exist "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" (
        set "VCVARS=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
    )
)
if not defined VCVARS (
    echo [ERROR] Visual Studio 2022 C++ Build Tools ^(vcvars64.bat^) not found.
    pause
    exit /b 1
)
call "%VCVARS%" >nul
if errorlevel 1 (
    echo [ERROR] Failed to initialize Visual Studio environment.
    pause
    exit /b 1
)
if not defined CMAKE_EXE (
    set "CMAKE_EXE=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
)
if not exist "%CMAKE_EXE%" set "CMAKE_EXE=cmake"

set "ROOT=%~dp0"
if "%ROOT:~-1%"=="\" set "ROOT=%ROOT:~0,-1%"
"%CMAKE_EXE%" -S "%ROOT%" -B "%ROOT%\build" -G Ninja -DCMAKE_BUILD_TYPE=Release
if errorlevel 1 (
    echo [ERROR] CMake configure failed.
    pause
    exit /b 1
)
"%CMAKE_EXE%" --build "%ROOT%\build"
if errorlevel 1 (
    echo [ERROR] Build failed. Make sure running StageDeck.exe is closed before relinking.
    pause
    exit /b 1
)
if exist "%ROOT%\成品" (
    copy /y "%ROOT%\build\src\StageDeck.exe" "%ROOT%\成品\StageDeck.exe" >nul
    copy /y "%ROOT%\build\src\StageDeckWatchdog.exe" "%ROOT%\成品\StageDeckWatchdog.exe" >nul
)
echo [OK] Build succeeded: "%ROOT%\build\src\StageDeck.exe"
if "%~1"=="" pause
