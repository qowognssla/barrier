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
    //! Uses the live xkb_state, so the keysym already reflects Shift level,
    //! Caps/Num lock and AltGr (e.g. numpad digits vs. arrows).
    KeyID               key_id_for_keycode(std::uint32_t evdev_keycode) const;

    //! Convert an xkb modifier bitmask (from libei) to a Barrier modifier mask.
    KeyModifierMask     barrier_mask_from_xkb(std::uint32_t xkb_mods) const;

    //! Feed a captured key press/release into the live xkb_state so that the
    //! keymap's modifier and lock (Caps/Num) state stays current. GNOME's
    //! InputCapture does not emit KEYBOARD_MODIFIERS events, so we track the
    //! state ourselves from the key stream.
    void                update_xkb_key(std::uint32_t evdev_keycode, bool press);

    //! Effective Barrier modifier mask derived from the live xkb_state
    //! (depressed + latched + locked), including Caps/Num lock.
    KeyModifierMask     current_barrier_mask() const;

    //! Reset the live xkb_state and set its locked modifiers (Caps/Num/Scroll
    //! lock) from the keyboard LEDs in /sys/class/leds. The compositor offers
    //! no API for its lock state, and toggles made while capture is inactive
    //! are invisible to us -- the LEDs are the only truthful source. Called at
    //! each capture activation. A lock LED that did NOT change since the last
    //! sync keeps our shadowed value instead, so lock keys typed while on a
    //! client (which never reach the compositor) are not clobbered.
    //! Returns the lock bits adopted from a CHANGED LED (i.e. toggled on the
    //! server screen since the last sync): the client missed those toggles and
    //! must be sent synthetic lock-key events to stay in sync -- a mismatched
    //! CapsLock makes the client wrap every letter in compensating
    //! CapsLock/Shift strokes, which breaks IME composition (Korean).
    KeyModifierMask     sync_locked_mods_from_leds();

    //! Replay lock-key toggles (Caps/Num/Scroll, given as Barrier modifier
    //! bits) into the local session via XTest/XWayland. Used after returning
    //! to this screen for lock keys typed while input was captured -- those
    //! were redirected wholesale, so the compositor never processed them.
    void                replay_lock_toggles(KeyModifierMask locks);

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
    // (re)create xkb_state_ from the current xkb_keymap_. Caller holds xkb_mutex_.
    void                recreate_state_locked();

    EiScreen*           screen_ = nullptr;
    struct xkb_context* xkb_ = nullptr;
    struct xkb_keymap*  xkb_keymap_ = nullptr;
    // live modifier/lock state, fed by update_xkb_key() on the worker thread.
    struct xkb_state*   xkb_state_ = nullptr;
    // xkb_keymap_ is read on the main thread (getKeyMap/key mapping) and
    // replaced on the libei worker thread (set_keymap_from_fd); guard it.
    mutable std::mutex  xkb_mutex_;

    // LED lock mask observed at the previous sync (-1 = never synced)
    int                 last_led_mask_ = -1;
    // lazily opened X (XWayland) connection for replay_lock_toggles()
    void*               x_display_ = nullptr;
    bool                x_display_failed_ = false;
};
