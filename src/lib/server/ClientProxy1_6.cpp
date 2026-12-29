/*
 * barrier -- mouse and keyboard sharing utility
 * Copyright (C) 2015-2016 Symless Ltd.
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

#include "server/ClientProxy1_6.h"

#include "server/Server.h"
#include "barrier/ProtocolUtil.h"
#include "barrier/StreamChunker.h"
#include "barrier/ClipboardChunk.h"
#include "io/IStream.h"
#include "base/TMethodEventJob.h"
#include "base/Log.h"

#include <cstring>

//
// ClientProxy1_6
//

ClientProxy1_6::ClientProxy1_6(const std::string& name, barrier::IStream* stream, Server* server,
                               IEventQueue* events) :
    ClientProxy1_5(name, stream, server, events),
    m_events(events)
{
    m_events->adoptHandler(m_events->forClipboard().clipboardSending(),
                                this,
                                new TMethodEventJob<ClientProxy1_6>(this,
                                    &ClientProxy1_6::handleClipboardSendingEvent));
}

ClientProxy1_6::~ClientProxy1_6()
{
}

void
ClientProxy1_6::setClipboard(ClipboardID id, const IClipboard* clipboard)
{
    // ignore if this clipboard is already clean
    if (m_clipboard[id].m_dirty) {
        // this clipboard is now clean
        m_clipboard[id].m_dirty = false;
        Clipboard::copy(&m_clipboard[id].m_clipboard, clipboard);

        std::string data = m_clipboard[id].m_clipboard.marshall();

        size_t size = data.size();
        LOG((CLOG_DEBUG "sending clipboard %d to \"%s\"", id, getName().c_str()));

        StreamChunker::sendClipboard(data, size, id, 0, m_events, this);
    }
}

void
ClientProxy1_6::handleClipboardSendingEvent(const Event& event, void*)
{
    ClipboardChunk::send(getStream(), event.getData());
}

bool
ClientProxy1_6::recvClipboard()
{
    // parse message
    static std::string dataCached;
    ClipboardID id;
    UInt32 seq;

    int r = ClipboardChunk::assemble(getStream(), dataCached, id, seq);

    if (r == kStart) {
        size_t size = ClipboardChunk::getExpectedSize();
        LOG((CLOG_DEBUG "receiving clipboard %d size=%d", id, size));
    }
    else if (r == kFinish) {
        LOG((CLOG_DEBUG "received client \"%s\" clipboard %d seqnum=%d, size=%d",
                getName().c_str(), id, seq, dataCached.size()));
        // save clipboard
        m_clipboard[id].m_clipboard.unmarshall(dataCached, 0);
        m_clipboard[id].m_sequenceNumber = seq;

        // notify
        ClipboardInfo* info = new ClipboardInfo;
        info->m_id = id;
        info->m_sequenceNumber = seq;
        m_events->addEvent(Event(m_events->forClipboard().clipboardChanged(),
                                 getEventTarget(), info));
    }

    return true;
}

void
ClientProxy1_6::startInputRelay()
{
    LOG((CLOG_DEBUG1 "send capture input to \"%s\"", getName().c_str()));
    ProtocolUtil::writef(getStream(), kMsgCCaptureInput);
}

bool
ClientProxy1_6::parseMessage(const UInt8* code)
{
    // input from the client's own keyboard and mouse.  always read the whole
    // message.  the server decides if the client is allowed to do this.
    if (memcmp(code, kMsgDMouseMove, 4) == 0) {
        SInt16 x, y;
        if (!ProtocolUtil::readf(getStream(), kMsgDMouseMove + 4, &x, &y)) {
            return false;
        }
        getServer()->onClientMouseMove(this, x, y);
    }
    else if (memcmp(code, kMsgDMouseRelMove, 4) == 0) {
        SInt16 dx, dy;
        if (!ProtocolUtil::readf(getStream(), kMsgDMouseRelMove + 4, &dx, &dy)) {
            return false;
        }
        getServer()->onClientMouseRelativeMove(this, dx, dy);
    }
    else if (memcmp(code, kMsgDMouseDown, 4) == 0) {
        SInt8 id;
        if (!ProtocolUtil::readf(getStream(), kMsgDMouseDown + 4, &id)) {
            return false;
        }
        getServer()->onClientMouseDown(this, static_cast<ButtonID>(id));
    }
    else if (memcmp(code, kMsgDMouseUp, 4) == 0) {
        SInt8 id;
        if (!ProtocolUtil::readf(getStream(), kMsgDMouseUp + 4, &id)) {
            return false;
        }
        getServer()->onClientMouseUp(this, static_cast<ButtonID>(id));
    }
    else if (memcmp(code, kMsgDMouseWheel, 4) == 0) {
        SInt16 xDelta, yDelta;
        if (!ProtocolUtil::readf(getStream(), kMsgDMouseWheel + 4,
                                &xDelta, &yDelta)) {
            return false;
        }
        getServer()->onClientMouseWheel(this, xDelta, yDelta);
    }
    else if (memcmp(code, kMsgDKeyDown, 4) == 0) {
        UInt16 id, mask, button;
        if (!ProtocolUtil::readf(getStream(), kMsgDKeyDown + 4,
                                &id, &mask, &button)) {
            return false;
        }
        getServer()->onClientKeyDown(this, id, mask, button);
    }
    else if (memcmp(code, kMsgDKeyRepeat, 4) == 0) {
        UInt16 id, mask, count, button;
        if (!ProtocolUtil::readf(getStream(), kMsgDKeyRepeat + 4,
                                &id, &mask, &count, &button)) {
            return false;
        }
        getServer()->onClientKeyRepeat(this, id, mask, count, button);
    }
    else if (memcmp(code, kMsgDKeyUp, 4) == 0) {
        UInt16 id, mask, button;
        if (!ProtocolUtil::readf(getStream(), kMsgDKeyUp + 4,
                                &id, &mask, &button)) {
            return false;
        }
        getServer()->onClientKeyUp(this, id, mask, button);
    }
    else {
        return ClientProxy1_5::parseMessage(code);
    }

    return true;
}
