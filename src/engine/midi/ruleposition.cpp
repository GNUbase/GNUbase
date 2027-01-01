// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/midi/ruleposition.h"

#include "engine/document/document.h"
#include "engine/time/timecode.h"

#include <algorithm>
#include <cstdint>

namespace gnubase::engine::midi
{
	namespace
	{
		double samplesOf(const time::Position& position, const Project& project)
		{
			return static_cast<double>(time::toSamples(position, project.tempo, project.sampleRate));
		}

		int64_t samples(const Json& transport, const char* key)
		{
			return transport.value(key, int64_t{0});
		}
	}

	LogicalPositionContext rulePositionContext(const Project& project, const Json& transport, ObjectId marker)
	{
		LogicalPositionContext context;
		context.tempo = &project.tempo;
		context.signatures = &project.signatures;
		context.sampleRate = project.sampleRate;
		context.framesPerSecond = time::realRate(project.setup.frameRate);
		context.cursor = static_cast<double>(samples(transport, "position"));
		context.cycleStart = static_cast<double>(samples(transport, "left"));
		context.cycleEnd = static_cast<double>(samples(transport, "right"));
		// Only a cycle marker has a zone, and only while it is in the project.
		const auto found = project.markers.find(marker);
		if (found != project.markers.end() && found->second.type == MarkerType::Cycle)
		{
			context.selectedMarker = true;
			context.markerStart = samplesOf(found->second.position, project);
			context.markerEnd = samplesOf(found->second.end, project);
		}
		return context;
	}

	void setRuleTrackLoop(const Project& project, ObjectId part, LogicalPositionContext& context)
	{
		context.trackLoop = false;
		if (part == 0)
			return;
		for (const TrackLoop& loop : project.trackLoops)
		{
			if (std::find(loop.parts.begin(), loop.parts.end(), part) == loop.parts.end())
				continue;
			context.trackLoop = true;
			context.trackLoopStart = static_cast<double>(project.tempo.toSamples(loop.start, project.sampleRate));
			context.trackLoopEnd = static_cast<double>(project.tempo.toSamples(loop.end, project.sampleRate));
			return;
		}
	}
}
