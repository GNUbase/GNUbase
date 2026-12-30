// SPDX-License-Identifier: GPL-3.0-or-later
#include "platform/midi/dummyport.h"
#include "platform/midi/port.h"

#ifdef _WIN32
#include "platform/midi/winmm.h"
#include "platform/midi/wms.h"
#endif
#ifdef __APPLE__
#include "platform/midi/coremidi.h"
#endif
#ifdef __linux__
#include "platform/midi/alsaseq.h"
#include "platform/midi/jackmidi.h"
#endif

namespace gnubase::midi
{
	std::vector<std::unique_ptr<Backend>> makeBackends(const files::Environment& environment)
	{
		std::vector<std::unique_ptr<Backend>> backends;
		if (!environment(g_noSystemMidiVariable))
		{
#ifdef _WIN32
			backends.push_back(makeWmsBackend()); // before the one it replaces
			backends.push_back(makeWinmmBackend());
#endif
#ifdef __APPLE__
			backends.push_back(makeCoreMidiBackend());
#endif
#ifdef __linux__
			backends.push_back(makeAlsaSeqBackend());
			backends.push_back(makeJackMidiBackend());
#endif
		}
		backends.push_back(std::make_unique<DummyBackend>());
		return backends;
	}
}
