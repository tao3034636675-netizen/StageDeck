@echo off
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 (
    echo [ERROR] Visual Studio 2022 BuildTools vcvars64.bat not found.
    pause
    exit /b 1
)
set "CMAKE_EXE=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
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
    echo [ERROR] Build failed. Make sure running StageDeck.exe from build\src is closed before relinking.
    pause
    exit /b 1
)
echo [OK] Build succeeded: "%~dp0build\src\StageDeck.exe"
if "%~1"=="" pause
