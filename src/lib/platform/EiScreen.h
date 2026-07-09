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

#include "barrier/PlatformScreen.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// opaque libportal / glib / libei types (real definitions pulled into the .cpp)
struct _XdpPortal;
struct _XdpSession;
struct _XdpInputCaptureSession;
struct _GMainContext;
struct _GMainLoop;
struct ei;
struct ei_device;

class EiKeyState;

//! Wayland screen implementation backed by the desktop portals (libportal).
/*!
The client/secondary role injects input through the XDG RemoteDesktop portal.
A one-time user authorization is persisted via a restore token so subsequent
runs reconnect without prompting.
*/
class EiScreen : public PlatformScreen {
public:
    EiScreen(bool isPrimary, IEventQueue* events);
    virtual ~EiScreen();

    // IScreen overrides
    void*               getEventTarget() const override;
    bool                getClipboard(ClipboardID id, IClipboard*) const override;
    void                getShape(SInt32& x, SInt32& y,
                            SInt32& width, SInt32& height) const override;
    void                getCursorPos(SInt32& x, SInt32& y) const override;

    // IPrimaryScreen overrides
    void                reconfigure(UInt32 activeSides) override;
    void                warpCursor(SInt32 x, SInt32 y) override;
    UInt32              registerHotKey(KeyID key, KeyModifierMask mask) override;
    void                unregisterHotKey(UInt32 id) override;
    void                fakeInputBegin() override;
    void                fakeInputEnd() override;
    SInt32              getJumpZoneSize() const override;
    bool                isAnyMouseButtonDown(UInt32& buttonID) const override;
    void                getCursorCenter(SInt32& x, SInt32& y) const override;

    // ISecondaryScreen overrides
    void                fakeMouseButton(ButtonID id, bool press) override;
    void                fakeMouseMove(SInt32 x, SInt32 y) override;
    void                fakeMouseRelativeMove(SInt32 dx, SInt32 dy) const override;
    void                fakeMouseWheel(SInt32 xDelta, SInt32 yDelta) const override;

    // IPlatformScreen overrides
    void                enable() override;
    void                disable() override;
    void                enter() override;
    bool                leave() override;
    bool                setClipboard(ClipboardID id, const IClipboard*) override;
    void                checkClipboards() override;
    void                openScreensaver(bool notify) override;
    void                closeScreensaver() override;
    void                screensaver(bool activate) override;
    void                resetOptions() override;
    void                setOptions(const OptionsList& options) override;
    void                setSequenceNumber(UInt32) override;
    bool                isPrimary() const override;

    const std::string&  getDropTarget() const override { return drop_target_; }
    void                setDropTarget(const std::string&) override {}

    //! Inject a single key (evdev keycode) through the portal. Called by EiKeyState.
    void                fake_key_ei(uint32_t keycode, bool press);

    // called from the glib worker thread's portal callbacks
    const std::string&  requested_restore_token() const { return restore_token_; }
    void                on_session_started(struct _XdpSession* session);
    void                on_session_failed(const std::string& message);

    // primary/capture (InputCapture portal) callbacks, run on the glib thread
    void                on_capture_session_created(struct _XdpInputCaptureSession* session);
    void                on_capture_zones_changed();
    void                on_capture_activated(unsigned int activation_id, int cursor_x, int cursor_y,
                                             unsigned int barrier_id);
    void                on_capture_deactivated();
    void                on_capture_disabled();
    void                on_capture_session_closed();
    void                on_rd_session_closed();
    void                handle_receiver_fd();   // libei receiver readable
    // run on the glib worker thread (scheduled from the main thread) so all
    // libportal calls happen on the thread that owns the portal objects
    void                glib_update_barriers();
    void                glib_apply_barriers();
    void                on_barriers_set(unsigned int rejected);
    void                glib_release_capture();
    void                glib_activation_watchdog(unsigned int activation_id);
    void                glib_activation_stall_check(unsigned int activation_id);
    void                glib_activation_hard_release(unsigned int activation_id);
    void                glib_replay_lock_toggles();
    void                glib_reenable_capture();
    void                glib_restart_input_capture();
    void                glib_restart_remote_desktop();

protected:
    // IPlatformScreen overrides
    void                handleSystemEvent(const Event& event, void*) override;
    void                updateButtons() override;
    IKeyState*          getKeyState() const override;

private:
    void                glib_thread_func();
    void                load_restore_token();
    void                save_restore_token(const std::string& token);
    void                start_remote_desktop();   // client, on glib thread
    void                start_input_capture();     // server, on glib thread
    void                update_pointer_barriers(); // server, on glib thread
    void                apply_barriers_locked();   // caller holds mutex_
    void                finish_enable_locked();    // caller holds mutex_
    void                send_screen_event(Event::Type type, void* data);

private:
    IEventQueue*        events_;
    EiKeyState*         key_state_ = nullptr;
    bool                is_primary_;
    std::string         drop_target_;

    // portal state (session_/session_ready_ guarded by mutex_)
    mutable std::mutex  mutex_;
    struct _XdpPortal*  portal_ = nullptr;
    struct _XdpSession* session_ = nullptr;
    std::atomic<bool>   session_ready_{false};

    struct _GMainContext* glib_ctx_ = nullptr;
    std::atomic<struct _GMainLoop*> glib_loop_{nullptr};
    std::atomic<bool>   stopping_{false};
    std::thread         glib_thread_;

    std::string         token_path_;
    std::string         restore_token_;

    // clipboard sync via the Wayland clipboard bridge (wl-clipboard). Input is
    // libei; the clipboard is read/written with wl-paste/wl-copy, which GNOME
    // bridges to both native Wayland apps and XWayland.
    void                clipboard_poll_func();
    void                clipboard_prepare_func();
    void                check_local_clipboard();
    void                apply_remote_clipboard(const std::string& data);
    std::thread         clip_thread_;
    std::thread         clip_prepare_thread_;
    std::atomic<bool>   clip_running_{false};
    std::atomic<int>    clip_watch_pid_{-1};   // wl-paste --watch child
    bool                wl_clipboard_ok_ = false;
    mutable std::mutex  clip_mutex_;
    std::string         clip_last_seen_;
    std::string         clip_last_set_;
    std::string         clip_marshaled_;
    std::mutex          clip_prepare_mutex_;
    std::condition_variable clip_prepare_cv_;
    bool                clip_prepare_requested_ = false;
    bool                clip_apply_requested_ = false;
    std::string         clip_apply_marshaled_;
    std::atomic<UInt32> seq_num_{0};

    // primary/capture (InputCapture) state, touched on the glib thread
    struct _XdpInputCaptureSession* ic_session_ = nullptr;
    struct ei*          ei_receiver_ = nullptr;
    void*               receiver_source_ = nullptr;   // GSource* watching the libei fd
    ei_device*          capture_kbd_ = nullptr;
    unsigned int        capture_zone_set_ = 0;
    unsigned int        activation_id_ = 0;
    bool                capturing_ = false;
    bool                session_enabled_ = false;     // capture session Enable()d
    bool                barriers_dirty_ = false;      // re-apply deferred (was capturing)
    int                 self_disable_count_ = 0;      // Disable()s we issued ourselves
    bool                enable_after_set_ = false;    // Enable() once barriers applied
    int                 barrier_retry_count_ = 0;
    std::string         barriers_applied_sig_;        // last successfully applied set
    std::string         barriers_pending_sig_;        // set currently in flight
    bool                restart_pending_ = false;     // portal-session restart scheduled
    bool                presumed_disabled_ = false;   // compositor sent "disabled"
    bool                reenable_pending_ = false;    // re-enable retry scheduled
    int                 reenable_attempts_ = 0;
    KeyModifierMask     current_mask_ = 0;   // live modifier state from libei
    std::atomic<UInt32> active_sides_{0};
    // set by leave()/enter() on the main thread; read by the activation
    // watchdog on the glib thread to detect "capture activated but the server
    // never switched screens" (which must release the capture or all local
    // input stays frozen)
    std::atomic<bool>   left_primary_{false};
    // pointer-barrier objects we created: set_pointer_barriers() takes the GList
    // container but not the elements, so we retain and free these ourselves.
    std::vector<void*>  barriers_kept_;
    // which screen edge each barrier id sits on (kLeftMask etc.)
    std::map<unsigned int, UInt32> barrier_side_;

    // all capture zones (one per monitor), global compositor coordinates;
    // x_/y_/w_/h_ hold their bounding box
    struct Zone { SInt32 x, y, w, h; };
    std::vector<Zone>   zones_;

    // mouse buttons currently held on the captured (physical) input; only
    // visible while a capture is active. Consulted by isAnyMouseButtonDown()
    // so the server refuses to switch screens mid-drag (X11 parity).
    std::atomic<uint32_t> buttons_down_{0};
    // input events received since the current activation (glib thread only);
    // zero after >1s means the compositor is withholding events (e.g. an
    // implicit drag grab) and the capture must be abandoned
    int                 events_since_activation_ = 0;
    // edge crossed by the current activation (kLeftMask etc.)
    UInt32              crossed_side_ = 0;
    // lock keys (Caps/Num/Scroll, as Barrier modifier bits) toggled while
    // captured; replayed into the local session after returning home, since
    // the compositor never processed those redirected key presses
    std::atomic<uint32_t> pending_lock_toggles_{0};
    // shadow of the client's CapsLock state (assumed off at startup; flipped
    // by every CapsLock key we forward or synthesize). When the client's caps
    // disagrees with the caps bit in our key masks, its key machinery wraps
    // EVERY letter in VK_CAPITAL toggle+restore strokes -- which commits IME
    // composition and shatters Korean input into bare jamo.
    std::atomic<bool>   client_caps_on_{false};

    // shadow cursor position used for relative-motion injection
    mutable SInt32      cursor_x_ = 0;
    mutable SInt32      cursor_y_ = 0;

    // capture-side motion accumulation (glib thread only)
    double              motion_rem_x_ = 0.0;
    double              motion_rem_y_ = 0.0;
    double              last_abs_x_ = -1.0;
    double              last_abs_y_ = -1.0;

    // screen geometry (RemoteDesktop has no output info; best-effort default)
    SInt32              x_ = 0, y_ = 0, w_ = 1920, h_ = 1080;
};
