@echo off
rem package.bat - build, test and zip the player releases on Windows (tools\package.cmake, which says what it does).
rem
rem   tools\package.bat --windows         setup-windows.exe and apk-builder-windows.exe (Android)
rem   tools\package.bat --all             the same: all Windows packages
rem
rem With them:
rem   tools\package.bat --no-apk-builder  Setup alone
rem   tools\package.bat --no-test         skip the tests (they need the game in assets\)
rem   tools\package.bat --test-download   test the APK builder with the compiler it downloads, not toolchain\'s
rem   tools\package.bat -j N              parallel jobs (default: every core)
rem
rem Needs CMake 3.25 or newer, Ninja and Git on PATH (winget install --id Kitware.CMake / Ninja-build.Ninja /
rem Git.Git, or tools\build.bat offers to). The compiler, Zig, is downloaded into toolchain\ and goes inside Setup. No Visual Studio.
rem The APK builder also needs the Android NDK and SDK (ANDROID_NDK_HOME, ANDROID_HOME) and a JDK 21 or newer (JAVA_HOME).
rem A release made here has no Linux or macOS half: Windows' alone.
setlocal
rem before any shift: shift moves %0 too, and %~dp0 with it
set "HERE=%~dp0"
set "ARGS="
set "WINDOWS="
set "ALL="
set "APK=1"
:args
if "%~1"=="" goto run
if "%~1"=="--windows" (
    set "WINDOWS=1"
    shift
    goto args
)
if "%~1"=="--all" (
    set "ALL=1"
    shift
    goto args
)
if "%~1"=="--no-apk-builder" (
    set "APK=0"
    shift
    goto args
)
if "%~1"=="--test-download" (
    set "ARGS=%ARGS% -DTEST_DOWNLOAD=ON"
    shift
    goto args
)
if "%~1"=="--no-test" (
    set "ARGS=%ARGS% -DTEST=OFF"
    shift
    goto args
)
if "%~1"=="-j" (
    if "%~2"=="" echo -j needs a number& exit /b 2
    set "ARGS=%ARGS% -DJOBS=%~2"
    shift
    shift
    goto args
)
echo unknown option: %~1
exit /b 2

:run
if defined ALL set "WINDOWS=1"
if not defined WINDOWS echo nothing to package: pass --windows or --all& exit /b 2
set "ARGS=%ARGS% -DPLATFORMS=windows"
if "%APK%"=="0" set "ARGS=%ARGS% -DAPK_BUILDER=OFF"
if exist "%ProgramFiles%\CMake\bin\cmake.exe" set "PATH=%ProgramFiles%\CMake\bin;%PATH%"
if exist "%ProgramFiles%\Git\cmd\git.exe" set "PATH=%ProgramFiles%\Git\cmd;%PATH%"
if exist "%LOCALAPPDATA%\Microsoft\WinGet\Links" set "PATH=%LOCALAPPDATA%\Microsoft\WinGet\Links;%PATH%"
where cmake >nul 2>nul || (echo cmake is missing: winget install --id Kitware.CMake -e& exit /b 1)
where ninja >nul 2>nul || (echo ninja is missing: winget install --id Ninja-build.Ninja -e& exit /b 1)
where git >nul 2>nul || (echo git is missing: winget install --id Git.Git -e& exit /b 1)
cmake %ARGS% -P "%HERE%package.cmake"
exit /b %errorlevel%
