/*
 * barrier -- mouse and keyboard sharing utility
 * Copyright (C) 2026 Debauchee Open Source Group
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

#include "platform/PortalInputCapture.h"

namespace {

struct Rect {
    double              x, y, w, h;
};

} // namespace

#ifdef HAVE_PORTAL_CAPTURE

// these come first because Xlib.h defines macros with names like None, Bool
// and Status
#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <glib-unix.h>
#include <libei.h>
#include <xkbcommon/xkbcommon.h>

#include "platform/XWindowsUtil.h"
#include "barrier/IKeyState.h"
#include "barrier/IPrimaryScreen.h"
#include "barrier/protocol_types.h"
#include "common/DataDirectories.h"
#include "mt/Thread.h"
#include "base/IEventQueue.h"
#include "base/Log.h"

#include <linux/input-event-codes.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace {

const char* const   kPortalName     = "org.freedesktop.portal.Desktop";
const char* const   kPortalPath     = "/org/freedesktop/portal/desktop";
const char* const   kCaptureIface   = "org.freedesktop.portal.InputCapture";
const char* const   kRequestIface   = "org.freedesktop.portal.Request";
const char* const   kSessionIface   = "org.freedesktop.portal.Session";

// what we ask the portal for
const guint32       kCapKeyboard    = 1;
const guint32       kCapPointer     = 2;

// ask the portal to remember the permission until the user revokes it
const guint32       kPersistForever = 2;

// answers to a portal request
const guint32       kResponseOk        = 0;
const guint32       kResponseCancelled = 1;
const guint32       kResponseFailed    = 2;

// all of these are in milliseconds
const int           kCallTimeout    = 5000;
const guint         kArmDelay       = 50;
const guint         kZonesDelay     = 300;
const guint         kEnableDelay    = 150;
const guint         kReopenDelay    = 5000;

// how long we hold on to the input while waiting for startForwarding().  the
// user's keyboard and mouse do nothing during that time.
const guint         kAnswerTimeout  = 400;

// how long the desktop can send us input without saying why
const guint         kStrayTimeout   = 1000;

// one click of a mouse wheel is 120 for us and 15 pixels for libinput
const double        kWheelPerPixel  = 120.0 / 15.0;

// xkb key codes, like those of X11, are off by this much from the kernel's
const guint32       kKeyCodeOffset  = 8;

struct Edge {
    guint32         id;
    EDirection      side;
    int             x1, y1, x2, y2;
};

typedef std::function<void()> Job;
typedef std::function<void(guint32 response, GVariant* results)> ResponseJob;

gboolean
runJob(gpointer job)
{
    (*static_cast<Job*>(job))();
    return G_SOURCE_REMOVE;
}

void
deleteJob(gpointer job)
{
    delete static_cast<Job*>(job);
}

void
addOption(GVariantBuilder* options, const char* name, GVariant* value)
{
    g_variant_builder_add(options, "{sv}", name, value);
}

double
clamp(double value, double low, double high)
{
    return std::max(low, std::min(value, high));
}

//! Removes and returns the whole part of \p value
SInt32
takeWhole(double& value)
{
    const SInt32 whole = static_cast<SInt32>(value);
    value -= whole;
    return whole;
}

} // namespace

//
// PortalInputCapture::Worker
//

// talks to the desktop on a thread of its own.  the methods in the first
// group are for other threads, everything else belongs to our thread.
class PortalInputCapture::Worker {
public:
    Worker(IEventQueue* events, void* eventTarget);
    ~Worker();

    void                arm(UInt32 sides, const Rect& shape);
    void                disarm();
    bool                startForwarding();
    void                release(SInt32 x, SInt32 y);
    bool                isCapturing() const { return m_isCapturing; }

private:
    struct Request {
        Worker*         m_worker;
        guint           m_subscription;
        ResponseJob     m_done;
    };

    void                run();
    void                post(const Job&);
    void                startTimer(GSource*& timer, guint delay, const Job&);
    void                stopTimer(GSource*& timer);

    // talking to the portal
    bool                connectToBus();
    GVariant*           call(const char* path, const char* iface,
                            const char* method, GVariant* args,
                            const GVariantType* replyType, GError** error);
    void                callAndForget(const char* path, const char* iface,
                            const char* method, GVariant* args);
    void                request(const char* method, const std::string& token,
                            GVariant* args, const ResponseJob&);
    void                forgetRequest(Request*);
    std::string         newToken();
    guint32             getPortalVersion();
    GVariant*           newSessionArgs(GVariantBuilder* options);

    static void         handleCallDone(GObject*, GAsyncResult*, gpointer);
    static void         handleResponse(GDBusConnection*, const gchar*,
                            const gchar*, const gchar*, const gchar*,
                            GVariant*, gpointer);
    static void         handleSignal(GDBusConnection*, const gchar*,
                            const gchar*, const gchar*, const gchar*,
                            GVariant*, gpointer);
    static void         handleClosed(GDBusConnection*, const gchar*,
                            const gchar*, const gchar*, const gchar*,
                            GVariant*, gpointer);
    static void         deleteRequest(gpointer);

    // the capture session
    void                scheduleUpdate(guint delay);
    void                update();
    void                finishUpdate();
    void                openSession();
    void                adoptSession(GVariant* results);
    void                startSession();
    void                connectToEis();
    void                getZones();
    void                setBarriers();
    void                enableBarriers();
    void                closeSession();
    void                fail(const char* why);
    void                lose(const char* why);

    std::string         readRestoreToken() const;
    void                writeRestoreToken(const char*) const;

    // capturing
    void                onActivated(GVariant* options);
    void                onDeactivated(GVariant* options);
    void                onDisabled();
    void                releaseAt(double x, double y);
    void                releaseAtEdge();
    void                abandonCapture();
    void                clearCapture();

    // captured input
    static gboolean     handleEisReadable(gint, GIOCondition, gpointer);
    static void         handleEisLog(struct ei*, enum ei_log_priority,
                            const char*, struct ei_log_context*);
    void                readEis();
    void                onEisEvent(struct ei_event*);
    void                loadKeymap(struct ei_device*);
    void                resetKeys();
    KeyModifierMask     getModifiers() const;
    void                onMotion(double dx, double dy);
    void                onScroll(double dx, double dy);
    void                onButton(guint32 code, bool press);
    void                onKey(guint32 code, bool press);
    void                send(Event::Type, void* data);

private:
    typedef std::map<guint32, KeyID> KeyMap;

    IEventQueue*        m_events;
    void*               m_eventTarget;
    std::string         m_tokenPath;

    GMainContext*       m_context;
    GMainLoop*          m_loop;
    Thread*             m_thread;

    // the only thing that both threads use directly
    std::atomic<bool>   m_isCapturing;

    // what we've been asked to do
    UInt32              m_sides;
    Rect                m_shape;

    GDBusConnection*    m_bus;
    std::string         m_sender;
    UInt32              m_tokenCount;
    std::set<Request*>  m_requests;

    // m_busy is true while we wait for the portal.  m_refused is true if the
    // user said no, or if asking again won't help.
    std::string         m_session;
    guint               m_captureSignals;
    guint               m_closedSignal;
    bool                m_busy;
    bool                m_updateAgain;
    bool                m_refused;
    GSource*            m_updateTimer;

    // the edges that the desktop is watching
    bool                m_zonesChanged;
    std::vector<Rect>   m_zones;
    Rect                m_area;
    guint32             m_zoneSet;
    UInt32              m_armedSides;
    std::vector<Edge>   m_edges;
    bool                m_enabled;
    GSource*            m_enableTimer;

    // the current capture.  m_forwarding is only true if m_captured is.
    bool                m_captured;
    bool                m_forwarding;
    guint32             m_activation;
    guint32             m_emulating;
    double              m_xCapture, m_yCapture;
    GSource*            m_answerTimer;
    GSource*            m_strayTimer;

    struct ei*          m_ei;
    GSource*            m_eiSource;

    // m_heldKeys are down on the keyboard.  the other two are the keys and
    // buttons that we've reported as pressed but not as released.
    struct xkb_context* m_xkb;
    struct xkb_keymap*  m_xkbKeymap;
    struct xkb_state*   m_xkbState;
    std::set<guint32>   m_heldKeys;
    KeyMap              m_sentKeys;
    std::set<ButtonID>  m_sentButtons;

    // parts of a pixel, or of a wheel unit, that we haven't reported yet
    double              m_xMotion, m_yMotion;
    double              m_xWheel, m_yWheel;
};

PortalInputCapture::Worker::Worker(IEventQueue* events, void* eventTarget) :
    m_events(events),
    m_eventTarget(eventTarget),
    m_tokenPath((barrier::DataDirectories::profile() /
                    "input-capture-token").u8string()),
    m_context(g_main_context_new()),
    m_loop(g_main_loop_new(m_context, FALSE)),
    m_thread(NULL),
    m_isCapturing(false),
    m_sides(0),
    m_shape(),
    m_bus(NULL),
    m_tokenCount(0),
    m_captureSignals(0),
    m_closedSignal(0),
    m_busy(false),
    m_updateAgain(false),
    m_refused(false),
    m_updateTimer(NULL),
    m_zonesChanged(false),
    m_area(),
    m_zoneSet(0),
    m_armedSides(0),
    m_enabled(false),
    m_enableTimer(NULL),
    m_captured(false),
    m_forwarding(false),
    m_activation(0),
    m_emulating(0),
    m_xCapture(0.0), m_yCapture(0.0),
    m_answerTimer(NULL),
    m_strayTimer(NULL),
    m_ei(NULL),
    m_eiSource(NULL),
    m_xkb(xkb_context_new(XKB_CONTEXT_NO_FLAGS)),
    m_xkbKeymap(NULL),
    m_xkbState(NULL),
    m_xMotion(0.0), m_yMotion(0.0),
    m_xWheel(0.0), m_yWheel(0.0)
{
    m_thread = new Thread([this]() { run(); });
}

PortalInputCapture::Worker::~Worker()
{
    // the loop might not be running yet so let it quit itself
    post([this]() { g_main_loop_quit(m_loop); });
    m_thread->wait();
    delete m_thread;

    xkb_state_unref(m_xkbState);
    xkb_keymap_unref(m_xkbKeymap);
    xkb_context_unref(m_xkb);
    g_main_loop_unref(m_loop);
    g_main_context_unref(m_context);
}

void
PortalInputCapture::Worker::arm(UInt32 sides, const Rect& shape)
{
    post([this, sides, shape]() {
        m_sides = sides;
        m_shape = shape;
        scheduleUpdate(kArmDelay);
    });
}

void
PortalInputCapture::Worker::disarm()
{
    post([this]() {
        m_sides = 0;
        if (m_captured) {
            releaseAtEdge();
        }
        scheduleUpdate(kArmDelay);
    });
}

bool
PortalInputCapture::Worker::startForwarding()
{
    if (!m_isCapturing) {
        return false;
    }
    post([this]() {
        // we may have given up waiting for this
        if (m_captured && !m_forwarding) {
            LOG((CLOG_INFO "capturing local keyboard and mouse"));
            m_forwarding = true;
            m_xMotion = m_yMotion = 0.0;
            m_xWheel  = m_yWheel  = 0.0;
            stopTimer(m_answerTimer);
        }
    });
    return true;
}

void
PortalInputCapture::Worker::release(SInt32 x, SInt32 y)
{
    if (!m_isCapturing) {
        return;
    }
    post([this, x, y]() {
        if (m_captured && m_shape.w > 0.0 && m_shape.h > 0.0) {
            releaseAt(m_area.x + (x - m_shape.x) * m_area.w / m_shape.w,
                    m_area.y + (y - m_shape.y) * m_area.h / m_shape.h);
        }
    });
}

void
PortalInputCapture::Worker::run()
{
    // makes the replies and signals that we ask for arrive on this thread
    g_main_context_push_thread_default(m_context);
    g_main_loop_run(m_loop);

    closeSession();
    stopTimer(m_updateTimer);
    if (m_bus != NULL) {
        g_object_unref(m_bus);
        m_bus = NULL;
    }

    // let glib free what it still holds for us
    while (g_main_context_iteration(m_context, FALSE)) {
        // do nothing
    }
    g_main_context_pop_thread_default(m_context);
}

void
PortalInputCapture::Worker::post(const Job& job)
{
    GSource* source = g_idle_source_new();
    g_source_set_priority(source, G_PRIORITY_DEFAULT);
    g_source_set_callback(source, &runJob, new Job(job), &deleteJob);
    g_source_attach(source, m_context);
    g_source_unref(source);
}

void
PortalInputCapture::Worker::startTimer(GSource*& timer, guint delay,
                const Job& job)
{
    stopTimer(timer);

    // forget the timer before running the job because that may start it again
    GSource** slot = &timer;
    Job oneShot = [this, slot, job]() {
        stopTimer(*slot);
        job();
    };

    timer = g_timeout_source_new(delay);
    g_source_set_callback(timer, &runJob, new Job(oneShot), &deleteJob);
    g_source_attach(timer, m_context);
}

void
PortalInputCapture::Worker::stopTimer(GSource*& timer)
{
    if (timer != NULL) {
        GSource* const stopped = timer;
        timer = NULL;
        g_source_destroy(stopped);
        g_source_unref(stopped);
    }
}

bool
PortalInputCapture::Worker::connectToBus()
{
    if (m_bus != NULL && !g_dbus_connection_is_closed(m_bus)) {
        return true;
    }
    if (m_bus != NULL) {
        g_object_unref(m_bus);
        m_bus = NULL;
    }

    g_autoptr(GError) error = NULL;
    m_bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &error);
    if (m_bus == NULL) {
        LOG((CLOG_WARN "can't connect to the session bus: %s", error->message));
        return false;
    }

    // glib kills the process otherwise
    g_dbus_connection_set_exit_on_close(m_bus, FALSE);

    // the portal uses this in object paths.  skip the leading colon.
    m_sender = g_dbus_connection_get_unique_name(m_bus) + 1;
    std::replace(m_sender.begin(), m_sender.end(), '.', '_');
    return true;
}

GVariant*
PortalInputCapture::Worker::call(const char* path, const char* iface,
                const char* method, GVariant* args,
                const GVariantType* replyType, GError** error)
{
    return g_dbus_connection_call_sync(m_bus, kPortalName, path, iface, method,
                            args, replyType, G_DBUS_CALL_FLAGS_NONE,
                            kCallTimeout, NULL, error);
}

void
PortalInputCapture::Worker::callAndForget(const char* path, const char* iface,
                const char* method, GVariant* args)
{
    // method is always a string literal so the callback can use it
    g_dbus_connection_call(m_bus, kPortalName, path, iface, method, args,
                            NULL, G_DBUS_CALL_FLAGS_NONE, kCallTimeout, NULL,
                            &Worker::handleCallDone,
                            const_cast<char*>(method));
}

void
PortalInputCapture::Worker::handleCallDone(GObject* source,
                GAsyncResult* result, gpointer method)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(
                            G_DBUS_CONNECTION(source), result, &error);
    if (reply == NULL) {
        LOG((CLOG_DEBUG "input capture: %s failed: %s", static_cast<const char*>(method), error->message));
    }
}

void
PortalInputCapture::Worker::request(const char* method,
                const std::string& token, GVariant* args,
                const ResponseJob& done)
{
    // the answer comes as a signal from an object whose path we can work out.
    // subscribe before asking or we could miss it.
    const std::string path = std::string(kPortalPath) + "/request/" +
                            m_sender + "/" + token;
    Request* request  = new Request();
    request->m_worker = this;
    request->m_done   = done;
    request->m_subscription = g_dbus_connection_signal_subscribe(m_bus,
                            kPortalName, kRequestIface, "Response",
                            path.c_str(), NULL, G_DBUS_SIGNAL_FLAGS_NONE,
                            &Worker::handleResponse, request,
                            &Worker::deleteRequest);
    m_requests.insert(request);

    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = call(kPortalPath, kCaptureIface, method, args,
                            NULL, &error);
    if (reply == NULL) {
        LOG((CLOG_DEBUG "input capture: %s failed: %s", method, error->message));
        forgetRequest(request);
        done(kResponseFailed, NULL);
    }
}

void
PortalInputCapture::Worker::forgetRequest(Request* request)
{
    // glib deletes the request once it's done with it
    m_requests.erase(request);
    g_dbus_connection_signal_unsubscribe(m_bus, request->m_subscription);
}

void
PortalInputCapture::Worker::deleteRequest(gpointer request)
{
    delete static_cast<Request*>(request);
}

void
PortalInputCapture::Worker::handleResponse(GDBusConnection*, const gchar*,
                const gchar*, const gchar*, const gchar*,
                GVariant* args, gpointer data)
{
    if (!g_variant_is_of_type(args, G_VARIANT_TYPE("(ua{sv})"))) {
        return;
    }

    Request* const request = static_cast<Request*>(data);
    const ResponseJob done = request->m_done;
    request->m_worker->forgetRequest(request);

    guint32 response = kResponseFailed;
    g_autoptr(GVariant) results = NULL;
    g_variant_get(args, "(u@a{sv})", &response, &results);
    done(response, results);
}

std::string
PortalInputCapture::Worker::newToken()
{
    return "barrier_" + std::to_string(getpid()) + "_" +
                            std::to_string(++m_tokenCount);
}

guint32
PortalInputCapture::Worker::getPortalVersion()
{
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = call(kPortalPath,
                            "org.freedesktop.DBus.Properties", "Get",
                            g_variant_new("(ss)", kCaptureIface, "version"),
                            G_VARIANT_TYPE("(v)"), &error);
    if (reply == NULL) {
        LOG((CLOG_DEBUG "input capture: can't get the version: %s", error->message));
        return 0;
    }

    g_autoptr(GVariant) version = NULL;
    g_variant_get(reply, "(v)", &version);
    if (!g_variant_is_of_type(version, G_VARIANT_TYPE_UINT32)) {
        return 0;
    }
    return g_variant_get_uint32(version);
}

GVariant*
PortalInputCapture::Worker::newSessionArgs(GVariantBuilder* options)
{
    return g_variant_new("(oa{sv})", m_session.c_str(), options);
}

void
PortalInputCapture::Worker::scheduleUpdate(guint delay)
{
    startTimer(m_updateTimer, delay, [this]() { update(); });
}

// makes the desktop watch the edges in m_sides, in as many steps as it takes
void
PortalInputCapture::Worker::update()
{
    if (m_busy) {
        m_updateAgain = true;
        return;
    }
    if (m_session.empty()) {
        if (m_sides != 0 && !m_refused) {
            openSession();
        }
        return;
    }
    if (m_sides == m_armedSides && (!m_zonesChanged || m_sides == 0)) {
        return;
    }
    getZones();
}

void
PortalInputCapture::Worker::finishUpdate()
{
    // see if there's more to do
    m_busy        = false;
    m_updateAgain = false;
    scheduleUpdate(0);
}

void
PortalInputCapture::Worker::openSession()
{
    if (!connectToBus()) {
        return;
    }
    m_busy = true;

    const guint32 version = getPortalVersion();
    if (version == 0) {
        m_refused = true;
        fail("this desktop doesn't have the InputCapture portal");
        return;
    }

    const std::string sessionToken = newToken();
    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    addOption(&options, "session_handle_token",
                            g_variant_new_string(sessionToken.c_str()));

    if (version >= 2) {
        g_autoptr(GError) error = NULL;
        g_autoptr(GVariant) reply = call(kPortalPath, kCaptureIface,
                            "CreateSession2",
                            g_variant_new("(a{sv})", &options),
                            G_VARIANT_TYPE("(a{sv})"), &error);
        if (reply == NULL) {
            fail(error->message);
            return;
        }
        g_autoptr(GVariant) results = g_variant_get_child_value(reply, 0);
        adoptSession(results);
        if (m_session.empty()) {
            fail("the portal didn't create a session");
            return;
        }
        startSession();
        return;
    }

    // the first version creates and starts the session in one step and can't
    // remember that the user allowed it
    LOG((CLOG_NOTE "asking for permission to capture this computer's keyboard and mouse"));
    const std::string token = newToken();
    addOption(&options, "handle_token", g_variant_new_string(token.c_str()));
    addOption(&options, "capabilities",
                            g_variant_new_uint32(kCapKeyboard | kCapPointer));
    request("CreateSession", token, g_variant_new("(sa{sv})", "", &options),
                            [this](guint32 response, GVariant* results) {
        if (response == kResponseCancelled) {
            m_refused = true;
            fail("permission denied.  restart barrier to be asked again.");
            return;
        }
        if (response == kResponseOk) {
            adoptSession(results);
        }
        if (m_session.empty()) {
            fail("the portal didn't create a session");
            return;
        }
        connectToEis();
    });
}

void
PortalInputCapture::Worker::adoptSession(GVariant* results)
{
    // this is a string or an object path depending on the portal's version
    g_autoptr(GVariant) handle = g_variant_lookup_value(results,
                            "session_handle", NULL);
    if (handle == NULL ||
        (!g_variant_is_of_type(handle, G_VARIANT_TYPE_STRING) &&
        !g_variant_is_of_type(handle, G_VARIANT_TYPE_OBJECT_PATH))) {
        return;
    }
    const char* path = g_variant_get_string(handle, NULL);
    if (!g_variant_is_object_path(path)) {
        return;
    }
    m_session = path;

    m_captureSignals = g_dbus_connection_signal_subscribe(m_bus, kPortalName,
                            kCaptureIface, NULL, kPortalPath, NULL,
                            G_DBUS_SIGNAL_FLAGS_NONE,
                            &Worker::handleSignal, this, NULL);
    m_closedSignal = g_dbus_connection_signal_subscribe(m_bus, kPortalName,
                            kSessionIface, "Closed", m_session.c_str(), NULL,
                            G_DBUS_SIGNAL_FLAGS_NONE,
                            &Worker::handleClosed, this, NULL);
}

void
PortalInputCapture::Worker::startSession()
{
    LOG((CLOG_NOTE "asking for permission to capture this computer's keyboard and mouse"));

    const std::string token   = newToken();
    const std::string restore = readRestoreToken();

    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    addOption(&options, "handle_token", g_variant_new_string(token.c_str()));
    addOption(&options, "capabilities",
                            g_variant_new_uint32(kCapKeyboard | kCapPointer));
    addOption(&options, "persist_mode", g_variant_new_uint32(kPersistForever));
    if (!restore.empty()) {
        addOption(&options, "restore_token",
                            g_variant_new_string(restore.c_str()));
    }

    request("Start", token,
                            g_variant_new("(osa{sv})", m_session.c_str(), "", &options),
                            [this](guint32 response, GVariant* results) {
        if (response == kResponseCancelled) {
            m_refused = true;
            fail("permission denied.  restart barrier to be asked again.");
            return;
        }
        if (response != kResponseOk) {
            fail("the portal didn't start the session");
            return;
        }

        // each token only works once so replace the one that we just used
        const gchar* nextRestore = NULL;
        g_variant_lookup(results, "restore_token", "&s", &nextRestore);
        writeRestoreToken(nextRestore);

        connectToEis();
    });
}

void
PortalInputCapture::Worker::connectToEis()
{
    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);

    g_autoptr(GError) error     = NULL;
    g_autoptr(GUnixFDList) list = NULL;
    g_autoptr(GVariant) reply   = g_dbus_connection_call_with_unix_fd_list_sync(
                            m_bus, kPortalName, kPortalPath, kCaptureIface,
                            "ConnectToEIS", newSessionArgs(&options),
                            G_VARIANT_TYPE("(h)"), G_DBUS_CALL_FLAGS_NONE,
                            kCallTimeout, NULL, &list, NULL, &error);
    if (reply == NULL) {
        fail(error->message);
        return;
    }

    gint32 index = -1;
    g_variant_get(reply, "(h)", &index);
    const int fd = (list != NULL && index >= 0 &&
                            index < g_unix_fd_list_get_length(list)) ?
                            g_unix_fd_list_get(list, index, NULL) : -1;
    if (fd == -1) {
        fail("the desktop didn't give us a connection for its input");
        return;
    }

    // libei closes the file descriptor
    m_ei = ei_new_receiver(this);
    ei_log_set_handler(m_ei, &Worker::handleEisLog);
    ei_configure_name(m_ei, "Barrier");
    if (ei_setup_backend_fd(m_ei, fd) != 0) {
        fail("can't use the connection for the desktop's input");
        return;
    }

    m_eiSource = g_unix_fd_source_new(ei_get_fd(m_ei),
                            static_cast<GIOCondition>(
                                G_IO_IN | G_IO_HUP | G_IO_ERR));
    g_source_set_callback(m_eiSource,
                            G_SOURCE_FUNC(&Worker::handleEisReadable), this, NULL);
    g_source_attach(m_eiSource, m_context);

    m_zonesChanged = true;
    finishUpdate();
}

void
PortalInputCapture::Worker::getZones()
{
    m_busy         = true;
    m_zonesChanged = false;

    const std::string token = newToken();
    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    addOption(&options, "handle_token", g_variant_new_string(token.c_str()));

    request("GetZones", token, newSessionArgs(&options),
                            [this](guint32 response, GVariant* results) {
        g_autoptr(GVariant) zones = NULL;
        if (response == kResponseOk) {
            zones = g_variant_lookup_value(results, "zones",
                            G_VARIANT_TYPE("a(uuii)"));
        }
        if (zones == NULL ||
            !g_variant_lookup(results, "zone_set", "u", &m_zoneSet)) {
            fail("the portal didn't describe the screen");
            return;
        }

        // a zone is a monitor.  m_area is the smallest rectangle around them.
        m_zones.clear();
        double right = 0.0, bottom = 0.0;
        guint32 w, h;
        gint32 x, y;
        GVariantIter i;
        g_variant_iter_init(&i, zones);
        while (g_variant_iter_next(&i, "(uuii)", &w, &h, &x, &y)) {
            const Rect zone = { static_cast<double>(x), static_cast<double>(y),
                            static_cast<double>(w), static_cast<double>(h) };
            LOG((CLOG_DEBUG "input capture: monitor at %d,%d %ux%u", x, y, w, h));
            if (m_zones.empty()) {
                m_area = zone;
                right  = zone.x + zone.w;
                bottom = zone.y + zone.h;
            }
            else {
                m_area.x = std::min(m_area.x, zone.x);
                m_area.y = std::min(m_area.y, zone.y);
                right    = std::max(right,  zone.x + zone.w);
                bottom   = std::max(bottom, zone.y + zone.h);
            }
            m_zones.push_back(zone);
        }
        m_area.w = right  - m_area.x;
        m_area.h = bottom - m_area.y;

        setBarriers();
    });
}

void
PortalInputCapture::Worker::setBarriers()
{
    // watch the monitors' edges that are also edges of the whole screen
    m_edges.clear();
    for (size_t i = 0; i < m_zones.size(); ++i) {
        const Rect& zone = m_zones[i];
        const int x0 = static_cast<int>(zone.x);
        const int y0 = static_cast<int>(zone.y);
        const int x1 = static_cast<int>(zone.x + zone.w);
        const int y1 = static_cast<int>(zone.y + zone.h);
        const guint32 id = static_cast<guint32>(4 * i + 1);
        if ((m_sides & kLeftMask) != 0 && zone.x == m_area.x) {
            const Edge edge = { id, kLeft, x0, y0, x0, y1 - 1 };
            m_edges.push_back(edge);
        }
        if ((m_sides & kRightMask) != 0 &&
            zone.x + zone.w == m_area.x + m_area.w) {
            const Edge edge = { id + 1, kRight, x1, y0, x1, y1 - 1 };
            m_edges.push_back(edge);
        }
        if ((m_sides & kTopMask) != 0 && zone.y == m_area.y) {
            const Edge edge = { id + 2, kTop, x0, y0, x1 - 1, y0 };
            m_edges.push_back(edge);
        }
        if ((m_sides & kBottomMask) != 0 &&
            zone.y + zone.h == m_area.y + m_area.h) {
            const Edge edge = { id + 3, kBottom, x0, y1, x1 - 1, y1 };
            m_edges.push_back(edge);
        }
    }

    // an empty list makes the desktop stop watching.  the portal also has a
    // Disable call but in Plasma 6.8 that does the same as Enable.
    GVariantBuilder barriers;
    g_variant_builder_init(&barriers, G_VARIANT_TYPE("aa{sv}"));
    for (const Edge& edge : m_edges) {
        g_variant_builder_open(&barriers, G_VARIANT_TYPE_VARDICT);
        addOption(&barriers, "barrier_id", g_variant_new_uint32(edge.id));
        addOption(&barriers, "position", g_variant_new("(iiii)",
                            edge.x1, edge.y1, edge.x2, edge.y2));
        g_variant_builder_close(&barriers);
    }

    const std::string token = newToken();
    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    addOption(&options, "handle_token", g_variant_new_string(token.c_str()));

    // this also ends any capture and disables the session
    const UInt32 sides    = m_sides;
    const bool wasEnabled = m_enabled;
    m_enabled = false;
    stopTimer(m_enableTimer);
    abandonCapture();

    request("SetPointerBarriers", token,
                            g_variant_new("(oa{sv}aa{sv}u)", m_session.c_str(),
                                &options, &barriers, m_zoneSet),
                            [this, sides, wasEnabled](guint32 response, GVariant* results) {
        if (response != kResponseOk) {
            // the monitors may have changed since we asked for them
            if (m_zonesChanged) {
                finishUpdate();
            }
            else {
                fail("the portal didn't accept the screen's edges");
            }
            return;
        }
        m_armedSides = sides;

        g_autoptr(GVariant) failed = g_variant_lookup_value(results,
                            "failed_barriers", G_VARIANT_TYPE("au"));
        if (failed != NULL && g_variant_n_children(failed) != 0) {
            LOG((CLOG_WARN "the desktop can't watch %d of the %d screen edges that lead to other screens", static_cast<int>(g_variant_n_children(failed)), static_cast<int>(m_edges.size())));
        }

        if (!m_edges.empty()) {
            if (wasEnabled) {
                // the portal is about to tell itself, and us, that the session
                // is now disabled.  if we enable it before that then it'll
                // ignore the desktop when that starts capturing.
                startTimer(m_enableTimer, kEnableDelay,
                            [this]() { enableBarriers(); });
            }
            else {
                enableBarriers();
            }
        }
        finishUpdate();
    });
}

void
PortalInputCapture::Worker::enableBarriers()
{
    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    callAndForget(kPortalPath, kCaptureIface, "Enable", newSessionArgs(&options));
    m_enabled = true;
    LOG((CLOG_NOTE "this screen's keyboard and mouse can control other screens"));
}

void
PortalInputCapture::Worker::closeSession()
{
    abandonCapture();
    stopTimer(m_enableTimer);
    stopTimer(m_strayTimer);

    while (!m_requests.empty()) {
        forgetRequest(*m_requests.begin());
    }

    if (m_eiSource != NULL) {
        g_source_destroy(m_eiSource);
        g_source_unref(m_eiSource);
        m_eiSource = NULL;
    }
    if (m_ei != NULL) {
        ei_unref(m_ei);
        m_ei = NULL;
    }

    if (!m_session.empty()) {
        g_dbus_connection_signal_unsubscribe(m_bus, m_captureSignals);
        g_dbus_connection_signal_unsubscribe(m_bus, m_closedSignal);
        callAndForget(m_session.c_str(), kSessionIface, "Close", NULL);
        m_session.clear();
    }

    // the next session counts its captures from the start again
    m_activation   = 0;
    m_emulating    = 0;
    m_enabled      = false;
    m_armedSides   = 0;
    m_zonesChanged = false;
    m_edges.clear();
}

void
PortalInputCapture::Worker::fail(const char* why)
{
    LOG((CLOG_WARN "this screen's keyboard and mouse can't control other screens: %s", why));
    closeSession();
    m_busy = false;

    // only try again if somebody asked for something else meanwhile
    if (m_updateAgain) {
        m_updateAgain = false;
        scheduleUpdate(kReopenDelay);
    }
}

void
PortalInputCapture::Worker::lose(const char* why)
{
    LOG((CLOG_WARN "input capture stopped: %s", why));
    closeSession();
    m_busy        = false;
    m_updateAgain = false;
    scheduleUpdate(kReopenDelay);
}

std::string
PortalInputCapture::Worker::readRestoreToken() const
{
    g_autofree gchar* token = NULL;
    if (!g_file_get_contents(m_tokenPath.c_str(), &token, NULL, NULL)) {
        return "";
    }
    return g_strstrip(token);
}

void
PortalInputCapture::Worker::writeRestoreToken(const char* token) const
{
    if (token == NULL || token[0] == '\0') {
        unlink(m_tokenPath.c_str());
        return;
    }

    g_autofree gchar* directory = g_path_get_dirname(m_tokenPath.c_str());
    g_mkdir_with_parents(directory, 0700);

    // nobody else should be able to use our permission
    g_autoptr(GError) error = NULL;
    if (!g_file_set_contents_full(m_tokenPath.c_str(), token, -1,
                            G_FILE_SET_CONTENTS_CONSISTENT, 0600, &error)) {
        LOG((CLOG_WARN "can't save the permission to capture input: %s", error->message));
    }
}

void
PortalInputCapture::Worker::handleSignal(GDBusConnection*, const gchar*,
                const gchar*, const gchar*, const gchar* signal,
                GVariant* args, gpointer data)
{
    Worker* const self = static_cast<Worker*>(data);
    if (!g_variant_is_of_type(args, G_VARIANT_TYPE("(oa{sv})"))) {
        return;
    }

    const gchar* session = NULL;
    g_autoptr(GVariant) options = NULL;
    g_variant_get(args, "(&o@a{sv})", &session, &options);
    if (self->m_session != session) {
        return;
    }

    LOG((CLOG_DEBUG1 "input capture: %s", signal));
    if (strcmp(signal, "Activated") == 0) {
        self->onActivated(options);
    }
    else if (strcmp(signal, "Deactivated") == 0) {
        self->onDeactivated(options);
    }
    else if (strcmp(signal, "Disabled") == 0) {
        self->onDisabled();
    }
    else if (strcmp(signal, "ZonesChanged") == 0) {
        // this can come several times for one change
        self->m_zonesChanged = true;
        self->scheduleUpdate(kZonesDelay);
    }
}

void
PortalInputCapture::Worker::handleClosed(GDBusConnection*, const gchar*,
                const gchar*, const gchar*, const gchar*,
                GVariant*, gpointer data)
{
    static_cast<Worker*>(data)->lose("the desktop closed the session");
}

void
PortalInputCapture::Worker::onActivated(GVariant* options)
{
    guint32 barrier = 0;
    m_activation = 0;
    m_xCapture   = m_area.x + 0.5 * m_area.w;
    m_yCapture   = m_area.y + 0.5 * m_area.h;
    g_variant_lookup(options, "activation_id", "u", &m_activation);
    g_variant_lookup(options, "barrier_id", "u", &barrier);
    g_variant_lookup(options, "cursor_position", "(dd)", &m_xCapture, &m_yCapture);

    m_captured    = true;
    m_forwarding  = false;
    m_isCapturing = true;

    EDirection side = kNoDirection;
    for (const Edge& edge : m_edges) {
        if (edge.id == barrier) {
            side = edge.side;
        }
    }
    if (side == kNoDirection || m_sides == 0) {
        releaseAtEdge();
        return;
    }

    // convert to a position on the screen that's just past the edge
    const SInt32 left   = static_cast<SInt32>(m_shape.x);
    const SInt32 top    = static_cast<SInt32>(m_shape.y);
    const SInt32 right  = static_cast<SInt32>(m_shape.x + m_shape.w) - 1;
    const SInt32 bottom = static_cast<SInt32>(m_shape.y + m_shape.h) - 1;
    SInt32 x = static_cast<SInt32>(clamp(m_shape.x +
                            (m_xCapture - m_area.x) * m_shape.w / m_area.w,
                            left, right));
    SInt32 y = static_cast<SInt32>(clamp(m_shape.y +
                            (m_yCapture - m_area.y) * m_shape.h / m_area.h,
                            top, bottom));
    switch (side) {
    case kLeft:
        x = left - 1;
        break;

    case kRight:
        x = right + 1;
        break;

    case kTop:
        y = top - 1;
        break;

    case kBottom:
        y = bottom + 1;
        break;

    case kNoDirection:
        break;
    }

    LOG((CLOG_DEBUG1 "pushed cursor off the screen to %d,%d", x, y));
    send(m_events->forIPrimaryScreen().motionOnPrimary(),
                            IPrimaryScreen::MotionInfo::alloc(x, y));

    // whoever gets that may not want the cursor to leave
    startTimer(m_answerTimer, kAnswerTimeout, [this]() { releaseAtEdge(); });
}

void
PortalInputCapture::Worker::onDeactivated(GVariant* options)
{
    // ignore this if it's about a capture that we've released
    guint32 activation = m_activation;
    g_variant_lookup(options, "activation_id", "u", &activation);
    if (m_captured && activation == m_activation) {
        abandonCapture();
    }
}

void
PortalInputCapture::Worker::onDisabled()
{
    // the user can stop a capture with a shortcut (Meta+Shift+Escape on
    // Plasma).  that shouldn't be the end of it.
    abandonCapture();
    if (m_enabled) {
        m_enabled = false;
        startTimer(m_enableTimer, kEnableDelay, [this]() { enableBarriers(); });
    }
}

void
PortalInputCapture::Worker::releaseAt(double x, double y)
{
    // stay off the edges or the next motion could start another capture
    x = clamp(x, m_area.x + 1.0, m_area.x + m_area.w - 2.0);
    y = clamp(y, m_area.y + 1.0, m_area.y + m_area.h - 2.0);

    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    addOption(&options, "activation_id", g_variant_new_uint32(m_activation));
    addOption(&options, "cursor_position", g_variant_new("(dd)", x, y));
    callAndForget(kPortalPath, kCaptureIface, "Release", newSessionArgs(&options));

    if (m_forwarding) {
        LOG((CLOG_INFO "released local keyboard and mouse"));
    }
    clearCapture();
}

void
PortalInputCapture::Worker::releaseAtEdge()
{
    LOG((CLOG_DEBUG1 "cursor stays on this screen"));
    abandonCapture();
    releaseAt(m_xCapture, m_yCapture);
}

// ends a capture that the other side doesn't know has ended
void
PortalInputCapture::Worker::abandonCapture()
{
    if (m_forwarding) {
        // we won't see the user release these
        const KeyModifierMask mask = getModifiers();
        for (KeyMap::const_iterator i = m_sentKeys.begin();
                            i != m_sentKeys.end(); ++i) {
            send(m_events->forIKeyState().keyUp(),
                            IKeyState::KeyInfo::alloc(i->second, mask,
                                static_cast<KeyButton>(i->first), 1));
        }
        for (ButtonID button : m_sentButtons) {
            send(m_events->forIPrimaryScreen().buttonUp(),
                            IPrimaryScreen::ButtonInfo::alloc(button, mask));
        }
        LOG((CLOG_INFO "stopped capturing local keyboard and mouse"));
    }
    clearCapture();
}

void
PortalInputCapture::Worker::clearCapture()
{
    stopTimer(m_answerTimer);
    m_captured    = false;
    m_forwarding  = false;
    m_isCapturing = false;
    m_sentKeys.clear();
    m_sentButtons.clear();
}

gboolean
PortalInputCapture::Worker::handleEisReadable(gint, GIOCondition, gpointer data)
{
    static_cast<Worker*>(data)->readEis();
    return G_SOURCE_CONTINUE;
}

void
PortalInputCapture::Worker::handleEisLog(struct ei*,
                enum ei_log_priority priority, const char* message,
                struct ei_log_context*)
{
    if (priority >= EI_LOG_PRIORITY_WARNING) {
        LOG((CLOG_WARN "libei: %s", message));
    }
    else {
        LOG((CLOG_DEBUG2 "libei: %s", message));
    }
}

void
PortalInputCapture::Worker::readEis()
{
    bool disconnected = false;
    ei_dispatch(m_ei);
    while (struct ei_event* event = ei_get_event(m_ei)) {
        if (ei_event_get_type(event) == EI_EVENT_DISCONNECT) {
            disconnected = true;
        }
        else {
            onEisEvent(event);
        }
        ei_event_unref(event);
    }

    // this deletes m_ei so it has to wait until we're done with that
    if (disconnected) {
        lose("the desktop closed the connection");
    }
}

void
PortalInputCapture::Worker::onEisEvent(struct ei_event* event)
{
    switch (ei_event_get_type(event)) {
    case EI_EVENT_SEAT_ADDED:
        ei_seat_bind_capabilities(ei_event_get_seat(event),
                            EI_DEVICE_CAP_POINTER,
                            EI_DEVICE_CAP_BUTTON,
                            EI_DEVICE_CAP_SCROLL,
                            EI_DEVICE_CAP_KEYBOARD,
                            NULL);
        break;

    case EI_EVENT_DEVICE_ADDED: {
        struct ei_device* device = ei_event_get_device(event);
        LOG((CLOG_DEBUG1 "input capture: added \"%s\"", ei_device_get_name(device)));
        if (ei_device_has_capability(device, EI_DEVICE_CAP_KEYBOARD)) {
            loadKeymap(device);
        }
        break;
    }

    case EI_EVENT_DEVICE_START_EMULATING:
        // the desktop has started sending us input.  if the portal doesn't
        // say so too then we'd never release it and the user would be locked
        // out of this computer.
        m_emulating = ei_event_emulating_get_sequence(event);
        startTimer(m_strayTimer, kStrayTimeout, [this]() {
            if (m_emulating != m_activation) {
                lose("got input without being told about it");
            }
        });
        if (ei_device_has_capability(ei_event_get_device(event),
                            EI_DEVICE_CAP_KEYBOARD)) {
            resetKeys();
        }
        break;

    case EI_EVENT_KEYBOARD_MODIFIERS:
        if (m_xkbState != NULL) {
            xkb_state_update_mask(m_xkbState,
                            ei_event_keyboard_get_xkb_mods_depressed(event),
                            ei_event_keyboard_get_xkb_mods_latched(event),
                            ei_event_keyboard_get_xkb_mods_locked(event),
                            0, 0,
                            ei_event_keyboard_get_xkb_group(event));
        }
        break;

    case EI_EVENT_KEYBOARD_KEY:
        onKey(ei_event_keyboard_get_key(event),
                            ei_event_keyboard_get_key_is_press(event));
        break;

    case EI_EVENT_POINTER_MOTION:
        onMotion(ei_event_pointer_get_dx(event),
                            ei_event_pointer_get_dy(event));
        break;

    case EI_EVENT_BUTTON_BUTTON:
        onButton(ei_event_button_get_button(event),
                            ei_event_button_get_is_press(event));
        break;

    case EI_EVENT_SCROLL_DISCRETE:
        onScroll(ei_event_scroll_get_discrete_dx(event),
                            ei_event_scroll_get_discrete_dy(event));
        break;

    case EI_EVENT_SCROLL_DELTA:
        onScroll(kWheelPerPixel * ei_event_scroll_get_dx(event),
                            kWheelPerPixel * ei_event_scroll_get_dy(event));
        break;

    default:
        break;
    }
}

void
PortalInputCapture::Worker::loadKeymap(struct ei_device* device)
{
    if (m_xkb == NULL) {
        return;
    }
    struct xkb_keymap* loaded = NULL;

    struct ei_keymap* keymap = ei_device_keyboard_get_keymap(device);
    if (keymap != NULL && ei_keymap_get_type(keymap) == EI_KEYMAP_TYPE_XKB) {
        const size_t size = ei_keymap_get_size(keymap);
        void* text = mmap(NULL, size, PROT_READ, MAP_PRIVATE,
                            ei_keymap_get_fd(keymap), 0);
        if (text != MAP_FAILED) {
            // the size may or may not include the terminating NUL
            const char* chars = static_cast<const char*>(text);
            loaded = xkb_keymap_new_from_buffer(m_xkb,
                            chars, strnlen(chars, size),
                            XKB_KEYMAP_FORMAT_TEXT_V1,
                            XKB_KEYMAP_COMPILE_NO_FLAGS);
            munmap(text, size);
        }
    }
    if (loaded == NULL) {
        LOG((CLOG_WARN "the desktop didn't tell us its keyboard layout, using the default"));
        loaded = xkb_keymap_new_from_names(m_xkb, NULL,
                            XKB_KEYMAP_COMPILE_NO_FLAGS);
    }

    xkb_keymap_unref(m_xkbKeymap);
    m_xkbKeymap = loaded;
    resetKeys();
}

void
PortalInputCapture::Worker::resetKeys()
{
    // the desktop tells us right after this which modifiers are active
    m_heldKeys.clear();
    xkb_state_unref(m_xkbState);
    m_xkbState = (m_xkbKeymap != NULL) ? xkb_state_new(m_xkbKeymap) : NULL;
}

KeyModifierMask
PortalInputCapture::Worker::getModifiers() const
{
    static const struct {
        const char*         m_name;
        KeyModifierMask     m_mask;
    } s_modifiers[] = {
        { "Shift",   KeyModifierShift    },
        { "Control", KeyModifierControl  },
        { "Mod1",    KeyModifierAlt      },
        { "Mod4",    KeyModifierSuper    },
        { "Mod5",    KeyModifierAltGr    },
        { "Lock",    KeyModifierCapsLock },
        { "Mod2",    KeyModifierNumLock  }
    };

    KeyModifierMask mask = 0;
    if (m_xkbState != NULL) {
        for (const auto& modifier : s_modifiers) {
            // this is negative if the layout doesn't have the modifier
            if (xkb_state_mod_name_is_active(m_xkbState, modifier.m_name,
                            XKB_STATE_MODS_EFFECTIVE) > 0) {
                mask |= modifier.m_mask;
            }
        }
    }
    return mask;
}

void
PortalInputCapture::Worker::onMotion(double dx, double dy)
{
    if (!m_forwarding) {
        return;
    }

    m_xMotion += dx;
    m_yMotion += dy;
    const SInt32 x = takeWhole(m_xMotion);
    const SInt32 y = takeWhole(m_yMotion);
    if (x != 0 || y != 0) {
        send(m_events->forIPrimaryScreen().motionOnSecondary(),
                            IPrimaryScreen::MotionInfo::alloc(x, y));
    }
}

void
PortalInputCapture::Worker::onScroll(double dx, double dy)
{
    if (!m_forwarding) {
        return;
    }

    // libei's y axis points down.  ours points up, away from the user.
    // report the axes separately because not every screen can do both at once.
    m_xWheel += dx;
    m_yWheel -= dy;
    const SInt32 x = takeWhole(m_xWheel);
    const SInt32 y = takeWhole(m_yWheel);
    if (x != 0) {
        send(m_events->forIPrimaryScreen().wheel(),
                            IPrimaryScreen::WheelInfo::alloc(x, 0));
    }
    if (y != 0) {
        send(m_events->forIPrimaryScreen().wheel(),
                            IPrimaryScreen::WheelInfo::alloc(0, y));
    }
}

void
PortalInputCapture::Worker::onButton(guint32 code, bool press)
{
    ButtonID button;
    switch (code) {
    case BTN_LEFT:
        button = kButtonLeft;
        break;

    case BTN_MIDDLE:
        button = kButtonMiddle;
        break;

    case BTN_RIGHT:
        button = kButtonRight;
        break;

    case BTN_SIDE:
        button = kButtonExtra0;
        break;

    case BTN_EXTRA:
        button = kButtonExtra1;
        break;

    default:
        return;
    }

    // don't report the release of a button that was pressed before the capture
    if (!m_forwarding || (press ? !m_sentButtons.insert(button).second :
                            m_sentButtons.erase(button) == 0)) {
        return;
    }

    send(press ? m_events->forIPrimaryScreen().buttonDown() :
                            m_events->forIPrimaryScreen().buttonUp(),
                            IPrimaryScreen::ButtonInfo::alloc(button, getModifiers()));
}

void
PortalInputCapture::Worker::onKey(guint32 code, bool press)
{
    if (m_xkbState == NULL) {
        return;
    }

    // get these before updating the state because X11 also reports the
    // modifiers from just before the event
    const guint32 keycode      = code + kKeyCodeOffset;
    const KeyModifierMask mask = getModifiers();
    KeyID key = XWindowsUtil::mapKeySymToKeyID(
                            xkb_state_key_get_one_sym(m_xkbState, keycode));

    // keep the state up to date even if we don't report the key.  KWin sends
    // a press for each repeat, those don't change anything.
    if (!press) {
        m_heldKeys.erase(keycode);
        xkb_state_update_key(m_xkbState, keycode, XKB_KEY_UP);
    }
    else if (m_heldKeys.insert(keycode).second) {
        xkb_state_update_key(m_xkbState, keycode, XKB_KEY_DOWN);
    }

    if (!m_forwarding) {
        return;
    }

    if (press) {
        if (key == kKeyNone) {
            LOG((CLOG_DEBUG1 "can't map keycode %u to key id", keycode));
            return;
        }
        // ctrl+alt+del emulation, same as on X11
        if ((key == kKeyPause || key == kKeyBreak) &&
            (mask & (KeyModifierControl | KeyModifierAlt)) ==
                            (KeyModifierControl | KeyModifierAlt)) {
            LOG((CLOG_DEBUG "emulate ctrl+alt+del"));
            key = kKeyDelete;
        }

        const bool repeat = (m_sentKeys.count(keycode) != 0);
        m_sentKeys[keycode] = key;
        send(repeat ? m_events->forIKeyState().keyRepeat() :
                            m_events->forIKeyState().keyDown(),
                            IKeyState::KeyInfo::alloc(key, mask,
                                static_cast<KeyButton>(keycode), 1));
    }
    else {
        // don't report the release of a key that was pressed before the
        // capture
        KeyMap::iterator i = m_sentKeys.find(keycode);
        if (i != m_sentKeys.end()) {
            key = i->second;
            m_sentKeys.erase(i);
            send(m_events->forIKeyState().keyUp(),
                            IKeyState::KeyInfo::alloc(key, mask,
                                static_cast<KeyButton>(keycode), 1));
        }
    }
}

void
PortalInputCapture::Worker::send(Event::Type type, void* data)
{
    m_events->addEvent(Event(type, m_eventTarget, data));
}

#else // !HAVE_PORTAL_CAPTURE

#include "base/Log.h"

class PortalInputCapture::Worker {
public:
    Worker(IEventQueue*, void*) { }

    void                arm(UInt32, const Rect&)
    {
        LOG((CLOG_WARN "this screen's keyboard and mouse can't control other screens: barrier was built without support for Wayland"));
    }
    void                disarm() { }
    bool                startForwarding() { return false; }
    void                release(SInt32, SInt32) { }
    bool                isCapturing() const { return false; }
};

#endif // !HAVE_PORTAL_CAPTURE

//
// PortalInputCapture
//

PortalInputCapture::PortalInputCapture(IEventQueue* events, void* eventTarget) :
    m_worker(new Worker(events, eventTarget))
{
    // do nothing
}

PortalInputCapture::~PortalInputCapture()
{
    // do nothing
}

void
PortalInputCapture::arm(UInt32 sides, SInt32 x, SInt32 y, SInt32 w, SInt32 h)
{
    const Rect shape = { static_cast<double>(x), static_cast<double>(y),
                            static_cast<double>(w), static_cast<double>(h) };
    m_worker->arm(sides, shape);
}

void
PortalInputCapture::disarm()
{
    m_worker->disarm();
}

bool
PortalInputCapture::startForwarding()
{
    return m_worker->startForwarding();
}

void
PortalInputCapture::release(SInt32 x, SInt32 y)
{
    m_worker->release(x, y);
}

bool
PortalInputCapture::isCapturing() const
{
    return m_worker->isCapturing();
}
