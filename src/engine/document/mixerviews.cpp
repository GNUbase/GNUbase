// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/document/mixerviews.h"

#include "engine/document/mixerfunctions.h"
#include "engine/document/mixersnapshots.h"
#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/document/trackvisibility.h"
#include "engine/engine.h"

#include <algorithm>
#include <array>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		constexpr std::array<const char*, 5> g_mixers = {"lower", "window1", "window2", "window3", "window4"};

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		// The view as the project keeps it, without the channels and busses that are gone. The Zones tab's locked
		// channels are always displayed (reference manual p. 443), so they leave hidden too.
		Json viewJson(const Project& project, const std::string& mixer)
		{
			const auto found = project.mixers.find(mixer);
			MixerView view = found != project.mixers.end() ? found->second : MixerView();
			const auto gone = [&project](ObjectId id) { return mixerChannelType(project, id).empty(); };
			view.hidden.erase(std::remove_if(view.hidden.begin(), view.hidden.end(), gone), view.hidden.end());
			view.lockedLeft.erase(
				std::remove_if(view.lockedLeft.begin(), view.lockedLeft.end(), gone), view.lockedLeft.end());
			view.lockedRight.erase(
				std::remove_if(view.lockedRight.begin(), view.lockedRight.end(), gone), view.lockedRight.end());
			view.hidden.erase(
				std::remove_if(view.hidden.begin(), view.hidden.end(),
					[&view](ObjectId id)
					{
						return std::find(view.lockedLeft.begin(), view.lockedLeft.end(), id) != view.lockedLeft.end() ||
							std::find(view.lockedRight.begin(), view.lockedRight.end(), id) != view.lockedRight.end();
					}),
				view.hidden.end());
			Json json = toJson(view);
			json["mixer"] = mixer;
			return json;
		}

		constexpr size_t g_visibilitySteps = 10; // Undo Visibility Change undoes up to 10 (reference manual p. 457)

		bool sameView(const MixerView& a, const MixerView& b)
		{
			return a.hidden == b.hidden && a.hiddenTypes == b.hiddenTypes;
		}

		// The mixer's view changed: the lower zone's and the synced window's tracks follow (#166), mixer.changed.
		// When the tracks hide channels again in this mixer (#906), that is part of this change, not one of its own.
		Json announce(Project& project, const std::string& mixer, CommandContext& context)
		{
			const auto history = project.mixerHistory[mixer];
			followMixer(project, mixer, context);
			project.mixerHistory[mixer] = history;
			Json result = viewJson(project, mixer);
			context.emit("mixer.changed", result);
			return result;
		}

		// The mixer shows only the channels and busses in shown and hides the others: a visibility change as mixer.set
		// makes one, for the agents that pick channels (reference manual p. 456).
		Json showOnly(
			Project& project, const std::string& mixer, const std::set<ObjectId>& shown, CommandContext& context)
		{
			MixerView& view = project.mixers[mixer];
			const MixerView before = view;
			view.hidden.clear();
			for (const Bus& bus : project.busses)
				if (shown.count(bus.id) == 0)
					view.hidden.push_back(bus.id);
			for (const auto& [id, channel] : project.channels)
				if (shown.count(id) == 0)
					view.hidden.push_back(id);
			std::sort(view.hidden.begin(), view.hidden.end());
			Json result = announce(project, mixer, context);
			if (!sameView(before, view))
				recordMixerView(project, mixer, before);
			return result;
		}

		// The channels of the tracks with events or parts that play in [from, to), in project samples.
		std::set<ObjectId> channelsWithData(const Project& project, time::Samples from, time::Samples to)
		{
			std::set<ObjectId> tracks;
			const auto add = [&](ObjectId track, time::Samples start, time::Samples end)
			{
				if (start < to && end > from)
					tracks.insert(track);
			};
			const auto samples = [&project](const time::Position& position)
			{ return time::toSamples(position, project.tempo, project.sampleRate); };
			for (const auto& [id, event] : project.audioEvents)
			{
				const EventSpan span = eventSpan(project, event);
				add(event.track, span.start, span.end);
			}
			for (const auto& [id, part] : project.audioParts)
				add(part.track, samples(part.position),
					samples({part.position.base, part.position.value + part.length}));
			for (const auto& [id, part] : project.midiParts)
				add(part.track, samples(part.position),
					samples({part.position.base, part.position.value + part.length}));
			std::set<ObjectId> channels;
			for (const ObjectId track : tracks)
				if (const auto found = project.trackById.find(track); found != project.trackById.end())
					channels.insert(found->second.channel);
			return channels;
		}

		// The channel, the channels and busses its audio or MIDI goes to through outputs, sends and the tracks that
		// record it, those the audio of which comes to it the same ways, and so on in each direction.
		std::set<ObjectId> connectedChannels(const Project& project, ObjectId first)
		{
			std::map<ObjectId, std::vector<ObjectId>> to;
			std::map<ObjectId, std::vector<ObjectId>> from;
			const auto edge = [&](ObjectId a, ObjectId b)
			{
				if (a != 0 && b != 0)
				{
					to[a].push_back(b);
					from[b].push_back(a);
				}
			};
			for (const auto& [id, channel] : project.channels)
			{
				edge(id, channel.output);
				edge(channel.input, id);
				for (const Send& send : channel.sends)
					edge(id, send.destination);
			}
			for (const Bus& bus : project.busses)
				if (bus.parent != 0)
				{
					if (bus.direction == BusDirection::Input)
						edge(bus.parent, bus.id);
					else
						edge(bus.id, bus.parent);
				}
			std::set<ObjectId> connected{first};
			for (const auto* edges : {&to, &from})
			{
				std::vector<ObjectId> pending{first};
				std::set<ObjectId> seen{first};
				while (!pending.empty())
				{
					const ObjectId next = pending.back();
					pending.pop_back();
					if (const auto found = edges->find(next); found != edges->end())
						for (const ObjectId each : found->second)
							if (seen.insert(each).second)
								pending.push_back(each);
				}
				connected.insert(seen.begin(), seen.end());
			}
			return connected;
		}

		// Undo or Redo Visibility Change: the mixer's view goes back to the one before its last change, or forward
		// to the one it last undid. Nothing changes when there is none.
		ProjectModel::Handler visibilityStep(bool redo)
		{
			return [redo](Project& project, CommandContext& context)
			{
				const std::string mixer = context.parameters().at("mixer").get<std::string>();
				auto& [undone, redone] = project.mixerHistory[mixer];
				std::vector<MixerView>& from = redo ? redone : undone;
				if (from.empty())
					return viewJson(project, mixer);
				MixerView& view = project.mixers[mixer];
				(redo ? undone : redone).push_back(view);
				// Only what it shows goes back: the zoom palette's steps stay.
				view.hidden = from.back().hidden;
				view.hiddenTypes = from.back().hiddenTypes;
				from.pop_back();
				return announce(project, mixer, context);
			};
		}
	}

	Json mixerViewJson(const Project& project, const std::string& mixer)
	{
		return viewJson(project, mixer);
	}

	void recordMixerView(Project& project, const std::string& mixer, const MixerView& before)
	{
		auto& [undone, redone] = project.mixerHistory[mixer];
		undone.push_back(before);
		if (undone.size() > g_visibilitySteps)
			undone.erase(undone.begin());
		redone.clear();
	}

	std::string mixerChannelType(const Project& project, ObjectId id)
	{
		for (const Bus& bus : project.busses)
			if (bus.id == id)
				return bus.direction == BusDirection::Input ? "input" : "output";
		const auto channel = project.channels.find(id);
		if (channel == project.channels.end())
			return {};
		switch (project.trackById.at(channel->second.track).type)
		{
		case TrackType::Audio:
			return "audio";
		case TrackType::Instrument:
		case TrackType::RackInstrument:
			return "instrument";
		case TrackType::Midi:
			return "midi";
		case TrackType::Effect:
			return "effect";
		case TrackType::Vca:
			return "vca";
		case TrackType::Folder:
		case TrackType::Group:
		case TrackType::Marker:
		case TrackType::Ruler:
		case TrackType::Tempo:
		case TrackType::Signature:
		case TrackType::Arranger:
		case TrackType::Transpose:
		case TrackType::Chord:
			break;
		}
		return "group";
	}

	void registerMixerCommands(ProjectModel& model, Engine& engine)
	{
		const Json mixerSchema = {
			{"type", "string"}, {"enum", std::vector<std::string>(g_mixers.begin(), g_mixers.end())}};
		const Json typeSchema = {{"type", "string"},
			{"enum", std::vector<std::string>(g_mixerChannelTypes.begin(), g_mixerChannelTypes.end())}};
		const Json hiddenSchema = {{"type", "array"}, {"items", {{"type", "integer"}}}};
		const Json typesSchema = {{"type", "array"}, {"items", typeSchema}};
		const Json zoomSchema = {{"type", "integer"}, {"minimum", 1}, {"maximum", g_mixerZoomSteps}};
		const Json viewProperties = {{"mixer", mixerSchema}, {"hidden", hiddenSchema}, {"hiddenTypes", typesSchema},
			{"channelWidth", zoomSchema}, {"sectionHeight", zoomSchema},
			{"channelCount", {{"type", "integer"}, {"minimum", 0}, {"maximum", g_mixerMaxChannelCount}}},
			{"lockedLeft", hiddenSchema}, {"lockedRight", hiddenSchema}};
		const Json viewSchema = {{"type", "object"}, {"properties", viewProperties},
			{"required",
				{"mixer", "hidden", "hiddenTypes", "channelWidth", "sectionHeight", "channelCount", "lockedLeft",
					"lockedRight"}}};
		const std::string viewText =
			"mixer: lower (the mixer in the project window's lower zone) or window1 to window4 (the mixer windows). "
			"hidden: the channels and busses (by id) it doesn't show. hiddenTypes: the channel types its filter hides: "
			"input, audio, instrument, midi, group (also folders' group channels), effect, vca and output. "
			"channelWidth and sectionHeight: its zoom palette's steps (reference manual p. 448), from 1 (the narrowest "
			"strips, the lowest sections) to " +
			std::to_string(g_mixerZoomSteps) + ", " + std::to_string(g_mixerZoomDefault) +
			" by default. channelCount: Set Number of Channels (p. 448), the strips the fader section fits, each its "
			"width divided by the number, in place of channelWidth's step, up to " +
			std::to_string(g_mixerMaxChannelCount) +
			"; 0 (the default) for none. Giving channelWidth without it sets it to 0. "
			"lockedLeft and lockedRight: the Zones tab's channels locked to the left or right of the fader section "
			"(reference manual pp. 436-437, 443), by id: always shown, and left out of the scrolling.";

		engine.registerCommand({"mixer.get", 1, "What a mixer hides, its zoom and its Zones tab's locks. " + viewText,
								   {{"type", "object"}, {"properties", {{"mixer", mixerSchema}}},
									   {"required", {"mixer"}}, {"additionalProperties", false}},
								   viewSchema, true},
			[&model](CommandContext& context)
			{ return viewJson(model.project(), context.parameters().at("mixer").get<std::string>()); });

		model.addEdit(engine,
			{"mixer.set", 1,
				"Changes what a mixer hides, its zoom and its Zones tab's locks; what isn't given stays. " + viewText +
					" Each mixer has its own; they are settings, not undo steps, saved with the project. Emits "
					"mixer.changed with the mixer's view.",
				{{"type", "object"}, {"properties", viewProperties}, {"required", {"mixer"}},
					{"additionalProperties", false}},
				viewSchema, false},
			"Change mixer view",
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const std::string mixer = parameters.at("mixer").get<std::string>();
				MixerView& view = project.mixers[mixer];
				const MixerView before = view;
				if (parameters.contains("hidden"))
				{
					auto hidden = parameters.at("hidden").get<std::vector<ObjectId>>();
					for (const ObjectId id : hidden)
						require(!mixerChannelType(project, id).empty(),
							"no channel or bus " + std::to_string(id) + " in the project");
					std::sort(hidden.begin(), hidden.end());
					hidden.erase(std::unique(hidden.begin(), hidden.end()), hidden.end());
					view.hidden = std::move(hidden);
				}
				if (parameters.contains("hiddenTypes"))
				{
					// In the filter's order, once each.
					const auto given = parameters.at("hiddenTypes").get<std::vector<std::string>>();
					view.hiddenTypes.clear();
					for (const char* type : g_mixerChannelTypes)
						if (std::find(given.begin(), given.end(), type) != given.end())
							view.hiddenTypes.emplace_back(type);
				}
				// The Zones tab's locks (reference manual pp. 436-437, 443): channels and busses by id, sorted and
				// once each, and a channel on one side only.
				const auto setLocked = [&project](std::vector<ObjectId>& target, const Json& given)
				{
					auto locked = given.get<std::vector<ObjectId>>();
					for (const ObjectId id : locked)
						require(!mixerChannelType(project, id).empty(),
							"no channel or bus " + std::to_string(id) + " in the project");
					std::sort(locked.begin(), locked.end());
					locked.erase(std::unique(locked.begin(), locked.end()), locked.end());
					target = std::move(locked);
				};
				if (parameters.contains("lockedLeft"))
					setLocked(view.lockedLeft, parameters.at("lockedLeft"));
				if (parameters.contains("lockedRight"))
					setLocked(view.lockedRight, parameters.at("lockedRight"));
				view.lockedRight.erase(std::remove_if(view.lockedRight.begin(), view.lockedRight.end(),
										   [&view](ObjectId id)
										   {
											   return std::find(view.lockedLeft.begin(), view.lockedLeft.end(), id) !=
												   view.lockedLeft.end();
										   }),
					view.lockedRight.end());
				view.channelWidth = parameters.value("channelWidth", view.channelWidth);
				// A width step takes the place of a number of channels (p. 448).
				view.channelCount =
					parameters.value("channelCount", parameters.contains("channelWidth") ? 0 : view.channelCount);
				view.sectionHeight = parameters.value("sectionHeight", view.sectionHeight);
				Json result = announce(project, mixer, context);
				if (!sameView(before, view))
					recordMixerView(project, mixer, before);
				return result;
			});
		for (const bool redo : {false, true})
			model.addEdit(engine,
				{redo ? "mixer.redoVisibility" : "mixer.undoVisibility", 1,
					redo ? "Redo Visibility Change (reference manual p. 457): the mixer's view goes forward to the one "
						   "mixer.undoVisibility last went back from, until a new visibility change. Returns the view, "
						   "unchanged when there is none, and emits mixer.changed when it changes."
						 : "Undo Visibility Change (reference manual p. 457): the mixer's view goes back to the one "
						   "before its last visibility change (mixer.set changing hidden or hiddenTypes, "
						   "mixer.showTracksWithData or mixer.showConnected changing hidden, or the track list "
						   "changing the channels of a mixer that follows it), up to 10 changes back. "
						   "Each mixer has its own; not kept in the file. Returns the view, unchanged when there is "
						   "none, and emits mixer.changed when it changes.",
					{{"type", "object"}, {"properties", {{"mixer", mixerSchema}}}, {"required", {"mixer"}},
						{"additionalProperties", false}},
					viewSchema, false},
				redo ? "Redo visibility change" : "Undo visibility change", visibilityStep(redo));
		// The visibility agents that show channels with certain properties (reference manual p. 456).
		model.addEdit(engine,
			{"mixer.showTracksWithData", 1,
				"Show Channels for Tracks with Data (reference manual p. 456): the mixer shows only the channels of "
				"the "
				"tracks with events or parts, and hides the others and the busses. range: all (default), cursor (the "
				"events or parts at the project cursor) or locators (those between the left and right locators). A "
				"visibility change as mixer.set makes one; emits mixer.changed with the mixer's view.",
				{{"type", "object"},
					{"properties",
						{{"mixer", mixerSchema},
							{"range", {{"type", "string"}, {"enum", {"all", "cursor", "locators"}}}}}},
					{"required", {"mixer"}}, {"additionalProperties", false}},
				viewSchema, false},
			"Change mixer view",
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const std::string range = parameters.value("range", "all");
				time::Samples from = std::numeric_limits<time::Samples>::min();
				time::Samples to = std::numeric_limits<time::Samples>::max();
				if (range != "all")
				{
					const Json transport = context.call("transport.get");
					if (range == "cursor")
					{
						from = transport.at("position").get<time::Samples>();
						to = from + 1;
					}
					else
					{
						from = std::min(
							transport.at("left").get<time::Samples>(), transport.at("right").get<time::Samples>());
						to = std::max(
							transport.at("left").get<time::Samples>(), transport.at("right").get<time::Samples>());
					}
				}
				return showOnly(
					project, parameters.at("mixer").get<std::string>(), channelsWithData(project, from, to), context);
			});
		model.addEdit(engine,
			{"mixer.showConnected", 1,
				"Show Channels that are Connected to the First Selected Channel (reference manual p. 456): the mixer "
				"shows only channel (a channel's or a bus's id) and the channels and busses connected to it, those its "
				"audio or MIDI goes to through outputs, sends and the tracks that record it, and on, and those that "
				"come to it the same ways. A visibility change as mixer.set makes one; emits mixer.changed with the "
				"mixer's view.",
				{{"type", "object"}, {"properties", {{"mixer", mixerSchema}, {"channel", {{"type", "integer"}}}}},
					{"required", {"mixer", "channel"}}, {"additionalProperties", false}},
				viewSchema, false},
			"Change mixer view",
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const ObjectId channel = parameters.at("channel").get<ObjectId>();
				require(!mixerChannelType(project, channel).empty(),
					"no channel or bus " + std::to_string(channel) + " in the project");
				return showOnly(
					project, parameters.at("mixer").get<std::string>(), connectedChannels(project, channel), context);
			});
		registerTrackVisibilityCommands(model, engine);
		registerTrackLayoutCommands(model, engine);
		registerMixerFunctionCommands(model, engine);
		registerMixerSnapshotCommands(model, engine);
	}
}
