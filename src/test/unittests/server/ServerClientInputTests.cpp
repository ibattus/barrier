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

// Tests for clients that control other screens with their own keyboard and
// mouse (the clientInput option).  The server's screen is 1000x500 with an
// 800x600 client to the right of it.

#include "server/Server.h"
#include "server/ClientProxy.h"
#include "server/Config.h"
#include "server/PrimaryClient.h"
#include "barrier/PlatformScreen.h"
#include "barrier/Screen.h"
#include "barrier/ServerArgs.h"
#include "barrier/option_types.h"
#include "base/EventQueue.h"
#include "base/ILogOutputter.h"
#include "base/Log.h"
#include "io/IStream.h"

#include "test/global/gtest.h"

#include <algorithm>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace {

typedef std::vector<std::string> Calls;

std::string call(const std::string& name, int a)
{
    return name + " " + std::to_string(a);
}

std::string call(const std::string& name, int a, int b)
{
    return call(name, a) + "," + std::to_string(b);
}

int indexOf(const Calls& calls, const std::string& what)
{
    Calls::const_iterator i = std::find(calls.begin(), calls.end(), what);
    return (i == calls.end()) ? -1 : static_cast<int>(i - calls.begin());
}

bool has(const Calls& calls, const std::string& what)
{
    return indexOf(calls, what) != -1;
}

class FakePlatformScreen : public PlatformScreen {
public:
    FakePlatformScreen(IEventQueue* events) : PlatformScreen(events) { }

    mutable Calls m_calls;

    // IScreen
    void* getEventTarget() const override { return const_cast<FakePlatformScreen*>(this); }
    bool getClipboard(ClipboardID, IClipboard*) const override { return false; }
    void getShape(SInt32& x, SInt32& y, SInt32& w, SInt32& h) const override
    {
        x = 0; y = 0; w = 1000; h = 500;
    }
    void getCursorPos(SInt32& x, SInt32& y) const override { x = 500; y = 250; }

    // IPrimaryScreen
    void reconfigure(UInt32) override { }
    void warpCursor(SInt32, SInt32) override { m_calls.push_back("warp"); }
    UInt32 registerHotKey(KeyID, KeyModifierMask) override { return 1; }
    void unregisterHotKey(UInt32) override { }
    void fakeInputBegin() override { m_calls.push_back("begin"); }
    void fakeInputEnd() override { m_calls.push_back("end"); }
    SInt32 getJumpZoneSize() const override { return 1; }
    bool isAnyMouseButtonDown(UInt32&) const override { return false; }
    void getCursorCenter(SInt32& x, SInt32& y) const override { x = 500; y = 250; }

    // ISecondaryScreen
    void fakeMouseButton(ButtonID id, bool press) override
    {
        m_calls.push_back(call(press ? "button down" : "button up", id));
    }
    void fakeMouseMove(SInt32 x, SInt32 y) override { m_calls.push_back(call("move", x, y)); }
    void fakeMouseRelativeMove(SInt32 dx, SInt32 dy) const override
    {
        m_calls.push_back(call("relative", dx, dy));
    }
    void fakeMouseWheel(SInt32 dx, SInt32 dy) const override
    {
        m_calls.push_back(call("wheel", dx, dy));
    }

    // IKeyState
    void updateKeyMap() override { }
    void updateKeyState() override { }
    void setHalfDuplexMask(KeyModifierMask) override { }
    void fakeKeyDown(KeyID id, KeyModifierMask, KeyButton button) override
    {
        m_calls.push_back(call("key down", id, button));
    }
    bool fakeKeyRepeat(KeyID id, KeyModifierMask, SInt32, KeyButton button) override
    {
        m_calls.push_back(call("key repeat", id, button));
        return true;
    }
    bool fakeKeyUp(KeyButton button) override
    {
        m_calls.push_back(call("key up", button));
        return true;
    }
    void fakeAllKeysUp() override { }
    bool fakeCtrlAltDel() override { return false; }
    bool isKeyDown(KeyButton) const override { return false; }
    KeyModifierMask getActiveModifiers() const override { return 0; }
    KeyModifierMask pollActiveModifiers() const override { return 0; }
    SInt32 pollActiveGroup() const override { return 0; }
    void pollPressedKeys(KeyButtonSet&) const override { }

    // IPlatformScreen
    void enable() override { }
    void disable() override { }
    void enter() override { m_calls.push_back("enter"); }
    bool leave() override { m_calls.push_back("leave"); return true; }
    bool setClipboard(ClipboardID, const IClipboard*) override { return true; }
    void checkClipboards() override { }
    void openScreensaver(bool) override { }
    void closeScreensaver() override { }
    void screensaver(bool) override { }
    void resetOptions() override { }
    void setOptions(const OptionsList&) override { }
    void setSequenceNumber(UInt32) override { }
    bool isPrimary() const override { return true; }

protected:
    void handleSystemEvent(const Event&, void*) override { }
    void updateButtons() override { }
    IKeyState* getKeyState() const override { return NULL; }
};

class NullStream : public barrier::IStream {
public:
    void close() override { }
    UInt32 read(void*, UInt32) override { return 0; }
    void write(const void*, UInt32) override { }
    void flush() override { }
    void shutdownInput() override { }
    void shutdownOutput() override { }
    void* getEventTarget() const override { return const_cast<NullStream*>(this); }
    bool isReady() const override { return false; }
    UInt32 getSize() const override { return 0; }
};

class FakeClient : public ClientProxy {
public:
    // the server deletes this so the calls have to live somewhere else
    FakeClient(Calls& calls) : ClientProxy("client", new NullStream), m_calls(calls), m_sides(0) { }

    Calls& m_calls;

    // the last value of kOptionClientInput that we got
    UInt32 m_sides;

    void startInputRelay() override { m_calls.push_back("relay"); }

    bool getClipboard(ClipboardID, IClipboard*) const override { return false; }
    void getShape(SInt32& x, SInt32& y, SInt32& w, SInt32& h) const override
    {
        x = 0; y = 0; w = 800; h = 600;
    }
    void getCursorPos(SInt32& x, SInt32& y) const override { x = 400; y = 300; }
    void enter(SInt32, SInt32, UInt32, KeyModifierMask, bool) override
    {
        m_calls.push_back("enter");
    }
    bool leave() override { m_calls.push_back("leave"); return true; }
    void setClipboard(ClipboardID, const IClipboard*) override { }
    void grabClipboard(ClipboardID) override { }
    void setClipboardDirty(ClipboardID, bool) override { }
    void keyDown(KeyID id, KeyModifierMask, KeyButton button) override
    {
        m_calls.push_back(call("key down", id, button));
    }
    void keyRepeat(KeyID, KeyModifierMask, SInt32, KeyButton) override { }
    void keyUp(KeyID, KeyModifierMask, KeyButton button) override
    {
        m_calls.push_back(call("key up", button));
    }
    void mouseDown(ButtonID id) override { m_calls.push_back(call("button down", id)); }
    void mouseUp(ButtonID id) override { m_calls.push_back(call("button up", id)); }
    void mouseMove(SInt32 x, SInt32 y) override { m_calls.push_back(call("move", x, y)); }
    void mouseRelativeMove(SInt32, SInt32) override { }
    void mouseWheel(SInt32, SInt32) override { }
    void screensaver(bool) override { }
    void resetOptions() override { m_sides = 0; }
    void setOptions(const OptionsList& options) override
    {
        for (size_t i = 0; i + 1 < options.size(); i += 2) {
            if (options[i] == kOptionClientInput) {
                m_sides = options[i + 1];
            }
        }
    }
    void sendDragInfo(UInt32, const char*, size_t) override { }
    void fileChunkSending(UInt8, char*, size_t) override { }
};

// collects the warnings that are logged while it exists
class WarningLog : public ILogOutputter {
public:
    WarningLog() { CLOG->insert(this, true); }
    ~WarningLog() { CLOG->remove(this); }

    int count(const std::string& text) const
    {
        return static_cast<int>(std::count_if(m_warnings.begin(), m_warnings.end(),
            [&text](const std::string& warning) {
                return warning.find(text) != std::string::npos;
            }));
    }

    // ILogOutputter
    void open(const char*) override { }
    void close() override { }
    void show(bool) override { }
    bool write(ELevel level, const char* message) override
    {
        if (level == kWARNING) {
            m_warnings.push_back(message);
        }
        return true;
    }

private:
    Calls m_warnings;
};

class ServerClientInputTests : public ::testing::Test {
protected:
    ServerClientInputTests() :
        m_platform(new FakePlatformScreen(&m_events)),
        m_screen(m_platform, &m_events),
        m_primary("server", &m_screen),
        m_config(&m_events),
        m_client(NULL)
    {
        m_config.addScreen("server");
        m_config.addScreen("client");
        m_config.connect("server", kRight, 0.0f, 1.0f, "client", 0.0f, 1.0f);
        m_config.connect("client", kLeft, 0.0f, 1.0f, "server", 0.0f, 1.0f);
    }

    void start(bool clientInput)
    {
        if (clientInput) {
            m_config.addOption("", kOptionClientInput, 1);
        }
        m_server.reset(new Server(m_config, &m_primary, &m_screen, &m_events, m_args));
        m_client = new FakeClient(m_clientCalls);
        m_server->adoptClient(m_client);
        clearCalls();
    }

    void clearCalls()
    {
        m_platform->m_calls.clear();
        m_clientCalls.clear();
    }

    // motion reported by the server's own screen
    void serverMotion(Event::Type type, SInt32 x, SInt32 y)
    {
        Event event(type, m_platform->getEventTarget(), IPrimaryScreen::MotionInfo::alloc(x, y));
        m_events.dispatchEvent(event);
        Event::deleteData(event);
    }
    void serverMouseTo(SInt32 x, SInt32 y)
    {
        serverMotion(m_events.forIPrimaryScreen().motionOnPrimary(), x, y);
    }
    void serverMouseBy(SInt32 dx, SInt32 dy)
    {
        serverMotion(m_events.forIPrimaryScreen().motionOnSecondary(), dx, dy);
    }

    // order matters.  the server has to go first.
    EventQueue m_events;
    FakePlatformScreen* m_platform;     // owned by m_screen
    barrier::Screen m_screen;
    PrimaryClient m_primary;
    Config m_config;
    ServerArgs m_args;
    Calls m_clientCalls;
    std::unique_ptr<Server> m_server;
    FakeClient* m_client;               // owned by m_server
};

} // namespace

TEST_F(ServerClientInputTests, config_clientInput_parsed)
{
    std::istringstream stream("section: options\n\tclientInput = true\nend\n");
    Config config(&m_events);
    stream >> config;

    const Config::ScreenOptions* options = config.getOptions("");
    ASSERT_TRUE(options != NULL);
    ASSERT_EQ(1u, options->count(kOptionClientInput));
    EXPECT_NE(0, options->find(kOptionClientInput)->second);
}

TEST_F(ServerClientInputTests, optionOff_clientInput_ignored)
{
    start(false);

    m_server->onClientMouseMove(m_client, -1, 300);
    m_server->onClientMouseRelativeMove(m_client, 5, 5);
    m_server->onClientMouseDown(m_client, kButtonLeft);
    m_server->onClientMouseWheel(m_client, 0, 120);
    m_server->onClientKeyDown(m_client, 'a', 0, 38);

    EXPECT_TRUE(m_platform->m_calls.empty());
    EXPECT_TRUE(m_clientCalls.empty());
}

TEST_F(ServerClientInputTests, idleClient_moveInsideScreen_ignored)
{
    start(true);

    m_server->onClientMouseMove(m_client, 400, 300);

    EXPECT_TRUE(m_platform->m_calls.empty());
    EXPECT_TRUE(m_clientCalls.empty());
}

TEST_F(ServerClientInputTests, idleClient_pushAgainstServer_startsRelay)
{
    start(true);

    m_server->onClientMouseMove(m_client, -1, 300);

    EXPECT_TRUE(has(m_platform->m_calls, "warp"));
    EXPECT_TRUE(has(m_clientCalls, "relay"));
}

TEST_F(ServerClientInputTests, idleClient_pushAgainstEdgeWithoutNeighbor_ignored)
{
    start(true);

    m_server->onClientMouseMove(m_client, 800, 300);

    EXPECT_TRUE(m_platform->m_calls.empty());
    EXPECT_TRUE(m_clientCalls.empty());
}

TEST_F(ServerClientInputTests, relaying_input_reachesServerScreen)
{
    start(true);
    m_server->onClientMouseMove(m_client, -1, 300);
    clearCalls();

    m_server->onClientMouseRelativeMove(m_client, -5, 3);
    m_server->onClientMouseDown(m_client, kButtonLeft);
    m_server->onClientMouseUp(m_client, kButtonLeft);
    m_server->onClientMouseWheel(m_client, 0, 120);
    m_server->onClientKeyDown(m_client, 'a', 0, 38);
    m_server->onClientKeyRepeat(m_client, 'a', 0, 1, 38);
    m_server->onClientKeyUp(m_client, 'a', 0, 38);

    const Calls expected = {
        "relative -5,3", "button down 1", "button up 1", "wheel 0,120",
        "begin", "key down 97,38", "end",
        "begin", "key repeat 97,38", "end",
        "begin", "key up 38", "end"
    };
    EXPECT_EQ(expected, m_platform->m_calls);
    EXPECT_TRUE(m_clientCalls.empty());
}

TEST_F(ServerClientInputTests, relaying_cursorReturnsToClient_releasesInputAndStops)
{
    start(true);
    m_server->onClientMouseMove(m_client, -1, 300);
    m_server->onClientKeyDown(m_client, 'a', 0, 38);
    clearCalls();

    // the relayed motion made it to the right edge of the server's screen
    serverMouseTo(999, 250);

    const int released = indexOf(m_platform->m_calls, "key up 38");
    const int left     = indexOf(m_platform->m_calls, "leave");
    EXPECT_NE(-1, released);
    EXPECT_LT(released, left);
    EXPECT_TRUE(has(m_clientCalls, "enter"));
    EXPECT_FALSE(has(m_clientCalls, "relay"));

    // these were on their way when the cursor came back
    clearCalls();
    m_server->onClientKeyDown(m_client, 'b', 0, 56);
    m_server->onClientKeyUp(m_client, 'a', 0, 38);
    EXPECT_TRUE(m_platform->m_calls.empty());
    EXPECT_TRUE(m_clientCalls.empty());
}

TEST_F(ServerClientInputTests, cursorOnClient_clientMotion_trackedWithoutEcho)
{
    start(true);
    serverMouseTo(999, 250);
    clearCalls();

    m_server->onClientMouseMove(m_client, 400, 300);
    EXPECT_TRUE(m_clientCalls.empty());

    // the server's mouse continues from where the client's mouse left it
    serverMouseBy(10, -20);
    EXPECT_TRUE(has(m_clientCalls, "move 410,280"));
}

TEST_F(ServerClientInputTests, cursorOnClient_clientPushesOff_startsRelay)
{
    start(true);
    serverMouseTo(999, 250);
    m_server->onClientMouseMove(m_client, 5, 300);
    clearCalls();

    m_server->onClientMouseMove(m_client, -1, 300);

    const int left    = indexOf(m_clientCalls, "leave");
    const int relayed = indexOf(m_clientCalls, "relay");
    EXPECT_NE(-1, left);
    EXPECT_LT(left, relayed);
    EXPECT_TRUE(has(m_platform->m_calls, "enter"));
}

TEST_F(ServerClientInputTests, cursorOnClient_serverPushesOff_doesNotRelay)
{
    start(true);
    serverMouseTo(999, 250);
    m_server->onClientMouseMove(m_client, 5, 300);
    clearCalls();

    serverMouseBy(-50, 0);

    EXPECT_TRUE(has(m_clientCalls, "leave"));
    EXPECT_FALSE(has(m_clientCalls, "relay"));
}

TEST_F(ServerClientInputTests, relaying_invalidKeyAndButton_ignored)
{
    start(true);
    m_server->onClientMouseMove(m_client, -1, 300);
    clearCalls();

    m_server->onClientKeyDown(m_client, 'a', 0, IKeyState::kNumButtons);
    m_server->onClientMouseDown(m_client, kButtonNone);
    m_server->onClientMouseDown(m_client, 200);
    m_server->onClientMouseUp(m_client, 200);

    EXPECT_TRUE(m_platform->m_calls.empty());
}

TEST_F(ServerClientInputTests, relaying_clientDisconnects_releasesInput)
{
    start(true);
    m_server->onClientMouseMove(m_client, -1, 300);
    m_server->onClientKeyDown(m_client, 'a', 0, 38);
    m_server->onClientMouseDown(m_client, kButtonRight);
    clearCalls();

    m_server->disconnect();

    EXPECT_TRUE(has(m_platform->m_calls, "key up 38"));
    EXPECT_TRUE(has(m_platform->m_calls, "button up 3"));
}

TEST_F(ServerClientInputTests, optionOn_clientJoins_toldWhichSidesLeadToOtherScreens)
{
    start(true);

    EXPECT_EQ(static_cast<UInt32>(kLeftMask), m_client->m_sides);
}

TEST_F(ServerClientInputTests, optionOff_clientJoins_notToldAnySides)
{
    start(false);

    EXPECT_EQ(0u, m_client->m_sides);
}

TEST_F(ServerClientInputTests, noEncryption_optionOn_warns)
{
    WarningLog log;
    m_args.m_enableCrypto = false;

    start(true);

    EXPECT_EQ(1, log.count("encryption is off"));
}

TEST_F(ServerClientInputTests, noEncryption_optionOff_doesNotWarn)
{
    WarningLog log;
    m_args.m_enableCrypto = false;

    start(false);

    EXPECT_EQ(0, log.count("control this screen"));
}

TEST_F(ServerClientInputTests, noEncryption_clientPushesOverEdge_stillControlsServer)
{
    m_args.m_enableCrypto = false;
    start(true);

    m_server->onClientMouseMove(m_client, -1, 300);
    m_server->onClientKeyDown(m_client, 'a', 0, 38);

    EXPECT_TRUE(has(m_clientCalls, "relay"));
    EXPECT_TRUE(has(m_platform->m_calls, call("key down", 'a', 38)));
}

TEST_F(ServerClientInputTests, clientCertificatesNotChecked_optionOn_warns)
{
    WarningLog log;
    m_args.check_client_certificates = false;

    start(true);

    EXPECT_EQ(1, log.count("certificates aren't checked"));
}

TEST_F(ServerClientInputTests, encryptedAndChecked_optionOn_doesNotWarn)
{
    WarningLog log;

    start(true);

    EXPECT_EQ(0, log.count("control this screen"));
}
