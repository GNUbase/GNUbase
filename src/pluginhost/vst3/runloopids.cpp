// SPDX-License-Identifier: GPL-3.0-or-later
// The ids of the interfaces of VST3's run loop for Linux editors. The SDK defines them on Linux only; the adapter's
// RunLoop (editor.h) and its tests compile on every OS.
#include "vst3ns.h"

#include "pluginterfaces/gui/iplugview.h"

#ifndef __linux__
const vst::FUID vst::Linux::IEventHandler::iid(vst::Linux::IEventHandler_iid);
const vst::FUID vst::Linux::ITimerHandler::iid(vst::Linux::ITimerHandler_iid);
const vst::FUID vst::Linux::IRunLoop::iid(vst::Linux::IRunLoop_iid);
#endif
