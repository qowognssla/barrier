# Building Barrier and its installer on Windows 11

These are the steps to build Barrier from source on Windows and produce the
`.exe` installer using the bundled `.bat` scripts. You only need this if you
want to build the Windows client/server yourself — otherwise just download the
[official installer](https://github.com/debauchee/barrier/releases), which runs
on Windows 11 and interoperates with a Linux server.

> The build itself must run on Windows (it uses MSVC). It cannot be cross-built
> from Linux.

## 1. Prerequisites

Install these once:

| Tool | Notes |
|------|-------|
| **Visual Studio 2022** | "Desktop development with C++" workload (gives MSVC + CMake). VS 2019 also works. |
| **Qt 6** (or Qt 5.15) | Install the **MSVC 2019 64-bit** component, e.g. `C:\Qt\6.7.2\msvc2019_64`. CMake prefers Qt6 when present. |
| **OpenSSL 3.x for Windows** | e.g. "Win64 OpenSSL v3.x" from slproweb.com, or `vcpkg install openssl:x64-windows`. Note its install path. |
| **Bonjour SDK** | Needed for the GUI's auto-discovery. Apple's "Bonjour SDK for Windows" (provides `dnssd.lib`). |
| **Inno Setup 6** | https://jrsoftware.org/isdl.php — used to build the installer. |

## 2. Configure your paths

Create a `build_env.bat` in the repo root to override the defaults (see
`clean_build.bat` for all variables):

```bat
set B_BUILD_TYPE=Release
set B_QT_ROOT=C:\Qt
set B_QT_VER=6.7.2
set B_QT_MSVC=msvc2019_64
set B_BONJOUR=C:\Program Files\Bonjour SDK

REM When using a system OpenSSL (recommended), tell CMake where it is and where
REM its runtime DLLs are so they get copied next to the binaries:
set OPENSSL_ROOT_DIR=C:\Program Files\OpenSSL-Win64
set B_OPENSSL_BIN=C:\Program Files\OpenSSL-Win64\bin
```

`build_env.bat` is read by both `clean_build.bat` and `build_installer.bat`.
`OPENSSL_ROOT_DIR` is picked up by CMake's `find_package(OpenSSL)`.

## 3. Build

1. Run **`pre-build.bat`** (opens a VS x64 developer prompt), or open
   *"x64 Native Tools Command Prompt for VS 2022"* from the Start menu and `cd`
   to the repo.
2. Run **`clean_build.bat`** — configures with CMake, builds Release, then uses
   **`windeployqt`** to copy the correct Qt DLLs + plugins and copies the
   OpenSSL DLLs and `barrier.conf` next to the binaries (`build\bin\Release`).
3. Run **`build_installer.bat`** — packages `build\bin\Release` into the
   installer with Inno Setup. The result lands in `build\installer-inno\bin`.

Output:
- Binaries: `build\bin\Release\` (`barrier.exe` GUI, `barriers.exe`,
  `barrierc.exe`, `barrierd.exe`)
- Installer: `build\installer-inno\bin\`

## 4. Notes / troubleshooting

- **"windeployqt not found"** — `B_QT_VER`/`B_QT_MSVC` don't point at a real Qt
  install. Fix the path in `build_env.bat`.
- **OpenSSL link errors** — set `OPENSSL_ROOT_DIR` to your OpenSSL install. The
  build first tries `find_package(OpenSSL)` (modern 3.x), then falls back to a
  bundled `ext\openssl\windows\x64` copy.
- **App starts but exits immediately** — an OpenSSL or Qt runtime DLL is missing
  from `build\bin\Release`. Confirm `B_OPENSSL_BIN` is set and windeployqt ran.
- **Inno Setup not found** — install Inno Setup 6, or set `INNO_ROOT` in
  `build_env.bat`.

> Heads up: the project still ships an old bundled OpenSSL layout for CI. Using a
> current system OpenSSL 3.x (as above) is strongly recommended for security.
