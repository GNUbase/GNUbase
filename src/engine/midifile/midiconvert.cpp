// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/midifile/midiconvert.h"

#include "engine/midi/controllerlanes.h"
#include "engine/midi/dynamics.h"
#include "engine/midi/functions.h"
#include "engine/midi/midivalues.h"
#include "engine/midi/trackchannel.h"
#include "engine/processors/midieffects.h"
#include "platform/text.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <deque>
#include <iterator>
#include <map>
#include <optional>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace gnubase::engine::midifile
{
	namespace
	{
		using time::g_ticksPerQuarter;
		using time::Ticks;

		constexpr double g_microsecondsPerMinute = 60000000.0;
		constexpr uint32_t g_maxTempo = 0xFFFFFF; // microseconds per quarter note: three bytes
		constexpr Ticks g_rampStep = g_ticksPerQuarter / 4;

		// Bank select: the bank's upper and lower seven bits.
		constexpr uint8_t g_bankSelect = 0;
		constexpr uint8_t g_bankSelectLsb = 32;

		// Rounds to the nearest tick of the other resolution, halves away from zero. Whole multiples of from and the
		// rest are scaled apart, so that value * to, which can exceed 64 bits, is never formed.
		Ticks rescale(Ticks value, Ticks from, Ticks to)
		{
			const Ticks rest = (value % from) * to; // the same sign as value, and below from * to in magnitude
			const Ticks rounded = rest >= 0 ? (rest + (from / 2)) / from : -((-rest + (from / 2)) / from);
			return ((value / from) * to) + rounded;
		}

		// The order of events at one tick.
		enum class Rank : uint8_t
		{
			Meta,
			NoteOff,
			Other,
			NoteOn,
		};

		struct Ranked
		{
			Rank rank = Rank::Other;
			Event event;
		};

		void sortEvents(std::vector<Ranked>& events)
		{
			std::stable_sort(events.begin(), events.end(), [](const Ranked& a, const Ranked& b)
				{ return std::tie(a.event.tick, a.rank) < std::tie(b.event.tick, b.rank); });
		}

		// A note in file ticks, before it becomes a note-on and a note-off.
		struct FileNote
		{
			int64_t on = 0;
			int64_t off = 0;
			uint8_t channel = 0;
			uint8_t pitch = 0;
			uint8_t velocity = 0;
			uint8_t releaseVelocity = 0;
		};

		// What goes into one file track.
		struct Content
		{
			std::vector<Ranked> events;
			std::vector<FileNote> notes;
		};

		// The notes as note-on and note-off events. A note ends where the next one of its pitch and channel starts,
		// at least a tick after its own start: a note-off ends the oldest sounding note of its key, so notes of one
		// key that overlap would otherwise be read back paired differently.
		void addNotes(std::vector<FileNote>& notes, std::vector<Ranked>& events)
		{
			std::stable_sort(
				notes.begin(), notes.end(), [](const FileNote& a, const FileNote& b) { return a.on < b.on; });
			constexpr size_t none = std::numeric_limits<size_t>::max();
			std::vector<size_t> previous(size_t{16} * 256, none); // by channel and pitch
			for (size_t i = 0; i < notes.size(); ++i)
			{
				size_t& last = previous[(size_t{notes[i].channel} * 256) + notes[i].pitch];
				if (last != none)
				{
					FileNote& earlier = notes[last];
					earlier.off = std::max(std::min(earlier.off, notes[i].on), earlier.on + 1);
				}
				last = i;
			}
			events.reserve(events.size() + (2 * notes.size()));
			for (const FileNote& note : notes)
			{
				events.push_back({Rank::NoteOn,
					channelEvent(note.on, static_cast<uint8_t>(0x90U | note.channel), note.pitch, note.velocity)});
				events.push_back({Rank::NoteOff,
					channelEvent(
						note.off, static_cast<uint8_t>(0x80U | note.channel), note.pitch, note.releaseVelocity)});
			}
		}

		Track toTrack(Content content, int64_t end)
		{
			addNotes(content.notes, content.events);
			sortEvents(content.events);
			Track track;
			track.events.reserve(content.events.size());
			for (Ranked& ranked : content.events)
				track.events.push_back(std::move(ranked.event));
			track.end = std::max(end, track.events.empty() ? int64_t{0} : track.events.back().tick);
			return track;
		}

		class Exporter
		{
		public:
			Exporter(const Project& project, const ExportOptions& options) : m_project(project), m_options(options) {}

			File run()
			{
				std::vector<ObjectId> tracks = m_options.tracks;
				if (tracks.empty())
				{
					for (const ObjectId id : m_project.trackOrder())
						if (isMidi(m_project.trackById.at(id)))
							tracks.push_back(id);
				}
				else
				{
					for (const ObjectId id : tracks)
					{
						const auto track = m_project.trackById.find(id);
						if (track == m_project.trackById.end())
							throw std::invalid_argument("no track " + std::to_string(id));
						if (!isMidi(track->second))
							throw std::invalid_argument(
								"track " + std::to_string(id) + " is not a MIDI or instrument track");
					}
					// In track order, each once.
					const std::vector<ObjectId> order = m_project.trackOrder();
					std::vector<ObjectId> sorted;
					for (const ObjectId id : order)
						if (std::find(tracks.begin(), tracks.end(), id) != tracks.end())
							sorted.push_back(id);
					tracks = std::move(sorted);
				}

				std::vector<Content> contents;
				contents.reserve(tracks.size());
				for (const ObjectId id : tracks)
					contents.push_back(trackContent(m_project.trackById.at(id)));
				const int64_t end = m_options.end == std::numeric_limits<Ticks>::max()
					? toFile(std::max(m_lastPartEnd, m_options.start))
					: toFile(m_options.end);

				File file;
				file.format = m_options.format;
				file.ticksPerQuarter = m_options.ticksPerQuarter;
				Content conductor{conductorEvents(), {}};
				if (m_options.format == 0)
				{
					for (Content& content : contents)
					{
						for (Ranked& ranked : content.events)
							if (ranked.rank != Rank::Meta) // the track name: the file has the project's only
								conductor.events.push_back(std::move(ranked));
						conductor.notes.insert(conductor.notes.end(), content.notes.begin(), content.notes.end());
					}
					file.tracks.push_back(toTrack(std::move(conductor), end));
					return file;
				}
				file.tracks.push_back(toTrack(std::move(conductor), end));
				for (Content& content : contents)
					file.tracks.push_back(toTrack(std::move(content), end));
				for (const ObjectId id : m_project.tracks)
				{
					if (!ownFileTrack(id))
						continue;
					Content markers{markerEvents(id), {}};
					if (markers.events.empty())
						continue;
					markers.events.insert(markers.events.begin(),
						{Rank::Meta, metaText(0, g_metaTrackName, m_project.trackById.at(id).name)});
					file.tracks.push_back(toTrack(std::move(markers), end));
				}
				return file;
			}

		private:
			static bool isMidi(const engine::Track& track)
			{
				return track.type == TrackType::Midi || track.type == TrackType::Instrument;
			}

			bool inRange(Ticks tick) const { return tick >= m_options.start && tick < m_options.end; }

			int64_t toFile(Ticks tick) const
			{
				return rescale(tick - m_options.start, g_ticksPerQuarter, m_options.ticksPerQuarter);
			}

			static Ranked meta(int64_t tick, uint8_t type, std::vector<uint8_t> data)
			{
				return {Rank::Meta, metaEvent(tick, type, std::move(data))};
			}

			static Ranked channel(int64_t tick, Rank rank, uint8_t status, uint8_t data1, uint8_t data2 = 0)
			{
				return {rank, channelEvent(tick, status, data1, data2)};
			}

			// The project's tempo as jumps: ramps become a jump per sixteenth note, each with the tempo that takes
			// as long as the ramp does over that sixteenth.
			std::vector<std::pair<Ticks, double>> tempoSteps() const
			{
				const time::TempoMap& tempo = m_project.tempo;
				const std::vector<time::TempoPoint>& points = tempo.points();
				std::vector<std::pair<Ticks, double>> steps;
				for (size_t i = 0; i < points.size(); ++i)
				{
					if (i + 1 < points.size() && points[i + 1].ramp)
					{
						for (Ticks from = points[i].position; from < points[i + 1].position; from += g_rampStep)
						{
							const Ticks to = std::min(from + g_rampStep, points[i + 1].position);
							const double quarters =
								static_cast<double>(to - from) / static_cast<double>(g_ticksPerQuarter);
							steps.emplace_back(from, quarters * 60.0 / (tempo.toSeconds(to) - tempo.toSeconds(from)));
						}
					}
					else
					{
						steps.emplace_back(points[i].position, points[i].bpm);
					}
				}
				return steps;
			}

			static std::vector<uint8_t> tempoData(double bpm)
			{
				const auto microseconds = static_cast<uint32_t>(std::clamp<double>(
					std::round(g_microsecondsPerMinute / bpm), 1.0, static_cast<double>(g_maxTempo)));
				return {static_cast<uint8_t>(microseconds >> 16), static_cast<uint8_t>(microseconds >> 8),
					static_cast<uint8_t>(microseconds)};
			}

			static std::vector<uint8_t> signatureData(const time::TimeSignature& signature)
			{
				uint8_t power = 0;
				while ((1 << power) < signature.denominator)
					++power;
				// MIDI clocks (24 per quarter note) per beat, and 8 thirty-second notes per quarter note.
				return {static_cast<uint8_t>(std::min(signature.numerator, 255)), power,
					static_cast<uint8_t>(96 / signature.denominator), 8};
			}

			std::vector<Ranked> conductorEvents() const
			{
				std::vector<Ranked> events;
				events.push_back({Rank::Meta, metaText(0, g_metaTrackName, m_project.name)});

				// The tempo at the range's start, then its changes in the range; repeats left out.
				std::vector<uint8_t> previous;
				const std::vector<std::pair<Ticks, double>> steps = tempoSteps();
				for (size_t i = 0; i < steps.size(); ++i)
				{
					const bool inEffectAtStart = steps[i].first <= m_options.start &&
						(i + 1 == steps.size() || steps[i + 1].first > m_options.start);
					const bool changesInRange = steps[i].first > m_options.start && steps[i].first < m_options.end;
					if (!inEffectAtStart && !changesInRange)
						continue;
					std::vector<uint8_t> data = tempoData(steps[i].second);
					if (data == previous)
						continue;
					previous = data;
					events.push_back(meta(inEffectAtStart ? 0 : toFile(steps[i].first), g_metaTempo, std::move(data)));
				}

				const time::SignatureMap& signatures = m_project.signatures;
				events.push_back(meta(0, g_metaTimeSignature, signatureData(signatures.signatureAt(m_options.start))));
				for (const time::SignatureChange& change : signatures.changes())
				{
					const Ticks at = signatures.barStart(change.bar);
					if (at > m_options.start && at < m_options.end)
						events.push_back(meta(toFile(at), g_metaTimeSignature, signatureData(change.signature)));
				}

				const std::vector<Ranked> markers = markerEvents(0);
				events.insert(events.end(), markers.begin(), markers.end());
				return events;
			}

			// In a type 1 file, the markers of each marker track but the active one go into a file track of their
			// own; the tempo track has the others.
			bool ownFileTrack(ObjectId track) const
			{
				if (m_options.format != 1 || track == m_project.activeMarkerTrack)
					return false;
				const auto found = m_project.trackById.find(track);
				return found != m_project.trackById.end() && found->second.type == TrackType::Marker;
			}

			// The markers of a marker track's file track, or with 0 the tempo track's, by position: cycle markers at
			// their start, as in DAWproject.
			std::vector<Ranked> markerEvents(ObjectId track) const
			{
				std::vector<Ranked> events;
				if (!m_options.markers)
					return events;
				std::vector<std::pair<Ticks, const Marker*>> markers;
				for (const auto& [id, marker] : m_project.markers)
				{
					const Ticks at = time::toTicks(marker.position, m_project.tempo, m_project.sampleRate);
					if ((ownFileTrack(marker.track) ? marker.track : 0) == track && inRange(at))
						markers.emplace_back(at, &marker);
				}
				std::stable_sort(
					markers.begin(), markers.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
				for (const auto& [at, marker] : markers)
					events.push_back({Rank::Meta, metaText(toFile(at), g_metaMarker, marker->name)});
				return events;
			}

			static bool activeEffects(const midi::EffectRack& rack, bool inserts)
			{
				if (rack.bypass)
					return false;
				for (size_t number = inserts ? rack.divider : 0; number < rack.slots.size(); ++number)
					if (rack.slots[number].on && processors::findMidiEffect(rack.slots[number].effect) != nullptr)
						return true;
				return false;
			}

			bool usesEffects(const engine::Track& track) const
			{
				if (!m_options.inserts && !m_options.sends)
					return false;
				const auto found = m_project.channels.find(track.channel);
				if (found == m_project.channels.end())
					return false;
				const Channel& channel = found->second;
				if (m_options.inserts &&
					((!channel.modifiers.bypass && !(channel.modifiers == midi::Modifiers())) ||
						activeEffects(channel.midiInserts, true)))
					return true;
				return m_options.sends && activeEffects(channel.midiSends, false);
			}

			// By how many samples the file has a track's events later, or earlier: its delay, if the option is on.
			time::Samples delayOf(ObjectId track) const
			{
				const auto channel = m_project.channels.find(m_project.trackById.at(track).channel);
				return m_options.delay && channel != m_project.channels.end() ? delaySamples(m_project, channel->second)
																			  : 0;
			}

			// The end of the track's content in the range, as addPart records it, or later if a negative delay holds
			// notes at the project's start.
			Ticks contentEnd(const engine::Track& track) const
			{
				Ticks end = m_options.start;
				for (const auto& [id, part] : m_project.midiParts)
					if (part.track == track.id && !part.mute)
					{
						const time::Samples delay = delayOf(track.id);
						const Ticks written = time::toTicks(part.position, m_project.tempo, m_project.sampleRate);
						const Ticks writtenEnd =
							time::toTicks(time::Position{part.position.base, part.position.value + part.length},
								m_project.tempo, m_project.sampleRate);
						const Ticks partStart = std::max<Ticks>(delayedTicks(m_project, written, delay), 0);
						// A note held at the start plays for up to the part's length.
						const Ticks partEnd = delayedTicks(m_project, writtenEnd, noteDelay(m_project, written, delay));
						if (partEnd > m_options.start && partStart < m_options.end)
							end = std::max(end, std::min(partEnd, m_options.end));
					}
				return end;
			}

			// The track's parts as playback plays them through its MIDI modifiers, inserts and sends, as midi.merge
			// writes them.
			std::vector<MidiPart> mergedParts(const engine::Track& track)
			{
				const Ticks endTick = contentEnd(track);
				if (endTick <= m_options.start)
					return {};
				if (!m_working)
					m_working.emplace(m_project);
				Project& working = *m_working;
				midi::MergeSettings settings;
				settings.start = m_project.tempo.toSamples(m_options.start, m_project.sampleRate);
				settings.end = m_project.tempo.toSamples(endTick, m_project.sampleRate) + 1;
				settings.tracks = {track.id};
				settings.includeInserts = m_options.inserts;
				settings.includeSends = m_options.sends;
				settings.includeDelay = m_options.delay;
				const midi::PartChanges changes = midi::merge(working, settings);
				std::vector<MidiPart> parts;
				for (const ObjectId id : changes.addedParts)
				{
					MidiPart copy = working.midiParts.at(id);
					const Ticks partStart = time::toTicks(copy.position, m_project.tempo, m_project.sampleRate);
					if (partStart >= endTick)
						continue;
					copy.position = {time::TimeBase::Musical, partStart};
					copy.length = endTick - partStart;
					parts.push_back(std::move(copy));
				}
				return parts;
			}

			void addInspectorPatch(const engine::Track& track, Content& content) const
			{
				const auto found = m_project.channels.find(track.channel);
				if (found == m_project.channels.end())
					return;
				const Channel& channel = found->second;
				const std::optional<int> programNumber = channel.program;
				if (!programNumber.has_value())
					return;
				Controller program;
				program.type = ControllerType::Program;
				program.number = static_cast<uint16_t>(programNumber.value());
				const std::optional<int> bank = channel.bank;
				program.value = bank.has_value() ? static_cast<uint32_t>(bank.value()) : g_noBank;
				program.channel = static_cast<uint8_t>(channel.midiChannel.value_or(0));
				addController(program, 0, content.events);
			}

			void addInspectorVolumePan(const engine::Track& track, Content& content) const
			{
				const auto found = m_project.channels.find(track.channel);
				if (found == m_project.channels.end())
					return;
				const Channel& channel = found->second;
				const auto channelBits = static_cast<uint8_t>(channel.midiChannel.value_or(0));
				for (const auto& [number, value] : {std::pair{7, channel.midiVolume}, std::pair{10, channel.midiPan}})
				{
					if (!value.has_value())
						continue;
					Controller controller;
					controller.type = ControllerType::Control;
					controller.number = static_cast<uint16_t>(number);
					controller.value = midi::controllerFromMidi1(static_cast<uint8_t>(value.value()));
					controller.channel = channelBits;
					addController(controller, 0, content.events);
				}
			}

			void addAutomation(const engine::Track& track, Content& content) const
			{
				const std::optional<int> own = midi::trackMidiChannel(m_project, track.id);
				for (const auto& [id, lane] : m_project.automation)
				{
					if (lane.track != track.id || !readsAutomation(lane, m_project.automationSettings) ||
						lane.points.empty())
						continue;
					std::optional<ControllerType> type;
					if (lane.target.type == AutomationTargetType::Controller)
						type = ControllerType::Control;
					else if (lane.target.type == AutomationTargetType::PitchBend)
						type = ControllerType::PitchBend;
					else if (lane.target.type == AutomationTargetType::ChannelPressure)
						type = ControllerType::ChannelPressure;
					else if (lane.target.type == AutomationTargetType::PolyPressure)
						type = ControllerType::PolyPressure;
					if (!type.has_value())
						continue;
					const auto tickOf = [this](const AutomationPoint* point)
					{ return time::toTicks(point->position, m_project.tempo, m_project.sampleRate); };
					std::vector<const AutomationPoint*> points;
					points.reserve(lane.points.size());
					for (const auto& [pointId, point] : lane.points)
						points.push_back(&point);
					std::stable_sort(points.begin(), points.end(),
						[tickOf](const AutomationPoint* a, const AutomationPoint* b) { return tickOf(a) < tickOf(b); });
					for (const AutomationPoint* point : points)
					{
						const Ticks at = tickOf(point);
						if (!inRange(at))
							continue;
						Controller controller;
						controller.type = type.value();
						controller.number =
							type.value() == ControllerType::Control || type.value() == ControllerType::PolyPressure
							? lane.target.number
							: 0;
						controller.value = midi::controllerFromUnit(point->value);
						controller.channel =
							static_cast<uint8_t>(own.has_value() ? own.value() : static_cast<int>(lane.target.channel));
						addController(controller, toFile(at), content.events);
					}
				}
			}

			Content trackContent(const engine::Track& track)
			{
				Content content;
				content.events.push_back({Rank::Meta, metaText(0, g_metaTrackName, track.name)});
				if (m_options.inspectorPatch)
					addInspectorPatch(track, content);
				if (m_options.inspectorVolumePan)
					addInspectorVolumePan(track, content);
				if (m_options.automation)
					addAutomation(track, content);
				if (usesEffects(track))
				{
					for (const MidiPart& part : mergedParts(track))
						addPart(part, content);
					return content;
				}
				std::vector<const MidiPart*> parts;
				for (const auto& [id, part] : m_project.midiParts)
					if (part.track == track.id)
						parts.push_back(&part);
				const auto start = [this](const MidiPart* part)
				{ return time::toTicks(part->position, m_project.tempo, m_project.sampleRate); };
				std::stable_sort(parts.begin(), parts.end(),
					[&start](const MidiPart* a, const MidiPart* b) { return start(a) < start(b); });
				for (const MidiPart* part : parts)
				{
					const std::optional<MidiPart> dynamics = midi::playedDynamics(m_project, *part);
					addPart(dynamics.has_value() ? *dynamics : *part, content, delayOf(track.id));
				}
				return content;
			}

			// The part's events, later by delay samples (delayOf), as playback plays them: from the project's start on,
			// notes with their length and controllers as startAtZero has them.
			void addPart(const MidiPart& part, Content& content, time::Samples delay = 0)
			{
				// A muted part's events don't play (reference manual p. 276), so the file leaves them out.
				if (part.mute)
					return;
				const time::TempoMap& tempo = m_project.tempo;
				const Ticks partStart = time::toTicks(part.position, tempo, m_project.sampleRate);
				const Ticks partEnd = time::toTicks(
					time::Position{part.position.base, part.position.value + part.length}, tempo, m_project.sampleRate);
				const auto endsAt = [this](Ticks from, Ticks to)
				{
					if (to > m_options.start && from < m_options.end)
						m_lastPartEnd = std::max(m_lastPartEnd, std::min(to, m_options.end));
				};
				endsAt(delayedTicks(m_project, partStart, delay), delayedTicks(m_project, partEnd, delay));

				std::vector<const Note*> notes;
				notes.reserve(part.notes.size());
				for (const auto& [id, note] : part.notes)
					notes.push_back(&note);
				std::stable_sort(notes.begin(), notes.end(), [](const Note* a, const Note* b)
					{ return std::tie(a->position, a->pitch) < std::tie(b->position, b->pitch); });
				// The notes that play, for poly pressure ramps to sound only while a note of their pitch plays (#2550).
				struct HeldNote
				{
					Ticks start;
					Ticks end;
					uint8_t pitch;
					uint8_t channel;
				};
				std::vector<HeldNote> held;
				for (const Note* note : notes)
				{
					// With its mute, play probability and velocity variance applied, as merge does (pp. 1171, 1173):
					// what playback plays, which a file can't hold.
					const Ticks written = partStart + note->position;
					const time::Samples by = noteDelay(m_project, written, delay);
					const Ticks at =
						std::max<Ticks>(delayedTicks(m_project, written, by), 0); // between samples, below 0
					if (written >= partEnd || !inRange(at) || !midi::notePlays(*note, part.id))
						continue;
					const Ticks ends =
						std::min(delayedTicks(m_project, std::min(written + note->length, partEnd), by), m_options.end);
					if (delay < 0)
						endsAt(at, ends); // a note held at the project's start can go on after its part
					const int64_t on = toFile(at);
					content.notes.push_back(
						{on, std::max(toFile(ends), on + 1), static_cast<uint8_t>(note->channel & 0x0FU), note->pitch,
							midi::noteOnVelocityToMidi1(midi::playedVelocity(*note, part.id)),
							midi::velocityToMidi1(note->releaseVelocity)});
					held.push_back({at, ends, note->pitch, static_cast<uint8_t>(note->channel & 0x0FU)});
					// A note's syllable is a lyric event at its start (#1860), as the import reads one back.
					if (const std::string typed = lyricTyped(note->lyric); !typed.empty())
						content.events.push_back(
							{Rank::Other, metaEvent(on, g_metaLyric, {typed.begin(), typed.end()})});
				}
				const auto heldAt = [&held](const Controller& controller, Ticks at)
				{
					if (controller.type != ControllerType::PolyPressure)
						return true;
					return std::any_of(held.begin(), held.end(),
						[&controller, at](const HeldNote& note)
						{
							return static_cast<uint16_t>(note.pitch) == controller.number &&
								note.channel == (controller.channel & 0x0FU) && note.start <= at && at < note.end;
						});
				};

				std::vector<const Controller*> ordered;
				ordered.reserve(part.controllers.size());
				for (const auto& [id, controller] : part.controllers)
					ordered.push_back(&controller);
				std::stable_sort(ordered.begin(), ordered.end(),
					[](const Controller* a, const Controller* b) { return a->position < b->position; });
				std::map<std::tuple<ControllerType, uint16_t, uint8_t>, std::pair<const Controller*, Ticks>> previous;
				std::vector<Controller> played; // at project ticks, below 0 before the project's start
				const auto plays = [&played](Controller controller, Ticks at)
				{
					controller.position = at;
					played.push_back(std::move(controller));
				};
				const Ticks playedEnd = delayedTicks(m_project, partEnd, delay);
				for (const Controller* controller : ordered)
				{
					// A muted event plays nothing (reference manual p. 276); it is no ramp's source either.
					if (controller->muted)
						continue;
					const Ticks written = partStart + controller->position;
					const Ticks at = delayedTicks(m_project, written, delay);
					if (canCurve(controller->type))
					{
						const auto key = std::make_tuple(controller->type, controller->number, controller->channel);
						const auto found = previous.find(key);
						if (found != previous.end() && controller->curve == ControllerCurve::Ramp &&
							at > found->second.second && written < partEnd)
						{
							const Ticks fromAt = found->second.second;
							const Controller& from = *found->second.first;
							const int64_t span = at - fromAt;
							uint32_t last = midi::curveMidi1Value(controller->type, from.value);
							for (Ticks rampAt = fromAt + g_rampStep; rampAt < at; rampAt += g_rampStep)
							{
								const Ticks sent = std::max<Ticks>(rampAt, 0);
								if (rampAt >= playedEnd || !inRange(sent) || !heldAt(*controller, sent))
									continue;
								Controller point = *controller;
								point.value = midi::rampValue(from.value, controller->value,
									static_cast<double>(rampAt - fromAt) / static_cast<double>(span), controller->bend);
								const uint32_t midi1 = midi::curveMidi1Value(point.type, point.value);
								if (midi1 == last)
									continue;
								last = midi1;
								plays(std::move(point), rampAt);
							}
						}
						previous[key] = {controller, at};
					}
					if (written >= partEnd || !inRange(std::max<Ticks>(at, 0)))
						continue;
					plays(*controller, at);
				}
				if (delay < 0)
					midi::startAtZero(
						played, [](auto& each) -> auto& { return each; },
						[](const Controller&) { return uint64_t{0}; });
				for (const Controller& controller : played)
					addController(controller, toFile(controller.position), content.events);
			}

			static void addController(const Controller& controller, int64_t tick, std::vector<Ranked>& events)
			{
				const auto channelBits = static_cast<uint8_t>(controller.channel & 0x0FU);
				const auto status = [channelBits](uint8_t kind) { return static_cast<uint8_t>(kind | channelBits); };
				const auto number = static_cast<uint8_t>(controller.number); // a control change's, pitch or program
				switch (controller.type)
				{
				case ControllerType::Control:
					events.push_back(
						channel(tick, Rank::Other, status(0xB0), number, midi::controllerToMidi1(controller.value)));
					break;
				case ControllerType::PitchBend:
				{
					const uint16_t bend = midi::pitchBendToMidi1(controller.value);
					events.push_back(channel(tick, Rank::Other, status(0xE0), static_cast<uint8_t>(bend & 0x7FU),
						static_cast<uint8_t>(bend >> 7)));
					break;
				}
				case ControllerType::ChannelPressure:
					events.push_back(
						channel(tick, Rank::Other, status(0xD0), midi::controllerToMidi1(controller.value)));
					break;
				case ControllerType::PolyPressure:
					events.push_back(
						channel(tick, Rank::Other, status(0xA0), number, midi::controllerToMidi1(controller.value)));
					break;
				case ControllerType::Program:
					if (controller.value <= g_maxBank)
					{
						events.push_back(channel(tick, Rank::Other, status(0xB0), g_bankSelect,
							static_cast<uint8_t>(controller.value >> 7)));
						events.push_back(channel(tick, Rank::Other, status(0xB0), g_bankSelectLsb,
							static_cast<uint8_t>(controller.value & 0x7FU)));
					}
					events.push_back(channel(tick, Rank::Other, status(0xC0), number));
					break;
				case ControllerType::SysEx:
					if (controller.data.size() >= 2)
					{
						Event event;
						event.tick = tick;
						event.status = g_statusSysEx;
						event.data.assign(controller.data.begin() + 1, controller.data.end());
						events.push_back({Rank::Other, std::move(event)});
					}
					break;
				case ControllerType::Articulation: // MIDI files have no articulations
				case ControllerType::Dynamics:     // nor dynamics but as their track's mapping plays them (addPart)
					break;
				case ControllerType::Text: // ranked as the events around them, so that a type 0 file has them too
					events.push_back({Rank::Other, metaEvent(tick, g_metaText, controller.data)});
					break;
				case ControllerType::Lyrics:
					events.push_back({Rank::Other, metaEvent(tick, g_metaLyric, controller.data)});
					break;
				case ControllerType::Smf:
					events.push_back({Rank::Other, metaEvent(tick, number, controller.data)});
					break;
				case ControllerType::Registered:
				case ControllerType::Assignable:
					for (const auto& [control, value] : midi::parameterControls(
							 controller.type == ControllerType::Registered, controller.number, controller.value))
						events.push_back(channel(tick, Rank::Other, status(0xB0), control, value));
					break;
				}
			}

			const Project& m_project;
			const ExportOptions& m_options;
			Ticks m_lastPartEnd = 0;
			std::optional<Project> m_working; // a copy for midi.merge, when effects play
		};

		// Appends a code point below U+10000.
		void appendUtf8(std::string& text, uint32_t codePoint)
		{
			const auto add = [&text](uint32_t byte) { text += static_cast<char>(static_cast<uint8_t>(byte)); };
			if (codePoint < 0x80)
			{
				add(codePoint);
			}
			else if (codePoint < 0x800)
			{
				add(0xC0U | (codePoint >> 6));
				add(0x80U | (codePoint & 0x3FU));
			}
			else
			{
				add(0xE0U | (codePoint >> 12));
				add(0x80U | ((codePoint >> 6) & 0x3FU));
				add(0x80U | (codePoint & 0x3FU));
			}
		}

		// Windows-1252's characters for bytes 0x80-0x9F; 0 where it has none. From 0xA0 on, it is Latin-1, whose
		// bytes are their code points.
		constexpr std::array<uint16_t, 32> g_windows1252 = {0x20AC, 0, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
			0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0, 0x017D, 0, 0, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013,
			0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0, 0x017E, 0x0178};
		constexpr uint32_t g_replacementCharacter = 0xFFFD;

		// A text meta event's text as UTF-8. The standard leaves the encoding open: text that is valid UTF-8 stays as
		// it is, anything else is read as Windows-1252, the superset of Latin-1 that most such files use.
		std::string fileText(const std::vector<uint8_t>& bytes)
		{
			if (std::string valid(bytes.begin(), bytes.end()); text::isUtf8(valid))
				return valid;
			std::string text;
			text.reserve(bytes.size() * 2);
			for (const uint8_t byte : bytes)
			{
				if (byte >= 0x80 && byte < 0xA0)
				{
					const uint16_t mapped = g_windows1252.at(byte - 0x80U);
					appendUtf8(text, mapped != 0 ? mapped : g_replacementCharacter);
				}
				else
				{
					appendUtf8(text, byte);
				}
			}
			return text;
		}

		// The tick of a file track's end-of-track event, at least its last event's.
		int64_t trackEnd(const midifile::Track& track)
		{
			return std::max(track.end, track.events.empty() ? int64_t{0} : track.events.back().tick);
		}

		// Reads one file track's channel events into tracks: one, or one per channel for type 0. Positions start at
		// offset, in project ticks.
		class TrackReader
		{
		public:
			// conductor: a type 1 file's first track, which makes no track of nothing but text and SMF events.
			TrackReader(int ticksPerQuarter, bool byChannel, bool conductor, Ticks offset)
				: m_ticksPerQuarter(ticksPerQuarter), m_byChannel(byChannel), m_conductor(conductor), m_offset(offset)
			{
			}

			void read(const midifile::Track& track)
			{
				for (const Event& event : track.events)
				{
					if (event.status == g_statusMeta && event.meta == g_metaTrackName && !m_hasName)
					{
						m_name = fileText(event.data);
						m_hasName = true;
					}
					else if (event.status == g_statusSysEx || event.status == g_statusSysExContinue)
					{
						sysEx(event);
					}
					else if (event.status == g_statusMeta && (event.meta == g_metaText || event.meta == g_metaLyric))
					{
						Controller controller;
						controller.position = toProject(event.tick);
						controller.type = event.meta == g_metaText ? ControllerType::Text : ControllerType::Lyrics;
						const std::string text = fileText(event.data);
						controller.data.assign(text.begin(), text.end());
						target(0).controllers.push_back(std::move(controller));
					}
					else if (event.status == g_statusMeta && event.meta < 0x80 && event.meta != g_metaEndOfTrack &&
						event.meta != g_metaTempo && event.meta != g_metaTimeSignature && event.meta != g_metaMarker)
					{
						// A track name after the first (the first is the track's name, as above) is an SMF event like
						// any other; the end of track isn't an event, and the tempo, time signature and marker events
						// are read as tempo, signatures and markers elsewhere in this file.
						Controller controller;
						controller.position = toProject(event.tick);
						controller.type = ControllerType::Smf;
						controller.number = event.meta;
						controller.data = event.data;
						target(0).controllers.push_back(std::move(controller));
					}
					else if (event.status >= 0x80 && event.status < 0xF0)
					{
						channelMessage(event);
					}
				}
				const int64_t end = trackEnd(track);
				for (uint8_t c = 0; c < 16; ++c)
				{
					flushBank(c);
					m_parameters.at(c) = Parameter{};
				}
				// Parameter number control changes that a data entry took up, last first so the indices hold.
				for (auto& [key, taken] : m_taken)
				{
					std::vector<Controller>& controllers = m_tracks[key].controllers;
					std::sort(taken.rbegin(), taken.rend());
					for (const size_t index : taken)
						controllers.erase(controllers.begin() + static_cast<std::ptrdiff_t>(index));
				}
				m_taken.clear();
				for (const auto& [key, open] : m_open)
					for (const Open& note : open)
						finish(key.first, key.second, note, end, g_defaultReleaseVelocity);
				m_open.clear();
			}

			// The tracks read, in channel order for type 0.
			std::vector<ImportedTrack> take()
			{
				const auto textOnly = [](const ImportedTrack& track)
				{
					return track.notes.empty() &&
						std::all_of(track.controllers.begin(), track.controllers.end(),
							[](const Controller& controller) { return isMeta(controller.type); });
				};
				// Read by channel, the text goes to channel 1's track: without more there, to the next channel's.
				if (m_byChannel && m_tracks.size() > 1 && m_tracks.begin()->first == 0 &&
					textOnly(m_tracks.begin()->second))
				{
					std::vector<Controller>& text = m_tracks.begin()->second.controllers;
					std::vector<Controller>& next = std::next(m_tracks.begin())->second.controllers;
					next.insert(next.begin(), text.begin(), text.end());
					std::stable_sort(next.begin(), next.end(),
						[](const Controller& a, const Controller& b) { return a.position < b.position; });
					m_tracks.erase(m_tracks.begin());
				}
				std::vector<ImportedTrack> tracks;
				for (auto& [key, track] : m_tracks)
				{
					// A conductor track's text and SMF events alone make no track; a lyrics track does.
					if (m_conductor && textOnly(track))
						continue;
					if (m_byChannel)
					{
						const std::string channel = "Channel " + std::to_string(key + 1);
						track.name = m_name.empty() ? channel : m_name + " (" + channel + ")";
					}
					else
					{
						track.name = m_name;
					}
					tracks.push_back(std::move(track));
				}
				return tracks;
			}

		private:
			struct Open
			{
				int64_t tick = 0;
				uint8_t velocity = 0;
			};

			struct PendingBank
			{
				int64_t tick = 0;
				std::optional<uint8_t> msb;
				std::optional<uint8_t> lsb;
			};

			// A channel's registered (RPN) or assignable (NRPN) parameter that its control changes selected, and its
			// data entry value's 14 bits.
			struct Parameter
			{
				bool registered = false;
				std::optional<uint8_t> msb;
				std::optional<uint8_t> lsb;
				uint8_t dataMsb = 0;
				uint8_t dataLsb = 0;
				std::optional<size_t> last; // the controller the last data entry made, at lastTick
				int64_t lastTick = 0;
				std::vector<size_t> unused; // the selecting control changes no data entry took up yet, in the track
			};

			// Parameter number (101 and 100, or 99 and 98) and data entry (6 and 38) control changes as registered
			// and assignable controller events (#737), as the export writes them: each data entry for a selected
			// parameter is its value then, the LSB at the MSB's tick completing the MSB's event. Whether it took the
			// control change.
			bool parameterControl(uint8_t channel, const Event& event)
			{
				Parameter& parameter = m_parameters.at(channel);
				const uint8_t control = event.data1;
				if (control >= 98 && control <= 101)
				{
					const bool registered = control >= 100;
					if (registered != parameter.registered)
						parameter = Parameter{registered, {}, {}, 0, 0, {}, 0, std::move(parameter.unused)};
					(control % 2 == 1 ? parameter.msb : parameter.lsb) = event.data2;
					parameter.last.reset();
					// Added as read, so they keep their file order; a data entry takes them out at the track's end.
					addController(
						channel, event.tick, ControllerType::Control, control, midi::controllerFromMidi1(event.data2));
					parameter.unused.push_back(target(channel).controllers.size() - 1);
					return true;
				}
				if ((control != 6 && control != 38) || !parameter.msb || !parameter.lsb)
					return false;
				(control == 6 ? parameter.dataMsb : parameter.dataLsb) = event.data2;
				if (control == 6)
					parameter.dataLsb = 0;
				const uint32_t value = midi::scaleUp((uint32_t{parameter.dataMsb} << 7U) | parameter.dataLsb, 14, 32);
				std::vector<size_t>& taken = m_taken[m_byChannel ? channel : 0];
				taken.insert(taken.end(), parameter.unused.begin(), parameter.unused.end());
				parameter.unused.clear();
				std::vector<Controller>& controllers = target(channel).controllers;
				if (control == 38 && parameter.last && parameter.lastTick == event.tick)
				{
					controllers.at(*parameter.last).value = value;
					return true;
				}
				Controller controller;
				controller.position = toProject(event.tick);
				controller.type = parameter.registered ? ControllerType::Registered : ControllerType::Assignable;
				controller.number = static_cast<uint16_t>((uint32_t{*parameter.msb} << 7U) | *parameter.lsb);
				controller.value = value;
				controller.channel = channel;
				controllers.push_back(std::move(controller));
				parameter.last = controllers.size() - 1;
				parameter.lastTick = event.tick;
				return true;
			}

			Ticks toProject(int64_t tick) const
			{
				return m_offset + rescale(tick, m_ticksPerQuarter, g_ticksPerQuarter);
			}

			ImportedTrack& target(uint8_t channel) { return m_tracks[m_byChannel ? channel : 0]; }

			void addController(uint8_t channel, int64_t tick, ControllerType type, uint8_t number, uint32_t value)
			{
				Controller controller;
				controller.position = toProject(tick);
				controller.type = type;
				controller.number = number;
				controller.value = value;
				controller.channel = channel;
				target(channel).controllers.push_back(std::move(controller));
			}

			void finish(uint8_t channel, uint8_t pitch, const Open& open, int64_t off, uint16_t releaseVelocity)
			{
				Note note;
				note.position = toProject(open.tick);
				note.length = std::max<Ticks>(1, toProject(off) - note.position);
				note.pitch = pitch;
				note.velocity = midi::velocityFromMidi1(open.velocity);
				note.releaseVelocity = releaseVelocity;
				note.channel = channel;
				target(channel).notes.push_back(note);
			}

			// Bank select that no program change took up stays as controllers.
			void flushBank(uint8_t channel)
			{
				std::optional<PendingBank>& pending = m_bank[channel];
				if (!pending)
					return;
				if (pending->msb)
					addController(channel, pending->tick, ControllerType::Control, g_bankSelect,
						midi::controllerFromMidi1(*pending->msb));
				if (pending->lsb)
					addController(channel, pending->tick, ControllerType::Control, g_bankSelectLsb,
						midi::controllerFromMidi1(*pending->lsb));
				pending.reset();
			}

			void channelMessage(const Event& event)
			{
				const auto channel = static_cast<uint8_t>(event.status & 0x0FU);
				const auto kind = static_cast<uint8_t>(event.status & 0xF0U);
				std::optional<PendingBank>& pending = m_bank[channel];
				const bool bankSelect = kind == 0xB0 && (event.data1 == g_bankSelect || event.data1 == g_bankSelectLsb);
				const bool takesBank = bankSelect || kind == 0xC0;
				if (pending && (!takesBank || pending->tick != event.tick))
					flushBank(channel);

				switch (kind)
				{
				case 0x90:
					if (event.data2 != 0)
					{
						m_open[{channel, event.data1}].push_back({event.tick, event.data2});
						break;
					}
					noteOff(channel, event.data1, event.tick, 64); // a note-on with velocity 0 is a note-off
					break;
				case 0x80:
					noteOff(channel, event.data1, event.tick, event.data2);
					break;
				case 0xA0:
					addController(channel, event.tick, ControllerType::PolyPressure, event.data1,
						midi::controllerFromMidi1(event.data2));
					break;
				case 0xB0:
					if (bankSelect)
					{
						if (!pending)
							pending = PendingBank{event.tick, {}, {}};
						(event.data1 == g_bankSelect ? pending->msb : pending->lsb) = event.data2;
						break;
					}
					if (parameterControl(channel, event))
						break;
					addController(channel, event.tick, ControllerType::Control, event.data1,
						midi::controllerFromMidi1(event.data2));
					break;
				case 0xC0:
				{
					uint32_t bank = g_noBank;
					if (pending && pending->msb)
					{
						bank = (static_cast<uint32_t>(*pending->msb) << 7) | pending->lsb.value_or(0);
						pending.reset();
					}
					else
					{
						flushBank(channel);
					}
					addController(channel, event.tick, ControllerType::Program, event.data1, bank);
					break;
				}
				case 0xD0:
					addController(channel, event.tick, ControllerType::ChannelPressure, 0,
						midi::controllerFromMidi1(event.data1));
					break;
				default: // 0xE0
					addController(channel, event.tick, ControllerType::PitchBend, 0,
						midi::pitchBendFromMidi1(static_cast<uint16_t>(event.data1 | (event.data2 << 7))));
					break;
				}
			}

			void noteOff(uint8_t channel, uint8_t pitch, int64_t tick, uint8_t velocity)
			{
				const auto found = m_open.find({channel, pitch});
				if (found == m_open.end() || found->second.empty())
					return; // a note-off without a note: nothing to end
				std::deque<Open>& open = found->second;
				finish(channel, pitch, open.front(), tick, midi::velocityFromMidi1(velocity));
				open.pop_front();
			}

			// A SysEx message, possibly sent in packets: an 0xF0 packet without the closing 0xF7, then 0xF7 packets
			// up to the one that ends with it. 0xF7 packets outside a message are raw MIDI data, which has no place in
			// the project. Messages with data bytes above 127 are left out.
			void sysEx(const Event& event)
			{
				if (event.status == g_statusSysEx)
				{
					m_sysEx.assign(1, g_statusSysEx);
					m_sysExTick = event.tick;
				}
				else if (m_sysEx.empty())
				{
					return;
				}
				m_sysEx.insert(m_sysEx.end(), event.data.begin(), event.data.end());
				if (m_sysEx.back() != 0xF7)
					return;
				const bool valid =
					std::all_of(m_sysEx.begin() + 1, m_sysEx.end() - 1, [](uint8_t byte) { return byte < 0x80; });
				if (valid && m_sysEx.size() >= 2)
				{
					Controller controller;
					controller.position = toProject(m_sysExTick);
					controller.type = ControllerType::SysEx;
					controller.data = m_sysEx;
					target(0).controllers.push_back(std::move(controller));
				}
				m_sysEx.clear();
			}

			int m_ticksPerQuarter;
			bool m_byChannel;
			bool m_conductor;
			Ticks m_offset;
			std::string m_name;
			bool m_hasName = false;
			std::map<int, ImportedTrack> m_tracks;
			std::map<std::pair<uint8_t, uint8_t>, std::deque<Open>> m_open; // by channel and pitch, oldest first
			std::array<std::optional<PendingBank>, 16> m_bank;
			std::array<Parameter, 16> m_parameters;
			std::map<int, std::vector<size_t>> m_taken; // by track like m_tracks: controllers a data entry took up
			std::vector<uint8_t> m_sysEx;
			int64_t m_sysExTick = 0;
		};

		constexpr double g_defaultBpm = 120.0;

		// Type 2 sequences that would start later are left out, so that positions stay far inside 64 bits: a track
		// is shorter than g_maxTick file ticks, which is less than 2^53 project ticks at any resolution.
		constexpr Ticks g_lastSequenceStart = Ticks{1} << 53;

		// A tempo meta event's tempo, kept in the project's range; none for other events and invalid tempos.
		std::optional<double> tempoOf(const Event& event)
		{
			const std::vector<uint8_t>& data = event.data;
			if (event.status != g_statusMeta || event.meta != g_metaTempo || data.size() < 3)
				return std::nullopt;
			const uint32_t microseconds = (uint32_t{data[0]} << 16) | (uint32_t{data[1]} << 8) | data[2];
			if (microseconds == 0)
				return std::nullopt;
			return std::clamp(g_microsecondsPerMinute / microseconds, time::g_minBpm, time::g_maxBpm);
		}

		// A time signature meta event's signature; none for other events and signatures the project can't hold.
		std::optional<time::TimeSignature> signatureOf(const Event& event)
		{
			const std::vector<uint8_t>& data = event.data;
			if (event.status != g_statusMeta || event.meta != g_metaTimeSignature || data.size() < 2 || data[0] == 0 ||
				data[1] > 4)
				return std::nullopt;
			return time::TimeSignature{data[0], 1 << data[1]};
		}

		// Signature changes, added by position, each moved to the first bar start at or after it. Each bar is worked
		// out from the last change, so this takes linear time.
		class SignatureBuilder
		{
		public:
			void add(Ticks at, const time::TimeSignature& signature)
			{
				const int64_t bar = barFrom(at);
				time::SignatureChange& last = m_changes.back();
				if (bar == last.bar)
				{
					last.signature = signature;
					return;
				}
				if (last.signature == signature)
					return;
				m_start += (bar - last.bar) * barLength(last.signature);
				m_changes.push_back({bar, signature});
			}

			// The first bar start at or after at, which is at least the position of the last change added.
			Ticks nextBarStart(Ticks at) const
			{
				const time::SignatureChange& last = m_changes.back();
				return m_start + ((barFrom(at) - last.bar) * barLength(last.signature));
			}

			time::SignatureMap map() const { return time::SignatureMap(m_changes); }

			// Native events keep their patterns and explicit boundaries, even when their signatures are equal.
			// A restoration without a native event need not add a boundary when its pattern already holds.
			void keep(Ticks at, time::SignatureChange change, bool nativeEvent = true)
			{
				const int64_t bar = barFrom(at);
				time::SignatureChange& last = m_changes.back();
				if (!nativeEvent && last.signature == change.signature && last.clickPattern == change.clickPattern)
					return;
				change.bar = bar;
				if (bar == last.bar)
				{
					last = std::move(change);
					return;
				}
				m_start += (bar - last.bar) * barLength(last.signature);
				m_changes.push_back(std::move(change));
			}

			// Starts with the native events at or before until; an unchanged signature at until keeps its pattern.
			void seed(const time::SignatureMap& bars, Ticks until)
			{
				for (const time::SignatureChange& change : bars.changes())
					if (bars.barStart(change.bar) <= until)
						keep(bars.barStart(change.bar), change);
			}

		private:
			static Ticks barLength(const time::TimeSignature& signature)
			{
				return Ticks{signature.numerator} * 4 * g_ticksPerQuarter / signature.denominator;
			}

			// The first bar at or after at. A position before the last change's bar start goes to that bar: it is
			// after the bar start before, since that change was moved there from a position at or before at.
			int64_t barFrom(Ticks at) const
			{
				const time::SignatureChange& last = m_changes.back();
				if (at <= m_start)
					return last.bar;
				const Ticks length = barLength(last.signature);
				return last.bar + ((at - m_start + length - 1) / length);
			}

			std::vector<time::SignatureChange> m_changes{{0, {}}};
			Ticks m_start = 0; // where the last change's bar starts
		};
	}

	File exportProject(const Project& project, const ExportOptions& options)
	{
		return Exporter(project, options).run();
	}

	Import importFile(const File& file, const ImportOptions& options)
	{
		const auto toProject = [&file](int64_t tick) { return rescale(tick, file.ticksPerQuarter, g_ticksPerQuarter); };

		// Where each file track starts. The tracks of a type 2 file are independent sequences: they go one after
		// another, each from the first bar start after the previous one's end.
		const bool sequences = file.format == 2;
		std::vector<Ticks> offsets(file.tracks.size(), options.start);
		if (sequences)
		{
			SignatureBuilder bars;
			bars.seed(options.signatures, options.start);
			Ticks start = options.start;
			for (size_t i = 0; i < file.tracks.size(); ++i)
			{
				if (start > g_lastSequenceStart)
				{
					offsets.resize(i);
					break;
				}
				offsets[i] = start;
				bars.add(start, time::TimeSignature{});
				for (const Event& event : file.tracks[i].events)
					if (const std::optional<time::TimeSignature> signature = signatureOf(event))
						bars.add(start + toProject(event.tick), *signature);
				start = bars.nextBarStart(start + toProject(trackEnd(file.tracks[i])));
			}
		}

		// A type 1 file's track after the first with nothing but markers and a name is a marker track of its own.
		const auto markerTrack = [&file, &options, &toProject](size_t index) -> std::optional<ImportedMarkerTrack>
		{
			if (file.format != 1 || index == 0)
				return std::nullopt;
			ImportedMarkerTrack track;
			for (const Event& event : file.tracks[index].events)
			{
				if (event.status != g_statusMeta)
					return std::nullopt;
				if (event.meta == g_metaTrackName)
				{
					track.name = fileText(event.data);
				}
				else if (event.meta == g_metaMarker)
				{
					Marker marker;
					marker.position = {time::TimeBase::Musical, options.start + toProject(event.tick)};
					marker.end = marker.position;
					marker.name = fileText(event.data);
					track.markers.push_back(std::move(marker));
				}
				else
				{
					return std::nullopt;
				}
			}
			if (track.markers.empty())
				return std::nullopt;
			return track;
		};

		// Tempo, signatures and markers from every other track, by position. The file, and each sequence, starts at
		// 120 BPM in 4/4 unless it sets its own.
		Import result;
		std::vector<std::pair<Ticks, double>> tempo;
		std::vector<std::pair<Ticks, time::TimeSignature>> signatures;
		if (!sequences)
		{
			tempo.emplace_back(options.start, g_defaultBpm);
			signatures.emplace_back(options.start, time::TimeSignature{});
		}
		for (size_t i = 0; i < offsets.size(); ++i)
		{
			if (sequences)
			{
				tempo.emplace_back(offsets[i], g_defaultBpm);
				signatures.emplace_back(offsets[i], time::TimeSignature{});
			}
			if (std::optional<ImportedMarkerTrack> markers = markerTrack(i))
			{
				result.markerTracks.push_back(std::move(*markers));
				continue;
			}
			for (const Event& event : file.tracks[i].events)
			{
				const Ticks at = offsets[i] + toProject(event.tick);
				if (const std::optional<double> bpm = tempoOf(event))
				{
					tempo.emplace_back(at, *bpm);
				}
				else if (const std::optional<time::TimeSignature> signature = signatureOf(event))
				{
					signatures.emplace_back(at, *signature);
				}
				else if (event.status == g_statusMeta && event.meta == g_metaMarker)
				{
					Marker marker;
					marker.position = {time::TimeBase::Musical, at};
					marker.end = marker.position;
					marker.name = fileText(event.data);
					result.markers.push_back(std::move(marker));
				}
			}
		}
		const auto byPosition = [](const auto& a, const auto& b) { return a.first < b.first; };
		std::stable_sort(tempo.begin(), tempo.end(), byPosition);
		std::stable_sort(signatures.begin(), signatures.end(), byPosition);
		std::stable_sort(result.markers.begin(), result.markers.end(),
			[](const Marker& a, const Marker& b) { return a.position.value < b.position.value; });

		// Where the file ends: the end of its last track.
		Ticks end = options.start;
		for (size_t i = 0; i < offsets.size(); ++i)
			end = std::max(end, offsets[i] + toProject(trackEnd(file.tracks[i])));

		// The project's tempo before the file's start stays. A ramp through the start ramps on up to the tick before
		// it, so that nothing before the start moves.
		const std::vector<time::TempoPoint>& projectTempo = options.tempo.points();
		std::vector<time::TempoPoint> points;
		for (const time::TempoPoint& point : projectTempo)
			if (point.position < options.start)
				points.push_back(point);
		if (points.empty())
			points.push_back({0, g_defaultBpm, false});
		const auto afterStart = std::find_if(projectTempo.begin(), projectTempo.end(),
			[&options](const time::TempoPoint& point) { return point.position >= options.start; });
		if (afterStart != projectTempo.end() && afterStart->ramp && options.start - 1 > points.back().position)
			points.push_back({options.start - 1, options.tempo.bpmAt(options.start - 1), true});
		for (const auto& [at, bpm] : tempo)
		{
			if (at == points.back().position)
				points.back().bpm = bpm;
			else if (bpm != points.back().bpm)
				points.push_back({at, bpm, false});
		}
		// Where the project's tempo changes after the start or the project has content after the file's end, it is
		// the project's again from the file's end on; otherwise the file's last tempo goes on, as in a new project.
		// Linear content keeps its samples, so it is compared with the file's end in the new tempo, which points
		// already holds up to the end; so is an audio event on a musical track, from its start in that tempo. One on a
		// linear track whose clip plays in musical mode ends at its start in ticks in that tempo plus its length.
		const time::TempoMap fileTempo(points);
		const time::Samples endSamples = fileTempo.toSamples(end, options.sampleRate);
		const bool keepsAfterEnd = options.contentEnd > end || options.contentEndSamples > endSamples ||
			std::any_of(options.audioEvents.begin(), options.audioEvents.end(),
				[&](const ImportOptions::AudioSpan& event)
				{ return fileTempo.toSamples(event.start, options.sampleRate) + event.length > endSamples; }) ||
			std::any_of(options.beatAudioEvents.begin(), options.beatAudioEvents.end(),
				[&](const ImportOptions::BeatSpan& event)
				{ return fileTempo.toTicks(event.start, options.sampleRate) + event.length > end; });
		const auto afterEnd = std::find_if(projectTempo.begin(), projectTempo.end(),
			[end](const time::TempoPoint& point) { return point.position > end; });
		if (keepsAfterEnd ||
			std::any_of(projectTempo.begin(), projectTempo.end(),
				[&options](const time::TempoPoint& point) { return point.position > options.start; }))
		{
			const double bpm = options.tempo.bpmAt(end);
			const bool rampsOn = afterEnd != projectTempo.end() && afterEnd->ramp;
			if (end == points.back().position)
				points.back().bpm = bpm;
			else if (bpm != points.back().bpm || rampsOn)
				points.push_back({end, bpm, false});
			points.insert(points.end(), afterEnd, projectTempo.end());
		}
		result.tempo = time::TempoMap(points);

		// The same for the signatures, each moved to the next bar start.
		SignatureBuilder bars;
		bars.seed(options.signatures, options.start);
		for (const auto& [at, signature] : signatures)
			bars.add(at, signature);
		const std::vector<time::SignatureChange> projectBars = options.signatures.changes();
		if (keepsAfterEnd ||
			std::any_of(projectBars.begin(), projectBars.end(), [&options](const time::SignatureChange& change)
				{ return options.signatures.barStart(change.bar) > options.start; }))
		{
			const bool nativeEnd = std::any_of(projectBars.begin(), projectBars.end(),
				[&](const time::SignatureChange& change) { return options.signatures.barStart(change.bar) == end; });
			bars.keep(end, {0, options.signatures.signatureAt(end), options.signatures.clickPatternAt(end)}, nativeEnd);
			for (const time::SignatureChange& change : projectBars)
				if (const Ticks at = options.signatures.barStart(change.bar); at > end)
					bars.keep(at, change);
		}
		result.signatures = bars.map();

		for (size_t i = 0; i < offsets.size(); ++i)
		{
			TrackReader reader(
				file.ticksPerQuarter, file.format == 0 && options.dissolve, file.format == 1 && i == 0, offsets[i]);
			reader.read(file.tracks[i]);
			for (ImportedTrack& imported : reader.take())
				result.tracks.push_back(std::move(imported));
		}
		return result;
	}

	PartSpan partSpan(const ImportedTrack& track, const time::SignatureMap& bars)
	{
		Ticks first = std::numeric_limits<Ticks>::max();
		Ticks last = 0;
		for (const Note& note : track.notes)
		{
			first = std::min(first, note.position);
			last = std::max(last, note.position + note.length);
		}
		for (const Controller& controller : track.controllers)
		{
			first = std::min(first, controller.position);
			last = std::max(last, controller.position + 1);
		}
		if (first > last)
			return {};
		const Ticks start = bars.barStart(bars.toBarsBeats(first).bar);
		const int64_t lastBar = bars.toBarsBeats(last).bar;
		const Ticks end = bars.barStart(lastBar) == last ? last : bars.barStart(lastBar + 1);
		return {start, end - start};
	}
}
