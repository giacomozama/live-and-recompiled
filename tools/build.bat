@echo off
rem  build.bat - build the port from a checkout on Windows: the game into assets\, then the recompile, with the pinned Zig,
rem  the compiler releases and players use. What tools/build.sh does on Linux, for what Windows builds.
rem
rem  Only the platforms named are built:
rem
rem    tools\build.bat --windows       out\build\zig-windows\bin\Game.exe
rem    tools\build.bat --android       the Android port, out\build\zig-android\bin\: libmain.so, and the app with it in,
rem                                    app-debug.apk (Gradle's debug key)
rem    tools\build.bat --all           both
rem
rem  Every platform is built with the debug features (XBE_* variables, F3-F8, the Debug tab), optimised all the same.
rem
rem  With them:
rem    tools\build.bat --no-debug-features   without them, as a player's game is
rem    tools\build.bat --iso FILE      first extract the disc image into assets\ (needs extract-xiso)
rem    tools\build.bat --store PATH    first unpack the digital release's DefaultPackage (or its folder) into assets\
rem    tools\build.bat --game DIR      first copy extracted files into assets\ (default.xbe, dvddata\, media\)
rem    tools\build.bat -j N            parallel jobs (default: every core)
rem    tools\build.bat --apk-builder   with --windows or --all: also the APK builder for Windows, its kit inside, into
rem                                    out\build\zig-windows\bin\ (needs what --android does)
rem    tools\build.bat --pdb           with --windows: also write Game.pdb, for Visual Studio or WinDbg (off again with
rem                                    cmake -DXBE_PDB=OFF out\build\zig-windows\obj)
rem
rem  The Linux and macOS ports, and the headless harness, are built by tools/build.sh alone.
rem
rem  Needs CMake 3.25 or newer, Ninja and Git; it offers to install them with winget. No Visual Studio. --android also needs
rem  the Android SDK with platform 37 and an NDK (ANDROID_HOME, default %LOCALAPPDATA%\Android\Sdk; the newest NDK under it
rem  is used unless ANDROID_NDK_HOME is set) and a JDK 21 or newer (JAVA_HOME, default Android Studio's own).
rem  env overrides: XBE_TOOLCHAIN_ROOT (the toolchain, default toolchain\), EXTRACT_XISO (extract-xiso path)
setlocal
rem before any shift: shift moves %0 too, and %~dp0 with it
set "SELF=%~f0"
set "HERE=%~dp0"

set "ISO="
set "STORE="
set "FROM="
set "WINDOWS="
set "ANDROID="
set "APK="
set "PDB="
set "FEATURES=ON"
set "JOBS=%NUMBER_OF_PROCESSORS%"

rem paths are made absolute here, while the current folder is still the caller's
:args
if "%~1"=="" goto args_done
if "%~1"=="--windows" goto opt_windows
if "%~1"=="--android" goto opt_android
if "%~1"=="--all" goto opt_all
if "%~1"=="--apk-builder" goto opt_apk
if "%~1"=="--pdb" goto opt_pdb
if "%~1"=="--no-debug-features" goto opt_nodebug
if "%~1"=="--iso" goto opt_iso
if "%~1"=="--store" goto opt_store
if "%~1"=="--game" goto opt_game
if "%~1"=="-j" goto opt_jobs
if "%~1"=="-h" goto help
if "%~1"=="--help" goto help
echo unknown option: %~1
exit /b 2
:opt_windows
set "WINDOWS=1"
goto next
:opt_android
set "ANDROID=1"
goto next
:opt_all
set "WINDOWS=1"
set "ANDROID=1"
goto next
:opt_apk
set "APK=1"
goto next
:opt_pdb
set "PDB=1"
goto next
:opt_nodebug
set "FEATURES=OFF"
goto next
:opt_iso
if "%~2"=="" echo --iso needs a file& exit /b 2
set "ISO=%~f2"
shift
goto next
:opt_store
if "%~2"=="" echo --store needs a package& exit /b 2
set "STORE=%~f2"
shift
goto next
:opt_game
if "%~2"=="" echo --game needs a folder& exit /b 2
set "FROM=%~f2"
shift
goto next
:opt_jobs
if "%~2"=="" echo -j needs a number& exit /b 2
set "JOBS=%~2"
shift
goto next
:next
shift
goto args

:help
rem the header above: its lines start with two spaces after rem
findstr /b /c:"rem  " "%SELF%"
exit /b 0

:args_done
if not defined WINDOWS if not defined ANDROID echo nothing to build: pass --windows, --android or --all (-h for help)& exit /b 2
if defined APK if not defined WINDOWS echo --apk-builder goes with --windows or --all: the system it runs on& exit /b 2
if defined PDB if not defined WINDOWS echo --pdb goes with --windows& exit /b 2

rem the repository root, where assets\ and out\ are
cd /d "%HERE%.."
set "ROOT=%CD%"
set "OUT=%ROOT%\out\build\zig-windows\obj"
set "BIN=%ROOT%\out\build\zig-windows\bin"
set "AND=%ROOT%\out\build\zig-android\obj"
set "AND_BIN=%ROOT%\out\build\zig-android\bin"
title Live and Recompiled - Build

echo [+] Tools
call :findtools
rem CI is set on GitHub Actions: no prompts there.
if defined TOOLS_OK goto tools_ok
if defined CI goto byhand
where winget >nul 2>nul || goto byhand
choice /c YN /n /m "      Install them with winget? [Y/N] "
if errorlevel 2 goto byhand
if defined NEED_CMAKE winget install --id Kitware.CMake -e --source winget
if defined NEED_NINJA winget install --id Ninja-build.Ninja -e --source winget
if defined NEED_GIT winget install --id Git.Git -e --source winget
call :findtools
if not defined TOOLS_OK goto byhand
:tools_ok
for /f "tokens=*" %%v in ('cmake --version ^| findstr /i version') do echo       %%v
rem looked for before anything is built
if defined ANDROID call :androidtools || goto fail
if defined APK call :androidtools || goto fail

echo [+] Game
if defined ISO goto from_iso
if defined STORE goto from_store
if defined FROM goto from_dir
goto have_game
:from_iso
if not exist "%ISO%" echo no such disc image: %ISO%& goto fail
call :ready_assets || goto have_game
if not defined EXTRACT_XISO set "EXTRACT_XISO=extract-xiso"
where "%EXTRACT_XISO%" >nul 2>nul || if not exist "%EXTRACT_XISO%" echo missing extract-xiso: put it on PATH or set EXTRACT_XISO& goto fail
echo       extracting the disc image into assets\
"%EXTRACT_XISO%" -q -x "%ISO%" -d "%ROOT%\assets" || goto fail
goto have_game
:from_store
call :ready_assets || goto have_game
rem Setup's unpacker, built here
cmake -DWHAT=zig-windows -P "%ROOT%\tools\configure.cmake" || goto fail
cmake --build "%OUT%" --target setup -j %JOBS% || goto fail
echo       unpacking the package into assets\
"%BIN%\setup-windows.exe" --unpack "%STORE%" "%ROOT%\assets" || goto fail
goto have_game
:from_dir
if not exist "%FROM%\default.xbe" echo no default.xbe in %FROM%& goto fail
if not exist "%FROM%\dvddata\" echo no dvddata in %FROM%& goto fail
if not exist "%FROM%\media\" echo no media in %FROM%& goto fail
call :ready_assets || goto have_game
echo       copying into assets\
copy /y "%FROM%\default.xbe" "%ROOT%\assets\" >nul || goto fail
rem robocopy's exit codes below 8 are successes
robocopy "%FROM%\dvddata" "%ROOT%\assets\dvddata" /e /nfl /ndl /njh /njs /np >nul
if errorlevel 8 goto fail
robocopy "%FROM%\media" "%ROOT%\assets\media" /e /nfl /ndl /njh /njs /np >nul
if errorlevel 8 goto fail
:have_game
if not exist "%ROOT%\assets\default.xbe" goto nogame
for /f "delims=" %%h in ('certutil -hashfile "%ROOT%\assets\default.xbe" SHA1 ^| findstr /v ":"') do echo       %%h  default.xbe

echo [+] Toolchain and recompiler
cmake -DWHAT=zig-windows -P "%ROOT%\tools\configure.cmake" || goto fail
cmake --build "%OUT%" --target xbe_recomp -j %JOBS% || goto fail

if not defined WINDOWS goto windows_done
echo [+] Game.exe
echo       the first build recompiles default.xbe and compiles the result, it takes a while ...
call :set_features "%OUT%" || goto fail
if defined PDB cmake -DXBE_PDB=ON "%OUT%" >nul || goto fail
cmake --build "%OUT%" --target Game -j %JOBS% || goto fail
echo       %BIN%\Game.exe
:windows_done

if not defined ANDROID goto android_done
echo [+] Android port
rem a configure that stopped before writing build.ninja is configured again from scratch
if exist "%AND%" if not exist "%AND%\build.ninja" rmdir /s /q "%AND%"
cmake -DWHAT=zig-android -P "%ROOT%\tools\configure.cmake" || goto fail
call :set_features "%AND%" || goto fail
cmake --build "%AND%" --target Game -j %JOBS% || goto fail
if not exist "%AND%\apk\arm64-v8a" mkdir "%AND%\apk\arm64-v8a"
copy /y "%AND_BIN%\libmain.so" "%AND%\apk\arm64-v8a\" >nul || goto fail
rem the text font is Windows' own Trebuchet MS Bold
set "FONTS="
if not exist "%WINDIR%\Fonts\trebucbd.ttf" goto gradle
if not exist "%AND%\font-assets\fonts" mkdir "%AND%\font-assets\fonts"
copy /y "%WINDIR%\Fonts\trebucbd.ttf" "%AND%\font-assets\fonts\" >nul
set "FONTS=%AND%\font-assets"
:gradle
pushd "%ROOT%\src\android"
if defined FONTS (
    call gradlew.bat -q assembleDebug "-PnativeLibs=%AND%\apk" "-PfontAssets=%FONTS%"
) else (
    call gradlew.bat -q assembleDebug "-PnativeLibs=%AND%\apk"
)
set "ERR=%errorlevel%"
popd
if not "%ERR%"=="0" goto fail
copy /y "%ROOT%\out\build\android\app\outputs\apk\debug\app-debug.apk" "%AND_BIN%\" >nul || goto fail
echo       %AND_BIN%\app-debug.apk (adb install -r it)
:android_done

if not defined APK goto apk_done
echo [+] APK builder
cmake -DANDROID=ON -DBUILDERS=windows -DJOBS=%JOBS% -P "%ROOT%\tools\package.cmake" || goto fail
:apk_done

echo.
echo   Built.
if defined CI exit /b 0
if not defined WINDOWS exit /b 0
choice /c YN /n /m "  Play now? [Y/N] "
if not errorlevel 2 start "" /d "%BIN%" "%BIN%\Game.exe"
exit /b 0

rem helpers

rem cmake, ninja and git on PATH, also where their installers put them (a shell opened before installing lacks them)
:findtools
set "TOOLS_OK="
set "NEED_CMAKE="
set "NEED_NINJA="
set "NEED_GIT="
if exist "%ProgramFiles%\CMake\bin\cmake.exe" set "PATH=%ProgramFiles%\CMake\bin;%PATH%"
if exist "%ProgramFiles%\Git\cmd\git.exe" set "PATH=%ProgramFiles%\Git\cmd;%PATH%"
if exist "%LOCALAPPDATA%\Microsoft\WinGet\Links" set "PATH=%LOCALAPPDATA%\Microsoft\WinGet\Links;%PATH%"
where cmake >nul 2>nul || set "NEED_CMAKE=1"
where ninja >nul 2>nul || set "NEED_NINJA=1"
where git   >nul 2>nul || set "NEED_GIT=1"
if defined NEED_CMAKE echo       missing: cmake
if defined NEED_NINJA echo       missing: ninja
if defined NEED_GIT echo       missing: git
if not defined NEED_CMAKE if not defined NEED_NINJA if not defined NEED_GIT set "TOOLS_OK=1"
exit /b 0

rem the Android SDK, NDK and a JDK, in the environment
:androidtools
if not defined ANDROID_HOME if defined ANDROID_SDK_ROOT set "ANDROID_HOME=%ANDROID_SDK_ROOT%"
if not defined ANDROID_HOME if exist "%LOCALAPPDATA%\Android\Sdk" set "ANDROID_HOME=%LOCALAPPDATA%\Android\Sdk"
if not defined ANDROID_HOME echo No Android SDK: install Android Studio, or set ANDROID_HOME& exit /b 1
rem the NDK: ANDROID_NDK_HOME, else the newest under the SDK's ndk folder (Android Studio's SDK Manager, SDK Tools tab,
rem "NDK (Side by side)")
if not defined ANDROID_NDK_HOME if exist "%ANDROID_HOME%\ndk" for /f "delims=" %%d in ('dir /b /ad /o:n "%ANDROID_HOME%\ndk"') do set "ANDROID_NDK_HOME=%ANDROID_HOME%\ndk\%%d"
if not defined ANDROID_NDK_HOME echo No Android NDK under ANDROID_HOME: in Android Studio's SDK Manager, SDK Tools tab, tick NDK (Side by side)& exit /b 1
if not defined JAVA_HOME if exist "%ProgramFiles%\Android\Android Studio\jbr" set "JAVA_HOME=%ProgramFiles%\Android\Android Studio\jbr"
if not defined JAVA_HOME echo No JDK: set JAVA_HOME to a JDK 21 or newer, or install Android Studio& exit /b 1
exit /b 0

rem succeeds when assets\ is free for a game
:ready_assets
if not exist "%ROOT%\assets" mkdir "%ROOT%\assets"
if not exist "%ROOT%\assets\default.xbe" exit /b 0
echo       assets\ already holds a game (empty it to put in another)
exit /b 1

rem the configured build folder %1 switched to the debug features or off them, when it has the other
:set_features
findstr /x /c:"XBE_DEBUG_FEATURES:BOOL=%FEATURES%" "%~1\CMakeCache.txt" >nul && exit /b 0
cmake -DXBE_DEBUG_FEATURES=%FEATURES% "%~1" >nul
exit /b %errorlevel%

:byhand
echo.
echo       Install by hand, then run this again:
echo         winget install --id Kitware.CMake -e
echo         winget install --id Ninja-build.Ninja -e
echo         winget install --id Git.Git -e
echo       or from cmake.org, github.com/ninja-build/ninja/releases and git-scm.com.
goto fail

:nogame
echo   no game in assets\: pass --iso FILE (a disc image), --store PATH (the digital release's package) or
echo   --game DIR (extracted files)

:fail
echo.
echo   BUILD FAILED. Read the last message above.
echo.
if not defined CI pause
exit /b 1
