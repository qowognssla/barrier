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
#include <cstring>

// xkb keycodes are evdev keycodes offset by 8; libei expects evdev keycodes.
static const uint32_t kXkbEvdevOffset = 8;

EiKeyState::EiKeyState(EiScreen* screen, IEventQueue* events) :
    KeyState(events),
    screen_(screen)
{
    xkb_ = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    init_default_keymap();
}

EiKeyState::~EiKeyState()
{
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
    // As an injection-only (secondary) screen we don't read the compositor's
    // live modifier state; report none and rely on shadowed state.
    return 0;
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
