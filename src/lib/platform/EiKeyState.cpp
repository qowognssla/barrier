/*
 * barrier -- mouse and keyboard sharing utility
 * Copyright (C) Barrier contributors
 *
 * This package is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * found in the file LICENSE that should have accompanied this file.
 *
 * This package is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "platform/EiKeyState.h"
#include "platform/EiScreen.h"
#include "platform/XWindowsUtil.h"
#include "barrier/key_types.h"
#include "base/Log.h"

#include <xkbcommon/xkbcommon-names.h>
#include <sys/mman.h>
#include <unistd.h>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <thread>
#include <X11/extensions/XTest.h>
#include <X11/keysym.h>

// xkb keycodes are evdev keycodes offset by 8; libei expects evdev keycodes.
static const uint32_t kXkbEvdevOffset = 8;

// Read the real Caps/Num/Scroll lock state from the keyboard LEDs in
// /sys/class/leds (entries named like "input3::numlock"). The compositor
// keeps the LEDs in sync with its xkb state, and unlike that state the LEDs
// are readable by us -- toggles made while input capture is inactive never
// reach our own xkb_state. Returns false if no lock LED exists (then the
// caller must fall back to the shadowed xkb state).
static bool
read_lock_leds(KeyModifierMask& mask)
{
    bool found = false;
    mask = 0;
    DIR* dir = opendir("/sys/class/leds");
    if (dir == nullptr) {
        return false;
    }
    struct dirent* entry;
    while ((entry = readdir(dir)) != nullptr) {
        const char* name = entry->d_name;
        KeyModifierMask bit;
        if (strstr(name, "::numlock") != nullptr) {
            bit = KeyModifierNumLock;
        } else if (strstr(name, "::capslock") != nullptr) {
            bit = KeyModifierCapsLock;
        } else if (strstr(name, "::scrolllock") != nullptr) {
            bit = KeyModifierScrollLock;
        } else {
            continue;
        }
        char path[512];
        snprintf(path, sizeof(path), "/sys/class/leds/%s/brightness", name);
        FILE* f = fopen(path, "r");
        if (f != nullptr) {
            int value = 0;
            if (fscanf(f, "%d", &value) == 1) {
                found = true;
                if (value > 0) {
                    mask |= bit;   // any keyboard with the LED lit counts
                }
            }
            fclose(f);
        }
    }
    closedir(dir);
    return found;
}

EiKeyState::EiKeyState(EiScreen* screen, IEventQueue* events) :
    KeyState(events),
    screen_(screen)
{
    xkb_ = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    init_default_keymap();
}

EiKeyState::~EiKeyState()
{
    if (x_display_ != nullptr) {
        XCloseDisplay(static_cast<Display*>(x_display_));
    }
    if (xkb_state_ != nullptr) {
        xkb_state_unref(xkb_state_);
    }
    if (xkb_keymap_ != nullptr) {
        xkb_keymap_unref(xkb_keymap_);
    }
    if (xkb_ != nullptr) {
        xkb_context_unref(xkb_);
    }
}

void
EiKeyState::recreate_state_locked()
{
    if (xkb_state_ != nullptr) {
        xkb_state_unref(xkb_state_);
        xkb_state_ = nullptr;
    }
    if (xkb_keymap_ != nullptr) {
        xkb_state_ = xkb_state_new(xkb_keymap_);
    }
}

void
EiKeyState::init_default_keymap()
{
    struct xkb_keymap* keymap =
        xkb_keymap_new_from_names(xkb_, nullptr, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (keymap == nullptr) {
        LOG((CLOG_WARN "ei: failed to compile default xkb keymap"));
        return;
    }
    if (xkb_keymap_ != nullptr) {
        xkb_keymap_unref(xkb_keymap_);
    }
    xkb_keymap_ = keymap;
    recreate_state_locked();
}

void
EiKeyState::set_keymap_from_fd(int fd, std::size_t size)
{
    if (fd < 0 || size == 0) {
        return;
    }
    char* buffer = static_cast<char*>(mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0));
    if (buffer == MAP_FAILED) {
        LOG((CLOG_WARN "ei: failed to mmap keymap fd"));
        return;
    }
    struct xkb_keymap* keymap = xkb_keymap_new_from_buffer(
        xkb_, buffer, strnlen(buffer, size),
        XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(buffer, size);

    if (keymap == nullptr) {
        LOG((CLOG_WARN "ei: failed to compile keymap from libei, keeping previous"));
        return;
    }
    {
        std::lock_guard<std::mutex> lock(xkb_mutex_);
        if (xkb_keymap_ != nullptr) {
            xkb_keymap_unref(xkb_keymap_);
        }
        xkb_keymap_ = keymap;
        recreate_state_locked();
    }
    LOG((CLOG_DEBUG "ei: adopted keymap from compositor"));
    // NB: do NOT call updateKeyMap() here. This runs on the libei worker thread
    // and updateKeyMap() rebuilds the (main-thread-owned) Barrier key map, which
    // races with the main thread and crashes. Capture maps keycodes to KeyIDs
    // directly via key_id_for_keycode(), so the xkb keymap above is sufficient.
}

void
EiKeyState::getKeyMap(barrier::KeyMap& keyMap)
{
    std::lock_guard<std::mutex> lock(xkb_mutex_);
    if (xkb_keymap_ == nullptr) {
        init_default_keymap();   // caller holds xkb_mutex_
        if (xkb_keymap_ == nullptr) {
            return;
        }
    }

    xkb_keycode_t min_kc = xkb_keymap_min_keycode(xkb_keymap_);
    xkb_keycode_t max_kc = xkb_keymap_max_keycode(xkb_keymap_);
    xkb_layout_index_t num_layouts = xkb_keymap_num_layouts(xkb_keymap_);

    barrier::KeyMap::KeyItem item;
    for (xkb_keycode_t kc = min_kc; kc <= max_kc; ++kc) {
        // libei consumes evdev keycodes, which are xkb keycodes minus 8.
        if (kc < kXkbEvdevOffset) {
            continue;
        }
        item.m_button = static_cast<KeyButton>(kc - kXkbEvdevOffset);
        item.m_client = 0;

        for (xkb_layout_index_t layout = 0; layout < num_layouts && layout < 2; ++layout) {
            xkb_level_index_t num_levels =
                xkb_keymap_num_levels_for_key(xkb_keymap_, kc, layout);
            for (xkb_level_index_t level = 0; level < num_levels && level < 4; ++level) {
                const xkb_keysym_t* syms = nullptr;
                int nsyms = xkb_keymap_key_get_syms_by_level(
                    xkb_keymap_, kc, layout, level, &syms);
                if (nsyms <= 0 || syms[0] == XKB_KEY_NoSymbol) {
                    continue;
                }

                KeyID id = XWindowsUtil::mapKeySymToKeyID(
                    static_cast<unsigned long>(syms[0]));
                if (id == kKeyNone) {
                    continue;
                }

                item.m_id        = id;
                item.m_group     = static_cast<SInt32>(layout);
                item.m_required  = 0;
                item.m_sensitive = 0;
                if ((level & 1) != 0) {
                    item.m_required  |= KeyModifierShift;
                    item.m_sensitive |= KeyModifierShift;
                }
                if ((level & 2) != 0) {
                    item.m_required  |= KeyModifierAltGr;
                    item.m_sensitive |= KeyModifierAltGr;
                }
                item.m_generates = 0;
                item.m_lock      = false;
                item.m_dead      = false;

                // populate modifier flags if this KeyID is a modifier
                barrier::KeyMap::initModifierKey(item);

                keyMap.addKeyEntry(item);
            }
        }
    }
}

KeyID
EiKeyState::key_id_for_keycode(std::uint32_t evdev_keycode) const
{
    std::lock_guard<std::mutex> lock(xkb_mutex_);
    xkb_keycode_t kc = static_cast<xkb_keycode_t>(evdev_keycode + kXkbEvdevOffset);
    xkb_keysym_t sym = XKB_KEY_NoSymbol;

    if (xkb_state_ != nullptr) {
        // Resolve through the live state so Shift level, Caps/Num lock and
        // AltGr are already applied (e.g. KP_1 vs KP_End depending on NumLock).
        sym = xkb_state_key_get_one_sym(xkb_state_, kc);
    } else if (xkb_keymap_ != nullptr) {
        const xkb_keysym_t* syms = nullptr;
        int nsyms = xkb_keymap_key_get_syms_by_level(xkb_keymap_, kc, 0, 0, &syms);
        if (nsyms > 0) {
            sym = syms[0];
        }
    }
    if (sym == XKB_KEY_NoSymbol) {
        return kKeyNone;
    }
    return XWindowsUtil::mapKeySymToKeyID(static_cast<unsigned long>(sym));
}

void
EiKeyState::update_xkb_key(std::uint32_t evdev_keycode, bool press)
{
    std::lock_guard<std::mutex> lock(xkb_mutex_);
    if (xkb_state_ == nullptr) {
        return;
    }
    xkb_keycode_t kc = static_cast<xkb_keycode_t>(evdev_keycode + kXkbEvdevOffset);
    xkb_state_update_key(xkb_state_, kc, press ? XKB_KEY_DOWN : XKB_KEY_UP);
}

KeyModifierMask
EiKeyState::current_barrier_mask() const
{
    std::lock_guard<std::mutex> lock(xkb_mutex_);
    if (xkb_state_ == nullptr) {
        return 0;
    }
    // barrier_mask_from_xkb() locks xkb_mutex_ as well, so translate inline here
    // to avoid re-entrant locking; both take an xkb mod-index bitmask.
    xkb_mod_mask_t mods = xkb_state_serialize_mods(
        xkb_state_, static_cast<xkb_state_component>(
            XKB_STATE_MODS_DEPRESSED | XKB_STATE_MODS_LATCHED | XKB_STATE_MODS_LOCKED));

    struct { const char* name; KeyModifierMask bit; } table[] = {
        { XKB_MOD_NAME_SHIFT, KeyModifierShift },
        { XKB_MOD_NAME_CTRL,  KeyModifierControl },
        { XKB_MOD_NAME_MOD1,  KeyModifierAlt },
        { XKB_MOD_NAME_MOD4,  KeyModifierSuper },
        { XKB_MOD_NAME_MOD5,  KeyModifierAltGr },
        { XKB_MOD_NAME_CAPS,  KeyModifierCapsLock },
        { XKB_MOD_NAME_MOD2,  KeyModifierNumLock },
    };
    KeyModifierMask out = 0;
    for (auto& t : table) {
        xkb_mod_index_t idx = xkb_keymap_mod_get_index(xkb_keymap_, t.name);
        if (idx != XKB_MOD_INVALID && (mods & (1u << idx)) != 0) {
            out |= t.bit;
        }
    }
    return out;
}

KeyModifierMask
EiKeyState::barrier_mask_from_xkb(std::uint32_t mods) const
{
    std::lock_guard<std::mutex> lock(xkb_mutex_);
    if (xkb_keymap_ == nullptr) {
        return 0;
    }
    struct { const char* name; KeyModifierMask bit; } table[] = {
        { XKB_MOD_NAME_SHIFT, KeyModifierShift },
        { XKB_MOD_NAME_CTRL,  KeyModifierControl },
        { XKB_MOD_NAME_MOD1,  KeyModifierAlt },
        { XKB_MOD_NAME_MOD4,  KeyModifierSuper },
        { XKB_MOD_NAME_MOD5,  KeyModifierAltGr },
        { XKB_MOD_NAME_CAPS,  KeyModifierCapsLock },
        { XKB_MOD_NAME_MOD2,  KeyModifierNumLock },
    };
    KeyModifierMask out = 0;
    for (auto& t : table) {
        xkb_mod_index_t idx = xkb_keymap_mod_get_index(xkb_keymap_, t.name);
        if (idx != XKB_MOD_INVALID && (mods & (1u << idx)) != 0) {
            out |= t.bit;
        }
    }
    return out;
}

void
EiKeyState::fakeKey(const Keystroke& keystroke)
{
    switch (keystroke.m_type) {
    case Keystroke::kButton:
        LOG((CLOG_DEBUG1 "ei fake key: %d %s", keystroke.m_data.m_button.m_button,
             keystroke.m_data.m_button.m_press ? "down" : "up"));
        screen_->fake_key_ei(keystroke.m_data.m_button.m_button,
                             keystroke.m_data.m_button.m_press);
        break;

    case Keystroke::kGroup:
        // Group/layout switching is not synthesized for Wayland; the keymap
        // entries already encode the layout (group) needed for each KeyID.
        break;
    }
}

bool
EiKeyState::fakeCtrlAltDel()
{
    // Let the generic KeyState machinery synthesize Ctrl+Alt+Del as three keys.
    return false;
}

KeyModifierMask
EiKeyState::pollActiveModifiers() const
{
    // The toggle state reported here is what the server sends to clients (it
    // is queried at every screen switch) and what seeds KeyState::m_mask, so
    // it must reflect the real session state: prefer the keyboard LEDs for
    // the lock modifiers and the shadowed xkb state for everything else.
    KeyModifierMask mask = current_barrier_mask();
    KeyModifierMask leds = 0;
    if (read_lock_leds(leds)) {
        mask &= ~(KeyModifierCapsLock | KeyModifierNumLock | KeyModifierScrollLock);
        mask |= leds;
    }
    return mask;
}

KeyModifierMask
EiKeyState::sync_locked_mods_from_leds()
{
    KeyModifierMask leds = 0;
    if (!read_lock_leds(leds)) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(xkb_mutex_);
    if (xkb_keymap_ == nullptr) {
        return 0;
    }

    // What our shadowed state currently believes (it follows lock keys typed
    // while on a client, which the compositor -- and thus the LED -- never
    // processes).
    KeyModifierMask cur = 0;
    if (xkb_state_ != nullptr) {
        struct { const char* name; KeyModifierMask bit; } table[] = {
            { XKB_MOD_NAME_CAPS, KeyModifierCapsLock },
            { XKB_MOD_NAME_MOD2, KeyModifierNumLock },
            { "Mod3",            KeyModifierScrollLock },
        };
        for (const auto& t : table) {
            if (xkb_state_mod_name_is_active(xkb_state_, t.name,
                                             XKB_STATE_MODS_LOCKED) > 0) {
                cur |= t.bit;
            }
        }
    }

    // Per-lock merge: a changed LED means the user toggled it on the server
    // screen (authoritative); an unchanged LED keeps the shadowed value so
    // client-side toggles survive across activations.
    KeyModifierMask target;
    KeyModifierMask adopted_changes = 0;
    if (last_led_mask_ < 0) {
        target = leds;
    } else {
        const KeyModifierMask prev = static_cast<KeyModifierMask>(last_led_mask_);
        const KeyModifierMask all[] = {
            KeyModifierCapsLock, KeyModifierNumLock, KeyModifierScrollLock
        };
        target = 0;
        for (KeyModifierMask bit : all) {
            if (((leds ^ prev) & bit) != 0) {
                target |= (leds & bit);
                adopted_changes |= bit;
            } else {
                target |= (cur & bit);
            }
        }
    }
    last_led_mask_ = static_cast<int>(leds);

    // Fresh state: clears any modifier stuck from a previous capture (a press
    // whose release we never saw) and applies the lock state so keysym
    // translation (numpad digits vs. arrows, letter case) matches what the
    // user expects.
    recreate_state_locked();
    if (xkb_state_ == nullptr) {
        return adopted_changes;
    }
    struct { KeyModifierMask bit; const char* names[2]; } locks[] = {
        { KeyModifierCapsLock,   { XKB_MOD_NAME_CAPS, nullptr } },
        { KeyModifierNumLock,    { "NumLock", XKB_MOD_NAME_MOD2 } },
        { KeyModifierScrollLock, { "ScrollLock", "Mod3" } },
    };
    xkb_mod_mask_t locked = 0;
    for (const auto& l : locks) {
        if ((target & l.bit) == 0) {
            continue;
        }
        for (const char* name : l.names) {
            if (name == nullptr) {
                continue;
            }
            xkb_mod_index_t idx = xkb_keymap_mod_get_index(xkb_keymap_, name);
            if (idx != XKB_MOD_INVALID) {
                locked |= (1u << idx);
            }
        }
    }
    xkb_state_update_mask(xkb_state_, 0, 0, locked, 0, 0, 0);
    LOG((CLOG_DEBUG "ei: synced lock modifiers (leds=0x%x shadowed=0x%x -> 0x%x, "
         "client resync=0x%x)",
         static_cast<unsigned>(leds), static_cast<unsigned>(cur),
         static_cast<unsigned>(target), static_cast<unsigned>(adopted_changes)));
    return adopted_changes;
}

void
EiKeyState::replay_lock_toggles(KeyModifierMask locks)
{
    // Runs on the glib worker thread; uses its own X connection. XWayland
    // routes XTEST through emulated input, so this updates the real seat's
    // lock state (and the LEDs the next sync reads back).
    if (x_display_failed_) {
        return;
    }
    Display* dpy = static_cast<Display*>(x_display_);
    if (dpy == nullptr) {
        dpy = XOpenDisplay(nullptr);
        if (dpy == nullptr) {
            x_display_failed_ = true;
            LOG((CLOG_WARN "ei: cannot open X display for lock-key replay; "
                 "Num/Caps lock may drift between server and client"));
            return;
        }
        x_display_ = dpy;
    }
    struct { KeyModifierMask bit; KeySym sym; } locksyms[] = {
        { KeyModifierNumLock,    XK_Num_Lock },
        { KeyModifierCapsLock,   XK_Caps_Lock },
        { KeyModifierScrollLock, XK_Scroll_Lock },
    };
    KeyModifierMask replayed = 0;
    for (const auto& l : locksyms) {
        if ((locks & l.bit) == 0) {
            continue;
        }
        KeyCode kc = XKeysymToKeycode(dpy, l.sym);
        if (kc == 0) {
            continue;
        }
        XTestFakeKeyEvent(dpy, kc, True, CurrentTime);
        XTestFakeKeyEvent(dpy, kc, False, CurrentTime);
        replayed |= l.bit;
    }
    XFlush(dpy);

    // Re-baseline the expected LED state from the REAL LEDs, not from a
    // prediction: on some compositors XTEST key injection does not reach the
    // seat's lock state at all (observed on GNOME 50 -- the LED stays put).
    // A wrong baseline would make the next sync misread the unchanged LED as
    // a server-side toggle and clobber lock state the user set on the client.
    if (replayed != 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        KeyModifierMask actual = 0;
        if (read_lock_leds(actual)) {
            std::lock_guard<std::mutex> lock(xkb_mutex_);
            last_led_mask_ = static_cast<int>(actual);
        }
    }
}

SInt32
EiKeyState::pollActiveGroup() const
{
    return 0;
}

void
EiKeyState::pollPressedKeys(KeyButtonSet&) const
{
    // no access to the compositor's physical key state
}
