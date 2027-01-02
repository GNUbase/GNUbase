// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/document/rendersnapshot.h"

#include "engine/audio/automation.h"
#include "engine/audio/fades.h"
#include "engine/document/automationtrim.h"
#include "engine/document/chordpads.h"
#include "engine/document/chordtrack.h"
#include "engine/document/layered.h"
#include "engine/document/modulators.h"
#include "engine/document/pitchsegments.h"
#include "engine/document/serialize.h"
#include "engine/document/stripparameters.h"
#include "engine/document/warp.h"
#include "engine/dsp/dsp.h"
#include "engine/graph/events.h"
#include "engine/midi/articulationmaps.h"
#include "engine/midi/controllerlanes.h"
#include "engine/midi/drummaps.h"
#include "engine/midi/dynamics.h"
#include "engine/midi/hermode.h"
#include "engine/midi/midivalues.h"
#include "engine/midi/patterns.h"
#include "engine/midi/trackchannel.h"
#include "engine/midi/trackloop.h"
#include "engine/processors/builtin.h"
#include "engine/processors/drummachine.h"

#include <algorithm>
#include <array>
#include <bitset>
#include <cmath>
#include <cstddef>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	static_assert(g_decoderSideChainInput == g_maxSideChainInputs + g_maxModulators,
		"the decoder's side-chain input comes after the hosted instrument's and the modulators'");

	namespace
	{
		// An expression's bit in RenderNote::startsWith: tuning, pressure and brightness have MPE initial values.
		uint8_t initialBit(uint32_t type)
		{
			if (type == plugin::expressionId(plugin::NoteExpression::Tuning))
				return 1;
			if (type == plugin::expressionId(plugin::NoteExpression::Pressure))
				return 2;
			if (type == plugin::expressionId(plugin::NoteExpression::Brightness))
				return 4;
			return 0;
		}

		time::Samples toSamples(const Project& project, time::Position position)
		{
			return time::toSamples(position, project.tempo, project.sampleRate);
		}

		time::Samples toSamples(const Project& project, time::Ticks tick)
		{
			return project.tempo.toSamples(tick, project.sampleRate);
		}

		// The channel a note plays on: a sound slot's (#175), else its drum sound's (#129), else its track's, else
		// its own.
		uint8_t playedChannel(
			const Note& note, const DrumSound* sound, const SoundSlot* slot, std::optional<int> trackChannel)
		{
			if (slot != nullptr && slot->channel >= 0)
				return static_cast<uint8_t>(slot->channel);
			if (sound != nullptr && sound->channel >= 0)
				return static_cast<uint8_t>(sound->channel);
			return static_cast<uint8_t>(trackChannel.value_or(note.channel));
		}

		// A slot's Attack Compensation or Separation (p. 1271) in samples.
		time::Samples milliseconds(const Project& project, double value)
		{
			return std::llround(value * project.sampleRate / 1000.0);
		}

		// Solo Instrument (#1493, reference manual p. 1223): the pitches of the track's notes that Project::soloNotes
		// names, whose sounds alone play; none if it names none of the track's.
		std::bitset<g_drumSounds> soloedSounds(const Project& project, ObjectId track)
		{
			std::bitset<g_drumSounds> pitches;
			for (const auto& [partId, noteId] : project.soloNotes)
				if (const auto part = project.midiParts.find(partId);
					part != project.midiParts.end() && part->second.track == track)
					if (const auto note = part->second.notes.find(noteId); note != part->second.notes.end())
						pitches.set(note->second.pitch);
			return pitches;
		}

		// Solo Editor (reference manual pp. 693, 1191) silences the events of audio tracks outside the parts it solos,
		// and with a MIDI part among those the other MIDI parts: the audio part editor's solo leaves MIDI playing.
		bool soloes(const Project& project, bool midi)
		{
			return project.soloParts &&
				(!midi ||
					std::any_of(project.soloParts->begin(), project.soloParts->end(),
						[&project](ObjectId part) { return project.midiParts.count(part) != 0; }));
		}

		bool soloed(const Project& project, ObjectId part)
		{
			return project.soloParts && std::binary_search(project.soloParts->begin(), project.soloParts->end(), part);
		}

		// Lane solo (reference manual p. 227): what plays of the tracks with a soloed lane.
		class LaneSolo
		{
		public:
			explicit LaneSolo(const Project& project) : m_project(project)
			{
				for (const auto& [id, track] : project.trackById)
					if (!track.soloLanes.empty())
						m_lanes[id] = {track.soloLanes.begin(), track.soloLanes.end()};
				if (m_lanes.empty())
					return;
				// A lane past the track's last one, whose Solo no lane header shows, doesn't count.
				std::map<ObjectId, int> last;
				const auto add = [&last](ObjectId track, int lane) { last[track] = std::max(last[track], lane); };
				for (const auto& [id, event] : project.audioEvents)
					if (event.part == 0)
						add(event.track, event.lane);
				for (const auto& [id, part] : project.audioParts)
					add(part.track, part.lane);
				for (const auto& [id, part] : project.midiParts)
					add(part.track, part.lane);
				for (auto track = m_lanes.begin(); track != m_lanes.end();)
				{
					track->second.erase(track->second.upper_bound(last[track->first]), track->second.end());
					track = track->second.empty() ? m_lanes.erase(track) : std::next(track);
				}
			}

			bool plays(ObjectId track, int lane) const
			{
				const auto found = m_lanes.find(track);
				return found == m_lanes.end() || found->second.count(lane) != 0;
			}

			// Of an audio event in a part, the part's lane counts.
			bool plays(const AudioEvent& event) const
			{
				const auto part = m_project.audioParts.find(event.part);
				return plays(event.track, part == m_project.audioParts.end() ? event.lane : part->second.lane);
			}

			// A muted part plays on a soloed lane if it is a take in the background: event.toFront muted it, as an
			// unmuted part on another lane plays there.
			bool plays(const MidiPart& part) const
			{
				if (!part.mute || m_lanes.count(part.track) == 0)
					return !part.mute && plays(part.track, part.lane);
				const auto start = [this](const MidiPart& of) { return toSamples(m_project, of.position); };
				const auto end = [this](const MidiPart& of)
				{ return toSamples(m_project, {of.position.base, of.position.value + of.length}); };
				return plays(part.track, part.lane) &&
					std::any_of(m_project.midiParts.begin(), m_project.midiParts.end(),
						[&](const auto& entry)
						{
							const MidiPart& other = entry.second;
							return other.track == part.track && other.lane != part.lane && !other.mute &&
								start(other) < end(part) && start(part) < end(other);
						});
			}

		private:
			const Project& m_project;
			std::map<ObjectId, std::set<int>> m_lanes;
		};

		// Of the frozen tracks, whose freeze files have all their parts in one, those with a soloed part play.
		bool soloPlaysTrack(const Project& project, const Track& track)
		{
			const auto on = [&track](const auto& parts, ObjectId part)
			{
				const auto found = parts.find(part);
				return found != parts.end() && found->second.track == track.id;
			};
			return !soloes(project, track.type != TrackType::Audio) || !project.soloParts ||
				std::any_of(project.soloParts->begin(), project.soloParts->end(),
					[&](ObjectId part) { return on(project.midiParts, part) || on(project.audioParts, part); });
		}

		// A note that selects a sound slot (#175): where it starts in the project, where it plays (earlier by its
		// slot's Attack Compensation, with the track's delay, unclamped so that it orders the notes), its slot, the
		// channel it plays on and the add-on slots it plays besides (#1113).
		struct SlotNote
		{
			time::Ticks order = 0;
			time::Samples plays = 0;
			const SoundSlot* slot = nullptr;
			uint8_t channel = 0;
			uint8_t source = 0; // the channel it plays on but for its slot's: its track's, else its own (#1744)
			std::vector<const SoundSlot*> addOns;
			bool repeated = false; // as RenderNote::repeated, for its output events
		};

		// Whether the track's drum map plays a note of the pitch: not a muted sound's, nor while Solo Instrument
		// solos others (soloed).
		bool soundPlays(const DrumMap* drums, const std::bitset<g_drumSounds>& soloed, uint8_t pitch)
		{
			return drums == nullptr || (!drums->sounds.at(pitch).mute && (soloed.none() || soloed.test(pitch)));
		}

		// The notes of a part that select a sound slot: notes of probability 0, muted notes and notes a muted drum
		// sound or Solo Instrument silences select none, nor do those that aren't among only, if given.
		void addSlotNotes(const Project& project, const MidiPart& part, time::Ticks start, time::Ticks end,
			const ArticulationMap& map, const std::map<ObjectId, size_t>& slots, const DrumMap* drums,
			const std::bitset<g_drumSounds>& soloed, time::Samples delay, const std::set<ObjectId>* only,
			std::vector<SlotNote>& into)
		{
			const std::optional<int> trackChannel = midi::trackMidiChannel(project, part.track);
			const std::map<ObjectId, std::vector<size_t>> addOns = midi::addOnSlots(map, part);
			for (const auto& [id, note] : part.notes)
				if (note.position < end - start && slots.count(id) != 0 && !note.mute && note.probability > 0.0 &&
					soundPlays(drums, soloed, note.pitch) && (only == nullptr || only->count(id) != 0))
				{
					const SoundSlot& slot = map.slots.at(slots.at(id));
					std::vector<const SoundSlot*> added;
					if (const auto found = addOns.find(id); found != addOns.end())
						for (const size_t index : found->second)
							added.push_back(&map.slots.at(index));
					const time::Samples plays = toSamples(project, start + std::max<time::Ticks>(note.position, 0)) +
						delay - milliseconds(project, slot.attack);
					into.push_back(
						{start + note.position, plays, &slot, playedChannel(note, nullptr, &slot, trackChannel),
							playedChannel(note, nullptr, nullptr, trackChannel), std::move(added),
							id > midi::g_lastEventId});
				}
		}

		// The output events of a track's sound slots (#175, reference manual p. 1270), across its parts in the order
		// the notes play in, earlier by their slots' Attack Compensation (#1491, #1113): where a note's slot or
		// channel differs from the last one the track sent, the off events of that one, on the channel its notes played
		// on, and the on events of the new one, on the channel of the note. Key switches play for a sample, ending a
		// sample before the note starts, or by the slot's Separation (p. 1271) earlier, with its controller and program
		// changes (#1667), but after the start of the note before, which would play the slot otherwise; a jump after
		// them sends them again (MidiSequencer::chaseNotes). The controller and program changes are the track's
		// (g_soundSlotPart), not the part's of the note, so a chase limited to parts finds them where a part continues
		// the slot of another. Add-on slots go on the channel of the notes that play them and follow them to another
		// channel. On a track without a MIDI channel the notes of each channel they come with are a line of their own
		// (#1744), so that notes on several channels that sound together, a chord from MPE input, keep their slots and
		// add-ons: only a slot's own channel moves a line to another channel, with the off events of what it sent on
		// the one it leaves. Each channel played on keeps what went out there last, so a note whose slot or add-ons
		// differ from those, sent there for another line, sends its own again.
		void addOutputEvents(const Project& project, std::vector<SlotNote>& notes, RenderChannel& channel)
		{
			std::stable_sort(notes.begin(), notes.end(), [](const SlotNote& a, const SlotNote& b)
				{ return std::tie(a.plays, a.order) < std::tie(b.plays, b.order); });
			struct Sent
			{
				const SoundSlot* slot = nullptr;      // the slot on
				std::vector<const SoundSlot*> addOns; // the add-on slots on
			};
			std::array<const SlotNote*, 16> lines{}; // the last note of each line, by SlotNote::source
			std::array<Sent, 16> played;             // what went out last on each channel played on
			std::optional<time::Samples> before;     // where the note before played
			for (const SlotNote& note : notes)
			{
				const SlotNote*& previous = lines.at(note.source % lines.size());
				const time::Samples at = std::max<time::Samples>(note.plays, 0);
				const int separation = note.slot->separation;
				time::Samples keySwitch = at - std::max<time::Samples>(milliseconds(project, separation), 1);
				if (before.has_value())
					keySwitch = std::max(keySwitch, std::min(*before + 1, at - 1));
				keySwitch = std::max<time::Samples>(keySwitch, 0);
				before = at;
				const time::Samples controllers = separation > 0 ? keySwitch : at;
				const auto send = [&](const SoundSlot& from, bool off, uint8_t on)
				{
					for (const OutputEvent& output : from.outputs)
					{
						if (output.off != off)
							continue;
						if (output.status == OutputStatus::Note)
						{
							channel.notes.push_back({keySwitch, std::max<time::Samples>(keySwitch + 1, 1), output.data1,
								midi::velocityFromMidi1(static_cast<uint8_t>(output.data2)), on, true, 0});
							channel.notes.back().repeated = note.repeated;
						}
						else if (output.status == OutputStatus::Controller || output.status == OutputStatus::Program)
						{
							const bool control = output.status == OutputStatus::Controller;
							channel.controllers.push_back(
								{controllers, control ? ControllerType::Control : ControllerType::Program, output.data1,
									control ? midi::controllerFromMidi1(static_cast<uint8_t>(output.data2)) : g_noBank,
									on, {}, g_soundSlotPart});
							channel.controllers.back().repeated = note.repeated;
						}
					}
				};
				// Where a slot's own channel moves the line to another channel, the off events of its slot and add-ons
				// there, as far as they are still on there (#1667, #1718).
				if (previous != nullptr && previous->channel != note.channel)
				{
					Sent& left = played.at(previous->channel % played.size());
					if (left.slot == previous->slot)
					{
						send(*left.slot, true, previous->channel);
						left.slot = nullptr;
					}
					for (const SoundSlot* addOn : previous->addOns)
						if (const auto on = std::find(left.addOns.begin(), left.addOns.end(), addOn);
							on != left.addOns.end())
						{
							send(*addOn, true, previous->channel);
							left.addOns.erase(on);
						}
				}
				previous = &note;
				// On the note's channel the off events of the slot there and the note's slot's on events where they
				// differ, then those of the add-on slots (#1113) that end and start.
				Sent& sent = played.at(note.channel % played.size());
				if (sent.slot != note.slot)
				{
					if (sent.slot != nullptr)
						send(*sent.slot, true, note.channel);
					send(*note.slot, false, note.channel);
					sent.slot = note.slot;
				}
				for (auto on = sent.addOns.begin(); on != sent.addOns.end();)
					if (std::find(note.addOns.begin(), note.addOns.end(), *on) == note.addOns.end())
					{
						send(**on, true, note.channel);
						on = sent.addOns.erase(on);
					}
					else
					{
						++on;
					}
				for (const SoundSlot* addOn : note.addOns)
					if (std::find(sent.addOns.begin(), sent.addOns.end(), addOn) == sent.addOns.end())
					{
						send(*addOn, false, note.channel);
						sent.addOns.push_back(addOn);
					}
			}
		}

		uint32_t soundOutput(const RenderChannel& channel, const DrumSound* sound)
		{
			if (sound == nullptr)
				return 0;
			const auto found = std::find(channel.soundOutputs.begin(), channel.soundOutputs.end(), sound->output);
			return found == channel.soundOutputs.end()
				? 0
				: static_cast<uint32_t>(found - channel.soundOutputs.begin() + 1);
		}

		// Adds the values of the ramps between a part's controller events (reference manual pp. 1181-1182): an event
		// whose curve is a ramp gets a value every g_automationInterval frames from the event before it on its lane
		// until its own, where the event's MIDI 1.0 value changes, as automation lanes' MIDI ramps do. Playback thus
		// sends the ramp without allocating on the audio thread. A poly pressure ramp only sends values while a note
		// of its pitch plays (#2550): the notes are the part's, from firstNote on, that play.
		void expandRamps(
			std::vector<RenderController>& events, size_t begin, const std::vector<RenderNote>& notes, size_t firstNote)
		{
			std::map<std::tuple<ControllerType, uint16_t, uint8_t, uint32_t>, std::vector<size_t>> lanes;
			for (size_t i = begin; i < events.size(); ++i)
			{
				const RenderController& event = events[i];
				if (canCurve(event.type))
					lanes[{event.type, event.number, event.channel, event.output}].push_back(i);
			}
			const auto held = [&notes, firstNote](const RenderController& event, time::Samples at)
			{
				at = std::max<time::Samples>(
					at, 0); // a delay may move it before the project's start (midi::startAtZero)
				if (event.type != ControllerType::PolyPressure)
					return true;
				return std::any_of(notes.begin() + static_cast<std::ptrdiff_t>(firstNote), notes.end(),
					[&event, at](const RenderNote& note)
					{
						return !note.keySwitch && static_cast<uint16_t>(note.pitch) == event.number &&
							note.channel == event.channel && note.output == event.output && note.start <= at &&
							at < note.end;
					});
			};
			std::vector<RenderController> generated;
			for (auto& entry : lanes)
			{
				std::vector<size_t>& indices = entry.second;
				std::stable_sort(indices.begin(), indices.end(),
					[&events](size_t a, size_t b) { return events[a].position < events[b].position; });
				for (size_t k = 1; k < indices.size(); ++k)
				{
					const RenderController& from = events[indices[k - 1]];
					const RenderController& to = events[indices[k]];
					if (!to.ramp || to.position <= from.position)
						continue;
					const int64_t span = to.position - from.position;
					uint32_t last = midi::curveMidi1Value(to.type, from.value);
					for (int64_t at = from.position + g_automationInterval; at < to.position;
						at += g_automationInterval)
					{
						const uint32_t value = midi::rampValue(from.value, to.value,
							static_cast<double>(at - from.position) / static_cast<double>(span), to.bend);
						const uint32_t midi1 = midi::curveMidi1Value(to.type, value);
						if (midi1 == last)
							continue;
						if (!held(to, at))
							continue;
						last = midi1;
						RenderController point = to;
						point.position = at;
						point.value = value;
						point.ramp = false;
						generated.push_back(std::move(point));
					}
				}
			}
			events.insert(events.end(), generated.begin(), generated.end());
		}

		// What the notes of a part play as, before a layer's filter (#1854): the key (from the drum map, the chord
		// track, the sound slot, the track's modifiers and the transposition), the velocity and the MIDI channel.
		// compilePart plays them so, and layered.cpp's split and file copies decide with the same values (sourceNotes).
		struct PartNotes
		{
			struct Played
			{
				const DrumSound* sound = nullptr;
				const SoundSlot* slot = nullptr;
				uint64_t seed = 0;
				uint8_t pitch = 0;
				uint16_t velocity = 0;
				uint8_t channel = 0;
				midi::VelocityChain chain;
			};

			// follower is the part's track's; trackModifiers are the modifiers of the track that holds the part.
			PartNotes(const Project& owner, const MidiPart& played, const ChordFollower& chord,
				const midi::Modifiers& trackModifiers)
				: project(&owner), part(&played), follower(&chord)
				  // The part's velocity adds to the track's modifiers, also while those are bypassed; its transpose
				  // plays in globalTranspose's sum per note, which Keep Transpose in Octave Range folds as one (#896).
				  ,
				  modifiers(trackModifiers.bypass ? midi::Modifiers() : trackModifiers),
				  start(time::toTicks(played.position, owner.tempo, owner.sampleRate)),
				  end(time::toTicks(time::Position{played.position.base, played.position.value + played.length},
					  owner.tempo, owner.sampleRate))
				  // The track's drum map plays each note's sound: its O-note, on its channel unless that is Any, and
				  // not at all if it is muted (#129). The modifiers then apply to the O-note.
				  ,
				  map(midi::drumMapOf(owner, played.track)),
				  soloed(map != nullptr ? soloedSounds(owner, played.track) : std::bitset<g_drumSounds>())
				  // The track's articulation map plays each note's sound slot (#175): the slot's output events where
				  // the slot changes, and the slot's MIDI modifiers.
				  ,
				  articulations(midi::articulationMapOf(owner, played.track)),
				  trackChannel(midi::trackMidiChannel(owner, played.track)),
				  slots(articulations != nullptr ? midi::soundSlots(*articulations, played)
												 : std::map<ObjectId, size_t>())
			{
				modifiers.velocityShift += played.velocity;
			}

			const SoundSlot* slotOf(ObjectId note) const
			{
				const auto found = slots.find(note);
				return articulations != nullptr && found != slots.end() ? &articulations->slots.at(found->second)
																		: nullptr;
			}

			// What the note id plays as, or nothing if it doesn't play. partId seeds the note's random values.
			std::optional<Played> play(ObjectId partId, ObjectId id, const Note& note) const
			{
				// Notes the part hides beyond its end don't play, wherever a random position would move them.
				if (note.position >= end - start || note.mute || note.probability <= 0.0)
					return std::nullopt;
				if (!soundPlays(map, soloed, note.pitch))
					return std::nullopt;
				Played played;
				played.sound = map != nullptr ? &map->sounds.at(note.pitch) : nullptr;
				played.slot = slotOf(id);
				played.seed = midi::noteSeed(partId, id);
				played.pitch = played.sound != nullptr ? played.sound->oNote : note.pitch;
				if (played.sound == nullptr && follower->active())
					played.pitch = static_cast<uint8_t>(follower->pitch(played.pitch, start + note.position));
				if (played.slot != nullptr)
					played.pitch = static_cast<uint8_t>(std::clamp(
						played.pitch + played.slot->transpose, played.slot->minPitch, played.slot->maxPitch));
				midi::Modifiers transposed = modifiers;
				transposed.transpose += globalTranspose(*project, *part, toSamples(*project, start + note.position));
				if (!midi::modifyPitch(transposed, played.seed, played.pitch))
					return std::nullopt;
				const SoundSlot* slot = played.slot;
				played.chain = midi::makeVelocityChain(transposed, played.seed, note.velocity, slot != nullptr,
					slot != nullptr ? slot->velocity : 100, slot != nullptr ? slot->minVelocity : 1,
					slot != nullptr ? slot->maxVelocity : 127);
				played.channel = playedChannel(note, played.sound, slot, trackChannel);
				if (note.velocityVariance == 0.0)
				{
					if (!midi::applyVelocityChain(played.chain, note.velocity, played.velocity))
						return std::nullopt;
				}
				else
				{
					(void)midi::applyVelocityChain(
						played.chain, midi::playedVelocity(note, part->id, 0), played.velocity);
				}
				return played;
			}

			const Project* project;
			const MidiPart* part;
			const ChordFollower* follower;
			midi::Modifiers modifiers;
			time::Ticks start;
			time::Ticks end;
			const DrumMap* map;
			std::bitset<g_drumSounds> soloed;
			const ArticulationMap* articulations;
			std::optional<int> trackChannel;
			std::map<ObjectId, size_t> slots;
		};

		// Adds a part's notes and controllers, cut at the part's end, the notes as the chord track maps them if the
		// track follows it (#173), then as the channel's MIDI modifiers, the part's velocity and the transposition it
		// plays its notes with (#168, #896) at their start play them. follower is the part's track's.
		// slotNotes, if any, gets the notes that select a sound slot of the track's articulation map, for a layer those
		// that pass its filter. layer, if any,
		// is a layered instrument's layer (#1854) that channel belongs to, and source the modifiers of the layered
		// instrument's source: the notes and controllers play as the source plays them, through its modifiers, and
		// those that pass the layer's filter play on, transposed by the layer's and through the modifiers of the
		// layer's own channel. All of it plays later by the track's delay (#2930), or earlier if that is negative: the
		// notes from the project's start on, with their length and expression, the controllers as midi::startAtZero has
		// them.
		void compilePart(const Project& project, ObjectId partId, const MidiPart& part, const ChordFollower& follower,
			RenderChannel& channel, time::Samples delay, std::vector<SlotNote>* slotNotes,
			const InstrumentLayer* layer = nullptr, const midi::Modifiers* source = nullptr)
		{
			const PartNotes notes(project, part, follower, layer != nullptr ? *source : channel.modifiers);
			const midi::Modifiers& modifiers = notes.modifiers;
			// What a layer's own channel does to the notes that pass its filter, which its seed tells from the
			// source's.
			const midi::Modifiers own =
				layer != nullptr && !channel.modifiers.bypass ? channel.modifiers : midi::Modifiers();
			const time::Ticks start = notes.start;
			const time::Ticks end = notes.end;
			const auto index = static_cast<int32_t>(channel.midiParts.size());
			const size_t firstNote = channel.notes.size();
			channel.midiParts.push_back({std::max<time::Samples>(toSamples(project, start) + delay, 0),
				std::max<time::Samples>(toSamples(project, end) + delay, 0), partId});
			const DrumMap* map = notes.map;
			const std::optional<int> trackChannel = notes.trackChannel;
			const bool selects = slotNotes != nullptr && notes.articulations != nullptr && !notes.slots.empty();
			std::set<ObjectId> passed; // a layer's: the notes that pass its filter
			// For the part's poly pressure, if it has any: the notes by key, and where each note that plays goes, its
			// pitch and channel.
			const bool pressures = std::any_of(part.controllers.begin(), part.controllers.end(),
				[](const auto& each) { return each.second.type == ControllerType::PolyPressure; });
			const std::map<ObjectId, Note> none;
			const midi::PressedNotes pressedNotes(pressures ? part.notes : none, trackChannel.has_value());
			std::map<ObjectId, std::tuple<uint8_t, uint8_t, uint32_t>> pressed;
			for (const auto& [id, note] : part.notes)
			{
				const std::optional<PartNotes::Played> plays = notes.play(partId, id, note);
				if (!plays)
					continue;
				const DrumSound* sound = plays->sound;
				const SoundSlot* slot = plays->slot;
				const uint64_t seed = plays->seed;
				uint8_t pitch = plays->pitch;
				uint16_t velocity = plays->velocity;
				const uint8_t played = plays->channel;
				const midi::VelocityChain& chain = plays->chain;
				const bool rolled = note.probability < 1.0 || note.velocityVariance != 0.0;
				const uint64_t ownSeed = layer != nullptr ? midi::noteSeed(seed, layer->track) : 0;
				if (layer != nullptr)
				{
					// A velocity that varies passes the filter and the layer's modifiers as it is drawn (playsOn).
					const bool varies = note.velocityVariance != 0.0;
					const int key = pitch + layer->transpose;
					if (!layerPasses(
							*layer, pitch, varies ? layer->velocityLow : midi::velocityToMidi1(velocity), played) ||
						key < 0 || key > 127)
						continue;
					pitch = static_cast<uint8_t>(key);
					if (varies ? !midi::modifyPitch(own, ownSeed, pitch)
							   : !midi::modifyNote(own, ownSeed, pitch, velocity))
						continue;
					if (selects)
						passed.insert(id);
				}
				// A note moved before its part's start, or the project's, starts there, with its length: the part plays
				// only what lies in it.
				const time::Ticks moved = note.position +
					midi::randomOffset(modifiers, midi::RandomTarget::Position, seed) +
					midi::randomOffset(own, midi::RandomTarget::Position, ownSeed);
				const time::Ticks position = std::max({moved, time::Ticks{0}, -start});
				if (position >= end - start) // moved out of the part
					continue;
				const time::Ticks slotLength =
					slot != nullptr ? std::max<time::Ticks>((note.length * slot->length) / 100, 1) : note.length;
				const time::Ticks length = note.length > 0
					? midi::modifyLength(own, ownSeed, midi::modifyLength(modifiers, seed, slotLength))
					: 0;
				const time::Ticks noteEnd = std::min(start + position + length, end);
				// Attack Compensation (p. 1271) and a negative delay start the note earlier, with its expression, but
				// not before the project's start.
				const time::Samples noteStart = toSamples(project, start + position);
				const time::Samples wanted = (slot != nullptr ? milliseconds(project, slot->attack) : 0) - delay;
				const time::Samples early = std::min(wanted, noteStart);
				channel.notes.push_back({noteStart - early, toSamples(project, noteEnd) - early, pitch, velocity,
					played, false, 0, soundOutput(channel, sound)});
				RenderNote& rendered = channel.notes.back();
				rendered.repeated = id > midi::g_lastEventId;
				rendered.layered = layer != nullptr;
				const time::Ticks releaseEnd = std::min(noteEnd + note.releaseLength, end); // the part's
				// The part goes on while the notes held at the start play, with their release phases.
				if (delay < 0 && rendered.start == 0)
				{
					channel.midiParts.back().end =
						std::max(channel.midiParts.back().end, toSamples(project, releaseEnd) - early);
					rendered.held = wanted - early;
				}
				if (slot != nullptr)
				{
					const midi::NoteAttribute attribute = midi::slotAttribute(*slot);
					rendered.attributeType = attribute.type;
					rendered.attributeData = attribute.data;
				}
				if (rolled)
				{
					rendered.roll.seed = midi::rollSeed(part.id, id);
					rendered.roll.probability = note.probability;
					rendered.roll.velocityVariance = note.velocityVariance;
					rendered.roll.velocity = chain;
					if (layer != nullptr)
					{
						rendered.roll.layerLow = layer->velocityLow;
						rendered.roll.layerHigh = layer->velocityHigh;
						rendered.roll.layerVelocity = midi::makeVelocityChain(own, ownSeed, velocity);
						uint16_t first = 0;
						if (rendered.playsOn(0, first))
							rendered.velocity = first;
					}
				}
				if (pressures)
					pressed[id] = {pitch, channel.notes.back().channel, channel.notes.back().output};
				for (const ExpressionPoint& point : note.expressions)
				{
					if (channel.expressionBypass || start + position + point.position >= releaseEnd)
						continue;
					channel.expressions.push_back({toSamples(project, start + position + point.position) - early, pitch,
						channel.notes.back().channel, point.type, point.value, channel.notes.back().output,
						start + position + point.position >= noteEnd ? channel.notes.back().end : -1});
					// A point within the note's first sample is one of its initial ones, as it plays at its start.
					if (channel.expressions.back().position == channel.notes.back().start)
						channel.notes.back().startsWith |= initialBit(point.type);
				}
			}
			if (selects)
				addSlotNotes(project, part, start, end, *notes.articulations, notes.slots, map, notes.soloed, delay,
					layer != nullptr ? &passed : nullptr, *slotNotes);
			const size_t firstController = channel.controllers.size();
			for (const auto& [id, controller] : part.controllers)
			{
				if (controller.position >= end - start || controller.type == ControllerType::Articulation ||
					controller.type == ControllerType::Dynamics || isMeta(controller.type) || controller.muted)
					continue;
				auto number = static_cast<uint16_t>(controller.number);
				uint32_t output = 0;
				auto midiChannel = static_cast<uint8_t>(trackChannel.value_or(controller.channel));
				// Poly pressure presses the key of its note wherever the note plays, and goes nowhere if the note
				// doesn't play, as live input's does (#870). Pressure without a note moves by the transposition.
				if (controller.type == ControllerType::PolyPressure)
				{
					if (const Note* note = pressedNotes.find(controller))
					{
						const auto found = pressed.find(note->id);
						if (found == pressed.end())
							continue;
						std::tie(number, midiChannel, output) = found->second;
					}
					else
					{
						const int key = number + modifiers.transpose + own.transpose +
							globalTranspose(project, part, toSamples(project, start + controller.position)) +
							(layer != nullptr ? layer->transpose : 0);
						if (key < 0 || key > 127)
							continue;
						number = static_cast<uint8_t>(key);
					}
				}
				if (layer != nullptr && !layerPassesController(*layer, controller, midiChannel))
					continue;
				channel.controllers.push_back({toSamples(project, start + controller.position) + delay, controller.type,
					number, controller.value, midiChannel, controller.data, index, output,
					controller.curve == ControllerCurve::Ramp && canCurve(controller.type), controller.bend,
					id > midi::g_lastEventId, layer != nullptr});
			}
			expandRamps(channel.controllers, firstController, channel.notes, firstNote);
		}

		// MPE's initial values: a note on a MIDI channel gets the initial value of each of tuning, pressure and
		// brightness that the channel's notes express and that it has no point of at its start (RenderNote::
		// startsWith), a centered bend, no pressure and CC 74 at 64, so that as MIDI 1.0 it doesn't start at what the
		// channel's previous note left. Of what the channel's notes don't express it gets nothing.
		void addInitialExpressions(const std::vector<RenderNote>& notes, std::vector<RenderExpression>& expressions)
		{
			using plugin::NoteExpression;
			// By their bits in RenderNote::startsWith, with their values from defaultExpression.
			constexpr std::array<NoteExpression, 3> initial = {
				NoteExpression::Tuning, NoteExpression::Pressure, NoteExpression::Brightness};
			std::array<uint8_t, 16> expressed{}; // by MIDI channel, as RenderNote::startsWith
			for (const RenderExpression& point : expressions)
				expressed.at(point.channel % 16) |= initialBit(point.type);
			for (const RenderNote& note : notes)
				for (size_t i = 0; i < initial.size(); ++i)
					if (!note.keySwitch && note.end > note.start &&
						(expressed.at(note.channel % 16) & ~note.startsWith & (1U << i)) != 0)
						expressions.push_back(
							{note.start, note.pitch, note.channel, plugin::expressionId(initial.at(i)),
								defaultExpression(initial.at(i)).value_or(0.0), note.output});
		}

		// An audio part's event plays only within the part (#471): cut at its edges, where its fades play on up to the
		// cut. A muted part's events, and those it hides, don't play. Returns whether the event plays.
		// ponytail: a part that cuts an event's start drops its crossfade.
		bool inPart(const Project& project, const AudioPart& part, double ratio, RenderAudioEvent& event)
		{
			if (part.mute)
				return false;
			const time::Samples start = toSamples(project, part.position);
			const time::Samples end =
				toSamples(project, time::Position{part.position.base, part.position.value + part.length});
			event.partEnd = end;
			const auto frames = [ratio](time::Samples samples)
			{ return static_cast<time::Samples>(std::llround(static_cast<double>(samples) / ratio)); };
			if (const time::Samples cut = frames(start - event.start); cut > 0)
			{
				event.start = start;
				event.offset += cut;
				event.length -= cut;
				event.cutStart = cut;
				event.crossfade = Crossfade();
				event.fadedIn = false;
			}
			const time::Samples eventEnd =
				event.start + static_cast<time::Samples>(std::llround(static_cast<double>(event.length) * ratio));
			if (const time::Samples cut = frames(eventEnd - end); cut > 0)
			{
				event.length -= cut;
				event.cutEnd = cut;
				event.fadedOut = false;
			}
			return event.length > 0;
		}

		// The pieces that the Independent Track Loop makes of an audio event, by the event they came from and the
		// repeat they are for, so that a crossfade points at the piece of its own repeat.
		struct LoopPieces
		{
			// (the event's id, the repeat's start tick or the one before the loop): the piece's id.
			std::map<std::pair<ObjectId, int64_t>, ObjectId> ids;
			struct CrossfadePiece
			{
				ObjectId from = 0;
				ObjectId piece = 0;
				int64_t repeat = 0;
			};
			std::vector<CrossfadePiece> crossfades;
		};

		// The Independent Track Loop of an editor that shows the audio part (#719, reference manual pp. 697, 1142): the
		// event plays the part's audio from the loop's start to its end again and again, as a MIDI part's events do.
		// The event as the part lets it play is cut into pieces: what lies before the loop stays, what lies in it
		// repeats up to until, and what lies after it doesn't play; each piece is in out, the first with the event's
		// id, the repeats with new ids.
		void loopAudio(const Project& project, const AudioPart& part, const TrackLoop& loop, double ratio,
			const RenderAudioEvent& source, ObjectId& nextId, std::vector<RenderAudioEvent>& out, LoopPieces& pieces)
		{
			const time::Ticks loopStartTick = loop.start;
			const time::Ticks loopEndTick = loop.end;
			const time::Ticks periodTick = loopEndTick - loopStartTick;
			const auto span = static_cast<time::Samples>(std::llround(static_cast<double>(source.length) * ratio));
			if (!(periodTick > 0) || span <= 0)
			{
				out.push_back(source);
				return;
			}
			time::Ticks until = project.tempo.toTicks(project.setup.length);
			std::optional<std::pair<time::Ticks, time::Ticks>> cycle;
			if (project.cycle && project.cycle->first < project.cycle->second)
			{
				const time::Ticks left = project.tempo.toTicks(project.cycle->first, project.sampleRate);
				const time::Ticks right = project.tempo.toTicks(project.cycle->second, project.sampleRate);
				until = std::max(until, right);
				cycle.emplace(left, right);
			}
			const time::Ticks partEnd =
				time::toTicks(time::Position{part.position.base, part.position.value + part.length}, project.tempo,
					project.sampleRate);
			until = std::max(partEnd, std::min(until, project.tempo.toTicks(g_maxProjectLength)));
			const time::Samples loopStart = toSamples(project, loopStartTick);
			const time::Samples loopEnd = toSamples(project, loopEndTick);
			const time::Samples eventStart = source.start;
			const time::Samples eventEnd = eventStart + span;
			bool first = true;
			constexpr time::Ticks beforeLoop = std::numeric_limits<time::Ticks>::min();
			// A piece of the event from contentFrom to contentTo (project samples after its start) placed at
			// destination, for a repeat whose start tick is repeatKey (beforeLoop for the part before the loop).
			const auto emit = [&](time::Samples contentFrom, time::Samples contentTo, time::Samples destination,
								  time::Ticks repeatKey, bool repeated)
			{
				contentFrom = std::clamp<time::Samples>(contentFrom, 0, span);
				contentTo = std::clamp<time::Samples>(contentTo, contentFrom, span);
				const auto frameFrom =
					static_cast<time::Samples>(std::llround(static_cast<double>(contentFrom) / ratio));
				const auto frameTo = static_cast<time::Samples>(std::llround(static_cast<double>(contentTo) / ratio));
				if (frameTo <= frameFrom)
					return;
				RenderAudioEvent copy = source;
				if (first)
					first = false;
				else
					copy.id = ++nextId;
				copy.start = destination;
				copy.offset = source.offset + frameFrom;
				copy.length = frameTo - frameFrom;
				copy.cutStart = source.cutStart + frameFrom;
				copy.cutEnd = source.cutEnd + (source.length - frameTo);
				copy.fadedIn = frameFrom == 0 ? source.fadedIn : false;
				copy.fadedOut = frameTo == source.length ? source.fadedOut : false;
				copy.partEnd =
					destination + static_cast<time::Samples>(std::llround(static_cast<double>(copy.length) * ratio));
				copy.repeated = repeated;
				if (frameFrom != 0)
					copy.crossfade = Crossfade();
				pieces.ids[{source.id, repeatKey}] = copy.id;
				if (copy.crossfade.from != 0)
					pieces.crossfades.push_back({copy.crossfade.from, copy.id, repeatKey});
				out.push_back(std::move(copy));
			};
			if (loopStart > eventStart)
				emit(0, std::min(span, loopStart - eventStart), eventStart, beforeLoop, false);
			const time::Samples contentFrom = std::max(eventStart, loopStart);
			const time::Samples contentTo = std::min(eventEnd, loopEnd);
			if (contentTo <= contentFrom)
				return;
			const time::Ticks phaseFrom = project.tempo.toTicks(contentFrom, project.sampleRate) - loopStartTick;
			const time::Ticks phaseTo = project.tempo.toTicks(contentTo, project.sampleRate) - loopStartTick;
			const time::Samples contentOffset = contentFrom - eventStart;
			const time::Samples contentLength = contentTo - contentFrom;
			const auto repeat = [&](time::Ticks from, time::Ticks to)
			{
				for (time::Ticks at = from; at < to; at += periodTick)
				{
					const time::Ticks stopTick = std::min(at + periodTick, to);
					const time::Samples start = toSamples(project, at + phaseFrom);
					const time::Samples limit =
						std::min(toSamples(project, at + phaseTo), toSamples(project, stopTick));
					const time::Samples length = std::min(contentLength, limit - start);
					if (length > 0)
						emit(contentOffset, contentOffset + length, start, at, at != loopStartTick);
				}
			};
			if (cycle && cycle->first > loopStartTick && cycle->first < until)
			{
				repeat(loopStartTick, cycle->first);
				repeat(cycle->first, std::min(cycle->second, until));
				if (cycle->second < until)
					repeat(cycle->second, until);
			}
			else
			{
				repeat(loopStartTick, until);
			}
		}

		// Puts an audio event where it plays: cut to its part (inPart) and, in the Independent Track Loop of an editor
		// that shows its part, repeated (loopAudio); otherwise as it is.
		void playAudio(const Project& project, const AudioEvent& event, const Clip& clip, RenderAudioEvent& render,
			ObjectId& nextId, std::vector<RenderAudioEvent>& out, LoopPieces& pieces)
		{
			const double ratio = project.sampleRate / project.media.at(clip.media).sampleRate;
			const auto part = project.audioParts.find(event.part);
			if (part != project.audioParts.end() && !inPart(project, part->second, ratio, render))
				return;
			const TrackLoop* loop = nullptr;
			for (const TrackLoop& each : project.trackLoops)
				if (std::find(each.parts.begin(), each.parts.end(), event.part) != each.parts.end())
				{
					loop = &each;
					break;
				}
			if (loop != nullptr && part != project.audioParts.end())
				loopAudio(project, part->second, *loop, ratio, render, nextId, out, pieces);
			else
				out.push_back(std::move(render));
		}

		// Points the crossfades of looped events at the pieces of their own repeat.
		void resolveLoopCrossfades(RenderSnapshot& snapshot, const LoopPieces& pieces)
		{
			std::map<ObjectId, std::pair<ObjectId, int64_t>> crossfadesOf;
			for (const LoopPieces::CrossfadePiece& piece : pieces.crossfades)
				crossfadesOf[piece.piece] = {piece.from, piece.repeat};
			for (RenderChannel& channel : snapshot.channels)
				for (RenderAudioEvent& event : channel.audioEvents)
				{
					const auto pending = crossfadesOf.find(event.id);
					if (pending == crossfadesOf.end())
						continue;
					const auto target = pieces.ids.find(pending->second);
					if (target != pieces.ids.end())
						event.crossfade.from = target->second;
				}
		}

		// Whether anything can shift an audio event's pitch: its own Transpose, or, while it follows global
		// transposition, a step from its root key or transpose events that play (#1555). Others get no pitch map, so
		// that projects without global transposition pay nothing for it.
		bool mayShift(const Project& project, const AudioEvent& event)
		{
			return event.transpose != 0 ||
				(!event.independent &&
					(rootKeyTranspose(project, event) != 0 ||
						(!project.transpose.mute && !project.transpose.events.empty())));
		}

		// The pitch map of an audio event that global transposition shifts (#1368): the semitones it plays shifted by
		// from its start, and from each transpose event within it, in its media file's frames from its start, where
		// its warp map plays them. Empty when it plays as it is.
		std::vector<dsp::PitchPoint> pitchMap(const Project& project, const AudioEvent& event, time::Samples start,
			const std::vector<dsp::WarpPoint>& map)
		{
			const double ratio = project.sampleRate / project.media.at(project.clips.at(event.clip).media).sampleRate;
			const auto end = start + std::llround(map.back().target * ratio);
			std::vector<dsp::PitchPoint> pitch{{0.0, static_cast<double>(globalTranspose(project, event, start))}};
			bool shifted = pitch.front().semitones != 0.0;
			if (!event.independent && !project.transpose.mute)
				for (const TransposeEvent& transpose : project.transpose.events)
					if (const time::Samples at = toSamples(project, transpose.position); at > start && at < end)
					{
						const auto semitones = static_cast<double>(globalTranspose(project, event, at));
						shifted = shifted || semitones != 0.0;
						pitch.push_back({static_cast<double>(at - start) / ratio, semitones});
					}
			if (!shifted)
				pitch.clear();
			return pitch;
		}

		// An event of a warped clip, or one that global transposition or its clip's pitch edits shift, plays a file of
		// its own (RenderMedia::warp), whose frames start at the event's start: its clip fades and its volume curve
		// where its audio plays. ponytail: its own fades keep their length in clip frames, whatever the stretch there.
		void warpEvent(const Project& project, const AudioEvent& event, const Clip& pitched,
			std::vector<dsp::WarpPoint> map, std::vector<dsp::PitchPoint> pitch,
			std::vector<dsp::FormantPoint> formants, std::vector<dsp::GainPoint> gains, RenderSnapshot& snapshot,
			RenderAudioEvent& render)
		{
			const Clip& clip = project.clips.at(event.clip);
			const MediaFile& file = project.media.at(clip.media);
			RenderMedia media{event.id, file.path, file.sampleRate, file.channels, 0, std::move(map),
				playedAlgorithm(pitched, event, stretchAlgorithm(clip.warp)), std::move(pitch), std::move(formants),
				std::move(gains)};
			media.length = std::llround(media.warp.back().target);
			const auto moved = [&media](time::Samples frame)
			{
				return static_cast<time::Samples>(
					std::llround(dsp::warpTarget(media.warp, static_cast<double>(frame))));
			};
			for (GainPoint& point : render.volumeCurve)
				point.position = moved(point.position);
			const WarpedClipEdges edges = warpedClipEdges(clip, file.length, media.warp);
			render.clipStart = edges.start;
			render.clipEnd = edges.end;
			render.clipFadeIn.length = edges.fadeInEnd - edges.start;
			render.clipFadeOut.length = edges.end - edges.fadeOutStart;
			render.media = static_cast<int>(snapshot.media.size());
			render.offset = 0;
			render.length = media.length;
			snapshot.media.push_back(std::move(media));
		}

		// An audio event's pitch map as it plays (#1368, #183, #184): its warped clip, global transposition and its
		// clip's pitch segments, with those of its track's Single Voice follow.
		void renderAudioPitch(const Project& project, const AudioEvent& event, const Clip& clip,
			const ChordFollower& follower, RenderSnapshot& snapshot, RenderAudioEvent& render)
		{
			const bool follows = follower.singleVoice();
			if (!follows && clip.pitchSegments.empty() && !warped(clip) && !mayShift(project, event))
				return;
			std::vector<dsp::WarpPoint> map = playedMap(project, event);
			Clip pitched = clip;
			if (follows)
				pitched.pitchSegments = playedSegments(project, event, follower, map);
			const Clip& played = pitched.pitchSegments.empty() ? clip : pitched;
			const bool pitchEdits = playsPitchEdits(played, event);
			if (!warped(clip) && !pitchEdits && !mayShift(project, event))
				return;
			std::vector<dsp::PitchPoint> pitch = pitchMap(project, event, render.start, map);
			std::vector<dsp::FormantPoint> formants;
			std::vector<dsp::GainPoint> gains;
			if (pitchEdits)
			{
				pitch = withPitchEdits(played, map, pitch);
				formants = withFormantEdits(played, map);
				gains = withGainEdits(played, map, project.media.at(played.media).sampleRate);
			}
			if (warped(clip) || !pitch.empty() || pitchEdits)
				warpEvent(project, event, played, std::move(map), std::move(pitch), std::move(formants),
					std::move(gains), snapshot, render);
		}

		// What still plays on a frozen track: the fader, pan and mute, the strip's modules unless the file holds them
		// (Freeze::strip), the post-fader slots, and with a file without them the pre section and the pre-fader slots
		// too; its freeze file has the rest.
		bool afterFreeze(const AutomationTarget& target, const Freeze& frozen, const Channel& channel)
		{
			switch (target.type)
			{
			case AutomationTargetType::Plugin:
				if (!frozen.inserts)
					return true;
				// The freeze file holds the pre-fader slots; a post-fader slot plays on after the fader.
				{
					const auto slot = std::find(channel.slots.begin(), channel.slots.end(), target.slot);
					return slot != channel.slots.end() &&
						static_cast<size_t>(std::distance(channel.slots.begin(), slot)) >= channel.preFaderSlots;
				}
			case AutomationTargetType::Strip:
				if (isPreSection(target.parameter))
					return !frozen.inserts;
				return !frozen.strip || isSurroundPan(target.parameter);
			case AutomationTargetType::Volume:
			case AutomationTargetType::Pan:
			case AutomationTargetType::PanLeft:
			case AutomationTargetType::PanRight:
			case AutomationTargetType::Mute:
			case AutomationTargetType::SendOn:
			case AutomationTargetType::SendPreFader:
			case AutomationTargetType::SendLevel:
			case AutomationTargetType::DirectRoute:
				return true;
			default:
				return false;
			}
		}

		// A frozen track's channel plays its freeze file from the project's start, as an audio track's event, without
		// the pre section and pre-fader slots that it was rendered through (RenderPoint::Inserts), or through them if
		// it was rendered before them (RenderPoint::Source, Freeze::inserts). The strip's modules play on, unless they
		// were before the slots and so are in the file (Freeze::strip); its post-fader slots still play after the
		// fader. The media file and the event take the ids of the channel and the track, which nothing else has.
		void freeze(
			const Track& track, const Freeze& frozen, bool plays, RenderSnapshot& snapshot, RenderChannel& channel)
		{
			channel.type = TrackType::Audio;
			channel.instrument.clear();
			channel.instrumentSlot.reset();
			channel.instrumentParameters.clear();
			channel.samples.clear();
			channel.midiThru = false;
			channel.midiPort = 0;
			channel.padThru = false;
			channel.autoFades = AutoFades();
			if (frozen.inserts)
			{
				channel.sections.gain = 0.0;
				channel.sections.phase = false;
				channel.sections.lowCut.on = false;
				channel.sections.highCut.on = false;
			}
			if (frozen.strip)
			{
				const ChannelSections off;
				channel.sections.eqBypass = true;
				channel.sections.gate = off.gate;
				channel.sections.compressor = off.compressor;
				channel.sections.limiter = off.limiter;
				channel.sections.modules = off.modules;
			}
			if (!track.enabled || !plays)
				return;
			RenderAudioEvent event;
			event.id = track.id;
			event.media = static_cast<int>(snapshot.media.size());
			event.length = frozen.length;
			channel.audioEvents.push_back(std::move(event));
			snapshot.media.push_back(
				{channel.id, frozen.path, frozen.sampleRate, frozen.channels, frozen.length, {}, {}, {}, {}, {}});
		}

		// Whether a folder around a track has the state: folders without a group channel mute and solo the tracks
		// inside them, nested folders included (#2726).
		bool folderHas(const Project& project, ObjectId track, bool Track::* state)
		{
			for (ObjectId folder = project.trackById.at(track).parent; folder != 0;)
			{
				const Track& around = project.trackById.at(folder);
				if (around.*state)
					return true;
				folder = around.parent;
			}
			return false;
		}

		// Whether a track has mute automation that plays: not in a muted folder, which wins over it (#2726).
		bool playsMuteLane(const Project& project, ObjectId track)
		{
			return !folderHas(project, track, &Track::mute) &&
				std::any_of(project.automation.begin(), project.automation.end(),
					[&project, track](const auto& each)
					{
						const AutomationLane& lane = each.second;
						return lane.bus == 0 && lane.track == track && lane.target.type == AutomationTargetType::Mute &&
							!lane.points.empty() && readsAutomation(lane, project.automationSettings);
					});
		}

		// Mute, solo and disabled tracks: with a channel soloed, only soloed channels, those they play into and those
		// that play into them are heard, and channels with solo defeat with those they play into (feeds: the channels
		// each channel plays or sends into, by index, but for an instrument the returns that play its further outputs).
		// Pre-fader sends don't follow the mute button, so only a channel that isn't heard or is on a disabled track
		// silences them.
		void markSilent(const Project& project, std::vector<std::vector<size_t>> feeds,
			const std::set<ObjectId>& unsilenced, RenderSnapshot& snapshot)
		{
			const size_t count = snapshot.channels.size();
			std::vector<bool> heard(count, true);
			std::vector<size_t> soloed;
			std::vector<size_t> defeated;
			for (size_t i = 0; i < count; ++i)
			{
				const Channel& channel = project.channels.at(snapshot.channels[i].id);
				if (channel.solo || folderHas(project, snapshot.channels[i].track, &Track::solo))
					soloed.push_back(i);
				else if (channel.soloDefeat)
					defeated.push_back(i);
			}
			if (!soloed.empty())
			{
				std::vector<std::vector<size_t>> fedBy(count);
				for (size_t i = 0; i < count; ++i)
					for (const size_t to : feeds[i])
						fedBy[to].push_back(i);
				// A return that plays an instrument's further output is heard with the instrument, but not the
				// instrument's own channel with the return, so that one output can be heard alone (reference manual p.
				// 466): the plugin plays while its channel is silent. What plays the instrument is heard with both.
				for (size_t i = 0; i < count; ++i)
					if (const int instrument = snapshot.channels[i].outputOf; instrument >= 0)
					{
						const std::vector<size_t>& players = fedBy[static_cast<size_t>(instrument)];
						fedBy[i].insert(fedBy[i].end(), players.begin(), players.end());
						feeds[static_cast<size_t>(instrument)].push_back(i);
					}
				heard.assign(count, false);
				const auto reach = [&heard](const std::vector<std::vector<size_t>>& links, std::vector<size_t> pending)
				{
					std::vector<bool> reached(links.size(), false);
					while (!pending.empty())
					{
						const size_t i = pending.back();
						pending.pop_back();
						if (reached[i])
							continue;
						reached[i] = true;
						heard[i] = true;
						pending.insert(pending.end(), links[i].begin(), links[i].end());
					}
				};
				reach(feeds, soloed);
				reach(fedBy, soloed);
				reach(feeds, defeated);
				for (size_t i = 0; i < count; ++i)
					if (snapshot.channels[i].type == TrackType::Midi &&
						unsilenced.count(snapshot.channels[i].track) != 0)
						heard[i] = true;
			}
			// Mute automation that plays overrides the mute button (ChannelFader::Mute), but not a muted folder's: its
			// tracks' mute lanes don't play (compile leaves them out).
			std::set<ObjectId> automated;
			for (const auto& [id, lane] : project.automation)
				if (lane.target.type == AutomationTargetType::Mute &&
					readsAutomation(lane, project.automationSettings) && !lane.points.empty() &&
					!folderHas(project, lane.track, &Track::mute))
					automated.insert(lane.track);
			for (size_t i = 0; i < count; ++i)
			{
				RenderChannel& channel = snapshot.channels[i];
				const bool muted =
					(project.channels.at(channel.id).mute || folderHas(project, channel.track, &Track::mute)) &&
					automated.count(channel.track) == 0;
				const bool quiet = !heard[i] || !project.trackById.at(channel.track).enabled;
				channel.silent = quiet || muted;
				channel.quiet = quiet;
				channel.muted = muted;
				for (RenderSend& send : channel.sends)
					if (quiet && send.preFader)
						send.gain = 0.0f;
				for (RenderCueSend& send : channel.cueSends)
					if (quiet && send.preFader)
						send.gain = 0.0f;
			}
		}
	}

	namespace
	{
		using Points = std::vector<RenderAutomationPoint>;

		// How far apart the points are where two volume curves that move at once are multiplied: 256 frames, about
		// 5 ms at 48 kHz.
		// ponytail: a long ramp of a VCA fader over a channel's long ramp makes a point every 256 frames (ten minutes:
		// about 110 000); a player that multiplies the curves on the audio thread would make none.
		constexpr int64_t g_productInterval = 4 * static_cast<int64_t>(g_automationInterval);

		// The value a curve arrives at a position with, before its points there (a jump) take over.
		double approached(const Points& points, int64_t at)
		{
			const auto first = std::lower_bound(points.begin(), points.end(), at,
				[](const RenderAutomationPoint& point, int64_t position) { return point.position < position; });
			if (first == points.end() || first->position != at)
				return automationValue(points, at);
			if (first == points.begin() || std::prev(first)->shape != AutomationShape::Step)
				return first->value;
			return std::prev(first)->value;
		}

		// The product of volume curves (linear gains) and a factor, as one curve: where only one of them moves, its
		// segment scaled (a curve segment only if it moves over the whole stretch); where several move at once,
		// straight pieces between their products every g_productInterval frames.
		Points multiplied(const std::vector<const Points*>& curves, double factor)
		{
			std::vector<int64_t> positions;
			for (const Points* curve : curves)
				for (const RenderAutomationPoint& point : *curve)
					positions.push_back(point.position);
			std::sort(positions.begin(), positions.end());
			positions.erase(std::unique(positions.begin(), positions.end()), positions.end());
			const auto product = [&curves, factor](int64_t at, bool before)
			{
				double value = factor;
				for (const Points* curve : curves)
					value *= before ? approached(*curve, at) : automationValue(*curve, at);
				return value;
			};
			Points result;
			for (size_t i = 0; i < positions.size(); ++i)
			{
				const int64_t at = positions[i];
				const double left = product(at, true);
				const double right = product(at, false);
				result.push_back({at, left, AutomationShape::Step, 0.0});
				if (right != left)
					result.push_back({at, right, AutomationShape::Step, 0.0});
				if (i + 1 == positions.size())
					break;
				const int64_t next = positions[i + 1];
				int moving = 0;
				const RenderAutomationPoint* from = nullptr;
				const RenderAutomationPoint* to = nullptr;
				for (const Points* curve : curves)
				{
					const auto after = std::upper_bound(curve->begin(), curve->end(), at,
						[](int64_t position, const RenderAutomationPoint& point) { return position < point.position; });
					if (after == curve->begin() || after == curve->end())
						continue;
					const RenderAutomationPoint& start = *std::prev(after);
					if (start.shape == AutomationShape::Step || start.value == after->value)
						continue;
					++moving;
					from = &start;
					to = &*after;
				}
				if (moving == 0)
					continue;
				RenderAutomationPoint& segment = result.back();
				if (moving == 1 &&
					(from->shape == AutomationShape::Linear || (from->position == at && to->position == next)))
				{
					segment.shape = from->shape;
					segment.curve = from->curve;
					continue;
				}
				segment.shape = AutomationShape::Linear;
				for (int64_t piece = at + g_productInterval; piece < next; piece += g_productInterval)
					result.push_back({piece, product(piece, false), AutomationShape::Linear, 0.0});
			}
			return result;
		}

		// A lane's points as they play, sorted, in samples and with volumes as linear gains, and points with
		// gapValue where it has gaps (reference manual p. 881): gap points, unless gapsPlay gives them gapValue.
		Points playedPoints(const Project& project, const AutomationLane& lane, double gapValue, bool gapsPlay)
		{
			// With its trim curve, while the lane keeps one apart (#122).
			const std::vector<AutomationPoint> curve = playedCurve(project, lane);
			std::vector<const AutomationPoint*> sorted;
			sorted.reserve(curve.size());
			for (const AutomationPoint& point : curve)
				sorted.push_back(&point);
			const auto gapAt = [gapValue, gapsPlay](time::Samples position)
			{ return RenderAutomationPoint{position, gapValue, AutomationShape::Step, 0.0, !gapsPlay}; };
			Points played;
			for (const AutomationPoint* point : sorted)
			{
				const time::Samples position = toSamples(project, point->position);
				if (project.virginTerritory && played.empty())
					played.push_back(gapAt(position));
				// The fader's volume and the pre gain glide in a straight line of their linear gain.
				double value = point->value;
				if (lane.target.type == AutomationTargetType::Volume ||
					lane.target.type == AutomationTargetType::SendLevel)
					value = volumeGain(point->value);
				else if (lane.target == AutomationTarget{AutomationTargetType::Strip, StripParameter::PreGain, 0, 0, 0})
					value = dsp::dbToGain(point->value);
				played.push_back({position, value, point->shape, point->curve});
				if (point->terminator || (project.virginTerritory && point == sorted.back()))
					played.push_back(gapAt(position));
			}
			return played;
		}

		// A MIDI track's routed lane (#639): the instrument channel it plays on, and the track whose mute curve
		// gates it (#2329).
		struct RoutedLane
		{
			size_t channel = 0;
			ObjectId track = 0;
			RenderAutomationLane lane;
		};

		// Whether a track's mute curve, its mute lane's played points, mutes at a position: the curve's value
		// there is on, also before its first point, where the lane has the first point's value. points aren't
		// empty.
		bool mutedAt(const Points& points, int64_t at)
		{
			return automationValue(points, at) >= 0.5;
		}

		// What a routed lane plays at a position: its curve's value there, or nothing (a gap, which
		// channelAutomation gives the target's static value) before its first point and in its gaps.
		// points aren't empty.
		std::optional<double> routedValueAt(const Points& points, int64_t at)
		{
			const auto after = std::upper_bound(points.begin(), points.end(), at,
				[](int64_t position, const RenderAutomationPoint& point) { return position < point.position; });
			if (after == points.begin() || std::prev(after)->gap)
				return std::nullopt;
			return automationValue(points, at);
		}

		// Merges the routed lanes of one instrument parameter into the one lane that plays it, gated with each
		// track's mute curve (#2329): at every position the oldest lane whose track the curve doesn't mute there
		// plays, so a younger lane takes over where the older one's track is muted; where all are muted, the
		// merged lane has a gap and the instrument keeps its static value. Where one lane plays over a stretch,
		// its own points play there unchanged.
		RenderAutomationLane mergeRouted(
			const std::vector<const RoutedLane*>& lanes, const std::map<ObjectId, Points>& muteCurves)
		{
			// Every position where a lane has a point or a mute curve turns: the winner can change only there.
			std::vector<int64_t> positions;
			for (const RoutedLane* routed : lanes)
			{
				for (const RenderAutomationPoint& point : routed->lane.points)
					positions.push_back(point.position);
				const auto curve = muteCurves.find(routed->track);
				if (curve != muteCurves.end())
					for (const RenderAutomationPoint& point : curve->second)
						positions.push_back(point.position);
			}
			std::sort(positions.begin(), positions.end());
			positions.erase(std::unique(positions.begin(), positions.end()), positions.end());

			RenderAutomationLane merged;
			merged.target = lanes.front()->lane.target;
			size_t winner = lanes.size(); // the lane that plays: none yet
			bool gap = false;
			for (const int64_t at : positions)
			{
				// The oldest lane whose track isn't muted at the position plays; none where all are muted.
				size_t plays = lanes.size();
				for (size_t i = 0; i < lanes.size(); ++i)
				{
					const auto curve = muteCurves.find(lanes[i]->track);
					if (curve == muteCurves.end() || !mutedAt(curve->second, at))
					{
						plays = i;
						break;
					}
				}
				const bool allMuted = plays == lanes.size();
				const std::optional<double> value =
					allMuted ? std::nullopt : routedValueAt(lanes[plays]->lane.points, at);
				const bool gapHere = allMuted || !value;
				const Points& points = lanes[allMuted ? 0 : plays]->lane.points;
				const auto first = std::lower_bound(points.begin(), points.end(), at,
					[](const RenderAutomationPoint& point, int64_t position) { return point.position < position; });
				const auto after = std::upper_bound(points.begin(), points.end(), at,
					[](int64_t position, const RenderAutomationPoint& point) { return position < point.position; });
				// All the winner's points at the position play, in the order added: a terminator with its gap
				// point, both points of a jump, a leading virgin-territory gap.
				const bool ownPoints = !allMuted && first != after;
				const bool changed = plays != winner;
				if (changed && winner != lanes.size())
				{
					// The winner switches at this position: the old winner's value there comes first, so that
					// its segment before here runs along its own curve, and the new winner's point at the same
					// position jumps from it.
					const std::optional<double> oldValue = routedValueAt(lanes[winner]->lane.points, at);
					if (!oldValue)
					{
						merged.points.push_back({at, 0.0, AutomationShape::Step, 0.0, true});
					}
					else
					{
						const Points& oldPoints = lanes[winner]->lane.points;
						const auto oldAfter = std::upper_bound(oldPoints.begin(), oldPoints.end(), at,
							[](int64_t position, const RenderAutomationPoint& point)
							{ return position < point.position; });
						const RenderAutomationPoint& from = *std::prev(oldAfter);
						merged.points.push_back({at, *oldValue, from.shape, from.curve, false});
					}
				}
				if (ownPoints)
				{
					merged.points.insert(merged.points.end(), first, after);
				}
				else if (changed || gapHere != gap)
				{
					// A point is needed where the winner or the gap changes, with the winner's curve's value
					// and shape there, or a gap where it plays nothing.
					if (gapHere)
					{
						merged.points.push_back({at, 0.0, AutomationShape::Step, 0.0, true});
					}
					else
					{
						const RenderAutomationPoint& from = *std::prev(after);
						merged.points.push_back({at, *value, from.shape, from.curve, false});
					}
				}
				winner = plays;
				gap = gapHere;
			}
			return merged;
		}

		// CC Automation Setup's Automation Merge Modes on playback (#2542, reference manual pp. 1183-1185). A MIDI
		// part's controller data and the controller's automation lane combine into the lane's curve, and the part's
		// events are left out of the channel's controller stream, which then plays only the combined curve.
		struct MergeLaneSegment
		{
			bool beforeFirst = false;
			bool gap = false;
			bool hasNext = false;
			RenderAutomationPoint active;
			RenderAutomationPoint next;
			double value = 0.0;

			double valueAt(int64_t position) const;
		};

		double mergeLaneBetween(const RenderAutomationPoint& from, const RenderAutomationPoint& to, int64_t position)
		{
			if (position <= from.position)
				return from.value;
			if (position >= to.position)
				return to.value;
			const auto span = static_cast<double>(to.position - from.position);
			if (from.shape == AutomationShape::Step)
				return from.value;
			if (from.shape == AutomationShape::Linear)
			{
				const double fraction = static_cast<double>(position - from.position) / span;
				return from.value + ((to.value - from.value) * fraction);
			}
			const int64_t start =
				from.position + (((position - from.position) / g_automationInterval) * g_automationInterval);
			const int64_t end = std::min<int64_t>(start + g_automationInterval, to.position);
			const double x0 = static_cast<double>(start - from.position) / span;
			const double x1 = static_cast<double>(end - from.position) / span;
			const double a = from.value + ((to.value - from.value) * automationBend(x0, from.curve));
			const double b =
				end == to.position ? to.value : from.value + ((to.value - from.value) * automationBend(x1, from.curve));
			return a + ((b - a) * (static_cast<double>(position - start) / static_cast<double>(end - start)));
		}

		MergeLaneSegment mergeLaneSegmentAt(const Points& points, int64_t at)
		{
			MergeLaneSegment result;
			const auto next = std::upper_bound(points.begin(), points.end(), at,
				[](int64_t position, const RenderAutomationPoint& point) { return position < point.position; });
			if (next == points.begin())
			{
				result.beforeFirst = true;
				result.active = points.front();
				result.value = points.front().value;
				result.gap = points.front().gap;
				return result;
			}
			result.active = *std::prev(next);
			if (result.active.gap)
			{
				result.gap = true;
				result.value = result.active.value;
				return result;
			}
			if (next == points.end())
			{
				result.value = result.active.value;
				return result;
			}
			result.hasNext = true;
			result.next = *next;
			result.value = mergeLaneBetween(result.active, result.next, at);
			return result;
		}

		double MergeLaneSegment::valueAt(int64_t position) const
		{
			if (beforeFirst || gap || !hasNext)
				return active.value;
			return mergeLaneBetween(active, next, position);
		}

		struct MergePartCurve
		{
			int64_t start = 0;
			int64_t end = 0;
			int64_t holdEnd = std::numeric_limits<int64_t>::max();
			std::vector<std::pair<int64_t, double>> events; // sorted by position
		};

		// The part's controller value at a position, or none where the part has no data in this merge mode.
		std::optional<double> mergePartValue(
			const std::vector<MergePartCurve>& parts, CcAutomationMergeMode mode, int64_t at)
		{
			std::optional<double> result;
			int64_t chosen = std::numeric_limits<int64_t>::min();
			for (const MergePartCurve& part : parts)
			{
				if (part.events.empty())
					continue;
				std::optional<double> value;
				if (mode == CcAutomationMergeMode::Replace2LastValueContinues)
				{
					const int64_t first = part.events.front().first;
					if (at >= first && at < part.end)
					{
						const auto found = std::upper_bound(part.events.begin(), part.events.end(), at,
							[](int64_t position, const std::pair<int64_t, double>& event)
							{ return position < event.first; });
						value = std::prev(found)->second;
					}
					else if (at >= part.end && at < part.holdEnd)
					{
						value = part.events.back().second;
					}
				}
				else if (at >= part.start && at < part.end)
				{
					const auto found = std::upper_bound(part.events.begin(), part.events.end(), at,
						[](int64_t position, const std::pair<int64_t, double>& event)
						{ return position < event.first; });
					value = found == part.events.begin() ? part.events.front().second : std::prev(found)->second;
				}
				if (value && (!result || part.start >= chosen))
				{
					result = value;
					chosen = part.start;
				}
			}
			return result;
		}

		struct MergeOutput
		{
			bool gap = false;
			bool usesLane = true;
			double constant = 0.0;
			double scale = 1.0;
			double offset = 0.0;

			double eval(double lane) const
			{
				if (gap)
					return 0.0;
				if (!usesLane)
					return std::clamp(constant, 0.0, 1.0);
				return std::clamp((scale * lane) + offset, 0.0, 1.0);
			}
		};

		MergeOutput mergeOutputFor(
			const MergeLaneSegment& segment, const std::optional<double>& part, CcAutomationMergeMode mode)
		{
			MergeOutput output;
			if (segment.gap)
			{
				if (part)
				{
					output.usesLane = false;
					output.constant = *part;
				}
				else
				{
					output.gap = true;
				}
				return output;
			}
			switch (mode)
			{
			case CcAutomationMergeMode::Replace1PartRange:
			case CcAutomationMergeMode::Replace2LastValueContinues:
				if (part)
				{
					output.usesLane = false;
					output.constant = *part;
				}
				break;
			case CcAutomationMergeMode::Average:
				if (part)
				{
					output.scale = 0.5;
					output.offset = 0.5 * *part;
				}
				break;
			case CcAutomationMergeMode::Modulation:
				if (part)
				{
					output.scale = 2.0 * *part;
					output.offset = 0.0;
				}
				break;
			case CcAutomationMergeMode::UseGlobalSettings:
				break;
			}
			return output;
		}

		// Merges a controller's MIDI part data and automation lane into combined lane points, per the merge mode.
		Points mergeControlledPoints(
			const Points& lanePoints, const std::vector<MergePartCurve>& parts, CcAutomationMergeMode mode)
		{
			std::vector<int64_t> breaks;
			for (const RenderAutomationPoint& point : lanePoints)
				breaks.push_back(point.position);
			// A curve plays as straight pieces on the 64-sample grid counted from the point it starts at. Break it on
			// that grid, so the merged points keep its shape and clamping between points is seen.
			for (size_t i = 0; i + 1 < lanePoints.size(); ++i)
			{
				if (lanePoints[i].shape != AutomationShape::Curve)
					continue;
				for (int64_t at = lanePoints[i].position + g_automationInterval; at < lanePoints[i + 1].position;
					at += g_automationInterval)
					breaks.push_back(at);
			}
			for (const MergePartCurve& part : parts)
			{
				breaks.push_back(part.start);
				breaks.push_back(part.end);
				for (const auto& event : part.events)
					breaks.push_back(event.first);
			}
			std::sort(breaks.begin(), breaks.end());
			breaks.erase(std::unique(breaks.begin(), breaks.end()), breaks.end());
			// Where a scaled lane segment crosses 0 or 1 between two breaks, break there too: the clamp is flat past
			// it, which endpoints clamped alone would miss.
			std::vector<int64_t> crossings;
			for (size_t i = 0; i + 1 < breaks.size(); ++i)
			{
				const int64_t a = breaks[i];
				const int64_t b = breaks[i + 1];
				const MergeLaneSegment segment = mergeLaneSegmentAt(lanePoints, a);
				if (b <= a || segment.gap || segment.beforeFirst || !segment.hasNext ||
					segment.active.shape == AutomationShape::Step)
					continue;
				const std::optional<double> part = mergePartValue(parts, mode, a);
				const MergeOutput output = mergeOutputFor(segment, part, mode);
				if (output.gap || !output.usesLane)
					continue;
				const double laneA = segment.valueAt(a);
				const double laneB = segment.valueAt(b);
				const double ua = (output.scale * laneA) + output.offset;
				const double ub = (output.scale * laneB) + output.offset;
				const double span = ub - ua;
				if (std::abs(span) < 1e-12)
					continue;
				for (const double bound : {0.0, 1.0})
				{
					if ((ua - bound) * (ub - bound) >= 0.0)
						continue;
					const double at = static_cast<double>(a) +
						((static_cast<double>(b) - static_cast<double>(a)) * (bound - ua) / span);
					const auto crossing = static_cast<int64_t>(std::llround(at));
					if (crossing > a && crossing < b)
						crossings.push_back(crossing);
				}
			}
			if (!crossings.empty())
			{
				for (const int64_t crossing : crossings)
					breaks.push_back(crossing);
				std::sort(breaks.begin(), breaks.end());
				breaks.erase(std::unique(breaks.begin(), breaks.end()), breaks.end());
			}

			Points merged;
			MergeOutput previous;
			MergeLaneSegment previousSegment;
			bool havePrevious = false;
			AutomationShape previousShape = AutomationShape::Step;
			for (const int64_t at : breaks)
			{
				const MergeLaneSegment segment = mergeLaneSegmentAt(lanePoints, at);
				const std::optional<double> part = mergePartValue(parts, mode, at);
				const MergeOutput output = mergeOutputFor(segment, part, mode);
				const double value = output.eval(segment.value);
				AutomationShape shape = AutomationShape::Step;
				if (!output.gap && output.usesLane)
				{
					shape = segment.gap || segment.beforeFirst ? AutomationShape::Step : segment.active.shape;
					if (!segment.hasNext)
						shape = AutomationShape::Step;
					if (shape == AutomationShape::Curve)
						shape = AutomationShape::Linear; // broken into straight pieces on the grid above
				}
				if (havePrevious && !previous.gap && previous.usesLane && previousShape != AutomationShape::Step)
				{
					const double left = previous.eval(previousSegment.valueAt(at));
					if (output.gap || std::abs(left - value) > 1e-9)
						merged.push_back({at, left, AutomationShape::Step, 0.0, false});
				}
				merged.push_back({at, output.gap ? 0.0 : value, shape, 0.0, output.gap});
				previous = output;
				previousSegment = segment;
				previousShape = shape;
				havePrevious = true;
			}
			return merged;
		}

		void mergeControllerAutomation(const Project& project, RenderChannel& channel)
		{
			if (channel.type != TrackType::Midi && channel.type != TrackType::Instrument)
				return;
			std::vector<bool> removed(channel.controllers.size(), false);
			bool changed = false;
			for (RenderAutomationLane& lane : channel.automation)
			{
				if (lane.target.type != AutomationTargetType::Controller || lane.target.number >= 128 ||
					lane.points.empty())
					continue;
				std::map<int32_t, std::vector<std::pair<int64_t, double>>> perPart;
				std::vector<size_t> matched;
				for (size_t i = 0; i < channel.controllers.size(); ++i)
				{
					if (removed[i])
						continue;
					const RenderController& controller = channel.controllers[i];
					if (controller.type != ControllerType::Control || controller.number != lane.target.number ||
						controller.channel != lane.target.channel || controller.part < 0 ||
						static_cast<size_t>(controller.part) >= channel.midiParts.size())
						continue;
					perPart[controller.part].emplace_back(
						controller.position, static_cast<double>(controller.value) / 4294967295.0);
					matched.push_back(i);
				}
				if (matched.empty())
					continue;
				std::vector<MergePartCurve> parts;
				parts.reserve(perPart.size());
				for (auto& [index, events] : perPart)
				{
					std::stable_sort(
						events.begin(), events.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
					const RenderPart& range = channel.midiParts[static_cast<size_t>(index)];
					MergePartCurve curve;
					curve.start = range.start;
					curve.end = range.end;
					const auto nextPoint = std::lower_bound(lane.points.begin(), lane.points.end(), range.end,
						[](const RenderAutomationPoint& point, int64_t position) { return point.position < position; });
					if (nextPoint != lane.points.end())
						curve.holdEnd = nextPoint->position;
					curve.events = std::move(events);
					parts.push_back(std::move(curve));
				}
				std::stable_sort(parts.begin(), parts.end(),
					[](const MergePartCurve& a, const MergePartCurve& b) { return a.start < b.start; });
				CcAutomationMergeMode mode = project.ccAutomation.mergeMode(lane.target.number);
				if (mode == CcAutomationMergeMode::UseGlobalSettings)
					mode = project.ccAutomation.globalMergeMode;
				lane.points = mergeControlledPoints(lane.points, parts, mode);
				for (const size_t i : matched)
					removed[i] = true;
				changed = true;
			}
			if (!changed)
				return;
			std::vector<RenderController> kept;
			kept.reserve(channel.controllers.size());
			for (size_t i = 0; i < channel.controllers.size(); ++i)
				if (!removed[i])
					kept.push_back(std::move(channel.controllers[i]));
			channel.controllers = std::move(kept);
		}

		// VCA faders (docs/features/link-groups.md): each channel's volume, static and automated, times the volume of
		// every VCA fader that controls it, and the VCA faders with the channels whose sum their meters show.
		// vcaCurves: the VCA faders' volume automation that plays, by channel.
		void applyVcaFaders(
			const Project& project, const std::map<ObjectId, Points>& vcaCurves, RenderSnapshot& snapshot)
		{
			for (const ObjectId trackId : project.trackOrder())
				if (const Track& track = project.trackById.at(trackId);
					track.type == TrackType::Vca && track.channel != 0)
					snapshot.vcas.push_back({track.channel, {}});
			for (size_t index = 0; index < snapshot.channels.size(); ++index)
			{
				RenderChannel& channel = snapshot.channels[index];
				const std::vector<ObjectId> chain = vcaChain(project, channel.id);
				if (chain.empty() || channel.format == ChannelFormat::None)
					continue;
				for (RenderVca& vca : snapshot.vcas)
					if (std::find(chain.begin(), chain.end(), vca.id) != chain.end())
						vca.channels.push_back(static_cast<int>(index));
				double factor = 1.0;
				std::vector<const Points*> curves;
				for (const ObjectId vca : chain)
				{
					const auto curve = vcaCurves.find(vca);
					if (curve != vcaCurves.end())
						curves.push_back(&curve->second);
					else
						factor *= volumeGain(project.channels.at(vca).volume);
				}
				const auto own = std::find_if(channel.automation.begin(), channel.automation.end(),
					[](const RenderAutomationLane& lane) { return lane.target.type == AutomationTargetType::Volume; });
				if (curves.empty())
				{
					channel.volume *= factor;
					if (own != channel.automation.end())
						for (RenderAutomationPoint& point : own->points)
							point.value *= factor;
					continue;
				}
				if (own != channel.automation.end())
				{
					// The product has no gaps: the channel's own gaps play its static volume.
					for (RenderAutomationPoint& point : own->points)
						if (point.gap)
						{
							point.value = channel.volume;
							point.gap = false;
						}
					curves.push_back(&own->points);
					own->points = multiplied(curves, factor);
					continue;
				}
				RenderAutomationLane lane;
				lane.target.type = AutomationTargetType::Volume;
				lane.points = multiplied(curves, factor * channel.volume);
				channel.automation.push_back(std::move(lane));
			}
		}
	}

	double volumeGain(double decibels)
	{
		return decibels <= g_minChannelVolume ? 0.0 : std::pow(10.0, decibels / 20.0);
	}

	std::vector<RenderAutomationPoint> volumeWithVca(
		const Project& project, ObjectId channel, const std::vector<ObjectId>& vcas)
	{
		std::vector<Points> curves;
		double factor = 1.0;
		std::vector<ObjectId> ids{channel};
		ids.insert(ids.end(), vcas.begin(), vcas.end());
		for (const ObjectId id : ids)
		{
			const Channel& each = project.channels.at(id);
			const auto lane = std::find_if(project.automation.begin(), project.automation.end(),
				[&each, &project](const auto& entry)
				{
					const AutomationLane& candidate = entry.second;
					return candidate.track == each.track && candidate.target.type == AutomationTargetType::Volume &&
						readsAutomation(candidate, project.automationSettings) && !candidate.points.empty();
				});
			if (lane == project.automation.end())
				factor *= volumeGain(each.volume);
			else
				curves.push_back(playedPoints(project, lane->second, volumeGain(each.volume), true));
		}
		if (curves.empty())
			return {};
		std::vector<const Points*> pointers;
		pointers.reserve(curves.size());
		for (const Points& curve : curves)
			pointers.push_back(&curve);
		return multiplied(pointers, factor);
	}

	std::map<ObjectId, SourceNote> sourceNotes(const Project& project, const MidiPart& part)
	{
		std::map<ObjectId, SourceNote> played;
		const ChordFollower follower(project, part.track);
		const PartNotes notes(
			project, part, follower, project.channels.at(project.trackById.at(part.track).channel).modifiers);
		for (const auto& [id, note] : part.notes)
			if (const std::optional<PartNotes::Played> plays = notes.play(part.id, id, note))
				played[id] = {plays->pitch, plays->velocity, plays->channel};
		return played;
	}

	bool RenderNote::playsOn(uint64_t pass, uint16_t& playedVelocity) const noexcept
	{
		if (roll.probability < 1.0 && midi::rollChance(roll.seed, 1, pass) >= roll.probability)
			return false;
		if (roll.velocityVariance == 0.0)
		{
			playedVelocity = velocity;
			return true;
		}
		const double varied =
			roll.velocity.base * (1.0 + (roll.velocityVariance * midi::rollChance(roll.seed, 2, pass)));
		const auto v =
			static_cast<uint16_t>(std::clamp<int64_t>(std::llround(varied), 0, static_cast<int64_t>(g_maxVelocity)));
		if (!midi::applyVelocityChain(roll.velocity, v, playedVelocity))
			return false;
		const int midi1 = midi::velocityToMidi1(playedVelocity);
		return midi1 >= roll.layerLow && midi1 <= roll.layerHigh &&
			midi::applyVelocityChain(roll.layerVelocity, playedVelocity, playedVelocity);
	}

	bool mutedByButton(const Project& project, ObjectId track)
	{
		return folderHas(project, track, &Track::mute) ||
			(project.channels.at(project.trackById.at(track).channel).mute && !playsMuteLane(project, track));
	}

	void moveAudio(std::vector<RenderAudioEvent>& events, time::Samples by)
	{
		for (RenderAudioEvent& event : events)
		{
			event.start += by;
			if (event.partEnd != std::numeric_limits<time::Samples>::max())
				event.partEnd += by;
		}
	}

	namespace
	{
		std::optional<bool> sideChainEnabled(
			std::optional<bool> enabled, bool hasSources, const std::set<ObjectId>& destinations, ObjectId slot)
		{
			if (hasSources || destinations.count(slot) != 0)
				return enabled.value_or(true);
			return enabled;
		}

		// An insert slot of a channel or an output bus; what it is routed to is resolved once every channel has its
		// index.
		RenderSlot insertSlot(
			const Project& project, const Slot& slot, bool preFader, const std::set<ObjectId>& sideChainDestinations)
		{
			RenderSlot render;
			render.id = slot.id;
			render.plugin = slot.plugin;
			render.bypass = slot.bypass;
			render.active = slot.active;
			render.sideChainEnabled =
				sideChainEnabled(slot.sideChainEnabled, !slot.sideChain.empty(), sideChainDestinations, slot.id);
			// A built-in effect switches its side-chain input between blocks, so with nothing connected an unset
			// switch means off; leaving it on would feed the detector silence.
			if (processors::findBuiltinPlugin(slot.plugin) != nullptr)
				render.sideChainEnabled = render.sideChainEnabled.value_or(false);
			render.preFader = preFader;
			render.parameters = slot.parameters;
			render.state = slot.state;
			if (const auto reported = project.pluginParameters.find(slot.id);
				reported != project.pluginParameters.end())
				for (const PluginParameter& parameter : reported->second)
					if (parameter.automatable && !parameter.hidden && !parameter.readOnly)
						render.parameterInfos.push_back(
							{parameter.id, parameter.minimum, parameter.maximum, parameter.defaultValue,
								parameter.value, parameter.stepped, parameter.fromPlugin, parameter.interpolates});
			return render;
		}

		// Side-chain sources by their channels' indices and levels, without those of channels that are gone.
		std::vector<RenderSideChainSource> sideChainSources(
			const std::vector<SideChainSource>& sources, const std::map<ObjectId, int>& channelIndex)
		{
			std::vector<RenderSideChainSource> sideChain;
			for (const SideChainSource& source : sources)
				if (const auto found = channelIndex.find(source.channel); found != channelIndex.end())
					sideChain.push_back({source.input, found->second,
						source.enabled ? static_cast<float>(volumeGain(source.level)) : 0.0f, source.preFader});
			return sideChain;
		}

		// Configured connections switch on the target's ports in automatic mode, including off sends and direct routes.
		std::set<ObjectId> fedPlugins(const Project& project)
		{
			std::set<ObjectId> sideChainDestinations;
			const auto addSideChainDestination = [&](ObjectId destination, uint32_t input)
			{
				if (destination != 0 && input < g_stripSideChainInput && isSideChainDestination(project, destination))
					sideChainDestinations.insert(destination);
			};
			for (const auto& entry : project.channels)
			{
				const Channel& channel = entry.second;
				if (channel.format == ChannelFormat::None)
					continue;
				const std::array<uint32_t, g_maxDirectRoutes>& inputs = channel.directRouting.sideChainInputs;
				addSideChainDestination(channel.output, inputs[0]);
				for (size_t slot = 1; slot < g_maxDirectRoutes; ++slot)
					addSideChainDestination(channel.directRouting.destinations[slot - 1], inputs[slot]);
				for (const Send& send : channel.sends)
					addSideChainDestination(send.destination, send.sideChainInput);
			}
			return sideChainDestinations;
		}

		// The side-chain sources of the output busses' inserts. A bus is no channel, so solo doesn't link them.
		// And those of their strips (#3370).
		void resolveBusSideChains(const Project& project, const std::map<ObjectId, int>& busIndex,
			const std::map<ObjectId, int>& channelIndex, RenderSnapshot& snapshot)
		{
			for (RenderBus& bus : snapshot.busses)
				for (RenderSlot& slot : bus.slots)
					slot.sideChain = sideChainSources(project.slots.at(slot.id).sideChain, channelIndex);
			for (const Bus& bus : project.busses)
				if (const auto render = busIndex.find(bus.id); render != busIndex.end())
					snapshot.busses[static_cast<size_t>(render->second)].stripSideChain =
						sideChainSources(bus.stripSideChain, channelIndex);
		}

		// Whether a track's own events and parts play: a frozen track's don't, its freeze file does.
		bool playsTrack(const Project& project, ObjectId track)
		{
			const Track& found = project.trackById.at(track);
			return found.enabled && !found.frozen;
		}

		// The layers whose source's parts play through its MIDI inserts below the divider (those above it play its
		// input alone) or a mute lane: RenderChannel::layerFeed, by the layer's track. Before the channels have parts.
		using LayerFeeds = std::map<ObjectId, std::shared_ptr<RenderChannel>>;
		LayerFeeds makeLayerFeeds(
			const Project& project, const RenderSnapshot& snapshot, const std::map<ObjectId, int>& trackChannel)
		{
			LayerFeeds layerFeeds;
			for (const LayeredInstrument& layered : project.layered)
			{
				const RenderChannel& source = snapshot.channels[static_cast<size_t>(trackChannel.at(layered.source))];
				midi::EffectRack inserts = source.midiInserts;
				for (size_t slot = 0; slot < inserts.divider && slot < inserts.slots.size(); ++slot)
					inserts.slots[slot] = midi::EffectSlot();
				const bool changes = !inserts.bypass &&
					std::any_of(inserts.slots.begin(), inserts.slots.end(),
						[](const midi::EffectSlot& slot) { return slot.on && !slot.effect.empty(); });
				if (!changes && !playsMuteLane(project, layered.source))
					continue;
				inserts.divider = 0;
				for (const InstrumentLayer& layer : layered.layers)
				{
					const RenderChannel& to = snapshot.channels[static_cast<size_t>(trackChannel.at(layer.track))];
					if (to.layerOf < 0 || !playsTrack(project, layer.track))
						continue;
					// The source's channel, which has no parts or lanes yet, without what isn't its own events' way to
					// the layer: its sends, its drum sounds' outputs and what its input has been through already.
					auto feed = std::make_shared<RenderChannel>(source);
					feed->midiInserts = inserts;
					feed->midiSends = {};
					feed->midiSendOutputs = RenderChannel().midiSendOutputs;
					feed->soundOutputs.clear();
					for (LiveDrumNote& drum : feed->drumInput)
						drum.output = 0;
					feed->expressionInputs = {};
					feed->expressesMidi = feed->overdubsExpression = feed->latchesExpression = false;
					feed->expressionBypass = source.expressionBypass || to.expressionBypass;
					feed->delay += to.delay;
					layerFeeds[layer.track] = std::move(feed);
				}
			}
			return layerFeeds;
		}

		// What an automation lane of a layered instrument's source plays on a layer, through its filter, or nothing.
		// fed: the layer has a feed, which has the source's inserts and its mute.
		std::optional<AutomationTarget> layerTarget(AutomationTarget target, const InstrumentLayer& layer, bool fed)
		{
			switch (target.type)
			{
			case AutomationTargetType::MidiEffect:
				if (!fed || target.number >= midi::g_effectSlots)
					return std::nullopt;
				target.number = static_cast<uint8_t>(target.number + midi::g_feedSlots);
				return target;
			case AutomationTargetType::Mute:
				return fed ? std::optional(target) : std::nullopt;
			default:
				return layerLaneTarget(target, layer);
			}
		}

		bool isPedal(const AutomationTarget& target)
		{
			return target.type == AutomationTargetType::Controller && graph::holdsNotes(target.number);
		}

		// Sets or clears a pedal in RenderChannel::layerPedals.
		void setLayerPedal(RenderChannel& channel, const AutomationTarget& pedal, bool plays)
		{
			uint16_t& bits = channel.layerPedals.at((pedal.number - 64U) / 2U); // CC 64, 66 and 69
			const unsigned bit = 1U << (pedal.channel & 15U);
			bits = static_cast<uint16_t>(plays ? bits | bit : bits & ~bit);
		}

		// Lifts the pedal that a lane of a layered instrument's source holds on a layer where the source's mute curve
		// mutes, as takeFeed does with those of its parts.
		void liftPedal(RenderAutomationLane& lane, const Points& mute)
		{
			if (lane.points.empty() || mute.empty())
				return;
			// Before its first point the lane has that one's value, which the merged lane needs a point for.
			if (const RenderAutomationPoint first = lane.points.front();
				!first.gap && first.position > mute.front().position)
				lane.points.insert(lane.points.begin(),
					{std::min<time::Samples>(mute.front().position, 0), first.value, AutomationShape::Step, 0.0,
						false});
			const RoutedLane routed{0, 1, lane};
			lane = mergeRouted({&routed}, {{1, mute}});
			for (RenderAutomationPoint& point : lane.points)
				if (point.gap && mutedAt(mute, point.position))
					point.gap = false; // its value is 0
		}

		// Hermode tuning (#3375, reference manual pp. 1101-1103): the project's HMT type and depth retune the notes of
		// channels with Apply Tuning, following the notes of channels with Use for Analysis that sound at the same
		// time, also when another track's solo silences them. The retuning reaches the instrument as the notes' Tuning
		// note expressions, added to any tuning a note has of its own, at its start and whenever a note that starts
		// changes the sounding harmony. Notes that end leave the tuning of those that still sound as it was.
		void applyHermode(const Project& project, RenderSnapshot& snapshot)
		{
			const midi::HmtType type = midi::hmtTypeFromString(project.setup.hmtType).value_or(midi::HmtType::None);
			if (type == midi::HmtType::None || project.setup.hmtDepth <= 0)
				return;
			const uint32_t tuning = plugin::expressionId(plugin::NoteExpression::Tuning);
			const double depth =
				static_cast<double>(std::clamp(project.setup.hmtDepth, 0, midi::g_hmtMaxDepth)) / 100.0;
			struct Voice
			{
				size_t channel = 0;
				RenderNote* note = nullptr;
				bool analysis = false;
				bool tuned = false;
				bool emits = false;
			};
			std::vector<Voice> voices;
			for (size_t c = 0; c < snapshot.channels.size(); ++c)
			{
				RenderChannel& channel = snapshot.channels[c];
				const bool enabled = project.trackById.at(channel.track).enabled;
				const bool bypass = channel.modifiers.bypass;
				const bool heard = !channel.quiet && !channel.muted && !bypass && enabled;
				const bool analyzes = channel.modifiers.useForAnalysis && !bypass && enabled && !channel.muted;
				const bool applies = channel.modifiers.applyTuning && heard;
				if (!analyzes && !applies)
					continue;
				const bool tunedFlag = channel.modifiers.applyTuning && !bypass;
				const auto add = [&](std::vector<RenderNote>& notes, bool analysis, bool tuned, bool emits)
				{
					for (RenderNote& note : notes)
					{
						if (note.keySwitch || note.end <= note.start)
							continue;
						voices.push_back({c, &note, analysis, tuned, emits});
					}
				};
				if (channel.quiet && channel.type == TrackType::Midi)
				{
					if (analyzes)
						add(channel.analysisNotes, true, tunedFlag, false);
					continue;
				}
				if (channel.quiet || channel.muted)
				{
					if (analyzes)
						add(channel.notes, true, tunedFlag, false);
					continue;
				}
				if (channel.modifiers.useForAnalysis || channel.modifiers.applyTuning)
					add(channel.notes, analyzes, tunedFlag, applies);
			}
			if (voices.empty())
				return;

			std::vector<size_t> order(voices.size());
			std::iota(order.begin(), order.end(), size_t{0});
			std::stable_sort(order.begin(), order.end(),
				[&voices](size_t a, size_t b) { return voices[a].note->start < voices[b].note->start; });
			struct Segment
			{
				time::Samples time = 0;
				double cents = 0.0;
			};
			std::vector<std::vector<Segment>> segments(voices.size());
			std::vector<midi::HmtNote> sounding;
			std::vector<double> cents;
			std::vector<size_t> active;
			std::array<double, 128> previous{};
			size_t next = 0;
			while (next < order.size())
			{
				const time::Samples at = voices[order[next]].note->start;
				active.erase(std::remove_if(active.begin(), active.end(),
								 [&voices, at](size_t v) { return voices[v].note->end <= at; }),
					active.end());
				while (next < order.size() && voices[order[next]].note->start == at)
					active.push_back(order[next++]);
				sounding.resize(active.size());
				cents.resize(active.size());
				for (size_t i = 0; i < active.size(); ++i)
				{
					const Voice& voice = voices[active[i]];
					sounding[i] = {voice.note->pitch, voice.analysis, voice.tuned};
				}
				midi::hermodeOffsets(sounding.data(), active.size(), type, project.setup.hmtDepth,
					type == midi::HmtType::Baroque ? previous.data() : nullptr, cents.data());
				if (type == midi::HmtType::Baroque)
					for (size_t i = 0; i < active.size(); ++i)
						if (sounding[i].analysis)
						{
							const double raw = cents[i] / depth;
							const int pitchClass = ((sounding[i].pitch % 12) + 12) % 12;
							for (int pitch = pitchClass; pitch < 128; pitch += 12)
								previous[static_cast<size_t>(pitch)] = raw;
						}
				for (size_t i = 0; i < active.size(); ++i)
				{
					const size_t v = active[i];
					if (!voices[v].emits)
						continue;
					std::vector<Segment>& list = segments[v];
					if (list.empty() ? cents[i] != 0.0 : list.back().cents != cents[i])
						list.push_back({at, cents[i]});
				}
			}

			struct OwnPoint
			{
				time::Samples position = 0;
				double value = 0.0;
				size_t index = 0;
			};
			const auto offsetAt = [](const std::vector<Segment>& list, time::Samples at)
			{
				const auto found = std::upper_bound(list.begin(), list.end(), at,
					[](time::Samples time, const Segment& segment) { return time < segment.time; });
				return found == list.begin() ? 0.0 : std::prev(found)->cents;
			};
			std::vector<std::vector<size_t>> byChannel(snapshot.channels.size());
			for (size_t v = 0; v < voices.size(); ++v)
				if (voices[v].emits)
					byChannel[voices[v].channel].push_back(v);
			for (size_t c = 0; c < byChannel.size(); ++c)
			{
				if (byChannel[c].empty())
					continue;
				RenderChannel& channel = snapshot.channels[c];
				const auto keyOf = [](uint8_t pitch, uint8_t channelNumber, uint32_t output)
				{ return std::make_tuple(pitch, channelNumber, output); };
				std::map<std::tuple<uint8_t, uint8_t, uint32_t>, std::vector<size_t>> ownByNote;
				for (size_t e = 0; e < channel.expressions.size(); ++e)
					if (channel.expressions[e].type == tuning)
					{
						const RenderExpression& point = channel.expressions[e];
						ownByNote[keyOf(point.pitch, point.channel, point.output)].push_back(e);
					}
				for (auto& [key, indices] : ownByNote)
					std::stable_sort(indices.begin(), indices.end(), [&channel](size_t a, size_t b)
						{ return channel.expressions[a].position < channel.expressions[b].position; });
				std::vector<bool> adjusted(channel.expressions.size(), false);
				std::vector<RenderExpression> added;
				for (const size_t v : byChannel[c])
				{
					RenderNote& note = *voices[v].note;
					std::vector<OwnPoint> own;
					if (const auto found = ownByNote.find(keyOf(note.pitch, note.channel, note.output));
						found != ownByNote.end())
					{
						const std::vector<size_t>& indices = found->second;
						const auto first = std::lower_bound(indices.begin(), indices.end(), note.start,
							[&channel](size_t index, time::Samples start)
							{ return channel.expressions[index].position < start; });
						for (auto it = first; it != indices.end(); ++it)
						{
							const size_t index = *it;
							const RenderExpression& point = channel.expressions[index];
							if (point.position >= note.end && point.releaseOf != note.end)
								break;
							if (adjusted[index])
								continue;
							adjusted[index] = true;
							own.push_back({point.position, point.value, index});
						}
					}
					const std::vector<Segment>& list = segments[v];
					for (const OwnPoint& point : own)
						channel.expressions[point.index].value = point.value + (offsetAt(list, point.position) / 100.0);
					for (const Segment& segment : list)
					{
						if (segment.time < note.start || segment.time >= note.end)
							continue;
						const auto at = std::lower_bound(own.begin(), own.end(), segment.time,
							[](const OwnPoint& point, time::Samples time) { return point.position < time; });
						if (at != own.end() && at->position == segment.time)
							continue;
						const auto after = std::upper_bound(own.begin(), own.end(), segment.time,
							[](time::Samples time, const OwnPoint& point) { return time < point.position; });
						const double ownValue = after == own.begin() ? 0.0 : std::prev(after)->value;
						added.push_back({segment.time, note.pitch, note.channel, tuning,
							ownValue + (segment.cents / 100.0), note.output});
						if (segment.time == note.start)
							note.startsWith |= initialBit(tuning);
					}
				}
				channel.expressions.insert(channel.expressions.end(), added.begin(), added.end());
			}
		}

		// Moves by the delay, sorts and merges what a channel plays. early: some of it plays earlier by a delay.
		void finishChannel(const Project& project, RenderChannel& channel, bool early)
		{
			// The Object Mode's settings reach the audio only on an ADM object's source track (p. 853); the saved
			// values stay on the project's channel.
			channel.objectMode =
				std::any_of(project.adm.objects.begin(), project.adm.objects.end(), [&channel](const AdmObject& object)
					{ return !object.bed && object.track != 0 && object.track == channel.track; });
			if (!channel.objectMode)
			{
				channel.sections.surround.objectZones = g_objectZonesAll;
				channel.sections.surround.speakerSnap = false;
				channel.sections.surround.objectSize = 0.0;
			}
			if (channel.delay != 0)
				moveAudio(channel.audioEvents, channel.delay);
			if (early)
				for (std::vector<RenderController>* controllers : {&channel.controllers, &channel.preControllers})
					midi::startAtZero(
						*controllers, [](auto& each) -> auto& { return each; },
						[](const RenderController& each) { return uint64_t{each.output}; });
			std::stable_sort(channel.audioEvents.begin(), channel.audioEvents.end(),
				[](const RenderAudioEvent& a, const RenderAudioEvent& b) { return a.start < b.start; });
			// At one sample key switches come first (#175): at the project's start one can't come a sample before.
			// They keep the order the track sent them in, whatever their pitch, so that the instrument ends in the
			// slot the track sent last (#1521).
			for (std::vector<RenderNote>* notes : {&channel.notes, &channel.preNotes})
				std::stable_sort(notes->begin(), notes->end(),
					[](const RenderNote& a, const RenderNote& b)
					{
						return std::make_tuple(a.start, !a.keySwitch, a.keySwitch ? 0 : a.pitch, -a.held) <
							std::make_tuple(b.start, !b.keySwitch, b.keySwitch ? 0 : b.pitch, -b.held);
					});
			for (std::vector<RenderController>* controllers : {&channel.controllers, &channel.preControllers})
				std::stable_sort(controllers->begin(), controllers->end(),
					[](const RenderController& a, const RenderController& b) { return a.position < b.position; });
			addInitialExpressions(channel.notes, channel.expressions);
			addInitialExpressions(channel.preNotes, channel.preExpressions);
			for (std::vector<RenderExpression>* expressions : {&channel.expressions, &channel.preExpressions})
				std::stable_sort(expressions->begin(), expressions->end(),
					[](const RenderExpression& a, const RenderExpression& b) { return a.position < b.position; });
			// The parts by start; their controller events keep pointing at them.
			std::vector<size_t> byStart(channel.midiParts.size());
			std::iota(byStart.begin(), byStart.end(), size_t{0});
			std::stable_sort(byStart.begin(), byStart.end(),
				[&channel](size_t a, size_t b) { return channel.midiParts[a].start < channel.midiParts[b].start; });
			std::vector<int32_t> moved(byStart.size());
			std::vector<RenderPart> parts;
			parts.reserve(byStart.size());
			for (size_t i = 0; i < byStart.size(); ++i)
			{
				moved[byStart[i]] = static_cast<int32_t>(i);
				parts.push_back(channel.midiParts[byStart[i]]);
			}
			channel.midiParts = std::move(parts);
			for (std::vector<RenderController>* controllers : {&channel.controllers, &channel.preControllers})
				for (RenderController& controller : *controllers)
					if (controller.part >= 0)
						controller.part = moved[static_cast<size_t>(controller.part)];
			mergeControllerAutomation(project, channel);
		}

		// The layers of layered instruments play what is played into the source too, unless its mute button or its
		// disabled track silences them.
		void markLayers(const Project& project, const std::map<ObjectId, int>& channelIndex, RenderSnapshot& snapshot)
		{
			for (const LayeredInstrument& layered : project.layered)
			{
				const int from = channelIndex.at(project.trackById.at(layered.source).channel);
				const bool silenced =
					snapshot.channels[static_cast<size_t>(from)].muted || !project.trackById.at(layered.source).enabled;
				for (const InstrumentLayer& layer : layered.layers)
				{
					const int to = channelIndex.at(project.trackById.at(layer.track).channel);
					RenderChannel& render = snapshot.channels[static_cast<size_t>(to)];
					render.layerMuted = silenced;
					if (silenced)
						continue;
					render.layerOf = from;
					render.layer = layer;
				}
			}
		}

		// A quiet MIDI channel's notes for Hermode tuning's analysis (#3375), which don't play.
		void compileAnalysisNotes(const Project& project, ObjectId partId, const MidiPart& part,
			const ChordFollower& follower, RenderChannel& channel)
		{
			RenderChannel analysis;
			analysis.modifiers = channel.modifiers;
			analysis.expressionBypass = channel.expressionBypass;
			analysis.soundOutputs = channel.soundOutputs;
			compilePart(project, partId, part, follower, analysis, channel.delay, nullptr);
			channel.analysisNotes.insert(channel.analysisNotes.end(), analysis.notes.begin(), analysis.notes.end());
		}
	}

	namespace
	{
		// The head-locked signal (pp. 861, 865): what the channel whose post-fader audio the decoder adds to its output
		// plays is heard with the channel, so solo keeps the two heard together.
		void addHeadLockedFeed(const Channel& channel, RenderChannel& render,
			const std::map<ObjectId, int>& channelIndex, std::vector<std::vector<size_t>>& feeds, size_t self)
		{
			if (channel.decoderSideChain == 0 || channel.decoderSideChain == channel.id)
				return;
			const auto source = channelIndex.find(channel.decoderSideChain);
			if (source == channelIndex.end())
				return;
			render.decoderSideChain = source->second;
			feeds[static_cast<size_t>(source->second)].push_back(self);
		}

		// The channel's cue sends, by the index of each cue mix in the snapshot's busses. A cue send converts its own
		// audio where the channel is wider than its cue mix (p. 831): pannerFor gives it the converter, and a decoder
		// it has no Ambisonics for.
		void addCueSends(const RenderSnapshot& snapshot, const Channel& sourceChannel,
			const std::array<int, g_maxCueMixes>& cueBusses, RenderChannel& render)
		{
			for (size_t slot = 0; slot < g_maxCueMixes && render.format != ChannelFormat::None; ++slot)
			{
				const int bus = cueBusses[slot];
				if (bus < 0)
					continue;
				const CueSend& send = sourceChannel.cueSends[slot];
				const Panner panner = pannerFor(render.format, snapshot.busses[static_cast<size_t>(bus)].format);
				render.cueSends.push_back({static_cast<int>(slot), bus,
					send.on && !sourceChannel.cueSendsBypass ? static_cast<float>(volumeGain(send.level)) : 0.0f,
					send.preFader, send.pan, panner == Panner::Decoder ? Panner::None : panner, send.surround,
					send.speakers, send.converter});
			}
		}

		// The first direct routing slot defines the channel width for the panner, which puts out that width.
		void addPanner(const Project& project, ChannelFormat width, RenderChannel& render)
		{
			if (width == ChannelFormat::None)
				return;
			render.panner = pannerFor(render.format, width);
			render.panned = pannerOutput(render.panner, width);
			if (render.panner == Panner::Converter)
				render.converter = project.channels.at(render.id).sections.converter;
		}
	}

	std::unique_ptr<const RenderSnapshot> compile(const Project& project, uint64_t revision,
		const RenderSnapshot* previous, uint64_t opened, const std::set<ObjectId>& unsilenced,
		const std::map<ObjectId, double>& liveFaders)
	{
		auto snapshot = std::make_unique<RenderSnapshot>();
		snapshot->revision = revision;
		snapshot->opened = opened;
		snapshot->sampleRate = project.sampleRate;
		snapshot->tempo = project.tempo;
		snapshot->signatures = project.signatures;
		snapshot->frameRate = project.setup.frameRate;
		snapshot->startTime = project.setup.startTime;
		ArrangerPlan plan = arrangerPlan(project);
		if (previous != nullptr && *previous->arranger == plan)
		{
			snapshot->arranger = previous->arranger;
		}
		else
		{
			// A new plan gets the next generation, so the transport can publish which one its state walks (#885).
			plan.generation = previous != nullptr ? previous->arranger->generation + 1 : 1;
			snapshot->arranger = std::make_shared<const ArrangerPlan>(std::move(plan));
		}
		snapshot->metronome = project.metronome;
		std::vector<ObjectId>& outputs = snapshot->metronome.outputs;
		outputs.erase(std::remove_if(outputs.begin(), outputs.end(),
						  [&project](ObjectId id)
						  {
							  return std::none_of(project.busses.begin(), project.busses.end(), [id](const Bus& bus)
								  { return bus.id == id && bus.direction == BusDirection::Output; });
						  }),
			outputs.end());
		if (outputs.empty() && mainMix(project) != 0)
			outputs.push_back(mainMix(project)); // the default output, also when the chosen busses are gone
		snapshot->chordPadKeys = chordPadKeys(project.chordPads);
		if (project.chordPads.snapPlayback)
			snapshot->chordPadKeys.snapTicks = project.quantize.grid.ticks();
		snapshot->panLaw = project.panLaw;
		snapshot->maxVolume = project.maxVolume;
		snapshot->recordBitDepth = project.setup.recordBitDepth;

		const std::set<ObjectId> sideChainDestinations = fedPlugins(project);

		std::map<ObjectId, int> busIndex;
		for (const Bus& bus : project.busses)
		{
			busIndex[bus.id] = static_cast<int>(snapshot->busses.size());
			snapshot->busses.push_back({bus.id, bus.direction, bus.format, bus.ports, -1, bus.parentChannels,
				bus.mainMix, bus.volume, 0, bus.sections, bus.directRouting, false, {}, {}});
			for (size_t slot = 0; slot < bus.slots.size(); ++slot)
				snapshot->busses.back().slots.push_back(insertSlot(
					project, project.slots.at(bus.slots[slot]), slot < bus.preFaderSlots, sideChainDestinations));
		}
		for (size_t i = 0; i < project.busses.size(); ++i)
			if (project.busses[i].parent != 0)
			{
				const ObjectId parent = project.busses[i].parent;
				if (const auto found = busIndex.find(parent); found != busIndex.end())
					snapshot->busses[i].parent = found->second;
				else
					snapshot->busses[i].parentChannel = parent;
			}
		// Cue mixes are output busses of a kind (#1865): their number finds the node a cue send plays into.
		std::array<int, g_maxCueMixes> cueBus;
		cueBus.fill(-1);
		for (const CueMix& cue : project.cueMixes)
		{
			if (cue.slot == 0 || cue.slot > g_maxCueMixes)
				continue;
			cueBus[cue.slot - 1] = static_cast<int>(snapshot->busses.size());
			RenderBus bus;
			bus.id = cue.id;
			bus.direction = BusDirection::Output;
			bus.format = cue.format;
			bus.ports = cue.ports;
			bus.cue = true;
			bus.cueSlot = cue.slot;
			snapshot->busses.push_back(std::move(bus));
		}
		std::map<ObjectId, int> mediaIndex;
		for (const auto& [id, media] : project.media)
		{
			mediaIndex[id] = static_cast<int>(snapshot->media.size());
			snapshot->media.push_back(
				{id, media.path, media.sampleRate, media.channels, media.length, {}, {}, {}, {}, {}});
		}
		for (const auto& [id, clip] : project.clips)
			snapshot->clips.push_back({id, clip.media, clip.fadeIn, clip.fadeOut});

		std::map<ObjectId, int> channelIndex;
		std::map<ObjectId, int> trackChannel;
		// The event edges (channel, instrument output) already left out below because they would close a loop, so
		// that the loop check of a later channel's outputs doesn't follow them (midiEventLoops).
		std::set<std::pair<ObjectId, ObjectId>> ignoredLoops;
		for (const ObjectId trackId : project.trackOrder())
		{
			const Track& track = project.trackById.at(trackId);
			if (track.channel == 0 || track.type == TrackType::Vca) // a VCA fader has no audio
				continue;
			const Channel& channel = project.channels.at(track.channel);
			channelIndex[channel.id] = static_cast<int>(snapshot->channels.size());
			trackChannel[trackId] = channelIndex[channel.id];
			RenderChannel render;
			render.id = channel.id;
			render.track = trackId;
			// A standalone return uses the same instrument processor path, without the track's own MIDI source.
			render.type = track.type == TrackType::RackInstrument ? TrackType::Instrument : track.type;
			render.format = channel.format;
			render.instrument = channel.instrumentActive ? channel.instrument : std::string();
			render.instrumentParameters = channel.instrumentParameters;
			// A plugin instrument, which the engine hosts in a slot of its own (#73). The channel's id is the slot's,
			// so the engine finds its processor by the channel.
			if (!render.instrument.empty() && processors::findBuiltin(render.instrument) == nullptr &&
				isPluginId(render.instrument))
			{
				RenderSlot slot;
				slot.id = channel.id;
				slot.plugin = render.instrument;
				slot.bypass = channel.instrumentBypass;
				slot.parameters = channel.instrumentParameters;
				slot.sideChainEnabled = sideChainEnabled(channel.instrumentSideChainEnabled,
					!channel.instrumentSideChain.empty(), sideChainDestinations, slot.id);
				slot.state = channel.instrumentState;
				if (const auto reported = project.pluginParameters.find(channel.id);
					reported != project.pluginParameters.end())
					for (const PluginParameter& parameter : reported->second)
						if (parameter.automatable && !parameter.hidden && !parameter.readOnly)
							slot.parameterInfos.push_back(
								{parameter.id, parameter.minimum, parameter.maximum, parameter.defaultValue,
									parameter.value, parameter.stepped, parameter.fromPlugin, parameter.interpolates});
				render.instrumentSlot = std::move(slot);
			}
			const auto path = [&project](ObjectId id)
			{
				const auto clip = project.clips.find(id);
				return clip != project.clips.end() ? project.media.at(clip->second.media).path : std::string();
			};
			if (render.instrument == "sampler")
			{
				render.samples = {path(channel.sample)};
			}
			else if (render.instrument == "drumMachine")
			{
				render.samples.resize(processors::g_drumPads);
				for (const auto& [pad, drum] : channel.pads)
					render.samples.at(static_cast<size_t>(pad)) = path(drum.sample);
			}
			for (size_t slotIndex = 0; slotIndex < channel.slots.size(); ++slotIndex)
			{
				const Slot& slot = project.slots.at(channel.slots[slotIndex]);
				if (track.frozen && track.frozen->inserts && slotIndex < channel.preFaderSlots)
					continue;
				render.slots.push_back(
					insertSlot(project, slot, slotIndex < channel.preFaderSlots, sideChainDestinations));
			}
			const auto liveFader = liveFaders.find(track.id);
			render.volume = volumeGain(liveFader != liveFaders.end() ? liveFader->second : channel.volume);
			render.pan = channel.pan;
			render.stereoPanner = channel.panner;
			render.panLeft = channel.panLeft;
			render.panRight = channel.panRight;
			render.panBypass = channel.panBypass;
			render.sections = channel.sections;
			render.midiVolume = channel.midiVolume;
			render.midiPan = channel.midiPan;
			render.program = channel.program;
			render.bank = channel.bank;
			render.midiChannel = static_cast<uint8_t>(channel.midiChannel.value_or(0));
			render.midiOutputPort = channel.midiPort;
			render.device = channel.device;
			render.inputChannel = static_cast<int8_t>(midi::trackMidiChannel(project, trackId).value_or(-1));
			render.modifiers = channel.modifiers;
			render.hmtType = midi::hmtTypeFromString(project.setup.hmtType).value_or(midi::HmtType::None);
			render.hmtDepth = project.setup.hmtDepth;
			render.expressionBypass = channel.noteExpression.bypass;
			render.expressesMidi = channel.noteExpression.recordMidi;
			render.overdubsExpression = channel.noteExpression.overdub;
			render.latchesExpression = channel.noteExpression.latchBuffer;
			for (const auto& [type, input] : channel.noteExpression.inputs)
				render.expressionInputs.at(static_cast<size_t>(type)) = input;
			if (const ArticulationMap* articulations = midi::articulationMapOf(project, track.id))
				render.articulations = *articulations;
			render.midiInserts = channel.midiInserts;
			render.midiSends = channel.midiSends;
			if (channel.inputTransformer.mode != midi::InputTransformerMode::Off)
				for (const midi::InputTransformerModule& module :
					channel.inputTransformer.mode == midi::InputTransformerMode::Project
						? project.inputTransformer
						: channel.inputTransformer.modules)
					if (module.on)
						render.inputTransformer.push_back(module.rules);
			render.monitor = channel.monitor;
			render.recordEnable = channel.armed();
			render.latencyCompensation = channel.latencyCompensation;
			render.delay = track.frozen ? 0 : delaySamples(project, channel);
			if (render.recordEnable && track.writeAutomation &&
				(track.type == TrackType::Midi || track.type == TrackType::Instrument) &&
				project.automationSettings.suspendWrite.count("others") == 0)
				for (size_t controller = 0; controller < 128; ++controller)
					render.controllersToAutomation.set(controller,
						project.ccAutomation.recordDestination(static_cast<uint8_t>(controller)) ==
							CcRecordDestination::AutomationTrack);
			render.listen = channel.listen;
			render.midiThru = (track.type == TrackType::Midi || track.type == TrackType::Instrument) &&
				channel.midiInput == "all" && (channel.monitor || channel.armed());
			render.padThru = (track.type == TrackType::Midi || track.type == TrackType::Instrument) &&
				channel.midiInput == "chordPads" && (channel.monitor || channel.armed());
			if ((track.type == TrackType::Midi || track.type == TrackType::Instrument) &&
				channel.midiInput.find("/in/") != std::string::npos && (channel.monitor || channel.armed()))
				render.midiPort = chordPadPortHash(channel.midiInput);
			for (size_t player = 0; player < project.chordPads.players.size(); ++player)
				if (project.chordPads.players[player].track == track.id && track.id != 0)
					render.padPlayer = static_cast<int>(player);
			if (const DrumMap* map = midi::drumMapOf(project, track.id))
			{
				// What comes in through the I-notes plays only the sounds that Solo Instrument solos (p. 1223), the
				// drum editor's auditions (drumSounds) every sound that isn't muted.
				const std::bitset<g_drumSounds> soloed = soloedSounds(project, track.id);
				// The sounds' own outputs, on a MIDI and on an instrument track alike: a port of their own, or another
				// instrument than the track's. One that names the track's own output would play there anyway.
				if (track.type == TrackType::Midi || render.type == TrackType::Instrument)
					for (const DrumSound& sound : map->sounds)
					{
						const ObjectId instrument = instrumentSoundOutput(sound.output);
						const bool own = instrument != 0 &&
							(instrument == channel.output ||
								(render.type == TrackType::Instrument && instrument == channel.id));
						if (sound.mute || sound.output.empty() || own || sound.output == channel.midiPort ||
							std::find(render.soundOutputs.begin(), render.soundOutputs.end(), sound.output) !=
								render.soundOutputs.end())
							continue;
						// Leave out an instrument output that would close a loop, as the MIDI sends below do:
						// a map is shared between tracks and changes on its own, so another track's map, a send or
						// audio that comes back into this instrument (#74) can close a loop with this one. One way of a
						// pair stays, in the tracks' order.
						if (instrument != 0 && midiEventLoops(project, render.id, instrument, ignoredLoops))
						{
							ignoredLoops.insert({render.id, instrument});
							continue;
						}
						render.soundOutputs.push_back(sound.output);
					}
				const auto plays = [&render](const DrumSound& sound, bool mute)
				{
					render.drumInput.push_back(
						{sound.oNote, static_cast<int8_t>(sound.channel), mute, soundOutput(render, &sound)});
				};
				for (const uint8_t pitch : midi::inputPitches(*map))
					plays(map->sounds.at(pitch), !soundPlays(map, soloed, pitch));
				for (const DrumSound& sound : map->sounds)
					plays(sound, sound.mute);
			}
			render.autoFades = track.autoFades.value_or(project.autoFades);
			if (track.frozen)
				freeze(track, *track.frozen, soloPlaysTrack(project, track), *snapshot, render);
			snapshot->channels.push_back(std::move(render));
		}

		// Inputs and outputs, once every channel has its index.
		std::vector<std::vector<size_t>> feeds(snapshot->channels.size()); // the channels each one plays into
		for (RenderChannel& render : snapshot->channels)
		{
			const Channel& channel = project.channels.at(render.id);
			if (const auto input = busIndex.find(channel.input); input != busIndex.end())
			{
				// An input bus brings its audio from the device; an output bus's reaches the track's input in the
				// graph.
				if (snapshot->busses[static_cast<size_t>(input->second)].direction == BusDirection::Input)
				{
					render.input = input->second;
					render.busChannel = singleInputChannel(project, channel).value_or(-1);
				}
				else
				{
					render.inputMix = {RenderTarget::Kind::Bus, input->second};
				}
			}
			else if (const auto source = channelIndex.find(channel.input); source != channelIndex.end())
			{
				render.inputMix = {RenderTarget::Kind::Channel, source->second};
			}
			const auto resolve = [&](ObjectId destination, uint32_t sideChainInput) -> RenderTarget
			{
				if (const auto bus = busIndex.find(destination); bus != busIndex.end())
				{
					if (snapshot->busses[static_cast<size_t>(bus->second)].direction == BusDirection::Output)
						return {RenderTarget::Kind::Bus, bus->second};
					return {};
				}
				const bool sideChain = render.format != ChannelFormat::None &&
					isSideChainDestination(project, destination, sideChainInput);
				const auto target = channelIndex.find(routedObject(project, destination));
				if (target == channelIndex.end())
					return {};
				if (sideChain && sideChainInput >= g_stripSideChainInput)
					snapshot->channels[static_cast<size_t>(target->second)].stripFed = true;
				if (sideChain)
					return {RenderTarget::Kind::SideChain, target->second, destination, sideChainInput};
				return {RenderTarget::Kind::Channel, target->second};
			};
			const auto formatOf = [&snapshot](const RenderTarget& target) -> ChannelFormat
			{
				if (target.kind == RenderTarget::Kind::Bus)
					return snapshot->busses[static_cast<size_t>(target.index)].format;
				if (target.kind != RenderTarget::Kind::None)
					return snapshot->channels[static_cast<size_t>(target.index)].format;
				return ChannelFormat::None;
			};
			const auto self = static_cast<size_t>(channelIndex.at(render.id));
			const auto follow = [&](const RenderTarget& target)
			{
				if (target.kind == RenderTarget::Kind::Channel || target.kind == RenderTarget::Kind::SideChain)
					feeds[self].push_back(static_cast<size_t>(target.index));
				else if (target.kind == RenderTarget::Kind::Bus)
					if (const ObjectId parent = snapshot->busses[static_cast<size_t>(target.index)].parentChannel;
						parent != 0)
						feeds[self].push_back(static_cast<size_t>(channelIndex.at(parent)));
			};
			// A modulator's side-chain source plays into its channel, as a send's audio does, so that solo keeps
			// the two heard together (#187, pp. 1075-1076).
			for (const Modulator& modulator : project.modulators)
				if (modulator.track == render.track && !modulator.bypass)
					for (const SideChainSource& source : modulator.sideChain)
						if (const auto found = channelIndex.find(source.channel); found != channelIndex.end())
							feeds[static_cast<size_t>(found->second)].push_back(self);
			render.output = resolve(channel.output, channel.directRouting.sideChainInputs[0]);
			for (size_t slot = 0; slot < g_maxDirectRoutes; ++slot)
			{
				const ObjectId destination = slot == 0 ? channel.output : channel.directRouting.destinations[slot - 1];
				const RenderTarget target =
					slot == 0 ? render.output : resolve(destination, channel.directRouting.sideChainInputs[slot]);
				if (target.kind == RenderTarget::Kind::None)
					continue;
				follow(target);
				if (render.format == ChannelFormat::None)
					continue;
				const bool on = ((channel.directRouting.actives >> slot) & 1) != 0;
				render.directRoutes.push_back({static_cast<int>(slot), target, on});
				if (on)
					render.outputs.push_back(target);
			}
			// The first direct routing slot defines the channel width for the panner.
			RenderTarget width;
			if (render.output.kind != RenderTarget::Kind::None)
				width = render.output;
			else if (!render.outputs.empty())
				width = render.outputs.front();
			addPanner(project, formatOf(width), render);
			addHeadLockedFeed(channel, render, channelIndex, feeds, self);
			// A MIDI send to the instrument the track plays anyway plays to its own output.
			int own = render.output.kind == RenderTarget::Kind::Channel ? render.output.index : -1;
			if (render.type == TrackType::Instrument)
				own = channelIndex.at(render.id);
			const bool notes = render.type == TrackType::Midi || render.type == TrackType::Instrument; // not frozen
			for (size_t s = 0; s < render.midiSends.slots.size() && notes; ++s)
			{
				if (!render.midiSends.slots[s].port.empty())
				{
					render.midiSendOutputs[s] = -2;
					continue;
				}
				if (const auto target = channelIndex.find(render.midiSends.slots[s].output);
					target != channelIndex.end() && target->second != own &&
					snapshot->channels[static_cast<size_t>(target->second)].type == TrackType::Instrument &&
					!midiEventLoops(project, render.id, target->first))
				{
					render.midiSendOutputs[s] = target->second;
					// A MIDI track plays into the instrument it sends notes to, as into its output: solo keeps the
					// two heard together. An instrument track's MIDI send plays while solo silences its audio, but for
					// one that solo silences with its track.
					if (render.type == TrackType::Midi || render.midiSends.slots[s].followsMute)
						feeds[static_cast<size_t>(channelIndex.at(render.id))].push_back(
							static_cast<size_t>(target->second));
				}
			}
			const Channel& sourceChannel = project.channels.at(render.id);
			const std::array<Send, g_maxSends>& sends = sourceChannel.sends;
			// A linked send's surround panner has its channel's speaker states, as it has its settings.
			const SpeakerStates channelSpeakers =
				render.panner == Panner::Surround ? sourceChannel.sections.speakers : SpeakerStates{};
			for (size_t s = 0; s < sends.size() && render.format != ChannelFormat::None; ++s)
			{
				const auto bus = busIndex.find(sends[s].destination);
				const int child = bus != busIndex.end() ? bus->second : -1;
				const ObjectId target = child >= 0 ? snapshot->busses[static_cast<size_t>(child)].parentChannel
												   : routedObject(project, sends[s].destination);
				const auto destination = channelIndex.find(target);
				if (destination == channelIndex.end())
					continue;
				render.sends.push_back({static_cast<int>(s), destination->second,
					sends[s].on ? static_cast<float>(volumeGain(sends[s].level)) : 0.0f, sends[s].preFader, child,
					volumeGain(sends[s].level), sends[s].on, sends[s].pan, sends[s].panLeft, sends[s].panRight,
					sends[s].panner, sends[s].linkPan,
					sendPannerFor(render.format,
						child >= 0 ? snapshot->busses[static_cast<size_t>(child)].format
								   : snapshot->channels[static_cast<size_t>(destination->second)].format),
					isSideChainDestination(project, sends[s].destination, sends[s].sideChainInput)
						? sends[s].destination
						: 0,
					sends[s].surround, sends[s].linkPan ? channelSpeakers : sends[s].speakers,
					sends[s].sideChainInput});
				if (sends[s].sideChainInput >= g_stripSideChainInput)
					snapshot->channels[static_cast<size_t>(destination->second)].stripFed = true;
				feeds[static_cast<size_t>(channelIndex.at(render.id))].push_back(
					static_cast<size_t>(destination->second));
			}
			addCueSends(*snapshot, sourceChannel, cueBus, render);
			// A slot's split output's destinations, as the indices of their channels, now that every channel is
			// indexed; a destination that went is 0 and the split is off.
			const auto resolveSideChain =
				[&](const std::vector<SideChainSource>& sources, std::vector<RenderSideChainSource>& sideChain)
			{
				sideChain = sideChainSources(sources, channelIndex);
				// What a side-chain source plays is heard with the channel it plays into, as a send's audio is.
				for (const RenderSideChainSource& source : sideChain)
					feeds[static_cast<size_t>(source.channel)].push_back(
						static_cast<size_t>(channelIndex.at(render.id)));
			};
			for (RenderSlot& slot : render.slots)
			{
				const Slot& source = project.slots.at(slot.id);
				const auto left = channelIndex.find(source.splitLeft);
				const auto right = channelIndex.find(source.splitRight);
				if (left != channelIndex.end() && right != channelIndex.end())
				{
					slot.splitLeft = left->second;
					slot.splitRight = right->second;
				}
				// Its side-chain sources, by their channels' indices and levels, now that every channel is indexed.
				resolveSideChain(source.sideChain, slot.sideChain);
			}
			// The hosted instrument's side-chain sources, by their channels' indices and levels.
			if (render.instrumentSlot)
				resolveSideChain(channel.instrumentSideChain, render.instrumentSlot->sideChain);
			resolveSideChain(channel.stripSideChain, render.stripSideChain);
			// The instrument output a return plays. The solo link stays while both tracks play freeze files.
			if (const auto source = channelIndex.find(channel.instrumentOutput.channel); source != channelIndex.end())
			{
				auto& instrument = snapshot->channels[static_cast<size_t>(source->second)];
				if (instrument.instrumentSlot ||
					(project.trackById.at(render.track).frozen && project.trackById.at(instrument.track).frozen))
				{
					render.outputOf = source->second;
					render.outputPort = channel.instrumentOutput.output;
					if (instrument.instrumentSlot)
						instrument.instrumentSlot->outputs.insert(render.outputPort);
				}
			}
			// A slot's split output plays into its two destinations, as a send's does, so solo keeps them heard
			// together.
			for (const RenderSlot& slot : render.slots)
				if (splitOutput(slot))
				{
					feeds[static_cast<size_t>(channelIndex.at(render.id))].push_back(
						static_cast<size_t>(slot.splitLeft));
					feeds[static_cast<size_t>(channelIndex.at(render.id))].push_back(
						static_cast<size_t>(slot.splitRight));
				}
		}
		resolveBusSideChains(project, busIndex, channelIndex, *snapshot);
		// A channel an audio track records from plays into that track: solo keeps the two heard together, as a send's
		// destination does. An output bus is no channel, so the channels routed to it are heard by their own solo.
		for (size_t i = 0; i < snapshot->channels.size(); ++i)
			if (const RenderTarget& source = snapshot->channels[i].inputMix; source.kind == RenderTarget::Kind::Channel)
				feeds[static_cast<size_t>(source.index)].push_back(i);
		// A layered instrument's source plays into its layers (#1854): solo keeps them heard together.
		for (const LayeredInstrument& layered : project.layered)
			for (const InstrumentLayer& layer : layered.layers)
			{
				const auto from = channelIndex.find(project.trackById.at(layered.source).channel);
				const auto to = channelIndex.find(project.trackById.at(layer.track).channel);
				if (from != channelIndex.end() && to != channelIndex.end())
					feeds[static_cast<size_t>(from->second)].push_back(static_cast<size_t>(to->second));
			}
		markSilent(project, std::move(feeds), unsilenced, *snapshot);
		markLayers(project, channelIndex, *snapshot);

		// What each track's notes and pitch segments play as it follows the chord track, made once per track, not once
		// per part or event.
		std::map<ObjectId, ChordFollower> followers;
		const auto follower = [&](ObjectId track) -> const ChordFollower&
		{ return followers.try_emplace(track, project, track).first->second; };
		const auto plays = [&project](ObjectId track) { return playsTrack(project, track); };
		const bool audioSoloed = soloes(project, false);
		const bool midiSoloed = soloes(project, true);
		const LaneSolo laneSolo(project);
		ObjectId nextLoopId = midi::g_lastEventId;
		LoopPieces loopPieces;
		for (const auto& [id, event] : project.audioEvents)
		{
			if (!plays(event.track) || !laneSolo.plays(event))
				continue;
			const Clip& clip = project.clips.at(event.clip);
			// An inverted event's gain is negative, which multiplies its samples by -1 (reference manual pp. 276-277).
			const float gain =
				static_cast<float>(std::pow(10.0, event.volume / 20.0)) * (event.invertPhase ? -1.0F : 1.0F);
			RenderAudioEvent render{id, toSamples(project, event.position), mediaIndex.at(clip.media), event.offset,
				event.length, gain, event.mute, event.fadeIn, event.fadeOut, clip.fadeIn, clip.fadeOut,
				crossfadeApplies(project, event) && laneSolo.plays(project.audioEvents.at(event.crossfade.from))
					? event.crossfade
					: Crossfade(),
				gainPoints(event.volumeCurve), frontOf(event), event.rank, 0, 0, 0, 0,
				clip.fadedIn && event.offset == 0,
				clip.fadedOut && event.offset + event.length == project.media.at(clip.media).length};
			renderAudioPitch(project, event, clip, follower(event.track), *snapshot, render);
			if (audioSoloed && !soloed(project, event.part))
				continue;
			playAudio(project, event, clip, render, nextLoopId,
				snapshot->channels[trackChannel.at(event.track)].audioEvents, loopPieces);
		}
		resolveLoopCrossfades(*snapshot, loopPieces);
		// MIDI sends before the modifiers (p. 1106) get the parts' notes without them, where the modifiers play.
		const auto preNotes = [](const RenderChannel& channel)
		{
			const midi::EffectRack& sends = channel.midiSends;
			return sends.pre && !sends.bypass && !channel.modifiers.bypass &&
				!(channel.modifiers == midi::Modifiers()) &&
				std::any_of(sends.slots.begin(), sends.slots.end(),
					[](const midi::EffectSlot& slot) { return slot.on && !slot.effect.empty(); });
		};
		// The part as it plays, where that isn't as it is.
		const auto playedPart = [&project](const MidiPart& part) -> std::optional<MidiPart>
		{
			std::optional<MidiPart> played;
			// A pattern event (#181) plays its pattern's notes instead of its own.
			// ponytail: pattern events that overlap on a track all play, not only the topmost (p. 935).
			if (project.patterns.count(part.pattern) != 0)
			{
				played = part;
				played->notes = midi::playedNotes(project, part);
			}
			// Its dynamics as the track's dynamics mapping plays them (#737).
			if (std::optional<MidiPart> dynamics = midi::playedDynamics(project, played.has_value() ? *played : part))
				played = std::move(dynamics);
			// In the Independent Track Loop of an editor that shows it (#719).
			if (std::optional<MidiPart> looped = midi::playedLoop(project, played.has_value() ? *played : part))
				played = std::move(looped);
			return played;
		};
		LayerFeeds layerFeeds = makeLayerFeeds(project, *snapshot, trackChannel);
		std::map<ObjectId, std::vector<SlotNote>> slotNotes;      // by track
		std::map<ObjectId, std::vector<SlotNote>> layerSlotNotes; // the source's, by the layer's track
		std::set<ObjectId> early;                                 // the layers' channels that play earlier by a delay
		for (const auto& [id, part] : project.midiParts)
		{
			RenderChannel& channel = snapshot->channels[static_cast<size_t>(trackChannel.at(part.track))];
			if (!laneSolo.plays(part) || !plays(part.track) || (midiSoloed && !soloed(project, id)))
				continue;
			const std::optional<MidiPart> changed = playedPart(part);
			const MidiPart& compiled = changed.has_value() ? *changed : part;
			// The layers of a layered instrument whose source holds the part play it too (#1854), unless the source's
			// own mute button mutes it: a layer's own mute and solo are its channel's.
			if (!channel.muted)
				for (const LayeredInstrument& layered : project.layered)
					if (layered.source == part.track)
						for (const InstrumentLayer& layer : layered.layers)
							if (plays(layer.track))
							{
								RenderChannel& to =
									snapshot->channels[static_cast<size_t>(trackChannel.at(layer.track))];
								// With the source's delay and the layer's own.
								const time::Samples delay = channel.delay + to.delay;
								std::vector<SlotNote>& selecting = layerSlotNotes[layer.track];
								if (const auto feed = layerFeeds.find(layer.track); feed != layerFeeds.end())
									compilePart(
										project, id, compiled, follower(part.track), *feed->second, delay, &selecting);
								else
									compilePart(project, id, compiled, follower(part.track), to, delay, &selecting,
										&layer, &channel.modifiers);
								if (delay < 0)
									early.insert(to.id);
							}
			// A soloed-out or disabled MIDI track's notes would still reach its instrument. A muted one's play into its
			// strip, whose mute drops them and keeps the latest controller values for unmuting (ChannelStrip). Its
			// notes are still compiled for Hermode tuning's analysis when another track's solo silences it.
			if (channel.quiet && channel.type == TrackType::Midi)
			{
				if (channel.modifiers.useForAnalysis && !channel.modifiers.bypass && !channel.muted &&
					project.trackById.at(part.track).enabled)
					compileAnalysisNotes(project, id, compiled, follower(part.track), channel);
				continue;
			}
			compilePart(project, id, compiled, follower(part.track), channel, channel.delay, &slotNotes[part.track]);
			if (!preNotes(channel))
				continue;
			RenderChannel unmodified;
			unmodified.expressionBypass = channel.expressionBypass;
			unmodified.soundOutputs = channel.soundOutputs;
			compilePart(project, id, compiled, follower(part.track), unmodified, channel.delay, nullptr);
			channel.preNotes.insert(channel.preNotes.end(), unmodified.notes.begin(), unmodified.notes.end());
			channel.preExpressions.insert(
				channel.preExpressions.end(), unmodified.expressions.begin(), unmodified.expressions.end());
			// Their poly pressure as the notes there play (#870), pointing at the part as the channel's do.
			channel.preCompiled = true;
			for (RenderController& controller : unmodified.controllers)
			{
				controller.part = static_cast<int32_t>(channel.midiParts.size() - 1);
				channel.preControllers.push_back(std::move(controller));
			}
		}
		// The sound slots' output events, across each track's parts; the MIDI sends before the modifiers get its
		// key switches too.
		for (auto& [track, notes] : slotNotes)
		{
			RenderChannel& channel = snapshot->channels[static_cast<size_t>(trackChannel.at(track))];
			const size_t from = channel.notes.size();
			const size_t fromControllers = channel.controllers.size();
			addOutputEvents(project, notes, channel);
			if (preNotes(channel))
			{
				channel.preNotes.insert(channel.preNotes.end(),
					channel.notes.begin() + static_cast<std::ptrdiff_t>(from), channel.notes.end());
				channel.preControllers.insert(channel.preControllers.end(),
					channel.controllers.begin() + static_cast<std::ptrdiff_t>(fromControllers),
					channel.controllers.end());
			}
		}

		// The layers get the source's key switches and other output events as they are, whatever their key and velocity
		// ranges, transposition and modifiers: they select the instrument's articulation. The MIDI channels pass.
		for (auto& [track, notes] : layerSlotNotes)
		{
			RenderChannel& channel = snapshot->channels[static_cast<size_t>(trackChannel.at(track))];
			RenderChannel events;
			addOutputEvents(project, notes, events);
			const auto passes = [&channel](const auto& event) { return passesChannel(channel.layer, event.channel); };
			std::copy_if(events.notes.begin(), events.notes.end(), std::back_inserter(channel.notes), passes);
			std::copy_if(
				events.controllers.begin(), events.controllers.end(), std::back_inserter(channel.controllers), passes);
		}

		std::map<ObjectId, Points> vcaCurves; // by the VCA fader's channel
		// The mute curve of each MIDI track with a reading mute lane, as the lane plays on its own channel: a
		// routed lane is gated with its track's curve (#2329).
		std::map<ObjectId, Points> muteCurves;
		// A MIDI track's instrument lanes play on the instrument's channel (#639), after that track's own, so that
		// its own lane of a parameter wins (channelAutomation plays the first lane of a target).
		std::vector<RoutedLane> routed;
		// The lanes of a layered instrument's source that play its layers too (#1854), after a layer's own: its MIDI
		// automation, through the filter, and for a layer with a feed the parameters of the inserts there and the mute.
		std::vector<std::pair<RenderChannel*, RenderAutomationLane>> layerLanes;
		const auto playLayers = [&](ObjectId source, const RenderAutomationLane& lane)
		{
			for (const LayeredInstrument& layered : project.layered)
				for (const InstrumentLayer& layer : layered.layers)
				{
					const auto index = static_cast<size_t>(trackChannel.at(layer.track));
					if (layered.source != source || snapshot->channels[index].layerOf < 0 || !plays(layer.track))
						continue;
					const auto feed = layerFeeds.find(layer.track);
					const bool fed = feed != layerFeeds.end();
					const std::optional<AutomationTarget> target = layerTarget(lane.target, layer, fed);
					if (!target)
						continue;
					layerLanes.emplace_back(fed ? feed->second.get() : &snapshot->channels[index], lane);
					layerLanes.back().second.target = *target;
					if (isPedal(*target))
						setLayerPedal(snapshot->channels[index], *target, true);
				}
		};
		for (const auto& [id, lane] : project.automation)
		{
			if (lane.bus != 0)
			{
				// A bus's strip parameters (#2339) and direct routing switches (#108): playedPoints' gaps are the
				// bus's static values.
				if (readsAutomation(lane, project.automationSettings) && !lane.points.empty())
					snapshot->busses[static_cast<size_t>(busIndex.at(lane.bus))].automation.push_back(
						{lane.target, playedPoints(project, lane, 0.0, false)});
				continue;
			}
			auto channel = trackChannel.find(lane.track);
			const Track& track = project.trackById.at(lane.track);
			const bool vca = track.type == TrackType::Vca && lane.target.type == AutomationTargetType::Volume;
			const bool playsElsewhere =
				track.type == TrackType::Midi && lane.target.type == AutomationTargetType::Instrument;
			// A silent MIDI track's lanes don't change the instrument that other tracks play
			// (ChannelAutomation::silent); markSilent has marked it. A mute lane that plays overrides the mute
			// button there, so the lane isn't silent while its curve mutes it: mergeRouted gates it with the
			// curve below (#2329).
			if (playsElsewhere && channel != trackChannel.end() &&
				snapshot->channels[static_cast<size_t>(channel->second)].silent)
				continue;
			if (playsElsewhere)
			{
				const Channel* played = instrumentChannelOf(project, track);
				const Track* instrument = played != nullptr ? &project.trackById.at(played->track) : nullptr;
				channel = instrument != nullptr && !instrument->frozen ? trackChannel.find(instrument->id)
																	   : trackChannel.end();
			}
			if (!readsAutomation(lane, project.automationSettings) || lane.points.empty() ||
				(channel == trackChannel.end() && !vca) ||
				(track.frozen && !afterFreeze(lane.target, *track.frozen, project.channels.at(track.channel))))
				continue;
			// A muted folder wins over the mute lanes of the tracks inside it (#2726).
			if (lane.target.type == AutomationTargetType::Mute && folderHas(project, lane.track, &Track::mute))
				continue;
			// Gaps (reference manual p. 881) are steps to the static value; a mute lane's is the mute button. A VCA
			// fader's curve is multiplied into other channels' curves here, so its gaps get its static volume now.
			const Channel& owner = project.channels.at(track.channel);
			double gapValue = lane.target.type == AutomationTargetType::Mute && owner.mute ? 1.0 : 0.0;
			if (vca)
				gapValue = volumeGain(owner.volume);
			RenderAutomationLane played;
			played.target = lane.target;
			played.points = playedPoints(project, lane, gapValue, vca);
			// A MIDI track's channel plays its MIDI automation on it too (p. 351), as it does its parts' events; lanes
			// of one controller on several MIDI channels then play side by side (channelAutomation).
			const AutomationTargetType type = lane.target.type;
			if (const std::optional<int> on = midi::trackMidiChannel(project, lane.track); on &&
				(type == AutomationTargetType::Controller || type == AutomationTargetType::PitchBend ||
					type == AutomationTargetType::ChannelPressure || type == AutomationTargetType::PolyPressure))
				played.target.channel = static_cast<uint8_t>(*on);
			// What the fader shows (automation.values): its own curve, without the VCA faders' below.
			if (lane.target.type == AutomationTargetType::Volume)
			{
				snapshot->faders.emplace_back(track.channel, played);
				if (liveFaders.count(lane.track) != 0)
					continue; // leave the channel's own curve out before applying its VCA faders
			}
			if (vca)
			{
				vcaCurves[track.channel] = std::move(played.points);
			}
			else if (playsElsewhere)
			{
				routed.push_back({static_cast<size_t>(channel->second), lane.track, std::move(played)});
			}
			else
			{
				if (lane.target.type == AutomationTargetType::Mute && track.type == TrackType::Midi)
					muteCurves.try_emplace(lane.track, played.points);
				playLayers(lane.track, played);
				snapshot->channels[static_cast<size_t>(channel->second)].automation.push_back(std::move(played));
			}
		}
		// The routed lanes of one instrument parameter merge into one lane, gated with their tracks' mute curves:
		// where a track's curve mutes it, its lane plays nothing there and a younger track's lane of the
		// parameter takes over (#2329). They play after the instrument track's own lanes, so those win.
		std::vector<std::vector<const RoutedLane*>> groups; // in the order of their first lane's id
		for (const RoutedLane& entry : routed)
		{
			const auto group =
				std::find_if(groups.begin(), groups.end(), [&entry](const std::vector<const RoutedLane*>& g)
					{ return g.front()->channel == entry.channel && g.front()->lane.target == entry.lane.target; });
			if (group == groups.end())
				groups.push_back({&entry});
			else
				group->push_back(&entry);
		}
		for (const std::vector<const RoutedLane*>& group : groups)
		{
			RenderAutomationLane lane = mergeRouted(group, muteCurves);
			snapshot->channels[group.front()->channel].automation.push_back(std::move(lane));
		}
		// The layers' own lanes win.
		for (RenderChannel& channel : snapshot->channels)
			for (const RenderAutomationLane& lane : channel.automation)
				if (isPedal(lane.target))
					setLayerPedal(channel, lane.target, false);
		for (auto& [to, lane] : layerLanes)
			to->automation.push_back(std::move(lane));
		applyVcaFaders(project, vcaCurves, *snapshot);

		renderChordTrack(project, *snapshot);
		applyHermode(project, *snapshot);
		for (RenderChannel& channel : snapshot->channels)
			finishChannel(project, channel, channel.delay < 0 || early.count(channel.id) != 0);
		for (auto& [track, feed] : layerFeeds)
		{
			finishChannel(project, *feed, feed->delay < 0);
			// The mute stays with the feed; the layer's own strip plays the others.
			RenderChannel& layer = snapshot->channels[static_cast<size_t>(trackChannel.at(track))];
			const auto mute = std::stable_partition(feed->automation.begin(), feed->automation.end(),
				[](const RenderAutomationLane& lane) { return lane.target.type == AutomationTargetType::Mute; });
			if (mute != feed->automation.begin())
				for (auto lane = mute; lane != feed->automation.end(); ++lane)
					if (isPedal(lane->target))
						liftPedal(*lane, feed->automation.front().points);
			std::move(mute, feed->automation.end(), std::back_inserter(layer.automation));
			feed->automation.erase(mute, feed->automation.end());
			feed->liveInput = snapshot->channels[static_cast<size_t>(layer.layerOf)].liveInput; // renderChordTrack's
			layer.layerFeed = feed;
		}
		// Where the notes of a track's parts start, sorted. A frozen track's, and those of a MIDI track that solo
		// silences, aren't on its channel, but modulators follow them all the same.
		const auto noteStarts = [&](ObjectId id)
		{
			const RenderChannel& channel = snapshot->channels[static_cast<size_t>(trackChannel.at(id))];
			const Track& track = project.trackById.at(id);
			const bool absent = track.enabled && (track.frozen || (channel.quiet && channel.type == TrackType::Midi));
			// Nor are those of a layer with a feed, whose notes are those before the source's inserts here.
			const bool fed = channel.layerFeed != nullptr;
			RenderChannel played;
			played.modifiers = channel.modifiers;
			// From the project, as a frozen track's freeze file has the delay, but its RenderChannel none.
			const time::Samples delay = delaySamples(project, project.channels.at(track.channel));
			for (const auto& [partId, part] : project.midiParts)
			{
				if ((!absent && !fed) || !laneSolo.plays(part) || (midiSoloed && !soloed(project, partId)))
					continue;
				const std::optional<MidiPart> changed = playedPart(part);
				const MidiPart& compiled = changed.has_value() ? *changed : part;
				if (part.track == id && absent)
					compilePart(project, partId, compiled, follower(id), played, delay, nullptr);
				const RenderChannel& from = snapshot->channels[static_cast<size_t>(trackChannel.at(part.track))];
				for (const LayeredInstrument& layered : project.layered)
					if (layered.source == part.track && plays(part.track) && !from.muted)
						for (const InstrumentLayer& layer : layered.layers)
							if (layer.track == id)
								compilePart(project, partId, compiled, follower(part.track), played, from.delay + delay,
									nullptr, &layer, &from.modifiers);
			}
			std::vector<int64_t> starts;
			if (!absent)
				played.notes.insert(played.notes.end(), channel.notes.begin(), channel.notes.end());
			for (const RenderNote& note : played.notes)
				if (!note.keySwitch)
					starts.push_back(note.start);
			std::sort(starts.begin(), starts.end());
			return starts;
		};
		for (const Modulator& modulator : project.modulators)
		{
			if (modulator.bypass)
				continue;
			const Track& track = project.trackById.at(modulator.track);
			RenderModulator render{modulator, {}, {}};
			// Its side-chain sources, by their channels' indices and levels, at the port of its place among the
			// channel's modulators, past the hosted instrument's side-chain inputs, which can be any below
			// g_maxSideChainInputs (#187, pp. 1075-1076).
			const size_t place =
				snapshot->channels[static_cast<size_t>(trackChannel.at(modulator.track))].modulators.size();
			render.sideChain = sideChainSources(modulator.sideChain, channelIndex);
			for (RenderSideChainSource& source : render.sideChain)
				source.input = static_cast<int>(g_maxSideChainInputs) + static_cast<int>(place);
			std::vector<ModulatorConnection>& connections = render.modulator.connections;
			// A freeze file has what its modulators did, too.
			const auto left = [&](const ModulatorConnection& connection)
			{
				return connection.bypass ||
					(track.frozen && connection.modulator == 0 &&
						!afterFreeze(connection.target, *track.frozen, project.channels.at(track.channel)));
			};
			connections.erase(std::remove_if(connections.begin(), connections.end(), left), connections.end());
			// Another track's notes don't play while its mute button mutes it; the own track's still play its
			// instrument, which its pre-fader sends have.
			const ObjectId trigger = modulator.trigger != 0 ? modulator.trigger : modulator.track;
			if (retriggeredByNotes(modulator) &&
				(trigger == modulator.track ||
					!snapshot->channels[static_cast<size_t>(trackChannel.at(trigger))].muted))
				render.triggers = noteStarts(trigger);
			snapshot->channels[static_cast<size_t>(trackChannel.at(modulator.track))].modulators.push_back(
				std::move(render));
		}
		return snapshot;
	}
}
