// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/midi/functions.h"

#include "engine/audio/automation.h"
#include "engine/document/chordtrack.h"
#include "engine/document/rendersnapshot.h"
#include "engine/graph/graph.h"
#include "engine/midi/articulationmaps.h"
#include "engine/midi/chords.h"
#include "engine/midi/controllerlanes.h"
#include "engine/midi/drummaps.h"
#include "engine/midi/dynamics.h"
#include "engine/midi/expressionevent.h"
#include "engine/midi/midivalues.h"
#include "engine/midi/patterns.h"
#include "engine/midi/trackchannel.h"
#include "engine/processors/midieffects.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <tuple>
#include <utility>
#include <vector>

namespace gnubase::engine::midi
{
	using time::Ticks;

	namespace
	{
		constexpr int g_sustainPedal = 64;
		constexpr int g_lastSwitch = 69;
		constexpr int g_pedalDown = 64; // MIDI 1.0 values from 64 on press a switch
		// A ramp between controller events gets a point every this many ticks, as MIDI file export writes it.
		constexpr Ticks g_controllerRampStep = time::g_ticksPerQuarter / 4;

		int floorDiv(int value, int divisor)
		{
			const int quotient = value / divisor;
			return (value % divisor != 0 && (value < 0) != (divisor < 0)) ? quotient - 1 : quotient;
		}

		int floorMod(int value, int divisor)
		{
			return value - (floorDiv(value, divisor) * divisor);
		}

		// Scales.

		struct ScaleEntry
		{
			ScaleType type;
			const char* name;
			int size;
			std::array<int, 12> steps; // semitones above the root
		};

		constexpr ScaleEntry g_scales[] = {
			{ScaleType::Major, "major", 7, {0, 2, 4, 5, 7, 9, 11, 0}},
			{ScaleType::Minor, "minor", 7, {0, 2, 3, 5, 7, 8, 10, 0}},
			{ScaleType::HarmonicMinor, "harmonicMinor", 7, {0, 2, 3, 5, 7, 8, 11, 0}},
			{ScaleType::MelodicMinor, "melodicMinor", 7, {0, 2, 3, 5, 7, 9, 11, 0}},
			{ScaleType::Dorian, "dorian", 7, {0, 2, 3, 5, 7, 9, 10, 0}},
			{ScaleType::Phrygian, "phrygian", 7, {0, 1, 3, 5, 7, 8, 10, 0}},
			{ScaleType::Lydian, "lydian", 7, {0, 2, 4, 6, 7, 9, 11, 0}},
			{ScaleType::Mixolydian, "mixolydian", 7, {0, 2, 4, 5, 7, 9, 10, 0}},
			{ScaleType::Locrian, "locrian", 7, {0, 1, 3, 5, 6, 8, 10, 0}},
			{ScaleType::MajorPentatonic, "majorPentatonic", 5, {0, 2, 4, 7, 9, 0, 0, 0}},
			{ScaleType::MinorPentatonic, "minorPentatonic", 5, {0, 3, 5, 7, 10, 0, 0, 0}},
			{ScaleType::Blues, "blues", 6, {0, 3, 5, 6, 7, 10, 0, 0}},
			{ScaleType::WholeTone, "wholeTone", 6, {0, 2, 4, 6, 8, 10, 0, 0}},
			{ScaleType::LydianDominant, "lydianDominant", 7, {0, 2, 4, 6, 7, 9, 10, 0}},
			{ScaleType::MixolydianFlat6, "mixolydianFlat6", 7, {0, 2, 4, 5, 7, 8, 10, 0}},
			{ScaleType::PhrygianDominant, "phrygianDominant", 7, {0, 1, 4, 5, 7, 8, 10, 0}},
			{ScaleType::Altered, "altered", 7, {0, 1, 3, 4, 6, 8, 10, 0}},
			{ScaleType::HalfWholeDiminished, "halfWholeDiminished", 8, {0, 1, 3, 4, 6, 7, 9, 10}},
			{ScaleType::WholeHalfDiminished, "wholeHalfDiminished", 8, {0, 2, 3, 5, 6, 8, 9, 11}},
		};

		// The user's own scales: the notes of each, bit n for n semitones above the root, which audio threads read too;
		// and what only the other threads read, under its mutex.
		// ponytail: a scale keeps its place for good, so that a type never changes its scale; once all are taken, the
		// places of scales that went are used again.
		constexpr size_t g_maxUserScales = 128;
		std::array<std::atomic<uint16_t>, g_maxUserScales> g_userScaleNotes{};
		// The factory scales' notes as the user changed them, by type, or 0 for their own.
		std::array<std::atomic<uint16_t>, std::size(g_scales)> g_changedScaleNotes{};

		struct UserScaleNames
		{
			struct Place
			{
				std::string name;
				bool there = false;
				bool use = false;
			};
			std::mutex mutex;
			std::array<Place, g_maxUserScales> places;
			std::vector<size_t> order;               // the places of those there, in the setting's order
			std::vector<std::string> unused;         // factory scales
			std::map<ScaleType, std::string> titles; // the factory scales that the user renamed
		};

		UserScaleNames& userScaleNames()
		{
			static UserScaleNames names;
			return names;
		}

		// Steps above a root as the bits of a scale's notes, the root among them.
		uint16_t scaleNotes(const std::vector<int>& steps)
		{
			uint32_t notes = 1;
			for (const int step : steps)
				notes |= 1U << static_cast<uint32_t>(floorMod(step, 12));
			return static_cast<uint16_t>(notes);
		}

		ScaleEntry scaleEntry(ScaleType type)
		{
			const auto value = static_cast<uint8_t>(type);
			uint32_t notes = 0;
			if (value >= g_firstUserScale)
				notes = g_userScaleNotes.at(value - g_firstUserScale).load(std::memory_order_relaxed) | 1U;
			else
				notes = g_changedScaleNotes.at(value).load(std::memory_order_relaxed);
			if (notes == 0)
			{
				for (const ScaleEntry& entry : g_scales)
					if (entry.type == type)
						return entry;
				return g_scales[0]; // not reached: every type is in the table
			}
			ScaleEntry own{type, "", 0, {}};
			for (int step = 0; step < 12; ++step)
				if ((notes >> static_cast<uint32_t>(step) & 1U) != 0)
					own.steps.at(static_cast<size_t>(own.size++)) = step;
			return own;
		}

		// The degree of a pitch in a scale, or -1 if the scale doesn't have it.
		int degreeOf(int pitch, const Scale& scale)
		{
			const ScaleEntry entry = scaleEntry(scale.type);
			const int step = floorMod(pitch - scale.root, 12);
			for (int i = 0; i < entry.size; ++i)
				if (entry.steps[static_cast<size_t>(i)] == step)
					return i;
			return -1;
		}

		// The closest pitch of a scale, the lower one on a tie.
		int closestInScale(int pitch, const Scale& scale)
		{
			for (int distance = 0; distance < 12; ++distance)
			{
				if (degreeOf(pitch - distance, scale) >= 0)
					return pitch - distance;
				if (degreeOf(pitch + distance, scale) >= 0)
					return pitch + distance;
			}
			return pitch; // not reached: every scale has its root
		}

		int correctToScale(int pitch, const Scale& from, const Scale& to)
		{
			// The new root as close as possible to the old one: C to B goes down a semitone, not up eleven.
			const int shift = floorMod(to.root - from.root + 6, 12) - 6;
			const ScaleEntry source = scaleEntry(from.type);
			const ScaleEntry target = scaleEntry(to.type);
			const int degree = degreeOf(pitch, from);
			if (degree >= 0 && source.size == target.size)
			{
				const int octave = floorDiv(pitch - from.root, 12);
				return from.root + shift + (12 * octave) + target.steps[static_cast<size_t>(degree)];
			}
			return closestInScale(pitch + shift, to);
		}

		// Moves a pitch by octaves into a range; where no octave fits, to the limit it crossed.
		int intoRange(int pitch, int lowest, int highest)
		{
			if (pitch > highest)
			{
				pitch -= 12 * ((pitch - highest + 11) / 12);
				return pitch < lowest ? highest : pitch;
			}
			if (pitch < lowest)
			{
				pitch += 12 * ((lowest - pitch + 11) / 12);
				return pitch > highest ? lowest : pitch;
			}
			return pitch;
		}

		// A number from 0 to below 1 for a note of a part, the same every time (SplitMix64 of their ids).
		double unitRandom(ObjectId part, ObjectId note)
		{
			uint64_t value = (part * 0x9E3779B97F4A7C15ULL) ^ note;
			value = (value ^ (value >> 30U)) * 0xBF58476D1CE4E5B9ULL;
			value = (value ^ (value >> 27U)) * 0x94D049BB133111EBULL;
			value ^= value >> 31U;
			return static_cast<double>(value >> 11U) / static_cast<double>(1ULL << 53U);
		}

		// Notes.

		Ticks noteEnd(const Note& note)
		{
			return note.position + note.length;
		}

		// Notes in the order they start, then by pitch and id.
		bool startsBefore(const Note* a, const Note* b)
		{
			return std::tie(a->position, a->pitch, a->id) < std::tie(b->position, b->pitch, b->id);
		}

		// The notes of each MIDI channel, in the order they start, then by pitch and id.
		std::map<uint8_t, std::vector<Note*>> notesByChannel(MidiPart& part)
		{
			std::map<uint8_t, std::vector<Note*>> channels;
			for (auto& [id, note] : part.notes)
				channels[note.channel].push_back(&note);
			for (auto& [channel, notes] : channels)
				std::sort(notes.begin(), notes.end(), startsBefore);
			return channels;
		}

		// The first note after index that starts later than it and is a candidate.
		template <typename Candidate>
		const Note* nextLater(const std::vector<Note*>& notes, size_t index, Candidate candidate)
		{
			for (size_t i = index + 1; i < notes.size(); ++i)
				if (notes[i]->position > notes[index]->position && candidate(*notes[i]))
					return notes[i];
			return nullptr;
		}

		void eraseNotes(MidiPart& part, const std::vector<ObjectId>& ids)
		{
			for (const ObjectId id : ids)
				part.notes.erase(id);
		}

		// Controllers.

		bool isCurve(ControllerType type)
		{
			return type == ControllerType::Control || type == ControllerType::PitchBend ||
				type == ControllerType::ChannelPressure || type == ControllerType::PolyPressure;
		}

		// Events of one controller on one channel form a lane.
		using LaneKey = std::tuple<ControllerType, uint8_t, uint16_t>; // type, channel, number

		LaneKey laneOf(const Controller& controller)
		{
			return {
				controller.type, controller.channel, lanePerNumber(controller.type) ? controller.number : uint16_t{0}};
		}

		// The event on its lane before each controller event of a part, in its position order, for the events that
		// ramp from one (reference manual pp. 1181-1182). A muted event plays nothing, so it is neither a source nor
		// written, as playback leaves it out. trackChannel is the MIDI channel the track plays all of them on, if any.
		std::map<const Controller*, const Controller*> rampSources(
			const MidiPart& part, const std::optional<int>& trackChannel)
		{
			std::vector<const Controller*> ordered;
			ordered.reserve(part.controllers.size());
			for (const auto& [id, controller] : part.controllers)
				if (!controller.muted)
					ordered.push_back(&controller);
			std::stable_sort(ordered.begin(), ordered.end(),
				[](const Controller* a, const Controller* b) { return a->position < b->position; });
			std::map<LaneKey, const Controller*> previous;
			std::map<const Controller*, const Controller*> sources;
			for (const Controller* controller : ordered)
			{
				LaneKey key = laneOf(*controller);
				std::get<1>(key) = static_cast<uint8_t>(trackChannel.value_or(controller->channel));
				const auto found = previous.find(key);
				if (found != previous.end())
					sources[controller] = found->second;
				previous[key] = controller;
			}
			return sources;
		}

		bool isSustain(const Controller& controller)
		{
			return controller.type == ControllerType::Control && controller.number == g_sustainPedal;
		}

		// Continuous controllers, pitch bend and pressure.
		bool isContinuous(const Controller& controller)
		{
			return controller.type == ControllerType::Control ? isContinuousController(controller.number)
															  : isCurve(controller.type);
		}

		// Controllers whose value holds until the next event of their lane: the continuous ones and the switches 64
		// (sustain) to 69.
		bool holdsValue(const Controller& controller)
		{
			const bool isSwitch = controller.type == ControllerType::Control && controller.number >= g_sustainPedal &&
				controller.number <= g_lastSwitch;
			return isSwitch || isContinuous(controller);
		}

		bool comesBefore(const Controller* a, const Controller* b)
		{
			return std::tie(a->position, a->id) < std::tie(b->position, b->id);
		}

		// Plays the values of every lane that holds a value backwards between from and to: the value that held from
		// an event to the next one (or to the range's end) holds from the next one's mirror image to its own. Values
		// overwritten at the same tick go, and at the range's end the lane returns to the value it had there: on the
		// part's last tick if the range reaches the part's end, since playback drops events from there on.
		void mirrorControllers(MidiPart& part, Ticks from, Ticks to, Ticks partLength, const NewId& newId)
		{
			// Not before the range, for a part that ends before it (where nothing in the range plays anyway).
			const Ticks restoreAt = std::max(from, std::min(to, partLength - 1));
			std::map<LaneKey, std::vector<Controller*>> lanes;
			for (auto& [id, controller] : part.controllers)
				if (holdsValue(controller))
					lanes[laneOf(controller)].push_back(&controller);
			const Ticks mirror = from + to;
			std::vector<ObjectId> overwritten;
			std::vector<Controller> restored;
			for (auto& [key, events] : lanes)
			{
				std::sort(events.begin(), events.end(), comesBefore);
				Controller restore = *events.back(); // the value after the range
				const Controller* latest = nullptr;  // the event that plays last in the mirror image, by restoreAt
				for (size_t i = 0; i < events.size(); ++i)
				{
					Controller& event = *events[i];
					const Ticks next = i + 1 < events.size() ? events[i + 1]->position : to;
					if (next == event.position)
					{
						overwritten.push_back(event.id);
						continue;
					}
					event.position = mirror - next;
					// Mirrored positions fall as i rises. Past restoreAt an event lies past the part's end, where
					// playback drops it, so the lane holds the value of the first one at or before restoreAt.
					if (latest == nullptr && event.position <= restoreAt)
						latest = &event;
				}
				if (latest == nullptr || latest->value != restore.value)
				{
					restore.id = newId();
					restore.position = restoreAt;
					restored.push_back(restore);
				}
			}
			for (const ObjectId id : overwritten)
				part.controllers.erase(id);
			for (const Controller& controller : restored)
				part.controllers[controller.id] = controller;
		}

		template <typename Predicate> void eraseControllers(MidiPart& part, Predicate predicate)
		{
			for (auto it = part.controllers.begin(); it != part.controllers.end();)
				it = predicate(it->second) ? part.controllers.erase(it) : std::next(it);
		}

		// Positions in time.

		Ticks partStart(const Project& project, const MidiPart& part)
		{
			return time::toTicks(part.position, project.tempo, project.sampleRate);
		}

		Ticks partEnd(const Project& project, const MidiPart& part)
		{
			return time::toTicks(time::Position{part.position.base, part.position.value + part.length}, project.tempo,
				project.sampleRate);
		}

		// A project position in ticks as a position in a track's time base.
		time::Position trackPosition(const Project& project, const Track& track, Ticks tick)
		{
			return time::rebase({time::TimeBase::Musical, tick}, track.timeBase, project.tempo, project.sampleRate);
		}

		// Places a part from start to end, both project ticks, on its track.
		void place(const Project& project, MidiPart& part, Ticks start, Ticks end)
		{
			const Track& track = project.trackById.at(part.track);
			part.position = trackPosition(project, track, start);
			part.length = std::max<int64_t>(1, trackPosition(project, track, end).value - part.position.value);
		}

		// Tracks.

		// What a MIDI track made from another track plays through: the instrument the other track is or plays.
		ObjectId instrumentOf(const Project& project, ObjectId trackId)
		{
			const Track& track = project.trackById.at(trackId);
			if (track.channel == 0)
				return 0;
			return track.type == TrackType::Instrument ? track.channel : project.channels.at(track.channel).output;
		}

		// Adds a MIDI track among parent's tracks at index, routed to an instrument channel (or 0).
		ObjectId addMidiTrack(Project& project, std::string name, ObjectId parent, size_t index, ObjectId instrument,
			time::TimeBase timeBase)
		{
			Track track;
			track.id = project.newId();
			track.type = TrackType::Midi;
			track.name = std::move(name);
			track.timeBase = timeBase;
			track.parent = parent;
			const Channel channel{project.newId(), track.id, ChannelFormat::None, 0, instrument, {}, 0.0, 0.0};
			track.channel = channel.id;
			project.channels[channel.id] = channel;
			std::vector<ObjectId>& siblings = parent == 0 ? project.tracks : project.trackById.at(parent).children;
			siblings.insert(siblings.begin() + static_cast<std::ptrdiff_t>(index), track.id);
			project.trackById[track.id] = track;
			return track.id;
		}

		std::string defaultMidiTrackName(const Project& project)
		{
			const auto count = std::count_if(project.trackById.begin(), project.trackById.end(),
				[](const auto& entry) { return entry.second.type == TrackType::Midi; });
			const std::string number = std::to_string(count + 1);
			return std::string("MIDI") + (number.size() < 2 ? " 0" : " ") + number;
		}

		bool isNoteTrack(const Track& track)
		{
			return track.type == TrackType::Midi || track.type == TrackType::Instrument;
		}

		void addUnique(std::vector<ObjectId>& ids, ObjectId id)
		{
			if (std::find(ids.begin(), ids.end(), id) == ids.end())
				ids.push_back(id);
		}
	}

	time::Ticks lengthInTicks(const Project& project, const MidiPart& part)
	{
		return partEnd(project, part) - partStart(project, part);
	}

	std::string scaleTypeName(ScaleType type)
	{
		if (const auto value = static_cast<uint8_t>(type); value >= g_firstUserScale)
		{
			UserScaleNames& own = userScaleNames();
			const std::scoped_lock lock(own.mutex);
			return own.places.at(value - g_firstUserScale).name;
		}
		for (const ScaleEntry& entry : g_scales)
			if (entry.type == type)
				return entry.name;
		return g_scales[0].name; // not reached: every type is in the table
	}

	std::string scaleTypeTitle(ScaleType type)
	{
		if (static_cast<uint8_t>(type) >= g_firstUserScale)
			return scaleTypeName(type);
		UserScaleNames& own = userScaleNames();
		const std::scoped_lock lock(own.mutex);
		const auto title = own.titles.find(type);
		return title == own.titles.end() ? std::string() : title->second;
	}

	std::optional<ScaleType> scaleTypeFromName(const std::string& name)
	{
		for (const ScaleEntry& entry : g_scales)
			if (name == entry.name)
				return entry.type;
		UserScaleNames& own = userScaleNames();
		const std::scoped_lock lock(own.mutex);
		for (const auto& [type, title] : own.titles)
			if (title == name)
				return type;
		for (const size_t place : own.order)
			if (own.places.at(place).name == name)
				return static_cast<ScaleType>(g_firstUserScale + place);
		return std::nullopt;
	}

	void setUserScales(const std::vector<UserScale>& scales, const std::vector<std::string>& unused,
		const std::vector<ChangedScale>& changed)
	{
		UserScaleNames& own = userScaleNames();
		const std::scoped_lock lock(own.mutex);
		for (UserScaleNames::Place& place : own.places)
			place.there = false;
		own.order.clear();
		own.unused = unused;
		own.titles.clear();
		for (const ScaleEntry& entry : g_scales)
		{
			const auto found = std::find_if(changed.begin(), changed.end(),
				[&entry](const ChangedScale& each) { return each.scale == entry.name; });
			const bool notes = found != changed.end() && !found->steps.empty();
			g_changedScaleNotes.at(static_cast<size_t>(entry.type))
				.store(notes ? scaleNotes(found->steps) : uint16_t{0}, std::memory_order_relaxed);
			if (found != changed.end() && !found->title.empty())
				own.titles[entry.type] = found->title;
		}
		for (const UserScale& scale : scales)
		{
			const auto find = [&own](const auto& matches)
			{
				return static_cast<size_t>(
					std::find_if(own.places.begin(), own.places.end(), matches) - own.places.begin());
			};
			size_t at = find([&scale](const auto& place) { return place.name == scale.name; });
			if (scale.name.empty() || (at < g_maxUserScales && own.places.at(at).there) ||
				std::any_of(std::begin(g_scales), std::end(g_scales),
					[&scale](const ScaleEntry& entry) { return scale.name == entry.name; }))
				continue;
			if (at == g_maxUserScales)
				at = find([](const auto& place) { return place.name.empty(); });
			if (at == g_maxUserScales)
				at = find([](const auto& place) { return !place.there; });
			if (at == g_maxUserScales)
				break;
			g_userScaleNotes.at(at).store(scaleNotes(scale.steps), std::memory_order_relaxed);
			own.places.at(at) = {scale.name, true, scale.use};
			own.order.push_back(at);
		}
	}

	std::vector<std::string> usedScaleNames()
	{
		UserScaleNames& own = userScaleNames();
		const std::scoped_lock lock(own.mutex);
		std::vector<std::string> names;
		for (const ScaleEntry& entry : g_scales)
			if (std::find(own.unused.begin(), own.unused.end(), entry.name) == own.unused.end())
				names.emplace_back(entry.name);
		for (const size_t place : own.order)
			if (own.places.at(place).use)
				names.push_back(own.places.at(place).name);
		return names;
	}

	std::vector<std::string> scaleTypeNames()
	{
		std::vector<std::string> names;
		for (const ScaleEntry& entry : g_scales)
			names.emplace_back(entry.name);
		return names;
	}

	std::vector<int> scaleSteps(ScaleType type)
	{
		const ScaleEntry entry = scaleEntry(type);
		return {entry.steps.begin(), entry.steps.begin() + entry.size};
	}

	std::vector<int> factoryScaleSteps(ScaleType type)
	{
		for (const ScaleEntry& entry : g_scales)
			if (entry.type == type)
				return {entry.steps.begin(), entry.steps.begin() + entry.size};
		return {};
	}

	int nearestInScale(int pitch, const Scale& scale) noexcept
	{
		return closestInScale(pitch, scale);
	}

	int transposePitch(int pitch, const TransposeSettings& settings)
	{
		int result = pitch + settings.semitones;
		if (settings.from && settings.to)
			result = correctToScale(result, *settings.from, *settings.to);
		if (settings.keepInRange)
			result = intoRange(result, settings.lowest, settings.highest);
		return intoRange(result, 0, 127);
	}

	void transpose(MidiPart& part, const NoteSelection& selection, const TransposeSettings& settings)
	{
		for (auto& [id, note] : part.notes)
			if (selection.contains(id))
				note.pitch = static_cast<uint8_t>(transposePitch(note.pitch, settings));
		if (selection.all())
			for (auto& [id, controller] : part.controllers)
				if (controller.type == ControllerType::PolyPressure)
					controller.number = static_cast<uint8_t>(transposePitch(controller.number, settings));
	}

	void legato(MidiPart& part, const NoteSelection& selection, time::Ticks overlap, bool betweenSelected)
	{
		for (auto& [channel, notes] : notesByChannel(part))
			for (size_t i = 0; i < notes.size(); ++i)
			{
				if (!selection.contains(notes[i]->id))
					continue;
				const Note* next = nextLater(
					notes, i, [&](const Note& note) { return !betweenSelected || selection.contains(note.id); });
				if (next != nullptr)
					notes[i]->length = std::max<Ticks>(1, next->position - notes[i]->position + overlap);
			}
	}

	void fixLengths(MidiPart& part, const NoteSelection& selection, time::Ticks length)
	{
		for (auto& [id, note] : part.notes)
			if (selection.contains(id))
				note.length = length;
	}

	void fixVelocities(MidiPart& part, const NoteSelection& selection, uint16_t velocity)
	{
		for (auto& [id, note] : part.notes)
			if (selection.contains(id))
				note.velocity = velocity;
	}

	void changeVelocities(MidiPart& part, const NoteSelection& selection, const VelocitySettings& settings)
	{
		constexpr auto maxVelocity = static_cast<double>(std::numeric_limits<uint16_t>::max());
		for (auto& [id, note] : part.notes)
		{
			if (!selection.contains(id))
				continue;
			const double velocity = static_cast<double>(note.velocity) / maxVelocity;
			const auto change = [&settings, &part, velocity, noteId = id]
			{
				switch (settings.type)
				{
				case VelocityChange::Add:
					return velocity + settings.amount;
				case VelocityChange::Compress:
					return velocity * settings.ratio;
				case VelocityChange::Limit:
					return std::clamp(velocity, settings.lower, settings.upper);
				case VelocityChange::Fixed:
					return settings.amount;
				case VelocityChange::Variance:
					return velocity * (1.0 - (settings.variance * unitRandom(part.id, noteId)));
				}
				return velocity;
			};
			const double changed = change();
			note.velocity = static_cast<uint16_t>(std::lround(std::clamp(changed, 0.0, 1.0) * maxVelocity));
		}
	}

	void pedalToNoteLength(MidiPart& part, const NoteSelection& selection, time::Ticks partLength)
	{
		// Each channel's pedal events in order. A muted one plays nothing: it holds no note and stays.
		std::map<uint8_t, std::vector<const Controller*>> pedals;
		for (const auto& [id, controller] : part.controllers)
			if (isSustain(controller) && !controller.muted)
				pedals[controller.channel].push_back(&controller);
		for (auto& [channel, events] : pedals)
			std::sort(events.begin(), events.end(), [](const Controller* a, const Controller* b)
				{ return std::tie(a->position, a->id) < std::tie(b->position, b->id); });
		const auto down = [](const Controller* pedal) { return controllerToMidi1(pedal->value) >= g_pedalDown; };

		std::set<uint8_t> processed;
		for (auto& [channel, notes] : notesByChannel(part))
			for (size_t i = 0; i < notes.size(); ++i)
			{
				Note& note = *notes[i];
				if (!selection.contains(note.id))
					continue;
				processed.insert(channel);
				const auto found = pedals.find(channel);
				if (found == pedals.end())
					continue;
				const std::vector<const Controller*>& events = found->second;
				// At the note's end its note-off comes before a pedal event at the same tick.
				const auto after = std::partition_point(events.begin(), events.end(),
					[&](const Controller* pedal) { return pedal->position < noteEnd(note); });
				if (after == events.begin() || !down(*std::prev(after)))
					continue;
				const auto release = std::find_if_not(after, events.end(), down);
				Ticks newEnd = release == events.end() ? std::max(partLength, noteEnd(note)) : (*release)->position;
				const Note* again = nextLater(notes, i, [&](const Note& other) { return other.pitch == note.pitch; });
				if (again != nullptr)
					newEnd = std::min(newEnd, again->position);
				note.length = std::max(note.length, newEnd - note.position);
			}
		eraseControllers(part, [&](const Controller& controller)
			{ return isSustain(controller) && !controller.muted && processed.count(controller.channel) != 0; });
	}

	void deleteOverlaps(MidiPart& part, const NoteSelection& selection, OverlapMode mode)
	{
		for (auto& [channel, notes] : notesByChannel(part))
			for (size_t i = 0; i < notes.size(); ++i)
			{
				Note& note = *notes[i];
				if (!selection.contains(note.id))
					continue;
				const Note* next = nextLater(notes, i,
					[&](const Note& other) { return mode == OverlapMode::Poly || other.pitch == note.pitch; });
				if (next != nullptr && noteEnd(note) > next->position)
					note.length = next->position - note.position;
			}
	}

	void deleteDoubles(MidiPart& part, const NoteSelection& selection)
	{
		// The note kept at each pitch, channel and position.
		std::map<std::tuple<uint8_t, uint8_t, Ticks>, const Note*> kept;
		std::vector<ObjectId> doubles;
		for (const auto& [id, note] : part.notes)
		{
			if (!selection.contains(id))
				continue;
			const Note*& keeper = kept[{note.channel, note.pitch, note.position}];
			if (keeper == nullptr)
			{
				keeper = &note;
			}
			else if (note.length > keeper->length)
			{
				doubles.push_back(keeper->id);
				keeper = &note;
			}
			else
			{
				doubles.push_back(id);
			}
		}
		eraseNotes(part, doubles);
	}

	void deleteControllers(MidiPart& part)
	{
		eraseControllers(part, [](const Controller& controller) { return isCurve(controller.type); });
	}

	bool isContinuousController(int number)
	{
		const bool bankSelect = number == 0 || number == 32;
		const bool dataEntry = number == 6 || number == 38;
		const bool switches = number >= 64 && number <= 69;
		const bool parameters = number >= 96 && number <= 101; // data increment and decrement, NRPN and RPN
		const bool channelMode = number >= 120;
		return number >= 0 && number <= 127 && !bankSelect && !dataEntry && !switches && !parameters && !channelMode;
	}

	void deleteContinuousControllers(MidiPart& part)
	{
		eraseControllers(part, [](const Controller& controller)
			{ return controller.type == ControllerType::Control && isContinuousController(controller.number); });
	}

	void deleteNotes(MidiPart& part, const NoteSelection& selection, const DeleteNotesSettings& settings)
	{
		const bool both = settings.both && settings.minimumLength && settings.minimumVelocity;
		std::vector<ObjectId> deleted;
		for (const auto& [id, note] : part.notes)
		{
			if (!selection.contains(id))
				continue;
			const bool tooShort = settings.minimumLength && note.length < *settings.minimumLength;
			const bool tooSoft = settings.minimumVelocity && note.velocity < *settings.minimumVelocity;
			if (both ? tooShort && tooSoft : tooShort || tooSoft)
				deleted.push_back(id);
		}
		eraseNotes(part, deleted);
	}

	void restrictPolyphony(MidiPart& part, const NoteSelection& selection, int voices)
	{
		std::vector<ObjectId> silenced;
		for (auto& [channel, notes] : notesByChannel(part))
		{
			std::vector<Note*> sounding; // in the order they started, the lowest first among notes that start together
			for (Note* note : notes)
			{
				if (!selection.contains(note->id))
					continue;
				sounding.erase(std::remove_if(sounding.begin(), sounding.end(),
								   [&](const Note* other) { return noteEnd(*other) <= note->position; }),
					sounding.end());
				while (!sounding.empty() && static_cast<int>(sounding.size()) >= voices)
				{
					Note* oldest = sounding.front();
					sounding.erase(sounding.begin());
					oldest->length = note->position - oldest->position;
					if (oldest->length <= 0)
						silenced.push_back(oldest->id);
				}
				sounding.push_back(note);
			}
		}
		eraseNotes(part, silenced);
	}

	void thinOut(MidiPart& part, time::Ticks minimumDistance)
	{
		std::map<LaneKey, std::vector<const Controller*>> lanes;
		for (const auto& [id, controller] : part.controllers)
			if (isContinuous(controller))
				lanes[laneOf(controller)].push_back(&controller);
		std::vector<ObjectId> removed;
		for (auto& [key, events] : lanes)
		{
			std::sort(events.begin(), events.end(), comesBefore);
			// For each event, the next one with another value, or none.
			std::vector<const Controller*> nextChange(events.size(), nullptr);
			for (size_t i = events.size() - 1; i > 0; --i)
				nextChange[i - 1] = events[i]->value != events[i - 1]->value ? events[i] : nextChange[i];
			const auto direction = [](uint32_t from, uint32_t to) { return (to > from) - (to < from); };
			const Controller* kept = events.front();
			for (size_t i = 1; i < events.size(); ++i)
			{
				const Controller& event = *events[i];
				const bool last = i + 1 == events.size();
				const Controller* next = nextChange[i];
				const bool turns =
					next != nullptr && direction(kept->value, event.value) * direction(event.value, next->value) < 0;
				const bool repeated = event.value == kept->value;
				const bool close = event.position - kept->position < minimumDistance;
				// A value that holds a while is kept where it starts, not only where it repeats.
				const bool holds = !last && events[i + 1]->position - event.position >= minimumDistance;
				if (repeated || (close && !turns && !last && !holds))
					removed.push_back(event.id);
				else
					kept = &event;
			}
		}
		for (const ObjectId id : removed)
			part.controllers.erase(id);
	}

	void reverse(MidiPart& part, const NoteSelection& selection, Ticks partLength, const NewId& newId)
	{
		std::vector<Ticks> positions;
		for (const auto& [id, note] : part.notes)
			if (selection.contains(id))
				positions.push_back(note.position);
		if (selection.all())
			for (const auto& [id, controller] : part.controllers)
				if (holdsValue(controller))
					positions.push_back(controller.position);
		if (positions.empty())
			return;
		const auto [first, last] = std::minmax_element(positions.begin(), positions.end());
		if (*first == *last)
			return;
		const Ticks mirror = *first + *last;
		for (auto& [id, note] : part.notes)
			if (selection.contains(id))
				note.position = mirror - note.position;
		if (selection.all())
			mirrorControllers(part, *first, *last, partLength, newId);
	}

	void invert(MidiPart& part, const NoteSelection& selection, Ticks partLength, const NewId& newId)
	{
		std::vector<Ticks> positions;
		for (const auto& [id, note] : part.notes)
			if (selection.contains(id))
			{
				positions.push_back(note.position);
				positions.push_back(noteEnd(note));
			}
		if (selection.all())
			for (const auto& [id, controller] : part.controllers)
				if (holdsValue(controller))
					positions.push_back(controller.position);
		if (positions.empty())
			return;
		const auto [first, last] = std::minmax_element(positions.begin(), positions.end());
		if (*first == *last)
			return;
		const Ticks mirror = *first + *last;
		for (auto& [id, note] : part.notes)
			if (selection.contains(id))
				note.position = mirror - noteEnd(note);
		if (selection.all())
			mirrorControllers(part, *first, *last, partLength, newId);
	}

	void strum(MidiPart& part, const NoteSelection& selection, const StrumSettings& settings)
	{
		// The chords of the selected notes: per channel, the ones that start within the window of the first of them.
		std::vector<std::vector<ObjectId>> chords;
		for (auto& [channel, notes] : notesByChannel(part))
		{
			std::vector<ObjectId> group;
			for (const Note* note : notes)
			{
				if (!selection.contains(note->id))
					continue;
				if (!group.empty() && note->position > part.notes.at(group.front()).position + settings.window)
				{
					if (group.size() > 1)
						chords.push_back(std::move(group));
					group.clear();
				}
				group.push_back(note->id);
			}
			if (group.size() > 1)
				chords.push_back(std::move(group));
		}
		// Alternating goes per chord, in the order the chords start.
		const auto startsBeforeId = [&part](ObjectId a, ObjectId b)
		{ return startsBefore(&part.notes.at(a), &part.notes.at(b)); };
		std::sort(chords.begin(), chords.end(), [&](const std::vector<ObjectId>& a, const std::vector<ObjectId>& b)
			{ return startsBeforeId(a.front(), b.front()); });
		for (size_t c = 0; c < chords.size(); ++c)
		{
			std::vector<ObjectId>& chord = chords[c];
			std::sort(chord.begin(), chord.end(),
				[&](ObjectId a, ObjectId b)
				{
					const Note& first = part.notes.at(a);
					const Note& second = part.notes.at(b);
					return std::tie(first.pitch, first.id) < std::tie(second.pitch, second.id);
				});
			const size_t count = chord.size();
			const bool up = settings.direction == StrumDirection::Up ||
				(settings.direction == StrumDirection::Alternating && c % 2 == 0);
			for (size_t rank = 0; rank < count; ++rank)
			{
				Note& note = part.notes.at(chord[rank]);
				const size_t steps = up ? rank : count - 1 - rank;
				Ticks offset = static_cast<Ticks>(steps) * settings.spacing;
				if (settings.random > 0.0)
					offset += static_cast<Ticks>(std::lround(settings.random * static_cast<double>(settings.spacing) *
						unitRandom(settings.seed != 0 ? settings.seed : part.id, note.id)));
				const Ticks end = noteEnd(note);
				const Ticks length =
					std::min(note.length, std::max(settings.minimumLength, end - note.position - offset));
				note.position = std::max<Ticks>(0, end - length);
				note.length = end - note.position;
			}
		}
	}

	Ticks StretchSpan::at(Ticks position) const
	{
		const auto length = static_cast<double>(newTo - newFrom);
		const double x = static_cast<double>(position - from) / static_cast<double>(to - from);
		const double linear = static_cast<double>(position - from) * length / static_cast<double>(to - from);
		// x + curve x (x - 1) rises from 0 to 1 for curves of -1 to 1.
		return newFrom + static_cast<Ticks>(std::llround(linear + (curve * length * x * (x - 1.0))));
	}

	void stretch(MidiPart& part, Ticks partStart, const NoteSelection& selection, const std::set<ObjectId>& controllers,
		const StretchSpan& span)
	{
		for (auto& [id, note] : part.notes)
		{
			if (!selection.contains(id))
				continue;
			const Ticks start = partStart + note.position;
			const Ticks newStart = span.at(start);
			for (ExpressionPoint& point : note.expressions)
				point.position = std::max<Ticks>(span.at(start + point.position) - newStart, 0);
			const Ticks end = start + note.length;
			note.releaseLength = std::max<Ticks>(span.at(end + note.releaseLength) - span.at(end), 0);
			note.length = std::max<Ticks>(span.at(start + note.length) - newStart, 1);
			note.position = newStart - partStart;
		}
		for (auto& [id, controller] : part.controllers)
		{
			const Ticks position = partStart + controller.position;
			if ((selection.all() || controllers.count(id) != 0) && position >= span.from && position <= span.to)
				controller.position = std::max<Ticks>(span.at(position) - partStart, 0);
		}
	}

	namespace
	{
		// What a track does to a note's pitch before its part's transpose, as compilePart in rendersnapshot.cpp plays
		// it: a drum map plays the note's sound, its O-note on its channel and not at all if it is muted; on a track
		// without one, the chord track, if the track follows it, maps the pitch.
		class TrackPitches
		{
		public:
			TrackPitches(const Project& project, ObjectId track)
				: m_map(drumMapOf(project, track)), m_follower(project, track),
				  m_trackChannel(trackMidiChannel(project, track))
			{
			}

			// The track's MIDI channel, which plays its events instead of their own, or none for Any.
			std::optional<int> trackChannel() const { return m_trackChannel; }

			bool silent(int pitch) const { return m_map != nullptr && sound(pitch).mute; }

			int played(int pitch, Ticks at) const
			{
				if (m_map != nullptr)
					return sound(pitch).oNote;
				return m_follower.active() ? m_follower.pitch(pitch, at) : pitch;
			}

			uint8_t channel(int pitch, uint8_t noteChannel) const
			{
				if (m_map == nullptr || sound(pitch).channel < 0)
					return noteChannel;
				return static_cast<uint8_t>(sound(pitch).channel);
			}

			// Whether a note plays the same with the semitones added to its pitch as with them added to what the track
			// makes of it; a pitch beyond 0-127 that would play doesn't. plays(target) tells whether what the track
			// makes of it, transposed, plays after what is added later. A note that doesn't play either way counts
			// where the moved pitch is beyond 0-127, as bounce leaves it out, and where the track makes of the moved
			// pitch what it makes of the note, so that it comes back alike when the track's MIDI modifiers change
			// (#1240).
			template <typename Plays>
			bool transposesInNote(const Note& note, int semitones, Ticks at, const Plays& plays) const
			{
				if (silent(note.pitch))
					return true;
				const int target = played(note.pitch, at) + semitones;
				const int moved = note.pitch + semitones;
				if (moved < 0 || moved > 127)
					return !plays(target);
				return !silent(moved) && played(moved, at) == target &&
					channel(moved, note.channel) == channel(note.pitch, note.channel);
			}

			// The pitch to store for the track to play target on a channel at a position: own if that plays it, so that
			// a track merged onto itself keeps its pitches, else the nearest that does. If none does, target, which the
			// track then maps like any note of its own.
			int stored(int target, uint8_t onChannel, Ticks at, int own) const
			{
				if (m_map == nullptr && !m_follower.active())
					return target;
				const auto plays = [&](int pitch)
				{
					return pitch >= 0 && pitch <= 127 && !silent(pitch) && played(pitch, at) == target &&
						channel(pitch, onChannel) == onChannel;
				};
				if (plays(own))
					return own;
				for (int distance = 0; distance <= 127; ++distance)
					for (const int pitch : {target - distance, target + distance})
						if (plays(pitch))
							return pitch;
				return target;
			}

			// The channel to store for the track to play an event on onChannel, a note of the pitch stored or, with -1,
			// a controller: own where the track plays it the same, so that a track merged onto itself keeps its events'
			// channels, else onChannel. A track set to a channel plays every channel on it.
			uint8_t storedChannel(uint8_t onChannel, uint8_t own, int pitch = -1) const
			{
				const auto playedOn = [&](uint8_t stored)
				{
					const auto on = static_cast<uint8_t>(m_trackChannel.value_or(stored));
					return pitch < 0 ? on : channel(pitch, on);
				};
				return playedOn(own) == playedOn(onChannel) ? own : onChannel;
			}

		private:
			const DrumSound& sound(int pitch) const { return m_map->sounds.at(static_cast<size_t>(pitch)); }

			const DrumMap* m_map;
			ChordFollower m_follower;
			std::optional<int> m_trackChannel;
		};

		// A track's MIDI modifiers as playback applies them to its parts' notes: none while they are bypassed.
		Modifiers trackModifiers(const Project& project, ObjectId track)
		{
			const Modifiers& modifiers = project.channels.at(project.trackById.at(track).channel).modifiers;
			return modifiers.bypass ? Modifiers() : modifiers;
		}

		// The smallest and the largest sum the random modifiers for a target add.
		std::pair<int64_t, int64_t> randomSpan(const Modifiers& modifiers, RandomTarget target)
		{
			std::pair<int64_t, int64_t> span{0, 0};
			for (const RandomModifier& random : modifiers.random)
				if (random.target == target && random.minimum <= random.maximum)
				{
					span.first += random.minimum;
					span.second += random.maximum;
				}
			return span;
		}

		// Whether a pitch, with the part's transpose and the global transpose, plays through the modifiers for some
		// random pitch they draw: modifyNote leaves out a key beyond 0-127 before any range modifier.
		bool pitchPlays(const Modifiers& modifiers, int pitch)
		{
			const auto [low, high] = randomSpan(modifiers, RandomTarget::Pitch);
			const int64_t key = int64_t{pitch} + modifiers.transpose;
			return key + high >= 0 && key + low <= 127;
		}

		// Whether a note with a MIDI 1.0 velocity plays as loud through the modifiers with the part's velocity added
		// to it, as bounce stores it, as with the part's velocity added after the modifiers' compression, as playback
		// adds it, for every random velocity they draw.
		bool velocityInNote(const Modifiers& modifiers, int velocity, int partVelocity)
		{
			if (partVelocity == 0)
				return true;
			// Pitches play no part: modifyNote then sees a key that passes.
			Modifiers neutral = modifiers;
			neutral.transpose = 0;
			for (RandomModifier& random : neutral.random)
				if (random.target != RandomTarget::Velocity)
					random.target = RandomTarget::Off;
			for (RangeModifier& range : neutral.range)
				if (range.target == RangeTarget::NoteLimit || range.target == RangeTarget::NoteFilter)
					range.target = RangeTarget::Off;
			// Each random value as a shift: where it adds nothing, modifyNote leaves the velocity, which is within
			// 1-127 already, as clamping it would.
			const auto [low, high] = randomSpan(neutral, RandomTarget::Velocity);
			for (RandomModifier& random : neutral.random)
				random.target = RandomTarget::Off;
			const uint16_t stored =
				velocityFromMidi1(static_cast<uint8_t>(std::clamp(velocity + partVelocity, 1, 127)));
			// Beyond ±254 every sum clamps alike.
			for (int64_t offset = std::max<int64_t>(low, -254); offset <= std::min<int64_t>(high, 254); ++offset)
			{
				Modifiers before = neutral;
				before.velocityShift += partVelocity + static_cast<int>(offset);
				Modifiers after = neutral;
				after.velocityShift += static_cast<int>(offset);
				uint8_t pitch = 60;
				uint16_t playedBefore = velocityFromMidi1(static_cast<uint8_t>(velocity));
				const bool playsBefore = modifyNote(before, 0, pitch, playedBefore);
				uint16_t playedAfter = stored;
				const bool playsAfter = modifyNote(after, 0, pitch, playedAfter);
				if (playsBefore != playsAfter ||
					(playsBefore && velocityToMidi1(playedBefore) != velocityToMidi1(playedAfter)))
					return false;
			}
			return true;
		}

		// The root key and Global Transpose setting of a part (#888).
		struct GlobalSetting
		{
			int rootKey = -1;
			bool independent = false;
		};

		bool operator==(const GlobalSetting& a, const GlobalSetting& b)
		{
			return a.rootKey == b.rootKey && a.independent == b.independent;
		}

		// The transposition a part plays its notes with at a position, its own transpose included, as compilePart adds
		// it: Keep Transpose in Octave Range folds the two as one sum (#896, #1453).
		int playedAt(const Project& project, const MidiPart& part, Ticks at)
		{
			return globalTranspose(project, part, project.tempo.toSamples(at, project.sampleRate));
		}

		// The global transpose a part with the setting and no transpose of its own plays at a position.
		int globalAt(const Project& project, const GlobalSetting& setting, Ticks at)
		{
			MidiPart probe;
			probe.rootKey = setting.rootKey;
			probe.independent = setting.independent;
			return playedAt(project, probe, at);
		}

		// The semitones a part transposes a note at a position by, against a part with another global setting and no
		// transpose of its own: the difference of what the two play their notes with.
		int semitonesAgainst(const Project& project, const MidiPart& part, const GlobalSetting& other, Ticks at)
		{
			return playedAt(project, part, at) - globalAt(project, other, at);
		}

		// The root key and Global Transpose setting (#954) of a part made from source parts: the one they all share,
		// so that playback transposes the notes as it did, or else the project root key and follow, which each note's
		// difference to it goes into, so that it keeps the pitch it played with. Without sources, no root key.
		GlobalSetting sharedSetting(const Project& project, const std::vector<const MidiPart*>& sources)
		{
			if (sources.empty())
				return {};
			const GlobalSetting front{sources.front()->rootKey, sources.front()->independent};
			const bool shared = std::all_of(sources.begin(), sources.end(),
				[&](const MidiPart* part) { return GlobalSetting{part->rootKey, part->independent} == front; });
			return shared ? front : GlobalSetting{project.rootKey, false};
		}

		// A part to bounce, and what of its transpose, Global Transpose and velocity goes into its notes.
		struct Bounced
		{
			ObjectId id = 0;
			// Its transpose, and the difference between its global transpose and that of the global setting the new
			// part plays its notes with.
			bool pitchInNotes = false;
			GlobalSetting against;
			bool velocityInNotes = false; // its velocity
		};

		// The settings of a part that bounce makes.
		struct BouncedSetting
		{
			int transpose = 0;
			int velocity = 0;
			GlobalSetting global;
		};

		bool operator<(const BouncedSetting& a, const BouncedSetting& b)
		{
			return std::tie(a.transpose, a.velocity, a.global.rootKey, a.global.independent) <
				std::tie(b.transpose, b.velocity, b.global.rootKey, b.global.independent);
		}

		// The parts, none muted, as one new part with the setting from the first one's start to the last one's end,
		// on the lowest of their lanes. Adds the notes' new ids, by the old ones, to newIds.
		MidiPart combine(Project& project, const std::vector<Bounced>& parts, const BouncedSetting& setting,
			const TrackPitches& pitches, std::map<ObjectId, ObjectId>& newIds)
		{
			const MidiPart* earliest = nullptr;
			Ticks start = 0;
			Ticks end = 0;
			int lane = 0;
			for (const Bounced& bounced : parts)
			{
				const MidiPart& part = project.midiParts.at(bounced.id);
				const Ticks from = partStart(project, part);
				lane = earliest == nullptr ? part.lane : std::min(lane, part.lane);
				end = earliest == nullptr ? partEnd(project, part) : std::max(end, partEnd(project, part));
				if (earliest == nullptr || from < start)
				{
					earliest = &part;
					start = from;
				}
			}
			MidiPart combined;
			combined.id = project.newId();
			combined.track = earliest->track;
			combined.name = earliest->name;
			combined.color = earliest->color;
			combined.lane = lane;
			combined.transpose = setting.transpose;
			combined.velocity = setting.velocity;
			combined.rootKey = setting.global.rootKey;
			combined.independent = setting.global.independent;
			place(project, combined, start, end);
			const Ticks combinedStart = partStart(project, combined);
			for (const Bounced& bounced : parts)
			{
				const MidiPart& part = project.midiParts.at(bounced.id);
				const Ticks from = partStart(project, part);
				const Ticks shift = from - combinedStart;
				const Ticks partTo = partEnd(project, part);
				const Ticks length = partTo - from;
				const std::map<ObjectId, Note> played = playedNotes(project, part);
				std::map<ObjectId, uint8_t> pitchOf;  // of the notes written, for their poly pressure
				std::map<ObjectId, ObjectId> partIds; // new ids of this part alone: shared copies have the same ids
				for (const auto& [noteId, note] : played)
				{
					if (note.position >= length)
						continue;
					const Ticks at = from + note.position;
					Note copy = note;
					if (bounced.pitchInNotes && !pitches.silent(note.pitch))
					{
						// transposesInNote lets a pitch beyond 0-127 through only for a note that plays nowhere,
						// which is left out.
						const int moved = note.pitch + semitonesAgainst(project, part, bounced.against, at);
						if (moved < 0 || moved > 127)
							continue;
						copy.pitch = static_cast<uint8_t>(moved);
					}
					pitchOf[noteId] = copy.pitch;
					copy.id = partIds[noteId] = project.newId();
					moveWithOrigin(copy, shift);
					// It ends with its part, also where Reset Quantize puts it back.
					const auto cut = [end = partTo - combinedStart](Ticks position, Ticks noteLength)
					{ return std::max<Ticks>(std::min(noteLength, end - position), 1); };
					copy.length = cut(copy.position, copy.length);
					if (copy.origin)
						for (NoteTiming* timing : {&copy.origin->original, &copy.origin->quantized})
							timing->length = cut(timing->position, timing->length);
					if (bounced.velocityInNotes && part.velocity != 0)
					{
						// As playback shifts it: in MIDI 1.0 velocities, a note-on staying at least 1.
						const auto shifted = [&part](uint16_t velocity)
						{
							const int played = std::clamp(velocityToMidi1(velocity) + part.velocity, 1, 127);
							return velocityFromMidi1(static_cast<uint8_t>(played));
						};
						copy.velocity = shifted(note.velocity);
						if (copy.origin) // a groove can have changed it
							for (NoteTiming* timing : {&copy.origin->original, &copy.origin->quantized})
								timing->velocity = shifted(timing->velocity);
					}
					combined.notes[copy.id] = copy;
				}
				// Poly pressure presses the key of its note as playback does (#2158): the note's new pitch, nothing
				// if the note is left out, and without a note the key moved by the transposition.
				const PressedNotes pressed(played, trackMidiChannel(project, part.track).has_value());
				for (const auto& [controllerId, controller] : part.controllers)
					if (controller.position < length)
					{
						Controller copy = controller;
						if (bounced.pitchInNotes && controller.type == ControllerType::PolyPressure)
						{
							int key = controller.number +
								semitonesAgainst(project, part, bounced.against, from + controller.position);
							if (const Note* note = pressed.find(controller))
							{
								const auto found = pitchOf.find(note->id);
								key = found != pitchOf.end() ? found->second : -1;
							}
							if (key < 0 || key > 127)
								continue;
							copy.number = static_cast<uint8_t>(key);
						}
						copy.id = project.newId();
						moveWithOrigin(copy, shift);
						followNote(copy, partIds);
						combined.controllers[copy.id] = copy;
					}
				newIds.insert(partIds.begin(), partIds.end());
			}
			return combined;
		}

		// A note as a track's sequencer plays it into its MIDI effects, in project samples.
		struct PlayedNote
		{
			time::Samples start = 0;
			time::Samples end = 0;
			uint8_t channel = 0;
			uint8_t pitch = 0;
			uint16_t velocity = 0;
			const Note* from = nullptr;               // the merged note whose note-on played it: its attributes (#2000)
			std::vector<ExpressionPoint> expressions; // its per-note expression, at project ticks
		};

		// The parameter of the NoteExpression event that runEffects sends after each note-on, its value the note's
		// index, so that the notes the effects play from it are known: it goes where the note's expression goes.
		constexpr uint32_t g_sourceTag = 0xFFFFFFFF;

		// The slots of a MIDI insert or send section whose effects play a track's parts, in order, as the sequencer
		// takes them: none while the section is bypassed, and of the inserts only those below the divider, as those
		// above play the track's input alone.
		std::vector<const EffectSlot*> playingEffects(const EffectRack& rack, bool inserts)
		{
			std::vector<const EffectSlot*> slots;
			for (size_t number = inserts ? rack.divider : 0; !rack.bypass && number < rack.slots.size(); ++number)
				if (rack.slots[number].on && processors::findMidiEffect(rack.slots[number].effect) != nullptr)
					slots.push_back(&rack.slots[number]);
			return slots;
		}

		// Where a part starts once its events are where a delay plays them, in its track's time base.
		Ticks delayedStart(const Project& project, const MidiPart& part, time::Samples delay)
		{
			const Ticks start = partStart(project, part);
			if (delay == 0)
				return start;
			return time::toTicks(trackPosition(project, project.trackById.at(part.track),
									 std::max<Ticks>(delayedTicks(project, start, delay), 0)),
				project.tempo, project.sampleRate);
		}

		// Moves a note of a part, at project ticks, to where a delay plays it, with its length, its expression and its
		// release phase, which the part's end cuts: not to before the project's start, but as long there. The part
		// starts at movedFrom then, for where Reset Quantize puts the note back.
		void delayNote(
			const Project& project, Note& note, Ticks partFrom, Ticks partTo, Ticks movedFrom, time::Samples delay)
		{
			const Ticks start = note.position;
			const Ticks end = start + note.length;
			// A start between two samples can come out a little before the project's start.
			const auto later = [&project, by = noteDelay(project, start, delay)](Ticks tick)
			{ return std::max<Ticks>(delayedTicks(project, tick, by), 0); };
			note.position = later(start);
			note.length = std::max<Ticks>(later(end) - note.position, note.length > 0 ? 1 : 0);
			for (ExpressionPoint& point : note.expressions)
				point.position = later(start + point.position) - note.position;
			if (note.releaseLength > 0)
				note.releaseLength = later(std::max(std::min(end + note.releaseLength, partTo), end)) - later(end);
			if (note.origin)
				for (NoteTiming* timing : {&note.origin->original, &note.origin->quantized})
				{
					timing->position += std::max<Ticks>(note.position - movedFrom, 0) - (start - partFrom);
					timing->length += note.length - (end - start);
				}
		}

		// Moves a part to where a delay plays its events, along with the notes and controllers that are to go into it,
		// at project ticks. The part gets longer for what would play past its end: notes held at the project's start,
		// what a MIDI insert plays from them, and an event on its last sample.
		void movePartWithDelay(Project& project, MidiPart& part, Ticks start, time::Samples delay,
			const std::vector<Note>& notes, const std::vector<Controller>& controllers)
		{
			Ticks end = std::max<Ticks>(delayedTicks(project, partEnd(project, part), delay), 0);
			const auto holds = [&](Ticks position)
			{
				const time::Samples plays = project.tempo.toSamples(position, project.sampleRate);
				end = std::max(end, project.tempo.toTicks(plays + 1, project.sampleRate));
			};
			for (const Note& note : notes)
			{
				holds(note.position);
				end = std::max(end, note.position + note.length + note.releaseLength);
			}
			for (const Controller& controller : controllers)
				holds(controller.position);
			place(project, part, start, end);
		}

		// Moves where Reset Quantize puts a controller back, for one that a delay moves within its part by so many
		// ticks.
		void moveOrigin(Controller& controller, Ticks by)
		{
			if (controller.quantizeOrigin)
			{
				controller.quantizeOrigin->position += by;
				controller.quantizeOrigin->movedTo += by;
			}
		}

		// An event as the sequencer plays it into a track's MIDI effects, or as they play it, in project samples.
		struct Timed
		{
			time::Samples at;
			graph::ProcessEvent event;
		};

		// The controller types that play through a track's MIDI effects, by their events' types, as the sequencer
		// sends them (controllerEvent in sequencer.cpp). Merge keeps SysEx as stored, since the built-in effects pass
		// it unchanged, and the directions, since they never play.
		constexpr std::array<std::pair<ControllerType, graph::ProcessEvent::Type>, 5> g_effectControllers = {{
			{ControllerType::Control, graph::ProcessEvent::Type::Controller},
			{ControllerType::PitchBend, graph::ProcessEvent::Type::PitchBend},
			{ControllerType::ChannelPressure, graph::ProcessEvent::Type::ChannelPressure},
			{ControllerType::PolyPressure, graph::ProcessEvent::Type::PolyPressure},
			{ControllerType::Program, graph::ProcessEvent::Type::Program},
		}};

		// The event type a controller type plays through the effects as, if it does.
		std::optional<graph::ProcessEvent::Type> effectEvent(ControllerType type)
		{
			for (const auto& [controller, event] : g_effectControllers)
				if (controller == type)
					return event;
			return std::nullopt;
		}

		// The controller type of an event the effects play, if it is one.
		std::optional<ControllerType> effectController(graph::ProcessEvent::Type type)
		{
			for (const auto& [controller, event] : g_effectControllers)
				if (event == type)
					return controller;
			return std::nullopt;
		}

		// Whether a controller type keeps its number in an event's key: pitch bend and channel pressure have none.
		bool keyed(ControllerType type)
		{
			return type != ControllerType::PitchBend && type != ControllerType::ChannelPressure;
		}

		// Plays notes, and the controllers given, through MIDI effects, each playing what the one before it played,
		// as a track's sequencer runs them from the first event on, with the slots' values and the project's tempo map.
		// Offline, in blocks of a fixed size, so that the same notes give the same result every time (rule 6); the
		// effects play the same for every block size anyway. The notes' expression plays into them as the sequencer
		// sends it, and what they play of it goes to the notes it lands on, as do the attributes of the note whose
		// note-on played them. A note-on of a channel and pitch that sounds already ends the note there. The controller
		// events the effects play go to controllersOut. It stops once the notes that start before until have ended:
		// what starts later isn't merged. With notesOnly, as for a send to the track's own instrument, only notes,
		// common expression and poly pressure enter the effects: channel-wide messages already reach it once.
		std::vector<PlayedNote> runEffects(const Project& project, const std::vector<const EffectSlot*>& chain,
			std::vector<PlayedNote> notes, time::Samples until, const std::vector<Timed>& controllers,
			std::vector<Timed>& controllersOut, bool notesOnly = false)
		{
			using Type = graph::ProcessEvent::Type;
			constexpr uint32_t block = 256;
			// As the sequencer plays them: in the order of their starts and then pitches, as the render snapshot sorts
			// them, a note of no samples not at all and without ending another (MidiSequencer::setSequence), and one
			// that starts where a note of its channel and pitch sounds ends that one, its own end taking the place of
			// the earlier one's.
			std::stable_sort(notes.begin(), notes.end(), [](const PlayedNote& a, const PlayedNote& b)
				{ return std::tie(a.start, a.pitch) < std::tie(b.start, b.pitch); });
			std::array<size_t, size_t{16} * 128> last{}; // per channel and pitch, 1 + the last note in notes, or 0
			for (size_t i = 0; i < notes.size(); ++i)
			{
				if (notes[i].end <= notes[i].start)
					continue;
				size_t& before = last[((notes[i].channel % 16) * 128) + (notes[i].pitch % 128)];
				if (before != 0 && notes[before - 1].end > notes[i].start)
					notes[before - 1].end = notes[i].start;
				before = i + 1;
			}
			notes.erase(std::remove_if(
							notes.begin(), notes.end(), [](const PlayedNote& note) { return note.end <= note.start; }),
				notes.end());
			if (chain.empty() || (notes.empty() && controllers.empty()))
				return notes;
			std::vector<Timed> in;
			in.reserve((2 * notes.size()) + controllers.size());
			// The controllers first, so that at one sample they stay after the note-offs and before the note-ons, as
			// the sequencer sends them.
			std::copy_if(controllers.begin(), controllers.end(), std::back_inserter(in),
				[notesOnly](const Timed& each) { return !notesOnly || each.event.type == Type::PolyPressure; });
			for (const PlayedNote& note : notes)
			{
				graph::ProcessEvent event;
				event.type = Type::NoteOn;
				event.channel = note.channel;
				event.key = note.pitch;
				event.velocity = note.velocity;
				in.push_back({note.start, event});
				event.type = Type::NoteExpression;
				event.parameter = g_sourceTag;
				event.parameterValue = static_cast<double>(&note - notes.data());
				in.push_back({note.start, event});
				for (const ExpressionPoint& point : note.expressions)
				{
					const graph::ProcessEvent expression =
						expressionEvent(point.type, point.value, note.channel, note.pitch);
					if (!notesOnly || expression.type == Type::NoteExpression || expression.type == Type::PolyPressure)
						in.push_back({project.tempo.toSamples(point.position, project.sampleRate), expression});
				}
				event.type = Type::NoteOff;
				event.velocity = 0;
				in.push_back({note.end, event});
			}
			if (in.empty())
				return {};
			// Note-offs before note-ons at the same sample, as the sequencer sends them.
			std::stable_sort(in.begin(), in.end(),
				[](const Timed& a, const Timed& b)
				{
					return std::make_pair(a.at, a.event.type != Type::NoteOff) <
						std::make_pair(b.at, b.event.type != Type::NoteOff);
				});
			std::vector<std::shared_ptr<processors::MidiEffect>> effects;
			for (const EffectSlot* slot : chain)
			{
				effects.push_back(processors::createMidiEffect(slot->effect));
				effects.back()->prepareFor(project.sampleRate, block);
				if (auto* chords = dynamic_cast<processors::KeyChords*>(effects.back().get()))
					chords->setKeyChords(slot->chords);
				for (size_t parameter = 0; parameter < slot->parameters.size(); ++parameter)
					effects.back()->setParameter(static_cast<uint32_t>(parameter), slot->parameters[parameter]);
			}
			std::vector<graph::EventBuffer> buffers;
			for (size_t i = 0; i <= effects.size(); ++i)
				buffers.emplace_back(graph::g_maxEventsPerBlock);
			std::vector<PlayedNote> played;
			std::array<size_t, size_t{16} * 128> sounding{}; // per channel and pitch, 1 + its note in played, or 0
			size_t next = 0;
			size_t held = 0; // the notes out that start before until and sound still
			for (time::Samples at = in.front().at; at <= in.back().at; at += block)
			{
				// Past until, only the ends of the notes that started before it count.
				if (at >= until && held == 0)
					break;
				buffers[0].clear();
				for (; next < in.size() && in[next].at < at + block; ++next)
				{
					graph::ProcessEvent event = in[next].event;
					event.offset = static_cast<uint32_t>(in[next].at - at);
					// As the graph's buffers do, a full one keeps the note-offs.
					if (event.type == Type::NoteOff)
						buffers[0].addEnd(event);
					else
						buffers[0].add(event);
				}
				const graph::TransportSegment segment{0, block, at, false};
				graph::TransportBlock transport;
				transport.playing = true;
				transport.position = at;
				transport.segments = &segment;
				transport.segmentCount = 1;
				transport.tempo = project.tempo.bpmAt(project.tempo.toTicks(at, project.sampleRate));
				transport.tempoMap = &project.tempo;
				for (size_t i = 0; i < effects.size(); ++i)
				{
					buffers[i + 1].clear();
					effects[i]->process({nullptr, 0, block, buffers[i], buffers[i + 1], transport});
				}
				for (const graph::ProcessEvent& event : buffers.back())
				{
					size_t& note = sounding[((event.channel % 16) * 128) + (event.key % 128)];
					const time::Samples sample = at + event.offset;
					if ((event.type == Type::NoteOn || event.type == Type::NoteOff) && note != 0)
					{
						played[note - 1].end = sample;
						held -= played[note - 1].start < until ? 1 : 0;
						note = 0;
					}
					if (event.type == Type::NoteOn)
					{
						played.push_back({sample, sample, event.channel, event.key, event.velocity, nullptr, {}});
						note = played.size();
						held += sample < until ? 1 : 0;
					}
					else if (event.type == Type::NoteExpression && note != 0 && event.parameter == g_sourceTag)
					{
						const auto index = static_cast<size_t>(event.parameterValue);
						if (played[note - 1].from == nullptr && index < notes.size())
							played[note - 1].from = notes[index].from;
					}
					else if (event.type == Type::NoteExpression && note != 0 && event.parameter != g_sourceTag &&
						isValidExpression(event.parameter))
					{
						played[note - 1].expressions.push_back(
							{event.parameter, project.tempo.toTicks(sample, project.sampleRate), event.parameterValue});
					}
					else if (effectController(event.type).has_value())
					{
						controllersOut.push_back({sample, event});
					}
				}
			}
			return played;
		}
	}

	std::vector<ObjectId> playingTracks(
		const Project& project, const std::map<std::string, std::string>& midiDeviceOutputs)
	{
		const std::unique_ptr<const RenderSnapshot> snapshot = compile(project, 0);
		std::map<ObjectId, size_t> channelIndex;
		for (size_t i = 0; i < snapshot->channels.size(); ++i)
			channelIndex[snapshot->channels[i].id] = i;
		const auto heard = [&snapshot, &midiDeviceOutputs](size_t index)
		{
			// Outputs form no loops; the count only guards against one.
			for (size_t steps = 0; steps <= snapshot->channels.size(); ++steps)
			{
				const RenderChannel& channel = snapshot->channels[index];
				if (channel.silent)
					return false;
				if (channel.output.kind == RenderTarget::Kind::Bus)
					return true;
				if (channel.output.kind != RenderTarget::Kind::Channel)
				{
					// A channel whose output is None goes nowhere, unless it is a MIDI track playing to a MIDI output
					// port: its own, or the output of its MIDI device (reference manual p. 1119).
					if (!channel.midiOutputPort.empty())
						return true;
					return channel.type == TrackType::Midi &&
						midiDeviceOutputs.find(channel.device) != midiDeviceOutputs.end();
				}
				index = static_cast<size_t>(channel.output.index);
			}
			return false;
		};
		std::vector<ObjectId> tracks;
		for (const ObjectId id : project.trackOrder())
		{
			const Track& track = project.trackById.at(id);
			const auto index = channelIndex.find(track.channel);
			if (isNoteTrack(track) && index != channelIndex.end() && heard(index->second))
				tracks.push_back(id);
		}
		return tracks;
	}

	PartChanges merge(Project& project, const MergeSettings& settings)
	{
		// Positions are compared with the locators in samples, as playback does: ticks are finer than samples, so a
		// locator in ticks can lie a little after an event that plays on it.
		const auto sampleOf = [&project](Ticks tick) { return project.tempo.toSamples(tick, project.sampleRate); };
		const auto inRange = [&](Ticks tick)
		{
			const time::Samples sample = sampleOf(tick);
			return sample >= settings.start && sample < settings.end;
		};
		Ticks start = project.tempo.toTicks(settings.start, project.sampleRate); // or the first event's, if earlier
		const Ticks end = project.tempo.toTicks(settings.end, project.sampleRate);
		const std::vector<ObjectId> tracks =
			settings.tracks.empty() ? playingTracks(project, settings.midiDeviceOutputs) : settings.tracks;

		// What plays in the range, in project ticks, and the last value of every controller before it. A note waits
		// as a candidate until the new part's root key and Global Transpose setting is known, which the parts its
		// notes come from decide (#954): the global transposition's difference goes through modifyNote like the rest.
		struct Candidate
		{
			Note note;           // as its track plays it, at its place in the project
			uint64_t seed;       // its part's and its own id, as playback draws them
			Modifiers modifiers; // its track's with Include Inserts, and its part's velocity only
			const MidiPart* source;
			Ticks sourceAt;     // where it is stored in its part, as playback sees the global transposition there
			uint8_t ownPitch;   // the pitch it is stored with, which a destination's map prefers
			uint8_t ownChannel; // the channel it is stored with, which a destination set to a channel keeps
			ObjectId id;        // its id in its part, for its poly pressure
			Ticks written;      // where it is without its track's delay
		};
		std::vector<Candidate> candidates;
		std::vector<Controller> controllers;
		// Poly pressure in the range presses the key of its note as playback does (#2158): where the merged note
		// it became is stored, in that note's part, and nothing if the note is left out; without a note, the key
		// moved by the transposition. intoInserts holds every controller type that plays through the inserts, as it
		// plays: on the channel it plays on, not the one the destination stores.
		struct Pressure
		{
			Controller controller; // as the destination stores it; in intoInserts, as it plays
			const MidiPart* source;
			ObjectId note; // the note it presses, 0 if none
			Ticks sourceAt;
		};
		std::vector<Pressure> pressures;
		// The controllers in the range of a track whose inserts play its notes, on the channels they play on, which
		// play into the inserts with the notes (#2186): what the inserts play of them is merged.
		std::vector<Pressure> intoInserts;
		// The directions of the merged tracks by their maps' groups, and where parts start in the range a reset of each
		// group, as they play from the default slot.
		struct GroupEvent
		{
			Ticks position;
			bool direction; // else a part's reset
			size_t group;
			Controller controller;
		};
		std::vector<GroupEvent> groupEvents;
		std::map<LaneKey, Controller> chased;
		std::map<LaneKey, Ticks> chasedAt;
		const TrackPitches destinationPitches(project, settings.destination); // a new track maps nothing
		const auto merged = [&](const MidiPart& part)
		{
			return settings.into != 0
				? part.id == settings.into
				: !part.mute && std::find(tracks.begin(), tracks.end(), part.track) != tracks.end();
		};
		// The MIDI effects that play into the merged part, by track (#954, p. 1120): with Include Inserts the inserts,
		// with Include Sends the sends, which play the notes before the modifiers and the inserts with Pre, the notes
		// without the modifiers then in unmodified.
		struct TrackEffects
		{
			std::vector<const EffectSlot*> inserts;
			std::vector<const EffectSlot*> sends;
			bool pre = false;
		};
		std::map<ObjectId, TrackEffects> effects;
		// A send to another instrument track counts where that one is heard, as nothing else plays what it sent.
		std::set<ObjectId> heardChannels;
		if (settings.includeSends)
			for (const ObjectId track : playingTracks(project, settings.midiDeviceOutputs))
				heardChannels.insert(project.trackById.at(track).channel);
		for (const ObjectId track : tracks)
		{
			const Channel& channel = project.channels.at(project.trackById.at(track).channel);
			TrackEffects playing;
			if (settings.includeInserts)
				playing.inserts = playingEffects(channel.midiInserts, true);
			if (settings.includeSends)
				for (const EffectSlot* slot : playingEffects(channel.midiSends, false))
					if (slot->output == 0 || heardChannels.count(slot->output) != 0)
						playing.sends.push_back(slot);
			playing.pre = channel.midiSends.pre;
			if (!playing.inserts.empty() || !playing.sends.empty())
				effects[track] = std::move(playing);
		}
		std::vector<Candidate> unmodified;
		Ticks intoStart = 0; // where the part to write back into starts, with the delay that goes into it
		// The parts with dynamics as their tracks' mappings play them (#737), which the candidates point to. A part
		// that gets its events back keeps its dynamics, as its track goes on mapping them.
		std::map<ObjectId, MidiPart> dynamics;
		for (const auto& [id, partOfId] : project.midiParts)
		{
			if (!merged(partOfId))
				continue;
			if (settings.into == 0)
			{
				MidiPart own = partOfId;
				own.notes = playedNotes(project, partOfId);
				own.pattern = 0; // a pattern event's notes are its own now, with the velocities they are mapped to
				if (std::optional<MidiPart> mapped = playedDynamics(project, own))
					dynamics[id] = std::move(*mapped);
			}
			const auto mapped = dynamics.find(id);
			// for the lambda below, which can't capture a structured binding
			const MidiPart& part = mapped != dynamics.end() ? mapped->second : partOfId;
			const Ticks partFrom = partStart(project, part);
			const Ticks partTo = partEnd(project, part);
			const time::Samples delay = settings.includeDelay
				? delaySamples(project, project.channels.at(project.trackById.at(part.track).channel))
				: 0;
			const Ticks playsFrom = delayedStart(project, part, delay);
			if (settings.into != 0)
				intoStart = playsFrom;
			// As playback plays them (compilePart in rendersnapshot.cpp): through the track's drum map or the chord
			// track, then with the part's transpose and velocity, which the new part doesn't have, its global
			// transpose and with Include Inserts the track's MIDI modifiers; the new part's global transpose then
			// comes off the pitch that plays. Without Include Inserts, the difference of the two global transposes.
			const TrackPitches sourcePitches(project, part.track);
			const ArticulationMap* articulations = articulationMapOf(project, part.track);
			Modifiers modifiers = settings.includeInserts ? trackModifiers(project, part.track) : Modifiers();
			modifiers.velocityShift += part.velocity;
			// Playback resolves directions per part (#175): a reset of each group where a part starts in the range
			// keeps the directions of the parts before it from its notes, if one is in effect there (below).
			if (articulations != nullptr && sampleOf(playsFrom) > settings.start && sampleOf(playsFrom) < settings.end)
				for (size_t group = 0; group < articulations->groups.size(); ++group)
				{
					const auto direction = std::find_if(articulations->articulations.begin(),
						articulations->articulations.end(),
						[group](const Articulation& each)
						{
							return each.type == ArticulationType::Direction && static_cast<size_t>(each.group) == group;
						});
					if (direction != articulations->articulations.end())
					{
						Controller reset;
						reset.position = playsFrom;
						reset.type = ControllerType::Articulation;
						reset.value = 1;
						reset.articulation = direction->name;
						groupEvents.push_back({playsFrom, false, group, reset});
					}
				}
			// The notes as playback plays them with the modifiers given, with their play probability and velocity
			// variance applied as note.apply applies them (reference manual pp. 1171, 1173): a note playback leaves
			// out is left out, and the others get the velocity playback varies them to.
			const std::map<ObjectId, Note> played = playedNotes(project, part);
			const auto collect = [&](const Modifiers& with, std::vector<Candidate>& into)
			{
				const auto added = static_cast<std::ptrdiff_t>(into.size());
				for (const auto& [noteId, note] : played)
				{
					if (partFrom + note.position >= partTo || sourcePitches.silent(note.pitch) ||
						!probabilityPlays(note, part.id))
						continue;
					const uint64_t seed = noteSeed(part.id, noteId);
					Note copy = note;
					copy.velocity = playedVelocity(note, part.id);
					copy.probability = 1.0;
					copy.velocityVariance = 0.0;
					copy.pitch = static_cast<uint8_t>(sourcePitches.played(note.pitch, partFrom + note.position));
					// On the channel it plays on: its drum sound's, else its track's, else its own.
					copy.channel = sourcePitches.channel(
						note.pitch, static_cast<uint8_t>(sourcePitches.trackChannel().value_or(note.channel)));
					// A note moved before its part's start, or the project's, starts there, with its length.
					const Ticks moved = note.position + randomOffset(with, RandomTarget::Position, seed);
					const Ticks at = partFrom + std::max({moved, Ticks{0}, -partFrom});
					if (at >= partTo || !inRange(delayedTicks(project, at, noteDelay(project, at, delay))))
						continue;
					const Ticks length = note.length > 0 ? modifyLength(with, seed, note.length) : 0;
					copy.position = at;
					copy.length = std::min(at + length, partTo) - at;
					if (delay != 0)
						delayNote(project, copy, partFrom, partTo, playsFrom, delay);
					into.push_back(
						{copy, seed, with, &part, partFrom + note.position, note.pitch, note.channel, noteId, at});
				}
				// Notes of one pitch that a negative delay holds at the project's start play in the order of their
				// times.
				if (delay < 0)
					std::stable_sort(into.begin() + added, into.end(),
						[](const Candidate& a, const Candidate& b) { return a.written < b.written; });
			};
			collect(modifiers, candidates);
			const auto playing = effects.find(part.track);
			if (settings.includeInserts && playing != effects.end() && playing->second.pre &&
				!playing->second.sends.empty())
			{
				Modifiers partOnly;
				partOnly.velocityShift = part.velocity;
				collect(partOnly, unmodified);
			}
			const bool insertsPlay = playing != effects.end() && !playing->second.inserts.empty();
			const PressedNotes pressed(played, sourcePitches.trackChannel().has_value());
			const std::map<const Controller*, const Controller*> rampFrom =
				rampSources(part, sourcePitches.trackChannel());
			// The values playback interpolates between a ramp's events, as MIDI file export writes them (reference
			// manual pp. 1181-1182), with the note a poly pressure point presses (#2550): only while a note of its
			// pitch plays. Into the inserts they play as playback sends them, every g_automationInterval frames.
			// So they do written back into a part whose delay goes into its events, where a ramp can't stay one: one of
			// poly pressure, and one that starts before the project's start.
			const auto sentRamp = [&](const Controller& event)
			{
				const auto source = rampFrom.find(&event);
				return insertsPlay ||
					(settings.into != 0 && delay != 0 && event.curve == ControllerCurve::Ramp &&
						source != rampFrom.end() &&
						(event.type == ControllerType::PolyPressure ||
							delayedTicks(project, partFrom + source->second->position, delay) < 0));
			};
			const auto rampPoints = [&](const Controller& event, const Controller& written, Ticks at)
			{
				std::vector<Pressure> points;
				const bool sentPoints = sentRamp(event);
				if (event.curve != ControllerCurve::Ramp || !canCurve(written.type))
					return points;
				// Written back into its part the ramp stays one, but its notes can move the keys of poly pressure.
				if (settings.into != 0 && !sentPoints && written.type != ControllerType::PolyPressure)
					return points;
				const auto source = rampFrom.find(&event);
				if (source == rampFrom.end())
					return points;
				const Controller& from = *source->second;
				// In samples for the inserts, else in ticks.
				const int64_t first = sentPoints ? sampleOf(partFrom + from.position) : partFrom + from.position;
				const int64_t last = sentPoints ? sampleOf(at) : at;
				const int64_t step = sentPoints ? int64_t{g_automationInterval} : g_controllerRampStep;
				const bool pressure = written.type == ControllerType::PolyPressure;
				uint32_t sent = curveMidi1Value(written.type, from.value);
				for (int64_t place = first + step; place < last; place += step)
				{
					const Ticks rampAt = sentPoints ? project.tempo.toTicks(place, project.sampleRate) : place;
					const Ticks plays = delayedTicks(project, rampAt, delay);
					if (!inRange(std::max<Ticks>(plays, 0)))
						continue;
					Controller point = written;
					point.position = plays;
					point.curve = ControllerCurve::Step;
					point.bend = 0.0;
					point.value = rampValue(from.value, written.value,
						static_cast<double>(place - first) / static_cast<double>(last - first), event.bend);
					const uint32_t midi1 = curveMidi1Value(point.type, point.value);
					if (midi1 == sent)
						continue;
					ObjectId noteId = 0;
					if (pressure)
					{
						Controller probe = event;
						probe.position = rampAt - partFrom;
						const Note* note = pressed.find(probe);
						if (note == nullptr)
							continue;
						noteId = note->id;
					}
					sent = midi1;
					points.push_back({std::move(point), &part, noteId, rampAt});
				}
				return points;
			};
			for (const auto& [controllerId, controller] : part.controllers)
			{
				const Ticks at = partFrom + controller.position;
				// A muted event plays nothing; a muted direction is copied muted (#1799).
				if (at >= partTo || (controller.muted && controller.type != ControllerType::Articulation))
					continue;
				Controller copy = controller;
				// Before the project's start, below 0, until startAtZero (below) puts it there.
				copy.position = delayedTicks(project, at, delay);
				const Ticks plays = std::max<Ticks>(copy.position, 0);
				moveOrigin(copy, std::max<Ticks>(plays - playsFrom, 0) - controller.position);
				if (controller.type != ControllerType::Articulation)
					copy.channel = static_cast<uint8_t>(sourcePitches.trackChannel().value_or(controller.channel));
				// As the destination stores it; chased by the channel it played on.
				Controller written = copy;
				written.channel = destinationPitches.storedChannel(copy.channel, controller.channel);
				if (!insertsPlay && sentRamp(controller))
				{
					written.curve = ControllerCurve::Step;
					written.bend = 0.0;
				}
				// Of each group of the track's articulation map, the direction in effect where the range starts, so
				// that the notes play the same sound slot (#175), also without includeChase. Playback resolves
				// directions per part, so only from a part that still plays there.
				int group = -1; // a muted direction (#1684) is none
				if (controller.type == ControllerType::Articulation && !controller.muted && articulations != nullptr &&
					sampleOf(delayedTicks(project, partTo, delay)) > settings.start)
					for (const Articulation& each : articulations->articulations)
						if (each.name == controller.articulation)
							group = each.group;
				if (inRange(plays) && insertsPlay && effectEvent(controller.type).has_value())
				{
					const Note* note =
						controller.type == ControllerType::PolyPressure ? pressed.find(controller) : nullptr;
					intoInserts.push_back({copy, &part, note != nullptr ? note->id : 0, at});
					for (const Pressure& point : rampPoints(controller, copy, at))
						intoInserts.push_back(point);
				}
				else if (inRange(plays) && controller.type == ControllerType::PolyPressure && !insertsPlay)
				{
					const Note* note = pressed.find(controller);
					const ObjectId noteId = note != nullptr ? note->id : 0;
					pressures.push_back({written, &part, noteId, at});
					for (const Pressure& point : rampPoints(controller, written, at))
						pressures.push_back(point);
				}
				else if (inRange(plays))
				{
					controllers.push_back(written);
					// The merged part keeps the ramp's end event, which now ramps from the last point.
					for (const Pressure& point : rampPoints(controller, written, at))
						controllers.push_back(point.controller);
					if (group >= 0)
						groupEvents.push_back({plays, true, static_cast<size_t>(group), written});
				}
				else if (sampleOf(plays) < settings.start &&
					(controller.type == ControllerType::Articulation
							? group >= 0
							: settings.includeChase && hasChannel(controller.type)))
				{
					LaneKey key = laneOf(copy);
					if (group >= 0)
						key = {ControllerType::Articulation, 0, static_cast<uint16_t>(group)};
					else if (controller.type == ControllerType::Program)
						key = {ControllerType::Program, copy.channel, 0};
					const auto previous = chasedAt.find(key);
					if (previous == chasedAt.end() || previous->second <= copy.position)
					{
						chasedAt[key] = copy.position;
						chased[key] = written;
					}
				}
			}
		}

		if (settings.includeDelay)
		{
			startAtZero(
				controllers, [](auto& each) -> auto& { return each; }, [](const Controller&) { return uint64_t{0}; });
			for (std::vector<Pressure>* each : {&pressures, &intoInserts})
				startAtZero(
					*each, [](auto& pressure) -> auto& { return pressure.controller; },
					[](const Pressure& pressure) { return pressure.note; });
		}

		// A part's reset goes in only where a direction of its group is in effect in the merged part, which has the
		// directions of all merged tracks (#1265); before the directions at the same position.
		for (const auto& [key, controller] : chased)
			if (std::get<0>(key) == ControllerType::Articulation)
				groupEvents.push_back({controller.position, true, std::get<2>(key), controller});
		std::stable_sort(groupEvents.begin(), groupEvents.end(), [](const GroupEvent& a, const GroupEvent& b)
			{ return std::tie(a.position, a.direction) < std::tie(b.position, b.direction); });
		std::vector<Controller> resets;
		std::map<size_t, bool> inEffect;
		for (const GroupEvent& event : groupEvents)
		{
			bool& directed = inEffect[event.group];
			if (event.direction)
			{
				directed = event.controller.value == 0;
			}
			else if (directed)
			{
				resets.push_back(event.controller);
				directed = false;
			}
		}

		// The new part's root key and Global Transpose setting and the notes as they play with it (#954): where a
		// source part's global transposition differs from the new part's, the difference goes into the note, so that
		// it keeps the pitch it played with.
		std::vector<const MidiPart*> sources;
		std::vector<std::vector<const Candidate*>> sourceCandidates; // each source's, in the order of sources
		for (const Candidate& candidate : candidates)
		{
			const auto index =
				static_cast<size_t>(std::find(sources.begin(), sources.end(), candidate.source) - sources.begin());
			if (index == sources.size())
			{
				sources.push_back(candidate.source);
				sourceCandidates.emplace_back();
			}
			sourceCandidates[index].push_back(&candidate);
		}
		const GlobalSetting newSetting = sharedSetting(project, sources);
		// Without includeInserts the destination's MIDI modifiers play the merged notes, after the stored pitch and
		// before the part's velocity.
		const Modifiers destinationModifiers = settings.includeInserts || settings.destination == 0
			? Modifiers()
			: trackModifiers(project, settings.destination);
		// Writes a note as a new part with the setting plays it, pitchKept telling whether that has its part's
		// transpose and Global Transpose setting; false where it can't hold the pitch that played.
		// Where each written note landed, by its source part and id: its part's setting, its stored pitch and channel.
		std::map<std::pair<const MidiPart*, ObjectId>, std::tuple<BouncedSetting, uint8_t, uint8_t>> landed;
		const auto write =
			[&](const Candidate& candidate, const BouncedSetting& setting, bool pitchKept, std::vector<Note>& into)
		{
			landed.erase({candidate.source, candidate.id});
			Note copy = candidate.note;
			const MidiPart& source = *candidate.source;
			Modifiers transposed = candidate.modifiers;
			transposed.velocityShift -= setting.velocity;
			int newGlobal = 0;
			if (!pitchKept)
			{
				// What the source part plays the note with, its transpose folded in.
				transposed.transpose += playedAt(project, source, candidate.sourceAt);
				newGlobal = globalAt(project, setting.global, copy.position);
			}
			if (settings.includeInserts)
			{
				// With its global transpose before the modifiers' note ranges, as playback adds it, then less the new
				// part's where it lands.
				if (!modifyNote(transposed, candidate.seed, copy.pitch, copy.velocity))
					return true; // it didn't play
				const int pitch = copy.pitch - newGlobal;
				if (pitch < 0 || pitch > 127)
					return false;
				copy.pitch = static_cast<uint8_t>(pitch);
			}
			else
			{
				// The track's modifiers stay on the track and play after the stored pitch, so nothing lies between the
				// two global transposes: only their difference goes into the note. A pitch beyond 0-127 plays only
				// where the destination's modifiers bring it back.
				transposed.transpose -= newGlobal;
				const int played = copy.pitch + transposed.transpose + newGlobal;
				if (!modifyNote(transposed, candidate.seed, copy.pitch, copy.velocity))
					return !pitchPlays(destinationModifiers, played);
			}
			copy.pitch = static_cast<uint8_t>(
				destinationPitches.stored(copy.pitch, copy.channel, copy.position, candidate.ownPitch));
			copy.channel = destinationPitches.storedChannel(copy.channel, candidate.ownChannel, copy.pitch);
			landed[{candidate.source, candidate.id}] = {setting, copy.pitch, copy.channel};
			into.push_back(copy);
			return true;
		};
		// What a source part's notes can't hold stays on a new part with a setting that holds it, for each part on its
		// own, as bounce does (#1240, #1253). Its velocity: without includeInserts, where the destination's modifiers
		// compress the velocity first. A pitch that plays and that the new part can't hold: with includeInserts, whose
		// note ranges lie between the part's transpose and the new part's global transpose, in an Independent part as
		// it played; without, in a part with its part's transpose and Global Transpose setting.
		std::map<BouncedSetting, std::vector<Note>> made;
		std::map<BouncedSetting, Ticks> firstStart;   // of each new part's earliest source part
		const BouncedSetting plain{0, 0, newSetting}; // of the parts that need none of their own
		const auto isPlain = [&](const BouncedSetting& setting) { return !(setting < plain) && !(plain < setting); };
		std::map<std::pair<int, int>, bool> velocities; // velocityInNote by MIDI 1.0 velocity and part velocity
		for (size_t i = 0; i < sources.size(); ++i)
		{
			const MidiPart* source = sources[i];
			const std::vector<const Candidate*>& own = sourceCandidates[i];
			// As its track's inserts play them, below; the notes no insert plays are written here with everything
			// they have, and only what the sends play is added below.
			const auto playing = effects.find(source->track);
			if (playing != effects.end() && !playing->second.inserts.empty())
				continue;
			const auto inNote = [&](const Candidate* candidate)
			{
				const std::pair<int, int> key{velocityToMidi1(candidate->note.velocity), source->velocity};
				const auto found = velocities.find(key);
				if (found != velocities.end())
					return found->second;
				return velocities[key] = velocityInNote(destinationModifiers, key.first, key.second);
			};
			// With includeInserts the track's modifiers have played the part's velocity into the notes already.
			const bool velocityKept = !settings.includeInserts && source->velocity != 0 &&
				std::any_of(own.begin(), own.end(), [&](const Candidate* candidate) { return !inNote(candidate); });
			BouncedSetting setting{0, velocityKept ? source->velocity : 0, newSetting};
			std::vector<Note> notes;
			const auto writeAll = [&](bool pitchKept)
			{
				return std::all_of(own.begin(), own.end(),
					[&](const Candidate* candidate) { return write(*candidate, setting, pitchKept, notes); });
			};
			if (!writeAll(false))
			{
				notes.clear();
				const bool pitchKept = !settings.includeInserts;
				setting.transpose = pitchKept ? source->transpose : 0;
				setting.global = pitchKept ? GlobalSetting{source->rootKey, source->independent}
										   : GlobalSetting{newSetting.rootKey, true};
				writeAll(pitchKept); // which holds every note
			}
			// A part of its own that no note goes into (all left out, or playing nowhere) isn't made (#1491).
			if (notes.empty() && !isPlain(setting))
				continue;
			std::vector<Note>& into = made[setting];
			into.insert(into.end(), notes.begin(), notes.end());
			const Ticks from = partStart(project, *source);
			const auto first = firstStart.find(setting);
			if (first == firstStart.end() || from < first->second)
				firstStart[setting] = from;
		}
		// The poly pressure in the part of its note, or else moved by the transposition as playback moves it, with the
		// track's modifiers' transpose with Include Inserts, into the first new part.
		std::map<BouncedSetting, std::vector<Controller>> pressing;
		for (Pressure& pressure : pressures)
		{
			Controller& controller = pressure.controller;
			if (pressure.note != 0)
			{
				const auto found = landed.find({pressure.source, pressure.note});
				if (found == landed.end())
					continue; // its note didn't play
				const auto& [setting, pitch, channel] = found->second;
				controller.number = pitch;
				controller.channel = channel;
				pressing[setting].push_back(controller);
				continue;
			}
			const int key = controller.number + playedAt(project, *pressure.source, pressure.sourceAt) -
				globalAt(project, newSetting, controller.position) +
				(settings.includeInserts ? trackModifiers(project, pressure.source->track).transpose : 0);
			if (key < 0 || key > 127)
				continue;
			controller.number = static_cast<uint8_t>(key);
			controllers.push_back(controller);
		}
		// What the effects of the tracks with effects play, which make new notes of their own: the notes as playback
		// plays them into the effects (compilePart and the sequencer), with their play probability and velocity
		// variance drawn, the global transposition in the pitch. Of a track whose notes no insert plays, only what its
		// sends play: its own notes are written above. Where each note plays into the effects, by its source part and
		// id, goes to keys: its pitch and channel, which its poly pressure presses.
		using Keys = std::map<std::pair<const MidiPart*, ObjectId>, std::pair<uint8_t, uint8_t>>;
		const auto play = [&](const Candidate& candidate, std::vector<PlayedNote>& into, Keys* keys)
		{
			const MidiPart& source = *candidate.source;
			if (candidate.note.length <= 0 || !notePlays(candidate.note, source.id))
				return;
			Modifiers with = candidate.modifiers;
			with.transpose += playedAt(project, source, candidate.sourceAt);
			uint8_t pitch = candidate.note.pitch;
			uint16_t velocity = playedVelocity(candidate.note, source.id);
			if (!modifyNote(with, candidate.seed, pitch, velocity))
				return;
			if (keys != nullptr)
				(*keys)[{&source, candidate.id}] = {pitch, candidate.note.channel};
			const Ticks end = candidate.note.position + candidate.note.length;
			PlayedNote played{sampleOf(candidate.note.position), sampleOf(end), candidate.note.channel, pitch, velocity,
				&candidate.note, {}};
			// Its expression as the render snapshot plays it: within the note, and none with the track's bypass.
			if (!project.channels.at(project.trackById.at(source.track).channel).noteExpression.bypass)
				for (ExpressionPoint point : candidate.note.expressions)
				{
					point.position += candidate.note.position;
					if (point.position < end)
						played.expressions.push_back(point);
				}
			into.push_back(std::move(played));
		};
		for (const auto& [track, playing] : effects)
		{
			std::vector<PlayedNote> notes;
			std::vector<PlayedNote> before; // for sends with Pre: without the modifiers
			Ticks from = std::numeric_limits<Ticks>::max();
			Keys keys;
			for (const Candidate& candidate : candidates)
				if (candidate.source->track == track)
				{
					play(candidate, notes, &keys);
					from = std::min(from, partStart(project, *candidate.source));
				}
			for (const Candidate& candidate : unmodified)
				if (candidate.source->track == track)
					play(candidate, before, nullptr);
			// The controllers as the sequencer sends them: poly pressure on the key its note plays, or without a note
			// moved by the transposition and the track's modifiers, as compilePart moves it.
			std::vector<Timed> controllersIn;
			for (const Pressure& each : intoInserts)
			{
				if (each.source->track != track)
					continue;
				Controller controller = each.controller;
				if (controller.type == ControllerType::PolyPressure && each.note != 0)
				{
					const auto key = keys.find({each.source, each.note});
					if (key == keys.end())
						continue; // its note didn't play
					std::tie(controller.number, controller.channel) = key->second;
				}
				else if (controller.type == ControllerType::PolyPressure)
				{
					const int key = controller.number + playedAt(project, *each.source, each.sourceAt) +
						trackModifiers(project, track).transpose;
					if (key < 0 || key > 127)
						continue;
					controller.number = static_cast<uint8_t>(key);
				}
				const std::optional<graph::ProcessEvent::Type> type = effectEvent(controller.type);
				if (!type.has_value())
					continue;
				graph::ProcessEvent event;
				event.type = *type;
				event.channel = controller.channel;
				event.key = keyed(controller.type) ? static_cast<uint8_t>(controller.number) : 0;
				event.value = controller.value;
				controllersIn.push_back({sampleOf(controller.position), event});
			}
			std::vector<PlayedNote> out;
			std::vector<Timed> controllersOut;
			if (!playing.inserts.empty())
				out = runEffects(project, playing.inserts, notes, settings.end, controllersIn, controllersOut);
			// Each send on what the inserts played, not on another send's notes; without Include Inserts nothing
			// changed the notes before the sends.
			std::vector<PlayedNote> sent = playing.inserts.empty() ? notes : out;
			if (playing.pre)
				sent = settings.includeInserts ? before : notes;
			const std::vector<Timed> sentControllers = playing.pre ? std::vector<Timed>{} : controllersOut;
			for (const EffectSlot* slot : playing.sends)
			{
				std::vector<Timed> moreControllers;
				const std::vector<PlayedNote> more = runEffects(
					project, {slot}, sent, settings.end, sentControllers, moreControllers, slot->output == 0);
				out.insert(out.end(), more.begin(), more.end());
				controllersOut.insert(controllersOut.end(), moreControllers.begin(), moreControllers.end());
			}
			// Where a sample is in ticks: written back into its part not before the part's start, which can lie up to
			// half a sample after the sample that plays it.
			const Ticks earliest = settings.into != 0 ? intoStart : 0;
			const auto ticksOf = [&](time::Samples sample)
			{ return std::max(project.tempo.toTicks(sample, project.sampleRate), earliest); };
			// What starts in the range, with the new part's global transpose taken off, else on an Independent part.
			std::vector<Note> written;
			bool fits = true;
			for (const PlayedNote& each : out)
				if (each.start >= settings.start && each.start < settings.end)
				{
					Note note;
					note.position = ticksOf(each.start);
					note.length = project.tempo.toTicks(each.end, project.sampleRate) - note.position;
					note.pitch = each.pitch;
					note.velocity = each.velocity;
					note.channel = each.channel;
					if (each.from != nullptr)
					{
						note.articulations = each.from->articulations;
						note.mutedArticulations = each.from->mutedArticulations;
					}
					for (ExpressionPoint point : each.expressions)
					{
						point.position = std::max(point.position, note.position) - note.position;
						note.expressions.push_back(point);
					}
					const int pitch = note.pitch - globalAt(project, newSetting, note.position);
					fits = fits && pitch >= 0 && pitch <= 127;
					written.push_back(note);
				}
			const BouncedSetting setting{0, 0, fits ? newSetting : GlobalSetting{newSetting.rootKey, true}};
			for (Note& note : written)
			{
				const int pitch = note.pitch - globalAt(project, setting.global, note.position);
				note.pitch = static_cast<uint8_t>(destinationPitches.stored(pitch, note.channel, note.position, pitch));
				note.channel = destinationPitches.storedChannel(note.channel, note.channel, note.pitch);
			}
			// The controllers the effects played in the range, poly pressure in the part of the notes and stored as
			// they are.
			for (const Timed& each : controllersOut)
			{
				const std::optional<ControllerType> type = effectController(each.event.type);
				if (!type.has_value() || each.at < settings.start || each.at >= settings.end)
					continue;
				Controller controller;
				controller.position = ticksOf(each.at);
				controller.type = *type;
				controller.number = keyed(controller.type) ? each.event.key : 0;
				controller.value = each.event.value;
				controller.channel = each.event.channel;
				if (controller.type != ControllerType::PolyPressure)
				{
					controller.channel = destinationPitches.storedChannel(controller.channel, controller.channel);
					controllers.push_back(controller);
					continue;
				}
				const int pitch = controller.number - globalAt(project, setting.global, controller.position);
				if (pitch < 0 || pitch > 127)
					continue;
				controller.number = static_cast<uint8_t>(
					destinationPitches.stored(pitch, controller.channel, controller.position, pitch));
				controller.channel =
					destinationPitches.storedChannel(controller.channel, controller.channel, controller.number);
				pressing[setting].push_back(controller);
			}
			if (written.empty() && pressing.count(setting) == 0)
				continue;
			std::vector<Note>& into = made[setting];
			into.insert(into.end(), written.begin(), written.end());
			const auto first = firstStart.find(setting);
			if (first == firstStart.end() || from < first->second)
				firstStart[setting] = from;
		}

		// The new part with the setting of the parts that need none of their own first, the others in the order of
		// their earliest source parts, as bounce orders its parts; where nothing is merged, the first is there without
		// notes.
		if (made.empty())
			made[plain];
		std::vector<std::pair<BouncedSetting, std::vector<Note>>> groups(made.begin(), made.end());
		const auto order = [&](const BouncedSetting& setting)
		{ return std::make_pair(!isPlain(setting), isPlain(setting) ? Ticks{0} : firstStart.at(setting)); };
		std::stable_sort(groups.begin(), groups.end(),
			[&](const auto& a, const auto& b) { return order(a.first) < order(b.first); });

		PartChanges changes;
		if (settings.into != 0)
		{
			// One source part, so one new part, whose events replace the source's. What doesn't play and so isn't in
			// it stays: events beyond the part's end, muted ones, and the notes of the drum map's muted sounds, with
			// the poly pressure that presses them.
			MidiPart& part = project.midiParts.at(settings.into);
			const MidiPart before = part;
			const std::map<ObjectId, Note> played = playedNotes(project, before);
			const TrackPitches pitches(project, part.track);
			const Ticks length = lengthInTicks(project, part);
			const bool insertsPlay = effects.count(part.track) != 0;
			auto& [setting, notes] = groups.front();
			for (const auto& [pressedSetting, pressed] : pressing)
				controllers.insert(controllers.end(), pressed.begin(), pressed.end());
			// With the delay in its events, the part moves along with them.
			const time::Samples delay = settings.includeDelay
				? delaySamples(project, project.channels.at(project.trackById.at(part.track).channel))
				: 0;
			const Ticks writtenFrom = partStart(project, part);
			if (delay != 0)
				movePartWithDelay(project, part, intoStart, delay, notes, controllers);
			const Ticks from = partStart(project, part);
			// What doesn't play moves like the rest, a note with its length in time, or stays as far beyond the
			// part's end.
			const Ticks longer = lengthInTicks(project, part) - length;
			const auto stay = [&](auto event)
			{
				if (event.position >= length)
					moveWithOrigin(event, longer);
				else if (delay != 0)
					moveWithOrigin(event,
						std::max(delayedTicks(project, writtenFrom + event.position, delay) - from, Ticks{0}) -
							event.position);
				return event;
			};
			part.shared = 0;
			part.notes.clear();
			part.controllers.clear();
			if (part.pattern != 0)
				part.hiddenNotes.clear(); // as its own notes, which the pattern played instead of
			part.pattern = 0;
			part.patternOffset = 0;
			part.transpose = 0;
			part.velocity = 0;
			part.rootKey = setting.global.rootKey;
			part.independent = setting.global.independent;
			// The notes keep their ids until renumber, which gives all events new ones and the controllers that
			// quantizing moved along with a note that note's. A pattern's notes and what the inserts play have none.
			const auto add = [&](Note note)
			{
				if (before.pattern != 0 || note.id == 0)
					note.id = project.newId();
				part.notes[note.id] = std::move(note);
			};
			std::map<ObjectId, ObjectId>
				inOrder; // new ids that keep the order of the notes held at the project's start
			for (Note& note : notes)
			{
				note.position = std::max<Ticks>(note.position - from, 0);
				if (delay < 0 && note.id != 0)
					note.id = inOrder[note.id] = project.newId();
				add(std::move(note));
			}
			const auto stayNote = [&](Note note)
			{
				if (note.position >= length || delay == 0)
					return stay(note);
				note.position += writtenFrom;
				delayNote(project, note, writtenFrom, writtenFrom + length, from, delay);
				note.position = std::max<Ticks>(note.position - from, 0);
				return note;
			};
			const auto stays = [&](const Note& note)
			{ return note.position >= length || (insertsPlay && note.mute) || pitches.silent(note.pitch); };
			for (const auto& [noteId, note] : played)
				if (stays(note))
					add(stayNote(note));
			const PressedNotes pressedBefore(played, pitches.trackChannel().has_value());
			const auto pressesOne = [&](const Controller& controller)
			{
				const Note* note =
					controller.type == ControllerType::PolyPressure ? pressedBefore.find(controller) : nullptr;
				return note != nullptr && stays(*note);
			};
			for (Controller& controller : controllers)
			{
				controller.id = project.newId();
				controller.position = std::max<Ticks>(controller.position - from, 0);
				followNote(controller, inOrder);
				part.controllers[controller.id] = controller;
			}
			for (auto [controllerId, controller] : before.controllers)
				if (controller.position >= length ||
					(controller.muted && controller.type != ControllerType::Articulation) || pressesOne(controller))
				{
					controller = stay(controller);
					controller.id = project.newId();
					part.controllers[controller.id] = controller;
				}
			renumber(project, part);
			changes.changedParts.push_back(part.id);
			return changes;
		}
		ObjectId destination = settings.destination;
		if (destination == 0)
		{
			const ObjectId instrument = tracks.empty() ? 0 : instrumentOf(project, tracks.front());
			destination = addMidiTrack(
				project, defaultMidiTrackName(project), 0, project.tracks.size(), instrument, time::TimeBase::Musical);
			changes.tracks.push_back(destination);
			// The articulation map of the first track that has one, so that the directions select its slots.
			for (const ObjectId track : tracks)
				if (const ArticulationMap* map = articulationMapOf(project, track); map != nullptr)
				{
					project.trackById.at(destination).articulationMap = map->id;
					break;
				}
		}
		else if (settings.eraseDestination)
		{
			for (auto it = project.midiParts.begin(); it != project.midiParts.end();)
			{
				MidiPart& part = it->second;
				const Ticks partFrom = partStart(project, part);
				if (part.track != destination)
				{
					++it;
					continue;
				}
				if (sampleOf(partFrom) >= settings.start && sampleOf(partEnd(project, part)) <= settings.end)
				{
					changes.removedParts.push_back(part.id);
					it = project.midiParts.erase(it);
					continue;
				}
				const bool erases = std::any_of(part.notes.begin(), part.notes.end(),
										[&](const auto& note) { return inRange(partFrom + note.second.position); }) ||
					std::any_of(part.controllers.begin(), part.controllers.end(),
						[&](const auto& controller) { return inRange(partFrom + controller.second.position); });
				if (erases)
				{
					// The part's shared copies lie elsewhere: syncSharedParts would erase the events from them too.
					detach(project, part);
					for (auto note = part.notes.begin(); note != part.notes.end();)
						note = inRange(partFrom + note->second.position) ? part.notes.erase(note) : std::next(note);
					eraseControllers(
						part, [&](const Controller& controller) { return inRange(partFrom + controller.position); });
					changes.changedParts.push_back(part.id);
				}
				++it;
			}
		}

		for (const auto& [setting, notes] : groups)
			for (const Note& note : notes)
				start = std::min(start, note.position);
		for (const Controller& controller : controllers)
			start = std::min(start, controller.position);
		for (const auto& [setting, pressed] : pressing)
			for (const Controller& controller : pressed)
				start = std::min(start, controller.position);
		// Before the directions at the same positions, which come after them (soundSlots goes by id there).
		controllers.insert(controllers.begin(), resets.begin(), resets.end());
		for (auto& [key, controller] : chased)
		{
			controller.position = start;
			controllers.insert(controllers.begin(), controller);
		}
		// The first new part on the first lane, with the other controllers; the others on new lanes below the
		// destination's.
		int lane = 1;
		for (const auto& [id, other] : project.midiParts)
			if (other.track == destination)
				lane = std::max(lane, other.lane + 1);
		for (size_t i = 0; i < groups.size(); ++i)
		{
			auto& [setting, notes] = groups[i];
			MidiPart part;
			part.id = project.newId();
			part.track = destination;
			part.name = settings.name.empty() ? project.trackById.at(destination).name : settings.name;
			part.lane = i == 0 ? 0 : lane++;
			part.transpose = setting.transpose;
			part.velocity = setting.velocity;
			part.rootKey = setting.global.rootKey;
			part.independent = setting.global.independent;
			place(project, part, start, end);
			for (Note& note : notes)
			{
				note.id = project.newId();
				note.position -= start;
				part.notes[note.id] = note;
			}
			// Every new part gets the articulation events, which playback reads per part and never sends, and the poly
			// pressure of its notes.
			std::vector<Controller> own;
			std::copy_if(controllers.begin(), controllers.end(), std::back_inserter(own),
				[i](const Controller& controller)
				{ return i == 0 || controller.type == ControllerType::Articulation; });
			if (const auto pressed = pressing.find(setting); pressed != pressing.end())
				own.insert(own.end(), pressed->second.begin(), pressed->second.end());
			for (Controller& controller : own)
			{
				controller.id = project.newId();
				controller.position -= start;
				part.controllers[controller.id] = controller;
			}
			changes.addedParts.push_back(part.id);
			project.midiParts[part.id] = std::move(part);
		}
		return changes;
	}

	PartChanges freezeModifiers(Project& project, ObjectId track)
	{
		PartChanges changes;
		Channel& channel = project.channels.at(project.trackById.at(track).channel);
		// A layer's delay stays: the notes it plays are in the parts of its layered instrument's source.
		const bool isLayer = std::any_of(project.layered.begin(), project.layered.end(),
			[track](const LayeredInstrument& layered)
			{
				return std::any_of(layered.layers.begin(), layered.layers.end(),
					[track](const InstrumentLayer& layer) { return layer.track == track; });
			});
		const time::Samples delay = isLayer ? 0 : delaySamples(project, channel);
		Modifiers frozen = trackModifiers(project, track);
		frozen.applyTuning = false; // Hermode tuning's switches aren't frozen with the modifiers (p. 1104)
		frozen.useForAnalysis = false;
		const bool inserts = !playingEffects(channel.midiInserts, true).empty();
		MidiPart* first = nullptr;
		std::vector<ObjectId> parts;
		for (auto& [id, part] : project.midiParts)
		{
			if (part.track != track)
				continue;
			parts.push_back(id);
			if (!part.mute && (first == nullptr || partStart(project, part) < partStart(project, *first)))
				first = &part;
		}
		for (const ObjectId id : parts)
		{
			const MidiPart& part = project.midiParts.at(id);
			const std::map<ObjectId, Note> played = playedNotes(project, part);
			if (!inserts && frozen == Modifiers() && part.transpose == 0 && part.velocity == 0 && delay == 0 &&
				std::none_of(played.begin(), played.end(), [](const auto& note)
					{ return note.second.probability < 1.0 || note.second.velocityVariance > 0.0; }))
				continue;
			MergeSettings settings;
			settings.start = project.tempo.toSamples(partStart(project, part), project.sampleRate);
			settings.end = project.tempo.toSamples(partEnd(project, part), project.sampleRate);
			// Notes that a negative delay holds at the project's start play for up to the part's length.
			const time::Samples held = settings.start + delay < 0 ? settings.end - settings.start : 0;
			settings.start = std::max<time::Samples>(settings.start + delay, 0);
			settings.end = std::max(settings.end + delay, held) + 1;
			settings.tracks = {track};
			settings.destination = track;
			settings.includeInserts = true;
			settings.includeDelay = delay != 0;
			settings.into = id;
			merge(project, settings);
			changes.changedParts.push_back(id);
		}
		if (!channel.modifiers.bypass)
		{
			const bool applyTuning = channel.modifiers.applyTuning;
			const bool useForAnalysis = channel.modifiers.useForAnalysis;
			channel.modifiers = Modifiers();
			channel.modifiers.applyTuning = applyTuning;
			channel.modifiers.useForAnalysis = useForAnalysis;
		}
		if (!isLayer)
			channel.delay = 0.0;
		if (inserts)
			for (size_t slot = channel.midiInserts.divider; slot < channel.midiInserts.slots.size(); ++slot)
				if (!channel.midiInserts.slots[slot].effect.empty())
					channel.midiInserts.slots[slot].on = false;
		if (first != nullptr && channel.program)
		{
			Controller program;
			program.type = ControllerType::Program;
			program.number = static_cast<uint16_t>(*channel.program);
			program.value = channel.bank ? static_cast<uint32_t>(*channel.bank) : g_noBank;
			program.channel = static_cast<uint8_t>(channel.midiChannel.value_or(0));
			// One that the part plays at its start on the same channel comes after the track's and wins. In samples, as
			// what the inserts played lies on one, which can be a little after the part's start.
			const Ticks from = partStart(project, *first);
			const auto sampleOf = [&project](Ticks tick) { return project.tempo.toSamples(tick, project.sampleRate); };
			if (std::none_of(first->controllers.begin(), first->controllers.end(),
					[&](const auto& each)
					{
						const Controller& other = each.second;
						return other.type == ControllerType::Program && !other.muted &&
							sampleOf(from + other.position) == sampleOf(from) &&
							channel.midiChannel.value_or(other.channel) == program.channel;
					}))
			{
				detach(project, *first);
				program.id = project.newId();
				first->controllers[program.id] = program;
				addUnique(changes.changedParts, first->id);
			}
			channel.program.reset();
			channel.bank.reset();
		}
		return changes;
	}

	PartChanges dissolve(
		Project& project, const std::vector<ObjectId>& parts, DissolveBy by, bool optimize, DissolveTo to)
	{
		PartChanges changes;
		// The key of each event: its channel or pitch, or -1 for events that belong to neither.
		const auto noteKey = [by](const Note& note) { return by == DissolveBy::Channel ? note.channel : note.pitch; };
		const auto controllerKey = [by](const Controller& controller) -> int
		{
			if (by == DissolveBy::Channel)
				return hasChannel(controller.type) ? controller.channel : -1;
			return controller.type == ControllerType::PolyPressure ? controller.number : -1;
		};
		const auto suffixOf = [by](int key)
		{ return by == DissolveBy::Channel ? "Ch " + std::to_string(key + 1) : pitchName(key); };
		std::map<ObjectId, ObjectId> newIds; // the notes' new ids, by the old ones

		// The parts of each track, in the order of the track list.
		std::map<ObjectId, std::vector<ObjectId>> byTrack;
		for (const ObjectId id : parts)
			byTrack[project.midiParts.at(id).track].push_back(id);
		for (const ObjectId trackId : project.trackOrder())
		{
			const auto found = byTrack.find(trackId);
			if (found == byTrack.end())
				continue;
			std::set<int> keys;
			for (const ObjectId id : found->second)
			{
				const MidiPart& part = project.midiParts.at(id);
				for (const auto& [noteId, note] : playedNotes(project, part))
					keys.insert(noteKey(note));
				for (const auto& [controllerId, controller] : part.controllers)
					if (controllerKey(controller) >= 0)
						keys.insert(controllerKey(controller));
			}
			if (keys.empty())
				continue;

			// A track per key after the source track, or a lane per key below the lanes of its parts.
			const Track source = project.trackById.at(trackId);
			std::map<int, ObjectId> trackFor;
			std::map<int, int> laneFor;
			if (to == DissolveTo::Tracks)
			{
				const ObjectId instrument = instrumentOf(project, trackId);
				const std::optional<int> trackChannel = trackMidiChannel(project, trackId);
				const std::vector<ObjectId>& siblings =
					source.parent == 0 ? project.tracks : project.trackById.at(source.parent).children;
				auto index =
					static_cast<size_t>(std::find(siblings.begin(), siblings.end(), trackId) - siblings.begin());
				for (const int key : keys)
				{
					trackFor[key] = addMidiTrack(project, source.name + " " + suffixOf(key), source.parent, ++index,
						instrument, source.timeBase);
					// The track's MIDI modifiers, so that the new parts play as the part did; by channel each new
					// track set to the channel it holds (reference manual p. 1122), which it plays on also where the
					// track played every channel on its own, by pitch to the track's.
					Channel& added = project.channels.at(project.trackById.at(trackFor[key]).channel);
					added.modifiers = project.channels.at(source.channel).modifiers;
					added.midiChannel = by == DissolveBy::Channel ? std::optional<int>(key) : trackChannel;
					changes.tracks.push_back(trackFor[key]);
				}
			}
			else
			{
				int lane = 0;
				for (const auto& [id, part] : project.midiParts)
					if (part.track == trackId)
						lane = std::max(lane, part.lane + 1);
				for (const int key : keys)
				{
					trackFor[key] = trackId;
					laneFor[key] = lane++;
				}
			}

			for (const ObjectId id : found->second)
			{
				MidiPart& original = project.midiParts.at(id);
				std::map<int, MidiPart> pieces;
				std::vector<Controller> keyless;
				std::map<ObjectId, ObjectId> partIds; // new ids of this part alone: shared copies have the same ids
				for (const auto& [noteId, note] : playedNotes(project, original))
				{
					Note copy = note;
					copy.id = partIds[noteId] = project.newId();
					pieces[noteKey(note)].notes[copy.id] = copy;
				}
				for (const auto& [controllerId, controller] : original.controllers)
				{
					Controller copy = controller;
					copy.id = project.newId();
					followNote(copy, partIds);
					const int key = controllerKey(controller);
					if (key < 0)
						keyless.push_back(copy);
					else
						pieces[key].controllers[copy.id] = copy;
				}
				newIds.insert(partIds.begin(), partIds.end());
				if (pieces.empty())
					continue;
				for (const Controller& controller : keyless)
					pieces.begin()->second.controllers[controller.id] = controller;
				const Ticks originalStart = partStart(project, original);
				const Ticks originalEnd = partEnd(project, original);
				for (auto& [key, piece] : pieces)
				{
					piece.id = project.newId();
					piece.track = trackFor.at(key);
					piece.mute = original.mute;
					piece.transpose = original.transpose;
					piece.velocity = original.velocity;
					piece.rootKey = original.rootKey;
					piece.independent = original.independent;
					piece.color = original.color;
					Ticks pieceStart = originalStart;
					Ticks pieceEnd = originalEnd;
					if (to == DissolveTo::Lanes)
					{
						piece.name = original.name + " " + suffixOf(key);
						piece.lane = laneFor.at(key);
					}
					else
					{
						piece.name = project.trackById.at(piece.track).name;
					}
					if (optimize && to == DissolveTo::Tracks)
					{
						// The bars from the first event's to the last one's end, within the part.
						Ticks first = originalEnd;
						Ticks last = originalStart;
						for (const auto& [noteId, note] : piece.notes)
						{
							first = std::min(first, originalStart + note.position);
							last = std::max(last, std::min(originalStart + noteEnd(note), originalEnd));
						}
						for (const auto& [controllerId, controller] : piece.controllers)
						{
							first = std::min(first, originalStart + controller.position);
							last = std::max(last, originalStart + controller.position + 1);
						}
						const time::SignatureMap& bars = project.signatures;
						pieceStart = std::max(originalStart, bars.barStart(bars.toBarsBeats(first).bar));
						const int64_t lastBar = bars.toBarsBeats(std::max(first, last - 1)).bar;
						pieceEnd = std::min(originalEnd, bars.barStart(lastBar + 1));
					}
					place(project, piece, pieceStart, pieceEnd);
					const Ticks shift = partStart(project, piece) - originalStart;
					for (auto& [noteId, note] : piece.notes)
						moveWithOrigin(note, -shift);
					for (auto& [controllerId, controller] : piece.controllers)
						moveWithOrigin(controller, -shift);
					changes.addedParts.push_back(piece.id);
					project.midiParts[piece.id] = std::move(piece);
				}
				if (!original.mute)
				{
					original.mute = true;
					changes.changedParts.push_back(id);
				}
			}
		}
		// Those moved with a note that a split had put into another part.
		for (const ObjectId id : changes.addedParts)
			for (auto& [controllerId, controller] : project.midiParts.at(id).controllers)
				followNote(controller, newIds);
		return changes;
	}

	PartChanges bounce(Project& project, const std::vector<ObjectId>& parts)
	{
		PartChanges changes;
		std::vector<ObjectId> playing;
		for (const ObjectId id : parts)
		{
			addUnique(changes.removedParts, id);
			if (!project.midiParts.at(id).mute)
				playing.push_back(id);
		}
		std::vector<MidiPart> combined;
		std::map<ObjectId, ObjectId> newIds; // the notes' new ids, by the old ones
		if (!playing.empty())
		{
			const ObjectId track = project.midiParts.at(playing.front()).track;
			const TrackPitches pitches(project, track);
			const Modifiers modifiers = trackModifiers(project, track);
			// The new part has the root key and Global Transpose setting the parts share, or else the project root
			// key and follow, as merge takes it (#954); for each part, the difference in global transpose goes into
			// the notes with its transpose.
			// Only the parts with notes count, as merge asks the parts its notes come from.
			std::vector<const MidiPart*> sources;
			for (const ObjectId id : playing)
			{
				const MidiPart& part = project.midiParts.at(id);
				const Ticks length = partEnd(project, part) - partStart(project, part);
				const std::map<ObjectId, Note> notes = playedNotes(project, part);
				if (std::any_of(notes.begin(), notes.end(),
						[length](const auto& each) { return each.second.position < length; }))
					sources.push_back(&part);
			}
			if (sources.empty())
				for (const ObjectId id : playing)
					sources.push_back(&project.midiParts.at(id));
			const GlobalSetting shared = sharedSetting(project, sources);
			// A drum map or the chord track maps a note before its part's transpose, and the track's MIDI modifiers
			// add to it before checking the range and compress the velocity before the part's velocity, which the
			// notes can't always hold: then the part keeps them, in a new part for each setting.
			const auto pitchesHold = [&](const MidiPart& part, const GlobalSetting& against)
			{
				const Ticks from = partStart(project, part);
				const Ticks length = partEnd(project, part) - from;
				const std::map<ObjectId, Note> notes = playedNotes(project, part);
				return std::all_of(notes.begin(), notes.end(),
					[&](const auto& each)
					{
						const Note& note = each.second;
						const Ticks at = from + note.position;
						const int global = globalAt(project, against, at);
						const auto plays = [&](int target) { return pitchPlays(modifiers, target + global); };
						return note.position >= length ||
							pitches.transposesInNote(note, semitonesAgainst(project, part, against, at), at, plays);
					});
			};
			std::map<std::pair<int, int>, bool> velocities; // by MIDI 1.0 velocity and part velocity
			const auto velocitiesHold = [&](const MidiPart& part)
			{
				const Ticks length = partEnd(project, part) - partStart(project, part);
				const std::map<ObjectId, Note> notes = playedNotes(project, part);
				return part.velocity == 0 ||
					std::all_of(notes.begin(), notes.end(),
						[&](const auto& each)
						{
							const Note& note = each.second;
							if (note.position >= length || pitches.silent(note.pitch))
								return true;
							// Playback varies a note's velocity before adding the part's.
							if (note.velocityVariance != 0.0)
								return false;
							const std::pair<int, int> key{velocityToMidi1(note.velocity), part.velocity};
							const auto found = velocities.find(key);
							if (found != velocities.end())
								return found->second;
							return velocities[key] = velocityInNote(modifiers, key.first, key.second);
						});
			};
			std::map<BouncedSetting, std::vector<Bounced>> groups;
			for (const ObjectId id : playing)
			{
				const MidiPart& part = project.midiParts.at(id);
				const GlobalSetting own{part.rootKey, part.independent};
				// Against the shared global setting, else its own with only its transpose in the notes, else none of
				// them.
				Bounced bounced{id, true, shared, velocitiesHold(part)};
				if (!pitchesHold(part, shared))
				{
					bounced.against = own;
					bounced.pitchInNotes = !(own == shared) && pitchesHold(part, own);
				}
				BouncedSetting setting{bounced.pitchInNotes ? 0 : part.transpose, 0, bounced.against};
				if (!bounced.velocityInNotes)
					setting.velocity = part.velocity;
				groups[setting].push_back(bounced);
			}
			// In the order of their first parts, each on the lowest lane of its parts on which neither an earlier one
			// nor a part of the track that stays overlaps it.
			std::vector<std::pair<BouncedSetting, std::vector<Bounced>>> ordered(groups.begin(), groups.end());
			const auto firstStart = [&](const std::vector<Bounced>& group)
			{
				Ticks earliest = std::numeric_limits<Ticks>::max();
				for (const Bounced& bounced : group)
					earliest = std::min(earliest, partStart(project, project.midiParts.at(bounced.id)));
				return earliest;
			};
			std::stable_sort(ordered.begin(), ordered.end(),
				[&](const auto& a, const auto& b) { return firstStart(a.second) < firstStart(b.second); });
			for (const auto& [setting, group] : ordered)
			{
				MidiPart part = combine(project, group, setting, pitches, newIds);
				const Ticks from = partStart(project, part);
				const Ticks to = partEnd(project, part);
				const auto overlaps = [&](const MidiPart& other, int lane)
				{ return other.lane == lane && partStart(project, other) < to && from < partEnd(project, other); };
				const auto taken = [&](int lane)
				{
					const auto stays = [&](const auto& each)
					{
						return each.second.track == track &&
							std::find(changes.removedParts.begin(), changes.removedParts.end(), each.first) ==
							changes.removedParts.end() &&
							overlaps(each.second, lane);
					};
					return std::any_of(combined.begin(), combined.end(),
							   [&](const MidiPart& other) { return overlaps(other, lane); }) ||
						std::any_of(project.midiParts.begin(), project.midiParts.end(), stays);
				};
				while (taken(part.lane))
					++part.lane;
				combined.push_back(std::move(part));
			}
		}
		for (const ObjectId id : changes.removedParts)
			project.midiParts.erase(id);
		for (MidiPart& part : combined)
		{
			// Those moved with a note that a split had put into another part.
			for (auto& [id, controller] : part.controllers)
				followNote(controller, newIds);
			changes.addedParts.push_back(part.id);
			project.midiParts[part.id] = std::move(part);
		}
		return changes;
	}

	AutomationChanges extractAutomation(Project& project, const std::vector<ObjectId>& parts)
	{
		AutomationChanges changes;
		std::set<ObjectId> placed; // the points this run adds
		for (const ObjectId id : parts)
		{
			MidiPart& part = project.midiParts.at(id);
			if (part.mute)
				continue;
			const Track& track = project.trackById.at(part.track);
			const Ticks from = partStart(project, part);
			const Ticks to = partEnd(project, part);
			// The events that move, by channel and controller number. A muted one plays nothing, so it stays.
			std::map<std::pair<uint8_t, uint8_t>, std::vector<const Controller*>> lanes;
			std::set<ObjectId> moved;
			for (const auto& [controllerId, controller] : part.controllers)
				if (controller.type == ControllerType::Control && !controller.muted &&
					isContinuousController(controller.number) && controller.position < to - from)
				{
					lanes[{controller.channel, static_cast<uint8_t>(controller.number)}].push_back(&controller);
					moved.insert(controllerId);
				}
			if (lanes.empty())
				continue;
			// The part's range in the time base of the track's automation.
			const int64_t rangeStart = trackPosition(project, track, from).value;
			const int64_t rangeEnd = trackPosition(project, track, to).value;
			for (auto& [key, events] : lanes)
			{
				std::sort(events.begin(), events.end(), comesBefore);
				AutomationTarget target;
				target.type = AutomationTargetType::Controller;
				target.channel = key.first;
				target.number = key.second;
				AutomationLane* lane = nullptr;
				for (auto& [laneId, each] : project.automation)
					if (each.track == part.track && each.target == target)
						lane = &each;
				if (lane == nullptr)
				{
					AutomationLane added;
					added.id = project.newId();
					added.track = part.track;
					added.target = target;
					changes.addedLanes.push_back(added.id);
					lane = &(project.automation[added.id] = std::move(added));
				}
				else
				{
					// Points an earlier part of this run added stay, so overlapping parts keep each other's.
					for (auto point = lane->points.begin(); point != lane->points.end();)
					{
						const int64_t at = point->second.position.value;
						const bool before = placed.count(point->first) == 0;
						point =
							before && at >= rangeStart && at < rangeEnd ? lane->points.erase(point) : std::next(point);
					}
					lane->read = true; // what was moved has to play
					addUnique(changes.changedLanes, lane->id);
				}
				for (const Controller* event : events)
				{
					AutomationPoint point;
					point.id = project.newId();
					point.position = trackPosition(project, track, from + event->position);
					point.value =
						static_cast<double>(event->value) / static_cast<double>(std::numeric_limits<uint32_t>::max());
					point.shape = AutomationShape::Step;
					placed.insert(point.id);
					lane->points[point.id] = point;
				}
			}
			eraseControllers(part, [&moved](const Controller& controller) { return moved.count(controller.id) != 0; });
			// Points play at this part's place only, so a shared copy leaves its copies, which keep their controllers:
			// syncSharedParts would give them this part's.
			detach(project, part);
			changes.changedParts.push_back(id);
		}
		// A lane added for one part and changed for a later one was added.
		for (const ObjectId id : changes.addedLanes)
			changes.changedLanes.erase(
				std::remove(changes.changedLanes.begin(), changes.changedLanes.end(), id), changes.changedLanes.end());
		return changes;
	}
}
