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
#include "barrier/mouse_types.h"
#include "barrier/IPrimaryScreen.h"
#include "barrier/IScreen.h"
#include "barrier/IClipboard.h"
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

std::string wl_paste(bool primary)
{
    const char* cmd = primary ? "wl-paste --primary --no-newline 2>/dev/null"
                              : "wl-paste --no-newline 2>/dev/null";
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
    const char* cmd = primary ? "wl-copy --primary 2>/dev/null" : "wl-copy 2>/dev/null";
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
    std::string cmd = std::string("wl-paste --type ") + mime + " 2>/dev/null";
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
    std::string cmd = std::string("wl-copy --type ") + mime + " 2>/dev/null";
    FILE* f = popen(cmd.c_str(), "w");
    if (f == nullptr) {
        return;
    }
    fwrite(data.data(), 1, data.size(), f);
    pclose(f);
}

// Newline-separated list of MIME types currently offered by the CLIPBOARD.
std::string wl_list_types()
{
    FILE* f = popen("wl-paste --list-types 2>/dev/null", "r");
    if (f == nullptr) {
        return std::string();
    }
    std::string out;
    char buf[1024];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        out.append(buf, n);
    }
    pclose(f);
    return out;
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
std::string convert_image(const std::string& input, const char* from, const char* to)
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
    cmds.push_back(std::string("ffmpeg -y -loglevel error -i ") + inpath +
                   (to_bmp ? " -pix_fmt bgr24 " : " ") + outpath + " 2>/dev/null");
    // Python Pillow fallback (script file avoids shell-quoting the code).
    {
        std::ofstream py(pypath);
        if (py) {
            py << "import sys\n"
                  "from PIL import Image\n"
                  "im = Image.open(sys.argv[1])\n"
                  "fmt = sys.argv[3].upper()\n"
                  "if fmt == 'BMP':\n"
                  "    im = im.convert('RGB')\n"
                  "im.save(sys.argv[2], fmt)\n";
        }
        cmds.push_back(std::string("python3 ") + pypath + " " + inpath + " " +
                       outpath + " " + to + " 2>/dev/null");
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
    if (options != nullptr) {
        gchar* dbg = g_variant_print(options, TRUE);
        LOG((CLOG_INFO "ei: capture activated, options: %s", dbg != nullptr ? dbg : "(none)"));
        g_free(dbg);
        g_variant_lookup(options, "cursor_position", "(dd)", &cx, &cy);
    }
    static_cast<EiScreen*>(data)->on_capture_activated(
        activation_id, static_cast<int>(cx), static_cast<int>(cy));
}

void ic_barriers_set_cb(GObject* source, GAsyncResult* res, gpointer)
{
    GError* err = nullptr;
    GList* failed = xdp_input_capture_session_set_pointer_barriers_finish(
        reinterpret_cast<XdpInputCaptureSession*>(source), res, &err);
    if (err != nullptr) {
        LOG((CLOG_WARN "ei: set pointer barriers error: %s", err->message));
        g_error_free(err);
    }
    LOG((CLOG_INFO "ei: pointer barriers applied (%u rejected)",
         failed != nullptr ? g_list_length(failed) : 0u));
    if (failed != nullptr) {
        g_list_free(failed);
    }
}

void ic_deactivated_cb(XdpInputCaptureSession*, guint, GVariant*, gpointer data)
{
    static_cast<EiScreen*>(data)->on_capture_deactivated();
}

void ic_zones_changed_cb(XdpInputCaptureSession*, GVariant*, gpointer data)
{
    static_cast<EiScreen*>(data)->on_capture_zones_changed();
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
    if (clip_watch_pid_ > 0) {
        // stop wl-paste --watch so the reader thread unblocks from fgets()
        kill(clip_watch_pid_, SIGTERM);
    }
    if (clip_thread_.joinable()) {
        clip_thread_.join();
    }
    if (clip_watch_pid_ > 0) {
        waitpid(clip_watch_pid_, nullptr, 0);   // reap wl-paste --watch
        clip_watch_pid_ = -1;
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
            xdp_input_capture_session_disable(reinterpret_cast<XdpInputCaptureSession*>(ic_session_));
            g_object_unref(ic_session_);
            ic_session_ = nullptr;
        }
        for (void* b : barriers_kept_) {
            g_object_unref(b);
        }
        barriers_kept_.clear();
        if (ei_receiver_ != nullptr) {
            ei_unref(ei_receiver_);
            ei_receiver_ = nullptr;
        }
        if (session_ != nullptr) {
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
    }
    XdpInputCaptureSession* ic = reinterpret_cast<XdpInputCaptureSession*>(session);

    g_signal_connect(ic, "activated",      G_CALLBACK(ic_activated_cb),      this);
    g_signal_connect(ic, "deactivated",    G_CALLBACK(ic_deactivated_cb),    this);
    g_signal_connect(ic, "zones-changed",  G_CALLBACK(ic_zones_changed_cb),  this);

    // read the screen layout (first zone) for our shape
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
    g_source_unref(rsrc);

    update_pointer_barriers();
    xdp_input_capture_session_enable(ic);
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
    if (zones != nullptr) {
        XdpInputCaptureZone* zone = static_cast<XdpInputCaptureZone*>(zones->data);
        guint w = 0, h = 0; gint zx = 0, zy = 0;
        g_object_get(zone, "width", &w, "height", &h, "x", &zx, "y", &zy, nullptr);
        if (w > 0 && h > 0) {
            x_ = zx; y_ = zy;
            w_ = static_cast<SInt32>(w);
            h_ = static_cast<SInt32>(h);
            LOG((CLOG_DEBUG "ei: capture zone %dx%d+%d+%d", w_, h_, x_, y_));
        }
    }
}

void
EiScreen::update_pointer_barriers()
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

    if (sides & kLeftMask)   add_barrier(x_,        y_,        x_,        y_ + h_);
    if (sides & kRightMask)  add_barrier(x_ + w_,   y_,        x_ + w_,   y_ + h_);
    if (sides & kTopMask)    add_barrier(x_,        y_,        x_ + w_,   y_);
    if (sides & kBottomMask) add_barrier(x_,        y_ + h_,   x_ + w_,   y_ + h_);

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
    }
}

void
EiScreen::on_capture_activated(unsigned int activation_id, int cursor_x, int cursor_y)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        activation_id_ = activation_id;
        capturing_ = true;
    }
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
}

void
EiScreen::on_capture_deactivated()
{
    std::lock_guard<std::mutex> lock(mutex_);
    capturing_ = false;
    LOG((CLOG_DEBUG "ei: capture deactivated"));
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
                ButtonID id = evdev_to_button_id(ei_event_button_get_button(e));
                bool press = ei_event_button_get_is_press(e);
                send_screen_event(press ? events_->forIPrimaryScreen().buttonDown()
                                        : events_->forIPrimaryScreen().buttonUp(),
                                  IPrimaryScreen::ButtonInfo::alloc(id, 0));
            }
            break;

        case EI_EVENT_SCROLL_DISCRETE:
            if (capturing_) {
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
                uint32_t keycode = ei_event_keyboard_get_key(e);
                bool press = ei_event_keyboard_get_key_is_press(e);

                // Feed the key into the live xkb_state, then read the effective
                // keysym + modifier mask back out. GNOME's InputCapture does not
                // emit KEYBOARD_MODIFIERS, so xkb_state (fed by this key stream)
                // is our source of truth for Shift level, Caps/Num lock and AltGr
                // -- this is what makes uppercase, Caps Lock and numpad digits
                // reach the client correctly.
                key_state_->update_xkb_key(keycode, press);
                KeyModifierMask mask = key_state_->current_barrier_mask();

                // Fallback for the unlikely case the keymap failed to compile and
                // no xkb_state exists: track held modifiers by keycode.
                KeyModifierMask modbit = modifier_bit_for_keycode(keycode);
                if (modbit != 0) {
                    if (press) current_mask_ |= modbit;
                    else       current_mask_ &= ~modbit;
                }
                if (mask == 0) {
                    mask = current_mask_;
                }

                KeyID id = key_state_->key_id_for_keycode(keycode);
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
    // Control returned to this (server) screen: release the portal capture on
    // the glib worker thread (all libportal calls must run there).
    if (is_primary_ && glib_ctx_ != nullptr) {
        g_main_context_invoke(glib_ctx_, release_capture_idle_cb, this);
    }
}

void
EiScreen::glib_release_capture()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (ic_session_ != nullptr && capturing_) {
        xdp_input_capture_session_release(
            reinterpret_cast<XdpInputCaptureSession*>(ic_session_), activation_id_);
        capturing_ = false;
    }
}

bool
EiScreen::leave()
{
    // Going to a secondary screen. For the client this stops nothing; for the
    // server the portal capture is already active from the barrier hit.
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
    // wl-paste serves each MIME type independently, so we can populate every
    // format Barrier understands (text, HTML and image) from the local
    // clipboard in one pass.
    std::string types = wl_list_types();
    clipboard->open(0);
    clipboard->empty();

    // image: image/bmp is used directly; image/png (e.g. screenshots) is
    // converted to a BMP DIB.
    {
        std::string dib = clipboard_image_as_dib(types);
        if (!dib.empty()) {
            clipboard->add(IClipboard::kBitmap, dib);
        }
    }

    if (types_have(types, "text/html")) {
        std::string html = wl_paste_type("text/html");
        if (!html.empty()) {
            clipboard->add(IClipboard::kHTML, html);
        }
    }

    // plain text (only when actually offered, so HTML-only content does not
    // leak markup into the text format).
    if (types_have(types, "text/plain") || types.empty()) {
        std::string text = wl_paste(false);
        if (!text.empty()) {
            clipboard->add(IClipboard::kText, text);
        }
    }

    clipboard->close();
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
bool   EiScreen::isAnyMouseButtonDown(UInt32&) const { return false; }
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

    // wl-copy can only advertise a single payload per invocation, so pick the
    // richest representation available: image > HTML > text. The change-
    // detection thread uses the same priority, so the signature we record below
    // matches what it will read back (breaking the echo loop for every format).
    std::string kind = "text";
    std::string payload;
    const char* mime = nullptr;   // nullptr => plain text via wl_copy()

    if (clipboard != nullptr && clipboard->open(0)) {
        if (clipboard->has(IClipboard::kBitmap)) {
            std::string bmp = dib_to_bmp(clipboard->get(IClipboard::kBitmap));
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
            clipboard->has(IClipboard::kHTML)) {
            payload = clipboard->get(IClipboard::kHTML);
            mime = "text/html";
            kind = "html";
        }
        if (mime == nullptr && kind == "text" &&
            clipboard->has(IClipboard::kText)) {
            payload = clipboard->get(IClipboard::kText);
        }
        clipboard->close();
    }

    {
        // Remember what we pushed so the change watcher doesn't echo it back as
        // a local change (which would loop it back to the client).
        std::lock_guard<std::mutex> lock(clip_mutex_);
        std::string sig = clip_sig(kind.c_str(), payload);
        clip_last_set_ = sig;
        clip_last_seen_ = sig;
    }
    LOG((CLOG_INFO "ei: set local clipboard from remote (%s, %zu bytes)",
         kind.c_str(), payload.size()));
    if (mime == nullptr) {
        wl_copy(false, payload);   // plain text (also clears when empty)
    } else {
        wl_copy_type(mime, payload);
    }
    return true;
}

void EiScreen::checkClipboards() {}
void EiScreen::openScreensaver(bool) {}
void EiScreen::closeScreensaver() {}
void EiScreen::screensaver(bool) {}
void EiScreen::resetOptions() {}
void EiScreen::setOptions(const OptionsList&) {}
void EiScreen::setSequenceNumber(UInt32 seqNum) { seq_num_ = seqNum; }

void
EiScreen::sendClipboardEvent(Event::Type type, ClipboardID id)
{
    IScreen::ClipboardInfo* info =
        static_cast<IScreen::ClipboardInfo*>(malloc(sizeof(IScreen::ClipboardInfo)));
    if (info == nullptr) {
        return;
    }
    info->m_id = id;
    info->m_sequenceNumber = seq_num_;
    send_screen_event(type, info);
}

void
EiScreen::clipboard_poll_func()
{
    // Use `wl-paste --watch` (one long-lived process that emits a line only
    // when the CLIPBOARD selection changes) instead of polling, so we don't
    // spawn a wl-paste process on a timer (which flickers clipboard-access
    // indicators in the UI).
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
    char line[64];
    while (clip_running_.load() && f != nullptr && fgets(line, sizeof(line), f) != nullptr) {
        // The clipboard changed. Signature the richest representation we can
        // actually forward (same image > HTML > text priority as setClipboard)
        // so genuine local changes are detected while our own writes are not
        // echoed back to the client.
        std::string types = wl_list_types();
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
        std::string sig = clip_sig(kind.c_str(), payload);
        bool changed = false;
        {
            std::lock_guard<std::mutex> lock(clip_mutex_);
            if (sig != clip_last_seen_) {
                clip_last_seen_ = sig;
                if (sig != clip_last_set_ && !payload.empty()) {
                    changed = true;
                }
            }
        }
        if (changed) {
            sendClipboardEvent(events_->forClipboard().clipboardGrabbed(),
                               kClipboardClipboard);
        }
    }
    if (f != nullptr) {
        fclose(f);
    }
}
bool EiScreen::isPrimary() const { return is_primary_; }

void EiScreen::handleSystemEvent(const Event&, void*) {}
void EiScreen::updateButtons() {}
IKeyState* EiScreen::getKeyState() const { return key_state_; }
