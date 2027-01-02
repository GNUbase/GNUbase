// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/document/cprconvert.h"
#include "engine/midi/midivalues.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine::cprconvert
{
	namespace
	{
		// The ticks of the file, to the quarter note, and the engine's.
		constexpr double g_fileTicksPerQuarter = 480.0;

		time::Ticks barLength(const time::TimeSignature& signature)
		{
			return static_cast<time::Ticks>(signature.numerator) * 4 * time::g_ticksPerQuarter / signature.denominator;
		}

		std::optional<TrackType> trackType(const cpr::ArrangedTrack& track)
		{
			switch (track.kind)
			{
			case cpr::ArrangedTrack::Kind::Midi:
				return TrackType::Midi;
			case cpr::ArrangedTrack::Kind::Instrument:
				return TrackType::Instrument;
			case cpr::ArrangedTrack::Kind::Audio:
				return TrackType::Audio;
			case cpr::ArrangedTrack::Kind::Folder:
				return TrackType::Folder;
			case cpr::ArrangedTrack::Kind::Conductor:
			case cpr::ArrangedTrack::Kind::Other:
				return std::nullopt;
			}
			return std::nullopt;
		}

		// A controller event at the position of the reader's event, in ticks from the start of its part.
		Controller controller(const cpr::MidiEvent& event, ControllerType type, int number, uint32_t value, int channel)
		{
			Controller result;
			result.position = toTicks(event.position);
			result.type = type;
			result.number = static_cast<uint16_t>(number);
			result.value = value;
			result.channel = static_cast<uint8_t>(channel);
			return result;
		}

		// The notes, the controllers and the events this mapping leaves out of that part.
		void readEvents(const cpr::MidiPart& content, Part& part, Content& result)
		{
			for (const cpr::MidiEvent& event : content.events)
			{
				const int channel = event.channel & 0x0F;
				switch (event.status & 0xF0)
				{
				case 0x90: // note on; the file stores the note's length with it, not a note off
					if (event.data2 == 0)
					{
						++result.skippedEvents;
						break;
					}
					{
						Note note;
						note.position = toTicks(event.position);
						note.length = toTicks(event.duration);
						note.pitch = static_cast<uint8_t>(event.data1);
						note.velocity = midi::velocityFromMidi1(event.data2);
						note.releaseVelocity = midi::velocityFromMidi1(event.releaseVelocity);
						note.channel = static_cast<uint8_t>(channel);
						part.notes.push_back(note);
					}
					break;
				case 0xB0: // control change
					part.controllers.push_back(controller(
						event, ControllerType::Control, event.data1, midi::controllerFromMidi1(event.data2), channel));
					break;
				case 0xA0: // poly pressure, the pitch in its first data byte
					part.controllers.push_back(controller(event, ControllerType::PolyPressure, event.data1,
						midi::controllerFromMidi1(event.data2), channel));
					break;
				case 0xD0: // channel pressure
					part.controllers.push_back(controller(
						event, ControllerType::ChannelPressure, 0, midi::controllerFromMidi1(event.data1), channel));
					break;
				case 0xC0: // program change; the file keeps no bank with it
					part.controllers.push_back(
						controller(event, ControllerType::Program, event.data1, g_noBank, channel));
					break;
				case 0xE0: // pitch bend, 14 bits with the first data byte as the low one
					part.controllers.push_back(controller(event, ControllerType::PitchBend, 0,
						midi::pitchBendFromMidi1(static_cast<uint16_t>(event.data1 | (event.data2 << 7))), channel));
					break;
				case 0xF0: // system exclusive
				{
					Controller sysex = controller(event, ControllerType::SysEx, 0, 0, 0);
					sysex.data = event.sysex;
					part.controllers.push_back(std::move(sysex));
				}
				break;
				default:
					++result.skippedEvents;
					break;
				}
			}
		}

		void readTracks(const std::vector<cpr::ArrangedTrack>& tracks, const cpr::Arrangement& arrangement,
			std::vector<Track>& out, Content& result)
		{
			for (const cpr::ArrangedTrack& each : tracks)
			{
				const std::optional<TrackType> type = trackType(each);
				if (!type)
				{
					// The conductor's own track: its tempo and signatures are the project's, not a track's. A track
					// class this reader does not know is counted too, so that a caller can tell it was dropped.
					if (each.kind == cpr::ArrangedTrack::Kind::Conductor)
						++result.conductorTracks;
					else
						++result.unknownTracks;
					continue;
				}
				Track track;
				track.name = each.name;
				track.type = *type;
				for (const std::size_t index : each.parts)
				{
					const cpr::ArrangedPart& arranged = arrangement.parts.at(index);
					if (!arranged.content.complete)
					{
						++result.incompleteParts;
						continue;
					}
					Part part;
					part.name = arranged.content.name;
					part.position = toTicks(arranged.span.start);
					part.length = std::max<time::Ticks>(1, toTicks(arranged.span.length));
					readEvents(arranged.content, part, result);
					track.parts.push_back(std::move(part));
				}
				readTracks(each.tracks, arrangement, track.tracks, result);
				out.push_back(std::move(track));
			}
		}

		// The tempo points as the map takes them: sorted, the first one at 0, no two at one position.
		std::vector<time::TempoPoint> readTempo(const std::vector<cpr::TempoPoint>& points)
		{
			std::vector<time::TempoPoint> tempo;
			for (const cpr::TempoPoint& point : points)
			{
				if (!(point.secondsPerBeat > 0.0))
					continue;
				time::TempoPoint each;
				each.position = toTicks(point.ticks);
				each.bpm = std::clamp(60.0 / point.secondsPerBeat, time::g_minBpm, time::g_maxBpm);
				each.ramp = point.curve == 1;
				tempo.push_back(each);
			}
			std::stable_sort(tempo.begin(), tempo.end(),
				[](const time::TempoPoint& a, const time::TempoPoint& b) { return a.position < b.position; });
			if (tempo.empty())
				return tempo;
			if (tempo.front().position != 0)
				tempo.front().position = 0;
			tempo.erase(std::unique(tempo.begin(), tempo.end(), [](const time::TempoPoint& a, const time::TempoPoint& b)
							{ return a.position == b.position; }),
				tempo.end());
			return tempo;
		}

		// The signatures as the map takes them: from bar 0 on, one per bar, in order. A signature that starts inside a
		// bar rather than on it moves to the next bar.
		std::vector<time::SignatureChange> readSignatures(const std::vector<cpr::SignaturePoint>& points)
		{
			std::vector<cpr::SignaturePoint> sorted;
			for (const cpr::SignaturePoint& point : points)
				if (point.numerator > 0 &&
					(point.denominator == 1 || point.denominator == 2 || point.denominator == 4 ||
						point.denominator == 8 || point.denominator == 16))
					sorted.push_back(point);
			std::stable_sort(sorted.begin(), sorted.end(),
				[](const cpr::SignaturePoint& a, const cpr::SignaturePoint& b) { return a.ticks < b.ticks; });
			std::vector<time::SignatureChange> signatures;
			if (sorted.empty())
				return signatures;
			time::TimeSignature current{
				static_cast<int>(sorted.front().numerator), static_cast<int>(sorted.front().denominator)};
			signatures.push_back({0, current, {}});
			int64_t bar = 0;
			int64_t at = 0;
			for (std::size_t i = 1; i < sorted.size(); ++i)
			{
				const time::TimeSignature signature{
					static_cast<int>(sorted.at(i).numerator), static_cast<int>(sorted.at(i).denominator)};
				if (signature == current)
					continue;
				const time::Ticks start = toTicks(sorted.at(i).ticks);
				const time::Ticks length = barLength(current);
				const time::Ticks bars = start > at ? (start - at + length - 1) / length : 1;
				bar += bars;
				at += bars * length;
				signatures.push_back({bar, signature, {}});
				current = signature;
			}
			return signatures;
		}
	}

	int64_t toTicks(double ticks)
	{
		return static_cast<int64_t>(
			std::llround(ticks * static_cast<double>(time::g_ticksPerQuarter) / g_fileTicksPerQuarter));
	}

	Content convert(const cpr::Arrangement& arrangement)
	{
		Content result;
		result.incompleteParts = arrangement.undecodedParts;
		result.unownedParts = arrangement.unownedParts;
		readTracks(arrangement.tracks, arrangement, result.tracks, result);
		result.tempo = readTempo(arrangement.tempo);
		result.signatures = readSignatures(arrangement.signatures);
		return result;
	}
}
