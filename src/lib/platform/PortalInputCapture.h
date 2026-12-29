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

#pragma once

#include "common/basic_types.h"
#include "common/common.h"

#include <memory>

class IEventQueue;

//! Captures the keyboard and mouse of a Wayland desktop
/*!
A Wayland desktop doesn't let programs grab input like X11 does.  Instead we
ask the desktop to watch some edges of the screen.  When the user pushes the
cursor against one of them the desktop starts sending all input to us, and to
nobody else, until we release it.  This uses the InputCapture desktop portal,
which asks the user for permission, and libei.

What's captured is reported with the \c IPrimaryScreen and \c IKeyState
events, sent to the target given to the c'tor:

\li motionOnPrimary when the user pushes against an edge, with a position
    just off the screen.  Nothing else is reported until someone calls
    \c startForwarding().  If nobody does that soon then the input is released.
\li motionOnSecondary, buttonDown, buttonUp, wheel, keyDown, keyRepeat and
    keyUp from \c startForwarding() until \c release().

None of the methods wait for the desktop.  If Barrier was built without the
libraries that this needs then it never captures anything.
*/
class PortalInputCapture {
public:
    PortalInputCapture(IEventQueue* events, void* eventTarget);
    PortalInputCapture(const PortalInputCapture&) = delete;
    ~PortalInputCapture();

    PortalInputCapture& operator=(const PortalInputCapture&) = delete;

    //! @name manipulators
    //@{

    //! Start watching edges of the screen
    /*!
    \p sides is a combination of \c EDirectionMask.  The rest is the shape of
    the screen.  Every position that this object reports or takes is relative
    to that shape, whatever units the desktop uses.  Call this again when any
    of that changes.
    */
    void                arm(UInt32 sides, SInt32 x, SInt32 y, SInt32 w, SInt32 h);

    //! Stop watching edges and release the input
    void                disarm();

    //! Start reporting the captured input
    /*!
    Returns false if no input is captured.
    */
    bool                startForwarding();

    //! Give the input back to the desktop with the cursor at the given position
    void                release(SInt32 x, SInt32 y);

    //@}
    //! @name accessors
    //@{

    //! Returns true while the desktop sends its input to us
    bool                isCapturing() const;

    //@}

private:
    class Worker;

    std::unique_ptr<Worker> m_worker;
};
