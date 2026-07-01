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
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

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
    void                on_capture_activated(unsigned int activation_id, int cursor_x, int cursor_y);
    void                on_capture_deactivated();
    void                handle_receiver_fd();   // libei receiver readable
    // run on the glib worker thread (scheduled from the main thread) so all
    // libportal calls happen on the thread that owns the portal objects
    void                glib_update_barriers();
    void                glib_release_capture();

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
    void                send_screen_event(Event::Type type, void* data);
    void                sendClipboardEvent(Event::Type type, ClipboardID id);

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
    std::thread         clip_thread_;
    std::atomic<bool>   clip_running_{false};
    int                 clip_watch_pid_ = -1;   // wl-paste --watch child
    bool                wl_clipboard_ok_ = false;
    mutable std::mutex  clip_mutex_;
    std::string         clip_last_seen_;
    std::string         clip_last_set_;
    UInt32              seq_num_ = 0;

    // primary/capture (InputCapture) state, touched on the glib thread
    struct _XdpInputCaptureSession* ic_session_ = nullptr;
    struct ei*          ei_receiver_ = nullptr;
    ei_device*          capture_kbd_ = nullptr;
    unsigned int        capture_zone_set_ = 0;
    unsigned int        activation_id_ = 0;
    bool                capturing_ = false;
    KeyModifierMask     current_mask_ = 0;   // live modifier state from libei
    std::atomic<UInt32> active_sides_{0};
    // pointer-barrier objects we created: set_pointer_barriers() takes the GList
    // container but not the elements, so we retain and free these ourselves.
    std::vector<void*>  barriers_kept_;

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
