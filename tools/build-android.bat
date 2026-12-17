@echo off
rem build-android.bat - build the Android port on Windows, as tools/build.sh --android does on Linux: libmain.so for
rem 64-bit ARM with the pinned Zig against the NDK's sysroot, then the app with it in, signed with Gradle's debug key.
rem
rem   tools\build-android.bat          build out\build\android\app\outputs\apk\debug\app-debug.apk
rem   tools\build-android.bat -j N     parallel jobs (default: every core)
rem
rem Needs the game in assets\ (as for tools\build.bat), CMake, Ninja and Git, the Android SDK with platform 37 and an
rem NDK (ANDROID_HOME, default %LOCALAPPDATA%\Android\Sdk; the newest NDK under it is used unless ANDROID_NDK_HOME is
rem set) and a JDK 21 or newer (JAVA_HOME, default Android Studio's own). The codegen is zig-windows' xbe_recomp.exe,
rem built here first if tools\build.bat hasn't yet.
setlocal
cd /d "%~dp0.."
set "ROOT=%CD%"
set "JOBS="
if "%~1"=="-j" set "JOBS=-j %~2"

if not exist assets\default.xbe (echo No game in assets\: put default.xbe with dvddata\ and media\ there, see BUILDING.md& exit /b 1)

if exist "%ProgramFiles%\CMake\bin\cmake.exe" set "PATH=%ProgramFiles%\CMake\bin;%PATH%"
if exist "%ProgramFiles%\Git\cmd\git.exe" set "PATH=%ProgramFiles%\Git\cmd;%PATH%"
if exist "%LOCALAPPDATA%\Microsoft\WinGet\Links" set "PATH=%LOCALAPPDATA%\Microsoft\WinGet\Links;%PATH%"
where cmake >nul 2>nul || (echo cmake is missing: winget install --id Kitware.CMake -e& exit /b 1)
where ninja >nul 2>nul || (echo ninja is missing: winget install --id Ninja-build.Ninja -e& exit /b 1)
where git >nul 2>nul || (echo git is missing: winget install --id Git.Git -e& exit /b 1)

if not defined ANDROID_HOME if defined ANDROID_SDK_ROOT set "ANDROID_HOME=%ANDROID_SDK_ROOT%"
if not defined ANDROID_HOME if exist "%LOCALAPPDATA%\Android\Sdk" set "ANDROID_HOME=%LOCALAPPDATA%\Android\Sdk"
if not defined ANDROID_HOME (echo No Android SDK: install Android Studio, or set ANDROID_HOME& exit /b 1)
rem the NDK: ANDROID_NDK_HOME, else the newest under the SDK's ndk folder (Android Studio's SDK Manager, SDK Tools tab,
rem "NDK (Side by side)")
if not defined ANDROID_NDK_HOME if exist "%ANDROID_HOME%\ndk" for /f "delims=" %%d in ('dir /b /ad /o:n "%ANDROID_HOME%\ndk"') do set "ANDROID_NDK_HOME=%ANDROID_HOME%\ndk\%%d"
if not defined ANDROID_NDK_HOME (echo No Android NDK in %ANDROID_HOME%\ndk: in Android Studio, SDK Manager, SDK Tools tab, tick "NDK (Side by side)" and Apply& exit /b 1)
echo       SDK %ANDROID_HOME%
echo       NDK %ANDROID_NDK_HOME%
if not defined JAVA_HOME if exist "%ProgramFiles%\Android\Android Studio\jbr" set "JAVA_HOME=%ProgramFiles%\Android\Android Studio\jbr"
if not defined JAVA_HOME (echo No JDK: set JAVA_HOME to a JDK 21 or newer, or install Android Studio& exit /b 1)

echo [1/3] The recompiler (zig-windows)
cmake -DWHAT=zig-windows -P "%ROOT%\tools\configure.cmake" || goto :fail
cmake --build "%ROOT%\out\build\zig-windows\obj" --target xbe_recomp %JOBS% || goto :fail

echo [2/3] libmain.so for Android
rem a configure that stopped before writing build.ninja is configured again from scratch
if exist "%ROOT%\out\build\zig-android\obj" if not exist "%ROOT%\out\build\zig-android\obj\build.ninja" rmdir /s /q "%ROOT%\out\build\zig-android\obj"
cmake -DWHAT=zig-android -P "%ROOT%\tools\configure.cmake" || goto :fail
cmake --build "%ROOT%\out\build\zig-android\obj" --target Game %JOBS% || goto :fail
if not exist "%ROOT%\out\build\zig-android\obj\apk\arm64-v8a" mkdir "%ROOT%\out\build\zig-android\obj\apk\arm64-v8a"
copy /y "%ROOT%\out\build\zig-android\bin\libmain.so" "%ROOT%\out\build\zig-android\obj\apk\arm64-v8a\" >nul || goto :fail

echo [3/3] The app
rem the text font is Windows' own Trebuchet MS Bold
set "FONTARG="
if exist "%WINDIR%\Fonts\trebucbd.ttf" (
    if not exist "%ROOT%\out\build\zig-android\obj\font-assets\fonts" mkdir "%ROOT%\out\build\zig-android\obj\font-assets\fonts"
    copy /y "%WINDIR%\Fonts\trebucbd.ttf" "%ROOT%\out\build\zig-android\obj\font-assets\fonts\" >nul
    set "FONTARG=-PfontAssets=%ROOT%\out\build\zig-android\obj\font-assets"
)
pushd "%ROOT%\src\android"
call gradlew.bat -q assembleDebug "-PnativeLibs=%ROOT%\out\build\zig-android\obj\apk" %FONTARG%
set "ERR=%errorlevel%"
popd
if not "%ERR%"=="0" goto :fail

echo.
echo   %ROOT%\out\build\android\app\outputs\apk\debug\app-debug.apk
echo   adb install -r it, or copy it to the device and open it
exit /b 0

:fail
echo.
echo   The Android build failed, see above.
exit /b 1
