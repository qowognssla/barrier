@echo off

REM ---------------------------------------------------------------------------
REM Build the 64-bit Windows installer with Inno Setup.
REM Run clean_build.bat (with B_BUILD_TYPE=Release) first, then this script.
REM Override the Inno Setup location by setting INNO_ROOT in build_env.bat.
REM ---------------------------------------------------------------------------

set savedir=%cd%
cd /d %~dp0

if exist build_env.bat call build_env.bat

REM Locate the Inno Setup compiler (prefer 6, fall back to 5) unless overridden
if not defined INNO_ROOT (
    if exist "C:\Program Files (x86)\Inno Setup 6\ISCC.exe" (
        set "INNO_ROOT=C:\Program Files (x86)\Inno Setup 6"
    ) else if exist "C:\Program Files (x86)\Inno Setup 5\ISCC.exe" (
        set "INNO_ROOT=C:\Program Files (x86)\Inno Setup 5"
    )
)

if not exist build\bin\Release goto buildproject
if not exist build\installer-inno\barrier.iss goto buildproject
if not defined INNO_ROOT goto noinno
if not exist "%INNO_ROOT%\ISCC.exe" goto noinno

echo Building 64-bit Windows installer with "%INNO_ROOT%" ...

cd build\installer-inno
if ERRORLEVEL 1 goto buildproject
"%INNO_ROOT%\ISCC.exe" /Qp barrier.iss
if ERRORLEVEL 1 goto failed

echo Installer built successfully ^(see build\installer-inno\bin^)
goto done

:noinno
echo Could not find ISCC.exe ^(the Inno Setup compiler^).
echo Install Inno Setup 6 from https://jrsoftware.org/isdl.php
echo or set INNO_ROOT in build_env.bat to its install directory.
goto done

:buildproject
echo To build a 64-bit Windows installer:
echo  - set B_BUILD_TYPE=Release in build_env.bat
echo  - also set other environmental overrides necessary for your build environment
echo  - run clean_build.bat to build Barrier and verify that it succeeds
echo  - re-run this script to create the installation package
goto done

:failed
echo Build failed

:done
set INNO_ROOT=

cd /d %savedir%
set savedir=
