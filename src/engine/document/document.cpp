// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/document/document.h"

#include "engine/document/offlineprocessing.h"
#include "engine/midi/drummaps.h"
#include "engine/processors/builtin.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>

namespace gnubase::engine
{
	bool Project::inEditGroup(ObjectId track) const
	{
		for (ObjectId id = track; id != 0; id = trackById.at(id).parent)
			if (trackById.at(id).groupEditing)
				return true;
		return false;
	}

	ObjectId Project::newId()
	{
		if (nextId >= static_cast<ObjectId>(std::numeric_limits<int64_t>::max()))
			throw std::overflow_error("project object ids exceed Lua's integer range");
		return nextId++;
	}

	namespace
	{
		void appendTracks(const Project& project, const std::vector<ObjectId>& tracks, std::vector<ObjectId>& order)
		{
			for (const ObjectId id : tracks)
			{
				order.push_back(id);
				appendTracks(project, project.trackById.at(id).children, order);
			}
		}

		// Whether a link group links a key (reference manual p. 458).
		bool links(const LinkGroup& group, const std::string& key)
		{
			if (key == "volume")
				return group.volume;
			if (key == "pan")
				return group.pan;
			if (key == "monitor" || key == "recordEnable")
				return group.record;
			if (key == "eq")
				return group.eq;
			if (key == "strip")
				return group.dynamics;
			if (key == "sends")
				return group.sends;
			if (key == "inserts")
				return group.inserts;
			if (key == "automation")
				return group.automation;
			if (key == "routing")
				return group.routing;
			if (key == "selection")
				return group.selection;
			return group.mute; // mute, solo, soloDefeat and listen
		}
	}

	std::vector<ProjectColor> factoryColors()
	{
		return {{"Red", "#d0453e"}, {"Orange", "#e07a35"}, {"Amber", "#e0a834"}, {"Yellow", "#d8cf3c"},
			{"Lime", "#9ccc3e"}, {"Green", "#4caf50"}, {"Mint", "#3fbf8f"}, {"Teal", "#2fa8a8"}, {"Cyan", "#3ab4d8"},
			{"Sky", "#4a90e0"}, {"Blue", "#4a62d8"}, {"Indigo", "#6a52cc"}, {"Violet", "#9050c8"},
			{"Magenta", "#c04cb4"}, {"Pink", "#d84c86"}, {"Grey", "#8c8c8c"}};
	}

	bool isColor(const std::string& text)
	{
		return text.size() == 7 && text[0] == '#' &&
			std::all_of(
				text.begin() + 1, text.end(), [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; });
	}

	std::set<ObjectId> Project::supersededMedia() const
	{
		std::set<ObjectId> superseded = replacedMedia;
		for (const auto& [id, clip] : clips)
		{
			superseded.erase(clip.media);
			superseded.erase(clip.sourceMedia);
			for (const ObjectId paste : offlineMediaIds(clip.processes))
				superseded.erase(paste);
		}
		return superseded;
	}

	std::vector<ObjectId> Project::trackOrder() const
	{
		std::vector<ObjectId> order;
		order.reserve(trackById.size());
		appendTracks(*this, tracks, order);
		return order;
	}

	bool operator==(const TrackVersion& a, const TrackVersion& b)
	{
		const auto sameParts = [](const MidiPart& x, const MidiPart& y)
		{ return sameProperties(x, y) && sameContents(x, y); };
		return a.id == b.id && a.name == b.name && a.audioEvents == b.audioEvents && a.audioParts == b.audioParts &&
			std::equal(a.midiParts.begin(), a.midiParts.end(), b.midiParts.begin(), b.midiParts.end(), sameParts);
	}

	std::vector<TrackVersion> versionsOf(const Track& track)
	{
		return track.versions.empty() ? std::vector<TrackVersion>(1) : track.versions;
	}

	void renumber(Project& project, MidiPart& part)
	{
		std::map<ObjectId, ObjectId> noteIds;
		for (auto* notes : {&part.notes, &part.hiddenNotes})
		{
			std::map<ObjectId, Note> renumbered;
			for (auto& [id, note] : *notes)
			{
				note.id = project.newId();
				noteIds[id] = note.id;
				renumbered[note.id] = note;
			}
			*notes = std::move(renumbered);
		}
		for (auto* controllers : {&part.controllers, &part.hiddenControllers})
		{
			std::map<ObjectId, Controller> renumbered;
			for (auto& [id, controller] : *controllers)
			{
				controller.id = project.newId();
				if (controller.quantizeOrigin)
				{
					const auto found = noteIds.find(controller.quantizeOrigin->note);
					if (found != noteIds.end())
						controller.quantizeOrigin->note = found->second;
					else
						controller.quantizeOrigin.reset();
				}
				renumbered[controller.id] = std::move(controller);
			}
			*controllers = std::move(renumbered);
		}
	}

	void detach(Project& project, MidiPart& part)
	{
		if (part.shared == 0)
			return;
		part.shared = 0;
		renumber(project, part);
	}

	void moveWithOrigin(Note& note, time::Ticks by)
	{
		note.position += by;
		if (note.origin)
		{
			note.origin->original.position += by;
			note.origin->quantized.position += by;
		}
	}

	void moveWithOrigin(Controller& controller, time::Ticks by)
	{
		controller.position += by;
		if (controller.quantizeOrigin)
		{
			controller.quantizeOrigin->position += by;
			controller.quantizeOrigin->movedTo += by;
		}
	}

	void followNote(Controller& controller, const std::map<ObjectId, ObjectId>& newIds)
	{
		if (!controller.quantizeOrigin)
			return;
		if (const auto found = newIds.find(controller.quantizeOrigin->note); found != newIds.end())
			controller.quantizeOrigin->note = found->second;
	}

	Project newProject()
	{
		Project project;
		project.busses.push_back(
			{project.newId(), "Stereo In", BusDirection::Input, ChannelFormat::Stereo, {}, 0, {}, false});
		project.busses.push_back(
			{project.newId(), "Stereo Out", BusDirection::Output, ChannelFormat::Stereo, {}, 0, {}, false});
		keepMainMix(project);
		DrumMap gm = midi::gmDrumMap(); // initially the only drum map (reference manual p. 1239)
		gm.id = project.newId();
		project.drumMaps[gm.id] = std::move(gm);
		return project;
	}

	const LinkGroup* linkGroupOf(const Project& project, ObjectId channel)
	{
		for (const auto& [id, group] : project.linkGroups)
			if (std::find(group.channels.begin(), group.channels.end(), channel) != group.channels.end())
				return &group;
		return nullptr;
	}

	const Channel* instrumentChannelOf(const Project& project, const Track& track)
	{
		if (track.channel == 0)
			return nullptr;
		const Channel& channel = project.channels.at(track.channel);
		if (hostsInstrument(track.type))
			return &channel;
		if (track.type != TrackType::Midi || channel.output == 0)
			return nullptr;
		const auto output = project.channels.find(channel.output);
		if (output == project.channels.end() || !hostsInstrument(project.trackById.at(output->second.track).type))
			return nullptr;
		return &output->second;
	}

	const LinkGroup* controlledBy(const Project& project, ObjectId vca)
	{
		if (vca == 0)
			return nullptr;
		for (const auto& [id, group] : project.linkGroups)
			if (group.vca == vca)
				return &group;
		return nullptr;
	}

	std::vector<ObjectId> vcaChain(const Project& project, ObjectId channel)
	{
		std::vector<ObjectId> chain;
		for (const LinkGroup* group = linkGroupOf(project, channel); group != nullptr && group->vca != 0 &&
			group->vca != channel && std::find(chain.begin(), chain.end(), group->vca) == chain.end();
			group = linkGroupOf(project, group->vca))
			chain.push_back(group->vca);
		return chain;
	}

	std::vector<ObjectId> linkedTo(const Project& project, ObjectId channel, const std::string& key, bool linked)
	{
		const bool button = key != "volume" && key != "pan" && key != "eq" && key != "strip" && key != "sends";
		std::vector<ObjectId> result;
		std::set<ObjectId> seen{channel};
		std::vector<ObjectId> pending{channel};
		while (!pending.empty())
		{
			const ObjectId at = pending.back();
			pending.pop_back();
			std::vector<ObjectId> next;
			if (const LinkGroup* group = linkGroupOf(project, at); linked && group != nullptr && links(*group, key))
				next = group->channels;
			if (const LinkGroup* group = controlledBy(project, at); button && group != nullptr)
				next.insert(next.end(), group->channels.begin(), group->channels.end());
			for (const ObjectId id : next)
				if (seen.insert(id).second)
				{
					result.push_back(id);
					pending.push_back(id);
				}
		}
		return result;
	}

	std::vector<ObjectId> linkedTo(const Project& project, ObjectId channel, const std::string& key, bool linked,
		const std::vector<ObjectId>& quick)
	{
		std::vector<ObjectId> result = linkedTo(project, channel, key, linked);
		const auto add = [&](ObjectId other)
		{
			if (other != channel && std::find(result.begin(), result.end(), other) == result.end())
				result.push_back(other);
		};
		for (const ObjectId other : quick)
		{
			add(other);
			for (const ObjectId mate : linkedTo(project, other, key, linked))
				add(mate);
		}
		return result;
	}

	void followLinkedMove(const Project& project, Channel& to, const std::string& key, double moved)
	{
		const bool audio = to.format != ChannelFormat::None;
		if (key == "pan" && audio)
			to.pan = std::clamp(to.pan + moved, -1.0, 1.0);
		else if (key == "volume" && (audio || project.trackById.at(to.track).type == TrackType::Vca))
			to.volume = std::clamp(to.volume + moved, g_minChannelVolume, project.maxVolume);
	}

	double linkedLevelMove(double from, double to)
	{
		constexpr double lowest = -60.0;
		return std::max(to, lowest) - std::max(from, lowest);
	}

	time::Ticks longestProjectTicks(const Project& project)
	{
		return project.tempo.toTicks(
			static_cast<double>(time::g_maxPosition) / std::max(project.sampleRate, g_lowestSampleRate));
	}

	time::Samples delaySamples(const Project& project, const Channel& channel)
	{
		return std::llround(channel.delay * project.sampleRate / 1000.0);
	}

	time::Ticks delayedTicks(const Project& project, time::Ticks tick, time::Samples delay)
	{
		if (delay == 0)
			return tick;
		// Ticks are finer than samples: the exact place keeps the distances between events where it plays on the
		// sample playback moves the event to.
		const time::Ticks exact =
			project.tempo.toTicks(project.tempo.toSeconds(tick) + (static_cast<double>(delay) / project.sampleRate));
		const time::Samples plays = project.tempo.toSamples(tick, project.sampleRate) + delay;
		return project.tempo.toSamples(exact, project.sampleRate) == plays
			? exact
			: project.tempo.toTicks(plays, project.sampleRate);
	}

	time::Samples noteDelay(const Project& project, time::Ticks start, time::Samples delay)
	{
		return std::max(delay, -project.tempo.toSamples(start, project.sampleRate));
	}

	std::vector<ObjectId> videoTracks(const Project& project)
	{
		std::vector<ObjectId> tracks;
		const std::function<void(const std::vector<ObjectId>&)> walk = [&](const std::vector<ObjectId>& list)
		{
			for (const ObjectId id : list)
			{
				const auto found = project.trackById.find(id);
				if (found == project.trackById.end())
					continue;
				if (found->second.type == TrackType::Video)
					tracks.push_back(id);
				if (found->second.type == TrackType::Folder)
					walk(found->second.children);
			}
		};
		walk(project.tracks);
		return tracks;
	}

	bool trackLocked(const Project& project, TrackType type)
	{
		return std::any_of(project.trackById.begin(), project.trackById.end(),
			[type](const auto& entry) { return entry.second.type == type && entry.second.lock; });
	}

	bool trackLocked(const Project& project, ObjectId track)
	{
		const auto found = project.trackById.find(track);
		return found != project.trackById.end() && found->second.lock;
	}

	int64_t longestPosition(const Project& project, time::TimeBase base)
	{
		return base == time::TimeBase::Linear ? time::g_maxPosition : longestProjectTicks(project);
	}

	void cutAtLongest(Project& project)
	{
		const time::Ticks ticks = longestProjectTicks(project);
		const auto cut = [ticks](time::TimeBase base, int64_t& value)
		{ value = std::min(value, base == time::TimeBase::Linear ? time::g_maxPosition : ticks); };
		for (auto& entry : project.media)
			cut(time::TimeBase::Linear, entry.second.length);
		forEveryEventAndPart(
			project,
			[&cut](AudioEvent& event, bool)
			{
				cut(event.position.base, event.position.value);
				cut(time::TimeBase::Linear, event.offset);
				cut(time::TimeBase::Linear, event.length);
			},
			[&cut](AudioPart& part, bool)
			{
				cut(part.position.base, part.position.value);
				cut(part.position.base, part.length);
			},
			[&cut, ticks](MidiPart& part, bool)
			{
				cut(part.position.base, part.position.value);
				cut(part.position.base, part.length);
				// Notes and controllers may lie before the part's start as well: hidden ones (#2958), and where
				// quantizing moved them from.
				const auto within = [ticks](time::Ticks& position) { position = std::clamp(position, -ticks, ticks); };
				for (auto* notes : {&part.notes, &part.hiddenNotes})
					for (auto& [id, note] : *notes)
					{
						within(note.position);
						cut(time::TimeBase::Musical, note.length);
						cut(time::TimeBase::Musical, note.releaseLength);
						for (ExpressionPoint& point : note.expressions) // from the note's start (#1831)
							cut(time::TimeBase::Musical, point.position);
						if (note.origin)
							for (NoteTiming* timing : {&note.origin->original, &note.origin->quantized})
							{
								within(timing->position);
								cut(time::TimeBase::Musical, timing->length);
							}
					}
				for (auto* controllers : {&part.controllers, &part.hiddenControllers})
					for (auto& [id, controller] : *controllers)
					{
						within(controller.position);
						if (controller.quantizeOrigin)
						{
							within(controller.quantizeOrigin->position);
							within(controller.quantizeOrigin->movedTo);
						}
					}
			});
	}

	ObjectId mainMix(const Project& project)
	{
		const auto bus = std::find_if(
			project.busses.begin(), project.busses.end(), [](const Bus& candidate) { return candidate.mainMix; });
		return bus != project.busses.end() ? bus->id : 0;
	}

	std::string busProblem(const Project& project, const Bus& bus)
	{
		const int channels = channelCount(bus.format);
		if (channels == 0)
			return "a bus needs audio channels";
		if (bus.parent == 0)
		{
			const auto ports = static_cast<int>(bus.ports.size());
			if (ports != 0 && ports != channels)
				return std::string("a ") + formatName(bus.format) + " bus needs " + std::to_string(channels) +
					(channels == 1 ? " port" : " ports") + ", one per channel";
			if (!bus.parentChannels.empty())
				return "only child busses have parentChannels";
			if (bus.mainMix && bus.direction != BusDirection::Output)
				return "only an output bus can be the main mix";
			return {};
		}
		const auto parent = std::find_if(project.busses.begin(), project.busses.end(),
			[&bus](const Bus& candidate) { return candidate.id == bus.parent; });
		const bool channelParent = project.channels.count(bus.parent) != 0 && isSendDestination(project, bus.parent);
		if ((parent == project.busses.end() || parent->parent != 0) && !channelParent)
			return "a child bus's parent must be a top-level bus or a group or effect channel";
		if ((channelParent ? BusDirection::Output : parent->direction) != bus.direction)
			return "a child bus has its parent's direction";
		if (!bus.ports.empty())
			return "a child bus uses its parent's ports";
		if (bus.mainMix)
			return "a child bus can't be the main mix";
		const int parentChannels =
			channelCount(channelParent ? project.channels.at(bus.parent).format : parent->format);
		if (channels >= parentChannels)
			return "a child bus has fewer channels than its parent";
		std::vector<int> used = bus.parentChannels;
		std::sort(used.begin(), used.end());
		if (static_cast<int>(used.size()) != channels || std::adjacent_find(used.begin(), used.end()) != used.end() ||
			used.front() < 0 || used.back() >= parentChannels)
			return "parentChannels must be " + std::to_string(channels) + " different channels of the parent, 0 to " +
				std::to_string(parentChannels - 1);
		return {};
	}

	void keepMainMix(Project& project)
	{
		if (mainMix(project) != 0)
			return;
		const auto bus = std::find_if(project.busses.begin(), project.busses.end(),
			[](const Bus& candidate) { return candidate.direction == BusDirection::Output && candidate.parent == 0; });
		if (bus != project.busses.end())
			bus->mainMix = true;
	}

	bool hasMinimumLength(const Project& project, const Marker& marker)
	{
		return marker.type == MarkerType::Position ||
			time::toSamples(marker.end, project.tempo, project.sampleRate) >
			time::toSamples(marker.position, project.tempo, project.sampleRate);
	}

	namespace
	{
		bool keepMinimumLength(const Project& project, const time::Position& position, time::Position& end)
		{
			const auto samples = [&project](const time::Position& at)
			{ return time::toSamples(at, project.tempo, project.sampleRate); };
			if (samples(end) > samples(position))
				return false;
			const time::Samples start = samples(position);
			const time::Position oneSample =
				time::rebase({time::TimeBase::Linear, start + 1}, position.base, project.tempo, project.sampleRate);
			end = {position.base, std::max(oneSample.value, position.value + 1)};
			// Ticks round to the nearest one, which can still be in the same sample.
			while (samples(end) <= samples(position))
				++end.value;
			return true;
		}
	}

	bool keepMinimumLength(const Project& project, Marker& marker)
	{
		if (marker.type == MarkerType::Position)
			return false;
		return keepMinimumLength(project, marker.position, marker.end);
	}

	bool keepMinimumLength(const Project& project, ArrangerEvent& event)
	{
		return keepMinimumLength(project, event.position, event.end);
	}

	bool keepMinimumLength(const Project& project, VideoEvent& event)
	{
		return keepMinimumLength(project, event.position, event.end);
	}

	const ArrangerChain* activeArrangerChain(const Project& project)
	{
		const std::vector<ArrangerChain>& chains = project.arranger.chains;
		const auto found = std::find_if(chains.begin(), chains.end(),
			[&project](const ArrangerChain& chain) { return chain.id == project.arrangerChain; });
		if (found != chains.end())
			return &*found;
		return chains.empty() ? nullptr : &chains.front();
	}

	const std::vector<std::string>& rootKeyNames()
	{
		static const std::vector<std::string> names = {
			"", "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
		return names;
	}

	std::string rootKeyName(int key)
	{
		return key >= 0 && key < 12 ? rootKeyNames().at(static_cast<size_t>(key) + 1) : std::string();
	}

	std::optional<int> rootKeyFromName(const std::string& name)
	{
		const std::vector<std::string>& names = rootKeyNames();
		const auto found = std::find(names.begin(), names.end(), name);
		if (found == names.end())
			return std::nullopt;
		return static_cast<int>(found - names.begin()) - 1;
	}

	namespace
	{
		int rootKeyStep(const Project& project, int rootKey, bool independent)
		{
			if (independent || project.rootKey < 0 || rootKey < 0)
				return 0;
			const int semitones = (((project.rootKey - rootKey) % 12) + 12) % 12; // 0 to 11 up
			return semitones > 6 ? semitones - 12 : semitones;
		}

		// globalTranspose of what has a root key, Global Transpose and a transpose of its own.
		int globalTransposeOf(const Project& project, int rootKey, bool independent, int own, time::Samples at)
		{
			if (independent)
				return own;
			int semitones = rootKeyStep(project, rootKey, independent) + own;
			const TransposeTrack& track = project.transpose;
			if (!track.mute)
			{
				// ponytail: a scan of the events per note; a song has a handful of them.
				int value = 0;
				for (const TransposeEvent& event : track.events)
				{
					if (time::toSamples(event.position, project.tempo, project.sampleRate) > at)
						break;
					value = event.value;
				}
				semitones += value;
			}
			if (track.keepInOctave)
			{
				// The whole sum, the part's own transpose included (#896), never more than 7 semitones either way.
				while (semitones > 7)
					semitones -= 12;
				while (semitones < -7)
					semitones += 12;
			}
			return semitones;
		}
	}

	int rootKeyTranspose(const Project& project, const MidiPart& part)
	{
		return rootKeyStep(project, part.rootKey, part.independent);
	}

	int rootKeyTranspose(const Project& project, const AudioEvent& event)
	{
		return rootKeyStep(project, event.rootKey, event.independent);
	}

	int globalTranspose(const Project& project, const MidiPart& part, time::Samples at)
	{
		return globalTransposeOf(project, part.rootKey, part.independent, part.transpose, at);
	}

	int globalTranspose(const Project& project, const AudioEvent& event, time::Samples at)
	{
		return globalTransposeOf(project, event.rootKey, event.independent, event.transpose, at);
	}

	bool poolFolderOutside(const Project& project, ObjectId folder, ObjectId excluded)
	{
		// More steps than there are folders means a loop.
		for (size_t steps = 0; steps <= project.poolFolders.size(); ++steps)
		{
			if (folder == 0)
				return true;
			const auto found = project.poolFolders.find(folder);
			if (folder == excluded || found == project.poolFolders.end())
				return false;
			folder = found->second.parent;
		}
		return false;
	}

	bool isSendDestination(const Project& project, ObjectId channel)
	{
		const auto child = std::find_if(
			project.busses.begin(), project.busses.end(), [channel](const Bus& bus) { return bus.id == channel; });
		if (child != project.busses.end())
			channel = child->parent; // only a group/effect child, not an input/output bus, can take sends
		const auto found = project.channels.find(channel);
		if (found == project.channels.end())
			return false;
		const TrackType type = project.trackById.at(found->second.track).type;
		return type == TrackType::Group || type == TrackType::Effect || type == TrackType::Folder;
	}

	namespace
	{
		template <typename Chain, typename AnyProject> Chain chainOf(AnyProject& project, ObjectId owner)
		{
			if (const auto channel = project.channels.find(owner); channel != project.channels.end())
				return channel->second.format != ChannelFormat::None
					? Chain{&channel->second.slots, &channel->second.preFaderSlots}
					: Chain{};
			for (auto& bus : project.busses)
				if (bus.id == owner && bus.parent == 0)
					return Chain{&bus.slots, &bus.preFaderSlots};
			return Chain{};
		}
	}

	InsertChain insertChain(Project& project, ObjectId owner)
	{
		return chainOf<InsertChain>(project, owner);
	}

	ConstInsertChain insertChain(const Project& project, ObjectId owner)
	{
		return chainOf<ConstInsertChain>(project, owner);
	}

	bool isSideChainDestination(const Project& project, ObjectId destination, uint32_t sideChainInput)
	{
		if (sideChainInput >= g_stripSideChainInput)
		{
			const auto channel = project.channels.find(destination);
			return channel != project.channels.end() && channel->second.format != ChannelFormat::None &&
				sideChainInput - g_stripSideChainInput < g_stripSideChains.size();
		}
		if (const auto slot = project.slots.find(destination); slot != project.slots.end())
			return !isBus(project, slot->second.channel);
		const auto found = project.channels.find(destination);
		return found != project.channels.end() && isPluginId(found->second.instrument) &&
			processors::findBuiltin(found->second.instrument) == nullptr &&
			hostsInstrument(project.trackById.at(found->second.track).type);
	}

	bool isRouteDestination(const Project& project, ObjectId destination, uint32_t sideChainInput)
	{
		return isSendDestination(project, destination) || isSideChainDestination(project, destination, sideChainInput);
	}

	ObjectId routedObject(const Project& project, ObjectId destination)
	{
		const auto slot = project.slots.find(destination);
		return slot != project.slots.end() ? slot->second.channel : destination;
	}

	ChannelFormat destinationFormat(const Project& project, const Channel& channel)
	{
		ObjectId output = channel.output;
		for (size_t slot = 1; output == 0 && slot < g_maxDirectRoutes; ++slot)
			if (((channel.directRouting.actives >> slot) & 1) != 0)
				output = channel.directRouting.destinations[slot - 1];
		if (const auto bus = std::find_if(
				project.busses.begin(), project.busses.end(), [output](const Bus& each) { return each.id == output; });
			bus != project.busses.end())
			return bus->format;
		const auto played = project.channels.find(routedObject(project, output));
		return played != project.channels.end() ? played->second.format : ChannelFormat::None;
	}

	bool isInputSource(const Project& project, ObjectId source)
	{
		if (std::any_of(
				project.busses.begin(), project.busses.end(), [source](const Bus& bus) { return bus.id == source; }))
			return true;
		return isSendDestination(project, source);
	}

	std::optional<int> singleInputChannel(const Project& project, const Channel& channel)
	{
		if (!channel.inputChannel || channel.format != ChannelFormat::Mono)
			return std::nullopt;
		const auto bus = std::find_if(project.busses.begin(), project.busses.end(),
			[&channel](const Bus& each) { return each.id == channel.input && each.direction == BusDirection::Input; });
		if (bus == project.busses.end() || *channel.inputChannel < 0 ||
			*channel.inputChannel >= channelCount(bus->format))
			return std::nullopt;
		return channel.inputChannel;
	}

	bool isOutputDestination(const Project& project, ObjectId output, uint32_t sideChainInput)
	{
		if (output == 0)
			return false;
		const auto bus = std::find_if(
			project.busses.begin(), project.busses.end(), [output](const Bus& each) { return each.id == output; });
		if (bus != project.busses.end())
			return bus->direction == BusDirection::Output;
		return isRouteDestination(project, output, sideChainInput);
	}

	void normalizeDirectRouting(DirectRouting& routing)
	{
		if (routing.actives == 0)
			routing.actives = 1;
		else if (!routing.summing && (routing.actives & (routing.actives - 1)) != 0)
			routing.actives = static_cast<uint8_t>(routing.actives & static_cast<uint8_t>(-routing.actives));
	}

	bool dropDestinations(Channel& channel, const std::function<bool(ObjectId, uint32_t)>& gone)
	{
		bool dropped = false;
		const auto drop = [&](ObjectId& destination, uint32_t& sideChainInput)
		{
			if (destination != 0 && !gone(destination, sideChainInput))
				return false;
			sideChainInput = 0;
			if (std::exchange(destination, 0) == 0)
				return false;
			dropped = true;
			return true;
		};
		std::array<uint32_t, g_maxDirectRoutes>& inputs = channel.directRouting.sideChainInputs;
		for (Send& send : channel.sends)
			drop(send.destination, send.sideChainInput);
		drop(channel.output, inputs[0]);
		bool direct = false;
		for (size_t slot = 1; slot < g_maxDirectRoutes; ++slot)
			if (drop(channel.directRouting.destinations[slot - 1], inputs[slot]))
			{
				channel.directRouting.actives &= static_cast<uint8_t>(~(1u << slot));
				direct = true;
			}
		if (direct)
			normalizeDirectRouting(channel.directRouting);
		return dropped;
	}

	bool switchDirectRoute(Channel& channel, size_t slot, bool on)
	{
		const auto bit = static_cast<uint8_t>(1u << slot);
		if (on && (slot == 0 ? channel.output : channel.directRouting.destinations[slot - 1]) == 0)
			return false;
		if (on && !channel.directRouting.summing)
			channel.directRouting.actives = 0;
		if (on)
			channel.directRouting.actives |= bit;
		else
			channel.directRouting.actives &= static_cast<uint8_t>(~bit);
		normalizeDirectRouting(channel.directRouting);
		return true;
	}

	std::optional<DirectRoutingRepeat> directRoutingRepeat(const Channel& channel)
	{
		std::map<std::pair<ObjectId, uint32_t>, size_t> seen;
		for (size_t slot = 0; slot < g_maxDirectRoutes; ++slot)
		{
			const ObjectId destination = slot == 0 ? channel.output : channel.directRouting.destinations[slot - 1];
			if (destination == 0)
				continue;
			const std::pair target{destination, channel.directRouting.sideChainInputs[slot]};
			if (const auto earlier = seen.find(target); earlier != seen.end())
				return DirectRoutingRepeat{slot + 1, earlier->second, destination};
			seen[target] = slot + 1;
		}
		return std::nullopt;
	}

	namespace
	{
		// The instrument channels the sounds of the drum map that a channel's track uses play on (DrumSound::output):
		// like a send's output, each makes an event edge to the instrument. One that names the channel's own output
		// plays there anyway and makes no edge, so it can't close a loop; a muted sound's makes none either.
		std::vector<ObjectId> soundInstruments(const Project& project, const Channel& channel)
		{
			std::vector<ObjectId> instruments;
			const auto track = project.trackById.find(channel.track);
			const DrumMap* map = midi::drumMapOf(project, channel.track);
			if (track == project.trackById.end() || map == nullptr)
				return instruments;
			for (const DrumSound& sound : map->sounds)
			{
				const ObjectId instrument = instrumentSoundOutput(sound.output);
				if (instrument != 0 && !sound.mute && instrument != channel.output &&
					(track->second.type != TrackType::Instrument || instrument != channel.id))
					instruments.push_back(instrument);
			}
			return instruments;
		}

		// The audio edges that routingLoops and midiEventLoops follow, built once: what each channel or bus plays
		// into, and the instruments that a channel's events reach. leadsBack walks them from a destination, and
		// routingReach walks them in both directions, so that the many destinations of one channel cost one walk each
		// way rather than one per destination.
		class Wires
		{
		public:
			Wires(const Project& project, const Channel* changed) : m_project(project)
			{
				// A channel as the command would leave it counts in place of the project's.
				const auto routed = [&project, changed](ObjectId id) -> const Channel*
				{
					if (changed != nullptr && changed->id == id)
						return changed;
					const auto found = project.channels.find(id);
					return found != project.channels.end() ? &found->second : nullptr;
				};
				// A destination of 0 is no edge, and a channel's or a bus's list is looked up once for all of its
				// destinations: loading a project builds these edges for every connected send, route and side-chain
				// source, so the empty destinations and the lookups of the many each plays into must not count.
				const auto add = [](std::vector<ObjectId>& list, ObjectId to)
				{
					if (to != 0)
						list.push_back(to);
				};
				for (const auto& [id, each] : project.channels)
				{
					const Channel& channel = *routed(id);
					std::vector<ObjectId>& playsInto = m_playsInto[id];
					// What the channel plays into: its output, the destinations of its direct routes and of its sends,
					// and the two destinations of a slot's split output (#638).
					add(playsInto, channel.output);
					for (const ObjectId destination : channel.directRouting.destinations)
						add(playsInto, destination);
					for (const Send& send : channel.sends)
						add(playsInto, send.destination);
					for (const ObjectId slotId : channel.slots)
						if (const auto slot = project.slots.find(slotId); slot != project.slots.end())
						{
							add(playsInto, slot->second.splitLeft);
							add(playsInto, slot->second.splitRight);
						}
					// The audio tracks that record it: what a channel's input plays flows into it (reference manual
					// pp. 472-473), so it is downstream of what it records from.
					if (channel.input != 0)
						add(m_playsInto[channel.input], id);
					// A side-chain source's channel feeds the channel it is a source of (#74), so the source is
					// upstream of it, and an instrument feeds the returns that play its further outputs (#73).
					for (const auto* sources : {&channel.instrumentSideChain, &channel.stripSideChain})
						for (const SideChainSource& source : *sources)
							if (source.channel != 0)
								add(m_playsInto[source.channel], id);
					// An Ambisonics channel's decoder side-chain source feeds it, which the decoder adds unturned
					// (#190, pp. 861, 865), so the source is upstream of the channel that decodes.
					if (channel.decoderSideChain != 0)
						add(m_playsInto[channel.decoderSideChain], id);
					if (channel.instrumentOutput.channel != 0)
						add(m_playsInto[channel.instrumentOutput.channel], id);
					// The instruments that its events reach: the outputs of its MIDI sends and of the drum sounds of
					// the map its track uses, which an insert leaves out.
					std::vector<ObjectId>& instruments = m_instruments[id];
					for (const ObjectId instrument : soundInstruments(project, channel))
						add(instruments, instrument);
					for (const midi::EffectSlot& slot : channel.midiSends.slots)
						add(instruments, slot.output);
				}
				// An output child feeds its parent, including a group/effect channel before that channel's processing;
				// an input child receives its parent's audio, processing included.
				for (const Bus& bus : project.busses)
					if (bus.parent != 0)
					{
						if (bus.direction == BusDirection::Output)
							add(m_playsInto[bus.id], bus.parent);
						else
							add(m_playsInto[bus.parent], bus.id);
					}
				for (const Bus& bus : project.busses) // and the sources of its strip (#3370)
					for (const SideChainSource& source : bus.stripSideChain)
						if (source.channel != 0)
							add(m_playsInto[source.channel], bus.id);
				// A side-chain source's channel feeds the slot it is a source of (#74).
				for (const auto& [slotId, slot] : project.slots)
					for (const SideChainSource& source : slot.sideChain)
						if (source.channel != 0)
							add(m_playsInto[source.channel], slotId);
				// A modulator's side-chain source feeds its channel (#187, pp. 1075-1076). A bypassed one counts too,
				// as a bypassed slot's does: switching the bypass off later must not let a loop in.
				for (const Modulator& modulator : project.modulators)
					for (const SideChainSource& source : modulator.sideChain)
						if (source.channel != 0)
							add(m_playsInto[source.channel], project.trackById.at(modulator.track).channel);
				// A layered instrument's source plays its parts into the layers (#1854).
				for (const LayeredInstrument& layered : project.layered)
					for (const InstrumentLayer& layer : layered.layers)
						add(m_playsInto[project.trackById.at(layered.source).channel],
							project.trackById.at(layer.track).channel);
			}

			// What the audio of a channel or bus plays into.
			const std::vector<ObjectId>& playsInto(ObjectId id) const
			{
				static const std::vector<ObjectId> none;
				const auto found = m_playsInto.find(id);
				return found != m_playsInto.end() ? found->second : none;
			}
			// And the instruments that the events of a channel reach, which an insert leaves out.
			const std::vector<ObjectId>& instrumentsOf(ObjectId id) const
			{
				static const std::vector<ObjectId> none;
				const auto found = m_instruments.find(id);
				return found != m_instruments.end() ? found->second : none;
			}
			// The objects whose audio one's reaches, itself included: routingLoops(project, x, from) for each x.
			std::set<ObjectId> reaches(ObjectId from) const
			{
				std::set<ObjectId> reached;
				std::vector<ObjectId> pending{from};
				std::set<std::pair<ObjectId, bool>> seen; // the channels and busses, and whether reached at an insert
				while (!pending.empty())
				{
					const ObjectId reachedAt = pending.back();
					pending.pop_back();
					const ObjectId next = routedObject(m_project, reachedAt);
					const bool insert = next != reachedAt;
					reached.insert(next);
					if (!seen.insert({next, insert}).second)
						continue;
					for (const ObjectId each : playsInto(next))
						pending.push_back(each);
					if (insert)
						continue;
					for (const ObjectId instrument : instrumentsOf(next))
						pending.push_back(instrument);
				}
				return reached;
			}
			// And those whose audio reaches it: the same edges the other way round, with a slot's side-chain input
			// counting as the channel it is in. Audio that reaches a channel at an insert's side-chain input goes on
			// with the channel's audio but not with its events (leadsBack), so an edge that ends at a slot stays out
			// when an instrument's edge led the way back.
			std::set<ObjectId> reachedBy(ObjectId to) const
			{
				struct Edge
				{
					ObjectId from;
					bool slot; // whether it ends at a slot, an insert's side-chain input of a channel
				};
				std::map<ObjectId, std::vector<Edge>> into;
				std::map<ObjectId, std::vector<ObjectId>> instrumentsInto;
				for (const auto& [from, targets] : m_playsInto)
					for (const ObjectId target : targets)
					{
						const ObjectId ends = routedObject(m_project, target);
						into[ends].push_back({from, ends != target});
					}
				for (const auto& [from, targets] : m_instruments)
					for (const ObjectId target : targets)
						instrumentsInto[target].push_back(from);
				std::set<ObjectId> reached{to};
				// The objects already looked at, and whether an instrument's edge led out of them.
				std::set<std::pair<ObjectId, bool>> expanded;
				std::vector<std::pair<ObjectId, bool>> pending{{to, false}};
				while (!pending.empty())
				{
					const auto [at, instrument] = pending.back();
					pending.pop_back();
					if (!expanded.insert({at, instrument}).second)
						continue;
					const auto add = [&reached, &expanded, &pending](ObjectId from, bool events)
					{
						reached.insert(from);
						if (expanded.count({from, events}) == 0)
							pending.emplace_back(from, events);
					};
					if (const auto found = into.find(at); found != into.end())
						for (const Edge& edge : found->second)
							if (!instrument || !edge.slot)
								add(edge.from, false);
					if (const auto found = instrumentsInto.find(at); found != instrumentsInto.end())
						for (const ObjectId from : found->second)
							add(from, true);
				}
				return reached;
			}

		private:
			const Project& m_project;
			std::map<ObjectId, std::vector<ObjectId>> m_playsInto;
			std::map<ObjectId, std::vector<ObjectId>> m_instruments;
		};

		// The walk of midiEventLoops (events) and routingLoops. A channel's events leave its first node, before its
		// inserts: audio that reaches an insert's side-chain input goes on with the channel's audio, not its events,
		// and doesn't come back to events that leave the channel.
		bool leadsBack(const Project& project, ObjectId channel, ObjectId to, bool events, const Channel* changed,
			const std::set<std::pair<ObjectId, ObjectId>>& ignored)
		{
			const Wires wires(project, changed);
			std::vector<ObjectId> pending{to};
			std::set<std::pair<ObjectId, bool>> seen; // the channels and busses, and whether reached at an insert
			while (!pending.empty())
			{
				const ObjectId reached = pending.back();
				pending.pop_back();
				// Audio routed to a slot's side-chain input is in the slot's channel from there on (#74).
				const ObjectId next = routedObject(project, reached);
				const bool insert = next != reached;
				if (next == channel && !(events && insert))
					return true;
				if (!seen.insert({next, insert}).second)
					continue;
				for (const ObjectId each : wires.playsInto(next))
					pending.push_back(each);
				if (insert)
					continue;
				for (const ObjectId instrument : wires.instrumentsOf(next))
					if (ignored.count({next, instrument}) == 0)
						pending.push_back(instrument);
			}
			return false;
		}
	}

	bool midiEventLoops(
		const Project& project, ObjectId channel, ObjectId to, const std::set<std::pair<ObjectId, ObjectId>>& ignored)
	{
		return leadsBack(project, channel, to, true, nullptr, ignored);
	}

	bool routingLoops(const Project& project, ObjectId channel, ObjectId to, const Channel* changed)
	{
		return leadsBack(project, channel, to, false, changed, {});
	}

	RoutingReach routingReach(const Project& project, ObjectId channel)
	{
		RoutingReach reach;
		if (channel == 0)
			return reach;
		const Wires wires(project, nullptr);
		reach.downstream = wires.reaches(channel);
		reach.upstream = wires.reachedBy(channel);
		return reach;
	}

	bool isSplitDestination(const Project& project, ObjectId channel)
	{
		return std::any_of(project.slots.begin(), project.slots.end(), [channel](const auto& entry)
			{ return entry.second.splitLeft == channel || entry.second.splitRight == channel; });
	}

	std::string expressionTypeName(uint32_t type)
	{
		if (isKnownExpression(type))
			return g_pointExpressionNames.at(type);
		return "plugin" + std::to_string(type);
	}

	std::optional<uint32_t> expressionFromName(std::string_view name)
	{
		const auto index =
			static_cast<size_t>(std::find(g_pointExpressionNames.begin(), g_pointExpressionNames.end(), name) -
				g_pointExpressionNames.begin());
		if (index < g_pointExpressionNames.size())
			return static_cast<uint32_t>(index);
		constexpr std::string_view prefix = "plugin";
		if (name.rfind(prefix, 0) != 0 || name.size() == prefix.size())
			return std::nullopt;
		uint64_t value = 0;
		const auto [end, error] = std::from_chars(name.data() + prefix.size(), name.data() + name.size(), value);
		if (error != std::errc() || end != name.data() + name.size() || value < plugin::g_firstPluginExpression ||
			value > UINT32_MAX)
			return std::nullopt;
		const auto type = static_cast<uint32_t>(value);
		if (expressionTypeName(type) != name)
			return std::nullopt;
		return type;
	}

	std::vector<ExpressionPoint> expressionsFrom(const std::vector<ExpressionPoint>& points, time::Ticks from)
	{
		const time::Ticks at = std::max<time::Ticks>(from, 0);
		std::vector<ExpressionPoint> moved;
		moved.reserve(points.size() * 2);
		// The last of each type's points up to at: they are sorted by position.
		std::map<uint32_t, double> lastAt;
		for (const ExpressionPoint& point : points)
			if (point.position <= at)
				lastAt[point.type] = point.value;
		for (const auto& [type, value] : lastAt)
			moved.push_back({type, 0, value});
		for (const ExpressionPoint& point : points)
			if (point.position > at)
				moved.push_back({point.type, point.position - from, point.value});
		std::stable_sort(moved.begin(), moved.end(),
			[](const ExpressionPoint& a, const ExpressionPoint& b) { return a.position < b.position; });
		return moved;
	}

	NoteLyric lyricFromTyped(const std::string& typed, const NoteLyric& before)
	{
		NoteLyric lyric = before;
		lyric.text = typed;
		lyric.hyphen = false;
		lyric.extender = false;
		if (typed == "_")
		{
			lyric.text.clear();
			lyric.extender = true;
		}
		else if (typed.size() > 1 && typed.back() == '-')
		{
			lyric.text.pop_back();
			lyric.hyphen = true;
		}
		return lyric;
	}

	std::string lyricTyped(const NoteLyric& lyric)
	{
		return lyric.extender && lyric.text.empty() ? "_" : lyric.text + (lyric.hyphen ? "-" : "");
	}

	Note splitNote(Note& note, time::Ticks at)
	{
		Note rest = note;
		rest.id = 0;
		rest.position = note.position + at;
		rest.length = note.length - at;
		rest.origin.reset();
		rest.expressions = expressionsFrom(note.expressions, at);
		// The rest holds the syllable (#1860).
		rest.lyric = {};
		rest.lyric.extender = !note.lyric.text.empty() || note.lyric.extender;
		note.length = at;
		note.releaseLength = 0; // the rest's
		note.origin.reset();
		note.expressions.erase(std::remove_if(note.expressions.begin(), note.expressions.end(),
								   [at](const ExpressionPoint& point) { return point.position >= at; }),
			note.expressions.end());
		return rest;
	}
}
