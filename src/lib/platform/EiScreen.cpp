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

#include "platform/EiScreen.h"
#include "platform/EiKeyState.h"
#include "platform/ClipboardImageTransport.h"
#include "barrier/mouse_types.h"
#include "barrier/IPrimaryScreen.h"
#include "barrier/IScreen.h"
#include "barrier/IClipboard.h"
#include "barrier/Clipboard.h"
#include "barrier/protocol_types.h"
#include "common/DataDirectories.h"
#include "base/IEventQueue.h"
#include "base/Log.h"

#include <cstdio>
#include <cstdlib>
#include <csignal>
#include <unistd.h>
#include <sys/wait.h>

#include <libportal/portal.h>
#include <libportal/inputcapture.h>
#include <libportal/inputcapture-zone.h>
#include <libportal/inputcapture-pointerbarrier.h>
#include <libei.h>
#include <glib-unix.h>
#include <linux/input-event-codes.h>

#include <chrono>
#include <fstream>
#include <functional>
#include <sstream>
#include <stdexcept>
#include <vector>

namespace {

// --- Wayland clipboard bridge helpers (wl-clipboard) ----------------------
//
// Every one-shot wl-paste/wl-copy runs under coreutils `timeout`: these are
// invoked synchronously (getClipboard runs on Barrier's main event loop), and
// a clipboard owner that never answers would otherwise hang the whole server
// -- no screen switching, no input -- forever.

std::string wl_paste(bool primary)
{
    const char* cmd = primary ? "timeout 5 wl-paste --primary --no-newline 2>/dev/null"
                              : "timeout 5 wl-paste --no-newline 2>/dev/null";
    FILE* f = popen(cmd, "r");
    if (f == nullptr) {
        return std::string();
    }
    std::string out;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        out.append(buf, n);
    }
    pclose(f);
    return out;
}

void wl_copy(bool primary, const std::string& text)
{
    const char* cmd = primary ? "timeout 5 wl-copy --primary 2>/dev/null"
                              : "timeout 5 wl-copy 2>/dev/null";
    FILE* f = popen(cmd, "w");
    if (f == nullptr) {
        return;
    }
    fwrite(text.data(), 1, text.size(), f);
    pclose(f);
}

// Read the raw bytes of a specific MIME type from the CLIPBOARD selection.
// Unlike wl_paste() this does no newline munging, so it is safe for binary
// payloads (images). The mime argument is always a fixed literal, so building
// the command string carries no injection risk.
std::string wl_paste_type(const char* mime)
{
    std::string cmd = std::string("timeout 5 wl-paste --type ") + mime + " 2>/dev/null";
    FILE* f = popen(cmd.c_str(), "r");
    if (f == nullptr) {
        return std::string();
    }
    std::string out;
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        out.append(buf, n);
    }
    pclose(f);
    return out;
}

// Offer raw bytes on the CLIPBOARD selection under a specific MIME type.
void wl_copy_type(const char* mime, const std::string& data)
{
    std::string cmd = std::string("timeout 5 wl-copy --type ") + mime + " 2>/dev/null";
    FILE* f = popen(cmd.c_str(), "w");
    if (f == nullptr) {
        return;
    }
    fwrite(data.data(), 1, data.size(), f);
    pclose(f);
}

// Newline-separated list of MIME types currently offered by the CLIPBOARD.
// Returns false when the listing could not be obtained in time. This is the
// cheap probe guarding every clipboard read: without a data-control protocol
// wl-paste needs a focus/offer handshake that never completes while a drag
// grab is active, so during drags each clipboard call would block for its
// full timeout -- freezing the main loop (and thus all input) for many
// seconds right when the pointer crosses screens.
bool wl_list_types(std::string& out)
{
    out.clear();
    FILE* f = popen("timeout 0.5 wl-paste --list-types 2>/dev/null", "r");
    if (f == nullptr) {
        return false;
    }
    char buf[1024];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        out.append(buf, n);
    }
    int status = pclose(f);
    if (WIFEXITED(status) && WEXITSTATUS(status) == 124) {
        return false;   // timed out: clipboard unreachable right now
    }
    return true;
}

bool types_have(const std::string& types, const char* mime)
{
    return types.find(mime) != std::string::npos;
}

uint32_t rd_le32(const std::string& s, size_t off)
{
    return  static_cast<uint32_t>(static_cast<unsigned char>(s[off])) |
           (static_cast<uint32_t>(static_cast<unsigned char>(s[off + 1])) << 8) |
           (static_cast<uint32_t>(static_cast<unsigned char>(s[off + 2])) << 16) |
           (static_cast<uint32_t>(static_cast<unsigned char>(s[off + 3])) << 24);
}

void app_le32(std::string& s, uint32_t v)
{
    s += static_cast<char>(v & 0xff);
    s += static_cast<char>((v >> 8) & 0xff);
    s += static_cast<char>((v >> 16) & 0xff);
    s += static_cast<char>((v >> 24) & 0xff);
}

// Barrier's kBitmap is a BMP *without* the 14-byte BITMAPFILEHEADER (a bare
// DIB). Prepend a correct file header so wl-clipboard can offer image/bmp.
std::string dib_to_bmp(const std::string& dib)
{
    if (dib.size() < 40) {
        return std::string();
    }
    uint32_t bi_size  = rd_le32(dib, 0);
    uint16_t bpp      = static_cast<uint16_t>(
        static_cast<unsigned char>(dib[14]) |
        (static_cast<unsigned char>(dib[15]) << 8));
    uint32_t clr_used = rd_le32(dib, 32);
    uint32_t palette  = 0;
    if (bpp <= 8) {
        palette = (clr_used != 0 ? clr_used : (1u << bpp)) * 4u;
    }
    uint32_t off   = 14u + bi_size + palette;
    uint32_t fsize = 14u + static_cast<uint32_t>(dib.size());

    std::string bmp;
    bmp.reserve(fsize);
    bmp += 'B';
    bmp += 'M';
    app_le32(bmp, fsize);
    app_le32(bmp, 0);      // bfReserved1/2
    app_le32(bmp, off);    // bfOffBits
    bmp += dib;
    return bmp;
}

// Strip the 14-byte BITMAPFILEHEADER to get Barrier's kBitmap payload.
std::string bmp_to_dib(const std::string& bmp)
{
    if (bmp.size() < 14 || bmp[0] != 'B' || bmp[1] != 'M') {
        return std::string();
    }
    return bmp.substr(14);
}

// Read a whole file into a string.
std::string read_file(const std::string& path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return std::string();
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// Convert image bytes between "png" and "bmp" using whatever codec the system
// already provides (ffmpeg, then Python Pillow). Screenshots land on the
// clipboard as PNG, but Barrier's kBitmap is a BMP -- so both directions are
// needed. Returns empty if no converter succeeds. BMP output is forced to
// 24bpp BI_RGB, which is what Barrier's kBitmap expects.
std::string convert_image(const std::string& input, const char* from, const char* to,
                          unsigned int max_dimension = 0)
{
    if (input.empty() || from == nullptr || to == nullptr) {
        return std::string();
    }
    char tmpl[] = "/tmp/barrier-clipXXXXXX";
    int fd = mkstemp(tmpl);
    if (fd < 0) {
        return std::string();
    }
    close(fd);
    unlink(tmpl);   // we only wanted a unique stem
    std::string stem(tmpl);
    std::string inpath  = stem + "." + from;
    std::string outpath = stem + "." + to;
    std::string pypath  = stem + ".py";

    {
        std::ofstream o(inpath, std::ios::binary);
        if (!o) {
            return std::string();
        }
        o.write(input.data(), static_cast<std::streamsize>(input.size()));
    }

    bool to_bmp = (std::string(to) == "bmp");
    std::vector<std::string> cmds;
    // ffmpeg: force bgr24 for BMP so it is a plain BI_RGB bitmap.
    std::string scale;
    if (max_dimension > 0) {
        const std::string dimension = std::to_string(max_dimension);
        scale = " -vf \"scale='min(iw," + dimension + ")':'min(ih," + dimension +
                ")':force_original_aspect_ratio=decrease\"";
    }
    cmds.push_back(std::string("timeout 10 ffmpeg -y -loglevel error -i ") + inpath +
                   scale + (to_bmp ? " -pix_fmt bgr24 " : " ") + outpath +
                   " 2>/dev/null");
    // Python Pillow fallback (script file avoids shell-quoting the code).
    {
        std::ofstream py(pypath);
        if (py) {
            py << "import sys\n"
                  "from PIL import Image\n"
                  "im = Image.open(sys.argv[1])\n"
                  "limit = int(sys.argv[4])\n"
                  "if limit > 0:\n"
                  "    resampling = getattr(Image, 'Resampling', Image)\n"
                  "    im.thumbnail((limit, limit), resampling.LANCZOS)\n"
                  "fmt = sys.argv[3].upper()\n"
                  "if fmt == 'BMP':\n"
                  "    im = im.convert('RGB')\n"
                  "im.save(sys.argv[2], fmt)\n";
        }
        cmds.push_back(std::string("timeout 10 python3 ") + pypath + " " + inpath + " " +
                       outpath + " " + to + " " + std::to_string(max_dimension) +
                       " 2>/dev/null");
    }

    std::string out;
    for (const auto& cmd : cmds) {
        if (system(cmd.c_str()) == 0) {
            out = read_file(outpath);
            if (!out.empty()) {
                break;
            }
        }
    }
    unlink(inpath.c_str());
    unlink(outpath.c_str());
    unlink(pypath.c_str());
    return out;
}

// Read the local clipboard's image as a Barrier kBitmap DIB (headerless BMP),
// converting from PNG when necessary. Returns empty if there is no image.
std::string clipboard_image_as_dib(const std::string& types)
{
    if (types_have(types, "image/bmp")) {
        std::string dib = bmp_to_dib(wl_paste_type("image/bmp"));
        if (!dib.empty()) {
            return dib;
        }
    }
    if (types_have(types, "image/png")) {
        std::string bmp = convert_image(wl_paste_type("image/png"), "png", "bmp");
        std::string dib = bmp_to_dib(bmp);
        if (!dib.empty()) {
            return dib;
        }
    }
    return std::string();
}

// Compact signature of a clipboard payload for change detection / loop breaking.
std::string clip_sig(const char* kind, const std::string& data)
{
    return std::string(kind) + ":" + std::to_string(data.size()) + ":" +
           std::to_string(std::hash<std::string>{}(data));
}

KeyModifierMask modifier_bit_for_keycode(uint32_t kc)
{
    switch (kc) {
    case KEY_LEFTCTRL:
    case KEY_RIGHTCTRL:  return KeyModifierControl;
    case KEY_LEFTSHIFT:
    case KEY_RIGHTSHIFT: return KeyModifierShift;
    case KEY_LEFTALT:    return KeyModifierAlt;
    case KEY_RIGHTALT:   return KeyModifierAltGr;
    case KEY_LEFTMETA:
    case KEY_RIGHTMETA:  return KeyModifierSuper;
    default:             return 0;
    }
}

ButtonID evdev_to_button_id(uint32_t button)
{
    switch (button) {
    case BTN_LEFT:   return kButtonLeft;
    case BTN_MIDDLE: return kButtonMiddle;
    case BTN_RIGHT:  return kButtonRight;
    case BTN_SIDE:   return 4;
    case BTN_EXTRA:  return 5;
    default:         return kButtonLeft;
    }
}

// --- client (RemoteDesktop) portal callbacks ------------------------------

void rd_session_started_cb(GObject* source, GAsyncResult* res, gpointer data)
{
    EiScreen* self = static_cast<EiScreen*>(data);
    XdpSession* session = XDP_SESSION(source);
    GError* err = nullptr;
    if (!xdp_session_start_finish(session, res, &err)) {
        self->on_session_failed(err != nullptr ? err->message : "start failed");
        if (err != nullptr) g_error_free(err);
        return;
    }
    self->on_session_started(reinterpret_cast<struct _XdpSession*>(session));
}

void rd_session_created_cb(GObject* source, GAsyncResult* res, gpointer data)
{
    EiScreen* self = static_cast<EiScreen*>(data);
    GError* err = nullptr;
    XdpSession* session = xdp_portal_create_remote_desktop_session_finish(
        XDP_PORTAL(source), res, &err);
    if (session == nullptr) {
        self->on_session_failed(err != nullptr ? err->message : "could not create session");
        if (err != nullptr) g_error_free(err);
        return;
    }
    xdp_session_start(session, nullptr, nullptr, rd_session_started_cb, self);
}

// --- server (InputCapture) portal callbacks -------------------------------

void ic_activated_cb(XdpInputCaptureSession*, guint activation_id, GVariant* options, gpointer data)
{
    double cx = -1.0, cy = -1.0;
    guint barrier_id = 0;
    if (options != nullptr) {
        gchar* dbg = g_variant_print(options, TRUE);
        LOG((CLOG_INFO "ei: capture activated, options: %s", dbg != nullptr ? dbg : "(none)"));
        g_free(dbg);
        g_variant_lookup(options, "cursor_position", "(dd)", &cx, &cy);
        g_variant_lookup(options, "barrier_id", "u", &barrier_id);
    }
    static_cast<EiScreen*>(data)->on_capture_activated(
        activation_id, static_cast<int>(cx), static_cast<int>(cy), barrier_id);
}

void ic_barriers_set_cb(GObject* source, GAsyncResult* res, gpointer data)
{
    GError* err = nullptr;
    GList* failed = xdp_input_capture_session_set_pointer_barriers_finish(
        reinterpret_cast<XdpInputCaptureSession*>(source), res, &err);
    unsigned int rejected = 0;
    if (err != nullptr) {
        LOG((CLOG_WARN "ei: set pointer barriers error: %s", err->message));
        g_error_free(err);
        rejected = 1;   // count the whole call as failed so it is retried
    }
    if (failed != nullptr) {
        rejected = g_list_length(failed);
        g_list_free(failed);
    }
    LOG((CLOG_INFO "ei: pointer barriers applied (%u rejected)", rejected));
    static_cast<EiScreen*>(data)->on_barriers_set(rejected);
}

gboolean apply_barriers_timeout_cb(gpointer data)
{
    static_cast<EiScreen*>(data)->glib_apply_barriers();
    return G_SOURCE_REMOVE;
}

void ic_deactivated_cb(XdpInputCaptureSession*, guint, GVariant*, gpointer data)
{
    static_cast<EiScreen*>(data)->on_capture_deactivated();
}

void ic_zones_changed_cb(XdpInputCaptureSession*, GVariant*, gpointer data)
{
    static_cast<EiScreen*>(data)->on_capture_zones_changed();
}

void ic_disabled_cb(XdpInputCaptureSession*, GVariant*, gpointer data)
{
    static_cast<EiScreen*>(data)->on_capture_disabled();
}

void ic_session_closed_cb(XdpSession*, gpointer data)
{
    static_cast<EiScreen*>(data)->on_capture_session_closed();
}

void rd_session_closed_cb(XdpSession*, gpointer data)
{
    static_cast<EiScreen*>(data)->on_rd_session_closed();
}

gboolean restart_capture_timeout_cb(gpointer data)
{
    static_cast<EiScreen*>(data)->glib_restart_input_capture();
    return G_SOURCE_REMOVE;
}

gboolean reenable_capture_timeout_cb(gpointer data)
{
    static_cast<EiScreen*>(data)->glib_reenable_capture();
    return G_SOURCE_REMOVE;
}

gboolean restart_remote_desktop_timeout_cb(gpointer data)
{
    static_cast<EiScreen*>(data)->glib_restart_remote_desktop();
    return G_SOURCE_REMOVE;
}

// context for the activation watchdog (which activation it is guarding)
struct ActivationWatch {
    EiScreen* screen;
    guint     activation_id;
};

gboolean activation_watchdog_cb(gpointer data)
{
    ActivationWatch* w = static_cast<ActivationWatch*>(data);
    w->screen->glib_activation_watchdog(w->activation_id);
    delete w;
    return G_SOURCE_REMOVE;
}

gboolean activation_stall_cb(gpointer data)
{
    ActivationWatch* w = static_cast<ActivationWatch*>(data);
    w->screen->glib_activation_stall_check(w->activation_id);
    delete w;
    return G_SOURCE_REMOVE;
}

gboolean activation_hard_release_cb(gpointer data)
{
    ActivationWatch* w = static_cast<ActivationWatch*>(data);
    w->screen->glib_activation_hard_release(w->activation_id);
    delete w;
    return G_SOURCE_REMOVE;
}

void ic_session_created_cb(GObject* source, GAsyncResult* res, gpointer data)
{
    EiScreen* self = static_cast<EiScreen*>(data);
    GError* err = nullptr;
    XdpInputCaptureSession* session = xdp_portal_create_input_capture_session_finish(
        XDP_PORTAL(source), res, &err);
    if (session == nullptr) {
        self->on_session_failed(err != nullptr ? err->message : "could not create capture session");
        if (err != nullptr) g_error_free(err);
        return;
    }
    self->on_capture_session_created(reinterpret_cast<struct _XdpInputCaptureSession*>(session));
}

gboolean receiver_fd_cb(gint, GIOCondition, gpointer data)
{
    static_cast<EiScreen*>(data)->handle_receiver_fd();
    return G_SOURCE_CONTINUE;
}

// scheduled from the main thread onto the glib worker thread
gboolean update_barriers_idle_cb(gpointer data)
{
    static_cast<EiScreen*>(data)->glib_update_barriers();
    return G_SOURCE_REMOVE;
}

gboolean release_capture_idle_cb(gpointer data)
{
    static_cast<EiScreen*>(data)->glib_release_capture();
    return G_SOURCE_REMOVE;
}

gboolean replay_lock_toggles_cb(gpointer data)
{
    static_cast<EiScreen*>(data)->glib_replay_lock_toggles();
    return G_SOURCE_REMOVE;
}

} // namespace

EiScreen::EiScreen(bool isPrimary, IEventQueue* events) :
    PlatformScreen(events),
    events_(events),
    is_primary_(isPrimary)
{
    key_state_ = new EiKeyState(this, events);

    if (!isPrimary) {
        token_path_ = (barrier::DataDirectories::profile() /
                       "wayland_remote_desktop.token").u8string();
        load_restore_token();
    }

    glib_thread_ = std::thread(&EiScreen::glib_thread_func, this);
    LOG((CLOG_DEBUG "ei: %s screen created; negotiating portal",
         isPrimary ? "primary (server)" : "secondary (client)"));

    // Clipboard sync uses wl-clipboard, which GNOME bridges to both native
    // Wayland apps and XWayland. Input stays on libei; only the clipboard
    // goes through this path.
    wl_clipboard_ok_ = (std::system(
        "command -v wl-copy >/dev/null 2>&1 && command -v wl-paste >/dev/null 2>&1") == 0);
    if (wl_clipboard_ok_) {
        clip_running_ = true;
        clip_thread_ = std::thread(&EiScreen::clipboard_poll_func, this);
        clip_prepare_thread_ = std::thread(&EiScreen::clipboard_prepare_func, this);
        LOG((CLOG_INFO "ei: clipboard sync enabled via wl-clipboard"));
    }
    else {
        LOG((CLOG_NOTE "ei: 'wl-clipboard' not installed; clipboard sharing "
             "disabled (install it with: sudo apt install wl-clipboard)"));
    }
}

EiScreen::~EiScreen()
{
    stopping_ = true;
    for (int i = 0; i < 600; ++i) {
        GMainLoop* loop = glib_loop_.load();
        if (loop != nullptr) {
            g_main_loop_quit(loop);
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (glib_thread_.joinable()) {
        glib_thread_.join();
    }
    clip_running_ = false;
    clip_prepare_cv_.notify_all();
    int watch_pid = clip_watch_pid_.load();
    if (watch_pid > 0) {
        // stop wl-paste --watch so the reader thread unblocks from fgets();
        // the thread itself reaps the child before exiting
        kill(watch_pid, SIGTERM);
    }
    if (clip_thread_.joinable()) {
        clip_thread_.join();
    }
    if (clip_prepare_thread_.joinable()) {
        clip_prepare_thread_.join();
    }
    delete key_state_;
}

//
// glib worker thread
//

void
EiScreen::glib_thread_func()
{
    glib_ctx_ = g_main_context_new();
    g_main_context_push_thread_default(glib_ctx_);
    GMainLoop* loop = g_main_loop_new(glib_ctx_, FALSE);
    glib_loop_.store(loop);

    portal_ = xdp_portal_new();

    if (is_primary_) {
        start_input_capture();
    } else {
        start_remote_desktop();
    }

    if (!stopping_.load()) {
        g_main_loop_run(loop);
    }

    // shutdown on this thread
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (ic_session_ != nullptr) {
            XdpInputCaptureSession* ic =
                reinterpret_cast<XdpInputCaptureSession*>(ic_session_);
            XdpSession* inner = xdp_input_capture_session_get_session(ic);
            if (inner != nullptr) {
                g_signal_handlers_disconnect_by_data(inner, this);
            }
            g_signal_handlers_disconnect_by_data(ic, this);
            xdp_input_capture_session_disable(ic);
            g_object_unref(ic_session_);
            ic_session_ = nullptr;
        }
        for (void* b : barriers_kept_) {
            g_object_unref(b);
        }
        barriers_kept_.clear();
        if (receiver_source_ != nullptr) {
            g_source_destroy(static_cast<GSource*>(receiver_source_));
            g_source_unref(static_cast<GSource*>(receiver_source_));
            receiver_source_ = nullptr;
        }
        if (ei_receiver_ != nullptr) {
            ei_unref(ei_receiver_);
            ei_receiver_ = nullptr;
        }
        if (session_ != nullptr) {
            g_signal_handlers_disconnect_by_data(
                reinterpret_cast<XdpSession*>(session_), this);
            xdp_session_close(reinterpret_cast<XdpSession*>(session_));
            g_object_unref(session_);
            session_ = nullptr;
        }
        session_ready_ = false;
    }
    if (portal_ != nullptr) {
        g_object_unref(portal_);
        portal_ = nullptr;
    }
    g_main_context_pop_thread_default(glib_ctx_);
    glib_loop_.store(nullptr);
    g_main_loop_unref(loop);
    g_main_context_unref(glib_ctx_);
    glib_ctx_ = nullptr;
}

//
// client (RemoteDesktop / injection)
//

void
EiScreen::start_remote_desktop()
{
    const char* token = restore_token_.empty() ? nullptr : restore_token_.c_str();
    xdp_portal_create_remote_desktop_session_full(
        portal_,
        static_cast<XdpDeviceType>(XDP_DEVICE_KEYBOARD | XDP_DEVICE_POINTER),
        XDP_OUTPUT_NONE,
        XDP_REMOTE_DESKTOP_FLAG_NONE,
        XDP_CURSOR_MODE_HIDDEN,
        XDP_PERSIST_MODE_PERSISTENT,
        token,
        nullptr,
        rd_session_created_cb,
        this);
}

void
EiScreen::on_session_started(struct _XdpSession* session)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        session_ = session;
    }
    // reconnect if the portal closes the session behind our back (portal
    // restart, permission revoked, ...) -- otherwise injection dies silently
    g_signal_connect(reinterpret_cast<XdpSession*>(session), "closed",
                     G_CALLBACK(rd_session_closed_cb), this);
    char* token = xdp_session_get_restore_token(reinterpret_cast<XdpSession*>(session));
    if (token != nullptr) {
        save_restore_token(token);
        g_free(token);
    }
    session_ready_ = true;
    LOG((CLOG_INFO "ei: RemoteDesktop portal session active; input injection ready"));
}

void
EiScreen::on_session_failed(const std::string& message)
{
    LOG((CLOG_ERR "ei: portal session failed: %s", message.c_str()));
    session_ready_ = false;
}

void
EiScreen::on_rd_session_closed()
{
    // check before locking: libportal can emit "closed" synchronously from
    // xdp_session_close()/unref while our shutdown/restart code holds mutex_
    if (stopping_.load()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    LOG((CLOG_ERR "ei: RemoteDesktop portal session closed externally; reconnecting"));
    session_ready_ = false;
    if (!restart_pending_) {
        restart_pending_ = true;
        GSource* src = g_timeout_source_new(2000);
        g_source_set_callback(src, restart_remote_desktop_timeout_cb, this, nullptr);
        g_source_attach(src, glib_ctx_);
        g_source_unref(src);
    }
}

void
EiScreen::glib_restart_remote_desktop()
{
    std::lock_guard<std::mutex> lock(mutex_);
    restart_pending_ = false;
    if (stopping_.load()) {
        return;
    }
    LOG((CLOG_INFO "ei: recreating RemoteDesktop portal session"));
    if (session_ != nullptr) {
        // already closed externally; detach our "closed" handler and drop it
        g_signal_handlers_disconnect_by_data(
            reinterpret_cast<XdpSession*>(session_), this);
        g_object_unref(session_);
        session_ = nullptr;
    }
    session_ready_ = false;
    start_remote_desktop();
}

void
EiScreen::load_restore_token()
{
    std::ifstream in(token_path_);
    if (in) {
        std::ostringstream ss;
        ss << in.rdbuf();
        restore_token_ = ss.str();
        while (!restore_token_.empty() &&
               (restore_token_.back() == '\n' || restore_token_.back() == '\r' ||
                restore_token_.back() == ' ')) {
            restore_token_.pop_back();
        }
        if (!restore_token_.empty()) {
            LOG((CLOG_DEBUG "ei: loaded RemoteDesktop restore token"));
        }
    }
}

void
EiScreen::save_restore_token(const std::string& token)
{
    if (token.empty()) return;
    std::ofstream out(token_path_, std::ios::trunc);
    if (out) {
        out << token;
        LOG((CLOG_DEBUG "ei: saved RemoteDesktop restore token to %s", token_path_.c_str()));
    }
    restore_token_ = token;
}

//
// server (InputCapture / capture)
//

void
EiScreen::start_input_capture()
{
    xdp_portal_create_input_capture_session(
        portal_,
        nullptr,
        static_cast<XdpInputCapability>(XDP_INPUT_CAPABILITY_KEYBOARD | XDP_INPUT_CAPABILITY_POINTER),
        nullptr,
        ic_session_created_cb,
        this);
}

void
EiScreen::on_capture_session_created(struct _XdpInputCaptureSession* session)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ic_session_ = session;
        enable_after_set_ = true;   // Enable() fires once the barriers are in
    }
    XdpInputCaptureSession* ic = reinterpret_cast<XdpInputCaptureSession*>(session);

    g_signal_connect(ic, "activated",      G_CALLBACK(ic_activated_cb),      this);
    g_signal_connect(ic, "deactivated",    G_CALLBACK(ic_deactivated_cb),    this);
    g_signal_connect(ic, "zones-changed",  G_CALLBACK(ic_zones_changed_cb),  this);
    g_signal_connect(ic, "disabled",       G_CALLBACK(ic_disabled_cb),       this);
    // the underlying portal session can be closed externally (portal restart,
    // permission revoked, logout of another session, ...): recreate it, or the
    // server silently never captures again
    XdpSession* inner = xdp_input_capture_session_get_session(ic);
    if (inner != nullptr) {
        g_signal_connect(inner, "closed", G_CALLBACK(ic_session_closed_cb), this);
    }

    // read the screen layout (all zones) for our shape and place the barriers
    on_capture_zones_changed();

    // connect the EIS receiver to read captured events
    GError* err = nullptr;
    int fd = xdp_input_capture_session_connect_to_eis(ic, &err);
    if (fd < 0) {
        on_session_failed(err != nullptr ? err->message : "connect_to_eis failed");
        if (err != nullptr) g_error_free(err);
        return;
    }
    ei_receiver_ = ei_new_receiver(nullptr);
    ei_configure_name(ei_receiver_, "barrier");
    if (ei_setup_backend_fd(ei_receiver_, fd) != 0) {
        LOG((CLOG_ERR "ei: failed to set up libei receiver"));
        return;
    }
    int rfd = ei_get_fd(ei_receiver_);
    LOG((CLOG_INFO "ei: receiver connected (eis_fd=%d, ei_fd=%d)", fd, rfd));
    // Watch the libei fd on OUR worker context. g_unix_fd_add() attaches to the
    // thread-default context, which is not reliably glib_ctx_ here, so attach
    // the source explicitly to glib_ctx_ (the context our loop runs).
    GSource* rsrc = g_unix_fd_source_new(rfd, G_IO_IN);
    g_source_set_callback(rsrc, G_SOURCE_FUNC(receiver_fd_cb), this, nullptr);
    g_source_attach(rsrc, glib_ctx_);
    receiver_source_ = rsrc;   // keep the ref; destroyed on restart/shutdown

    // NOTE: Enable() is issued by on_barriers_set() after the barrier set
    // completes -- the portal rejects SetPointerBarriers on an enabled session.
    session_ready_ = true;
    LOG((CLOG_INFO "ei: InputCapture portal session active; ready to capture input"));

    // Prime the libei connection: flush the handshake and process any events
    // that are already pending so the receiver actually starts up.
    handle_receiver_fd();
}

void
EiScreen::on_capture_zones_changed()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (ic_session_ == nullptr) return;
    GList* zones = xdp_input_capture_session_get_zones(
        reinterpret_cast<XdpInputCaptureSession*>(ic_session_));

    // Collect every zone (one per monitor). The screen shape reported to the
    // server is their bounding box, like the X11 backend's virtual screen.
    zones_.clear();
    SInt32 minx = 0, miny = 0, maxx = 0, maxy = 0;
    bool first = true;
    for (GList* l = zones; l != nullptr; l = l->next) {
        XdpInputCaptureZone* zone = static_cast<XdpInputCaptureZone*>(l->data);
        guint w = 0, h = 0; gint zx = 0, zy = 0;
        g_object_get(zone, "width", &w, "height", &h, "x", &zx, "y", &zy, nullptr);
        if (w == 0 || h == 0) {
            continue;
        }
        Zone z{ zx, zy, static_cast<SInt32>(w), static_cast<SInt32>(h) };
        zones_.push_back(z);
        LOG((CLOG_INFO "ei: capture zone %d: %dx%d+%d+%d",
             static_cast<int>(zones_.size()), z.w, z.h, z.x, z.y));
        if (first) {
            minx = z.x; miny = z.y; maxx = z.x + z.w; maxy = z.y + z.h;
            first = false;
        } else {
            if (z.x < minx)       minx = z.x;
            if (z.y < miny)       miny = z.y;
            if (z.x + z.w > maxx) maxx = z.x + z.w;
            if (z.y + z.h > maxy) maxy = z.y + z.h;
        }
    }
    if (!zones_.empty()) {
        x_ = minx; y_ = miny;
        w_ = maxx - minx;
        h_ = maxy - miny;
        LOG((CLOG_DEBUG "ei: capture shape (bounding box) %dx%d+%d+%d", w_, h_, x_, y_));
    }

    // A ZonesChanged emission (monitor sleep/wake, resolution change, ...)
    // invalidates every previously set pointer barrier, so they must be
    // re-applied here or the edges silently stop capturing.
    update_pointer_barriers();
}

void
EiScreen::update_pointer_barriers()
{
    if (ic_session_ == nullptr) return;

    // Skip when the desired barrier set is already applied: the server calls
    // reconfigure() on every client (re)connect with unchanged sides, and
    // re-applying needlessly would bounce the session through Disable/Enable.
    std::ostringstream sig;
    sig << active_sides_.load();
    for (const Zone& z : zones_) {
        sig << ',' << z.x << ':' << z.y << ':' << z.w << ':' << z.h;
    }
    if (sig.str() == barriers_applied_sig_) {
        LOG((CLOG_DEBUG "ei: pointer barriers already up to date"));
        return;
    }

    // While a capture is active, disabling the session would yank control
    // away from the user mid-crossing; re-apply once it deactivates.
    if (capturing_) {
        barriers_dirty_ = true;
        return;
    }

    barrier_retry_count_ = 0;
    if (session_enabled_) {
        // The portal REJECTS SetPointerBarriers on an enabled session
        // ("AccessDenied: Session already enabled"). Disable is fire-and-forget
        // and the portal frontend handles calls concurrently, so apply the new
        // barriers only after a grace period and re-enable from the
        // set-completion callback -- issuing Disable/Set/Enable back to back
        // races and can leave the session disabled with stale barriers.
        ++self_disable_count_;   // ignore the resulting "disabled" signal
        xdp_input_capture_session_disable(
            reinterpret_cast<XdpInputCaptureSession*>(ic_session_));
        session_enabled_ = false;
        enable_after_set_ = true;
        GSource* src = g_timeout_source_new(250);
        g_source_set_callback(src, apply_barriers_timeout_cb, this, nullptr);
        g_source_attach(src, glib_ctx_);
        g_source_unref(src);
        return;
    }

    apply_barriers_locked();
}

void
EiScreen::glib_apply_barriers()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_.load()) {
        return;
    }
    apply_barriers_locked();
}

void
EiScreen::finish_enable_locked()
{
    if (enable_after_set_ && ic_session_ != nullptr) {
        enable_after_set_ = false;
        xdp_input_capture_session_enable(
            reinterpret_cast<XdpInputCaptureSession*>(ic_session_));
        session_enabled_ = true;
        LOG((CLOG_DEBUG "ei: capture session enabled"));
    }
}

void
EiScreen::on_barriers_set(unsigned int rejected)
{
    if (stopping_.load()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (ic_session_ == nullptr) {
        return;
    }
    if (rejected > 0 && barrier_retry_count_ < 3) {
        // Usually a Disable/Set race inside the portal; try again while
        // (still) disabled.
        ++barrier_retry_count_;
        LOG((CLOG_WARN "ei: pointer barriers rejected; retrying (%d/3)",
             barrier_retry_count_));
        if (session_enabled_) {
            ++self_disable_count_;
            xdp_input_capture_session_disable(
                reinterpret_cast<XdpInputCaptureSession*>(ic_session_));
            session_enabled_ = false;
        }
        enable_after_set_ = true;
        GSource* src = g_timeout_source_new(300);
        g_source_set_callback(src, apply_barriers_timeout_cb, this, nullptr);
        g_source_attach(src, glib_ctx_);
        g_source_unref(src);
        return;
    }
    if (rejected > 0) {
        LOG((CLOG_ERR "ei: pointer barriers still rejected after retries; "
             "the pointer may not cross on some edges"));
    }
    barriers_applied_sig_ = barriers_pending_sig_;
    finish_enable_locked();
}

void
EiScreen::apply_barriers_locked()
{
    if (ic_session_ == nullptr) return;

    // Release the barrier objects created for the previous call. libportal takes
    // the GList container (transfer-container) but not the elements, so we own
    // and must keep the elements alive until we replace them / shut down.
    for (void* b : barriers_kept_) {
        g_object_unref(b);
    }
    barriers_kept_.clear();

    UInt32 sides = active_sides_.load();
    GList* barriers = nullptr;
    guint id = 1;

    // Place a barrier along each edge that has a neighbouring screen so the
    // compositor hands us control when the pointer crosses it.
    auto add_barrier = [&](int x1, int y1, int x2, int y2) {
        XdpInputCapturePointerBarrier* b =
            static_cast<XdpInputCapturePointerBarrier*>(
                g_object_new(XDP_TYPE_INPUT_CAPTURE_POINTER_BARRIER,
                             "id", id++,
                             "x1", x1, "y1", y1, "x2", x2, "y2", y2, nullptr));
        barriers = g_list_append(barriers, b);
        barriers_kept_.push_back(b);
    };

    // The compositor only accepts barriers that lie exactly on a zone
    // (monitor) edge, so with multiple monitors one barrier is placed per
    // zone whose edge sits on the outer boundary of the combined desktop.
    // A single barrier spanning the bounding box would be rejected outright
    // whenever two monitors are present -- the pointer would never cross.
    barrier_side_.clear();
    auto add_side_barrier = [&](UInt32 side, int x1, int y1, int x2, int y2) {
        barrier_side_[id] = side;   // record before add_barrier consumes id
        add_barrier(x1, y1, x2, y2);
    };
    std::vector<Zone> zones = zones_;
    if (zones.empty()) {
        zones.push_back(Zone{ x_, y_, w_, h_ });
    }
    for (const Zone& z : zones) {
        if ((sides & kLeftMask) && z.x == x_) {
            add_side_barrier(kLeftMask,   z.x,       z.y,        z.x,        z.y + z.h);
        }
        if ((sides & kRightMask) && z.x + z.w == x_ + w_) {
            add_side_barrier(kRightMask,  z.x + z.w, z.y,        z.x + z.w,  z.y + z.h);
        }
        if ((sides & kTopMask) && z.y == y_) {
            add_side_barrier(kTopMask,    z.x,       z.y,        z.x + z.w,  z.y);
        }
        if ((sides & kBottomMask) && z.y + z.h == y_ + h_) {
            add_side_barrier(kBottomMask, z.x,       z.y + z.h,  z.x + z.w,  z.y + z.h);
        }
    }

    // remember what this set corresponds to; committed on success
    std::ostringstream sig;
    sig << sides;
    for (const Zone& z : zones_) {
        sig << ',' << z.x << ':' << z.y << ':' << z.w << ':' << z.h;
    }
    barriers_pending_sig_ = sig.str();

    if (barriers != nullptr) {
        LOG((CLOG_INFO "ei: setting %u pointer barrier(s) for sides=0x%x on zone %dx%d+%d+%d",
             g_list_length(barriers), sides, w_, h_, x_, y_));
        // transfer-container: libportal frees the GList nodes. We must NOT free
        // the list here (that double-frees the container) and must keep the
        // barrier objects alive (see barriers_kept_ above).
        xdp_input_capture_session_set_pointer_barriers(
            reinterpret_cast<XdpInputCaptureSession*>(ic_session_),
            barriers, nullptr, ic_barriers_set_cb, this);
    }
    else {
        LOG((CLOG_WARN "ei: no pointer barriers to set (sides=0x%x); is a neighbour "
             "screen configured next to this one?", sides));
        barriers_applied_sig_ = barriers_pending_sig_;
        finish_enable_locked();
    }
}

void
EiScreen::on_capture_activated(unsigned int activation_id, int cursor_x, int cursor_y,
                               unsigned int barrier_id)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        activation_id_ = activation_id;
        capturing_ = true;
        presumed_disabled_ = false;   // an activation proves the session is enabled
        auto it = barrier_side_.find(barrier_id);
        crossed_side_ = (it != barrier_side_.end()) ? it->second : 0;
    }
    // fresh capture: drop motion state from the previous activation so the
    // first event can't produce a bogus jump on the client, and forget any
    // button whose release we never saw
    motion_rem_x_ = 0.0;
    motion_rem_y_ = 0.0;
    last_abs_x_ = -1.0;
    last_abs_y_ = -1.0;
    buttons_down_ = 0;
    events_since_activation_ = 0;

    // Align our shadowed lock state (Caps/Num/Scroll) with the real session
    // state before translating any key: toggles made while capture was
    // inactive are invisible to the xkb_state we feed. Locks that changed on
    // the server screen must also be pushed to the client (below) -- it never
    // saw those toggles, and a mismatched CapsLock makes it wrap every letter
    // in compensating CapsLock/Shift strokes, which breaks IME composition.
    KeyModifierMask client_resync = key_state_->sync_locked_mods_from_leds();
    // Report the pointer at the edge it actually crossed so the server switches
    // toward the correct neighbour. Prefer the real cursor position from the
    // portal; otherwise aim at the midpoint of the single active edge.
    int px = cursor_x;
    int py = cursor_y;
    if (px < 0 || py < 0) {
        UInt32 sides = active_sides_.load();
        px = x_ + w_ / 2;
        py = y_ + h_ / 2;
        if (sides & kLeftMask)        { px = x_;            py = y_ + h_ / 2; }
        else if (sides & kRightMask)  { px = x_ + w_ - 1;   py = y_ + h_ / 2; }
        else if (sides & kTopMask)    { px = x_ + w_ / 2;   py = y_; }
        else if (sides & kBottomMask) { px = x_ + w_ / 2;   py = y_ + h_ - 1; }
    }
    LOG((CLOG_INFO "ei: capture activated (id=%u), switching at cursor (%d,%d)",
         activation_id, px, py));
    send_screen_event(events_->forIPrimaryScreen().motionOnPrimary(),
                      IPrimaryScreen::MotionInfo::alloc(px, py));

    // Push server-side NumLock/ScrollLock toggles to the client as synthetic
    // key events. These are queued AFTER the motion above, so the server has
    // already switched to the client when they are processed (a refused
    // switch drops them harmlessly in PrimaryClient::keyDown). CapsLock is
    // NOT handled here: it is reconciled deterministically against a client
    // shadow on every real switch in leave().
    client_resync &= ~KeyModifierCapsLock;
    if (client_resync != 0) {
        struct { KeyModifierMask bit; KeyID id; uint32_t keycode; } locks[] = {
            { KeyModifierNumLock,    kKeyNumLock,    KEY_NUMLOCK },
            { KeyModifierScrollLock, kKeyScrollLock, KEY_SCROLLLOCK },
        };
        KeyModifierMask now = key_state_->current_barrier_mask();
        for (const auto& l : locks) {
            if ((client_resync & l.bit) == 0) {
                continue;
            }
            LOG((CLOG_INFO "ei: forwarding lock toggle (0x%x) to client",
                 static_cast<unsigned>(l.bit)));
            // X11 state semantics: the press carries the state before the
            // toggle took effect, the release the state after it.
            KeyModifierMask before = (now & l.bit) ? (now & ~l.bit) : (now | l.bit);
            KeyButton button = static_cast<KeyButton>(l.keycode);
            key_state_->sendKeyEvent(getEventTarget(), true,  false, l.id, before, 1, button);
            key_state_->sendKeyEvent(getEventTarget(), false, false, l.id, now,    1, button);
        }
    }

    // Watchdog: the compositor has already frozen local input for us, but the
    // server may refuse to switch (neighbour client not connected, position
    // rejected, ...). Nothing else releases the capture in that case, which
    // would leave the whole machine's input locked. If the server has not
    // left this screen shortly after the activation, hand input back.
    ActivationWatch* w = new ActivationWatch{ this, activation_id };
    GSource* src = g_timeout_source_new(500);
    g_source_set_callback(src, activation_watchdog_cb, w, nullptr);
    g_source_attach(src, glib_ctx_);
    g_source_unref(src);

    // Stall watchdog: when the barrier is crossed during a drag (mouse button
    // held), the compositor's implicit grab keeps all input events away from
    // our capture -- both screens appear frozen. Zero events this long after
    // an activation never happens for a genuine cross (the crossing motion
    // itself continues), so treat it as a stalled capture and steer back.
    ActivationWatch* ws = new ActivationWatch{ this, activation_id };
    GSource* ssrc = g_timeout_source_new(1200);
    g_source_set_callback(ssrc, activation_stall_cb, ws, nullptr);
    g_source_attach(ssrc, glib_ctx_);
    g_source_unref(ssrc);
}

void
EiScreen::glib_activation_stall_check(unsigned int activation_id)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_.load() || ic_session_ == nullptr) {
            return;
        }
        if (!capturing_ || activation_id_ != activation_id ||
            events_since_activation_ != 0 || !left_primary_.load()) {
            return;
        }
    }
    // The server switched to a client but the compositor never delivered a
    // single event (drag grab). Push the virtual cursor hard toward the edge
    // we came from so the server switches back to this screen on its own --
    // that runs the normal enter() path, which releases the capture and lets
    // the drag continue locally.
    SInt32 dx = 0, dy = 0;
    const SInt32 kBig = 100000;
    switch (crossed_side_) {
    case kLeftMask:   dx =  kBig; break;   // client is left; go right, home
    case kRightMask:  dx = -kBig; break;
    case kTopMask:    dy =  kBig; break;
    case kBottomMask: dy = -kBig; break;
    default:          dx = -kBig; break;
    }
    LOG((CLOG_WARN "ei: no input events since capture activation (drag in "
         "progress?); returning to this screen"));
    send_screen_event(events_->forIPrimaryScreen().motionOnSecondary(),
                      IPrimaryScreen::MotionInfo::alloc(dx, dy));

    // If the server does not come home (unusual config), free the input anyway.
    ActivationWatch* w = new ActivationWatch{ this, activation_id };
    GSource* src = g_timeout_source_new(600);
    g_source_set_callback(src, activation_hard_release_cb, w, nullptr);
    g_source_attach(src, glib_ctx_);
    g_source_unref(src);
}

void
EiScreen::glib_activation_hard_release(unsigned int activation_id)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_.load() || ic_session_ == nullptr) {
        return;
    }
    if (capturing_ && activation_id_ == activation_id && left_primary_.load()) {
        LOG((CLOG_WARN "ei: stalled capture (id=%u) could not be steered home; "
             "releasing input", activation_id));
        xdp_input_capture_session_release(
            reinterpret_cast<XdpInputCaptureSession*>(ic_session_), activation_id_);
        capturing_ = false;
    }
}

void
EiScreen::glib_activation_watchdog(unsigned int activation_id)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_.load() || ic_session_ == nullptr) {
        return;
    }
    if (capturing_ && activation_id_ == activation_id && !left_primary_.load()) {
        LOG((CLOG_WARN "ei: capture activated (id=%u) but no screen switch followed "
             "(client disconnected?); releasing input back to this screen",
             activation_id));
        xdp_input_capture_session_release(
            reinterpret_cast<XdpInputCaptureSession*>(ic_session_), activation_id_);
        capturing_ = false;
    }
}

void
EiScreen::on_capture_deactivated()
{
    std::lock_guard<std::mutex> lock(mutex_);
    capturing_ = false;
    presumed_disabled_ = false;   // a (de)activation proves the session is enabled
    motion_rem_x_ = 0.0;
    motion_rem_y_ = 0.0;
    last_abs_x_ = -1.0;
    last_abs_y_ = -1.0;
    // releases we can no longer observe must not leave the server "locked to
    // screen" forever
    buttons_down_ = 0;
    LOG((CLOG_DEBUG "ei: capture deactivated"));
    if (barriers_dirty_) {
        barriers_dirty_ = false;
        update_pointer_barriers();   // deferred re-apply from mid-capture
    }
}

void
EiScreen::on_capture_disabled()
{
    if (stopping_.load()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (ic_session_ == nullptr) {
        return;
    }
    if (self_disable_count_ > 0) {
        // echo of a Disable we issued while re-applying barriers; state is
        // already managed by that path
        --self_disable_count_;
        LOG((CLOG_DEBUG "ei: ignoring self-inflicted capture disable"));
        return;
    }
    LOG((CLOG_WARN "ei: capture session disabled by compositor (screen lock/session "
         "change?); will re-enable"));
    capturing_ = false;
    session_enabled_ = false;
    presumed_disabled_ = true;
    reenable_attempts_ = 0;
    if (!reenable_pending_) {
        reenable_pending_ = true;
        GSource* src = g_timeout_source_new(1000);
        g_source_set_callback(src, reenable_capture_timeout_cb, this, nullptr);
        g_source_attach(src, glib_ctx_);
        g_source_unref(src);
    }
}

void
EiScreen::glib_reenable_capture()
{
    std::lock_guard<std::mutex> lock(mutex_);
    reenable_pending_ = false;
    if (stopping_.load() || ic_session_ == nullptr || !presumed_disabled_) {
        return;
    }
    // There is no reply that confirms Enable took effect, so keep retrying at a
    // gentle rate until an activation proves the session is live again (e.g.
    // Enable is refused for as long as the screen is locked). Capped so a
    // permanently refusing compositor doesn't get poked forever.
    if (reenable_attempts_ == 0) {
        LOG((CLOG_INFO "ei: re-enabling input capture session"));
    }
    // force a fresh apply; Enable() follows from on_barriers_set()
    barriers_applied_sig_.clear();
    enable_after_set_ = true;
    update_pointer_barriers();
    if (++reenable_attempts_ < 720) {   // ~1 hour at 5s
        reenable_pending_ = true;
        GSource* src = g_timeout_source_new(5000);
        g_source_set_callback(src, reenable_capture_timeout_cb, this, nullptr);
        g_source_attach(src, glib_ctx_);
        g_source_unref(src);
    }
    else {
        LOG((CLOG_WARN "ei: giving up re-enabling the capture session; restart "
             "barriers if the pointer no longer crosses"));
    }
}

void
EiScreen::on_capture_session_closed()
{
    // check before locking: libportal can emit "closed" synchronously from
    // xdp_session_close()/unref while our shutdown/restart code holds mutex_
    if (stopping_.load()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    LOG((CLOG_ERR "ei: InputCapture portal session closed externally; recreating"));
    session_ready_ = false;
    capturing_ = false;
    if (!restart_pending_) {
        restart_pending_ = true;
        GSource* src = g_timeout_source_new(2000);
        g_source_set_callback(src, restart_capture_timeout_cb, this, nullptr);
        g_source_attach(src, glib_ctx_);
        g_source_unref(src);
    }
}

void
EiScreen::glib_restart_input_capture()
{
    std::lock_guard<std::mutex> lock(mutex_);
    restart_pending_ = false;
    if (stopping_.load()) {
        return;
    }
    LOG((CLOG_INFO "ei: recreating InputCapture portal session"));
    if (receiver_source_ != nullptr) {
        g_source_destroy(static_cast<GSource*>(receiver_source_));
        g_source_unref(static_cast<GSource*>(receiver_source_));
        receiver_source_ = nullptr;
    }
    if (ei_receiver_ != nullptr) {
        ei_unref(ei_receiver_);
        ei_receiver_ = nullptr;
    }
    capture_kbd_ = nullptr;
    for (void* b : barriers_kept_) {
        g_object_unref(b);
    }
    barriers_kept_.clear();
    if (ic_session_ != nullptr) {
        // detach our callbacks first: dropping the session may emit "closed"
        // synchronously, which would re-enter this object while mutex_ is held
        XdpInputCaptureSession* ic =
            reinterpret_cast<XdpInputCaptureSession*>(ic_session_);
        XdpSession* inner = xdp_input_capture_session_get_session(ic);
        if (inner != nullptr) {
            g_signal_handlers_disconnect_by_data(inner, this);
        }
        g_signal_handlers_disconnect_by_data(ic, this);
        g_object_unref(ic_session_);
        ic_session_ = nullptr;
    }
    capturing_ = false;
    session_enabled_ = false;
    barriers_dirty_ = false;
    enable_after_set_ = false;
    barrier_retry_count_ = 0;
    barriers_applied_sig_.clear();
    barriers_pending_sig_.clear();
    presumed_disabled_ = false;
    session_ready_ = false;
    start_input_capture();
}

void
EiScreen::handle_receiver_fd()
{
    static int s_calls = 0;
    if (s_calls < 30) {
        LOG((CLOG_INFO "ei: handle_receiver_fd() called"));
        ++s_calls;
    }
    ei_dispatch(ei_receiver_);
    struct ei_event* e;
    while ((e = ei_get_event(ei_receiver_)) != nullptr) {
        // Diagnostic: log the first several received events so we can see what
        // the compositor actually delivers after capture activation.
        static int s_rxlog = 0;
        if (s_rxlog < 60) {
            LOG((CLOG_INFO "ei: receiver event type=%d capturing=%d",
                 static_cast<int>(ei_event_get_type(e)), capturing_ ? 1 : 0));
            ++s_rxlog;
        }
        switch (ei_event_get_type(e)) {
        case EI_EVENT_DEVICE_RESUMED:
            LOG((CLOG_INFO "ei: receiver device resumed"));
            break;

        case EI_EVENT_SEAT_ADDED:
            LOG((CLOG_INFO "ei: receiver seat added; binding capabilities"));
            ei_seat_bind_capabilities(ei_event_get_seat(e),
                EI_DEVICE_CAP_POINTER, EI_DEVICE_CAP_BUTTON,
                EI_DEVICE_CAP_SCROLL, EI_DEVICE_CAP_KEYBOARD, NULL);
            break;

        case EI_EVENT_DEVICE_ADDED: {
            struct ei_device* d = ei_event_get_device(e);
            bool kbd = ei_device_has_capability(d, EI_DEVICE_CAP_KEYBOARD);
            LOG((CLOG_INFO "ei: receiver device added (kbd=%d)", kbd));
            if (kbd) {
                capture_kbd_ = d;
                struct ei_keymap* km = ei_device_keyboard_get_keymap(d);
                if (km != nullptr && ei_keymap_get_type(km) == EI_KEYMAP_TYPE_XKB) {
                    key_state_->set_keymap_from_fd(ei_keymap_get_fd(km), ei_keymap_get_size(km));
                    LOG((CLOG_INFO "ei: receiver keymap adopted"));
                }
            }
            break;
        }

        case EI_EVENT_POINTER_MOTION:
            if (capturing_) {
                ++events_since_activation_;
                // accumulate fractional motion so sub-pixel deltas aren't lost
                motion_rem_x_ += ei_event_pointer_get_dx(e);
                motion_rem_y_ += ei_event_pointer_get_dy(e);
                SInt32 dx = static_cast<SInt32>(motion_rem_x_);
                SInt32 dy = static_cast<SInt32>(motion_rem_y_);
                motion_rem_x_ -= dx;
                motion_rem_y_ -= dy;
                if (dx != 0 || dy != 0) {
                    send_screen_event(events_->forIPrimaryScreen().motionOnSecondary(),
                                      IPrimaryScreen::MotionInfo::alloc(dx, dy));
                }
            }
            break;

        case EI_EVENT_POINTER_MOTION_ABSOLUTE:
            if (capturing_) {
                ++events_since_activation_;
                double ax = ei_event_pointer_get_absolute_x(e);
                double ay = ei_event_pointer_get_absolute_y(e);
                if (last_abs_x_ >= 0.0) {
                    SInt32 dx = static_cast<SInt32>(ax - last_abs_x_);
                    SInt32 dy = static_cast<SInt32>(ay - last_abs_y_);
                    if (dx != 0 || dy != 0) {
                        send_screen_event(events_->forIPrimaryScreen().motionOnSecondary(),
                                          IPrimaryScreen::MotionInfo::alloc(dx, dy));
                    }
                }
                last_abs_x_ = ax;
                last_abs_y_ = ay;
            }
            break;

        case EI_EVENT_BUTTON_BUTTON:
            if (capturing_) {
                ++events_since_activation_;
                ButtonID id = evdev_to_button_id(ei_event_button_get_button(e));
                bool press = ei_event_button_get_is_press(e);
                // track held buttons so the server won't switch screens
                // mid-drag (isAnyMouseButtonDown)
                if (press) {
                    buttons_down_ |= (1u << id);
                } else {
                    buttons_down_ &= ~(1u << id);
                }
                send_screen_event(press ? events_->forIPrimaryScreen().buttonDown()
                                        : events_->forIPrimaryScreen().buttonUp(),
                                  IPrimaryScreen::ButtonInfo::alloc(id, 0));
            }
            break;

        case EI_EVENT_SCROLL_DISCRETE:
            if (capturing_) {
                ++events_since_activation_;
                SInt32 dx = static_cast<SInt32>(ei_event_scroll_get_discrete_dx(e));
                SInt32 dy = static_cast<SInt32>(ei_event_scroll_get_discrete_dy(e));
                // libei discrete is 120 per detent; Barrier wheel uses the same.
                send_screen_event(events_->forIPrimaryScreen().wheel(),
                                  IPrimaryScreen::WheelInfo::alloc(dx, -dy));
            }
            break;

        case EI_EVENT_KEYBOARD_MODIFIERS: {
            // Track the live modifier state so Ctrl/Shift/Alt combinations
            // (e.g. Ctrl+C) are forwarded with the correct modifier mask.
            uint32_t dep = ei_event_keyboard_get_xkb_mods_depressed(e);
            uint32_t lat = ei_event_keyboard_get_xkb_mods_latched(e);
            uint32_t lck = ei_event_keyboard_get_xkb_mods_locked(e);
            current_mask_ = key_state_->barrier_mask_from_xkb(dep | lat | lck);
            static int s_modlog = 0;
            if (s_modlog < 50) {
                LOG((CLOG_INFO "ei: modifiers xkb_dep=0x%x -> barrier mask=0x%x",
                     dep, static_cast<unsigned>(current_mask_)));
                ++s_modlog;
            }
            break;
        }

        case EI_EVENT_KEYBOARD_KEY:
            if (capturing_) {
                ++events_since_activation_;
                uint32_t keycode = ei_event_keyboard_get_key(e);
                bool press = ei_event_keyboard_get_key_is_press(e);

                // Report the modifier state from BEFORE this event, matching
                // X11's `state` field semantics that clients are built for: a
                // lone modifier press (e.g. the Super/Windows key) must not
                // already carry its own bit, or the client synthesizes it
                // wrongly. Translate the keysym before feeding the key too --
                // the key's own state doesn't affect its translation, but
                // Shift/Caps/Num from earlier events are already applied.
                KeyModifierMask mask = key_state_->current_barrier_mask();
                if (mask == 0) {
                    // fallback when no xkb_state exists (keymap failed to
                    // compile): held modifiers tracked by keycode
                    mask = current_mask_;
                }
                KeyID id = key_state_->key_id_for_keycode(keycode);

                // now feed the key into the live xkb_state for later events.
                // GNOME's InputCapture emits no KEYBOARD_MODIFIERS, so this
                // key stream is our source of truth for Shift level, Caps/Num
                // lock and AltGr.
                key_state_->update_xkb_key(keycode, press);
                KeyModifierMask modbit = modifier_bit_for_keycode(keycode);
                if (modbit != 0) {
                    if (press) current_mask_ |= modbit;
                    else       current_mask_ &= ~modbit;
                }

                // remember lock toggles: the compositor never sees these
                // (redirected), so they are replayed locally at enter()
                if (press) {
                    switch (keycode) {
                    case KEY_NUMLOCK:    pending_lock_toggles_ ^= KeyModifierNumLock;    break;
                    case KEY_CAPSLOCK:
                        pending_lock_toggles_ ^= KeyModifierCapsLock;
                        // the forwarded press below toggles the client too
                        client_caps_on_.store(!client_caps_on_.load());
                        break;
                    case KEY_SCROLLLOCK: pending_lock_toggles_ ^= KeyModifierScrollLock; break;
                    default: break;
                    }
                }
                static int s_keylog = 0;
                if (s_keylog < 60) {
                    LOG((CLOG_INFO "ei: key keycode=%u keyid=0x%x %s mask=0x%x",
                         keycode, static_cast<unsigned>(id), press ? "down" : "up",
                         static_cast<unsigned>(mask)));
                    ++s_keylog;
                }
                if (id != kKeyNone) {
                    KeyButton button = static_cast<KeyButton>(keycode);
                    key_state_->onKey(button, press, mask);
                    key_state_->sendKeyEvent(getEventTarget(), press, false,
                                             id, mask, 1, button);
                }
            }
            break;

        default:
            break;
        }
        ei_event_unref(e);
    }
}

void
EiScreen::send_screen_event(Event::Type type, void* data)
{
    // This is called from the glib worker thread. It must NOT use
    // kDeliverImmediately, which would dispatch the event (and run the server's
    // handlers) inline on this thread -- the server logic is not thread-safe and
    // that crashes it. Enqueue instead so the main thread dispatches it.
    events_->addEvent(Event(type, getEventTarget(), data));
}

//
// injection (secondary screen)
//

void
EiScreen::fakeMouseButton(ButtonID id, bool press)
{
    int button;
    switch (id) {
    case kButtonLeft:   button = BTN_LEFT;   break;
    case kButtonMiddle: button = BTN_MIDDLE; break;
    case kButtonRight:  button = BTN_RIGHT;  break;
    case 4:             button = BTN_SIDE;   break;
    case 5:             button = BTN_EXTRA;  break;
    default:            button = BTN_LEFT;   break;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!session_ready_ || session_ == nullptr) return;
    xdp_session_pointer_button(reinterpret_cast<XdpSession*>(session_), button,
                               press ? XDP_BUTTON_PRESSED : XDP_BUTTON_RELEASED);
}

void
EiScreen::fakeMouseMove(SInt32 x, SInt32 y)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (session_ready_ && session_ != nullptr) {
        xdp_session_pointer_motion(reinterpret_cast<XdpSession*>(session_),
                                   x - cursor_x_, y - cursor_y_);
    }
    cursor_x_ = x;
    cursor_y_ = y;
}

void
EiScreen::fakeMouseRelativeMove(SInt32 dx, SInt32 dy) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (session_ready_ && session_ != nullptr) {
        xdp_session_pointer_motion(reinterpret_cast<XdpSession*>(session_), dx, dy);
    }
    cursor_x_ += dx;
    cursor_y_ += dy;
}

void
EiScreen::fakeMouseWheel(SInt32 xDelta, SInt32 yDelta) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!session_ready_ || session_ == nullptr) return;
    XdpSession* session = reinterpret_cast<XdpSession*>(session_);
    if (yDelta != 0) xdp_session_pointer_axis_discrete(session, XDP_AXIS_VERTICAL_SCROLL, -yDelta / 120);
    if (xDelta != 0) xdp_session_pointer_axis_discrete(session, XDP_AXIS_HORIZONTAL_SCROLL, xDelta / 120);
}

void
EiScreen::fake_key_ei(uint32_t keycode, bool press)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!session_ready_ || session_ == nullptr) return;
    xdp_session_keyboard_key(reinterpret_cast<XdpSession*>(session_), FALSE,
                             static_cast<int>(keycode),
                             press ? XDP_KEY_PRESSED : XDP_KEY_RELEASED);
}

//
// screen lifecycle
//

void EiScreen::enable()  { key_state_->updateKeyMap(); }
void EiScreen::disable() {}

void
EiScreen::enter()
{
    left_primary_ = false;
    // Control returned to this (server) screen: release the portal capture on
    // the glib worker thread (all libportal calls must run there).
    if (is_primary_ && glib_ctx_ != nullptr) {
        g_main_context_invoke(glib_ctx_, release_capture_idle_cb, this);
        // replay lock keys typed while captured, shortly after the release
        // lands (so the fake keys aren't captured and forwarded again)
        if (pending_lock_toggles_.load() != 0) {
            GSource* src = g_timeout_source_new(250);
            g_source_set_callback(src, replay_lock_toggles_cb, this, nullptr);
            g_source_attach(src, glib_ctx_);
            g_source_unref(src);
        }
    }
}

void
EiScreen::glib_replay_lock_toggles()
{
    if (stopping_.load()) {
        return;
    }
    {
        // If the pointer already crossed back to a client, the fake keys
        // would be captured and forwarded (toggling the client once more).
        // Keep them pending; the next enter() schedules another replay.
        std::lock_guard<std::mutex> lock(mutex_);
        if (capturing_) {
            return;
        }
    }
    uint32_t locks = pending_lock_toggles_.exchange(0);
    if (locks != 0) {
        LOG((CLOG_INFO "ei: replaying lock-key toggles (mask=0x%x) into the "
             "local session", locks));
        key_state_->replay_lock_toggles(static_cast<KeyModifierMask>(locks));
    }
}

void
EiScreen::glib_release_capture()
{
    std::lock_guard<std::mutex> lock(mutex_);
    buttons_down_ = 0;
    if (ic_session_ != nullptr && capturing_) {
        xdp_input_capture_session_release(
            reinterpret_cast<XdpInputCaptureSession*>(ic_session_), activation_id_);
        capturing_ = false;
    }
    if (barriers_dirty_) {
        barriers_dirty_ = false;
        update_pointer_barriers();   // deferred re-apply from mid-capture
    }
}

bool
EiScreen::leave()
{
    // Going to a secondary screen. For the client this stops nothing; for the
    // server the portal capture is already active from the barrier hit. Record
    // the switch so the activation watchdog knows the capture is legitimate.
    left_primary_ = true;

    // Reconcile the client's CapsLock with ours on every real switch. This is
    // the only spot where the switch is guaranteed to happen (we are inside
    // Server::switchScreen), so the synthetic toggle queued here is processed
    // right after the cut-over and before any typed key. Without this, caps
    // enabled before the first crossing (or before barrier started) leaves
    // the client's caps off while our masks demand it -- and the client then
    // wraps every letter in VK_CAPITAL strokes, breaking IME composition.
    if (is_primary_) {
        bool want_caps =
            (key_state_->current_barrier_mask() & KeyModifierCapsLock) != 0;
        if (want_caps != client_caps_on_.load()) {
            LOG((CLOG_INFO "ei: syncing client CapsLock %s",
                 want_caps ? "on" : "off"));
            KeyModifierMask now = key_state_->current_barrier_mask();
            KeyModifierMask before = want_caps ? (now & ~KeyModifierCapsLock)
                                               : (now | KeyModifierCapsLock);
            KeyButton button = static_cast<KeyButton>(KEY_CAPSLOCK);
            key_state_->sendKeyEvent(getEventTarget(), true,  false,
                                     kKeyCapsLock, before, 1, button);
            key_state_->sendKeyEvent(getEventTarget(), false, false,
                                     kKeyCapsLock, now,    1, button);
            client_caps_on_.store(want_caps);
        }
    }
    return true;
}

//
// IScreen
//

void* EiScreen::getEventTarget() const { return const_cast<EiScreen*>(this); }
bool
EiScreen::getClipboard(ClipboardID id, IClipboard* clipboard) const
{
    // Only sync the CLIPBOARD selection; the PRIMARY selection changes on every
    // text selection and would cause constant clipboard churn.
    if (id != kClipboardClipboard || !wl_clipboard_ok_ || clipboard == nullptr) {
        return false;
    }
    // Clipboard acquisition and image conversion run on a worker.  This method
    // is called on Barrier's event loop while switching screens, so invoking
    // wl-paste/ffmpeg here can starve the remote client's heartbeat watchdog.
    std::string data;
    {
        std::lock_guard<std::mutex> lock(clip_mutex_);
        data = clip_marshaled_;
    }
    if (data.empty()) {
        LOG((CLOG_DEBUG "ei: prepared clipboard data is not available yet"));
        return false;
    }
    IClipboard::unmarshall(clipboard, data, 0);
    return true;
}

void
EiScreen::getShape(SInt32& x, SInt32& y, SInt32& width, SInt32& height) const
{
    x = x_; y = y_; width = w_; height = h_;
}

void
EiScreen::getCursorPos(SInt32& x, SInt32& y) const
{
    x = cursor_x_; y = cursor_y_;
}

//
// IPrimaryScreen
//

void
EiScreen::reconfigure(UInt32 activeSides)
{
    active_sides_ = activeSides;
    // Barriers are (re)applied on the glib worker thread; reconfigure() is
    // called from the main thread and must not touch libportal directly.
    if (is_primary_ && glib_ctx_ != nullptr) {
        g_main_context_invoke(glib_ctx_, update_barriers_idle_cb, this);
    }
}

void
EiScreen::glib_update_barriers()
{
    std::lock_guard<std::mutex> lock(mutex_);
    update_pointer_barriers();
}

void   EiScreen::warpCursor(SInt32 x, SInt32 y) { cursor_x_ = x; cursor_y_ = y; }
UInt32 EiScreen::registerHotKey(KeyID, KeyModifierMask) { return 0; }
void   EiScreen::unregisterHotKey(UInt32) {}
void   EiScreen::fakeInputBegin() {}
void   EiScreen::fakeInputEnd() {}
SInt32 EiScreen::getJumpZoneSize() const { return 1; }

bool
EiScreen::isAnyMouseButtonDown(UInt32& buttonID) const
{
    uint32_t held = buttons_down_.load();
    if (held == 0) {
        return false;
    }
    for (UInt32 b = 0; b < 32; ++b) {
        if ((held & (1u << b)) != 0) {
            buttonID = b;
            break;
        }
    }
    return true;
}
void   EiScreen::getCursorCenter(SInt32& x, SInt32& y) const { x = x_ + w_ / 2; y = y_ + h_ / 2; }

//
// misc IPlatformScreen
//

bool
EiScreen::setClipboard(ClipboardID id, const IClipboard* clipboard)
{
    // Only the CLIPBOARD selection is synced (see getClipboard).
    if (id != kClipboardClipboard || !wl_clipboard_ok_) {
        return false;
    }

    // While LEAVING this (server) screen, Server::switchScreen echoes the
    // clipboard we just provided straight back at us. Re-encoding and
    // re-owning our own data is pure waste -- for images it costs an ffmpeg
    // run plus a multi-megabyte wl-copy right on the switch path.
    if (is_primary_ && left_primary_.load()) {
        return true;
    }

    std::string data;
    if (clipboard != nullptr) {
        data = IClipboard::marshall(clipboard);
    } else {
        Clipboard empty;
        data = empty.marshall();
    }
    {
        std::lock_guard<std::mutex> lock(clip_prepare_mutex_);
        // Only the newest remote clipboard matters if updates arrive faster
        // than an image can be converted.
        clip_apply_marshaled_ = data;
        clip_apply_requested_ = true;
    }
    clip_prepare_cv_.notify_one();
    return true;
}

void
EiScreen::apply_remote_clipboard(const std::string& data)
{
    Clipboard clipboard;
    IClipboard::unmarshall(&clipboard, data, 0);

    // wl-copy can only advertise a single payload per invocation, so pick the
    // richest representation available: PNG > bitmap > HTML > text. The change-
    // detection thread uses the same priority, so the signature we record below
    // matches what it will read back (breaking the echo loop for every format).
    std::string kind = "text";
    std::string payload;
    const char* mime = nullptr;   // nullptr => plain text via wl_copy()

    if (clipboard.open(0)) {
        if (clipboard.has(IClipboard::kPNG)) {
            payload = clipboard.get(IClipboard::kPNG);
            if (!payload.empty()) {
                mime = "image/png";
                kind = "image";
            }
        }
        if (mime == nullptr && clipboard.has(IClipboard::kBitmap)) {
            std::string bmp = dib_to_bmp(clipboard.get(IClipboard::kBitmap));
            if (!bmp.empty()) {
                // Linux apps overwhelmingly expect image/png for paste, so
                // offer PNG when we can convert; otherwise fall back to BMP.
                std::string png = convert_image(bmp, "bmp", "png");
                if (!png.empty()) {
                    payload = png;
                    mime = "image/png";
                } else {
                    payload = bmp;
                    mime = "image/bmp";
                }
                kind = "image";
            }
        }
        if (mime == nullptr && kind != "image" &&
            clipboard.has(IClipboard::kHTML)) {
            payload = clipboard.get(IClipboard::kHTML);
            mime = "text/html";
            kind = "html";
        }
        if (mime == nullptr && kind == "text" &&
            clipboard.has(IClipboard::kText)) {
            payload = clipboard.get(IClipboard::kText);
        }
        clipboard.close();
    }

    {
        // Remember what we pushed so the change watcher doesn't echo it back as
        // a local change (which would loop it back to the client).
        std::lock_guard<std::mutex> lock(clip_mutex_);
        std::string sig = clip_sig(kind.c_str(), payload);
        clip_last_set_ = sig;
        clip_last_seen_ = sig;
        clip_marshaled_ = data;
    }
    LOG((CLOG_INFO "ei: set local clipboard from remote (%s, %zu bytes)",
         kind.c_str(), payload.size()));
    if (mime == nullptr) {
        wl_copy(false, payload);   // plain text (also clears when empty)
    } else {
        wl_copy_type(mime, payload);
    }
}

void
EiScreen::checkClipboards()
{
    // Called by Screen::leave() just before control switches away from this
    // screen. On GNOME wl-clipboard's watch mode is unavailable (no
    // data-control protocol), so this lazy check is the reliable way to
    // notice local copies. Never read or convert the clipboard here: this is
    // Barrier's event-loop thread, and a slow image owner would also prevent
    // heartbeat and disconnect processing. The worker publishes the prepared
    // clipboard when it is ready, even if the switch has already completed.
    {
        std::lock_guard<std::mutex> lock(clip_prepare_mutex_);
        clip_prepare_requested_ = true;
    }
    clip_prepare_cv_.notify_one();
}
void EiScreen::openScreensaver(bool) {}
void EiScreen::closeScreensaver() {}
void EiScreen::screensaver(bool) {}
void EiScreen::resetOptions() {}
void EiScreen::setOptions(const OptionsList&) {}
void EiScreen::setSequenceNumber(UInt32 seqNum) { seq_num_.store(seqNum); }

void
EiScreen::check_local_clipboard()
{
    if (!wl_clipboard_ok_) {
        return;
    }
    // Signature the richest representation we can actually forward (same
    // image > HTML > text priority as setClipboard) so genuine local changes
    // are detected while our own writes are not echoed back to the client.
    std::string types;
    if (!wl_list_types(types)) {
        LOG((CLOG_DEBUG "ei: clipboard unreachable (drag in progress?); "
             "skipping change check"));
        return;
    }
    std::string kind;
    std::string payload;
    // Sign the raw bytes of the primary representation. The image priority
    // (png before bmp) matches what setClipboard offers, so our own writes
    // produce a matching signature and are not echoed back.
    if (types_have(types, "image/png")) {
        kind = "image";
        payload = wl_paste_type("image/png");
    } else if (types_have(types, "image/bmp")) {
        kind = "image";
        payload = wl_paste_type("image/bmp");
    } else if (types_have(types, "text/html")) {
        kind = "html";
        payload = wl_paste_type("text/html");
    } else {
        kind = "text";
        payload = wl_paste(false);
    }
    const std::string sig = clip_sig(kind.c_str(), payload);
    {
        std::lock_guard<std::mutex> lock(clip_mutex_);
        if (sig == clip_last_seen_) {
            return;
        }
        clip_last_seen_ = sig;
        if (sig == clip_last_set_ || payload.empty()) {
            return;
        }
    }

    static const size_t limit_bytes =
        clipboardImageLimitBytes(getenv("BARRIER_CLIPBOARD_LIMIT_MB"));
    static const ClipboardImageWireFormat image_wire_format =
        clipboardImageWireFormat(getenv("BARRIER_CLIPBOARD_IMAGE_FORMAT"));

    const auto marshal_single_format = [](IClipboard::EFormat format,
                                          const std::string& data) {
        Clipboard clipboard;
        clipboard.open(0);
        clipboard.empty();
        clipboard.add(format, data);
        clipboard.close();
        return clipboard.marshall();
    };

    // Released Windows clients only understand kBitmap. Use that compatibility
    // format by default, but bound and resize the DIB before it can starve input
    // and keepalives on Barrier's ordered connection. Updated clients may opt
    // into compressed PNG with BARRIER_CLIPBOARD_IMAGE_FORMAT=png.
    std::string marshalled;
    if (kind == "image") {
        const bool source_is_png = types_have(types, "image/png");
        const char* source_format = source_is_png ? "png" : "bmp";
        if (image_wire_format == ClipboardImageWireFormat::PNG) {
            std::string png = source_is_png
                ? payload : convert_image(payload, "bmp", "png");
            if (png.empty()) {
                LOG((CLOG_WARN "ei: could not encode local clipboard image as PNG "
                     "(%zu bytes)", payload.size()));
                return;
            }
            marshalled = marshal_single_format(IClipboard::kPNG, png);
        } else {
            std::string bmp = source_is_png
                ? convert_image(payload, "png", "bmp") : payload;
            std::string dib = bmp_to_dib(bmp);
            if (dib.empty()) {
                LOG((CLOG_WARN "ei: could not encode local clipboard image as a "
                     "legacy bitmap (%zu bytes)", payload.size()));
                return;
            }
            marshalled = marshal_single_format(IClipboard::kBitmap, dib);

            if (marshalled.size() > limit_bytes) {
                const unsigned int max_dimension =
                    legacyBitmapMaxDimension(limit_bytes);
                std::string resized_bmp = convert_image(
                    payload, source_format, "bmp", max_dimension);
                std::string resized_dib = bmp_to_dib(resized_bmp);
                if (!resized_dib.empty()) {
                    const size_t original_size = marshalled.size();
                    marshalled = marshal_single_format(
                        IClipboard::kBitmap, resized_dib);
                    LOG((CLOG_NOTE "ei: resized legacy clipboard image to fit the "
                         "wire limit (%zu MB -> %zu MB, max dimension %u)",
                         original_size / (1024 * 1024),
                         marshalled.size() / (1024 * 1024), max_dimension));
                }
            }
        }
    } else if (kind == "html") {
        marshalled = marshal_single_format(IClipboard::kHTML, payload);
    } else {
        marshalled = marshal_single_format(IClipboard::kText, payload);
    }

    // All image representations share the same TCP stream as input and
    // keepalives. If conversion still cannot fit the limit, publish an empty
    // clipboard so the old large value is not retained and retried after each
    // reconnect.
    if (marshalled.size() > limit_bytes) {
        LOG((CLOG_NOTE "ei: clipboard %s is %zu MB; not sending it to the "
             "client (limit %zu MB; override with BARRIER_CLIPBOARD_LIMIT_MB)",
             kind.c_str(), marshalled.size() / (1024 * 1024),
             limit_bytes / (1024 * 1024)));
        Clipboard empty;
        const std::string empty_marshaled = empty.marshall();
        {
            std::lock_guard<std::mutex> lock(clip_mutex_);
            if (clip_last_seen_ != sig) {
                return;
            }
            clip_marshaled_ = empty_marshaled;
        }

        IScreen::ClipboardInfo* info = static_cast<IScreen::ClipboardInfo*>(
            malloc(sizeof(IScreen::ClipboardInfo)));
        if (info != nullptr) {
            info->m_id = kClipboardClipboard;
            info->m_sequenceNumber = seq_num_.load();
            events_->addEvent(Event(events_->forClipboard().clipboardGrabbed(),
                                    getEventTarget(), info));
        }
        return;
    }

    {
        std::lock_guard<std::mutex> lock(clip_mutex_);
        // A remote clipboard may have replaced this selection while image
        // conversion was running. Do not publish the stale local snapshot.
        if (clip_last_seen_ != sig) {
            return;
        }
        clip_marshaled_ = marshalled;
    }

    LOG((CLOG_INFO "ei: local clipboard prepared (%s, %zu raw bytes, %zu wire bytes)",
         kind.c_str(), payload.size(), marshalled.size()));
    IScreen::ClipboardInfo* info =
        static_cast<IScreen::ClipboardInfo*>(malloc(sizeof(IScreen::ClipboardInfo)));
    if (info == nullptr) {
        return;
    }
    info->m_id = kClipboardClipboard;
    info->m_sequenceNumber = seq_num_.load();
    events_->addEvent(Event(events_->forClipboard().clipboardGrabbed(),
                            getEventTarget(), info));
}

void
EiScreen::clipboard_prepare_func()
{
    while (clip_running_.load()) {
        std::unique_lock<std::mutex> lock(clip_prepare_mutex_);
        clip_prepare_cv_.wait(lock, [this]() {
            return !clip_running_.load() || clip_apply_requested_ ||
                   clip_prepare_requested_;
        });
        if (!clip_running_.load()) {
            break;
        }
        const bool apply = clip_apply_requested_;
        const bool prepare = clip_prepare_requested_;
        std::string apply_data;
        if (apply) {
            apply_data.swap(clip_apply_marshaled_);
        }
        clip_apply_requested_ = false;
        clip_prepare_requested_ = false;
        lock.unlock();
        if (apply) {
            apply_remote_clipboard(apply_data);
        }
        if (prepare) {
            check_local_clipboard();
        }
    }
}

void
EiScreen::clipboard_poll_func()
{
    // Use `wl-paste --watch` (one long-lived process that emits a line only
    // when the CLIPBOARD selection changes) instead of polling, so we don't
    // spawn a wl-paste process on a timer (which flickers clipboard-access
    // indicators in the UI). The watcher process can die (compositor hiccup,
    // session change, ...); restart it, or local copies silently stop
    // reaching the client from then on. Note that watch mode needs a
    // data-control protocol the compositor may not offer at all (GNOME):
    // in that case give up quickly -- checkClipboards() picks up local
    // copies when the pointer leaves this screen instead.
    int consecutive_failures = 0;
    while (clip_running_.load()) {
        int fds[2];
        if (pipe(fds) != 0) {
            return;
        }
        pid_t pid = fork();
        if (pid == 0) {
            // child: wl-paste --watch echo  -> prints a line on each change
            dup2(fds[1], STDOUT_FILENO);
            close(fds[0]);
            close(fds[1]);
            execlp("wl-paste", "wl-paste", "--watch", "echo", "changed",
                   static_cast<char*>(nullptr));
            _exit(127);
        }
        close(fds[1]);
        if (pid < 0) {
            close(fds[0]);
            return;
        }
        clip_watch_pid_ = pid;

        FILE* f = fdopen(fds[0], "r");
        bool got_line = false;
        char line[64];
        while (clip_running_.load() && f != nullptr && fgets(line, sizeof(line), f) != nullptr) {
            got_line = true;
            {
                std::lock_guard<std::mutex> lock(clip_prepare_mutex_);
                clip_prepare_requested_ = true;
            }
            clip_prepare_cv_.notify_one();
        }
        if (f != nullptr) {
            fclose(f);
        } else {
            close(fds[0]);
        }
        waitpid(pid, nullptr, 0);   // reap the dead watcher
        clip_watch_pid_ = -1;
        if (!clip_running_.load()) {
            break;
        }
        consecutive_failures = got_line ? 0 : consecutive_failures + 1;
        if (consecutive_failures >= 3) {
            LOG((CLOG_NOTE "ei: this compositor does not support wl-paste --watch; "
                 "clipboard changes are detected when the pointer leaves this "
                 "screen instead"));
            break;
        }
        LOG((CLOG_DEBUG "ei: clipboard watcher exited; restarting"));
        for (int i = 0; i < 20 && clip_running_.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
}
bool EiScreen::isPrimary() const { return is_primary_; }

void EiScreen::handleSystemEvent(const Event&, void*) {}
void EiScreen::updateButtons() {}
IKeyState* EiScreen::getKeyState() const { return key_state_; }
