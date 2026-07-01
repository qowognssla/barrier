@echo off

REM ---------------------------------------------------------------------------
REM Barrier Windows build script.
REM
REM Run this from a Visual Studio "x64 Native Tools Command Prompt" (or after
REM running pre-build.bat). Override any of the defaults below by creating a
REM build_env.bat next to this file, e.g.:
REM
REM     set B_BUILD_TYPE=Release
REM     set B_QT_ROOT=C:\Qt
REM     set B_QT_VER=6.7.2
REM     set B_QT_MSVC=msvc2019_64
REM     set B_BONJOUR=C:\Program Files\Bonjour SDK
REM
REM Qt 6 binary packages are published under the "msvc2019_64" directory name
REM even when used with Visual Studio 2022. Qt 5.15 (msvc2019_64) also works --
REM CMake prefers Qt6 when both are available.
REM ---------------------------------------------------------------------------

REM defaults - override them by creating a build_env.bat file
set B_BUILD_TYPE=Release
set B_QT_ROOT=C:\Qt
set B_QT_VER=6.7.2
set B_QT_MSVC=msvc2019_64
set B_BONJOUR=C:\Program Files\Bonjour SDK

set savedir=%cd%
cd /d %~dp0

REM cmake generator name for the detected Visual Studio version
if "%VisualStudioVersion%"=="15.0" (
    set cmake_gen=Visual Studio 15 2017
) else if "%VisualStudioVersion%"=="16.0" (
    set cmake_gen=Visual Studio 16 2019
) else if "%VisualStudioVersion%"=="17.0" (
    set cmake_gen=Visual Studio 17 2022
) else (
    echo Visual Studio version was not detected.
    echo Did you forget to run inside a VS developer prompt? ^(see pre-build.bat^)
    echo Using the default cmake generator ^(Visual Studio 17 2022^).
    set cmake_gen=Visual Studio 17 2022
)

if exist build_env.bat call build_env.bat

REM needed by cmake to set bonjour include dir
set BONJOUR_SDK_HOME=%B_BONJOUR%

REM full path to the Qt installation we build against
set B_QT_FULLPATH=%B_QT_ROOT%\%B_QT_VER%\%B_QT_MSVC%

echo Generator: %cmake_gen%
echo Bonjour:   %BONJOUR_SDK_HOME%
echo Qt:        %B_QT_FULLPATH%

git submodule update --init --recursive

rmdir /q /s build
mkdir build
if ERRORLEVEL 1 goto failed
cd build
cmake -G "%cmake_gen%" -A x64 -D CMAKE_BUILD_TYPE=%B_BUILD_TYPE% -D CMAKE_PREFIX_PATH="%B_QT_FULLPATH%" -D DNSSD_LIB="%B_BONJOUR%\Lib\x64\dnssd.lib" ..
if ERRORLEVEL 1 goto failed
cmake --build . --config %B_BUILD_TYPE%
if ERRORLEVEL 1 goto failed

REM Work out which output directory the build produced
set B_OUTDIR=
if exist bin\%B_BUILD_TYPE% set B_OUTDIR=bin\%B_BUILD_TYPE%
if "%B_OUTDIR%"=="" if exist bin\Release set B_OUTDIR=bin\Release
if "%B_OUTDIR%"=="" if exist bin\Debug   set B_OUTDIR=bin\Debug

if "%B_OUTDIR%"=="" (
    echo Could not find the build output directory; skipping dependency copy.
    goto buildok
)

echo Deploying runtime dependencies into %B_OUTDIR% ...

REM Use windeployqt to pull in the correct Qt DLLs + plugins (works for Qt5/Qt6).
if exist "%B_QT_FULLPATH%\bin\windeployqt.exe" (
    "%B_QT_FULLPATH%\bin\windeployqt.exe" --no-translations --compiler-runtime "%B_OUTDIR%\barrier.exe"
) else (
    echo WARNING: windeployqt.exe not found in %B_QT_FULLPATH%\bin -- Qt DLLs not copied.
)

REM OpenSSL runtime DLLs: from the bundled copy, or from B_OPENSSL_BIN when you
REM build against a system OpenSSL (set B_OPENSSL_BIN=C:\path\to\openssl\bin).
if exist ..\ext\openssl\windows\x64\bin copy ..\ext\openssl\windows\x64\bin\*.dll "%B_OUTDIR%\" >NUL 2>&1
if defined B_OPENSSL_BIN (
    if exist "%B_OPENSSL_BIN%" (
        copy "%B_OPENSSL_BIN%\libssl*.dll" "%B_OUTDIR%\" >NUL 2>&1
        copy "%B_OPENSSL_BIN%\libcrypto*.dll" "%B_OUTDIR%\" >NUL 2>&1
    )
)

REM default config
if exist ..\res\openssl\barrier.conf copy ..\res\openssl\barrier.conf "%B_OUTDIR%\" >NUL 2>&1

:buildok
echo Build completed successfully
set BUILD_FAILED=0
goto done

:failed
set BUILD_FAILED=%ERRORLEVEL%
echo Build failed

:done
cd /d %savedir%

set B_BUILD_TYPE=
set B_QT_ROOT=
set B_QT_VER=
set B_QT_MSVC=
set B_BONJOUR=
set B_OPENSSL_BIN=
set BONJOUR_SDK_HOME=
set B_QT_FULLPATH=
set B_OUTDIR=
set savedir=
set cmake_gen=

EXIT /B %BUILD_FAILED%
