# Running Barrier on Ubuntu 26.04 (server) + Windows 11 (client)

This guide covers building and running Barrier in a setup where the machine with
the physical keyboard/mouse is **Ubuntu 26.04 LTS** (the Barrier *server*) and a
**Windows 11** machine is controlled from it (the Barrier *client*).

> Roles reminder: the **server** is the computer whose keyboard and mouse are
> shared. The **client** is the computer that gets controlled. The two roles are
> independent of which OS you use.

---

## 1. Build on Ubuntu 26.04

Barrier's source has been updated to build on the modern Ubuntu 26.04 toolchain
(GCC 15, CMake 4.x, OpenSSL 3.x) and against **Qt 6** (with a fallback to Qt 5
where Qt 6 is unavailable).

### 1.1 Install build dependencies

```sh
sudo apt update && sudo apt install -y build-essential cmake pkg-config \
  libssl-dev libx11-dev libxtst-dev libxinerama-dev libxrandr-dev libxi-dev \
  libxkbfile-dev libcurl4-openssl-dev libavahi-compat-libdnssd-dev \
  qt6-base-dev qt6-base-dev-tools
```

If you prefer to build the GUI against Qt 5 instead of Qt 6, install
`qtbase5-dev qtbase5-dev-tools` instead of the `qt6-*` packages — CMake will
pick whichever is present (Qt 6 is preferred when both are installed).

### 1.2 Build

```sh
git clone https://github.com/debauchee/barrier.git
cd barrier
git submodule update --init --recursive

cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
```

The resulting binaries are in `build/bin/`:

| Binary     | Purpose                                            |
|------------|----------------------------------------------------|
| `barrier`  | Qt GUI (configure + launch the server or client)   |
| `barriers` | Server daemon (the machine sharing kbd/mouse)      |
| `barrierc` | Client daemon (the machine being controlled)       |

### 1.3 Running the tests (optional)

The vendored copy of Google Test/Google Mock (`ext/gtest`, `ext/gmock`) is too
old to run correctly when compiled with GCC 15 at `-O2` (the mock objects crash).
Use your distro's modern Google Test instead:

```sh
sudo apt install -y libgtest-dev libgmock-dev
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
      -DBARRIER_BUILD_TESTS=ON -DBARRIER_USE_EXTERNAL_GTEST=ON
cmake --build build -j"$(nproc)"
./build/bin/unittests
./build/bin/guiunittests        # needs a display; QT_QPA_PLATFORM=offscreen works headless
```

If you only want the Barrier binaries and not the tests, configure with
`-DBARRIER_BUILD_TESTS=OFF` and you don't need Google Test at all.

---

## 2. ⚠️ Important: use an **Xorg** session, not Wayland

Ubuntu 26.04 logs you into a **Wayland** session by default. Barrier captures and
injects input through the X11 APIs (XTest / XInput2), which **cannot globally
capture the keyboard and mouse under a native Wayland session**. If you run the
Barrier *server* under Wayland it will appear to start but mouse/keyboard
switching to other screens will not work.

**Fix:** log into an Xorg session.

1. Log out.
2. On the GDM login screen, click your user, then click the gear/⚙ icon in the
   bottom-right corner.
3. Choose **"Ubuntu on Xorg"** (or "GNOME on Xorg").
4. Log in and start Barrier.

You can confirm you are on Xorg with:

```sh
echo "$XDG_SESSION_TYPE"   # should print: x11
```

### Experimental native Wayland support

Barrier now includes an **experimental Wayland backend** built on the desktop
portals (libei + libportal). It is selected automatically when running under a
Wayland session (override with `BARRIER_DISABLE_WAYLAND=1` to force X11/XWayland).

- **Client (being controlled) on Wayland: supported.** Input is injected through
  the **RemoteDesktop** portal. The first time you start the client, the desktop
  asks you to allow remote control; this choice is remembered (a restore token is
  saved under `~/.local/share/barrier/`) so later runs reconnect without
  prompting. Requires `libportal`, `libei`, and `xkbcommon` at build time
  (`qt6`/X11 deps plus `libei-dev liboeffis-dev libportal-dev libxkbcommon-dev`).
- **Server (sharing its keyboard/mouse) on Wayland: experimental.** It uses the
  newer **InputCapture** portal (requires xdg-desktop-portal 1.21+ with a backend
  that implements it, e.g. GNOME 50 / KDE Plasma 6). Barrier creates the capture
  session, reads the screen layout, arms pointer barriers on the edges that have
  a neighbouring screen, and forwards captured input to the client when the
  pointer crosses a barrier. This path is newer and less battle-tested than the
  Xorg server; if edge-switching misbehaves, fall back to an **Xorg** session
  (or `BARRIER_DISABLE_WAYLAND=1`).

Build with the Wayland backend (auto-detected when the libraries are present):

```sh
sudo apt install -y libei-dev liboeffis-dev libportal-dev libxkbcommon-dev
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release   # prints "Wayland (libei) backend: enabled"
cmake --build build -j"$(nproc)"
```

---

## 3. Run the server on Ubuntu 26.04

You can use the GUI (`./build/bin/barrier`) — click **"Configure Server"**, drag a
screen for the Windows client onto the grid, give it a name, then **Start**.

Or run the server from the command line. A minimal config (`barrier.conf`):

```
section: screens
    ubuntu-server:
    windows-client:
end

section: links
    ubuntu-server:
        right = windows-client
    windows-client:
        left  = ubuntu-server
end
```

```sh
./build/bin/barriers --name ubuntu-server --config barrier.conf \
    --address :24800 --no-daemon --debug INFO
```

Open the port on the firewall if needed:

```sh
sudo ufw allow 24800/tcp
```

---

## 4. The Windows 11 client

You do **not** have to rebuild Barrier on Windows. The protocol is unchanged
(**protocol version 1.6**), so a stock Windows client interoperates with the
Ubuntu 26.04 server built above.

The Wayland server sends images in the released client's legacy bitmap format
by default. If a capture would exceed the default 16 MiB clipboard limit, it is
resized before transfer; if it still cannot fit, only that clipboard image is
skipped and the client connection remains active. The limit can be adjusted
before starting the server:

```sh
BARRIER_CLIPBOARD_LIMIT_MB=24 /usr/local/bin/barrier
```

`BARRIER_CLIPBOARD_IMAGE_FORMAT=png` enables compressed PNG transport, but only
use it when the Windows client was also built from this fork with PNG clipboard
support. Released Windows clients ignore that newer format.

**Easiest:** download the official Windows installer from the
[Barrier releases page](https://github.com/debauchee/barrier/releases) and install
it on Windows 11. Barrier is known to run on Windows 11.

In the Windows GUI:

1. Make sure the screen name matches the one in your server config exactly,
   case-sensitive (`windows-client` in the example above — shown in the Barrier
   window just above the server IP).
2. Select **"Client"**, enter the Ubuntu server's IP address, and **Start**.

> Building from source on Windows is also supported with the bundled `.bat`
> scripts (`pre-build.bat` → `clean_build.bat` → `build_installer.bat`, which
> build against Visual Studio 2022 + Qt 6 and produce an Inno Setup installer).
> See **[doc/windows-build.md](windows-build.md)** for prerequisites and steps.
> This is only needed if you want to build/modify the Windows side yourself.

---

## 5. First connection: accept the SSL fingerprint

Barrier encrypts the connection with TLS by default and uses
trust-on-first-use (TOFU) fingerprint verification.

- On the **first** connection, the client sees the server's certificate
  fingerprint and asks you to accept it (GUI: a fingerprint dialog; CLI: it logs
  `peer fingerprint (SHA1)... (SHA256)...` and refuses until trusted).
- Compare the fingerprint shown on the client with the one shown on the server
  and accept it. It is then remembered in
  `~/.local/share/barrier/SSL/Fingerprints/` (Linux) and the equivalent
  `%LOCALAPPDATA%` location on Windows.

The server's self-signed certificate lives at
`~/.local/share/barrier/SSL/Barrier.pem` on Linux and is generated automatically
the first time you start from the GUI.

If you want to test the raw connection without TLS (both ends), add
`--disable-crypto` to `barriers` and `barrierc` — but leave TLS enabled for normal
use.

---

## 6. Troubleshooting

| Symptom | Likely cause / fix |
|---|---|
| Mouse won't cross to the other screen on Linux | You are in a **Wayland** session — switch to **Ubuntu on Xorg** (section 2). |
| Client connects then immediately disconnects with "failed to verify server certificate fingerprint" | Expected on first connect — accept the fingerprint (section 5). |
| Client can't reach the server | Firewall/port — open TCP **24800** on the server; check the server IP. |
| Screen never connects | The client's **screen name** must exactly match a screen configured on the server (case-sensitive). |
| `cmake` errors about an old `cmake_minimum_required` version | Make sure you pulled the updated sources (the minimum is now 3.16). |
