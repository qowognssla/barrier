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

#pragma once

#include "barrier/KeyState.h"

#include <mutex>
#include <xkbcommon/xkbcommon.h>

class EiScreen;

//! Key state for a Wayland (libei) screen
/*!
Builds the Barrier key map from an xkbcommon keymap (xkb keysyms are identical
to X11 keysyms) and synthesizes key events through libei by calling back into
the owning EiScreen.
*/
class EiKeyState : public KeyState {
public:
    EiKeyState(EiScreen* screen, IEventQueue* events);
    ~EiKeyState();

    //! Rebuild the xkb keymap from a keymap text fd (as provided by libei).
    //! Falls back to the system default layout if never called.
    void                init_default_keymap();
    void                set_keymap_from_fd(int fd, std::size_t size);

    //! Map an evdev keycode (as delivered by libei capture) to a Barrier KeyID.
    KeyID               key_id_for_keycode(std::uint32_t evdev_keycode) const;

    //! Convert an xkb modifier bitmask (from libei) to a Barrier modifier mask.
    KeyModifierMask     barrier_mask_from_xkb(std::uint32_t xkb_mods) const;

    // IKeyState overrides
    bool                fakeCtrlAltDel() override;
    KeyModifierMask     pollActiveModifiers() const override;
    SInt32              pollActiveGroup() const override;
    void                pollPressedKeys(KeyButtonSet& pressedKeys) const override;

protected:
    // KeyState overrides
    void                getKeyMap(barrier::KeyMap& keyMap) override;
    void                fakeKey(const Keystroke& keystroke) override;

private:
    EiScreen*           screen_ = nullptr;
    struct xkb_context* xkb_ = nullptr;
    struct xkb_keymap*  xkb_keymap_ = nullptr;
    // xkb_keymap_ is read on the main thread (getKeyMap/key mapping) and
    // replaced on the libei worker thread (set_keymap_from_fd); guard it.
    mutable std::mutex  xkb_mutex_;
};
